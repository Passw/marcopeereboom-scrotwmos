/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
 * job_record.c -- the job record's writer and reader (job_record.h).
 */

#include "lib/libsession/job_record.h"

#include <sys/stat.h>
#include <sys/uio.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* An entry's hash: the one before, its line up to the hash, its data. */
static void
jrec_hash(const uint8_t prev[SHA256_LEN], const char *line, size_t n,
    const void *data, size_t len, uint8_t out[SHA256_LEN])
{
	struct sha256_ctx	c;

	sha256_init(&c);
	sha256_update(&c, prev, SHA256_LEN);
	sha256_update(&c, line, n);
	sha256_update(&c, data, len);
	sha256_final(&c, out);
}

int
jrec_kind_bytes(const char *kind)
{
	return (strcmp(kind, JREC_WORDS) == 0 ||
	    strcmp(kind, JREC_STDIN) == 0 || strcmp(kind, JREC_STDOUT) == 0 ||
	    strcmp(kind, JREC_STDERR) == 0 || strcmp(kind, JREC_FILES) == 0);
}

/* jrec_vputf's, for the open entry. */
static int
jrec_putf(struct jrec *r, uint64_t job, const char *kind, const char *fmt,
    ...) __attribute__((__format__(__printf__, 4, 5)));
static int
jrec_putf(struct jrec *r, uint64_t job, const char *kind, const char *fmt,
    ...)
{
	va_list	ap;
	int	rv;

	va_start(ap, fmt);
	rv = jrec_vputf(r, job, kind, fmt, ap);
	va_end(ap);
	return (rv);
}

int
jrec_open(struct jrec *r, const char *path, const char *what)
{
	struct stat	st;
	off_t		end;
	char		c;
	int		e;

	memset(r, 0, sizeof(*r));
	r->seq = 1;
	/* Nonblocking: a FIFO there never holds the open. */
	if ((r->fd = open(path, O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC |
	    O_NOFOLLOW | O_NONBLOCK, 0600)) < 0)
		return (-1);
	if (fstat(r->fd, &st) != 0)
		e = errno;
	else if (!S_ISREG(st.st_mode))
		e = EINVAL;
	else if (st.st_uid != geteuid())
		e = EPERM;
	else
		e = 0;
	if (e != 0) {
		(void)close(r->fd);
		r->fd = -1;
		errno = e;
		return (-1);
	}
	/* After an entry a write cut short, a line of its own. */
	if ((end = lseek(r->fd, 0, SEEK_END)) < 0 ||
	    (end > 0 && (pread(r->fd, &c, 1, end - 1) != 1 ||
	    (c != '\n' && write(r->fd, "\n", 1) != 1)))) {
		e = errno;
		(void)close(r->fd);
		r->fd = -1;
		errno = e;
		return (-1);
	}
	if (end > 0 && c != '\n')
		end++;
	r->run = end;
	return (jrec_putf(r, 0, JREC_OPEN, "at %lld pid %d %s",
	    (long long)end, (int)getpid(), what));
}

