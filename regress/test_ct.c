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
 * test_ct -- swmtool ct with no privilege: nothing run, no namespace,
 * no cgroup.
 *
 *   conf      ct_conf_parse (vm_conf.c): the defaults (runsvdir over
 *	       Void's default services, no limit, no net); each key; init
 *	       split at blanks, or a list; each refusal at its line: an
 *	       unknown key, a bad size, number, net or bind, a value twice,
 *	       a box's init (/sbin/init, runit, runit-init, /etc/runit/2),
 *	       a relative init, and vm's YAML rules (an anchor)
 *   range     ct_range_scan (vm_deps.c): a container's line found, two
 *	       containers' each; refused: no line, short, out of the
 *	       window, meeting another line (the build range); start 0:
 *	       the lowest aligned start no line meets, ct's lines and the
 *	       build's skipped over
 *   service   sv_lay (sv.c) into a sandbox: a container's run, no
 *	       control/t; a temporary one's run, down and finish; a VM's
 *	       control/t
 *   past      seccomp_install_past: a syscall past the last ENOSYS
 *   killed    the kill's mark: made, read, cleared, no link followed;
 *	       vm list -v and ct list -v say it
 *   args      swmtool ct: usage, a bad name, not root, list with none
 */

#include "installer/ct.h"
#include "lib/libsession/seccomp.h"
#include "tally.h"

#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	W[] = "/tmp/test_ct.XXXXXX";

/* ct_conf_parse of y: its return, c, err in why. */
static int
conf(const char *y, struct ct_conf *c, char *why, size_t n)
{
	why[0] = '\0';
	return (ct_conf_parse("t.yaml", y, strlen(y), c, why, n));
}

/* y refused, its why starting with want. */
static void
refused(const char *y, const char *want, const char *what)
{
	struct ct_conf	c;
	char		why[512];
	int		rc;

	rc = conf(y, &c, why, sizeof(why));
	tally_check(rc == -1 && strncmp(why, want, strlen(want)) == 0,
	    "conf: %s refused (\"%s\")", what, why);
}

/* W/rel's words, n bytes at most; "" when unread. */
static void
slurp(const char *rel, char *b, size_t n)
{
	char	p[PATH_MAX];
	ssize_t	r;
	int	fd;

	b[0] = '\0';
	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	if ((fd = open(p, O_RDONLY)) < 0)
		return;
	if ((r = read(fd, b, n - 1)) > 0)
		b[r] = '\0';
	(void)close(fd);
}

/* W/rel's mode, or -1. */
static mode_t
mode_of(const char *rel)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	return (lstat(p, &sb) == 0 ? sb.st_mode & 07777 : (mode_t)-1);
}

/*
 * out has a row whose first word is name and whose word col (from 0) is
 * want: the stop column, after vmnat0 (vm, 8) or after range (ct, 7).
 */
static int
has_row(const char *out, const char *name, int col, const char *want)
{
	const char	*l;
	char		 row[512], w[10][32];
	size_t		 n;

	for (l = out; *l != '\0'; l += n + (l[n] == '\n')) {
		n = strcspn(l, "\n");
		if (n >= sizeof(row))
			continue;
		memcpy(row, l, n);
		row[n] = '\0';
		if (sscanf(row, "%31s %31s %31s %31s %31s %31s %31s %31s %31s "
		    "%31s", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8],
		    w[9]) <= col || strcmp(w[0], name) != 0)
			continue;
		return (strcmp(w[col], want) == 0);
	}
	return (0);
}

