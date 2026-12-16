// Block Blast DS - drag blocks, fill lines, blast.
//
// Block Blast DS by MapDex.  The portable rules live in game.c; this file
// owns the application state machine, input handling, sound-effect hooks,
// autosave policy and the 60 fps main loop.
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <nds.h>

#include "app.h"
#include "audio.h"
#include "input.h"
#include "render.h"
#include "save.h"

#define SAVE_INTERVAL_FRAMES 360        // 6 seconds of dirty state before autosave

static App app;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
static bool in_rect(int px, int py, int x, int y, int w, int h)
{
    return px >= x && px < x + w && py >= y && py < y + h;
}

static void recompute_fits(void)
{
    for (int i = 0; i < NUM_SLOTS; i++) {
        app.slotFits[i] = app.g.slots[i] >= 0 &&
                          game_any_fit(&app.g, app.g.slots[i]);
    }
}

static void reset_visuals(void)
{
    memset(app.placeAnim, 0, sizeof(app.placeAnim));
    app.numDying = 0;
    app.drag.active = false;
    app.cur.active = false;
    app.ret.active = false;
    app.ghost.show = false;
    app.praise.t = 0;
    app.praise.dur = 0;
    app.praise.main[0] = 0;
    app.praise.sub[0] = 0;
    app.comboPulse = 0;
    fx_reset();
    for (int i = 0; i < NUM_SLOTS; i++)
        app.slotAnim[i] = 0;
}

static void save_mark(void)
{
    app.saveTimer = 0;
    if (app.saveOk)
        app.saveDirty = true;
}

// Write the current snapshot synchronously.  The file is about 100 bytes, so
// this is bounded; it is called at pauses/game-over or after the 6-second
// autosave window, never mid-drag.
static void save_flush(void)
{
    if (!app.saveOk || !app.saveDirty)
        return;

    cpuStartTiming(0);
    bool ok = save_write(&app.g);
    uint32_t ticks = cpuEndTiming();
    uint32_t usec = timerTicks2usec(ticks);
    app.saveMs = (uint16_t)((usec + 500) / 1000);
    app.saveTimer = 0;
    app.savePending = !ok;
    app.saveDirty = !ok;                // keep dirty so a failed write retries
}

// ---------------------------------------------------------------------------
// Game flow
// ---------------------------------------------------------------------------
static void start_game(bool fresh)
{
    if (fresh)
        game_new(&app.g);

    app.g.hasSaved = false;
    reset_visuals();
    app.scoreDisp = fresh ? 0 : app.g.score;
    app.newBest = false;
    app.overT = 0;
    app.overCelebrated = false;
    app.danger = 0;
    app.state = ST_PLAY;
    recompute_fits();
    audio_play(SFX_START, 100, 100);
    save_mark();
    save_flush();
}

static void set_praise(const PlaceResult *r)
{
    app.praise.sub[0] = 0;
    app.praise.main[0] = 0;
    if (!app.popupsOn)
        return;

    const char *m = NULL;
    uint32_t col = block_rgb(COL_CYAN);
    if (r->allClear) {
        m = "ALL CLEAR!";
        col = block_rgb(COL_YELLOW);
    } else if (r->lines >= 4) {
        m = "UNSTOPPABLE!";
        col = block_rgb(COL_RED);
    } else if (r->lines == 3) {
        m = "AMAZING!";
        col = block_rgb(COL_PURPLE);
    } else if (r->lines == 2) {
        m = "GREAT!";
        col = block_rgb(COL_CYAN);
    }

    char comboTxt[24] = "";
    if (r->lines > 0 && r->comboAfter >= 2)
        snprintf(comboTxt, sizeof(comboTxt), "COMBO X%d", r->comboAfter);

    if (m != NULL) {
        snprintf(app.praise.main, sizeof(app.praise.main), "%s", m);
        snprintf(app.praise.sub, sizeof(app.praise.sub), "%s", comboTxt);
    } else if (comboTxt[0]) {
        snprintf(app.praise.main, sizeof(app.praise.main), "%s", comboTxt);
        col = block_rgb(COL_ORANGE);
    }

    if (app.praise.main[0]) {
        app.praise.t = 0;
        app.praise.dur = FX(1.2f);
        app.praise.col = col;
    }
}

