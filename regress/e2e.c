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

#define _GNU_SOURCE	/* setns, unshare, setresuid, close_range, O_PATH */

#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"

#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <linux/capability.h>
#include <linux/ethtool.h>
#include <linux/if_link.h>
#include <linux/inet_diag.h>	/* INET_DIAG_NOCOOKIE */
#include <linux/dm-ioctl.h>
#include <linux/loop.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/sockios.h>
#include <linux/unix_diag.h>
#include <linux/veth.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/tcp.h>
#include <netinet/udp.h>

#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <regex.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "e2e.h"

#define E2E_LOG_MAX	(256L * 1024 * 1024)	/* a runaway guest's cap */
#define E2E_RE_CACHE	64

volatile sig_atomic_t	e2e_stop_flag;

long long
e2e_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void
e2e_sleep(int ms)
{
	struct timespec	ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000;
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR && !e2e_stop_flag)
		;
}

static void
on_stop(int sig)
{
	e2e_stop_flag = sig;
}

void
e2e_signals(void)
{
	struct sigaction	sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_stop;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGHUP, &sa, NULL);
	sa.sa_handler = SIG_IGN;
	(void)sigaction(SIGPIPE, &sa, NULL);
}

/*
 * Regexes, compiled once each: a suite polls the same few patterns ten
 * times a second.  A pattern that does not compile is the suite's bug,
 * never a row's result.
 */
static struct {
	char	*pat;
	regex_t	 re;
}	re_cache[E2E_RE_CACHE];
static int	re_n;

static regex_t *
re_get(const char *pat)
{
	char	err[256];
	int	i, rv;

	for (i = 0; i < re_n; i++)
		if (strcmp(re_cache[i].pat, pat) == 0)
			return (&re_cache[i].re);
	if (re_n == E2E_RE_CACHE) {
		for (i = 0; i < re_n; i++) {
			regfree(&re_cache[i].re);
			free(re_cache[i].pat);
		}
		re_n = 0;
	}
	if ((rv = regcomp(&re_cache[re_n].re, pat,
	    REG_EXTENDED | REG_NOSUB)) != 0) {
		(void)regerror(rv, &re_cache[re_n].re, err, sizeof(err));
		fprintf(stderr, "e2e: the pattern '%s': %s\n", pat, err);
		abort();
	}
	if ((re_cache[re_n].pat = strdup(pat)) == NULL)
		abort();
	return (&re_cache[re_n++].re);
}

int
e2e_match(const char *pat, const char *line)
{
	return (regexec(re_get(pat), line, 0, NULL, 0) == 0);
}

int
e2e_log_open(struct e2e_log *l, const char *path)
{
	memset(l, 0, sizeof(*l));
	if (strlen(path) >= sizeof(l->path)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	(void)strlcpy(l->path, path, sizeof(l->path));
	return (0);
}

void
e2e_log_close(struct e2e_log *l)
{
	free(l->buf);
	memset(l, 0, sizeof(*l));
}

/*
 * A log that cannot be read on is the run's end, never an empty or a
 * frozen view: a count of 0 from it would pass a negative row.
 */
static void log_fatal(struct e2e_log *, const char *)
    __attribute__((noreturn));

static void
log_fatal(struct e2e_log *l, const char *why)
{
	fprintf(stderr, "e2e: the log %s: %s\n", l->path, why);
	printf("FAIL: the log %s: %s\n", l->path, why);
	fflush(stdout);
	abort();
}

/*
 * What was appended since the last read.  Bytes past the last newline
 * are kept but not yet a line: a line half written ("swmbulk 83") is
 * never matched.  No file yet is an empty log; one replaced, or cut
 * short, under the reader is fatal.
 */
int
e2e_log_poll(struct e2e_log *l)
{
	char		chunk[65536];
	struct stat	st;
	ssize_t		n;
	size_t		i, nl;
	int		fd;

	if ((fd = open(l->path, O_RDONLY | O_CLOEXEC)) == -1) {
		if (errno == ENOENT && l->read == 0)
			return (0);
		log_fatal(l, strerror(errno));
	}
	if (fstat(fd, &st) != 0)
		log_fatal(l, strerror(errno));
	if (l->ino == 0) {
		l->dev = st.st_dev;
		l->ino = st.st_ino;
	} else if (l->dev != st.st_dev || l->ino != st.st_ino)
		log_fatal(l, "replaced under the reader");
	if ((size_t)st.st_size < l->read)
		log_fatal(l, "cut short under the reader");
	for (;;) {
		n = pread(fd, chunk, sizeof(chunk), (off_t)l->read);
		if (n == -1 && errno == EINTR)
			continue;
		if (n == -1)
			log_fatal(l, strerror(errno));
		if (n == 0)
			break;
		if (l->read + (size_t)n > (size_t)E2E_LOG_MAX)
			log_fatal(l, "past its cap");
		if (l->read + (size_t)n + 1 > l->cap) {
			size_t	 c = l->cap ? l->cap : 65536;
			char	*b;

			while (c < l->read + (size_t)n + 1)
				c *= 2;
			if ((b = realloc(l->buf, c)) == NULL)
				log_fatal(l, "out of memory");
			l->buf = b;
			l->cap = c;
		}
		for (i = 0; i < (size_t)n; i++)
			if (chunk[i] == '\0')
				chunk[i] = 0x01;
		memcpy(l->buf + l->read, chunk, (size_t)n);
		l->read += (size_t)n;
	}
	(void)close(fd);
	for (nl = l->read; nl > l->len; nl--)
		if (l->buf[nl - 1] == '\n')
			break;
	l->len = nl;
	return (0);
}

size_t
e2e_log_end(struct e2e_log *l)
{
	(void)e2e_log_poll(l);
	return (l->len);
}

/*
 * Each complete line from since on, NUL-ended in place for regexec and
 * restored: fn's answer nonzero stops the walk, and is returned.
 */
static long
log_walk(struct e2e_log *l, const char *pat, size_t since,
    int (*fn)(void *, size_t), void *arg)
{
	regex_t	*re = re_get(pat);
	size_t	 at, end;
	int	 hit, rv;

	(void)e2e_log_poll(l);
	if (since > l->len)
		return (0);
	/* An offset in a line starts at the next one. */
	at = since;
	if (at > 0 && l->buf[at - 1] != '\n') {
		while (at < l->len && l->buf[at] != '\n')
			at++;
		at++;
	}
	for (; at < l->len; at = end + 1) {
		end = at;
		while (l->buf[end] != '\n')
			end++;
		l->buf[end] = '\0';
		hit = regexec(re, l->buf + at, 0, NULL, 0) == 0;
		l->buf[end] = '\n';
		if (hit && (rv = fn(arg, at)) != 0)
			return (rv);
	}
	return (0);
}

static int
count_fn(void *arg, size_t at)
{
	(*(int *)arg)++;
	return (0);
}

int
e2e_log_count(struct e2e_log *l, const char *pat, size_t since)
{
	int	n = 0;

	(void)log_walk(l, pat, since, count_fn, &n);
	return (n);
}

static int
first_fn(void *arg, size_t at)
{
	*(long *)arg = (long)at;
	return (1);
}

long
e2e_log_find(struct e2e_log *l, const char *pat, size_t since)
{
	long	at = -1;

	(void)log_walk(l, pat, since, first_fn, &at);
	return (at);
}

static int
last_fn(void *arg, size_t at)
{
	*(long *)arg = (long)at;
	return (0);
}

void
e2e_log_line(struct e2e_log *l, long at, char *buf, size_t len)
{
	size_t	n = 0;

	if (len == 0)
		return;
	if (at >= 0 && (size_t)at < l->len)
		while ((size_t)at + n < l->len && l->buf[at + n] != '\n' &&
		    n + 1 < len) {
			buf[n] = l->buf[at + n];
			n++;
		}
	buf[n] = '\0';
}

int
e2e_log_last(struct e2e_log *l, const char *pat, size_t since, char *buf,
    size_t len)
{
	long	at = -1;

	(void)log_walk(l, pat, since, last_fn, &at);
	e2e_log_line(l, at, buf, len);
	return (at == -1 ? -1 : 0);
}

long
e2e_log_wait(struct e2e_log *l, const char *pat, size_t since, int ms)
{
	long long	deadline = e2e_ms() + ms;
	long		at;

	for (;;) {
		if ((at = e2e_log_find(l, pat, since)) != -1)
			return (at);
		if (e2e_stop_flag || e2e_ms() >= deadline)
			return (-1);
		e2e_sleep(100);
	}
}

struct show {
	long	at[64];
	int	n;
	int	max;
};

static int
show_fn(void *arg, size_t at)
{
	struct show	*s = arg;

	if (s->n == s->max) {
		memmove(s->at, s->at + 1,
		    sizeof(s->at[0]) * (size_t)(s->max - 1));
		s->n--;
	}
	s->at[s->n++] = (long)at;
	return (0);
}

void
e2e_log_show(struct e2e_log *l, const char *pat, size_t since, int max)
{
	struct show	s;
	char		line[512];
	int		i;

	memset(&s, 0, sizeof(s));
	s.max = max < 1 ? 1 : max > 64 ? 64 : max;
	(void)log_walk(l, pat, since, show_fn, &s);
	for (i = 0; i < s.n; i++) {
		e2e_log_line(l, s.at[i], line, sizeof(line));
		printf("    @%ld %s\n", s.at[i], line);
	}
	fflush(stdout);
}

/* /proc/pid/<name> into buf, NUL-ended: its length, or -1. */
static ssize_t
proc_read(pid_t pid, const char *name, char *buf, size_t len)
{
	char	path[64];
	ssize_t	n, got = 0;
	int	fd;

	(void)snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, name);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	while ((size_t)got + 1 < len) {
		n = read(fd, buf + got, len - 1 - (size_t)got);
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += n;
	}
	(void)close(fd);
	buf[got] = '\0';
	return (got);
}

/* A status line's first field after "key:", or -1. */
static int
status_field(pid_t pid, const char *key, char *out, size_t len)
{
	char	 buf[4096], *p, *e;
	size_t	 kl = strlen(key);

	if (proc_read(pid, "status", buf, sizeof(buf)) == -1)
		return (-1);
	for (p = buf; p != NULL && *p != '\0'; p = strchr(p, '\n'),
	    p = p ? p + 1 : NULL) {
		if (strncmp(p, key, kl) != 0 || p[kl] != ':')
			continue;
		p += kl + 1;
		while (*p == ' ' || *p == '\t')
			p++;
		if ((e = strchr(p, '\n')) == NULL)
			e = p + strlen(p);
		if ((size_t)(e - p) >= len)
			return (-1);
		memcpy(out, p, (size_t)(e - p));
		out[e - p] = '\0';
		return (0);
	}
	return (-1);
}

pid_t
e2e_ppid(pid_t pid)
{
	char	v[64];

	if (status_field(pid, "PPid", v, sizeof(v)) == -1)
		return (-1);
	return ((pid_t)strtol(v, NULL, 10));
}

pid_t
e2e_ns_pid(pid_t nspid)
{
	struct dirent	*de;
	DIR		*d;
	char		 v[128], *p, *e;
	pid_t		 pid, found = 0;

	if (nspid <= 0 || (d = opendir("/proc")) == NULL)
		return (0);
	while (found == 0 && (de = readdir(d)) != NULL) {
		pid = (pid_t)strtol(de->d_name, &e, 10);
		if (pid <= 0 || *e != '\0' ||
		    status_field(pid, "NSpid", v, sizeof(v)) == -1)
			continue;
		(void)strtol(v, &p, 10);
		if ((pid_t)strtol(p, &e, 10) == nspid && e != p)
			found = pid;
	}
	(void)closedir(d);
	return (found);
}

