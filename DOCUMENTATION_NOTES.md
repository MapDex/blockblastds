# Block Blast DS - Documentation Notes

These notes summarise the BlocksDS documentation used while designing Block
Blast DS by MapDex and record how each platform feature maps onto the
implementation.  Statements about libnds/Maxmod behaviour come from the
official BlocksDS documentation and example code (checked against the locally
installed SDK, BlocksDS **v2.0.2**, Wonderful Toolchain GCC **16.2.0**).

Official documentation consulted:

- BlocksDS documentation index — https://blocksds.skylyrac.net/docs/
- Introduction — https://blocksds.skylyrac.net/docs/introduction/
- Library documentation — https://blocksds.skylyrac.net/docs/libs/ and `/libs/`
- 2D graphics tutorial — https://blocksds.skylyrac.net/tutorial/basic/introduction_2d/
- Backgrounds tutorial — https://blocksds.skylyrac.net/tutorial/basic/backgrounds/
- Sprites tutorial — https://blocksds.skylyrac.net/tutorial/basic/sprites/
- Audio tutorial — https://blocksds.skylyrac.net/tutorial/basic/audio/
- Input tutorial — https://blocksds.skylyrac.net/tutorial/basic/input/
- DMA tutorial — https://blocksds.skylyrac.net/tutorial/intermediate/dma/
- Memory management tutorial — https://blocksds.skylyrac.net/tutorial/intermediate/memory_management/
- Filesystems guide — https://blocksds.skylyrac.net/docs/guides/filesystem/
- Optimization guide — https://blocksds.skylyrac.net/docs/guides/optimization_guide/
- Usage notes — https://blocksds.skylyrac.net/docs/guides/usage_notes/
- Build process — https://blocksds.skylyrac.net/docs/internal/build_process/
- Memory map — https://blocksds.skylyrac.net/docs/internal/memory_map/
- Debugging guide — https://blocksds.skylyrac.net/docs/guides/debugging/

The local SDK examples (`$BLOCKSDS/examples/graphics_2d/bg_bmp_16bit`,
`bg_bmp_8bit`, `maxmod/basic_sounds`, `filesystem/save_data`,
`filesystem/all_filesystems`, `templates/rom_arm9_only`) were also used as
reference implementations for the exact API calls.

---

## 1. Hardware limits and architecture

| Item | Nintendo DS (BlocksDS) |
|---|---|
| Main CPU | ARM946E-S (ARMv5TE), ARM9, 67 MHz nominally, **no FPU** |
| Secondary CPU | ARM7TDMI, 33 MHz; runs the sound engine, touch/key IPC and filesystem helpers |
| Screens | Two 256×192 LCDs, 60 Hz.  The main 2D engine is normally the top screen and the sub engine the bottom screen. |
| Main RAM | 4 MB on Nintendo DS. |
| ITCM / DTCM | 32 KB / 16 KB, ARM9-local and very fast; neither DMA nor the ARM7 can see them.  The main thread stack lives in DTCM. |
| Static binary limits | ~3.7 MiB ARM9. |
| VRAM | 656 KB total: A–D 128 KB each, E 64 KB, F/G 16 KB each, H 32 KB, I 16 KB.  Bank purpose restrictions apply (see below). |
| Sound | 16 hardware-mixed channels on the ARM7, up to 32 kHz sample playback; PSG/noise on channels 8–15. |
| Input | A/B/Select/Start, D-pad, L/R, X/Y, touchscreen (calibrated by libnds), lid. |

### VRAM banks used by this game

```
VRAM A (128 KB, 0x06000000)  Top screen, 16bpp bitmap buffer 0
VRAM B (128 KB, 0x06020000)  Top screen, 16bpp bitmap buffer 1
VRAM C (128 KB, 0x06200000)  Bottom screen, 16bpp bitmap, single buffer
VRAM D-I                     unused (LCDC)
```

Both 2D engines use `MODE_5_2D` (layers 2/3 are extended bitmap backgrounds);
the 3D engine is never enabled.

Key VRAM facts from the Backgrounds tutorial:

- A 256×256 16bpp bitmap occupies 128 KB (one full bank); a 256×256 8bpp bitmap
  occupies 64 KB.
