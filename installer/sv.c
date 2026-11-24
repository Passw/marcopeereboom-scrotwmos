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
 * The guests runit runs, swmtool vm's and swmtool ct's: each one a
 * service, /etc/sv/<kind>-<name>, whose run is `swmtool <kind> run
 * <name>` in the foreground: runsv is its parent and starts it again
 * after a crash.  It is linked in /var/service once started; its down
 * file, there unless enabled, keeps runsv from starting it at boot.
 *
 * A temporary one (--temp) has its service in <run>/<name>.sv, a
 * tmpfs's, linked as <kind>-<name>.temp, with a down file and started
 * once (no restart after a crash); its finish removes the link, so the
 * service goes when the guest stops, and a boot finds none.
 *
 * The console: <run>/<name>/console, a socket of the kind's user (qemu's
 * chardev, a container's pty), relayed to this terminal.
 */

#include "installer/sv.h"
#include "lib/libcompat/rw.h"

#include <sys/fsuid.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SV_CONSOLE_ESC	0x1d	/* Ctrl-] */
#define SV_CON_TTY	256	/* bytes a terminal's POLLOUT takes (n_tty) */
#define SV_DOWN		"down"	/* a service's down file */
#define SV_OK_MODE	0602	/* supervise/ok: root reads, all may write */

/* runit's status file (runsv.c update_status): 20 bytes. */
#define SV_STATUS_LEN	20
#define TAI_UNIX	4611686018427387914ULL	/* 2^62 + 10 */

void
sv_dir(const struct sv_kind *k, char *b, size_t n, const char *name,
    int temp)
{
	if (temp)
		(void)snprintf(b, n, "%s/%s.sv", k->run, name);
	else
		(void)snprintf(b, n, "%s/%s-%s", k->sv, k->kind, name);
}

void
sv_link_path(const struct sv_kind *k, char *b, size_t n, const char *name,
    int temp)
{
	(void)snprintf(b, n, "%s/%s-%s%s", k->service, k->kind, name,
	    temp ? ".temp" : "");
}

void
sv_down_path(const struct sv_kind *k, char *b, size_t n, const char *name,
    int temp)
{
	char	dir[SV_PATH];

	sv_dir(k, dir, sizeof(dir), name, temp);
	(void)snprintf(b, n, "%s/" SV_DOWN, dir);
}

/*
 * path's bytes, max at most, into *buf (malloc'd, NUL ended).  0; 1 when
 * there is none (ENOENT), unsaid; or -1 said.
 */
int
vm_file_read(const char *path, size_t max, char **buf, size_t *len)
{
	int	fd;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		if (errno == ENOENT)
			return (1);
		warn("%s", path);
		return (-1);
	}
	return (vm_fd_read(fd, path, max, buf, len));
}

int
vm_fd_read(int fd, const char *path, size_t max, char **buf, size_t *len)
{
	ssize_t	r;
	size_t	n = 0;
	char	*b;

	if ((b = malloc(max + 1)) == NULL) {
		warn("malloc");
		(void)close(fd);
		return (-1);
	}
	while (n <= max && (r = read(fd, b + n, max + 1 - n)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			warn("%s", path);
			goto fail;
		}
		n += (size_t)r;
	}
	if (n > max) {
		warnx("%s: over %zu bytes", path, max);
		goto fail;
	}
	(void)close(fd);
	b[n] = '\0';
	*buf = b;
	*len = n;
	return (0);
fail:
	free(b);
	(void)close(fd);
	return (-1);
}

int
sv_yaml_read(const struct sv_kind *k, const char *name, char **buf,
    size_t *len, char *file, size_t fn)
{
	int	rc;

	(void)snprintf(file, fn, "%s/%s.yaml", k->dir, name);
	if ((rc = vm_file_read(file, VM_CONF_MAX, buf, len)) == 1)
		errno = ENOENT;
	return (rc == 0 ? 0 : -1);
}

