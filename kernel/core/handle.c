#include "tweak/handle.h"
#include "tweak/string.h"
#include "tweak/userva.h"
#include "tweak/layout.h"

void handle_init(HandleTable *table) {
    if (table == 0) {
        return;
    }
    tweak_memset(table, 0, sizeof(*table));
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        table->ent[i].generation = 1;
    }
}

static int slot_of(const HandleTable *table, i64 id, int *index_out) {
    if (table == 0 || index_out == 0 || id <= 0) {
        return -1;
    }
    u64 raw = (u64)id;
    u64 max_id = ((u64)HANDLE_GEN_MAX << HANDLE_GEN_SHIFT) | HANDLE_SLOTS;
    if (raw > max_id) {
        return -1;
    }
    u32 slot = (u32)(raw & HANDLE_SLOT_MASK);
    u32 gen = (u32)(raw >> HANDLE_GEN_SHIFT);
    if (slot == 0 || slot > HANDLE_SLOTS || gen == 0 || gen > HANDLE_GEN_MAX) {
        return -1;
    }
    const HandleEnt *ent = &table->ent[slot - 1];
    if (ent->generation != gen || ent->type == HANDLE_NONE) {
        return -1;
    }
    *index_out = (int)slot - 1;
    return 0;
}

i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags) {
    return handle_install(table, type, base, length, 0, flags);
}

int handle_free_slots(const HandleTable *table) {
    int n = 0;
    for (int i = 0; table && i < HANDLE_SLOTS; i++) {
        const HandleEnt *ent = &table->ent[i];
        if (ent->type == HANDLE_NONE && ent->generation != 0 && ent->generation <= HANDLE_GEN_MAX) {
            n++;
        }
    }
    return n;
}

i64 handle_install(HandleTable *table, u32 type, u64 base, u64 length, void *obj, u32 flags) {
    if (table == 0 || type == HANDLE_NONE || type > HANDLE_TYPE_MAX || (flags & ~HANDLE_RIGHTS_ALL)) {
        return -1;
    }
    if (type == HANDLE_MAP) {
        if (user_span_ok(base, length) != 0 || obj != 0) {
            return -1;
        }
    } else if (type != HANDLE_PORT && type != HANDLE_PROC && obj == 0) {
        return -1;
    }
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        HandleEnt *ent = &table->ent[i];
        if (ent->type != HANDLE_NONE) {
            continue;
        }
        if (ent->generation == 0 || ent->generation > HANDLE_GEN_MAX) {
            continue;
        }
        ent->type = type;
        ent->flags = flags;
        ent->base = base;
        ent->length = length;
        ent->obj = obj;
        return ((i64)ent->generation << HANDLE_GEN_SHIFT) | (i64)(i + 1);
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
    if (!table || !base || !len || len > (1ULL << 20)) return -1;
    u64 bytes = (len + 4095) & ~4095ULL;
    u64 pos = TWEAK_USER_MAP_BASE;
    for (int pass = 0; pass <= HANDLE_SLOTS; pass++) {
        if (bytes > TWEAK_USER_MAP_LIMIT - pos) return -1;
        int overlap = 0;
        for (int i = 0; i < HANDLE_SLOTS; i++) {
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
