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
# test_vm_image -- swmtool vm's images and the VMs made from them, with
# no qemu run: a tiny qcow2 made here is the image.  All of it in mount
# and net namespaces of the test's own: an overlay on /etc (vm and alice
# users, the VMs' ids, swm-wl's run, a user size), one on /usr/lib (the
# tree's sizes in /usr/lib/scrotwmos), tmpfs on /var/lib, /var/service
# and /run, sysfs this net namespace's (lan0 a bridge made here).  The
# host's /etc, services and network are not touched.  The seed is read
# back by vm_seed, no mount.
#
#   create     small, medium, large: cpus, RAM, disk size; the fragment
#	       merged, the size's keys over it, disk taken out, update
#	       kept; the disk a whole copy of the image, no backing file,
#	       the size asked, its own ids'; -s; a size below the
#	       image's refused, nothing left; -b refused; a user size
#	       over the shipped one
#   ids        each VM its own uid and gid, -vm-<name> in /etc/subuid and
#	       /etc/subgid from 2^30; one VM's uid reads neither another's
#	       disk nor its seed; a VM from before them (no line, its files
#	       the vm user's): a clone takes them for it first
#   net        no lan0: user,mac=...,dhcp; lan0: lan0,mac=...,dhcp; each
#	       NIC its nic line alone, no netdev or device of it
#   nat        -n vmfull0 with no bridge refused; -n vmfull0, -n lan0,vmfull0: the
#	       NICs, lan0's first, the address picked past the highest,
#	       seeded (nat_mac, nat_addr, nat_gw); a clone's a new one; an
#	       image with no seed key refused; the lock held, a create
#	       waits and says so; let go, it and the next take two
#	       addresses; a build lock held, rm, start and create of its
#	       name refused, and a clone from it; its file left by a cut
#	       build, rm takes it; a create failing in its build leaves
#	       nothing; a lone build file, rm takes it
#   mac        each VM's its own; one another YAML has: another
#   seed       label SWMSEED; hostname, user, authorized_keys, update,
#	       id, passhash, no newline after; no password in it;
#	       authorized_keys the user's id_ed25519.pub alone, never the
#	       user's own authorized_keys
#   pass       the password root's alone, 0600; the seed's hash verifies
#	       against it; create -p's asked one
#   refused    an existing name, a bad name, no image, no size, a bad -s;
#	       no id_ed25519.pub, or an empty one: nothing left
#   clone      a new MAC, id, password; its disk whole, no backing file,
#	       an old disk's, over its image, too;
#	       list -v: the image each was made over, a clone its src's;
#	       its own new ids; a VM up refused; qemu-img the new VM's
#	       uid's: a disk whose header names a root-only file its
#	       backing file refused, its bytes in no VM
#   rm         a VM up refused; its YAML, service, seed, password, disk
#	       gone; -k keeps the disk; its ids spent, the kept disk's
#	       too; the name made again, new ids
#   uefi       an image's vars: create copies the template, the VM's
#	       own, its ids' 0600, its pflash after the code; clone
#	       copies src's, refused past the template's size; rm takes it
#   image      list: name, size, date; rm refused while a disk is over
#	       it (an old one), not while copies of it are; then
#	       gone with its sha256, log, fragment, the copies kept
#
# usage: sh test_vm_image.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
SEED="$B/vm_seed"
VD=/var/lib/scrotwmos/vm
IM=$VD/images
VMUID=64124
AUID=64125

. "$(dirname "$0")/tally.sh"
PLAN=78

# t <what> <shell test>: one assert.
t() {
	if eval "$2"; then
		pass "$1"
	else
		fail "$1" "$2"
	fi
}

# A VM's YAML option's values, one a line: key: v, or each "  - v".
opt() {
	awk -v k="$2" '
	    $0 ~ "^" k ":" { on = 1; sub("^" k ": ?", ""); if ($0 != "") { print; on = 0 } ; next }
	    on && /^  - / { sub(/^  - /, ""); print; next }
	    { on = 0 }' "$VD/$1.yaml"
}

# A VM's first NIC's MAC; its NIC on net <2>'s address.
mac_of() {
	opt "$1" nic | sed -n '1s/.*mac=\([0-9a-f:]*\).*/\1/p'
}
addr_of() {
	opt "$1" nic | sed -n "s/^$2,.*,addr=//p"
}

# The seed's file
seed() {
	"$SEED" cat "$VD/$1.seed.img" "$2"
}

vsize() {
	qemu-img info "$1" | sed -n 's/^virtual size: .*(\([0-9]*\) bytes)/\1/p'
}

# A VM's ids, the start of its line in /etc/subuid: one number.
ids() {
	sed -n "s/^-vm-$1:\([0-9]*\):65536$/\1/p" /etc/subuid
}

# old <vm> <image> <size>: vm's disk laid over its image, a disk made
# before disks were copies, its ids' 0600.
old() {
	qemu-img create -q -f qcow2 -F qcow2 -b "$IM/$2.qcow2" \
	    "$VD/$1.qcow2" "$3" &&
	    chown "$(ids "$1"):$(ids "$1")" "$VD/$1.qcow2" &&
	    chmod 600 "$VD/$1.qcow2"
}

# A -spent line of /etc/subuid covers id $1.
spent() {
	awk -F: -v s="$1" '$1 == "-spent" && s >= $2 && s < $2 + $3 { ok = 1 }
	    END { exit !ok }' /etc/subuid
}

