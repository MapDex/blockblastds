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
// VRAM B at 0x06020000 (map base 0 and 8).  Sub engine (bottom): 8bpp
// bitmaps, 64KB each, both halves of VRAM C at 0x06200000/0x06210000
// (map base 0 and 4).  These are the exact allocations documented in the
// BlocksDS "Backgrounds" tutorial and the bg_bmp_16bit / bg_bmp_8bit examples.
// ---------------------------------------------------------------------------
#define TOP_STRIDE  256
#define BOT_STRIDE  256
#define TOP_PIXELS  (TOP_STRIDE * TOP_H)
#define BOT_PIXELS  (BOT_STRIDE * BOT_H)

static u16 *s_topBuf[2];
static u8 *s_botBuf[2];
static int s_topFront;
static int s_botFront;
static int s_topBg;
static int s_botBg;

// Pre-rendered static background layers in main RAM.  Copying these with the
// optimised libnds memcpy() is cheaper than recomputing gradients and card
// borders on every frame.
static u16 s_topTemplate[TOP_PIXELS] __attribute__((aligned(4)));
static u8 s_botTemplate[BOT_PIXELS] __attribute__((aligned(4)));

// Main RAM canvas for the 8bpp bottom screen.  The DS VRAM bus accepts 16/32
// bit stores reliably, but not lone 8-bit stores, so all paletted drawing is
// done here in cached RAM and copied to the hidden VRAM buffer as one aligned
// block at the end of the frame.
static u8 s_botCanvas[BOT_PIXELS] __attribute__((aligned(4)));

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

// Blend a direct-colour source over a direct-colour destination.  a32 is
// 0 (transparent) .. 32 (opaque).
static inline u16 blend555(u16 dst, u16 src, int a32)
{
    if (a32 <= 0)
        return dst;
    if (a32 >= 32)
        return src;
    int dr = dst & 31, dg = (dst >> 5) & 31, db = (dst >> 10) & 31;
    int sr = src & 31, sg = (src >> 5) & 31, sb = (src >> 10) & 31;
    int r = dr + (((sr - dr) * a32) >> 5);
    int g = dg + (((sg - dg) * a32) >> 5);
    int b = db + (((sb - db) * a32) >> 5);
    return (u16)(0x8000 | r | (g << 5) | (b << 10));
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
        while (n--)
            *p++ = col;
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
// Bottom-screen (8bpp) primitives.  Everything drawn here uses one of the 256
// palette entries built by palette_init(); index 0 is the backdrop colour.
// ---------------------------------------------------------------------------
static inline void px8(u8 *fb, int x, int y, u8 col)
{
    if (x >= 0 && x < BOT_W && y >= 0 && y < BOT_H)
        fb[y * BOT_STRIDE + x] = col;
}

static void hspan8(u8 *fb, int x0, int x1, int y, u8 col)
{
    if (y < 0 || y >= BOT_H)
        return;
    if (x0 < 0) x0 = 0;
    if (x1 > BOT_W) x1 = BOT_W;
    if (x0 >= x1)
        return;
    memset(&fb[y * BOT_STRIDE + x0], col, (size_t)(x1 - x0));
}

static void fill_rect8(u8 *fb, int x, int y, int w, int h, u8 col)
{
    if (w <= 0 || h <= 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > BOT_W) w = BOT_W - x;
    if (y + h > BOT_H) h = BOT_H - y;
    for (int yy = y; yy < y + h; yy++)
        hspan8(fb, x, x + w, yy, col);
}

static void round_rect8(u8 *fb, int x, int y, int w, int h, int r, u8 col)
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
        hspan8(fb, x + inset, x + w - inset, y + yy, col);
    }
}

// ---------------------------------------------------------------------------
// Bottom palette indices
// ---------------------------------------------------------------------------
enum {
    SH_TOP = 0, SH_LEFT, SH_RIGHT, SH_BOTTOM, SH_FACE_HI, SH_FACE, SH_COUNT
};

static u16 s_botPal[256];
static int s_palCount;

static int s_p_bg[16];
static int s_p_block[NUM_COLORS][SH_COUNT];
static int s_p_block_dim[NUM_COLORS][SH_COUNT];
static int s_p_aim_cell[NUM_COLORS];
static int s_p_aim_top[NUM_COLORS];

static int s_p_frame_inner;
static int s_p_heat_frame[8];
static int s_p_heat_empty[8];
static int s_p_tray_outer;
static int s_p_tray_inner;
static int s_p_tray_sel_outer;
static int s_p_tray_sel_inner;
static int s_p_tray_sel_line;
static int s_p_white;
static int s_p_muted;
static int s_p_label;
static int s_p_shadow;
static int s_p_yellow;
static int s_p_gold;
static int s_p_green;
static int s_p_red;
static int s_p_orange;
static int s_p_cyan;
static int s_p_purple;
static int s_p_hint;
static int s_p_button_txt;
static int s_p_button_hint;
static int s_p_ghost_ok;
static int s_p_ghost_bad;
static int s_p_drag_shadow;
static int s_p_gray_dim;

