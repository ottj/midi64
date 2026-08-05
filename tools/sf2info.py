#!/usr/bin/env python3
"""Report what is actually inside a SoundFont, in the terms midi64 cares about.

The file size of an .sf2 is a poor guide to what it costs on an N64. What
matters is the sample data after resampling to the playback rate, how many of
the 128 GM programs it actually covers, and whether its samples are stereo
(which doubles everything for no benefit midi64 can use -- voices are panned by
the mixer, not by the sample).

    tools/sf2info.py soundfonts/*.sf2
    tools/sf2info.py --rate 22050 --bits 8 soundfonts/foo.sf2
    tools/sf2info.py --programs 1,8,11 soundfonts/foo.sf2   # cost if trimmed

SPDX-License-Identifier: MIT
"""

import argparse
import os
import struct
import sys

# SF2 generator operators we care about. Full list is in the SoundFont 2.04 spec
# section 8.1; these are the ones that decide size and playability.
GEN_INSTRUMENT = 41
GEN_SAMPLE_ID = 53
GEN_KEY_RANGE = 43
GEN_OVERRIDING_ROOT_KEY = 58

SAMPLE_MONO = 1
SAMPLE_RIGHT = 2
SAMPLE_LEFT = 4
SAMPLE_LINKED = 8
SAMPLE_ROM = 0x8000