int
e2e_comm(pid_t pid, char *buf, size_t len)
{
	ssize_t	n;

	if ((n = proc_read(pid, "comm", buf, len)) <= 0)
		return (-1);
	if (buf[n - 1] == '\n')
		buf[n - 1] = '\0';
	return (0);
}

/* stat's fields past the comm's closing paren: field 3 is [0]. */
static int
stat_fields(pid_t pid, char *buf, size_t len, char **rest)
{
	char	*p;

	if (proc_read(pid, "stat", buf, len) <= 0)
		return (-1);
	if ((p = strrchr(buf, ')')) == NULL || p[1] != ' ')
		return (-1);
	*rest = p + 2;
	return (0);
}

int
e2e_exited(pid_t pid)
{
	char	buf[1024], *r;

	if (pid <= 0 || stat_fields(pid, buf, sizeof(buf), &r) == -1)
		return (1);
	return (r[0] == 'Z' || r[0] == 'X');
}

unsigned long long
e2e_start(pid_t pid)
{
	char	buf[1024], *r;
	int	f;

	if (stat_fields(pid, buf, sizeof(buf), &r) == -1)
		return (0);
	/* r is field 3; starttime is field 22. */
	for (f = 3; f < 22; f++) {
		if ((r = strchr(r, ' ')) == NULL)
			return (0);
		r++;
	}
	return (strtoull(r, NULL, 10));
}

/* argv, its elements NUL-separated: the byte count, or -1. */
static ssize_t
cmdline(pid_t pid, char *buf, size_t len)
{
	return (proc_read(pid, "cmdline", buf, len));
}

int
e2e_argafter(pid_t pid, const char *word, char *out, size_t len)
{
	char	buf[8192];
	ssize_t	n;
	size_t	at;
	int	next = 0;

	if ((n = cmdline(pid, buf, sizeof(buf))) <= 0)
		return (-1);
	for (at = 0; at < (size_t)n; at += strlen(buf + at) + 1) {
		if (next) {
			if (strlcpy(out, buf + at, len) >= len)
				return (-1);
			return (0);
		}
		if (strcmp(buf + at, word) == 0)
			next = 1;
	}
	return (-1);
}

int
e2e_arghas(pid_t pid, const char *word)
{
	char	buf[8192];
	ssize_t	n;
	size_t	at;

	if ((n = cmdline(pid, buf, sizeof(buf))) <= 0)
		return (0);
	for (at = 0; at < (size_t)n; at += strlen(buf + at) + 1)
		if (strcmp(buf + at, word) == 0)
			return (1);
	return (0);
}

int
e2e_ids(pid_t pid, uid_t u[4], gid_t g[4])
{
	char		 v[128];
	unsigned long	 a[4];
	int		 i;

	if (status_field(pid, "Uid", v, sizeof(v)) == -1 ||
	    sscanf(v, "%lu %lu %lu %lu", &a[0], &a[1], &a[2], &a[3]) != 4)
		return (-1);
	for (i = 0; i < 4; i++)
		u[i] = (uid_t)a[i];
	if (status_field(pid, "Gid", v, sizeof(v)) == -1 ||
	    sscanf(v, "%lu %lu %lu %lu", &a[0], &a[1], &a[2], &a[3]) != 4)
		return (-1);
	for (i = 0; i < 4; i++)
		g[i] = (gid_t)a[i];
	return (0);
}

int
e2e_ids_are(pid_t pid, unsigned int id)
{
	uid_t	u[4];
	gid_t	g[4];
	int	i;

	if (e2e_ids(pid, u, g) == -1)
		return (0);
	for (i = 0; i < 4; i++)
		if (u[i] != id || g[i] != id)
			return (0);
	return (1);
}

int
e2e_caps(pid_t pid, uint64_t c[5])
{
	static const char	*key[5] = {
		"CapInh", "CapPrm", "CapEff", "CapBnd", "CapAmb"
	};
	char			 v[64], *e;
	int			 i;

	for (i = 0; i < 5; i++) {
		if (status_field(pid, key[i], v, sizeof(v)) == -1 ||
		    strlen(v) != 16)
			return (-1);
		errno = 0;
		c[i] = strtoull(v, &e, 16);
		if (errno != 0 || *e != '\0')
			return (-1);
	}
	return (0);
}

/* "socket:[N]" into N, or 0. */
static unsigned long
sock_ino(const char *link)
{
	char		*e;
	unsigned long	 v;

	if (strncmp(link, "socket:[", 8) != 0)
		return (0);
	v = strtoul(link + 8, &e, 10);
	return (e[0] == ']' && e[1] == '\0' ? v : 0);
}

unsigned long
e2e_fdino(pid_t pid, int fd)
{
	char	path[64], link[128];
	ssize_t	n;

	(void)snprintf(path, sizeof(path), "/proc/%d/fd/%d", (int)pid, fd);
	if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
		return (0);
	link[n] = '\0';
	return (sock_ino(link));
}

static int
cmp_ul(const void *a, const void *b)
{
	unsigned long	x = *(const unsigned long *)a;
	unsigned long	y = *(const unsigned long *)b;

	return (x < y ? -1 : x > y);
}

static int
cmp_pid(const void *a, const void *b)
{
	pid_t	x = *(const pid_t *)a, y = *(const pid_t *)b;

	return (x < y ? -1 : x > y);
}

/*
 * Each descriptor of the task whose /proc directory is task, by its
 * number, to fn, which says 0 on, 1 found, or -1 refused: 1 when it
 * found, 0, or -1 when the table or a descriptor is refused.  A task
 * gone, or a descriptor closed, during the walk is not refused.
 */
static int
fd_walk(const char *task, int (*fn)(void *, const char *, const char *),
    void *arg)
{
	char		 dir[1024];
	struct dirent	*d;
	DIR		*dp;
	int		 rv = 0;

	(void)snprintf(dir, sizeof(dir), "%s/fd", task);
	if ((dp = opendir(dir)) == NULL)
		return (errno == ENOENT || errno == ESRCH ? 0 : -1);
	while (rv == 0 && (d = readdir(dp)) != NULL)
		if (d->d_name[0] != '.')
			rv = fn(arg, task, d->d_name);
	(void)closedir(dp);
	return (rv);
}

/*
 * The socket inode behind a task's descriptor fd into *ino, 0 for none:
 * 0, or -1 refused (closed during the walk is none).
 */
static int
fd_sock(const char *task, const char *fd, unsigned long *ino)
{
	char	path[1100], link[128];
	ssize_t	n;

	*ino = 0;
	(void)snprintf(path, sizeof(path), "%s/fd/%s", task, fd);
	if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
		return (errno == ENOENT || errno == ESRCH ? 0 : -1);
	link[n] = '\0';
	*ino = sock_ino(link);
	return (0);
}

/*
 * Whether a task's descriptor fd's fdinfo has the line want: 1, 0, or
 * -1 refused (closed during the walk is not).  The file is never
 * reached: fdinfo is the kernel's word on the descriptor.
 */
static int
fd_info(const char *task, const char *fd, const char *want)
{
	char	 path[1100], line[512];
	FILE	*f;
	int	 hit = 0;

	(void)snprintf(path, sizeof(path), "%s/fdinfo/%s", task, fd);
	if ((f = fopen(path, "re")) == NULL)
		return (errno == ENOENT || errno == ESRCH ? 0 : -1);
	while (!hit && fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		hit = strcmp(line, want) == 0;
	}
	if (ferror(f))
		hit = -1;
	(void)fclose(f);
	return (hit);
}

struct inos {
	unsigned long	*v;
	int		 n, max;
};

static int
inos_add(void *arg, const char *task, const char *fd)
{
	struct inos	*s = arg;
	unsigned long	 ino;

	if (fd_sock(task, fd, &ino) != 0)
		return (-1);
	if (ino == 0)
		return (0);
	if (s->n == s->max) {
		errno = EOVERFLOW;
		return (-1);
	}
	s->v[s->n++] = ino;
	return (0);
}

int
e2e_sockets(pid_t pid, unsigned long *v, int max)
{
	struct inos	s = { v, 0, max };
	char		task[64];

	(void)snprintf(task, sizeof(task), "/proc/%d", (int)pid);
	if (fd_walk(task, inos_add, &s) == -1)
		return (-1);
	qsort(v, (size_t)s.n, sizeof(v[0]), cmp_ul);
	return (s.n);
}

/* Whether a directory entry is all digits: a pid, or a tid. */
static int
numeric(const char *s)
{
	if (*s == '\0')
		return (0);
	for (; *s != '\0'; s++)
		if (!isdigit((unsigned char)*s))
			return (0);
	return (1);
}

/* What a holder holds: a socket inode, or else an fdinfo line. */
struct hold {
	unsigned long	 ino;
	const char	*line;
};

static int
hold_fn(void *arg, const char *task, const char *fd)
{
	const struct hold	*h = arg;
	unsigned long		 ino;

	if (h->line != NULL)
		return (fd_info(task, fd, h->line));
	if (fd_sock(task, fd, &ino) != 0)
		return (-1);
	return (ino == h->ino);
}

/*
 * The pids one of whose tasks holds h, sorted, once each: every task's
 * table, not the leader's alone, as a thread that unshared its files
 * holds its own.  The count, or -1 (refused, or more than max).
 */
static int
holders(struct hold *h, pid_t *out, int max)
{
	char		 dir[300], task[600];
	struct dirent	*d, *t;
	DIR		*pp, *tp;
	int		 n = 0, hit, bad = 0;

	if ((pp = opendir("/proc")) == NULL)
		return (-1);
	while (!bad && (d = readdir(pp)) != NULL) {
		if (!numeric(d->d_name))
			continue;
		(void)snprintf(dir, sizeof(dir), "/proc/%s/task", d->d_name);
		if ((tp = opendir(dir)) == NULL) {
			if (errno == ENOENT || errno == ESRCH)
				continue;
			bad = 1;
			break;
		}
		hit = 0;
		while (hit == 0 && (t = readdir(tp)) != NULL) {
			if (!numeric(t->d_name))
				continue;
			(void)snprintf(task, sizeof(task), "%s/%s", dir,
			    t->d_name);
			hit = fd_walk(task, hold_fn, h);
		}
		bad = hit == -1;
		(void)closedir(tp);
		if (hit == 1) {
			if (n == max) {
				errno = EOVERFLOW;
				bad = 1;
				break;
			}
			out[n++] = (pid_t)strtol(d->d_name, NULL, 10);
		}
	}
	(void)closedir(pp);
	if (bad)
		return (-1);
	qsort(out, (size_t)n, sizeof(out[0]), cmp_pid);
	return (n);
}

int
e2e_holders(unsigned long ino, pid_t *out, int max)
{
	struct hold	h = { ino, NULL };

	return (holders(&h, out, max));
}

int
e2e_vfio_holders(const char *bdf, pid_t *out, int max)
{
	char		line[PATH_MAX + 32], dev[PATH_MAX];
	struct hold	h = { 0, line };

	(void)snprintf(line, sizeof(line), "/sys/bus/pci/devices/%s", bdf);
	if (realpath(line, dev) == NULL)
		return (-1);
	(void)snprintf(line, sizeof(line), "vfio-device-syspath: %s", dev);
	return (holders(&h, out, max));
}

