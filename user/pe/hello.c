#include "tkpe.h"

/* "Hello World.exe": a self-contained Windows executable (no imports).
 * The kernel maps it, relocates it if needed, and starts its first thread
 * at mainCRTStartup. It checks what a Windows x64 image may assume at
 * entry, then exits with status 0x77. */

/* A pointer to itself: a DIR64 base relocation the kernel must apply for
 * any non-preferred base. Exported so the M7 acceptance program can find
 * it in a mapped copy and check the relocation. */
__declspec(dllexport) const void *tweak_self = &tweak_self;
static const char *const g_msg = "pe: hello from a windows exe\n"; /* relocated pointer in .rdata */
static int g_data = 41;            /* .data, writable */
static char g_bss[8192];           /* .bss, zero-filled */

static int check(void) {
    if (__ImageBase[0] != 'M' || __ImageBase[1] != 'Z') return 1;
    if (tweak_self != &tweak_self) return 2;
    for (u64 i = 0; i < sizeof(g_bss); i++) {
        if (g_bss[i]) return 3;
    }
    g_bss[100] = 1;
    g_data++;
    if (g_data != 42) return 4;
    return 0;
}

/* The entry gets RSP = 8 mod 16, like any called function: clang's
 * prologue relies on that for aligned spills, and this checks it. */
__attribute__((naked)) void mainCRTStartup(void) {
    __asm__ volatile(
        "mov %rsp, %rax\n"
        "and $15, %rax\n"
        "cmp $8, %rax\n"
        "jne 1f\n"
        "sub $40, %rsp\n"
        "call hello_main\n"
        "1: mov $2, %eax\n"       /* SYS_EXIT */
        "mov $0x55, %edi\n"       /* misaligned stack */
        "syscall\n"
        "ud2\n");
}

void hello_main(void) {
    int bad = check();
    if (bad) {
        tk_exit(0x60 + bad);
    }
    tk_say(g_msg);
    tk_exit(0x77);
}
