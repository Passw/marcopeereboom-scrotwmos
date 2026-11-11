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
# The installed disk actually boots: swmtool install writes a file
# standing in for a disk, and we boot it under qemu/OVMF.  byol's boot
# stub asks the login over the serial console (the qemu_console C
# driver), and its key opens the root at dracut with no question; rescue
# boots the kernel it picks; a wrong password is refused -- proving the
# encrypted image really unlocks and boots OUR install, not just that the
# on-disk artifacts look right.
#
# The install is a byol (the Void base, its kernel and byol's boot stub,
# filled by swmtool fill byol from a byol tree made here).
# serial_console is a real install answer, so nothing is tampered with
# after the install.  swm-wl itself does not composite headless (no
# VT/DRM to observe here); that is proven on real glass, not in this
# test.
#
# Test box only: root, the Void toolchain, a repo, /dev/kvm and the edk2
# firmware -- each a clean skip when absent.
#
# usage: sh test_boot.sh
#   env: MIRROR  the repo the install fetches from (default the
#                installer's, repo-fastly.voidlinux.org)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
DRIVER="$ROOT/build/regress/qemu_console"
OVMF=/usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS=/usr/share/qemu/edk2-i386-vars.fd
BOOT_SECS="${BOOT_SECS:-90}"
CRYPT_PASS="correct horse battery staple"

. "$ROOT/regress/tally.sh"
. "$ROOT/regress/repo_check.sh"
PLAN=5

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
# byol's tree, the one list (mk-byol-tree.sh): its binaries built.
for _b in bin/swm-wl/swm-wl bin/scrotwmctl/scrotwmctl agent/scrotwmd \
    static/swmtool vmm/swm-vmm; do
	[ -x "$ROOT/build/$_b" ] ||
	    skip "no built $_b (make && make vmm && make swmtool-static)"
done
[ -f "$ROOT/build/kernel/index" ] || skip "no guest blob (make kernel)"
sudo -n true 2>/dev/null || skip "no passwordless sudo"
[ -e /dev/kvm ] || skip "no /dev/kvm"
command -v qemu-system-x86_64 > /dev/null 2>&1 || skip "no qemu"
[ -x "$DRIVER" ] || skip "no qemu_console driver (make -C regress)"
[ -f "$OVMF" ] && [ -f "$OVMF_VARS" ] || skip "no edk2 firmware"
for t in losetup sfdisk mkfs.vfat mkfs.xfs xbps-install chroot cryptsetup \
    openssl; do
	command -v "$t" > /dev/null 2>&1 || skip "no $t"
done
repo_reachable || skip "no reachable xbps repo"

# byol's one password: the login's hash in the answer, the password itself
# by env to the install, which checks the one is the other's.
# SHA512crypt at the install's cost (INSTALL_HASH_ROUNDS), as the wizard's.
_salt="rounds=1000000\$$(openssl rand -hex 8)"
CRYPT_HASH=$(printf '%s\n' "$CRYPT_PASS" |
    openssl passwd -6 -salt "$_salt" -stdin) ||
    skip "openssl passwd -6 failed"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/boot.XXXXXX")
LOOP=""
QPID=""

cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	[ -n "$QPID" ] && kill "$QPID" 2>/dev/null || true
	sudo -n umount -R "$WORK"/target-* 2>/dev/null || true
	# A crypt install that died mid-way can leave the mapper open, holding
	# the loop device; close it (named by its partition) before detaching.
	# Every partition's, not one number: the root is p3, after the swap.
	if [ -n "$LOOP" ]; then
		for _m in /dev/mapper/swmroot-"${LOOP#/dev/}"p*; do
			[ -e "$_m" ] && sudo -n cryptsetup close \
			    "${_m#/dev/mapper/}" 2>/dev/null
		done
	fi
	[ -n "$LOOP" ] && sudo -n losetup -d "$LOOP" 2>/dev/null || true
	# The install rbinds host /dev,/proc,/sys under a target; never rm
	# while a mount remains, or rm -rf would recurse into real /dev.
	if grep -q " $WORK" /proc/mounts 2>/dev/null; then
		echo "test_boot: WARNING: mounts remain under $WORK; not rm'ing" >&2
		grep " $WORK" /proc/mounts >&2 || true
		return
	fi
	sudo -n rm -rf "$WORK" 2>/dev/null || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# byol's tree, made here as the release makes it, never in the checkout's
# build/.  One that fails stops the suite: an install from whatever is
# lying around would prove the wrong binary.
sh "$ROOT/scripts/appliance/mk-byol-tree.sh" "$WORK/release/byol" ||
    { fail "mk-byol-tree.sh failed"; exit 1; }

