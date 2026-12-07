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

# tpm2_swtpm.sh <test> -- run test with TPM2_DEV a fresh swtpm of its own
# (a TPM 2.0, started, state in a directory removed after), unless
# TPM2_DEV names one already.  No swtpm: the test runs without, and
# skips its TPM half.  The box's own TPM is never used.

[ -n "$TPM2_DEV" ] && exec "$@"
command -v swtpm > /dev/null 2>&1 || exec "$@"
_d=$(mktemp -d "${TMPDIR:-/tmp}/swtpm.XXXXXX") || exit 1
swtpm socket --tpm2 --tpmstate dir="$_d" \
    --server type=unixio,path="$_d/sock" --ctrl type=unixio,path="$_d/ctrl" \
    --flags not-need-init,startup-clear --pid file="$_d/pid" &
_pid=$!
_i=0
until [ -S "$_d/sock" ] || [ $_i -ge 50 ]; do
	sleep 0.1
	_i=$((_i + 1))
done
TPM2_DEV="$_d/sock" "$@"
_rc=$?
# Stop it through its control channel, its own shutdown.  A swtpm that
# is still up 5 s later (one can spin on a TERM under load) is killed.
swtpm_ioctl --unix "$_d/ctrl" -s > /dev/null 2>&1 || kill "$_pid" 2>/dev/null
_i=0
while kill -0 "$_pid" 2>/dev/null && [ $_i -lt 50 ]; do
	sleep 0.1
	_i=$((_i + 1))
done
kill -9 "$_pid" 2>/dev/null
wait "$_pid" 2>/dev/null
rm -rf "${_d:?}"
exit $_rc