- In bitmap modes, the screen-base field used by `bgSetMapBase()` is in units
  of 16 KB.  The `bg_bmp_16bit` example switches between map base 0 and 8
  (128 KB) for double buffering; the `bg_bmp_8bit` example switches between 0
  and 4 (64 KB).
- The top screen has two banks available (A and B) for two 16bpp buffers.
- The sub engine background VRAM slot is only 128 KB total (`VRAM_C` or
  `VRAM_H`+`VRAM_I`), so two 16bpp buffers do not fit.  The bottom screen
  therefore uses one 16bpp buffer in `VRAM_C` (single-buffered) and copies a
  16bpp main-RAM canvas into it during VBlank.

---

## 2. 2D rendering design

### Top screen — 16bpp direct colour, double buffered

- `videoSetMode(MODE_5_2D)`,
  `bgInitHidden(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0)`.
- VRAM A/B mapped with `VRAM_A_MAIN_BG_0x06000000` and
  `VRAM_B_MAIN_BG_0x06020000`.
- `bgSetMapBase(bg, 0 or 8)` is toggled in `render_present()` immediately after
  `swiWaitForVBlank()`.
- All top-screen drawing happens in a cached 96 KB main-RAM canvas
  (`s_topCanvas`), not directly in uncached VRAM.  At the end of `draw_top()`
  the canvas is cache-flushed and an asynchronous DMA transfer (channel 1)
  copies it into the hidden VRAM back buffer while the CPU draws the bottom
  screen.  `render_present()` waits for that DMA before flipping the buffer.
- Pixel format is BGR555 with bit 15 set for opaque pixels.  Alpha blending is
  performed by the CPU on 5-bit channels (`blend555()`), keeping the renderer
  self-contained.
- The static gradient, right-hand panel cards/labels and the normal
  zero-danger board frame/empty cells are pre-rendered once into a 96 KB clean
  base template (`s_topBase`), with a second 96 KB working template
  (`s_topTemplate`) that includes the drifting background decor.  Resting
  placed blocks are **cached on the canvas**: `s_topCellColor[8][8]` records
  the block colour currently drawn in each cell, and only cells whose block
  changed (new placement, clear, colour change), cells touched by transient
  overlays (ghost, line preview, clearing cells, placement pop) or cells
  intersecting restored effect boxes are restored from `s_topTemplate` and
  redrawn.  Because every restore reads the current decorated template,
  moving decor never leaves holes under restored particles, popups, danger
  frames or HUD boxes.  Unchanged crowded boards therefore cost no per-block
  redraws.
- Background decor animation: the 12 faint ghost blocks drift upward at
  4..13 px/s (wrapping from top to bottom with a new random x) and are
  composited into `s_topTemplate` over the clean base, clipped against the
  rounded outlines of the opaque board frame and the three right-hand cards
  (using the same corner-inset table as `round_rect16`, so blocks continue
  smoothly through the background corner gaps instead of hitting a rectangular
  cut-out).  Their integer positions
  only cross a pixel boundary every few frames, so `deco_sync()` tracks the
  positions baked into the template and only when a block moves does it:
  restore that block's old/new rectangles from `s_topBase`, recomposite all
  blocks at their new positions into those small rectangles (preserving
  overlap order), and (during incremental play) copy the visible old/new
  strips from `s_topTemplate` onto the live canvas before the frame's normal
  restores/redraws.  Frames where no block crossed a pixel boundary cost
  nothing.  Touched template rows are flushed from D-cache because full-screen
  refreshes DMA `s_topTemplate`; title frames draw the same blocks unclipped
  over the pre-darkened title gradient.
- Danger heat no longer erases/redraws the whole board: the template's inner
  board is already the same dark colour, so only the outer frame ring
  (`round_rect_ring16`), the heated empty cells and the halo strips (restored
  from the template first to avoid alpha accumulation) are updated each frame.
  Occupied blocks stay cached.  On the frame danger ends, the normal
  frame/empty cells are restored once.  Full-template copies are kept only for
  title/pause/game-over transitions and the first play frame.
