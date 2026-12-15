#!/usr/bin/env python3
"""Generate the sound effects used by Block Blast DS.

Maxmod's ARM7 mixer plays the effects, so the sound design is baked here into
plain WAV files.  Nothing in this script is needed at runtime; the generated
files in data/audio/ are checked in so the ROM build is reproducible without
Python.

Run from the project root:
    python3 tools/gen_audio.py
"""
from __future__ import annotations

import math
import os
import struct
import wave

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "data", "audio")

# ---------------------------------------------------------------------------
# WAV synthesis
# ---------------------------------------------------------------------------
SFX_RATE = 22050
SFX_RNG = 0x12345678


def frand() -> float:
    global SFX_RNG
    x = SFX_RNG
    x ^= (x << 13) & 0xFFFFFFFF
    x ^= x >> 17
    x ^= (x << 5) & 0xFFFFFFFF
    SFX_RNG = x & 0xFFFFFFFF
    return (SFX_RNG & 0xFFFF) / 32768.0 - 1.0


def osc(wave_kind: int, phase: float) -> float:
    p = phase - math.floor(phase)
    if wave_kind == 0:      # sine
        return math.sin(p * 2.0 * math.pi)
    if wave_kind == 1:      # triangle
        return p * 4.0 - 1.0 if p < 0.5 else 3.0 - p * 4.0
    if wave_kind == 2:      # square (25% duty)
        return 1.0 if p < 0.25 else -1.0
    return frand()          # noise


WAV_SINE, WAV_TRI, WAV_SQUARE, WAV_NOISE = range(4)


def note(buf, rate, t_start, dur, f0, f1, wave_kind, vol, vibrato=0.0) -> None:
    """Add a wrapped additive note to a PCM buffer."""
    total = len(buf)
    start = int(t_start * rate)
    length = int(dur * rate)
    if length < 8:
        return
    phase = 0.0
    attack = min(int(0.008 * rate), length // 3)
    release = min(int(0.02 * rate), length // 3)
    for i in range(length):
        k = i / length
        f = f0 + (f1 - f0) * k
        if vibrato > 0.0:
            f *= 1.0 + 0.006 * vibrato * math.sin(2.0 * math.pi * 5.5 * (i / rate))
        phase += f / rate
        env = math.exp(-2.6 * k)
        if i < attack:
            env *= i / attack
        if length - i < release:
            env *= (length - i) / release
        buf[(start + i) % total] += osc(wave_kind, phase) * vol * env


def mfreq(midi: int) -> float:
    return 440.0 * (2.0 ** ((midi - 69) / 12.0))


def bake_wav(buf, target: float, path: str) -> None:
    peak = 0.0001
    for i in range(len(buf)):
        buf[i] = buf[i] / (1.0 + 0.6 * abs(buf[i]))
        peak = max(peak, abs(buf[i]))
    gain = target * 32767.0 / peak
    samples = bytearray()
    for v in buf:
        iv = max(-32768, min(32767, int(round(v * gain))))
        samples += struct.pack("<h", iv)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SFX_RATE)
        w.writeframes(bytes(samples))


def render_sfx(fn, seconds: float, target: float, name: str) -> None:
    buf = [0.0] * int(seconds * SFX_RATE)
    fn(buf)
    bake_wav(buf, target, os.path.join(OUT_DIR, name))


def gen_pick(b):
    note(b, SFX_RATE, 0, 0.05, 660, 990, WAV_SINE, 0.6)


def gen_place(b):
    note(b, SFX_RATE, 0, 0.09, 190, 150, WAV_SINE, 0.9)
    note(b, SFX_RATE, 0, 0.014, 0, 0, WAV_NOISE, 0.35)


def gen_clear(b):
    t = 0.0
    for midi in (72, 76, 79, 84):
        note(b, SFX_RATE, t, 0.16, mfreq(midi), mfreq(midi), WAV_TRI, 0.55)
        note(b, SFX_RATE, t, 0.16, mfreq(midi) * 2, mfreq(midi) * 2, WAV_SINE, 0.18)
        t += 0.045
    note(b, SFX_RATE, 0.0, 0.3, 0, 0, WAV_NOISE, 0.05)


def gen_invalid(b):
    note(b, SFX_RATE, 0, 0.1, 120, 85, WAV_SQUARE, 0.5)


def gen_over(b):
    note(b, SFX_RATE, 0.00, 0.28, mfreq(69), mfreq(69), WAV_TRI, 0.5, 1)
    note(b, SFX_RATE, 0.22, 0.28, mfreq(65), mfreq(65), WAV_TRI, 0.5, 1)
    note(b, SFX_RATE, 0.44, 0.45, mfreq(60), mfreq(57), WAV_TRI, 0.55, 2)


def gen_best(b):
    t = 0.0
    for midi in (72, 79, 84, 88):
        note(b, SFX_RATE, t, 0.22, mfreq(midi), mfreq(midi), WAV_TRI, 0.6)
        t += 0.09


def gen_refill(b):
    note(b, SFX_RATE, 0, 0.16, 300, 640, WAV_SINE, 0.35)
    note(b, SFX_RATE, 0, 0.14, 0, 0, WAV_NOISE, 0.12)


def gen_tick(b):
    note(b, SFX_RATE, 0, 0.022, 1250, 1250, WAV_SINE, 0.4)


def gen_start(b):
    t = 0.0
    for midi in (60, 64, 67, 72):
        note(b, SFX_RATE, t, 0.18, mfreq(midi), mfreq(midi), WAV_TRI, 0.55)
        t += 0.07


def main() -> None:
    os.makedirs(OUT_DIR, exist_ok=True)
    global SFX_RNG
    specs = [
        ("pick.wav", gen_pick, 0.06, 0.50),
        ("place.wav", gen_place, 0.12, 0.60),
        ("clear.wav", gen_clear, 0.45, 0.62),
        ("invalid.wav", gen_invalid, 0.12, 0.40),
        ("over.wav", gen_over, 1.00, 0.55),
        ("best.wav", gen_best, 0.60, 0.60),
        ("refill.wav", gen_refill, 0.20, 0.45),
        ("tick.wav", gen_tick, 0.03, 0.35),
        ("start.wav", gen_start, 0.50, 0.55),
    ]
    for name, fn, secs, target in specs:
        SFX_RNG = 0x12345678
        render_sfx(fn, secs, target, name)
        print("wrote", os.path.join("data", "audio", name))


if __name__ == "__main__":
    main()