static void do_place(int slot, int gx, int gy)
{
    uint32_t prevBest = app.g.best;
    bool hadBestAlready = (app.g.score >= prevBest && app.g.score > 0);

    PlaceResult r;
    if (!game_place(&app.g, slot, gx, gy, &r))
        return;

    const Shape *sh = &g_shapes[r.shape];
    int wobble = (int)((app.frame * 7u) % 10u);
    audio_play(SFX_PLACE, 95 + wobble, 100);

    // Pop the freshly placed cells.
    for (int i = 0; i < sh->n; i++) {
        int x = r.px + sh->cx[i];
        int y = r.py + sh->cy[i];
        app.placeAnim[y][x] = FX_ONE;
    }

    int cxPix = BOARD_PX + r.px * CELL + (sh->w * CELL) / 2;
    int cyPix = BOARD_PY + r.py * CELL + (sh->h * CELL) / 2;

    if (r.lines > 0) {
        // Thin out the burst as clears get larger so even an 8-line wipe stays
        // comfortably inside the frame budget.
        int perCell = (r.lines <= 2) ? 3 : (r.lines <= 4 ? 2 : 1);
        for (int y = 0; y < BOARD_H; y++) {
            for (int x = 0; x < BOARD_W; x++) {
                int cidx = r.clearedColor[y][x];
                if (cidx < 0)
                    continue;
                if (app.numDying < MAX_DYING) {
                    DyingCell *d = &app.dying[app.numDying++];
                    d->gx = (int8_t)x;
                    d->gy = (int8_t)y;
                    d->col = (int8_t)cidx;
                    // Stagger delay: 0.045s * ((x+y)%8), scaled by 2.6x.
                    d->t = -FX(0.117f) * (fx_t)((x + y) % BOARD_W);
                }
                fx_burst(BOARD_PX + x * CELL + CELL / 2,
                         BOARD_PY + y * CELL + CELL / 2,
                         block_rgb(cidx), perCell);
            }
        }

        int comb = r.comboAfter > 8 ? 8 : (r.comboAfter - 1);
        int pitch = 100 + 6 * (comb < 1 ? 1 : comb) + 4 * (r.lines - 1);
        audio_play(SFX_CLEAR, pitch, 100);
        if (r.lines >= 2)
            fx_shake(2 + 2 * r.lines);
        app.comboPulse = FX_ONE;
        set_praise(&r);

        if (app.popupsOn) {
            char ptxt[16];
            snprintf(ptxt, sizeof(ptxt), "+%lu", (unsigned long)r.gained);
            fx_popup(cxPix, cyPix - 14, ptxt,
                     r.gained >= 300 ? block_rgb(COL_YELLOW) : 0xFFFFFFu,
                     r.gained >= 300 ? 2 : 1);
        }
    }

    if (r.allClear) {
        fx_shake(6);
        for (int i = 0; i < 6; i++) {
            int bx = BOARD_PX + (int)((app.g.rng >> (i + 2)) % (uint32_t)BOARD_SZ);
            int by = BOARD_PY + 30 + 18 * i;
            int ci = (int)((app.g.rng >> i) % NUM_COLORS);
            fx_burst(bx, by, block_rgb(ci), 6);
        }
    }

    if (r.refilled) {
        for (int i = 0; i < NUM_SLOTS; i++)
            app.slotAnim[i] = 0;
        audio_play(SFX_REFILL, 100, 90);
    }

    recompute_fits();

    // First time beating the old best during this run.
    if (!hadBestAlready && app.g.score > prevBest && prevBest > 0 && !app.newBest) {
        app.newBest = true;
        audio_play(SFX_BEST, 100, 100);
        if (app.popupsOn)
            fx_popup(TOP_W / 2, 62, "NEW BEST!", block_rgb(COL_YELLOW), 2);
    }

    save_mark();

    if (r.gameOverNow) {
        app.state = ST_OVER;
        app.overT = 0;
        app.overCelebrated = false;
        save_flush();
        audio_play(SFX_OVER, 100, 100);
    }
}

