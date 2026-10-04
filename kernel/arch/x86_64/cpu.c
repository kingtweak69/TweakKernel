#include "tweak/arch.h"

void arch_halt(void) {
    __asm__ volatile("hlt");
}

void arch_cli(void) {
    __asm__ volatile("cli" ::: "memory");
}

void arch_sti(void) {
    __asm__ volatile("sti" ::: "memory");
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
