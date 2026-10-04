#include "tweak/sched.h"

int sched_pick(const u8 *state, int count, int cur) {
    if (state == 0 || count <= 0 || count > 64) {
        return -1;
    }
    int start = cur;
    if (start < 0 || start >= count) {
        start = 0;
    }
    for (int step = 1; step <= count; step++) {
        int index = (start + step) % count;
        u8 st = state[index];
        if (st == PROC_READY || st == PROC_RUNNING) {
            return index;
        }
    }
    return -1;
}
