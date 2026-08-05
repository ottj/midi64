# Cost

Every number here says how it was obtained. Where there is no measurement, it says that instead.

## Memory

| What | Bytes | Notes |
|---|---|---|
| Wavetables | 71,680 | 5 shapes x 7 octave bands x 1024 samples x int16. **Shared** by every player at a given sample rate. |
| Table build scratch | 8,192 | `static int64_t acc[1024]` in `build_table()`, init only. |
| `m64_synth_t` | ~1,400 | 32 voices x ~40 bytes, plus 128+256 entries of pitch table. |
| `m64_seq_t` | ~200 + 24/track | Track cursors, 16 channels of controller state. |
| Song image | file size | Held whole; largest in the reference corpus is 21 KB. |

The wavetables dominate and are shared, so a second simultaneous song costs about 1.6 KB plus its
file, not 73 KB.

`midi64_synth_free_tables()` returns the 70 KB, and is a no-op while any player is alive.
`midi64_synth_prepare()` builds them up front so the cost does not land on the first note.

## Table generation

Built once per sample rate, on the first `midi64_player_init()` at that rate.

```
$ ./build/render testdata/01.mid /dev/null --reinit 8
reinit x8: first 0.50 ms, repeats avg 0.0007 ms (696x cheaper)
```

Host figures (Apple Silicon). The first init builds; every later one at the same rate takes the
cached tables. The repeats are timed as an aggregate rather than individually: once the cache got
fast enough a single repeat cost under 0.5 us, which rounded to zero and made the ratio divide by
zero, so the check failed because the thing it measures had become too fast to measure.

`tools/hosttest.sh` asserts the ratio stays above 50x, because this regressed once:
the cache was originally gated on `refcount > 0`, which only helps players that overlap in time.
The case that actually matters is the opposite — close song A, open song B — and that path drops
the count to zero in between, so the tables were rebuilt on every single track change. It still
worked, just 500x slower on the one path a menu uses.

Cost is dominated by additive synthesis of the lowest octave bands, which is why the mipmap starts
at `M64_WT_BASE_NOTE` (24) rather than note 0, and why `MAX_HARMONICS` caps at 256. See "The 3.1
second table build" below for what those two limits are worth in measured time.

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

## In ares — measured

Read off `midi64demo.z64` running in ares v148 (paraLLEl-RDP), 22050 Hz, 28-song corpus:

| | |
|---|---|
| Share of wall clock spent in `mixer_try_play()` | **20–30% typical**, 10% sparsest song, 50–60% densest |
| Table build at boot | **614 ms** (was 3.1 s before the optimisation below) |
| Audio quality | clean; no stutter reported at any of the above |

### The 3.1 second table build

`midi64_synth_prepare()` took **3.1 seconds** in ares. That was not the algorithm being
inherently expensive, it was a mistake: `build_table()` called `sin_q30()` in its inner loop,
which is roughly 2.4 million evaluations of a five-multiply polynomial.

It never needed to. The phase step for harmonic k is `(2^32 / M64_WT_LEN) * k`, which for a
power-of-two table is exactly `2^22 * k` — so every phase the loop visits is a multiple of 2^22
and the sine argument only ever takes `M64_WT_LEN` distinct values. Precomputing one period of
sine and indexing it is not an approximation of the polynomial, it is the identical result, and
it drops the polynomial count from 2.4 million to 1024.

Two changes, measured on host over 12 runs (median):

| | Build cost | Table memory |
|---|---|---|
| Original | 3.10 ms | 92,160 B |
| Sine lookup instead of per-sample polynomial | 1.35 ms | 92,160 B |
| Mipmap starting at note 24 instead of note 0 | **0.64 ms** | **71,680 B** |

The second change came from measuring the corpus rather than assuming: its melodic range is
notes **24..102**, and octave bands 0 and 1 (notes 0..23) were never touched by a single note in
28 songs. Those two bands were both pinned at the 256-harmonic cap and together accounted for 59%
of the entire build. Notes below 24 now read level 0, which is band-limited for note 35 — more
band-limited than they need, so duller and never aliased, which is the safe direction to err. A
32 Hz fundamental barely reads as pitch anyway.

Verified no quality was traded for it: `tools/pitchtest.py` reports the same 10/10 within 5 cents
and a **bit-identical alias floor** across all ten cases, including A0 (note 21), which is one of
the notes that changed which table it reads. Fewer harmonics cannot cause aliasing; it can only
dull the tone, which that metric correctly does not flag.

Re-measured in ares: **3.1 s -> 614 ms**, a 5.05x improvement against 4.8x predicted from the
host. The two agreeing that closely is a little lucky — the host's relative cost for 64-bit
multiplies is nothing like a VR4300's — but it does suggest this workload is dominated by the
same thing on both.

614 ms is still not free. If it needs to go away entirely, the tables are a pure function of
(shape, level, sample rate) and could be generated by a host tool and baked into the ROM as 71,680
bytes of data, trading ROM space for a zero-cost init. That has not been done.

Two caveats that matter before anyone plans against these:

**This is an ares number, not an N64 number.** ares' VR4300 is not cycle-accurate. The figure is
good evidence that the engine runs and roughly how it scales with voice count; it is not what an
M64 will do.

**An earlier revision of the demo reported 9–60% for the same songs, in a different unit.** It
divided by frame time, but `mixer_try_play()` only synthesises when an audio buffer has drained —
most calls return immediately — so that number moved with how fast the demo's loop happened to
spin. It is superseded, not corroborated, by the table above. The current figure is summed ticks
over elapsed wall clock.

## On hardware — not yet measured

**There is no VR4300 number in this document because none has been taken.** The ares figures above
are the closest thing, and ares is not an N64.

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
cpu: N.N% of wall clock is audio   (peak burst M.M% of a 60Hz frame)
```

Run it on an M64 or a flashcart, play the densest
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
