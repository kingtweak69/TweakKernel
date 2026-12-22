#include "kernel/drivers/gpu.h"

#include "kernel/platform/pc/pci.h"
#include "tweak/amdip.h"
#include "tweak/console.h"
#include "tweak/pcidev.h"

#define MAX_GPUS 4

typedef struct {
    PciFunc f[MAX_GPUS];
    u32 n;
} Found;

static int collect(const PciFunc *f, void *ctx) {
    Found *found = ctx;
    if (f->class_code == 0x03 && found->n < MAX_GPUS) {
        found->f[found->n++] = *f;
    }
    return 0;
}

/* PCI power state (0..3) from the power management capability, or -1. */
static int power_state(const PciFunc *f) {
    if (!(pci_read32(f->bus, f->dev, f->fn, 0x04) & (1u << 20))) {
        return -1; /* no capability list */
    }
    u8 at = (u8)(pci_read32(f->bus, f->dev, f->fn, 0x34) & 0xFC);
    for (int guard = 0; at && guard < 48; guard++) {
        u32 cap = pci_read32(f->bus, f->dev, f->fn, at);
        if ((cap & 0xFF) == 0x01) {
            return (int)(pci_read32(f->bus, f->dev, f->fn, (u8)(at + 4)) & 3);
        }
        at = (u8)((cap >> 8) & 0xFC);
    }
    return -1;
}

/* Writes D0 to the power management capability. */
static void power_on(const PciFunc *f) {
    u8 at = (u8)(pci_read32(f->bus, f->dev, f->fn, 0x34) & 0xFC);
    for (int guard = 0; at && guard < 48; guard++) {
        const u32 cap = pci_read32(f->bus, f->dev, f->fn, at);
        if ((cap & 0xFF) == 0x01) {
            const u32 csr = pci_read32(f->bus, f->dev, f->fn, (u8)(at + 4));
            pci_write32(f->bus, f->dev, f->fn, (u8)(at + 4), csr & ~0x8003u); /* D0; PME status kept */
            return;
        }
        at = (u8)((cap >> 8) & 0xFC);
    }
}

static void log_bars(const PciFunc *f) {
    for (u32 bar = 0; bar < 6; bar++) {
        u32 lo = pci_read32(f->bus, f->dev, f->fn, (u8)(0x10 + bar * 4));
        if (lo == 0) {
            continue;
        }
        if (lo & 1) {
            klog("gpu:   bar%u io 0x%x\n", bar, (u64)(lo & ~3u));
            continue;
        }
        const int is64 = ((lo >> 1) & 3) == 2;
        u64 base = pci_bar_mem(f, bar);
        klog("gpu:   bar%u mem%s%s 0x%x\n", bar, is64 ? "64" : "32", (lo & 8) ? " prefetch" : "", base);
        if (is64) {
            bar++;
        }
    }
}

/* ------------------------------------------------------------------ AMD */

/* Legacy register offsets every AMD GPU of this era answers before any
 * driver setup (dword index * 4 = byte offset in the register BAR). */
#define AMD_MM_INDEX (0x0 * 4)
#define AMD_MM_DATA (0x1 * 4)
#define AMD_MM_INDEX_HI (0x6 * 4)
#define AMD_DRIVER_SCRATCH_0 (0x94 * 4)
#define AMD_DRIVER_SCRATCH_1 (0x95 * 4)
#define AMD_DRIVER_SCRATCH_2 (0x96 * 4)
#define AMD_RCC_CONFIG_MEMSIZE (0xde3 * 4)
#define AMD_MP0_C2PMSG_33 (0x16061 * 4)
#define AMD_IP_DISCOVERY_VERSION (0x16A00 * 4)
#define AMD_REG_PAGES 128 /* 512 KiB: the legacy registers above all fit */

static u8 g_discovery[AMDIP_TMR_SIZE];
static AmdIpList g_ips;

static u32 rreg(volatile u8 *r, u32 off) { return *(volatile u32 *)(r + off); }
static void wreg(volatile u8 *r, u32 off, u32 v) { *(volatile u32 *)(r + off) = v; }

/* Reads VRAM through the MM_INDEX/MM_DATA window (no aperture mapping
 * needed), restoring the window afterwards. */