/* cmd's output (stdout and stderr) into out, n bytes; its exit, or -1. */
static int
run(const char *cmd, char *out, size_t n)
{
	FILE	*f;
	size_t	 k;
	int	 st;

	out[0] = '\0';
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	k = fread(out, 1, n - 1, f);
	out[k] = '\0';
	st = pclose(f);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static void
t_conf(void)
{
	struct ct_conf	c;
	char		why[512];
	int		rc;

	rc = conf("net: none\n", &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[0], CT_INIT) == 0 &&
	    strcmp(c.init[1], "-P") == 0 && strcmp(c.init[2], CT_SVDIR) == 0 &&
	    c.init[3] == NULL && c.memory == -1 && c.cpus == 0 &&
	    c.pids == -1 && c.net == CT_NET_NONE && c.nbind == 0,
	    "conf: defaults, runsvdir -P %s, no limit (%s)", CT_SVDIR, why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("init: /usr/bin/httpd  web\t--port 3000\nmemory: 1G\n"
	    "cpus: 2\npids: 4096\nnet: host\nbind:\n  - /srv/d:/data\n"
	    "  - /srv/r:/etc/ro:ro\n", &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[0], "/usr/bin/httpd") == 0 &&
	    strcmp(c.init[1], "web") == 0 && strcmp(c.init[2], "--port") ==
	    0 && strcmp(c.init[3], "3000") == 0 && c.init[4] == NULL &&
	    c.memory == 1073741824 && c.cpus == 2 && c.pids == 4096 &&
	    c.net == CT_NET_HOST && c.nbind == 2 &&
	    strcmp(c.bind[0].host, "/srv/d") == 0 &&
	    strcmp(c.bind[0].path, "/data") == 0 && !c.bind[0].ro &&
	    strcmp(c.bind[1].path, "/etc/ro") == 0 && c.bind[1].ro,
	    "conf: each key; init split at blanks; bind :ro (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("init:\n  - /bin/sh\n  - -c\n  - sleep 1\nmemory: 512M\n",
	    &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[0], "/bin/sh") == 0 &&
	    strcmp(c.init[1], "-c") == 0 && strcmp(c.init[2], "sleep") == 0 &&
	    strcmp(c.init[3], "1") == 0 && c.memory == 512 * 1048576,
	    "conf: init a list, each item split too; 512M (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);

	refused("drive: x\n", "t.yaml:1: drive: not a container's key",
	    "an unknown key");
	refused("memory: 1X\n", "t.yaml:1: memory: a size", "a bad size");
	refused("memory: 0\n", "t.yaml:1: memory: a size", "a size of 0");
	refused("memory: [1G, 2G]\n", "t.yaml:1: memory: one value",
	    "a size twice");
	refused("cpus: 0\n", "t.yaml:1: cpus: one number", "0 CPUs");
	refused("cpus: 1025\n", "t.yaml:1: cpus: one number", "1025 CPUs");
	refused("pids: 2x\n", "t.yaml:1: pids: one number", "a bad pids");
	refused("net: lan0\n", "t.yaml:1: net: lan0 and vmnat0: not yet",
	    "net lan0");
	refused("net: wifi\n", "t.yaml:1: net: none or host", "a bad net");
	refused("net: [none, host]\n", "t.yaml:1: net: one value",
	    "net twice");
	refused("bind: srv:/d\n", "t.yaml:1: bind: host:path", "a relative "
	    "host");
	refused("bind: /srv:/a/../etc\n", "t.yaml:1: bind: host:path",
	    "a path with ..");
	refused("bind: /srv\n", "t.yaml:1: bind: host:path", "no path");
	refused("bind: /srv:/d:rw\n", "t.yaml:1: bind: host:path", "rw");
	refused("bind: /srv:/d/\n", "t.yaml:1: bind: host:path",
	    "a path ending in /");
	refused("init: /sbin/init\n", "t.yaml: init: /sbin/init: a box's",
	    "/sbin/init");
	refused("init: /usr/bin/runit-init\n", "t.yaml: init: /usr/bin/"
	    "runit-init: a box's", "runit-init");
	refused("init: /etc/runit/2\n", "t.yaml: init: /etc/runit/2: a box's",
	    "runit's stage 2");
	refused("init: sh\n", "t.yaml: init: sh: not absolute",
	    "a relative init");
	refused("init:\n", "t.yaml:1: init: a value", "an empty init");
	refused("net: &a none\n", "t.yaml:1: an anchor", "an anchor");
	refused("net: none\nnet: host\n", "t.yaml:2: net: twice",
	    "a key twice");
}

