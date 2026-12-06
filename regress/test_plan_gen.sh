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
# test_plan_gen.sh -- the install wizard (swmtool plan), driven by scripted
# answers on a fixture disk.  A dom0 run answers the details and the
# worlds (A/B, rescue, decoy), giving bad answers on the way that must be
# asked again: a reserved username, a username already taken, an unknown
# package set, an empty decoy name (a decoy is offered no name that says
# what it is); a world's other packages, one a line until an empty one,
# each asked of the repo (a stand-in xbps-query) at the question, a name
# not there, not a name or given already asked again, even with no
# network.  A dom0 is asked no network, nor told one: the install type
# gives it.  An A/B container is asked its network (nat by default; host,
# off the menu beside the switch, asked again) and process limit, each
# from its menu, its language the keyboard's, not asked; the decoy, a VM,
# its network alone, nat by default; the rescue world nothing.  An A/B world is
# asked its VM sessions: a world's name or host asked again, workspaces
# out of range, another session's or the world's last asked again, a
# VM's network, its own package sets (its world's by default) and other
# packages; four at most; the decoy and rescue none.  A hand-written plan
# naming nat for a VM on a dom0 with no network is refused by name.  A
# byol run answers a login, its package sets and the advanced questions,
# off the media and on it (the base asked off it; on it the stick asked
# it first and gives it, -B), and is not asked
# a network: dhcp; and its sessions, each written as session keys (a
# name, workspaces of its own, the host keeping one, a container or a VM,
# its network, sets and packages, the share), the plan installing in a
# dry run.  Each plan must be written only once it parses; an
# abort leaves the file that was there; the stdout form prints the plan
# whole, after the questions; the worlds stop at INSTALL_WORLDS_MAX; each
# A/B world is asked whether to enable its share, then each of its
# sessions asked to join it, its own first, no by default (none asked when
# it is not enabled), and no share between worlds is.  Each session,
# a world's own too, is asked its disposables (none by default; a shape's
# name reserved; one that needs a GPU offered only on a box that shares
# one), a disposable's package sets, packages (each in the repo, as a
# session's) and program once, where a session first lists it.  A dom0's advanced
# questions ask the swap size (auto by default; a bad one asked again)
# and the fill (yes by
# default; not asked when the swap is none); a byol, or a run without
# them, is asked neither.  A dom0's advanced questions ask a backup disk
# last, after the worlds, only when an A/B world is a container and a
# USB disk other than the install disk and the stick (the media, by its
# label) has a by-id name: the install disk, a SATA disk, the stick and
# a disk with no name asked again, each by name, the plan naming the
# disk by its serial's by-id name (never wwn-, a partition or sdX), none
# writing no key; with no such disk, no A/B container, or a byol,
# nothing asked.  A dom0 is asked
# its keyboard after the base
# (first on the media, the base given), as a byol is, and only a layout the release compiled (keymaps/) is
# taken; with none on the media the wizard refuses.  Its timezone is UTC,
# not asked or said.  The wizard never offers the
# static address install refuses, and install still refuses one in a
# plan.  On the media (its mark, -M), which runs the install itself, the
# screen never names the tool: a plain heading, and at the end only that
# the plan is valid; off it, the tool's heading and how to install the
# plan -- a build box too, whose release directory beside the wizard
# gives a dom0 its keymaps and nothing more.
#
# usage: test_plan_gen.sh [swmtool]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="${1:-$ROOT/build/installer/swmtool}"
. "$ROOT/regress/tally.sh"
PLAN=84

[ -x "$SWMTOOL" ] || skip "swmtool not built (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/plangen.XXXXXX")
export TMPDIR="$W"
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
# One blank 64 GiB fixed disk, sdz, with its model.
mkdir -p "$W/sys/sdz/device"
echo 134217728 > "$W/sys/sdz/size"
echo 0 > "$W/sys/sdz/removable"
echo "Fixture Disk" > "$W/sys/sdz/device/model"
# A smaller fixed disk that holds data (a partition), sdx.
mkdir -p "$W/sys/sdx/sdx1"
echo 67108864 > "$W/sys/sdx/size"
echo 0 > "$W/sys/sdx/removable"
# A USB stick, sdy, bigger than sdz: listed, never the default.
mkdir -p "$W/sys/sdy"
echo 268435456 > "$W/sys/sdy/size"
echo 1 > "$W/sys/sdy/removable"
# The install media's release directory: the layouts it compiled
# (keymaps/, the Makefile's SWM_KEYMAPS), a dom0's keyboard one of them.
mkdir -p "$W/rel/keymaps" "$W/norel"
for _k in us de; do
	echo "xkb_keymap { $_k };" > "$W/rel/keymaps/$_k.xkb"
done
# The media's mark, as the media has it; nomedia is not there.
echo key=test > "$W/media"
# xbps-fetch's stand-in: -o <out> <url>, and <url> must be in fetch.ok;
# no test fetches the network.  The mirrors it knows hold the repodata.
_arch=$(uname -m)-repodata
printf '%s\n' '#!/bin/sh' \
    "[ \"\$1\" = -o ] && grep -qxF \"\$3\" '$W/fetch.ok' || exit 1" \
    'echo repodata > "$2"' > "$W/fetch"
chmod +x "$W/fetch"
printf '%s\n' "https://repo-fastly.voidlinux.org/current/$_arch" \
    "https://repo-fastly.voidlinux.org/current/nonfree/$_arch" \
    "http://mirror.test/current/$_arch" > "$W/fetch.ok"
# xbps-query's stand-in: -r <dir> --repository=<repo> -R <name>; the
# repo's index must be there (fetched, or the path's own) and <name> in
# query.ok.  FETCH, when set, is the fetch instead (false: no network).
printf '%s\n' '#!/bin/sh' \
    "[ \"\$1\" = -r ] && [ \"\$4\" = -R ] &&" \
    "    [ -f \"\${3#--repository=}/$_arch\" ] &&" \
    "    case \$3 in */nonfree) grep -qxF \"\$5\" '$W/query-nf.ok' ;;" \
    "    *) grep -qxF \"\$5\" '$W/query.ok' ;; esac" > "$W/query"
chmod +x "$W/query"
printf '%s\n' htop mpv > "$W/query.ok"
echo nvidia-libs > "$W/query-nf.ok"
# The cards' names, pci.ids as hwids lays it: Intel's 15f3 named;
# Realtek's 8168 not there, its ids shown.
printf '%s\n' '# pci.ids' '10ec  Realtek Semiconductor Co., Ltd.' \
    '8086  Intel Corporation' "$(printf '\t')15f3  Ethernet Controller I225-V" \
    > "$W/pci.ids"
# The box's sysfs (-G): no GPU, an IOMMU on (a group); noiommu has none.
mkdir -p "$W/nogpu/kernel/iommu_groups/0" "$W/noiommu"
show() { sed 's/^/    /' "$1"; }
# <in> <out> [plan]: run the wizard; its rc in _rc.
# The release directory beside the wizard, REL, and the media's mark,
# MARK: on the media by default; off it (nomedia) a byol run has no
# release (norel).  Off the media the base and the keyboard are asked;
# on it the stick asked them first and gives them, -B MEDIA_BASE (dom0
# unless named) and -K MEDIA_KBD (de unless named).
on_media() { REL="$W/rel"; MARK="$W/media"; }
off_media() { REL="$W/norel"; MARK="$W/nomedia"; }
on_media
wizard() {
	_b=
	[ "$MARK" != "$W/media" ] ||
	    _b="-B ${MEDIA_BASE:-dom0} -K ${MEDIA_KBD:-de}"
	cat "$1" > "$W/wizard.in"
	# shellcheck disable=SC2086
	# DEVROOT: the disks' /dev, by-id links in it; none by default.
	[ -z "${DEVROOT:-}" ] || _b="$_b -D $DEVROOT"
	if [ -n "${3:-}" ]; then
		"$SWMTOOL" plan $_b -S "${SYS:-$W/sys}" \
		    -G "${GPUS:-$W/nogpu}" -I "${IDS:-$W/pci.ids}" \
		    -R "$REL" \
		    -M "$MARK" \
		    -F "${FETCH:-$W/fetch}" -Q "$W/query" -o "$3" \
		    < "$W/wizard.in" > "$2" 2>&1
	else
		"$SWMTOOL" plan $_b -S "${SYS:-$W/sys}" \
		    -G "${GPUS:-$W/nogpu}" -I "${IDS:-$W/pci.ids}" \
		    -R "$REL" \
		    -M "$MARK" \
		    -F "${FETCH:-$W/fetch}" -Q "$W/query" \
		    < "$W/wizard.in" > "$2" 2>&1
	fi
	_rc=$?
}

# --- dom0 on the media: DHCP, A/B, rescue, decoy -------------------------
printf '%s\n' \
    "" "" \
    "" \
    "" root marco marco marcob "" host none 16384 "shell,emacs" \
    "shell,firefox,c-development" "htop mpv" nosuch htop mpv htop \
    nvidia-libs go-development c-development "" y yes "" \
    ab host viewer vm1 11 3-5 "" "" "" "" "" viewer "" nosuch htop "" "" \
    vm1 vm2 4,6 1-2,6-10 6-7 container none shell mpv "" yes \
    browser,viewer viewer "" \
    "" "" rescue "" "" \
    decoy "" orchid guest "" mpv "" \
    "" > "$W/dom0.in"
