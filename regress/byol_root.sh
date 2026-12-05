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
# byol_root.sh -- a byol root as an install leaves it and a release's tree
# for swmtool fill byol-update, sourced by test_byol_conf.sh,
# test_byol_dhcp.sh, test_byol_lan0.sh, test_vm_boot.sh and
# test_ct_rootless.sh: byol_root tree root [user],
# user marco unless named.
#

# The tree: its VERSION and the man pages the update copies
# (mk/byol-tree.mk).  The root: the service's words and a swm-wl.conf
# without the release's line.
byol_root() {
	mkdir -p "$1/man" "$2/etc/sv/swm-wl" "$2/etc/scrotwmos" \
	    "$2/usr/lib/scrotwmos" || return 1
	echo "0.0.2 2026-11-11" > "$1/VERSION"
	for _m in swm-wl.1 scrotwmctl.1 scrotwmos.7 scrotwmos.conf.5 \
	    swmtool.8 swmtool-answer.5 swm-vmm.8 scrotwmd.8; do
		echo ".Dd $_m" > "$1/man/$_m"
	done
	printf "SWM_USER='%s'\nSWM_KEYBOARD='us'\n" "${3:-marco}" \
	    > "$2/etc/sv/swm-wl/run"
	printf 'modkey = Mod4\n' > "$2/etc/scrotwmos/swm-wl.conf"
}
