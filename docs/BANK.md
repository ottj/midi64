# Instrument banks

The sampled backend plays a `.bank64`, produced offline from a SoundFont by
[`tools/mkbank.py`](../tools/mkbank.py). Everything expensive happens in the converter; the
runtime ([`src/bank.c`](../src/bank.c)) only picks a region and steps through PCM.

```sh
tools/sf2info.py soundfonts/*.sf2                  # what will this cost?
tools/mkbank.py in.sf2 -o bank.bank64 --gain 1.8   # convert
make SOUNDFONT=path/to.sf2                         # pack it into the demo ROM
```

No soundfont is committed. They are large, and several common ones are hardware ROM dumps that
are not redistributable whatever the filename suggests — see *Licensing* below.

## Choosing a font, and why it matters more than it sounds like it should

A full-GM font that is technically perfect can still be the wrong choice. The reference corpus is
RPG-style game music written for a synth-flavoured GM; against **Aspirin** (public domain, 128/128
programs) it plays correctly and level-matched and still does not sit well — the sampled
instruments are more realistic than the arrangements expect, and the result reads as a General
MIDI rendition rather than as game music. The procedural backend is not a downgrade here; it is
a different and arguably better fit for this material.

That is a judgement about repertoire, not a defect, and it is the main reason both backends exist
and can be switched at runtime.

`tools/sf2info.py` reports what actually matters before you commit to a font:

```
AWE ROM gm.sf2   (1.04 MB on disk)
  presets     129  (128/128 GM programs, drums bank: yes)
  samples     152 headers, 152 used
  -> 22050 Hz 8-bit mono: 253 KB   (152 samples)
```

Two traps it catches:

- **Programs the font does not cover.** A font with 22/128 programs will fall back to the nearest
  key region for everything else, which sounds like an instrument playing the wrong part.
- **ROM samples.** `sampleType` with bit 15 set means the audio lives in Creative AWE hardware,
  not in the file. `Heavy Drums 500K.sf2` has 139 of 165 samples like this and mostly cannot play
  standalone. mkbank drops them.

## Measured costs (22050 Hz, 8-bit mono)

| Font | Full | Trimmed to 33 programs | GM coverage |
|---|---|---|---|
| Aspirin (public domain) | 2.06 MB | 1.57 MB | 128/128 + drums |
| TimGM6mb (GPLv2) | 2.80 MB | 1.83 MB | 128/128 + drums |
| AWE ROM gm (proprietary) | 253 KB | 207 KB | 128/128 + drums |
| Silly synths ROM (proprietary) | 47 KB | 10 KB | 22/128, no drums |
| Heavy Drums 500K | 121 KB | 121 KB | 26 usable samples only |
| besttrm | 485 KB | 88 KB | 6/128, no drums |

The whole bank is read into RDRAM at load. Streaming per-voice from ROM would mean up to
`MIDI64_MAX_VOICES` concurrent PI DMAs with random access, which is far worse than spending 2 MB
of the M64's 8 MB.

## Gain

SoundFont `initialAttenuation` is often heavy — Aspirin's median region is **−25 dB** — so a bank
converted as authored lands far below the procedural synth and any A/B comparison is really a
loudness comparison. `--gain` applies a bank-wide makeup, stored in the header and applied per
voice.

Measured across the 28-song corpus:

| | median peak | max | clipped |
|---|---|---|---|
| Procedural | 59% | 89% | 0 |
| Aspirin `--gain 1.0` | 28% | 54% | 0 |
| Aspirin `--gain 1.8` | 50% | 98% | 0 |
| Aspirin `--gain 2.0` | 56% | 100% | 15 |
| Aspirin `--gain 2.4` | 67% | 100% | 348 |

1.8 is the default in the Makefile. The right value is per-font; re-measure with
`render <song> /dev/null --bank <bank> --stats`.