static void
t_range(void)
{
	unsigned long	next;
	char		why[256];
	const char	*two = "marco:100000:31072\nct:131072:65536\n"
	    "scrotwmos-build:196608:65536\n# a comment\nct:262144:65536\n";
	int		rc;

	rc = ct_range_scan(two, strlen(two), 131072, &next, why, sizeof(why));
	tally_check(rc == 0, "range: ct:131072 found (%s)", why);
	rc = ct_range_scan(two, strlen(two), 262144, &next, why, sizeof(why));
	tally_check(rc == 0, "range: a second container's, ct:262144 (%s)",
	    why);
	rc = ct_range_scan(two, strlen(two), 0, &next, why, sizeof(why));
	tally_check(rc == 0 && next == 327680, "range: free, past both ct "
	    "and the build's: %lu (%s)", next, why);
	rc = ct_range_scan(two, strlen(two), 393216, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "no ct:393216:65536") == 0,
	    "range: no line refused (%s)", why);
	rc = ct_range_scan("ct:131072:4096\n", 15, 131072, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strcmp(why, "ct:131072:4096: not 65536 ids") ==
	    0, "range: short refused (%s)", why);
	rc = ct_range_scan("ct:65536:65536\n", 15, 65536, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strncmp(why, "ct 65536:65536: not", 19) == 0,
	    "range: below the window refused (%s)", why);
	rc = ct_range_scan("ct:458752:65536\n", 16, 458752, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strncmp(why, "ct 458752:65536: not", 20) == 0,
	    "range: into the sessions' uids refused (%s)", why);
	rc = ct_range_scan("ct:196608:65536\nscrotwmos-build:200000:65536\n",
	    45, 196608, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "ct 196608:65536 meets "
	    "scrotwmos-build's 200000:65536") == 0,
	    "range: meeting the build range refused (%s)", why);
	rc = ct_range_scan("ct:x:1\n", 7, 131072, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "line 1: not name:start:count") ==
	    0, "range: a bad line refused (%s)", why);
}

/* The kind's user: none, sockets are not opened here. */
static int
no_user(uid_t *uid, gid_t *gid)
{
	(void)uid;
	(void)gid;
	return (-1);
}

static void
t_service(void)
{
	char			 sv[PATH_MAX], svc[PATH_MAX], run[PATH_MAX];
	char			 b[1024];
	struct sv_kind		 ct = { "ct", "/nonexistent", NULL, NULL,
	    NULL, "/var/log", "/usr/local/bin/swmtool", 0, no_user };
	struct sv_kind		 vm = { "vm", "/nonexistent", NULL, NULL,
	    NULL, "/var/log", "/usr/local/bin/swmtool", 1, no_user };

	(void)snprintf(sv, sizeof(sv), "%s/sv", W);
	(void)snprintf(svc, sizeof(svc), "%s/service", W);
	(void)snprintf(run, sizeof(run), "%s/run", W);
	(void)mkdir(sv, 0755);
	ct.sv = vm.sv = sv;
	ct.service = vm.service = svc;
	ct.run = vm.run = run;

	tally_check(sv_lay(&ct, "web", 0) == 0, "service: ct web laid");
	slurp("sv/ct-web/run", b, sizeof(b));
	tally_check(strcmp(b, "#!/bin/sh\n# scrotwmos: swmtool ct, web\n"
	    "exec 2>&1\nexec /usr/local/bin/swmtool ct run web\n") == 0 &&
	    mode_of("sv/ct-web/run") == 0755, "service: its run, 0755 (%s)",
	    b);
	slurp("sv/ct-web/log/run", b, sizeof(b));
	tally_check(strcmp(b, "#!/bin/sh\nmkdir -p /var/log/ct-web\nexec svlogd "
	    "-tt /var/log/ct-web\n") == 0 && mode_of("sv/ct-web/log/run") ==
	    0755, "service: its log, svlogd in /var/log/ct-web (%s)", b);
	tally_check(mode_of("sv/ct-web/control") == (mode_t)-1 &&
	    mode_of("sv/ct-web/down") == (mode_t)-1,
	    "service: no control/t (runsv's TERM is the stop), no down");
	tally_check(sv_lay(&ct, "web", 1) == 0, "service: temp laid");
	slurp("run/web.sv/run", b, sizeof(b));
	tally_check(strstr(b, "ct run --temp web\n") != NULL,
	    "service: temp's run --temp (%s)", b);
	slurp("run/web.sv/finish", b, sizeof(b));
	tally_check(strstr(b, "exec rm -f ") != NULL &&
	    strstr(b, "/service/ct-web.temp\n") != NULL &&
	    mode_of("run/web.sv/down") == 0644,
	    "service: temp's finish removes its link; down (%s)", b);
	tally_check(sv_lay(&vm, "t1", 0) == 0, "service: vm t1 laid");
	slurp("sv/vm-t1/control/t", b, sizeof(b));
	tally_check(strstr(b, "exec /usr/local/bin/swmtool vm term t1\n") !=
	    NULL, "service: a VM's control/t, its power button (%s)", b);
}

/*
 * seccomp_install_past in a child: pidfd_open, past the last, ENOSYS;
 * getppid, before it, its answer.
 */
