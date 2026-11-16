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
# test_vmnat_live -- vmnat0 with real guests: a void, a fedora-45 and an
# openbsd-8.0 VM made by swmtool vm create -n vmnat0 over images this
# tree's builders made, booted under KVM by swmtool vm run, as the
# service's run lays vmnat0 and watches it.  Opt-in: SWM_VM_IMAGE_LIVE=1,
# root, KVM, a setuid qemu-bridge-helper, and, to build the images, the
# network: about 3 GB of downloads and up to two hours (fedora's).
# SWM_VMNAT_IMAGES names a directory the three builds already wrote
# into: no build run, and it is left.
#
# The builds run as the live builds do: the host's network for their
# fetches, a mount namespace of their own over /etc/subuid and
# /etc/subgid (the build range, scrotwmos-build, the test's), nothing of
# the host's written.  The rest runs in mount, net and PID namespaces of
# its own: an overlay on /etc (a vm user, a user alice with her own key,
# swm-wl's run, bridge.conf, a resolver 192.0.2.53, nftables' conf), its
# own /run, /var/service and /usr/local/bin (this tree's swmtool), and
# VM_DIR bound from the test's directory under /var/tmp; its own
# vmnat0, an uplink oh0 (192.0.2.1/24) to a peer O (192.0.2.2: the
# internet and the LAN host, with no route to the subnet unless the test
# gives it one), and lan0 for the -n both VM, its DHCP dhcp_serve's.  The
# host's network, /etc and services are not touched.  Every qemu dies
# with the PID namespace; the test's directory goes on every exit, the
# images too unless SWM_KEEP=1.
#
#   build     each image built, 0444, its fragment's seed: 2
#   service   the service's run (fill byol-vmnat's) as runit runs it:
#	      vmnat0 laid, said
#   boot      each VM's login prompt on its console (each VM's own,
#	      $W/<vm>.con, from before its kernel), all four in BOOT_S;
#	      then its sshd on its seeded vmnat0 address, alice's key.
#	      No prompt: its console's last lines and its VGA text
#	      (vga_text, QMP), no ssh tried
#   address   its address on its NIC, the seed's, /24
#   route     its default route via 10.83.87.1
#   resolver  the seed's, the gateway 10.83.87.1: in the guest's
#	      resolv.conf, or a link's in systemd-resolved's
#   name      a name looked up in the guest, through the gateway: vmnat
#	      sends 53 on to the host's resolv.conf's 192.0.2.53, a
#	      dns_serve on O, which answers 198.51.100.53
#   peers     it reaches the other two guests
#   out       it reaches O, which has no route back: masqueraded
#	      (ping, or on Void, base-minimal, ssh's connect: refused or
#	      denied is an answer; its address and route from /proc)
#   in        O, its route to the subnet via the host, reaches it not
#   both      a void VM on lan0 and vmnat0: its vmnat0 address, and the
#	      default route lan0's DHCP router's, 10.9.0.1
#   update    the void VM on vmnat0, its seed update=boot (size upd,
#	      small and update: boot): its log says dhcpcd's exit hook
#	      started the update on its STATIC address
#   healed    the table swm-nat gone (nat_ensure -d): the watch lays the
#	      rules again, said, and a guest reaches O again
#
# usage: sh test_vmnat_live.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"
VD=/var/lib/scrotwmos/vm
VMUID=64126
AUID=64127
HELPER=/usr/libexec/qemu-bridge-helper
BOOT_S=420		# the four guests, their login prompts
GUESTS="v f o"

