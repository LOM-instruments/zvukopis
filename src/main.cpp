#include <Arduino.h>
#include <esp_sleep.h>
#include <mbedtls/base64.h>
#include <soc/usb_serial_jtag_reg.h>
#include <sys/time.h>

#include "EPD_3in97.h"

#include "audio.h"
#include "board_power.h"
#include "buttons.h"
#include "clock.h"
#include "config.h"
#include "library.h"
#include "motion.h"
#include "networks.h"
#include "storage.h"
#include "transfer.h"
#include "ui.h"
#include "usbport.h"
#ifdef SLEEP_EXPERIMENT
#include <WiFi.h>
#include <driver/rtc_io.h>
#include <SD_MMC.h>
#endif

// How often the chip checks the PWR key while "asleep" on USB power
static const uint32_t USB_POLL_MS = 50;
static const uint32_t QUICK_RECORD_HOLD_MS = 800; // the rocker held in while asleep: record
// Plenty for this app (16 kHz audio, a 1 bpp screen); 240 MHz draws more for nothing
static const uint32_t CPU_MHZ = 80;
static const uint32_t MIN_NAP_MS = 20; // shorter naps aren't worth the wake-up

static uint32_t napTotalMs = 0, napCount = 0, wokeAt = 0;
// These survive resets (not power-offs), so a session on battery can be
// checked after plugging in, which resets the board when the port is opened
RTC_NOINIT_ATTR static uint32_t bootCount;
RTC_NOINIT_ATTR static uint32_t lastUpMs, lastNapMs, lastNaps, lastSleepMs;
// What sleep mode on battery did, kept through a restart so that it can be
// read over USB afterwards: how often the chip woke and why, how long it was
// awake in all, and the battery gauge and the temperature at the start of the
// last sleep and at its last wake-up. A sleep that does not last shows here:
// many wake-ups, much time awake, or recordings started by the rocker.
RTC_NOINIT_ATTR static uint32_t sleepWakesTimer, sleepWakesPin, sleepAwakeMs, sleepQuickRecords, sleepKnocks;
RTC_NOINIT_ATTR static int32_t sleepStartPercent, sleepEndPercent, sleepStartTenthsC, sleepEndTenthsC;
#ifdef SLEEP_EXPERIMENT
// A test build only (-DSLEEP_EXPERIMENT=minutes per stage): the sleep on
// battery goes through stages and the battery's voltage is noted along the
// way, to see where the current goes.
// Stage 0: as the firmware sleeps now. 1: the e-paper's rail off. 2: the
// chip's core powered down in light sleep. 3: the chip's deep sleep, which
// lasts until the rocker is pressed or USB power is found (looked for every
// 20 minutes); the firmware restarts after it.
// 4: the audio rails off (the microphone and the codec's analog side); never
// reached by counting up, only by -DSLEEP_EXPERIMENT_OTHER=4.
struct SleepSample {
    uint16_t minute, millivolts;
    int16_t tenthsC;
    uint8_t stage, percent;
};
static const int SLEEP_SAMPLES_MAX = 300;
static const uint32_t DEEP_MAGIC = 0x5A76D33B;
static const uint32_t DEEP_STEP_MIN = 20;
RTC_NOINIT_ATTR static SleepSample sleepSamples[SLEEP_SAMPLES_MAX];
RTC_NOINIT_ATTR static uint32_t sleepSampleCount, sleepRestoreMs, sleepDeep, sleepDeepMinute, sleepWifiMode, sleepTrace;
// -DSLEEP_EXPERIMENT_FIRST=2 starts at that stage instead of at 0
// With -DSLEEP_EXPERIMENT_ALTERNATE=minutes, the stage that takes turns with stage 0
#ifndef SLEEP_EXPERIMENT_OTHER
#define SLEEP_EXPERIMENT_OTHER 2
#endif
#ifndef SLEEP_EXPERIMENT_FIRST
#define SLEEP_EXPERIMENT_FIRST 0
#endif
// Every wake-up of the sleep, for the question whether the timer still wakes
// the chip with its core powered down: when it came by the clock (seconds
// since the sleep began), when by the chip's own count of milliseconds, what
// caused it and in which stage
struct SleepWake {
    uint32_t clockSeconds, upSeconds;
    int32_t chipSeconds; // by the RTC chip, which has its own crystal: the two above both come from the processor's clock
    uint8_t cause, stage;
};
static const int SLEEP_WAKES_MAX = 150; // every tenth one by the timer and each one by a pin: the memory that survives a restart is 8 KB
RTC_NOINIT_ATTR static SleepWake sleepWakes[SLEEP_WAKES_MAX];
RTC_NOINIT_ATTR static uint32_t sleepWakeCount;
// A log of half an hour or more is kept until a start-up has printed it: a
// later sleep, such as a short one after the device was woken to try it, is
// then not noted, where it used to wipe the night's log
RTC_NOINIT_ATTR static uint32_t sleepLogPrinted;
static bool sleepLogKept = false;

