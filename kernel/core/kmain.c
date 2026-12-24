#include "tweak/arch.h"
#include "tweak/bootinfo.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/task.h"
#include "tweak/timer.h"
#include "kernel/drivers/uhci.h"
#include "kernel/platform/pc/pci.h"
#include "kernel/drivers/xhci.h"
#include "tweak/process.h"
#include "tweak/uefi_mem.h"
#include "tweak/ventoy.h"
#include "tweak/version.h"
#include "tweak/vmm.h"
#include "kernel/core/fbcon.h"
#include "kernel/platform/pc/pic.h"
#include "kernel/platform/pc/pit.h"
#include "kernel/drivers/nvme.h"
#include "kernel/drivers/virtio.h"
#include "kernel/drivers/gpu.h"
#include "kernel/platform/pc/ps2.h"
#include "kernel/platform/pc/rtc.h"
#include "tweak/clock.h"
#include "tweak/display.h"
#include "tweak/input.h"
#include "tweak/volume.h"
#include "tweak_build.h"

static u64 g_heap_mapped;

static int heap_grow(u64 new_total) {
    while (g_heap_mapped < new_total) {
        u64 phys = pmm_alloc();
        if (phys == 0) {
            return -1;
        }
        if (arch_map4k(TWEAK_HEAP_BASE + g_heap_mapped, phys, TWEAK_VMM_WRITE) != 0) {
            pmm_free(phys);
            return -1;
        }
        g_heap_mapped += TWEAK_PAGE_SIZE;
    }
    return 0;
}

static volatile u32 g_worker_hits;
static volatile int g_have_xhci;
static volatile int g_have_uhci;

static int log_pci(const PciFunc *f, void *ctx) {
    (void)ctx;
    klog("pci: %02x:%02x.%u %04x:%04x class %02x.%02x.%02x\n", f->bus, f->dev, f->fn, f->vendor, f->device,
         f->class_code, f->subclass, f->prog_if);
    return 0;
}

void input_driver_counters(void *info) {
    TweakInputInfo *ii = info;
    ps2_counters(&ii->ps2_present, &ii->ps2_irqs, &ii->ps2_bytes);
    if (g_have_xhci) {
        u32 devices = 0, hubs = 0;
        xhci_counts(&devices, &ii->usb_keyboards, &ii->usb_mice, &hubs);
    }
    if (g_have_uhci) {
        u32 k = 0, m = 0, t = 0;
        uhci_counts(&k, &m, &t);
        ii->usb_keyboards += k;
        ii->usb_mice += m + t; /* a tablet is a pointer too */
    }
}

/* Every timer tick: USB (polled driver) and the PS/2 keyboard port. Also
 * called from long device waits (input_poll_in_wait): syscalls run with
 * interrupts off, so the tick cannot poll while a file-system write waits
 * on its disk, and keyboards would overflow and lose keys. A poll never
 * nests in another (a tick landing during one called from a wait). */
static int g_input_ready;
static void input_tick(void) {
    static volatile int busy;
    if (busy) {
        return;
    }
    busy = 1;
    if (g_have_xhci) {
        xhci_poll();
    }
    if (g_have_uhci) {
        uhci_poll();
    }
    ps2_poll();
    busy = 0;
}

void input_poll_in_wait(void) {
    if (g_input_ready) {
        input_tick();
    }
}

static void m0_worker(void) {
    g_worker_hits++;
    klog("task: worker ran id=%u name=%s\n", (unsigned)task_current_id(), task_current_name());
}

static void print_handoff(const TweakHandoff *h) {
    klog("%s %s %s\n", TWEAK_KERNEL_NAME, TWEAK_KERNEL_VERSION, TWEAK_KERNEL_ARCH);
    klog("build: %s %s\n", TWEAK_BUILD_ID, TWEAK_BUILD_DATE);
    klog("handoff: magic ok protocol=%s v%u\n", TWEAK_BOOT_PROTOCOL, h->version);
    klog("firmware: %s rev=%u\n", h->firmware_vendor[0] ? h->firmware_vendor : "(unknown)",
         h->firmware_revision);
    char vendor[13];
    u32 family = 0;
    u32 model = 0;
    arch_cpu_describe(vendor, &family, &model);
    klog("cpu: %s family=%u model=%u\n", vendor, family, model);
    klog("entry=%p pml4=%p kernel-phys=%p-%p\n", (void *)h->kernel_entry, (void *)h->pml4_phys,
         (void *)h->kernel_phys_lo, (void *)h->kernel_phys_hi);
    if (h->rsdp_phys) {
        klog("acpi: rsdp=%p recorded, not interpreted\n", (void *)h->rsdp_phys);
    } else {
        klog("acpi: rsdp not provided\n");
    }
    if (h->fb.base) {
        klog("fb: %ux%u pitch=%u fmt=%u base=%p size=%u\n", h->fb.width, h->fb.height,
             h->fb.pixels_per_scanline, h->fb.format, (void *)h->fb.base, (unsigned)h->fb.size);
    } else {
        klog("fb: not present, serial only\n");
    }
    u64 usable = 0;
    klog("uefi-mem: %u regions\n", h->mem_count);
    for (u32 i = 0; i < h->mem_count; i++) {
        const PhysRegion *r = &h->mem[i];
        klog("mem: base=%p len=%p kind=%s efi=%u\n", (void *)r->base, (void *)r->length,
             tweak_mem_kind_name(r->kind), r->efi_type);
        if (r->kind == TWEAK_MEM_USABLE) {
            usable += r->length;
        }
    }
    klog("mem: usable-bytes=%p\n", (void *)usable);
}

