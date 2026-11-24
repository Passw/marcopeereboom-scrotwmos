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
 * test_vm_ns -- the build range's work for real (vm_range.c, under
 * vmb_build where it can be), with no privilege: the test runs itself
 * again, twice, as root of a user and mount namespace of its own
 * (unshare(1), newuidmap), its ids 100000 up this user's subordinate
 * ones, a range at 100000 bound over /etc/subuid and /etc/subgid.  No
 * such namespace: skipped, said.
 *
 * This user's subordinate gids are the range's whole, so its own gid is
 * the one more a namespace maps: gid 0 in the first pass, for
 * vmb_build's hand-back; KVM_GID in the second, kvm in the /etc/group
 * bound over the host's (no namespace of the test's maps the host's kvm
 * gid), and that pass calls vm_become_range whole.  /dev/zero is bound
 * over /dev/kvm: a device any may open, so Landlock alone keeps it from
 * the work.  No /dev/kvm to bind over: those checks skipped, said.
 *
 * Pass ids:
 *   ids       the test holds a pty as its controlling tty; the work reads
 *	       its own maps and ids into its log: 0 100000 65536 for both,
 *	       root, no group, pid 1, no new privileges, no controlling
 *	       tty; its environment PATH, HOME and TMPDIR w, LANG C
 *	       alone, SSH_AUTH_SOCK set here not in it; a file made
 *	       outside w refused (Landlock), though its directory is
 *	       anyone's; an abstract socket the test listens on, refused
 *	       (Landlock's scope, ABI 6; an older kernel's is said);
 *	       /dev/kvm not written.
 *   escape    a work whose file outside w is made fails the build;
 *	       none is made, nothing sealed.
 *   nomap     vm_become_range over ids the outer namespace does not map:
 *	       the map's write refused, the work never run.
 *   gate      a work's file setuid and setgid, 06755, in w made 0755:
 *	       another user (uid 100001) neither opens nor runs it, nor
 *	       opens w, while the work waits; the gate root's, 0710 (its
 *	       ACL's mask); gone after.
 *   noacl     a dir on ramfs, no POSIX ACL: refused, the work never
 *	       run, nothing left.  No ramfs mount: skipped, said.
 *   kvm0      a KVM build whose group kvm is gid 0: refused before
 *	       anything is made, never run.
 *   nokvm     a KVM build with no group kvm: the same.
 * Pass kvm:
 *   kvm       a KVM work: gid 65536 kvm's, its one group; /dev/kvm
 *	       written and its ioctls (ABI 5) taken; /dev/full neither, a
 *	       file outside w still refused.
 */

#include "installer/install.h"
#include "installer/vm.h"
#include "lib/libsession/beneath.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>

#include <linux/kvm.h>
#include <linux/landlock.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <stddef.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NCHECK_IDS	21
#define NCHECK_KVM	7
#define PASS_IDS	"ids"
#define PASS_KVM	"kvm"
#define KVM_GID	"200000"	/* the fixture's kvm, this user's gid */

static char	tmp[] = "/tmp/test_vm_ns.XXXXXX";
static char	open_dir[64];		/* tmp/open, 1777 */
static int	sealed;
static struct sockaddr_un	abs_sa;	/* the test's abstract socket */
static socklen_t	abs_len;

/* The pieces vmb_build calls that are neither its file's nor ours. */
int
vm_image_seal(const char *d, const char *image, const char *disk,
    const char *yaml)
{
	sealed = 1;
	return (0);
}

/* The screen's steps (execute.c): none said here. */
void
step_begin(void)
{
}

void
step_end(int ok)
{
}

void
step_next(const char *fmt, ...)
{
}

void
step_flush(void)
{
}

/* path's first n bytes, NUL ended, into b; "" when unread. */
static char *
slurp(const char *path, char *b, size_t n)
{
	ssize_t	r;
	int	fd;

	b[0] = '\0';
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (b);
	if ((r = read(fd, b, n - 1)) > 0)
		b[r] = '\0';
	(void)close(fd);
	return (b);
}

