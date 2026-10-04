#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/panic.h"

typedef struct TWEAK_PACKED {
    u16 off0;
    u16 sel;
    u8 ist;
    u8 type;
    u16 off1;
    u32 off2;
    u32 zero;
} IdtGate;

typedef struct TWEAK_PACKED {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rdi, rsi, rbp, rbx, rdx, rcx, rax;
    u64 vector;
    u64 err;
    u64 rip, cs, rflags, rsp, ss;
} InterruptFrame;

static IdtGate g_idt[256];
static ArchIrqFn g_irq[256];
static volatile InterruptFrame *g_last;
static volatile u64 g_soft_hits;

extern void isr_dispatch(InterruptFrame *frame);

static void set_gate(int vec, void (*fn)(void), u8 ist) {
    u64 addr = (u64)(uptr)fn;
    g_idt[vec].off0 = (u16)(addr & 0xFFFF);
    g_idt[vec].sel = 0x08;
    g_idt[vec].ist = ist;
    g_idt[vec].type = 0x8E;
    g_idt[vec].off1 = (u16)((addr >> 16) & 0xFFFF);
    g_idt[vec].off2 = (u32)(addr >> 32);
    g_idt[vec].zero = 0;
}

#include "isr_table.h"

static const char *exc_name(u64 vec) {
    static const char *names[] = {
        "divide", "debug", "nmi", "breakpoint", "overflow", "bound", "invalid-opcode",
        "device", "double-fault", "coprocessor", "invalid-tss", "segment", "stack",
        "general-protection", "page-fault", "reserved", "x87", "alignment", "machine-check",
        "simd", "virtualization", "control-protection"};
    if (vec < sizeof(names) / sizeof(names[0])) {
        return names[vec];
    }
    return "exception";
}

void isr_dispatch(InterruptFrame *frame) {
    g_last = frame;
    if (frame->vector < 32) {
        klog("exception: vec=%u (%s) err=%x rip=%p cs=%x rflags=%x rsp=%p\n",
             (unsigned)frame->vector, exc_name(frame->vector), frame->err, (void *)frame->rip,
             (unsigned)frame->cs, frame->rflags, (void *)frame->rsp);
        if (frame->vector == 14) {
            klog("  cr2=%p\n", (void *)arch_read_cr2());
        }
        panic("unhandled cpu exception");
    }
    ArchIrqFn fn = g_irq[frame->vector];
    if (fn) {
        fn((u8)frame->vector);
    }
}

void arch_irq_install(u8 vector, ArchIrqFn fn) {
    g_irq[vector] = fn;
}

void arch_idt_init(void) {
    for (int i = 0; i < 256; i++) {
        g_irq[i] = 0;
    }
    for (int i = 0; i < 256; i++) {
        set_gate(i, g_isr[i], i == 8 ? 1 : 0);
    }
    struct TWEAK_PACKED {
        u16 limit;
        u64 base;
    } idtr;
    idtr.limit = sizeof(g_idt) - 1;
    idtr.base = (u64)(uptr)g_idt;
    __asm__ volatile("lidt %0" ::"m"(idtr) : "memory");
}

static void soft_irq(u8 vector) {
    (void)vector;
    g_soft_hits++;
}

void arch_idt_self_test(void) {
    g_soft_hits = 0;
    arch_irq_install(0xF0, soft_irq);
    __asm__ volatile("int $0xF0");
    if (g_soft_hits != 1) {
        panic("idt self-test failed");
    }
}

void arch_dump_state(void) {
    klog("  cr0=%p cr2=%p cr3=%p cr4=%p\n", (void *)arch_read_cr0(), (void *)arch_read_cr2(),
         (void *)arch_read_cr3(), (void *)arch_read_cr4());
    if (g_last) {
        klog("  last-int vec=%u err=%x rip=%p rsp=%p\n", (unsigned)g_last->vector, g_last->err,
             (void *)g_last->rip, (void *)g_last->rsp);
    }
}
