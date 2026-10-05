#include "tweak/usercopy.h"
#include "tweak/arch.h"
#include "tweak/string.h"

static int valid(u64 root, u64 ptr, u64 len, int write) {
    return root && root == arch_read_cr3() &&
           arch_user_accessible(root, ptr, len, write) == 0;
}
int copy_from_user(u64 root, void *dst, u64 src, u64 len) {
    if (!dst || !valid(root, src, len, 0)) return -1;
    tweak_memcpy(dst, (const void *)(uptr)src, len);
    return 0;
}
int copy_to_user(u64 root, u64 dst, const void *src, u64 len) {
    if (!src || !valid(root, dst, len, 1)) return -1;
    tweak_memcpy((void *)(uptr)dst, src, len);
    return 0;
}
