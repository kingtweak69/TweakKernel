/* TweakLinux native M0: Linux x86-64 guest -> TweakKernel ABI 2.
 * Freestanding and single-threaded. First bring-up for static ET_EXEC:
 * Linux read-only file I/O, write, getpid and exit; others return ENOSYS.
 * NOT a sandbox. The guest shares the runtime's process address space.
 */
#include <stdint.h>
#include <stddef.h>
#include "tweak/syscall.h"
#include "decode_native.h"

#define TL_FILE_MAX (4u * 1024u * 1024u)
#define TL_SEG_MAX 16u
#define TL_PATCH_MAX 4096u
#define TL_PAGE 4096ull
#define TL_STACK (1024ull * 1024ull)
#define TL_ET_EXEC 2u
#define TL_ET_DYN 3u
#define TL_INTERP_BASE 0x30000000ull
#define TL_AUX_PHDR 3u
#define TL_AUX_PHENT 4u
#define TL_AUX_PHNUM 5u
#define TL_AUX_PAGESZ 6u
#define TL_AUX_BASE 7u
#define TL_AUX_ENTRY 9u
#define TL_EM_X86_64 62u
#define TL_PT_LOAD 1u
#define TL_PT_PHDR 6u
#define TL_PT_DYNAMIC 2u
#define TL_PT_INTERP 3u
#define TL_PF_X 1u
#define TL_PF_W 2u
#define TL_PF_R 4u

/* Linux numbers for guests ONLY; TweakKernel uses TWEAK_SYS_* values. */
#define LINUX_BRK 12ull
#define LINUX_GETUID 102ull
#define LINUX_GETGID 104ull
#define LINUX_GETEUID 107ull
#define LINUX_GETEGID 108ull
#define LINUX_ARCH_PRCTL 158ull
#define LINUX_GETTID 186ull
#define LINUX_SET_TID_ADDRESS 218ull
#define LINUX_WRITE 1ull
#define LINUX_GETPID 39ull
#define LINUX_EXIT 60ull
#define LINUX_EXIT_GROUP 231ull

struct elf_ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
_Static_assert(sizeof(struct elf_ehdr) == 64, "ELF64 ehdr");
_Static_assert(sizeof(struct elf_phdr) == 56, "ELF64 phdr");
_Static_assert(sizeof(TweakStartup) == 176, "TweakStartup v1");
_Static_assert(sizeof(TweakExceptionRecord) == 192, "TweakExceptionRecord v1");

typedef struct {
    uint64_t rip;
    uint8_t length;
} Patch;
static uint8_t file_data[TL_FILE_MAX];
static struct elf_phdr main_phdrs[TL_SEG_MAX];
static char interp_path[260];
static uint64_t linux_entry, linux_phdr, linux_phent, linux_phnum, linux_interp_base;
static Patch patches[TL_PATCH_MAX];
static uint32_t npatches;
static uint64_t guest_pid;
static int64_t stdout_handle;

extern void tl_enter_guest(uint64_t entry, uint64_t stack) __attribute__((noreturn));

static inline int64_t tk6(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                          uint64_t d, uint64_t e, uint64_t f) {
    int64_t ret;
    register uint64_t r10 __asm__("r10") = d;
    register uint64_t r8 __asm__("r8") = e;
    register uint64_t r9 __asm__("r9") = f;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}
static int64_t tk3(uint64_t n, uint64_t a, uint64_t b, uint64_t c) {
    return tk6(n,a,b,c,0,0,0);
}
__attribute__((noreturn)) static void die(uint64_t status) {
    (void)tk3(TWEAK_SYS_EXIT,status,0,0);
    for (;;) __asm__ volatile("ud2");
}
static size_t str_len(const char *s) {
    size_t n = 0;
    while (s && s[n] && n < 4096) ++n;
    return n;
}
static void printn(const char *str, size_t n) {
    while (n) {
        uint64_t part = n > 256 ? 256 : n;
        (void)tk3(TWEAK_SYS_DEBUG,(uint64_t)str,part,0);
        n -= (size_t)part;
        str += part;
    }
}
static void println(const char *s) {
    printn(s,str_len(s));
    printn("\n",1);
}
static void trace_vm_hex(const char *label, uint64_t value) {
    char out[18];
    out[0] = '0'; out[1] = 'x';
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t shift = (15u-i)*4u;
        uint32_t d = (uint32_t)((value >> shift) & 15u);
        out[2+i] = (char)(d < 10u ? '0'+d : 'a'+d-10u);
    }
    printn(label,str_len(label));
    printn(out,sizeof(out));
    printn("\n",1);
}
__attribute__((noreturn)) static void fail(const char *why) {
    printn("TweakLinux native: ",19);
    println(why);
    die(125);
}
static void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n) {
    for (size_t i=0;i<n;++i) dst[i] = src[i];
}
static void zero_bytes(uint8_t *dst, size_t n) {
    for (size_t i=0;i<n;++i) dst[i] = 0;
}
static uint64_t page_down(uint64_t n) { return n & ~(TL_PAGE-1); }
static uint64_t page_up(uint64_t n) { return (n + TL_PAGE-1) & ~(TL_PAGE-1); }

