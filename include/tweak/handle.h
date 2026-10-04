#pragma once

#include "tweak/types.h"

#define HANDLE_NONE 0u
#define HANDLE_MAP 1u
#define HANDLE_SLOTS 16

typedef struct {
    u32 type;
    u32 flags;
    u64 base;
    u64 length;
} HandleEnt;

typedef struct {
    HandleEnt ent[HANDLE_SLOTS];
} HandleTable;

void handle_init(HandleTable *table);
/* Returns a 1-based id, or -1 if the table is full. */
i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags);
/* Returns 0 on success. Rejects 0, out-of-range, and empty slots. */
int handle_lookup(const HandleTable *table, i64 id, HandleEnt *out);
