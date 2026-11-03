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
# live-firmware.sh -- the stick's firmware
# #open-devroute): of the firmware packages the live tree installed
# (linux-firmware-network, wireless-regdb), only the files the stick's
# NIC and radio drivers ask for -- every MODULE_FIRMWARE name in the net
# VM kernel's modules.builtin.modinfo, the same drivers installer.fragment
# states -- each as it is or compressed, and regulatory.db with its
# signature.  The rest removed; what is kept said.
#
# usage: sh scripts/appliance/live-firmware.sh <live root> \
#            <modules.builtin.modinfo>
set -eu

die() { echo "live-firmware: $*" >&2; exit 1; }

[ $# -eq 2 ] || die "usage: live-firmware.sh <live root> <modinfo>"
FW=$1/usr/lib/firmware
[ -d "$FW" ] || die "no $FW"
[ -s "$2" ] || die "no $2 (make kernel)"
T=$(mktemp)
trap 'rm -f "$T"' EXIT
{
	tr '\0' '\n' < "$2" | sed -n 's/^[A-Za-z0-9_]*\.firmware=//p'
	echo regulatory.db
	echo regulatory.db.p7s
} | sort -u > "$T"
grep -q -v -E '^[A-Za-z0-9_.+/-]+$' "$T" && die "a name it will not keep"
cd "$FW"
# A link kept keeps its target: linux-firmware names one file by several.
find . -type l | sed 's|^\./||' | while read -r f; do
	n=${f%.zst}
	n=${n%.xz}
	grep -qxF "$n" "$T" || continue
	t=$(realpath --relative-to=. "$f") || die "$f: a link to nothing"
	t=${t%.zst}
	echo "${t%.xz}" >> "$T"
done
find . -type f -o -type l | sed 's|^\./||' | while read -r f; do
	n=${f%.zst}
	n=${n%.xz}
	if grep -qxF "$n" "$T"; then
		continue
	fi
	rm -f "$f"
done
find . -depth -type d -empty -delete
kept=$(find . -type f | wc -l)
[ -f regulatory.db ] && [ -f regulatory.db.p7s ] ||
    die "no regulatory.db with its signature"
[ "$kept" -gt 2 ] || die "no card's firmware kept"
echo "live-firmware: $kept files kept, $(du -sh . | cut -f1)"