/* Reject any #UD that wasn't caused by our own SYSCALL -> UD2 rewrite. */
static int lookup_patch(uint64_t rip) {
    for (uint32_t i=0;i<npatches;++i)
        if (patches[i].rip == rip) return patches[i].length;
    return -1;
}
static void patch_text(uint8_t *text, uint64_t va, uint64_t n) {
    uint64_t pos = 0;
    while (pos<n) {
        struct tl_insn ins;
        int pad = 0;
        if (tl_next(text+pos,(size_t)(n-pos),&ins,&pad) != 0 || ins.len <= 0)
            fail("unsupported executable instruction in guest");
        if (ins.is_syscall) {
            if (npatches == TL_PATCH_MAX) fail("too many Linux syscall sites");
            uint64_t off = pos + (uint64_t)ins.op_off;
            if (off+2>n || text[off]!=0x0f || text[off+1]!=0x05)
                fail("decoder disagrees on Linux syscall");
            /* #UD reports the actual UD2 opcode address, not a preceding
             * REX prefix. Resume after the complete prefixed instruction. */
            patches[npatches].rip = va + off;
            patches[npatches].length = (uint8_t)(ins.len - ins.op_off);
            ++npatches;
            text[off+1] = 0x0b; /* 0F 05 -> 0F 0B, #UD */
        }
        pos += (uint64_t)ins.len;
    }
}
#include "native_files.h"
#include "native_vm.h"

static int64_t linux_write(uint64_t fd, uint64_t ptr, uint64_t count) {
    if (fd != 1 && fd != 2) return -9; /* EBADF */
    if (count > (1ull<<20)) return -22; /* EINVAL */
    if (!count) return 0;
    /* TweakKernel validates the user buffer for each DEBUG/PIPE_WRITE.
     * No guest process isolation yet. */
    const uint8_t *buf = (const uint8_t *)(uintptr_t)ptr;
    uint64_t done = 0;
    while (done < count) {
        uint64_t part = count-done;
        if (part>256) part=256;
        int64_t r = stdout_handle > 0 ?
            tk3(TWEAK_SYS_PIPE_WRITE,(uint64_t)stdout_handle,(uint64_t)(buf+done),part) :
            tk3(TWEAK_SYS_DEBUG,(uint64_t)(buf+done),part,0);
        if (r < 0) return done ? (int64_t)done : -5; /* EIO */
        if (stdout_handle>0 && r==0) return (int64_t)done;
        done += stdout_handle>0 ? (uint64_t)r : part;
    }
    return (int64_t)done;
}
/* glibc/musl start-up essentials: Linux arch_prctl passes FS/GS base
 * through to the real TweakKernel TLS syscalls. No Linux kernel involved. */
static int64_t tl_linux_arch_prctl(uint64_t code, uint64_t arg) {
    uint64_t which;
    if (code == 0x1002ull || code == 0x1003ull) which = TWEAK_TLS_FS;
    else if (code == 0x1001ull || code == 0x1004ull) which = TWEAK_TLS_GS;
    else return -22; /* EINVAL */
    if (code == 0x1002ull || code == 0x1001ull)
        return tl_linux_error(tk3(TWEAK_SYS_TLS_SET, which, arg, 0));
    if (!arg) return -14; /* EFAULT */
    int64_t v = tk3(TWEAK_SYS_TLS_GET, which, 0, 0);
    if (v < 0) return tl_linux_error(v);
    *(uint64_t *)(uintptr_t)arg = (uint64_t)v;
    return 0;
}

