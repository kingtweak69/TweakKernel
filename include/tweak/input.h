#pragma once

#include "tweak/kobject.h"
#include "tweak/syscall.h"

/* Input (M8 keyboard, M12 pointer): one kernel event queue per device
 * class, fed by the platform drivers (PS/2 keyboard, USB HID keyboards and
 * mice) in device-independent form: keys as USB HID usages, pointer motion
 * as relative counts with a button mask. Several physical devices of a
 * class feed the same queue. A queue object is signaled while events are
 * pending. Every INPUT_OPEN handle of a class reads the same queue: TweakOS
 * has one console owner (init hands the handles to the session it starts).
 *
 * Concurrency: drivers push from IRQ handlers (PS/2) or the timer tick
 * (USB polling); syscalls run with interrupts masked, so pushes and reads
 * never interleave on UP. SMP needs a spinlock taken with interrupts
 * disabled. */

#define INPUT_QUEUE 256u

void input_init(void);
/* The queue object of TWEAK_INPUT_KEYBOARD or TWEAK_INPUT_POINTER, 0 for
 * anything else. */
KObject *input_object(u32 device);
/* Driver side: a key press/release with a HID usage (0 is ignored). */
/* 0.17.1: called with the lock state (TWEAK_MOD_CAPS | TWEAK_MOD_NUM) when
 * Caps Lock or Num Lock changes, so a driver can set the keyboard's lights. */
void input_set_led_hook(void (*fn)(u8 locks));
u8 input_locks(void);
void input_key(u16 usage, int pressed);
/* Polls the keyboards and mice now (what the timer tick does); for long
 * device waits that run with interrupts off. A no-op before input is set up. */
void input_poll_in_wait(void);
u32 input_key_count(void);
/* Fills the driver counters of INPUT_INFO (PS/2 and USB; kmain.c). */
void input_driver_counters(void *info);
/* Driver side: relative motion, wheel steps and the buttons now held. A
 * motion event is merged into a pending one with the same buttons. */
void input_pointer(i32 dx, i32 dy, i32 wheel, u8 buttons);
/* 0.20.2: a position, 0..TWEAK_POINTER_ABS_MAX on each axis (USB tablets).
 * Queued with TWEAK_POINTER_ABSOLUTE; a newer position with the same
 * buttons replaces a pending one. */
void input_pointer_abs(u32 x, u32 y, i32 wheel, u8 buttons);
/* Copies up to max events of the queue `obj` to user memory; returns the
 * count (0 if empty). */
i64 input_read(KObject *obj, u64 cr3, u64 user, u64 max);
/* Size of one event of the queue `obj`. */
u64 input_event_size(const KObject *obj);
u32 input_pending(void);
u32 input_pointer_pending(void);
