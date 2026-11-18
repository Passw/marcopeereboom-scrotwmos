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
 * A container's run step, runit's run (`swmtool ct run <name>`), and
 * ct exec.  Three processes:
 *
 *   run	root first: its own ids (ct_run_ids, the line CT_IDS<name>;
 *		a container from before them takes them here), the cgroup
 *		CT_CGROUP/<name> (its limits root's, the directory given to
 *		those ids), CT_RUN/<name> theirs, and the mover forked.  Then
 *		its ids' for good: it makes <name>/ct, clones the container
 *		into it, has the mover write its maps (a user's run:
 *		newuidmap and newgidmap, from the user's lines), writes
 *		CT_RUN/<name>/pid, serves the console (the master pid 1
 *		sends) on CT_RUN/<name>/console, and takes runsv's TERM as
 *		the stop: a byte to pid 1, then cgroup.kill CT_STOP_WAIT_S
 *		on.
 *   pid 1	the container's, swmtool's own code: root of its user
 *		namespace, its mount, pid, UTS, IPC and cgroup namespaces
 *		(and net, but for net: host); the root mounted, /proc, /sys,
 *		/dev with the console's pty, /run and the binds (their host
 *		paths opened here, in its own mount namespace), then
 *		pivot_root; with a net of its own, lo up,
 *		ping_group_range its groups, and its NICs' addresses and
 *		routes, the YAML's (eth_lay).  It starts
 *		init, reaps what is left to it, and at the stop stops init:
 *		a runsvdir's services each down by its runsv (runit's own
 *		stage 3), any other init TERM.  It ends when nothing is
 *		left.
 *   init	the YAML's, as uid 0 of the namespace, the console its
 *		terminal; a runsvdir's not, as Void's stage 2: the
 *		console's getty takes it.
 *
 * ct exec joins pid 1's namespaces by a pidfd, as the container's root,
 * a pty of the container's for the caller's terminal.
 *
 * Every process in the container, and every ct exec's, runs under
 * ct_filter's seccomp: no namespace, mount, module, key, BPF or clock
 * call, ENOSYS past the newest syscall it names.  Each exec drops
 * CAP_NET_ADMIN and CAP_NET_RAW from its bounding set, every container's:
 * no raw or packet socket, no link, address, route, qdisc or filter
 * change, and so no tc, nftables, xfrm or link-type module the kernel
 * would load for one; ping goes by ping_group_range, which a container
 * on the host's network takes from the host.  pid 1 sets the NICs before
 * init, the host's words, then drops both caps itself.  None runs with
 * no_new_privs: a set-id program in the root (su) raises ids within the
 * range alone.
 */

#include "installer/appliance.h"	/* fill_file_at */
#include "installer/ct.h"
#include "installer/install.h"
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/mount_api.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"	/* net_veth_pair */
#include "lib/libsession/seccomp.h"
#include "lib/libsession/sysfs.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <linux/capability.h>
#include <linux/netlink.h>
#include <linux/openat2.h>
#include <linux/sched.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>			/* IPPROTO_IP, IPPROTO_IPV6 */
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CT_KILL_WAIT_S	5	/* cgroup.kill to pid 1's end */
#define CT_CON_BUF	4096
#define CT_CPU_PERIOD	100000	/* cpu.max's period, us: the kernel's default */
/* The tmpfs mounts' bounds: /run (runit's supervise), /dev/shm, and a
 * --temp run's writes with no memory limit (with one: that limit). */
#define CT_RUN_SIZE	"16m"
#define CT_LOG_FD	16	/* init's log, past every end pid 1 holds */
#define CT_SHM_SIZE	"64m"
#define CT_TEMP_SIZE	"1g"
/* ping_group_range: every group of the range's, 0 to CT_RANGE_IDS - 1. */
#define CT_PING_GROUPS	"0 65535"
_Static_assert(CT_RANGE_IDS == 65536, "CT_PING_GROUPS is the range's");
#define CT_PATH		"/usr/bin:/usr/sbin"	/* Void's runit's */

/* The namespaces a container has; net's but for net: host. */
#define CT_NS	(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | \
	CLONE_NEWIPC)
#define CT_NS_ALL	(CT_NS | CLONE_NEWNET | CLONE_NEWCGROUP | CLONE_NEWTIME)

/* Kernel 6.15's, past the headers this tree builds with. */
#ifndef SYS_open_tree_attr
#define SYS_open_tree_attr	467
#endif
/*
 * The highest syscall ct_denied names: one numbered past it is newer
 * than the list, which could not judge it, and gets ENOSYS, as a kernel
 * without it gives.
 */
#define CT_SYS_LAST	SYS_open_tree_attr

/*
 * Denied in a container: what reaches past it to the host's kernel and
 * its other users.  Namespaces and mounts are its pid 1's, set up before
 * this; keys, modules, BPF, perf, io_uring, the clock, the box's power.
 */
static const int	ct_denied[] = {
	SYS_add_key, SYS_keyctl, SYS_request_key,
	SYS_bpf, SYS_perf_event_open, SYS_userfaultfd,
	SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register,
	SYS_init_module, SYS_finit_module, SYS_delete_module,
	SYS_kexec_load,
#ifdef SYS_kexec_file_load
	SYS_kexec_file_load,
#endif
#ifdef SYS_iopl
	SYS_iopl, SYS_ioperm,
#endif
	SYS_swapon, SYS_swapoff, SYS_reboot, SYS_acct, SYS_quotactl,
	SYS_syslog, SYS_open_by_handle_at, SYS_name_to_handle_at,
	SYS_mount, SYS_umount2, SYS_pivot_root, SYS_move_mount,
	SYS_open_tree, SYS_fsopen, SYS_fsconfig, SYS_fsmount, SYS_fspick,
	SYS_mount_setattr, SYS_open_tree_attr, SYS_setns,
#ifdef SYS_quotactl_fd
	SYS_quotactl_fd,
#endif
	SYS_settimeofday, SYS_clock_settime, SYS_clock_adjtime,
	SYS_adjtimex, SYS_fanotify_init,
};
static const struct seccomp_mask	ct_masked[] = {
	{ SYS_clone, 0, CT_NS_ALL },
	{ SYS_unshare, 0, CT_NS_ALL },
};
/*
 * clone3 takes its flags by pointer, which seccomp cannot read: ENOSYS,
 * and libc's clone takes its place (pthread_create's too).
 */
static const int	ct_clone3[] = { SYS_clone3 };

/*
 * No container keeps CAP_NET_ADMIN (caps_drop), so the kernel refuses
 * nftables' and xfrm's netlink writes already: a socket of either refused
 * too, each a large body of the kernel's, should a cap ever stay.
 */
static const struct seccomp_rule	ct_nl_denied[] = {
	{ SYS_socket, 0, AF_NETLINK, 2, NETLINK_NETFILTER },
	{ SYS_socket, 0, AF_NETLINK, 2, NETLINK_XFRM },
};

/*
 * Two families any user namespace opens, no cap asked, that no tool of
 * a container's needs: AF_ALG, the kernel's crypto by socket, a large
 * parser of its own; AF_VSOCK, whose CID space is the host's, shared
 * with every VM.  Each socket refused.
 */
static const struct seccomp_rule	ct_af_denied[] = {
	{ SYS_socket, 0, AF_ALG, 0, 0 },
	{ SYS_socket, 0, AF_VSOCK, 0, 0 },
};

/*
 * The old tables' writes, by setsockopt on any socket with
 * CAP_NET_ADMIN, each its own parser of the kernel's: iptables' and
 * ip6tables' replace and counters (64, 65), arptables' (96, 97) and
 * ebtables' (128, 129), all at IPPROTO_IP but ip6tables' at
 * IPPROTO_IPV6, each CAP_NET_ADMIN's, which no container keeps.  A deny
 * compares the low word, as the kernel reads the int (seccomp.c's
 * arg_words).
 */
#define CT_XT_REPLACE	64	/* IPT_SO_SET_REPLACE, IP6T_'s */
#define CT_ARPT_REPLACE	96	/* ARPT_SO_SET_REPLACE */
#define CT_EBT_ENTRIES	128	/* EBT_SO_SET_ENTRIES */
static const struct seccomp_rule	ct_xt_denied[] = {
	{ SYS_setsockopt, 1, IPPROTO_IP, 2, CT_XT_REPLACE },
	{ SYS_setsockopt, 1, IPPROTO_IP, 2, CT_XT_REPLACE + 1 },
	{ SYS_setsockopt, 1, IPPROTO_IPV6, 2, CT_XT_REPLACE },
	{ SYS_setsockopt, 1, IPPROTO_IPV6, 2, CT_XT_REPLACE + 1 },
	{ SYS_setsockopt, 1, IPPROTO_IP, 2, CT_ARPT_REPLACE },
	{ SYS_setsockopt, 1, IPPROTO_IP, 2, CT_ARPT_REPLACE + 1 },
	{ SYS_setsockopt, 1, IPPROTO_IP, 2, CT_EBT_ENTRIES },
	{ SYS_setsockopt, 1, IPPROTO_IP, 2, CT_EBT_ENTRIES + 1 },
};

#define NELEM(a)	((int)(sizeof(a) / sizeof((a)[0])))

/* ct_filter on this process, a container's.  0, or -1 said. */
static int
ct_filter(void)
{
	if (seccomp_install_deny(ct_clone3, NELEM(ct_clone3),
	    SECCOMP_RET_ERRNO | ENOSYS) != 0 ||
	    seccomp_install_past(CT_SYS_LAST, SECCOMP_RET_ERRNO | ENOSYS) !=
	    0 ||
	    seccomp_install_deny_rules(ct_nl_denied, NELEM(ct_nl_denied),
	    SECCOMP_RET_ERRNO | EPROTONOSUPPORT) != 0 ||
	    seccomp_install_deny_rules(ct_af_denied, NELEM(ct_af_denied),
	    SECCOMP_RET_ERRNO | EAFNOSUPPORT) != 0 ||
	    seccomp_install_deny_rules(ct_xt_denied, NELEM(ct_xt_denied),
	    SECCOMP_RET_ERRNO | EPERM) != 0 ||
	    seccomp_install_deny_masked(ct_denied, NELEM(ct_denied),
	    ct_masked, NELEM(ct_masked), NULL, SECCOMP_RET_ERRNO | EPERM) !=
	    0) {
		warn("seccomp");
		return (-1);
	}
	return (0);
}

/* words to a cgroup's file, sysfs.c's one write.  0, or -1 said. */
static int
put(const char *path, const char *words)
{
	if (sys_put(path, words) != 0) {
		warn("%s", path);
		return (-1);
	}
	return (0);
}

/* dir/name's owner uid:gid.  0, or -1 said. */
static int
own(const char *dir, const char *name, uid_t uid, gid_t gid)
{
	char	p[PATH_MAX];

	if (snprintf(p, sizeof(p), "%s%s%s", dir, name[0] ? "/" : "",
	    name) >= (int)sizeof(p)) {
		warnx("%s: too long", dir);
		return (-1);
	}
	if (lchown(p, uid, gid) != 0) {
		warn("%s", p);
		return (-1);
	}
	return (0);
}

/*
 * The controllers a container's cgroup has, each handed down from the
 * root to CT_CGROUP: a limit's, which c's YAML needs (cpu.max,
 * memory.max, pids.max); io and memory for the numbers ct top reads
 * (io.stat, memory.current) whatever its limits, said and gone on
 * without when the box will not.  0, or -1 said.
 */
static int
cg_ctls(const struct ct_conf *c)
{
	const struct {
		const char	*on;
		int		 need;	/* a limit's: without it, no start */
		int		 top;	/* top's numbers: without, "-" */
	}	ctl[] = {
		{ "+cpu", c->cpus > 0, 0 },
		{ "+io", 0, 1 },
		{ "+memory", c->memory > 0, 1 },
		{ "+pids", c->pids > 0, 0 },
	};
	char	p[PATH_MAX];
	size_t	i;

	/* A user's: their uid's alone, userboot handed it the rest. */
	(void)snprintf(p, sizeof(p), "%s/cgroup.subtree_control",
	    ct_at.cgroup);
	for (i = 0; i < sizeof(ctl) / sizeof(ctl[0]); i++) {
		if (!ctl[i].need && !ctl[i].top)
			continue;
		if ((ct_at.user != NULL ||
		    put("/sys/fs/cgroup/cgroup.subtree_control",
		    ctl[i].on) == 0) && put(p, ctl[i].on) == 0)
			continue;
		if (ctl[i].need)
			return (-1);
		warnx("%s: not handed down: top says \"-\"", ctl[i].on + 1);
	}
	return (0);
}

