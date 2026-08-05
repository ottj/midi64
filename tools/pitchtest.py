#!/usr/bin/env python3
"""Verify that midi64 plays notes at the frequencies it claims to.

Synthesises a one-note MIDI file per test case, renders it with tools/render,
and measures the fundamental with an FFT. Pitch errors under a few cents are
inaudible; anything above that means the pitch tables or the phase accumulator
are wrong, which is the kind of bug that sounds "fine but somehow off".

Also reports the ratio of energy above the note's own harmonic series to energy
inside it, which is a direct measure of aliasing: a naive (non-band-limited)
oscillator scores badly here at high notes and fine at low ones.

    tools/pitchtest.py path/to/render
    tools/pitchtest.py path/to/render --mutate   # prove the test can fail
"""

import struct
import subprocess
import sys
import tempfile
import os
import numpy as np

SR = 44100          # high rate so aliasing has somewhere to show up
CENTS_TOL = 5.0     # 5 cents; a semitone is 100


def vlq(n):
    out = bytearray([n & 0x7F])
    n >>= 7
    while n:
        out.insert(0, (n & 0x7F) | 0x80)
        n >>= 7
    return bytes(out)


def make_midi(program, note, ppqn=96, beats=8, detune_hack=0, bend_semitones=0.0):
    """One note, held for `beats` quarter notes, on a single track.

    detune_hack shifts the written note number without shifting the expected
    frequency, so --mutate can prove the FFT check actually rejects a bad pitch.

    bend_semitones emits a pitch-bend before the note. This exists because its
    absence hid a real bug for the whole life of the project: the sub-semitone
    ratio table overflowed and every entry but the first was garbage, so any
    bent note played at 1/4369 of its frequency. Unbent notes always index entry
    0, so a test suite of unbent notes reported 10/10 while pitch bend was
    completely broken. Bend range defaults to 2 semitones per GM.
    """
    trk = bytearray()
    trk += vlq(0) + bytes([0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20])   # 500000 us/qn
    trk += vlq(0) + bytes([0xC0, program])
    if bend_semitones:
        v = int(round(8192 + bend_semitones / 2.0 * 8192))
        v = max(0, min(16383, v))
        trk += vlq(0) + bytes([0xE0, v & 0x7F, (v >> 7) & 0x7F])
    trk += vlq(0) + bytes([0x90, (note + detune_hack) & 0x7F, 100])
    trk += vlq(ppqn * beats) + bytes([0x80, (note + detune_hack) & 0x7F, 0])
    trk += vlq(0) + bytes([0xFF, 0x2F, 0x00])

    hdr = b"MThd" + struct.pack(">IHHH", 6, 1, 1, ppqn)
    return hdr + b"MTrk" + struct.pack(">I", len(trk)) + bytes(trk)


def read_wav_mono(path):
    with open(path, "rb") as f:
        data = f.read()
    idx = data.index(b"data")
    n = struct.unpack("<I", data[idx + 4:idx + 8])[0]
    pcm = np.frombuffer(data[idx + 8:idx + 8 + n], dtype="<i2").astype(np.float64)
    return pcm.reshape(-1, 2).mean(axis=1)   # collapse to mono


