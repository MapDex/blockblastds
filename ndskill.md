# Nintendo DS / DSi Homebrew & Coding Notes (Block Blast DS)

This is a practical summary of the Nintendo DS/DSi hardware facts, BlocksDS/libnds/Maxmod rules, rendering techniques and gotchas learned while building **Block Blast DS**. It is written as a quick reference for future work on this project or similar DS/DSi games.

---

## 1. Platform, CPU and clocks

- **Native DS/DSi game**: built with **BlocksDS / libnds / Maxmod** only. No libctru, citro3d or 3DS APIs.
- **CPU**: ARM946E-S (ARM9) with **no FPU**.
  - **DS mode**: standard **67 MHz** ARM9 clock.
  - **DSi mode**: libnds can request the higher **134 MHz** ARM9 clock.
- **DSi clock request**:
  ```c
  if (isDSiMode())
      setCpuClock(true);
  ```
  Do this at boot, before heavy setup/rendering.
- **Performance promise**: both DS and DSi modes target and run at **60 FPS** (one frame per VBlank). DSi mode's faster clock provides extra rendering headroom for a smoother/more consistent 60 FPS. DS mode remains playable at 60 FPS at 67 MHz.
- The game stays within **DS-compatible limits** (roughly 4 MB main RAM, 656 KB total VRAM, standard DS-mode APIs), so the same ROM boots in DS mode and DSi mode.
- The ARM7 core handles sound, input IPC and filesystem helpers. This project uses BlocksDS's prebuilt hybrid ARM7 core:
  ```make
  ARM7ELF := $(BLOCKSDS)/sys/arm7/main_core/arm7_maxmod.elf
  ```
- **No FPU on ARM9**:
  - Use **Q16.16 fixed point** (`fx_t`, `fx_mul()` with 64-bit intermediates, `sin_turns()`, lookup tables) for animation, easing, particles, etc.
  - Avoid runtime `float`/`double` in per-frame code. Here the only float-using rule helper is `game_snap()`.
  - Use the integer-only picolibc printf variant:
    ```make
    DEFINES := -DPICOLIBC_LONG_LONG_PRINTF_SCANF
    ```
- **Timers**: `cpuStartTiming(0)`/`cpuEndTiming()` use TIMER0/1; TIMER2 is libnds' system counter; **TIMER3 is free** (no DSWiFi). This project uses TIMER3 at `ClockDivider_1024` (~32.7 kHz) to sample FPS every 15 frames. `SELECT` toggles the hidden FPS meter.

---

## 2. Screens, VRAM and bitmap modes

- **Two 256×192 LCDs at 60 Hz**:
  - Main 2D engine = top screen.
  - Sub 2D engine = bottom screen.
- Both engines use **`MODE_5_2D`**:
  ```c
  videoSetMode(MODE_5_2D);
  videoSetModeSub(MODE_5_2D);
  ```
  Layers 2/3 are extended bitmap backgrounds. The 3D engine is never enabled.
- **Bitmap setup**:
  ```c
  bgInitHidden(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
  bgInitHiddenSub(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
  ```
  A 256×256 16bpp bitmap is 128 KB; 8bpp is 64 KB. The visible 256×192 canvas uses the first 192 rows with **stride 256**.
- **Pixel format**: BGR555 direct colour in a `uint16_t`, with **bit 15 set = opaque**. Helpers in `render.c`:
  - `rgb555(r,g,b)`, `rgb555_c(rgb24)`, `blend555(dst,src,a32)`, `alpha255_to_32(a)`
  - Alpha is 0..32 for per-pixel blends.
- **VRAM banks used**:
  ```
  VRAM A (0x06000000, 128 KB): top 16bpp buffer 0
  VRAM B (0x06020000, 128 KB): top 16bpp buffer 1
  VRAM C (0x06200000, 128 KB): bottom 16bpp single buffer
  ```
