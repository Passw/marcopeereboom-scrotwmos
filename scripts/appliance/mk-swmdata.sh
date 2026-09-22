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
# mk-swmdata.sh -- make a world's /swmdata data disk (a labelled XFS image).
#
# A world's persistent user data lives on its own swmdata disk (A and B share
# one; rescue and decoy each get their own).  The dom0 mounts it rw at /srv/work
# and the container binds it to /home/work.  This makes an empty XFS image with
# a label so it can be found by label (and identified in the guest).
#
# usage: sh scripts/appliance/mk-swmdata.sh <label> [out.img] [size]
#   e.g. sh scripts/appliance/mk-swmdata.sh swmdata-ab ~/swmdata-ab.img 512M
set -eu

LABEL=${1:?usage: mk-swmdata.sh <label> [out.img] [size]}
_home=$HOME; [ -n "${SUDO_USER:-}" ] && _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
# An empty home (system account, empty passwd field) would put OUT at / and
# reformat a root-level image -- refuse rather than write to the filesystem root.
[ -n "$_home" ] || { echo "mk-swmdata: cannot resolve home for ${SUDO_USER:-$USER}; pass out.img" >&2; exit 1; }
OUT=${2:-$_home/$LABEL.img}
SIZE=${3:-512M}

command -v mkfs.xfs >/dev/null 2>&1 || { echo "mk-swmdata: need mkfs.xfs" >&2; exit 1; }
# XFS labels are max 12 bytes.
[ "${#LABEL}" -le 12 ] || { echo "mk-swmdata: label '$LABEL' > 12 bytes (XFS limit)" >&2; exit 1; }

# A swmdata disk holds a world's PERSISTENT user data -- never silently
# reformat an existing one.  MK_SWMDATA_REBUILD=1 lifts the refusal so
# re-creation stays scriptable but is always deliberate (mirrors mkvolume).
[ -e "$OUT" ] && [ -z "${MK_SWMDATA_REBUILD:-}" ] && \
    { echo "mk-swmdata: $OUT exists; set MK_SWMDATA_REBUILD=1 to reformat (DESTROYS its data)" >&2; exit 1; }

rm -f "$OUT"
truncate -s "$SIZE" "$OUT"
# mkfs.xfs on a regular file needs no root or loop device.
mkfs.xfs -q -L "$LABEL" "$OUT" >/dev/null
[ -n "${SUDO_USER:-}" ] && chown "$SUDO_USER" "$OUT" 2>/dev/null || true
echo "mk-swmdata: $OUT ($SIZE, XFS, label=$LABEL)"