static void vram_read(volatile u8 *r, u64 pos, u8 *dst, u32 len) {
    const u32 saved_index = rreg(r, AMD_MM_INDEX), saved_hi = rreg(r, AMD_MM_INDEX_HI);
    u32 hi = ~0u;
    for (u32 i = 0; i + 4 <= len; i += 4, pos += 4) {
        const u32 want_hi = (u32)(pos >> 31);
        wreg(r, AMD_MM_INDEX, (u32)pos | 0x80000000u);
        if (want_hi != hi) {
            wreg(r, AMD_MM_INDEX_HI, want_hi);
            hi = want_hi;
        }
        const u32 v = rreg(r, AMD_MM_DATA);
        dst[i] = (u8)v;
        dst[i + 1] = (u8)(v >> 8);
        dst[i + 2] = (u8)(v >> 16);
        dst[i + 3] = (u8)(v >> 24);
    }
    wreg(r, AMD_MM_INDEX_HI, saved_hi);
    wreg(r, AMD_MM_INDEX, saved_index);
}

static u32 le32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

static void amd_survey(const PciFunc *f) {
    if (!pci_bar_mem(f, 5)) {
        klog("gpu:   amd: no register BAR (bar5)\n");
        return;
    }
    volatile u8 *r = pci_map_bar(f, 5, AMD_REG_PAGES);
    if (!r) {
        klog("gpu:   amd: cannot map the registers\n");
        return;
    }
    const u32 psp = rreg(r, AMD_MP0_C2PMSG_33);
    const u32 memsize = rreg(r, AMD_RCC_CONFIG_MEMSIZE); /* MiB */
    klog("gpu:   amd: vram %u MiB, psp ready %s (0x%x), discovery register 0x%x\n", (u64)memsize,
         (psp & 0x80000000u) ? "yes" : "no", (u64)psp, (u64)rreg(r, AMD_IP_DISCOVERY_VERSION));
    if (memsize == 0 || memsize == 0xFFFFFFFFu) {
        klog("gpu:   amd: no VRAM size; the discovery table is elsewhere (system memory)\n");
        return;
    }
    u64 pos = ((u64)memsize << 20) - AMDIP_TMR_OFFSET;
    u8 sig[4];
    vram_read(r, pos, sig, 4);
    if (le32(sig) != AMDIP_BINARY_SIGNATURE) {
        /* The PSP may say where it put the table instead. */
        const u32 size = rreg(r, AMD_DRIVER_SCRATCH_2);
        const u64 at = ((u64)rreg(r, AMD_DRIVER_SCRATCH_1) << 32) | rreg(r, AMD_DRIVER_SCRATCH_0);
        klog("gpu:   amd: no table at the top of VRAM (0x%x); scratch says 0x%x size %u\n", (u64)le32(sig), at,
             (u64)size);
        if (!size) {
            return;
        }
        pos = at;
    }
    vram_read(r, pos, g_discovery, sizeof(g_discovery));
    const int rc = amdip_parse(g_discovery, sizeof(g_discovery), &g_ips);
    if (rc != AMDIP_OK) {
        klog("gpu:   amd: discovery table unreadable (%d) after %u blocks\n", rc, (u64)g_ips.count);
        return;
    }
    klog("gpu:   amd: discovery v%u.%u table v%u, %u dies, %u blocks\n", (u64)g_ips.binary_major,
         (u64)g_ips.binary_minor, (u64)g_ips.table_version, (u64)g_ips.dies, (u64)g_ips.count);
    /* One line per kind of block: name, version, how many. */
    for (u32 i = 0; i < g_ips.count; i++) {
        const AmdIp *ip = &g_ips.ip[i];
        int seen = 0;
        for (u32 k = 0; k < i; k++) {
            if (g_ips.ip[k].hw_id == ip->hw_id) {
                seen = 1;
            }
        }
        if (seen) {
            continue;
        }
        u32 count = 0;
        for (u32 k = i; k < g_ips.count; k++) {
            count += g_ips.ip[k].hw_id == ip->hw_id;
        }
        const char *name = amdip_name(ip->hw_id);
        if (name) {
            klog("gpu:     %s %u.%u.%u x%u\n", name, (u64)ip->major, (u64)ip->minor, (u64)ip->revision, (u64)count);
        } else {
            klog("gpu:     hw%u %u.%u.%u x%u\n", (u64)ip->hw_id, (u64)ip->major, (u64)ip->minor, (u64)ip->revision,
                 (u64)count);
        }
    }
}

/* --------------------------------------------------------------- NVIDIA */