// ---------------------------------------------------------------------------
// Ghost/cursor calculation
// ---------------------------------------------------------------------------
static void update_ghost(void)
{
    app.ghost.show = false;
    if (app.state != ST_PLAY)
        return;

    if (app.drag.active) {
        int si = app.g.slots[app.drag.slot];
        if (si < 0) {
            app.drag.active = false;
            return;
        }
        const Shape *sh = &g_shapes[si];
        fx_t k = app.drag.grabT;
        fx_t cpx = app.drag.sx;
        fx_t cpy = app.drag.sy - fx_mul(FX_INT(DRAG_LIFT), k);
        fx_t tlx = cpx - FX_INT(sh->w * AIM_CELL) / 2;
        fx_t tly = cpy - FX_INT(sh->h * AIM_CELL) / 2;

        // game_snap() is the only float-based rule helper used per frame; it
        // receives normalized board coordinates from the mirror grid.
        float fgx = (float)(tlx - FX_INT(AIM_X)) / (float)(AIM_CELL * FX_ONE);
        float fgy = (float)(tly - FX_INT(AIM_Y)) / (float)(AIM_CELL * FX_ONE);
        int gx, gy;
        bool valid = game_snap(&app.g, si, fgx, fgy, &gx, &gy);

        app.ghost.show = true;
        app.ghost.shapeIdx = si;
        app.ghost.gx = gx;
        app.ghost.gy = gy;
        app.ghost.inBounds = valid ||
            (gx >= 0 && gy >= 0 && gx + sh->w <= BOARD_W && gy + sh->h <= BOARD_H);
        app.ghost.valid = valid;

        // Floating hand position mapped from the mirror grid to the top board.
        fx_t dx = fx_mul(tlx - FX_INT(AIM_X), FX(1.2f));
        fx_t dy = fx_mul(tly - FX_INT(AIM_Y), FX(1.2f));
        app.ghost.floatX = BOARD_PX + fx_to_int(dx);
        app.ghost.floatY = BOARD_PY + fx_to_int(dy);
    } else if (app.cur.active) {
        int si = app.g.slots[app.cur.slot];
        if (si < 0) {
            app.cur.active = false;
            return;
        }
        const Shape *sh = &g_shapes[si];
        if (app.cur.gx > BOARD_W - sh->w) app.cur.gx = BOARD_W - sh->w;
        if (app.cur.gy > BOARD_H - sh->h) app.cur.gy = BOARD_H - sh->h;
        if (app.cur.gx < 0) app.cur.gx = 0;
        if (app.cur.gy < 0) app.cur.gy = 0;
        app.ghost.show = true;
        app.ghost.shapeIdx = si;
        app.ghost.gx = app.cur.gx;
        app.ghost.gy = app.cur.gy;
        app.ghost.inBounds = true;
        app.ghost.valid = game_can_place(&app.g, si, app.cur.gx, app.cur.gy);
    }
}

static void cycle_cursor(int dir)
{
    int start = app.cur.active ? app.cur.slot : (dir > 0 ? -1 : NUM_SLOTS);
    for (int step = 1; step <= NUM_SLOTS; step++) {
        int i = (start + dir * step + NUM_SLOTS * 4) % NUM_SLOTS;
        if (app.g.slots[i] >= 0) {
            if (!app.cur.active) {
                int si = app.g.slots[i];
                app.cur.gx = (BOARD_W - g_shapes[si].w) / 2;
                app.cur.gy = (BOARD_H - g_shapes[si].h) / 2;
            }
            app.cur.active = true;
            app.cur.slot = i;
            audio_play(SFX_TICK, 100, 80);
            return;
        }
    }
}