- **Map-base switching**: in bitmap modes, the `bgSetMapBase()` field is in 16 KB units. For 16bpp 128 KB buffers, top screen flips between map base **0 and 8** after `swiWaitForVBlank()`.
- **Bottom screen is single-buffered**: the sub engine only has one 128 KB BG bitmap slot (`VRAM_C` or `VRAM_H`+`VRAM_I`), so two 16bpp buffers do not fit. This game draws into a cached 96 KB main-RAM canvas (`s_botCanvas`) and DMAs it to VRAM C during VBlank.
- **VRAM is slow/uncached for CPU writes**: draw into cached main-RAM canvases (`s_topCanvas`, `s_botCanvas`), then DMA to VRAM. Do not draw directly into VRAM every frame.
- **Backdrop fallback**: set both backdrop colours too (`setBackdropColor`, `setBackdropColorSub`) in case a layer is hidden.

### Cache and DMA rules

- Main RAM is cached; **DMA does not snoop/write back the data cache**.
  - Before any DMA reads a RAM buffer, flush the relevant range:
    ```c
    DC_FlushRange(ptr, bytes);
    ```
  - Keep buffers 32-byte aligned (`__attribute__((aligned(32)))`).
  - CPU reads/writes remain coherent through the cache; cache flushes matter for DMA and hardware.
- **DMA channels used here**:
  - channel 0: synchronous template copy into a canvas on full refreshes.
  - channel 1: asynchronous top-canvas copy into the hidden VRAM back buffer while the CPU draws the bottom frame.
  - channel 3: bottom-canvas copy into VRAM C during VBlank; top present waits with `while (dmaBusy(1)) {}`.
- **Mutable templates need ongoing flushes**: `s_topTemplate` includes moving background decor. Whenever a small decor rectangle is changed, the touched rows are flushed with `DC_FlushRange` so a later full-screen DMA copy sees the updated pixels.
- **Bottom-screen timing caveat**: the ~96 KB bottom VBlank DMA is timing-tight on real hardware; if it overran VBlank the single-buffered sub screen could tear. This is the trade-off for full 16bpp colour on the bottom screen.

---

## 3. Frame loop and 60 FPS coding rules

- Main loop order:
  ```
  swiWaitForVBlank()
    -> render_present()      // wait for top DMA, flip top buffer, DMA bottom canvas
    -> input_poll()
    -> state update / game logic
    -> animation timers
    -> render_frame()        // draw top canvas, start async DMA, draw bottom canvas
  ```
- `render_frame()` draws the top screen into cached RAM and starts async DMA into the hidden buffer *before* drawing the bottom screen, overlapping DMA with CPU work.
- One VBlank per frame; if a frame exceeds **16.7 ms**, it misses a VBlank and drops to 30 FPS. Keep per-frame work bounded.
- **Core 60 FPS rendering techniques used here**:
  - Pre-render static backgrounds/cards/board frames/empty cells into templates (`s_topBase`, `s_topTemplate`, `s_botTemplate`) once at boot.
  - Avoid full 96 KB template copies during normal play: use dirty-region restores and redraws.
  - Cache placed blocks per cell (`s_topCellColor[8][8]`, `s_botCellColor[8][8]`); only restore/redraw changed cells or cells touched by transient overlays/effects.
  - Store previous effect bounding boxes (particles, popups, praise, floating ghost) and restore only those rectangles next frame.
  - Screen shake restores the union of previous/current shifted board boxes instead of the full screen.
  - Danger heat draws only the heated frame ring, halo strips and empty cells; occupied blocks stay cached.
  - HUD values redraw only when numbers/state change or while pulsing (hot combo/new best).
  - Title/game-over/pause use simpler full-background paths; normal play never falls back to a full-screen template copy.
- **Danger alpha gotcha**: `heat * FX(44.0f / i)` is a Q32 product when `heat` is Q16; shift right by 32, not 16, or it saturates/flickers.
- **Fixed-point gotcha**: `fx_to_int()` rounds to nearest; negative values handled specially. Keep Q16 multiplications in `int64_t` before shifting. Prefer lookup tables (sine table, reciprocals for block gradients) over divides.
- **No dynamic allocation in the game loop**: all state, effect pools, canvases, templates and fonts are statically sized. Current static BSS is around 800 KB; release ELF text/data is small enough to fit comfortably under the 4 MB DS limit.

---

