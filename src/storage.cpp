#include "storage.h"

#include "config.h"

#include <Arduino.h>
#include <atomic>
#include <Preferences.h>
#include <SD_MMC.h>
#include <driver/sdmmc_host.h>
#include <sdmmc_cmd.h>
#include <diskio_impl.h>
#include <diskio_sdmmc.h>
#include <ff.h>
#include <fcntl.h>
#include <unistd.h>

// Same wiring as Waveshare's SD examples
static const int SD_CLK_PIN = 16;
static const int SD_CMD_PIN = 17;
static const int SD_D0_PIN = 15;
static const int SD_D1_PIN = 7;
static const int SD_D2_PIN = 8;
static const int SD_D3_PIN = 18;

static const char *MOUNT_POINT = "/sdcard";
static const char *MOMENT_DIR = "/moments";
static const char *ANONYMOUS_DIR = "anonymous"; // in it: the plain files of anonymous mode
static const size_t PLAIN_HEADER_BYTES = 12 + (8 + 16) + 8;
static const uint32_t MOMENT_CHUNK_VERSION = 2;
// A flag in the chunk's version field, which nothing reads as a number: the
// chunk has no byte left, and the header's size is fixed
static const uint32_t CHUNK_NORMALIZED = 0x10000;
static const uint32_t CHUNK_ULTRASONIC = 0x20000; // another: recorded in the ultrasound mode
static const uint32_t CHUNK_TIMELAPSE = 0x40000;  // the merged recordings of a timelapse
// The top 13 bits: the series of a recording that waits to be merged
// (Moment.series). An ultrasonic moment or a timelapse is never one of those,
// and has its own number there (Moment.count)
static const int CHUNK_SERIES_SHIFT = 19;
// ... and bits 2 to 15, which no firmware has read as part of the version:
// the number in the name of any other moment (Moment.count)
static const int CHUNK_COUNT_SHIFT = 2;
static const uint32_t CHUNK_COUNT_MASK = 0x3FFF;
static uint32_t chunkFlags(const Moment &moment) {
    bool own = moment.ultrasonic || moment.timelapse;
    return (moment.normalized ? CHUNK_NORMALIZED : 0) | (moment.ultrasonic ? CHUNK_ULTRASONIC : 0) | (moment.timelapse ? CHUNK_TIMELAPSE : 0) |
           ((uint32_t)((own ? moment.count : moment.series) & 0x1FFF) << CHUNK_SERIES_SHIFT) |
           (own ? 0 : (moment.count & CHUNK_COUNT_MASK) << CHUNK_COUNT_SHIFT);
}

static bool mounted = false;
static bool cardLent = false; // handed out for raw access (the USB card reader), until the restart that ends it
static CardState cardState = SD_ABSENT;
static volatile uint32_t mounts = 0; // mounted or let go so many times (storageMounts)
static uint64_t freeBytes = 0, totalBytes = 0;

// "zvkp" chunk payload: what the list needs, so it can be built from headers alone
struct __attribute__((packed)) MomentChunk {
    uint32_t version;
    int32_t number;
    int64_t recordedAt; // UTC, 0 if unknown
    float gain;
    uint8_t waveform[WAVEFORM_BINS];
    uint8_t tag;      // since version 2
    uint16_t startMs; // since version 2
};

struct __attribute__((packed)) WavFormat {
    uint16_t audioFormat; // 1 = PCM
    uint16_t channels;
    uint32_t sampleRate;
    uint32_t byteRate;
    uint16_t blockAlign;
    uint16_t bitsPerSample;
};

// Broadcast Wave "bext" chunk (EBU Tech 3285). Its TimeReference is the
// time-of-day timecode DAWs use to place a recording on their timeline.
struct __attribute__((packed)) BextChunk {
    char description[256];
    char originator[32];
    char originatorReference[32];
    char originationDate[10]; // yyyy-mm-dd
    char originationTime[8];  // hh:mm:ss
    uint32_t timeReferenceLow; // samples since local midnight
    uint32_t timeReferenceHigh;
    uint16_t version;
    uint8_t umid[64];
    int16_t loudness[5];
    uint8_t reserved[180];
};

static const uint32_t EXTRA_PADDED = sizeof(MomentChunk) + (sizeof(MomentChunk) & 1); // RIFF chunks are word aligned
static_assert(sizeof(BextChunk) == 602, "bext is 602 bytes before the coding history");
static_assert(WAV_HEADER_BYTES == 12 + (8 + sizeof(WavFormat)) + (8 + sizeof(BextChunk)) + (8 + EXTRA_PADDED) + 8,
              "WAV_HEADER_BYTES is out of date");
static_assert(WAV_HEADER_BYTES % sizeof(int16_t) == 0, "the writer counts the header in samples");

static sdmmc_card_t *openRawCard(bool quiet = false);
static bool streamReady();
static void renameToMatch(Moment &moment);

// The card's file table keeps, for every file and folder, when it was made
// and when it was last written. While a file of anonymous mode is being made
// or changed it gets 1980-01-01 instead, the first date the table can hold.
// The linker sends the file system's question for the time here (--wrap in
// platformio.ini).
static std::atomic<int> unstamped{0};
struct Unstamped {
    bool on;
    explicit Unstamped(bool on) : on(on) { if (on) unstamped++; }
    ~Unstamped() { if (on) unstamped--; }
};
extern "C" uint32_t __real_get_fattime(void);
extern "C" uint32_t __wrap_get_fattime(void) { return unstamped > 0 ? (1u << 21) | (1u << 16) : __real_get_fattime(); }

size_t storageHeaderBytes(const Moment &moment) { return moment.anonymous ? PLAIN_HEADER_BYTES : WAV_HEADER_BYTES; }

static void folderPath(char *buf, size_t len, const Moment &moment) {
    if (moment.folder[0]) snprintf(buf, len, "%s/%s", MOMENT_DIR, moment.folder);
    else snprintf(buf, len, "%s", MOMENT_DIR); // files from before the day folders
}

static void momentPath(char *buf, size_t len, const Moment &moment) {
    char folder[32];
    folderPath(folder, sizeof(folder), moment);
    snprintf(buf, len, "%s/%s", folder, moment.fileName);
}

// "_nature": the category's name, lower case, anything but letters and digits as "-"
static void tagSuffix(const Moment &moment, char *buf, size_t len) {
    buf[0] = 0;
    if (moment.tag == TAG_NONE || len < 3) return;
    Category c = configCategory(moment.tag);
    size_t n = 0;
    buf[n++] = '_';
    bool dash = false;
    for (const char *p = c.name; *p && n < len - 1; p++) {
        if (isalnum((uint8_t)*p)) {
            buf[n++] = tolower((uint8_t)*p);
            dash = false;
        } else if (!dash) {
            buf[n++] = '-';
            dash = true;
        }
    }
    if (n > 1 && buf[n - 1] == '-') n--;
    buf[n] = 0;
    if (n == 1) buf[0] = 0; // a name with nothing usable in it
}

void storageMomentFileName(const Moment &moment, char *buf, size_t len) {
    if (moment.anonymous) {
        snprintf(buf, len, "%04d.wav", moment.count ? (int)moment.count : moment.number);
        return;
    }
    char base[24], suffix[CATEGORY_NAME_LEN + 2];
    if (moment.recordedAt) {
        tm local;
        localtime_r(&moment.recordedAt, &local);
        strftime(base, sizeof(base), "%Y-%m-%dT%H-%M-%S", &local);
    } else {
        snprintf(base, sizeof(base), "MOMENT_%04d", moment.number);
    }
    tagSuffix(moment, suffix, sizeof(suffix));
    snprintf(buf, len, "%s%s%s.wav", base, moment.timelapse ? "_timelapse" : moment.ultrasonic ? "_ultrasonic" : "", suffix);
}

