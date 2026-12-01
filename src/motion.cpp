#include "motion.h"

#include <Arduino.h>
#include <Wire.h>

#include "tilt.h"

// Two turns are followed: the tilt to the right (the speed) and the lean
// forward (the volume). For each, which of the sensor's axes it goes around
// (0 X, 1 Y, 2 Z) and which way round counts as positive. Measured on a unit
// with the serial 'i' command: see motionPrint().
static const int TURNS = 2;
static const int TURN_AXIS[TURNS] = {0, 1};
static const float TURN_SIGN[TURNS] = {1, -1};

static const uint8_t ADDRESSES[] = {0x6B, 0x6A};
static const uint8_t REG_WHO_AM_I = 0x00, REG_CTRL1 = 0x02, REG_CTRL2 = 0x03, REG_CTRL3 = 0x04, REG_CTRL5 = 0x06,
                     REG_CTRL7 = 0x08, REG_AX_L = 0x35;
static const float G_PER_LSB = 1.0f / 8192;   // at +-4 g
static const float DPS_PER_LSB = 1.0f / 32;   // at +-1024 degrees per second
// Read 250 times a second. The sensor makes a new reading 448 times a second,
// so each read finds a fresh one; the bus (100 kHz, shared with the power chip
// and the codec) is busy with it for about 1.6 ms of every 4
static const uint32_t PERIOD_MS = 4;
static const int STILL_READINGS = 125; // half a second of them
static const uint32_t SETTLE_MS = 300; // the gyroscope's first readings after waking are not readings yet

static int address = -1;
static TaskHandle_t task = nullptr;
static volatile bool wanted = false, zeroWanted = false;
static volatile float turnNow[TURNS] = {0, 0};
static volatile float lastAcc[3] = {0, 0, 0}, lastGyro[3] = {0, 0, 0}, lastAngle[TURNS] = {0, 0}, lastBias[TURNS] = {0, 0};
static volatile uint32_t readings = 0, failures = 0;

static bool writeReg(uint8_t reg, uint8_t value) {
    Wire.beginTransmission((uint8_t)address);
    Wire.write(reg);
    Wire.write(value);
    return Wire.endTransmission() == 0;
}

static bool readRegs(uint8_t reg, uint8_t *out, uint8_t len) {
    Wire.beginTransmission((uint8_t)address);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((uint8_t)address, len) != len) return false;
    for (uint8_t i = 0; i < len; i++) out[i] = Wire.read();
    return true;
}

static bool wake() {
    return writeReg(REG_CTRL1, 0x40)    // registers counted on by themselves, low byte first, oscillator on
           && writeReg(REG_CTRL2, 0x14) // accelerometer: +-4 g, 448 readings a second
           && writeReg(REG_CTRL3, 0x64) // gyroscope: +-1024 degrees per second, 448 a second
           && writeReg(REG_CTRL5, 0x77) // both smoothed in the sensor, to about 60 Hz (an eighth of the rate): at 112 a second that was 15 Hz, and felt as a lag
           && writeReg(REG_CTRL7, 0x03); // both on
}

static void sleep() {
    writeReg(REG_CTRL7, 0x00);
    writeReg(REG_CTRL1, 0x61); // as sensorsSleep() leaves it: oscillator off
}

// One turn's angle, its zero, and the watch for stillness: half a second
// without any turning, and what the gyroscope still shows is its creep, taken
// at once instead of learnt slowly
struct Turn {
    TiltFilter filter; // keeps the learnt creep from one playback to the next
    float zero = 0;
    bool zeroed = false;
    float stillMin = 0, stillMax = 0, stillSum = 0;
    int stillCount = 0;

    void start() {
        filter.seeded = false;
        zero = 0;
        zeroed = false;
        stillCount = 0;
        stillSum = 0;
    }

