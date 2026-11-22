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
 * QMP's messages, read for the few things swmtool vm asks: one JSON
 * object a line, its kind by its one known key (QMP, return, error,
 * event), and an error's desc.  The whole line is held to JSON's
 * grammar (RFC 8259), nested at most QMP_DEPTH deep; what is not is
 * QMP_BAD.  An error's desc is kept printable ASCII: it goes to a
 * terminal.
 *
 * Then the lines off the socket, and a command's reply waited for: one
 * deadline for the whole wait, not one a read.  A qemu that sends event
 * after event, or a byte at a time, holds the caller no longer than one
 * that sends nothing.
 */

#include "installer/vm.h"

#include <sys/socket.h>

#include <err.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define QMP_DEPTH	32

/* Where a read is: the bytes, their end, and the depth now. */
struct rd {
	const char	*p;
	const char	*end;
	int		 depth;
};

static int	value(struct rd *);

static void
ws(struct rd *r)
{
	while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' ||
	    *r->p == '\n' || *r->p == '\r'))
		r->p++;
}

static int
hex(char c)
{
	if (c >= '0' && c <= '9')
		return (c - '0');
	if (c >= 'a' && c <= 'f')
		return (c - 'a' + 10);
	if (c >= 'A' && c <= 'F')
		return (c - 'A' + 10);
	return (-1);
}

/*
 * A string, at its quote: its characters into out (cap bytes, NUL
 * ended; NULL: kept nowhere), each one not printable ASCII a '?', and
 * past it.  0, or -1.
 */
static int
string(struct rd *r, char *out, size_t cap)
{
	size_t	n = 0;
	int	c, i, h;

	if (r->p >= r->end || *r->p != '"')
		return (-1);
	r->p++;
	for (;;) {
		if (r->p >= r->end)
			return (-1);
		c = (unsigned char)*r->p++;
		if (c == '"')
			break;
		if (c < 0x20)
			return (-1);
		if (c == '\\') {
			if (r->p >= r->end)
				return (-1);
			switch (c = *r->p++) {
			case '"': case '\\': case '/':
				break;
			case 'b': case 'f': case 'n': case 'r': case 't':
				c = '?';
				break;
			case 'u':
				for (c = 0, i = 0; i < 4; i++) {
					if (r->p >= r->end ||
					    (h = hex(*r->p++)) < 0)
						return (-1);
					c = c * 16 + h;
				}
				break;
			default:
				return (-1);
			}
		}
		if (c < 0x20 || c > 0x7e)
			c = '?';
		if (out != NULL && n + 1 < cap)
			out[n++] = (char)c;
	}
	if (out != NULL && cap > 0)
		out[n] = '\0';
	return (0);
}

static int
number(struct rd *r)
{
	const char	*s = r->p;

	if (r->p < r->end && *r->p == '-')
		r->p++;
	if (r->p >= r->end || *r->p < '0' || *r->p > '9')
		return (-1);
	if (*r->p == '0')
		r->p++;
	else
		while (r->p < r->end && *r->p >= '0' && *r->p <= '9')
			r->p++;
	if (r->p < r->end && *r->p == '.') {
		r->p++;
		if (r->p >= r->end || *r->p < '0' || *r->p > '9')
			return (-1);
		while (r->p < r->end && *r->p >= '0' && *r->p <= '9')
			r->p++;
	}
	if (r->p < r->end && (*r->p == 'e' || *r->p == 'E')) {
		r->p++;
		if (r->p < r->end && (*r->p == '+' || *r->p == '-'))
			r->p++;
		if (r->p >= r->end || *r->p < '0' || *r->p > '9')
			return (-1);
		while (r->p < r->end && *r->p >= '0' && *r->p <= '9')
			r->p++;
	}
	return (r->p > s ? 0 : -1);
}

static int
word(struct rd *r, const char *w)
{
	size_t	n = strlen(w);

	if ((size_t)(r->end - r->p) < n || memcmp(r->p, w, n) != 0)
		return (-1);
	r->p += n;
	return (0);
}

/*
 * An object, at its brace.  Each member's key compared with want: the
 * value of the first that is want, a string, into out (cap bytes); *got
 * set when one was.  want NULL: none kept.  0, or -1.
 */
static int
object(struct rd *r, const char *want, char *out, size_t cap, int *got)
{
	char	key[16];
	int	rc = -1;

	if (++r->depth > QMP_DEPTH)
		return (-1);
	r->p++;
	ws(r);
	if (r->p < r->end && *r->p == '}') {
		r->p++;
		rc = 0;
		goto out;
	}
	for (;;) {
		ws(r);
		if (string(r, key, sizeof(key)) != 0)
			goto out;
		ws(r);
		if (r->p >= r->end || *r->p++ != ':')
			goto out;
		ws(r);
		if (want != NULL && !*got && strcmp(key, want) == 0 &&
		    r->p < r->end && *r->p == '"') {
			if (string(r, out, cap) != 0)
				goto out;
			*got = 1;
		} else if (value(r) != 0)
			goto out;
		ws(r);
		if (r->p >= r->end)
			goto out;
		if (*r->p == '}') {
			r->p++;
			break;
		}
		if (*r->p++ != ',')
			goto out;
	}
	rc = 0;
out:
	r->depth--;
	return (rc);
}

