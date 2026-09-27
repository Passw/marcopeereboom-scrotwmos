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

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timex.h>

#include <linux/openat2.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libsession/net_time.h"

void
net_time_init(struct net_time *t)
{
	memset(t, 0, sizeof(*t));
}

void
net_time_judged(struct net_time *t, int64_t real0, int64_t boot0)
{
	t->judged = 1;
	t->real0 = real0;
	t->boot0 = boot0;
}

int64_t
net_time_floor_sec(const struct net_time *t, int64_t boot_ns)
{
	if (!t->judged || t->back || boot_ns < t->boot0)
		return (-1);
	return (t->real0 + (boot_ns - t->boot0) / NET_TIME_NS);
}

void
net_time_ready(struct net_time *t, int64_t boot_ns)
{
	if (t->ready)
		return;
	t->ready = 1;
	t->ready_ns = boot_ns;
}

static int64_t
mag(int64_t d)
{
	/* INT64_MIN has no magnitude: past every bound here. */
	return (d == INT64_MIN ? INT64_MAX : d < 0 ? -d : d);
}

static const char *
judge_offset(struct net_time *t, int64_t d, int64_t boot_ns)
{
	int64_t	since;

	since = boot_ns - (t->offsets ? t->last_ns : 0);
	if (since < 0)
		return ("before the last one");
	if (t->offsets && since < NET_TIME_INTERVAL)
		return ("sooner than 32 s after the last one");
	if (mag(d) > NET_TIME_OFFSET_MAX)
		return ("more than 128 ms");
	if (mag(d) > since / NET_TIME_PPM_DIV)
		return ("more than 500 ppm of the time since the last one");
	t->offsets++;
	t->last_ns = boot_ns;
	t->closed = 1;
	return (NULL);
}

static const char *
judge_step(struct net_time *t, int64_t d, int64_t boot_ns)
{
	int	closed = t->closed;

	t->closed = 1;
	if (closed)
		return ("the step window is closed");
	if (!t->ready)
		return ("before the net VM was ready");
	if (boot_ns - t->ready_ns > NET_TIME_WINDOW)
		return ("more than 60 s after the net VM was ready");
	if (mag(d) <= NET_TIME_STEP_MIN)
		return ("180 s or less: the PLL's");
	if (mag(d) > NET_TIME_STEP_MAX)
		return ("more than a year");
	if (d < 0)
		t->back = 1;
	return (NULL);
}

const char *
net_time_judge(struct net_time *t, uint64_t op, int64_t d, int64_t boot_ns)
{
	if (!t->judged)
		return ("before the floor was judged");
	switch (op) {
	case NET_TIME_OFFSET:
		return (judge_offset(t, d, boot_ns));
	case NET_TIME_STEP:
		return (judge_step(t, d, boot_ns));
	default:
		return ("not a time record");
	}
}

void
net_time_offset_tx(struct timex *tx, int64_t d)
{
	memset(tx, 0, sizeof(*tx));
	tx->modes = ADJ_OFFSET | ADJ_NANO | ADJ_STATUS | ADJ_TIMECONST;
	tx->offset = (long)d;
	tx->status = STA_PLL | STA_UNSYNC;
	tx->constant = NET_TIME_TC;
}

void
net_time_step_tx(struct timex *tx, int64_t d)
{
	int64_t	sec, ns;

	memset(tx, 0, sizeof(*tx));
	tx->modes = ADJ_SETOFFSET | ADJ_NANO;
	sec = d / NET_TIME_NS;
	ns = d % NET_TIME_NS;
	if (ns < 0) {
		sec--;
		ns += NET_TIME_NS;
	}
	tx->time.tv_sec = (time_t)sec;
	tx->time.tv_usec = (long)ns;	/* ns under ADJ_NANO */
}

const char *
net_time_take(struct net_time *t, uint64_t op, int64_t d, int64_t boot_ns,
    int pid1, int (*adj)(clockid_t, struct timex *), int *rc)
{
	struct timex	tx;
	const char	*why;

	*rc = -1;
	if ((why = net_time_judge(t, op, d, boot_ns)) != NULL)
		return (why);
	*rc = 0;
	if (!pid1)
		return (NULL);
	if (op == NET_TIME_STEP)
		net_time_step_tx(&tx, d);
	else
		net_time_offset_tx(&tx, d);
	*rc = adj(CLOCK_REALTIME, &tx);
	return (NULL);
}

int
net_time_say(struct net_time_say *s, int64_t now_ns)
{
	int	n;

	s->held++;
	if (s->said && now_ns - s->said_ns < NET_TIME_NS)
		return (0);
	n = s->held;
	s->said = 1;
	s->said_ns = now_ns;
	s->held = 0;
	return (n);
}

