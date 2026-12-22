#include "tweak/vm.h"
#include "tweak/arch.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/syscall.h"

#define PAGE TWEAK_PAGE_SIZE
#define RWX (TWEAK_PROT_READ | TWEAK_PROT_WRITE | TWEAK_PROT_EXEC)

static Section g_section[SECTION_CAP];
static int image_privatize(VmSpace *vm, const VmRegion *r, u64 addr, u64 size);
static u64 g_section_pages;

/* Protection to leaf permissions. 0 is committed-but-inaccessible. W+X never. */
static int prot_flags(u32 prot, u64 *flags) {
    if ((prot & ~RWX) || ((prot & TWEAK_PROT_WRITE) && (prot & TWEAK_PROT_EXEC))) {
        return -1;
    }
    if (prot == 0) {
        *flags = TWEAK_VMM_NX;
        return 0;
    }
    u64 f = TWEAK_VMM_USER;
    if (prot & TWEAK_PROT_WRITE) {
        f |= TWEAK_VMM_WRITE;
    }
    if ((prot & TWEAK_PROT_EXEC) == 0) {
        f |= TWEAK_VMM_NX;
    }
    *flags = f;
    return 0;
}

/* x86_64 cannot express write-only or execute-only: both imply READ. */
static u32 leaf_prot(u64 leaf) {
    if ((leaf & TWEAK_VMM_USER) == 0) {
        return TWEAK_PROT_NONE;
    }
    if (leaf & (TWEAK_VMM_WRITE | TWEAK_VMM_ZCOW)) {
        return TWEAK_PROT_READ | TWEAK_PROT_WRITE;
    }
    if ((leaf & TWEAK_VMM_NX) == 0) {
        return TWEAK_PROT_READ | TWEAK_PROT_EXEC;
    }
    return TWEAK_PROT_READ;
}

/* Page-aligned [addr, addr+size) inside [VM_MIN, VM_LIMIT). size is rounded up. */
static int range_ok(u64 addr, u64 *size, u64 max) {
    if ((addr & (PAGE - 1)) || *size == 0 || *size > max) {
        return -1;
    }
    u64 sz = (*size + PAGE - 1) & ~(PAGE - 1);
    if (addr < TWEAK_VM_MIN || addr >= TWEAK_VM_LIMIT || sz > TWEAK_VM_LIMIT - addr) {
        return -1;
    }
    *size = sz;
    return 0;
}

static int find(const VmSpace *vm, u64 addr) {
    for (u32 i = 0; i < vm->count; i++) {
        if (addr >= vm->r[i].base && addr - vm->r[i].base < vm->r[i].size) {
            return (int)i;
        }
    }
    return -1;
}

/* Region that entirely contains [addr, addr+size), or -1. */
static int containing(const VmSpace *vm, u64 addr, u64 size) {
    int i = find(vm, addr);
    if (i < 0) {
        return -1;
    }
    const VmRegion *r = &vm->r[i];
    return size <= r->size - (addr - r->base) ? i : -1;
}

static int overlaps(const VmSpace *vm, u64 base, u64 size) {
    for (u32 i = 0; i < vm->count; i++) {
        const VmRegion *r = &vm->r[i];
        if (base < r->base + r->size && r->base < base + size) {
            return 1;
        }
    }
    return 0;
}

static int insert(VmSpace *vm, const VmRegion *nr) {
    if (vm->count >= VM_REGION_MAX) {
        return -1;
    }
    u32 at = 0;
    while (at < vm->count && vm->r[at].base < nr->base) {
        at++;
    }
    for (u32 i = vm->count; i > at; i--) {
        vm->r[i] = vm->r[i - 1];
    }
    vm->r[at] = *nr;
    vm->count++;
    return (int)at;
}

static void remove_at(VmSpace *vm, int at) {
    for (u32 i = (u32)at; i + 1 < vm->count; i++) {
        vm->r[i] = vm->r[i + 1];
    }
    vm->count--;
    tweak_memset(&vm->r[vm->count], 0, sizeof(VmRegion));
}

/* Bottom-up first fit from the default base over the sorted table. */
static int first_fit(const VmSpace *vm, u64 size, u64 *out) {
    u64 pos = TWEAK_VM_DEFAULT;
    for (u32 i = 0; i < vm->count; i++) {
        const VmRegion *r = &vm->r[i];
        if (r->base + r->size <= pos) {
            continue;
        }
        if (r->base >= pos && r->base - pos >= size) {
            break;
        }
        pos = r->base + r->size;
    }
    if (pos >= TWEAK_VM_LIMIT || size > TWEAK_VM_LIMIT - pos) {
        return -1;
    }
    *out = pos;
    return 0;
}

static int place(const VmSpace *vm, u64 base, u64 size, u64 *out) {
    if (vm->count >= VM_REGION_MAX) {
        return -TWEAK_ERR_NOMEM;
    }
    if (base == 0) {
        return first_fit(vm, size, out) ? -TWEAK_ERR_NOMEM : 0;
    }
    if (overlaps(vm, base, size)) {
        return -TWEAK_ERR_STATE;
    }
    *out = base;
    return 0;
}

