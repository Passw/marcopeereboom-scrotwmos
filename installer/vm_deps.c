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
 * What swmtool vm's commands need of the host, checked before they run:
 * root, and each program and file they exec or read, a Void package
 * each.  byol's packages (fill.c byol_base) hold all of them; a host
 * that lacks one is told its packages, never given them: the host's
 * packages are its user's (doc/design-byol-update.md).
 */

#include "installer/ct.h"
#include "lib/libsession/beneath.h"

#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VM_PATH_DEF	"/usr/local/bin:/usr/bin:/bin"	/* no PATH */

/* A program (on PATH) or a file (absolute), and its Void package. */
static const struct {
	const char	*what;
	const char	*pkg;
} vm_pkgs[] = {
	{ "chroot",			"coreutils" },
	{ "cp",				"coreutils" },
	{ "curl",			"curl" },
	{ "gpgv",			"gnupg" },
	{ "mkdir",			"coreutils" },
	{ "mke2fs",			"e2fsprogs" },
	{ "mkisofs",			"cdrtools" },
	{ "newgidmap",			"shadow" },
	{ "newuidmap",			"shadow" },
	{ "qemu-img",			"qemu-img" },
	{ "qemu-system-aarch64",	"qemu-system-aarch64" },
	{ "qemu-system-x86_64",		"qemu-system-amd64" },
	{ "sfdisk",			"util-linux" },
	{ "sh",				"dash" },
	{ "ssh",			"openssh" },
	{ "ssh-keygen",			"openssh" },
	{ "usermod",			"shadow" },
	{ "xbps-install",		"xbps" },
	{ VMO_FIRMWARE,			"qemu-firmware" },
};

/* vm_image_void.c's: img_xbps's, then the root's, the disk's, GRUB's. */
const char *const	vm_need_void[] = { "sh", "mkdir", "cp", "xbps-install",
    "usermod", "sfdisk", "mke2fs", "chroot", "qemu-img", NULL };
/* vm_image_fedora.c's: vmb_fetch, vmi_signed_sum, the disk, the install. */
const char *const	vm_need_fedora[] = { "curl", "gpgv", "qemu-img",
    "qemu-system-x86_64", NULL };
/* vm_image_openbsd.c's: fetches, root's key, the ISO, disk, vars, qemu. */
const char *const	vm_need_openbsd[] = { "curl", "ssh-keygen", "mkisofs",
    "qemu-img", "cp", "sh", "ssh", "qemu-system-x86_64", VMO_FIRMWARE,
    NULL };
/* vm create's and vm clone's disk (vm_image.c). */
const char *const	vm_need_disk[] = { "qemu-img", NULL };

static const char *
pkg_of(const char *what)
{
	size_t	i;

	for (i = 0; i < sizeof(vm_pkgs) / sizeof(vm_pkgs[0]); i++)
		if (strcmp(vm_pkgs[i].what, what) == 0)
			return (vm_pkgs[i].pkg);
	return (what);
}

/* what there: a file under root, or a program in one of path's dirs. */
static int
found(const char *what, const char *path, const char *root)
{
	struct stat	 sb;
	char		 p[PATH_MAX];
	const char	*s, *e;
	int		 len;

	if (what[0] == '/') {
		(void)snprintf(p, sizeof(p), "%s%s", root, what);
		return (stat(p, &sb) == 0 && S_ISREG(sb.st_mode));
	}
	for (s = path; ; s = e + 1) {
		e = s + strcspn(s, ":");
		len = (int)(e - s);
		if (snprintf(p, sizeof(p), "%.*s/%s", len, len ? s : ".",
		    what) < (int)sizeof(p) && stat(p, &sb) == 0 &&
		    S_ISREG(sb.st_mode) && access(p, X_OK) == 0)
			return (1);
		if (*e == '\0')
			return (0);
	}
}

int
vm_missing(const char *const *need, const char *path, const char *root,
    char *b, size_t n)
{
	const char	*pk[sizeof(vm_pkgs) / sizeof(vm_pkgs[0]) + 8];
	size_t		 np = 0, i, j, off;

	for (i = 0; need[i] != NULL; i++) {
		if (found(need[i], path, root))
			continue;
		for (j = 0; j < np && strcmp(pk[j], pkg_of(need[i])) != 0; j++)
			;
		if (j == np && np < sizeof(pk) / sizeof(pk[0]))
			pk[np++] = pkg_of(need[i]);
	}
	b[0] = '\0';
	if (np == 0)
		return (0);
	off = strlcpy(b, "vm: missing", n);
	for (i = 0; i < np && off < n; i++)
		off += snprintf(b + off, n - off, " %s", pk[i]);
	if (off < n)
		off += strlcpy(b + off, "; xbps-install -S", n - off);
	for (i = 0; i < np && off < n; i++)
		off += snprintf(b + off, n - off, " %s", pk[i]);
	return ((int)np);
}

