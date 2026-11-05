#include "tweak/native.h"
#include "tweak/linux.h"

#include "tweak/console.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/string.h"
#include "tweak/volume.h"

/* Starts TweakOS Native: the first native process, /TweakOS/System/init,
 * from the first volume that has one. It receives no handles; it opens the
 * keyboard and display itself and starts the session. */

#define INIT_PATH "TweakOS/System/init"

/* Prefers a TweakFS volume (the native root); a FAT volume with the same
 * layout is the fallback (M8 disks). */
static int try_volume(u32 v) {
    static const u8 args[] = "init\0";
    char env[64];
    /* "TWEAKOS=native\0TWEAKOS_ROOT=<v>\0" */
    static const char a[] = "TWEAKOS=native";
    static const char b[] = "TWEAKOS_ROOT=";
    u64 n = 0;
    tweak_memcpy(env, a, sizeof(a));
    n += sizeof(a);
    tweak_memcpy(env + n, b, sizeof(b) - 1);
    n += sizeof(b) - 1;
    if (v >= 10) {
        env[n++] = (char)('0' + v / 10);
    }
    env[n++] = (char)('0' + v % 10);
    env[n++] = 0;
    int err = 0;
    KFile *f = file_open_volume(v, INIT_PATH, sizeof(INIT_PATH) - 1, 0, &err);
    if (!f) {
        return 1; /* not here */
    }
    Process *p = proc_create_elf("init", f, &err);
    kobj_unref(&f->obj);
    if (!p) {
        klog("native: init on volume %u failed (%d)\n", v, err);
        return -1;
    }
    if (proc_write_startup(p, args, sizeof(args) - 1, (const u8 *)env, n, 0, 0) != 0) {
        process_kill(p, -1, TWEAK_EXIT_KILLED, 0);
        klog("native: init startup block failed\n");
        return -1;
    }
    klog("native: starting init pid=%u from volume %u (%s)\n", (unsigned)p->pid, v,
         volume_get(v)->kind == VOL_TFS ? "tweakfs" : "fat");
    linux_launch_demos();
    return 0;
}

int native_boot(void) {
    for (int pass = 0; pass < 2; pass++) {
        for (u32 v = 0; v < volume_count(); v++) {
            int tfs = volume_get(v)->kind == VOL_TFS;
            if (tfs != (pass == 0)) {
                continue;
            }
            int rc = try_volume(v);
            if (rc <= 0) {
                return rc;
            }
        }
    }
    klog("native: no %s on any volume\n", INIT_PATH);
    return -1;
}