# build_image <tag> <img> <hostname> -- writes an answer, installs onto a
# fresh loop-backed image, detaches the loop.  Returns 0 on a completed
# install.  The password is passed by env, never on argv; the answer holds
# its hash, as the login's.
build_image() {
	_tag=$1; _img=$2; _host=$3
	_target="$WORK/target-$_tag"
	_ans="$WORK/answer-$_tag"
	_ilog="$WORK/install-$_tag.log"
	mkdir -p "$_target"

	truncate -s 8G "$_img"
	LOOP=$(sudo -n losetup -fP --show "$_img") || return 1

	{
		printf 'base = byol\n'
		printf 'keyboard = us\n'
		printf 'disk = %s\n' "$LOOP"
		printf 'hostname = %s\n' "$_host"
		printf 'user = marco\n'
		printf 'password_hash = %s\n' "$CRYPT_HASH"
		printf 'timezone = UTC\n'
		[ -z "${MIRROR:-}" ] || printf 'repo = %s\n' "$MIRROR"
		printf 'serial_console = ttyS0,115200\n'
		printf 'swap = 1G\n'
	} > "$_ans"

	if sudo -n env "SWM_LUKS_PASSPHRASE=$CRYPT_PASS" SWM_TARGET="$_target" \
	    SWM_RELEASE="$WORK/release" "$SWMTOOL" install "$_ans" \
	    > "$_ilog" 2>&1; then
		_rc=0
	else
		sed 's/^/    /' "$_ilog" | tail -30
		_rc=1
	fi
	sudo -n losetup -d "$LOOP" 2>/dev/null || true
	LOOP=""
	return $_rc
}

# ---- the install, then its boots ----
CBOOT=$((BOOT_SECS + 60))	# encrypted boot: the stub's unwrap, slower
EIMG="$WORK/crypt.img"
if build_image crypt "$EIMG" qcryptbox; then
	pass "encrypted: swmtool install produced the LUKS image"
else
	fail "encrypted: swmtool install failed"
	skip_note "no encrypted image to boot" 4
	tally_done
fi

# Positive: byol's boot stub (amber, BYOL's banner) asks the login,
# unwraps keys.wrap with the passphrase, and hands the root's key to
# dracut, which opens the root without asking.
EVARS="$WORK/crypt-vars.fd"; ELOG="$WORK/crypt-boot.log"
cp "$OVMF_VARS" "$EVARS"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 60)) "$DRIVER" \
    --img "$EIMG" --ovmf "$OVMF" --vars "$EVARS" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --nogo "Enter passphrase for" \
    --done "hostname to 'qcryptbox'" --timeout "$CBOOT" \
    > "$ELOG" 2>"$WORK/crypt-driver.log"
ERC=$?

grep -aq 'BYOL -- BRING YOUR OWN LINUX' "$ELOG" 2>/dev/null &&
    grep -aq 'USERNAME: ' "$ELOG" 2>/dev/null \
	&& pass "encrypted: byol's boot stub asked the login" \
	|| { sed 's/^/    /' "$ELOG" 2>/dev/null | tail -20; \
	     fail "encrypted: no boot stub's prompt seen"; }

[ $ERC -eq 0 ] \
	&& pass "encrypted: the login booted, dracut asked nothing" \
	|| { sed 's/^/    /' "$ELOG" 2>/dev/null | tail -20; \
	     fail "encrypted: did not unlock+reach userspace (rc=$ERC)"; }

# Rescue: the same passphrase, the kernels listed, the one picked boots.
RVARS="$WORK/crypt-rescue-vars.fd"; RLOG="$WORK/crypt-rescue.log"
cp "$OVMF_VARS" "$RVARS"
SWM_TEST_PASS="$CRYPT_PASS" timeout $((CBOOT + 60)) "$DRIVER" \
    --img "$EIMG" --ovmf "$OVMF" --vars "$RVARS" \
    --expect "USERNAME: " --send rescue \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS \
    --expect "BOOT [1]: " --send 1 \
    --nogo "Enter passphrase for" \
    --done "hostname to 'qcryptbox'" --timeout "$CBOOT" \
    > "$RLOG" 2>"$WORK/crypt-rescue-driver.log"
RRC=$?
[ $RRC -eq 0 ] && grep -aq 'RESCUE KERNELS:' "$RLOG" \
	&& pass "encrypted: rescue listed the kernels, booted the one picked" \
	|| { sed 's/^/    /' "$RLOG" 2>/dev/null | tail -20; \
	     fail "encrypted: rescue did not boot (rc=$RRC)"; }

# Negative control: a WRONG password must NOT unlock -- what proves the
# key is required, not merely that an encrypted image boots.  The stub
# refuses it and asks again; it never grants.
NEG_SECS=60
NVARS="$WORK/crypt-neg-vars.fd"; NLOG="$WORK/crypt-neg.log"
cp "$OVMF_VARS" "$NVARS"
SWM_TEST_PASS="wrong $CRYPT_PASS wrong" timeout $((NEG_SECS + 60)) \
    "$DRIVER" --img "$EIMG" --ovmf "$OVMF" --vars "$NVARS" \
    --expect "USERNAME: " --send marco \
    --expect "PASSWORD: " --send-env SWM_TEST_PASS --max-answers 2 \
    --nogo "ACCESS GRANTED" \
    --done "TRY AGAIN" --timeout "$NEG_SECS" \
    > "$NLOG" 2>"$WORK/crypt-neg-driver.log"
NRC=$?
[ $NRC -eq 0 ] && grep -aq 'ACCESS DENIED' "$NLOG" \
	&& pass "encrypted: a WRONG password does NOT unlock (key required)" \
	|| { sed 's/^/    /' "$NLOG" 2>/dev/null | tail -20; \
	     fail "encrypted: a wrong password was not refused (rc=$NRC)"; }

tally_done
