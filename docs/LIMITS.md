# What midi64 does and does not handle

Written down so that "it sounds wrong" can be checked against a list before it gets debugged.

## Handled

### File structure
- SMF **format 0** (single track) and **format 1** (parallel tracks, merged at playback).
- PPQN division of any value 1..32767.
- Running status, including across meta and sysex events (which cancel it, per spec).
- Track chunks whose declared length exceeds the file: clamped to what is present and played
  anyway. Truncation is a normal way to receive a file and refusing the whole song is worse.
- Header track count disagreeing with the number of `MTrk` chunks present: the chunks win.
- Unknown chunk types between tracks: skipped, per spec.

### Channel messages
| Message | Behaviour |
|---|---|
| Note On / Off | Velocity 0 treated as note off. Multiple voices per key are tracked and released independently. |
| Program Change | All 128 GM programs mapped. |
| Pitch Bend | Applied as a per-voice pitch offset, scaled by the channel's bend range. Not applied to percussion. |
| CC 6 (Data Entry MSB) | Applied only when RPN 0/0 is selected — sets pitch bend range in semitones. |
| CC 7 (Volume) | Default 100, per GM. |
| CC 10 (Pan) | Constant-power law. |
| CC 11 (Expression) | Default 127. |
| CC 64 (Sustain) | Holds released notes; releasing the pedal releases everything it was holding. |
| CC 100/101 (RPN LSB/MSB) | Tracked so a stray CC6 is not applied to whatever was last selected. |
| CC 120 (All Sound Off) | Immediate silence, no release. |
| CC 121 (Reset All Controllers) | Resets expression, bend, sustain, RPN. Does **not** stop notes, per spec. |
| CC 123 (All Notes Off) | Releases notes with their normal release stage. |

### Meta events
- **0x51 Set Tempo** — followed anywhere in any track. A zero value is ignored rather than
  dividing by zero.
- **0x03 Track Name** — read from track 0 only, as the sequence name. See below.
- **0x2F End of Track** — needs no action; the cursor reaching the chunk end marks the track done.

## Not handled

### Refused outright
These return `MIDI64_ERR_UNSUPPORTED` from `midi64_song_load()`. They are refused rather than
approximated, because playing them as if they were something else produces audio that is not the
file and gives no indication of it.

- **Format 2.** A bag of independent sequences with no defined simultaneous playback. Rendering
  it like format 1 would be inventing an arrangement.
- **SMPTE timecode division** (division word with bit 15 set). Supporting it properly means a
  second clock domain. No file in the reference corpus uses it.

### Ignored deliberately
- **Polyphonic aftertouch (0xA0)** and **channel aftertouch (0xD0).** Mapping them to anything —
  volume, brightness, vibrato — would be inventing an interpretation that the file does not
  specify. Nothing in the corpus sends either.
- **System exclusive (0xF0/0xF7).** Parsed for length so the cursor stays aligned, then skipped.
  This means GM/GS/XG reset messages have no effect; the channel defaults are already the GM ones.
- **CC 38 (Data Entry LSB).** Would give pitch bend range a cents component. The corpus sets bend
  range in whole semitones only.
- **Every other controller**, including modulation (CC1), portamento (CC5/65), reverb (CC91) and
  chorus (CC93). A procedural synth with no effects bus has nothing to route them to.

### Structural limits
- **Percussion note-offs are ignored.** A drum hit rings for as long as its decay says. Files
  routinely send a note-off one tick after the note-on, and honouring it would truncate every
  cymbal to nothing.
- **Percussion does not respond to pitch bend.** A key on channel 10 selects a drum, it does not
  name a pitch, so bending the channel must not retune the kit.
- **No seeking.** The player is a stateful generator over track cursors; there is no merged event
  list to index into. `midi64_player_rewind()` resets to the start and that is the only seek.
  `mixer_ch_set_pos()` on a midi64 channel does not work and cannot be made to work.
- **One player, one mixer channel pair.** Playing one player on two mixer channels gives each
  half the frames. `wav64` can do this because it re-seeks the source per channel; there is no
  equivalent for a generator.
- **32 voices.** Beyond that, allocation steals the quietest voice already in release, and failing
  that the oldest sounding note.
- **Events land on control-block boundaries** — 32 frames, 1.45 ms at 22050 Hz. A tempo change
  therefore takes effect up to one block late. The error is bounded and does not accumulate,
  because the sequencer's tick residue survives the rate change.

## Things that look like bugs and are not

**`midi64_song_title()` returns false for most files.** It reads meta 0x03 from track 0 only,
where format 1 puts the *sequence* name. In every later track the same event is the track or
instrument name. An earlier version searched all tracks and reported the reference corpus as songs
called "Bass", "Drumkit" and "Marimba" — those files carry no sequence name at all, and the honest
answer is that they have no title. Prefer the filename.

**The flute patch has a high broadband noise floor.** `tools/pitchtest.py` reports its alias
figure as −3.7 dB against −40 dB or better for everything else. That is not aliasing; the flute
patch blends in breath noise on purpose, because breath is most of what identifies a flute when
there is no sample to play.

**Voice count exceeds the note count in the file.** A voice outlives its note-off by its release
tail. The corpus peaks at 15 simultaneous notes and 28 simultaneous voices.

**Quiet songs stay quiet.** Master volume defaults to 0.5 because the loudest song in the corpus
peaks at 58736 rendered at unity, which clips by 5.1 dB. There is no normalisation per song; the
dynamic range between songs is the corpus's, not the engine's.