_ls0=$(ls -d "$W"/swmrepo.* 2>/dev/null)
wizard "$W/dom0.in" "$W/dom0.out" "$W/dom0.plan"
[ "$_rc" = 0 ] && [ -s "$W/dom0.plan" ] &&
    ! grep -q "The plan is valid\|Not done yet" "$W/dom0.out" &&
    pass "dom0: the wizard writes a plan that validates, says nothing more" ||
    { show "$W/dom0.out"; fail "dom0: the wizard failed (rc $_rc)"; }
! grep -q "for this VM?" "$W/dom0.out" && ! grep -q "_gpu\[" "$W/dom0.plan" &&
    pass "dom0: no GPU past the display GPU: no question, no line" ||
    fail "dom0: a held GPU asked of a box with none"
# <dir> <vendor>: a box of an Intel display GPU and a second GPU,
# behind an IOMMU (a group, its GPUs in none).
gpu_box() {
	mkdir -p "$1/kernel/iommu_groups/0"
	for _f in "0000:00:02.0 0x8086 1" "0000:01:00.0 $2 0"; do
		set -- "$1" "$2" $_f
		_d="$1/bus/pci/devices/$3"
		mkdir -p "$_d"
		echo 0x030000 > "$_d/class"
		echo "$4" > "$_d/vendor"
		echo 0x1234 > "$_d/device"
		echo "$5" > "$_d/boot_vga"
	done
}
# The answers with the GPU's two questions in: vm1 on the default, which
# is the GPU's first taker; vm2, a VM too, on its default, none.
printf '%s\n' \
    "" "" \
    "" \
    "" marco marcob "" host none 16384 "shell,firefox" "" yes yes "" \
    ab host vm1 3-5 "" "" "" "" "" "" browser "" "" "gvim -f -- x" \
    vm2 6-7 vm none shell "" "" yes "" "" \
    "" "" rescue "" "" \
    decoy "" orchid guest "" "" \
    "" > "$W/gpu.in"
gpu_box "$W/nv" 0x10de
GPUS="$W/nv" wizard "$W/gpu.in" "$W/nv.out" "$W/nv.plan"
[ "$_rc" = 0 ] && [ "$(grep -o 'for this VM?' "$W/nv.out" | wc -l)" = 2 ] &&
    grep -q "GPU 0000:01:00.0 10de:1234 for this VM? (N)one, (G)raphics or (C)ompute \[g\] " \
    "$W/nv.out" &&
    grep -qx "world_session_gpu\[vm1\]	= graphics" "$W/nv.plan" &&
    grep -qx "world_session_packages\[vm1\]	= shell,firefox,nvidia" \
    "$W/nv.plan" &&
    grep -qx "world_session_gpu\[vm2\]	= none" "$W/nv.plan" &&
    grep -qx "world_session_packages\[vm2\]	= shell" "$W/nv.plan" &&
    grep -q "Disposables for vm1? (viewer, browser or 'none') \[none\] " \
    "$W/nv.out" &&
    grep -qx "world_session_disposables\[vm1\]	= browser" "$W/nv.plan" &&
    grep -qx "shape_packages\[browser\]	= shell,firefox" "$W/nv.plan" &&
    grep -qx "shape_program\[browser\]	= gvim -f -- x" "$W/nv.plan" &&
    pass "an NVIDIA GPU held: asked, first VM by default, its set added; a "\
    "box with a GPU to share offered the browser" ||
    { show "$W/nv.out"; cat "$W/nv.plan"; fail "the NVIDIA box's plan is wrong"; }
gpu_box "$W/amd" 0x1002
GPUS="$W/amd" wizard "$W/gpu.in" "$W/amd.out" "$W/amd.plan"
[ "$_rc" = 0 ] &&
    grep -qx "world_session_gpu\[vm1\]	= graphics" "$W/amd.plan" &&
    grep -qx "world_session_packages\[vm1\]	= shell,firefox" "$W/amd.plan" &&
    pass "another vendor's GPU held: asked, no NVIDIA set" ||
    { show "$W/amd.out"; fail "the AMD box's plan is wrong"; }
# The answers of gpu.in less the two Held GPU ones: a box with no second
# GPU is asked none.
printf '%s\n' \
    "" "" \
    "" \
    "" marco marcob "" host none 16384 "shell,firefox" "" yes yes "" \
    ab host vm1 3-5 "" "" "" "" "" "" \
    vm2 6-7 vm none shell "" yes "" "" \
    "" "" rescue "" "" \
    decoy "" orchid guest "" "" \
    "" > "$W/noheld.in"
# A box of its display GPU alone: no question.
dev_fn() {	# <dir> <addr> <class> <vendor> <device> <group>
	_d="$1/bus/pci/devices/$2"
	mkdir -p "$_d" "$1/kernel/iommu_groups/$6/devices"
	echo "$3" > "$_d/class"
	echo "$4" > "$_d/vendor"
	echo "$5" > "$_d/device"
	echo 0x8086 > "$_d/subsystem_vendor"
	echo 0x0000 > "$_d/subsystem_device"
	echo 0 > "$_d/boot_vga"
	ln -s "../../../kernel/iommu_groups/$6" "$_d/iommu_group"
	: > "$1/kernel/iommu_groups/$6/devices/$2"
}
dev_fn "$W/disp" 0000:00:02.0 0x030000 0x8086 0x7d55 1
echo 1 > "$W/disp/bus/pci/devices/0000:00:02.0/boot_vga"
GPUS="$W/disp" wizard "$W/noheld.in" "$W/disp.out" "$W/disp.plan"
[ "$_rc" = 0 ] && ! grep -q "for this VM" "$W/disp.out" &&
    ! grep -q "_gpu\[" "$W/disp.plan" &&
    pass "a display GPU alone: no held GPU asked, no line" ||
    { show "$W/disp.out"; fail "a display GPU alone: a held GPU asked"; }
# A NUC: its display GPU, an NPU (class 0x12, held, no VM is given one)
# and a NIC: no second GPU, no question.
cp -R "$W/disp" "$W/nuc"
dev_fn "$W/nuc" 0000:00:0b.0 0x120000 0x8086 0x7d1d 2
dev_fn "$W/nuc" 0000:57:00.0 0x020000 0x8086 0x125c 3
GPUS="$W/nuc" wizard "$W/noheld.in" "$W/nuc.out" "$W/nuc.plan"
[ "$_rc" = 0 ] && ! grep -q "for this VM" "$W/nuc.out" &&
    ! grep -q "_gpu\[" "$W/nuc.plan" &&
    pass "a NUC: an NPU and a NIC are no held GPU, none asked" ||
    { show "$W/nuc.out"; fail "a NUC: a held GPU asked"; }
# The box's cards at install:
# an Intel display GPU; NIC A (8086:15f3, the catch-all row, "none"),
# alone in group 12 but for a port, with a ROM; NIC B, the same row, in
# group 13 with a USB controller, with a ROM; an RTL8111, its own row
# allowed, with a ROM.  The box has an identity (product_uuid).
# <dir>: the box; <dir>.sha: NIC A's ROM's sha256 as the probe reads it.
dev_rom() {	# <dir> <addr>: a 512-byte image in a 64 KiB ROM BAR
	_d="$1/bus/pci/devices/$2"
	{ i=0; while [ $i -lt 6 ]; do echo "0x0 0x0 0x0"; i=$((i + 1)); done
	  echo "0x00000000fe000000 0x00000000fe00ffff 0x0000000000046200"
	} > "$_d/resource"
	printf 'U\252%s' "$2" | dd bs=512 conv=sync 2>/dev/null > "$_d/rom"
}
dev_box() {
	dev_fn "$1" 0000:00:02.0 0x030000 0x8086 0x9a49 1
	echo 1 > "$1/bus/pci/devices/0000:00:02.0/boot_vga"
	dev_fn "$1" 0000:59:00.0 0x020000 0x8086 0x15f3 12
	dev_fn "$1" 0000:00:1c.0 0x060400 0x8086 0x43bc 12
	dev_fn "$1" 0000:5a:00.0 0x020000 0x8086 0x10d3 13
	dev_fn "$1" 0000:5b:00.0 0x0c0330 0x1b21 0x1242 13
	dev_fn "$1" 0000:02:00.0 0x020000 0x10ec 0x8168 14
	for _a in 0000:59:00.0 0000:5a:00.0 0000:02:00.0; do
		dev_rom "$1" $_a
	done
	mkdir -p "$1/class/dmi/id"
	echo 12345678-90ab-4cde-8f01-23456789abcd > \
	    "$1/class/dmi/id/product_uuid"
	{ cat "$1/bus/pci/devices/0000:59:00.0/rom"
	  head -c 65024 /dev/zero | tr '\0' '\377'; } | sha256sum |
	    cut -d' ' -f1 > "$1.sha"
}
dev_box "$W/devs"
_sha=$(cat "$W/devs.sha")
{ cat "$W/noheld.in"; printf '%s\n' "" "" "" "" "" ""; } > "$W/devs.in"
GPUS="$W/devs" wizard "$W/devs.in" "$W/devs.out" "$W/devs.plan"
[ "$_rc" = 0 ] &&
    [ "$(grep -c 'Allow network card ' "$W/devs.out")" = 1 ] &&
    grep -q "Allow network card 0000:59:00.0 Intel Corporation Ethernet Controller I225-V? \[yes\] " \
    "$W/devs.out" &&
    grep -qx "nic_allow\[0000:59:00.0\]	= 8086:15f3:8086:0000" \
    "$W/devs.plan" &&
    [ "$(grep -c '^nic_allow' "$W/devs.plan")" = 1 ] &&
    pass "install: a card alone and unmeasured asked, yes by default" ||
    { show "$W/devs.out"; cat "$W/devs.plan"; fail "install: the cards asked wrong"; }
