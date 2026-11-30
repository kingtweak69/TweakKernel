#include "tweak/arch.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/percpu.h"

ArchGs g_arch_gs;

static u64 rdmsr(u32 msr) {
    u32 lo;
    u32 hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static void wrmsr(u32 msr, u64 value) {
    u32 lo = (u32)value;
    u32 hi = (u32)(value >> 32);
    __asm__ volatile("wrmsr" ::"a"(lo), "d"(hi), "c"(msr));
}

void arch_syscall_init(void) {
    extern void syscall_entry(void);
    extern void syscall_compat_reject(void);
    const u32 MSR_EFER = 0xC0000080;
    const u32 MSR_STAR = 0xC0000081;
    const u32 MSR_LSTAR = 0xC0000082;
    const u32 MSR_CSTAR = 0xC0000083;
    const u32 MSR_SFMASK = 0xC0000084;
    const u32 MSR_GS_BASE = 0xC0000101;
    const u32 MSR_KERNEL_GS_BASE = 0xC0000102;
    u64 efer = rdmsr(MSR_EFER);
    efer |= 1ULL | (1ULL << 11);
    wrmsr(MSR_EFER, efer);
    arch_paging_apply_nx();
    /* M4: user x87/SSE is owned per thread (see fpu.c), not trapped with CR0.TS. */
    /* SYSRET base selector with RPL 3 (0x2B, not 0x28). Intel ORs RPL 3
     * into the SS and CS it loads; AMD loads STAR[63:48] + 8 / + 16 as is,
     * so with 0x28 user mode ran with SS = 0x30 (RPL 0), and the first
     * IRETQ back to a process preempted after a system call faulted with
     * #GP(0x30). Found on a real AMD laptop; QEMU behaves like Intel. */
    wrmsr(MSR_STAR, ((u64)(0x28 | 3) << 48) | ((u64)TWEAK_KERNEL_CS << 32));
    wrmsr(MSR_LSTAR, (u64)(uptr)syscall_entry);
    /* Compatibility-mode SYSCALL (AMD) must never dispatch through a
     * reset-state CSTAR. It is unreachable while the GDT exposes no DPL3
     * compat code segment; point it at a safe reject stub regardless. */
    wrmsr(MSR_CSTAR, (u64)(uptr)syscall_compat_reject);
    /* TF IF DF NT AC. IF stays set in the saved user RFLAGS, not in the kernel window. */
    wrmsr(MSR_SFMASK, 0x44700ULL);
    /* M4: kernel code always runs with the kernel GS base active. Every entry
     * from ring 3 (SYSCALL and interrupts) executes SWAPGS, and every return to
     * ring 3 swaps back, so the inactive KERNEL_GS_BASE holds the user's base. */
    wrmsr(MSR_GS_BASE, (u64)(uptr)&g_arch_gs);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
}

/* Reached only from syscall_compat_reject, on the kernel stack with the
 * kernel GS base already active. Deterministic, privilege-safe stop: it
 * cannot return to ring 3. Unreachable in the shipping kernel. */
void kernel_compat_reject(void) {
    panic("compat-mode syscall rejected");
}

/* One CPU until M6 AP bring-up (see percpu.h). */
u32 tweak_cpu_count(void) {
    return 1;
}

void arch_halt(void) {
    __asm__ volatile("hlt");
}

void arch_cli(void) {
    __asm__ volatile("cli" ::: "memory");
}

void arch_sti(void) {
    __asm__ volatile("sti" ::: "memory");
}

void arch_idle_wait(void) {
    __asm__ volatile("sti; hlt; cli" ::: "memory");
}

void *arch_page_pointer(u64 phys, int hhdm) {
    return (void *)(uptr)(phys + (hhdm ? TWEAK_HHDM_BASE : 0));
}

void arch_invalidate_page(u64 virt) {
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

void arch_load_cr3(u64 phys) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(phys & ~0xFFFULL) : "memory");
}

void arch_pause(void) {
    __asm__ volatile("pause");
}

u64 arch_read_cr0(void) {
    u64 v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

u64 arch_read_cr2(void) {
    u64 v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

u64 arch_read_cr3(void) {
    u64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

u64 arch_read_cr4(void) {
    u64 v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

u8 arch_inb(u16 port) {
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

void arch_outb(u16 port, u8 value) {
    __asm__ volatile("outb %0, %1" ::"a"(value), "Nd"(port));
}

void arch_outl(u16 port, u32 value) {
    __asm__ volatile("outl %0, %1" ::"a"(value), "Nd"(port));
}

u32 arch_inl(u16 port) {
    u32 v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

u16 arch_inw(u16 port) {
    u16 v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

void arch_outw(u16 port, u16 value) {
    __asm__ volatile("outw %0, %1" ::"a"(value), "Nd"(port));
}

void arch_reset(void) {
    arch_cli();
    arch_outb(0xCF9, 0x02); /* PC reset control: hard reset */
    arch_outb(0xCF9, 0x06);
    for (int i = 0; i < 100000 && (arch_inb(0x64) & 2); i++) {
    }
    arch_outb(0x64, 0xFE); /* the keyboard controller's reset line */
    for (;;) {
        arch_halt();
    }
}

int arch_map_mmio(u64 virt, u64 phys) {
    /* PCD|PWT: uncached. leaf_flags adds NX to the writable leaf. */
    return arch_map4k(virt, phys, TWEAK_VMM_WRITE | TWEAK_VMM_PWT | TWEAK_VMM_PCD);
}

static void cpuid(u32 leaf, u32 *a, u32 *b, u32 *c, u32 *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

void arch_cpu_describe(char vendor[13], u32 *family, u32 *model) {
    u32 a, b, c, d;
    cpuid(0, &a, &b, &c, &d);
    vendor[0] = (char)(b & 0xFF);
    vendor[1] = (char)((b >> 8) & 0xFF);
    vendor[2] = (char)((b >> 16) & 0xFF);
    vendor[3] = (char)((b >> 24) & 0xFF);
    vendor[4] = (char)(d & 0xFF);
    vendor[5] = (char)((d >> 8) & 0xFF);
    vendor[6] = (char)((d >> 16) & 0xFF);
    vendor[7] = (char)((d >> 24) & 0xFF);
    vendor[8] = (char)(c & 0xFF);
    vendor[9] = (char)((c >> 8) & 0xFF);
    vendor[10] = (char)((c >> 16) & 0xFF);
    vendor[11] = (char)((c >> 24) & 0xFF);
    vendor[12] = 0;
    cpuid(1, &a, &b, &c, &d);
    u32 base_family = (a >> 8) & 0xF;
    u32 ext_family = (a >> 20) & 0xFF;
    u32 base_model = (a >> 4) & 0xF;
    u32 ext_model = (a >> 16) & 0xF;
    *family = base_family + ((base_family == 0xF) ? ext_family : 0);
    *model = base_model + ((base_family == 0x6 || base_family == 0xF) ? (ext_model << 4) : 0);
}