/*
 * One limit of dir's, a controller's file: v; without, "max" when the
 * file is there (a limit an earlier YAML set, gone from this one).  0,
 * or -1 said.
 */
static int
cg_limit(const char *dir, const char *file, const char *v)
{
	char	p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", dir, file);
	if (v == NULL)
		return (access(p, F_OK) == 0 ? put(p, "max") : 0);
	return (put(p, v));
}

/*
 * The cgroup, root's part: CT_CGROUP/<name> with the YAML's limits (its
 * files root's: the container cannot raise them), the directory itself
 * and the files a delegate writes given to the run's ids, and this
 * process moved into its child run: the run makes ct beside it, the
 * container's, and clones into it (CLONE_INTO_CGROUP, <name> the two's
 * ancestor).
 */
static int
cg_lay(const struct ct_run *r, uid_t cuid, gid_t cgid)
{
	static const char *const	 deleg[] = { "", "cgroup.procs",
	    "cgroup.threads", "cgroup.subtree_control", NULL };
	const struct ct_conf		*c = r->conf;
	char				 dir[SV_PATH], p[PATH_MAX];
	char				 mem[24], cpu[24], pids[24];
	int				 i;

	(void)snprintf(mem, sizeof(mem), "%lld", (long long)c->memory);
	(void)snprintf(cpu, sizeof(cpu), "%d %d", c->cpus * CT_CPU_PERIOD,
	    CT_CPU_PERIOD);
	(void)snprintf(pids, sizeof(pids), "%lld", (long long)c->pids);
	(void)snprintf(dir, sizeof(dir), "%s/%s", ct_at.cgroup, r->name);
	if ((mkdir(ct_at.cgroup, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(dir, 0755) != 0 && errno != EEXIST)) {
		warn("%s", dir);
		return (-1);
	}
	/* No swap past memory.max: a tmpfs's pages would go there. */
	if (cg_ctls(c) != 0 ||
	    cg_limit(dir, "memory.max", c->memory > 0 ? mem : NULL) != 0 ||
	    cg_limit(dir, "memory.swap.max", c->memory > 0 ? "0" : NULL) != 0 ||
	    cg_limit(dir, "cpu.max", c->cpus > 0 ? cpu : NULL) != 0 ||
	    cg_limit(dir, "pids.max", c->pids > 0 ? pids : NULL) != 0)
		return (-1);
	for (i = 0; deleg[i] != NULL; i++)
		if (own(dir, deleg[i], cuid, cgid) != 0)
			return (-1);
	(void)snprintf(p, sizeof(p), "%s/run", dir);
	if (mkdir(p, 0755) != 0 && errno != EEXIST) {
		warn("%s", p);
		return (-1);
	}
	(void)snprintf(mem, sizeof(mem), "%d", (int)getpid());
	(void)snprintf(p, sizeof(p), "%s/run/cgroup.procs", dir);
	return (put(p, mem));
}

/*
 * CT_RUN/<name>, the run's ids' alone.  One of other ids (a run from
 * before them, a name made again) is emptied first: nothing in it is
 * these ids' to write.  0, or -1 said.
 */
static int
rundir_lay(const char *name, uid_t cuid, gid_t cgid)
{
	struct stat	sb;
	char		dir[PATH_MAX];
	int		fd, rc;

	(void)snprintf(dir, sizeof(dir), "%s/%s", ct_at.run, name);
	if (lstat(dir, &sb) == 0 && sb.st_uid != cuid &&
	    remove_beneath(AT_FDCWD, dir) != 0) {
		warn("%s", dir);
		return (-1);
	}
	if ((mkdir(ct_at.run, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(dir, 0700) != 0 && errno != EEXIST)) {
		warn("%s", dir);
		return (-1);
	}
	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", dir);
		return (-1);
	}
	rc = fchown(fd, cuid, cgid) == 0 && fchmod(fd, 0700) == 0 ? 0 : -1;
	if (rc != 0)
		warn("%s", dir);
	(void)close(fd);
	return (rc);
}

/*
 * rel beneath dirfd as a mount's target: /proc/self/fd/N of rel opened
 * with dirfd its root (a link in it resolved there, never on the host)
 * into p; its fd, for the caller to close.  -1 said.
 */
static int
at_root(int dirfd, const char *rel, char *p, size_t n)
{
	struct open_how	how;
	int		fd;

	memset(&how, 0, sizeof(how));
	how.flags = O_PATH | O_CLOEXEC;
	how.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS;
	if ((fd = (int)syscall(SYS_openat2, dirfd, rel, &how,
	    sizeof(how))) < 0) {
		warn("%s in the root", rel);
		return (-1);
	}
	(void)snprintf(p, n, "/proc/self/fd/%d", fd);
	return (fd);
}

/*
 * A file system on name in dirfd, one part, made a directory when absent
 * (mkdirat follows no link; at_root resolves one in the root).  0, or -1
 * said.
 */
static int
mount_at(int dirfd, const char *name, const char *src, const char *type,
    unsigned long flags, const char *data)
{
	char	p[64];
	int	fd, rc;

	if (mkdirat(dirfd, name, 0755) != 0 && errno != EEXIST) {
		warn("%s in the root", name);
		return (-1);
	}
	if ((fd = at_root(dirfd, name, p, sizeof(p))) < 0)
		return (-1);
	if ((rc = mount(src, p, type, flags, data)) != 0)
		warn("%s on %s", type, name);
	(void)close(fd);
	return (rc);
}

/* A file system's root at name in dirfd, opened (O_PATH).  fd, or -1. */
static int
dir_at(int dirfd, const char *name)
{
	char	p[64];
	int	fd, d;

	if ((fd = at_root(dirfd, name, p, sizeof(p))) < 0)
		return (-1);
	if ((d = open(p, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		warn("%s in the root", name);
	(void)close(fd);
	return (d);
}

/*
 * A bind of srcfd's src (src "": srcfd itself) on rel beneath dirfd: the
 * source's tree cloned (open_tree), with ro read-only to its last
 * submount (mount_setattr, recursive), then moved on rel's own dentry,
 * no path walked again.  With file, a file made at rel first, its
 * directories already there.  0, or -1 said.
 */
static int
bind_at(int dirfd, const char *rel, int srcfd, const char *src, int file,
    int ro)
{
	struct mount_attr	ma;
	char			p[64];
	int			fd, t, rc = -1;

	if (file && (fd = openat(dirfd, rel, O_WRONLY | O_CREAT |
	    O_NOFOLLOW | O_CLOEXEC, 0644)) >= 0)
		(void)close(fd);
	if ((fd = at_root(dirfd, rel, p, sizeof(p))) < 0)
		return (-1);
	if ((t = open_tree(srcfd, src, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC |
	    AT_RECURSIVE | (src[0] == '\0' ? AT_EMPTY_PATH : 0))) < 0) {
		warn("%s: open_tree", rel);
		(void)close(fd);
		return (-1);
	}
	memset(&ma, 0, sizeof(ma));
	ma.attr_set = MOUNT_ATTR_RDONLY;
	if (ro && mount_setattr(t, "", AT_EMPTY_PATH | AT_RECURSIVE, &ma,
	    sizeof(ma)) != 0)
		warn("%s: read-only", rel);
	else if (move_mount(t, "", fd, "", MOVE_MOUNT_F_EMPTY_PATH |
	    MOVE_MOUNT_T_EMPTY_PATH) != 0)
		warn("%s: move_mount", rel);
	else
		rc = 0;
	(void)close(t);
	(void)close(fd);
	return (rc);
}

/*
 * The console: a pty of dev's devpts (dev/pts/ptmx), its slave bound on
 * dev/console.  0, *master (non-blocking) and *slave, or -1 said.
 */
static int
console_lay(int dev, int *master, int *slave)
{
	char	ptmx[32];

	(void)snprintf(ptmx, sizeof(ptmx), "%s/ptmx", ct_dev_made[CT_DEV_PTS]);
	if ((*master = openat(dev, ptmx, O_RDWR | O_NOCTTY | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		warn("dev/%s in the root", ptmx);
		return (-1);
	}
	if (unlockpt(*master) != 0 || (*slave = ioctl(*master, TIOCGPTPEER,
	    O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) {
		warn("the console's pty");
		(void)close(*master);
		return (-1);
	}
	if (bind_at(dev, ct_dev_made[CT_DEV_CONSOLE], *slave, "", 1, 0) !=
	    0) {
		(void)close(*slave);
		(void)close(*master);
		return (-1);
	}
	return (0);
}

/*
 * /dev: a tmpfs of its own, the host's harmless nodes bound in (no
 * mknod in a user namespace), a devpts of its own, a shm, an mqueue,
 * and the console: a pty of that devpts, its slave bound on dev/console
 * (a mount of this namespace's: one of the run's would be refused), its
 * master and slave into *master and *slave.  Each made in the tmpfs,
 * ours alone.
 */
static int
dev_lay(int rootfd, int *master, int *slave)
{
	char	src[32];
	int	i, dev, rc = -1;

	if (mount_at(rootfd, "dev", "tmpfs", "tmpfs", MS_NOSUID | MS_NOEXEC,
	    "mode=0755,size=64k") != 0 || (dev = dir_at(rootfd, "dev")) < 0)
		return (-1);
	for (i = 0; ct_dev_nodes[i] != NULL; i++) {
		(void)snprintf(src, sizeof(src), "/dev/%s", ct_dev_nodes[i]);
		if (bind_at(dev, ct_dev_nodes[i], AT_FDCWD, src, 1, 0) != 0)
			goto out;
	}
	if (mount_at(dev, ct_dev_made[CT_DEV_PTS], "devpts", "devpts",
	    MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666,mode=0620,gid=5")
	    != 0 || console_lay(dev, master, slave) != 0 ||
	    mount_at(dev, ct_dev_made[CT_DEV_SHM], "tmpfs", "tmpfs", MS_NOSUID |
	    MS_NODEV, "mode=1777,size=" CT_SHM_SIZE) != 0 ||
	    mount_at(dev, ct_dev_made[CT_DEV_MQUEUE], "mqueue", "mqueue",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		goto out;
	for (i = 0; ct_dev_links[i][0] != NULL; i++)
		if (symlinkat(ct_dev_links[i][0], dev, ct_dev_links[i][1]) !=
		    0) {
			warn("dev/%s in the root", ct_dev_links[i][1]);
			goto out;
		}
	rc = 0;
out:
	(void)close(dev);
	return (rc);
}

/* /run: a tmpfs, runit's directory in it. */
static int
run_lay(int rootfd)
{
	int	run, rc;

	if (mount_at(rootfd, "run", "tmpfs", "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=0755,size=" CT_RUN_SIZE) != 0 ||
	    (run = dir_at(rootfd, "run")) < 0)
		return (-1);
	if ((rc = mkdirat(run, "runit", 0755)) != 0)
		warn("run/runit in the root");
	(void)close(run);
	return (rc);
}

/*
 * A YAML bind: its host path opened in pid 1's mount namespace (a
 * mount of the run's own namespace cannot be cloned in this one), no
 * link followed, then bound on its path in the root.  The host path must
 * be the range's to reach.  0, or -1 said.
 */
static int
bind_host(int rootfd, const struct ct_bind *b)
{
	struct open_how	how;
	struct stat	sb;
	char		dir[PATH_MAX], *e;
	int		fd, rc = -1;

	memset(&how, 0, sizeof(how));
	how.flags = O_PATH | O_CLOEXEC;
	how.resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
	if ((fd = (int)syscall(SYS_openat2, AT_FDCWD, b->host, &how,
	    sizeof(how))) < 0) {
		warn("%s", b->host);
		return (-1);
	}
	/*
	 * Under /dev, the root's own tmpfs (dev_lay): a host character
	 * device alone, its directories and file made there first.
	 */
	if (b->dev) {
		(void)strlcpy(dir, b->path + 1, sizeof(dir));
		if ((e = strrchr(dir, '/')) != NULL)
			*e = '\0';
		if (fstat(fd, &sb) != 0 || !S_ISCHR(sb.st_mode))
			warnx("%s: not a character device, as a bind under "
			    "/dev takes", b->host);
		else if (mkdir_beneath(rootfd, dir, 0755) != 0)
			warn("%s in the root", dir);
		else
			rc = bind_at(rootfd, b->path + 1, fd, "", 1, b->ro);
	} else
		rc = bind_at(rootfd, b->path + 1, fd, "", 0, b->ro);
	(void)close(fd);
	return (rc);
}

/*
 * A resolver file of the host's bound read-only over the root's, the
 * root's own file never written for it: -P's run, the host's own
 * (/etc/resolv.conf); lan0: dhcp's, its keeper's (CT_LEASE_RESOLV in the
 * wrapper).  0, or -1 said.
 */
/*
 * The resolver file src opened (O_PATH) for resolv_bind: the host's own
 * followed (systemd-resolved's is a link); the keeper's, root's, a plain
 * file or nothing.  Its fd, or -1 said.
 */
static int
resolv_open(const char *src, int follow)
{
	struct stat	sb;
	int		fd;

	if ((fd = open(src, O_PATH | (follow ? 0 : O_NOFOLLOW) |
	    O_CLOEXEC)) < 0 || (!follow && (fstat(fd, &sb) != 0 ||
	    !S_ISREG(sb.st_mode)))) {
		warn("%s", src);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* fd, resolv_open's, bound over the root's resolver: 0, or -1 said. */
static int
resolv_bind(int rootfd, int fd)
{
	return (bind_at(rootfd, "etc/resolv.conf", fd, "", 1, 1));
}

int
ct_net_mine(const struct stat *its)
{
	struct stat	mine;

	if (stat("/proc/self/ns/net", &mine) != 0)
		return (-1);
	return (mine.st_dev == its->st_dev && mine.st_ino == its->st_ino);
}

/*
 * A user's seed, its directory seed (their ct/<name>.seed, 0555, its
 * files 0444), copied into the root's CT_SEED as root's create lays
 * its own: the directory 0700, each file new and 0400, the container's
 * root's, read by rc.local; no link followed, CT_SEED_MAX bytes a file.
 * 0, or -1 said.
 */
#define CT_SEED_MAX	65536
static int
seed_copy(int rootfd, int seed)
{
	struct dirent	*d;
	DIR		*dp;
	char		*b;
	ssize_t		 n;
	int		 dfd, s, fd, rc = -1;

	if ((mkdir_beneath(rootfd, CT_SEED, 0700) != 0 && errno != EEXIST) ||
	    (dfd = openat_beneath(rootfd, CT_SEED, O_RDONLY | O_DIRECTORY,
	    0, 0)) < 0) {
		warn(CT_SEED);
		return (-1);
	}
	if ((b = malloc(CT_SEED_MAX + 1)) == NULL || (s = openat(seed, ".",
	    O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    (dp = fdopendir(s)) == NULL) {
		warn("the seed");
		free(b);
		(void)close(dfd);
		return (-1);
	}
	while ((d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		if ((fd = openat(seed, d->d_name, O_RDONLY | O_NOFOLLOW |
		    O_NONBLOCK | O_CLOEXEC)) < 0)
			goto out;
		n = read(fd, b, CT_SEED_MAX + 1);
		(void)close(fd);
		if (n < 0 || n > CT_SEED_MAX)
			goto out;
		(void)unlinkat(dfd, d->d_name, 0);
		if (fill_file_at(dfd, d->d_name, b, (size_t)n, 0400) != 0)
			goto out;
	}
	if (fchmod(dfd, 0700) == 0)
		rc = 0;
out:
	if (rc != 0)
		warn("the seed: %s", d != NULL ? d->d_name : CT_SEED);
	explicit_bzero(b, CT_SEED_MAX + 1);
	free(b);
	(void)closedir(dp);
	(void)close(dfd);
	return (rc);
}

/*
 * The root's mounts, in pid 1's mount namespace: the root itself (temp:
 * an overlay on it, its writes in a tmpfs on CT_RUN, which only this
 * namespace sees), /proc of its pid namespace, /sys with its own net
 * namespace (read-only; none on the host's), /dev, /run, the binds,
 * a user's seed (seed, not -1) copied into CT_SEED, lan0: dhcp's
 * resolver (resolv, -1: root's, opened here) bound; then pivot_root.
 * 0, or -1 said.
 */
static int
root_lay(const struct ct_run *r, int seed, int resolv, int *master,
    int *slave)
{
	const struct ct_conf	*c = r->conf;
	char			 root[PATH_MAX], o[3 * PATH_MAX], size[48];
	char			 lp[PATH_MAX];
	size_t			 i;
	int			 rootfd, fd, rc;

	ct_root_path(root, sizeof(root), r->name);
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		warn("/: private");
		return (-1);
	}
	if (r->temp) {
		(void)snprintf(o, sizeof(o), "lowerdir=%s,upperdir=" CT_RUN
		    "/u,workdir=" CT_RUN "/w,userxattr", root);
		if (c->memory > 0)
			(void)snprintf(size, sizeof(size), "mode=0700,size=%lld",
			    (long long)c->memory);
		else
			(void)strlcpy(size, "mode=0700,size=" CT_TEMP_SIZE,
			    sizeof(size));
		if (mount("tmpfs", CT_RUN, "tmpfs", MS_NOSUID | MS_NODEV,
		    size) != 0 || mkdir(CT_RUN "/u", 0755) != 0 ||
		    mkdir(CT_RUN "/w", 0700) != 0 || mount("overlay", root,
		    "overlay", 0, o) != 0) {
			warn("%s: temp's overlay", root);
			return (-1);
		}
	} else if (mount(root, root, NULL, MS_BIND | MS_REC, NULL) != 0) {
		warn("%s", root);
		return (-1);
	}
	if ((rootfd = open(root, O_PATH | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", root);
		return (-1);
	}
	if (mount_at(rootfd, "proc", "proc", "proc", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL) != 0 || (c->net != CT_NET_HOST &&
	    mount_at(rootfd, "sys", "sysfs", "sysfs", MS_RDONLY | MS_NOSUID |
	    MS_NODEV | MS_NOEXEC, NULL) != 0) ||
	    dev_lay(rootfd, master, slave) != 0 ||
	    run_lay(rootfd) != 0)
		goto fail;
	if (seed >= 0 && seed_copy(rootfd, seed) != 0)
		goto fail;
	for (i = 0; i < c->nbind; i++)
		if (bind_host(rootfd, &c->bind[i]) != 0)
			goto fail;
	fd = resolv;
	if (r->pkgnet)
		fd = resolv_open("/etc/resolv.conf", 1);
	else if (c->lan.dhcp && fd < 0) {
		(void)snprintf(lp, sizeof(lp), "%s/%s/" CT_LEASE_RESOLV,
		    ct_at.dir, r->name);
		fd = resolv_open(lp, 0);
	}
	rc = (r->pkgnet || c->lan.dhcp) && (fd < 0 ||
	    resolv_bind(rootfd, fd) != 0);
	if (fd >= 0 && fd != resolv)
		(void)close(fd);
	if (rc)
		goto fail;
	if (fchdir(rootfd) != 0 || syscall(SYS_pivot_root, ".", ".") != 0 ||
	    umount2(".", MNT_DETACH) != 0 || chdir("/") != 0) {
		warn("pivot_root");
		goto fail;
	}
	(void)close(rootfd);
	return (0);
fail:
	(void)close(rootfd);
	return (-1);
}

/*
 * A runsvdir's services down, runit's stage 3: runsvdir gone first (it
 * would start a runsv again), then each runsv told d, the service down,
 * and x, its own end once it is.  dir: runsvdir's, its first word not an
 * option.
 */
static void
runsv_down(char *const init[], pid_t pid)
{
	struct dirent	*d;
	DIR		*dp;
	const char	*dir = NULL;
	char		 p[PATH_MAX];
	int		 i, fd;

	for (i = 1; init[i] != NULL; i++)
		if (init[i][0] != '-') {
			dir = init[i];
			break;
		}
	(void)kill(pid, SIGTERM);
	if (dir == NULL || (dp = opendir(dir)) == NULL)
		return;
	while ((d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s/supervise/control", dir,
		    d->d_name);
		if ((fd = open(p, O_WRONLY | O_NONBLOCK | O_NOFOLLOW |
		    O_CLOEXEC)) < 0)
			continue;
		(void)write(fd, "dx", 2);
		(void)close(fd);
	}
	(void)closedir(dp);
}

/* Is init runit's runsvdir?  1 or 0. */
static int
init_runsvdir(char *const init[])
{
	const char	*b = strrchr(init[0], '/');

	return (strcmp(b != NULL ? b + 1 : init[0], "runsvdir") == 0);
}

/* init's stop: runit's own for a runsvdir, else TERM. */
static void
init_stop(char *const init[], pid_t pid)
{
	if (init_runsvdir(init))
		runsv_down(init, pid);
	else
		(void)kill(pid, SIGTERM);
}

/*
 * Void's stage 2 before a runsvdir: /etc/rc.local, its seed CT_SEED
 * (ct_image.c's, the image's rc.local reads it), then runsvdir in its
 * place, the same pid.
 */
static char	ct_stage2[] =
    "[ -x /etc/rc.local ] && SWMSEED_DIR=/" CT_SEED " /etc/rc.local\n"
    "exec \"$@\"\n";

/*
 * pid 1: init started, then each child reaped till none is left.  The
 * stop (a byte on stop, or its end: the run gone) stops init; init's
 * end before a stop ends the rest (KILL).  Its exit: 0 after a stop,
 * else init's.
 */
static void __attribute__((noreturn))
pid1_reap(char *const init[], pid_t ipid, int stop, int sfd)
{
	struct signalfd_siginfo	si;
	struct pollfd		pfd[2];
	pid_t			p;
	char			b;
	int			st, stopping = 0, rc = 1;

	pfd[0].fd = stop;
	pfd[0].events = POLLIN;
	pfd[1].fd = sfd;
	pfd[1].events = POLLIN;
	for (;;) {
		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			(void)kill(-1, SIGKILL);
			_exit(1);
		}
		if (pfd[0].revents != 0) {
			if (read(stop, &b, 1) != 1)
				(void)kill(-1, SIGKILL);
			else if (!stopping && ipid > 0)
				init_stop(init, ipid);
			stopping = 1;
			pfd[0].fd = -1;
		}
		if (pfd[1].revents == 0)
			continue;
		(void)read(sfd, &si, sizeof(si));
		while ((p = waitpid(-1, &st, WNOHANG)) > 0)
			if (p == ipid) {
				ipid = 0;
				rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 +
				    WTERMSIG(st);
				if (!stopping)
					(void)kill(-1, SIGKILL);
			}
		if (p < 0 && errno == ECHILD)
			_exit(stopping ? 0 : rc);
	}
}

/* The ends pid 1 holds: run's, theirs closed in it. */
struct pid1_fds {
	int	sync;		/* read: the maps written */
	int	stop;		/* read: the stop, or its end */
	int	ready;		/* a socket, CLOEXEC: READY_FORKED, READY_FAILED */
	int	master;		/* the console's pty, pid 1's own (dev_lay) */
	int	slave;
};

/*
 * What run reads on ready till its end: pid 1's READY_FORKED once init
 * is forked, the console's master with it; init's READY_FAILED when its
 * exec fails.  The end alone, after READY_FORKED, is the exec: ready is
 * CLOEXEC in init.
 */
#define READY_FORKED	'f'
#define READY_FAILED	'x'

/* READY_FORKED on ready, the console's master with it (SCM_RIGHTS). */
static void
ready_send(int ready, int master)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}		 c;
	struct msghdr	 m;
	struct iovec	 iov;
	char		 b = READY_FORKED;

	memset(&m, 0, sizeof(m));
	memset(&c, 0, sizeof(c));
	iov.iov_base = &b;
	iov.iov_len = 1;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = c.b;
	m.msg_controllen = sizeof(c.b);
	c.h.cmsg_level = SOL_SOCKET;
	c.h.cmsg_type = SCM_RIGHTS;
	c.h.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&c.h), &master, sizeof(int));
	if (sendmsg(ready, &m, MSG_NOSIGNAL) != 1)
		warn("ready");
}

/*
 * The one environment of a container's commands, init's and ct exec's:
 * PATH, HOME, and TERM (term, or "linux"), in e, its words' array back.
 */
struct ct_env {
	char	 path[sizeof("PATH=" CT_PATH)];
	char	 home[sizeof("HOME=/root")];
	char	 term[64];
	char	*v[4];
};

static char **
ct_env(struct ct_env *e, const char *term)
{
	(void)strlcpy(e->path, "PATH=" CT_PATH, sizeof(e->path));
	(void)strlcpy(e->home, "HOME=/root", sizeof(e->home));
	(void)snprintf(e->term, sizeof(e->term), "TERM=%s",
	    term != NULL && strlen(term) < sizeof(e->term) - 5 ? term :
	    "linux");
	e->v[0] = e->path;
	e->v[1] = e->home;
	e->v[2] = e->term;
	e->v[3] = NULL;
	return (e->v);
}

/*
 * Out of every program's bounding set, before its exec, every
 * container's: CAP_NET_ADMIN (the namespace's links, addresses, routes,
 * qdiscs and filter) and CAP_NET_RAW (raw and packet sockets).  ping goes
 * by ping_group_range instead (net_lay); pid 1 set the NICs before
 * (eth_lay).  0, or -1 said.
 */
static int
caps_drop(void)
{
	if (prctl(PR_CAPBSET_DROP, CAP_NET_ADMIN, 0, 0, 0) != 0 ||
	    prctl(PR_CAPBSET_DROP, CAP_NET_RAW, 0, 0, 0) != 0) {
		warn("PR_CAPBSET_DROP");
		return (-1);
	}
	return (0);
}

/*
 * pid 1's own CAP_NET_ADMIN and CAP_NET_RAW gone, after it set the NICs
 * (net_lay): out of its effective, permitted, inheritable and ambient
 * sets and its bounding set, so no process of the container's that
 * reaches pid 1 finds them.  0, or -1 said.
 */
static int
caps_net_off(void)
{
	struct __user_cap_header_struct	h = {
	    _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct	d[2];
	const uint32_t			net = (1U << CAP_NET_ADMIN) |
	    (1U << CAP_NET_RAW);

	if (syscall(SYS_capget, &h, d) != 0) {
		warn("capget");
		return (-1);
	}
	d[0].effective &= ~net;
	d[0].permitted &= ~net;
	d[0].inheritable &= ~net;
	if (syscall(SYS_capset, &h, d) != 0 ||
	    prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, CAP_NET_ADMIN, 0, 0) !=
	    0 || prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, CAP_NET_RAW, 0,
	    0) != 0) {
		warn("capset");
		return (-1);
	}
	return (caps_drop());
}

/*
 * NIC i (eth<i>, the mover's name) its address, addr/bits, and a
 * default route via gw at metric, over the AF_INET socket s (addr 0:
 * up alone, lan0: dhcp's, its keeper leasing one); IPv6 as
 * v6: on with the router's advertisements taken (lan0's: its link's,
 * mDNS and HomeKit), or off (VMNAT_BR's: IPv4 alone, as its pins).  0,
 * or -1 said.
 */
static int
eth_lay(int s, int i, uint32_t addr, int bits, uint32_t gw, int metric,
    int v6)
{
	char	eth[IFNAMSIZ];
	int	no6;

	(void)snprintf(eth, sizeof(eth), "eth%d", i);
	/* A missing leaf is no failure on a kernel with no IPv6 alone. */
	if ((no6 = net_ip6()) == -1)
		return (-1);
	no6 = !no6;
	if (net_if_sysctl("ipv6", eth, "disable_ipv6", v6 ? "0\n" : "1\n",
	    no6) != 0 || (v6 && (net_if_sysctl("ipv6", eth, "accept_ra",
	    "1\n", no6) != 0 || net_if_sysctl("ipv6", eth, "autoconf", "1\n",
	    no6) != 0)) || (addr == 0 ? net_if_up(s, eth) : net_if_addr_up(s,
	    eth, addr, ~0U << (32 - bits))) != 0 ||
	    (addr != 0 && net_route_default(s, eth, gw, metric) != 0)) {
		warn("%s", eth);
		return (-1);
	}
	return (0);
}

/*
 * The NICs, the YAML's words (eth_lay): lan0's eth0 its address and the
 * default route; VMNAT_BR's its address and a route via its gateway,
 * after lan0's (CT_NAT_METRIC), as a VM's seed has it.  0, or -1.
 */
#define CT_NAT_METRIC	2000
static int
nics_addr(const struct ct_conf *c)
{
	size_t	i;
	int	s, rc = 0;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0) {
		warn("socket");
		return (-1);
	}
	for (i = 0; rc == 0 && i < c->nnic; i++)
		if (strcmp(c->nic[i].br, "lan0") == 0)
			rc = eth_lay(s, (int)i, c->lan.addr, c->lan.bits,
			    c->lan.gw, 0, 1);
		else
			rc = eth_lay(s, (int)i, c->nat, VMNAT_BITS, VMNAT_GW,
			    CT_NAT_METRIC, 0);
	(void)close(s);
	return (rc);
}

/*
 * A container's own net namespace (all but net: host), pid 1's while it
 * holds CAP_NET_ADMIN, before init, which never does: lo up, ICMP echo
 * sockets open to all its groups, so ping needs no CAP_NET_RAW, and its
 * NICs (nics_addr).  0, or -1 said.
 */
static int
net_lay(const struct ct_conf *c)
{
	struct ifreq	ifr;
	int		s, rc = -1;

	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0) {
		warn("socket");
		return (-1);
	}
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, "lo", sizeof(ifr.ifr_name));
	if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0)
		warn("lo");
	else {
		ifr.ifr_flags |= IFF_UP;
		if (ioctl(s, SIOCSIFFLAGS, &ifr) != 0)
			warn("lo: up");
		else
			rc = 0;
	}
	(void)close(s);
	if (rc == 0)
		rc = put("/proc/sys/net/ipv4/ping_group_range", CT_PING_GROUPS);
	return (rc == 0 && c->net == CT_NET_BRIDGE ? nics_addr(c) : rc);
}

/*
 * pid 1 made the container's root: its ids, its cgroup namespace rooted
 * at <name>/ct, where the clone put it, its hostname, its mounts and
 * console (f->master, f->slave), its net (net_lay), its own network
 * caps gone (caps_net_off), the filter on.  0, or -1 said.
 */
/*
 * This process the container's root, in its user namespace, and not
 * dumpable till its exec: no process of the container's ptraces it, nor
 * reads its fds or memory.  The prctl after the ids: their change sets
 * dumpable to fs.suid_dumpable, which may be 1.  0, or -1 said.
 */
static int
root_be(void)
{
	if (setgroups(0, NULL) != 0 || setresgid(0, 0, 0) != 0 ||
	    setresuid(0, 0, 0) != 0 || prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) !=
	    0) {
		warn("the container's root");
		return (-1);
	}
	return (0);
}

static int
pid1_lay(const struct ct_run *r, struct pid1_fds *f)
{
	char	b, p[PATH_MAX];
	int	rc, seed = -1, resolv = -1;

	if (read(f->sync, &b, 1) != 1)
		return (-1);
	(void)close(f->sync);
	/*
	 * A user's lan0: dhcp resolver, vmnat's in their run's directory
	 * (0700): opened while pid 1 is the user still, as the seed is.
	 */
	if (ct_at.user != NULL && !r->pkgnet && r->conf->lan.dhcp) {
		(void)snprintf(p, sizeof(p), "%s/%s/" CT_LEASE_RESOLV,
		    ct_at.run, r->name);
		if ((resolv = resolv_open(p, 0)) < 0)
			return (-1);
	}
	/*
	 * A user's seed, in their ct/ (0700): opened while pid 1 is the user
	 * still; copied by root_lay, its root, through this fd.
	 */
	if (ct_at.user != NULL) {
		(void)snprintf(p, sizeof(p), "%s/%s.seed", ct_at.dir, r->name);
		if ((seed = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0) {
			warn("%s", p);
			return (-1);
		}
	}
	if (root_be() != 0) {
		if (seed >= 0)
			(void)close(seed);
		if (resolv >= 0)
			(void)close(resolv);
		return (-1);
	}
	if (syscall(SYS_unshare, CLONE_NEWCGROUP) != 0) {
		warn("unshare");
		return (-1);
	}
	if (sethostname(r->name, strlen(r->name)) != 0) {
		warn("sethostname");
		return (-1);
	}
	rc = root_lay(r, seed, resolv, &f->master, &f->slave);
	if (seed >= 0)
		(void)close(seed);
	if (resolv >= 0)
		(void)close(resolv);
	if (rc != 0 ||
	    (r->conf->net != CT_NET_HOST && net_lay(r->conf) != 0) ||
	    caps_net_off() != 0)
		return (-1);
	return ((r->conf->net == CT_NET_HOST && ct_scope() != 0) ||
	    ct_filter() != 0 ? -1 : 0);
}

/*
 * init, pid 1's child: a session of its own, the console its terminal
 * (a runsvdir's, its stdio alone: in a user namespace no getty can take
 * a terminal another session holds, so CT_CONSOLE_SV's takes it free),
 * ready kept to its exec (fd 3, CLOEXEC), the network caps gone.  On a
 * failed exec, READY_FAILED on ready.
 */
static void __attribute__((noreturn))
init_exec(const struct ct_run *r, const struct pid1_fds *f)
{
	struct ct_env	e;
	sigset_t	set;
	static char	sh[] = "/bin/sh", c[] = "-c", zero[] = "sh";
	char		*av[CT_ARGS_MAX + 5];
	const int	rfd = STDERR_FILENO + 1, lfd = rfd + 1;
	int		log, saved, i, k = 0;

	(void)sigemptyset(&set);
	(void)sigprocmask(SIG_SETMASK, &set, NULL);
	/*
	 * The run's log kept to the exec, at lfd, so a failed exec is said
	 * there: first where no end pid 1 hands over can be.
	 */
	if ((log = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, CT_LOG_FD)) < 0 ||
	    setsid() < 0 || (!init_runsvdir(r->conf->init) &&
	    ioctl(f->slave, TIOCSCTTY, 0) != 0) ||
	    dup2(f->slave, STDIN_FILENO) < 0 ||
	    dup2(f->slave, STDOUT_FILENO) < 0 ||
	    dup2(f->slave, STDERR_FILENO) < 0 ||
	    (f->ready != rfd && dup3(f->ready, rfd, O_CLOEXEC) < 0) ||
	    dup3(log, lfd, O_CLOEXEC) < 0)
		_exit(126);
	closefrom(lfd + 1);
	(void)umask(022);
	if (init_runsvdir(r->conf->init)) {
		av[k++] = sh;
		av[k++] = c;
		av[k++] = ct_stage2;
		av[k++] = zero;
	}
	for (i = 0; r->conf->init[i] != NULL; i++)
		av[k++] = r->conf->init[i];
	av[k] = NULL;
	if (caps_drop() == 0)
		execve(av[0], av, ct_env(&e, NULL));
	saved = errno;
	(void)dup2(lfd, STDERR_FILENO);
	errno = saved;
	warn("%s", r->conf->init[0]);
	(void)write(rfd, (char []){ READY_FAILED }, 1);
	_exit(127);
}

/* pid 1: a child of run's clone, in the namespaces. */
static void __attribute__((noreturn))
pid1(const struct ct_run *r, struct pid1_fds *f)
{
	sigset_t	set;
	pid_t		ipid;
	int		sfd;

	if (pid1_lay(r, f) != 0)
		_exit(1);
	/* run's mask is no pid 1's: SIGCHLD alone held, for its signalfd. */
	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGCHLD);
	if (sigprocmask(SIG_SETMASK, &set, NULL) != 0 ||
	    (sfd = signalfd(-1, &set, SFD_CLOEXEC)) < 0) {
		warn("signalfd");
		_exit(1);
	}
	if ((ipid = fork()) < 0) {
		warn("fork");
		_exit(1);
	}
	if (ipid == 0)
		init_exec(r, f);
	(void)close(f->slave);
	ready_send(f->ready, f->master);
	(void)close(f->master);
	(void)close(f->ready);
	pid1_reap(r->conf->init, ipid, f->stop, sfd);
}

/*
 * newuidmap or newgidmap, a user's run's pid's map: 0 the range's first,
 * id.  Root's run's, the mover's (pid1_maps).
 */
static int
id_map(const char *tool, pid_t pid, unsigned long id)
{
	char		 p[16], s[24], n[24];
	const char	*argv[] = { tool, p, "0", s, n, NULL };

	(void)snprintf(p, sizeof(p), "%d", (int)pid);
	(void)snprintf(s, sizeof(s), "%lu", id);
	(void)snprintf(n, sizeof(n), "%lu", CT_RANGE_IDS);
	return (run_tool(tool, argv, NULL));
}

/*
 * The console's socket, CT_RUN/<name>/console, listening, the run's
 * alone (its directory 0700).  fd, or -1 said.
 */
static int
con_listen(const char *name)
{
	struct sockaddr_un	sun;
	int			fd;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if ((size_t)snprintf(sun.sun_path, sizeof(sun.sun_path),
	    "%s/%.*s/console", ct_at.run, VM_NAME_MAX, name) >=
	    sizeof(sun.sun_path)) {
		warnx("%s/%s/console: too long", ct_at.run, name);
		return (-1);
	}
	(void)unlink(sun.sun_path);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    0)) < 0 || bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    listen(fd, 1) != 0) {
		warn("%s", sun.sun_path);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* CT_RUN/<name>/pid: pid 1's, as the host numbers it.  0, or -1 said. */
static int
pid_put(const char *name, pid_t pid)
{
	char	p[PATH_MAX], b[16];
	int	fd, n, rc;

	(void)snprintf(p, sizeof(p), "%s/%s/pid", ct_at.run, name);
	(void)unlink(p);
	n = snprintf(b, sizeof(b), "%d\n", (int)pid);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) < 0) {
		warn("%s", p);
		return (-1);
	}
	rc = write(fd, b, (size_t)n) == n ? 0 : -1;
	if (close(fd) != 0 || rc != 0) {
		warn("%s", p);
		return (-1);
	}
	return (0);
}

/*
 * <name>/ct, the run's, the container's cgroup, emptied of a crashed
 * run's leftovers: open (O_PATH), for CLONE_INTO_CGROUP.  fd, or -1.
 */
static int
cg_ct(const char *name)
{
	char	dir[SV_PATH], p[PATH_MAX];
	int	fd;

	(void)snprintf(dir, sizeof(dir), "%s/%s/ct", ct_at.cgroup, name);
	if (mkdir(dir, 0755) != 0) {
		if (errno != EEXIST) {
			warn("%s", dir);
			return (-1);
		}
		(void)snprintf(p, sizeof(p), "%s/cgroup.kill", dir);
		(void)put(p, "1");
	}
	if ((fd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		warn("%s", dir);
	return (fd);
}

/* The console's relay: the pty's master and one client, bytes alone. */
struct con {
	int	master;
	int	lfd;
	int	client;
	char	out[CT_CON_BUF];	/* to the client */
	size_t	nout;
};

/* What pty's master says: to the client, or dropped with none. */
static void
con_master(struct con *k)
{
	char	b[CT_CON_BUF];
	ssize_t	r;
	size_t	n;

	if ((r = read(k->master, b, sizeof(b))) <= 0)
		return;
	if (k->client < 0)
		return;
	n = (size_t)r < sizeof(k->out) - k->nout ? (size_t)r :
	    sizeof(k->out) - k->nout;
	memcpy(k->out + k->nout, b, n);
	k->nout += n;
}

static void
con_client_close(struct con *k)
{
	(void)close(k->client);
	k->client = -1;
	k->nout = 0;
}

/* The client's bytes to the master, what it does not take dropped. */
static void
con_client(struct con *k, short rev)
{
	char	b[CT_CON_BUF];
	ssize_t	r, w;

	if (rev & POLLIN) {
		if ((r = read(k->client, b, sizeof(b))) == 0 ||
		    (r < 0 && errno != EINTR && errno != EAGAIN)) {
			con_client_close(k);
			return;
		}
		if (r > 0)
			(void)write(k->master, b, (size_t)r);
	}
	if ((rev & POLLOUT) && k->nout > 0) {
		if ((w = write(k->client, k->out, k->nout)) < 0) {
			if (errno != EINTR && errno != EAGAIN)
				con_client_close(k);
			return;
		}
		memmove(k->out, k->out + w, k->nout - (size_t)w);
		k->nout -= (size_t)w;
	}
	if (rev & (POLLHUP | POLLERR | POLLNVAL))
		con_client_close(k);
}

/* A new client: the one there, none: a second is closed at once. */
static void
con_accept(struct con *k)
{
	int	fd;

	if ((fd = accept4(k->lfd, NULL, NULL, SOCK_CLOEXEC |
	    SOCK_NONBLOCK)) < 0)
		return;
	if (k->client >= 0) {
		(void)close(fd);
		return;
	}
	k->client = fd;
}

/* The console's three fds to poll: the master, the socket, its client. */
static void
con_pollfds(const struct con *k, struct pollfd pfd[3])
{
	pfd[0].fd = k->master;
	pfd[0].events = POLLIN;
	pfd[1].fd = k->lfd;
	pfd[1].events = POLLIN;
	pfd[2].fd = k->client;
	pfd[2].events = POLLIN | (k->nout > 0 ? POLLOUT : 0);
}

/* What poll said of them, served. */
static void
con_serve(struct con *k, const struct pollfd pfd[3])
{
	if (pfd[0].revents & POLLIN)
		con_master(k);
	if (pfd[1].revents & POLLIN)
		con_accept(k);
	if (pfd[2].fd >= 0 && pfd[2].revents != 0)
		con_client(k, pfd[2].revents);
}

/* run's loop's state: its container, its stop, its deadline. */
struct run_st {
	const char	*name;
	pid_t		 p1;
	int		 stop;		/* the stop's end; -1 once sent */
	long long	 due;		/* the next deadline, ms; -1 none */
	int		 killed;	/* cgroup.kills written */
};

/*
 * The mark of a stop that needed cgroup.kill: CT_RUN/<name>/killed, the
 * run's (ct list -v), made at the kill, gone at a clean stop.
 */
static void
run_killed(const char *name, int on)
{
	char	p[PATH_MAX];

	ct_killed_path(name, p, sizeof(p));
	sv_killed_mark(p, on);
}

/* runsv's TERM (or INT, HUP): the stop's byte to pid 1, its deadline. */
static void
run_stop(struct run_st *u)
{
	if (u->stop < 0)
		return;
	printf("%s: stop\n", u->name);
	(void)fflush(stdout);
	(void)write(u->stop, "", 1);
	(void)close(u->stop);
	u->stop = -1;
	u->due = sv_now_ms() + CT_STOP_WAIT_S * 1000L;
}

/* The deadline passed: cgroup.kill, once more CT_KILL_WAIT_S on. */
static void
run_kill(struct run_st *u)
{
	char	p[PATH_MAX];

	printf("%s: still up %d s on, cgroup.kill\n", u->name,
	    CT_STOP_WAIT_S);
	(void)fflush(stdout);
	(void)snprintf(p, sizeof(p), "%s/%s/ct/cgroup.kill", ct_at.cgroup,
	    u->name);
	(void)put(p, "1");
	run_killed(u->name, 1);
	u->due = u->killed++ ? -1 : sv_now_ms() + CT_KILL_WAIT_S * 1000L;
}

/*
 * lan0's lease word, CT_RUN/<name>/CT_LEASE (the run's directory;
 * the keeper's and the run's, both the run's ids): w, or
 * none with w NULL.  ct list -v's.
 */
static void
lease_put(const char *name, const char *w)
{
	char	p[PATH_MAX];
	size_t	n;
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/%s/" CT_LEASE, ct_at.run, name);
	if (w == NULL) {
		if (unlink(p) != 0 && errno != ENOENT)
			warn("%s", p);
		return;
	}
	n = strlen(w);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_NONBLOCK | O_CLOEXEC, 0644)) < 0 ||
	    write(fd, w, n) != (ssize_t)n)
		warn("%s", p);
	if (fd >= 0)
		(void)close(fd);
}

/*
 * run's loop, its ids': the console served, runsv's TERM (or INT,
 * HUP) the stop, lan0: dhcp's keeper (keeper, 0: none) reaped and said
 * if it ends first, pid 1's end the run's.  Its exit: pid 1's.
 */
static int
run_loop(const char *name, pid_t p1, pid_t keeper, int stop, struct con *k)
{
	struct signalfd_siginfo	si;
	struct pollfd		pfd[4];
	struct run_st		u = { name, p1, stop, -1, 0 };
	sigset_t		set;
	int			sfd, st, t;

	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGCHLD);
	(void)sigaddset(&set, SIGTERM);
	(void)sigaddset(&set, SIGINT);
	(void)sigaddset(&set, SIGHUP);
	if ((sfd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC)) < 0) {
		warn("signalfd");
		(void)kill(p1, SIGKILL);
		return (1);
	}
	for (;;) {
		con_pollfds(k, pfd + 1);
		pfd[0].fd = sfd;
		pfd[0].events = POLLIN;
		t = -1;
		if (u.due >= 0)
			t = u.due > sv_now_ms() ? (int)(u.due - sv_now_ms()) : 0;
		/* A poll a signal broke: its revents not this round's. */
		if (poll(pfd, 4, t) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		con_serve(k, pfd + 1);
		if (u.due >= 0 && sv_now_ms() >= u.due)
			run_kill(&u);
		if (!(pfd[0].revents & POLLIN) ||
		    read(sfd, &si, sizeof(si)) != (ssize_t)sizeof(si))
			continue;
		if (si.ssi_signo != SIGCHLD) {
			run_stop(&u);
			continue;
		}
		/* lan0: dhcp's keeper ended before pid 1: said, listed. */
		if (keeper > 0 && waitpid(keeper, &st, WNOHANG) == keeper) {
			warnx("%s: lan0's keeper ended (%s %d): no lease till "
			    "the next start", name,
			    WIFEXITED(st) ? "exit" : "signal",
			    WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
			lease_put(name, CT_LEASE_DEAD "\n");
			keeper = 0;
		}
		if (waitpid(p1, &st, WNOHANG) == p1) {
			/* A stop that took no kill is clean; no stop, no word. */
			if (u.stop < 0 && !u.killed)
				run_killed(name, 0);
			(void)close(sfd);
			return (WIFEXITED(st) ? WEXITSTATUS(st) : 1);
		}
	}
	warn("poll");
	(void)kill(p1, SIGKILL);
	(void)close(sfd);
	return (1);
}

int
ct_cg_kill(const char *name, const char *sub)
{
	char	p[PATH_MAX], b[256];
	ssize_t	n;
	int	i, fd;

	(void)snprintf(p, sizeof(p), "%s/%s/%s/cgroup.kill", ct_at.cgroup, name,
	    sub);
	if ((fd = open(p, O_WRONLY | O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 0 : -1);
	n = write(fd, "1", 1);
	(void)close(fd);
	if (n != 1) {
		warn("%s", p);
		return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/%s/%s/cgroup.events", ct_at.cgroup,
	    name, sub);
	for (i = 0; i < SV_WAIT_S * 10; i++) {
		if ((n = vt_slurp(p, b, sizeof(b))) < 0)
			return (errno == ENOENT ? 0 : -1);
		if (strstr(b, "populated 0\n") != NULL)
			return (0);
		sv_nap_ms(100);
	}
	warnx("%s: its cgroup %s still holds a process", name, sub);
	return (-1);
}

int
ct_cg_clean(const char *name)
{
	static const char *const	sub[] = { "/ct", "/run",
	    "/" CT_CG_KEEPER, "" };
	char				p[PATH_MAX];
	size_t				i;
	int				rc = 0;

	for (i = 0; i < sizeof(sub) / sizeof(sub[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s%s", ct_at.cgroup, name,
		    sub[i]);
		if (rmdir(p) != 0 && errno != ENOENT) {
			warn("%s", p);
			rc = -1;
		}
	}
	return (rc);
}

/*
 * What run leaves: pid, console, lan0's lease, the container's cgroup;
 * lan0: dhcp's keeper and its engine killed by their cgroup's kill (the
 * engine, another uid, takes no death signal from the keeper).
 */
static void
run_clean(const char *name)
{
	char	p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s/pid", ct_at.run, name);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/%s/console", ct_at.run, name);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/%s/" CT_LEASE, ct_at.run, name);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/%s/ct", ct_at.cgroup, name);
	(void)rmdir(p);
	(void)ct_cg_kill(name, CT_CG_KEEPER);
	(void)snprintf(p, sizeof(p), "%s/%s/" CT_CG_KEEPER, ct_at.cgroup,
	    name);
	(void)rmdir(p);
}

/*
 * ready read to its end: the console's master, which pid 1 sends with
 * READY_FORKED once init is forked, when init's exec took (no
 * READY_FAILED, then the end); else -1.
 */
static int
ready_wait(int fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}		 c;
	struct cmsghdr	*h;
	struct msghdr	 m;
	struct iovec	 iov;
	ssize_t		 n;
	char		 b;
	int		 master = -1, failed = 0;

	for (;;) {
		memset(&m, 0, sizeof(m));
		iov.iov_base = &b;
		iov.iov_len = 1;
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = c.b;
		m.msg_controllen = sizeof(c.b);
		if ((n = recvmsg(fd, &m, MSG_CMSG_CLOEXEC)) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		failed |= b == READY_FAILED;
		for (h = CMSG_FIRSTHDR(&m); h != NULL; h = CMSG_NXTHDR(&m, h))
			if (b == READY_FORKED && master < 0 &&
			    h->cmsg_level == SOL_SOCKET &&
			    h->cmsg_type == SCM_RIGHTS)
				memcpy(&master, CMSG_DATA(h), sizeof(int));
	}
	if (failed && master >= 0) {
		(void)close(master);
		master = -1;
	}
	return (n == 0 ? master : -1);
}

void
ct_nic_names(const struct ct_nic *n, int i, char host[IFNAMSIZ],
    char peer[IFNAMSIZ])
{
	const char	*pfx = n->user ? CT_VETH_USER : CT_VETH_PREFIX;

	(void)snprintf(host, IFNAMSIZ, "%s%02x%02x%02x%d", pfx, n->mac[3],
	    n->mac[4], n->mac[5], i);
	(void)snprintf(peer, IFNAMSIZ, "%s%02x%02x%02xp%d", pfx, n->mac[3],
	    n->mac[4], n->mac[5], i);
}

int
ct_nics_clean(const struct ct_conf *c)
{
	char	host[IFNAMSIZ], peer[IFNAMSIZ];
	size_t	i;
	int	fd, rc = 0;

	if (c->nnic == 0)
		return (0);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) < 0) {
		warn("rtnetlink");
		return (-1);
	}
	for (i = 0; i < c->nnic; i++) {
		ct_nic_names(&c->nic[i], (int)i, host, peer);
		if (nl_link_del(fd, host) != 0 && errno != ENODEV) {
			warn("%s", host);
			rc = -1;
		}
	}
	(void)close(fd);
	return (rc);
}

