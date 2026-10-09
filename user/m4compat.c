#include "m4lib.h"

/* Adversarial probe: try to leave 64-bit mode from ring 3.
 *
 * Far-return into selector 0x2B (GDT index 5). If that descriptor were a
 * present DPL3 32-bit code segment, this would enter compatibility mode and
 * the following SYSCALL would, on AMD, dispatch through IA32_CSTAR rather
 * than the 64-bit entry stub. With the descriptor removed the far return
 * faults (#GP/#NP) at CPL 3 and the kernel contains it, terminating this
 * process with reason FAULT. The 32-bit block below must never execute; if
 * it ever did, the SYSCALL leaves user mode and nothing here resumes.
 *
 * The process is expected to be killed by the kernel, so main never returns.
 */
void main(void) {
    __asm__ volatile(
        "pushq $0x2B\n\t"        /* target CS: the (now absent) compat segment */
        "leaq 2f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"              /* faults here on the CS load when 0x2B is null */
        ".code32\n\t"
        "2:\n\t"
        "movl $0, %%eax\n\t"     /* would be a compat-mode SYSCALL via CSTAR */
        "syscall\n\t"
        ".code64\n\t"
        ::: "rax", "rcx", "r11", "memory");
    /* Only reached if the transfer neither faulted nor left user mode. */
    tweak_write("m4: FAIL compat reachable\n", 26);
    tweak_exit(123);
}
