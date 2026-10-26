#pragma once

#include "tweak/types.h"

/* PCI configuration space through the legacy 0xCF8/0xCFC mechanism (M7).
 * Enough for boot-time discovery on PC chipsets, including QEMU q35; ECAM
 * (ACPI MCFG) is not used yet, so extended (>= 256) registers are absent. */

typedef struct {
    u8 bus, dev, fn;
    u16 vendor, device;
    u8 class_code, subclass, prog_if;
} PciFunc;

u32 pci_read32(u8 bus, u8 dev, u8 fn, u8 off);
void pci_write32(u8 bus, u8 dev, u8 fn, u8 off, u32 value);
/* Calls fn for every present function; stops when it returns nonzero. */
void pci_scan(int (*fn)(const PciFunc *f, void *ctx), void *ctx);
/* 64- or 32-bit memory BAR at index bar (0..5). Returns 0 when it is an I/O
 * BAR or unassigned. */
u64 pci_bar_mem(const PciFunc *f, u32 bar);
/* Enables memory decoding and bus mastering, and masks legacy INTx. */
void pci_enable_dma(const PciFunc *f);
/* Maps `pages` 4 KiB pages of a memory BAR uncached into the kernel MMIO
 * window (shared by all drivers; boot time only, before the first user
 * address space). Returns the kernel address, or 0. */
volatile u8 *pci_map_bar(const PciFunc *f, u32 bar, u32 pages);