/* Minimal single-process brk arena. The Linux syscall returns the current
 * break on failure, unlike most Linux syscalls. This is not a general
 * Linux address-space manager and cannot support untrusted programs. */
static uint64_t tl_brk_current;
static uint64_t tl_linux_brk(uint64_t wanted) {
    const uint64_t start = 0x50000000ull;
    const uint64_t capacity = 8ull * 1024ull * 1024ull;
    if (!tl_brk_current) {
        int64_t m = tk6(TWEAK_SYS_VM_RESERVE, start, capacity,
                        TWEAK_PROT_READ | TWEAK_PROT_WRITE,
                        TWEAK_VM_COMMIT, 0, 0);
        if (m != (int64_t)start) return 0;
        tl_brk_current = start;
    }
    if (wanted >= start && wanted - start <= capacity)
        tl_brk_current = wanted;
    return tl_brk_current;
}

static uint32_t tl_unknown_syscalls;
static void trace_linux_unimplemented(uint64_t number) {
    /* Serial-only bring-up instrumentation, bounded to avoid log floods. */
    if (tl_unknown_syscalls++ >= 16u) return;
    char digits[24];
    size_t n = 0;
    do {
        digits[n++] = (char)('0' + (number % 10u));
        number /= 10u;
    } while (number && n < sizeof(digits));
    printn("TweakLinux: unimplemented Linux syscall ", 40);
    while (n) printn(&digits[--n], 1);
    printn("\n", 1);
}
/* TweakKernel redirects vector 6 to us with rdi=TweakExceptionRecord*.
 * EXC_RETURN restores the modified guest register state in the kernel. */
__attribute__((noreturn)) static void exc_handler(TweakExceptionRecord *r) {
    if (!r || r->size != sizeof(*r) || r->version != TWEAK_EXC_VERSION)
        fail("bad TweakKernel guest exception record");
    if (r->vector != 6) {
        trace_vm_hex("TweakLinux: fault vector ", r->vector);
        trace_vm_hex("TweakLinux: fault RIP ", r->rip);
        trace_vm_hex("TweakLinux: fault address ", r->fault_address);
        trace_vm_hex("TweakLinux: fault error code ", r->error_code);
        fail("unexpected guest exception");
    }
    int bytes = lookup_patch(r->rip);
    if (bytes < 0) fail("#UD not from a patched Linux syscall");
    uint64_t n = r->rax;
    int64_t result;
    switch (n) {
    case TL_LINUX_READ: result = tl_linux_read(r->rdi,r->rsi,r->rdx); break;
    case LINUX_WRITE: result = linux_write(r->rdi,r->rsi,r->rdx); break;
    case TL_LINUX_OPEN:
        result = tl_linux_openat(TL_AT_FDCWD,(const char *)(uintptr_t)r->rdi,r->rsi); break;
    case TL_LINUX_OPENAT:
        result = tl_linux_openat((int32_t)r->rdi,(const char *)(uintptr_t)r->rsi,r->rdx); break;
    case TL_LINUX_CLOSE: result = tl_linux_close(r->rdi); break;
    case TL_LINUX_LSEEK: result = tl_linux_lseek(r->rdi,(int64_t)r->rsi,r->rdx); break;
    case TL_LINUX_FSTAT: result = tl_linux_fstat(r->rdi,r->rsi); break;
    case TL_LINUX_MMAP:
        result = tl_linux_mmap(r->rdi,r->rsi,r->rdx,r->r10,r->r8,r->r9); break;
    case TL_LINUX_MPROTECT: result = tl_linux_mprotect(r->rdi,r->rsi,r->rdx); break;
    case TL_LINUX_MUNMAP: result = tl_linux_munmap(r->rdi,r->rsi); break;
    case LINUX_BRK: result = (int64_t)tl_linux_brk(r->rdi); break;
    case LINUX_ARCH_PRCTL: result = tl_linux_arch_prctl(r->rdi,r->rsi); break;
    case LINUX_GETUID:
    case LINUX_GETGID:
    case LINUX_GETEUID:
    case LINUX_GETEGID: result = 0; break; /* single-process compatibility identity */
    case LINUX_GETTID:
    case LINUX_SET_TID_ADDRESS:
    case LINUX_GETPID: result = (int64_t)guest_pid; break;
    case LINUX_EXIT:
    case LINUX_EXIT_GROUP: die((uint32_t)r->rdi);
    default:
        trace_linux_unimplemented(n);
        result = -38; /* Linux ENOSYS */
        break;
    }
    uint64_t resume = r->rip + (uint64_t)bytes;
    r->rip = resume;
    r->rcx = resume;      /* SYSCALL clobbers RCX with return RIP */
    r->r11 = r->rflags;   /* SYSCALL clobbers R11 with RFLAGS */
    r->rax = (uint64_t)result;
    if (tk3(TWEAK_SYS_EXC_RETURN,(uint64_t)r,TWEAK_EXC_CONTINUE,0)<0)
        fail("EXC_RETURN failed");
    fail("EXC_RETURN unexpectedly returned");
}
static uint32_t volume_from(const TweakStartup *st) {
    if (!st || !st->envp) return 0;
    const char *const *env = (const char *const *)(uintptr_t)st->envp;
    for (uint32_t i=0;i<st->envc && i<64;++i) {
        const char *s=env[i];
        const char *prefix="TWEAKOS_ROOT=";
        size_t j=0;
        while (prefix[j] && s[j] == prefix[j]) ++j;
        if (prefix[j]) continue;
        if (s[j]>='0' && s[j]<='9' && !s[j+1]) return (uint32_t)(s[j]-'0');
    }
    return 0;
}
/* M4a: two-stage loading of a main ET_EXEC and a position-independent
 * ET_DYN interpreter. Both are TRUSTED ELF guests inside this address space.
 * The runtime does not currently perform DT_NEEDED lookup or relocation.
 * PT_INTERP path is interpreted relative to the selected TweakFS volume. */
