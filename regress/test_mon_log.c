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
 * test_mon_log -- a session's output through the monitor
 * (lib/libsession/mon_log.c; doc/design-gpu-blame.md): a line cut
 * at PIPE_BUF; the budget, 64 KiB then dropped, one line for the spell,
 * refilled at 4 KiB a second on a fake clock; 32 sessions at once, at
 * most 32 KiB a pass; a pipe that hangs up, its held part out.
 */

#include "lib/libsession/mon_log.h"
#include "tally.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* What went out: each line, its length, how many, every byte. */
struct got {
	size_t	lines, bytes, maxlen, spells, badend;
	char	last[MON_LOG_LINE + 1];
};

static void
record(void *arg, const char *line, size_t len)
{
	struct got	*g = arg;

	g->lines++;
	g->bytes += len;
	if (len > g->maxlen)
		g->maxlen = len;
	if (len == 0 || line[len - 1] != '\n')
		g->badend++;
	if (strncmp(line, "log: ", 5) == 0 &&
	    strstr(line, ": output past its budget dropped\n") != NULL)
		g->spells++;
	memcpy(g->last, line, len < MON_LOG_LINE ? len : MON_LOG_LINE);
	g->last[len < MON_LOG_LINE ? len : MON_LOG_LINE] = '\0';
}

/* A pipe, its read end non-blocking. */
static void
mkpipe(int p[2])
{
	if (pipe(p) != 0 || fcntl(p[0], F_SETFL, O_NONBLOCK) != 0)
		abort();
}

static void
writeall(int fd, const char *b, size_t n)
{
	ssize_t	w;

	while (n > 0) {
		if ((w = write(fd, b, n)) <= 0)
			abort();
		b += w;
		n -= (size_t)w;
	}
}

static void
test_cut(void)
{
	struct mon_log	l;
	struct got	g;
	char		big[3 * MON_LOG_LINE];

	memset(&g, 0, sizeof(g));
	mon_log_init(&l);
	mon_log_open(&l, -1, "c1", 0, record, &g);
	(void)mon_log_feed(&l, "one\ntwo", 7, 0, record, &g);
	tally_check(g.lines == 1 && strcmp(g.last, "one\n") == 0 && l.len == 3,
	    "a whole line out, the part after it held");
	(void)mon_log_feed(&l, "\n", 1, 0, record, &g);
	tally_check(g.lines == 2 && strcmp(g.last, "two\n") == 0,
	    "the held part out at its newline, one line");
	memset(big, 'x', sizeof(big));
	memset(&g, 0, sizeof(g));
	(void)mon_log_feed(&l, big, sizeof(big), 0, record, &g);
	tally_check(g.lines == 3 && g.maxlen == MON_LOG_LINE && g.badend == 0 &&
	    l.len == 3,
	    "a line past PIPE_BUF cut: each part PIPE_BUF with its newline");
}

static void
test_budget(void)
{
	struct mon_log	l;
	struct got	g;
	char		line[1024];
	int		i;

	memset(line, 'b', sizeof(line) - 1);
	line[sizeof(line) - 1] = '\n';
	memset(&g, 0, sizeof(g));
	mon_log_init(&l);
	mon_log_open(&l, -1, "vm1", 1000, record, &g);
	for (i = 0; i < 64; i++)
		(void)mon_log_feed(&l, line, sizeof(line), 1000, record, &g);
	tally_check(g.lines == 64 && g.spells == 0 && g.bytes == 64 * 1024,
	    "64 KiB of lines: every one out");
	for (i = 0; i < 10; i++)
		(void)mon_log_feed(&l, line, sizeof(line), 1000, record, &g);
	tally_check(g.lines == 65 && g.spells == 1 &&
	    strcmp(g.last, "log: vm1: output past its budget dropped\n") == 0,
	    "past it: dropped, one line for the spell");
	memset(&g, 0, sizeof(g));
	(void)mon_log_feed(&l, line, sizeof(line), 1249, record, &g);
	tally_check(g.lines == 0,
	    "0.249 s on: 1019 bytes back, a 1 KiB line not");
	/*
	 * The bucket never credits ahead of the clock: an ask in between
	 * leaves its fraction of a byte's time banked, rounded up, so the
	 * line is out a millisecond past the exact 0.25 s.
	 */
	(void)mon_log_feed(&l, line, sizeof(line), 1251, record, &g);
	tally_check(g.lines == 1 && g.spells == 0 && g.bytes == 1024,
	    "0.251 s on: 1 KiB back (4 KiB a second), the line out");
	(void)mon_log_feed(&l, line, sizeof(line), 1251, record, &g);
	tally_check(g.lines == 2 && g.spells == 1,
	    "spent again: a second spell, said once more");
	memset(&g, 0, sizeof(g));
	for (i = 0; i < 70; i++)
		(void)mon_log_feed(&l, line, sizeof(line), 100000, record, &g);
	tally_check(g.lines == 65 && g.spells == 1 &&
	    g.bytes > 64 * 1024 && g.bytes < 64 * 1024 + MON_LOG_LINE,
	    "a long quiet: the budget whole again, never above 64 KiB");
}

