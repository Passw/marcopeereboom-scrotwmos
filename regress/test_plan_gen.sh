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
# off the menu beside the switch, asked again), language and process
# limit, each from its menu; the decoy, a VM, its network alone, nat by
# default; the rescue world nothing.  An A/B world is
# asked its VM sessions: a world's name or host asked again, workspaces
# out of range, another session's or the world's last asked again, a
# VM's network, its own package sets (its world's by default) and other
# packages; four at most; the decoy and rescue none.  A hand-written plan
# naming nat for a VM on a dom0 with no network is refused by name.  A
# byol run answers a login, its package sets and the advanced questions,
# off the media and on it (the base is asked on both), and is not asked
# a network: dhcp; and its sessions, each written as session keys (a
# name, workspaces of its own, the host keeping one, a container or a VM,
# its network, sets and packages, the share), the plan installing in a
# dry run.  Each plan must be written only once it parses; an
# abort leaves the file that was there; the stdout form prints the plan
# whole, after the questions; the worlds stop at INSTALL_WORLDS_MAX; each
# A/B world is asked whether to enable its share, then each of its
# sessions asked to join it, its own first, no by default (none asked when
# it is not enabled), and no share between worlds is.  A dom0's advanced
# questions ask the swap size (auto by default; a bad one asked again)
# and the fill (yes by
# default; not asked when the swap is none); a byol, or a run without
# them, is asked neither.  A dom0 is asked its keyboard after the base,
# as a byol is, and only a layout the release compiled (keymaps/) is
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
PLAN=64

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
    "http://mirror.test/current/$_arch" > "$W/fetch.ok"
# xbps-query's stand-in: -r <dir> --repository=<repo> -R <name>; the
# repo's index must be there (fetched, or the path's own) and <name> in
# query.ok.  FETCH, when set, is the fetch instead (false: no network).
printf '%s\n' '#!/bin/sh' \
    "[ \"\$1\" = -r ] && [ \"\$4\" = -R ] &&" \
    "    [ -f \"\${3#--repository=}/$_arch\" ] &&" \
    "    grep -qxF \"\$5\" '$W/query.ok'" > "$W/query"
