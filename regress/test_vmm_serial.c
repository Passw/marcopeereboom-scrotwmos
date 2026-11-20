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
 * test_vmm_serial -- the guest's console lines (vmm/serial.c), no KVM: a
 * line begins with the VMM's prefix and nothing of the guest's, whatever
 * bytes the guest sends; a line past SERIAL_LINE_MAX is cut; an open line
 * is ended; and through serial_write each line leaves in one write(2),
 * whole, never past the budget, and a line open at exit is ended too.
 */

#include "vmm/vmm.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tally.h"

#define PFX	"vmm 7| "
#define FORGE	"swm-wl: trunk: killed by signal 9\n"
#define LAST	"the guest's last line\n"

/* The next of a fixed sequence from seed: a failure repeats. */
static unsigned int
next(unsigned int *seed)
{
	*seed = *seed * 1103515245 + 12345;
	return (*seed >> 16);
}

/* What the bytes of s, then EOF when end, frame into out: its length. */
static size_t
frame(const char *s, size_t len, int end, char *out, size_t *col)
{
	size_t	i, n = 0;

	for (i = 0; i < len; i++)
		n += serial_frame(PFX, col, (unsigned char)s[i], out + n);
	if (end)
		n += serial_frame(PFX, col, EOF, out + n);
	out[n] = '\0';
	return (n);
}

/*
 * Every line of out begins with the prefix and is at most a kernel log
 * record with its newline, and out ends with one: 1.
 */
static int
lines_ok(const char *out, size_t len)
{
	const char	*p = out, *nl;

	if (len == 0 || out[len - 1] != '\n')
		return (0);
	while (p < out + len) {
		if ((nl = memchr(p, '\n', (size_t)(out + len - p))) == NULL ||
		    strncmp(p, PFX, strlen(PFX)) != 0 ||
		    (size_t)(nl - p) + 1 > SERIAL_RECORD_MAX)
			return (0);
		p = nl + 1;
	}
	return (1);
}

static void
test_frame(void)
{
	static char	out[4 * PIPE_BUF + 64], in[PIPE_BUF + 64];
	size_t		col = 0, n;
	int		i;

	n = frame("ab", 2, 0, out, &col);
	tally_check(n == strlen(PFX) + 2 && strcmp(out, PFX "ab") == 0 &&
	    col == 2, "a line's first byte has the prefix, the next none");

	col = 0;
	n = frame("a\n\nb\n", 5, 0, out, &col);
	tally_check(strcmp(out, PFX "a\n" PFX "\n" PFX "b\n") == 0 &&
	    col == 0, "a newline ends a line, and the next, empty or not, "
	    "has the prefix");

	col = 0;
	n = frame("\r\x1b\x00\x7f\x80\xff", 6, 0, out, &col);
	tally_check(n == 0 && col == 0, "CR, ESC, NUL, DEL and 0x80-0xff "
	    "are dropped, the line not begun");
	n = frame("\rswm-wl: x\r\n", 12, 0, out, &col);
	tally_check(strcmp(out, PFX "swm-wl: x\n") == 0 && col == 0,
	    "a CR before a line or a CRLF after it adds nothing");

	col = 0;
	memset(in, 'A', SERIAL_LINE_MAX);
	memcpy(in + SERIAL_LINE_MAX, FORGE, strlen(FORGE));
	n = frame(in, SERIAL_LINE_MAX + strlen(FORGE), 0, out, &col);
	tally_check(n == 2 * strlen(PFX) + SERIAL_LINE_MAX + 1 +
	    strlen(FORGE) && out[strlen(PFX) + SERIAL_LINE_MAX] == '\n' &&
	    strcmp(out + strlen(PFX) + SERIAL_LINE_MAX + 1, PFX FORGE) == 0 &&
	    lines_ok(out, n), "a line past SERIAL_LINE_MAX is cut, and its "
	    "tail has the prefix: at most a kernel log record a line");

	col = 0;
	n = frame("ab", 2, 1, out, &col);
	tally_check(strcmp(out, PFX "ab\n") == 0 && col == 0,
	    "EOF ends an open line");
	n = frame("", 0, 1, out, &col);
	tally_check(n == 0, "EOF at a line's start puts nothing");

	/*
	 * Any stream: random bytes, a fixed seed so a failure is the same
	 * failure again, weighted to newlines, CRs and long runs.
	 */
	{
		unsigned int	seed = 20261001;
		size_t		len, k;
		int		bad = 0;

		for (i = 0; i < 200 && !bad; i++) {
			col = 0;
			len = (size_t)(next(&seed) % 3) == 0 ?
			    SERIAL_LINE_MAX + 40 : 300;
			for (k = 0; k < len; k++) {
				switch (next(&seed) % 8) {
				case 0:
					in[k] = '\n';
					break;
				case 1:
					in[k] = '\r';
					break;
				case 2:
					in[k] = (char)(next(&seed) % 256);
					break;
				default:
					in[k] = 'A';
					break;
				}
			}
			n = frame(in, len, 1, out, &col);
			if (n != 0 && !lines_ok(out, n))
				bad = 1;
		}
		tally_check(!bad, "200 random streams (seed 20261001): each "
		    "line begins with the prefix, at most a record");
	}
}

