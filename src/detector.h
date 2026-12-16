#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Ultrasound made audible, live from the microphone to the speaker, in the
// two ways of the classic bat detectors:
// - heterodyne: the sound is multiplied by a tone of the tuned frequency, and
//   what lies near that frequency comes out as its distance from it: tuned to
//   40 kHz, a 42 kHz call is heard at 2 kHz (and so is one at 38 kHz);
// - time stretching (time expansion): a short piece is caught when something
//   sounds, and played back so many times slower, which brings its pitch down
//   by as much and keeps its shape. While it plays, nothing new is caught.
// Both take the audible range off the microphone first. The speaker sits
// beside the microphone, and only plays below that limit: so it is not heard
// back, and the two do not howl.
// Only the arithmetic is here, with nothing of the board in it, so that it can
// be run on a computer. The audio task (audio.cpp) feeds it.

enum DetectorMode : uint8_t { DETECT_HETERODYNE, DETECT_STRETCH, DETECT_MODES };

// The tuning, in kHz. At 12 the lower edge of what is heard (DETECT_REACH_KHZ
// below) is still above what the speaker plays.
static const int DETECT_KHZ_MIN = 12, DETECT_KHZ_MAX = 46, DETECT_KHZ_DEFAULT = 40;
static const int DETECT_REACH_KHZ = 5; // heard on each side of the tuning
static const int DETECT_FLOOR_KHZ = 12; // time stretching answers to sounds above this
static const int DETECT_SLOWER[] = {5, 8, 10, 15, 20, 30};
static const int DETECT_SLOWER_COUNT = 6;
static const int DETECT_SLOWER_DEFAULT = 2; // 10 times
static const float DETECT_PIECE_SECONDS = 1.5f; // how long a caught piece lasts when played, whatever the slowing
static const size_t DETECT_RING = 32768;        // samples of it kept, a power of two (341 ms at 96 kHz)

// Sixth-order Butterworth, as three second-order sections
struct SteepFilter {
    float b0[3], b1[3], b2[3], a1[3], a2[3], z1[3], z2[3];

    void set(float cutoff, float rate, bool highPass) {
        const float Q[3] = {0.51763809f, 0.70710678f, 1.93185165f};
        float w = 2 * (float)M_PI * cutoff / rate, c = cosf(w);
        for (int i = 0; i < 3; i++) {
            float alpha = sinf(w) / (2 * Q[i]), a0 = 1 + alpha;
            float edge = highPass ? 1 + c : 1 - c;
            b0[i] = b2[i] = edge / 2 / a0;
            b1[i] = (highPass ? -edge : edge) / a0;
            a1[i] = -2 * c / a0;
            a2[i] = (1 - alpha) / a0;
            z1[i] = z2[i] = 0;
        }
    }
    inline float run(float x) {
        for (int i = 0; i < 3; i++) {
            float y = b0[i] * x + z1[i];
            z1[i] = b1[i] * x - a1[i] * y + z2[i];
            z2[i] = b2[i] * x - a2[i] * y;
            x = y;
        }
        return x;
    }
};

struct Detector {
    static const int TAPS = 24, SLOWEST = 30;
    static const int SINE = 1024;
    // Heterodyne: ultrasound is faint, and the codec's gain stays where it
    // cannot clip on ordinary noise; the rest of the way is made here
    static constexpr float HET_BOOST = 16;
    // With auto gain this follows what is heard, and only that: the loudest
    // part comes out near HET_PEAK. Down at once, up again slowly, so that
    // calls that follow each other keep their own loudness, and only so far,
    // or silence would be all hiss and the speaker would be heard back: at
    // 128 it howled at times.
    static constexpr float HET_PEAK = 10000, HET_BOOST_MIN = 0.5f, HET_BOOST_MAX = 64;
    static constexpr float HET_HOLD = 0.4f, HET_CLIMB = 12; // seconds, then dB per second
    static const int PART = 32; // samples at a time
    // Time stretching: a caught piece is played with its peak near this
    static constexpr float PIECE_PEAK = 14000, PIECE_BOOST_MIN = 2, PIECE_BOOST_MAX = 64;
    // It is caught when a millisecond is this many times louder than the quiet
    // before it, and than a least level. The quiet follows a lasting sound up
    // only so far: a steady one that is really loud goes on being caught.
    static constexpr float CATCH_OVER = 4, CATCH_LEAST = 10, QUIET_MOST = 40;