static const char *nvidia_family(u32 chip) {
    switch (chip >> 4) {
    case 0x16: return "Turing";
    case 0x17: return "Ampere";
    case 0x18: return "Hopper";
    case 0x19: return "Ada";
    case 0x1A:
    case 0x1B: return "Blackwell";
    default: return "unknown";
    }
}

static void nvidia_survey(const PciFunc *f, int pstate) {
    if (pstate > 0) {
        klog("gpu:   nvidia: powered down (D%d); not touched\n", pstate);
        return;
    }
    volatile u8 *r = pci_map_bar(f, 0, 1);
    if (!r) {
        klog("gpu:   nvidia: cannot map the registers\n");
        return;
    }
    /* PMC_BOOT_0 and, on Turing and later, PMC_BOOT_42 with the chip id. */
    const u32 boot0 = rreg(r, 0x000), boot42 = rreg(r, 0xA00);
    if (boot0 == 0xFFFFFFFFu) {
        klog("gpu:   nvidia: registers read all ones (powered off by the firmware?)\n");
        return;
    }
    const u32 chip = (boot42 >> 20) & 0x1FF;
    klog("gpu:   nvidia: boot0 0x%x boot42 0x%x: chip 0x%x (%s)\n", (u64)boot0, (u64)boot42, (u64)chip,
         nvidia_family(chip));
}

/* Which GPU's memory BAR holds the firmware's framebuffer: the BAR with
 * the highest base at or below it. */
static int screen_owner(const Found *found, u64 fb) {
    const PciFunc *best = 0;
    u32 best_bar = 0;
    u64 best_base = 0;
    for (u32 i = 0; i < found->n; i++) {
        for (u32 bar = 0; bar < 6; bar++) {
            u32 lo = pci_read32(found->f[i].bus, found->f[i].dev, found->f[i].fn, (u8)(0x10 + bar * 4));
            if (!lo || (lo & 1)) {
                continue;
            }
            const u64 base = pci_bar_mem(&found->f[i], bar);
            if (base && base <= fb && base >= best_base) {
                best = &found->f[i];
                best_bar = bar;
                best_base = base;
            }
            if (((lo >> 1) & 3) == 2) {
                bar++;
            }
        }
    }
    if (best && fb - best_base < (64ull << 30)) {
        klog("gpu: the screen (framebuffer 0x%x) is on %x:%x.%u (%04x:%04x) bar%u\n", fb, (u64)best->bus,
             (u64)best->dev, (u64)best->fn, (u64)best->vendor, (u64)best->device, (u64)best_bar);
        return (int)(best - found->f);
    }
    klog("gpu: the screen (framebuffer 0x%x) is not in a GPU BAR\n", fb);
    return -1;
}

static const PciOps g_pci_ops = {pci_read32, pci_write32};

/* Network controllers (class 02), so the boot log says what a network
 * driver would have to drive (0.18.2). */
static int log_net(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code != 0x02) {
        return 0;
    }
    const char *kind = f->subclass == 0x00 ? "ethernet" : f->subclass == 0x80 ? "other (often wi-fi)" : "network";
    const char *vendor = f->vendor == 0x10EC ? "Realtek" : f->vendor == 0x8086 ? "Intel" : f->vendor == 0x14C3 ? "MediaTek"
                         : f->vendor == 0x168C || f->vendor == 0x17CB ? "Qualcomm" : f->vendor == 0x14E4 ? "Broadcom" : "other";
    const u32 sub = pci_read32(f->bus, f->dev, f->fn, 0x2C);
    klog("net: %x:%x.%u %s %04x:%04x class 02%02x %s subsystem %04x:%04x\n", (u64)f->bus, (u64)f->dev, (u64)f->fn,
         vendor, (u64)f->vendor, (u64)f->device, (u64)f->subclass, kind, (u64)(sub & 0xFFFF), (u64)(sub >> 16));
    return 0;
}

static int add_net(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code == 0x02) {
        const int idx = pcidev_add(f->bus, f->dev, f->fn, 1);
        if (idx >= 0) {
            klog("net: device %d (%x:%x.%u) can be claimed by a driver\n", idx, (u64)f->bus, (u64)f->dev, (u64)f->fn);
        }
    }
    return 0;
}

/* Sound controllers (class 04): Intel HD Audio is 0403. A driver program
 * claims them (native/audio). One the firmware left in a sleep state is
 * brought back to D0 first: its registers do not answer below that. */