/*
 * Each NIC's pair, host root's, in the host's netns: the peer down with
 * the YAML's MAC, the host end a port of its bridge and up.  A stale pair
 * of the names replaced (net_veth_pair).  0, or -1 said, none left.
 */
static int
nics_lay(const struct ct_conf *c)
{
	struct nl_link	br, h;
	char		host[IFNAMSIZ], peer[IFNAMSIZ];
	size_t		i;
	int		fd;

	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) < 0) {
		warn("rtnetlink");
		return (-1);
	}
	for (i = 0; i < c->nnic; i++) {
		ct_nic_names(&c->nic[i], (int)i, host, peer);
		if (nl_link_get(c->nic[i].br, 0, &br) != 0 ||
		    strcmp(br.kind, "bridge") != 0) {
			warnx("%s: no bridge", c->nic[i].br);
			goto fail;
		}
		/* The host end a port alone: no IPv6 of its own. */
		if (net_veth_pair(fd, host, peer, c->nic[i].mac) != 0 ||
		    net_if_sysctl("ipv6", host, "disable_ipv6", "1\n",
		    1) != 0 || nl_link_get(host, 0, &h) != 0 ||
		    nl_link_master(fd, h.index, br.index) != 0 ||
		    nl_link_up(fd, h.index, 1) != 0) {
			warn("%s on %s", host, c->nic[i].br);
			goto fail;
		}
	}
	(void)close(fd);
	return (0);
