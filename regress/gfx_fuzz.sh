#!/bin/sh
#
# Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#
# gfx_fuzz.sh -- make check-gfx-fuzz (doc/design-vmm-gfx.md, "The
# fuzzers"): fuzz_vgfx_race on this box's GPU at a fixed seed and
# count, from its corpus.  Then each fix proved: fuzz_vgfx_race_unmap,
# the same with virglrenderer's 9368c896 undone, on the seed that writes
# the shared page's response offset before the context's end, must find
# the unmap that commit fixed; and where the row has Venus,
# fuzz_vgfx_race_dupid, with the patch's object removal undone, on the
# seed that makes two buffers of one id and ends the context, must find
# the use after free that line fixed.  All are linked against the musl
# root's libc and run with its loader, as the user.  The fuzzer itself
# decides whether this box's GPU is a row it runs on, and says so and
# stops if not.  Run so, a report names the loader (libc.so) as the
# program: its offsets are the fuzzer's own, for addr2line -e on it.
#
#	gfx_fuzz.sh musl-root fuzz-dir scratch-dir

set -u

RUNS=2000			# inputs in all, the corpus's included
root=$1
dir=$2
out=$3
ld=$root/usr/lib/libc.so
corpus=$(cd "$(dirname "$0")" && pwd)/fuzz_vgfx_race.corpus

# The root's loader, and its libraries: libstdc++ and libgcc_s beside libc.
run() {
	"$ld" --library-path "$root/usr/lib" "$@"
}

# A fix undone, $1, on its seed $2: the run must fail, its log saying $3.
undone() {
	echo "=== fuzz_vgfx_race_$1: the fix undone, on $2 ==="
	run "$dir/fuzz_vgfx_race_$1" -artifact_prefix="$out/$1-" \
	    "$corpus/$2" > "$out/$1.log" 2>&1
	rc=$?
	if [ $rc -ne 0 ] && grep -q "$3" "$out/$1.log"; then
		echo "  ok: found"
		return 0
	fi
	echo "FAIL: fuzz_vgfx_race_$1: exit $rc, '$3' not found" \
	    "(the log: $out/$1.log)"
	return 1
}

[ -n "$out" ] || exit 2
rm -rf "$out"
mkdir -p "$out/corpus" || exit 1
for f in "$dir/fuzz_vgfx_race" "$dir/fuzz_vgfx_race_unmap" \
    "$dir/fuzz_vgfx_race_dupid" "$ld"; do
	[ -x "$f" ] || { echo "gfx_fuzz: $f: not built" >&2; exit 1; }
done

echo "=== fuzz_vgfx_race: seed 1, $RUNS inputs ==="
run "$dir/fuzz_vgfx_race" -seed=1 -runs=$RUNS -max_len=65536 \
    -timeout=60 -artifact_prefix="$out/" "$out/corpus" "$corpus" \
    > "$out/race.log" 2>&1
rc=$?
if grep -q '^SKIP: ' "$out/race.log"; then
	grep '^SKIP: ' "$out/race.log"
	exit 0
fi
grep '^fuzz_vgfx_race: \|^#[0-9]*[[:space:]]*DONE' "$out/race.log"
if [ $rc -ne 0 ]; then
	echo "FAIL: fuzz_vgfx_race: exit $rc (the log: $out/race.log)"
	grep -m 20 'fuzz_vgfx_race: \|ERROR\|SUMMARY\|runtime error' \
	    "$out/race.log"
	exit 1
fi
echo "  ok: no report"

undone unmap nctx_unmap 'unmapped by another size' || exit 1
if ! grep -q '^fuzz_vgfx_race: .* and Venus$' "$out/race.log"; then
	echo "SKIP: fuzz_vgfx_race_dupid: this box's row has no Venus"
	exit 0
fi
undone dupid venus_dupid 'ERROR: AddressSanitizer: heap-use-after-free' ||
    exit 1
exit 0