static void load_guest(const TweakStartup *startup, const char *name,
                       uint64_t *entry, int interpreter) {
    uint32_t vol = volume_from(startup);
    const char *path = name;
    if (path[0]>='0' && path[0]<='9' && path[1]==':') {
        vol = (uint32_t)(path[0]-'0');
        path+=2;
    }
    while (*path=='/' || *path=='\\') ++path;
    size_t plen = str_len(path);
    if (!plen || plen>=260) fail("invalid guest volume/path");
    int64_t fd = tk6(TWEAK_SYS_FS_OPEN,vol,(uint64_t)path,plen,0,0,0);
    if (fd<0) fail(interpreter ? "cannot open Linux interpreter" :
                               "cannot open guest file on TweakFS");
    TweakFileInfo info = {0};
    if (tk3(TWEAK_SYS_FILE_QUERY,(uint64_t)fd,(uint64_t)&info,0)<0 ||
        info.size<sizeof(struct elf_ehdr) || info.size>TL_FILE_MAX)
        fail("guest ELF size not supported");
    uint64_t off=0;
    while (off<info.size) {
        /* TweakKernel FILE_READ has a 1 MiB per-call limit. Read an
         * authentic Linux application in small, bounded chunks. */
        uint64_t count = info.size - off;
        if (count > 256u * 1024u) count = 256u * 1024u;
        int64_t n=tk6(TWEAK_SYS_FILE_READ,(uint64_t)fd,(uint64_t)(file_data+off),
                      count,off,0,0);
        if (n<=0) fail("guest ELF read failed");
        off+=(uint64_t)n;
    }
    (void)tk3(TWEAK_SYS_CLOSE,(uint64_t)fd,0,0);
    struct elf_ehdr eh;
    copy_bytes((uint8_t *)&eh,file_data,sizeof eh);
    if (eh.ident[0]!=127 || eh.ident[1]!='E' || eh.ident[2]!='L' || eh.ident[3]!='F' ||
        eh.ident[4]!=2 || eh.ident[5]!=1 ||
        eh.type != (interpreter ? TL_ET_DYN : TL_ET_EXEC) ||
        eh.machine!=TL_EM_X86_64 || eh.phentsize!=sizeof(struct elf_phdr) ||
        !eh.phnum || eh.phnum>TL_SEG_MAX ||
        eh.phoff>info.size || (uint64_t)eh.phnum*sizeof(struct elf_phdr)>info.size-eh.phoff)
        fail(interpreter ? "interpreter requires x86-64 ET_DYN" :
                           "main guest requires x86-64 ELF ET_EXEC");
    if (!interpreter) {
        linux_phnum = eh.phnum;
        linux_phent = eh.phentsize;
        for (uint32_t i=0;i<eh.phnum;++i)
            copy_bytes((uint8_t *)&main_phdrs[i],
                       file_data+eh.phoff+(uint64_t)i*sizeof(struct elf_phdr),
                       sizeof(struct elf_phdr));
        /* Copies are intentionally immutable while the interpreter loads. */
        linux_phdr = (uint64_t)(uintptr_t)main_phdrs;
        linux_entry = eh.entry;
    }
    const uint64_t base = interpreter ? TL_INTERP_BASE : 0;
    uint32_t loads=0;
    int entry_is_exec=0;
    for (uint32_t i=0;i<eh.phnum;++i) {
        struct elf_phdr ph;
        copy_bytes((uint8_t *)&ph,file_data+eh.phoff+(uint64_t)i*sizeof ph,sizeof ph);
        if (!interpreter && ph.type==TL_PT_PHDR)
            linux_phdr = base + ph.vaddr;
        /* Linux AT_PHDR must point at the program's mapped headers, when
         * present. glibc derives the ELF load bias from this address.
         * A detached copy is only a fallback for synthetic tiny ELFs whose
         * headers are not themselves covered by a PT_LOAD segment. */
        if (!interpreter && ph.type==TL_PT_LOAD &&
            ph.offset <= eh.phoff &&
            eh.phoff - ph.offset <= ph.filesz &&
            (uint64_t)eh.phnum * sizeof(struct elf_phdr) <=
                ph.filesz - (eh.phoff - ph.offset))
            linux_phdr = base + ph.vaddr + (eh.phoff - ph.offset);
        if (ph.type==TL_PT_INTERP) {
            if (interpreter || interp_path[0] || !ph.filesz ||
                ph.filesz>=sizeof(interp_path) ||
                ph.offset>info.size || ph.filesz>info.size-ph.offset ||
                file_data[ph.offset+ph.filesz-1]!=0)
                fail("bad or nested PT_INTERP");
            copy_bytes((uint8_t *)interp_path,file_data+ph.offset,(size_t)ph.filesz);
            if (!interp_path[0]) fail("empty PT_INTERP");
            continue;
        }
        if (ph.type!=TL_PT_LOAD) continue;
        if (!ph.memsz || ph.filesz>ph.memsz ||
            ph.offset>info.size || ph.filesz>info.size-ph.offset ||
            (ph.flags & (TL_PF_W|TL_PF_X)) == (TL_PF_W|TL_PF_X) ||
            ph.memsz>16ull*1024*1024 ||
            ph.vaddr>0x00007fffffff0000ull-base ||
            ph.memsz>0x00007fffffff0000ull-base-ph.vaddr)
            fail("unsupported or unsafe ELF load segment");
        uint64_t va=base+ph.vaddr;
        uint64_t lo=page_down(va),hi=page_up(va+ph.memsz);
        if (!lo || hi<lo) fail("bad guest load address");
        uint64_t vm_flags = TWEAK_VM_COMMIT;
#ifdef TWEAK_VM_GUEST_IMAGE
        /* Opt in only for legacy Linux ET_EXEC addresses inside the
         * native image-window hole; the kernel refuses mapped pages. */
        if (lo>=0x400000ull && hi<=0x7f0000ull)
            vm_flags |= TWEAK_VM_GUEST_IMAGE;
#endif
        int64_t mapped = tk6(TWEAK_SYS_VM_RESERVE,lo,hi-lo,
                             TWEAK_PROT_READ|TWEAK_PROT_WRITE,vm_flags,0,0);
        if (mapped<0 || (uint64_t)mapped!=lo) {
            trace_vm_hex("TweakLinux: ELF PT_LOAD start ",lo);
            trace_vm_hex("TweakLinux: ELF PT_LOAD length ",hi-lo);
            trace_vm_hex("TweakLinux: kernel VM result ",(uint64_t)mapped);
            fail("guest segment conflicts with native loader or kernel VM");
        }
        copy_bytes((uint8_t *)(uintptr_t)va,file_data+ph.offset,(size_t)ph.filesz);
        zero_bytes((uint8_t *)(uintptr_t)(va+ph.filesz),(size_t)(ph.memsz-ph.filesz));
        if (ph.flags & TL_PF_X) {
            patch_text((uint8_t *)(uintptr_t)va,va,ph.filesz);
            if (eh.entry>=ph.vaddr && eh.entry<ph.vaddr+ph.memsz) entry_is_exec=1;
        }
        uint64_t prot = (ph.flags & TL_PF_R ? TWEAK_PROT_READ : 0) |
                        (ph.flags & TL_PF_W ? TWEAK_PROT_WRITE : 0) |
                        (ph.flags & TL_PF_X ? TWEAK_PROT_EXEC : 0);
        if (tk3(TWEAK_SYS_VM_PROTECT,lo,hi-lo,prot)<0)
            fail("could not apply ELF segment permissions");
        ++loads;
    }
    if (!loads || !entry_is_exec) fail("ELF entry not executable");
    *entry=base+eh.entry;
}
static uint64_t guest_stack(const TweakStartup *startup, const char *path) {
    int64_t addr=tk6(TWEAK_SYS_VM_RESERVE,0,TL_STACK,
                     TWEAK_PROT_READ|TWEAK_PROT_WRITE,TWEAK_VM_COMMIT,0,0);
    if (addr<0) fail("cannot allocate guest stack");
    uint64_t *sp=(uint64_t *)(uintptr_t)(((uint64_t)addr+TL_STACK-8)&~15ull);
    /* Linux x86-64 initial stack: argc, argv, envp and auxv pairs.
     * The PHDR copy and argv string are stable runtime memory (NOT isolated).
     * AT_BASE gives the interpreter's ET_DYN load bias. */
    *--sp=0; *--sp=0;                     /* AT_NULL */
    *--sp=linux_entry; *--sp=TL_AUX_ENTRY;
    *--sp=linux_interp_base; *--sp=TL_AUX_BASE;
    *--sp=TL_PAGE; *--sp=TL_AUX_PAGESZ;
    *--sp=linux_phnum; *--sp=TL_AUX_PHNUM;
    *--sp=linux_phent; *--sp=TL_AUX_PHENT;
    *--sp=linux_phdr; *--sp=TL_AUX_PHDR;
    *--sp=0;                              /* envp[0] */
    *--sp=0;                              /* argv[argc] */
    /* Skip the native loader argv[0]; pass guest path and every real CLI
     * argument intact. BusyBox uses argv[1] as its applet selector. */
    const char *const *native_argv =
        (const char *const *)(uintptr_t)startup->argv;
    uint32_t argc = startup->argc - 1u;
    if (argc > 64) fail("too many Linux guest arguments");
    for (uint32_t i = argc; i != 0; --i)
        *--sp = (uint64_t)(uintptr_t)native_argv[i];
    *--sp=argc;
    (void)path;
    return (uint64_t)sp;
}
__attribute__((noreturn)) void _start(const TweakStartup *startup) {
    if (!startup || startup->version != TWEAK_STARTUP_VERSION ||
        startup->size < sizeof(*startup) || startup->argc < 2 || !startup->argv)
        fail("usage: run tlrun-tk.tk VOLUME:/PATH/TO/LINUX-STATIC.ELF");
    if (tk3(TWEAK_SYS_ABI,0,0,0)!=TWEAK_ABI_VERSION)
        fail("TweakKernel ABI mismatch");
    const char *const *argv=(const char *const *)(uintptr_t)startup->argv;
    guest_pid=startup->pid;
    tl_root_volume=volume_from(startup);
    tl_stdin_handle=(startup->nhandles>0) ? startup->handles[0] : 0;
    stdout_handle=(startup->nhandles>1) ? startup->handles[1] : 0;
    uint64_t entry=0;
    load_guest(startup,argv[1],&entry,0);
    if (interp_path[0]) {
        linux_interp_base=TL_INTERP_BASE;
        load_guest(startup,interp_path,&entry,1);
    }
    if (tk3(TWEAK_SYS_EXC_HANDLER,(uint64_t)exc_handler,0,0)<0)
        fail("cannot register TweakKernel #UD handler");
    println("TweakLinux native: entering Linux ELF on TweakKernel");
    tl_enter_guest(entry,guest_stack(startup,argv[1]));
}