- The bottom screen uses the same cached-block scheme for the aim grid
  (`s_botCellColor[8][8]`): only changed/ghost cells are restored and redrawn;
  danger heat redraws only the aim-frame ring and heated empty cells in place.
  Previous tray-piece/return/drag rectangles and a changed selected slot are
  restored from `s_botTemplate`; tray pieces and the drag piece are redrawn on
  top.
- Translucent ghost previews are pre-blended once against the empty-cell
  background and drawn with opaque 32-bit spans (`draw_block16_faded`), so
  dragging does not alpha-blend thousands of pixels per frame.
- The gameplay screen has three right-hand cards only: **SCORE**, **BEST** and
  **COMBO**.  There is no header strip or corner label over the board; the
  board itself starts 24 px from the top and is vertically centred with its
  frame.
- Value sizes: SCORE and BEST use the same 16 px font normally, drop to a
  15 px font (1 px smaller) once the displayed value reaches 10000 (10k), and
  fall back to 12 px only if the number still would not fit the card.  The
  smaller fonts are nudged down 1-2 px so the numeric baseline stays aligned
  and the pair reads consistently.  COMBO uses the 16 px font so the counter
  sits comfortably inside its window.

### Bottom screen - 16bpp direct colour, single-buffered

- `videoSetModeSub(MODE_5_2D)`,
  `bgInitHiddenSub(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0)`.
- One 16bpp 256×256 bitmap in VRAM C (128 KB) at map base 0.  A second 16bpp
  buffer does not fit in the sub engine's 128 KB BG VRAM, so there is no page
  flip on this screen.
- The frame is drawn into a 96 KB 16bpp **main-RAM canvas** (`s_botCanvas`,
  256×192) using the same 16bpp primitives, alpha blending and anti-aliased
  text as the top screen.  The canvas is cache-flushed at the end of
  `render_frame()`; `render_present()` then starts a blocking DMA transfer on
  channel 3 into VRAM C immediately after `swiWaitForVBlank()`.
- The bottom template bakes the unselected tray slots and the normal
  zero-danger aim-grid frame/empty cells.  Normal play only draws occupied aim
  cells, the pre-blended opaque ghost/shadow and tray pieces; selected slots
  or danger heat redraw their respective overlays.  This removes most of the
  64-cell grid fills from the per-frame path.
- **Timing note:** the VBlank DMA of ~96 KB is still timing-tight.  If it ever
  overran VBlank on real hardware the sub engine could display a torn frame;
  this is the trade-off for getting 16bpp colour on the bottom screen.

### Blocks, panels and effects

- Blocks are drawn procedurally with shaded bevel bands: top light, left/right
  side bands and a darker bottom band, plus a smooth face gradient.  Both
  screens now use the same 16bpp block renderer; dimmed/unfittable bottom
  pieces use alpha blending instead of precomputed 8bpp blend entries.
- Rounded rectangles use a small precomputed corner-inset table.
- Effects use fixed-size pools (no malloc in the game loop): 160 particles,
  16 text popups, 160 clearing cells, screen shake.
- Line-clear VFX are fully preserved and rendered incrementally: after drawing,
  `top_record_effects()` stores the screen-space bounding boxes of every active
  particle and popup; the next frame restores just those boxes from the
  template before drawing the new positions.  Popup texts — "+N" score
  popups, "NEW BEST!", and the "GREAT!" / "AMAZING!" / "UNSTOPPABLE!" /
  "ALL CLEAR!" / "COMBO X" praise banners - are a toggleable feature, ON by
  default.  In the pause menu, L or the `POPUPS: ON/OFF` touch button toggles
  them; turning them off clears active popup/praise text without touching
  particles, cell flashes, sounds or screen shake.  The setting is stored in
  `Game.popupsOn` and written to the save immediately on toggle, so it is
  restored on the next boot; first launch and legacy v1/v2 saves default to
  ON.  Dying cells and line
  previews are part of the dynamic-cell mask.  Screen shake restores the union
  of the previous and current shifted board bounding boxes (including halo
  margin) from the template and redraws the shifted board, and danger heat
  redraws the heated frame/empty cells in place with one template restore when
  danger ends.  None of these states fall back to a full-screen template copy.
