// Block Blast DS - shared application state and screen layout.
//
// The game rules in game.c are platform independent.  Everything in this
// header is the front-end state used by main.c, render.c and input.c.  There
// is no dynamic allocation anywhere in the game path: every effect pool and
// animation array is statically sized below.
#ifndef APP_H
#define APP_H

#include <stdbool.h>
#include <stdint.h>

#include "game.h"

// ---------------------------------------------------------------------------
// Fixed-point helpers (Q16.16)
//
// The ARM9 has no FPU.  Timers, easing, particle positions and colours are
// therefore kept in fixed point.  Q16.16 is plenty for 0..256px coordinates
// and 0..1 animation phases, and the 64-bit intermediate products are only
// used a few dozen times per frame.
// ---------------------------------------------------------------------------
typedef int32_t fx_t;
#define FX_ONE      65536
#define FX(x)       ((fx_t)((x) * 65536.0f))
#define FX_INT(v)   ((fx_t)((v) << 16))
#define FX_CLAMP01(v) ((v) < 0 ? 0 : ((v) > FX_ONE ? FX_ONE : (v)))

static inline fx_t fx_mul(fx_t a, fx_t b)
{
    return (fx_t)(((int64_t)a * (int64_t)b) >> 16);
}

static inline int fx_to_int(fx_t v)
{
    // Round rather than truncate; v is expected to be non-negative in callers
    // that care about rounding, so keep it simple and branch-free.
    return (v >= 0) ? ((v + (FX_ONE >> 1)) >> 16) : -(((-v) + (FX_ONE >> 1)) >> 16);
}

static inline fx_t fx_lerp(fx_t a, fx_t b, fx_t t)
{
    return a + fx_mul(b - a, t);
}

// ---------------------------------------------------------------------------
// Screen layout (two 256x192 LCDs)
// ---------------------------------------------------------------------------
#define TOP_W       256
#define TOP_H       192

// Top screen: 8x8 board plus the right-hand score/best/combo panel.
#define CELL        18
#define BOARD_PX    12
#define BOARD_PY    24
#define BOARD_SZ    (CELL * BOARD_W)          // 144
#define PANEL_X     168
#define PANEL_W     82
#define PANEL_SCORE_Y 16
#define PANEL_SCORE_H 48
#define PANEL_BEST_Y  72
#define PANEL_BEST_H  44
#define PANEL_COMBO_Y 124
#define PANEL_COMBO_H 48

// Bottom screen: aim-grid mirror + piece tray.
#define BOT_W       256
#define BOT_H       192
#define AIM_CELL    15
#define AIM_X       68
#define AIM_Y       6
#define AIM_SZ      (AIM_CELL * BOARD_W)      // 120
#define TRAY_Y      136
#define SLOT_W      80
#define TRAY_CELL   9
#define DRAG_LIFT   18

static inline void slot_center(int i, int *ox, int *oy)
{
    *ox = 48 + SLOT_W * i;
    *oy = TRAY_Y + (BOT_H - TRAY_Y) / 2 - 2;
}

// Button rectangles shared by render.c and the touch hit tests in main.c.
#define BTN_X            36
#define BTN_W            184
#define BTN_H            26
#define BTN_PAUSE_Y(i)   (24 + 34 * (i))      // Resume, Restart, Popups, Save & Quit
#define BTN_OVER_X       32
#define BTN_OVER_Y       108
#define BTN_OVER_W       192
#define BTN_OVER_H       32

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------
typedef enum { ST_TITLE, ST_PLAY, ST_PAUSE, ST_OVER } AppState;

typedef struct {                        // a cell mid clear-animation
    int8_t gx, gy, col;
    fx_t t;                             // negative while staggered, alive < 1.0
} DyingCell;

#define MAX_DYING 160

typedef struct {
    Game g;
    AppState state;

    uint32_t frame;                     // rendered frame counter
    fx_t time;                          // seconds since boot (Q16)
    bool showFps;                       // SELECT toggles the on-screen FPS meter
    int fpsShown;                       // measured frames per second
    fx_t danger;                        // 0..1 crowded-board tension, smoothed
    bool audioOk;
    bool overCelebrated;                // new-best confetti already fired
    bool saveDirty;                     // state changed since last write
    bool saveOk;                        // a writable FAT filesystem is available
    bool savePending;                   // last save attempt failed
    uint16_t saveTimer;                 // frames waited since going dirty
    uint16_t saveMs;                    // duration of the last write (ms)

    // Unified ghost, fed by either the stylus drag or the button cursor.
    struct {
        bool show, valid, inBounds;
        int shapeIdx, gx, gy;
        int floatX, floatY;             // top-screen px while aiming off-grid
    } ghost;

    // Stylus drag.
    struct {
        bool active;
        int slot;
        fx_t sx, sy;                    // smoothed stylus position (bottom px)
        fx_t grabT;                     // 0..1 pickup animation
    } drag;

    // Button-mode cursor.
    struct {
        bool active;
        int slot;                       // tray slot being steered
        int gx, gy;                     // piece origin on the 8x8 board
    } cur;

    // Piece flying back to its tray slot after an invalid drop.
    struct {
        bool active;
        int slot;
        fx_t t;
        int fromX, fromY;               // bottom-screen px
    } ret;

    // Animation state.
    fx_t placeAnim[BOARD_H][BOARD_W];   // pop on freshly placed cells, 0..1
    DyingCell dying[MAX_DYING];
    int numDying;
    fx_t slotAnim[NUM_SLOTS];           // tray pop-in, 0..1
    bool slotFits[NUM_SLOTS];           // greyed-out pieces that fit nowhere
    uint32_t scoreDisp;                 // animated score ticker (integer)
    fx_t comboPulse;                    // 1 -> 0 after a clear
    fx_t overT;                         // game-over sequence clock (seconds)
    bool newBest;                       // set while celebrating a new best
    bool popupsOn;                      // popup texts enabled (pause menu toggle)
    struct {
        char main[24];
        char sub[24];
        fx_t t, dur;
        uint32_t col;                   // 0xRRGGBB
    } praise;

    bool quit;
} App;

// Frame time used by every animation: both DS and DSi modes target 60 fps.
// DSi mode also requests the 134 MHz ARM9 clock for extra rendering headroom.
#define FRAME_DT    (FX_ONE / 60)

// Time after game over (seconds, Q16) when the top GAME OVER panel and the
// bottom PLAY AGAIN button appear together.
#define GAMEOVER_UI_TIME FX(1.2f)

#endif
