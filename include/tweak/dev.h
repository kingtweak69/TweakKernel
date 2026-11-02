#pragma once

#include "tweak/bootinfo.h"
#include "tweak/kobject.h"

/* M6 devices: what a full-screen terminal program needs from the kernel.
 *
 * Framebuffer (KOBJ_FB). One per machine, owned by at most one holder at a
 * time. FB_ACQUIRE maps the boot framebuffer into the caller as a device
 * region of its address space and returns a handle. The mapping holds its
 * own reference, so ownership ends when the handle is closed AND the mapping
 * is gone (process exit unmaps it without freeing the frames, which belong to
 * the display). While a program owns it the kernel console stays off the
 * screen (serial keeps logging); it is cleared and resumes afterwards.
 *
 * Keyboard (KOBJ_INPUT). One raw scancode stream (PS/2 set 1, i.e. with
 * controller translation on), opened exclusively. The IRQ handler pushes
 * bytes into a 512-byte ring; INPUT_READ drains it without blocking. The
 * object is signaled while the ring is nonempty. Decoding (layouts, repeat,
 * modifiers) is userspace policy.
 *
 * Terminal channel (KOBJ_TERM). A pipe pair with terminal controls, created
 * as two ends: the host (the terminal emulator) and the client (the program
 * it runs). IN carries host-to-client bytes (keystrokes), OUT carries
 * client-to-host bytes (program output). Each end is a waitable object,
 * signaled when it can read, when its peer has closed, when it is waiting
 * for write space and space appeared, and (client end) when control events
 * are pending. Reads and writes never block; AGAIN means wait on the handle.
 *
 * Concurrency: UP, non-preemptible, interrupts masked in the kernel. The only
 * interrupt-context entry is input_push, which runs from IRQ1 at a point
 * where the kernel holds no state (user mode or the idle HLT). SMP needs a
 * per-device lock ordered after the dispatcher lock.
 */

/* ---------------------------------------------------------- framebuffer */

typedef struct KFbDev {
    KObject obj;
    u8 present;
    u8 mapped; /* a process holds the mapping (and a reference) */
    u8 pad[6];
    FbInfo info;
} KFbDev;

void fbdev_init(const FbInfo *fb);
/* Takes ownership. *err is -TWEAK_ERR_STATE when absent or owned. */
KFbDev *fbdev_acquire(int *err);
KFbDev *fbdev_get(void);
int fbdev_owned(void);

/* ------------------------------------------------------------- keyboard */

#define INPUT_RING 512u

typedef struct KInput {
    KObject obj;
} KInput;

/* Opens the keyboard exclusively; the ring is flushed. 0 when owned. */
KInput *input_open(int *err);
/* IRQ context: queues one scancode byte (dropped when the ring is full). */
void input_push(u8 code);
/* Copies up to len queued bytes into buf without dequeuing them; returns the
 * count (0 when empty). input_drop dequeues; input_take is both. */
u32 input_peek(u8 *buf, u32 len);
void input_drop(u32 n);
u32 input_take(u8 *buf, u32 len);
u32 input_pending(void);
u32 input_dropped(void);
int input_owned(void);

/* ----------------------------------------------------- terminal channel */

#define TERM_IN_BYTES 4096u
#define TERM_OUT_BYTES 16384u
#define TERM_CAP 16

enum { TERM_HOST = 0, TERM_CLIENT = 1 };

typedef struct KTermRing {
    u8 *buf;
    u32 cap;
    u32 head;
    u32 used;
    u32 pad;
} KTermRing;

struct KTerm;

typedef struct KTermEnd {
    KObject obj;
    struct KTerm *core;
    u8 side;
    u8 open;       /* the end still has a reference */
    u8 want_write; /* a write returned AGAIN; signal when space appears */
    u8 pad[5];
} KTermEnd;

typedef struct KTerm {
    KTermEnd end[2];
    KTermRing in;  /* host -> client */
    KTermRing out; /* client -> host */
    u16 cols;
    u16 rows;
    u32 mode;   /* TWEAK_TERM_MODE_* set by the client */
    u32 events; /* TWEAK_TERM_EV_* pending for the client */
    u8 eof;     /* host sent EOF; the client's next empty read returns 0 */
    u8 pad[3];
} KTerm;

/* Creates a channel; both ends start with one reference (the caller's). */
KTerm *term_create(int *err);
KTermEnd *term_end_of(KObject *o);
/* All return >= 0 or -TWEAK_ERR_*. buf is kernel memory. */
/* term_peek copies without consuming (0 = EOF, AGAIN = empty, STATE = peer
 * gone); term_consume then dequeues what was delivered (n = 0 after an EOF
 * report clears it). term_read is both. */
i64 term_peek(KTermEnd *e, u8 *buf, u32 len);
void term_consume(KTermEnd *e, u32 n);
i64 term_read(KTermEnd *e, u8 *buf, u32 len);
i64 term_write(KTermEnd *e, const u8 *buf, u32 len);
i64 term_control(KTermEnd *e, u64 op, u64 arg);
void term_query(const KTermEnd *e, void *info32);
u32 term_live_count(void);
