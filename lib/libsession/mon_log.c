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
 * A session's output through the monitor (mon_log.h).  A line is held
 * here until its newline, or until MON_LOG_LINE - 1 bytes of it, where it
 * is cut and given a newline, as vmm/serial.c cuts a guest's: each line
 * leaves in one call, so on the kernel's log one line is one record.
 * The budget counts whole lines; a line it has no room for is dropped
 * whole, never cut to fit.
 */

#include "lib/libsession/mon_log.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

/* The spell's line, at most: "log: " the name ": output past ..." */
#define MON_LOG_SPELL	(MON_LOG_NAME + 48)
/* A closing read's bound: a default pipe's 64 KiB and a budget's. */
#define MON_LOG_CLOSE_READS	((65536 + MON_LOG_BUDGET) / MON_LOG_READ)

void
mon_log_init(struct mon_log *l)
{
	memset(l, 0, sizeof(*l));
	l->fd = -1;
}

/* The budget refilled to now_ms: MON_LOG_REFILL a second, to its top. */
static void
refill(struct mon_log *l, uint64_t now_ms)
{
	uint64_t	add;

	if (now_ms <= l->at_ms)
		return;
	add = (now_ms - l->at_ms) * MON_LOG_REFILL / 1000;
	if (l->budget + add >= MON_LOG_BUDGET) {
		l->budget = MON_LOG_BUDGET;
		l->at_ms = now_ms;
		return;
	}
	/* Only the whole bytes: the rest of the time stays unspent. */
	l->budget += add;
	l->at_ms += add * 1000 / MON_LOG_REFILL;
}

/* The held line out, if the budget has room; its bytes, or 0. */
static size_t
emit(struct mon_log *l, uint64_t now_ms, mon_log_out_fn *out, void *arg)
{
	char	spell[MON_LOG_SPELL];
	size_t	n = l->len;
	int	k;

	l->len = 0;
	if (n == 0)
		return (0);
	refill(l, now_ms);
	if (n <= l->budget) {
		l->budget -= n;
		l->spent = 0;
		out(arg, l->line, n);
		return (n);
	}
	if (l->spent)
		return (0);
	l->spent = 1;
	k = snprintf(spell, sizeof(spell), "log: %s: output past its budget "
	    "dropped\n", l->name);
	if (k < 0)
		return (0);
	if ((size_t)k >= sizeof(spell))
		k = sizeof(spell) - 1;
	out(arg, spell, (size_t)k);
	return ((size_t)k);
}

size_t
mon_log_feed(struct mon_log *l, const char *buf, size_t n, uint64_t now_ms,
    mon_log_out_fn *out, void *arg)
{
	size_t	i, sent = 0;

	for (i = 0; i < n; i++) {
		l->line[l->len++] = buf[i];
		if (buf[i] == '\n')
			sent += emit(l, now_ms, out, arg);
		else if (l->len == MON_LOG_LINE - 1) {
			l->line[l->len++] = '\n';
			sent += emit(l, now_ms, out, arg);
		}
	}
	return (sent);
}

/*
 * What a read of n bytes can send at most: the held part, the n bytes, a
 * newline at each cut, and one spell's line.
 */
static size_t
worst(const struct mon_log *l, size_t n)
{
	return (l->len + n + n / (MON_LOG_LINE - 1) + 1 + MON_LOG_SPELL);
}

/* The held part out as a line of its own, and the read end closed. */
static void
end(struct mon_log *l, uint64_t now_ms, mon_log_out_fn *out, void *arg)
{
	if (l->len > 0) {
		l->line[l->len++] = '\n';
		(void)emit(l, now_ms, out, arg);
	}
	if (l->fd >= 0)
		(void)close(l->fd);
	l->fd = -1;
	l->len = 0;
}

int
mon_log_read(struct mon_log *l, uint64_t now_ms, size_t *pass,
    mon_log_out_fn *out, void *arg)
{
	char	buf[MON_LOG_READ];
	size_t	n = sizeof(buf);
	ssize_t	r;

	if (l->fd < 0)
		return (0);
	while (n > 0 && *pass + worst(l, n) > MON_LOG_PASS)
		n /= 2;
	if (n == 0)
		return (0);	/* the pass is full: the next one reads */
	r = read(l->fd, buf, n);
	if (r > 0) {
		*pass += mon_log_feed(l, buf, (size_t)r, now_ms, out, arg);
		return (0);
	}
	if (r < 0 && (errno == EAGAIN || errno == EINTR))
		return (0);
	end(l, now_ms, out, arg);
	return (1);
}

int
mon_log_wants(struct mon_log *l, uint64_t now_ms)
{
	if (l->fd < 0)
		return (0);
	refill(l, now_ms);
	return (!l->spent || l->budget >= MON_LOG_LINE);
}

void
mon_log_open(struct mon_log *l, int fd, const char *name, uint64_t now_ms,
    mon_log_out_fn *out, void *arg)
{
	mon_log_close(l, now_ms, out, arg);
	l->fd = fd;
	(void)strlcpy(l->name, name, sizeof(l->name));
	l->budget = MON_LOG_BUDGET;
	l->at_ms = now_ms;
	l->spent = 0;
}

void
mon_log_close(struct mon_log *l, uint64_t now_ms, mon_log_out_fn *out,
    void *arg)
{
	char	buf[MON_LOG_READ];
	ssize_t	r;
	int	i;

	if (l->fd < 0)
		return;
	/*
	 * A pipe's worth and its budget's, at most: a writer still alive
	 * (another process kept the write end) cannot hold the monitor here.
	 */
	for (i = 0; i < MON_LOG_CLOSE_READS; i++) {
		if ((r = read(l->fd, buf, sizeof(buf))) > 0)
			(void)mon_log_feed(l, buf, (size_t)r, now_ms, out, arg);
		else if (r == 0 || errno != EINTR)
			break;
	}
	end(l, now_ms, out, arg);
}