int
vm_need(const char *const *need)
{
	const char	*path;
	char		 b[1024];

	if ((path = getenv("PATH")) == NULL)
		path = VM_PATH_DEF;
	if (vm_missing(need, path, "", b, sizeof(b)) == 0)
		return (0);
	fprintf(stderr, "%s\n", b);
	return (-1);
}

int
vm_root(const char *kind)
{
	if (geteuid() == 0)
		return (0);
	fprintf(stderr, "%s: needs root\n", kind);
	return (-1);
}

int
vm_mkdir(const char *dir)
{
	mode_t	m;
	int	rc;

	m = umask(022);
	rc = mkdir_beneath(AT_FDCWD, dir, 0755);
	(void)umask(m);
	if (rc != 0)
		warn("%s", dir);
	return (rc);
}

/*
 * buf's line at *p, *p past it: its name (n bytes), start and count.
 * 1, 2 a line to skip (blank, or a # comment), 0 at buf's end, -1 not
 * name:start:count, or past the last id (uid_t's -1 is none).  A CR
 * before its newline is no part of it.
 */
static int
subid_line(const char **p, char *name, size_t n, unsigned long long *start,
    unsigned long long *count)
{
	const char	*s = *p, *c1, *c2, *e;
	char		*end;

	if (*s == '\0')
		return (0);
	e = s + strcspn(s, "\n");
	*p = *e == '\n' ? e + 1 : e;
	if (e > s && e[-1] == '\r')
		e--;
	if (s[0] == '#' || strspn(s, " \t") >= (size_t)(e - s))
		return (2);
	if ((c1 = memchr(s, ':', (size_t)(e - s))) == NULL || c1 == s ||
	    (size_t)(c1 - s) >= n ||
	    (c2 = memchr(c1 + 1, ':', (size_t)(e - c1 - 1))) == NULL)
		return (-1);
	memcpy(name, s, (size_t)(c1 - s));
	name[c1 - s] = '\0';
	if (c1[1] < '0' || c1[1] > '9' || c2[1] < '0' || c2[1] > '9')
		return (-1);
	errno = 0;
	*start = strtoull(c1 + 1, &end, 10);
	if (errno != 0 || end != c2 || *start > UINT32_MAX)
		return (-1);
	*count = strtoull(c2 + 1, &end, 10);
	if (errno != 0 || end != e || *count == 0 ||
	    *count > UINT32_MAX - *start)
		return (-1);
	return (1);
}

/*
 * The first line of buf that [s, s + n) meets, but self's own (its name
 * self, its start s; self NULL: none): its name, start and count into
 * err.  1, or 0 when none.
 */
static int
subid_meets(const char *buf, unsigned long long s, unsigned long long n,
    const char *self, char *err, size_t errlen)
{
	unsigned long long	 ls, lc;
	const char		*p;
	char			 name[256];
	int			 r;

	for (p = buf; (r = subid_line(&p, name, sizeof(name), &ls,
	    &lc)) != 0;)
		if (r == 1 && !(self != NULL && strcmp(name, self) == 0 &&
		    ls == s) && ls < s + n && s < ls + lc) {
			snprintf(err, errlen, "%s's %llu:%llu", name, ls, lc);
			return (1);
		}
	return (0);
}

/*
 * buf's words a subordinate id file's, each line name:start:count, the
 * file not over VM_SUBID_MAX bytes, no NUL.  0, or -1 with why in err.
 */
static int
subid_check(const char *buf, size_t len, char *err, size_t errlen)
{
	unsigned long long	 s, c;
	const char		*p;
	char			 name[256];
	int			 r, line;

	if (len > VM_SUBID_MAX) {
		snprintf(err, errlen, "over %d bytes", VM_SUBID_MAX);
		return (-1);
	}
	if (memchr(buf, '\0', len) != NULL) {
		snprintf(err, errlen, "NUL in it");
		return (-1);
	}
	for (p = buf, line = 1; (r = subid_line(&p, name, sizeof(name), &s,
	    &c)) != 0; line++)
		if (r < 0) {
			snprintf(err, errlen, "line %d: not name:start:count",
			    line);
			return (-1);
		}
	return (0);
}

