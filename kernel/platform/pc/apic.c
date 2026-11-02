#include "kernel/platform/pc/apic.h"
#include "kernel/platform/pc/pic.h"
#include "tweak/acpi.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/layout.h"
#include "tweak/timer.h"
#include "tweak/vmm.h"
#include "tweak/x86.h"

#define MSR_APIC_BASE 0x1Bu
#define APIC_BASE_ENABLE (1u << 11)
#define APIC_BASE_X2 (1u << 10)

#define LAPIC_ID 0x020u
#define LAPIC_VER 0x030u
#define LAPIC_TPR 0x080u
#define LAPIC_EOI 0x0B0u
#define LAPIC_SVR 0x0F0u
#define LAPIC_ESR 0x280u
#define LAPIC_LVT_TIMER 0x320u
#define LAPIC_LVT_LINT0 0x350u
#define LAPIC_LVT_ERROR 0x370u
#define LAPIC_TIMER_INIT 0x380u
#define LAPIC_TIMER_CUR 0x390u
#define LAPIC_TIMER_DIV 0x3E0u
#define LVT_MASKED (1u << 16)
#define LVT_PERIODIC (1u << 17)

#define MAX_IOAPICS 8u

typedef struct {
    u64 regs;
    u32 id;
    u32 gsi_base;
    u32 pins;
} IoApic;

typedef struct {
    u32 gsi;
    u16 flags;
    u8 present;
} IsaOverride;

static int g_x2;
static u64 g_lapic;
static int g_active;
static u32 g_bsp_id;
static IoApic g_io[MAX_IOAPICS];
static u32 g_io_count;
static IsaOverride g_iso[16];
static u32 g_cpus;

static u32 lapic_read(u32 reg) {
    return g_x2 ? (u32)x86_rdmsr(0x800u + (reg >> 4)) : mmio_read32(g_lapic + reg);
}

static void lapic_write(u32 reg, u32 v) {
    if (g_x2) {
        x86_wrmsr(0x800u + (reg >> 4), v);
    } else {
        mmio_write32(g_lapic + reg, v);
    }
}

void lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}

u32 lapic_id(void) {
    u32 v = lapic_read(LAPIC_ID);
    return g_x2 ? v : v >> 24;
}

int apic_active(void) {
    return g_active;
}

u32 apic_cpu_count(void) {
    return g_cpus;
}

static u32 io_read(const IoApic *io, u32 reg) {
    mmio_write32(io->regs, reg);
    return mmio_read32(io->regs + 0x10);
}

static void io_write(const IoApic *io, u32 reg, u32 v) {
    mmio_write32(io->regs, reg);
    mmio_write32(io->regs + 0x10, v);
}

static IoApic *io_for(u32 gsi) {
    for (u32 i = 0; i < g_io_count; i++) {
        if (gsi >= g_io[i].gsi_base && gsi < g_io[i].gsi_base + g_io[i].pins) {
            return &g_io[i];
        }
    }
    return 0;
}

int ioapic_route_gsi(u32 gsi, u8 vector, int level, int active_low) {
    IoApic *io = io_for(gsi);
    if (!io || vector < 32) {
        return -1;
    }
    u32 pin = gsi - io->gsi_base;
    u32 lo = vector | (active_low ? (1u << 13) : 0) | (level ? (1u << 15) : 0);
    io_write(io, 0x11 + 2 * pin, g_bsp_id << 24);
    io_write(io, 0x10 + 2 * pin, lo);
    return 0;
}

int ioapic_route_isa(u8 irq, u8 vector) {
    if (irq >= 16) {
        return -1;
    }
    u32 gsi = irq;
    int level = 0;
    int low = 0;
    if (g_iso[irq].present) {
        gsi = g_iso[irq].gsi;
        u16 pol = g_iso[irq].flags & 3;
        u16 trig = (g_iso[irq].flags >> 2) & 3;
        low = pol == 3;
        level = trig == 3;
    }
    return ioapic_route_gsi(gsi, vector, level, low);
}

void apic_msi_message(u8 vector, u64 *address, u32 *data) {
    /* 0xFEE00000 | destination << 12; physical mode, no redirection hint. */
    *address = 0xFEE00000ULL | ((u64)(g_bsp_id & 0xFF) << 12);
    *data = vector; /* fixed delivery, edge */
}

static void spurious(u8 vector) {
    (void)vector; /* never EOI'd */
}

static void parse_madt(const AcpiHeader *madt, u64 *lapic_phys) {
    const u8 *p = (const u8 *)madt;
    *lapic_phys = *(const u32 *)(p + 36);
    u32 off = 44;
    while (off + 2 <= madt->length) {
        u8 type = p[off];
        u8 len = p[off + 1];
        if (len < 2 || off + len > madt->length) {
            break;
        }
        const u8 *e = p + off;
        switch (type) {
        case 0: /* processor local APIC */
            if (len >= 8 && (*(const u32 *)(e + 4) & 3)) {
                g_cpus++;
            }
            break;
        case 1: /* I/O APIC */
            if (len >= 12 && g_io_count < MAX_IOAPICS) {
                u64 phys = *(const u32 *)(e + 4);
                u64 v = vmm_map_mmio(phys, 0x20, TWEAK_VMM_UC);
                if (v) {
                    IoApic *io = &g_io[g_io_count++];
                    io->regs = v;
                    io->id = e[2];
                    io->gsi_base = *(const u32 *)(e + 8);
                    io->pins = ((io_read(io, 1) >> 16) & 0xFF) + 1;
                }
            }
            break;
        case 2: /* interrupt source override */
            if (len >= 10 && e[2] == 0 && e[3] < 16) {
                g_iso[e[3]].gsi = *(const u32 *)(e + 4);
                g_iso[e[3]].flags = *(const u16 *)(e + 8);
                g_iso[e[3]].present = 1;
            }
            break;
        case 5: /* 64-bit LAPIC address override */
            if (len >= 12) {
                *lapic_phys = *(const u64 *)(e + 4);
            }
            break;
        case 9: /* processor local x2APIC */
            if (len >= 16 && (*(const u32 *)(e + 8) & 3)) {
                g_cpus++;
            }
            break;
        default:
            break;
        }
        off += len;
    }
}