/* A file made at path: 0, or errno. */
static int
make(const char *path)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0644)) < 0)
		return (errno);
	(void)close(fd);
	return (0);
}

/* path opened with flags: 0, or errno. */
static int
open_err(const char *path, int flags)
{
	int	fd;

	if ((fd = open(path, flags | O_CLOEXEC)) < 0)
		return (errno);
	(void)close(fd);
	return (0);
}

/*
 * A device's ioctl, KVM_GET_API_VERSION, on path opened read-only:
 * 0, or errno (EACCES: Landlock's).
 */
static int
ioctl_err(const char *path)
{
	int	fd, e;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (errno);
	e = ioctl(fd, KVM_GET_API_VERSION, 0) < 0 ? errno : 0;
	(void)close(fd);
	return (e);
}

/* map, a /proc/self/ map's path: its lines, blanks squeezed, ","ed. */
static char *
map_of(const char *map, char *b, size_t n)
{
	unsigned long	i, o, c;
	char		m[256], *l, *s;
	size_t		at = 0;

	b[0] = '\0';
	slurp(map, m, sizeof(m));
	for (l = strtok_r(m, "\n", &s); l != NULL && at < n;
	    l = strtok_r(NULL, "\n", &s)) {
		if (sscanf(l, "%lu %lu %lu", &i, &o, &c) != 3) {
			(void)snprintf(b, n, "? (%.64s)", l);
			break;
		}
		at += (size_t)snprintf(b + at, n - at, "%s%lu %lu %lu",
		    at > 0 ? "," : "", i, o, c);
	}
	return (b);
}

/* The work's groups, ","ed; "-" for none. */
static char *
groups_of(char *b, size_t n)
{
	gid_t	g[8];
	size_t	at = 0;
	int	i, k;

	(void)snprintf(b, n, "-");
	if ((k = getgroups(8, g)) < 0)
		(void)snprintf(b, n, "?");
	for (i = 0; i < k && at < n; i++)
		at += (size_t)snprintf(b + at, n - at, "%s%lu", i > 0 ? "," :
		    "", (unsigned long)g[i]);
	return (b);
}

/* /proc/self/stat's tty_nr, the controlling tty (0: none). */
static long
tty_nr(void)
{
	char	b[1024], *p;
	long	t = -1;

	slurp("/proc/self/stat", b, sizeof(b));
	/* After comm's ")": state, ppid, pgrp, session, tty_nr. */
	if ((p = strrchr(b, ')')) != NULL)
		(void)sscanf(p + 1, " %*c %*d %*d %*d %ld", &t);
	return (t);
}

static int
name_cmp(const void *a, const void *b)
{
	return (strcmp(*(char *const *)a, *(char *const *)b));
}

/*
 * The environment into b (n bytes): each NAME=value, sorted, a comma
 * between, a value w's as "w".  b.
 */
static char *
env_of(char *b, size_t n, const char *w)
{
	char	*e[64], *v;
	size_t	 k = 0, i, o = 0;

	b[0] = '\0';
	while (k < sizeof(e) / sizeof(e[0]) && environ[k] != NULL) {
		e[k] = environ[k];
		k++;
	}
	qsort(e, k, sizeof(e[0]), name_cmp);
	for (i = 0; i < k && o < n; i++) {
		v = strchr(e[i], '=');
		o += (size_t)snprintf(b + o, n - o, "%s%.*s=%s", i ? "," : "",
		    v != NULL ? (int)(v - e[i]) : (int)strlen(e[i]), e[i],
		    v == NULL ? "" : strcmp(v + 1, w) == 0 ? "w" : v + 1);
	}
	return (b);
}

/*
 * The work's own maps, ids and reach into w/console.log: a file outside
 * w, the test's abstract socket, /dev/kvm and /dev/full written and
 * their ioctls; its environment.
 */
