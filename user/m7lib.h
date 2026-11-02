#pragma once
#include "m6lib.h"

/* M7 native ABI (syscalls 81-88): device handles. Mirrors
 * include/tweak/syscall.h. */

#undef CHECK
#define CHECK(c) do { if (!(c)) m7_fail(__LINE__); } while (0)

#define TWEAK_HANDLE_DEVICE 15
#define TWEAK_BAR_MEM32 1u
#define TWEAK_BAR_MEM64 2u
#define TWEAK_BAR_IO 3u
#define TWEAK_BAR_KIND_MASK 0xFu
#define TWEAK_BAR_PREFETCH 0x10u
#define TWEAK_CONFIG_WRITE 0x100u
#define TWEAK_MAP_WC 1u
#define TWEAK_DMA_DEVICE_READONLY 1u

typedef struct {
    unsigned long size;
    unsigned int index, flags;
} TweakDeviceBar;

typedef struct {
    unsigned int address;
    unsigned short vendor, device;
    unsigned char class_code, subclass, prog_if, revision;
    unsigned short msix_count;
    unsigned char msi, claimed;
    unsigned int bar_count, config_size;
    TweakDeviceBar bar[6];
} TweakDeviceInfo;

typedef struct {
    unsigned long va, size;
} TweakRegionInfo;

typedef struct {
    unsigned long va, iova, size;
} TweakDmaInfo;

_Static_assert(sizeof(TweakDeviceInfo) == 120, "TweakDeviceInfo layout");

long tweak_device_list(TweakDeviceInfo *out, unsigned long max);
long tweak_device_claim(unsigned long address);
long tweak_device_config(long h, unsigned long offset, unsigned long mode, unsigned long value);
long tweak_device_map_region(long h, unsigned long bar, unsigned long flags, TweakRegionInfo *out);
long tweak_device_irq(long h, unsigned long index, long event);
long tweak_dma_alloc(long h, unsigned long bytes, unsigned long flags, TweakDmaInfo *out);
long tweak_dma_free(long h, unsigned long iova);
long tweak_device_reset(long h);

static inline __attribute__((noreturn)) void m7_fail(int line) {
    say_num("m7: FAIL line ", line);
    for (;;) tweak_exit(line);
}