static void
t_past(void)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == 0) {
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
		    seccomp_install_past(SYS_pidfd_open - 1,
		    SECCOMP_RET_ERRNO | ENOSYS) != 0)
			_exit(2);
		if (syscall(SYS_pidfd_open, getpid(), 0) != -1 ||
		    errno != ENOSYS)
			_exit(3);
		_exit(getppid() > 0 ? 0 : 4);
	}
	st = -1;
	if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st))
		st = WEXITSTATUS(st);
	tally_check(st == 0, "past: a syscall past the last ENOSYS, one before "
	    "it answered (%d)", st);
}

/*
 * The kill's mark (sv.c): made, read "kill", gone, read "-"; a link
 * planted at its path not followed.  vm list -v and ct list -v, in a user
 * and mount namespace of the test's own (tmpfs on /var/lib, /run): a VM
 * and a container with the mark "kill", one without "-".
 */
static void
t_killed(void)
{
	char	p[PATH_MAX], t[PATH_MAX], cmd[2 * PATH_MAX], out[2048];
	int	rc;

	(void)snprintf(p, sizeof(p), "%s/a.killed", W);
	sv_killed_mark(p, 1);
	tally_check(strcmp(sv_killed(p), "kill") == 0, "killed: marked");
	sv_killed_mark(p, 0);
	tally_check(strcmp(sv_killed(p), "-") == 0, "killed: cleared");
	(void)snprintf(t, sizeof(t), "%s/elsewhere", W);
	(void)symlink(t, p);
	sv_killed_mark(p, 1);
	tally_check(access(t, F_OK) != 0 && strcmp(sv_killed(p), "?") == 0,
	    "killed: a link at its path not followed, read \"?\"");
	(void)snprintf(cmd, sizeof(cmd), "unshare --map-root-user --mount sh "
	    "-c 'mount -t tmpfs t /var/lib && mount -t tmpfs t /run && "
	    "mkdir -p /var/lib/scrotwmos/vm /var/lib/scrotwmos/ct /run/ct/c1 "
	    "&& cd /var/lib/scrotwmos && echo \"m: 1G\" > vm/v1.yaml && "
	    "echo \"m: 1G\" > vm/v2.yaml && : > vm/v1.killed && "
	    "echo \"net: none\" > ct/c1.yaml && echo \"net: none\" > ct/c2.yaml "
	    "&& : > /run/ct/c1/killed && %s vm list -v && %s ct list -v' "
	    "2>&1", SWMTOOL, SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 0 && strstr(out, " stop image\n") != NULL &&
	    has_row(out, "v1", 8, "kill") && has_row(out, "v2", 8, "-") &&
	    strstr(out, " net  range  stop\n") != NULL &&
	    has_row(out, "c1", 7, "kill") && has_row(out, "c2", 7, "-"),
	    "killed: list -v says kill for the marked, - else (%d)\n%s", rc,
	    out);
}

static void
t_args(void)
{
	char	cmd[PATH_MAX + 64], out[1024];
	int	rc;

	(void)snprintf(cmd, sizeof(cmd), "%s ct 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2 && strncmp(out, "usage: swmtool ct start", 23) ==
	    0, "args: no command: usage, 2 (%d)", rc);
	(void)snprintf(cmd, sizeof(cmd), "%s ct frob web 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2, "args: an unknown command: 2 (%d)", rc);
	(void)snprintf(cmd, sizeof(cmd), "%s ct start ../x 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2 && strstr(out, "../x: not a container's name") !=
	    NULL, "args: a bad name: 2 (%s)", out);
	if (geteuid() != 0) {
		(void)snprintf(cmd, sizeof(cmd), "%s ct start web 2>&1",
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 1 && strcmp(out, "ct: needs root\n") == 0,
		    "args: start not root: refused (%s)", out);
		(void)snprintf(cmd, sizeof(cmd), "%s ct exec web id 2>&1",
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 1 && strcmp(out, "ct: needs root\n") == 0,
		    "args: exec not root: refused (%s)", out);
	} else
		tally_skip("args: not root's refusals: root");
	(void)snprintf(cmd, sizeof(cmd), "%s ct start --temp 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2, "args: --temp with no name: usage (%d)", rc);
	(void)snprintf(cmd, sizeof(cmd), "%s ct list -x 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2, "args: list -x: usage (%d)", rc);
}

int
main(void)
{
	char	b[PATH_MAX + 16];

	tally_plan(55);
	if (mkdtemp(W) == NULL) {
		tally_fail("mkdtemp");
		return (tally_done());
	}
	t_conf();
	t_range();
	t_service();
	t_past();
	t_killed();
	t_args();
	(void)snprintf(b, sizeof(b), "rm -rf -- %s", W);
	(void)system(b);
	return (tally_done());
}