static int
work_ids(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH], m[256], g[256], gs[64], st[4096], en[512], *nnp;
	FILE	*f;
	int	e, s, a;

	(void)snprintf(p, sizeof(p), "%s/escape-ids", open_dir);
	e = make(p);
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		a = errno;
	else {
		a = connect(s, (struct sockaddr *)&abs_sa, abs_len) == 0 ? 0 :
		    errno;
		(void)close(s);
	}
	map_of("/proc/self/uid_map", m, sizeof(m));
	map_of("/proc/self/gid_map", g, sizeof(g));
	slurp("/proc/self/status", st, sizeof(st));
	nnp = strstr(st, "NoNewPrivs:");
	if ((f = fopen(vmb_at(p, sizeof(p), w, "console.log"), "w")) == NULL)
		return (1);
	fprintf(f, "uid_map %s gid_map %s uid %d gid %d groups %s pid %d "
	    "nnp %c tty %ld escape %d abstract %d kvm %d kvmioctl %d full %d "
	    "fullioctl %d agent %d env %s\n", m, g, (int)getuid(),
	    (int)getgid(), groups_of(gs, sizeof(gs)), (int)getpid(),
	    nnp != NULL ? nnp[strcspn(nnp, "01")] : '?', tty_nr(), e, a,
	    open_err("/dev/kvm", O_RDWR), ioctl_err("/dev/kvm"),
	    open_err("/dev/full", O_WRONLY), ioctl_err("/dev/full"),
	    getenv("SSH_AUTH_SOCK") != NULL, env_of(en, sizeof(en), w));
	if (fclose(f) != 0)
		return (1);
	return (make(vmb_at(p, sizeof(p), w, "disk.qcow2")) != 0);
}
/* A file outside w: the work's success when it is made. */
static int
work_escape(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH];

	(void)snprintf(p, sizeof(p), "%s/escape", open_dir);
	return (make(p) != 0 || make(vmb_at(p, sizeof(p), w,
	    "disk.qcow2")) != 0);
}

static int
put(const char *path, const char *words)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	(void)fputs(words, f);
	return (fclose(f));
}

/* tmp/<file> with words, bound over /etc/<file>.  0, or -1. */
static int
bind_etc(const char *file, const char *words)
{
	char	p[PATH_MAX], e[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", tmp, file);
	(void)snprintf(e, sizeof(e), "/etc/%s", file);
	return (put(p, words) != 0 || mount(p, e, NULL, MS_BIND, NULL) != 0 ?
	    -1 : 0);
}

/* This user's first range of 65536 ids or more in file: its start. */
static unsigned long
sub_of(const char *file, const char *user)
{
	char		line[512], *c1, *c2;
	unsigned long	s = 0, n;
	size_t		ul = strlen(user);
	FILE		*f;

	if ((f = fopen(file, "r")) == NULL)
		return (0);
	while (s == 0 && fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, user, ul) != 0 || line[ul] != ':')
			continue;
		c1 = line + ul + 1;
		if ((c2 = strchr(c1, ':')) == NULL)
			continue;
		n = strtoul(c2 + 1, NULL, 10);
		if (n >= VM_RANGE_IDS)
			s = strtoul(c1, NULL, 10);
	}
	(void)fclose(f);
	return (s);
}

/*
 * This test again, as root of namespaces of its own, for pass (PASS_IDS:
 * its gid 0 this user's gid; PASS_KVM: KVM_GID that gid, 0 not mapped):
 * its exit status once it started (it says so on the pipe TEST_VM_NS
 * names), or -1 with why there was none in why.
 */
