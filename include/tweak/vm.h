#pragma once

#include "tweak/kobject.h"
#include "tweak/pe.h"

/* Native virtual-memory regions (M4).
 *
 * Each process owns a bounded, base-sorted region table. A region is a
 * reservation of address space; committed pages are exactly the present
 * leaves inside a PRIVATE region. Reserving allocates nothing. Committing
 * allocates zero-filled frames (charged to the process). Decommitting frees
 * them but keeps the reservation. Releasing removes the reservation.
 *
 * FIXED regions cover the legacy image+stack window and the legacy MAP/ANON
 * window, which keep their M1-M3 semantics and are never VM_* targets.
 * VIEW regions map a Section; their frames belong to the section and are
 * never freed by address-space teardown.
 *
 * Concurrency: UP, non-preemptible. SMP needs a per-address-space lock held
 * across region-table and page-table mutation, plus TLB shootdown of every
 * CPU running the address space before frames are freed.
 */

#define VM_REGION_MAX 2048 /* 0.20.2: V8 reserves hundreds of small blocks (was 256) */
#define TWEAK_VM_MIN 0x0000000000010000ULL
#define TWEAK_VM_DEFAULT 0x0000000010000000ULL
#define TWEAK_VM_LIMIT 0x00007FFFFFFF0000ULL
#define TWEAK_VM_RESERVE_MAX (64ULL << 30)
#define TWEAK_VM_COMMIT_MAX (16ULL << 20)

#define SECTION_CAP 2048 /* Chromium shares memory between its processes in many sections (was 512) */
/* 64 MiB, as TweakWin allows: Chromium's discardable memory comes in 4 MiB chunks
 * plus a header page, which a 4 MiB limit refused (renderers then died). */
#define SECTION_MAX_BYTES (64ULL << 20)

/* VR_IMAGE (M7): a private, per-process copy of a PE image made by
 * IMAGE_MAP. Its frames belong to the process like VR_PRIVATE frames (freed
 * by teardown), VM_PROTECT works on it (so a loader can make the IAT
 * writable and back), and only IMAGE_UNMAP releases it. */
/* VR_DEVICE (M8): device memory (the framebuffer) mapped RW+NX. Its frames
 * are never the process's: teardown unmaps them without freeing, and no
 * VM_* call applies. */
enum { VR_FREE = 0, VR_FIXED = 1, VR_PRIVATE = 2, VR_VIEW = 3, VR_IMAGE = 4, VR_DEVICE = 5 };

typedef struct Section {
    KObject obj;
    u32 pages;
    u32 writable_views; /* views mapped with WRITE, across all processes */
    u32 exec_views;     /* views mapped with EXEC, across all processes */
    u8 image;           /* image section: W^X enforced per page, not per object */
    u8 pad[3];
    u64 *frames;
    /* Image sections only: per-page counts of writable and executable views
     * across all processes, so disjoint page ranges may be RW and RX at once
     * while no single page is ever both. NULL for ordinary sections. */
    u32 *wpage;
    u32 *xpage;
    /* M7: parsed headers of a PE image section (IMAGE_CREATE), else NULL.
     * The frames hold the image laid out at its preferred base, never
     * relocated and never mapped writable, so every IMAGE_MAP copies the
     * same pristine bytes. */
    PeImage *pe;
    /* Image sections read from a TweakFS file: which file, so a second
     * IMAGE_CREATE of it finds this one (section_find_image). ino 0: none. */
    u32 src_volume;
    u32 src_ino;
    u64 src_size;
} Section;

typedef struct {
    u64 base;
    u64 size;
    u32 kind;
    u32 prot; /* VIEW: mapping protection */
    Section *section;
    u64 offset;
} VmRegion;

typedef struct {
    u64 root;   /* page-table root of the owning address space */
    u32 *pages; /* the owning process's page charge (leaves + tables) */
    u32 count;
    u32 pad;
    VmRegion r[VM_REGION_MAX];
} VmSpace;

/* All return 0 (or a documented positive value) or -TWEAK_ERR_*. */
int vm_init(VmSpace *vm, u64 root, u32 *pages);
int vm_reserve(VmSpace *vm, u64 base, u64 size, u32 prot, u32 flags, u64 *out);
int vm_commit(VmSpace *vm, u64 addr, u64 size, u32 prot);
int vm_decommit(VmSpace *vm, u64 addr, u64 size);
int vm_release(VmSpace *vm, u64 base);
/* Returns the previous protection of the first page. */
int vm_protect(VmSpace *vm, u64 addr, u64 size, u32 prot, u32 *old);
int vm_query(VmSpace *vm, u64 addr, void *info48);
int vm_map_section(VmSpace *vm, Section *s, u64 base, u32 prot, u64 offset, u64 size, u64 *out);
int vm_unmap_section(VmSpace *vm, u64 base);
/* Unmaps every section view without freeing section frames and empties the
 * table. Private frames are left to arch_user_as_destroy. */
void vm_teardown(VmSpace *vm);
void vm_census(VmSpace *vm, u64 out[6]);

/* In vm_install_image's frames: a page of zeros, given memory at its first write. */
#define VM_FRAME_ZERO 1ULL

/* image != 0 creates an image section (per-page W^X; see above). */
Section *section_create(u64 size, int image, int *err);
/* M7: an image section sized for a PE (up to PE_IMAGE_MAX) that takes
 * ownership of pe (a kmalloc'd PeImage). Frames start zeroed. */
Section *section_create_pe(PeImage *pe, int *err);
/* M7: maps a PE image section. Mapped at its preferred base, the pages it
 * maps without WRITE are the section's own frames, shared by every process
 * that maps it (0.21: one copy of a 250 MB program, not one per process);
 * VM_PROTECT adding WRITE to such a page gives the process a private copy
 * first. Everything else is a private copy. base 0 means the preferred
 * base if that range is free, else any 64 KiB-aligned range (relocating). A
 * nonzero base must be 64 KiB aligned. Pages get their section protection. */
int vm_map_image(VmSpace *vm, Section *s, u64 base, u64 *out);
int vm_unmap_image(VmSpace *vm, u64 base);
/* A live image section made from the same file (volume, ino, size) whose
 * header page starts with hdr[0..hlen), with a reference taken, else 0. */
Section *section_find_image(u32 volume, u32 ino, u64 size, const u8 *hdr, u64 hlen);
/* M8 building blocks shared by PE images and native ELF executables.
 * vm_place_image chooses a 64 KiB-aligned base: base if nonzero, else pref
 * if free, else (when relocatable) the lowest free range. vm_install_image
 * maps frames[i] (0 = leave unmapped) with prot[i] as one VR_IMAGE region
 * and takes ownership of every frame, freeing them all on failure. */
typedef struct {
    u64 *frames;
    u64 pages;
} VmFrames;
int vm_place_image(VmSpace *vm, u64 pref, u64 size, int relocatable, u64 base, u64 *out);
int vm_install_image(VmSpace *vm, u64 at, u64 size, u64 *frames, const u32 *prot);
u8 *vm_frame_page(void *ctx, u64 index); /* PePageFn over a VmFrames */
int vm_map_device(VmSpace *vm, u64 phys, u64 size, u64 *out);
/* The same, uncached: device registers (0.18.0). */
int vm_map_mmio(VmSpace *vm, u64 phys, u64 size, u64 *out);
int vm_map_frames(VmSpace *vm, const u64 *base, const u64 *pages, u32 nchunks, u64 *out);
u32 section_live_count(void);
u64 section_live_pages(void);