- Gameplay/UI timers and easing use Q16.16 fixed point (the ARM9 has no FPU).
  The only floating-point call in the per-frame path is inside the portable
  `game_snap()` helper.
- Frame pacing: both modes target **60 fps**, with one VBlank per frame.
  At boot the game checks `isDSiMode()`; in DSi mode it calls
  `setCpuClock(true)` to run the ARM9 at 134 MHz for extra rendering headroom.
  On DS hardware, or when a DSi boots the ROM in DS compatibility mode, the
  ARM9 stays at 67 MHz.  Every animation uses the fixed `1/60 s` frame
  duration (`FRAME_DT`).  The loop is VBlank-synchronized rather than
  unlocked: if a frame exceeds 16.7 ms it misses one VBlank and drops to
  30 fps.  Dirty-region updates and baked templates keep real-hardware play
  frames around a few milliseconds, comfortably inside the 16.7 ms budget.
  Pressing SELECT toggles an optional `NN FPS` readout in the top-right corner
  (TIMER3 sampled every 15 frames; TIMER0/1 are reserved for
  `cpuStartTiming()`).  The meter is off by default and its small box is
  restored from the template/background only while it is visible.
  HUD score/best/combo boxes are redrawn only when their values change or a
  pulsing effect (hot combo / new best) is active.
- Main loop structure:
  `swiWaitForVBlank() → render_present() → input_poll() → state update →
  animation timers → render_frame()`.  `render_frame()` draws the top into
  cached RAM and starts async DMA to the hidden top buffer, then draws and
  flushes the bottom RAM canvas.  `render_present()` waits for the top DMA,
  flips the top buffer, and DMAs the bottom canvas into VRAM C during VBlank.
  Buffer flips occur only during VBlank.
- Danger glow: the top-screen board frame blends toward red with the pulsed
  heat value, and three hollow halo rings around the board use a Q16→alpha
  calculation (`heat * FX(44/i) >> 32`) so their opacity follows the same
  pulse.  The bottom screen mirrors the effect with continuous 16bpp colour
  mixes for the frame and empty cells, so it also pulses smoothly.
- Animated game-over blur (both screens): on the first `ST_OVER` frame the
  final gameplay frame of each screen is rendered into its canvas, then
  blurred with a two-pass separable 9×9 box blur (radius 4, 5-bit channels,
  O(pixels) sliding window) and darkened toward navy.  The blurred+darkened
  targets live in two 96 KB buffers (`s_overTopTgt`, `s_overBotTgt`) with one
  shared 96 KB scratch buffer (`s_overBlurTmp`).  Over `OVER_FADE_TIME`
  (0.75 s) the canvases dissolve from sharp to target using a 64-level 8×8
  Bayer pattern (`over_reveal_level()`): each frame reveals only the newly
  crossed levels (768 pixels per level per screen), so the animation costs
  about one screen copy spread over ~45 frames instead of full-screen blends.
  After the dissolve, top game-over text boxes (and the pulsing `NEW BEST!`
  line) are restored from the top target before redrawing.  The bottom screen
  shows only the blurred playfield until the shared `GAMEOVER_UI_TIME` (1.2 s),
  when the top GAME OVER panel and bottom PLAY AGAIN button + hint appear in
  the same frame (input is enabled at the same time); there is no
  pre-game-over "no pieces fit" message.
  Game-over rendering does not touch the normal-play dirty-region state, which
  is reset so the next run starts from a full template refresh.

### Text rendering

The UI uses an anti-aliased proportional font baked from **DejaVu Sans Bold**
(`tools/gen_font.py`) in five pixel sizes:

- 12 px - small labels/hints (and overflow fallback for very long score/best values)
- 15 px - score/best values at 10,000 or more (1 px smaller than the normal value font)
- 16 px - body, buttons, score/best values below 10,000, combo value
- 20 px - title-screen best line, centred `TOUCH TO PLAY`
- 28 px - popup praise banners (when popups enabled), GAME OVER, centred PAUSED

The top launch-screen `BLOCK BLAST` logo is not from the font atlas: it is a
prototype arcade pixel logo drawn from chunky 6x10 bitmap glyphs with rounded
2-cell strokes, scaled to 3 px cells with per-letter vertical colour gradients,
a dark outline and a slowly breathing colour glow.  The launch subtitle is framed by two indigo accent
lines; the bottom launch screen uses a title-only navy backdrop with corner
blocks, framed accent lines and a smoothly pulsing `TOUCH TO PLAY` prompt.