static int add_sound(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code != 0x04 || f->subclass == 0x00) {
        return 0;
    }
    const u32 sub = pci_read32(f->bus, f->dev, f->fn, 0x2C);
    const int state = power_state(f);
    klog("sound: %x:%x.%u %04x:%04x class 04%02x %s subsystem %04x:%04x power D%d\n", (u64)f->bus, (u64)f->dev,
         (u64)f->fn, (u64)f->vendor, (u64)f->device, (u64)f->subclass,
         f->subclass == 0x03 ? "HD Audio" : f->subclass == 0x01 ? "audio" : "multimedia", (u64)(sub & 0xFFFF),
         (u64)(sub >> 16), state < 0 ? 0 : state);
    if (f->subclass != 0x03) {
        return 0;
    }
    if (state > 0) {
        power_on(f);
    }
    const int idx = pcidev_add(f->bus, f->dev, f->fn, 1);
    if (idx >= 0) {
        klog("sound: device %d can be claimed by a driver\n", idx);
    }
    return 0;
}

u32 gpu_survey(u64 fb_phys) {
    pci_scan(log_net, 0);
    Found found = {0};
    pci_scan(collect, &found);
    if (found.n == 0) {
        klog("gpu: no display controller\n");
    }
    for (u32 i = 0; i < found.n; i++) {
        const PciFunc *f = &found.f[i];
        const u32 sub = pci_read32(f->bus, f->dev, f->fn, 0x2C);
        const u32 cmd = pci_read32(f->bus, f->dev, f->fn, 0x04);
        const int pstate = power_state(f);
        const char *vendor = f->vendor == 0x1002 ? "AMD" : f->vendor == 0x10DE ? "NVIDIA"
                             : f->vendor == 0x8086 ? "Intel" : f->vendor == 0x1234 ? "QEMU" : "other";
        klog("gpu: %x:%x.%u %s %04x:%04x class %02x%02x rev %02x subsystem %04x:%04x power D%d memory %s\n",
             (u64)f->bus, (u64)f->dev, (u64)f->fn, vendor, (u64)f->vendor, (u64)f->device, (u64)f->class_code,
             (u64)f->subclass, (u64)(pci_read32(f->bus, f->dev, f->fn, 0x08) & 0xFF), (u64)(sub & 0xFFFF),
             (u64)(sub >> 16), pstate < 0 ? 0 : pstate, (cmd & 2) ? "on" : "off");
        log_bars(f);
        if (f->vendor == 0x10DE && !(cmd & 2) && pstate == 0) {
            /* A hybrid laptop's NVIDIA GPU is powered (D0) but the firmware
             * never turned its memory decoding on. Turn it on just to read
             * the chip id registers, then put it back as it was (0.17.2). */
            pci_write32(f->bus, f->dev, f->fn, 0x04, (cmd | 2u) & 0xFFFFu);
            nvidia_survey(f, pstate);
            pci_write32(f->bus, f->dev, f->fn, 0x04, cmd & 0xFFFFu);
            continue;
        }
        if (!(cmd & 2)) {
            continue; /* memory decoding off: don't touch its registers */
        }
        if (f->vendor == 0x1002) {
            amd_survey(f);
        } else if (f->vendor == 0x10DE) {
            nvidia_survey(f, pstate);
        }
    }
    int screen = -1;
    if (found.n && fb_phys) {
        screen = screen_owner(&found, fb_phys);
    }
    /* 0.18.0: the others can be owned by a driver program. */
    pcidev_set_ops(&g_pci_ops);
    for (u32 i = 0; i < found.n; i++) {
        const int idx = pcidev_add(found.f[i].bus, found.f[i].dev, found.f[i].fn, (int)i != screen);
        if (idx >= 0 && (int)i != screen) {
            TweakPciDevice info;
            pcidev_info(0, (u32)idx, &info);
            klog("gpu: device %d (%x:%x.%u) can be claimed by a driver\n", idx, (u64)info.bus, (u64)info.dev,
                 (u64)info.fn);
            for (int b = 0; b < 6; b++) {
                if (info.bar_size[b]) {
                    klog("gpu:   bar%d 0x%x size %u KiB\n", b, info.bar_base[b], info.bar_size[b] >> 10);
                }
            }
        }
    }
    /* 0.19.0: network controllers too, for a network driver program. */
    pci_scan(add_net, 0);
    pci_scan(add_sound, 0);
    return found.n;
}