static void sleepStageApply(int stage) {
    static int applied = 0;
    if (stage == applied) return;
    if (applied == 1) { // the panel's rail and its lines back; it is reset and set up by the refresh that wakes it
        epdPowerOn();
        digitalWrite(EPD_CS_PIN, HIGH);
        digitalWrite(EPD_RST_PIN, HIGH);
    }
    if (applied == 2) {
        esp_sleep_pd_config(ESP_PD_DOMAIN_CPU, ESP_PD_OPTION_ON);
        esp_sleep_cpu_pd_low_init(false);
    }
    if (stage == 1) { // lines low first, so that none of them feeds the panel once its rail is off
        digitalWrite(EPD_CS_PIN, LOW);
        digitalWrite(EPD_RST_PIN, LOW);
        digitalWrite(EPD_DC_PIN, LOW);
        epdPowerOff();
    }
    if (applied == 4) {
        bool ok = audioRailsPower(true);
        delay(20); // the rails up before anything asks the codec
        if (!ok) Serial.println("[experiment] the audio rails did not come back on");
    }
    if (stage == 4 && !audioRailsPower(false)) Serial.println("[experiment] the audio rails did not go off");
    if (stage == 2) {
        esp_err_t err = esp_sleep_cpu_pd_low_init(true);
        if (err == ESP_OK) err = esp_sleep_pd_config(ESP_PD_DOMAIN_CPU, ESP_PD_OPTION_OFF);
        if (err != ESP_OK) Serial.printf("[experiment] core power-down refused (0x%x)\n", err);
    }
    applied = stage;
}

static void sleepSampleNote(uint32_t minute, int stage) {
    if (sleepLogKept || sleepSampleCount >= (uint32_t)SLEEP_SAMPLES_MAX) return;
    float c = boardTemperature();
    sleepSamples[sleepSampleCount++] = {(uint16_t)minute, (uint16_t)batteryMillivolts(),
                                        (int16_t)(isnan(c) ? -9999 : lroundf(c * 10)), (uint8_t)stage,
                                        (uint8_t)max(0, batteryGaugePercent())};
}

// Does not return. The rocker pressed in ends it (a restart); so does the
// timer, for a look at the battery and for USB power.
static void sleepDeepStart(uint32_t seconds = DEEP_STEP_MIN * 60) {
    sleepDeep = DEEP_MAGIC;
    pinMode(39 /* the speaker amplifier's enable, as in audio.cpp */, OUTPUT);
    digitalWrite(39 /* the speaker amplifier's enable, as in audio.cpp */, LOW);
    gpio_hold_en((gpio_num_t)39 /* the speaker amplifier's enable, as in audio.cpp */); // the speaker's amplifier stays off
    gpio_deep_sleep_hold_en();
    rtc_gpio_pullup_en(GPIO_NUM_5);
    rtc_gpio_pulldown_dis(GPIO_NUM_5);
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_5, 0); // the rocker pressed in
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000);
    esp_deep_sleep_start();
}

// At start-up, before anything is drawn: back from a deep sleep's timer the
// battery is noted and the sleep goes on. Anything else ends the stage.
static void sleepDeepAtBoot() {
    if (sleepDeep != DEEP_MAGIC) {
        sleepDeep = 0;
        return;
    }
    sleepDeep = 0;
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) return;
    gpio_hold_dis((gpio_num_t)39 /* the speaker amplifier's enable, as in audio.cpp */);
    gpio_deep_sleep_hold_dis();
    rtc_gpio_deinit(GPIO_NUM_5);
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) return;
    boardPowerInit();
    sleepDeepMinute += DEEP_STEP_MIN;
    sleepSampleNote(sleepDeepMinute, 3);
    if (usbPowered() || batteryLow() || sleepSampleCount >= (uint32_t)SLEEP_SAMPLES_MAX) ESP.restart(); // a clean start
    sleepDeepStart();
}
#endif
RTC_NOINIT_ATTR static uint32_t resetHistory[4]; // reset reasons of the boots before this one, newest first
static uint32_t sleepTotalMs = 0; // in sleep mode, on battery

// Light sleep stops the USB clock and the host gives up on the port. Pulling
// D+ low for a moment looks like an unplug and replug, so the host enumerates
// it again.
static void usbReconnect() {
    SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    delay(50);
    SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
}

static bool onUsbPower() {
    static bool usb = false;
    static uint32_t checkedAt = 0;
    if (checkedAt == 0 || millis() - checkedAt > 1000) {
        usb = usbPowered();
        checkedAt = millis();
    }
    return usb;
}

static uint32_t libraryMounts = 0; // storageMounts() when the library's documents were last read

// --- An empty battery ---

// Left to run, the board goes on until the PMIC cuts the power: a recording in
// progress loses its end, and the screen keeps saying whatever it said last.
// So at about 3 % (batteryEmpty() in board_power.h) whatever runs is stopped
// and saved, the screen says the battery is empty, and the board switches
// off until PWR is held or USB power comes.

static const uint32_t BATTERY_CHECK_MS = 30 * 1000;

