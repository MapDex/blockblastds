#!/bin/bash
# Block Blast DS - local silent test suite.
#
#   tests/run_tests.sh
#
# 1. Builds and runs the portable rules/fuzz/save tests on the host.
# 2. Runs scripted DeSmuME sessions under Xvfb (no visible window, no audio
#    device) to check boot, touch placement, pause/resume, restart and audio.
#
# Requirements (Ubuntu): gcc, desmume-cli, Xvfb, xdotool, ImageMagick import,
# python3 with Pillow.  The emulator test expects the R4 DLDI test ROM built by
# `make desmume-rom`.
set -u
PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT_DIR" || exit 1
ART="$PROJECT_DIR/tests/artifacts"
mkdir -p "$ART"
FAILS=0
pass() { echo "PASS: $*"; }
fail() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }

# ---------------------------------------------------------------------------
# 1. Host logic / save / fuzz tests
# ---------------------------------------------------------------------------
echo "== Host logic tests =="
if gcc -O2 -Wall -Wextra -o "$ART/logic_test" source/game.c tests/logic_test.c -Isource -lm \
        >"$ART/logic_build.log" 2>&1 && "$ART/logic_test" >"$ART/logic_test.log" 2>&1; then
    pass "portable game logic, save rotation/corruption and fuzz tests"
else
    fail "host logic tests (see tests/artifacts/logic_build.log, logic_test.log)"
    cat "$ART/logic_build.log" "$ART/logic_test.log" 2>/dev/null | tail -20
fi

# ---------------------------------------------------------------------------
# 2. Emulator visual / input tests
# ---------------------------------------------------------------------------
echo "== DeSmuME visual + input tests =="
. "$PROJECT_DIR/tests/emu_lib.sh"
# Ensure the DLDI-patched test ROM exists and is up to date.
if [ ! -f "$ROM" ]; then
    fail "missing $ROM (run: make desmume-rom)"
    exit 1
fi
rm -rf "$SDL_DIR"
start_emu >"$ART/emu_visual.log" 2>&1 || { fail "emulator failed to start"; cat "$ART/emu_visual.log"; exit 1; }
sleep 1.0
shot_emu t01_title
touch_click 128 96
sleep 0.9
shot_emu t02_play
touch_drag 48 162 128 68
sleep 0.9
shot_emu t03_placed

# Down arrow is mapped to a lid toggle by this desmume-cli build: one tap
# closes the lid (pause, save flush, backlights off, custom sleep loop) and the
# next tap opens it again.  The game does not use libnds hardware sleep, so no
# extra wake key is needed.
xdotool windowfocus "$EMU_WID" 2>/dev/null || true
xdotool mousemove "$(bx 128)" "$(by 60)"
xdotool key --delay 100 Down  # lid closed -> pause + custom sleep
sleep 1.50
shot_emu t04_asleep
xdotool key --delay 100 Down  # lid opened -> wake to pause menu
sleep 0.35
shot_emu t04_paused
touch_click 128 37          # RESUME (touch)
sleep 0.6
shot_emu t05_resumed
# Pause again (lid close + open), then hit RESTART (second button, y=71).
xdotool key --delay 100 Down
sleep 0.45
xdotool key --delay 100 Down
sleep 0.35
touch_click 128 71
sleep 0.8
shot_emu t06_restarted
# Let the idle play screen run on: only the drifting background decor should
# change (the empty board, cards and HUD are static).
sleep 2.5
shot_emu t06b_decor_moved
stop_emu

python3 - "$ART" <<'PY' >"$ART/visual_check.log" 2>&1
import sys, os
from PIL import Image
art = sys.argv[1]

def load(name):
    return Image.open(os.path.join(art, name)).convert("RGB")

def top(im): return im.crop((0, 0, 512, 384))
def bot(im): return im.crop((0, 384, 512, 768))

def bright(im, thr=180):
    c = 0
    for r, g, b in im.getdata():
        if r > thr and g > thr and b > thr:
            c += 1
    return c

def colorful(im, lo=90):
    c = 0
    for r, g, b in im.getdata():
        mx, mn = max(r, g, b), min(r, g, b)
        if mx > 120 and mx - mn > lo:
            c += 1
    return c

def lit(im, thr=330):
    # Any text colour in the launch prompt (even the dim blink phase) has a
    # channel sum well above the dark navy background gradient.
    c = 0
    for r, g, b in im.getdata():
        if r + g + b > thr:
            c += 1
    return c

