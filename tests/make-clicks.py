"""Generate WAV click tracks with known tempos for testing JustCount.

Usage:  python tests/make-clicks.py [output-dir]     (default: tests/clicks)

Each file is named after what JustCount should report: the tempo of each
section, and the number of measures where that's known.
"""
import math
import os
import random
import struct
import sys


def click(rate, freq, decay_ms, level):
    """A sine burst with a fast attack and exponential decay."""
    n = int(rate * decay_ms * 6 / 1000)
    attack = max(1, int(rate * 0.0005))
    return [level * min(1.0, i / attack) * math.exp(-i / (rate * decay_ms / 1000))
            * math.sin(2 * math.pi * freq * i / rate) for i in range(n)]


def track(rate, sections, *, start=0.0, accent=0, accent_by="level", ring_ms=8,
          noise=0.0, skip=(), jitter_ms=0.0, tail=1.0):
    """Render clicks. sections is a list of (bpm, beats). With accent=N, every
    Nth beat is a downbeat: louder (accent_by="level") or higher ("pitch")."""
    times, t = [], start
    for bpm, beats in sections:
        for _ in range(beats):
            times.append(t)
            t += 60.0 / bpm
    total = int(rate * (t + tail))
    buf = [0.0] * total
    rng = random.Random(1)
    for beat, when in enumerate(times):
        if beat in skip:
            continue
        down = accent and beat % accent == 0
        freq = 1500 if down and accent_by == "pitch" else 1000
        level = 0.9 if down and accent_by == "level" else 0.45
        pos = round((when + rng.gauss(0, jitter_ms / 1000)) * rate)
        for i, v in enumerate(click(rate, freq, ring_ms, level)):
            if 0 <= pos + i < total:
                buf[pos + i] += v
    return [v + noise * rng.uniform(-1, 1) for v in buf]


def write_wav(path, samples, rate, *, bits=16, channels=1, is_float=False):
    frames = bytearray()
    for v in samples:
        v = max(-1.0, min(1.0, v))
        if is_float:
            one = struct.pack("<f", v)
        elif bits == 8:
            one = struct.pack("<B", int(round(v * 127)) + 128)
        elif bits == 16:
            one = struct.pack("<h", int(round(v * 32767)))
        elif bits == 24:
            one = struct.pack("<i", int(round(v * 8388607)))[:3]
        else:
            one = struct.pack("<i", int(round(v * 2147483647)))
        frames += one * channels
    width = 4 if is_float else bits // 8
    fmt = struct.pack("<HHIIHH", 3 if is_float else 1, channels, rate,
                      rate * channels * width, channels * width, 32 if is_float else bits)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt
    body += b"data" + struct.pack("<I", len(frames)) + frames
    if len(frames) & 1:
        body += b"\0"
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", len(body)) + body)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "clicks")
    os.makedirs(out, exist_ok=True)
    cases = [
        # name, rate, sections, track options, format options
        ("120 x5 - 16-bit mono 44.1k.wav", 44100, [(120, 20)], {}, {}),
        ("60 x3 - slow.wav", 44100, [(60, 12)], {}, {}),
        ("93.33 x4 - 24-bit stereo 48k.wav", 48000, [(93.33, 16)], {}, {"bits": 24, "channels": 2}),
        ("140 x4 - float.wav", 48000, [(140, 16)], {}, {"is_float": True}),
        ("128 x6 - accented 4-4.wav", 44100, [(128, 24)], {"accent": 4}, {}),
        ("90 x8 - accented 3-4.wav", 44100, [(90, 24)], {"accent": 3}, {}),
        ("150 x4 - pitch accent 6-8.wav", 44100, [(150, 24)], {"accent": 6, "accent_by": "pitch"}, {}),
        ("100 x4 - starts late.wav", 44100, [(100, 16)], {"start": 1.37}, {}),
        ("180 x6 - ringing click.wav", 44100, [(180, 24)], {"ring_ms": 40}, {}),
        ("110 x4 - noisy.wav", 44100, [(110, 16)], {"noise": 0.03}, {}),
        ("90 x4 - missing clicks.wav", 44100, [(90, 16)], {"skip": (3, 7, 8)}, {}),
        ("250 x6 - fast 8-bit 22k.wav", 22050, [(250, 24)], {}, {"bits": 8}),
        ("117.5 x4 - 32-bit 96k.wav", 96000, [(117.5, 16)], {}, {"bits": 32}),
        ("120 x4 - human jitter 6ms.wav", 44100, [(120, 16)], {"jitter_ms": 6}, {}),
        ("100 x4 then 130 x4 - accented.wav", 44100, [(100, 16), (130, 16)], {"accent": 4}, {}),
        ("80 x2 then 120 x4 then 96 x2.wav", 44100, [(80, 8), (120, 16), (96, 8)], {}, {}),
        ("3 clicks - low confidence.wav", 44100, [(120, 3)], {}, {}),
    ]
    for name, rate, sections, opts, fmt in cases:
        write_wav(os.path.join(out, name), track(rate, sections, **opts), rate, **fmt)
        print("wrote", name)
    # Files that should be rejected.
    write_wav(os.path.join(out, "error - silence.wav"), [0.0] * 44100, 44100)
    write_wav(os.path.join(out, "error - one click.wav"), track(44100, [(30, 1)]), 44100)
    with open(os.path.join(out, "error - not a wav.wav"), "w") as f:
        f.write("hello")


if __name__ == "__main__":
    main()
