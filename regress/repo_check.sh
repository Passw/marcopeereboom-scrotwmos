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
# repo_check.sh -- is the repo an install fetches from reachable?  Sourced
# by the suites that install Void (test_install.sh, test_boot.sh).

# repo_reachable: the install's repo ($MIRROR, else the installer's
# default) serves this arch's index.  xbps-install -S cannot say: it exits
# 0 when the fetch fails, so in a box with no network (runbox) the suite
# ran and failed at the install instead of skipping.  The index is fetched
# into a directory of our own and removed with what a cut fetch left
# there: xbps-fetch -o renames its file over the path, so -o /dev/null
# would replace the device.  A network that drops the packets fails the
# probe after REPO_CHECK_TIMEOUT seconds instead of hanging it; no
# xbps-fetch is said, not taken for no network.
repo_reachable() {
	_repo=${MIRROR:-https://repo-fastly.voidlinux.org/current}
	_idx="$(uname -m)-repodata"
	case "$_repo" in
	/*)	[ -f "$_repo/$_idx" ]
		return ;;
	esac
	command -v xbps-fetch > /dev/null 2>&1 ||
	    { echo "repo_check: no xbps-fetch" >&2; return 1; }
	_rd=$(mktemp -d "${TMPDIR:-/tmp}/repo.XXXXXX") || return 1
	(cd "$_rd" && timeout "${REPO_CHECK_TIMEOUT:-30}" \
	    xbps-fetch "$_repo/$_idx") > /dev/null 2>&1
	_rc=$?
	rm -rf "${_rd:?}"
	return $_rc
}