## 4. 2D bitmap rendering specifics

### Primitives and geometry

- `hspan16()` is the core span writer:
  - clipping to 256×192;
  - opaque spans write 32 bits at a time once aligned (two pixels per store);
  - translucent spans blend per pixel with 5-bit channel math.
- Other primitives: `fill_rect16`, `round_rect16`, `round_rect_ring16`, `fill_circle16`, `draw_block16`, `draw_block16_faded`, `draw_shape16`.
- Rounded rectangles use a shared corner-inset table (`ROUND_INSETS`, `round_inset(r, dy)`), keeping drawing and clipping consistent.
- **Hollow rings**: `round_rect_ring16()` draws only the frame ring so cached blocks inside the board are never erased/redrawn during danger heat.
- **Pre-blended faded shapes**: translucent ghost previews are pre-blended against the empty-cell/background colour and drawn as opaque spans (`draw_block16_faded`), avoiding thousands of alpha blends per frame.

### Dirty-region architecture

- Clean base template `s_topBase` contains gradient, cards/labels, board frame/empty cells (no decor).
- Working template `s_topTemplate` contains the current decor composite; all `restore_tpl_rect()` calls during play read from it. This means restoring an effect box, dirty cell or HUD box never erases moving decor underneath.
- `s_topCellColor` tracks what block colour is currently painted per cell; a changed board/cell list produces a 64-bit dirty mask.
- Transient overlays use a cell mask (`top_transient_cells()` for ghost, line preview, dying cells, placement pop).
- Effect boxes are recorded after drawing (`top_record_effects()`) using particle kind/size and popup text width/font metrics.
- `draw_top()` branches:
  - `ST_TITLE`: title backdrop + decor + launch logo/text + fps;
  - `ST_OVER`: game-over blur UI only;
  - `ST_PAUSE`: simple full-template path + board/HUD/praise/overlay/effects;
  - `ST_PLAY`: incremental dirty-region path including shake and danger.
- `over_begin()` temporarily draws a final `ST_PLAY` frame into both canvases on the first game-over frame, then blurs it. Game-over rendering resets normal play's incremental state so the next run starts with a full template refresh.

### Animated background decor (lessons learned)

- 12 faint ghost blocks drift upward at **4..13 px/s**, wrapping from top to bottom with a new random x.
- They are composited into `s_topTemplate` over `s_topBase`:
  - old/new rectangles of blocks that crossed an integer pixel boundary are restored from the base and recomposited with all blocks at their new positions (preserves overlap order);
  - frames where no block crossed a pixel boundary cost nothing;
  - during incremental play the visible old/new strips are copied from the template to the live canvas before normal restores;
  - title draws the same blocks unclipped over the pre-darkened title gradient.
- **Do not clip decor to rectangular UI bounding boxes**: the board frame and HUD cards have rounded corners. Use the same rounded-outline/corner-inset geometry as the renderer, otherwise moving blocks create a rectangular solid-colour artifact at rounded corners.
- **Test masks must match rendering masks**: the drift regression test checks that exposed background changes while opaque board/card pixels stay identical; its occluder mask must also use rounded UI geometry, not bounding rectangles.

### Game-over blur/dissolve

- On first `ST_OVER` frame, blur the final gameplay canvas with a separable 9×9 box blur (radius 4, sliding window over 5-bit channels), darken toward navy, and cache targets:
  - `s_overTopTgt` (96 KB), `s_overBotTgt` (96 KB), shared `s_overBlurTmp` (96 KB).
- Dissolve over ~0.75 s using a **64-level 8×8 Bayer pattern**: each frame reveals only the newly crossed Bayer levels (~768 pixels per level per screen), avoiding full-screen blends.
- Top `GAME OVER` panel and bottom `PLAY AGAIN` button appear at the shared `GAMEOVER_UI_TIME` (`FX(1.2f)`) so both screens sync; input enables then too. Top/bottom pre-game-over "no pieces fit" messages were removed.
- Game-over panel text restores small boxes from `s_overTopTgt`, not the live template.

### Text/fonts and launch UI

