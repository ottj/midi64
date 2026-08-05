#!/usr/bin/env python3
"""Convert a SoundFont (.sf2) into a midi64 instrument bank (.bank64).

    tools/mkbank.py in.sf2 -o out.bank64 [--rate 22050] [--bits 8]
                    [--programs 1,8,11] [--max-seconds 4]

Everything expensive is done here, once, on a desktop: zone flattening,
resampling to the playback rate, requantising, and throwing away what the N64
cannot use. The runtime then does nothing but pick a region and step through
PCM, which is the only part that has to be fast.

Design notes that matter for anyone reading bank.c:

  * Samples are resampled to the bank's rate at conversion time, so at runtime
    the pitch ratio is purely note-vs-root. No rate conversion, no per-sample
    division.
  * Stereo pairs are collapsed to their left half. midi64 pans mono voices via
    the channel's CC10; keeping both halves would double the bank for an effect
    it does not use.
  * SF2 "ROM" samples are dropped. They live in Creative AWE hardware, not in
    the file, and there is nothing to play.
  * Modulators, filters, LFOs, chorus and reverb are all ignored. Only the
    volume envelope, tuning, key/velocity ranges and loop points survive. See
    docs/BANK.md.

SPDX-License-Identifier: MIT
"""

import argparse
import os
import struct
import sys
from fractions import Fraction

import numpy as np
from scipy.signal import resample_poly

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sf2info import SF2, SAMPLE_ROM, SAMPLE_RIGHT           # noqa: E402

# --- SF2 generator operators (SoundFont 2.04 spec, section 8.1) -------------
GEN_START_ADDRS_OFFSET = 0
GEN_END_ADDRS_OFFSET = 1
GEN_STARTLOOP_OFFSET = 2
GEN_ENDLOOP_OFFSET = 3
GEN_START_ADDRS_COARSE = 4
GEN_END_ADDRS_COARSE = 12
GEN_STARTLOOP_COARSE = 45
GEN_ENDLOOP_COARSE = 50
GEN_PAN = 17
GEN_DELAY_VOL_ENV = 33
GEN_ATTACK_VOL_ENV = 34
GEN_HOLD_VOL_ENV = 35
GEN_DECAY_VOL_ENV = 36
GEN_SUSTAIN_VOL_ENV = 37
GEN_RELEASE_VOL_ENV = 38
GEN_INSTRUMENT = 41
GEN_KEY_RANGE = 43
GEN_VEL_RANGE = 44
GEN_INITIAL_ATTENUATION = 48
GEN_COARSE_TUNE = 51
GEN_FINE_TUNE = 52
GEN_SAMPLE_ID = 53
GEN_SAMPLE_MODES = 54
GEN_SCALE_TUNING = 56
GEN_OVERRIDING_ROOT_KEY = 58

MAGIC = b"MIDI64BK"
FORMAT_VERSION = 1

REGION_STRUCT = ">HBBBBBBhHHHhh"      # 20 bytes, see docs/BANK.md
SAMPLE_STRUCT = ">IIII"               # 16 bytes
assert struct.calcsize(REGION_STRUCT) == 20
assert struct.calcsize(SAMPLE_STRUCT) == 16


def s16(v):
    """SF2 generator amounts are stored unsigned but most are signed."""
    return v - 0x10000 if v >= 0x8000 else v


# Default generator values, SoundFont 2.04 spec section 8.1.3.
#
# These are emphatically NOT zero, and assuming they were is a real bug with a
# very confusing signature. A preset zone's generators are *offsets* added to
# the instrument zone's value; when the instrument zone omits a generator the
# base must be this default, not 0. Treating a missing releaseVolEnv as 0
# timecents means one second instead of one millisecond, so every preset that
# offset the release produced a voice that hung around for tens of seconds --
# measured as a median release of 3.8 s and a p90 of 30 s against Aspirin,
# which saturated the 32-voice pool and left notes audibly stolen.
GEN_DEFAULTS = {
    GEN_DELAY_VOL_ENV: -12000,        # 1 ms
    GEN_ATTACK_VOL_ENV: -12000,
    GEN_HOLD_VOL_ENV: -12000,
    GEN_DECAY_VOL_ENV: -12000,
    GEN_SUSTAIN_VOL_ENV: 0,           # 0 cB attenuation, i.e. full level
    GEN_RELEASE_VOL_ENV: -12000,
    GEN_INITIAL_ATTENUATION: 0,
    GEN_COARSE_TUNE: 0,
    GEN_FINE_TUNE: 0,
    GEN_SAMPLE_MODES: 0,
    GEN_SCALE_TUNING: 100,
    GEN_PAN: 0,
}


