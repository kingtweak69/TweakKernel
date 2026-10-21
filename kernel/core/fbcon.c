#include "tweak/bootinfo.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "kernel/font/font8x8_basic.h"

static FbInfo g_fb;
static int g_fb_ok;
static int g_mapped;
static u32 g_cols;
static u32 g_rows;
static u32 g_cx;
static u32 g_cy;
static volatile u32 *g_pix;
static int g_suspended;

static u32 encode(u32 rgb) {
    u32 r = (rgb >> 16) & 0xFF;
    u32 g = (rgb >> 8) & 0xFF;
    u32 b = rgb & 0xFF;
    /* GOP formats name the byte order in memory: RGB means byte 0 is red,
     * so the little-endian u32 is 0x00BBGGRR; BGR is 0x00RRGGBB. */
    if (g_fb.format == TWEAK_FB_RGB) {
        return (b << 16) | (g << 8) | r;
    }
    return rgb;
}

static void putpix(u32 x, u32 y, u32 color) {
    if (!g_fb_ok || x >= g_fb.width || y >= g_fb.height) {
        return;
    }
    g_pix[(u64)y * g_fb.pixels_per_scanline + x] = color;
}

static void fill_rect(u32 x, u32 y, u32 w, u32 h, u32 color) {
    for (u32 yy = 0; yy < h; yy++) {
        for (u32 xx = 0; xx < w; xx++) {
            putpix(x + xx, y + yy, color);
        }
    }
}

static void scroll(void) {
    u32 row_pixels = 8u * g_fb.pixels_per_scanline;
    u32 total = g_fb.height * g_fb.pixels_per_scanline;
    if (total > row_pixels) {
        for (u32 i = 0; i < total - row_pixels; i++) {
            g_pix[i] = g_pix[i + row_pixels];
        }
    }
    fill_rect(0, (g_rows - 1) * 8, g_fb.width, 8, encode(0x000000));
}

static void draw_glyph(u32 col, u32 row, char ch, u32 fg, u32 bg) {
    unsigned idx = (unsigned char)ch;
    if (idx >= 128) {
        idx = '?';
    }
    const unsigned char *glyph = (const unsigned char *)font8x8_basic[idx];
    u32 x0 = col * 8;
    u32 y0 = row * 8;
    for (u32 y = 0; y < 8; y++) {
        unsigned bits = glyph[y];
        for (u32 x = 0; x < 8; x++) {
            int on = (bits & (1u << x)) != 0;
            putpix(x0 + x, y0 + y, on ? fg : bg);
        }
    }
}

int fbcon_init(const FbInfo *fb) {
    g_fb_ok = 0;
    if (fb == 0 || fb->base == 0 || fb->format == TWEAK_FB_NONE || fb->format == 3) {
        return -1;
    }
    if (fb->width < 8 || fb->height < 8 || fb->pixels_per_scanline < fb->width) {
        return -1;
    }
    g_fb = *fb;
    g_pix = (volatile u32 *)(uptr)fb->base;
    g_cols = fb->width / 8;
    g_rows = fb->height / 8;
    g_cx = 0;
    g_cy = 0;
    u32 probe = encode(0x112233);
    g_pix[0] = probe;
    if (g_pix[0] != probe) {
        return -1;
    }
    g_pix[0] = 0;
    g_fb_ok = 1;
    fill_rect(0, 0, fb->width < 128 ? fb->width : 128, 8, encode(0x000000));
    return 0;
}

/* M7: draw through a write-combining mapping of the framebuffer. */
void fbcon_use_mapping(u64 virt) {
    if (g_fb_ok && virt) {
        g_pix = (volatile u32 *)(uptr)virt;
        g_mapped = 1;
    }
}

int fbcon_mapped(void) {
    return g_mapped;
}

void fbcon_detach(void) {
    g_fb_ok = 0;
}

void fbcon_use_hhdm(u64 hhdm_base) {
    if (g_mapped) {
        return; /* already on its own mapping */
    }
    if (!g_fb_ok || hhdm_base == 0) {
        return;
    }
    if (g_fb.base + g_fb.size > TWEAK_HHDM_SIZE) {
        g_fb_ok = 0; /* the HHDM has no alias for a framebuffer this high */
        return;
    }
    g_pix = (volatile u32 *)(uptr)(hhdm_base + g_fb.base);
}

void fbcon_suspend(int on) {
    g_suspended = on;
    if (!on && g_fb_ok) {
        fill_rect(0, 0, g_fb.width, g_fb.height, encode(0x10110E));
        g_cx = 0;
        g_cy = 0;
    }
}

void fbcon_putc(char c) {
    if (!g_fb_ok || g_suspended) {
        return;
    }
    u32 fg = encode(0xE6C36A);
    u32 bg = encode(0x10110E);
    if (c == '\r') {
        g_cx = 0;
        return;
    }
    if (c == '\n') {
        g_cx = 0;
        g_cy++;
    } else {
        draw_glyph(g_cx, g_cy, c, fg, bg);
        g_cx++;
        if (g_cx >= g_cols) {
            g_cx = 0;
            g_cy++;
        }
    }
    if (g_cy >= g_rows) {
        scroll();
        g_cy = g_rows - 1;
    }
}

int fbcon_ready(void) {
    return g_fb_ok;
}