int vm_init(VmSpace *vm, u64 root, u32 *pages) {
    tweak_memset(vm, 0, sizeof(*vm));
    vm->root = root;
    vm->pages = pages;
    VmRegion image = {TWEAK_USER_IMAGE, TWEAK_USER_STACK_TOP - TWEAK_USER_IMAGE, VR_FIXED, 0, 0, 0};
    VmRegion legacy = {TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT - TWEAK_USER_MAP_BASE, VR_FIXED, 0, 0, 0};
    return insert(vm, &image) < 0 || insert(vm, &legacy) < 0 ? -1 : 0;
}

static void free_private_page(VmSpace *vm, u64 va) {
    u64 phys = 0;
    if (arch_user_unmap4k(vm->root, va, &phys) == 0 && phys) {
        pmm_free(phys);
        if (*vm->pages) {
            (*vm->pages)--;
        }
    }
}

/* Frees committed pages in a private range, skipping absent table ranges. */
static void decommit_range(VmSpace *vm, u64 addr, u64 size) {
    u64 end = addr + size;
    u64 va = addr;
    while (va < end) {
        u64 skip = PAGE;
        if (arch_user_probe(vm->root, va, 0, &skip) == 0) {
            free_private_page(vm, va);
            skip = PAGE;
        }
        if (skip == 0 || va + skip < va) {
            break;
        }
        va += skip;
    }
}

int vm_reserve(VmSpace *vm, u64 base, u64 size, u32 prot, u32 flags, u64 *out) {
    u64 pte;
    if ((flags & ~TWEAK_VM_COMMIT) || prot_flags(prot, &pte)) {
        return -TWEAK_ERR_INVAL;
    }
    if (base == 0) {
        if (size == 0 || size > TWEAK_VM_RESERVE_MAX) {
            return -TWEAK_ERR_INVAL;
        }
        size = (size + PAGE - 1) & ~(PAGE - 1);
    } else if (range_ok(base, &size, TWEAK_VM_RESERVE_MAX)) {
        return -TWEAK_ERR_INVAL;
    }
    if ((flags & TWEAK_VM_COMMIT) && size > TWEAK_VM_COMMIT_MAX) {
        return -TWEAK_ERR_INVAL;
    }
    u64 at = 0;
    int rc = place(vm, base, size, &at);
    if (rc) {
        return rc;
    }
    VmRegion nr = {at, size, VR_PRIVATE, prot, 0, 0};
    if (insert(vm, &nr) < 0) {
        return -TWEAK_ERR_NOMEM;
    }
    if (flags & TWEAK_VM_COMMIT) {
        rc = vm_commit(vm, at, size, prot);
        if (rc) {
            remove_at(vm, find(vm, at));
            return rc;
        }
    }
    *out = at;
    return 0;
}

