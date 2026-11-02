#include "tweak/bootinfo.h"
#include "kernel/core/earlymark.h"

/* Progress squares for machines with no serial port (boot/uefi/boot.c draws
 * steps 1-2 with the same layout). Drawn straight to the framebuffer's
 * physical address, which the loader identity-maps (above 4 GiB too), so
 * this only works until the console moves to its own mapping. */
void early_mark(const TweakHandoff *h, u32 step) {
    static const u32 rgb[] = {0xFF0000, 0xFF8000, 0xFFFF00, 0x00FF00, 0x00FFFF, 0x0060FF};
    if (h == 0 || h->magic != TWEAK_HANDOFF_MAGIC || step < 1 || step > 6) {
        return;
    }
    const FbInfo *fb = &h->fb;
    if (fb->base == 0 || fb->format > TWEAK_FB_BGR) {
        return;
    }
    u32 c = rgb[step - 1];
    if (fb->format == TWEAK_FB_RGB) {
        c = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
    }
    volatile u32 *px = (volatile u32 *)(uptr)fb->base;
    u32 x0 = 24 + (step - 1) * 120, y0 = fb->height / 2;
    for (u32 y = y0; y < y0 + 96 && y < fb->height; y++) {
        for (u32 x = x0; x < x0 + 96 && x < fb->width; x++) {
            px[(u64)y * fb->pixels_per_scanline + x] = c;
        }
    }
}
