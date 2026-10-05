#include "tweak/handle.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/port.h"
#include "tweak/syscall.h"
#include "tweak/userva.h"
#include <stdio.h>

static int passed, failed;
#define CHECK(c) do { if (c) passed++; else { failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main(void) {
    HandleTable t;
    HandleEnt ent;
    u64 base = 0;
    handle_init(&t);
    CHECK(handle_map_gap(&t, 0, &base) != 0);
    CHECK(handle_map_gap(&t, (u64)-1, &base) != 0);
    CHECK(handle_map_gap(&t, 1, &base) == 0 && base == TWEAK_USER_MAP_BASE);
    i64 a = handle_open(&t, HANDLE_MAP, base, 4096, HANDLE_RIGHT_READ);
    i64 b = handle_open(&t, HANDLE_MAP, base + 8192, 4096, HANDLE_RIGHT_READ);
    CHECK(handle_map_gap(&t, 4096, &base) == 0 && base == TWEAK_USER_MAP_BASE + 4096);
    CHECK(handle_map_gap(&t, 8192, &base) == 0 && base == TWEAK_USER_MAP_BASE + 12288);
    CHECK(handle_close(&t, a) == 0);
    CHECK(handle_close(&t, a) != 0);
    CHECK(handle_get(&t, a, &ent) != 0);
    CHECK(handle_map_gap(&t, 8192, &base) == 0 && base == TWEAK_USER_MAP_BASE);
    CHECK(handle_close(&t, b) == 0);
    a = handle_open(&t, HANDLE_MAP, base, 1ULL << 20, HANDLE_RIGHT_READ);
    b = handle_open(&t, HANDLE_MAP, base + (1ULL << 20), 1ULL << 20, HANDLE_RIGHT_READ);
    CHECK(a > 0 && b > 0 && handle_map_gap(&t, 1, &base) != 0);
    CHECK(handle_close(&t, a) == 0 && handle_map_gap(&t, 1ULL << 20, &base) == 0);
    handle_init(&t);
    t.ent[0].generation = HANDLE_GEN_MAX;
    a = handle_open(&t, HANDLE_PORT, 1, 0, HANDLE_RIGHT_SEND);
    CHECK(a > 0 && handle_close(&t, a) == 0 && t.ent[0].generation == 0);
    b = handle_open(&t, HANDLE_PORT, 1, 0, HANDLE_RIGHT_SEND);
    CHECK(b == 258 && handle_get(&t, a, &ent) != 0);
    CHECK(handle_dup_port(&t, b, HANDLE_RIGHT_RECV) == -2);
    CHECK(handle_dup_port(&t, b, 0) == -2);
    a = handle_dup_port(&t, b, HANDLE_RIGHT_SEND);
    CHECK(a > 0 && a != b && handle_get(&t, a, &ent) == 0 && ent.flags == HANDLE_RIGHT_SEND);
    CHECK(handle_close(&t, b) == 0 && handle_get(&t, a, &ent) == 0);
    CHECK(handle_dup_port(&t, b, HANDLE_RIGHT_SEND) < 0);
    handle_init(&t);
    for (int i = 0; i < HANDLE_SLOTS; i++) CHECK(handle_open(&t, HANDLE_PORT, 1, 0, 4) > 0);
    CHECK(handle_dup_port(&t, 257, 4) < 0);
    CHECK(handle_close(&t, 257) == 0 && handle_open(&t, HANDLE_PORT, 1, 0, 4) > 0);
    int ports[8];
    for (int i = 0; i < 8; i++) { ports[i] = port_create(); CHECK(ports[i] >= 0); }
    CHECK(port_create() < 0);
    char src[PORT_MSG], dst[PORT_MSG];
    for (u32 i = 0; i < PORT_MSG; i++) src[i] = (char)i;
    CHECK(port_ref(-1) != 0);
    CHECK(port_ref(ports[0]) == 0);
    port_unref(ports[0]);
    CHECK(port_send(ports[0], src, PORT_MSG) == 0);
    CHECK(port_send(ports[0], src, 0) == -2);
    CHECK(port_send(ports[0], src, PORT_MSG + 1) == -2);
    CHECK(port_send(ports[0], 0, 4) == -2);
    u32 n = 77;
    CHECK(port_recv(ports[0], dst, 0, &n) == -2 && n == 77);
    CHECK(port_recv(ports[0], dst, PORT_MSG, &n) == 0 && n == PORT_MSG);
    int same = 1;
    for (u32 i = 0; i < n; i++) if (dst[i] != src[i]) same = 0;
    CHECK(same);
    for (int i = 0; i < 8; i++) port_unref(ports[i]);
    port_unref(ports[0]);
    CHECK(port_ref(ports[0]) != 0);
    int p = port_create();
    CHECK(p == ports[0] && port_recv(p, dst, PORT_MSG, &n) == -1);
    int refs_ok = 1;
    for (u32 i = 1; i < PORT_REF_MAX; i++) if (port_ref(p)) refs_ok = 0;
    CHECK(refs_ok);
    CHECK(port_ref(p) != 0);
    for (u32 i = 0; i < PORT_REF_MAX; i++) port_unref(p);
    CHECK(port_ref(p) != 0);
    UserMapTxn txn;
    CHECK(user_map_txn_begin(&txn, TWEAK_USER_MAP_BASE + 1, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, 1) != 0);
    CHECK(user_map_txn_begin(&txn, TWEAK_KERNEL_VMA, TWEAK_KERNEL_VMA, TWEAK_KERNEL_VMA + 8192, 1) != 0);
    static u8 arena[8192];
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    CHECK(kmalloc((u64)-1) == 0);
    CHECK(kmalloc((u64)-32) == 0);
    void *mem = kmalloc(4096);
    CHECK(mem != 0 && kmalloc(4096) == 0);
    kfree(mem);
    mem = kmalloc(4096);
    CHECK(mem != 0);
    kfree(mem);
    CHECK(user_fault_contained(0, TWEAK_USER_CS));
    CHECK(user_fault_contained(3, TWEAK_USER_CS));
    CHECK(!user_fault_contained(0, TWEAK_KERNEL_CS));
    CHECK(tweak_syscall_supported(TWEAK_SYS_CLOSE) && tweak_syscall_supported(TWEAK_SYS_PROTECT) &&
          tweak_syscall_supported(TWEAK_SYS_DUP_PORT));
    printf("M3 core: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}
