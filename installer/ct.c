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
 *   swmtool ct list [-v] [-a]		name, state, pid, uptime, boot; -v:
 *					net, range and ip; -a: users' too
 *   swmtool ct top [-a]		vm top's screen (vm_top.c); -a:
 *					users' too
 *   swmtool ct console <name>		its console on this terminal
 *   swmtool ct enable|disable <name>	autostart at boot, or not
 *   swmtool ct exec <name> [command ...]  a command in it as its root; a
 *					shell without one
 *   swmtool ct run [--temp] <name>	runit's: the run step (ct_run.c)
 *   swmtool ct finish <name>		runit's: what the run left, gone
 *   swmtool ct create, clone, rm, pass, image ...	ct_image.c's
 *
 * A container is CT_DIR/<name>.yaml (ct_conf_parse) and its root,
 * CT_DIR/<name>/, whose owner is its range's first uid and gid.  Its
 * service runs `swmtool ct run <name>`; runsv's TERM is its stop.
 */

#include "installer/install.h"	/* usage_of */
#include "installer/ct.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/sysfs.h"

#include <sys/stat.h>
#include <sys/syscall.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CT_UP_WAIT_S	15	/* the run's start to its pid file */
#define CT_PID_LEN	16

/* fill.c's byol_links put the installed swmtool there. */
struct sv_kind	ct_kind = { "ct", ct_at.dir, ct_at.run, ct_at.sv,
    ct_at.service, ct_at.log, "/usr/local/bin/swmtool", 0, 1, ct_user,
    CT_VERSION };

/*
 * What a user's ct start needs of the host: the maps' writers (Void's
 * shadow).  Root's run writes its own (ct_run.c's mover).
 */
static const char *const	ct_need[] = { "newuidmap", "newgidmap", NULL };

/*
 * -P's work, in the container as its root: the packages, then each
 * runit service they ship on.
 */
static char	ct_pkg_sh[] =
    "set -e\n"
    "xbps-install -Sy \"$@\"\n"
    "for p; do\n"
    "\txbps-query -f \"$p\" | sed -n 's|^/etc/sv/\\([^/]*\\)/run.*$|\\1|p' |\n"
    "\twhile read -r s; do\n"
    "\t\tln -sfn \"/etc/sv/$s\" \"" CT_SVDIR "/$s\"\n"
    "\t\techo \"service $s: on\"\n"
    "\tdone\n"
    "done\n";

static const struct usage_line	ct_use[] = {
	{ "start", "start [--temp] <name>" },
	{ "stop", "stop <name>" },
	{ "restart", "restart <name>" },
	{ "console", "console <name>" },
	{ "enable", "enable <name>" },
	{ "disable", "disable <name>" },
	{ "list", "list [-v] [-a]" },
	{ "top", "top [-a]" },
	{ "exec", "exec <name> [command ...]" },
	{ "create", "create <name> <image> <size> [-n net] "
	    "[-a 'addr/bits via gw [dns addr]'] [-d disk] [-P pkg,...] [-p]" },
	{ "clone", "clone <src> <dst>" },
	{ "rm", "rm <name> [-k]" },
	{ "pass", "pass <name>" },
	{ "port", "port <name> add | rm <proto:host:guest>" },
	{ "image", "image list | check <image> | rm <image> | "
	    "build void [--repo URL]" },
	{ "allow", "allow <user> [-m size] [-p pids] [-d disk] [-f ports] "
	    "[-l lan0]" },
	{ "deny", "deny <user> [-f] [-k]" },
};

/* sub's usage line, or every sub's (usage_of). */
static void
ct_usage(const char *sub)
{
	usage_of("ct", sub, ct_use, sizeof(ct_use) / sizeof(ct_use[0]));
}

int
ct_user(const char *name, uid_t *uid, gid_t *gid)
{
	int	rc;

	if (ct_at.user != NULL) {
		*uid = ct_at.uid;
		*gid = ct_at.gid;
		return (0);
	}
	if (name != NULL && (rc = vm_ids(CT_IDS, name, uid, gid)) != 1)
		return (rc);
	return (sv_user(CT_USER, uid, gid));
}

int
ct_run_ids(const char *name, uid_t *uid, gid_t *gid)
{
	int	lk, rc;

	if (ct_at.user != NULL)
		return (ct_user(name, uid, gid));
	if ((rc = vm_ids(CT_IDS, name, uid, gid)) != 1)
		return (rc);
	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (-1);
	if ((rc = vm_ids(CT_IDS, name, uid, gid)) == 1 &&
	    (rc = vm_ids_new(CT_IDS, name, uid, gid)) == 0) {
		printf("%s: own ids, %lu\n", name, (unsigned long)*uid);
		(void)fflush(stdout);
	}
	(void)close(lk);
	return (rc);
}

/*
 * name's YAML, k's (ct_kind's, or vmnat's record, ct_nat_kind), read
 * into c; with say, what is wrong said.  0, or -1.
 */
static int
ct_conf_of(const struct sv_kind *k, const char *name, struct ct_conf *c,
    int say)
{
	char	file[PATH_MAX], why[512], *buf;
	size_t	len;
	int	rc;

	if (sv_yaml_read(k, name, &buf, &len, file, sizeof(file)) != 0) {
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
 * name's root, CT_DIR/<name>/CT_ROOT (one of the old layout moved into
 * its wrapper by ct_wrap, before the command): a directory, no link, its owner its
 * range's first uid and gid (not root's), each a ct line of /etc/subuid
 * and /etc/subgid (ct_range).  0, or -1 said.
 */
static int
ct_root(const char *name, uid_t *uid, gid_t *gid)
{
	char	p[PATH_MAX];
	uid_t	s;

	if (ct_range_of(name, &s) != 0) {
		ct_root_path(p, sizeof(p), name);
		warnx("%s: not container's root: directory range "
		    "owns, in wrapper", p);
		return (-1);
	}
	*uid = s;
	*gid = (gid_t)s;
	return (ct_range(ct_at.owner, *uid, *gid));
}

int
ct_range_of(const char *name, uid_t *start)
{
	struct stat	sb;
	char		p[PATH_MAX];

	if (ct_at.user == NULL) {
		ct_root_path(p, sizeof(p), name);
		if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) ||
		    sb.st_uid == 0 || sb.st_uid != sb.st_gid)
			return (-1);
		*start = sb.st_uid;
		return (0);
	}
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.roots, name);
	if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid != 0 ||
	    sb.st_gid == 0 || (sb.st_mode & 07777) != CT_WRAP_MODE)
		return (-1);
	*start = (uid_t)sb.st_gid;
	return (0);
}

