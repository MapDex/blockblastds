#include "render.h"
#include "font.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <nds.h>

// ---------------------------------------------------------------------------
// VRAM layout and double buffering
//
// MODE_5_2D gives layers 2/3 extended bitmap backgrounds on both engines.
// Main engine (top): 16bpp bitmaps, 128KB each, VRAM A at 0x06000000 and
// VRAM B at 0x06020000 (map base 0 and 8), double-buffered.
// Sub engine (bottom): 16bpp 256x256 bitmap in VRAM C at 0x06200000 (128KB,
// map base 0).  The sub engine only has one 128KB BG bitmap slot, so a second
// 16bpp buffer does not fit: the screen is single-buffered.  Drawing is
// done into a 16bpp main-RAM canvas and copied to VRAM C at the start of
// VBlank by render_present().
// ---------------------------------------------------------------------------
#define TOP_STRIDE  256
#define BOT_STRIDE  256
#define TOP_PIXELS  (TOP_STRIDE * TOP_H)
#define BOT_PIXELS  (BOT_STRIDE * BOT_H)

static u16 *s_topBuf[2];
static u16 *s_botVram;
static int s_topFront;
static int s_topBg;
static int s_botBg;

// Pre-rendered static background layers in main RAM.  Copying these with the
// optimised libnds memcpy() is cheaper than recomputing gradients and card
// borders on every frame.
static u16 s_topBase[TOP_PIXELS] __attribute__((aligned(32)));
static u16 s_topTemplate[TOP_PIXELS] __attribute__((aligned(32)));
static u16 s_botTemplate[BOT_PIXELS] __attribute__((aligned(32)));

// Main RAM 16bpp canvases.  Both screens are rendered in cached RAM (full
// alpha blending, smooth text/gradients) and transferred to VRAM with DMA:
//   - top: async DMA channel 1 into the hidden VRAM back buffer while the
//     bottom frame is drawn; flipped at the next VBlank like before.
//   - bottom: DMA channel 3 into the single VRAM C buffer during VBlank.
static u16 s_topCanvas[TOP_PIXELS] __attribute__((aligned(32)));
static u16 s_botCanvas[BOT_PIXELS] __attribute__((aligned(32)));

// ---------------------------------------------------------------------------
// Palette and colour helpers
// ---------------------------------------------------------------------------
static const uint8_t PAL_RGB[NUM_COLORS][3] = {
    { 236,  70,  90 },   // RED
    { 246, 148,  46 },   // ORANGE
    { 250, 205,  58 },   // YELLOW
    {  98, 204,  84 },   // GREEN
    {  56, 198, 226 },   // CYAN
    {  76, 134, 248 },   // BLUE
    { 160,  98, 240 },   // PURPLE
    { 242, 100, 194 },   // PINK
};

uint32_t block_rgb(int idx)
{
    if (idx < 0 || idx >= NUM_COLORS)
        idx = 0;
    return ((uint32_t)PAL_RGB[idx][0] << 16) |
           ((uint32_t)PAL_RGB[idx][1] << 8) |
           (uint32_t)PAL_RGB[idx][2];
}

static inline int clamp_i(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline int mix_ch(int a, int b, int t)
{
    return a + ((b - a) * t + 127) / 255;
}

// f is -100..100: positive mixes toward white, negative toward black.
static void shade_rgb(int idx, int f, int *r, int *g, int *b)
{
    if (idx < 0 || idx >= NUM_COLORS)
        idx = 0;
    int rr = PAL_RGB[idx][0], gg = PAL_RGB[idx][1], bb = PAL_RGB[idx][2];
    if (f >= 0) {
        rr += ((255 - rr) * f) / 100;
        gg += ((255 - gg) * f) / 100;
        bb += ((255 - bb) * f) / 100;
    } else {
        rr = (rr * (100 + f)) / 100;
        gg = (gg * (100 + f)) / 100;
        bb = (bb * (100 + f)) / 100;
    }
    *r = clamp_i(rr, 0, 255);
    *g = clamp_i(gg, 0, 255);
    *b = clamp_i(bb, 0, 255);
}

// Direct-colour bitmap pixel: bit 15 set = opaque.  The DS uses BGR555
// ordering: bits 0-4 red, 5-9 green, 10-14 blue.
static inline u16 rgb555(int r, int g, int b)
{
    return (u16)(0x8000 | (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
}

static inline u16 rgb555_c(uint32_t c)
{
    return rgb555((int)((c >> 16) & 0xFF), (int)((c >> 8) & 0xFF), (int)(c & 0xFF));
}

// Blend two direct-colour values without touching memory.  a32 is
// 0 (transparent) .. 32 (opaque).
static inline u16 blend555_col(u16 dst, u16 src, int a32)
{
    if (a32 <= 0)
        return (u16)(dst | 0x8000);
    if (a32 >= 32)
        return src;
    int dr = dst & 31, dg = (dst >> 5) & 31, db = (dst >> 10) & 31;
    int sr = src & 31, sg = (src >> 5) & 31, sb = (src >> 10) & 31;
    int r = dr + (((sr - dr) * a32) >> 5);
    int g = dg + (((sg - dg) * a32) >> 5);
    int b = db + (((sb - db) * a32) >> 5);
    return (u16)(0x8000 | r | (g << 5) | (b << 10));
}

static inline u16 blend555(u16 dst, u16 src, int a32)
{
    return blend555_col(dst, src, a32);
}

static inline int alpha255_to_32(int a)
{
    if (a <= 0) return 0;
    if (a >= 255) return 32;
    return (a * 32 + 127) / 255;
}

// Standard 15-bit BG palette entry (no opaque bit).
static inline u16 rgb15_pal(int r, int g, int b)
{
    return (u16)(((r >> 3) & 31) | (((g >> 3) & 31) << 5) | (((b >> 3) & 31) << 10));
}

// ---------------------------------------------------------------------------
// Round-rectangle corner insets (top-to-bottom, per radius 0..8)
// ---------------------------------------------------------------------------
static const uint8_t ROUND_INSETS[9][8] = {
    { 0, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0 },
    { 1, 0, 0, 0, 0, 0, 0, 0 },
    { 2, 1, 0, 0, 0, 0, 0, 0 },
    { 3, 1, 1, 0, 0, 0, 0, 0 },
    { 4, 2, 1, 1, 0, 0, 0, 0 },
    { 4, 2, 2, 1, 1, 0, 0, 0 },
    { 5, 3, 2, 2, 1, 1, 0, 0 },
    { 6, 3, 2, 2, 2, 1, 1, 0 },
};

static int round_inset(int r, int dy)
{
    if (r <= 0 || dy >= r)
        return 0;
    if (r > 8)
        r = 8;
    return ROUND_INSETS[r][dy];
}

// ---------------------------------------------------------------------------
// Fast top-screen (16bpp) primitives
// ---------------------------------------------------------------------------
static inline void px16(u16 *fb, int x, int y, u16 col, int a32)
{
    if (x < 0 || x >= TOP_W || y < 0 || y >= TOP_H || a32 <= 0)
        return;
    u16 *p = &fb[y * TOP_STRIDE + x];
    if (a32 >= 32)
        *p = col;
    else
        *p = blend555(*p, col, a32);
}

static void hspan16(u16 *fb, int x0, int x1, int y, u16 col, int a32)
{
    if (y < 0 || y >= TOP_H || a32 <= 0)
        return;
    if (x0 < 0) x0 = 0;
    if (x1 > TOP_W) x1 = TOP_W;
    if (x0 >= x1)
        return;
    u16 *p = &fb[y * TOP_STRIDE + x0];
    int n = x1 - x0;
    if (a32 >= 32) {
        // Opaque spans are the common case (board/aim cells, cards, panels):
        // write 32 bits at a time once aligned, halving the store count.
        if (((uintptr_t)p & 2) && n > 0) {
            *p++ = col;
            n--;
        }
        if (n >= 2) {
            uint32_t two = (uint32_t)col | ((uint32_t)col << 16);
            uint32_t *w = (uint32_t *)p;
            int nw = n >> 1;
            while (nw--)
                *w++ = two;
            p += (n & ~1);
            n &= 1;
        }
        if (n)
            *p = col;
    } else {
        while (n--) {
            *p = blend555(*p, col, a32);
            p++;
        }
    }
}

static void fill_rect16(u16 *fb, int x, int y, int w, int h, u16 col, int a32)
{
    if (w <= 0 || h <= 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > TOP_W) w = TOP_W - x;
    if (y + h > TOP_H) h = TOP_H - y;
    for (int yy = y; yy < y + h; yy++)
        hspan16(fb, x, x + w, yy, col, a32);
}

static void round_rect16(u16 *fb, int x, int y, int w, int h, int r, u16 col, int a32)
{
    if (w <= 0 || h <= 0)
        return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int yy = 0; yy < h; yy++) {
        int inset = 0;
        if (yy < r)
            inset = round_inset(r, yy);
        else if (yy >= h - r)
            inset = round_inset(r, h - 1 - yy);
        hspan16(fb, x + inset, x + w - inset, y + yy, col, a32);
    }
}

// Draw only the ring between an outer rounded rect and an inner rounded rect
// (used for the heated board/danger frames so settled blocks inside the board
// are never erased or redrawn).
static void round_rect_ring16(u16 *fb, int x, int y, int w, int h, int r,
                              int ix, int iy, int iw, int ih, int ir,
                              u16 col, int a32)
{
    if (w <= 0 || h <= 0)
        return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (ir > iw / 2) ir = iw / 2;
    if (ir > ih / 2) ir = ih / 2;
    for (int yy = 0; yy < h; yy++) {
        int sy = y + yy;
        int inset = (yy < r) ? round_inset(r, yy)
                  : (yy >= h - r ? round_inset(r, h - 1 - yy) : 0);
        int ox0 = x + inset;
        int ox1 = x + w - inset;
        int hasInner = (iw > 0 && ih > 0 && sy >= iy && sy < iy + ih);
        int ix0 = ox1, ix1 = ox1;
        if (hasInner) {
            int iyy = sy - iy;
            int iins = (iyy < ir) ? round_inset(ir, iyy)
                     : (iyy >= ih - ir ? round_inset(ir, ih - 1 - iyy) : 0);
            ix0 = ix + iins;
            ix1 = ix + iw - iins;
            if (ix0 > ix1) { int t = ix0; ix0 = ix1; ix1 = t; }
        }
        if (ix0 > ox0)
            hspan16(fb, ox0, ix0 < ox1 ? ix0 : ox1, sy, col, a32);
        if (ix1 < ox1) {
            int s = ix1 > ox0 ? ix1 : ox0;
            hspan16(fb, s, ox1, sy, col, a32);
        }
    }
}

static void fill_circle16(u16 *fb, int cx, int cy, int r, u16 col, int a32)
{
    if (r <= 0)
        return;
    int rr = r * r;
    for (int dy = -r + 1; dy < r; dy++) {
        int yy = cy + dy;
        int half = 0;
        // A tiny integer square root is fine for the handful of particles on
        // screen; no libm call in the hot path.
        int rem = rr - dy * dy;
        if (rem > 0) {
            while ((half + 1) * (half + 1) <= rem)
                half++;
        }
        if (half > 0)
            hspan16(fb, cx - half, cx + half, yy, col, a32);
    }
}

// ---------------------------------------------------------------------------
// Bottom-screen colours (16bpp direct colour, same BGR555 format as top)
// ---------------------------------------------------------------------------
static u16 s_p_frame_inner;
static u16 s_p_tray_outer;
static u16 s_p_tray_inner;
static u16 s_p_tray_sel_outer;
static u16 s_p_tray_sel_inner;
static u16 s_p_tray_sel_line;
static u16 s_p_muted;
static u16 s_p_shadow;
static u16 s_p_hint;
static u16 s_p_button_txt;
static u16 s_p_button_hint;
static u16 s_p_ghost_ok;
static u16 s_p_ghost_bad;
static u16 s_p_drag_shadow;

static void bot_colors_init(void)
{
    s_p_frame_inner    = rgb555(9, 12, 34);
    s_p_tray_outer     = rgb555(22, 30, 76);
    s_p_tray_inner     = rgb555(16, 22, 56);
    s_p_tray_sel_outer = rgb555(46, 62, 140);
    s_p_tray_sel_inner = rgb555(34, 46, 112);
    s_p_tray_sel_line  = rgb555(210, 220, 250);
    s_p_muted          = rgb555(140, 156, 220);
    s_p_shadow         = rgb555(8, 10, 30);
    s_p_hint           = rgb555(120, 134, 200);
    s_p_button_txt     = rgb555(240, 244, 255);
    s_p_button_hint    = rgb555(150, 166, 232);
    // Pre-blended ghost colours (~38% over the dark aim cell) so ghost cells
    // can be drawn as opaque spans instead of alpha-blending every pixel.
    s_p_ghost_ok       = rgb555(110, 114, 136);
    s_p_ghost_bad      = rgb555(122, 55, 78);
    s_p_drag_shadow    = rgb555(6, 9, 26);
}

// ---------------------------------------------------------------------------
// Text drawing (anti-aliased pre-rasterised atlas from font_atlas.c)
// ---------------------------------------------------------------------------
static int bb_text_width(int fid, const char *s)
{
    const BbFont *f = &bb_fonts[fid];
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        int c = *p;
        if (c < BB_FONT_FIRST || c > BB_FONT_LAST)
            c = '?';
        w += f->glyphs[c - BB_FONT_FIRST].advance;
    }
    return w;
}

static inline int bb_center_y(int fid, int top, int h)
{
    return top + (h - (int)bb_fonts[fid].line_height) / 2;
}

// Top screen: blend each glyph's 8-bit coverage mask into the 16bpp bitmap.
static void text_top_a(u16 *fb, const char *s, int x, int y, int fid,
                       u16 col, int align, int alpha32)
{
    if (alpha32 <= 0 || fid < 0 || fid > BB_FONT_LARGE)
        return;
    const BbFont *f = &bb_fonts[fid];
    if (align == 1)
        x -= bb_text_width(fid, s) / 2;
    else if (align == 2)
        x -= bb_text_width(fid, s);

    int pen = x;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        int c = *p;
        if (c < BB_FONT_FIRST || c > BB_FONT_LAST)
            c = '?';
        const BbGlyph *g = &f->glyphs[c - BB_FONT_FIRST];
        if (g->w && g->h) {
            const uint8_t *src = f->pixels + g->offset;
            int gx = pen + g->left;
            int gy = y + g->top;
            for (int row = 0; row < g->h; row++) {
                int yy = gy + row;
                if (yy < 0 || yy >= TOP_H)
                    continue;
                const uint8_t *srow = src + row * g->w;
                for (int colm = 0; colm < g->w; colm++) {
                    int a = srow[colm];
                    if (!a)
                        continue;
                    int a32 = (a * alpha32 + 128) >> 8;
                    px16(fb, gx + colm, yy, col, a32);
                }
            }
        }
        pen += g->advance;
    }
}

static void text_top(u16 *fb, const char *s, int x, int y, int fid, u16 col, int align)
{
    text_top_a(fb, s, x, y, fid, col, align, 32);
}

static void text_top_shadow(u16 *fb, const char *s, int x, int y, int fid,
                            u16 col, u16 shadow, int align)
{
    text_top(fb, s, x + 1, y + 1, fid, shadow, align);
    text_top(fb, s, x, y, fid, col, align);
}

// Soft four-way halo + dark shadow, used by the launch screen's arcade text.
static void text_top_glow(u16 *fb, const char *s, int x, int y, int fid,
                          u16 col, u16 glow, u16 shadow, int align)
{
    int ga = alpha255_to_32(46);
    text_top_a(fb, s, x - 1, y, fid, glow, align, ga);
    text_top_a(fb, s, x + 1, y, fid, glow, align, ga);
    text_top_a(fb, s, x, y - 1, fid, glow, align, ga);
    text_top_a(fb, s, x, y + 1, fid, glow, align, ga);
    text_top(fb, s, x + 1, y + 1, fid, shadow, align);
    text_top(fb, s, x, y, fid, col, align);
}

// Bottom screen (16bpp): same anti-aliased glyph coverage blending
// as the top screen, so text is smooth instead of thresholded.
static void text_bot(u16 *fb, const char *s, int x, int y, int fid,
                     u16 color, int align)
{
    text_top_a(fb, s, x, y, fid, color, align, 32);
}

static void text_bot_shadow(u16 *fb, const char *s, int x, int y, int fid,
                            u16 col, u16 shadow, int align)
{
    text_top_shadow(fb, s, x, y, fid, col, shadow, align);
}

// Pick the largest font from a small candidate list that fits maxW.
static int fit_font(const char *s, int maxW, const int *candidates, int count)
{
    for (int i = 0; i < count; i++) {
        if (bb_text_width(candidates[i], s) <= maxW)
            return candidates[i];
    }
    return candidates[count - 1];
}

