#include "tweak/arch.h"
#include "tweak/bootinfo.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/task.h"
#include "tweak/timer.h"
#include "tweak/process.h"
#include "tweak/uefi_mem.h"
#include "tweak/version.h"
#include "tweak/vmm.h"
#include "kernel/core/fbcon.h"
#include "kernel/core/earlymark.h"
#include "kernel/platform/pc/ps2.h"
#include "tweak/dev.h"
#include "kernel/platform/pc/pic.h"
#include "kernel/platform/pc/pit.h"
#include "kernel/platform/pc/apic.h"
#include "kernel/platform/pc/delay.h"
#include "tweak/device.h"
#include "tweak/acpi.h"
#include "tweak/pci.h"
#include "tweak/iommu.h"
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
        klog("acpi: rsdp=%p\n", (void *)h->rsdp_phys);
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
    early_mark(handoff, 4); /* green: C code runs */
    FbInfo fb = {0};
    /* Any address: the loader identity-maps a framebuffer above 4 GiB too
     * (laptops with resizable BAR put it hundreds of GiB up), and the
     * console moves to its own mapping before the low half goes away. */
    if (handoff && handoff->fb.base != 0) {
        fb = handoff->fb;
    }
    console_init(handoff ? &fb : 0);
    /* Console setup clears the screen: redraw the whole row so a photo
     * shows every step up to here, ending with blue (console set up). */
    for (u32 step = 1; step <= 5; step++) {
        early_mark(handoff, step);
    }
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

    /* M7: memory types, then RAM above 4 GiB. */
    if (arch_pat_init() == 0) {
        klog("pat: wb wt uc- uc wc wt uc- uc maxphys=%p\n", (void *)arch_phys_limit());
    } else {
        klog("pat: unavailable, write-combining degrades to MTRR types\n");
    }
    u64 hhdm_end = vmm_map_high(handoff->mem, handoff->mem_count);
    if (pmm_init_high(handoff->mem, handoff->mem_count, hhdm_end) != 0) {
        klog("pmm: high memory has no room for its bitmap, ignored\n");
    }
    for (u32 i = 0; i < handoff->reserve_count; i++) {
        pmm_reserve(handoff->reserve[i].base, handoff->reserve[i].length);
    }
    if (handoff->fb.base && handoff->fb.size) {
        pmm_reserve(handoff->fb.base, handoff->fb.size);
    }
    if (fbcon_ready() && handoff->fb.base && handoff->fb.size) {
        u64 v = vmm_map_mmio(handoff->fb.base, handoff->fb.size, TWEAK_VMM_WC);
        if (v) {
            fbcon_use_mapping(v);
            klog("fb: write-combining at %p\n", (void *)v);
        }
    }
    if (fbcon_ready() && !fbcon_mapped() && handoff->fb.base + handoff->fb.size > TWEAK_HHDM_SIZE) {
        /* Only the loader's identity map reaches it, and user address
         * spaces don't carry that: stop drawing rather than fault later. */
        klog("fb: no mapping above 4 GiB, console continues on serial only\n");
        fbcon_detach();
    }
    int hi = pmm_high_self_test();
    if (hi < 0) {
        panic("high pmm self-test failed");
    }
    klog("pmm: above-4g %s pages=%u hhdm-end=%p total-free=%u\n", hi == 0 ? "self-test ok" : "none",
         (unsigned)pmm_high_usable_pages(), (void *)hhdm_end, (unsigned)pmm_free_pages());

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
    tsc_calibrate();

    /* M7: ACPI tables, then move interrupts to the APICs when they exist. */
    if (acpi_init(handoff->rsdp_phys) == 0 && apic_init() == 0 && apic_switch(100) == 0) {
        u64 before = timer_ticks();
        if (timer_wait_ticks(3, 400000000ULL) != 0) {
            panic("lapic timer did not tick");
        }
        klog("timer: source=lapic ticks=%u->%u\n", (unsigned)before, (unsigned)timer_ticks());
    } else {
        klog("timer: source=pit (no usable APIC)\n");
    }

    (void)pci_init();
    if (iommu_init() == 0) {
        int rc = iommu_self_test();
        if (rc != 0) {
            klog("iommu: self-test failed rc=%d\n", rc);
            panic("iommu self-test failed");
        }
        klog("iommu: self-test ok (domain map, lookup, unmap, invalidate, completion wait)\n");
    }
    device_init();

    fbdev_init(&handoff->fb);
    (void)ps2_init();

    task_init();
    task_spawn("m0-worker", m0_worker);
    task_yield();
    if (g_worker_hits != 1) {
        panic("worker task did not run");
    }
    klog("task: idle resumed count=%u\n", task_count());

    klog("M0_OK %s %s idle ticks=%u\n", TWEAK_KERNEL_NAME, TWEAK_KERNEL_VERSION,
         (unsigned)timer_ticks());
    process_enter();
}
