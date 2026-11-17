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


# swtpm.sh -- sourced by the boot tests: the swtpm that qemu's TPM is.
# tpm_start starts one, its state in $WORK/tpm, kept across boots (a
# reboot resets the PCRs and keeps the TPM), its control socket
# $WORK/tpm.sock, its pid TPID; tpm_stop stops it, by that pid, ours.
# The test sets TPID="" and kills a TPID left in its cleanup.

tpm_start() {
	mkdir -p "$WORK/tpm"
	rm -f "$WORK/tpm.sock"
	swtpm socket --tpm2 --tpmstate dir="$WORK/tpm" \
	    --ctrl type=unixio,path="$WORK/tpm.sock" \
	    > "$WORK/swtpm.log" 2>&1 &
	TPID=$!
	_i=0
	while [ ! -S "$WORK/tpm.sock" ] && [ $_i -lt 50 ]; do
		sleep 0.1
		_i=$((_i + 1))
	done
}

tpm_stop() {
	[ -z "$TPID" ] || { kill "$TPID" 2>/dev/null; wait "$TPID" 2>/dev/null; }
	TPID=""
}