def timecents_to_ms(tc, default_ms):
    """2^(tc/1200) seconds. -32768 is the 'not set' sentinel."""
    if tc is None or tc <= -32000:
        return default_ms
    ms = (2.0 ** (tc / 1200.0)) * 1000.0
    return int(max(0, min(65535, ms)))


def centibels_to_q15(cb):
    """Attenuation in centibels -> linear gain in Q15. 0 cb is unity."""
    if cb is None:
        return 32767
    cb = max(0.0, min(1440.0, float(cb)))
    return int(round(32767 * (10.0 ** (-cb / 200.0))))


class Zone:
    """One flattened (preset zone x instrument zone) mapping to a sample."""
    __slots__ = ("gens", "sample_id")

    def __init__(self, gens, sample_id):
        self.gens = gens
        self.sample_id = sample_id


def flatten(sf, want_programs, want_drums=True):
    """Walk preset -> instrument -> sample, producing zones per (bank, preset).

    SF2 layering: a preset zone's generators are *offsets* added to the
    instrument zone's absolute values, except key/velocity ranges, which
    intersect, and instrument/sampleID, which are links. The first zone of a
    preset or instrument is 'global' if it lacks its link generator, and its
    generators become defaults for the zones that follow.
    """
    out = {}   # (bank, preset) -> [Zone]

    for pi, (pname, preset, bank, pbag0) in enumerate(sf.phdr):
        if bank == 0 and want_programs is not None and preset not in want_programs:
            continue
        if bank == 128 and not want_drums:
            continue
        if bank not in (0, 128):
            continue      # variation banks; GM does not address them

        pbag1 = sf.phdr[pi + 1][3] if pi + 1 < len(sf.phdr) else len(sf.pbag)
        pglobal = {}
        zones = []

        for bi in range(pbag0, min(pbag1, len(sf.pbag))):
            g0 = sf.pbag[bi]
            g1 = sf.pbag[bi + 1] if bi + 1 < len(sf.pbag) else len(sf.pgen)
            pgens = {op: amt for (op, amt) in sf.pgen[g0:min(g1, len(sf.pgen))]}

            if GEN_INSTRUMENT not in pgens:
                pglobal = pgens         # global preset zone
                continue

            merged_p = dict(pglobal)
            merged_p.update(pgens)
            inst_idx = pgens[GEN_INSTRUMENT]
            if inst_idx >= len(sf.inst):
                continue

            ibag0 = sf.inst[inst_idx][1]
            ibag1 = (sf.inst[inst_idx + 1][1] if inst_idx + 1 < len(sf.inst)
                     else len(sf.ibag))
            iglobal = {}

            for ii in range(ibag0, min(ibag1, len(sf.ibag))):
                h0 = sf.ibag[ii]
                h1 = sf.ibag[ii + 1] if ii + 1 < len(sf.ibag) else len(sf.igen)
                igens = {op: amt for (op, amt) in sf.igen[h0:min(h1, len(sf.igen))]}

                if GEN_SAMPLE_ID not in igens:
                    iglobal = igens     # global instrument zone
                    continue

                # Instrument-level values are absolute, layered global-then-zone
                # on top of the spec defaults.
                gens = dict(GEN_DEFAULTS)
                gens.update(iglobal)
                gens.update(igens)

                # Preset-level generators are offsets onto the instrument's.
                for op, amt in merged_p.items():
                    if op in (GEN_INSTRUMENT, GEN_KEY_RANGE, GEN_VEL_RANGE):
                        continue
                    gens[op] = s16(gens.get(op, GEN_DEFAULTS.get(op, 0))) + s16(amt)

                # Ranges intersect rather than add.
                for op in (GEN_KEY_RANGE, GEN_VEL_RANGE):
                    if op in merged_p:
                        plo, phi = merged_p[op] & 0xFF, merged_p[op] >> 8
                        if op in gens:
                            ilo, ihi = gens[op] & 0xFF, gens[op] >> 8
                            lo, hi = max(plo, ilo), min(phi, ihi)
                        else:
                            lo, hi = plo, phi
                        if lo > hi:
                            gens[op] = None      # empty intersection, drop zone
                        else:
                            gens[op] = lo | (hi << 8)

                if gens.get(GEN_KEY_RANGE, 0) is None or \
                   gens.get(GEN_VEL_RANGE, 0) is None:
                    continue

                zones.append(Zone(gens, igens[GEN_SAMPLE_ID]))

        if zones:
            out.setdefault((bank, preset), []).extend(zones)

    return out