int64_t
net_time_floor_step(int64_t now, int have, int64_t floor)
{
	if (!have || floor < NET_TIME_FLOOR_MIN)
		floor = NET_TIME_FLOOR_MIN;
	return (now < floor ? floor : -1);
}

int
net_time_floor_parse(const char *buf, size_t n, int64_t *sec)
{
	int64_t	v = 0;
	size_t	i;

	if (n > 0 && buf[n - 1] == '\n')
		n--;
	if (n == 0 || n > 10)	/* the floor has ten digits: no zero ahead */
		return (-1);
	for (i = 0; i < n; i++) {
		if (buf[i] < '0' || buf[i] > '9')
			return (-1);
		v = v * 10 + (buf[i] - '0');
		if (v > NET_TIME_FLOOR_MAX)
			return (-1);
	}
	if (v < NET_TIME_FLOOR_MIN)
		return (-1);
	*sec = v;
	return (0);
}

static int
beneath(int dir, const char *path, uint64_t flags, uint64_t mode)
{
	struct open_how	how;

	memset(&how, 0, sizeof(how));
	how.flags = flags | O_CLOEXEC | O_NOFOLLOW;
	how.mode = mode;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
	return ((int)syscall(SYS_openat2, dir, path, &how, sizeof(how)));
}

/* The floor's directory: root's, 0700, a directory. */
static int
floor_dir(int dir, int make, const char **why)
{
	struct stat	st;
	int		fd;

	if (make && mkdirat(dir, NET_TIME_FLOOR_DIR, 0700) != 0 &&
	    errno != EEXIST) {
		*why = "its directory could not be made";
		return (-1);
	}
	if ((fd = beneath(dir, NET_TIME_FLOOR_DIR, O_RDONLY | O_DIRECTORY,
	    0)) == -1) {
		*why = errno == ENOENT ? "none" : "its directory would not open";
		return (-1);
	}
	if (fstat(fd, &st) != 0 || st.st_uid != geteuid() ||
	    (st.st_mode & 07777) != 0700) {
		*why = "its directory is not ours, 0700";
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
net_time_floor_read(int dir, int64_t *sec, const char **why)
{
	struct stat	st;
	char		buf[32];
	ssize_t		n;
	int		d, fd;

	if ((d = floor_dir(dir, 0, why)) == -1)
		return (-1);
	fd = beneath(d, NET_TIME_FLOOR_FILE, O_RDONLY | O_NONBLOCK, 0);
	(void)close(d);
	if (fd == -1) {
		*why = errno == ENOENT ? "none" : "it would not open";
		return (-1);
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != geteuid() || (st.st_mode & 07777) != 0600) {
		*why = "not a regular file of ours, 0600";
		(void)close(fd);
		return (-1);
	}
	n = read(fd, buf, sizeof(buf));
	(void)close(fd);
	if (n < 0 || (size_t)n == sizeof(buf) ||
	    net_time_floor_parse(buf, (size_t)n, sec) != 0) {
		*why = "not a floor";
		return (-1);
	}
	return (0);
}

int
net_time_floor_write(int dir, int64_t sec, const char **why)
{
	char	buf[32];
	int	d, fd, len, rc = -1;

	if (sec < NET_TIME_FLOOR_MIN || sec > NET_TIME_FLOOR_MAX) {
		*why = "out of the floor's bounds";
		return (-1);
	}
	if ((d = floor_dir(dir, 1, why)) == -1)
		return (-1);
	len = snprintf(buf, sizeof(buf), "%" PRId64 "\n", sec);
	(void)unlinkat(d, NET_TIME_FLOOR_TMP, 0);
	if ((fd = beneath(d, NET_TIME_FLOOR_TMP, O_WRONLY | O_CREAT | O_EXCL,
	    0600)) == -1) {
		*why = "its new file could not be made";
		goto out;
	}
	if (fchmod(fd, 0600) != 0 || write(fd, buf, (size_t)len) != len ||
	    fsync(fd) != 0) {
		*why = "its new file could not be written";
		(void)close(fd);
		(void)unlinkat(d, NET_TIME_FLOOR_TMP, 0);
		goto out;
	}
	(void)close(fd);
	if (renameat(d, NET_TIME_FLOOR_TMP, d, NET_TIME_FLOOR_FILE) != 0) {
		*why = "its new file could not be renamed";
		(void)unlinkat(d, NET_TIME_FLOOR_TMP, 0);
		goto out;
	}
	if (fsync(d) != 0) {
		*why = "its directory could not be synced";
		goto out;
	}
	rc = 0;
out:
	(void)close(d);
	return (rc);
}
