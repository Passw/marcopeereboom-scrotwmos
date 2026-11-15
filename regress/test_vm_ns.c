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
 * test_vm_ns -- the build range's work for real (vm_range.c under
 * vmb_build), with no privilege: the test runs itself again as root of
 * a user and mount namespace of its own (unshare(1), newuidmap), its
 * ids 100000 up this user's subordinate ones, a range at 100000 bound
 * over /etc/subuid and /etc/subgid.  No such namespace: skipped, said.
 *
 *   ids       the test holds a pty as its controlling tty; the work reads
 *	       its own maps and ids into its log: 0 100000 65536 for both,
 *	       root, pid 1, no new privileges, no controlling tty; a file
 *	       made outside w refused (Landlock), though its directory is
 *	       anyone's; an abstract socket the test listens on, refused
 *	       (Landlock's scope, ABI 6; an older kernel's is said).
 *   escape    a work whose file outside w is made fails the build;
 *	       none is made, nothing sealed.
 *   nomap     vm_become_range over ids the outer namespace does not map:
 *	       the map's write refused, the work never run.
 */

#include "installer/vm.h"
#include "lib/libsession/beneath.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>

#include <linux/landlock.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NCHECK	11

static char	tmp[] = "/tmp/test_vm_ns.XXXXXX";
static char	open_dir[64];		/* tmp/open, 1777 */
static int	sealed;
static struct sockaddr_un	abs_sa;	/* the test's abstract socket */
static socklen_t	abs_len;

/* The pieces vmb_build calls that are neither its file's nor ours. */
int
vm_user(uid_t *uid, gid_t *gid)
{
	return (-1);
}

int
vm_become(uid_t uid, gid_t gid)
{
	return (-1);
}

int
vm_image_seal(const char *d, const char *image, const char *disk,
    const char *yaml)
{
	sealed = 1;
	return (0);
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

/* map, a /proc/self/ map's path: its one line, blanks squeezed, in b. */
static char *
map_of(const char *map, char *b, size_t n)
{
	unsigned long	i, o, c;
	char		m[256];

	if (sscanf(slurp(map, m, sizeof(m)), "%lu %lu %lu", &i, &o, &c) != 3)
		(void)snprintf(b, n, "? (%.64s)", m);
	else
		(void)snprintf(b, n, "%lu %lu %lu", i, o, c);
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

/* The work's own maps and ids into w/console.log; a file outside w. */
static int
work_ids(const void *arg, const char *w, const char *self)
{
	char	p[VMB_PATH], m[256], g[256], st[4096], *nnp;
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
	fprintf(f, "uid_map %s gid_map %s uid %d gid %d pid %d nnp %c tty %ld "
	    "escape %d abstract %d\n", m, g, (int)getuid(), (int)getgid(),
	    (int)getpid(), nnp != NULL ? nnp[strcspn(nnp, "01")] : '?',
	    tty_nr(), e, a);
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
 * This test again, as root of namespaces of its own: its exit status
 * once it started (it says so on the pipe TEST_VM_NS names), or -1 with
 * why there was none in why.
 */
static int
again(char *why, size_t n)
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
		execlp("unshare", "unshare", "--map-root-user", mu, mg,
		    "--mount", self, (char *)NULL);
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

int
main(void)
{
	char		dir[64], p[PATH_MAX], w2[64], b[1024], why[256];
	const char	*fd;
	pid_t		pid;
	int		rc, st, ls, abi;

	if ((fd = getenv("TEST_VM_NS")) == NULL) {
		(void)snprintf(why, sizeof(why), "root: a range's ids would be "
		    "the host's");
		if (geteuid() != 0 && (rc = again(why, sizeof(why))) >= 0)
			return (rc);
		tally_plan(NCHECK);
		tally_skip_note(NCHECK, "%s", why);
		return (tally_done());
	}
	(void)write(atoi(fd), "", 1);
	(void)close(atoi(fd));
	tally_plan(NCHECK);
	rc = own_tty();
	tally_check(rc == 0 && tty_nr() != 0, "the test holds a controlling "
	    "tty of its own, for the work to lose (%ld)", tty_nr());
	abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0,
	    LANDLOCK_CREATE_RULESET_VERSION);
	if ((ls = listen_abstract(&abs_sa, &abs_len)) < 0) {
		tally_fail("an abstract socket: %s", strerror(errno));
		return (tally_done());
	}
	if (mkdtemp(tmp) == NULL || chmod(tmp, 0755) != 0) {
		tally_fail("mkdtemp");
		return (tally_done());
	}
	(void)snprintf(open_dir, sizeof(open_dir), "%s/open", tmp);
	(void)snprintf(dir, sizeof(dir), "%s/images", tmp);
	if (mkdir(open_dir, 0777) != 0 || chmod(open_dir, 01777) != 0 ||
	    bind_etc("subuid", VM_RANGE ":100000:65536\n") != 0 ||
	    bind_etc("subgid", VM_RANGE ":100000:65536\n") != 0 ||
	    bind_etc("passwd", "root:x:0:0::/root:/bin/sh\n") != 0 ||
	    bind_etc("group", "root:x:0:\n") != 0) {
		tally_fail("the fixtures: %s", strerror(errno));
		goto out;
	}

	/* ids */
	rc = vmb_build("ids", dir, 2, VMB_RANGE, work_ids, NULL, NULL);
	(void)snprintf(p, sizeof(p), "%s/ids.log", dir);
	slurp(p, b, sizeof(b));
	tally_check(rc == 0 && sealed, "the work's build: done, sealed (%d)",
	    rc);
	tally_check(strstr(b, "uid_map 0 100000 65536") != NULL &&
	    strstr(b, "gid_map 0 100000 65536") != NULL,
	    "maps: 0 100000 65536, the range's (\"%s\")", b);
	tally_check(strstr(b, "uid 0 gid 0 pid 1 ") != NULL,
	    "the work root of its namespace, its pid 1 (\"%s\")", b);
	tally_check(strstr(b, " nnp 1 ") != NULL && strstr(b, " tty 0 ") !=
	    NULL, "no new privileges, no controlling tty (\"%s\")", b);
	(void)snprintf(p, sizeof(p), "%s/escape-ids", open_dir);
	if (abi < 6)
		tally_skip_note(1, "Landlock ABI %d: no scopes, so an "
		    "abstract socket outside is in the work's reach", abi);
	else
		tally_check(strstr(b, " abstract 1\n") != NULL,
		    "an abstract socket listening outside: EPERM to the work "
		    "(\"%s\")", b);
	tally_check(strstr(b, " escape 13 ") != NULL && access(p, F_OK) != 0,
	    "a file outside w, in a directory anyone may write: EACCES, none "
	    "made (\"%s\")", b);

	/* escape */
	sealed = 0;
	rc = vmb_build("escape", dir, 2, VMB_RANGE, work_escape, NULL, NULL);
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
		if (vm_become_range(300000, 300000, w2) != 0)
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
	tally_check(geteuid() == 0, "run as root of a namespace of its own");
out:
	(void)remove_beneath(AT_FDCWD, tmp);
	return (tally_done());
}