fail:
	(void)close(fd);
	(void)ct_nics_clean(c);
	return (-1);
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

/*
 * A helper of the run's root part the run's ids', its task's caps kept
 * alone (keep, caps below 32): the mover's CAP_SYS_PTRACE, pid 1's net
 * namespace opened (/proc/<pid>/ns/net, a ptrace read of a process no
 * longer dumpable), and CAP_NET_ADMIN, the peers moved into it; the
 * keeper's CAP_NET_ADMIN, a lease applied.  Every other cap gone from
 * every set, the bounding set too, before the ids change (it takes
 * CAP_SETPCAP); not dumpable after them (their change sets dumpable to
 * fs.suid_dumpable), so the run, the same uid, ptraces neither.  Then
 * its death with the run's (the ids clear it), the run, parent, still
 * its parent after it (a run gone before is no signal) -- parent 0:
 * vmnat's keeper, which ends with its run's cgroup, no parent's -- and
 * no new privileges.  0, or -1.
 */
static int
helper_become(uid_t uid, gid_t gid, uint32_t keep, pid_t parent)
{
	struct __user_cap_header_struct	h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct	d[2];
	int				c;

	for (c = 0; c <= CAP_LAST_CAP; c++)
		if ((c >= 32 || (keep & (1U << c)) == 0) &&
		    prctl(PR_CAPBSET_DROP, c, 0, 0, 0) != 0 && errno != EINVAL)
			return (-1);
	if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 ||
	    setgroups(0, NULL) != 0 || setresgid(gid, gid, gid) != 0 ||
	    setresuid(uid, uid, uid) != 0)
		return (-1);
	memset(d, 0, sizeof(d));
	d[0].effective = d[0].permitted = keep;
	return (syscall(SYS_capset, &h, d) != 0 ||
	    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0 ||
	    (parent != 0 && (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 ||
	    getppid() != parent)) ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ? -1 : 0);
}

