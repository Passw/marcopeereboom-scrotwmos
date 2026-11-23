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
# signer.sh -- the signer a release's make calls as SCROTWMOS_SIGNER
# (doc/building.md, "A signer"): it holds the secret keys, and the build
# never does.  One request a run, on stdin and stdout:
#
#     signer.sh signify kernel|installer [-e] < message > signature
#     signer.sh image r|b|i VERSION DATE < kernel > signed
#
# signify kernel: a kernel or the kernels' index.  signify installer -e:
# the media's list, and nothing else: the installer key also signs SWMR
# headers, whose signed message is their 64-byte SHA-512 (keys.c), so a
# message of 64 bytes or fewer, or one not -e, is refused.  image: the
# kernel signed by swmtool release sign, the release key for r (a dom0
# kernel) and b (the stub), the installer key for i.  Run as an ssh forced
# command (with restrict), the request is SSH_ORIGINAL_COMMAND, read as
# words, and nothing else is run.  It runs no code of the tree it signs
# for: signify and SIGNER_SWMTOOL, a swmtool built once from a reviewed
# commit with these keys' public halves.  It signs what it is sent: the
# build checks each result, and a build that is not the owner's gets
# anything signed (doc/building.md).
#
# SIGNER_KEYS: the directory of kernel.sec, release.sec, installer.sec and
# their .pub (unlocked, for this signing alone).  SIGNER_SWMTOOL: that
# swmtool.  SIGNER_MAX [1073741824]: the most bytes a request may send.
# Each request is logged here (logger, tag signer) and said on stderr.
# 0, or 1 said (nothing on stdout), 2 for a request it does not take.

set -u

die() {
	echo "signer: $1" >&2
	logger -t signer "refused: $1" 2>/dev/null || :
	exit "${2:-1}"
}

: "${SIGNER_KEYS:?signer: no SIGNER_KEYS}"
: "${SIGNER_SWMTOOL:?signer: no SIGNER_SWMTOOL}"
MAX=${SIGNER_MAX:-1073741824}

# The request: the arguments, or a forced command's, as words (no glob).
if [ $# -eq 0 ] && [ -n "${SSH_ORIGINAL_COMMAND:-}" ]; then
	set -f
	# shellcheck disable=SC2086
	set -- $SSH_ORIGINAL_COMMAND
	set +f
	# The client's command word, when SCROTWMOS_SIGNER names this file.
	case ${1:-} in
	*/signer.sh|signer.sh) shift ;;
	esac
fi

num() {
	case $1 in
	''|*[!0-9.]*) die "not a version or date: $1" 2 ;;
	esac
}

# stdin into $1, SIGNER_MAX bytes at most; its size, its sha256 said and
# logged as request $2.
take() {
	head -c "$((MAX + 1))" > "$1" || die "$2: nothing read"
	n=$(wc -c < "$1")
	[ "$n" -le "$MAX" ] || die "$2: more than $MAX bytes" 2
	s="$2, $n bytes, sha256 $(sha256sum < "$1" | cut -c1-64)"
	echo "signer: $s" >&2
	logger -t signer "$s" 2>/dev/null || :
}

W=$(mktemp -d "${TMPDIR:-/tmp}/signer.XXXXXX") || die "no work directory"
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
umask 077

case ${1:-} in
signify)
	case $#:${2:-}:${3:-} in
	2:kernel:) e= ;;
	3:installer:-e) e=-e ;;
	*) die "signify: kernel, or installer -e" 2 ;;
	esac
	take "$W/m" "signify $2 $e"
	[ "$2" = kernel ] || [ "$(wc -c < "$W/m")" -gt 64 ] ||
	    die "signify installer: 64 bytes or fewer, an SWMR digest's size" 2
	signify -S $e -s "$SIGNER_KEYS/$2.sec" -m "$W/m" -x "$W/s" ||
	    die "signify $2: not signed"
	cat "$W/s"
	;;
image)
	[ $# -eq 4 ] || die "image: r|b|i VERSION DATE" 2
	case $2 in
	r|b) k=release ;;
	i) k=installer ;;
	*) die "image: no kind $2" 2 ;;
	esac
	num "$3"
	num "$4"
	take "$W/k" "image $2 version $3 date $4"
	"$SIGNER_SWMTOOL" release sign "-$2" -s "$SIGNER_KEYS/$k.sec" \
	    -p "$SIGNER_KEYS/$k.pub" -v "$3" -d "$4" -o "$W/o" "$W/k" \
	    < /dev/null >&2 || die "image $2: not signed"
	cat "$W/o"
	;;
*)
	die "no such request: ${1:-none}" 2
	;;
esac
