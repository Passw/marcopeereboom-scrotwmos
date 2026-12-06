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

#ifndef _JOB_RECORD_H_
#define _JOB_RECORD_H_

/*
 * The job record (scrotwmctl(1)): every byte that goes into a job and
 * comes out of it, and who asked for it, appended to one file and never
 * rewritten.  The compositor opens it as root, before it drops its
 * rights (swm-wl -j), and keeps the descriptor: a program of the
 * compositor's uid can neither write the file nor take the descriptor
 * (the compositor is not dumpable).
 *
 * An entry is a header line, its data, and a newline:
 *
 *	<seq> <sec>.<nsec> <job> <kind> <len> <hash>\n<len bytes>\n
 *
 * seq counts from 1 in each run of the compositor, whose first entry is
 * an "open", "at <offset> pid <pid> <what>", offset the byte its line
 * starts at; the time is the wall clock's; job is 0 for an entry of no
 * job; kind is one of JREC_*; hash is the SHA-256, in hex, of the hash
 * before it (32 zero bytes before an open), the header line up to the
 * space before the hash, and the data.  So an entry changed, removed or
 * put in breaks each hash after it in its run, and a run removed or put
 * in moves the offset of each open after it.  The end cut off is not
 * seen: only a copy kept elsewhere shows that.  A run starts on a line
 * of its own, after whatever a write cut short.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>

#include "lib/libdigest/sha256.h"

#define JREC_OPEN	"open"		/* the compositor's run starts */
#define JREC_CLIENT	"client"	/* a client connects */
#define JREC_APPROVE	"approve"	/* a client approved, and by whom */
#define JREC_REFUSE	"refuse"	/* a client refused, and by whom */
#define JREC_REVOKE	"revoke"	/* a client's approval revoked, by whom */
#define JREC_DROP	"drop"		/* a client gone, and why */
#define JREC_JOB	"job"		/* a job: its client, session, argc */
#define JREC_WORDS	"words"		/* its words, each NUL-terminated */
#define JREC_STDIN	"stdin"		/* its stdin; len 0 its end */
#define JREC_STDOUT	"stdout"
#define JREC_STDERR	"stderr"
#define JREC_STOP	"stop"		/* a stop, and who asked */
#define JREC_EXIT	"exit"		/* its end: status and flags */
#define JREC_FILES	"files"		/* its shape's start's writes, tar */
#define JREC_READ	"read"		/* a client read the record back */
#define JREC_HERE	"here"		/* an open's file opened in its
					 * session after all, by the key */
#define JREC_PACED	"paced"		/* opens of a session past its pace,
					 * not each recorded: their count */
#define JREC_KIND_MAX	8		/* the longest, and its NUL */
/* A header line's longest: seq, time, job, kind, len, hash, spaces. */
#define JREC_LINE_MAX	(20 + 1 + 20 + 1 + 9 + 1 + 20 + 1 + JREC_KIND_MAX + \
			    20 + 1 + SHA256_HEX + 1)

/* Whether kind's data is a job's bytes (words, stdin, out, err, files). */
int	jrec_kind_bytes(const char *kind);

/* The writer: its file, the run's next seq, the last entry's hash. */
struct jrec {
	int		fd;
	uint64_t	seq;
	uint8_t		prev[SHA256_LEN];
	off_t		run;		/* where this run's open starts */
};

/*
 * jrec_open opens path for appending: a regular file of this euid's,
 * made 0600 when it is not there, never through a symlink.  It writes
 * the run's open entry, on a line of its own; 0, or -1 with errno.
 * jrec_put appends one entry of len bytes of data to job (0: none) of
 * kind; 0, or -1 when it was not written whole: the record is broken,
 * nothing more goes in it, and the caller must stop what it records.
 * jrec_vputf appends an entry of a formatted line.
 */
int	jrec_open(struct jrec *, const char *path, const char *what);
int	jrec_put(struct jrec *, uint64_t job, const char *kind,
	    const void *data, size_t len);
int	jrec_vputf(struct jrec *, uint64_t job, const char *kind,
	    const char *fmt, va_list) __attribute__((__format__(__printf__,
	    4, 0)));

/* An entry read back; data is the reader's, len bytes and a NUL. */
struct jrec_entry {
	off_t		off;		/* where its line starts */
	uint64_t	seq;
	struct timespec	when;
	uint64_t	job;
	char		kind[JREC_KIND_MAX];
	size_t		len;
	uint8_t		*data;
};

/*
 * The reader: its file, the run's last hash, and a run's open line that
 * jrec_skip found, read next.
 */
struct jrec_reader {
	FILE		*fp;
	uint64_t	seq;
	uint8_t		prev[SHA256_LEN];
	uint8_t		*buf;
	size_t		bufsz;
	char		line[JREC_LINE_MAX];
	off_t		line_off;
	int		held;
};

/*
 * jrec_read reads the next entry of r into e, its hash checked against
 * the chain: 1 an entry, 0 the file's end, -1 a malformed entry, -2 an
 * entry whose hash, seq or open's offset the chain does not give.  After
 * -1 or -2, jrec_skip goes on to the next run's open: 1, then jrec_read
 * reads it, or 0 none.  e's data is valid to the next call;
 * jrec_reader_free frees it.
 */
int	jrec_read(struct jrec_reader *r, struct jrec_entry *e);
/*
 * The header line at the start of buf's n bytes parsed into e (not its
 * data): the line's length, its newline in, or -1 when buf holds no
 * whole header line.  For a reader of its own, at its own offsets.
 */
ssize_t	jrec_head(const char *buf, size_t n, struct jrec_entry *e);
int	jrec_skip(struct jrec_reader *r);
void	jrec_reader_free(struct jrec_reader *r);

#endif /* _JOB_RECORD_H_ */
