#include "tweak/arch.h"
#include "tweak/bootinfo.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "kernel/font/font8x8_basic.h"

static FbInfo g_fb;
static int g_fb_ok;
static u32 g_cols;
static u32 g_rows;
static u32 g_cx;
static u32 g_cy;
static volatile u32 *g_pix;
static int g_suspended; /* M8: a user process owns the display */
/* The text on screen, kept here: scrolling redraws from it and never reads
 * the framebuffer (reads from video memory are very slow on real
 * hardware). Characters are drawn g_scale times the 8x8 font. */
#define TEXT_COLS 320u
#define TEXT_ROWS 200u
static char g_text[TEXT_ROWS][TEXT_COLS];
static u32 g_scale = 1;

static u32 encode(u32 rgb) {
    u32 r = (rgb >> 16) & 0xFF;
    u32 g = (rgb >> 8) & 0xFF;
    u32 b = rgb & 0xFF;
    /* RGB byte order puts red in the low byte of the u32 (see bootinfo.h). */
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

static void draw_glyph(u32 col, u32 row, char ch, u32 fg, u32 bg);

/* Moves the text up by half a screen and redraws it: one redraw per
 * rows/2 lines instead of one per line. */
static void scroll(void) {
    u32 keep = g_rows / 2;
    u32 drop = g_rows - keep;
    for (u32 r = 0; r < g_rows; r++) {
        for (u32 c = 0; c < g_cols; c++) {
            g_text[r][c] = r < keep ? g_text[r + drop][c] : ' ';
        }
    }
    u32 fg = encode(0xE6C36A), bg = encode(0x10110E);
    for (u32 r = 0; r < g_rows; r++) {
        for (u32 c = 0; c < g_cols; c++) {
            draw_glyph(c, r, g_text[r][c], fg, bg);
        }
    }
    g_cy = keep;
}

static void draw_glyph(u32 col, u32 row, char ch, u32 fg, u32 bg) {
    unsigned idx = (unsigned char)ch;
    if (idx >= 128) {
        idx = '?';
    }
    const unsigned char *glyph = (const unsigned char *)font8x8_basic[idx];
    u32 cell = 8 * g_scale;
    u32 x0 = col * cell, y0 = row * cell;
    if (x0 + cell > g_fb.width || y0 + cell > g_fb.height) {
        return;
    }
    for (u32 y = 0; y < cell; y++) {
        unsigned bits = glyph[y / g_scale];
        volatile u32 *line = g_pix + (u64)(y0 + y) * g_fb.pixels_per_scanline + x0;
        for (u32 x = 0; x < cell; x++) {
            line[x] = (bits & (1u << (x / g_scale))) ? fg : bg;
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
    /* About 160+ columns whatever the panel: 2x from 1600 pixels, 3x from 2400. */
    g_scale = fb->width >= 2400 ? 3 : fb->width >= 1600 ? 2 : 1;
    g_cols = fb->width / (8 * g_scale);
    g_rows = fb->height / (8 * g_scale);
    if (g_cols > TEXT_COLS) {
        g_cols = TEXT_COLS;
    }
    if (g_rows > TEXT_ROWS) {
        g_rows = TEXT_ROWS;
    }
    for (u32 r = 0; r < TEXT_ROWS; r++) {
        for (u32 c = 0; c < TEXT_COLS; c++) {
            g_text[r][c] = ' ';
        }
    }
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

static int g_windowed;

/* Maps the framebuffer into the kernel's framebuffer window and draws
 * through it from now on (the loader's identity map of it goes away with
 * the first user address space). 0, or -1 when it does not fit. */
int fbcon_map_window(u64 window, u64 window_size) {
    if (!g_fb_ok) {
        return -1;
    }
    u64 first = g_fb.base & ~(TWEAK_PAGE_SIZE - 1);
    u64 bytes = g_fb.size ? g_fb.size : (u64)g_fb.pixels_per_scanline * g_fb.height * 4;
    u64 end = (g_fb.base + bytes + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    if (end - first > window_size) {
        return -1;
    }
    for (u64 p = first; p < end; p += TWEAK_PAGE_SIZE) {
        if (arch_map4k(window + (p - first), p, TWEAK_VMM_WRITE | TWEAK_VMM_NX) != 0) {
            return -1;
        }
    }
    g_pix = (volatile u32 *)(uptr)(window + (g_fb.base - first));
    g_windowed = 1;
    return 0;
}

void fbcon_use_hhdm(u64 hhdm_base) {
    if (!g_fb_ok || hhdm_base == 0 || g_windowed) {
        return;
    }
    if (g_fb.base + g_fb.size > TWEAK_HHDM_SIZE) {
        g_fb_ok = 0; /* not reachable through the HHDM: serial only */
        return;
    }
    g_pix = (volatile u32 *)(uptr)(hhdm_base + g_fb.base);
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
        g_text[g_cy][g_cx] = c;
        draw_glyph(g_cx, g_cy, c, fg, bg);
        g_cx++;
        if (g_cx >= g_cols) {
            g_cx = 0;
            g_cy++;
        }
    }
    if (g_cy >= g_rows) {
        scroll();
    }
}

int fbcon_ready(void) {
    return g_fb_ok;
}

void fbcon_suspend(int on) {
    g_suspended = on != 0;
    if (!g_suspended && g_fb_ok) {
        fill_rect(0, 0, g_fb.width, g_fb.height, encode(0x10110E));
        for (u32 r = 0; r < TEXT_ROWS; r++) {
            for (u32 c = 0; c < TEXT_COLS; c++) {
                g_text[r][c] = ' ';
            }
        }
        g_cx = 0;
        g_cy = 0;
    }
}