// How close the board is to ending the run.  Mostly how full it is, plus a
// floor of tension when only one of several remaining pieces still fits.
static fx_t danger_target(void)
{
    int filled = game_filled_count(&app.g);
    if (filled <= 44)
        return 0;
    if (filled >= 60)
        return FX_ONE;
    fx_t t = (fx_t)((filled - 44) * FX_ONE / 16);

    int remaining = 0;
    for (int i = 0; i < NUM_SLOTS; i++) {
        if (app.g.slots[i] >= 0)
            remaining++;
    }
    if (remaining >= 2 && game_fits_remaining(&app.g) == 1 && t < FX(0.65f))
        t = FX(0.65f);
    return t;
}

// ---------------------------------------------------------------------------
// Per-state input + logic
// ---------------------------------------------------------------------------
static void update_play(const InputState *in)
{
    if (in->down & KEY_START) {
        app.state = ST_PAUSE;
        save_flush();
        audio_play(SFX_TICK, 90, 100);
        return;
    }

    // Stylus: grab a piece from the tray.
    if (in->touchDown && !app.drag.active && in->touchY >= TRAY_Y - 6) {
        for (int i = 0; i < NUM_SLOTS; i++) {
            int ox, oy;
            slot_center(i, &ox, &oy);
            (void)oy;
            if (app.g.slots[i] < 0)
                continue;
            if (in->touchX >= ox - SLOT_W / 2 && in->touchX <= ox + SLOT_W / 2) {
                app.drag.active = true;
                app.drag.slot = i;
                app.drag.sx = FX_INT(in->touchX);
                app.drag.sy = FX_INT(in->touchY);
                app.drag.grabT = 0;
                app.cur.active = false;
                if (app.ret.active && app.ret.slot == i)
                    app.ret.active = false;
                audio_play(SFX_PICK, 100, 100);
                break;
            }
        }
    }

    if (app.drag.active) {
        if (in->touchHeld) {
            fx_t tx = FX_INT(in->touchX);
            fx_t ty = FX_INT(in->touchY);
            app.drag.sx += fx_mul(tx - app.drag.sx, FX(0.62f));
            app.drag.sy += fx_mul(ty - app.drag.sy, FX(0.62f));
            app.drag.grabT += FX(7.0f) / 60;
            if (app.drag.grabT > FX_ONE)
                app.drag.grabT = FX_ONE;
        }
        update_ghost();
        if (in->touchUp) {
            if (app.ghost.show && app.ghost.valid) {
                int slot = app.drag.slot;
                int gx = app.ghost.gx;
                int gy = app.ghost.gy;
                app.drag.active = false;
                update_ghost();
                do_place(slot, gx, gy);
            } else {
                app.ret.active = true;
                app.ret.slot = app.drag.slot;
                app.ret.t = 0;
                app.ret.fromX = fx_to_int(app.drag.sx);
                app.ret.fromY = fx_to_int(app.drag.sy) -
                                (fx_mul(FX_INT(DRAG_LIFT), app.drag.grabT) >> 16);
                audio_play(SFX_INVALID, 100, 70);
                app.drag.active = false;
            }
            update_ghost();
            if (app.state != ST_PLAY)
                return;
        }
    }

    // Buttons: L/R (and R/Y) cycle the tray piece, D-pad steers it.
    if (in->down & (KEY_R | KEY_Y))
        cycle_cursor(+1);
    if (in->down & KEY_L)
        cycle_cursor(-1);

    if (app.cur.active && !app.drag.active) {
        int moved = 0;
        if (in->repeat & KEY_LEFT)  { app.cur.gx--; moved = 1; }
        if (in->repeat & KEY_RIGHT) { app.cur.gx++; moved = 1; }
        if (in->repeat & KEY_UP)    { app.cur.gy--; moved = 1; }
        if (in->repeat & KEY_DOWN)  { app.cur.gy++; moved = 1; }
        if (moved)
            audio_play(SFX_TICK, 100, 50);

        if (in->down & KEY_B)
            app.cur.active = false;

        if (in->down & KEY_A) {
            update_ghost();
            if (app.ghost.show && app.ghost.valid) {
                int slot = app.cur.slot;
                int gx = app.ghost.gx;
                int gy = app.ghost.gy;
                do_place(slot, gx, gy);
                if (app.state != ST_PLAY)
                    return;
            } else {
                audio_play(SFX_INVALID, 100, 70);
            }
        }
    }
    update_ghost();
}

