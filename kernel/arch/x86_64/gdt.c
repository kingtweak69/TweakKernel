#include "tweak/arch.h"
#include "tweak/string.h"

struct TWEAK_PACKED Tss {
    u32 reserved0;
    u64 rsp0;
    u64 rsp1;
    u64 rsp2;
    u64 reserved1;
    u64 ist1;
    u64 ist2;
    u64 ist3;
    u64 ist4;
    u64 ist5;
    u64 ist6;
    u64 ist7;
    u64 reserved2;
    u16 reserved3;
    u16 iopb;
};

static u8 g_gdt[64];
static struct Tss g_tss;
static u8 g_df_stack[4096] TWEAK_ALIGN(16);

static void write_desc(int index, u32 base, u32 limit, u8 access, u8 flags) {
    u8 *d = &g_gdt[index * 8];
    d[0] = (u8)(limit & 0xFF);
    d[1] = (u8)((limit >> 8) & 0xFF);
    d[2] = (u8)(base & 0xFF);
    d[3] = (u8)((base >> 8) & 0xFF);
    d[4] = (u8)((base >> 16) & 0xFF);
    d[5] = access;
    d[6] = (u8)(((limit >> 16) & 0x0F) | (flags & 0xF0));
    d[7] = (u8)((base >> 24) & 0xFF);
}

void arch_gdt_init(void) {
    tweak_memset(g_gdt, 0, sizeof(g_gdt));
    tweak_memset(&g_tss, 0, sizeof(g_tss));
    g_tss.ist1 = (u64)(uptr)&g_df_stack[sizeof(g_df_stack)];
    g_tss.iopb = sizeof(g_tss);
    write_desc(1, 0, 0, 0x9A, 0x20);
    write_desc(2, 0, 0, 0x92, 0x00);
    /* STAR[63:48] is 0x2B (index 5, RPL 3), so SYSRET loads SS 0x33 (index
     * 6) and 64-bit CS 0x3B (index 7). The RPL must be in STAR itself:
     * AMD CPUs load these selectors as computed, Intel ORs in RPL 3. Index 5 (selector 0x28/0x2B) is the SYSRET
     * compatibility-mode CS base. SYSRET forges its CS/SS hidden state and
     * never reads these entries, so index 5's *contents* are unused; only
     * its slot position matters for that arithmetic.
     *
     * It is deliberately left NULL. A present DPL3 32-bit code descriptor
     * here (L=0, D/B=1) would let ring 3 far-return/jump into 0x2B, enter
     * compatibility mode at CPL 3, and on AMD execute SYSCALL dispatched
     * through IA32_CSTAR instead of the 64-bit LSTAR entry stub. 32-bit
     * user mode is out of scope for M4, so that door stays shut: a far
     * transfer to 0x2B now faults (#GP/#NP) at CPL 3 and is contained like
     * any other user fault. CSTAR is also pointed at a reject stub as
     * defense in depth (see arch_syscall_init / syscall_compat_reject). */
    write_desc(6, 0, 0, 0xF2, 0x00);
    write_desc(7, 0, 0, 0xFA, 0x20);

    u64 base = (u64)(uptr)&g_tss;
    u32 limit = sizeof(g_tss) - 1;
    write_desc(3, (u32)base, limit, 0x89, 0x00);
    g_gdt[32] = (u8)(base >> 32);
    g_gdt[33] = (u8)(base >> 40);
    g_gdt[34] = (u8)(base >> 48);
    g_gdt[35] = (u8)(base >> 56);

    struct TWEAK_PACKED {
        u16 limit;
        u64 base;
    } gdtr;
    gdtr.limit = sizeof(g_gdt) - 1;
    gdtr.base = (u64)(uptr)g_gdt;
    __asm__ volatile("lgdt %0" ::"m"(gdtr) : "memory");
    __asm__ volatile(
        "pushq $0x08\n\t"
        "lea 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        ::: "rax", "memory");
    __asm__ volatile("ltr %0" ::"r"((u16)0x18));
}

void arch_set_user_kernel_stack(u64 top) {
    g_tss.rsp0 = top;
    g_arch_gs.kernel_rsp = top;
}