/*
 * [s, s + n) in the window, meeting no line of buf but its own, self's
 * at s.  0, or -1 with why in err.
 */
static int
subid_own(const char *buf, const char *self, unsigned long long s,
    unsigned long long n, unsigned long floor, unsigned long top, char *err,
    size_t errlen)
{
	char	who[300];

	if (s < floor || n < VM_RANGE_IDS || s > top || n > top - s) {
		snprintf(err, errlen, "%s %llu:%llu: not %lu ids or more from "
		    "%lu up, below %lu", self, s, n, VM_RANGE_IDS, floor, top);
		return (-1);
	}
	if (subid_meets(buf, s, n, self, who, sizeof(who))) {
		snprintf(err, errlen, "%s %llu:%llu meets %s", self, s, n, who);
		return (-1);
	}
	return (0);
}

/*
 * The lowest VM_RANGE_IDS aligned start in the window [floor, top) whose
 * VM_RANGE_IDS ids meet no line of buf into *next.  0, or -1 with why in
 * err.
 */
static int
subid_free(const char *buf, unsigned long floor, unsigned long top,
    unsigned long *next, char *err, size_t errlen)
{
	unsigned long long	b;
	char			who[300];

	for (b = (floor + VM_RANGE_IDS - 1) / VM_RANGE_IDS * VM_RANGE_IDS;
	    b + VM_RANGE_IDS <= top; b += VM_RANGE_IDS)
		if (!subid_meets(buf, b, VM_RANGE_IDS, NULL, who,
		    sizeof(who))) {
			*next = b;
			return (0);
		}
	snprintf(err, errlen, "no %lu ids free from %lu up, below %lu",
	    VM_RANGE_IDS, floor, top);
	return (-1);
}

int
vm_range_scan(const char *buf, size_t len, unsigned long *start,
    unsigned long *next, char *err, size_t errlen)
{
	unsigned long long	 s, c, rs = 0, rn = 0;
	const char		*p;
	char			 name[256];
	int			 r;

	*start = *next = 0;
	if (subid_check(buf, len, err, errlen) != 0)
		return (-1);
	for (p = buf; (r = subid_line(&p, name, sizeof(name), &s, &c)) != 0;) {
		if (r != 1 || strcmp(name, VM_RANGE) != 0)
			continue;
		if (rn != 0) {
			snprintf(err, errlen, VM_RANGE " twice");
			return (-1);
		}
		rs = s;
		rn = c;
	}
	if (rn == 0)
		return (subid_free(buf, VM_RANGE_FLOOR, VM_RANGE_TOP, next, err,
		    errlen));
	if (subid_own(buf, VM_RANGE, rs, rn, VM_RANGE_FLOOR, VM_RANGE_TOP,
	    err, errlen) != 0)
		return (-1);
	*start = rs;
	return (0);
}

/* Root's containers, unless ct_place_user makes them a user's (ct.h). */
struct ct_place	ct_at = { NULL, CT_OWNER, 0, 0, CT_DIR, CT_DIR, CT_RUN,
    CT_CGROUP, "/etc/sv", "/var/service", "/var/log" };

int
ct_range_scan(const char *buf, size_t len, const char *owner,
    unsigned long start, unsigned long *next, char *err, size_t errlen)
{
	unsigned long long	 s, c;
	const char		*p;
	char			 name[256];
	int			 r;

	if (subid_check(buf, len, err, errlen) != 0)
		return (-1);
	if (start == 0)
		return (subid_free(buf, *next > CT_RANGE_FLOOR ? *next :
		    CT_RANGE_FLOOR, CT_RANGE_TOP, next, err, errlen));
	*next = 0;
	for (p = buf; (r = subid_line(&p, name, sizeof(name), &s, &c)) != 0;)
		if (r == 1 && strcmp(name, owner) == 0 && s == start) {
			if (c != CT_RANGE_IDS) {
				snprintf(err, errlen, "%s:%lu:%llu: not "
				    "%lu ids", owner, start, c, CT_RANGE_IDS);
				return (-1);
			}
			return (subid_own(buf, owner, s, c, CT_RANGE_FLOOR,
			    CT_RANGE_TOP, err, errlen));
		}
	snprintf(err, errlen, "no %s:%lu:%lu", owner, start, CT_RANGE_IDS);
	return (-1);
}