static void update_title(const InputState *in)
{
    bool touched = in->touchDown;
    if (app.g.hasSaved) {
        // "Touch to play" continues the saved run.  X remains an unlisted
        // shortcut for a fresh run; Restart in the pause menu does the same.
        if (touched || (in->down & (KEY_A | KEY_START)))
            start_game(false);
        else if (in->down & KEY_X)
            start_game(true);
    } else if (touched || (in->down & (KEY_A | KEY_START))) {
        start_game(true);
    }
}

static void toggle_popups(void)
{
    app.popupsOn = !app.popupsOn;
    if (!app.popupsOn) {
        app.praise.t = 0;
        app.praise.dur = 0;
        app.praise.main[0] = 0;
        app.praise.sub[0] = 0;
        fx_popups_clear();
    }
    audio_play(SFX_TICK, app.popupsOn ? 120 : 80, 100);
    // Persist the popups setting immediately so it survives a restart.
    app.g.popupsOn = app.popupsOn;
    save_mark();
    save_flush();
}

static void update_pause(const InputState *in)
{
    bool touched = in->touchDown;
    if ((in->down & (KEY_A | KEY_START)) ||
        (touched && in_rect(in->touchX, in->touchY, BTN_X, BTN_PAUSE_Y(0),
                            BTN_W, BTN_H))) {
        app.state = ST_PLAY;
        audio_play(SFX_TICK, 110, 100);
    } else if ((in->down & KEY_X) ||
               (touched && in_rect(in->touchX, in->touchY, BTN_X, BTN_PAUSE_Y(1),
                                   BTN_W, BTN_H))) {
        start_game(true);
    } else if ((in->down & KEY_L) ||
               (touched && in_rect(in->touchX, in->touchY, BTN_X, BTN_PAUSE_Y(2),
                                   BTN_W, BTN_H))) {
        toggle_popups();
    } else if ((in->down & KEY_Y) ||
               (touched && in_rect(in->touchX, in->touchY, BTN_X, BTN_PAUSE_Y(3),
                                   BTN_W, BTN_H))) {
        save_mark();
        save_flush();
        app.quit = true;
    }
}

static void update_over(const InputState *in)
{
    app.overT += FRAME_DT;

    // Confetti once the panel lands, if this run set a new best.
    if (!app.overCelebrated && app.overT > FX(1.25f) && app.newBest) {
        app.overCelebrated = true;
        audio_play(SFX_BEST, 100, 100);
        for (int i = 0; i < 10; i++) {
            int bx = 28 + 20 * i;
            int by = 30 + ((i * 37) % 120);
            fx_burst(bx, by, block_rgb(i % NUM_COLORS), 5);
        }
    }

    if (app.overT <= GAMEOVER_UI_TIME)
        return;

    bool touched = in->touchDown;
    if ((in->down & KEY_A) ||
        (touched && in_rect(in->touchX, in->touchY, BTN_OVER_X, BTN_OVER_Y,
                            BTN_OVER_W, BTN_OVER_H))) {
        start_game(true);
    } else if (in->down & KEY_START) {
        app.quit = true;
    }
}

