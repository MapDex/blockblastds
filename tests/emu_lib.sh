#!/bin/bash
# Shared helpers for silent automated DeSmuME runs under Xvfb.
# Source this file from test scripts:  . "$(dirname "$0")/emu_lib.sh"

export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export ALSOFT_DRIVERS=null

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ART_DIR="${ART_DIR:-$PROJECT_DIR/tests/artifacts}"
# DeSmuME needs the R4-DLDI-patched copy (built by `make desmume-rom`).
ROM="${ROM:-$ART_DIR/BlockBlastDS_desmume.nds}"
SDL_DIR="${SDL_DIR:-/tmp/bb_sd_test}"
EMU_LOG="${EMU_LOG:-$ART_DIR/desmume.log}"
WIN_X=0
WIN_Y=0
EMU_PID=""
XVFB_PID=""
EMU_WID=""

ensure_art() { mkdir -p "$ART_DIR"; }

start_emu() {
    ensure_art
    pkill -x desmume-cli 2>/dev/null || true
    pkill -x Xvfb 2>/dev/null || true
    sleep 0.4
    Xvfb :99 -screen 0 1100x950x24 >"$ART_DIR/xvfb.log" 2>&1 &
    XVFB_PID=$!
    sleep 0.8
    mkdir -p "$SDL_DIR"
    ( cd /tmp && exec desmume-cli --scale 2 --nojoy --slot1 R4 \
        --slot1-fat-dir "$SDL_DIR" "$ROM" ) >"$EMU_LOG" 2>&1 &
    EMU_PID=$!

    local wid="" tries=0
    while [ $tries -lt 80 ]; do
        wid=$(xdotool search --onlyvisible --name "Desmume" 2>/dev/null | head -1)
        if [ -n "$wid" ]; then break; fi
        sleep 0.1
        tries=$((tries + 1))
    done
    if [ -z "$wid" ]; then
        echo "ERROR: DeSmuME window did not appear" >&2
        tail -20 "$EMU_LOG" >&2
        return 1
    fi
    sleep 1.0
    local geom
    EMU_WID="$wid"
    geom=$(xdotool getwindowgeometry --shell "$wid")
    WIN_X=$(echo "$geom" | sed -n 's/^X=//p')
    WIN_Y=$(echo "$geom" | sed -n 's/^Y=//p')
    # Bare Xvfb has no window manager, so give the SDL window keyboard focus
    # explicitly (XSetInputFocus) before sending any button input.
    xdotool windowfocus "$wid" 2>/dev/null || true
    echo "emulator window=$wid x=$WIN_X y=$WIN_Y"
}

stop_emu() {
    [ -n "$EMU_PID" ] && kill "$EMU_PID" 2>/dev/null || true
    [ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null || true
    wait 2>/dev/null || true
}

# Root-window coordinates for a bottom-screen pixel at 2x scale.
# DeSmuME stacks the touch screen below the top screen (384 px each at 2x).
bx() { echo $(( WIN_X + $1 * 2 )); }
by() { echo $(( WIN_Y + 384 + $1 * 2 )); }

# Click a bottom-screen coordinate (x,y in 256x192 space).
touch_click() {
    local x y
    x=$(bx "$1"); y=$(by "$2")
    xdotool mousemove "$x" "$y"
    sleep 0.08
    xdotool mousedown 1
    sleep 0.10
    xdotool mouseup 1
    sleep 0.15
}

# Drag on the touchscreen from (x1,y1) to (x2,y2), holding at the end.
touch_drag() {
    local x1 y1 x2 y2 steps=8 i x y
    x1=$(bx "$1"); y1=$(by "$2"); x2=$(bx "$3"); y2=$(by "$4")
    xdotool mousemove "$x1" "$y1"
    sleep 0.08
    xdotool mousedown 1
    sleep 0.10
    for i in $(seq 1 $steps); do
        x=$(( x1 + (x2 - x1) * i / steps ))
        y=$(( y1 + (y2 - y1) * i / steps ))
        xdotool mousemove "$x" "$y"
        sleep 0.03
    done
    sleep 0.35
    xdotool mouseup 1
    sleep 0.20
}

shot() {
    # shot name -> artifacts/name.png (full root window capture)
    import -window root "$ART_DIR/$1.png" 2>/dev/null
}

shot_emu() {
    # shot_emu name -> crops the emulator's 512x768 window area
    import -window root "$ART_DIR/.root_tmp.png" 2>/dev/null
    python3 - "$ART_DIR/.root_tmp.png" "$ART_DIR/$1.png" "$WIN_X" "$WIN_Y" <<'PY'
import sys
from PIL import Image
src, dst, x, y = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
im = Image.open(src)
im.crop((x, y, x + 512, y + 768)).save(dst)
PY
    rm -f "$ART_DIR/.root_tmp.png"
}

# Press and release a key (xdotool key name, e.g. Return, x, z, Left).
tap_key() {
    xdotool key --delay 80 "$1"
    sleep 0.15
}

hold_key() {
    xdotool keydown "$1"
    sleep "$2"
    xdotool keyup "$1"
    sleep 0.10
}