// True once the battery is empty; reads it about every 30 s
static bool batteryRanOut() {
    static uint32_t checkedAt = 0;
    if (millis() - checkedAt < BATTERY_CHECK_MS) return false;
    checkedAt = millis();
    return batteryEmpty();
}

// Once whatever was running has been stopped and saved. Does not return.
static void powerOffEmpty() {
    Serial.println("[power] battery empty");
    uiShowBatteryEmpty();
    boardPowerOff();
    // Still running: USB power came while the page was drawn. A fresh start
    // brings the screen back.
    Serial.println("[power] not switched off, restarting");
    Serial.flush();
    ESP.restart();
}

// At start-up the two readings that batteryEmpty() wants are taken here, ten
// seconds apart, with nothing drawn yet. A reading that isn't low (USB power
// arriving, say) ends the wait.
static bool batteryEmptyAtStart() {
    if (!batteryLow()) return false;
    Serial.println("[power] the battery reads empty, looking again for 10 s");
    uint32_t start = millis();
    while (millis() - start < 10000) {
        delay(500);
        if (!batteryLow()) return false;
    }
    return true;
}

// --- Scheduled recordings (set up on the web interface) ---

static const uint32_t SCHEDULE_LEAD_MS = 300; // wake this early, so recording starts on the second
static int64_t scheduledStart = 0; // start of the entry being recorded, 0 if none
static uint32_t scheduledAt = 0;   // millis() when its recording was requested

// Until the next scheduled recording should start (minus the lead), or UINT32_MAX
static uint32_t msUntilSchedule() {
    if (!clockValid()) return UINT32_MAX;
    timeval tv;
    gettimeofday(&tv, nullptr);
    Schedule s;
    int index;
    if (!scheduleNext(tv.tv_sec, s, index)) return UINT32_MAX;
    int64_t ms = (s.start - tv.tv_sec) * 1000 - tv.tv_usec / 1000 - SCHEDULE_LEAD_MS;
    return ms <= 0 ? 0 : (uint32_t)min(ms, (int64_t)UINT32_MAX - 1);
}

// Starts a due recording and marks it done once it has run; true while one runs
static bool scheduleTick() {
    if (!clockValid()) return false;
    time_t now = time(nullptr);
    if (scheduledStart) {
        // Right after the request the audio task may not have started yet
        AudioState a = audioState();
        if (a == AUDIO_RECORDING || a == AUDIO_SAVING || millis() - scheduledAt < 1000) return true;
        // The last recording of a timelapse: all of them are merged now
        audioMergeSeries(scheduleDone(scheduledStart, now));
        scheduledStart = 0;
        return audioMerging();
    }
    if (audioMerging()) return true; // as a recording being saved: nothing else, and no sleep, until it is done
    // Entries whose time passed unrecorded (the board was off, say) are dropped,
    // or moved on a day when they repeat
    Schedule s;
    while (scheduleGet(0, s) && s.start + s.seconds <= now) {
        Serial.println("[schedule] missed one");
        audioMergeSeries(scheduleDone(s.start, now)); // a timelapse that ended while the board was off: what it did record
    }
    int index;
    if (!scheduleNext(now, s, index) || now < s.start || !uiCanRecord()) return false;
    AudioState a = audioState();
    if (a == AUDIO_RECORDING || a == AUDIO_SAVING || a == AUDIO_FORMATTING || audioDetectorRecording()) return false; // tried again while its time lasts
    if (uiFullRefreshRunning()) return false; // the microphone hears it: the recording starts when it is over
    if (a == AUDIO_PLAYING) audioStopPlayback();
    uint32_t seconds = (uint32_t)(s.start + s.seconds - now);
    Serial.printf("[schedule] recording for %lu s\n", seconds);
    audioStartRecording(seconds, scheduleSeries(s));
    scheduledStart = s.start;
    scheduledAt = millis();
    return true;
}

// Light sleep for up to `ms`, until a key, PWR or the timer wakes the chip
static void nap(uint32_t ms) {
    buttonsWakeup(true);
    powerKeyWakeup(true);
    esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000);
    uint32_t start = millis();
    esp_light_sleep_start();
    wokeAt = millis();
    clockResync(); // before the screen's minute and the schedule are worked out again
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    buttonsWakeup(false);
    powerKeyWakeup(false);
    napTotalMs += wokeAt - start;
    napCount++;
    lastUpMs = wokeAt;
    lastNapMs = napTotalMs;
    lastNaps = napCount;
}

// Between button presses the chip light-sleeps (about 1 mA instead of tens):
// the e-paper keeps showing the screen, PSRAM keeps the moments, and a key press
// wakes it within a few ms. A timer wakes it for the clock's next minute.
// Not on USB power, where it would cut off the serial port.
static void napIfIdle() {
    if (onUsbPower()) return;
    if (!audioAsleep() || clockSyncing() || !buttonsIdle()) return;
    // The display is asked last: its answer can take a few milliseconds, and
    // a key or a request that arrived meanwhile must still stop the nap
    if (!uiReadyToNap(wokeAt)) return;
    if (!audioAsleep() || clockSyncing() || !buttonsIdle()) return;
    uint32_t ms = min(uiMsUntilNextChange(), msUntilSchedule());
    if (ms < MIN_NAP_MS) return;
    nap(ms);
    if (usbPowered()) usbReconnect(); // plugged in while napping (that wakes it too)
}

