#pragma once

#include "tweak/types.h"

/* 0.20.2: a new kernel without reinstalling (a VPS whose disk holds the
 * user's files and settings). KERNEL_UPDATE writes an x86-64 ELF kernel
 * from user memory into the spare slot of the BIOS boot partition and then
 * points the loader at it; the running kernel is untouched until REBOOT.
 * PC BIOS boots only (what a VPS boots): UEFI machines keep the kernel on
 * the EFI partition, which TweakKernel does not write. */
i64 kupdate_from_user(u64 cr3, u64 user, u64 len);
/* Flushes every disk and resets the machine. */
void machine_reboot(void) __attribute__((noreturn));