// ---------------------------------------------------------------------------
// Shared per-frame animation timers
// ---------------------------------------------------------------------------
static void update_animations(const InputState *in)
{
    (void)in;
    app.frame++;
    app.time += FRAME_DT;

    // Placement pop: 3.4 units per second.
    const fx_t popStep = FX(3.4f) / 60;
    for (int y = 0; y < BOARD_H; y++) {
        for (int x = 0; x < BOARD_W; x++) {
            if (app.placeAnim[y][x] > 0) {
                app.placeAnim[y][x] -= popStep;
                if (app.placeAnim[y][x] < 0)
                    app.placeAnim[y][x] = 0;
            }
        }
    }

    // Clearing cells: 2.6 units per second.
    const fx_t dieStep = FX(2.6f) / 60;
    for (int i = 0; i < app.numDying; ) {
        app.dying[i].t += dieStep;
        if (app.dying[i].t >= FX_ONE)
            app.dying[i] = app.dying[--app.numDying];
        else
            i++;
    }

    // Tray pop-in: 3.2 units per second.
    const fx_t slotStep = FX(3.2f) / 60;
    for (int i = 0; i < NUM_SLOTS; i++) {
        app.slotAnim[i] += slotStep;
        if (app.slotAnim[i] > FX_ONE)
            app.slotAnim[i] = FX_ONE;
    }

    if (app.ret.active) {
        app.ret.t += FRAME_DT * 100 / 18;         // / 0.18s
        if (app.ret.t >= FX_ONE)
            app.ret.active = false;
    }

    if (app.praise.dur > 0 && app.praise.t < app.praise.dur)
        app.praise.t += FRAME_DT;

    app.comboPulse = fx_mul(app.comboPulse, FX(0.9f));

    // Score ticker: ease toward the real score, at least one point per frame.
    if (app.scoreDisp < app.g.score) {
        uint32_t diff = app.g.score - app.scoreDisp;
        uint32_t step = (diff * 14u) / 100u + 1u;
        if (step > diff)
            step = diff;
        app.scoreDisp += step;
    } else if (app.scoreDisp > app.g.score) {
        app.scoreDisp = app.g.score;
    }

    // Board tension, smoothed so it swells and fades instead of snapping.
    fx_t target = (app.state == ST_PLAY || app.state == ST_PAUSE)
                      ? danger_target() : 0;
    app.danger += fx_mul(target - app.danger, FX(3.5f) / 60);
    app.danger = FX_CLAMP01(app.danger);
}