/*
 * pid 1's host pid, CT_RUN/<name>/pid: the run's file, read with no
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

	(void)snprintf(p, sizeof(p), "%s/%s/pid", ct_at.run, name);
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

/* What start and enable check before a service is laid: said here. */
static int
ct_check(const char *name, struct ct_conf *c, uid_t *uid, gid_t *gid)
{
	const char	*why;
	uid_t		 cuid;
	gid_t		 cgid;

	if (ct_conf_of(&ct_kind, name, c, 1) != 0)
		return (-1);
	if (ct_at.user != NULL && (why = ct_user_refuse(c)) != NULL) {
		warnx("%s: %s", name, why);
		ct_conf_free(c);
		return (-1);
	}
	if (ct_at.user == NULL && c->asked) {
		warnx("%s: a NIC of its net alone: root's YAML has each "
		    VM_NIC_KEY " line whole (ct create's)", name);
		ct_conf_free(c);
		return (-1);
	}
	if (ct_user(name, &cuid, &cgid) != 0 ||
	    ct_root(name, uid, gid) != 0) {
		ct_conf_free(c);
		return (-1);
	}
	return (0);
}

/*
 * A root a create before the host set its NICs made has dhcpcd on in
 * CT_SVDIR, a link /etc/sv/dhcpcd: taken off at its first start since,
 * said, as no container has CAP_NET_ADMIN for it now, and the wrapper's
 * CT_HOSTNICS mark laid so it is done once.  A root with the mark is
 * left: a dhcpcd link there now is the container's own.  The root not
 * running yet: its own paths, no link followed.
 */