    float rate;
    int mode;     // DetectorMode
    int slower;   // times
    int16_t *ring;      // DETECT_RING samples, the caller's
    float *kernel;      // TAPS * SLOWEST values, the caller's
    float sine[SINE + 1];
    SteepFilter high, low;
    uint32_t phase;
    bool autoGain;      // the caller's, set after begin()
    float hetBoost, held; // held: seconds until it climbs
    float tuned;        // the oscillator now, in Hz: it glides to the tuning

    uint32_t written;   // samples put into the ring since it was last started afresh
    float quiet;        // rms of a millisecond with nothing going on, 0 until known
    float sumSq;
    int inBlock, deaf;  // deaf: milliseconds until it listens again
    bool playing;
    uint32_t pieceStart, pieceEnd, pieceLength; // in the ring's count
    uint32_t played;    // samples given out of this piece
    int piecePeak;
    float boost;
    uint32_t caught;    // pieces since begin()
    float caughtAt;     // rms of the millisecond that set the last one off, for the log
    float level;        // rms of the last chunk above the floor, for the log

    void begin(float sampleRate, int16_t *ringMemory, float *kernelMemory) {
        memset(this, 0, sizeof(*this));
        rate = sampleRate;
        ring = ringMemory;
        kernel = kernelMemory;
        mode = -1;
        hetBoost = HET_BOOST;
        for (int i = 0; i <= SINE; i++) sine[i] = sinf(2 * (float)M_PI * i / SINE);
    }

    void listen(int deafMs) {
        playing = false;
        written = 0;
        sumSq = 0;
        inBlock = 0;
        deaf = deafMs;
    }

    void setMode(int newMode) {
        mode = newMode;
        high.set(mode == DETECT_HETERODYNE ? 8000 : DETECT_FLOOR_KHZ * 1000, rate, true);
        low.set(DETECT_REACH_KHZ * 1000, rate, false);
        tuned = 0;
        quiet = 0;
        slower = 0;
        listen(120); // the filter's start, and what the speaker still plays
    }

    // The points between the samples are worked out with a windowed sinc. A
    // straight line between them would leave mirror images of the ultrasound
    // nearly as loud as the sound itself.
    void setSlower(int times) {
        slower = times;
        for (int p = 0; p < times; p++) {
            float sum = 0, *h = kernel + p * TAPS;
            for (int t = 0; t < TAPS; t++) {
                float x = t - (TAPS / 2 - 1) - (float)p / times;
                float u = x / (TAPS / 2);
                float window = fabsf(u) >= 1 ? 0 : 0.42f + 0.5f * cosf((float)M_PI * u) + 0.08f * cosf(2 * (float)M_PI * u);
                h[t] = (fabsf(x) < 1e-6f ? 1 : sinf((float)M_PI * x) / ((float)M_PI * x)) * window;
                sum += h[t];
            }
            for (int t = 0; t < TAPS; t++) h[t] /= sum;
        }
        listen(120);
    }

    // Peaks are rounded off instead of cut, as in playback
    static inline int16_t limit(float s) {
        const float KNEE = 20000, ROOM = 32767 - KNEE;
        float size = fabsf(s);
        if (size > KNEE) s = copysignf(KNEE + ROOM * tanhf((size - KNEE) / ROOM), s);
        return (int16_t)s;
    }

    void heterodyne(const int16_t *in, int16_t *out, size_t n, float target) {
        if (tuned == 0) tuned = target;
        float from = tuned;
        tuned += (target - tuned) * 0.5f;
        if (fabsf(target - tuned) < 1) tuned = target;
        float sum = 0; // not a double: the chip works those out in software
        const float toStep = 4294967296.0f / rate;
        float step = from * toStep;
        const float stepBy = (tuned - from) * toStep / n;
        const float climb = powf(10, HET_CLIMB / 20 * PART / rate);
        float heard[PART];
        for (size_t start = 0; start < n; start += PART) {
            const int count = n - start < (size_t)PART ? (int)(n - start) : PART;
            float peak = 0;
            for (int i = 0; i < count; i++) {
                phase += (uint32_t)step;
                step += stepBy;
                uint32_t at = phase >> 22;
                float part = (phase & 0x3FFFFF) * (1.0f / 4194304);
                float tone = sine[at] + (sine[at + 1] - sine[at]) * part;
                float x = high.run(in[2 * (start + i)]);
                sum += x * x;
                heard[i] = low.run(2 * x * tone);
                peak = fmaxf(peak, fabsf(heard[i]));
            }
            float before = hetBoost;
            if (!autoGain) {
                hetBoost = HET_BOOST;
            } else if (peak * hetBoost > HET_PEAK) {
                hetBoost = fmaxf(HET_BOOST_MIN, HET_PEAK / peak);
                held = HET_HOLD;
            } else if (held > 0) {
                held -= PART / rate;
            } else {
                hetBoost = fminf(HET_BOOST_MAX, hetBoost * climb);
            }
            const float by = (hetBoost - before) / count;
            for (int i = 0; i < count; i++) {
                before += by;
                out[2 * (start + i)] = out[2 * (start + i) + 1] = limit(heard[i] * before);
            }
        }
        level = sqrtf(sum / n);
    }

