#include "audio.h"
#include "motion.h"
#include "tilt.h"

#include <Arduino.h>
#include <Preferences.h>
#include <driver/i2s.h>
#include <math.h>

#include "clock.h"
#include "detector.h"
#include "es8311.h"
#include "storage.h"
#include "usbmic.h"

static const int I2S_MCK_PIN = 13;
static const int I2S_BCK_PIN = 14;
static const int I2S_WS_PIN = 47;
static const int I2S_DOUT_PIN = 48; // to codec DAC (speaker)
static const int I2S_DIN_PIN = 21;  // from codec ADC (mic)
static const int PA_ENABLE_PIN = 39; // speaker amplifier

// The codec's clock table has 96 kHz only with a 12.288 MHz master clock
static const int MCLK_MULTIPLE = SAMPLE_RATE >= 96000 ? 128 : 256;
static const int SPEAKER_VOLUME = 80; // 0-100: 6 dB of gain in the codec, for the ultrasound mode's faint sounds and the self-test's reference
// For moments, 12.5 dB less. Measured on 2026-12-23 with tones of 1 to 6 kHz: the speaker's amplifier clips from
// about 12 dB under full scale at volume 80 (a 1.5 kHz tone at -6 dBFS came with a third harmonic 6 dB under it),
// and at 70 a full-scale tone is as clean as a quiet one. Nothing is lost by it: the speaker gets no louder above that
static const int SPEAKER_VOLUME_MOMENTS = 70;
// Mic gain: the analog preamp (0-30 dB in 3 dB steps), then digital scaling
// after the ADC (6 dB steps). Only the preamp changes what clips.
static const int MAX_GAIN_DB = 54;
static const int DEFAULT_AUTO_GAIN_DB = 36;
// Auto gain while recording: down a step at once when peaks near clipping,
// up a step after a stretch without anything above AGC_QUIET
static const int AGC_LOUD = 23000;  // about -3 dBFS
static const int AGC_QUIET = 3300;  // about -20 dBFS
static const int AGC_RELEASE_CHUNKS = 90; // ~1.5 s
// Playback boosts each moment so its loudest moment is near full scale, up to this much
static const float MAX_PLAYBACK_GAIN = 8.0f;

static const size_t MIN_MOMENT_SAMPLES = SAMPLE_RATE / 4; // anything shorter is an accidental tap
static const size_t PSRAM_RESERVE = 256 * 1024;         // left free for the rest of the app
static const uint64_t SD_RESERVE = 1024 * 1024;         // for file system overhead
static const int CHUNK_FRAMES = SAMPLE_RATE / 1000 * 16; // 16 ms
// Playback from the card goes through a ring in PSRAM that a reader task
// (core 1) keeps filled around the playhead, half a second per card read, so
// the audio task never waits on the card
static const size_t RING_SAMPLES = SAMPLE_RATE * 4;   // 4 s
static const size_t READ_BLOCK = SAMPLE_RATE / 2;     // per card read
static const size_t AHEAD_SAMPLES = SAMPLE_RATE * 2;  // kept loaded in the direction of travel
static const uint32_t STANDBY_AFTER_MS = 2000;        // idle time before the codec powers down
// Varispeed, per 16 ms chunk: holding a key multiplies or divides the speed by
// SPEED_STEP (so it keeps accelerating, like a tape reel), and on release it
// eases back to normal
// Settings (Settings > Varispeed, or the web interface): the top speed, the
// ramp, which picks a column below, and what letting go does: back to normal,
// or the speed stays (a tap brings it back then)
static volatile int maxSpeedSetting = 3;
static volatile int rampSetting = RAMP_NORMAL;
static volatile bool holdSetting = false;
static volatile bool returning = false;     // in hold mode, after a tap: gliding back to 1x
static volatile float speedAtPress = 1;     // where the speed was when the rocker went down
static volatile bool restoreSpeed = false;  // a tap: back to speedAtPress first, then the glide
static const float SPEED_STEP[RAMP_COUNT] = {1.02f, 1.04f, 1.08f};   // normal: 2x after ~0.3 s held, 3x after ~0.45 s
static const float SPEED_RETURN[RAMP_COUNT] = {0.92f, 0.85f, 0.75f}; // fraction of the distance to 1x left after each chunk
// Below this the speed stops shrinking by steps and slides straight through
// zero: the tape stops, then runs backwards (and on up to the top speed while held)
static const float SCRUB_SPEED = 0.25f;
static const float SCRUB_STEP[RAMP_COUNT] = {0.03f, 0.05f, 0.09f}; // per chunk: normal is 0.16 s from +0.25 to -0.25
// With the speed staying, a moment left running backwards waits this long at
// its start and then ends (playbackChunk); the count is the audio task's alone
static const int START_WAIT_CHUNKS = 3000 / 16;
static int waitedAtStart = 0;

// Play, delete and tag name their moment by its number, never by its place in
// the list: the place is found when the request is carried out, since the
// list may have shifted by then (a recording saved, another moment deleted)
enum CommandType : uint8_t {
    CMD_RECORD_START,
    CMD_RECORD_STOP,
    CMD_RECORD_CANCEL,
    CMD_PLAY,
    CMD_STOP_PLAYBACK,
    CMD_DELETE,
    CMD_SELF_TEST,
    CMD_SUSPEND,
    CMD_TAG,
    CMD_TAGS_ABOVE, // untag every moment whose slot is above arg
    CMD_FORMAT,
    CMD_GAIN,
    CMD_USB_MIC,
    CMD_RECHECK_CARD,
    CMD_NORMALIZE,
    CMD_DETECTOR, // arg 1: start, 0: stop
    CMD_DETECTOR_RECORD, // the same, for the recording of what it plays
    CMD_MERGE,  // arg: the series of a timelapse whose recordings are to be merged
    CMD_RESUME, // awake again: nothing to do but to look at what was put off for the sleep
};

struct Command {
    CommandType type;
    int arg;
    int arg2;
};

static QueueHandle_t commandQueue;
static volatile bool ready = false; // the audio task runs: without it nobody would take the requests

// The moment list is only modified by the audio task; the lock keeps readers on
// other tasks from seeing it half-updated
static SemaphoreHandle_t momentLock;
static Moment *moments = nullptr; // MAX_MOMENTS entries, in PSRAM
static volatile int momentTotal = 0;
static volatile uint32_t listVersion = 0;
static int nextMomentNumber = 1;

// Recording goes into a buffer sized for the longest moment that fits, which is
// then shrunk to the moment (in PSRAM) or written to the card and freed.
// At 96 kHz a minute is 11.5 MB, too much to keep reserved.
static int16_t *scratch = nullptr;
static volatile size_t scratchLength = 0; // samples taken in so far
// With a card in, the samples go straight onto it (see storage.h); the list
// waveform and gain then come from a running envelope of chunk peaks
static bool streamingRecord = false;
static Moment streamMoment;
static const size_t ENVELOPE_MAX = 450000; // entries (900 KB): one per 16 ms chunk up to 2 h, coarser beyond
static uint16_t *envelope = nullptr;
static size_t envelopeChunks = 1; // chunks per entry
static volatile size_t recordLimit = 0;
static time_t recordStartedAt = 0;
static uint16_t recordStartedMs = 0;

static volatile AudioState state = AUDIO_IDLE;
static volatile AudioNotice notice = AUDIO_NOTICE_NONE;
static volatile uint32_t noticeSince = 0;
static volatile int playingIndex = -1;
static volatile double playPos = 0; // in samples; fractional with varispeed
static volatile float speed = 1;
static volatile int speedDirection = 0;
static float volume = 1, volumeBefore = 1; // the lean's factor on the playing moment's level, this chunk's and the last one's
static volatile bool tiltOn = false, tiltUsed = false;
static TiltSettings tiltSettings; // read by the audio task a field at a time, written by the UI: bytes, so never half a value // the Settings button held: the speed follows the tilt
static volatile int formatResult = 0;
static volatile int gainSetting = GAIN_AUTO; // dB, or GAIN_AUTO
static volatile int gainNow = DEFAULT_AUTO_GAIN_DB; // what the codec is set to
static int agcQuietChunks = 0;
static int agcChanges = 0;

// Playback of moments on the SD card: the reader task owns the file and
// loads the ring; the window [winStart, winEnd) is what's loaded, in samples
// of the moment. The reader moves one end, then the other, so that the two
// read separately by the audio task always bound a loaded range.
// The audio task opens the file and hands it over in nextFile (under
// momentLock): looking a file up by name is what goes deepest into the card
// code, deeper still when the card doesn't answer and the driver reports it,
// and the audio task's stack has the room for that. The reader then only
// seeks and reads, well within its own.
static int16_t *ring = nullptr;                 // RING_SAMPLES, in PSRAM
static volatile size_t winStart = 0, winEnd = 0;
static volatile size_t fileEnd = 0;             // the moment's length, less if the file is shorter
static volatile int readerMoment = -1;          // the index the reader serves, -1 none
static volatile uint32_t readerSeq = 0;         // bumped on every start or stop
static File nextFile;                           // opened for the reader, not yet taken by it
static File playFile;
static TaskHandle_t readerTaskHandle = nullptr;
static SemaphoreHandle_t firstBlock;            // given by the reader once a new playback has sound
static SemaphoreHandle_t readerIdle;            // given by the reader once it has let go of a file
static volatile uint32_t underruns = 0;
static float stepBefore;                        // playbackChunk's glide

static es8311_handle_t codec = nullptr;

// Auto gain climbs through the codec's fine ADC volume (REG17, 0.5 dB per
// step), which the codec itself fades towards whatever is written, sample
// by sample. The ES8311 header calls the setting 0.25 dB per 4096 samples;
// measured on a tone, it's half that speed: about 3 dB per second at
// 96 kHz. A lull points that volume at the top and the gain glides up
// until a sound holds it. The coarse registers (analog preamp, digital
// gain) only move on an attack, instantly, with the fade switched off for
// that write. The firmware keeps an estimate of where the fade has got to.
static const uint8_t ADC_VOLUME_0DB = 0xBF;
static const es8311_fade_t FINE_FADE = ES8311_FADE_4096LRCK;
static const int FINE_FADE_SAMPLES = 8192;  // per 0.25 dB, as measured (2026-11-02, 1 kHz tone: 18.8 dB in 6.0 s)
static const int FINE_MAX_HALF_DB = 2 * 24; // the fine volume reaches 24 dB above the coarse gain
static volatile int coarseDb = 36;          // what the preamp and digital gain registers are set to
static int fineTargetHalfDb = 0;            // what the fine volume register is set to, in half-decibels above 0 dB
static float fineHalfDb = 0;                // where the codec's fade is now, by the firmware's reckoning

static void setFine(int halfDb, bool instant) {
    fineTargetHalfDb = constrain(halfDb, 0, FINE_MAX_HALF_DB);
    if (instant) fineHalfDb = fineTargetHalfDb;
    if (!codec) return;
    es8311_adc_volume_set(codec, ADC_VOLUME_0DB + fineTargetHalfDb);
    if (instant) { // the new value first, then off with the fade: the volume snaps to it, never to an old target
        es8311_microphone_fade(codec, ES8311_FADE_OFF);
        es8311_microphone_fade(codec, FINE_FADE);
    }
}
static int gainOf(int coarse, float fineHalf) { return coarse + (int)lroundf(fineHalf / 2); }
static SemaphoreHandle_t suspendDone;
// Codec powered and I2S streaming. Off while idle: the codec, mic and I2S DMA
// draw power, and the task would otherwise wake every 16 ms.
static volatile bool running = false;
static uint32_t idleSince = 0;
// After power-up the ADC gives ~70 ms of silence with a click, then settles
static const size_t SETTLE_SAMPLES = SAMPLE_RATE / 10;
static size_t settleLeft = 0; // samples still to drop from the start of a recording

static bool codecInit();
static bool recheckCard();

// Nearest gain the codec can do: 3 dB steps up to 30, then 6 dB steps
static int gainStepUp(int db) { return db < 30 ? db + 3 : db + 6; }
static int gainStepDown(int db) { return db > 30 ? db - 6 : db - 3; }

// The coarse gain: the analog preamp and the digital gain registers; the fine
// volume goes back to 0 dB at the same time
static void applyGain(int db) {
    db = constrain(db, MIN_GAIN_DB, MAX_GAIN_DB);
    int pga = min(db, 30) / 3;
    int scale = (db - pga * 3) / 6;
    setFine(0, true); // first, so that the moment between the writes is a dip, not a burst
    if (codec) {
        es8311_microphone_pga_set(codec, pga);
        es8311_microphone_gain_set(codec, (es8311_mic_gain_t)scale);
    }
    coarseDb = pga * 3 + scale * 6;
    gainNow = coarseDb;
}

// Per 16 ms chunk while recording with auto gain
static void autoGain(const int16_t *in, size_t frames, size_t skip) {
    int peak = 0;
    for (size_t i = skip; i < frames; i++) peak = max(peak, abs((int)in[2 * i]));
    // Where the codec's fade has got to by now
    float perChunk = 0.5f * frames / FINE_FADE_SAMPLES; // half-decibels per chunk
    if (fineHalfDb < fineTargetHalfDb) fineHalfDb = min((float)fineTargetHalfDb, fineHalfDb + perChunk);
    else if (fineHalfDb > fineTargetHalfDb) fineHalfDb = max((float)fineTargetHalfDb, fineHalfDb - perChunk);
    gainNow = gainOf(coarseDb, fineHalfDb);
    if (peak > AGC_LOUD && gainNow > MIN_GAIN_DB) {
        // Attack: at once, and any climb is over. Off the fine volume first, then the coarse registers
        int step = gainNow > 30 ? 6 : 3;
        int fine = (int)fineHalfDb; // rounded down: rather a touch more off than less
        if (fine >= 2 * step) setFine(fine - 2 * step, true);
        else applyGain(coarseDb + fine / 2 - step);
        gainNow = gainOf(coarseDb, fineHalfDb);
        agcQuietChunks = 0;
        agcChanges++;
    } else if (peak < AGC_QUIET) {
        if (++agcQuietChunks >= AGC_RELEASE_CHUNKS && gainNow < MAX_GAIN_DB) {
            // Release: point the fine volume at the top and let the codec glide there
            int top = min(FINE_MAX_HALF_DB, 2 * (MAX_GAIN_DB - coarseDb));
            if (fineTargetHalfDb < top) {
                setFine(top, false);
                Serial.printf("[agc] climbing from %d dB, about %d dB/s\n", gainNow, (SAMPLE_RATE_HZ + 2 * FINE_FADE_SAMPLES) / (4 * FINE_FADE_SAMPLES));
                agcChanges++;
            } else if (fineHalfDb >= top) {
                // The fine volume is used up: the coarse registers take it all over (rare) and the climb goes on
                applyGain(gainNow);
                setFine(min(FINE_MAX_HALF_DB, 2 * (MAX_GAIN_DB - coarseDb)), false);
            }
        }
    } else {
        // A sound, not a loud one: the climb holds where it is
        int here = (int)ceilf(fineHalfDb);
        if (fineTargetHalfDb > here) {
            setFine(here, false);
            Serial.printf("[agc] holding at %d dB\n", gainNow);
        }
        agcQuietChunks = 0;
    }
}