int
e2e_ino_holders(const char *path, pid_t *out, int max)
{
	char		line[64];
	struct stat	st;
	struct hold	h = { 0, line };

	if (stat(path, &st) != 0)
		return (-1);
	(void)snprintf(line, sizeof(line), "ino:\t%llu",
	    (unsigned long long)st.st_ino);
	return (holders(&h, out, max));
}

int
e2e_held_by(unsigned long ino, const pid_t *want, int nw)
{
	pid_t	got[64], w[64];
	int	n, i, j, k;

	if (ino == 0 || nw > 64)
		return (0);
	if ((n = e2e_holders(ino, got, 64)) == -1)
		return (0);
	/* The wanted set, sorted, once each. */
	memcpy(w, want, sizeof(w[0]) * (size_t)nw);
	qsort(w, (size_t)nw, sizeof(w[0]), cmp_pid);
	for (i = k = 0; i < nw; i++)
		if (k == 0 || w[k - 1] != w[i])
			w[k++] = w[i];
	if (n != k)
		return (0);
	for (j = 0; j < n; j++)
		if (got[j] != w[j])
			return (0);
	return (1);
}

int
e2e_uid_procs(uid_t uid, pid_t *out, int max)
{
	struct dirent	*d;
	DIR		*pp;
	char		 v[128];
	unsigned long	 a[4];
	pid_t		 pid;
	int		 n = 0;

	if ((pp = opendir("/proc")) == NULL)
		return (-1);
	while ((d = readdir(pp)) != NULL) {
		if (!numeric(d->d_name))
			continue;
		pid = (pid_t)strtol(d->d_name, NULL, 10);
		if (status_field(pid, "Uid", v, sizeof(v)) == -1 ||
		    sscanf(v, "%lu %lu %lu %lu", &a[0], &a[1], &a[2],
		    &a[3]) != 4)
			continue;		/* gone during the walk */
		if ((uid_t)a[1] != uid)
			continue;
		if (n == max) {
			(void)closedir(pp);
			errno = EOVERFLOW;
			return (-1);
		}
		out[n++] = pid;
	}
	(void)closedir(pp);
	qsort(out, (size_t)n, sizeof(out[0]), cmp_pid);
	return (n);
}

/*
 * Every process's parent, from its status: no CONFIG_PROC_CHILDREN
 * needed, and a process gone during the walk is not one.  The pairs
 * into pids and ppids: the count, or -1.
 */
static int
parents(pid_t *pids, pid_t *ppids, int max)
{
	struct dirent	*d;
	DIR		*pp;
	pid_t		 pid, pp_;
	int		 n = 0;

	if ((pp = opendir("/proc")) == NULL)
		return (-1);
	while ((d = readdir(pp)) != NULL) {
		if (!numeric(d->d_name))
			continue;
		pid = (pid_t)strtol(d->d_name, NULL, 10);
		if ((pp_ = e2e_ppid(pid)) == -1)
			continue;
		if (n == max) {
			(void)closedir(pp);
			errno = EOVERFLOW;
			return (-1);
		}
		pids[n] = pid;
		ppids[n++] = pp_;
	}
	(void)closedir(pp);
	return (n);
}

#define E2E_PROCS_MAX	65536

int
e2e_children(pid_t pid, pid_t *out, int max)
{
	static pid_t	pids[E2E_PROCS_MAX], ppids[E2E_PROCS_MAX];
	int		n, i, k = 0;

	if ((n = parents(pids, ppids, E2E_PROCS_MAX)) == -1)
		return (-1);
	for (i = 0; i < n; i++)
		if (ppids[i] == pid) {
			if (k == max) {
				errno = EOVERFLOW;
				return (-1);
			}
			out[k++] = pids[i];
		}
	return (k);
}

/*
 * Every descendant of pid, parents before children, with each one's
 * parent as read: the count, or -1.
 */
int
e2e_descendants(pid_t pid, pid_t *out, pid_t *outp, int max)
{
	static pid_t	pids[E2E_PROCS_MAX], ppids[E2E_PROCS_MAX];
	int		n, i, k = 0, at;

	if ((n = parents(pids, ppids, E2E_PROCS_MAX)) == -1)
		return (-1);
	/* Breadth first from pid: out[at] is the next parent to expand. */
	for (at = -1; at < k; at++) {
		pid_t	p = at == -1 ? pid : out[at];

		for (i = 0; i < n; i++)
			if (ppids[i] == p && pids[i] != pid) {
				if (k == max) {
					errno = EOVERFLOW;
					return (-1);
				}
				outp[k] = p;
				out[k++] = pids[i];
			}
	}
	return (k);
}

/*
 * One exact lookup by inode, every state, the peer asked for: the
 * kernel's own table in this netns, where ss read it.
 */
unsigned long
e2e_unix_peer(unsigned long ino)
{
	struct {
		struct nlmsghdr		h;
		struct unix_diag_req	r;
	}			 req;
	uint8_t			 buf[8192];
	struct nlmsghdr		*h;
	struct unix_diag_msg	*m;
	struct rtattr		*a;
	struct pollfd		 pfd;
	unsigned long		 peer = 0;
	ssize_t			 n;
	int			 fd, len, alen;

	if (ino == 0)
		return (0);
	if ((fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC,
	    NETLINK_SOCK_DIAG)) == -1)
		return (0);
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = SOCK_DIAG_BY_FAMILY;
	req.h.nlmsg_flags = NLM_F_REQUEST;
	req.r.sdiag_family = AF_UNIX;
	req.r.udiag_states = ~0U;
	req.r.udiag_ino = (uint32_t)ino;
	req.r.udiag_show = UDIAG_SHOW_PEER;
	req.r.udiag_cookie[0] = INET_DIAG_NOCOOKIE;
	req.r.udiag_cookie[1] = INET_DIAG_NOCOOKIE;
	if (send(fd, &req, sizeof(req), 0) != (ssize_t)sizeof(req))
		goto out;
	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 5000) != 1 ||
	    (n = recv(fd, buf, sizeof(buf), 0)) <= 0)
		goto out;
	len = (int)n;
	for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
	    h = NLMSG_NEXT(h, len)) {
		if (h->nlmsg_type != SOCK_DIAG_BY_FAMILY)
			continue;
		m = NLMSG_DATA(h);
		if (m->udiag_ino != (uint32_t)ino)
			continue;
		alen = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(*m)));
		for (a = (struct rtattr *)(m + 1); RTA_OK(a, alen);
		    a = RTA_NEXT(a, alen))
			if (a->rta_type == UNIX_DIAG_PEER &&
			    RTA_PAYLOAD(a) == sizeof(uint32_t))
				peer = *(uint32_t *)RTA_DATA(a);
	}
out:
	(void)close(fd);
	return (peer);
}

int
e2e_pidfd(pid_t pid)
{
	return ((int)syscall(SYS_pidfd_open, pid, 0));
}

int
e2e_signal(int pidfd, int sig)
{
	return ((int)syscall(SYS_pidfd_send_signal, pidfd, sig, NULL, 0));
}

int
e2e_pidfd_wait(int pidfd, int ms)
{
	struct pollfd	pfd;
	long long	deadline = e2e_ms() + ms;
	int		left;

	pfd.fd = pidfd;
	pfd.events = POLLIN;
	for (;;) {
		pfd.revents = 0;
		left = (int)(deadline - e2e_ms());
		if (left < 0)
			left = 0;
		if (poll(&pfd, 1, left) == 1 && (pfd.revents & POLLIN) != 0)
			return (0);
		if ((pfd.revents & POLLNVAL) != 0)
			return (-1);
		if (left == 0)
			return (-1);
		if (errno == EINTR && e2e_stop_flag)
			return (-1);
	}
}

static int
trusted(pid_t pid, pid_t ppid, const char *comm, uid_t uid,
    unsigned long long after)
{
	char	c[64];
	uid_t	u[4];
	gid_t	g[4];

	return (pid > 0 && e2e_ppid(pid) == ppid &&
	    e2e_comm(pid, c, sizeof(c)) == 0 && strcmp(c, comm) == 0 &&
	    e2e_ids(pid, u, g) == 0 && u[0] == uid && u[1] == uid &&
	    u[2] == uid && u[3] == uid && e2e_start(pid) > after);
}

int
e2e_pid_trust(pid_t pid, pid_t ppid, const char *comm, uid_t uid,
    unsigned long long after)
{
	int	fd;

	if (!trusted(pid, ppid, comm, uid, after))
		return (-1);
	if ((fd = e2e_pidfd(pid)) == -1)
		return (-1);
	if (!trusted(pid, ppid, comm, uid, after)) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
e2e_operator(struct e2e_op *op)
{
	const char	*su, *sg;
	struct passwd	*pw;
	char		*e;
	unsigned long	 u, g;

	memset(op, 0, sizeof(*op));
	if ((su = getenv("SUDO_UID")) == NULL ||
	    (sg = getenv("SUDO_GID")) == NULL)
		return (-1);
	errno = 0;
	u = strtoul(su, &e, 10);
	if (errno != 0 || *e != '\0' || *su == '\0' || u == 0)
		return (-1);
	g = strtoul(sg, &e, 10);
	if (errno != 0 || *e != '\0' || *sg == '\0' || g == 0)
		return (-1);
	if ((pw = getpwuid((uid_t)u)) == NULL ||
	    strlcpy(op->home, pw->pw_dir, sizeof(op->home)) >=
	    sizeof(op->home) ||
	    strlcpy(op->name, pw->pw_name, sizeof(op->name)) >=
	    sizeof(op->name))
		return (-1);
	op->uid = (uid_t)u;
	op->gid = (gid_t)g;
	return (0);
}

/* The highest cap this kernel has. */
static int
cap_last(void)
{
	char	buf[16];
	ssize_t	n;
	int	fd, v = 40;

	if ((fd = open("/proc/sys/kernel/cap_last_cap",
	    O_RDONLY | O_CLOEXEC)) != -1) {
		if ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
			buf[n] = '\0';
			v = atoi(buf);
		}
		(void)close(fd);
	}
	return (v > 63 ? 63 : v);
}

int
e2e_drop(uid_t uid, gid_t gid, uint64_t keep)
{
	struct __user_cap_header_struct	h;
	struct __user_cap_data_struct	d[2];
	uint64_t			c[5];
	uid_t				u[4];
	gid_t				g[4];
	int				bit, i;

	/*
	 * No exec regains what the drop gives up, and no cap outside keep
	 * can come back: the bounding set cut to keep while CAP_SETPCAP is
	 * still held.
	 */
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		return (-1);
	for (bit = 0; bit <= cap_last(); bit++)
		if ((keep >> bit & 1) == 0 &&
		    prctl(PR_CAPBSET_DROP, (unsigned long)bit, 0, 0, 0) != 0)
			return (-1);
	if (keep != 0 && prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0)
		return (-1);
	if (setgroups(0, NULL) != 0 || setresgid(gid, gid, gid) != 0 ||
	    setresuid(uid, uid, uid) != 0 || getgroups(0, NULL) != 0)
		return (-1);
	if (keep != 0) {
		memset(&h, 0, sizeof(h));
		memset(d, 0, sizeof(d));
		h.version = _LINUX_CAPABILITY_VERSION_3;
		d[0].permitted = d[0].effective = d[0].inheritable =
		    (uint32_t)keep;
		d[1].permitted = d[1].effective = d[1].inheritable =
		    (uint32_t)(keep >> 32);
		if (syscall(SYS_capset, &h, d) != 0)
			return (-1);
		for (bit = 0; bit < 64; bit++)
			if ((keep >> bit & 1) != 0 &&
			    prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE,
			    (unsigned long)bit, 0, 0) != 0)
				return (-1);
		(void)prctl(PR_SET_KEEPCAPS, 0, 0, 0, 0);
	}
	if (e2e_caps(getpid(), c) != 0 || c[1] != keep || c[2] != keep ||
	    (c[3] & ~keep) != 0 ||
	    e2e_ids(getpid(), u, g) != 0) {
		errno = EPERM;
		return (-1);
	}
	for (i = 0; i < 4; i++)
		if (u[i] != uid || g[i] != gid) {
			errno = EPERM;
			return (-1);
		}
	return (0);
}