def board_colorful(im):
    # Physical board pixels are at (12..156, 24..168) on the 256x192 top LCD;
    # the emulator screenshot is 2x, so map to screenshot coordinates.
    c = 0
    for y in range(24 * 2, 168 * 2):
        for x in range(12 * 2, 156 * 2):
            r, g, b = im.getpixel((x, y))
            mx, mn = max(r, g, b), min(r, g, b)
            if mx > 120 and mx - mn > 60:
                c += 1
    return c

title = load("t01_title.png")
play = load("t02_play.png")
placed = load("t03_placed.png")
asleep = load("t04_asleep.png")
paused = load("t04_paused.png")
resumed = load("t05_resumed.png")
restarted = load("t06_restarted.png")

results = []
def check(name, cond, detail=""):
    results.append((name, bool(cond), detail))
    print(("PASS" if cond else "FAIL") + ": " + name + (" (" + detail + ")" if detail else ""))

check("title screen renders bright logo/text on top",
      bright(top(title), 150) > 2500, f"bright={bright(top(title), 150)}")
check("title screen bottom shows touch prompt",
      lit(bot(title)) > 1500, f"lit={lit(bot(title))}")

# The launch bottom screen must contain only the centred TOUCH TO PLAY prompt:
# every lit pixel should sit around the vertical centre and be centred
# horizontally.
bimg = bot(title)
pts = [(x, y) for y in range(bimg.height) for x in range(bimg.width)
       if sum(bimg.getpixel((x, y))) > 330]
if pts:
    xs = [p[0] for p in pts]; ys = [p[1] for p in pts]
    bcx = (min(xs) + max(xs)) / 2; bcy = (min(ys) + max(ys)) / 2
    gap_top = min(ys); gap_bot = bimg.height - 1 - max(ys)
else:
    bcx = bcy = gap_top = gap_bot = -1
check("launch bottom prompt is centred and alone",
      pts and abs(bcx - 256) <= 12 and abs(bcy - 192) <= 16
      and gap_top > 120 and gap_bot > 120,
      f"cx={bcx:.0f} cy={bcy:.0f} top={gap_top} bottom={gap_bot}")
check("touch starts the game (tray pieces visible)",
      colorful(bot(play), 80) > 300, f"colorful tray px={colorful(bot(play), 80)}")
check("empty board before first placement",
      board_colorful(top(play)) < 150, f"board colorful px={board_colorful(top(play))}")
check("touch drag places a piece on the board",
      board_colorful(top(placed)) > 300, f"board colorful px={board_colorful(top(placed))}")
check("lid sleep blanks both screens",
      asleep.getextrema() == ((0, 0), (0, 0), (0, 0)),
      f"sleep extrema={asleep.getextrema()}")
check("pause overlay appears",
      bright(top(paused), 210) > bright(top(placed), 210) + 1200,
      f"white paused={bright(top(paused), 210)} play={bright(top(placed), 210)}")
check("resume returns to the game with the piece still there",
      board_colorful(top(resumed)) > 300 and bright(top(resumed), 210) < bright(top(paused), 210) - 800,
      f"board px={board_colorful(top(resumed))}")
check("restart clears the board",
      board_colorful(top(restarted)) < 150, f"board colorful px={board_colorful(top(restarted))}")

# Drifting decor regression: over 2.5 s of an idle play screen the exposed
# background must change (decor moves), while the board frame/cards stay put.
decor0 = top(load("t06_restarted.png"))
decor1 = top(load("t06b_decor_moved.png"))
ROUND_INSETS = [
    (0, 0, 0, 0, 0, 0, 0, 0),
    (0, 0, 0, 0, 0, 0, 0, 0),
    (1, 0, 0, 0, 0, 0, 0, 0),
    (2, 1, 0, 0, 0, 0, 0, 0),
    (3, 1, 1, 0, 0, 0, 0, 0),
    (4, 2, 1, 1, 0, 0, 0, 0),
    (4, 2, 2, 1, 1, 0, 0, 0),
    (5, 3, 2, 2, 1, 1, 0, 0),
    (6, 3, 2, 2, 2, 1, 1, 0),
]
def in_round_rect(x, y, rx, ry, rw, rh, r):
    if not (rx <= x < rx + rw and ry <= y < ry + rh):
        return False
    r = min(r, rw // 2, rh // 2)
    yy = y - ry
    inset = 0
    if yy < r:
        inset = ROUND_INSETS[r][yy]
    elif yy >= rh - r:
        inset = ROUND_INSETS[r][rh - 1 - yy]
    return rx + inset <= x < rx + rw - inset
def in_ui_occluder(px, py):
    # physical 256x192 coordinates from the 2x screenshot pixels; only the
    # actual rounded UI shapes are occluders (their corner gaps stay background)
    x, y = px // 2, py // 2
    if in_round_rect(x, y, 5, 17, 158, 158, 8):   # board frame
        return True
    for cy, ch in ((16, 48), (72, 44), (124, 48)):   # HUD cards
        if in_round_rect(x, y, 168, cy, 82, ch, 7):
            return True
    return False
p0, p1 = decor0.load(), decor1.load()
bg_changed = 0
ui_changed = 0
for y in range(decor0.height):
    for x in range(decor0.width):
        a = p0[x, y]; b = p1[x, y]
        d = abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2])
        if d > 6:
            if in_ui_occluder(x, y):
                ui_changed += 1
            else:
                bg_changed += 1
