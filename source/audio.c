#include "audio.h"

#include <string.h>

#include <nds.h>

// The build system only generates soundbank.h when at least one file exists
// in AUDIODIRS.  Keep the game buildable and silent if those resources are
// removed: __has_include() guards both the headers and each individual asset.
#if defined(__has_include)
#  if __has_include("soundbank.h") && __has_include("soundbank_bin.h")
#    define HAVE_SOUNDBANK 1
#  endif
#endif

#ifdef HAVE_SOUNDBANK
#include <maxmod9.h>
#include "soundbank.h"
#include "soundbank_bin.h"

// mmutil names its sample IDs SFX_PICK, SFX_PLACE, ... which collide with the
// SfxId enum in audio.h.  Capture the soundbank IDs into private enum
// constants and undefine the public macros so the rest of this file can keep
// using the stable SfxId enum values for its own tables.
#ifdef SFX_PICK
enum { BB_SBID_PICK = (int)SFX_PICK };
#  define BB_HAVE_SB_PICK 1
#  undef SFX_PICK
#endif
#ifdef SFX_PLACE
enum { BB_SBID_PLACE = (int)SFX_PLACE };
#  define BB_HAVE_SB_PLACE 1
#  undef SFX_PLACE
#endif
#ifdef SFX_CLEAR
enum { BB_SBID_CLEAR = (int)SFX_CLEAR };
#  define BB_HAVE_SB_CLEAR 1
#  undef SFX_CLEAR
#endif
#ifdef SFX_INVALID
enum { BB_SBID_INVALID = (int)SFX_INVALID };
#  define BB_HAVE_SB_INVALID 1
#  undef SFX_INVALID
#endif
#ifdef SFX_OVER
enum { BB_SBID_OVER = (int)SFX_OVER };
#  define BB_HAVE_SB_OVER 1
#  undef SFX_OVER
#endif
#ifdef SFX_BEST
enum { BB_SBID_BEST = (int)SFX_BEST };
#  define BB_HAVE_SB_BEST 1
#  undef SFX_BEST
#endif
#ifdef SFX_REFILL
enum { BB_SBID_REFILL = (int)SFX_REFILL };
#  define BB_HAVE_SB_REFILL 1
#  undef SFX_REFILL
#endif
#ifdef SFX_TICK
enum { BB_SBID_TICK = (int)SFX_TICK };
#  define BB_HAVE_SB_TICK 1
#  undef SFX_TICK
#endif
#ifdef SFX_START
enum { BB_SBID_START = (int)SFX_START };
#  define BB_HAVE_SB_START 1
#  undef SFX_START
#endif
#endif

static bool s_ok;
static bool s_suspended;
#ifdef HAVE_SOUNDBANK
static bool s_sfxAvail[SFX_COUNT];
static mm_word s_sfxId[SFX_COUNT];
#endif

static void try_load_sfx(SfxId slot, int soundId)
{
#ifdef HAVE_SOUNDBANK
    // A missing sample in the soundbank is not fatal; it is simply skipped.
    if (mmLoadEffect((mm_word)soundId) == 0) {
        s_sfxAvail[slot] = true;
        s_sfxId[slot] = (mm_word)soundId;
    }
#else
    (void)slot;
    (void)soundId;
#endif
}

void audio_init(void)
{
    s_ok = false;
    s_suspended = false;

#ifdef HAVE_SOUNDBANK
    memset(s_sfxAvail, 0, sizeof(s_sfxAvail));
    memset(s_sfxId, 0, sizeof(s_sfxId));

    soundEnable();

    if (!mmInitDefaultMem((mm_addr)soundbank_bin))
        return;

    bool any = false;

#ifdef BB_HAVE_SB_PICK
    try_load_sfx(SFX_PICK, BB_SBID_PICK);
#endif
#ifdef BB_HAVE_SB_PLACE
    try_load_sfx(SFX_PLACE, BB_SBID_PLACE);
#endif
#ifdef BB_HAVE_SB_CLEAR
    try_load_sfx(SFX_CLEAR, BB_SBID_CLEAR);
#endif
#ifdef BB_HAVE_SB_INVALID
    try_load_sfx(SFX_INVALID, BB_SBID_INVALID);
#endif
#ifdef BB_HAVE_SB_OVER
    try_load_sfx(SFX_OVER, BB_SBID_OVER);
#endif
#ifdef BB_HAVE_SB_BEST
    try_load_sfx(SFX_BEST, BB_SBID_BEST);
#endif
#ifdef BB_HAVE_SB_REFILL
    try_load_sfx(SFX_REFILL, BB_SBID_REFILL);
#endif
#ifdef BB_HAVE_SB_TICK
    try_load_sfx(SFX_TICK, BB_SBID_TICK);
#endif
#ifdef BB_HAVE_SB_START
    try_load_sfx(SFX_START, BB_SBID_START);
#endif

    for (int i = 0; i < SFX_COUNT; i++) {
        if (s_sfxAvail[i])
            any = true;
    }

    s_ok = any;
    if (!s_ok)
        soundDisable();
#endif
}

void audio_exit(void)
{
#ifdef HAVE_SOUNDBANK
    if (s_ok) {
        // Only unload samples known to be present so the ARM7 traffic stays
        // tidy even if an asset was missing at build time.
        for (int i = 0; i < SFX_COUNT; i++) {
            if (s_sfxAvail[i])
                mmUnloadEffect(s_sfxId[i]);
        }
        soundDisable();
    }
#endif
    s_ok = false;
}

bool audio_ok(void)
{
    return s_ok;
}

void audio_suspend(void)
{
#ifdef HAVE_SOUNDBANK
    if (!s_ok || s_suspended)
        return;
    s_suspended = true;
    // Stop any in-flight effects and mute the Maxmod effect mixer.  No music
    // is played by this game, so this makes sleep completely silent.
    mmEffectCancelAll();
    mmSetEffectsVolume(0);
#endif
}

void audio_resume(void)
{
#ifdef HAVE_SOUNDBANK
    if (!s_ok || !s_suspended)
        return;
    mmSetEffectsVolume(1024);
    s_suspended = false;
#endif
}

void audio_play(SfxId id, int pitchPct, int volPct)
{
#ifdef HAVE_SOUNDBANK
    if (!s_ok || s_suspended || id < 0 || id >= SFX_COUNT || !s_sfxAvail[id])
        return;
    if (pitchPct < 25) pitchPct = 25;
    if (pitchPct > 400) pitchPct = 400;
    if (volPct < 0) volPct = 0;
    if (volPct > 150) volPct = 150;

    mm_sound_effect snd;
    memset(&snd, 0, sizeof(snd));
    snd.id = (mm_hword)s_sfxId[id];
    snd.rate = (mm_hword)((pitchPct * 1024) / 100);
    snd.handle = MM_SFXHAND_INVALID;
    snd.volume = (mm_byte)((volPct * 255) / 100);
    snd.panning = 128;
    snd.sample = NULL;
    mmEffectEx(&snd);
#else
    (void)id;
    (void)pitchPct;
    (void)volPct;
#endif
}
