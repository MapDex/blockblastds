# Third-party notices

Block Blast DS by MapDex is distributed under the zlib license (see
`LICENSE`).  It builds against and/or embeds output from the following
third-party projects.  Their licenses apply to their respective components;
nothing here changes the license of the game's own source code.

## Original project

- **Block Blast 3DS** by TheFilip - https://github.com/TheFilipcom4607/BlockBlast-3DS
  - License: zlib (see `LICENSE`).
  - Block Blast DS is based on this project: its core rules, scoring, piece
    set, and sound design originate from Block Blast 3DS.

## BlocksDS SDK and libraries

- **BlocksDS** — https://github.com/blocksds/sdk (codeberg.org/blocksds/sdk)
  - libnds, default ARM7 cores, build makefiles, tools (ndstool, mmutil, bin2c,
    dldipatch) — zlib / MIT / MPL-2.0 components as documented in
    `$BLOCKSDS/licenses/`.
  - picolibc (linked by the toolchain) — BSD-style licenses.
- **Maxmod** — https://github.com/blocksds/maxmod (as bundled with BlocksDS)
  - License: ISC.  Used for the ARM7 soundbank playback of the WAV sound
    effects.
- **Wonderful Toolchain / GCC arm-none-eabi** — toolchain only.

## Font

- **DejaVu Sans Bold** — https://dejavu-fonts.github.io/
  - Copyright (c) 2003 Bitstream, Inc. and DejaVu contributors.
  - License: Bitstream Vera Fonts license + DejaVu changes (permissive,
    requires that the font not be sold by itself and that copyright/license
    notices be retained; rasterised glyph masks are embedded here).
  - `source/font.h` and `source/font_atlas.c` are generated from DejaVu Sans
    Bold by `tools/gen_font.py`.  Only coverage masks of glyphs are embedded;
    the font file itself is not redistributed.

## Generated assets

- `data/audio/*.wav` are synthesised by `tools/gen_audio.py` (standard
  library only).  No third-party samples are used.
- `icon.png` is generated procedurally by `tools/gen_icon.py`.