int apic_init(void) {
    u32 a, b, c, d;
    x86_cpuid(1, 0, &a, &b, &c, &d);
    if ((d & (1u << 9)) == 0) {
        klog("apic: cpu has none\n");
        return -1;
    }
    const AcpiHeader *madt = acpi_find("APIC", 0);
    if (!madt) {
        klog("apic: no MADT\n");
        return -1;
    }
    u64 lapic_phys = 0;
    parse_madt(madt, &lapic_phys);
    if (g_io_count == 0) {
        klog("apic: MADT lists no IOAPIC\n");
        return -1;
    }
    u64 base = x86_rdmsr(MSR_APIC_BASE);
    /* x2APIC only when firmware already enabled it (leaving it is not
     * allowed without a reset). Switching to it ourselves is left until it
     * can be tested: QEMU 8.2's TCG does not emulate it. */
    if (base & APIC_BASE_X2) {
        g_x2 = 1;
    } else {
        x86_wrmsr(MSR_APIC_BASE, base | APIC_BASE_ENABLE);
        u64 phys = base & 0x000FFFFFFFFFF000ULL;
        if (!phys) {
            phys = lapic_phys;
        }
        g_lapic = vmm_map_mmio(phys, 0x1000, TWEAK_VMM_UC);
        if (!g_lapic) {
            return -1;
        }
    }
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_SVR, 0x100u | APIC_SPURIOUS_VECTOR);
    lapic_write(LAPIC_LVT_ERROR, LVT_MASKED | 0xFE);
    if (!g_x2) {
        lapic_write(LAPIC_ESR, 0);
    }
    arch_irq_install(APIC_SPURIOUS_VECTOR, spurious);
    g_bsp_id = lapic_id();
    for (u32 i = 0; i < g_io_count; i++) {
        for (u32 pin = 0; pin < g_io[i].pins; pin++) {
            io_write(&g_io[i], 0x10 + 2 * pin, LVT_MASKED);
        }
    }
    if (g_cpus == 0) {
        g_cpus = 1;
    }
    u32 overrides = 0;
    for (u32 i = 0; i < 16; i++) {
        overrides += g_iso[i].present;
    }
    klog("apic: lapic id=%u mode=%s ver=%x cpus=%u\n", (unsigned)g_bsp_id, g_x2 ? "x2apic" : "xapic",
         (unsigned)(lapic_read(LAPIC_VER) & 0xFF), (unsigned)g_cpus);
    for (u32 i = 0; i < g_io_count; i++) {
        klog("ioapic: id=%u gsi=%u-%u isa-overrides=%u\n", (unsigned)g_io[i].id, (unsigned)g_io[i].gsi_base,
             (unsigned)(g_io[i].gsi_base + g_io[i].pins - 1), (unsigned)overrides);
    }
    return 0;
}

static void lapic_timer_irq(u8 vector) {
    (void)vector;
    timer_on_tick();
    lapic_eoi();
}

int apic_switch(u32 hz) {
    if (hz == 0) {
        hz = 100;
    }
    /* Calibrate: count LAPIC timer decrements (divide 16) across ten ticks
     * of the PIT, which is still the system tick at 100 Hz. */
    lapic_write(LAPIC_TIMER_DIV, 0x3);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED | 32);
    u64 t = timer_ticks();
    for (u64 spin = 0; timer_ticks() == t; spin++) {
        if (spin > 1000000000ULL) {
            return -1;
        }
        arch_pause();
    }
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
    if (timer_wait_ticks(10, 2000000000ULL) != 0) {
        return -1;
    }
    u32 left = lapic_read(LAPIC_TIMER_CUR);
    lapic_write(LAPIC_TIMER_INIT, 0);
    u64 per_10ms = (0xFFFFFFFFull - left) / 10;
    u64 count = per_10ms * 100 / hz;
    if (count == 0 || count > 0xFFFFFFFFull) {
        return -1;
    }
    arch_cli();
    pic_set_masks(0xFF, 0xFF);
    arch_irq_install(32, lapic_timer_irq);
    g_active = 1;
    lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
    lapic_write(LAPIC_LVT_TIMER, LVT_PERIODIC | 32);
    lapic_write(LAPIC_TIMER_INIT, (u32)count);
    arch_sti();
    klog("apic: timer bus=%u kHz count=%u hz=%u\n", (unsigned)(per_10ms * 16 / 10), (unsigned)count, (unsigned)hz);
    return 0;
}
