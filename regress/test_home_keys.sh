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
# test_home_keys.sh -- who can unseal which home key (/home sliced off).
#
# Four worlds provisioned as the stick is (mkkeys -m): A/B (marco, marcob)
# and rescue each with a home of its own, the decoy with none.  Then each
# credential is used the way the stub uses it (keys_open_disk): the A/B
# slots unseal one home key, the one the A/B world was given; rescue unseals
# its own, not the A/B one; the decoy unseals none.  With -c, each A/B
# slot's own sealed config opens to its own dom0.conf; a wrong password
# writes nothing.  Host only: no root, no
# qemu, no disk.
#
# usage: test_home_keys.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MKKEYS="$ROOT/build/regress/mkkeys"
OPEN="$ROOT/build/regress/keys_open_disk"

. "$ROOT/regress/tally.sh"
PLAN=9

[ -x "$MKKEYS" ] && [ -x "$OPEN" ] ||
    skip "no mkkeys or keys_open_disk (make -C regress)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/homekeys.XXXXXX")
chmod 700 "$WORK"
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM HUP
mkdir "$WORK/esp"
for p in a b d r; do echo "payload $p" > "$WORK/$p"; done
# Each slot's world config, which mkkeys seals beside its boot blob.
mkdir "$WORK/conf"
for u in marco marcob decoy rescue; do
	printf 'session_default = host\n# %s\n' "$u" > "$WORK/conf/$u.conf"
	: > "$WORK/conf/$u.fstab"
	printf '%s\n' "$u" > "$WORK/conf/$u.hostname"
done

# World 1 is A/B, 2 the decoy, 3 rescue.  Homes for 1 and 3 only.
if env SWM_CONFDIR="$WORK/conf" \
    SWM_DISK_OUT="$WORK/disk.dump" \
    SWM_WPASS1=passwd-a SWM_WPASS2=passwd-b SWM_WPASS3=passwd-d SWM_WPASS4=passwd-r \
    SWM_HOME_OUT1="$WORK/ab.home.key" SWM_HOME_OUT3="$WORK/rescue.home.key" \
    "$MKKEYS" -m "$WORK/esp/keys.wrap" "$WORK/esp" \
    marco,marcob "$WORK/a,$WORK/b" decoy "$WORK/d" rescue "$WORK/r" \
    > "$WORK/mkkeys.out" 2>&1; then
	pass "mkkeys provisions four worlds, two homes"
else
	sed 's/^/    /' "$WORK/mkkeys.out"
	fail "mkkeys could not provision the worlds"
	tally_done
fi
# mkkeys names a slot's config blob only after it opened and parsed it
# with the master it unwrapped with that slot's own credential.
_n=0
for u in marco marcob decoy rescue; do
	grep -q "^mkkeys: config blob for '$u' -> " "$WORK/mkkeys.out" &&
	    _n=$((_n + 1))
done
if [ "$_n" -eq 4 ]; then
	pass "each slot's config blob opens under its world's master"
else
	fail "a slot's config blob is missing or does not open"
fi

# <user> <password>: unseal that world's disk and home keys into $WORK/<user>.*
unseal() {
	SWM_WPASS="$2" "$OPEN" "$WORK/esp" "$1" "$WORK/$1.disk" \
	    "$WORK/$1.home" > "$WORK/$1.out" 2>&1
}

unseal marco passwd-a && unseal marcob passwd-b &&
    cmp -s "$WORK/marco.home" "$WORK/ab.home.key" &&
    cmp -s "$WORK/marcob.home" "$WORK/ab.home.key" &&
    pass "slot A and slot B unseal the A/B world's home key" ||
    fail "the A/B slots do not both unseal the A/B home key"

unseal rescue passwd-r && cmp -s "$WORK/rescue.home" "$WORK/rescue.home.key" &&
    ! cmp -s "$WORK/rescue.home" "$WORK/ab.home.key" &&
    pass "rescue unseals its own home key, not the A/B one" ||
    fail "rescue does not unseal its own home key, or holds the A/B one"

if unseal decoy passwd-d || [ -e "$WORK/decoy.home" ]; then
	fail "the decoy unsealed a home key"
else
	pass "the decoy unseals no home key"
fi

# Every world opens swmdata (D1): the disk key is one.
cmp -s "$WORK/marco.disk" "$WORK/decoy.disk" &&
    cmp -s "$WORK/marco.disk" "$WORK/rescue.disk" &&
    pass "every world unseals the one disk key (D1)" ||
    fail "the worlds do not share the disk key"

# -c: a slot's own sealed config, opened the stub's way, is the dom0.conf
# it was given -- A's is A's and B's is B's, one master -- so a verifier
# learns the random image names the slot opens from it.
SWM_WPASS=passwd-a "$OPEN" -c "$WORK/esp" marco "$WORK/marco.conf" \
    > "$WORK/marco.c.out" 2>&1 &&
    SWM_WPASS=passwd-b "$OPEN" -c "$WORK/esp" marcob "$WORK/marcob.conf" \
    > "$WORK/marcob.c.out" 2>&1 &&
    cmp -s "$WORK/marco.conf" "$WORK/conf/marco.conf" &&
    cmp -s "$WORK/marcob.conf" "$WORK/conf/marcob.conf" &&
    ! cmp -s "$WORK/marcob.conf" "$WORK/conf/marco.conf" &&
    pass "-c writes each A/B slot's own dom0.conf" ||
    fail "-c did not write the slot's own dom0.conf"

if SWM_WPASS=passwd-b "$OPEN" -c "$WORK/esp" marco "$WORK/wrong.conf" \
    > "$WORK/wrong.c.out" 2>&1 || [ -e "$WORK/wrong.conf" ]; then
	fail "-c opened a config with another slot's password"
else
	pass "-c with a wrong password writes nothing"
fi

# mkkeys' test dump is the key the stub's way opens: a round trip.
cmp -s "$WORK/disk.dump" "$WORK/marco.disk" &&
    pass "mkkeys dumps the disk key the worlds unseal" ||
    fail "the dumped disk key is not the one the worlds unseal"

tally_done
