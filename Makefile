# SPDX-License-Identifier: CC0-1.0
#
# Block Blast DS - BlocksDS makefile.
#
# Build (Wonderful Toolchain + BlocksDS v2.0.2 or newer):
#     make -j4
#
# Produces BlockBlastDS.nds.  When an SD-card filesystem is available it uses
# "sd:/" through libnds/fatInitDefault; otherwise it falls back to the DLDI
# filesystem provided by the loader or flashcard.

BLOCKSDS	?= /opt/blocksds/core
BLOCKSDSEXT	?= /opt/blocksds/external

# User config
# ===========

NAME		:= BlockBlastDS
GAME_TITLE	:= Block Blast DS
GAME_SUBTITLE	:= Puzzle Game
GAME_AUTHOR	:= MapDex
GAME_ICON	:= icon.png

COMPDB		?= 0

# Source code paths
# -----------------

SOURCEDIRS	:= source
INCLUDEDIRS	:= source
AUDIODIRS	:= data/audio

# Defines passed to all files
# ---------------------------

# Game code never prints floats; the integer-only printf/scanf variants keep
# the ARM9 binary small (see BlocksDS optimization guide).
DEFINES		:= -DPICOLIBC_LONG_LONG_PRINTF_SCANF

# Libraries
# ---------

# Default hybrid ARM7 core with Maxmod + libnds sound support.
ARM7ELF		:= $(BLOCKSDS)/sys/arm7/main_core/arm7_maxmod.elf

LIBS		:= -lmm9 -lnds9 -lm
LIBDIRS		:= $(BLOCKSDS)/libs/maxmod \
		   $(BLOCKSDS)/libs/libnds

# Release build; no libnds assertions or debug allocation checks in the ROM.
CFLAGS		:= -DNDEBUG

include $(BLOCKSDS)/sys/default_makefiles/rom_arm9/Makefile

# The stock dependency graph lets audio.c start compiling as soon as
# soundbank.h appears, while soundbank_bin.h is produced by the
# soundbank.c.o recipe.  With parallel make that is a race, so order
# audio.c.o after the generated C file's object.
ifneq ($(SOURCES_AUDIO),)
$(BUILDDIR)/source/audio.c.o: $(SOUNDBANKDIR)/soundbank.c.o
endif

# Emulator test helper: a copy of the release ROM patched with the R4 DLDI
# driver.  DeSmuME needs DLDI to reach a host folder through Slot-1; real
# hardware uses the unpatched release ROM and its built-in SD driver.
DESMUME_ROM	:= tests/artifacts/BlockBlastDS_desmume.nds

.PHONY: desmume-rom distclean test
desmume-rom: $(ROM)
	@echo "  DLDIPATCH $(DESMUME_ROM)"
	@mkdir -p $(dir $(DESMUME_ROM))
	$(V)cp $(ROM) $(DESMUME_ROM)
	$(V)$(BLOCKSDS)/tools/dldipatch/dldipatch patch \
		$(BLOCKSDS)/sys/dldi_r4/r4tf.dldi $(DESMUME_ROM)

# Host logic tests + silent Xvfb/DeSmuME scripted checks.
test: desmume-rom
	$(V)./tests/run_tests.sh

distclean: clean
	$(V)rm -rf tests/artifacts
