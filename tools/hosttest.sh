#!/usr/bin/env bash
#
# midi64 host regression suite.
#
#   tools/hosttest.sh build/render
#
# Three things get checked, in increasing order of how much they would hurt to
# get wrong:
#
#   1. Every file in testdata/ parses, renders, ends, and leaves no stuck voices.
#   2. Nothing clips at the default master volume.
#   3. Notes come out at the frequency they are supposed to (tools/pitchtest.py),
#      and that check is first proven capable of failing via --mutate.
#
# Exit status is 0 only if all three pass.

set -uo pipefail

RENDER="${1:-build/render}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

if [ ! -x "$RENDER" ]; then
    echo "hosttest: $RENDER not built. Run 'make host' first." >&2
    exit 2
fi

fail=0
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# ---------------------------------------------------------------- corpus ----

shopt -s nullglob
midis=(testdata/*.mid)

if [ ${#midis[@]} -eq 0 ]; then
    echo "hosttest: testdata/ is empty -- corpus checks skipped."
    echo "          (the CC0 corpus ships with the repo; see docs/CORPUS.md)"
else
    echo "== corpus: ${#midis[@]} files =="
    stuck_total=0
    clip_total=0
    for f in "${midis[@]}"; do
        out="$("$RENDER" "$f" /dev/null --stats 2>&1)"
        rc=$?
        if [ $rc -ne 0 ]; then
            echo "  FAIL (exit $rc): $f"
            echo "    $out"
            fail=1
            continue
        fi
        clipped=$(sed -n 's/.*clipped \([0-9]*\).*/\1/p' <<<"$out")
        stuck=$(sed -n 's/.*stuck \([0-9]*\).*/\1/p' <<<"$out")
        [ "${clipped:-0}" -ne 0 ] && { echo "  CLIP  $clipped samples: $f"; clip_total=$((clip_total+clipped)); fail=1; }
        [ "${stuck:-0}" -ne 0 ]   && { echo "  STUCK $stuck voices:    $f"; stuck_total=$((stuck_total+stuck)); fail=1; }
        grep -q "NOT-DONE" <<<"$out" && { echo "  NOT-DONE: $f"; fail=1; }
    done
    if [ $fail -eq 0 ]; then
        echo "  ok: all parsed, none clipped, none left voices stuck"
    fi
fi

# ------------------------------------------------------ malformed input -----

# A parser that only ever sees well-formed files is a parser whose bounds checks
# have never been executed. These must fail cleanly rather than crash.
echo
echo "== malformed input =="
printf 'not a midi file at all' > "$tmp/garbage.mid"
head -c 40 "${midis[0]:-/dev/urandom}" > "$tmp/truncated.mid" 2>/dev/null || \
    head -c 40 /dev/urandom > "$tmp/truncated.mid"
: > "$tmp/empty.mid"
printf 'MThd\x00\x00\x00\x06\x00\x00\x00\x01\xe7\x28' > "$tmp/smpte.mid"   # SMPTE division

for f in "$tmp"/garbage.mid "$tmp"/truncated.mid "$tmp"/empty.mid "$tmp"/smpte.mid; do
    "$RENDER" "$f" /dev/null -s 1 >/dev/null 2>&1
    rc=$?
    # 1 is a clean refusal. Anything above 128 is a signal: a crash.
    if [ $rc -gt 128 ]; then
        echo "  FAIL: $(basename "$f") crashed with signal $((rc-128))"
        fail=1
    else
        echo "  ok: $(basename "$f") rejected cleanly (exit $rc)"
    fi
done

# ------------------------------------------------------------ pitch ---------

echo
echo "== pitch =="
if ! python3 -c "import numpy" 2>/dev/null; then
    echo "  skipped: numpy not available"
else
    # Prove the check can go red before trusting it green. A pitch test that
    # passes no matter what the synth does is worse than no pitch test.
    if python3 tools/pitchtest.py "$RENDER" --mutate 2>&1 | grep -q "the check can fail"; then
        echo "  ok: mutation check went red as required"
        if python3 tools/pitchtest.py "$RENDER" 2>&1 | tail -3 | grep -qE "^10/10|within"; then
            python3 tools/pitchtest.py "$RENDER" 2>&1 | tail -1 | sed 's/^/  /'
        else
            echo "  FAIL: pitch test did not pass"
            python3 tools/pitchtest.py "$RENDER" 2>&1 | grep FAIL | sed 's/^/    /'
            fail=1
        fi
    else
        echo "  FAIL: mutation check did NOT go red -- the pitch test is not real"
        fail=1
    fi
fi

# ------------------------------------------------------------ alias ---------

# Reported, NOT asserted, and that is deliberate.
#
# An absolute threshold here would be a check that cannot go red, which this
# suite already takes the position is worse than no check at all (see the
# --mutate gate above). Measured: a correct build's worst non-sine case is
# -38 dB, and rebuilding with M64_WT_MIN_RATIO 1 -- tables undersized by a
# factor of sixteen, which is unambiguously broken -- only reaches -32.8. Five
# decibels of separation cannot carry a threshold that is also stable.
#
# The metric is discriminating as a *delta*, which is what tools/aliastest.py
# does when handed a second binary:
#
#     tools/aliastest.py build/render /path/to/reference/render
#
# That is the check to run before and after touching the oscillator. Note it
# reads one channel rather than pitchtest's mono downmix, because two channels
# with independent quantisation errors average about 2 dB cleaner than either
# alone -- so the downmix moves when the pan law changes even though nothing
# about the synth has.
echo
echo "== alias floor (informational) =="
if ! python3 -c "import numpy" 2>/dev/null; then
    echo "  skipped: numpy not available"
else
    # Flute is excluded from the summary: it is a pure sine, so "energy outside
    # the harmonic series" measures nothing but the noise floor, and it reads
    # about -4 dB in every build there has ever been.
    worst=$(python3 tools/aliastest.py "$RENDER" 2>/dev/null \
            | awk 'BEGIN{w=-999} /dB$/ && $0 !~ /Flute/ {v=$NF; sub("dB","",v); if (v+0 > w) w = v+0} END {print w}')
    echo "  worst non-sine case: ${worst} dB   (A/B against a reference binary to regression-test this)"
fi

# ------------------------------------------------- wavetable cache ----------

# This regressed silently once: the cache was gated on refcount > 0, which only
# helps overlapping players, while the case that matters (close song A, open
# song B) drops the count to zero in between and rebuilt every time. It still
# "worked", just 500x slower on the one path a menu uses.
echo
echo "== wavetable cache =="
if [ ${#midis[@]} -eq 0 ]; then
    echo "  skipped: no corpus"
else
    line="$("$RENDER" "${midis[0]}" /dev/null --reinit 8 2>&1)"
    factor=$(sed -n 's/.*(\([0-9]*\)x cheaper).*/\1/p' <<<"$line")
    echo "  $line"
    if [ "${factor:-0}" -lt 50 ]; then
        echo "  FAIL: repeat init is only ${factor:-0}x cheaper; tables are being rebuilt"
        fail=1
    else
        echo "  ok: tables shared across players"
    fi
fi

echo
if [ $fail -eq 0 ]; then echo "PASS"; else echo "FAIL"; fi
exit $fail
