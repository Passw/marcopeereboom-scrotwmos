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
 * swmtool ct -- byol's containers (doc/design-byol-containers.md): a
 * Void root each, a runit service each, as swmtool vm's VMs (sv.c).
 *
 *   swmtool ct start [--temp] <name>	run it (temporary: an overlay, its
 *					writes in a tmpfs)
 *   swmtool ct stop <name>		its init stopped, cgroup.kill
 *					CT_STOP_WAIT_S on
 *   swmtool ct restart <name>		stop, start
 *   swmtool ct list [-v]		name, state, pid, uptime, boot; -v:
 *					net and range
 *   swmtool ct console <name>		its console on this terminal
 *   swmtool ct enable|disable <name>	autostart at boot, or not
 *   swmtool ct exec <name> [command ...]  a command in it as its root; a
 *					shell without one
 *   swmtool ct run [--temp] <name>	runit's: the run step (ct_run.c)
 *
 * A container is CT_DIR/<name>.yaml (ct_conf_parse) and its root,
 * CT_DIR/<name>/, whose owner is its range's first uid and gid.  Its
 * service runs `swmtool ct run <name>`; runsv's TERM is its stop.
 */

#include "installer/ct.h"

#include <sys/stat.h>
#include <sys/syscall.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CT_UP_WAIT_S	15	/* the run's start to its pid file */
#define CT_PID_LEN	16

/* fill.c's byol_links put the installed swmtool there. */
static const struct sv_kind	ct_kind = { "ct", CT_DIR, CT_RUN, "/etc/sv",
    "/var/service", "/var/log", "/usr/local/bin/swmtool", 0, ct_user };

/* What ct start needs of the host: the maps' writers (Void's shadow). */
static const char *const	ct_need[] = { "newuidmap", "newgidmap", NULL };

static void
ct_usage(void)
{
	fprintf(stderr, "usage: swmtool ct start [--temp] <name>\n"
	    "       swmtool ct stop | restart | console <name>\n"
	    "       swmtool ct enable | disable <name>\n"
	    "       swmtool ct list [-v]\n"
	    "       swmtool ct exec <name> [command ...]\n");
}

int
ct_user(uid_t *uid, gid_t *gid)
{
	return (sv_user(CT_USER, uid, gid));
}

/* name's YAML read into c; with say, what is wrong said.  0, or -1. */
static int
ct_conf_of(const char *name, struct ct_conf *c, int say)
{
	char	file[PATH_MAX], why[512], *buf;
	size_t	len;
	int	rc;

	if (sv_yaml_read(&ct_kind, name, &buf, &len, file, sizeof(file)) !=
	    0) {
		if (say)
			warn("%s", file);
		return (-1);
	}
	rc = ct_conf_parse(file, buf, len, c, why, sizeof(why));
	free(buf);
	if (rc != 0 && say)
		warnx("%s", why);
	return (rc);
}

/*
 * name's root, CT_DIR/<name>: a directory, no link, its owner its
 * range's first uid and gid (not root's), each a ct line of /etc/subuid
 * and /etc/subgid (ct_range).  0, or -1 said.
 */
static int
ct_root(const char *name, uid_t *uid, gid_t *gid)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), CT_DIR "/%s", name);
	if (lstat(p, &sb) != 0) {
		warn("%s", p);
		return (-1);
	}
	if (!S_ISDIR(sb.st_mode) || sb.st_uid == 0 || sb.st_gid == 0) {
		warnx("%s: not a container's root: a directory its range "
		    "owns", p);
		return (-1);
	}
	*uid = sb.st_uid;
	*gid = sb.st_gid;
	return (ct_range(sb.st_uid, sb.st_gid));
}

/*
 * pid 1's host pid, CT_RUN/<name>/pid: the ct user's file, read with no
 * link followed and no FIFO waited on.  0, or -1.
 */
static int
ct_pid(const char *name, pid_t *pid)
{
	struct stat	 sb;
	char		 p[PATH_MAX], b[CT_PID_LEN], *end;
	ssize_t		 n;
	long		 v;
	int		 fd;

	(void)snprintf(p, sizeof(p), CT_RUN "/%s/pid", name);
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (-1);
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    (n = read(fd, b, sizeof(b) - 1)) <= 0) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	b[n] = '\0';
	errno = 0;
	v = strtol(b, &end, 10);
	if (errno != 0 || end == b || (*end != '\n' && *end != '\0') ||
	    v <= 1 || v > INT32_MAX)
		return (-1);
	*pid = (pid_t)v;
	return (0);
}

/*
 * Is pid name's pid 1: in its cgroup, CT_CGROUP/<name>/ct, and its
 * range's root (uid)?  The pid file is the ct user's to write; this is
 * what ct exec trusts.  1 or 0.
 */