pid_t
e2e_spawn(const struct e2e_child *c, int *pfd)
{
	static char *const	 empty[] = { NULL };
	pid_t			 parent = getpid(), pid;
	sigset_t		 none;
	int			 ep[2], err, fd, nul, sig;
	ssize_t			 n;

	if (pfd != NULL)
		*pfd = -1;
	if (pipe2(ep, O_CLOEXEC) != 0)
		return (-1);
	if ((pid = c->init ? (pid_t)syscall(SYS_clone, CLONE_NEWPID |
	    CLONE_NEWNS | SIGCHLD, 0, NULL, NULL, 0) : fork()) == -1) {
		err = errno;
		(void)close(ep[0]);
		(void)close(ep[1]);
		errno = err;
		return (-1);
	}
	if (pid == 0) {
		(void)close(ep[0]);
		if (c->init && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE,
		    NULL) != 0)
			goto fail;
		if (c->netns >= 0 && setns(c->netns, CLONE_NEWNET) != 0)
			goto fail;
		if ((nul = open("/dev/null", O_RDWR | O_CLOEXEC)) == -1 ||
		    dup2(c->in >= 0 ? c->in : nul, 0) == -1 ||
		    dup2(c->out >= 0 ? c->out : nul, 1) == -1 ||
		    dup2(c->err > 0 ? c->err : c->out >= 0 ? c->out : nul,
		    2) == -1)
			goto fail;
		/* The error pipe at 3, so close_range spares only it. */
		if (ep[1] != 3) {
			if (dup3(ep[1], 3, O_CLOEXEC) == -1)
				goto fail;
			ep[1] = 3;
		}
		if (syscall(SYS_close_range, 4U, ~0U, 0U) != 0)
			goto fail;
		if (c->drop && e2e_drop(c->uid, c->gid, c->keep) != 0)
			goto fail;
		/*
		 * What is under test starts as a shell would start it: every
		 * signal at its default and none blocked -- an ignored PIPE
		 * stays ignored across exec, and a TERM blocked or caught
		 * here would keep PDEATHSIG from ending it.
		 */
		for (sig = 1; sig < NSIG; sig++)
			(void)signal(sig, SIG_DFL);
		(void)sigemptyset(&none);
		(void)sigprocmask(SIG_SETMASK, &none, NULL);
		/* Last, as a change of creds clears it. */
		if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0 ||
		    getppid() != (c->init ? 0 : parent))
			goto fail;
		(void)execve(c->argv[0], c->argv, c->envp ? c->envp : empty);
fail:
		err = errno;
		(void)!write(ep[1], &err, sizeof(err));
		_exit(127);
	}
	(void)close(ep[1]);
	do {
		n = read(ep[0], &err, sizeof(err));
	} while (n == -1 && errno == EINTR);
	(void)close(ep[0]);
	if (n == (ssize_t)sizeof(err)) {
		(void)waitpid(pid, NULL, 0);
		errno = err;
		return (-1);
	}
	if (pfd != NULL && (fd = e2e_pidfd(pid)) != -1)
		*pfd = fd;
	return (pid);
}

int
e2e_stop(pid_t pid, int pidfd, int ms)
{
	int	st = -1, own = 0;

	if (pid <= 0)
		return (-1);
	if (pidfd == -1) {
		if ((pidfd = e2e_pidfd(pid)) == -1)
			goto reap;
		own = 1;
	}
	(void)e2e_signal(pidfd, SIGCONT);
	(void)e2e_signal(pidfd, SIGTERM);
	if (e2e_pidfd_wait(pidfd, ms) != 0) {
		(void)e2e_signal(pidfd, SIGKILL);
		(void)e2e_pidfd_wait(pidfd, 5000);
	}
	if (own)
		(void)close(pidfd);
reap:
	while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
		;
	return (st);
}

/*
 * What fd has, after *len of buf (cap 0: none kept), a NUL kept after,
 * and on *copy (-1 none; a failed write said, and none after): 0, or -1
 * with nothing to read, at its end, or on an error.
 */
static int
tty_take(int fd, char *buf, size_t cap, size_t *len, int *copy)
{
	char	b[4096];
	ssize_t	n, w;
	size_t	k;

	if ((n = read(fd, b, sizeof(b))) <= 0)
		return (-1);
	for (k = 0; *copy >= 0 && k < (size_t)n; k += (size_t)w)
		if ((w = write(*copy, b + k, (size_t)n - k)) <= 0) {
			warn("e2e_tty_run: its output, %zu bytes lost",
			    (size_t)n - k);
			*copy = -1;
			break;
		}
	if (cap > 0) {
		k = (size_t)n < cap - 1 - *len ? (size_t)n : cap - 1 - *len;
		memcpy(buf + *len, b, k);
		*len += k;
		buf[*len] = '\0';
	}
	return (0);
}

/* What fd has, as tty_take, until its end or the time until. */
static void
tty_rest(int fd, char *buf, size_t cap, size_t *len, int *copy,
    long long until)
{
	struct pollfd	pf;
	long long	left;

	pf.fd = fd;
	pf.events = POLLIN;
	while ((left = until - e2e_ms()) > 0) {
		pf.revents = 0;
		if (poll(&pf, 1, (int)left) != 1 ||
		    tty_take(fd, buf, cap, len, copy) != 0)
			break;
	}
}

int
e2e_tty_run(struct e2e_tty *t)
{
	struct e2e_child	 c;
	struct termios		 tio;
	struct pollfd		 pf;
	char			 errf[] = "/tmp/e2e-tty.XXXXXX", line[1024];
	long long		 end = e2e_ms() + t->ms;
	size_t			 olen = 0, elen = 0, i = 0, n;
	ssize_t			 r;
	pid_t			 pid = -1;
	int			 m = -1, sl = -1, ip[2] = { -1, -1 };
	int			 op[2] = { -1, -1 }, ef = -1, in, out, src;
	int			 st = 0, rc = -1, done = 0, cp = t->outfd;

	if (t->outcap > 0)
		t->out[0] = '\0';
	if (t->errcap > 0)
		t->err[0] = '\0';
	if (t->echocap > 0)
		t->echo[0] = '\0';
	t->echo_on = 0;
	if (openpty(&m, &sl, NULL, NULL, NULL) != 0)
		return (-1);
	if (fcntl(m, F_SETFD, FD_CLOEXEC) != 0 ||
	    fcntl(sl, F_SETFD, FD_CLOEXEC) != 0 ||
	    pipe2(ip, O_CLOEXEC) != 0 || pipe2(op, O_CLOEXEC) != 0)
		goto out;
	if (t->errcap > 0) {
		if ((ef = mkostemp(errf, O_CLOEXEC)) < 0)
			goto out;
		(void)unlink(errf);
	}
	in = (t->tty & E2E_TTY_IN) != 0 ? sl : ip[0];
	out = (t->tty & E2E_TTY_OUT) != 0 ? sl : op[1];
	src = (t->tty & E2E_TTY_OUT) != 0 ? m : op[0];
	/* What is typed at once waits in the pty's or the pipe's buffer. */
	n = t->first != NULL ? strlen(t->first) : 0;
	if (n > 0 && write(in == sl ? m : ip[1], t->first, n) != (ssize_t)n)
		goto out;
	(void)close(ip[1]);
	ip[1] = -1;
	(void)fflush(NULL);
	if (t->argv != NULL) {
		memset(&c, 0, sizeof(c));
		c.argv = t->argv;
		c.envp = t->envp;
		c.netns = -1;
		c.in = in;
		c.out = out;
		c.err = ef >= 0 ? ef : 0;
		if ((pid = e2e_spawn(&c, NULL)) == -1)
			goto out;
	} else {
		if ((pid = fork()) == -1)
			goto out;
		if (pid == 0) {
			if (dup2(in, STDIN_FILENO) < 0 ||
			    dup2(out, STDOUT_FILENO) < 0 ||
			    dup2(ef >= 0 ? ef : out, STDERR_FILENO) < 0)
				_exit(127);
			closefrom(STDERR_FILENO + 1);
			st = t->fn(t->arg);
			(void)fflush(NULL);
			_exit(st);
		}
	}
	(void)close(op[1]);
	op[1] = -1;
	(void)fcntl(m, F_SETFL, O_NONBLOCK);
	(void)fcntl(op[0], F_SETFL, O_NONBLOCK);
	while (!done && e2e_ms() < end) {
		/* Line i once it is asked for and, unless shown, the echo off. */
		if (i < t->ntyped && (t->asked == NULL ||
		    t->asked(t->outcap > 0 ? t->out : "", i, t->asked_arg)) &&
		    (t->shown || (tcgetattr(sl, &tio) == 0 &&
		    (tio.c_lflag & ECHO) == 0))) {
			if (strcmp(t->typed[i], E2E_TTY_INTR) == 0)
				(void)kill(pid, SIGINT);
			else {
				r = snprintf(line, sizeof(line), "%s\n",
				    t->typed[i]);
				if (r < 0 || (size_t)r >= sizeof(line) ||
				    write(m, line, (size_t)r) != r) {
					explicit_bzero(line, sizeof(line));
					break;
				}
			}
			explicit_bzero(line, sizeof(line));
			i++;
			continue;
		}
		pf.fd = src;
		pf.events = POLLIN;
		if (poll(&pf, 1, 10) == 1 && (pf.revents & POLLIN) != 0)
			(void)tty_take(src, t->out, t->outcap, &olen, &cp);
		if (waitpid(pid, &st, WNOHANG) == pid)
			done = 1;
	}
	if (!done)
		st = e2e_stop(pid, -1, 5000);
	t->echo_on = tcgetattr(sl, &tio) == 0 && (tio.c_lflag & ECHO) != 0;
	/* The rest, to the end its slave's or pipe's last holder gives. */
	(void)close(sl);
	sl = -1;
	tty_rest(src, t->out, t->outcap, &olen, &cp, e2e_ms() +
	    E2E_TTY_REST_MS);
	cp = -1;
	if (src != m)
		tty_rest(m, t->echo, t->echocap, &elen, &cp, e2e_ms() +
		    E2E_TTY_REST_MS);
	if (ef >= 0 && (r = pread(ef, t->err, t->errcap - 1, 0)) > 0)
		t->err[r] = '\0';
	rc = done && WIFEXITED(st) ? WEXITSTATUS(st) : E2E_TTY_LATE;
out:
	if (rc == -1 && pid > 0)
		(void)e2e_stop(pid, -1, 5000);
	if (ef >= 0)
		(void)close(ef);
	for (n = 0; n < 2; n++) {
		if (ip[n] >= 0)
			(void)close(ip[n]);
		if (op[n] >= 0)
			(void)close(op[n]);
	}
	(void)close(m);
	if (sl >= 0)
		(void)close(sl);
	return (rc);
}