[ "$_rc" = 0 ] &&
    [ "$(grep -o 'ROM 0000:' "$W/devs.out" | wc -l)" = 2 ] &&
    grep -q "Approve ROM 0000:59:00.0 $(echo "$_sha" | cut -c1-8) Intel Corporation Ethernet Controller I225-V? \[yes\] " \
    "$W/devs.out" &&
    grep -q "Approve ROM 0000:02:00.0 [0-9a-f]\{8\} 10ec:8168? " "$W/devs.out" &&
    ! grep -q "ROM 0000:5a:00.0" "$W/devs.out" &&
    grep -qx "rom_approve\[0000:59:00.0\]	= $_sha" "$W/devs.plan" &&
    grep -q "^rom_approve\[0000:02:00.0\]	= [0-9a-f]\{64\}$" \
    "$W/devs.plan" &&
    pass "install: the ROMs of an allowed card and an allowed row asked" ||
    { show "$W/devs.out"; cat "$W/devs.plan"; fail "install: the ROMs asked wrong"; }
# No to each: no key; the ROM of a card not allowed not asked.
{ cat "$W/noheld.in"; printf '%s\n' no no no no; } > "$W/devno.in"
GPUS="$W/devs" wizard "$W/devno.in" "$W/devno.out" "$W/devno.plan"
[ "$_rc" = 0 ] && ! grep -q "^nic_allow\|^rom_approve" "$W/devno.plan" &&
    [ "$(grep -c 'ROM 0000:' "$W/devno.out")" = 1 ] &&
    ! grep -q "ROM 0000:59:00.0" "$W/devno.out" &&
    pass "install: no writes no key; a card refused, its ROM not asked" ||
    { show "$W/devno.out"; cat "$W/devno.plan"; fail "install: a no wrote a key"; }
# A name with an escape: a '?' on the screen; no pci.ids: the ids.
printf '8086  Intel\033[2J Corp\n\t15f3  I225-V\n' > "$W/esc.ids"
IDS="$W/esc.ids" GPUS="$W/devs" wizard "$W/devs.in" "$W/devesc.out" "$W/devesc.plan"
[ "$_rc" = 0 ] && ! grep -q "$(printf '\033')" "$W/devesc.out" &&
    grep -q "Allow network card 0000:59:00.0 Intel?\[2J Corp I225-V? " \
    "$W/devesc.out" &&
    pass "install: a control byte in a name shown as ?" ||
    { show "$W/devesc.out"; fail "install: a name's control byte on the screen"; }
IDS="$W/none.ids" GPUS="$W/devs" wizard "$W/devs.in" "$W/devnone.out" "$W/devnone.plan"
[ "$_rc" = 0 ] &&
    grep -q "Allow network card 0000:59:00.0 8086:15f3? " "$W/devnone.out" &&
    grep -q "Approve ROM 0000:59:00.0 [0-9a-f]\{8\} 8086:15f3? " \
    "$W/devnone.out" &&
    pass "install: no pci.ids: each card by its ids" ||
    { show "$W/devnone.out"; fail "install: no pci.ids, no ids shown"; }
# No identity: no card asked (no record binds it); off the media, none.
rm "$W/devs/class/dmi/id/product_uuid"
GPUS="$W/devs" wizard "$W/devs.in" "$W/devid.out" "$W/devid.plan"
[ "$_rc" = 0 ] && ! grep -q "network card" "$W/devid.out" &&
    ! grep -q "^nic_allow" "$W/devid.plan" &&
    pass "install: a box with no identity is asked no card" ||
    { show "$W/devid.out"; fail "install: a card asked with no identity"; }
! grep -q "Network? (none\|Network: \|static" "$W/dom0.out" &&
    ! grep -q "^network\|^address\|^gateway\|^dns" "$W/dom0.plan" &&
    pass "dom0: no network asked or said: the install type gives it" ||
    { show "$W/dom0.out"; fail "dom0: a network was asked or written"; }
! grep -q "Keyboard layout" "$W/dom0.out" &&
    ! grep -q "swmtool plan\|swmtool install\|INSTALL: \|WROTE: " \
    "$W/dom0.out" &&
    pass "the install media: no heading, and the tool never named" ||
    { show "$W/dom0.out"; fail "the media's screen speaks of the tool"; }
grep -q "'root': a system name\.$" "$W/dom0.out" &&
    grep -q "'marco': taken\.$" "$W/dom0.out" &&
    grep -qx "world_users\[ab\]	= marco,marcob" "$W/dom0.plan" &&
    pass "dom0: a reserved username and a taken one are asked again" ||
    fail "dom0: the A/B users are wrong"
grep -q "'shell,emacs': no set named emacs\.$" "$W/dom0.out" &&
    grep -qx \
    "world_packages\[ab\]	= shell,firefox,c-development,go-development" \
    "$W/dom0.plan" &&
    pass "dom0: an unknown package set is asked again" ||
    fail "dom0: the A/B package sets are wrong"
# A set's name given as a package is that set, once: added to the sets,
# not to the packages; a set given already is said and asked again.
grep -q "'c-development': a set given already\.$" "$W/dom0.out" &&
    ! grep -q "'go-development': not in" "$W/dom0.out" &&
    grep -qx "world_apps\[ab\]	= htop,mpv,nvidia-libs" "$W/dom0.plan" &&
    pass "dom0: a set named as a package is the set, once" ||
    fail "dom0: a set named as a package is wrong"
# Other packages: one a line, each asked of the repo at the question, so
# a name not there, not a name or given already is said and asked again;
# empty ends them; any kind of world.
grep -q "'htop mpv': letters, digits and \. _ + - only\.$" "$W/dom0.out" &&
    grep -q "'htop': htop given twice\.$" "$W/dom0.out" &&
    grep -q "'nosuch': not in https://repo-fastly.voidlinux.org/current" \
    "$W/dom0.out" &&
    grep -qx "world_apps\[ab\]	= htop,mpv,nvidia-libs" "$W/dom0.plan" &&
    grep -qx "world_apps\[rescue\]	= " "$W/dom0.plan" &&
    grep -qx "world_apps\[orchid\]	= mpv" "$W/dom0.plan" &&
    [ "$(ls -d "$W"/swmrepo.* 2>/dev/null)" = "$_ls0" ] &&
    pass "dom0: a package not in the repo is asked again; empty is none" ||
    { show "$W/dom0.out"; fail "dom0: the other packages are wrong"; }
# A package in the mirror's nonfree alone is taken: the install takes
# from both (fill.c).
! grep -q "'nvidia-libs': not in" "$W/dom0.out" &&
    pass "dom0: a package in the mirror's nonfree alone is taken" ||
    { show "$W/dom0.out"; fail "dom0: a nonfree package was refused"; }
! grep -q "does not say what it is" "$W/dom0.out" &&
    grep -q "World name? Type an answer\.$" "$W/dom0.out" &&
    grep -qx "world\[orchid\]	= decoy" "$W/dom0.plan" &&
    grep -qx "world_isolation\[orchid\]	= vm" "$W/dom0.plan" &&
    grep -qx "These answers name the decoy: keep them private." "$W/dom0.out" &&
    pass "dom0: a decoy has no default name, is a VM, and the plan is marked private" ||
    fail "dom0: the decoy is wrong"
grep -qx "world\[ab\]	= ab" "$W/dom0.plan" &&
    grep -qx "world\[rescue\]	= rescue" "$W/dom0.plan" &&
    grep -qx "world_packages\[rescue\]	= shell,rescue" "$W/dom0.plan" &&
    grep -qx "world_isolation\[rescue\]	= container" "$W/dom0.plan" &&
    ! grep -q "Rescue is root" "$W/dom0.out" &&
    pass "dom0: A/B and rescue, with their defaults; rescue is not asked its isolation" ||
    { show "$W/dom0.plan"; fail "dom0: the worlds are wrong"; }
