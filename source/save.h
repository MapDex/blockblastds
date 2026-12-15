// Persistent save-file access for Block Blast DS.
//
// Uses the FAT filesystem initialised by libnds' fatInitDefault():
//   * SD card ("sd:/") when available,
//   * the flashcard's DLDI filesystem ("fat:/") otherwise.
// If the preferred directory can't be created, it falls back to the folder
// containing the ROM and finally to the root of the default drive.  All actual
// serialisation, CRC checking and .bak rotation lives in the portable game.c.
#ifndef SAVE_H
#define SAVE_H

#include <stdbool.h>
#include "game.h"

// Initialise FAT and locate the save file.  Calls game_load() on the first
// readable candidate.  Returns true when saved data was loaded.
bool save_init(Game *g);

// True if at least one candidate path is usable (not a guarantee that the SD
// card won't disappear later; save_write() reports that per call).
bool save_available(void);

// Write the current state, trying the remaining fallback paths on failure.
bool save_write(const Game *g);

// Last path used (for diagnostics and test logs).
const char *save_path(void);

#endif