void kmain(TweakHandoff *handoff) {
    FbInfo fb = {0};
    /* The loader identity-maps the framebuffer wherever it is (also above
     * 4 GiB), so the console can draw from the first line. */
    if (handoff && handoff->fb.base != 0) {
        fb = handoff->fb;
    }
    console_init(handoff ? &fb : 0);
    if (handoff == 0 || handoff->magic != TWEAK_HANDOFF_MAGIC ||
        handoff->version != TWEAK_HANDOFF_VERSION) {
        panic("bad TweakHandoff");
    }
    print_handoff(handoff);
    if (fbcon_ready()) {
        klog("fb: self-test ok\n");
    }

    pmm_init(handoff->mem, handoff->mem_count);
    if (handoff->kernel_phys_hi > handoff->kernel_phys_lo) {
        pmm_reserve(handoff->kernel_phys_lo, handoff->kernel_phys_hi - handoff->kernel_phys_lo);
    }
    for (u32 i = 0; i < handoff->reserve_count; i++) {
        pmm_reserve(handoff->reserve[i].base, handoff->reserve[i].length);
    }
    if (handoff->fb.base && handoff->fb.size) {
        pmm_reserve(handoff->fb.base, handoff->fb.size);
    }
    if (pmm_self_test() != 0) {
        panic("pmm self-test failed");
    }
    klog("pmm: self-test ok free-pages=%u\n", (unsigned)pmm_free_pages());

    vmm_init(handoff->pml4_phys);
    if (vmm_self_test() != 0) {
        panic("vmm self-test failed");
    }
    klog("vmm: self-test ok hhdm=%p\n", (void *)TWEAK_HHDM_BASE);
    vmm_high_ram(handoff);
    if (fbcon_ready()) {
        if (fbcon_map_window(TWEAK_FBWIN_BASE, TWEAK_FBWIN_SIZE) == 0) {
            klog("fb: window %p -> phys %p\n", (void *)TWEAK_FBWIN_BASE, (void *)handoff->fb.base);
        } else {
            klog("fb: does not fit the framebuffer window\n");
        }
    }

    if (heap_grow(4 * TWEAK_PAGE_SIZE) != 0) {
        panic("heap backing failed");
    }
    heap_init((void *)(uptr)TWEAK_HEAP_BASE, g_heap_mapped, TWEAK_HEAP_SIZE, heap_grow);
    if (heap_self_test() != 0) {
        panic("heap self-test failed");
    }
    klog("heap: self-test ok committed=%u\n", (unsigned)heap_committed());

    arch_gdt_init();
    klog("gdt: loaded\n");
    arch_idt_init();
    arch_idt_self_test();
    klog("idt: self-test ok vector=0xF0\n");

    pc_interrupts_init();
    pit_init(100);
    arch_sti();
    if (timer_wait_ticks(3, 200000000ULL) != 0) {
        panic("timer did not tick");
    }
    klog("timer: self-test ok ticks=%u source=pit\n", (unsigned)timer_ticks());
    klog("timer: clock from the processor's counter, %u MHz\n", (unsigned)timer_calibrate());

    task_init();
    task_spawn("m0-worker", m0_worker);
    task_yield();
    if (g_worker_hits != 1) {
        panic("worker task did not run");
    }
    klog("task: idle resumed count=%u\n", task_count());

    klog("M0_OK %s %s idle ticks=%u\n", TWEAK_KERNEL_NAME, TWEAK_KERNEL_VERSION,
         (unsigned)timer_ticks());

    /* M9: wall clock for file timestamps. */
    u64 epoch = rtc_read_epoch();
    clock_set_boot(epoch);
    klog("rtc: epoch=%u\n", (unsigned)epoch);

    /* M7: storage. Must run before the first user address space exists, so
     * every user PML4 inherits the kernel MMIO window. */
    u32 ctrls = nvme_init();
    /* 0.20.0: virtual machines' disks (virtio-scsi, virtio-blk). */
    u32 vdisks = virtio_disk_init();
    /* 0.17.0: what GPUs this machine has (read-only). */
    gpu_survey(handoff->fb.base);
    {
        char brand[49];
        arch_cpu_brand(brand);
        klog("hw: cpu %s, memory %u MiB usable\n", brand, (unsigned)(pmm_usable_pages() >> 8));
    }
    /* 0.20.2: every PCI function, so a machine's hardware can be read from
     * the log (dmesg pci). */
    pci_scan(log_pci, 0);
    /* M8: keyboard and display for the native session. */
    input_init();
    if (ps2_init() != 0) {
        klog("ps2: no controller\n");
    }
    /* M12: USB keyboards and mice, polled from the timer tick. */
    u32 usb_disks = 0;
    timer_set_hook(input_tick);
    g_input_ready = 1;
    if (xhci_init()) {
        g_have_xhci = 1;
        xhci_settle(500);
        usb_disks = xhci_storage_start(); /* M16: USB sticks are disks too */
    }
    /* 0.20.2: UHCI, a VPS's USB: its tablet is the VNC console's pointer. */
    if (uhci_init()) {
        g_have_uhci = 1;
    }
    /* Booted by Ventoy from an image file: that image is a disk too. */
    ventoy_attach(&handoff->vtoy);
    /* Volumes: NVMe disks first, then USB ones, so numbering of the
     * machine's own disks does not depend on what is plugged in. */
    u32 vols = 0;
    for (u32 i = 0; i < blk_count(); i++) {
        vols += volume_scan(blk_get(i), i);
    }
    klog("storage: nvme=%u virtio=%u usb=%u disks=%u volumes=%u\n", ctrls, vdisks, usb_disks, blk_count(), vols);
    display_init(&handoff->fb);
    process_enter();
}