static void setNotice(AudioNotice what) {
    noticeSince = millis();
    notice = what;
}

// False when the codec doesn't answer: what it would deliver then is not a
// recording, so nothing is started
static bool audioWake() {
    if (running) return true;
    uint32_t start = millis();
    i2s_zero_dma_buffer(I2S_NUM_0);
    i2s_start(I2S_NUM_0);
    if (!codecInit() && !codecInit()) { // twice: one answer lost on the I2C bus should not cost a recording
        Serial.println("ES8311 codec init failed");
        i2s_stop(I2S_NUM_0);
        return false;
    }
    running = true;
    settleLeft = SETTLE_SAMPLES;
    Serial.printf("[audio] codec on in %lu ms\n", millis() - start);
    return true;
}

static void audioStandby() {
    if (!running) return;
    digitalWrite(PA_ENABLE_PIN, LOW);
    if (codec) es8311_power_down(codec);
    i2s_stop(I2S_NUM_0); // i2s_read() would now block, so the task waits on commands instead
    running = false;
    Serial.println("[audio] codec off");
}

static uint64_t samplesLeft() {
    if (momentTotal >= MAX_MOMENTS) return 0;
    size_t ramBytes = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    uint64_t ramSamples = ramBytes > PSRAM_RESERVE ? (ramBytes - PSRAM_RESERVE) / sizeof(int16_t) : 0;
    if (!storageAvailable()) return ramSamples;
    uint64_t freeBytes = storageFreeBytes();
    return freeBytes > SD_RESERVE ? (freeBytes - SD_RESERVE) / sizeof(int16_t) : 0;
}

// Room for one recording: it's buffered in PSRAM, and has to fit on the card too
static size_t recordableSamples() {
    if (storageAvailable()) return (size_t)min((uint64_t)MAX_RECORDING_SECONDS * SAMPLE_RATE, samplesLeft());
    size_t ramBytes = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    size_t ram = ramBytes > PSRAM_RESERVE ? (ramBytes - PSRAM_RESERVE) / sizeof(int16_t) : 0;
    return (size_t)min((uint64_t)ram, samplesLeft());
}

// The recording in hand is of the ultrasound mode, made of what it plays
static volatile bool detectorRecording = false;
static volatile int detectorGainSetting = GAIN_AUTO;
static bool recordingAutoGain() { return (detectorRecording ? (int)detectorGainSetting : (int)gainSetting) == GAIN_AUTO; }

static bool fileRefused = false; // by prepareRecording: there is a card, but it gave no file
static bool freshStart = false;  // a recording was set up since the audio task last looked

// Everything a recording needs, before a sample of it is taken: the room, the
// buffers and, with a card, the file and the task that writes it. Making the
// file takes the card tens of milliseconds, longer for the first of a day;
// done between two chunks of the recording, that much sound went missing.
// The number the next moment's name carries: one more than the highest of
// its kind. The kinds count apart: the ultrasonic moments, the timelapses,
// the recordings of one series that wait to be merged, and all the others.
// A moment of older firmware counts with the number it is named by.
enum MomentKind { KIND_MOMENT, KIND_ULTRASONIC, KIND_TIMELAPSE, KIND_PART, KIND_ANONYMOUS };
static MomentKind kindOf(const Moment &m) { return m.anonymous ? KIND_ANONYMOUS : m.timelapse ? KIND_TIMELAPSE : m.ultrasonic ? KIND_ULTRASONIC : m.series ? KIND_PART : KIND_MOMENT; }
static uint16_t nextCount(MomentKind kind, uint16_t series = 0) {
    int highest = 0;
    for (int i = 0; i < momentTotal; i++) {
        const Moment &m = moments[i];
        if (kindOf(m) != kind || (kind == KIND_PART && m.series != series)) continue;
        highest = max(highest, m.count || kind != KIND_MOMENT ? (int)m.count : m.number);
    }
    int most = kind == KIND_MOMENT || kind == KIND_PART || kind == KIND_ANONYMOUS ? 16383 : 8191; // what the file has room for
    return highest < most ? highest + 1 : 0;                           // past that, named by `number` again
}

// For the log: the name, and the caller adds the number the firmware knows it by
static const char *savedName(const Moment &moment) {
    static char name[32];
    momentName(moment, name, sizeof(name));
    return name;
}

static uint16_t recordSeries = 0; // the recording asked for is one of a timelapse (audio.h)

static bool prepareRecording(uint32_t seconds) {
    fileRefused = false;
    recordLimit = (size_t)min((uint64_t)seconds * SAMPLE_RATE, (uint64_t)recordableSamples());
    if (recordLimit < MIN_MOMENT_SAMPLES) {
        Serial.println("No room for another recording");
        return false;
    }
    streamingRecord = storageAvailable();
    streamMoment = {};
    if (!streamingRecord) {
        scratch = (int16_t *)ps_malloc(recordLimit * sizeof(int16_t));
        if (!scratch) Serial.println("Can't allocate the recording buffer");
        return scratch != nullptr;
    }
    size_t chunks = recordLimit / CHUNK_FRAMES + 1;
    envelopeChunks = (chunks + ENVELOPE_MAX - 1) / ENVELOPE_MAX;
    free(envelope);
    envelope = nullptr;
    // Moments held in memory can have left too little PSRAM for an envelope
    // this fine (a card put in after a start without one): a coarser one
    // gives a flatter list waveform for a short take, which beats no take
    while (!(envelope = (uint16_t *)ps_calloc(chunks / envelopeChunks + 1, sizeof(uint16_t))) && chunks / envelopeChunks > 4 * WAVEFORM_BINS) {
        envelopeChunks *= 2;
    }
    if (!envelope) {
        Serial.println("Can't allocate the recording envelope");
        streamingRecord = false;
        return false;
    }
    // The file takes its name from the time now. The exact start is known
    // with the first sample, and goes into the header when the recording ends.
    streamMoment.number = nextMomentNumber;
    streamMoment.sampleRate = SAMPLE_RATE;
    streamMoment.micGainDb = gainNow;
    streamMoment.micGainAuto = recordingAutoGain();
    streamMoment.ultrasonic = detectorRecording;
    streamMoment.series = detectorRecording ? 0 : recordSeries;
    // Anonymous mode: a plain file, which keeps neither its time nor its kind, so it has none here either.
    // The recordings of a timelapse are then left as they are: nothing says which belong together
    streamMoment.anonymous = storageAnonymous();
    if (streamMoment.anonymous) streamMoment.ultrasonic = streamMoment.series = 0;
    streamMoment.count = nextCount(kindOf(streamMoment), streamMoment.series);
    if (clockValid() && !streamMoment.anonymous) {
        timeval tv;
        gettimeofday(&tv, nullptr);
        streamMoment.recordedAt = tv.tv_sec;
        streamMoment.startMs = tv.tv_usec / 1000;
    }
    if (storageStreamBegin(streamMoment)) return true;
    Serial.println("Can't record onto the SD card");
    free(envelope);
    envelope = nullptr;
    streamingRecord = false;
    fileRefused = true;
    return false;
}

// The microphone went on delivering while the card made the file. That sound
// is dropped (it counts as settling time), so that the next chunk read is the
// present and the start time taken from it is right.
static void dropBacklog() {
    int16_t stale[256];
    size_t got, frames = 0;
    do {
        got = 0;
        i2s_read(I2S_NUM_0, stale, sizeof(stale), &got, 0);
        frames += got / 4;
    } while (got == sizeof(stale));
    settleLeft -= min(settleLeft, frames);
}

// False when there is no room, or nothing to record into
static bool setUpRecording(uint32_t seconds) {
    if (!prepareRecording(seconds)) {
        // A card that gives no file may have been taken out and put back,
        // which only asking it shows. Mounted afresh, it takes the recording
        // after all; if it is gone, memory does. Whatever stops the start,
        // the screen gets a line for it (unless the card being gone already
        // has one): the state has said "recording" for a moment by now.
        if (!fileRefused || !recheckCard() || !prepareRecording(seconds)) {
            if (notice == AUDIO_NOTICE_NONE) setNotice(AUDIO_NOTICE_NOT_SAVED);
            return false;
        }
    }
    agcQuietChunks = agcChanges = 0;
    recordStartedAt = 0; // set when the first sample arrives
    recordStartedMs = 0;
    return true;
}

static bool startRecording(uint32_t seconds) {
    if (fineTargetHalfDb > (int)ceilf(fineHalfDb)) setFine((int)ceilf(fineHalfDb), false); // a climb in progress holds
    if (!setUpRecording(seconds)) return false;
    dropBacklog();
    freshStart = true;
    Serial.printf("Recording started at %lu ms\n", millis());
    return true;
}

// Playback gain and list waveform
static void analyse(Moment &moment, const int16_t *samples) {
    size_t length = moment.length;
    int peak = 1;
    for (size_t i = 0; i < length; i++) peak = max(peak, abs((int)samples[i]));
    moment.gain = min(MAX_PLAYBACK_GAIN, 29000.0f / peak);
    for (int b = 0; b < WAVEFORM_BINS; b++) {
        size_t from = length * b / WAVEFORM_BINS, to = length * (b + 1) / WAVEFORM_BINS;
        int binPeak = 0;
        for (size_t i = from; i < to; i++) binPeak = max(binPeak, abs((int)samples[i]));
        // sqrt keeps quiet passages visible next to loud ones
        moment.waveform[b] = (uint8_t)(255 * sqrtf((float)binPeak / peak));
    }
}

// The loudest sample of the recording just streamed to the card, and which
// moment that was: normalizing it right away needs no reading for the peak
static int envelopePeak = 0, envelopeMoment = 0;

// Playback gain and list waveform from the envelope of a streamed recording
static void analyseEnvelope(Moment &moment, size_t samples) {
    size_t used = max((size_t)1, (samples / CHUNK_FRAMES + envelopeChunks - 1) / envelopeChunks);
    int peak = 1;
    for (size_t i = 0; i < used; i++) peak = max(peak, (int)envelope[i]);
    envelopePeak = peak;
    moment.gain = min(MAX_PLAYBACK_GAIN, 29000.0f / peak);
    for (int b = 0; b < WAVEFORM_BINS; b++) {
        size_t from = used * b / WAVEFORM_BINS, to = max(from + 1, used * (b + 1) / WAVEFORM_BINS);
        int binPeak = 0;
        for (size_t i = from; i < to && i < used; i++) binPeak = max(binPeak, (int)envelope[i]);
        moment.waveform[b] = (uint8_t)(255 * sqrtf((float)binPeak / peak));
    }
}

// Playback gain and list waveform of a moment on the card that has none yet:
// a recording that was cut off, found again when the card was read. A short
// one is read whole. Of a long one, a stretch at the start of each waveform
// column, for as long as FILE_ANALYSIS_MS lasts; the columns that time
// doesn't reach are drawn flat, at the level of the others. The gain is only
// raised when every sample was seen, since a peak that wasn't would clip.
// False when nothing could be read.
static const size_t FILE_ANALYSIS_STRETCH = 8192; // samples
static const uint32_t FILE_ANALYSIS_MS = 1500;    // per file: this runs at start-up, before the first screen

static bool analyseFile(Moment &moment) {
    int16_t *stretch = (int16_t *)ps_malloc(FILE_ANALYSIS_STRETCH * sizeof(int16_t));
    File f = storageOpenMoment(moment);
    uint16_t peaks[WAVEFORM_BINS] = {};
    int peak = 1, bins = 0;
    bool whole = true;
    uint32_t start = millis();
    while (stretch && f && bins < WAVEFORM_BINS && millis() - start < FILE_ANALYSIS_MS) {
        size_t from = (uint64_t)moment.length * bins / WAVEFORM_BINS, to = (uint64_t)moment.length * (bins + 1) / WAVEFORM_BINS;
        size_t n = min(to - from, FILE_ANALYSIS_STRETCH);
        if (!f.seek(moment.dataOffset + from * sizeof(int16_t))) break;
        n = f.read((uint8_t *)stretch, n * sizeof(int16_t)) / sizeof(int16_t);
        if (n < to - from) whole = false;
        int binPeak = 0;
        for (size_t i = 0; i < n; i++) binPeak = max(binPeak, abs((int)stretch[i]));
        peaks[bins++] = binPeak;
        peak = max(peak, binPeak);
    }
    if (f) f.close();
    free(stretch);
    if (bins == 0) return false;
    moment.gain = whole && bins == WAVEFORM_BINS ? min(MAX_PLAYBACK_GAIN, 29000.0f / peak) : 1;
    uint32_t sum = 0;
    for (int b = 0; b < bins; b++) sum += peaks[b];
    for (int b = bins; b < WAVEFORM_BINS; b++) peaks[b] = sum / bins;
    for (int b = 0; b < WAVEFORM_BINS; b++) moment.waveform[b] = (uint8_t)(255 * sqrtf((float)peaks[b] / peak));
    return true;
}