// The day's folder and a file name from the time and tag, made unique if taken
static void chooseFileName(Moment &moment) {
    if (moment.anonymous) { // the next free number in the folder of its own
        strlcpy(moment.folder, ANONYMOUS_DIR, sizeof(moment.folder));
        char folder[32], path[96];
        folderPath(folder, sizeof(folder), moment);
        if (!SD_MMC.exists(folder)) SD_MMC.mkdir(folder);
        for (int tries = 0; tries < 10000; tries++) {
            storageMomentFileName(moment, moment.fileName, sizeof(moment.fileName));
            momentPath(path, sizeof(path), moment);
            if (!SD_MMC.exists(path)) break;
            moment.count++; // a file the list doesn't hold has that name
        }
        return;
    }
    if (moment.recordedAt) {
        tm local;
        localtime_r(&moment.recordedAt, &local);
        strftime(moment.folder, sizeof(moment.folder), "%Y-%m-%d", &local);
    } else {
        strlcpy(moment.folder, "undated", sizeof(moment.folder));
    }
    char folder[32], path[96];
    folderPath(folder, sizeof(folder), moment);
    if (!SD_MMC.exists(folder)) SD_MMC.mkdir(folder);
    storageMomentFileName(moment, moment.fileName, sizeof(moment.fileName));
    momentPath(path, sizeof(path), moment);
    if (SD_MMC.exists(path)) {
        char *dot = strrchr(moment.fileName, '.');
        if (dot) snprintf(dot, sizeof(moment.fileName) - (dot - moment.fileName), "_%d.wav", moment.number);
    }
}

static void updateSpace() {
    totalBytes = SD_MMC.totalBytes();
    freeBytes = totalBytes - SD_MMC.usedBytes();
}

static bool mountCard() {
    SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN, SD_D1_PIN, SD_D2_PIN, SD_D3_PIN);
    mounted = SD_MMC.begin(MOUNT_POINT, false);
    if (!mounted) return false;
    mounts = mounts + 1;
    cardState = SD_MOUNTED;
    if (!SD_MMC.exists(MOMENT_DIR)) SD_MMC.mkdir(MOMENT_DIR);
    updateSpace();
    Serial.printf("SD card mounted: %llu MB, %llu MB free\n", SD_MMC.cardSize() >> 20, freeBytes >> 20);
    // What recording onto the card needs is made now, not when the first
    // recording starts: later the web interface may be up, and the radio
    // lives on the same internal RAM as the write buffer
    if (!streamReady()) Serial.println("[storage] no memory for recording onto the SD card");
    return true;
}

// A card that answers but didn't mount
static void cardUnreadable(const sdmmc_card_t *card) {
    cardState = SD_UNREADABLE;
    Serial.printf("SD card found (%llu MB) but its file system can't be read (exFAT?): format it in Settings\n",
                  (uint64_t)card->csd.capacity * card->csd.sector_size >> 20);
}

bool storageInit() {
    if (mountCard()) return true;
    sdmmc_card_t *card = openRawCard();
    if (card) {
        cardUnreadable(card);
        sdmmc_host_deinit();
    } else {
        cardState = SD_ABSENT;
        Serial.println("No SD card, moments are kept in memory only");
    }
    return false;
}

bool storageAvailable() { return mounted; }

static volatile int8_t anonymous = -1; // not read yet
bool storageAnonymous() {
    if (anonymous < 0) {
        Preferences prefs;
        prefs.begin("zvukopis", true);
        anonymous = prefs.getBool("anon", false);
        prefs.end();
    }
    return anonymous > 0;
}
void storageSetAnonymous(bool on) {
    anonymous = on;
    Preferences prefs;
    prefs.begin("zvukopis", false);
    prefs.putBool("anon", on);
    prefs.end();
}

bool storageRecheck() {
    if (cardLent) return false;
    if (mounted) {
        // The folder has been there since the mount, so a no can only mean that the card doesn't answer
        if (SD_MMC.exists(MOMENT_DIR)) return false;
        Serial.println("[storage] the SD card has stopped answering: starting it again");
        SD_MMC.end();
        mounted = false;
        mounts = mounts + 1;
        cardState = SD_ABSENT;
        storageInit();
        return true;
    }
    // An empty slot fails this first step quickly, and only a card that
    // answers is worth the longer try at mounting it
    sdmmc_card_t *card = openRawCard(true);
    if (!card) {
        cardState = SD_ABSENT;
        return false;
    }
    sdmmc_host_deinit();
    if (mountCard()) return true;
    if (cardState != SD_UNREADABLE) cardUnreadable(card);
    return false;
}

CardState storageCardState() { return cardState; }
uint32_t storageMounts() { return mounts; }

uint64_t storageFreeBytes() { return mounted ? freeBytes : 0; }
uint64_t storageTotalBytes() { return mounted ? totalBytes : 0; }

static uint8_t *putChunkHeader(uint8_t *p, const char *id, uint32_t size) {
    memcpy(p, id, 4);
    memcpy(p + 4, &size, 4);
    return p + 8;
}

size_t storageWavHeader(const Moment &moment, uint8_t *buf) {
    uint32_t dataSize = moment.length * sizeof(int16_t);
    uint8_t *p = buf;
    p = putChunkHeader(p, "RIFF", storageHeaderBytes(moment) - 8 + dataSize);
    memcpy(p, "WAVE", 4);
    p += 4;

    WavFormat fmt = {1, 1, SAMPLE_RATE, SAMPLE_RATE * 2, 2, 16};
    p = putChunkHeader(p, "fmt ", sizeof(fmt));
    memcpy(p, &fmt, sizeof(fmt));
    p += sizeof(fmt);
    if (moment.anonymous) { // the format and the samples, nothing else
        p = putChunkHeader(p, "data", dataSize);
        return p - buf;
    }

    BextChunk bext = {};
    char name[32];
    momentName(moment, name, sizeof(name));
    if (moment.micGainDb) {
        snprintf(bext.description, sizeof(bext.description), "Zvukopis %s; mic gain %d dB%s; %d Hz 16-bit", name,
                 moment.micGainDb, moment.micGainAuto ? " (auto)" : "", SAMPLE_RATE);
    } else { // a recording found again without its header: what gain it was made with is not known
        snprintf(bext.description, sizeof(bext.description), "Zvukopis %s; %d Hz 16-bit", name, SAMPLE_RATE);
    }
    strncpy(bext.originator, "Zvukopis", sizeof(bext.originator));
    snprintf(bext.originatorReference, sizeof(bext.originatorReference), "zvukopis-%04d", moment.number);
    if (moment.recordedAt) {
        tm local;
        localtime_r(&moment.recordedAt, &local);
        char date[11], time[9];
        strftime(date, sizeof(date), "%Y-%m-%d", &local);
        strftime(time, sizeof(time), "%H:%M:%S", &local);
        memcpy(bext.originationDate, date, 10);
        memcpy(bext.originationTime, time, 8);
        uint64_t ms = (uint64_t)(local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec) * 1000 + moment.startMs;
        uint64_t samples = ms * SAMPLE_RATE / 1000;
        bext.timeReferenceLow = (uint32_t)samples;
        bext.timeReferenceHigh = (uint32_t)(samples >> 32);
    }
    bext.version = 1;
    p = putChunkHeader(p, "bext", sizeof(bext));
    memcpy(p, &bext, sizeof(bext));
    p += sizeof(bext);

    MomentChunk extra = {MOMENT_CHUNK_VERSION | chunkFlags(moment), moment.number, moment.recordedAt, moment.gain};
    memcpy(extra.waveform, moment.waveform, WAVEFORM_BINS);
    extra.tag = moment.tag;
    extra.startMs = moment.startMs;
    p = putChunkHeader(p, "zvkp", sizeof(extra));
    memset(p, 0, EXTRA_PADDED);
    memcpy(p, &extra, sizeof(extra));
    p += EXTRA_PADDED;

    p = putChunkHeader(p, "data", dataSize);
    return p - buf;
}