- UI fonts are generated offline by `tools/gen_font.py` from **DejaVu Sans Bold** into `source/font.h` + `source/font_atlas.c`; generated files are checked in.
- Current atlas sizes: **12, 15, 16, 20, 28 px** (`BB_FONT_SMALL`, `BB_FONT_VALUE15`, `BB_FONT_BODY`, `BB_FONT_MEDIUM`, `BB_FONT_LARGE`).
  - `text_top_a()` bounds checks `fid > BB_FONT_LARGE`, so keep `BB_FONT_LARGE` last in the generated enum/table if adding sizes.
  - Coverage masks are 8-bit alpha; both top and bottom screens now use 16bpp and alpha-blend glyphs smoothly.
- Layout notes:
  - Top board: 8×8 cells, `CELL=18`, board at `(BOARD_PX=12, BOARD_PY=24)`, 144×144.
  - HUD cards: `PANEL_X=168`, width 82; SCORE y=16 h=48, BEST y=72 h=44, COMBO y=124 h=48.
  - SCORE/BEST values use 16 px normally and switch to **15 px** once displayed value is >= 10,000 (10k); 12 px is the overflow fallback. Smaller fonts are nudged down 1–2 px to keep baseline aligned.
  - Bottom play layout: aim grid `AIM_CELL=15`, `AIM_X=68`, `AIM_Y=6`, 120×120; tray starts `TRAY_Y=136`, slot width 80, `TRAY_CELL=9`.
  - Pause buttons: `BTN_X=36`, `BTN_W=184`, `BTN_H=26`, rows at `y=24+34*i`.
  - Game-over PLAY AGAIN button: `(32,108,192,32)`.
- Launch menu prototype:
  - Top: custom `BLOCK BLAST` pixel logo drawn from 6×10 bitmap glyphs with rounded 2-cell strokes, 3 px cells, per-letter vertical gradients, dark outline and breathing glow; framed `Nintendo DS Edition` with side accent lines; glowing gold BEST; lavender credit.
  - Bottom: title-only navy gradient backdrop with corner blocks, dual glowing accent lines and smoothly pulsing `TOUCH TO PLAY`. Do not use the pause backdrop for the launch screen if pause pixels should stay unchanged; `bot_draw_backdrop()` is still the pause path.
  - Bottom launch test checks the lit prompt is centred/isolated, so decorative lines/blocks must stay symmetric around centre and dark enough not to break the lit-pixel bounding box.

---

## 5. Popups, effects and UI behaviour

- **Popup texts** are specifically the floating text overlays:
  - praise banners: `GREAT!`, `AMAZING!`, `UNSTOPPABLE!`, `ALL CLEAR!`;
  - combo banner text: `COMBO X2+`;
  - score popups: `+N`;
  - `NEW BEST!`.
- Popup toggler:
  - ON by default (`Game.popupsOn = true` on `game_init`).
  - Pause menu: **L** or tap `POPUPS: ON/OFF` button.
  - Turning OFF clears active popups/praise and suppresses future popup creation, but **does not remove** particles, cell flashes, screen shake, sounds or the COMBO counter card.
  - Setting is saved immediately on toggle (`save_mark()` + `save_flush()`) and restored on next boot.
- `Game.popupsOn` is preserved by `game_new()` (starting a new run keeps preference); `game_init()` resets to ON only for a fresh process before `save_init()` overrides from the save file.
- VFX pools are fixed-size statics: 160 particles, 16 popups, 160 dying cells, screen shake.
- `fx_burst`, `fx_popup`, `fx_shake`, `fx_popups_clear`, `fx_reset`; fixed-point RNG is a deterministic xorshift (`fx_rand01()`), shared by effects/decor.

---

## 6. Input and lid handling

- Use libnds `scanKeys()` and `touchRead()` **exactly once per frame** in `input_poll()`, never from interrupts.
- `keysDown()/keysHeld()/keysUp()` provide edge/level state. Touch coordinates from `touchRead()` are already calibrated by libnds.
- Controls in this game:
  - Stylus drag from bottom tray to mirror grid; release places; forgiving snap is `game_snap()`.
  - D-pad moves ghost in button mode; auto-repeat uses 16-frame initial delay, 5-frame repeat.
  - A place, B cancel, L/R/Y cycle tray, START pause/resume, SELECT toggle FPS.
  - Pause: L toggles popups, X restart, Y Save & Quit, START/A resume; also touch buttons.
  - Title: touch/A/START continue saved run or start fresh if none; X starts fresh when a saved run exists.
  - Game over: A or touch PLAY AGAIN starts fresh; START quits to loader.