static int pal_add(int r, int g, int b)
{
    if (s_palCount >= 256)
        return 0;
    int idx = s_palCount++;
    s_botPal[idx] = rgb15_pal(clamp_i(r, 0, 255), clamp_i(g, 0, 255), clamp_i(b, 0, 255));
    return idx;
}

static int pal_add_shaded(int colorIdx, int f)
{
    int r, g, b;
    shade_rgb(colorIdx, f, &r, &g, &b);
    return pal_add(r, g, b);
}

static int pal_add_mixed(int r1, int g1, int b1, int r2, int g2, int b2, int t)
{
    return pal_add(mix_ch(r1, r2, t), mix_ch(g1, g2, t), mix_ch(b1, b2, t));
}

static void palette_init(void)
{
    s_palCount = 0;
    memset(s_botPal, 0, sizeof(s_botPal));

    // Background gradient (dark navy, top to bottom).  Index 0 doubles as the
    // backdrop colour for the sub engine.
    for (int i = 0; i < 16; i++) {
        int t = (i * 255) / 15;
        s_p_bg[i] = pal_add(mix_ch(11, 18, t), mix_ch(15, 25, t), mix_ch(40, 64, t));
    }

    // Solid block shades + dimmed variants for pieces that fit nowhere.
    const int shadeVals[SH_COUNT] = { 42, 16, -28, -42, 14, 0 };
    for (int c = 0; c < NUM_COLORS; c++) {
        for (int s = 0; s < SH_COUNT; s++) {
            int r, g, b;
            shade_rgb(c, shadeVals[s], &r, &g, &b);
            s_p_block[c][s] = pal_add(r, g, b);
            // 32% piece over the dark tray interior (16,22,56)
            s_p_block_dim[c][s] = pal_add_mixed(16, 22, 56, r, g, b, 82);
        }
        s_p_aim_cell[c] = pal_add_shaded(c, -22);
        s_p_aim_top[c] = pal_add_shaded(c, 18);
    }

    for (int i = 0; i < 8; i++) {
        int t = (i * 255) / 7;
        s_p_heat_frame[i] = pal_add(mix_ch(26, 176, t), mix_ch(35, 40, t), mix_ch(86, 52, t));
        s_p_heat_empty[i] = pal_add(mix_ch(19, 45, t), mix_ch(26, 21, t), mix_ch(60, 40, t));
    }

    s_p_frame_inner    = pal_add(9, 12, 34);
    s_p_tray_outer     = pal_add(22, 30, 76);
    s_p_tray_inner     = pal_add(16, 22, 56);
    s_p_tray_sel_outer = pal_add(46, 62, 140);
    s_p_tray_sel_inner = pal_add(34, 46, 112);
    s_p_tray_sel_line  = pal_add(210, 220, 250);
    s_p_white          = pal_add(255, 255, 255);
    s_p_muted          = pal_add(140, 156, 220);
    s_p_label          = pal_add(150, 166, 232);
    s_p_shadow         = pal_add(8, 10, 30);
    s_p_yellow         = pal_add(250, 214, 92);
    s_p_gold           = pal_add(255, 236, 160);
    s_p_green          = pal_add(120, 232, 140);
    s_p_red            = pal_add(255, 120, 120);
    s_p_orange         = pal_add(255, 180, 60);
    s_p_cyan           = pal_add(80, 210, 240);
    s_p_purple         = pal_add(190, 140, 250);
    s_p_hint           = pal_add(120, 134, 200);
    s_p_button_txt     = pal_add(240, 244, 255);
    s_p_button_hint    = pal_add(150, 166, 232);
    s_p_ghost_ok       = pal_add_mixed(24, 31, 70, 255, 255, 255, 97);
    s_p_ghost_bad      = pal_add_mixed(24, 31, 70, 244, 74, 74, 97);
    s_p_drag_shadow    = pal_add(6, 9, 26);
    s_p_gray_dim       = pal_add(74, 82, 122);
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

static int bb_char_advance(int fid, char ch)
{
    int c = (unsigned char)ch;
    if (c < BB_FONT_FIRST || c > BB_FONT_LAST)
        c = '?';
    return bb_fonts[fid].glyphs[c - BB_FONT_FIRST].advance;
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

// Bottom screen: 8bpp palette.  Dithering small glyphs looked broken, so the
// coverage mask is reduced to clean, solid stems with a fixed threshold.  The
// proportional DejaVu shapes stay smooth and crisp, and the text reads well on
// every background colour.
static void text_bot(u8 *fb, const char *s, int x, int y, int fid, u8 color, int align)
{
    if (fid < 0 || fid > BB_FONT_LARGE)
        return;
    const BbFont *f = &bb_fonts[fid];
    if (align == 1)
        x -= bb_text_width(fid, s) / 2;
    else if (align == 2)
        x -= bb_text_width(fid, s);

    const int cutoff = (fid == BB_FONT_SMALL) ? 92 : 112;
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
                if (yy < 0 || yy >= BOT_H)
                    continue;
                const uint8_t *srow = src + row * g->w;
                for (int colm = 0; colm < g->w; colm++) {
                    if (srow[colm] >= cutoff) {
                        int xx = gx + colm;
                        if (xx >= 0 && xx < BOT_W)
                            px8(fb, xx, yy, color);
                    }
                }
            }
        }
        pen += g->advance;
    }
}

