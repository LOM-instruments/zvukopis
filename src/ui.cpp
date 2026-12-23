#include "ui.h"

#include <Adafruit_GFX.h>
#include <Arduino.h>
#include <Preferences.h>
#include <mbedtls/base64.h>
#include <nvs_flash.h>
#include <qrcode.h>
#include <sys/time.h>

#include "EPD_3in97.h"
#include "audio.h"
#include "motion.h"
#include "board_power.h"
#include "cardreader.h"
#include "charge_estimate.h"
#include "icons.h"
#include "usbmic.h"
#include "clock.h"
#include "config.h"
#include "fonts.h"
#include "library.h"

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "dev" // scripts/version_flag.py sets it at build time
#endif
#include "networks.h"
#include "quotes.h"
#include "spectrum.h"
#include "storage.h"
#include "transfer.h"

// Canvas bits match the panel: 1 = white, 0 = black
static const uint16_t INK = 0;
static const uint16_t PAPER = 1;

// Portrait: the canvas keeps the panel's 800x480 memory layout and rotates drawing.
// Use 3 instead of 1 to turn the screen upside down.
static const int SCREEN_ROTATION = 3;
static const int SW = EPD_3IN97_HEIGHT; // 480
static const int SH = EPD_3IN97_WIDTH;  // 800

static const int MARGIN = 24;
static const int HEADER_LINE_Y = 90;
static const int LIST_TOP = 106;
static const int ROW_H = 96;
// VISIBLE_ROWS: visibleRows(), below the guide setting
static const int FOOTER_LINE_Y = 690; // room for three lines of hints below
static const int WAVE_X = MARGIN + 44;
static const int WAVE_PITCH = 5; // bar width 3 + gap 2
static const int WAVE_HALF_H = 15;

static const int FULL_REFRESH_EVERY = 30; // partial refreshes, before a full one clears ghosting
static const uint32_t FULL_REFRESH_IDLE_MS = 20000; // ...done once the buttons have been left alone this long
// Playback redraws the screen each time the playhead moves a step, and the ink
// greys out over many partial refreshes in a row (seen on the panel; whether
// the refreshes alone do it or the black areas too has not been measured). So
// the refreshes made while a moment plays are counted by themselves: a full
// refresh after this many of them while it still plays, and one when playback
// ends if there were enough to have left a mark. Both are to be set by eye.
static const int PLAYING_FULL_REFRESH_EVERY = 60; // playing partial refreshes, before a full one while still playing
static const int PLAYED_FULL_REFRESH_AFTER = 20;  // playing partial refreshes, from which playback ends in a full one
// The playhead on the analysis screen moves in this many steps over the whole
// moment (the list's moves bar by bar, WAVEFORM_BINS of them)
static const int ANALYSIS_PLAY_STEPS = 100;
static const uint32_t PLAY_STEP_MIN_MS = 1000; // and no playhead step redraws sooner than this after the last
static const uint32_t CONFIRM_TIMEOUT_MS = 10000;
static const uint32_t MENU_TIMEOUT_MS = 15000;
static const uint32_t SLEEP_SCREEN_TIMEOUT_MS = 15000;
static const uint32_t BATTERY_READ_MS = 30000;
static const uint32_t SETTINGS_READ_MS = 2000;       // USB plugged in or not, while settings are up
static const uint32_t AUTO_SLEEP_MS = 5 * 60 * 1000; // idle time before sleeping on its own
static const uint32_t DETECTOR_SLEEP_MS = 30 * 60 * 1000; // ... while it listens for ultrasound, when nobody may press anything for long
static const uint32_t RESULT_MS = 10000;             // how long a sync or format result, or a recording's notice, stays up
static const uint32_t USB_GONE_MS = 2000;            // without USB power in a USB mode: the cable was pulled
static const uint32_t USB_GONE_CHECK_MS = 250;       // ... looked at this often, to be gone before the microphone's 3 s stall guard
static const uint32_t NAP_LOOK_MS = 10;              // how long the main loop waits for the display task's look before a nap

enum Screen {
    SCREEN_LIST,     // all moments, newest first
    SCREEN_CALENDAR, // month grid; moves between days that have moments
    SCREEN_DAY,      // the moments of one day
    SCREEN_SETTINGS,
    SCREEN_TRANSFER,    // Wi-Fi file transfer running
    SCREEN_CARD_READER, // SD card open over USB
    SCREEN_USB_MIC,     // a microphone on the computer, over USB
    SCREEN_SCHEDULE,    // the scheduled recordings
    SCREEN_SPECTRUM,    // frequency analysis of one moment
    SCREEN_LIBRARY,     // the documents on the card
    SCREEN_READER,      // one of them, page by page
    SCREEN_UPDATE,      // how to get the newest firmware
    SCREEN_SCHEDULE_EDIT, // one scheduled recording, being set up or changed
    SCREEN_DETECTOR,      // ultrasound made audible, live (detector.h)
};

enum Overlay {
    OVERLAY_NONE,
    OVERLAY_MENU,           // tag / delete, on a long press of a moment
    OVERLAY_CONFIRM_DELETE, // Cancel / Delete
    OVERLAY_CONFIRM_FORMAT, // Cancel / Format
    OVERLAY_CONFIRM_RESET,  // Cancel / Reset: the settings store
    OVERLAY_GAIN,           // mic gain choices
    OVERLAY_VIEW,           // analysis: spectrogram or spectrum, the frequency scale, or back
    OVERLAY_VARISPEED,      // top speed and ramp
    OVERLAY_TILT,           // tilt control: what each turn does, which way, how far
    OVERLAY_CONFIRM_UNSCHEDULE, // Cancel / Remove a scheduled recording
};

// Header buttons have negative positions: up from the first row reaches them
static const int ROW_BACK = -1;     // sub-screens
static const int ROW_CALENDAR = -1; // main list
static const int ROW_LIBRARY = -2;  // main list, when the card has documents
static const int ROW_DETECTOR = -3; // main list: ultrasound

// Every row there is, in one order; which of them a screen shows, and in what
// order, is in the two lists below. `selected` is a place in the list shown.
enum SettingsRow { SET_GAIN, SET_NORMALIZE, SET_VARISPEED, SET_TILT, SET_ULTRASOUND, SET_SCHEDULE, SET_WEB, SET_HOTSPOT, SET_SYNC, SET_GUIDE, SET_CARD_READER, SET_USB_MIC, SET_FORMAT, SET_UPDATE, SET_RESET, SET_ADVANCED, SET_SLEEP_SCREEN, SET_ANONYMOUS, SET_SPEAKER, SET_SWEEP, SET_EQTEST, SET_ROWS };
static const SettingsRow MAIN_ROWS[] = {SET_GAIN, SET_SCHEDULE, SET_WEB, SET_HOTSPOT, SET_SYNC, SET_GUIDE, SET_ADVANCED, SET_CARD_READER, SET_USB_MIC, SET_FORMAT, SET_UPDATE, SET_RESET};
// Advanced settings: what most people never need to change
static const SettingsRow ADVANCED_ROWS[] = {SET_VARISPEED, SET_TILT, SET_ULTRASOUND, SET_NORMALIZE, SET_SLEEP_SCREEN, SET_ANONYMOUS, SET_SPEAKER, SET_SWEEP,
#ifdef SPEAKER_EQ_TEST // builds for trying speaker corrections by ear (audio.h)
                                            SET_EQTEST,
#endif
};
static volatile bool settingsAdvanced = false; // the Settings screen shows the advanced rows
static int settingsCount(bool advanced) { return advanced ? sizeof(ADVANCED_ROWS) / sizeof(ADVANCED_ROWS[0]) : sizeof(MAIN_ROWS) / sizeof(MAIN_ROWS[0]); }
static SettingsRow settingsRowAt(bool advanced, int place) {
    return (advanced ? ADVANCED_ROWS : MAIN_ROWS)[constrain(place, 0, settingsCount(advanced) - 1)];
}
// Where a row is in the main list
static int settingsPlace(SettingsRow row) {
    for (int i = 0; i < settingsCount(false); i++) {
        if (MAIN_ROWS[i] == row) return i;
    }
    return 0;
}
static const char *const UPDATE_URL = "https://zvukopis.lom.audio"; // the project page with the web flasher
static volatile bool gainOfUltrasound = false; // which of the two gains the picker sets
static const int GAIN_CHOICES[] = {GAIN_AUTO, 18, 24, 30, 36, 42, 48, 54};
static const int GAIN_CHOICE_COUNT = sizeof(GAIN_CHOICES) / sizeof(GAIN_CHOICES[0]);
// The long-press menu: the tags, then Frequency analysis, Normalize, Delete..., Cancel
static int menuTags() { return configCategoryCount(); }
static int menuAnalysis() { return menuTags(); }
static int menuNormalize() { return menuTags() + 1; }
static int menuDelete() { return menuTags() + 2; }
static int menuItems() { return menuTags() + 4; }
// A tag a moment can show: a slot that is in use
static bool tagShown(int tag) { return tag > TAG_NONE && tag <= configCategoryCount(); }

// Frequency analysis plot; labels go left of and below it
static const int PLOT_X = MARGIN + 46, PLOT_Y = 116;
static const int PLOT_W = SW - MARGIN - PLOT_X; // PLOT_H: plotHeight(), below


// UI state: written by loop(), read by the display task
static volatile int screen = SCREEN_LIST;
static volatile int selected = 0;    // list: row 0 = New recording, row n = moment n-1; day: row n = its moment n
static volatile int calendarDay = 0; // yyyymmdd of the day chosen in the calendar
static volatile int overlay = OVERLAY_NONE;
static volatile int overlayChoice = 0;
static uint32_t overlaySince = 0;
static int menuMoment = 0; // number of the moment the menu is for
static int transferRow = SET_WEB; // settings row the web interface was started from
static int64_t unscheduleStart = 0;     // the scheduled recording the remove dialog is for
static Screen scheduleFrom = SCREEN_LIST; // where Back on the schedule screen goes
static Screen menuFrom = SCREEN_LIST;     // where closing the menu (Settings) returns to
static int menuFromSelected = 0;
// The screens that belong to Settings: opened from it, and leaving them leads
// back to it. The Settings button closes Settings from these too; were it to
// open Settings afresh, closing would lead here and from here back to
// Settings, with no way to the main screen.
static bool partOfSettings(int which) {
    return which == SCREEN_SETTINGS || which == SCREEN_UPDATE ||
           ((which == SCREEN_SCHEDULE || which == SCREEN_SCHEDULE_EDIT) && scheduleFrom == SCREEN_SETTINGS);
}
static volatile int spectrumMoment = 0; // number of the moment being analysed
enum SpectrumView { VIEW_SPECTROGRAM, VIEW_FFT };
enum { SPECTRUM_FAILED_MEMORY = 1, SPECTRUM_FAILED_UNREADABLE }; // why there is no picture (0: there is one, or will be)
static volatile int spectrumView = VIEW_SPECTROGRAM;
static volatile int spectrumContrast = 1; // which of the CONTRAST_LEVELS
// How far up the frequency scale of both views goes: all the way (48 kHz),
// half or a quarter of it. Birdsong, speech and most music end below 12 kHz,
// the lowest quarter of the whole scale. NVS "scale"
static constexpr int SCALE_ZOOMS[] = {1, 2, 4};
static const int SCALE_COUNT = 3;
static_assert(SCALE_ZOOMS[SCALE_COUNT - 1] == SPECTRUM_LEVELS_ZOOM, "the ink levels are taken from what the narrowest scale shows");
static volatile int spectrumScale = 0; // index into SCALE_ZOOMS
static volatile bool showGuide = true; // the hints under the line at the bottom; NVS "guide"
static volatile bool sleepBare = false; // the sleep screen without its two top lines: the quote, and the cable when it is in; NVS "bare"
// The sleep screen introduces the device, in place of a quote, until it has
// been woken once: for someone who is handed one asleep. NVS "woken"; Reset
// in Settings clears it with the rest, and the introduction is back.
static volatile bool wokenOnce = false;
static volatile bool sleepIntro = false; // this sleep's screen is the introduction
static const char *const GUIDE_URL = "https://zvukopis.lom.audio/guide";
static volatile bool quickRecordScreen = false; // see uiQuickRecordScreen
// Contrast, in four levels. In the spectrogram the ink goes by two levels of
// the picture itself, not by its single loudest point (a whistle or a knock
// puts that far above everything else, and all the rest came out pale):
// - full ink from the loudness only one cell in 200 passes, though no lower
//   than SPECTROGRAM_SOLID_OVER_DB over the background (the loudness half
//   the cells are under): where nothing stands out, nothing is drawn black;
// - paper SPECTROGRAM_RANGE_DB below that (less is more contrast), though
//   not below the background plus a margin that grows with the contrast: a
//   quiet recording is mostly noise within those dB of its sounds, and
//   would come out as fog. The lowest level reaches under the background,
//   and shows it.
// So from paper to full ink there are never less than SOLID_OVER minus the
// margin (36, 27, 20, 14 dB). A steady sound that fills the picture (rain, a
// stream), which is its own background, is a texture that thins out with
// the contrast, and all but gone at the two highest levels.
// Both levels come from the same part of the range on every scale
// (SPECTRUM_LEVELS_ZOOM), so the ink of a picture hardly changes with it (a
// steady tone thinner than a row can still shift the first of the two).
static const float SPECTROGRAM_RANGE_DB[] = {45, 35, 25, 15};
static const float SPECTROGRAM_OVER_BACKGROUND_DB[] = {-12, -3, 4, 10};
static const float SPECTROGRAM_SOLID_OVER_DB = 24;
// In the spectrum (FFT): how far down the graph goes
static const float FFT_RANGE_DB[] = {80, 65, 50, 38};
static const int CONTRAST_LEVELS = 4;
// The loudest point (a ring on the plot and a "Loudest: ..." line) was found
// not useful; the analysis still computes it. 1 brings it back (the text
// lines of this and the next need room first: plotHeight() leaves none).
#define SPECTRUM_PEAK_MARK 0
// The "80% of the sound: x to y" line under the plot, likewise
#define SPECTRUM_BAND_LINE 0

// The plot takes the height there is: down to the button guide, or nearly
// the bottom of the screen without it, leaving room for the time scale
static int plotHeight() { return (showGuide ? FOOTER_LINE_Y - 10 : SH - 22) - PLOT_Y - 36; }
#define PLOT_H plotHeight()
// Asks for the analysis the analysis screen shows: of its moment, for the
// plot's size and the frequency scale chosen
static void requestAnalysis() { spectrumRequest(spectrumMoment, PLOT_W, PLOT_H, SCALE_ZOOMS[spectrumScale]); }
// Lists likewise: down to the guide, or nearly the bottom of the screen
static int listBottom() { return showGuide ? FOOTER_LINE_Y - 4 : SH - 14; }
static int visibleRows() { return (listBottom() - LIST_TOP) / ROW_H; }
#define VISIBLE_ROWS visibleRows()
static Document readerDocument;      // the one open in the reader
static volatile int readerPage = 0;
static volatile int readerHeld = 0; // +1 or -1 while up or down is held in a document: its pages run
static Screen spectrumFrom = SCREEN_LIST;
static int spectrumFromSelected = 0;
static volatile bool sleepRequested = false;
static volatile uint32_t lastActivity = 0; // last button press, or recording/playback still running
static volatile bool sleeping = false;    // what the screen should show
static volatile bool panelAsleep = false; // what the display task has done
// The sleep screen's quote: from /doc/quotes.md when the card has one with a
// quote in it, or else one of the built-in ones; chosen on the way to sleep
static char sleepQuote[800], sleepQuoteSource[100];
static volatile int quoteIndex = 0; // counts the choices, so that the view changes with each
// Light sleep between presses: the main loop asks the display task to look at
// the screen once more (napAsk, a running number) and the display task answers
// with that number (napAck) from a pass that began after the request and found
// nothing to draw
static volatile uint32_t napAsk = 0, napAck = 0;
// The same for the sleep screen when the cable goes in or out
static volatile uint32_t chargeAsk = 0, chargeAck = 0;
static volatile bool statusStale = false; // read the battery and the cable now, not at the next turn
static volatile int testBatteryDrop = 0;  // ... and points taken off the battery's figure
static volatile int testCharge = -1;      // a test build's stand-in for the charge state
static volatile bool fullRefreshDue = false; // the display task owes the panel a full refresh, once the buttons rest
// A full refresh is on the panel now, for two to five seconds in which the
// screen can show nothing new: a recording started by a press in that time
// runs before its screen appears
static volatile bool fullRefreshRunning = false;
static volatile bool batteryEmptyPage = false;  // see uiShowBatteryEmpty
static volatile bool batteryEmptyDrawn = false; // ... the display task has put it on the panel
static volatile uint32_t sleepBeganAt = 0, wokeUpAt = 0; // millis: a recording that went wrong in between is said on waking
static volatile bool transferWaiting = false; // web interface asked for while a clock sync has Wi-Fi: starts when that ends
static int lastMomentCount = 0;
static int lastFormatResult = 0;
static uint32_t formatResultAt = 0;
static volatile bool screenshotRequested = false;
static TaskHandle_t displayTaskHandle = nullptr; // woken on input, so it needn't wait for its next poll

static GFXcanvas1 *canvas;
// The sleep screen exactly as it went to the panel (PSRAM): waking refreshes
// the panel partially, and that needs the picture the panel still shows
static uint8_t *asleepFrame = nullptr;
static bool asleepFrameValid = false;
static const size_t FRAME_BYTES = EPD_3IN97_WIDTH / 8 * EPD_3IN97_HEIGHT;

// --- Days with moments, for the calendar ---

struct DayInfo {
    int key;     // yyyymmdd, local time
    int count;   // moments that day
    int seconds; // their total length
    uint16_t tags; // bit per tag slot present
};

// Each task keeps its own copy, rebuilt when the moment list changes
struct DayIndex {
    uint32_t version = UINT32_MAX;
    int count = 0;
    DayInfo *days = nullptr; // oldest first
};

static DayIndex loopDays, displayDays;