- **Lid / sleep mode (important BlocksDS 2.x behaviour)**:
  - By default libnds's ARM7 input helper counts closed-lid frames and calls `systemSleep()` automatically after ~20 frames (`inputSetLidSleepDuration(0)` can suppress it on ARM7; from ARM9 call `disableSleep()` to send `PM_REQ_SLEEP_DISABLE`).
  - Automatic sleep can fire from the ARM7 VBlank handler while the ARM9 is mid-frame, inside a FAT/SD save, or with DMA active. Worse, libnds's hardware sleep path (ARM7 `swiSleep()`) has a known DSi long-sleep bug: waking after a long sleep can freeze or show a glitched screen/sound (TWiLight Menu++ replaced libnds sleep with a custom loop for this reason). `systemSleep()` should therefore **not** be used for a robust game sleep mode.
  - Reliable project pattern: call `disableSleep()` at boot, handle the `KEY_LID` close edge in the main loop (clear input state, switch play → pause, flush save), render/present the paused frame at a clean VBlank boundary, then enter a custom light-sleep loop: cancel/mute SFX, `powerOff(PM_BACKLIGHT_TOP | PM_BACKLIGHT_BOTTOM)`, and while `keysHeld() & KEY_LID` call `scanKeys()` and `swiWaitForVBlank()` each frame. On lid open, `powerOn(...)`, restore audio, reset timer/FPS windows and continue from the pause screen.
  - Always call `scanKeys()` inside the sleep wait loop; checking the cached `keysHeld()` without refreshing can leave a stale lid bit and hang forever. `powerOff`/`powerOn` use the same PMIC backlight bits as `systemSetBacklightLevel(PM_BACKLIGHT_OFF)` and work on DS and DSi in both modes (TWiLight Menu++ uses the same calls).
  - Emulator note: in the local desmume-cli build Down is a **lid toggle** (one tap closes, the next opens), so tests tap it twice with a delay rather than holding it (X key autorepeat would toggle the lid repeatedly). While the custom sleep loop has the backlights off the emulator screenshot is completely black; take the pause screenshot only after the wake tap.
- Emulator key-map quirk (local desmume-cli): Down is a lid toggle and `z` produces SELECT; tests use these quirks, real hardware uses standard `KEY_*` constants.

---

## 7. Audio (Maxmod)

- Audio init:
  ```c
  soundEnable();
  mmInitDefaultMem((mm_addr)soundbank_bin);
  mmLoadEffect(...);   // one per SFX
  ```
  If loading fails (missing generated audio), game must fall back silently.
- `audio_play()` uses `mmEffectEx()` with `mm_sound_effect{ id, rate, volume, panning=128 }`.
  - `rate` is 6.10 fixed point: **1024 = normal pitch**.
- Sound asset pipeline: `tools/gen_audio.py` generates nine 22050 Hz signed 16-bit mono WAVs (`pick/place/clear/invalid/over/best/refill/tick/start.wav`); BlocksDS makefile runs `mmutil` to build the soundbank and wraps it with `bin2c`.
- **SFX macro collision fix**: `mmutil`'s generated `SFX_*` macros collide with enum names (`SfxId`). Capture IDs into enum/constants *before* `#undef`ing generated macros, and guard with per-asset `__has_include`/`BB_HAVE_SB_*` flags so the project still builds silently without audio files.
- No background music. ARM7 core is `arm7_maxmod.elf`; link `-lmm9 -lnds9 -lm`.
- Emulator audio tests use SDL disk capture (`SDL_AUDIODRIVER=disk`, `SDL_DISKAUDIOFILE`) and verify title silence, start/pick/place SFX audible, and silence after effects.

---

## 8. Filesystem and save data

