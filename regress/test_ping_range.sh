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
# test_ping_range.sh -- the ping range on the signed host command line is
# the session gids: from SESSION_UID_FLOOR (lib/libsession/session_uid.h)
# to the top gid session_uid_ok takes, 4294967294.  Two files, one number:
# move the floor and forget the command line, and a session loses ping or
# something below the floor gains it.
#
# usage: test_ping_range.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=2

_floor=$(sed -n 's/^#define SESSION_UID_FLOOR[[:space:]]*\([0-9]*\)U$/\1/p' \
    "$ROOT/lib/libsession/session_uid.h")
_range=$(sed -n 's/^CONFIG_CMDLINE=.*sysctl\.net\.ipv4\.ping_group_range=\\"\([0-9]* [0-9]*\)\\".*/\1/p' \
    "$ROOT/kernel/host.fragment")

[ -n "$_floor" ] && [ "${_range% *}" = "$_floor" ] &&
    pass "the ping range starts at SESSION_UID_FLOOR ($_floor)" ||
    fail "the ping range '$_range' does not start at the floor '$_floor'"
[ "${_range#* }" = 4294967294 ] &&
    pass "the ping range ends at the top session gid, 4294967294" ||
    fail "the ping range '$_range' does not end at 4294967294"

tally_done
