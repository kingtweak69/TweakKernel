#pragma once

#include "tweak/types.h"

enum {
    PROC_UNUSED = 0,
    PROC_READY = 1,
    PROC_RUNNING = 2,
    PROC_DEAD = 3,
    PROC_FAULT = 4,
    PROC_BLOCKED = 5,
    PROC_ZOMBIE = 6
};

/* The largest table sched_check accepts (THREAD_CAP must fit). */
#define SCHED_SLOTS_MAX 1024

/* 0 when every state is known and at most one slot is RUNNING. */
int sched_check(const u8 *state, int count);
/* Next runnable slot after cur, wrapping. Returns -1 if none or the table is invalid. */
int sched_pick(const u8 *state, int count, int cur);