Both screens now use 16bpp direct colour, so every glyph coverage mask is
alpha-blended into the bitmap on the top and bottom screens alike.  The bottom
text is smooth and anti-aliased with no dithering or hard coverage cutoff.

The generated atlas (`source/font.h`, `source/font_atlas.c`) is checked in;
normal builds do not require Python or Pillow.

---

## 3. Input

- `scanKeys()` and `touchRead()` are called exactly once per frame in
  `input_poll()`, never from an interrupt, as required by the Input tutorial.
- `keysDown()/keysHeld()/keysUp()` provide edge and level information.
- D-pad auto-repeat uses a 16-frame initial delay and a 5-frame repeat period,
  implemented in `input.c`.
- Touch coordinates from `touchRead()` are already calibrated by libnds.
- Controls implemented:
  - Stylus: grab a tray piece (`TRAY_Y` region), drag over the bottom mirror
    grid, release to place.  Forgiving snapping uses the portable `game_snap()`.
  - D-pad: move the ghost piece in button mode (auto-repeat).
  - A: place the ghost piece.  B: cancel button-mode selection.
  - L / R (and Y): cycle to the previous / next available tray piece.
  - START: pause / resume.  SELECT: toggle the on-screen FPS meter.
  - L (pause menu) or the POPUPS touch button: toggle popup texts (on by
    default; saved immediately and restored on the next launch).
  - The bottom launch screen shows only the centred `TOUCH TO PLAY` prompt
    (framed by decorative accent lines and dark corner blocks), and the top
    launch screen has no second touch prompt (pixel logo, `Nintendo DS
    Edition`, best score and `MADE BY MAPDEX`); pause and game-over buttons are
    touch targets.  When a saved run exists, touching `TOUCH TO PLAY` (or
    A/START) continues it, and X starts a fresh run; Restart in the pause
    menu does the same.
- Lid handling: libnds's ARM7 input code automatically enters hardware sleep
  after the lid has been closed for ~20 frames (via `systemSleep()`), which can
  interrupt the ARM9 mid-frame or during a save/DMA operation.  In addition,
  libnds's hardware sleep path (ARM7 `swiSleep()`) has a known long-sleep
  problem on DSi: waking after a long time asleep can leave the display,
  sound or IPC in a bad state, producing a freeze or glitched screen/sound
  (the TWiLight Menu++ project hit the same libnds issue and replaced
  `systemSleep()` with a custom sleep loop).  This game therefore calls
  `disableSleep()` at boot and **never calls `systemSleep()`**.  On the
  `KEY_LID` close edge it clears drag/ghost state, switches play to pause and
  flushes the save.  The paused frame is rendered and presented on the next
  clean VBlank; after `render_present()` (when both the top async DMA and the
  bottom VBlank DMA are idle) the game enters `sleep_wait_lid_open()`: it
  cancels/mutes Maxmod effects (`audio_suspend()`), switches both backlights
  off via `powerOff(PM_BACKLIGHT_TOP | PM_BACKLIGHT_BOTTOM)`, and idles at
  60 Hz calling `scanKeys()` + `swiWaitForVBlank()` until the lid bit clears.
  On opening the lid it restores both backlights and audio, refreshes the FPS
  timer window and continues from the paused screen.  Because the CPUs and
  hardware are not actually powered down, sleep duration cannot trigger the
  libnds long-sleep bug; the screen is dark and the console is silent while
  closed.

---

## 4. Audio (Maxmod)

- Uses the default BlocksDS hybrid ARM7 core `arm7_maxmod.elf`
  (`$BLOCKSDS/sys/arm7/main_core/arm7_maxmod.elf`) and links `-lmm9`.
- `AUDIODIRS := data/audio`; the BlocksDS makefile runs `mmutil` to build a
  soundbank and wraps it with `bin2c`.