if [ "${2:-}" = inner ]; then
	W=$3
	mount --make-rprivate /
	mount -t sysfs sysfs /sys
	mkdir -p "$W/etc.up" "$W/etc.work" "$W/ul.up" "$W/ul.work"
	mount -t overlay overlay -o lowerdir=/etc,upperdir="$W/etc.up",workdir="$W/etc.work" /etc
	mount -t overlay overlay -o lowerdir=/usr/lib,upperdir="$W/ul.up",workdir="$W/ul.work" /usr/lib
	mount -t tmpfs tmpfs /run
	mount -t tmpfs tmpfs /etc/sv
	mount -t tmpfs tmpfs /var/lib
	mkdir -p /run/runit/runsvdir/current
	[ -L /var/service ] || mount -t tmpfs tmpfs /var/service
	echo "vm:x:$VMUID:$VMUID::$VD:/sbin/nologin" >> /etc/passwd
	echo "vm:x:$VMUID:" >> /etc/group
	echo "alice:x:$AUID:$AUID::$W/alice:/bin/sh" >> /etc/passwd
	echo "alice:x:$AUID:" >> /etc/group
	mkdir -p "$W/alice/.ssh" /etc/sv/swm-wl /usr/lib/scrotwmos/vm/recipes/sizes \
	    /etc/scrotwmos/vm/recipes/sizes "$IM"
	printf 'ssh-ed25519 AAAAC3Nza alice@box\nssh-rsa AAAAB3 alice@old\n' \
	    > "$W/alice/.ssh/authorized_keys"
	printf 'ssh-ed25519 AAAAC3Nzb alice@elm\n' > "$W/alice/.ssh/id_ed25519.pub"
	chown -R "$AUID:$AUID" "$W/alice"
	printf "#!/bin/sh\nSWM_USER='alice'\nSWM_KEYBOARD='us'\n" > /etc/sv/swm-wl/run
	cp "$ROOT"/vm/recipes/sizes/*.yaml /usr/lib/scrotwmos/vm/recipes/sizes/
	printf 'smp: 3\nm: 3G\ndisk: 30G\n' > /etc/scrotwmos/vm/recipes/sizes/mine.yaml
	# Each image its own bytes at its start, so a copy shows them.
	for _i in base-1 base-2; do
		printf 'swm-image-%s' "$_i" > "$W/$_i.raw"
		truncate -s 64M "$W/$_i.raw"
		qemu-img convert -q -f raw -O qcow2 "$W/$_i.raw" "$IM/$_i.qcow2"
		rm -f "$W/$_i.raw"
		chmod 444 "$IM/$_i.qcow2"
		echo "x  $_i.qcow2" > "$IM/$_i.sha256"
		echo "built" > "$IM/$_i.log"
	done
	# base-1's OS fragment: its own m (the size's wins), a device, update
	printf 'm: 512M\ndevice: virtio-rng-pci\nupdate: boot\n' > "$IM/base-1.yaml"
	# base-2's: the seed key a build writes (vm_image_seal), no options
	printf 'seed: 2\n' > "$IM/base-2.yaml"

	# create: each size; s1's disk then laid over its image, an old one
	"$SWMTOOL" vm create s1 base-1 small > "$W/s1.out" 2>&1; RC=$?
	t "create small: one status line" '[ $RC = 0 ] && [ "$(wc -l < "$W/s1.out")" = 1 ] && grep -q "^s1: created, base-1, small, 20G, 52:54:00:" "$W/s1.out"'
	t "small: smp 1, m 1G, 20G, the image copied, no backing file" '[ "$(opt s1 smp)" = 1 ] && [ "$(opt s1 m)" = 1G ] && [ "$(vsize $VD/s1.qcow2)" = $((20 << 30)) ] && ! qemu-img info $VD/s1.qcow2 | grep -q "backing file" && head -1 $VD/s1.yaml | grep -qx "# swmtool vm create s1 base-1 small"'
	old s1 base-1 20G
	t "small: q35 kvm, cpu host, no display, no disk key, update kept" '[ "$(opt s1 machine)" = q35,accel=kvm ] && [ "$(opt s1 cpu)" = host ] && [ "$(opt s1 display)" = none ] && [ -z "$(opt s1 disk)" ] && [ "$(opt s1 update)" = boot ]'
	t "small: the fragment's device, the NIC its nic line alone; disk, then seed read-only" '[ "$(opt s1 device)" = virtio-rng-pci ] && opt s1 nic | grep -qx "user,mac=52:54:00:[0-9a-f:]*,dhcp" && [ -z "$(opt s1 netdev)" ] && [ "$(opt s1 drive | head -1)" = "file=$VD/s1.qcow2,format=qcow2,if=virtio" ] && [ "$(opt s1 drive | sed -n 2p)" = "file=$VD/s1.seed.img,format=raw,if=virtio,readonly=on" ]'
	t "small: disk its own ids' 0600, sparse" '[ "$(stat -c %u:%g:%a $VD/s1.qcow2)" = "$(ids s1):$(ids s1):600" ] && [ "$(du -k $VD/s1.qcow2 | cut -f1)" -lt 4096 ]'
	"$SWMTOOL" vm create m1 base-2 medium > "$W/m1.out" 2>&1; RC=$?
	t "medium: smp 2, m 4G, 40G" '[ $RC = 0 ] && [ "$(opt m1 smp)" = 2 ] && [ "$(opt m1 m)" = 4G ] && [ "$(vsize $VD/m1.qcow2)" = $((40 << 30)) ]'
	t "medium: the image copied whole, no backing file, sparse, its own ids' 0600" '! qemu-img info $VD/m1.qcow2 | grep -q "backing file" && qemu-img compare -q $IM/base-2.qcow2 $VD/m1.qcow2 && [ "$(du -k $VD/m1.qcow2 | cut -f1)" -lt 4096 ] && [ "$(stat -c %u:%g:%a $VD/m1.qcow2)" = "$(ids m1):$(ids m1):600" ]'
	t "no lan0: user net" '[ "$(opt m1 nic)" = "user,mac=$(mac_of m1),dhcp" ] && [ "$(opt s1 nic)" = "user,mac=$(mac_of s1),dhcp" ]'
	ip link add lan0 type bridge
	"$SWMTOOL" vm create l1 base-2 large > "$W/l1.out" 2>&1; RC=$?
	t "large: smp 4, m 8G, 100G" '[ $RC = 0 ] && [ "$(opt l1 smp)" = 4 ] && [ "$(opt l1 m)" = 8G ] && [ "$(vsize $VD/l1.qcow2)" = $((100 << 30)) ]'
	t "lan0: its DHCP said" '[ "$(opt l1 nic)" = "lan0,mac=$(mac_of l1),dhcp" ]'
	ip link del lan0
	"$SWMTOOL" vm create c1 base-2 small -s 7G > "$W/c1.out" 2>&1; RC=$?
	t "-s 7G: the disk 7G, no backing file" '[ $RC = 0 ] && [ "$(vsize $VD/c1.qcow2)" = $((7 << 30)) ] && ! qemu-img info $VD/c1.qcow2 | grep -q "backing file"'
	old c1 base-2 7G
	"$SWMTOOL" vm create c3 base-2 small -b > "$W/c3.out" 2>&1; RC=$?
	t "-b: refused, no overlay, nothing made" '[ $RC = 2 ] && grep -q "usage:" "$W/c3.out" && [ -z "$(ls -A $VD | grep "^c3\.")" ] && [ -z "$(ids c3)" ]'
	"$SWMTOOL" vm create c2 base-2 small -s 1M > "$W/c2.out" 2>&1; RC=$?
	t "-s 1M: below the image's 64M, refused; nothing left" '[ $RC = 1 ] && grep -q "qemu-img failed" "$W/c2.out" && [ -z "$(ls -A $VD | grep "^c2\.")" ] && [ -z "$(ids c2)" ]'
	"$SWMTOOL" vm create u2 base-2 mine > "$W/u2.out" 2>&1; RC=$?
	t "a user size in /etc/scrotwmos" '[ $RC = 0 ] && [ "$(opt u2 smp)" = 3 ] && [ "$(opt u2 m)" = 3G ] && [ "$(vsize $VD/u2.qcow2)" = $((30 << 30)) ]'

	# mac
	t "each VM its own MAC" '[ "$(for v in s1 m1 l1 c1 u2; do mac_of $v; done | sort -u | wc -l)" = 5 ]'
	"$SWMTOOL" vm create u1 base-2 small > /dev/null 2>&1
	M=$(mac_of u1)
	"$SWMTOOL" vm rm u1 > /dev/null 2>&1
	printf 'nic: lan0,mac=%s,dhcp\n' "$M" > "$VD/other.yaml"
	"$SWMTOOL" vm create u1 base-2 small > "$W/u1.out" 2>&1; RC=$?
	t "a MAC another YAML has: another" '[ $RC = 0 ] && [ -n "$M" ] && [ "$(mac_of u1)" != "$M" ] && mac_of u1 | grep -q "^52:54:00:"'
	rm -f "$VD/other.yaml"

	# seed
	t "seed: label SWMSEED, its own ids' and 0400, the six files" '[ "$("$SEED" label $VD/s1.seed.img)" = "SWMSEED    " ] && [ "$(stat -c %a:%u $VD/s1.seed.img)" = 400:$(ids s1) ] && [ "$("$SEED" ls $VD/s1.seed.img | sort | tr "\n" " ")" = "authorized_keys hostname id passhash update user " ]'
	t "seed: hostname, user, update, no newline" '[ "$(seed s1 hostname | od -An -c | tr -d " \n")" = s1 ] && [ "$(seed s1 user | od -An -c | tr -d " \n")" = alice ] && [ "$(seed s1 update | od -An -c | tr -d " \n")" = boot ] && [ "$(seed m1 update | od -An -c | tr -d " \n")" = no ]'
	t "seed: authorized_keys alice's id_ed25519.pub alone, not authorized_keys" 'seed s1 authorized_keys | cmp -s - "$W/alice/.ssh/id_ed25519.pub" && ! seed s1 authorized_keys | grep -q "alice@box"'
	t "seed: id 32 hex, each VM its own" 'seed s1 id | grep -qx "[0-9a-f]\{32\}" && [ "$(seed s1 id | wc -c)" = 32 ] && [ "$(seed s1 id)" != "$(seed m1 id)" ]'

	# ids: each VM its own; another's disk and seed out of its reach
	S1=$(ids s1)
	M1=$(ids m1)
	t "ids: s1 and m1 each their own, one line in each file, the same start, from 2^30" '[ -n "$S1" ] && [ -n "$M1" ] && [ "$S1" != "$M1" ] && [ "$S1" -ge 1073741824 ] && [ "$(grep -c "^-vm-s1:" /etc/subuid)" = 1 ] && grep -qx -- "-vm-s1:$S1:65536" /etc/subgid'
	t "ids: m1's uid reads neither s1's disk nor its seed; s1's reads its disk" '! setpriv --reuid="$M1" --regid="$M1" --clear-groups cat $VD/s1.qcow2 > /dev/null 2>&1 && ! setpriv --reuid="$M1" --regid="$M1" --clear-groups cat $VD/s1.seed.img > /dev/null 2>&1 && setpriv --reuid="$S1" --regid="$S1" --clear-groups cat $VD/s1.qcow2 > /dev/null 2>&1'

	# pass
	P=$("$SWMTOOL" vm pass s1 2> /dev/null)
	H=$(seed s1 passhash)
	t "pass: root's alone 0600, 20 letters" '[ "$(stat -c %u:%a $VD/s1.pass)" = 0:600 ] && echo "$P" | grep -qx "[A-Za-z0-9]\{20\}"'
	t "passhash: bcrypt, verifies against the password" '[ "${H#\$2b\$12\$}" != "$H" ] && [ ${#H} = 60 ] && "$SEED" crypt "$P" "$H" && ! "$SEED" crypt "x$P" "$H"'
	t "seed: no password in it" '! grep -qa "$P" $VD/s1.seed.img && [ "$P" != "$("$SWMTOOL" vm pass m1)" ]'
	printf 'hunter2pw\n' | "$SWMTOOL" vm create p1 base-2 small -p > "$W/p1.out" 2>&1; RC=$?
	t "create -p: the password asked" '[ $RC = 0 ] && [ "$("$SWMTOOL" vm pass p1)" = hunter2pw ] && "$SEED" crypt hunter2pw "$(seed p1 passhash)"'

	# refused
	"$SWMTOOL" vm create s1 base-2 small > "$W/r1.out" 2>&1; RC=$?
	t "refused: an existing name" '[ $RC = 1 ] && grep -q "s1: exists" "$W/r1.out" && [ "$(opt s1 smp)" = 1 ]'
	"$SWMTOOL" vm create 'a/b' base-2 small > "$W/r2.out" 2>&1; RC=$?
	R2=$RC
	"$SWMTOOL" vm create x1 base-2 small -s 12Q > "$W/r3.out" 2>&1; RC=$?
	t "refused: a bad name, a bad -s" '[ $R2 = 2 ] && [ $RC = 2 ] && grep -q "not VM name" "$W/r2.out" && grep -q "not disk size" "$W/r3.out"'
	"$SWMTOOL" vm create x1 nosuch small > "$W/r4.out" 2>&1; RC=$?
	R4=$RC
	"$SWMTOOL" vm create x1 base-2 huge > "$W/r5.out" 2>&1; RC=$?
	t "refused: no image, no size; nothing left" '[ $R4 = 1 ] && [ $RC = 1 ] && grep -q "nosuch: no image" "$W/r4.out" && grep -q "huge: no size" "$W/r5.out" && [ -z "$(ls $VD | grep "^x1")" ]'
	K="$W/alice/.ssh/id_ed25519.pub"
	mv "$K" "$K.kept"
	"$SWMTOOL" vm create x1 base-2 small > "$W/r6.out" 2>&1; RC=$?
	R6=$RC
	: > "$K"
	chown "$AUID:$AUID" "$K"
	"$SWMTOOL" vm create x1 base-2 small > "$W/r7.out" 2>&1; RC=$?
	mv "$K.kept" "$K"
	t "refused: no id_ed25519.pub, an empty one; the fix said, nothing left" '[ $R6 = 1 ] && [ $RC = 1 ] && grep -q "id_ed25519.pub: no key; as alice: ssh-keygen -t ed25519" "$W/r6.out" && grep -q "id_ed25519.pub: no key" "$W/r7.out" && [ -z "$(ls $VD | grep "^x1")" ]'

	# a VM up, as runsv holds it: supervise/ok held open, status up
	mkdir -p /etc/sv/vm-s1/supervise
	ln -s /etc/sv/vm-s1 /var/service/vm-s1
	mkfifo /etc/sv/vm-s1/supervise/ok
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\001\000\000\000\000\000\000\001' \
	    > /etc/sv/vm-s1/supervise/status
	sleep 300 <> /etc/sv/vm-s1/supervise/ok &
	HOLD=$!
	"$SWMTOOL" vm clone s1 s2 > "$W/cu.out" 2>&1; RC=$?
	CU=$RC
	"$SWMTOOL" vm rm s1 > "$W/ru.out" 2>&1; RC=$?
	t "a VM up: clone and rm refused" '[ $CU = 1 ] && [ $RC = 1 ] && grep -q "s1: up" "$W/cu.out" && grep -q "s1: up" "$W/ru.out" && [ -e $VD/s1.yaml ] && [ ! -e $VD/s2.yaml ]'
	kill "$HOLD"
	wait "$HOLD" 2> /dev/null

	# held: one proof, root's and a user's (m1's uid): supervise/ok as
	# sv_supervise_open leaves it, 0602, and a reader on it, runsv's.
	# Held: up to both.  Its reader gone, the status left (a runsv
	# gone, a boot since): down to both.  The user's own process named
	# "runsv vm-s1" in /proc, the status naming its child: down still;
	# the user opens ok to write, never to read.
	chmod 0602 /etc/sv/vm-s1/supervise/ok
	sleep 300 <> /etc/sv/vm-s1/supervise/ok &
	HOLD=$!
	asm1() {
		setpriv --reuid="$M1" --regid="$M1" --clear-groups "$@"
	}
	"$SWMTOOL" vm list > "$W/hr.out" 2>&1
	asm1 "$SWMTOOL" vm list > "$W/hu.out" 2>&1
	kill "$HOLD"
	wait "$HOLD" 2> /dev/null
	"$SWMTOOL" vm list > "$W/sr.out" 2>&1
	asm1 "$SWMTOOL" vm list > "$W/su.out" 2>&1
	t "held: up to root and a user while runsv's reader holds ok; its status left, down to both" '[ "$(list_col "$W/hr.out" s1 state)" = up ] && [ "$(list_col "$W/hu.out" s1 state)" = up ] && [ "$(list_col "$W/sr.out" s1 state)" = down ] && [ "$(list_col "$W/su.out" s1 state)" = down ]'
	mkdir -p "$W/fake" && printf 'sleep 300 &\necho $! > kid\nwait\n' \
	    > "$W/fake/vm-s1" && chmod -R a+rwX "$W/fake"
	(cd "$W/fake" && asm1 bash -c 'exec -a runsv bash vm-s1') &
	FAKE=$!
	_i=0
	while [ ! -s "$W/fake/kid" ] && [ $_i -lt 50 ]; do
		sleep 0.1
		_i=$((_i + 1))
	done
	KID=$(cat "$W/fake/kid" 2> /dev/null)
	_p=$(printf '\\%03o\\%03o\\%03o\\%03o' $((KID & 255)) \
	    $((KID >> 8 & 255)) $((KID >> 16 & 255)) $((KID >> 24 & 255)))
	printf "\000\000\000\000\000\000\000\000\000\000\000\000$_p\000\000\000\001" \
	    > /etc/sv/vm-s1/supervise/status
	asm1 "$SWMTOOL" vm list > "$W/fu.out" 2>&1
	t "held: a user's process named runsv vm-s1, its child the status's pid: down still; ok not the user's to read" '[ -n "$KID" ] && [ "$(tr "\\000" " " < /proc/$(ps -o ppid= -p "$KID" | tr -d " ")/cmdline)" = "runsv vm-s1 " ] && [ "$(list_col "$W/fu.out" s1 state)" = down ] && ! asm1 sh -c "exec 3< /etc/sv/vm-s1/supervise/ok" 2> /dev/null'
	kill "$KID" "$FAKE" 2> /dev/null
	wait "$FAKE" 2> /dev/null
	printf '\000\000\000\000\000\000\000\000\000\000\000\000\001\000\000\000\000\000\000\001' \
	    > /etc/sv/vm-s1/supervise/status

	# clone
	"$SWMTOOL" vm clone s1 s2 > "$W/s2.out" 2>&1; RC=$?
	t "clone: one status line" '[ $RC = 0 ] && [ "$(wc -l < "$W/s2.out")" = 1 ] && grep -q "^s2: cloned, s1, 52:54:00:" "$W/s2.out"'
	t "clone: a new MAC, id, password; hostname its own" '[ "$(mac_of s2)" != "$(mac_of s1)" ] && [ "$(seed s2 id)" != "$(seed s1 id)" ] && [ "$(seed s2 hostname)" = s2 ] && [ "$("$SWMTOOL" vm pass s2)" != "$P" ] && "$SEED" crypt "$("$SWMTOOL" vm pass s2)" "$(seed s2 passhash)"'
	t "clone of an overlay: its own disk and seed, src's bytes, no backing file, its own new ids'" 'qemu-img compare -q $VD/s1.qcow2 $VD/s2.qcow2 && [ "$(opt s2 drive | head -1)" = "file=$VD/s2.qcow2,format=qcow2,if=virtio" ] && [ "$(opt s2 drive | sed -n 2p)" = "file=$VD/s2.seed.img,format=raw,if=virtio,readonly=on" ] && ! qemu-img info $VD/s2.qcow2 | grep -q "backing file" && [ "$(vsize $VD/s2.qcow2)" = $((20 << 30)) ] && [ "$(stat -c %u:%a $VD/s2.qcow2)" = "$(ids s2):600" ] && [ -n "$(ids s2)" ] && [ "$(ids s2)" != "$(ids s1)" ]'
	t "clone: the rest as src's" '[ "$(opt s2 m)" = 1G ] && [ "$(opt s2 update)" = boot ] && [ "$(opt s2 device | head -1)" = virtio-rng-pci ]'
	"$SWMTOOL" vm list -v > "$W/lv.out" 2>&1; RC=$?
	# m1's uid: s1's disk, 0600 its own, not read: root alone reads it.
	asm1 "$SWMTOOL" vm list -v > "$W/lu.out" 2>&1
	"$SWMTOOL" vm list > "$W/l.out" 2>&1
	# image: create's key, clone's carried, the first line a note: s1's
	# taken out, the key says it still; a YAML with none, "none".
	sed -i 1d "$VD/s1.yaml"
	printf 'm: 1G\n' > "$VD/nk.yaml"
	"$SWMTOOL" vm list -v > "$W/lk.out" 2>&1
	rm -f "$VD/nk.yaml"
	t "image: create writes its key and version 1, clone carries src's, neither read from the first line; no image: none" '[ "$(opt s1 image)" = base-1 ] && [ "$(opt s1 version)" = 1 ] && [ "$(opt m1 version)" = 1 ] && [ "$(opt s2 version)" = 1 ] && [ "$(opt m1 image)" = base-2 ] && [ "$(opt s2 image)" = base-1 ] && head -1 "$VD/s2.yaml" | grep -qx "# swmtool vm clone s1 s2" && ! head -1 "$VD/s1.yaml" | grep -q "^#" && [ "$(list_key "$W/lk.out" s1 image)" = base-1 ] && [ "$(list_key "$W/lk.out" nk image)" = none ]'
	t "list -v: the image each was made over, a clone its src's; list alone none" '[ $RC = 0 ] && ! grep -q "^name " "$W/lv.out" && [ "$(list_key "$W/lv.out" s1 image)" = base-1 ] && [ "$(list_key "$W/lv.out" s2 image)" = base-1 ] && [ "$(list_key "$W/lv.out" m1 image)" = base-2 ] && head -1 "$W/l.out" | grep -q " ip$" && ! grep -q base- "$W/l.out"'
	t "list -v: its disk, size, backing file or none; its seed, uid, MAC" 'list_key "$W/lv.out" s1 disk | grep -qx "$VD/s1.qcow2, qcow2, size 20G, used [0-9.]*[BKMG], backing $IM/base-1.qcow2" && list_key "$W/lv.out" s2 disk | grep -qx "$VD/s2.qcow2, qcow2, size 20G, used [0-9.]*[BKMG], backing none" && [ "$(list_key "$W/lv.out" s2 seed)" = "$VD/s2.seed.img" ] && [ "$(list_key "$W/lv.out" s2 uid)" = "$(ids s2)" ] && [ "$(list_key "$W/lv.out" s1 m)" = "$(opt s1 m)" ] && [ "$(list_key "$W/lv.out" s1 nic)" = "user, mac $(mac_of s1)" ]'
	t "list -v: a disk the user cannot read: its size, use and backing ?, root only" 'list_key "$W/lu.out" s1 disk | grep -qx "$VD/s1.qcow2, qcow2, size ?, used ?, backing ? (root only)"'
	# raw: a drive of format=raw, its file a qcow2 whose header names a
	# backing file with an escape (as its guest may write one): its
	# length, no backing file read; the same file as qcow2: the name,
	# each byte not printable a '?'.
	qemu-img create -q -f qcow2 -u -F raw -b "$(printf '/x\033[2Jy')" \
	    "$VD/r1.qcow2" 1M > /dev/null 2>&1
	for _f in raw qcow2; do
		printf 'drive: file=%s/r1.qcow2,format=%s,if=virtio\n' "$VD" \
		    "$_f" > "$VD/r$_f.yaml"
	done
	"$SWMTOOL" vm list -v > "$W/lr.out" 2>&1
	rm -f "$VD/rraw.yaml" "$VD/rqcow2.yaml" "$VD/r1.qcow2"
	t "list -v: a raw drive its file's length, no backing read; a qcow2's backing name, its escape a ?" 'list_key "$W/lr.out" rraw disk | grep -qx "$VD/r1.qcow2, raw, size [0-9.]*K, used [0-9.]*[BK], backing none" && list_key "$W/lr.out" rqcow2 disk | grep -qx "$VD/r1.qcow2, qcow2, size 1[.0]*M, used [0-9.]*[BK], backing /x?\[2Jy" && ! grep -q "$(printf "\033")" "$W/lr.out"'

	# nat: -n vmfull0, -n lan0,vmfull0; the address picked and seeded; a clone's
	# a new one
	"$SWMTOOL" vm create n1 base-2 small -n vmfull0 > "$W/n1.out" 2>&1; RC=$?
	t "nat: no vmfull0 bridge, refused; nothing left" '[ $RC = 1 ] && grep -q "vmfull0: no bridge" "$W/n1.out" && [ -z "$(ls $VD | grep "^n1\.")" ]'
	ip link add vmfull0 type bridge
	ip link add lan0 type bridge
	# vmnat's control a FIFO: create and clone on vmfull0 send its HUP.
	mkdir -p /var/service/vmnat/supervise &&
	    mkfifo /var/service/vmnat/supervise/control
	timeout 20 head -c 1 /var/service/vmnat/supervise/control > "$W/hup1" &
	_hp=$!
	sleep 0.2
	"$SWMTOOL" vm create n1 base-2 small -n vmfull0 > "$W/n1.out" 2>&1; RC=$?
	wait "$_hp"
	t "nat: create on vmfull0 sends vmnat its HUP" '[ "$(cat "$W/hup1")" = h ]'
	t "nat: -n vmfull0, its one nic line, 10.83.87.2, said" '[ $RC = 0 ] && [ "$(opt n1 nic)" = "vmfull0,mac=$(mac_of n1),addr=10.83.87.2" ] && [ -z "$(opt n1 netdev)$(opt n1 vmfull0)" ] && grep -q "^n1: created, base-2, small, 20G, 52:54:00:[0-9a-f:]*, 10.83.87.2$" "$W/n1.out"'
	t "nat: the seed, the NIC's MAC, its address, the gateway" '[ "$(seed n1 nat_mac)" = "$(mac_of n1)" ] && [ "$(seed n1 nat_addr)" = 10.83.87.2/24 ] && [ "$(seed n1 nat_gw)" = 10.83.87.1 ]'
	"$SWMTOOL" vm create n2 base-2 small -n lan0,vmfull0 > "$W/n2.out" 2>&1; RC=$?
	t "nat: -n lan0,vmfull0, lan0 first, its DHCP said, vmfull0 10.83.87.3, its MAC seeded" '[ $RC = 0 ] && opt n2 nic | sed -n 1p | grep -qx "lan0,mac=52:54:00:[0-9a-f:]*,dhcp" && opt n2 nic | sed -n 2p | grep -qx "vmfull0,mac=52:54:00:[0-9a-f:]*,addr=10.83.87.3" && [ "$(seed n2 nat_mac)" = "$(opt n2 nic | sed -n "2s/.*mac=\([0-9a-f:]*\),.*/\1/p")" ]'
	timeout 20 head -c 1 /var/service/vmnat/supervise/control > "$W/hup2" &
	_hp=$!
	sleep 0.2
	"$SWMTOOL" vm clone n2 n3 > "$W/n3.out" 2>&1; RC=$?
	wait "$_hp"
	t "nat: clone on vmfull0 sends vmnat its HUP" '[ "$(cat "$W/hup2")" = h ]'
	rm -rf /var/service/vmnat
	t "nat: a clone, its nic lines new MACs and a new address, its seed's" '[ $RC = 0 ] && [ "$(addr_of n3 vmfull0)" = 10.83.87.4 ] && [ "$(opt n3 nic | wc -l)" = 2 ] && [ "$(mac_of n3)" != "$(mac_of n2)" ] && [ "$(opt n3 nic | sed -n 2p | cut -d, -f2)" != "$(opt n2 nic | sed -n 2p | cut -d, -f2)" ] && [ -z "$(opt n3 netdev)$(opt n3 vmfull0)" ] && [ "$(seed n3 nat_addr)" = 10.83.87.4/24 ] && grep -q ", 10.83.87.4$" "$W/n3.out"'
	t "nat: a VM on no vmfull0, no nat_ files" '[ -z "$("$SEED" ls $VD/s2.seed.img | grep "^nat_")" ]'
	"$SWMTOOL" vm create n4 base-1 small -n vmfull0 > "$W/n4.out" 2>&1; RC=$?
	t "nat: an image from before vmfull0 (no seed key), refused" '[ $RC = 1 ] && grep -q "base-1: built before vmfull0" "$W/n4.out" && [ -z "$(ls $VD | grep "^n4\.")" ]'
	t "nat: the image's seed key create's, not the VM's" '[ -z "$(opt n1 seed)" ]'
	# The lock held here: a create waits, says so once, writes
	# nothing; let go, it goes on, and one after it takes another
	# address.
	exec 9> "$VD/.lock"
	flock 9
	"$SWMTOOL" vm create c5 base-2 small -n vmfull0 > "$W/c5.out" 2>&1 &
	_p=$!
	_n=0
	while ! grep -q "waiting for another vm create or clone" "$W/c5.out" &&
	    [ $_n -lt 100 ]; do
		sleep 0.1
		_n=$((_n + 1))
	done
	sleep 0.5
	t "nat: the lock held, create waits, says so, writes nothing" '[ "$(grep -c "waiting for another vm create or clone" "$W/c5.out")" = 1 ] && kill -0 $_p && [ ! -e $VD/c5.yaml ]'
	flock -u 9
	exec 9>&-
	wait $_p; R5=$?
	"$SWMTOOL" vm create c6 base-2 small -n vmfull0 > "$W/c6.out" 2>&1; RC=$?
	t "nat: let go, it goes on; the next create another address" '[ $RC = 0 ] && [ $R5 = 0 ] && [ -n "$(addr_of c5 vmfull0)" ] && [ "$(addr_of c5 vmfull0)" != "$(addr_of c6 vmfull0)" ] && [ "$(mac_of c5)" != "$(mac_of c6)" ]'
	# The build lock, held here on n1's build file as a build holds
	# it: rm, start and create of n1 refused; let go, as a cut build
	# leaves it, rm takes n1 and its build file.
	exec 8> "$VD/n1.build"
	flock 8
	"$SWMTOOL" vm rm n1 > "$W/b1.out" 2>&1; R1=$?
	"$SWMTOOL" vm start n1 > "$W/b2.out" 2>&1; R2=$?
	"$SWMTOOL" vm create n1 base-2 small > "$W/b3.out" 2>&1; RC=$?
	t "build lock held: rm, start, create of the name refused, said" '[ $R1 = 1 ] && [ $R2 = 1 ] && [ $RC = 1 ] && grep -q "n1: being built" "$W/b1.out" && grep -q "n1: being built" "$W/b2.out" && grep -q "n1: being built" "$W/b3.out" && [ -e $VD/n1.yaml ]'
	"$SWMTOOL" vm clone n1 n9 > "$W/b5.out" 2>&1; RC=$?
	t "build lock held: a clone from it refused, nothing made" '[ $RC = 1 ] && grep -q "n1: being built" "$W/b5.out" && [ -z "$(ls $VD | grep "^n9\.")" ]'
	flock -u 8
	exec 8>&-
	"$SWMTOOL" vm rm n1 > "$W/b4.out" 2>&1; RC=$?
	t "a cut build's file, held by none: rm takes the VM and it" '[ $RC = 0 ] && grep -qx "n1: removed" "$W/b4.out" && [ -z "$(ls -A $VD | grep "^n1\.")" ]'
	# A create cut in vm_make (a disk qemu-img refuses): nothing left,
	# its build file neither; a lone build file (a kill before the
	# YAML): rm takes it.
	head -c 4096 /dev/urandom > "$IM/bad-1.qcow2"
	"$SWMTOOL" vm create x8 bad-1 small > "$W/x8.out" 2>&1; RC=$?
	t "a create failing in its build: nothing left, no build file" '[ $RC = 1 ] && [ -z "$(ls -A $VD | grep "^x8\.")" ]'
	rm -f "$IM/bad-1.qcow2"
	: > "$VD/x9.build"
	"$SWMTOOL" vm rm x9 > "$W/x9.out" 2>&1; RC=$?
	t "a lone build file, held by none: rm takes it" '[ $RC = 0 ] && grep -qx "x9: removed, cut build'"'"'s file" "$W/x9.out" && [ ! -e $VD/x9.build ]'
	for _v in n1 n2 n3 c5 c6; do "$SWMTOOL" vm rm $_v > /dev/null 2>&1; done
	ip link del vmfull0
	ip link del lan0

	# clone, the vm user's qemu-img: a disk whose header (the guest's
	# to write) names a root-only file its backing file
	"$SWMTOOL" vm create ev base-1 small > /dev/null 2>&1
	SEC="swm-secret-$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')"
	( umask 077; printf '%s\n' "$SEC" > "$W/secret" )
	rm -f $VD/ev.qcow2
	qemu-img create -q -f qcow2 -F raw -b "$W/secret" $VD/ev.qcow2 1M
	chown "$(ids ev):$(ids ev)" $VD/ev.qcow2
	chmod 600 $VD/ev.qcow2
	"$SWMTOOL" vm clone ev ev2 > "$W/ev2.out" 2>&1; RC=$?
	t "clone: a backing file root's alone, refused; nothing left" '[ $RC = 1 ] && grep -q "Permission denied" "$W/ev2.out" && [ -z "$(ls $VD | grep "^ev2\.")" ]'
	t "clone: root-only file's bytes nowhere in VMs; root's qemu-img would copy them" 'qemu-img convert -O raw $VD/ev.qcow2 "$W/ctl.raw" && grep -qa "$SEC" "$W/ctl.raw" && ! grep -rqa "$SEC" $VD'
	"$SWMTOOL" vm rm ev > /dev/null 2>&1

	# a VM from before its own ids: no line, its files the vm user's;
	# a clone of it takes them for it first
	"$SWMTOOL" vm create mv base-1 small > /dev/null 2>&1
	sed -i '/^-vm-mv:/d' /etc/subuid /etc/subgid
	chown "$VMUID:$VMUID" $VD/mv.qcow2 $VD/mv.seed.img
	"$SWMTOOL" vm clone mv mv2 > "$W/mv2.out" 2>&1; RC=$?
	t "a VM from before its ids: a clone takes them for it, its disk and seed theirs; the clone its own" '[ $RC = 0 ] && [ -n "$(ids mv)" ] && grep -qx "mv: own ids, $(ids mv)" "$W/mv2.out" && [ "$(stat -c %u $VD/mv.qcow2)" = "$(ids mv)" ] && [ "$(stat -c %u $VD/mv.seed.img)" = "$(ids mv)" ] && [ "$(ids mv2)" != "$(ids mv)" ] && [ "$(stat -c %u $VD/mv2.qcow2)" = "$(ids mv2)" ]'
	"$SWMTOOL" vm rm mv > /dev/null 2>&1
	"$SWMTOOL" vm rm mv2 > /dev/null 2>&1

	# rm
	"$SWMTOOL" vm rm s1 > "$W/rm1.out" 2>&1; RC=$?
	t "rm: YAML, service, seed, password, disk gone" '[ $RC = 0 ] && grep -qx "s1: removed" "$W/rm1.out" && [ -z "$(ls $VD | grep "^s1\.")" ] && [ ! -e /etc/sv/vm-s1 ] && [ ! -L /var/service/vm-s1 ]'
	"$SWMTOOL" vm rm m1 -k > "$W/rm2.out" 2>&1; RC=$?
	t "rm -k: the disk kept" '[ $RC = 0 ] && grep -qx "m1: removed, disk kept" "$W/rm2.out" && [ "$(ls $VD | grep "^m1\.")" = m1.qcow2 ]'
	t "rm -k: the kept disk its spent ids', no line of m1's" '[ "$(stat -c %u $VD/m1.qcow2)" = "$M1" ] && [ -z "$(ids m1)" ] && spent "$M1"'
	"$SWMTOOL" vm rm s1 > "$W/rm3.out" 2>&1; RC=$?
	t "rm: no VM refused" '[ $RC = 1 ] && grep -q "s1: no VM" "$W/rm3.out"'
	t "rm: s1's ids spent: no line of s1's in either file, a -spent one over its uid" '[ -z "$(ids s1)" ] && ! grep -q "^-vm-s1:" /etc/subgid && spent "$S1"'
	"$SWMTOOL" vm create s1 base-1 small > "$W/s1b.out" 2>&1; RC=$?
	t "rm: s1 made again: new ids, never its old ones" '[ $RC = 0 ] && [ -n "$(ids s1)" ] && [ "$(ids s1)" != "$S1" ] && [ "$(stat -c %u $VD/s1.qcow2)" = "$(ids s1)" ]'
	"$SWMTOOL" vm rm s1 > /dev/null 2>&1

	# uefi: base-3's fragment as openbsd-8.0's
	qemu-img create -q -f qcow2 "$IM/base-3.qcow2" 64M
	head -c 65536 /dev/urandom > "$W/vars.tmpl"
	printf 'console: serial\nvars: %s\ndrive: if=pflash,unit=0,format=raw,readonly=on,file=/x/code.fd\n' \
	    "$W/vars.tmpl" > "$IM/base-3.yaml"
	"$SWMTOOL" vm create e1 base-3 small > "$W/e1.out" 2>&1; RC=$?
	t "uefi: vars the template's copy, its ids' 0600; pflash code, then vars; no vars key" '[ $RC = 0 ] && cmp -s "$W/vars.tmpl" $VD/e1.vars.fd && [ "$(stat -c %u:%a $VD/e1.vars.fd)" = "$(ids e1):600" ] && [ "$(opt e1 drive | head -1)" = "if=pflash,unit=0,format=raw,readonly=on,file=/x/code.fd" ] && [ "$(opt e1 drive | sed -n 2p)" = "if=pflash,unit=1,format=raw,file=$VD/e1.vars.fd" ] && [ -z "$(opt e1 vars)" ] && [ "$(opt e1 console)" = serial ]'
	printf 'changed' | dd of=$VD/e1.vars.fd conv=notrunc 2> /dev/null
	"$SWMTOOL" vm clone e1 e2 > "$W/e2.out" 2>&1; RC=$?
	t "uefi: clone copies src's vars, its own path" '[ $RC = 0 ] && cmp -s $VD/e1.vars.fd $VD/e2.vars.fd && [ "$(opt e2 drive | sed -n 2p)" = "if=pflash,unit=1,format=raw,file=$VD/e2.vars.fd" ] && [ "$(stat -c %u:%a $VD/e2.vars.fd)" = "$(ids e2):600" ]'
	printf x >> $VD/e1.vars.fd
	"$SWMTOOL" vm clone e1 e3 > "$W/e3.out" 2>&1; RC=$?
	t "uefi: src's vars grown past the template's size, the clone refused; nothing left" '[ $RC = 1 ] && grep -q "e1.vars.fd: over 65536 bytes" "$W/e3.out" && [ -z "$(ls $VD | grep "^e3\.")" ] && [ -z "$(ids e3)" ]'
	"$SWMTOOL" vm rm e1 > /dev/null 2>&1
	"$SWMTOOL" vm rm e2 > /dev/null 2>&1; RC=$?
	t "uefi: rm takes the vars" '[ $RC = 0 ] && [ ! -e $VD/e1.vars.fd ] && [ ! -e $VD/e2.vars.fd ]'
	rm -f "$IM"/base-3.*

	# image
	"$SWMTOOL" vm image list > "$W/il.out" 2>&1; RC=$?
	D=$(date +%Y-%m-%d)
	t "image list: name, size, date" '[ $RC = 0 ] && head -1 "$W/il.out" | grep -q "^name  *size  *date$" && grep -q "^base-1  *[0-9.]*[KM]  *$D$" "$W/il.out" && grep -q "^base-2 " "$W/il.out" && [ "$(wc -l < "$W/il.out")" = 3 ]'
	# c1 over base-2 (an old disk), its disk kept; l1, m1 (kept), p1, u1
	# and u2 copies of it.
	"$SWMTOOL" vm rm c1 -k > /dev/null 2>&1
	"$SWMTOOL" vm image rm base-2 > "$W/ir1.out" 2>&1; RC=$?
	t "image rm: refused while a disk is over it, a kept one too; its copies hold none" '[ $RC = 1 ] && grep -q "base-2: in use, c1$" "$W/ir1.out" && [ -e $IM/base-2.qcow2 ]'
	rm -f "$VD/c1.qcow2"
	"$SWMTOOL" vm image rm base-2 > "$W/ir2.out" 2>&1; RC=$?
	t "image rm: gone with its sha256 and log, its copies kept whole" '[ $RC = 0 ] && grep -qx "base-2: removed" "$W/ir2.out" && [ -z "$(ls $IM | grep "^base-2")" ] && qemu-img info $VD/l1.qcow2 > /dev/null && qemu-img info $VD/m1.qcow2 > /dev/null'
	for _v in l1 p1 u1 u2; do "$SWMTOOL" vm rm $_v > /dev/null 2>&1; done
	rm -f "$VD/m1.qcow2"
	"$SWMTOOL" vm image rm base-1 > "$W/ir3.out" 2>&1; RC=$?
	t "image rm: s2, a clone, holds none; its fragment gone too" '[ $RC = 0 ] && [ -z "$(ls $IM)" ] && [ -e $VD/s2.qcow2 ]'
	"$SWMTOOL" vm image rm base-1 > "$W/ir4.out" 2>&1; RC=$?
	t "image rm: no image refused" '[ $RC = 1 ] && grep -q "base-1: no image" "$W/ir4.out"'
	"$SWMTOOL" vm rm s2 > /dev/null 2>&1
	t "rm: the clone's password shredded; left the images, the lock, vmfull0's top address" '[ ! -e $VD/s2.pass ] && [ -z "$(ls -A $VD | grep -v "^images$\|^\.lock$\|^\.top-vmfull0$")" ]'
	tally_done
fi

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare qemu-img ip mkfifo od cmp flock setpriv; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -x "$SEED" ] || skip "vm_seed not built"
grep -q '^kvm:' /etc/group || skip "no kvm group: a VM's qemu-img runs in it"

W=$(mktemp -d "${TMPDIR:-/tmp}/vmimage.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

timeout 300 unshare --mount --net --fork sh "$0" "$B" inner "$W"
