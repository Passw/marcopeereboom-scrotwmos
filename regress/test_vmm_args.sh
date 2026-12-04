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

#
# test_vmm_args.sh -- swm-vmm's options for whole devices, -C, -V and -A,
# each refusal before the VM exists, with exit 1 and its line: -V without
# -C or -A, -C without the others, -A alone; -V five times or two on one
# descriptor; -A with nine functions, or not 0000:bb:dd.f; -V with any
# -G, none, nctx or venus; a descriptor of stdio, two options on one
# file, a container open read-only; -p, the ttvm, without -f or with -G,
# and -r, its read-only disk, open read-write; -r without -p, a
# disposable's root, with -b, -H or -W; -X, not an option; -Y, the gfx
# VM's slots' devices, without -W, not n:rfd:ffd:efd, a slot past 4 or
# twice, three slots of four, an end that is not a pipe; the GPU devices' state in .bss, not the binary
# (.data under 1 MiB).  And no mlock, mlockall or MAP_LOCKED anywhere in
# vmm/: the map's pin is the only one, so RLIMIT_MEMLOCK set to guest RAM
# is exact.  No KVM, no VFIO and no kernel needed.
#
# usage: test_vmm_args.sh swm-vmm

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=45

[ $# -eq 1 ] || { echo "usage: test_vmm_args.sh swm-vmm" >&2; exit 1; }
VMM=$1

echo "=== swm-vmm's whole-GPU options ==="

[ -x "$VMM" ] || skip "no $VMM (make vmm)"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmmargs.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

FN=0000:01:00.0
NINE="$FN,0000:01:00.1,0000:01:00.2,0000:01:00.3,0000:01:00.4"
NINE="$NINE,0000:01:00.5,0000:01:00.6,0000:01:00.7,0000:01:00.7"

# refused <what> <line> <args...>: exit 1, its line on stderr.  Fds 7 and
# 8 are /dev/null read-write, 9 another.
refused() {
	_what=$1
	_line=$2
	shift 2
	timeout 30 "$VMM" "$@" -t 1 7<> /dev/null 8<> "$WORK/b" \
	    9<> "$WORK/c" < /dev/null > "$WORK/out" 2> "$WORK/err"
	_rc=$?
	if [ "$_rc" -eq 1 ] && grep -qF -- "$_line" "$WORK/err"; then
		pass "$_what"
	else
		fail "$_what" "exit $_rc: $(tail -1 "$WORK/err")"
	fi
}

: > "$WORK/b"
: > "$WORK/c"
TOGETHER="-C, -V and -A go together"
refused "-V without -C or -A" "$TOGETHER" -V 8
refused "-U without the GPU" "-U needs the GPU" -U
refused "-C and -V without -A" "$TOGETHER" -C 7 -V 8
refused "-A alone" "$TOGETHER" -A "$FN"
refused "-A with nine functions" "-A $NINE: more than 8 functions" \
    -C 7 -V 8 -A "$NINE"
refused "-V five times" "-V: more than 4 groups" \
    -C 7 -V 8 -V 9 -V 8 -V 9 -V 8 -A "$FN"
refused "two -V on one descriptor" "-V 8 and -V 8 name the same file" \
    -C 7 -V 8 -V 8 -A "$FN,0000:02:00.0"
refused "-A not 0000:bb:dd.f" "not 0000:bb:dd.f" -C 7 -V 8 -A 01:00.0
refused "-V with -G none" "-V takes no -G" -C 7 -V 8 -A "$FN" -G none
refused "-V with -G nctx" "-V takes no -G" -C 7 -V 8 -A "$FN" -G nctx
refused "-V with -G venus" "-V takes no -G" -C 7 -V 8 -A "$FN" -G venus
refused "-C on stdio" "-C 2: stdio is not an option" -C 2 -V 8 -A "$FN"
refused "-V on stdio" "-V 0: stdio is not an option" -C 7 -V 0 -A "$FN"
refused "-C and -V one descriptor" "-C 7 and -V 7 name the same file" \
    -C 7 -V 7 -A "$FN"

# -X, a mode of a VMM with a whole GPU and no DMA map, is gone: a usage
# error, as any option the VMM does not take.
refused "-X: not an option" "usage: swm-vmm" -X -C 7 -V 8 -A "$FN" -f 9
refused "the usage names -S, -Q and -H" \
    "[-s fd -g gid [-S peers]] [-n fd [-N ip]] [-Q fd [-H fd]] |" -X

# ttvm: a bus, nothing of a screen; its read-only disk its own,
# a descriptor open read-only.
refused "-p without -f" "-p needs -f" -p
refused "-p with -G" "-p takes no -G" -p -f 9 -G none
refused "-r open read-write" "-r 8: not read-only" -p -f 9 -r 8
refused "-r with -b" "-r takes no -b or -H without -p" -b 9 -r 8
refused "-r with -H" "-r takes no -b or -H without -p" -H 9 -r 8
refused "-W with -r" "-W takes no -b or -r" -W 9 -r 8
# A session VM's quiesce: its disk alone.
QNO="-Q needs -b or -x and takes no -p, -T or -W"
refused "-Q without -b" "$QNO" -Q 9
refused "-Q with -W" "$QNO" -Q 9 -W 7 -b 8
# The hot-plug slot: let go through PID 1, so -Q too.
refused "-H without -Q" "-H needs -Q" -H 9 -b 8
# A disk VM: /dev/fuse its bus, its disk the hot-plug one, as its user's.
U="-u a:500000:500000"
refused "-x with -f" "-x takes no -f, -b, -r, -p, -T, -W or -O" \
    -x 7 -f 9 $U -Q 9 -H 8
refused "-x with -b" "-x takes no -f, -b, -r, -p, -T, -W or -O" \
    -x 7 -b 8 $U -Q 9 -H 8
refused "-x with -G" "-x takes no -G, -R, -E, -U, -n, -N, -s, -g, -S" \
    -x 7 -G none $U -Q 9 -H 8
refused "-x without -u" "-x needs -u and -H" -x 7 -Q 9 -H 8
refused "-x without -H" "-x needs -u and -H" -x 7 $U -Q 9
# The device VM: its groups, a bus and a port with no address, none of
# another VM's devices, and no share.
refused "-O without -V" "-O needs -V" -O
refused "-O with -T" "-O takes no -T, -W or -p" -O -T 9
refused "-O with -G" "-O takes no -G, -R, -E or -U" -O -G none
refused "-O with -N" "-O takes no -N, -s, -g or -S" -O -N ip=1
refused "-O with -b" "-O takes no -b or -u" -O -b 8
# dev.vm's link: the net VM's alone.
refused "-L without -T" "-L needs -T" -L

# A container open for reading alone is not one the VMM can use.
timeout 30 "$VMM" -C 6 -V 8 -A "$FN" -t 1 6< /dev/null 8<> "$WORK/b" \
    < /dev/null > "$WORK/out" 2> "$WORK/err"
_rc=$?
if [ "$_rc" -eq 1 ] && grep -qF -- "-C 6: not read-write" "$WORK/err"; then
	pass "-C open read-only"
else
	fail "-C open read-only" "exit $_rc: $(tail -1 "$WORK/err")"
fi

# The gfx VM's slots' devices: -Y with -W, each slot once, all four.
Y4="-Y 1:7:7:7 -Y 2:7:7:7 -Y 3:7:7:7 -Y 4:7:7:7"
refused "-Y without -W" "-Y needs -W" -Y 1:7:7:7 -Y 2:7:7:7 -Y 3:7:7:7 \
    -Y 4:7:7:7
refused "-Y not n:rfd:ffd:efd" "-Y 1:7:7:: not n:rfd:ffd:efd" -W 9 -Y 1:7:7:
refused "-Y slot 5" "-Y 5:7:7:7: slot 5 of 4" -W 9 -Y 5:7:7:7
refused "-Y slot 1 twice" "-Y 1:7:7:7: slot 1 twice" -W 9 -Y 1:7:7:7 \
    -Y 1:7:7:7
refused "-Y three slots" "-Y: 3 slots of 4; every slot or none" -W 9 \
    -Y 1:7:7:7 -Y 2:7:7:7 -Y 3:7:7:7
timeout 30 "$VMM" -W 9 $Y4 -t 1 7<> /dev/null 9<> "$WORK/c" \
    < /dev/null > "$WORK/out" 2> "$WORK/err"
_rc=$?
if [ "$_rc" -eq 1 ] && grep -qF -- "-Y 7: not write-only" "$WORK/err"; then
	pass "-Y's end pipe open read-write"
else
	fail "-Y's end pipe open read-write" "exit $_rc: $(tail -1 "$WORK/err")"
fi

# The GPU devices' state is zeroed, so the binary does not carry it.
if command -v size > /dev/null 2>&1; then
	D=$(size -A "$VMM" | awk '$1 == ".data" { print $2 }')
	if [ -n "$D" ] && [ "$D" -lt 1048576 ]; then
		pass "swm-vmm's .data under 1 MiB ($D bytes)"
	else
		fail "swm-vmm's .data under 1 MiB" "${D:-no .data} bytes"
	fi
else
	skip_note "no size(1)" 1
fi

# The pin is the map's alone.
if grep -rnE '\bmlock(all|2)?\b|MAP_LOCKED' "$ROOT/vmm" \
    --include='*.c' --include='*.h' > "$WORK/grep"; then
	fail "no mlock, mlockall or MAP_LOCKED in vmm/" \
	    "$(head -3 "$WORK/grep")"
else
	pass "no mlock, mlockall or MAP_LOCKED in vmm/"
fi

tally_done