// ---------------------------------------------------------------------------
// Sine table and fixed-point easing
// ---------------------------------------------------------------------------
static fx_t s_sin[256];

static void sine_init(void)
{
    for (int i = 0; i < 256; i++) {
        double a = (double)i * 6.283185307179586 / 256.0;
        s_sin[i] = (fx_t)(sin(a) * 65536.0);
    }
    s_sin[0] = 0;
}

// phase is a Q16.16 turn: 65536 = 360 degrees.  Returns Q16.16 sine.
static inline fx_t sin_turns(fx_t phase)
{
    return s_sin[(phase >> 8) & 255];
}

static inline fx_t cos_turns(fx_t phase)
{
    return s_sin[((phase >> 8) + 64) & 255];
}

// sin(time * turnsPerSecond + offsetTurns)
static inline fx_t sin_clock(fx_t time, fx_t turnsPerSec, fx_t offsetTurns)
{
    fx_t t = fx_mul(time, turnsPerSec) + offsetTurns;
    return sin_turns(t);
}

static fx_t ease_out_back(fx_t t)
{
    t = FX_CLAMP01(t);
    const fx_t c1 = FX(1.70158f);
    const fx_t c3 = FX(2.70158f);
    fx_t u = t - FX_ONE;
    fx_t u2 = fx_mul(u, u);
    fx_t u3 = fx_mul(u2, u);
    return FX_ONE + fx_mul(c3, u3) + fx_mul(c1, u2);
}

static fx_t ease_out_quad(fx_t t)
{
    t = FX_CLAMP01(t);
    fx_t u = FX_ONE - t;
    return FX_ONE - fx_mul(u, u);
}

// ---------------------------------------------------------------------------
// Effects: particles, popups, screen shake
// ---------------------------------------------------------------------------
#define MAX_PARTICLES 160
#define MAX_POPUPS 16

typedef struct {
    fx_t x, y, vx, vy;
    fx_t t, dur, size;
    uint32_t col;
    uint8_t kind;       // 0 square, 1 circle
    uint8_t on;
} Particle;

typedef struct {
    char text[24];
    fx_t x, y, t, dur;
    int font;
    uint32_t col;
    uint8_t on;
} Popup;

static Particle s_part[MAX_PARTICLES];
static Popup s_pop[MAX_POPUPS];
static fx_t s_shake;
static int s_shakeX, s_shakeY;
static uint32_t s_fxRng = 0xC0FFEE11u;

static fx_t fx_rand01(void)
{
    uint32_t x = s_fxRng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_fxRng = x;
    return (fx_t)((x >> 16) & 0xFFFF);
}

void fx_burst(int x, int y, uint32_t rgb, int n)
{
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < MAX_PARTICLES; i++) {
            if (s_part[i].on)
                continue;
            Particle *p = &s_part[i];
            p->on = 1;
            p->x = FX_INT(x) + fx_mul(fx_rand01() - (FX_ONE / 2), FX(10));
            p->y = FX_INT(y) + fx_mul(fx_rand01() - (FX_ONE / 2), FX(10));
            fx_t ang = fx_rand01();                       // 0..1 turn
            fx_t spd = FX(40) + fx_mul(fx_rand01(), FX(130));
            p->vx = fx_mul(cos_turns(ang), spd);
            p->vy = fx_mul(sin_turns(ang), spd) - FX(60);
            p->t = 0;
            p->dur = FX(0.45f) + fx_mul(fx_rand01(), FX(0.40f));
            p->size = FX(2.0f) + fx_mul(fx_rand01(), FX(3.5f));
            p->col = rgb;
            p->kind = (fx_rand01() < (FX_ONE / 2)) ? 0 : 1;
            break;
        }
    }
}

void fx_popup(int x, int y, const char *text, uint32_t rgb, int scale)
{
    for (int i = 0; i < MAX_POPUPS; i++) {
        if (s_pop[i].on)
            continue;
        Popup *p = &s_pop[i];
        p->on = 1;
        snprintf(p->text, sizeof(p->text), "%s", text);
        p->x = FX_INT(x);
        p->y = FX_INT(y);
        p->t = 0;
        p->dur = FX(0.9f);
        p->font = (scale >= 2) ? BB_FONT_MEDIUM : BB_FONT_BODY;
        p->col = rgb;
        return;
    }
}

void fx_popups_clear(void)
{
    for (int i = 0; i < MAX_POPUPS; i++)
        s_pop[i].on = 0;
}

void fx_shake(int amt)
{
    fx_t a = FX_INT(amt);
    if (a > s_shake)
        s_shake = a;
}

void fx_reset(void)
{
    memset(s_part, 0, sizeof(s_part));
    memset(s_pop, 0, sizeof(s_pop));
    s_shake = 0;
    s_shakeX = s_shakeY = 0;
}

static void fx_tick(fx_t dt)
{
    for (int i = 0; i < MAX_PARTICLES; i++) {
        Particle *p = &s_part[i];
        if (!p->on)
            continue;
        p->t += dt;
        if (p->t >= p->dur) {
            p->on = 0;
            continue;
        }
        p->vy += fx_mul(FX(320), dt);
        p->x += fx_mul(p->vx, dt);
        p->y += fx_mul(p->vy, dt);
    }

    for (int i = 0; i < MAX_POPUPS; i++) {
        Popup *p = &s_pop[i];
        if (!p->on)
            continue;
        p->t += dt;
        p->y -= fx_mul(FX(30), dt);
        if (p->t >= p->dur)
            p->on = 0;
    }

    s_shake = fx_mul(s_shake, FX(0.86f));
    if (s_shake < FX(0.05f)) {
        s_shake = 0;
        s_shakeX = s_shakeY = 0;
    } else {
        fx_t r = (fx_rand01() - (FX_ONE / 2)) * 2;       // -1..1
        s_shakeX = fx_to_int(fx_mul(r, s_shake));
        r = (fx_rand01() - (FX_ONE / 2)) * 2;
        s_shakeY = fx_to_int(fx_mul(r, s_shake));
    }
}

// ---------------------------------------------------------------------------
// Background decor: slowly drifting ghost blocks behind the top-screen board
// ---------------------------------------------------------------------------
typedef struct {
    fx_t x, y, size, speed;
    int col;
    u16 color;
    int alpha32;
} Deco;

#define NUM_DECO 12
static Deco s_deco[NUM_DECO];

static void deco_init(void)
{
    for (int i = 0; i < NUM_DECO; i++) {
        Deco *d = &s_deco[i];
        d->x = fx_mul(fx_rand01(), FX_INT(TOP_W));
        d->y = fx_mul(fx_rand01(), FX_INT(TOP_H));
        d->size = FX(10) + fx_mul(fx_rand01(), FX(26));
        d->speed = FX(4) + fx_mul(fx_rand01(), FX(9));
        d->col = (int)(fx_rand01() % NUM_COLORS);
        d->alpha32 = 2 + (int)(fx_rand01() % 3);          // ~0.06..0.12
        int r, g, b;
        shade_rgb(d->col, 10, &r, &g, &b);
        d->color = rgb555(r, g, b);
    }
}

static void deco_update(fx_t dt)
{
    for (int i = 0; i < NUM_DECO; i++) {
        Deco *d = &s_deco[i];
        d->y -= fx_mul(d->speed, dt);
        if (d->y < -d->size) {
            d->y = FX_INT(TOP_H) + d->size;
            d->x = fx_mul(fx_rand01(), FX_INT(TOP_W));
        }
    }
}

// The play/pause template keeps the moving decor only on exposed background:
// the board frame and the three right-hand cards (opaque UI) occlude it, just
// as they did when decor was drawn beneath them in the original renderer.
// Keeping the decorated background in s_topTemplate means every dirty-region
// restore during play automatically brings back the current decor composite.
// Occluders follow the rounded outlines actually drawn into the template, not
// their bounding rectangles, so a block passing a rounded corner is clipped
// smoothly along the corner arc instead of leaving a rectangular cut-out.
static bool deco_round_rect_span(int y, int rx, int ry, int rw, int rh, int r,
                                 int *x0, int *x1)
{
    if (y < ry || y >= ry + rh)
        return false;
    if (r > rw / 2) r = rw / 2;
    if (r > rh / 2) r = rh / 2;
    int yy = y - ry;
    int inset = 0;
    if (yy < r)
        inset = round_inset(r, yy);
    else if (yy >= rh - r)
        inset = round_inset(r, rh - 1 - yy);
    *x0 = rx + inset;
    *x1 = rx + rw - inset;
    return *x0 < *x1;
}

static int deco_obstacle_spans(int y, int out[3][2])
{
    int n = 0;
    int x0, x1;
    // Board outer rounded frame (round_rect16 radius 8).
    if (deco_round_rect_span(y, BOARD_PX - 7, BOARD_PY - 7,
                             BOARD_SZ + 14, BOARD_SZ + 14, 8, &x0, &x1)) {
        out[n][0] = x0;
        out[n][1] = x1;
        n++;
    }
    // Right-hand cards (draw_card16 outer rounded rect radius 7).
    if (deco_round_rect_span(y, PANEL_X, PANEL_SCORE_Y, PANEL_W,
                             PANEL_SCORE_H, 7, &x0, &x1)) {
        out[n][0] = x0;
        out[n][1] = x1;
        n++;
    } else if (deco_round_rect_span(y, PANEL_X, PANEL_BEST_Y, PANEL_W,
                                    PANEL_BEST_H, 7, &x0, &x1)) {
        out[n][0] = x0;
        out[n][1] = x1;
        n++;
    } else if (deco_round_rect_span(y, PANEL_X, PANEL_COMBO_Y, PANEL_W,
                                    PANEL_COMBO_H, 7, &x0, &x1)) {
        out[n][0] = x0;
        out[n][1] = x1;
        n++;
    }
    return n;
}

static int deco_row_visible_spans(int y, int x0, int x1, int out[4][2])
{
    int obs[3][2];
    int n = deco_obstacle_spans(y, obs);
    int count = 0;
    int cur = x0;
    for (int k = 0; k < n && cur < x1; k++) {
        int sx0 = obs[k][0], sx1 = obs[k][1];
        if (sx1 <= cur)
            continue;
        if (sx0 >= x1)
            break;
        if (sx0 > cur) {
            out[count][0] = cur;
            out[count][1] = sx0 < x1 ? sx0 : x1;
            count++;
        }
        if (sx1 > cur)
            cur = sx1;
    }
    if (cur < x1) {
        out[count][0] = cur;
        out[count][1] = x1;
        count++;
    }
    return count;
}

// Alpha-blend one decor block clipped to rect [rx,rx+rw)x[ry,ry+rh) and,
// when clipUi is set, outside the opaque play-screen UI rectangles.
static void deco_blend_block(u16 *fb, const Deco *d, int x, int y, int s,
                             int rx, int ry, int rw, int rh, bool clipUi)
{
    int y0 = y > ry ? y : ry;
    int y1 = y + s < ry + rh ? y + s : ry + rh;
    int x0 = x > rx ? x : rx;
    int x1 = x + s < rx + rw ? x + s : rx + rw;
    if (y0 < 0) y0 = 0;
    if (x0 < 0) x0 = 0;
    if (y1 > TOP_H) y1 = TOP_H;
    if (x1 > TOP_W) x1 = TOP_W;
    if (x0 >= x1 || y0 >= y1)
        return;

    for (int yy = y0; yy < y1; yy++) {
        if (!clipUi) {
            hspan16(fb, x0, x1, yy, d->color, d->alpha32);
            continue;
        }
        int spans[4][2];
        int n = deco_row_visible_spans(yy, x0, x1, spans);
        for (int k = 0; k < n; k++)
            hspan16(fb, spans[k][0], spans[k][1], yy, d->color, d->alpha32);
    }
}

// Current decor positions in integer pixels are nearly always unchanged from
// frame to frame (blocks drift only 4..13 px/s).  Cache the positions baked
// into s_topTemplate so only the small rectangles of blocks that actually
// crossed a pixel boundary are recomposited from the clean base.
static int s_tplDecoX[NUM_DECO], s_tplDecoY[NUM_DECO], s_tplDecoS[NUM_DECO];
static bool s_tplDecoValid;

static void deco_tpl_recompute_rect(int rx, int ry, int rw, int rh)
{
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > TOP_W) rw = TOP_W - rx;
    if (ry + rh > TOP_H) rh = TOP_H - ry;
    if (rw <= 0 || rh <= 0)
        return;

    for (int yy = 0; yy < rh; yy++) {
        memcpy(s_topTemplate + (ry + yy) * TOP_STRIDE + rx,
               s_topBase + (ry + yy) * TOP_STRIDE + rx,
               (size_t)rw * sizeof(u16));
    }
    // Recomposite every block (at its current position) into the region so
    // overlapping ghost blocks keep the same back-to-front order.
    for (int i = 0; i < NUM_DECO; i++) {
        Deco *d = &s_deco[i];
        deco_blend_block(s_topTemplate, d, fx_to_int(d->x), fx_to_int(d->y),
                         fx_to_int(d->size), rx, ry, rw, rh, true);
    }
    // The template is read by DMA on full-screen refreshes, so write back the
    // touched cache lines.  CPU restores read through the cache normally.
    for (int yy = 0; yy < rh; yy++) {
        DC_FlushRange(s_topTemplate + (ry + yy) * TOP_STRIDE + rx,
                      (size_t)rw * sizeof(u16));
    }
}

static void deco_canvas_copy_visible(u16 *fb, int rx, int ry, int rw, int rh)
{
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > TOP_W) rw = TOP_W - rx;
    if (ry + rh > TOP_H) rh = TOP_H - ry;
    if (rw <= 0 || rh <= 0)
        return;

    for (int yy = ry; yy < ry + rh; yy++) {
        int spans[4][2];
        int n = deco_row_visible_spans(yy, rx, rx + rw, spans);
        for (int k = 0; k < n; k++) {
            int sx0 = spans[k][0];
            int len = spans[k][1] - sx0;
            memcpy(fb + yy * TOP_STRIDE + sx0,
                   s_topTemplate + yy * TOP_STRIDE + sx0,
                   (size_t)len * sizeof(u16));
        }
    }
}

// Bring s_topTemplate up to date with the decor positions and, for incremental
// play frames, copy the changed background pieces onto the live canvas.  Must
// run before any template restore/draw in draw_top().
static void deco_sync(u16 *fb, bool updateCanvas)
{
    int nx[NUM_DECO], ny[NUM_DECO], ns[NUM_DECO];
    bool changed[NUM_DECO];
    bool any = false;

    for (int i = 0; i < NUM_DECO; i++) {
        nx[i] = fx_to_int(s_deco[i].x);
        ny[i] = fx_to_int(s_deco[i].y);
        ns[i] = fx_to_int(s_deco[i].size);
        changed[i] = !s_tplDecoValid ||
                     nx[i] != s_tplDecoX[i] || ny[i] != s_tplDecoY[i] ||
                     ns[i] != s_tplDecoS[i];
        if (changed[i])
            any = true;
    }
    if (!any)
        return;

    if (!s_tplDecoValid) {
        // s_topTemplate starts as a copy of the clean base: composite all
        // blocks over it once.
        for (int i = 0; i < NUM_DECO; i++) {
            deco_blend_block(s_topTemplate, &s_deco[i], nx[i], ny[i], ns[i],
                             0, 0, TOP_W, TOP_H, true);
        }
        DC_FlushRange(s_topTemplate, sizeof(s_topTemplate));
        for (int i = 0; i < NUM_DECO; i++) {
            s_tplDecoX[i] = nx[i];
            s_tplDecoY[i] = ny[i];
            s_tplDecoS[i] = ns[i];
        }
        s_tplDecoValid = true;
        return;
    }

    // Recompute each moved block's old and new rectangles from the clean
    // base using all blocks at their new positions.
    for (int i = 0; i < NUM_DECO; i++) {
        if (!changed[i])
            continue;
        deco_tpl_recompute_rect(s_tplDecoX[i], s_tplDecoY[i],
                                s_tplDecoS[i], s_tplDecoS[i]);
        deco_tpl_recompute_rect(nx[i], ny[i], ns[i], ns[i]);
    }

    if (updateCanvas && fb != NULL) {
        for (int i = 0; i < NUM_DECO; i++) {
            if (!changed[i])
                continue;
            deco_canvas_copy_visible(fb, s_tplDecoX[i], s_tplDecoY[i],
                                     s_tplDecoS[i], s_tplDecoS[i]);
            deco_canvas_copy_visible(fb, nx[i], ny[i], ns[i], ns[i]);
        }
    }

    for (int i = 0; i < NUM_DECO; i++) {
        s_tplDecoX[i] = nx[i];
        s_tplDecoY[i] = ny[i];
        s_tplDecoS[i] = ns[i];
    }
}