// The card's moments into the list, behind those held in memory: at start-up,
// and again when a card has been mounted afresh or has gone
static void loadCardMoments() {
    xSemaphoreTake(momentLock, portMAX_DELAY);
    int kept = 0;
    for (int i = 0; i < momentTotal; i++) {
        if (moments[i].samples) moments[kept++] = moments[i];
    }
    momentTotal = kept;
    listVersion++;
    xSemaphoreGive(momentLock);

    // Read in behind the end of the list, where no other task looks: with
    // hundreds of files on the card this takes seconds
    Moment *fresh = moments + kept;
    int loaded = storageLoadMoments(fresh, MAX_MOMENTS - kept);
    for (int i = 0; i < loaded; i++) {
        if (fresh[i].gain != 0) continue;
        // A recording that was cut off: what a finished one gets at its end is worked out now, and kept in its file
        if (analyseFile(fresh[i])) storageUpdateMoment(fresh[i]);
        else fresh[i].gain = 1; // plays as it was recorded; the next start tries again
    }

    xSemaphoreTake(momentLock, portMAX_DELAY);
    momentTotal = kept + loaded;
    auto newestFirst = [](const void *a, const void *b) { return ((const Moment *)b)->number - ((const Moment *)a)->number; };
    qsort(moments, momentTotal, sizeof(Moment), newestFirst);
    // Files numbered by a firmware that didn't see the others (a different
    // sample rate, once) can share a number; the later ones get new ones,
    // written into their files so the numbers stay put from then on
    int highest = momentTotal > 0 ? moments[0].number : 0;
    int previousOriginal = highest; // the number the entry before had on the card
    bool renumbered = false;
    for (int i = 1; i < momentTotal; i++) {
        int original = moments[i].number;
        if (original == previousOriginal) {
            Serial.printf("Moment %d twice on the card: %s/%s becomes Moment %d\n", moments[i].number, moments[i].folder, moments[i].fileName, highest + 1);
            moments[i].number = ++highest;
            if (!moments[i].samples && !storageUpdateMoment(moments[i])) Serial.println("  (couldn't write the new number to the card)");
            renumbered = true;
        }
        previousOriginal = original;
    }
    if (renumbered) qsort(moments, momentTotal, sizeof(Moment), newestFirst);
    // Ultrasonic moments and timelapses count among their own kind. Those
    // that older firmware named by the common number get their place in that
    // count now, the oldest first, written into their files
    for (int kind = 0; kind < 2; kind++) {
        auto ofKind = [&](const Moment &m) { return kind ? m.timelapse != 0 : m.ultrasonic && !m.timelapse; };
        int top = 0;
        for (int i = 0; i < momentTotal; i++) {
            if (ofKind(moments[i]) && moments[i].count > top) top = moments[i].count;
        }
        for (int i = momentTotal - 1; i >= 0 && top < 8191; i--) {
            if (!ofKind(moments[i]) || moments[i].count) continue;
            moments[i].count = ++top;
            char name[32];
            momentName(moments[i], name, sizeof(name));
            Serial.printf("%s/%s is %s now\n", moments[i].folder, moments[i].fileName, name);
            if (!moments[i].samples && !storageUpdateMoment(moments[i])) Serial.println("  (couldn't write that to the card)");
        }
    }
    if (momentTotal > 0) nextMomentNumber = max(nextMomentNumber, moments[0].number + 1);
    listVersion++;
    xSemaphoreGive(momentLock);
}

static void stopPlayback();
static void speakerStart();
static void speakerStop();

// Asks the card whether it is still there, or has come (storageRecheck).
// When that has changed the list is read again, and this is true.
static bool recheckCard() {
    bool had = storageAvailable();
    if (state == AUDIO_PLAYING) stopPlayback(); // the reader lets go of its file before the card is started again
    if (!storageRecheck()) return false;
    loadCardMoments();
    if (had && !storageAvailable()) {
        Serial.println("[audio] the SD card is gone, and its moments are off the list");
        setNotice(AUDIO_NOTICE_NO_CARD);
    } else if (storageAvailable() && notice == AUDIO_NOTICE_NO_CARD) {
        setNotice(AUDIO_NOTICE_NONE); // a card is there again
    }
    return true;
}

static volatile bool autoNormalize = false; // every new recording is normalized once it is saved (Settings; off unless turned on)
static void normalizeAdd(int number, bool first = false);

static bool cancelWanted = false; // discard what was recorded