    float update(int k, const float *g, const float *a, float dt, bool zeroNow) {
        int u = (k + 1) % 3, v = (k + 2) % 3;
        if (stillCount == 0) stillMin = stillMax = g[k];
        if (g[k] < stillMin) stillMin = g[k];
        if (g[k] > stillMax) stillMax = g[k];
        stillSum += g[k];
        if (stillMax - stillMin > 1.5f) stillCount = 0, stillSum = 0; // the wider band lets more of the sensor's own noise through
        else if (++stillCount >= STILL_READINGS) {
            filter.bias = stillSum / stillCount;
            stillCount = 0, stillSum = 0;
        }
        zero = TiltFilter::wrap(zero + filter.update(g[k], a[u], a[v], a[k], dt));
        if (zeroNow || !zeroed) {
            zero = filter.angle;
            zeroed = true;
        }
        return TiltFilter::wrap(filter.angle - zero);
    }
};

static void motionTask(void *) {
    static Turn turns[TURNS];
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!wanted) continue;
        if (!wake()) {
            failures = failures + 1;
            continue;
        }
        for (int t = 0; t < TURNS; t++) {
            turns[t].start();
            turnNow[t] = 0;
        }
        uint32_t startedAt = millis(), last = micros();
        TickType_t tick = xTaskGetTickCount();
        while (wanted) {
            // Counted from the last wake-up, so the time a reading takes does not stretch the period.
            vTaskDelayUntil(&tick, pdMS_TO_TICKS(PERIOD_MS));
            uint8_t raw[12];
            uint32_t now = micros();
            if (!readRegs(REG_AX_L, raw, sizeof(raw))) {
                failures = failures + 1;
                continue;
            }
            float dt = (now - last) / 1e6f;
            last = now;
            float a[3], g[3];
            for (int i = 0; i < 3; i++) {
                a[i] = (int16_t)(raw[2 * i] | raw[2 * i + 1] << 8) * G_PER_LSB;
                g[i] = (int16_t)(raw[6 + 2 * i] | raw[7 + 2 * i] << 8) * DPS_PER_LSB;
                lastAcc[i] = a[i];
                lastGyro[i] = g[i];
            }
            readings = readings + 1;
            if (millis() - startedAt < SETTLE_MS) continue;
            bool zeroNow = zeroWanted;
            for (int t = 0; t < TURNS; t++) {
                turnNow[t] = TURN_SIGN[t] * turns[t].update(TURN_AXIS[t], g, a, dt, zeroNow);
                lastAngle[t] = turns[t].filter.angle;
                lastBias[t] = turns[t].filter.bias;
            }
            if (zeroNow) zeroWanted = false;
        }
        sleep();
        for (int t = 0; t < TURNS; t++) turnNow[t] = 0;
    }
}

void motionInit() {
    for (uint8_t candidate : ADDRESSES) {
        address = candidate;
        uint8_t who = 0;
        if (readRegs(REG_WHO_AM_I, &who, 1) && who == 0x05) break;
        address = -1;
    }
    if (address < 0) {
        Serial.println("[motion] no motion sensor: the tilt control is off");
        return;
    }
    xTaskCreatePinnedToCore(motionTask, "motion", 4096, NULL, 2, &task, 1);
}

bool motionAvailable() { return task != nullptr; }

void motionRun(bool on) {
    if (!task || wanted == on) return;
    wanted = on;
    if (on) xTaskNotifyGive(task);
}

void motionZero() { zeroWanted = true; }

float motionTilt() { return zeroWanted ? 0 : (float)turnNow[0]; }
float motionLean() { return zeroWanted ? 0 : (float)turnNow[1]; }

void motionPrint() {
    Serial.printf("[motion] %s, %lu readings, %lu failed; g: %.2f %.2f %.2f; deg/s: %.1f %.1f %.1f; tilt %.1f (angle %.1f, creep %.2f deg/s), lean %.1f (angle %.1f, creep %.2f deg/s)\n",
                  !task ? "no sensor" : wanted ? "running" : "asleep", (unsigned long)readings, (unsigned long)failures,
                  lastAcc[0], lastAcc[1], lastAcc[2], lastGyro[0], lastGyro[1], lastGyro[2], (float)turnNow[0], lastAngle[0], lastBias[0],
                  (float)turnNow[1], lastAngle[1], lastBias[1]);
}