static void deco_draw_title(u16 *fb)
{
    // On the launch screen nothing covers the backdrop, so all decor is drawn
    // unclipped at full background position behind the title text.
    for (int i = 0; i < NUM_DECO; i++) {
        Deco *d = &s_deco[i];
        fill_rect16(fb, fx_to_int(d->x), fx_to_int(d->y),
                    fx_to_int(d->size), fx_to_int(d->size),
                    d->color, d->alpha32);
    }
}

// ---------------------------------------------------------------------------
// Block rendering
// ---------------------------------------------------------------------------
// Q16 reciprocals for the small face-row counts (1..16) used by the block
// gradient.  Avoids a software integer division on every face row.
static const uint32_t s_recip16[17] = {
    0, 65536, 32768, 21845, 16384, 13107, 10922, 9362, 8192,
    7281, 6553, 5957, 5461, 5041, 4681, 4369, 4096
};

static void draw_block16(u16 *fb, int x, int y, int size, int col,
                         int alpha255, fx_t scale)
{
    if (size <= 0 || alpha255 <= 0)
        return;
    int s = (int)(((int64_t)size * scale) >> 16);
    if (s < 2)
        return;
    int x0 = x + (size - s) / 2;
    int y0 = y + (size - s) / 2;

    int margin = (s >= 8) ? 1 : 0;
    x0 += margin;
    y0 += margin;
    s -= margin * 2;
    if (s < 2)
        return;

    int b = s / 5;
    if (b < 1) b = 1;
    if (b > 3) b = 3;

    int tr, tg, tb, lr, lg, lb, rr, rg, rb, br, bg, bb, hr, hg, hb, fr, fg, fb_;
    shade_rgb(col, 42, &tr, &tg, &tb);
    shade_rgb(col, 16, &lr, &lg, &lb);
    shade_rgb(col, -28, &rr, &rg, &rb);
    shade_rgb(col, -42, &br, &bg, &bb);
    shade_rgb(col, 14, &hr, &hg, &hb);
    shade_rgb(col, 0, &fr, &fg, &fb_);

    u16 c_top = rgb555(tr, tg, tb);
    u16 c_left = rgb555(lr, lg, lb);
    u16 c_right = rgb555(rr, rg, rb);
    u16 c_bottom = rgb555(br, bg, bb);
    int a32 = alpha255_to_32(alpha255);
    int faceRows = s - 2 * b;
    int denom = (faceRows > 1) ? (faceRows - 1) : 1;
    int inv = s_recip16[denom <= 16 ? denom : 16];
    int dfr = fr - hr, dfg = fg - hg, dfb = fb_ - hb;

    for (int row = 0; row < s; row++) {
        int yy = y0 + row;
        if (row < b) {
            hspan16(fb, x0, x0 + s, yy, c_top, a32);
        } else if (row >= s - b) {
            hspan16(fb, x0, x0 + s, yy, c_bottom, a32);
        } else {
            // Face gradient, darker toward the bottom.  t is k/denom in Q16.
            int k = row - b;
            int t = k * inv;
            u16 c_face = rgb555(hr + ((dfr * t) >> 16),
                                hg + ((dfg * t) >> 16),
                                hb + ((dfb * t) >> 16));
            hspan16(fb, x0, x0 + s, yy, c_face, a32);
            hspan16(fb, x0, x0 + b, yy, c_left, a32);
            hspan16(fb, x0 + s - b, x0 + s, yy, c_right, a32);
        }
    }
}

// Same shaded block as draw_block16(), but for a translucent preview over a
// known uniform background: each shade colour is blended once and then drawn
// with fast opaque spans instead of alpha-blending every pixel.
static void draw_block16_faded(u16 *fb, int x, int y, int size, int col,
                               int alpha255, fx_t scale, u16 bg)
{
    if (size <= 0 || alpha255 <= 0)
        return;
    int s = (int)(((int64_t)size * scale) >> 16);
    if (s < 2)
        return;
    int x0 = x + (size - s) / 2;
    int y0 = y + (size - s) / 2;
    int margin = (s >= 8) ? 1 : 0;
    x0 += margin;
    y0 += margin;
    s -= margin * 2;
    if (s < 2)
        return;

    int b = s / 5;
    if (b < 1) b = 1;
    if (b > 3) b = 3;

    int tr, tg, tb, lr, lg, lb, rr, rg, rb, br, bg_, bb, hr, hg, hb, fr, fg, fb_;
    shade_rgb(col, 42, &tr, &tg, &tb);
    shade_rgb(col, 16, &lr, &lg, &lb);
    shade_rgb(col, -28, &rr, &rg, &rb);
    shade_rgb(col, -42, &br, &bg_, &bb);
    shade_rgb(col, 14, &hr, &hg, &hb);
    shade_rgb(col, 0, &fr, &fg, &fb_);

    int a32 = alpha255_to_32(alpha255);
    u16 c_top = blend555_col(bg, rgb555(tr, tg, tb), a32);
    u16 c_left = blend555_col(bg, rgb555(lr, lg, lb), a32);
    u16 c_right = blend555_col(bg, rgb555(rr, rg, rb), a32);
    u16 c_bottom = blend555_col(bg, rgb555(br, bg_, bb), a32);
    int faceRows = s - 2 * b;
    int denom = (faceRows > 1) ? (faceRows - 1) : 1;
    int inv = s_recip16[denom <= 16 ? denom : 16];
    int dfr = fr - hr, dfg = fg - hg, dfb = fb_ - hb;

    for (int row = 0; row < s; row++) {
        int yy = y0 + row;
        if (row < b) {
            hspan16(fb, x0, x0 + s, yy, c_top, 32);
        } else if (row >= s - b) {
            hspan16(fb, x0, x0 + s, yy, c_bottom, 32);
        } else {
            int k = row - b;
            int t = k * inv;
            u16 face = rgb555(hr + ((dfr * t) >> 16),
                              hg + ((dfg * t) >> 16),
                              hb + ((dfb * t) >> 16));
            hspan16(fb, x0, x0 + s, yy, blend555_col(bg, face, a32), 32);
            hspan16(fb, x0, x0 + b, yy, c_left, 32);
            hspan16(fb, x0 + s - b, x0 + s, yy, c_right, 32);
        }
    }
}

static void draw_shape16_faded(u16 *fb, const Shape *sh, int px, int py,
                               int cell, int alpha255, fx_t scale, u16 bg)
{
    for (int i = 0; i < sh->n; i++) {
        draw_block16_faded(fb, px + sh->cx[i] * cell, py + sh->cy[i] * cell,
                           cell, sh->color, alpha255, scale, bg);
    }
}

static void draw_shape16(u16 *fb, const Shape *sh, int px, int py, int cell,
                         int alpha255, fx_t scale)
{
    for (int i = 0; i < sh->n; i++) {
        draw_block16(fb, px + sh->cx[i] * cell, py + sh->cy[i] * cell,
                     cell, sh->color, alpha255, scale);
    }
}

// ---------------------------------------------------------------------------
// Button drawing (bottom screen, 16bpp; uses the shared 16bpp primitives)
// ---------------------------------------------------------------------------
static void draw_button16(u16 *fb, int x, int y, int w, int h, const char *label,
                          const char *hint, bool hot)
{
    round_rect16(fb, x, y, w, h, 7, s_p_tray_outer, 32);
    round_rect16(fb, x + 2, y + 2, w - 4, h - 4, 6,
                 hot ? s_p_tray_sel_outer : s_p_tray_inner, 32);
    // Centre the label in the space left of the hint so wide labels never
    // collide with multi-letter hints.
    int label_l = x + 6;
    int label_r = x + w - 6;
    if (hint) {
        int hw = bb_text_width(BB_FONT_SMALL, hint);
        label_r = x + w - 9 - hw - 8;
    }
    int tx = (label_l + label_r) / 2;
    int ty = bb_center_y(BB_FONT_BODY, y, h);
    text_bot_shadow(fb, label, tx, ty, BB_FONT_BODY,
                    s_p_button_txt, s_p_shadow, 1);
    if (hint)
        text_bot(fb, hint, x + w - 9, bb_center_y(BB_FONT_SMALL, y, h),
                 BB_FONT_SMALL, s_p_button_hint, 2);
}

// ---------------------------------------------------------------------------
// Static top-screen template: gradient, title, right-hand cards and labels
// ---------------------------------------------------------------------------
static void draw_card16(u16 *fb, int x, int y, int w, int h)
{
    round_rect16(fb, x, y, w, h, 7, rgb555(38, 50, 112), 32);
    round_rect16(fb, x + 1, y + 1, w - 2, h - 2, 6, rgb555(14, 19, 50), 32);
    // subtle top inner highlight
    hspan16(fb, x + 6, x + w - 6, y + 2, rgb555(34, 44, 92), 32);
}

static void top_template_init(void)
{
    // Vertical gradient (16,22,58) -> (24,32,82).
    for (int y = 0; y < TOP_H; y++) {
        int t = (y * 255) / (TOP_H - 1);
        u16 c = rgb555(mix_ch(16, 24, t), mix_ch(22, 32, t), mix_ch(58, 82, t));
        hspan16(s_topBase, 0, TOP_W, y, c, 32);
    }

    // Right-hand panel cards (score, best, combo only).
    draw_card16(s_topBase, PANEL_X, PANEL_SCORE_Y, PANEL_W, PANEL_SCORE_H);
    draw_card16(s_topBase, PANEL_X, PANEL_BEST_Y,  PANEL_W, PANEL_BEST_H);
    draw_card16(s_topBase, PANEL_X, PANEL_COMBO_Y, PANEL_W, PANEL_COMBO_H);

    const int pcx = PANEL_X + PANEL_W / 2;
    u16 labelCol = rgb555(140, 156, 220);
    text_top(s_topBase, "SCORE", pcx, PANEL_SCORE_Y + 6, BB_FONT_SMALL, labelCol, 1);
    text_top(s_topBase, "BEST",  pcx, PANEL_BEST_Y + 5,  BB_FONT_SMALL, labelCol, 1);
    text_top(s_topBase, "COMBO", pcx, PANEL_COMBO_Y + 5, BB_FONT_SMALL, labelCol, 1);

    // Normal zero-danger board frame and empty cells.  The slowly drifting
    // background decor is NOT baked here: deco_sync() composites it onto
    // s_topTemplate at the current positions (and refreshes only changed
    // rectangles) so the ghost blocks keep drifting.
    round_rect16(s_topBase, BOARD_PX - 7, BOARD_PY - 7,
                 BOARD_SZ + 14, BOARD_SZ + 14, 8, rgb555(30, 40, 96), 32);
    round_rect16(s_topBase, BOARD_PX - 4, BOARD_PY - 4,
                 BOARD_SZ + 8, BOARD_SZ + 8, 6, rgb555(10, 14, 38), 32);
    u16 emptyCell = rgb555(20, 27, 62);
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            fill_rect16(s_topBase, BOARD_PX + x * CELL + 1,
                        BOARD_PY + y * CELL + 1, CELL - 2, CELL - 2,
                        emptyCell, 32);
        }
    }

    memcpy(s_topTemplate, s_topBase, sizeof(s_topTemplate));
}

static void bot_template_init(void)
{
    // Smooth 16bpp vertical gradient (same dark navy endpoints as the old
    // 16-band 8bpp background, now without banding).
    for (int y = 0; y < BOT_H; y++) {
        int t = (y * 255) / (BOT_H - 1);
        u16 c = rgb555(mix_ch(11, 18, t), mix_ch(15, 25, t),
                       mix_ch(40, 64, t));
        hspan16(s_botTemplate, 0, BOT_W, y, c, 32);
    }

    // Bake the unselected tray slots and the normal zero-danger aim grid
    // (frame + 64 empty cells) into the template.  The incremental play
    // renderer only redraws these when a slot is selected or danger is active.
    round_rect16(s_botTemplate, AIM_X - 5, AIM_Y - 5, AIM_SZ + 10,
                 AIM_SZ + 10, 6, rgb555(26, 35, 86), 32);
    round_rect16(s_botTemplate, AIM_X - 2, AIM_Y - 2, AIM_SZ + 4,
                 AIM_SZ + 4, 4, s_p_frame_inner, 32);
    u16 emptyAim = rgb555(19, 26, 60);
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            fill_rect16(s_botTemplate, AIM_X + x * AIM_CELL + 1,
                        AIM_Y + y * AIM_CELL + 1, AIM_CELL - 2, AIM_CELL - 2,
                        emptyAim, 32);
        }
    }

    for (int i = 0; i < NUM_SLOTS; i++) {
        int ox, oy;
        slot_center(i, &ox, &oy);
        round_rect16(s_botTemplate, ox - SLOT_W / 2 + 4, TRAY_Y, SLOT_W - 8,
                     BOT_H - TRAY_Y - 4, 7, s_p_tray_outer, 32);
        round_rect16(s_botTemplate, ox - SLOT_W / 2 + 6, TRAY_Y + 2,
                     SLOT_W - 12, BOT_H - TRAY_Y - 8, 6, s_p_tray_inner, 32);
    }
}

// ---------------------------------------------------------------------------
// Top-screen frame rendering
// ---------------------------------------------------------------------------
static uint8_t s_prevRows[BOARD_H], s_prevCols[BOARD_W];
static int s_prevLines;

static void top_draw_particles(u16 *fb)
{
    for (int i = 0; i < MAX_PARTICLES; i++) {
        Particle *p = &s_part[i];
        if (!p->on)
            continue;
        // k goes 1 -> 0 as the particle ages.
        fx_t k = FX_ONE - (fx_t)(((int64_t)p->t << 16) / p->dur);
        int a32 = alpha255_to_32(fx_mul(FX_INT(255), k));
        u16 col = rgb555_c(p->col);
        int x = fx_to_int(p->x);
        int y = fx_to_int(p->y);
        int sz = fx_to_int(p->size);
        if (p->kind == 0) {
            int hs = (sz + 1) / 2;
            fill_rect16(fb, x - hs, y - hs, sz, sz, col, a32);
        } else {
            int rad = (fx_to_int(p->size * 6) + 5) / 10;  // size * 0.6
            if (rad < 1) rad = 1;
            fill_circle16(fb, x, y, rad, col, a32);
        }
    }
}

static void top_draw_popups(u16 *fb, const App *a)
{
    if (!a->popupsOn)
        return;
    for (int i = 0; i < MAX_POPUPS; i++) {
        Popup *p = &s_pop[i];
        if (!p->on)
            continue;
        fx_t k = (fx_t)(((int64_t)p->t << 16) / p->dur);
        int alpha = 255 - (int)(((int64_t)255 * k * k) >> 32);
        u16 col = rgb555_c(p->col);
        int x = fx_to_int(p->x);
        int y = fx_to_int(p->y);
        text_top_a(fb, p->text, x + 1, y + 1, p->font, rgb555(8, 10, 30), 1,
                   alpha255_to_32(alpha));
        text_top_a(fb, p->text, x, y, p->font, col, 1, alpha255_to_32(alpha));
    }
}

// Line-clear praise / combo banner text (toggled with the popups setting).
static void top_draw_praise(u16 *fb, App *a)
{
    if (!a->popupsOn || a->praise.dur <= 0 || a->praise.t >= a->praise.dur)
        return;
    fx_t t = a->praise.t;
    fx_t dur = a->praise.dur;
    fx_t in = ease_out_back((fx_t)(((int64_t)t << 16) / FX(0.22f)));
    int alpha = 255;
    if (t > dur - FX(0.30f)) {
        fx_t rem = dur - t;
        alpha = fx_to_int((fx_t)(((int64_t)rem << 16) / FX(0.30f)) * 255);
        alpha = clamp_i(alpha, 0, 255);
    }
    if (alpha <= 0 || in < 0)
        return;
    int yoff = (in < FX_ONE) ? fx_to_int((FX_ONE - in) * 8) : 0;
    int cx = TOP_W / 2;
    u16 col = rgb555_c(a->praise.col);
    text_top_a(fb, a->praise.main, cx + 2, 68 + yoff + 2, BB_FONT_LARGE,
               rgb555(8, 10, 30), 1, alpha255_to_32(alpha));
    text_top_a(fb, a->praise.main, cx, 68 + yoff, BB_FONT_LARGE, col, 1,
               alpha255_to_32(alpha));
    if (a->praise.sub[0]) {
        text_top_a(fb, a->praise.sub, cx + 1, 104 + yoff + 1, BB_FONT_BODY,
                   rgb555(8, 10, 30), 1, alpha255_to_32(alpha));
        text_top_a(fb, a->praise.sub, cx, 104 + yoff, BB_FONT_BODY,
                   rgb555(255, 236, 160), 1, alpha255_to_32(alpha));
    }
}

