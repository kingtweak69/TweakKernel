#pragma once

#include "tweak/types.h"

void arch_halt(void);
void arch_cli(void);
void arch_sti(void);
void arch_pause(void);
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

typedef struct {
    u16 pml4;
    u16 pdpt;
    u16 pd;
    u16 pt;
    u16 offset;
} X86VaParts;

void x86_va_split(u64 virt, X86VaParts *out);
