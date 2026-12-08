#include "kernel/platform/pc/uart.h"
#include "tweak/panic.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/task.h"
#include "tweak/timer.h"

static int g_panicking;

static void stack_trace(void) {
    u64 *frame = 0;
    __asm__ volatile("mov %%rbp, %0" : "=r"(frame));
    klog("stack:\n");
    for (int i = 0; i < 8 && frame; i++) {
        if (((u64)frame & 7ULL) != 0) {
            break;
        }
        u64 next = frame[0];
        u64 ret = frame[1];
        klog("  #%d rbp=%p ret=%p\n", i, (void *)frame, (void *)ret);
        if (next <= (u64)frame) {
            break;
        }
        frame = (u64 *)next;
    }
}

void panic_at(const char *file, int line, const char *msg) {
    arch_cli();
    if (g_panicking) {
        klog("PANIC: recursive panic\n");
        uart_flush();
        for (;;) {
            arch_halt();
        }
    }
    g_panicking = 1;
    klog("\nPANIC: %s\n", msg ? msg : "(no message)");
    klog("  at %s:%d\n", file ? file : "?", line);
    klog("  task=%s id=%u ticks=%u\n", task_current_name(), (unsigned)task_current_id(),
         (unsigned)timer_ticks());
    arch_dump_state();
    stack_trace();
    uart_flush();
    for (;;) {
        arch_halt();
    }
}
