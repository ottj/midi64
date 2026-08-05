# Cost

Every number here says how it was obtained. Where there is no measurement, it says that instead.

## Memory

| What | Bytes | Notes |
|---|---|---|
| Wavetables | 92,160 | 5 shapes x 9 octave bands x 1024 samples x int16. **Shared** by every player at a given sample rate. |
| Table build scratch | 8,192 | `static int64_t acc[1024]` in `build_table()`, init only. |
| `m64_synth_t` | ~1,400 | 32 voices x ~40 bytes, plus 128+256 entries of pitch table. |
| `m64_seq_t` | ~200 + 24/track | Track cursors, 16 channels of controller state. |
| Song image | file size | Held whole; largest in the reference corpus is 21 KB. |

The wavetables dominate and are shared, so a second simultaneous song costs about 1.6 KB plus its
file, not 94 KB.

`midi64_synth_free_tables()` returns the 90 KB, and is a no-op while any player is alive.

## Table generation

Built once per sample rate, on the first `midi64_player_init()` at that rate.

```
$ ./build/render testdata/01.mid /dev/null --reinit 8
reinit x8: first 3.10 ms, last 0.001 ms (3103x cheaper)
```

Host figures (Apple Silicon). The first init builds; every later one at the same rate takes the
cached tables. `tools/hosttest.sh` asserts the ratio stays above 50x, because this regressed once:
the cache was originally gated on `refcount > 0`, which only helps players that overlap in time.
The case that actually matters is the opposite — close song A, open song B — and that path drops
the count to zero in between, so the tables were rebuilt on every single track change. It still
worked, just 500x slower on the one path a menu uses.

Cost is dominated by additive synthesis of the lowest octave bands, which is why `MAX_HARMONICS`
is capped at 256 in `src/synth.c`. Nyquist over the 8 Hz fundamental of band 0 would otherwise
allow 1300-odd harmonics, and the difference above 256 against a 1/k rolloff is inaudible.

## Render throughput

```
$ ./build/render "testdata/01. Battle Theme MIDI.mid" /dev/null --stats --bench
 60.842s  22050 Hz  peak 27255 (83%)  voices 28/32  clipped 0  stuck 0
 render 0.044 s of CPU for 62.8 s of audio = 1412x realtime on this host

$ ./build/render "testdata/19. East Town MIDI.mid" /dev/null --stats --bench
 58.788s  22050 Hz  peak 17167 (52%)  voices 9/32  clipped 0  stuck 0
 render 0.012 s of CPU for 60.8 s of audio = 5059x realtime on this host
```

At 44100 Hz the densest song drops to 1107x, so throughput is not linear in sample rate — the
per-control-block overhead (envelope evaluation, gain ramp setup) is amortised over more samples
at the higher rate.

Cost scales with **sounding voices**, not with `MIDI64_MAX_VOICES`: an idle slot costs one
predictable branch per control block. The 5059x/1412x spread between the sparsest and densest song
is 3.6x for a 3.1x difference in peak voice count, which is about right.

## On hardware — not yet measured

**There is no VR4300 number in this document because none has been taken.**

The host figure does not translate. A 93 MHz VR4300 against a multi-GHz out-of-order core differs
by far more than the clock ratio, and the gap is not a constant: this workload is a tight
integer multiply-accumulate loop over a 92 KB table that does not fit in the VR4300's 8 KB data
cache, so its real cost is likely dominated by cache misses that simply do not exist on the host.
Scaling 1412x by any single factor would produce a confident number with nothing behind it.

**ares would not settle it either.** Its VR4300 is not cycle-accurate, so a percentage read out
of an ares run measures ares, not an N64.

### How to get the number

`midi64demo.z64` measures itself. It times `get_ticks()` around `mixer_try_play()` — the call
where `midi64_player_render()` actually runs — and prints:

```
mix cost: avg X.X%  peak Y.Y% of a 60Hz frame
```

as a percentage of `TICKS_PER_SECOND / 60`. Run it on an M64 or a flashcart, play the densest
song in the corpus (`01. Battle Theme`, 28 voices), and read it off. Anything approaching 100%
means the engine cannot keep up and audio will stutter.

Record the result here when taken, along with the console revision and whether the CPU cache was
in its default state.

### Levers if it turns out to be too expensive

In rough order of return per unit of effort and damage:

1. **Drop the sample rate.** The demo already runs at 22050. 16000 is a further 27% and is still
   above what the patch set's low-pass corners need.
2. **Raise `M64_CTRL_BLOCK`** from 32. Amortises envelope and gain-ramp setup over more samples.
   Costs timing resolution on note starts — at 64 frames, events quantise to 2.9 ms.
3. **Lower `MIDI64_MAX_VOICES`.** Only helps if songs are actually hitting the cap; the corpus
   peaks at 28. Stealing takes the quietest releasing voice first, so the damage is gradual.
4. **Drop linear interpolation** in the oscillator, reading the nearest table sample instead.
   Saves a multiply and a load per voice per sample; costs a raised noise floor, worst at low
   notes where the phase increment is small relative to the table.
5. **Move the mix to the RSP.** The inner loop is exactly the shape RSP vector units are for.
   This is a large piece of work and should not be started before the number above exists.
