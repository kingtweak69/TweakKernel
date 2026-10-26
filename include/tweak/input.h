#pragma once

#include "tweak/kobject.h"
#include "tweak/syscall.h"

/* Keyboard input (M8): one kernel event queue fed by the platform keyboard
 * driver (PS/2 today) with USB HID usages, so user space never sees
 * scancode sets. The queue object is signaled while events are pending.
 * Every INPUT_OPEN handle reads the same queue: TweakOS has one console
 * owner (init hands the handle to the session it starts).
 *
 * Concurrency: the driver pushes from its IRQ handler; syscalls run with
 * interrupts masked, so pushes and reads never interleave on UP. SMP needs
 * a spinlock taken with interrupts disabled. */

#define INPUT_QUEUE 256u

void input_init(void);
KObject *input_object(void);
/* Driver side: a key press/release with a HID usage (0 is ignored). */
void input_key(u16 usage, int pressed);
/* Copies up to max events to user memory; returns the count (0 if empty). */
i64 input_read(u64 cr3, u64 user, u64 max);
u32 input_pending(void);