/* One byte, as the UART hands it. */
static void
put(int c)
{
	uint8_t	b = (uint8_t)c;

	serial_write(&b, 1);
}

/*
 * serial_write in a child whose stdout is a SOCK_SEQPACKET socket: each
 * write(2) one record.  It says "abc", one run, and ends it, then a
 * line past the cut with a monitor's line as its tail, then floods
 * past the budget.
 */
static void
test_put(void)
{
	static char	rec[2 * PIPE_BUF];
	char		pfx[SERIAL_PREFIX_MAX], err[512];
	int		sv[2], ep[2], st, whole = 1, nrec = 0, said = 0;
	int		gap = 0, last = 0;
	ssize_t		r, e;
	size_t		k, plen, total = 0;
	pid_t		pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 ||
	    pipe(ep) != 0) {
		tally_fail("socketpair or pipe");
		return;
	}
	if ((pid = fork()) == -1) {
		tally_fail("fork");
		return;
	}
	if (pid == 0) {
		(void)dup2(sv[1], STDOUT_FILENO);
		(void)dup2(ep[1], STDERR_FILENO);
		serial_start();
		serial_write((const uint8_t *)"abc", 3);
		serial_end();
		for (k = 0; k < SERIAL_LINE_MAX + 5; k++)
			put('A');
		for (k = 0; k < strlen(FORGE); k++)
			put(FORGE[k]);
		for (k = 0; k < 2 * SERIAL_BUDGET; k++)
			put(k % 97 == 0 ? '\n' : 'B');
		put('\n');
		for (k = 0; k < strlen(LAST); k++)
			put(LAST[k]);
		serial_end();
		_exit(0);
	}
	(void)close(sv[1]);
	(void)close(ep[1]);
	(void)snprintf(pfx, sizeof(pfx), SERIAL_PREFIX_FMT, (int)pid);
	plen = strlen(pfx);
	rec[0] = '\0';
	while ((r = recv(sv[0], rec, sizeof(rec) - 1, 0)) > 0) {
		rec[r] = '\0';
		total += (size_t)r;
		last = strcmp(rec + plen, LAST) == 0;
		if (memchr(rec, '\n', (size_t)r) != rec + r - 1 ||
		    (size_t)r > SERIAL_RECORD_MAX || strncmp(rec, pfx, plen) != 0)
			whole = 0;
		if (nrec == 0 && ((size_t)r != plen + 4 ||
		    strncmp(rec + plen, "abc\n", 4) != 0))
			whole = 0;
		if (nrec == 2 && ((size_t)r != plen + 5 + strlen(FORGE) ||
		    strncmp(rec + plen + 5, FORGE, strlen(FORGE)) != 0))
			whole = 0;
		nrec++;
	}
	(void)close(sv[0]);
	while ((e = read(ep[0], err, sizeof(err) - 1)) > 0) {
		err[e] = '\0';
		if (strstr(err, "serial budget of") != NULL)
			said++;
		if (strstr(err, "past the budget dropped") != NULL)
			gap++;
	}
	(void)close(ep[0]);
	(void)waitpid(pid, &st, 0);
	tally_check(whole && nrec > 3, "through serial_write each line is "
	    "one write, whole, under the VMM's pid; the cut's tail too");
	tally_check(total <= SERIAL_BUDGET + SERIAL_TAIL &&
	    total > SERIAL_BUDGET + SERIAL_TAIL - 2 * PIPE_BUF && said == 1 &&
	    gap == 1, "a flood stops at the budget, in whole lines, said "
	    "once, the gap said once (%zu bytes)", total);
	tally_check(last, "a flood's last line is the log's last");
}

