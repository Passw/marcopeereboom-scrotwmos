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
 * swmtool vm -- byol's VMs: Void's qemu, each VM a runit service.
 *
 *   swmtool vm start [--temp] <name>	run it (a temporary VM: -snapshot)
 *   swmtool vm stop <name>		QMP system_powerdown, then a kill
 *   swmtool vm restart <name>		stop, start
 *   swmtool vm list [-v]		name, state, pid, uptime, boot, mac, ip;
 *					-v: the image it was made over
 *   swmtool vm top			each VM's row, a second apart (vm_top.c)
 *   swmtool vm console <name>		its console on this terminal
 *   swmtool vm enable|disable <name>	autostart at boot, or not
 *   swmtool vm run [--temp] <name>	runit's: qemu, as the vm user
 *   swmtool vm term <name>		runit's control/t: the power button
 *   swmtool vm create <name> <image> <size> [-s disk] [-n nics] [-p]
 *					a VM over a base image (vm_image.c)
 *   swmtool vm clone <src> <dst>	a stopped VM copied whole
 *   swmtool vm rm <name> [-k]		its YAML, service, seed, disk (-k kept)
 *   swmtool vm pass <name>		its password
 *   swmtool vm image list | rm <image>	the base images
 *   swmtool vm image build <os> ...	a base image (vm_image.c)
 *   swmtool vm image serve <dir> <path>...  guestfwd's, a build's files
 *
 * A VM is VM_DIR/<name>.yaml (vm_conf.c).  Its service, /etc/sv/vm-<name>,
 * runs `swmtool vm run <name>`, which reads the YAML, makes VM_RUN/<name>
 * the vm user's (QMP's and the console's sockets), and execs qemu in the
 * foreground as that user: runsv is its parent and starts it again after
 * a crash.  Its control/t, `swmtool vm term <name>`, makes runit's TERM
 * (sv down, the box's stage 3) QMP's system_powerdown: runsv waits for
 * it, VM_STOP_WAIT_S at most, before its own TERM.  The service is
 * linked in /var/service once started; its down file, there unless
 * enabled, keeps runsv from starting it at boot.
 *
 * A temporary VM (--temp, or a YAML with snapshot) runs with -snapshot:
 * its writes are discarded.  Its service is VM_RUN/<name>.sv, a tmpfs's,
 * linked as vm-<name>.temp, with a down file and started once (no restart
 * after a crash); its finish removes the link, so the service goes when
 * the VM stops, and a boot finds none.
 */

#include "installer/vm.h"
#include "lib/libcompat/rw.h"
#include "lib/libsession/net_nl.h"

#include <sys/fsuid.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/utsname.h>

#include <arpa/inet.h>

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

#define VM_SV		"/etc/sv"
#define VM_SWMTOOL	"/usr/local/bin/swmtool"	/* fill.c's byol_links */
#define VM_SERVICE	"/var/service"
#define VM_KILL_WAIT_S	5	/* SIGTERM to SIGKILL */
#define VM_SV_WAIT_S	15	/* runsvdir's scan is 5 s */
#define VM_QMP_WAIT_S	15	/* qemu's start to its QMP greeting */
#define VM_CONSOLE_ESC	0x1d	/* Ctrl-] */
#define VM_CON_TTY	256	/* bytes a terminal's POLLOUT takes (n_tty) */
#define VM_SV_DOWN	"down"	/* a service's down file */
#define VM_PATH		128	/* a VM's paths: its name is VM_NAME_MAX */

/* runit's status file (runsv.c update_status): 20 bytes. */
#define SV_STATUS_LEN	20
#define TAI_UNIX	4611686018427387914ULL	/* 2^62 + 10 */

/* A service's state, from supervise/status. */
struct sv {
	int	up;		/* run or finish, a pid */
	pid_t	pid;
	time_t	since;		/* its last change, unix time */
};

static void
vm_usage(void)
{
	fprintf(stderr, "usage: swmtool vm start [--temp] <name>\n"
	    "       swmtool vm stop | restart | console <name>\n"
	    "       swmtool vm enable | disable <name>\n"
	    "       swmtool vm list [-v] | top\n"
	    "       swmtool vm create <name> <image> <size> [-s disk]\n"
	    "                         [-n lan0 | vmnat0 | both] [-p]\n"
	    "       swmtool vm clone <src> <dst>\n"
	    "       swmtool vm rm <name> [-k]\n"
	    "       swmtool vm pass <name>\n"
	    "       swmtool vm image list | rm <image>\n"
	    "       swmtool vm image build void [--repo URL] [--dir DIR]\n"
	    "       swmtool vm image build fedora-45 [--dir DIR]\n"
	    "       swmtool vm image build openbsd-8.0 [--dir DIR]\n");
}

/* The paths of name's: its YAML, run dir, services and their links. */
static void
p_yaml(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, VM_DIR "/%s.yaml", name);
}

static void
p_rundir(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, VM_RUN "/%s", name);
}

static void
p_svdir(char *b, size_t n, const char *name, int temp)
{
	if (temp)
		(void)snprintf(b, n, VM_RUN "/%s.sv", name);
	else
		(void)snprintf(b, n, VM_SV "/vm-%s", name);
}