def resample(pcm, src_rate, dst_rate):
    """Rate-convert with anti-aliasing.

    resample_poly low-passes before decimating. Plain linear interpolation
    would alias every partial above the new Nyquist straight back down into the
    audible band, which is exactly the artefact the procedural backend's
    mipmaps exist to avoid -- reintroducing it here would be absurd.
    """
    if src_rate == dst_rate or len(pcm) == 0:
        return pcm
    r = Fraction(dst_rate, src_rate).limit_denominator(2000)
    return resample_poly(pcm, r.numerator, r.denominator)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("sf2")
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("--rate", type=int, default=22050)
    ap.add_argument("--bits", type=int, default=8, choices=(8, 16))
    ap.add_argument("--programs", default=None,
                    help="comma-separated GM programs to keep (default: all 128)")
    ap.add_argument("--no-drums", action="store_true")
    ap.add_argument("--max-seconds", type=float, default=0,
                    help="truncate any non-looping sample longer than this; 0 = no limit")
    ap.add_argument("--name", default=None, help="bank name stored in the header")
    ap.add_argument("--gain", type=float, default=1.0,
                    help="bank-wide makeup gain. SoundFont initialAttenuation is "
                         "often heavy (Aspirin's median region is -25 dB), which "
                         "leaves a bank far quieter than the procedural synth and "
                         "makes an A/B comparison meaningless. 1.0 = as authored.")
    ap.add_argument("--max-release", type=int, default=1500,
                    help="cap region release in ms; long tails saturate the "
                         "voice pool (default 1500)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    want = None
    if args.programs:
        want = {int(x) for x in args.programs.split(",") if x.strip()}

    sf = SF2(args.sf2)
    smpl_off, smpl_len = sf.smpl
    pool = np.frombuffer(sf.data, dtype="<i2", count=smpl_len // 2,
                         offset=smpl_off)

    zones_by_preset = flatten(sf, want, want_drums=not args.no_drums)
    if not zones_by_preset:
        print("mkbank: no usable presets found", file=sys.stderr)
        return 1

    # ---- collect the samples actually referenced, convert each once --------
    sample_map = {}        # shdr index -> converted sample record index
    samples = []           # (offset_frames, length, loop_start, loop_end)
    pcm_chunks = []
    total_frames = 0
    dropped_rom = dropped_right = 0

    def convert_sample(sid):
        nonlocal total_frames, dropped_rom, dropped_right
        if sid in sample_map:
            return sample_map[sid]
        if sid >= len(sf.shdr):
            return None
        sh = sf.shdr[sid]
        if sh["type"] & SAMPLE_ROM:
            dropped_rom += 1
            return None
        if sh["type"] & SAMPLE_RIGHT:
            # Collapse to the left channel; the linked left sample carries the
            # same musical content and midi64 pans mono voices itself.
            if sh["link"] < len(sf.shdr) and sh["link"] != sid:
                return convert_sample(sh["link"])
            dropped_right += 1
            return None

        start, end = sh["start"], sh["end"]
        if end <= start or end > len(pool):
            return None
        data = pool[start:end].astype(np.float32)
        ls = max(0, sh["loopstart"] - start)
        le = max(0, sh["loopend"] - start)
        src_rate = sh["rate"] or args.rate

        data = resample(data, src_rate, args.rate)
        ratio = args.rate / src_rate
        ls = int(ls * ratio)
        le = int(le * ratio)
        n = len(data)
        ls = max(0, min(ls, n))
        le = max(0, min(le, n))

        if args.max_seconds > 0 and le <= ls:
            cap = int(args.max_seconds * args.rate)
            if n > cap:
                data = data[:cap]
                n = cap

        # Requantise. Peak-normalising per sample would wreck the balance the
        # soundfont author set, so this is a straight scale with clipping.
        if args.bits == 8:
            q = np.clip(np.round(data / 256.0), -128, 127).astype(np.int8)
        else:
            q = np.clip(np.round(data), -32768, 32767).astype(">i2")

        idx = len(samples)
        samples.append((total_frames, n, ls, le))
        pcm_chunks.append(q.tobytes())
        total_frames += n
        sample_map[sid] = idx
        return idx

    # ---- build regions -----------------------------------------------------
    regions = []
    prog_index = {}        # (bank, preset) -> (first_region, count)

    for (bank, preset) in sorted(zones_by_preset):
        first = len(regions)
        for z in zones_by_preset[(bank, preset)]:
            si = convert_sample(z.sample_id)
            if si is None:
                continue
            g = z.gens
            sh = sf.shdr[z.sample_id]

            kr = g.get(GEN_KEY_RANGE, 0x7F00)
            klo, khi = kr & 0xFF, kr >> 8
            vr = g.get(GEN_VEL_RANGE, 0x7F00)
            vlo, vhi = vr & 0xFF, vr >> 8
            if khi == 0 and klo == 0:
                klo, khi = 0, 127
            if vhi == 0 and vlo == 0:
                vlo, vhi = 0, 127

            root = g.get(GEN_OVERRIDING_ROOT_KEY, None)
            root = sh["pitch"] if root is None or s16(root) < 0 else s16(root)
            root = max(0, min(127, root))

            tune = s16(g.get(GEN_COARSE_TUNE, 0)) * 100 \
                 + s16(g.get(GEN_FINE_TUNE, 0)) + sh["corr"]
            tune = max(-32768, min(32767, tune))

            mode = s16(g.get(GEN_SAMPLE_MODES, 0)) & 3
            loop = 1 if mode in (1, 3) and samples[si][3] > samples[si][2] else 0

            atk = timecents_to_ms(s16(g[GEN_ATTACK_VOL_ENV]), 1)
            dec = timecents_to_ms(s16(g[GEN_DECAY_VOL_ENV]), 800)
            rel = timecents_to_ms(s16(g[GEN_RELEASE_VOL_ENV]), 200)
            sus = centibels_to_q15(s16(g[GEN_SUSTAIN_VOL_ENV]))
            att = centibels_to_q15(s16(g[GEN_INITIAL_ATTENUATION]))

            # The spec default release is 1 ms, which is a click, not a release.
            # A 15 ms floor is below the threshold where a note sounds cut off
            # and above the one where the envelope steps audibly.
            rel = max(rel, 15)
            # Long releases are the main way a sampled bank saturates a 32-voice
            # pool: a 30 s tail holds a slot for 30 s. Capping costs the very end
            # of a fade; not capping costs whole notes to voice stealing.
            rel = min(rel, args.max_release)
            dec = min(dec, 30000)

            # A looping sample with no sustain level would fall silent while
            # still looping, which is never what the author meant.
            if loop and sus < 256:
                sus = 32767

            regions.append(struct.pack(REGION_STRUCT, si, klo, khi, vlo, vhi,
                                       root, loop, tune, atk, dec, rel,
                                       sus, att))
        cnt = len(regions) - first
        if cnt:
            prog_index[(bank, preset)] = (first, cnt)

    if not regions:
        print("mkbank: no playable regions produced", file=sys.stderr)
        return 1

    # ---- serialise ---------------------------------------------------------
    name = (args.name or sf.info.get("INAM") or
            os.path.splitext(os.path.basename(args.sf2))[0])[:31]

    prog_off = [0] * 128
    prog_cnt = [0] * 128
    drum_off = [0] * 128
    drum_cnt = [0] * 128
    for (bank, preset), (first, cnt) in prog_index.items():
        if preset > 127:
            continue
        if bank == 0:
            prog_off[preset], prog_cnt[preset] = first, cnt
        else:
            drum_off[preset], drum_cnt[preset] = first, cnt

    header_size = 64
    index_size = 128 * 2 * 4
    regions_off = header_size + index_size
    samples_off = regions_off + len(regions) * 20
    pcm_off = samples_off + len(samples) * 16
    pcm_bytes = total_frames * (args.bits // 8)

    hdr = bytearray(header_size)
    hdr[0:8] = MAGIC
    # Q12, not Q15: a uint16 of Q15 saturates at exactly 2.0x, which silently
    # made --gain 2, 2.5, 3 and 4 all produce identical banks. Q12 reaches 16x
    # with 1/4096 resolution, which is finer than anything audible.
    gain_q12 = int(max(1, min(65535, round(args.gain * 4096))))
    struct.pack_into(">IIHHBBH", hdr, 8,
                     FORMAT_VERSION, args.rate, len(samples), len(regions),
                     args.bits, 0, gain_q12)
    struct.pack_into(">IIII", hdr, 24, regions_off, samples_off, pcm_off, pcm_bytes)
    hdr[40:40 + len(name.encode("ascii", "replace"))] = name.encode("ascii", "replace")

    with open(args.output, "wb") as f:
        f.write(hdr)
        for arr in (prog_off, prog_cnt, drum_off, drum_cnt):
            f.write(struct.pack(">128H", *arr))
        for r in regions:
            f.write(r)
        for (off, n, ls, le) in samples:
            f.write(struct.pack(SAMPLE_STRUCT, off, n, ls, le))
        for c in pcm_chunks:
            f.write(c)

    size = os.path.getsize(args.output)
    covered = sorted(p for p in range(128) if prog_cnt[p])
    drums = sorted(p for p in range(128) if drum_cnt[p])
    print(f"{os.path.basename(args.output)}: {size/1024:,.0f} KB  "
          f"{len(regions)} regions, {len(samples)} samples, "
          f"{total_frames/args.rate:,.1f}s of PCM @ {args.rate} Hz {args.bits}-bit")
    print(f"  programs {len(covered)}/128, drum kits {len(drums)}, "
          f"makeup gain {args.gain:.2f}x")
    if dropped_rom or dropped_right:
        print(f"  dropped {dropped_rom} ROM-only, {dropped_right} orphan stereo-right")
    if args.verbose:
        missing = [p for p in (want or range(128)) if not prog_cnt[p]]
        if missing:
            print(f"  no region for programs: {missing}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
