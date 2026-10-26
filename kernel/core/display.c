#include "tweak/display.h"

#include "kernel/core/fbcon.h"
#include "tweak/kproc.h"
#include "tweak/string.h"

static FbInfo g_fb;
static int g_have;
static u64 g_owner_pid;

void display_init(const FbInfo *fb) {
    g_have = fb && fb->base && fb->format != TWEAK_FB_NONE && fb->width && fb->height && fb->size &&
             (fb->base & (TWEAK_PAGE_SIZE - 1)) == 0;
    if (g_have) {
        g_fb = *fb;
    }
}

int display_info(TweakDisplayInfo *out) {
    if (!g_have) {
        return -TWEAK_ERR_NOENT;
    }
    tweak_memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->version = TWEAK_DISPLAY_VERSION;
    out->width = g_fb.width;
    out->height = g_fb.height;
    out->pitch = g_fb.pixels_per_scanline * 4;
    /* 1: the u32 pixel is 0x00RRGGBB (GOP BGR byte order); 2: 0x00BBGGRR. */
    out->format = g_fb.format == TWEAK_FB_BGR ? 1u : 2u;
    out->bytes = g_fb.size;
    return 0;
}

int display_map(Process *p, u64 *out) {
    if (!g_have) {
        return -TWEAK_ERR_NOENT;
    }
    if (g_owner_pid && g_owner_pid != p->pid) {
        return -TWEAK_ERR_STATE;
    }
    int rc = vm_map_device(&p->vm, g_fb.base, g_fb.size, out);
    if (rc == 0) {
        g_owner_pid = p->pid;
        fbcon_suspend(1);
    }
    return rc;
}

void display_release(Process *p) {
    if (g_owner_pid && p && p->pid == g_owner_pid) {
        g_owner_pid = 0;
        fbcon_suspend(0);
    }
}