# In the namespaces; each result a KEY=value line in $W/res.
if [ "${2:-}" = inner ]; then
	W=$3
	I=$4
	R=$W/res
	: > "$R"
	. "$(dirname "$0")/wait.sh"	# waitfor, waitline
	# peer LINK PEER: a net namespace of its own, a sleep's, its pid in
	# $P, its line on a FIFO once in it; a veth LINK here, PEER there,
	# both up.
	peer() {
		mkfifo "$W/peer.fifo" || return 1
		unshare --net sh -c 'echo in > "$1"; exec sleep 100000' sh \
		    "$W/peer.fifo" &
		P=$!
		timeout 10 head -n 1 "$W/peer.fifo" > /dev/null
		_r=$?
		rm -f "$W/peer.fifo"
		[ "$_r" = 0 ] &&
		    ip link add "$1" type veth peer name "$2" &&
		    ip link set "$2" netns "$P" &&
		    nsenter -t "$P" -n ip link set "$2" up &&
		    ip link set "$1" up
	}
	at() {
		_t=$1
		shift
		nsenter -t "$_t" -n "$@"
	}
	said() {
		eval "$2" > /dev/null 2>&1 && echo "$1=yes" >> "$R"
	}
	# g NAME CMD: CMD in the guest NAME, as alice, by ssh on vmnat0;
	# SSH_TRIES connects at most, one by default.
	g() {
		eval "_a=\$A_$1"
		ssh -F /dev/null -i "$W/alice/.ssh/id_ed25519" -o BatchMode=yes \
		    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
		    -o ConnectTimeout=10 \
		    -o ConnectionAttempts="${SSH_TRIES:-1}" \
		    -o LogLevel=ERROR "alice@$_a" "$2"
	}
	# gp NAME KEY CMD: g NAME CMD, its output and errors in
	# $W/NAME.KEY, its exit there too when not 0.  g's exit.
	gp() {
		g "$1" "$3" > "$W/$1.$2" 2>&1
		_r=$?
		[ "$_r" = 0 ] || echo "exit $_r" >> "$W/$1.$2"
		return "$_r"
	}
	# The guests' probes, in what each image has: a Void VM is
	# base-minimal, no ip, ifconfig or ping, so /proc's files, and ssh's
	# own connect for a reach (refused or denied: an answer came back).
	ADDR_CMD='ip -4 -o addr 2>&1 || ifconfig 2>&1 || cat /proc/net/fib_trie'
	ROUTE_CMD='{ ip route show default || route -n get default ||
	    cat /proc/net/route; } 2>&1'
	RESOLV_CMD='cat /etc/resolv.conf
	    ! command -v resolvectl > /dev/null 2>&1 || resolvectl dns'
	# A name's A record, by the guest's own resolver: glibc's getent,
	# or OpenBSD's getent hosts or host.
	NAME_CMD='getent ahostsv4 probe.test || getent hosts probe.test ||
	    host -t A probe.test'
	# reach_cmd ADDR: a guest's command that ADDR answers.
	reach_cmd() {
		echo "if command -v ping > /dev/null 2>&1; then
		    ping -c 1 $1; else ssh -F /dev/null -o BatchMode=yes \
		    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
		    -o ConnectTimeout=5 probe@$1 true 2>&1 |
		    grep -E 'refused|denied'; fi"
	}
	# addr_ok FILE ADDR: ADDR/24 in FILE, ip's, ifconfig's or
	# /proc/net/fib_trie's (ADDR a local host, its /24 a link).
	addr_ok() {
		grep -q "$2/24\|inet $2 netmask 0xffffff00" "$1" ||
		    awk -v a="$2" -v n="${2%.*}.0" '/\|-- / { x = $2 }
		    /\/32 host LOCAL/ && x == a { l = 1 }
		    /\/24 link UNICAST/ && x == n { k = 1 }
		    END { exit !(l && k) }' "$1"
	}
	# route_gw FILE GW: the default route of the least metric goes via
	# GW, in ip's, OpenBSD route's or /proc/net/route's words.
	route_gw() {
		awk -v gw="$2" 'function h(x) {
			x = toupper(x)
			H = "0123456789ABCDEF"
			return ((index(H, substr(x, 1, 1)) - 1) * 16 + \
			    index(H, substr(x, 2, 1)) - 1)
		}
		/^default via / { m = 0
			for (i = 1; i <= NF; i++)
				if ($i == "metric") m = $(i + 1)
			if (b == "" || m + 0 < bm) { b = $3; bm = m + 0 } }
		/gateway: / { b = $2; bm = -1 }
		$2 == "00000000" && length($3) == 8 {
			g = h(substr($3, 7, 2)) "." h(substr($3, 5, 2)) "." \
			    h(substr($3, 3, 2)) "." h(substr($3, 1, 2))
			if (b == "" || $7 + 0 < bm) { b = g; bm = $7 + 0 } }
		END { exit b != gw }' "$1"
	}
	# resolv_ok FILE: the resolver the gateway 10.83.87.1 alone,
	# resolv.conf's, or with systemd-resolved's stub there, a link's
	# (resolvectl dns).
	resolv_ok() {
		awk '/^nameserver/ { n++; if ($2 != "10.83.87.1") x = 1 }
		    END { exit !(n && !x) }' "$1" ||
		    { grep -q "^nameserver 127\.0\.0\.53" "$1" &&
		    grep -q "^Link .*10\.83\.87\.1\( \|$\)" "$1"; }
	}
	# opt NAME KEY: the VM's YAML's one value of KEY.
	opt() {
		sed -n "s/^$2: //p" "$VD/$1.yaml"
	}

	mount --make-rprivate /
	mount -t sysfs sysfs /sys
	mkdir -p "$W/etc.up" "$W/etc.work" "$W/varlib"
	mount -t overlay overlay \
	    -o lowerdir=/etc,upperdir="$W/etc.up",workdir="$W/etc.work" /etc
	mount -t tmpfs tmpfs /run
	mount -t tmpfs tmpfs /etc/sv
	mount -t tmpfs -o mode=755 tmpfs /usr/local/bin
	mount --bind "$W/varlib" /var/lib
	mkdir -p /run/runit/runsvdir/current "$VD/images" /var/service \
	    /etc/scrotwmos/vm/recipes/sizes /etc/sv/swm-wl /etc/qemu
	[ -L /var/service ] || mount -t tmpfs tmpfs /var/service
	mount --bind "$I" "$VD/images"
	cp "$SWMTOOL" /usr/local/bin/swmtool
	SWMTOOL=/usr/local/bin/swmtool
	ip link set lo up

	# The users: vm (in kvm), alice the byol user with her own key.
	cp /etc/passwd "$W/passwd"
	cp /etc/group "$W/group"
	echo "vm:x:$VMUID:$VMUID::$VD:/sbin/nologin" >> "$W/passwd"
	echo "vm:x:$VMUID:" >> "$W/group"
	echo "alice:x:$AUID:$AUID::$W/alice:/bin/sh" >> "$W/passwd"
	echo "alice:x:$AUID:" >> "$W/group"
	sed -i 's/^\(kvm:[^:]*:[0-9]*:\)\(..*\)$/\1\2,vm/; s/^\(kvm:[^:]*:[0-9]*:\)$/\1vm/' \
	    "$W/group"
	mount --bind "$W/passwd" /etc/passwd
	mount --bind "$W/group" /etc/group
	mkdir -p "$W/alice/.ssh"
	ssh-keygen -q -t ed25519 -N '' -f "$W/alice/.ssh/id_ed25519"
	chown -R "$AUID:$AUID" "$W/alice"
	printf "#!/bin/sh\nSWM_USER='alice'\nSWM_KEYBOARD='us'\n" \
	    > /etc/sv/swm-wl/run
	cp "$ROOT"/vm/recipes/sizes/*.yaml /etc/scrotwmos/vm/recipes/sizes/
	# small with update: boot, the void VM on vmnat0's: its seed's
	# update, by dhcpcd's exit hook on its STATIC address.
	{ cat /etc/scrotwmos/vm/recipes/sizes/small.yaml
	  echo "update: boot"; } > /etc/scrotwmos/vm/recipes/sizes/upd.yaml
	rm -f /etc/resolv.conf
	echo "nameserver 192.0.2.53" > /etc/resolv.conf
	# Void's nftables service on, with its conf: the run says nothing.
	: > /etc/nftables.conf
	mkdir -p /var/service/nftables

	# The uplink and its peer O; lan0 and its DHCP server D.
	PIDS=
	peer oh0 oo0 || { echo "SETUP=no" >> "$R"; exit 0; }
	O=$P PIDS="$PIDS $P"
	ip addr add 192.0.2.1/24 dev oh0
	at "$O" ip addr add 192.0.2.2/24 dev oo0
	# The host's resolver, 192.0.2.53, on O.
	at "$O" ip addr add 192.0.2.53/24 dev oo0
	at "$O" "$B/dns_serve" 192.0.2.53 198.51.100.53 7200 > "$W/dns.log" \
	    2>&1 &
	PIDS="$PIDS $!"
	ip link add lan0 type bridge && ip link set lan0 up
	peer dh0 dd0 || { echo "SETUP=no" >> "$R"; exit 0; }
	D=$P PIDS="$PIDS $P"
	ip link set dh0 master lan0
	at "$D" ip addr add 10.9.0.1/24 dev dd0
	at "$D" "$B/dhcp_serve" dd0 ok 3600 7200 > "$W/dhcp.log" 2>&1 &

	# The service, as fill lays it and runit runs it.
	"$SWMTOOL" fill byol-vmnat / > "$W/fill.out" 2>&1
	echo "allow lan0" >> /etc/qemu/bridge.conf
	sh /etc/sv/vmnat/run > "$W/vmnat.log" 2>&1 &
	waitline "$W/vmnat.log" 30 ', NAT$' &&
	    [ -d /sys/class/net/vmnat0/bridge ] && echo "SERVICE=yes" >> "$R"
	# The links' changes, from here: a VM's tap in a bridge says its
	# console's socket is there (qemu makes its chardevs before its
	# netdevs).
	ip monitor link > "$W/link.mon" 2>&1 &
	PIDS="$PIDS $!"

	# The VMs: one of each image on vmnat0, a void one on both.
	VOID=$(cd "$VD/images" && ls void-*.qcow2 | sed -n 's/\.qcow2$//p' |
	    tail -1)
	for _v in "v $VOID upd" "f fedora-45" "o openbsd-8.0" "b $VOID"; do
		set -- $_v
		_n=vmnat0
		[ "$1" = b ] && _n=both
		"$SWMTOOL" vm create "$1" "$2" "${3:-small}" -n "$_n" \
		    > "$W/$1.create" 2>&1 && echo "CREATE_$1=yes" >> "$R"
		eval "A_$1=\$(opt $1 vmnat0)"
		eval "echo \"A_$1=\$A_$1\"" >> "$R"
	done
	df -h /var/tmp > "$W/df.out"
	# Each VM's run, then its first tap in a bridge, the Kth seen.
	_k=0
	for _n in v f o b; do
		"$SWMTOOL" vm run "$_n" > "$W/$_n.qemu" 2>&1 &
		_k=$((_k + 1))
		waitfor "$W/link.mon" 30 "!/^Deleted/ &&
		    / master (vmnat0|lan0) / && !(\$2 in s) { s[\$2]
		    if (++c == $_k) { f = 1; exit } } END { exit !f }"
		sleep 100000 | "$SWMTOOL" vm console "$_n" > "$W/$_n.con" \
		    2>&1 &
	done
	# Booted: its console's login prompt (no newline after it, so the
	# records end at a colon), all four in BOOT_S from here; sshd starts
	# beside the getty, and ssh's own attempts, a second apart, cover
	# the gap.  No prompt: no ssh, PROMPT_<vm>=no, its console shown.
	_end=$(($(date +%s) + BOOT_S))
	for _n in v f o b; do
		_left=$((_end - $(date +%s)))
		[ "$_left" -gt 0 ] || _left=1
		if waitfor "$W/$_n.con" "$_left" \
		    'BEGIN { RS = ":" } /login$/ { f = 1; exit }
		    END { exit !f }'; then
			SSH_TRIES=30 g "$_n" true &&
			    echo "BOOT_$_n=yes" >> "$R" &&
			    eval "UP_$_n=yes"
		else
			echo "PROMPT_$_n=no" >> "$R"
			# Its VGA text: SeaBIOS's and GRUB's words, before hvc0.
			"$B/vga_text" "/run/vm/$_n/qmp" "/run/vm/$_n/vga.raw" \
			    > "$W/$_n.vga" 2>&1
		fi
	done

	for _n in $GUESTS; do
		eval "_u=\${UP_$_n:-}"
		# Not booted: its console says why, no ssh to it.
		[ "$_u" = yes ] || continue
		eval "_a=\$A_$_n"
		gp "$_n" addr "$ADDR_CMD"
		addr_ok "$W/$_n.addr" "$_a" && echo "ADDR_$_n=yes" >> "$R"
		gp "$_n" route "$ROUTE_CMD"
		route_gw "$W/$_n.route" 10.83.87.1 &&
		    echo "ROUTE_$_n=yes" >> "$R"
		gp "$_n" resolv "$RESOLV_CMD"
		resolv_ok "$W/$_n.resolv" && echo "RESOLV_$_n=yes" >> "$R"
		gp "$_n" name "$NAME_CMD"
		grep -q "198\.51\.100\.53" "$W/$_n.name" &&
		    echo "NAME_$_n=yes" >> "$R"
		_ok=yes
		: > "$W/$_n.peers"
		for _m in $GUESTS; do
			[ "$_m" = "$_n" ] && continue
			eval "_b=\$A_$_m"
			gp "$_n" peer "$(reach_cmd "$_b")" &&
			    cat "$W/$_n.peer" >> "$W/$_n.peers" ||
			    { _ok=no; cat "$W/$_n.peer" >> "$W/$_n.peers"; }
		done
		echo "PEERS_$_n=$_ok" >> "$R"
		gp "$_n" out "$(reach_cmd 192.0.2.2)" &&
		    echo "OUT_$_n=yes" >> "$R"
	done
	# in: O routes the subnet via the host, and opens nothing.
	at "$O" ip route add 10.83.87.0/24 via 192.0.2.1
	echo "INROUTE=$?" >> "$R"
	for _n in $GUESTS; do
		eval "_a=\$A_$_n"
		said "IN_$_n" "at $O ping -c 1 -W 2 $_a"
	done
	at "$O" ip route del 10.83.87.0/24

	# update: the void VM's seed said boot; the hook started it.
	if [ "${UP_v:-}" = yes ]; then
		gp v update 'cat /var/log/swmseed.log' &&
		    grep -qx 'swmseed: update' "$W/v.update" &&
		    echo "UPDATE_v=yes" >> "$R"
	fi

	# both: its vmnat0 address, lan0's default route the first.
	if [ "${UP_b:-}" = yes ]; then
		gp b addr "$ADDR_CMD"
		addr_ok "$W/b.addr" "$A_b" && echo "ADDR_b=yes" >> "$R"
		gp b route "$ROUTE_CMD"
		route_gw "$W/b.route" 10.9.0.1 && echo "LANROUTE_b=yes" >> "$R"
	fi

	# healed: the table gone, the watch's line, a guest out again: the
	# first one up.
	"$B/nat_ensure" -d > "$W/flush.out" 2>&1
	echo "FLUSH=$?" >> "$R"
	waitline "$W/vmnat.log" 10 'rules flushed, laid again' &&
	    echo "RELAID=yes" >> "$R"
	for _n in $GUESTS; do
		eval "_u=\${UP_$_n:-}"
		[ "$_u" = yes ] || continue
		echo "HEALVM=$_n" >> "$R"
		gp "$_n" healed "$(reach_cmd 192.0.2.2)" &&
		    echo "HEALED=yes" >> "$R"
		break
	done
	kill $PIDS 2> /dev/null
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=33

[ "${SWM_VM_IMAGE_LIVE:-0}" = 1 ] || skip "SWM_VM_IMAGE_LIVE unset"
[ "$(id -u)" = 0 ] || skip "not root"
[ -r /dev/kvm ] && [ -w /dev/kvm ] || skip "no /dev/kvm"
for _c in qemu-system-x86_64 qemu-img ssh ssh-keygen unshare nsenter ip \
    ping curl gpgv mkisofs sha256sum; do
	command -v "$_c" > /dev/null 2>&1 || skip "no $_c"
done
[ -u "$HELPER" ] || skip "no setuid $HELPER"
[ -x "$SWMTOOL" ] || skip "no swmtool (make swmtool)"
for _h in nat_ensure dhcp_serve dns_serve vga_text; do
	[ -x "$B/$_h" ] || skip "no $_h (make -C regress)"
done

W=$(mktemp -d "${TMPDIR:-/var/tmp}/vmnatlive.XXXXXX") || skip "mktemp"
# 0755: the build range's root and the vm user reach beneath.
chmod 0755 "$W"
cleanup() {
	trap : INT TERM HUP
	if [ "${SWM_KEEP:-0}" = 1 ] && [ -z "${SWM_VMNAT_IMAGES:-}" ]; then
		mv "$W/img" "$W.img" 2>/dev/null &&
		    echo "  kept: $W.img"
	fi
	chmod -R u+w "$W" 2>/dev/null
	rm -rf -- "${W:?}"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The images: this tree's builders, the build range the test's.
if [ -n "${SWM_VMNAT_IMAGES:-}" ]; then
	I=$SWM_VMNAT_IMAGES
	skip_note "SWM_VMNAT_IMAGES: no build run" 3
else
	I=$W/img
	echo "scrotwmos-build:100000:65536" > "$W/subuid"
	cp "$W/subuid" "$W/subgid"
	for _os in void fedora-45 openbsd-8.0; do
		unshare --mount sh -c 'mount --make-rprivate / &&
		    mount --bind "$1/subuid" /etc/subuid &&
		    mount --bind "$1/subgid" /etc/subgid &&
		    exec "$2" vm image build "$3" --dir "$4"' sh "$W" \
		    "$SWMTOOL" "$_os" "$I" > "$W/build.$_os" 2>&1
		_rc=$?
		_img=$(cd "$I" 2>/dev/null && ls -t "${_os%%-*}"*.qcow2 \
		    2>/dev/null | head -1)
		[ "$_rc" = 0 ] && [ -n "$_img" ] &&
		    [ "$(stat -c %a "$I/$_img")" = 444 ] &&
		    pass "build: $_os, its image 0444" ||
		    fail "build: $_os, exit $_rc" "$(tail -5 "$W/build.$_os")"
	done
fi
_n=0
for _y in "$I"/void-*.yaml "$I/fedora-45.yaml" "$I/openbsd-8.0.yaml"; do
	grep -qx 'seed: 2' "$_y" 2>/dev/null && _n=$((_n + 1))
done
[ "$_n" = 3 ] && pass "build: each fragment's seed: 2" ||
    fail "build: $_n of 3 fragments with seed: 2"

echo "  disk before qemu:"
df -h /var/tmp | sed 's/^/    /'
# KILL: the inner sh is PID 1 there, and takes no TERM it has no trap
# for; --kill-child takes the namespace down with unshare.
timeout -s KILL 5400 unshare --mount --net --pid --kill-child --mount-proc \
    sh "$0" "$B" inner "$W" "$I"
[ -r "$W/res" ] || skip "the namespaces did not run"
grep -q '^SETUP=no' "$W/res" && skip "no veth across the namespaces"
. "$W/res"

# con NAME: the VM's console's last lines, its CRs and escapes gone.
con() {
	tail -c 3000 "$W/$1.con" 2>/dev/null | tr -d '\r' |
	    sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | tail -25
	if [ -s "$W/$1.vga" ]; then
		echo "  its VGA text:"
		grep -v "^$" "$W/$1.vga"
	fi
}

[ "${SERVICE:-}" = yes ] &&
    pass "service: the run laid vmnat0 and said so" ||
    fail "service" "$(cat "$W/vmnat.log" "$W/fill.out" 2>/dev/null)"
for _n in v f o; do
	case $_n in
	v) _os=void ;;
	f) _os=fedora-45 ;;
	*) _os=openbsd-8.0 ;;
	esac
	eval "_a=\${A_$_n:-none} _b=\${BOOT_$_n:-} _c=\${CREATE_$_n:-}"
	eval "_p=\${PROMPT_$_n:-yes}"
	[ "$_c" = yes ] && [ "$_b" = yes ] &&
	    pass "$_os: created on vmnat0, $_a, sshd there, alice's key" ||
	    fail "$_os: create ${_c:-no}, login prompt $_p, ssh ${_b:-no}" \
	    "$(cat "$W/$_n.create" "$W/$_n.qemu" 2>/dev/null; con "$_n")"
	eval "_x=\${ADDR_$_n:-}"
	[ "$_x" = yes ] && pass "$_os: its seeded address $_a/24" ||
	    fail "$_os: address" "$(cat "$W/$_n.addr" 2>/dev/null)"
	eval "_x=\${ROUTE_$_n:-}"
	[ "$_x" = yes ] && pass "$_os: its default route via 10.83.87.1" ||
	    fail "$_os: route" "$(cat "$W/$_n.route" 2>/dev/null)"
	eval "_x=\${RESOLV_$_n:-}"
	[ "$_x" = yes ] && pass "$_os: its resolver, the gateway 10.83.87.1" ||
	    fail "$_os: resolver" "$(cat "$W/$_n.resolv" 2>/dev/null)"
	eval "_x=\${NAME_$_n:-}"
	[ "$_x" = yes ] &&
	    pass "$_os: a name through the gateway, the host's resolver's answer" ||
	    fail "$_os: name" "$(cat "$W/$_n.name" "$W/dns.log" 2>/dev/null)"
	eval "_x=\${PEERS_$_n:-}"
	[ "$_x" = yes ] && pass "$_os: it reaches the other two guests" ||
	    fail "$_os: peers ${_x:-not run}" \
	    "$(cat "$W/$_n.peers" 2>/dev/null)"
	eval "_x=\${OUT_$_n:-}"
	[ "$_x" = yes ] &&
	    pass "$_os: it reaches O, no route back there: masqueraded" ||
	    fail "$_os: out" "$(cat "$W/$_n.out" 2>/dev/null)"
	eval "_x=\${IN_$_n:-}"
	[ "${INROUTE:-}" = 0 ] && [ "$_x" != yes ] &&
	    pass "$_os: O, routed via the host, opens nothing to it" ||
	    fail "$_os: in: route ${INROUTE:-?}, reached ${_x:-no}"
done
[ "${UPDATE_v:-}" = yes ] &&
    pass "void: update=boot, started by dhcpcd's hook on vmnat0" ||
    fail "void: update" "$(cat "$W/v.update" 2>/dev/null)"
[ "${CREATE_b:-}" = yes ] && [ "${BOOT_b:-}" = yes ] &&
    [ "${ADDR_b:-}" = yes ] &&
    pass "both: a void VM on lan0 and vmnat0, its vmnat0 address" ||
    fail "both: create ${CREATE_b:-no}, login prompt ${PROMPT_b:-yes}, ssh \
    ${BOOT_b:-no}, addr ${ADDR_b:-no}" \
    "$(cat "$W/b.create" "$W/b.qemu" "$W/b.addr" 2>/dev/null; con b)"
[ "${LANROUTE_b:-}" = yes ] &&
    pass "both: the default route lan0's DHCP router's, 10.9.0.1" ||
    fail "both: route" "$(cat "$W/b.route" 2>/dev/null)"
[ "${FLUSH:-}" = 0 ] && [ "${RELAID:-}" = yes ] &&
    [ "${HEALED:-}" = yes ] &&
    pass "healed: the table gone, laid again by the watch, said; out again" ||
    fail "healed: flush ${FLUSH:-?}, relaid ${RELAID:-no}, out ${HEALED:-no}, \
    by ${HEALVM:-no VM up}" \
    "$(cat "$W/vmnat.log" "$W/${HEALVM:-v}.healed" 2>/dev/null)"
cat "$W/df.out" 2>/dev/null | sed 's/^/  disk with the VMs: /'
tally_done
