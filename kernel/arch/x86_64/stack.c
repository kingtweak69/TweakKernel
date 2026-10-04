#include "tweak/arch.h"

extern void task_entry_asm(void);

u64 arch_forge_stack(u64 stack_top, u64 entry) {
    u64 *sp = (u64 *)stack_top;
    *(--sp) = (u64)(uptr)task_entry_asm;
    *(--sp) = 0; /* rbx */
    *(--sp) = 0; /* rbp */
    *(--sp) = entry; /* r12 */
    *(--sp) = 0; /* r13 */
    *(--sp) = 0; /* r14 */
    *(--sp) = 0; /* r15 */
    return (u64)sp;
}