static void finishRecording() {
    size_t length = scratchLength;
    if (cancelWanted) length = 0; // too short to keep, below
    if (streamingRecord) {
        state = AUDIO_SAVING;
        uint32_t start = millis();
        Moment moment = streamMoment;
        moment.micGainDb = gainNow;
        moment.micGainAuto = recordingAutoGain();
        analyseEnvelope(moment, length);
        bool ok = storageStreamEnd(moment); // sets length and dataOffset; false when nothing of it is on the card
        bool cardFailed = storageStreamFailed();
        free(envelope);
        envelope = nullptr;
        streamingRecord = false;
        if (!ok || moment.length < MIN_MOMENT_SAMPLES || cancelWanted) {
            if (ok) storageDeleteMoment(moment);
            state = AUDIO_IDLE;
            if (cancelWanted) {
                Serial.println("Recording cancelled");
            } else if (!cardFailed) {
                Serial.println("Recording too short, discarded");
            } else {
                Serial.println("Recording lost: the SD card didn't take it");
                setNotice(AUDIO_NOTICE_NOT_SAVED);
            }
        } else {
            nextMomentNumber = moment.number + 1;
            xSemaphoreTake(momentLock, portMAX_DELAY);
            memmove(&moments[1], &moments[0], momentTotal * sizeof(Moment));
            moments[0] = moment;
            momentTotal++;
            listVersion++;
            xSemaphoreGive(momentLock);
            state = AUDIO_IDLE;
            Serial.printf("Saved %s (%d) to SD card as %s/%s in %lu ms: %.2f s, playback gain %.1fx, mic gain %d dB%s, %u KB RAM free\n",
                          savedName(moment), moment.number, moment.folder, moment.fileName, millis() - start, (float)moment.length / SAMPLE_RATE,
                          moment.gain, gainNow, recordingAutoGain() ? (agcChanges ? " (auto, adjusted)" : " (auto)") : "",
                          (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
            if (cardFailed) {
                Serial.println("[audio] the SD card stopped taking the recording: it ends there, and what was written is kept");
                setNotice(AUDIO_NOTICE_CARD_FAILED);
            } else if (autoNormalize) {
                envelopeMoment = moment.number;
                normalizeAdd(moment.number);
            }
        }
        // A card that failed may be full, or out of its slot: asked now, so
        // that the list never shows a card that doesn't answer
        if (cardFailed) recheckCard();
        return;
    }
    if (length < MIN_MOMENT_SAMPLES) {
        free(scratch);
        scratch = nullptr;
        state = AUDIO_IDLE;
        Serial.println("Recording too short, discarded");
        return;
    }
    Moment moment = {};
    moment.number = nextMomentNumber++;
    moment.sampleRate = SAMPLE_RATE;
    moment.recordedAt = recordStartedAt;
    moment.startMs = recordStartedMs;
    moment.length = length;
    moment.micGainDb = gainNow;
    moment.micGainAuto = recordingAutoGain();
    moment.ultrasonic = detectorRecording;
    if (storageAnonymous()) {
        moment.anonymous = 1;
        moment.recordedAt = moment.startMs = moment.ultrasonic = 0;
    }
    moment.count = nextCount(kindOf(moment));
    if (autoNormalize) { // still in memory: scaled before it is saved anywhere
        int peak = 0;
        for (size_t i = 0; i < length; i++) peak = max(peak, abs((int)scratch[i]));
        if (peak > 0 && peak * 100 < NORMALIZE_PEAK * 99) {
            float factor = min((float)NORMALIZE_PEAK / peak, NORMALIZE_MAX_BOOST);
            for (size_t i = 0; i < length; i++) scratch[i] = (int16_t)constrain(lroundf(scratch[i] * factor), -32768L, 32767L);
        }
        moment.normalized = 1;
    }
    analyse(moment, scratch);

    // On the card if possible, else (no card, or the write failed) in PSRAM
    state = AUDIO_SAVING;
    uint32_t start = millis();
    bool onCard = storageAvailable() && storageSaveMoment(moment, scratch); // sets moment.fileName
    if (onCard) {
        free(scratch);
    } else {
        // Shrinking in place, so no second copy is needed
        moment.samples = (int16_t *)heap_caps_realloc(scratch, length * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!moment.samples) moment.samples = scratch;
    }
    scratch = nullptr;

    xSemaphoreTake(momentLock, portMAX_DELAY);
    memmove(&moments[1], &moments[0], momentTotal * sizeof(Moment));
    moments[0] = moment;
    momentTotal++;
    listVersion++;
    xSemaphoreGive(momentLock);
    // The card was found gone when this recording started, and the screen
    // was held still since: the line that says so counts its seconds from
    // now, when the list comes back and it can be read
    if (!onCard && notice == AUDIO_NOTICE_NO_CARD) setNotice(AUDIO_NOTICE_NO_CARD);
    state = AUDIO_IDLE;
    Serial.printf("Saved %s (%d) %s%s%s%s in %lu ms: %.2f s, playback gain %.1fx, mic gain %d dB%s\n",
                  savedName(moment), moment.number, onCard ? "to SD card as " : "in memory", onCard ? moment.folder : "", onCard ? "/" : "",
                  moment.fileName, millis() - start,
                  (float)length / SAMPLE_RATE, moment.gain, gainNow,
                  recordingAutoGain() ? (agcChanges ? " (auto, adjusted)" : " (auto)") : "");
}

// A chunk's left channel into the recording; returns how much of it there was room for
static size_t takeSamples(const int16_t *stereo, size_t frames) {
    size_t n = min(frames, recordLimit - scratchLength);
    if (scratchLength == 0 && n > 0 && clockValid()) {
        // The chunk just read ends about now; its first kept sample came earlier
        timeval tv;
        gettimeofday(&tv, nullptr);
        int64_t us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec - (int64_t)frames * 1000000 / SAMPLE_RATE;
        recordStartedAt = us / 1000000;
        recordStartedMs = us / 1000 % 1000;
        if (streamMoment.recordedAt) { // a file on the card, named by the clock a moment ago: it gets the exact time at its end
            streamMoment.recordedAt = recordStartedAt;
            streamMoment.startMs = recordStartedMs;
        }
    }
    if (streamingRecord) {
        static int16_t mono[CHUNK_FRAMES];
        int chunkPeak = 0;
        for (size_t i = 0; i < n; i++) {
            mono[i] = stereo[2 * i]; // ES8311 ADC is on the left slot
            chunkPeak = max(chunkPeak, abs((int)mono[i]));
        }
        storageStreamWrite(mono, n);
        size_t entry = scratchLength / CHUNK_FRAMES / envelopeChunks;
        envelope[entry] = max(envelope[entry], (uint16_t)chunkPeak);
    } else {
        for (size_t i = 0; i < n; i++) {
            scratch[scratchLength + i] = stereo[2 * i]; // ES8311 ADC is on the left slot
        }
    }
    scratchLength += n;
    return n;
}

static void startPlayback(int index) {
    if (index < 0 || index >= momentTotal) return;
    playPos = 0;
    speed = 1;
    stepBefore = (float)(moments[index].sampleRate ? moments[index].sampleRate : SAMPLE_RATE) / SAMPLE_RATE;
    speedDirection = 0;
    tiltOn = false;
    volume = volumeBefore = 1;
    motionRun(true); // awake for the whole playback: by the time the button is held it knows which way is down
    returning = false;
    restoreSpeed = false;
    waitedAtStart = 0;
    underruns = 0;
    fileEnd = moments[index].length;
    if (!moments[index].samples) {
        int number = moments[index].number;
        File file = readerTaskHandle ? storageOpenMoment(moments[index]) : File();
        if (!file) {
            Serial.printf("Can't open Moment %d on the SD card\n", number);
            recheckCard(); // taken out and put back, perhaps: the list is read again then
            return;
        }
        // The reader takes the file, resets the window and loads the first half second; wait for it
        xSemaphoreTake(firstBlock, 0);
        xSemaphoreTake(momentLock, portMAX_DELAY);
        nextFile = file;
        file = File();
        xSemaphoreGive(momentLock);
        readerMoment = index;
        readerSeq++;
        xTaskNotifyGive(readerTaskHandle);
        if (xSemaphoreTake(firstBlock, pdMS_TO_TICKS(400)) != pdTRUE) {
            Serial.printf("Can't read Moment %d from the SD card\n", number);
            stopPlayback(); // the reader lets go of the file
            recheckCard();
            return;
        }
    }
    playingIndex = index;
    speakerStart();
    digitalWrite(PA_ENABLE_PIN, HIGH);
    state = AUDIO_PLAYING;
    Serial.printf("Playing Moment %d\n", moments[index].number);
}

static void stopPlayback() {
    digitalWrite(PA_ENABLE_PIN, LOW);
    if (state == AUDIO_PLAYING) speakerStop();
    tiltOn = false;
    motionRun(false);
    if (underruns) Serial.printf("[play] %lu chunks waited on the card\n", (unsigned long)underruns);
    bool onCard = readerMoment >= 0;
    if (readerTaskHandle) { // without the reader nothing plays from the card, and there is nobody to tell
        xSemaphoreTake(readerIdle, 0);
        readerMoment = -1;
        readerSeq++;
        xTaskNotifyGive(readerTaskHandle);
        if (onCard && xSemaphoreTake(readerIdle, pdMS_TO_TICKS(600)) != pdTRUE) {
            Serial.println("[play] the reader didn't let go of the file"); // a block read takes tens of ms; this shouldn't happen
        }
    }
    playingIndex = -1;
    state = AUDIO_IDLE;
}

static void deleteMoment(int index) {
    if (index < 0 || index >= momentTotal) return;
    if (playingIndex == index) stopPlayback();
    int number = moments[index].number;
    char name[32];
    momentName(moments[index], name, sizeof(name));
    if (moments[index].samples) {
        free(moments[index].samples);
    } else if (!storageDeleteMoment(moments[index])) {
        // The file is still there, or the card no longer answers: the moment
        // is not gone either way, and the list must not say that it is
        Serial.printf("Couldn't delete Moment %d from the SD card\n", number);
        recheckCard();
        return;
    }

    xSemaphoreTake(momentLock, portMAX_DELAY);
    memmove(&moments[index], &moments[index + 1], (momentTotal - index - 1) * sizeof(Moment));
    momentTotal--;
    if (playingIndex > index) playingIndex--;
    if (readerMoment > index) readerMoment--; // the reader has its own copy of the moment; only the index moves
    listVersion++;
    xSemaphoreGive(momentLock);
    Serial.printf("Deleted %s (%d)\n", name, number);
}

static void tagMoment(int index, int tag) {
    if (index < 0 || index >= momentTotal || tag < 0 || tag > CATEGORY_MAX) return;
    if (moments[index].anonymous) return; // a tag would have to go into the file or its name
    xSemaphoreTake(momentLock, portMAX_DELAY);
    moments[index].tag = tag;
    listVersion++;
    xSemaphoreGive(momentLock);
    if (!moments[index].samples) {
        Moment updated = moments[index];
        if (!storageUpdateMoment(updated)) {
            Serial.printf("Couldn't save the tag of Moment %d to the SD card\n", moments[index].number);
            recheckCard(); // if the card was changed, the list is read again and shows what its files say
        } else if (strcmp(updated.fileName, moments[index].fileName) != 0) {
            xSemaphoreTake(momentLock, portMAX_DELAY);
            strlcpy(moments[index].fileName, updated.fileName, sizeof(moments[index].fileName));
            listVersion++;
            xSemaphoreGive(momentLock);
        }
    }
}

// The card's moments go with it; those held in memory stay
static void formatCard() {
    if (state == AUDIO_PLAYING) stopPlayback();
    state = AUDIO_FORMATTING;
    bool ok = storageFormat();
    if (storageAvailable() && notice == AUDIO_NOTICE_NO_CARD) setNotice(AUDIO_NOTICE_NONE); // a card is there again
    xSemaphoreTake(momentLock, portMAX_DELAY);
    int kept = 0;
    for (int i = 0; i < momentTotal; i++) {
        if (moments[i].samples) moments[kept++] = moments[i];
    }
    momentTotal = kept;
    listVersion++;
    xSemaphoreGive(momentLock);
    formatResult = ok ? 1 : -1;
    state = AUDIO_IDLE;
}

// Self-test: 0.5 s of silence, then 1 s of a 1 kHz tone through the speaker,
// measuring the mic input during each phase. A working speaker + mic shows a
// clearly higher level during the tone.
static const size_t TEST_QUIET_FRAMES = SAMPLE_RATE / 2;
static const size_t TEST_TONE_FRAMES = SAMPLE_RATE;
static size_t testFrame = 0;
static int testPeak = 0;
static double testSumSq = 0;

static void printTestLevel(const char *label, size_t frames) {
    Serial.printf("  %s: peak %d, rms %.0f\n", label, testPeak, sqrt(testSumSq / frames));
    testPeak = 0;
    testSumSq = 0;
}

static volatile bool eqWanted = false, eqStop = false; // builds with -DSPEAKER_EQ_TEST: the speaker EQ comparison (audio.h)
static volatile int eqChoice = 0;
#ifdef SPEAKER_EQ_TEST
extern "C" const uint8_t eqClipStart[], eqClipEnd[];
static float eqScale = 1;
static bool eqRestart = false;
#endif
static bool eqTesting = false;
static volatile bool sweepWanted = false; // the next self-test is the speaker sweep (audio.h)
static bool sweeping = false;

static void startSelfTest() {
    testFrame = 0;
    testPeak = 0;
    testSumSq = 0;
    digitalWrite(PA_ENABLE_PIN, HIGH);
    state = AUDIO_SELF_TEST;
    sweeping = sweepWanted;
    sweepWanted = false;
#ifdef SPEAKER_EQ_TEST
    eqTesting = eqWanted;
    eqWanted = eqStop = false;
    if (eqTesting) {
        int peak = 1;
        for (const int16_t *v = (const int16_t *)eqClipStart; v < (const int16_t *)eqClipEnd; v++) peak = max(peak, abs((int)*v));
        eqScale = 0.94f * 32767 / peak;
        speakerStart();
        eqRestart = true;
        Serial.println("Speaker EQ comparison: playing");
        return;
    }
#endif
    if (sweeping) Serial.printf("Speaker sweep: 1 s of silence, %d Hz to %d Hz in %d s, 1 s of silence\n", SWEEP_LOW_HZ, SWEEP_HIGH_HZ, SWEEP_SECONDS);
    else Serial.println("Self-test: measuring silence, then a 1 kHz tone...");
}

// The speaker sweep (audio.h), in the self-test's state. The exact phase is worked out every 64
// samples, in double precision; between those it goes on in single, which is fast enough and
// stays within a ten-thousandth of a radian
static const size_t SWEEP_LEAD = SAMPLE_RATE, SWEEP_FRAMES = (size_t)SWEEP_SECONDS * SAMPLE_RATE, SWEEP_FADE = SAMPLE_RATE / 100;
static void sweepChunk(int16_t *out, size_t frames) {
    const double octaves = log((double)SWEEP_HIGH_HZ / SWEEP_LOW_HZ), scale = 2 * M_PI * SWEEP_LOW_HZ * SWEEP_SECONDS / octaves;
    float phase = 0, step = 0, more = 0, grow = 1; // the phase, its step a sample, and how much that step grows a sample
    for (size_t i = 0; i < frames; i++) {
        size_t frame = testFrame + i;
        int16_t sample = 0;
        if (frame >= SWEEP_LEAD && frame < SWEEP_LEAD + SWEEP_FRAMES) {
            size_t at = frame - SWEEP_LEAD;
            if (i == 0 || at % 64 == 0) {
                double t = (double)at / SAMPLE_RATE, e = exp(t * octaves / SWEEP_SECONDS);
                phase = (float)fmod(scale * (e - 1), 2 * M_PI);
                step = (float)(2 * M_PI * SWEEP_LOW_HZ * e / SAMPLE_RATE);
                grow = (float)exp(octaves / SWEEP_SECONDS / SAMPLE_RATE);
                more = (float)(2 * M_PI * SWEEP_LOW_HZ * e / SAMPLE_RATE * expm1(octaves / SWEEP_SECONDS / SAMPLE_RATE));
            }
            float fade = min(1.0f, (float)min(at, SWEEP_FRAMES - 1 - at) / SWEEP_FADE);
            sample = (int16_t)lrintf(SWEEP_PEAK * fade * sinf(phase));
            // The phase after one sample: the step is the frequency now, and half its growth over that sample.
            // The growth is kept apart from the step: it is too small a part of it for single precision
            phase += step + more / 2;
            if (phase >= 2 * (float)M_PI) phase -= 2 * (float)M_PI;
            step += more;
            more *= grow;
        }
        out[2 * i] = out[2 * i + 1] = sample;
    }
    size_t written;
    i2s_write(I2S_NUM_0, out, frames * 4, &written, portMAX_DELAY);
    testFrame += frames;
    if (testFrame >= SWEEP_LEAD + SWEEP_FRAMES + SWEEP_LEAD) {
        digitalWrite(PA_ENABLE_PIN, LOW);
        sweeping = false;
        state = AUDIO_IDLE;
        Serial.println("Speaker sweep: done");
    }
}

// builds with -DSPEAKER_EQ_TEST: the speaker EQ comparison (audio.h)
#ifdef SPEAKER_EQ_TEST
static void speakerUse(int choice);
static void speakerForget();
static void speakerProcess(int16_t *out, size_t frames);
static const char *eqTestName(int choice);
// The clip, raised to just under full scale as a normalized moment is, through the same code a moment plays
// through, in the mode chosen. Once a second it prints how loud the mic hears it
static void eqChunk(const int16_t *in, int16_t *out, size_t frames) {
    const int16_t *clip = (const int16_t *)eqClipStart;
    size_t clipSamples = (eqClipEnd - eqClipStart) / 2;
    static double heard = 0;
    static size_t heardFrames = 0;
    static int heardChoice = -1;
    int choice = eqChoice;
    if (eqRestart) speakerForget();
    eqRestart = false;
    speakerUse(choice);
    if (choice != heardChoice) heard = heardFrames = 0;
    heardChoice = choice;
    for (size_t i = 0; i < frames; i++) {
        size_t frame = testFrame + i, at = (frame / 2) % clipSamples;
        float v = clip[at]; // the clip is at 48 kHz: every second sample out lies between two of its own
        if (frame & 1) v = (v + clip[(at + 1) % clipSamples]) / 2;
        out[2 * i] = out[2 * i + 1] = (int16_t)(v * eqScale);
        heard += (double)in[2 * i] * in[2 * i];
    }
    heardFrames += frames;
    if (heardFrames >= (size_t)SAMPLE_RATE) {
        Serial.printf("[eqtest] %s: the mic hears %.1f dBFS\n", eqTestName(choice), 10 * log10(heard / heardFrames / (32768.0 * 32768.0) + 1e-12));
        heard = heardFrames = 0;
    }
    speakerProcess(out, frames);
    size_t written;
    i2s_write(I2S_NUM_0, out, frames * 4, &written, portMAX_DELAY);
    testFrame += frames;
    if (eqStop) {
        digitalWrite(PA_ENABLE_PIN, LOW);
        speakerStop();
        eqTesting = eqStop = false;
        state = AUDIO_IDLE;
    }
}
#endif
static void selfTestChunk(const int16_t *in, int16_t *out, size_t frames) {
#ifdef SPEAKER_EQ_TEST
    if (eqTesting) {
        eqChunk(in, out, frames);
        return;
    }
#endif
    if (sweeping) {
        sweepChunk(out, frames);
        return;
    }
    for (size_t i = 0; i < frames; i++) {
        size_t frame = testFrame + i;
        if (frame == TEST_QUIET_FRAMES) printTestLevel("silence", TEST_QUIET_FRAMES);
        int s = in[2 * i];
        testPeak = max(testPeak, abs(s));
        testSumSq += (double)s * s;
        int16_t tone = frame < TEST_QUIET_FRAMES ? 0 : (int16_t)(8000 * sin(2 * M_PI * 1000 * frame / SAMPLE_RATE));
        out[2 * i] = out[2 * i + 1] = tone;
    }
    size_t written;
    i2s_write(I2S_NUM_0, out, frames * 4, &written, portMAX_DELAY);
    testFrame += frames;
    if (testFrame >= TEST_QUIET_FRAMES + TEST_TONE_FRAMES) {
        printTestLevel("tone   ", TEST_TONE_FRAMES);
        digitalWrite(PA_ENABLE_PIN, LOW);
        state = AUDIO_IDLE;
    }
}

// Ultrasound (detector.h). It has a gain setting of its own. With auto gain
// the detector evens out what is heard, from the ultrasound alone, so that
// speech nearby doesn't turn the bats down. The codec stays at this gain,
// and is only turned down while any sound at all comes near clipping, which
// would itself make ultrasound that isn't there.
static const int DETECTOR_GAIN_DB = 42;
static int detectorQuietChunks = 0, detectorStepLeft = 0; // chunks; the second until a change of gain has passed
static const int DETECTOR_STEP_CHUNKS = 5;
static Detector *detector = nullptr;
static int16_t *detectorRing = nullptr;
static float *detectorKernel = nullptr;
static int detectorGainBefore = 0;
static volatile int detectorMode = DETECT_HETERODYNE, detectorKHz = DETECT_KHZ_DEFAULT, detectorSlower = DETECT_SLOWER_DEFAULT;
static volatile bool detectorIgnore = false;
static uint32_t detectorChunks = 0, detectorMaxUs = 0, detectorLate = 0;
static uint64_t detectorSumUs = 0;

static void releaseDetector() {
    free(detector);
    free(detectorRing);
    free(detectorKernel);
    detector = nullptr;
    detectorRing = nullptr;
    detectorKernel = nullptr;
}

static void startDetector() {
    detector = (Detector *)heap_caps_malloc(sizeof(Detector), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!detector) detector = (Detector *)ps_malloc(sizeof(Detector));
    detectorRing = (int16_t *)ps_malloc(DETECT_RING * sizeof(int16_t));
    detectorKernel = (float *)ps_malloc(Detector::TAPS * Detector::SLOWEST * sizeof(float));
    if (!detector || !detectorRing || !detectorKernel) {
        Serial.println("[detector] no memory for it");
        releaseDetector();
        return;
    }
    detector->begin(SAMPLE_RATE, detectorRing, detectorKernel);
    detectorGainBefore = gainNow;
    detector->autoGain = detectorGainSetting == GAIN_AUTO;
    applyGain(detector->autoGain ? DETECTOR_GAIN_DB : (int)detectorGainSetting);
    detectorQuietChunks = detectorStepLeft = 0;
    settleLeft = max(settleLeft, SETTLE_SAMPLES);
    dropBacklog();
    detectorChunks = detectorMaxUs = detectorLate = 0;
    detectorSumUs = 0;
    // One chunk of silence ahead of the sound, so that a chunk that comes a
    // little late finds the speaker's buffers not yet empty
    static const int16_t silence[256] = {};
    for (size_t left = CHUNK_FRAMES * 4, written; left > 0; left -= written) {
        written = 0;
        i2s_write(I2S_NUM_0, silence, min(left, sizeof(silence)), &written, pdMS_TO_TICKS(50));
        if (!written) break;
    }
#ifndef DETECTOR_SILENT // a test build: everything runs but the speaker's amplifier
    digitalWrite(PA_ENABLE_PIN, HIGH);
#endif
    state = AUDIO_DETECTOR;
    Serial.printf("[detector] listening at %d dB%s\n", gainNow, detector->autoGain ? " (auto)" : "");
}

// Room, buffers and file are made while the listening goes on: the codec's
// buffers hold the sound of the tens of milliseconds it takes
static void startDetectorRecording() {
    if (detectorRecording) return;
    setNotice(AUDIO_NOTICE_NONE);
    scratchLength = 0;
    detectorRecording = true;
    if (setUpRecording(MAX_RECORDING_SECONDS)) Serial.println("[detector] recording");
    else detectorRecording = false;
}

static void finishDetectorRecording() {
    if (!detectorRecording) return;
    finishRecording();
    detectorRecording = false;
    state = AUDIO_DETECTOR; // it listens on, until it is stopped for itself
}

static void stopDetector() {
    finishDetectorRecording();
    digitalWrite(PA_ENABLE_PIN, LOW);
    Serial.printf("[detector] stopped: %lu chunks, %lu us each, %lu at most, %lu over time; %lu pieces caught, level %.1f, quiet %.1f\n",
                  (unsigned long)detectorChunks, (unsigned long)(detectorSumUs / max(detectorChunks, (uint32_t)1)),
                  (unsigned long)detectorMaxUs, (unsigned long)detectorLate, (unsigned long)detector->caught, detector->level, detector->quiet);
    releaseDetector();
    i2s_zero_dma_buffer(I2S_NUM_0); // nothing of it at the start of a playback that follows
    applyGain(detectorGainBefore);
    state = AUDIO_IDLE;
}

static void detectorCodecGain(const int16_t *in, size_t frames) {
    if (detectorStepLeft > 0) {
        detectorStepLeft--;
        return;
    }
    int peak = 0, gain = gainNow;
    for (size_t i = 0; i < frames; i++) peak = max(peak, abs((int)in[2 * i]));
    detectorQuietChunks = peak < AGC_QUIET ? detectorQuietChunks + 1 : 0;
    if (peak > AGC_LOUD && gain > MIN_GAIN_DB) gain = gainStepDown(gain);
    else if (detectorQuietChunks >= AGC_RELEASE_CHUNKS && gain < DETECTOR_GAIN_DB) gain = gainStepUp(gain);
    if (gain == gainNow) return;
    applyGain(gain);
    detectorQuietChunks = 0;
    detectorStepLeft = DETECTOR_STEP_CHUNKS;
    Serial.printf("[detector] gain %d dB\n", gainNow);
}

static void detectorChunk(const int16_t *in, int16_t *out, size_t frames, size_t skip) {
    if (skip) { // the codec still settles
        memset(out, 0, frames * 4);
    } else {
        uint32_t start = micros();
        if (detector->autoGain) detectorCodecGain(in, frames);
        // The step of the codec's gain is a click, which is nothing to catch
        detector->process(in, out, frames, detectorMode, detectorKHz * 1000.0f, DETECT_SLOWER[detectorSlower], detectorIgnore || detectorStepLeft > 0);
        uint32_t took = micros() - start;
        detectorChunks++;
        detectorSumUs += took;
        detectorMaxUs = max(detectorMaxUs, took);
        if (took > frames * 1000000ULL / SAMPLE_RATE) detectorLate++;
#ifdef SERIAL_TEST_COMMANDS
        static uint32_t caughtBefore = 0;
        if (detector->caught > caughtBefore) Serial.printf("[detector] caught piece %lu at %lu ms, quiet %.1f, set off by %.1f\n", (unsigned long)detector->caught, millis(), detector->quiet, detector->caughtAt);
        caughtBefore = detector->caught;
        if (detectorChunks % 64 == 0) Serial.printf("[detector] level %.1f, quiet %.1f, boost %.1f, %d dB, %lu us\n", detector->level, detector->quiet, detector->hetBoost, gainNow, (unsigned long)took);
#endif
    }
    size_t written;
    i2s_write(I2S_NUM_0, out, frames * 4, &written, portMAX_DELAY);
    if (detectorRecording) {
        takeSamples(out, frames);
        if (scratchLength >= recordLimit || (streamingRecord && storageStreamFailed())) finishDetectorRecording();
    }
}

// Where the moment with this number is in the list now, -1 if it isn't
static int indexOfNumber(int number) {
    for (int i = 0; i < momentTotal; i++) {
        if (moments[i].number == number) return i;
    }
    return -1;
}

// --- Normalizing (audio.h) ---

static const int NORMALIZE_QUEUE = 16;
static int normalizeQueue[NORMALIZE_QUEUE]; // moment numbers, the next one first; touched under momentLock
static volatile int normalizeWaitingCount = 0;
static volatile int normalizeNumber = 0;    // the one in hand: its files are open in storage
static volatile bool normalizeHeld = false; // going to sleep: nothing more until the next request
static uint32_t normalizeStarted = 0;

static void normalizeAdd(int number, bool first) {
    xSemaphoreTake(momentLock, portMAX_DELAY);
    bool there = normalizeNumber == number;
    for (int i = 0; i < normalizeWaitingCount; i++) there = there || normalizeQueue[i] == number;
    if (!there && normalizeWaitingCount < NORMALIZE_QUEUE) {
        if (first) {
            memmove(&normalizeQueue[1], &normalizeQueue[0], normalizeWaitingCount * sizeof(int));
            normalizeQueue[0] = number;
        } else {
            normalizeQueue[normalizeWaitingCount] = number;
        }
        normalizeWaitingCount = normalizeWaitingCount + 1;
        listVersion++;
    }
    xSemaphoreGive(momentLock);
}

// The one in hand is given up; with `again` it waits its turn anew, from the start
static void normalizeAbort(bool again) {
    int number = normalizeNumber;
    if (!number) return;
    storageNormalizeAbort();
    normalizeNumber = 0;
    Serial.printf("[normalize] Moment %d put off%s\n", number, again ? "" : " for good");
    if (again) normalizeAdd(number, true);
    else listVersion++;
}

static bool normalizePending() { return !normalizeHeld && (normalizeNumber != 0 || normalizeWaitingCount > 0); }

// The loudest sample, from the playback gain when that tells it: the gain is
// 29000 over the peak unless it was held at its top, or stands at 1 for a
// recording whose end was never seen
static int peakFromGain(const Moment &moment) {
    if (moment.gain <= 0 || moment.gain >= MAX_PLAYBACK_GAIN || moment.gain == 1) return 0;
    return (int)lroundf(29000.0f / moment.gain);
}

static void normalizeInMemory(int index) {
    int16_t *samples = moments[index].samples;
    size_t length = moments[index].length;
    int peak = 0;
    for (size_t i = 0; i < length; i++) peak = max(peak, abs((int)samples[i]));
    float factor = 1;
    if (peak > 0 && peak * 100 < NORMALIZE_PEAK * 99) {
        factor = min((float)NORMALIZE_PEAK / peak, NORMALIZE_MAX_BOOST);
        for (size_t i = 0; i < length; i++) samples[i] = (int16_t)constrain(lroundf(samples[i] * factor), -32768L, 32767L);
    }
    xSemaphoreTake(momentLock, portMAX_DELAY);
    if (peak > 0) moments[index].gain = min(MAX_PLAYBACK_GAIN, 29000.0f / (peak * factor));
    moments[index].normalized = 1;
    listVersion++;
    xSemaphoreGive(momentLock);
    Serial.printf("[normalize] Moment %d in memory: its peak was %d\n", moments[index].number, peak);
}

// A piece of the work, a few milliseconds of it: called while nothing records or plays
static void normalizeWork() {
    if (!normalizeNumber) {
        xSemaphoreTake(momentLock, portMAX_DELAY);
        int number = normalizeWaitingCount > 0 ? normalizeQueue[0] : 0;
        if (number) {
            normalizeWaitingCount = normalizeWaitingCount - 1;
            memmove(&normalizeQueue[0], &normalizeQueue[1], normalizeWaitingCount * sizeof(int));
        }
        xSemaphoreGive(momentLock);
        int index = indexOfNumber(number);
        if (index < 0) return; // deleted since
        if (moments[index].normalized) {
            Serial.printf("[normalize] Moment %d has been normalized before: left as it is\n", number);
            listVersion++;
            return;
        }
        if (moments[index].samples) {
            normalizeInMemory(index);
            return;
        }
        // A recording whose sound did not all reach the card may peak lower
        // than the recorder saw: it then ends a little under the target, never over
        int known = number == envelopeMoment ? envelopePeak : peakFromGain(moments[index]);
        envelopeMoment = 0;
        if (!storageNormalizeBegin(moments[index], known, NORMALIZE_PEAK, NORMALIZE_MAX_BOOST)) {
            Serial.printf("[normalize] Moment %d could not be started\n", number);
            listVersion++;
            return;
        }
        normalizeNumber = number;
        normalizeStarted = millis();
        return;
    }
    int more = storageNormalizeStep();
    if (more > 0) return;
    int number = normalizeNumber;
    int index = indexOfNumber(number);
    if (more < 0 || index < 0) {
        if (more == 0) storageNormalizeAbort();
        Serial.printf("[normalize] Moment %d failed: the recording is as it was\n", number);
    } else {
        Moment moment = moments[index];
        int peak = 0;
        if (storageNormalizeFinish(moment, peak)) {
            xSemaphoreTake(momentLock, portMAX_DELAY);
            moments[index].gain = moment.gain;
            moments[index].normalized = moment.normalized;
            xSemaphoreGive(momentLock);
            if (peak > 0 && peak * 100 < NORMALIZE_PEAK * 99) {
                float boost = min((float)NORMALIZE_PEAK / peak, NORMALIZE_MAX_BOOST);
                Serial.printf("[normalize] Moment %d: peak %d (%.1f dBFS) raised by %.1f dB to %.1f dBFS in %lu ms\n", number, peak,
                              20 * log10f(peak / 32768.0f), 20 * log10f(boost), 20 * log10f(peak * boost / 32768.0f), millis() - normalizeStarted);
            } else {
                Serial.printf("[normalize] Moment %d left as it is: its peak is %d\n", number, peak);
            }
        } else {
            Serial.printf("[normalize] Moment %d: the new file could not be put in place; the recording is as it was\n", number);
        }
    }
    normalizeNumber = 0;
    xSemaphoreTake(momentLock, portMAX_DELAY);
    listVersion++;
    xSemaphoreGive(momentLock);
}

// --- Merging a timelapse (audio.h) ---

static volatile int mergesWaiting = 0; // asked for and not done yet

// The recordings of one series into one moment, "Timelapse N", and then away
// with them. It is done in one go, as a saving that takes long: nothing else
// is carried out meanwhile. Whatever goes wrong, the recordings stay.
static void mergeSeries(uint16_t series) {
    struct Done {
        ~Done() { mergesWaiting = mergesWaiting - 1; }
    } done;
    if (state == AUDIO_PLAYING) stopPlayback();
    if (state != AUDIO_IDLE || !storageAvailable()) {
        Serial.printf("[merge] series %u is not merged now: its recordings stay as they are\n", series);
        return;
    }
    // The list has the newest first: from its end, the oldest first
    int count = 0;
    for (int i = 0; i < momentTotal; i++) count += moments[i].series == series && !moments[i].samples && !moments[i].timelapse;
    if (count < 2) {
        Serial.printf("[merge] series %u has %d recording%s: nothing to merge\n", series, count, count == 1 ? "" : "s");
        return;
    }
    Moment *pieces = (Moment *)ps_malloc(count * sizeof(Moment));
    char (*labels)[16] = (char (*)[16])ps_calloc(count, 16);
    if (!pieces || !labels) {
        free(pieces);
        free(labels);
        return;
    }
    int n = 0;
    for (int i = momentTotal - 1; i >= 0 && n < count; i--) {
        if (moments[i].series == series && !moments[i].samples && !moments[i].timelapse) pieces[n++] = moments[i];
    }
    qsort(pieces, n, sizeof(Moment), [](const void *a, const void *b) {
        const Moment *x = (const Moment *)a, *y = (const Moment *)b;
        if (x->recordedAt != y->recordedAt) return x->recordedAt < y->recordedAt ? -1 : 1;
        return x->number - y->number;
    });
    // Each marker says when its recording began: the time, and the day too when they are not all of one day
    auto day = [](time_t t) {
        tm local;
        localtime_r(&t, &local);
        return local.tm_year * 400 + local.tm_yday;
    };
    bool oneDay = day(pieces[0].recordedAt) == day(pieces[n - 1].recordedAt);
    for (int i = 0; i < n; i++) {
        if (!pieces[i].recordedAt) {
            snprintf(labels[i], 16, "%d", i + 1);
            continue;
        }
        tm local;
        localtime_r(&pieces[i].recordedAt, &local);
        strftime(labels[i], 16, oneDay ? "%H:%M" : "%d %b %H:%M", &local);
    }
    state = AUDIO_SAVING;
    uint32_t start = millis();
    Moment merged = {};
    merged.number = nextMomentNumber;
    merged.recordedAt = pieces[0].recordedAt;
    merged.startMs = pieces[0].startMs;
    merged.micGainDb = pieces[0].micGainDb;
    merged.micGainAuto = pieces[0].micGainAuto;
    merged.timelapse = 1;
    merged.count = nextCount(KIND_TIMELAPSE);
    bool ok = storageMergeMoments(pieces, n, labels, merged, [] { vTaskDelay(1); });
    if (ok) {
        nextMomentNumber = merged.number + 1;
        xSemaphoreTake(momentLock, portMAX_DELAY);
        if (momentTotal < MAX_MOMENTS) {
            memmove(&moments[1], &moments[0], momentTotal * sizeof(Moment));
            moments[0] = merged;
            momentTotal++;
        }
        listVersion++;
        xSemaphoreGive(momentLock);
        Serial.printf("[merge] %d recordings of series %u into Timelapse %d, %s/%s: %.1f s, in %lu ms\n", n, series, merged.count, merged.folder,
                      merged.fileName, (float)merged.length / SAMPLE_RATE, millis() - start);
        state = AUDIO_IDLE; // deleteMoment below is the same as for any other moment
        for (int i = 0; i < n; i++) deleteMoment(indexOfNumber(pieces[i].number));
    } else {
        Serial.printf("[merge] series %u could not be merged: its %d recordings stay as they are\n", series, n);
    }
    state = AUDIO_IDLE;
    free(pieces);
    free(labels);
}

static void handleCommand(const Command &cmd) {
    // What the request does to a normalizing in hand. A recording or a
    // playback only makes it wait. Anything that renames, removes or lets go
    // of files gives it up first; it starts anew afterwards, unless the card
    // is being emptied or handed over.
    switch (cmd.type) {
    case CMD_DELETE:
    case CMD_MERGE:
    case CMD_TAG:
    case CMD_TAGS_ABOVE:
    case CMD_RECHECK_CARD:
    case CMD_SUSPEND:
        normalizeAbort(true);
        break;
    case CMD_FORMAT:
    case CMD_USB_MIC:
        normalizeAbort(false);
        normalizeWaitingCount = 0;
        break;
    default:
        break;
    }
    normalizeHeld = cmd.type == CMD_SUSPEND;
    // Anything else that is asked for ends the listening for ultrasound
    if (state == AUDIO_DETECTOR && cmd.type != CMD_NORMALIZE && cmd.type != CMD_RESUME &&
        cmd.type != CMD_DETECTOR_RECORD && !(cmd.type == CMD_DETECTOR && cmd.arg)) stopDetector();
    switch (cmd.type) {
    case CMD_DETECTOR: // a stop has been carried out above
        if (cmd.arg && state == AUDIO_IDLE && audioWake()) startDetector();
        break;
    case CMD_DETECTOR_RECORD:
        if (state != AUDIO_DETECTOR) break;
        if (cmd.arg) startDetectorRecording();
        else finishDetectorRecording();
        break;
    case CMD_NORMALIZE:
        normalizeAdd(cmd.arg);
        break;
    case CMD_MERGE:
        mergeSeries((uint16_t)cmd.arg);
        break;
    case CMD_RECORD_START:
        if (state == AUDIO_PLAYING) stopPlayback();
        if (state == AUDIO_IDLE) {
            uint32_t seconds = cmd.arg > 0 ? cmd.arg : MAX_RECORDING_SECONDS;
            recordSeries = (uint16_t)cmd.arg2;
            setNotice(AUDIO_NOTICE_NONE);
            // With the codec off, time has passed: enough for the card to have been
            // taken out or put in. It is asked once, here or below.
            bool cardAsked = false;
            if (recordableSamples() < MIN_MOMENT_SAMPLES) {
                // No room as far as is known, which only another card could change. Said
                // before the state changes, so that the recording screen doesn't flash up.
                if (!running) {
                    recheckCard();
                    cardAsked = true;
                }
                if (recordableSamples() < MIN_MOMENT_SAMPLES) {
                    Serial.println("No room for another recording");
                    break;
                }
            }
            // Recording from here on, for everyone who asks: the schedule in main.cpp gives
            // a recording it requested one second to show and takes it as over if it doesn't,
            // and getting the card ready can take longer than that. The recording screen is
            // drawn once, at this change, with the length and limit as they are now.
            scratchLength = 0;
            recordLimit = (size_t)min((uint64_t)seconds * SAMPLE_RATE, (uint64_t)recordableSamples());
            state = AUDIO_RECORDING;
            if (!running && !cardAsked) recheckCard();
            bool awake = audioWake();
            if (!awake) setNotice(AUDIO_NOTICE_NOT_SAVED);
            if (!awake || !startRecording(seconds)) state = AUDIO_IDLE;
        }
        break;
    case CMD_RECORD_STOP:
        if (state == AUDIO_RECORDING) finishRecording();
        break;
    case CMD_RECORD_CANCEL:
        if (state == AUDIO_RECORDING) {
            cancelWanted = true;
            finishRecording();
            cancelWanted = false;
        }
        break;
    case CMD_PLAY:
        if (state == AUDIO_PLAYING) stopPlayback();
        if (state == AUDIO_IDLE) {
            if (!running) recheckCard(); // as for a recording
            if (audioWake()) startPlayback(indexOfNumber(cmd.arg));
        }
        break;
    case CMD_STOP_PLAYBACK:
        if (state == AUDIO_PLAYING) stopPlayback();
        break;
    case CMD_DELETE:
        // Taking a file off the card keeps this task busy for longer than
        // the microphone's buffers hold: the recording would lose that sound
        if (state == AUDIO_RECORDING) Serial.printf("[audio] Moment %d is not deleted while a recording runs\n", cmd.arg);
        else deleteMoment(indexOfNumber(cmd.arg));
        break;
    case CMD_SELF_TEST:
        if (state == AUDIO_IDLE && audioWake()) startSelfTest();
        break;
    case CMD_RECHECK_CARD:
        // Only with nothing going on: asking stops a playback, and a card
        // that is recorded onto is not to be started afresh
        if (state == AUDIO_IDLE) recheckCard();
        break;
    case CMD_SUSPEND:
        if (state == AUDIO_RECORDING) finishRecording();
        if (state == AUDIO_PLAYING) stopPlayback();
        state = AUDIO_IDLE;
        audioStandby();
        xSemaphoreGive(suspendDone);
        break;
    case CMD_TAG:
        if (state == AUDIO_RECORDING) Serial.printf("[audio] Moment %d is not tagged while a recording runs\n", cmd.arg); // as for deleting
        else tagMoment(indexOfNumber(cmd.arg), cmd.arg2);
        break;
    case CMD_TAGS_ABOVE: // a removed category: its moments lose the tag, files renamed
        for (int i = 0; i < momentTotal; i++) {
            if (moments[i].tag > cmd.arg) tagMoment(i, TAG_NONE);
        }
        break;
    case CMD_FORMAT:
        if (state == AUDIO_IDLE || state == AUDIO_PLAYING) formatCard();
        break;
    case CMD_GAIN:
        gainSetting = cmd.arg;
        if (cmd.arg != GAIN_AUTO) gainNow = cmd.arg;
        if (running) applyGain(gainNow); // else when the codec next powers up
        break;
    case CMD_USB_MIC:
        if (state == AUDIO_PLAYING) stopPlayback();
        if (state == AUDIO_IDLE && audioWake()) state = AUDIO_USB_MIC;
        break;    case CMD_RESUME:
        break;
    }
}

// One sample of the playing moment: from memory, or from the ring. Outside
// the loaded window it's silence, and the reader is nudged.
static int16_t sampleAt(const Moment &moment, size_t i, bool &missed) {
    if (moment.samples) return moment.samples[i];
    size_t ws = winStart, we = winEnd;
    if (i < ws || i >= we) {
        missed = true;
        return 0;
    }
    return ring[i % RING_SAMPLES];
}

// --- The reader task: keeps the ring loaded around the playhead ---

// `want` samples from `from` into the ring, which may wrap; how many came
static size_t readIntoRing(uint32_t dataOffset, size_t from, size_t want) {
    if (!playFile.seek(dataOffset + from * sizeof(int16_t))) return 0;
    size_t off = from % RING_SAMPLES, first = min(want, RING_SAMPLES - off);
    size_t n = playFile.read((uint8_t *)(ring + off), first * sizeof(int16_t)) / sizeof(int16_t);
    if (n < first || want == first) return n;
    return n + playFile.read((uint8_t *)ring, (want - first) * sizeof(int16_t)) / sizeof(int16_t);
}

static void readerTask(void *) {
    int current = -1;
    uint32_t seq = 0;
    uint32_t dataOffset = 0; // of the moment served: its own copy, since the list may shift under it
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
        uint32_t s = readerSeq;
        if (s != seq) { // a start or a stop
            seq = s;
            if (playFile) playFile.close();
            current = readerMoment;
            File handed;
            xSemaphoreTake(momentLock, portMAX_DELAY);
            if (current >= 0) dataOffset = moments[current].dataOffset;
            handed = nextFile;
            nextFile = File();
            xSemaphoreGive(momentLock);
            if (current >= 0 && handed) {
                playFile = handed;
                winStart = winEnd = 0;
            } else {
                if (handed) handed.close(); // opened for a start that was given up since
                current = -1;
                xSemaphoreGive(readerIdle); // the file is let go of
            }
        }
        if (current < 0) continue;
        double pos = playPos;
        size_t p = pos < 0 ? 0 : (size_t)pos;
        size_t ws = winStart, we = winEnd, end = fileEnd;
        if (p < ws || p > we) { // the playhead left the window: start afresh at it
            winStart = winEnd = ws = we = p;
        }
        // Ahead: always a little, and two seconds when running forward
        float sp = speed;
        size_t ahead = sp >= 0 ? AHEAD_SAMPLES : 4 * CHUNK_FRAMES;
        if (we < end && we < p + ahead) {
            size_t want = min(READ_BLOCK, end - we);
            if (we + want > ws + RING_SAMPLES) winStart = we + want - RING_SAMPLES; // the back is overwritten: let go of it first
            size_t n = readIntoRing(dataOffset, we, want);
            if (readerSeq != seq) continue; // the playback changed under the read: nothing of it counts
            if (n < want) fileEnd = we + n; // shorter than its header says
            winEnd = we + n;
            if (ws == we && n > 0) xSemaphoreGive(firstBlock);
            continue; // one block per turn, then look again
        }
        // Behind: two seconds when running backwards
        if (sp < 0 && ws > 0 && ws + AHEAD_SAMPLES > p) {
            size_t want = min(READ_BLOCK, ws), from = ws - want;
            if (we > from + RING_SAMPLES) winEnd = from + RING_SAMPLES; // the front goes first
            size_t n = readIntoRing(dataOffset, from, want);
            if (readerSeq != seq) continue;
            if (n == want) winStart = from;
        }
    }
}

static void updateSpeed() {
    // The volume follows the lean only while the button is held: let go, it
    // glides back to the moment's own level
    if (!tiltOn) {
        volume += (1 - volume) * 0.1f;
        if (fabsf(1 - volume) < 0.002f) volume = 1;
    }
    int direction = speedDirection;
    float s = speed;
    if (direction == 0 && restoreSpeed) {
        s = speedAtPress; // a tap moved the speed a little before it was known as a tap: undo that
        restoreSpeed = false;
    }
    bool tiltSpeeds = false;
    if (tiltOn) {
        // Each turn says where its speed or volume should be, and that goes
        // there over a few chunks: no step when the button goes down
        float turned[2] = {motionTilt(), motionLean()};
        float target = 1, loud = 1;
        for (int t = 0; t < 2; t++) {
            float degrees = tiltSettings.reversed[t] ? -turned[t] : turned[t];
            if (tiltSettings.role[t] == TILT_SPEED && !tiltSpeeds) {
                target = tiltSpeed(degrees, maxSpeedSetting, tiltSettings.fullDeg, tiltSettings.curve);
                tiltSpeeds = true;
            } else if (tiltSettings.role[t] == TILT_VOLUME) {
                loud = tiltVolume(degrees, tiltSettings.loud, tiltSettings.fullDeg, tiltSettings.curve);
            }
        }
        if (target != 1 || loud != 1) tiltUsed = true;
        // Half of the way in each chunk of 16 ms: the hand is followed within
        // some 30 ms, and the step still glides across the chunk, so there is
        // no click. A quarter (65 ms) was felt as a lag behind the hand.
        volume += (loud - volume) * 0.5f;
        if (tiltSpeeds) {
            s += (target - s) * 0.5f;
            if (fabsf(target - s) < 0.002f) s = target;
            returning = false;
            restoreSpeed = false;
        }
    }
    if (tiltSpeeds) {
        // set above
    } else if (direction != 0) {
        // Towards the held direction: by steps away from zero, straight through
        // zero inside the scrub band, like a reel slowed to a stop and turned
        float towards = direction > 0 ? 1 : -1;
        int ramp = constrain((int)rampSetting, 0, RAMP_COUNT - 1);
        float top = maxSpeedSetting;
        if (s * towards >= SCRUB_SPEED) s *= SPEED_STEP[ramp];          // same way: faster
        else if (s * towards <= -SCRUB_SPEED) s /= SPEED_STEP[ramp];    // other way: slower
        else s += towards * SCRUB_STEP[ramp];                           // through zero
        s = constrain(s, -top, top);
        returning = false;
    } else if (holdSetting && !returning) {
        // Let go: the speed stays, until a tap
    } else if (fabsf(s - 1) > 0.01f) {
        s = 1 + (s - 1) * SPEED_RETURN[constrain((int)rampSetting, 0, RAMP_COUNT - 1)]; // let go: back to normal, forward
    } else {
        s = 1;
        returning = false;
    }
    speed = s;
}

// Fills `out` (stereo) with up to `frames` frames of the playing moment at the
// current speed, by linear interpolation; fewer at the end. The speed glides
// from the last chunk's to this one's across the chunk, so a ramp has no steps.
static volatile uint32_t playRate = SAMPLE_RATE; // the playing moment's

// --- The speaker's sound (audio.h) ---
// The optimized sound: a high-pass, since nothing below it comes out of this speaker and it only takes up
// room; a lift of 7 dB at 450 Hz, where the speaker starts to play; and seven bands fitted to the response
// measured 10 cm in front of the screen (2026-12-22), which bring 700 Hz to 16 kHz from a spread of 14 dB to
// under 8. The lift was chosen by ear by the user on 2026-12-23, from two rounds of candidates on music: without
// one the corrected sound is thinner than the plain one; a wider or higher lift (550 Hz) sounded boxy and nasal,
// and 9 dB with harmonics standing in for the bass (the release of 2026-12-23) set the speaker resonating.
struct SpeakerBand {
    char kind; // h: high-pass, l: low-pass, p: peak or dip
    float hz, db, q;
};
static const SpeakerBand OPTIMIZED_BANDS[] = {{'h', 150, 0, 0.707f},     {'p', 450, 7, 1.2f},       {'p', 953, -2.1f, 4},
                                              {'p', 1212, -3.9f, 2.35f}, {'p', 2111, -2.4f, 4},     {'p', 3849, 3.3f, 4},
                                              {'p', 5889, 6, 2.4f},      {'p', 10636, -2.2f, 1.96f}, {'p', 16121, 6, 2.89f}};
static const int OPTIMIZED_COUNT = sizeof(OPTIMIZED_BANDS) / sizeof(OPTIMIZED_BANDS[0]);
// How loud each mode plays, ahead of the limiter below. Plain is at full scale, which the limiter leaves alone.
// The corrected sound has higher peaks at the same loudness and is pushed 3 dB into the limiter, performer 6 dB:
// on dense music both then sound about 4 dB louder than plain, and the limiter takes up to 6 dB off the peaks
static const float SPEAKER_GAIN[SPEAKER_MODE_COUNT] = {1.41f, 1.0f, 2.0f};
static const float SPEAKER_CEILING = 0.97f, SPEAKER_RELEASE_SECONDS = 0.1f;
// The optimized sound is some 500 processor cycles a sample, at 96 kHz: more than the 80 MHz the device runs at
// leaves room for (the audio task then starves the rest of its core). The processor runs at three times that while such
// a moment plays, which draws a few milliamps more beside the speaker's own
static const uint32_t SPEAKER_CPU_MHZ = 240;
static uint32_t speakerCpuBefore = 0;
static const int SPEAKER_AHEAD = 64, SPEAKER_ATTACK = 16; // the limiter sees a peak 0.7 ms before it plays, and is down for it in time
static volatile int speakerMode = SPEAKER_OPTIMIZED;
static int speakerPlaying = SPEAKER_OPTIMIZED; // the mode of the playback that runs
static const int SPEAKER_MAX_BANDS = 10;
static float speakerCoef[SPEAKER_MAX_BANDS][5], speakerState[SPEAKER_MAX_BANDS][2];
static int speakerBands = OPTIMIZED_COUNT; // other than that only in the comparison of test builds
static float speakerHold = 1, speakerWant = 1, speakerLine[SPEAKER_AHEAD];
static uint32_t speakerFrame = 0, speakerChunks = 0, speakerMaxUs = 0, speakerHeld = 0, speakerWantFrames = 0;
static float speakerDeepest = 1;
static double speakerMic = 0; // test builds: how loud the mic heard the playback
static bool speakerReady = false;

static void speakerBiquad(const SpeakerBand &band, float rate, float *c) {
    float w = 2 * (float)M_PI * band.hz / rate, alpha = sinf(w) / (2 * band.q), cosw = cosf(w), b0, b1, b2, a0, a1 = -2 * cosw, a2;
    if (band.kind == 'p') {
        float a = powf(10, band.db / 40);
        b0 = 1 + alpha * a, b1 = -2 * cosw, b2 = 1 - alpha * a, a0 = 1 + alpha / a, a2 = 1 - alpha / a;
    } else {
        float sign = band.kind == 'h' ? 1 : -1;
        b0 = b2 = (1 + sign * cosw) / 2, b1 = -sign * (1 + sign * cosw), a0 = 1 + alpha, a2 = 1 - alpha;
    }
    c[0] = b0 / a0, c[1] = b1 / a0, c[2] = b2 / a0, c[3] = a1 / a0, c[4] = a2 / a0;
}

static inline float speakerFilter(const float *c, float *s, float v) {
    float o = c[0] * v + s[0];
    s[0] = c[1] * v - c[3] * o + s[1];
    s[1] = c[2] * v - c[4] * o;
    return o;
}

// At the start of a playback: the codec's volume for this mode, and the filters from rest
static void speakerStart() {
    if (!speakerReady) {
        speakerBands = OPTIMIZED_COUNT;
        for (int k = 0; k < OPTIMIZED_COUNT; k++) speakerBiquad(OPTIMIZED_BANDS[k], SAMPLE_RATE, speakerCoef[k]);
        speakerReady = true;
    }
    memset(speakerState, 0, sizeof(speakerState));
    memset(speakerLine, 0, sizeof(speakerLine));
    speakerHold = speakerWant = speakerDeepest = 1;
    speakerFrame = speakerChunks = speakerMaxUs = speakerHeld = speakerWantFrames = 0;
    speakerPlaying = speakerMode;
    speakerMic = 0;
    speakerCpuBefore = getCpuFrequencyMhz();
    if (speakerPlaying == SPEAKER_OPTIMIZED && speakerCpuBefore < SPEAKER_CPU_MHZ) setCpuFrequencyMhz(SPEAKER_CPU_MHZ);
    es8311_voice_volume_set(codec, SPEAKER_VOLUME_MOMENTS, NULL);
}

static void speakerStop() {
    es8311_voice_volume_set(codec, SPEAKER_VOLUME, NULL);
    if (speakerCpuBefore && getCpuFrequencyMhz() != speakerCpuBefore) setCpuFrequencyMhz(speakerCpuBefore);
    static const char *const names[SPEAKER_MODE_COUNT] = {"optimized", "no EQ", "performer"};
    if (speakerChunks) Serial.printf("[speaker] %s: %lu us a chunk at most, limiter held %lu of %lu samples, by %.1f dB at most\n", names[speakerPlaying], (unsigned long)speakerMaxUs, (unsigned long)speakerHeld, (unsigned long)speakerFrame, 20 * log10f(1 / speakerDeepest));
#ifdef SERIAL_TEST_COMMANDS
    if (speakerFrame) Serial.printf("[speaker] the mic heard %.1f dBFS, mic gain %d dB, processor %lu MHz\n", 10 * log10(speakerMic / speakerFrame / (32768.0 * 32768.0) + 1e-12), gainNow, (unsigned long)getCpuFrequencyMhz());
#endif
}

#ifdef SPEAKER_EQ_TEST
// The comparison of test builds: candidates for the optimized sound, to switch between while music plays.
// Each is a set of bands; "F" stands for the seven fitted ones, "f" for the same at half their gain
struct SpeakerCandidate {
    const char *name;
    float liftHz, liftDb, liftQ; // a lift where the speaker starts to play
    float dipHz, dipDb, dipQ;    // a dip above it, against a boxy, nasal sound
    float bands;                 // how much of the fitted correction: 1, 0.5 or 0
};
static const SpeakerCandidate CANDIDATES[] = {{"No EQ", 0, 0, 0, 0, 0, 0, 0},
                                             {"A: the pick of round 1", 550, 7, 0.8f, 0, 0, 0, 1},
                                             {"B: lift at 450 Hz (Optimized)", 450, 7, 1.2f, 0, 0, 0, 1},
                                             {"C: pick + dip at 1 kHz", 550, 7, 0.8f, 1000, -3, 1.5f, 1},
                                             {"D: lift lower + dip at 1 kHz", 450, 7, 1.2f, 1000, -3, 1.5f, 1},
                                             {"E: lift lower + deep dip 900 Hz", 450, 7, 1.2f, 900, -5, 1.2f, 1}};
static const int CANDIDATE_COUNT = sizeof(CANDIDATES) / sizeof(CANDIDATES[0]);
static int speakerUsed = -1;
static void speakerForget() { speakerUsed = -1; }
static const char *eqTestName(int choice) { return CANDIDATES[choice].name; }
static int eqTestCount() { return CANDIDATE_COUNT; }
static void speakerUse(int choice) {
    if (choice == speakerUsed) return;
    speakerUsed = choice;
    const SpeakerCandidate &c = CANDIDATES[choice];
    if (choice == 0) {
        speakerPlaying = SPEAKER_PLAIN;
        return;
    }
    if (getCpuFrequencyMhz() < SPEAKER_CPU_MHZ) setCpuFrequencyMhz(SPEAKER_CPU_MHZ);
    int n = 0;
    speakerBiquad({'h', 150, 0, 0.707f}, SAMPLE_RATE, speakerCoef[n++]);
    speakerBiquad({'p', c.liftHz, c.liftDb, c.liftQ}, SAMPLE_RATE, speakerCoef[n++]);
    if (c.dipDb != 0) speakerBiquad({'p', c.dipHz, c.dipDb, c.dipQ}, SAMPLE_RATE, speakerCoef[n++]);
    for (int k = 2; k < OPTIMIZED_COUNT && c.bands > 0; k++) { // without the optimized sound's own high-pass and lift
        SpeakerBand band = OPTIMIZED_BANDS[k];
        band.db *= c.bands;
        speakerBiquad(band, SAMPLE_RATE, speakerCoef[n++]);
    }
    memset(speakerState, 0, sizeof(speakerState));
    speakerBands = n;
    speakerPlaying = SPEAKER_OPTIMIZED;
    speakerReady = false; // a moment played afterwards gets its own bands again
}
#endif

// A chunk on its way to the codec (both channels carry the same sound)
static void speakerProcess(int16_t *out, size_t frames) {
    uint32_t start = micros();
    static const float release = 1 - expf(-1.0f / (SPEAKER_RELEASE_SECONDS * SAMPLE_RATE)), attack = 1 - expf(-1.0f / SPEAKER_ATTACK);
    const bool optimized = speakerPlaying == SPEAKER_OPTIMIZED;
    const float gain = SPEAKER_GAIN[speakerPlaying];
    for (size_t i = 0; i < frames; i++, speakerFrame++) {
        float x = out[2 * i] / 32768.0f, y = x;
        if (optimized) {
            for (int k = 0; k < speakerBands; k++) y = speakerFilter(speakerCoef[k], speakerState[k], y);
        }
        y *= gain;
        // The limiter: the sound is played 64 samples late, and what a peak on its way in needs is reached before it
        // plays. That is kept until the peak has played, then let go over a tenth of a second
        float size = fabsf(y), needs = size > SPEAKER_CEILING ? SPEAKER_CEILING / size : 1;
        if (needs <= speakerWant) {
            speakerWant = needs;
            speakerWantFrames = speakerFrame + SPEAKER_AHEAD;
        } else if (speakerFrame >= speakerWantFrames) {
            speakerWant += (1 - speakerWant) * release;
        }
        speakerHold += (speakerWant - speakerHold) * (speakerWant < speakerHold ? attack : release);
        int at = speakerFrame % SPEAKER_AHEAD;
        float late = speakerLine[at] * speakerHold;
        speakerLine[at] = y;
        if (speakerHold < 0.99f) speakerHeld++;
        if (speakerHold < speakerDeepest) speakerDeepest = speakerHold;
        out[2 * i] = out[2 * i + 1] = (int16_t)(constrain(late, -1.0f, 1.0f) * 32767.0f);
    }
    speakerChunks++;
    speakerMaxUs = max(speakerMaxUs, (uint32_t)(micros() - start));
}

void audioSetSpeakerMode(int mode) {
    speakerMode = constrain(mode, 0, SPEAKER_MODE_COUNT - 1);
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putUChar("spk", speakerMode);
    prefs.end();
}
int audioSpeakerMode() { return speakerMode; }

static size_t playbackChunk(const Moment &moment, int16_t *out, size_t frames) {
    updateSpeed();
    double pos = playPos;
    playRate = moment.sampleRate ? moment.sampleRate : SAMPLE_RATE;
    float stepAfter = speed * (float)playRate / SAMPLE_RATE; // a 48 kHz moment steps half as fast
    size_t length = min(moment.length, (size_t)fileEnd);
    size_t n = 0;
    bool missed = false;
    while (n < frames && length >= 2) {
        float step = stepBefore + (stepAfter - stepBefore) * (n + 1) / frames;
        if (pos < 0) pos = 0; // backwards to the start: wait there
        size_t i = (size_t)pos;
        if (i + 1 >= length) {
            if (step < 0) i = length - 2; // at the end but running back: carry on from there
            else break;
        }
        float frac = (float)(pos - i);
        float s = (sampleAt(moment, i, missed) * (1 - frac) + sampleAt(moment, i + 1, missed) * frac) * moment.gain;
        if (volume != 1 || volumeBefore != 1) {
            s *= volumeBefore + (volume - volumeBefore) * (n + 1) / frames;
            // Louder than the moment was levelled for: its peaks are rounded off instead of cut
            const float KNEE = 20000, ROOM = 32767 - KNEE;
            float size = fabsf(s);
            if (size > KNEE) s = copysignf(KNEE + ROOM * tanhf((size - KNEE) / ROOM), s);
        }
        out[2 * n] = out[2 * n + 1] = (int16_t)constrain(s, -32768.0f, 32767.0f);
        pos += step;
        n++;
    }
    stepBefore = stepAfter;
    volumeBefore = volume;
    playPos = pos;
    if (missed) {
        underruns++;
        xTaskNotifyGive(readerTaskHandle);
    }
    // Left running backwards by itself (the speed stays and nothing is held), a
    // moment that has reached its start waits there for a few seconds, in which
    // a tap or a push up plays it forwards again, and then ends as it does at
    // its other end. Without this it stood at the start for good, playing
    // nothing, and kept the device from going to sleep.
    if (pos < 0 && stepAfter < 0 && speedDirection == 0 && !tiltOn && holdSetting && !returning) {
        if (++waitedAtStart >= START_WAIT_CHUNKS) return 0;
    } else {
        waitedAtStart = 0;
    }
    return n;
}

static void audioTask(void *) {
    static int16_t in[CHUNK_FRAMES * 2];
    static int16_t out[CHUNK_FRAMES * 2];

    for (;;) {
        Command cmd;
        if (!running) {
            // The request stays in the queue while it is carried out, so that
            // audioAsleep() says no for as long as the work lasts. Waking the
            // codec for a playback takes some 30 ms with the state still idle,
            // and the main loop, seeing nothing going on, sent the chip into
            // light sleep in the middle of it: on battery a press on a moment
            // played nothing until the next key or the next minute.
            // With a normalizing to do, the wait for a request is no wait: a
            // piece of that work is done whenever none is there
            bool work = state == AUDIO_IDLE && normalizePending();
            if (xQueuePeek(commandQueue, &cmd, work ? 0 : portMAX_DELAY) == pdTRUE) {
                handleCommand(cmd);
                xQueueReceive(commandQueue, &cmd, 0); // the same one: only this task takes from the queue
            } else if (work) {
                normalizeWork();
                vTaskDelay(1); // the other tasks of this core get their turn between the pieces
            }
            idleSince = millis();
            continue;
        }

        // Reading paces the loop: blocks until the next 16 ms of mic audio arrives
        size_t bytesRead = 0;
        i2s_read(I2S_NUM_0, in, sizeof(in), &bytesRead, portMAX_DELAY);
        size_t frames = bytesRead / 4;

        freshStart = false;
        while (xQueueReceive(commandQueue, &cmd, 0) == pdTRUE) handleCommand(cmd);
        if (freshStart) continue; // the chunk in hand is from before the recording was set up: it starts with the next

        size_t skip = min(frames, settleLeft);
        settleLeft -= skip;
        if (state == AUDIO_RECORDING) {
            size_t n = takeSamples(in + 2 * skip, frames - skip);
            if (gainSetting == GAIN_AUTO) autoGain(in, skip + n, skip);
            // At its limit, or as soon as the card has stopped taking it: nothing after that would be kept
            if (scratchLength >= recordLimit || (streamingRecord && storageStreamFailed())) finishRecording();
        } else if (state == AUDIO_PLAYING) {
            const Moment &moment = moments[playingIndex];
            size_t n = playbackChunk(moment, out, CHUNK_FRAMES);
            speakerProcess(out, n);
#ifdef SERIAL_TEST_COMMANDS
            for (size_t i = 0; i < frames; i++) speakerMic += (double)in[2 * i] * in[2 * i];
#endif
            size_t written;
            i2s_write(I2S_NUM_0, out, n * 4, &written, portMAX_DELAY);
            if (n < CHUNK_FRAMES) {
                delay(150); // let the DMA buffers drain before muting the amp
                stopPlayback();
            }
        } else if (state == AUDIO_SELF_TEST) {
            selfTestChunk(in, out, frames);
        } else if (state == AUDIO_DETECTOR) {
            detectorChunk(in, out, frames, skip);
        } else if (state == AUDIO_USB_MIC) {
            static int16_t mono[CHUNK_FRAMES];
            static bool watched = false;
            if (!watched) {
                watched = true;
                usbMicWatch();
            }
            size_t n = frames - skip;
            for (size_t i = 0; i < n; i++) mono[i] = in[2 * (skip + i)]; // ES8311 ADC is on the left slot
            usbMicFeed(mono, n);
            if (gainSetting == GAIN_AUTO) autoGain(in, frames, skip);
        }

        if (state != AUDIO_IDLE) idleSince = millis();
        else if (millis() - idleSince > STANDBY_AFTER_MS && uxQueueMessagesWaiting(commandQueue) == 0) audioStandby();
    }
}

static bool codecInit() {
    if (!codec) codec = es8311_create(I2C_NUM_0, ES8311_ADDRRES_0);
    if (!codec) return false;
    // Once a start, before anything is set: the codec has kept its registers through the reset, and
    // through a flashing too, and es8311_init() writes only some of them. Waveshare's factory
    // firmware leaves the DAC muted: flashed over it, the speaker stayed silent until the board
    // lost its power.
    static bool ownRegisters = false;
    if (!ownRegisters) {
        int changed = 0;
        if (es8311_registers_default(codec, &changed) != ESP_OK) return false;
        ownRegisters = true;
        if (changed) Serial.printf("[audio] codec: %d registers held another firmware's values, set back to the chip's own\n", changed);
    }
    const es8311_clock_config_t clk = {
        .mclk_inverted = false,
        .sclk_inverted = false,
        .mclk_from_mclk_pin = true,
        .mclk_frequency = SAMPLE_RATE * MCLK_MULTIPLE,
        .sample_frequency = SAMPLE_RATE,
    };
    if (es8311_init(codec, &clk, ES8311_RESOLUTION_16, ES8311_RESOLUTION_16) != ESP_OK) return false;
    es8311_voice_volume_set(codec, SPEAKER_VOLUME, NULL);
    es8311_microphone_config(codec, false); // analog mic
    es8311_adc_volume_set(codec, 0xBF);     // 0 dB, so the gain setting is the whole gain
    es8311_microphone_fade(codec, FINE_FADE); // later changes of that volume glide
    applyGain(gainSetting == GAIN_AUTO ? gainNow : gainSetting);
    return true;
}

static bool i2sInit() {
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_RX);
    cfg.sample_rate = SAMPLE_RATE;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    // A DMA buffer holds 1024 frames at most; at 96 kHz a chunk is two of them.
    // These live in internal RAM, which the Wi-Fi driver needs too: 8 of them
    // (64 ms at 96 kHz) are 24 KB, as at 48 kHz
    cfg.dma_buf_count = 8;
    cfg.dma_buf_len = CHUNK_FRAMES > 1024 ? CHUNK_FRAMES / 2 : CHUNK_FRAMES;
    cfg.tx_desc_auto_clear = true; // output silence when nothing is being played
    cfg.mclk_multiple = MCLK_MULTIPLE == 128 ? I2S_MCLK_MULTIPLE_128 : I2S_MCLK_MULTIPLE_256;

    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_MCK_PIN;
    pins.bck_io_num = I2S_BCK_PIN;
    pins.ws_io_num = I2S_WS_PIN;
    pins.data_out_num = I2S_DOUT_PIN;
    pins.data_in_num = I2S_DIN_PIN;

    if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) return false;
    return i2s_set_pin(I2S_NUM_0, &pins) == ESP_OK;
}

