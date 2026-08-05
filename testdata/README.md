# Test corpus

28 Standard MIDI Files used as midi64's reference corpus. Released under
[CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/) — public domain dedication, no
attribution required, which is why they can live in this repository rather than being fetched.

They are committed so that a fresh clone can run `make test` and build a demo ROM with music in
it, with no setup step. See [docs/CORPUS.md](../docs/CORPUS.md) for a full breakdown of what they
contain — and, more usefully, what they do **not** exercise.

> Provenance is not recorded here because it was not known when the files were added. If you know
> where this set came from, add the source link — CC0 requires no attribution, but a pointer back
> is worth having when a file turns out to be malformed and the question is whether it is the
> file or the parser.

## Adding your own

Drop any `.mid` file in this directory. Both the test suite and the demo ROM pick up everything
matching `*.mid` automatically — the ROM's filesystem is assembled by the `fsroot` rule in the
Makefile, which also squeezes spaces out of the packed names.

Removing every file here is supported: the corpus checks in `tools/hosttest.sh` skip rather than
fail, and the ROM builds with an empty song list.