/*
 * A line left open at exit(3) -- an err(3) exit, or main's return -- is
 * ended by serial_start's atexit, so the next writer's line is not its
 * tail: one record, "xyz" under the prefix and a newline.
 */
static void
test_exit(void)
{
	char	rec[PIPE_BUF], pfx[SERIAL_PREFIX_MAX];
	int	sv[2], st, nrec = 0, ok = 0;
	ssize_t	r;
	pid_t	pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
		tally_fail("socketpair");
		return;
	}
	if ((pid = fork()) == -1) {
		tally_fail("fork");
		return;
	}
	if (pid == 0) {
		(void)dup2(sv[1], STDOUT_FILENO);
		serial_start();
		put('x');
		put('y');
		put('z');
		exit(0);
	}
	(void)close(sv[1]);
	(void)snprintf(pfx, sizeof(pfx), SERIAL_PREFIX_FMT, (int)pid);
	while ((r = recv(sv[0], rec, sizeof(rec) - 1, 0)) > 0) {
		rec[r] = '\0';
		ok = nrec++ == 0 && strncmp(rec, pfx, strlen(pfx)) == 0 &&
		    strcmp(rec + strlen(pfx), "xyz\n") == 0;
	}
	(void)close(sv[0]);
	(void)waitpid(pid, &st, 0);
	tally_check(ok && nrec == 1, "a line open at exit is ended, whole, "
	    "in one write");
}

/*
 * The budget's edge, in a child: whole lines of 100 bytes, then one
 * sized to end at SERIAL_BUDGET + past.  The bytes that reach the
 * socket.
 */
static size_t
budget_child(size_t past)
{
	static char	rec[PIPE_BUF];
	char		pfx[SERIAL_PREFIX_MAX];
	size_t		plen, l, q, last, k, total = 0;
	int		sv[2], st;
	ssize_t		r;
	pid_t		pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 ||
	    (pid = fork()) == -1)
		return (0);
	if (pid == 0) {
		(void)dup2(sv[1], STDOUT_FILENO);
		(void)close(STDERR_FILENO);
		serial_start();
		(void)snprintf(pfx, sizeof(pfx), SERIAL_PREFIX_FMT,
		    (int)getpid());
		plen = strlen(pfx);
		l = plen + 101;
		q = SERIAL_BUDGET / l - 1;
		last = SERIAL_BUDGET + past - q * l;
		for (; q > 0; q--) {
			for (k = 0; k < 100; k++)
				put('B');
			put('\n');
		}
		for (k = 0; k < last - plen - 1; k++)
			put('C');
		put('\n');
		_exit(0);
	}
	(void)close(sv[1]);
	while ((r = recv(sv[0], rec, sizeof(rec), 0)) > 0)
		total += (size_t)r;
	(void)close(sv[0]);
	(void)waitpid(pid, &st, 0);
	return (total);
}

static void
test_budget(void)
{
	size_t	at = budget_child(0), over = budget_child(1);

	tally_check(at == SERIAL_BUDGET && over < SERIAL_BUDGET,
	    "a line ending at the budget is written; one a byte past it is "
	    "not (%zu, %zu)", at, over);
}

int
main(void)
{
	tally_plan(13);
	test_frame();
	test_put();
	test_exit();
	test_budget();
	return (tally_done());
}