bool audioInit() {
    // Created first so the moment getters are safe even if the rest fails
    momentLock = xSemaphoreCreateMutex();
    commandQueue = xQueueCreate(8, sizeof(Command));
    suspendDone = xSemaphoreCreateBinary();
    moments = (Moment *)ps_calloc(MAX_MOMENTS, sizeof(Moment));
    if (!moments) {
        Serial.println("Failed to allocate the moment list");
        return false;
    }

    Preferences prefs;
    prefs.begin("zvukopis", true);
    gainSetting = prefs.getInt("gain", GAIN_AUTO);
    maxSpeedSetting = prefs.getInt("vmax", 3);
    rampSetting = constrain(prefs.getInt("vramp", RAMP_NORMAL), 0, RAMP_COUNT - 1);
    holdSetting = prefs.getInt("vhold", 0) != 0;
    autoNormalize = prefs.getBool("autonorm", false);
    speakerMode = constrain((int)prefs.getUChar("spk", SPEAKER_OPTIMIZED), 0, SPEAKER_MODE_COUNT - 1);
    detectorGainSetting = prefs.getInt("dgain", GAIN_AUTO);
    if (detectorGainSetting != GAIN_AUTO) detectorGainSetting = constrain((int)detectorGainSetting, MIN_GAIN_DB, MAX_GAIN_DB);
    detectorMode = constrain(prefs.getInt("dmode", DETECT_HETERODYNE), 0, DETECT_MODES - 1);
    detectorKHz = constrain(prefs.getInt("dkhz", DETECT_KHZ_DEFAULT), DETECT_KHZ_MIN, DETECT_KHZ_MAX);
    detectorSlower = constrain(prefs.getInt("dslow", DETECT_SLOWER_DEFAULT), 0, DETECT_SLOWER_COUNT - 1);
    {
        TiltSettings saved;
        if (prefs.getBytesLength("tilt") == sizeof(saved) && prefs.getBytes("tilt", &saved, sizeof(saved)) == sizeof(saved)) tiltSettings = saved;
    }
    if (gainSetting != GAIN_AUTO && gainSetting < MIN_GAIN_DB) gainSetting = MIN_GAIN_DB; // saved by a firmware that allowed less
    prefs.end();

    pinMode(PA_ENABLE_PIN, OUTPUT);
    digitalWrite(PA_ENABLE_PIN, LOW);

    if (storageInit()) loadCardMoments();

    // Start I2S first so the codec sees MCLK while it is configured
    if (!i2sInit()) {
        Serial.println("I2S init failed");
        return false;
    }
    if (!codecInit() && !codecInit()) {
        Serial.println("ES8311 codec init failed");
        return false;
    }
    running = true;
    idleSince = millis();
    ring = (int16_t *)ps_malloc(RING_SAMPLES * sizeof(int16_t));
    firstBlock = xSemaphoreCreateBinary();
    readerIdle = xSemaphoreCreateBinary();
    // The reader only seeks and reads (see nextFile), which leaves about 1 KB
    // of these 4 KB free even while the card driver reports an error
    if (!ring || !firstBlock || !readerIdle ||
        xTaskCreatePinnedToCore(readerTask, "reader", 4096, NULL, 2, &readerTaskHandle, 1) != pdPASS) { // core 1, with the SD writer
        readerTaskHandle = nullptr;
        Serial.println("Can't set up playback from the SD card");
    }
    // 8 KB: saving builds the WAV header and card paths on this stack, and the
    // card's long-file-name code adds its own buffers
    if (!commandQueue || !suspendDone || xTaskCreatePinnedToCore(audioTask, "audio", 8192, NULL, 5, NULL, 0) != pdPASS) {
        Serial.println("Can't start the audio task");
        audioStandby(); // nobody will use the codec
        return false;
    }
    ready = true;
    return true;
}

