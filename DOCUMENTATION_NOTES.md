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
VRAM C (128 KB, 0x06200000)  Bottom screen, 8bpp bitmap, 2 × 64 KB buffers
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
  therefore uses two 8bpp buffers inside `VRAM_C`.

---

## 2. 2D rendering design

### Top screen — 16bpp direct colour, double buffered

- `videoSetMode(MODE_5_2D)`,
  `bgInitHidden(2, BgType_Bmp16, BgSize_B16_256x256, 0, 0)`.
- VRAM A/B mapped with `VRAM_A_MAIN_BG_0x06000000` and
  `VRAM_B_MAIN_BG_0x06020000`.
- `bgSetMapBase(bg, 0 or 8)` is toggled in `render_present()` immediately after
  `swiWaitForVBlank()`.  All drawing is done into the hidden buffer during the
  active display period.
- Pixel format is BGR555 with bit 15 set for opaque pixels.  Alpha blending is
  performed by the CPU on 5-bit channels (`blend555()`), keeping the renderer
  self-contained.
- The static gradient and right-hand panel cards/labels are pre-rendered once
  into a 96 KB RAM template and copied per frame with the optimised `memcpy()`
  (the DMA tutorial notes that DMA has cache-flush costs and is not always
  faster than libnds' `memcpy()`).
- The gameplay screen has three right-hand cards only: **SCORE**, **BEST** and
  **COMBO**.  There is no header strip or corner label over the board; the
  board itself starts 24 px from the top and is vertically centred with its
  frame.
- Value sizes: SCORE uses the 20 px font when a value fits (auto-shrinks to
  16 px or 12 px for very long scores).  BEST uses the smaller 16 px font (or
  12 px for very long bests) so its numbers stay inside the card.  COMBO uses
  the 16 px font so the counter sits comfortably inside its window.

### Bottom screen — 8bpp paletted, double buffered

- `videoSetModeSub(MODE_5_2D)`,
  `bgInitHiddenSub(2, BgType_Bmp8, BgSize_B8_256x256, 0, 0)`.
- Both 64 KB halves of VRAM C are used; `bgSetMapBase(bg, 0 or 4)` flips them.
- The palette (168 entries used out of 256) is built once at boot and copied to
  `BG_PALETTE_SUB`.  Index 0 doubles as backdrop colour
  (`setBackdropColorSub`).
- **VRAM store-width caveat:** the DS VRAM bus accepts 16/32-bit stores
  reliably, but lone 8-bit stores to VRAM can be dropped (observed during
  development while writing text pixel-by-pixel into the 8bpp bitmap).  The
  renderer therefore draws the bottom frame into a 48 KB 8bpp **main-RAM
  canvas** (`s_botCanvas`) using normal byte stores, then copies the finished
  image to the hidden VRAM buffer with one aligned `memcpy()`.  This is both
  correct on hardware and fast because drawing happens in cached RAM.

### Blocks, panels and effects

- Blocks are drawn procedurally with shaded bevel bands: top light, left/right
  side bands and a darker bottom band, plus a two-step face gradient.  On the
  8bpp screen the face uses precomputed "high" and "base" palette entries.
- Rounded rectangles use a small precomputed corner-inset table.
- Effects use fixed-size pools (no malloc in the game loop): 160 particles,
  16 text popups, 160 clearing cells, screen shake.  Palette colours for the
  bottom screen are precomputed for normal/dim pieces.
- Gameplay/UI timers and easing use Q16.16 fixed point (the ARM9 has no FPU).
  The only floating-point call in the per-frame path is inside the portable
  `game_snap()` helper.
- Frame pacing: both modes target **60 fps**, with one VBlank per frame.
  At boot the game checks `isDSiMode()`; in DSi mode it calls
  `setCpuClock(true)` to run the ARM9 at 134 MHz for extra rendering headroom.
  On DS hardware, or when a DSi boots the ROM in DS compatibility mode, the
  ARM9 stays at 67 MHz.  Every animation uses the fixed `1/60 s` frame
  duration (`FRAME_DT`).
- Main loop structure:
  `swiWaitForVBlank() → render_present() → input_poll() → state update →
  animation timers → render_frame()` (draws hidden buffers).  This yields one
  frame per VBlank with one frame of latency and guarantees buffer flips occur
  only during VBlank.
- Danger glow: the top-screen board frame blends toward red with the pulsed
  heat value, and three hollow halo rings around the board use a Q16→alpha
  calculation (`heat * FX(44/i) >> 32`) so their opacity follows the same
  pulse.  The bottom screen mirrors the effect through eight precomputed
  palette heat levels.
- Game-over blur: once the game-over veil starts (`overT > 0.9 s`) the top
  frame (board, HUD and backdrop) is captured once and blurred in place, then
  reused for every frame of the game-over panel.  The blur is a two-pass
  separable 9×9 box blur (radius 4, 5-bit channels, O(pixels) sliding window)
  using two 96 KB static main-RAM buffers; it costs nothing during normal play
  and only one 96 KB copy per frame while the game-over text is visible.  The
  cached snapshot is invalidated as soon as the game leaves the game-over
  state.

### Text rendering

The UI uses an anti-aliased proportional font baked from **DejaVu Sans Bold**
(`tools/gen_font.py`) in four pixel sizes:

- 12 px — small labels/hints
- 16 px — body, buttons, best/combo values
- 20 px — score value, title-screen best line, centred `TOUCH TO PLAY`
- 28 px — title-screen logo, praise banners, PAUSED / GAME OVER

Top screen text blends each glyph's 8-bit coverage mask into the 16bpp bitmap.
On the 8bpp bottom screen, ordered dithering of small glyphs looked broken and
was replaced with a fixed coverage threshold that produces clean, solid stems
from the same proportional masks.  This keeps every bottom-screen label crisp
and readable over any background colour.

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
  - START: pause / resume.
  - The launch screen's centred `TOUCH TO PLAY` prompt is the only bottom
    screen element, and the top launch screen has no second touch prompt
    (logo, `FOR NINTENDO DS`, best score and `MADE BY MAPDEX` only); pause and
    game-over buttons are touch targets.  When a saved run exists, touching
    `TOUCH TO PLAY` (or A/START) continues it, and X starts a fresh run;
    Restart in the pause menu does the same.
- Lid handling: libnds enters sleep automatically when the lid is closed.  On
  the frame the lid closes the game clears any drag, switches to the pause
  screen and flushes the save.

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
  layer, the music toggle and the `SELECT` binding have all been removed.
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
- Serialisation uses the portable `BB3D` version-2 format: payload plus CRC32,
  written to `save.dat.tmp`, with the live file rotated to `.bak` before the
  new file becomes live.  Loading validates every field and falls back to
  `.bak` if the live file is corrupt.  Legacy version-1 saves (no CRC) still
  load.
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
- The current release ELF is about 310 KB text/data with about 415 KB static
  BSS (including the two 96 KB game-over blur buffers).  It fits comfortably
  under the 4 MB DS limit.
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
  1. host logic/fuzz/save-rotation/corruption tests (`tests/logic_test.c`);
  2. title rendering (including the centred, isolated launch prompt on the
     bottom screen), touch start, stylus drag placement, pause overlay, resume
     and restart, using pixel-level checks on captured screenshots;
  3. audio capture: silent title → start SFX → silence → drag SFX burst →
     silence afterwards.
- **DeSmuME quirks found locally (not game bugs):**
  - The emulated R4 host-folder DLDI is effectively read-only from the host's
    point of view: `fopen`/`fwrite`/`rename` succeed inside the emulated
    filesystem, but host files are not updated after the emulator exits.  Save
    serialisation, CRC checking, `.bak` rotation and corruption recovery are
    therefore verified by host tests; path selection and write success are
    exercised in the emulator.  Use real DS hardware (or an emulator with a
    writable SD-card filesystem) for end-to-end save persistence.
  - The `desmume-cli` build in this environment does not follow the stock
    0.9.13 key map despite its version string: several PC keys produce
    unexpected DS button bits (for example `z` produces SELECT and the Down
    arrow produces the lid bit).  The test script accounts for this; the game
    uses standard libnds `KEY_*` constants and needs no special handling on
    hardware.