static int
ct_pid_ok(const char *name, pid_t pid, uid_t uid)
{
	unsigned long	 r, e;
	FILE		*f;
	char		 p[64], line[256], want[256];
	int		 cg = 0, id = 0;

	(void)snprintf(want, sizeof(want), "0::/scrotwmos-ct/%s/ct\n", name);
	(void)snprintf(p, sizeof(p), "/proc/%d/cgroup", (int)pid);
	if ((f = fopen(p, "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strcmp(line, want) == 0)
			cg = 1;
	(void)fclose(f);
	(void)snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
	if ((f = fopen(p, "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "Uid: %lu %lu", &r, &e) == 2)
			id = r == (unsigned long)uid && e == (unsigned long)uid;
	(void)fclose(f);
	return (cg && id);
}

/* What start and enable check before a service is laid: said here. */
static int
ct_check(const char *name, struct ct_conf *c, uid_t *uid, gid_t *gid)
{
	uid_t	cuid;
	gid_t	cgid;

	if (ct_conf_of(name, c, 1) != 0)
		return (-1);
	if (ct_user(&cuid, &cgid) != 0 || ct_root(name, uid, gid) != 0) {
		ct_conf_free(c);
		return (-1);
	}
	return (0);
}

static int
ct_start(const char *name, int temp)
{
	struct ct_conf	c;
	struct sv	s;
	char		link[SV_PATH];
	uid_t		uid;
	gid_t		gid;
	pid_t		pid;
	int		i, rc;

	if (ct_check(name, &c, &uid, &gid) != 0)
		return (1);
	ct_conf_free(&c);
	if ((rc = sv_start(&ct_kind, name, temp)) != 0)
		return (rc < 0 ? 1 : 0);
	sv_link_path(&ct_kind, link, sizeof(link), name, temp);
	for (i = 0; i < CT_UP_WAIT_S * 10; i++) {
		if (ct_pid(name, &pid) == 0 && ct_pid_ok(name, pid, uid))
			break;
		sv_nap_ms(100);
	}
	if (i == CT_UP_WAIT_S * 10)
		warnx("%s: not up in %d s: its log, %s/ct-%s/current",
		    name, CT_UP_WAIT_S, ct_kind.log, name);
	else if (sv_status(link, &s) == 0 && s.up) {
		printf("%s: up%s, pid %ld\n", name, temp ? ", temp" : "",
		    (long)s.pid);
		return (0);
	} else
		warnx("%s: down", name);
	return (1);
}

static int
ct_stop(const char *name)
{
	struct sv	s;
	char		link[SV_PATH];
	int		temp, up;

	if ((up = sv_up(&ct_kind, name, &temp, &s)) < 0) {
		warn("%s", name);
		return (1);
	}
	if (!up) {
		printf("%s: down\n", name);
		return (0);
	}
	sv_link_path(&ct_kind, link, sizeof(link), name, temp);
	/* runsv's d: wanted down, and TERM to the run, which is the stop. */
	if (sv_ctl(link, 'd') != 0)
		return (1);
	printf("%s: stop\n", name);
	(void)fflush(stdout);
	if (sv_wait_down(link, CT_STOP_WAIT_S + SV_WAIT_S) == 0) {
		printf("%s: down\n", name);
		return (0);
	}
	if (sv_ctl(link, 'k') == 0 && sv_wait_down(link, SV_WAIT_S) == 0) {
		printf("%s: down, killed\n", name);
		return (0);
	}
	warnx("%s: still up", name);
	return (1);
}

static int
ct_restart(const char *name)
{
	struct sv	s;
	int		temp;

	if (sv_up(&ct_kind, name, &temp, &s) && ct_stop(name) != 0)
		return (1);
	return (ct_start(name, temp));
}

/* -v's words: the YAML's net, the root's range ("-" each unread). */
static void
ct_more(const char *name, char *net, size_t nn, char *range, size_t rn)
{
	struct ct_conf	c;
	struct stat	sb;
	char		p[PATH_MAX];

	(void)strlcpy(net, "?", nn);
	(void)strlcpy(range, "?", rn);
	if (ct_conf_of(name, &c, 0) == 0) {
		(void)strlcpy(net, c.net == CT_NET_HOST ? "host" : "none", nn);
		ct_conf_free(&c);
	}
	(void)snprintf(p, sizeof(p), CT_DIR "/%s", name);
	if (lstat(p, &sb) == 0 && S_ISDIR(sb.st_mode))
		(void)snprintf(range, rn, "%lu", (unsigned long)sb.st_uid);
}

static int
ct_list(int verbose)
{
	struct vm_name	*names;
	enum vm_state	 st;
	char		 up[32], pid[16], net[8], range[16], kp[SV_PATH];
	pid_t		 p;
	time_t		 since;
	int		 n, i;

	if ((n = sv_scan(&ct_kind, &names)) < 0)
		return (1);
	printf("%-*s %-5s %-8s %-7s %-4s%s\n", VM_NAME_MAX / 2, "name",
	    "state", "pid", "uptime", "boot", verbose ? " net  range  stop" : "");
	for (i = 0; i < n; i++) {
		if ((st = sv_state(&ct_kind, names[i].s, &p, &since)) ==
		    VM_UP || st == VM_TEMP) {
			(void)snprintf(pid, sizeof(pid), "%ld", (long)p);
			vm_uptime_str(up, sizeof(up), time(NULL) - since);
		} else {
			(void)strlcpy(pid, "-", sizeof(pid));
			(void)strlcpy(up, "-", sizeof(up));
		}
		printf("%-*s %-5s %-8s %-7s %-4s", VM_NAME_MAX / 2,
		    names[i].s, st == VM_DOWN ? "down" : st == VM_TEMP ?
		    "temp" : st == VM_UNKNOWN ? "?" : "up", pid, up,
		    sv_boot(&ct_kind, names[i].s));
		if (verbose) {
			ct_more(names[i].s, net, sizeof(net), range,
			    sizeof(range));
			ct_killed_path(names[i].s, kp, sizeof(kp));
			printf(" %-4s %-6s %s", net, range, sv_killed(kp));
		}
		printf("\n");
	}
	free(names);
	return (0);
}

static int
ct_enable(const char *name, int on)
{
	struct ct_conf	c;
	uid_t		uid;
	gid_t		gid;

	if (on && ct_check(name, &c, &uid, &gid) != 0)
		return (1);
	if (on)
		ct_conf_free(&c);
	return (sv_enable(&ct_kind, name, on));
}

/* runit's run: what ct_run takes, root's, then ct_run. */
static int
ct_run_of(const char *name, int temp)
{
	struct ct_conf	c;
	struct ct_run	r;
	size_t		i;
	int		rc = 1;

	memset(&r, 0, sizeof(r));
	if (ct_check(name, &c, &r.uid, &r.gid) != 0)
		return (1);
	r.name = name;
	r.conf = &c;
	r.temp = temp;
	for (i = 0; i < c.nbind; i++)
		if ((r.bindfd[i] = open(c.bind[i].host, O_PATH | O_NOFOLLOW |
		    O_CLOEXEC)) < 0) {
			warn("%s", c.bind[i].host);
			goto out;
		}
	rc = ct_run(&r);
out:
	while (i-- > 0)
		(void)close(r.bindfd[i]);
	ct_conf_free(&c);
	return (rc);
}

static int
ct_exec_of(const char *name, char *const argv[])
{
	struct ct_conf	c;
	uid_t		uid;
	gid_t		gid;
	pid_t		pid;
	int		pidfd = -1, rc;

	if (ct_check(name, &c, &uid, &gid) != 0)
		return (1);
	/* The pidfd first: the check is of the process it holds. */
	if (ct_pid(name, &pid) != 0 ||
	    (pidfd = (int)syscall(SYS_pidfd_open, pid, 0)) < 0 ||
	    !ct_pid_ok(name, pid, uid)) {
		warnx("%s: not up", name);
		if (pidfd >= 0)
			(void)close(pidfd);
		ct_conf_free(&c);
		return (1);
	}
	rc = ct_exec(name, pidfd, &c, argv);
	ct_conf_free(&c);
	return (rc);
}

int
cmd_ct(int argc, char **argv)
{
	const char	*cmd;
	int		 temp = 0;

	if (argc < 2) {
		ct_usage();
		return (2);
	}
	cmd = argv[1];
	argc -= 2;
	argv += 2;
	if (strcmp(cmd, "list") == 0 && (argc == 0 || (argc == 1 &&
	    strcmp(argv[0], "-v") == 0)))
		return (ct_list(argc == 1));
	if (strcmp(cmd, "exec") == 0 && argc >= 1) {
		if (!vm_name_ok(argv[0])) {
			warnx("%s: not a container's name", argv[0]);
			return (2);
		}
		if (vm_root("ct") != 0)
			return (1);
		return (ct_exec_of(argv[0], argv + 1));
	}
	if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "run") == 0) &&
	    argc == 2 && strcmp(argv[0], "--temp") == 0) {
		temp = 1;
		argc--;
		argv++;
	}
	if (argc != 1) {
		ct_usage();
		return (2);
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not a container's name", argv[0]);
		return (2);
	}
	if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "run") == 0 ||
	    strcmp(cmd, "restart") == 0 || strcmp(cmd, "enable") == 0) &&
	    (vm_root("ct") != 0 ||
	    vm_need(ct_need) != 0))
		return (1);
	if (strcmp(cmd, "start") == 0)
		return (ct_start(argv[0], temp));
	if (strcmp(cmd, "stop") == 0)
		return (ct_stop(argv[0]));
	if (strcmp(cmd, "restart") == 0)
		return (ct_restart(argv[0]));
	if (strcmp(cmd, "console") == 0)
		return (sv_console(&ct_kind, argv[0]));
	if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0)
		return (ct_enable(argv[0], strcmp(cmd, "enable") == 0));
	if (strcmp(cmd, "run") == 0)
		return (ct_run_of(argv[0], temp));
	ct_usage();
	return (2);
}

void
ct_killed_path(const char *name, char *b, size_t n)
{
	(void)snprintf(b, n, CT_RUN "/%s/" CT_KILLED, name);
}