static int dayKey(time_t t) {
    tm local;
    localtime_r(&t, &local);
    return (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
}

static int momentSeconds(const Moment &moment) {
    uint32_t rate = moment.sampleRate ? moment.sampleRate : SAMPLE_RATE;
    return max(1, (int)((moment.length + rate / 2) / rate));
}

static const DayIndex &daysWithMoments(DayIndex &index) {
    uint32_t version = momentListVersion();
    if (index.version == version) return index;
    if (!index.days) index.days = (DayInfo *)ps_malloc(MAX_MOMENTS * sizeof(DayInfo));
    index.count = 0;
    Moment moment;
    for (int i = 0; momentGet(i, moment); i++) {
        if (!moment.recordedAt) continue;
        int key = dayKey(moment.recordedAt);
        int d = 0;
        while (d < index.count && index.days[d].key != key) d++;
        if (d == index.count) index.days[index.count++] = {key, 0, 0, 0};
        index.days[d].count++;
        index.days[d].seconds += momentSeconds(moment);
        index.days[d].tags |= 1 << moment.tag;
    }
    qsort(index.days, index.count, sizeof(DayInfo), [](const void *a, const void *b) {
        return ((const DayInfo *)a)->key - ((const DayInfo *)b)->key;
    });
    index.version = version;
    return index;
}

static int findDay(const DayIndex &index, int key) {
    for (int d = 0; d < index.count; d++) {
        if (index.days[d].key == key) return d;
    }
    return -1;
}

// List positions of the moments recorded on `key`, newest first
static int momentsOnDay(int key, int *out, int max) {
    int n = 0;
    Moment moment;
    for (int i = 0; n < max && momentGet(i, moment); i++) {
        if (moment.recordedAt && dayKey(moment.recordedAt) == key) out[n++] = i;
    }
    return n;
}

static int *loopDayMoments, *displayDayMoments; // MAX_MOMENTS each

// Main list rows: New recording, the next scheduled recording (when there
// are any), then the moments
static int firstMomentRow(bool scheduled) { return scheduled ? 2 : 1; }
static const int ROW_NEXT_SCHEDULED = 1;

static int momentIndexByNumber(int number) {
    Moment moment;
    for (int i = 0; momentGet(i, moment); i++) {
        if (moment.number == number) return i;
    }
    return -1;
}

// --- Setting up a scheduled recording (SCREEN_SCHEDULE_EDIT) ---

enum EditRow { EDIT_DAY, EDIT_TIME, EDIT_LENGTH, EDIT_REPEAT, EDIT_FOR, EDIT_MERGE, EDIT_SAVE, EDIT_ROWS };
// The For and Merge rows are there only for recordings at intervals: without
// them, Save stands in their place. `selected` counts the rows that are shown.
static int editRowCount(int repeat) { return repeat == REPEAT_INTERVAL ? EDIT_ROWS : EDIT_ROWS - 2; }
static int editRowAt(int place, int repeat) { return place >= EDIT_FOR && repeat != REPEAT_INTERVAL ? place + 2 : place; }
// What Repeat steps through: once, every day, and the intervals (minutes)
struct EditRepeat {
    uint8_t repeat, every;
    const char *name;
};
static const EditRepeat EDIT_REPEATS[] = {{REPEAT_ONCE, 0, "Once"}, {REPEAT_DAILY, 0, "Every day"}, {REPEAT_INTERVAL, 5, "Every 5 min"},
                                          {REPEAT_INTERVAL, 10, "Every 10 min"}, {REPEAT_INTERVAL, 15, "Every 15 min"},
                                          {REPEAT_INTERVAL, 30, "Every 30 min"}, {REPEAT_INTERVAL, 60, "Every hour"}, {REPEAT_INTERVAL, 120, "Every 2 hours"}};
static const int EDIT_REPEAT_COUNT = sizeof(EDIT_REPEATS) / sizeof(EDIT_REPEATS[0]);
// For how long recordings at intervals go on, in minutes: an hour to a week
static const int EDIT_SPANS[] = {60, 180, 360, 720, 1440, 2880, 4320, 10080};
static const int EDIT_SPAN_COUNT = sizeof(EDIT_SPANS) / sizeof(EDIT_SPANS[0]);
// What up and down do there: move between the rows, or change the value of
// the row that was pressed in on. The time is changed in two steps, the hours
// and then the minutes.
enum EditPart { PART_NONE, PART_VALUE, PART_HOURS, PART_MINUTES };
// The lengths the web interface offers (LENGTHS in transfer.cpp)
static const int EDIT_LENGTHS[] = {10, 30, 60, 120, 300, 600, 1800, 3600, 7200, 14400, 28800, 43200};
static const int EDIT_LENGTH_COUNT = sizeof(EDIT_LENGTHS) / sizeof(EDIT_LENGTHS[0]);
static const int EDIT_DAYS_AHEAD = 365;   // the last day that can be chosen, counted from today
static const int EDIT_LAST_DAY = 20371231; // ... and the clock's own last day (CLOCK_LATEST)
// Up or down held on a value makes it run: after this long, a step this often.
// The wait is as long as the press in takes to count as held, and longer
// than a refresh: the first step is on the panel before the run begins, so
// a press held "until it moves" is still one step.
// The run ends when the key is let go, at any other key, and after the longest
// time by itself: the serial command for a press sends no release.
static const uint32_t EDIT_RUN_AFTER_MS = 800;
static const uint32_t EDIT_RUN_EVERY_MS = 150;
static const uint32_t EDIT_RUN_MAX_MS = 10000;

static volatile int editDay = 0;      // yyyymmdd, local time
static volatile int editTime = 0;     // minutes into that day; the seconds are always 00 here
static volatile int editSeconds = 60; // how long to record
static volatile int editRepeat = REPEAT_ONCE; // ScheduleRepeat
static volatile int editEvery = 15;  // at intervals: minutes from one start to the next
static volatile int editSpan = 1440; // ... and for how long, in minutes
static volatile bool editMerge = false; // ... and whether they are merged into one moment after the last (a timelapse)
static volatile int editPart = PART_NONE;
static int64_t editOriginal = 0; // start of the entry being changed; 0 for a new one
static uint32_t editOriginalSeconds = 0; // ... and the rest of it as it was opened
static int editOriginalRepeat = REPEAT_ONCE, editOriginalEvery = 0;
static int editFromRow = 0;      // the schedule screen's row the editor was opened from
static int editHeld = 0;         // +1 or -1 while up or down is held on a value
static uint32_t editHeldSince = 0, editRanAt = 0;

// The day `days` after the day `key` (both yyyymmdd)
static int dayAfter(int key, int days) {
    tm day = {};
    day.tm_year = key / 10000 - 1900;
    day.tm_mon = key / 100 % 100 - 1;
    day.tm_mday = key % 100 + days;
    day.tm_hour = 12; // noon, clear of the hour a clock change takes or adds
    mktime(&day);
    return (day.tm_year + 1900) * 10000 + (day.tm_mon + 1) * 100 + day.tm_mday;
}

// The start that a day and a time of day make, in local time, built as the
// web interface builds it (handleScheduleAdd in transfer.cpp)
static int64_t editStartOn(int day, int minutes) {
    tm local = {};
    local.tm_year = day / 10000 - 1900;
    local.tm_mon = day / 100 % 100 - 1;
    local.tm_mday = day % 100;
    local.tm_hour = minutes / 60;
    local.tm_min = minutes % 60;
    local.tm_isdst = -1; // the zone's rule decides
    return mktime(&local);
}

// List position of the entry the editor is changing: -1 for a new one, and
// when it has gone meanwhile (removed on the web interface, or it ran). An
// entry is told by its start, length and repeat together: two can share a
// start. One for every day that has run meanwhile is not gone but a day on
// (the editor left open over its time, through a sleep, say): it is the one
// with the same length at the same time of a later day, and saving has to
// replace that, or the day would get a second recording from then on. One
// at intervals has moved on likewise, by a whole number of its intervals.
static int editOriginalIndex() {
    if (!editOriginal) return -1;
    Schedule s;
    for (int i = 0; scheduleGet(i, s); i++) {
        if (s.start == editOriginal && s.seconds == editOriginalSeconds && s.repeat == editOriginalRepeat) return i;
    }
    if (editOriginalRepeat == REPEAT_INTERVAL || editOriginalRepeat == REPEAT_TIMELAPSE) {
        int64_t step = (int64_t)editOriginalEvery * 60;
        for (int i = 0; step > 0 && scheduleGet(i, s); i++) {
            if (scheduleAtIntervals(s) && s.everyMinutes == editOriginalEvery && s.seconds == editOriginalSeconds && s.start > editOriginal &&
                (s.start - editOriginal) % step == 0) return i;
        }
        return -1;
    }
    if (editOriginalRepeat != REPEAT_DAILY) return -1;
    time_t was = (time_t)editOriginal;
    tm wasLocal;
    localtime_r(&was, &wasLocal);
    for (int i = 0; scheduleGet(i, s); i++) {
        if (s.repeat != REPEAT_DAILY || s.seconds != editOriginalSeconds || s.start <= editOriginal) continue;
        time_t is = (time_t)s.start;
        tm isLocal;
        localtime_r(&is, &isLocal);
        if (isLocal.tm_hour == wasLocal.tm_hour && isLocal.tm_min == wasLocal.tm_min && isLocal.tm_sec == wasLocal.tm_sec) return i;
    }
    return -1;
}

// What Save would do with the editor's values at `now`, and the start it
// would save. A recording that runs once has to lie ahead: here a time in the
// past is a mistake, where the web interface takes one whose end is still to
// come and records the rest at once. One for every day begins on the next day
// its time comes. The screen and the Save row's press both ask here, so the
// row never says one thing and does another.
// At intervals, each recording has to end before the next begins, and all of
// them have to fit in the list of moments.
enum EditCheck { EDIT_OK, EDIT_PASSED, EDIT_FULL, EDIT_TOO_LONG, EDIT_TOO_MANY };
// How many recordings an interval and a span make: the first at the start,
// the last one interval before the span is over
static int editTimes(int every, int span) { return every > 0 ? max(1, span / every) : 1; }
static EditCheck editCheck(int day, int minutes, int repeat, int every, int span, int seconds, int64_t now, int64_t &start) {
    start = editStartOn(day, minutes);
    if (repeat == REPEAT_INTERVAL && seconds >= every * 60) return EDIT_TOO_LONG;
    if (repeat == REPEAT_INTERVAL && editTimes(every, span) > MAX_MOMENTS) return EDIT_TOO_MANY;
    if (repeat == REPEAT_DAILY && start <= now) {
        int today = dayKey((time_t)now);
        start = editStartOn(today, minutes);
        if (start <= now) start = editStartOn(dayAfter(today, 1), minutes);
    }
    if (start <= now) return EDIT_PASSED;
    if (scheduleCount() >= MAX_SCHEDULES && editOriginalIndex() < 0) return EDIT_FULL;
    return EDIT_OK;
}

// Everything the screen depends on; the display task redraws when it changes
struct ViewState {
    int screen;
    int selected;
    int calendarDay;
    int overlay;
    int overlayChoice;
    int menuMoment;
    int sleeping;
    int quote;
    int momentCount;
    uint32_t listVersion;
    int audio;
    int playingIndex;
    int playSeconds;
    int speedTenths; // playback speed x10
    int secondsLeft;
    int battery;
    int usb;
    int sdCard;
    int cardUnreadable; // a card is in, but its file system can't be read
    int clockMinute; // -1 while the clock isn't set; changes once a minute
    int clockSync;   // ClockSync, NONE once a result has been up for RESULT_MS
    int formatStatus; // 0, 1 done, -1 failed (for RESULT_MS), 2 formatting
    int transferState;
    uint32_t transferRequests;
    int cardEjected;
    int gainSetting;
    int detectorGain;
    bool gainOfUltrasound;
    int varispeedMax, varispeedRamp;
    bool varispeedHold;
    uint8_t tilt[sizeof(TiltSettings)]; // as bytes: the whole view is compared byte by byte
    bool autoNormalize;
    bool anonymous;
    int speakerMode;
    int8_t eqTest; // -DSPEAKER_EQ_TEST: -1 off, else the correction that plays
    bool menuNormalizing; // the menu's moment is being normalized, or waits for it
    int gainNow;
    uint32_t configVersion; // categories or schedule edited on the web interface
    int scheduleCount;
    int spectrumMoment;
    int spectrumReady;
    int spectrumProgress; // in steps of 10%, so the screen isn't redrawn for every column
    int spectrumView;
    int spectrumContrast;
    int spectrumScale;
    bool guide;
    bool sleepBare;
    bool sleepIntro;
    bool settingsAdvanced;
    bool quickRecord; // the recording screen shown ahead of a quick recording
    int libraryCount;
    int readerPage;
    int playStep; // where the playhead is, in steps: bars of the list waveform, or ANALYSIS_PLAY_STEPS on the analysis screen
    int nextScheduleMinute; // start of the next scheduled recording, -1 if none
    int listFull;       // the list holds all the moments it can: no new recording, whatever the room
    int notice;         // AudioNotice: a recording that went wrong, for RESULT_MS
    int cardGone;       // the card stopped answering, and none has been mounted since
    int audioReady;     // 0: the audio chain did not start
    int powerReady;     // 0: the power chip did not answer at start-up
    int spectrumFailed; // the analysis asked for ended without a picture: SPECTRUM_FAILED_MEMORY or _UNREADABLE
    int batteryEmpty;   // the battery-empty page, in place of everything else
    // The schedule editor's values and what is being adjusted; 0 on other screens
    int editDay, editTime, editSeconds, editRepeat, editEvery, editSpan, editMerge, editPart;
    int nextScheduleEvery, nextScheduleUntil; // recordings at intervals: minutes between them, and the last one's start (in minutes)
    int editChanging; // it changes an entry, where 0 is a new one
    int detectorMode, detectorKHz, detectorSlower; // 0 on other screens
    bool detectorRecording;
    int charge; // ChargeState while asleep, for the sleep screen to say; 0 otherwise
    int chargeMinutes; // ... and the minutes until full, 0 when not known
};

// What went wrong with a recording, for the main screen to say for RESULT_MS
// from when it happened; `msLeft` is how much of that remains. When it
// happened on the way into sleep or during it (a scheduled recording), the
// time counts from the wake-up, or nobody would get to see it.
static AudioNotice noticeToShow(uint32_t &msLeft) {
    uint32_t since;
    AudioNotice notice = audioNotice(since);
    msLeft = 0;
    if (notice == AUDIO_NOTICE_NONE) return notice;
    uint32_t began = sleepBeganAt, woke = wokeUpAt;
    if ((int32_t)(since - began) >= 0 && (int32_t)(woke - since) >= 0) since = woke;
    uint32_t age = millis() - since;
    if (age >= RESULT_MS) return AUDIO_NOTICE_NONE;
    msLeft = RESULT_MS - age;
    return notice;
}

static ViewState currentView() {
    static int battery = -1, usb = 0, charge = CHARGE_NONE;
    static ChargeEstimate chargeEstimate;
    static uint32_t batteryReadAt = 0;
    uint32_t readEvery = screen == SCREEN_SETTINGS ? SETTINGS_READ_MS : BATTERY_READ_MS;
    if (batteryReadAt == 0 || millis() - batteryReadAt > readEvery || statusStale) {
        statusStale = false;
        battery = batteryPercent();
        usb = usbPowered();
        batteryReadAt = millis();
        // Full stays full while the cable is in: the charger tops the battery up
        // now and then, and the screen is not to change with it
        int now = batteryChargeState();
        if (now == CHARGE_CHARGING && (battery >= 100 || (charge == CHARGE_FULL && battery >= 95))) now = CHARGE_FULL;
        charge = now;
        // Watched awake as well, so that the sleep screen has its figure sooner
        chargeEstimate.note(batteryReadAt, battery, charge == CHARGE_CHARGING);
    }

    ViewState v;
    memset(&v, 0, sizeof(v)); // compared with memcmp
    v.screen = screen;
    v.selected = selected;
    v.calendarDay = calendarDay;
    v.overlay = overlay;
    v.overlayChoice = overlayChoice;
    v.menuMoment = menuMoment;
    v.sleeping = sleeping;
    v.quote = quoteIndex;
    v.momentCount = momentCount();
    v.listVersion = momentListVersion();
    v.audio = audioState();
    // Listening for ultrasound is part of its screen: it starts and ends with
    // it, a moment later, which is not to draw the panel twice
    if (v.audio == AUDIO_DETECTOR || audioDetectorRecording()) v.audio = AUDIO_IDLE;
    v.playingIndex = audioPlayingIndex();
    v.secondsLeft = (int)audioSecondsLeft();
    v.listFull = audioListFull();
    v.audioReady = audioReady();
    v.powerReady = boardPowerReady();
    uint32_t noticeMsLeft, noticeSince;
    v.notice = noticeToShow(noticeMsLeft);
    v.cardGone = audioNotice(noticeSince) == AUDIO_NOTICE_NO_CARD && !audioUsingSdCard() && storageCardState() != SD_UNREADABLE;
    v.batteryEmpty = batteryEmptyPage;
    v.battery = battery;
    v.usb = usb;
    if (sleeping) {
        v.charge = testCharge >= 0 ? testCharge : charge;
        if (testCharge >= 0) v.usb = testCharge != CHARGE_NONE;
        if (v.battery >= 0) v.battery = max(0, v.battery - testBatteryDrop);
        if (v.charge == CHARGE_CHARGING) v.chargeMinutes = testCharge >= 0 ? 80 : chargeEstimate.minutesLeft();
    }
    v.sdCard = audioUsingSdCard();
    v.cardUnreadable = storageCardState() == SD_UNREADABLE;
    v.clockMinute = clockValid() ? (int)(time(nullptr) / 60) : -1;
    uint32_t since;
    ClockSync sync = clockSyncState(since);
    if (sync != CLOCK_SYNCING && millis() - since > RESULT_MS) sync = CLOCK_SYNC_NONE;
    v.clockSync = sync;
    if (v.audio == AUDIO_FORMATTING) v.formatStatus = 2;
    else if (lastFormatResult != 0 && millis() - formatResultAt < RESULT_MS) v.formatStatus = lastFormatResult;
    TransferInfo transfer = transferInfo();
    v.transferState = transferWaiting ? TRANSFER_CONNECTING : transfer.state; // waiting for the clock sync looks the same
    v.transferRequests = transfer.requests;
    v.cardEjected = screen == SCREEN_CARD_READER && cardReaderEjected();
    v.gainSetting = audioMicGainSetting();
    v.detectorGain = audioDetectorGain();
    v.gainOfUltrasound = overlay == OVERLAY_GAIN && gainOfUltrasound;
    v.varispeedMax = audioVarispeedMax();
    v.varispeedRamp = audioVarispeedRamp();
    v.varispeedHold = audioVarispeedHold();
    {
        TiltSettings tilt = audioTiltSettings();
        memcpy(v.tilt, &tilt, sizeof(tilt));
    }
    v.autoNormalize = audioAutoNormalize();
    v.anonymous = storageAnonymous();
    v.speakerMode = audioSpeakerMode();
    v.eqTest = audioEqTestActive() ? audioEqTestChoice() : -1;
    v.menuNormalizing = overlay == OVERLAY_MENU && audioNormalizeWaiting(menuMoment);
    v.gainNow = screen == SCREEN_USB_MIC || screen == SCREEN_DETECTOR || audioState() == AUDIO_DETECTOR ? 0 : audioMicGain(); // not shown there, and a change must not refresh the panel
    v.configVersion = configVersion();
    Schedule next;
    int nextIndex;
    v.nextScheduleMinute = clockValid() && scheduleNext(time(nullptr), next, nextIndex) ? (int)(next.start / 60) : -1;
    bool atIntervals = v.nextScheduleMinute >= 0 && scheduleAtIntervals(next);
    v.nextScheduleEvery = atIntervals ? next.everyMinutes : 0;
    v.nextScheduleUntil = atIntervals ? (int)(scheduleLastStart(next) / 60) : 0;
    v.scheduleCount = scheduleCount();
    v.spectrumMoment = spectrumMoment;
    v.spectrumReady = screen == SCREEN_SPECTRUM && spectrumResult(spectrumMoment) != nullptr;
    v.spectrumFailed = !(screen == SCREEN_SPECTRUM && !v.spectrumReady && spectrumFailed(spectrumMoment)) ? 0
                       : spectrumUnreadable(spectrumMoment) ? SPECTRUM_FAILED_UNREADABLE : SPECTRUM_FAILED_MEMORY;
    v.spectrumProgress = screen == SCREEN_SPECTRUM && !v.spectrumReady ? spectrumProgress(spectrumMoment) / 10 * 10 : 0;
    v.spectrumView = spectrumView;
    v.spectrumContrast = spectrumContrast;
    v.spectrumScale = spectrumScale;
    v.guide = showGuide;
    v.sleepBare = sleepBare;
    v.sleepIntro = sleepIntro;
    v.settingsAdvanced = settingsAdvanced;
    v.quickRecord = quickRecordScreen;
    v.libraryCount = libraryCount();
    v.readerPage = readerPage;
    if (v.screen == SCREEN_SCHEDULE_EDIT) {
        v.editDay = editDay;
        v.editTime = editTime;
        v.editSeconds = editSeconds;
        v.editRepeat = editRepeat;
        v.editEvery = editEvery;
        v.editSpan = editSpan;
        v.editMerge = editMerge;
        v.editPart = editPart;
        v.editChanging = editOriginal != 0;
    }
    if (v.screen == SCREEN_DETECTOR) {
        v.detectorMode = audioDetectorMode();
        v.detectorKHz = audioDetectorKHz();
        v.detectorSlower = audioDetectorSlower();
        v.detectorRecording = audioDetectorRecording();
    }

    // Playback: the playhead moves in steps (a bar of the list's waveform, a
    // hundredth of the analysis plot), and the elapsed time and the speed are
    // taken along with it. A new step or speed redraws the screen, but never
    // sooner than PLAY_STEP_MIN_MS after the last time: each redraw is half a
    // second of work and one more partial refresh for the panel. All of it
    // only on the screens that draw a playhead; elsewhere a moment plays
    // without changing the picture.
    static uint32_t playSampledAt = 0;
    static int playSeconds = 0, speedTenths = 10, playStep = 0, sampledIndex = -1, sampledSteps = 0;
    bool analysis = v.screen == SCREEN_SPECTRUM;
    int steps = analysis ? (v.spectrumView == VIEW_SPECTROGRAM ? ANALYSIS_PLAY_STEPS : 0)
              : v.screen == SCREEN_LIST || v.screen == SCREEN_DAY ? WAVEFORM_BINS : 0;
    Moment playing;
    if (v.audio != AUDIO_PLAYING || steps == 0 || !momentGet(v.playingIndex, playing) || playing.length == 0) {
        sampledIndex = -1;
        playSeconds = playStep = 0;
        speedTenths = 10;
    } else {
        float seconds = audioPlaybackSeconds();
        uint32_t rate = playing.sampleRate ? playing.sampleRate : SAMPLE_RATE;
        int step = constrain((int)(seconds * rate / playing.length * steps), 0, steps);
        int speed = analysis ? 10 : (int)roundf(audioPlaybackSpeed() * 10); // the analysis screen shows no speed
        bool first = v.playingIndex != sampledIndex || steps != sampledSteps; // playback, or this screen's playhead, just began
        if (first || ((step != playStep || speed != speedTenths) && millis() - playSampledAt >= PLAY_STEP_MIN_MS)) {
            playSampledAt = millis();
            sampledIndex = v.playingIndex;
            sampledSteps = steps;
            playSeconds = (int)seconds;
            speedTenths = speed;
            playStep = step;
        }
    }
    v.playSeconds = playSeconds;
    v.speedTenths = speedTenths;
    v.playStep = playStep;
    return v;
}

// --- Drawing helpers ---

static void formatTime(char *buf, size_t len, int seconds) {
    snprintf(buf, len, "%d:%02d", seconds / 60, seconds % 60);
}

// "1h 23m", "1m 15s", "40s": units spelt out, so it can't be read as a clock time
static void formatTimeLeft(char *buf, size_t len, int seconds) {
    if (seconds >= 3600) snprintf(buf, len, "%dh %02dm", seconds / 3600, seconds / 60 % 60);
    else if (seconds >= 60) snprintf(buf, len, "%dm %02ds", seconds / 60, seconds % 60);
    else snprintf(buf, len, "%ds", seconds);
}

// strftime of a UTC time in local time, without the leading space of %e
static void formatLocal(char *buf, size_t len, const char *format, time_t t) {
    tm local;
    localtime_r(&t, &local);
    strftime(buf, len, format, &local);
    if (buf[0] == ' ') memmove(buf, buf + 1, strlen(buf));
}

static void formatBytes(char *buf, size_t len, uint64_t bytes) {
    if (bytes >= (1ULL << 30)) snprintf(buf, len, "%.1f GB", bytes / 1073741824.0);
    else snprintf(buf, len, "%llu MB", bytes >> 20);
}

static int textWidthOn(Adafruit_GFX &gfx, const GFXfont *font, const char *text) {
    int16_t x1, y1;
    uint16_t w, h;
    gfx.setFont(font);
    gfx.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    return x1 + w;
}

static int textWidth(const GFXfont *font, const char *text) { return textWidthOn(*canvas, font, text); }

// For the reader's layout, which runs on the loop task while the display task
// may be drawing: measuring sets the canvas font, so it gets a canvas of its own
static int measureWidth(const GFXfont *font, const char *text) {
    static GFXcanvas1 ruler(1, 1);
    ruler.setTextWrap(false); // or it would wrap at its own edge and measure short
    return textWidthOn(ruler, font, text);
}

// y is the text baseline
static void drawText(int x, int y, const GFXfont *font, const char *text, uint16_t color) {
    canvas->setFont(font);
    canvas->setTextColor(color);
    canvas->setCursor(x, y);
    canvas->print(text);
}

static void drawTextRight(int right, int y, const GFXfont *font, const char *text, uint16_t color) {
    drawText(right - textWidth(font, text), y, font, text, color);
}

static void drawTextCentered(int cx, int y, const GFXfont *font, const char *text, uint16_t color) {
    drawText(cx - textWidth(font, text) / 2, y, font, text, color);
}

// Word-wrapped, centred on x or (centred false) starting at it; returns the
// baseline after the last line. With draw false it only measures.
static int drawWrapped(int x, int y, int maxWidth, int lineHeight, const GFXfont *font, const char *text,
                       bool draw = true, bool centred = true) {
    char line[96];
    const char *p = text;
    while (*p) {
        // Take as many words as fit
        int len = 0, fit = 0;
        while (p[len]) {
            int end = len;
            while (p[end] && p[end] != ' ') end++;
            if (end >= (int)sizeof(line)) break;
            memcpy(line, p, end);
            line[end] = 0;
            if (fit > 0 && textWidth(font, line) > maxWidth) break;
            fit = end;
            len = p[end] ? end + 1 : end;
        }
        if (fit == 0) fit = len = strlen(p) < sizeof(line) ? strlen(p) : sizeof(line) - 1;
        memcpy(line, p, fit);
        line[fit] = 0;
        if (draw && centred) drawTextCentered(x, y, font, line, INK);
        else if (draw) drawText(x, y, font, line, INK);
        y += lineHeight;
        p += len;
    }
    return y;
}

static void dottedLine(int x0, int x1, int y) {
    for (int x = x0; x <= x1; x += 4) canvas->drawPixel(x, y, INK);
}

// Arc of a thick circle outline, angles in degrees clockwise from 3 o'clock
static void drawArc(int cx, int cy, int r, int fromDeg, int toDeg, int thickness, uint16_t c) {
    for (int t = 0; t < thickness; t++) {
        float rr = r - t;
        int steps = max(8, (int)(rr * (toDeg - fromDeg) / 40));
        for (int i = 0; i <= steps; i++) {
            float a = (fromDeg + (toDeg - fromDeg) * (float)i / steps) * (float)M_PI / 180;
            canvas->drawPixel(cx + (int)roundf(rr * cosf(a)), cy + (int)roundf(rr * sinf(a)), c);
        }
    }
}

static void iconPlay(int cx, int cy, uint16_t c) {
    canvas->fillTriangle(cx - 6, cy - 9, cx - 6, cy + 9, cx + 9, cy, c);
}

static void iconStop(int cx, int cy, uint16_t c) {
    canvas->fillRect(cx - 7, cy - 7, 15, 15, c);
}

static void iconRecord(int cx, int cy, uint16_t c) {
    canvas->drawCircle(cx, cy, 11, c);
    canvas->drawCircle(cx, cy, 10, c);
    canvas->fillCircle(cx, cy, 6, c);
}

static void iconUpDown(int cx, int cy, uint16_t c) {
    canvas->fillTriangle(cx - 6, cy - 3, cx + 6, cy - 3, cx, cy - 10, c);
    canvas->fillTriangle(cx - 6, cy + 3, cx + 6, cy + 3, cx, cy + 10, c);
}

// The rocker pressed in: a dot for a short press, a pill for holding it
static void iconPress(int cx, int cy) { canvas->fillCircle(cx, cy, 6, INK); }
static void iconHold(int x, int cy) { canvas->fillRoundRect(x, cy - 6, 26, 13, 6, INK); }

static void iconBolt(int cx, int cy) {
    canvas->fillTriangle(cx + 2, cy - 10, cx - 5, cy + 1, cx + 1, cy + 1, INK);
    canvas->fillTriangle(cx - 1, cy - 1, cx + 5, cy - 1, cx - 2, cy + 10, INK);
}

// Returns the icon's left edge
static int iconSdCard(int right, int cy, int scale = 1) {
    const int w = 16 * scale, h = 20 * scale;
    int x = right - w, y = cy - h / 2;
    canvas->fillRect(x, y, w, h, INK);
    canvas->fillTriangle(x + w - 6 * scale, y, x + w, y, x + w, y + 6 * scale, PAPER); // clipped corner
    for (int i = 0; i < 3; i++) canvas->fillRect(x + (3 + 3 * i) * scale, y + 3 * scale, 2 * scale, 5 * scale, PAPER);
    return x;
}

// The card struck through: it was there and has stopped answering
static int iconSdCardGone(int right, int cy) {
    int x = iconSdCard(right, cy);
    for (int t = -3; t <= 3; t++) { // an ink stroke with paper either side, so it shows across the card
        canvas->drawLine(x - 3, cy + 11 + t, x + 18, cy - 12 + t, abs(t) <= 1 ? INK : PAPER);
    }
    return x - 3;
}

static void iconStar(int cx, int cy, int r, uint16_t c = INK) {
    canvas->fillTriangle(cx - r, cy, cx + r, cy, cx, cy - r / 3, c);
    canvas->fillTriangle(cx - r, cy, cx + r, cy, cx, cy + r / 3, c);
    canvas->fillTriangle(cx, cy - r, cx, cy + r, cx - r / 3, cy, c);
    canvas->fillTriangle(cx, cy - r, cx, cy + r, cx + r / 3, cy, c);
}

static void iconTrash(int cx, int cy) {
    canvas->fillRoundRect(cx - 28, cy - 34, 56, 6, 2, INK); // lid
    canvas->fillRect(cx - 9, cy - 40, 18, 6, INK);           // handle
    for (int i = 0; i < 3; i++) canvas->drawRect(cx - 22 + i, cy - 22 + i, 44 - 2 * i, 56 - 2 * i, INK);
    for (int dx = -10; dx <= 10; dx += 10) canvas->fillRect(cx + dx - 1, cy - 12, 3, 36, INK);
}

static void iconBook(int cx, int cy, uint16_t fg, uint16_t bg) {
    // An open book: two pages meeting at the spine
    canvas->fillRoundRect(cx - 12, cy - 8, 11, 17, 2, fg);
    canvas->fillRoundRect(cx + 1, cy - 8, 11, 17, 2, fg);
    canvas->fillRect(cx - 1, cy - 9, 2, 19, bg);
    for (int i = 0; i < 3; i++) {
        canvas->drawFastHLine(cx - 9, cy - 4 + i * 4, 6, bg);
        canvas->drawFastHLine(cx + 3, cy - 4 + i * 4, 6, bg);
    }
}

static void iconCalendar(int cx, int cy, uint16_t fg, uint16_t bg) {
    int x = cx - 12, y = cy - 10;
    canvas->fillRoundRect(x, y, 24, 22, 3, fg);
    canvas->fillRect(x + 2, y + 7, 20, 13, bg);
    canvas->fillRect(x + 5, y - 3, 3, 6, fg); // rings
    canvas->fillRect(x + 16, y - 3, 3, 6, fg);
    for (int r = 0; r < 2; r++) {
        for (int c = 0; c < 3; c++) canvas->fillRect(x + 5 + c * 6, y + 10 + r * 5, 3, 3, fg);
    }
}

// Ultrasound: a bat
static void iconUltrasound(int cx, int cy, uint16_t fg, uint16_t bg) {
    (void)bg;
    canvas->drawXBitmap(cx - IconRowUltrasoundSize / 2, cy - IconRowUltrasoundSize / 2, IconRowUltrasound, IconRowUltrasoundSize, IconRowUltrasoundSize, fg);
}

// Bars of a spectrum, for frequency analysis
static void iconBars(int cx, int cy, int r, uint16_t c) {
    const int heights[5] = {5, 10, 7, 12, 4}; // of 12
    for (int i = 0; i < 5; i++) {
        int h = heights[i] * r * 2 / 12;
        canvas->fillRect(cx - r + i * r * 2 / 5, cy + r - h, max(2, r * 2 / 5 - 2), h, c);
    }
}

static void iconClock(int cx, int cy, int r, uint16_t c) {
    drawArc(cx, cy, r, 0, 360, max(2, r / 5), c);
    canvas->fillRect(cx - 1, cy - r * 6 / 10, 3, r * 6 / 10 + 1, c); // minute hand, at twelve
    canvas->fillRect(cx, cy - 1, r * 45 / 100, 3, c);                // hour hand, at three
}

// "in 3 h 12 min", for something `seconds` from now
static void formatIn(char *buf, size_t len, int64_t seconds) {
    if (seconds <= 0) snprintf(buf, len, "now");
    else if (seconds < 60) snprintf(buf, len, "in under a minute");
    else if (seconds < 3600) snprintf(buf, len, "in %d min", (int)(seconds / 60));
    else if (seconds < 48 * 3600) snprintf(buf, len, "in %d h %d min", (int)(seconds / 3600), (int)(seconds / 60 % 60));
    else snprintf(buf, len, "in %d days", (int)(seconds / 86400));
}

// "12 h", "1 h 30 min", "5 min", "45 s": how long a scheduled recording is to
// last, in the words the web interface has for it
static void formatLength(char *buf, size_t len, int seconds) {
    if (seconds >= 3600 && seconds % 3600 >= 60) snprintf(buf, len, "%d h %d min", seconds / 3600, seconds % 3600 / 60);
    else if (seconds >= 3600) snprintf(buf, len, "%d h", seconds / 3600);
    else if (seconds >= 60 && seconds % 60) snprintf(buf, len, "%d min %d s", seconds / 60, seconds % 60);
    else if (seconds >= 60) snprintf(buf, len, "%d min", seconds / 60);
    else snprintf(buf, len, "%d s", seconds);
}

static void iconWifi(int cx, int cy) { canvas->drawXBitmap(cx - IconWifiSize / 2, cy - IconWifiSize / 2, IconWifi, IconWifiSize, IconWifiSize, INK); }

// A category's icon (CategoryIcon); r is about half the icon's size
static void iconCategory(int icon, int cx, int cy, int r, uint16_t c) {
    uint16_t hole = c == INK ? PAPER : INK;
    int thick = max(2, r / 6);
    switch (icon) {
    case ICON_PERSON: // head and shoulders
        canvas->fillCircle(cx, cy - r * 4 / 10, r * 4 / 10, c);
        canvas->fillRoundRect(cx - r * 8 / 10, cy + r / 10, r * 16 / 10, r * 9 / 10, r * 4 / 10, c);
        break;
    case ICON_TREE:
        canvas->fillTriangle(cx, cy - r, cx - r * 8 / 10, cy + r * 4 / 10, cx + r * 8 / 10, cy + r * 4 / 10, c);
        canvas->fillRect(cx - max(1, r / 6), cy + r * 4 / 10, max(2, r / 3), r * 6 / 10, c);
        break;
    case ICON_SMILEY:
        drawArc(cx, cy, r, 0, 360, thick, c);
        canvas->fillCircle(cx - r * 35 / 100, cy - r * 3 / 10, max(1, r / 7), c);
        canvas->fillCircle(cx + r * 35 / 100, cy - r * 3 / 10, max(1, r / 7), c);
        drawArc(cx, cy, r * 55 / 100, 25, 155, max(2, r / 7), c);
        break;
    case ICON_PALETTE:
        canvas->fillCircle(cx, cy, r, c);
        canvas->fillCircle(cx + r * 4 / 10, cy + r * 4 / 10, r * 25 / 100, hole);
        canvas->fillCircle(cx - r * 45 / 100, cy - r * 15 / 100, max(1, r / 6), hole);
        canvas->fillCircle(cx - r * 10 / 100, cy - r * 50 / 100, max(1, r / 6), hole);
        canvas->fillCircle(cx + r * 35 / 100, cy - r * 35 / 100, max(1, r / 6), hole);
        break;
    case ICON_WAVE: // two sine periods
        for (int x = -r; x <= r; x++) {
            int y = (int)roundf(sinf((float)x / r * 2 * (float)M_PI) * r * 0.45f);
            canvas->fillRect(cx + x, cy + y - thick / 2, 1, thick, c);
        }
        break;
    case ICON_NOTE: // an eighth note
        canvas->fillCircle(cx - r * 3 / 10, cy + r * 55 / 100, r * 38 / 100, c);
        canvas->fillRect(cx - r * 3 / 10 + r * 38 / 100 - thick, cy - r, thick, r * 16 / 10, c);
        canvas->fillTriangle(cx + r * 8 / 100, cy - r, cx + r * 8 / 100, cy - r * 4 / 10, cx + r * 7 / 10, cy - r * 3 / 10, c);
        break;
    case ICON_HEART:
        canvas->fillCircle(cx - r * 45 / 100, cy - r * 25 / 100, r * 48 / 100, c);
        canvas->fillCircle(cx + r * 45 / 100, cy - r * 25 / 100, r * 48 / 100, c);
        canvas->fillTriangle(cx - r * 92 / 100, cy - r * 10 / 100, cx + r * 92 / 100, cy - r * 10 / 100, cx, cy + r, c);
        break;
    case ICON_DROP:
        canvas->fillCircle(cx, cy + r * 3 / 10, r * 6 / 10, c);
        canvas->fillTriangle(cx, cy - r, cx - r * 57 / 100, cy + r * 15 / 100, cx + r * 57 / 100, cy + r * 15 / 100, c);
        break;
    case ICON_SUN:
        canvas->fillCircle(cx, cy, r * 45 / 100, c);
        for (int i = 0; i < 8; i++) {
            float a = i * (float)M_PI / 4;
            canvas->drawLine(cx + (int)(cosf(a) * r * 0.65f), cy + (int)(sinf(a) * r * 0.65f),
                             cx + (int)(cosf(a) * r), cy + (int)(sinf(a) * r), c);
        }
        break;
    default:
        iconStar(cx, cy, r, c);
        break;
    }
}

// The icon of the category a moment is tagged with
static void iconTag(int tag, int cx, int cy, int r, uint16_t c) {
    if (!tagShown(tag)) return;
    iconCategory(configCategory(tag).icon, cx, cy, r, c);
}

// Returns the battery's left edge
static int iconBattery(int right, int cy, int percent) {
    const int bodyW = 34, bodyH = 17, nubW = 3;
    int x = right - nubW - bodyW;
    int y = cy - bodyH / 2;
    canvas->drawRect(x, y, bodyW, bodyH, INK);
    canvas->drawRect(x + 1, y + 1, bodyW - 2, bodyH - 2, INK);
    canvas->fillRect(x + bodyW, cy - 4, nubW, 9, INK);
    int fill = (bodyW - 8) * constrain(percent, 0, 100) / 100;
    canvas->fillRect(x + 4, y + 4, fill, bodyH - 8, INK);
    return x;
}

enum HintIcon { HINT_UPDOWN, HINT_CLICK, HINT_HOLD_CLICK, HINT_PWR, HINT_BOOT };

// A key name in a rounded box, like a keycap. Returns its width.
static int drawKeycap(int x, int cy, const char *name) {
    int w = textWidth(&Text17, name) + 12;
    canvas->drawRoundRect(x, cy - 12, w, 24, 5, INK);
    drawText(x + 6, cy + 6, &Text17, name, INK);
    return w;
}

// Returns the hint's width
static int drawHint(int x, int cy, HintIcon icon, const char *label) {
    int start = x;
    switch (icon) {
    case HINT_UPDOWN:
        iconUpDown(x + 6, cy, INK);
        x += 20;
        break;
    case HINT_CLICK:
        iconPress(x + 10, cy);
        x += 26;
        break;
    case HINT_HOLD_CLICK:
        iconHold(x + 4, cy);
        x += 40;
        break;
    case HINT_PWR: // the board prints PWR and BOOT on these; people only need what they do
        x += drawKeycap(x, cy, "Sleep") + 8;
        break;
    case HINT_BOOT:
        x += drawKeycap(x, cy, "Settings") + 8;
        break;
    }
    drawText(x, cy + 7, &Text22, label, INK);
    return x - start + textWidth(&Text22, label);
}

// A header button: icon in a rounded box, filled when selected
static void drawHeaderButton(int x, int cy, int size, bool isSelected, void (*icon)(int, int, uint16_t, uint16_t)) {
    int y = cy - size / 2;
    uint16_t fg = isSelected ? PAPER : INK, bg = isSelected ? INK : PAPER;
    if (isSelected) canvas->fillRoundRect(x, y, size, size, 8, INK);
    else canvas->drawRoundRect(x, y, size, size, 8, INK);
    icon(x + size / 2, cy, fg, bg);
}

// --- Screen sections ---

// SD card, USB and battery, right-aligned at `right`; returns the left edge
// Header status text: one size and weight, on the title's baseline, with the
// icons centred on its lowercase letters
static const GFXfont *const STATUS_FONT = &Text22;
static const int TITLE_BASELINE = 40; // first header line; the second is SECOND_BASELINE
static const int SECOND_BASELINE = 74;
static const int HEADER_BUTTON = 34;  // calendar and Back buttons

static int drawStatus(int right, int baseline, const ViewState &v) {
    int x = right, cy = baseline - 8;
    char buf[8];
    if (v.battery >= 0) {
        x = iconBattery(x, cy, v.battery) - 8;
        snprintf(buf, sizeof(buf), "%d%%", v.battery);
        drawTextRight(x, baseline, STATUS_FONT, buf, INK);
        x -= textWidth(STATUS_FONT, buf) + 10;
    }
    if (v.usb) {
        iconBolt(x - 6, cy);
        x -= 22;
    }
    if (v.cardGone) x = iconSdCardGone(x, cy) - 10;
    else if (v.sdCard) x = iconSdCard(x, cy) - 10;
    return x;
}

// The largest of three fonts in which `text` is no wider than `maxWidth` (the
// smallest, if none is)
static const GFXfont *fittingFont(const char *text, int maxWidth, const GFXfont *large, const GFXfont *medium, const GFXfont *small) {
    if (textWidth(large, text) <= maxWidth) return large;
    return textWidth(medium, text) <= maxWidth ? medium : small;
}

// What the main screen has to say when something is wrong, in place of its
// line of moments and time left: a part that did not start (for as long as
// that lasts), or a recording that went wrong (for RESULT_MS). nullptr when
// all is well.
static const char *mainNotice(const ViewState &v) {
    if (!v.audioReady) return "Sound did not start: hold Sleep 10 s";
    if (!v.powerReady) return "Battery unknown: hold Sleep 10 s";
    // On the recording screen, which is drawn once and then left alone, a
    // line about an earlier recording would stand over this one to its end
    if (v.audio == AUDIO_RECORDING || v.audio == AUDIO_SAVING || v.quickRecord) return nullptr;
    switch (v.notice) {
    case AUDIO_NOTICE_CARD_FAILED: return "Card error: recording ended early";
    case AUDIO_NOTICE_NOT_SAVED: return "The recording could not be saved";
    case AUDIO_NOTICE_NO_CARD: return "The SD card stopped answering";
    default: return nullptr;
    }
}

// "27 Oct  18:23" in the status font
static void formatDateTime(char *buf, size_t len, const ViewState &v) {
    // Without a time (a new device, or the battery was empty or taken out) the
    // place of the date says so: it is the reminder to set the clock again
    if (v.clockMinute < 0) {
        snprintf(buf, len, "Clock not set");
        return;
    }
    char date[16], hhmm[8];
    time_t now = (time_t)v.clockMinute * 60;
    formatLocal(date, sizeof(date), "%e %b", now);
    formatLocal(hhmm, sizeof(hhmm), "%H:%M", now);
    snprintf(buf, len, "%s  %s", date, hhmm);
}

static void drawDateTime(const ViewState &v) {
    char buf[24];
    formatDateTime(buf, sizeof(buf), v);
    drawTextRight(SW - MARGIN, SECOND_BASELINE, STATUS_FONT, buf, INK);
}

// First line: name, date and time, battery. Second: moments, time left, and
// the calendar button.
static void drawMainHeader(const ViewState &v) {
    drawText(MARGIN, TITLE_BASELINE, &Bold22, "Zvukopis", INK);
    int statusLeft = drawStatus(SW - MARGIN, TITLE_BASELINE, v);
    char when[24];
    formatDateTime(when, sizeof(when), v);
    int titleRight = MARGIN + textWidth(&Bold22, "Zvukopis");
    drawTextCentered((titleRight + statusLeft) / 2, TITLE_BASELINE, STATUS_FONT, when, INK);

    // The calendar has nothing to show until there are moments
    int buttonsLeft = SW - MARGIN;
    if (v.momentCount > 0 || v.selected == ROW_CALENDAR) {
        buttonsLeft -= HEADER_BUTTON;
        drawHeaderButton(buttonsLeft, SECOND_BASELINE - 7, HEADER_BUTTON, v.selected == ROW_CALENDAR, iconCalendar);
        buttonsLeft -= 8;
    }
    if (v.libraryCount > 0) {
        buttonsLeft -= HEADER_BUTTON;
        drawHeaderButton(buttonsLeft, SECOND_BASELINE - 7, HEADER_BUTTON, v.selected == ROW_LIBRARY, iconBook);
        buttonsLeft -= 8;
    }
    if (audioDetectorAvailable()) {
        buttonsLeft -= HEADER_BUTTON;
        drawHeaderButton(buttonsLeft, SECOND_BASELINE - 7, HEADER_BUTTON, v.selected == ROW_DETECTOR, iconUltrasound);
    }
    canvas->fillRect(MARGIN, HEADER_LINE_Y, SW - 2 * MARGIN, 2, INK);

    const char *notice = mainNotice(v);
    if (notice) {
        drawText(MARGIN, SECOND_BASELINE, fittingFont(notice, buttonsLeft - 10 - MARGIN, &Text22, &Text17, &Text17), notice, INK);
        return;
    }
    char buf[40];
    // "2 moments  •  3:04 left"
    if (v.momentCount == 1) snprintf(buf, sizeof(buf), "1 moment");
    else snprintf(buf, sizeof(buf), "%d moments", v.momentCount);
    drawText(MARGIN, SECOND_BASELINE, &Text22, buf, INK);
    int x = MARGIN + textWidth(&Text22, buf) + 14;
    canvas->fillCircle(x, SECOND_BASELINE - 6, 2, INK);
    if (v.listFull) {
        snprintf(buf, sizeof(buf), "list full"); // not the card: the list holds no more than MAX_MOMENTS
    } else if (v.secondsLeft < 1) {
        snprintf(buf, sizeof(buf), v.sdCard ? "card full" : "memory full");
    } else {
        char left[16];
        formatTimeLeft(left, sizeof(left), v.secondsLeft);
        snprintf(buf, sizeof(buf), "%s to record", left);
        if (x + 14 + textWidth(&Text22, buf) > buttonsLeft - 8) snprintf(buf, sizeof(buf), "%s left", left); // beside the three buttons
    }
    drawText(x + 14, SECOND_BASELINE, &Text22, buf, INK);
}

// Back button and title; a subtitle and the clock below
static void drawSubHeader(const ViewState &v, const char *title, const char *subtitle, bool canGoBack = true) {
    int x = MARGIN;
    if (canGoBack) {
        bool isSelected = v.selected == ROW_BACK;
        const int w = 86, y = TITLE_BASELINE - 8 - HEADER_BUTTON / 2;
        uint16_t fg = isSelected ? PAPER : INK;
        if (isSelected) canvas->fillRoundRect(x, y, w, HEADER_BUTTON, 8, INK);
        else canvas->drawRoundRect(x, y, w, HEADER_BUTTON, 8, INK);
        canvas->fillTriangle(x + 11, y + 17, x + 20, y + 9, x + 20, y + 25, fg);
        drawText(x + 27, TITLE_BASELINE, &Text22, "Back", fg);
        x += w + 12;
    }
    drawText(x, TITLE_BASELINE, &Bold22, title, INK);
    drawStatus(SW - MARGIN, TITLE_BASELINE, v);
    if (subtitle) drawText(MARGIN, SECOND_BASELINE, &Text22, subtitle, INK);
    // The clock shares the line with the subtitle; a long subtitle wins
    char clock[24];
    formatDateTime(clock, sizeof(clock), v);
    if (!subtitle || textWidth(&Text22, subtitle) + 16 + textWidth(STATUS_FONT, clock) <= SW - 2 * MARGIN) drawDateTime(v);
    canvas->fillRect(MARGIN, HEADER_LINE_Y, SW - 2 * MARGIN, 2, INK);
}

static void drawNewRecordingRow(int y, uint16_t fg, bool isSelected, const ViewState &v) {
    int cy = y + ROW_H / 2;
    if (v.momentCount == 0) {
        // First time: the switch sits beside this row, so the row points at it
        canvas->fillTriangle(MARGIN - 6, cy, MARGIN + 10, cy - 10, MARGIN + 10, cy + 10, fg);
        canvas->fillRect(MARGIN + 10, cy - 3, 16, 7, fg);
        iconRecord(MARGIN + 56, cy, fg);
        drawText(MARGIN + 86, cy + 8, &Bold22, "Press in to record", fg);
        return;
    }
    iconRecord(MARGIN + 14, cy, fg);
    drawText(MARGIN + 44, cy + 8, &Bold22, "New recording", fg);
    // Why pressing in would do nothing
    const char *why = v.listFull ? "list full: delete some" : v.secondsLeft >= 1 ? nullptr : v.sdCard ? "card full" : "memory full";
    if (isSelected && why) drawTextRight(SW - MARGIN, cy + 8, &Text22, why, fg);
}

// "every 15 min", "every hour", "every 2 hours": the interval of recordings at intervals
static void formatEvery(char *buf, size_t len, int minutes, bool capital) {
    if (minutes == 60) snprintf(buf, len, "%cvery hour", capital ? 'E' : 'e');
    else if (minutes > 60 && minutes % 60 == 0) snprintf(buf, len, "%cvery %d hours", capital ? 'E' : 'e', minutes / 60);
    else snprintf(buf, len, "%cvery %d min", capital ? 'E' : 'e', minutes);
}

// When the next scheduled recording is, and how long it lasts
static void drawNextScheduledRow(int y, uint16_t fg, const ViewState &v) {
    int lineY = y + 40;
    iconClock(MARGIN + 14, lineY - 8, 11, fg);
    drawText(MARGIN + 44, lineY, &Bold22, "Next recording", fg);
    Schedule next;
    int index;
    char buf[48];
    if (v.nextScheduleMinute < 0 || !scheduleNext(time(nullptr), next, index)) {
        drawText(MARGIN + 44, y + 70, &Text17, v.clockMinute < 0 ? "Set the clock for these to run" : "", fg);
        return;
    }
    char in[24];
    formatIn(in, sizeof(in), next.start - (int64_t)v.clockMinute * 60);
    drawTextRight(SW - MARGIN, lineY, &Text22, in, fg);
    char when[24], length[12];
    formatLocal(when, sizeof(when), "%a %e %b, %H:%M", (time_t)next.start);
    formatTime(length, sizeof(length), next.seconds);
    char every[20] = "every day";
    if (scheduleAtIntervals(next)) formatEvery(every, sizeof(every), next.everyMinutes, false);
    snprintf(buf, sizeof(buf), "%s  -  %s%s%s", when, length, next.repeat != REPEAT_ONCE ? "  -  " : "", next.repeat != REPEAT_ONCE ? every : "");
    drawText(MARGIN + 44, y + 70, &Text17, buf, fg);
    if (v.scheduleCount > 1) {
        snprintf(buf, sizeof(buf), "+%d more", v.scheduleCount - 1);
        drawTextRight(SW - MARGIN, y + 70, &Text17, buf, fg);
    }
}

// Two lines: name, date and tag, duration; then a waveform. While playing,
// the part not yet played is drawn as hairlines, with a playhead.
static void drawMomentRow(int index, int y, uint16_t fg, const ViewState &v, bool showDate) {
    Moment moment;
    if (!momentGet(index, moment)) return;
    bool playing = v.audio == AUDIO_PLAYING && v.playingIndex == index;

    int lineY = y + 40;
    if (playing) iconStop(MARGIN + 14, lineY - 8, fg);
    else iconPlay(MARGIN + 14, lineY - 8, fg);

    char buf[32];
    char total[12];
    formatTime(total, sizeof(total), momentSeconds(moment));
    momentName(moment, buf, sizeof(buf));
    drawText(MARGIN + 44, lineY, &Bold22, buf, fg);
    const int nameEnd = MARGIN + 44 + textWidth(&Bold22, buf);
    int x = nameEnd + 12;
    if (moment.recordedAt && !playing) { // while playing, the speed takes its place
        // After the long name of an ultrasonic moment there is room for the day or the minute only, or for neither
        const int right = SW - MARGIN - textWidth(&Mono22, total) - 10 - (tagShown(moment.tag) ? 36 : 0);
        const char *const formats[2] = {showDate ? "%e %b %H:%M" : "%H:%M:%S", showDate ? "%e %b" : "%H:%M"};
        for (const char *format : formats) {
            formatLocal(buf, sizeof(buf), format, moment.recordedAt);
            if (x + textWidth(&Text22, buf) > right) continue;
            drawText(x, lineY, &Text22, buf, fg);
            x += textWidth(&Text22, buf) + 14;
            break;
        }
    }
    if (tagShown(moment.tag)) iconTag(moment.tag, x + 11, lineY - 8, 11, fg); // reads as part of the description

    if (playing) {
        char elapsed[12];
        formatTime(elapsed, sizeof(elapsed), v.playSeconds);
        if (v.speedTenths != 10) {
            int tenths = abs(v.speedTenths);
            snprintf(buf, sizeof(buf), "%s%d.%dx  %s", v.speedTenths < 0 ? "-" : "", tenths / 10, tenths % 10, elapsed);
        } else {
            snprintf(buf, sizeof(buf), "%s / %s", elapsed, total);
        }
        if (SW - MARGIN - textWidth(&Mono22, buf) < nameEnd + 10) strlcpy(buf, elapsed, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%s", total);
    }
    drawTextRight(SW - MARGIN, lineY, &Mono22, buf, fg);

    int waveY = y + 68;
    int progressBin = playing ? constrain(v.playStep, 0, WAVEFORM_BINS) : WAVEFORM_BINS; // on these screens a step is a bar
    for (int b = 0; b < WAVEFORM_BINS; b++) {
        int bx = WAVE_X + b * WAVE_PITCH;
        int h = 1 + moment.waveform[b] * WAVE_HALF_H / 255;
        if (b < progressBin) canvas->fillRect(bx, waveY - h, 3, 2 * h + 1, fg); // played: full bar
        else canvas->fillRect(bx + 1, waveY - h, 1, 2 * h + 1, fg);             // still to come: hairline
    }
    if (playing) { // playhead, like the one on the analysis screen
        int px = WAVE_X + progressBin * WAVE_PITCH - 1;
        canvas->fillRect(px, waveY - WAVE_HALF_H - 4, 3, 2 * WAVE_HALF_H + 9, fg);
    }
}

// Scrolling rows. Row r is New recording (main list, r == 0) or a moment.
// The selected row is white on a black bar. The row of the moment that plays
// is black on white inside an outline of the bar's shape instead: the screen
// refreshes again and again while it plays, and a large black area is where
// the greying of those partial refreshes shows first.
static void drawRows(const ViewState &v, int rows, bool withNewRecording, const int *dayMoments) {
    static int scrollTop = 0;
    int sel = max(0, v.selected);
    if (sel < scrollTop) scrollTop = sel;
    if (sel >= scrollTop + VISIBLE_ROWS) scrollTop = sel - VISIBLE_ROWS + 1;
    scrollTop = constrain(scrollTop, 0, max(0, rows - VISIBLE_ROWS));

    int first = firstMomentRow(v.scheduleCount > 0);
    auto momentOfRow = [&](int row) { // list position of the row's moment, -1 for the rows that are none
        if (row < 0 || row >= rows) return -1;
        return !withNewRecording ? dayMoments[row] : row >= first ? row - first : -1;
    };
    auto plays = [&](int row) { return v.audio == AUDIO_PLAYING && momentOfRow(row) >= 0 && momentOfRow(row) == v.playingIndex; };

    for (int i = 0; i < VISIBLE_ROWS && scrollTop + i < rows; i++) {
        int row = scrollTop + i;
        int y = LIST_TOP + i * ROW_H;
        bool isSelected = row == v.selected, isPlaying = plays(row);
        uint16_t fg = isSelected && !isPlaying ? PAPER : INK;
        const int barX = MARGIN - 12, barY = y + 4, barW = SW - 2 * MARGIN + 24, barH = ROW_H - 8, outline = 3;
        if (isSelected || isPlaying) canvas->fillRoundRect(barX, barY, barW, barH, 12, INK);
        if (isPlaying) canvas->fillRoundRect(barX + outline, barY + outline, barW - 2 * outline, barH - 2 * outline, 12 - outline, PAPER);

        if (withNewRecording && row == 0) drawNewRecordingRow(y, fg, isSelected, v);
        else if (withNewRecording && row < first) drawNextScheduledRow(y, fg, v);
        else drawMomentRow(momentOfRow(row), y, fg, v, withNewRecording);

        bool nextFramed = row + 1 == v.selected || plays(row + 1);
        if (!isSelected && !isPlaying && !nextFramed && i < VISIBLE_ROWS - 1 && row + 1 < rows) {
            dottedLine(MARGIN, SW - MARGIN, y + ROW_H);
        }
    }

    // Scroll indicators above and below the list
    int cx = SW / 2;
    if (scrollTop > 0) canvas->fillTriangle(cx - 8, LIST_TOP - 3, cx + 8, LIST_TOP - 3, cx, LIST_TOP - 11, INK);
    if (scrollTop + VISIBLE_ROWS < rows) {
        int bottom = LIST_TOP + VISIBLE_ROWS * ROW_H;
        canvas->fillTriangle(cx - 8, bottom + 3, cx + 8, bottom + 3, cx, bottom + 11, INK);
    }
}

static void drawList(const ViewState &v) {
    drawMainHeader(v);
    int first = firstMomentRow(v.scheduleCount > 0);
    drawRows(v, first + v.momentCount, true, nullptr);
    if (v.momentCount == 0) {
        int cx = SW / 2, y = LIST_TOP + first * ROW_H + 110;
        drawTextCentered(cx, y, &Bold22, "No moments yet", INK);
        drawTextCentered(cx, y + 38, &Text22, "A moment is a recording:", INK);
        drawTextCentered(cx, y + 70, &Text22, "the sound of here and now.", INK);
    }
}

static void drawDay(const ViewState &v) {
    int n = momentsOnDay(v.calendarDay, displayDayMoments, MAX_MOMENTS);
    tm day = {};
    day.tm_year = v.calendarDay / 10000 - 1900;
    day.tm_mon = v.calendarDay / 100 % 100 - 1;
    day.tm_mday = v.calendarDay % 100;
    day.tm_hour = 12;
    mktime(&day); // fills in the weekday
    char title[24], subtitle[48];
    strftime(title, sizeof(title), "%a %e %b", &day);
    int seconds = 0;
    Moment moment;
    for (int i = 0; i < n; i++) {
        if (momentGet(displayDayMoments[i], moment)) seconds += momentSeconds(moment);
    }
    char total[12];
    formatTime(total, sizeof(total), seconds);
    snprintf(subtitle, sizeof(subtitle), "%d moment%s  -  %s", n, n == 1 ? "" : "s", total);
    drawSubHeader(v, title, subtitle);
    drawRows(v, n, false, displayDayMoments);
}

// Month grid around the chosen day; days with moments are bold with a bar
// under the number, the chosen one inverted
static void drawCalendar(const ViewState &v) {
    const DayIndex &index = daysWithMoments(displayDays);
    char subtitle[48];
    int total = 0;
    for (int d = 0; d < index.count; d++) total += index.days[d].count;
    bool clockSet = v.clockMinute >= 0;
    if (clockSet) snprintf(subtitle, sizeof(subtitle), "%d moment%s on %d day%s", total, total == 1 ? "" : "s",
                           index.count, index.count == 1 ? "" : "s");
    else snprintf(subtitle, sizeof(subtitle), "Clock not set: new moments undated");
    drawSubHeader(v, "Calendar", subtitle);

    int cx = SW / 2;
    if (index.count == 0) {
        if (!clockSet) {
            // The calendar can't work until it is
            drawTextCentered(cx, 300, &Bold22, "The clock isn't set", INK);
            drawTextCentered(cx, 338, &Text22, "Moments get no date until it is.", INK);
            drawTextCentered(cx, 366, &Text22, "Set it in Settings (Sync clock)", INK);
            drawTextCentered(cx, 394, &Text22, "or on the web interface.", INK);
        } else {
            drawTextCentered(cx, 300, &Bold22, "No dated moments yet", INK);
            drawTextCentered(cx, 338, &Text22, "Moments recorded without", INK);
            drawTextCentered(cx, 366, &Text22, "the clock set have no day", INK);
        }
        return;
    }
    int key = v.calendarDay;
    int year = key / 10000, month = key / 100 % 100;
    tm first = {};
    first.tm_year = year - 1900;
    first.tm_mon = month - 1;
    first.tm_mday = 1;
    first.tm_hour = 12;
    mktime(&first);
    char buf[48];
    strftime(buf, sizeof(buf), "%B %Y", &first);
    drawTextCentered(cx, 150, &Bold32, buf, INK);
    // Other months with moments, either side
    if (index.days[0].key / 100 < key / 100) canvas->fillTriangle(MARGIN, 140, MARGIN + 12, 130, MARGIN + 12, 150, INK);
    int todayKey = v.clockMinute >= 0 ? dayKey((time_t)v.clockMinute * 60) : 0;
    if (index.days[index.count - 1].key / 100 > key / 100 || (todayKey && todayKey / 100 > key / 100)) {
        canvas->fillTriangle(SW - MARGIN, 140, SW - MARGIN - 12, 130, SW - MARGIN - 12, 150, INK);
    }

    const int cellW = (SW - 2 * MARGIN) / 7, cellH = 62, gridTop = 196;
    const char *weekdays[7] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
    for (int c = 0; c < 7; c++) {
        drawTextCentered(MARGIN + c * cellW + cellW / 2, 184, &Text17, weekdays[c], INK);
    }
    int offset = (first.tm_wday + 6) % 7; // Monday first
    int daysInMonth = 31;
    while (daysInMonth > 28) {
        tm probe = first;
        probe.tm_mday = daysInMonth;
        mktime(&probe);
        if (probe.tm_mon == month - 1) break;
        daysInMonth--;
    }
    int today = v.clockMinute >= 0 ? dayKey((time_t)v.clockMinute * 60) : 0;
    for (int d = 1; d <= daysInMonth; d++) {
        int cell = offset + d - 1;
        int x = MARGIN + cell % 7 * cellW, y = gridTop + cell / 7 * cellH;
        int dayCx = x + cellW / 2;
        int thisKey = key / 100 * 100 + d;
        int found = findDay(index, thisKey);
        bool chosen = thisKey == key && v.selected != ROW_BACK;
        uint16_t fg = INK;
        if (chosen) {
            canvas->fillRoundRect(x + 3, y + 2, cellW - 6, cellH - 4, 10, INK);
            fg = PAPER;
        } else if (thisKey == today) {
            canvas->drawRoundRect(x + 3, y + 2, cellW - 6, cellH - 4, 10, INK);
        }
        snprintf(buf, sizeof(buf), "%d", d);
        drawTextCentered(dayCx, y + 32, found >= 0 ? &Bold22 : &Text22, buf, fg);
        if (found >= 0) {
            // A dot per moment, up to four
            int dots = min(4, index.days[found].count);
            for (int i = 0; i < dots; i++) canvas->fillCircle(dayCx - (dots - 1) * 5 + i * 10, y + 46, 3, fg);
        }
    }

    // The chosen day
    int found = findDay(index, key);
    if (found < 0) return;
    const DayInfo &day = index.days[found];
    tm chosenDay = first;
    chosenDay.tm_mday = key % 100;
    mktime(&chosenDay);
    strftime(buf, sizeof(buf), "%A %e %B", &chosenDay);
    int y = gridTop + 6 * cellH + 34;
    drawText(MARGIN, y, &Bold22, buf, INK);
    char total2[12];
    formatTime(total2, sizeof(total2), day.seconds);
    snprintf(buf, sizeof(buf), "%d moment%s, %s", day.count, day.count == 1 ? "" : "s", total2);
    drawText(MARGIN, y + 30, &Text22, buf, INK);
    // The day's tags, from the right, as many as fit beside the text
    int x = SW - MARGIN - 12, leftLimit = MARGIN + textWidth(&Text22, buf) + 28;
    for (int t = configCategoryCount(); t > TAG_NONE && x > leftLimit; t--) {
        if (day.tags & (1 << t)) {
            iconTag(t, x, y + 12, 11, INK);
            x -= 30;
        }
    }
}

// The rows' icons (icons.h), in the order of SettingsRow
static const int ROW_ICON_SIZE = IconRowGainSize;
static const uint8_t *const ROW_ICONS[SET_ROWS] = {IconRowGain, IconRowNormalize, IconRowVarispeed, IconRowTilt, IconRowUltrasound, IconRowSchedule, IconRowWeb, IconRowHotspot, IconRowSync,
                                                   IconRowGuide, IconRowCardReader, IconRowUsbMic, IconRowFormat, IconRowUpdate, IconRowReset, IconRowAdvanced, IconRowSleepScreen, IconRowAnonymous, IconRowSpeaker, IconRowSweep, IconRowNormalize};

static void settingsRowText(SettingsRow row, const ViewState &v, const char *&title, char *detail, size_t len,
                            bool &enabled) {
    enabled = true;
    switch (row) {
    case SET_SYNC:
        title = "Sync clock";
        switch (v.clockSync) {
        case CLOCK_SYNCING: snprintf(detail, len, "Syncing..."); break;
        case CLOCK_SYNC_DONE: snprintf(detail, len, "Clock synced"); break;
        case CLOCK_SYNC_NO_WIFI: snprintf(detail, len, "Wi-Fi network not found"); break;
        case CLOCK_SYNC_FAILED: snprintf(detail, len, "No answer from the time server"); break;
        default:
            if (clockSyncAvailable()) snprintf(detail, len, "Time from the internet, over Wi-Fi");
            else snprintf(detail, len, "Add a Wi-Fi network on the web interface first");
            enabled = clockSyncAvailable();
            break;
        }
        break;
    case SET_GAIN:
        title = "Mic gain";
        if (v.gainSetting == GAIN_AUTO) snprintf(detail, len, "Auto, now %d dB", v.gainNow);
        else snprintf(detail, len, "%d dB", v.gainSetting);
        break;
    case SET_ULTRASOUND:
        title = "Ultrasound gain";
        if (v.detectorGain == GAIN_AUTO) snprintf(detail, len, "Auto: follows what you hear");
        else snprintf(detail, len, "%d dB", v.detectorGain);
        break;
    case SET_VARISPEED:
        title = "Varispeed";
        snprintf(detail, len, "Up to %dx, %s ramp%s", v.varispeedMax, varispeedRampName(v.varispeedRamp), v.varispeedHold ? ", keeps speed" : "");
        break;
    case SET_ADVANCED:
        title = "Advanced settings";
        snprintf(detail, len, "Varispeed, tilt, ultrasound, normalizing");
        break;
    case SET_SLEEP_SCREEN:
        title = "Sleep screen";
        snprintf(detail, len, v.sleepBare ? "Only the quote" : "With the name and the battery");
        break;
    case SET_EQTEST:
        title = "Speaker EQ test";
        if (v.eqTest < 0) snprintf(detail, len, "Plays music; up and down switch");
        else snprintf(detail, len, "%d of %d: %s", v.eqTest + 1, audioEqTestCount(), audioEqTestName());
        break;
    case SET_SPEAKER:
        title = "Speaker sound";
        snprintf(detail, len, v.speakerMode == SPEAKER_OPTIMIZED ? "Optimized sound: evened out, more bass" : v.speakerMode == SPEAKER_PLAIN ? "No EQ: the speaker as it is" : "Performer mode: no EQ, the loudest");
        break;
    case SET_SWEEP:
        title = "Speaker sweep";
        snprintf(detail, len, "Plays %d Hz to %d kHz in %d s", SWEEP_LOW_HZ, SWEEP_HIGH_HZ / 1000, SWEEP_SECONDS);
        break;
    case SET_ANONYMOUS:
        title = "Anonymous mode";
        snprintf(detail, len, v.anonymous ? "On: plain files, no date anywhere" : "Off: files say when and with what");
        break;
    case SET_NORMALIZE:
        title = "Normalize recordings";
        snprintf(detail, len, v.autoNormalize ? "On: new ones raised to -0.5 dBFS" : "Off; a moment's menu can still do it");
        break;
    case SET_TILT: {
        title = "Tilt control";
        TiltSettings tilt;
        memcpy(&tilt, v.tilt, sizeof(tilt));
        static const char *const roles[TILT_ROLE_COUNT] = {"nothing", "speed", "volume"};
        enabled = motionAvailable();
        if (!enabled) snprintf(detail, len, "No motion sensor found");
        else if (tilt.role[0] == TILT_OFF && tilt.role[1] == TILT_OFF) snprintf(detail, len, "Off");
        else snprintf(detail, len, "Sideways: %s, forward: %s", roles[tilt.role[0] % TILT_ROLE_COUNT], roles[tilt.role[1] % TILT_ROLE_COUNT]);
        break;
    }
    case SET_SCHEDULE:
        title = "Scheduled recordings";
        if (v.nextScheduleMinute >= 0) {
            char when[24];
            formatLocal(when, sizeof(when), "%a %e %b %H:%M", (time_t)v.nextScheduleMinute * 60);
            int n = scheduleCount();
            snprintf(detail, len, "Next %s%s", when, n > 1 ? "  (+ more)" : "");
        } else if (v.scheduleCount > 0) {
            snprintf(detail, len, "Set the clock for these to run"); // as the main list says it
        } else {
            snprintf(detail, len, "None; press in to add one");
        }
        break;
    case SET_WEB:
        title = "Web interface";
        snprintf(detail, len, "%s", wifiKnowsAny() ? "Moments, schedule, settings, on your Wi-Fi"
                                                  : "Set up Wi-Fi: scan the code it shows");
        break;
    case SET_HOTSPOT:
        title = "Web interface on own hotspot";
        snprintf(detail, len, "Zvukopis makes its own Wi-Fi network");
        break;
    case SET_GUIDE:
        title = "Button guide";
        snprintf(detail, len, v.guide ? "Shown at the bottom of every screen" : "Hidden; press in to show it again");
        break;
    case SET_CARD_READER:
        title = "USB card reader";
        enabled = (v.sdCard || v.cardUnreadable) && v.usb;
        snprintf(detail, len, !(v.sdCard || v.cardUnreadable) ? "No SD card"
                              : !v.usb                        ? "Connect USB to a computer first"
                                                              : "Open the SD card on the computer");
        break;
    case SET_USB_MIC:
        title = "USB microphone";
        enabled = v.usb;
        snprintf(detail, len, v.usb ? "Zvukopis becomes a microphone on the computer" : "Connect USB to a computer first");
        break;
    case SET_FORMAT:
        title = "Format SD card";
        enabled = (v.sdCard || v.cardUnreadable) && v.formatStatus != 2;
        if (v.formatStatus == 2) snprintf(detail, len, "Formatting...");
        else if (v.formatStatus == 1) snprintf(detail, len, "Formatted");
        else if (v.formatStatus == -1) snprintf(detail, len, "Formatting failed");
        else if (v.cardUnreadable) snprintf(detail, len, "The card can't be read: format it to use it");
        else if (!v.sdCard) snprintf(detail, len, "No SD card");
        else snprintf(detail, len, "Erases everything on the card");
        break;
    case SET_UPDATE:
        title = "Firmware update";
        snprintf(detail, len, "%s; press in for how", FIRMWARE_VERSION);
        break;
    case SET_RESET:
        title = "Reset settings";
        snprintf(detail, len, "Forgets Wi-Fi, tags, schedule, gain; moments stay");
        break;
    default:
        title = "";
        detail[0] = 0;
        break;
    }
}

static void drawSettings(const ViewState &v) {
    drawSubHeader(v, v.settingsAdvanced ? "Advanced" : "Settings", FIRMWARE_VERSION); // the firmware's version, with the date and time at the right
    const int rowH = 60, cardLine = 34;
    const int rows = settingsCount(v.settingsAdvanced);
    int visible = min(rows, (listBottom() - LIST_TOP - cardLine) / rowH);
    static int scrollTop = 0;
    static bool scrollAdvanced = false;
    if (scrollAdvanced != v.settingsAdvanced) { // the other list: from its top
        scrollAdvanced = v.settingsAdvanced;
        scrollTop = 0;
    }
    int sel = max(0, v.selected);
    if (sel < scrollTop) scrollTop = sel;
    if (sel >= scrollTop + visible) scrollTop = sel - visible + 1;
    scrollTop = constrain(scrollTop, 0, max(0, rows - visible));
    for (int i = 0; i < visible; i++) {
        int r = scrollTop + i, y = LIST_TOP + i * rowH;
        bool isSelected = r == v.selected;
        uint16_t fg = isSelected ? PAPER : INK;
        if (isSelected) canvas->fillRoundRect(MARGIN - 12, y + 4, SW - 2 * MARGIN + 24, rowH - 8, 12, INK);
        else if (i > 0 && r - 1 != v.selected) dottedLine(MARGIN, SW - MARGIN, y);
        const char *title;
        char detail[56];
        bool enabled;
        SettingsRow row = settingsRowAt(v.settingsAdvanced, r);
        settingsRowText(row, v, title, detail, sizeof(detail), enabled);
        canvas->drawXBitmap(MARGIN - 2, y + (rowH - ROW_ICON_SIZE) / 2, ROW_ICONS[row], ROW_ICON_SIZE, ROW_ICON_SIZE, fg);
        const int tx = MARGIN + ROW_ICON_SIZE + 10;
        drawText(tx, y + 27, enabled ? &Bold22 : &Text22, title, fg);
        drawText(tx, y + 48, &Text17, detail, fg);
    }

    // More rows below: a small arrow at the right edge
    if (scrollTop + visible < rows) {
        int ay = LIST_TOP + visible * rowH - 6;
        canvas->fillTriangle(SW - MARGIN - 16, ay - 8, SW - MARGIN, ay - 8, SW - MARGIN - 8, ay, INK);
    }
    if (scrollTop > 0) canvas->fillTriangle(SW - MARGIN - 16, LIST_TOP + 2, SW - MARGIN, LIST_TOP + 2, SW - MARGIN - 8, LIST_TOP - 6, INK);

    // Card and memory, under the main list only
    if (v.settingsAdvanced) return;
    int y = LIST_TOP + visible * rowH + 30;
    char buf[64], total[16], free[16];
    if (v.sdCard) {
        formatBytes(total, sizeof(total), storageTotalBytes());
        formatBytes(free, sizeof(free), storageFreeBytes());
        iconSdCard(MARGIN + 16, y - 6);
        snprintf(buf, sizeof(buf), "%s card, %s free", total, free);
        drawText(MARGIN + 30, y, &Text22, buf, INK);
    } else {
        drawText(MARGIN, y, &Text17, v.cardUnreadable ? "SD card found, but it can't be read (exFAT?): format it"
                                                   : "No SD card: moments stay in memory, lost on restart", INK);
    }
}

// A QR code, `size` pixels square at x, y (the screen around it is the quiet zone)
static struct {
    int x, y, size;
} qrTarget;

static void drawQrModules(esp_qrcode_handle_t qr) {
    int modules = esp_qrcode_get_size(qr);
    int scale = qrTarget.size / modules;
    int offset = (qrTarget.size - modules * scale) / 2;
    for (int my = 0; my < modules; my++) {
        for (int mx = 0; mx < modules; mx++) {
            if (esp_qrcode_get_module(qr, mx, my)) {
                canvas->fillRect(qrTarget.x + offset + mx * scale, qrTarget.y + offset + my * scale, scale, scale, INK);
            }
        }
    }
}

static void drawQr(const char *text, int x, int y, int size) {
    qrTarget = {x, y, size};
    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    cfg.display_func = drawQrModules;
    cfg.qrcode_ecc_level = ESP_QRCODE_ECC_MED;
    esp_qrcode_generate(&cfg, text);
}

// On its own hotspot: a QR code that joins it (phone camera), then the page
// opens by itself. On the usual network: a QR code with the page's address.
static void drawTransfer(const ViewState &v) {
    TransferInfo info = transferInfo();
    drawSubHeader(v, "Web interface", info.state == TRANSFER_READY && info.hotspot ? "Zvukopis's own Wi-Fi is on" : "Wi-Fi is on", false);
    int cx = SW / 2, y = 250;
    if (info.state != TRANSFER_READY) {
        iconWifi(cx, y);
        drawTextCentered(cx, y + 70, &Bold32, "Connecting...", INK);
        return;
    }
    const int qrSize = 232, qrY = 132, width = SW - 2 * MARGIN;
    char buf[112];
    // The page's address ends in the access key, when there is one: without
    // it the page stays shut. The lines take the largest font they fit in,
    // since names, passwords and addresses come in all lengths.
    char address[48], host[56];
    snprintf(address, sizeof(address), "http://%s%s%s", info.address, info.key[0] ? "/" : "", info.key);
    snprintf(host, sizeof(host), "or http://%s.local%s%s", info.host, info.key[0] ? "/" : "", info.key);
    y = qrY + qrSize + 40;
    if (info.hotspot) {
        const char *name = wifiHotspotName();
        snprintf(buf, sizeof(buf), "WIFI:T:WPA;S:%s;P:%s;;", name, info.password);
        drawQr(buf, cx - qrSize / 2, qrY, qrSize);
        drawTextCentered(cx, y, &Bold22, "Scan with a phone camera to join", INK);
        snprintf(buf, sizeof(buf), "or join  %s", name);
        drawTextCentered(cx, y + 32, fittingFont(buf, width, &Text22, &Text17, &Text17), buf, INK);
        snprintf(buf, sizeof(buf), "with the password  %s", info.password);
        if (textWidth(&Text17, buf) > width) { // a very long password gets a line to itself
            drawTextCentered(cx, y + 60, &Text22, "with the password", INK);
            y += 26;
            drawTextCentered(cx, y + 60, fittingFont(info.password, width, &Text22, &Text17, &Text17), info.password, INK);
        } else {
            drawTextCentered(cx, y + 60, fittingFont(buf, width, &Text22, &Text17, &Text17), buf, INK);
        }
        drawTextCentered(cx, y + 102, &Text22, "The page opens by itself, or go to", INK);
        drawTextCentered(cx, y + 144, fittingFont(address, width, &Bold32, &Bold27, &Bold22), address, INK);
        y += 184;
    } else {
        snprintf(buf, sizeof(buf), "http://%s/%s", info.address, info.key);
        drawQr(buf, cx - qrSize / 2, qrY, qrSize);
        drawTextCentered(cx, y, &Bold22, "Scan with a phone camera", INK);
        snprintf(buf, sizeof(buf), "or on  %s,  go to", info.network);
        drawTextCentered(cx, y + 32, fittingFont(buf, width, &Text22, &Text17, &Text17), buf, INK);
        drawTextCentered(cx, y + 74, fittingFont(address, width, &Bold32, &Bold27, &Bold22), address, INK);
        if (info.host[0]) drawTextCentered(cx, y + 116, fittingFont(host, width, &Text22, &Text17, &Text17), host, INK);
        y += 148;
    }
    if (v.transferRequests > 0) snprintf(buf, sizeof(buf), "%lu request%s served  -  ", v.transferRequests, v.transferRequests == 1 ? "" : "s");
    else buf[0] = 0;
    strlcat(buf, "stops after 10 min unused", sizeof(buf));
    drawTextCentered(cx, min(y, listBottom() - 12), &Text17, buf, INK);
}

// The schedule screen's first row: pressing in on it sets a recording up
// here on the device. When that can't be done, it says why.
static void drawScheduleAddRow(int y, uint16_t fg, const ViewState &v) {
    bool clockSet = v.clockMinute >= 0, full = v.scheduleCount >= MAX_SCHEDULES;
    const int cx = MARGIN + 14, cy = y + 25;
    canvas->fillRect(cx - 10, cy - 1, 21, 3, fg); // a plus
    canvas->fillRect(cx - 1, cy - 10, 3, 21, fg);
    drawText(MARGIN + 44, y + 33, clockSet && !full ? &Bold22 : &Text22, "Schedule a recording", fg);
    drawText(MARGIN + 44, y + 58, &Text17, !clockSet ? "Set the clock first: Settings, Sync clock"
                                           : full    ? "The schedule is full: remove one first"
                                                     : "Zvukopis wakes up and records at the time", fg);
}

// The row that adds a scheduled recording, then every one there is, soonest first
static void drawScheduleScreen(const ViewState &v) {
    char subtitle[32];
    snprintf(subtitle, sizeof(subtitle), "%d recording%s", v.scheduleCount, v.scheduleCount == 1 ? "" : "s");
    drawSubHeader(v, "Schedule", subtitle);
    int cx = SW / 2;
    const int rowH = 74, visible = (listBottom() - LIST_TOP - 4) / rowH, rows = 1 + v.scheduleCount;
    static int scrollTop = 0;
    int sel = max(0, v.selected);
    if (sel < scrollTop) scrollTop = sel;
    if (sel >= scrollTop + visible) scrollTop = sel - visible + 1;
    scrollTop = constrain(scrollTop, 0, max(0, rows - visible));

    for (int i = 0; i < visible && scrollTop + i < rows; i++) {
        int row = scrollTop + i, y = LIST_TOP + i * rowH;
        Schedule s;
        if (row > 0 && !scheduleGet(row - 1, s)) break;
        bool isSelected = row == v.selected;
        uint16_t fg = isSelected ? PAPER : INK;
        if (isSelected) canvas->fillRoundRect(MARGIN - 12, y + 4, SW - 2 * MARGIN + 24, rowH - 8, 12, INK);
        else if (i > 0 && row - 1 != v.selected) dottedLine(MARGIN, SW - MARGIN, y);
        if (row == 0) {
            drawScheduleAddRow(y, fg, v);
            continue;
        }

        char when[32], length[12], detail[64];
        if (scheduleAtIntervals(s)) {
            formatEvery(when, sizeof(when), s.everyMinutes, true);
            if (s.repeat == REPEAT_TIMELAPSE) strlcat(when, ", merged", sizeof(when));
        }
        else formatLocal(when, sizeof(when), s.repeat == REPEAT_DAILY ? "Every day, %H:%M:%S" : "%a %e %b, %H:%M:%S", (time_t)s.start);
        formatTime(length, sizeof(length), s.seconds);
        drawText(MARGIN, y + 33, &Bold22, when, fg);
        drawTextRight(SW - MARGIN, y + 33, &Mono22, length, fg);
        char in[24];
        formatIn(in, sizeof(in), v.clockMinute >= 0 ? s.start - (int64_t)v.clockMinute * 60 : 0);
        if (scheduleAtIntervals(s)) {
            // When the next one is, how many are still to come, and when the last one is
            char next[12], last[24];
            formatLocal(next, sizeof(next), "%H:%M", (time_t)s.start);
            formatLocal(last, sizeof(last), "%e %b %H:%M", (time_t)scheduleLastStart(s));
            snprintf(detail, sizeof(detail), "next %s, %d left, until %s", next, s.left, last);
        } else if (s.repeat == REPEAT_DAILY) {
            char next[24];
            formatLocal(next, sizeof(next), "%a %e %b", (time_t)s.start);
            snprintf(detail, sizeof(detail), "next on %s, %s", next, in);
        } else {
            snprintf(detail, sizeof(detail), "%s", v.clockMinute >= 0 ? in : "the clock isn't set");
        }
        drawText(MARGIN, y + 58, &Text17, detail, fg);
    }
    // More rows above (the first one among them) or below
    if (scrollTop > 0) canvas->fillTriangle(cx - 8, LIST_TOP - 3, cx + 8, LIST_TOP - 3, cx, LIST_TOP - 11, INK);
    if (scrollTop + visible < rows) {
        int bottom = LIST_TOP + visible * rowH;
        canvas->fillTriangle(cx - 8, bottom + 3, cx + 8, bottom + 3, cx, bottom + 11, INK);
    }
    if (v.scheduleCount == 0) {
        drawTextCentered(cx, 300, &Bold22, "Nothing scheduled", INK);
        drawTextCentered(cx, 338, &Text22, "The web interface can add them too,", INK);
        drawTextCentered(cx, 366, &Text22, "with a time to the second", INK);
    }
}

// A value of the schedule editor, centred in the `width` pixels from x. The
// one being adjusted is marked: dark on a light field in the row's dark bar
// (`pad` wider than the value, either side), with an arrow above and one
// below it for the two ways the rocker moves it.
static void drawEditValue(int x, int baseline, int width, int pad, const char *text, uint16_t fg, bool marked) {
    if (marked) {
        const int top = baseline - 25, h = 34, cx = x + width / 2;
        canvas->fillRoundRect(x - pad, top, width + 2 * pad, h, 8, PAPER);
        canvas->fillTriangle(cx - 9, top - 5, cx + 9, top - 5, cx, top - 13, PAPER);
        canvas->fillTriangle(cx - 9, top + h + 4, cx + 9, top + h + 4, cx, top + h + 12, PAPER);
    }
    drawText(x + (width - textWidth(&Text22, text)) / 2, baseline, &Text22, text, marked ? INK : fg);
}

// One scheduled recording, new or being changed: its day, time, length and
// whether it repeats, a row each as in Settings, and Save. The selected row
// is a dark bar; pressing in on a value marks it, and up and down then
// change it.
static void drawScheduleEdit(const ViewState &v) {
    drawSubHeader(v, "Schedule", v.editChanging ? "Change recording" : "New recording");
    static const char *const titles[EDIT_ROWS] = {"Day", "Time", "Length", "Repeat", "For", "Merge", "Save"};
    const int rowH = 80, right = SW - MARGIN;
    int64_t now = (int64_t)v.clockMinute * 60, start;
    EditCheck check = editCheck(v.editDay, v.editTime, v.editRepeat, v.editEvery, v.editSpan, v.editSeconds, now, start);
    for (int place = 0; place < editRowCount(v.editRepeat); place++) {
        int row = editRowAt(place, v.editRepeat);
        int y = LIST_TOP + place * rowH, baseline = y + 48;
        bool isSelected = place == v.selected, marked = isSelected && v.editPart != PART_NONE;
        if (isSelected) canvas->fillRoundRect(MARGIN - 12, y + 4, SW - 2 * MARGIN + 24, rowH - 8, 12, INK);
        else if (place > 0 && place - 1 != v.selected) dottedLine(MARGIN, SW - MARGIN, y);
        uint16_t fg = isSelected ? PAPER : INK;
        drawText(MARGIN, baseline, row == EDIT_SAVE && check != EDIT_OK ? &Text22 : &Bold22, titles[row], fg);

        char value[40];
        switch (row) {
        case EDIT_DAY: {
            // "Today, Sat 14 Nov", "Tomorrow, Sun 15 Nov", "Mon 16 Nov"; with
            // its year, a day past the ones that can be chosen here (an entry
            // from the web interface)
            int today = dayKey((time_t)now);
            tm day = {};
            day.tm_year = v.editDay / 10000 - 1900;
            day.tm_mon = v.editDay / 100 % 100 - 1;
            day.tm_mday = v.editDay % 100;
            day.tm_hour = 12;
            mktime(&day); // fills in the weekday
            char weekday[8], month[8], year[8] = "";
            strftime(weekday, sizeof(weekday), "%a", &day);
            strftime(month, sizeof(month), "%b", &day);
            if (v.editDay > dayAfter(today, EDIT_DAYS_AHEAD)) strftime(year, sizeof(year), " %Y", &day);
            snprintf(value, sizeof(value), "%s%s %d %s%s", v.editDay == today ? "Today, " : v.editDay == dayAfter(today, 1) ? "Tomorrow, " : "",
                     weekday, day.tm_mday, month, year);
            break;
        }
        case EDIT_TIME: {
            // The hours and the minutes each have a place as wide as the
            // widest pair of digits, so nothing moves while they change, and
            // stand apart from the colon by more than the field reaches
            char hours[4], minutes[4];
            snprintf(hours, sizeof(hours), "%02d", v.editTime / 60 % 24);
            snprintf(minutes, sizeof(minutes), "%02d", v.editTime % 60);
            const int place = textWidth(&Text22, "00"), pad = 5, gap = pad + 2, colonW = textWidth(&Text22, ":");
            int minutesX = right - place, colonX = minutesX - gap - colonW, hoursX = colonX - gap - place;
            drawEditValue(hoursX, baseline, place, pad, hours, fg, marked && v.editPart == PART_HOURS);
            drawText(colonX, baseline, &Text22, ":", fg);
            drawEditValue(minutesX, baseline, place, pad, minutes, fg, marked && v.editPart == PART_MINUTES);
            continue;
        }
        case EDIT_LENGTH:
            formatLength(value, sizeof(value), v.editSeconds);
            break;
        case EDIT_REPEAT:
            if (v.editRepeat == REPEAT_INTERVAL) formatEvery(value, sizeof(value), v.editEvery, true);
            else snprintf(value, sizeof(value), v.editRepeat == REPEAT_DAILY ? "Every day" : "Once");
            break;
        case EDIT_FOR: // "24 h", "3 days"
            if (v.editSpan >= 2880 && v.editSpan % 1440 == 0) snprintf(value, sizeof(value), "%d days", v.editSpan / 1440);
            else formatLength(value, sizeof(value), v.editSpan * 60);
            break;
        case EDIT_MERGE: // a timelapse: one moment out of all of them
            snprintf(value, sizeof(value), v.editMerge ? "After the last recording" : "Off");
            break;
        default: // Save: when it will record, or why it can't be saved
            if (check == EDIT_PASSED) {
                snprintf(value, sizeof(value), "That time has passed");
            } else if (check == EDIT_FULL) {
                snprintf(value, sizeof(value), "The schedule is full");
            } else if (check == EDIT_TOO_LONG) {
                snprintf(value, sizeof(value), "Too long for the interval");
            } else if (check == EDIT_TOO_MANY) {
                snprintf(value, sizeof(value), "More than %d recordings", MAX_MOMENTS);
            } else if (v.editRepeat == REPEAT_INTERVAL) {
                char in[24];
                formatIn(in, sizeof(in), start - now);
                snprintf(value, sizeof(value), "%d times, first %s", editTimes(v.editEvery, v.editSpan), in);
            } else {
                char in[24];
                formatIn(in, sizeof(in), start - now);
                snprintf(value, sizeof(value), "would record %s", in);
            }
            break;
        }
        int width = textWidth(&Text22, value);
        drawEditValue(right - width, baseline, width, 7, value, fg, marked);
    }
}

static void drawConfirm(const ViewState &v, void (*icon)(), const char *title, const char *detail, const char *action);
static const int CONFIRM_Y = 268; // top of the confirm dialogs

static void drawUnscheduleDialog(const ViewState &v) {
    char detail[48] = "";
    Schedule s;
    for (int i = 0; scheduleGet(i, s); i++) {
        if (s.start != unscheduleStart) continue;
        char when[24], length[12];
        if (scheduleAtIntervals(s)) formatEvery(when, sizeof(when), s.everyMinutes, false);
        else formatLocal(when, sizeof(when), s.repeat == REPEAT_DAILY ? "every day %H:%M" : "%e %b %H:%M", (time_t)s.start);
        formatTime(length, sizeof(length), s.seconds);
        if (scheduleAtIntervals(s)) snprintf(detail, sizeof(detail), "%s  -  %s  -  %d left", when, length, s.left);
        else snprintf(detail, sizeof(detail), "%s  -  %s", when, length);
    }
    drawConfirm(v, [] { iconClock(SW / 2, CONFIRM_Y + 52, 30, INK); }, "Remove scheduled recording?", detail, "Remove");
}

// "2.4 kHz", "180 Hz"
static void formatHz(char *buf, size_t len, float hz) {
    if (hz < 1000) snprintf(buf, len, "%d Hz", (int)roundf(hz));
    else if (hz < 10000) snprintf(buf, len, "%.1f kHz", hz / 1000);
    else snprintf(buf, len, "%d kHz", (int)roundf(hz / 1000));
}

// "1:03.4"
static void formatSeconds(char *buf, size_t len, float seconds) {
    snprintf(buf, len, "%d:%04.1f", (int)seconds / 60, fmodf(seconds, 60));
}

// Frequency scale of both views: four steps from 0 to the top of the scale
// chosen, 48, 24 or 12 kHz (a 48 kHz moment fills the lower half of the
// widest)
static const int FREQ_STEPS = 4;
// "0", "12k", ... up to the top of a scale that ends at `highHz`; "1.5k" where a step is no whole kHz
static void freqLabel(char *buf, size_t len, int step, float highHz) {
    int hz = (int)roundf(highHz * step / FREQ_STEPS);
    if (hz == 0) snprintf(buf, len, "0");
    else if (hz % 1000 == 0) snprintf(buf, len, "%dk", hz / 1000);
    else snprintf(buf, len, "%.1fk", hz / 1000.0f);
}

// Spectrogram: time across, frequency up (linear), loudness as dithered ink.
// Marked with the frequency scale, the time, a ring on the loudest point, and
// the playhead while it plays.
static void drawSpectrogram(const ViewState &v, const Spectrogram *sp) {
    // Loudness as a 4x4 ordered dither: 17 shades from paper to ink
    static const uint8_t BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    // Full ink from `solid` up, paper from `floor` down, and evenly from the one to the other
    const int contrast = v.spectrumContrast;
    const float solid = max(sp->brightDb, sp->quietDb + SPECTROGRAM_SOLID_OVER_DB);
    const float floor = max(solid - SPECTROGRAM_RANGE_DB[contrast], sp->quietDb + SPECTROGRAM_OVER_BACKGROUND_DB[contrast]);
    const float range = solid - floor; // 14 dB at the least: solid is 24 dB over the background, the margin 10 at most
    for (int y = 0; y < sp->height && y < PLOT_H; y++) {
        const float *row = sp->db + y * sp->width;
        for (int x = 0; x < sp->width && x < PLOT_W; x++) {
            if (row[x] <= SPECTRUM_SILENT_DB) continue; // nothing there at all: no ink, whatever the levels
            float level = (row[x] - floor) / range;
            if (level <= 0) continue;
            if (level > 1) level = 1;
            if ((int)(level * 17) > BAYER[y & 3][x & 3]) canvas->drawPixel(PLOT_X + x, PLOT_Y + y, INK);
        }
    }
    canvas->drawRect(PLOT_X - 1, PLOT_Y - 1, PLOT_W + 2, PLOT_H + 2, INK);

    for (int i = 0; i <= FREQ_STEPS; i++) {
        int y = PLOT_Y + spectrumHzRow(sp->highHz * i / FREQ_STEPS, PLOT_H, sp->highHz); // the row that frequency is drawn in
        canvas->drawFastHLine(PLOT_X - 7, y, 6, INK);
        if (i > 0 && i < FREQ_STEPS) {
            for (int x = PLOT_X; x < PLOT_X + PLOT_W; x += 6) canvas->drawPixel(x, y, INK);
        }
        char label[12];
        freqLabel(label, sizeof(label), i, sp->highHz);
        drawTextRight(PLOT_X - 11, constrain(y + 6, PLOT_Y + 12, PLOT_Y + PLOT_H), &Text17, label, INK);
    }
    drawTextRight(PLOT_X - 11, PLOT_Y - 8, &Text17, "Hz", INK);

    // Time: start, middle, end
    char buf[48];
    for (int i = 0; i <= 2; i++) {
        int x = PLOT_X + i * (PLOT_W - 1) / 2;
        canvas->drawFastVLine(x, PLOT_Y + PLOT_H + 1, 6, INK);
        formatSeconds(buf, sizeof(buf), sp->seconds * i / 2);
        if (i == 0) drawText(x, PLOT_Y + PLOT_H + 26, &Text17, buf, INK);
        else if (i == 1) drawTextCentered(x, PLOT_Y + PLOT_H + 26, &Text17, buf, INK);
        else drawTextRight(x, PLOT_Y + PLOT_H + 26, &Text17, buf, INK);
    }

#if SPECTRUM_PEAK_MARK
    // The loudest point: a ring, paper outside ink so it shows on both
    int px = PLOT_X + sp->peakColumn, py = PLOT_Y + sp->peakRow;
    drawArc(px, py, 13, 0, 360, 3, PAPER);
    drawArc(px, py, 10, 0, 360, 3, INK);
    drawArc(px, py, 7, 0, 360, 2, PAPER);
#endif

    // Playhead: an ink line with paper edges, and a marker above the plot
    if (v.audio == AUDIO_PLAYING && sp->seconds > 0) {
        int x = PLOT_X + constrain(v.playStep * PLOT_W / ANALYSIS_PLAY_STEPS, 0, PLOT_W - 1);
        canvas->fillRect(x - 2, PLOT_Y, 5, PLOT_H, PAPER);
        canvas->fillRect(x - 1, PLOT_Y, 3, PLOT_H, INK);
        canvas->fillTriangle(x - 7, PLOT_Y - 10, x + 7, PLOT_Y - 10, x, PLOT_Y - 2, INK);
    }

    char low[16], high[16];
    int y = PLOT_Y + PLOT_H + 64;
#if SPECTRUM_PEAK_MARK
    char hz[16], at[16];
    formatHz(hz, sizeof(hz), sp->peakHz);
    formatSeconds(at, sizeof(at), sp->peakSeconds);
    drawArc(MARGIN + 9, y - 8, 9, 0, 360, 3, INK);
    snprintf(buf, sizeof(buf), "Loudest: %s, at %s", hz, at);
    drawText(MARGIN + 28, y, &Text22, buf, INK);
    y += 30;
#endif
#if SPECTRUM_BAND_LINE
    formatHz(low, sizeof(low), sp->bandLowHz);
    formatHz(high, sizeof(high), sp->bandHighHz);
    snprintf(buf, sizeof(buf), "80%% of the sound: %s to %s", low, high);
    drawText(MARGIN, y, &Text22, buf, INK);
#else
    (void)low;
    (void)high;
    (void)y;
#endif
}

// FFT graph: the moment's average spectrum, loudness (dB below its loudest
// frequency) up against frequency (linear) across, filled lightly below
static void drawFftGraph(const ViewState &v, const Spectrogram *sp) {
    const float rangeDb = FFT_RANGE_DB[v.spectrumContrast];
    const float highHz = sp->highHz; // the scale the spectrogram was worked out for: both views show the same one
    int lastBin = min(sp->bins - 1, (int)(highHz / sp->binHz));
    int firstBin = max(1, (int)ceilf(PEAK_MIN_HZ / sp->binHz)); // the reference level: not the rumble below 40 Hz
    float loudest = -1000; // on this scale, as in the spectrogram
    for (int b = firstBin; b <= lastBin; b++) loudest = max(loudest, sp->averageDb[b]);

    int prevY = -1;
    for (int x = 0; x < PLOT_W; x++) {
        // The loudest bin under this pixel
        int b0 = max(1, (int)(x * highHz / PLOT_W / sp->binHz));
        if (b0 > lastBin) break; // a 48 kHz moment ends at 24 kHz: nothing to draw past it
        int b1 = max(b0, min(lastBin, (int)((x + 1) * highHz / PLOT_W / sp->binHz)));
        float value = -1000;
        for (int b = b0; b <= b1; b++) value = max(value, sp->averageDb[b]);
        int y = PLOT_Y + constrain((int)((loudest - value) / rangeDb * PLOT_H), 0, PLOT_H - 1);
        for (int yy = y + 2; yy < PLOT_Y + PLOT_H; yy++) {
            if (((x + yy) & 3) == 0) canvas->drawPixel(PLOT_X + x, yy, INK); // light fill
        }
        if (prevY >= 0) canvas->drawLine(PLOT_X + x - 1, prevY, PLOT_X + x, y, INK);
        canvas->drawLine(PLOT_X + x, y + 1, PLOT_X + x, prevY >= 0 ? max(prevY, y) + 1 : y + 1, INK); // 2 px thick
        prevY = y;
    }
    canvas->drawRect(PLOT_X - 1, PLOT_Y - 1, PLOT_W + 2, PLOT_H + 2, INK);

    // dB scale on the left, every 20 dB
    char buf[48];
    for (int db = 0; db <= (int)rangeDb; db += rangeDb > 50 ? 20 : 10) {
        int y = PLOT_Y + (int)(db / rangeDb * (PLOT_H - 1));
        canvas->drawFastHLine(PLOT_X - 7, y, 6, INK);
        if (db > 0 && db < rangeDb) {
            for (int x = PLOT_X; x < PLOT_X + PLOT_W; x += 6) canvas->drawPixel(x, y, INK);
        }
        snprintf(buf, sizeof(buf), db == 0 ? "0" : "-%d", db);
        drawTextRight(PLOT_X - 11, constrain(y + 6, PLOT_Y + 12, PLOT_Y + PLOT_H), &Text17, buf, INK);
    }
    drawTextRight(PLOT_X - 11, PLOT_Y - 8, &Text17, "dB", INK);

    // Frequency across the bottom
    for (int i = 0; i <= FREQ_STEPS; i++) {
        int x = PLOT_X + min(PLOT_W - 1, i * PLOT_W / FREQ_STEPS); // the pixel that frequency is drawn in
        canvas->drawFastVLine(x, PLOT_Y + PLOT_H + 1, 6, INK);
        if (i > 0 && i < FREQ_STEPS) {
            for (int y = PLOT_Y; y < PLOT_Y + PLOT_H; y += 6) canvas->drawPixel(x, y, INK);
        }
        char label[12];
        freqLabel(label, sizeof(label), i, highHz);
        if (i == 0) drawText(x, PLOT_Y + PLOT_H + 26, &Text17, label, INK);
        else if (i == FREQ_STEPS) {
            char top[16];
            snprintf(top, sizeof(top), "%s Hz", label);
            drawTextRight(x, PLOT_Y + PLOT_H + 26, &Text17, top, INK);
        }
        else drawTextCentered(x, PLOT_Y + PLOT_H + 26, &Text17, label, INK);
    }

    char low[16], high[16];
    int y = PLOT_Y + PLOT_H + 64;
#if SPECTRUM_PEAK_MARK
    // The loudest frequency on average: a ring on the curve
    int px = PLOT_X + constrain((int)(sp->averagePeakHz / highHz * PLOT_W), 0, PLOT_W - 1);
    drawArc(px, PLOT_Y + 1, 13, 0, 360, 3, PAPER);
    drawArc(px, PLOT_Y + 1, 10, 0, 360, 3, INK);
    char hz[16];
    formatHz(hz, sizeof(hz), sp->averagePeakHz);
    drawArc(MARGIN + 9, y - 8, 9, 0, 360, 3, INK);
    snprintf(buf, sizeof(buf), "Loudest on average: %s", hz);
    drawText(MARGIN + 28, y, &Text22, buf, INK);
    y += 30;
#endif
#if SPECTRUM_BAND_LINE
    formatHz(low, sizeof(low), sp->bandLowHz);
    formatHz(high, sizeof(high), sp->bandHighHz);
    snprintf(buf, sizeof(buf), "80%% of the sound: %s to %s", low, high);
    drawText(MARGIN, y, &Text22, buf, INK);
#else
    (void)low;
    (void)high;
    (void)y;
#endif
}

static void drawSpectrum(const ViewState &v) {
    Moment moment;
    if (!momentGet(momentIndexByNumber(v.spectrumMoment), moment)) return;
    char title[32];
    momentName(moment, title, sizeof(title));
    const char *subtitle = v.spectrumView == VIEW_FFT ? "Spectrum (FFT)" : "Spectrogram";
    drawSubHeader(v, title, subtitle);
    // Contrast gauge after the subtitle: four bars, the set level filled
    int gx = MARGIN + textWidth(&Text22, subtitle) + 16;
    for (int i = 0; i < CONTRAST_LEVELS; i++) {
        int bx = gx + i * 9, bh = 6 + i * 4, by = SECOND_BASELINE - bh;
        if (i <= v.spectrumContrast) canvas->fillRect(bx, by, 6, bh, INK);
        else canvas->drawRect(bx, by, 6, bh, INK);
    }
    // The picture is drawn from the result: a new analysis waits for this frame before it writes there
    struct Hold {
        Hold() { spectrumHold(true); }
        ~Hold() { spectrumHold(false); }
    } hold;
    const Spectrogram *sp = spectrumResult(v.spectrumMoment);
    if (!sp && v.spectrumFailed) {
        iconBars(SW / 2, 300, 30, INK);
        if (v.spectrumFailed == SPECTRUM_FAILED_UNREADABLE) {
            drawTextCentered(SW / 2, 380, &Bold22, "The moment could not be read", INK);
            drawTextCentered(SW / 2, 414, &Text22, "Is the SD card in?", INK);
            return;
        }
        drawTextCentered(SW / 2, 380, &Bold22, "Not enough memory for the analysis", INK);
        drawTextCentered(SW / 2, 414, &Text22, v.sdCard ? "Go back and try once more" : "Deleting a moment makes room", INK);
        return;
    }
    if (!sp) {
        iconBars(SW / 2, 300, 30, INK);
        char buf[24];
        snprintf(buf, sizeof(buf), "Analysing... %d%%", v.spectrumProgress);
        drawTextCentered(SW / 2, 380, &Bold22, buf, INK);
        const int bw = 300, bh = 18, bx = SW / 2 - bw / 2, by = 410;
        canvas->drawRoundRect(bx, by, bw, bh, 6, INK);
        canvas->drawRoundRect(bx + 1, by + 1, bw - 2, bh - 2, 5, INK);
        if (v.spectrumProgress > 0) canvas->fillRoundRect(bx + 3, by + 3, (bw - 6) * v.spectrumProgress / 100, bh - 6, 4, INK);
        return;
    }
    if (v.spectrumView == VIEW_FFT) drawFftGraph(v, sp);
    else drawSpectrogram(v, sp);
}

// --- Library and reader ---

// A document is laid out once when opened: words with their style, lines of
// words, and where each page starts. All in PSRAM; the text stays as loaded.
enum WordStyle : uint8_t { STYLE_BOLD = 1, STYLE_ITALIC = 2 };
enum LineKind : uint8_t { LINE_TEXT, LINE_H1, LINE_H2, LINE_QUOTE, LINE_LIST, LINE_RULE, LINE_BLANK };

struct Word {
    uint32_t offset;
    uint16_t length;
    uint8_t style;
    uint8_t first; // first word of a list item: gets the bullet
};
struct Line {
    uint32_t firstWord;
    uint16_t words;
    uint8_t kind;
    uint8_t pad;
};

static const int READER_TOP = LIST_TOP + 10;
static int readerBottom() { return showGuide ? FOOTER_LINE_Y - 14 : SH - 24; }
static const int READER_FULL_REFRESH_EVERY = 8; // page turns, against ghosting in the text

static char *readerText = nullptr;
static size_t readerLength = 0;
static Word *words = nullptr;
static Line *lines = nullptr;
static uint32_t *pageStarts = nullptr; // line index each page begins at
static uint32_t wordTotal = 0, lineTotal = 0, pageTotal = 0, wordCapacity = 0, lineCapacity = 0;
// Held while the layout is built, changed or given back, and while the display
// task draws a page from it: the loop task must not free what is being drawn
static SemaphoreHandle_t readerLock = nullptr;

static const GFXfont *lineFont(const Line &line, const Word &word) {
    if (line.kind == LINE_H1) return &Bold38;
    if (line.kind == LINE_H2 || (word.style & STYLE_BOLD)) return &Bold27;
    if (line.kind == LINE_QUOTE || (word.style & STYLE_ITALIC)) return &Italic27;
    return &Text27;
}

static int lineHeight(uint8_t kind) {
    switch (kind) {
    case LINE_H1: return 50;
    case LINE_H2: return 41;
    case LINE_RULE: return 24;
    case LINE_BLANK: return 14;
    default: return 36;
    }
}

static int lineIndent(uint8_t kind) { return kind == LINE_QUOTE ? 28 : kind == LINE_LIST ? 22 : 0; }

static const int MAX_WORD = 63; // longer runs are split, so a word always fits a buffer

static int wordWidth(const GFXfont *font, const Word &word) {
    char buf[MAX_WORD + 1];
    memcpy(buf, readerText + word.offset, word.length);
    buf[word.length] = 0;
    return measureWidth(font, buf);
}

static void addLine(uint32_t firstWord, uint16_t count, uint8_t kind) {
    if (lineTotal >= lineCapacity) return;
    lines[lineTotal++] = {firstWord, count, kind, 0};
}

// Lays out one block of text (a paragraph, heading, quote line or list item)
// into words and lines. Inline *italic*, _italic_ and **bold** markers are
// stripped off the ends of words and set the style. `Code marks` are taken
// out and what they hold is shown as it is, its asterisks and underscores too.
static void layoutBlock(const char *start, const char *end, uint8_t kind) {
    uint32_t firstWord = wordTotal, lineStart = wordTotal;
    int width = 0, maxWidth = SW - 2 * MARGIN - lineIndent(kind);
    uint8_t style = 0;
    bool code = false; // between two code marks, which may be words apart
    int codeMarks = 0; // they come in pairs: a last one without its partner stays a character
    for (const char *c = start; c < end; c++) codeMarks += *c == '`';
    codeMarks -= codeMarks % 2;
    const char *p = start;
    while (p < end && wordTotal < wordCapacity) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n')) p++;
        if (p >= end) break;
        const char *w = p;
        while (p < end && *p != ' ' && *p != '\t' && *p != '\n') p++;
        char *we = (char *)p;
        uint8_t wordStyle = style, after = style;
        // Code marks are taken out, and what stands between two of them is
        // kept as it is. Emphasis markers count only outside the code: before
        // the place where it begins in this word, and after where it ends.
        char *kept = (char *)w, *codeFrom = code ? kept : nullptr, *codeTo = kept;
        for (const char *c = w; c < we; c++) {
            if (*c != '`' || codeMarks == 0) { *kept++ = *c; continue; }
            codeMarks--;
            code = !code;
            if (!codeFrom) codeFrom = kept;
            codeTo = kept;
        }
        we = kept;
        if (!codeFrom) codeFrom = we; // no code in this word
        if (code) codeTo = we;        // the code runs on into the next word
        // markers at the front switch a style on for this word, at the back off
        // after it; closing markers may sit before punctuation ("*so*, he said")
        while (we - w > 1 && w < codeFrom) {
            if (we - w > 2 && codeFrom - w > 1 && w[0] == '*' && w[1] == '*') { wordStyle |= STYLE_BOLD; after |= STYLE_BOLD; w += 2; }
            else if (*w == '*' || *w == '_') { wordStyle |= STYLE_ITALIC; after |= STYLE_ITALIC; w++; }
            else break;
        }
        char *tail = we;
        while (tail > w && tail > codeTo && strchr(".,;:!?)\"'", tail[-1])) tail--;
        size_t punctuation = we - tail;
        while (tail - w > 1 && tail > codeTo) {
            if (tail - w > 2 && tail - codeTo > 1 && tail[-1] == '*' && tail[-2] == '*') { after &= ~STYLE_BOLD; wordStyle |= STYLE_BOLD; tail -= 2; }
            else if (tail[-1] == '*' || tail[-1] == '_') { after &= ~STYLE_ITALIC; wordStyle |= STYLE_ITALIC; tail--; }
            else break;
        }
        if (punctuation) memmove(tail, we - punctuation, punctuation); // the punctuation closes up over the markers
        we = tail + punctuation;
        style = after;
        bool first = wordTotal == firstWord && kind == LINE_LIST;
        while (we > w && wordTotal < wordCapacity) {
            size_t len = min((size_t)(we - w), (size_t)MAX_WORD);
            Word word = {(uint32_t)(w - readerText), (uint16_t)len, wordStyle, (uint8_t)first};
            first = false;
            Line probe = {0, 0, kind, 0};
            const GFXfont *font = lineFont(probe, word);
            int ww = wordWidth(font, word), space = measureWidth(font, "n") * 3 / 5;
            // A word wider than the line (a file name, a URL) breaks where it must
            while (ww > maxWidth && word.length > 1) {
                word.length--;
                ww = wordWidth(font, word);
            }
            len = word.length;
            if (wordTotal > lineStart && width + space + ww > maxWidth) {
                addLine(lineStart, wordTotal - lineStart, kind);
                lineStart = wordTotal;
                width = 0;
            }
            width += (wordTotal > lineStart ? space : 0) + ww;
            words[wordTotal++] = word;
            w += len;
        }
    }
    if (wordTotal > lineStart) addLine(lineStart, wordTotal - lineStart, kind);
}

static void paginate() {
    pageTotal = 0;
    int y = READER_TOP;
    bool pageOpen = false;
    for (uint32_t i = 0; i < lineTotal; i++) {
        int h = lineHeight(lines[i].kind);
        if (!pageOpen) {
            if (lines[i].kind == LINE_BLANK) continue; // no gaps at the top of a page
            pageStarts[pageTotal++] = i;
            pageOpen = true;
            y = READER_TOP;
        }
        if (y + h > readerBottom()) {
            pageOpen = false;
            i--; // this line opens the next page
            continue;
        }
        y += h;
    }
    if (pageTotal == 0) pageStarts[pageTotal++] = 0;
}

// Gives the open document's memory back: the layout, and the text it points
// into. A long document's is over a megabyte, which a recording may need.
static void readerClose() {
    if (!readerLock) return;
    xSemaphoreTake(readerLock, portMAX_DELAY);
    free(words);
    free(lines);
    free(pageStarts);
    words = nullptr;
    lines = nullptr;
    pageStarts = nullptr;
    wordTotal = lineTotal = pageTotal = 0;
    readerText = nullptr;
    libraryUnload();
    xSemaphoreGive(readerLock);
}

// Gives back the unused end of a PSRAM block that was sized for the worst case
template <typename T> static T *shrinkTo(T *block, size_t count) {
    T *smaller = (T *)heap_caps_realloc(block, max(count, (size_t)1) * sizeof(T), MALLOC_CAP_SPIRAM);
    return smaller ? smaller : block;
}

// Reads the document into words, lines and pages. False if it can't be read.
static bool layoutDocument(int doc) {
    readerText = libraryLoad(doc, readerLength);
    if (!readerText) return false;
    uint32_t t0 = millis(), newlines = 0;
    for (size_t i = 0; i < readerLength; i++) newlines += readerText[i] == '\n';
    wordCapacity = readerLength / 2 + 64;            // a word takes a byte plus a separator
    lineCapacity = wordCapacity + 2 * newlines + 64; // a line holds a word, or is a blank or rule
    words = (Word *)ps_malloc(wordCapacity * sizeof(Word));
    lines = (Line *)ps_malloc(lineCapacity * sizeof(Line));
    if (!words || !lines) {
        Serial.println("[reader] out of memory for the layout");
        return false;
    }
    wordTotal = lineTotal = 0;

    // Blocks: paragraphs run until an empty line; headings, quote lines, list
    // items and rules are one source line each
    const char *p = readerText, *end = readerText + readerLength;
    const char *paraStart = nullptr;
    uint8_t lastKind = LINE_BLANK;
    auto flushParagraph = [&](const char *upTo) {
        if (paraStart && upTo > paraStart) layoutBlock(paraStart, upTo, LINE_TEXT);
        paraStart = nullptr;
    };
    while (p < end) {
        const char *lineEnd = (const char *)memchr(p, '\n', end - p);
        if (!lineEnd) lineEnd = end;
        const char *q = p;
        while (q < lineEnd && *q == ' ') q++;
        size_t len = lineEnd - q;
        if (len == 0) {
            flushParagraph(p);
            if (lastKind != LINE_BLANK) addLine(wordTotal, 0, LINE_BLANK);
            lastKind = LINE_BLANK;
        } else if (*q == '#') {
            flushParagraph(p);
            int level = 0;
            while (*q == '#') { q++; level++; }
            while (q < lineEnd && *q == ' ') q++;
            layoutBlock(q, lineEnd, level == 1 ? LINE_H1 : LINE_H2);
            addLine(wordTotal, 0, LINE_BLANK);
            lastKind = LINE_BLANK;
        } else if (*q == '>') {
            flushParagraph(p);
            q++;
            while (q < lineEnd && *q == ' ') q++;
            layoutBlock(q, lineEnd, LINE_QUOTE);
            lastKind = LINE_QUOTE;
        } else if ((len >= 2 && (q[0] == '-' || q[0] == '*' || q[0] == '+') && q[1] == ' ') ||
                   (len >= 3 && isdigit((uint8_t)q[0]) && isdigit((uint8_t)q[1]) && isdigit((uint8_t)q[2]) && q[3] && (q[3] == '.' || q[3] == ')') && q[4] == ' ') ||
                   (len >= 3 && isdigit((uint8_t)q[0]) && isdigit((uint8_t)q[1]) && (q[2] == '.' || q[2] == ')') && q[3] == ' ') ||
                   (len >= 3 && isdigit((uint8_t)q[0]) && (q[1] == '.' || q[1] == ')') && q[2] == ' ')) {
            flushParagraph(p);
            while (isdigit((uint8_t)*q)) q++;
            q += q[0] == ' ' ? 1 : 2;
            layoutBlock(q, lineEnd, LINE_LIST);
            lastKind = LINE_LIST;
        } else if (len >= 3 && (strncmp(q, "---", 3) == 0 || strncmp(q, "***", 3) == 0 || strncmp(q, "___", 3) == 0)) {
            flushParagraph(p);
            addLine(wordTotal, 0, LINE_RULE);
            lastKind = LINE_RULE;
        } else {
            if (!paraStart) paraStart = q;
            lastKind = LINE_TEXT;
        }
        p = lineEnd + 1;
    }
    flushParagraph(end);
    // The two blocks were sized for the worst case, about eight times the
    // text. A real text fills a fraction of that, and what stays allocated
    // here is memory a recording or an analysis cannot have.
    words = shrinkTo(words, wordTotal);
    lines = shrinkTo(lines, lineTotal);
    pageStarts = (uint32_t *)ps_malloc((lineTotal + 1) * sizeof(uint32_t)); // a page holds a line at least
    if (!pageStarts) {
        Serial.println("[reader] out of memory for the pages");
        return false;
    }
    paginate();
    Serial.printf("[reader] %u words, %u lines, %u pages, laid out in %lu ms\n", wordTotal, lineTotal, pageTotal, millis() - t0);
    return true;
}

static bool readerOpen(int doc) {
    readerClose(); // a document still held, and whatever a failed open left behind
    xSemaphoreTake(readerLock, portMAX_DELAY);
    bool ok = layoutDocument(doc);
    xSemaphoreGive(readerLock);
    if (!ok) readerClose();
    return ok;
}

// The button guide came or went, so a page holds fewer or more lines: breaks
// the open document into pages again and stays on the page that now holds the
// line the old page began with. False when no document is open.
static bool readerRepaginate() {
    xSemaphoreTake(readerLock, portMAX_DELAY);
    bool open = readerText && pageStarts && pageTotal > 0;
    if (open) {
        uint32_t firstLine = pageStarts[min((uint32_t)max((int)readerPage, 0), pageTotal - 1)];
        paginate();
        uint32_t page = 0;
        while (page + 1 < pageTotal && pageStarts[page + 1] <= firstLine) page++;
        readerPage = page;
    }
    xSemaphoreGive(readerLock);
    return open;
}

static void drawLibrary(const ViewState &v) {
    char subtitle[32];
    snprintf(subtitle, sizeof(subtitle), "%d document%s", v.libraryCount, v.libraryCount == 1 ? "" : "s");
    drawSubHeader(v, "Library", subtitle);
    const int rowH = 72, visible = (listBottom() - LIST_TOP - 4) / rowH;
    static int scrollTop = 0;
    int sel = max(0, v.selected);
    if (sel < scrollTop) scrollTop = sel;
    if (sel >= scrollTop + visible) scrollTop = sel - visible + 1;
    scrollTop = constrain(scrollTop, 0, max(0, v.libraryCount - visible));
    for (int i = 0; i < visible && scrollTop + i < v.libraryCount; i++) {
        int row = scrollTop + i, y = LIST_TOP + i * rowH;
        Document doc;
        if (!libraryGet(row, doc)) break;
        bool isSelected = row == v.selected;
        uint16_t fg = isSelected ? PAPER : INK;
        if (isSelected) canvas->fillRoundRect(MARGIN - 12, y + 4, SW - 2 * MARGIN + 24, rowH - 8, 12, INK);
        else if (i > 0 && row - 1 != v.selected) dottedLine(MARGIN, SW - MARGIN, y);
        iconBook(MARGIN + 14, y + 30, fg, isSelected ? INK : PAPER);
        drawText(MARGIN + 44, y + 36, &Bold22, doc.title, fg);
        char detail[48];
        int page = libraryLastPage(doc.fileName);
        if (page > 0) snprintf(detail, sizeof(detail), "%lu KB  -  left at page %d", (unsigned long)((doc.bytes + 1023) / 1024), page + 1);
        else snprintf(detail, sizeof(detail), "%lu KB", (unsigned long)((doc.bytes + 1023) / 1024));
        drawText(MARGIN + 44, y + 60, &Text17, detail, fg);
    }
    if (v.libraryCount == 0) {
        drawTextCentered(SW / 2, 300, &Bold22, "Nothing to read yet", INK);
        drawTextCentered(SW / 2, 338, &Text22, "Add Markdown or text files on the", INK);
        drawTextCentered(SW / 2, 366, &Text22, "web interface, or in /doc on the card", INK);
    }
}

static void drawReaderPage(const ViewState &v) {
    if (!readerText) return;
    char subtitle[32];
    snprintf(subtitle, sizeof(subtitle), "Page %d of %u", v.readerPage + 1, pageTotal);
    drawSubHeader(v, readerDocument.title, subtitle, false);
    if (v.readerPage < 0 || (uint32_t)v.readerPage >= pageTotal) return;
    uint32_t first = pageStarts[v.readerPage];
    uint32_t last = (uint32_t)v.readerPage + 1 < pageTotal ? pageStarts[v.readerPage + 1] : lineTotal;
    int y = READER_TOP;
    for (uint32_t i = first; i < last; i++) {
        const Line &line = lines[i];
        int h = lineHeight(line.kind);
        if (y + h > readerBottom()) break;
        if (line.kind == LINE_RULE) {
            canvas->drawFastHLine(MARGIN + 40, y + h / 2, SW - 2 * MARGIN - 80, INK);
        } else if (line.kind != LINE_BLANK) {
            int x = MARGIN + lineIndent(line.kind), baseline = y + h - 10;
            if (line.kind == LINE_QUOTE) canvas->fillRect(MARGIN + 6, y + 2, 2, h - 2, INK);
            for (uint32_t w = line.firstWord; w < line.firstWord + line.words; w++) {
                const Word &word = words[w];
                const GFXfont *font = lineFont(line, word);
                if (word.first) canvas->fillCircle(MARGIN + 7, baseline - 7, 3, INK);
                char buf[MAX_WORD + 1];
                memcpy(buf, readerText + word.offset, word.length);
                buf[word.length] = 0;
                drawText(x, baseline, font, buf, INK);
                x += textWidth(font, buf) + textWidth(font, "n") * 3 / 5;
            }
        }
        y += h;
    }
}

static void drawReader(const ViewState &v) {
    xSemaphoreTake(readerLock, portMAX_DELAY);
    drawReaderPage(v);
    xSemaphoreGive(readerLock);
}

// What pressing in does on the ultrasound screen, on a bar like the selected
// row of the main list
static void drawDetectorBar(int y, bool recording) {
    const int h = 56;
    const char *label = recording ? "Press in to stop" : "Press in to record";
    canvas->fillRoundRect(MARGIN - 12, y, SW - 2 * MARGIN + 24, h, 12, INK);
    const int left = (SW - 36 - textWidth(&Bold27, label)) / 2;
    if (recording) iconStop(left + 10, y + h / 2, PAPER);
    else iconRecord(left + 10, y + h / 2, PAPER);
    drawText(left + 36, y + 37, &Bold27, label, PAPER);
}

static void drawDetectorRecording(int y) {
    const char *title = "Recording";
    const int left = (SW - 44 - textWidth(&Bold44, title)) / 2;
    canvas->fillCircle(left + 14, y - 15, 14, INK);
    drawText(left + 44, y, &Bold44, title, INK);
    drawTextCentered(SW / 2, y + 44, &Text22, "what you hear, as an ultrasonic moment", INK);
}

// Ultrasound: which of the two ways, the value that up and down change, and
// what it makes of the sound
static void drawDetector(const ViewState &v) {
    char subtitle[48];
    const char *problem = mainNotice(v);
    if (problem) strlcpy(subtitle, problem, sizeof(subtitle));
    else if (v.detectorRecording) strlcpy(subtitle, "Recording", sizeof(subtitle));
    else if (v.detectorGain == GAIN_AUTO) snprintf(subtitle, sizeof(subtitle), "Listening, auto gain");
    else snprintf(subtitle, sizeof(subtitle), "Listening, %d dB", v.detectorGain);
    drawSubHeader(v, "Ultrasound", subtitle, false);
    const int cx = SW / 2, width = SW - 2 * MARGIN;
    const int tabY = LIST_TOP + 10, tabH = 48, tabW = (width - 12) / 2;
    static const char *const names[DETECT_MODES] = {"Heterodyne", "Time stretching"};
    for (int i = 0; i < DETECT_MODES; i++) {
        int x = MARGIN + i * (tabW + 12);
        bool on = v.detectorMode == i;
        if (on) canvas->fillRoundRect(x, tabY, tabW, tabH, 8, INK);
        else canvas->drawRoundRect(x, tabY, tabW, tabH, 8, INK);
        drawTextCentered(x + tabW / 2, tabY + 32, &Bold22, names[i], on ? PAPER : INK);
    }

    char value[16], text[256];
    const int valueY = tabY + tabH + 96, barY = 402, textY = 492; // the bar's place is the same in both modes
    bool tuning = v.detectorMode == DETECT_HETERODYNE;
    if (tuning) snprintf(value, sizeof(value), "%d kHz", v.detectorKHz);
    else snprintf(value, sizeof(value), "%dx", v.detectorSlower);
    canvas->setTextSize(2); // the largest font, doubled: to be read at arm's length, in the dark
    drawTextCentered(cx, valueY, &Bold44, value, INK);
    canvas->setTextSize(1);

    drawDetectorBar(barY, v.detectorRecording);
    int y = valueY + 56;
    if (tuning) {
        // The scale, what is heard around the tuning, and the tuning itself
        const int barH = 26, low = 5, high = 48; // kHz at the two ends; the microphone's range ends there
        auto at = [&](int khz) { return MARGIN + (khz - low) * (width - 1) / (high - low); };
        for (int x = at(max(low, v.detectorKHz - DETECT_REACH_KHZ)); x <= at(min(high, v.detectorKHz + DETECT_REACH_KHZ)); x++) {
            for (int row = 0; row < barH; row++) {
                if ((x + row) % 3 == 0) canvas->drawPixel(x, y + row, INK);
            }
        }
        canvas->fillRect(MARGIN, y + barH, width, 2, INK);
        for (int khz = low; khz <= high; khz += 5) {
            canvas->fillRect(min(at(khz), SW - MARGIN - 2), y + barH, 2, khz % 10 == 0 ? 12 : 7, INK);
            if (khz % 10 == 0 && khz < high) {
                char label[8];
                snprintf(label, sizeof(label), "%d", khz);
                drawTextCentered(at(khz), y + barH + 34, &Text22, label, INK);
            }
        }
        canvas->fillRect(at(v.detectorKHz) - 2, y - 10, 5, barH + 10, INK);
        y = textY;
        if (v.detectorRecording) return drawDetectorRecording(y + 56);
        snprintf(text, sizeof(text), "It works like tuning a radio: you hear the sounds between %d and %d kHz. A sound at %d kHz is heard as a tone of 2 kHz.",
                 v.detectorKHz - DETECT_REACH_KHZ, min(v.detectorKHz + DETECT_REACH_KHZ, high), v.detectorKHz + 2);
    } else {
        drawTextCentered(cx, y, &Bold27, "slower and lower", INK);
        y = textY;
        if (v.detectorRecording) return drawDetectorRecording(y + 56);
        char tone[8];
        int tenths = (400 + v.detectorSlower / 2) / v.detectorSlower;
        if (tenths % 10) snprintf(tone, sizeof(tone), "%d.%d", tenths / 10, tenths % 10);
        else snprintf(tone, sizeof(tone), "%d", tenths / 10);
        snprintf(text, sizeof(text), "A sound above %d kHz is caught and played back %d times slower. A tone of 40 kHz is heard at %s kHz.",
                 DETECT_FLOOR_KHZ, v.detectorSlower, tone);
    }
    // What it is for, how it works, then what to press
    auto paragraph = [&](const char *words) { y = drawWrapped(MARGIN, y, width, 30, &Text22, words, true, false) + 14; };
    paragraph("This mode allows you to hear ultrasound: frequencies beyond our hearing threshold.");
    paragraph(text);
    if (v.guide) return; // it says the rest, and takes the room
    paragraph(tuning ? "Move the switch up or down to change the frequency, hold it to move faster."
                     : "Move the switch up or down to change how many times slower.");
    paragraph(tuning ? "The Settings button switches to time stretching. Hold the switch in to leave."
                     : "The Settings button switches to heterodyne. Hold the switch in to leave.");
}

// How to update: the project page, as a QR code and three steps
static void drawUpdate(const ViewState &v) {
    drawSubHeader(v, "Firmware update", "This is " FIRMWARE_VERSION, false);
    int cx = SW / 2;
    const int qrSize = 200, qrY = LIST_TOP + 16;
    drawQr(UPDATE_URL, cx - qrSize / 2, qrY, qrSize);
    int y = qrY + qrSize + 36;
    drawTextCentered(cx, y, &Bold22, "zvukopis.lom.audio", INK);
    y += 44;
    drawText(MARGIN, y, &Text22, "1. Open that page in Chrome or Edge", INK);
    drawText(MARGIN + 26, y + 28, &Text22, "on a computer.", INK);
    drawText(MARGIN, y + 68, &Text22, "2. Connect Zvukopis with the USB cable.", INK);
    drawText(MARGIN, y + 108, &Text22, "3. Press Install on the page.", INK);
    drawText(MARGIN, y + 160, &Text17, "The newest version goes on; moments and settings stay.", INK);
    drawText(MARGIN, y + 184, &Text17, "Afterwards, unplug and replug the cable.", INK);
}

static void drawCardReader(const ViewState &v) {
    drawSubHeader(v, "USB card reader", "Open on the computer", false);
    int cx = SW / 2;
    iconSdCard(cx + 24, 260, 3);
    if (v.cardEjected) {
        drawTextCentered(cx, 380, &Bold32, "Ejected", INK);
        drawTextCentered(cx, 418, &Text22, "Back to the moments in a moment", INK);
    } else {
        drawTextCentered(cx, 380, &Bold32, "Connected", INK);
        drawTextCentered(cx, 418, &Text22, "Eject the drive on the computer", INK);
        drawTextCentered(cx, 446, &Text22, "before leaving", INK);
    }
    drawTextCentered(cx, 520, &Text17, "Ejecting (or pressing in) restarts Zvukopis,", INK);
    drawTextCentered(cx, 542, &Text17, "which reads the card's moments again", INK);
}

// Drawn when the mode starts and on a gain change, and otherwise left alone,
// for the reason drawRecordingView gives
static void drawUsbMic(const ViewState &v) {
    drawSubHeader(v, "USB microphone", "On the computer: Zvukopis microphone", false);
    int cx = SW / 2;
    canvas->drawXBitmap(cx - IconMicSize / 2, 190, IconMic, IconMicSize, IconMicSize, INK);

    char buf[32];
    if (v.gainSetting == GAIN_AUTO) snprintf(buf, sizeof(buf), "Auto gain");
    else snprintf(buf, sizeof(buf), "%d dB", v.gainSetting);
    drawTextCentered(cx, 388, &Bold44, buf, INK);
    drawTextCentered(cx, 428, &Text22, "Mic gain: up or down changes it", INK);
    snprintf(buf, sizeof(buf), "%d kHz, 16-bit, mono", SAMPLE_RATE / 1000);
    drawTextCentered(cx, 480, &Text22, buf, INK);
    drawTextCentered(cx, 540, &Text17, "The screen holds still while the microphone", INK);
    drawTextCentered(cx, 562, &Text17, "is on: a refresh would be heard in it.", INK);
    drawTextCentered(cx, 600, &Text17, "Pressing in restarts Zvukopis,", INK);
    drawTextCentered(cx, 622, &Text17, "which brings the serial port back", INK);
}

// Drawn once when recording starts and left alone until it stops: the panel's
// drive voltages couple into the microphone, so a refresh adds about 0.5 s of
// static to the audio (measured: ~2.7x the noise floor, whatever the mic gain).
static void drawRecordingView(const ViewState &v) {
    drawMainHeader(v);
    int cx = SW / 2;
    bool saving = v.audio == AUDIO_SAVING;
    if (saving) canvas->drawCircle(cx, 270, 26, INK);
    else canvas->fillCircle(cx, 270, 26, INK);
    drawTextCentered(cx, 368, &Bold44, saving ? "Saving" : "Recording", INK);

    char limit[16], started[12], buf[48];
    formatTimeLeft(limit, sizeof(limit), max(1, (int)(v.audio == AUDIO_IDLE ? audioLongestRecording() : audioRecordingLimitSeconds())));
    if (v.clockMinute >= 0) {
        formatLocal(started, sizeof(started), "%H:%M", (time_t)v.clockMinute * 60);
        snprintf(buf, sizeof(buf), "started %s  -  up to %s", started, limit);
    } else {
        snprintf(buf, sizeof(buf), "up to %s", limit);
    }
    drawTextCentered(cx, 412, &Text22, buf, INK);
}

// Shades everything below the header so a dialog stands out; returns nothing
static void shadeBehindDialog() {
    for (int y = LIST_TOP; y < listBottom(); y += 2) {
        for (int x = (y / 2 % 2) * 2; x < SW; x += 4) canvas->drawPixel(x, y, INK);
    }
}

static void dialogBox(int y, int h) {
    const int w = SW - 2 * MARGIN - 16, x = (SW - w) / 2;
    canvas->fillRoundRect(x - 6, y - 6, w + 12, h + 12, 20, PAPER);
    canvas->fillRoundRect(x, y, w, h, 16, INK);
    canvas->fillRoundRect(x + 3, y + 3, w - 6, h - 6, 13, PAPER);
}

// Cancel / <action>, chosen with up/down
static void drawConfirm(const ViewState &v, void (*icon)(), const char *title, const char *detail, const char *action) {
    shadeBehindDialog();
    const int w = SW - 2 * MARGIN - 16, h = 250;
    const int x = (SW - w) / 2, y = CONFIRM_Y, cx = SW / 2;
    dialogBox(y, h);
    icon();
    // The largest of the title fonts that fits the box: one title is long
    drawTextCentered(cx, y + 134, fittingFont(title, w - 40, &Bold32, &Bold27, &Bold22), title, INK);
    drawTextCentered(cx, y + 166, &Text22, detail, INK);

    const char *labels[2] = {"Cancel", action};
    const int gap = 20, bw = (w - 3 * gap) / 2, bh = 48, by = y + h - bh - 18;
    for (int i = 0; i < 2; i++) {
        int bx = x + gap + i * (bw + gap);
        bool chosen = i == v.overlayChoice;
        if (chosen) {
            canvas->fillRoundRect(bx, by, bw, bh, 10, INK);
        } else {
            canvas->drawRoundRect(bx, by, bw, bh, 10, INK);
            canvas->drawRoundRect(bx + 1, by + 1, bw - 2, bh - 2, 9, INK);
        }
        drawTextCentered(bx + bw / 2, by + 32, &Bold22, labels[i], chosen ? PAPER : INK);
    }
}

static void drawDeleteDialog(const ViewState &v) {
    int index = momentIndexByNumber(v.menuMoment);
    Moment moment;
    if (!momentGet(index, moment)) return;
    char title[40], name[32], detail[48], duration[12];
    momentName(moment, name, sizeof(name));
    if (moment.anonymous) name[0] = 'a';
    else if (moment.ultrasonic && !moment.timelapse) name[0] = 'u'; // "Delete ultrasonic moment 3?"
    snprintf(title, sizeof(title), "Delete %s?", name);
    formatTime(duration, sizeof(duration), momentSeconds(moment));
    snprintf(detail, sizeof(detail), "%s  -  can't be undone", duration);
    drawConfirm(v, [] { iconTrash(SW / 2, CONFIRM_Y + 58); }, title, detail, "Delete");
}

static void drawFormatDialog(const ViewState &v) {
    char detail[48];
    int onCard = 0;
    Moment moment;
    for (int i = 0; momentGet(i, moment); i++) {
        if (!moment.samples) onCard++;
    }
    if (storageCardState() == SD_UNREADABLE) snprintf(detail, sizeof(detail), "Erases the card so Zvukopis can use it");
    else snprintf(detail, sizeof(detail), "Erases %d moment%s and all else", onCard, onCard == 1 ? "" : "s");
    drawConfirm(v, [] { iconSdCard(SW / 2 + 24, CONFIRM_Y + 62, 3); }, "Format SD card?", detail, "Format");
}

static void drawResetDialog(const ViewState &v) {
    drawConfirm(v, [] {
        // A circular arrow: start over
        int cx = SW / 2 + 24, cy = CONFIRM_Y + 62;
        drawArc(cx, cy, 16, 30, 330, 4, INK);
        canvas->fillTriangle(cx + 6, cy - 22, cx + 20, cy - 14, cx + 8, cy - 4, INK);
    }, "Reset settings?", "Wi-Fi, tags, schedule, gain; not the card", "Reset");
}

// Auto, or a fixed gain
static void drawGainPicker(const ViewState &v) {
    shadeBehindDialog();
    const int itemH = 40, y = 126, h = 70 + GAIN_CHOICE_COUNT * itemH + 12;
    const int w = SW - 2 * MARGIN - 16, x = (SW - w) / 2;
    dialogBox(y, h);
    drawText(x + 24, y + 44, &Bold32, v.gainOfUltrasound ? "Ultrasound gain" : "Mic gain", INK);
    for (int i = 0; i < GAIN_CHOICE_COUNT; i++) {
        int iy = y + 62 + i * itemH;
        bool chosen = i == v.overlayChoice;
        uint16_t fg = chosen ? PAPER : INK;
        if (chosen) canvas->fillRoundRect(x + 12, iy, w - 24, itemH - 4, 10, INK);
        char label[48];
        if (GAIN_CHOICES[i] == GAIN_AUTO) snprintf(label, sizeof(label), v.gainOfUltrasound ? "Auto  (follows what you hear)" : "Auto  (adjusts while recording)");
        else snprintf(label, sizeof(label), "%d dB%s", GAIN_CHOICES[i], GAIN_CHOICES[i] == 54 ? "  (quiet places)" : GAIN_CHOICES[i] == 0 ? "  (very loud)" : "");
        drawText(x + 56, iy + 26, &Text22, label, fg);
        if (GAIN_CHOICES[i] == (v.gainOfUltrasound ? v.detectorGain : v.gainSetting)) canvas->fillCircle(x + 34, iy + 18, 5, fg);
    }
}

// Varispeed: the top speed, the ramp, and what letting go does; all three
// are set in the same dialog, which stays open until it's left (hold in, or
// the Settings button)
static const int VARISPEED_HOLD_FIRST = VARISPEED_MAX_CHOICE_COUNT + RAMP_COUNT;
static const int VARISPEED_ITEMS = VARISPEED_HOLD_FIRST + 2;

static void drawVarispeedPicker(const ViewState &v) {
    shadeBehindDialog();
    const int itemH = 40, y = 150, h = 70 + VARISPEED_ITEMS * itemH + 48;
    const int w = SW - 2 * MARGIN - 16, x = (SW - w) / 2;
    dialogBox(y, h);
    drawText(x + 24, y + 44, &Bold32, "Varispeed", INK);
    for (int i = 0; i < VARISPEED_ITEMS; i++) {
        int group = i < VARISPEED_MAX_CHOICE_COUNT ? 0 : i < VARISPEED_HOLD_FIRST ? 1 : 2;
        int iy = y + 62 + i * itemH + group * 18;
        bool chosen = i == v.overlayChoice;
        uint16_t fg = chosen ? PAPER : INK;
        if (chosen) canvas->fillRoundRect(x + 12, iy, w - 24, itemH - 4, 10, INK);
        char label[48];
        bool current;
        if (group == 0) {
            int top = VARISPEED_MAX_CHOICES[i];
            snprintf(label, sizeof(label), "Up to %dx%s", top, top == 1 ? "  (never faster)" : top == 2 ? "  (tape-like)" : top == 6 ? "  (wild)" : "");
            current = top == v.varispeedMax;
        } else if (group == 1) {
            int ramp = i - VARISPEED_MAX_CHOICE_COUNT;
            const char *name = varispeedRampName(ramp);
            snprintf(label, sizeof(label), "%c%s ramp", toupper((uint8_t)name[0]), name + 1);
            current = ramp == v.varispeedRamp;
        } else {
            bool hold = i == VARISPEED_HOLD_FIRST + 1;
            snprintf(label, sizeof(label), hold ? "Let go: speed stays" : "Let go: back to normal");
            current = hold == v.varispeedHold;
        }
        if (i == VARISPEED_MAX_CHOICE_COUNT || i == VARISPEED_HOLD_FIRST) dottedLine(x + 24, x + w - 24, iy - 10);
        drawText(x + 56, iy + 26, &Text22, label, fg);
        if (current) canvas->fillCircle(x + 34, iy + 18, 5, fg);
    }
}

// Tilt control: one row for each thing that can be set, and a press moves
// that row to its next value. Like the varispeed dialog it stays open until
// it's left.
enum TiltRow { TILT_ROW_SIDE, TILT_ROW_SIDE_WAY, TILT_ROW_FRONT, TILT_ROW_FRONT_WAY, TILT_ROW_FULL, TILT_ROW_CURVE, TILT_ROW_LOUD, TILT_ROWS };

static void tiltRowText(const TiltSettings &tilt, int row, char *label, size_t len) {
    static const char *const roles[TILT_ROLE_COUNT] = {"nothing", "speed", "volume"};
    static const char *const curves[CURVE_COUNT] = {"gentle at first", "even", "quick at first"};
    switch (row) {
    case TILT_ROW_SIDE: snprintf(label, len, "Tilt sideways: %s", roles[tilt.role[0] % TILT_ROLE_COUNT]); break;
    case TILT_ROW_FRONT: snprintf(label, len, "Tilt forward or back: %s", roles[tilt.role[1] % TILT_ROLE_COUNT]); break;
    case TILT_ROW_SIDE_WAY:
    case TILT_ROW_FRONT_WAY: {
        int turn = row == TILT_ROW_SIDE_WAY ? 0 : 1;
        const char *more = tilt.role[turn] == TILT_VOLUME ? "louder" : "faster";
        const char *way = turn == 0 ? (tilt.reversed[0] ? "Left" : "Right") : (tilt.reversed[1] ? "Back" : "Forward");
        if (tilt.role[turn] == TILT_OFF) snprintf(label, len, "     (not used)");
        else snprintf(label, len, "     %s is %s", way, more);
        break;
    }
    case TILT_ROW_FULL: snprintf(label, len, "Full effect at %d degrees", tilt.fullDeg); break;
    case TILT_ROW_CURVE: snprintf(label, len, "Curve: %s", curves[tilt.curve % CURVE_COUNT]); break;
    default: snprintf(label, len, "Loudest: %dx", tilt.loud); break;
    }
}

// A press on a row: its next value
static void tiltRowNext(TiltSettings &tilt, int row) {
    switch (row) {
    case TILT_ROW_SIDE:
    case TILT_ROW_FRONT: {
        int turn = row == TILT_ROW_SIDE ? 0 : 1, other = 1 - turn;
        uint8_t was = tilt.role[turn];
        tilt.role[turn] = (was + 1) % TILT_ROLE_COUNT;
        // Speed and volume are each one turn's: taken from the other turn, that one gets what this one had
        if (tilt.role[turn] != TILT_OFF && tilt.role[other] == tilt.role[turn]) tilt.role[other] = was;
        break;
    }
    case TILT_ROW_SIDE_WAY: tilt.reversed[0] = !tilt.reversed[0]; break;
    case TILT_ROW_FRONT_WAY: tilt.reversed[1] = !tilt.reversed[1]; break;
    case TILT_ROW_FULL: {
        int at = 0;
        for (int i = 0; i < TILT_FULL_CHOICE_COUNT; i++) {
            if (TILT_FULL_CHOICES[i] == tilt.fullDeg) at = i;
        }
        tilt.fullDeg = TILT_FULL_CHOICES[(at + 1) % TILT_FULL_CHOICE_COUNT];
        break;
    }
    case TILT_ROW_CURVE: tilt.curve = (tilt.curve + 1) % CURVE_COUNT; break;
    default: {
        int at = 0;
        for (int i = 0; i < TILT_LOUD_CHOICE_COUNT; i++) {
            if (TILT_LOUD_CHOICES[i] == tilt.loud) at = i;
        }
        tilt.loud = TILT_LOUD_CHOICES[(at + 1) % TILT_LOUD_CHOICE_COUNT];
        break;
    }
    }
}

static void drawTiltPicker(const ViewState &v) {
    TiltSettings tilt;
    memcpy(&tilt, v.tilt, sizeof(tilt));
    shadeBehindDialog();
    const int itemH = 40, y = 150, h = 100 + TILT_ROWS * itemH + 2 * 18 + 30;
    const int w = SW - 2 * MARGIN - 16, x = (SW - w) / 2;
    dialogBox(y, h);
    drawText(x + 24, y + 44, &Bold32, "Tilt control", INK);
    drawText(x + 24, y + 72, &Text17, "Hold the Settings button while a moment plays", INK);
    for (int i = 0; i < TILT_ROWS; i++) {
        int group = i < TILT_ROW_FULL ? 0 : 1;
        int iy = y + 92 + i * itemH + group * 18;
        bool chosen = i == v.overlayChoice;
        uint16_t fg = chosen ? PAPER : INK;
        if (chosen) canvas->fillRoundRect(x + 12, iy, w - 24, itemH - 4, 10, INK);
        if (i == TILT_ROW_FULL) dottedLine(x + 24, x + w - 24, iy - 10);
        char label[48];
        tiltRowText(tilt, i, label, sizeof(label));
        drawText(x + 28, iy + 26, &Text22, label, fg);
    }
}

// Analysis: which view, how far up its frequency scale goes, or back to the
// list. The two views come first, in the order of SpectrumView; then the
// scales, in the order of SCALE_ZOOMS; the way back last.
static const char *const VIEW_NAMES[] = {"Spectrogram", "Spectrum (FFT)"};
static const int VIEW_SCALE_FIRST = 2;
static const int VIEW_BACK = VIEW_SCALE_FIRST + SCALE_COUNT;
static const int VIEW_CHOICE_COUNT = VIEW_BACK + 1;

static void drawViewPicker(const ViewState &v) {
    shadeBehindDialog();
    const int itemH = 44, y = 160, h = 70 + VIEW_CHOICE_COUNT * itemH + 48;
    const int w = SW - 2 * MARGIN - 16, x = (SW - w) / 2;
    dialogBox(y, h);
    drawText(x + 24, y + 44, &Bold32, "Analysis", INK);
    for (int i = 0; i < VIEW_CHOICE_COUNT; i++) {
        int group = i < VIEW_SCALE_FIRST ? 0 : i < VIEW_BACK ? 1 : 2;
        int iy = y + 62 + i * itemH + group * 18;
        bool chosen = i == v.overlayChoice;
        uint16_t fg = chosen ? PAPER : INK;
        if (chosen) canvas->fillRoundRect(x + 12, iy, w - 24, itemH - 4, 10, INK);
        char label[32];
        bool current = false; // the view shown now, and the scale it is shown on
        if (group == 0) {
            strlcpy(label, VIEW_NAMES[i], sizeof(label));
            current = i == v.spectrumView;
        } else if (group == 1) {
            int scale = i - VIEW_SCALE_FIRST;
            snprintf(label, sizeof(label), "0 to %d kHz", (int)(SPECTRUM_HIGH_HZ / SCALE_ZOOMS[scale] / 1000));
            current = scale == v.spectrumScale;
        } else {
            strlcpy(label, "Back to the moments", sizeof(label));
        }
        if (i == VIEW_SCALE_FIRST || i == VIEW_BACK) dottedLine(x + 24, x + w - 24, iy - 10);
        drawText(x + 56, iy + 28, &Text22, label, fg);
        if (current) canvas->fillCircle(x + 34, iy + 20, 5, fg);
    }
}

// Tag the moment, or delete it
static void drawMenu(const ViewState &v) {
    int index = momentIndexByNumber(v.menuMoment);
    Moment moment;
    if (!momentGet(index, moment)) return;
    shadeBehindDialog();
    // With many tags the list scrolls, the highlighted item kept in view
    const int itemH = 50, y = 140, items = menuItems();
    const int visible = constrain((listBottom() - 6 - y - 90) / itemH, 4, items);
    const int first = v.overlayChoice < visible ? 0 : min(v.overlayChoice - visible + 1, items - visible);
    const int h = 76 + visible * itemH + 14;
    const int w = SW - 2 * MARGIN - 16, x = (SW - w) / 2;
    dialogBox(y, h);
    char title[32];
    momentName(moment, title, sizeof(title));
    drawText(x + 24, y + 46, fittingFont(title, w - 24 - 52, &Bold32, &Bold27, &Bold22), title, INK);
    if (first > 0) canvas->fillTriangle(x + w - 36, y + 44, x + w - 44, y + 54, x + w - 28, y + 54, INK); // more above
    if (first + visible < items) canvas->fillTriangle(x + w - 36, y + h - 10, x + w - 44, y + h - 20, x + w - 28, y + h - 20, INK); // more below

    for (int i = first; i < first + visible; i++) {
        int iy = y + 70 + (i - first) * itemH;
        bool chosen = i == v.overlayChoice;
        uint16_t fg = chosen ? PAPER : INK;
        if (chosen) canvas->fillRoundRect(x + 12, iy, w - 24, itemH - 4, 10, INK);
        int cy = iy + (itemH - 4) / 2;
        const char *label;
        Category category;
        if (i == menuAnalysis() && !chosen && i > first) dottedLine(x + 24, x + w - 24, iy - 2); // tags above, actions below
        if (i < menuAnalysis()) {
            int tag = 1 + i;
            iconTag(tag, x + 44, cy, 13, fg);
            category = configCategory(tag); // kept to the end of the loop's pass: the label points into it
            label = category.name;
            if (moment.tag == tag) {
                // Check mark: choosing it again removes the tag
                canvas->drawLine(x + w - 56, cy, x + w - 48, cy + 8, fg);
                canvas->drawLine(x + w - 56, cy + 1, x + w - 48, cy + 9, fg);
                canvas->drawLine(x + w - 48, cy + 8, x + w - 34, cy - 8, fg);
                canvas->drawLine(x + w - 48, cy + 9, x + w - 34, cy - 7, fg);
            }
        } else if (i == menuAnalysis()) {
            iconBars(x + 44, cy, 12, fg);
            label = "Frequency analysis";
        } else if (i == menuNormalize()) {
            label = v.menuNormalizing ? "Normalizing..." : moment.normalized ? "Normalized" : "Normalize to -0.5 dBFS";
        } else if (i == menuDelete()) {
            label = "Delete...";
        } else {
            label = "Cancel";
        }
        drawText(x + 76, cy + 8, i < menuAnalysis() ? &Bold22 : &Text22, label, fg);
    }
}

// Opening quotation mark, two "6" shapes; x, y is its top left. Returns its height.
static int drawQuoteMark(int x, int y) {
    for (int i = 0; i < 2; i++) {
        int cx = x + 10 + i * 26, cy = y + 24;
        canvas->fillCircle(cx, cy, 9, INK);
        canvas->fillTriangle(cx - 9, cy - 1, cx - 2, cy - 1, cx + 8, cy - 24, INK); // the tail
        canvas->fillTriangle(cx - 9, cy - 1, cx + 8, cy - 24, cx + 11, cy - 21, INK);
    }
    return 34;
}

// The quote is the page: left-aligned like a book, as large as it fits,
// centred between the top rows and the bottom of the screen

// The right of the sleep screen's top row: the battery, and while the cable
// is in, the bolt before it; while it charges and the time is known, also
// how long it still takes, "1h 20m to 100%". No card: asleep, nobody needs it.
static void drawSleepStatus(const ViewState &v) {
    int x = SW - MARGIN, cy = TITLE_BASELINE - 8;
    char buf[24];
    if (v.battery >= 0) {
        x = iconBattery(x, cy, v.battery) - 8;
        snprintf(buf, sizeof(buf), "%d%%", v.battery);
        drawTextRight(x, TITLE_BASELINE, STATUS_FONT, buf, INK);
        x -= textWidth(STATUS_FONT, buf) + 10;
    }
    if (!v.usb) return;
    iconBolt(x - 6, cy);
    x -= 26;
    if (v.charge != CHARGE_CHARGING || v.chargeMinutes <= 0) return;
    int hours = v.chargeMinutes / 60, minutes = v.chargeMinutes % 60;
    if (hours && minutes) snprintf(buf, sizeof(buf), "%dh %dm to 100%%", hours, minutes);
    else if (hours) snprintf(buf, sizeof(buf), "%dh to 100%%", hours);
    else snprintf(buf, sizeof(buf), "%dm to 100%%", minutes);
    drawTextRight(x, TITLE_BASELINE, STATUS_FONT, buf, INK);
}

// What the sleep screen says about recordings that are planned: when the next
// one is, or for recordings at intervals how often and until when (the next
// time would be out of date after the first of them, and the sleeping screen
// is not redrawn for each). Also that the clock is not set, when recordings
// wait for it. Empty when there is nothing to say.
static void sleepPlanText(const ViewState &v, char *buf, size_t len) {
    buf[0] = 0;
    if (v.nextScheduleMinute >= 0 && v.nextScheduleEvery > 0) { // "Records every 15 min until 19 Dec 12:00"
        char every[20], until[16];
        formatEvery(every, sizeof(every), v.nextScheduleEvery, false);
        time_t last = (time_t)v.nextScheduleUntil * 60;
        bool today = v.clockMinute >= 0 && dayKey(last) == dayKey((time_t)v.clockMinute * 60);
        formatLocal(until, sizeof(until), today ? "%H:%M" : "%e %b %H:%M", last);
        snprintf(buf, len, "Records %s until %s", every, until);
    } else if (v.nextScheduleMinute >= 0) {
        char when[16];
        time_t next = (time_t)v.nextScheduleMinute * 60;
        bool today = v.clockMinute >= 0 && dayKey(next) == dayKey((time_t)v.clockMinute * 60);
        formatLocal(when, sizeof(when), today ? "%H:%M" : "%e %b %H:%M", next);
        snprintf(buf, len, "Records at %s", when);
    } else if (v.scheduleCount > 0 && v.clockMinute < 0) {
        strlcpy(buf, "Clock not set: nothing will record", len);
    }
}

static void drawSleepScreen(const ViewState &v) {
    // The top row: the name, and the battery with what the cable does. Under
    // it a row for the recordings that are planned, only when there are any:
    // somebody who put the device out to record has to see that it will.
    // With the top row hidden (Advanced settings) the name, the battery and
    // the line go: the quote, and above it only the recordings that are planned.
    char plan[48];
    sleepPlanText(v, plan, sizeof(plan));
    bool status = !v.sleepBare;
    if (!v.sleepBare) drawText(MARGIN, TITLE_BASELINE, &Bold22, "Zvukopis", INK);
    if (status) drawSleepStatus(v);
    if (plan[0]) {
        int baseline = status ? SECOND_BASELINE : TITLE_BASELINE;
        // The longest, recordings at intervals with the day they end, in a smaller size
        iconClock(MARGIN + 11, baseline - 8, 11, INK);
        drawText(MARGIN + 34, baseline, fittingFont(plan, SW - 2 * MARGIN - 34, &Bold22, &Text22, &Text17), plan, INK);
    }
    const int ruleY = plan[0] && status ? HEADER_LINE_Y : TITLE_BASELINE + 16;
    if (!v.sleepBare) canvas->fillRect(MARGIN, ruleY, SW - 2 * MARGIN, 2, INK);
    const int listTop = ruleY + 16;

    // How to wake: the PWR button is on the right edge, about 5 mm above the
    // rocker (which sits beside the first list row), so the pointer goes there;
    // and the rocker itself: holding it in records at once. Both are part of
    // the button guide, so they go with it.
    const int py = listTop + 4, ry = listTop + 48;
    const bool pointers = v.guide || v.sleepIntro; // the introduction always says how to wake
    if (pointers) {
        canvas->fillRect(SW - 30, py - 2, 16, 5, INK);
        canvas->fillTriangle(SW - 14, py - 8, SW - 14, py + 8, SW - 4, py, INK);
        drawTextRight(SW - 42, py + 8, &Text22, "Hold 1 s to wake", INK);
        canvas->fillRect(14, ry - 2, 16, 5, INK);
        canvas->fillTriangle(14, ry - 8, 14, ry + 8, 4, ry, INK);
        drawText(42, ry + 8, &Text22, "Hold in to record", INK);
    }

    const int top = pointers ? ry + 30 : listTop + 36, width = SW - 2 * MARGIN; // below both pointers
    const int bottom = SH - 36;
    if (v.sleepIntro) {
        // What it is, how to wake it, where its guide is; the sentences are the guide's own
        int y = drawWrapped(MARGIN, top + 40, width, 36, &Bold27, "Zvukopis is a pocket recorder for sonic moments.", true, false);
        y = drawWrapped(MARGIN, y + 8, width, 30, &Text22,
                        "A moment is a recording: the sound of here and now, kept with its time, a waveform and a tag.", true, false);
        y = drawWrapped(MARGIN, y + 16, width, 30, &Text22,
                        "Hold the Sleep button for a second to wake Zvukopis up. It is the small button on the right side, marked with a moon icon.", true, false);
        y = drawWrapped(MARGIN, y + 16, width, 30, &Text22,
                        "The user guide is in the library: move up from New recording to the book button and press in.", true, false);
        // The guide's page on the web: the code at the left, its address beside it
        const int qrSize = min(150, bottom - (y - 8));
        const int qrY = bottom - qrSize, tx = MARGIN + qrSize + 20;
        drawQr(GUIDE_URL, MARGIN, qrY, qrSize);
        int ty = drawWrapped(tx, qrY + 28, SW - MARGIN - tx, 30, &Text22, "The guide with pictures is on the web:", true, false);
        drawWrapped(tx, ty + 6, SW - MARGIN - tx, 30, &Bold22, "zvukopis.lom.audio /guide", true, false);
        return;
    }

    // "Pauline Oliveros, Deep Listening" -> author, then the work below
    struct { const char *text, *source; } quote = {sleepQuote, sleepQuoteSource};
    char author[64];
    strlcpy(author, quote.source, sizeof(author));
    char *comma = strchr(author, ',');
    const char *work = nullptr;
    if (comma) {
        *comma = 0;
        work = quote.source + (comma - author) + 1;
        while (*work == ' ') work++;
    }

    struct Size {
        const GFXfont *font;
        int lineHeight;
    };
    static const Size sizes[] = {{&Italic40, 52}, {&Italic33, 44}, {&Italic27, 36}, {&Italic22, 30}};
    const int markH = 34 + 14, byline = 22 + 34 + (work ? 26 : 0);
    const Size *size = &sizes[0];
    int textH = 0;
    for (const Size &s : sizes) {
        size = &s;
        textH = drawWrapped(MARGIN, 0, width, s.lineHeight, s.font, quote.text, false, false);
        if (markH + textH + byline <= bottom - top) break;
    }
    int y = top + max(0, (bottom - top - markH - textH - byline) / 2);
    y += drawQuoteMark(MARGIN, y) + 14;
    y = drawWrapped(MARGIN, y + size->lineHeight - 12, width, size->lineHeight, size->font, quote.text, true, false);
    y += 22 - size->lineHeight + 12;
    if (!author[0]) return; // a quote of the owner's without a name under it
    canvas->fillRect(MARGIN, y, 40, 2, INK);
    drawText(MARGIN, y + 30, &Bold22, author, INK);
    if (work) drawText(MARGIN, y + 56, &Text17, work, INK);
}

// Context hints: what the rocker does on the first line, the Settings and Sleep buttons on the second
static void drawFooter(const ViewState &v) {
    if (!v.guide) return; // Settings > Button guide
    struct Hint {
        HintIcon icon;
        const char *label;
    } rocker[3], keys[2];
    int nr = 0, nk = 0;
    bool menuKeys = true; // the Settings button for the menu, the Sleep button to sleep
    bool playing = v.audio == AUDIO_PLAYING;
    if (v.audio == AUDIO_SAVING || v.audio == AUDIO_FORMATTING) {
        menuKeys = false; // nothing to press meanwhile
    } else if (v.audio == AUDIO_RECORDING) {
        rocker[nr++] = {HINT_CLICK, "Stop recording"};
        menuKeys = false;
    } else if (v.overlay != OVERLAY_NONE) {
        // The press label says what will happen to the highlighted item
        const char *press = "Choose";
        if (v.overlay == OVERLAY_MENU) {
            Moment moment;
            if (v.overlayChoice < menuAnalysis()) {
                bool tagged = momentGet(momentIndexByNumber(v.menuMoment), moment) && moment.tag == 1 + v.overlayChoice;
                press = tagged ? "Remove tag" : "Tag";
            } else if (v.overlayChoice == menuAnalysis()) {
                press = "Open";
            } else if (v.overlayChoice == menuNormalize()) {
                bool done = momentGet(momentIndexByNumber(v.menuMoment), moment) && moment.normalized;
                press = v.menuNormalizing || done ? "Close" : "Normalize";
            } else {
                press = v.overlayChoice == menuDelete() ? "Delete..." : "Cancel";
            }
        } else if (v.overlay == OVERLAY_GAIN) {
            press = "Use";
        } else if (v.overlay == OVERLAY_VIEW) {
            press = v.overlayChoice == VIEW_BACK ? "Back" : "Show";
        } else if (v.overlay == OVERLAY_VARISPEED) {
            press = "Use";
        } else if (v.overlay == OVERLAY_TILT) {
            press = "Change";
        } else if (v.overlayChoice == 0) {
            press = "Cancel";
        } else {
            press = v.overlay == OVERLAY_CONFIRM_DELETE ? "Delete" : v.overlay == OVERLAY_CONFIRM_FORMAT ? "Format"
                  : v.overlay == OVERLAY_CONFIRM_RESET ? "Reset" : "Remove";
        }
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, press};
        rocker[nr++] = {HINT_HOLD_CLICK, v.overlay == OVERLAY_VARISPEED || v.overlay == OVERLAY_TILT ? "Hold: done" : "Hold: cancel"};
        menuKeys = false; // the Settings button still closes it; the hold hint already says how to leave
    } else if (v.screen == SCREEN_TRANSFER) {
        rocker[nr++] = {HINT_CLICK, "Stop the web interface"};
        menuKeys = false;
    } else if (v.screen == SCREEN_CARD_READER) {
        rocker[nr++] = {HINT_CLICK, "Leave (restarts)"};
        menuKeys = false;
    } else if (v.screen == SCREEN_USB_MIC) {
        rocker[nr++] = {HINT_UPDOWN, "Mic gain"};
        rocker[nr++] = {HINT_CLICK, "Leave (restarts)"};
        menuKeys = false;
    } else if (v.screen == SCREEN_SETTINGS) {
        // In the order of SettingsRow
        static const char *const presses[SET_ROWS] = {"Change", "Turn on or off", "Change", "Change", "Change", "Open", "Start", "Start", "Sync now", "Hide", "Start", "Start", "Format...", "How", "Reset...", "Open", "Change"};
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, v.selected == ROW_BACK ? "Back" : presses[settingsRowAt(v.settingsAdvanced, v.selected)]};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
    } else if (v.screen == SCREEN_SPECTRUM) {
        if (playing) rocker[nr++] = {HINT_UPDOWN, "Up or down: speed"};
        else rocker[nr++] = {HINT_UPDOWN, "Contrast"};
        rocker[nr++] = {HINT_CLICK, playing ? "Stop" : "Play"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: options"};
    } else if (v.screen == SCREEN_UPDATE) {
        rocker[nr++] = {HINT_CLICK, "Back"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
    } else if (v.screen == SCREEN_LIBRARY) {
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, v.selected == ROW_BACK ? "Back" : "Read"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
    } else if (v.screen == SCREEN_READER) {
        rocker[nr++] = {HINT_UPDOWN, "Page"};
        rocker[nr++] = {HINT_CLICK, "Next page"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: library"};
    } else if (v.screen == SCREEN_SCHEDULE) {
        // A press that would do nothing gets no hint: no room for one more
        // entry, or no clock to set one by
        bool clockSet = v.clockMinute >= 0;
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        if (v.selected == ROW_BACK) {
            rocker[nr++] = {HINT_CLICK, "Back"};
        } else if (v.selected == 0) {
            if (clockSet && v.scheduleCount < MAX_SCHEDULES) rocker[nr++] = {HINT_CLICK, "Add"};
            rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
        } else {
            if (clockSet) rocker[nr++] = {HINT_CLICK, "Change"};
            rocker[nr++] = {HINT_HOLD_CLICK, "Hold: remove"};
        }
    } else if (v.screen == SCREEN_SCHEDULE_EDIT) {
        if (v.editPart != PART_NONE) {
            rocker[nr++] = {HINT_UPDOWN, v.selected == EDIT_REPEAT || editRowAt(v.selected, v.editRepeat) == EDIT_MERGE ? "Change" : "Change, hold to go faster"};
            rocker[nr++] = {HINT_CLICK, v.editPart == PART_HOURS ? "Minutes" : "Done"};
        } else {
            int64_t start;
            rocker[nr++] = {HINT_UPDOWN, "Select"};
            if (v.selected == ROW_BACK) rocker[nr++] = {HINT_CLICK, "Back"};
            else if (editRowAt(v.selected, v.editRepeat) != EDIT_SAVE) rocker[nr++] = {HINT_CLICK, "Change"};
            else if (editCheck(v.editDay, v.editTime, v.editRepeat, v.editEvery, v.editSpan, v.editSeconds, (int64_t)v.clockMinute * 60, start) == EDIT_OK) rocker[nr++] = {HINT_CLICK, "Save"};
            if (editRowAt(v.selected, v.editRepeat) != EDIT_SAVE) rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
        }
    } else if (v.screen == SCREEN_DETECTOR) {
        bool tuning = v.detectorMode == DETECT_HETERODYNE;
        rocker[nr++] = {HINT_UPDOWN, tuning ? "Frequency" : "Slower or faster"};
        rocker[nr++] = {HINT_CLICK, v.detectorRecording ? "Stop" : "Record"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
        keys[nk++] = {HINT_BOOT, tuning ? "Stretching" : "Heterodyne"};
        keys[nk++] = {HINT_PWR, "Hold 1 s"};
        menuKeys = false;
    } else if (v.screen == SCREEN_CALENDAR) {
        rocker[nr++] = {HINT_UPDOWN, "Day"};
        rocker[nr++] = {HINT_CLICK, v.selected == ROW_BACK ? "Back" : "Open day"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: back"};
    } else if (playing && (v.screen == SCREEN_LIST || v.screen == SCREEN_DAY)) {
        rocker[nr++] = {HINT_UPDOWN, "Up or down: speed"};
        rocker[nr++] = {HINT_CLICK, "Stop"}; // the hold hint is back once stopped (its row would overflow)
    } else if (v.selected < 0) {
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, v.screen == SCREEN_DAY ? "Back" : v.selected == ROW_LIBRARY ? "Open library" : v.selected == ROW_DETECTOR ? "Listen to ultrasound" : "Open calendar"};
    } else if (v.screen == SCREEN_LIST && v.selected == ROW_NEXT_SCHEDULED && v.scheduleCount > 0) {
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, "All scheduled"};
    } else if (v.screen == SCREEN_LIST && v.selected == 0) {
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, "Record"};
    } else {
        rocker[nr++] = {HINT_UPDOWN, "Select"};
        rocker[nr++] = {HINT_CLICK, "Play"};
        rocker[nr++] = {HINT_HOLD_CLICK, "Hold: actions"};
    }
    if (menuKeys) {
        keys[nk++] = {HINT_BOOT, partOfSettings(v.screen) || v.overlay != OVERLAY_NONE ? "Close" : "Open"};
        keys[nk++] = {HINT_PWR, "Hold 1 s"};
    }

    // Rocker hints read "gesture: what happens", like the legend on the empty
    // screen; they flow over up to two lines, the keys take the third
    char labels[3][40];
    for (int i = 0; i < nr; i++) {
        const char *prefix = rocker[i].icon == HINT_UPDOWN ? "Up or down: " : rocker[i].icon == HINT_CLICK ? "Press in: " : "Hold in: ";
        const char *what = rocker[i].label;
        if (strncmp(what, "Hold: ", 6) == 0) what += 6;
        else if (strncmp(what, "Up or down: ", 12) == 0) what += 12;
        bool acronym = isupper((uint8_t)what[0]) && isupper((uint8_t)what[1]); // "FFT" stays as it is
        snprintf(labels[i], sizeof(labels[i]), "%s%c%s", prefix, acronym ? what[0] : tolower((uint8_t)what[0]), what + 1);
        rocker[i].label = labels[i];
    }
    canvas->drawFastHLine(MARGIN, FOOTER_LINE_Y, SW - 2 * MARGIN, INK);
    const int gap = 22, lineH = 34, maxLines = 3;
    int x = MARGIN, line = 0;
    auto place = [&](HintIcon icon, const char *label) {
        int iconW = icon == HINT_UPDOWN ? 20 : icon == HINT_CLICK ? 26 : icon == HINT_HOLD_CLICK ? 40
                    : textWidth(&Text17, icon == HINT_PWR ? "Sleep" : "Settings") + 12 + 8;
        int w = iconW + textWidth(&Text22, label);
        if (x > MARGIN && x + w > SW - MARGIN) {
            x = MARGIN;
            line++;
        }
        if (line >= maxLines) return;
        drawHint(x, FOOTER_LINE_Y + 28 + line * lineH, icon, label);
        x += w + gap;
    };
    for (int i = 0; i < nr; i++) place(rocker[i].icon, rocker[i].label);
    if (nk > 0 && x > MARGIN) {
        x = MARGIN;
        line++;
    }
    for (int i = 0; i < nk; i++) place(keys[i].icon, keys[i].label);
}

// The battery has run out and the board is about to switch itself off. The
// page stays on the panel without power, so it says what happened and what
// brings Zvukopis back.
static void drawBatteryEmpty() {
    drawText(MARGIN, TITLE_BASELINE, &Bold22, "Zvukopis", INK);
    if (clockValid()) { // the day too: the page may be found weeks later
        char when[24], buf[40];
        formatLocal(when, sizeof(when), "%e %b, %H:%M", time(nullptr));
        snprintf(buf, sizeof(buf), "Switched off %s", when);
        drawText(MARGIN, SECOND_BASELINE, &Text22, buf, INK);
    }
    canvas->fillRect(MARGIN, HEADER_LINE_Y, SW - 2 * MARGIN, 2, INK);

    // A battery with nothing in it
    const int cx = SW / 2, w = 150, h = 72, x = cx - (w + 12) / 2, y = 250;
    canvas->fillRoundRect(x, y, w, h, 12, INK);
    canvas->fillRoundRect(x + 6, y + 6, w - 12, h - 12, 6, PAPER);
    canvas->fillRoundRect(x + w, y + h / 2 - 15, 12, 30, 4, INK);
    drawTextCentered(cx, 410, &Bold44, "Battery empty", INK);
    drawTextCentered(cx, 458, &Text22, "Zvukopis has switched itself off", INK);
    drawTextCentered(cx, 488, &Text22, "Plug in USB to charge it", INK);
}

static void render(const ViewState &v) {
    canvas->fillScreen(PAPER);
    if (v.batteryEmpty) {
        drawBatteryEmpty();
        return;
    }
    if (v.sleeping) {
        drawSleepScreen(v); // its own pointer says how to wake, so no footer
        return;
    }
    if (v.audio == AUDIO_RECORDING || v.audio == AUDIO_SAVING || v.quickRecord) {
        drawRecordingView(v);
    } else {
        switch (v.screen) {
        case SCREEN_LIST: drawList(v); break;
        case SCREEN_CALENDAR: drawCalendar(v); break;
        case SCREEN_DAY: drawDay(v); break;
        case SCREEN_SETTINGS: drawSettings(v); break;
        case SCREEN_TRANSFER: drawTransfer(v); break;
        case SCREEN_CARD_READER: drawCardReader(v); break;
        case SCREEN_USB_MIC: drawUsbMic(v); break;
        case SCREEN_SCHEDULE: drawScheduleScreen(v); break;
        case SCREEN_SPECTRUM: drawSpectrum(v); break;
        case SCREEN_LIBRARY: drawLibrary(v); break;
        case SCREEN_UPDATE: drawUpdate(v); break;
        case SCREEN_READER: drawReader(v); break;
        case SCREEN_SCHEDULE_EDIT: drawScheduleEdit(v); break;
        case SCREEN_DETECTOR: drawDetector(v); break;
        }
        switch (v.overlay) {
        case OVERLAY_MENU: drawMenu(v); break;
        case OVERLAY_CONFIRM_DELETE: drawDeleteDialog(v); break;
        case OVERLAY_CONFIRM_FORMAT: drawFormatDialog(v); break;
        case OVERLAY_CONFIRM_RESET: drawResetDialog(v); break;
        case OVERLAY_GAIN: drawGainPicker(v); break;
        case OVERLAY_VIEW: drawViewPicker(v); break;
        case OVERLAY_VARISPEED: drawVarispeedPicker(v); break;
        case OVERLAY_TILT: drawTiltPicker(v); break;
        case OVERLAY_CONFIRM_UNSCHEDULE: drawUnscheduleDialog(v); break;
        }
    }
    drawFooter(v);
}

// --- Panel output ---

static void pushPartial(const ViewState &v) {
    uint32_t start = millis();
    Serial.printf("[display] %lu ms: refresh (screen %d, selected %d, moments %d, audio %d, overlay %d)\n",
                  start, v.screen, v.selected, v.momentCount, v.audio, v.overlay);
    // The whole buffer every time: a sub-window made the panel show the band in
    // the wrong place, and the transfer is only ~40 ms of the ~0.5 s update
    audioDetectorIgnore(true);
    EPD_3IN97_Display_Partial(canvas->getBuffer(), 0, 0, EPD_3IN97_WIDTH, EPD_3IN97_HEIGHT);
    audioDetectorIgnore(false);
    Serial.printf("[display] partial refresh took %lu ms\n", millis() - start);
}

static int cleans = 0; // gentle cleans (pushClean) since the last full refresh

static void pushFull() {
    uint32_t start = millis();
    fullRefreshRunning = true;
    audioDetectorIgnore(true);
    EPD_3IN97_Init();
    EPD_3IN97_Display_Base(canvas->getBuffer()); // writes both panel buffers, which partial refreshes build on
    audioDetectorIgnore(false);
    fullRefreshRunning = false;
    cleans = 0;
    Serial.printf("[display] %lu ms: full refresh took %lu ms\n", start, millis() - start);
}

// Clears the remains of earlier pictures without the black and white flashes
// of a full refresh. The panel is told that it shows the opposite of the new
// picture: a partial refresh, which leaves alone the dots that don't change,
// then drives every dot, once and straight to its colour. It takes about half
// a second at any temperature, where the full one takes 2.2 to 5.5 s.
// It pushes the ink one way only, where a full refresh goes back and forth, so
// after CLEANS_BEFORE_FULL of these in a row comes a full one. Going to sleep
// is always a full one, and starts the count again.
static const int CLEANS_BEFORE_FULL = 8;
static const int SLEEP_BATTERY_STEP = 5;     // points the sleep screen's battery figure may be behind, on battery
static const int SLEEP_CHARGE_PARTIALS = 10; // partial refreshes of the sleep screen while it charges, before a full one

static void pushClean() {
    if (!asleepFrame || cleans >= CLEANS_BEFORE_FULL) {
        pushFull();
        return;
    }
    uint32_t start = millis();
    const uint8_t *frame = canvas->getBuffer();
    asleepFrameValid = false; // only of use while asleep, so its memory serves here
    for (size_t i = 0; i < FRAME_BYTES; i++) asleepFrame[i] = ~frame[i];
    fullRefreshRunning = true;
    audioDetectorIgnore(true);
    EPD_3IN97_Display_Partial_From(asleepFrame, frame);
    audioDetectorIgnore(false);
    fullRefreshRunning = false;
    cleans++;
    Serial.printf("[display] %lu ms: gentle clean %d took %lu ms\n", start, cleans, millis() - start);
}

// Waking from the sleep screen: a partial refresh from the picture the panel
// still shows. It takes about half a second at any temperature, where a full
// refresh takes 2.2 s in a warm room and 5.5 s in the cold. The init's
// hardware reset is what ends the panel's deep sleep. What the partial refresh
// leaves of the sleep screen, the idle clean (pushClean) clears a little later.
static void pushWake() {
    uint32_t start = millis();
    EPD_3IN97_Init();
    if (asleepFrameValid) EPD_3IN97_Display_Partial_From(asleepFrame, canvas->getBuffer());
    else EPD_3IN97_Display_Base(canvas->getBuffer());
    Serial.printf("[display] %lu ms: waking with a %s refresh took %lu ms\n", start, asleepFrameValid ? "partial" : "full", millis() - start);
}

// Raw panel buffer (landscape, 1 bit per pixel) as base64, with the rotation so a viewer can turn it upright
static void dumpScreenshot() {
    const size_t inLen = EPD_3IN97_WIDTH / 8 * EPD_3IN97_HEIGHT;
    size_t capacity = 4 * ((inLen + 2) / 3) + 1, outLen = 0;
    unsigned char *out = (unsigned char *)ps_malloc(capacity);
    if (!out) return;
    mbedtls_base64_encode(out, capacity, &outLen, canvas->getBuffer(), inLen);
    Serial.printf("SCREENSHOT-BEGIN rotation=%d\n", SCREEN_ROTATION);
    for (size_t i = 0; i < outLen; i += 76) {
        Serial.write(out + i, min((size_t)76, outLen - i));
        Serial.println();
    }
    Serial.println("SCREENSHOT-END");
    free(out);
}

static void displayTask(void *) {
    ViewState shown = currentView();
    int partials = 0;     // partial refreshes since the last full one
    int playPartials = 0; // those of them made while a moment played
    for (;;) {
        uint32_t chargeAsked = chargeAsk;
        uint32_t ask = napAsk; // read before the look: the answer below then covers all that was asked about
        ViewState v = currentView();
        bool changed = memcmp(&v, &shown, sizeof(v)) != 0;
        bool recording = v.audio == AUDIO_RECORDING || v.quickRecord; // a frame the microphone hears being drawn
        bool pushed = true;
        if (v.batteryEmpty != shown.batteryEmpty || (v.sleeping && !shown.sleeping)) {
            // The sleep screen, the battery-empty page, or the way back from that
            // page: a full refresh, for a clean picture that may stay for weeks,
            // then the panel's deep sleep where the picture is one that stays
            Serial.printf("[display] %s\n", v.batteryEmpty ? "battery-empty page" : v.sleeping ? "sleep screen" : "back from the battery-empty page");
            render(v);
            pushFull();
            asleepFrameValid = asleepFrame && v.sleeping && !v.batteryEmpty;
            if (asleepFrameValid) memcpy(asleepFrame, canvas->getBuffer(), FRAME_BYTES);
            if (v.sleeping || v.batteryEmpty) EPD_3IN97_Sleep();
            batteryEmptyDrawn = v.batteryEmpty;
            panelAsleep = v.sleeping || v.batteryEmpty;
            shown = v;
            partials = playPartials = 0;
        } else if (v.sleeping && !v.batteryEmpty && !shown.sleepBare && (v.charge != shown.charge || (v.charge == CHARGE_CHARGING && (v.battery != shown.battery || v.chargeMinutes != shown.chargeMinutes)) ||
                    (v.charge == CHARGE_NONE && v.battery >= 0 && shown.battery >= 0 && abs(v.battery - shown.battery) >= SLEEP_BATTERY_STEP))) {
            // The cable went in or out, the battery filled up, its figure moved
            // on while it charges, or it fell behind by a step on battery (a
            // partial refresh then, the cheapest there is). The sleep screen as it was drawn,
            // with only that changed. Off the cable a full refresh, for a
            // clean picture that may stay for weeks; otherwise a partial
            // one, with a full one after every few.
            static int chargePartials = 0;
            ViewState s = shown;
            s.usb = v.usb;
            s.battery = v.battery;
            s.charge = v.charge;
            s.chargeMinutes = v.chargeMinutes;
            Serial.printf("[display] sleep screen: %s, %d%%\n", v.charge == CHARGE_NONE ? "off the cable" : v.charge == CHARGE_FULL ? "fully charged" : v.charge == CHARGE_CHARGING ? "charging" : "on USB power", v.battery);
            render(s);
            bool clean = (v.charge != shown.charge && v.charge == CHARGE_NONE) || !asleepFrameValid || chargePartials >= SLEEP_CHARGE_PARTIALS;
            if (clean) {
                pushFull();
                chargePartials = 0;
            } else {
                uint32_t start = millis();
                EPD_3IN97_Init(); // its hardware reset ends the panel's deep sleep
                EPD_3IN97_Display_Partial_From(asleepFrame, canvas->getBuffer());
                chargePartials++;
                Serial.printf("[display] partial refresh of the sleep screen took %lu ms\n", millis() - start);
            }
            asleepFrameValid = asleepFrame != nullptr;
            if (asleepFrameValid) memcpy(asleepFrame, canvas->getBuffer(), FRAME_BYTES);
            EPD_3IN97_Sleep();
            shown = s;
        } else if (v.sleeping || v.batteryEmpty) {
            pushed = false; // leave the sleeping panel alone
        } else if (shown.sleeping) {
            Serial.println("[display] waking");
            render(v);
            pushWake();
            panelAsleep = false;
            shown = v;
            partials = FULL_REFRESH_EVERY; // the full refresh the panel went without: the idle rule below gives it
            playPartials = 0;
        } else if (recording && (shown.audio == AUDIO_RECORDING || shown.quickRecord)) {
            pushed = false; // keep the panel still while recording; see drawRecordingView
        } else if (v.detectorRecording && shown.detectorRecording && v.overlay == shown.overlay && v.detectorMode == shown.detectorMode &&
                   v.detectorKHz == shown.detectorKHz && v.detectorSlower == shown.detectorSlower) {
            pushed = false; // the same while the ultrasound mode records: only a change made by hand is drawn
        } else if (v.screen == SCREEN_USB_MIC && shown.screen == SCREEN_USB_MIC && v.gainSetting == shown.gainSetting) {
            pushed = false; // the same while the microphone streams; a gain change is worth one refresh
        } else if (changed && !recording && v.screen == SCREEN_READER && v.readerPage != shown.readerPage &&
                   partials >= READER_FULL_REFRESH_EVERY && !readerHeld) { // not while the pages run: the first one after that gets it
            render(v); // text ghosts; a clean every few pages keeps it crisp
            pushClean();
            shown = v;
            partials = playPartials = 0;
        } else if (changed) {
            uint32_t start = millis();
            render(v);
            Serial.printf("[display] render took %lu ms\n", millis() - start);
            // Playback has its own count of partial refreshes. While a moment
            // plays, a full refresh after every PLAYING_FULL_REFRESH_EVERY of
            // them, so never on its first frame; when it ends, one if there
            // were PLAYED_FULL_REFRESH_AFTER or more. And never when the new
            // frame is a recording, which would begin under two seconds of the
            // panel's noise: the idle rule below clears the grey afterwards.
            bool playing = v.audio == AUDIO_PLAYING, wasPlaying = shown.audio == AUDIO_PLAYING;
            if (playing && !wasPlaying) playPartials = 0;
            bool greyed = wasPlaying && playPartials >= (playing ? PLAYING_FULL_REFRESH_EVERY : PLAYED_FULL_REFRESH_AFTER);
            if (greyed && !recording) {
                pushClean();
                partials = playPartials = 0;
            } else {
                pushPartial(v);
                partials = greyed ? max(partials + 1, FULL_REFRESH_EVERY) : partials + 1;
                if (playing) playPartials++;
            }
            if (!playing) playPartials = 0;
            shown = v;
        } else if (partials >= FULL_REFRESH_EVERY && v.audio == AUDIO_IDLE && !v.quickRecord && v.overlay == OVERLAY_NONE &&
                   millis() - lastActivity > FULL_REFRESH_IDLE_MS) {
            pushClean();
            partials = playPartials = 0;
        } else {
            pushed = false;
        }
        fullRefreshDue = partials >= FULL_REFRESH_EVERY;
        chargeAck = chargeAsked; // the sleep screen says what the cable does, as of this look
        if (!pushed) napAck = ask; // looked after the request and found nothing to draw: the chip may doze
        if (screenshotRequested) {
            screenshotRequested = false;
            dumpScreenshot();
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    }
}

void uiStart() {
    {
        Preferences prefs;
        prefs.begin("zvukopis", true);
        showGuide = prefs.getBool("guide", true);
        sleepBare = prefs.getBool("bare", false);
#ifdef GUIDE_ALWAYS // a test build
        showGuide = true;
#endif
        wokenOnce = prefs.getBool("woken", false);
        spectrumScale = min((int)prefs.getUChar("scale", 0), SCALE_COUNT - 1);
        prefs.end();
    }
    if (!canvas) canvas = new GFXcanvas1(EPD_3IN97_WIDTH, EPD_3IN97_HEIGHT); // uiShowBatteryEmpty may have come first
    canvas->setRotation(SCREEN_ROTATION);
    asleepFrame = (uint8_t *)ps_malloc(FRAME_BYTES);
    readerLock = xSemaphoreCreateMutex();
    spectrumInit();
    loopDayMoments = (int *)ps_malloc(MAX_MOMENTS * sizeof(int));
    displayDayMoments = (int *)ps_malloc(MAX_MOMENTS * sizeof(int));
    render(currentView());
    pushFull();
    xTaskCreatePinnedToCore(displayTask, "display", 8192, NULL, 1, &displayTaskHandle, 1);
}

// --- Input ---

static const char *eventName(ButtonEvent event) {
    switch (event) {
    case BTN_UP: return "up";
    case BTN_DOWN: return "down";
    case BTN_UP_RELEASE: return "up released";
    case BTN_DOWN_RELEASE: return "down released";
    case BTN_CLICK: return "click";
    case BTN_LONG_CLICK: return "long click";
    case BTN_POWER: return "power";
    case BTN_MENU: return "menu";
    case BTN_MENU_RELEASE: return "menu released";
    }
    return "?";
}

static void openOverlay(Overlay which, int choice) {
    overlay = which;
    overlayChoice = choice;
    overlaySince = millis();
}

static void showScreen(Screen which, int row) {
    screen = which;
    selected = which == SCREEN_LIST ? 0 : row; // the main screen always opens on New recording, ready to record
}

static void openCalendar() {
    const DayIndex &index = daysWithMoments(loopDays);
    if (index.count > 0 && findDay(index, calendarDay) < 0) calendarDay = index.days[index.count - 1].key; // newest
    showScreen(SCREEN_CALENDAR, index.count > 0 ? 0 : ROW_BACK);
}

// Play or stop the moment at list position `index`
static void togglePlay(int index) {
    if (audioState() == AUDIO_PLAYING && audioPlayingIndex() == index) audioStopPlayback();
    else audioPlay(index);
}

// Another frequency scale for the analysis: kept for next time, and the
// picture on the screen is worked out again for it
static void setSpectrumScale(int scale) {
    if (scale < 0 || scale >= SCALE_COUNT || scale == spectrumScale) return;
    spectrumScale = scale;
    requestAnalysis(); // first, so that the picture for the old scale is not drawn once more while the flash is written
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putUChar("scale", scale);
    prefs.end();
}

static void openMenu(int index) {
    Moment moment;
    if (!momentGet(index, moment)) return;
    if (audioState() == AUDIO_PLAYING) audioStopPlayback();
    menuMoment = moment.number;
    openOverlay(OVERLAY_MENU, tagShown(moment.tag) ? moment.tag - 1 : 0);
}

static void handleOverlay(ButtonEvent event) {
    int choices = overlay == OVERLAY_MENU ? menuItems() : overlay == OVERLAY_GAIN ? GAIN_CHOICE_COUNT : overlay == OVERLAY_VIEW ? VIEW_CHOICE_COUNT
                : overlay == OVERLAY_VARISPEED ? VARISPEED_ITEMS : overlay == OVERLAY_TILT ? (int)TILT_ROWS : 2;
    switch (event) {
    case BTN_UP:
        overlayChoice = (overlayChoice + choices - 1) % choices;
        overlaySince = millis();
        break;
    case BTN_DOWN:
        overlayChoice = (overlayChoice + 1) % choices;
        overlaySince = millis();
        break;
    case BTN_CLICK: {
        int index = momentIndexByNumber(menuMoment);
        if (overlay == OVERLAY_MENU) {
            if (overlayChoice == menuAnalysis()) {
                spectrumFrom = (Screen)(int)screen;
                spectrumFromSelected = selected;
                spectrumMoment = menuMoment;
                spectrumView = VIEW_SPECTROGRAM;
                requestAnalysis();
                overlay = OVERLAY_NONE;
                showScreen(SCREEN_SPECTRUM, 0);
            } else if (overlayChoice < menuAnalysis()) {
                Moment moment;
                int tag = 1 + overlayChoice;
                if (momentGet(index, moment)) audioSetTag(index, moment.tag == tag ? TAG_NONE : tag);
                overlay = OVERLAY_NONE;
            } else if (overlayChoice == menuNormalize()) {
                if (index >= 0 && !audioNormalizeWaiting(menuMoment)) audioNormalize(index);
                overlay = OVERLAY_NONE;
            } else if (overlayChoice == menuDelete()) {
                openOverlay(OVERLAY_CONFIRM_DELETE, 0);
            } else {
                overlay = OVERLAY_NONE;
            }
        } else if (overlay == OVERLAY_CONFIRM_DELETE) {
            if (overlayChoice == 1 && index >= 0) audioDelete(index);
            overlay = OVERLAY_NONE;
        } else if (overlay == OVERLAY_CONFIRM_FORMAT) {
            if (overlayChoice == 1) audioFormatCard();
            overlay = OVERLAY_NONE;
        } else if (overlay == OVERLAY_CONFIRM_RESET) {
            overlay = OVERLAY_NONE;
            if (overlayChoice == 1) {
                // The whole settings store (every namespace), then a fresh start;
                // the card isn't touched
                Serial.println("[settings] reset: erasing the settings store and restarting");
                Serial.flush();
                nvs_flash_erase();
                esp_restart();
            }
        } else if (overlay == OVERLAY_GAIN) {
            if (gainOfUltrasound) audioSetDetectorGain(GAIN_CHOICES[overlayChoice]);
            else audioSetMicGain(GAIN_CHOICES[overlayChoice]);
            overlay = OVERLAY_NONE;
        } else if (overlay == OVERLAY_VARISPEED) {
            // Sets one of the two and stays open for the other
            if (overlayChoice < VARISPEED_MAX_CHOICE_COUNT) audioSetVarispeed(VARISPEED_MAX_CHOICES[overlayChoice], -1, -1);
            else if (overlayChoice < VARISPEED_HOLD_FIRST) audioSetVarispeed(-1, overlayChoice - VARISPEED_MAX_CHOICE_COUNT, -1);
            else audioSetVarispeed(-1, -1, overlayChoice - VARISPEED_HOLD_FIRST);
            overlaySince = millis();
        } else if (overlay == OVERLAY_TILT) {
            TiltSettings tilt = audioTiltSettings();
            tiltRowNext(tilt, overlayChoice);
            audioSetTiltSettings(tilt);
            overlaySince = millis();
        } else if (overlay == OVERLAY_VIEW) {
            overlay = OVERLAY_NONE;
            if (overlayChoice == VIEW_BACK) {
                if (audioState() == AUDIO_PLAYING) audioStopPlayback();
                showScreen(spectrumFrom, spectrumFromSelected);
            } else if (overlayChoice >= VIEW_SCALE_FIRST) {
                setSpectrumScale(overlayChoice - VIEW_SCALE_FIRST);
            } else {
                spectrumView = overlayChoice;
            }
        } else if (overlay == OVERLAY_CONFIRM_UNSCHEDULE) {
            Schedule s;
            for (int i = 0; overlayChoice == 1 && scheduleGet(i, s); i++) {
                if (s.start == unscheduleStart) {
                    scheduleRemove(i);
                    break;
                }
            }
            overlay = OVERLAY_NONE;
        }
        break;
    }
    case BTN_LONG_CLICK:
    case BTN_MENU:
        overlay = OVERLAY_NONE; // same as the Cancel row
        break;
    default:
        break;
    }
}

// The schedule screen opens on its first row, the one that adds a recording,
// as the main list opens on New recording
static void openSchedule(Screen from) {
    scheduleFrom = from;
    showScreen(SCREEN_SCHEDULE, 0);
}

static void openSettings() {
    menuFrom = (Screen)(int)screen;
    menuFromSelected = selected;
    // A card put in since the start is found only when it is asked for, and
    // this is where one comes to format it or to open it over USB
    audioRecheckCard();
    settingsAdvanced = false;
    showScreen(SCREEN_SETTINGS, 0);
}

static void closeSettings() {
    // A schedule screen that Settings was opened from had been opened from the
    // main list. Scheduled recordings in Settings has since made its Back
    // lead to Settings: put that right, or the two would lead to each other.
    if (menuFrom == SCREEN_SCHEDULE) scheduleFrom = SCREEN_LIST;
    settingsAdvanced = false;
    showScreen(menuFrom, menuFromSelected);
}

// From a header button, or from the first row, to the next button that is
// shown: -1 goes up and to the left, +1 back down to the first row
static int headerButtonNext(int from, int direction) {
    for (int row = from + direction; row < 0 && row >= ROW_DETECTOR; row += direction) {
        if (row == ROW_CALENDAR ? momentCount() > 0 : row == ROW_LIBRARY ? libraryCount() > 0 : audioDetectorAvailable()) return row;
    }
    return direction > 0 ? 0 : from;
}

static void handleList(ButtonEvent event) {
    bool scheduled = scheduleCount() > 0;
    int first = firstMomentRow(scheduled);
    switch (event) {
    case BTN_UP:
        // Up from the top row reaches the header buttons that are shown
        if (selected > 0) selected = selected - 1;
        else selected = headerButtonNext(selected, -1);
        break;
    case BTN_DOWN:
        if (selected < 0) selected = headerButtonNext(selected, 1);
        else if (selected < first + momentCount() - 1) selected = selected + 1;
        break;
    case BTN_CLICK:
        // While a moment plays the footer says "Press in: stop", and up and
        // down are its speed: the selection can sit on another row (the list
        // was shown again, or grew), and the press still means stop
        if (audioState() == AUDIO_PLAYING) audioStopPlayback();
        else if (selected == ROW_LIBRARY) showScreen(SCREEN_LIBRARY, libraryCount() > 0 ? 0 : ROW_BACK);
        else if (selected == ROW_CALENDAR) openCalendar();
        else if (selected == ROW_DETECTOR) showScreen(SCREEN_DETECTOR, 0); // uiTick starts the sound
        else if (selected == 0) audioStartRecording();
        else if (selected < first) openSchedule(SCREEN_LIST);
        else togglePlay(selected - first);
        break;
    case BTN_LONG_CLICK:
        if (selected >= first) openMenu(selected - first);
        break;
    default:
        break;
    }
}

static void handleDay(ButtonEvent event) {
    int n = momentsOnDay(calendarDay, loopDayMoments, MAX_MOMENTS);
    switch (event) {
    case BTN_UP:
        if (selected > ROW_BACK) selected = selected - 1;
        break;
    case BTN_DOWN:
        if (selected < n - 1) selected = selected + 1;
        break;
    case BTN_CLICK:
        if (audioState() == AUDIO_PLAYING) audioStopPlayback(); // as in the main list
        else if (selected == ROW_BACK) showScreen(SCREEN_CALENDAR, 0);
        else if (selected < n) togglePlay(loopDayMoments[selected]);
        break;
    case BTN_LONG_CLICK:
        if (selected >= 0 && selected < n) openMenu(loopDayMoments[selected]);
        break;
    default:
        break;
    }
}

// The first day of the month after the one `key` is in
static int nextMonthStart(int key) {
    int year = key / 10000, month = key / 100 % 100;
    if (++month > 12) {
        month = 1;
        year++;
    }
    return year * 10000 + month * 100 + 1;
}

// Up and down move between the days with moments; past the last one they go
// on month by month up to the current month, so a month without moments yet
// (this one, usually) can be looked at too
static void handleCalendar(ButtonEvent event) {
    const DayIndex &index = daysWithMoments(loopDays);
    int d = findDay(index, calendarDay);
    int today = clockValid() ? dayKey(time(nullptr)) : 0;
    switch (event) {
    case BTN_UP: { // earlier day
        if (selected == ROW_BACK) break;
        int before = -1;
        for (int i = 0; i < index.count && index.days[i].key < calendarDay; i++) before = i;
        if (before >= 0) calendarDay = index.days[before].key;
        else selected = ROW_BACK;
        break;
    }
    case BTN_DOWN: { // later day, or the next month
        if (selected == ROW_BACK) {
            if (index.count > 0) selected = 0;
            break;
        }
        int after = -1;
        for (int i = index.count - 1; i >= 0 && index.days[i].key > calendarDay; i--) after = i;
        if (after >= 0) calendarDay = index.days[after].key;
        else if (today && calendarDay / 100 < today / 100) calendarDay = nextMonthStart(calendarDay);
        break;
    }
    case BTN_CLICK:
        if (selected == ROW_BACK) showScreen(SCREEN_LIST, ROW_CALENDAR);
        else if (d >= 0) showScreen(SCREEN_DAY, 0);
        break;
    case BTN_LONG_CLICK:
        showScreen(SCREEN_LIST, ROW_CALENDAR);
        break;
    default:
        break;
    }
}

// Opens the editor on the schedule's entry `index`, or on a new one (-1)
static void openScheduleEdit(int index) {
    Schedule s;
    tm local;
    if (index >= 0 && scheduleGet(index, s)) {
        time_t start = (time_t)s.start;
        localtime_r(&start, &local);
        editOriginal = s.start;
        editOriginalSeconds = s.seconds;
        editOriginalRepeat = s.repeat;
        editOriginalEvery = s.everyMinutes;
        editSeconds = s.seconds;
        editRepeat = scheduleAtIntervals(s) ? REPEAT_INTERVAL : s.repeat;
        editMerge = s.repeat == REPEAT_TIMELAPSE;
        // What is left of recordings at intervals: saved unchanged, they end when they were set to
        editEvery = scheduleAtIntervals(s) ? s.everyMinutes : 15;
        editSpan = scheduleAtIntervals(s) ? s.left * s.everyMinutes : 1440;
    } else {
        // A new one: the next five-minute mark and five minutes more, so the
        // time lies ahead and there is a moment to save it in; today, or
        // tomorrow when that is past midnight
        time_t now = time(nullptr);
        localtime_r(&now, &local);
        local.tm_min = (local.tm_min + (local.tm_sec > 0) + 4) / 5 * 5 + 5;
        local.tm_sec = 0;
        local.tm_isdst = -1;
        mktime(&local); // carries the minutes over into the hour and the day
        editOriginal = 0;
        editSeconds = 60;
        editRepeat = REPEAT_ONCE;
        editEvery = 15;
        editSpan = 1440;
        editMerge = false;
    }
    editDay = (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
    editTime = local.tm_hour * 60 + local.tm_min;
    editPart = PART_NONE;
    editFromRow = selected;
    showScreen(SCREEN_SCHEDULE_EDIT, EDIT_DAY);
}

// Leaves the editor without saving: back to the schedule, on the row it was
// opened from
static void closeScheduleEdit() {
    editPart = PART_NONE;
    showScreen(SCREEN_SCHEDULE, editFromRow);
}

// Save: the entry goes into the schedule, in place of the one that was being
// changed, and the schedule shows again with it selected. Nothing happens
// while the Save row says why it can't be saved.
static void saveScheduleEdit() {
    Schedule fresh = {}, old, s;
    if (!clockValid() || editCheck(editDay, editTime, editRepeat, editEvery, editSpan, editSeconds, time(nullptr), fresh.start) != EDIT_OK) return;
    fresh.seconds = editSeconds;
    fresh.repeat = editRepeat == REPEAT_INTERVAL && editMerge ? REPEAT_TIMELAPSE : editRepeat;
    if (editRepeat == REPEAT_INTERVAL) {
        fresh.everyMinutes = editEvery;
        fresh.left = editTimes(editEvery, editSpan);
    }
    // The old one goes first, since a full schedule has no room for both; it
    // comes back should the new one be refused after all
    int index = editOriginalIndex();
    bool replacing = index >= 0 && scheduleGet(index, old);
    if (replacing) scheduleRemove(index);
    if (!scheduleAdd(fresh)) {
        if (replacing) scheduleAdd(old);
        return;
    }
    int row = 0;
    for (int i = 0; scheduleGet(i, s); i++) {
        if (s.start == fresh.start && s.seconds == fresh.seconds && s.repeat == fresh.repeat) {
            row = 1 + i;
            break;
        }
    }
    editPart = PART_NONE;
    showScreen(SCREEN_SCHEDULE, row);
}

// One step of the value being adjusted; up is later, or longer. Held, the key
// makes the value run (uiTick), and the minutes then go from one multiple of
// five to the next. The hours and the minutes wrap round, each by itself; the
// day and the length stop at their ends. False when nothing changed.
static bool editStep(int direction, bool running) {
    switch (editPart) {
    case PART_HOURS:
        editTime = (editTime + direction * 60 + 24 * 60) % (24 * 60);
        return true;
    case PART_MINUTES: {
        int minute = editTime % 60;
        if (!running) minute += direction;
        else if (direction > 0) minute = minute / 5 * 5 + 5;
        else minute = (minute + 4) / 5 * 5 - 5;
        editTime = editTime / 60 * 60 + (minute + 60) % 60;
        return true;
    }
    case PART_VALUE:
        if (selected == EDIT_DAY) {
            // From today to a year ahead. A day from outside that (yesterday's,
            // once midnight has passed; a far one set on the web interface)
            // comes inside with its first step.
            int today = dayKey(time(nullptr)), last = min(dayAfter(today, EDIT_DAYS_AHEAD), EDIT_LAST_DAY);
            int day = dayAfter(editDay, direction);
            day = constrain(day, today, last);
            if (day == editDay) return false;
            editDay = day;
            return true;
        }
        if (selected == EDIT_LENGTH) {
            // The lengths the web interface offers, up to what one file can
            // hold. Not up to the room there is now: the recording is for
            // later, when the card may be back in or emptied, and one that
            // finds less room records what fits.
            int longest = (int)MAX_RECORDING_SECONDS, seconds = editSeconds;
            for (int i = 0; i < EDIT_LENGTH_COUNT; i++) {
                int choice = EDIT_LENGTHS[direction > 0 ? i : EDIT_LENGTH_COUNT - 1 - i];
                if (direction > 0 ? choice > seconds && choice <= longest : choice < seconds) {
                    editSeconds = choice;
                    return true;
                }
            }
            return false;
        }
        if (editRowAt(selected, editRepeat) == EDIT_FOR) {
            // The spans in the list, stopping at its ends; one from outside
            // it (what is left of a series under way) comes inside with a step
            int span = editSpan;
            for (int i = 0; i < EDIT_SPAN_COUNT; i++) {
                int choice = EDIT_SPANS[direction > 0 ? i : EDIT_SPAN_COUNT - 1 - i];
                if (direction > 0 ? choice > span : choice < span) {
                    editSpan = choice;
                    return true;
                }
            }
            return false;
        }
        if (editRowAt(selected, editRepeat) == EDIT_MERGE) {
            editMerge = !editMerge;
            return true;
        }
        { // Repeat: once, every day, or one of the intervals; round and round
            int at = 0;
            for (int i = 0; i < EDIT_REPEAT_COUNT; i++) {
                if (EDIT_REPEATS[i].repeat == editRepeat && (editRepeat != REPEAT_INTERVAL || EDIT_REPEATS[i].every >= editEvery)) {
                    at = i;
                    break;
                }
            }
            at = (at + direction + EDIT_REPEAT_COUNT) % EDIT_REPEAT_COUNT;
            editRepeat = EDIT_REPEATS[at].repeat;
            if (editRepeat == REPEAT_INTERVAL) editEvery = EDIT_REPEATS[at].every;
        }
        return true;
    default:
        return false;
    }
}

static void handleScheduleEdit(ButtonEvent event) {
    if (editPart != PART_NONE) { // a value is being adjusted
        switch (event) {
        case BTN_UP:
        case BTN_DOWN: {
            int direction = event == BTN_UP ? 1 : -1;
            // With a way to go and the key held, the value runs from here
            // (two choices do not: they would only flicker)
            if (editStep(direction, false) && selected != EDIT_REPEAT && editRowAt(selected, editRepeat) != EDIT_MERGE) {
                editHeld = direction;
                editHeldSince = millis();
                editRanAt = editHeldSince + EDIT_RUN_AFTER_MS - EDIT_RUN_EVERY_MS;
            }
            break;
        }
        case BTN_CLICK:
            editPart = editPart == PART_HOURS ? PART_MINUTES : PART_NONE;
            break;
        case BTN_LONG_CLICK:
            editPart = PART_NONE;
            break;
        default:
            break;
        }
        return;
    }
    switch (event) {
    case BTN_UP: // wraps, as in Settings: Save is one press from Back
        selected = selected > ROW_BACK ? selected - 1 : editRowCount(editRepeat) - 1;
        break;
    case BTN_DOWN:
        selected = selected < editRowCount(editRepeat) - 1 ? selected + 1 : ROW_BACK;
        break;
    case BTN_CLICK:
        if (selected == ROW_BACK) closeScheduleEdit();
        else if (editRowAt(selected, editRepeat) == EDIT_SAVE) saveScheduleEdit();
        else editPart = selected == EDIT_TIME ? PART_HOURS : PART_VALUE;
        break;
    case BTN_LONG_CLICK:
        // Not on Save: a firm press there counts as a hold, and going back
        // would throw away what was set, on a screen that then looks saved
        if (editRowAt(selected, editRepeat) != EDIT_SAVE) closeScheduleEdit();
        break;
    default:
        break;
    }
}

// Rows: the one that adds a recording, then the entries
static void handleSchedule(ButtonEvent event) {
    Schedule s;
    switch (event) {
    case BTN_UP:
        if (selected > ROW_BACK) selected = selected - 1;
        break;
    case BTN_DOWN:
        if (selected < scheduleCount()) selected = selected + 1;
        break;
    case BTN_CLICK:
        // Setting a recording up needs the clock, and a new one needs room;
        // the first row says so when either is missing
        if (selected == ROW_BACK) showScreen(scheduleFrom, scheduleFrom == SCREEN_SETTINGS ? settingsPlace(SET_SCHEDULE) : ROW_NEXT_SCHEDULED);
        else if (clockValid() && selected > 0) openScheduleEdit(selected - 1);
        else if (clockValid() && scheduleCount() < MAX_SCHEDULES) openScheduleEdit(-1);
        break;
    case BTN_LONG_CLICK:
        if (selected > 0 && scheduleGet(selected - 1, s)) {
            unscheduleStart = s.start;
            openOverlay(OVERLAY_CONFIRM_UNSCHEDULE, 0);
        } else {
            showScreen(scheduleFrom, scheduleFrom == SCREEN_SETTINGS ? settingsPlace(SET_SCHEDULE) : ROW_NEXT_SCHEDULED);
        }
        break;
    default:
        break;
    }
}

static void openReader(int index) {
    Document doc;
    if (!libraryGet(index, doc) || !readerOpen(index)) return;
    readerDocument = doc;
    readerPage = constrain(libraryLastPage(doc.fileName), 0, (int)pageTotal - 1);
    showScreen(SCREEN_READER, 0);
}

static void handleLibrary(ButtonEvent event) {
    switch (event) {
    case BTN_UP:
        if (selected > ROW_BACK) selected = selected - 1;
        break;
    case BTN_DOWN:
        if (selected < libraryCount() - 1) selected = selected + 1;
        break;
    case BTN_CLICK:
        if (selected == ROW_BACK) showScreen(SCREEN_LIST, 0);
        else openReader(selected);
        break;
    case BTN_LONG_CLICK:
        showScreen(SCREEN_LIST, 0);
        break;
    default:
        break;
    }
}

// Up or down held in a document: after half a second the pages run, five a
// second, and after three more seconds twelve. The panel shows as many of them
// as it can, about two a second, each with its page number.
static uint32_t readerHeldSince = 0, readerRanAt = 0;
static const uint32_t READER_RUN_AFTER_MS = 500, READER_RUN_EVERY_MS = 200;
static const uint32_t READER_RUN_FAST_AFTER_MS = 3500, READER_RUN_FAST_EVERY_MS = 80;
static const uint32_t READER_RUN_MAX_MS = 60000; // a release that never came must not turn pages for ever

// The page is remembered when the run is over, not at every page of it
static void readerRunEnd() {
    if (!readerHeld) return;
    readerHeld = 0;
    if (screen == SCREEN_READER) librarySetLastPage(readerDocument.fileName, readerPage);
}

static void readerTick() {
    if (!readerHeld) return;
    uint32_t now = millis(), held = now - readerHeldSince;
    AudioState audio = audioState();
    if (screen != SCREEN_READER || sleeping || overlay != OVERLAY_NONE || audio == AUDIO_RECORDING || held > READER_RUN_MAX_MS) {
        readerRunEnd();
        return;
    }
    if (held < READER_RUN_AFTER_MS || now - readerRanAt < (held < READER_RUN_FAST_AFTER_MS ? READER_RUN_EVERY_MS : READER_RUN_FAST_EVERY_MS)) return;
    int page = readerPage + readerHeld;
    if (page < 0 || (uint32_t)page >= pageTotal) return; // at its end: it waits there for the release
    readerRanAt = now;
    readerPage = page;
    lastActivity = now;
}

static void handleReader(ButtonEvent event) {
    int page = readerPage;
    switch (event) {
    case BTN_UP:
    case BTN_DOWN:
        readerHeld = event == BTN_UP ? -1 : 1;
        readerHeldSince = readerRanAt = millis();
        page = constrain(page + readerHeld, 0, (int)pageTotal - 1);
        break;
    case BTN_CLICK:
        if ((uint32_t)page + 1 < pageTotal) page++;
        break;
    case BTN_LONG_CLICK:
        librarySetLastPage(readerDocument.fileName, readerPage);
        showScreen(SCREEN_LIBRARY, max(0, libraryFind(readerDocument.fileName)));
        readerClose(); // opening it again lays it out again, in well under a second
        return;
    default:
        return;
    }
    if (page != readerPage) {
        readerPage = page;
        librarySetLastPage(readerDocument.fileName, page);
    }
}

// Back: from the advanced rows to the row that led to them, from the main rows out of Settings
static void leaveSettingsList() {
    if (settingsAdvanced) {
        settingsAdvanced = false;
        showScreen(SCREEN_SETTINGS, settingsPlace(SET_ADVANCED));
    } else {
        closeSettings();
    }
}

static void handleSettings(ButtonEvent event) {
    switch (event) {
    case BTN_UP: // wraps, like the menus: the last row is one press from Back
        selected = selected > ROW_BACK ? selected - 1 : settingsCount(settingsAdvanced) - 1;
        break;
    case BTN_DOWN:
        selected = selected < settingsCount(settingsAdvanced) - 1 ? selected + 1 : ROW_BACK;
        break;
    case BTN_LONG_CLICK:
        leaveSettingsList();
        break;
    case BTN_CLICK:
        if (selected == ROW_BACK) {
            leaveSettingsList();
            break;
        }
        switch (settingsRowAt(settingsAdvanced, selected)) {
        case SET_ADVANCED:
            settingsAdvanced = true;
            showScreen(SCREEN_SETTINGS, 0);
            break;
        case SET_SYNC:
            clockSyncNow();
            break;
        case SET_GUIDE: {
            showGuide = !showGuide;
            Preferences prefs;
            prefs.begin("zvukopis", false);
            prefs.putBool("guide", showGuide);
            prefs.end();
            // The screen under Settings may hold a layout made for the height
            // there was: the analysis its plot, an open document its pages
            if (menuFrom == SCREEN_SPECTRUM) requestAnalysis();
            if (readerRepaginate()) librarySetLastPage(readerDocument.fileName, readerPage);
            break;
        }
        case SET_SCHEDULE:
            openSchedule(SCREEN_SETTINGS);
            break;
        case SET_NORMALIZE:
            audioSetAutoNormalize(!audioAutoNormalize());
            break;
        case SET_ANONYMOUS:
            storageSetAnonymous(!storageAnonymous());
            break;
        case SET_SPEAKER:
            audioSetSpeakerMode((audioSpeakerMode() + 1) % SPEAKER_MODE_COUNT);
            break;
        case SET_SWEEP:
            audioSpeakerSweep();
            break;
        case SET_EQTEST:
            audioEqTest(true);
            break;
        case SET_SLEEP_SCREEN: {
            sleepBare = !sleepBare;
            Preferences prefs;
            prefs.begin("zvukopis", false);
            prefs.putBool("bare", sleepBare);
            prefs.end();
            break;
        }
        case SET_TILT:
            if (motionAvailable()) openOverlay(OVERLAY_TILT, 0);
            break;
        case SET_VARISPEED: {
            int current = 0;
            for (int i = 0; i < VARISPEED_MAX_CHOICE_COUNT; i++) {
                if (VARISPEED_MAX_CHOICES[i] == audioVarispeedMax()) current = i;
            }
            openOverlay(OVERLAY_VARISPEED, current);
            break;
        }
        case SET_GAIN:
        case SET_ULTRASOUND: {
            gainOfUltrasound = settingsRowAt(settingsAdvanced, selected) == SET_ULTRASOUND;
            int now = gainOfUltrasound ? audioDetectorGain() : audioMicGainSetting(), current = 0;
            for (int i = 0; i < GAIN_CHOICE_COUNT; i++) {
                if (GAIN_CHOICES[i] == now) current = i;
            }
            openOverlay(OVERLAY_GAIN, current);
            break;
        }
        case SET_WEB:
        case SET_HOTSPOT:
            transferRow = settingsRowAt(settingsAdvanced, selected);
            // A clock sync has Wi-Fi for now (one starts by itself after the
            // battery was out): the screen says Connecting, and uiTick starts
            // the web interface when the sync has ended
            if (clockSyncing()) transferWaiting = true;
            else transferStart(transferRow == SET_HOTSPOT);
            showScreen(SCREEN_TRANSFER, 0);
            break;
        case SET_CARD_READER:
            if (storageCardState() == SD_ABSENT || !usbPowered()) break;
            audioSuspend(); // the audio task lets go of the card
            if (cardReaderStart()) showScreen(SCREEN_CARD_READER, 0);
            break;
        case SET_USB_MIC:
            if (!usbPowered()) break;
            audioStartUsbMic();
            if (usbMicStart()) showScreen(SCREEN_USB_MIC, 0);
            break;
        case SET_FORMAT:
            if (storageCardState() != SD_ABSENT && audioState() != AUDIO_FORMATTING) openOverlay(OVERLAY_CONFIRM_FORMAT, 0);
            break;
        case SET_UPDATE:
            showScreen(SCREEN_UPDATE, 0);
            break;
        case SET_RESET:
            openOverlay(OVERLAY_CONFIRM_RESET, 0);
            break;
        }
        break;
    default:
        break;
    }
}

static void handleEvent(ButtonEvent event);

void uiHandleEvent(ButtonEvent event) {
    if (audioEqTestActive()) { // -DSPEAKER_EQ_TEST: up and down choose the correction, anything else stops the music
        if (event == BTN_UP) audioEqTestChoose(-1);
        else if (event == BTN_DOWN) audioEqTestChoose(1);
        else if (event != BTN_UP_RELEASE && event != BTN_DOWN_RELEASE) audioEqTest(false);
        if (displayTaskHandle) xTaskNotifyGive(displayTaskHandle);
        return;
    }
    handleEvent(event);
    if (displayTaskHandle) xTaskNotifyGive(displayTaskHandle);
}

// Up or down held while a moment plays: when it was a tap, the speed comes back
static uint32_t speedHeldSince = 0;
static const uint32_t SPEED_TAP_MS = 250;
// The Settings button held while a moment plays: the tilt sets the speed.
// Let go soon and without a tilt, it was a click after all, and opens Settings.
static uint32_t tiltHeldSince = 0;
static const uint32_t TILT_CLICK_MS = 400;

// Stops the web interface, or the wait for it, and goes back to its row in Settings
static void leaveTransfer() {
    transferWaiting = false;
    transferStop();
    showScreen(SCREEN_SETTINGS, settingsPlace((SettingsRow)transferRow));
}

// Up or down held on the ultrasound screen: the tuning runs on
static int detectorHeld = 0; // direction, 0 when none is held
static uint32_t detectorHeldSince = 0, detectorRanAt = 0;
static const uint32_t DETECTOR_RUN_AFTER_MS = 400, DETECTOR_RUN_EVERY_MS = 100, DETECTOR_RUN_MAX_MS = 6000;

static void handleDetector(ButtonEvent event) {
    switch (event) {
    case BTN_UP:
    case BTN_DOWN:
        detectorHeld = event == BTN_UP ? 1 : -1;
        detectorHeldSince = detectorRanAt = millis();
        audioDetectorStep(detectorHeld);
        break;
    case BTN_CLICK:
        audioDetectorRecord(!audioDetectorRecording());
        break;
    case BTN_MENU: // not Settings, here
        audioDetectorSetMode(audioDetectorMode() == DETECT_HETERODYNE ? DETECT_STRETCH : DETECT_HETERODYNE);
        break;
    case BTN_LONG_CLICK:
        showScreen(SCREEN_LIST, 0); // uiTick stops the sound, and with it a recording, which is kept
        break;
    default:
        break;
    }
}

// The sound goes with the screen. It starts when the screen is shown, and
// again after anything that took its place (a scheduled recording, Settings),
// and stops when the screen is left.
static void detectorTick() {
    static uint32_t askedAt = 0;
    static bool wasOpen = false;
    bool open = screen == SCREEN_DETECTOR && !sleeping;
    AudioState audio = audioState();
    if (open && !wasOpen) askedAt = 0;
    if (!open && wasOpen) audioDetectorSave();
    wasOpen = open;
    if (open ? audio == AUDIO_IDLE : audio == AUDIO_DETECTOR) {
        // Carried out within some tens of ms; asked again only when it was not
        if (!askedAt || millis() - askedAt > 2000) {
            askedAt = millis() | 1;
            if (open) audioDetectorStart();
            else audioDetectorStop();
        }
    } else {
        askedAt = 0;
    }
    uint32_t now = millis();
    if (!open || now - detectorHeldSince > DETECTOR_RUN_MAX_MS) detectorHeld = 0;
    if (detectorHeld && audioDetectorMode() == DETECT_HETERODYNE && now - detectorHeldSince >= DETECTOR_RUN_AFTER_MS &&
        now - detectorRanAt >= DETECTOR_RUN_EVERY_MS) {
        detectorRanAt = now;
        audioDetectorStep(detectorHeld);
    }
}

static void handleEvent(ButtonEvent event) {
    AudioState audio = audioState();
    Serial.printf("[ui] %lu ms: %s (screen %d, selected %d, audio %d, overlay %d)\n",
                  millis(), eventName(event), (int)screen, (int)selected, (int)audio, (int)overlay);
    lastActivity = millis();
    if (event == BTN_MENU_RELEASE) {
        // Means something only after a press that went to the tilt
        if (!tiltHeldSince) return;
        bool click = millis() - tiltHeldSince < TILT_CLICK_MS && !audioTiltUsed();
        tiltHeldSince = 0;
        audioSpeedTilt(false);
        if (!click) return;
        event = BTN_MENU;
    } else if (event == BTN_MENU && audio == AUDIO_PLAYING && overlay == OVERLAY_NONE && audioTiltEnabled() &&
               (screen == SCREEN_LIST || screen == SCREEN_DAY || screen == SCREEN_SPECTRUM)) {
        audioSpeedTilt(true);
        tiltHeldSince = millis();
        return;
    }
    detectorHeld = 0;
    readerRunEnd();
    editHeld = 0; // any key ends a value's run in the schedule editor, its own release among them
    if (batteryEmptyPage) {
        // A key after that page: the board stayed on after all (USB came just
        // then). The key only brings the screen back, since nobody could see
        // what else it would have done.
        batteryEmptyPage = false;
        return;
    }

    if (screen == SCREEN_CARD_READER) {
        if (event == BTN_CLICK) cardReaderLeave(); // restarts
        return; // and no sleep: light sleep would drop the USB drive
    }
    if (screen == SCREEN_USB_MIC) {
        if (event == BTN_CLICK) usbMicLeave(); // restarts
        if (event == BTN_UP || event == BTN_DOWN) { // through the gain picker's choices, Auto at the bottom
            int current = 0;
            for (int i = 0; i < GAIN_CHOICE_COUNT; i++) {
                if (GAIN_CHOICES[i] == audioMicGainSetting()) current = i;
            }
            int next = constrain(current + (event == BTN_UP ? 1 : -1), 0, GAIN_CHOICE_COUNT - 1);
            if (next != current) audioSetMicGain(GAIN_CHOICES[next]);
        }
        return; // and no sleep: light sleep would drop the microphone
    }
    if (event == BTN_POWER) {
        if (screen == SCREEN_TRANSFER) leaveTransfer();
        if (screen == SCREEN_DETECTOR) showScreen(SCREEN_LIST, 0); // it doesn't go on by itself after waking
        overlay = OVERLAY_NONE;
        sleepRequested = true;
        return;
    }
    if (event == BTN_UP_RELEASE || event == BTN_DOWN_RELEASE) {
        audioSpeedHold(0);
        if (speedHeldSince && millis() - speedHeldSince < SPEED_TAP_MS) audioSpeedTap(); // a tap: back to normal
        speedHeldSince = 0;
        return;
    }
    // A recording that started by itself (a scheduled one) shows its screen
    // in place of a dialog that was open. The first key after that only
    // closes the dialog: it does not go to a dialog nobody can see any more,
    // nor, if the panel still showed the dialog when it was pressed, to the
    // recording. The next one is the recording's.
    if ((audio == AUDIO_RECORDING || audio == AUDIO_SAVING) && overlay != OVERLAY_NONE) {
        overlay = OVERLAY_NONE;
        return;
    }
    if (overlay != OVERLAY_NONE) {
        handleOverlay(event);
        return;
    }
    if (audio == AUDIO_RECORDING || audio == AUDIO_SAVING) {
        // Not while a full refresh keeps the recording screen from showing:
        // a second press then is somebody who thinks the first did nothing
        if (event == BTN_CLICK && !fullRefreshRunning) audioStopRecording();
        return;
    }
    if (audio == AUDIO_FORMATTING) return;
    if (event == BTN_MENU && screen == SCREEN_DETECTOR) {
        handleDetector(event);
        return;
    }
    // The Settings button (BOOT on the board) opens the menu from almost anywhere, and
    // closes it again, also from the screens that belong to it
    if (event == BTN_MENU) {
        // The schedule editor is left first, as by its Back button, on both
        // ways to it: Settings then closes from the schedule it belongs to, or
        // opens over the schedule and comes back to that, never to an editor
        // whose entry may have changed meanwhile
        if (screen == SCREEN_SCHEDULE_EDIT) closeScheduleEdit();
        if (partOfSettings(screen)) closeSettings();
        else if (screen != SCREEN_TRANSFER) openSettings();
        return;
    }
    // Up and down are the tape transport while a moment plays
    if (audio == AUDIO_PLAYING && (event == BTN_UP || event == BTN_DOWN) &&
        (screen == SCREEN_LIST || screen == SCREEN_DAY || screen == SCREEN_SPECTRUM)) {
        audioSpeedHold(event == BTN_UP ? 1 : -1);
        speedHeldSince = millis();
        return;
    }

    switch (screen) {
    case SCREEN_LIST: handleList(event); break;
    case SCREEN_DAY: handleDay(event); break;
    case SCREEN_CALENDAR: handleCalendar(event); break;
    case SCREEN_SETTINGS: handleSettings(event); break;
    case SCREEN_SCHEDULE: handleSchedule(event); break;
    case SCREEN_SCHEDULE_EDIT: handleScheduleEdit(event); break;
    case SCREEN_LIBRARY: handleLibrary(event); break;
    case SCREEN_UPDATE:
        if (event == BTN_CLICK || event == BTN_LONG_CLICK) showScreen(SCREEN_SETTINGS, settingsPlace(SET_UPDATE));
        break;
    case SCREEN_READER: handleReader(event); break;
    case SCREEN_DETECTOR: handleDetector(event); break;
    case SCREEN_SPECTRUM:
        if (event == BTN_UP) {
            if (spectrumContrast < CONTRAST_LEVELS - 1) spectrumContrast = spectrumContrast + 1; // more
        } else if (event == BTN_DOWN) {
            if (spectrumContrast > 0) spectrumContrast = spectrumContrast - 1;
        } else if (event == BTN_CLICK) {
            int index = momentIndexByNumber(spectrumMoment);
            if (index >= 0) togglePlay(index);
        } else if (event == BTN_LONG_CLICK) {
            openOverlay(OVERLAY_VIEW, spectrumView);
        }
        break;
    case SCREEN_TRANSFER:
        if (event == BTN_CLICK) leaveTransfer();
        break;
    }
}

void uiTick() {
    int count = momentCount();
    // The next-scheduled row comes and goes; keep the same moment selected
    static bool wasScheduled = false;
    bool scheduled = scheduleCount() > 0;
    int first = firstMomentRow(scheduled);
    if (screen == SCREEN_LIST && scheduled != wasScheduled && selected >= 1) selected = selected + (scheduled ? 1 : -1);
    wasScheduled = scheduled;
    if (count > lastMomentCount && screen == SCREEN_LIST) selected = 0; // after a recording (or at boot): ready to record again
    lastMomentCount = count;
    if (screen == SCREEN_LIST && selected > first + count - 1) selected = first + count - 1;
    if (screen == SCREEN_SCHEDULE && selected > scheduleCount()) selected = scheduleCount(); // the last entry, or the row that adds one
    // The schedule editor works by the clock: without one, back to the
    // schedule, whose first row says to set it
    if (screen == SCREEN_SCHEDULE_EDIT && !clockValid()) closeScheduleEdit();
    // Up or down held on one of its values: the value runs, a step at a time,
    // and the screen shows where it has got to whenever it is free to. Not
    // into a recording that starts meanwhile (the keys are off then, see
    // handleEvent), and not for ever.
    if (editHeld) {
        uint32_t now = millis();
        AudioState audio = audioState();
        bool keysOff = audio == AUDIO_RECORDING || audio == AUDIO_SAVING || audio == AUDIO_FORMATTING;
        if (screen != SCREEN_SCHEDULE_EDIT || editPart == PART_NONE || keysOff || now - editHeldSince >= EDIT_RUN_MAX_MS) {
            editHeld = 0;
        } else if ((int32_t)(now - editRanAt) >= (int32_t)EDIT_RUN_EVERY_MS) {
            editRanAt = now;
            lastActivity = now; // a key held is the buttons in use
            if (!editStep(editHeld, true)) editHeld = 0; // at its end
        }
    }
    // Ejected on the computer: back to the main screen by itself (a restart),
    // once the screen has had a moment to say so
    static uint32_t ejectedAt = 0;
    if (screen == SCREEN_CARD_READER && cardReaderEjected()) {
        if (!ejectedAt) ejectedAt = millis();
        else if (millis() - ejectedAt > 1500) cardReaderLeave();
    } else ejectedAt = 0;
    // The cable pulled in a USB mode: nothing else would end the mode, and it
    // keeps the chip awake until the battery is empty. Two seconds without
    // USB power, so that a short dip is not taken for it, then the same
    // restart as pressing in.
    static uint32_t usbCheckedAt = 0, usbGoneSince = 0;
    if (screen == SCREEN_CARD_READER || screen == SCREEN_USB_MIC) {
        if (millis() - usbCheckedAt >= USB_GONE_CHECK_MS) { // each check is a read from the power chip
            usbCheckedAt = millis();
            if (usbPowered()) {
                usbGoneSince = 0;
            } else if (!usbGoneSince) {
                usbGoneSince = millis() | 1;
            } else if (millis() - usbGoneSince >= USB_GONE_MS) {
                if (screen == SCREEN_CARD_READER) cardReaderLeave();
                else usbMicLeave();
            }
        }
    }
    if (screen == SCREEN_LIBRARY && selected >= libraryCount()) selected = libraryCount() - 1;   // after an upload or delete on the web
    static uint32_t spectrumCheckedVersion = UINT32_MAX;
    if (screen == SCREEN_SPECTRUM && momentListVersion() != spectrumCheckedVersion) {
        spectrumCheckedVersion = momentListVersion();
        if (momentIndexByNumber(spectrumMoment) < 0) showScreen(spectrumFrom, 0); // deleted meanwhile
        // Asks again: nothing happens unless the number is another recording's
        // now (another card's), or the analysis had failed, which is then tried once more
        else requestAnalysis();
    }
    static uint32_t checkedVersion = UINT32_MAX;
    if (screen == SCREEN_DAY && momentListVersion() != checkedVersion) {
        checkedVersion = momentListVersion(); // a moment of the day may have been deleted
        int n = momentsOnDay(calendarDay, loopDayMoments, MAX_MOMENTS);
        if (n == 0) openCalendar();
        else if (selected >= n) selected = n - 1;
    }
    static uint32_t calendarVersion = UINT32_MAX;
    if (screen == SCREEN_CALENDAR && selected == 0 && momentListVersion() != calendarVersion) {
        calendarVersion = momentListVersion(); // the chosen day's moments may have gone; an empty month is fine otherwise
        const DayIndex &index = daysWithMoments(loopDays);
        if (index.count == 0) selected = ROW_BACK;
        else if (findDay(index, calendarDay) < 0 && calendarDay % 100 != 1) calendarDay = index.days[index.count - 1].key;
    }
    if (screen == SCREEN_TRANSFER && transferWaiting) {
        if (!clockSyncing()) { // Wi-Fi is free now
            transferWaiting = false;
            transferStart(transferRow == SET_HOTSPOT);
        }
    } else if (screen == SCREEN_TRANSFER && transferInfo().state == TRANSFER_OFF) {
        showScreen(SCREEN_SETTINGS, settingsPlace((SettingsRow)transferRow)); // stopped after 10 minutes unused
    }

    if (overlay != OVERLAY_NONE) {
        uint32_t timeout = overlay == OVERLAY_MENU || overlay == OVERLAY_VARISPEED || overlay == OVERLAY_TILT ? MENU_TIMEOUT_MS : CONFIRM_TIMEOUT_MS;
        if (millis() - overlaySince > timeout) overlay = OVERLAY_NONE;
        bool aboutMoment = overlay == OVERLAY_MENU || overlay == OVERLAY_CONFIRM_DELETE;
        if (aboutMoment && momentIndexByNumber(menuMoment) < 0) overlay = OVERLAY_NONE; // deleted meanwhile
    }
    int result = audioFormatResult();
    if (result != lastFormatResult) {
        lastFormatResult = result;
        formatResultAt = millis();
    }

    // Wi-Fi and the USB drive need the chip awake
    detectorTick();
    readerTick();
    bool busy = (audioState() != AUDIO_IDLE && audioState() != AUDIO_DETECTOR) || audioDetectorRecording() || screen == SCREEN_TRANSFER || screen == SCREEN_CARD_READER || screen == SCREEN_USB_MIC;
    if (busy) lastActivity = millis();
    uint32_t sleepAfter = screen == SCREEN_DETECTOR ? DETECTOR_SLEEP_MS : AUTO_SLEEP_MS;
    if (millis() - lastActivity > sleepAfter) {
        Serial.printf("[ui] idle for %lu s, going to sleep\n", sleepAfter / 1000);
        lastActivity = millis();
        if (screen == SCREEN_DETECTOR) showScreen(SCREEN_LIST, 0);
        overlay = OVERLAY_NONE;
        sleepRequested = true;
    }
}

void uiRequestScreenshot() { screenshotRequested = true; }

// The chip is about to stop until a key or a timer wakes it, and whatever the
// panel shows then stays. A change that no key made (a dialog timing out, a
// clock sync or an analysis ending) may be only milliseconds old, so the
// display task is asked to look once more, and the nap waits for a look that
// began after the question and found nothing to draw. The main loop runs
// nothing between that answer and the nap, so no change of its own slips in.
// `since` (the last wake-up) is not needed for this: a look taken now covers it.
bool uiReadyToNap(uint32_t since) {
    (void)since;
    if (sleeping || overlay != OVERLAY_NONE || audioState() != AUDIO_IDLE) return false;
    if (screen == SCREEN_TRANSFER || screen == SCREEN_CARD_READER || screen == SCREEN_USB_MIC || screen == SCREEN_DETECTOR) return false;
    // An analysis still being worked out; one that found no memory has ended
    if (screen == SCREEN_SPECTRUM && !spectrumResult(spectrumMoment) && !spectrumFailed(spectrumMoment)) return false;
    if (!displayTaskHandle) return false;
    uint32_t ask = ++napAsk;
    if (ask == 0) ask = ++napAsk; // 0 is the answer to no question
    xTaskNotifyGive(displayTaskHandle);
    for (uint32_t waited = 0; waited < NAP_LOOK_MS && napAck != ask; waited++) delay(1);
    return napAck == ask; // no answer in time: it is drawing, and the next pass of the loop asks again
}

void uiSleepPowerChanged() {
    if (!sleeping || !displayTaskHandle) return;
    statusStale = true;
    uint32_t ask = ++chargeAsk, start = millis();
    xTaskNotifyGive(displayTaskHandle);
    while (chargeAck != ask && millis() - start < SLEEP_SCREEN_TIMEOUT_MS) delay(10);
}

// The gauge's reading is only what says when to look: the figure on the screen
// is the steadied one, which the look itself takes. So a look is asked for when
// the gauge has moved two points since the last one, some fifty times in a
// charge, and most looks find nothing to draw.
void uiSleepBattery(int gaugePercent) {
    static int lookedAt = -1;
    if (!sleeping || gaugePercent == -1) return;
    if (gaugePercent >= 0 && lookedAt >= 0 && abs(gaugePercent - lookedAt) < 2) return;
    bool first = lookedAt < 0;
    lookedAt = gaugePercent;
    if (!first) uiSleepPowerChanged();
}

void uiTestBattery() { testBatteryDrop = testBatteryDrop + 5; }

void uiTestCharge() { testCharge = testCharge >= CHARGE_USB_ONLY ? -1 : testCharge + 1; }

uint32_t uiMsUntilNextChange() {
    uint32_t now = millis();
    uint32_t idle = now - lastActivity;
    uint32_t ms = idle < AUTO_SLEEP_MS ? AUTO_SLEEP_MS - idle : 0;

    timeval tv;
    gettimeofday(&tv, nullptr);
    uint32_t toMinute = 60000 - (tv.tv_sec % 60) * 1000 - tv.tv_usec / 1000 + 5; // just past the minute
    ms = min(ms, toMinute);

    // Sync and format results go away after RESULT_MS
    uint32_t since;
    ClockSync sync = clockSyncState(since);
    if (sync != CLOCK_SYNC_NONE && sync != CLOCK_SYNCING && now - since <= RESULT_MS) {
        ms = min(ms, RESULT_MS - (now - since) + 5);
    }
    if (lastFormatResult != 0 && now - formatResultAt <= RESULT_MS) {
        ms = min(ms, RESULT_MS - (now - formatResultAt) + 5);
    }
    // So does the line about a recording that went wrong
    uint32_t noticeMsLeft;
    if (noticeToShow(noticeMsLeft) != AUDIO_NOTICE_NONE) ms = min(ms, noticeMsLeft + 5);
    // The full refresh the panel is owed comes once the buttons have rested
    if (fullRefreshDue && idle <= FULL_REFRESH_IDLE_MS) ms = min(ms, FULL_REFRESH_IDLE_MS - idle + 5);
    return ms;
}

bool uiFullRefreshRunning() { return fullRefreshRunning; }

bool uiCanRecord() { return screen != SCREEN_CARD_READER && screen != SCREEN_USB_MIC; }

bool uiTakeSleepRequest() {
    bool requested = sleepRequested;
    sleepRequested = false;
    if (requested) sleepBeganAt = millis(); // before a recording in progress is saved, should that go wrong
    return requested;
}

void uiQuickRecordScreen() {
    overlay = OVERLAY_NONE;
    batteryEmptyPage = false;
    quickRecordScreen = true;
    showScreen(SCREEN_LIST, 0);
    readerClose(); // a document left open under the sleep screen: the recording may need its memory
    sleeping = false;
    wokeUpAt = lastActivity = millis();
    if (displayTaskHandle) xTaskNotifyGive(displayTaskHandle);
    uint32_t start = millis();
    while (panelAsleep && millis() - start < 6000) delay(10); // the refresh that wakes the panel
}

void uiQuickRecordStarted() { quickRecordScreen = false; }

void uiShowBatteryEmpty() {
    batteryEmptyDrawn = false;
    batteryEmptyPage = true;
    if (!displayTaskHandle) {
        // Before uiStart: no display task yet, so the page is drawn from here
        if (!canvas) canvas = new GFXcanvas1(EPD_3IN97_WIDTH, EPD_3IN97_HEIGHT);
        canvas->setRotation(SCREEN_ROTATION);
        canvas->fillScreen(PAPER);
        drawBatteryEmpty();
        pushFull();
        EPD_3IN97_Sleep();
        return;
    }
    xTaskNotifyGive(displayTaskHandle);
    uint32_t start = millis();
    while (!batteryEmptyDrawn && millis() - start < SLEEP_SCREEN_TIMEOUT_MS) delay(20);
}

void uiShowSleepScreen(bool on) {
    if (on) {
        sleepIntro = !wokenOnce;
#ifdef SLEEP_INTRO_ALWAYS // a test build, for looking at the page
        sleepIntro = true;
#endif
        bool own = libraryPickQuote(sleepQuote, sizeof(sleepQuote), sleepQuoteSource, sizeof(sleepQuoteSource));
        Serial.printf("[sleep] quote from %s\n", own ? "quotes.md" : "the built-in ones");
        if (!own) {
            const Quote &q = QUOTES[esp_random() % QUOTE_COUNT];
            strlcpy(sleepQuote, q.text, sizeof(sleepQuote));
            strlcpy(sleepQuoteSource, q.source, sizeof(sleepQuoteSource));
        }
        quoteIndex = quoteIndex + 1;
    }
    // Sleep began with the request, when there was one since the last wake-up
    if (on && (int32_t)(sleepBeganAt - wokeUpAt) <= 0) sleepBeganAt = millis();
    if (batteryEmptyPage) {
        // The board stayed on after that page, which left the panel asleep:
        // the sleep screen takes its place, or the screen comes back
        batteryEmptyPage = false;
        panelAsleep = false;
    }
    if (on) statusStale = true; // the cable and the battery as they are now, not as they were up to half a minute ago
    sleeping = on;
    if (!on) {
        if (!wokenOnce) { // woken for the first time: quotes from the next sleep on
            wokenOnce = true;
            Preferences prefs;
            prefs.begin("zvukopis", false);
            prefs.putBool("woken", true);
            prefs.end();
        }
        wokeUpAt = lastActivity = millis(); // a full idle period again after waking
        return; // waking happens in the background
    }
    uint32_t start = millis();
    while (!panelAsleep && millis() - start < SLEEP_SCREEN_TIMEOUT_MS) delay(20);
}