static void printPowerStats() {
    uint32_t up = millis();
    Serial.printf("[power] up %lu s, sleep mode %lu s, light-slept %lu s in %lu naps, CPU %lu MHz, %s, battery %d%% shown, %d%% by the gauge, board at %.1f C\n",
                  up / 1000, sleepTotalMs / 1000, napTotalMs / 1000, napCount,
                  getCpuFrequencyMhz(), usbPowered() ? "on USB" : "on battery", batteryPercent(), batteryGaugePercent(), boardTemperature());
}

// Light sleep keeps PSRAM powered, so moments held in memory survive it.
// A PWR hold pulls the PMIC's IRQ line low, which wakes the chip; so does USB
// being plugged in, a timer for a scheduled recording, and one once a minute
// in case a USB event was missed.
// On USB power the chip stays awake instead, so its serial port keeps working;
// power isn't scarce then. A 'p' over serial also wakes it in that case.
static const uint32_t SLEEP_RECHECK_MS = 60 * 1000;

enum Wake { WAKE_KEY, WAKE_POWER_SOURCE, WAKE_SCHEDULE, WAKE_QUICK_RECORD, WAKE_BATTERY_EMPTY };

// The rocker was pressed in while asleep: held for the hold time, it's a
// quick record; released before that, a knock.
static uint32_t fakeClickUntil = 0; // serial 'q'/'Q' while asleep: pretend the rocker is held
static bool clickHeld() {
    if (fakeClickUntil && (int32_t)(fakeClickUntil - millis()) <= 0) fakeClickUntil = 0;
    return buttonsClickHeld() || fakeClickUntil != 0;
}

static bool quickPressHeld() {
    uint32_t pressed = millis();
    while (clickHeld()) {
        if (millis() - pressed >= QUICK_RECORD_HOLD_MS) {
            Serial.println("[sleep] rocker held: quick record");
            return true;
        }
        delay(10);
    }
    return false; // a knock
}

static Wake sleepUntilWake() {
    // The sleep screen says what the cable does. It is checked here, before every
    // stretch of sleep: the cable may have gone in or out while the screen was
    // being drawn, or just before, and on battery nothing would look again.
    uiSleepPowerChanged();
    if (usbPowered()) {
        while (Serial.available()) Serial.read();
        for (;;) {
            delay(USB_POLL_MS);
            if (powerKeyPressed()) return WAKE_KEY;
            if (clickHeld() && quickPressHeld()) return WAKE_QUICK_RECORD;
            while (Serial.available()) {
                int c = Serial.read();
                if (c == 'p') return WAKE_KEY;
                if (c == 's') uiRequestScreenshot(); // of the sleep screen
#ifdef SERIAL_TEST_COMMANDS
                if (c == 'y') { // the battery, five points lower
                    uiTestBattery();
                    uiSleepBattery(-2);
                }
                if (c == 'x') { // the sleep screen's next word on the cable
                    uiTestCharge();
                    uiSleepPowerChanged();
                }
#endif
                if (c == 'q') fakeClickUntil = millis() + 1500; // a hold: quick record
                if (c == 'Q') fakeClickUntil = millis() + 300;  // a tap: dropped
            }
            if (msUntilSchedule() == 0) return WAKE_SCHEDULE;
            if (!usbPowered()) return WAKE_POWER_SOURCE; // unplugged: continue in light sleep
        }
    }
    powerKeyWakeup(true);
    buttonsClickWakeup(true);
    uint32_t start = millis();
    Wake wake;
    sleepStartPercent = batteryGaugePercent();
    float startC = boardTemperature();
    sleepStartTenthsC = isnan(startC) ? -9999 : (int32_t)lroundf(startC * 10);
    uint32_t sleptMs = 0, sleepAwakeNoted = 0;
#ifdef SLEEP_EXPERIMENT
    int stage = 0;
    uint32_t sampledMinute = 0;
    time_t startClock = time(nullptr), startChip = 0;
    bool chipRead = clockChipTime(startChip);
    sleepLogKept = sleepLogPrinted != 1 && sleepSampleCount > 0 && sleepSampleCount <= (uint32_t)SLEEP_SAMPLES_MAX
                   && sleepSamples[sleepSampleCount - 1].minute >= 30;
    if (!sleepLogKept) {
        sleepWakeCount = 0;
        sleepSampleCount = 0;
        sleepLogPrinted = 0;
    }
    sleepWifiMode = (uint32_t)WiFi.getMode();
    sleepSampleNote(0, 0);
#endif
    for (;;) {
        uint32_t ms = min(msUntilSchedule(), SLEEP_RECHECK_MS);
        if (ms == 0) {
            wake = WAKE_SCHEDULE;
            break;
        }
        esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000);
        uint32_t before = millis();
        esp_light_sleep_start();
        sleptMs += millis() - before;
        clockResync(); // the schedule is then waited for by the RTC chip's time
        if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) sleepWakesTimer++;
        else sleepWakesPin++;
        sleepAwakeMs += (millis() - start) - sleptMs - (sleepAwakeNoted);
        sleepAwakeNoted = (millis() - start) - sleptMs;
        sleepEndPercent = batteryGaugePercent();
        uiSleepBattery(sleepEndPercent); // the sleep screen's figure follows, a few times in a battery's charge
        {
            float c = boardTemperature();
            sleepEndTenthsC = isnan(c) ? -9999 : (int32_t)lroundf(c * 10);
        }
        // Read at every wake-up, a minute apart at most. Before the key: a
        // hold of PWR on an empty battery gets the page that says so.
