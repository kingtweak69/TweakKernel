#pragma once

#include "tweak/types.h"

#define HANDLE_NONE 0u
#define HANDLE_MAP 1u
#define HANDLE_SLOTS 16
#define HANDLE_GEN_SHIFT 8
#define HANDLE_SLOT_MASK 0xFFu
#define HANDLE_GEN_MAX 0xFFFFFFu

typedef struct {
    u32 type;
    u32 flags;
    u32 generation;
    u64 base;
    u64 length;
} HandleEnt;

typedef struct {
    HandleEnt ent[HANDLE_SLOTS];
} HandleTable;

void handle_init(HandleTable *table);
/* Id is (generation << 8) | slot, slot in 1..16. Returns -1 on failure. */
i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags);
/* 0 on success. expect is the required type. Rejects 0, negative, stale, and foreign ids. */
int handle_lookup(const HandleTable *table, i64 id, u32 expect, HandleEnt *out);
/* Bumps the generation so the closed id cannot be looked up again. */
int handle_close(HandleTable *table, i64 id);
