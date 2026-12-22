# Cost

Every number here says how it was obtained. Where there is no measurement, it says that instead.

## Memory

| What | Bytes | Notes |
|---|---|---|
| Wavetables | 31,872 | 5 shapes x 7 octave bands, each band sized to its harmonic count. **Shared** by every player at a given sample rate. Rate-dependent: 24,192 at 16 kHz, 39,040 at 44.1 kHz. |
| Table build scratch | 8,192 | `static int64_t acc[1024]` in `build_table()`, init only. |
| Pan table | 512 | Two 128-entry uint16 arrays, built once. |
| `m64_synth_t` | ~1,400 | 32 voices x ~40 bytes, plus 128+256 entries of pitch table. |
| `m64_seq_t` | ~200 + 24/track | Track cursors, 16 channels of controller state. |
| Song image | file size | Held whole; largest in the reference corpus is 21 KB. |

The wavetables dominate and are shared, so a second simultaneous song costs about 1.6 KB plus its
file, not 33 KB.

### Why the bands are not all 1024 samples

They were, and it was the most expensive thing in the engine that nobody had measured. A wavetable
is read by the per-sample inner loop at a stride proportional to its length, so an oversampled band
costs cache misses in exact proportion to how oversampled it is — against an 8 KB data cache and a
71,680-byte set, nothing was resident. Level 6 carries **one harmonic** at every sample rate tried
(the top of that band is note 127, whose second harmonic is above Nyquist even at 44.1 kHz), so at
1024 entries it was oversampled 1024x, and a note-96 voice walked all 64 of its cache lines twice
per control block to read a sine.

Two things fell out of asking each band how many harmonics it actually carries:

- **Sizing.** `wt_len_for()` gives each band the shortest power of two holding `M64_WT_MIN_RATIO`
  samples per period of its top harmonic.
- **Sharing.** A one-harmonic band is a sine, and after per-table normalisation a one-harmonic saw
  and a one-harmonic square are the *same samples*. A sine is one harmonic at every level. That is
  11 of the 35 (shape, level) pairs — about 20 KB of the old set was one sine stored eleven times.

`M64_WT_MIN_RATIO` was picked by sweeping it against `tools/aliastest.py`, worst case over the
sixteen pitchtest cases, versus a uniform-1024 build:

| ratio | 4 | 8 | **16** | 32 |
|---|---|---|---|---|
| worst alias regression | -13.6 dB | -5.5 dB | **-1.5 dB** | -0.5 dB |
| bytes at 22050 Hz | 16,512 | 24,192 | **31,872** | 39,040 |

16 is the knee. Its 1.5 dB is one case in sixteen — a square lead at note 93 — and every other
case lands within 0.2 dB, two of them better. 32 buys that decibel back for 7 KB and hands level 3
(notes 60..71, where most melodies live) its 2 KB table again, which is the opposite of the point.

The first attempt used 4, reasoning that it was the tightest ratio the uniform design had ever run
at. That reasoning was wrong: level 0 is the one band whose harmonic count is clamped by
`MAX_HARMONICS` rather than by Nyquist, so its ratio was never a quality target anyone chose. The
measurement said -13.6 dB and the number moved.

### Measure alias with aliastest.py, not pitchtest.py

`tools/pitchtest.py` collapses stereo to mono before the FFT. A mono downmix of two channels whose
16-bit quantisation errors are independent reads about **2 dB cleaner** than either channel alone —
the errors average down by root two. Whether they are independent is a property of the pan law, not
of the synth: centring the pan table so CC10 64 gives `gain_l == gain_r` makes un-panned notes
produce bit-identical channels, the averaging stops, and every case appears to lose 2 dB it never
had. `tools/aliastest.py` reads one channel and A/Bs two renderers.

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

### What the render-path pass bought

Median of nine runs per song, same host, against the revision before the pass:

| song | before | after | |
|---|---|---|---|
| 01. Battle Theme (28 voices) | 2201x | 2537x | +15.3% |
| 19. East Town (9 voices) | 5368x | 6202x | +15.5% |
| 26. Demon King Castle (32 voices) | 2586x | 2849x | +10.2% |

Take that as a *lower bound* on what the N64 gets, not an estimate of it. The host reproduces the
arithmetic that was removed and almost none of what the sizing change was actually aimed at: a
multi-GHz core with megabytes of cache does not care that the wavetable set no longer overflows
8 KB, and does not charge 37 cycles for the integer divide that `m64_ramp_step()` deletes. What
changed:

- **Inner loop specialised.** `render_voice()` is `always_inline` with `use_noise`, `use_lp` and
  `mono` as compile-time flags, dispatched once per voice per block. Those were three per-sample
  branches on values constant for the whole block, on a CPU with no branch predictor.
- **Centre-panned voices cost one multiply, not two.** Once CC10 64 maps to exactly centre,
  `gain_l == gain_r` for every channel that never sends CC10 — most of them.
- **Gain-ramp divide replaced by a shift.** Two `div` per voice per block, 37 cycles each.
- **Pan is a 128-entry table.** It was two `sin_q30()` evaluations and two 64-bit divisions per
  voice, on every note-on and every CC7/10/11.
- **Pitch bend no longer recomputes gains.** `m64_synth_update_channel()` split in half; bend
  arrives in streams and cannot move a gain.
- **Output stores are 64-bit.** On the N64 the destination is uncached — `samplebuffer_init()`
  asserts on anything else — so every 16-bit store was its own RDRAM transaction, 44,100 a second
  at 22050 stereo. Verified in the disassembly: 11 `sd` plus one `sh` for the tail.
