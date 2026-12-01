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
# test_byol_conf.sh -- byol's config a user may edit, on an update
# (swmtool fill byol-update): on a plain
# directory as the user, a small tree.  No record: the steps alone, the
# missing files laid, no record made; a second run changes nothing.
# With the install's record: a file as written takes the release's
# words, an edited one is left (said when the release's words are new,
# and the line it lacks said, to add by hand), a deleted one stays
# deleted, a record of an update cut between its writes (two hashes for
# a file) takes either, and sudoers' wheel is 0440 whatever wrote it.
# dhcpcd's conf, sourced with no lan0: never on the taps, the guests' bridges or the
# session links.  A line of a key the release took away (byol) removed,
# an edited file's too, said, a continued line whole.  The kernel's
# command line: rootflags=prjquota added once, said, to a rootflags
# word's options; one with a project quota left.  /etc/shells: loksh by
# both its paths when the root has it, the lines kept.  sshd: no RSA,
# its own file, when the root has sshd; its run, Void's, the host key
# Ed25519 alone, kept through updates.  ssh, the client: no RSA, its
# file included first.  Nothing else is said.

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="$ROOT/build/installer/swmtool"

. "$ROOT/regress/tally.sh"
PLAN=45

[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"

W=$(mktemp -d "${TMPDIR:-/tmp}/byolconf.XXXXXX") || exit 1
trap 'rm -rf "${W:?}"' EXIT
R="$W/root"
LOCK='/etc/scrotwmos/lock-start'

# A byol root as an install leaves it, in $R: the service's words, a
# swm-wl.conf without the release's line.
root_new() {
	rm -rf "${R:?}"
	mkdir -p "$W/tree" "$R/etc/sv/swm-wl" "$R/etc/scrotwmos" \
	    "$R/usr/lib/scrotwmos"
	echo "0.0.2 2026-11-11" > "$W/tree/VERSION"
	# The man pages the release's tree has (mk-byol-tree.sh): copied.
	mkdir -p "$W/tree/man"
	for m in swm-wl.1 scrotwmctl.1 scrotwmos.7 scrotwmos.conf.5 \
	    swmtool.8 swmtool-answer.5 swm-vmm.8 scrotwmd.8; do
		echo ".Dd $m" > "$W/tree/man/$m"
	done
	printf "SWM_USER='marco'\nSWM_KEYBOARD='us'\n" > \
	    "$R/etc/sv/swm-wl/run"
	printf 'modkey = Mod4\n' > "$R/etc/scrotwmos/swm-wl.conf"
}
update() {
	"$SWMTOOL" fill byol-update "$W/tree" "$R" > "$W/out" 2>&1
}
said() {
	grep -q "$1" "$W/out"
}
sha() {
	sha256sum "$1" | cut -d' ' -f1
}
# Every file of the root and its words, into $W/$1.
tree_sum() {
	(cd "$R" && find . -type f -exec sha256sum {} + | sort) > "$W/$1"
}

# ---- no record ----
root_new
update && [ ! -s "$W/out" ] && grep -q "$LOCK" \
    "$R/etc/scrotwmos/swm-wl.conf" && [ -f "$R/etc/swaylock/config" ] &&
    [ -f "$R/etc/sudoers.d/wheel" ] &&
    pass "no record: the line added, the missing files laid, unsaid" ||
    { cat "$W/out"; fail "no record: the steps and the files"; }
[ ! -e "$R/etc/scrotwmos/generated" ] &&
    pass "no record: none made" || fail "no record: one was made"
[ "$(stat -c %a "$R/etc/sudoers.d/wheel")" = 440 ] &&
    pass "sudoers' wheel laid 0440" || fail "sudoers' wheel's mode"
grep -q '^sv -w 40 force-stop /var/service/swm-wl$' \
    "$R/etc/runit/shutdown.d/05-swm-wl.sh" 2>/dev/null &&
    pass "the power off's hook laid: the compositor stopped first" ||
    fail "no power off hook on an update"
grep -qxF 'for _swm_g in /var/service/vm-* /var/service/ct-*; do' \
    "$R/etc/runit/shutdown.d/06-vm.sh" 2>/dev/null &&
    grep -qxF '    chpst -u "$_swm_u" sv -w 70 force-stop \' \
    "$R/etc/runit/shutdown.d/06-vm.sh" 2>/dev/null &&
    grep -qxF 'for _swm_k in /sys/fs/cgroup/scrotwmos-ct-users/*/cgroup.kill; do' \
    "$R/etc/runit/shutdown.d/06-vm.sh" 2>/dev/null &&
    grep -qxF '[ -n "$_swm_guests" ] && sv -w 70 force-stop $_swm_guests' \
    "$R/etc/runit/shutdown.d/06-vm.sh" 2>/dev/null &&
    pass "the power off's guest hook laid: the VMs and containers, 70 s" ||
    fail "no power off hook for the VMs and containers on an update"
grep -qx "OPTS='-M -q -A --nodelay'" "$R/etc/sv/dhcpcd/conf" 2>/dev/null &&
    pass "dhcpcd's flags laid: no ARP probe, no start delay" ||
    fail "no dhcpcd flags on an update"
_o=$(cd "$R/etc/sv/dhcpcd" && OPTS= && . ./conf 2> /dev/null &&
    printf '%s' "$OPTS")
_w='-M -q -A --nodelay -Z swmq*,tap*,swmc*,swmu*,vmfull0,vmguest0,vmisolated0,swmt*,swmv*'
[ "$_o" = "$_w" ] &&
    pass "dhcpcd with no lan0: never on taps, the guests' bridges, swmt or swmv" ||
    fail "dhcpcd with no lan0: '$_o'"
L=/var/log/swm-wl.log
grep -qxF "[ -s $L ] && mv -f $L $L.0" "$R/etc/sv/swm-wl/run" &&
    pass "the run script written again: the last start's log kept" ||
    fail "the run script: the last start's log not kept"
cp "$R/etc/swaylock/config" "$W/swaylock"
cp "$R/etc/sudoers.d/wheel" "$W/wheel"
tree_sum was
update && tree_sum now && cmp -s "$W/was" "$W/now" && [ ! -s "$W/out" ] &&
    pass "no record: a second run changes nothing, says nothing" ||
    { cat "$W/out"; fail "no record: a second run changed something"; }
[ "$(grep -c "$LOCK" "$R/etc/scrotwmos/swm-wl.conf")" -eq 1 ] &&
    pass "no record: the line once" || fail "no record: the line twice"

# ---- the install's record, each file as written ----
root_new
mkdir -p "$R/etc/swaylock" "$R/etc/sudoers.d"
printf '# an older release\n' > "$R/etc/swaylock/config"
cp "$W/wheel" "$R/etc/sudoers.d/wheel"
"$SWMTOOL" fill byol-generated "$R" > /dev/null 2>&1
update && cmp -s "$R/etc/swaylock/config" "$W/swaylock" &&
    pass "as written: the release's words" ||
    { cat "$W/out"; fail "as written: not written again"; }
grep -q "$LOCK" "$R/etc/scrotwmos/swm-wl.conf" &&
    pass "as written: swm-wl.conf takes its line" ||
    fail "as written: swm-wl.conf's line"
grep -q "^$(sha "$R/etc/swaylock/config")  /etc/swaylock/config$" \
    "$R/etc/scrotwmos/generated" &&
    grep -q "^$(sha "$R/etc/scrotwmos/swm-wl.conf")  /etc/scrotwmos/swm-wl.conf$" \
    "$R/etc/scrotwmos/generated" &&
    [ "$(wc -l < "$R/etc/scrotwmos/generated")" -eq 3 ] &&
    pass "as written: the record follows, one line a file" ||
    { cat "$R/etc/scrotwmos/generated"; fail "as written: the record"; }
tree_sum was
update && tree_sum now && cmp -s "$W/was" "$W/now" && [ ! -s "$W/out" ] &&
    pass "as written: a second run changes nothing, says nothing" ||
    { cat "$W/out"; fail "as written: a second run changed something"; }

# ---- edited, deleted ----
chmod 0640 "$R/etc/sudoers.d/wheel"
printf '%%wheel ALL=(ALL:ALL) NOPASSWD: ALL\n' > "$R/etc/sudoers.d/wheel"
rm "$R/etc/swaylock/config"
printf 'modkey = Mod1\n' > "$R/etc/scrotwmos/swm-wl.conf"
cp "$R/etc/sudoers.d/wheel" "$W/wheel.edited"
cp "$R/etc/scrotwmos/generated" "$W/rec"
update && cmp -s "$R/etc/sudoers.d/wheel" "$W/wheel.edited" &&
    pass "edited: left" ||
    { cat "$W/out"; fail "edited: changed"; }
said "swm-wl.conf: edited, kept; add by hand" &&
    ! grep -q "$LOCK" "$R/etc/scrotwmos/swm-wl.conf" &&
    [ "$(wc -l < "$W/out")" -eq 2 ] &&
    pass "edited swm-wl.conf: its line said, not added, nothing else said" ||
    { cat "$W/out"; fail "edited swm-wl.conf"; }
[ ! -e "$R/etc/swaylock/config" ] &&
    pass "deleted: stays deleted" ||
    { cat "$W/out"; fail "deleted: laid again"; }
cmp -s "$R/etc/scrotwmos/generated" "$W/rec" &&
    pass "edited: the record keeps what was written" ||
    { cat "$R/etc/scrotwmos/generated"; fail "edited: the record moved"; }

# ---- edited, and the release's words new ----
root_new
mkdir -p "$R/etc/swaylock" "$R/etc/sudoers.d"
cp "$W/swaylock" "$R/etc/swaylock/config"
printf '# an older release\n' > "$R/etc/sudoers.d/wheel"
"$SWMTOOL" fill byol-generated "$R" > /dev/null 2>&1
printf '# the owner'"'"'s\n' > "$R/etc/sudoers.d/wheel"
update && said "sudoers.d/wheel: edited, kept; the release's differs" &&
    grep -qx "# the owner's" "$R/etc/sudoers.d/wheel" &&
    [ "$(wc -l < "$W/out")" -eq 1 ] &&
    pass "edited, the release's words new: kept, said once" ||
    { cat "$W/out"; fail "edited, the release's words new"; }

# ---- an update cut between its writes ----
root_new
mkdir -p "$R/etc/swaylock" "$R/etc/sudoers.d"
cp "$W/wheel" "$R/etc/sudoers.d/wheel"
printf '# the oldest\n' > "$R/etc/swaylock/config"
"$SWMTOOL" fill byol-generated "$R" > /dev/null 2>&1
printf '# the next\n' > "$R/etc/swaylock/config"
printf '%s  /etc/swaylock/config\n' "$(sha "$R/etc/swaylock/config")" >> \
    "$R/etc/scrotwmos/generated"
update && cmp -s "$R/etc/swaylock/config" "$W/swaylock" &&
    pass "a cut update's record: either hash is as written" ||
    { cat "$W/out"; fail "a cut update's record: taken for edited"; }
[ "$(grep -c ' /etc/swaylock/config$' "$R/etc/scrotwmos/generated")" -eq 1 ] &&
    pass "a cut update's record: one line again" ||
    { cat "$R/etc/scrotwmos/generated"; fail "a cut update's record"; }
[ "$(stat -c %a "$R/etc/sudoers.d/wheel")" = 440 ] &&
    ! ls -a "$R/etc/sudoers.d" "$R/etc/swaylock" "$R/etc/scrotwmos" |
    grep -q '\.new$' &&
    pass "wheel 0440, no temp file left" || fail "a mode, or a temp file"

# ---- a key the release took away: byol ----
root_new
printf 'modkey = Mod4\nbyol\t\t\t= 1\n' > "$R/etc/scrotwmos/swm-wl.conf"
update && ! grep -q '^byol' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qx 'modkey = Mod4' "$R/etc/scrotwmos/swm-wl.conf" &&
    [ ! -s "$W/out" ] &&
    pass "no record: the byol line removed, the rest kept, unsaid" ||
    { cat "$W/out"; fail "no record: the byol line"; }
root_new
printf 'modkey = Mod4\nbyol = 1\n' > "$R/etc/scrotwmos/swm-wl.conf"
"$SWMTOOL" fill byol-generated "$R" > /dev/null 2>&1
update && ! grep -q '^byol' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -q "^$(sha "$R/etc/scrotwmos/swm-wl.conf")  /etc/scrotwmos/swm-wl.conf$" \
    "$R/etc/scrotwmos/generated" && [ ! -s "$W/out" ] &&
    pass "as written: the byol line removed, the record follows" ||
    { cat "$W/out"; fail "as written: the byol line"; }
root_new
printf 'modkey = Mod4\nbyol = 1\n' > "$R/etc/scrotwmos/swm-wl.conf"
"$SWMTOOL" fill byol-generated "$R" > /dev/null 2>&1
printf 'modkey = Mod1\n  BYOL=1\nbyol_x = 1\n' > "$R/etc/scrotwmos/swm-wl.conf"
cp "$R/etc/scrotwmos/generated" "$W/rec"
update && [ "$(grep -ci '^ *byol *=' "$R/etc/scrotwmos/swm-wl.conf")" -eq 0 ] &&
    grep -qx 'modkey = Mod1' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qx 'byol_x = 1' "$R/etc/scrotwmos/swm-wl.conf" &&
    said "swm-wl.conf: edited; removed, no such key now" &&
    grep -qxF "$(grep ' /etc/scrotwmos/swm-wl.conf$' "$W/rec")" \
    "$R/etc/scrotwmos/generated" &&
    pass "edited: the byol line removed, said; the record stays" ||
    { cat "$W/out"; fail "edited: the byol line"; }

# A line continued ('\' at its end, fparseln's): the byol line removed
# with its continuation; a byol word continuing another key's value
# kept; a comment ending in '\' continues nothing.
root_new
printf '%s\n' 'modkey = Mod4' 'byol = \' '  1' 'program[x] = echo \' \
    'byol = 1' '# a note \' 'bar_enabled = 1' > "$R/etc/scrotwmos/swm-wl.conf"
update && ! grep -q '^byol = \\$' "$R/etc/scrotwmos/swm-wl.conf" &&
    ! grep -qx '  1' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qx 'program\[x\] = echo \\' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qx 'byol = 1' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qx 'bar_enabled = 1' "$R/etc/scrotwmos/swm-wl.conf" &&
    [ ! -s "$W/out" ] &&
    pass "continued: the byol line and its continuation removed, else kept" ||
    { cat "$W/out" "$R/etc/scrotwmos/swm-wl.conf"; fail "continued lines"; }

# A '\' after a '#' continues nothing (the comment cuts it), nor does an
# escaped one ('\\', an even count): the byol line after each removed.
root_new
printf '%s\n' 'modkey = Mod4 # c \' 'byol = 1' 'bar_action = a\\' \
    'byol = 1' > "$R/etc/scrotwmos/swm-wl.conf"
update && ! grep -q '^byol' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qxF 'modkey = Mod4 # c \' "$R/etc/scrotwmos/swm-wl.conf" &&
    grep -qxF 'bar_action = a\\' "$R/etc/scrotwmos/swm-wl.conf" &&
    [ ! -s "$W/out" ] &&
    pass "a '\\' cut by '#', or escaped: the byol line after it removed" ||
    { cat "$W/out" "$R/etc/scrotwmos/swm-wl.conf"; fail "'#' or '\\\\'"; }

# The kernel's command line:
# rootflags=prjquota added, said, once; to a rootflags word's options;
# a project quota there already, the line left, unsaid.
CL="$R/etc/kernel/cmdline"
root_new
mkdir -p "$R/etc/kernel"
echo 'root=UUID=1 ro quiet rd.luks.uuid=2' > "$CL"
update && grep -qx 'root=UUID=1 ro quiet rd.luks.uuid=2 rootflags=prjquota' "$CL" &&
    said "cmdline: rootflags=prjquota added" &&
    pass "cmdline: rootflags=prjquota added, said" ||
    { cat "$W/out" "$CL"; fail "cmdline: not added"; }
update && [ ! -s "$W/out" ] &&
    [ "$(grep -c prjquota "$CL")" = 1 ] &&
    pass "cmdline: a second update leaves it, unsaid" ||
    { cat "$W/out" "$CL"; fail "cmdline: changed again"; }
echo 'root=UUID=1 rootflags=noatime ro rootflags=logbsize=64k quiet' > "$CL"
update && grep -qx \
    'root=UUID=1 rootflags=noatime ro rootflags=logbsize=64k,prjquota quiet' \
    "$CL" && pass "cmdline: added to the last rootflags word's options" ||
    { cat "$W/out" "$CL"; fail "cmdline: rootflags options"; }
for _o in pquota pqnoenforce; do
	echo "root=UUID=1 ro rootflags=noatime,$_o quiet" > "$CL"
	update && [ ! -s "$W/out" ] &&
	    grep -qx "root=UUID=1 ro rootflags=noatime,$_o quiet" "$CL" &&
	    pass "cmdline: $_o there already: left, unsaid" ||
	    { cat "$W/out" "$CL"; fail "cmdline: $_o changed"; }
done

# /etc/shells: loksh by both its paths, as pam_shells reads it (the
# lock's stack): each added once, the file's lines kept, unsaid; none
# written with no loksh.
S="$R/etc/shells"
root_new
mkdir -p "$R/usr/bin"
: > "$R/usr/bin/loksh"
printf '/bin/sh\n/bin/loksh\n' > "$S"
update && [ ! -s "$W/out" ] &&
    [ "$(cat "$S")" = "$(printf '/bin/sh\n/bin/loksh\n/usr/bin/loksh')" ] &&
    pass "shells: /usr/bin/loksh added, the lines kept, unsaid" ||
    { cat "$W/out" "$S"; fail "shells: /usr/bin/loksh"; }
_s=$(sha "$S")
update && [ ! -s "$W/out" ] && [ "$(sha "$S")" = "$_s" ] &&
    pass "shells: a second update leaves it" ||
    { cat "$W/out" "$S"; fail "shells: changed again"; }
printf '/bin/sh' > "$S"
update && [ "$(cat "$S")" = \
    "$(printf '/bin/sh\n/bin/loksh\n/usr/bin/loksh')" ] &&
    pass "shells: no newline at the end, no loksh: both added" ||
    { cat "$W/out" "$S"; fail "shells: no newline at the end"; }
root_new
update && [ ! -e "$S" ] &&
    pass "shells: no loksh, none written" ||
    { cat "$W/out"; fail "shells: written with no loksh"; }

# sshd: no RSA, its own file in sshd_config.d when the root has sshd,
# unsaid; none with no sshd.
D="$R/etc/ssh/sshd_config.d/10-scrotwmos.conf"
# The key exchange both files name, post-quantum first.
KEX='KexAlgorithms sntrup761x25519-sha512'
KEX="$KEX,sntrup761x25519-sha512@openssh.com,mlkem768x25519-sha256"
KEX="$KEX,curve25519-sha256,curve25519-sha256@libssh.org"
root_new
mkdir -p "$R/usr/bin"
: > "$R/usr/bin/sshd"
update && [ ! -s "$W/out" ] &&
    grep -qxF 'HostKey /etc/ssh/ssh_host_ed25519_key' "$D" &&
    grep -qxF 'PubkeyAcceptedAlgorithms -*rsa*' "$D" &&
    grep -qxF 'CASignatureAlgorithms -*rsa*' "$D" &&
    grep -qxF "$KEX" "$D" &&
    [ "$(grep -c rsa "$D")" = 3 ] && ! grep -q '^HostKey .*rsa' "$D" &&
    pass "sshd: Ed25519 host key alone, no RSA taken, unsaid" ||
    { cat "$W/out" "$D"; fail "sshd: no RSA"; }
# Its service's run, Void's, kept through an update of openssh: on a
# scratch directory for /etc/ssh, every host key but Ed25519 removed,
# Ed25519's kept, made when it is not there.
root_new
mkdir -p "$R/usr/bin" "$R/etc/sv/sshd"
: > "$R/usr/bin/sshd"
echo 'package run' > "$R/etc/sv/sshd/run"
update && [ -x "$R/etc/sv/sshd/run" ] &&
    grep -qx 'preserve=/etc/sv/sshd/run' \
    "$R/etc/xbps.d/10-scrotwmos-sshd.conf" &&
    ! grep -q 'ssh-keygen -A' "$R/etc/sv/sshd/run" &&
    pass "sshd: its run written, kept through updates (preserve)" ||
    { cat "$W/out"; fail "sshd: its run"; }
K="$W/etc-ssh"
mkdir -p "$K"
for t in rsa ecdsa dsa mldsa44_ed25519 ed25519; do
	echo "$t" > "$K/ssh_host_${t}_key"
	echo "$t" > "$K/ssh_host_${t}_key.pub"
done
sed -e "s|/etc/ssh|$K|g" -e 's|^exec /usr/bin/sshd.*|exit 0|' \
    "$R/etc/sv/sshd/run" > "$W/run"
(cd "$W" && sh ./run) > /dev/null 2>&1 &&
    [ "$(cd "$K" && ls | tr '\n' ' ')" = \
    "ssh_host_ed25519_key ssh_host_ed25519_key.pub " ] &&
    [ "$(cat "$K/ssh_host_ed25519_key")" = ed25519 ] &&
    pass "sshd's run: every host key but Ed25519 removed, it kept" ||
    { ls "$K"; fail "sshd's run: the keys left"; }
# ssh-keygen a stand-in on PATH (a test host need not have openssh):
# its arguments said, the key and its .pub made where -f names.
mkdir -p "$W/bin"
cat > "$W/bin/ssh-keygen" <<'EOF'
#!/bin/sh
echo "$*" >> "${0%/bin/*}/keygen.args"
while [ $# -gt 1 ]; do [ "$1" = -f ] && f=$2; shift; done
echo key > "$f" && echo pub > "$f.pub"
EOF
chmod 755 "$W/bin/ssh-keygen"
rm -f "$K"/* "$W/keygen.args"
(cd "$W" && PATH="$W/bin:$PATH" sh ./run) > /dev/null 2>&1 &&
    [ "$(cat "$W/keygen.args")" = \
    "-q -t ed25519 -N  -f $K/ssh_host_ed25519_key" ] &&
    [ "$(cd "$K" && ls | tr '\n' ' ')" = \
    "ssh_host_ed25519_key ssh_host_ed25519_key.pub " ] &&
    pass "sshd's run: no key, an Ed25519 one made, no other" ||
    { ls "$K"; fail "sshd's run: no key made"; }
root_new
update && [ ! -e "$D" ] &&
    pass "sshd: no sshd, none written" ||
    { cat "$W/out"; fail "sshd: written with no sshd"; }

# ssh, the client: no RSA, its own file in ssh_config.d, and the Include
# of it first in ssh_config, once, the file's lines kept; none with no
# ssh.
C="$R/etc/ssh/ssh_config"
I='Include /etc/ssh/ssh_config.d/*.conf'
root_new
mkdir -p "$R/usr/bin" "$R/etc/ssh"
: > "$R/usr/bin/ssh"
printf '#   Host *\n#   Port 22\n' > "$C"
update && [ ! -s "$W/out" ] &&
    grep -qxF 'HostKeyAlgorithms -*rsa*' \
    "$R/etc/ssh/ssh_config.d/10-scrotwmos.conf" &&
    grep -qxF "$KEX" \
    "$R/etc/ssh/ssh_config.d/10-scrotwmos.conf" &&
    [ "$(cat "$C")" = "$(printf '%s\n#   Host *\n#   Port 22' "$I")" ] &&
    pass "ssh: no RSA, its Include first, the lines kept, unsaid" ||
    { cat "$W/out" "$C"; fail "ssh: no RSA"; }
_s=$(sha "$C")
update && [ "$(sha "$C")" = "$_s" ] &&
    [ "$(grep -cxF "$I" "$C")" = 1 ] &&
    pass "ssh: a second update adds no Include" ||
    { cat "$C"; fail "ssh: Include again"; }
printf '# a user'"'"'s\n  %s\nHost x\n' "$I" > "$C"
_s=$(sha "$C")
update && [ "$(sha "$C")" = "$_s" ] &&
    pass "ssh: an Include there already, the file left" ||
    { cat "$C"; fail "ssh: an Include there already"; }
root_new
update && [ ! -e "$R/etc/ssh/ssh_config.d" ] && [ ! -e "$C" ] &&
    pass "ssh: no ssh, none written" ||
    { cat "$W/out"; fail "ssh: written with no ssh"; }

tally_done