    void capture(const int16_t *in, size_t n) {
        const int block = (int)(rate / 1000);
        float sum = 0;
        for (size_t i = 0; i < n; i++) {
            float x = high.run(in[2 * i]);
            sum += x * x;
            if (playing && written >= pieceEnd) continue; // the piece is whole: it stays as it is while it plays
            int16_t s = (int16_t)(x > 32767 ? 32767 : x < -32767 ? -32767 : x);
            ring[written++ & (DETECT_RING - 1)] = s;
            if (playing) {
                if (s > piecePeak || -s > piecePeak) piecePeak = s < 0 ? -s : s;
                continue;
            }
            sumSq += x * x;
            if (++inBlock < block) continue;
            float rms = sqrtf(sumSq / block);
            sumSq = 0;
            inBlock = 0;
            if (deaf > 0) {
                deaf--;
                continue;
            }
            if (quiet == 0) quiet = rms;
            const uint32_t before = block * 6; // from a little before the sound
            if (rms > CATCH_LEAST && rms > CATCH_OVER * fminf(quiet, QUIET_MOST) && written > before + TAPS) {
                pieceLength = (uint32_t)(DETECT_PIECE_SECONDS * rate / slower);
                if (pieceLength > DETECT_RING - 4 * TAPS) pieceLength = DETECT_RING - 4 * TAPS;
                pieceStart = written - before;
                pieceEnd = pieceStart + pieceLength + TAPS;
                piecePeak = 0;
                for (uint32_t k = pieceStart; k < written; k++) {
                    int v = ring[k & (DETECT_RING - 1)];
                    if (v < 0) v = -v;
                    if (v > piecePeak) piecePeak = v;
                }
                played = 0;
                boost = 0;
                playing = true;
                caught++;
                caughtAt = rms;
            } else {
                quiet += (rms - quiet) * (rms < quiet ? 0.05f : 0.0007f); // down within 20 ms, up within a second or two
            }
        }
        level = sqrtf(sum / n);
    }

    void stretch(const int16_t *in, int16_t *out, size_t n) {
        capture(in, n);
        if (!playing) {
            memset(out, 0, n * 2 * sizeof(int16_t));
            return;
        }
        float want = fmaxf(PIECE_BOOST_MIN, fminf(PIECE_BOOST_MAX, PIECE_PEAK / (piecePeak > 0 ? piecePeak : 1)));
        if (boost == 0) boost = want;
        float from = boost;
        if (want < boost) boost = want; // louder parts ahead are already caught: down in time for them, never up
        const uint32_t total = pieceLength * slower, fade = (uint32_t)(rate / 100);
        const uint32_t mask = DETECT_RING - 1;
        uint32_t at = pieceStart + played / slower;
        int between = played % slower;
        float around[TAPS]; // the samples on both sides of this point
        auto gather = [&] {
            for (int t = 0; t < TAPS; t++) around[t] = ring[(at + t - (TAPS / 2 - 1)) & mask];
        };
        gather();
        float gain = from;
        const float gainBy = (boost - from) / n;
        size_t i = 0;
        for (; i < n && played < total; i++, played++) {
            const float *h = kernel + between * TAPS;
            float s = 0;
            for (int t = 0; t < TAPS; t++) s += h[t] * around[t];
            s *= gain;
            gain += gainBy;
            if (played < fade) s *= (float)played / fade;
            if (total - played < fade) s *= (float)(total - played) / fade;
            if (++between == slower) {
                between = 0;
                at++;
                gather();
            }
            out[2 * i] = out[2 * i + 1] = limit(s);
        }
        if (i < n) memset(out + 2 * i, 0, (n - i) * 2 * sizeof(int16_t));
        if (played >= total) listen(120); // after the speaker's buffers have run out
    }

    // One chunk: stereo in (the microphone is on the left), stereo out.
    // `ignore`: something nearby is making noise (the panel): nothing is caught.
    void process(const int16_t *in, int16_t *out, size_t n, int newMode, float hz, int times, bool ignore) {
        if (newMode != mode) setMode(newMode);
        if (mode == DETECT_HETERODYNE) {
            heterodyne(in, out, n, hz);
        } else {
            if (times != slower) setSlower(times);
            if (ignore && !playing && deaf < 60) deaf = 60;
            stretch(in, out, n);
        }
    }
};