#ifdef SLEEP_EXPERIMENT
        static uint32_t wakeIndex = 0;
        if (!sleepLogKept && sleepWakeCount < (uint32_t)SLEEP_WAKES_MAX && (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER || wakeIndex++ % 10 == 0)) {
            time_t chip = 0;
            int32_t byChip = chipRead && clockChipTime(chip) ? (int32_t)(chip - startChip) : -1;
            sleepWakes[sleepWakeCount++] = {(uint32_t)(time(nullptr) - startClock), (millis() - start) / 1000, byChip,
                                            (uint8_t)esp_sleep_get_wakeup_cause(), (uint8_t)stage};
        }
        if (!powerKeyPending() && !buttonsClickHeld() && !usbPowered() && msUntilSchedule() > 60000) {
            uint32_t minute = (millis() - start) / 60000;
#ifdef SLEEP_EXPERIMENT_ALTERNATE
            // The sleep as it is and the one with the core powered down, turn
            // about, so many minutes each: the two are then compared at the
            // same charge and in the same room, hour against hour
            int now = (minute / (SLEEP_EXPERIMENT_ALTERNATE)) % 2 ? (SLEEP_EXPERIMENT_OTHER) : 0;
#else
            int now = min(3, SLEEP_EXPERIMENT_FIRST + (int)(minute / (SLEEP_EXPERIMENT)));
#endif
            if (minute >= sampledMinute + 10) {
                sampledMinute = minute;
                sleepSampleNote(minute, stage); // the stage that these ten minutes were spent in
            }
            if (now != stage) {
                stage = now;
                sleepStageApply(stage == 3 ? 0 : stage);
                if (stage == 3) {
                    sleepSampleNote(minute, 3);
                    sleepDeepMinute = minute;
                    SD_MMC.end();
                    sleepDeepStart();
                }
            }
        }
#endif
        if (batteryEmpty()) {
            wake = WAKE_BATTERY_EMPTY;
            break;
        }
        if (powerKeyPressed()) {
            wake = WAKE_KEY;
            break;
        }
        if (buttonsClickHeld()) {
            if (quickPressHeld()) {
                sleepQuickRecords++;
                wake = WAKE_QUICK_RECORD;
                break;
            }
            sleepKnocks++;
            continue;
        }
        if (usbPowered()) {
            wake = WAKE_POWER_SOURCE;
            break;
        }
    }
#ifdef SLEEP_EXPERIMENT
    {
        uint32_t t = millis();
        sleepSampleNote((millis() - start) / 60000, stage);
        sleepStageApply(0); // everything back before the screen is drawn or anything records
        sleepRestoreMs = millis() - t;
    }
#endif
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    buttonsClickWakeup(false);
    powerKeyWakeup(false);
    sleepTotalMs += millis() - start;
    lastUpMs = millis();
    lastSleepMs = sleepTotalMs;
    if (usbPowered()) usbReconnect(); // plugged in while asleep
    return wake;
}

// A scheduled recording while asleep. The screen is left as it is: a refresh
// would add noise to the start. Returns true if PWR was held meanwhile, which
// stops the recording and wakes zvukopis.
static bool recordWhileAsleep() {
    Serial.println("[sleep] scheduled recording");
    bool started = false, woken = false;
    for (;;) {
        bool running = scheduleTick();
        if (running) started = true;
        else if (started || msUntilSchedule() > 0) break; // done, or nothing due after all
        if (!woken && powerKeyPressed()) {
            woken = true;
            audioStopRecording();
        }
        if (batteryRanOut()) {
            audioSuspend(); // finishes and saves the recording
            powerOffEmpty();
        }
        delay(20);
    }
    // The recording just made may be waiting to be normalized, or in the
    // middle of it. That is put off until the device is woken: light sleep
    // must not fall into the middle of a write to the card
    audioSuspend();
    uint32_t start = millis();
    while (!audioAsleep() && millis() - start < 5000) delay(50); // light sleep needs the codec off
    return woken;
}

