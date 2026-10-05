#pragma once

#include "tweak/types.h"

void arch_halt(void);
void arch_cli(void);
void arch_sti(void);
void arch_pause(void);
/* Atomic UP idle handoff: caller has interrupts disabled. */
void arch_idle_wait(void);
/* Architecture memory-access seam, also used by the host paging harness. */
void *arch_page_pointer(u64 phys, int hhdm);
void arch_invalidate_page(u64 virt);
int arch_user_protect(u64 root, u64 base, u64 len, u64 flags);
u64 arch_read_cr0(void);
u64 arch_read_cr2(void);
u64 arch_read_cr3(void);
u64 arch_read_cr4(void);
u8 arch_inb(u16 port);
void arch_outb(u16 port, u8 value);
void arch_outl(u16 port, u32 value);

void arch_cpu_describe(char vendor[13], u32 *family, u32 *model);

void arch_paging_init(u64 pml4_phys);
int arch_map4k(u64 virt, u64 phys, u64 flags);
int arch_map2m(u64 virt, u64 phys, u64 flags);
int arch_unmap4k(u64 virt);
/* Returns 0 on success and writes the physical address. flags_out may be 0. */
int arch_translate(u64 virt, u64 *phys_out, u64 *flags_out);

void arch_gdt_init(void);
void arch_idt_init(void);
typedef void (*ArchIrqFn)(u8 vector);
void arch_irq_install(u8 vector, ArchIrqFn fn);
void arch_idt_self_test(void);
void arch_dump_state(void);

u64 arch_forge_stack(u64 stack_top, u64 entry);
void arch_switch(u64 *old_rsp, u64 *new_rsp);

void arch_paging_use_hhdm(void);
/* EFER.NXE is already set. NX writable kernel-half leaves, then new writable maps. */
void arch_paging_apply_nx(void);
u64 arch_user_pml4_new(void);
int arch_user_map4k(u64 pml4_phys, u64 virt, u64 phys, u64 flags);
/* Clears a user 4 KiB leaf. Writes the freed physical page when phys_out is set. */
int arch_user_unmap4k(u64 pml4_phys, u64 virt, u64 *phys_out);
/* Frees user-half leaves and page-table pages. Does not touch kernel slots. */
u32 arch_user_as_destroy(u64 pml4_phys);
/* Counts alloc_table pages while non-zero. Leaf pages are counted by the caller. */
void arch_user_charge(u32 *counter);
u64 arch_kernel_cr3(void);
int arch_user_accessible(u64 pml4_phys, u64 virt, u64 len, int write);
void arch_load_cr3(u64 pml4_phys);
void arch_set_user_kernel_stack(u64 top);
void arch_syscall_init(void);

struct InterruptFrame;
void arch_enter_user(struct InterruptFrame *frame) TWEAK_NORETURN;

/* GS base swapped in on SYSCALL. Offsets are part of the entry ABI. */
typedef struct TWEAK_ALIGN(16) {
    u64 kernel_rsp;
    u64 scratch;
    u64 user_rsp;
} ArchGs;

extern ArchGs g_arch_gs;

typedef struct {
    u16 pml4;
    u16 pdpt;
    u16 pd;
    u16 pt;
    u16 offset;
} X86VaParts;

void x86_va_split(u64 virt, X86VaParts *out);