static int
array(struct rd *r)
{
	int	rc = -1;

	if (++r->depth > QMP_DEPTH)
		return (-1);
	r->p++;
	ws(r);
	if (r->p < r->end && *r->p == ']') {
		r->p++;
		rc = 0;
		goto out;
	}
	for (;;) {
		ws(r);
		if (value(r) != 0)
			goto out;
		ws(r);
		if (r->p >= r->end)
			goto out;
		if (*r->p == ']') {
			r->p++;
			break;
		}
		if (*r->p++ != ',')
			goto out;
	}
	rc = 0;
out:
	r->depth--;
	return (rc);
}

static int
value(struct rd *r)
{
	int	got = 0;

	if (r->p >= r->end)
		return (-1);
	switch (*r->p) {
	case '{':
		return (object(r, NULL, NULL, 0, &got));
	case '[':
		return (array(r));
	case '"':
		return (string(r, NULL, 0));
	case 't':
		return (word(r, "true"));
	case 'f':
		return (word(r, "false"));
	case 'n':
		return (word(r, "null"));
	default:
		return (number(r));
	}
}

enum qmp_kind
qmp_msg(const char *buf, size_t len, char *desc, size_t cap)
{
	struct rd	 r = { buf, buf + len, 0 };
	enum qmp_kind	 kind = QMP_BAD, k;
	char		 key[16];
	int		 got = 0;

	if (cap > 0)
		desc[0] = '\0';
	ws(&r);
	if (r.p >= r.end || *r.p != '{')
		return (QMP_BAD);
	r.p++;
	r.depth = 1;
	ws(&r);
	if (r.p < r.end && *r.p == '}')
		return (QMP_BAD);
	for (;;) {
		ws(&r);
		if (string(&r, key, sizeof(key)) != 0)
			goto bad;
		ws(&r);
		if (r.p >= r.end || *r.p++ != ':')
			goto bad;
		ws(&r);
		k = strcmp(key, "QMP") == 0 ? QMP_GREETING :
		    strcmp(key, "return") == 0 ? QMP_RETURN :
		    strcmp(key, "error") == 0 ? QMP_ERROR :
		    strcmp(key, "event") == 0 ? QMP_EVENT : QMP_BAD;
		if (k != QMP_BAD && kind != QMP_BAD)
			goto bad;		/* two kinds */
		if (k != QMP_BAD)
			kind = k;
		if (k == QMP_ERROR) {
			if (r.p >= r.end || *r.p != '{' ||
			    object(&r, "desc", desc, cap, &got) != 0)
				goto bad;
		} else if (value(&r) != 0)
			goto bad;
		ws(&r);
		if (r.p >= r.end)
			goto bad;
		if (*r.p == '}') {
			r.p++;
			break;
		}
		if (*r.p++ != ',')
			goto bad;
	}
	ws(&r);
	if (r.p != r.end)
		goto bad;
	return (kind);
bad:
	if (cap > 0)
		desc[0] = '\0';
	return (QMP_BAD);
}

/*
 * A number at r that is a whole one, not negative, into *v; past it.  0,
 * or -1 (no number; a fraction, an exponent, a sign or past 64 bits is
 * none of query-blockstats' counters).
 */
static int
counter(struct rd *r, uint64_t *v)
{
	const char	*s = r->p, *p;

	if (number(r) != 0)
		return (-1);
	*v = 0;
	for (p = s; p < r->p; p++) {
		if (*p < '0' || *p > '9' || *v > (UINT64_MAX - 9) / 10)
			return (-1);
		*v = *v * 10 + (uint64_t)(*p - '0');
	}
	return (0);
}

/*
 * One device of query-blockstats' return, at its brace: its stats'
 * rd_bytes and wr_bytes added to *rd and *wr; every other member, its
 * parent's stats among them, passed over.  0, or -1.
 */
static int
blockdev(struct rd *r, uint64_t *rd, uint64_t *wr)
{
	uint64_t	v;
	char		key[16];
	int		rc = -1, stats = 0;

	if (r->p >= r->end || *r->p != '{' || ++r->depth > QMP_DEPTH)
		return (-1);
	r->p++;
	ws(r);
	if (r->p < r->end && *r->p == '}') {
		r->p++;
		rc = 0;
		goto out;
	}
	for (;;) {
		ws(r);
		if (string(r, key, sizeof(key)) != 0)
			goto out;
		ws(r);
		if (r->p >= r->end || *r->p++ != ':')
			goto out;
		ws(r);
		if (!stats && strcmp(key, "stats") == 0 && r->p < r->end &&
		    *r->p == '{') {
			stats = 1;
			if (++r->depth > QMP_DEPTH)
				goto out;
			r->p++;
			ws(r);
			if (r->p < r->end && *r->p == '}')
				r->p++;
			else for (;;) {
				ws(r);
				if (string(r, key, sizeof(key)) != 0)
					goto out;
				ws(r);
				if (r->p >= r->end || *r->p++ != ':')
					goto out;
				ws(r);
				if (strcmp(key, "rd_bytes") == 0 ||
				    strcmp(key, "wr_bytes") == 0) {
					if (counter(r, &v) != 0)
						goto out;
					*(key[0] == 'r' ? rd : wr) += v;
				} else if (value(r) != 0)
					goto out;
				ws(r);
				if (r->p >= r->end)
					goto out;
				if (*r->p == '}') {
					r->p++;
					break;
				}
				if (*r->p++ != ',')
					goto out;
			}
			r->depth--;
		} else if (value(r) != 0)
			goto out;
		ws(r);
		if (r->p >= r->end)
			goto out;
		if (*r->p == '}') {
			r->p++;
			break;
		}
		if (*r->p++ != ',')
			goto out;
	}
	rc = 0;
out:
	r->depth--;
	return (rc);
}

