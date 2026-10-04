#pragma once

#include "tweak/types.h"

enum {
    PROC_UNUSED = 0,
    PROC_READY = 1,
    PROC_RUNNING = 2,
    PROC_DEAD = 3,
    PROC_FAULT = 4
};

/* Next runnable slot after cur, wrapping. Returns -1 if none. May return cur. */
int sched_pick(const u8 *state, int count, int cur);
