#pragma once

#include "tweak/types.h"

/* M7: PCI Express discovery. Configuration space through ECAM (ACPI MCFG),
 * or the legacy 0xCF8/0xCFC ports when there is no MCFG (256 bytes only).
 * Every function is found by a full bus/device/function scan, BARs are
 * sized once at boot with decoding off, and the capability lists are
 * walked for MSI, MSI-X and PCIe. Drivers never touch config space behind
 * the kernel: user access goes through DEVICE_CONFIG (filtered). */

#define PCI_MAX_FUNCS 256u
#define PCI_MAX_BARS 6u

enum {
    PCI_BAR_NONE = 0,
    PCI_BAR_MEM32 = 1,
    PCI_BAR_MEM64 = 2,
    PCI_BAR_IO = 3,
};

typedef struct {
    u64 base;
    u64 size;
    u8 kind;
    u8 prefetch;
    u8 index; /* register index (the upper half of a 64-bit BAR is index+1) */
    u8 pad;
} PciBar;

typedef struct {
    u16 seg;
    u8 bus;
    u8 dev;
    u8 fn;
    u8 header;   /* 0 endpoint, 1 bridge, 2 CardBus */
    u16 vendor;
    u16 device;
    u8 class_code;
    u8 subclass;
    u8 prog_if;
    u8 revision;
    u8 irq_pin;  /* 1..4 = INTA..INTD, 0 none */
    u8 irq_line;
    u8 cap_msi;  /* config offset of the capability, 0 when absent */
    u8 cap_msix;
    u8 cap_pcie;
    u8 cap_pm;
    u16 msix_count;     /* table entries */
    u8 msix_table_bar;  /* BIR */
    u8 msix_pba_bar;
    u32 msix_table_off;
    u32 msix_pba_off;
    u16 ext_caps;       /* number of extended capabilities seen */
    u16 cap_acs;        /* extended cap offsets (0 = absent) */
    u16 cap_ats;
    u16 cap_pasid;
    u8 bar_count;
    u8 claimed;         /* a device handle owns it (M7d) */
    PciBar bar[PCI_MAX_BARS];
} PciFunc;

int pci_init(void);
u32 pci_count(void);
PciFunc *pci_at(u32 i);
PciFunc *pci_find(u16 seg, u8 bus, u8 dev, u8 fn);
PciFunc *pci_find_class(u8 class_code, u8 subclass, u32 index);
u16 pci_bdf(const PciFunc *f);
const char *pci_class_name(u8 class_code, u8 subclass);

u32 pci_read32(const PciFunc *f, u16 off);
u16 pci_read16(const PciFunc *f, u16 off);
u8 pci_read8(const PciFunc *f, u16 off);
void pci_write32(const PciFunc *f, u16 off, u32 v);
void pci_write16(const PciFunc *f, u16 off, u16 v);
/* Bytes of config space this function has: 4096 through ECAM, 256 legacy. */
u32 pci_config_size(const PciFunc *f);

/* Command register bits. */
#define PCI_CMD_IO 0x0001u
#define PCI_CMD_MEM 0x0002u
#define PCI_CMD_MASTER 0x0004u
#define PCI_CMD_INTX_OFF 0x0400u

/* Pure helpers (host-tested): decode one BAR given its original value and
 * the read-back after writing all ones (upper halves for 64-bit). */
int pci_bar_decode(u32 orig_lo, u32 orig_hi, u32 sized_lo, u32 sized_hi, PciBar *out);