/*
 * pid 1's /proc/<pid>/<file>, opened (flags) by a helper of the run's
 * (its parent) with pid from the run, uid the run's (pid 1's before it
 * is the container's root): the pidfd first, then the checks of the
 * process it holds (ct_pid1_is), then the file; the pidfd's signal 0
 * after, the pid not reused.  The fd, or -1 said.
 */
static int
pid1_open(const struct ct_run *r, pid_t pid, uid_t uid, const char *file,
    int flags)
{
	char	p[64];
	int	pfd, fd = -1;

	(void)snprintf(p, sizeof(p), "/proc/%d/%s", (int)pid, file);
	if ((pfd = (int)syscall(SYS_pidfd_open, pid, 0)) < 0 ||
	    !ct_pid1_is(r->name, pid, uid, getppid()) ||
	    (fd = open(p, flags | O_CLOEXEC)) < 0 ||
	    syscall(SYS_pidfd_send_signal, pfd, 0, NULL, 0) != 0) {
		warnx("%s: pid %d: not its pid 1", r->name, (int)pid);
		if (fd >= 0)
			(void)close(fd);
		fd = -1;
	}
	if (pfd >= 0)
		(void)close(pfd);
	return (fd);
}

/* pid 1's net namespace (pid1_open), never the host's.  fd, or -1 said. */
static int
pid1_net(const struct ct_run *r, pid_t pid, uid_t uid)
{
	struct stat	its;
	int		ns;

	if ((ns = pid1_open(r, pid, uid, "ns/net", O_RDONLY)) >= 0 &&
	    (fstat(ns, &its) != 0 || ct_net_mine(&its) != 0)) {
		warnx("%s: pid %d: the host's net namespace", r->name,
		    (int)pid);
		(void)close(ns);
		ns = -1;
	}
	return (ns);
}

