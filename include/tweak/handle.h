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
#define HANDLE_TYPE_MAX 7u
#define HANDLE_SLOTS 16
#define HANDLE_GEN_SHIFT 8
#define HANDLE_SLOT_MASK 0xFFu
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
#define HANDLE_RIGHTS_ALL 0x1FFu

typedef struct {
    u32 type;
    u32 flags;
    u32 generation;
    u64 base;
    u64 length;
    void *obj; /* referenced kernel object for PROC, THREAD, EVENT, SEMAPHORE, SECTION */
} HandleEnt;

typedef struct {
    HandleEnt ent[HANDLE_SLOTS];
} HandleTable;

void handle_init(HandleTable *table);
int handle_get(const HandleTable *table, i64 id, HandleEnt *out);
/* Bounded first-fit in the anonymous window, using live MAP ownership. */
int handle_map_gap(const HandleTable *table, u64 len, u64 *base);
/* Port only, rights may be narrowed but never added. Caller owns refcount. */
i64 handle_dup_port(HandleTable *table, i64 id, u32 rights);
/* Id is (generation << 8) | slot, slot in 1..16. Returns -1 on failure. */
i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags);
/* As handle_open, also recording obj. The caller transfers one reference to
 * the handle only on success; on failure it still owns that reference. */
i64 handle_install(HandleTable *table, u32 type, u64 base, u64 length, void *obj, u32 flags);
/* Free slots that can still issue an id (generation not retired). */
int handle_free_slots(const HandleTable *table);
/* 0 on success. expect is the required type. Rejects 0, negative, stale, and foreign ids. */
int handle_lookup(const HandleTable *table, i64 id, u32 expect, HandleEnt *out);
/* Like lookup, but also requires every bit in need_rights. Returns -2 when the
 * type matches and the rights do not. Returns -1 for a bad id.
 */
int handle_lookup_rights(const HandleTable *table, i64 id, u32 expect, u32 need_rights, HandleEnt *out);
/* Bumps the generation so the closed id cannot be looked up again. */
int handle_close(HandleTable *table, i64 id);