- `audio_init()` calls `soundEnable()`, `mmInitDefaultMem(soundbank_bin)` and
  `mmLoadEffect()` for every SFX; if any of these fail the game simply runs
  silently.  `audio.c` uses `__has_include()` and per-asset `#ifdef` guards,
  so removing the audio files still leaves a buildable, non-crashing silent
  game.
- The game has **no background music**.  The MOD module, the heartbeat tension
  layer and the music toggle have been removed; `SELECT` is now used only for
  the optional FPS meter.
- `audio_play()` uses `mmEffectEx()` with `mm_sound_effect{ id, rate (6.10
  fixed point, 1024 = normal pitch), volume, panning=128 }`.
- Assets in `data/audio/` are generated by `tools/gen_audio.py`:
  - `pick/place/clear/invalid/over/best/refill/tick/start.wav`: 22050 Hz signed
    16-bit mono PCM, procedurally synthesised; nine effects in total.
- **SFX loading fix:** `mmutil`'s `SFX_*` macros collide with the game's
  `SfxId` enum names.  Capturing them in macros that were then `#undef`ed
  caused macro bodies to expand to the enum values at use time, so every SFX
  loaded sample 0 (`best.wav`).  IDs are now captured into enum constants before
  undefining the macros, with separate `BB_HAVE_SB_*` guards.
- `tests/run_tests.sh` records emulator audio (SDL disk driver) and asserts the
  title is silent, the start and pick/place SFX are audible, and the output
  returns to silence afterwards.

---

## 5. Filesystem and save system

- `fatInitDefault()` from `<fat.h>` is called once at boot.  It brings up the
  SD-card filesystem (`sd:/`) as the default drive when available; under a DS
  flashcard/DeSmuME it uses the Slot-1 DLDI driver (`fat:/`).
- Candidate save paths, tried in order:
  1. `<drive>data/BlockBlastDS/save.dat` (directories created with `mkdir` and
     verified with `stat`; best-effort creation)
  2. `<directory containing the ROM>/blockblast_ds.sav` (via
     `fatGetDefaultCwd()`, which must be `free()`d)
  3. `<drive>blockblast_ds.sav`
- `save_write()` retries the remaining candidates if a write fails.  Save
  state is kept in `App` (`saveOk`, `savePending`, `saveDirty`, `saveTimer`);
  saving runs silently and never opens a UI card.
- Serialisation uses the portable `BB3D` version-3 format (still a 100-byte
  record): payload plus trailing CRC32, written to `save.dat.tmp`, with the
  live file rotated to `.bak` before the new file becomes live.  Version 3
  uses the byte reserved in version 2 (`SaveBlob.popupsOn`) for the persistent
  popups ON/OFF setting; version 2 files (reserved byte always 0) and version
  1 files (no CRC) are still accepted, validating/resolving with popups
  defaulting to ON.  Loading validates every field and falls back to `.bak` if
  the live file is corrupt.  Toggling popups in the pause menu updates
  `app.popupsOn`/`app.g.popupsOn` and calls `save_mark()` + `save_flush()`
  immediately so the preference survives even without another gameplay save.
- Autosave batches changes for 6 seconds (360 frames), skips writes mid-drag,
  and flushes immediately on pause, lid close, game over and Save & Quit.
- Write timing uses `cpuStartTiming(0)` / `cpuEndTiming()` and is stored in
  `App.saveMs` for diagnostics.

---

## 6. Build process

- BlocksDS project makefile based on
  `$BLOCKSDS/sys/default_makefiles/rom_arm9/Makefile` (ARM9-only project using
  the prebuilt hybrid ARM7 core).
- Toolchain: `/opt/wonderful` (Wonderful Toolchain + BlocksDS v2.0.2,
  `arm-none-eabi-gcc` 16.2.0, GCC default `-mthumb -mcpu=arm946e-s+nofp` flags
  from the stock makefile, `-O2` release build with `-DNDEBUG`).
- `DEFINES := -DPICOLIBC_LONG_LONG_PRINTF_SCANF` selects the integer-only
  picolibc printf/scanf variant (optimization guide) since the game never
  prints floats.