int
jrec_put(struct jrec *r, uint64_t job, const char *kind, const void *data,
    size_t len)
{
	struct timespec	 ts;
	struct iovec	 iov[3];
	uint8_t		 h[SHA256_LEN];
	char		 line[JREC_LINE_MAX];
	int		 n, i;
	ssize_t		 w;

	if (r->fd < 0 || strlen(kind) >= JREC_KIND_MAX)
		return (-1);
	(void)clock_gettime(CLOCK_REALTIME, &ts);
	n = snprintf(line, sizeof(line), "%llu %lld.%09ld %llu %s %zu",
	    (unsigned long long)r->seq, (long long)ts.tv_sec, ts.tv_nsec,
	    (unsigned long long)job, kind, len);
	if (n < 0 || (size_t)n + 1 + SHA256_HEX >= sizeof(line))
		return (-1);
	jrec_hash(r->prev, line, (size_t)n, data, len, h);
	line[n] = ' ';
	sha256_tohex(h, line + n + 1);
	line[n + SHA256_HEX] = '\n';
	iov[0].iov_base = line;
	iov[0].iov_len = (size_t)n + SHA256_HEX + 1;
	iov[1].iov_base = (void *)(uintptr_t)data;
	iov[1].iov_len = len;
	iov[2].iov_base = (void *)(uintptr_t)"\n";
	iov[2].iov_len = 1;
	/* Whole, or the record is broken: nothing more goes in it. */
	for (i = 0; i < 3; ) {
		if ((w = writev(r->fd, iov + i, 3 - i)) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (; i < 3 && (size_t)w >= iov[i].iov_len; i++)
			w -= (ssize_t)iov[i].iov_len;
		if (i < 3) {
			iov[i].iov_base = (char *)iov[i].iov_base + w;
			iov[i].iov_len -= (size_t)w;
		}
	}
	if (i < 3) {
		(void)close(r->fd);
		r->fd = -1;
		return (-1);
	}
	memcpy(r->prev, h, sizeof(r->prev));
	r->seq++;
	return (0);
}

int
jrec_vputf(struct jrec *r, uint64_t job, const char *kind, const char *fmt,
    va_list ap)
{
	char	*s;
	int	 n, rv;

	if ((n = vasprintf(&s, fmt, ap)) < 0) {
		(void)close(r->fd);
		r->fd = -1;
		return (-1);
	}
	rv = jrec_put(r, job, kind, s, (size_t)n);
	free(s);
	return (rv);
}

/* A decimal field of s up to its space; its end in *end; 0, or -1. */
static int
jrec_num(const char *s, char sep, uint64_t *v, const char **end)
{
	uint64_t	n = 0;
	const char	*p;

	for (p = s; *p >= '0' && *p <= '9'; p++) {
		if (n > (UINT64_MAX - 9) / 10)
			return (-1);
		n = n * 10 + (uint64_t)(*p - '0');
	}
	if (p == s || *p != sep)
		return (-1);
	*v = n;
	*end = p + 1;
	return (0);
}

/*
 * A header line parsed into e (its time, seq, job, kind and len): the
 * place of its hash in line, or 0 when it is not one.
 */
static size_t
jrec_header(const char *line, struct jrec_entry *e)
{
	const char	*p, *k;
	uint64_t	 sec, nsec, len;
	size_t		 n, hpos;

	n = strlen(line);
	if (n < SHA256_HEX + 1 || line[n - 1] != '\n')
		return (0);
	hpos = n - SHA256_HEX;		/* the hash, after its space */
	if (line[hpos - 1] != ' ')
		return (0);
	memset(e, 0, sizeof(*e));
	if (jrec_num(line, ' ', &e->seq, &p) != 0 ||
	    jrec_num(p, '.', &sec, &p) != 0 ||
	    jrec_num(p, ' ', &nsec, &p) != 0 || nsec > 999999999 ||
	    jrec_num(p, ' ', &e->job, &p) != 0)
		return (0);
	for (k = p; *p >= 'a' && *p <= 'z'; p++)
		;
	if (*p != ' ' || p == k || (size_t)(p - k) >= JREC_KIND_MAX)
		return (0);
	memcpy(e->kind, k, (size_t)(p - k));
	if (jrec_num(p + 1, ' ', &len, &p) != 0 || p != line + hpos ||
	    len > SIZE_MAX - 2)
		return (0);
	e->when.tv_sec = (time_t)sec;
	e->when.tv_nsec = (long)nsec;
	e->len = (size_t)len;
	return (hpos);
}

/* The next header line into r->line, or the one jrec_skip held. */
static int
jrec_line(struct jrec_reader *r)
{
	if (r->held) {
		r->held = 0;
		return (1);
	}
	r->line_off = ftello(r->fp);
	if (fgets(r->line, sizeof(r->line), r->fp) == NULL)
		return (ferror(r->fp) ? -1 : 0);
	return (1);
}

int
jrec_read(struct jrec_reader *r, struct jrec_entry *e)
{
	uint8_t		 h[SHA256_LEN];
	char		 hex[SHA256_HEX];
	const char	*p;
	uint64_t	 at;
	size_t		 hpos;
	uint8_t		*b;
	int		 rv;

	if ((rv = jrec_line(r)) != 1)
		return (rv);
	if ((hpos = jrec_header(r->line, e)) == 0)
		return (-1);
	e->off = r->line_off;
	if (r->bufsz < e->len + 1) {
		if ((b = realloc(r->buf, e->len + 1)) == NULL)
			return (-1);
		r->buf = b;
		r->bufsz = e->len + 1;
	}
	if (fread(r->buf, 1, e->len, r->fp) != e->len || fgetc(r->fp) != '\n')
		return (-1);
	r->buf[e->len] = '\0';
	e->data = r->buf;

	/* A run starts at an open, seq 1, at its offset, its chain from 0. */
	if (strcmp(e->kind, JREC_OPEN) == 0) {
		if (e->seq != 1 || e->job != 0 ||
		    strncmp((char *)e->data, "at ", 3) != 0 ||
		    jrec_num((char *)e->data + 3, ' ', &at, &p) != 0 ||
		    (off_t)at != e->off)
			return (-2);
		memset(r->prev, 0, sizeof(r->prev));
	} else if (r->seq == 0 || e->seq != r->seq + 1)
		return (-2);
	jrec_hash(r->prev, r->line, hpos - 1, e->data, e->len, h);
	sha256_tohex(h, hex);
	if (memcmp(hex, r->line + hpos, SHA256_HEX - 1) != 0)
		return (-2);
	memcpy(r->prev, h, sizeof(r->prev));
	r->seq = e->seq;
	return (1);
}

ssize_t
jrec_head(const char *buf, size_t n, struct jrec_entry *e)
{
	char	 line[JREC_LINE_MAX];
	char	*nl;
	size_t	 len;

	if ((nl = memchr(buf, '\n', n)) == NULL ||
	    (len = (size_t)(nl - buf) + 1) >= sizeof(line))
		return (-1);
	memcpy(line, buf, len);
	line[len] = '\0';
	return (jrec_header(line, e) == 0 ? -1 : (ssize_t)len);
}

int
jrec_skip(struct jrec_reader *r)
{
	struct jrec_entry	e;

	r->held = 0;
	r->seq = 0;
	for (;;) {
		r->line_off = ftello(r->fp);
		if (fgets(r->line, sizeof(r->line), r->fp) == NULL)
			return (0);
		if (jrec_header(r->line, &e) != 0 && e.seq == 1 &&
		    e.job == 0 && strcmp(e.kind, JREC_OPEN) == 0) {
			r->held = 1;
			return (1);
		}
	}
}

void
jrec_reader_free(struct jrec_reader *r)
{
	free(r->buf);
	r->buf = NULL;
	r->bufsz = 0;
}