check("background decor drifts behind the idle play screen",
      bg_changed > 200, f"changed background px={bg_changed}")
check("drifting decor never redraws the board or HUD cards",
      ui_changed == 0, f"changed occluded px={ui_changed}")
failed = [n for n, ok, _ in results if not ok]
sys.exit(1 if failed else 0)
PY
if [ $? -eq 0 ]; then
    pass "visual / touch / pause / resume / restart checks"
    cat "$ART/visual_check.log"
else
    fail "visual / touch / pause / resume / restart checks"
    cat "$ART/visual_check.log"
fi

# ---------------------------------------------------------------------------
# 3. SFX / no-music regression: silent title, SFX bursts, silence afterwards
# ---------------------------------------------------------------------------
echo "== Audio regression test =="
RAW="$ART/sdl_audio.raw"
rm -f "$RAW"
export SDL_AUDIODRIVER=disk
export SDL_DISKAUDIOFILE="$RAW"
export ALSOFT_DRIVERS=null
rm -rf "$SDL_DIR"
start_emu >"$ART/emu_audio.log" 2>&1 || { fail "emulator failed to start for audio test"; exit 1; }
sleep 1.4
mark_before_click=$(( $(stat -c%s "$RAW" 2>/dev/null || echo 0) / 4 ))
touch_click 128 96            # start game (plays the start SFX)
sleep 1.2
mark_after_start=$(( $(stat -c%s "$RAW" 2>/dev/null || echo 0) / 4 ))
mark_before_drag=$mark_after_start
touch_drag 48 162 128 68      # triggers pick + place effects
mark_after_drag=$(( $(stat -c%s "$RAW" 2>/dev/null || echo 0) / 4 ))
sleep 2.2
shot_emu t07_audio_end
mark_end=$(( $(stat -c%s "$RAW" 2>/dev/null || echo 0) / 4 ))
stop_emu

python3 - "$RAW" "$mark_before_click" "$mark_after_start" "$mark_before_drag" "$mark_after_drag" "$mark_end" <<'PY' >"$ART/audio_check.log" 2>&1
import sys, array, math
raw_path = sys.argv[1]
m_before_click, m_after_start, m_before_drag, m_after_drag, end_frames = (int(x) for x in sys.argv[2:7])
rate = 44100
try:
    raw = open(raw_path, "rb").read()
except OSError:
    print("FAIL: no audio capture produced")
    sys.exit(1)
a = array.array("h")
a.frombytes(raw[: len(raw) - (len(raw) % 2)])
left = a[0::2]
n = len(left)

def seg_rms(t0, t1):
    i0 = max(0, int(t0 * rate)); i1 = min(n, int(t1 * rate))
    if i1 <= i0: return 0.0, 0.0
    s = 0; pk = 0
    for x in left[i0:i1]:
        s += x * x
        ax = abs(x)
        if ax > pk: pk = ax
    return math.sqrt(s / (i1 - i0)) / 32768.0, pk / 32768.0

dur = n / rate
results = []
def check(name, cond, detail=""):
    results.append((name, bool(cond)))
    print(("PASS" if cond else "FAIL") + ": " + name + (" (" + detail + ")" if detail else ""))

t0, t1, tbd, tad, te = (m / rate for m in
                        (m_before_click, m_after_start, m_before_drag, m_after_drag, end_frames))
# 1) Title screen must be completely silent (no music).
title_rms, title_pk = seg_rms(0.35, max(0.40, t0 - 0.05))
# 2) Start SFX burst
start_rms, start_pk = seg_rms(t0 - 0.02, min(t1, t0 + 0.9))
# 3) After the start SFX finishes there must be no continuous sound.
quiet_rms, quiet_pk = seg_rms(min(t0 + 1.0, tbd - 0.1), max(t0 + 1.05, tbd - 0.05))
# 4) Pick/place SFX burst during the drag.
sfx_rms, sfx_pk = seg_rms(tbd - 0.05, min(tad + 0.25, te))
# 5) At least 0.8 s after the drag is done: must be silent again.
tail_rms, tail_pk = seg_rms(min(tad + 0.8, te - 0.05), max(tad + 0.85, te - 0.01))
check("title screen is silent (no music)", title_rms < 0.004 and title_pk < 0.02,
      f"rms={title_rms:.4f} peak={title_pk:.3f}")
