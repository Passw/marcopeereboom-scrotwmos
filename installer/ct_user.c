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
 * Rootless containers, root's side (doc/design-byol-containers.md,
 * "Rootless"): a user's record and place (ct allow, ct deny), their
 * runsvdir's boot (ct userboot), and the place helper (ct placed), the
 * one root service that copies and shifts a user's root; the helpers'
 * socket, its and vmnat's; and the user's side of their wires
 * (ct_place_ask, ct_nat_ask).
 */

#include "installer/appliance.h"	/* fill_file_at */
#include "installer/ct.h"
#include "installer/install.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/net_nat.h"	/* struct net_nat_fwd */
#include "lib/libsession/sysfs.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CT_REC_MAX	4096	/* a record's bytes */
#define CT_REC_DENY	".deny"	/* <user>.yaml.deny: a deny under way */
#define CT_CG_DEPTH	"2"	/* <uid>/<name>/{run,ct}, <uid>/sv */
#define CT_PLACE_COPY_S	1800	/* a create's copy and shift, at most */
#define CT_KILL_ROUNDS	50	/* deny's scans of /proc, 100 ms apart */

static void
rec_path(char *b, size_t n, const char *user)
{
	(void)snprintf(b, n, CT_USERS "/%s.yaml", user);
}

/*
 * user's record, root's file alone (a link, another's, or one others may
 * write refused), into r; with deny, a cut deny's (CT_REC_DENY) when
 * there is no record.  0, or -1 said.
 */
static int
rec_read_of(const char *user, struct ct_record *r, int deny)
{
	struct vm_map		 m = { NULL, 0 };
	struct vm_opt		*o;
	struct stat		 sb;
	char			 p[PATH_MAX], why[256], *b, *e;
	unsigned long		 u;
	size_t			 n;
	int			 rc = -1;

	rec_path(p, sizeof(p), user);
	if (lstat(p, &sb) != 0 && deny) {
		(void)strlcat(p, CT_REC_DENY, sizeof(p));
		if (lstat(p, &sb) != 0)
			rec_path(p, sizeof(p), user);
	}
	if (lstat(p, &sb) != 0) {
		warnx("%s: not allowed: swmtool ct allow %s, by root", user,
		    user);
		return (-1);
	}
	if (!S_ISREG(sb.st_mode) || sb.st_uid != 0 || (sb.st_mode & 022)) {
		warnx("%s: not root's record", p);
		return (-1);
	}
	if (vm_file_read(p, CT_REC_MAX, &b, &n) != 0)
		return (-1);
	if (vm_map_merge(&m, p, b, n, CT_VERSION, why, sizeof(why)) != 0) {
		warnx("%s", why);
		goto out;
	}
	r->memory = r->pids = r->disk = -1;
	if ((o = vm_map_get(&m, "uid")) == NULL || o->n != 1) {
		warnx("%s: no uid", p);
		goto out;
	}
	errno = 0;
	u = strtoul(o->v[0], &e, 10);
	if (errno != 0 || e == o->v[0] || *e != '\0' || u == 0 ||
	    u >= CT_RANGE_FLOOR) {
		warnx("%s: uid %s", p, o->v[0]);
		goto out;
	}
	r->uid = (uid_t)u;
	if ((o = vm_map_get(&m, "memory")) != NULL && (o->n != 1 ||
	    ct_size(o->v[0], &r->memory) != 0)) {
		warnx("%s: memory", p);
		goto out;
	}
	if ((o = vm_map_get(&m, "pids")) != NULL && (o->n != 1 ||
	    ct_size(o->v[0], &r->pids) != 0)) {
		warnx("%s: pids", p);
		goto out;
	}
	if ((o = vm_map_get(&m, CT_DISK)) != NULL && (o->n != 1 ||
	    ct_size(o->v[0], &r->disk) != 0)) {
		warnx("%s: " CT_DISK, p);
		goto out;
	}
	if (ct_grants_read(&m, r, why, sizeof(why)) != 0) {
		warnx("%s: %s", p, why);
		goto out;
	}
	rc = 0;
out:
	vm_map_free(&m);
	free(b);
	return (rc);
}

int
ct_record_read(const char *user, struct ct_record *r)
{
	return (rec_read_of(user, r, 0));
}

/* user's record written whole, root's, 0644, beside and renamed. */
static int
rec_write(const char *user, const struct ct_record *r)
{
	char	p[SV_PATH], t[PATH_MAX], b[CT_REC_MAX], l[CT_LAN_STR];
	size_t	i;
	int	n, fd;

	rec_path(p, sizeof(p), user);
	(void)snprintf(t, sizeof(t), "%s.new", p);
	n = snprintf(b, sizeof(b), "# swmtool ct allow %s\nuid: %lu\n", user,
	    (unsigned long)r->uid);
	if (r->memory > 0)
		n += snprintf(b + n, sizeof(b) - (size_t)n, "memory: %lld\n",
		    (long long)r->memory);
	if (r->pids > 0)
		n += snprintf(b + n, sizeof(b) - (size_t)n, "pids: %lld\n",
		    (long long)r->pids);
	if (r->disk > 0)
		n += snprintf(b + n, sizeof(b) - (size_t)n, CT_DISK ": %lld\n",
		    (long long)r->disk);
	if (r->nport > 0)
		n += snprintf(b + n, sizeof(b) - (size_t)n, "ports:\n");
	for (i = 0; i < r->nport; i++)
		n += snprintf(b + n, sizeof(b) - (size_t)n, "  - %u\n",
		    r->port[i]);
	if (r->nlan > 0)
		n += snprintf(b + n, sizeof(b) - (size_t)n, "lan0:\n");
	for (i = 0; i < r->nlan; i++) {
		ct_lan_str(&r->lan[i], l, sizeof(l));
		n += snprintf(b + n, sizeof(b) - (size_t)n, "  - \"%s\"\n", l);
	}
	(void)unlink(t);
	if ((fd = open(t, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) < 0 || fchmod(fd, 0644) != 0 ||
	    write(fd, b, (size_t)n) != n || fsync(fd) != 0 || close(fd) != 0 ||
	    rename(t, p) != 0) {
		warn("%s", p);
		(void)unlink(t);
		return (-1);
	}
	return (0);
}

static void	place_fill(const char *, uid_t, gid_t);

int
ct_place_user(const char *user)
{
	struct ct_record	 r;
	struct passwd		*pw;

	if (!ct_user_name_ok(user)) {
		warnx("%s: not a user's name", user);
		return (-1);
	}
	if ((pw = getpwnam(user)) == NULL) {
		warnx("no user %s", user);
		return (-1);
	}
	if (pw->pw_uid == 0) {
		warnx("%s: root's containers are root's own", user);
		return (-1);
	}
	if (ct_record_read(user, &r) != 0)
		return (-1);
	/* A name given again to another uid is not the record's user. */
	if (r.uid != pw->pw_uid) {
		warnx("%s: uid %lu, its record's %lu", user,
		    (unsigned long)pw->pw_uid, (unsigned long)r.uid);
		return (-1);
	}
	place_fill(user, pw->pw_uid, pw->pw_gid);
	return (0);
}

/* ct_at as user's place, uid's and gid's. */
static void
place_fill(const char *user, uid_t uid, gid_t gid)
{
	static char	 owner[VM_USER_MAX + 1];
	const char	*b = CT_USERS;

	(void)strlcpy(owner, user, sizeof(owner));
	ct_at.user = owner;
	ct_at.owner = owner;
	ct_at.uid = uid;
	ct_at.gid = gid;
	(void)snprintf(ct_at.dir, sizeof(ct_at.dir), "%s/%s/ct", b, user);
	(void)snprintf(ct_at.roots, sizeof(ct_at.roots), "%s/%s/roots", b,
	    user);
	(void)snprintf(ct_at.run, sizeof(ct_at.run), CT_USERS_RUN "/%s", user);
	(void)snprintf(ct_at.cgroup, sizeof(ct_at.cgroup), CT_USERS_CG "/%lu",
	    (unsigned long)uid);
	(void)snprintf(ct_at.sv, sizeof(ct_at.sv), "%s/%s/ct/sv.d", b, user);
	(void)snprintf(ct_at.service, sizeof(ct_at.service), "%s/%s/ct/sv",
	    b, user);
	(void)snprintf(ct_at.log, sizeof(ct_at.log), "%s/%s/ct/log", b, user);
}

void
ct_place_root(void)
{
	ct_at.user = NULL;
	ct_at.owner = CT_OWNER;
	ct_at.uid = 0;
	ct_at.gid = 0;
	(void)strlcpy(ct_at.dir, CT_DIR, sizeof(ct_at.dir));
	(void)strlcpy(ct_at.roots, CT_DIR, sizeof(ct_at.roots));
	(void)strlcpy(ct_at.run, CT_RUN, sizeof(ct_at.run));
	(void)strlcpy(ct_at.cgroup, CT_CGROUP, sizeof(ct_at.cgroup));
	(void)strlcpy(ct_at.sv, "/etc/sv", sizeof(ct_at.sv));
	(void)strlcpy(ct_at.service, "/var/service", sizeof(ct_at.service));
	(void)strlcpy(ct_at.log, "/var/log", sizeof(ct_at.log));
}

/*
 * dir made (there already, a directory, fine), no link followed, its
 * owner uid:gid and mode set by its fd.  0, or -1 said.
 */
static int
dir_lay(const char *dir, uid_t uid, gid_t gid, mode_t mode)
{
	struct stat	sb;
	int		fd, rc;

	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		warn("%s", dir);
		return (-1);
	}
	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", dir);
		return (-1);
	}
	rc = fstat(fd, &sb) == 0 && fchown(fd, uid, gid) == 0 &&
	    fchmod(fd, mode) == 0 ? 0 : -1;
	if (rc != 0)
		warn("%s", dir);
	(void)close(fd);
	return (rc);
}