- `fatInitDefault()` from `<fat.h>` once at boot: SD card (`sd:/`) when available, otherwise Slot-1 DLDI (`fat:/`).
- Candidate save paths, tried in order:
  1. `<drive>data/BlockBlastDS/save.dat` (best-effort `mkdir` + `stat` check);
  2. `<folder containing ROM>/blockblast_ds.sav` via `fatGetDefaultCwd()` (must `free()` the returned string);
  3. `<drive>blockblast_ds.sav`.
- `save_write()` retries remaining candidate paths if a write fails. Save state tracked in `App` (`saveOk`, `savePending`, `saveDirty`, `saveTimer`); no UI popup for saves.
- **Save format `BB3D` v3** — still a 100-byte little-endian record:
  - `magic=0x42423344`, `version=3`, `best`, `popupsOn` (byte formerly `reserved`), `hasGame`, `pad[2]`, `score`, `board[8][8]` int8, `slots[3]` int16, `combo`, `comboGrace`, `rng`, `crc32` (over first 96 bytes).
  - Magic/version are plain little-endian fields; host test helpers write matching `struct.pack` data with `zlib.crc32`.
  - Legacy **v1** has the same payload without CRC (96 bytes).
  - Legacy **v2** has CRC and a reserved byte always 0; no popup preference. On load, v1/v2 default popups **ON**; v3 reads `popupsOn != 0`.
  - Validate board cells (`-1..NUM_COLORS-1`), slot shape indices (`-1..g_numShapes-1`), and require at least one remaining piece before applying a resumable game.
- **Safe write rotation**: never overwrite live save in place. Write `<path>.tmp`; remove old `.bak`; rename live -> `.bak`; rename tmp -> live; if final rename fails, restore `.bak` -> live and remove tmp. FAT cannot rename onto an existing name, hence remove-before-rename.
- Autosave batches for **6 seconds (360 frames)** while dirty, skips writes mid-drag, and flushes immediately on pause, lid close, game over, Save & Quit and popup toggle.
- Save write duration uses `cpuStartTiming(0)` / `cpuEndTiming()` and stores ms in `App.saveMs`.
- **Emulator caveat**: DeSmuME R4 host-folder writes succeed inside emulation but host files are not updated after exit; reads of host files can be used for boot tests (placing a crafted save at the R4 root `blockblast_ds.sav` worked locally; nested `data/BlockBlastDS/save.dat` did not load in that emulator test). Real DS hardware or a writable-SD emulator is needed for end-to-end persistence verification.

---

## 9. Build/toolchain and generated assets

- Tested with **BlocksDS v2.0.2** + **Wonderful Toolchain GCC 16.2.0** (WSL2 Ubuntu):
  ```bash
  export BLOCKSDS=/opt/wonderful/thirdparty/blocksds/core
  export BLOCKSDSEXT=/opt/wonderful/thirdparty/blocksds/external
  export WONDERFUL_TOOLCHAIN=/opt/wonderful
  export PATH=/opt/wonderful/bin:/opt/wonderful/toolchain/gcc-arm-none-eabi/bin:$PATH
  make -j4
  make test
  ```