bool storageSaveMoment(Moment &moment, const int16_t *samples) {
    if (!mounted) return false;
    Unstamped plain(moment.anonymous);
    chooseFileName(moment);
    char path[96];
    momentPath(path, sizeof(path), moment);
    File f = SD_MMC.open(path, FILE_WRITE);
    if (!f) {
        Serial.printf("Can't create %s\n", path);
        return false;
    }

    uint8_t header[WAV_HEADER_BYTES];
    size_t headerSize = storageWavHeader(moment, header);
    uint32_t dataSize = moment.length * sizeof(int16_t);
    f.write(header, headerSize);
    size_t written = f.write((const uint8_t *)samples, dataSize);
    f.close();

    if (written != dataSize) {
        Serial.printf("Short write to %s (%u of %u bytes)\n", path, written, dataSize);
        SD_MMC.remove(path);
        moment.fileName[0] = 0;
        updateSpace();
        return false;
    }
    moment.dataOffset = headerSize;
    updateSpace(); // from the file system: an open file's size reads as 0 until it is closed
    return true;
}

// --- Recording straight onto the card ---

static const size_t RING_SAMPLES = 4 * SAMPLE_RATE; // 4 s of slack for the card's pauses
static const size_t WRITE_SAMPLES = 8192; // 16 KB per write (85 ms at 96 kHz): internal RAM, which the radio needs too
// The card driver sends a block in one go only from a buffer on a 4-byte
// boundary, and the file system hands it whole sectors only when the file
// stands at a sector boundary; anything else goes out one sector at a time,
// through a copy. After the 762-byte header every block would miss both. So
// the first block is shorter by the header: it brings the file to 16 KB, and
// each later one starts at a multiple of that, straight from the write buffer.
static size_t streamHeaderBytes = WAV_HEADER_BYTES; // of the file being recorded: 44 in anonymous mode
static bool streamUnstamped = false;                // ... and the card's file table gets no time for it
// A file's length and its place on the card reach the card only with a sync.
// This often, so that a power cut costs the last seconds and no more.
static const size_t SYNC_SAMPLES = 5 * SAMPLE_RATE;
static int16_t *ring = nullptr;                     // PSRAM
static size_t ringSamples = 0;                      // its size: RING_SAMPLES, or less when PSRAM could not give that
static int16_t *writeBuffer = nullptr;              // internal RAM, which the card driver can DMA from
static volatile size_t ringHead = 0, ringTail = 0;  // in samples: head moved by the audio task, tail by the writer
static File streamFile;
// streamOpen: the file is the writer's to write to. The audio task sets it
// once the file is ready and clears it before touching the file again.
static volatile bool streamOpen = false, streaming = false, drainWanted = false, streamFailed = false;
static volatile size_t streamWritten = 0, streamSynced = 0, streamDropped = 0;
static TaskHandle_t writerTask = nullptr;
static SemaphoreHandle_t streamDrained;

static size_t ringAvailable() {
    size_t h = ringHead, t = ringTail;
    return h >= t ? h - t : ringSamples - t + h;
}

// Nothing here opens a file or looks one up by name: those calls go deepest
// into the card code, and this task's stack is sized for writing only
static void writerLoop(void *) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        bool finishing = !streaming;
        while (streamOpen && !streamFailed) {
            bool first = streamWritten == 0;
            size_t block = first ? WRITE_SAMPLES - streamHeaderBytes / sizeof(int16_t) : WRITE_SAMPLES;
            size_t available = ringAvailable();
            if (available == 0 || (available < block && !finishing)) break;
            size_t n = min(available, block), tail = ringTail;
            for (size_t i = 0; i < n; i++) writeBuffer[i] = ring[(tail + i) % ringSamples];
            size_t wrote = streamFile.write((const uint8_t *)writeBuffer, n * sizeof(int16_t)) / sizeof(int16_t);
            ringTail = (tail + wrote) % ringSamples;
            streamWritten += wrote;
            if (wrote < n) {
                Serial.println("Writing to the SD card failed; the recording stops here");
                streamFailed = true;
            } else if (!streamFailed && (first || streamWritten - streamSynced >= SYNC_SAMPLES)) {
                // After the first block this also empties the C library's own
                // buffer, which took the end of that block; whole blocks pass it by.
                // Not once End has given up waiting for this task: the file is its then.
                streamFile.flush();
                streamSynced = streamWritten;
            }
        }
        if (finishing && drainWanted && (ringAvailable() == 0 || streamFailed)) {
            drainWanted = false;
            xSemaphoreGive(streamDrained);
        }
    }
}

// The ring, the write buffer and the writer task serve every recording onto
// the card. False when one of them can't be had.
static bool streamReady() {
    // The full four seconds when PSRAM has them. When moments held in memory
    // have filled it (a card put in after a start without one), a shorter
    // ring: a slow card may then cost samples, where no ring at all refused
    // every recording. Called only while no recording runs, so the size is
    // the writer's to rely on for a whole recording; a short ring is traded
    // for a full one as soon as there is room.
    if (ring && ringSamples < RING_SAMPLES && !streamOpen) {
        int16_t *full = (int16_t *)ps_malloc(RING_SAMPLES * sizeof(int16_t));
        if (full) {
            free(ring);
            ring = full;
            ringSamples = RING_SAMPLES;
        }
    }
    for (size_t want = RING_SAMPLES; !ring && want >= SAMPLE_RATE / 2; want /= 2) {
        ring = (int16_t *)ps_malloc(want * sizeof(int16_t));
        if (ring) ringSamples = want;
    }
    if (!writeBuffer) writeBuffer = (int16_t *)heap_caps_malloc(WRITE_SAMPLES * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!streamDrained) streamDrained = xSemaphoreCreateBinary();
    if (!ring || !writeBuffer || !streamDrained) return false;
    // Core 1: core 0 has the radio and the audio
    if (!writerTask && xTaskCreatePinnedToCore(writerLoop, "sdwriter", 4096, NULL, 2, &writerTask, 1) != pdPASS) writerTask = nullptr;
    return writerTask != nullptr;
}

bool storageStreamBegin(Moment &moment) {
    if (!mounted || !streamReady()) return false;
    Unstamped plain(moment.anonymous); // until this returns; from then to the end of the recording, streamUnstamped
    chooseFileName(moment);
    char path[96];
    momentPath(path, sizeof(path), moment);
    streamFile = SD_MMC.open(path, FILE_WRITE);
    if (!streamFile) {
        Serial.printf("Can't create %s\n", path);
        moment.fileName[0] = 0;
        return false;
    }
    streamHeaderBytes = storageHeaderBytes(moment);
    // The header goes in at once and is synced, so that the file is a moment
    // file from its first second, whatever happens to the power. It says the
    // longest a recording can be: a file cut off is known at the next start
    // by a header that says more than the file holds, and gets its real
    // length then (storageLoadMoments). Gain 0 marks it as not analysed.
    Moment provisional = moment;
    provisional.length = (size_t)MAX_RECORDING_SECONDS * SAMPLE_RATE;
    provisional.gain = 0;
    size_t headerSize = storageWavHeader(provisional, (uint8_t *)writeBuffer); // the writer is idle, its buffer is free
    bool written = streamFile.write((const uint8_t *)writeBuffer, headerSize) == headerSize;
    streamFile.flush();
    if (!written || streamFile.size() != headerSize) { // the size as the card's folder has it now
        Serial.printf("Can't write to %s\n", path);
        streamFile.close();
        SD_MMC.remove(path);
        moment.fileName[0] = 0;
        return false;
    }
    xSemaphoreTake(streamDrained, 0); // a late answer from a writer that was given up on
    ringHead = ringTail = 0;
    streamWritten = streamSynced = streamDropped = 0;
    streamFailed = drainWanted = false;
    if (moment.anonymous) {
        unstamped++;
        streamUnstamped = true;
    }
    streamOpen = true;
    streaming = true;
    return true;
}

size_t storageStreamWrite(const int16_t *samples, size_t n) {
    if (!streaming) return 0;
    size_t room = ringSamples - 1 - ringAvailable();
    size_t take = min(n, room);
    size_t head = ringHead;
    for (size_t i = 0; i < take; i++) ring[(head + i) % ringSamples] = samples[i];
    ringHead = (head + take) % ringSamples;
    streamDropped += n - take;
    if (writerTask) xTaskNotifyGive(writerTask);
    return take;
}

