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
# test_kcfg_loader.sh -- the two kernels a loader starts take no command
# line and no initrd from the firmware.  swminstall offers no initrd and
# refuses a foreign provider (bin/swmstub/initrd.c); the stub offers its
# own alone.  The kernel would still read an initrd= from the loaded
# image's LoadOptions: CMDLINE_OVERRIDE, the host fragment's, is what
# makes it read none.  kconfig-check.sh holds each built .config to the
# fragments; this holds the fragments to the rule, so the line cannot go
# unnoticed.  The installer is merged over the host (Makefile, kover).
#
# usage: test_kcfg_loader.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=3

K="$ROOT/kernel"
for _s in CMDLINE_BOOL CMDLINE_OVERRIDE; do
	if grep -qx "CONFIG_$_s=y" "$K/host.fragment"; then
		pass "the host fragment states CONFIG_$_s=y"
	else
		fail "the host fragment does not state CONFIG_$_s=y"
	fi
done

# Neither the host's per-arch fragments nor the installer's, merged
# after it, turns either off.
_off=$(grep -HE '^(# CONFIG_CMDLINE_(BOOL|OVERRIDE) is not set|CONFIG_CMDLINE_(BOOL|OVERRIDE)=[^y])' \
    "$K"/host.fragment* "$K/installer.fragment" 2> /dev/null)
if [ -z "$_off" ] && [ -r "$K/installer.fragment" ]; then
	pass "no host or installer fragment turns the override off"
else
	printf '%s\n' "$_off" | sed 's/^/    /'
	fail "a host or installer fragment turns the override off"
fi

tally_done