# A container asked its network (host, on no menu, asked again), the
# ladder unsaid, guest by default, and process limit, its language
# the keyboard's, not asked; a
# decoy VM nothing, nothing said; rescue none.
_say="guest: the internet only; lan: the LAN only; full: both; none: no"
_say="$_say network."
grep -q "Network? (G)uest, (L)AN, (F)ull or (N)one \[g\]" "$W/dom0.out" &&
    ! grep -qF "$_say" "$W/dom0.out" &&
    grep -q "'host' is not an answer\. Type g, l, f or n\.$" "$W/dom0.out" &&
    grep -qx "world_net\[ab\]	= none" "$W/dom0.plan" &&
    ! grep -q "^Language\|^world_lang" "$W/dom0.out" "$W/dom0.plan" &&
    grep -qx "world_pids_max\[ab\]	= 16384" "$W/dom0.plan" &&
    pass "dom0: an A/B container is asked its session fields from menus" ||
    { show "$W/dom0.out"; fail "dom0: the A/B session fields are wrong"; }
! grep -q "A decoy" "$W/dom0.out" &&
    ! grep -q "^world_\(net\|lang\|pids_max\)\[orchid\]" "$W/dom0.plan" &&
    ! grep -q "^world_\(net\|lang\|pids_max\)\[rescue\]" "$W/dom0.plan" &&
    pass "dom0: a decoy VM is asked nothing, nothing said; rescue nothing" ||
    { show "$W/dom0.plan"; fail "dom0: the decoy's or rescue's fields"; }
# An A/B world's VM sessions: a world's name, host or a session's name asked
# again, bad or taken workspaces, or the world's last, asked again, the
# network a VM's.
grep -q "Another session in ab? (name, Enter when done) " "$W/dom0.out" &&
    grep -q "'ab': taken\.$" "$W/dom0.out" &&
    grep -q "'host': reserved\.$" "$W/dom0.out" &&
    grep -q "'vm1': taken\.$" "$W/dom0.out" &&
    grep -q "Workspaces? (e.g. 3-5 or 4,6) '11': workspaces are 1 to 10\.$" \
    "$W/dom0.out" &&
    grep -q "'4,6': taken\.$" "$W/dom0.out" &&
    grep -q "'1-2,6-10': leaves no workspace for ab\.$" "$W/dom0.out" &&
    grep -qx "world_session\[vm1\]	= ab" "$W/dom0.plan" &&
    grep -qx "world_session_ws\[vm1\]	= 3-5" "$W/dom0.plan" &&
    grep -qx "world_session_net\[vm1\]	= guest" "$W/dom0.plan" &&
    grep -qx "world_session\[vm2\]	= ab" "$W/dom0.plan" &&
    grep -qx "world_session_ws\[vm2\]	= 6-7" "$W/dom0.plan" &&
    grep -qx "world_session_kind\[vm1\]	= vm" "$W/dom0.plan" &&
    grep -qx "world_session_kind\[vm2\]	= container" "$W/dom0.plan" &&
    grep -qx "world_session_net\[vm2\]	= none" "$W/dom0.plan" &&
    grep -qx \
    "world_session_packages\[vm1\]	= shell,firefox,c-development,go-development" \
    "$W/dom0.plan" &&
    grep -qx "world_session_apps\[vm1\]	= " "$W/dom0.plan" &&
    grep -qx "world_session_packages\[vm2\]	= shell" "$W/dom0.plan" &&
    grep -qx "world_session_apps\[vm2\]	= mpv" "$W/dom0.plan" &&
    [ "$(grep -c '^world_session' "$W/dom0.plan")" = 16 ] &&
    pass "dom0: an A/B world takes sessions, workspaces, net and packages" ||
    { show "$W/dom0.out"; fail "dom0: the VM sessions are wrong"; }
# Disposables: asked of the world's own session and each other one, none
# by default; one that needs a GPU not offered on a box with none to
# share, and refused; a disposable's package sets, packages (each in the
# repo, as a session's) and program asked once, where a session first
# lists it, its own on Enter.
[ "$(grep -o "Disposables for \(ab\|vm1\|vm2\)? (viewer or 'none') \[none\] " \
    "$W/dom0.out" | wc -l)" = 4 ] &&
    ! grep -q "(viewer, browser" "$W/dom0.out" &&
    grep -q "'browser': no GPU here that VMs share\.$" "$W/dom0.out" &&
    grep -q "Package sets for the viewer? (comma list of .*) \[shell,documents\] " \
    "$W/dom0.out" &&
    grep -q "Package to add to the viewer? (Enter when done) " \
    "$W/dom0.out" &&
    [ "$(grep -c "'nosuch': not in" "$W/dom0.out")" = 2 ] &&
    [ "$(grep -o "Program the viewer runs? \[gvim -f\] " "$W/dom0.out" |
    wc -l)" = 1 ] &&
    ! grep -q "shape\|The viewer:" "$W/dom0.out" &&
    grep -q "'viewer': reserved\.$" "$W/dom0.out" &&
    grep -qx "world_disposables\[ab\]	= none" "$W/dom0.plan" &&
    grep -qx "world_session_disposables\[vm1\]	= viewer" "$W/dom0.plan" &&
    grep -qx "world_session_disposables\[vm2\]	= viewer" "$W/dom0.plan" &&
    grep -qx "shape_packages\[viewer\]	= shell,documents" "$W/dom0.plan" &&
    grep -qx "shape_apps\[viewer\]	= htop" "$W/dom0.plan" &&
    grep -qx "shape_program\[viewer\]	= gvim -f" "$W/dom0.plan" &&
    ! grep -q "browser" "$W/dom0.plan" &&
    pass "dom0: disposables asked of each session, each one's own once" ||
    { show "$W/dom0.out"; fail "dom0: the disposables are wrong"; }
[ "$(grep -o "Another session in ab" "$W/dom0.out" | wc -l)" = 7 ] &&
    [ "$(grep -o "Another session in" "$W/dom0.out" | wc -l)" = 7 ] &&
    ! grep -q "Another session in \(rescue\|orchid\)" "$W/dom0.out" &&
    pass "dom0: VM sessions are asked of an A/B world, not decoy or rescue" ||
    { show "$W/dom0.out"; fail "dom0: VM sessions asked of the wrong worlds"; }
! grep -q "^encrypt\|^packages\|^user\|^password" "$W/dom0.plan" &&
    pass "dom0: no encrypt, byol packages or login in the plan" ||
    fail "dom0: the plan carries byol keys"
[ "$(stat -c %a "$W/dom0.plan")" = 600 ] &&
    pass "dom0: the plan is 0600" || fail "dom0: the plan is not 0600"
! grep -q "Install? (" "$W/dom0.out" &&
    grep -qx "base           = dom0" "$W/dom0.plan" &&
    pass "the install media: the base given (-B), not asked again" ||
    { show "$W/dom0.out"; fail "the media asked the base, or laid another"; }
"$SWMTOOL" plan -B update -S "$W/sys" -R "$W/rel" -M "$W/media" \
    < /dev/null > "$W/badb.out" 2>&1
_rc=$?
[ "$_rc" = 2 ] && grep -q "usage: swmtool plan .*\[-B dom0|byol\]" \
    "$W/badb.out" &&
    pass "-B takes dom0 or byol alone: another is a usage error" ||
    { show "$W/badb.out"; fail "-B took a base that is none (rc $_rc)"; }
grep -qx "keyboard       = de" "$W/dom0.plan" &&
    grep -qx "timezone       = UTC" "$W/dom0.plan" &&
    ! grep -q "Keyboard layout\|timezone are you in" "$W/dom0.out" &&
    pass "dom0: the keyboard and the base given, not asked; timezone UTC" ||
    { show "$W/dom0.out"; fail "dom0: the keyboard or timezone is wrong"; }
MEDIA_KBD=xx
wizard "$W/dom0.in" "$W/kbdx.out" "$W/kbdx.plan"
unset MEDIA_KBD
[ "$_rc" = 1 ] && grep -q "\-K xx: unknown layout" "$W/kbdx.out" &&
    [ ! -e "$W/kbdx.plan" ] &&
    pass "dom0: a layout given (-K) the release did not compile: refused" ||
    { show "$W/kbdx.out"; fail "dom0: -K took a layout not on the media"; }
# No IOMMU, no dom0: the stick's dom0
# (-B) refused before a question, the owner told what to turn on; off the
# stick the wizard offers byol alone.
GPUS=$W/noiommu
wizard "$W/dom0.in" "$W/noiommu.out" "$W/noiommu.plan"
[ "$_rc" = 1 ] &&
    grep -q "This machine has no IOMMU: no dom0 install" "$W/noiommu.out" &&
    grep -q "Turn on VT-d or AMD-Vi in the firmware setup for a dom0" \
    "$W/noiommu.out" &&
    grep -q "\-B dom0: this machine has no IOMMU" "$W/noiommu.out" &&
    ! grep -q "Disk\|hostname" "$W/noiommu.out" &&
    [ ! -e "$W/noiommu.plan" ] &&
    pass "dom0 on a box with no IOMMU: refused, VT-d or AMD-Vi named" ||
    { show "$W/noiommu.out"; fail "dom0: a box with no IOMMU was taken"; }
