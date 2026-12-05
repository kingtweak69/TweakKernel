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
u32 arch_inl(u16 port);
u16 arch_inw(u16 port); /* UHCI registers */
void arch_outw(u16 port, u16 value);
/* Restarts the machine (PC reset control, then the keyboard controller). */
void arch_reset(void) __attribute__((noreturn));

void arch_cpu_describe(char vendor[13], u32 *family, u32 *model);

void arch_paging_init(u64 pml4_phys);
int arch_map4k(u64 virt, u64 phys, u64 flags);
int arch_user_map_device4k(u64 pml4_phys, u64 virt, u64 phys, u64 flags);
int arch_user_map_mmio4k(u64 pml4_phys, u64 virt, u64 phys, u64 flags);
int arch_map2m(u64 virt, u64 phys, u64 flags);
int arch_unmap4k(u64 virt);
/* Uncached (PCD|PWT), writable, NX kernel mapping for device registers. */
int arch_map_mmio(u64 virt, u64 phys);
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
/* M4: present-leaf probe with a sparse-skip hint, and per-leaf permission change.
 * Leaf permissions are USER[|WRITE|NX] (W requires NX) or exactly NX (no access). */
int arch_user_probe(u64 root_phys, u64 virt, u64 *leaf_out, u64 *skip_out);
int arch_user_leaf_set(u64 root_phys, u64 virt, u64 flags);
/* Demand-zero commit: maps the shared zero page (WRITE becomes ZCOW). */
int arch_user_map_zero(u64 root_phys, u64 virt, u64 flags);
/* A ZCOW leaf gets its own zeroed writable page: 1 done, 0 not ZCOW,
 * -1 no memory. The new page is counted in *counter when set. */
int arch_user_zcow_break(u64 root_phys, u64 virt, u32 *counter);
/* The shared zero frame (never freed), or 0 before the first demand commit. */
u64 arch_zero_frame(void);
/* Supplied by the process layer: the page counter of the address space. */
u32 *process_pages_for_root(u64 root_phys);
void arch_load_cr3(u64 pml4_phys);
void arch_set_user_kernel_stack(u64 top);
void arch_syscall_init(void);

struct InterruptFrame;
void arch_enter_user(struct InterruptFrame *frame) TWEAK_NORETURN;

/* M4 per-thread user state. The kernel is built general-registers-only and
 * never touches x87/SSE, so user FP state stays live in the CPU while in the
 * kernel and is switched eagerly between threads with FXSAVE/FXRSTOR.
 * arch_fpu_init returns -1 when the CPU lacks FPU/FXSR/SSE/SSE2. */
/* Per-thread extended-state area. Big enough for the XSAVE area of
 * x87+SSE+AVX (legacy 512 + header 64 + AVX 256 = 832), 64-byte aligned for
 * XSAVE. FXSAVE uses only the first 512 bytes. */
#define ARCH_FPU_BYTES 1024u
int arch_fpu_init(void);
/* The CPU's brand string (CPUID 0x80000002-4), NUL-terminated, at most 48
 * characters; "unknown CPU" when the CPU has none. */
void arch_cpu_brand(char out[49]);
void arch_fpu_save(void *area);
void arch_fpu_restore(const void *area);
/* XCR0 components enabled for user state (TWEAK_XSTATE_*): x87|SSE always,
 * +AVX when the CPU has XSAVE and AVX. 0 before arch_fpu_init. */
u64 arch_fpu_xfeatures(void);
void arch_fpu_get_ymm_hi(const void *area, u8 *out256);
void arch_fpu_set_ymm_hi(void *area, const u8 *in256);
/* User FS base and user GS base. While in the kernel the user GS base lives
 * in IA32_KERNEL_GS_BASE (every kernel entry from ring 3 executes SWAPGS). */
void arch_tls_load(u64 fs_base, u64 gs_base);
void arch_tls_save(u64 *fs_base, u64 *gs_base);

/* M5 context import/export (kernel/arch/x86_64/fpustate.c). import
 * validates before writing and returns -1 for anything the restore
 * instruction could fault on; either pointer may be 0 (group not applied). */
extern u32 g_fpu_mxcsr_mask;
int arch_fpu_import(void *area, const u8 *fxsave, const u8 *ymm_hi);
void arch_fpu_export(const void *area, u8 *fxsave, u8 *ymm_hi, u64 *mask);
/* Enabled user state components (TWEAK_XSTATE_*), and AVX upper-half access
 * inside a thread's save area (only meaningful when AVX is enabled). */
/* Deterministic initial FXSAVE image: FCW 0x37F, MXCSR 0x1F80, all else 0. */
static inline void arch_fpu_reset_image(void *area) {
    u8 *a = (u8 *)area;
    for (u32 i = 0; i < ARCH_FPU_BYTES; i++) {
        a[i] = 0;
    }
    a[0] = 0x7F;  /* FCW 0x037F */
    a[1] = 0x03;
    a[24] = 0x80; /* MXCSR 0x1F80 */
    a[25] = 0x1F;
    /* The XSAVE header (bytes 512+) stays zero: XSTATE_BV = 0 restores every
     * component to its init state, which equals the values above, so this is
     * a valid image for both FXRSTOR and XRSTOR. */
}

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