static void text_bot_shadow(u8 *fb, const char *s, int x, int y, int fid,
                            u8 col, u8 shadow, int align)
{
    text_bot(fb, s, x + 1, y + 1, fid, shadow, align);
    text_bot(fb, s, x, y, fid, col, align);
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

static void deco_draw(u16 *fb)
{
    for (int i = 0; i < NUM_DECO; i++) {
        Deco *d = &s_deco[i];
        int r, g, b;
        shade_rgb(d->col, 10, &r, &g, &b);
        int x = fx_to_int(d->x);
        int y = fx_to_int(d->y);
        int s = fx_to_int(d->size);
        fill_rect16(fb, x, y, s, s, rgb555(r, g, b), d->alpha32);
    }
}

// ---------------------------------------------------------------------------
// Block rendering
// ---------------------------------------------------------------------------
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

    for (int row = 0; row < s; row++) {
        int yy = y0 + row;
        if (row < b) {
            hspan16(fb, x0, x0 + s, yy, c_top, a32);
        } else if (row >= s - b) {
            hspan16(fb, x0, x0 + s, yy, c_bottom, a32);
        } else {
            // Face gradient, darker toward the bottom.
            int faceRows = s - 2 * b;
            int k = row - b;
            int denom = (faceRows > 1) ? (faceRows - 1) : 1;
            u16 c_face = rgb555(hr + ((fr - hr) * k) / denom,
                                hg + ((fg - hg) * k) / denom,
                                hb + ((fb_ - hb) * k) / denom);
            hspan16(fb, x0, x0 + s, yy, c_face, a32);
            hspan16(fb, x0, x0 + b, yy, c_left, a32);
            hspan16(fb, x0 + s - b, x0 + s, yy, c_right, a32);
        }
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

static void draw_block8(u8 *fb, int x, int y, int size, int col,
                        bool dim, bool shadow)
{
    if (size <= 0)
        return;
    int s = size;
    int margin = (s >= 8) ? 1 : 0;
    int x0 = x + margin;
    int y0 = y + margin;
    s -= margin * 2;
    if (s < 2)
        return;

    int b = s / 5;
    if (b < 1) b = 1;
    if (b > 3) b = 3;

    const int *pal = dim ? s_p_block_dim[col] : s_p_block[col];

    if (shadow) {
        fill_rect8(fb, x0 + 2, y0 + 2, s, s, (u8)s_p_drag_shadow);
    }

    for (int row = 0; row < s; row++) {
        int yy = y0 + row;
        if (row < b) {
            hspan8(fb, x0, x0 + s, yy, (u8)pal[SH_TOP]);
        } else if (row >= s - b) {
            hspan8(fb, x0, x0 + s, yy, (u8)pal[SH_BOTTOM]);
        } else {
            int faceRows = s - 2 * b;
            int k = row - b;
            int denom = (faceRows > 1) ? (faceRows - 1) : 1;
            // Two fixed face shades (hi and base) give a simple glossy look
            // without adding a full gradient ramp to the 8bpp palette.
            u8 face = (u8)((k * 2 < denom) ? pal[SH_FACE_HI] : pal[SH_FACE]);
            hspan8(fb, x0, x0 + s, yy, face);
            hspan8(fb, x0, x0 + b, yy, (u8)pal[SH_LEFT]);
            hspan8(fb, x0 + s - b, x0 + s, yy, (u8)pal[SH_RIGHT]);
        }
    }
}

static void draw_shape8(u8 *fb, const Shape *sh, int px, int py, int cell,
                        bool dim, bool shadow)
{
    for (int i = 0; i < sh->n; i++) {
        draw_block8(fb, px + sh->cx[i] * cell, py + sh->cy[i] * cell,
                    cell, sh->color, dim, shadow);
    }
}

// ---------------------------------------------------------------------------
// Button drawing (bottom screen, palette indices)
// ---------------------------------------------------------------------------
static void draw_button8(u8 *fb, int x, int y, int w, int h, const char *label,
                         const char *hint, bool hot)
{
    round_rect8(fb, x, y, w, h, 7, (u8)s_p_tray_outer);
    round_rect8(fb, x + 2, y + 2, w - 4, h - 4, 6,
                (u8)(hot ? s_p_tray_sel_outer : s_p_tray_inner));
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
                    (u8)s_p_button_txt, (u8)s_p_shadow, 1);
    if (hint)
        text_bot(fb, hint, x + w - 9, bb_center_y(BB_FONT_SMALL, y, h),
                 BB_FONT_SMALL, (u8)s_p_button_hint, 2);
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
        hspan16(s_topTemplate, 0, TOP_W, y, c, 32);
    }

    // Right-hand panel cards (score, best, combo only).
    draw_card16(s_topTemplate, PANEL_X, PANEL_SCORE_Y, PANEL_W, PANEL_SCORE_H);
    draw_card16(s_topTemplate, PANEL_X, PANEL_BEST_Y,  PANEL_W, PANEL_BEST_H);
    draw_card16(s_topTemplate, PANEL_X, PANEL_COMBO_Y, PANEL_W, PANEL_COMBO_H);

    const int pcx = PANEL_X + PANEL_W / 2;
    u16 labelCol = rgb555(140, 156, 220);
    text_top(s_topTemplate, "SCORE", pcx, PANEL_SCORE_Y + 6, BB_FONT_SMALL, labelCol, 1);
    text_top(s_topTemplate, "BEST",  pcx, PANEL_BEST_Y + 5,  BB_FONT_SMALL, labelCol, 1);
    text_top(s_topTemplate, "COMBO", pcx, PANEL_COMBO_Y + 5, BB_FONT_SMALL, labelCol, 1);
}