check("start SFX is audible", start_pk > 0.05, f"peak={start_pk:.3f}")
check("no continuous audio after start SFX", quiet_rms < 0.004,
      f"rms={quiet_rms:.4f} peak={quiet_pk:.3f}")
check("pick/place SFX are audible", sfx_pk > 0.05, f"peak={sfx_pk:.3f}")
check("silence after SFX (no sustained noise)", tail_rms < 0.004,
      f"rms={tail_rms:.4f} peak={tail_pk:.3f}")
print(f"captured={dur:.2f}s marks: title_end={t0:.2f} after_start={t1:.2f} drag={tbd:.2f}-{tad:.2f} end={te:.2f}")
sys.exit(1 if any(not ok for _, ok in results) else 0)
PY
if [ $? -eq 0 ]; then
    pass "audio regression checks"
    cat "$ART/audio_check.log"
else
    fail "audio regression checks"
    cat "$ART/audio_check.log"
fi
rm -f "$RAW"

# ---------------------------------------------------------------------------
# 4. Popup-setting persistence across boot
# ---------------------------------------------------------------------------
echo "== Popup setting persistence test =="
# Boot with a v3 save at the R4 root that has popups OFF (and a known best so
# we know the file was loaded), start a fresh run, then check the pause menu.
export SDL_AUDIODRIVER=dummy
export ALSOFT_DRIVERS=null
rm -rf "$SDL_DIR"
mkdir -p "$SDL_DIR"
python3 - "$SDL_DIR/blockblast_ds.sav" <<'PY'
import sys, struct, zlib
payload = struct.pack("<IIIBB2xI64s3hbbI",
                      0x42423344, 3, 1234, 0, 0, 0,
                      b"\xff" * 64, -1, -1, -1, 0, 0, 0x1234567)
data = payload + struct.pack("<I", zlib.crc32(payload) & 0xFFFFFFFF)
open(sys.argv[1], "wb").write(data)
PY
if start_emu >"$ART/emu_popup.log" 2>&1; then
    sleep 0.8
    touch_click 128 96            # start fresh run (popup pref stays from save)
    sleep 0.6
    xdotool key --delay 100 Down  # lid closed -> pause / custom sleep
    sleep 0.45
    xdotool key --delay 100 Down  # lid opened -> wake
    sleep 0.35
    shot_emu t08_paused_off
    touch_click 128 105           # POPUPS pause button (third row)
    sleep 0.5
    shot_emu t09_paused_toggled_on
    stop_emu
else
    fail "emulator failed to start for popup persistence test"
    cat "$ART/emu_popup.log"
fi
python3 - "$ART" <<'PY' >"$ART/popup_check.log" 2>&1
import sys, os
from PIL import Image
art = sys.argv[1]
def bot(im): return im.crop((0, 384, 512, 768))
def popup_label(name):
    im = Image.open(os.path.join(art, name)).convert("RGB")
    return bot(im).crop((120, 194, 360, 226))
def diff(a, b):
    pa, pb = a.load(), b.load()
    return sum(1 for y in range(a.height) for x in range(a.width)
               if pa[x, y] != pb[x, y])
on_ref = popup_label("t04_paused.png")
off = popup_label("t08_paused_off.png")
toggled = popup_label("t09_paused_toggled_on.png")
d_off = diff(off, on_ref)
d_on = diff(toggled, on_ref)
print(f"label diff vs ON: loaded-off={d_off} toggled-on={d_on}")
ok1 = d_off > 2000
ok2 = d_on <= 40
print(("PASS" if ok1 else "FAIL") + ": saved POPUPS OFF is restored after boot")
print(("PASS" if ok2 else "FAIL") + ": POPUPS pause button toggles and persists in-session")
sys.exit(0 if ok1 and ok2 else 1)
PY
if [ $? -eq 0 ]; then
    pass "popup setting persistence across boot (loaded OFF, toggled ON)"
    cat "$ART/popup_check.log"
else
    fail "popup setting persistence across boot"
    cat "$ART/popup_check.log"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "ALL TESTS PASSED"
    exit 0
else
    echo "$FAILS TEST GROUP(S) FAILED"
    exit 1
fi
