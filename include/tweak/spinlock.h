#pragma once

#include "tweak/types.h"

/* SMP primitives (M5 groundwork).
 *
 * TweakKernel runs on one CPU with a non-preemptible kernel today, so none
 * of these contend yet. They are real, correct primitives (they lower to
 * LOCK-prefixed x86 instructions) so the structures that are already
 * logically shared can be made SMP-safe incrementally, and so M6 AP bring-up
 * has the tools it needs. They are not placebo: a lock is only ever taken
 * where this file's callers hold it across a genuine critical section.
 *
 * The compiler builtins used here need no libatomic for naturally aligned
 * 32/64-bit objects; they compile to plain ops plus a barrier on UP.
 */

typedef struct {
    volatile u32 locked;
} TweakSpinlock;

#define TWEAK_SPINLOCK_INIT {0}

static inline void spin_init(TweakSpinlock *l) { l->locked = 0; }

/* Acquire with a pause-spin; a full barrier on success (acquire semantics). */
static inline void spin_lock(TweakSpinlock *l) {
    while (__atomic_exchange_n(&l->locked, 1u, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&l->locked, __ATOMIC_RELAXED)) {
            __asm__ volatile("pause" ::: "memory");
        }
    }
}

/* Non-blocking: 1 if acquired, 0 if already held. */
static inline int spin_trylock(TweakSpinlock *l) {
    return __atomic_exchange_n(&l->locked, 1u, __ATOMIC_ACQUIRE) == 0;
}

static inline void spin_unlock(TweakSpinlock *l) {
    __atomic_store_n(&l->locked, 0u, __ATOMIC_RELEASE);
}

static inline int spin_held(const TweakSpinlock *l) {
    return __atomic_load_n(&l->locked, __ATOMIC_RELAXED) != 0;
}

/* Atomic counters. Return the value AFTER the operation. */
static inline u32 atomic_inc_u32(volatile u32 *p) { return __atomic_add_fetch(p, 1u, __ATOMIC_ACQ_REL); }
static inline u32 atomic_dec_u32(volatile u32 *p) { return __atomic_sub_fetch(p, 1u, __ATOMIC_ACQ_REL); }
static inline u32 atomic_load_u32(const volatile u32 *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void atomic_store_u32(volatile u32 *p, u32 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

/* Compare-and-swap: on success writes newv and returns 1; else loads the
 * current value into *expected and returns 0. */
static inline int atomic_cas_u32(volatile u32 *p, u32 *expected, u32 newv) {
    return __atomic_compare_exchange_n(p, expected, newv, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
