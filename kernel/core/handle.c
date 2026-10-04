#include "tweak/handle.h"
#include "tweak/string.h"

void handle_init(HandleTable *table) {
    tweak_memset(table, 0, sizeof(*table));
}

i64 handle_open(HandleTable *table, u32 type, u64 base, u64 length, u32 flags) {
    if (table == 0 || type == HANDLE_NONE) {
        return -1;
    }
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        if (table->ent[i].type != HANDLE_NONE) {
            continue;
        }
        table->ent[i].type = type;
        table->ent[i].flags = flags;
        table->ent[i].base = base;
        table->ent[i].length = length;
        return (i64)i + 1;
    }
    return -1;
}

int handle_lookup(const HandleTable *table, i64 id, HandleEnt *out) {
    if (table == 0 || out == 0 || id <= 0 || id > HANDLE_SLOTS) {
        return -1;
    }
    const HandleEnt *ent = &table->ent[id - 1];
    if (ent->type == HANDLE_NONE) {
        return -1;
    }
    *out = *ent;
    return 0;
}
