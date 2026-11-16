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

# Waits on a file's writes, no timer: tail -f wakes on each one.  Each
# takes $W, a directory of the suite's, for its FIFO.
#
# waitfor FILE SECS PROG: FILE's lines, those there and each one written
# after, to awk PROG till it exits, SECS at most.  PROG's exit, or 1 at
# SECS.
waitfor() {
	mkfifo "$W/wait.fifo" || return 1
	timeout "$2" tail -n +1 -f "$1" > "$W/wait.fifo" 2> /dev/null &
	_t=$!
	awk "$3" < "$W/wait.fifo"
	_r=$?
	kill "$_t" 2> /dev/null
	wait "$_t" 2> /dev/null
	rm -f "$W/wait.fifo"
	return "$_r"
}

# waitline FILE SECS ERE: a line of FILE's matches ERE, SECS at most.
waitline() {
	waitfor "$1" "$2" "/$3/ { f = 1; exit } END { exit !f }"
}
