/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * serial -- the guest's console log: what a guest writes to its console,
 * hvc0 on the virtio console's port 1, or to its UART, as lines on our
 * stdout, each begun by "vmm <pid>| " (SERIAL_PREFIX_FMT).
 *
 * That stdout is a log dom0 writes too (the monitor's, with its own lines
 * and our stderr's), and a reader tells a line's writer by how it begins:
 * the prefix is ours, never the guest's, so no guest byte begins a line
 * of its own and prints as the monitor.  The pid is the host's (a VM gets
 * no pid namespace): the one the monitor said it started.
 *
 * A line is cut at SERIAL_LINE_MAX, its rest a new line under the prefix,
 * so a framed line is at most SERIAL_RECORD_MAX.  It is held here until
 * its newline and leaves in one write(2), whole: on the kernel log, one
 * write is one record; on a log file opened O_APPEND, one append; on a
 * pipe, up to PIPE_BUF is atomic.  A part written alone would let
 * another writer's newline land inside it, and its tail begin a line
 * unmarked; so a short write is not retried, and the rest of that line
 * is dropped.
 *
 * Both of the guest's ways in feed the one line held, from any vcpu's
 * exit: the UART's under the port lock, the console port's under the
 * device's.  So the line and its counts have a lock of their own.
 */

#include "vmm/vmm.h"

#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

size_t
serial_frame(const char *prefix, size_t *col, int c, char *out)
{
	size_t	n;

	n = 0;
	if (c == EOF) {
		if (*col != 0)
			out[n++] = '\n';
		*col = 0;
		return (n);
	}
	/*
	 * Printable ASCII, newline and tab pass; control bytes, escapes and
	 * 0x80-0xFF (so any UTF-8 multibyte too) do not, so a hostile guest
	 * cannot drive the operator's terminal through its console.  Nor
	 * does carriage return: on a terminal it puts the cursor back over
	 * the prefix.  Linux's console emits CRLF; the LF ends the line.
	 */
	if (!((c >= 0x20 && c < 0x7f) || c == '\n' || c == '\t'))
		return (0);
	if (*col == 0) {
		n = strlen(prefix);
		memcpy(out, prefix, n);
	}
	out[n++] = (char)c;
	if (c == '\n')
		*col = 0;
	else if (++*col == SERIAL_LINE_MAX) {
		out[n++] = '\n';
		*col = 0;
	}
	return (n);
}

/*
 * The serial's budget: what a guest says is written to our stdout -- a
 * log on disk, or the operator's terminal -- and a userland that writes
 * without end must not fill either.  Past the budget the lines are
 * dropped, said once on stderr; the limit is the host's, where a limit
 * on a guest belongs.  A mebibyte is fifty boots' worth of a guest's own
 * lines and a second of a guest that floods.  It counts what is written,
 * the prefixes too, in whole lines: never past the budget.
 */
static char		serial_prefix[SERIAL_PREFIX_MAX];
static char		serial_line[PIPE_BUF];
static size_t		serial_len, serial_col, serial_written;
static int		serial_spent, serial_short;
static pthread_mutex_t	serial_lock = PTHREAD_MUTEX_INITIALIZER;

_Static_assert(SERIAL_PREFIX_MAX - 1 + SERIAL_LINE_MAX + 1 <=
    sizeof(serial_line), "a framed line must fit the line held");
_Static_assert(SERIAL_FRAME_MAX >= SERIAL_PREFIX_MAX + 1,
    "serial_frame's out holds a prefix, a byte and a cut's newline");

/* The line held, out in one write(2) if the budget has room: locked. */
static void
serial_flush(void)
{
	ssize_t	w;

	if (serial_len == 0)
		return;
	if (!serial_spent && serial_written + serial_len > SERIAL_BUDGET) {
		serial_spent = 1;
		warnx("serial budget of %lu bytes spent; the rest is dropped",
		    SERIAL_BUDGET);
	}
	if (!serial_spent) {
		while ((w = write(STDOUT_FILENO, serial_line, serial_len)) ==
		    -1 && errno == EINTR)
			;
		if (w > 0)
			serial_written += (size_t)w;
		if (w != (ssize_t)serial_len && !serial_short) {
			serial_short = 1;
			warnx("serial: a line not written whole; dropped");
		}
	}
	serial_len = 0;
}

/*
 * The prefix of our pid, and serial_end at exit: an err(3) exit, or a
 * return from main, ends a line left open.  Before any guest byte.
 */
void
serial_start(void)
{
	(void)snprintf(serial_prefix, sizeof(serial_prefix),
	    SERIAL_PREFIX_FMT, (int)getpid());
	if (atexit(serial_end) != 0)
		err(VMM_EXIT_FAILURE, "atexit");
}

/*
 * n guest bytes, from the UART's port exit or the console port's
 * notify: framed into the line held, each line out as it ends.  One
 * lock for the run, and none of the walk once the budget is spent.
 */
void
serial_write(const uint8_t *p, size_t n)
{
	size_t	i, k;

	(void)pthread_mutex_lock(&serial_lock);
	for (i = 0; i < n && !serial_spent; i++) {
		k = serial_frame(serial_prefix, &serial_col, p[i],
		    serial_line + serial_len);
		serial_len += k;
		if (k > 0 && serial_line[serial_len - 1] == '\n')
			serial_flush();
	}
	(void)pthread_mutex_unlock(&serial_lock);
}

/* A line left open ends here, or the next writer's line is its tail. */
void
serial_end(void)
{
	(void)pthread_mutex_lock(&serial_lock);
	serial_len += serial_frame(serial_prefix, &serial_col, EOF,
	    serial_line + serial_len);
	serial_flush();
	(void)pthread_mutex_unlock(&serial_lock);
}
