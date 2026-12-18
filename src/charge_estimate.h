// How long the battery still needs to be full, guessed from how fast its
// percentage has been rising. The power chip gives no such figure and does
// not measure the current, and the battery's size is the builder's choice, so
// the rate is watched instead: the moments at which the percentage stepped
// up, over the last few steps. A battery charges more slowly near the top;
// because only the last steps count, the guess follows that as it happens,
// and before that it is somewhat short.
// Plain C++, so that it runs on a computer too.
#pragma once

#include <stdint.h>

struct ChargeEstimate {
    static const int STEPS = 6;     // the steps that count: the last five percent
    static const int STEPS_MIN = 3; // two whole percent watched before anything is said
    uint32_t at[STEPS];
    int percent[STEPS];
    int count = 0;

    void reset() { count = 0; }

    // Call at every reading of the battery, with whether it is charging
    void note(uint32_t ms, int now, bool charging) {
        if (!charging || now < 0 || (count > 0 && now < percent[count - 1])) {
            reset();
            if (!charging || now < 0) return;
        }
        if (count > 0 && now == percent[count - 1]) return;
        // The first reading is not a step, the percentage may have stood there for long:
        // it only says where the steps begin
        if (count == STEPS) {
            for (int i = 1; i < STEPS; i++) {
                at[i - 1] = at[i];
                percent[i - 1] = percent[i];
            }
            count--;
        }
        at[count] = ms;
        percent[count] = now;
        count++;
    }

    // Minutes until full, rounded up to five (to ten from two hours on); 0 when it can't be said yet
    int minutesLeft() const {
        // The first entry is the reading it started with, not a step
        if (count < STEPS_MIN + 1) return 0;
        int last = percent[count - 1];
        if (last >= 100) return 0;
        uint32_t ms = at[count - 1] - at[1];
        int risen = last - percent[1];
        if (risen <= 0) return 0;
        uint64_t left = (uint64_t)ms * (100 - last) / risen;
        int minutes = (int)((left + 59999) / 60000);
        int unit = minutes >= 120 ? 10 : 5;
        minutes = (minutes + unit - 1) / unit * unit;
        return minutes > 24 * 60 ? 0 : minutes; // a trickle from a weak port: no figure is better than a silly one
    }
};
