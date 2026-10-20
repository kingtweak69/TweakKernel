#pragma once

#include "tweak/types.h"

#define USER_ELF_SEGMENTS 8

typedef struct {
    u64 entry;
    u32 segments;
    u64 vaddr[USER_ELF_SEGMENTS];
    u64 memsz[USER_ELF_SEGMENTS];
    u64 filesz[USER_ELF_SEGMENTS];
    u64 offset[USER_ELF_SEGMENTS];
    u32 flags[USER_ELF_SEGMENTS];
    /* Initial stack in pages: PT_GNU_STACK's p_memsz rounded up to whole
     * pages, or TWEAK_USER_STACK_PAGES when the image does not say. */
    u32 stack_pages;
    const char *error;
} UserElf;

/* Validate a static ELF64 image for a user address space. Does not map it. */
int userelf_validate(const void *image, u64 size, UserElf *out);