// Without the audio task a request would sit in the queue for good, and keep
// the chip from its light sleep: it is dropped
static void sendCommand(CommandType type, int arg = 0, int arg2 = 0) {
    if (!ready) return;
    Command cmd = {type, arg, arg2};
    xQueueSend(commandQueue, &cmd, 0);
}

// The number of the moment at this place in the list, as the caller sees it now
static bool numberAt(int index, int &number) {
    bool found = false;
    xSemaphoreTake(momentLock, portMAX_DELAY);
    if (index >= 0 && index < momentTotal) {
        number = moments[index].number;
        found = true;
    }
    xSemaphoreGive(momentLock);
    return found;
}

void audioStartRecording(uint32_t seconds, uint16_t series) { sendCommand(CMD_RECORD_START, seconds, series); }
void audioMergeSeries(uint16_t series) {
    if (!series || !ready) return;
    mergesWaiting = mergesWaiting + 1;
    Command cmd = {CMD_MERGE, series, 0};
    if (xQueueSend(commandQueue, &cmd, 0) != pdTRUE) mergesWaiting = mergesWaiting - 1; // not taken: nobody waits for it
}
bool audioMerging() { return mergesWaiting > 0; }
void audioStopRecording() { sendCommand(CMD_RECORD_STOP); }
void audioCancelRecording() { sendCommand(CMD_RECORD_CANCEL); }
void audioPlay(int index) {
    int number;
    if (numberAt(index, number)) sendCommand(CMD_PLAY, number);
}
void audioStopPlayback() { sendCommand(CMD_STOP_PLAYBACK); }
void audioDelete(int index) {
    int number;
    if (numberAt(index, number)) sendCommand(CMD_DELETE, number);
}
void audioDeleteNumber(int number) { sendCommand(CMD_DELETE, number); }
void audioRecheckCard() { sendCommand(CMD_RECHECK_CARD); }
void audioSelfTest() { sendCommand(CMD_SELF_TEST); }
void audioEqTest(bool on) {
    if (on && !eqTesting) {
        eqChoice = 1;
        eqWanted = true;
        sendCommand(CMD_SELF_TEST);
    } else if (!on && eqTesting) eqStop = true;
}
bool audioEqTestActive() { return eqTesting || eqWanted; }
int audioEqTestChoice() { return eqChoice; }
#ifdef SPEAKER_EQ_TEST
static int eqTestCount();
#else
static int eqTestCount() { return 1; }
#endif
int audioEqTestCount() { return eqTestCount(); }
void audioEqTestChoose(int step) { eqChoice = (eqChoice + step + eqTestCount()) % eqTestCount(); }
const char *audioEqTestName() {
#ifdef SPEAKER_EQ_TEST
    return eqTestName(eqChoice);
#else
    return "";
#endif
}