int
ct_subid_edit(const char *buf, size_t len, const char *owner,
    unsigned long start, int add, char **out, size_t *olen)
{
	char		 line[300];
	const char	*p, *e;
	FILE		*f;
	size_t		 n, k;
	int		 had = 0;

	*out = NULL;
	n = (size_t)snprintf(line, sizeof(line), "%s:%lu:%lu", owner, start,
	    CT_RANGE_IDS);
	if ((f = open_memstream(out, olen)) == NULL)
		return (-1);
	for (p = buf; p < buf + len; p = e + (e < buf + len)) {
		e = memchr(p, '\n', (size_t)(buf + len - p));
		if (e == NULL)
			e = buf + len;
		k = (size_t)(e - p);
		if (k > 0 && p[k - 1] == '\r')
			k--;
		if (k == n && memcmp(p, line, n) == 0) {
			had = 1;
			if (!add)
				continue;
		}
		(void)fwrite(p, 1, (size_t)(e - p), f);
		(void)fputc('\n', f);
	}
	if (add && !had)
		(void)fprintf(f, "%s\n", line);
	if (fclose(f) != 0) {
		free(*out);
		*out = NULL;
		return (-1);
	}
	return (had);
}

/*
 * A line of owner's a container's range: CT_RANGE_IDS ids in the
 * window.  Retire and deny's kill take the same lines; useradd's own
 * (below the window) are the user's, never touched.
 */
static int
ct_range_line(const char *name, unsigned long long s, unsigned long long c,
    const char *owner)
{
	return (strcmp(name, owner) == 0 && c == CT_RANGE_IDS &&
	    s >= CT_RANGE_FLOOR && s < CT_RANGE_TOP);
}

int
ct_subid_retire(const char *buf, size_t len, const char *owner, char **out,
    size_t *olen)
{
	unsigned long long	 s, c;
	const char		*p, *q;
	char			 name[256];
	FILE			*f;
	size_t			 k;
	int			 r, n = 0;

	*out = NULL;
	if ((f = open_memstream(out, olen)) == NULL)
		return (-1);
	for (p = buf; p < buf + len; p = q) {
		q = p;
		if ((r = subid_line(&q, name, sizeof(name), &s, &c)) == 0)
			break;
		k = (size_t)(q - p);
		if (k > 0 && p[k - 1] == '\n')
			k--;
		if (r == 1 && ct_range_line(name, s, c, owner)) {
			(void)fputs(CT_SPENT, f);
			(void)fwrite(p + strlen(name), 1, k - strlen(name), f);
			n++;
		} else
			(void)fwrite(p, 1, k, f);
		(void)fputc('\n', f);
	}
	if (fclose(f) != 0) {
		free(*out);
		*out = NULL;
		return (-1);
	}
	return (n);
}

/* qsort's: two ranges, [0] their start, by it. */
static int
span_cmp(const void *a, const void *b)
{
	const unsigned long long	*x = a, *y = b;

	return (x[0] < y[0] ? -1 : x[0] > y[0]);
}

int
ct_subid_coalesce(const char *buf, size_t len, char **out, size_t *olen)
{
	unsigned long long	 s, c, (*sp)[2] = NULL, (*g)[2];
	const char		*p, *q;
	char			 name[256];
	FILE			*f;
	size_t			 k, n = 0, i;
	int			 r;

	*out = NULL;
	if ((f = open_memstream(out, olen)) == NULL)
		return (-1);
	for (p = buf; p < buf + len; p = q) {
		q = p;
		if ((r = subid_line(&q, name, sizeof(name), &s, &c)) == 0)
			break;
		if (r == 1 && strcmp(name, CT_SPENT) == 0) {
			if ((g = reallocarray(sp, n + 1, sizeof(*sp))) == NULL)
				goto fail;
			sp = g;
			sp[n][0] = s;
			sp[n++][1] = c;
			continue;
		}
		k = (size_t)(q - p);
		if (k > 0 && p[k - 1] == '\n')
			k--;
		(void)fwrite(p, 1, k, f);
		(void)fputc('\n', f);
	}
	if (n > 0)
		qsort(sp, n, sizeof(*sp), span_cmp);
	for (i = 0; i < n; i = k) {
		s = sp[i][0];
		c = sp[i][1];
		for (k = i + 1; k < n && sp[k][0] == s + c; k++)
			c += sp[k][1];
		(void)fprintf(f, CT_SPENT ":%llu:%llu\n", s, c);
	}
	free(sp);
	if (fclose(f) != 0) {
		free(*out);
		*out = NULL;
		return (-1);
	}
	return (0);
fail:
	free(sp);
	(void)fclose(f);
	free(*out);
	*out = NULL;
	return (-1);
}

