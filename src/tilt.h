#pragma once

// Tilt as a speed control: the arithmetic, apart from the sensor and the
// board, so that it also runs on a computer (see the host test in the notes).
//
// The angle is the device's turn around one of the sensor's axes. The
// gyroscope gives how fast it turns, which summed up follows the hand at once
// but creeps; the accelerometer gives where gravity points, which is exact but
// shaky in a moving hand, and says nothing about a turn around the vertical.
// So the gyroscope leads, and gravity, whenever it can be trusted, pulls the
// sum back slowly and learns the gyroscope's creep on the way.

#include <math.h>

#include <stdint.h>

static const float TILT_DEAD_DEG = 10; // within this, nothing changes
static const float TILT_QUIET = 0.1f;  // the volume at the far end of the quiet side

// What the user can set (Settings, Tilt control). There are two turns: the
// tilt sideways (index 0) and the tilt forward and back (index 1).
enum TiltRole { TILT_OFF, TILT_SPEED, TILT_VOLUME, TILT_ROLE_COUNT };
enum TiltCurve { CURVE_GENTLE, CURVE_EVEN, CURVE_QUICK, CURVE_COUNT };
static const int TILT_FULL_CHOICES[] = {30, 45, 60, 90}; // degrees at which the effect is whole
static const int TILT_FULL_CHOICE_COUNT = 4;
static const int TILT_LOUD_CHOICES[] = {2, 4, 8}; // the volume at the far end of the loud side, times the moment's own
static const int TILT_LOUD_CHOICE_COUNT = 3;
struct TiltSettings {
    uint8_t role[2] = {TILT_SPEED, TILT_VOLUME};
    uint8_t reversed[2] = {0, 0}; // 0: right is faster or louder, forward is faster or louder
    uint8_t fullDeg = 60;
    uint8_t curve = CURVE_EVEN;
    uint8_t loud = 4;
};

// How far along its way a tilt is, 0 at the edge of the middle zone, 1 at
// `full` degrees and beyond. The curve bends the way in between: gentle moves
// little at first (fine control near the middle), quick moves much at first.
static inline float tiltAmount(float degrees, float full = 60, int curve = CURVE_EVEN) {
    float a = fabsf(degrees);
    if (a <= TILT_DEAD_DEG) return 0;
    if (full < TILT_DEAD_DEG + 5) full = TILT_DEAD_DEG + 5;
    if (a > full) a = full;
    float t = (a - TILT_DEAD_DEG) / (full - TILT_DEAD_DEG);
    return curve == CURVE_GENTLE ? powf(t, 1.7f) : curve == CURVE_QUICK ? powf(t, 0.6f) : t;
}

// The speed for a tilt in degrees (positive: faster), with `top` from the
// varispeed setting. Positive: from normal up to top, the same pitch step for
// every step of the way. Negative: slower down to a standstill over the first
// three tenths of the way, then backwards, gently at first, up to top speed
// in reverse.
static inline float tiltSpeed(float degrees, float top, float full = 60, int curve = CURVE_EVEN) {
    const float STOP = 0.3f;
    float t = tiltAmount(degrees, full, curve);
    if (t <= 0) return 1;
    if (degrees > 0) return powf(top, t);
    if (t <= STOP) return 1 - t / STOP;
    float back = (t - STOP) / (1 - STOP);
    return -top * back * back;
}

// The volume for a tilt in degrees (positive: louder), as a factor on the
// moment's own level: up to `loud` times one way, down to a tenth the other,
// the same step in decibels for every step of the way.
static inline float tiltVolume(float degrees, float loud = 4, float full = 60, int curve = CURVE_EVEN) {
    float t = tiltAmount(degrees, full, curve);
    if (t <= 0) return 1;
    return powf(degrees > 0 ? loud : TILT_QUIET, t);
}

struct TiltFilter {
    float angle = 0;   // degrees around the axis, absolute once gravity has been seen
    float bias = 0;    // the gyroscope's creep, degrees per second
    bool seeded = false;

    static float wrap(float d) {
        while (d > 180) d -= 360;
        while (d < -180) d += 360;
        return d;
    }

    // rate: the gyroscope around the axis, degrees per second. u, v: the
    // accelerometer along the two other axes, in the order that follows the
    // axis (for Y: Z then X), and w along the axis itself, all in g.
    // Returns the jump of the angle, when there was one: gravity seen for the
    // first time puts the angle where it really is, and whoever counts from
    // an earlier angle moves their zero by as much.
    float update(float rate, float u, float v, float w, float dt) {
        const float PULL = 1.0f;   // per second: gravity's say over the angle
        const float LEARN = 0.25f; // per second squared: its say over the creep (settles in about four seconds, without swinging)
        angle = wrap(angle + (rate - bias) * dt);
        float size = sqrtf(u * u + v * v + w * w), across = sqrtf(u * u + v * v);
        // Gravity counts when that is all the sensor feels (a hand at rest, or
        // moving evenly) and the axis is not close to upright
        if (fabsf(size - 1) > 0.15f || across < 0.35f) return 0;
        float byGravity = atan2f(-v, u) * 57.29578f;
        if (!seeded) {
            float jump = wrap(byGravity - angle);
            angle = byGravity;
            seeded = true;
            return jump;
        }
        float error = wrap(byGravity - angle);
        angle = wrap(angle + PULL * error * dt);
        bias -= LEARN * error * dt;
        if (bias > 10) bias = 10; // more than a sensor of this kind creeps: a hand's doing, not learnt
        if (bias < -10) bias = -10;
        return 0;
    }
};