/* A child that drops to uid and gid and opens pid's environ. */
int
e2e_uid_reads(pid_t pid, uid_t uid, gid_t gid)
{
	char	path[64], b;
	pid_t	c;
	int	st, fd;

	(void)snprintf(path, sizeof(path), "/proc/%d/environ", (int)pid);
	if ((c = fork()) == -1)
		return (-1);
	if (c == 0) {
		if (e2e_drop(uid, gid, 0) != 0)
			_exit(3);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
			_exit(errno == EACCES ? 1 : 2);
		if (read(fd, &b, 1) == -1)
			_exit(errno == EACCES ? 1 : 2);
		_exit(0);
	}
	while (waitpid(c, &st, 0) == -1)
		if (errno != EINTR)
			return (-1);
	if (!WIFEXITED(st))
		return (-1);
	switch (WEXITSTATUS(st)) {
	case 0:
		return (1);
	case 1:
		return (0);
	default:
		return (-1);
	}
}

/*
 * The target is exec'd after its drop: exec makes a process of equal
 * ids dumpable again, where a fork after the drop inherits "not".
 */
int
e2e_peer_reads(uid_t uid, gid_t gid)
{
	static const char	*sleeps[] = { "/bin/sleep", "/usr/bin/sleep" };
	char			*argv[3];
	struct e2e_child	 c;
	pid_t			 t = -1;
	size_t			 i;
	int			 pfd = -1, rv;

	memset(&c, 0, sizeof(c));
	c.netns = -1;
	c.drop = 1;
	c.uid = uid;
	c.gid = gid;
	c.out = -1;
	c.in = -1;
	c.argv = argv;
	argv[1] = (char *)"30";
	argv[2] = NULL;
	for (i = 0; i < sizeof(sleeps) / sizeof(sleeps[0]) && t == -1; i++) {
		argv[0] = (char *)sleeps[i];
		t = e2e_spawn(&c, &pfd);
	}
	if (t == -1)
		return (-1);
	/* e2e_spawn returned after the exec: the target is sleep. */
	rv = e2e_uid_reads(t, uid, gid);
	/* Read while it lived. */
	if (rv == 1 && e2e_pidfd_wait(pfd, 0) == 0)
		rv = -1;
	(void)e2e_stop(t, pfd, 1000);
	if (pfd != -1)
		(void)close(pfd);
	return (rv);
}

static int	ns_base = -1;

int
e2e_ns_base(void)
{
	if (ns_base == -1)
		ns_base = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	return (ns_base);
}

int
e2e_ns_enter(int ns)
{
	return (setns(ns, CLONE_NEWNET));
}

/* A new netns, left again at once: its descriptor, or -1. */
int
e2e_ns_new(void)
{
	int	base, fd = -1;

	if ((base = e2e_ns_base()) == -1)
		return (-1);
	if (unshare(CLONE_NEWNET) == 0)
		fd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	if (e2e_ns_enter(base) != 0) {
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* An rtnetlink socket, five seconds a read: its fd, or -1. */
static int
rtnl_open(void)
{
	struct timeval	tv = { 5, 0 };
	int		fd;

	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) != -1)
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv,
		    sizeof(tv));
	return (fd);
}

int
e2e_rtnl(struct nlbuf *b)
{
	int	fd, rv, err;

	if ((fd = rtnl_open()) == -1)
		return (-1);
	rv = nl_talk(fd, b, 1);
	err = errno;
	(void)close(fd);
	errno = err;
	return (rv);
}

/* A veth, each end at its index (0: the kernel's). */
static int
veth(const char *name, int index, const uint8_t *mac, const char *peer,
    int peer_ns, int peer_index)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	size_t			 li, data, pi;
	void			*p;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	ifi.ifi_index = peer_index;
	nl_attr_str(b, IFLA_IFNAME, name);
	if (mac != NULL)
		nl_attr(b, IFLA_ADDRESS, mac, 6);
	li = nl_nest(b, IFLA_LINKINFO);
	nl_attr_str(b, IFLA_INFO_KIND, "veth");
	data = nl_nest(b, IFLA_INFO_DATA);
	pi = nl_nest(b, VETH_INFO_PEER);
	if ((p = nl_put(b, sizeof(ifi))) != NULL)
		memcpy(p, &ifi, sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, peer);
	if (peer_ns >= 0)
		nl_attr(b, IFLA_NET_NS_FD, &peer_ns, sizeof(peer_ns));
	nl_nest_end(b, pi);
	nl_nest_end(b, data);
	nl_nest_end(b, li);
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	return (rv);
}

int
e2e_veth(const char *name, const uint8_t *mac, const char *peer, int peer_ns)
{
	return (veth(name, 0, mac, peer, peer_ns, 0));
}

int
e2e_veth_at(const char *name, int index, const char *peer, int peer_ns,
    int peer_index)
{
	return (veth(name, index, NULL, peer, peer_ns, peer_index));
}

int
e2e_link_move(const char *name, const char *newname, int ns)
{
	int	fd, idx, rv, err;

	if ((idx = (int)if_nametoindex(name)) == 0 || (fd = rtnl_open()) == -1)
		return (-1);
	rv = nl_link_move(fd, idx, ns, newname);
	err = errno;
	(void)close(fd);
	errno = err;
	return (rv);
}

int
e2e_link_del(const char *name)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	int			 rv;

	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(b, RTM_DELLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, name);
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	return (rv);
}

int
e2e_link_exists(const char *name)
{
	return (if_nametoindex(name) != 0);
}

int
e2e_link_set(const char *name, int up)
{
	struct ifreq	ifr;
	int		s, rv = -1;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	/* Up is libsession's; down is the one it has no call for. */
	if (up)
		rv = net_if_up(s, name);
	else {
		memset(&ifr, 0, sizeof(ifr));
		if (strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name)) <
		    sizeof(ifr.ifr_name) && ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
			ifr.ifr_flags &= ~IFF_UP;
			rv = ioctl(s, SIOCSIFFLAGS, &ifr);
		}
	}
	(void)close(s);
	return (rv);
}

int
e2e_addr_add(const char *name, uint32_t addr, uint8_t prefix)
{
	struct nlbuf		*b;
	struct ifaddrmsg	 ifa;
	uint32_t		 a = htonl(addr);
	int			 rv;

	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	ifa.ifa_prefixlen = prefix;
	if ((ifa.ifa_index = if_nametoindex(name)) == 0)
		return (-1);
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	nl_msg(b, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifa, sizeof(ifa));
	nl_attr(b, IFA_LOCAL, &a, sizeof(a));
	nl_attr(b, IFA_ADDRESS, &a, sizeof(a));
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	return (rv);
}

int
e2e_addr_up(const char *name, uint32_t addr, uint8_t prefix)
{
	if (e2e_addr_add(name, addr, prefix) != 0)
		return (-1);
	return (e2e_link_set(name, 1));
}

int
e2e_route(uint32_t dst, uint32_t mask, uint32_t gw, int add)
{
	struct rtentry		 rt;
	struct sockaddr_in	*sin;
	int			 s, rv;

	memset(&rt, 0, sizeof(rt));
	sin = (struct sockaddr_in *)&rt.rt_dst;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(dst);
	sin = (struct sockaddr_in *)&rt.rt_genmask;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(mask);
	sin = (struct sockaddr_in *)&rt.rt_gateway;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(gw);
	rt.rt_flags = RTF_UP | RTF_GATEWAY | (mask == 0xFFFFFFFFU ?
	    RTF_HOST : 0);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	rv = ioctl(s, add ? SIOCADDRT : SIOCDELRT, &rt);
	(void)close(s);
	return (rv);
}

int
e2e_addr6_add(const char *name, const uint8_t *addr, uint8_t prefix)
{
	struct nlbuf		*b;
	struct ifaddrmsg	 ifa;
	uint32_t		 flags = IFA_F_NODAD;
	int			 rv;

	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET6;
	ifa.ifa_prefixlen = prefix;
	if ((ifa.ifa_index = if_nametoindex(name)) == 0)
		return (-1);
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	nl_msg(b, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifa, sizeof(ifa));
	nl_attr(b, IFA_LOCAL, addr, 16);
	nl_attr(b, IFA_ADDRESS, addr, 16);
	nl_attr(b, IFA_FLAGS, &flags, sizeof(flags));
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	return (rv);
}

int
e2e_route6(const uint8_t *dst, uint8_t len, const uint8_t *gw)
{
	struct nlbuf	*b;
	struct rtmsg	 rtm;
	int		 rv;

	memset(&rtm, 0, sizeof(rtm));
	rtm.rtm_family = AF_INET6;
	rtm.rtm_dst_len = len;
	rtm.rtm_table = RT_TABLE_MAIN;
	rtm.rtm_protocol = RTPROT_BOOT;
	rtm.rtm_scope = RT_SCOPE_UNIVERSE;
	rtm.rtm_type = RTN_UNICAST;
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	nl_msg(b, RTM_NEWROUTE, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &rtm, sizeof(rtm));
	if (len != 0)
		nl_attr(b, RTA_DST, dst, 16);
	nl_attr(b, RTA_GATEWAY, gw, 16);
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	return (rv);
}

static int
ethtool(int s, const char *name, uint32_t cmd, uint32_t *data)
{
	struct ethtool_value	ev;
	struct ifreq		ifr;

	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
	ev.cmd = cmd;
	ev.data = *data;
	ifr.ifr_data = (char *)&ev;
	if (ioctl(s, SIOCETHTOOL, &ifr) != 0)
		return (-1);
	*data = ev.data;
	return (0);
}

/*
 * The legacy calls: each names its feature group, where a feature bit
 * by number is another feature on another kernel.
 */
int
e2e_offload_off(const char *name)
{
	static const uint32_t	set[3] = {
		ETHTOOL_STXCSUM, ETHTOOL_STSO, ETHTOOL_SGSO
	};
	static const uint32_t	get[3] = {
		ETHTOOL_GTXCSUM, ETHTOOL_GTSO, ETHTOOL_GGSO
	};
	uint32_t		v;
	int			s, i, rv = 0;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	for (i = 0; i < 3 && rv == 0; i++) {
		v = 0;
		if (ethtool(s, name, set[i], &v) != 0)
			rv = -1;
		v = 1;
		if (rv == 0 && (ethtool(s, name, get[i], &v) != 0 || v != 0))
			rv = -1;
	}
	(void)close(s);
	return (rv);
}

int
e2e_neigh_del(const char *name, uint32_t addr)
{
	struct nlbuf	*b;
	struct ndmsg	 nd;
	uint32_t	 a = htonl(addr);
	int		 rv;

	memset(&nd, 0, sizeof(nd));
	nd.ndm_family = AF_INET;
	if ((nd.ndm_ifindex = (int)if_nametoindex(name)) == 0)
		return (-1);
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	nl_msg(b, RTM_DELNEIGH, NLM_F_REQUEST | NLM_F_ACK, 1, &nd,
	    sizeof(nd));
	nl_attr(b, NDA_DST, &a, sizeof(a));
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	if (rv == -1 && errno == ENOENT)
		rv = 0;
	return (rv);
}

