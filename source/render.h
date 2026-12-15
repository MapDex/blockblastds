// Native Nintendo DS 2D renderer for Block Blast DS by MapDex.
//
// Top screen:    16bpp direct-colour bitmap, double-buffered in VRAM A/B.
//                Drawing goes into a cached main-RAM canvas and is DMA'd into
//                the hidden VRAM back buffer while the bottom frame is drawn.
// Bottom screen: 16bpp direct-colour bitmap, single-buffered in VRAM C
//                (128KB).  Its main-RAM canvas is DMA'd to VRAM C during VBlank.
// Both screens use MODE_5_2D extended bitmap backgrounds with no 3D engine.
#ifndef RENDER_H
#define RENDER_H

#include <stdint.h>
#include "app.h"

void render_init(void);
void render_exit(void);

// Draw a complete frame into the hidden top back buffer and bottom RAM canvas.
void render_frame(App *a);

// Call immediately after swiWaitForVBlank(): flips the top bitmap base and
// copies the bottom RAM canvas into VRAM C during VBlank.
void render_present(void);

// Effects; positions are top-screen pixels and colours are 0xRRGGBB.
void fx_burst(int x, int y, uint32_t rgb, int n);
void fx_popup(int x, int y, const char *text, uint32_t rgb, int scale);
void fx_popups_clear(void);
void fx_shake(int amt);
void fx_reset(void);
uint32_t block_rgb(int colorIdx);

#endif