static void goToSleep() {
    Serial.println("[sleep] going to sleep");
    audioSuspend(); // saves a recording in progress first
    clockPauseSync(true);
    buttonsPause(true);
    uiShowSleepScreen(true);
    Serial.println("[sleep] asleep");
    Serial.flush();

    powerKeyPressed(); // drop a press made while the sleep screen was drawn
    bool quickRecord = false;
    for (;;) {
        Wake wake = sleepUntilWake();
        if (wake == WAKE_BATTERY_EMPTY) powerOffEmpty(); // nothing runs while asleep, so nothing to save
        if (wake == WAKE_KEY) break;
        if (wake == WAKE_QUICK_RECORD) {
            quickRecord = true;
            break;
        }
        if (wake == WAKE_SCHEDULE && recordWhileAsleep()) break;
        if (wake == WAKE_POWER_SOURCE) {
            Serial.printf("[sleep] now on %s\n", usbPowered() ? "USB" : "battery");
            uiSleepPowerChanged(); // the sleep screen says so, before the chip sleeps on
        }
    }

    if (quickRecord) {
        // The recording screen first, so the panel refresh (which the mic
        // hears) is over before the recording starts
        uint32_t start = millis();
        uiQuickRecordScreen();
        audioStartRecording();
        // Keep that screen until the audio task is recording, or the main
        // screen would show for a moment in between
        uint32_t t = millis();
        while (audioState() != AUDIO_RECORDING && millis() - t < 2000) delay(10);
        uiQuickRecordStarted();
        Serial.printf("[sleep] quick record: screen in %lu ms, recording\n", millis() - start);
    }
    Serial.println("[sleep] woke up");
    audioResume();
    uiShowSleepScreen(false);
    buttonsPause(false); // the rocker still held from the wake-up press is not a click
    clockPauseSync(false);
}

// Debug: newest moment's raw samples as base64, for analysis on a computer
// The loudest sample that is really in a moment's file (serial 'k' and a place
// in the list, 0 the newest): what the header says about it is not asked
static void printFilePeak(int index) {
    Moment moment;
    if (!momentGet(index, moment) || moment.samples) {
        Serial.println("[peak] no such moment on the card");
        return;
    }
    File f = storageOpenMoment(moment);
    static int16_t block[2048];
    int peak = 0;
    size_t seen = 0;
    uint32_t start = millis();
    while (f && seen < moment.length) {
        size_t n = f.read((uint8_t *)block, min(sizeof(block), (moment.length - seen) * 2)) / 2;
        if (n == 0) break;
        for (size_t i = 0; i < n; i++) peak = max(peak, abs((int)block[i]));
        seen += n;
    }
    if (f) f.close();
    Serial.printf("[peak] Moment %d (%s/%s): %u of %u samples read in %lu ms, peak %d (%.2f dBFS), playback gain %.3fx\n", moment.number,
                  moment.folder, moment.fileName, (unsigned)seen, (unsigned)moment.length, millis() - start, peak,
                  peak ? 20 * log10f(peak / 32768.0f) : -99.0f, moment.gain);
}

static void dumpNewestMoment() {
    Moment moment;
    if (!momentGet(0, moment) || !moment.samples) {
        Serial.println("No moment in memory to dump");
        return;
    }
    Serial.printf("AUDIO-BEGIN moment=%d samples=%u\n", moment.number, moment.length);
    const uint8_t *bytes = (const uint8_t *)moment.samples;
    size_t total = moment.length * sizeof(int16_t);
    unsigned char line[80];
    for (size_t i = 0; i < total; i += 57) {
        size_t outLen = 0;
        mbedtls_base64_encode(line, sizeof(line), &outLen, bytes + i, min((size_t)57, total - i));
        Serial.write(line, outLen);
        Serial.println();
    }
    Serial.println("AUDIO-END");
}