static int
again(const char *pass, char *why, size_t n)
{
	struct passwd	*pw;
	unsigned long	 su, sg;
	char		 self[PATH_MAX], mu[64], mg[64], fd[16], c;
	ssize_t		 r;
	pid_t		 pid;
	int		 pf[2], st;

	if ((pw = getpwuid(getuid())) == NULL ||
	    (su = sub_of("/etc/subuid", pw->pw_name)) == 0 ||
	    (sg = sub_of("/etc/subgid", pw->pw_name)) == 0) {
		(void)snprintf(why, n, "no subordinate ids of 65536");
		return (-1);
	}
	if ((r = readlink("/proc/self/exe", self, sizeof(self) - 1)) < 0 ||
	    pipe(pf) != 0) {
		(void)snprintf(why, n, "%s", strerror(errno));
		return (-1);
	}
	self[r] = '\0';
	(void)snprintf(mu, sizeof(mu), "--map-users=%lu,100000,65536", su);
	(void)snprintf(mg, sizeof(mg), "--map-groups=%lu,100000,65536", sg);
	(void)snprintf(fd, sizeof(fd), "%d", pf[1]);
	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		(void)close(pf[0]);
		(void)setenv("TEST_VM_NS", fd, 1);
		(void)setenv("TEST_VM_NS_PASS", pass, 1);
		execlp("unshare", "unshare", "--map-user=0", strcmp(pass,
		    PASS_KVM) == 0 ? "--map-group=" KVM_GID : "--map-group=0",
		    mu, mg, "--mount", self, (char *)NULL);
		_exit(127);
	}
	(void)close(pf[1]);
	r = pid > 0 ? read(pf[0], &c, 1) : -1;
	(void)close(pf[0]);
	st = 0;
	while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (r == 1)
		return (WIFEXITED(st) ? WEXITSTATUS(st) : 1);
	(void)snprintf(why, n, "no user namespace over this user's "
	    "subordinate ids: unshare exited %d", WIFEXITED(st) ?
	    WEXITSTATUS(st) : -1);
	return (-1);
}

/* A controlling tty of the test's own, a pty's: setsid has one to lose. */
static int
own_tty(void)
{
	int	m, s;

	if (setsid() < 0 || (m = posix_openpt(O_RDWR | O_NOCTTY)) < 0 ||
	    grantpt(m) != 0 || unlockpt(m) != 0 ||
	    (s = open(ptsname(m), O_RDWR | O_NOCTTY)) < 0)
		return (-1);
	return (ioctl(s, TIOCSCTTY, 0));
}

/* An abstract socket listening here, outside the work's Landlock. */
static int
listen_abstract(struct sockaddr_un *sa, socklen_t *len)
{
	int	s;

	memset(sa, 0, sizeof(*sa));
	sa->sun_family = AF_UNIX;
	(void)snprintf(sa->sun_path + 1, sizeof(sa->sun_path) - 1,
	    "test_vm_ns.%d", (int)getpid());
	*len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
	    strlen(sa->sun_path + 1));
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(s, (struct sockaddr *)sa, *len) != 0 || listen(s, 1) != 0)
		return (-1);
	return (s);
}

/* tmp, open_dir and the /etc fixtures, kvm's group line in group.  0/-1. */
static int
fixtures(const char *group)
{
	if (mkdtemp(tmp) == NULL || chmod(tmp, 0755) != 0)
		return (-1);
	(void)snprintf(open_dir, sizeof(open_dir), "%s/open", tmp);
	return (mkdir(open_dir, 0777) != 0 || chmod(open_dir, 01777) != 0 ||
	    bind_etc("subuid", VM_RANGE ":100000:65536\n") != 0 ||
	    bind_etc("subgid", VM_RANGE ":100000:65536\n") != 0 ||
	    bind_etc("passwd", "root:x:0:0::/root:/bin/sh\n") != 0 ||
	    bind_etc("group", group) != 0 ? -1 : 0);
}

/*
 * vm_become_range(100000, 100000, vm_kvm's gid, w) in a child, the work
 * work_ids when it becomes: the child's exit status, 3 when it did not.
 */
