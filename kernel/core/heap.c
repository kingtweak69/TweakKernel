#include "tweak/heap.h"
#include "tweak/panic.h"
#include "tweak/string.h"

typedef struct Block {
    u64 size;
    struct Block *next;
    struct Block *prev;
    u64 free;
} Block;

static u8 *g_arena;
static u64 g_committed;
static u64 g_capacity;
static HeapGrowFn g_grow;
static Block *g_free;
static int g_ready;

static u64 align16(u64 v) {
    return (v + 15ULL) & ~15ULL;
}

static void unlink_block(Block *b) {
    if (b->prev) {
        b->prev->next = b->next;
    } else {
        g_free = b->next;
    }
    if (b->next) {
        b->next->prev = b->prev;
    }
    b->next = 0;
    b->prev = 0;
}

static void insert_free(Block *b) {
    b->free = 1;
    Block *prev = 0;
    Block *cur = g_free;
    while (cur && cur < b) {
        prev = cur;
        cur = cur->next;
    }
    b->prev = prev;
    b->next = cur;
    if (prev) {
        prev->next = b;
    } else {
        g_free = b;
    }
    if (cur) {
        cur->prev = b;
    }
    if (b->next && (u8 *)b + b->size == (u8 *)b->next) {
        Block *n = b->next;
        b->size += n->size;
        unlink_block(n);
    }
    if (b->prev && (u8 *)b->prev + b->prev->size == (u8 *)b) {
        Block *p = b->prev;
        p->size += b->size;
        unlink_block(b);
    }
}

void heap_init(void *base, u64 initial, u64 capacity, HeapGrowFn grow) {
    g_arena = base;
    g_committed = initial;
    g_capacity = capacity;
    g_grow = grow;
    g_free = 0;
    g_ready = 1;
    if (initial < sizeof(Block) + 16) {
        return;
    }
    Block *b = base;
    b->size = initial;
    b->next = 0;
    b->prev = 0;
    b->free = 1;
    g_free = b;
}

static int grow_to(u64 need_total) {
    u64 want = align16(need_total);
    want = (want + 4095ULL) & ~4095ULL;
    if (want < need_total) {
        return -1;
    }
    if (want <= g_committed) {
        return 0;
    }
    if (want > g_capacity || g_grow == 0 || g_grow(want) != 0) {
        return -1;
    }
    u64 old = g_committed;
    g_committed = want;
    Block *extra = (Block *)(g_arena + old);
    extra->size = want - old;
    extra->next = 0;
    extra->prev = 0;
    extra->free = 1;
    insert_free(extra);
    return 0;
}

void *kmalloc(u64 nbytes) {
    if (!g_ready) {
        return 0;
    }
    if (nbytes == 0) {
        nbytes = 1;
    }
    if (nbytes > (u64)-1 - sizeof(Block) - 15) return 0;
    u64 need = align16(nbytes + sizeof(Block));
    for (int attempt = 0; attempt < 8; attempt++) {
        for (Block *b = g_free; b; b = b->next) {
            if (!b->free || b->size < need) {
                continue;
            }
            u64 remain = b->size - need;
            if (remain >= sizeof(Block) + 16) {
                Block *n = (Block *)((u8 *)b + need);
                n->size = remain;
                n->free = 1;
                n->next = b->next;
                n->prev = b->prev;
                if (n->prev) {
                    n->prev->next = n;
                } else {
                    g_free = n;
                }
                if (n->next) {
                    n->next->prev = n;
                }
                b->size = need;
            } else {
                unlink_block(b);
            }
            b->free = 0;
            b->next = 0;
            b->prev = 0;
            return (u8 *)b + sizeof(Block);
        }
        if (need > (u64)-1 - g_committed || grow_to(g_committed + need) != 0) {
            return 0;
        }
    }
    return 0;
}

void kfree(void *ptr) {
    if (ptr == 0) {
        return;
    }
    if ((u8 *)ptr < g_arena + sizeof(Block) || (u8 *)ptr >= g_arena + g_committed) {
        panic("kfree: pointer outside heap");
    }
    Block *b = (Block *)((u8 *)ptr - sizeof(Block));
    if (b->free || b->size < sizeof(Block) || (u8 *)b + b->size > g_arena + g_committed) {
        panic("kfree: corrupt block");
    }
    insert_free(b);
}

u64 heap_committed(void) {
    return g_committed;
}

int heap_self_test(void) {
    u8 *a = kmalloc(32);
    u8 *b = kmalloc(64);
    u8 *c = kmalloc(32);
    if (!a || !b || !c) {
        return -1;
    }
    tweak_memset(a, 0x11, 32);
    tweak_memset(b, 0x22, 64);
    tweak_memset(c, 0x33, 32);
    kfree(b);
    u8 *d = kmalloc(48);
    if (!d) {
        return -2;
    }
    tweak_memset(d, 0x44, 48);
    if (a[0] != 0x11 || a[31] != 0x11 || c[0] != 0x33 || c[31] != 0x33) {
        return -3;
    }
    kfree(a);
    kfree(d);
    kfree(c);
    u8 *e = kmalloc(100);
    if (!e) {
        return -4;
    }
    for (int i = 0; i < 100; i++) {
        e[i] = (u8)i;
    }
    for (int i = 0; i < 100; i++) {
        if (e[i] != (u8)i) {
            return -5;
        }
    }
    kfree(e);
    return 0;
}