chmod +x "$W/query"
printf '%s\n' htop mpv > "$W/query.ok"
show() { sed 's/^/    /' "$1"; }
# <in> <out> [plan]: run the wizard; its rc in _rc.
# The release directory beside the wizard, REL, and the media's mark,
# MARK: on the media by default; off it (nomedia) a byol run has no
# release (norel).  The base is asked on both: on the media the wizard
# answers it MEDIA_BASE first ("", dom0, unless named), then a dom0's
# keyboard MEDIA_KBD (de unless named).
on_media() { REL="$W/rel"; MARK="$W/media"; }
off_media() { REL="$W/norel"; MARK="$W/nomedia"; }
on_media
wizard() {
	{ [ "$MARK" != "$W/media" ] || printf '%s\n' "${MEDIA_BASE:-}"
	  [ "$MARK" != "$W/media" ] || [ "${MEDIA_BASE:-}" = byol ] ||
	      printf '%s\n' "${MEDIA_KBD-de}"
	  cat "$1"; } > "$W/wizard.in"
	if [ -n "${3:-}" ]; then
		"$SWMTOOL" plan -S "$W/sys" -G "${GPUS:-$W/nogpu}" -R "$REL" \
		    -M "$MARK" \
		    -F "${FETCH:-$W/fetch}" -Q "$W/query" -o "$3" \
		    < "$W/wizard.in" > "$2" 2>&1
	else
		"$SWMTOOL" plan -S "$W/sys" -G "${GPUS:-$W/nogpu}" -R "$REL" \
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
    "" root marco marco marcob "" host none "" 16384 "shell,emacs" \
    "shell,firefox,c-development" "htop mpv" nosuch htop mpv htop "" yes yes \
    ab host vm1 11 3-5 "" "" "" "" "" \
    vm1 vm2 4,6 1-2,6-10 6-7 container none shell mpv "" yes "" \
    "" "" rescue "" "" \
    decoy "" orchid guest "" mpv "" \
    "" > "$W/dom0.in"
_ls0=$(ls -d "$W"/swmrepo.* 2>/dev/null)
wizard "$W/dom0.in" "$W/dom0.out" "$W/dom0.plan"
[ "$_rc" = 0 ] && grep -qx "The plan is valid." "$W/dom0.out" &&
    pass "dom0: the wizard writes a plan that validates" ||
    { show "$W/dom0.out"; fail "dom0: the wizard failed (rc $_rc)"; }
! grep -q "Held GPU" "$W/dom0.out" && ! grep -q "_gpu\[" "$W/dom0.plan" &&
    pass "dom0: no GPU past the display GPU: no question, no line" ||
    fail "dom0: a held GPU asked of a box with none"
# <dir> <vendor>: a box of an Intel display GPU and a second GPU.
gpu_box() {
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
    "" marco marcob "" host none "" 16384 "shell,firefox" "" yes yes \
    ab host vm1 3-5 "" "" "" "" "" "" \
    vm2 6-7 vm none shell "" "" yes "" \
    "" "" rescue "" "" \
    decoy "" orchid guest "" "" \
    "" > "$W/gpu.in"
gpu_box "$W/nv" 0x10de
GPUS="$W/nv" wizard "$W/gpu.in" "$W/nv.out" "$W/nv.plan"
[ "$_rc" = 0 ] && [ "$(grep -c 'Held GPU' "$W/nv.out")" = 2 ] &&
    grep -q "Held GPU .*\[graphics\]" "$W/nv.out" &&
    grep -qx "world_session_gpu\[vm1\]	= graphics" "$W/nv.plan" &&
    grep -qx "world_session_packages\[vm1\]	= shell,firefox,nvidia" \
    "$W/nv.plan" &&
    grep -qx "world_session_gpu\[vm2\]	= none" "$W/nv.plan" &&
    grep -qx "world_session_packages\[vm2\]	= shell" "$W/nv.plan" &&
    pass "an NVIDIA GPU held: asked, first VM by default, its set added" ||
    { show "$W/nv.out"; cat "$W/nv.plan"; fail "the NVIDIA box's plan is wrong"; }
gpu_box "$W/amd" 0x1002
GPUS="$W/amd" wizard "$W/gpu.in" "$W/amd.out" "$W/amd.plan"
[ "$_rc" = 0 ] &&
    grep -qx "world_session_gpu\[vm1\]	= graphics" "$W/amd.plan" &&
    grep -qx "world_session_packages\[vm1\]	= shell,firefox" "$W/amd.plan" &&
    pass "another vendor's GPU held: asked, no NVIDIA set" ||
    { show "$W/amd.out"; fail "the AMD box's plan is wrong"; }
! grep -q "Network (none\|Network: \|static" "$W/dom0.out" &&
    ! grep -q "^network\|^address\|^gateway\|^dns" "$W/dom0.plan" &&
    pass "dom0: no network asked or said: the install type gives it" ||
    { show "$W/dom0.out"; fail "dom0: a network was asked or written"; }
sed -n 1p "$W/dom0.out" | grep -q "^Install (dom0/byol) \[dom0\]: " &&
    ! grep -q "swmtool plan\|swmtool install\|Install it\|Wrote and" \
    "$W/dom0.out" &&
    pass "the install media: no heading, and the tool never named" ||
    { show "$W/dom0.out"; fail "the media's screen speaks of the tool"; }
grep -q "'root' will not do" "$W/dom0.out" &&
    grep -q "'marco' will not do: it is taken" "$W/dom0.out" &&
    grep -qx "world_users\[ab\]	= marco,marcob" "$W/dom0.plan" &&
    pass "dom0: a reserved username and a taken one are asked again" ||
    fail "dom0: the A/B users are wrong"
grep -q "'shell,emacs' will not do" "$W/dom0.out" &&
    grep -qx "world_packages\[ab\]	= shell,firefox,c-development" \
    "$W/dom0.plan" &&
    pass "dom0: an unknown package set is asked again" ||
    fail "dom0: the A/B package sets are wrong"
# Other packages: one a line, each asked of the repo at the question, so
# a name not there, not a name or given already is said and asked again;
# empty ends them; any kind of world.
grep -q "'htop mpv' will not do: a package name" "$W/dom0.out" &&
    grep -q "'htop' will not do: a package name not given already" \
    "$W/dom0.out" &&
    grep -q "'nosuch' is not in https://repo-fastly.voidlinux.org/current" \
    "$W/dom0.out" &&
    grep -qx "world_apps\[ab\]	= htop,mpv" "$W/dom0.plan" &&
    grep -qx "world_apps\[rescue\]	= " "$W/dom0.plan" &&
    grep -qx "world_apps\[orchid\]	= mpv" "$W/dom0.plan" &&
    [ "$(ls -d "$W"/swmrepo.* 2>/dev/null)" = "$_ls0" ] &&
    pass "dom0: a package not in the repo is asked again; empty is none" ||
    { show "$W/dom0.out"; fail "dom0: the other packages are wrong"; }
grep -q "does not say what it is" "$W/dom0.out" &&
    grep -q "'' will not do: a new short name" "$W/dom0.out" &&
    grep -qx "world\[orchid\]	= decoy" "$W/dom0.plan" &&
    grep -qx "world_isolation\[orchid\]	= vm" "$W/dom0.plan" &&
    grep -q "names a decoy world" "$W/dom0.out" &&
    pass "dom0: a decoy has no default name, is a VM, and the plan is marked private" ||
    fail "dom0: the decoy is wrong"
grep -qx "world\[ab\]	= ab" "$W/dom0.plan" &&
    grep -qx "world\[rescue\]	= rescue" "$W/dom0.plan" &&
    grep -qx "world_packages\[rescue\]	= shell,rescue" "$W/dom0.plan" &&
    grep -qx "world_isolation\[rescue\]	= container" "$W/dom0.plan" &&
    grep -q "Rescue is root in a container." "$W/dom0.out" &&
    pass "dom0: A/B and rescue, with their defaults; rescue is not asked its isolation" ||
    { show "$W/dom0.plan"; fail "dom0: the worlds are wrong"; }
# A container asked its network (host, on no menu, asked again), the
# ladder said first, guest by default, language and process limit; a
# decoy VM nothing, guest said; rescue none.
_say="guest: the internet only; lan: the LAN only; full: both; none: no"
_say="$_say network."
grep -q "Network (guest/lan/full/none) \[guest\]" "$W/dom0.out" &&
    grep -qF "$_say" "$W/dom0.out" &&
    grep -q "please answer one of: guest/lan/full/none" "$W/dom0.out" &&
    grep -qx "world_net\[ab\]	= none" "$W/dom0.plan" &&
    grep -qx "world_lang\[ab\]	= C.UTF-8" "$W/dom0.plan" &&
    grep -qx "world_pids_max\[ab\]	= 16384" "$W/dom0.plan" &&
    pass "dom0: an A/B container is asked its session fields from menus" ||
    { show "$W/dom0.out"; fail "dom0: the A/B session fields are wrong"; }
grep -q "A decoy reaches the internet only (guest)." "$W/dom0.out" &&
    ! grep -q "^world_\(net\|lang\|pids_max\)\[orchid\]" "$W/dom0.plan" &&
    ! grep -q "^world_\(net\|lang\|pids_max\)\[rescue\]" "$W/dom0.plan" &&
    pass "dom0: a decoy VM is asked nothing, guest said; rescue nothing" ||
    { show "$W/dom0.plan"; fail "dom0: the decoy's or rescue's fields"; }
# An A/B world's VM sessions: a world's name, host
# or a session's name asked again, bad or taken workspaces, or the
# world's last, asked again, the network a VM's.
grep -q "Add a session to ab, or Enter for none: " "$W/dom0.out" &&
    grep -q "'ab' will not do: a new short name" "$W/dom0.out" &&
    grep -q "'host' will not do: a new short name" "$W/dom0.out" &&
    grep -q "'vm1' will not do: a new short name" "$W/dom0.out" &&
    grep -q "'11' will not do: workspaces 1 to 10" "$W/dom0.out" &&
    grep -q "'4,6' will not do: another session has one" "$W/dom0.out" &&
    grep -q "'1-2,6-10' will not do: another session has one, or it leaves" \
    "$W/dom0.out" && grep -q "leaves ab none" "$W/dom0.out" &&
    grep -qx "world_session\[vm1\]	= ab" "$W/dom0.plan" &&
    grep -qx "world_session_ws\[vm1\]	= 3-5" "$W/dom0.plan" &&
    grep -qx "world_session_net\[vm1\]	= guest" "$W/dom0.plan" &&
    grep -qx "world_session\[vm2\]	= ab" "$W/dom0.plan" &&
    grep -qx "world_session_ws\[vm2\]	= 6-7" "$W/dom0.plan" &&
    grep -qx "world_session_kind\[vm1\]	= vm" "$W/dom0.plan" &&
    grep -qx "world_session_kind\[vm2\]	= container" "$W/dom0.plan" &&
    grep -qx "world_session_net\[vm2\]	= none" "$W/dom0.plan" &&
    grep -qx "world_session_packages\[vm1\]	= shell,firefox,c-development" \
    "$W/dom0.plan" &&
    grep -qx "world_session_apps\[vm1\]	= " "$W/dom0.plan" &&
    grep -qx "world_session_packages\[vm2\]	= shell" "$W/dom0.plan" &&
    grep -qx "world_session_apps\[vm2\]	= mpv" "$W/dom0.plan" &&
    [ "$(grep -c '^world_session' "$W/dom0.plan")" = 14 ] &&
    pass "dom0: an A/B world takes sessions, workspaces, net and packages" ||
    { show "$W/dom0.out"; fail "dom0: the VM sessions are wrong"; }
[ "$(grep -o "Add a session to ab" "$W/dom0.out" | wc -l)" = 6 ] &&
    [ "$(grep -o "Add a session to" "$W/dom0.out" | wc -l)" = 6 ] &&
    ! grep -q "Add a session to \(rescue\|orchid\)" "$W/dom0.out" &&
    pass "dom0: VM sessions are asked of an A/B world, not decoy or rescue" ||
    { show "$W/dom0.out"; fail "dom0: VM sessions asked of the wrong worlds"; }
! grep -q "^encrypt\|^packages\|^user\|^password" "$W/dom0.plan" &&
    pass "dom0: no encrypt, byol packages or login in the plan" ||
    fail "dom0: the plan carries byol keys"
[ "$(stat -c %a "$W/dom0.plan")" = 600 ] &&
    pass "dom0: the plan is 0600" || fail "dom0: the plan is not 0600"
grep -q "^Install (dom0" "$W/dom0.out" &&
    grep -qx "base           = dom0" "$W/dom0.plan" &&
    pass "the install media: the base asked, dom0 by default" ||
    { show "$W/dom0.out"; fail "the media did not ask the base, or laid another"; }
grep -qx "keyboard       = de" "$W/dom0.plan" &&
    grep -qx "timezone       = UTC" "$W/dom0.plan" &&
    grep -q "^Install (dom0/byol) \[dom0\]: Keyboard layout \[us\]: " \
    "$W/dom0.out" && ! grep -q "Timezone" "$W/dom0.out" &&
    pass "dom0: the keyboard asked after the base; timezone UTC, unsaid" ||
    { show "$W/dom0.out"; fail "dom0: the keyboard or timezone is wrong"; }
MEDIA_KBD='xx
us'
wizard "$W/dom0.in" "$W/kbd.out" "$W/kbd.plan"
MEDIA_KBD=
unset MEDIA_KBD
[ "$_rc" = 0 ] &&
    grep -q "'xx' will not do: the install media has no such layout" \
    "$W/kbd.out" && grep -qx "keyboard       = us" "$W/kbd.plan" &&
    pass "dom0: a layout the release did not compile is asked again" ||
    { show "$W/kbd.out"; fail "dom0: a layout not on the media was taken"; }
if "$SWMTOOL" plan -S "$W/sys" -R "$W/norel" -M "$W/media" \
    -o "$W/norel.plan" < "$W/dom0.in" > "$W/norel.out" 2>&1; then
	fail "dom0: the wizard ran with no keymaps on the media"
else
	grep -q "release directory has no keymaps" "$W/norel.out" &&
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
	grep -q "session vm1: .*a network only with the dom0's" \
	    "$W/inst.out" &&
	    pass "a VM's guest on a dom0 with no network is refused, said" ||
	    { show "$W/inst.out"; fail "guest refused for another reason"; }
fi
ls -a "$W" | grep -q '^\.swmplan' &&
    fail "a temp plan was left beside the plan" ||
    pass "no temp plan is left beside the plan"

# --- byol ----------------------------------------------------------------
# A password with a '-' and a '!': no crypt hash ([./0-9A-Za-z$]) holds it
# by chance, so finding it in the plan means the cleartext is there.
_clear='clear-text-9!'
printf '%s\n' \
    byol "" "" u "$_clear" "$_clear" "" "" \
    "shell,go-development" \
    yes tty2 ttyS0,115200 yes "" "" > "$W/byol.in"
off_media
wizard "$W/byol.in" "$W/byol.out" "$W/byol.plan"
[ "$_rc" = 0 ] && grep -q "Wrote and validated" "$W/byol.out" &&
    pass "byol: the wizard writes a plan that validates" ||
    { show "$W/byol.out"; fail "byol: the wizard failed (rc $_rc)"; }
_head="swmtool plan -- answer the install questions; writes $W/byol.plan"
[ "$(sed -n 1p "$W/byol.out")" = "$_head" ] &&
    grep -qx \
    "Install it:  swmtool install --passphrase-file <file> $W/byol.plan" \
    "$W/byol.out" &&
    ! grep -q "The install questions\|The plan is valid" "$W/byol.out" &&
    pass "off the media: the tool's heading, and how to install the plan" ||
    { show "$W/byol.out"; fail "off the media the tool's words are wrong"; }
grep -qx "packages       = shell,go-development" "$W/byol.plan" &&
    grep -qx "user           = u" "$W/byol.plan" &&
    grep -q "^password_hash  = \\\$6\\\$" "$W/byol.plan" &&
    pass "byol: a login with a hash, and its package sets" ||
    { show "$W/byol.plan"; fail "byol: the login or packages are wrong"; }
! grep -q "^world" "$W/byol.plan" && ! grep -qF "$_clear" "$W/byol.plan" &&
    pass "byol: no world, and no cleartext password" ||
    fail "byol: worlds or the cleartext password in the plan"
grep -qx "serial_console = ttyS0,115200" "$W/byol.plan" &&
    grep -qx "allow_hotplug  = yes" "$W/byol.plan" &&
    grep -qx "repo           = https://repo-fastly.voidlinux.org/current" \
    "$W/byol.plan" &&
    pass "byol: the advanced answers are written" ||
    fail "byol: the advanced answers are wrong"
grep -q "'tty2' will not do: a serial port, not a VT" "$W/byol.out" &&
    ! grep -q "swmtool: 'tty2'" "$W/byol.out" &&
    ! grep -q "tty2" "$W/byol.plan" &&
    pass "byol: a VT for the serial console is asked again, no tool named" ||
    { show "$W/byol.out"; fail "byol: a VT was taken for the serial console"; }
# The media installs a byol too: its keyboard asked (no image's keymap),
# its login and sets, and the media's words (no tool, no "Install it");
# the VT not given, its refusal names the tool.
sed -e 1d -e '/^tty2$/d' "$W/byol.in" > "$W/mbyol.in"
MEDIA_BASE=byol
on_media
wizard "$W/mbyol.in" "$W/mbyol.out" "$W/mbyol.plan"
off_media
MEDIA_BASE=
[ "$_rc" = 0 ] && grep -qx "The plan is valid." "$W/mbyol.out" &&
    ! grep -q "swmtool\|Install it" "$W/mbyol.out" &&
    grep -qx "base           = byol" "$W/mbyol.plan" &&
    grep -qx "keyboard       = us" "$W/mbyol.plan" &&
    grep -qx "user           = u" "$W/mbyol.plan" &&
    grep -qx "packages       = shell,go-development" "$W/mbyol.plan" &&
    pass "the install media: a byol, its keyboard, login and sets asked" ||
    { show "$W/mbyol.out"; fail "the media does not lay a byol"; }

# A byol's sessions: host refused as a name, a container on 3-4 (the
# default isolation, guest by default, shell by default) in the share, a
# VM whose workspace another has asked again, with no network and an
# app; each written as session keys, and the plan installs (dry run).
printf '%s\n' \
    byol "" "" u "$_clear" "$_clear" "" "" "" no \
    host dev-a 3-4 "" "" "" "" yes \
    dev-b 4 5 vm none "" htop "" no "" > "$W/bs.in"
wizard "$W/bs.in" "$W/bs.out" "$W/bs.plan"
[ "$_rc" = 0 ] && grep -q "'host' will not do" "$W/bs.out" &&
    grep -q "'4' will not do: another session has one, or it leaves the host" \
    "$W/bs.out" &&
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
    ! grep -q "^world" "$W/bs.plan" &&
    pass "byol: its sessions asked, written as session keys" ||
    { show "$W/bs.out"; show "$W/bs.plan" 2>/dev/null
      fail "byol: the sessions are wrong (rc $_rc)"; }
"$SWMTOOL" install --dry-run -S "$W/sys" "$W/bs.plan" > "$W/bs.dry" 2>&1 &&
    grep -q "fill dev-a's root (swmtool fill root)" "$W/bs.dry" &&
    grep -q "fill dev-b's root (swmtool fill root)" "$W/bs.dry" &&
    grep -q "fill the share (swmtool fill share)" "$W/bs.dry" &&
    pass "byol: a plan with sessions installs (dry run)" ||
    { show "$W/bs.dry"; fail "byol: the sessions' plan does not install"; }

# --- a repo without the packages is asked again, not found at the end ---
# A mirror's root (its repodata is under /current), then a directory
# with none: each said and asked again; then the mirror's /current.
mkdir -p "$W/repo-empty" "$W/repo-dir"
: > "$W/repo-dir/$_arch"
printf '%s\n' byol "" "" u pw-9-long pw-9-long "" "" "" \
    "shell,go-development" yes ttyS0,115200 yes http://mirror.test \
    "$W/repo-empty" http://mirror.test/current "" > "$W/mirror.in"
wizard "$W/mirror.in" "$W/mirror.out" "$W/mirror.plan"
[ "$_rc" = 0 ] &&
    grep -q "'http://mirror.test' has no $_arch: not a package" \
    "$W/mirror.out" &&
    grep -q "'$W/repo-empty' has no $_arch" "$W/mirror.out" &&
    grep -qx "repo           = http://mirror.test/current" "$W/mirror.plan" &&
    ! grep -q "plain http" "$W/mirror.out" &&
    pass "a repo without the packages is said, and the repo asked again" ||
    { show "$W/mirror.out"; fail "a repo without the packages was taken"; }
printf '%s\n' byol "" "" u pw-9-long pw-9-long "" "" "" \
    "shell,go-development" yes ttyS0,115200 yes "$W/repo-dir" "" \
    > "$W/rdir.in"
wizard "$W/rdir.in" "$W/rdir.out" "$W/rdir.plan"
[ "$_rc" = 0 ] && grep -qx "repo           = $W/repo-dir" "$W/rdir.plan" &&
    pass "a directory with the repodata is taken as the repo" ||
    { show "$W/rdir.out"; fail "a directory with the repodata was refused"; }

# --- byol's password at the boot prompt's cap is taken; one past, refused -
# byol's one password is the boot's too: KEYS_WORLD_PASS_MAX, 128.  Its
# hash is SHA512crypt at the install's cost (INSTALL_HASH_ROUNDS).
_pw128=$(printf '%128s' '' | tr ' ' a)
_pw129="${_pw128}a"
_pw256=$(printf '%256s' '' | tr ' ' a)
_pw257="${_pw256}a"
printf '%s\n' byol "" "" u "$_pw128" "$_pw128" "" "" \
    "shell,go-development" yes ttyS0,115200 yes "" "" > "$W/cap128.in"
wizard "$W/cap128.in" "$W/cap128.out" "$W/cap128.plan"
[ "$_rc" = 0 ] &&
    grep -q "^password_hash  = \\\$6\\\$rounds=1000000\\\$" "$W/cap128.plan" &&
    pass "a password of 128 characters, the boot's cap, is taken, at cost" ||
    { show "$W/cap128.out"; fail "a 128-character password was refused"; }
printf '%s\n' byol "" "" u "$_pw129" > "$W/cap129.in"
wizard "$W/cap129.in" "$W/cap129.out" "$W/cap129.plan"
[ "$_rc" != 0 ] &&
    grep -q "1 to 128 characters of printable ASCII" "$W/cap129.out" &&
    [ ! -e "$W/cap129.plan" ] &&
    pass "a password past the boot's cap is refused, asked again" ||
    { show "$W/cap129.out"; fail "a 129-character password was taken"; }
printf '%s\n' byol "" "" u "$_pw257" "$_pw257" "" "" \
    "shell,go-development" yes ttyS0,115200 yes "" > "$W/cap257.in"
wizard "$W/cap257.in" "$W/cap257.out" "$W/cap257.plan"
on_media
[ "$_rc" != 0 ] &&
    grep -q "longer than 256 characters: refused" "$W/cap257.out" &&
    [ ! -e "$W/cap257.plan" ] &&
    pass "a password past the cap is refused, and no plan is written" ||
    { show "$W/cap257.out"; fail "a 257-character password was taken"; }
# A NUL typed: refused, not kept -- the wipe (strlen) stops at a NUL.
{
	printf '%s\n' byol "" "" u
	printf 'pw\000tail-9!\n'
	printf 'pw\000tail-9!\n'
	printf '%s\n' "" "" "" "shell,go-development" yes ttyS0,115200 yes "" \
	    ""
} > "$W/nul.in"
off_media
wizard "$W/nul.in" "$W/nul.out" "$W/nul.plan"
on_media
[ "$_rc" != 0 ] && grep -q "a NUL character: refused" "$W/nul.out" &&
    [ ! -e "$W/nul.plan" ] &&
    pass "a password holding a NUL is refused, and no plan is written" ||
    { show "$W/nul.out"; fail "a password holding a NUL was taken"; }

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
grep -q "Fill the swap with random data (no/yes) \[yes\]: " "$W/dom0r.out" &&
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
    [ "$(grep -o "Swap (auto" "$W/dom0n.out" | wc -l)" -ge 2 ] &&
    pass "dom0: a bad swap size is asked again" ||
    { show "$W/dom0n.out"; fail "dom0: a bad swap size was taken"; }
! grep -q "Fill the swap" "$W/dom0n.out" &&
    ! grep -q swap_fill "$W/dom0n.plan" &&
    pass "dom0: swap none asks no fill" ||
    { show "$W/dom0n.out"; fail "dom0: swap none still asked the fill"; }
! grep -q "Fill the swap" "$W/dom0.out" "$W/byol.out" &&
    ! grep -q swap_fill "$W/dom0.plan" "$W/byol.plan" &&
    pass "swap_fill is not asked without advanced, nor of a byol" ||
    fail "swap_fill was asked of a byol, or without advanced"

# --- other packages: a repo on a path; no network --------------------------
# A path's own index is asked (nothing fetched); a name not there, again.
printf '%s\n' "" "" yes "" "" "" "$W/repo-dir" "" a b "" "" "" "" \
    "" nosuch htop "" "" "" done > "$W/appdir.in"
wizard "$W/appdir.in" "$W/appdir.out" "$W/appdir.plan"
[ "$_rc" = 0 ] && grep -q "'nosuch' is not in $W/repo-dir" "$W/appdir.out" &&
    grep -qx "world_apps\[ab\]	= htop" "$W/appdir.plan" &&
    pass "other packages are asked of a repo on a path, its own index" ||
    { show "$W/appdir.out"; fail "other packages from a path repo are wrong"; }
# No network (the fetch fails): a name cannot be found, so is asked again;
# empty asks nothing of the repo, and is taken.
printf '%s\n' "" "" "" "" a b "" "" "" "" "" htop "" "" "" done > "$W/nonet.in"
FETCH=false
wizard "$W/nonet.in" "$W/nonet.out" "$W/nonet.plan"
FETCH=
[ "$_rc" = 0 ] && grep -q "current: its .*-repodata could not be read" \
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
[ "$_rc" = 0 ] && grep -q "sdx .*\[has data\]" "$W/sdx.out" &&
    ! grep -q "holds data\|--force" "$W/sdx.out" &&
    grep -qx "disk           = /dev/sdx" "$W/sdx.plan" &&
    pass "a disk with data, typed, is taken; the list says it, no more" ||
    { show "$W/sdx.out"; fail "a disk with data: wrong words or not taken"; }
grep -q "^Select a disk that will be wiped \[sdz\]: " "$W/byol.out" &&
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
# base asked, the tool's words, a dom0's keyboard one the release has.
printf '%s\n' "" de sdx "" "" "" a b "" "" "" "" "" "" "" "" done \
    > "$W/box.in"
REL="$W/rel"
MARK="$W/nomedia"
wizard "$W/box.in" "$W/box.out" "$W/box.plan"
on_media
_head="swmtool plan -- answer the install questions; writes $W/box.plan"
[ "$_rc" = 0 ] && [ "$(sed -n 1p "$W/box.out")" = "$_head" ] &&
    grep -q "^Install (dom0" "$W/box.out" &&
    grep -qx "base           = dom0" "$W/box.plan" &&
    grep -qx "keyboard       = de" "$W/box.plan" &&
    grep -qx "Install it:  swmtool install $W/box.plan" "$W/box.out" &&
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
	grep -q "not a whole disk" "$W/usbp.out" &&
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
sed -n '/^# ---- the plan ----$/,$p' "$W/std.out" > "$W/std.plan"
[ "$_rc" = 0 ] && grep -qx "world_users\[ab\]	= a,b" "$W/std.plan" &&
    ! sed -n '/^# ---- the plan ----$/,$p' "$W/std.out" | grep -q '\]: ' &&
    ! sed -n '1,/^# ---- the plan ----$/p' "$W/std.out" |
    grep -q '^world' &&
    pass "stdout: the plan comes whole, after every question" ||
    { show "$W/std.out"; fail "stdout: the plan is mixed with the questions"; }
grep -qx "disk           = /dev/sdy" "$W/std.plan" &&
    pass "a USB disk typed by name is taken" ||
    fail "a USB disk typed by name was not taken"

# --- the world cap: an A/B world and seven more, then no more asked ------
{
	printf '%s\n' "" "" "" "" a0 b0 "" "" "" "" "" "" yes yes ""
	# The first extra world is first given the name already taken, "ab",
	# and four VM sessions, the most: a fifth is not asked.
	printf '%s\n' ab ab w1 a1 b1 "" "" "" "" "" "" yes no s1 1 "" "" "" "" \
	    yes s2 2 "" "" "" "" "" s3 3 "" "" "" "" "" s4 4 "" "" "" "" ""
	for _i in 2 3 4 5 6 7; do
		printf '%s\n' ab "w$_i" "a$_i" "b$_i" "" "" "" "" "" "" "" ""
	done
} > "$W/cap.in"
wizard "$W/cap.in" "$W/cap.out" "$W/cap.plan"
[ "$_rc" = 0 ] && [ "$(grep -c '^world\[' "$W/cap.plan")" = 8 ] &&
    [ "$(grep -o 'Add a world' "$W/cap.out" | wc -l)" = 7 ] &&
    grep -q "'ab' will not do: a new short name" "$W/cap.out" &&
    pass "the worlds stop at eight; a name given twice is asked again" ||
    { tail -5 "$W/cap.out"; fail "the world cap does not hold"; }
[ "$(grep -o 'Add a session to w1' "$W/cap.out" | wc -l)" = 4 ] &&
    [ "$(grep -c '^world_session\[' "$W/cap.plan")" = 4 ] &&
    grep -qx "world_session_ws\[s4\]	= 4" "$W/cap.plan" &&
    pass "a world's VM sessions stop at four" ||
    { show "$W/cap.plan"; fail "the VM session cap does not hold"; }
# Each A/B world's share its own: enabled or not, then each session asked
# to join, its own first, no by default; not enabled, none asked to join;
# no share between worlds asked.
[ "$(grep -o 'Enable sharing between sessions (no/yes) \[no\]' \
    "$W/cap.out" | wc -l)" = 8 ] &&
    [ "$(grep -o 'Join \(ab\|w1\) to the share (no/yes) \[no\]' \
    "$W/cap.out" | wc -l)" = 2 ] &&
    [ "$(grep -o 'Join s[1-4] to the share (no/yes) \[no\]' \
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
    pass "share: each session asked, its world's own first, no by default" ||
    { tail -8 "$W/cap.out"; fail "share: asked wrong, or not written"; }

tally_done