int
ct_subid_starts(const char *buf, size_t len, const char *owner,
    unsigned long *start, int max)
{
	unsigned long long	 s, c;
	const char		*p;
	char			 name[256];
	int			 r, n = 0;

	for (p = buf; p < buf + len &&
	    (r = subid_line(&p, name, sizeof(name), &s, &c)) != 0;)
		if (r == 1 && ct_range_line(name, s, c, owner)) {
			if (n == max)
				return (-1);
			start[n++] = (unsigned long)s;
		}
	return (n);
}

/* lock's word a pid no process has now: 1, else 0. */
static int
subid_lock_stale(const char *lock)
{
	char	b[CT_LOCK_PID], *e;
	ssize_t	n;
	long	pid;
	int	fd;

	if ((fd = open(lock, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	b[n] = '\0';
	errno = 0;
	pid = strtol(b, &e, 10);
	return (errno == 0 && e != b && (*e == '\0' || *e == '\n') &&
	    pid > 0 && kill((pid_t)pid, 0) != 0 && errno == ESRCH);
}

/*
 * tmp linked to lock, a stale one removed first, under sfd's flock:
 * two swmtools that saw one stale lock remove it once, never the
 * other's new one.  link's 0, or -1 with errno.
 */
static int
subid_lock_link(int sfd, const char *tmp, const char *lock)
{
	int	rc, e;

	while (flock(sfd, LOCK_EX) != 0)
		if (errno != EINTR)
			return (-1);
	rc = link(tmp, lock);
	e = errno;
	if (rc != 0 && e == EEXIST && subid_lock_stale(lock)) {
		(void)unlink(lock);
		rc = link(tmp, lock);
		e = errno;
	}
	(void)flock(sfd, LOCK_UN);
	errno = e;
	return (rc);
}

int
ct_subid_lock(const char *file)
{
	static const struct timespec	nap = { 0, CT_LOCK_NAP_MS * 1000000L };
	char				tmp[PATH_MAX], lock[PATH_MAX];
	char				own[PATH_MAX], pid[CT_LOCK_PID];
	int				fd, sfd = -1, i, rc = -1;

	(void)snprintf(tmp, sizeof(tmp), "%s.%ld", file, (long)getpid());
	(void)snprintf(lock, sizeof(lock), "%s.lock", file);
	(void)snprintf(own, sizeof(own), "%s" CT_LOCK_OWN, file);
	(void)snprintf(pid, sizeof(pid), "%ld", (long)getpid());
	(void)unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("%s", tmp);
		return (-1);
	}
	if (write(fd, pid, strlen(pid)) != (ssize_t)strlen(pid)) {
		warn("%s", tmp);
		(void)close(fd);
		goto out;
	}
	if (close(fd) != 0) {
		warn("%s", tmp);
		goto out;
	}
	if ((sfd = open(own, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
	    0600)) < 0) {
		warn("%s", own);
		goto out;
	}
	for (i = 0; (rc = subid_lock_link(sfd, tmp, lock)) != 0 &&
	    errno == EEXIST && i < CT_LOCK_TRIES; i++)
		(void)nanosleep(&nap, NULL);
	if (rc != 0 && errno == EEXIST)
		warnx("%s: held by another useradd, usermod or swmtool: try "
		    "again", lock);
	else if (rc != 0)
		warn("%s", lock);
out:
	if (sfd >= 0)
		(void)close(sfd);
	(void)unlink(tmp);
	return (rc);
}

void
ct_subid_unlock(const char *file)
{
	char	lock[PATH_MAX];

	(void)snprintf(lock, sizeof(lock), "%s.lock", file);
	(void)unlink(lock);
}

/* n big-endian bytes at p. */
static uint64_t
be_of(const unsigned char *p, int n)
{
	uint64_t	v = 0;
	int		i;

	for (i = 0; i < n; i++)
		v = v << 8 | p[i];
	return (v);
}

/*
 * The fields read, qcow2's spec: magic at 0, version at 4, the backing
 * file's offset at 8 and length at 16, the virtual size at 24; from
 * version 3 the incompatible features at 72, QCOW2_DATA_FILE among them.
 */
int
vm_qcow2_head(int fd, char *backing, size_t n, int *data, uint64_t *size)
{
	unsigned char	h[QCOW2_HEAD];
	uint64_t	off, inc = 0;
	uint32_t	len;
	ssize_t		r;

	if ((r = pread(fd, h, sizeof(h), 0)) < QCOW2_HEAD_V2 ||
	    memcmp(h, QCOW2_MAGIC, 4) != 0)
		return (-1);
	if (be_of(h + 4, 4) >= 3) {
		if (r < QCOW2_HEAD)
			return (-1);
		inc = be_of(h + 72, 8);
	}
	off = be_of(h + 8, 8);
	len = (uint32_t)be_of(h + 16, 4);
	if (len >= n || (len > 0 && pread(fd, backing, len, (off_t)off) !=
	    (ssize_t)len))
		return (-1);
	backing[len] = '\0';
	*data = (inc & QCOW2_DATA_FILE) != 0;
	*size = be_of(h + 24, 8);
	return (0);
}

int
vm_keep_arg(int *argc, char ***argv)
{
	if (*argc != 2 || (strcmp((*argv)[0], "-k") != 0 &&
	    strcmp((*argv)[1], "-k") != 0))
		return (0);
	if (strcmp((*argv)[0], "-k") == 0)
		(*argv)++;
	(*argc)--;
	return (1);
}

/* The value of text's line that starts with key, into b (n bytes): 0, -1. */
static int
words_of(const char *text, const char *key, char *b, size_t n)
{
	const char	*l;
	size_t		 k = strlen(key), len;

	for (l = text; *l != '\0'; l += len + (l[len] == '\n')) {
		len = strcspn(l, "\n");
		if (len >= k && strncmp(l, key, k) == 0) {
			if (len - k >= n)
				return (-1);
			memcpy(b, l + k, len - k);
			b[len - k] = '\0';
			return (0);
		}
	}
	return (-1);
}

int
ct_pid1_words(const char *name, const char *cg, const char *st, uid_t uid,
    pid_t ppid)
{
	unsigned long	r, e;
	char		b[256], want[256];

	/* The place's cgroup as the root's cgroup namespace names it. */
	(void)snprintf(want, sizeof(want), "%.*s/%.*s/ct", CT_PLACE_PATH,
	    ct_at.cgroup + sizeof("/sys/fs/cgroup") - 1, VM_NAME_MAX, name);
	if (words_of(cg, "0::", b, sizeof(b)) != 0 || strcmp(b, want) != 0)
		return (0);
	if (words_of(st, "Uid:", b, sizeof(b)) != 0 ||
	    sscanf(b, "%lu %lu", &r, &e) != 2 || r != (unsigned long)uid ||
	    e != (unsigned long)uid)
		return (0);
	if (ppid == 0)
		return (1);
	return (words_of(st, "PPid:", b, sizeof(b)) == 0 &&
	    strtol(b, NULL, 10) == (long)ppid);
}

/* /proc/<pid>/<file>'s text into b (n bytes, ended): 0, or -1. */
static int
proc_text(pid_t pid, const char *file, char *b, size_t n)
{
	char	p[64];
	ssize_t	r;
	int	fd;

	(void)snprintf(p, sizeof(p), "/proc/%d/%s", (int)pid, file);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	r = read(fd, b, n - 1);
	(void)close(fd);
	if (r < 0)
		return (-1);
	b[r] = '\0';
	return (0);
}

int
ct_pid1_is(const char *name, pid_t pid, uid_t uid, pid_t ppid)
{
	char	cg[1024], st[4096];

	return (pid > 1 && proc_text(pid, "cgroup", cg, sizeof(cg)) == 0 &&
	    proc_text(pid, "status", st, sizeof(st)) == 0 &&
	    ct_pid1_words(name, cg, st, uid, ppid));
}

int
ct_pid1_open(const char *name, pid_t pid, uid_t uid, pid_t run,
    const char *file, int flags)
{
	char	p[64];
	int	pfd, fd = -1;

	(void)snprintf(p, sizeof(p), "/proc/%d/%s", (int)pid, file);
	if ((pfd = (int)syscall(SYS_pidfd_open, pid, 0)) < 0 ||
	    !ct_pid1_is(name, pid, uid, run) ||
	    (fd = open(p, flags | O_CLOEXEC)) < 0 ||
	    syscall(SYS_pidfd_send_signal, pfd, 0, NULL, 0) != 0) {
		warnx("%s: pid %d: not pid 1", name, (int)pid);
		if (fd >= 0)
			(void)close(fd);
		fd = -1;
	}
	if (pfd >= 0)
		(void)close(pfd);
	return (fd);
}