class SF2:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        self.info = {}
        self.smpl = (0, 0)          # (offset, byte length) of the 16-bit sample pool
        self.chunks = {}
        self._parse_riff()
        self._parse_pdta()

    # ---------------------------------------------------------------- RIFF --

    def _parse_riff(self):
        d = self.data
        if d[:4] != b"RIFF" or d[8:12] != b"sfbk":
            raise ValueError("not a SoundFont 2 file")
        pos, end = 12, 8 + struct.unpack("<I", d[4:8])[0]
        while pos + 8 <= min(end, len(d)):
            cid = d[pos:pos + 4]
            csz = struct.unpack("<I", d[pos + 4:pos + 8])[0]
            body = pos + 8
            if cid == b"LIST":
                ltype = d[body:body + 4]
                self._parse_list(ltype, body + 4, body + csz)
            pos = body + csz + (csz & 1)

    def _parse_list(self, ltype, pos, end):
        d = self.data
        while pos + 8 <= min(end, len(d)):
            cid = d[pos:pos + 4]
            csz = struct.unpack("<I", d[pos + 4:pos + 8])[0]
            body = pos + 8
            if ltype == b"INFO":
                if cid in (b"INAM", b"isng", b"ICOP", b"ICMT", b"ifil", b"IENG"):
                    raw = d[body:body + csz]
                    if cid == b"ifil":
                        maj, mnr = struct.unpack("<HH", raw[:4])
                        self.info["version"] = f"{maj}.{mnr}"
                    else:
                        self.info[cid.decode()] = raw.split(b"\0")[0].decode(
                            "latin-1", "replace").strip()
            elif ltype == b"sdta" and cid == b"smpl":
                self.smpl = (body, csz)
            elif ltype == b"pdta":
                self.chunks[cid.decode()] = (body, csz)
            pos = body + csz + (csz & 1)

    # ---------------------------------------------------------------- pdta --

    def _recs(self, name, size):
        if name not in self.chunks:
            return []
        off, sz = self.chunks[name]
        return [self.data[off + i * size: off + (i + 1) * size]
                for i in range(sz // size)]

    def _parse_pdta(self):
        self.phdr = []
        for r in self._recs("phdr", 38):
            nm = r[:20].split(b"\0")[0].decode("latin-1", "replace")
            preset, bank, bagndx = struct.unpack("<HHH", r[20:26])
            self.phdr.append((nm, preset, bank, bagndx))

        self.pbag = [struct.unpack("<HH", r)[0] for r in self._recs("pbag", 4)]
        self.pgen = [struct.unpack("<HH", r) for r in self._recs("pgen", 4)]
        self.inst = []
        for r in self._recs("inst", 22):
            nm = r[:20].split(b"\0")[0].decode("latin-1", "replace")
            self.inst.append((nm, struct.unpack("<H", r[20:22])[0]))
        self.ibag = [struct.unpack("<HH", r)[0] for r in self._recs("ibag", 4)]
        self.igen = [struct.unpack("<HH", r) for r in self._recs("igen", 4)]

        self.shdr = []
        for r in self._recs("shdr", 46):
            nm = r[:20].split(b"\0")[0].decode("latin-1", "replace")
            (start, end, ls, le, rate) = struct.unpack("<IIIII", r[20:40])
            pitch, corr, link, styp = struct.unpack("<BbHH", r[40:46])
            self.shdr.append(dict(name=nm, start=start, end=end, loopstart=ls,
                                  loopend=le, rate=rate, pitch=pitch,
                                  corr=corr, link=link, type=styp))
        # The last phdr/inst/shdr record is a terminal sentinel, not real data.
        for lst in (self.phdr, self.inst):
            if lst:
                lst.pop()
        if self.shdr and self.shdr[-1]["name"].upper().startswith("EOS"):
            self.shdr.pop()

    # ------------------------------------------------------------ analysis --

    def melodic_programs(self):
        """GM program numbers present in bank 0."""
        return sorted({p for (_, p, b, _) in self.phdr if b == 0})

    def has_drum_bank(self):
        return any(b == 128 for (_, _, b, _) in self.phdr)

    def _zone_gens(self, bag_list, gen_list, bag_start, bag_end):
        """Yield each zone's generator dict for one preset/instrument."""
        for bi in range(bag_start, min(bag_end, len(bag_list))):
            g0 = bag_list[bi]
            g1 = bag_list[bi + 1] if bi + 1 < len(bag_list) else len(gen_list)
            yield {op: amt for (op, amt) in gen_list[g0:min(g1, len(gen_list))]}

    def samples_for_programs(self, programs=None):
        """Set of sample indices reachable from the given GM programs.

        programs=None means every preset in the file, drums included.
        """
        used = set()
        for i, (_nm, preset, bank, bagndx) in enumerate(self.phdr):
            if programs is not None and bank == 0 and preset not in programs:
                continue
            nxt = self.phdr[i + 1][3] if i + 1 < len(self.phdr) else len(self.pbag)
            for gens in self._zone_gens(self.pbag, self.pgen, bagndx, nxt):
                if GEN_INSTRUMENT not in gens:
                    continue
                ii = gens[GEN_INSTRUMENT]
                if ii >= len(self.inst):
                    continue
                ibag0 = self.inst[ii][1]
                ibag1 = (self.inst[ii + 1][1] if ii + 1 < len(self.inst)
                         else len(self.ibag))
                for ig in self._zone_gens(self.ibag, self.igen, ibag0, ibag1):
                    if GEN_SAMPLE_ID in ig:
                        used.add(ig[GEN_SAMPLE_ID])
        return used

    def sample_cost(self, indices, rate=None, bits=16, drop_stereo=True):
        """Bytes those samples occupy, optionally resampled and requantised."""
        total = 0
        counted = 0
        for si in sorted(indices):
            if si >= len(self.shdr):
                continue
            s = self.shdr[si]
            if s["type"] & SAMPLE_ROM:
                continue            # lives in AWE hardware ROM, not in the file
            # A stereo pair is two samples with the same audio in each channel's
            # slot. midi64 pans mono voices, so the right half is pure waste.
            if drop_stereo and (s["type"] & SAMPLE_RIGHT):
                continue
            n = max(0, s["end"] - s["start"])
            if rate and s["rate"]:
                n = int(n * rate / s["rate"])
            total += n * (bits // 8)
            counted += 1
        return total, counted


def human(n):
    for unit in ("B", "KB", "MB"):
        if n < 1024 or unit == "MB":
            return f"{n:,.0f} {unit}" if unit == "B" else f"{n/1:,.1f} {unit}"
        n /= 1024
    return str(n)


def kb(n):
    return f"{n/1024:,.0f} KB" if n < 1024 * 1024 else f"{n/1024/1024:,.2f} MB"


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--rate", type=int, default=22050,
                    help="target sample rate for the cost estimate (default 22050)")
    ap.add_argument("--bits", type=int, default=8, choices=(8, 16),
                    help="target bit depth for the cost estimate (default 8)")
    ap.add_argument("--programs", default=None,
                    help="comma-separated GM programs to keep, e.g. the 33 the "
                         "corpus uses; default keeps everything")
    ap.add_argument("--keep-stereo", action="store_true",
                    help="count both halves of stereo pairs (midi64 does not use them)")
    args = ap.parse_args()

    progs = None
    if args.programs:
        progs = {int(x) for x in args.programs.split(",") if x.strip()}

    for path in args.files:
        try:
            sf = SF2(path)
        except Exception as e:
            print(f"{os.path.basename(path)}: FAILED to parse -- {e}")
            continue

        mel = sf.melodic_programs()
        allidx = sf.samples_for_programs(None)
        raw16, nraw = sf.sample_cost(allidx, rate=None, bits=16,
                                     drop_stereo=not args.keep_stereo)
        conv, nconv = sf.sample_cost(allidx, rate=args.rate, bits=args.bits,
                                     drop_stereo=not args.keep_stereo)

        rates = sorted({sf.shdr[i]["rate"] for i in allidx
                        if i < len(sf.shdr) and sf.shdr[i]["rate"]})
        stereo = sum(1 for i in allidx if i < len(sf.shdr)
                     and sf.shdr[i]["type"] & (SAMPLE_LEFT | SAMPLE_RIGHT))
        romsmp = sum(1 for i in allidx if i < len(sf.shdr)
                     and sf.shdr[i]["type"] & SAMPLE_ROM)

        print(f"\n{'='*74}")
        print(f"{os.path.basename(path)}   ({kb(os.path.getsize(path))} on disk)")
        print(f"{'='*74}")
        if sf.info.get("INAM"):
            print(f"  name        {sf.info['INAM']}")
        if sf.info.get("ICOP"):
            print(f"  copyright   {sf.info['ICOP'][:60]}")
        print(f"  version     SF{sf.info.get('version','?')}")
        print(f"  presets     {len(sf.phdr)}  "
              f"({len(mel)}/128 GM programs, drums bank: "
              f"{'yes' if sf.has_drum_bank() else 'NO'})")
        print(f"  samples     {len(sf.shdr)} headers, {nraw} used"
              + (f", {stereo} stereo" if stereo else "")
              + (f", {romsmp} ROM-only (unusable)" if romsmp else ""))
        print(f"  rates       {', '.join(str(r) for r in rates) or 'n/a'}")
        print(f"  pcm 16-bit  {kb(raw16)} at native rate")
        print(f"  -> {args.rate} Hz {args.bits}-bit mono: {kb(conv)}   "
              f"({nconv} samples)")

        if progs:
            idx = sf.samples_for_programs(progs)
            tconv, tn = sf.sample_cost(idx, rate=args.rate, bits=args.bits,
                                       drop_stereo=not args.keep_stereo)
            covered = sorted(set(mel) & progs)
            print(f"  -> trimmed to {len(progs)} programs: {kb(tconv)} "
                  f"({tn} samples); covers {len(covered)}/{len(progs)}")
            missing = sorted(progs - set(mel))
            if missing:
                print(f"     MISSING programs: {missing}")

    print()


if __name__ == "__main__":
    sys.exit(main())