int vm_commit(VmSpace *vm, u64 addr, u64 size, u32 prot) {
    u64 flags;
    if (prot_flags(prot, &flags) || range_ok(addr, &size, TWEAK_VM_COMMIT_MAX)) {
        return -TWEAK_ERR_INVAL;
    }
    int i = containing(vm, addr, size);
    if (i < 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (vm->r[i].kind != VR_PRIVATE) {
        return -TWEAK_ERR_INVAL;
    }
    /* The commit charge: frames for every page this call adds must exist
     * now, though each is taken only at its first write (as Windows refuses
     * a commit beyond what it can back). */
    u64 want = 0;
    for (u64 va = addr; va < addr + size; va += PAGE) {
        want += arch_user_probe(vm->root, va, 0, 0) != 0;
    }
    if (want > pmm_free_pages()) {
        return -TWEAK_ERR_NOMEM;
    }
    /* Remember which pages this call added so failure restores the old state. */
    u8 added[(TWEAK_VM_COMMIT_MAX / PAGE) / 8];
    tweak_memset(added, 0, sizeof(added));
    u64 n = size / PAGE;
    for (u64 k = 0; k < n; k++) {
        u64 va = addr + k * PAGE;
        if (arch_user_probe(vm->root, va, 0, 0) == 0) {
            continue; /* already committed: contents and protection are kept */
        }
        /* Demand zero, as on Windows: the shared zero page until the first
         * write gives the page its own frame (counted then). */
        arch_user_charge(vm->pages);
        int ok = arch_user_map_zero(vm->root, va, flags) == 0;
        arch_user_charge(0);
        if (!ok) {
            for (u64 j = 0; j < k; j++) {
                if (added[j / 8] & (1u << (j % 8))) {
                    free_private_page(vm, addr + j * PAGE);
                }
            }
            return -TWEAK_ERR_NOMEM;
        }
        added[k / 8] |= (u8)(1u << (k % 8));
    }
    return 0;
}

int vm_decommit(VmSpace *vm, u64 addr, u64 size) {
    if (range_ok(addr, &size, TWEAK_VM_RESERVE_MAX)) {
        return -TWEAK_ERR_INVAL;
    }
    int i = containing(vm, addr, size);
    if (i < 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (vm->r[i].kind != VR_PRIVATE) {
        return -TWEAK_ERR_INVAL;
    }
    decommit_range(vm, addr, size);
    return 0;
}

int vm_release(VmSpace *vm, u64 base) {
    int i = find(vm, base);
    if (i < 0 || vm->r[i].base != base) {
        return -TWEAK_ERR_FAULT;
    }
    if (vm->r[i].kind != VR_PRIVATE) {
        return -TWEAK_ERR_INVAL;
    }
    decommit_range(vm, vm->r[i].base, vm->r[i].size);
    remove_at(vm, i);
    return 0;
}

int vm_protect(VmSpace *vm, u64 addr, u64 size, u32 prot, u32 *old) {
    u64 flags;
    if (prot_flags(prot, &flags) || range_ok(addr, &size, TWEAK_VM_RESERVE_MAX)) {
        return -TWEAK_ERR_INVAL;
    }
    int i = containing(vm, addr, size);
    if (i < 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (vm->r[i].kind != VR_PRIVATE && vm->r[i].kind != VR_IMAGE) {
        return -TWEAK_ERR_INVAL;
    }
    /* Validate every page before changing any: protection is all-or-nothing. */
    u64 first = 0;
    for (u64 va = addr; va < addr + size; va += PAGE) {
        u64 leaf = 0;
        if (arch_user_probe(vm->root, va, &leaf, 0) != 0) {
            return -TWEAK_ERR_FAULT;
        }
        if (va == addr) {
            first = leaf;
        }
    }
    if (vm->r[i].kind == VR_IMAGE && vm->r[i].section && (prot & TWEAK_PROT_WRITE)) {
        int rc = image_privatize(vm, &vm->r[i], addr, size);
        if (rc) {
            return rc;
        }
    }
    for (u64 va = addr; va < addr + size; va += PAGE) {
        if (arch_user_leaf_set(vm->root, va, flags) != 0) {
            panic("validated protection change failed");
        }
    }
    if (old) {
        *old = leaf_prot(first);
    }
    return 0;
}

int vm_query(VmSpace *vm, u64 addr, void *info48) {
    TweakVmInfo *info = info48;
    if (addr >= TWEAK_USER_LIMIT) {
        return -TWEAK_ERR_INVAL;
    }
    tweak_memset(info, 0, sizeof(*info));
    u64 page = addr & ~(PAGE - 1);
    int i = find(vm, page);
    info->base = page;
    if (i < 0) {
        u64 lo = 0;
        u64 hi = TWEAK_USER_LIMIT;
        for (u32 k = 0; k < vm->count; k++) {
            const VmRegion *r = &vm->r[k];
            if (r->base + r->size <= page && r->base + r->size > lo) {
                lo = r->base + r->size;
            }
            if (r->base > page && r->base < hi) {
                hi = r->base;
            }
        }
        info->size = hi - page;
        info->region_base = lo;
        info->region_size = hi - lo;
        info->state = TWEAK_VM_STATE_FREE;
        info->type = TWEAK_VM_TYPE_NONE;
        return 0;
    }
    const VmRegion *r = &vm->r[i];
    info->region_base = r->base;
    info->region_size = r->size;
    info->type = r->kind == VR_FIXED   ? TWEAK_VM_TYPE_FIXED
                 : r->kind == VR_VIEW  ? TWEAK_VM_TYPE_SECTION
                 : r->kind == VR_IMAGE ? TWEAK_VM_TYPE_IMAGE
                 : r->kind == VR_DEVICE ? TWEAK_VM_TYPE_DEVICE
                                       : TWEAK_VM_TYPE_PRIVATE;
    u64 leaf = 0;
    int present = arch_user_probe(vm->root, page, &leaf, 0) == 0;
    info->state = present ? TWEAK_VM_STATE_COMMITTED : TWEAK_VM_STATE_RESERVED;
    info->prot = present ? leaf_prot(leaf) : 0;
    u64 end = r->base + r->size;
    u64 va = page;
    while (va < end) {
        u64 l = 0;
        u64 skip = PAGE;
        int p = arch_user_probe(vm->root, va, &l, &skip) == 0;
        if (p != present || (p && leaf_prot(l) != info->prot)) {
            break;
        }
        if (p || skip == 0) {
            skip = PAGE;
        }
        va = skip > end - va ? end : va + skip;
    }
    info->size = va - page;
    return 0;
}

static void section_destroy(KObject *o) {
    Section *s = (Section *)o;
    if (o->wait_head || s->writable_views || s->exec_views) {
        panic("section destroyed while mapped");
    }
    namespace_forget(o);
    for (u32 i = 0; i < s->pages; i++) {
        pmm_free(s->frames[i]);
    }
    g_section_pages -= s->pages;
    kfree(s->frames);
    if (s->wpage) {
        kfree(s->wpage);
    }
    if (s->xpage) {
        kfree(s->xpage);
    }
    if (s->pe) {
        kfree(s->pe);
    }
    tweak_memset(s, 0, sizeof(*s));
}

static const KObjectOps g_section_ops = {section_destroy, 0, 0};

static Section *section_alloc(u64 size, int image, u64 max, int *err) {
    if (size == 0 || size > max) {
        *err = -TWEAK_ERR_INVAL;
        return 0;
    }
    u32 pages = (u32)((size + PAGE - 1) / PAGE);
    Section *s = 0;
    for (int i = 0; i < SECTION_CAP && !s; i++) {
        if (g_section[i].obj.refs == 0) {
            s = &g_section[i];
        }
    }
    *err = -TWEAK_ERR_NOMEM;
    if (!s) {
        return 0;
    }
    u64 *frames = kmalloc((u64)pages * sizeof(u64));
    u32 *wpage = image ? kmalloc((u64)pages * sizeof(u32)) : 0;
    u32 *xpage = image ? kmalloc((u64)pages * sizeof(u32)) : 0;
    if (!frames || (image && (!wpage || !xpage))) {
        kfree(frames);
        kfree(wpage);
        kfree(xpage);
        return 0;
    }
    for (u32 i = 0; i < pages; i++) {
        frames[i] = pmm_alloc_any();
        if (!frames[i]) {
            for (u32 j = 0; j < i; j++) {
                pmm_free(frames[j]);
            }
            kfree(frames);
            kfree(wpage);
            kfree(xpage);
            return 0;
        }
        tweak_memset(arch_page_pointer(frames[i], 1), 0, PAGE);
    }
    tweak_memset(s, 0, sizeof(*s));
    if (image) {
        tweak_memset(wpage, 0, (u64)pages * sizeof(u32));
        tweak_memset(xpage, 0, (u64)pages * sizeof(u32));
    }
    kobj_init(&s->obj, KOBJ_SECTION, &g_section_ops, KOBJ_REF_MAX);
    s->pages = pages;
    s->frames = frames;
    s->image = (u8)(image != 0);
    s->wpage = wpage;
    s->xpage = xpage;
    g_section_pages += pages;
    *err = 0;
    return s;
}

Section *section_create(u64 size, int image, int *err) {
    return section_alloc(size, image, SECTION_MAX_BYTES, err);
}

Section *section_find_image(u32 volume, u32 ino, u64 size, const u8 *hdr, u64 hlen) {
    if (ino == 0) {
        return 0;
    }
    if (hlen > PAGE) {
        hlen = PAGE;
    }
    for (int i = 0; i < SECTION_CAP; i++) {
        Section *s = &g_section[i];
        if (s->obj.refs == 0 || !s->pe || s->src_ino != ino || s->src_volume != volume || s->src_size != size ||
            s->pages == 0 || tweak_memcmp(arch_page_pointer(s->frames[0], 1), hdr, hlen) != 0) {
            continue;
        }
        return kobj_ref(&s->obj) ? 0 : s;
    }
    return 0;
}

Section *section_create_pe(PeImage *pe, int *err) {
    Section *s = section_alloc(pe->size_of_image, 1, PE_IMAGE_MAX, err);
    if (s) {
        s->pe = pe;
    }
    return s;
}

/* ------------------------------------------------------------ PE images */

#define IMAGE_ALIGN 0x10000ULL /* Windows allocation granularity */

/* Lowest free 64 KiB-aligned range at or above the default base. */
static void unmap_view(VmSpace *vm, u64 base, u32 pages);

static int image_fit(const VmSpace *vm, u64 size, u64 *out) {
    u64 pos = TWEAK_VM_DEFAULT;
    for (u32 i = 0; i <= vm->count; i++) {
        pos = (pos + IMAGE_ALIGN - 1) & ~(IMAGE_ALIGN - 1);
        if (pos >= TWEAK_VM_LIMIT || size > TWEAK_VM_LIMIT - pos) {
            return -1;
        }
        if (!overlaps(vm, pos, size)) {
            *out = pos;
            return 0;
        }
        /* Skip past the lowest region that overlaps [pos, pos+size). */
        u64 next = ~0ULL;
        for (u32 k = 0; k < vm->count; k++) {
            const VmRegion *r = &vm->r[k];
            if (pos < r->base + r->size && r->base < pos + size && r->base + r->size < next) {
                next = r->base + r->size;
            }
        }
        pos = next;
    }
    return -1;
}

int vm_place_image(VmSpace *vm, u64 pref, u64 size, int relocatable, u64 base, u64 *out) {
    if (vm->count >= VM_REGION_MAX) {
        return -TWEAK_ERR_NOMEM;
    }
    u64 sz = size;
    if (base) {
        if ((base & (IMAGE_ALIGN - 1)) || range_ok(base, &sz, PE_IMAGE_MAX)) {
            return -TWEAK_ERR_INVAL;
        }
        if (base != pref && !relocatable) {
            return -TWEAK_ERR_STATE;
        }
        if (overlaps(vm, base, size)) {
            return -TWEAK_ERR_STATE;
        }
        *out = base;
        return 0;
    }
    if (pref && range_ok(pref, &sz, PE_IMAGE_MAX) == 0 && !overlaps(vm, pref, size)) {
        *out = pref;
        return 0;
    }
    if (!relocatable) {
        return -TWEAK_ERR_STATE; /* fixed-base image and its range is taken */
    }
    return image_fit(vm, size, out) ? -TWEAK_ERR_NOMEM : 0;
}

int vm_install_image(VmSpace *vm, u64 at, u64 size, u64 *frames, const u32 *prot) {
    u64 n = size / PAGE;
    u64 mapped = 0;
    int rc = 0;
    for (u64 i = 0; i < n; i++, mapped = i) {
        if (!frames[i]) {
            continue;
        }
        u64 flags = 0;
        if (prot_flags(prot[i], &flags)) {
            rc = -TWEAK_ERR_INVAL;
            break;
        }
        arch_user_charge(vm->pages);
        const int zero = frames[i] == VM_FRAME_ZERO;
        int bad = zero ? arch_user_map_zero(vm->root, at + i * PAGE, flags)
                       : arch_user_map4k(vm->root, at + i * PAGE, frames[i], flags);
        arch_user_charge(0);
        if (bad) {
            rc = -TWEAK_ERR_NOMEM;
            break;
        }
        if (!zero) {
            (*vm->pages)++; /* a zero page is counted at its first write */
        }
        frames[i] = 0; /* owned by the address space now */
    }
    VmRegion nr = {at, size, VR_IMAGE, 0, 0, 0};
    if (rc == 0 && insert(vm, &nr) < 0) {
        rc = -TWEAK_ERR_NOMEM;
        mapped = n;
    }
    if (rc) {
        /* Unmap what was mapped (frees those frames), then free the rest. */
        decommit_range(vm, at, mapped * PAGE);
        for (u64 i = 0; i < n; i++) {
            if (frames[i]) {
                if (frames[i] != VM_FRAME_ZERO) {
                    pmm_free(frames[i]);
                }
                frames[i] = 0;
            }
        }
    }
    return rc;
}

u8 *vm_frame_page(void *ctx, u64 index) {
    VmFrames *f = ctx;
    return index < f->pages && f->frames[index] ? arch_page_pointer(f->frames[index], 1) : 0;
}

/* 0.21 shared image pages: the frame behind va, 0 if none. */
static u64 frame_at(VmSpace *vm, u64 va) {
    u64 leaf = 0;
    if (arch_user_probe(vm->root, va, &leaf, 0) != 0) {
        return 0;
    }
    return leaf & 0x000FFFFFFFFFF000ULL;
}

/* Unmaps an image region's pages: its own frames are freed, the section's
 * shared frames stay with the section. Drops the region's section reference. */
static void image_release(VmSpace *vm, VmRegion *r) {
    Section *s = r->section;
    u64 n = r->size / PAGE;
    for (u64 i = 0; i < n; i++) {
        u64 va = r->base + i * PAGE;
        u64 phys = 0;
        if (arch_user_probe(vm->root, va, 0, 0) != 0 || arch_user_unmap4k(vm->root, va, &phys) != 0 || !phys) {
            continue;
        }
        if (i < s->pages && phys == s->frames[i]) {
            continue;
        }
        pmm_free(phys);
        if (*vm->pages) {
            (*vm->pages)--;
        }
    }
    r->section = 0;
    kobj_unref(&s->obj);
}

/* Before a page of a shared image becomes writable: this process's own copy. */
static int image_privatize(VmSpace *vm, const VmRegion *r, u64 addr, u64 size) {
    const Section *s = r->section;
    for (u64 va = addr; va < addr + size; va += PAGE) {
        u64 i = (va - r->base) / PAGE;
        u64 phys = frame_at(vm, va);
        if (!phys || i >= s->pages || phys != s->frames[i]) {
            continue;
        }
        u64 leaf = 0;
        arch_user_probe(vm->root, va, &leaf, 0);
        u64 copy = pmm_alloc_any();
        if (!copy) {
            return -TWEAK_ERR_NOMEM;
        }
        tweak_memcpy(arch_page_pointer(copy, 1), arch_page_pointer(phys, 1), PAGE);
        arch_user_unmap4k(vm->root, va, 0);
        arch_user_charge(vm->pages);
        int bad = arch_user_map4k(vm->root, va, copy, leaf & (TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX));
        arch_user_charge(0);
        if (bad) {
            /* the table page is there (the shared frame was mapped): cannot fail */
            panic("image page copy failed to map");
        }
        (*vm->pages)++;
    }
    return 0;
}

int vm_map_image(VmSpace *vm, Section *s, u64 base, u64 *out) {
    if (!s || !s->pe) {
        return -TWEAK_ERR_INVAL;
    }
    const PeImage *pe = s->pe;
    u64 size = pe->size_of_image;
    u64 at = 0;
    int rc = vm_place_image(vm, pe->image_base, size, pe_relocatable(pe), base, &at);
    if (rc) {
        return rc;
    }
    u64 n = size / PAGE;
    VmFrames fs = {kmalloc(n * sizeof(u64)), n};
    u32 *prot = kmalloc(n * sizeof(u32));
    if (!fs.frames || !prot) {
        kfree(fs.frames);
        kfree(prot);
        return -TWEAK_ERR_NOMEM;
    }
    tweak_memset(fs.frames, 0, n * sizeof(u64));
    /* At the preferred base nothing is relocated: pages without WRITE are
     * the section's frames themselves (mapped below, after the private ones). */
    const int share = at == pe->image_base;
    u64 shared = 0;
    for (u64 i = 0; i < n && rc == 0; i++) {
        prot[i] = pe_page_prot(pe, i);
        if (prot[i] == 0) {
            continue; /* gap between sections: left unmapped */
        }
        if (share && !(prot[i] & TWEAK_PROT_WRITE)) {
            shared++;
            continue;
        }
        fs.frames[i] = pmm_alloc_any();
        if (!fs.frames[i]) {
            rc = -TWEAK_ERR_NOMEM;
        } else {
            tweak_memcpy(arch_page_pointer(fs.frames[i], 1), arch_page_pointer(s->frames[i], 1), PAGE);
        }
    }
    if (rc == 0 && pe_relocate(pe, at, vm_frame_page, &fs) != PE_OK) {
        rc = -TWEAK_ERR_INVAL; /* malformed relocations: refuse, never half-relocate */
    }
    if (rc == 0) {
        rc = vm_install_image(vm, at, size, fs.frames, prot);
    }
    if (rc == 0 && shared) {
        int ri = find(vm, at);
        if (ri < 0 || kobj_ref(&s->obj)) {
            rc = -TWEAK_ERR_NOMEM;
            if (ri >= 0) {
                decommit_range(vm, at, size);
                remove_at(vm, ri);
            }
        } else {
            vm->r[ri].section = s;
            for (u64 i = 0; i < n && rc == 0; i++) {
                u64 flags = 0;
                if (prot[i] == 0 || (prot[i] & TWEAK_PROT_WRITE) || prot_flags(prot[i], &flags)) {
                    continue;
                }
                arch_user_charge(vm->pages);
                if (arch_user_map4k(vm->root, at + i * PAGE, s->frames[i], flags)) {
                    rc = -TWEAK_ERR_NOMEM;
                }
                arch_user_charge(0);
            }
            if (rc) {
                image_release(vm, &vm->r[ri]);
                remove_at(vm, ri);
            }
        }
    }
    for (u64 i = 0; i < n; i++) {
        if (fs.frames[i]) {
            pmm_free(fs.frames[i]);
        }
    }
    kfree(fs.frames);
    kfree(prot);
    if (rc) {
        return rc;
    }
    *out = at;
    return 0;
}

static int map_device(VmSpace *vm, u64 phys, u64 size, u64 *out, int uncached) {
    size = (size + PAGE - 1) & ~(PAGE - 1);
    if (size == 0 || (phys & (PAGE - 1))) {
        return -TWEAK_ERR_INVAL;
    }
    if (vm->count >= VM_REGION_MAX) {
        return -TWEAK_ERR_NOMEM;
    }
    u64 at = 0;
    if (image_fit(vm, size, &at)) {
        return -TWEAK_ERR_NOMEM;
    }
    u64 n = size / PAGE;
    for (u64 i = 0; i < n; i++) {
        arch_user_charge(vm->pages);
        const u64 fl = TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX;
        int bad = uncached ? arch_user_map_mmio4k(vm->root, at + i * PAGE, phys + i * PAGE, fl)
                           : arch_user_map_device4k(vm->root, at + i * PAGE, phys + i * PAGE, fl);
        arch_user_charge(0);
        if (bad) {
            unmap_view(vm, at, (u32)i);
            return -TWEAK_ERR_NOMEM;
        }
    }
    VmRegion nr = {at, size, VR_DEVICE, TWEAK_PROT_READ | TWEAK_PROT_WRITE, 0, 0};
    if (insert(vm, &nr) < 0) {
        unmap_view(vm, at, (u32)n);
        return -TWEAK_ERR_NOMEM;
    }
    *out = at;
    return 0;
}

/* RAM frames in chunks, mapped back to back as one device region (0.18.1,
 * DMA memory): read-write, no-execute, cached. The frames are not the VM's
 * (pcidev frees them). */
int vm_map_frames(VmSpace *vm, const u64 *base, const u64 *pages, u32 nchunks, u64 *out) {
    u64 total = 0;
    for (u32 c = 0; c < nchunks; c++) {
        total += pages[c];
    }
    if (total == 0) {
        return -TWEAK_ERR_INVAL;
    }
    if (vm->count >= VM_REGION_MAX) {
        return -TWEAK_ERR_NOMEM;
    }
    u64 at = 0;
    if (image_fit(vm, total * PAGE, &at)) {
        return -TWEAK_ERR_NOMEM;
    }
    u64 done = 0;
    for (u32 c = 0; c < nchunks; c++) {
        for (u64 k = 0; k < pages[c]; k++, done++) {
            arch_user_charge(vm->pages);
            int bad = arch_user_map_device4k(vm->root, at + done * PAGE, base[c] + k * PAGE,
                                             TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX);
            arch_user_charge(0);
            if (bad) {
                unmap_view(vm, at, (u32)done);
                return -TWEAK_ERR_NOMEM;
            }
        }
    }
    VmRegion nr = {at, total * PAGE, VR_DEVICE, TWEAK_PROT_READ | TWEAK_PROT_WRITE, 0, 0};
    if (insert(vm, &nr) < 0) {
        unmap_view(vm, at, (u32)total);
        return -TWEAK_ERR_NOMEM;
    }
    *out = at;
    return 0;
}

int vm_map_device(VmSpace *vm, u64 phys, u64 size, u64 *out) {
    return map_device(vm, phys, size, out, 0);
}

int vm_map_mmio(VmSpace *vm, u64 phys, u64 size, u64 *out) {
    return map_device(vm, phys, size, out, 1);
}

int vm_unmap_image(VmSpace *vm, u64 base) {
    int i = find(vm, base);
    if (i < 0 || vm->r[i].base != base) {
        return -TWEAK_ERR_FAULT;
    }
    if (vm->r[i].kind != VR_IMAGE) {
        return -TWEAK_ERR_INVAL;
    }
    if (vm->r[i].section) {
        image_release(vm, &vm->r[i]);
    } else {
        decommit_range(vm, vm->r[i].base, vm->r[i].size);
    }
    remove_at(vm, i);
    return 0;
}

static void unmap_view(VmSpace *vm, u64 base, u32 pages) {
    for (u32 i = 0; i < pages; i++) {
        arch_user_unmap4k(vm->root, base + (u64)i * PAGE, 0);
    }
}

int vm_map_section(VmSpace *vm, Section *s, u64 base, u32 prot, u64 offset, u64 size, u64 *out) {
    u64 flags;
    if (!s || prot == 0 || prot_flags(prot, &flags) || (offset & (PAGE - 1))) {
        return -TWEAK_ERR_INVAL;
    }
    u64 bytes = (u64)s->pages * PAGE;
    if (offset >= bytes) {
        return -TWEAK_ERR_INVAL;
    }
    if (size == 0) {
        size = bytes - offset;
    }
    size = (size + PAGE - 1) & ~(PAGE - 1);
    if (size == 0 || size > bytes - offset) {
        return -TWEAK_ERR_INVAL;
    }
    if (base && range_ok(base, &size, SECTION_MAX_BYTES)) {
        return -TWEAK_ERR_INVAL;
    }
    u32 n = (u32)(size / PAGE);
    u32 first = (u32)(offset / PAGE);
    if (s->image) {
        /* Per-page W^X: a page may be writable in one view and executable in
         * another only if never both. Disjoint ranges (an image's RW data and
         * RX text) coexist. */
        for (u32 i = 0; i < n; i++) {
            if (((prot & TWEAK_PROT_WRITE) && s->xpage[first + i]) ||
                ((prot & TWEAK_PROT_EXEC) && s->wpage[first + i])) {
                return -TWEAK_ERR_STATE;
            }
        }
    } else {
        /* Object-level W^X: no frame is ever writable through one view while
         * executable through another, in any process. */
        if (((prot & TWEAK_PROT_WRITE) && s->exec_views) || ((prot & TWEAK_PROT_EXEC) && s->writable_views)) {
            return -TWEAK_ERR_STATE;
        }
    }
    u64 at = 0;
    int rc;
    if (base == 0) {
        /* As on Windows, a view the system places starts on a 64 KiB
         * (allocation granularity) boundary: Chromium rounds a view's
         * address down to it when unmapping. */
        rc = vm->count >= VM_REGION_MAX || image_fit(vm, size, &at) ? -TWEAK_ERR_NOMEM : 0;
    } else {
        rc = place(vm, base, size, &at);
    }
    if (rc) {
        return rc;
    }
    if (kobj_ref(&s->obj)) {
        return -TWEAK_ERR_NOMEM;
    }
    for (u32 i = 0; i < n; i++) {
        arch_user_charge(vm->pages);
        int bad = arch_user_map4k(vm->root, at + (u64)i * PAGE, s->frames[first + i], flags);
        arch_user_charge(0);
        if (bad) {
            unmap_view(vm, at, i);
            kobj_unref(&s->obj);
            return -TWEAK_ERR_NOMEM;
        }
    }
    VmRegion nr = {at, size, VR_VIEW, prot, s, offset};
    if (insert(vm, &nr) < 0) {
        unmap_view(vm, at, n);
        kobj_unref(&s->obj);
        return -TWEAK_ERR_NOMEM;
    }
    s->writable_views += (prot & TWEAK_PROT_WRITE) != 0;
    s->exec_views += (prot & TWEAK_PROT_EXEC) != 0;
    if (s->image) {
        for (u32 i = 0; i < n; i++) {
            s->wpage[first + i] += (prot & TWEAK_PROT_WRITE) != 0;
            s->xpage[first + i] += (prot & TWEAK_PROT_EXEC) != 0;
        }
    }
    *out = at;
    return 0;
}

static void drop_view(VmSpace *vm, int i) {
    VmRegion r = vm->r[i];
    Section *s = r.section;
    unmap_view(vm, r.base, (u32)(r.size / PAGE));
    remove_at(vm, i);
    s->writable_views -= (r.prot & TWEAK_PROT_WRITE) != 0;
    s->exec_views -= (r.prot & TWEAK_PROT_EXEC) != 0;
    if (s->image) {
        u32 n = (u32)(r.size / PAGE);
        u32 first = (u32)(r.offset / PAGE);
        for (u32 k = 0; k < n; k++) {
            s->wpage[first + k] -= (r.prot & TWEAK_PROT_WRITE) != 0;
            s->xpage[first + k] -= (r.prot & TWEAK_PROT_EXEC) != 0;
        }
    }
    kobj_unref(&s->obj);
}

int vm_unmap_section(VmSpace *vm, u64 base) {
    int i = find(vm, base);
    if (i < 0 || vm->r[i].base != base) {
        return -TWEAK_ERR_FAULT;
    }
    if (vm->r[i].kind != VR_VIEW) {
        return -TWEAK_ERR_INVAL;
    }
    drop_view(vm, i);
    return 0;
}

/* Frames this address space owns, by region kind (0.21.1 diagnostics):
 * out[kind] for VR_FIXED..VR_DEVICE. Shared zero and shared image frames
 * are not the process's and are not counted. */
/* The busiest 16 MiB ranges of the last census (address >> 24, pages). */
u64 g_census_top[8][2];

static void census_note(u64 bucket, u64 *cur_bucket, u64 *cur_pages) {
    if (bucket == *cur_bucket) {
        (*cur_pages)++;
        return;
    }
    if (*cur_pages) {
        int min = 0;
        for (int k = 1; k < 8; k++) {
            if (g_census_top[k][1] < g_census_top[min][1]) {
                min = k;
            }
        }
        if (*cur_pages > g_census_top[min][1]) {
            g_census_top[min][0] = *cur_bucket;
            g_census_top[min][1] = *cur_pages;
        }
    }
    *cur_bucket = bucket;
    *cur_pages = 1;
}

void vm_census(VmSpace *vm, u64 out[6]) {
    for (int k = 0; k < 6; k++) {
        out[k] = 0;
    }
    tweak_memset(g_census_top, 0, sizeof(g_census_top));
    u64 cur_bucket = ~0ULL, cur_pages = 0;
    u64 zero = arch_zero_frame();
    for (u32 i = 0; i < vm->count; i++) {
        const VmRegion *r = &vm->r[i];
        if (r->kind >= 6 || r->kind == VR_VIEW || r->kind == VR_DEVICE) {
            continue;
        }
        u64 va = r->base, end = r->base + r->size;
        while (va < end) {
            u64 leaf = 0, skip = PAGE;
            if (arch_user_probe(vm->root, va, &leaf, &skip) == 0) {
                u64 phys = leaf & 0x000FFFFFFFFFF000ULL;
                int shared = phys == zero ||
                             (r->kind == VR_IMAGE && r->section && (va - r->base) / PAGE < r->section->pages &&
                              r->section->frames[(va - r->base) / PAGE] == phys);
                if (!shared) {
                    out[r->kind]++;
                    census_note(va >> 24, &cur_bucket, &cur_pages);
                }
                skip = PAGE;
            } else if (skip == 0) {
                skip = PAGE;
            }
            va = skip > end - va ? end : va + skip;
        }
    }
    census_note(~1ULL, &cur_bucket, &cur_pages);
}

void vm_teardown(VmSpace *vm) {
    for (int i = (int)vm->count - 1; i >= 0; i--) {
        if (vm->r[i].kind == VR_VIEW) {
            drop_view(vm, i);
        } else if (vm->r[i].kind == VR_IMAGE && vm->r[i].section) {
            image_release(vm, &vm->r[i]); /* shared frames are the section's */
        } else if (vm->r[i].kind == VR_DEVICE) {
            unmap_view(vm, vm->r[i].base, (u32)(vm->r[i].size / PAGE)); /* device frames are not ours */
        }
    }
    vm->count = 0;
}

u32 section_live_count(void) {
    u32 n = 0;
    for (int i = 0; i < SECTION_CAP; i++) {
        n += g_section[i].obj.refs != 0;
    }
    return n;
}

u64 section_live_pages(void) {
    return g_section_pages;
}