bool storageStreamFailed() { return streamFailed; }

bool storageStreamEnd(Moment &moment) {
    if (!streaming) return false;
    streaming = false;
    drainWanted = true;
    xTaskNotifyGive(writerTask);
    if (xSemaphoreTake(streamDrained, pdMS_TO_TICKS(10000)) != pdTRUE) {
        Serial.println("The SD card writer didn't finish in time");
        streamFailed = true; // what it is stuck on is given up, like a write that failed
    }
    streamOpen = false;
    if (!streamFailed) {
        // The last, short block may still sit in the C library's buffer: a
        // card with no room left for it shows that only now, at the flush
        streamFile.flush();
        if (streamFile.size() != streamHeaderBytes + streamWritten * sizeof(int16_t)) {
            Serial.println("The end of the recording did not reach the SD card");
            streamFailed = true;
        }
    }
    moment.length = streamWritten;
    moment.dataOffset = streamHeaderBytes;
    char path[96];
    momentPath(path, sizeof(path), moment);
    if (streamFailed) {
        // A file handle that has met a card error takes nothing more, though
        // closing it still records the file's length. A fresh one tells how
        // much reached the card, and can take the header: that overwrites
        // what is there and needs no room, so it works on a full card too.
        streamFile.close();
        streamFile = SD_MMC.open(path, "r+");
        size_t fileSize = streamFile ? streamFile.size() : 0;
        moment.length = fileSize > streamHeaderBytes ? (fileSize - streamHeaderBytes) / sizeof(int16_t) : 0;
    }
    bool reached = streamFile, ok = reached && moment.length > 0;
    if (ok) {
        uint8_t *header = (uint8_t *)writeBuffer; // the writer is done with it
        size_t headerSize = storageWavHeader(moment, header);
        // Should this fail, the header stays as Begin wrote it and the next start puts it right
        if (!streamFile.seek(0) || streamFile.write(header, headerSize) != headerSize) Serial.printf("Couldn't finish the header of %s\n", path);
    }
    if (reached) streamFile.close();
    if (streamDropped) Serial.printf("The SD card fell behind: %u samples lost\n", streamDropped);
    if (ok) renameToMatch(moment); // named when the file was made; the first sample may have come in the next second
    else if (reached) storageDeleteMoment(moment); // nothing in it but the header
    if (streamUnstamped) {
        streamUnstamped = false;
        unstamped--;
    }
    updateSpace(); // from the file system: an open file's size reads as 0 until it is closed
    return ok;
}

// Walks the chunks of an open moment file, calling `found` with each chunk's
// id, size and payload position until it returns true. Every step has to lead
// further on inside the file, and a moment file has its samples within its
// first few chunks: a size that says otherwise (a damaged file, or a made-up
// one) ends the walk, which could otherwise go in circles and never end.
static const int MAX_CHUNKS = 32;

template <typename F>
static bool forEachChunk(File &f, F found) {
    char id[4];
    uint32_t size, fileSize = f.size();
    f.seek(0);
    if (f.read((uint8_t *)id, 4) != 4 || memcmp(id, "RIFF", 4) != 0) return false;
    f.read((uint8_t *)&size, 4);
    if (f.read((uint8_t *)id, 4) != 4 || memcmp(id, "WAVE", 4) != 0) return false;
    for (int chunk = 0; chunk < MAX_CHUNKS && f.read((uint8_t *)id, 4) == 4 && f.read((uint8_t *)&size, 4) == 4; chunk++) {
        uint32_t payload = f.position();
        if (found(id, size, payload)) return true;
        uint64_t next = (uint64_t)payload + size + (size & 1);
        if (next + 8 > fileSize || !f.seek((uint32_t)next)) return false;
    }
    return false;
}

// What the start of a file in the moments folder turned out to be
static const int NUMBER_WANTED = INT32_MIN;

enum HeaderKind {
    HEADER_FOREIGN,  // not a moment file
    HEADER_COMPLETE,
    HEADER_CUT_OFF,  // a recording that never got its ending: the header still says more than the file holds
    HEADER_NO_SOUND, // ... and holds no samples at all
};

// Reads the header of one moment file. Accepts only what this firmware writes.
// `plain`: a file without Zvukopis's own chunk is taken too, as one of anonymous mode
static HeaderKind readMomentHeader(File &f, Moment &moment, bool plain = false) {
    bool haveFormat = false, haveExtra = false, cutOff = false;
    moment = {};
    strlcpy(moment.fileName, f.name(), sizeof(moment.fileName));
    bool haveData = forEachChunk(f, [&](const char *id, uint32_t size, uint32_t payload) {
        if (memcmp(id, "fmt ", 4) == 0 && size >= sizeof(WavFormat)) {
            WavFormat fmt;
            f.read((uint8_t *)&fmt, sizeof(fmt));
            haveFormat = fmt.audioFormat == 1 && fmt.channels == 1 && fmt.bitsPerSample == 16 &&
                         fmt.sampleRate >= 8000 && fmt.sampleRate <= 192000;
            moment.sampleRate = fmt.sampleRate;
        } else if (memcmp(id, "zvkp", 4) == 0 && size >= sizeof(MomentChunk)) {
            MomentChunk extra;
            f.read((uint8_t *)&extra, sizeof(extra));
            moment.number = extra.number;
            moment.normalized = (extra.version & CHUNK_NORMALIZED) != 0;
            moment.ultrasonic = (extra.version & CHUNK_ULTRASONIC) != 0;
            moment.timelapse = (extra.version & CHUNK_TIMELAPSE) != 0;
            moment.series = moment.ultrasonic || moment.timelapse ? 0 : extra.version >> CHUNK_SERIES_SHIFT;
            moment.count = moment.ultrasonic || moment.timelapse ? extra.version >> CHUNK_SERIES_SHIFT : (extra.version >> CHUNK_COUNT_SHIFT) & CHUNK_COUNT_MASK;
            moment.recordedAt = extra.recordedAt;
            moment.gain = extra.gain;
            memcpy(moment.waveform, extra.waveform, WAVEFORM_BINS);
            moment.tag = extra.tag <= CATEGORY_MAX ? extra.tag : TAG_NONE;
            moment.startMs = extra.startMs;
            haveExtra = true;
        } else if (memcmp(id, "data", 4) == 0) {
            uint32_t held = f.size() - payload;
            cutOff = size > held;
            moment.dataOffset = payload;
            moment.length = min(size, held) / sizeof(int16_t);
            return true;
        }
        return false;
    });
    if (!haveData || !haveFormat || (!haveExtra && !plain)) return HEADER_FOREIGN;
    if (!haveExtra) {
        moment.anonymous = 1;
        moment.number = NUMBER_WANTED;        // has none of its own: given one once the highest on the card is known
        moment.count = atoi(moment.fileName); // "0007.wav" is Anonymous moment 7
        moment.tag = TAG_NONE;
    }
    if (moment.length == 0) return cutOff ? HEADER_NO_SOUND : HEADER_FOREIGN;
    return cutOff ? HEADER_CUT_OFF : HEADER_COMPLETE;
}

// Firmware from before the header was written first left it as zeros until a
// recording ended. One that never ended has no length on the card either, so
// such a file only turns up again after a repair of the card on a computer.
static bool blankHeader(File &f) {
    if (f.size() <= WAV_HEADER_BYTES || !f.seek(0)) return false;
    uint8_t part[64];
    for (size_t done = 0; done < WAV_HEADER_BYTES; done += sizeof(part)) {
        size_t n = min(sizeof(part), WAV_HEADER_BYTES - done);
        if (f.read(part, n) != n) return false;
        for (size_t i = 0; i < n; i++) {
            if (part[i]) return false;
        }
    }
    return true;
}

// A moment without a header has no number either: it gets one once the
// highest number on the card is known (storageLoadMoments)

