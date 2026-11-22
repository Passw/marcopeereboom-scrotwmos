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
# handoff_check.sh -- the boot handoff checks, sourced by the boots that
# carry the real handoff (test_host_boot.sh, verify-appliance-usb.sh).  Each
# function prints why it failed, or nothing.

# handoff_why <boot log>: the handoff (an appended initrd) reached the
# monitor and left the rootfs.  The kernel got an initrd (the stub's
# LoadFile2 is its only source: the signed cmdline has no initrd=),
# unpacked it and freed its pages, with init_on_free on; then the monitor
# consumed it: read, zeroed and unlinked /swm-handoff.  Any other "monitor
# keys:" line is a failure to read, zero or unlink it.  (The EFI stub's own
# "Loaded initrd from LINUX_EFI_INITRD_MEDIA_GUID" line is efi_info, below
# its default loglevel, so it is not on the console.)
handoff_why() {
	_hl="$1.nocr"
	_ok='monitor keys: boot handoff consumed$'
	tr -d '\r' < "$1" > "$_hl"
	if ! grep -aq 'RAMDISK: \[mem ' "$_hl" ||
	    ! grep -aq 'Unpacking initramfs\.\.\.' "$_hl"; then
		echo "the kernel got no handoff initrd"
	elif grep -aqE 'Initramfs unpacking failed|Failed to load initrd' \
	    "$_hl"; then
		echo "the kernel failed the handoff initrd"
	elif ! grep -aq 'Freeing initrd memory: ' "$_hl"; then
		echo "the kernel did not free the initrd pages"
	elif ! grep -aq 'mem auto-init: .*heap free:on' "$_hl"; then
		echo "init_on_free is not on"
	elif grep -a 'monitor keys:' "$_hl" | grep -avq "$_ok"; then
		echo "handoff error: $(grep -a 'monitor keys:' "$_hl" |
		    grep -av "$_ok" | head -1)"
	elif ! grep -aq "$_ok" "$_hl"; then
		echo "the monitor did not consume the handoff"
	fi
	rm -f "$_hl"
}

# ram_why <scan tool> <dump> <espdir> <user> <disk copies> <home copies>:
# count the handoff's secrets in a dump of all guest RAM (qemu_console
# --memdump), then delete the dump.  The password is in SWM_WPASS.  The
# tool rebuilds the stub's payload from the ESP and the credential.
# Asserted:
#   payload 0        no stage kept the handoff whole: not the stub's
#                    archive, the kernel's initrd pages, the rootfs file,
#                    nor the monitor's read buffer;
#   screen+disk 0    the payload's tail is nowhere: the monitor wiped its
#                    disk key, so no struct or buffer holds it next to the
#                    screen hash;
#   master 1, master+screen 1, screen 1
#                    the monitor's own secret struct, and nothing else;
#   disk <copies>    the kernel's own: dm-crypt keeps a mapped device's
#                    raw volume key in its crypt_config (drivers/md/
#                    dm-crypt.c, cc->key), so 1 with swmdata open, 0 with
#                    none.  The monitor's copy is gone.
#   disk+home 0      the payload's tail is nowhere: no buffer holds the
#                    disk key next to the home key;
#   home <copies>    the monitor's own, held for the boot so a session
#                    that restarts opens its home again, and dm-crypt's
#                    while the home is mapped: 2 with a home open, 1 with
#                    none mapped, "-" for a world that has no home blob.
ram_why() {
	_tool=$1; _dump=$2; _esp=$3; _user=$4; _disk=$5; _home=$6
	if [ ! -s "$_dump" ]; then
		echo "no RAM dump"
		return
	fi
	_c=$("$_tool" "$_esp" "$_user" "$_dump" 2>&1)
	_rc=$?
	rm -f "$_dump"
	[ -e "$_dump" ] && echo "the RAM dump was not deleted"
	if [ "$_rc" != 0 ]; then
		echo "handoff_scan failed: $(echo "$_c" | tail -1)"
		return
	fi
	echo "$_c" | sed 's/^/    ram: /' >&2
	_want="payload 0
master+screen 1
screen+disk 0
disk+home 0
master 1
screen 1
disk $_disk
home $_home"
	for _w in payload master+screen screen+disk disk+home master screen \
	    disk home; do
		_got=$(echo "$_c" | awk -v k="$_w" '$1 == k { print $2 }')
		_exp=$(echo "$_want" | awk -v k="$_w" '$1 == k { print $2 }')
		if [ "$_got" != "$_exp" ]; then
			echo "RAM holds $_w x${_got:-?}, want x$_exp"
			return
		fi
	done
}

# decoy_ram_why <scan tool> <dump> <espdir> <user>: a decoy's RAM, scanned
# with another world's credential (SWM_WPASS, <user>'s): none of that
# world's secrets -- not its master, its screen hash or its home key --
# and the one disk key dm-crypt holds for swmdata (D1: the same in every
# world).  Why not, or nothing.  The dump is deleted.
decoy_ram_why() {
	_tool=$1; _dump=$2; _esp=$3; _user=$4
	if [ ! -s "$_dump" ]; then
		echo "no RAM dump"
		return
	fi
	_c=$("$_tool" "$_esp" "$_user" "$_dump" 2>&1)
	_rc=$?
	rm -f "$_dump"
	if [ "$_rc" != 0 ]; then
		echo "handoff_scan failed: $(echo "$_c" | tail -1)"
		return
	fi
	echo "$_c" | sed 's/^/    decoy ram: /' >&2
	for _w in "payload 0" "master 0" "master+screen 0" "screen 0" \
	    "disk 1" "home 0" "disk+home 0"; do
		echo "$_c" | grep -qx "$_w" ||
		    { echo "the decoy's RAM: want '$_w'"; return; }
	done
}