int
e2e_neigh_reachable(const char *name, uint32_t addr, const uint8_t *mac)
{
	struct {
		struct nlmsghdr	h;
		struct ndmsg	n;
	}		 req;
	static uint8_t	 buf[65536];
	struct nlmsghdr	*h;
	struct ndmsg	*nd;
	struct rtattr	*a;
	struct pollfd	 pfd;
	uint32_t	 want = htonl(addr);
	ssize_t		 n;
	int		 fd, len, alen, idx, done = 0, hit = 0;
	int		 dst, ll;

	if ((idx = (int)if_nametoindex(name)) == 0)
		return (0);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1)
		return (0);
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = RTM_GETNEIGH;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.h.nlmsg_seq = 1;
	req.n.ndm_family = AF_INET;
	if (send(fd, &req, sizeof(req), 0) != (ssize_t)sizeof(req))
		goto out;
	pfd.fd = fd;
	pfd.events = POLLIN;
	while (!done) {
		if (poll(&pfd, 1, 5000) != 1 ||
		    (n = recv(fd, buf, sizeof(buf), 0)) <= 0)
			break;
		len = (int)n;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type == NLMSG_DONE ||
			    h->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (h->nlmsg_type != RTM_NEWNEIGH)
				continue;
			nd = NLMSG_DATA(h);
			if (nd->ndm_ifindex != idx ||
			    (nd->ndm_state & NUD_REACHABLE) == 0)
				continue;
			dst = ll = 0;
			alen = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(*nd)));
			for (a = (struct rtattr *)((uint8_t *)nd +
			    NLMSG_ALIGN(sizeof(*nd))); RTA_OK(a, alen);
			    a = RTA_NEXT(a, alen)) {
				if (a->rta_type == NDA_DST &&
				    RTA_PAYLOAD(a) == 4 &&
				    memcmp(RTA_DATA(a), &want, 4) == 0)
					dst = 1;
				if (a->rta_type == NDA_LLADDR &&
				    RTA_PAYLOAD(a) == 6 &&
				    memcmp(RTA_DATA(a), mac, 6) == 0)
					ll = 1;
			}
			if (dst && ll)
				hit = 1;
		}
	}
out:
	(void)close(fd);
	return (hit);
}

int
e2e_vlan(const char *name, const char *lower, uint16_t id)
{
	struct nlbuf		*b;
	struct ifinfomsg	 ifi;
	uint32_t		 idx;
	size_t			 li, data;
	int			 rv;

	if ((idx = if_nametoindex(lower)) == 0)
		return (-1);
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (-1);
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 1, &ifi, sizeof(ifi));
	nl_attr_str(b, IFLA_IFNAME, name);
	nl_attr(b, IFLA_LINK, &idx, sizeof(idx));
	li = nl_nest(b, IFLA_LINKINFO);
	nl_attr_str(b, IFLA_INFO_KIND, "vlan");
	data = nl_nest(b, IFLA_INFO_DATA);
	nl_attr(b, IFLA_VLAN_ID, &id, sizeof(id));
	nl_nest_end(b, data);
	nl_nest_end(b, li);
	nl_msg_end(b);
	rv = e2e_rtnl(b);
	free(b);
	return (rv);
}

int
e2e_udp_bound(uint32_t addr, uint16_t port)
{
	struct sockaddr_in	sin;
	int			s, one = 1;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(addr);
	sin.sin_port = htons(port);
	if (setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		(void)close(s);
		return (-1);
	}
	return (s);
}

int
e2e_udp_send(uint32_t addr, uint16_t port, uint16_t sport)
{
	struct sockaddr_in	sin;
	int			s, rv;

	if ((s = e2e_udp_bound(0, sport)) == -1)
		return (-1);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(addr);
	rv = sendto(s, "\n", 1, 0, (struct sockaddr *)&sin, sizeof(sin)) == 1 ?
	    0 : -1;
	(void)close(s);
	return (rv);
}

int
e2e_udp6_bound(const uint8_t *addr, uint16_t port)
{
	struct sockaddr_in6	sin6;
	int			s, one = 1;

	if ((s = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	memset(&sin6, 0, sizeof(sin6));
	sin6.sin6_family = AF_INET6;
	if (addr != NULL)
		memcpy(&sin6.sin6_addr, addr, 16);
	sin6.sin6_port = htons(port);
	if (setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) != 0 ||
	    bind(s, (struct sockaddr *)&sin6, sizeof(sin6)) != 0) {
		(void)close(s);
		return (-1);
	}
	return (s);
}

int
e2e_udp6_send(const uint8_t *addr, uint16_t port, uint16_t sport)
{
	struct sockaddr_in6	sin6;
	int			s, rv;

	if ((s = e2e_udp6_bound(NULL, sport)) == -1)
		return (-1);
	memset(&sin6, 0, sizeof(sin6));
	sin6.sin6_family = AF_INET6;
	sin6.sin6_port = htons(port);
	memcpy(&sin6.sin6_addr, addr, 16);
	rv = sendto(s, "\n", 1, 0, (struct sockaddr *)&sin6,
	    sizeof(sin6)) == 1 ? 0 : -1;
	(void)close(s);
	return (rv);
}

int
e2e_readable(int fd, int ms)
{
	struct pollfd	pfd;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	return (poll(&pfd, 1, ms) == 1);
}

int
e2e_forged(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
    int n)
{
	uint8_t			pkt[sizeof(struct iphdr) +
				    sizeof(struct udphdr)];
	struct iphdr		*ip = (struct iphdr *)pkt;
	struct udphdr		*u = (struct udphdr *)(pkt + sizeof(*ip));
	struct sockaddr_in	d;
	int			s, i, one = 1, rv = 0;

	if ((s = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW)) == -1)
		return (-1);
	if (setsockopt(s, IPPROTO_IP, IP_HDRINCL, &one, sizeof(one)) != 0) {
		(void)close(s);
		return (-1);
	}
	memset(pkt, 0, sizeof(pkt));
	ip->version = 4;
	ip->ihl = 5;
	ip->tot_len = htons(sizeof(pkt));
	ip->ttl = 64;
	ip->protocol = IPPROTO_UDP;
	ip->saddr = htonl(src);
	ip->daddr = htonl(dst);
	u->dest = htons(dport);
	u->len = htons(sizeof(*u));
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = ip->daddr;
	for (i = 0; i < n && rv == 0; i++) {
		u->source = htons((uint16_t)(sport + i));
		if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&d,
		    sizeof(d)) != (ssize_t)sizeof(pkt))
			rv = -1;
	}
	(void)close(s);
	return (rv);
}

/* An ICMP message: its header, and tok, network order. */
struct icmp_tok {
	struct icmphdr	h;
	uint32_t	tok;
};

/* The Internet checksum of len bytes (RFC 1071), as the packet holds it. */
static uint16_t
icmp_cksum(const void *p, size_t len)
{
	const uint8_t	*b = p;
	uint32_t	 sum = 0;

	for (; len > 1; len -= 2, b += 2)
		sum += (uint32_t)(b[0] << 8 | b[1]);
	if (len == 1)
		sum += (uint32_t)(b[0] << 8);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (htons((uint16_t)~sum));
}

int
e2e_icmp_send(uint8_t type, uint32_t src, uint32_t dst, uint32_t tok)
{
	struct icmp_tok		ic;
	struct sockaddr_in	d;
	int			s, rv;

	if ((s = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP)) == -1)
		return (-1);
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = htonl(src);
	if (src != 0 && bind(s, (struct sockaddr *)&d, sizeof(d)) != 0) {
		(void)close(s);
		return (-1);
	}
	memset(&ic, 0, sizeof(ic));
	ic.h.type = type;
	ic.h.un.echo.id = htons((uint16_t)tok);
	ic.h.un.echo.sequence = htons((uint16_t)(tok >> 16));
	ic.tok = htonl(tok);
	ic.h.checksum = icmp_cksum(&ic, sizeof(ic));
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = htonl(dst);
	rv = sendto(s, &ic, sizeof(ic), 0, (struct sockaddr *)&d,
	    sizeof(d)) == (ssize_t)sizeof(ic) ? 0 : -1;
	(void)close(s);
	return (rv);
}

int
e2e_icmp_wait(int fd, uint8_t type, uint32_t src, uint32_t tok, int ms)
{
	struct icmp_tok	 ic;
	struct iphdr	 ip;
	uint8_t		 buf[256];
	long long	 end = e2e_ms() + ms;
	ssize_t		 n;
	size_t		 hl;
	int		 left;

	while ((left = (int)(end - e2e_ms())) > 0) {
		if (!e2e_readable(fd, left) ||
		    (n = recv(fd, buf, sizeof(buf), 0)) < (ssize_t)sizeof(ip))
			continue;
		memcpy(&ip, buf, sizeof(ip));
		hl = ip.ihl * 4U;
		if (hl < sizeof(ip) || (size_t)n < hl + sizeof(ic))
			continue;
		memcpy(&ic, buf + hl, sizeof(ic));
		if (ic.h.type == type && ntohl(ic.tok) == tok &&
		    (src == 0 || ntohl(ip.saddr) == src))
			return (1);
	}
	return (0);
}

int
e2e_connect(uint32_t addr, uint16_t port, int ms)
{
	struct sockaddr_in	sin;
	struct pollfd		pfd;
	socklen_t		sl = sizeof(int);
	int			s, err = 0, rv;

	if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    0)) == -1)
		return ('E');
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(addr);
	if (connect(s, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
		rv = 'C';
		goto out;
	}
	if (errno != EINPROGRESS) {
		err = errno;
		rv = err == ECONNREFUSED ? 'R' : 'E';
		goto out;
	}
	pfd.fd = s;
	pfd.events = POLLOUT;
	if (poll(&pfd, 1, ms) != 1) {
		rv = 'T';
		goto out;
	}
	if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &sl) != 0)
		err = errno;
	rv = err == 0 ? 'C' : err == ECONNREFUSED ? 'R' : 'E';
out:
	(void)close(s);
	errno = err;
	return (rv);
}

const char *
e2e_ntoa(uint32_t a, char *buf, size_t len)
{
	(void)snprintf(buf, len, "%u.%u.%u.%u", a >> 24 & 255, a >> 16 & 255,
	    a >> 8 & 255, a & 255);
	return (buf);
}

/* The supervisor's state file; "" outside a supervised run. */
static char	state_path[1024];
/* The supervisor's kept copy of what it and the run said; -1 none. */
static int	sup_out = -1;

/* A supervisor line, to its stdout and to the kept copy. */
static void
sup_say(const char *fmt, ...)
{
	char	buf[1400];
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = sizeof(buf) - 1;
	fflush(stdout);
	(void)!write(STDOUT_FILENO, buf, (size_t)n);
	if (sup_out != -1)
		(void)!write(sup_out, buf, (size_t)n);
}

void
e2e_state(const char *fmt, ...)
{
	char	line[1200];
	va_list	ap;
	int	fd, n;

	if (state_path[0] == '\0')
		return;
	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof(line) - 1)
		abort();
	line[n++] = '\n';
	if ((fd = open(state_path, O_WRONLY | O_APPEND | O_CLOEXEC |
	    O_NOFOLLOW)) == -1 || write(fd, line, (size_t)n) != n ||
	    fsync(fd) != 0)
		abort();
	(void)close(fd);
}

/*
 * A scratch directory's mounts and loops, by its absolute path: what
 * mountinfo and a loop's backing_file say.
 */
void
e2e_state_rig(const char *dir)
{
	char	abs[PATH_MAX];

	if (realpath(dir, abs) == NULL)
		abort();
	e2e_state("mounts %s", abs);
	e2e_state("loops %s", abs);
}