int
qmp_blockstats(const char *buf, size_t len, uint64_t *rd, uint64_t *wr)
{
	struct rd	r = { buf, buf + len, 1 };
	char		key[16];
	uint64_t	srd = 0, swr = 0;	/* the sums: out on success */
	int		got = 0;

	*rd = *wr = 0;
	if (qmp_msg(buf, len, NULL, 0) != QMP_RETURN)
		return (-1);
	/* A whole return, held to JSON's grammar: its members read again. */
	ws(&r);
	r.p++;
	for (;;) {
		ws(&r);
		if (string(&r, key, sizeof(key)) != 0)
			return (-1);
		ws(&r);
		r.p++;				/* its ':' */
		ws(&r);
		if (strcmp(key, "return") == 0) {
			if (r.p >= r.end || *r.p != '[')
				return (-1);
			got = 1;
			r.p++;
			r.depth++;
			ws(&r);
			if (r.p < r.end && *r.p == ']')
				r.p++;
			else for (;;) {
				ws(&r);
				if (blockdev(&r, &srd, &swr) != 0)
					return (-1);
				ws(&r);
				if (r.p >= r.end)
					return (-1);
				if (*r.p == ']') {
					r.p++;
					break;
				}
				if (*r.p++ != ',')
					return (-1);
			}
			r.depth--;
		} else if (value(&r) != 0)
			return (-1);
		ws(&r);
		if (r.p >= r.end)
			return (-1);
		if (*r.p == '}')
			break;
		r.p++;				/* its ',' */
	}
	if (!got)
		return (-1);
	*rd = srd;
	*wr = swr;
	return (0);
}

ssize_t
qmp_line(const struct qmp *q)
{
	const char	*nl;

	if ((nl = memchr(q->b, '\n', q->n)) == NULL)
		return (-1);
	return (nl - q->b);
}

void
qmp_drop(struct qmp *q, size_t len)
{
	memmove(q->b, q->b + len + 1, q->n - len - 1);
	q->n -= len + 1;
}

ssize_t
qmp_read(struct qmp *q)
{
	ssize_t	r;

	if (q->n == sizeof(q->b))
		return (0);
	if ((r = read(q->fd, q->b + q->n, sizeof(q->b) - q->n)) > 0)
		q->n += (size_t)r;
	return (r);
}

long long
qmp_deadline(int ms)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + ms);
}

int
qmp_left(long long end)
{
	long long	left = end - qmp_deadline(0);

	return (left > 0 ? (int)left : 0);
}

enum qmp_kind
qmp_next(struct qmp *q, long long end, char *desc, size_t cap)
{
	struct pollfd	pfd = { q->fd, POLLIN, 0 };
	enum qmp_kind	k;
	ssize_t		len;

	/*
	 * The clock before each line: a flood keeps a line in b and the
	 * socket readable, so neither the buffer nor poll ever waits.
	 */
	for (;;) {
		if (qmp_left(end) == 0)
			return (QMP_BAD);
		if ((len = qmp_line(q)) >= 0) {
			k = qmp_msg(q->b, (size_t)len, desc, cap);
			qmp_drop(q, (size_t)len);
			return (k);
		}
		if (poll(&pfd, 1, qmp_left(end)) <= 0 || qmp_read(q) <= 0)
			return (QMP_BAD);
	}
}

int
qmp_exec(struct qmp *q, const char *cmd)
{
	enum qmp_kind	k;
	long long	end = qmp_deadline(VM_QMP_REPLY_MS);
	char		line[128], desc[256];
	int		n;

	n = snprintf(line, sizeof(line), "{\"execute\":\"%s\"}\n", cmd);
	/*
	 * A qemu that is gone (it quit, or it died) is a -1 for the caller,
	 * not a SIGPIPE that kills swmtool unsaid: MSG_NOSIGNAL, the QMP
	 * socket a stream socket.
	 */
	if (send(q->fd, line, (size_t)n, MSG_NOSIGNAL) != n)
		return (-1);
	while ((k = qmp_next(q, end, desc, sizeof(desc))) == QMP_EVENT)
		;
	if (k == QMP_ERROR)
		warnx("qmp %s: %s", cmd, desc);
	return (k == QMP_RETURN ? 0 : -1);
}