off_media
printf '%s\n' dom0 > "$W/noiommu.in"
wizard "$W/noiommu.in" "$W/noiommu2.out"
on_media
unset GPUS
grep -q "Install? (B)yol \[b\]" "$W/noiommu2.out" &&
    ! grep -q "(D)om0" "$W/noiommu2.out" &&
    pass "no IOMMU: the wizard offers byol alone" ||
    { show "$W/noiommu2.out"; fail "no IOMMU: the wizard offered dom0"; }
if "$SWMTOOL" plan -S "$W/sys" -G "$W/nogpu" -R "$W/norel" \
    -M "$W/media" \
    -o "$W/norel.plan" < "$W/dom0.in" > "$W/norel.out" 2>&1; then
	fail "dom0: the wizard ran with no keymaps on the media"
else
	grep -q "release: no keymaps" "$W/norel.out" &&
	    [ ! -e "$W/norel.plan" ] &&
	    pass "dom0: no keymaps on the media: refused, no plan written" ||
	    { show "$W/norel.out"; fail "dom0: refused for another reason"; }
fi
grep -q "sdy .*removable" "$W/dom0.out" &&
    grep -qx "disk           = /dev/sdz" "$W/dom0.plan" &&
    pass "dom0: a USB disk is listed, and the default stays the fixed disk" ||
    fail "dom0: the USB disk is missing or became the default"
# A plan written by hand may still name a static address: install, not
# the wizard, refuses it, since no install lays one down yet.  Its decoy
# and its VM sessions name no network, so take none: nat with no dom0
# network is refused before, by name.
sed -e 's|^\(hostname .*\)|\1\
network        = static\
address        = 192.168.1.20/24\
gateway        = 192.168.1.1\
dns            = 192.168.1.1|' -e '/^world_net\[orchid\]/d' \
    -e '/^world_session_net\[/d' "$W/dom0.plan" > "$W/static.plan"
if "$SWMTOOL" install --dry-run "$W/static.plan" > "$W/inst.out" 2>&1; then
	fail "install took a static address it cannot lay down"
else
	grep -q "network = static: this install does not lay that down" \
	    "$W/inst.out" &&
	    pass "install refuses a static address (not yet laid down)" ||
	    { show "$W/inst.out"; fail "install refused it for another reason"; }
fi
printf 'world_session_net[vm1]\t= guest\n' >> "$W/static.plan"
if "$SWMTOOL" install --dry-run "$W/static.plan" > "$W/inst.out" 2>&1; then
	fail "install took guest for a VM on a dom0 with no network"
else
	grep -q "session vm1: .*network only with dom0's" \
	    "$W/inst.out" &&
	    pass "a VM's guest on a dom0 with no network is refused, said" ||
	    { show "$W/inst.out"; fail "guest refused for another reason"; }
fi
ls -a "$W" | grep -q '^\.swmplan' &&
    fail "a temp plan was left beside the plan" ||
    pass "no temp plan is left beside the plan"

# --- byol ----------------------------------------------------------------
# No password asked: install asks it, as a dom0's.  The advanced
# questions: the serial console (a VT refused), the swap and its fill, no
# hotplug (a dom0's policy), the repo.
printf '%s\n' \
    byol "" "" "" "" \
    "shell,go-development" \
    yes tty2 ttyS0,115200 4G no no "" "" > "$W/byol.in"
off_media
wizard "$W/byol.in" "$W/byol.out" "$W/byol.plan"
[ "$_rc" = 0 ] && grep -qx "WROTE: $W/byol.plan" "$W/byol.out" &&
    pass "byol: the wizard writes a plan that validates" ||
    { show "$W/byol.out"; fail "byol: the wizard failed (rc $_rc)"; }
_head="swmtool plan: $W/byol.plan"
[ "$(sed -n 1p "$W/byol.out")" = "$_head" ] &&
    grep -qx "INSTALL: swmtool install $W/byol.plan" "$W/byol.out" &&
    ! grep -q "The install questions\|The plan is valid" "$W/byol.out" &&
    pass "off the media: the tool's heading, and how to install the plan" ||
    { show "$W/byol.out"; fail "off the media the tool's words are wrong"; }
grep -qx "packages       = shell,go-development" "$W/byol.plan" &&
    ! grep -q "^user" "$W/byol.plan" &&
    ! grep -q "Password\|Login user\|Sessions\.  Each" "$W/byol.out" &&
    pass "byol: its package sets; the login and its password asked at install" ||
    { show "$W/byol.plan"; fail "byol: the login or packages are wrong"; }
! grep -q "^world\|^password" "$W/byol.plan" &&
    ! grep -q "The plan is valid\|Not done yet\|offline-crackable" \
    "$W/byol.out" &&
    pass "byol: no world, no password in the plan, no narration" ||
    { show "$W/byol.out"; fail "byol: worlds, a password or narration"; }
grep -qx "serial_console = ttyS0,115200" "$W/byol.plan" &&
    grep -qx "swap           = 4G" "$W/byol.plan" &&
    grep -qx "swap_fill      = no" "$W/byol.plan" &&
    grep -qx "dark           = no" "$W/byol.plan" &&
    ! grep -q "allow_hotplug\|Hotplug" "$W/byol.plan" "$W/byol.out" &&
    grep -qx "repo           = https://repo-fastly.voidlinux.org/current" \
    "$W/byol.plan" &&
    pass "byol: the advanced answers are written" ||
    fail "byol: the advanced answers are wrong"
grep -q "'tty2': not a serial port such as ttyS0,115200\.$" "$W/byol.out" &&
    ! grep -q "swmtool: 'tty2'" "$W/byol.out" &&
    ! grep -q "tty2" "$W/byol.plan" &&
    pass "byol: a VT for the serial console is asked again, no tool named" ||
    { show "$W/byol.out"; fail "byol: a VT was taken for the serial console"; }
# The TPM: asked on a box whose ACPI announces one (the -G sysfs), after
# dark, nothing said first; on a box with none, neither.
mkdir -p "$W/tpmsys/firmware/acpi/tables"
: > "$W/tpmsys/firmware/acpi/tables/TPM2"
! grep -q "^tpm" "$W/byol.plan" && ! grep -q "TPM" "$W/byol.out" &&
    pass "byol: no TPM on the box, no TPM asked" ||
    { show "$W/byol.out"; fail "byol: the TPM asked on a box with none"; }
awk '{ print } $0 == "no" && ++n == 2 { print "yes" }' "$W/byol.in" \
    > "$W/tbyol.in"
GPUS="$W/tpmsys" wizard "$W/tbyol.in" "$W/tbyol.out" "$W/tbyol.plan"
[ "$_rc" = 0 ] && grep -qx "tpm            = yes" "$W/tbyol.plan" &&
    grep -q "yes: the TPM alone; password: the TPM and the password." \
    "$W/tbyol.out" &&
    grep -q "Unlock by the TPM at boot? (N)o, (Y)es or (P)assword \[n\] " \
    "$W/tbyol.out" &&
    ! grep -q "This box has a TPM" "$W/tbyol.out" &&
    pass "byol: a box with a TPM is asked, yes written" ||
    { show "$W/tbyol.out"; fail "byol: the TPM question is wrong"; }
awk '{ print } $0 == "no" && ++n == 2 { print "password" }' "$W/byol.in" \
    > "$W/pbyol.in"
GPUS="$W/tpmsys" wizard "$W/pbyol.in" "$W/pbyol.out" "$W/pbyol.plan"
[ "$_rc" = 0 ] && grep -qx "tpm            = password" "$W/pbyol.plan" &&
    pass "byol: a box with a TPM is asked, password written" ||
    { show "$W/pbyol.out"; fail "byol: tpm = password not written"; }
# The media installs a byol too: its keyboard given (-K, no image's
# keymap), its login and sets asked, and the media's words (no tool, no
# "Install it"); the VT not given, its refusal names the tool.
sed -e 1,2d -e '/^tty2$/d' "$W/byol.in" > "$W/mbyol.in"
MEDIA_BASE=byol
on_media
wizard "$W/mbyol.in" "$W/mbyol.out" "$W/mbyol.plan"
off_media
MEDIA_BASE=
[ "$_rc" = 0 ] && [ -s "$W/mbyol.plan" ] &&
    ! grep -q "swmtool\|INSTALL: \|The plan is valid" "$W/mbyol.out" &&
    grep -qx "base           = byol" "$W/mbyol.plan" &&
    grep -qx "keyboard       = de" "$W/mbyol.plan" &&
    ! grep -q "Keyboard layout" "$W/mbyol.out" &&
    grep -qx "packages       = shell,go-development" "$W/mbyol.plan" &&
    pass "the install media: a byol, its keyboard given, its sets asked" ||
    { show "$W/mbyol.out"; fail "the media does not lay a byol"; }

# A byol's sessions: host refused as a name, a container on 3-4 (the
# default isolation, guest by default, shell by default) in the share, a
# VM whose workspace another has asked again, with no network and an
# app; each written as session keys, and the plan installs (dry run).
printf '%s\n' \
    byol "" "" "" "" "" no \
    host dev-a 3-4 "" "" "" "" yes viewer "" "" "" \
    dev-b 4 5 vm none "" htop "" no "" "" > "$W/bs.in"