The gain field is **Q12**, not Q15. A `uint16` of Q15 saturates at exactly 2.0×, which silently
made `--gain 2`, `2.5`, `3` and `4` produce identical banks.

## What the converter keeps, and what it drops

Kept: key and velocity ranges, root key, coarse/fine tuning and sample pitch correction, loop
points and loop mode, the volume envelope (attack/decay/sustain/release), and initial attenuation.

Dropped, deliberately:

- **Modulators, filters, LFOs, chorus, reverb.** There is no effects bus to route them to.
- **Stereo right channels.** Collapsed to the left half. midi64 pans mono voices by CC10; keeping
  both halves doubles the bank for an effect it cannot use.
- **ROM samples**, as above.
- **Banks other than 0 and 128.** GM does not address variation banks.

Two behaviours that are corrections, not omissions:

- **Percussion never loops**, whatever the region says. A one-shot voice gets no note-off, so a
  looping region with a non-zero sustain level has nothing that will ever end it — this left 21
  voices stuck on after a single song before it was fixed.
- **Release is floored at 15 ms and capped** (`--max-release`, default 1500 ms). The spec default
  is 1 ms, which is a click rather than a release; and a 30 s tail holds a voice slot for 30 s,
  which saturates the pool and costs whole notes to stealing.

### SF2 generator defaults are not zero

The single most confusing bug in the converter. A preset zone's generators are *offsets* added to
the instrument zone's absolute value. When the instrument zone omits a generator, the base is the
**spec default**, not 0 — and `releaseVolEnv` defaults to −12000 timecents (1 ms), where 0 means
**one second**. Getting this wrong produced a median release of 3.8 s and a p90 of 30 s.
`GEN_DEFAULTS` in mkbank.py is the fix; see SoundFont 2.04 spec section 8.1.3.

## Licensing

**Check the `ICOP` field, not the filename.** `tools/sf2info.py` prints it. Of the fonts this was
developed against:

- Aspirin — `"Public Domain"`. Safe to redistribute.
- TimGM6mb — GPLv2. Redistributable under its own terms, which are not midi64's MIT.
- **AWE ROM gm** — `"Copyright (c) E-mu Systems, Inc., 1993"`. A hardware ROM dump. Not
  redistributable, despite being the smallest full-GM option by a wide margin.
- **Silly synths ROM** — `"Copyright © Creative Technology Ltd"`. Same.

A converted `.bank64` is a derivative of its source font and carries that font's licence, not
midi64's. This is why the build takes `SOUNDFONT=` as a path rather than shipping one.

## Format

Big-endian throughout, so the N64 uses the loaded image directly with no byte swapping.

```
offset  size   field
     0     8   magic "MIDI64BK"
     8     4   format version (1)
    12     4   sample rate the PCM was resampled to
    16     2   sample count
    18     2   region count
    20     1   bits per sample (8 or 16)
    21     1   reserved
    22     2   bank-wide makeup gain, Q12 (4096 = 1.0)
    24     4   regions offset
    28     4   samples offset
    32     4   PCM offset
    36     4   PCM byte count
    40    23   bank name, NUL-padded
    64  1024   index: prog_off[128], prog_cnt[128], drum_off[128], drum_cnt[128] (uint16 each)
```

Region, 20 bytes: `sample_idx u16`, `key_lo u8`, `key_hi u8`, `vel_lo u8`, `vel_hi u8`,
`root u8`, `loop u8`, `tune_cents i16`, `attack_ms u16`, `decay_ms u16`, `release_ms u16`,
`sustain i16` (Q15), `attenuation i16` (Q15).

Sample, 16 bytes: `offset u32` (frames into the pool), `length u32`, `loop_start u32`,
`loop_end u32`. A `loop_end` at or below `loop_start` means no loop.

Every offset is bounds-checked against the actual file length at load — a bank is an asset that a
bad build or a bad SD card can truncate, and it must fail at load rather than read past the image
during playback.