static void bot_template_init(void)
{
    for (int y = 0; y < BOT_H; y++) {
        int band = (y * 15 + (BOT_H - 1) / 2) / (BOT_H - 1);
        if (band < 0) band = 0;
        if (band > 15) band = 15;
        hspan8(s_botTemplate, 0, BOT_W, y, (u8)s_p_bg[band]);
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

static void top_draw_popups(u16 *fb)
{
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

static void top_draw_praise(u16 *fb, App *a)
{
    if (a->praise.dur <= 0 || a->praise.t >= a->praise.dur)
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
    // LARGE (28px) fits the widest string ("UNSTOPPABLE!") across the screen.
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

static void top_draw_board(App *a, u16 *fb)
{
    int sx = s_shakeX, sy = s_shakeY;
    int bx = BOARD_PX + sx;
    int by = BOARD_PY + sy;

    fx_t dg = a->danger;
    fx_t pulse = FX(0.55f) + fx_mul(FX(0.45f), sin_clock(a->time, FX(0.875f), 0));
    fx_t heat = fx_mul(dg, pulse);
    int heatI = clamp_i(fx_to_int(heat * 100), 0, 100);

    // Danger halo: a few hollow rounded rings rather than a filled glow, so
    // crowded boards stay cheap to draw.
    if (dg > FX(0.02f)) {
        for (int i = 3; i >= 1; i--) {
            int pad = 7 + i * 4;
            // heat (Q16 0..1) * FX(44/i) is a Q32 product; shift 32 to get
            // the 0..44 alpha value instead of saturating to opaque red.
            int a = clamp_i((int)(((int64_t)heat * FX(44.0f / (float)i)) >> 32), 0, 255);
            u16 ringCol = rgb555(235, 60, 80);
            fill_rect16(fb, bx - pad, by - pad, BOARD_SZ + pad * 2, 4, ringCol,
                        alpha255_to_32(a));
            fill_rect16(fb, bx - pad, by + BOARD_SZ + pad - 4, BOARD_SZ + pad * 2, 4,
                        ringCol, alpha255_to_32(a));
            fill_rect16(fb, bx - pad, by - pad + 4, 4, BOARD_SZ + pad * 2 - 8,
                        ringCol, alpha255_to_32(a));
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

    int dgi = fx_to_int(dg * 100);
    u16 emptyCell = rgb555(mix_ch(20, 46, dgi * 255 / 100),
                           mix_ch(27, 22, dgi * 255 / 100),
                           mix_ch(62, 42, dgi * 255 / 100));

    // Empty cells form the floor of the tray.
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            if (a->g.board[y][x] < 0)
                fill_rect16(fb, bx + x * CELL + 1, by + y * CELL + 1,
                            CELL - 2, CELL - 2, emptyCell, 32);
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

    // Ghost piece + line-completion glow + rejection marks.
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
                draw_shape16(fb, sh, bx + a->ghost.gx * CELL,
                             by + a->ghost.gy * CELL, CELL, 140, FX_ONE);
                for (int i = 0; i < sh->n; i++) {
                    int cx = bx + (a->ghost.gx + sh->cx[i]) * CELL;
                    int cy = by + (a->ghost.gy + sh->cy[i]) * CELL;
                    fill_rect16(fb, cx + 1, cy + 1, CELL - 2, 2,
                                rgb555(255, 255, 255), alpha255_to_32(110));
                }
            } else {
                for (int i = 0; i < sh->n; i++) {
                    int gx = a->ghost.gx + sh->cx[i];
                    int gy = a->ghost.gy + sh->cy[i];
                    if (gx >= 0 && gx < BOARD_W && gy >= 0 && gy < BOARD_H) {
                        fill_rect16(fb, bx + gx * CELL + 1, by + gy * CELL + 1,
                                    CELL - 2, CELL - 2, rgb555(244, 74, 74),
                                    alpha255_to_32(92));
                    }
                }
            }
        } else {
            // Floating free-form while aiming off-grid (kept inside the
            // screen so it remains visible while being lifted).
            draw_shape16(fb, sh, a->ghost.floatX, a->ghost.floatY, CELL, 102,
                         FX(0.95f));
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

static void top_draw_hud(App *a, u16 *fb)
{
    char tmp[32];
    const int pcx = PANEL_X + PANEL_W / 2;
    u16 shadow = rgb555(8, 10, 30);
    u16 white = rgb555(255, 255, 255);
    u16 muted = rgb555(140, 156, 220);
    u16 yellow = rgb555(250, 214, 92);

    static const int valueFonts[] = { BB_FONT_MEDIUM, BB_FONT_BODY, BB_FONT_SMALL };

    // Score ticker (fit the widest 6-digit values inside the 82px card).
    snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)a->scoreDisp);
    int vf = fit_font(tmp, PANEL_W - 8, valueFonts, 3);
    int sy = PANEL_SCORE_Y + (vf == BB_FONT_MEDIUM ? 19 : (vf == BB_FONT_BODY ? 21 : 23));
    text_top_shadow(fb, tmp, pcx, sy, vf, white, shadow, 1);

    // Best score: slightly smaller than the score so long values stay inside
    // the card.  It pulses gold while a new best is being celebrated.
    static const int bestFonts[] = { BB_FONT_BODY, BB_FONT_SMALL };
    snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)a->g.best);
    vf = fit_font(tmp, PANEL_W - 10, bestFonts, 2);
    sy = PANEL_BEST_Y + (vf == BB_FONT_BODY ? 18 : 20);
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

static void top_draw_overlays(App *a, u16 *fb)
{
    char tb[40];
    const int pcx = TOP_W / 2;
    u16 shadow = rgb555(8, 10, 30);
    if (a->state == ST_TITLE) {
        fill_rect16(fb, 0, 0, TOP_W, TOP_H, rgb555(8, 10, 30),
                    alpha255_to_32(244));

        // Big colourful logo; each letter bobs gently.
        static const char *logo = "BLOCK BLAST";
        static const int logoCols[11] = {
            COL_ORANGE, COL_YELLOW, COL_GREEN, COL_CYAN, COL_BLUE,
            0, COL_PURPLE, COL_PINK, COL_RED, COL_ORANGE, COL_YELLOW
        };
        int lw = bb_text_width(BB_FONT_LARGE, logo);
        int cx = (TOP_W - lw) / 2;
        for (int i = 0; logo[i]; i++) {
            if (logo[i] != ' ') {
                // sin(time*2.4 + i*0.55 rad): 0.382 turns/s, 0.0875 turns/char
                fx_t bob = sin_clock(a->time, FX(0.382f), FX(0.0875f) * i);
                int dy = fx_to_int(bob * 10) / 4;        // ~ +-2 px
                int r, g, b;
                shade_rgb(logoCols[i], 18, &r, &g, &b);
                char one[2] = { logo[i], 0 };
                text_top(fb, one, cx + 2, 34 + dy + 2, BB_FONT_LARGE, shadow, 0);
                text_top(fb, one, cx, 34 + dy, BB_FONT_LARGE, rgb555(r, g, b), 0);
            }
            cx += bb_char_advance(BB_FONT_LARGE, logo[i]);
        }

        text_top(fb, "FOR NINTENDO DS", pcx, 72, BB_FONT_SMALL,
                 rgb555(160, 176, 240), 1);

        snprintf(tb, sizeof(tb), "BEST %lu", (unsigned long)a->g.best);
        text_top_shadow(fb, tb, pcx, 90, BB_FONT_MEDIUM, rgb555(250, 214, 92),
                        shadow, 1);

        if (!a->audioOk)
            text_top(fb, "AUDIO UNAVAILABLE - RUNNING SILENT", pcx, 124,
                     BB_FONT_SMALL, rgb555(244, 176, 120), 1);

        text_top(fb, "MADE BY MAPDEX", pcx, 142, BB_FONT_BODY,
                 rgb555(176, 190, 244), 1);
        return;
    }

    if (a->state == ST_PAUSE) {
        fill_rect16(fb, 0, 0, TOP_W, TOP_H, rgb555(8, 10, 30),
                    alpha255_to_32(170));
        text_top_shadow(fb, "PAUSED", pcx, 44, BB_FONT_LARGE,
                        rgb555(255, 255, 255), shadow, 1);
        text_top(fb, "PICK AN OPTION BELOW", pcx, 88, BB_FONT_BODY,
                 rgb555(176, 190, 244), 1);
        return;
    }

    if (a->state == ST_OVER && a->overT > FX(0.9f)) {
        fx_t k = (a->overT - FX(0.9f)) / FX(0.5f);
        k = FX_CLAMP01(k);
        fill_rect16(fb, 0, 0, TOP_W, TOP_H, rgb555(8, 10, 30),
                    alpha255_to_32(fx_to_int(k * 175)));
        if (a->overT > FX(1.2f)) {
            static const int overFonts[] = { BB_FONT_LARGE, BB_FONT_MEDIUM, BB_FONT_BODY };
            fx_t in = ease_out_back((a->overT - FX(1.2f)) / FX(0.35f));
            int yoff = (in < FX_ONE) ? fx_to_int((FX_ONE - in) * 10) / 2 : 0;
            text_top_shadow(fb, "GAME OVER", pcx, 28 + yoff, BB_FONT_LARGE,
                            rgb555(255, 120, 120), shadow, 1);
            text_top(fb, "SCORE", pcx, 72, BB_FONT_SMALL,
                     rgb555(150, 166, 232), 1);
            snprintf(tb, sizeof(tb), "%lu", (unsigned long)a->scoreDisp);
            int vf = fit_font(tb, 190, overFonts, 3);
            text_top_shadow(fb, tb, pcx, 86, vf, rgb555(255, 255, 255), shadow, 1);
            if (a->newBest) {
                fx_t p = FX_ONE + fx_mul(FX(0.10f), sin_clock(a->time, FX(1.432f), 0));
                int r, g, b;
                shade_rgb(COL_YELLOW, 25 + fx_to_int(p * 10), &r, &g, &b);
                text_top_shadow(fb, "NEW BEST!", pcx, 128, BB_FONT_MEDIUM,
                                rgb555(r, g, b), shadow, 1);
            } else {
                snprintf(tb, sizeof(tb), "BEST %lu", (unsigned long)a->g.best);
                text_top(fb, tb, pcx, 128, BB_FONT_MEDIUM, rgb555(250, 214, 92), 1);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Game-over background blur
//
// The top-screen game-over panel is drawn over a blurred snapshot of the
// board, HUD and backdrop so the background cannot compete with the text.
// The snapshot is captured once (just as the veil starts to fade in) and
// reused, so the blur costs nothing during normal play and the 60 fps loop
// only pays for one 96 KB copy per frame while the game-over panel is shown.
// ---------------------------------------------------------------------------
#define OVER_BLUR_RADIUS  4
#define OVER_BLUR_WINDOW  (OVER_BLUR_RADIUS * 2 + 1)
#define OVER_BLUR_HALF    (OVER_BLUR_WINDOW / 2)

static u16 s_overBlurTmp[TOP_PIXELS] __attribute__((aligned(4)));
static u16 s_overBlurImage[TOP_PIXELS] __attribute__((aligned(4)));
static bool s_overBlurReady;

static void over_blur_capture(const u16 *src)
{
    // Horizontal box pass: src -> s_overBlurTmp.
    for (int y = 0; y < TOP_H; y++) {
        const u16 *row = src + y * TOP_STRIDE;
        u16 *dst = s_overBlurTmp + y * TOP_STRIDE;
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
            dst[x] = (u16)(0x8000 | r | (g << 5) | (b << 10));

            int xo = clamp_i(x - OVER_BLUR_RADIUS, 0, TOP_W - 1);
            int xi = clamp_i(x + OVER_BLUR_RADIUS + 1, 0, TOP_W - 1);
            u16 po = row[xo];
            u16 pi = row[xi];
            sr += (pi & 31) - (po & 31);
            sg += ((pi >> 5) & 31) - ((po >> 5) & 31);
            sb += ((pi >> 10) & 31) - ((po >> 10) & 31);
        }
    }

    // Vertical box pass: s_overBlurTmp -> s_overBlurImage.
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
            s_overBlurImage[y * TOP_STRIDE + x] =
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

static void draw_top(App *a, u16 *fb)
{
    memcpy(fb, s_topTemplate, sizeof(s_topTemplate));
    deco_draw(fb);

    top_draw_board(a, fb);
    top_draw_hud(a, fb);
    top_draw_praise(fb, a);

    // Blur the board/HUD behind the game-over veil.
    if (a->state == ST_OVER && a->overT > FX(0.9f)) {
        if (!s_overBlurReady) {
            over_blur_capture(fb);
            s_overBlurReady = true;
        }
        memcpy(fb, s_overBlurImage, sizeof(s_overBlurImage));
    } else if (a->state != ST_OVER) {
        s_overBlurReady = false;
    }

    top_draw_overlays(a, fb);       // particles and popups go on top of veils
    top_draw_particles(fb);
    top_draw_popups(fb);
}

// ---------------------------------------------------------------------------
// Bottom-screen frame rendering
// ---------------------------------------------------------------------------
static void bot_draw_play(App *a, u8 *fb)
{
    // Aim-grid mirror: heats up with the same danger signal as the top board.
    fx_t dg = a->danger;
    fx_t pulse = FX(0.55f) + fx_mul(FX(0.45f), sin_clock(a->time, FX(0.875f), 0));
    fx_t heat = fx_mul(dg, pulse);
    int hi = clamp_i(fx_to_int(heat * 7), 0, 7);
    int dgi = clamp_i(fx_to_int(dg * 7), 0, 7);

    round_rect8(fb, AIM_X - 5, AIM_Y - 5, AIM_SZ + 10, AIM_SZ + 10, 6,
                (u8)s_p_heat_frame[hi]);
    round_rect8(fb, AIM_X - 2, AIM_Y - 2, AIM_SZ + 4, AIM_SZ + 4, 4,
                (u8)s_p_frame_inner);

    u8 emptyAim = (u8)s_p_heat_empty[dgi];
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            int cx = AIM_X + x * AIM_CELL;
            int cy = AIM_Y + y * AIM_CELL;
            int c = a->g.board[y][x];
            if (c < 0) {
                fill_rect8(fb, cx + 1, cy + 1, AIM_CELL - 2, AIM_CELL - 2, emptyAim);
            } else {
                fill_rect8(fb, cx + 1, cy + 1, AIM_CELL - 2, AIM_CELL - 2,
                           (u8)s_p_aim_cell[c]);
                fill_rect8(fb, cx + 1, cy + 1, AIM_CELL - 2, 2,
                           (u8)s_p_aim_top[c]);
            }
        }
    }

    // Ghost on the mirror.
    if (a->ghost.show && a->ghost.inBounds) {
        const Shape *sh = &g_shapes[a->ghost.shapeIdx];
        u8 gcol = (u8)(a->ghost.valid ? s_p_ghost_ok : s_p_ghost_bad);
        for (int i = 0; i < sh->n; i++) {
            int gx = a->ghost.gx + sh->cx[i];
            int gy = a->ghost.gy + sh->cy[i];
            if (gx < 0 || gx >= BOARD_W || gy < 0 || gy >= BOARD_H)
                continue;
            fill_rect8(fb, AIM_X + gx * AIM_CELL + 1, AIM_Y + gy * AIM_CELL + 1,
                       AIM_CELL - 2, AIM_CELL - 2, gcol);
        }
    }

    // Tray slots.
    for (int i = 0; i < NUM_SLOTS; i++) {
        int ox, oy;
        slot_center(i, &ox, &oy);
        bool sel = a->cur.active && a->cur.slot == i;
        round_rect8(fb, ox - SLOT_W / 2 + 4, TRAY_Y, SLOT_W - 8,
                    BOT_H - TRAY_Y - 4, 7,
                    (u8)(sel ? s_p_tray_sel_outer : s_p_tray_outer));
        round_rect8(fb, ox - SLOT_W / 2 + 6, TRAY_Y + 2, SLOT_W - 12,
                    BOT_H - TRAY_Y - 8, 6,
                    (u8)(sel ? s_p_tray_sel_inner : s_p_tray_inner));
        if (sel) {
            fill_rect8(fb, ox - SLOT_W / 2 + 10, TRAY_Y + 3, SLOT_W - 20, 2,
                       (u8)s_p_tray_sel_line);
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
        draw_shape8(fb, sh, px, py, cell, !a->slotFits[i], false);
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
            draw_shape8(fb, sh, cx - (sh->w * cell) / 2,
                        cy - (sh->h * cell) / 2, cell, false, false);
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
                fill_rect8(fb, cx + sh->cx[i] * cell + 3, cy + sh->cy[i] * cell + 4,
                           cell - 2, cell - 2, (u8)s_p_drag_shadow);
            draw_shape8(fb, sh, cx, cy, cell, false, false);
        }
    }
}

static void draw_bottom(App *a, u8 *fb)
{
    memcpy(fb, s_botTemplate, sizeof(s_botTemplate));

    if (a->state == ST_TITLE) {
        // Launch screen: only a centred "TOUCH TO PLAY" prompt.
        fx_t blink = FX(0.6f) + fx_mul(FX(0.4f), sin_clock(a->time, FX(0.509f), 0));
        int ba = 120 + fx_to_int(blink * 135);
        // The palette is fixed, so fade by choosing between the three closest
        // text entries rather than alpha blending.
        u8 col = (u8)((ba > 205) ? s_p_white :
                      (ba > 160 ? s_p_button_txt : s_p_button_hint));
        int ty = bb_center_y(BB_FONT_MEDIUM, 0, BOT_H);
        text_bot_shadow(fb, "TOUCH TO PLAY", BOT_W / 2, ty,
                        BB_FONT_MEDIUM, col, (u8)s_p_shadow, 1);
        return;
    }

    if (a->state == ST_PAUSE) {
        text_bot(fb, "PAUSED", BOT_W / 2, 4, BB_FONT_SMALL, (u8)s_p_muted, 1);
        draw_button8(fb, BTN_X, BTN_PAUSE_Y(0), BTN_W, BTN_H, "RESUME", "A", false);
        draw_button8(fb, BTN_X, BTN_PAUSE_Y(1), BTN_W, BTN_H, "RESTART", "X", false);
        draw_button8(fb, BTN_X, BTN_PAUSE_Y(2), BTN_W, BTN_H, "SAVE & QUIT", "Y", false);
        text_bot(fb, "START: RESUME", BOT_W / 2, 168,
                 BB_FONT_SMALL, (u8)s_p_hint, 1);
        return;
    }

    if (a->state == ST_OVER) {
        if (a->overT > FX(1.4f)) {
            draw_button8(fb, BTN_OVER_X, BTN_OVER_Y, BTN_OVER_W, BTN_OVER_H,
                         "PLAY AGAIN", "A", true);
            text_bot(fb, "START: QUIT TO LOADER", BOT_W / 2, 154,
                     BB_FONT_SMALL, (u8)s_p_hint, 1);
        } else {
            text_bot(fb, "NONE OF YOUR PIECES FIT", BOT_W / 2, 86,
                     BB_FONT_SMALL, (u8)s_p_muted, 1);
        }
        return;
    }

    bot_draw_play(a, fb);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void render_init(void)
{
    sine_init();
    palette_init();
    top_template_init();
    bot_template_init();

    fx_reset();
    deco_init();

    // Video mode 5 on both engines: layers 2 and 3 are extended bitmap BGs.
    videoSetMode(MODE_5_2D);
    videoSetModeSub(MODE_5_2D);

    vramSetBankA(VRAM_A_MAIN_BG_0x06000000);
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    vramSetBankC(VRAM_C_SUB_BG_0x06200000);

    s_topBg = bgInitHidden(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
    s_botBg = bgInitHiddenSub(2, BgType_Bmp8, BgSize_B8_256x256, 0, 0);

    // Both halves of each double buffer are prefilled, so no uninitialised
    // VRAM is ever scanned out.
    s_topBuf[0] = (u16 *)0x06000000;
    s_topBuf[1] = (u16 *)0x06020000;
    s_botBuf[0] = (u8 *)0x06200000;
    s_botBuf[1] = (u8 *)0x06210000;

    memcpy(BG_PALETTE_SUB, s_botPal, sizeof(s_botPal));
    setBackdropColor(rgb555(16, 22, 58));
    setBackdropColorSub(s_botPal[s_p_bg[0]]);

    memcpy(s_topBuf[0], s_topTemplate, sizeof(s_topTemplate));
    memcpy(s_topBuf[1], s_topTemplate, sizeof(s_topTemplate));
    memcpy(s_botBuf[0], s_botTemplate, sizeof(s_botTemplate));
    memcpy(s_botBuf[1], s_botTemplate, sizeof(s_botTemplate));

    s_topFront = 0;
    s_botFront = 0;
    bgSetMapBase(s_topBg, 0);
    bgSetMapBase(s_botBg, 0);
    bgShow(s_topBg);
    bgShow(s_botBg);
}

void render_exit(void)
{
    // Nothing owned by the renderer is heap allocated.  Leave the screens in
    // a clean, dark state for the loader.
    fill_rect16(s_topBuf[s_topFront], 0, 0, TOP_W, TOP_H, rgb555(0, 0, 0), 32);
    fill_rect8(s_botBuf[s_botFront], 0, 0, BOT_W, BOT_H, 0);
}

void render_present(void)
{
    s_topFront ^= 1;
    s_botFront ^= 1;
    bgSetMapBase(s_topBg, (unsigned int)(s_topFront ? 8 : 0));
    bgSetMapBase(s_botBg, (unsigned int)(s_botFront ? 4 : 0));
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

    u16 *topBack = s_topBuf[1 - s_topFront];
    u8 *botBack = s_botBuf[1 - s_botFront];

    draw_top(a, topBack);

    // Paletted drawing happens in cached main RAM (see s_botCanvas), then the
    // finished 48KB image is copied to hidden VRAM with aligned word stores.
    draw_bottom(a, s_botCanvas);
    memcpy(botBack, s_botCanvas, sizeof(s_botCanvas));
}