long long
sv_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void
sv_nap_ms(long ms)
{
	struct timespec	ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

/*
 * Does a runsv hold the service at link?  Its supervise/ok, a FIFO, is
 * open for reading while runsv runs (runsv keeps one there), so an open
 * to write it does not fail with ENXIO; a status left by a runsv gone (a
 * boot since) has no reader.  ok is SV_OK_MODE (sv_supervise_open):
 * every user may open it to write, none but root to read, so no user's
 * process holds it.  1 or 0, or -1 (errno) when this user cannot know:
 * an ok from before sv_supervise_open, root's alone.
 */
static int
sv_held(const char *link)
{
	char	p[PATH_MAX];
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/supervise/ok", link);
	if ((fd = open(p, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
		return (errno == EACCES || errno == EPERM ? -1 : 0);
	(void)close(fd);
	return (1);
}

int
sv_status(const char *link, struct sv *s)
{
	unsigned char	b[SV_STATUS_LEN];
	char		p[PATH_MAX];
	uint64_t	tai = 0;
	int		fd, i;
	ssize_t		r;

	memset(s, 0, sizeof(*s));
	if ((i = sv_held(link)) <= 0)
		return (i - 1);
	(void)snprintf(p, sizeof(p), "%s/supervise/status", link);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	r = read(fd, b, sizeof(b));
	(void)close(fd);
	if (r != (ssize_t)sizeof(b))
		return (-1);
	for (i = 0; i < 8; i++)
		tai = tai << 8 | b[i];
	s->pid = (pid_t)((uint32_t)b[12] | (uint32_t)b[13] << 8 |
	    (uint32_t)b[14] << 16 | (uint32_t)b[15] << 24);
	s->up = b[19] != 0 && s->pid != 0;
	s->since = tai > TAI_UNIX ? (time_t)(tai - TAI_UNIX) : 0;
	return (0);
}

int
sv_ctl(const char *link, char c)
{
	char	p[PATH_MAX];
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/supervise/control", link);
	if ((fd = open(p, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0) {
		warn("%s", p);
		return (-1);
	}
	if (write(fd, &c, 1) != 1) {
		warn("%s", p);
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	return (0);
}

int
sv_wait_held(const char *link, int held, int secs)
{
	int	i;

	for (i = 0; i < secs * 10; i++) {
		if (sv_held(link) == held)
			return (0);
		sv_nap_ms(100);
	}
	return (-1);
}

int
sv_wait_down(const char *link, int secs)
{
	struct sv	s;
	int		i, rc;

	for (i = 0; i < secs * 10; i++) {
		if ((rc = sv_status(link, &s)) == -1 || (rc == 0 && !s.up))
			return (0);
		sv_nap_ms(100);
	}
	return (-1);
}

/* words, a file of the service's at dir.  0, or -1 said. */
static int
sv_file(const char *dir, const char *name, const char *words, mode_t mode)
{
	char	p[PATH_MAX], t[PATH_MAX];
	size_t	n = strlen(words);
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, name);
	(void)snprintf(t, sizeof(t), "%s/.%s.new", dir, name);
	(void)unlink(t);
	if ((fd = open(t, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, mode)) < 0) {
		warn("%s", t);
		return (-1);
	}
	if (write(fd, words, n) != (ssize_t)n || fchmod(fd, mode) != 0 ||
	    close(fd) != 0) {
		warn("%s", t);
		(void)unlink(t);
		return (-1);
	}
	if (rename(t, p) != 0) {
		warn("%s", p);
		(void)unlink(t);
		return (-1);
	}
	return (0);
}

/* The down file laid in dir, a service (sv_dir's). */
static int
sv_down(const char *dir)
{
	return (sv_file(dir, SV_DOWN, "", 0644));
}

int
sv_supervise_open(int dfd)
{
	struct stat	sb;
	int		fd;

	if (mkdirat(dfd, "supervise", 0755) != 0 && errno != EEXIST)
		return (-1);
	if ((fd = openat(dfd, "supervise", O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (fchmod(fd, 0755) != 0 || (mkfifoat(fd, "ok", SV_OK_MODE) != 0 &&
	    errno != EEXIST) || fstatat(fd, "ok", &sb,
	    AT_SYMLINK_NOFOLLOW) != 0)
		goto fail;
	if (!S_ISFIFO(sb.st_mode)) {
		errno = EEXIST;
		goto fail;
	}
	/* supervise is root's: no one swaps ok between the check and this. */
	if (fchmodat(fd, "ok", SV_OK_MODE, 0) != 0)
		goto fail;
	return (close(fd));
fail:
	(void)close(fd);
	return (-1);
}

/*
 * The installed swmtool (k->swmtool, root's own), never the path of the
 * one running now: a build tree's, or one replaced since.  Its
 * supervise made before runsv's (sv_supervise_open).
 */
int
sv_lay(const struct sv_kind *k, const char *name, int temp)
{
	char	dir[SV_PATH], link[SV_PATH], ctl[PATH_MAX], logd[PATH_MAX];
	char	*run = NULL, *fin = NULL, *term = NULL, *log = NULL;
	char	*done = NULL;
	int	dfd, rc = -1;

	sv_dir(k, dir, sizeof(dir), name, temp);
	sv_link_path(k, link, sizeof(link), name, temp);
	if (temp && mkdir(k->run, 0755) != 0 && errno != EEXIST) {
		warn("%s", k->run);
		return (-1);
	}
	(void)snprintf(ctl, sizeof(ctl), "%s/control", dir);
	(void)snprintf(logd, sizeof(logd), "%s/log", dir);
	if ((mkdir(dir, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(logd, 0755) != 0 && errno != EEXIST) ||
	    (k->term && mkdir(ctl, 0755) != 0 && errno != EEXIST)) {
		warn("%s", dir);
		return (-1);
	}
	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", dir);
		return (-1);
	}
	if (sv_supervise_open(dfd) != 0) {
		warn("%s/supervise", dir);
		(void)close(dfd);
		return (-1);
	}
	(void)close(dfd);
	/* With k->finish, `swmtool <kind> finish <name>` when it stops. */
	if (k->finish && asprintf(&done, "%s %s finish %s\n", k->swmtool,
	    k->kind, name) < 0) {
		warn("asprintf");
		return (-1);
	}
	if (asprintf(&run, "#!/bin/sh\n# scrotwmos: swmtool %s, %s\n"
	    "exec 2>&1\nexec %s %s run %s%s\n", k->kind, name, k->swmtool,
	    k->kind, temp ? "--temp " : "", name) < 0 || (temp &&
	    asprintf(&fin, "#!/bin/sh\n# scrotwmos: a temporary guest's "
	    "service goes when it stops.\n%sexec rm -f %s\n",
	    done != NULL ? done : "", link) < 0) || (!temp && done != NULL &&
	    asprintf(&fin, "#!/bin/sh\n# scrotwmos: what its run left goes "
	    "when it stops.\nexec %s", done) < 0) ||
	    (k->term && asprintf(&term, "#!/bin/sh\n# scrotwmos: runit's "
	    "TERM is the guest's power button.\nexec %s %s term %s\n",
	    k->swmtool, k->kind, name) < 0) ||
	    asprintf(&log, "#!/bin/sh\nmkdir -p %s/%s-%s%s\nexec svlogd -tt "
	    "%s/%s-%s%s\n", k->log, k->kind, name, temp ? ".temp" : "", k->log,
	    k->kind, name, temp ? ".temp" : "") < 0) {
		warn("asprintf");
		goto out;
	}
	if (sv_file(dir, "run", run, 0755) != 0 ||
	    sv_file(logd, "run", log, 0755) != 0 ||
	    (k->term && sv_file(ctl, "t", term, 0755) != 0) ||
	    (fin != NULL && sv_file(dir, "finish", fin, 0755) != 0) ||
	    (temp && sv_down(dir) != 0))
		goto out;
	rc = 0;
out:
	free(run);
	free(fin);
	free(term);
	free(log);
	free(done);
	return (rc);
}

/*
 * name's service (temp: its temporary one) held by runit: linked in the
 * service directory, a down file first when it is new (a link alone
 * would start it), and waited for.  0, or -1 said.
 */
static int
sv_link(const struct sv_kind *k, const char *name, int temp)
{
	struct stat	sb;
	char		dir[SV_PATH], link[SV_PATH], tmp[SV_PATH + 8];
	char		down[PATH_MAX], *slash;
	int		up = 0;

	sv_dir(k, dir, sizeof(dir), name, temp);
	sv_link_path(k, link, sizeof(link), name, temp);
	if (lstat(link, &sb) != 0) {
		if (sv_down(dir) != 0)
			return (-1);
		if (symlink(dir, link) != 0) {
			warn("%s", link);
			return (-1);
		}
	} else if (sv_held(link) == 0) {
		/*
		 * A link runsvdir saw while its target was missing it does
		 * not take again: a new one renamed over it (a dot name
		 * runsvdir skips first), never a gap a scan could see.
		 */
		slash = strrchr(link, '/');
		(void)snprintf(tmp, sizeof(tmp), "%.*s/.%s.new",
		    (int)(slash - link), link, slash + 1);
		(void)unlink(tmp);
		/*
		 * Down while its runsv comes, as a new link's; an enabled
		 * one's down file goes again once it is held: it still
		 * starts at boot.
		 */
		sv_down_path(k, down, sizeof(down), name, temp);
		up = access(down, F_OK) != 0;
		if (sv_down(dir) != 0)
			return (-1);
		if (symlink(dir, tmp) != 0 || rename(tmp, link) != 0) {
			warn("%s", link);
			(void)unlink(tmp);
			return (-1);
		}
	}
	if (sv_wait_held(link, 1, SV_WAIT_S) != 0) {
		warnx("%s: no runsv", link);
		return (-1);
	}
	if (up && unlink(down) != 0 && errno != ENOENT) {
		warn("%s", down);
		return (-1);
	}
	return (0);
}

/* nftw's: a service's entry removed, its files before its directories. */
static int
sv_rm_entry(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
	(void)sb;
	(void)flag;
	(void)f;
	if (remove(p) != 0) {
		warn("%s", p);
		return (-1);
	}
	return (0);
}

/* name's service, or its temporary one, unlinked, waited for, gone. */
static int
sv_remove_one(const struct sv_kind *k, const char *name, int temp)
{
	struct stat	sb;
	char		dir[SV_PATH], link[SV_PATH];

	sv_dir(k, dir, sizeof(dir), name, temp);
	sv_link_path(k, link, sizeof(link), name, temp);
	if (lstat(link, &sb) == 0) {
		if (unlink(link) != 0) {
			warn("%s", link);
			return (-1);
		}
		/* runsvdir's scan stops its runsv, which lets go. */
		if (sv_wait_held(dir, 0, SV_WAIT_S) != 0) {
			warnx("%s: runsv holds on", dir);
			return (-1);
		}
	} else if (errno != ENOENT) {
		warn("%s", link);
		return (-1);
	}
	if (lstat(dir, &sb) != 0) {
		if (errno == ENOENT)
			return (0);
		warn("%s", dir);
		return (-1);
	}
	return (nftw(dir, sv_rm_entry, 8, FTW_DEPTH | FTW_PHYS) == 0 ? 0 : -1);
}

int
sv_remove(const struct sv_kind *k, const char *name)
{
	return (sv_remove_one(k, name, 0) != 0 ||
	    sv_remove_one(k, name, 1) != 0 ? -1 : 0);
}

int
sv_up(const struct sv_kind *k, const char *name, int *temp, struct sv *s)
{
	char	link[SV_PATH];
	int	rc, e = 0;

	for (*temp = 1; *temp >= 0; (*temp)--) {
		sv_link_path(k, link, sizeof(link), name, *temp);
		if ((rc = sv_status(link, s)) == 0 && s->up)
			return (1);
		if (rc == -2)
			e = errno;
	}
	*temp = 0;
	memset(s, 0, sizeof(*s));
	if (e != 0) {
		errno = e;
		return (-1);
	}
	return (0);
}

int
sv_start(const struct sv_kind *k, const char *name, int temp)
{
	struct sv	s;
	char		dir[SV_PATH], link[SV_PATH];
	int		t, up;

	if ((up = sv_up(k, name, &t, &s)) < 0) {
		warn("%s", name);
		return (-1);
	}
	if (up) {
		if (t == temp) {
			printf("%s: up, pid %ld\n", name, (long)s.pid);
			return (1);
		}
		warnx("%s: up%s", name, t ? ", temp" : "");
		return (-1);
	}
	sv_dir(k, dir, sizeof(dir), name, temp);
	sv_link_path(k, link, sizeof(link), name, temp);
	/* A temporary guest's last service let go of before the next. */
	if (temp && sv_wait_held(dir, 0, SV_WAIT_S) != 0) {
		warnx("%s: last runsv holds on", dir);
		return (-1);
	}
	if (sv_lay(k, name, temp) != 0 || sv_link(k, name, temp) != 0 ||
	    sv_ctl(link, temp ? 'o' : 'u') != 0)
		return (-1);
	return (0);
}

int
sv_enable(const struct sv_kind *k, const char *name, int on)
{
	char	dir[SV_PATH], down[PATH_MAX];

	sv_dir(k, dir, sizeof(dir), name, 0);
	sv_down_path(k, down, sizeof(down), name, 0);
	if (!on) {
		if (access(dir, F_OK) == 0 && sv_down(dir) != 0)
			return (1);
		printf("%s: autostart off\n", name);
		return (0);
	}
	if (sv_lay(k, name, 0) != 0 || sv_link(k, name, 0) != 0)
		return (1);
	if (unlink(down) != 0 && errno != ENOENT) {
		warn("%s", down);
		return (1);
	}
	printf("%s: autostart on\n", name);
	return (0);
}

/* A YAML's name, <name>.yaml. */
static int
is_yaml(const struct dirent *d)
{
	size_t	n = strlen(d->d_name);
	char	name[VM_NAME_MAX + 1];

	if (n <= 5 || n - 5 > VM_NAME_MAX ||
	    strcmp(d->d_name + n - 5, ".yaml") != 0)
		return (0);
	memcpy(name, d->d_name, n - 5);
	name[n - 5] = '\0';
	return (vm_name_ok(name));
}

int
sv_scan(const struct sv_kind *k, struct vm_name **names)
{
	struct dirent	**d = NULL;
	int		  n, i;

	*names = NULL;
	if ((n = scandir(k->dir, &d, is_yaml, alphasort)) < 0) {
		if (errno != ENOENT) {
			warn("%s", k->dir);
			return (-1);
		}
		return (0);
	}
	if (n > 0 && (*names = calloc((size_t)n, sizeof(**names))) == NULL)
		warn("calloc");
	for (i = 0; i < n; i++) {
		if (*names != NULL)
			(void)snprintf((*names)[i].s, sizeof((*names)[i].s),
			    "%.*s", (int)strlen(d[i]->d_name) - 5,
			    d[i]->d_name);
		free(d[i]);
	}
	free(d);
	return (n > 0 && *names == NULL ? -1 : n);
}

enum vm_state
sv_state(const struct sv_kind *k, const char *name, pid_t *pid,
    time_t *since)
{
	struct sv	s;
	int		temp, up;

	*pid = 0;
	*since = 0;
	if ((up = sv_up(k, name, &temp, &s)) <= 0)
		return (up < 0 ? VM_UNKNOWN : VM_DOWN);
	*pid = s.pid;
	*since = s.since;
	return (temp ? VM_TEMP : VM_UP);
}

/*
 * Does name start with the box, as sv_enable and its disable leave it:
 * its service linked, no down file?  "on", "off" (the down file), "-"
 * (not linked: never enabled, or a --temp run's alone) or "?" when this
 * user cannot read them.
 */
const char *
sv_boot(const struct sv_kind *k, const char *name)
{
	struct stat	sb;
	char		link[SV_PATH], down[PATH_MAX];

	sv_link_path(k, link, sizeof(link), name, 0);
	if (stat(link, &sb) != 0)
		return (errno == ENOENT || errno == ENOTDIR ? "-" : "?");
	sv_down_path(k, down, sizeof(down), name, 0);
	if (lstat(down, &sb) == 0)
		return ("off");
	return (errno == ENOENT ? "on" : "?");
}

/*
 * A unix socket at path, connected.  fd, or -1 (errno).
 *
 * path is in <run>/<name>, its user's (user's for name): that user may
 * swap any name there for a symlink, and connect(2) follows one, so a
 * check of the path before it (lstat) proves nothing.  Root connects as
 * that user instead: its fs ids that user's (setfsuid, setfsgid, which
 * drop root's DAC override while they are not 0), its groups that user's
 * alone, for the connect, then root's again.  A symlink swapped in
 * reaches only a socket that user may reach, never root's.  Not root:
 * its own ids, which a symlink lends nothing.
 */
int
sock_open(const char *path, int nonblock,
    int (*user)(const char *, uid_t *, gid_t *), const char *name)
{
	struct sockaddr_un	 sun;
	gid_t			*was = NULL;
	uid_t			 uid;
	gid_t			 gid;
	int			 fd, n = 0, rc, e;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlcpy(sun.sun_path, path, sizeof(sun.sun_path)) >=
	    sizeof(sun.sun_path)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	if (geteuid() == 0) {
		if (user(name, &uid, &gid) != 0) {
			errno = EPERM;
			return (-1);
		}
		if ((n = getgroups(0, NULL)) < 0 ||
		    (was = calloc((size_t)n + 1, sizeof(*was))) == NULL ||
		    getgroups(n, was) != n || setgroups(1, &gid) != 0) {
			free(was);
			return (-1);
		}
		(void)setfsgid(gid);
		(void)setfsuid(uid);
	}
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC |
	    (nonblock ? SOCK_NONBLOCK : 0), 0)) < 0)
		rc = -1;
	else if (was != NULL && ((uid_t)setfsuid(uid) != uid ||
	    (gid_t)setfsgid(gid) != gid)) {
		rc = -1;
		errno = EPERM;
	} else
		rc = connect(fd, (struct sockaddr *)&sun, sizeof(sun));
	e = errno;
	if (was != NULL) {
		(void)setfsuid(0);
		(void)setfsgid(getegid());
		if (setgroups((size_t)n, was) != 0)
			err(1, "setgroups");
		free(was);
	}
	if (rc != 0) {
		if (fd >= 0)
			(void)close(fd);
		errno = e;
		return (-1);
	}
	return (fd);
}

static volatile sig_atomic_t	con_quit;

static void
con_sig(int sig)
{
	if (sig != SIGWINCH)
		con_quit = 1;
}

/* One way of the console's: bytes read, their write waiting. */
struct con_buf {
	char	b[4096];
	size_t	n;
};

/*
 * One write of what cb holds, max bytes at most, to fd; the rest stays.
 * 0 (EINTR and EAGAIN too: the next poll), or -1, fd closed or failed.
 */
static int
con_flush(int fd, struct con_buf *cb, size_t max)
{
	ssize_t	w;

	if ((w = write(fd, cb->b, cb->n < max ? cb->n : max)) < 0)
		return (errno == EINTR || errno == EAGAIN ? 0 : -1);
	memmove(cb->b, cb->b + w, cb->n - (size_t)w);
	cb->n -= (size_t)w;
	return (0);
}

/*
 * fd, a console's socket or a pty's master, and this terminal, each to
 * the other: in (-1: none) read to fd, fd's bytes to out.  in, when a
 * terminal, raw, and as it was again on every way out: with SV_RELAY_ESC,
 * Ctrl-]; the end of input; fd closed; a signal.  A window's new size
 * has nowhere to go (a socket carries bytes alone): SIGWINCH is taken
 * and the relay goes on.
 *
 * No write waits outside the loop's one poll: each way's bytes wait in
 * a con_buf for their fd's POLLOUT.  fd is non-blocking; the terminal
 * is not ours to change, so it is written SV_CON_TTY bytes a POLLOUT,
 * what a terminal's POLLOUT has room for, and any write a signal breaks
 * ends the relay.  in is always read: Ctrl-] is always seen, and what
 * the guest does not take past a full buffer is dropped.  0, or 1 said.
 */
int
sv_relay(int fd, const char *name, int in, int out, int flags)
{
	struct sigaction	 sa;
	struct termios		 was, raw;
	struct pollfd		 pfd[3];
	struct con_buf		*cin, *cout;
	const char		*why = "left";
	char			 b[4096], *esc;
	size_t			 n;
	ssize_t			 r;
	int			 tty, closed = 0, hup = 0, rc = 0;

	if (fcntl(fd, F_SETFL, O_NONBLOCK) != 0 ||
	    (cin = calloc(2, sizeof(*cin))) == NULL) {
		warn("%s", name);
		return (1);
	}
	cout = cin + 1;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = con_sig;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGHUP, &sa, NULL);
	(void)sigaction(SIGQUIT, &sa, NULL);
	(void)sigaction(SIGWINCH, &sa, NULL);
	(void)signal(SIGPIPE, SIG_IGN);
	tty = in >= 0 && isatty(in) && tcgetattr(in, &was) == 0;
	if (tty) {
		raw = was;
		cfmakeraw(&raw);
		if (tcsetattr(in, TCSAFLUSH, &raw) != 0)
			tty = 0;
	}
	if (flags & SV_RELAY_ESC) {
		(void)snprintf(b, sizeof(b), "console %s: Ctrl-] leaves\r\n",
		    name);
		(void)write_exact(STDERR_FILENO, b, strlen(b), &con_quit);
	}
	pfd[0].fd = in;
	pfd[0].events = POLLIN;
	pfd[2].events = POLLOUT;
	while (!con_quit) {
		/* fd gone, its last bytes out first. */
		if (closed && cout->n == 0) {
			why = "closed";
			break;
		}
		pfd[1].events = (cout->n == 0 ? POLLIN : 0) |
		    (cin->n > 0 && !hup ? POLLOUT : 0);
		/* Hung up, bytes still to read: no poll till out has room. */
		pfd[1].fd = closed || (hup && pfd[1].events == 0) ? -1 : fd;
		pfd[2].fd = cout->n > 0 ? out : -1;
		if (poll(pfd, 3, -1) < 0) {
			if (errno == EINTR)
				continue;
			why = "poll failed";
			rc = 1;
			break;
		}
		/* A pty's master hung up says POLLHUP alone: read its EIO. */
		if ((pfd[1].events & POLLIN) &&
		    (pfd[1].revents & (POLLIN | POLLHUP | POLLERR))) {
			if ((r = read(fd, cout->b, sizeof(cout->b))) > 0)
				cout->n = (size_t)r;
			else if (r == 0 || (errno != EINTR &&
			    errno != EAGAIN))
				closed = 1;
		}
		/*
		 * A hang up is no end of its bytes: read on till its EOF, the
		 * guest's last bytes to the terminal.  What it is sent goes.
		 */
		if (pfd[1].revents & POLLNVAL)
			closed = 1;
		else if ((pfd[1].revents & (POLLHUP | POLLERR)) ||
		    ((pfd[1].revents & POLLOUT) && con_flush(fd, cin,
		    cin->n) != 0)) {
			hup = 1;
			cin->n = 0;
		}
		if (pfd[2].revents & (POLLERR | POLLHUP | POLLNVAL) ||
		    ((pfd[2].revents & POLLOUT) && con_flush(out, cout,
		    SV_CON_TTY) != 0)) {
			why = "output closed";
			break;
		}
		if (in < 0 || pfd[0].revents == 0)
			continue;
		if ((r = read(in, b, sizeof(b))) <= 0) {
			if (r < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			break;
		}
		esc = flags & SV_RELAY_ESC ? memchr(b, SV_CONSOLE_ESC,
		    (size_t)r) : NULL;
		n = esc != NULL ? (size_t)(esc - b) : (size_t)r;
		if (n > sizeof(cin->b) - cin->n)
			n = sizeof(cin->b) - cin->n;
		memcpy(cin->b + cin->n, b, n);
		cin->n += n;
		if (esc != NULL) {
			if (!closed && !hup)
				(void)con_flush(fd, cin, cin->n);
			break;
		}
	}
	if (tty)
		(void)tcsetattr(in, TCSAFLUSH, &was);
	free(cin);
	if (flags & SV_RELAY_ESC)
		fprintf(stderr, "\nconsole %s: %s\n", name, why);
	return (rc);
}

int
sv_console(const struct sv_kind *k, const char *name)
{
	char	p[PATH_MAX];
	int	fd, rc;

	(void)snprintf(p, sizeof(p), "%s/%s/console", k->run, name);
	if ((fd = sock_open(p, 0, k->user, name)) < 0) {
		warn("%s", p);
		return (1);
	}
	rc = sv_relay(fd, name, STDIN_FILENO, STDOUT_FILENO, SV_RELAY_ESC);
	(void)close(fd);
	return (rc);
}

int
sv_user(const char *user, uid_t *uid, gid_t *gid)
{
	struct passwd	*pw;

	if ((pw = getpwnam(user)) == NULL) {
		warnx("no user %s", user);
		return (-1);
	}
	if (pw->pw_uid == 0) {
		warnx("user %s: root", user);
		return (-1);
	}
	*uid = pw->pw_uid;
	*gid = pw->pw_gid;
	return (0);
}

int
sv_become(uid_t uid, gid_t gid, const gid_t *group)
{
	if (setgroups(group != NULL ? 1 : 0, group) != 0 ||
	    setresgid(gid, gid, gid) != 0 || setresuid(uid, uid, uid) != 0) {
		warn("uid %lu", (unsigned long)uid);
		return (-1);
	}
	if (setuid(0) == 0) {
		warnx("uid %lu: root again", (unsigned long)uid);
		return (-1);
	}
	return (0);
}

void
sv_killed_mark(const char *path, int on)
{
	int	fd;

	if (!on) {
		if (unlink(path) != 0 && errno != ENOENT)
			warn("%s", path);
		return;
	}
	if ((fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
	    0644)) < 0) {
		warn("%s", path);
		return;
	}
	(void)close(fd);
}

const char *
sv_killed(const char *path)
{
	struct stat	sb;

	if (lstat(path, &sb) == 0)
		return (S_ISREG(sb.st_mode) ? "kill" : "?");
	return (errno == ENOENT ? "-" : "?");
}