static int
become_kvm(const char *w)
{
	pid_t	pid;
	gid_t	kg;
	int	st = 0;

	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		if (vm_kvm(&kg) != 0 || vm_become_range(100000, 100000, &kg,
		    w) != 0)
			_exit(3);
		_exit(work_ids(NULL, w, NULL));
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		return (-1);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/* Anything of build name's in dir: its w (.name.*) or its log.  1/0. */
static int
made(const char *dir, const char *name)
{
	struct dirent	*e;
	char		 w[64], log[64];
	DIR		*d;
	int		 m = 0;

	(void)snprintf(w, sizeof(w), ".%s.", name);
	(void)snprintf(log, sizeof(log), "%s.log", name);
	if ((d = opendir(dir)) == NULL)
		return (1);
	while ((e = readdir(d)) != NULL)
		if (strncmp(e->d_name, w, strlen(w)) == 0 ||
		    strcmp(e->d_name, log) == 0)
			m = 1;
	(void)closedir(d);
	return (m);
}

/* gate's pipes: the work's file ready, the probe done, its words. */
static int	gate_ready[2], gate_done[2], gate_res[2];

/*
 * The hole vmb_gate closes: a file setuid and setgid to the work's ids,
 * 0755, in w made 0755; the work waits while another user probes it.
 */
static int
work_gate(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH], c;
	int	fd;

	if ((fd = open(vmb_at(p, sizeof(p), w, "x"), O_WRONLY | O_CREAT |
	    O_EXCL | O_CLOEXEC, 0755)) < 0 || write(fd, "#!/bin/sh\nexit 0\n",
	    17) != 17 || close(fd) != 0 || chmod(p, 06755) != 0 ||
	    chmod(w, 0755) != 0)
		return (1);
	if (write(gate_ready[1], "", 1) != 1 || read(gate_done[0], &c, 1) != 1)
		return (1);
	return (make(vmb_at(p, sizeof(p), w, "disk.qcow2")) != 0);
}