void audioSpeakerSweep() {
    sweepWanted = true;
    sendCommand(CMD_SELF_TEST);
}
void audioStartUsbMic() { sendCommand(CMD_USB_MIC); }

bool audioDetectorAvailable() { return ready && SAMPLE_RATE >= 96000; }
void audioDetectorStart() { sendCommand(CMD_DETECTOR, 1); }
void audioDetectorStop() { sendCommand(CMD_DETECTOR, 0); }
int audioDetectorMode() { return detectorMode; }
int audioDetectorKHz() { return detectorKHz; }
int audioDetectorSlower() { return DETECT_SLOWER[detectorSlower]; }
void audioDetectorSetMode(int mode) { detectorMode = constrain(mode, 0, DETECT_MODES - 1); }
void audioDetectorIgnore(bool on) { detectorIgnore = on; }
void audioDetectorStep(int direction) {
    if (detectorMode == DETECT_HETERODYNE) detectorKHz = constrain(detectorKHz + direction, DETECT_KHZ_MIN, DETECT_KHZ_MAX);
    else detectorSlower = constrain(detectorSlower + direction, 0, DETECT_SLOWER_COUNT - 1);
}
void audioSetDetectorGain(int db) {
    detectorGainSetting = db; // taken up when it next starts to listen
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putInt("dgain", db);
    prefs.end();
}
int audioDetectorGain() { return detectorGainSetting; }
void audioDetectorRecord(bool on) { sendCommand(CMD_DETECTOR_RECORD, on); }
bool audioDetectorRecording() { return detectorRecording; }
void audioDetectorSave() {
    Preferences prefs;
    prefs.begin("zvukopis", false);
    if (prefs.getInt("dmode", DETECT_HETERODYNE) != detectorMode) prefs.putInt("dmode", detectorMode);
    if (prefs.getInt("dkhz", DETECT_KHZ_DEFAULT) != detectorKHz) prefs.putInt("dkhz", detectorKHz);
    if (prefs.getInt("dslow", DETECT_SLOWER_DEFAULT) != detectorSlower) prefs.putInt("dslow", detectorSlower);
    prefs.end();
}