wizard "$W/bs.in" "$W/bs.out" "$W/bs.plan"
[ "$_rc" = 0 ] && grep -q "'host': reserved\.$" "$W/bs.out" &&
    grep -q "'4': taken\.$" "$W/bs.out" &&
    grep -qx "session\[dev-a\]	= container" "$W/bs.plan" &&
    grep -qx "session_ws\[dev-a\]	= 3-4" "$W/bs.plan" &&
    grep -qx "session_net\[dev-a\]	= guest" "$W/bs.plan" &&
    grep -qx "session_packages\[dev-a\]	= shell" "$W/bs.plan" &&
    grep -qx "session_share\[dev-a\]	= yes" "$W/bs.plan" &&
    grep -qx "session\[dev-b\]	= vm" "$W/bs.plan" &&
    grep -qx "session_ws\[dev-b\]	= 5" "$W/bs.plan" &&
    grep -qx "session_net\[dev-b\]	= none" "$W/bs.plan" &&
    grep -qx "session_apps\[dev-b\]	= htop" "$W/bs.plan" &&
    grep -qx "session_share\[dev-b\]	= no" "$W/bs.plan" &&
    grep -qx "session_disposables\[dev-a\]	= viewer" "$W/bs.plan" &&
    grep -qx "session_disposables\[dev-b\]	= none" "$W/bs.plan" &&
    ! grep -q "^world" "$W/bs.plan" &&
    pass "byol: its sessions asked, written as session keys" ||
    { show "$W/bs.out"; show "$W/bs.plan" 2>/dev/null
      fail "byol: the sessions are wrong (rc $_rc)"; }
"$SWMTOOL" install --dry-run -S "$W/sys" "$W/bs.plan" > "$W/bs.dry" 2>&1 &&
    grep -q "fill dev-a's root (swmtool fill root)" "$W/bs.dry" &&
    grep -q "fill dev-b's root (swmtool fill root)" "$W/bs.dry" &&
    grep -q "fill share (swmtool fill share)" "$W/bs.dry" &&
    grep -q "fill viewer's root (swmtool fill root)" "$W/bs.dry" &&
    grep -q "give viewer's disk to 0:0" "$W/bs.dry" &&
    pass "byol: a plan with sessions installs (dry run)" ||
    { show "$W/bs.dry"; fail "byol: the sessions' plan does not install"; }

# --- a repo without the packages is asked again, not found at the end ---
# A mirror's root (its repodata is under /current), then a directory
# with none: each said and asked again; then the mirror's /current.
mkdir -p "$W/repo-empty" "$W/repo-dir"
: > "$W/repo-dir/$_arch"
printf '%s\n' byol "" "" "" "" \
    "shell,go-development" yes ttyS0,115200 "" "" "" http://mirror.test \
    "$W/repo-empty" http://mirror.test/current "" > "$W/mirror.in"
wizard "$W/mirror.in" "$W/mirror.out" "$W/mirror.plan"
[ "$_rc" = 0 ] &&
    grep -q "'http://mirror.test': has no $_arch\.$" \
    "$W/mirror.out" &&
    grep -q "'$W/repo-empty': has no $_arch\.$" "$W/mirror.out" &&
    grep -qx "repo           = http://mirror.test/current" "$W/mirror.plan" &&
    ! grep -q "plain http" "$W/mirror.out" &&
    pass "a repo without the packages is said, and the repo asked again" ||
    { show "$W/mirror.out"; fail "a repo without the packages was taken"; }
printf '%s\n' byol "" "" "" "" \
    "shell,go-development" yes ttyS0,115200 "" "" "" "$W/repo-dir" "" \
    > "$W/rdir.in"
wizard "$W/rdir.in" "$W/rdir.out" "$W/rdir.plan"
[ "$_rc" = 0 ] && grep -qx "repo           = $W/repo-dir" "$W/rdir.plan" &&
    pass "a directory with the repodata is taken as the repo" ||
    { show "$W/rdir.out"; fail "a directory with the repodata was refused"; }

on_media

# --- dom0's advanced repo: the worlds' packages, so the glibc mirror ------
# swap (a size here) and swap_fill (no here) asked after allow_hotplug,
# a dom0's only.
printf '%s\n' "" "" yes "" 8G no "" "" a b "" "" "" "" "" "" "" "" done \
    > "$W/dom0r.in"
wizard "$W/dom0r.in" "$W/dom0r.out" "$W/dom0r.plan"
[ "$_rc" = 0 ] &&
    grep -qx "repo           = https://repo-fastly.voidlinux.org/current" \
    "$W/dom0r.plan" &&
    pass "dom0: the advanced repo defaults to the glibc mirror (worlds)" ||
    { show "$W/dom0r.plan"; fail "dom0: the advanced repo default is wrong"; }
grep -q "Fill the swap with random data? \[yes\] " "$W/dom0r.out" &&
    ! grep -q "earlier system" "$W/dom0r.out" &&
    grep -qx "swap_fill      = no" "$W/dom0r.plan" &&
    pass "dom0: advanced asks the fill, no prose, writes it" ||
    { show "$W/dom0r.out"; fail "dom0: swap_fill not asked or not written"; }
! grep -q "Serial console" "$W/dom0r.out" &&
    ! grep -q serial_console "$W/dom0r.plan" &&
    pass "dom0: advanced asks no serial console, byol's alone" ||
    { show "$W/dom0r.out"; fail "dom0: the serial console was asked"; }
printf '%s\n' "" "" yes "" "" "" "" "" a b "" "" "" "" "" "" "" "" done \
    > "$W/dom0f.in"
wizard "$W/dom0f.in" "$W/dom0f.out" "$W/dom0f.plan"
[ "$_rc" = 0 ] && grep -qx "swap_fill      = yes" "$W/dom0f.plan" &&
    pass "dom0: swap_fill defaults to yes" ||
    { show "$W/dom0f.out"; fail "dom0: the swap_fill default is not yes"; }
grep -qx "swap           = 8G" "$W/dom0r.plan" &&
    grep -qx "swap           = auto" "$W/dom0f.plan" &&
    pass "dom0: advanced asks the swap size, auto by default" ||
    { show "$W/dom0r.plan";
      fail "dom0: the swap size not asked or not written"; }
# A bad size is asked again; none asks no fill.
printf '%s\n' "" "" yes "" 7 none "" "" a b "" "" "" "" "" "" "" "" done \
    > "$W/dom0n.in"