// Ghost piece, line-completion glow, rejection marks and clearing cells.
// Shared by the full board draw and the incremental play renderer.
static void top_draw_ghost_dying(App *a, u16 *fb, int bx, int by, u16 emptyCell)
{
    if (a->ghost.show && a->state == ST_PLAY) {
        const Shape *sh = &g_shapes[a->ghost.shapeIdx];
        if (a->ghost.inBounds) {
            if (a->ghost.valid) {
                if (s_prevLines > 0) {
                    fx_t pulseA = FX(0.16f) + fx_mul(FX(0.10f),
                                   sin_clock(a->time, FX(1.432f), 0));
                    int a32 = alpha255_to_32(fx_to_int(pulseA * 255));
                    for (int y = 0; y < BOARD_H; y++) {
                        if (s_prevRows[y])
                            fill_rect16(fb, bx, by + y * CELL, BOARD_SZ, CELL,
                                        rgb555(255, 255, 255), a32);
                    }
                    for (int x = 0; x < BOARD_W; x++) {
                        if (s_prevCols[x])
                            fill_rect16(fb, bx + x * CELL, by, CELL, BOARD_SZ,
                                        rgb555(255, 255, 255), a32);
                    }
                }
                // Preview ghost is always over empty cells, so pre-blend its
                // shades with emptyCell once and draw fast opaque spans.
                draw_shape16_faded(fb, sh, bx + a->ghost.gx * CELL,
                                   by + a->ghost.gy * CELL, CELL, 140,
                                   FX_ONE, emptyCell);
                u16 ghostHi = blend555_col(emptyCell, rgb555(255, 255, 255),
                                          alpha255_to_32(110));
                for (int i = 0; i < sh->n; i++) {
                    int cx = bx + (a->ghost.gx + sh->cx[i]) * CELL;
                    int cy = by + (a->ghost.gy + sh->cy[i]) * CELL;
                    fill_rect16(fb, cx + 1, cy + 1, CELL - 2, 2,
                                ghostHi, 32);
                }
            } else {
                u16 badCell = blend555_col(emptyCell, rgb555(244, 74, 74),
                                           alpha255_to_32(92));
                for (int i = 0; i < sh->n; i++) {
                    int gx = a->ghost.gx + sh->cx[i];
                    int gy = a->ghost.gy + sh->cy[i];
                    if (gx >= 0 && gx < BOARD_W && gy >= 0 && gy < BOARD_H) {
                        fill_rect16(fb, bx + gx * CELL + 1, by + gy * CELL + 1,
                                    CELL - 2, CELL - 2, badCell, 32);
                    }
                }
            }
        } else {
            // Floating free-form while aiming off-grid (kept inside the
            // screen so it remains visible while being lifted).  Pre-blend
            // over the dark backdrop so no per-pixel alpha blend is needed.
            draw_shape16_faded(fb, sh, a->ghost.floatX, a->ghost.floatY, CELL,
                               102, FX(0.95f), rgb555(16, 22, 58));
        }
    }

    // Clearing cells, staggered and then shrinking away.
    for (int i = 0; i < a->numDying; i++) {
        DyingCell *d = &a->dying[i];
        int cx = bx + d->gx * CELL;
        int cy = by + d->gy * CELL;
        if (d->t <= 0) {
            draw_block16(fb, cx, cy, CELL, d->col, 255, FX_ONE);
        } else if (d->t < FX(0.3f)) {
            draw_block16(fb, cx, cy, CELL, d->col, 255, FX(1.06f));
            int flash = (int)(((int64_t)d->t * 230) / FX(0.3f));
            fill_rect16(fb, cx, cy, CELL, CELL, rgb555(255, 255, 255),
                        alpha255_to_32(flash));
        } else {
            fx_t k = (d->t - FX(0.3f)) / FX(0.7f);
            k = FX_CLAMP01(k);
            int alpha = 255 - fx_to_int(k * 255);
            fx_t sc = FX_ONE - fx_mul(k, FX(0.9f));
            draw_block16(fb, cx, cy, CELL, d->col, alpha, sc);
        }
    }
}

static void top_draw_board(App *a, u16 *fb)
{
    int sx = s_shakeX, sy = s_shakeY;
    int bx = BOARD_PX + sx;
    int by = BOARD_PY + sy;

    fx_t dg = a->danger;
    fx_t pulse = FX(0.55f) + fx_mul(FX(0.45f), sin_clock(a->time, FX(0.875f), 0));
    fx_t heat = fx_mul(dg, pulse);
    int heatI = clamp_i(fx_to_int(heat * 100), 0, 100);

    int dgi = fx_to_int(dg * 100);
    u16 emptyCell = rgb555(mix_ch(20, 46, dgi * 255 / 100),
                           mix_ch(27, 22, dgi * 255 / 100),
                           mix_ch(62, 42, dgi * 255 / 100));

    // Normal play uses the board frame/empty cells already baked into
    // s_topTemplate: no frame redraw or 64 cell fills needed.  Danger heat or
    // screen shake switches to the full dynamic board draw below.
    bool boardStatic = (dg == 0 && sx == 0 && sy == 0);
    if (!boardStatic) {
        // Danger halo: a few hollow rounded rings rather than a filled glow,
        // so crowded boards stay cheap to draw.
        if (dg > FX(0.02f)) {
            for (int i = 3; i >= 1; i--) {
                int pad = 7 + i * 4;
                // heat (Q16 0..1) * FX(44/i) is a Q32 product; shift 32 to get
                // the 0..44 alpha value instead of saturating to opaque red.
                int a = clamp_i((int)(((int64_t)heat * FX(44.0f / (float)i)) >> 32), 0, 255);
                u16 ringCol = rgb555(235, 60, 80);
                fill_rect16(fb, bx - pad, by - pad, BOARD_SZ + pad * 2, 4,
                            ringCol, alpha255_to_32(a));
                fill_rect16(fb, bx - pad, by + BOARD_SZ + pad - 4,
                            BOARD_SZ + pad * 2, 4, ringCol, alpha255_to_32(a));
                fill_rect16(fb, bx - pad, by - pad + 4, 4,
                            BOARD_SZ + pad * 2 - 8, ringCol, alpha255_to_32(a));
                fill_rect16(fb, bx + BOARD_SZ + pad - 4, by - pad + 4, 4,
                            BOARD_SZ + pad * 2 - 8, ringCol, alpha255_to_32(a));
            }
        }

        // Board frame heats toward red as the board fills up.
        int fr = mix_ch(30, 188, heatI * 255 / 100);
        int fg = mix_ch(40, 34, heatI * 255 / 100);
        int fb_ = mix_ch(96, 52, heatI * 255 / 100);
        round_rect16(fb, bx - 7, by - 7, BOARD_SZ + 14, BOARD_SZ + 14, 8,
                     rgb555(fr, fg, fb_), 32);
        round_rect16(fb, bx - 4, by - 4, BOARD_SZ + 8, BOARD_SZ + 8, 6,
                     rgb555(10, 14, 38), 32);

        // Empty cells form the floor of the tray.
        for (int y = 0; y < BOARD_H; y++) {
            for (int x = 0; x < BOARD_W; x++) {
                if (a->g.board[y][x] < 0)
                    fill_rect16(fb, bx + x * CELL + 1, by + y * CELL + 1,
                                CELL - 2, CELL - 2, emptyCell, 32);
            }
        }
    }

    // Settled blocks.
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            int c = a->g.board[y][x];
            if (c < 0)
                continue;
            int cx = bx + x * CELL;
            int cy = by + y * CELL;
            fx_t pop = a->placeAnim[y][x];
            fx_t scale = FX_ONE;
            if (pop > 0) {
                // 1 + 0.22 * sin(pi * pop)
                fx_t sn = sin_turns(fx_mul(pop, FX(0.5f)));
                scale = FX_ONE + fx_mul(FX(0.22f), sn);
            }
            fx_t grey = 0;
            if (a->state == ST_OVER) {
                grey = fx_mul(a->overT, FX(2.2f)) - FX(0.09f) * (fx_t)(x + y);
                grey = FX_CLAMP01(grey);
            }
            if (grey < FX_ONE) {
                draw_block16(fb, cx, cy, CELL, c, 255, pop > 0 ? scale : FX_ONE);
                if (grey > 0)
                    fill_rect16(fb, cx + 1, cy + 1, CELL - 2, CELL - 2,
                                rgb555(40, 46, 80),
                                alpha255_to_32(fx_to_int(grey * 235)));
            } else {
                fill_rect16(fb, cx + 1, cy + 1, CELL - 2, CELL - 2,
                            rgb555(40, 46, 80), alpha255_to_32(235));
            }
            if (pop > FX(0.6f)) {
                int flash = clamp_i(fx_to_int(fx_mul(pop - FX(0.6f), FX(2.5f)) * 130),
                                    0, 255);
                fill_rect16(fb, cx + 1, cy + 1, CELL - 2, CELL - 2,
                            rgb555(255, 255, 255), alpha255_to_32(flash));
            }
        }
    }

    top_draw_ghost_dying(a, fb, bx, by, emptyCell);
}

// Score/BEST value fonts: 16 px normally, 15 px once the number reaches 10k
// (one pixel smaller), with 12 px as the overflow fallback for very long
// numbers so they still fit inside the card.
static int hud_value_font(uint32_t value, const char *txt)
{
    static const int normalFonts[] = { BB_FONT_BODY, BB_FONT_SMALL };
    static const int bigFonts[] = { BB_FONT_VALUE15, BB_FONT_SMALL };
    if (value >= 10000u)
        return fit_font(txt, PANEL_W - 10, bigFonts, 2);
    return fit_font(txt, PANEL_W - 10, normalFonts, 2);
}

// Keep the numeric baseline aligned with the 16 px font: the smaller fonts
// are nudged down by the amount their line height shrank.
static int hud_value_y_offset(int font, int bodyOffset)
{
    if (font == BB_FONT_VALUE15)
        return bodyOffset + 1;
    if (font == BB_FONT_SMALL)
        return bodyOffset + 2;
    return bodyOffset;
}

static void top_draw_hud(App *a, u16 *fb)
{
    char tmp[32];
    const int pcx = PANEL_X + PANEL_W / 2;
    u16 shadow = rgb555(8, 10, 30);
    u16 white = rgb555(255, 255, 255);
    u16 muted = rgb555(140, 156, 220);
    u16 yellow = rgb555(250, 214, 92);

    // Score ticker.  The score card is 4 px taller than the best card, so
    // its value sits 4 px lower to keep the same centred bottom spacing.
    snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)a->scoreDisp);
    int vf = hud_value_font(a->scoreDisp, tmp);
    int sy = PANEL_SCORE_Y + hud_value_y_offset(vf, 22);
    text_top_shadow(fb, tmp, pcx, sy, vf, white, shadow, 1);

    // Best score.  It pulses gold while a new best is being celebrated.
    // Nudge it slightly down from the original position, 2 px above score.
    snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)a->g.best);
    vf = hud_value_font(a->g.best, tmp);
    sy = PANEL_BEST_Y + hud_value_y_offset(vf, 20);
    u16 bestCol = yellow;
    if (a->newBest) {
        fx_t p = sin_clock(a->time, FX(1.592f), 0);       // sin(time*10)
        int r, g, b;
        shade_rgb(COL_YELLOW, 20 + fx_to_int(p * 20), &r, &g, &b);
        bestCol = rgb555(r, g, b);
    }
    text_top_shadow(fb, tmp, pcx, sy, vf, bestCol, shadow, 1);

    // Combo, always visible so the player can see the counter even at x0.
    bool comboHot = (a->g.combo >= 2 && a->state != ST_OVER);
    if (a->g.combo > 0)
        snprintf(tmp, sizeof(tmp), "x%d", a->g.combo);
    else
        snprintf(tmp, sizeof(tmp), "x0");
    u16 comboCol = muted;
    if (comboHot) {
        fx_t p = sin_clock(a->time, FX(1.114f), 0);       // sin(time*7)
        fx_t pulse = FX_ONE + fx_mul(FX(0.12f), p) + fx_mul(FX(0.25f), a->comboPulse);
        int r = 255;
        int g = clamp_i(190 - (a->g.combo > 6 ? 6 : a->g.combo) * 18, 0, 255);
        int b = 60;
        r = clamp_i((int)(((int64_t)r * pulse) >> 16), 0, 255);
        g = clamp_i((int)(((int64_t)g * pulse) >> 16), 0, 255);
        b = clamp_i((int)(((int64_t)b * pulse) >> 16), 0, 255);
        comboCol = rgb555(r, g, b);
    } else if (a->g.combo >= 2) {
        comboCol = rgb555(140, 156, 220);
    }
    text_top_shadow(fb, tmp, pcx, PANEL_COMBO_Y + 20, BB_FONT_BODY, comboCol, shadow, 1);
}

// ---------------------------------------------------------------------------
// Launch-screen pixel logo (prototype arcade treatment)
// Each glyph is a chunky 6x10 bitmap with rounded 2-cell strokes; every cell
// becomes a 3 px colour-gradient block with a dark outline and a soft colour
// glow behind it.
// ---------------------------------------------------------------------------
static const uint8_t s_titleLogoBits[10][10] = {
    { 0x1E, 0x3F, 0x33, 0x33, 0x3E, 0x3E, 0x33, 0x33, 0x3F, 0x1E }, // B
    { 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3F, 0x1E }, // L
    { 0x1E, 0x3F, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3F, 0x1E }, // O
    { 0x1E, 0x3F, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3F, 0x1E }, // C
    { 0x33, 0x36, 0x3C, 0x3C, 0x38, 0x38, 0x3C, 0x3C, 0x36, 0x33 }, // K
    { 0x1E, 0x3F, 0x33, 0x33, 0x3E, 0x3E, 0x33, 0x33, 0x3F, 0x1E }, // B
    { 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3F, 0x1E }, // L
    { 0x1E, 0x3F, 0x33, 0x33, 0x3F, 0x3F, 0x33, 0x33, 0x33, 0x33 }, // A
    { 0x1E, 0x3F, 0x30, 0x30, 0x3E, 0x1F, 0x03, 0x03, 0x3F, 0x1E }, // S
    { 0x1E, 0x3F, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C }, // T
};

static const uint8_t s_titleLogoHi[10][3] = {
    { 255, 224, 82 }, { 255, 226, 86 }, { 130, 255, 112 },
    {  96, 246, 255 }, {  90, 198, 255 }, { 226, 130, 255 },
    { 255, 124, 206 }, { 255, 118, 88 }, { 255, 204, 72 },
    { 255, 238, 88 },
};

static const uint8_t s_titleLogoLo[10][3] = {
    { 255, 128, 20 }, { 255, 158, 28 }, {  28, 190, 86 },
    {  22, 158, 236 }, {  26, 104, 242 }, { 138, 72, 238 },
    { 240, 50, 126 }, { 236, 38, 62 }, { 255, 96, 24 },
    { 255, 184, 28 },
};