/*
 * pid 1's maps (pid1_open), root's writes: its range at 0, r's uid and
 * gid, the range the root's owner is (ct_root's check).  The run's own
 * ids are no account's, so newuidmap, which maps the caller's lines by
 * its name, has none to map.  0, or -1 said.
 */
static int
pid1_maps(const struct ct_run *r, pid_t pid, uid_t uid)
{
	static const char *const	 file[] = { "uid_map", "gid_map" };
	unsigned long			 base[] = { r->uid, r->gid };
	size_t				 i;
	int				 fd, rc;

	for (i = 0; i < sizeof(file) / sizeof(file[0]); i++) {
		if ((fd = pid1_open(r, pid, uid, file[i], O_WRONLY)) < 0)
			return (-1);
		rc = vm_id_map(fd, base[i], NULL);
		if (close(fd) != 0)
			rc = -1;
		if (rc != 0) {
			warn("%s: pid 1's %s", r->name, file[i]);
			return (-1);
		}
	}
	return (0);
}

/*
 * The mover: forked by the run's root part, root's till it has pid 1's
 * pid from req and has written its maps (pid1_maps), as newuidmap would
 * have.  With a NIC on a bridge it is then the run's with two caps
 * (helper_become), the peers into pid 1's net namespace (owned by the
 * container's user namespace), named eth<i>; pid 1 sets their addresses
 * and routes before init (net_lay).  Its byte on ack once that is done;
 * an end of req, the run gone before pid 1, or a pid not the run's pid
 * 1 (ct_pid1_is): no map, none moved, no byte.  It dies with the run.
 */
/* c's peers into the net namespace ns, named eth<i>.  0, or -1 said. */
static int
nics_move(const char *name, const struct ct_conf *c, int ns)
{
	struct nl_link	l;
	char		host[IFNAMSIZ], peer[IFNAMSIZ], eth[IFNAMSIZ];
	size_t		i;
	int		fd;

	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) < 0) {
		warn("rtnetlink");
		return (-1);
	}
	for (i = 0; i < c->nnic; i++) {
		ct_nic_names(&c->nic[i], (int)i, host, peer);
		(void)snprintf(eth, sizeof(eth), "eth%d", (int)i);
		if (nl_link_get(peer, 0, &l) != 0 ||
		    nl_link_move(fd, l.index, ns, eth) != 0) {
			warn("%s: %s to %s", name, peer, eth);
			(void)close(fd);
			return (-1);
		}
	}
	(void)close(fd);
	return (0);
}

static void __attribute__((noreturn))
mover(const struct ct_run *r, int req, int ack, uid_t uid, gid_t gid,
    pid_t parent)
{
	pid_t	pid;
	int	ns;

	if (read(req, &pid, sizeof(pid)) != (ssize_t)sizeof(pid))
		_exit(0);
	if (pid1_maps(r, pid, uid) != 0)
		_exit(1);
	if (r->conf->net != CT_NET_BRIDGE)
		_exit(write(ack, "", 1) == 1 ? 0 : 1);
	if (helper_become(uid, gid, (1U << CAP_NET_ADMIN) |
	    (1U << CAP_SYS_PTRACE), parent) != 0) {
		warn("%s: the mover", r->name);
		_exit(1);
	}
	if ((ns = pid1_net(r, pid, uid)) < 0 ||
	    nics_move(r->name, r->conf, ns) != 0)
		_exit(1);
	_exit(write(ack, "", 1) == 1 ? 0 : 1);
}

int
ct_nics_give(const char *name, const struct ct_conf *c, int ns)
{
	pid_t	pid;
	int	st;

	if (nics_lay(c) != 0)
		return (-1);
	if (nics_move(name, c, ns) != 0) {
		(void)ct_nics_clean(c);
		return (-1);
	}
	/* Their addresses in the namespace, by a child: this one's own kept. */
	if ((pid = fork()) < 0) {
		warn("fork");
		return (-1);
	}
	if (pid == 0)
		_exit(syscall(SYS_setns, ns, CLONE_NEWNET) != 0 ||
		    nics_addr(c) != 0);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		continue;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		warnx("%s: its NICs' addresses not set", name);
		return (-1);
	}
	return (0);
}

/* nd's lease, "addr/bits", while it holds one (lease_put): root's. 0. */
static int
lease_note(const struct ct_keep *k, const struct net_dhcp *nd)
{
	struct in_addr	in;
	char		a[INET_ADDRSTRLEN], b[32];

	if (!nd->bound) {
		lease_put(k->name, NULL);
		return (0);
	}
	in.s_addr = nd->lease.addr;
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	(void)snprintf(b, sizeof(b), "%s/%d\n", a,
	    net_dhcp_mask_bits(ntohl(nd->lease.mask)));
	lease_put(k->name, b);
	return (0);
}

/*
 * The keeper's rule for a lease before its address goes on (nd's apply):
 * lan0's, as a static address's (ct_lan_ok): on its subnet, its router
 * there, never vmnat0's subnet.  A lease with no router is no lan0's.
 * 0, or -1 said: refused.
 */
static int
keeper_apply(const struct net_dhcp *nd, const struct net_dhcp_lease *l,
    const void *arg)
{
	struct ct_lan	lan;
	const char	*why;

	(void)arg;
	memset(&lan, 0, sizeof(lan));
	lan.addr = ntohl(l->addr);
	lan.bits = net_dhcp_mask_bits(ntohl(l->mask));
	lan.gw = ntohl(l->router);
	if ((why = ct_lan_ok(&lan)) == NULL)
		return (0);
	warnx("%s: dhcp: %s: %s", nd->who, nd->ifname, why);
	return (-1);
}