/*
 * The place base's disk (doc/design-byol-containers.md, "A user's
 * disk"): uid's place id on it and its ct/ tree with PROJINHERIT, on
 * roots/ without (a root's wrapper, its own id, renames into it); its
 * limit CT_PLACE_DISK.  At allow, and again at each boot.  0, or -1 said.
 */
static int
place_disk(const char *base, uid_t uid)
{
	static const struct {
		const char	*sub;
		int		 inherit;
	}			 d[] = {
		{ "", 1 }, { "/ct", 1 }, { "/ct/sv", 1 }, { "/ct/sv.d", 1 },
		{ "/ct/log", 1 }, { "/roots", 0 }
	};
	char			 p[PATH_MAX];
	size_t			 i;
	int			 fd, rc = 0;

	for (i = 0; rc == 0 && i < sizeof(d) / sizeof(d[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s%s", base, d[i].sub);
		if ((fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0) {
			warn("%s", p);
			return (-1);
		}
		rc = ct_disk_lay(fd, p, ct_prj_place(uid), CT_PLACE_DISK,
		    d[i].inherit);
		(void)close(fd);
	}
	return (rc);
}

/*
 * A root runit service, /etc/sv/<svc>, whose run execs words, laid and
 * linked in /var/service, held by a runsv before the return: once, a
 * service there left as it is.  0, or -1 said.
 */
static int
svc_lay(const char *svc, const char *words)
{
	char	dir[PATH_MAX], link[PATH_MAX], run[512];
	int	fd, n;

	(void)snprintf(dir, sizeof(dir), "/etc/sv/%s", svc);
	(void)snprintf(link, sizeof(link), "/var/service/%s", svc);
	n = snprintf(run, sizeof(run), "#!/bin/sh\n# scrotwmos: swmtool ct, "
	    "%s\nexec 2>&1\nexec %s\n", svc, words);
	if (n < 0 || (size_t)n >= sizeof(run))
		return (-1);
	if (!vm_there(dir)) {
		if (mkdir(dir, 0755) != 0 || (fd = open(dir, O_RDONLY |
		    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
			warn("%s", dir);
			return (-1);
		}
		n = fill_file_at(fd, "run", run, (size_t)n, 0755);
		(void)close(fd);
		if (n != 0)
			return (-1);
	}
	if (!vm_there(link) && symlink(dir, link) != 0) {
		warn("%s", link);
		return (-1);
	}
	if (sv_wait_held(link, 1, SV_WAIT_S) != 0) {
		warnx("%s: no runsv", link);
		return (-1);
	}
	return (0);
}

/*
 * A user allowed again: old's grants of a kind not given (gotf: -f's
 * ports, gotl: -l's lan0s) kept in r; those of a kind given but not
 * given again said, dropped.
 */
static void
grants_keep(const char *user, struct ct_record *r,
    const struct ct_record *old, int gotf, int gotl)
{
	char	l[CT_LAN_STR];
	size_t	i, j;

	if (!gotf) {
		memcpy(r->port, old->port, sizeof(r->port));
		r->nport = old->nport;
	} else
		for (i = 0; i < old->nport; i++)
			if (!ct_granted(r, old->port[i]))
				printf("%s: port %u no more granted\n", user,
				    old->port[i]);
	if (!gotl) {
		memcpy(r->lan, old->lan, sizeof(r->lan));
		r->nlan = old->nlan;
		return;
	}
	for (i = 0; i < old->nlan; i++) {
		for (j = 0; j < r->nlan; j++)
			if (old->lan[i].dhcp == r->lan[j].dhcp &&
			    old->lan[i].addr == r->lan[j].addr)
				break;
		if (j < r->nlan)
			continue;
		ct_lan_str(&old->lan[i], l, sizeof(l));
		printf("%s: lan0 %s no more granted\n", user, l);
	}
}

/*
 * ct allow <user> [-m size] [-p pids] [-f ports] [-l lan0 ...], by root:
 * their record (the limits all their containers share, applied at each
 * boot; the grants, -f's host ports for their forwards, -l's lan0s, each
 * a static address one container of theirs takes at a time, or dhcp),
 * their place, their runsvdir's service, and the place helper's.
 * Allowed already: the record's limits replaced; a kind of grant given
 * replaced, its dropped ones said, one not given kept.  No count
 * of containers or NICs: a byol box is one user's;
 * the ranges and the pools are the box's, given as they are asked for.
 */
int
ct_allow(int argc, char **argv)
{
	struct ct_record	 r, old;
	struct passwd		*pw;
	struct stat		 sb;
	char			 base[SV_PATH], p[PATH_MAX], w[PATH_MAX];
	char			*f, *e;
	const char		*user, *why;
	int			 i, gotf = 0, gotl = 0;

	if (argc < 1)
		goto usage;
	user = argv[0];
	memset(&r, 0, sizeof(r));
	r.memory = r.pids = r.disk = -1;
	for (i = 1; i < argc; i++)
		if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
			if (ct_size(argv[++i], &r.memory) != 0) {
				warnx("-m %s: a size", argv[i]);
				return (2);
			}
		} else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
			if (ct_size(argv[++i], &r.pids) != 0 ||
			    r.pids > CT_PIDS_MAX) {
				warnx("-p %s: 1 to " CT_PIDS_MAX_S, argv[i]);
				return (2);
			}
		} else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			if (ct_size(argv[++i], &r.disk) != 0 ||
			    r.disk < CT_PLACE_DISK) {
				warnx("-d %s: a size, 1G at least: the place's "
				    "own", argv[i]);
				return (2);
			}
		} else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
			/* One word, the ports a comma apart. */
			gotf = 1;
			for (f = argv[++i]; f != NULL; f = e) {
				if ((e = strchr(f, ',')) != NULL)
					*e++ = '\0';
				if ((why = ct_grant_add(&r, f, NULL)) != NULL) {
					warnx("-f %s: %s", f, why);
					return (2);
				}
			}
		} else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
			gotl = 1;
			if ((why = ct_grant_add(&r, NULL, argv[++i])) != NULL) {
				warnx("-l %s: %s", argv[i], why);
				return (2);
			}
		} else
			goto usage;
	if (!ct_user_name_ok(user)) {
		warnx("%s: not a user's name", user);
		return (2);
	}
	if (vm_root("ct") != 0)
		return (1);
	if ((pw = getpwnam(user)) == NULL) {
		warnx("no user %s", user);
		return (1);
	}
	if (pw->pw_uid == 0 || strcmp(user, CT_USER) == 0 ||
	    pw->pw_uid >= CT_RANGE_FLOOR) {
		warnx("%s: not a user to allow", user);
		return (1);
	}
	r.uid = pw->pw_uid;
	/*
	 * Allowed already: a grant not given again kept, one dropped said;
	 * the disk cap kept with no -d: -d alone changes it.
	 */
	rec_path(p, sizeof(p), user);
	if (lstat(p, &sb) == 0 && ct_record_read(user, &old) == 0 &&
	    old.uid == r.uid) {
		grants_keep(user, &r, &old, gotf, gotl);
		if (r.disk < 0)
			r.disk = old.disk;
	}
	(void)strlcat(p, CT_REC_DENY, sizeof(p));
	if (vm_there(p)) {
		warnx("%s: a deny of theirs was cut: ct deny %s first", user,
		    user);
		return (1);
	}
	(void)snprintf(base, sizeof(base), CT_USERS "/%s", user);
	if (vm_mkdir(CT_USERS) != 0 || rec_write(user, &r) != 0 ||
	    dir_lay(base, 0, 0, CT_PLACE_MODE) != 0)
		return (1);
	(void)snprintf(p, sizeof(p), "%s/roots", base);
	if (dir_lay(p, 0, 0, CT_PLACE_MODE) != 0)
		return (1);
	(void)snprintf(p, sizeof(p), "%s/ct", base);
	if (dir_lay(p, pw->pw_uid, pw->pw_gid, 0700) != 0)
		return (1);
	for (i = 0; i < 3; i++) {
		(void)snprintf(p, sizeof(p), "%s/ct/%s", base,
		    (const char *[]){ "sv", "sv.d", "log" }[i]);
		if (dir_lay(p, pw->pw_uid, pw->pw_gid, 0700) != 0)
			return (1);
	}
	if (place_disk(base, pw->pw_uid) != 0)
		return (1);
	(void)snprintf(p, sizeof(p), CT_USERS_SV "%s", user);
	(void)snprintf(w, sizeof(w), "%s ct userboot %s", ct_kind.swmtool,
	    user);
	if (svc_lay(CT_PLACE_SVC, "/usr/local/bin/swmtool ct placed") != 0 ||
	    svc_lay(p, w) != 0)
		return (1);
	printf("%s: allowed, uid %lu%s%s%s, %zu port%s, %zu lan0%s\n", user,
	    (unsigned long)r.uid, r.memory > 0 ? ", memory limited" : "",
	    r.pids > 0 ? ", pids limited" : "",
	    r.disk > 0 ? ", disk capped" : "", r.nport, r.nport == 1 ? "" : "s",
	    r.nlan, r.nlan == 1 ? "" : "s");
	ct_disk_say(base);
	/* vmnat's pins and forwards: a grant gone is no user's now. */
	(void)vm_nat_hup();
	return (0);
usage:
	fprintf(stderr, "usage: swmtool ct allow <user> [-m size] "
	    "[-p pids] [-d disk] [-f ports] [-l lan0]\n");
	return (2);
}

