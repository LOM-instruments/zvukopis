#!/usr/bin/env python3
"""Writes the speaker sweep of the firmware (src/audio.h: audioSpeakerSweep) as a WAV file.

The same samples the device sends to its speaker: one second of silence, an
exponential sine sweep, one second of silence, mono, 16-bit, 96 kHz. For
comparing with a recording of the speaker made with a measurement microphone.

    python3 scripts/make_sweep.py sweep.wav
"""
import math, struct, sys

RATE, LOW, HIGH, SECONDS, PEAK = 96000, 50, 47000, 10, 4096  # as in src/audio.h
FADE = RATE // 100

def sweep():
    octaves = math.log(HIGH / LOW)
    scale = 2 * math.pi * LOW * SECONDS / octaves
    n = SECONDS * RATE
    out = [0] * RATE
    for i in range(n):
        fade = min(1.0, min(i, n - 1 - i) / FADE)
        out.append(round(PEAK * fade * math.sin(scale * (math.exp(i / RATE * octaves / SECONDS) - 1))))
    return out + [0] * RATE

if __name__ == "__main__":
    path = sys.argv[1] if len(sys.argv) > 1 else "sweep.wav"
    samples = sweep()
    data = struct.pack("<%dh" % len(samples), *samples)
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, RATE, RATE * 2, 2, 16))
        f.write(b"data" + struct.pack("<I", len(data)) + data)
    print("%s: %d Hz to %d Hz in %d s, %.1f dBFS peak" % (path, LOW, HIGH, SECONDS, 20 * math.log10(PEAK / 32768)))