/*
 * The keeper's end: its engine told (the socket closed: it ends on the
 * hang-up, of another uid than the keeper's, no kill of it), reaped,
 * then the lease taken off lan0's NIC (net_dhcp_stop, no engine left).
 * The run reaps the keeper and says it.
 */
static void __attribute__((noreturn))
keeper_end(const struct ct_keep *k, struct net_dhcp *nd)
{
	int	st;

	if (nd->fd != -1)
		(void)close(nd->fd);
	nd->fd = -1;
	if (nd->pid > 0)
		while (waitpid(nd->pid, &st, 0) < 0 && errno == EINTR)
			continue;
	nd->pid = -1;
	net_dhcp_stop(nd);
	if (k->note != NULL)
		(void)k->note(k, nd);
	_exit(1);
}

#define CT_KEEP_TICK		1000	/* ms: the link read, net_dhcp_link's */
#define CT_KEEP_RETRY		(NET_DHCP_BACKOFF_MAX * 1000)
#define CT_KEEP_RETRY_MAX	64000
void
ct_keep(const struct ct_keep *k)
{
	struct net_dhcp	nd;
	struct pollfd	pf;
	long long	again = 0, wait = CT_KEEP_RETRY;
	uint32_t	had = 0;
	pid_t		w;
	int		st, d, owed = 0;

	if (syscall(SYS_setns, k->ns, CLONE_NEWNET) != 0) {
		warn("%s: the keeper", k->name);
		_exit(1);
	}
	(void)close(k->ns);
	(void)net_dhcp_init(&nd, NULL, k->name);
	nd.resolv_fd = k->rfd;
	nd.v6 = 1;
	nd.apply = keeper_apply;
	if (net_dhcp_start(&nd, k->eth, 0) != 0)
		_exit(1);
	if (helper_become(k->uid, k->gid, 1U << CAP_NET_ADMIN,
	    k->parent) != 0 || (k->ack >= 0 && write(k->ack, "", 1) != 1)) {
		warn("%s: the keeper", k->name);
		keeper_end(k, &nd);
	}
	if (k->ack >= 0)
		(void)close(k->ack);
	pf.fd = nd.fd;
	pf.events = POLLIN;
	for (;;) {
		if (poll(&pf, 1, CT_KEEP_TICK) < 0) {
			if (errno == EINTR)
				continue;
			keeper_end(k, &nd);
		}
		if (pf.revents != 0 && (d = net_dhcp_dispatch(&nd)) != 0) {
			if (d != -2)
				keeper_end(k, &nd);
			/* Refused, the held lease whole: asked again later. */
			if (again == 0) {
				again = sv_now_ms() + wait;
				if ((wait *= 2) > CT_KEEP_RETRY_MAX)
					wait = CT_KEEP_RETRY_MAX;
			}
		}
		while ((w = waitpid(-1, &st, WNOHANG)) > 0)
			if (net_dhcp_reaped(&nd, w, st))
				keeper_end(k, &nd);
		if (k->live != NULL && !k->live(k))
			keeper_end(k, &nd);
		if (again != 0 && sv_now_ms() >= again) {
			again = 0;
			nd.link_owed = 1;
		}
		(void)net_dhcp_link(&nd, net_dhcp_ups(k->eth));
		if ((nd.bound ? nd.lease.addr : 0) != had) {
			had = nd.bound ? nd.lease.addr : 0;
			if (had != 0)
				wait = CT_KEEP_RETRY;
			owed = 1;
		}
		/* Not taken (vmnat busy, restarting): told again next tick. */
		if (owed && (k->note == NULL || k->note(k, &nd) == 0))
			owed = 0;
	}
}

/*
 * eth<i> of c's lan0 NIC into eth: the keeper's.  Its index, or -1 with
 * none.
 */
int
ct_lan_eth(const struct ct_conf *c, char eth[IFNAMSIZ])
{
	size_t	i;

	for (i = 0; i < c->nnic; i++)
		if (strcmp(c->nic[i].br, "lan0") == 0) {
			(void)snprintf(eth, IFNAMSIZ, "eth%d", (int)i);
			return ((int)i);
		}
	return (-1);
}

/*
 * Root's keeper: in its own cgroup (CT_CG_KEEPER, the run's to
 * kill), its engine with it; pid 1's pid from req (after the mover's),
 * its net namespace opened (pid1_net); then ct_keep, the lease noted in
 * the run's directory (lease_note), its death the run's.
 */
static void __attribute__((noreturn))
keeper(const struct ct_run *r, int req, int ack, int rfd, uid_t uid,
    gid_t gid, pid_t run)
{
	struct ct_keep	k;
	char		p[PATH_MAX], me[16];
	pid_t		pid;

	(void)snprintf(p, sizeof(p), "%s/%s/" CT_CG_KEEPER
	    "/cgroup.procs", ct_at.cgroup, r->name);
	(void)snprintf(me, sizeof(me), "%d", (int)getpid());
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 ||
	    getppid() != run || put(p, me) != 0)
		_exit(1);
	if (read(req, &pid, sizeof(pid)) != (ssize_t)sizeof(pid))
		_exit(0);
	memset(&k, 0, sizeof(k));
	if ((k.ns = pid1_net(r, pid, uid)) < 0) {
		warn("%s: the keeper", r->name);
		_exit(1);
	}
	(void)close(req);
	k.name = r->name;
	(void)ct_lan_eth(r->conf, k.eth);
	k.rfd = rfd;
	k.ack = ack;
	k.uid = uid;
	k.gid = gid;
	k.parent = run;
	k.note = lease_note;
	ct_keep(&k);
}

/*
 * lan0: dhcp's resolver file, CT_LEASE_RESOLV in the wrapper: root's,
 * 0644, a plain file, emptied, before pid 1 binds it.  Its fd (the
 * keeper's, written in place), or -1 said.
 */
static int
resolv_lay(const char *name)
{
	struct stat	sb;
	char		p[PATH_MAX];
	int		fd;

	(void)snprintf(p, sizeof(p), "%s/%s/" CT_LEASE_RESOLV, ct_at.dir, name);
	if ((fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC, 0644)) < 0 || fstat(fd, &sb) != 0 ||
	    !S_ISREG(sb.st_mode) || sb.st_nlink != 1 ||
	    fchown(fd, 0, 0) != 0 || fchmod(fd, 0644) != 0 ||
	    ftruncate(fd, 0) != 0) {
		warn("%s", p);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The keeper's cgroup, CT_CGROUP/<name>/CT_CG_KEEPER: root's, the ct
 * user's to kill (cgroup.kill) and to remove, so the run's end ends
 * the engine too, whose uid takes no signal from the keeper's.  0, or
 * -1 said.
 */
static int
keeper_cg(const char *name, uid_t cuid, gid_t cgid)
{
	char	dir[PATH_MAX];

	(void)snprintf(dir, sizeof(dir), "%s/%s/" CT_CG_KEEPER, ct_at.cgroup,
	    name);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		warn("%s", dir);
		return (-1);
	}
	return (own(dir, "", cuid, cgid) != 0 ||
	    own(dir, "cgroup.kill", cuid, cgid) != 0 ? -1 : 0);
}

/*
 * lan0: dhcp's keeper forked, as host root, its resolver file laid
 * first (resolv_lay), its cgroup (keeper_cg): r's lease_req, lease_ack
 * and keeper.  Refused while the engine's uid is an account's or on a
 * subordinate id line (vm_id_free).  It leases only once the mover's
 * peers are pid 1's (nics_give).  0, or -1 said.
 */
static int
keeper_start(struct ct_run *r, uid_t cuid, gid_t cgid)
{
	pid_t	run = getpid();
	int	req[2], ack[2], rfd;

	if (vm_id_free(NET_DHCP_UID, "the DHCP engine") != 0 ||
	    keeper_cg(r->name, cuid, cgid) != 0 ||
	    (rfd = resolv_lay(r->name)) < 0)
		return (-1);
	if (pipe2(req, O_CLOEXEC) != 0 || pipe2(ack, O_CLOEXEC) != 0 ||
	    (r->keeper = fork()) < 0) {
		warn("%s: the keeper", r->name);
		(void)close(rfd);
		r->keeper = 0;
		return (-1);
	}
	if (r->keeper == 0) {
		(void)close(req[1]);
		(void)close(ack[0]);
		keeper(r, req[0], ack[1], rfd, cuid, cgid, run);
	}
	(void)close(rfd);
	(void)close(req[0]);
	(void)close(ack[1]);
	r->lease_req = req[1];
	r->lease_ack = ack[0];
	return (0);
}

/*
 * The mover forked, as host root, before the run is its ids' (cuid,
 * cgid, the mover's too after the maps), the NICs on a bridge laid
 * first: r's nic_req, nic_ack and mover.  None for a user's run:
 * newuidmap maps it, vmnat lays its NICs (nics_ask).  0, or -1 said,
 * none left.
 */
static int
nics_start(struct ct_run *r, uid_t cuid, gid_t cgid)
{
	pid_t	run = getpid();
	int	req[2], ack[2], br = r->conf->net == CT_NET_BRIDGE;

	r->nic_req = r->nic_ack = r->lease_req = r->lease_ack = -1;
	r->mover = r->keeper = 0;
	if (ct_at.user != NULL)
		return (0);
	if (br && r->conf->lan.dhcp && keeper_start(r, cuid, cgid) != 0)
		return (-1);
	if (br && nics_lay(r->conf) != 0)
		return (-1);
	if (pipe2(req, O_CLOEXEC) != 0 || pipe2(ack, O_CLOEXEC) != 0) {
		warn("pipe");
		if (br)
			(void)ct_nics_clean(r->conf);
		return (-1);
	}
	if ((r->mover = fork()) < 0) {
		warn("fork");
		if (br)
			(void)ct_nics_clean(r->conf);
		return (-1);
	}
	if (r->mover == 0) {
		(void)close(req[1]);
		(void)close(ack[0]);
		mover(r, req[0], ack[1], cuid, cgid, run);
	}
	(void)close(req[0]);
	(void)close(ack[1]);
	r->nic_req = req[1];
	r->nic_ack = ack[0];
	return (0);
}

/*
 * A user's container's NICs, vmnat's (CT_NAT_NICS): pid 1's net
 * namespace (the run's own child, not reaped yet: its pid no other's)
 * sent with what the YAML asks, its NICs, lan0: dhcp and its forwards.
 * 0, or -1 said.
 */
