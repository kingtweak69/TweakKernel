#pragma once

#include "tweak/types.h"

struct Process;

/* PCI devices a driver program can own (0.18.0).
 *
 * At boot the kernel records the display controllers that are not showing
 * the screen (the firmware's framebuffer is not in their BARs) and sizes
 * their memory BARs. A process can claim one: it then alone may switch the
 * device's memory decoding and bus mastering, and map its memory BARs into
 * its address space uncached. When the owner exits, the device's command
 * register goes back to what the firmware left, so a crashed driver never
 * leaves a GPU mastering the bus.
 *
 * Pure apart from config-space access, which goes through PciOps so the
 * host tests can simulate devices. */

#define PCIDEV_MAX 4

#define TWEAK_PCIDEV_CLAIMABLE 1u /* not the screen: a driver may own it */
#define TWEAK_PCIDEV_CLAIMED 2u   /* a process owns it */
#define TWEAK_PCIDEV_MINE 4u      /* the calling process owns it */

#define TWEAK_PCI_CMD_MEMORY 0x2u
#define TWEAK_PCI_CMD_MASTER 0x4u

/* PCI_INFO's record, 128 bytes, version 1. */
typedef struct {
    u32 size, version;
    u8 bus, dev, fn, flags;
    u16 vendor, device;
    u8 class_code, subclass, prog_if, revision;
    u16 subsystem_vendor, subsystem_device;
    u16 command; /* the command register now */
    u16 reserved0;
    u32 reserved1;
    u64 bar_base[6]; /* memory BARs; 0 when the BAR is I/O, unused or the upper half of a 64-bit BAR */
    u64 bar_size[6];
} TweakPciDevice;

typedef struct {
    u32 (*read)(u8 bus, u8 dev, u8 fn, u8 off);
    void (*write)(u8 bus, u8 dev, u8 fn, u8 off, u32 value);
} PciOps;

void pcidev_set_ops(const PciOps *ops);
/* Records a device (boot time). `claimable`: not the screen. Sizes its
 * memory BARs with decoding briefly off. Returns its index, or -1. */
int pcidev_add(u8 bus, u8 dev, u8 fn, int claimable);
u32 pcidev_count(void);
void pcidev_reset(void); /* host tests */

/* The calls (results are 0 or a negative TWEAK_ERR_*). */
int pcidev_info(const struct Process *p, u32 index, TweakPciDevice *out);
int pcidev_claim(struct Process *p, u32 index);
/* Sets the memory and bus-master bits (the only ones it changes) to
 * `bits`; *out gets the command register afterwards. */
int pcidev_command(struct Process *p, u32 index, u32 bits, u32 *out);
/* Maps [offset, offset + size) of a memory BAR, page-aligned, uncached. */
int pcidev_map_bar(struct Process *p, u32 index, u32 bar, u64 offset, u64 size, u64 *out);
/* The process exits: its devices go back as the firmware left them. */
void pcidev_release(struct Process *p);
