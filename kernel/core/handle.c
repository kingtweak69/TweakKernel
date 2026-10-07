#include "tweak/handle.h"
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/userva.h"
#include "tweak/layout.h"

/* Process handle tables (M1, growable since M5).
 *
 * A table starts with HANDLE_SLOTS inline entries and a limit of
 * HANDLE_SLOTS, which is exactly the M4 table. Raising the limit lets the
 * table double on the heap when it is full, up to HANDLE_TABLE_MAX. Growth
 * copies entries in place, so ids (index + generation) stay valid; a failed
 * allocation leaves the table unchanged. Entries are never freed back below
 * the allocated capacity until the table itself is freed at process exit.
 *
 * Concurrency: callers hold the owning process's handle-table lock
 * (LOCK_HANDLES in ARCHITECTURE.md); growth replaces t->ent, so no pointer
 * into the entry array may be held across an install. */

static void init_gens(HandleEnt *ent, u32 from, u32 to) {
    for (u32 i = from; i < to; i++) {
        tweak_memset(&ent[i], 0, sizeof(ent[i]));
        ent[i].generation = 1;
    }
}

void handle_init(HandleTable *table) {
    if (table == 0) {
        return;
    }
    tweak_memset(table, 0, sizeof(*table));
    table->ent = table->inline_ent;
    table->cap = HANDLE_SLOTS;
    table->limit = HANDLE_SLOTS;
    init_gens(table->ent, 0, HANDLE_SLOTS);
}

void handle_table_free(HandleTable *table) {
    if (table && table->ent && table->ent != table->inline_ent) {
        kfree(table->ent);
    }
    if (table) {
        table->ent = table->inline_ent;
        table->cap = HANDLE_SLOTS;
        table->used = 0;
        init_gens(table->ent, 0, HANDLE_SLOTS);
    }
}

i64 handle_id_make(u32 index, u32 generation) {
    u64 slot = (u64)index + 1;
    return (i64)(((slot >> 8) << HANDLE_SLOT_HI_SHIFT) | ((u64)generation << HANDLE_GEN_SHIFT) | (slot & 0xFF));
}

static int slot_of(const HandleTable *table, i64 id, int *index_out) {
    if (table == 0 || table->ent == 0 || index_out == 0 || id <= 0) {
        return -1;
    }
    u64 raw = (u64)id;
    if (raw >> (HANDLE_SLOT_HI_SHIFT + 8)) {
        return -1;
    }
    u64 slot = ((raw >> HANDLE_SLOT_HI_SHIFT) & HANDLE_SLOT_HI_MASK) << 8 | (raw & HANDLE_SLOT_MASK);
    u32 gen = (u32)((raw >> HANDLE_GEN_SHIFT) & HANDLE_GEN_MAX);
    if (slot == 0 || slot > table->cap || gen == 0) {
        return -1;
    }
    /* Exactly one encoding per (slot, generation): reject aliases. */
    if (handle_id_make((u32)slot - 1, gen) != id) {
        return -1;
    }
    const HandleEnt *ent = &table->ent[slot - 1];
    if (ent->generation != gen || ent->type == HANDLE_NONE) {
        return -1;
    }
    *index_out = (int)slot - 1;
    return 0;
}

static int usable(const HandleEnt *ent) {
    return ent->type == HANDLE_NONE && ent->generation != 0 && ent->generation <= HANDLE_GEN_MAX;
}

int handle_free_slots(const HandleTable *table) {
    if (table == 0 || table->ent == 0) {
        return 0;
    }
    u32 n = 0;
    for (u32 i = 0; i < table->cap; i++) {
        n += usable(&table->ent[i]);
    }
    if (table->limit > table->cap) {
        n += table->limit - table->cap;
    }
    return (int)n;
}

/* Doubles the array (at least to 32), capped at the limit. */
static int grow(HandleTable *table, u32 want) {
    u32 cap = table->cap;
    u32 next = cap * 2 < 32 ? 32 : cap * 2;
    while (next < want) {
        next *= 2;
    }
    if (next > table->limit) {
        next = table->limit;
    }
    if (next <= cap || next < want) {
        return -1;
    }
    HandleEnt *ent = kmalloc((u64)next * sizeof(HandleEnt));
    if (!ent) {
        return -1;
    }
    tweak_memcpy(ent, table->ent, (u64)cap * sizeof(HandleEnt));
    init_gens(ent, cap, next);
    if (table->ent != table->inline_ent) {
        kfree(table->ent);
    }
    table->ent = ent;
    table->cap = next;
    return 0;
}