wizard "$W/dom0n.in" "$W/dom0n.out" "$W/dom0n.plan"
[ "$_rc" = 0 ] && grep -qx "swap           = none" "$W/dom0n.plan" &&
    [ "$(grep -o "Swap size? (auto" "$W/dom0n.out" | wc -l)" -ge 2 ] &&
    pass "dom0: a bad swap size is asked again" ||
    { show "$W/dom0n.out"; fail "dom0: a bad swap size was taken"; }
! grep -q "Fill the swap with random data" "$W/dom0n.out" &&
    ! grep -q swap_fill "$W/dom0n.plan" &&
    pass "dom0: swap none asks no fill" ||
    { show "$W/dom0n.out"; fail "dom0: swap none still asked the fill"; }
! grep -q "Fill the swap with random data" "$W/dom0.out" "$W/bs.out" &&
    ! grep -q swap_fill "$W/dom0.plan" "$W/bs.plan" &&
    grep -q "Fill the swap with random data? \[yes\] " \
    "$W/byol.out" &&
    pass "swap_fill is not asked without advanced; a byol's is, as a dom0's" ||
    fail "swap_fill asked without advanced, or not of a byol"

# --- dom0's backup disk: a USB disk, by its by-id name, after the worlds --
# A box of its own (SYS, DEVROOT): sdz the install disk, sdx a SATA disk,
# sdu a USB disk, sdv a USB disk udev names nothing, sdm the stick (USB,
# its partition labelled as the media's); udev's links, a partition's
# and a wwn- one among them.  dev1 has sdz's alone.
# <dir> <name> <sectors> <removable>: a disk, on USB when dir is usb.
bdisk() {
	if [ "$1" = usb ]; then
		mkdir -p "$W/bdev/usb1/1-1/block/$2"
		ln -s "../bdev/usb1/1-1/block/$2" "$W/bsys/$2"
	else
		mkdir -p "$W/bsys/$2"
	fi
	echo "$3" > "$W/bsys/$2/size"
	echo "$4" > "$W/bsys/$2/removable"
}
mkdir -p "$W/bsys" "$W/dev/disk/by-id" "$W/dev1/disk/by-id"
bdisk ata sdz 134217728 0
bdisk ata sdx 67108864 0
bdisk usb sdu 268435456 1
bdisk usb sdv 268435456 1
bdisk usb sdm 16777216 1
mkdir -p "$W/bsys/sdm/sdm1"
# sdm1's node: a FAT32 boot sector labelled SWMINSTALL.
head -c 512 /dev/zero > "$W/dev/sdm1"
printf 'SWMINSTALL ' | dd of="$W/dev/sdm1" bs=1 seek=71 conv=notrunc 2>/dev/null
printf 'FAT32   ' | dd of="$W/dev/sdm1" bs=1 seek=82 conv=notrunc 2>/dev/null
printf '\125\252' | dd of="$W/dev/sdm1" bs=1 seek=510 conv=notrunc 2>/dev/null
ln -s ../../sdz "$W/dev/disk/by-id/ata-Fixture_Disk_SZ"
ln -s ../../sdx "$W/dev/disk/by-id/ata-Data_Disk_SX"
ln -s ../../sdu "$W/dev/disk/by-id/wwn-0x5000c500a1b2c3d4"
ln -s ../../sdu "$W/dev/disk/by-id/usb-WD_Elements_SU-0:0"
ln -s ../../sdu1 "$W/dev/disk/by-id/usb-WD_Elements_SU-0:0-part1"
ln -s ../../sdm "$W/dev/disk/by-id/usb-Stick_SM-0:0"
ln -s ../../sdz "$W/dev1/disk/by-id/ata-Fixture_Disk_SZ"
# After the worlds: the install disk, the SATA disk, the stick and the
# disk with no name each refused by name, then sdu, its serial's link.
printf '%s\n' "" "" yes "" "" "" "" "" a b "" "" "" "" "" "" "" "" done \
    sdz sdx sdm sdv sdu > "$W/bk.in"
SYS="$W/bsys" DEVROOT="$W/dev" wizard "$W/bk.in" "$W/bk.out" "$W/bk.plan"
[ "$_rc" = 0 ] && grep -q "Backup disk? (sdu or none) \[none\] " "$W/bk.out" &&
    grep -q "'sdz': the install disk\.$" "$W/bk.out" &&
    grep -q "'sdx': not USB\.$" "$W/bk.out" &&
    grep -q "'sdm': the install stick\.$" "$W/bk.out" &&
    grep -q "'sdv': no by-id name\.$" "$W/bk.out" &&
    grep -qx "backup_disk    = /dev/disk/by-id/usb-WD_Elements_SU-0:0" \
    "$W/bk.plan" &&
    [ "$(sed -n '$p' "$W/bk.plan")" = \
    "backup_disk    = /dev/disk/by-id/usb-WD_Elements_SU-0:0" ] &&
    pass "dom0: a USB backup disk asked after the worlds, by-id in the plan" ||
    { show "$W/bk.out"; fail "dom0: the backup disk not asked or not written"; }
printf '%s\n' "" "" yes "" "" "" "" "" a b "" "" "" "" "" "" "" "" done "" \
    > "$W/bkn.in"
SYS="$W/bsys" DEVROOT="$W/dev" wizard "$W/bkn.in" "$W/bkn.out" "$W/bkn.plan"
[ "$_rc" = 0 ] && grep -q "Backup disk? (" "$W/bkn.out" &&
    ! grep -q backup_disk "$W/bkn.plan" &&
    pass "dom0: backup disk none by default, no key" ||
    { show "$W/bkn.out"; fail "dom0: backup disk none wrote a key"; }
# No second USB disk by id; no advanced; an A/B world a VM: none asked.
printf '%s\n' "" "" yes "" "" "" "" "" a b "" "" "" "" "" "" "" "" done \
    > "$W/bk1.in"
SYS="$W/bsys" DEVROOT="$W/dev1" wizard "$W/bk1.in" "$W/bk1.out" "$W/bk1.plan"
printf '%s\n' "" "" yes "" "" "" "" "" a b vm "" "" "" "" "" "" done \
    > "$W/bkv.in"
SYS="$W/bsys" DEVROOT="$W/dev" wizard "$W/bkv.in" "$W/bkv.out" "$W/bkv.plan"
[ "$_rc" = 0 ] && ! grep -q "Backup disk" "$W/bk1.out" "$W/dom0r.out" \
    "$W/bkv.out" &&
    ! grep -q backup_disk "$W/bk1.plan" "$W/dom0r.plan" "$W/bkv.plan" &&
    grep -qx "world_isolation\[ab\]	= vm" "$W/bkv.plan" &&
    pass "dom0: no USB disk by id, or no A/B home: none asked" ||
    { show "$W/bkv.out"; fail "dom0: backup disk asked with nothing to back"; }
MEDIA_BASE=byol
SYS="$W/bsys" DEVROOT="$W/dev" wizard "$W/mbyol.in" "$W/bkb.out" \
    "$W/bkb.plan"
MEDIA_BASE=
[ "$_rc" = 0 ] && grep -q "Swap size? (auto" "$W/bkb.out" &&
    ! grep -q "Backup disk" "$W/bkb.out" &&
    ! grep -q backup_disk "$W/bkb.plan" &&
    pass "byol: advanced asks no backup disk" ||
    { show "$W/bkb.out"; fail "byol: a backup disk asked"; }

# --- other packages: a repo on a path; no network --------------------------
# A path's own index is asked (nothing fetched); a name not there, again.
# A path with no nonfree is no fault: a name only there is not found.
printf '%s\n' "" "" yes "" "" "" "$W/repo-dir" "" a b "" "" "" \
    "" nosuch nvidia-libs htop "" "" "" "" done > "$W/appdir.in"
wizard "$W/appdir.in" "$W/appdir.out" "$W/appdir.plan"
[ "$_rc" = 0 ] && grep -q "'nosuch': not in $W/repo-dir" "$W/appdir.out" &&
    grep -q "'nvidia-libs': not in $W/repo-dir" "$W/appdir.out" &&
    grep -qx "world_apps\[ab\]	= htop" "$W/appdir.plan" &&
    pass "other packages are asked of a repo on a path, its own index" ||
    { show "$W/appdir.out"; fail "other packages from a path repo are wrong"; }
# No network (the fetch fails): a name cannot be found, so is asked again;
# empty asks nothing of the repo, and is taken.
printf '%s\n' "" "" "" "" a b "" "" "" "" htop "" "" "" "" done > "$W/nonet.in"
FETCH=false
wizard "$W/nonet.in" "$W/nonet.out" "$W/nonet.plan"
FETCH=
[ "$_rc" = 0 ] && grep -q "current/.*-repodata: unreadable" \
    "$W/nonet.out" && ! grep -q "'htop' is not in" "$W/nonet.out" && grep -qx "world_apps\[ab\]	= " "$W/nonet.plan" &&
    pass "no network: said as such, asked again; empty taken unchecked" ||
    { show "$W/nonet.out"; fail "no network: the other packages are wrong"; }

# --- the disk list: each disk's model; a disk with data, taken unsaid ----
grep -q "sdz .*Fixture Disk" "$W/byol.out" &&
    pass "the wizard shows each disk's model" ||
    { show "$W/byol.out"; fail "the model is not shown"; }
sed '3s/^$/sdx/' "$W/byol.in" > "$W/sdx.in"
off_media
wizard "$W/sdx.in" "$W/sdx.out" "$W/sdx.plan"
on_media
[ "$_rc" = 0 ] && grep -q "sdx .*has data" "$W/sdx.out" &&
    ! grep -q "holds data\|--force" "$W/sdx.out" &&
    grep -qx "disk           = /dev/sdx" "$W/sdx.plan" &&
    pass "a disk with data, typed, is taken; the list says it, no more" ||
    { show "$W/sdx.out"; fail "a disk with data: wrong words or not taken"; }
grep -q "^Which disk to install on? (all its data is erased) \[sdz\] " "$W/byol.out" &&
    pass "the disk prompt says it is wiped, the blank disk the default" ||
    { show "$W/byol.out"; fail "the disk prompt is wrong"; }
# On the media, which runs the install itself: taken, no more said.
printf '%s\n' sdx "" "" "" a b "" "" "" "" "" "" "" "" done > "$W/sdxm.in"
wizard "$W/sdxm.in" "$W/sdxm.out" "$W/sdxm.plan"
[ "$_rc" = 0 ] && ! grep -q "holds data\|erases\|--force" "$W/sdxm.out" &&
    grep -qx "disk           = /dev/sdx" "$W/sdxm.plan" &&
    pass "the media: a disk with data is taken, no more said" ||
    { show "$W/sdxm.out"; fail "the media's disk with data is wrong"; }
# A build box: the release beside the wizard, no mark.  Off the media: the
# base asked, the tool's words, a dom0's keyboard asked, one the release
# has: the layouts listed, again for '?'; xx, which it has not, asked again.
printf '%s\n' "" "?" xx de sdx "" "" "" a b "" "" "" "" "" "" "" "" done \
    > "$W/box.in"
REL="$W/rel"
MARK="$W/nomedia"
wizard "$W/box.in" "$W/box.out" "$W/box.plan"
on_media
_head="swmtool plan: $W/box.plan"
[ "$_rc" = 0 ] && [ "$(sed -n 1p "$W/box.out")" = "$_head" ] &&
    grep -q "^Install? (D)om0 or (B)yol \[d\] " "$W/box.out" &&
    grep -qx "base           = dom0" "$W/box.plan" &&
    grep -q "'xx' is not an answer\. Type a layout's name, or '?'\.$" \
    "$W/box.out" &&
    [ "$(grep -o "Keyboard layouts: us de$" "$W/box.out" | wc -l)" = 2 ] &&
    grep -q "Keyboard layout? (name, or '?' for the list) \[us\] " \
    "$W/box.out" &&
    grep -qx "keyboard       = de" "$W/box.plan" &&
    grep -qx "INSTALL: swmtool install $W/box.plan" "$W/box.out" &&
    ! grep -q "The install questions\|The plan is valid\|install media)" \
    "$W/box.out" &&
    pass "a release beside the wizard is not the media: the base asked" ||
    { show "$W/box.out"; fail "a build box was taken for the media"; }
grep -qx "disk           = /dev/sdx" "$W/box.plan" &&
    ! grep -q "holds data\|erases\|--force" "$W/box.out" &&
    pass "a build box: a disk with data is taken, no more said" ||
    { show "$W/box.out"; fail "a build box's disk with data is wrong"; }

# --- end to end: a plan naming the USB disk, resolved by install ----------
sed 's|^disk .*|disk           = /dev/sdy|' "$W/byol.plan" > "$W/usb.plan"
"$SWMTOOL" install -S "$W/sys" --dry-run "$W/usb.plan" > "$W/usb.out" 2>&1 &&
    grep -q "/dev/sdy" "$W/usb.out" &&
    pass "install resolves a plan's USB disk (a dry run)" ||
    { show "$W/usb.out"; fail "install did not resolve the USB disk"; }
sed 's|^disk .*|disk           = /dev/sdy1|' "$W/byol.plan" > "$W/usbp.plan"
if "$SWMTOOL" install -S "$W/sys" --dry-run "$W/usbp.plan" \
    > "$W/usbp.out" 2>&1; then
	fail "install took a partition of the USB disk"
else
	grep -q "not whole disk" "$W/usbp.out" &&
	    pass "install refuses a partition of the USB disk" ||
	    { show "$W/usbp.out"; fail "refused for another reason"; }
fi

# --- an abort: out of answers mid-world; the old plan stays --------------
echo "the old plan" > "$W/old.plan"
printf '%s\n' "" "" "" "" a > "$W/short.in"
wizard "$W/short.in" "$W/short.out" "$W/old.plan"
[ "$_rc" != 0 ] && grep -q "aborted" "$W/short.out" &&
    pass "a wizard out of answers stops with 'aborted'" ||
    fail "a wizard out of answers did not stop"
[ "$(cat "$W/old.plan")" = "the old plan" ] &&
    ! ls -a "$W" | grep -q '^\.swmplan' &&
    pass "an abort leaves the plan that was there, and no temp file" ||
    fail "an abort touched the plan or left a temp file"

# --- stdout: the plan printed whole, after the questions -----------------
printf '%s\n' sdy "" "" "" a b "" "" "" "" "" "" "" "" done > "$W/std.in"
wizard "$W/std.in" "$W/std.out"
sed -n '/^# ---- plan ----$/,$p' "$W/std.out" > "$W/std.plan"
[ "$_rc" = 0 ] && grep -qx "world_users\[ab\]	= a,b" "$W/std.plan" &&
    ! sed -n '/^# ---- plan ----$/,$p' "$W/std.out" | grep -q '? ' &&
    ! sed -n '1,/^# ---- plan ----$/p' "$W/std.out" |
    grep -q '^world' &&
    pass "stdout: the plan comes whole, after every question" ||
    { show "$W/std.out"; fail "stdout: the plan is mixed with the questions"; }
grep -qx "disk           = /dev/sdy" "$W/std.plan" &&
    pass "a USB disk typed by name is taken" ||
    fail "a USB disk typed by name was not taken"

# --- a menu: by its letters, or its words, in any case ------------------
# Each choice by its letter, its default the letter; a letter, an
# upper-case one, or a word in capitals taken; an answer no menu takes
# said with the letters it takes; done's letter o, as decoy holds d.
printf '%s\n' sdy "" "" "" a b x V N SHELL "" "" "" "" "" x O > "$W/menu.in"
wizard "$W/menu.in" "$W/menu.out" "$W/menu.plan"
[ "$_rc" = 0 ] &&
    grep -q "Isolation? (C)ontainer or (V)M \[c\] " "$W/menu.out" &&
    grep -q "'x' is not an answer\. Type c or v\.$" "$W/menu.out" &&
    grep -q "Add a world? (R)escue, (D)ecoy, (A)/B or D(o)ne \[r\] " \
    "$W/menu.out" &&
    grep -q "'x' is not an answer\. Type r, d, a or o\.$" "$W/menu.out" &&
    grep -q "'SHELL': no set named SHELL\.$" "$W/menu.out" &&
    grep -qx "world_isolation\[ab\]	= vm" "$W/menu.plan" &&
    grep -qx "world_net\[ab\]	= none" "$W/menu.plan" &&
    ! grep -q "^world\[rescue\]" "$W/menu.plan" &&
    pass "a menu takes its letters and its words, in any case" ||
    { show "$W/menu.out"; fail "a menu's letters or words are wrong"; }
# Every disk holds data: no default, and Enter says what to type.
mkdir -p "$W/full/sdx/sdx1"
echo 67108864 > "$W/full/sdx/size"
echo 0 > "$W/full/sdx/removable"
printf '%s\n' "" sdx "" "" "" a b "" "" "" "" "" "" "" "" done > "$W/full.in"
SYS="$W/full" wizard "$W/full.in" "$W/full.out" "$W/full.plan"
[ "$_rc" = 0 ] &&
    grep -q "Type the name of a disk, such as sdx\.$" "$W/full.out" &&
    grep -qx "disk           = /dev/sdx" "$W/full.plan" &&
    pass "an empty disk answer with no default says what to type" ||
    { show "$W/full.out"; fail "an empty disk answer was not said"; }

# --- the world cap: an A/B world and seven more, then no more asked ------
{
	printf '%s\n' "" "" "" "" a0 b0 "" "" "" "" "" yes yes "" ""
	# The first extra world is first given the name already taken, "ab",
	# and four VM sessions, the most: a fifth is not asked.
	printf '%s\n' ab ab w1 a1 b1 "" "" "" "" "" yes no "" s1 1 "" "" "" \
	    "" yes "" s2 2 "" "" "" "" "" "" s3 3 "" "" "" "" "" "" s4 4 "" \
	    "" "" "" "" ""
	for _i in 2 3 4 5 6 7; do
		printf '%s\n' ab "w$_i" "a$_i" "b$_i" "" "" "" "" "" "" "" ""
	done
} > "$W/cap.in"
wizard "$W/cap.in" "$W/cap.out" "$W/cap.plan"
[ "$_rc" = 0 ] && [ "$(grep -c '^world\[' "$W/cap.plan")" = 8 ] &&
    [ "$(grep -o 'Add a world?' "$W/cap.out" | wc -l)" = 7 ] &&
    grep -q "'ab': taken\.$" "$W/cap.out" &&
    pass "the worlds stop at eight; a name given twice is asked again" ||
    { tail -5 "$W/cap.out"; fail "the world cap does not hold"; }
[ "$(grep -o 'Another session in w1' "$W/cap.out" | wc -l)" = 4 ] &&
    [ "$(grep -c '^world_session\[' "$W/cap.plan")" = 4 ] &&
    grep -qx "world_session_ws\[s4\]	= 4" "$W/cap.plan" &&
    pass "a world's VM sessions stop at four" ||
    { show "$W/cap.plan"; fail "the VM session cap does not hold"; }
# Each A/B world's share its own: enabled or not, then each session asked
# to join, its own first, no by default; not enabled, none asked to join;
# no share between worlds asked.
[ "$(grep -o 'Share /share between sessions? \[no\]' \
    "$W/cap.out" | wc -l)" = 8 ] &&
    [ "$(grep -o 'Put \(ab\|w1\) in the share? \[no\]' \
    "$W/cap.out" | wc -l)" = 2 ] &&
    [ "$(grep -o 'Put s[1-4] in the share? \[no\]' \
    "$W/cap.out" | wc -l)" = 4 ] &&
    grep -qx "world_share\[ab\]	= yes" "$W/cap.plan" &&
    grep -qx "world_share\[w1\]	= no" "$W/cap.plan" &&
    grep -qx "world_share\[w2\]	= no" "$W/cap.plan" &&
    grep -qx "world_session_share\[s1\]	= yes" "$W/cap.plan" &&
    grep -qx "world_session_share\[s2\]	= no" "$W/cap.plan" &&
    grep -qx "world_share\[ab\]	= yes" "$W/dom0.plan" &&
    grep -qx "world_session_share\[vm1\]	= no" "$W/dom0.plan" &&
    grep -qx "world_session_share\[vm2\]	= yes" "$W/dom0.plan" &&
    ! grep -q "^world_share\[\(rescue\|orchid\)\]" "$W/dom0.plan" &&
    ! grep -q "Worlds that share\|^share" "$W/cap.out" "$W/cap.plan" &&
    pass "share: each session asked, its world's own first, no by default, y for yes" ||
    { tail -8 "$W/cap.out"; fail "share: asked wrong, or not written"; }

tally_done