- Makefile is based on `$BLOCKSDS/sys/default_makefiles/rom_arm9/Makefile` (ARM9-only project, hybrid prebuilt ARM7 core). Release build uses `-O2`/`-DNDEBUG` defaults from stock makefile.
- Parallel-make race fix: add an explicit dependency so `source/audio.c.o` waits for generated `soundbank.c.o` (which emits `soundbank_bin.h`).
- `make desmume-rom` copies the release ROM to `tests/artifacts/BlockBlastDS_desmume.nds` and patches it with the R4 DLDI driver via `dldipatch` (`r4tf.dldi`). The release asset ROM itself stays **unpatched**.
- Asset generators (outputs checked in so normal builds don't need Python):
  - `tools/gen_audio.py` -> `data/audio/*.wav`
  - `tools/gen_font.py` -> `source/font.h`, `source/font_atlas.c` (needs Pillow + DejaVu Sans Bold; if adding font size, keep generated enum order with `BB_FONT_LARGE` last or update bounds checks)
  - `tools/gen_icon.py` -> `icon.png`

---

## 10. Testing and emulator lessons

- Automated flow (`make test` / `tests/run_tests.sh`):
  1. Host logic tests compile `source/game.c` + `tests/logic_test.c` with `gcc -O2 -Wall -Wextra`: unit tests, save round-trip, corruption/`.bak` recovery, legacy v1/v2, popup setting round-trip, 2000-game fuzz, greedy balance check.
  2. Silent DeSmuME under `Xvfb :99` with `SDL_AUDIODRIVER=dummy`, `ALSOFT_DRIVERS=null`; drives the R4-DLDI ROM with `xdotool` touch coordinates and captures 512×768 (2× scale) screenshots via ImageMagick `import`.
  3. Audio regression via `SDL_AUDIODRIVER=disk` capture.
  4. Popup boot-persistence test: crafted v3 save with popups OFF at R4 root, boot, pause, verify `POPUPS: OFF` label patch differs from default ON screenshot, tap pause popup button, verify label matches default ON patch.
- **Screenshot geometry** (2× emulator capture): top screen is rows 0..383, bottom screen rows 384..767; physical DS pixel `(x,y)` maps to `(2x, 2y)` in top crop and `(2x, 2y+384)` in full image.
- **HUD popup label test**: compare only the button label rectangle bottom crop `(120,194)-(360,226)` from `t04_paused.png` (default ON reference) to avoid unrelated background/HUD differences.
- Pixel checks used: bright text threshold, colourful tray/board pixels, launch bottom prompt lit-pixel bounding box centre/gaps, decor drift background changed vs opaque UI unchanged (`diff > 6` per channel sum), exact/near-exact popup label patch match.
- `tests/artifacts/` is gitignored; keep test screenshots/logs out of commits.
- **Emulator does not accurately model real-hardware cache/DMA/VBlank/CPU cost**; device profiling and frame pacing should be confirmed on real DS/DSi hardware. Still no physical console was available in this project, so treat timing claims as design targets verified by host/emulator tests, not hardware measurements.
- **Host test file paths**: logic tests write temporary `.sav` files in current directory and remove them; keep the test harness's working directory clean.

---

## 11. Quick checklist / pitfalls to remember

- [ ] Request DSi 134 MHz clock at boot when `isDSiMode()`; never require DSi-only APIs if the ROM must run on DS.
- [ ] No runtime floats in per-frame paths; use Q16.16 and precomputed tables.
- [ ] Draw in cached RAM canvases, not directly into uncached VRAM; flush D-cache ranges before DMA and after mutating DMA-read buffers.
- [ ] Top can double-buffer with VRAM A/B (map base 0/8); bottom fits only one 16bpp buffer, so RAM canvas + VBlank DMA (timing-tight).
- [ ] Use `swiWaitForVBlank()` once per frame and keep frame work under 16.7 ms for stable 60 FPS.
- [ ] Prefer dirty-region restores/cached cells/incremental effects over full template copies during play.
- [ ] If a template contains moving decor, recomposite only changed rectangles and ensure restores read the current decorated template; never clip rounded UI with rectangular obstacle boxes.
- [ ] Keep generated fonts/audio checked in; regenerate fonts with `tools/gen_font.py` and keep enum/`bb_fonts[]` ordering consistent with bounds checks.
- [ ] Save format changes need CRC + version/compat handling and backward compatibility with old saves; rotate through `.tmp` -> `.bak` because FAT rename cannot overwrite.
- [ ] Preserve VFX (particles, flashes, screen shake, sounds) when toggling popup texts; popup toggle only hides floating text/praise.
- [ ] Use `scanKeys()`/`touchRead()` once per frame in `input_poll()`; for sleep, `disableSleep()` + custom backlight-off lid loop (not libnds `systemSleep()`) avoids auto-sleep mid-frame/DMA/FAT races and the DSi long-sleep freeze bug.
- [ ] Keep audio optional/silent-capable and guard generated SFX macro collisions.
- [ ] Add host tests for portable logic/save format + targeted emulator pixel tests for UI regressions; remember emulator inputs/timing quirks.