int handle_reserve(HandleTable *table, u32 n) {
    if (table == 0 || table->ent == 0 || n == 0 || n > HANDLE_TABLE_MAX) {
        return -1;
    }
    u32 have = 0;
    for (u32 i = 0; i < table->cap && have < n; i++) {
        have += usable(&table->ent[i]);
    }
    if (have >= n) {
        return 0;
    }
    return grow(table, table->cap + (n - have));
}

int handle_set_limit(HandleTable *table, u32 limit, u32 *prev) {
    if (table == 0 || limit < HANDLE_SLOTS || limit > HANDLE_TABLE_MAX || limit < table->cap) {
        return -1;
    }
    if (prev) {
        *prev = table->limit;
    }
    table->limit = limit;
    return 0;
}

i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags) {
    return handle_install(table, type, base, length, 0, flags);
}

i64 handle_install(HandleTable *table, u32 type, u64 base, u64 length, void *obj, u32 flags) {
    if (table == 0 || table->ent == 0 || type == HANDLE_NONE || type > HANDLE_TYPE_MAX ||
        (flags & ~HANDLE_RIGHTS_ALL)) {
        return -1;
    }
    if (type == HANDLE_MAP) {
        if (user_span_ok(base, length) != 0 || obj != 0) {
            return -1;
        }
    } else if (type != HANDLE_PORT && type != HANDLE_PROC && obj == 0) {
        return -1;
    }
    /* Lowest free entry first, as in M1-M4. */
    for (int pass = 0; pass < 2; pass++) {
        for (u32 i = 0; i < table->cap; i++) {
            HandleEnt *ent = &table->ent[i];
            if (!usable(ent)) {
                continue;
            }
            ent->type = type;
            ent->flags = flags;
            ent->base = base;
            ent->length = length;
            ent->obj = obj;
            table->used++;
            return handle_id_make(i, ent->generation);
        }
        if (pass == 0 && grow(table, table->cap + 1) != 0) {
            break;
        }
    }
    return -1;
}

int handle_lookup(const HandleTable *table, i64 id, u32 expect, HandleEnt *out) {
    return handle_lookup_rights(table, id, expect, 0, out);
}

int handle_lookup_rights(const HandleTable *table, i64 id, u32 expect, u32 need_rights, HandleEnt *out) {
    int index = 0;
    if (out == 0 || expect == HANDLE_NONE || slot_of(table, id, &index) != 0) {
        return -1;
    }
    if (table->ent[index].type != expect) {
        return -1;
    }
    if (need_rights != 0 && (table->ent[index].flags & need_rights) != need_rights) {
        return -2;
    }
    *out = table->ent[index];
    return 0;
}

int handle_close(HandleTable *table, i64 id) {
    int index = 0;
    if (table == 0 || slot_of(table, id, &index) != 0) {
        return -1;
    }
    HandleEnt *ent = &table->ent[index];
    ent->type = HANDLE_NONE;
    ent->flags = 0;
    ent->base = 0;
    ent->length = 0;
    ent->obj = 0;
    if (ent->generation >= HANDLE_GEN_MAX) {
        ent->generation = 0;
    } else {
        ent->generation++;
    }
    if (table->used) {
        table->used--;
    }
    return 0;
}

int handle_get(const HandleTable *table, i64 id, HandleEnt *out) {
    int index;
    if (!out || slot_of(table, id, &index)) return -1;
    *out = table->ent[index];
    return 0;
}

i64 handle_dup_port(HandleTable *table, i64 id, u32 rights) {
    HandleEnt ent;
    if (handle_lookup(table, id, HANDLE_PORT, &ent)) return -1;
    if (!rights || (rights & ~ent.flags)) return -2;
    return handle_open(table, HANDLE_PORT, ent.base, 0, rights);
}

int handle_map_gap(const HandleTable *table, u64 len, u64 *base) {
    if (!table || !table->ent || !base || !len || len > (1ULL << 20)) return -1;
    u64 bytes = (len + 4095) & ~4095ULL;
    u64 pos = TWEAK_USER_MAP_BASE;
    for (u32 pass = 0; pass <= table->cap; pass++) {
        if (bytes > TWEAK_USER_MAP_LIMIT - pos) return -1;
        int overlap = 0;
        for (u32 i = 0; i < table->cap; i++) {
            const HandleEnt *e = &table->ent[i];
            if (e->type != HANDLE_MAP) continue;
            if (((e->base | e->length) & 4095) || e->base < TWEAK_USER_MAP_BASE || e->base >= TWEAK_USER_MAP_LIMIT ||
                !e->length || e->length > TWEAK_USER_MAP_LIMIT - e->base) return -1;
            if (pos < e->base + e->length && e->base < pos + bytes) {
                pos = e->base + e->length;
                overlap = 1;
                break;
            }
        }
        if (!overlap) { *base = pos; return 0; }
    }
    return -1;
}