static void top_draw_title_logo(u16 *fb, fx_t time)
{
    enum { LOGO_CELL = 3, LOGO_GAP = 4, WORD_GAP = 16,
           GLYPH_W = 18, GLYPH_H = 30 };
    const int wordW = 5 * GLYPH_W + 4 * LOGO_GAP;
    const int totalW = wordW * 2 + WORD_GAP;
    const int x0 = (TOP_W - totalW) / 2;
    const int y0 = 22;

    fx_t pulse = FX(0.5f) + fx_mul(FX(0.5f), sin_clock(time, FX(0.35f), 0));
    int glowA = 1 + fx_to_int(pulse * 2);       // 1..3, gentle breathing halo
    u16 outline = rgb555(3, 5, 18);

    // Soft glow pass.
    for (int i = 0; i < 10; i++) {
        int lx = (i < 5) ? x0 + i * (GLYPH_W + LOGO_GAP)
                         : x0 + wordW + WORD_GAP +
                           (i - 5) * (GLYPH_W + LOGO_GAP);
        int gr = (s_titleLogoHi[i][0] + s_titleLogoLo[i][0]) / 2;
        int gg = (s_titleLogoHi[i][1] + s_titleLogoLo[i][1]) / 2;
        int gb = (s_titleLogoHi[i][2] + s_titleLogoLo[i][2]) / 2;
        u16 glowCol = rgb555(gr, gg, gb);
        for (int r = 0; r < 10; r++) {
            uint8_t bits = s_titleLogoBits[i][r];
            for (int c = 0; c < 6; c++) {
                if (!(bits & (1 << (5 - c))))
                    continue;
                fill_rect16(fb, lx + c * LOGO_CELL - 2,
                            y0 + r * LOGO_CELL - 2,
                            LOGO_CELL + 4, LOGO_CELL + 4, glowCol, glowA);
            }
        }
    }

    // Dark outline pass around the union of each letter's cells.
    for (int i = 0; i < 10; i++) {
        int lx = (i < 5) ? x0 + i * (GLYPH_W + LOGO_GAP)
                         : x0 + wordW + WORD_GAP +
                           (i - 5) * (GLYPH_W + LOGO_GAP);
        for (int r = 0; r < 10; r++) {
            uint8_t bits = s_titleLogoBits[i][r];
            for (int c = 0; c < 6; c++) {
                if (!(bits & (1 << (5 - c))))
                    continue;
                fill_rect16(fb, lx + c * LOGO_CELL - 1,
                            y0 + r * LOGO_CELL - 1,
                            LOGO_CELL + 2, LOGO_CELL + 2, outline, 32);
            }
        }
    }

    // Colour-gradient faces, merging horizontal runs to keep spans wide.
    for (int i = 0; i < 10; i++) {
        int lx = (i < 5) ? x0 + i * (GLYPH_W + LOGO_GAP)
                         : x0 + wordW + WORD_GAP +
                           (i - 5) * (GLYPH_W + LOGO_GAP);
        u16 grad[GLYPH_H];
        for (int k = 0; k < GLYPH_H; k++) {
            int t = (k * 255) / (GLYPH_H - 1);
            grad[k] = rgb555(mix_ch(s_titleLogoHi[i][0], s_titleLogoLo[i][0], t),
                             mix_ch(s_titleLogoHi[i][1], s_titleLogoLo[i][1], t),
                             mix_ch(s_titleLogoHi[i][2], s_titleLogoLo[i][2], t));
        }
        for (int r = 0; r < 10; r++) {
            uint8_t bits = s_titleLogoBits[i][r];
            int c = 0;
            while (c < 6) {
                if (!(bits & (1 << (5 - c)))) {
                    c++;
                    continue;
                }
                int c0 = c;
                while (c < 6 && (bits & (1 << (5 - c))))
                    c++;
                int px = lx + c0 * LOGO_CELL;
                int pw = (c - c0) * LOGO_CELL;
                for (int py = 0; py < LOGO_CELL; py++) {
                    int gy = r * LOGO_CELL + py;
                    hspan16(fb, px, px + pw, y0 + gy, grad[gy], 32);
                }
            }
        }
    }
}

static void top_draw_overlays(App *a, u16 *fb)
{
    char tb[40];
    const int pcx = TOP_W / 2;
    u16 shadow = rgb555(8, 10, 30);
    if (a->state == ST_TITLE) {
        // Launch screen prototype: chunky gradient pixel logo, glow, framed
        // subtitle, gold BEST line and soft lavender credit.
        top_draw_title_logo(fb, a->time);

        const char *sub = "Nintendo DS Edition";
        int sw = bb_text_width(BB_FONT_SMALL, sub);
        const int lineY = 71;
        u16 lineCore = rgb555(104, 114, 250);
        u16 lineHi = rgb555(160, 170, 255);
        int lx0 = 18, lx1 = TOP_W - 18;
        int lgap = 8;
        int llx = pcx - sw / 2 - lgap;
        if (llx > lx0) {
            fill_rect16(fb, lx0, lineY, llx - lx0, 2, lineCore, 32);
            fill_rect16(fb, lx0, lineY, llx - lx0, 1, lineHi, 32);
        }
        int rrx = pcx + sw / 2 + lgap;
        if (rrx < lx1) {
            fill_rect16(fb, rrx, lineY, lx1 - rrx, 2, lineCore, 32);
            fill_rect16(fb, rrx, lineY, lx1 - rrx, 1, lineHi, 32);
        }
        text_top_glow(fb, sub, pcx, 64, BB_FONT_SMALL,
                      rgb555(206, 216, 255), rgb555(72, 86, 242),
                      rgb555(4, 6, 20), 1);

        snprintf(tb, sizeof(tb), "BEST %lu", (unsigned long)a->g.best);
        text_top_glow(fb, tb, pcx, 88, BB_FONT_MEDIUM,
                      rgb555(255, 218, 68), rgb555(255, 140, 20),
                      shadow, 1);

        if (!a->audioOk)
            text_top(fb, "AUDIO UNAVAILABLE - RUNNING SILENT", pcx, 156,
                     BB_FONT_SMALL, rgb555(244, 176, 120), 1);

        text_top_glow(fb, "MADE BY MAPDEX", pcx, 132, BB_FONT_BODY,
                      rgb555(190, 202, 250), rgb555(70, 80, 190),
                      shadow, 1);
        return;
    }

    if (a->state == ST_PAUSE) {
        fill_rect16(fb, 0, 0, TOP_W, TOP_H, rgb555(8, 10, 30),
                    alpha255_to_32(170));
        int py = bb_center_y(BB_FONT_LARGE, 0, TOP_H);
        text_top_shadow(fb, "PAUSED", pcx, py, BB_FONT_LARGE,
                        rgb555(255, 255, 255), shadow, 1);
        return;
    }

}

// ---------------------------------------------------------------------------
// Game-over background blur + animated dissolve (top and bottom screens)
//
// When the game ends, the final gameplay frame of each screen is blurred
// (two-pass 9x9 box blur) and darkened into a target image.  Instead of
// popping the blur in, the screens dissolve from the sharp frame to the
// target over OVER_FADE_TIME using a 64-level 8x8 Bayer pattern: each frame
// reveals only the pixels for the newly crossed levels, so the whole blur
// animation costs roughly one screen copy spread over ~45 frames.
// ---------------------------------------------------------------------------
#define OVER_BLUR_RADIUS  4
#define OVER_BLUR_WINDOW  (OVER_BLUR_RADIUS * 2 + 1)
#define OVER_BLUR_HALF    (OVER_BLUR_WINDOW / 2)
#define OVER_FADE_TIME    FX(0.75f)

static u16 s_overBlurTmp[TOP_PIXELS] __attribute__((aligned(32)));
static u16 s_overTopTgt[TOP_PIXELS] __attribute__((aligned(32)));
static u16 s_overBotTgt[BOT_PIXELS] __attribute__((aligned(32)));

static const uint8_t s_bayer8[8][8] = {
    {  0, 32,  8, 40,  2, 34, 10, 42 },
    { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44,  4, 36, 14, 46,  6, 38 },
    { 60, 28, 52, 20, 62, 30, 54, 22 },
    {  3, 35, 11, 43,  1, 33,  9, 41 },
    { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47,  7, 39, 13, 45,  5, 37 },
    { 63, 31, 55, 23, 61, 29, 53, 21 },
};
static uint8_t s_bayerInv[64];

static void over_init_pattern(void)
{
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            s_bayerInv[s_bayer8[y][x]] = (uint8_t)(y * 8 + x);
}

// Blur src into dst and blend the result toward dark navy by darkA32/32.
static void over_blur_target(const u16 *src, u16 *dst, int darkA32)
{
    // Horizontal box pass: src -> s_overBlurTmp.
    for (int y = 0; y < TOP_H; y++) {
        const u16 *row = src + y * TOP_STRIDE;
        u16 *tmp = s_overBlurTmp + y * TOP_STRIDE;
        int sr = 0, sg = 0, sb = 0;
        for (int k = -OVER_BLUR_RADIUS; k <= OVER_BLUR_RADIUS; k++) {
            int x = clamp_i(k, 0, TOP_W - 1);
            u16 p = row[x];
            sr += p & 31;
            sg += (p >> 5) & 31;
            sb += (p >> 10) & 31;
        }
        for (int x = 0; x < TOP_W; x++) {
            int r = (sr + OVER_BLUR_HALF) / OVER_BLUR_WINDOW;
            int g = (sg + OVER_BLUR_HALF) / OVER_BLUR_WINDOW;
            int b = (sb + OVER_BLUR_HALF) / OVER_BLUR_WINDOW;
            tmp[x] = (u16)(0x8000 | r | (g << 5) | (b << 10));

            int xo = clamp_i(x - OVER_BLUR_RADIUS, 0, TOP_W - 1);
            int xi = clamp_i(x + OVER_BLUR_RADIUS + 1, 0, TOP_W - 1);
            u16 po = row[xo];
            u16 pi = row[xi];
            sr += (pi & 31) - (po & 31);
            sg += ((pi >> 5) & 31) - ((po >> 5) & 31);
            sb += ((pi >> 10) & 31) - ((po >> 10) & 31);
        }
    }

    // Vertical box pass: s_overBlurTmp -> dst, with dark-veil blend.
    // Dark navy rgb(8,10,30) in 5-bit channels is (1, 1, 3).
    for (int x = 0; x < TOP_W; x++) {
        int sr = 0, sg = 0, sb = 0;
        for (int k = -OVER_BLUR_RADIUS; k <= OVER_BLUR_RADIUS; k++) {
            int y = clamp_i(k, 0, TOP_H - 1);
            u16 p = s_overBlurTmp[y * TOP_STRIDE + x];
            sr += p & 31;
            sg += (p >> 5) & 31;
            sb += (p >> 10) & 31;
        }
        for (int y = 0; y < TOP_H; y++) {
            int r = (sr + OVER_BLUR_HALF) / OVER_BLUR_WINDOW;
            int g = (sg + OVER_BLUR_HALF) / OVER_BLUR_WINDOW;
            int b = (sb + OVER_BLUR_HALF) / OVER_BLUR_WINDOW;
            r = r + (((1 - r) * darkA32) >> 5);
            g = g + (((1 - g) * darkA32) >> 5);
            b = b + (((3 - b) * darkA32) >> 5);
            dst[y * TOP_STRIDE + x] =
                (u16)(0x8000 | r | (g << 5) | (b << 10));

            int yo = clamp_i(y - OVER_BLUR_RADIUS, 0, TOP_H - 1);
            int yi = clamp_i(y + OVER_BLUR_RADIUS + 1, 0, TOP_H - 1);
            u16 po = s_overBlurTmp[yo * TOP_STRIDE + x];
            u16 pi = s_overBlurTmp[yi * TOP_STRIDE + x];
            sr += (pi & 31) - (po & 31);
            sg += ((pi >> 5) & 31) - ((po >> 5) & 31);
            sb += ((pi >> 10) & 31) - ((po >> 10) & 31);
        }
    }
}

// Reveal one Bayer level (768 pixels) from target into the canvas.
static void over_reveal_level(u16 *fb, const u16 *tgt, int level)
{
    int pos = s_bayerInv[level];
    int dx = pos & 7;
    int dy = pos >> 3;
    for (int by = 0; by < TOP_H; by += 8) {
        u16 *frow = fb + (by + dy) * TOP_STRIDE + dx;
        const u16 *trow = tgt + (by + dy) * TOP_STRIDE + dx;
        for (int bx = 0; bx < TOP_W; bx += 8)
            frow[bx] = trow[bx];
    }
}

static int s_overReveal;
static int s_overTopStage;
static bool s_overBotUiDrawn;
static uint32_t s_overDrawnScore;

// ---------------------------------------------------------------------------
// Incremental (dirty-region) play updates
//
// Copying a full 96 KB template into each RAM canvas every frame is very slow
// on real hardware.  During normal gameplay both canvases start as a copy of
// their template and only the regions that were dynamic last frame are
// restored from the template before drawing the new frame.
// ---------------------------------------------------------------------------
typedef struct {
    int x, y, w, h;
    bool valid;
} DirtyRect;

static void restore_tpl_rect(u16 *fb, const u16 *tpl, int x, int y, int w, int h)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > TOP_W) w = TOP_W - x;
    if (y + h > TOP_H) h = TOP_H - y;
    if (w <= 0 || h <= 0)
        return;
    for (int yy = 0; yy < h; yy++) {
        memcpy(fb + (y + yy) * TOP_STRIDE + x,
               tpl + (y + yy) * TOP_STRIDE + x,
               (size_t)w * sizeof(u16));
    }
}

static bool fx_any_active(void)
{
    for (int i = 0; i < MAX_PARTICLES; i++)
        if (s_part[i].on) return true;
    for (int i = 0; i < MAX_POPUPS; i++)
        if (s_pop[i].on) return true;
    return false;
}

static bool top_effects_active(const App *a)
{
    if (a->popupsOn && a->praise.dur > 0 && a->praise.t < a->praise.dur)
        return true;
    return fx_any_active();
}

static DirtyRect top_float_rect(const App *a)
{
    DirtyRect r = { 0, 0, 0, 0, false };
    if (a->ghost.show && !a->ghost.inBounds) {
        const Shape *sh = &g_shapes[a->ghost.shapeIdx];
        r.x = a->ghost.floatX - 2;
        r.y = a->ghost.floatY - 2;
        r.w = sh->w * CELL + 4;
        r.h = sh->h * CELL + 4;
        r.valid = true;
    }
    return r;
}

static bool s_topPlayActive;
static bool s_topPrevFullBoard;
static int8_t s_topCellColor[BOARD_H][BOARD_W];  // resting block drawn in cell
static uint64_t s_topPrevTransient;              // ghost/preview/dying/pop cells
static DirtyRect s_topPrevFloat;
static int s_topPrevShakeX, s_topPrevShakeY;
static DirtyRect s_prevPartRects[MAX_PARTICLES];
static int s_prevPartCount;
static DirtyRect s_prevPopRects[MAX_POPUPS];
static int s_prevPopCount;
static DirtyRect s_prevPraiseRect;
static bool s_fpsBoxDrawn;
static uint32_t s_topHudScore;
static uint32_t s_topHudBest;
static int s_topHudCombo;
static bool s_topHudNewBest;
static bool s_topHudValid;

// Record the screen-space boxes of every effect drawn this frame so the next
// frame can restore just those regions from the template (instead of recopying
// the full screen while particles/popups are active).
static void top_record_effects(const App *a)
{
    int n = 0;
    for (int i = 0; i < MAX_PARTICLES; i++) {
        const Particle *p = &s_part[i];
        if (!p->on)
            continue;
        int x = fx_to_int(p->x);
        int y = fx_to_int(p->y);
        DirtyRect r;
        if (p->kind == 0) {
            int sz = fx_to_int(p->size);
            int hs = (sz + 1) / 2;
            r.x = x - hs - 2; r.y = y - hs - 2;
            r.w = sz + 4; r.h = sz + 4;
        } else {
            int rad = (fx_to_int(p->size * 6) + 5) / 10;
            if (rad < 1) rad = 1;
            r.x = x - rad - 2; r.y = y - rad - 2;
            r.w = rad * 2 + 5; r.h = rad * 2 + 5;
        }
        r.valid = true;
        if (n < MAX_PARTICLES)
            s_prevPartRects[n++] = r;
    }
    s_prevPartCount = n;

    n = 0;
    if (a->popupsOn) {
        for (int i = 0; i < MAX_POPUPS; i++) {
            const Popup *p = &s_pop[i];
            if (!p->on)
                continue;
            int w = bb_text_width(p->font, p->text);
            int lh = bb_fonts[p->font].line_height;
            int x = fx_to_int(p->x);
            int y = fx_to_int(p->y);
            DirtyRect r = { x - w / 2 - 2, y - 2, w + 5, lh + 5, true };
            if (n < MAX_POPUPS)
                s_prevPopRects[n++] = r;
        }
    }
    s_prevPopCount = n;

    s_prevPraiseRect.valid = false;
    if (a->popupsOn && a->praise.dur > 0 && a->praise.t < a->praise.dur) {
        fx_t t = a->praise.t;
        fx_t in = ease_out_back((fx_t)(((int64_t)t << 16) / FX(0.22f)));
        int yoff = (in < FX_ONE) ? fx_to_int((FX_ONE - in) * 8) : 0;
        int w = bb_text_width(BB_FONT_LARGE, a->praise.main);
        int h = bb_fonts[BB_FONT_LARGE].line_height;
        if (a->praise.sub[0]) {
            int sw = bb_text_width(BB_FONT_BODY, a->praise.sub);
            if (sw > w) w = sw;
            h = 104 + yoff + bb_fonts[BB_FONT_BODY].line_height - (68 + yoff);
        }
        s_prevPraiseRect.x = TOP_W / 2 - w / 2 - 3;
        s_prevPraiseRect.y = 68 + yoff - 2;
        s_prevPraiseRect.w = w + 6;
        s_prevPraiseRect.h = h + 5;
        s_prevPraiseRect.valid = true;
    }
}