// ---------------------------------------------------------------------------
// Lid sleep
// ---------------------------------------------------------------------------
// Wait for the lid to open with a safe "light sleep": the game is paused, both
// backlights are switched off, audio is silenced and the CPU simply idles at
// 60 Hz polling the lid.
//
// We deliberately avoid libnds systemSleep() (the hardware ARM7 swiSleep path).
// On DSi it has a long-standing bug where waking after a long sleep can leave
// the graphics/audio hardware or IPC in a bad state, which shows up as a
// freeze or glitched screen/sound.  The TWiLight Menu++ homebrew uses the same
// custom sleep workaround for the same libnds issue.  Because the hardware is
// never actually powered down, sleeping for minutes or hours is harmless.
static void sleep_wait_lid_open(void)
{
    audio_suspend();
    powerOff(PM_BACKLIGHT_TOP | PM_BACKLIGHT_BOTTOM);

    // Refresh scanKeys() every frame: the lid bit is only cleared in the cached
    // key state when input is scanned, so testing keysHeld() alone could spin
    // forever if the lid was opened between scans.
    do {
        swiWaitForVBlank();
        scanKeys();
    } while (keysHeld() & KEY_LID);

    powerOn(PM_BACKLIGHT_TOP | PM_BACKLIGHT_BOTTOM);
    audio_resume();
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    // DSi mode: request the 134 MHz ARM9 clock for extra rendering headroom.
    // Both DSi mode and DS mode (67 MHz) target 60 fps, one frame per VBlank.
    if (isDSiMode())
        setCpuClock(true);

    // Take manual control of sleep mode. libnds normally lets the ARM7 enter
    // hardware sleep automatically after the lid has been closed for ~20
    // frames, which can interrupt the main thread mid-frame (or during a
    // save/DMA transfer).  We disable that automatic path and use our own
    // display-off sleep loop instead (see sleep_wait_lid_open()).
    disableSleep();

    memset(&app, 0, sizeof(app));
    app.state = ST_TITLE;
    app.popupsOn = true;

    uint32_t seed = (uint32_t)time(NULL);
    game_init(&app.g, seed ? seed : 0x5EED1234u);

    // FAT + save data.  Failure is non-fatal: the game stays fully playable
    // and saving is skipped when no writable filesystem is available.
    bool loaded = save_init(&app.g);
    (void)loaded;
    app.popupsOn = app.g.popupsOn;   // load saved popups setting (default ON)
    app.saveOk = save_available();
    app.saveDirty = false;
    app.savePending = false;

    render_init();

    audio_init();
    app.audioOk = audio_ok();

    app.scoreDisp = app.g.score;
    recompute_fits();
    for (int i = 0; i < NUM_SLOTS; i++)
        app.slotAnim[i] = FX_ONE;

    input_init();

    // Optional FPS meter (toggled with SELECT): free-running TIMER3 at
    // 32.7 kHz.  TIMER0/1 are reserved for cpuStartTiming() in save_flush();
    // TIMER2 is libnds' system counter and TIMER3 is free (no DSWiFi here).
    // Sample once every 15 rendered frames.
    TIMER_DATA(3) = 0;
    TIMER3_CR = TIMER_ENABLE | ClockDivider_1024;
    uint16_t fpsLast = (uint16_t)TIMER3_DATA;
    uint16_t fpsFrames = 0;

    // Draw the first frame into the hidden buffer; the loop presents it on
    // the first VBlank before doing anything else.
    render_frame(&app);

    bool sleepPending = false;
    while (!app.quit) {
        // Present the previous frame during VBlank, then handle input and
        // draw the next one into the now-hidden buffer.
        swiWaitForVBlank();
        render_present();

        // Enter sleep only here: the paused frame has just been presented and
        // both the top async DMA and bottom VBlank DMA have finished, so video
        // memory is completely idle while the backlights are off.
        if (sleepPending) {
            sleepPending = false;
            sleep_wait_lid_open();
            // The timer kept running while asleep; restart the FPS sampling
            // window so the meter doesn't show a bogus reading after waking.
            fpsLast = (uint16_t)TIMER3_DATA;
            fpsFrames = 0;
        }

        InputState in;
        input_poll(&in);

        // SELECT toggles the optional FPS readout in every state.
        if (in.down & KEY_SELECT)
            app.showFps = !app.showFps;

        // Lid closed: pause, flush the save, and request sleep on the next
        // clean VBlank boundary.
        if (in.down & KEY_LID) {
            if (app.state == ST_PLAY) {
                app.drag.active = false;
                app.cur.active = false;
                app.ghost.show = false;
                app.state = ST_PAUSE;
            }
            save_flush();
            sleepPending = true;
        }

        switch (app.state) {
            case ST_TITLE: update_title(&in); break;
            case ST_PLAY:  update_play(&in);  break;
            case ST_PAUSE: update_pause(&in); break;
            case ST_OVER:  update_over(&in);  break;
        }

        update_animations(&in);

        if (app.saveDirty && !app.drag.active) {
            if (++app.saveTimer >= SAVE_INTERVAL_FRAMES)
                save_flush();
        }

        render_frame(&app);

        if (++fpsFrames >= 15) {
            uint16_t now = (uint16_t)TIMER3_DATA;
            uint16_t dt = (uint16_t)(now - fpsLast);
            fpsLast = now;
            if (dt)
                app.fpsShown = (int)(((uint32_t)fpsFrames * 32728u +
                                      (uint32_t)dt / 2u) / dt);
            fpsFrames = 0;
        }
    }

    save_mark();
    save_flush();
    audio_exit();
    render_exit();

    return 0;
}
