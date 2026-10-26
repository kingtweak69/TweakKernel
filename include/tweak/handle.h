#pragma once

#include "tweak/types.h"

#define HANDLE_NONE 0u
#define HANDLE_MAP 1u
#define HANDLE_PORT 2u
#define HANDLE_PROC 3u
/* M4 object handles. MAP stays an address-range ownership record, not an object. */
#define HANDLE_THREAD 4u
#define HANDLE_EVENT 5u
#define HANDLE_SEMAPHORE 6u
#define HANDLE_SECTION 7u
/* M5 object handles. */
#define HANDLE_MUTEX 8u
#define HANDLE_FILE 9u
#define HANDLE_COMPLETION 10u
#define HANDLE_DIRECTORY 11u
#define HANDLE_PIPE 12u  /* M8: one end of a pipe */
#define HANDLE_INPUT 13u /* M8: the keyboard event queue */
#define HANDLE_TYPE_MAX 13u
/* HANDLE_SLOTS is the M1-M4 table size. It stays the default per-process
 * limit and the inline capacity, so every existing program sees exactly the
 * M4 ids and the M4 exhaustion point. M5: a process may raise its own limit
 * (HANDLE_LIMIT) up to HANDLE_TABLE_MAX; the table then grows on the heap.
 *
 * Id layout (positive i64, unchanged for slots 1..255):
 *   bits 0..7   low 8 bits of the 1-based slot number
 *   bits 8..31  generation (1..HANDLE_GEN_MAX)
 *   bits 32..39 high bits of the 1-based slot number (0 for slots < 256)
 *   bits 40..63 zero
 * Slot 0 does not exist, so an id is never 0. */
#define HANDLE_SLOTS 16
#define HANDLE_TABLE_MAX 4096u
#define HANDLE_GEN_SHIFT 8
#define HANDLE_SLOT_MASK 0xFFu
#define HANDLE_SLOT_HI_SHIFT 32
#define HANDLE_SLOT_HI_MASK 0xFFull
#define HANDLE_GEN_MAX 0xFFFFFFu

#define HANDLE_RIGHT_READ 1u
#define HANDLE_RIGHT_WRITE 2u
#define HANDLE_RIGHT_SEND 4u
#define HANDLE_RIGHT_RECV 8u
#define HANDLE_RIGHT_WAIT 16u
#define HANDLE_RIGHT_MANAGE 32u
#define HANDLE_RIGHT_SIGNAL 64u
#define HANDLE_RIGHT_EXEC 128u
#define HANDLE_RIGHT_QUERY 256u
/* M5 thread-control rights. MANAGE on a thread handle implies all three. */
#define HANDLE_RIGHT_SUSPEND 512u
#define HANDLE_RIGHT_CONTEXT 1024u
#define HANDLE_RIGHT_ALERT 2048u
#define HANDLE_RIGHTS_ALL 0xFFFu

typedef struct {
    u32 type;
    u32 flags;
    u32 generation;
    u64 base;
    u64 length;
    void *obj; /* referenced kernel object for PROC, THREAD, EVENT, SEMAPHORE, SECTION */
} HandleEnt;

/* ent points at inline_ent until the table grows; never copy a table by value. */
typedef struct {
    HandleEnt *ent;
    u32 cap;   /* entries in ent */
    u32 limit; /* growth ceiling: HANDLE_SLOTS .. HANDLE_TABLE_MAX */
    u32 used;  /* live entries */
    u32 pad;
    HandleEnt inline_ent[HANDLE_SLOTS];
} HandleTable;

void handle_init(HandleTable *table);
/* Frees a grown entry array. Every entry must already be released. */
void handle_table_free(HandleTable *table);
/* Raises (or lowers to no less than the allocated capacity) the growth
 * limit. 0 and the previous limit in *prev, or -1. */
int handle_set_limit(HandleTable *table, u32 limit, u32 *prev);
/* Ensures n installs will succeed without allocating: grows now if needed.
 * 0, or -1 when the limit or the heap cannot provide n free entries. */
int handle_reserve(HandleTable *table, u32 n);
/* Encodes a 0-based entry index and a generation as a handle id. */
i64 handle_id_make(u32 index, u32 generation);
int handle_get(const HandleTable *table, i64 id, HandleEnt *out);
/* Bounded first-fit in the anonymous window, using live MAP ownership. */
int handle_map_gap(const HandleTable *table, u64 len, u64 *base);
/* Port only, rights may be narrowed but never added. Caller owns refcount. */
i64 handle_dup_port(HandleTable *table, i64 id, u32 rights);
/* Returns the new id or -1 (bad arguments, limit reached, or no memory to grow). */
i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags);
/* As handle_open, also recording obj. The caller transfers one reference to
 * the handle only on success; on failure it still owns that reference. */
i64 handle_install(HandleTable *table, u32 type, u64 base, u64 length, void *obj, u32 flags);
/* Free entries that can still issue an id, counting unallocated growth room. */
int handle_free_slots(const HandleTable *table);
/* 0 on success. expect is the required type. Rejects 0, negative, stale, and foreign ids. */
int handle_lookup(const HandleTable *table, i64 id, u32 expect, HandleEnt *out);
/* Like lookup, but also requires every bit in need_rights. Returns -2 when the
 * type matches and the rights do not. Returns -1 for a bad id.
 */
int handle_lookup_rights(const HandleTable *table, i64 id, u32 expect, u32 need_rights, HandleEnt *out);
/* Bumps the generation so the closed id cannot be looked up again. */
int handle_close(HandleTable *table, i64 id);