/*
 * A directory root's alone, 0700, made if it is not there: the lock and
 * the state file live in one, where no run's uid can write a line the
 * sweep would act on as root.  0, or -1.
 */
int
e2e_private_dir(const char *path)
{
	struct stat	st;

	if (mkdir(path, 0700) != 0 && errno != EEXIST)
		return (-1);
	if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != 0 ||
	    (st.st_mode & 07777) != 0700) {
		errno = EPERM;
		return (-1);
	}
	return (0);
}

static int
rm_fn(const char *path, const struct stat *st, int flag, struct FTW *f)
{
	if (flag == FTW_DP)
		(void)rmdir(path);
	else
		(void)unlink(path);
	return (0);
}

/* A tree removed, never across a mount, never through a link. */
static void
rm_tree(const char *path)
{
	(void)nftw(path, rm_fn, 32, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
}

/* Whether path is dir or under it. */
static int
under(const char *path, const char *dir)
{
	size_t	n = strlen(dir);

	return (strncmp(path, dir, n) == 0 &&
	    (path[n] == '\0' || path[n] == '/'));
}

/*
 * The mounts under dir, from mountinfo (field 5): detached when act,
 * counted either way.
 */
static int
mounts_under(const char *dir, int act)
{
	FILE	*f;
	char	 line[4096], mp[4096];
	int	 n = 0;

	if ((f = fopen("/proc/self/mountinfo", "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "%*s %*s %*s %*s %4095s", mp) != 1 ||
		    !under(mp, dir))
			continue;
		n++;
		if (act)
			(void)umount2(mp, MNT_DETACH);
	}
	(void)fclose(f);
	return (n);
}

/*
 * A device-mapper device by its sysfs name (dm-N): resumed (DM_THAW) or
 * removed, deferred to its last close (DM_DROP).  A suspended device
 * holds every process that touches it in D state, past any KILL: the
 * sweep thaws before it signals.
 */
#define DM_THAW	3	/* not loops_under's 0 or 1 */
#define DM_DROP	4

static void
dm_act(const char *blk, int act)
{
	struct dm_ioctl	 di;
	char		 path[512], name[DM_NAME_LEN];
	int		 fd, len;

	(void)snprintf(path, sizeof(path), "/sys/block/%s/dm/name", blk);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return;
	len = (int)read(fd, name, sizeof(name) - 1);
	(void)close(fd);
	if (len <= 0)
		return;
	name[len] = '\0';
	name[strcspn(name, "\n")] = '\0';
	if ((fd = open("/dev/mapper/control", O_RDWR | O_CLOEXEC)) == -1)
		return;
	memset(&di, 0, sizeof(di));
	di.version[0] = DM_VERSION_MAJOR;
	di.version[1] = DM_VERSION_MINOR;
	di.version[2] = DM_VERSION_PATCHLEVEL;
	di.data_size = sizeof(di);
	di.data_start = sizeof(di);
	(void)strlcpy(di.name, name, sizeof(di.name));
	if (act == DM_THAW) {
		(void)ioctl(fd, DM_DEV_SUSPEND, &di);	/* no flag: resume */
	} else {
		di.flags = DM_DEFERRED_REMOVE;
		(void)ioctl(fd, DM_DEV_REMOVE, &di);
	}
	(void)close(fd);
}

/* What device-mapper stacks on blk, the top first, acted on. */
static void
holders_act(const char *blk, int act, int depth)
{
	struct dirent	*d;
	DIR		*dp;
	char		 path[512];

	(void)snprintf(path, sizeof(path), "/sys/block/%s/holders", blk);
	if (depth > 8 || (dp = opendir(path)) == NULL)
		return;
	while ((d = readdir(dp)) != NULL) {
		if (strncmp(d->d_name, "dm-", 3) != 0)
			continue;
		holders_act(d->d_name, act, depth + 1);
		dm_act(d->d_name, act);
	}
	(void)closedir(dp);
}

/*
 * The loop devices backed by a file under dir: cleared when act, what
 * device-mapper put on them removed first; with DM_THAW only resumed.
 */
static int
loops_under(const char *dir, int act)
{
	struct dirent	*d;
	DIR		*dp;
	char		 path[512], back[4096], dev[300];
	int		 n = 0, fd, len;

	if ((dp = opendir("/sys/block")) == NULL)
		return (-1);
	while ((d = readdir(dp)) != NULL) {
		if (strncmp(d->d_name, "loop", 4) != 0)
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/block/%s/loop/backing_file", d->d_name);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
			continue;
		len = (int)read(fd, back, sizeof(back) - 1);
		(void)close(fd);
		if (len <= 0)
			continue;
		back[len] = '\0';
		back[strcspn(back, "\n")] = '\0';
		if (!under(back, dir))
			continue;
		n++;
		(void)snprintf(dev, sizeof(dev), "/dev/%s", d->d_name);
		if (act == DM_THAW) {
			holders_act(d->d_name, DM_THAW, 0);
			continue;
		}
		if (act) {
			holders_act(d->d_name, DM_THAW, 0);
			holders_act(d->d_name, DM_DROP, 0);
		}
		if (act && (fd = open(dev, O_RDONLY | O_CLOEXEC)) != -1) {
			(void)ioctl(fd, LOOP_CLR_FD, 0);
			(void)close(fd);
		}
	}
	(void)closedir(dp);
	return (n);
}

/*
 * One state line swept (act) or judged: 0 clean, 1 left.  A link's
 * netns teardown is asynchronous, and batched on a loaded box: a link is
 * waited for a minute, the wait said when it was long.
 */
static int
state_line(const char *line, int act)
{
	char		 what[16], arg[1024];
	pid_t		 p[8];
	struct stat	 st;
	long long	 t0, until;

	if (sscanf(line, "%15s %1023[^\n]", what, arg) != 2)
		return (1);
	if (strcmp(what, "link") == 0) {
		if (act) {
			(void)e2e_link_del(arg);
			return (0);
		}
		t0 = e2e_ms();
		until = t0 + 60000;
		while (e2e_link_exists(arg) && e2e_ms() < until)
			e2e_sleep(100);
		if (e2e_ms() - t0 > 1000)
			sup_say("sweep: link %s waited for %lld ms\n", arg,
			    e2e_ms() - t0);
		return (e2e_link_exists(arg));
	}
	if (strcmp(what, "cgroup") == 0) {
		if (act)
			(void)rmdir(arg);
		return (!act && stat(arg, &st) == 0);
	}
	if (strcmp(what, "dir") == 0) {
		if (act) {
			(void)mounts_under(arg, 1);
			(void)loops_under(arg, 1);
			rm_tree(arg);
		}
		return (!act && lstat(arg, &st) == 0);
	}
	if (strcmp(what, "mounts") == 0) {
		if (act)
			(void)mounts_under(arg, 1);
		return (!act && mounts_under(arg, 0) != 0);
	}
	if (strcmp(what, "loops") == 0) {
		if (act) {
			(void)loops_under(arg, 1);
			return (0);
		}
		/* A deferred remove ends at the last close: udev's probe. */
		until = e2e_ms() + 10000;
		while (loops_under(arg, 0) != 0 && e2e_ms() < until)
			e2e_sleep(100);
		return (loops_under(arg, 0) != 0);
	}
	if (strcmp(what, "uid") == 0)
		return (!act && e2e_uid_procs((uid_t)strtoul(arg, NULL, 10),
		    p, 8) != 0);
	return (1);
}

/* The state file's lines, the last first when act. */
static int
state_sweep(int act)
{
	FILE	 *f;
	char	**lines = NULL, buf[1200];
	int	  n = 0, i, left = 0;

	if ((f = fopen(state_path, "re")) == NULL)
		return (errno == ENOENT ? 0 : 1);
	while (fgets(buf, sizeof(buf), f) != NULL) {
		char	**l;

		if ((l = reallocarray(lines, (size_t)n + 1,
		    sizeof(*lines))) == NULL ||
		    (l[n] = strdup(buf)) == NULL) {
			(void)fclose(f);
			return (1);
		}
		lines = l;
		n++;
	}
	(void)fclose(f);
	for (i = act ? n - 1 : 0; act ? i >= 0 : i < n; i += act ? -1 : 1) {
		if (state_line(lines[i], act) != 0) {
			left++;
			sup_say("sweep: LEFT %s", lines[i]);
		}
	}
	for (i = 0; i < n; i++)
		free(lines[i]);
	free(lines);
	return (left);
}

/*
 * Every device-mapper device the state's loops carry, resumed: before
 * the run is signalled, or what a suspended device holds in D state
 * never dies.
 */
static void
state_thaw(void)
{
	FILE	*f;
	char	 buf[1200], what[16], arg[1024];

	if ((f = fopen(state_path, "re")) == NULL)
		return;
	while (fgets(buf, sizeof(buf), f) != NULL)
		if (sscanf(buf, "%15s %1023[^\n]", what, arg) == 2 &&
		    (strcmp(what, "dir") == 0 || strcmp(what, "loops") == 0))
			(void)loops_under(arg, DM_THAW);
	(void)fclose(f);
}

#define E2E_DESC_MAX	1024

/*
 * Every descendant of this process gets sig, each through a pidfd once
 * its parent reads as the one the walk saw: a pid reaped and reused in
 * between is not signalled.  CONT first to them all, so a stopped one
 * takes what follows.  The count signalled, or -1 when the walk failed.
 */
static int
signal_all(int sig)
{
	static pid_t	d[E2E_DESC_MAX], dp[E2E_DESC_MAX];
	int		n, i, fd, s, pass, hit = 0;

	if ((n = e2e_descendants(getpid(), d, dp, E2E_DESC_MAX)) == -1)
		return (-1);
	for (pass = 0; pass < 2; pass++) {
		s = pass == 0 ? SIGCONT : sig;
		for (i = 0; i < n; i++) {
			if ((fd = e2e_pidfd(d[i])) == -1)
				continue;
			if (e2e_ppid(d[i]) == dp[i] && e2e_signal(fd, s) == 0 &&
			    pass == 1)
				hit++;
			(void)close(fd);
		}
	}
	return (hit);
}

static void
reap_all(void)
{
	while (waitpid(-1, NULL, WNOHANG) > 0)
		;
}

/* The lock, one run or sweep at a time, its holder's pid in it: fd. */
static int
take_lock(const char *lock)
{
	char	buf[64];
	int	lfd, n;

	if ((lfd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
	    0600)) == -1) {
		sup_say("FAIL: the lock %s: %s\n", lock, strerror(errno));
		return (-1);
	}
	if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
		n = (int)pread(lfd, buf, sizeof(buf) - 1, 0);
		buf[n > 0 ? n : 0] = '\0';
		buf[strcspn(buf, "\n")] = '\0';
		sup_say("FAIL: another run holds %s (pid %s)\n", lock,
		    buf[0] ? buf : "?");
		(void)close(lfd);
		return (-1);
	}
	(void)ftruncate(lfd, 0);
	n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	(void)!pwrite(lfd, buf, (size_t)n, 0);
	return (lfd);
}

/*
 * The lock, and the state file, which must not be there: a run not
 * swept is refused, and said how to sweep it.  The lock's fd, or -1.
 */
