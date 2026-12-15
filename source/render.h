// Native Nintendo DS 2D renderer for Block Blast DS by MapDex.
//
// Top screen:    16bpp direct-colour bitmap, double-buffered in VRAM A/B.
// Bottom screen:  8bpp paletted bitmap, double-buffered in VRAM C (64KB x 2).
// Both screens use MODE_5_2D extended bitmap backgrounds with no 3D engine.
// All drawing happens in CPU writes into the hidden back buffer and is
// presented during VBlank.
#ifndef RENDER_H
#define RENDER_H

#include <stdint.h>
#include "app.h"

void render_init(void);
void render_exit(void);

// Draw a complete frame into the hidden back buffers.
void render_frame(App *a);

// Call immediately after swiWaitForVBlank(): flips both bitmap base registers.
void render_present(void);

// Effects; positions are top-screen pixels and colours are 0xRRGGBB.
void fx_burst(int x, int y, uint32_t rgb, int n);
void fx_popup(int x, int y, const char *text, uint32_t rgb, int scale);
void fx_shake(int amt);
void fx_reset(void);
uint32_t block_rgb(int colorIdx);

#endif
