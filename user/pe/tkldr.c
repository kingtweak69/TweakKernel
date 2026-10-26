#include "tkpe.h"

/* tkldr.dll: a minimal user-mode loader, the role TweakWin's ntdll plays.
 * PROCESS_CREATE_IMAGE starts the first thread here with the executable's
 * base in rcx and this DLL's base in rdx (Microsoft x64 ABI arguments).
 * It walks the executable's import directory, binds the few KERNEL32
 * functions it knows to its own implementations, makes the IAT writable
 * only while patching it (VM_PROTECT), and jumps to the entry point. */

#define SYS_PROCESS_SELF 34

static void __stdcall k32_OutputDebugStringA(const char *s) { tk_say(s); }
static __declspec(noreturn) void __stdcall k32_ExitProcess(unsigned int code) { tk_exit(code); }
static unsigned int __stdcall k32_GetCurrentProcessId(void) {
    return (unsigned int)tk_sys3(SYS_PROCESS_SELF, 0, 0, 0);
}

static const struct {
    const char *name;
    void *fn;
} g_k32[] = {
    {"OutputDebugStringA", (void *)k32_OutputDebugStringA},
    {"ExitProcess", (void *)k32_ExitProcess},
    {"GetCurrentProcessId", (void *)k32_GetCurrentProcessId},
};

static u32 rd32(const u8 *p) { return *(const u32 *)p; }

static int ieq(const char *a, const char *b) {
    for (;; a++, b++) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a;
        char y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static void fail(const char *why) {
    tk_say(why);
    tk_exit(0x7E);
}

__declspec(noreturn) void LdrStart(u64 exe, u64 self) {
    (void)self;
    const u8 *b = (const u8 *)exe;
    const u8 *nt = b + rd32(b + 0x3C);
    const u8 *opt = nt + 24;
    u32 entry = rd32(opt + 16);
    u32 imp = rd32(opt + 112 + 1 * 8);
    u32 iat = rd32(opt + 112 + 12 * 8);
    u32 iat_size = rd32(opt + 112 + 12 * 8 + 4);
    if (iat && iat_size) {
        u64 lo = (exe + iat) & ~0xFFFull;
        u64 hi = (exe + iat + iat_size + 0xFFF) & ~0xFFFull;
        if (tk_sys3(SYS_VM_PROTECT, lo, hi - lo, 3) < 0) fail("ldr: protect rw failed\n");
    }
    for (const u8 *d = b + imp; imp && rd32(d + 12); d += 20) {
        const char *dll = (const char *)(b + rd32(d + 12));
        if (!ieq(dll, "KERNEL32.dll")) fail("ldr: unknown dll\n");
        u64 *thunk = (u64 *)(b + rd32(d + 16));
        const u64 *names = (const u64 *)(b + (rd32(d) ? rd32(d) : rd32(d + 16)));
        for (; *names; names++, thunk++) {
            if (*names >> 63) fail("ldr: ordinal import\n");
            const char *name = (const char *)(b + (*names & 0x7FFFFFFF) + 2);
            void *fn = 0;
            for (u64 k = 0; k < sizeof(g_k32) / sizeof(g_k32[0]); k++) {
                if (streq(name, g_k32[k].name)) fn = g_k32[k].fn;
            }
            if (!fn) fail("ldr: unknown import\n");
            *thunk = (u64)fn;
        }
    }
    if (iat && iat_size) {
        u64 lo = (exe + iat) & ~0xFFFull;
        u64 hi = (exe + iat + iat_size + 0xFFF) & ~0xFFFull;
        if (tk_sys3(SYS_VM_PROTECT, lo, hi - lo, 1) < 0) fail("ldr: protect ro failed\n");
    }
    tk_say("ldr: imports bound\n");
    ((void (*)(void))(exe + entry))();
    tk_exit(0x7F);
}

/* The DLL entry point named in the PE header (lld-link /entry:). The
 * kernel already left RSP as a callee sees it (a null return address with
 * home space above), so a tail jump keeps the ABI exact. */
__attribute__((naked)) void LdrEntry(void) {
    __asm__ volatile("jmp LdrStart\n");
}