// Cells whose resting block must be restored/redrawn because an animated
// overlay (ghost, line preview, clearing cell, placement pop) touched them.
static uint64_t top_transient_cells(const App *a)
{
    uint64_t m = 0;
    if (a->ghost.show && a->ghost.inBounds) {
        const Shape *sh = &g_shapes[a->ghost.shapeIdx];
        for (int i = 0; i < sh->n; i++) {
            int gx = a->ghost.gx + sh->cx[i];
            int gy = a->ghost.gy + sh->cy[i];
            if (gx >= 0 && gx < BOARD_W && gy >= 0 && gy < BOARD_H)
                m |= (uint64_t)1 << (gy * BOARD_W + gx);
        }
        if (a->ghost.valid && s_prevLines > 0) {
            for (int y = 0; y < BOARD_H; y++) {
                if (!s_prevRows[y]) continue;
                for (int x = 0; x < BOARD_W; x++)
                    m |= (uint64_t)1 << (y * BOARD_W + x);
            }
            for (int x = 0; x < BOARD_W; x++) {
                if (!s_prevCols[x]) continue;
                for (int y = 0; y < BOARD_H; y++)
                    m |= (uint64_t)1 << (y * BOARD_W + x);
            }
        }
    }
    for (int i = 0; i < a->numDying; i++) {
        int gx = a->dying[i].gx, gy = a->dying[i].gy;
        if (gx >= 0 && gx < BOARD_W && gy >= 0 && gy < BOARD_H)
            m |= (uint64_t)1 << (gy * BOARD_W + gx);
    }
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            if (a->placeAnim[y][x] > 0)
                m |= (uint64_t)1 << (y * BOARD_W + x);
        }
    }
    return m;
}

// Mark board cells whose padded cell rect intersects a restored screen rect.
static void top_mark_dirty_rect(uint64_t *dirty, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    int rx1 = x + w;
    int ry1 = y + h;
    for (int cy = 0; cy < BOARD_H; cy++) {
        int ty0 = BOARD_PY + cy * CELL - 1;
        int ty1 = ty0 + CELL + 2;
        if (ty0 >= ry1 || ty1 <= y)
            continue;
        for (int cx = 0; cx < BOARD_W; cx++) {
            int tx0 = BOARD_PX + cx * CELL - 1;
            int tx1 = tx0 + CELL + 2;
            if (tx0 < rx1 && tx1 > x)
                *dirty |= (uint64_t)1 << (cy * BOARD_W + cx);
        }
    }
}

// Restore the four strips of the danger halo band (12 px around the outer
// board frame) from the template so alpha-blended rings never accumulate.
static void top_restore_halo_strips(u16 *fb)
{
    const u16 *tpl = s_topTemplate;
    int fx0 = BOARD_PX - 7, fy0 = BOARD_PY - 7;
    int fx1 = BOARD_PX + BOARD_SZ + 7, fy1 = BOARD_PY + BOARD_SZ + 7;
    restore_tpl_rect(fb, tpl, fx0 - 12, fy0 - 12, (fx1 - fx0) + 24, 12);
    restore_tpl_rect(fb, tpl, fx0 - 12, fy1, (fx1 - fx0) + 24, 12);
    restore_tpl_rect(fb, tpl, fx0 - 12, fy0, 12, fy1 - fy0);
    restore_tpl_rect(fb, tpl, fx1, fy0, 12, fy1 - fy0);
}

static void top_draw_fps(u16 *fb, const App *a)
{
    if (!a->showFps)
        return;
    char fpsTxt[16];
    snprintf(fpsTxt, sizeof(fpsTxt), "%d FPS", a->fpsShown);
    text_top_shadow(fb, fpsTxt, TOP_W - 4, 2, BB_FONT_SMALL,
                    rgb555(255, 240, 120), rgb555(8, 10, 30), 2);
}

static void top_title_bg(u16 *fb)
{
    // Opaque pre-darkened version of the normal top backdrop.  Drawing this
    // directly avoids copying the template and alpha-blending a full-screen
    // veil every frame on the title screen.
    for (int y = 0; y < TOP_H; y++) {
        int t = (y * 255) / (TOP_H - 1);
        int r = mix_ch(16, 24, t);
        int g = mix_ch(22, 32, t);
        int b = mix_ch(58, 82, t);
        // Same visual result as (background * 11/255) + (8,10,30)*244/255.
        r = mix_ch(8, r, 11);
        g = mix_ch(10, g, 11);
        b = mix_ch(30, b, 11);
        hspan16(fb, 0, TOP_W, y, rgb555(r, g, b), 32);
    }
}

static void top_draw_gameover_ui(App *a, u16 *fb)
{
    // The canvas already contains the animated blur dissolve (or the final
    // blurred/darkened image once overT >= OVER_FADE_TIME).
    if (a->overT < OVER_FADE_TIME)
        return;

    // Optional FPS meter: restore its small box from the blurred target and
    // redraw it (toggling with SELECT works here too).
    if (a->showFps || s_fpsBoxDrawn)
        restore_tpl_rect(fb, s_overTopTgt, TOP_W - 90, 0, 90, 19);
    top_draw_fps(fb, a);
    s_fpsBoxDrawn = a->showFps;

    if (a->overT <= GAMEOVER_UI_TIME)
        return;

    const int pcx = TOP_W / 2;
    u16 shadow = rgb555(8, 10, 30);
    static const int overFonts[] = { BB_FONT_LARGE, BB_FONT_MEDIUM, BB_FONT_BODY };

    if (s_overTopStage == 0) {
        text_top_shadow(fb, "GAME OVER", pcx, 28, BB_FONT_LARGE,
                        rgb555(255, 120, 120), shadow, 1);
        text_top(fb, "SCORE", pcx, 72, BB_FONT_SMALL,
                 rgb555(150, 166, 232), 1);
        s_overTopStage = 1;
        s_overDrawnScore = 0xFFFFFFFFu;
    }

    // Score value only needs redrawing while the ticker is still settling.
    if (a->scoreDisp != s_overDrawnScore) {
        restore_tpl_rect(fb, s_overTopTgt, 32, 86, 192, 36);
        char tb[32];
        snprintf(tb, sizeof(tb), "%lu", (unsigned long)a->scoreDisp);
        int vf = fit_font(tb, 190, overFonts, 3);
        text_top_shadow(fb, tb, pcx, 86, vf, rgb555(255, 255, 255),
                        shadow, 1);
        s_overDrawnScore = a->scoreDisp;
    }

    if (a->newBest) {
        // Pulsing gold text: restore its small box and redraw each frame.
        restore_tpl_rect(fb, s_overTopTgt, 32, 124, 192, 30);
        fx_t p = FX_ONE + fx_mul(FX(0.10f), sin_clock(a->time, FX(1.432f), 0));
        int r, g, b;
        shade_rgb(COL_YELLOW, 25 + fx_to_int(p * 10), &r, &g, &b);
        text_top_shadow(fb, "NEW BEST!", pcx, 128, BB_FONT_MEDIUM,
                        rgb555(r, g, b), shadow, 1);
    } else if (s_overTopStage == 1) {
        char tb[32];
        snprintf(tb, sizeof(tb), "BEST %lu", (unsigned long)a->g.best);
        text_top(fb, tb, pcx, 128, BB_FONT_MEDIUM, rgb555(250, 214, 92), 1);
        s_overTopStage = 2;
    }
}

static void draw_top(App *a, u16 *fb)
{
    if (a->state == ST_TITLE) {
        s_topPlayActive = false;
        s_topPrevFullBoard = false;
        deco_sync(NULL, false);
        top_title_bg(fb);
        deco_draw_title(fb);
        top_draw_overlays(a, fb);
        top_draw_particles(fb);
        top_draw_popups(fb, a);
        top_draw_fps(fb, a);
        s_fpsBoxDrawn = a->showFps;
        return;
    }

    if (a->state == ST_OVER) {
        // Game-over background blur/dissolve and UI are handled incrementally
        // by render_frame() / top_draw_gameover_ui().
        s_topPlayActive = false;
        deco_sync(NULL, false);
        top_draw_gameover_ui(a, fb);
        return;
    }

    if (a->state != ST_PLAY) {
        // Pause screen: keep the simple full-template path.  The template
        // already carries the current clipped decor composite.
        s_topPlayActive = false;
        deco_sync(NULL, false);
        dmaCopyWords(0, s_topTemplate, fb, sizeof(s_topTemplate));
        top_draw_board(a, fb);
        top_draw_hud(a, fb);
        top_draw_praise(fb, a);
        top_draw_overlays(a, fb);
        top_draw_particles(fb);
        top_draw_popups(fb, a);
        top_draw_fps(fb, a);
        s_fpsBoxDrawn = a->showFps;
        return;
    }

    // Normal gameplay: incremental dirty-region update with cached resting
    // blocks.  Placed blocks are drawn once and kept on the canvas; only cells
    // whose block changed, or that were touched by a transient overlay/effect,
    // are restored and redrawn.  Effects, shake and danger never fall back to
    // a full-screen template copy during play.
    bool needFull = !s_topPlayActive;
    // Refresh the moving-decor composite before any template restore or copy.
    // Full refreshes get it via the template copy below; incremental frames
    // copy only the moved decor rectangles onto the canvas here.
    deco_sync(fb, !needFull);
    bool shake = (s_shakeX != 0 || s_shakeY != 0);
    bool prevShake = (s_topPrevShakeX != 0 || s_topPrevShakeY != 0);
    bool danger = (a->danger != 0);
    bool effectsNow = top_effects_active(a);
    bool effectsPrev = (s_prevPartCount > 0 || s_prevPopCount > 0 ||
                        s_prevPraiseRect.valid);

    bool hudPulse = (a->g.combo >= 2) || a->newBest;
    bool hudSame = s_topHudValid && s_topHudScore == a->scoreDisp &&
                   s_topHudBest == a->g.best && s_topHudCombo == a->g.combo &&
                   s_topHudNewBest == a->newBest;
    bool drawHud = needFull || !hudSame || hudPulse || danger || shake ||
                   prevShake || s_topPrevFullBoard || effectsNow || effectsPrev;

    if (needFull) {
        dmaCopyWords(0, s_topTemplate, fb, sizeof(s_topTemplate));
        for (int y = 0; y < BOARD_H; y++)
            for (int x = 0; x < BOARD_W; x++)
                s_topCellColor[y][x] = -1;
        s_topPrevTransient = 0;
        s_topPrevFloat.valid = false;
    }

    if (shake || prevShake) {
        // Screen shake moves the whole board: restore the union of the old and
        // new board bounding boxes (including the danger-halo margin) from the
        // template, then draw the full shifted board.
        if (!needFull) {
            for (int i = 0; i < s_prevPartCount; i++)
                restore_tpl_rect(fb, s_topTemplate, s_prevPartRects[i].x,
                                 s_prevPartRects[i].y, s_prevPartRects[i].w,
                                 s_prevPartRects[i].h);
            for (int i = 0; i < s_prevPopCount; i++)
                restore_tpl_rect(fb, s_topTemplate, s_prevPopRects[i].x,
                                 s_prevPopRects[i].y, s_prevPopRects[i].w,
                                 s_prevPopRects[i].h);
            if (s_prevPraiseRect.valid)
                restore_tpl_rect(fb, s_topTemplate, s_prevPraiseRect.x,
                                 s_prevPraiseRect.y, s_prevPraiseRect.w,
                                 s_prevPraiseRect.h);
            if (s_topPrevFloat.valid)
                restore_tpl_rect(fb, s_topTemplate, s_topPrevFloat.x,
                                 s_topPrevFloat.y, s_topPrevFloat.w,
                                 s_topPrevFloat.h);

            int prevSx = s_topPrevShakeX, prevSy = s_topPrevShakeY;
            int minSx = s_shakeX < prevSx ? s_shakeX : prevSx;
            int maxSx = s_shakeX > prevSx ? s_shakeX : prevSx;
            int minSy = s_shakeY < prevSy ? s_shakeY : prevSy;
            int maxSy = s_shakeY > prevSy ? s_shakeY : prevSy;
            if (minSx > 0) minSx = 0;
            if (maxSx < 0) maxSx = 0;
            if (minSy > 0) minSy = 0;
            if (maxSy < 0) maxSy = 0;
            int rx0 = 0 + minSx;
            int rx1 = 176 + maxSx;
            int ry0 = 0 + minSy;
            int ry1 = TOP_H + maxSy;
            restore_tpl_rect(fb, s_topTemplate, rx0, ry0,
                             rx1 - rx0, ry1 - ry0);

            if (drawHud) {
                restore_tpl_rect(fb, s_topTemplate, PANEL_X + 2,
                                 PANEL_SCORE_Y + 20, PANEL_W - 4, PANEL_SCORE_H - 22);
                restore_tpl_rect(fb, s_topTemplate, PANEL_X + 2,
                                 PANEL_BEST_Y + 20, PANEL_W - 4, PANEL_BEST_H - 22);
                restore_tpl_rect(fb, s_topTemplate, PANEL_X + 2,
                                 PANEL_COMBO_Y + 22, PANEL_W - 4, PANEL_COMBO_H - 24);
            }
            if (a->showFps || s_fpsBoxDrawn)
                restore_tpl_rect(fb, s_topTemplate, TOP_W - 90, 0, 90, 19);
        }

        top_draw_board(a, fb);
        if (drawHud) {
            top_draw_hud(a, fb);
            s_topHudScore = a->scoreDisp;
            s_topHudBest = a->g.best;
            s_topHudCombo = a->g.combo;
            s_topHudNewBest = a->newBest;
            s_topHudValid = true;
        }
        top_draw_praise(fb, a);
        top_draw_particles(fb);
        top_draw_popups(fb, a);
        top_draw_fps(fb, a);
        s_fpsBoxDrawn = a->showFps;

        for (int y = 0; y < BOARD_H; y++)
            for (int x = 0; x < BOARD_W; x++)
                s_topCellColor[y][x] = -1;   // next stable frame redraws blocks
        s_topPrevTransient = 0;
        s_topPrevFloat.valid = false;
        s_topPrevFullBoard = danger;
        s_topPrevShakeX = s_shakeX;
        s_topPrevShakeY = s_shakeY;
        top_record_effects(a);
        s_topPlayActive = true;
        return;
    }

    uint64_t curTransient = top_transient_cells(a);
    uint64_t dirty = 0;
    bool cellsClean = needFull;
    bool dangerEndRestore = (!danger && s_topPrevFullBoard);

    if (!needFull) {
        // Restore previous effect boxes and mark any cells they touched.
        for (int i = 0; i < s_prevPartCount; i++) {
            restore_tpl_rect(fb, s_topTemplate, s_prevPartRects[i].x,
                             s_prevPartRects[i].y, s_prevPartRects[i].w,
                             s_prevPartRects[i].h);
            top_mark_dirty_rect(&dirty, s_prevPartRects[i].x,
                                s_prevPartRects[i].y, s_prevPartRects[i].w,
                                s_prevPartRects[i].h);
        }
        for (int i = 0; i < s_prevPopCount; i++) {
            restore_tpl_rect(fb, s_topTemplate, s_prevPopRects[i].x,
                             s_prevPopRects[i].y, s_prevPopRects[i].w,
                             s_prevPopRects[i].h);
            top_mark_dirty_rect(&dirty, s_prevPopRects[i].x,
                                s_prevPopRects[i].y, s_prevPopRects[i].w,
                                s_prevPopRects[i].h);
        }
        if (s_prevPraiseRect.valid) {
            restore_tpl_rect(fb, s_topTemplate, s_prevPraiseRect.x,
                             s_prevPraiseRect.y, s_prevPraiseRect.w,
                             s_prevPraiseRect.h);
            top_mark_dirty_rect(&dirty, s_prevPraiseRect.x,
                                s_prevPraiseRect.y, s_prevPraiseRect.w,
                                s_prevPraiseRect.h);
        }
        if (s_topPrevFloat.valid) {
            restore_tpl_rect(fb, s_topTemplate, s_topPrevFloat.x,
                             s_topPrevFloat.y, s_topPrevFloat.w,
                             s_topPrevFloat.h);
            top_mark_dirty_rect(&dirty, s_topPrevFloat.x, s_topPrevFloat.y,
                                s_topPrevFloat.w, s_topPrevFloat.h);
        }

        if (dangerEndRestore) {
            // Clear the heated frame/empty cells back to the normal board.
            restore_tpl_rect(fb, s_topTemplate, 0, 0, 176, TOP_H);
            for (int y = 0; y < BOARD_H; y++)
                for (int x = 0; x < BOARD_W; x++)
                    s_topCellColor[y][x] = -1;
            dirty = 0;
            cellsClean = true;
        }
        if (danger)
            top_restore_halo_strips(fb);

        if (drawHud) {
            restore_tpl_rect(fb, s_topTemplate, PANEL_X + 2,
                             PANEL_SCORE_Y + 20, PANEL_W - 4, PANEL_SCORE_H - 22);
            restore_tpl_rect(fb, s_topTemplate, PANEL_X + 2,
                             PANEL_BEST_Y + 20, PANEL_W - 4, PANEL_BEST_H - 20);
            restore_tpl_rect(fb, s_topTemplate, PANEL_X + 2,
                             PANEL_COMBO_Y + 22, PANEL_W - 4, PANEL_COMBO_H - 24);
        }
        if (a->showFps || s_fpsBoxDrawn)
            restore_tpl_rect(fb, s_topTemplate, TOP_W - 90, 0, 90, 19);
    }

    // Cells whose resting block changed, plus overlay cells from this/prev frame.
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            if (s_topCellColor[y][x] != a->g.board[y][x])
                dirty |= (uint64_t)1 << (y * BOARD_W + x);
        }
    }
    dirty |= s_topPrevTransient | curTransient;

    if (!cellsClean) {
        uint64_t dm = dirty;
        while (dm) {
            int bit = 0;
            uint64_t t = dm;
            while (!(t & 1)) { t >>= 1; bit++; }
            dm &= dm - 1;
            int cx = bit % BOARD_W;
            int cy = bit / BOARD_W;
            restore_tpl_rect(fb, s_topTemplate,
                             BOARD_PX + cx * CELL - 1,
                             BOARD_PY + cy * CELL - 1,
                             CELL + 2, CELL + 2);
        }
    }

    int dgi = fx_to_int(a->danger * 100);
    u16 emptyCell = rgb555(mix_ch(20, 46, dgi * 255 / 100),
                           mix_ch(27, 22, dgi * 255 / 100),
                           mix_ch(62, 42, dgi * 255 / 100));

    if (danger) {
        // Draw only the heated halo/frame ring and empty cells; occupied
        // blocks stay cached on the canvas and are never erased.
        fx_t pulse = FX(0.55f) + fx_mul(FX(0.45f), sin_clock(a->time, FX(0.875f), 0));
        fx_t heat = fx_mul(a->danger, pulse);
        int heatI = clamp_i(fx_to_int(heat * 100), 0, 100);
        if (a->danger > FX(0.02f)) {
            for (int i = 3; i >= 1; i--) {
                int pad = 7 + i * 4;
                int al = clamp_i((int)(((int64_t)heat * FX(44.0f / (float)i)) >> 32), 0, 255);
                u16 ringCol = rgb555(235, 60, 80);
                fill_rect16(fb, BOARD_PX - pad, BOARD_PY - pad,
                            BOARD_SZ + pad * 2, 4, ringCol, alpha255_to_32(al));
                fill_rect16(fb, BOARD_PX - pad, BOARD_PY + BOARD_SZ + pad - 4,
                            BOARD_SZ + pad * 2, 4, ringCol, alpha255_to_32(al));
                fill_rect16(fb, BOARD_PX - pad, BOARD_PY - pad + 4, 4,
                            BOARD_SZ + pad * 2 - 8, ringCol, alpha255_to_32(al));
                fill_rect16(fb, BOARD_PX + BOARD_SZ + pad - 4,
                            BOARD_PY - pad + 4, 4, BOARD_SZ + pad * 2 - 8,
                            ringCol, alpha255_to_32(al));
            }
        }
        int fr = mix_ch(30, 188, heatI * 255 / 100);
        int fg = mix_ch(40, 34, heatI * 255 / 100);
        int fb_ = mix_ch(96, 52, heatI * 255 / 100);
        round_rect_ring16(fb, BOARD_PX - 7, BOARD_PY - 7,
                          BOARD_SZ + 14, BOARD_SZ + 14, 8,
                          BOARD_PX - 4, BOARD_PY - 4, BOARD_SZ + 8,
                          BOARD_SZ + 8, 6, rgb555(fr, fg, fb_), 32);
        for (int y = 0; y < BOARD_H; y++) {
            for (int x = 0; x < BOARD_W; x++) {
                if (a->g.board[y][x] < 0)
                    fill_rect16(fb, BOARD_PX + x * CELL + 1,
                                BOARD_PY + y * CELL + 1, CELL - 2, CELL - 2,
                                emptyCell, 32);
            }
        }
    }

    // Draw resting blocks only for dirty cells.
    {
        uint64_t dm = dirty;
        while (dm) {
            int bit = 0;
            uint64_t t = dm;
            while (!(t & 1)) { t >>= 1; bit++; }
            dm &= dm - 1;
            int cx = bit % BOARD_W;
            int cy = bit / BOARD_W;
            int c = a->g.board[cy][cx];
            s_topCellColor[cy][cx] = (int8_t)c;
            if (c < 0)
                continue;
            int px = BOARD_PX + cx * CELL;
            int py = BOARD_PY + cy * CELL;
            fx_t pop = a->placeAnim[cy][cx];
            fx_t scale = FX_ONE;
            if (pop > 0) {
                fx_t sn = sin_turns(fx_mul(pop, FX(0.5f)));
                scale = FX_ONE + fx_mul(FX(0.22f), sn);
            }
            draw_block16(fb, px, py, CELL, c, 255, pop > 0 ? scale : FX_ONE);
            if (pop > FX(0.6f)) {
                int flash = clamp_i(fx_to_int(fx_mul(pop - FX(0.6f), FX(2.5f)) * 130),
                                    0, 255);
                fill_rect16(fb, px + 1, py + 1, CELL - 2, CELL - 2,
                            rgb555(255, 255, 255), alpha255_to_32(flash));
            }
        }
    }

    top_draw_ghost_dying(a, fb, BOARD_PX, BOARD_PY, emptyCell);

    if (drawHud) {
        top_draw_hud(a, fb);
        s_topHudScore = a->scoreDisp;
        s_topHudBest = a->g.best;
        s_topHudCombo = a->g.combo;
        s_topHudNewBest = a->newBest;
        s_topHudValid = true;
    }
    top_draw_praise(fb, a);
    top_draw_particles(fb);
    top_draw_popups(fb, a);
    top_draw_fps(fb, a);
    s_fpsBoxDrawn = a->showFps;

    s_topPrevTransient = curTransient;
    s_topPrevFloat = top_float_rect(a);
    s_topPrevFullBoard = danger;
    s_topPrevShakeX = 0;
    s_topPrevShakeY = 0;
    top_record_effects(a);
    s_topPlayActive = true;
}

