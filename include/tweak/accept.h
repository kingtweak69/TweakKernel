#pragma once

#include "tweak/frame.h"
#include "tweak/types.h"

/* Embedded acceptance harness (kernel/core/accept.c).
 *
 * The boot workload remains an acceptance harness: it creates the M1/M2
 * programs, observes lifecycle events through these hooks, prints the
 * historical M1/M2/M3 markers with their exact frozen strings, and starts
 * each later stage only after the previous one is complete. The runtime
 * paths call hooks; hooks never change kernel semantics. */

struct Process;

int accept_boot(void);
int accept_verbose(void);
int accept_image(const char *name, const u8 **elf, u32 *len);
void accept_check(void);
int accept_idle(void);
void accept_poll(void);

void accept_ring3(const struct Process *p, int slot, const InterruptFrame *frame);
void accept_syscall_enter(int slot);
void accept_syscall_result(const struct Process *p, u64 num, i64 ret);
void accept_preempt(u64 pid, u64 next_pid, u64 rip);
void accept_exit_call(const struct Process *p, u64 num, i64 status);
void accept_fault(const struct Process *p, const InterruptFrame *frame);
void accept_exception(const struct Process *p, u64 vector);
void accept_reap(const struct Process *p, u32 held, u32 freed);
void accept_proc_freed(int slot, u64 pid, const char *name, int orphaned);
void accept_wait_status(const char *name, i64 status);
void accept_slept(const struct Process *p, u64 ticks);
void accept_ipc(const struct Process *p, const u8 *bytes, u32 len);
void accept_anon_unmapped(const struct Process *p);
void accept_perm_denied(void);
void accept_spawn_rejected(void);
/* Nonzero once any process freed a different number of pages than it held. */
int accept_page_leak(void);