void setup() {
    // Before the wait for the serial monitor below: the PMIC may already be
    // counting the seconds of a PWR key held down by another firmware's alarm
    powerKeyRelease();
#ifdef SLEEP_EXPERIMENT
    sleepDeepAtBoot();
#endif
    // Larger USB serial buffer so screenshot dumps arrive intact
    usbPortRestoreAtBoot(); // the console, even after a crash in a USB mode
    Serial.setTxBufferSize(4096);
    DEV_Module_Init(); // e-paper GPIO setup + Serial.begin(115200)
    // Wait (up to 3 s) for a USB serial monitor so the first lines aren't lost
    while (!Serial && millis() < 3000) delay(10);
    if (esp_reset_reason() == ESP_RST_POWERON) {
        bootCount = lastUpMs = lastNapMs = lastNaps = lastSleepMs = 0;
        sleepWakesTimer = sleepWakesPin = sleepAwakeMs = sleepQuickRecords = sleepKnocks = 0;
        sleepStartPercent = sleepEndPercent = -1;
        sleepStartTenthsC = sleepEndTenthsC = -9999;
        memset(resetHistory, 0, sizeof(resetHistory));
    }
    // The earlier reasons too: opening the serial port resets the board, so
    // the reason of a crash in a USB mode (no console there) would be gone
    Serial.printf("zvukopis starting (boot %lu, reset reason %d; before that %lu, %lu, %lu, %lu)\n", ++bootCount, esp_reset_reason(),
                  resetHistory[0], resetHistory[1], resetHistory[2], resetHistory[3]);
    memmove(&resetHistory[1], &resetHistory[0], sizeof(resetHistory) - sizeof(resetHistory[0]));
    resetHistory[0] = esp_reset_reason();
    if (lastUpMs > 0 && lastNapMs + lastSleepMs <= lastUpMs) {
        Serial.printf("[power] previous boot: up %lu s, of which %lu s in sleep mode and %lu s light-sleeping "
                      "between presses (%lu naps)\n",
                      lastUpMs / 1000, lastSleepMs / 1000, lastNapMs / 1000, lastNaps);
    }
    if (lastSleepMs > 0) {
        Serial.printf("[power] previous boot's sleep on battery: woke %lu times by the timer and %lu times by a key or the power chip, "
                      "awake %lu s of it; rocker pressed while asleep: %lu knocks, %lu quick records; last sleep: gauge %ld%% -> %ld%%, board %.1f C -> %.1f C\n",
                      sleepWakesTimer, sleepWakesPin, sleepAwakeMs / 1000, sleepKnocks, sleepQuickRecords,
                      (long)sleepStartPercent, (long)sleepEndPercent, sleepStartTenthsC / 10.0f, sleepEndTenthsC / 10.0f);
    }
#ifdef SLEEP_EXPERIMENT
    if (esp_reset_reason() == ESP_RST_POWERON || sleepSampleCount > (uint32_t)SLEEP_SAMPLES_MAX) sleepSampleCount = 0;
    Serial.printf("[experiment] bench trace 0x%lx\n", sleepTrace);
    sleepLogPrinted = 1; // below; the next sleep starts a new log
    if (sleepSampleCount) {
        Serial.printf("[experiment] %lu samples, %d min per stage, Wi-Fi mode %lu at the start, back from a stage in %lu ms\n",
                      sleepSampleCount, (int)(SLEEP_EXPERIMENT), sleepWifiMode, sleepRestoreMs);
        if (sleepWakeCount <= (uint32_t)SLEEP_WAKES_MAX) {
            Serial.printf("[experiment] %lu wake-ups: seconds by the system clock, by the processor's count, by the RTC chip, cause (4 timer, 7 a pin), stage\n", sleepWakeCount);
            for (uint32_t i = 0; i < sleepWakeCount; i++) {
                Serial.printf("[experiment] wake %lu,%lu,%ld,%u,%u\n", sleepWakes[i].clockSeconds, sleepWakes[i].upSeconds, (long)sleepWakes[i].chipSeconds, sleepWakes[i].cause, sleepWakes[i].stage);
            }
        }
        Serial.println("[experiment] minute,stage,mV,percent,C");
        for (uint32_t i = 0; i < sleepSampleCount; i++) {
            const SleepSample &x = sleepSamples[i];
            Serial.printf("[experiment] %u,%u,%u,%u,%.1f\n", x.minute, x.stage, x.millivolts, x.percent, x.tenthsC / 10.0f);
        }
    }
#endif
    lastUpMs = lastNapMs = lastNaps = lastSleepMs = 0;
    sleepWakesTimer = sleepWakesPin = sleepAwakeMs = sleepQuickRecords = sleepKnocks = 0;
    setCpuFrequencyMhz(CPU_MHZ);

    boardPowerInit(); // the PMIC, on the I2C bus shared with the audio codec
    epdPowerOn();
    EPD_3IN97_Init();
    // Switched on with an empty battery: the page that says so, and off again,
    // before the main screen is drawn with what little is left
    if (batteryEmptyAtStart()) powerOffEmpty();
    wifiInit();  // before the clock, which may sync at startup
    clockInit(); // before audio, so moments get start times
    configInit();

    motionInit(); // before audio, whose playback wakes the sensor
    if (!audioInit()) Serial.println("Audio init failed");
    libraryInstallGuide(); // the card is mounted by audioInit
    libraryInstallQuotes();
    libraryScan();
    libraryMounts = storageMounts();
    uiStart();
    buttonsInit();
    Serial.println("Serial commands: u/d = up/down pressed, U/D = released, c = click, l = long click, m = BOOT (menu), "
                   "r = record start/stop, t = speaker/mic self-test, s = screenshot, p = PWR (sleep), T<unix time> = set clock, Z<posix tz> = time zone, a = dump newest moment, f = list the card's files, "
                   "P = power stats, z = 3 s light sleep test (drops USB); while asleep: q/Q = rocker held 1.5 s / tapped");
}

