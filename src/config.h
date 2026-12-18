#pragma once

#include <stdint.h>
#include <time.h>

// Settings made on the web interface, kept in flash (NVS): the categories a
// moment can be tagged with, and scheduled recordings. Safe to use from any task.

// --- Categories ---

// Tag slots 1..CATEGORY_MAX; a moment stores its slot. The first
// configCategoryCount() slots are in use; the rest return an empty name.
static const int CATEGORY_MAX = 12;
static const int CATEGORY_NAME_LEN = 16;

enum CategoryIcon : uint8_t {
    ICON_PERSON,
    ICON_TREE,
    ICON_SMILEY,
    ICON_PALETTE,
    ICON_STAR,
    ICON_WAVE,
    ICON_NOTE,
    ICON_HEART,
    ICON_DROP,
    ICON_SUN,
    ICON_COUNT,
};

extern const char *const ICON_NAMES[ICON_COUNT]; // for the web interface

struct Category {
    char name[CATEGORY_NAME_LEN];
    uint8_t icon; // CategoryIcon
};

void configInit();
int configCategoryCount();         // 1..CATEGORY_MAX
Category configCategory(int slot); // slot 1..configCategoryCount(); an empty name beyond
bool configSetCategories(const Category *list, int count); // the whole set at once (1..CATEGORY_MAX)
uint32_t configVersion(); // changes whenever categories or the schedule do

// --- Scheduled recordings ---

static const int MAX_SCHEDULES = 16;
static const uint32_t MAX_SCHEDULE_SECONDS = 24 * 3600;

// How an entry repeats. Once and every day are the 0 and 1 that earlier
// versions saved here as a yes or no.
// At intervals: a short recording again and again, a set time apart, for a
// set number of times: one minute every fifteen for a day, say. It is how
// sound is sampled over days for acoustic indices, without a card full of
// one long file.
// A timelapse is recordings at intervals that are merged into one moment
// after the last of them (audioMergeSeries).
enum ScheduleRepeat : uint8_t { REPEAT_ONCE = 0, REPEAT_DAILY = 1, REPEAT_INTERVAL = 2, REPEAT_TIMELAPSE = 3 };

struct Schedule {
    int64_t start;    // UTC; of an interval entry, the next recording's
    uint32_t seconds; // how long to record
    uint8_t repeat;   // ScheduleRepeat
    uint8_t everyMinutes; // interval entries: from one start to the next
    union {
        // A daily entry set to a time in the hour the clocks skip in spring runs
        // later on that one day: by this many minutes, taken off again for the
        // day after. Kept by scheduleDone(); scheduleAdd() clears it.
        int16_t movedMinutes;
        // An interval entry: how many recordings are still to come, the next
        // one counted. scheduleDone() counts down and removes it at the last.
        int16_t left;
    };
};
// The list is saved as it lies in memory. everyMinutes and movedMinutes sit
// where the struct had padding before, so a list saved by an earlier version
// still loads; what stood in the padding is only read for the kinds of entry
// such a version could not save.
static const int SCHEDULE_MAX_LEFT = 2000; // interval entries: the most recordings one can hold

// Recordings at intervals, merged at the end or not
static inline bool scheduleAtIntervals(const Schedule &s) { return s.repeat == REPEAT_INTERVAL || s.repeat == REPEAT_TIMELAPSE; }
// The start of an interval entry's last recording
static inline int64_t scheduleLastStart(const Schedule &s) {
    return scheduleAtIntervals(s) ? s.start + (int64_t)(s.left - 1) * s.everyMinutes * 60 : s.start;
}
// What the recordings of a timelapse are told by when they are merged, 1 to
// 8191 (0 for every other entry): made from the start of the last one, which
// stays the same while the entry moves on from recording to recording
static inline uint16_t scheduleSeries(const Schedule &s) {
    return s.repeat == REPEAT_TIMELAPSE ? (uint16_t)((uint64_t)(scheduleLastStart(s) / 60) % 8191 + 1) : 0;
}
static_assert(sizeof(Schedule) == 16, "the saved schedule list depends on this layout");

int scheduleCount();
bool scheduleGet(int index, Schedule &out); // in start order
// False when full, for a start outside the clock's range (clock.h), for a
// length outside 1 s to MAX_SCHEDULE_SECONDS, and for an interval entry whose
// recordings would not fit between their starts or that has none to make
bool scheduleAdd(const Schedule &schedule);
void scheduleRemove(int index);
// The earliest entry not yet over at `now` (it may already have started).
// False when there's none.
bool scheduleNext(time_t now, Schedule &out, int &index);
// Called once the recording of the entry starting at `start` has run (or was
// missed): removes it, or moves a daily one to its next day and an interval
// one to its next start (until it has made its last), also when the
// recording was stopped before its time was up
// Returns the series of a timelapse that has made its last recording with
// this (scheduleSeries), for merging; 0 otherwise.
uint16_t scheduleDone(int64_t start, time_t now);
