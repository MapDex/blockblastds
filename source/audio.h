// Sound effects for Block Blast DS, played through Maxmod on the ARM7.
//
// The game has no music.  Every effect is optional at runtime: if the
// soundbank is missing, a sample fails to load, or Maxmod itself fails to
// initialise, audio_init() reports silence and every later call becomes a
// no-op.  The game never depends on audio resources to run.
#ifndef AUDIO_H
#define AUDIO_H

#include <stdbool.h>

typedef enum {
    SFX_PICK,       // lift a piece
    SFX_PLACE,      // drop a piece
    SFX_CLEAR,      // line clear (pitch rises with combo)
    SFX_INVALID,    // drop rejected
    SFX_OVER,       // game over
    SFX_BEST,       // new-best fanfare
    SFX_REFILL,     // tray refills
    SFX_TICK,       // cursor / UI tick
    SFX_START,      // game start
    SFX_COUNT
} SfxId;

void audio_init(void);
void audio_exit(void);
bool audio_ok(void);

// Quiet the audio engine while the lid is closed (cancel active effects and
// mute effect volume) and restore it when the lid opens.
void audio_suspend(void);
void audio_resume(void);

// pitchPct: 100 = normal pitch.  volPct: 100 = full effect volume.
void audio_play(SfxId id, int pitchPct, int volPct);

#endif