static void
test_wants(void)
{
	struct mon_log	l;
	struct got	g;
	char		line[1024];
	int		p[2], i;

	memset(line, 'w', sizeof(line) - 1);
	line[sizeof(line) - 1] = '\n';
	memset(&g, 0, sizeof(g));
	mkpipe(p);
	mon_log_init(&l);
	tally_check(!mon_log_wants(&l, 0), "no pipe: not polled");
	mon_log_open(&l, p[0], "flood", 0, record, &g);
	tally_check(mon_log_wants(&l, 0), "a fresh budget: polled");
	for (i = 0; i < 65; i++)
		(void)mon_log_feed(&l, line, sizeof(line), 0, record, &g);
	tally_check(!mon_log_wants(&l, 0) && !mon_log_wants(&l, 999),
	    "spent: not polled, nor 0.999 s on (under a line's worth)");
	tally_check(mon_log_wants(&l, 1001),
	    "1.001 s on: a line's worth back (4 KiB), polled again");
	(void)close(p[1]);
	mon_log_close(&l, 1000, record, &g);
}

static void
test_pass(void)
{
	struct mon_log	l[32];
	struct got	g;
	char		buf[MON_LOG_READ];
	size_t		pass, total = 0;
	int		p[32][2], i, passes, ok = 1;

	memset(buf, 'p', sizeof(buf));
	for (i = 1; i <= (int)sizeof(buf); i += 100)
		buf[i - 1] = '\n';
	memset(&g, 0, sizeof(g));
	for (i = 0; i < 32; i++) {
		mkpipe(p[i]);
		writeall(p[i][1], buf, sizeof(buf));
		mon_log_init(&l[i]);
		mon_log_open(&l[i], p[i][0], "s", 0, record, &g);
	}
	for (passes = 0; passes < 16; passes++) {
		pass = 0;
		for (i = 0; i < 32; i++)
			(void)mon_log_read(&l[i], 0, &pass, record, &g);
		if (pass > MON_LOG_PASS)
			ok = 0;
		total += pass;
	}
	tally_check(ok, "32 sessions at once: at most 32 KiB a pass");
	tally_check(total == g.bytes && g.spells == 0 &&
	    g.bytes >= 32 * (sizeof(buf) - 100),
	    "every line out over the passes, none dropped");
	for (i = 0; i < 32; i++) {
		(void)close(p[i][1]);
		mon_log_close(&l[i], 0, record, &g);
	}
}

static void
test_hangup(void)
{
	struct mon_log	l;
	struct got	g;
	size_t		pass = 0;
	int		p[2], r;

	memset(&g, 0, sizeof(g));
	mkpipe(p);
	mon_log_init(&l);
	mon_log_open(&l, p[0], "gfx", 0, record, &g);
	writeall(p[1], "last words", 10);
	(void)close(p[1]);
	r = mon_log_read(&l, 0, &pass, record, &g);
	tally_check(r == 0 && g.lines == 0 && l.len == 10,
	    "a part with no newline held while the pipe has bytes");
	r = mon_log_read(&l, 0, &pass, record, &g);
	tally_check(r == 1 && l.fd == -1 && g.lines == 1 &&
	    strcmp(g.last, "last words\n") == 0,
	    "the hang-up: the held part out as a line, the read end closed");
	mon_log_close(&l, 0, record, &g);
	tally_check(g.lines == 1, "a close after the hang-up: nothing more");
	memset(&g, 0, sizeof(g));
	mkpipe(p);
	mon_log_open(&l, p[0], "c2", 0, record, &g);
	writeall(p[1], "a\nb\nc", 5);
	mon_log_close(&l, 0, record, &g);
	tally_check(g.lines == 3 && l.fd == -1 && strcmp(g.last, "c\n") == 0,
	    "a close with the writer alive: what is there read, then shut");
	(void)close(p[1]);
	mkpipe(p);
	mon_log_open(&l, p[0], "c3", 0, record, &g);
	mon_log_open(&l, -1, "c4", 0, record, &g);
	tally_check(fcntl(p[0], F_GETFD) == -1 && errno == EBADF,
	    "a log opened again closes the one it held");
	(void)close(p[1]);
}

int
main(void)
{
	tally_plan(20);
	printf("session output through the monitor:\n");
	test_cut();
	test_budget();
	test_wants();
	test_pass();
	test_hangup();
	return (tally_done());
}
