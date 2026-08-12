#!/usr/bin/env python3
"""Measure the alias floor of one output channel, and compare two renderers.

This exists because tools/pitchtest.py measures the wrong thing for this
particular question. It collapses stereo to mono before the FFT, and a mono
downmix of two channels whose 16-bit quantisation errors are independent reads
about 2 dB cleaner than either channel on its own -- the errors average down by
root two. Whether they *are* independent is a property of the pan law, not of
the synth: once the pan table was centred so CC10 64 gives gain_l == gain_r,
un-panned notes produce bit-identical channels, the averaging stops, and every
case in pitchtest appeared to lose 2 dB that it had not lost.

Reading one channel removes the downmix from the measurement. Use this, not
pitchtest, when the question is "did the oscillator get dirtier".

    tools/aliastest.py build/render                  # absolute figures
    tools/aliastest.py build/render old/render       # A/B, with deltas

Reuses pitchtest's case list, MIDI generator and analyser, so the two agree on
what a case is and on how alias is defined.
"""

import os
import struct
import subprocess
import sys
import tempfile

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pitchtest as pt        # noqa: E402

# A regression larger than this is worth looking at.
#
# 1.5 rather than something tighter because of one known, accepted case:
# "Square Lead A6" sits 1.3 dB above where a uniform-1024 mipmap put it, which
# is what M64_WT_MIN_RATIO 16 costs. See that macro for the sweep it was chosen
# from. Every other case is within 0.2 dB and two are better. Anything past 1.5
# is new.
TOL_DB = 1.5


def read_wav_channel(path, ch=0):
    with open(path, "rb") as f:
        data = f.read()
    idx = data.index(b"data")
    n = struct.unpack("<I", data[idx + 4:idx + 8])[0]
    pcm = np.frombuffer(data[idx + 8:idx + 8 + n], dtype="<i2").astype(np.float64)
    return pcm.reshape(-1, 2)[:, ch]


def measure(render, tmp):
    """Alias floor in dB for every pitchtest case, left channel only."""
    out = []
    for program, note, name, bend in pt.CASES:
        expected = 440.0 * 2 ** ((note - 69 + bend) / 12.0)
        mid = os.path.join(tmp, "t.mid")
        wav = os.path.join(tmp, "t.wav")
        with open(mid, "wb") as f:
            f.write(pt.make_midi(program, note, bend_semitones=bend))
        subprocess.run([render, mid, wav, "-r", str(pt.SR), "-s", "4"],
                       check=True, stdout=subprocess.DEVNULL)
        _, _, alias_db = pt.analyse(read_wav_channel(wav), expected)
        out.append((name, alias_db))
    return out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2

    new = sys.argv[1]
    ref = sys.argv[2] if len(sys.argv) > 2 else None

    with tempfile.TemporaryDirectory() as tmp:
        rows = measure(new, tmp)
        base = dict(measure(ref, tmp)) if ref else None

    if base is None:
        print(f"{'case':<24} {'alias':>9}")
        print("-" * 34)
        for name, a in rows:
            print(f"{name:<24} {a:8.1f}dB")
        return 0

    print(f"{'case':<24} {'ref':>9} {'new':>9} {'delta':>8}")
    print("-" * 53)
    worst = 0.0
    for name, a in rows:
        b = base[name]
        d = a - b                     # positive means noisier
        worst = max(worst, d)
        flag = "  regressed" if d > TOL_DB else ""
        print(f"{name:<24} {b:8.1f}dB {a:8.1f}dB {d:+7.1f}{flag}")

    print()
    print(f"worst regression: {worst:+.1f} dB (tolerance {TOL_DB:g})")
    return 1 if worst > TOL_DB else 0


if __name__ == "__main__":
    sys.exit(main())
