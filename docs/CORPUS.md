# The reference corpus

28 files, 289 KB, in [`testdata/`](../testdata/). CC0 — see [testdata/README.md](../testdata/README.md).

Every number in this document comes from parsing the files, not from reading their names. The
point of writing it down is to know what the test suite does **not** cover, so a passing suite is
not mistaken for a general proof.

## What it is

| # | File | Trk | Poly | Progs | Drums | BPM | KB |
|---|---|---|---|---|---|---|---|
| 01 | Battle Theme | 10 | 11 | 7 | 10 | 110-146 | 16.2 |
| 02 | Lively City | 9 | 8 | 5 | 10 | 104 | 8.9 |
| 03 | Royal Castle | 8 | 10 | 5 | 4 | 112 | 15.6 |
| 04 | Peaceful Village | 10 | 8 | 8 | 0 | 101 | 10.1 |
| 05 | Long Journey | 8 | 12 | 5 | 9 | 130 | 9.9 |
| 06 | Hidden Cavern | 7 | 6 | 3 | 2 | 88 | 5.5 |
| 07 | Spirit Forest | 8 | 14 | 4 | 10 | 62 | 9.2 |
| 08 | Wood Forest Town | 7 | 9 | 4 | 7 | 105 | 7.5 |
| 09 | Battle Theme II | 8 | 10 | 3 | 11 | 148 | 9.2 |
| 10 | Dwarven Mine | 7 | 10 | 4 | 8 | 104 | 8.4 |
| 11 | Dangerous Cave | 9 | 8 | 5 | 9 | 112 | 8.7 |
| 12 | Goofy Monster | 8 | 11 | 5 | 4 | 105 | 6.9 |
| 13 | Magic Temple | 7 | 12 | 4 | 9 | 103 | 8.0 |
| 14 | Traveling The Sky | 9 | 15 | 5 | 8 | 137 | 19.6 |
| 15 | Volcanic Crater | 8 | 10 | 3 | 10 | 101 | 19.9 |
| 16 | Battle Theme III | 9 | 10 | 5 | 10 | 103 | 20.7 |
| 17 | Unknown Island | 9 | 9 | 6 | 9 | 101 | 11.1 |
| 18 | The OId Magician | 8 | 6 | 5 | 0 | 101 | 3.9 |
| 19 | East Town | 8 | 5 | 4 | 4 | 98 | 3.5 |
| 20 | Military Base | 10 | 10 | 5 | 3 | 98 | 6.9 |
| 21 | Malicious Scheme | 8 | 9 | 5 | 0 | 91 | 5.3 |
| 22 | Ancient Library | 8 | 5 | 5 | 3 | 87 | 4.4 |
| 23 | Pyramid | 9 | 8 | 5 | 9 | 104 | 7.7 |
| 24 | Battle Theme IV | 8 | 12 | 5 | 11 | 138 | 16.9 |
| 25 | Dark Factory | 10 | 10 | 6 | 6 | 107 | 7.3 |
| 26 | Demon King Castle | 11 | 12 | 8 | 8 | 112 | 17.5 |
| 27 | The Evil One | 11 | 9 | 6 | 9 | 151 | 17.8 |
| 28 | Holy Sanctuary | 5 | 4 | 2 | 0 | 90 | 2.4 |

`Poly` is the peak count of simultaneously *sounding notes*, computed by merging every track and
running a note-on/note-off counter. It is not the voice count — a voice outlives its note-off by
its release tail, and the engine peaks at 28 voices on song 01 against 11 notes.

## Aggregate

- **Format:** all 28 are SMF format 1. **Format 0 is not exercised by this corpus at all.**
- **Division:** all 28 use 96 PPQN. **No other PPQN value is exercised.**
- **Peak polyphony:** 15 notes (song 14).
- **Tracks:** 5 to 11.
- **Tempo:** 62 to 151 BPM. Only song 01 changes tempo mid-song (110→146), so the tempo-map code
  is exercised by exactly one file.
- **Pitch bend:** 1205 events across the set.
- **Controllers used:** CC7 (2202), CC10 (1180), CC101/CC100 (905 each), CC6 (905).
- **Programs:** 33 distinct, of 128 possible —
  1, 8, 11, 12, 14, 19, 21, 24, 25, 30, 32, 34, 35, 36, 45, 46, 47, 48, 49, 52, 56, 60, 61, 68,
  70, 71, 73, 74, 80, 81, 104, 107, 113.
- **Percussion keys:** 22 distinct, of 47 mapped —
  36, 38, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 55, 57, 59, 60, 61, 62, 68, 69, 70.

## What this corpus does NOT cover

This is the useful half of the document. A green suite says nothing about any of the following,
because no file here contains one:

- **SMF format 0.** Handled in `smf.c` and never executed by a real file.
- **Any PPQN other than 96.** In particular the high values (480, 960) that modern DAWs export,
  where the Q32 tick accumulator matters most.
- **CC11 (expression), CC64 (sustain pedal), CC120/121/123.** All implemented, none exercised.
  The sustain-pedal path in particular — including the release-on-pedal-up sweep over the voice
  pool — has never run against a real file.
- **Channel or polyphonic aftertouch.** Ignored by design, but the parser's skip path for them is
  untested against real data.
- **System exclusive.** Same: the length-skip path is unexercised.
- **95 of the 128 GM programs**, and 25 of the 47 mapped percussion keys. Those patch table entries
  are family defaults chosen by ear and have never been heard in context.
- **Running status.** Present in these files only incidentally; no file was chosen for it.
- **Malformed input.** Covered separately by synthetic files in `tools/hosttest.sh` (garbage,
  truncated, empty, SMPTE division), not by the corpus.
- **Songs longer than ~105 seconds**, or files larger than 21 KB.

Song 01 is the stress case on three axes at once — most voices (28), a tempo change, and near the
largest file — which is why it is the one `docs/PERF.md` benchmarks and the one to play first when
measuring on hardware.

## Regenerating this table

The analysis is a throwaway script, not a committed tool: it exists to be re-run when the corpus
changes, and the numbers above are the artefact. Parse each `MTrk`, merge on absolute tick, and
count. The engine's own `--stats` output covers the playback-side figures (peak level, voice
count, clipping, stuck notes) and is what `tools/hosttest.sh` asserts on.