static void
old_dhcpcd(const char *name)
{
	char	p[PATH_MAX], t[64];
	ssize_t	n;
	int	w, r, d, gone = 1;

	if (ct_at.user != NULL || ct_hostnics_is(name))
		return;
	(void)snprintf(p, sizeof(p), "%s/%s", ct_at.dir, name);
	if ((w = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	r = openat(w, CT_ROOT, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	d = r < 0 ? -1 : openat_beneath(r, CT_SVDIR + 1, O_RDONLY |
	    O_DIRECTORY, 0, 0);
	if (r >= 0)
		(void)close(r);
	if (d >= 0 && (n = readlinkat(d, "dhcpcd", t, sizeof(t) - 1)) > 0) {
		t[n] = '\0';
		if (strcmp(t, "/etc/sv/dhcpcd") == 0) {
			if (unlinkat(d, "dhcpcd", 0) == 0)
				printf("%s: dhcpcd off: host sets "
				    "NICs\n", name);
			else {
				warn("%s: " CT_SVDIR "/dhcpcd", name);
				gone = 0;
			}
		}
	}
	if (d >= 0)
		(void)close(d);
	if (gone)
		(void)ct_hostnics_mark(w, p);
	(void)close(w);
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
	int		i, lk, rc;

	/* clone's and rm's lock: no start while either holds the root. */
	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (1);
	if (ct_check(name, &c, &uid, &gid) != 0) {
		(void)close(lk);
		return (1);
	}
	ct_conf_free(&c);
	old_dhcpcd(name);
	rc = sv_start(&ct_kind, name, temp);
	(void)close(lk);
	if (rc != 0)
		return (rc < 0 ? 1 : 0);
	sv_link_path(&ct_kind, link, sizeof(link), name, temp);
	/* pid 1 the run's own child: runsv's run, the service's pid. */
	for (i = 0; i < CT_UP_WAIT_S * 10; i++) {
		if (sv_status(link, &s) == 0 && s.up && ct_pid(name, &pid) ==
		    0 && ct_pid1_is(name, pid, uid, s.pid))
			break;
		sv_nap_ms(100);
	}
	if (i == CT_UP_WAIT_S * 10)
		warnx("%s: not up in %d s: log, %s/ct-%s%s/current",
		    name, CT_UP_WAIT_S, ct_kind.log, name, temp ? ".temp" : "");
	else if (sv_status(link, &s) == 0 && s.up) {
		printf("%s: up%s, pid %ld\n", name, temp ? ", temp" : "",
		    (long)s.pid);
		return (0);
	} else
		warnx("%s: down", name);
	return (1);
}

/* What its runs left, under the lock start, clone and rm hold. */
static int
ct_clean(const char *name)
{
	int	lk, rc;

	if ((lk = vm_dir_lock(ct_at.dir, "ct")) < 0)
		return (-1);
	rc = ct_cg_clean(name);
	(void)close(lk);
	return (rc);
}

/*
 * runit's finish, as root, each time its run ends: what it left -- its
 * cgroup and what its run step forked there, a NIC's pair its pid 1
 * never took -- but while a start, clone or rm holds the lock (a start
 * lays it again).
 */
static int
ct_finish(const char *name)
{
	struct ct_conf	c;
	int		lk, rc;

	if ((lk = vm_dir_lock_nb(ct_at.dir, "ct", 1)) == -2)
		return (0);
	if (lk < 0)
		return (1);
	rc = ct_cg_kill(name, CT_CG_KEEPER) != 0 ||
	    ct_cg_kill(name, "run") != 0 || ct_cg_clean(name) != 0;
	if (ct_conf_of(&ct_kind, name, &c, 0) == 0) {
		rc |= ct_nics_clean(&c) != 0;
		ct_conf_free(&c);
	}
	(void)close(lk);
	return (rc);
}

static int
ct_stop(const char *name)
{
	struct sv	s;
	char		link[SV_PATH];
	int		temp, up, killed = 0;

	if ((up = sv_up(&ct_kind, name, &temp, &s)) < 0) {
		warn("%s", name);
		return (1);
	}
	if (up) {
		sv_link_path(&ct_kind, link, sizeof(link), name, temp);
		/* runsv's d: wanted down, TERM to the run, which is the stop. */
		if (sv_ctl(link, 'd') != 0)
			return (1);
		printf("%s: stop\n", name);
		(void)fflush(stdout);
		/* The run killed leaves pid 1: the cgroup's kill is the end. */
		if (sv_wait_down(link, CT_STOP_WAIT_S + SV_WAIT_S) != 0) {
			killed = 1;
			if (sv_ctl(link, 'k') != 0 ||
			    sv_wait_down(link, SV_WAIT_S) != 0 ||
			    ct_cg_kill(name, "ct") != 0) {
				warnx("%s: still up", name);
				return (1);
			}
		}
	}
	if (ct_clean(name) != 0)
		return (1);
	printf("%s: down%s\n", name, killed ? ", killed" : "");
	return (0);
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

/*
 * lan0: dhcp's lease word of a container up, at p (root's,
 * CT_RUN/<name>/CT_LEASE, its keeper's; a user's, vmnat's,
 * ct_nat_lease_path, its end after a blank) into lan, ln bytes:
 * "addr/bits" as it parses, CT_LEASE_DEAD for a keeper that ended, else
 * "-".
 */
static void
ct_lease_word(const char *p, char *lan, size_t ln)
{
	struct in_addr	in;
	char		w[CT_LAN_STR], *e, *slash;
	long		bits;
	ssize_t		r;
	int		fd;

	(void)strlcpy(lan, "-", ln);
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return;
	r = read(fd, w, sizeof(w) - 1);
	(void)close(fd);
	if (r <= 0)
		return;
	w[r] = '\0';
	w[strcspn(w, " \n")] = '\0';
	if (strcmp(w, CT_LEASE_DEAD) == 0) {
		(void)strlcpy(lan, w, ln);
		return;
	}
	if ((slash = strchr(w, '/')) == NULL)
		return;
	*slash = '\0';
	errno = 0;
	bits = strtol(slash + 1, &e, 10);
	if (inet_pton(AF_INET, w, &in) != 1 || slash[1] == '\0' ||
	    *e != '\0' || errno != 0 || bits < 8 || bits > 30)
		return;
	*slash = '/';
	(void)strlcpy(lan, w, ln);
}

/* What list -v reads a container's NIC's address from: up, lan0's lease. */
struct ct_seen {
	int		 up;
	const char	*lease;
};

/*
 * The lan0 NIC c's address into b (n bytes; vm_nics_show's ip): its
 * static one, or up, dhcp's lease's (arg's, ct_lease_word's),
 * CT_LEASE_DEAD for a keeper that ended.  None, or a line of its net
 * alone: b as it was.
 */
static void
ct_nic_ip(const struct vm_nic *c, void *arg, char *b, size_t n)
{
	const struct ct_seen	*s = arg;
	char			 w[CT_LAN_STR];

	if (c->asked)
		return;
	if (c->lan.addr != 0 && n >= INET_ADDRSTRLEN)
		(void)vm_ip_str(c->lan.addr, b);
	else if (c->lan.dhcp && s->up) {
		ct_lease_word(s->lease, w, sizeof(w));
		w[strcspn(w, "/")] = '\0';
		if (strcmp(w, "-") != 0)
			(void)strlcpy(b, w, n);
	}
}

/*
 * k's YAML of name (ct_kind's; vmnat's record, ct_nat_kind's), its NICs
 * into nic (vm_nics, ct): how many; CT_NICS_NONE, no such YAML; -1 not
 * read or refused.
 */
#define CT_NICS_NONE	(-2)
static int
ct_nics_read(const struct sv_kind *k, const char *name, struct vm_nic *nic)
{
	struct vm_map	m = { NULL, 0 };
	char		file[PATH_MAX], why[512], *buf;
	size_t		len;
	int		n = -1;

	if (sv_yaml_read(k, name, &buf, &len, file, sizeof(file)) != 0)
		return (errno == ENOENT ? CT_NICS_NONE : -1);
	if (vm_map_merge(&m, file, buf, len, CT_VERSION, why,
	    sizeof(why)) == 0)
		n = vm_nics(&m, 1, nic, VM_NICS_MAX, why, sizeof(why));
	free(buf);
	vm_map_free(&m);
	return (n);
}

/*
 * -v's nic lines of name, up (vm_nics_show, ct_nic_ip): its YAML's
 * NICs, its lease its run's; a user's container's (user, root's -a or
 * the user's own list) vmnat's record's and lease, root's, the user's
 * own group's to read (vmnat.c, nat_user_dir), else, no record, its
 * own YAML's (k), each its net alone; no record and no k (root's -a,
 * who reads no user's own YAML): "net: ?", none, host or asked not
 * known.
 */
static void
ct_show_nics(const struct sv_kind *k, const char *user, const char *name,
    int up)
{
	struct sv_kind	rk;
	struct vm_nic	nic[VM_NICS_MAX];
	char		dir[PATH_MAX], p[PATH_MAX];
	struct ct_seen	s = { up, p };
	int		n;

	if (user != NULL) {
		ct_nat_kind(&rk, dir, sizeof(dir), user);
		ct_nat_lease_path(p, sizeof(p), user, name);
		if ((n = ct_nics_read(&rk, name, nic)) == CT_NICS_NONE &&
		    k == NULL) {
			printf("  net: ?\n");
			return;
		}
		if (n == CT_NICS_NONE)
			n = ct_nics_read(k, name, nic);
	} else {
		(void)snprintf(p, sizeof(p), "%s/%s/" CT_LEASE, ct_at.run,
		    name);
		n = ct_nics_read(k, name, nic);
	}
	vm_nics_show(nic, n < 0 ? -1 : n, 0, ct_nic_ip, &s);
}

/*
 * -v's disk word of the root at root, its range start's: its blocks used
 * and its limit, "1.2G/10G"; "-" with no limit or quota not on; "?"
 * unread (not root: the kernel tells a project's numbers to root alone).
 */
#define CT_DISK_STR	16
static void
ct_disk_word(const char *root, unsigned long start, char *b, size_t n)
{
	char	u[8], l[8];
	int64_t	used, limit;
	int	fd, r;

	(void)strlcpy(b, "?", n);
	if (getuid() != 0 || (fd = open(root, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	r = ct_disk_used(fd, ct_prj_of(start), &used, &limit);
	(void)close(fd);
	if (r == 1 || (r == 0 && limit == 0))
		(void)strlcpy(b, "-", n);
	else if (r == 0) {
		vt_size_str(u, sizeof(u), used);
		vt_size_str(l, sizeof(l), limit);
		(void)snprintf(b, n, "%s/%s", u, l);
	}
}

/* A row's state word, pid and uptime: "-" each when down. */
static const char *
ct_state_words(enum vm_state st, pid_t p, time_t since, char *pid,
    size_t pn, char *up, size_t un)
{
	(void)strlcpy(pid, "-", pn);
	(void)strlcpy(up, "-", un);
	if (st == VM_UP || st == VM_TEMP) {
		if (p > 0)
			(void)snprintf(pid, pn, "%ld", (long)p);
		if (since > 0)
			vm_uptime_str(up, un, time(NULL) - since);
	}
	return (st == VM_DOWN ? "down" : st == VM_TEMP ? "temp" :
	    st == VM_UNKNOWN ? "?" : "up");
}

/* -v's block's first line: name, its state, up its pid and uptime. */
static void
ct_show_head(const char *name, enum vm_state st, pid_t p, time_t since)
{
	char		 up[32], pid[16];
	const char	*w;

	w = ct_state_words(st, p, since, pid, sizeof(pid), up, sizeof(up));
	if (st == VM_UP || st == VM_TEMP)
		printf("%s: %s, pid %s, %s\n", name, w, pid, up);
	else
		printf("%s: %s\n", name, w);
}

/*
 * -v's block of root's container name (vm list -v's): its owner with
 * -a; its boot and stop; its YAML's net none or host, or its NICs
 * (ct_show_nics); its root's range ("?" unread) and disk
 * (ct_disk_word); its forwards ("none"), a line each.  A user's own list:
 * their place's.
 */
static void
ct_show(const char *name, int all)
{
	struct ct_conf	 c;
	enum vm_state	 st;
	char		 kp[SV_PATH], p[PATH_MAX], disk[CT_DISK_STR];
	pid_t		 pp;
	time_t		 since;
	size_t		 i;
	uid_t		 s;
	int		 read, up;

	st = sv_state(&ct_kind, name, &pp, &since);
	up = st == VM_UP || st == VM_TEMP;
	ct_show_head(name, st, pp, since);
	if (all)
		printf("  owner: root\n");
	ct_killed_path(name, kp, sizeof(kp));
	printf("  boot: %s\n  stop: %s\n", sv_boot(&ct_kind, name),
	    sv_killed(kp));
	read = ct_conf_of(&ct_kind, name, &c, 0) == 0;
	if (!read)
		printf("  net: ?\n");
	else if (c.net != CT_NET_BRIDGE)
		printf("  net: %s\n", c.net == CT_NET_HOST ? "host" : "none");
	else
		ct_show_nics(&ct_kind, ct_at.user, name, up);
	(void)strlcpy(disk, "?", sizeof(disk));
	if (ct_range_of(name, &s) == 0) {
		printf("  range: %lu\n", (unsigned long)s);
		ct_root_path(p, sizeof(p), name);
		ct_disk_word(p, s, disk, sizeof(disk));
	} else
		printf("  range: ?\n");
	printf("  disk: %s\n", disk);
	if (!read)
		printf("  forward: ?\n");
	else if (c.nfwd == 0)
		printf("  forward: none\n");
	for (i = 0; read && i < c.nfwd; i++)
		printf("  forward: %s\n", c.fwd[i]);
	if (read)
		ct_conf_free(&c);
}

/*
 * -a's row of a user's container, root's (ct_users_each's fn), by what
 * is root's alone: its state and pid its cgroup's; -v's block, its
 * range its root's owner, its disk, its NICs vmnat's record's and
 * lease's (ct_show_nics; none: no NIC), its boot, stop and forwards
 * "?".
 */
static int
ct_list_user(const char *user, uid_t uid, const char *name, void *arg)
{
	const int	*verbose = arg;
	enum vm_state	 st;
	struct stat	 sb;
	char		 up[32], pid[16], p[PATH_MAX], disk[CT_DISK_STR];
	const char	*w;
	pid_t		 pp;
	time_t		 since;

	st = ct_user_state(uid, name, &pp, &since);
	if (!*verbose) {
		w = ct_state_words(st, pp, since, pid, sizeof(pid), up,
		    sizeof(up));
		printf("%-*s %-*s %-5s %-8s %-7s %-4s\n", VM_NAME_MAX / 2,
		    name, VM_USER_MAX / 2, user, w, pid, up, "?");
		return (0);
	}
	ct_show_head(name, st, pp, since);
	printf("  owner: %s\n  boot: ?\n  stop: ?\n", user);
	ct_show_nics(NULL, user, name, st == VM_UP || st == VM_TEMP);
	/* The range, its wrapper's group. */
	(void)strlcpy(disk, "?", sizeof(disk));
	(void)snprintf(p, sizeof(p), CT_USERS "/%s/roots/%s", user, name);
	if (lstat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		printf("  range: %lu\n", (unsigned long)sb.st_gid);
		(void)strlcat(p, "/" CT_ROOT, sizeof(p));
		ct_disk_word(p, sb.st_gid, disk, sizeof(disk));
	} else
		printf("  range: ?\n");
	printf("  disk: %s\n  forward: ?\n", disk);
	return (0);
}

/*
 * ct list [-v] [-a]: the place's containers, a row each; -v a block each
 * (ct_show) in place of the row.  -a, root's, every allowed user's too,
 * an owner column after the name (-v: an owner line), a user's by what
 * is root's alone (ct_users_each): its boot and its YAML's words "?".
 */
static int
ct_list(int verbose, int all)
{
	struct vm_name	*names;
	enum vm_state	 st;
	char		 up[32], pid[16];
	const char	*w;
	pid_t		 p;
	time_t		 since;
	int		 n, i;

	if ((n = sv_scan(&ct_kind, &names)) < 0)
		return (1);
	if (!verbose)
		printf("%-*s %s%-5s %-8s %-7s %-4s\n", VM_NAME_MAX / 2, "name",
		    all ? "owner            " : "", "state", "pid", "uptime",
		    "boot");
	for (i = 0; i < n; i++) {
		if (verbose) {
			ct_show(names[i].s, all);
			continue;
		}
		st = sv_state(&ct_kind, names[i].s, &p, &since);
		w = ct_state_words(st, p, since, pid, sizeof(pid), up,
		    sizeof(up));
		printf("%-*s ", VM_NAME_MAX / 2, names[i].s);
		if (all)
			printf("%-*s ", VM_USER_MAX / 2, "root");
		printf("%-5s %-8s %-7s %-4s\n", w, pid, up,
		    sv_boot(&ct_kind, names[i].s));
	}
	free(names);
	if (all && ct_users_each(ct_list_user, &verbose) != 0)
		return (1);
	return (0);
}

/*
 * top's numbers of a container: its cgroup's, all its processes'
 * (cpu.stat's usage_usec, memory.current, io.stat); the run's start, its
 * pid's; its NICs' host ends (vt_net_if).  ct top's sample (vm_top.c).
 */
static void
ct_sample_cg(const char *dir, pid_t pid, struct vt_stats *st)
{
	char			 p[PATH_MAX], b[CT_CG_STAT_MAX];
	unsigned long long	 mem;
	uint64_t		 ign;
	ssize_t			 r;

	(void)snprintf(p, sizeof(p), "%s/cpu.stat", dir);
	r = vt_slurp(p, b, sizeof(b));
	st->proc = r > 0 && vt_cg_cpu(b, (size_t)r, &st->cpu) == 0 &&
	    vt_pid_stat(pid, &ign, &st->start) == 0;
	mem = sys_num(dir, "memory.current", ULLONG_MAX);
	st->memr = mem != ULLONG_MAX;
	st->mem = mem;
	(void)snprintf(p, sizeof(p), "%s/io.stat", dir);
	r = vt_slurp(p, b, sizeof(b));
	st->disk = r >= 0 && vt_cg_io(b, (size_t)r, &st->rd, &st->wr) == 0;
}

static void
ct_sample(const char *name, pid_t pid, struct vt_stats *st)
{
	struct ct_conf	c;
	char		dir[SV_PATH], host[IFNAMSIZ], peer[IFNAMSIZ];
	size_t		i;

	(void)snprintf(dir, sizeof(dir), "%s/%s", ct_at.cgroup, name);
	ct_sample_cg(dir, pid, st);
	if (ct_conf_of(&ct_kind, name, &c, 0) != 0)
		return;
	/* A user's YAML asks: its MACs are vmnat's, its ports none known. */
	if (c.net == CT_NET_BRIDGE && !c.asked)
		for (i = 0; i < c.nnic; i++) {
			ct_nic_names(&c.nic[i], (int)i, host, peer);
			(void)vt_net_if("/sys", host, &st->taps, &st->nrx,
			    &st->ntx);
		}
	ct_conf_free(&c);
}

static const struct vt_kind	ct_vt = {
	&ct_kind, "mem", 0, VT_USEC_S, ct_sample, ct_start, ct_stop,
	ct_restart, NULL, NULL, NULL
};

/*
 * ct top -a, root's: its own containers' rows, then each allowed user's,
 * "user/name", read by what is root's alone (ct_users_each, their
 * cgroup): no NIC counters, and their keys and console refused, the
 * user's to use.
 */
struct ct_rows {
	struct vt_name	*v;
	int		 n, max;
};

static int
ct_rows_add(struct ct_rows *r, const char *user, const char *name)
{
	struct vt_name	*t;

	if (r->n == r->max) {
		r->max = r->max == 0 ? 16 : r->max * 2;
		if ((t = reallocarray(r->v, (size_t)r->max,
		    sizeof(*t))) == NULL)
			return (-1);
		r->v = t;
	}
	(void)snprintf(r->v[r->n++].s, sizeof(r->v[0].s), "%s%s%s",
	    user != NULL ? user : "", user != NULL ? "/" : "", name);
	return (0);
}

static int
ct_rows_user(const char *user, uid_t uid, const char *name, void *arg)
{
	(void)uid;
	return (ct_rows_add(arg, user, name));
}

static int
ct_all_scan(struct vt_name **names)
{
	struct ct_rows	 r = { NULL, 0, 0 };
	struct vm_name	*v;
	int		 n, i;

	if ((n = sv_scan(&ct_kind, &v)) < 0)
		return (-1);
	for (i = 0; i < n; i++)
		if (ct_rows_add(&r, NULL, v[i].s) != 0)
			break;
	free(v);
	if (i < n || ct_users_each(ct_rows_user, &r) != 0) {
		free(r.v);
		return (-1);
	}
	*names = r.v;
	return (r.n);
}

/* row's user and name, "user/name"; name alone, root's: NULL user. */
static const char *
ct_row_split(const char *row, char *user, size_t n)
{
	const char	*s;

	if ((s = strchr(row, '/')) == NULL)
		return (NULL);
	(void)snprintf(user, n, "%.*s", (int)(s - row), row);
	return (s + 1);
}

static enum vm_state
ct_all_state(const char *row, pid_t *pid, time_t *since)
{
	char		 user[VM_USER_MAX + 1];
	const char	*name;
	uid_t		 uid;

	if ((name = ct_row_split(row, user, sizeof(user))) == NULL)
		return (sv_state(&ct_kind, row, pid, since));
	*pid = 0;
	if (ct_user_uid(user, &uid) != 0)
		return (VM_UNKNOWN);
	return (ct_user_state(uid, name, pid, since));
}

static void
ct_all_sample(const char *row, pid_t pid, struct vt_stats *st)
{
	char		 user[VM_USER_MAX + 1], dir[PATH_MAX];
	const char	*name;
	uid_t		 uid;

	if ((name = ct_row_split(row, user, sizeof(user))) == NULL) {
		ct_sample(row, pid, st);
		return;
	}
	if (ct_user_uid(user, &uid) != 0)
		return;
	ct_user_cgroup(dir, sizeof(dir), uid, name);
	ct_sample_cg(dir, pid, st);
}

/* A user's row: theirs to start, stop or see.  1, said. */
static int
ct_all_theirs(const char *row)
{
	char	user[VM_USER_MAX + 1];

	if (ct_row_split(row, user, sizeof(user)) == NULL)
		return (0);
	warnx("%s: %s's, theirs to use", row, user);
	return (1);
}

static int
ct_all_start(const char *row, int temp)
{
	return (ct_all_theirs(row) ? 1 : ct_start(row, temp));
}

static int
ct_all_stop(const char *row)
{
	return (ct_all_theirs(row) ? 1 : ct_stop(row));
}

static int
ct_all_restart(const char *row)
{
	return (ct_all_theirs(row) ? 1 : ct_restart(row));
}

static int
ct_all_console(const char *row)
{
	return (ct_all_theirs(row) ? 1 : sv_console(&ct_kind, row));
}

static const struct vt_kind	ct_vt_all = {
	&ct_kind, "mem", 0, VT_USEC_S, ct_all_sample, ct_all_start,
	ct_all_stop, ct_all_restart, ct_all_scan, ct_all_state,
	ct_all_console
};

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

/* -P's mark, CT_DIR/<name>.pkgnet (CT_PKGNET), into b. */
static void
pkgnet_path(char *b, size_t n, const char *name)
{
	(void)snprintf(b, n, "%s/%s" CT_PKGNET, ct_at.dir, name);
}

/*
 * pid's start, /proc/<pid>/stat's 22nd field, clock ticks since boot: a
 * pid and its start name one process, never one that took the pid
 * after.  0 when gone or not read.
 */
static unsigned long long
proc_start(pid_t pid)
{
	unsigned long long	 t = 0;
	char			 p[64], b[1024], *e;
	ssize_t			 n;
	int			 fd, i;

	(void)snprintf(p, sizeof(p), "/proc/%ld/stat", (long)pid);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	b[n] = '\0';
	/* Past the command's ')', its name any bytes: state is field 3. */
	if ((e = strrchr(b, ')')) == NULL)
		return (0);
	for (i = 2; i < 22 && e != NULL; i++)
		e = strchr(e + 1, ' ');
	if (e != NULL)
		t = strtoull(e + 1, NULL, 10);
	return (t);
}

/* This boot's id, /proc/sys/kernel/random/boot_id, into b; "" unread. */
static void
boot_id(char *b, size_t n)
{
	ssize_t	r = 0;
	int	fd;

	if ((fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY |
	    O_CLOEXEC)) >= 0) {
		r = read(fd, b, n - 1);
		(void)close(fd);
	}
	b[r > 0 ? (size_t)r : 0] = '\0';
	b[strcspn(b, "\n")] = '\0';
}

/*
 * -P's mark, root's own file of the swmtool that lays it, its pid, start
 * and boot: the one run it starts takes it (pkgnet_take).  0, or -1
 * said.
 */
static int
pkgnet_lay(const char *name)
{
	char	p[PATH_MAX], b[128], id[64];
	int	fd, n, rc;

	pkgnet_path(p, sizeof(p), name);
	boot_id(id, sizeof(id));
	n = snprintf(b, sizeof(b), "%ld %llu %s\n", (long)getpid(),
	    proc_start(getpid()), id);
	(void)unlink(p);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("%s", p);
		return (-1);
	}
	rc = write(fd, b, (size_t)n) == n ? 0 : -1;
	if (close(fd) != 0 || rc != 0) {
		warn("%s", p);
		(void)unlink(p);
		return (-1);
	}
	return (0);
}

/*
 * -P's mark taken by the run it is for, gone whatever it says: 1 when
 * the swmtool that laid it, its pid, start and boot the mark's, is
 * still waiting on this start; 0 when none, and when stale -- that swmtool
 * gone, a crash's leftover -- said: a later start never takes the
 * host's network.
 */
static int
pkgnet_take(const char *name)
{
	struct stat		sb;
	char			p[PATH_MAX], b[128], id[64], mid[64];
	unsigned long long	t;
	long			pid;
	ssize_t			n;
	int			fd, ok = 0;

	pkgnet_path(p, sizeof(p), name);
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (0);
	if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == 0 &&
	    (n = read(fd, b, sizeof(b) - 1)) > 0) {
		b[n] = '\0';
		boot_id(id, sizeof(id));
		ok = sscanf(b, "%ld %llu %63s", &pid, &t, mid) == 3 &&
		    pid > 0 && t != 0 && id[0] != '\0' &&
		    strcmp(mid, id) == 0 && proc_start((pid_t)pid) == t;
	}
	(void)close(fd);
	if (unlink(p) != 0 && errno != ENOENT)
		warn("%s", p);
	if (!ok)
		warnx("%s: stale -P mark, swmtool gone: ignored", name);
	return (ok);
}

/* runit's run: what ct_run takes, then ct_run; -P's run on the host's. */
static int
ct_run_of(const char *name, int temp)
{
	struct ct_conf	c;
	struct ct_run	r;
	int		rc;

	memset(&r, 0, sizeof(r));
	if (ct_check(name, &c, &r.uid, &r.gid) != 0)
		return (1);
	/* root's: its disk limit laid again, one made while quota was off. */
	if (ct_at.user == NULL && ct_disk_again(name, r.uid) != 0) {
		ct_conf_free(&c);
		return (1);
	}
	/* -P's mark is root's: a user's create has no -P. */
	if (ct_at.user == NULL && (r.pkgnet = pkgnet_take(name)))
		c.net = CT_NET_HOST;
	r.name = name;
	r.conf = &c;
	r.temp = temp;
	rc = ct_run(&r);
	ct_conf_free(&c);
	return (rc);
}

/*
 * pid's net namespace this process's own, the host's: 1, or 0 (or not
 * read).  Their nsfs inodes compared.
 */
static int
net_host(pid_t pid)
{
	struct stat	its;
	char		p[64];

	(void)snprintf(p, sizeof(p), "/proc/%ld/ns/net", (long)pid);
	return (stat(p, &its) == 0 && ct_net_mine(&its) == 1);
}

/*
 * p1's child's pidfd, init's, p1's pidfd closed: its parent read again
 * once the pidfd holds it, so no pid reused between.  fd, or -1.
 */
static int
init_pidfd(pid_t p1, int p1fd)
{
	struct dirent	*d;
	DIR		*dp;
	char		 p[64], b[8192], *l, *e;
	long		 pid;
	int		 fd = -1, k;

	(void)close(p1fd);
	if ((dp = opendir("/proc")) == NULL)
		return (-1);
	while (fd < 0 && (d = readdir(dp)) != NULL) {
		pid = strtol(d->d_name, &e, 10);
		if (*e != '\0' || pid <= 1)
			continue;
		for (k = 0; k < 2; k++) {
			(void)snprintf(p, sizeof(p), "/proc/%ld/status", pid);
			if (vt_slurp(p, b, sizeof(b)) <= 0 ||
			    (l = strstr(b, "\nPPid:")) == NULL ||
			    strtol(l + 6, NULL, 10) != (long)p1)
				break;
			if (k == 0 && (fd = (int)syscall(SYS_pidfd_open,
			    (pid_t)pid, 0)) < 0)
				break;
		}
		if (k < 2 && fd >= 0) {
			(void)close(fd);
			fd = -1;
		}
	}
	(void)closedir(dp);
	return (fd);
}

static int
ct_exec_of(const char *name, char *const argv[])
{
	struct ct_conf	c;
	struct sv	s;
	uid_t		uid;
	gid_t		gid;
	pid_t		pid;
	int		pidfd = -1, temp, rc;

	if (ct_check(name, &c, &uid, &gid) != 0)
		return (1);
	/*
	 * The pidfd first: the check is of the process it holds, pid 1 the
	 * child of the run runsv holds.
	 */
	if (sv_up(&ct_kind, name, &temp, &s) != 1 || ct_pid(name, &pid) !=
	    0 || (pidfd = (int)syscall(SYS_pidfd_open, pid, 0)) < 0 ||
	    !ct_pid1_is(name, pid, uid, s.pid)) {
		warnx("%s: not up", name);
		if (pidfd >= 0)
			(void)close(pidfd);
		ct_conf_free(&c);
		return (1);
	}
	/*
	 * The run's network, not the YAML's: -P's run is on the host's
	 * (pkgnet), and a command there takes net host's scope.
	 */
	if (net_host(pid))
		c.net = CT_NET_HOST;
	/*
	 * A user joins by pid 1's child, init: pid 1, not dumpable, its
	 * memory the host user namespace's (it never exec'd), is ptrace's
	 * to reach, which a pidfd's setns asks, and a user has no
	 * CAP_SYS_PTRACE there; init exec'd in the container's.
	 */
	if (ct_at.user != NULL && (pidfd = init_pidfd(pid, pidfd)) < 0) {
		warnx("%s: no init to join", name);
		ct_conf_free(&c);
		return (1);
	}
	rc = ct_exec(name, pidfd, &c, argv);
	ct_conf_free(&c);
	return (rc);
}

/* A package's name, xbps's: letters, digits, and . _ + -.  1 or 0. */
static int
pkg_ok(const char *p, size_t n)
{
	size_t	i;

	if (n == 0 || n > VM_NAME_MAX || p[0] == '-')
		return (0);
	for (i = 0; i < n; i++)
		if (!((p[i] >= 'a' && p[i] <= 'z') || (p[i] >= 'A' &&
		    p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9') ||
		    strchr("._+-", p[i]) != NULL))
			return (0);
	return (1);
}

/*
 * -P's: pkgs, comma's parts, each a package's name, into av after the
 * shell and its script.  The count, or -1 said.
 */
static int
pkg_args(char *pkgs, char *av[], size_t n)
{
	static char	sh[] = "/bin/sh", c[] = "-c", zero[] = "sh";
	size_t		k = 0;
	char		*s, *e;

	av[k++] = sh;
	av[k++] = c;
	av[k++] = ct_pkg_sh;
	av[k++] = zero;
	for (s = pkgs; ; s = e + 1) {
		e = s + strcspn(s, ",");
		if (!pkg_ok(s, (size_t)(e - s)) || k + 1 >= n) {
			warnx("-P %s: not list of packages", pkgs);
			return (-1);
		}
		av[k++] = s;
		if (*e == '\0')
			break;
	}
	/* Each name whole: the commas ends now, the list said whole above. */
	for (s = pkgs; (s = strchr(s, ',')) != NULL; s++)
		*s = '\0';
	av[k] = NULL;
	return ((int)k);
}

/*
 * The packages into the new container, as its root, before it is
 * anyone's: one run on the host's network (a net none has no other) by
 * its pkgnet mark, which that run takes, the host's resolver bound over
 * the root's for it, the YAML and the root's resolver not touched;
 * ct_pkg_sh run in it, stopped.  0, or 1 said.
 */
static int
ct_packages(const char *name, char *const av[])
{
	char	p[PATH_MAX];
	int	rc;

	if (pkgnet_lay(name) != 0)
		return (1);
	printf("%s: packages, on host's network\n", name);
	(void)fflush(stdout);
	rc = ct_start(name, 0) != 0 || ct_exec_of(name, av) != 0;
	if (ct_stop(name) != 0)
		rc = 1;
	/* A start that never ran its run: no later one takes the mark. */
	pkgnet_path(p, sizeof(p), name);
	if (unlink(p) != 0 && errno != ENOENT) {
		warn("%s", p);
		rc = 1;
	}
	return (rc);
}

/*
 * Root, or a user in their own place (ct_place_user, their record's):
 * doc/design-byol-containers.md, "Rootless".  A command root's alone
 * asks vm_root, which a user is refused by.  0, or -1 said.
 */
static int
ct_who(void)
{
	struct passwd	*pw;

	if (getuid() == 0)
		return (vm_root("ct"));
	if (ct_at.user != NULL)
		return (0);
	if ((pw = getpwuid(getuid())) == NULL) {
		warnx("uid %lu: no user", (unsigned long)getuid());
		return (-1);
	}
	return (ct_place_user(pw->pw_name));
}

/*
 * create's arguments: <name> <image> <size>, then -n net, -a lan0's
 * address, -d disk (the size's disk limit replaced: ct_size), -P pkgs,
 * -p, in any order.  -n a comma list of lan0, vmfull0, vmguest0 and
 * vmisolated0 (vm create -n's), none or host; none given: lan0 when -a
 * is and the box has it, else vmfull0 (ct_create).  -a's one word:
 * "<addr>/<bits> via <gw> [dns <addr>]" (ct_lan_parse).
 */
static int
ct_create_args(int argc, char **argv)
{
	struct ct_lan	 l;
	char		*av[CT_ARGS_MAX + 8], *pkgs = NULL;
	const char	*net = NULL, *lan = NULL, *why;
	enum ct_net	 cn = CT_NET_BRIDGE;
	int64_t		 disk = 0;
	int		 i, ask = 0, nics = 0, rc;

	if (argc < 3)
		goto usage;
	for (i = 3; i < argc; i++)
		if (strcmp(argv[i], "-p") == 0)
			ask = 1;
		else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc)
			net = argv[++i];
		else if (strcmp(argv[i], "-a") == 0 && i + 1 < argc)
			lan = argv[++i];
		else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			if (ct_size(argv[++i], &disk) != 0) {
				warnx("-d %s: size: digits, then K, M, G or T",
				    argv[i]);
				return (2);
			}
		}
		else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc)
			pkgs = argv[++i];
		else
			goto usage;
	if (!vm_name_ok(argv[0]) || !vm_image_name_ok(argv[1]) ||
	    !vm_image_name_ok(argv[2])) {
		warnx("%s %s %s: name, image, size", argv[0], argv[1],
		    argv[2]);
		return (2);
	}
	if (net != NULL && strcmp(net, "none") == 0)
		cn = CT_NET_NONE;
	else if (net != NULL && strcmp(net, "host") == 0)
		cn = CT_NET_HOST;
	else if (net != NULL && (nics = vm_nics_parse(net)) < 0) {
		warnx("-n %s: of lan0," VM_BR_NAMES " (a comma list), none "
		    "or host", net);
		return (2);
	}
	if (lan != NULL && (why = ct_lan_parse(lan, &l)) != NULL) {
		warnx("-a %s: %s", lan, why);
		return (2);
	}
	if (pkgs != NULL && pkg_args(pkgs, av, sizeof(av) / sizeof(av[0])) <
	    0)
		return (2);
	if (getuid() != 0) {
		if ((lan != NULL && !l.dhcp) || pkgs != NULL || ask) {
			warnx("-a's address, -P and -p are root's create's");
			return (2);
		}
		return (ct_who() != 0 ? 1 : ct_user_create(argv[0], argv[1],
		    argv[2], cn, nics, lan != NULL ? &l : NULL, disk));
	}
	if (vm_root("ct") != 0)
		return (1);
	if ((rc = ct_create(argv[0], argv[1], argv[2], cn, nics,
	    lan != NULL ? &l : NULL, disk, ask)) != 0 ||
	    pkgs == NULL)
		return (rc);
	return (ct_packages(argv[0], av));
usage:
	ct_usage("create");
	return (2);
}

/* ct image list | check <image> | rm <image> | build void [--repo URL]. */
static int
ct_image(int argc, char **argv)
{
	/* The images are root's alone: their setuid files are root's. */
	if (argc == 1 && strcmp(argv[0], "list") == 0)
		return (vm_root("ct") != 0 ? 1 : ct_image_list());
	if (argc == 2 && (strcmp(argv[0], "rm") == 0 ||
	    strcmp(argv[0], "check") == 0)) {
		if (!vm_image_name_ok(argv[1])) {
			warnx("%s: not image's name", argv[1]);
			return (2);
		}
		if (vm_root("ct") != 0)
			return (1);
		if (strcmp(argv[0], "rm") == 0)
			return (ct_image_rm(argv[1]));
		return (ct_image_check(argv[1]));
	}
	if (argc >= 2 && strcmp(argv[0], "build") == 0 &&
	    strcmp(argv[1], "void") == 0)
		return (vm_root("ct") != 0 ? 1 :
		    ct_image_build_void(argc - 2, argv + 2));
	ct_usage("image");
	return (2);
}

/* This user has a record, CT_USERS/<user>.yaml: 1, or 0. */
static int
ct_self_allowed(void)
{
	struct passwd	*pw;
	struct stat	 sb;
	char		 p[PATH_MAX];

	if ((pw = getpwuid(getuid())) == NULL)
		return (0);
	(void)snprintf(p, sizeof(p), CT_USERS "/%s.yaml", pw->pw_name);
	return (lstat(p, &sb) == 0);
}

/*
 * ct list [-v] [-a], ct top [-a]: a user's own, by their place; -a,
 * root's alone, every allowed user's beside root's.
 */
static int
ct_list_args(int top, int argc, char **argv)
{
	int	i, verbose = 0, all = 0;

	for (i = 0; i < argc; i++)
		if (!top && strcmp(argv[i], "-v") == 0)
			verbose = 1;
		else if (strcmp(argv[i], "-a") == 0)
			all = 1;
		else {
			ct_usage(top ? "top" : "list");
			return (2);
		}
	if (all && vm_root("ct") != 0)
		return (1);
	/* A user's list, theirs; a user's top, theirs once allowed. */
	if (getuid() != 0 && (!top || ct_self_allowed()) && ct_who() != 0)
		return (1);
	if (top)
		return (vt_top(all ? &ct_vt_all : &ct_vt));
	return (ct_list(verbose, all));
}

int
cmd_ct(int argc, char **argv)
{
	const char	*cmd;
	int		 temp = 0, keep = 0;

	if (argc < 2) {
		ct_usage(NULL);
		return (2);
	}
	cmd = argv[1];
	argc -= 2;
	argv += 2;
	if (strcmp(cmd, "allow") == 0)
		return (ct_allow(argc, argv));
	if (strcmp(cmd, "deny") == 0)
		return (ct_deny(argc, argv));
	if (strcmp(cmd, "userboot") == 0 && argc == 1)
		return (ct_userboot(argv[0]));
	if (strcmp(cmd, "placed") == 0 && argc == 0)
		return (ct_placed());
	if (strcmp(cmd, "list") == 0 || strcmp(cmd, "top") == 0)
		return (ct_list_args(strcmp(cmd, "top") == 0, argc, argv));
	if (strcmp(cmd, "image") == 0)
		return (ct_image(argc, argv));
	if (strcmp(cmd, "create") == 0)
		return (ct_create_args(argc, argv));
	if (strcmp(cmd, "clone") == 0 && argc == 2) {
		if (!vm_name_ok(argv[0]) || !vm_name_ok(argv[1])) {
			warnx("%s %s: not containers' names", argv[0],
			    argv[1]);
			return (2);
		}
		if (getuid() != 0)
			return (ct_who() != 0 ? 1 : ct_user_clone(argv[0],
			    argv[1]));
		return (vm_root("ct") != 0 || ct_wrap(argv[0]) != 0 ? 1 :
		    ct_clone(argv[0], argv[1]));
	}
	if (strcmp(cmd, "port") == 0 && argc == 3 && (strcmp(argv[1],
	    "add") == 0 || strcmp(argv[1], "rm") == 0)) {
		if (!vm_name_ok(argv[0])) {
			warnx("%s: not container's name", argv[0]);
			return (2);
		}
		/* A user's: vmnat checks grant and port (ct_nat_ports). */
		if (getuid() != 0)
			return (ct_who() != 0 ? 1 : vm_port(&ct_kind, argv[0],
			    strcmp(argv[1], "add") == 0, argv[2],
			    ct_nat_ports));
		return (vm_root("ct") != 0 ? 1 : vm_port(&ct_kind, argv[0],
		    strcmp(argv[1], "add") == 0, argv[2], NULL));
	}
	if (strcmp(cmd, "rm") == 0)
		keep = vm_keep_arg(&argc, &argv);
	if (strcmp(cmd, "exec") == 0 && argc >= 1) {
		if (!vm_name_ok(argv[0])) {
			warnx("%s: not container's name", argv[0]);
			return (2);
		}
		if (ct_who() != 0 || ct_wrap(argv[0]) != 0)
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
		ct_usage(cmd);
		return (2);
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not container's name", argv[0]);
		return (2);
	}
	/* A user's run dir is theirs, 0700: a temp's overlay root's. */
	if (temp && getuid() != 0) {
		warnx("%s: --temp is root's", argv[0]);
		return (2);
	}
	if ((strcmp(cmd, "stop") == 0 || strcmp(cmd, "console") == 0 ||
	    strcmp(cmd, "disable") == 0) && getuid() != 0 && ct_who() != 0)
		return (1);
	if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "run") == 0 ||
	    strcmp(cmd, "restart") == 0 || strcmp(cmd, "enable") == 0) &&
	    (ct_who() != 0 || (ct_at.user != NULL && vm_need(ct_need) != 0) ||
	    ct_wrap(argv[0]) != 0))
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
	if (strcmp(cmd, "finish") == 0)
		return (ct_who() != 0 ? 1 : ct_finish(argv[0]));
	if (strcmp(cmd, "rm") == 0 && getuid() != 0)
		return (ct_who() != 0 ? 1 : ct_user_rm(argv[0], keep));
	if (strcmp(cmd, "rm") == 0)
		return (vm_root("ct") != 0 || ct_wrap(argv[0]) != 0 ? 1 :
		    ct_rm(argv[0], keep));
	if (strcmp(cmd, "pass") == 0)
		return (ct_who() != 0 ? 1 : ct_pass(argv[0]));
	ct_usage(cmd);
	return (2);
}

void
ct_killed_path(const char *name, char *b, size_t n)
{
	(void)snprintf(b, n, "%s/%s/" CT_KILLED, ct_at.run, name);
}
