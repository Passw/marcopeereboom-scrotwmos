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
# test_vm_panic.sh -- a guest's panic ends the VM while its console is
# busy (doc/design-vm-pci.md, decision 14; kernel/patches/0004).  The
# guest-std blob boots, said to be the tree's (-B), so its console is
# hvc0, with an initramfs of one program, regress/panic_client.c as
# /init, on 8 vcpus: a child writes to hvc0 without pause and PID 1
# ends, so the kernel panics with another CPU in the console driver's
# send.  panic=-1 must end the VM, exit 4, the guest asking to reboot,
# inside the -t bound, whose expiry is exit 0.
#
#   1. Five boots, our stdout read as it comes: each exits 4, each log
#      has the panic's line, and each has /init's first line, which it
#      writes to its fd 1 with no check: the kernel opened hvc0 as
#      /init's stdout (kernel/patches/0006).
#   2. Three boots whose stdout is not read for 3 seconds: the vcpus
#      that write to the console wait in write(2), each with the
#      driver's lock held in the guest, while the panic prints and
#      stops the CPUs.  Each still exits 4.
#
# Needs /dev/kvm, cpio, panic_client and the guest-std blob (make kernel).
#
# usage: test_vm_panic.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=4

VMM="$ROOT/build/vmm/swm-vmm"
CLIENT="$ROOT/build/regress/panic_client"
PANIC="Kernel panic - not syncing: Attempted to kill init"
HELLO="panic_client: writer starting"

echo "=== VM panic tests ==="

[ -e /dev/kvm ] || skip "no /dev/kvm"
[ -x "$VMM" ] || skip "no $VMM (make vmm)"
[ -x "$CLIENT" ] || skip "no panic_client"
command -v cpio > /dev/null 2>&1 || skip "no cpio (the client's initramfs)"
[ -f "$ROOT/build/kernel/index" ] || skip "no kernel artifacts (make kernel)"
BLOB=$(awk '$1 == "guest-std" { print $4; exit }' "$ROOT/build/kernel/index")
BLOBFILE="$ROOT/build/kernel/$BLOB"
[ -n "$BLOB" ] && [ -f "$BLOBFILE" ] ||
    skip "no guest-std blob in the index (make kernel)"
for _p in "$ROOT"/kernel/patches/*.patch; do
	[ "$_p" -nt "$ROOT/build/kernel/.indexed-guest-std" ] &&
	    skip "the blob is older than $(basename "$_p") (make kernel)"
done

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmpanic.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

mkdir "$WORK/rd"
cp "$CLIENT" "$WORK/rd/init"
(cd "$WORK/rd" && echo init | cpio --quiet -o -H newc -R 0:0) \
    > "$WORK/client.cpio" || skip "cpio could not write the initramfs"
KSUM=$(sha256sum "$BLOBFILE" | cut -d' ' -f1)
ISUM=$(sha256sum "$WORK/client.cpio" | cut -d' ' -f1)

# boot <name> <seconds unread>: the blob and the client, 8 vcpus, a 20
# second bound; the guest's console in <name>.out, read only after the
# given seconds, the VMM's own words in <name>.err, its exit in
# <name>.rc.
boot() {
	{
		timeout 60 "$VMM" -k 8 -B -K "$KSUM" -i 7 -I "$ISUM" -c 8 \
		    -t 20 8< "$BLOBFILE" 7< "$WORK/client.cpio" < /dev/null \
		    2> "$WORK/$1.err"
		echo $? > "$WORK/$1.rc"
	} | { sleep "$2"; tr -d '\r' > "$WORK/$1.out"; }
}

# 1. Read as it comes.
_rc=0 _line=0 _init=0
for _n in 1 2 3 4 5; do
	boot "free$_n" 0
	[ "$(cat "$WORK/free$_n.rc")" = 4 ] && _rc=$((_rc + 1))
	grep -qF -- "$PANIC" "$WORK/free$_n.out" && _line=$((_line + 1))
	grep -qF -- "$HELLO" "$WORK/free$_n.out" &&
	    ! grep -qE "no console port in|unable to open an initial console" \
	    "$WORK/free$_n.out" &&
	    _init=$((_init + 1))
done
if [ $_rc = 5 ]; then
	pass "a panic with hvc0 busy on another CPU ends the VM, exit 4, 5 of 5"
else
	fail "a panic with hvc0 busy did not end the VM, exit 4 in $_rc of 5"
	tail -3 "$WORK/free1.err" | sed 's/^/    /'
fi
if [ $_line = 5 ]; then
	pass "the panic's line is in the log, 5 of 5"
else
	fail "the panic's line is in the log in $_line of 5"
fi
# /init's first line, written to its fd 1: the kernel opened hvc0 for it,
# the console port being up before /init on every boot
# (kernel/patches/0006).
if [ $_init = 5 ]; then
	pass "/init's stdout is hvc0: its first line is in the log, 5 of 5"
else
	fail "/init's first line is in the log in $_init of 5"
fi

# 2. Stdout unread for 3 seconds.
_rc=0
for _n in 1 2 3; do
	boot "stall$_n" 3
	[ "$(cat "$WORK/stall$_n.rc")" = 4 ] && _rc=$((_rc + 1))
done
if [ $_rc = 3 ]; then
	pass "with stdout unread, the panic still ends the VM, exit 4, 3 of 3"
else
	fail "with stdout unread, exit 4 in $_rc of 3"
	tail -3 "$WORK/stall1.err" | sed 's/^/    /'
fi

tally_done