static int
supervise_start(const char *lock, const char *state, const char *how)
{
	char	buf[1200];
	FILE	*f;
	int	lfd, sfd;

	if ((lfd = take_lock(lock)) == -1)
		return (-1);
	if (strlcpy(state_path, state, sizeof(state_path)) >=
	    sizeof(state_path)) {
		(void)close(lfd);
		return (-1);
	}
	if ((sfd = open(state, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
	    O_NOFOLLOW, 0600)) == -1) {
		sup_say("FAIL: %s is a run not swept; what it made:\n", state);
		if ((f = fopen(state, "re")) != NULL) {
			while (fgets(buf, sizeof(buf), f) != NULL)
				sup_say("    %s", buf);
			(void)fclose(f);
		}
		sup_say("    (sweep it: %s)\n", how != NULL ? how :
		    "by hand, then remove the file");
		(void)close(lfd);
		return (-1);
	}
	(void)close(sfd);
	return (lfd);
}

/* What the run wrote, to stdout and the kept copy: bytes read, or 0. */
static ssize_t
relay(int fd)
{
	char	buf[8192];
	ssize_t	n;

	if ((n = read(fd, buf, sizeof(buf))) <= 0)
		return (0);
	(void)!write(STDOUT_FILENO, buf, (size_t)n);
	if (sup_out != -1)
		(void)!write(sup_out, buf, (size_t)n);
	return (n);
}

/*
 * Wait for the run's child, relaying its output, the signals forwarded
 * to it, the deadline its TERM and, as long again at most a minute
 * later, its KILL: its wait status.
 */
static int
supervise_wait(pid_t child, sigset_t *set, int out, int deadline_s)
{
	struct signalfd_siginfo	si;
	struct pollfd		pfd[2];
	long long		deadline, killed = 0, grace;
	pid_t			w;
	int			sfd, st, open_out = 1;

	grace = (deadline_s < 60 ? deadline_s : 60) * 1000LL;
	if ((sfd = signalfd(-1, set, SFD_CLOEXEC | SFD_NONBLOCK)) == -1)
		return (-1);
	deadline = e2e_ms() + (long long)deadline_s * 1000;
	for (;;) {
		pfd[0].fd = sfd;
		pfd[0].events = POLLIN;
		pfd[1].fd = open_out ? out : -1;
		pfd[1].events = POLLIN;
		pfd[0].revents = pfd[1].revents = 0;
		(void)poll(pfd, 2, 1000);
		if ((pfd[1].revents & (POLLIN | POLLHUP)) != 0 &&
		    relay(out) == 0)
			open_out = 0;
		while (read(sfd, &si, sizeof(si)) == (ssize_t)sizeof(si))
			if (si.ssi_signo != SIGCHLD)
				(void)kill(child, (int)si.ssi_signo);
		while ((w = waitpid(-1, &st, WNOHANG)) > 0)
			if (w == child) {
				(void)close(sfd);
				return (st);
			}
		if (killed == 0 && e2e_ms() >= deadline) {
			sup_say("FAIL: the run passed its %d s deadline\n",
			    deadline_s);
			state_thaw();
			(void)kill(child, SIGTERM);
			killed = e2e_ms();
		} else if (killed != 0 && e2e_ms() >= killed + grace)
			(void)kill(child, SIGKILL);
	}
}

/*
 * What the run left: CONT and TERM to every descendant, the grace, then
 * KILL; any that lives on is said.  The count left.
 */
static int
supervise_end(int grace_ms)
{
	static pid_t	d[E2E_DESC_MAX], dp[E2E_DESC_MAX];
	char		comm[64];
	long long	until;
	int		n, i, left = 0;

	until = e2e_ms() + grace_ms;
	while (signal_all(SIGTERM) > 0 && e2e_ms() < until) {
		e2e_sleep(200);
		reap_all();
	}
	until = e2e_ms() + 10000;
	while (signal_all(SIGKILL) > 0 && e2e_ms() < until) {
		e2e_sleep(100);
		reap_all();
	}
	reap_all();
	if ((n = e2e_descendants(getpid(), d, dp, E2E_DESC_MAX)) == -1) {
		sup_say("sweep: LEFT: the processes could not be read: %s\n",
		    strerror(errno));
		return (1);
	}
	for (i = 0; i < n; i++) {
		if (e2e_comm(d[i], comm, sizeof(comm)) != 0)
			(void)strlcpy(comm, "?", sizeof(comm));
		sup_say("sweep: LEFT pid %d (%s)\n", (int)d[i], comm);
		left++;
	}
	return (left);
}

/*
 * The state judged, with what else was left: the file gone when all is
 * clean.  The count left.
 */
static int
sweep_judge(const char *state, int left)
{
	(void)state_sweep(1);
	left += state_sweep(0);
	if (left == 0) {
		sup_say("sweep: clean\n");
		(void)unlink(state);
	} else
		sup_say("sweep: %d left; %s kept\n", left, state);
	return (left);
}

int
e2e_sweep(const char *lock, const char *state)
{
	struct stat	st;
	int		lfd, left;

	if ((lfd = take_lock(lock)) == -1)
		return (1);
	if (strlcpy(state_path, state, sizeof(state_path)) >=
	    sizeof(state_path) || lstat(state, &st) != 0) {
		sup_say("sweep: no state file at %s\n", state);
		(void)close(lfd);
		return (0);
	}
	left = sweep_judge(state, 0);
	(void)close(lfd);
	return (left != 0);
}

int
e2e_supervise(const char *lock, const char *state, const char *how,
    const char *out, int (*fn)(void *), void *arg, int grace_ms,
    int deadline_s)
{
	sigset_t	 set, old;
	pid_t		 child, me = getpid();
	int		 lfd, st, rv, left, p[2];
	long long	 until;

	if (out != NULL && (sup_out = open(out, O_WRONLY | O_CREAT |
	    O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0644)) == -1)
		return (1);
	if ((lfd = supervise_start(lock, state, how)) == -1)
		return (1);
	if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0 ||
	    pipe2(p, O_CLOEXEC) != 0)
		return (1);
	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGINT);
	(void)sigaddset(&set, SIGTERM);
	(void)sigaddset(&set, SIGHUP);
	(void)sigaddset(&set, SIGCHLD);
	(void)sigprocmask(SIG_BLOCK, &set, &old);
	(void)signal(SIGPIPE, SIG_IGN);
	fflush(stdout);
	if ((child = fork()) == -1)
		return (1);
	if (child == 0) {
		(void)close(lfd);
		(void)close(p[0]);
		if (sup_out != -1)
			(void)close(sup_out);
		if (dup2(p[1], STDOUT_FILENO) == -1 ||
		    dup2(p[1], STDERR_FILENO) == -1)
			_exit(1);
		(void)close(p[1]);
		(void)sigprocmask(SIG_SETMASK, &old, NULL);
		e2e_signals();
		if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0 ||
		    getppid() != me)
			_exit(1);
		rv = fn(arg);
		fflush(stdout);
		_exit(rv);
	}
	(void)close(p[1]);
	st = supervise_wait(child, &set, p[0], deadline_s);
	/* What the run said last, to its end or a second. */
	for (until = e2e_ms() + 1000; e2e_ms() < until;) {
		struct pollfd	pfd = { p[0], POLLIN, 0 };

		if (poll(&pfd, 1, 100) == 1 && relay(p[0]) == 0)
			break;
	}
	(void)close(p[0]);
	state_thaw();
	left = sweep_judge(state, supervise_end(grace_ms));
	(void)close(lfd);
	if (out != NULL)
		sup_say("=== the run's output kept in %s ===\n", out);
	if (left != 0)
		return (1);
	if (WIFEXITED(st))
		return (WEXITSTATUS(st));
	sup_say("FAIL: the run ended on signal %d\n",
	    WIFSIGNALED(st) ? WTERMSIG(st) : 0);
	return (1);
}

/*
 * A root suite's watchdog: main of a suite run under e2e_supervise, its
 * lock and state in E2E_WATCH_DIR by its name, "-s" its sweep alone.
 * Not root, there is nothing to watch: fn runs bare, and says SKIP.
 */
struct watch {
	int	(*fn)(int, char **);
	int	  argc;
	char	**argv;
};

static int
watch_run(void *arg)
{
	struct watch	*w = arg;

	/* A suite polls no stop flag: the TERM the supervisor passes ends it. */
	(void)signal(SIGINT, SIG_DFL);
	(void)signal(SIGTERM, SIG_DFL);
	(void)signal(SIGHUP, SIG_DFL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	return (w->fn(w->argc, w->argv));
}

int
e2e_watch(const char *name, int deadline_s, int (*fn)(int, char **),
    int argc, char **argv)
{
	struct watch	w = { fn, argc, argv };
	char		lock[512], state[512], how[1024];

	if (geteuid() != 0)
		return (fn(argc, argv));
	if (e2e_private_dir(E2E_WATCH_DIR) != 0) {
		printf("FAIL: %s: %s\n", E2E_WATCH_DIR, strerror(errno));
		return (1);
	}
	(void)snprintf(lock, sizeof(lock), "%s/%s.lock", E2E_WATCH_DIR, name);
	(void)snprintf(state, sizeof(state), "%s/%s.state", E2E_WATCH_DIR,
	    name);
	if (argc == 2 && strcmp(argv[1], "-s") == 0)
		return (e2e_sweep(lock, state));
	(void)snprintf(how, sizeof(how), "sudo %s -s", argv[0]);
	return (e2e_supervise(lock, state, how, NULL, watch_run, &w, 10000,
	    deadline_s));
}

/*
 * A witness on a link: every IPv4 frame it carries, read later.  A
 * probe's verdict from inside a guest is the guest's word; what crossed
 * the wire is the host's.  The fd, in the netns entered, or -1.
 */
int
e2e_syn_open(const char *ifname)
{
	struct sockaddr_ll	sll;
	int			fd, sz = 4 << 20;

	if ((fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    htons(ETH_P_IP))) == -1)
		return (-1);
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IP);
	if ((sll.sll_ifindex = (int)if_nametoindex(ifname)) == 0 ||
	    bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
		(void)close(fd);
		return (-1);
	}
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
	return (fd);
}

/*
 * What the witness holds, drained: the TCP SYNs (no ACK) from src (0:
 * any) to dst:dport, host order.  The count, or -1 -- also when the
 * socket dropped a frame, as a frame dropped reads the same as none.
 */
int
e2e_syn_count(int fd, uint32_t src, uint32_t dst, uint16_t dport)
{
	uint8_t			 buf[2048];
	struct tpacket_stats	 ps;
	socklen_t		 sl = sizeof(ps);
	struct iphdr		*ip;
	struct tcphdr		*th;
	ssize_t			 n;
	size_t			 hl;
	int			 hits = 0;

	for (;;) {
		if ((n = recv(fd, buf, sizeof(buf), 0)) == -1) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				if (getsockopt(fd, SOL_PACKET,
				    PACKET_STATISTICS, &ps, &sl) != 0 ||
				    ps.tp_drops != 0)
					return (-1);
				return (hits);
			}
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if ((size_t)n < sizeof(*ip))
			continue;
		ip = (struct iphdr *)buf;
		hl = (size_t)ip->ihl * 4;
		if (ip->version != 4 || ip->protocol != IPPROTO_TCP ||
		    hl < sizeof(*ip) || (size_t)n < hl + sizeof(*th))
			continue;
		th = (struct tcphdr *)(buf + hl);
		if ((src == 0 || ntohl(ip->saddr) == src) &&
		    ntohl(ip->daddr) == dst &&
		    ntohs(th->dest) == dport && th->syn && !th->ack)
			hits++;
	}
}

int
e2e_run(const char *const argv[])
{
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if ((fd = open("/dev/null", O_WRONLY)) >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execvp(argv[0], (char *const *)(uintptr_t)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}