void audioSetTag(int index, int tag) {
    int number;
    if (numberAt(index, number)) sendCommand(CMD_TAG, number, tag);
}
void audioClearTagsAbove(int count) { sendCommand(CMD_TAGS_ABOVE, count); }
void audioSpeedHold(int direction) {
    if (direction != 0 && speedDirection == 0) speedAtPress = speed;
    speedDirection = direction;
}
void audioResume() {
    if (ready) sendCommand(CMD_RESUME);
}

void audioNormalize(int index) {
    int number;
    if (numberAt(index, number)) sendCommand(CMD_NORMALIZE, number);
}

void audioSetAutoNormalize(bool on) {
    autoNormalize = on;
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putBool("autonorm", on);
    prefs.end();
}

bool audioAutoNormalize() { return autoNormalize; }

int audioNormalizing(float *progress) {
    int number = normalizeNumber;
    if (progress) *progress = number ? storageNormalizeProgress() : 0;
    return number;
}

bool audioNormalizeWaiting(int number) {
    if (normalizeNumber == number) return true;
    bool waiting = false;
    xSemaphoreTake(momentLock, portMAX_DELAY);
    for (int i = 0; i < normalizeWaitingCount; i++) waiting = waiting || normalizeQueue[i] == number;
    xSemaphoreGive(momentLock);
    return waiting;
}

TiltSettings audioTiltSettings() { return tiltSettings; }

void audioSetTiltSettings(const TiltSettings &settings) {
    tiltSettings = settings;
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putBytes("tilt", &settings, sizeof(settings));
    prefs.end();
}

bool audioTiltEnabled() {
    return motionAvailable() && (tiltSettings.role[0] != TILT_OFF || tiltSettings.role[1] != TILT_OFF);
}

void audioSpeedTilt(bool on) {
    if (on) {
        if (state != AUDIO_PLAYING || !audioTiltEnabled()) return;
        motionZero();
        tiltUsed = false;
    }
    tiltOn = on;
}
bool audioTiltUsed() { return tiltUsed; }
void audioSpeedTap() {
    restoreSpeed = true;
    returning = true;
}

void audioSetVarispeed(int maxSpeed, int ramp, int hold) {
    if (maxSpeed > 0) maxSpeedSetting = constrain(maxSpeed, 1, 8);
    if (ramp >= 0) rampSetting = constrain(ramp, 0, RAMP_COUNT - 1);
    if (hold >= 0) holdSetting = hold != 0;
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putInt("vmax", maxSpeedSetting);
    prefs.putInt("vramp", rampSetting);
    prefs.putInt("vhold", holdSetting ? 1 : 0);
    prefs.end();
}

int audioVarispeedMax() { return maxSpeedSetting; }
int audioVarispeedRamp() { return rampSetting; }
bool audioVarispeedHold() { return holdSetting; }

const char *varispeedRampName(int ramp) {
    static const char *const names[RAMP_COUNT] = {"gentle", "normal", "quick"};
    return names[constrain(ramp, 0, RAMP_COUNT - 1)];
}

void audioSetMicGain(int db) {
    gainSetting = db;
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putInt("gain", db);
    prefs.end();
    sendCommand(CMD_GAIN, db);
}

int audioMicGainSetting() { return gainSetting; }
int audioMicGain() { return gainNow; }

void audioFormatCard() {
    formatResult = ready ? 0 : -1; // with nobody to do it, the answer is known at once
    sendCommand(CMD_FORMAT);
}

int audioFormatResult() { return formatResult; }

void audioSuspend() {
    if (!ready) return; // nothing runs that could be suspended, and nobody would answer
    xSemaphoreTake(suspendDone, 0);
    sendCommand(CMD_SUSPEND);
    // Waits for the audio task, which may be saving a long recording first
    if (xSemaphoreTake(suspendDone, pdMS_TO_TICKS(15000)) != pdTRUE) Serial.println("Audio suspend timed out");
}

bool audioAsleep() { return !running && uxQueueMessagesWaiting(commandQueue) == 0 && !normalizePending(); }

AudioState audioState() { return state; }

bool audioReady() { return ready; }
bool audioListFull() { return momentTotal >= MAX_MOMENTS; }
AudioNotice audioNotice(uint32_t &since) {
    since = noticeSince;
    return notice;
}

float audioRecordingSeconds() {
    return state == AUDIO_RECORDING || state == AUDIO_SAVING ? (float)scratchLength / SAMPLE_RATE : 0;
}

float audioRecordingLimitSeconds() { return (float)recordLimit / SAMPLE_RATE; }

int audioPlayingIndex() { return playingIndex; }

float audioPlaybackSeconds() {
    return state == AUDIO_PLAYING ? (float)(playPos / playRate) : 0;
}

float audioPlaybackSpeed() { return state == AUDIO_PLAYING ? speed : 1; }

float audioSecondsLeft() { return (float)samplesLeft() / SAMPLE_RATE; }

float audioLongestRecording() { return (float)recordableSamples() / SAMPLE_RATE; }

bool audioUsingSdCard() { return storageAvailable(); }

int momentCount() { return momentTotal; }

void momentName(const Moment &moment, char *buf, size_t len) {
    snprintf(buf, len, moment.anonymous ? "Anonymous moment %d" : moment.timelapse ? "Timelapse %d" : moment.ultrasonic ? "Ultrasonic moment %d" : moment.series ? "Timelapse part %d" : "Moment %d",
             moment.count ? (int)moment.count : moment.number);
}

bool momentGet(int index, Moment &out) {
    bool found = false;
    xSemaphoreTake(momentLock, portMAX_DELAY);
    if (index >= 0 && index < momentTotal) {
        out = moments[index];
        found = true;
    }
    xSemaphoreGive(momentLock);
    return found;
}

uint32_t momentListVersion() { return listVersion; }