// The start time in a moment file's name ("2026-10-28T10-05-15..."), 0 when it has none
static time_t timeFromName(const char *name) {
    tm local = {};
    if (sscanf(name, "%4d-%2d-%2dT%2d-%2d-%2d", &local.tm_year, &local.tm_mon, &local.tm_mday, &local.tm_hour, &local.tm_min,
               &local.tm_sec) != 6) {
        return 0;
    }
    local.tm_year -= 1900;
    local.tm_mon -= 1;
    local.tm_isdst = -1;
    return mktime(&local);
}

// Writes the lengths a cut-off recording really has into its header
static bool writeLengths(const char *path, const Moment &moment) {
    File f = SD_MMC.open(path, "r+");
    if (!f) return false;
    uint32_t dataSize = moment.length * sizeof(int16_t), riffSize = moment.dataOffset - 8 + dataSize;
    bool ok = f.seek(4) && f.write((const uint8_t *)&riffSize, 4) == 4 && f.seek(moment.dataOffset - 4) &&
              f.write((const uint8_t *)&dataSize, 4) == 4;
    f.close();
    return ok;
}

// Writes a whole new header over the first WAV_HEADER_BYTES of a file
static bool writeHeader(const char *path, const Moment &moment) {
    uint8_t *header = (uint8_t *)malloc(WAV_HEADER_BYTES); // not on the stack, which the card code is about to go deep into
    File f = SD_MMC.open(path, "r+");
    bool ok = header && f && f.write(header, storageWavHeader(moment, header)) == WAV_HEADER_BYTES;
    if (f) f.close();
    free(header);
    return ok;
}

// One file of the moments folder into `moment`; false when it isn't a moment.
// A recording that was cut off gets its real length on the way.
static bool loadMoment(File &f, const char *folder, Moment &moment) {
    HeaderKind kind = readMomentHeader(f, moment, strcmp(folder, ANONYMOUS_DIR) == 0);
    strlcpy(moment.folder, folder, sizeof(moment.folder));
    char path[96];
    momentPath(path, sizeof(path), moment);
    if (kind == HEADER_COMPLETE) return true;
    if (kind == HEADER_CUT_OFF) {
        f.close(); // one handle on the file at a time
        Unstamped plain(moment.anonymous);
        bool written = writeLengths(path, moment);
        Serial.printf("[storage] recovered %s: %.1f s of a recording that was cut off%s\n", path,
                      (float)moment.length / moment.sampleRate, written ? "" : " (its header couldn't be put right)");
        return true;
    }
    if (kind == HEADER_FOREIGN && blankHeader(f)) {
        size_t length = (f.size() - WAV_HEADER_BYTES) / sizeof(int16_t);
        moment = {};
        moment.number = NUMBER_WANTED;
        moment.recordedAt = timeFromName(f.name());
        moment.sampleRate = SAMPLE_RATE; // nothing says; this firmware's own is the likeliest
        moment.dataOffset = WAV_HEADER_BYTES;
        moment.length = length;
        strlcpy(moment.fileName, f.name(), sizeof(moment.fileName));
        strlcpy(moment.folder, folder, sizeof(moment.folder));
        return true;
    }
    Serial.printf("Skipping %s: %s\n", path,
                  kind == HEADER_NO_SOUND ? "a recording cut off before any sound was on the card" : "not a moment file");
    return false;
}

// The moment files in one folder ("" for /moments itself, from before the day
// folders). Once `out` is full, the files left over are only counted, into `unlisted`.
static void recoverNormalized(const char *folderPath);

static int loadFolder(const char *folder, Moment *out, int max, int &unlisted) {
    char path[32];
    snprintf(path, sizeof(path), folder[0] ? "%s/%s" : "%s%s", MOMENT_DIR, folder);
    recoverNormalized(path);
    File dir = SD_MMC.open(path);
    if (!dir) return 0;
    int count = 0;
    while (count < max) {
        File f = dir.openNextFile();
        if (!f) break;
        // f.name() is the bare file name in this core version
        const char *dot = strrchr(f.name(), '.');
        // A file with nothing in it is left alone, without a word: a recording that older firmware lost to a power cut
        if (!f.isDirectory() && dot && strcasecmp(dot, ".wav") == 0 && f.size() > 0) {
            if (strlen(f.name()) >= sizeof(out->fileName)) {
                Serial.printf("Skipping %s/%s: its name is too long (%u bytes at most)\n", path, f.name(),
                              (unsigned)sizeof(out->fileName) - 1);
            } else if (loadMoment(f, folder, out[count])) {
                count++;
            }
        }
        f.close();
    }
    if (count >= max) {
        // By name only: opening each file would take as long as loading it
        bool isDirectory;
        for (String name = dir.getNextFileName(&isDirectory); name.length(); name = dir.getNextFileName(&isDirectory)) {
            name.toLowerCase();
            if (!isDirectory && name.endsWith(".wav")) unlisted++;
        }
    }
    dir.close();
    return count;
}

int storageLoadMoments(Moment *out, int max) {
    if (!mounted) return 0;
    uint32_t start = millis();
    int unlisted = 0;
    int count = loadFolder("", out, max, unlisted);
    File dir = SD_MMC.open(MOMENT_DIR);
    for (File f = dir ? dir.openNextFile() : File(); f; f = dir.openNextFile()) {
        if (f.isDirectory() && strlen(f.name()) < sizeof(out->folder)) count += loadFolder(f.name(), out + count, max - count, unlisted);
        f.close();
    }
    if (dir) dir.close();

    int highest = 0;
    for (int i = 0; i < count; i++) {
        if (out[i].number != NUMBER_WANTED && out[i].number > highest) highest = out[i].number;
    }
    for (int i = 0; i < count; i++) {
        if (out[i].number != NUMBER_WANTED || out[i].anonymous) continue;
        out[i].number = ++highest;
        char path[96];
        momentPath(path, sizeof(path), out[i]);
        bool written = writeHeader(path, out[i]);
        Serial.printf("[storage] recovered %s as Moment %d: %.1f s of a recording left without a header%s\n", path, out[i].number,
                      (float)out[i].length / out[i].sampleRate, written ? "" : " (it couldn't be given one)");
    }
    // The files of anonymous mode come last, in the order of their names: nothing is written into them
    for (;;) {
        int next = -1;
        for (int i = 0; i < count; i++) {
            if (out[i].number == NUMBER_WANTED && (next < 0 || out[i].count < out[next].count)) next = i;
        }
        if (next < 0) break;
        out[next].number = ++highest;
    }
    Serial.printf("Loaded %d moments from SD card in %lu ms\n", count, millis() - start);
    if (unlisted) Serial.printf("The list holds %d moments: %d more files on the card are not listed\n", MAX_MOMENTS, unlisted);
    return count;
}

bool storageDeleteMoment(const Moment &moment) {
    if (!mounted) return false;
    char path[96];
    momentPath(path, sizeof(path), moment);
    if (!SD_MMC.remove(path)) return false;
    if (moment.folder[0]) { // the day's folder goes once it's empty (rmdir fails otherwise, which is fine)
        char folder[32];
        folderPath(folder, sizeof(folder), moment);
        SD_MMC.rmdir(folder);
    }
    updateSpace();
    return true;
}

// Gives the moment's file the name its time and tag make, if it has another
static void renameToMatch(Moment &moment) {
    Moment renamed = moment;
    storageMomentFileName(renamed, renamed.fileName, sizeof(renamed.fileName));
    if (strcmp(renamed.fileName, moment.fileName) == 0) return;
    char path[96], newPath[96];
    momentPath(path, sizeof(path), moment);
    momentPath(newPath, sizeof(newPath), renamed);
    if (SD_MMC.exists(newPath)) {
        char *dot = strrchr(renamed.fileName, '.');
        if (dot) snprintf(dot, sizeof(renamed.fileName) - (dot - renamed.fileName), "_%d.wav", renamed.number);
        momentPath(newPath, sizeof(newPath), renamed);
        if (strcmp(path, newPath) == 0) return; // it has that name because the plain one was taken
    }
    if (!SD_MMC.rename(path, newPath)) {
        Serial.printf("Couldn't rename %s to %s\n", path, newPath);
        return;
    }
    strlcpy(moment.fileName, renamed.fileName, sizeof(moment.fileName));
}