// ---------------------------------------------------------------------------
// Bottom-screen frame rendering
// ---------------------------------------------------------------------------
static uint64_t bot_ghost_cells(const App *a)
{
    uint64_t m = 0;
    if (a->ghost.show && a->ghost.inBounds) {
        const Shape *sh = &g_shapes[a->ghost.shapeIdx];
        for (int i = 0; i < sh->n; i++) {
            int gx = a->ghost.gx + sh->cx[i];
            int gy = a->ghost.gy + sh->cy[i];
            if (gx >= 0 && gx < BOARD_W && gy >= 0 && gy < BOARD_H)
                m |= (uint64_t)1 << (gy * BOARD_W + gx);
        }
    }
    return m;
}

static void bot_mark_dirty_rect(uint64_t *dirty, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    int rx1 = x + w;
    int ry1 = y + h;
    for (int cy = 0; cy < BOARD_H; cy++) {
        int ty0 = AIM_Y + cy * AIM_CELL - 1;
        int ty1 = ty0 + AIM_CELL + 2;
        if (ty0 >= ry1 || ty1 <= y)
            continue;
        for (int cx = 0; cx < BOARD_W; cx++) {
            int tx0 = AIM_X + cx * AIM_CELL - 1;
            int tx1 = tx0 + AIM_CELL + 2;
            if (tx0 < rx1 && tx1 > x)
                *dirty |= (uint64_t)1 << (cy * BOARD_W + cx);
        }
    }
}

// Tray slots, tray pieces, return animation and the piece riding the stylus.
static void bot_draw_tray(App *a, u16 *fb)
{
    for (int i = 0; i < NUM_SLOTS; i++) {
        int ox, oy;
        slot_center(i, &ox, &oy);
        bool sel = a->cur.active && a->cur.slot == i;
        // Unselected slot panels are baked into s_botTemplate; only draw the
        // highlight over the selected slot.
        if (sel) {
            round_rect16(fb, ox - SLOT_W / 2 + 4, TRAY_Y, SLOT_W - 8,
                         BOT_H - TRAY_Y - 4, 7, s_p_tray_sel_outer, 32);
            round_rect16(fb, ox - SLOT_W / 2 + 6, TRAY_Y + 2, SLOT_W - 12,
                         BOT_H - TRAY_Y - 8, 6, s_p_tray_sel_inner, 32);
            fill_rect16(fb, ox - SLOT_W / 2 + 10, TRAY_Y + 3, SLOT_W - 20, 2,
                        s_p_tray_sel_line, 32);
        }

        int si = a->g.slots[i];
        if (si < 0)
            continue;
        if (a->drag.active && a->drag.slot == i)
            continue;
        if (a->ret.active && a->ret.slot == i)
            continue;
        const Shape *sh = &g_shapes[si];
        fx_t k = ease_out_back(a->slotAnim[i]);
        int cell = (int)(((int64_t)TRAY_CELL * k) >> 16);
        if (cell < 2)
            cell = 2;
        int px = ox - (sh->w * cell) / 2;
        int py = oy - (sh->h * cell) / 2;
        int alpha = a->slotFits[i] ? 255 : 82;   // dim unfittable pieces
        draw_shape16(fb, sh, px, py, cell, alpha, FX_ONE);
    }

    // Piece flying back to its tray slot after an invalid drop.
    if (a->ret.active) {
        int si = a->g.slots[a->ret.slot];
        if (si >= 0) {
            const Shape *sh = &g_shapes[si];
            int ox, oy;
            slot_center(a->ret.slot, &ox, &oy);
            fx_t k = ease_out_quad(a->ret.t);
            int cx = fx_lerp(FX_INT(a->ret.fromX), FX_INT(ox), k) >> 16;
            int cy = fx_lerp(FX_INT(a->ret.fromY), FX_INT(oy), k) >> 16;
            int cell = (int)(((int64_t)(TRAY_CELL - AIM_CELL) * k) >> 16) + AIM_CELL;
            if (cell < 2) cell = 2;
            draw_shape16(fb, sh, cx - (sh->w * cell) / 2,
                         cy - (sh->h * cell) / 2, cell, 255, FX_ONE);
        }
    }

    // Piece riding the stylus.
    if (a->drag.active) {
        int si = a->g.slots[a->drag.slot];
        if (si >= 0) {
            const Shape *sh = &g_shapes[si];
            fx_t k = ease_out_back(a->drag.grabT);
            int cell = (int)(((int64_t)(AIM_CELL - TRAY_CELL) * k) >> 16) + TRAY_CELL;
            if (cell < 2) cell = 2;
            int cx = (a->drag.sx >> 16) - (sh->w * cell) / 2;
            int lift = fx_mul(FX_INT(DRAG_LIFT), k) >> 16;
            int cy = (a->drag.sy >> 16) - lift - (sh->h * cell) / 2;
            for (int i = 0; i < sh->n; i++)
                fill_rect16(fb, cx + sh->cx[i] * cell + 3,
                            cy + sh->cy[i] * cell + 4, cell - 2, cell - 2,
                            s_p_drag_shadow, 32);
            draw_shape16(fb, sh, cx, cy, cell, 255, FX_ONE);
        }
    }
}

static DirtyRect rect_invalid(void)
{
    DirtyRect r = { 0, 0, 0, 0, false };
    return r;
}

static DirtyRect rect_make(int x, int y, int w, int h)
{
    DirtyRect r = { x, y, w, h, true };
    return r;
}

static void bot_piece_rects(const App *a, DirtyRect tray[NUM_SLOTS],
                            DirtyRect *retR, DirtyRect *dragR)
{
    for (int i = 0; i < NUM_SLOTS; i++) {
        tray[i] = rect_invalid();
        int si = a->g.slots[i];
        if (si < 0)
            continue;
        if (a->drag.active && a->drag.slot == i)
            continue;
        if (a->ret.active && a->ret.slot == i)
            continue;
        const Shape *sh = &g_shapes[si];
        int ox, oy;
        slot_center(i, &ox, &oy);
        fx_t k = ease_out_back(a->slotAnim[i]);
        int cell = (int)(((int64_t)TRAY_CELL * k) >> 16);
        if (cell < 2) cell = 2;
        int px = ox - (sh->w * cell) / 2;
        int py = oy - (sh->h * cell) / 2;
        tray[i] = rect_make(px - 2, py - 2, sh->w * cell + 4,
                            sh->h * cell + 4);
    }

    *retR = rect_invalid();
    if (a->ret.active) {
        int si = a->g.slots[a->ret.slot];
        if (si >= 0) {
            const Shape *sh = &g_shapes[si];
            int ox, oy;
            slot_center(a->ret.slot, &ox, &oy);
            fx_t k = ease_out_quad(a->ret.t);
            int cx = fx_lerp(FX_INT(a->ret.fromX), FX_INT(ox), k) >> 16;
            int cy = fx_lerp(FX_INT(a->ret.fromY), FX_INT(oy), k) >> 16;
            int cell = (int)(((int64_t)(TRAY_CELL - AIM_CELL) * k) >> 16) + AIM_CELL;
            if (cell < 2) cell = 2;
            *retR = rect_make(cx - (sh->w * cell) / 2 - 2,
                              cy - (sh->h * cell) / 2 - 2,
                              sh->w * cell + 4, sh->h * cell + 4);
        }
    }

    *dragR = rect_invalid();
    if (a->drag.active) {
        int si = a->g.slots[a->drag.slot];
        if (si >= 0) {
            const Shape *sh = &g_shapes[si];
            fx_t k = ease_out_back(a->drag.grabT);
            int cell = (int)(((int64_t)(AIM_CELL - TRAY_CELL) * k) >> 16) + TRAY_CELL;
            if (cell < 2) cell = 2;
            int cx = (a->drag.sx >> 16) - (sh->w * cell) / 2;
            int lift = fx_mul(FX_INT(DRAG_LIFT), k) >> 16;
            int cy = (a->drag.sy >> 16) - lift - (sh->h * cell) / 2;
            *dragR = rect_make(cx - 2, cy - 2, sh->w * cell + 6,
                               sh->h * cell + 8);
        }
    }
}

static bool s_botPlayActive;
static bool s_botPrevFullAim;
static int8_t s_botCellColor[BOARD_H][BOARD_W];   // resting block drawn in aim cell
static uint64_t s_botPrevGhostCells;
static DirtyRect s_botPrevTray[NUM_SLOTS];
static DirtyRect s_botPrevRet;
static DirtyRect s_botPrevDrag;
static int s_botPrevSel;

static void bot_draw_gameover_ui(App *a, u16 *fb)
{
    // Blur dissolve is driven by render_frame(); the bottom screen shows only
    // the blurred playfield until the shared game-over UI time, when the
    // PLAY AGAIN button appears in the same frame as the top GAME OVER panel.
    if (a->overT < OVER_FADE_TIME)
        return;

    if (a->overT > GAMEOVER_UI_TIME && !s_overBotUiDrawn) {
        draw_button16(fb, BTN_OVER_X, BTN_OVER_Y, BTN_OVER_W, BTN_OVER_H,
                      "PLAY AGAIN", "A", true);
        text_bot(fb, "START: QUIT TO LOADER", BOT_W / 2, 154,
                 BB_FONT_SMALL, s_p_hint, 1);
        s_overBotUiDrawn = true;
    }
}

static void bot_draw_backdrop(u16 *fb)
{
    // Plain vertical gradient used by pause screens (the play template
    // additionally contains the baked aim grid and tray slots).
    for (int y = 0; y < BOT_H; y++) {
        int t = (y * 255) / (BOT_H - 1);
        u16 c = rgb555(mix_ch(11, 18, t), mix_ch(15, 25, t),
                       mix_ch(40, 64, t));
        hspan16(fb, 0, BOT_W, y, c, 32);
    }
}

// Launch-screen backdrop (prototype): deep navy gradient with blocky
// blue/purple squares tucked around the corners, echoing the top-screen decor.
static void bot_title_bg(u16 *fb)
{
    for (int y = 0; y < BOT_H; y++) {
        int t = (y * 255) / (BOT_H - 1);
        u16 c = rgb555(mix_ch(5, 8, t), mix_ch(8, 12, t),
                       mix_ch(22, 38, t));
        hspan16(fb, 0, BOT_W, y, c, 32);
    }

    static const int blocks[][7] = {
        {  10,  12, 22, 22, 18, 28, 78 },
        { 210,  -8, 48, 48, 18, 30, 84 },
        { 224,  46, 20, 20, 38, 24, 68 },
        { 176,  -4, 22, 22, 38, 24, 68 },
        {   0, 124, 34, 36, 36, 23, 66 },
        {   0, 160, 44, 34, 22, 15, 44 },
        {  42, 150, 42, 42, 18, 28, 78 },
        {  28, 172, 18, 20, 22, 34, 92 },
        { 204, 146, 36, 36, 36, 23, 66 },
        { 238, 120, 18, 30, 18, 28, 78 },
        { 224,  86, 22, 24, 22, 34, 92 },
        {  86, 164, 18, 18, 14, 22, 62 },
        { 118, 174, 14, 14, 38, 24, 68 },
    };
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        fill_rect16(fb, blocks[i][0], blocks[i][1], blocks[i][2],
                    blocks[i][3], rgb555(blocks[i][4], blocks[i][5],
                                         blocks[i][6]), 32);
    }
}