/* words to a cgroup file, said on a failure.  0, or -1. */
static int
cg_put(const char *dir, const char *file, const char *words)
{
	char	p[PATH_MAX + 64];

	(void)snprintf(p, sizeof(p), "%s/%s", dir, file);
	if (sys_put(p, words) != 0) {
		warn("%s", p);
		return (-1);
	}
	return (0);
}

/* The controllers dir hands its children: best effort, each alone. */
static void
cg_hand(const char *dir)
{
	static const char *const	on[] = { "+cpu", "+io", "+memory",
	    "+pids" };
	char				p[PATH_MAX + 64];
	size_t				i;

	(void)snprintf(p, sizeof(p), "%s/cgroup.subtree_control", dir);
	for (i = 0; i < sizeof(on) / sizeof(on[0]); i++)
		(void)sys_put(p, on[i]);
}

/*
 * The user's disk limits laid again, as root at each boot: their place's
 * and each root's (ct_disk_again, its range its wrapper's group), one
 * made while quota was off.  A failure said; the boot goes on: one
 * root's limit is no reason to keep every other from its start.
 */
static void
user_disks(const char *user)
{
	struct dirent	*de;
	struct stat	 sb;
	char		 base[PATH_MAX];
	DIR		*d;

	(void)snprintf(base, sizeof(base), CT_USERS "/%s", user);
	(void)place_disk(base, ct_at.uid);
	if ((d = opendir(ct_at.roots)) == NULL) {
		warn("%s", ct_at.roots);
		return;
	}
	while ((de = readdir(d)) != NULL)
		if (vm_name_ok(de->d_name) && fstatat(dirfd(d), de->d_name, &sb,
		    AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(sb.st_mode) &&
		    sb.st_uid == 0)
			(void)ct_disk_again(de->d_name, (unsigned long)sb.st_gid);
	(void)closedir(d);
}

/*
 * ct userboot <user>, runsvdir-<user>'s run, as root at each boot: the
 * user's cgroup, CT_USERS_CG/<uid>, its limits the record's, delegated
 * (the directory and the files a delegate writes theirs), this process
 * moved into its child sv; their run directory; their disk limits
 * (user_disks); then the user for good, no group but their own, runsvdir
 * over their services.
 */
int
ct_userboot(const char *user)
{
	static const char *const	 deleg[] = { "cgroup.procs",
	    "cgroup.threads", "cgroup.subtree_control", NULL };
	struct ct_record		 r;
	char				 cg[SV_PATH], p[PATH_MAX], v[32];
	char				 a0[] = "runsvdir", a1[] = "-P";
	char				 e0[] =
	    "PATH=/usr/bin:/usr/sbin:/bin:/sbin";
	char				*av[4], *env[] = { e0, NULL };
	int				 i;

	if (vm_root("ct") != 0 || ct_place_user(user) != 0 ||
	    ct_record_read(user, &r) != 0)
		return (1);
	(void)strlcpy(cg, ct_at.cgroup, sizeof(cg));
	if (vm_mkdir(CT_USERS_CG) != 0)
		return (1);
	cg_hand("/sys/fs/cgroup");
	cg_hand(CT_USERS_CG);
	if (mkdir(cg, 0755) != 0 && errno != EEXIST) {
		warn("%s", cg);
		return (1);
	}
	(void)snprintf(v, sizeof(v), "%lld", (long long)r.memory);
	if ((r.memory > 0 && (cg_put(cg, "memory.max", v) != 0 ||
	    cg_put(cg, "memory.swap.max", "0") != 0)))
		return (1);
	(void)snprintf(v, sizeof(v), "%lld", (long long)r.pids);
	if (r.pids > 0 && cg_put(cg, "pids.max", v) != 0)
		return (1);
	/* Root's file: deny's walk of it is CT_CG_DEPTH deep at most. */
	if (cg_put(cg, "cgroup.max.depth", CT_CG_DEPTH) != 0)
		return (1);
	user_disks(user);
	cg_hand(cg);
	if (lchown(cg, ct_at.uid, ct_at.gid) != 0) {
		warn("%s", cg);
		return (1);
	}
	for (i = 0; deleg[i] != NULL; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", cg, deleg[i]);
		if (lchown(p, ct_at.uid, ct_at.gid) != 0) {
			warn("%s", p);
			return (1);
		}
	}
	/* runsvdir and its runs in sv: the common ancestor theirs. */
	(void)snprintf(p, sizeof(p), "%s/sv", cg);
	if (dir_lay(p, ct_at.uid, ct_at.gid, 0755) != 0)
		return (1);
	(void)snprintf(v, sizeof(v), "%d", (int)getpid());
	if (cg_put(p, "cgroup.procs", v) != 0)
		return (1);
	if (vm_mkdir(CT_USERS_RUN) != 0 ||
	    dir_lay(ct_at.run, ct_at.uid, ct_at.gid, 0700) != 0)
		return (1);
	if (setgroups(0, NULL) != 0 || setresgid(ct_at.gid, ct_at.gid,
	    ct_at.gid) != 0 || setresuid(ct_at.uid, ct_at.uid, ct_at.uid) !=
	    0 || setuid(0) == 0) {
		warn("%s", user);
		return (1);
	}
	av[0] = a0;
	av[1] = a1;
	av[2] = ct_at.service;
	av[3] = NULL;
	(void)chdir("/");
	execve("/usr/bin/runsvdir", av, env);
	warn("/usr/bin/runsvdir");
	return (1);
}

int
ct_cg_populated(const char *dir)
{
	char	p[PATH_MAX + 32], b[256];

	(void)snprintf(p, sizeof(p), "%s/cgroup.events", dir);
	if (vt_slurp(p, b, sizeof(b)) < 0)
		return (errno == ENOENT ? 0 : -1);
	return (strstr(b, "populated 1\n") != NULL);
}

int
ct_cg_up(const char *name)
{
	static const char *const	sub[] = { "ct", "run" };
	char				p[PATH_MAX];
	size_t				i;
	int				up = 0;

	for (i = 0; up == 0 && i < sizeof(sub) / sizeof(sub[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s/%s", ct_at.cgroup, name,
		    sub[i]);
		up = ct_cg_populated(p);
	}
	return (up);
}

/*
 * dir's cgroups emptied (cgroup.kill), waited till "populated 0", then
 * removed children first, depth levels below at most (userboot's
 * cgroup.max.depth, root's file, bounds what a user makes).  cgroupfs
 * has no links to follow.  0, or -1 said.
 */
static int
cg_gone(const char *dir, int depth)
{
	struct dirent	*d;
	DIR		*dp;
	char		 p[PATH_MAX];
	int		 i, rc = 0;

	(void)snprintf(p, sizeof(p), "%s/cgroup.kill", dir);
	if (sys_put(p, "1") != 0) {
		if (errno == ENOENT)
			return (0);
		warn("%s", p);
		return (-1);
	}
	for (i = 0; i < SV_WAIT_S * 10 && ct_cg_populated(dir) == 1; i++)
		sv_nap_ms(100);
	if ((dp = opendir(dir)) == NULL)
		return (-1);
	while ((d = readdir(dp)) != NULL)
		if (d->d_type == DT_DIR && d->d_name[0] != '.') {
			(void)snprintf(p, sizeof(p), "%s/%s", dir, d->d_name);
			if (depth == 0 || cg_gone(p, depth - 1) != 0)
				rc = -1;
		}
	(void)closedir(dp);
	if (rmdir(dir) != 0 && errno != ENOENT) {
		warn("%s", dir);
		rc = -1;
	}
	return (rc);
}

/* The ids deny kills: the user's uid, and their ranges' (n at start). */
struct deny_ids {
	uid_t			 uid;
	const unsigned long	*start;
	int			 n;
};

static int
deny_id(const struct deny_ids *ids, unsigned long u)
{
	int	i;

	if (u == (unsigned long)ids->uid)
		return (1);
	for (i = 0; i < ids->n; i++)
		if (u >= ids->start[i] && u - ids->start[i] < CT_RANGE_IDS)
			return (1);
	return (0);
}

/*
 * A status file's words: a zombie (State: Z) is 0, no matter; one with
 * a real, effective, saved or file-system uid of ids' is 1; else 0.
 * -1 when unread (gone).
 */
static int
status_ours(const char *path, const struct deny_ids *ids)
{
	unsigned long	u[4];
	char		b[8192], *l;
	int		i;

	if (vt_slurp(path, b, sizeof(b)) <= 0)
		return (-1);
	if ((l = strstr(b, "\nState:")) != NULL && l[strspn(l + 7, " \t") +
	    7] == 'Z')
		return (0);
	if ((l = strstr(b, "\nUid:")) == NULL || sscanf(l + 5,
	    "%lu %lu %lu %lu", &u[0], &u[1], &u[2], &u[3]) != 4)
		return (-1);
	for (i = 0; i < 4; i++)
		if (deny_id(ids, u[i]))
			return (1);
	return (0);
}

/* pid or any of its threads (each its own ids) ids': 1, 0, or -1. */
static int
proc_ours(long pid, const struct deny_ids *ids)
{
	struct dirent	*d;
	DIR		*dp;
	char		 p[96];
	int		 r, any = -1;

	(void)snprintf(p, sizeof(p), "/proc/%ld/task", pid);
	if ((dp = opendir(p)) == NULL)
		return (-1);
	while (any != 1 && (d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "/proc/%ld/task/%.20s/status",
		    pid, d->d_name);
		if ((r = status_ours(p, ids)) >= 0 && any != 1)
			any = r;
	}
	(void)closedir(dp);
	return (any);
}

/*
 * Every process of ids' killed: by its pidfd, held, then its ids read
 * again (the pid not reused between), then pidfd_send_signal; /proc
 * scanned again till a scan finds none.  Zombies are past killing and
 * hold nothing.  0, or -1 when one stays after CT_KILL_ROUNDS.
 */
static int
ids_kill(const struct deny_ids *ids)
{
	struct dirent	*d;
	DIR		*dp;
	char		*e;
	long		 pid;
	int		 round, fd, found;

	for (round = 0; round < CT_KILL_ROUNDS; round++) {
		if ((dp = opendir("/proc")) == NULL)
			return (-1);
		found = 0;
		while ((d = readdir(dp)) != NULL) {
			pid = strtol(d->d_name, &e, 10);
			if (*e != '\0' || pid <= 1 || pid == (long)getpid() ||
			    proc_ours(pid, ids) != 1)
				continue;
			found = 1;
			if ((fd = (int)syscall(SYS_pidfd_open, (pid_t)pid,
			    0)) < 0)
				continue;
			if (proc_ours(pid, ids) == 1)
				(void)syscall(SYS_pidfd_send_signal, fd,
				    SIGKILL, NULL, 0);
			(void)close(fd);
		}
		(void)closedir(dp);
		if (!found)
			return (0);
		sv_nap_ms(100);
	}
	return (-1);
}

/*
 * As uid, gid: kill(-1, SIGKILL), each process the user may signal --
 * the uid's own, whatever their namespaces -- in one call, again till it
 * finds none to signal or CT_KILL_ROUNDS; a child of this one, so root
 * is never the user.  0, or -1 said.
 */
static int
uid_kill_all(uid_t uid, gid_t gid)
{
	pid_t	pid;
	int	st, i;

	if ((pid = fork()) < 0) {
		warn("fork");
		return (-1);
	}
	if (pid == 0) {
		if (setgroups(0, NULL) != 0 || setresgid(gid, gid, gid) != 0 ||
		    setresuid(uid, uid, uid) != 0)
			_exit(1);
		for (i = 0; i < CT_KILL_ROUNDS; i++) {
			if (kill(-1, SIGKILL) != 0 && errno == ESRCH)
				_exit(0);
			sv_nap_ms(20);
		}
		_exit(0);
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		continue;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1);
}

static void
deny_starts_path(char *b, size_t n, const char *user)
{
	(void)snprintf(b, n, CT_USERS "/%s.ranges", user);
}

/*
 * user's ranges, the ones retire takes, into start (max): those in
 * /etc/subuid now, and a cut deny's (CT_USERS/<user>.ranges, root's),
 * which its retire left under CT_SPENT's name; all of them written
 * there before the retire, so a deny cut after it still kills them.
 * Their count, or -1 said.
 */
static int
deny_starts(const char *user, unsigned long *start, int max)
{
	struct stat	 sb;
	char		 p[PATH_MAX], *b, *l, *e;
	size_t		 len;
	FILE		*f;
	unsigned long	 v;
	int		 i, k, n;

	if (vm_file_read("/etc/subuid", CT_SUBID_READ, &b, &len) != 0)
		return (-1);
	n = ct_subid_starts(b, len, user, start, max);
	free(b);
	if (n < 0)
		return (-1);
	deny_starts_path(p, sizeof(p), user);
	if (lstat(p, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == 0 &&
	    vm_file_read(p, (size_t)max * 12, &b, &len) == 0) {
		for (l = b; *l != '\0' && n < max; l = *e ? e + 1 : e) {
			errno = 0;
			v = strtoul(l, &e, 10);
			if (errno != 0 || e == l || (*e != '\n' && *e != '\0'))
				break;
			for (i = 0; i < n && start[i] != v; i++)
				continue;
			if (i == n)
				start[n++] = v;
		}
		free(b);
	}
	if ((f = fopen(p, "we")) == NULL) {
		warn("%s", p);
		return (-1);
	}
	for (k = 0; k < n; k++)
		fprintf(f, "%lu\n", start[k]);
	if (fflush(f) != 0 || fsync(fileno(f)) != 0 || fclose(f) != 0) {
		warn("%s", p);
		return (-1);
	}
	return (n);
}

/* uid's container name's cgroup, CT_USERS_CG/<uid>/<name>, into b. */
void
ct_user_cgroup(char *b, size_t n, uid_t uid, const char *name)
{
	(void)snprintf(b, n, CT_USERS_CG "/%lu/%s", (unsigned long)uid, name);
}

/* A name of roots/, sorted. */
static int
name_cmp(const void *a, const void *b)
{
	return (strcmp(((const struct vm_name *)a)->s,
	    ((const struct vm_name *)b)->s));
}

/*
 * user's containers, the names in their place's roots/ (root's, 0711,
 * each <name> its range's: the place helper's alone), sorted: never
 * their ct/, which is theirs to lay out.  n, or -1 said.
 */
static int
user_names(const char *user, struct vm_name **names)
{
	struct vm_name	*v = NULL, *t;
	struct dirent	*d;
	struct stat	 sb;
	DIR		*dp;
	char		 p[PATH_MAX];
	int		 fd, n = 0, max = 0;

	*names = NULL;
	(void)snprintf(p, sizeof(p), CT_USERS "/%s/roots", user);
	if ((fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 0 : -1);
	if (fstat(fd, &sb) != 0 || sb.st_uid != 0 || (sb.st_mode & 022) ||
	    (dp = fdopendir(fd)) == NULL) {
		warnx("%s: not root's", p);
		(void)close(fd);
		return (-1);
	}
	while ((d = readdir(dp)) != NULL) {
		if (!vm_name_ok(d->d_name) || fstatat(fd, d->d_name, &sb,
		    AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(sb.st_mode))
			continue;
		if (n == max) {
			max = max == 0 ? 8 : max * 2;
			if ((t = reallocarray(v, (size_t)max,
			    sizeof(*v))) == NULL) {
				warn("reallocarray");
				free(v);
				(void)closedir(dp);
				return (-1);
			}
			v = t;
		}
		(void)strlcpy(v[n++].s, d->d_name, sizeof(v[0].s));
	}
	(void)closedir(dp);
	if (n > 0)
		qsort(v, (size_t)n, sizeof(*v), name_cmp);
	*names = v;
	return (n);
}

/* A record's user from its file's name, <user>.yaml.  1 or 0. */
static int
rec_named(const struct dirent *d)
{
	size_t	n = strlen(d->d_name);
	char	u[VM_USER_MAX + 1];

	if (n <= 5 || n - 5 > VM_USER_MAX ||
	    strcmp(d->d_name + n - 5, ".yaml") != 0)
		return (0);
	memcpy(u, d->d_name, n - 5);
	u[n - 5] = '\0';
	return (ct_user_name_ok(u));
}

int
ct_users_each(int (*fn)(const char *, uid_t, const char *, void *),
    void *arg)
{
	struct dirent	**d = NULL;
	struct vm_name	 *names;
	struct ct_record  r;
	char		  user[VM_USER_MAX + 1];
	int		  n, m, i, j, rc = 0;

	if ((n = scandir(CT_USERS, &d, rec_named, alphasort)) < 0)
		return (errno == ENOENT ? 0 : -1);
	for (i = 0; i < n; i++) {
		(void)snprintf(user, sizeof(user), "%.*s",
		    (int)strlen(d[i]->d_name) - 5, d[i]->d_name);
		free(d[i]);
		if (rc != 0 || ct_record_read(user, &r) != 0 ||
		    (m = user_names(user, &names)) < 0)
			continue;
		for (j = 0; j < m && rc == 0; j++)
			rc = fn(user, r.uid, names[j].s, arg);
		free(names);
	}
	free(d);
	return (rc);
}

int
ct_user_uid(const char *user, uid_t *uid)
{
	struct ct_record	r;

	if (!ct_user_name_ok(user) || ct_record_read(user, &r) != 0)
		return (-1);
	*uid = r.uid;
	return (0);
}

enum vm_state
ct_user_state(uid_t uid, const char *name, pid_t *pid, time_t *since)
{
	struct timespec	ts;
	uint64_t	cpu, start;
	char		dir[PATH_MAX / 2], p[PATH_MAX], b[CT_CG_STAT_MAX], *e;
	long		hz = sysconf(_SC_CLK_TCK), v;
	ssize_t		r;

	*pid = 0;
	*since = 0;
	ct_user_cgroup(dir, sizeof(dir), uid, name);
	(void)snprintf(p, sizeof(p), "%s/ct", dir);
	if (ct_cg_populated(p) != 1)
		return (VM_DOWN);
	/* The run, the first of <name>/run: its start the container's. */
	(void)snprintf(p, sizeof(p), "%s/run/cgroup.procs", dir);
	if ((r = vt_slurp(p, b, sizeof(b))) <= 0)
		return (VM_UP);
	errno = 0;
	v = strtol(b, &e, 10);
	if (errno != 0 || e == b || v <= 0 || (*e != '\n' && *e != '\0'))
		return (VM_UP);
	*pid = (pid_t)v;
	if (hz > 0 && vt_pid_stat(*pid, &cpu, &start) == 0 &&
	    clock_gettime(CLOCK_BOOTTIME, &ts) == 0 &&
	    (uint64_t)ts.tv_sec >= start / (uint64_t)hz)
		*since = time(NULL) - (time_t)((uint64_t)ts.tv_sec -
		    start / (uint64_t)hz);
	return (VM_UP);
}

/* A container of the place's up: its <uid>/<name> populated, not sv. */
static int
place_up(char *name, size_t n)
{
	struct dirent	*d;
	DIR		*dp;
	char		 p[PATH_MAX];
	int		 up = 0;

	if ((dp = opendir(ct_at.cgroup)) == NULL)
		return (0);
	while (!up && (d = readdir(dp)) != NULL) {
		if (d->d_type != DT_DIR || d->d_name[0] == '.' ||
		    strcmp(d->d_name, "sv") == 0)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", ct_at.cgroup, d->d_name);
		if (ct_cg_populated(p) == 1) {
			(void)strlcpy(name, d->d_name, n);
			up = 1;
		}
	}
	(void)closedir(dp);
	return (up);
}

/*
 * A denied user's disk limits gone: their place's, and, their roots gone
 * with it (n not 0), each root's, start's n.  Said; never reused ids, so a
 * limit left holds nothing.
 */
static void
deny_disks(uid_t uid, int n, const unsigned long *start)
{
	int	fd, i;

	if ((fd = open(CT_USERS, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return;
	(void)ct_disk_clear(fd, CT_USERS, ct_prj_place(uid));
	for (i = 0; i < n; i++)
		(void)ct_disk_clear(fd, CT_USERS, ct_prj_of(start[i]));
	(void)close(fd);
}

/*
 * ct deny <user> [-f] [-k], by root, from their record's uid (their
 * passwd entry may be gone): refused while a container of theirs is up
 * (their cgroup's words, never their supervise files); -f goes on.  The
 * record set aside first (the place helper refuses them), a create of
 * theirs under way waited out (roots/'s lock), then their ranges
 * retired: none is mapped again.  Then their runsvdir gone, their cgroup
 * killed, every process of their uid killed as them (kill -1), every one
 * left with an id of theirs or their ranges' killed, a failed retire
 * too; then, retired, their place and record gone (-k: roots/ kept,
 * root's alone, 0700).
 */
int
ct_deny(int argc, char **argv)
{
	struct ct_record	 r;
	struct deny_ids		 ids;
	struct passwd		*pw;
	char			 base[SV_PATH], p[PATH_MAX], q[PATH_MAX];
	char			 link[PATH_MAX], up[VM_NAME_MAX + 1];
	char			 user[VM_USER_MAX + 1], rp[SV_PATH];
	unsigned long		 start[4096];
	int			 i, k, lk, retired = 1, force = 0, keep = 0;

	if (argc < 1)
		goto usage;
	for (i = 1; i < argc; i++)
		if (strcmp(argv[i], "-f") == 0)
			force = 1;
		else if (strcmp(argv[i], "-k") == 0)
			keep = 1;
		else
			goto usage;
	if (!ct_user_name_ok(argv[0])) {
		warnx("%s: not a user's name", argv[0]);
		return (2);
	}
	if (vm_root("ct") != 0 || rec_read_of(argv[0], &r, 1) != 0)
		return (1);
	(void)strlcpy(user, argv[0], sizeof(user));
	pw = getpwnam(user);
	place_fill(user, r.uid, pw != NULL && pw->pw_uid == r.uid ?
	    pw->pw_gid : (gid_t)r.uid);
	if (!force && place_up(up, sizeof(up))) {
		warnx("%s: %s up: stop it, or ct deny %s -f", user, up, user);
		return (1);
	}
	rec_path(rp, sizeof(rp), user);
	(void)snprintf(q, sizeof(q), "%s" CT_REC_DENY, rp);
	if (vm_there(rp) && rename(rp, q) != 0) {
		warn("%s", rp);
		return (1);
	}
	if ((lk = vm_dir_lock(ct_at.roots, "ct")) < 0 && vm_there(ct_at.roots))
		return (1);
	if ((k = deny_starts(user, start, (int)(sizeof(start) /
	    sizeof(start[0])))) < 0 || ct_subid_retire_files(user) < 0) {
		warnx("%s: ranges not retired: kill goes on", user);
		retired = 0;
	}
	if (k < 0)
		k = 0;
	if (lk >= 0)
		(void)close(lk);
	/* Their runsvdir: root's files alone, never the user's. */
	(void)snprintf(link, sizeof(link), "/var/service/" CT_USERS_SV "%s",
	    user);
	(void)snprintf(p, sizeof(p), "/etc/sv/" CT_USERS_SV "%s", user);
	if (unlink(link) != 0 && errno != ENOENT) {
		warn("%s", link);
		return (1);
	}
	if (cg_gone(ct_at.cgroup, 3) != 0)
		warnx("%s: its cgroup not all gone", ct_at.cgroup);
	(void)sv_wait_held(p, 0, SV_WAIT_S);
	if (vm_there(p) && remove_beneath(AT_FDCWD, p) != 0) {
		warn("%s", p);
		return (1);
	}
	ids.uid = r.uid;
	ids.start = start;
	ids.n = k;
	/* Their own process may kill the kill's child: the scan goes on. */
	if (uid_kill_all(r.uid, ct_at.gid) != 0)
		warnx("%s: the kill as them was cut: the scan goes on", user);
	if (ids_kill(&ids) != 0) {
		warnx("%s: a process of theirs left", user);
		return (1);
	}
	(void)cg_gone(ct_at.cgroup, 3);
	/* Their place and record stay: deny again retires the ranges. */
	if (!retired)
		return (1);
	(void)snprintf(base, sizeof(base), CT_USERS "/%s", user);
	deny_disks(r.uid, keep ? 0 : k, start);
	(void)snprintf(p, sizeof(p), "%s/ct", base);
	if (keep && (chmod(ct_at.roots, 0700) != 0 || chmod(base, 0700) !=
	    0) && errno != ENOENT) {
		warn("%s", ct_at.roots);
		return (1);
	}
	if ((keep ? remove_beneath(AT_FDCWD, p) : remove_beneath(AT_FDCWD,
	    base)) != 0 && errno != ENOENT) {
		warn("%s", keep ? p : base);
		return (1);
	}
	(void)remove_beneath(AT_FDCWD, ct_at.run);
	deny_starts_path(p, sizeof(p), user);
	if ((unlink(p) != 0 && errno != ENOENT) ||
	    (unlink(q) != 0 && errno != ENOENT)) {
		warn("%s", q);
		return (1);
	}
	printf("%s: denied, %d range%s retired%s\n", user, k, k == 1 ? "" :
	    "s", keep ? ", the roots kept, root's alone" : "");
	/* vmnat's records of theirs, their pins and forwards, gone. */
	(void)vm_nat_hup();
	return (0);
usage:
	fprintf(stderr, "usage: swmtool ct deny <user> [-f] [-k]\n");
	return (2);
}

/* One answer, said and sent; a peer gone is no matter. */
void
ct_ans_send(int fd, int status, unsigned long start, const char *why)
{
	struct ct_place_ans	a;

	memset(&a, 0, sizeof(a));
	a.status = status;
	a.start = (uint32_t)start;
	if (why != NULL)
		(void)strlcpy(a.why, why, sizeof(a.why));
	(void)send(fd, &a, sizeof(a), MSG_NOSIGNAL);
}

/*
 * One connection, the helper's child: its request read whole within
 * CT_PLACE_DEADLINE_S, nothing past it, checked; the peer's uid's user
 * and record; then the request done, its answer sent.  Its exit.
 */
static int
place_serve(int fd, uid_t uid)
{
	struct ct_place_req	 q;
	struct timeval		 tv = { CT_PLACE_DEADLINE_S, 0 };
	struct passwd		*pw;
	unsigned long		 start;
	const char		*why;
	char			 w[128], extra;
	ssize_t			 n;

	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
		return (1);
	n = recv(fd, &q, sizeof(q), MSG_WAITALL);
	if (n != (ssize_t)sizeof(q)) {
		ct_ans_send(fd, -1, 0, "a short or slow request");
		return (1);
	}
	if (recv(fd, &extra, 1, MSG_DONTWAIT) > 0) {
		ct_ans_send(fd, -1, 0, "one request per connection");
		return (1);
	}
	if ((why = ct_place_req_ok(&q)) != NULL) {
		ct_ans_send(fd, -1, 0, why);
		return (1);
	}
	if ((pw = getpwuid(uid)) == NULL || ct_place_user(pw->pw_name) !=
	    0) {
		ct_ans_send(fd, -1, 0, "not allowed");
		return (1);
	}
	start = 0;
	if ((q.op == CT_PLACE_CREATE ? ct_place_create(q.name, q.image,
	    q.disk, &start, w, sizeof(w)) : q.op == CT_PLACE_CLONE ?
	    ct_place_clone(q.image, q.name, &start, w, sizeof(w)) :
	    ct_place_rm(q.name, w, sizeof(w))) != 0) {
		ct_ans_send(fd, -1, 0, w);
		return (1);
	}
	printf("%s: %s's %s %s, range %lu\n", CT_PLACE_SVC, pw->pw_name,
	    q.name, q.op == CT_PLACE_RM ? "removed, its range retired" :
	    "made", start);
	(void)fflush(stdout);
	ct_ans_send(fd, 0, start, NULL);
	return (0);
}

/* A copy past CT_PLACE_COPY_S: its process group, cp's, killed. */
static void
place_late(int sig)
{
	(void)sig;
	(void)kill(0, SIGKILL);
}

/*
 * uid a user's with a record, its uid theirs: the helper's first check,
 * before a slot or the rate is taken.  Quiet: a flood says nothing.
 */
int
ct_user_known(uid_t uid)
{
	struct ct_record	 r;
	struct passwd		*pw;
	struct stat		 sb;
	char			 p[SV_PATH];

	if (uid == 0 || (pw = getpwuid(uid)) == NULL ||
	    !ct_user_name_ok(pw->pw_name))
		return (0);
	rec_path(p, sizeof(p), pw->pw_name);
	return (lstat(p, &sb) == 0 && S_ISREG(sb.st_mode) &&
	    sb.st_uid == 0 && ct_record_read(pw->pw_name, &r) == 0 &&
	    r.uid == uid);
}

/* uid let in: under CT_PLACE_CONNS at once and CT_PLACE_RATE a minute. */
static const char *
place_let(struct ct_book *k, uid_t uid)
{
	time_t	now = time(NULL);
	int	i, conns = 0, free = -1, slot = -1;

	for (i = 0; i < CT_PLACE_KIDS; i++)
		if (k->kid[i].pid > 0 && k->kid[i].uid == uid)
			conns++;
	if (conns >= CT_PLACE_CONNS)
		return ("too many connections");
	for (i = 0; i < CT_PLACE_UIDS; i++) {
		if (k->rate[i].n > 0 && k->rate[i].uid == uid)
			slot = i;
		else if (k->rate[i].n == 0 || now - k->rate[i].t >= 60)
			free = i;
	}
	if (slot < 0) {
		if (free < 0)
			return ("busy");
		slot = free;
		k->rate[slot].uid = uid;
		k->rate[slot].t = now;
		k->rate[slot].n = 0;
	}
	if (now - k->rate[slot].t >= 60) {
		k->rate[slot].t = now;
		k->rate[slot].n = 0;
	}
	if (k->rate[slot].n >= CT_PLACE_RATE)
		return ("too many requests");
	k->rate[slot].n++;
	return (NULL);
}

int
ct_helper_listen(const char *sock)
{
	struct sockaddr_un	sun;
	int			lfd;

	(void)signal(SIGPIPE, SIG_IGN);
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, sock, sizeof(sun.sun_path));
	(void)unlink(sock);
	if ((lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(lfd, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    chmod(sock, 0666) != 0 || listen(lfd, 16) != 0) {
		warn("%s", sock);
		if (lfd >= 0)
			(void)close(lfd);
		return (-1);
	}
	return (lfd);
}

void
ct_helper_reap(struct ct_book *k)
{
	pid_t	pid;
	int	i;

	while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
		for (i = 0; i < CT_PLACE_KIDS; i++)
			if (k->kid[i].pid == pid)
				k->kid[i].pid = 0;
}

int
ct_helper_take(int lfd, struct ct_book *k, int (*known)(uid_t), uid_t *uid,
    int *slot)
{
	struct ucred	 cr;
	socklen_t	 cl;
	const char	*why;
	int		 fd, i;

	if ((fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC)) < 0)
		return (-1);
	cl = sizeof(cr);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) != 0) {
		(void)close(fd);
		return (-1);
	}
	/* No record, no slot: a range's uid or a stranger's flood. */
	if (!known(cr.uid)) {
		ct_ans_send(fd, -1, 0, "not allowed");
		(void)close(fd);
		return (-1);
	}
	for (i = 0; i < CT_PLACE_KIDS && k->kid[i].pid != 0; i++)
		continue;
	why = i == CT_PLACE_KIDS ? "busy" : place_let(k, cr.uid);
	if (why != NULL) {
		ct_ans_send(fd, -1, 0, why);
		(void)close(fd);
		return (-1);
	}
	*uid = cr.uid;
	*slot = i;
	return (fd);
}

/*
 * ct placed, the place helper, root's runit service: CT_PLACE_SOCK,
 * 0666, one forked child per connection, the loop never waiting on one.
 */
int
ct_placed(void)
{
	static struct ct_book	 k;
	struct pollfd		 pfd;
	uid_t			 uid;
	pid_t			 pid;
	int			 lfd, fd, i;

	if (vm_root("ct") != 0 || (lfd = ct_helper_listen(CT_PLACE_SOCK)) < 0)
		return (1);
	printf("%s: on %s\n", CT_PLACE_SVC, CT_PLACE_SOCK);
	(void)fflush(stdout);
	for (;;) {
		ct_helper_reap(&k);
		pfd.fd = lfd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 1000) <= 0)
			continue;
		if ((fd = ct_helper_take(lfd, &k, ct_user_known, &uid,
		    &i)) < 0)
			continue;
		if ((pid = fork()) < 0) {
			ct_ans_send(fd, -1, 0, "busy");
			(void)close(fd);
			continue;
		}
		if (pid == 0) {
			(void)close(lfd);
			/*
			 * Its own process group, cp's too: at
			 * CT_PLACE_COPY_S all of it killed; the next create,
			 * clone or rm of the name takes the copy's directory
			 * and spends its range (new_reclaim, cut_reclaim).
			 */
			(void)setpgid(0, 0);
			(void)signal(SIGALRM, place_late);
			(void)alarm(CT_PLACE_COPY_S);
			_exit(place_serve(fd, uid));
		}
		k.kid[i].pid = pid;
		k.kid[i].uid = uid;
		(void)close(fd);
	}
}

/*
 * One request q (n bytes) to a helper's sock (who, said), ns (-1: none)
 * with it by SCM_RIGHTS, its answer into a: 0 done, or -1 said.
 */
static int
helper_ask(const char *sock, const char *who, const char *name,
    const void *q, size_t n, int ns, struct ct_place_ans *a)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}			 cm;
	struct sockaddr_un	 sun;
	struct msghdr		 mh;
	struct cmsghdr		*c;
	struct iovec		 iov;
	int			 fd;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, sock, sizeof(sun.sun_path));
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		warn("%s: %s", sock, who);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = (void *)(uintptr_t)q;
	iov.iov_len = n;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (ns >= 0) {
		memset(&cm, 0, sizeof(cm));
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &ns, sizeof(int));
	}
	if (sendmsg(fd, &mh, MSG_NOSIGNAL) != (ssize_t)n ||
	    recv(fd, a, sizeof(*a), MSG_WAITALL) != (ssize_t)sizeof(*a)) {
		warnx("%s: %s did not answer", name, who);
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	a->why[sizeof(a->why) - 1] = '\0';
	if (a->status != 0) {
		warnx("%s: %s", name, a->why);
		return (-1);
	}
	return (0);
}

int
ct_place_ask(enum ct_place_op op, const char *name, const char *image,
    int64_t disk, struct ct_place_ans *a)
{
	struct ct_place_req	q;

	memset(&q, 0, sizeof(q));
	q.magic = CT_PLACE_MAGIC;
	q.op = op;
	(void)strlcpy(q.name, name, sizeof(q.name));
	(void)strlcpy(q.image, image, sizeof(q.image));
	q.disk = disk;
	return (helper_ask(CT_PLACE_SOCK, "the place helper", name, &q,
	    sizeof(q), -1, a));
}

int
ct_nat_ask(struct ct_nat_req *q, int ns)
{
	struct ct_place_ans	a;

	q->magic = CT_NAT_MAGIC;
	return (helper_ask(CT_NAT_SOCK, "vmnat", q->name, q, sizeof(*q), ns,
	    &a));
}

int
ct_nat_fwd_put(struct ct_nat_req *q, const char *s)
{
	struct net_nat_fwd	x;

	if (vm_fwd_parse(s, &x) != 0) {
		warnx("%s: not a forward", s);
		return (-1);
	}
	if (q->nfwd == CT_FWD_MAX) {
		warnx("%s: past " CT_FWD_MAX_S " forwards", s);
		return (-1);
	}
	q->fwd[q->nfwd].proto = x.proto;
	q->fwd[q->nfwd].host = x.host;
	q->fwd[q->nfwd].guest = x.guest;
	q->nfwd++;
	return (0);
}

int
ct_nat_ports(const char *name, const struct vm_map *m)
{
	struct ct_nat_req	 q;
	const struct vm_opt	*o;
	size_t			 i;

	memset(&q, 0, sizeof(q));
	q.op = CT_NAT_PORTS;
	(void)strlcpy(q.name, name, sizeof(q.name));
	if ((o = vm_map_get(m, VM_FWD_KEY)) != NULL)
		for (i = 0; i < o->n; i++)
			if (o->v[i] == NULL || ct_nat_fwd_put(&q, o->v[i]) != 0)
				return (-1);
	return (ct_nat_ask(&q, -1));
}