static bool updateChunk(const char *path, const Moment &moment) {
    File f = SD_MMC.open(path, "r+");
    if (!f) return false;
    bool ok = forEachChunk(f, [&](const char *id, uint32_t size, uint32_t payload) {
        if (memcmp(id, "zvkp", 4) != 0 || size < sizeof(MomentChunk)) return false;
        // The number is new when it collided with another file's; gain and
        // waveform when the recording was cut off and they were worked out since
        MomentChunk extra;
        if (f.read((uint8_t *)&extra, sizeof(extra)) != sizeof(extra)) return false;
        extra.number = moment.number;
        if (moment.normalized) extra.version |= CHUNK_NORMALIZED;
        // The number of an ultrasonic moment or a timelapse among its kind, when it was given one since
        if ((moment.ultrasonic || moment.timelapse) && moment.count) {
            extra.version = (extra.version & ((1u << CHUNK_SERIES_SHIFT) - 1)) | ((uint32_t)(moment.count & 0x1FFF) << CHUNK_SERIES_SHIFT);
        }
        extra.gain = moment.gain;
        memcpy(extra.waveform, moment.waveform, WAVEFORM_BINS);
        extra.tag = moment.tag;
        return f.seek(payload) && f.write((const uint8_t *)&extra, sizeof(extra)) == sizeof(extra);
    });
    f.close();
    return ok;
}

bool storageUpdateMoment(Moment &moment) {
    if (!mounted) return false;
    if (moment.anonymous) return true; // its file keeps nothing of this
    char path[96];
    momentPath(path, sizeof(path), moment);
    if (!updateChunk(path, moment)) return false;

    renameToMatch(moment); // the name carries the tag, so it changes with it; if it can't, the tag is in the file anyway
    return true;
}

// --- Normalizing ---

static const char *const NEW_SUFFIX = ".new";
// Bytes a step. The block is taken from internal memory while the work lasts:
// the card driver moves many sectors at once only into memory of that kind,
// and one sector at a time otherwise, which made the work some ten times slower
static const size_t NORMALIZE_BLOCK = 16384;
static struct {
    bool active = false, scanning = false;
    // Both files are opened below the Arduino File and the C library's
    // streams, which pass data on in small pieces whatever is asked of them:
    // through those the work ran at about 1 MB a second
    int from = -1, to = -1;
    char path[100], newPath[108];
    uint32_t dataOffset = 0;
    bool plain = false; // a file of anonymous mode: no chunk to update, no time in the card's file table
    size_t length = 0, done = 0; // samples
    int peak = 0, target = 0;
    float factor = 1, maxBoost = 1;
    int16_t *block = nullptr;
} normalizing;

static void normalizeClose(bool removeNew) {
    if (normalizing.from >= 0) close(normalizing.from);
    bool made = normalizing.to >= 0;
    if (made) close(normalizing.to);
    normalizing.from = normalizing.to = -1;
    if (made && removeNew && mounted) SD_MMC.remove(normalizing.newPath);
    free(normalizing.block);
    normalizing.block = nullptr;
    if (normalizing.active && normalizing.plain) unstamped--;
    normalizing.active = false;
    if (made) updateSpace();
}

// The scan is over (or was not needed): the second file is made, with the first one's header
static bool normalizeStartCopy() {
    normalizing.scanning = false;
    normalizing.done = 0;
    if (normalizing.peak <= 0 || normalizing.peak * 100 >= normalizing.target * 99) return true; // silence, or there already: nothing to copy
    normalizing.factor = min((float)normalizing.target / normalizing.peak, normalizing.maxBoost);
    uint64_t needed = (uint64_t)normalizing.dataOffset + (uint64_t)normalizing.length * sizeof(int16_t) + 1024 * 1024;
    updateSpace();
    if (freeBytes < needed) {
        Serial.printf("[storage] normalizing %s needs %llu MB free on the card, and there are %llu\n", normalizing.path,
                      (unsigned long long)(needed >> 20), (unsigned long long)(freeBytes >> 20));
        return false;
    }
    if (SD_MMC.exists(normalizing.newPath)) SD_MMC.remove(normalizing.newPath);
    char full[128];
    snprintf(full, sizeof(full), "%s%s", MOUNT_POINT, normalizing.newPath);
    normalizing.to = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (normalizing.to < 0 || lseek(normalizing.from, 0, SEEK_SET) != 0) return false;
    for (uint32_t copied = 0; copied < normalizing.dataOffset;) { // the header as it is: its format, its times, its tag
        size_t n = min((size_t)(normalizing.dataOffset - copied), NORMALIZE_BLOCK);
        if (read(normalizing.from, normalizing.block, n) != (ssize_t)n) return false;
        if (write(normalizing.to, normalizing.block, n) != (ssize_t)n) return false;
        copied += n;
    }
    return true;
}

