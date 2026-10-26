#include "tweak/native.h"

#include "tweak/console.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/string.h"
#include "tweak/volume.h"

/* Starts TweakOS Native: the first native process, /TweakOS/System/init,
 * from the first volume that has one. It receives no handles; it opens the
 * keyboard and display itself and starts the session. */

#define INIT_PATH "TweakOS/System/init"

int native_boot(void) {
    static const u8 args[] = "init\0";
    static const u8 env[] = "TWEAKOS=native\0TWEAKOS_ROOT=0\0";
    for (u32 v = 0; v < volume_count(); v++) {
        int err = 0;
        KFile *f = file_open_volume(v, INIT_PATH, sizeof(INIT_PATH) - 1, &err);
        if (!f) {
            continue;
        }
        Process *p = proc_create_elf("init", f, &err);
        kobj_unref(&f->obj);
        if (!p) {
            klog("native: init on volume %u failed (%d)\n", v, err);
            return -1;
        }
        if (proc_write_startup(p, args, sizeof(args) - 1, env, sizeof(env) - 1, 0, 0) != 0) {
            process_kill(p, -1, TWEAK_EXIT_KILLED, 0);
            klog("native: init startup block failed\n");
            return -1;
        }
        klog("native: starting init pid=%u from volume %u\n", (unsigned)p->pid, v);
        return 0;
    }
    klog("native: no %s on any volume\n", INIT_PATH);
    return -1;
}
