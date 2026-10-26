#pragma once
#include "m5lib.h"

/* M7 native ABI (syscalls 71-78) for the ring-3 acceptance workload. */

#define TWEAK_ERR_NOENT 9
#define TWEAK_ERR_NOTSUP 10
#define TWEAK_ERR_IO 11
#define TWEAK_FEATURE_STORAGE (1u << 20)
#define TWEAK_FEATURE_PE_IMAGE (1u << 21)
#define TWEAK_VM_TYPE_IMAGE 4u
#define TWEAK_IMAGE_DLL 1u
#define TWEAK_IMAGE_RELOCATABLE 2u
#define TWEAK_IMAGE_IMPORTS 4u
#define TWEAK_FATTR_DIRECTORY 0x10u

typedef struct {
    unsigned int size, version, fs_type, flags;
    unsigned long sectors, cluster_bytes;
    unsigned int device, partition;
    char label[24];
} TweakVolumeInfo;

typedef struct {
    unsigned int size, attr;
    unsigned long file_size;
    char name[256];
} TweakDirEntry;

typedef struct {
    unsigned int size, version;
    unsigned long image_base, image_size, stack_reserve, stack_commit;
    unsigned int entry_rva, flags;
    unsigned short subsystem, sections, characteristics, dll_characteristics;
    unsigned int reserved;
} TweakImageInfo;

long tweak_volume_info(unsigned long index, TweakVolumeInfo *out, unsigned long size);
long tweak_fs_open(unsigned long volume, const char *path, unsigned long len, unsigned long flags);
long tweak_fs_readdir(unsigned long volume, const char *path, unsigned long len, unsigned long index,
                      TweakDirEntry *out, unsigned long size);
long tweak_image_create(long file);
long tweak_image_query(long image, TweakImageInfo *out, unsigned long size);
long tweak_image_map(long image, unsigned long base, unsigned long flags);
long tweak_image_unmap(unsigned long base);
long tweak_process_create_image(long image, const char *name, unsigned long len, long loader, unsigned long flags);

#undef CHECK
#define CHECK(c) do { if (!(c)) m7_fail(__LINE__); } while (0)
static inline __attribute__((noreturn)) void m7_fail(int line) {
    say_num("m7: FAIL line ", line);
    for (;;) tweak_exit(line);
}

static inline int m7_streq(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}
static inline int m7_memeq(const void *a, const void *b, unsigned long n) {
    const unsigned char *x = a, *y = b;
    for (unsigned long i = 0; i < n; i++) if (x[i] != y[i]) return 0;
    return 1;
}
