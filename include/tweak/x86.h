#pragma once

#include "tweak/types.h"

/* Small x86 primitives for platform code (APIC, IOMMU, PCIe). Kept inline
 * and header-only; arch/x86_64/cpu.c keeps its own private copies. */

static inline u64 x86_rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static inline void x86_wrmsr(u32 msr, u64 value) {
    __asm__ volatile("wrmsr" ::"a"((u32)value), "d"((u32)(value >> 32)), "c"(msr) : "memory");
}

static inline void x86_cpuid(u32 leaf, u32 sub, u32 *a, u32 *b, u32 *c, u32 *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

static inline u32 x86_max_leaf(u32 base) {
    u32 a, b, c, d;
    x86_cpuid(base, 0, &a, &b, &c, &d);
    return a;
}

/* Uncached register access: the mapping decides caching, volatile keeps the
 * compiler from merging or reordering the accesses. */
static inline u32 mmio_read32(u64 addr) {
    return *(volatile u32 *)(uptr)addr;
}

static inline void mmio_write32(u64 addr, u32 v) {
    *(volatile u32 *)(uptr)addr = v;
}

static inline u64 mmio_read64(u64 addr) {
    return *(volatile u64 *)(uptr)addr;
}

static inline void mmio_write64(u64 addr, u64 v) {
    *(volatile u64 *)(uptr)addr = v;
}

static inline void x86_wbinvd(void) {
    __asm__ volatile("wbinvd" ::: "memory");
}

static inline void x86_mfence(void) {
    __asm__ volatile("mfence" ::: "memory");
}

static inline u32 x86_inl(u16 port) {
    u32 v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void x86_outl(u16 port, u32 v) {
    __asm__ volatile("outl %0, %1" ::"a"(v), "Nd"(port));
}
