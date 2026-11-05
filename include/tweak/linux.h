#pragma once

#include "tweak/frame.h"
#include "tweak/types.h"

/* Linux x86_64 personality (docs/LINUX-RUNTIME.md). Same SYSCALL instruction
 * and register convention as the native ABI; the current process's
 * personality selects the number table. Native processes never enter here. */

struct Process;
struct Thread;

/* Builds the Linux initial stack (argc/argv/env/aux) and the stdio fds.
 * rsp receives the user stack pointer, 16-byte aligned, pointing at argc. */
int linux_prepare(struct Process *p, u64 stack, u64 stack_bytes, u64 phdr, u16 phent, u16 phnum, u64 entry,
                  const char *const *argv, u32 argc, u64 *rsp);
void linux_proc_cleanup(struct Process *p);
struct InterruptFrame *linux_syscall(struct Thread *t, struct InterruptFrame *frame);
/* Best-effort: run the static Linux demos from the native root, if present. */
void linux_launch_demos(void);