bool storageNormalizeBegin(const Moment &moment, int knownPeak, int targetPeak, float maxBoost) {
    if (!mounted || normalizing.active || moment.samples || moment.length == 0) return false;
    momentPath(normalizing.path, sizeof(normalizing.path), moment);
    snprintf(normalizing.newPath, sizeof(normalizing.newPath), "%s%s", normalizing.path, NEW_SUFFIX);
    char full[128];
    snprintf(full, sizeof(full), "%s%s", MOUNT_POINT, normalizing.path);
    normalizing.from = open(full, O_RDONLY);
    normalizing.to = -1;
    normalizing.block = (int16_t *)heap_caps_malloc(NORMALIZE_BLOCK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (normalizing.from < 0 || !normalizing.block) {
        normalizeClose(false);
        return false;
    }
    normalizing.active = true;
    normalizing.plain = moment.anonymous;
    if (normalizing.plain) unstamped++;
    normalizing.dataOffset = moment.dataOffset;
    normalizing.length = moment.length;
    normalizing.done = 0;
    normalizing.target = targetPeak;
    normalizing.maxBoost = maxBoost;
    normalizing.peak = knownPeak;
    normalizing.factor = 1;
    normalizing.scanning = knownPeak <= 0;
    bool ok = normalizing.scanning ? lseek(normalizing.from, moment.dataOffset, SEEK_SET) == (off_t)moment.dataOffset : normalizeStartCopy();
    if (!ok) normalizeClose(true);
    return ok;
}

int storageNormalizeStep() {
    if (!normalizing.active) return -1;
    if (!mounted) { // the card went meanwhile: the files went with it
        normalizeClose(false);
        return -1;
    }
    if (!normalizing.scanning && normalizing.to < 0) return 0; // nothing to copy
    size_t want = min(normalizing.length - normalizing.done, NORMALIZE_BLOCK / sizeof(int16_t));
    // The sound starts in the middle of a sector, after the header. A short
    // first piece brings both files to a whole block, and every piece after
    // it is whole sectors, which the card takes in one go
    size_t at = (size_t)normalizing.dataOffset + normalizing.done * sizeof(int16_t);
    if (at % NORMALIZE_BLOCK) want = min(want, (NORMALIZE_BLOCK - at % NORMALIZE_BLOCK) / sizeof(int16_t));
    if (want > 0) {
        size_t bytes = want * sizeof(int16_t);
        if (read(normalizing.from, normalizing.block, bytes) != (ssize_t)bytes) {
            normalizeClose(true);
            return -1;
        }
        if (normalizing.scanning) {
            int peak = normalizing.peak;
            for (size_t i = 0; i < want; i++) peak = max(peak, abs((int)normalizing.block[i]));
            normalizing.peak = peak;
        } else {
            float factor = normalizing.factor;
            for (size_t i = 0; i < want; i++) {
                normalizing.block[i] = (int16_t)constrain(lroundf(normalizing.block[i] * factor), -32768L, 32767L);
            }
            if (write(normalizing.to, normalizing.block, bytes) != (ssize_t)bytes) {
                normalizeClose(true);
                return -1;
            }
        }
        normalizing.done += want;
    }
    if (normalizing.done < normalizing.length) return 1;
    if (!normalizing.scanning) return 0;
    if (!normalizeStartCopy()) {
        normalizeClose(true);
        return -1;
    }
    return normalizing.to >= 0 ? 1 : 0;
}

float storageNormalizeProgress() {
    if (!normalizing.active || normalizing.length == 0) return 0;
    float part = (float)normalizing.done / normalizing.length;
    // A scan before the copy is the first third of the work: reading is quicker than writing
    if (normalizing.scanning) return part / 3;
    return normalizing.peak > 0 && normalizing.factor != 1 ? part : 1;
}

bool storageNormalizeFinish(Moment &moment, int &peak) {
    if (!normalizing.active) return false;
    peak = normalizing.peak;
    if (normalizing.to < 0) { // left as it is, but for the mark
        normalizeClose(false);
        Moment marked = moment;
        marked.normalized = 1;
        if (marked.anonymous || updateChunk(normalizing.path, marked)) moment.normalized = 1;
        return true;
    }
    // Everything the new file needs is in it before it takes the old one's
    // place: its sound, and the playback gain that goes with that sound
    bool written = fsync(normalizing.to) == 0;
    written = close(normalizing.to) == 0 && written;
    close(normalizing.from);
    normalizing.from = normalizing.to = -1;
    Moment changed = moment;
    changed.normalized = 1;
    changed.gain = min(8.0f, 29000.0f / (normalizing.peak * normalizing.factor));
    bool ok = written && (changed.anonymous || updateChunk(normalizing.newPath, changed));
    // FAT can't rename onto a file that is there. Between the two lines only
    // the new file exists, under its second name: loading the card finds it
    // and gives it the first name (recoverNormalized)
    ok = ok && SD_MMC.remove(normalizing.path) && SD_MMC.rename(normalizing.newPath, normalizing.path);
    if (ok) {
        moment.gain = changed.gain;
        moment.normalized = 1;
    }
    else if (SD_MMC.exists(normalizing.path)) SD_MMC.remove(normalizing.newPath);
    free(normalizing.block);
    normalizing.block = nullptr;
    if (normalizing.plain) unstamped--;
    normalizing.active = false;
    updateSpace();
    return ok;
}

void storageNormalizeAbort() {
    if (normalizing.active) normalizeClose(true);
}

// A second file left by a normalizing that never ended. With the first file
// still there it is unfinished, or finished and not yet put in place: it
// goes. Alone, it is the whole new sound, and gets the first one's name.
static void recoverNormalized(const char *folderPath) {
    String found[4];
    int count = 0;
    File dir = SD_MMC.open(folderPath);
    if (!dir) return;
    bool isDirectory;
    for (String name = dir.getNextFileName(&isDirectory); name.length() && count < 4; name = dir.getNextFileName(&isDirectory)) {
        if (!isDirectory && name.endsWith(NEW_SUFFIX)) found[count++] = name;
    }
    dir.close();
    for (int i = 0; i < count; i++) {
        String path = found[i].startsWith("/") ? found[i] : String(folderPath) + "/" + found[i];
        String first = path.substring(0, path.length() - strlen(NEW_SUFFIX));
        if (SD_MMC.exists(first)) {
            SD_MMC.remove(path);
            Serial.printf("[storage] %s: an unfinished normalizing, removed; the recording is as it was\n", path.c_str());
        } else if (SD_MMC.rename(path, first)) {
            Serial.printf("[storage] %s: a finished normalizing, put in place\n", first.c_str());
        }
    }
}

// --- Merging the recordings of a timelapse ---

static const size_t MERGE_FADE = SAMPLE_RATE / 100; // samples: 10 ms out, 10 ms in

bool storageMergeMoments(const Moment *pieces, int count, const char (*labels)[16], Moment &merged, void (*breathe)()) {
    if (!mounted || normalizing.active || streamOpen || count < 2) return false;
    uint64_t total = 0;
    for (int i = 0; i < count; i++) {
        if (pieces[i].samples || pieces[i].sampleRate != SAMPLE_RATE || pieces[i].length == 0) return false;
        total += pieces[i].length;
    }
    if (total > (uint64_t)MAX_RECORDING_SECONDS * SAMPLE_RATE) {
        Serial.printf("[merge] %d recordings make %llu s, more than one file holds\n", count, (unsigned long long)(total / SAMPLE_RATE));
        return false;
    }
    const uint32_t labelBytes = 16, cueSize = 4 + count * 24, listSize = 4 + count * (8 + 4 + labelBytes);
    uint64_t needed = WAV_HEADER_BYTES + total * sizeof(int16_t) + 16 + cueSize + listSize + 1024 * 1024;
    updateSpace();
    if (freeBytes < needed) {
        Serial.printf("[merge] needs %llu MB free on the card, and there are %llu\n", (unsigned long long)(needed >> 20), (unsigned long long)(freeBytes >> 20));
        return false;
    }
    merged.samples = nullptr;
    merged.length = total;
    merged.sampleRate = SAMPLE_RATE;
    merged.dataOffset = WAV_HEADER_BYTES;
    merged.gain = 1;
    chooseFileName(merged);
    char path[96], tempPath[104], full[136];
    momentPath(path, sizeof(path), merged);
    snprintf(tempPath, sizeof(tempPath), "%s.tmp", path); // no .wav: a start in the middle of this does not take it for a moment
    if (SD_MMC.exists(tempPath)) SD_MMC.remove(tempPath);
    snprintf(full, sizeof(full), "%s%s", MOUNT_POINT, tempPath);
    int to = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0666), from = -1;
    // The card driver moves many sectors at once only between whole sectors
    // of the file and memory that starts on a 4-byte boundary; anything else
    // goes sector by sector, some ten times slower. So the new file is
    // written in whole blocks from its very start (the header and the first
    // samples together), and each recording is read so that the reads end on
    // a sector boundary of its file, into a place that makes the whole
    // sectors of the first read land on such a boundary of memory too.
    uint8_t *readBlock = (uint8_t *)heap_caps_malloc(NORMALIZE_BLOCK + 4, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    uint8_t *writeBlock = (uint8_t *)heap_caps_malloc(NORMALIZE_BLOCK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    uint8_t *header = (uint8_t *)malloc(WAV_HEADER_BYTES);
    size_t held = 0; // bytes waiting in writeBlock
    bool writeOk = true;
    auto put = [&](const uint8_t *bytes, size_t n) {
        while (n > 0 && writeOk) {
            size_t part = min(n, NORMALIZE_BLOCK - held);
            memcpy(writeBlock + held, bytes, part);
            held += part;
            bytes += part;
            n -= part;
            if (held == NORMALIZE_BLOCK) {
                writeOk = write(to, writeBlock, held) == (ssize_t)held;
                held = 0;
            }
        }
        return writeOk;
    };
    // The loudest sample of each column of the list waveform, and of all
    uint16_t binPeak[WAVEFORM_BINS] = {};
    int peak = 1;
    uint64_t at = 0; // samples written
    bool ok = to >= 0 && readBlock && writeBlock && header && put(header, storageWavHeader(merged, header));
    for (int i = 0; ok && i < count; i++) {
        char piecePath[96];
        momentPath(piecePath, sizeof(piecePath), pieces[i]);
        snprintf(full, sizeof(full), "%s%s", MOUNT_POINT, piecePath);
        from = open(full, O_RDONLY);
        ok = from >= 0 && lseek(from, pieces[i].dataOffset, SEEK_SET) == (off_t)pieces[i].dataOffset;
        const size_t length = pieces[i].length, fade = min(MERGE_FADE, length / 2);
        // dataOffset is even, so the samples stay on a 2-byte boundary
        int16_t *block = (int16_t *)(readBlock + (pieces[i].dataOffset & 3));
        size_t firstRead = (NORMALIZE_BLOCK - pieces[i].dataOffset % 512) / sizeof(int16_t);
        for (size_t done = 0; ok && done < length;) {
            size_t n = min(done == 0 ? firstRead : NORMALIZE_BLOCK / sizeof(int16_t), length - done);
            if (done > 0) block = (int16_t *)readBlock;
            ok = read(from, block, n * sizeof(int16_t)) == (ssize_t)(n * sizeof(int16_t));
            // The fades touch the first and the last few milliseconds of a recording only
            if (ok && i > 0 && done < fade) {
                for (size_t k = 0; k < n && done + k < fade; k++) block[k] = (int)block[k] * (int)(done + k) / (int)fade;
            }
            if (ok && i < count - 1 && done + n > length - fade) {
                for (size_t k = done < length - fade ? length - fade - done : 0; k < n; k++) {
                    block[k] = (int)block[k] * (int)(length - 1 - done - k) / (int)fade;
                }
            }
            // The loudest sample, column by column: a stretch of the block for each column it reaches into
            for (size_t k = 0; ok && k < n;) {
                size_t bin = (size_t)((at + k) * WAVEFORM_BINS / total);
                uint64_t binEnd = (total * (bin + 1) + WAVEFORM_BINS - 1) / WAVEFORM_BINS; // the first sample of the next column
                size_t end = (size_t)min((uint64_t)n, binEnd - at);
                if (end <= k) end = k + 1;
                int loud = 0;
                for (; k < end; k++) {
                    int sample = block[k] < 0 ? -block[k] : block[k];
                    if (sample > loud) loud = sample;
                }
                if (loud > peak) peak = loud;
                if (bin < (size_t)WAVEFORM_BINS && loud > binPeak[bin]) binPeak[bin] = min(loud, 65535);
            }
            ok = ok && put((const uint8_t *)block, n * sizeof(int16_t));
            done += n;
            at += n;
            if (breathe && (done / (NORMALIZE_BLOCK / sizeof(int16_t))) % 8 == 0) breathe();
        }
        if (from >= 0) close(from);
        from = -1;
    }
    if (ok) {
        // The markers: one at the start of each recording, with its time
        uint8_t *tail = (uint8_t *)ps_malloc(16 + cueSize + listSize), *p = tail;
        ok = tail != nullptr;
        if (ok) {
            p = putChunkHeader(p, "cue ", cueSize);
            uint32_t n = count;
            memcpy(p, &n, 4);
            p += 4;
            uint32_t position = 0;
            for (int i = 0; i < count; i++) {
                uint32_t cue[6] = {(uint32_t)i + 1, position, 0, 0, 0, position};
                memcpy(&cue[2], "data", 4);
                memcpy(p, cue, sizeof(cue));
                p += sizeof(cue);
                position += pieces[i].length;
            }
            p = putChunkHeader(p, "LIST", listSize);
            memcpy(p, "adtl", 4);
            p += 4;
            for (int i = 0; i < count; i++) {
                p = putChunkHeader(p, "labl", 4 + labelBytes);
                uint32_t id = i + 1;
                memcpy(p, &id, 4);
                memset(p + 4, 0, labelBytes);
                strlcpy((char *)p + 4, labels[i], labelBytes);
                p += 4 + labelBytes;
            }
            ok = put(tail, p - tail) && (held == 0 || write(to, writeBlock, held) == (ssize_t)held);
        }
        // The header again, now with the gain and the waveform, and a RIFF size that takes the markers in
        merged.gain = min(8.0f, 29000.0f / peak);
        for (int b = 0; b < WAVEFORM_BINS; b++) merged.waveform[b] = (uint8_t)(255 * sqrtf((float)binPeak[b] / peak));
        uint32_t riffSize = WAV_HEADER_BYTES - 8 + (uint32_t)(total * sizeof(int16_t)) + (uint32_t)(p - tail);
        free(tail);
        storageWavHeader(merged, header);
        memcpy(header + 4, &riffSize, 4);
        ok = ok && lseek(to, 0, SEEK_SET) == 0 && write(to, header, WAV_HEADER_BYTES) == (ssize_t)WAV_HEADER_BYTES && fsync(to) == 0;
    }
    if (to >= 0) ok = close(to) == 0 && ok;
    free(readBlock);
    free(writeBlock);
    free(header);
    ok = ok && SD_MMC.rename(tempPath, path);
    if (!ok && SD_MMC.exists(tempPath)) SD_MMC.remove(tempPath);
    updateSpace();
    return ok;
}

File storageOpenMoment(const Moment &moment) {
    char path[96];
    momentPath(path, sizeof(path), moment);
    File f = SD_MMC.open(path);
    if (f) f.seek(moment.dataOffset);
    return f;
}

// --- Whole-card access, with the file system unmounted ---

static sdmmc_card_t rawCard;

static sdmmc_card_t *openRawCard(bool quiet) {
    if (mounted) {
        SD_MMC.end();
        mounted = false;
        mounts = mounts + 1;
        cardState = SD_ABSENT;
    }
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = (gpio_num_t)SD_CLK_PIN;
    slot.cmd = (gpio_num_t)SD_CMD_PIN;
    slot.d0 = (gpio_num_t)SD_D0_PIN;
    slot.d1 = (gpio_num_t)SD_D1_PIN;
    slot.d2 = (gpio_num_t)SD_D2_PIN;
    slot.d3 = (gpio_num_t)SD_D3_PIN;
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = sdmmc_host_init();
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) err = sdmmc_host_init_slot(host.slot, &slot);
    if (err == ESP_OK) err = sdmmc_card_init(&host, &rawCard);
    if (err != ESP_OK) {
        if (!quiet) Serial.printf("SD card init failed (0x%x)\n", err);
        sdmmc_host_deinit();
        return nullptr;
    }
    return &rawCard;
}

sdmmc_card_t *storageOpenRawCard() {
    sdmmc_card_t *card = openRawCard();
    cardLent = card != nullptr; // the caller's from here on: storageRecheck() must not mount it under them
    return card;
}

bool storageFormat() {
    sdmmc_card_t *card = openRawCard();
    if (!card) {
        storageInit();
        return false;
    }

    BYTE pdrv = 0xFF;
    bool ok = ff_diskio_get_drive(&pdrv) == ESP_OK && pdrv != 0xFF;
    if (ok) {
        ff_diskio_register_sdmmc(pdrv, card);
        char drive[3] = {(char)('0' + pdrv), ':', 0};
        const size_t workSize = 4096;
        void *work = malloc(workSize);
        uint32_t start = millis();
        FRESULT res = work ? f_mkfs(drive, FM_ANY, 0, work, workSize) : FR_NOT_ENOUGH_CORE;
        free(work);
        ff_diskio_register(pdrv, NULL);
        Serial.printf("Formatting the SD card %s in %lu ms (FatFs result %d)\n",
                      res == FR_OK ? "done" : "failed", millis() - start, res);
        ok = res == FR_OK;
    }
    sdmmc_host_deinit();
    return storageInit() && ok;
}

static void listDir(const char *path, int depth) {
    File dir = SD_MMC.open(path);
    if (!dir) {
        Serial.printf("%*s(can't open %s)\n", depth * 2, "", path);
        return;
    }
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        if (f.isDirectory()) {
            Serial.printf("%*s%s/\n", depth * 2, "", f.name());
            char sub[128];
            snprintf(sub, sizeof(sub), "%s/%s", strcmp(path, "/") == 0 ? "" : path, f.name());
            if (depth < 4) listDir(sub, depth + 1);
        } else {
            Serial.printf("%*s%s  %lu bytes\n", depth * 2, "", f.name(), (unsigned long)f.size());
        }
        f.close();
    }
    dir.close();
}

void storageListFiles() {
    if (!mounted) {
        Serial.println("[storage] no card mounted");
        return;
    }
    Serial.println("[storage] files on the card:");
    listDir("/", 0);
}