- **Table normalisation uses a reciprocal.** 1024 `ddiv` (69 cycles) per table became 1024 `dmult`
  (8 cycles) plus one divide. Boot only.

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
integer multiply-accumulate loop over a wavetable set that no longer overflows the VR4300's 8 KB
data cache but still does not sit comfortably inside it, so its real cost is likely dominated by
cache misses that simply do not exist on the host. Scaling 1412x by any single factor would
produce a confident number with nothing behind it.

This cuts both ways now. The +10–15% the host reports for the render-path pass is a *lower bound*:
the host cannot see the cache-footprint change at all, and that was the change the pass was mainly
for. Whether it is 15% or considerably more on hardware is exactly the number nobody has taken.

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
   above what the patch set's low-pass corners need. It also shrinks the wavetable set to 24 KB,
   because the bands are sized from Nyquist.
2. **Lower `M64_WT_MIN_RATIO`** from 16. 8 halves the set again to 24 KB at 22050 Hz and costs a
   measured 5.5 dB of alias floor on the worst of the pitchtest cases; 4 costs 13.6 dB and is too
   much. This is the one lever with a table of measurements already attached — see above.
3. **Raise `M64_CTRL_BLOCK`** from 32. Amortises envelope and gain-ramp setup over more samples.
   Costs timing resolution on note starts — at 64 frames, events quantise to 2.9 ms. Note
   `m64_ramp_step()` needs `M64_CTRL_SHIFT` changed with it; there is a `#error` if you forget.
4. **Lower `MIDI64_MAX_VOICES`.** Only helps if songs are actually hitting the cap; the corpus
   peaks at 28. Stealing takes the quietest releasing voice first, so the damage is gradual.
5. **Drop linear interpolation** in the oscillator, reading the nearest table sample instead.
   Saves a multiply and a load per voice per sample; costs a raised noise floor, worst at low
   notes where the phase increment is small relative to the table. Note this interacts with lever
   2: the sizing rule exists *because* interpolation error scales with harmonics-per-sample, so
   dropping interpolation means `M64_WT_MIN_RATIO` has to go back up.
6. **Move the mix to the RSP.** The inner loop is exactly the shape RSP vector units are for.
   This is a large piece of work and should not be started before the number above exists.

Already taken, so not on the list: per-sample branches on block constants, the gain-ramp divide,
the per-voice pan computation, recomputing gains on pitch bend, and 16-bit stores into uncached
memory. See "What the render-path pass bought".

## The RSP backend

`midi64_set_rsp(true)` (the default) moves the procedural synth's per-sample
work -- wavetable lookup and interpolation, noise, low-pass, the gain ramp, the
stereo sum and the final clip -- into an rspq overlay (`src/rsp_midi64.S`,
driven by `src/rsp_synth.c`). The CPU keeps the sequencer, the envelopes and
voice allocation: roughly a tenth of what it did before. The SoundFont backend
always renders on the CPU.

- **Same bytes.** Every step is rewritten in a form the vector unit computes
  exactly (derivations in `rsp_synth.c`). `make rsptest` renders the corpus
  through the chunk builder and a C model of the ucode, with random chunk sizes
  and random CPU / RSP switches, and compares with the CPU render:
  byte-identical. On target, `midi64_rsp_check()` does the same against the
  real ucode (60 s of a test song in ares: 0 of 2,646,016 samples differ).
- **Whole blocks.** The mixer glue always renders whole 32-frame control
  blocks, both backends, at most 128 frames (one RSP chunk) per append.
- **Switching** takes effect at the next mixer read, without a click: the
  filter and noise states follow the voices (CPU -> RSP in the voice's next
  command, RSP -> CPU through one `rspq_highpri_sync()`).
- **Memory.** Ucode 1.7 KB IMEM image + 0.6 KB data; DMEM 3.9 KB of 4 KB with
  the rspq engine. CPU side: 2.8 KB of open-run records, 0.3 KB per player
  for the filter / noise state the RSP writes back.
- **Cost on the RSP**, per voice and 128-frame chunk: one wavetable DMA (up to
  2 KB, skipped when the previous voice used the same table), a scalar gather
  loop, and the vector pass; the low-pass recurrence runs one sample at a time.
- **Master volume** below unity (<= 32767) only: FLUSH scales by a signed
  16-bit factor. A player at unity or above stays on the CPU (`m64r_eligible`),
  moved across with the normal hand-over when its volume changes.
- **Needs a libdragon with in-highpri sync.** Switching RSP -> CPU calls
  `rspq_highpri_sync()` from inside the mixer's read callback, i.e. while the
  mixer's highpri burst is still open. Stock libdragon waits for the burst's
  epilog there and never returns; the fork this was written against
  (`rspq-lowpri-queue-32k`, rspq.c `rspq_highpri_sync`) waits for the RSP to
  halt at the write pointer instead. `midi64_mixer_stop()` syncs the same way.
- **Dense songs and the highpri buffer.** Every voice run is a fixed 22-word
  command, even when it covers one block. The game's cues peak at 11 runs per
  128-frame chunk (247 words); the densest songs tried reach 50 runs (1,105
  words), more than libdragon's 512-word highpri buffer, so the CPU waits for
  the RSP inside the poll. Per-length commands (10 / 14 / 18 / 22 words) would
  cut it; not done yet.