void loop() {
    while (Serial.available()) {
        switch (Serial.read()) {
        case 'u': buttonsInject(BTN_UP); break;
        case 'd': buttonsInject(BTN_DOWN); break;
        case 'U': buttonsInject(BTN_UP_RELEASE); break;
        case 'm': // a click
            buttonsInject(BTN_MENU);
            buttonsInject(BTN_MENU_RELEASE);
            break;
        case 'M': buttonsInject(BTN_MENU); break;         // held: the tilt control, while a moment plays
        case 'n': buttonsInject(BTN_MENU_RELEASE); break; // and let go
        case 'i': motionPrint(); break;
        case 'I': motionRun(true); break;  // the sensor awake without a moment playing, for looking at it
        case 'J': motionRun(false); break; // and asleep again
        case 'D': buttonsInject(BTN_DOWN_RELEASE); break;
        case 'c': buttonsInject(BTN_CLICK); break;
        case 'l': buttonsInject(BTN_LONG_CLICK); break;
        case 'r':
            if (audioState() == AUDIO_RECORDING) audioStopRecording();
            else audioStartRecording();
            break;
        case 't': audioSelfTest(); break;
        case 'w': audioSpeakerSweep(); break;
        case 's': uiRequestScreenshot(); break;
        case 'p': buttonsInject(BTN_POWER); break;
        case 'a': dumpNewestMoment(); break;
        case 'k': printFilePeak(Serial.parseInt()); break; // k0 the newest, k1 the one before
#if defined(SLEEP_EXPERIMENT) || defined(SERIAL_TEST_COMMANDS)
        case 'E': { // test builds only: five seconds every minute, three times, from fifteen seconds on
            Schedule s = {};
            s.start = time(nullptr) + 15;
            s.seconds = 5;
            s.repeat = REPEAT_TIMELAPSE;
            s.everyMinutes = 1;
            s.left = 3;
            Serial.printf("[serial] interval recordings %s\n", scheduleAdd(s) ? "added" : "refused");
            break;
        }
        case 'e': { // test builds only. e<number>: deletes the moment with that number, as its menu would
            int number = Serial.parseInt();
            Serial.printf("[serial] deleting Moment %d\n", number);
            if (number > 0) audioDeleteNumber(number);
            break;
        }
        case 'Y': { // test builds only. Y<ms>: moves the system clock, not the RTC chip, then sets it from the chip
            int ms = Serial.parseInt();
            timeval tv;
            gettimeofday(&tv, nullptr);
            int64_t us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec + (int64_t)ms * 1000;
            tv = {(time_t)(us / 1000000), (suseconds_t)(us % 1000000)};
            settimeofday(&tv, nullptr);
            Serial.printf("[serial] system clock moved by %d ms; set back from the chip by %ld ms\n", ms, (long)clockResync());
            break;
        }
#endif
        case 'f': storageListFiles(); break;
        case 'T':
            if (!clockSet((time_t)Serial.parseInt())) Serial.println("[clock] bad time");
            break;
        case 'Z': { // a POSIX time zone rule up to the end of the line
            String tz = Serial.readStringUntil('\n');
            tz.trim();
            if (tz.length() >= 1 && tz.length() <= 60 && clockSetTimeZone(tz.c_str())) {
                Serial.printf("[clock] zone set to %s\n", clockTimeZone());
            } else {
                Serial.println("[clock] bad zone");
            }
            break;
        }
        case 'P': printPowerStats(); break;
#ifdef SLEEP_EXPERIMENT
        case 'x': // stages 4, 2 and 1, each with a three-second light sleep, here on the bench (drops USB)
            sleepTrace = 0x100;
            for (int stage : {4, 2, 1}) {
                sleepStageApply(stage);
                sleepTrace = 0x100 + stage * 16 + 1; // applied
                nap(3000);
                sleepTrace = 0x100 + stage * 16 + 2; // woke
                sleepStageApply(0);
                sleepTrace = 0x100 + stage * 16 + 3; // put back
                usbReconnect();
                delay(1500);
                Serial.printf("[experiment] back from stage %d, %d mV\n", stage, batteryMillivolts());
            }
            break;
        case 'X': // the deep sleep, for one step of ten seconds
            Serial.println("[experiment] deep sleep, ten seconds or the rocker");
            Serial.flush();
            sleepSampleCount = 0;
            sleepDeepMinute = 0;
            SD_MMC.end();
            sleepDeepStart(10);
            break;
#endif
        case 'z':
            Serial.println("[power] light sleep for 3 s, then USB reconnect");
            Serial.flush();
            nap(3000);
            usbReconnect();
            delay(1500);
            Serial.printf("[power] back after %lu ms nap\n", napTotalMs);
            break;
        }
    }

    ButtonEvent event;
    while (buttonsNextEvent(event)) uiHandleEvent(event);
    uiTick();
    scheduleTick();
    // A card taken out or put in while the device is on is mounted afresh by
    // the audio task, and formatting does the same: the documents are then
    // another set. Read once nothing records or plays, and not while the
    // card is lent to a computer.
    if (storageMounts() != libraryMounts && audioState() == AUDIO_IDLE && uiCanRecord()) {
        libraryMounts = storageMounts();
        libraryInstallGuide();
        libraryInstallQuotes();
        libraryScan();
    }
    if (batteryRanOut()) {
        // Wi-Fi off first, the web interface's and a clock sync's: the last
        // refresh needs what the battery still gives
        transferStop();
        clockPauseSync(true);
        audioSuspend(); // finishes and saves a recording in progress
        powerOffEmpty();
    }
    if (uiTakeSleepRequest()) goToSleep();
    delay(10);
    napIfIdle();
}
