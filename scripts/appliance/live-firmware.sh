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
# live-firmware.sh -- the stick's firmware: of the firmware packages the live
# tree installed (linux-firmware-network, wireless-regdb), only the files the
# stick's NIC and radio drivers ask for -- every MODULE_FIRMWARE name in the
# net VM kernel's modules.builtin.modinfo, the same drivers installer.fragment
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
# Intel's Wi-Fi by family, as installer/firmware.c's fw_family_find: a
# declared iwlwifi-<mac>-<step>-<rf>-<step>-c<core>.ucode is its family;
# of it, for each MAC stepping, the highest core no higher than the
# declared one, and the .pnvm (iwlwifi asks the card's own stepping from
# its highest core down and loads the first it finds; a Meteor Lake laptop's BE200 is
# b0, c101 to c106 in Void's package, a0 c107 declared: c106 is kept).
sed -n 's/^\(iwlwifi-[a-z0-9]*-\)[a-z0-9][a-z0-9]\(-.*\)-c\([0-9][0-9]*\)\.ucode$/\1 \2 \3/p' \
    "$T" > "$T.fam"
find . -maxdepth 1 \( -type f -o -type l \) | sed 's|^\./||; s/\.zst$//; s/\.xz$//' |
    awk 'NR == FNR { pre[++n] = $1; rest[n] = $2; core[n] = $3; next }
	{
		for (i = 1; i <= n; i++) {
			if (index($0, pre[i]) != 1)
				continue;
			t = substr($0, length(pre[i]) + 3)
			if (t == rest[i] ".pnvm") {
				print
				break
			}
			if (index(t, rest[i] "-c") != 1)
				continue
			c = substr(t, length(rest[i]) + 3)
			if (c !~ /^[0-9]+\.ucode$/)
				continue
			sub(/\.ucode$/, "", c)
			k = i " " substr($0, length(pre[i]) + 1, 2)
			if (c + 0 <= core[i] + 0 && (!(k in best) ||
			    c + 0 > best[k] + 0)) {
				best[k] = c
				name[k] = $0
			}
			break
		}
	}
	END { for (k in name) print name[k] }' "$T.fam" - >> "$T"
rm -f "$T.fam"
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