static void
p_link(char *b, size_t n, const char *name, int temp)
{
	(void)snprintf(b, n, VM_SERVICE "/vm-%s%s", name, temp ? ".temp" : "");
}

/* name's down file, in its service (temp: its temporary one). */
static void
p_down(char *b, size_t n, const char *name, int temp)
{
	char	dir[VM_PATH];

	p_svdir(dir, sizeof(dir), name, temp);
	(void)snprintf(b, n, "%s/" VM_SV_DOWN, dir);
}

/* name's YAML, read whole into *buf (malloc'd).  0, or -1 (errno). */
static int
yaml_read(const char *name, char **buf, size_t *len, char *file, size_t fn)
{
	ssize_t	r;
	size_t	n = 0;
	char	*b;
	int	fd, e;

	p_yaml(file, fn, name);
	if ((fd = open(file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if ((b = malloc(VM_CONF_MAX + 1)) == NULL) {
		e = errno;
		(void)close(fd);
		errno = e;
		return (-1);
	}
	while (n <= VM_CONF_MAX &&
	    (r = read(fd, b + n, VM_CONF_MAX + 1 - n)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			e = errno;
			free(b);
			(void)close(fd);
			errno = e;
			return (-1);
		}
		n += (size_t)r;
	}
	(void)close(fd);
	*buf = b;
	*len = n;
	return (0);
}

/* qemu for this machine: qemu-system-<uname -m>. */
static void
qemu_bin(char *b, size_t n)
{
	struct utsname	u;

	if (uname(&u) != 0)
		(void)strlcpy(u.machine, "x86_64", sizeof(u.machine));
	(void)snprintf(b, n, "qemu-system-%s", u.machine);
}

/* name's argv, its YAML read and checked; *snapshot as the YAML says. */
static int
vm_argv_of(const char *name, int temp, struct vm_argv *a, int *snapshot)
{
	char	file[PATH_MAX], qemu[96], why[512], *buf;
	size_t	len;
	int	rc;

	if (yaml_read(name, &buf, &len, file, sizeof(file)) != 0) {
		warn("%s", file);
		return (-1);
	}
	qemu_bin(qemu, sizeof(qemu));
	memset(a, 0, sizeof(*a));
	rc = vm_argv_make(qemu, name, temp, file, buf, len, a, snapshot, why,
	    sizeof(why));
	free(buf);
	if (rc != 0) {
		warnx("%s", why);
		vm_argv_free(a);
	}
	return (rc);
}

/*
 * The vm user's ids, looked up once a process (vm top's ticks connect
 * to each VM's QMP again and again).  0, or -1 said once.
 */
int
vm_user(uid_t *uid, gid_t *gid)
{
	static uid_t	 vuid;
	static gid_t	 vgid;
	static int	 rc = 1;	/* 1: not looked up yet */
	struct passwd	*pw;

	if (rc == 1) {
		rc = -1;
		if ((pw = getpwnam(VM_USER)) == NULL)
			warnx("no user " VM_USER);
		else if (pw->pw_uid == 0)
			warnx("user " VM_USER ": root");
		else {
			vuid = pw->pw_uid;
			vgid = pw->pw_gid;
			rc = 0;
		}
	}
	*uid = vuid;
	*gid = vgid;
	return (rc);
}

static void
nap_ms(long ms)
{
	struct timespec	ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

/*
 * Does a runsv hold the service at link (its supervise/ok open)?  1 or
 * 0, or -1 (errno) when this user cannot know: runsv makes supervise
 * 0700 root, so not root, a service once run is no proof of down.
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

/*
 * The service at link's state.  0, -1 when no runsv holds it, or -2
 * (errno) when this user cannot know (sv_held).
 */
static int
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

/* One control character to the runsv at link.  0, or -1 said. */
static int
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

/* Wait till the service at link is held (held 1) or let go (0). */
static int
sv_wait_held(const char *link, int held, int secs)
{
	int	i;

	for (i = 0; i < secs * 10; i++) {
		if (sv_held(link) == held)
			return (0);
		nap_ms(100);
	}
	return (-1);
}

/* Wait till the service at link is down.  0, or -1 at secs. */
static int
sv_wait_down(const char *link, int secs)
{
	struct sv	s;
	int		i, rc;

	for (i = 0; i < secs * 10; i++) {
		if ((rc = sv_status(link, &s)) == -1 || (rc == 0 && !s.up))
			return (0);
		nap_ms(100);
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

/* The down file laid in dir, a service (p_svdir's). */
static int
sv_down(const char *dir)
{
	return (sv_file(dir, VM_SV_DOWN, "", 0644));
}

/*
 * name's service laid (temp: its temporary one): its run, the installed
 * swmtool's `vm run` (VM_SWMTOOL, root's own, never the path of the one
 * running now: a build tree's, or one replaced since); a temporary one's
 * down file and finish; control/t, the installed swmtool's `vm term`,
 * which runsv runs for its TERM.  0, or -1 said.
 */
static int
sv_lay(const char *name, int temp)
{
	char	dir[VM_PATH], link[VM_PATH], ctl[PATH_MAX], *run = NULL;
	char	*fin = NULL, *term = NULL;
	int	rc = -1;

	p_svdir(dir, sizeof(dir), name, temp);
	p_link(link, sizeof(link), name, temp);
	if (temp && mkdir(VM_RUN, 0755) != 0 && errno != EEXIST) {
		warn(VM_RUN);
		return (-1);
	}
	(void)snprintf(ctl, sizeof(ctl), "%s/control", dir);
	if ((mkdir(dir, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(ctl, 0755) != 0 && errno != EEXIST)) {
		warn("%s", ctl);
		return (-1);
	}
	if (asprintf(&run, "#!/bin/sh\n# scrotwmos: swmtool vm, VM %s\n"
	    "exec 2>&1\nexec " VM_SWMTOOL " vm run %s%s\n", name,
	    temp ? "--temp " : "", name) < 0 || (temp && asprintf(&fin,
	    "#!/bin/sh\n# scrotwmos: a temporary VM's service goes when it "
	    "stops.\nexec rm -f %s\n", link) < 0) || asprintf(&term,
	    "#!/bin/sh\n# scrotwmos: runit's TERM is the VM's power button.\n"
	    "exec " VM_SWMTOOL " vm term %s\n", name) < 0) {
		warn("asprintf");
		goto out;
	}
	if (sv_file(dir, "run", run, 0755) != 0 ||
	    sv_file(ctl, "t", term, 0755) != 0 ||
	    (temp && (sv_file(dir, "finish", fin, 0755) != 0 ||
	    sv_down(dir) != 0)))
		goto out;
	rc = 0;
out:
	free(run);
	free(fin);
	free(term);
	return (rc);
}

/*
 * name's service (temp: its temporary one) held by runit: linked in
 * /var/service, a down file first when it is new (a link alone would
 * start it), and waited for.  0, or -1 said.
 */
static int
sv_link(const char *name, int temp)
{
	struct stat	sb;
	char		dir[VM_PATH], link[VM_PATH];

	p_svdir(dir, sizeof(dir), name, temp);
	p_link(link, sizeof(link), name, temp);
	if (lstat(link, &sb) != 0) {
		if (sv_down(dir) != 0)
			return (-1);
		if (symlink(dir, link) != 0) {
			warn("%s", link);
			return (-1);
		}
	}
	if (sv_wait_held(link, 1, VM_SV_WAIT_S) != 0) {
		warnx("%s: no runsv", link);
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

int
vm_sv_remove(const char *name)
{
	struct stat	sb;
	char		dir[VM_PATH], link[VM_PATH];

	p_svdir(dir, sizeof(dir), name, 0);
	p_link(link, sizeof(link), name, 0);
	if (lstat(link, &sb) == 0) {
		if (unlink(link) != 0) {
			warn("%s", link);
			return (-1);
		}
		/* runsvdir's scan stops its runsv, which lets go. */
		if (sv_wait_held(dir, 0, VM_SV_WAIT_S) != 0) {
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

/*
 * A unix socket at path, connected.  fd, or -1 (errno).
 *
 * path is in VM_RUN/<name>, the vm user's: qemu, that user, may swap
 * any name there for a symlink, and connect(2) follows one, so a check
 * of the path before it (lstat) proves nothing.  Root connects as the
 * vm user instead: its fs ids that user's (setfsuid, setfsgid, which
 * drop root's DAC override while they are not 0), its groups that
 * user's alone, for the connect, then root's again.  A symlink swapped
 * in reaches only a socket the vm user may reach, never root's.  Not
 * root: its own ids, which a symlink lends nothing.
 */
int
sock_open(const char *path, int nonblock)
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
		if (vm_user(&uid, &gid) != 0) {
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

/* The next message's kind, an error's desc in desc; QMP_BAD at ms. */
static enum qmp_kind
qmp_next(struct qmp *q, int ms, char *desc, size_t cap)
{
	struct pollfd	pfd = { q->fd, POLLIN, 0 };
	enum qmp_kind	k;
	ssize_t		len;

	for (;;) {
		if ((len = qmp_line(q)) >= 0) {
			k = qmp_msg(q->b, (size_t)len, desc, cap);
			qmp_drop(q, (size_t)len);
			return (k);
		}
		if (poll(&pfd, 1, ms) <= 0 || qmp_read(q) <= 0)
			return (QMP_BAD);
	}
}

/* cmd executed: its return, events skipped.  0, or -1 (its error said). */
static int
qmp_exec(struct qmp *q, const char *cmd)
{
	enum qmp_kind	k;
	char		line[128], desc[256];
	int		n;

	n = snprintf(line, sizeof(line), "{\"execute\":\"%s\"}\n", cmd);
	if (write(q->fd, line, (size_t)n) != n)
		return (-1);
	while ((k = qmp_next(q, 5000, desc, sizeof(desc))) == QMP_EVENT)
		;
	if (k == QMP_ERROR)
		warnx("qmp %s: %s", cmd, desc);
	return (k == QMP_RETURN ? 0 : -1);
}

/* name's QMP, greeted and in command mode.  0, or -1. */
static int
qmp_open(const char *name, struct qmp *q)
{
	char	p[PATH_MAX], desc[8];

	(void)snprintf(p, sizeof(p), VM_RUN "/%s/qmp", name);
	q->n = 0;
	if ((q->fd = sock_open(p, 0)) < 0)
		return (-1);
	if (qmp_next(q, 5000, desc, sizeof(desc)) != QMP_GREETING ||
	    qmp_exec(q, "qmp_capabilities") != 0) {
		(void)close(q->fd);
		return (-1);
	}
	return (0);
}

/*
 * Is the VM up, a service up at either link?  Which: *temp.  1 or 0, or
 * -1 (errno) when neither is up and this user cannot know (sv_held).
 */
static int
vm_up(const char *name, int *temp, struct sv *s)
{
	char	link[VM_PATH];
	int	rc, e = 0;

	for (*temp = 1; *temp >= 0; (*temp)--) {
		p_link(link, sizeof(link), name, *temp);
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
vm_start(const char *name, int temp)
{
	struct vm_argv	 a;
	struct qmp	*q;
	struct sv	 s;
	char		 dir[VM_PATH], link[VM_PATH];
	uid_t		 uid;
	gid_t		 gid;
	int		 snapshot, t, i, up, lk, rc = 1;

	/*
	 * Not while it is built, under VM_DIR's lock: no create or clone
	 * writes its YAML between.  The YAML first: a bad one is said here,
	 * not in a service log.
	 */
	if ((lk = vm_lock()) < 0)
		return (1);
	rc = vm_building(name) || vm_argv_of(name, temp, &a, &snapshot) != 0;
	(void)close(lk);
	if (rc != 0)
		return (1);
	rc = 1;
	vm_argv_free(&a);
	temp |= snapshot;
	if (vm_user(&uid, &gid) != 0)
		return (1);
	if ((up = vm_up(name, &t, &s)) < 0) {
		warn("%s", name);
		return (1);
	}
	if (up) {
		if (t == temp) {
			printf("%s: up, pid %ld\n", name, (long)s.pid);
			return (0);
		}
		warnx("%s: up%s", name, t ? ", temp" : "");
		return (1);
	}
	p_svdir(dir, sizeof(dir), name, temp);
	p_link(link, sizeof(link), name, temp);
	/* A temporary VM's last service let go of before the next. */
	if (temp && sv_wait_held(dir, 0, VM_SV_WAIT_S) != 0) {
		warnx("%s: its last runsv holds on", dir);
		return (1);
	}
	if (sv_lay(name, temp) != 0 || sv_link(name, temp) != 0 ||
	    sv_ctl(link, temp ? 'o' : 'u') != 0)
		return (1);
	if ((q = malloc(sizeof(*q))) == NULL) {
		warn("malloc");
		return (1);
	}
	for (i = 0; i < VM_QMP_WAIT_S * 10; i++) {
		if (qmp_open(name, q) == 0) {
			(void)close(q->fd);
			break;
		}
		nap_ms(100);
	}
	free(q);
	if (i == VM_QMP_WAIT_S * 10)
		warnx("%s: no QMP in %d s", name, VM_QMP_WAIT_S);
	else if (sv_status(link, &s) == 0 && s.up) {
		printf("%s: up%s, pid %ld\n", name, temp ? ", temp" : "",
		    (long)s.pid);
		rc = 0;
	} else
		warnx("%s: down", name);
	return (rc);
}

int
vm_stop(const char *name)
{
	struct qmp	*q;
	struct sv	 s;
	char		 link[VM_PATH];
	int		 temp, up, said = 0;

	if ((up = vm_up(name, &temp, &s)) < 0) {
		warn("%s", name);
		return (1);
	}
	if (!up) {
		printf("%s: down\n", name);
		return (0);
	}
	p_link(link, sizeof(link), name, temp);
	/* Wanted down, no signal: runsv starts it no more. */
	if (sv_ctl(link, 'o') != 0)
		return (1);
	if ((q = malloc(sizeof(*q))) == NULL) {
		warn("malloc");
		return (1);
	}
	if (qmp_open(name, q) == 0) {
		if (qmp_exec(q, "system_powerdown") == 0) {
			printf("%s: powerdown\n", name);
			said = 1;
		}
		(void)close(q->fd);
	}
	free(q);
	if (!said)
		warnx("%s: no QMP", name);
	else if (sv_wait_down(link, VM_STOP_WAIT_S) == 0) {
		printf("%s: down\n", name);
		return (0);
	}
	printf("%s: kill\n", name);
	/* qemu's TERM, not runsv's d: that is control/t, the power button. */
	if (kill(s.pid, SIGTERM) == 0 && sv_wait_down(link, VM_KILL_WAIT_S) ==
	    0)
		return (0);
	if (sv_ctl(link, 'k') == 0 && sv_wait_down(link, VM_KILL_WAIT_S) == 0)
		return (0);
	warnx("%s: still up", name);
	return (1);
}

int
vm_restart(const char *name)
{
	struct sv	s;
	int		temp;

	if (vm_up(name, &temp, &s) && vm_stop(name) != 0)
		return (1);
	return (vm_start(name, temp));
}

/*
 * runit's control/t, run by runsv for its TERM (sv down, the box's stage
 * 3's force-stop, runsvdir's HUP): QMP's system_powerdown, then qemu's
 * end waited for, its QMP socket closed, VM_STOP_WAIT_S at most.  0,
 * qemu ended: runsv sends no TERM.  1, no QMP or still up: runsv's TERM.
 */
static int
vm_term(const char *name)
{
	struct qmp	*q;
	struct pollfd	 pfd;
	struct timespec	 t0, t;
	long		 left;
	ssize_t		 r;
	int		 rc = 1;

	if ((q = malloc(sizeof(*q))) == NULL) {
		warn("malloc");
		return (1);
	}
	if (qmp_open(name, q) != 0) {
		warnx("%s: no QMP", name);
		free(q);
		return (1);
	}
	if (qmp_exec(q, "system_powerdown") == 0) {
		printf("%s: powerdown\n", name);
		(void)fflush(stdout);
		pfd.fd = q->fd;
		pfd.events = POLLIN;
		(void)clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			(void)clock_gettime(CLOCK_MONOTONIC, &t);
			left = VM_STOP_WAIT_S * 1000L - ((t.tv_sec -
			    t0.tv_sec) * 1000L + (t.tv_nsec - t0.tv_nsec) /
			    1000000L);
			if (left <= 0)
				break;
			if (poll(&pfd, 1, (int)left) <= 0)
				continue;
			/* Events read and dropped; the end is qemu's exit. */
			if ((r = read(q->fd, q->b, sizeof(q->b))) == 0 ||
			    (r < 0 && errno != EINTR && errno != EAGAIN)) {
				rc = 0;
				break;
			}
		}
	}
	(void)close(q->fd);
	free(q);
	printf("%s: %s\n", name, rc == 0 ? "down" : "still up, TERM");
	return (rc);
}

/* A YAML's name, VM_DIR's <name>.yaml. */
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
vm_scan(struct vm_name **names)
{
	struct dirent	**d = NULL;
	int		  n, i;

	*names = NULL;
	if ((n = scandir(VM_DIR, &d, is_yaml, alphasort)) < 0) {
		if (errno != ENOENT) {
			warn(VM_DIR);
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
vm_state(const char *name, pid_t *pid, time_t *since)
{
	struct sv	s;
	int		temp, up;

	*pid = 0;
	*since = 0;
	if ((up = vm_up(name, &temp, &s)) <= 0)
		return (up < 0 ? VM_UNKNOWN : VM_DOWN);
	*pid = s.pid;
	*since = s.since;
	return (temp ? VM_TEMP : VM_UP);
}

/*
 * Does name start with the box, as vm_enable and its disable leave it:
 * its service linked in /var/service, no down file?  "on", "off" (the
 * down file), "-" (not linked: never enabled, or a --temp run's alone)
 * or "?" when this user cannot read them.
 */
static const char *
vm_boot(const char *name)
{
	struct stat	sb;
	char		link[VM_PATH], down[PATH_MAX];

	p_link(link, sizeof(link), name, 0);
	if (stat(link, &sb) != 0)
		return (errno == ENOENT || errno == ENOTDIR ? "-" : "?");
	p_down(down, sizeof(down), name, 0);
	if (lstat(down, &sb) == 0)
		return ("off");
	return (errno == ENOENT ? "on" : "?");
}

/*
 * name's MAC (vm_mac, its YAML's) into mac, and as list says it into s:
 * "-" when it has none, "?" when its YAML is not read or no VM's; the
 * image it was made over into img (vm_image_of), "?" when its YAML is
 * not read; and its address on VMNAT_BR (vm_nat_addr) into nat, "-"
 * when it has none, *first 1 when that NIC is the one of mac.  1 when
 * it has a MAC, else 0.
 */
static int
vm_mac_of(const char *name, uint8_t mac[VM_MAC_LEN], char *s, size_t n,
    char *img, size_t in, char *nat, size_t nn, int *first)
{
	struct vm_argv	a;
	struct vm_map	m = { NULL, 0 };
	char		file[PATH_MAX], why[512], *buf;
	size_t		len;
	int		snapshot, rc = -1;

	memset(&a, 0, sizeof(a));
	(void)strlcpy(img, "?", in);
	(void)strlcpy(nat, "-", nn);
	*first = 0;
	if (yaml_read(name, &buf, &len, file, sizeof(file)) == 0) {
		vm_image_of(buf, len, img, in);
		if (vm_conf_parse(file, buf, len, &a, &snapshot, why,
		    sizeof(why)) == 0)
			rc = vm_mac(&a, mac);
		if (vm_map_merge(&m, file, buf, len, why, sizeof(why)) == 0 &&
		    vm_nat_addr(&m, NULL, nat, nn) && rc == 1)
			*first = vm_nat_addr(&m, mac, nat, nn);
		free(buf);
		vm_argv_free(&a);
		vm_map_free(&m);
	}
	if (rc == 1)
		(void)snprintf(s, n, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0],
		    mac[1], mac[2], mac[3], mac[4], mac[5]);
	else
		(void)strlcpy(s, rc == 0 ? "-" : "?", n);
	return (rc == 1);
}

/*
 * A VM's address is its first NIC's, the one of its mac.  On lan0, its
 * MAC's in lan0's neighbour table, read once, no packet sent: the
 * guest's own ARP put it there (lan0_link.c's arp_accept), or the box's
 * talk with it; no lan0: none read.  On VMNAT_BR, its YAML's, the
 * address create picked and seeded.  -v adds each VM's address on
 * VMNAT_BR, down or up, and the image it was made over.
 */
static int
vm_list(int verbose)
{
	struct vm_name	*names;
	struct nl_link	 lan0;
	struct nl_neigh	*nb = NULL;
	enum vm_state	 st;
	uint8_t		 mac[VM_MAC_LEN];
	char		 up[32], pid[16], ms[18], ip[INET_ADDRSTRLEN];
	char		 nat[INET_ADDRSTRLEN], img[VM_IMAGE_MAX + 1];
	pid_t		 p;
	time_t		 since;
	int		 n, i, at, nn = 0, bridge, first;

	if ((n = vm_scan(&names)) < 0)
		return (1);
	if ((bridge = nl_link_get("lan0", 0, &lan0) == 0) &&
	    ((nb = calloc(NL_NEIGH_MAX, sizeof(*nb))) == NULL ||
	    (nn = nl_neigh_dump(lan0.index, nb, NL_NEIGH_MAX)) < 0))
		nn = 0;
	printf("%-*s %-5s %-8s %-7s %-4s %-17s %-*s%-*s%s\n", VM_NAME_MAX / 2,
	    "name", "state", "pid", "uptime", "boot", "mac",
	    verbose ? INET_ADDRSTRLEN : 0, "ip",
	    verbose ? INET_ADDRSTRLEN : 0, verbose ? VMNAT_BR : "",
	    verbose ? "image" : "");
	for (i = 0; i < n; i++) {
		if ((st = vm_state(names[i].s, &p, &since)) == VM_UP ||
		    st == VM_TEMP) {
			(void)snprintf(pid, sizeof(pid), "%ld", (long)p);
			vm_uptime_str(up, sizeof(up), time(NULL) - since);
		} else {
			(void)strlcpy(pid, "-", sizeof(pid));
			(void)strlcpy(up, "-", sizeof(up));
		}
		(void)strlcpy(ip, "-", sizeof(ip));
		if (vm_mac_of(names[i].s, mac, ms, sizeof(ms), img,
		    sizeof(img), nat, sizeof(nat), &first) && st != VM_DOWN) {
			if (first)
				(void)strlcpy(ip, nat, sizeof(ip));
			else if ((at = nl_neigh_by_mac(nb, nn, mac)) >= 0)
				(void)inet_ntop(AF_INET, &nb[at].addr, ip,
				    sizeof(ip));
		}
		printf("%-*s %-5s %-8s %-7s %-4s %-17s %-*s%-*s%s\n",
		    VM_NAME_MAX / 2, names[i].s, st == VM_DOWN ? "down" :
		    st == VM_TEMP ? "temp" : st == VM_UNKNOWN ? "?" : "up",
		    pid, up, vm_boot(names[i].s), ms,
		    verbose ? INET_ADDRSTRLEN : 0, ip,
		    verbose ? INET_ADDRSTRLEN : 0, verbose ? nat : "",
		    verbose ? img : "");
	}
	free(names);
	free(nb);
	/* No bridge: a Wi-Fi uplink, which a bridge cannot take. */
	if (!bridge)
		printf("lan0: none\n");
	return (0);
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
 * The console: its socket and this terminal, each to the other; the
 * terminal raw, and as it was again on every way out: Ctrl-], the end
 * of input, the socket closed, a signal.  A window's new size has
 * nowhere to go (qemu's socket carries bytes alone): SIGWINCH is taken
 * and the relay goes on.
 *
 * No write waits outside the loop's one poll: each way's bytes wait in
 * a con_buf for their fd's POLLOUT.  The socket is non-blocking; the
 * terminal is not ours to change, so it is written VM_CON_TTY bytes a
 * POLLOUT, what a terminal's POLLOUT has room for, and any write a
 * signal breaks ends the relay.  The terminal is always read: Ctrl-]
 * is always seen, and what the guest does not take past a full buffer
 * is dropped.
 */
int
vm_console(const char *name)
{
	struct sigaction	 sa;
	struct termios		 was, raw;
	struct pollfd		 pfd[3];
	struct con_buf		*in, *out;
	const char		*why = "left";
	char			 p[PATH_MAX], b[4096], *esc;
	size_t			 k;
	ssize_t			 r;
	int			 fd, tty, closed = 0, hup = 0, rc = 0;

	(void)snprintf(p, sizeof(p), VM_RUN "/%s/console", name);
	if ((fd = sock_open(p, 0)) < 0) {
		warn("%s", p);
		return (1);
	}
	if (fcntl(fd, F_SETFL, O_NONBLOCK) != 0 ||
	    (in = calloc(2, sizeof(*in))) == NULL) {
		warn("%s", p);
		(void)close(fd);
		return (1);
	}
	out = in + 1;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = con_sig;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGHUP, &sa, NULL);
	(void)sigaction(SIGQUIT, &sa, NULL);
	(void)sigaction(SIGWINCH, &sa, NULL);
	(void)signal(SIGPIPE, SIG_IGN);
	tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &was) == 0;
	if (tty) {
		raw = was;
		cfmakeraw(&raw);
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0)
			tty = 0;
	}
	(void)snprintf(b, sizeof(b), "console %s: Ctrl-] leaves\r\n", name);
	(void)write_exact(STDERR_FILENO, b, strlen(b), &con_quit);
	pfd[0].fd = STDIN_FILENO;
	pfd[0].events = POLLIN;
	pfd[2].events = POLLOUT;
	while (!con_quit) {
		/* The socket gone, its last bytes out first. */
		if (closed && out->n == 0) {
			why = "closed";
			break;
		}
		pfd[1].events = (out->n == 0 ? POLLIN : 0) |
		    (in->n > 0 && !hup ? POLLOUT : 0);
		/* Hung up, bytes still to read: no poll till out has room. */
		pfd[1].fd = closed || (hup && pfd[1].events == 0) ? -1 : fd;
		pfd[2].fd = out->n > 0 ? STDOUT_FILENO : -1;
		if (poll(pfd, 3, -1) < 0) {
			if (errno == EINTR)
				continue;
			why = "poll failed";
			rc = 1;
			break;
		}
		if (pfd[1].revents & POLLIN) {
			if ((r = read(fd, out->b, sizeof(out->b))) > 0)
				out->n = (size_t)r;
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
		    ((pfd[1].revents & POLLOUT) && con_flush(fd, in,
		    in->n) != 0)) {
			hup = 1;
			in->n = 0;
		}
		if (pfd[2].revents & (POLLERR | POLLHUP | POLLNVAL) ||
		    ((pfd[2].revents & POLLOUT) && con_flush(STDOUT_FILENO,
		    out, VM_CON_TTY) != 0)) {
			why = "output closed";
			break;
		}
		if (pfd[0].revents == 0)
			continue;
		if ((r = read(STDIN_FILENO, b, sizeof(b))) <= 0) {
			if (r < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			break;
		}
		esc = memchr(b, VM_CONSOLE_ESC, (size_t)r);
		k = esc != NULL ? (size_t)(esc - b) : (size_t)r;
		if (k > sizeof(in->b) - in->n)
			k = sizeof(in->b) - in->n;
		memcpy(in->b + in->n, b, k);
		in->n += k;
		if (esc != NULL) {
			if (!closed && !hup)
				(void)con_flush(fd, in, in->n);
			break;
		}
	}
	if (tty)
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &was);
	(void)close(fd);
	free(in);
	fprintf(stderr, "\nconsole %s: %s\n", name, why);
	return (rc);
}

static int
vm_enable(const char *name, int on)
{
	struct vm_argv	a;
	char		dir[VM_PATH], down[PATH_MAX];
	int		snapshot;

	if (vm_argv_of(name, 0, &a, &snapshot) != 0)
		return (1);
	vm_argv_free(&a);
	p_svdir(dir, sizeof(dir), name, 0);
	p_down(down, sizeof(down), name, 0);
	if (!on) {
		if (access(dir, F_OK) == 0 && sv_down(dir) != 0)
			return (1);
		printf("%s: autostart off\n", name);
		return (0);
	}
	if (snapshot) {
		warnx("%s: temp, no autostart", name);
		return (1);
	}
	if (sv_lay(name, 0) != 0 || sv_link(name, 0) != 0)
		return (1);
	if (unlink(down) != 0 && errno != ENOENT) {
		warn("%s", down);
		return (1);
	}
	printf("%s: autostart on\n", name);
	return (0);
}

int
vm_become(uid_t uid, gid_t gid)
{
	if (initgroups(VM_USER, gid) != 0 || setgid(gid) != 0 ||
	    setuid(uid) != 0) {
		warn("user " VM_USER);
		return (-1);
	}
	if (setuid(0) == 0) {
		warnx("user " VM_USER ": root again");
		return (-1);
	}
	return (0);
}

/*
 * runit's run: the YAML read, VM_RUN/<name> the vm user's, then qemu
 * exec'd as that user, in VM_DIR (a disk's path may be its own).
 */
static int
vm_run(const char *name, int temp)
{
	struct vm_argv	a;
	char		dir[VM_PATH];
	uid_t		uid;
	gid_t		gid;
	int		snapshot, fd;

	if (vm_argv_of(name, temp, &a, &snapshot) != 0 ||
	    vm_user(&uid, &gid) != 0)
		return (1);
	p_rundir(dir, sizeof(dir), name);
	if ((mkdir(VM_RUN, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(dir, 0700) != 0 && errno != EEXIST)) {
		warn("%s", dir);
		return (1);
	}
	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || fchown(fd, uid, gid) != 0 ||
	    fchmod(fd, 0700) != 0) {
		warn("%s", dir);
		return (1);
	}
	(void)close(fd);
	if (chdir(VM_DIR) != 0) {
		warn(VM_DIR);
		return (1);
	}
	if (vm_become(uid, gid) != 0)
		return (1);
	execvp(a.v[0], a.v);
	warn("%s", a.v[0]);
	return (1);
}

/*
 * create's words: <name> <image> <size>, then -s <disk>, -n <nics> and
 * -p, once each.
 */
static int
vm_create_args(int argc, char **argv)
{
	const char	*disk = NULL;
	int		 i, ask = 0, nics = 0;

	for (i = 3; i < argc; i++) {
		if (strcmp(argv[i], "-s") == 0 && disk == NULL && i + 1 < argc)
			disk = argv[++i];
		else if (strcmp(argv[i], "-n") == 0 && nics == 0 &&
		    i + 1 < argc && (nics = vm_nics_parse(argv[i + 1])) > 0)
			i++;
		else if (strcmp(argv[i], "-p") == 0 && !ask)
			ask = 1;
		else {
			vm_usage();
			return (2);
		}
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not a VM name", argv[0]);
		return (2);
	}
	if (!vm_image_name_ok(argv[1])) {
		warnx("%s: not an image name", argv[1]);
		return (2);
	}
	if (!vm_name_ok(argv[2])) {
		warnx("%s: not a size name", argv[2]);
		return (2);
	}
	return (vm_create(argv[0], argv[1], argv[2], disk, ask, nics));
}

int
cmd_vm(int argc, char **argv)
{
	const char	*cmd;
	char		 qemu[96];
	const char	*need[] = { qemu, NULL };
	int		 temp = 0, keep = 0;

	if (argc < 2) {
		vm_usage();
		return (2);
	}
	cmd = argv[1];
	argc -= 2;
	argv += 2;
	/* Root first, then what each runs: said before anything is done. */
	if (strcmp(cmd, "create") == 0 || strcmp(cmd, "clone") == 0 ||
	    strcmp(cmd, "start") == 0 || (strcmp(cmd, "image") == 0 &&
	    argc >= 1 && strcmp(argv[0], "build") == 0)) {
		if (vm_root() != 0)
			return (1);
		if (strcmp(cmd, "start") == 0) {
			qemu_bin(qemu, sizeof(qemu));
			if (vm_need(need) != 0)
				return (1);
		} else if (strcmp(cmd, "image") != 0 &&
		    vm_need(vm_need_disk) != 0)
			return (1);
	}
	if (strcmp(cmd, "list") == 0 && (argc == 0 || (argc == 1 &&
	    strcmp(argv[0], "-v") == 0)))
		return (vm_list(argc == 1));
	if (strcmp(cmd, "top") == 0 && argc == 0)
		return (vm_top());
	if (strcmp(cmd, "image") == 0 && argc == 1 &&
	    strcmp(argv[0], "list") == 0)
		return (vm_image_list());
	if (strcmp(cmd, "image") == 0 && argc == 2 &&
	    strcmp(argv[0], "rm") == 0) {
		if (!vm_image_name_ok(argv[1])) {
			warnx("%s: not an image name", argv[1]);
			return (2);
		}
		return (vm_image_rm(argv[1]));
	}
	if (strcmp(cmd, "image") == 0 && argc >= 1 &&
	    strcmp(argv[0], "build") == 0)
		return (vm_image_build(argc - 1, argv + 1));
	if (strcmp(cmd, "image") == 0 && argc >= 3 &&
	    strcmp(argv[0], "serve") == 0)
		return (vm_image_serve(argv[1], (const char *const *)argv + 2,
		    argc - 2));
	if (strcmp(cmd, "create") == 0 && argc >= 3)
		return (vm_create_args(argc, argv));
	if (strcmp(cmd, "clone") == 0 && argc == 2) {
		if (!vm_name_ok(argv[0]) || !vm_name_ok(argv[1])) {
			warnx("%s: not a VM name", vm_name_ok(argv[0]) ?
			    argv[1] : argv[0]);
			return (2);
		}
		return (vm_clone(argv[0], argv[1]));
	}
	if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "run") == 0) &&
	    argc == 2 && strcmp(argv[0], "--temp") == 0) {
		temp = 1;
		argc--;
		argv++;
	}
	if (strcmp(cmd, "rm") == 0 && argc == 2 && (strcmp(argv[0], "-k") ==
	    0 || strcmp(argv[1], "-k") == 0)) {
		if (strcmp(argv[0], "-k") == 0)
			argv++;
		keep = 1;
		argc--;
	}
	if (argc != 1) {
		vm_usage();
		return (2);
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not a VM name", argv[0]);
		return (2);
	}
	if (strcmp(cmd, "start") == 0)
		return (vm_start(argv[0], temp));
	if (strcmp(cmd, "stop") == 0)
		return (vm_stop(argv[0]));
	if (strcmp(cmd, "restart") == 0)
		return (vm_restart(argv[0]));
	if (strcmp(cmd, "console") == 0)
		return (vm_console(argv[0]));
	if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0)
		return (vm_enable(argv[0], strcmp(cmd, "enable") == 0));
	if (strcmp(cmd, "run") == 0)
		return (vm_run(argv[0], temp));
	if (strcmp(cmd, "term") == 0)
		return (vm_term(argv[0]));
	if (strcmp(cmd, "rm") == 0)
		return (vm_rm(argv[0], keep));
	if (strcmp(cmd, "pass") == 0)
		return (vm_pass(argv[0]));
	vm_usage();
	return (2);
}