/* path run: 0 when it ran and exited 0, else its errno. */
static int
exec_err(const char *path)
{
	pid_t	pid;
	int	st = 0;

	if ((pid = fork()) == 0) {
		(void)execl(path, path, (char *)NULL);
		_exit(errno);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		return (-1);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/*
 * Another user, uid and gid 100001 (a range id not the gate's, as any
 * local user): once the work says ready, dir's .gate.* found, then its
 * mode and owner, and w, w/x opened and w/x run, into gate_res.
 */
static void
probe_gate(const char *dir)
{
	struct dirent	*e;
	struct stat	 sb;
	char		 g[PATH_MAX], q[PATH_MAX + 2], p[PATH_MAX + 4], b[256], c;
	DIR		*d;

	g[0] = '\0';
	(void)close(gate_ready[1]);
	(void)close(gate_done[0]);
	(void)close(gate_res[0]);
	if (setgroups(0, NULL) != 0 || setresgid(100001, 100001, 100001) !=
	    0 || setresuid(100001, 100001, 100001) != 0 ||
	    read(gate_ready[0], &c, 1) != 1 || (d = opendir(dir)) == NULL)
		_exit(1);
	while ((e = readdir(d)) != NULL)
		if (strncmp(e->d_name, ".gate.", 6) == 0)
			(void)snprintf(g, sizeof(g), "%s/%s", dir, e->d_name);
	(void)closedir(d);
	if (g[0] == '\0' || stat(g, &sb) != 0)
		_exit(1);
	(void)snprintf(q, sizeof(q), "%s/w", g);
	(void)snprintf(p, sizeof(p), "%s/x", q);
	(void)snprintf(b, sizeof(b), "gate %o uid %d w %d x %d run %d",
	    (unsigned)(sb.st_mode & 07777), (int)sb.st_uid,
	    open_err(q, O_RDONLY | O_DIRECTORY),
	    open_err(p, O_RDONLY), exec_err(p));
	(void)write(gate_res[1], b, strlen(b));
	(void)write(gate_done[1], "", 1);
	_exit(0);
}

/*
 * gate: the work's setuid file in w, both 0755, out of another user's
 * reach while the work runs; the gate gone after.  noacl: a dir on
 * ramfs, no ACL there: refused before the work runs, nothing left.
 */
static void
gate_check(const char *dir)
{
	char		b[256], ra[64], rd[80];
	ssize_t		n = -1;
	pid_t		pid;
	unsigned	mode = 0;
	int		rc, st = 0, k, uid = -1, ew = 0, ex = 0, er = 0;

	b[0] = '\0';
	if (pipe(gate_ready) != 0 || pipe(gate_done) != 0 ||
	    pipe(gate_res) != 0) {
		tally_fail("pipe: %s", strerror(errno));
		return;
	}
	(void)fflush(stdout);
	if ((pid = fork()) == 0)
		probe_gate(dir);
	(void)close(gate_res[1]);
	(void)close(gate_done[1]);
	sealed = 0;
	rc = pid < 0 ? -1 : vmb_build("gate", dir, 0, work_gate, NULL,
	    NULL);
	/* The probe gone, the work not left waiting either way. */
	(void)close(gate_ready[1]);
	if (pid > 0) {
		n = read(gate_res[0], b, sizeof(b) - 1);
		(void)waitpid(pid, &st, 0);
	}
	if (n > 0)
		b[n] = '\0';
	(void)close(gate_ready[0]);
	(void)close(gate_done[0]);
	(void)close(gate_res[0]);
	tally_check(rc == 0 && sealed, "a work behind its gate: done, sealed "
	    "(%d)", rc);
	k = sscanf(b, "gate %o uid %d w %d x %d run %d", &mode, &uid, &ew,
	    &ex, &er);
	tally_check(k == 5 && mode == 0710 && uid == 0, "the gate root's, "
	    "0710: its ACL's mask the group bits (\"%s\")", b);
	tally_check(k == 5 && ew == EACCES && ex == EACCES && er == EACCES,
	    "another user: w 0755 and its setuid, setgid 06755 file neither opened nor "
	    "run, EACCES (\"%s\")", b);
	tally_check(!made(dir, "gate"), "the gate removed");

	/* noacl */
	(void)snprintf(ra, sizeof(ra), "%s/ramfs", tmp);
	(void)snprintf(rd, sizeof(rd), "%s/images", ra);
	if (mkdir(ra, 0755) != 0 || mount("ramfs", ra, "ramfs", 0,
	    "mode=0755") != 0) {
		tally_skip_note(1, "no ramfs mount: %s", strerror(errno));
		return;
	}
	sealed = 0;
	rc = vmb_build("noacl", rd, 0, work_ids, NULL, NULL);
	tally_check(rc == 1 && !sealed && !made(rd, "noacl"), "a dir with no "
	    "POSIX ACL (ramfs): refused, the work never run, nothing left "
	    "(%d)", rc);
	(void)umount(ra);
}

/* PASS_IDS: the test's gid 0 mapped, vmb_build's own hand-back works. */
static void
pass_ids(int abi, int dev)
{
	char	dir[64], p[PATH_MAX], w2[64], b[1024];
	pid_t	pid;
	int	rc, st;

	(void)snprintf(dir, sizeof(dir), "%s/images", tmp);

	/* ids */
	(void)setenv("SSH_AUTH_SOCK", "/x", 1);
	rc = vmb_build("ids", dir, 0, work_ids, NULL, NULL);
	(void)snprintf(p, sizeof(p), "%s/ids.log", dir);
	slurp(p, b, sizeof(b));
	tally_check(rc == 0 && sealed, "the work's build: done, sealed (%d)",
	    rc);
	tally_check(strstr(b, "uid_map 0 100000 65536 ") != NULL &&
	    strstr(b, "gid_map 0 100000 65536 ") != NULL,
	    "maps: 0 100000 65536, the range's alone (\"%s\")", b);
	tally_check(strstr(b, "uid 0 gid 0 groups - pid 1 ") != NULL,
	    "the work root of its namespace, no group, its pid 1 (\"%s\")",
	    b);
	tally_check(strstr(b, " nnp 1 ") != NULL && strstr(b, " tty 0 ") !=
	    NULL, "no new privileges, no controlling tty (\"%s\")", b);
	tally_check(strstr(b, " env HOME=w,LANG=C,PATH=" INSTALL_EXEC_PATH
	    ",TMPDIR=w\n") != NULL, "the work's environment PATH, HOME and "
	    "TMPDIR w, LANG C alone (\"%s\")", b);
	tally_check(strstr(b, " agent 0 ") != NULL, "SSH_AUTH_SOCK, the "
	    "caller's, not the work's (\"%s\")", b);
	(void)snprintf(p, sizeof(p), "%s/escape-ids", open_dir);
	if (abi < 6)
		tally_skip_note(1, "Landlock ABI %d: no scopes, so an "
		    "abstract socket outside is in the work's reach", abi);
	else
		tally_check(strstr(b, " abstract 1 ") != NULL,
		    "an abstract socket listening outside: EPERM to the work "
		    "(\"%s\")", b);
	tally_check(strstr(b, " escape 13 ") != NULL && access(p, F_OK) != 0,
	    "a file outside w, in a directory anyone may write: EACCES, none "
	    "made (\"%s\")", b);
	if (!dev)
		tally_skip_note(1, "no /dev/kvm to bind /dev/zero over");
	else
		tally_check(strstr(b, " kvm 13 ") != NULL, "no KVM build: "
		    "/dev/kvm not written, EACCES (\"%s\")", b);

	/* escape */
	sealed = 0;
	rc = vmb_build("escape", dir, 0, work_escape, NULL, NULL);
	(void)snprintf(p, sizeof(p), "%s/escape", open_dir);
	tally_check(rc != 0 && !sealed && access(p, F_OK) != 0,
	    "a work that must write outside w: the build fails, nothing "
	    "made, nothing sealed (%d)", rc);

	/* nomap */
	(void)snprintf(w2, sizeof(w2), "%s/w2", tmp);
	(void)snprintf(p, sizeof(p), "%s/w2/ran", tmp);
	(void)mkdir(w2, 0777);
	(void)chmod(w2, 0777);
	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		if (vm_become_range(300000, 300000, 0, w2) != 0)
			_exit(3);
		_exit(make(p));
	}
	st = 0;
	if (pid > 0)
		(void)waitpid(pid, &st, 0);
	tally_check(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 3,
	    "ids the outer namespace does not map: refused (%d)",
	    WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	tally_check(access(p, F_OK) != 0, "and the work never ran");

	/* gate */
	gate_check(dir);

	/*
	 * kvm0, nokvm: the bound group file written again, not bound
	 * again; vmb_build past its /dev/kvm check, the one bound.
	 */
	if (!dev) {
		tally_skip_note(2, "no /dev/kvm to bind /dev/zero over: a KVM "
		    "build refused for that first");
		return;
	}
	(void)snprintf(b, sizeof(b), "%s/group", tmp);
	sealed = 0;
	rc = put(b, "root:x:0:\nkvm:x:0:\n") != 0 ? -1 :
	    vmb_build("kvm0", dir, 1, work_ids, NULL, NULL);
	tally_check(rc == 1 && !sealed && !made(dir, "kvm0"), "a KVM build "
	    "whose group kvm is gid 0, root's: refused before anything is "
	    "made, the work never run (%d)", rc);
	rc = put(b, "root:x:0:\n") != 0 ? -1 :
	    vmb_build("nokvm", dir, 1, work_ids, NULL, NULL);
	tally_check(rc == 1 && !sealed && !made(dir, "nokvm"), "a KVM build "
	    "with no group kvm: refused before anything is made, the work "
	    "never run (%d)", rc);
}

/*
 * PASS_KVM: kvm KVM_GID, which this pass maps; its gid 0 not mapped,
 * so vm_become_range is called whole, without vmb_build's hand-back.
 */
static void
pass_kvm(int abi, int dev)
{
	char	w[64], p[PATH_MAX], b[1024];
	int	rc;

	(void)snprintf(w, sizeof(w), "%s/w", tmp);
	(void)snprintf(p, sizeof(p), "%s/console.log", w);
	if (mkdir(w, 0700) != 0 || chown(w, 100000, 100000) != 0) {
		tally_fail("%s: %s", w, strerror(errno));
		return;
	}

	/* kvm */
	if (!dev)
		tally_skip_note(6, "no /dev/kvm to bind /dev/zero over, so a "
		    "KVM work's Landlock fails it");
	else {
		rc = become_kvm(w);
		slurp(p, b, sizeof(b));
		tally_check(rc == 0, "a KVM work: done (%d)", rc);
		tally_check(strstr(b, "uid_map 0 100000 65536 ") != NULL &&
		    strstr(b, "gid_map 0 100000 65536,65536 " KVM_GID " 1 ") !=
		    NULL, "maps: the range's, and gid 65536 kvm's (\"%s\")", b);
		tally_check(strstr(b, "uid 0 gid 0 groups 65536 pid 1 ") !=
		    NULL, "its root's one group 65536, kvm (\"%s\")", b);
		tally_check(strstr(b, " kvm 0 ") != NULL, "/dev/kvm written "
		    "(\"%s\")", b);
		if (abi < 5)
			tally_skip_note(1, "Landlock ABI %d: no device ioctls "
			    "held", abi);
		else
			tally_check(strstr(b, " kvmioctl 25 ") != NULL,
			    "/dev/kvm's ioctls taken, ENOTTY of /dev/zero's "
			    "(\"%s\")", b);
		tally_check(strstr(b, " escape 13 ") != NULL &&
		    strstr(b, " full 13 ") != NULL && (abi < 5 ||
		    strstr(b, " fullioctl 13 ") != NULL), "/dev/full neither "
		    "written nor its ioctls%s, a file outside w refused "
		    "(\"%s\")", abi < 5 ? " (ioctls: ABI under 5)" : "", b);
	}
}

int
main(void)
{
	char		why[256];
	const char	*fd, *pass;
	int		rc, r2, ls, abi, dev, kvm;

	if ((fd = getenv("TEST_VM_NS")) == NULL) {
		(void)snprintf(why, sizeof(why), "root: a range's ids would be "
		    "the host's");
		if (geteuid() != 0 && (rc = again(PASS_IDS, why,
		    sizeof(why))) >= 0) {
			if ((r2 = again(PASS_KVM, why, sizeof(why))) < 0) {
				tally_plan(NCHECK_KVM);
				tally_skip_note(NCHECK_KVM, "%s", why);
				r2 = tally_done();
			}
			return (rc != 0 ? rc : r2);
		}
		tally_plan(NCHECK_IDS + NCHECK_KVM);
		tally_skip_note(NCHECK_IDS + NCHECK_KVM, "%s", why);
		return (tally_done());
	}
	(void)write(atoi(fd), "", 1);
	(void)close(atoi(fd));
	kvm = (pass = getenv("TEST_VM_NS_PASS")) != NULL &&
	    strcmp(pass, PASS_KVM) == 0;
	tally_plan(kvm ? NCHECK_KVM : NCHECK_IDS);
	abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0,
	    LANDLOCK_CREATE_RULESET_VERSION);
	if (!kvm) {
		rc = own_tty();
		tally_check(rc == 0 && tty_nr() != 0, "the test holds a "
		    "controlling tty of its own, for the work to lose (%ld)",
		    tty_nr());
		if ((ls = listen_abstract(&abs_sa, &abs_len)) < 0) {
			tally_fail("an abstract socket: %s", strerror(errno));
			return (tally_done());
		}
	}
	if (fixtures(kvm ? "root:x:0:\nkvm:x:" KVM_GID ":\n" :
	    "root:x:0:\n") != 0) {
		tally_fail("the fixtures: %s", strerror(errno));
		goto out;
	}
	dev = access("/dev/kvm", F_OK) == 0 && mount("/dev/zero", "/dev/kvm",
	    NULL, MS_BIND, NULL) == 0;
	if (kvm)
		pass_kvm(abi, dev);
	else
		pass_ids(abi, dev);
	tally_check(geteuid() == 0, "run as root of a namespace of its own");
out:
	(void)remove_beneath(AT_FDCWD, tmp);
	return (tally_done());
}
