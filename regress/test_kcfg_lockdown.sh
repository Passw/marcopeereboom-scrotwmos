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
# test_kcfg_lockdown.sh -- the dom0 kernel is locked down, confidentiality,
# and what lockdown would refuse is not built at all.  kconfig-check.sh
# holds each built .config to the fragments; this holds the fragments to
# the rule, so a line taken out goes noticed.  The installer, merged over
# the host (Makefile, kover), turns none back on but SysRq: its media has
# no init system, and media-power asks the kernel by sysrq.
#
# usage: test_kcfg_lockdown.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=19

K="$ROOT/kernel"
PINS="host.fragment:CONFIG_SECURITY_LOCKDOWN_LSM=y
host.fragment:CONFIG_SECURITY_LOCKDOWN_LSM_EARLY=y
host.fragment:CONFIG_LOCK_DOWN_KERNEL_FORCE_CONFIDENTIALITY=y
host.fragment:# CONFIG_MAGIC_SYSRQ is not set
host.fragment:# CONFIG_ACPI_TABLE_UPGRADE is not set
host.fragment:# CONFIG_EFI_CUSTOM_SSDT_OVERLAYS is not set
host.fragment:# CONFIG_KEXEC is not set
host.fragment:# CONFIG_KEXEC_FILE is not set
host.fragment:# CONFIG_HIBERNATION is not set
host.fragment:# CONFIG_DEVMEM is not set
host.fragment:# CONFIG_DEVPORT is not set
host.fragment:# CONFIG_PROC_KCORE is not set
host.fragment:# CONFIG_DEBUG_FS is not set
host.fragment:# CONFIG_BPF_SYSCALL is not set
host.fragment:# CONFIG_KPROBES is not set
host.fragment:# CONFIG_FTRACE is not set
host.fragment.x86_64:# CONFIG_X86_MSR is not set
host.fragment.x86_64:# CONFIG_X86_IOPL_IOPERM is not set"

while IFS= read -r _pin; do
	if grep -qxF "${_pin#*:}" "$K/${_pin%%:*}"; then
		pass "${_pin%%:*} states ${_pin#*:}"
	else
		fail "${_pin%%:*} does not state ${_pin#*:}"
	fi
done <<EOF
$PINS
EOF

# Any other line for a pinned symbol, in any host or installer fragment.
_turned=$(while IFS= read -r _pin; do
	_sym=$(printf '%s\n' "${_pin#*:}" | sed 's/^# //; s/[= ].*//')
	grep -HE "^(# )?$_sym[= ]" "$K"/host.fragment* \
	    "$K/installer.fragment" 2> /dev/null | grep -vF ":${_pin#*:}"
done <<EOF | grep -vxF "$K/installer.fragment:CONFIG_MAGIC_SYSRQ=y"
$PINS
EOF
)
if [ -z "$_turned" ] && [ -r "$K/installer.fragment" ]; then
	pass "no host or installer fragment turns one back"
else
	printf '%s\n' "$_turned" | sed 's/^/    /'
	fail "a host or installer fragment turns one back"
fi

tally_done
