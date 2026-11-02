#include "tweak/sched.h"

int sched_check(const u8 *state, int count) {
    if (state == 0 || count < 0 || count > SCHED_SLOTS_MAX) {
        return -1;
    }
    int running = 0;
    for (int i = 0; i < count; i++) {
        if (state[i] > PROC_ZOMBIE) {
            return -1;
        }
        if (state[i] == PROC_RUNNING) {
            running++;
        }
    }
    return running > 1 ? -1 : 0;
}

int sched_pick(const u8 *state, int count, int cur) {
    if (sched_check(state, count) != 0 || count <= 0) {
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