- ARM7 core: `arm7_maxmod.elf`.  Libraries: `-lmm9 -lnds9 -lm`.
- Build outputs are `BlockBlastDS.nds` (plus `build/BlockBlastDS.elf`, `.map`,
  and the generated soundbank).  The ROM is a standard Nintendo DS image that
  boots on DS hardware, flashcarts, and DeSmuME.
- The current ELF is about 314 KB text/data with about 792 KB static BSS
  (including the three 96 KB game-over blur buffers, the two 96 KB screen RAM
  canvases, the top base/working templates and the bottom template).  It fits
  comfortably under the 4 MB DS limit.
- Parallel-make race fix: the stock makefile lets `audio.c` start as soon as
  `soundbank.h` exists, while `soundbank_bin.h` is emitted by the
  `soundbank.c.o` recipe.  The Makefile adds an explicit dependency from
  `build/.../source/audio.c.o` to `soundbank.c.o`.
- `make desmume-rom` creates a copy of the release ROM under `tests/artifacts/`
  patched with the R4 DLDI driver for DeSmuME.  The release ROM itself stays
  unpatched for real hardware.
- Host tools/scripts:
  - `tools/gen_audio.py` regenerates `data/audio/*.wav`.
  - `tools/gen_font.py` regenerates `source/font.h` and `source/font_atlas.c`
    (requires Pillow + DejaVu Sans Bold; output is checked in).
  - `tools/gen_icon.py` regenerates the 16-colour 32×32 `icon.png`.

Typical build:

```bash
export BLOCKSDS=/opt/wonderful/thirdparty/blocksds/core
export BLOCKSDSEXT=/opt/wonderful/thirdparty/blocksds/external
export WONDERFUL_TOOLCHAIN=/opt/wonderful
export PATH=/opt/wonderful/bin:/opt/wonderful/toolchain/gcc-arm-none-eabi/bin:$PATH
make -j4
make desmume-rom      # optional test copy
tests/run_tests.sh    # host rules tests + silent emulator tests
```

---

## 7. Emulator testing notes

- Environment: WSL2 Ubuntu 26.04, `desmume-cli` 0.9.13 (SDL2 frontend),
  Xvfb, xdotool, ImageMagick `import`, Pillow.
- All emulator runs happen silently under `Xvfb :99` with
  `SDL_AUDIODRIVER=dummy` (or `disk` for audio capture) and
  `ALSOFT_DRIVERS=null`.  No window or sound device is exposed to the user.
- `tests/run_tests.sh` automates:
  1. host logic/fuzz/save-rotation/corruption tests plus popup-setting
     round-trip and legacy v1/v2 default compatibility (`tests/logic_test.c`);
  2. title rendering (including the centred, isolated launch prompt on the
     bottom screen), touch start, stylus drag placement, pause overlay, resume,
     restart, and drifting-decor checks on an idle play screen (exposed
     background changes, board frame/cards stay identical), using pixel-level
     checks on captured screenshots;
  3. audio capture: silent title → start SFX → silence → drag SFX burst →
     silence afterwards;
  4. popup persistence across boot: start with a v3 save holding POPUPS OFF,
     check the pause menu shows OFF, tap the button and verify the ON label
     matches the default-run pause screenshot.
- **DeSmuME quirks found locally (not game bugs):**
  - The emulated R4 host-folder DLDI is effectively read-only from the host's
    point of view: `fopen`/`fwrite`/`rename` succeed inside the emulated
    filesystem, but host files are not updated after the emulator exits.  Save
    serialisation, CRC checking, `.bak` rotation, corruption recovery and the
    popup setting are therefore verified by host tests; the emulator popup
    boot test places a crafted v3 save at the R4 root (`blockblast_ds.sav`,
    candidate 3; the emulated nested `data/...` folder did not load in local
    tests) to verify `save_init()` -> `main()` -> pause UI restoration.
    Path selection and write success are exercised in the emulator.  Use real
    DS hardware (or an emulator with a writable SD-card filesystem) for
    end-to-end save persistence.
  - The `desmume-cli` build in this environment does not follow the stock
    0.9.13 key map despite its version string: several PC keys produce
    unexpected DS button bits (for example `z` produces SELECT and the Down
    arrow produces the lid bit).  The test script accounts for this; the game
    uses standard libnds `KEY_*` constants and needs no special handling on
    hardware.
