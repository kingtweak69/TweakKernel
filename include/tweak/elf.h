#pragma once

#include "tweak/bootinfo.h"

#define TWEAK_ELF_MAG0 0x7F
#define TWEAK_PT_LOAD 1u
#define TWEAK_PT_DYNAMIC 2u
#define TWEAK_PT_INTERP 3u
#define TWEAK_PT_GNU_STACK 0x6474E551u
#define TWEAK_PF_X 1u
#define TWEAK_PF_W 2u
#define TWEAK_PF_R 4u
#define TWEAK_EM_X86_64 62u
#define TWEAK_ET_EXEC 2u

typedef struct {
    u64 entry;
    u64 phys_lo;
    u64 phys_hi;
    u32 segment_count;
    LoadedSegment segments[TWEAK_MAX_SEGMENTS];
    const char *error;
} ElfLoaded;

int elf64_inspect(const void *image, u64 size, ElfLoaded *out);
typedef int (*ElfAllocFn)(u64 phys, u64 bytes, void *ctx);
int elf64_load(const void *image, u64 size, ElfAllocFn alloc_fixed, void *ctx, ElfLoaded *out);