static int
nics_ask(const struct ct_run *r, pid_t p1)
{
	struct ct_nat_req	q;
	char			p[64];
	size_t			i;
	int			ns, rc;

	memset(&q, 0, sizeof(q));
	q.op = CT_NAT_NICS;
	(void)strlcpy(q.name, r->name, sizeof(q.name));
	for (i = 0; i < r->conf->nnic; i++)
		q.nic[i] = strcmp(r->conf->nic[i].br, "lan0") == 0 ?
		    CT_NAT_LAN : CT_NAT_VMNAT;
	q.dhcp = r->conf->lan.dhcp != 0;
	for (i = 0; i < r->conf->nfwd; i++)
		if (ct_nat_fwd_put(&q, r->conf->fwd[i]) != 0)
			return (-1);
	(void)snprintf(p, sizeof(p), "/proc/%d/ns/net", (int)p1);
	if ((ns = open(p, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("%s", p);
		return (-1);
	}
	rc = ct_nat_ask(&q, ns);
	(void)close(ns);
	return (rc);
}

/*
 * pid 1's maps and NICs, its pid to the mover and its byte back, the
 * mover reaped; a user's NICs, vmnat's (nics_ask): before pid 1 lays
 * its root (its sysfs shows them).  0, or -1 said.
 */
static int
nics_give(struct ct_run *r, pid_t p1)
{
	char	b;
	int	st, ok;

	if (ct_at.user != NULL && r->conf->net == CT_NET_BRIDGE)
		return (nics_ask(r, p1));
	if (r->mover <= 0)
		return (0);
	ok = write(r->nic_req, &p1, sizeof(p1)) == (ssize_t)sizeof(p1) &&
	    read(r->nic_ack, &b, 1) == 1;
	(void)close(r->nic_req);
	(void)close(r->nic_ack);
	r->nic_req = r->nic_ack = -1;
	while (waitpid(r->mover, &st, 0) < 0 && errno == EINTR)
		continue;
	r->mover = 0;
	if (!ok) {
		warnx("%s: pid 1 not mapped or its NICs not moved", r->name);
		return (-1);
	}
	/* lan0: dhcp's keeper, its byte once it holds pid 1's namespace. */
	if (r->lease_req >= 0) {
		ok = write(r->lease_req, &p1, sizeof(p1)) ==
		    (ssize_t)sizeof(p1) && read(r->lease_ack, &b, 1) == 1;
		(void)close(r->lease_req);
		(void)close(r->lease_ack);
		r->lease_req = r->lease_ack = -1;
		if (!ok) {
			warnx("%s: no keeper of its lease", r->name);
			return (-1);
		}
	}
	return (0);
}

/*
 * The child of run's clone: pid 1, the ends it holds; run's own ends,
 * and shut (the console's socket, the cgroup), closed.
 */
static void __attribute__((noreturn))
p1_child(const struct ct_run *r, int sync[2], int stop[2], int ready[2],
    const int shut[2])
{
	struct pid1_fds	f;

	(void)close(sync[1]);
	(void)close(stop[1]);
	(void)close(ready[0]);
	(void)close(shut[0]);
	(void)close(shut[1]);
	if (r->nic_req >= 0) {
		(void)close(r->nic_req);
		(void)close(r->nic_ack);
	}
	if (r->lease_req >= 0) {
		(void)close(r->lease_req);
		(void)close(r->lease_ack);
	}
	memset(&f, 0, sizeof(f));
	f.sync = sync[0];
	f.stop = stop[0];
	f.ready = ready[1];
	f.master = f.slave = -1;
	pid1(r, &f);
}

/*
 * pid 1 cloned into <name>/ct (shut[1], the cgroup) with its namespaces,
 * its maps written (the mover's, or a user's newuidmap's), init
 * exec'd.  Its host pid, its stop's end in *stop, the console's master
 * in *master; or -1 said, pid 1 gone.
 */
static pid_t
p1_start(struct ct_run *r, const int shut[2], int *stop, int *master)
{
	struct clone_args	ca;
	pid_t			p1;
	int			sync[2], st[2], ready[2];

	if (pipe2(sync, O_CLOEXEC) != 0 || pipe2(st, O_CLOEXEC) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ready) != 0) {
		warn("pipe");
		return (-1);
	}
	memset(&ca, 0, sizeof(ca));
	ca.flags = CT_NS | (r->conf->net != CT_NET_HOST ? CLONE_NEWNET : 0) |
	    CLONE_INTO_CGROUP;
	ca.exit_signal = SIGCHLD;
	ca.cgroup = (uint64_t)shut[1];
	if ((p1 = (pid_t)syscall(SYS_clone3, &ca, sizeof(ca))) < 0) {
		warn("clone3");
		return (-1);
	}
	if (p1 == 0)
		p1_child(r, sync, st, ready, shut);
	(void)close(sync[0]);
	(void)close(st[0]);
	(void)close(ready[1]);
	*master = -1;
	if ((ct_at.user != NULL &&
	    (id_map("newuidmap", p1, (unsigned long)r->uid) != 0 ||
	    id_map("newgidmap", p1, (unsigned long)r->gid) != 0)) ||
	    nics_give(r, p1) != 0 || write(sync[1], "", 1) != 1 ||
	    (*master = ready_wait(ready[0])) < 0) {
		warnx("%s: init not started", r->name);
		(void)kill(p1, SIGKILL);
		(void)waitpid(p1, NULL, 0);
		p1 = -1;
	}
	(void)close(sync[1]);
	(void)close(ready[0]);
	if (p1 < 0)
		(void)close(st[1]);
	*stop = st[1];
	return (p1);
}

/*
 * The run's part as its ids: the container started, its pid laid, its
 * console served till pid 1 ends.  Its exit: pid 1's.
 */
static int
run_ct(struct ct_run *r)
{
	struct con	k;
	sigset_t	set;
	pid_t		p1;
	int		shut[2], stop, rc;

	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGCHLD);
	(void)sigaddset(&set, SIGTERM);
	(void)sigaddset(&set, SIGINT);
	(void)sigaddset(&set, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0)
		return (1);
	memset(&k, 0, sizeof(k));
	k.client = -1;
	if ((shut[1] = cg_ct(r->name)) < 0 ||
	    (k.lfd = con_listen(r->name)) < 0)
		return (1);
	shut[0] = k.lfd;
	p1 = p1_start(r, shut, &stop, &k.master);
	(void)close(shut[1]);
	if (p1 < 0 || pid_put(r->name, p1) != 0) {
		if (p1 > 0) {
			(void)kill(p1, SIGKILL);
			(void)waitpid(p1, NULL, 0);
		}
		run_clean(r->name);
		return (1);
	}
	printf("%s: up%s, pid 1 %d, %s\n", r->name, r->temp ? ", temp" : "",
	    (int)p1, r->conf->init[0]);
	(void)fflush(stdout);
	rc = run_loop(r->name, p1, r->keeper, stop, &k);
	run_clean(r->name);
	printf("%s: down, %d\n", r->name, rc);
	return (rc);
}

int
ct_run(struct ct_run *r)
{
	uid_t	cuid;
	gid_t	cgid;
	int	st;

	if (ct_run_ids(r->name, &cuid, &cgid) != 0 ||
	    cg_lay(r, cuid, cgid) != 0 ||
	    rundir_lay(r->name, cuid, cgid) != 0 ||
	    nics_start(r, cuid, cgid) != 0)
		return (1);
	/* A user's run is the user's already: runsvdir-<user>'s. */
	if (ct_at.user == NULL && sv_become(cuid, cgid, NULL) != 0) {
		/* No pid 1: req's end, the mover gone, nothing moved. */
		if (r->mover > 0) {
			(void)close(r->nic_req);
			(void)close(r->nic_ack);
			while (waitpid(r->mover, &st, 0) < 0 && errno == EINTR)
				continue;
		}
		if (r->keeper > 0) {
			(void)close(r->lease_req);
			(void)close(r->lease_ack);
			while (waitpid(r->keeper, &st, 0) < 0 && errno == EINTR)
				continue;
		}
		return (1);
	}
	return (run_ct(r));
}

/*
 * This process in the container pidfd's process is in (pid 1, or for
 * a user its init: ct.c's ct_exec_of): its cgroup (the host's path, so
 * first), then each namespace at once by the pidfd (no pid reused
 * between a check and a join), then its root.  0, or -1 said.
 */
static int
ns_join(const char *name, int pidfd, int host)
{
	char	p[PATH_MAX], v[16];

	/*
	 * Not dumpable from its setns on: in the container's user namespace
	 * with the host's ids, its root's CAP_SYS_PTRACE reaches this
	 * process; root_be sets it again after the ids.
	 */
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
		warn("PR_SET_DUMPABLE");
		return (-1);
	}
	/*
	 * A user's joiner stays in its own cgroup: no ancestor of both is
	 * theirs to write (cgroup v2's move rule).
	 */
	(void)snprintf(p, sizeof(p), "%s/%s/ct/cgroup.procs", ct_at.cgroup,
	    name);
	(void)snprintf(v, sizeof(v), "%d", (int)getpid());
	if (ct_at.user == NULL && put(p, v) != 0)
		return (-1);
	/* net: host's is the host's: none to join (a user may not). */
	if (syscall(SYS_setns, pidfd, CT_NS | (host ? 0 : CLONE_NEWNET) |
	    CLONE_NEWCGROUP) != 0) {
		warn("setns");
		return (-1);
	}
	return (root_be());
}

/*
 * argv[0] found on CT_PATH, in the container's root, into p: the caller's
 * PATH is the host's.  A word with a '/' as it is.  0, or -1.
 */
static int
ct_which(const char *w, char *p, size_t n)
{
	const char	*s, *e;

	if (strchr(w, '/') != NULL) {
		(void)strlcpy(p, w, n);
		return (0);
	}
	for (s = CT_PATH; *s != '\0'; s = *e == ':' ? e + 1 : e) {
		e = s + strcspn(s, ":");
		(void)snprintf(p, n, "%.*s/%s", (int)(e - s), s, w);
		if (access(p, X_OK) == 0)
			return (0);
	}
	return (-1);
}

/*
 * The command, in the container: the one environment (the caller's TERM
 * its terminal's), each of the caller's terminals among 0, 1 and 2 the
 * pty's slave, its own session and controlling terminal, the network
 * caps gone, the container's filter.  A shell without a command.
 */
static void __attribute__((noreturn))
exec_in(const struct ct_conf *c, char *const argv[], int slave,
    const int tty[3])
{
	static char		 sh0[] = "/bin/sh", sh1[] = "-l";
	static char *const	 sh[] = { sh0, sh1, NULL };
	struct ct_env		 e;
	char			 p[PATH_MAX];
	int			 i;

	/*
	 * A session of its own always: with no pty, no controlling terminal,
	 * so its /dev/tty (the host's node) is no caller's terminal.
	 */
	if (setsid() < 0)
		_exit(126);
	if (slave >= 0) {
		if (ioctl(slave, TIOCSCTTY, 0) != 0)
			_exit(126);
		for (i = 0; i < 3; i++)
			if (tty[i] && dup2(slave, i) < 0)
				_exit(126);
	}
	closefrom(STDERR_FILENO + 1);
	(void)umask(022);
	if (argv[0] == NULL)
		argv = sh;
	if (chdir("/") != 0 || ct_which(argv[0], p, sizeof(p)) != 0) {
		warnx("%s: not found", argv[0]);
		_exit(127);
	}
	if (caps_drop() != 0 || (c->net == CT_NET_HOST && ct_scope() != 0) ||
	    ct_filter() != 0)
		_exit(126);
	execve(p, argv, ct_env(&e, getenv("TERM")));
	warn("%s", p);
	_exit(127);
}

/*
 * A pty of the container's own (its devpts, the mount namespace joined)
 * for the caller's terminals: the command gets its slave, never the
 * caller's terminal, which a command could push keys into (TIOCSTI) or
 * hold after it ends.  The slave's size the caller's.  tty[i]: fd i a
 * terminal.  0, *master and *slave (-1 each: no terminal), or -1 said.
 */
static int
pty_for(const int tty[3], int *master, int *slave)
{
	struct winsize	ws;
	int		i;

	*master = *slave = -1;
	if (!tty[0] && !tty[1] && !tty[2])
		return (0);
	if ((*master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0 ||
	    unlockpt(*master) != 0 || (*slave = ioctl(*master, TIOCGPTPEER,
	    O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) {
		warn("pty");
		if (*master >= 0)
			(void)close(*master);
		return (-1);
	}
	for (i = 0; i < 3; i++)
		if (tty[i] && ioctl(i, TIOCGWINSZ, &ws) == 0) {
			(void)ioctl(*slave, TIOCSWINSZ, &ws);
			break;
		}
	return (0);
}

/* A child's end as an exit status: its own, or 128 and its signal's. */
static int
exec_wait(pid_t child)
{
	int	st;

	while (waitpid(child, &st, 0) < 0)
		if (errno != EINTR) {
			warn("waitpid");
			return (1);
		}
	return (WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

/*
 * ct_exec's child: the container's namespaces joined by pidfd, the
 * command run in them on a pty of its own when the caller's is a
 * terminal, relayed.  Its status.
 */
static int
exec_joined(const char *name, int pidfd, const struct ct_conf *c,
    char *const argv[])
{
	pid_t	child;
	int	tty[3], master, slave, out, i;

	if (ns_join(name, pidfd, c->net == CT_NET_HOST) != 0)
		return (1);
	(void)close(pidfd);
	for (i = 0; i < 3; i++)
		tty[i] = isatty(i);
	if (pty_for(tty, &master, &slave) != 0)
		return (1);
	if ((child = fork()) < 0) {
		warn("fork");
		return (1);
	}
	if (child == 0)
		exec_in(c, argv, slave, tty);
	if (master >= 0) {
		(void)close(slave);
		out = tty[1] ? STDOUT_FILENO : tty[2] ? STDERR_FILENO :
		    STDIN_FILENO;
		(void)sv_relay(master, name, tty[0] ? STDIN_FILENO : -1, out,
		    0);
		(void)close(master);
	}
	return (exec_wait(child));
}

/*
 * The namespaces joined in a child, never the caller: it goes on in the
 * host's -- ct_packages stops the run and takes its mark by the host's
 * paths, which the container's mount namespace has not.
 */
int
ct_exec(const char *name, int pidfd, const struct ct_conf *c,
    char *const argv[])
{
	pid_t	child;

	if ((child = fork()) < 0) {
		warn("fork");
		return (1);
	}
	if (child == 0)
		_exit(exec_joined(name, pidfd, c, argv));
	(void)close(pidfd);
	return (exec_wait(child));
}