static void bot_draw_title_prompt(App *a, u16 *fb)
{
    const int pcx = BOT_W / 2;
    const int lx0 = 22, lx1 = BOT_W - 22;
    const int lineY[2] = { 76, 112 };
    for (int i = 0; i < 2; i++) {
        int y = lineY[i];
        // Soft coloured bloom around a crisp two-pixel accent line.
        fill_rect16(fb, lx0, y - 2, lx1 - lx0, 6,
                    rgb555(70, 80, 230), alpha255_to_32(22));
        fill_rect16(fb, lx0, y, lx1 - lx0, 2, rgb555(98, 108, 250), 32);
        fill_rect16(fb, lx0 + 4, y, lx1 - lx0 - 8, 1,
                    rgb555(166, 174, 255), 32);
    }

    // Smooth pale lavender/white pulse for the touch prompt.
    fx_t blink = FX(0.55f) + fx_mul(FX(0.45f), sin_clock(a->time, FX(0.509f), 0));
    int k = 140 + fx_to_int(blink * 115);
    int r = 210 + (k * 45) / 255;
    int g = 220 + (k * 35) / 255;
    int ty = bb_center_y(BB_FONT_MEDIUM, 0, BOT_H);
    text_top_glow(fb, "TOUCH TO PLAY", pcx, ty, BB_FONT_MEDIUM,
                  rgb555(r, g, 255), rgb555(78, 92, 248),
                  rgb555(4, 6, 20), 1);
}

static void draw_bottom(App *a, u16 *fb)
{
    if (a->state == ST_OVER) {
        s_botPlayActive = false;
        bot_draw_gameover_ui(a, fb);
        return;
    }

    if (a->state == ST_PLAY) {
        bool danger = (a->danger != 0);
        bool needFull = !s_botPlayActive;
        int curSel = (a->cur.active && a->cur.slot >= 0) ? a->cur.slot : -1;
        uint64_t curGhost = bot_ghost_cells(a);
        uint64_t dirty = 0;
        bool cellsClean = needFull;

        if (needFull) {
            dmaCopyWords(0, s_botTemplate, fb, sizeof(s_botTemplate));
            for (int y = 0; y < BOARD_H; y++)
                for (int x = 0; x < BOARD_W; x++)
                    s_botCellColor[y][x] = -1;
            s_botPrevGhostCells = 0;
            for (int i = 0; i < NUM_SLOTS; i++)
                s_botPrevTray[i].valid = false;
            s_botPrevRet.valid = false;
            s_botPrevDrag.valid = false;
            s_botPrevSel = -1;
        } else {
            for (int i = 0; i < NUM_SLOTS; i++) {
                if (s_botPrevTray[i].valid)
                    restore_tpl_rect(fb, s_botTemplate, s_botPrevTray[i].x,
                                     s_botPrevTray[i].y, s_botPrevTray[i].w,
                                     s_botPrevTray[i].h);
            }
            if (s_botPrevRet.valid) {
                restore_tpl_rect(fb, s_botTemplate, s_botPrevRet.x,
                                 s_botPrevRet.y, s_botPrevRet.w,
                                 s_botPrevRet.h);
                bot_mark_dirty_rect(&dirty, s_botPrevRet.x, s_botPrevRet.y,
                                    s_botPrevRet.w, s_botPrevRet.h);
            }
            if (s_botPrevDrag.valid) {
                restore_tpl_rect(fb, s_botTemplate, s_botPrevDrag.x,
                                 s_botPrevDrag.y, s_botPrevDrag.w,
                                 s_botPrevDrag.h);
                bot_mark_dirty_rect(&dirty, s_botPrevDrag.x, s_botPrevDrag.y,
                                    s_botPrevDrag.w, s_botPrevDrag.h);
            }
            if (s_botPrevSel >= 0 && s_botPrevSel != curSel) {
                int ox, oy;
                slot_center(s_botPrevSel, &ox, &oy);
                restore_tpl_rect(fb, s_botTemplate, ox - SLOT_W / 2 + 4,
                                 TRAY_Y, SLOT_W - 8, BOT_H - TRAY_Y - 4);
            }
        }

        // Cells whose resting block changed, plus ghost cells from this/prev frame.
        for (int y = 0; y < BOARD_H; y++) {
            for (int x = 0; x < BOARD_W; x++) {
                if (s_botCellColor[y][x] != a->g.board[y][x])
                    dirty |= (uint64_t)1 << (y * BOARD_W + x);
            }
        }
        dirty |= s_botPrevGhostCells | curGhost;

        if (!cellsClean) {
            uint64_t dm = dirty;
            while (dm) {
                int bit = 0;
                uint64_t t = dm;
                while (!(t & 1)) { t >>= 1; bit++; }
                dm &= dm - 1;
                int cx = bit % BOARD_W;
                int cy = bit / BOARD_W;
                restore_tpl_rect(fb, s_botTemplate,
                                 AIM_X + cx * AIM_CELL - 1,
                                 AIM_Y + cy * AIM_CELL - 1,
                                 AIM_CELL + 2, AIM_CELL + 2);
            }
        }

        // Danger heat or danger->normal transition: only the outer frame ring
        // and empty cells are redrawn; occupied blocks stay cached.
        if (danger || s_botPrevFullAim) {
            fx_t dg = a->danger;
            fx_t pulse = FX(0.55f) + fx_mul(FX(0.45f), sin_clock(a->time, FX(0.875f), 0));
            fx_t heat = fx_mul(dg, pulse);
            int hi = clamp_i(fx_to_int(heat * 255), 0, 255);
            int dgi = clamp_i(fx_to_int(dg * 255), 0, 255);
            u16 heatFrame = rgb555(mix_ch(26, 176, hi), mix_ch(35, 40, hi),
                                   mix_ch(86, 52, hi));
            round_rect_ring16(fb, AIM_X - 5, AIM_Y - 5, AIM_SZ + 10,
                              AIM_SZ + 10, 6, AIM_X - 2, AIM_Y - 2,
                              AIM_SZ + 4, AIM_SZ + 4, 4, heatFrame, 32);
            u16 emptyAim = rgb555(mix_ch(19, 45, dgi), mix_ch(26, 21, dgi),
                                  mix_ch(60, 40, dgi));
            for (int y = 0; y < BOARD_H; y++) {
                for (int x = 0; x < BOARD_W; x++) {
                    if (a->g.board[y][x] < 0)
                        fill_rect16(fb, AIM_X + x * AIM_CELL + 1,
                                    AIM_Y + y * AIM_CELL + 1, AIM_CELL - 2,
                                    AIM_CELL - 2, emptyAim, 32);
                }
            }
        }

        // Draw resting blocks only for dirty cells.
        {
            uint64_t dm = dirty;
            while (dm) {
                int bit = 0;
                uint64_t t = dm;
                while (!(t & 1)) { t >>= 1; bit++; }
                dm &= dm - 1;
                int cx = bit % BOARD_W;
                int cy = bit / BOARD_W;
                int c = a->g.board[cy][cx];
                s_botCellColor[cy][cx] = (int8_t)c;
                if (c >= 0) {
                    draw_block16(fb, AIM_X + cx * AIM_CELL,
                                 AIM_Y + cy * AIM_CELL, AIM_CELL, c, 255,
                                 FX_ONE);
                }
            }
        }

        // Ghost on the mirror: opaque pre-blended colour (no per-pixel blend).
        if (a->ghost.show && a->ghost.inBounds) {
            const Shape *sh = &g_shapes[a->ghost.shapeIdx];
            u16 gcol = a->ghost.valid ? s_p_ghost_ok : s_p_ghost_bad;
            for (int i = 0; i < sh->n; i++) {
                int gx = a->ghost.gx + sh->cx[i];
                int gy = a->ghost.gy + sh->cy[i];
                if (gx < 0 || gx >= BOARD_W || gy < 0 || gy >= BOARD_H)
                    continue;
                fill_rect16(fb, AIM_X + gx * AIM_CELL + 1,
                            AIM_Y + gy * AIM_CELL + 1, AIM_CELL - 2,
                            AIM_CELL - 2, gcol, 32);
            }
        }

        bot_draw_tray(a, fb);

        s_botPrevGhostCells = curGhost;
        bot_piece_rects(a, s_botPrevTray, &s_botPrevRet, &s_botPrevDrag);
        s_botPrevSel = curSel;
        s_botPrevFullAim = danger;
        s_botPlayActive = true;
        return;
    }

    s_botPlayActive = false;

    if (a->state == ST_TITLE) {
        bot_title_bg(fb);
        bot_draw_title_prompt(a, fb);
        return;
    }

    bot_draw_backdrop(fb);

    if (a->state == ST_PAUSE) {
        draw_button16(fb, BTN_X, BTN_PAUSE_Y(0), BTN_W, BTN_H, "RESUME", "A", false);
        draw_button16(fb, BTN_X, BTN_PAUSE_Y(1), BTN_W, BTN_H, "RESTART", "X", false);
        draw_button16(fb, BTN_X, BTN_PAUSE_Y(2), BTN_W, BTN_H,
                      a->popupsOn ? "POPUPS: ON" : "POPUPS: OFF", "L", false);
        draw_button16(fb, BTN_X, BTN_PAUSE_Y(3), BTN_W, BTN_H, "SAVE & QUIT", "Y", false);
        return;
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
static bool s_inGameOver;

// Called once on the first ST_OVER frame: render the final gameplay frame for
// both screens into the canvases, build blurred+darkened targets, and reset
// the dissolve animation.
static void over_begin(App *a)
{
    AppState savedState = a->state;
    bool savedGhost = a->ghost.show;
    bool savedInBounds = a->ghost.inBounds;
    bool savedDrag = a->drag.active;
    bool savedRet = a->ret.active;
    bool savedShowFps = a->showFps;

    a->ghost.show = false;
    a->ghost.inBounds = false;
    a->drag.active = false;
    a->ret.active = false;
    a->showFps = false;         // keep the FPS meter out of the blurred target
    a->state = ST_PLAY;
    draw_top(a, s_topCanvas);
    draw_bottom(a, s_botCanvas);
    a->state = savedState;
    a->ghost.show = savedGhost;
    a->ghost.inBounds = savedInBounds;
    a->drag.active = savedDrag;
    a->ret.active = savedRet;
    a->showFps = savedShowFps;
    s_fpsBoxDrawn = false;

    s_topPlayActive = false;
    s_botPlayActive = false;

    int dark = alpha255_to_32(175);
    over_blur_target(s_topCanvas, s_overTopTgt, dark);
    over_blur_target(s_botCanvas, s_overBotTgt, dark);

    s_overReveal = 0;
    s_overTopStage = 0;
    s_overBotUiDrawn = false;
    s_overDrawnScore = 0xFFFFFFFFu;
}

void render_init(void)
{
    sine_init();
    over_init_pattern();
    bot_colors_init();
    deco_init();
    fx_reset();
    top_template_init();
    deco_sync(NULL, false);         // composite initial decor into the template
    bot_template_init();

    // Video mode 5 on both engines: layers 2 and 3 are extended bitmap BGs.
    videoSetMode(MODE_5_2D);
    videoSetModeSub(MODE_5_2D);

    vramSetBankA(VRAM_A_MAIN_BG_0x06000000);
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    vramSetBankC(VRAM_C_SUB_BG_0x06200000);

    s_topBg = bgInitHidden(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
    s_botBg = bgInitHiddenSub(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0);

    // Top: both 16bpp double-buffer halves are prefilled.  Bottom: one 16bpp
    // buffer in VRAM C; its RAM canvas is prefilled and copied at boot.
    s_topBuf[0] = (u16 *)0x06000000;
    s_topBuf[1] = (u16 *)0x06020000;
    s_botVram = (u16 *)0x06200000;

    setBackdropColor(rgb555(16, 22, 58));
    setBackdropColorSub(rgb15_pal(11, 15, 40));

    memcpy(s_topCanvas, s_topTemplate, sizeof(s_topTemplate));
    memcpy(s_botCanvas, s_botTemplate, sizeof(s_botTemplate));
    // s_botTemplate is static; s_topTemplate only changes when decor pixels
    // move (deco_tpl_recompute_rect flushes those rows).  Clean both here so
    // every full-screen template copy can use DMA (channel 0).
    DC_FlushRange(s_topTemplate, sizeof(s_topTemplate));
    DC_FlushRange(s_botTemplate, sizeof(s_botTemplate));
    DC_FlushRange(s_topCanvas, sizeof(s_topCanvas));
    DC_FlushRange(s_botCanvas, sizeof(s_botCanvas));
    dmaCopyWords(3, s_topCanvas, s_topBuf[0], sizeof(s_topCanvas));
    dmaCopyWords(3, s_topCanvas, s_topBuf[1], sizeof(s_topCanvas));
    dmaCopyWords(3, s_botCanvas, s_botVram, sizeof(s_botCanvas));

    s_topFront = 0;
    bgSetMapBase(s_topBg, 0);
    bgSetMapBase(s_botBg, 0);
    bgShow(s_topBg);
    bgShow(s_botBg);
}

void render_exit(void)
{
    // Nothing owned by the renderer is heap allocated.  Leave the screens in
    // a clean, dark state for the loader.
    while (dmaBusy(1)) {}
    fill_rect16(s_topBuf[s_topFront], 0, 0, TOP_W, TOP_H, rgb555(0, 0, 0), 32);
    memset(s_botCanvas, 0, sizeof(s_botCanvas));
    DC_FlushRange(s_botCanvas, sizeof(s_botCanvas));
    dmaCopyWords(3, s_botCanvas, s_botVram, sizeof(s_botCanvas));
}

void render_present(void)
{
    // The async top DMA started in render_frame() must be complete before the
    // hidden buffer becomes visible.
    while (dmaBusy(1)) {}

    // Top screen: flip to the freshly written 16bpp buffer.
    s_topFront ^= 1;
    bgSetMapBase(s_topBg, (unsigned int)(s_topFront ? 8 : 0));

    // Bottom screen (single-buffered 16bpp): DMA the finished RAM canvas into
    // VRAM C during VBlank.  Blocking until complete keeps the copy inside
    // VBlank (cache was already flushed at the end of render_frame).
    dmaCopyWords(3, s_botCanvas, s_botVram, sizeof(s_botCanvas));
}

void render_frame(App *a)
{
    fx_tick(FRAME_DT);
    deco_update(FRAME_DT);

    // Work out the line-completion preview once per frame, shared by the top
    // board and the bottom mirror.
    s_prevLines = 0;
    if (a->ghost.show && a->state == ST_PLAY && a->ghost.inBounds && a->ghost.valid)
        s_prevLines = game_preview_lines(&a->g, a->ghost.shapeIdx,
                                         a->ghost.gx, a->ghost.gy,
                                         s_prevRows, s_prevCols);

    // Game-over blur animation: start the dissolve on the first ST_OVER frame
    // and reveal newly crossed Bayer levels on both canvases each frame.
    if (a->state == ST_OVER) {
        if (!s_inGameOver) {
            s_inGameOver = true;
            over_begin(a);
        }
        int lvl;
        if (a->overT >= OVER_FADE_TIME)
            lvl = 64;
        else if (a->overT <= 0)
            lvl = 0;
        else
            lvl = (int)(((int64_t)a->overT * 64) / OVER_FADE_TIME);
        lvl = clamp_i(lvl, 0, 64);
        while (s_overReveal < lvl) {
            over_reveal_level(s_topCanvas, s_overTopTgt, s_overReveal);
            over_reveal_level(s_botCanvas, s_overBotTgt, s_overReveal);
            s_overReveal++;
        }
    } else {
        s_inGameOver = false;
    }

    // Draw the top into cached RAM, then let DMA copy it into the hidden VRAM
    // buffer while the CPU draws the bottom canvas.
    draw_top(a, s_topCanvas);
    DC_FlushRange(s_topCanvas, sizeof(s_topCanvas));
    dmaCopyWordsAsynch(1, s_topCanvas, s_topBuf[1 - s_topFront],
                       sizeof(s_topCanvas));

    // 16bpp bottom drawing also happens in cached RAM.  Flush now so the
    // VBlank presenter only has to start the DMA transfer.
    draw_bottom(a, s_botCanvas);
    DC_FlushRange(s_botCanvas, sizeof(s_botCanvas));
}