def analyse(mono, expected_hz):
    # Take a window from the sustained middle of the note, away from the attack
    # transient and the release, so the FFT sees a steady tone.
    start = len(mono) // 4
    seg = mono[start:start + 32768]
    if len(seg) < 32768:
        seg = np.pad(seg, (0, 32768 - len(seg)))
    win = seg * np.hanning(len(seg))
    spec = np.abs(np.fft.rfft(win))
    freqs = np.fft.rfftfreq(len(win), 1.0 / SR)

    # Fundamental: strongest bin below 1.5x expected, parabolically interpolated
    # so resolution is not limited to the 1.35 Hz bin spacing.
    hi = np.searchsorted(freqs, expected_hz * 1.5)
    lo = np.searchsorted(freqs, max(expected_hz * 0.5, 20))
    k = lo + int(np.argmax(spec[lo:hi]))
    if 0 < k < len(spec) - 1:
        a, b, c = spec[k - 1], spec[k], spec[k + 1]
        denom = a - 2 * b + c
        delta = 0.5 * (a - c) / denom if denom else 0.0
    else:
        delta = 0.0
    f0 = (k + delta) * SR / len(win)

    cents = 1200 * np.log2(f0 / expected_hz) if f0 > 0 else float("inf")

    # Aliasing: energy in bins that are not near any harmonic of f0.
    harmonic_mask = np.zeros(len(freqs), dtype=bool)
    h = 1
    while f0 * h < SR / 2:
        centre = f0 * h
        harmonic_mask |= np.abs(freqs - centre) < max(8.0, centre * 0.01)
        h += 1
    audible = freqs > 40
    in_h = spec[harmonic_mask & audible].sum()
    out_h = spec[~harmonic_mask & audible].sum()
    alias_db = 20 * np.log10(out_h / in_h) if in_h > 0 else 0.0

    return f0, cents, alias_db


CASES = [
    # program, note, name, bend in semitones
    (80, 21,  "Square Lead A0",      0.0),
    (80, 45,  "Square Lead A2",      0.0),
    (80, 69,  "Square Lead A4",      0.0),
    (80, 93,  "Square Lead A6",      0.0),
    (81, 69,  "Saw Lead A4",         0.0),
    (81, 96,  "Saw Lead C7",         0.0),
    (73, 69,  "Flute A4",            0.0),
    (48, 60,  "Strings C4",          0.0),
    (33, 28,  "Bass E1",             0.0),
    (80, 108, "Square Lead C8",      0.0),
    # Bent notes exercise the sub-semitone ratio table, which unbent notes
    # never touch. Fractional bends are the point: +2.0 lands back on an exact
    # semitone and would pass even with the table broken.
    (80, 69,  "Square A4 bend +2",   2.0),
    (80, 69,  "Square A4 bend -2",  -2.0),
    (80, 69,  "Square A4 bend +0.5", 0.5),
    (80, 69,  "Square A4 bend -1.5",-1.5),
    (81, 60,  "Saw C4 bend +1.25",   1.25),
    (48, 72,  "Strings C5 bend -0.75", -0.75),
]


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    render = sys.argv[1]
    mutate = "--mutate" in sys.argv

    tmp = tempfile.mkdtemp()
    failures = 0

    print(f"{'case':<22} {'expected':>9} {'measured':>9} {'err':>8}  {'alias':>8}")
    print("-" * 62)

    for program, note, name, bend in CASES:
        expected = 440.0 * 2 ** ((note - 69 + bend) / 12.0)
        mid = os.path.join(tmp, "t.mid")
        wav = os.path.join(tmp, "t.wav")
        # --mutate writes a note one semitone off while still expecting the
        # original frequency. If the check is real, every case must go red.
        with open(mid, "wb") as f:
            f.write(make_midi(program, note, detune_hack=1 if mutate else 0,
                              bend_semitones=bend))

        subprocess.run([render, mid, wav, "-r", str(SR), "-s", "4"],
                       check=True, stdout=subprocess.DEVNULL)
        f0, cents, alias_db = analyse(read_wav_mono(wav), expected)

        bad = abs(cents) > CENTS_TOL
        failures += bad
        print(f"{name:<22} {expected:9.2f} {f0:9.2f} {cents:+7.2f}c "
              f"{alias_db:7.1f}dB  {'FAIL' if bad else 'ok'}")

    print()
    if mutate:
        if failures == len(CASES):
            print(f"MUTATE: all {failures}/{len(CASES)} cases went red, "
                  f"the check can fail.")
            return 0
        print(f"MUTATE: only {failures}/{len(CASES)} went red -- "
              f"this test does NOT reliably detect a wrong pitch.")
        return 1

    print(f"{len(CASES) - failures}/{len(CASES)} within {CENTS_TOL:g} cents")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
