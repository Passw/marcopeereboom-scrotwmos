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

#define _GNU_SOURCE	/* unshare(2), sethostname(2), pipe2(2) */

#include "lib/libsession/beneath.h"
#include "lib/libsession/session.h"
#include "vmm/vmm_exit.h"
#include "lib/libsession/session_caps.h"
#include "lib/libsession/session_uid.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_app.h"
#include "lib/libsession/seccomp_relay.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/mon_gfx.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_ntp.h"
#include "lib/libsession/sysfs.h"
#include "lib/libsession/stop_order.h"
#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"		/* KEYS_FIRMWARE_CPIO_MAX */
#include "vmm/vgpu_wire.h"			/* GFX_NOFILE */

#include <arpa/inet.h>
#include <dirent.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <strings.h>	/* strncasecmp */
#include "lib/libcompat/strl.h"
#include "lib/libcompat/mount_api.h"
#include <unistd.h>

#include <linux/capability.h>
#include <linux/if_tun.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <linux/rtnetlink.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <linux/sockios.h>	/* SIOCGSKNS */
#include <net/if.h>
#include <net/if_arp.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <sys/xattr.h>

_Static_assert(SESSION_HASH_MAX == SHA256_HEX, "a hash is a sha256 in hex");

/* Prefix for host-side paths accessed before umount of old root. */
#define OLD_ROOT		"/.old_root"
#define SRC_SAID		"%.128s"	/* of a mount source, said */
#define SESSION_XDG_DIR		"/tmp/xdg"	/* owned runtime dir */

/* Polling interval for session_kill(), milliseconds. */
#define KILL_POLL_STEP_MS	50

/* Buffer size for cgroup value strings (uint64_t max is 20 digits). */
#define CGROUP_VALUE_MAX	32

/*
 * swm-vmm's exit codes, named for the host's record.  The numbers are
 * the VMM's header's, not retyped here, so the two cannot drift.
 */
const char *
vmm_exit_str(int code)
{
	switch (code) {
	case VMM_EXIT_FAILURE:	return ("the VMM failed");
	case VMM_EXIT_HOSTILE:	return ("the guest lied to a device: hostile");
	case VMM_EXIT_CRASH:	return ("the guest crashed");
	case VMM_EXIT_REBOOT:	return ("the guest asked to reboot");
	case VMM_EXIT_GPU:	return ("the GPU's setup failed");
	case VMM_EXIT_GPU_IR:	return ("the GPU: no interrupt remapping");
	case VMM_EXIT_GPU_RESET: return ("the GPU: no reset worked");
	case VMM_EXIT_GPU_ATS:	return ("the GPU: ATS on after the attach");
	case VMM_EXIT_GPU_ERROR: return ("the GPU: a device error");
	case VMM_EXIT_GPU_TAKEN: return ("the host took the GPU back");
	default:		return (NULL);
	}
}

const char *
session_end_str(int vm, int code)
{
	const char	*s = NULL;

	if (vm)
		s = vmm_exit_str(code);
	return (s != NULL ? s : session_exit_str(code));
}

const char *
session_exit_str(int code)
{
	switch (code) {
	case SESSION_EXIT_UNSHARE:	return ("unshare failed");
	case SESSION_EXIT_FORK:		return ("double-fork failed");
	case SESSION_EXIT_CHDIR:	return ("chdir failed in relay");
	case SESSION_EXIT_ROOTFS:	return ("rootfs/mount setup failed");
	case SESSION_EXIT_CAPS:		return ("capability drop failed");
	case SESSION_EXIT_FDSETUP:	return ("fd string format failed");
	case SESSION_EXIT_SETID:	return ("setuid/setgid failed");
	case SESSION_EXIT_REAPER:	return ("reaper fork failed");
	case SESSION_EXIT_CGROUP:	return ("cgroup setup failed");
	case SESSION_EXIT_SECCOMP:	return ("seccomp install failed");
	case SESSION_EXIT_NET:
		return ("the network's bring-up failed");
	case SESSION_EXIT_PDEATH:	return ("parent-death signal refused");
	case SESSION_EXIT_RLIMIT:	return ("a resource limit refused");
	case SESSION_EXIT_EXEC:		return ("execve failed");
	default:			return (NULL);
	}
}

/* Static /dev nodes to create. */
static const struct {
	const char	*name;
	mode_t		 mode;
	int		 major;
	int		 minor;
} devnodes[] = {
	{ "null",	S_IFCHR | 0666,	1, 3 },
	{ "zero",	S_IFCHR | 0666,	1, 5 },
	{ "full",	S_IFCHR | 0666,	1, 7 },
	{ "random",	S_IFCHR | 0444,	1, 8 },
	{ "urandom",	S_IFCHR | 0444,	1, 9 },
	{ "tty",	S_IFCHR | 0666,	5, 0 },
};

#define NDEVNODES	(sizeof(devnodes) / sizeof(devnodes[0]))

static int
snprintf_safe(char *buf, size_t len, const char *fmt, ...)
{
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(buf, len, fmt, ap);
	va_end(ap);

	if (n < 0 || (size_t)n >= len)
		return (-1);
	return (0);
}

/*
 * pivot_root is not wrapped by glibc on all versions.
 */
static int
do_pivot_root(const char *new_root, const char *put_old)
{
	return ((int)syscall(SYS_pivot_root, new_root, put_old));
}

/*
 * A procfs of this namespace's own at target, nosuid, nodev, noexec, with
 * its options (NULL for none): a container's whole /proc, a VMM's
 * subset=pid one.
 */
static int
mount_proc(const char *target, const char *opts)
{
	if (mkdir(target, 0555) != 0 && errno != EEXIST)
		return (-1);
	return (mount("proc", target, "proc",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC, opts));
}

/*
 * Set up a minimal /dev with static nodes.  Called after pivot_root.
 *
 * Provides the POSIX device floor expected by everything from shells
 * to browsers: null, zero, full, random, urandom, tty, ptys, shm,
 * and the /proc/self/fd convenience symlinks.
 */
static int
setup_dev(void)
{
	mode_t	old_umask;
	size_t	i;
	char	path[SESSION_PATH_MAX];

	if (mkdir("/dev", 0755) != 0 && errno != EEXIST)
		return (-1);

	/* tmpfs so we control the contents. */
	if (mount("tmpfs", "/dev", "tmpfs",
	    MS_NOSUID | MS_NOEXEC | MS_STRICTATIME,
	    "mode=0755,size=512k") != 0)
		return (-1);

	/* mknod honours umask; clear it so 0666 stays 0666. */
	old_umask = umask(0);

	for (i = 0; i < NDEVNODES; i++) {
		if (snprintf_safe(path, sizeof(path), "/dev/%s",
		    devnodes[i].name) != 0) {
			(void)umask(old_umask);
			return (-1);
		}
		if (mknod(path, devnodes[i].mode,
		    makedev(devnodes[i].major, devnodes[i].minor)) != 0) {
			(void)umask(old_umask);
			return (-1);
		}
	}

	(void)umask(old_umask);

	/* /dev/pts for ptys. */
	if (mkdir("/dev/pts", 0755) != 0)
		return (-1);
	if (mount("devpts", "/dev/pts", "devpts",
	    MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666") != 0)
		return (-1);

	/* Symlink /dev/ptmx -> /dev/pts/ptmx. */
	if (symlink("pts/ptmx", "/dev/ptmx") != 0)
		return (-1);

	/*
	 * /dev/shm for POSIX shared memory.  Browsers use this
	 * heavily for multi-process IPC.  256m matches common
	 * container defaults; 64m causes allocation failures.
	 */
	if (mkdir("/dev/shm", 01777) != 0)
		return (-1);
	if (mount("tmpfs", "/dev/shm", "tmpfs",
	    MS_NOSUID | MS_NODEV, "size=256m") != 0)
		return (-1);

	/* /proc/self/fd convenience symlinks. */
	if (symlink("/proc/self/fd", "/dev/fd") != 0)
		return (-1);
	if (symlink("/proc/self/fd/0", "/dev/stdin") != 0)
		return (-1);
	if (symlink("/proc/self/fd/1", "/dev/stdout") != 0)
		return (-1);
	if (symlink("/proc/self/fd/2", "/dev/stderr") != 0)
		return (-1);

	return (0);
}

/*
 * A rescue session's devices and disks (privsep.h privsep_rescue): the
 * host's own /dev, with every submount but /dev/shm (its own), in place
 * of setup_dev's floor, and the host's /swmdata, both read-write; and
 * dom0's tree at SESSION_TREE_ROOT, read-only, found as the launcher
 * finds it (session_launcher_tree, its path now under the old root) --
 * a root made before it has no mount point for it, and a tree not found
 * is said: rescue runs on without it.  The mount points are the rescue
 * root's own (the installer makes them: the root is read-only).  Called
 * after pivot_root, before the old root is detached.
 */
static int
setup_rescue(void)
{
	char	tree[SESSION_PATH_MAX], why[SESSION_PATH_MAX];
	char	exe[SESSION_PATH_MAX], old[SESSION_PATH_MAX];
	ssize_t	n;

	if (mount(OLD_ROOT "/dev", "/dev", NULL, MS_BIND | MS_REC, NULL) != 0) {
		warn("rescue: bind /dev");
		return (-1);
	}
	/*
	 * Its own /dev/shm over the dom0's, as setup_dev gives every other
	 * session: the dom0's is the compositor's to write, and nothing the
	 * compositor writes may be in rescue's view (a file a root program
	 * reads as a script, named by the environment the compositor sends).
	 */
	if (mount("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=1777,size=256m") != 0) {
		warn("rescue: its own /dev/shm");
		return (-1);
	}
	if (mount(OLD_ROOT SESSION_SWMDATA_ROOT, SESSION_SWMDATA_ROOT, NULL,
	    MS_BIND, NULL) != 0) {
		warn("rescue: bind " SESSION_SWMDATA_ROOT);
		return (-1);
	}
	/* Its own /mnt, nosuid, nodes allowed: where swmtool open mounts. */
	if (mount("tmpfs", "/mnt", "tmpfs", MS_NOSUID, "mode=0755") != 0) {
		warn("rescue: its own /mnt");
		return (-1);
	}
	/*
	 * dom0's tree, its submounts with it: the world's kernel store is
	 * mounted read-only over its build/, and swmtool place boots the
	 * ttvm from there (backup_vm_start_tree).
	 */
	(void)strlcpy(why, "the launcher's path too long", sizeof(why));
	if ((n = readlink("/proc/self/exe", exe, sizeof(exe) - 1)) <= 0 ||
	    (size_t)n >= sizeof(exe) - 1)
		warnx("rescue: dom0's tree: the launcher's path not resolved");
	else if ((exe[n] = '\0', snprintf(old, sizeof(old), OLD_ROOT "%s",
	    exe)) >= (int)sizeof(old) || session_launcher_tree_root(old, tree,
	    sizeof(tree), NULL, why, sizeof(why)) != 0)
		warnx("rescue: dom0's tree: %s", why);
	else if (mount(tree, SESSION_TREE_ROOT, NULL, MS_BIND | MS_REC,
	    NULL) != 0 || mount(NULL, SESSION_TREE_ROOT, NULL, MS_BIND |
	    MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) != 0)
		warn("rescue: dom0's tree at " SESSION_TREE_ROOT);
	else if (access(SESSION_TREE_ROOT "/build/kernel/index", R_OK) == 0)
		warnx("rescue: dom0's tree at " SESSION_TREE_ROOT ", the "
		    "world's VM kernels in it");
	else
		warnx("rescue: dom0's tree at " SESSION_TREE_ROOT ", but no "
		    "VM kernels in it: swmtool place cannot boot ttvm");
	return (0);
}

/*
 * Raise lo in a fresh netns.  Needs CAP_NET_ADMIN in the netns;
 * called right after unshare, before any privilege drop.
 */
static int
setup_loopback(void)
{
	int	fd, rc;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd == -1)
		return (-1);
	rc = net_if_up(fd, "lo");
	(void)close(fd);
	return (rc);
}

/*
 * The group a gpu session keeps for its render node: the bound node's
 * own (PID 1 makes the display GPU's root:_gpu 0660), read in the
 * session's /dev, so no group database of either root is asked.  0 for
 * none: no node, or one no group may open.
 */
static gid_t
gpu_node_gid(void)
{
	struct stat	st;
	char		dev[SESSION_PATH_MAX];
	int		i;

	for (i = SYS_RENDER_MIN; i < SYS_RENDER_MAX; i++)
		if (snprintf_safe(dev, sizeof(dev), "/dev/dri/renderD%d",
		    i) == 0 && stat(dev, &st) == 0 && S_ISCHR(st.st_mode) &&
		    st.st_gid != 0 && (st.st_mode & 0060) == 0060)
			return (st.st_gid);
	return (0);
}

/*
 * Bind-mount GPU render nodes into /dev/dri/ from the old root.
 * Only renderD* nodes (card* nodes are for modesetting and belong
 * to the compositor).  Called after pivot_root but BEFORE umount
 * of old root, so host paths are accessed via OLD_ROOT prefix.  A box
 * with none (a VM's std VGA) is no failure: the session's programs
 * draw with the CPU, as the compositor does there.
 */
static int
setup_gpu(void)
{
	int	i, fd;
	char	src[SESSION_PATH_MAX];
	char	dst[SESSION_PATH_MAX];

	if (mkdir("/dev/dri", 0755) != 0 && errno != EEXIST)
		return (-1);

	for (i = SYS_RENDER_MIN; i < SYS_RENDER_MAX; i++) {
		if (snprintf_safe(src, sizeof(src),
		    OLD_ROOT "/dev/dri/renderD%d", i) != 0)
			return (-1);

		if (access(src, F_OK) != 0)
			continue;

		if (snprintf_safe(dst, sizeof(dst),
		    "/dev/dri/renderD%d", i) != 0)
			return (-1);

		/* Create mount point (placeholder only). */
		fd = open(dst, O_CREAT | O_WRONLY, 0600);
		if (fd < 0)
			return (-1);
		(void)close(fd);

		if (mount(src, dst, NULL, MS_BIND, NULL) != 0)
			return (-1);
	}
	return (0);
}

/* Whether path is p, or below it, on '/' boundaries ("/a" is not "/ab"'s). */
static int
path_at_or_under(const char *path, const char *p)
{
	size_t	len = strlen(p);

	return (strncmp(path, p, len) == 0 &&
	    (path[len] == '\0' || path[len] == '/'));
}

/*
 * The launcher's own tmpfs mounts, each writable in a read-only root.
 */
static const char	*launcher_tops[] = { "/tmp", "/var/tmp", "/run" };
#define N_LAUNCHER_TOPS	(sizeof(launcher_tops) / sizeof(*launcher_tops))

/* The launcher's tmpfs dst is at or under, or NULL. */
static const char *
launcher_tmpfs(const char *dst)
{
	size_t	i;

	for (i = 0; i < N_LAUNCHER_TOPS; i++)
		if (path_at_or_under(dst, launcher_tops[i]))
			return (launcher_tops[i]);
	return (NULL);
}

/*
 * A mount's dst, opened O_PATH with no link on the way: under /tmp,
 * /var/tmp or /run made first in the launcher's tmpfs, a part at a time
 * beneath it (RESOLVE_NO_XDEV: never into a mount in it), a directory
 * when isdir, else an empty file, 0755 and 0600 whatever the umask;
 * anywhere else the root's own (session_rootfs_ok checked it from the
 * pin), never made -- the launcher writes nothing in a root.  Its fd, or
 * -1.
 */
static int
mount_dst_open(const char *dst, int isdir)
{
	const char	*top;
	char		 walk[SESSION_PATH_MAX], *part, *next, *save;
	mode_t		 mask;
	int		 fd, nfd, cfd, e;

	if ((top = launcher_tmpfs(dst)) == NULL) {
		if ((fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC)) == -1)
			return (-1);
		nfd = openat_beneath(fd, dst + 1, O_PATH | O_NOFOLLOW, 0, 0);
		e = errno;
		(void)close(fd);
		errno = e;
		return (nfd);
	}
	if (strlcpy(walk, dst + strlen(top), sizeof(walk)) >= sizeof(walk) ||
	    (fd = open(top, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) ==
	    -1)
		return (-1);
	mask = umask(0);
	for (part = strtok_r(walk, "/", &save); part != NULL && fd != -1;
	    part = next) {
		next = strtok_r(NULL, "/", &save);
		nfd = -1;
		if (next != NULL || isdir) {
			if (mkdirat(fd, part, 0755) == 0 || errno == EEXIST)
				nfd = openat_beneath(fd, part, O_PATH |
				    O_NOFOLLOW, 0, RESOLVE_NO_XDEV);
		} else if ((cfd = openat(fd, part, O_WRONLY | O_CREAT |
		    O_NOFOLLOW | O_CLOEXEC, 0600)) != -1) {
			(void)close(cfd);
			nfd = openat_beneath(fd, part, O_PATH | O_NOFOLLOW, 0,
			    RESOLVE_NO_XDEV);
		}
		e = errno;
		(void)close(fd);
		errno = e;
		fd = nfd;
	}
	(void)umask(mask);
	return (fd);
}

/*
 * The identity a VM's files are opened as.  A launcher that is root
 * opening what an unprivileged compositor named would open anything
 * on the host for a process that runs as the compositor's user; so
 * for the opens it becomes that user, the way the session will be —
 * its uid and gid, no supplementary groups — and the kernel judges
 * each path as it would for the session itself.  A launcher that is
 * not root, or a session with no identity change, opens as it is.
 * OpenSSH's temporarily_use_uid, in the small: root's real uid lets
 * the effective one back.  The kernel clears the parent-death signal
 * and resets dumpable on any euid or egid change (commit_creds), so
 * both are given back too: the monitor arms the one to die with its
 * launcher and clears the other to keep the master out of a core.
 */
struct as_session {
	int	 switched;
	int	 ngroups;
	gid_t	*groups;	/* the launcher's own, to give back */
	int	 pdeath;	/* its parent-death signal, 0 for none */
	int	 dumpable;
	pid_t	 ppid;		/* its parent at the switch */
};

static int
as_session_begin(const struct session_config *cfg, struct as_session *as)
{
	int	n;

	as->switched = 0;
	as->groups = NULL;
	if (cfg->run_uid == 0 || geteuid() != 0)
		return (0);
	n = getgroups(0, NULL);
	if (n < 0)
		return (-1);
	as->groups = calloc((size_t)n + 1, sizeof(gid_t));
	if (as->groups == NULL)
		return (-1);
	as->ngroups = getgroups(n + 1, as->groups);
	if (as->ngroups < 0)
		return (-1);
	if (prctl(PR_GET_PDEATHSIG, &as->pdeath, 0, 0, 0) != 0 ||
	    (as->dumpable = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0)) < 0)
		return (-1);
	as->ppid = getppid();
	if (setgroups(0, NULL) != 0)
		return (-1);
	as->switched = 1;
	if (setegid(cfg->run_gid) != 0 || seteuid(cfg->run_uid) != 0)
		return (-1);
	return (0);
}

/*
 * Back to root, or die: a launcher left as the user launches nothing.
 * Its parent-death signal armed again, and sent now for a parent gone
 * while it was unarmed.
 */
static void
as_session_end(struct as_session *as)
{
	if (as->switched) {
		if (seteuid(0) != 0 || setegid(0) != 0 ||
		    setgroups((size_t)as->ngroups, as->groups) != 0 ||
		    prctl(PR_SET_DUMPABLE, as->dumpable, 0, 0, 0) != 0 ||
		    prctl(PR_SET_PDEATHSIG, as->pdeath, 0, 0, 0) != 0)
			err(1, "session: cannot take the launcher's identity back");
		as->switched = 0;
		if (as->pdeath != 0 && getppid() != as->ppid)
			(void)raise(as->pdeath);
	}
	free(as->groups);
	as->groups = NULL;
}

/*
 * The session's own uid must reach a mount's src with the mode the bind
 * needs: the launcher is root and binds the src through OLD_ROOT, so without
 * this it could bind a host path the uid could never open, and a read-write
 * bind of a root's tree (a /srv/<label>, which is root's) would write it.
 * Opened O_PATH as the dropped uid, so the kernel judges every directory on
 * the way as it would the session's own walk -- a world's share (2770, a
 * group the walk does not hold) stops it, whatever the src names past it --
 * then faccessat2 against that uid: R_OK, plus X_OK for a directory, plus
 * W_OK for a read-write bind.  A root's tree is refused read-write (the
 * uid cannot write it) and allowed read-only (it can read it); /srv/work,
 * the uid's own, passes read-write.  run_uid 0 (a rescue or root session)
 * reaches all, as it opens its files.  The O_PATH fd, the one the clone
 * is made from, or -1 with errbuf filled.
 */
static int
mount_src_open(const char *src, int flags, const struct session_config *cfg,
    char *errbuf, size_t errlen)
{
	struct as_session	as;
	struct stat		st;
	const char		*p = src + sizeof(OLD_ROOT) - 1;
	int			fd, mode, rv, e;

	if (cfg->run_uid == 0) {
		if ((fd = open(src, O_PATH | O_CLOEXEC)) == -1)
			snprintf(errbuf, errlen, "session_mount src " SRC_SAID
			    ": %s", p, strerror(errno));
		return (fd);
	}
	if (as_session_begin(cfg, &as) != 0) {
		snprintf(errbuf, errlen, "session_mount src " SRC_SAID
		    ": cannot drop to uid %u: %s", p,
		    (unsigned)cfg->run_uid, strerror(errno));
		as_session_end(&as);
		return (-1);
	}
	fd = open(src, O_PATH | O_CLOEXEC);
	e = errno;
	rv = -1;
	if (fd != -1) {
		mode = R_OK;
		if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode))
			mode |= X_OK;
		if (flags != SESSION_MOUNT_RO)
			mode |= W_OK;
		rv = (int)syscall(SYS_faccessat2, fd, "", mode,
		    AT_EMPTY_PATH | AT_EACCESS);
	}
	as_session_end(&as);
	if (fd == -1) {
		snprintf(errbuf, errlen, "session_mount src " SRC_SAID ": %s",
		    p, strerror(e));
		return (-1);
	}
	if (rv != 0) {
		snprintf(errbuf, errlen, "session_mount src " SRC_SAID ": the "
		    "session's uid %u cannot %s it", p,
		    (unsigned)cfg->run_uid, flags == SESSION_MOUNT_RO ?
		    "read" : "write");
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The user bind mounts, in two steps.  mounts_clone, before the old root is
 * detached: each src cloned from the host through OLD_ROOT (open_tree, as
 * MS_BIND), nosuid, nodev and its read-only flag set on the clone, its type
 * read from the clone.  mounts_place, after the detach and the passwd copies:
 * each clone moved onto its dst's fd (mount_dst_open).  So nothing of the
 * host is reachable while root reads the root's passwd and group, and no dst
 * is resolved by name at the mount.  validate_mounts refused a dst at or
 * under another's, and a reserved one.  fds[] -1 where none.
 */
static int
mounts_clone(const struct session_mount *mounts, int nmounts, int *fds,
    int *isdir, const struct session_config *cfg)
{
	struct mount_attr	attr;
	struct stat		st;
	char			src[SESSION_PATH_MAX], why[256];
	int			i, sfd;

	for (i = 0; i < nmounts; i++)
		fds[i] = -1;
	for (i = 0; i < nmounts; i++) {
		if (snprintf_safe(src, sizeof(src), OLD_ROOT "%s",
		    mounts[i].src) != 0)
			return (-1);
		if ((sfd = mount_src_open(src, mounts[i].flags, cfg, why,
		    sizeof(why))) == -1) {
			warnx("%s", why);
			return (-1);
		}
		memset(&attr, 0, sizeof(attr));
		attr.attr_set = MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV;
		if (mounts[i].flags == SESSION_MOUNT_RO)
			attr.attr_set |= MOUNT_ATTR_RDONLY;
		/* The clone of what the session's walk reached, not a name. */
		fds[i] = open_tree(sfd, "", OPEN_TREE_CLONE |
		    OPEN_TREE_CLOEXEC | AT_EMPTY_PATH);
		(void)close(sfd);
		if (fds[i] == -1 || mount_setattr(fds[i], "",
		    AT_EMPTY_PATH, &attr, sizeof(attr)) != 0 ||
		    fstat(fds[i], &st) != 0) {
			warn("mount: %s", mounts[i].src);
			return (-1);
		}
		isdir[i] = S_ISDIR(st.st_mode);
	}
	return (0);
}

/* Each clone onto its dst; every fd of fds[] closed, placed or not. */
static int
mounts_place(const struct session_mount *mounts, int nmounts, int *fds,
    const int *isdir)
{
	int	i, dfd, rv = 0;

	for (i = 0; i < nmounts; i++) {
		dfd = -1;
		if (rv == 0 && ((dfd = mount_dst_open(mounts[i].dst,
		    isdir[i])) == -1 || move_mount(fds[i], "", dfd, "",
		    MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH) != 0)) {
			warn("mount: %s on %s", mounts[i].src, mounts[i].dst);
			rv = -1;
		}
		if (dfd != -1)
			(void)close(dfd);
		if (fds[i] != -1)
			(void)close(fds[i]);
		fds[i] = -1;
	}
	return (rv);
}

/*
 * Returns 1 if dst is a reserved mount destination that could
 * shadow critical filesystems or reach the host via old root.
 *
 * Two classes:
 *   Sealed: block exact match AND children.  Mounting into
 *           /proc or /dev could shadow security-critical paths.
 *   Tops: block the path and each parent of it, never its
 *          children.  /tmp, /var/tmp and /run are the launcher's
 *          tmpfs, which user mounts are expected to populate (Wayland
 *          sockets, state files); a mount at one, or over it (/var),
 *          would hide it.  /run itself holds the passwd overlay and
 *          the bus.
 *
 */
static int
mount_dst_reserved(const char *dst)
{
	static const char	*sealed[] = {
		"/", "/proc", "/dev", "/sys", OLD_ROOT,
	};
	size_t			 i, len;

	/*
	 * Normalized alone: the kernel resolves /./proc to /proc, so a
	 * "." or ".." part, an empty one (//, a trailing /) would pass the
	 * names below.
	 */
	if (dst[1] != '\0' && !session_path_parts_ok(dst + 1))
		return (1);

	for (i = 0; i < sizeof(sealed) / sizeof(sealed[0]); i++) {
		if (strcmp(dst, sealed[i]) == 0)
			return (1);
		len = strlen(sealed[i]);
		if (len > 1 && strncmp(dst, sealed[i], len) == 0 &&
		    dst[len] == '/')
			return (1);
	}

	for (i = 0; i < N_LAUNCHER_TOPS; i++)
		if (path_at_or_under(launcher_tops[i], dst))
			return (1);
	return (0);
}

/*
 * Drop all capabilities: both phases, for a child that changes no
 * identity between them.  The phases themselves are shared with the
 * guest's PID 1 — see lib/libsession/session_caps.h.
 */
static int
drop_caps(void)
{
	if (session_caps_drop_phase1(0) != 0)
		return (-1);
	return (session_caps_drop_phase2(0));
}

/*
 * A child becomes uid:gid, with these groups and keep's capabilities
 * (session_caps_become), or ends: SESSION_EXIT_CAPS or _SETID says
 * which step refused.
 */
static void
become(uid_t uid, gid_t gid, const gid_t *groups, size_t ngroups,
    uint64_t keep)
{
	switch (session_caps_become(uid, gid, groups, ngroups, keep)) {
	case -1:
		_exit(SESSION_EXIT_CAPS);
	case -2:
		_exit(SESSION_EXIT_SETID);
	}
}

/*
 * Seccomp-BPF syscall filtering.
 *
 * Three filters for three process roles:
 *   relay  — signal relay (intermediate child)
 *   reaper — PID 1 zombie reaper
 *   app    — the target application (browser, etc.)
 *
 * Relay and reaper use SECCOMP_RET_KILL_PROCESS since they should
 * never call anything outside the allowlist.  The app filter uses
 * SECCOMP_RET_ERRNO(EPERM) because browsers probe for syscalls
 * (clone3, io_uring_setup, etc.) and expect graceful failure.
 *
 * The program that installs a list is
 * lib/libsession/seccomp.c, shared with the VMM, and opens every
 * filter with an architecture check that kills on a mismatch and, on
 * x86_64, a rejection of x32 ABI syscall numbers.
 */

/*
 * The relay's and the reaper's filters, and their installers, live in
 * lib/libsession/seccomp_relay.c, the reaper's with what its stop
 * (stop_order.c) reads and signals by, which its test arms as is.
 */

/*
 * App allowlist: the full Wayland + GPU + browser syscall set, and
 * its installer seccomp_app_install(), live in
 * lib/libsession/seccomp_app.c.  It moved there so the guest's own
 * compositor (bin/scrotwmd) — which cannot link this file — can arm
 * the exact same list: inside the VM one filter, inherited across
 * fork and execve, covers the compositor and every client it spawns.
 * The host's VM launcher (below) and the guest arm one census.
 */

int	session_allow_host_rootfs;

/* A container may root on "/": a dev build that allows it (session.h). */
int
session_host_rootfs_ok(void)
{
#ifdef SWM_HOST_ROOTFS
	return (session_allow_host_rootfs);
#else
	return (0);
#endif
}

/*
 * Validate mount entries in a session config.
 */
static int
validate_mounts(const struct session_config *cfg, char *errbuf, size_t errlen)
{
	int	i, j;

	for (i = 0; i < cfg->nmounts; i++) {
		if (cfg->mounts[i].src == NULL ||
		    cfg->mounts[i].src[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] src is empty", i);
			return (-1);
		}
		if (cfg->mounts[i].src[0] != '/') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] src must be absolute: %s",
				    i, cfg->mounts[i].src);
			return (-1);
		}
		if (cfg->mounts[i].src[1] != '\0' &&
		    !session_path_parts_ok(cfg->mounts[i].src + 1)) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] src has an empty, \".\" or "
				    "\"..\" part: %s", i, cfg->mounts[i].src);
			return (-1);
		}
		if (cfg->mounts[i].dst == NULL ||
		    cfg->mounts[i].dst[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst is empty", i);
			return (-1);
		}
		if (cfg->mounts[i].dst[0] != '/') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst must be absolute: %s",
				    i, cfg->mounts[i].dst);
			return (-1);
		}
		if (cfg->mounts[i].flags != SESSION_MOUNT_RW &&
		    cfg->mounts[i].flags != SESSION_MOUNT_RO) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] invalid flags: %d",
				    i, cfg->mounts[i].flags);
			return (-1);
		}
		if (mount_dst_reserved(cfg->mounts[i].dst)) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "mount[%d] dst is reserved: %s",
				    i, cfg->mounts[i].dst);
			return (-1);
		}
		/*
		 * No dst at or under another's: a mount stacked on one, or
		 * made through one, resolves in the earlier bind's src -- a
		 * host dir -- not in the root the launcher checked.
		 */
		for (j = 0; j < i; j++) {
			if (path_at_or_under(cfg->mounts[i].dst,
			    cfg->mounts[j].dst) ||
			    path_at_or_under(cfg->mounts[j].dst,
			    cfg->mounts[i].dst)) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen,
					    "mount[%d] dst %s: at or under "
					    "mount[%d]'s %s", i,
					    cfg->mounts[i].dst, j,
					    cfg->mounts[j].dst);
				return (-1);
			}
		}
	}

	return (0);
}

/*
 * Validate session name characters.  Names are used as directory
 * names in the cgroup hierarchy — reject anything that could
 * allow path traversal.
 */
static int
validate_session_name(const char *name)
{
	const char	*p;

	if (name == NULL)
		return (-1);

	/* Reject names starting with '.' (covers "." and ".."). */
	if (name[0] == '.')
		return (-1);

	/*
	 * Reject slashes (name must be a single path component) and
	 * control characters: a name reaches the launcher's record on a
	 * shared stream, so a line break would forge a record line — the
	 * same discipline vm_path_check applies to paths.  This runs on
	 * the launch path (container and privsep), where the wire's
	 * session_name_valid is also ahead of it; both refuse control
	 * characters so neither leans on the other.  The none driver
	 * validates no name: it runs in the compositor's own process,
	 * with no trust boundary to forge a line across.
	 */
	for (p = name; *p != '\0'; p++) {
		/*
		 * '/' and control characters forge a path or a record line.
		 * ':' forges a field: the name is written into /etc/passwd
		 * and /etc/group (session_user_ensure), where a colon shifts
		 * the following fields -- "foo:x:0:0::/" would map a login to
		 * uid 0.  Refuse it with the same discipline.
		 */
		if (*p == '/' || *p == ':' ||
		    (unsigned char)*p < 0x20 || *p == 0x7f)
			return (-1);
	}

	return (0);
}

/*
 * One of a VM's paths: absent, or absolute, bounded, and free of
 * control characters — the launcher says the path in its record, so
 * a path may not carry a line break that would write the record's
 * next line.  High bytes (0x80-0xFF) pass: a UTF-8 path is
 * legitimate and cannot forge a line.
 */
static int
vm_path_check(const char *what, const char *path, char *errbuf, size_t errlen)
{
	const char	*p;

	if (path == NULL)
		return (0);
	if (path[0] != '/') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "%s path must be absolute", what);
		return (-1);
	}
	if (strlen(path) >= SESSION_PATH_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "%s path too long", what);
		return (-1);
	}
	for (p = path; *p != '\0'; p++) {
		if ((unsigned char)*p < 0x20 || *p == 0x7f) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "%s path has control characters", what);
			return (-1);
		}
	}
	return (0);
}

/*
 * A VM's files, as named: only a VM has them, an initramfs rides on
 * a kernel, and each path passes vm_path_check.  The one check both
 * the validator and the opener make, so a launcher that never
 * validates refuses the same configs.
 */
static int
vm_files_check(const struct session_config *cfg, char *errbuf, size_t errlen)
{
	if (cfg->kind != SESSION_KIND_VM && (cfg->kernel_path != NULL ||
	    cfg->initrd_path != NULL || cfg->disk_path != NULL)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "only a vm session takes a kernel, initramfs or disk");
		return (-1);
	}
	if (cfg->initrd_path != NULL && cfg->kernel_path == NULL) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "an initramfs needs a kernel");
		return (-1);
	}
	/*
	 * A VM's name is also its guest's user and home directory
	 * (session_uid): held to what a user name and one path
	 * component can be, on both launch paths, like the paths.
	 */
	if (cfg->kind == SESSION_KIND_VM && !session_user_ok(cfg->name)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "a vm session's name must fit "
			    "a user and a home directory: 1-%d of "
			    "[A-Za-z0-9._-], not starting with - or .",
			    SESSION_USER_MAX);
		return (-1);
	}
	if (vm_path_check("kernel", cfg->kernel_path, errbuf, errlen) != 0 ||
	    vm_path_check("initrd", cfg->initrd_path, errbuf, errlen) != 0 ||
	    vm_path_check("disk", cfg->disk_path, errbuf, errlen) != 0)
		return (-1);
	return (0);
}

/*
 * Whether id is a real user or group on this host: "user", "group", or
 * NULL for neither (session.h).
 */
const char *
session_id_real(uid_t id)
{
	if (getpwuid(id) != NULL)
		return ("user");
	if (getgrgid((gid_t)id) != NULL)
		return ("group");
	return (NULL);
}

int
session_uid_own(uid_t uid, const char *who, char *errbuf, size_t errlen)
{
	const char	*real;

	if ((real = session_id_real(uid)) == NULL)
		return (0);
	(void)snprintf(errbuf, errlen, "%s's uid %u is a real %s", who,
	    (unsigned)uid, real);
	return (-1);
}

int
session_monitor_vm_config(struct session_config *cfg, const char *name,
    const char *daemon, uid_t uid, const char *who, uint64_t ram,
    uint64_t vmm_mem, char *errbuf, size_t errlen)
{
	if (session_uid_own(uid, who, errbuf, errlen) != 0)
		return (-1);
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = name;
	cfg->rootfs = "/";		/* a VM never pivots */
	cfg->daemon_path = daemon;
	cfg->kind = SESSION_KIND_VM;
	cfg->net = SESSION_NET_NONE;
	cfg->seccomp = SESSION_SECCOMP_BASIC;
	cfg->session_uid = uid;
	cfg->run_uid = uid;
	cfg->run_gid = uid;
	cfg->vm_ram = ram;
	cfg->cg_mem_max = ram + vmm_mem;
	cfg->bus_fd = -1;		/* the launch makes it, or none */
	return (0);
}

void
session_kill_once(pid_t pid, int *killed)
{
	if (pid > 0 && !*killed) {
		(void)kill(pid, SIGKILL);
		*killed = 1;
	}
}

/*
 * Whether id is the session's own account: the user and the group at id
 * both named name, the user's group id, its comment the install's mark
 * (SESSION_ACCOUNT_GECOS).  An install names its sessions' uids on the
 * host so their files show a name.  1 or 0.
 */
static int
session_id_named(uid_t id, const char *name)
{
	struct passwd	*pw;
	struct group	*gr;

	if (name == NULL || (pw = getpwuid(id)) == NULL ||
	    (gr = getgrgid((gid_t)id)) == NULL)
		return (0);
	return (strcmp(pw->pw_name, name) == 0 && pw->pw_gid == (gid_t)id &&
	    pw->pw_gecos != NULL &&
	    strcmp(pw->pw_gecos, SESSION_ACCOUNT_GECOS) == 0 &&
	    strcmp(gr->gr_name, name) == 0);
}

int
session_uid_ok(uid_t uid, const char *name, int kind, const uid_t *taken,
    size_t ntaken, char *errbuf, size_t errlen)
{
	const char	*real;
	size_t		 i;

	if ((kind == SESSION_KIND_VM || kind == SESSION_KIND_CONTAINER) &&
	    uid == 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "session_uid is required "
			    "for an isolated session");
		return (-1);
	}
	if (uid == 0)			/* a plain daemon may run without one */
		return (0);
	if (session_id_range_check("session_uid", "user", uid,
	    SESSION_UID_FLOOR, errbuf, errlen) != 0)
		return (-1);
	/*
	 * run_gid is set to this number too, so it must not name a real
	 * group either -- a uid that clears passwd can still collide with
	 * a host group (LDAP/AD RID maps land above the floor), and a
	 * setgid into it would reach that group's files.  The one exception
	 * is the session's own account (session_id_named): its files are
	 * the session's.
	 */
	if ((real = session_id_real(uid)) != NULL &&
	    !session_id_named(uid, name)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "session_uid %u is a real %s", (unsigned)uid, real);
		return (-1);
	}
	for (i = 0; i < ntaken; i++)
		if (taken[i] == uid) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "session_uid %u is already in use",
				    (unsigned)uid);
			return (-1);
		}
	return (0);
}

/* The next wait after one more end in a row (session.h). */
uint64_t
session_backoff(unsigned *fails, uint64_t base, uint64_t max)
{
	uint64_t	wait;

	if (*fails < SESSION_BACKOFF_FAILS_MAX)
		(*fails)++;
	wait = base << (*fails - 1);
	return (wait > max ? max : wait);
}

void
session_restart_end(struct session_restart *r, uint64_t now, uint64_t base,
    uint64_t max)
{
	uint64_t	wait;

	wait = session_backoff(&r->fails, base, max);
	r->next_ms = now + wait;
	r->at_cap = wait >= max;
}

void
session_restart_lived(struct session_restart *r)
{
	r->fails = 0;
	r->at_cap = 0;
	r->cap_said = 0;
}

int
session_restart_capped(struct session_restart *r)
{
	if (!r->at_cap || r->cap_said)
		return (0);
	r->cap_said = 1;
	return (1);
}

uint64_t
session_restart_due_ms(const struct session_restart *r, uint64_t now)
{
	return (now >= r->next_ms ? 0 : r->next_ms - now);
}

int
session_runs_as_own_uid(int kind, uid_t session_uid)
{
	/*
	 * A container and a vm's host-side VMM each run as their own
	 * session_uid; that is the flip.  A vm can flip because everything
	 * it touches -- the disk, kernel, initrd, bus, share and /dev/kvm
	 * -- arrives as an already-open fd; its root is empty
	 * (setup_vmm_root).  A plain daemon runs as the compositor.
	 */
	return ((kind == SESSION_KIND_CONTAINER || kind == SESSION_KIND_VM) &&
	    session_uid != 0);
}

/*
 * Is cfg the one shape a rescue session takes: bus mode (no argv), the
 * agent, an image, no share, and at most the read-only resolver bind?  1
 * or 0.
 */
static int
rescue_pinned(const struct session_config *cfg)
{
	const struct session_mount	*m = &cfg->mounts[0];

	if (cfg->argv != NULL || cfg->share || cfg->image == NULL ||
	    cfg->image[0] == '\0' || cfg->daemon_path == NULL ||
	    strcmp(cfg->daemon_path, SESSION_AGENT_PATH) != 0)
		return (0);
	if (cfg->nmounts > 1 || (cfg->nmounts == 1 &&
	    (m->src == NULL || m->dst == NULL ||
	    strcmp(m->src, SESSION_RESOLV_PATH) != 0 ||
	    strcmp(m->dst, SESSION_RESOLV_PATH) != 0 ||
	    m->flags != SESSION_MOUNT_RO)))
		return (0);
	return (1);
}

int
session_rescue_ok(struct session_config *cfg, const char *rescue,
    char *errbuf, size_t errlen)
{
	cfg->rescue = 0;
	if (rescue == NULL || rescue[0] == '\0')
		return (0);
	if (cfg->kind != SESSION_KIND_CONTAINER || cfg->name == NULL ||
	    strcmp(cfg->name, rescue) != 0) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen, "a rescue world runs "
			    "its rescue session alone");
		return (-1);
	}
	/*
	 * What runs as root is not the compositor's to choose: its agent in
	 * bus mode, on its own image (keyed under its own master), with the
	 * resolver bind alone; setup_rescue keeps anything the compositor
	 * writes out of its view.  The compositor still owns rescue's keyboard
	 * and screen.
	 */
	if (!rescue_pinned(cfg)) {
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen, "a rescue session is "
			    "its agent on its own image, and nothing more");
		return (-1);
	}
	cfg->rescue = 1;
	cfg->run_uid = 0;
	cfg->run_gid = 0;
	cfg->seccomp = SESSION_SECCOMP_NONE;
	cfg->net = SESSION_NET_HOST;
	return (0);
}

int
session_pin_line(const char *key, const char *sel, const char *val,
    void *arg)
{
	struct session_pins	*p = arg;
	char			*dst = NULL, *end;
	unsigned long		 u;
	size_t			 i;

	if (strncasecmp(key, "session_", 8) != 0 || sel == NULL)
		return (0);
	for (i = 0; i < p->n && strcasecmp(p->pin[i].name, sel) != 0; i++)
		;
	if (i == p->n && (i == SESSION_PINS_MAX || strlcpy(p->pin[p->n++].name,
	    sel, SESSION_NAME_MAX) >= SESSION_NAME_MAX)) {
		p->bad = 1;
		return (0);
	}
	if (strcasecmp(key, "session_image") == 0)
		dst = p->pin[i].image;
	else if (strcasecmp(key, "session_home") == 0)
		dst = p->pin[i].home;
	else if (strcasecmp(key, "session_uid") == 0) {
		/* strtoul's ERANGE is ULONG_MAX: no uid. */
		u = strtoul(val, &end, 10);
		if (end == val || *end != '\0' || u >= (uid_t)-1)
			p->bad = 1;
		p->pin[i].uid = (uid_t)u;
	} else if (strcasecmp(key, "session_share") == 0)
		p->pin[i].share = atoi(val) != 0;	/* as the compositor */
	else if (strcasecmp(key, "session_isolation") == 0)
		p->pin[i].kind = strcasecmp(val, "vm") == 0 ? SESSION_KIND_VM :
		    strcasecmp(val, "container") == 0 ? SESSION_KIND_CONTAINER :
		    SESSION_KIND_DAEMON;	/* as the compositor reads it */
	else if (strcasecmp(key, "session_class") == 0)	/* as above */
		p->pin[i].sclass = strcasecmp(val, "template") == 0 ?
		    SESSION_CLASS_TEMPLATE : strcasecmp(val, "disposable") ==
		    0 ? SESSION_CLASS_DISPOSABLE : SESSION_CLASS_NONE;
	if (dst != NULL && strlcpy(dst, val, SESSION_PATH_MAX) >=
	    SESSION_PATH_MAX)
		p->bad = 1;
	return (0);
}

/*
 * The length of the name a launch's pin has: a disposable's start,
 * shape-N, its shape's, the name before the dash and the count; any other
 * launch's, its own.  0 for a start not named so.
 */
static size_t
pin_name_len(const struct session_config *cfg)
{
	const char	*dash;
	size_t		 i;

	if (cfg->sclass != SESSION_CLASS_DISPOSABLE)
		return (strlen(cfg->name));
	if ((dash = strrchr(cfg->name, '-')) == NULL || dash == cfg->name ||
	    dash[1] == '\0')
		return (0);
	for (i = 1; dash[i] != '\0'; i++)
		if (dash[i] < '0' || dash[i] > '9')
			return (0);
	return ((size_t)(dash - cfg->name));
}

int
session_pin_ok(const struct session_config *cfg,
    const struct session_pins *p, char *errbuf, size_t errlen)
{
	size_t	i, len;
	int	disp;

	if (!p->armed)
		return (0);
	disp = cfg->sclass == SESSION_CLASS_DISPOSABLE;
	len = cfg->name != NULL ? pin_name_len(cfg) : 0;
	for (i = 0; !p->bad && len > 0 && i < p->n; i++)
		if (strncasecmp(p->pin[i].name, cfg->name, len) == 0 &&
		    p->pin[i].name[len] == '\0' &&
		    p->pin[i].sclass == cfg->sclass &&
		    strcmp(p->pin[i].image, cfg->image != NULL ? cfg->image :
		    "") == 0 && strcmp(p->pin[i].home, cfg->home != NULL ?
		    cfg->home : "") == 0 && (disp ? p->pin[i].uid == 0 &&
		    p->pin[i].kind == SESSION_KIND_VM : p->pin[i].uid ==
		    cfg->session_uid) && p->pin[i].share == (cfg->share != 0))
			return (0);
	if (errbuf != NULL)
		(void)snprintf(errbuf, errlen, "a session only as the sealed "
		    "config names it: its class, image, home, uid and share; "
		    "a disposable as its shape");
	return (-1);
}

int
session_share_peers(struct session_config *cfg, const struct session_pins *p,
    char *errbuf, size_t errlen)
{
	size_t	i, off = 0;
	int	n;

	cfg->share_peers[0] = '\0';
	if (!cfg->share || !p->armed)
		return (0);
	for (i = 0; i < p->n; i++) {
		if (!p->pin[i].share)
			continue;
		if ((n = snprintf(cfg->share_peers + off,
		    sizeof(cfg->share_peers) - off, "%s%s:%u", off ? "," : "",
		    p->pin[i].name, (unsigned)p->pin[i].uid)) < 0 ||
		    (size_t)n >= sizeof(cfg->share_peers) - off)
			break;
		off += (size_t)n;
	}
	/* The one list the VMM and the guest take, or none. */
	if (i < p->n || !session_peers_ok(cfg->share_peers)) {
		cfg->share_peers[0] = '\0';
		if (errbuf != NULL)
			(void)snprintf(errbuf, errlen, "the share's sessions: "
			    "a bad name or uid, or more than fit");
		return (-1);
	}
	return (0);
}

/*
 * A VM the monitor makes for itself: the trunk, the gfx VM, the screen
 * VM.  Its uid is below the floor, kept for it; it boots its own
 * signed image; its guest has no user.  1 or 0.
 */
static int
monitor_vm(const struct session_config *cfg)
{
	return (cfg->net == SESSION_NET_TRUNK || cfg->gfxvm || cfg->backup ||
	    cfg->devvm || cfg->diskvm ||
	    (cfg->screen && cfg->kind == SESSION_KIND_VM));
}

/* A file's length from its descriptor, 0 for none. */
static uint64_t
fd_len(int fd)
{
	struct stat	st;

	if (fd <= 0 || fstat(fd, &st) != 0 || st.st_size < 0)
		return (0);
	return ((uint64_t)st.st_size);
}

uint64_t
session_mem_max(const struct session_config *cfg)
{
	if (!monitor_vm(cfg))
		return (cfg->cg_mem_max);
	return (cfg->cg_mem_max + fd_len(cfg->kernel_fd) +
	    fd_len(cfg->initrd_fd));
}

/*
 * A gfx VM slot's name, GFXVM_SLOT_NAME and one digit, 1 to
 * GFXVM_GFX_UIDS: the slot, or 0 for any other name.
 */
static int
gfxvm_slot_of(const char *name)
{
	size_t	n = strlen(GFXVM_SLOT_NAME);

	if (name == NULL || strncmp(name, GFXVM_SLOT_NAME, n) != 0 ||
	    name[n] < '1' || name[n] > '0' + (int)GFXVM_GFX_UIDS ||
	    name[n + 1] != '\0')
		return (0);
	return (name[n] - '0');
}

/* Whether cfg breaks the gfx VM role's rules (session_config_validate). */
static int
gfxvm_role_bad(const struct session_config *cfg)
{
	unsigned	s, k, ny = 0;
	int		slot = gfxvm_slot_of(cfg->name);

	for (s = 0; s < GFXVM_GFX_UIDS; s++) {
		for (k = 0; k < 3; k++)
			if (cfg->gfxvm_y[s][k] != 0 &&
			    (cfg->gfxvm_y[s][k] <= STDERR_FILENO ||
			    cfg->gfxvm_y[s][0] == 0))
				return (1);
		ny += cfg->gfxvm_y[s][0] != 0;
	}
	if (!cfg->gfxvm)
		return (cfg->gfxvm_ctl != 0 || ny != 0 || slot != 0 ||
		    strcmp(cfg->name, GFXVM_NAME) == 0 ||
		    cfg->session_uid == GFXVM_VMM_UID ||
		    (cfg->session_uid >= GFXVM_GFX_UID_BASE &&
		    cfg->session_uid < GFXVM_GFX_UID_BASE + GFXVM_GFX_UIDS));
	if (cfg->kind == SESSION_KIND_GFX)
		return (slot == 0 || cfg->gfxvm_ctl != 0 || ny != 0 ||
		    cfg->vm_gpu == NULL || strcmp(cfg->vm_gpu, "nctx") != 0 ||
		    cfg->session_uid != GFXVM_GFX_UID(slot));
	return (cfg->kind != SESSION_KIND_VM ||
	    strcmp(cfg->name, GFXVM_NAME) != 0 ||
	    cfg->session_uid != GFXVM_VMM_UID ||
	    cfg->run_uid != GFXVM_VMM_UID || cfg->run_gid != GFXVM_VMM_UID ||
	    cfg->gfxvm_ctl <= STDERR_FILENO ||
	    (ny != 0 && ny != GFXVM_GFX_UIDS) ||
	    cfg->net != SESSION_NET_NONE || cfg->kernel_path != NULL ||
	    cfg->initrd_path != NULL || cfg->disk_path != NULL ||
	    cfg->image != NULL || cfg->share || cfg->vm_gpu != NULL ||
	    cfg->gfx_fd != 0 || cfg->gfx_end != 0 || cfg->vfio_group[0] != 0 ||
	    cfg->vfio_container != 0 || cfg->backup || cfg->rescue ||
	    cfg->devvm);
}

/*
 * A disk VM's name and ids a slot's: DISKVM_NAME and the slot, its uid
 * and gid DISKVM_UID of it (session_config_validate).
 */
static int
diskvm_name_ok(const struct session_config *cfg)
{
	char		name[DISKVM_NAME_MAX];
	unsigned	slot;

	for (slot = 0; slot < DISKVM_UIDS; slot++) {
		(void)snprintf(name, sizeof(name), "%s%u", DISKVM_NAME, slot);
		if (strcmp(cfg->name, name) == 0)
			return (cfg->session_uid == DISKVM_UID(slot) &&
			    cfg->run_uid == DISKVM_UID(slot) &&
			    cfg->run_gid == DISKVM_UID(slot));
	}
	return (0);
}

/* Whether cfg breaks the screen VM role's rules (session_config_validate). */
static int
screen_role_bad(const struct session_config *cfg)
{
	if (!cfg->screen)
		return (cfg->gfx_import != 0 ||
		    strcmp(cfg->name, SCREEN_NAME) == 0 ||
		    strcmp(cfg->name, SCREEN_GFX_NAME) == 0 ||
		    cfg->session_uid == SCREEN_UID ||
		    cfg->session_uid == SCREEN_GFX_UID);
	if (cfg->gfxvm || cfg->backup || cfg->rescue || cfg->devvm)
		return (1);
	if (cfg->kind == SESSION_KIND_GFX)
		return (strcmp(cfg->name, SCREEN_GFX_NAME) != 0 ||
		    cfg->session_uid != SCREEN_GFX_UID ||
		    cfg->vm_gpu == NULL || strcmp(cfg->vm_gpu, "nctx") != 0 ||
		    cfg->gfx_frame == 0 || cfg->gfx_import <= STDERR_FILENO ||
		    cfg->gfx_import == cfg->gfx_fd ||
		    cfg->gfx_import == cfg->gfx_frame);
	/*
	 * Its VMM.  Its gfx_import, once launched, is the compositor's end,
	 * which the VMM is never given (session_bus_fds).
	 */
	return (cfg->kind != SESSION_KIND_VM ||
	    strcmp(cfg->name, SCREEN_NAME) != 0 ||
	    cfg->session_uid != SCREEN_UID || cfg->run_uid != SCREEN_UID ||
	    cfg->run_gid != SCREEN_UID || cfg->vm_gpu == NULL ||
	    strcmp(cfg->vm_gpu, "nctx") != 0 ||
	    cfg->net != SESSION_NET_NONE || cfg->kernel_path != NULL ||
	    cfg->initrd_path != NULL || cfg->disk_path != NULL ||
	    cfg->image != NULL || cfg->share || cfg->vfio_group[0] != 0 ||
	    cfg->vfio_container != 0);
}

/*
 * The VFIO groups in cfg, packed from the first: each above stdio and
 * none the container or another.  Their count, or -1.
 */
static int
vfio_groups(const struct session_config *cfg)
{
	int	i, j, n;

	for (n = 0; n < SESSION_VFIO_GROUPS && cfg->vfio_group[n] != 0; n++)
		;
	for (i = n; i < SESSION_VFIO_GROUPS; i++)
		if (cfg->vfio_group[i] != 0)
			return (-1);
	for (i = 0; i < n; i++) {
		if (cfg->vfio_group[i] <= STDERR_FILENO ||
		    cfg->vfio_group[i] == cfg->vfio_container)
			return (-1);
		for (j = 0; j < i; j++)
			if (cfg->vfio_group[j] == cfg->vfio_group[i])
				return (-1);
	}
	return (n);
}

int
session_config_validate(const struct session_config *cfg,
    char *errbuf, size_t errlen)
{
	struct group	*gr;
	int		 rm, image, ng;

	if (cfg == NULL) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "config is NULL");
		return (-1);
	}

	if (cfg->name == NULL || cfg->name[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "name is empty");
		return (-1);
	}

	if (strlen(cfg->name) >= SESSION_NAME_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "name too long");
		return (-1);
	}

	/*
	 * The trunk (the monitor's own net VM) and a NIC measure's scratch
	 * VM are the sessions whose name, uid and net mode no config can
	 * give: each name outside the wire's grammar (session_name_valid),
	 * each uid below the floor.  All three are checked here as one, so
	 * none passes alone, nor one's name with the other's uid.
	 */
	if (cfg->net == SESSION_NET_TRUNK &&
	    (cfg->kind != SESSION_KIND_VM ||
	    !((strcmp(cfg->name, NET_TRUNK_NAME) == 0 &&
	    cfg->session_uid == NET_TRUNK_UID) ||
	    (strcmp(cfg->name, NET_NICM_NAME) == 0 &&
	    cfg->session_uid == NET_NICM_UID)))) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "net trunk is the monitor's "
			    "net VM alone");
		return (-1);
	}
	if (validate_session_name(cfg->name) != 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "name contains invalid characters");
		return (-1);
	}

	/*
	 * An encrypted session image IS the backing store, a container's or
	 * a VM's: the root comes from the decrypted block device, not a
	 * directory, so rootfs is ignored and not required, and one named
	 * beside a real rootfs (anything but a VM's "/" placeholder) says
	 * two places the root comes from.  It is the VM's disk, so it
	 * excludes disk_path and the VM's other files: both set,
	 * session_vm_files_open would open the decrypted node into disk_fd
	 * and let disk_path overwrite it.  And a template's crash-dirty
	 * mark is an xattr on its disk's inode, which an image's node,
	 * mknod'd fresh every boot, has not.
	 */
	image = cfg->image != NULL && cfg->image[0] != '\0';
	if (image && !session_image_path_valid(cfg->image)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "session_image must be %s/<label>: "
			    "[A-Za-z0-9._-] parts, none \".\" or \"..\"",
			    SESSION_IMAGE_ROOT);
		return (-1);
	}
	if (image && cfg->kind != SESSION_KIND_CONTAINER &&
	    cfg->kind != SESSION_KIND_VM) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "image is for container or vm sessions");
		return (-1);
	}
	if (image && cfg->rootfs != NULL && cfg->rootfs[0] != '\0' &&
	    strcmp(cfg->rootfs, "/") != 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "image and rootfs are mutually exclusive");
		return (-1);
	}
	if (image && ((cfg->disk_path != NULL && cfg->disk_path[0] != '\0') ||
	    (cfg->kernel_path != NULL && cfg->kernel_path[0] != '\0') ||
	    (cfg->initrd_path != NULL && cfg->initrd_path[0] != '\0'))) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "image excludes disk_path/kernel/initrd");
		return (-1);
	}
	if (image && cfg->sclass == SESSION_CLASS_TEMPLATE) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "image sessions cannot be templates");
		return (-1);
	}
	/*
	 * The world's home image: an image of its own, for a container
	 * rooted on an image, where it is mounted into the read-only root.
	 * A VM's home lives inside its own image.
	 */
	if (cfg->home != NULL && cfg->home[0] != '\0') {
		if (!session_image_path_valid(cfg->home)) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "session_home must be %s/<label>",
				    SESSION_IMAGE_ROOT);
			return (-1);
		}
		if (image && strcmp(cfg->home, cfg->image) == 0) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "home is an image of its own, not the "
				    "root's");
			return (-1);
		}
		if (cfg->kind != SESSION_KIND_CONTAINER || !image) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "home is for a container rooted on an "
				    "image");
			return (-1);
		}
	}
	if (!image) {
		if (cfg->rootfs == NULL || cfg->rootfs[0] == '\0') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "rootfs is empty");
			return (-1);
		}

		if (cfg->rootfs[0] != '/') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "rootfs must be absolute");
			return (-1);
		}

		if (strlen(cfg->rootfs) >= SESSION_PATH_MAX) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "rootfs path too long");
			return (-1);
		}

		/*
		 * A container's or a daemon's root is root's:
		 * SESSION_ROOTS_ROOT "/" and one label.  "/" is a daemon's --
		 * no isolation: it runs on the host's root (driver_none),
		 * which the privsep monitor refuses anyway -- and a
		 * container's only in a dev build that allows it (the tests).
		 * A VM never pivots, nor a vmm-gfx: its rootfs is a
		 * placeholder.  The tree is checked from the pin at launch
		 * (session_rootfs_ok).
		 */
		if (cfg->kind != SESSION_KIND_VM &&
		    cfg->kind != SESSION_KIND_GFX &&
		    !(strcmp(cfg->rootfs, "/") == 0 ?
		    cfg->kind == SESSION_KIND_DAEMON ||
		    session_host_rootfs_ok() :
		    session_store_path_valid(SESSION_ROOTS_ROOT, cfg->rootfs))) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "session_rootfs "
				    "must be %s/<label>: one [A-Za-z0-9._-] "
				    "part, not \".\" or \"..\"",
				    SESSION_ROOTS_ROOT);
			return (-1);
		}
	}

	if (cfg->daemon_path == NULL || cfg->daemon_path[0] == '\0') {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "daemon_path is empty");
		return (-1);
	}
	if (vm_path_check("daemon", cfg->daemon_path, errbuf, errlen) != 0)
		return (-1);

	/*
	 * The environment, whether or not the caller named an argv: a
	 * bus session takes no argv and still carries session_env, so
	 * gating these on argv left the one kind that always uses the
	 * bus with no bound on nenvp at all.
	 */
	if (cfg->nenvp < 0 || cfg->nenvp > SESSION_ENV_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "nenvp out of range: %d", cfg->nenvp);
		return (-1);
	}
	{
		int	ei;

		for (ei = 0; ei < cfg->nenvp; ei++) {
			if (cfg->envp[ei] == NULL) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen,
					    "envp[%d] is NULL", ei);
				return (-1);
			}
		}
	}

	if (cfg->net < SESSION_NET_NONE || cfg->net > SESSION_NET_TRUNK) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "invalid net policy: %d",
			    cfg->net);
		return (-1);
	}
	/*
	 * A nat or a switch path reaches what its reach says: guest, lan or
	 * full, never none.
	 */
	if ((cfg->net == SESSION_NET_NAT || cfg->net == SESSION_NET_SWITCH) &&
	    (cfg->reach < SESSION_REACH_GUEST ||
	    cfg->reach > SESSION_REACH_FULL)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "invalid reach: %d",
			    cfg->reach);
		return (-1);
	}
	/*
	 * A tap or a port is a VM's guest network; it means nothing for a
	 * process session, whose isolation is namespaces, not a virtio NIC --
	 * but a container's nat, or its switch: its tap in its netns, the
	 * switch's port, where the monitor puts it there
	 * (net_trunk_nat_path); never the dom0's tap.
	 */
	if (session_net_vm_nic(cfg->net) && cfg->kind != SESSION_KIND_VM &&
	    !(cfg->kind == SESSION_KIND_CONTAINER &&
	    (cfg->net == SESSION_NET_NAT || cfg->net == SESSION_NET_SWITCH))) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "net %s is only valid for a VM%s session",
			    session_net_nic_name(cfg->net),
			    cfg->net == SESSION_NET_TRUNK ? "" :
			    " or a container");
		return (-1);
	}
	/*
	 * A nat VM's /30 is indexed by its session_nat_index, so it must fit
	 * the index space -- caught here with a clear message rather than as
	 * a cryptic failure at launch.  A container's nat is a path the monitor
	 * picks: on the switch its tag's, on byol its uid's, judged where the
	 * uid indexes it (session_net_open).  A switch guest's is its tag's.
	 */
	if (cfg->net == SESSION_NET_NAT && cfg->kind == SESSION_KIND_VM &&
	    session_nat_index(cfg->session_uid) >= NET_TAP_MAX_INDEX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "session_uid %lu is too large for %s networking",
			    (unsigned long)cfg->session_uid,
			    session_net_nic_name(cfg->net));
		return (-1);
	}

	if (cfg->nmounts < 0 || cfg->nmounts > SESSION_MOUNTS_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "nmounts out of range: %d",
			    cfg->nmounts);
		return (-1);
	}
	/*
	 * A container's nat is its gateway as its resolver: no mount of
	 * the compositor's takes /etc/resolv.conf from it, or the /etc
	 * above it, or the /run its file is made in (or where a
	 * resolv.conf link points) -- nor anything under /run, which the
	 * launcher writes in as root.
	 */
	if (cfg->kind == SESSION_KIND_CONTAINER &&
	    (cfg->net == SESSION_NET_NAT || cfg->net == SESSION_NET_SWITCH))
		for (rm = 0; rm < cfg->nmounts; rm++)
			if (cfg->mounts[rm].dst != NULL &&
			    (strcmp(cfg->mounts[rm].dst, "/etc") == 0 ||
			    strcmp(cfg->mounts[rm].dst, "/etc/resolv.conf") ==
			    0 || strcmp(cfg->mounts[rm].dst, "/run") == 0 ||
			    strncmp(cfg->mounts[rm].dst, "/run/", 5) == 0)) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen, "a nat "
					    "container's resolver is its "
					    "gateway: no mount on %s",
					    cfg->mounts[rm].dst);
				return (-1);
			}

	/*
	 * Identity change: run_gid must be set when run_uid is set.
	 * Leaving run_gid at 0 would keep gid root.
	 */
	if (cfg->run_uid != 0 && cfg->run_gid == 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "run_gid must be set when run_uid is set");
		return (-1);
	}

	/*
	 * session_uid, said not folded.  An isolated session -- a
	 * container or a vm -- needs one, and any value given must clear
	 * the floor and stay below (uid_t)-1.  The monitor re-checks it
	 * authoritatively (unique, not in passwd) in session_uid_ok.  The
	 * trunk's and a vmm-gfx's are below the floor, each checked as its
	 * own, so for them the floor is 1.
	 */
	if ((cfg->kind == SESSION_KIND_VM ||
	    cfg->kind == SESSION_KIND_CONTAINER) &&
	    cfg->session_uid < SESSION_UID_FLOOR && !monitor_vm(cfg)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "an isolated session needs session_uid at or "
			    "above %u", SESSION_UID_FLOOR);
		return (-1);
	}
	if (cfg->session_uid != 0 && session_id_range_check("session_uid",
	    "user", cfg->session_uid, cfg->kind == SESSION_KIND_GFX ||
	    monitor_vm(cfg) ? 1 : SESSION_UID_FLOOR, errbuf, errlen) != 0)
		return (-1);

	/*
	 * The share is opt-in.  When on, it names one directory to bind at
	 * /share (a container) or serve over virtio-fs (a vm) and one group
	 * that owns it.  A daemon has no share; the dir is absolute and
	 * bounded; the group clears the same floor as a session_uid so it
	 * cannot be a system group.  The monitor opens and validates the dir
	 * itself (owner, mode, setgid) at launch -- a stat here would be a
	 * TOCTOU against the compositor's word.
	 */
	if (cfg->share) {
		if (cfg->kind != SESSION_KIND_CONTAINER &&
		    cfg->kind != SESSION_KIND_VM) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "the share is only for a container or vm "
				    "session");
			return (-1);
		}
		if (cfg->share_dir == NULL || cfg->share_dir[0] != '/') {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "the share needs share_dir, an absolute "
				    "path");
			return (-1);
		}
		if (strlen(cfg->share_dir) >= SESSION_PATH_MAX) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "share_dir is longer than %d",
				    SESSION_PATH_MAX);
			return (-1);
		}
		if (session_id_range_check("share_gid", "group", cfg->share_gid,
		    SESSION_UID_FLOOR, errbuf, errlen) != 0)
			return (-1);
		/*
		 * The sharers' group must be a bare number that names no
		 * real host group -- the same gate session_uid_ok puts on
		 * the uid.  The floor is a denylist, not proof the gid is
		 * synthetic: LDAP/AD RID maps land above it, and setgroups
		 * would then give the session that real group's files.  The
		 * one exception is a group named SESSION_SHARE_HOST_GROUP,
		 * made for the share alone: its files are the share's.
		 */
		gr = getgrgid((gid_t)cfg->share_gid);
		if (gr != NULL &&
		    strcmp(gr->gr_name, SESSION_SHARE_HOST_GROUP) != 0) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "share_gid %u is a real group",
				    (unsigned)cfg->share_gid);
			return (-1);
		}
	}

	/*
	 * A template updates a shared disk image under the monitor's
	 * one-writer lock, so it is a vm (an image is a vm's disk) and it
	 * names that image with session_disk.  resume, which clears a
	 * crash-dirty template, means nothing without one.
	 */
	if (cfg->sclass == SESSION_CLASS_TEMPLATE) {
		if (cfg->kind != SESSION_KIND_VM) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "the template class is only for a vm session");
			return (-1);
		}
		if (cfg->disk_path == NULL) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "a template needs session_disk, the image "
				    "it updates");
			return (-1);
		}
	} else if (cfg->sclass == SESSION_CLASS_DISPOSABLE) {
		/*
		 * Used once: a vm, with nothing held for the boot, on the
		 * tree's disposable kernel (session_flavor), which has no
		 * FUSE for a share.  Its graphics are a shared path's
		 * (monitor_vm_gpu), never the held GPU, and no computing.
		 */
		if (cfg->kind != SESSION_KIND_VM ||
		    cfg->gpu_use == SESSION_GPU_COMPUTE) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "a disposable is a "
				    "vm, and computes on no GPU");
			return (-1);
		}
		if (cfg->kernel_path != NULL) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "a disposable boots "
				    "the tree's disposable kernel: no "
				    "session_kernel");
			return (-1);
		}
		if (cfg->share) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "a disposable never "
				    "sees its owner's files: no session_share");
			return (-1);
		}
	} else if (SESSION_DISP_UID_IS(cfg->session_uid)) {
		/* The monitor gives these, to a disposable alone. */
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "session_uid %u is a "
			    "disposable's", (unsigned)cfg->session_uid);
		return (-1);
	} else if (SESSION_GFX_UID_HI(cfg->session_uid) &&
	    cfg->kind != SESSION_KIND_GFX) {
		/* The monitor gives these, to a vmm-gfx alone. */
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "session_uid %u is a "
			    "vmm-gfx's", (unsigned)cfg->session_uid);
		return (-1);
	} else if (cfg->sclass != SESSION_CLASS_NONE) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "unsupported session class %d",
			    cfg->sclass);
		return (-1);
	}
	/* A held GPU goes only to a VM that asks for it (session_gpu). */
	if (cfg->gpu_use != SESSION_GPU_NONE &&
	    ((cfg->gpu_use != SESSION_GPU_GRAPHICS &&
	    cfg->gpu_use != SESSION_GPU_COMPUTE) ||
	    cfg->kind != SESSION_KIND_VM)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    cfg->gpu_use == SESSION_GPU_GRAPHICS ||
			    cfg->gpu_use == SESSION_GPU_COMPUTE ?
			    "session_gpu is only for a vm session" :
			    "unsupported session_gpu %d", cfg->gpu_use);
		return (-1);
	}
	if (cfg->resume && cfg->sclass != SESSION_CLASS_TEMPLATE) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "session_resume needs the template class");
		return (-1);
	}

	if (cfg->seccomp < SESSION_SECCOMP_NONE ||
	    cfg->seccomp > SESSION_SECCOMP_BASIC) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "invalid seccomp policy: %d", cfg->seccomp);
		return (-1);
	}

	if (cfg->kind != SESSION_KIND_DAEMON &&
	    cfg->kind != SESSION_KIND_VM &&
	    cfg->kind != SESSION_KIND_CONTAINER &&
	    cfg->kind != SESSION_KIND_GFX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "invalid session kind: %d", cfg->kind);
		return (-1);
	}

	/*
	 * A 3D path's descriptors are a VM's or its vmm-gfx's alone, the end
	 * pipe the VM's, the frame channel's end vmm-gfx's: no VMM is
	 * launched with it.  A vmm-gfx is the monitor's (mon_gfx_config),
	 * all of it checked here as one: native context, the one path dom0's
	 * vmm-gfx serves (Venus runs in the gfx VM), its socket, its frame
	 * channel's end when it has one, another descriptor, its render node
	 * and sysfs, a uid of the range kept for it, run as itself -- and
	 * nothing a session's config brings: no argv, environment, share,
	 * image, mount or network.
	 */
	if ((cfg->gfx_fd != 0 && cfg->kind != SESSION_KIND_VM &&
	    cfg->kind != SESSION_KIND_GFX) || (cfg->gfx_end != 0 &&
	    (cfg->kind != SESSION_KIND_VM || cfg->gfx_fd == 0)) ||
	    (cfg->gfx_frame != 0 && cfg->kind != SESSION_KIND_GFX)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "a socket to vmm-gfx is a "
			    "VM's or its vmm-gfx's, the end pipe a VM's, the "
			    "frame channel's end vmm-gfx's");
		return (-1);
	}
	if (cfg->kind == SESSION_KIND_GFX && (cfg->vm_gpu == NULL ||
	    strcmp(cfg->vm_gpu, "nctx") != 0 ||
	    cfg->gfx_fd <= STDERR_FILENO || (cfg->gfx_frame != 0 &&
	    (cfg->gfx_frame <= STDERR_FILENO ||
	    cfg->gfx_frame == cfg->gfx_fd)) || cfg->gfx_node == NULL ||
	    cfg->gfx_node[0] != '/' || cfg->gfx_sys == NULL ||
	    cfg->gfx_sys[0] != '/' || cfg->gfx_minor < SYS_RENDER_MIN ||
	    cfg->gfx_minor >= SYS_RENDER_MAX ||
	    (!cfg->gfxvm && !cfg->screen &&
	    !SESSION_GFX_UID_IS(cfg->session_uid)) ||
	    cfg->run_uid != cfg->session_uid ||
	    cfg->run_gid != cfg->session_uid || cfg->argv != NULL ||
	    cfg->nenvp != 0 || cfg->share || cfg->image != NULL ||
	    cfg->nmounts != 0 || cfg->net != SESSION_NET_NONE ||
	    cfg->kernel_fd != 0 || cfg->disk_fd != 0 || cfg->kvm_fd != 0 ||
	    cfg->net_fd != 0 || cfg->rescue)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "vmm-gfx is the monitor's: "
			    "native context, its socket and frame channel, its "
			    "node and sysfs, its own uid, and nothing else");
		return (-1);
	}

	/*
	 * Whole devices' descriptors and functions, all or none, are a VM's
	 * alone: not a container's, vmm-gfx's or a daemon's.  A plain VM's
	 * GPU is one group, on no 3D path, by its name or its socket, as a VM
	 * with a whole GPU has no host-visible region.  The net VM's NICs
	 * are up to SESSION_VFIO_GROUPS.
	 * Each descriptor above stdio, no two one.
	 */
	if ((cfg->vfio_container != 0 || cfg->vfio_group[0] != 0 ||
	    cfg->vfio_fns != NULL) && (cfg->kind != SESSION_KIND_VM ||
	    mon_gfx_path(cfg->vm_gpu) ||
	    cfg->gfx_fd != 0 || cfg->vfio_container <= STDERR_FILENO ||
	    (ng = vfio_groups(cfg)) < 1 ||
	    (ng > 1 && cfg->net != SESSION_NET_TRUNK) ||
	    cfg->vfio_fns == NULL || cfg->vfio_fns[0] == '\0')) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "whole devices (a VFIO "
			    "container, groups and functions) are a plain "
			    "VM's GPU or the net VM's NICs, all three");
		return (-1);
	}

	/*
	 * ttvm is the monitor's own, as the trunk is: a VM with its name
	 * and uid, the tree's signed backup image, its place's disk or
	 * point (the monitor's fds), and nothing else a guest could reach
	 * -- no network but its own port on the switch, NET_TAG_BACKUP, for
	 * an NFS or SMB place, no share, disk path, image, kernel or
	 * initramfs of its own, no GPU.  Its name, uid, disks and tag,
	 * given without it, are refused too.
	 */
	if ((cfg->backup && (cfg->kind != SESSION_KIND_VM ||
	    (cfg->net != SESSION_NET_NONE && (cfg->net != SESSION_NET_SWITCH ||
	    cfg->net_tag != NET_TAG_BACKUP)) || cfg->kernel_path != NULL ||
	    cfg->initrd_path != NULL || cfg->disk_path != NULL ||
	    cfg->image != NULL || cfg->share || cfg->vm_gpu != NULL ||
	    cfg->vfio_group[0] != 0 || cfg->vfio_container != 0 ||
	    cfg->rescue || cfg->backup_place < 0 || cfg->backup_point < 0 ||
	    (cfg->backup_place > 0 && cfg->backup_place <= STDERR_FILENO) ||
	    (cfg->backup_point > 0 && cfg->backup_point <= STDERR_FILENO) ||
	    strcmp(cfg->name, TTVM_NAME) != 0 ||
	    cfg->session_uid != TTVM_UID || cfg->run_uid != TTVM_UID ||
	    cfg->run_gid != TTVM_UID)) ||
	    (!cfg->backup && (cfg->session_uid == TTVM_UID ||
	    strcmp(cfg->name, TTVM_NAME) == 0 || cfg->backup_place != 0 ||
	    cfg->backup_point != 0 || (cfg->net == SESSION_NET_SWITCH &&
	    cfg->net_tag == NET_TAG_BACKUP)))) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "ttvm is the "
			    "monitor's: a VM with its own name and uid, the "
			    "signed backup image, its place and point, and "
			    "nothing else");
		return (-1);
	}

	/*
	 * The device VM is the monitor's own, as ttvm is: a VM with its name
	 * and uid, the tree's signed devvm image, its groups (the monitor's,
	 * after the gate), and nothing else a guest could reach -- no
	 * network but its own port on the switch, NET_TAG_UPLINK, for a
	 * USB adapter's frames, no share, disk, image, kernel or initramfs
	 * of its own, no GPU path.  Its name, uid and tag, given without
	 * it, are refused too.
	 */
	if ((cfg->devvm && (cfg->kind != SESSION_KIND_VM ||
	    (cfg->net != SESSION_NET_NONE && (cfg->net != SESSION_NET_SWITCH ||
	    cfg->net_tag != NET_TAG_UPLINK ||
	    cfg->reach != SESSION_REACH_GUEST)) || cfg->kernel_path != NULL ||
	    cfg->initrd_path != NULL || cfg->disk_path != NULL ||
	    cfg->image != NULL || cfg->share || cfg->vm_gpu != NULL ||
	    cfg->vfio_group[0] <= 0 || cfg->vfio_container <= 0 ||
	    cfg->backup || cfg->rescue || cfg->gfxvm || cfg->screen ||
	    strcmp(cfg->name, DEVVM_NAME) != 0 ||
	    cfg->session_uid != DEVVM_UID || cfg->run_uid != DEVVM_UID ||
	    cfg->run_gid != DEVVM_UID)) ||
	    (!cfg->devvm && (cfg->session_uid == DEVVM_UID ||
	    strcmp(cfg->name, DEVVM_NAME) == 0 ||
	    (cfg->net == SESSION_NET_SWITCH &&
	    cfg->net_tag == NET_TAG_UPLINK)))) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "dev.vm is the monitor's: a "
			    "VM with its own name and uid, the signed devvm "
			    "image, its groups, its port, and nothing else");
		return (-1);
	}

	/*
	 * A disk VM is the monitor's own, as dev.vm is: a VM with a name and
	 * uid of a slot's, the signed guest-std image, its /dev/fuse, the
	 * container's user and the hot-plug slot, and nothing else a guest
	 * could reach -- no network, share, disk, image, kernel or
	 * initramfs of its own, no GPU, no device.  Its names, uids and
	 * /dev/fuse, given without it, are refused too.
	 */
	if ((cfg->diskvm && (cfg->kind != SESSION_KIND_VM ||
	    cfg->net != SESSION_NET_NONE || cfg->kernel_path != NULL ||
	    cfg->initrd_path != NULL || cfg->disk_path != NULL ||
	    cfg->image != NULL || cfg->share || cfg->vm_gpu != NULL ||
	    cfg->vfio_group[0] != 0 || cfg->vfio_container != 0 ||
	    cfg->backup || cfg->rescue || cfg->gfxvm || cfg->screen ||
	    cfg->devvm || cfg->fuse_fd <= STDERR_FILENO ||
	    cfg->disk_user == NULL || !session_user_ok(cfg->disk_user) ||
	    cfg->disk_uid < SESSION_UID_FLOOR || !diskvm_name_ok(cfg))) ||
	    (!cfg->diskvm && (cfg->fuse_fd != 0 || cfg->disk_user != NULL ||
	    strncmp(cfg->name, DISKVM_NAME, sizeof(DISKVM_NAME) - 1) == 0 ||
	    (cfg->session_uid <= DISKVM_UID(0) &&
	    cfg->session_uid >= DISKVM_UID(DISKVM_UIDS - 1))))) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "a disk VM is the monitor's: a "
			    "VM with a slot's name and uid, the signed "
			    "guest-std image, its /dev/fuse, its user, and "
			    "nothing else");
		return (-1);
	}

	/*
	 * The gfx VM's role is the monitor's own, as the trunk is.  Its VMM:
	 * a VM with its name and uid, the tree's signed gfxvm image, -W and
	 * its slots' devices, all four or none, and nothing a guest could
	 * reach besides -- no network, share, disk, kernel or initramfs of
	 * its own, no GPU device, no whole GPU.  A slot's vmm-gfx: native
	 * context, the slot's name and uid.  Their names and uids, given
	 * without it, are refused too.
	 */
	if (gfxvm_role_bad(cfg)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "the gfx VM is the "
			    "monitor's: its VMM a VM with its name, uid, "
			    "image, -W and slots, its slots' vmm-gfx on "
			    "native context with theirs, and nothing else");
		return (-1);
	}
	/*
	 * The screen VM's role is the monitor's own too.  Its VMM: a VM
	 * with its name and uid, the tree's signed screen image, native
	 * context, and no network, share, disk, kernel, initramfs or whole
	 * GPU.  Its vmm-gfx: native context with its frame channel and its
	 * import channel, its name and uid.  Their names and uids, and an
	 * import channel, given without it, are refused too.
	 */
	if (screen_role_bad(cfg)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "the screen VM is the "
			    "monitor's: its VMM a VM with its name, uid and "
			    "image on native context, its vmm-gfx with its "
			    "frame and import channels, and nothing else");
		return (-1);
	}

	/* A VM speaks only the bus: custom argv has no meaning. */
	if (cfg->kind == SESSION_KIND_VM && cfg->argv != NULL) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "vm sessions take no argv");
		return (-1);
	}

	/*
	 * And no session_env, for the same reason one step further on:
	 * the key fills the environment of a session's daemon, and a
	 * VM's daemon is the VMM on this side of the boundary, so the
	 * guest's userland never sees it.  A guest's programs run with
	 * what its own volume names.  Here rather than in a caller,
	 * because every driver reaches this function and a rule only
	 * one of them enforces is not a rule.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->nenvp > 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "vm sessions take no session_env: a guest's "
			    "environment comes from its own volume");
		return (-1);
	}

	/*
	 * A session with a home has its HOME fixed at /home/<name>, where the
	 * home mounts (session_home_path): a config that names another is
	 * refused rather than left pointing its programs at the read-only
	 * root.
	 */
	if (cfg->home != NULL) {
		char	hdir[SESSION_PATH_MAX];
		int	i;

		if (cfg->kind != SESSION_KIND_CONTAINER || cfg->image == NULL ||
		    session_home_path(cfg, hdir, sizeof(hdir)) != 0) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "session_home is for "
				    "a container rooted on an image");
			return (-1);
		}
		for (i = 0; i < cfg->nenvp && i < SESSION_ENV_MAX; i++)
			if (strncmp(cfg->envp[i], "HOME=", 5) == 0 &&
			    strcmp(cfg->envp[i] + 5, hdir) != 0) {
				if (errbuf != NULL)
					snprintf(errbuf, errlen, "a session "
					    "with a home has HOME=%s", hdir);
				return (-1);
			}
		if (cfg->image != NULL && strcmp(cfg->home, cfg->image) == 0) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen,
				    "session_home is its own image, not the root's");
			return (-1);
		}
	}

	/* A VM's files, as named; whether they open is found at launch. */
	if (vm_files_check(cfg, errbuf, errlen) != 0)
		return (-1);

	/* Cgroup resource limits validation. */

	if (cfg->cg_cpu_max > SESSION_CPU_MAX_PCT) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cg_cpu_max out of range: %u",
			    cfg->cg_cpu_max);
		return (-1);
	}

	if (cfg->cg_cpu_weight > SESSION_CPU_WEIGHT_MAX) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cg_cpu_weight out of range: %u",
			    cfg->cg_cpu_weight);
		return (-1);
	}
	if (cfg->cg_mem_high != 0 && cfg->cg_mem_max != 0 &&
	    cfg->cg_mem_high > cfg->cg_mem_max) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cg_mem_high exceeds cg_mem_max");
		return (-1);
	}
	if (cfg->vm_vcpus < 0 || cfg->vm_vcpus > SESSION_VCPUS_MAX ||
	    (cfg->vm_vcpus != 0 && cfg->kind != SESSION_KIND_VM)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "session_vcpus %d: 1 to %d, "
			    "a vm's alone", cfg->vm_vcpus, SESSION_VCPUS_MAX);
		return (-1);
	}
	/*
	 * A guest that faults in its whole RAM puts that many bytes of RSS
	 * on the VMM process, which the cgroup caps.  Guest RAM above
	 * cg_mem_max is a contradiction: the host OOM-kills the VMM and the
	 * guest dies.  Compare the EFFECTIVE RAM, which is session_ram or,
	 * when unset, the VMM's default -- a cap below the default with no
	 * session_ram is the same self-OOM and the likelier misconfig.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->cg_mem_max != 0) {
		uint64_t	eff = cfg->vm_ram != 0 ? cfg->vm_ram :
		    SESSION_VM_RAM_DEFAULT;

		if (eff > cfg->cg_mem_max) {
			if (errbuf != NULL)
				snprintf(errbuf, errlen, "guest RAM %llu exceeds "
				    "cg_mem_max %llu: the guest would OOM-kill "
				    "the VMM", (unsigned long long)eff,
				    (unsigned long long)cfg->cg_mem_max);
			return (-1);
		}
	}

	return (validate_mounts(cfg, errbuf, errlen));
}


/*
 * A file the launcher holds open, read through by pread, so the offset
 * stays at zero for the VMM, and digested into hash.  The fstat's bound
 * is a snapshot and the file can grow after it, so the read is held to
 * max too: the single-threaded root monitor must not be made to hash
 * without end.  When want is not NULL the digest must be it.  *len is
 * the bytes read.  0, or -1 with errbuf filled; fd stays the caller's.
 */
static int
vm_file_hash(int fd, const char *what, const char *path, off_t max,
    const char *want, char *hash, off_t *len, char *errbuf, size_t errlen)
{
	struct sha256_ctx	 c;
	uint8_t			 buf[16384], d[SHA256_LEN];
	ssize_t			 n;

	*len = 0;
	sha256_init(&c);
	for (;;) {
		n = pread(fd, buf, sizeof(buf), *len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			snprintf(errbuf, errlen, "%s %s: read: %s", what, path,
			    strerror(errno));
			return (-1);
		}
		if (n == 0)
			break;
		sha256_update(&c, buf, (size_t)n);
		*len += n;
		if (*len > max) {
			snprintf(errbuf, errlen,
			    "%s %s: grew past %lld bytes while reading", what,
			    path, (long long)max);
			return (-1);
		}
	}
	sha256_final(&c, d);
	sha256_tohex(d, hash);
	if (want != NULL && strcmp(hash, want) != 0) {
		snprintf(errbuf, errlen, "%s %s: not the digest the signed "
		    "index names", what, path);
		return (-1);
	}
	return (0);
}

/*
 * How a VM's disk is opened.  Write-through: a write is on the medium
 * when the guest hears it is, and the guest, told the disk has no write
 * cache, never asks for a FLUSH that would drain dom0's whole backlog at
 * the stick's pace with the guest's filesystem stood behind it.  A
 * disposable's read-only: the VMM offers it so (-r), and nothing it
 * writes outlives it.
 */
int
session_disk_mode(const struct session_config *cfg)
{
	return (cfg->sclass == SESSION_CLASS_DISPOSABLE ? O_RDONLY :
	    O_RDWR | O_DSYNC);
}

/* The disk as it was opened: read-only, the VMM's -r, or not. */
int
session_disk_ro(const struct session_config *cfg)
{
	int	fl;

	fl = fcntl(cfg->disk_fd, F_GETFL);
	return (fl != -1 && (fl & O_ACCMODE) == O_RDONLY);
}

/*
 * One of the compositor's files: a regular file, opened with the flags
 * given, and when hash is not NULL read through and digested.  The path
 * is the compositor's word and the launcher may be root, so the open
 * never waits (a fifo with no writer would park the monitor for good,
 * and a compromised compositor can name one) and what is hashed is held
 * to SESSION_VM_FILE_MAX before the read and during it.  *len is the
 * bytes read, or the size of a file not hashed.  Returns the
 * descriptor, or -1 with errbuf filled.
 */
static int
vm_file_open(const char *what, const char *path, int flags, char *hash,
    off_t *len, char *errbuf, size_t errlen)
{
	struct stat	st;
	char		name[SESSION_PATH_MAX + 16];
	off_t		max;
	int		fd;

	max = hash != NULL ? (off_t)SESSION_VM_FILE_MAX : BLOB_ANY_SIZE;
	(void)snprintf(name, sizeof(name), "%s %s", what, path);
	fd = open(path, flags | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
	if (blob_fdcheck(fd, name, max, &st, errbuf, errlen) < 0)
		return (-1);
	*len = st.st_size;
	if (hash != NULL && vm_file_hash(fd, what, path, max, NULL, hash, len,
	    errbuf, errlen) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The tree root, from the launcher's own binary at exepath (the caller
 * passes readlink("/proc/self/exe")) -- never from daemon_path.
 * daemon_path is the compositor's word: deriving the root from it would
 * let a compromised compositor point the launcher at a tree it wrote,
 * whose verifier script the monitor then runs as root.
 *
 * Walk up from the binary until a directory holds the verifier script;
 * that is the tree.  A candidate is trusted only if the script is a
 * regular file (lstat, so a planted symlink does not qualify), is not
 * group- or world-writable, and is owned by root or by whoever owns the
 * launcher binary -- the operator -- and so are the directories above it
 * (session_tree_file_ok).  A marker that fails is stepped over,
 * not accepted, so a marker planted by another uid in a writable
 * ancestor cannot preempt the real, operator-owned tree.  In a real
 * install the tree is root-owned and the compositor cannot reach it;
 * the ownership gate is what makes that a check, not an assumption.
 */
int
session_launcher_tree_root(const char *exepath, char *root, size_t rootlen,
    uid_t *ownerp, char *errbuf, size_t errlen)
{
	struct stat	 st;
	char		 buf[SESSION_PATH_MAX], probe[SESSION_PATH_MAX];
	char		 why[SESSION_PATH_MAX], refused[SESSION_PATH_MAX];
	uid_t		 owner;
	char		*p;

	refused[0] = '\0';
	if (strlcpy(buf, exepath, sizeof(buf)) >= sizeof(buf)) {
		snprintf(errbuf, errlen, "launcher path too long");
		return (-1);
	}
	if (stat(buf, &st) != 0) {
		snprintf(errbuf, errlen, "cannot stat the launcher binary: %s",
		    strerror(errno));
		return (-1);
	}
	owner = st.st_uid;	/* the operator: whoever owns the binary */
	for (;;) {
		p = strrchr(buf, '/');
		if (p == NULL || p == buf) {
			if (refused[0] != '\0')
				snprintf(errbuf, errlen, "no trusted tree above "
				    "the launcher binary: %s is a link, another "
				    "uid's, or others can write it", refused);
			else
				snprintf(errbuf, errlen, "no trusted tree above "
				    "the launcher binary");
			return (-1);
		}
		*p = '\0';
		if (snprintf(probe, sizeof(probe), "%s/kernel/TREE",
		    buf) >= (int)sizeof(probe))
			continue;
		if (!session_tree_file_ok(probe, owner, 0, why, sizeof(why))) {
			/* An impostor, or others could swap it: the nearest
			 * marker refused is the one to name. */
			if (refused[0] == '\0' && lstat(probe, &st) == 0)
				(void)strlcpy(refused, why, sizeof(refused));
			continue;
		}
		if (strlcpy(root, buf, rootlen) >= rootlen) {
			snprintf(errbuf, errlen, "tree path too long");
			return (-1);
		}
		if (ownerp != NULL)
			*ownerp = owner;
		return (0);
	}
}

/*
 * Whether every directory from path's own up to / is root's or the
 * operator's, not a link, and no group or other can change it -- or it
 * is sticky (/tmp), where no other uid can rename or remove what is not
 * its own.  Else another uid could swap the file between the check and
 * its use, by renaming it or a directory above it.  Each has the mode
 * bits in want too: S_IXOTH, so another uid can reach a file it runs.
 * path is absolute (session_tree_file_ok checks).  The first that fails
 * goes in bad.
 */
static int
tree_dirs_ok(const char *path, uid_t owner, mode_t want, char *bad,
    size_t badlen)
{
	struct stat	 st;
	char		 buf[SESSION_PATH_MAX], *p;

	if (strlcpy(buf, path, sizeof(buf)) >= sizeof(buf)) {
		if (bad != NULL)
			(void)strlcpy(bad, path, badlen);
		return (0);
	}
	do {
		p = strrchr(buf, '/');
		if (p == buf)
			p[1] = '\0';		/* the root */
		else
			*p = '\0';		/* the parent */
		if (lstat(buf, &st) != 0 || !S_ISDIR(st.st_mode) ||
		    (st.st_mode & want) != want ||
		    (st.st_uid != 0 && st.st_uid != owner) ||
		    ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0 &&
		    (st.st_mode & S_ISVTX) == 0)) {
			if (bad != NULL)
				(void)strlcpy(bad, buf, badlen);
			return (0);
		}
	} while (strcmp(buf, "/") != 0);
	return (1);
}

/*
 * A file the operator's tree may be trusted with (session.h): a regular
 * file, not a link, with the mode bits in want, that no group or other
 * can write, owned by root or by owner, the operator, in directories
 * held to the same rule.
 */
int
session_tree_file_ok(const char *path, uid_t owner, mode_t want, char *bad,
    size_t badlen)
{
	struct stat	st;

	if (path[0] != '/' || lstat(path, &st) != 0 ||
	    !S_ISREG(st.st_mode) || (st.st_mode & want) != want ||
	    (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
	    (st.st_uid != 0 && st.st_uid != owner)) {
		if (bad != NULL)
			(void)strlcpy(bad, path, badlen);
		return (0);
	}
	return (tree_dirs_ok(path, owner, want & S_IXOTH, bad, badlen));
}

int
session_launcher_tree(char *root, size_t rootlen, uid_t *owner,
    char *errbuf, size_t errlen)
{
	char		exe[SESSION_PATH_MAX];
	ssize_t		n;

	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0 || (size_t)n >= sizeof(exe) - 1) {
		snprintf(errbuf, errlen, "cannot resolve the launcher's path");
		return (-1);
	}
	exe[n] = '\0';
	return (session_launcher_tree_root(exe, root, rootlen, owner, errbuf,
	    errlen));
}

const char *
session_flavor(const struct session_config *cfg)
{
	/* The net VM, the gfx VM, the screen VM and ttvm boot their own. */
	if (cfg->net == SESSION_NET_TRUNK)
		return ("netvm");
	if (cfg->gfxvm)
		return ("gfxvm");
	if (cfg->screen)
		return ("screen");
	if (cfg->backup)
		return ("ttvm");
	if (cfg->devvm)
		return ("devvm");
	if (cfg->sclass != SESSION_CLASS_DISPOSABLE)
		return ("guest-std");
	/* A disposable with no network: the one with no IP stack. */
	return (cfg->net == SESSION_NET_NONE ? "disposable-nonet" :
	    "disposable");
}

/*
 * The signed blob, when the config names no explicit kernel: resolved
 * from the tree and opened by the launcher, not the session uid.  The
 * blob's name is the verified index's, not a path the compositor names,
 * so a compositor cannot point the launcher's reach at a file it chose;
 * and the tree the index lives in is the launcher's own, found from
 * /proc/self/exe (session_launcher_tree_root), never from daemon_path.
 * The session uid cannot reach the tree at all, so opening the blob here
 * -- before the flip -- is what lets a flipped VM boot.
 */
static int
session_blob_open(struct session_config *cfg, const char *name,
    const char *flavor, char *errbuf, size_t errlen)
{
	char		 root[SESSION_PATH_MAX], blob[SESSION_PATH_MAX];
	off_t		 n;
	int		 fd;

	if (session_launcher_tree(root, sizeof(root), NULL, errbuf,
	    errlen) != 0)
		return (-1);
	if ((fd = kernel_blob_resolve(root, NULL, flavor,
	    (off_t)SESSION_VM_FILE_MAX, blob, sizeof(blob), cfg->kernel_hash,
	    sizeof(cfg->kernel_hash), &n, errbuf, errlen)) < 0)
		return (-1);
	cfg->kernel_fd = fd;
	warnx("session %s: kernel %s %lld bytes sha256=%s (signed blob)",
	    name, blob, (long long)n, cfg->kernel_hash);
	return (0);
}

/*
 * An archive the signed index names beside the blob, for a VM on the
 * tree's guest-std alone: its flavor's line resolved, the file held to
 * max by its size before it is read, then read through against the
 * line's digest.  "what" names the archive in a refusal's line.  1 with
 * it in initrd_fd and initrd_hash; 0 with why in line, nothing open.
 */
static int
vm_archive_open(const char *root, struct session_config *cfg,
    const char *flavor, unsigned long long max, const char *what,
    char *line, size_t len)
{
	char		 blob[SESSION_PATH_MAX], want[SESSION_HASH_MAX];
	char		 why[256];
	off_t		 n;
	int		 fd;

	if ((fd = kernel_blob_resolve(root, NULL, flavor, (off_t)max, blob,
	    sizeof(blob), want, sizeof(want), &n, why, sizeof(why))) < 0) {
		(void)snprintf(line, len, "%s: %s", what, why);
		return (0);
	}
	if (vm_file_hash(fd, flavor, blob, (off_t)max, want, cfg->initrd_hash,
	    &n, why, sizeof(why)) != 0) {
		(void)snprintf(line, len, "%s: %s", what, why);
		(void)close(fd);
		cfg->initrd_hash[0] = '\0';
		return (0);
	}
	cfg->initrd_fd = fd;
	warnx("session %s: %s %s %lld bytes sha256=%s (signed index)",
	    cfg->name != NULL ? cfg->name : "-", flavor, blob, (long long)n,
	    cfg->initrd_hash);
	return (1);
}

/*
 * A VM that may take an archive: the tree's guest-std, a plain VM's, no
 * initramfs of its own yet.  A config's own kernel is not ours to vouch
 * for, and the net VM and the gfx VM boot other flavors.
 */
static int
vm_archive_may(const struct session_config *cfg)
{
	return (cfg->kind == SESSION_KIND_VM && cfg->kernel_path == NULL &&
	    !monitor_vm(cfg) && cfg->kernel_fd > 0 && cfg->initrd_fd <= 0);
}

int
session_nctx_open(const char *root, struct session_config *cfg, char *line,
    size_t len)
{
	line[0] = '\0';
	if (!vm_archive_may(cfg) || cfg->vfio_group[0] > 0)
		return (0);
	return (vm_archive_open(root, cfg, "nctx-mesa", NCTX_MESA_MAX,
	    "mesa: no native context", line, len));
}

int
session_gpufw_open(const char *root, struct session_config *cfg,
    const char *fw, char *line, size_t len)
{
	char	flavor[32];

	line[0] = '\0';
	if (!vm_archive_may(cfg) || cfg->vfio_group[0] <= 0)
		return (0);
	/* The card's family names the archive (gpu_row.fw). */
	if (fw == NULL || snprintf(flavor, sizeof(flavor), "gpu-fw-%s", fw) >=
	    (int)sizeof(flavor)) {
		(void)snprintf(line, len, "gpu: no firmware: the card's row "
		    "names no GSP family");
		return (0);
	}
	return (vm_archive_open(root, cfg, flavor, GPU_FW_MAX,
	    "gpu: no firmware", line, len));
}

int
session_backup_config(struct session_config *cfg, const char *daemon,
    int place, int point, int reach, char *errbuf, size_t errlen)
{
	if (session_monitor_vm_config(cfg, TTVM_NAME, daemon, TTVM_UID,
	    "ttvm", TTVM_RAM, TTVM_VMM_MEM, errbuf, errlen) != 0)
		return (-1);
	cfg->vm_vcpus = 1;
	cfg->cg_cpu_weight = TTVM_CPU_WEIGHT;
	cfg->cg_io_idle = 1;
	cfg->backup = 1;
	cfg->backup_place = place > 0 ? place : 0;
	cfg->backup_point = point > 0 ? point : 0;
	if (reach != 0) {
		cfg->net = SESSION_NET_SWITCH;
		cfg->net_tag = NET_TAG_BACKUP;
		cfg->reach = reach;
	}
	return (0);
}

int
session_devvm_config(struct session_config *cfg, const char *daemon,
    int uplink, char *errbuf, size_t errlen)
{
	if (session_monitor_vm_config(cfg, DEVVM_NAME, daemon, DEVVM_UID,
	    "dev.vm", DEVVM_RAM, DEVVM_VMM_MEM, errbuf, errlen) != 0)
		return (-1);
	cfg->devvm = 1;
	/*
	 * The uplink: a link of the net VM's, not a client, so the net VM
	 * gives its tag no reach; its record carries one, the narrowest.
	 */
	if (uplink) {
		cfg->net = SESSION_NET_SWITCH;
		cfg->net_tag = NET_TAG_UPLINK;
		cfg->reach = SESSION_REACH_GUEST;
	}
	return (0);
}

int
session_diskvm_config(struct session_config *cfg, char *name,
    const char *daemon, unsigned slot, int fuse_fd, const char *user,
    uid_t uid, char *errbuf, size_t errlen)
{
	(void)snprintf(name, DISKVM_NAME_MAX, "%s%u", DISKVM_NAME, slot);
	if (session_monitor_vm_config(cfg, name, daemon, DISKVM_UID(slot),
	    "disk VM", DISKVM_RAM, DISKVM_VMM_MEM, errbuf, errlen) != 0)
		return (-1);
	cfg->diskvm = 1;
	cfg->fuse_fd = fuse_fd;
	cfg->disk_user = user;
	cfg->disk_uid = uid;
	return (0);
}

int
session_vm_files_open(struct session_config *cfg, char *errbuf, size_t errlen)
{
	struct as_session	 as;
	const char		*name;
	off_t			 len;
	int			 rv;

	cfg->kernel_fd = cfg->initrd_fd = cfg->disk_fd = cfg->kvm_fd = 0;
	if (vm_files_check(cfg, errbuf, errlen) != 0)
		return (-1);
	name = cfg->name != NULL ? cfg->name : "-";
	/*
	 * The identity the guest's userland will run as, recorded
	 * beside the files: the session's own uid, said in the config,
	 * the same number every boot.
	 */
	if (cfg->kind == SESSION_KIND_VM)
		warnx("session %s: user %s uid %u", name, name,
		    (unsigned)cfg->session_uid);
	/*
	 * The signed blob, when the config names no explicit kernel:
	 * opened by the launcher, before the flip, because the session
	 * uid cannot reach the tree.  It arrives at the VMM as -k/-K like
	 * any kernel, which is why a flipped VM boots at all.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->kernel_path == NULL) {
		if (session_blob_open(cfg, name, session_flavor(cfg), errbuf,
		    errlen) != 0)
			return (-1);
	}
	/*
	 * Image-backed VM: the disk is the layer-2 dm-crypt mapper node the
	 * monitor already opened and mknod'd (root-owned 0600 block device).  It
	 * is opened here BY THE MONITOR AS ROOT -- the session uid cannot touch a
	 * root 0600 node, so this does not go through as_session like the
	 * plaintext files below.  The VMM gets a block-device fd; virtio-blk
	 * serves it exactly as it serves a regular-file disk.
	 */
	if (cfg->image != NULL) {
		struct stat	st;
		int		dfd;

		if (cfg->image_node[0] == '\0') {
			snprintf(errbuf, errlen, "vm image %s: no mapper node",
			    name);
			session_vm_files_close(cfg);
			return (-1);
		}
		dfd = open(cfg->image_node, session_disk_mode(cfg) | O_CLOEXEC |
		    O_NOCTTY);
		if (dfd < 0) {
			snprintf(errbuf, errlen, "vm image %s: %s",
			    cfg->image_node, strerror(errno));
			session_vm_files_close(cfg);
			return (-1);
		}
		if (dfd < 3 || fstat(dfd, &st) != 0 || !S_ISBLK(st.st_mode)) {
			snprintf(errbuf, errlen,
			    "vm image %s: not a block device", cfg->image_node);
			(void)close(dfd);
			session_vm_files_close(cfg);
			return (-1);
		}
		cfg->disk_fd = dfd;
		warnx("session %s: disk (encrypted image) %s", name,
		    cfg->image_node);
	}
	/*
	 * /dev/kvm, opened by the launcher and handed over (-M): the VMM's
	 * root holds no /dev, and it needs no kvm group.  As the launcher:
	 * the monitor (root), or the none driver's user, who would have
	 * opened it the same way.  Last of the launcher's own opens, so
	 * every failure before it has nothing of it to close.
	 */
	if (cfg->kind == SESSION_KIND_VM) {
		struct stat	st;

		int	kfd;

		if ((kfd = open("/dev/kvm", O_RDWR | O_CLOEXEC | O_NOCTTY)) <
		    0) {
			snprintf(errbuf, errlen, "/dev/kvm: %s",
			    strerror(errno));
			session_vm_files_close(cfg);
			return (-1);
		}
		/* Stdio closed would make it fd 0, which close never sees. */
		if (kfd < 3 || fstat(kfd, &st) != 0 || !S_ISCHR(st.st_mode)) {
			snprintf(errbuf, errlen, "/dev/kvm: not the kvm device "
			    "above stdio");
			(void)close(kfd);
			session_vm_files_close(cfg);
			return (-1);
		}
		cfg->kvm_fd = kfd;
	}
	if (cfg->kernel_path == NULL && cfg->disk_path == NULL)
		return (0);
	if (as_session_begin(cfg, &as) != 0) {
		snprintf(errbuf, errlen, "cannot open the vm's files as uid %u: %s",
		    (unsigned)cfg->run_uid, strerror(errno));
		as_session_end(&as);
		/* The signed blob fd is already open above; do not leak it. */
		session_vm_files_close(cfg);
		return (-1);
	}
	rv = -1;
	if (cfg->kernel_path != NULL) {
		cfg->kernel_fd = vm_file_open("kernel", cfg->kernel_path,
		    O_RDONLY, cfg->kernel_hash, &len, errbuf, errlen);
		if (cfg->kernel_fd < 0)
			goto out;
		warnx("session %s: kernel %s %lld bytes sha256=%s", name,
		    cfg->kernel_path, (long long)len, cfg->kernel_hash);
	}
	if (cfg->initrd_path != NULL) {
		cfg->initrd_fd = vm_file_open("initrd", cfg->initrd_path,
		    O_RDONLY, cfg->initrd_hash, &len, errbuf, errlen);
		if (cfg->initrd_fd < 0)
			goto out;
		warnx("session %s: initrd %s %lld bytes sha256=%s", name,
		    cfg->initrd_path, (long long)len, cfg->initrd_hash);
	}
	if (cfg->disk_path != NULL) {
		cfg->disk_fd = vm_file_open("disk", cfg->disk_path,
		    session_disk_mode(cfg), NULL, &len, errbuf, errlen);
		if (cfg->disk_fd < 0)
			goto out;
		warnx("session %s: disk %s %lld bytes", name, cfg->disk_path,
		    (long long)len);
	}
	rv = 0;
out:
	as_session_end(&as);
	if (rv != 0)
		session_vm_files_close(cfg);
	return (rv);
}

void
session_vm_files_close(struct session_config *cfg)
{
	int	i;

	if (cfg->kernel_fd > 0)
		(void)close(cfg->kernel_fd);
	if (cfg->initrd_fd > 0)
		(void)close(cfg->initrd_fd);
	if (cfg->disk_fd > 0)
		(void)close(cfg->disk_fd);
	if (cfg->kvm_fd > 0)
		(void)close(cfg->kvm_fd);
	cfg->kernel_fd = cfg->initrd_fd = cfg->disk_fd = cfg->kvm_fd = 0;
	/*
	 * Whole devices' container and groups: a group opens once only
	 * (drivers/vfio/group.c, vfio_group_fops_open), so a copy left here
	 * would keep it from the next VM.
	 */
	if (cfg->vfio_container > 0)
		(void)close(cfg->vfio_container);
	for (i = 0; i < SESSION_VFIO_GROUPS; i++) {
		if (cfg->vfio_group[i] > 0)
			(void)close(cfg->vfio_group[i]);
		cfg->vfio_group[i] = 0;
	}
	cfg->vfio_container = 0;
}

int
net_ip_format(const struct net_tap *nt, int dns, char *buf, size_t len)
{
	struct in_addr	in;
	char		guest[INET_ADDRSTRLEN], gw[INET_ADDRSTRLEN];
	char		mask[INET_ADDRSTRLEN];
	int		n;

	in.s_addr = htonl(nt->guest_addr);
	(void)inet_ntop(AF_INET, &in, guest, sizeof(guest));
	in.s_addr = htonl(nt->host_addr);
	(void)inet_ntop(AF_INET, &in, gw, sizeof(gw));
	in.s_addr = htonl(nt->netmask);
	(void)inet_ntop(AF_INET, &in, mask, sizeof(mask));
	n = snprintf(buf, len, "%s::%s:%s:::off%s%s", guest, gw, mask,
	    dns ? ":" : "", dns ? gw : "");
	return (n < 0 || (size_t)n >= len ? -1 : 0);
}

/*
 * A container's port: a tap, the monitor's, made here in the monitor's
 * netns and moved into the container's as eth0 by its launcher
 * (child_net_port).  IFF_TUN_EXCL: an existing swmc<tag> is refused,
 * never attached to; its flags read back exactly -- no header before a
 * frame, one queue, not persistent; the plan's MAC, as a VM's (02:00,
 * then its address); down, no address.  Its fd is the port's switch
 * end, cfg->net_port; there is no client end.  0, or -1 with errbuf
 * said.
 */
static int
container_port(struct session_config *cfg, const struct net_tap *nt,
    char *errbuf, size_t errlen)
{
	struct ifreq	ifr;
	int		fd, s;

	if ((fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC)) ==
	    -1) {
		snprintf(errbuf, errlen, "net: no tun: %s", strerror(errno));
		return (-1);
	}
	memset(&ifr, 0, sizeof(ifr));
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "swmc%u",
	    (unsigned)cfg->net_tag);
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_TUN_EXCL;
	if (ioctl(fd, TUNSETIFF, &ifr) != 0) {
		snprintf(errbuf, errlen, "net: cannot make tap %s: %s",
		    ifr.ifr_name, strerror(errno));
		(void)close(fd);
		return (-1);
	}
	if (ioctl(fd, TUNGETIFF, &ifr) != 0 ||
	    ifr.ifr_flags != (IFF_TAP | IFF_NO_PI)) {
		snprintf(errbuf, errlen, "net: tap %s: its flags not "
		    "IFF_TAP | IFF_NO_PI alone", ifr.ifr_name);
		(void)close(fd);
		return (-1);
	}
	ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
	ifr.ifr_hwaddr.sa_data[0] = 0x02;
	ifr.ifr_hwaddr.sa_data[1] = 0x00;
	ifr.ifr_hwaddr.sa_data[2] = (char)(nt->guest_addr >> 24 & 0xff);
	ifr.ifr_hwaddr.sa_data[3] = (char)(nt->guest_addr >> 16 & 0xff);
	ifr.ifr_hwaddr.sa_data[4] = (char)(nt->guest_addr >> 8 & 0xff);
	ifr.ifr_hwaddr.sa_data[5] = (char)(nt->guest_addr & 0xff);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1 ||
	    ioctl(s, SIOCSIFHWADDR, &ifr) != 0) {
		snprintf(errbuf, errlen, "net: tap %s: its MAC: %s",
		    ifr.ifr_name, strerror(errno));
		if (s != -1)
			(void)close(s);
		(void)close(fd);
		return (-1);
	}
	(void)close(s);
	cfg->net_port = fd;
	return (0);
}

/*
 * The block's three domains apart (net_tap.h): the switch's tags, then
 * the nat disposables' slots from NET_TAP_DISP_BASE, then the nat uids.
 */
_Static_assert(BUS_NET_TAG_MAX < NET_TAP_DISP_BASE &&
    NET_TAP_DISP_BASE + SESSION_DISP_UIDS <= SESSION_UID_FLOOR,
    "switch tags, nat disposables and nat uids index the block apart");

uint32_t
session_nat_index(uid_t uid)
{
	return (SESSION_DISP_UID_IS(uid) ? NET_TAP_DISP_BASE +
	    (uint32_t)(uid - SESSION_DISP_UID_BASE) : (uint32_t)uid);
}

/*
 * A client's /30 (net_tap_plan): on the switch its port's tag's, on
 * nat its session_nat_index's (net_tap.h: three domains).  0, or -1.
 */
static int
session_net_plan(const struct session_config *cfg, struct net_tap *nt)
{
	return (net_tap_plan(cfg->net == SESSION_NET_SWITCH ? cfg->net_tag :
	    session_nat_index(cfg->session_uid), nt));
}

/*
 * The launcher's half, still root, before any drop: IPv6 off in the
 * container's new netns first, so eth0 registers with it off (lo's own
 * back on: ::1 kept) -- IPv6 loaded first, by a socket of its family, so
 * a module a socket of the container's autoloads later cannot bring eth0
 * its defaults; EAFNOSUPPORT, a kernel with none, has none to turn off.
 * Then the port moved here as eth0 in one RTM_NEWLINK on nl, a socket
 * opened before the unshare and so still in the monitor's netns, where
 * the port is, by its index there, idx.  On the switch the port is the
 * monitor's tap, proved by its fd (TUNGETDEVNETNS: this netns now);
 * whatever it queued in the monitor's netns read and dropped before eth0
 * is up, so no frame of the container's is read.  On nat (byol) it is
 * the veth's peer, proved by its pair: eth0 a veth whose peer is the
 * host end, its index host in the netns of nl (SIOCGSKNS), named by that
 * netns's id here -- an index alone is any netns's.  Then eth0 the
 * plan's address (the tag's on the switch, the uid's on nat), lo up,
 * the default route via the gateway.  The rename is not atomic with the
 * move: a failure is a failure either way.  0, or -1.
 */
static int
child_net_port(const struct session_config *cfg, int nl, int idx, int host)
{
	struct net_tap		 nt;
	struct nl_link		 l;
	struct stat		 dev, here;
	char			 buf[2048];
	int			 ns, s, d, rv, v6, i, sw;

	sw = cfg->net == SESSION_NET_SWITCH;
	if ((v6 = net_ip6()) == -1)
		return (-1);
	if (session_net_plan(cfg, &nt) != 0 ||
	    net_sysctl("ipv6", "conf/all/disable_ipv6", "1\n", !v6) != 0 ||
	    net_sysctl("ipv6", "conf/default/disable_ipv6", "1\n", !v6) != 0 ||
	    net_sysctl("ipv6", "conf/lo/disable_ipv6", "0\n", !v6) != 0)
		return (-1);
	if ((ns = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	if ((rv = nl_link_move(nl, idx, ns, "eth0")) == 0) {
		rv = -1;
		if (!sw) {
			/* eth0 first: getting it gives nl's netns an id. */
			if (nl_link_get("eth0", 0, &l) == 0 &&
			    strcmp(l.kind, "veth") == 0 && l.link == host &&
			    (d = ioctl(nl, SIOCGSKNS)) != -1) {
				if (l.link_nsid != -1 &&
				    l.link_nsid == nl_nsid(d))
					rv = 0;
				(void)close(d);
			}
		} else if ((d = ioctl(cfg->net_port, TUNGETDEVNETNS)) != -1) {
			if (fstat(d, &dev) == 0 && fstat(ns, &here) == 0 &&
			    dev.st_dev == here.st_dev &&
			    dev.st_ino == here.st_ino)
				rv = 0;
			(void)close(d);
		}
	}
	(void)close(ns);
	if (rv != 0)
		return (-1);
	for (i = 0; sw && i < 1024 &&
	    read(cfg->net_port, buf, sizeof(buf)) > 0; i++)
		;
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	rv = net_if_addr_up(s, "eth0", nt.guest_addr, nt.netmask) == 0 &&
	    setup_loopback() == 0 && net_route_default(s, NULL, nt.host_addr,
	    0) == 0 ? 0 : -1;
	(void)close(s);
	return (rv);
}

int
session_net_open(struct session_config *cfg, char *errbuf, size_t errlen)
{
	struct net_tap	nt;
	char		ip[sizeof(cfg->net_ip)];
	int		sv[2], ct, addr;

	cfg->net_fd = 0;
	cfg->net_port = 0;
	cfg->net_ip[0] = '\0';
	/* A container on the switch: its tap is its port. */
	if (cfg->kind == SESSION_KIND_CONTAINER &&
	    cfg->net == SESSION_NET_SWITCH) {
		if (cfg->net_tag < 1 || cfg->net_tag > NET_SWITCH_PORTS ||
		    net_tap_plan(cfg->net_tag, &nt) != 0) {
			snprintf(errbuf, errlen, "net: port tag %u out of "
			    "range", (unsigned)cfg->net_tag);
			return (-1);
		}
		if (container_port(cfg, &nt, errbuf, errlen) != 0)
			return (-1);
		warnx("session %s: net port tag %u, guest %u.%u.%u.%u",
		    cfg->name != NULL ? cfg->name : "-",
		    (unsigned)cfg->net_tag, (nt.guest_addr >> 24) & 0xff,
		    (nt.guest_addr >> 16) & 0xff, (nt.guest_addr >> 8) & 0xff,
		    nt.guest_addr & 0xff);
		return (0);
	}
	/* A container on nat (byol): the NAT path below, on a veth. */
	ct = cfg->kind == SESSION_KIND_CONTAINER;
	if (ct ? cfg->net != SESSION_NET_NAT : (cfg->kind != SESSION_KIND_VM ||
	    !session_net_vm_nic(cfg->net)))
		return (0);
	/*
	 * The trunk's control pair: the VMM's end as its -T, the monitor's
	 * end kept by the monitor alone, taking no descriptor and never read
	 * (net_switch.h).  No address: the net VM plans its ports itself.
	 */
	if (cfg->net == SESSION_NET_TRUNK) {
		if (net_rights_pair(SOCK_SEQPACKET,
		    NET_RIGHTS_OFF_0 | NET_RIGHTS_SHUT_0, sv) != 0) {
			snprintf(errbuf, errlen,
			    "net: no trunk control pair: %s", strerror(errno));
			return (-1);
		}
		cfg->net_fd = sv[1];
		cfg->net_port = sv[0];
		return (0);
	}
	/*
	 * A nat guest's /30 is indexed by its session_nat_index -- its uid,
	 * or a disposable's slot -- unique among live guests, so each launch
	 * is independent: no shared allocator.  A switch guest's by its
	 * port's tag, the slot + 1, which the net VM plans the same way
	 * (net_tap.h: three domains, apart).
	 */
	if (cfg->net == SESSION_NET_SWITCH &&
	    (cfg->net_tag < 1 || cfg->net_tag > NET_SWITCH_PORTS)) {
		snprintf(errbuf, errlen, "net: port tag %u out of range",
		    (unsigned)cfg->net_tag);
		return (-1);
	}
	/* dev.vm's port carries a USB adapter's frames: no address. */
	addr = cfg->net != SESSION_NET_SWITCH || cfg->net_tag != NET_TAG_UPLINK;
	if (addr && session_net_plan(cfg, &nt) != 0) {
		if (cfg->net == SESSION_NET_SWITCH)
			snprintf(errbuf, errlen, "net: no address slot for "
			    "tag %u", (unsigned)cfg->net_tag);
		else
			snprintf(errbuf, errlen, "net: session_uid %u is too "
			    "large for nat networking",
			    (unsigned)cfg->session_uid);
		return (-1);
	}
	/*
	 * Its ip= value, made before anything is opened and set once all
	 * is; a switch client's resolver is its gateway, which the net VM
	 * sends on, and so is a nat client's of a dom0 that takes the
	 * lease, whose apply sends it on, and of a byol monitor, which
	 * sends it to the host's resolver (net_gw_dns, privsep.c).  A
	 * nat client of a PID 1 with no lease keeps its volume's resolver.
	 */
	if (addr && net_ip_format(&nt, cfg->net == SESSION_NET_SWITCH ||
	    (cfg->net == SESSION_NET_NAT && cfg->net_gw_dns), ip,
	    sizeof(ip)) != 0) {
		snprintf(errbuf, errlen, "net: the ip= value does not fit");
		return (-1);
	}
	if (cfg->net == SESSION_NET_SWITCH) {
		/*
		 * A port: no tap, no forwarding, no NAT here -- the net VM
		 * routes.  Until a switch reads the switch end, the guest's
		 * tx stalls once the pair's queue (the sender's SO_SNDBUF)
		 * is full; the guest runs on.  The cfg's 0 is none: right
		 * only because the monitor keeps fd 0 open on /dev/null, as
		 * it is for the tap.
		 */
		if (net_switch_pair(sv) != 0) {
			snprintf(errbuf, errlen,
			    "net: cannot make a port: %s%s", strerror(errno),
			    errno == ENOPROTOOPT ?
			    " (SO_PASSRIGHTS needs Linux 6.16)" : "");
			return (-1);
		}
		cfg->net_fd = sv[1];
		cfg->net_port = sv[0];
	} else {
		if ((ct ? net_veth_open(&nt) : net_tap_open(&nt)) != 0) {
			snprintf(errbuf, errlen,
			    "net: cannot bring up %s %s: %s",
			    ct ? "veth" : "tap", nt.ifname, strerror(errno));
			return (-1);
		}
		/*
		 * The table sized for every client's cap -- as PID 1 alone: a
		 * byol leaves its host's alone -- and the rules in force
		 * before forwarding is on.  Not PID 1 (byol), it
		 * holds no lease: its masquerade goes out any device, its
		 * host's routes its operator's, and each subnet the host is on
		 * dropped as a lease's, whatever its range (net_nat_lease).
		 * As PID 1 the monitor set the lease's rules before any
		 * launch -- out nowhere, then its lease's (net_nat_lease_hook)
		 * -- and a launch leaves them be.  That order is the
		 * invariant: empty, masq and lease would let a client out
		 * un-NATed; a nat launch as PID 1 happens only with the
		 * monitor's DHCP on (monitor_nat_nic), which set them first.
		 */
		/*
		 * Its reach before its guest runs, so before the tap carries
		 * a packet.
		 */
		if ((getpid() == 1 && net_nat_ct_size(0,
		    MONITOR_MAX_SESSIONS) != 0) ||
		    net_nat_ensure(NET_TAP_PREFIX, NULL, cfg->net_peer) != 0 ||
		    (getpid() != 1 && net_nat_lease(NET_TAP_PREFIX, NULL, 0,
		    0, 0, 0, NULL) != 0) ||
		    net_nat_reach(session_nat_index(cfg->session_uid),
		    (uint32_t)cfg->reach, cfg->net_peer &&
		    cfg->sclass != SESSION_CLASS_DISPOSABLE) != 0 ||
		    net_ip_forward(1) != 0) {
			if (ct)
				(void)net_veth_close(&nt);
			else
				net_tap_close(&nt);
			snprintf(errbuf, errlen,
			    "net: cannot set up routing and NAT");
			return (-1);
		}
		cfg->net_fd = ct ? 0 : nt.fd;
	}
	if (!addr) {
		warnx("session %s: net port tag %u, no address",
		    cfg->name != NULL ? cfg->name : "-",
		    (unsigned)cfg->net_tag);
		return (0);
	}
	memcpy(cfg->net_ip, ip, sizeof(cfg->net_ip));
	if (cfg->net == SESSION_NET_SWITCH)
		warnx("session %s: net port tag %u, guest %u.%u.%u.%u",
		    cfg->name != NULL ? cfg->name : "-", (unsigned)cfg->net_tag,
		    (nt.guest_addr >> 24) & 0xff, (nt.guest_addr >> 16) & 0xff,
		    (nt.guest_addr >> 8) & 0xff, nt.guest_addr & 0xff);
	else
		warnx("session %s: net %s %s up, guest %u.%u.%u.%u routed, "
		    "masqueraded", cfg->name != NULL ? cfg->name : "-",
		    ct ? "veth" : "tap", nt.ifname,
		    (nt.guest_addr >> 24) & 0xff, (nt.guest_addr >> 16) & 0xff,
		    (nt.guest_addr >> 8) & 0xff, nt.guest_addr & 0xff);
	return (0);
}

void
session_net_close(struct session_config *cfg)
{
	if (cfg->net_fd > 0)
		(void)close(cfg->net_fd);
	if (cfg->net_port > 0)
		(void)close(cfg->net_port);
	cfg->net_fd = cfg->net_port = 0;
}

/*
 * Open and validate the share directory, as the monitor, before any
 * fork.  O_PATH gets a handle without content access.  The container
 * later binds the share by path but pins this fd and refuses unless
 * the bound inode is this one, so the exact inode validated here is
 * the one mounted (see setup_rootfs_inner).  The gate: a directory,
 * setgid (so new files inherit the group), group == share_gid, and
 * owned by root (so no session can chmod or chgrp it).  The checks run
 * specific-first so each refusal is its own; owner is last.  Records
 * the fd in cfg->share_fd.
 */
int
session_share_open(struct session_config *cfg, char *errbuf, size_t errlen)
{
	struct stat	st;
	int		fd;

	/*
	 * O_PATH: a handle to the inode without content access, kept so
	 * the child can pin and inode-compare the bound /share against
	 * it.  O_DIRECTORY rejects a non-directory (a symlinked final
	 * component too, since O_NOFOLLOW yields a symlink fd that
	 * O_DIRECTORY then refuses).
	 */
	fd = open(cfg->share_dir, O_PATH | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC | O_NOCTTY);
	if (fd < 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "cannot open share_dir %s: %s",
			    cfg->share_dir, strerror(errno));
		return (-1);
	}
	if (fstat(fd, &st) != 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "cannot stat share_dir: %s", strerror(errno));
		(void)close(fd);
		return (-1);
	}
	if (!S_ISDIR(st.st_mode)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen, "share_dir is not a directory");
		(void)close(fd);
		return (-1);
	}
	if (!(st.st_mode & S_ISGID)) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "share_dir is not setgid (chmod g+s it)");
		(void)close(fd);
		return (-1);
	}
	if (st.st_gid != cfg->share_gid) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "share_dir group is %u, not share_gid %u",
			    (unsigned)st.st_gid, (unsigned)cfg->share_gid);
		(void)close(fd);
		return (-1);
	}
	if (st.st_uid != 0) {
		if (errbuf != NULL)
			snprintf(errbuf, errlen,
			    "share_dir is owned by %u, not root",
			    (unsigned)st.st_uid);
		(void)close(fd);
		return (-1);
	}
	cfg->share_fd = fd;
	return (0);
}

void
session_share_close(struct session_config *cfg)
{
	if (cfg->share_fd > 0)
		(void)close(cfg->share_fd);
	cfg->share_fd = 0;
}

/*
 * The xattr on the template image that marks an update in progress.  It
 * is set while the update session runs and cleared on a clean exit, so
 * a value that survives is a crashed update, and the image may be
 * inconsistent.  On the store (XFS) user xattrs are always available;
 * where they are not, the mark degrades to absent (a warning): crash
 * detection is lost, but the writers are still serialized -- the monitor
 * flock, and under it the VMM's own write lease on the image.
 */
#define SESSION_TEMPLATE_XATTR	"user.swm_template_dirty"

/*
 * Take a template's monitor lock and mark its image dirty for the
 * update.  This is not the one-writer authority: two VMMs writing one
 * image are serialized by the VMM's own F_OFD_SETLK write lease on the
 * disk fd (vmm/virtio_blk.c vblk_start).  The flock here is the earlier,
 * clearer refusal -- a second updater of the same image inode is turned
 * away at the monitor, before any guest starts, across monitor processes
 * too -- and the anchor for the dirty mark: a mark left by an earlier
 * crash refuses the start unless cfg->resume acknowledges it.  On success
 * *lock_fd holds the flock for the session's life; the caller passes it
 * to session_template_unlock at the end.
 */
int
session_template_lock(const struct session_config *cfg, int *lock_fd,
    char *errbuf, size_t errlen)
{
	struct as_session	 as;
	int			 fd, rv = -1;
	char			 proc[64];

	*lock_fd = -1;
	if (cfg->disk_fd <= 0) {	/* validate + vm_files_open guarantee it */
		snprintf(errbuf, errlen, "template %s: no image to lock",
		    cfg->name);
		return (-1);
	}
	/*
	 * Lock the very inode the VMM will write, not a fresh open of the
	 * compositor's path: reopen the already-validated disk_fd through
	 * /proc/self/fd, so the flock and the dirty mark provably land on
	 * that inode with no path for the compositor to race.  It is a new
	 * open file description, so the monitor holds this flock alone and
	 * closing it does not disturb the VMM's own lock on disk_fd.  The
	 * reopen is as the session's own uid, never the root monitor.
	 */
	if (as_session_begin(cfg, &as) != 0) {
		snprintf(errbuf, errlen, "template %s: cannot drop to uid %u: %s",
		    cfg->name, (unsigned)cfg->run_uid, strerror(errno));
		as_session_end(&as);
		return (-1);
	}
	(void)snprintf(proc, sizeof(proc), "/proc/self/fd/%d", cfg->disk_fd);
	fd = open(proc, O_RDWR | O_CLOEXEC | O_NOCTTY);	/* a magic link: follow it */
	if (fd < 0) {
		snprintf(errbuf, errlen, "template %s: cannot reopen the image: %s",
		    cfg->name, strerror(errno));
		goto out;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		snprintf(errbuf, errlen,
		    "template %s: the image is in use by another update",
		    cfg->name);
		(void)close(fd);
		goto out;
	}
	/*
	 * Existence, not value: a size query (NULL, 0) so any set marker,
	 * whatever its bytes, reads as dirty.
	 */
	if (fgetxattr(fd, SESSION_TEMPLATE_XATTR, NULL, 0) >= 0 &&
	    !cfg->resume) {
		snprintf(errbuf, errlen, "template %s: dirty from an "
		    "interrupted update; set session_resume to clear",
		    cfg->name);
		(void)close(fd);
		goto out;
	}
	if (fsetxattr(fd, SESSION_TEMPLATE_XATTR, "1", 1, 0) != 0) {
		if (errno != ENOTSUP) {
			snprintf(errbuf, errlen,
			    "template %s: cannot mark the image dirty: %s",
			    cfg->name, strerror(errno));
			(void)close(fd);
			goto out;
		}
		warnx("template %s: the image has no xattrs; crash detection "
		    "is off, the writers are still serialized", cfg->name);
	}
	*lock_fd = fd;
	rv = 0;
out:
	as_session_end(&as);
	return (rv);
}

/*
 * Release a template's lock at the end of its session.  A clean exit
 * clears the dirty mark so the next start is allowed; any other end
 * leaves it, so the next start refuses until resumed.  Closing the fd
 * releases the flock.
 */
void
session_template_unlock(int lock_fd, int clean)
{
	if (lock_fd < 0)
		return;
	if (clean)
		(void)fremovexattr(lock_fd, SESSION_TEMPLATE_XATTR);
	(void)close(lock_fd);
}

int
session_same_inode(int fd, const char *path)
{
	struct stat	fst, pst;

	if (fstat(fd, &fst) != 0 || stat(path, &pst) != 0)
		return (-1);
	return (fst.st_dev == pst.st_dev && fst.st_ino == pst.st_ino);
}

/* A directory root's, no group or other write: 1 if so. */
static int
root_dir_ok(const struct stat *st)
{
	return (S_ISDIR(st->st_mode) && st->st_uid == 0 &&
	    (st->st_mode & (S_IWGRP | S_IWOTH)) == 0);
}

/* The filesystems a root may be on: local, their owners the disk's. */
static const uint64_t	root_fs_magic[] = {
	XFS_SUPER_MAGIC, EXT4_SUPER_MAGIC /* ext2/3 too */, BTRFS_SUPER_MAGIC,
	TMPFS_MAGIC, EROFS_SUPER_MAGIC_V1, SQUASHFS_MAGIC,
};
#define N_ROOT_FS_MAGIC	\
	(sizeof(root_fs_magic) / sizeof(root_fs_magic[0]))

/* statmount of mount id, the fields in mask, into sm of len bytes. */
static int
mount_stat(uint64_t id, uint64_t mask, struct statmount *sm, size_t len)
{
	struct mnt_id_req	req;

	memset(&req, 0, sizeof(req));
	req.size = MNT_ID_REQ_SIZE_VER0;
	req.mnt_id = id;
	req.param = mask;
	return ((int)syscall(SYS_statmount, &req, sm, len, 0));
}

/*
 * The mount id and every mount below it whose mount point lies under
 * path: each on a filesystem of root_fs_magic, none idmapped.  A mount
 * whose mount point is elsewhere is not followed: nothing of the root is
 * below it.  Each is checked once, whether listmount gives a mount's
 * children or its whole subtree (7.1 gives the subtree).  0, or -1 with
 * errbuf filled.
 */
#define ROOT_MOUNTS_MAX	64		/* mounts under one root */
#define STATMOUNT_BUF	4096		/* a statmount and its strings */

static int
root_mounts_ok(uint64_t id, const char *path, char *errbuf, size_t errlen)
{
	union {
		struct statmount	sm;
		char			b[STATMOUNT_BUF];
	}		u;
	struct mnt_id_req	req;
	const uint64_t	want = STATMOUNT_SB_BASIC | STATMOUNT_MNT_BASIC |
			    STATMOUNT_MNT_POINT;
	uint64_t	todo[ROOT_MOUNTS_MAX], kids[ROOT_MOUNTS_MAX];
	uint64_t	seen[ROOT_MOUNTS_MAX];
	size_t		i, j, ntodo = 0, nseen = 0;
	ssize_t		n, k;
	int		first = 1;

	todo[ntodo++] = seen[nseen++] = id;
	while (ntodo > 0) {
		id = todo[--ntodo];
		memset(&u, 0, sizeof(u));
		if (mount_stat(id, want, &u.sm, sizeof(u)) != 0 ||
		    (u.sm.mask & want) != want) {
			snprintf(errbuf, errlen, "rootfs %s: statmount: %s",
			    path, strerror(errno));
			return (-1);
		}
		for (i = 0; i < N_ROOT_FS_MAGIC; i++)
			if (u.sm.sb_magic == root_fs_magic[i])
				break;
		if (i == N_ROOT_FS_MAGIC ||
		    (u.sm.mnt_attr & MOUNT_ATTR_IDMAP) != 0) {
			snprintf(errbuf, errlen, "rootfs %s: %s is on a %s "
			    "filesystem (magic %#llx)", path, first ? path :
			    u.sm.str + u.sm.mnt_point,
			    i == N_ROOT_FS_MAGIC ? "non-local" : "idmapped",
			    (unsigned long long)u.sm.sb_magic);
			return (-1);
		}
		first = 0;
		memset(&req, 0, sizeof(req));
		req.size = MNT_ID_REQ_SIZE_VER0;
		req.mnt_id = id;
		do {
			n = syscall(SYS_listmount, &req, kids,
			    ROOT_MOUNTS_MAX, 0);
			if (n < 0) {
				snprintf(errbuf, errlen, "rootfs %s: listmount: "
				    "%s", path, strerror(errno));
				return (-1);
			}
			for (k = 0; k < n; k++) {
				memset(&u, 0, sizeof(u));
				if (mount_stat(kids[k], STATMOUNT_MNT_POINT,
				    &u.sm, sizeof(u)) != 0 || (u.sm.mask &
				    STATMOUNT_MNT_POINT) == 0) {
					snprintf(errbuf, errlen, "rootfs %s: "
					    "statmount: %s", path,
					    strerror(errno));
					return (-1);
				}
				if (!path_at_or_under(u.sm.str +
				    u.sm.mnt_point, path))
					continue;
				for (j = 0; j < nseen && seen[j] != kids[k]; j++)
					;
				if (j < nseen)
					continue;
				if (nseen == ROOT_MOUNTS_MAX) {
					snprintf(errbuf, errlen, "rootfs %s: "
					    "more than %d mounts", path,
					    ROOT_MOUNTS_MAX);
					return (-1);
				}
				todo[ntodo++] = seen[nseen++] = kids[k];
			}
			if (n > 0)
				req.param = kids[n - 1];
		} while (n == ROOT_MOUNTS_MAX);
	}
	return (0);
}

int
session_rootfs_pin(const char *path, const char *store, int *pin,
    char *errbuf, size_t errlen)
{
	struct statx	sx;
	struct stat	st;
	char		walk[SESSION_PATH_MAX], *part, *save;
	size_t		at = 0;
	int		fd, nfd, e;

	*pin = -1;
	if (strcmp(path, "/") == 0 && !session_host_rootfs_ok()) {
		snprintf(errbuf, errlen, "rootfs /: the host's root, a dev "
		    "build's alone, with its flag");
		return (-1);
	}
	if (strcmp(path, "/") != 0 && !session_store_path_valid(store, path)) {
		snprintf(errbuf, errlen, "rootfs %s: not %s/<label>", path,
		    store);
		return (-1);
	}
	if (strlcpy(walk, path, sizeof(walk)) >= sizeof(walk)) {
		snprintf(errbuf, errlen, "rootfs %s: too long", path);
		return (-1);
	}
	if ((fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC)) == -1) {
		snprintf(errbuf, errlen, "rootfs %s: %s", path,
		    strerror(errno));
		return (-1);
	}
	/* From "/", a part at a time, each root's; never through a link. */
	for (part = strtok_r(walk, "/", &save);; part = strtok_r(NULL, "/",
	    &save)) {
		if (fstat(fd, &st) != 0 || !root_dir_ok(&st)) {
			snprintf(errbuf, errlen, "rootfs %s: %.*s is not "
			    "root's, or group or other can write it", path,
			    at == 0 ? 1 : (int)at, path);
			(void)close(fd);
			return (-1);
		}
		if (part == NULL)
			break;
		at = (size_t)(part - walk) + strlen(part);
		nfd = openat(fd, part, O_PATH | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC);
		e = errno;
		(void)close(fd);
		if ((fd = nfd) == -1) {
			snprintf(errbuf, errlen, "rootfs %s: %.*s: %s", path,
			    (int)at, path, e == ENOTDIR || e == ELOOP ?
			    "not a directory (a link?)" : strerror(e));
			return (-1);
		}
	}
	/* "/" (the tests'): the owner rule alone. */
	if (strcmp(path, "/") != 0) {
		if (statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID_UNIQUE,
		    &sx) != 0 ||
		    (sx.stx_mask & STATX_MNT_ID_UNIQUE) == 0) {
			snprintf(errbuf, errlen, "rootfs %s: its mount's id: %s",
			    path, strerror(errno));
			(void)close(fd);
			return (-1);
		}
		if (root_mounts_ok(sx.stx_mnt_id, path, errbuf, errlen) != 0) {
			(void)close(fd);
			return (-1);
		}
	}
	*pin = fd;
	return (0);
}

/*
 * rel beneath the pinned root, a part at a time: every directory on the
 * way root's with no group or other write, never a link, never "." or
 * "..".  Its last part: its fstat into *last; a link is refused unless
 * follow and it is a top-level one, when its target is walked the same
 * way and returned.  1 when there, 0 when a part is absent, -1 otherwise
 * (with errbuf filled).
 */
static int
tree_walk(int pin, const char *rel, int follow, struct stat *last,
    char *errbuf, size_t errlen)
{
	struct stat	 st;
	char		 walk[SESSION_PATH_MAX], lk[SESSION_PATH_MAX];
	char		*part, *next, *save;
	ssize_t		 n;
	int		 fd, nfd, e;

	if (strlcpy(walk, rel, sizeof(walk)) >= sizeof(walk)) {
		snprintf(errbuf, errlen, "rootfs: %s: too long", rel);
		return (-1);
	}
	if ((fd = dup(pin)) == -1) {
		snprintf(errbuf, errlen, "rootfs: %s: %s", rel, strerror(errno));
		return (-1);
	}
	for (part = strtok_r(walk, "/", &save); part != NULL; part = next) {
		next = strtok_r(NULL, "/", &save);
		if (strcmp(part, ".") == 0 || strcmp(part, "..") == 0) {
			(void)close(fd);
			snprintf(errbuf, errlen, "rootfs: %s: a \".\" or \"..\"",
			    rel);
			return (-1);
		}
		nfd = openat(fd, part, O_PATH | O_NOFOLLOW | O_CLOEXEC);
		e = errno;
		(void)close(fd);
		if ((fd = nfd) == -1) {
			if (e == ENOENT)
				return (0);
			snprintf(errbuf, errlen, "rootfs: %s: %s", rel,
			    strerror(e));
			return (-1);
		}
		if (fstat(fd, &st) != 0) {
			e = errno;
			(void)close(fd);
			snprintf(errbuf, errlen, "rootfs: %s: %s", rel,
			    strerror(e));
			return (-1);
		}
		if (next == NULL)
			break;
		if (!root_dir_ok(&st)) {
			(void)close(fd);
			snprintf(errbuf, errlen, "rootfs: %.*s, above %s, is "
			    "not a directory root's with no group or other "
			    "write", (int)(part - walk) + (int)strlen(part),
			    rel, rel);
			return (-1);
		}
	}
	(void)close(fd);
	if (part == NULL) {
		snprintf(errbuf, errlen, "rootfs: an empty path");
		return (-1);
	}
	if (!S_ISLNK(st.st_mode)) {
		*last = st;
		return (1);
	}
	/*
	 * A link: refused, but a top-level one (lib, bin) when follow, whose
	 * target -- beneath the root, whether it names it from / or not --
	 * is walked the same way, a part at a time, and itself no link.
	 */
	if (!follow || strchr(rel, '/') != NULL) {
		snprintf(errbuf, errlen, "rootfs: %s is a link", rel);
		return (-1);
	}
	if ((n = readlinkat(pin, rel, lk, sizeof(lk))) <= 0 ||
	    (size_t)n == sizeof(lk)) {
		snprintf(errbuf, errlen, "rootfs: %s: its link: %s", rel,
		    n < 0 ? strerror(errno) : "too long");
		return (-1);
	}
	lk[n] = '\0';
	return (tree_walk(pin, lk[0] == '/' ? lk + 1 : lk, 0, last, errbuf,
	    errlen));
}

/* A regular file root's, no group or other write: 1 if so. */
static int
root_file_ok(const struct stat *st)
{
	return (S_ISREG(st->st_mode) && st->st_uid == 0 &&
	    (st->st_mode & (S_IWGRP | S_IWOTH)) == 0);
}

/*
 * What root reads from a store root before its drop, beneath it: the
 * users the passwd overlay copies, files root's with no group or other
 * write, walked with no link; absent is no fault.
 */
static int
tree_files_ok(int pin, const char *root, char *errbuf, size_t errlen)
{
	static const char	*files[] = { "etc/passwd", "etc/group" };
	struct stat		 st;
	size_t			 i;
	int			 r;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if ((r = tree_walk(pin, files[i], 0, &st, errbuf, errlen)) ==
		    -1)
			return (-1);
		if (r == 1 && !root_file_ok(&st)) {
			snprintf(errbuf, errlen, "rootfs %s: /%s, which root "
			    "reads, is not a file root's with no group or "
			    "other write", root, files[i]);
			return (-1);
		}
	}
	return (0);
}

/*
 * The fixed names real directories, never links; etc root's.  In "/"
 * .old_root and share may be absent: the launcher makes them there.
 */
static int
tree_fixed_ok(int pin, const struct session_config *cfg, char *errbuf,
    size_t errlen)
{
	static const char	*fixed[] = {
		".old_root", "proc", "sys", "tmp", "var", "var/tmp", "run",
		"dev", "etc", "share",
	};
	struct stat		 st;
	size_t			 i;
	int			 host = strcmp(cfg->rootfs, "/") == 0, etc;

	for (i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
		if (strcmp(fixed[i], "share") == 0 && !cfg->share)
			continue;
		if (fstatat(pin, fixed[i], &st, AT_SYMLINK_NOFOLLOW) != 0) {
			if (errno == ENOENT && host && (strcmp(fixed[i],
			    ".old_root") == 0 || strcmp(fixed[i], "share") == 0))
				continue;
			snprintf(errbuf, errlen, "rootfs %s: /%s: %s",
			    cfg->rootfs, fixed[i], strerror(errno));
			return (-1);
		}
		etc = strcmp(fixed[i], "etc") == 0;
		if (!S_ISDIR(st.st_mode) || (etc && !root_dir_ok(&st))) {
			snprintf(errbuf, errlen, "rootfs %s: /%s is not a "
			    "directory%s", cfg->rootfs, fixed[i], etc ?
			    " root's with no group or other write" : "");
			return (-1);
		}
	}
	return (0);
}

/* Each mount's dst in the tree, but under the launcher's tmpfs (none is
 * made). */
static int
tree_dsts_ok(int pin, const struct session_config *cfg, char *errbuf,
    size_t errlen)
{
	struct stat	 st;
	const char	*dst;
	int		 i, r, isdir;

	for (i = 0; i < cfg->nmounts; i++) {
		dst = cfg->mounts[i].dst;
		if (launcher_tmpfs(dst) != NULL)
			continue;
		if (stat(cfg->mounts[i].src, &st) != 0) {
			snprintf(errbuf, errlen, "session_mount src %s: %s",
			    cfg->mounts[i].src, strerror(errno));
			return (-1);
		}
		isdir = S_ISDIR(st.st_mode);
		if ((r = tree_walk(pin, dst + 1, 0, &st, errbuf, errlen)) == -1)
			return (-1);
		if (r == 0 || (S_ISDIR(st.st_mode) != 0) != isdir) {
			snprintf(errbuf, errlen, "session_mount dst %s: %s in "
			    "the root; make it there, or mount under /tmp or "
			    "/run", dst, r == 0 ? "not" : isdir ?
			    "not a directory" : "a directory");
			return (-1);
		}
	}
	return (0);
}

int
session_rootfs_ok(int pin, const struct session_config *cfg, char *errbuf,
    size_t errlen)
{
	struct stat	st;

	if (tree_fixed_ok(pin, cfg, errbuf, errlen) != 0)
		return (-1);
	if (strcmp(cfg->rootfs, "/") != 0) {
		if (!(tree_walk(pin, "usr/bin", 0, &st, errbuf, errlen) == 1 &&
		    S_ISDIR(st.st_mode)) && !(tree_walk(pin, "bin", 1, &st,
		    errbuf, errlen) == 1 && S_ISDIR(st.st_mode))) {
			snprintf(errbuf, errlen, "rootfs %s: no /bin or "
			    "/usr/bin", cfg->rootfs);
			return (-1);
		}
		if (tree_files_ok(pin, cfg->rootfs, errbuf, errlen) != 0)
			return (-1);
	}
	return (tree_dsts_ok(pin, cfg, errbuf, errlen));
}

/*
 * Whether the blob's initramfs, one of the tree's two archives, goes to
 * the VMM, read again here with fstat while the file is within its
 * bound: the guest's kernel unpacks it into the guest's RAM before PID
 * 1 could refuse it.  The native-context overlay only on native context,
 * within NCTX_MESA_MAX; the GSP firmware only to a VM with a whole GPU
 * (vfio_group, which has no -G), within GPU_FW_MAX; the machine's
 * firmware to the trunk with its NICs, within KEYS_FIRMWARE_CPIO_MAX.
 * Venus and no GPU get neither.
 */
static int
archive_given(const struct session_config *cfg)
{
	struct stat	st;

	if (fstat(cfg->initrd_fd, &st) != 0 || !S_ISREG(st.st_mode))
		return (0);
	/* The trunk's: its NICs' firmware (mon_netfw.h), beside its NICs. */
	if (cfg->net == SESSION_NET_TRUNK)
		return (cfg->vfio_group[0] > 0 &&
		    st.st_size <= (off_t)KEYS_FIRMWARE_CPIO_MAX);
	if (cfg->kind == SESSION_KIND_VM && cfg->net != SESSION_NET_TRUNK &&
	    cfg->vfio_group[0] > 0)
		return (st.st_size <= (off_t)GPU_FW_MAX);
	return (cfg->vm_gpu != NULL && strcmp(cfg->vm_gpu, "nctx") == 0 &&
	    st.st_size <= (off_t)NCTX_MESA_MAX);
}

int
session_bus_fds(const struct session_config *cfg, int *keep)
{
	int	n = 0, whole, s, k;

	/* Whole devices: -C and each -V, and no -G, so no -R or -E. */
	whole = cfg->kind == SESSION_KIND_VM && cfg->vfio_group[0] > 0;

	if (cfg->bus_fd >= 0)
		keep[n++] = cfg->bus_fd;
	if (cfg->kernel_fd > 0)
		keep[n++] = cfg->kernel_fd;
	if (cfg->initrd_fd > 0 && (cfg->kernel_path != NULL ||
	    archive_given(cfg)))
		keep[n++] = cfg->initrd_fd;	/* -i, as session_bus_argv */
	if (cfg->disk_fd > 0)
		keep[n++] = cfg->disk_fd;
	if (cfg->qz_fd > 0)
		keep[n++] = cfg->qz_fd;		/* -Q, the quiesce */
	if (cfg->hot_fd > 0)
		keep[n++] = cfg->hot_fd;	/* -H, the hot-plug slot */
	if (cfg->diskvm && cfg->fuse_fd > 0)
		keep[n++] = cfg->fuse_fd;	/* -x, its /dev/fuse */
	if (cfg->backup && cfg->backup_place > 0)
		keep[n++] = cfg->backup_place;	/* -b, the place's disk */
	if (cfg->backup && cfg->backup_point > 0)
		keep[n++] = cfg->backup_point;	/* -r, the point */
	if (cfg->kvm_fd > 0)
		keep[n++] = cfg->kvm_fd;
	if (cfg->gfx_fd > 0 && !whole)
		keep[n++] = cfg->gfx_fd;	/* -R, the 3D path's socket */
	if (cfg->gfx_frame > 0 && cfg->kind == SESSION_KIND_GFX)
		keep[n++] = cfg->gfx_frame;	/* -F, the frame channel */
	if (cfg->gfx_import > 0 && cfg->kind == SESSION_KIND_GFX)
		keep[n++] = cfg->gfx_import;	/* -I, the import channel */
	if (cfg->gfx_end > 0 && !whole)
		keep[n++] = cfg->gfx_end;	/* -E: the end pipe */
	if (whole) {
		keep[n++] = cfg->vfio_container;	/* -C */
		for (k = 0; k < SESSION_VFIO_GROUPS &&
		    cfg->vfio_group[k] > 0; k++)
			keep[n++] = cfg->vfio_group[k];	/* -V */
	}
	if (cfg->share && cfg->share_fd > 0)
		keep[n++] = cfg->share_fd;	/* the pinned share dirfd */
	if (cfg->net_fd > 0)
		keep[n++] = cfg->net_fd;	/* tap, client end, trunk ctl */
	if (cfg->gfxvm && cfg->kind == SESSION_KIND_VM) {
		keep[n++] = cfg->gfxvm_ctl;	/* -W */
		for (s = 0; s < (int)GFXVM_GFX_UIDS; s++)
			for (k = 0; k < 3 && cfg->gfxvm_y[s][0] > 0; k++)
				keep[n++] = cfg->gfxvm_y[s][k];	/* -Y */
	}
	return (n);
}

/*
 * One argument, formatted into buf after the ones before it; the
 * pointer to it, or NULL when it does not fit.
 */
static char *
__attribute__((__format__(__printf__, 4, 5)))
argfmt(char *buf, size_t len, size_t *off, const char *fmt, ...)
{
	va_list	 ap;
	char	*p;
	int	 n;

	if (*off >= len)
		return (NULL);
	p = buf + *off;
	va_start(ap, fmt);
	n = vsnprintf(p, len - *off, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= len - *off)
		return (NULL);
	*off += (size_t)n + 1;
	return (p);
}

/* A descriptor's number, into buf. */
static char *
argnum(int fd, char *buf, size_t len, size_t *off)
{
	return (argfmt(buf, len, off, "%d", fd));
}

/*
 * At most forty-four: the program, the bus, a kernel and an initramfs
 * each with its digest (-k -K -i -I), a disk (-b), /dev/kvm (-M), the
 * GPU device's path (-G) and on a 3D path its socket to vmm-gfx and the
 * end pipe (-R -E), a whole GPU's container, group and functions (-C -V
 * -A), a share dirfd, its group and its sessions (-s -g -S), a NIC and
 * its ip= (-n -N), a VM's RAM (-m), its vcpus (-c), a VM's user (-u),
 * and the NULL end.  A session VM's quiesce and hot-plug slot (-Q -H)
 * are four more: they fit, as a whole GPU's six (-C -V -A) and a 3D
 * path's six (-G -R -E) never come together.
 * The trunk's resolver (-D) and its time servers (-P), four, come only
 * where -G, -s, -g, -S, -N and -u, twelve, never do; its NICs (-C, a -V
 * a group, -A) as a whole GPU's, with up to SESSION_VFIO_GROUPS -V.
 * A disk VM's /dev/fuse and user (-x -u), four, come where -f, -b, -G
 * and -s never do.
 * -S, -G and -A are the config's own text, not buf's.  The trunk's
 * text, each number at its longest: eleven descriptors (-f -k -i -b -M
 * -T -C and four -V), 12 bytes each with the NUL; the resolver, 16;
 * four time servers, 64; its RAM (-m), 21 -- 233 bytes.
 * A client's: eleven descriptors (-f -k -i -b -M -Q -H -s -n, and -R
 * -E or -C -V: a whole GPU has no 3D path), 132; its group (-g), 11;
 * its RAM, 21; its user (-u), a name of SESSION_USER_MAX and two uids,
 * 55; its vcpus (-c), 3 -- 222 bytes.
 * vmm-gfx's (-R) is less.  Past the buffer, the argv fails, never
 * truncates.
 */
_Static_assert(SESSION_ARGV_MAX >= 44, "the bus argv fits");
_Static_assert(SESSION_ARGBUF_MAX >= 11 * 12 + 11 + 21 +
    SESSION_USER_MAX + 23 + 3, "a client's argv text fits");
_Static_assert(SESSION_ARGBUF_MAX >= (7 + SESSION_VFIO_GROUPS) * 12 +
    INET_ADDRSTRLEN +
    NET_DHCP_NTP_MAX * INET_ADDRSTRLEN + 21, "the trunk's argv text fits");
_Static_assert(sizeof(((struct session_config *)0)->net_ntp) ==
    NET_DHCP_NTP_MAX * sizeof(uint32_t), "net_ntp holds the lease's most");

int
session_vm_vcpus(const struct session_config *cfg, long online)
{
	long	n;

	if (cfg->vm_vcpus > 0)
		return (cfg->vm_vcpus);
	n = SESSION_VCPUS_DEFAULT_MAX;
	if (online > 0 && online < n)
		n = online;
	if (cfg->cg_cpu_max != 0 && ((long)cfg->cg_cpu_max + 99) / 100 < n)
		n = ((long)cfg->cg_cpu_max + 99) / 100;
	return (n < 1 ? 1 : (int)n);
}

int
session_kind_gpu(int kind)
{
	return (kind == SESSION_KIND_CONTAINER);
}

int
session_bus_argv(const struct session_config *cfg, char **argv, char *buf,
    size_t len)
{
	size_t	off = 0;
	int	ac = 0, i;

	argv[ac++] = (char *)cfg->daemon_path;
	/*
	 * A VM's vmm-gfx: its path, its socket, its frame channel when it
	 * has one, and its name, nothing else (bin/vmm-gfx/vmm-gfx.c).
	 */
	if (cfg->kind == SESSION_KIND_GFX) {
		argv[ac++] = (char *)"-G";
		argv[ac++] = (char *)cfg->vm_gpu;
		argv[ac++] = (char *)"-R";
		if ((argv[ac++] = argnum(cfg->gfx_fd, buf, len, &off)) == NULL)
			return (-1);
		if (cfg->gfx_frame > 0) {
			argv[ac++] = (char *)"-F";
			if ((argv[ac++] = argnum(cfg->gfx_frame, buf, len,
			    &off)) == NULL)
				return (-1);
		}
		/* A gfx VM slot's: MAPX on its frame channel. */
		if (cfg->gfxvm)
			argv[ac++] = (char *)"-S";
		/* The screen's: its import channel. */
		if (cfg->gfx_import > 0) {
			argv[ac++] = (char *)"-I";
			if ((argv[ac++] = argnum(cfg->gfx_import, buf, len,
			    &off)) == NULL)
				return (-1);
		}
		argv[ac++] = (char *)"-n";
		argv[ac++] = (char *)cfg->name;
		argv[ac] = NULL;
		return (0);
	}
	if (cfg->bus_fd >= 0) {
		argv[ac++] = (char *)"-f";
		if ((argv[ac++] = argnum(cfg->bus_fd, buf, len, &off)) ==
		    NULL)
			return (-1);
	}
	if (cfg->kernel_fd > 0) {
		argv[ac++] = (char *)"-k";
		if ((argv[ac++] = argnum(cfg->kernel_fd, buf, len, &off)) ==
		    NULL)
			return (-1);
		/*
		 * A kernel opened with no kernel_path is the tree's signed
		 * blob (session_blob_open), resolved and verified from the
		 * signed index; the VMM gives it hvc0 for its console, and
		 * a config's own kernel ttyS0.  The descriptor does not say
		 * which, so we do.  The blob's one initramfs is the
		 * native-context overlay or the GSP firmware (session_nctx_open,
		 * session_gpufw_open), below.
		 */
		if (cfg->kernel_path == NULL)
			argv[ac++] = (char *)"-B";
		argv[ac++] = (char *)"-K";
		argv[ac++] = (char *)cfg->kernel_hash;
	}
	if (cfg->initrd_fd > 0 && (cfg->kernel_path != NULL ||
	    archive_given(cfg))) {
		argv[ac++] = (char *)"-i";
		if ((argv[ac++] = argnum(cfg->initrd_fd, buf, len, &off)) ==
		    NULL)
			return (-1);
		argv[ac++] = (char *)"-I";
		argv[ac++] = (char *)cfg->initrd_hash;
	}
	if (cfg->disk_fd > 0) {
		argv[ac++] = session_disk_ro(cfg) ? (char *)"-r" :
		    (char *)"-b";
		if ((argv[ac++] = argnum(cfg->disk_fd, buf, len, &off)) == NULL)
			return (-1);
	}
	if (cfg->qz_fd > 0) {
		argv[ac++] = (char *)"-Q";
		if ((argv[ac++] = argnum(cfg->qz_fd, buf, len, &off)) == NULL)
			return (-1);
	}
	if (cfg->hot_fd > 0) {
		argv[ac++] = (char *)"-H";
		if ((argv[ac++] = argnum(cfg->hot_fd, buf, len, &off)) == NULL)
			return (-1);
	}
	/* A disk VM: its /dev/fuse, and the container's user it serves as. */
	if (cfg->diskvm) {
		argv[ac++] = (char *)"-x";
		if ((argv[ac++] = argnum(cfg->fuse_fd, buf, len, &off)) ==
		    NULL)
			return (-1);
		argv[ac++] = (char *)"-u";
		if ((argv[ac++] = argfmt(buf, len, &off, "%s:%u:%u",
		    cfg->disk_user, (unsigned)cfg->disk_uid,
		    (unsigned)cfg->disk_uid)) == NULL)
			return (-1);
	}
	/* ttvm: headless, its place's disk, its point read-only. */
	if (cfg->backup) {
		argv[ac++] = (char *)"-p";
		if (cfg->backup_place > 0) {
			argv[ac++] = (char *)"-b";
			if ((argv[ac++] = argnum(cfg->backup_place, buf, len,
			    &off)) == NULL)
				return (-1);
		}
		if (cfg->backup_point > 0) {
			argv[ac++] = (char *)"-r";
			if ((argv[ac++] = argnum(cfg->backup_point, buf, len,
			    &off)) == NULL)
				return (-1);
		}
	}
	if (cfg->kvm_fd > 0) {
		argv[ac++] = (char *)"-M";
		if ((argv[ac++] = argnum(cfg->kvm_fd, buf, len, &off)) == NULL)
			return (-1);
	}
	/*
	 * The GPU device, on the path the monitor named (gpu_vmm_path); the
	 * net VM has no screen and gets none, nor does a VM with a whole
	 * GPU, which copies its frames into the window itself and has no
	 * virtio-gpu device: its VMM refuses every -G beside -V.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->net != SESSION_NET_TRUNK &&
	    cfg->vfio_group[0] <= 0 &&
	    cfg->vm_gpu != NULL && cfg->vm_gpu[0] != '\0') {
		argv[ac++] = (char *)"-G";
		argv[ac++] = (char *)cfg->vm_gpu;
		/* On a 3D path, its socket to vmm-gfx and the end pipe. */
		if (cfg->gfx_fd > 0) {
			argv[ac++] = (char *)"-R";
			if ((argv[ac++] = argnum(cfg->gfx_fd, buf, len,
			    &off)) == NULL)
				return (-1);
		}
		if (cfg->gfx_end > 0) {
			argv[ac++] = (char *)"-E";
			if ((argv[ac++] = argnum(cfg->gfx_end, buf, len,
			    &off)) == NULL)
				return (-1);
		}
	}
	/*
	 * Whole devices, the monitor's after the gate: the container, each
	 * group and the devices' functions -- a plain VM's GPU, the net
	 * VM's NICs, or the device VM's controllers, -O its role.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->vfio_group[0] > 0) {
		if (cfg->devvm)
			argv[ac++] = (char *)"-O";
		argv[ac++] = (char *)"-C";
		if ((argv[ac++] = argnum(cfg->vfio_container, buf, len,
		    &off)) == NULL)
			return (-1);
		for (i = 0; i < SESSION_VFIO_GROUPS &&
		    cfg->vfio_group[i] > 0; i++) {
			argv[ac++] = (char *)"-V";
			if ((argv[ac++] = argnum(cfg->vfio_group[i], buf, len,
			    &off)) == NULL)
				return (-1);
		}
		argv[ac++] = (char *)"-A";
		argv[ac++] = (char *)cfg->vfio_fns;
		/* For computing too: the guest hears it and makes uvm's nodes. */
		if (cfg->gpu_use == SESSION_GPU_COMPUTE)
			argv[ac++] = (char *)"-U";
	}
	/*
	 * The pinned share dirfd the VMM roots its FUSE server on, and the
	 * shared group the guest joins so the setgid share is writable.
	 */
	if (cfg->share && cfg->share_fd > 0) {
		argv[ac++] = (char *)"-s";
		if ((argv[ac++] = argnum(cfg->share_fd, buf, len, &off)) == NULL)
			return (-1);
		argv[ac++] = (char *)"-g";
		if ((argv[ac++] = argfmt(buf, len, &off, "%u",
		    (unsigned)cfg->share_gid)) == NULL)
			return (-1);
		/* Its sessions, the monitor's from the pins: named. */
		if (cfg->share_peers[0] != '\0') {
			argv[ac++] = (char *)"-S";
			argv[ac++] = (char *)cfg->share_peers;
		}
	}
	/* The NIC -- a nat guest's routed tap or a switch guest's port, from
	 * session_net_open -- and the guest's static ip= so the kernel brings
	 * it up at boot.  The port's switch end is the monitor's, not here. */
	if (cfg->net_fd > 0) {
		/* The trunk's control end instead: the device is the switch. */
		argv[ac++] = (char *)(cfg->net == SESSION_NET_TRUNK ? "-T" :
		    "-n");
		if ((argv[ac++] = argnum(cfg->net_fd, buf, len, &off)) == NULL)
			return (-1);
		if (cfg->net_ip[0] != '\0') {
			argv[ac++] = (char *)"-N";
			argv[ac++] = (char *)cfg->net_ip;
		}
	}
	/* The net VM's resolver and time servers, beside its NICs. */
	if (cfg->net == SESSION_NET_TRUNK) {
		if (cfg->net_devvm)
			argv[ac++] = (char *)"-L";
		/* Its clients' resolver, the operator's (net_dns). */
		if (cfg->net_dns != 0) {
			struct in_addr	in;
			char		a[INET_ADDRSTRLEN];

			argv[ac++] = (char *)"-D";
			in.s_addr = htonl(cfg->net_dns);
			(void)inet_ntop(AF_INET, &in, a, sizeof(a));
			if ((argv[ac++] = argfmt(buf, len, &off, "%s", a)) ==
			    NULL)
				return (-1);
		}
		/* Its time servers, the operator's (net_ntp). */
		if (cfg->net_ntp_n > 0) {
			char	l[NET_DHCP_NTP_MAX * INET_ADDRSTRLEN];

			argv[ac++] = (char *)"-P";
			if (net_ntp_list(cfg->net_ntp, cfg->net_ntp_n, l,
			    sizeof(l)) != 0 || (argv[ac++] = argfmt(buf, len,
			    &off, "%s", l)) == NULL)
				return (-1);
		}
	}
	/*
	 * The gfx VM's control socket and its slots' devices, the monitor's:
	 * -W, and -Y n:r:f:e for each.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->gfxvm) {
		int	s;

		argv[ac++] = (char *)"-W";
		if ((argv[ac++] = argnum(cfg->gfxvm_ctl, buf, len, &off)) ==
		    NULL)
			return (-1);
		for (s = 0; s < (int)GFXVM_GFX_UIDS &&
		    cfg->gfxvm_y[s][0] > 0; s++) {
			argv[ac++] = (char *)"-Y";
			if ((argv[ac++] = argfmt(buf, len, &off, "%d:%d:%d:%d",
			    s + 1, cfg->gfxvm_y[s][0], cfg->gfxvm_y[s][1],
			    cfg->gfxvm_y[s][2])) == NULL)
				return (-1);
		}
	}
	/* Guest RAM, when the session names it; else the VMM's default. */
	if (cfg->kind == SESSION_KIND_VM && cfg->vm_ram != 0) {
		argv[ac++] = (char *)"-m";
		if ((argv[ac++] = argfmt(buf, len, &off, "%llu",
		    (unsigned long long)cfg->vm_ram)) == NULL)
			return (-1);
	}
	/*
	 * A VM's user: the session's own uid, gid the same, which the
	 * VMM forwards to the guest verbatim.  The gfx VM and the screen VM
	 * have no user.
	 */
	if (cfg->kind == SESSION_KIND_VM && !monitor_vm(cfg)) {
		argv[ac++] = (char *)"-u";
		if ((argv[ac++] = argfmt(buf, len, &off, "%s:%u:%u",
		    cfg->name, (unsigned)cfg->session_uid,
		    (unsigned)cfg->session_uid)) == NULL)
			return (-1);
	}
	/*
	 * Last, its vcpus: the session's, or the default
	 * (session_vm_vcpus).  The net VM gets none: one, the VMM's own.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->net != SESSION_NET_TRUNK) {
		argv[ac++] = (char *)"-c";
		if ((argv[ac++] = argfmt(buf, len, &off, "%d",
		    session_vm_vcpus(cfg, sysconf(_SC_NPROCESSORS_ONLN)))) ==
		    NULL)
			return (-1);
	}
	argv[ac] = NULL;
	return (0);
}

/* Exit code for "killed by signal N" per POSIX convention. */
#define SIG_EXIT_BASE		128
_Static_assert(SESSION_EXIT_EXEC < SIG_EXIT_BASE,
    "a setup failure's exit must never read as a signal (propagate_exit)");

/* Signals forwarded between relay/reaper layers. */
static const int fwd_signals[] = {
	SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2
};
#define NFWD_SIGNALS	(sizeof(fwd_signals) / sizeof(fwd_signals[0]))

/*
 * Block the forwarded signal set.  Used before fork so the child
 * can install handlers before any signal arrives.  If oldmask is
 * non-NULL, the previous signal mask is stored there.
 */
static void
block_fwd_signals(sigset_t *oldmask)
{
	sigset_t	set;
	size_t		i;

	sigemptyset(&set);
	for (i = 0; i < NFWD_SIGNALS; i++)
		sigaddset(&set, fwd_signals[i]);
	(void)sigprocmask(SIG_BLOCK, &set, oldmask);
}

/*
 * Install a signal handler for all forwarded signals and restore
 * the signal mask.
 *
 * sa_flags is deliberately 0 (no SA_RESTART).  This is load-bearing:
 * the relay and reaper both block in waitpid(-1).  Without SA_RESTART,
 * signal delivery causes waitpid to return EINTR, which the loop
 * retries.  With SA_RESTART, waitpid would silently restart and the
 * caller could miss a child exit if SIGCHLD arrives during the
 * handler.  Do not add SA_RESTART.
 */
static void
install_fwd_handlers(void (*handler)(int), const sigset_t *oldmask)
{
	struct sigaction	sa;
	size_t			i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	for (i = 0; i < NFWD_SIGNALS; i++)
		(void)sigaction(fwd_signals[i], &sa, NULL);

	(void)sigprocmask(SIG_SETMASK, oldmask, NULL);
}

/*
 * Propagate a child's exit status.  For normal exit, call _exit
 * with the child's code.  For signal death, re-raise the signal
 * so the parent sees the correct wait status.
 *
 * The reaper is its namespace's init, which a signal it raises on
 * itself does not end: its child's signal death leaves it as exit
 * 128+n, the shell's convention.  The relay is no init, so an exit of
 * 128+n ends it by signal n, and the monitor sees a container's signal
 * death as it sees a VM's; in the reaper the raise is dropped and it
 * exits as before.  Only 129 to 159, the classic signals, and only one
 * whose default ends a process: an exit of 147 must never stop the
 * relay with SIGSTOP.  The relay is made never dumpable before it
 * relays, so the signal dumps no core of the monitor it was forked from.
 */
static void __attribute__((__noreturn__))
propagate_exit(int status, int fallback)
{
	int	termsig;

	if (WIFEXITED(status)) {
		termsig = WEXITSTATUS(status) - SIG_EXIT_BASE;
		switch (termsig) {
		case SIGCHLD:
		case SIGCONT:
		case SIGSTOP:
		case SIGTSTP:
		case SIGTTIN:
		case SIGTTOU:
		case SIGURG:
		case SIGWINCH:
			break;
		default:
			if (termsig > 0 && termsig <= SIGSYS) {
				signal(termsig, SIG_DFL);
				raise(termsig);
			}
			break;
		}
		_exit(WEXITSTATUS(status));
	}
	if (WIFSIGNALED(status)) {
		termsig = WTERMSIG(status);
		signal(termsig, SIG_DFL);
		raise(termsig);
		_exit(SIG_EXIT_BASE + termsig);
	}
	_exit(fallback);
}

/*
 * Signal forwarding for the intermediate child.
 * When the parent sends SIGTERM to kill the session, the intermediate
 * child relays it to the grandchild (PID 1 in the namespace).
 */
static volatile sig_atomic_t	relay_child_pid;

static void
relay_signal(int sig)
{
	if (relay_child_pid > 0)
		kill(relay_child_pid, sig);
}

/*
 * Intermediate child: relay signals to the grandchild and
 * wait for it to exit.  Never returns.
 *
 * oldmask is the signal mask to restore after handlers are
 * installed, closing the window between fork and handler setup.
 */
static void __attribute__((__noreturn__))
relay_and_exit(pid_t child, const sigset_t *oldmask)
{
	int	status;

	relay_child_pid = child;
	install_fwd_handlers(relay_signal, oldmask);

	for (;;) {
		if (waitpid(child, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			_exit(SESSION_EXIT_FORK);
		}
		break;
	}
	propagate_exit(status, SESSION_EXIT_FORK);
	/* NOTREACHED */
}

/* Forward declaration; defined after close_all_but(). */
static void __attribute__((__noreturn__))
child_exec(const struct session_config *cfg, pid_t launcher, int exefd);

/*
 * Signal forwarding for the PID 1 reaper.
 * Same pattern as relay_signal() but in the grandchild's address
 * space (separate process after fork, so the global is independent).
 */
static volatile sig_atomic_t	reaper_app_pid;

/*
 * The namespace's sweep once the app is gone: 5 s at most, after a
 * compositor's own 11 s (bin/scrotwmd/stop_budget.h), below dom0's 19 s.
 */
static const struct stop_plan	reaper_stop_plan = {
	.hup_ms = 1000,
	.term_ms = 2000,
	.kill_ms = 2000,
};

static void
reaper_signal(int sig)
{
	if (reaper_app_pid > 0)
		kill(reaper_app_pid, sig);
}

/*
 * PID 1 reaper: fork the actual application as a child, then
 * enter a waitpid loop that reaps both the app and any orphaned
 * descendants.  Without this, programs that double-fork (browsers,
 * daemons) would leave zombies because PID 1 never called waitpid.
 *
 * The great-grandchild calls child_exec() and becomes the target
 * application.  This process (PID 1) stays alive forwarding signals
 * and reaping until the app exits.
 */
static void __attribute__((__noreturn__))
reaper_exec(const struct session_config *cfg, const sigset_t *oldmask)
{
	pid_t	pid;
	int	status;

	block_fwd_signals(NULL);

	pid = fork();
	if (pid < 0)
		_exit(SESSION_EXIT_REAPER);
	if (pid == 0) {
		/* Great-grandchild: the actual application. */
		(void)sigprocmask(SIG_SETMASK, oldmask, NULL);
		child_exec(cfg, 0, -1);
		/* NOTREACHED */
	}

	/*
	 * PID 1 reaper.  It only needs waitpid(2) and kill(2) on its own
	 * children, so it takes the session's identity, then no caps.
	 *
	 * Then the parent-death signal.  The relay is this process's
	 * parent, and kill -9 on the relay — the session's host pid —
	 * is the one signal no relay can forward: PID 1 must die with
	 * it, and PID 1 dying takes the whole namespace, so no container
	 * outlives its pid and the compositor gets the bus EOF that is
	 * its only truth.  A parent-death signal is a kill(2) like any
	 * other: the relay runs as the session uid, so this must too,
	 * and the signal is set after the identity change, which would
	 * clear it.  Before seccomp, which forbids prctl.
	 */
	if (cfg->run_uid != 0)
		become(cfg->run_uid, cfg->run_gid, NULL, 0, 0);
	else if (drop_caps() != 0)
		_exit(SESSION_EXIT_CAPS);
	/* No getppid() recheck: PID-ns getppid() reads 0 — see the
	 * first arm in child_setup(). */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
		_exit(SESSION_EXIT_PDEATH);
	if (cfg->seccomp != SESSION_SECCOMP_NONE &&
	    seccomp_reaper_install() != 0)
		_exit(SESSION_EXIT_SECCOMP);

	reaper_app_pid = pid;
	install_fwd_handlers(reaper_signal, oldmask);

	/*
	 * Reap loop: wait for any child.  When the app exits, break.
	 * All other exits are orphaned descendants being reaped.
	 */
	for (;;) {
		pid = waitpid(-1, &status, 0);
		if (pid < 0) {
			if (errno == EINTR)
				continue;
			_exit(SESSION_EXIT_REAPER);
		}
		if (pid == reaper_app_pid)
			break;
		/* Reaped an orphan; continue. */
	}

	/*
	 * The app gone, the rest of the namespace in order before this
	 * process ends it: the kernel's SIGKILL to each is the last step
	 * (stop_order.h), not the first.  A signal forwarded now has no
	 * target: the app's pid may be another's.
	 */
	reaper_app_pid = 0;
	{
		struct stop_res	res;
		pid_t		all = STOP_ALL;

		stop_order(&all, 1, &reaper_stop_plan, NULL, stop_reap_wait,
		    NULL, &res);
	}

	propagate_exit(status, SESSION_EXIT_REAPER);
	/* NOTREACHED */
}

/*
 * Close the descriptors lo..hi, hi of -1 meaning every one above lo.
 * close_range(2) (Linux 5.9+) with the sysconf walk as the fallback.
 */
static void
close_span(int lo, int hi)
{
	int	fd, max_fd;

	if (hi >= 0 && lo > hi)
		return;
#ifdef SYS_close_range
	if (syscall(SYS_close_range, (unsigned int)lo,
	    hi < 0 ? ~0U : (unsigned int)hi, 0) == 0)
		return;
#endif
	max_fd = (int)sysconf(_SC_OPEN_MAX);
	if (max_fd < 0)
		max_fd = 1024;
	if (hi < 0 || hi >= max_fd)
		hi = max_fd - 1;
	for (fd = lo; fd <= hi; fd++)
		(void)close(fd);
}

/*
 * Close every descriptor above stderr but the ones kept, and clear
 * close-on-exec on those: what the exec'd program inherits is
 * exactly the kept set — the bus, and for a VM the files the
 * launcher opened for it — and none of the launcher's own (DRM, GPU,
 * Wayland, the other sessions' ends).  keep is sorted in place;
 * duplicates and stdio in it are ignored.
 */
static void
close_all_but(int *keep, int n)
{
	int	i, j, t, lo, flags;

	for (i = 1; i < n; i++)
		for (j = i; j > 0 && keep[j - 1] > keep[j]; j--) {
			t = keep[j];
			keep[j] = keep[j - 1];
			keep[j - 1] = t;
		}
	lo = STDERR_FILENO + 1;
	for (i = 0; i < n; i++) {
		if (keep[i] < lo)
			continue;
		close_span(lo, keep[i] - 1);
		flags = fcntl(keep[i], F_GETFD);
		if (flags != -1)
			(void)fcntl(keep[i], F_SETFD, flags & ~FD_CLOEXEC);
		lo = keep[i] + 1;
	}
	close_span(lo, -1);
}

/*
 * Writable mount paths exempt from the read-only remount.
 * These are our own mounts (tmpfs, procfs, devpts), not host
 * bind mounts.
 */
static const char *rw_exempt[] = {
	"/proc",
	"/tmp",
	"/var/tmp",
	"/run",		/* the D-Bus system bus binds its socket here */
	"/dev",
	"/dev/pts",
	"/dev/shm",
};
#define N_RW_EXEMPT	(sizeof(rw_exempt) / sizeof(rw_exempt[0]))

/* Limits for remount_recursive_ro mountinfo parsing. */
#define MOUNTINFO_BUFSZ		65536
#define MOUNTINFO_MAX		1024

/*
 * Remount all host bind mounts read-only by walking
 * /proc/self/mountinfo.  Skips our own writable mounts
 * (tmpfs, procfs, devpts) and user-specified RW bind mounts.
 *
 * A single MS_REMOUNT|MS_RDONLY|MS_BIND on "/" only affects the
 * root mount itself — nested mounts from the recursive bind of
 * the host rootfs keep their original read-write state.  Walking
 * mountinfo and remounting each individually is the proven approach
 * used by runc and bubblewrap.
 *
 * Must be called after /proc is mounted.
 */
static int
remount_recursive_ro(const struct session_config *cfg)
{
	char	*mpoints[MOUNTINFO_MAX];
	char	*line, *end, *p, *mp;
	size_t	 i;
	ssize_t	 r;
	int	 fd, j, n, total, skip, have_home;
	char	 buf[MOUNTINFO_BUFSZ];
	char	 home[SESSION_PATH_MAX];

	have_home = cfg->home != NULL &&
	    session_home_path(cfg, home, sizeof(home)) == 0;

	fd = open("/proc/self/mountinfo", O_RDONLY);
	if (fd < 0)
		return (-1);

	/* Read entire mountinfo; loop until EOF or buffer full. */
	total = 0;
	while (total < (int)sizeof(buf) - 1) {
		r = read(fd, buf + total, sizeof(buf) - 1 - total);
		if (r < 0) {
			(void)close(fd);
			return (-1);
		}
		if (r == 0)
			break;
		total += (int)r;
	}
	(void)close(fd);

	if (total <= 0)
		return (-1);

	/* Detect truncation: mountinfo didn't fit in buffer. */
	if (total == (int)sizeof(buf) - 1)
		return (-1);
	buf[total] = '\0';

	/* Parse mount points from mountinfo. */
	n = 0;
	line = buf;
	while (line != NULL && *line != '\0' && n < MOUNTINFO_MAX) {
		end = strchr(line, '\n');
		if (end != NULL)
			*end = '\0';

		/*
		 * mountinfo format:
		 * id parent major:minor root mount_point ...
		 * Skip to the 5th field (mount_point).
		 */
		p = line;
		for (j = 0; j < 4 && *p != '\0'; j++) {
			while (*p != '\0' && *p != ' ')
				p++;
			while (*p == ' ')
				p++;
		}
		mp = p;
		while (*p != '\0' && *p != ' ')
			p++;
		*p = '\0';

		mpoints[n++] = mp;
		line = (end != NULL) ? end + 1 : NULL;
	}

	/* Detect array overflow. */
	if (n == MOUNTINFO_MAX && line != NULL && *line != '\0')
		return (-1);

	/*
	 * Remount leaf-first (reverse order) so children are
	 * made read-only before parents.
	 */
	for (j = n - 1; j >= 0; j--) {
		/* Skip our own writable mounts. */
		skip = 0;
		for (i = 0; i < N_RW_EXEMPT; i++) {
			if (strcmp(mpoints[j], rw_exempt[i]) == 0) {
				skip = 1;
				break;
			}
		}
		if (skip)
			continue;

		/* Skip render node bind mounts under /dev/dri/. */
		if (strncmp(mpoints[j], "/dev/dri/", 9) == 0)
			continue;

		/* Skip a rescue session's devices and disks: its tools. */
		if (cfg->rescue && (strncmp(mpoints[j], "/dev/", 5) == 0 ||
		    strcmp(mpoints[j], SESSION_SWMDATA_ROOT) == 0 ||
		    strcmp(mpoints[j], "/mnt") == 0))
			continue;

		/* Skip the share bind: it is writable by design. */
		if (cfg->share && strcmp(mpoints[j], "/share") == 0)
			continue;

		/* Skip the world's home: the one writable part of the root. */
		if (cfg->home != NULL && have_home &&
		    strcmp(mpoints[j], home) == 0)
			continue;

		/* Skip user-specified writable mounts. */
		for (i = 0; i < (size_t)cfg->nmounts; i++) {
			if (cfg->mounts[i].flags == SESSION_MOUNT_RW &&
			    strcmp(mpoints[j], cfg->mounts[i].dst) == 0) {
				skip = 1;
				break;
			}
		}
		if (skip)
			continue;

		/*
		 * Remount read-only.  Non-bind mounts (our tmpfs,
		 * procfs) fail with EINVAL — that's expected.
		 * Stale mount points (host mounts shadowed by our
		 * overlay, e.g. /dev/shm after we mount tmpfs on
		 * /dev) fail with ENOENT — also expected.
		 */
		if (mount(NULL, mpoints[j], NULL,
		    MS_REMOUNT | MS_RDONLY | MS_BIND |
		    MS_NOSUID | MS_NODEV, NULL) != 0 &&
		    errno != EINVAL && errno != ENOENT)
			return (-1);
	}

	return (0);
}

/* One line into a new file of the container's own /run, 0644, root's. */
static int
run_file_put(const char *path, const char *line)
{
	size_t	len = strlen(line);
	int	fd, rv;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) == -1)
		return (-1);
	rv = write(fd, line, len) == (ssize_t)len ? 0 : -1;
	if (close(fd) != 0)
		rv = -1;
	return (rv);
}

/*
 * A container on the switch, or on nat (byol), has its gateway as its
 * resolver: "nameserver <gateway>" in a file of its own /run (a tmpfs of
 * its mount namespace: nothing in dom0), bound read-only at
 * /etc/resolv.conf.  The gateway sends it on: the net VM, or the byol
 * monitor to the host's resolver (net_gw_dns, privsep.c).  A resolv.conf
 * that is a link into /run -- systemd-resolved's -- gets the file made
 * where it points, in that same tmpfs, as a VM's PID 1 does
 * (resolv_bind); a link anywhere else, or no resolv.conf, is refused.
 * Called after pivot_root, on the fresh /run and before any mount of the
 * compositor's: nothing on either path is its, and a nat container's
 * mounts never reach /run or /etc/resolv.conf (session_config_validate).
 * 0, or -1.
 */
static int
container_resolver(const struct session_config *cfg)
{
	struct net_tap		nt;
	struct stat		st;
	char			line[64], link[SESSION_PATH_MAX];
	char			path[SESSION_PATH_MAX];
	char			*p;
	ssize_t			n;

	if (lstat("/etc/resolv.conf", &st) != 0 ||
	    session_net_plan(cfg, &nt) != 0)
		return (-1);
	(void)snprintf(line, sizeof(line), "nameserver %u.%u.%u.%u\n",
	    nt.host_addr >> 24 & 0xff, nt.host_addr >> 16 & 0xff,
	    nt.host_addr >> 8 & 0xff, nt.host_addr & 0xff);
	if (S_ISLNK(st.st_mode)) {
		if ((n = readlink("/etc/resolv.conf", link,
		    sizeof(link))) <= 0 || (size_t)n == sizeof(link))
			return (-1);
		link[n] = '\0';
		/* /run/..., or ../run/... from /etc; never a ".." after. */
		p = strncmp(link, "/run/", 5) == 0 ? link + 5 :
		    strncmp(link, "../run/", 7) == 0 ? link + 7 : NULL;
		if (p == NULL || *p == '\0' || strstr(p, "..") != NULL ||
		    snprintf(path, sizeof(path), "/run/%s", p) >=
		    (int)sizeof(path))
			return (-1);
		/* Its directories, root's, in the tmpfs. */
		for (p = path + 5; (p = strchr(p, '/')) != NULL; p++) {
			*p = '\0';
			if (mkdir(path, 0755) != 0 && errno != EEXIST)
				return (-1);
			*p = '/';
		}
		return (run_file_put(path, line));
	}
	if (!S_ISREG(st.st_mode) ||
	    (mkdir("/run/swm", 0755) != 0 && errno != EEXIST) ||
	    run_file_put("/run/swm/resolv.conf", line) != 0 ||
	    mount("/run/swm/resolv.conf", "/etc/resolv.conf", NULL,
	    MS_BIND, NULL) != 0 ||
	    mount(NULL, "/etc/resolv.conf", NULL, MS_BIND | MS_REMOUNT |
	    MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		return (-1);
	return (0);
}

/*
 * A home's /points (SESSION_POINTS_ROOT): a tmpfs made detached, root's
 * 0755, nosuid, nodev, noexec, a few KiB and SESSION_POINTS_INODES
 * inodes, read-only, moved onto the root's /points.  The session's user
 * reads it and writes nothing in it; the monitor alone mounts a point at
 * /points/<hour>.  A root made before /points was: none, said, 0.  0, or
 * -1.
 */
int
session_points_mount(void)
{
	struct mount_attr	attr;
	char			inodes[16];
	int			fsfd, mfd = -1, dfd = -1, rv = -1;

	if ((dfd = mount_dst_open(SESSION_POINTS_ROOT, 1)) == -1) {
		if (errno != ENOENT)
			return (-1);
		warnx("points: the root has no " SESSION_POINTS_ROOT ": no "
		    "point mounts in this session");
		return (0);
	}
	(void)snprintf(inodes, sizeof(inodes), "%d", SESSION_POINTS_INODES);
	if ((fsfd = fsopen("tmpfs", FSOPEN_CLOEXEC)) == -1)
		goto out;
	if (fsconfig(fsfd, FSCONFIG_SET_STRING, "mode", "0755", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "size", "16k", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "nr_inodes", inodes, 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0) != 0 ||
	    (mfd = fsmount(fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_NOSUID |
	    MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC)) == -1) {
		(void)close(fsfd);
		goto out;
	}
	(void)close(fsfd);
	memset(&attr, 0, sizeof(attr));
	attr.attr_set = MOUNT_ATTR_RDONLY;
	if (mount_setattr(mfd, "", AT_EMPTY_PATH, &attr, sizeof(attr)) == 0 &&
	    move_mount(mfd, "", dfd, "", MOVE_MOUNT_F_EMPTY_PATH |
	    MOVE_MOUNT_T_EMPTY_PATH) == 0)
		rv = 0;
out:
	if (mfd != -1)
		(void)close(mfd);
	(void)close(dfd);
	return (rv);
}

/*
 * Post-pivot mount setup: /proc, /sys, /tmp, /run, the runtime dir,
 * /dev, GPU; the user mounts and the share cloned from the old root; the
 * old root detached; the passwd record and the bus; the clones placed;
 * remount read-only, set hostname.  Called in the grandchild after
 * pivot_root.
 */
static int
setup_rootfs_inner(const struct session_config *cfg)
{
	char	hostname[SESSION_NAME_MAX];
	int	mfd[SESSION_MOUNTS_MAX], misdir[SESSION_MOUNTS_MAX];
	int	sfd = -1, dfd = -1, m;

	if (mount_proc("/proc", NULL) != 0)
		return (-1);

	/*
	 * Mount /sys read-only.  Browsers (Chromium, Firefox) probe
	 * /sys/devices for GPU enumeration and PCI bus info.  Without
	 * it they crash or fall into error storms.
	 *
	 * EBUSY: rootfs="/" inherits the host's sysfs via the
	 * bind-mount — already present, nothing to do.
	 */
	if (mkdir("/sys", 0555) != 0 && errno != EEXIST)
		return (-1);
	if (mount("sysfs", "/sys", "sysfs",
	    MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY, NULL) != 0 &&
	    errno != EBUSY)
		return (-1);

	/* Mount /tmp — 512m for browser caches, profiles, crash dumps. */
	if (mkdir("/tmp", 01777) != 0 && errno != EEXIST)
		return (-1);
	if (mount("tmpfs", "/tmp", "tmpfs",
	    MS_NOSUID | MS_NODEV, "size=512m") != 0)
		return (-1);

	/*
	 * /var/tmp, as /tmp: vi's recovery files, mktemp -p /var/tmp, package
	 * tools' scratch.  128m: those are small, and a tmpfs is RAM.
	 */
	if (mkdir("/var/tmp", 01777) != 0 && errno != EEXIST)
		return (-1);
	if (mount("tmpfs", "/var/tmp", "tmpfs",
	    MS_NOSUID | MS_NODEV, "mode=1777,size=128m") != 0)
		return (-1);

	/*
	 * /run, writable, for the session's D-Bus system bus socket
	 * (/run/dbus/system_bus_socket).  The rootfs is remounted read-only
	 * below, so without a tmpfs here the bus has nowhere to bind.  Its
	 * directory the session uid's: the bus runs as that uid (child_exec).
	 */
	if (mkdir("/run", 0755) != 0 && errno != EEXIST)
		return (-1);
	if (mount("tmpfs", "/run", "tmpfs",
	    MS_NOSUID | MS_NODEV, "mode=0755,size=16m") != 0)
		return (-1);
	if (session_dbus_dir(cfg->run_uid, cfg->run_gid) != 0)
		return (-1);

	/*
	 * A container on the switch or on nat: its gateway, its resolver.  A
	 * rescue session's is its own image's.
	 */
	if (cfg->kind == SESSION_KIND_CONTAINER && !cfg->rescue &&
	    (cfg->net == SESSION_NET_SWITCH || cfg->net == SESSION_NET_NAT) &&
	    container_resolver(cfg) != 0)
		return (-1);

	/*
	 * A runtime dir the session owns.  A session that runs as its
	 * own uid (a container) has no passwd home, and the sticky,
	 * world-writable /tmp is not the private 0700 dir Wayland wants
	 * for XDG_RUNTIME_DIR.  Make one it owns; child_exec points the
	 * environment at it.  Skipped when run_uid is 0 (no id change --
	 * the session stays the launcher, and /tmp stands in).
	 */
	if (cfg->run_uid != 0) {
		if (mkdir(SESSION_XDG_DIR, 0700) != 0 && errno != EEXIST)
			return (-1);
		if (fchownat(AT_FDCWD, SESSION_XDG_DIR, cfg->run_uid,
		    cfg->run_gid, AT_SYMLINK_NOFOLLOW) != 0)
			return (-1);
	}

	/* Set up /dev with static nodes; a rescue session's is the host's. */
	if (cfg->rescue) {
		if (setup_rescue() != 0)
			return (-1);
	} else if (setup_dev() != 0)
		return (-1);

	/* GPU render nodes (a rescue session's /dev has them). */
	if (cfg->gpu && !cfg->rescue) {
		if (setup_gpu() != 0)
			return (-1);
	}

	/*
	 * What the session binds, cloned while the host is still at
	 * OLD_ROOT: the user mounts (mounts_clone) and the share, from the
	 * monitor's validated dirfd's inode -- the clone refused unless it IS
	 * that inode, so a rename racing the monitor's check cannot swap in
	 * another directory.  The share stays rw, nosuid and nodev
	 * (remount_recursive_ro skips it).
	 */
	if (mounts_clone(cfg->mounts, cfg->nmounts, mfd, misdir, cfg) != 0)
		goto fail;
	if (cfg->share) {
		struct mount_attr	sattr;
		struct stat		a, b;
		char			src[SESSION_PATH_MAX + sizeof(OLD_ROOT)];

		/*
		 * The share was asked for; a missing dirfd is a launch
		 * failure, not a silent skip.  The monitor sets it, so
		 * this never fires -- but a share that vanishes must fail
		 * closed, never come up with no /share.
		 */
		if (cfg->share_fd <= 0) {
			warnx("share: no dirfd for a share session");
			goto fail;
		}
		memset(&sattr, 0, sizeof(sattr));
		sattr.attr_set = MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV;
		if (snprintf_safe(src, sizeof(src), "%s%s", OLD_ROOT,
		    cfg->share_dir) != 0 ||
		    (sfd = open_tree(AT_FDCWD, src, OPEN_TREE_CLONE |
		    OPEN_TREE_CLOEXEC)) == -1 ||
		    mount_setattr(sfd, "", AT_EMPTY_PATH, &sattr,
		    sizeof(sattr)) != 0 || fstat(sfd, &a) != 0 ||
		    fstat(cfg->share_fd, &b) != 0) {
			warn("share: clone %s", cfg->share_dir);
			goto fail;
		}
		if (a.st_dev != b.st_dev || a.st_ino != b.st_ino) {
			warnx("share: %s is not the validated directory",
			    cfg->share_dir);
			goto fail;
		}
		/* The dirfd has done its job.  (const is advisory post-fork.) */
		(void)close(cfg->share_fd);
		((struct session_config *)cfg)->share_fd = 0;
	}

	/*
	 * Detach old root now that all is cloned, never through a link: from
	 * here nothing of the host is reachable by a path.  Only "/" had its
	 * .old_root made: a store root and an image carry theirs, and an rmdir
	 * there would detach another session's old root on that dentry.
	 */
	if (umount2(OLD_ROOT, MNT_DETACH | UMOUNT_NOFOLLOW) != 0)
		goto fail;
	if (cfg->image == NULL && strcmp(cfg->rootfs, "/") == 0)
		(void)rmdir(OLD_ROOT);

	/*
	 * The session uid's passwd record, after the host is gone and before
	 * any mount of the compositor's is placed: root copies the root's own
	 * passwd and group, never a mount over them.
	 */
	{
		char		 hdir[SESSION_PATH_MAX];
		const char	*shell = SESSION_DEFAULT_SHELL;
		int		 i;

		/* The first SHELL=, the one the session's getenv sees. */
		for (i = 0; i < cfg->nenvp && i < SESSION_ENV_MAX; i++)
			if (strncmp(cfg->envp[i], "SHELL=", 6) == 0) {
				shell = cfg->envp[i] + 6;
				break;
			}
		if (cfg->kind == SESSION_KIND_CONTAINER && cfg->home != NULL &&
		    session_home_path(cfg, hdir, sizeof(hdir)) == 0)
			session_user_ensure(cfg->run_uid, cfg->run_gid,
			    cfg->name, hdir, shell);
		else
			session_user_ensure(cfg->run_uid, cfg->run_gid,
			    cfg->name, NULL, NULL);
		/* The share's other sessions, by name, and its group. */
		if (cfg->share)
			session_share_names(cfg->share_peers, cfg->share_gid,
			    cfg->run_uid);
	}

	/* The clones onto their dsts: the user mounts, then the share. */
	if (mounts_place(cfg->mounts, cfg->nmounts, mfd, misdir) != 0)
		goto fail;
	if (sfd != -1) {
		if ((mkdir("/share", 0755) != 0 && errno != EEXIST) ||
		    (dfd = mount_dst_open("/share", 1)) == -1 ||
		    move_mount(sfd, "", dfd, "", MOVE_MOUNT_F_EMPTY_PATH |
		    MOVE_MOUNT_T_EMPTY_PATH) != 0) {
			warn("share: /share");
			if (dfd != -1)
				(void)close(dfd);
			goto fail;
		}
		(void)close(dfd);
		(void)close(sfd);
		sfd = -1;
	}
	/* A home's points: where F11 opens one. */
	if (cfg->kind == SESSION_KIND_CONTAINER && cfg->home != NULL &&
	    session_points_mount() != 0) {
		warn("points: " SESSION_POINTS_ROOT);
		goto fail;
	}

	/*
	 * Remount all host bind mounts read-only.  Walks
	 * /proc/self/mountinfo to catch nested mounts that a
	 * single remount of "/" would miss.
	 */
	if (remount_recursive_ro(cfg) != 0)
		return (-1);

	/* Set hostname to session name. */
	if (snprintf_safe(hostname, sizeof(hostname), "%s", cfg->name) != 0)
		return (-1);
	(void)sethostname(hostname, strlen(hostname));

	return (0);

fail:
	for (m = 0; m < cfg->nmounts; m++)
		if (mfd[m] != -1)
			(void)close(mfd[m]);
	if (sfd != -1)
		(void)close(sfd);
	return (-1);
}

/*
 * Mount the world's home (cfg->home_node) on /home/<name> in the staged
 * root, read-write, nosuid, nodev.  The mount point is resolved beneath the
 * staged root with no symlink anywhere and on the root image itself (openat2
 * RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV), and the home is
 * mounted onto that very directory
 * through its /proc/self/fd link: a root image whose /home/<name> is a
 * symlink cannot aim the mount elsewhere.  The mount point is the root
 * image's own (nothing is written into the root here).  -1 on any failure:
 * a home named and not mounted refuses the session.
 */
static int
mount_home(const struct session_config *cfg, const char *staging)
{
	char		hdir[SESSION_PATH_MAX], proc[64];
	int		rfd, hfd, rv;

	if (cfg->home_node[0] == '\0' ||
	    session_home_path(cfg, hdir, sizeof(hdir)) != 0)
		return (-1);
	if ((rfd = open(staging, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	hfd = openat_beneath(rfd, hdir + 1, O_PATH | O_DIRECTORY, 0,
	    RESOLVE_NO_XDEV);
	(void)close(rfd);
	if (hfd < 0)
		return (-1);
	(void)snprintf(proc, sizeof(proc), "/proc/self/fd/%d", hfd);
	/*
	 * No point of the home freezes it before this mount: the monitor
	 * takes one only of a home mounted (dmcrypt_mounted), and its probe
	 * holds no open of the device.
	 */
	rv = mount(cfg->home_node, proc, "xfs", MS_NODEV | MS_NOSUID,
	    "nouuid");
	(void)close(hfd);
	return (rv);
}

/*
 * A vmm-gfx's root, the steps setup_vmm_root takes for it before the old
 * root is detached, in the new tmpfs, the cwd: /dev/dri/renderD<minor>,
 * the display GPU's render node bound from the old root -- a bind keeps
 * devtmpfs's own mount, so the node opens under the root's nodev; no
 * other node -- and at /sys a tmpfs of its own holding the subset of
 * sysfs libdrm's device scan reads for that node (sys_gfx_subset), made
 * detached, filled, then moved in.  No /proc.
 */
static int
setup_gfx_root(const struct session_config *cfg)
{
	char	dst[SESSION_PATH_MAX], errbuf[256];
	int	fd, fsfd, mfd;

	if (snprintf_safe(dst, sizeof(dst), "dev/dri/renderD%d",
	    cfg->gfx_minor) != 0 || mkdir("dev", 0755) != 0 ||
	    mkdir("dev/dri", 0755) != 0 || mkdir("sys", 0555) != 0 ||
	    (fd = open(dst, O_CREAT | O_WRONLY | O_CLOEXEC, 0600)) < 0)
		return (-1);
	(void)close(fd);
	/*
	 * The node's bind read-only, nosuid and noexec, not nodev: a device
	 * node opens for read and write on a read-only mount, which keeps
	 * its inode from any change through it.
	 */
	if (mount(cfg->gfx_node, dst, NULL, MS_BIND, NULL) != 0 ||
	    mount(NULL, dst, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY |
	    MS_NOSUID | MS_NOEXEC, NULL) != 0)
		return (-1);
	if ((fsfd = fsopen("tmpfs", FSOPEN_CLOEXEC)) == -1)
		return (-1);
	if (fsconfig(fsfd, FSCONFIG_SET_STRING, "mode", "0555", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "size", "64k", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "nr_inodes", "64", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0) != 0 ||
	    (mfd = fsmount(fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_NOSUID |
	    MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC)) == -1) {
		(void)close(fsfd);
		return (-1);
	}
	(void)close(fsfd);
	if (sys_gfx_subset(cfg->gfx_sys, cfg->gfx_minor, mfd, errbuf,
	    sizeof(errbuf)) != 0) {
		warnx("vmm-gfx %s: %s", cfg->name, errbuf);
		(void)close(mfd);
		return (-1);
	}
	if (move_mount(mfd, "", AT_FDCWD, "sys", MOVE_MOUNT_F_EMPTY_PATH) !=
	    0) {
		(void)close(mfd);
		return (-1);
	}
	(void)close(mfd);
	return (0);
}

/*
 * A VMM's root: an empty tmpfs, read-only, holding /proc and nothing
 * else.  Everything the VMM uses is a descriptor the launcher opened --
 * the binary it execs, the guest's files, /dev/kvm, the share's detached
 * clone -- so a guest that escapes into the VMM finds no host file by
 * name. /proc is the VMM's own only (subset=pid: no /proc/sys, no kcore;
 * hidepid=invisible: no process but its uid's, and that uid owns nothing
 * else), kept because the share reopens its files through /proc/self/fd.
 * A vmm-gfx's is the same root with no /proc, its render node and its
 * sysfs subset in it (setup_gfx_root), each read-only too.
 *
 * Called in the new mount namespace, still root.  The tmpfs is made
 * detached (fsmount) and moved onto /proc of this namespace's copy -- a
 * detached mount can be neither mounted on nor pivoted to, and /proc is a
 * mount point every host has, never a symlink -- then pivoted into by "."
 * over ".", and the old root, stacked under it, detached.
 */
static int
setup_vmm_root(const struct session_config *cfg)
{
	int	fsfd, mfd, gfx = cfg->kind == SESSION_KIND_GFX;

	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return (-1);
	if ((fsfd = fsopen("tmpfs", FSOPEN_CLOEXEC)) == -1)
		return (-1);
	if (fsconfig(fsfd, FSCONFIG_SET_STRING, "mode", "0555", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "size", "4k", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "nr_inodes", "16", 0) != 0 ||
	    fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0) != 0 ||
	    (mfd = fsmount(fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_NOSUID |
	    MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC)) == -1) {
		(void)close(fsfd);
		return (-1);
	}
	(void)close(fsfd);
	if (move_mount(mfd, "", AT_FDCWD, "/proc", MOVE_MOUNT_F_EMPTY_PATH) !=
	    0 ||
	    fchdir(mfd) != 0) {
		(void)close(mfd);
		return (-1);
	}
	(void)close(mfd);
	if (gfx ? setup_gfx_root(cfg) != 0 :
	    mount_proc("proc", "hidepid=invisible,subset=pid") != 0)
		return (-1);
	if (do_pivot_root(".", ".") != 0 ||
	    umount2(".", MNT_DETACH) != 0 || chdir("/") != 0)
		return (-1);
	/* The superblock read-only, not the mount alone; all four at once. */
	if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID |
	    MS_NODEV | MS_NOEXEC, NULL) != 0 || (gfx && mount(NULL, "/sys",
	    NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0))
		return (-1);
	return (0);
}

/*
 * The share a VMM serves, as a detached clone onto the monitor's own
 * descriptor number: ".." from a detached mount stops at its root, where
 * from the monitor's host mount it climbs to the host's /.  nosuid,
 * nodev, noexec, no symlink followed on the way through, and private, so
 * no mount event of the host's reaches it.  Not recursive: a mount below
 * the share dir is not in it.  Made before the unshare, from the host's
 * namespace: the new one may not clone a host mount.
 */
static int
vmm_share_clone(int sharefd)
{
	struct mount_attr	 attr;
	int			 c;

	if ((c = open_tree(sharefd, "", OPEN_TREE_CLONE | AT_EMPTY_PATH)) ==
	    -1)
		return (-1);
	memset(&attr, 0, sizeof(attr));
	attr.attr_set = MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
	    MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOSYMFOLLOW;
	attr.propagation = MS_PRIVATE;
	if (mount_setattr(c, "", AT_EMPTY_PATH, &attr, sizeof(attr)) != 0 ||
	    dup2(c, sharefd) == -1) {
		(void)close(c);
		return (-1);
	}
	(void)close(c);
	return (0);
}

static int
setup_rootfs(const struct session_config *cfg)
{
	struct mount_attr	 attr;
	struct statx		 sx;
	char			 oldroot[SESSION_PATH_MAX];
	char			 staging[SESSION_PATH_MAX], why[256];
	int			 host, tree;

	/*
	 * Make all mounts private so changes don't propagate
	 * to the host.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return (-1);

	/*
	 * Image-backed container: the root is the decrypted dm-crypt block
	 * device the monitor mapped, not a directory.  Mount its filesystem
	 * onto a staging dir and pivot into it.  image != NULL means the
	 * plaintext rootfs is IGNORED (session.h contract), which the
	 * monitor's validation already guarantees (image and a real rootfs are
	 * mutually exclusive).  The node is root-owned 0600 on the host and
	 * still resolves here: this mount namespace is private but shares the
	 * host's tree until the pivot below.
	 */
	if (cfg->image != NULL) {
		/*
		 * Fail closed: image presence makes the encrypted branch
		 * mandatory.  An empty node here means the monitor did not stand
		 * up the mapping -- refuse, never fall through to the plaintext
		 * rootfs path below (session.h: no plaintext fallback).
		 */
		if (cfg->image_node[0] == '\0')
			return (-1);
		if (snprintf_safe(staging, sizeof(staging),
		    "/tmp/.session_XXXXXX") != 0)
			return (-1);
		if (mkdtemp(staging) == NULL)
			return (-1);
		/*
		 * The image filesystem is XFS (the installer/rescue mkfs.xfs it
		 * inside the LUKS2 image).  Read-only from the first mount:
		 * a root is updated out of band (swmtool update, in rescue),
		 * so nothing a session or its launcher does may write it --
		 * not even the mount points, which the root image carries
		 * (.old_root, the binds, the home's).  MS_NODEV + MS_NOSUID
		 * as well: an image a world has held could carry a device
		 * node or a setuid-root binary.  A container fabricates its
		 * own /dev after the pivot regardless.
		 */
		/*
		 * nouuid: per-world images are cloned from a golden template and
		 * share its superblock UUID; XFS refuses a second mount of a
		 * duplicate UUID, so two template-derived worlds could not run at
		 * once without it.  The mount is namespaced and single-writer
		 * (the dm-crypt flock), so skipping the UUID check is safe.
		 */
		if (mount(cfg->image_node, staging, "xfs",
		    MS_RDONLY | MS_NODEV | MS_NOSUID, "nouuid") != 0) {
			(void)rmdir(staging);
			return (-1);
		}
		/*
		 * The world's home, onto its mount point in the root (the
		 * root image carries it: nothing is written into the root
		 * here), so it moves with the tree at the pivot.  Read-write,
		 * nosuid, nodev; the read-only pass leaves it be.  The same
		 * fail-closed rule as the root: a home named and not mapped
		 * refuses the session.
		 */
		if (cfg->home != NULL && mount_home(cfg, staging) != 0)
			return (-1);
		if (chdir(staging) != 0)
			return (-1);
		if (snprintf_safe(oldroot, sizeof(oldroot), "%s/.old_root",
		    staging) != 0)
			return (-1);
		if (mkdir(oldroot, 0700) != 0 && errno != EEXIST)
			return (-1);
		if (do_pivot_root(staging, oldroot) != 0)
			return (-1);
		if (chdir("/") != 0)
			return (-1);
		return (setup_rootfs_inner(cfg));
	}

	/*
	 * The pinned root: child_setup made it the cwd before the unshare, so
	 * "." is this namespace's copy of it.  Cloned whole, moved onto
	 * itself, and pivoted into by relative names: the path is never
	 * walked again.  A store root is read-only, nosuid and nodev from the
	 * clone on (the launcher writes nothing in it), and its mounts are
	 * checked again once they are this namespace's.  "/" (the tests') is
	 * cloned as it was bound, read-write until remount_recursive_ro, and
	 * gets its .old_root made, as it always did.
	 */
	host = strcmp(cfg->rootfs, "/") == 0;
	if ((tree = open_tree(AT_FDCWD, ".", OPEN_TREE_CLONE | AT_RECURSIVE |
	    OPEN_TREE_CLOEXEC)) == -1)
		return (-1);
	memset(&attr, 0, sizeof(attr));
	attr.attr_set = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV;
	if ((!host && mount_setattr(tree, "", AT_EMPTY_PATH | AT_RECURSIVE,
	    &attr, sizeof(attr)) != 0) ||
	    move_mount(tree, "", AT_FDCWD, ".", MOVE_MOUNT_F_EMPTY_PATH) != 0 ||
	    fchdir(tree) != 0) {
		(void)close(tree);
		return (-1);
	}
	(void)close(tree);
	if (!host && (statx(AT_FDCWD, ".", 0, STATX_MNT_ID_UNIQUE, &sx) != 0 ||
	    (sx.stx_mask & STATX_MNT_ID_UNIQUE) == 0)) {
		warnx("rootfs %s: the clone's mount id", cfg->rootfs);
		return (-1);
	}
	if (!host && root_mounts_ok(sx.stx_mnt_id, cfg->rootfs, why,
	    sizeof(why)) != 0) {
		warnx("%s", why);
		return (-1);
	}
	if (host && mkdir(".old_root", 0700) != 0 && errno != EEXIST)
		return (-1);
	if (do_pivot_root(".", ".old_root") != 0)
		return (-1);
	if (chdir("/") != 0)
		return (-1);
	return (setup_rootfs_inner(cfg));
}

int
session_home_path(const struct session_config *cfg, char *out, size_t outlen)
{
	int	r;

	/*
	 * Never the environment's HOME: the compositor writes that, and
	 * the launcher mounts the home as root, so a HOME of /etc would put
	 * the session's writable home over the root's /etc.  The session
	 * name is checked (session_name_valid: no '/', no '.'), so this is
	 * one component under /home.
	 */
	if (cfg->name == NULL || cfg->name[0] == '\0')
		return (-1);
	r = snprintf(out, outlen, "/home/%s", cfg->name);
	return (r < 0 || (size_t)r >= outlen ? -1 : 0);
}

/*
 * Build the child's environment: exactly one PATH and one
 * XDG_RUNTIME_DIR first, then the caller's other vars.  No duplicate
 * key -- off glibc a repeated key resolves to any match.  The caller's
 * own XDG_RUNTIME_DIR wins if it set one (test_launch_app points it at
 * where the host's Wayland socket is reachable); otherwise the owned
 * default.  A container with no SHELL gets SESSION_DEFAULT_SHELL: its
 * passwd record's shell is nologin (session_user_ensure), so a terminal
 * started with no shell of its own would run nologin and close at once.
 * A container with no LANG gets SESSION_DEFAULT_LANG: this envp is all
 * of its environment, so with no LANG every program in it runs in the
 * C locale, and foot says so on each start.  A container with a home and
 * no HOME gets the home's path (session_home_path), where it is mounted.
 * full_envp must hold SESSION_ENVP_MAX (PATH, XDG, SHELL, LANG, HOME, NULL,
 * on top of the caller entries less its own PATH/XDG).
 */
void
child_build_envp(const struct session_config *cfg, char **full_envp,
    char *pathenv, char *xdgenv)
{
	static char	 shellenv[] = "SHELL=" SESSION_DEFAULT_SHELL;
	static char	 langenv[] = "LANG=" SESSION_DEFAULT_LANG;
	static char	 homeenv[sizeof("HOME=") + SESSION_PATH_MAX];
	char		*caller_xdg = NULL;
	int		 i, ei = 0, have_shell = 0, have_lang = 0, have_home = 0;

	for (i = 0; i < cfg->nenvp && i < SESSION_ENV_MAX; i++) {
		if (caller_xdg == NULL && strncmp(cfg->envp[i],
		    "XDG_RUNTIME_DIR=", sizeof("XDG_RUNTIME_DIR=") - 1) == 0)
			caller_xdg = (char *)cfg->envp[i];
		if (strncmp(cfg->envp[i], "SHELL=", sizeof("SHELL=") - 1) == 0)
			have_shell = 1;
		if (strncmp(cfg->envp[i], "LANG=", sizeof("LANG=") - 1) == 0)
			have_lang = 1;
		if (strncmp(cfg->envp[i], "HOME=", sizeof("HOME=") - 1) == 0)
			have_home = 1;
	}
	full_envp[ei++] = pathenv;
	full_envp[ei++] = (caller_xdg != NULL) ? caller_xdg : xdgenv;
	for (i = 0; i < cfg->nenvp && i < SESSION_ENV_MAX; i++) {
		if (strncmp(cfg->envp[i], "PATH=", 5) == 0)
			continue;
		if (strncmp(cfg->envp[i], "XDG_RUNTIME_DIR=",
		    sizeof("XDG_RUNTIME_DIR=") - 1) == 0)
			continue;
		full_envp[ei++] = (char *)cfg->envp[i];
	}
	if (cfg->kind == SESSION_KIND_CONTAINER && !have_shell)
		full_envp[ei++] = shellenv;
	if (cfg->kind == SESSION_KIND_CONTAINER && !have_lang)
		full_envp[ei++] = langenv;
	if (cfg->kind == SESSION_KIND_CONTAINER && cfg->home != NULL &&
	    !have_home) {
		memcpy(homeenv, "HOME=", sizeof("HOME=") - 1);
		if (session_home_path(cfg, homeenv + sizeof("HOME=") - 1,
		    sizeof(homeenv) - (sizeof("HOME=") - 1)) == 0)
			full_envp[ei++] = homeenv;
	}
	full_envp[ei] = NULL;
}

/*
 * The exec gate.  A VM's daemon runs from the host's tree, with no nosuid
 * mount under it (unlike a container's pivoted, nosuid rootfs), so a
 * compositor that named a setuid-root binary as daemon_path would regain
 * root across the identity flip.  The binary is opened O_PATH with
 * O_NOFOLLOW (a final symlink is not S_ISREG) and checked by fstat on
 * that descriptor: a regular file, no setuid or setgid bit.  A VM execs
 * the descriptor itself (child_exec), so what was checked is what runs;
 * a container closes it and execs the path, a fixed name inside its own
 * nosuid root.
 */
int
session_exec_open(const char *path)
{
	struct stat	st;
	int		fd;

	fd = open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    (st.st_mode & (S_ISUID | S_ISGID)) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

static void
exec_daemon_checked(const char *path, char *const argv[], char *const envp[])
{
	int	fd;

	if ((fd = session_exec_open(path)) < 0)
		return;
	(void)close(fd);
	(void)execve(path, argv, envp);
}

/*
 * The monitor's go (cfg->point_gate): one byte, or its end, when the
 * home's point of the hour is taken or not owed.  Either way it goes on.
 * Waited for only once every other end of the monitor's is closed and
 * the monitor's death kills the waiter.
 */
static void
point_gate_wait(const struct session_config *cfg)
{
	ssize_t	n;
	char	go;

	if (cfg->point_gate <= 0)
		return;
	do
		n = read(cfg->point_gate, &go, 1);
	while (n < 0 && errno == EINTR);
	(void)close(cfg->point_gate);
}

/*
 * Harden and exec the target.
 *
 * Bus mode (argv == NULL): exec daemon_path with "-f <bus_fd>".
 * Custom mode (argv != NULL): exec daemon_path with caller's argv/envp.
 */
static void __attribute__((__noreturn__))
child_exec(const struct session_config *cfg, pid_t launcher, int exefd)
{
	char		*full_envp[SESSION_ENVP_MAX];
	char		*bus_argv[SESSION_ARGV_MAX];
	char		 argbuf[SESSION_ARGBUF_MAX];
	sigset_t	 empty;
	int		 keep[SESSION_KEEP_MAX];
	char		 pathenv[] = "PATH=/usr/bin:/bin:/usr/local/bin";
	char		 xdgenv_owned[] = "XDG_RUNTIME_DIR=" SESSION_XDG_DIR;
	char		 xdgenv_tmp[] = "XDG_RUNTIME_DIR=/tmp";
	/*
	 * The owned dir exists only on the rootfs path, where
	 * setup_rootfs_inner made it.  A VM's root holds no /tmp at all;
	 * the VMM makes no socket by name, and the variable is only what
	 * every daemon is handed.
	 */
	char		*xdgenv = (cfg->run_uid != 0 &&
	    cfg->kind != SESSION_KIND_VM) ? xdgenv_owned : xdgenv_tmp;
	int		 nkeep;

	/*
	 * The descriptors go before the identity changes, as the container's
	 * relay and PID 1 already do theirs.  Until this sweep a VM's child
	 * holds what every fork of the monitor carries -- the other
	 * sessions' port switch ends among them -- and after setuid(2) its
	 * new uid could take them: the uid change sets dumpable to
	 * fs.suid_dumpable, not to 0.  Custom exec mode keeps nothing above
	 * stderr (the bus fd is not passed to custom-mode targets).  Bus mode
	 * keeps the bus and, for a VM, the files and the NIC the launcher
	 * opened for it -- the compositor's descriptors (DRM, GPU, Wayland,
	 * the other sessions' ends) must not leak into the session.
	 */
	if (cfg->argv != NULL)
		close_all_but(NULL, 0);
	else {
		nkeep = session_bus_fds(cfg, keep);
		if (exefd >= 0) {
			if (nkeep >= SESSION_KEEP_MAX)
				_exit(SESSION_EXIT_FDSETUP);
			keep[nkeep++] = exefd;
		}
		/* A VM's gate, waited for below: the monitor's end not kept. */
		if (cfg->kind == SESSION_KIND_VM && cfg->point_gate > 0) {
			if (nkeep >= SESSION_KEEP_MAX)
				_exit(SESSION_EXIT_FDSETUP);
			keep[nkeep++] = cfg->point_gate;
		}
		close_all_but(keep, nkeep);
		/*
		 * The sweep clears close-on-exec on what it keeps; the binary's
		 * descriptor is for the exec alone, never the VMM's: it is a
		 * host mount's.
		 */
		if (exefd >= 0 && fcntl(exefd, F_SETFD, FD_CLOEXEC) == -1)
			_exit(SESSION_EXIT_FDSETUP);
	}

	/*
	 * A vmm-gfx's descriptors: two for each blob, and the rest
	 * (GFX_NOFILE), the hard limit, set while still root, who alone
	 * may raise it; its soft one no higher, which vmm-gfx raises to it.
	 */
	if (cfg->kind == SESSION_KIND_GFX) {
		struct rlimit	nofile;

		if (getrlimit(RLIMIT_NOFILE, &nofile) != 0)
			_exit(SESSION_EXIT_RLIMIT);
		nofile.rlim_max = GFX_NOFILE;
		if (nofile.rlim_cur > nofile.rlim_max)
			nofile.rlim_cur = nofile.rlim_max;
		if (setrlimit(RLIMIT_NOFILE, &nofile) != 0)
			_exit(SESSION_EXIT_RLIMIT);
	}
	/*
	 * A container's descriptors, the hard limit at most
	 * SESSION_CONTAINER_NOFILE, set while still root.  A rescue session,
	 * root by design, keeps what it has.
	 */
	if (cfg->kind == SESSION_KIND_CONTAINER && !cfg->rescue) {
		struct rlimit	nofile;

		if (getrlimit(RLIMIT_NOFILE, &nofile) != 0)
			_exit(SESSION_EXIT_RLIMIT);
		if (nofile.rlim_max > SESSION_CONTAINER_NOFILE)
			nofile.rlim_max = SESSION_CONTAINER_NOFILE;
		if (nofile.rlim_cur > nofile.rlim_max)
			nofile.rlim_cur = nofile.rlim_max;
		if (setrlimit(RLIMIT_NOFILE, &nofile) != 0)
			_exit(SESSION_EXIT_RLIMIT);
	}
	/*
	 * A whole GPU's VMM pins guest RAM for the device's DMA, counted
	 * against RLIMIT_MEMLOCK (vfio_iommu_type1.c, vfio_lock_acct): soft
	 * and hard, its RAM exactly, set while still root, who alone may
	 * raise it.  It pins nothing else and has no CAP_IPC_LOCK, so the
	 * limit is the bound.
	 */
	if (cfg->kind == SESSION_KIND_VM && cfg->vfio_group[0] > 0) {
		struct rlimit	memlock;

		memlock.rlim_cur = memlock.rlim_max = cfg->vm_ram != 0 ?
		    cfg->vm_ram : SESSION_VM_RAM_DEFAULT;
		if (setrlimit(RLIMIT_MEMLOCK, &memlock) != 0)
			_exit(SESSION_EXIT_RLIMIT);
	}

	if (cfg->run_uid != 0) {
		/*
		 * A sharing session keeps the sharers' group, so the setgid
		 * share dir and umask 002 (below) make its files
		 * group-writable to the other sessions; a gpu container
		 * keeps its render node's group (_gpu), so it can open the
		 * node, and so does a vmm-gfx, its root's one node.  Nothing
		 * else: a VM is handed /dev/kvm open (-M), so it needs no
		 * kvm group.  The screen's vmm-gfx keeps CAP_SYS_NICE, for
		 * its context's priority, and no other capability; its
		 * seccomp list refuses every other use of it.
		 */
		gid_t	sg[2];
		size_t	ng = 0;

		if (cfg->share && cfg->share_gid != 0)
			sg[ng++] = cfg->share_gid;
		if (cfg->gpu && !cfg->rescue && (sg[ng] = gpu_node_gid()) != 0)
			ng++;
		become(cfg->run_uid, cfg->run_gid, sg, ng, cfg->screen &&
		    cfg->kind == SESSION_KIND_GFX ? 1ULL << CAP_SYS_NICE : 0);
	} else if (!cfg->rescue) {
		/* A rescue session keeps every capability: its power. */
		if (drop_caps() != 0)
			_exit(SESSION_EXIT_CAPS);
	}

	/*
	 * A sharing session writes group-writable files, so the setgid
	 * /share dir and the shared group actually let another session
	 * read and write them.  umask 002 keeps the group-write bit; the
	 * default 022 would strip it.  It carries across the execve.
	 */
	if (cfg->share)
		(void)umask(0002);

	/*
	 * A VM session has no PID-1 reaper above it, so the VMM -- or a
	 * vmm-gfx -- carries its own parent-death signal: armed after the
	 * identity change that would clear it, before seccomp, and
	 * it survives the execve below.  A parent that died before
	 * the arm never delivers — the getppid() recheck closes
	 * that window.
	 */
	if (cfg->kind == SESSION_KIND_VM || cfg->kind == SESSION_KIND_GFX) {
		struct rlimit	nocore = { 0, 0 };

		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
			_exit(SESSION_EXIT_PDEATH);
		if (getppid() != launcher)
			_exit(SESSION_EXIT_PDEATH);
		point_gate_wait(cfg);	/* its disk's point before its VMM */
		/*
		 * No core file of guest RAM.  This stops a file core only (and
		 * the read-only root has nowhere to put one): a pipe
		 * core_pattern ignores the limit.  The control there is the
		 * VMM's own PR_SET_DUMPABLE 0, from its first steps on.
		 */
		if (setrlimit(RLIMIT_CORE, &nocore) != 0)
			_exit(SESSION_EXIT_RLIMIT);
	}

	if (cfg->seccomp != SESSION_SECCOMP_NONE) {
		if (seccomp_app_install() != 0)
			_exit(SESSION_EXIT_SECCOMP);
	}

	/* Reset signal mask before the bus and the exec. */
	sigemptyset(&empty);
	(void)sigprocmask(SIG_SETMASK, &empty, NULL);

	/*
	 * A rootfs session's system bus, its own: whatever its root, the
	 * root's dbus-daemon runs as the target below does -- its uid, its
	 * capabilities, its filter.  Only after a drop: a session that keeps
	 * uid 0 (rescue, a root daemon) has no bus, never a root one.
	 */
	if (cfg->kind != SESSION_KIND_VM && cfg->kind != SESSION_KIND_GFX &&
	    cfg->run_uid != 0)
		session_dbus_system_start();

	if (cfg->argv != NULL) {
		/* Custom exec mode. */
		child_build_envp(cfg, full_envp, pathenv, xdgenv);

		execve(cfg->daemon_path, (char *const *)cfg->argv,
		    full_envp);
		_exit(SESSION_EXIT_EXEC);
	}

	/* Bus mode: daemon_path -f <bus_fd>, and a VM's files. */
	if (session_bus_argv(cfg, bus_argv, argbuf, sizeof(argbuf)) != 0)
		_exit(SESSION_EXIT_FDSETUP);

	/*
	 * The session daemon needs XDG_RUNTIME_DIR to create its Wayland
	 * socket — the owned /tmp/xdg for a session that runs as its own
	 * uid, or the caller's if it named one.  A vmm-gfx gets no
	 * environment at all: no INTEL_DEBUG, MESA_* or VIRGL_* reaches
	 * Mesa or virglrenderer.
	 */
	if (cfg->kind == SESSION_KIND_GFX)
		full_envp[0] = NULL;
	else
		child_build_envp(cfg, full_envp, pathenv, xdgenv);

	/*
	 * A VM's root is empty: the binary it execs is the descriptor the
	 * gate checked before the pivot.  Never the path as a fallback.
	 */
	if (exefd >= 0)
		(void)syscall(SYS_execveat, exefd, "", bus_argv, full_envp,
		    AT_EMPTY_PATH);
	else
		exec_daemon_checked(cfg->daemon_path, bus_argv, full_envp);
	_exit(SESSION_EXIT_EXEC);
}

/*
 * Namespace setup: called in the child after fork.
 * Does unshare, double-fork for PID namespace, pivot_root,
 * mount setup, cap drop, and exec.  Never returns on success.
 *
 * On the double fork: unshare(CLONE_NEWPID) doesn't put the
 * calling process into the new PID namespace — only its children.
 * So we fork again; the grandchild is PID 1 in the new namespace.
 * The intermediate child stays alive, forwarding signals and
 * relaying the grandchild's exit status.
 *
 * The grandchild is PID 1 in the namespace and acts as a minimal
 * init/reaper via reaper_exec().  It forks the actual application
 * as a great-grandchild, then enters a waitpid(-1) loop to reap
 * orphaned descendants from programs that double-fork.
 *
 * root is the pinned root (session_rootfs_pin), or -1 (a VM, an image):
 * the child's cwd before its unshare, so the new mount namespace's copy
 * of it is where setup_rootfs pivots -- the path is never walked again,
 * and no fd of the host's tree reaches the relay or PID 1.
 */
static void __attribute__((__noreturn__))
child_setup(const struct session_config *cfg, int sync_fd, int root)
{
	sigset_t	old;
	pid_t		pid, launcher;
	int		clone_flags, nl, portidx, hostidx;

	/*
	 * Wait for the parent to finish cgroup setup.  The parent
	 * writes one byte on success; EOF (read returns 0) means
	 * cgroup setup failed and we must exit.  The read must
	 * happen before unshare so the child is in the cgroup
	 * before entering the new cgroup namespace.
	 */
	if (sync_fd >= 0) {
		ssize_t	 n;
		char	 byte;

		for (;;) {
			n = read(sync_fd, &byte, 1);
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		(void)close(sync_fd);
		if (n != 1)
			_exit(SESSION_EXIT_CGROUP);
	}

	launcher = getppid();

	/*
	 * A VM session: no PID namespace, no double fork, no reaper (a
	 * VMM that is PID 1 ignores the monitor's signals; its uid owns no
	 * other process, and its /proc shows none).  Everything else a
	 * container gets: mount, IPC, UTS and cgroup namespaces, and the
	 * netns the config promised -- never the host's: there the VMM would
	 * see the host's sockets in /proc/self/net and reach its abstract
	 * unix sockets, which no mount namespace hides (only the none
	 * driver, unprivileged, which never comes here, runs a VM so).  Its
	 * root is empty
	 * (setup_vmm_root).  Before the unshare, while the host's tree is
	 * ours: the binary is opened and checked (the gate), and the share
	 * is cloned detached, onto its own descriptor -- the monitor's opens
	 * a host mount, whose ".." climbs to the host's /, while a detached
	 * clone's stops at its own root, and a host mount cannot be cloned
	 * from the new namespace.  Then child_exec()'s bus mode -- identity,
	 * caps, fd hygiene, parent-death signal, seccomp, exec swm-vmm -f
	 * <fd> -- so monitor death takes the VMM the way PID 1's death takes
	 * a container.  The gate opens the binary as root, before the
	 * identity drop: the directories on its way are searched as root, and
	 * the exec still checks the file's own execute permission as the
	 * session's uid.  A VM's vmm-gfx takes the same path, into its own
	 * root.
	 */
	if (cfg->kind == SESSION_KIND_VM || cfg->kind == SESSION_KIND_GFX) {
		int	exefd;

		if (cfg->net == SESSION_NET_HOST)
			_exit(SESSION_EXIT_NET);
		if ((exefd = session_exec_open(cfg->daemon_path)) < 0)
			_exit(SESSION_EXIT_EXEC);
		if (cfg->share && cfg->share_fd > 0 &&
		    vmm_share_clone(cfg->share_fd) != 0)
			_exit(SESSION_EXIT_ROOTFS);
		if (unshare(CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS |
		    CLONE_NEWCGROUP | CLONE_NEWNET) != 0)
			_exit(SESSION_EXIT_UNSHARE);
		if (setup_vmm_root(cfg) != 0)
			_exit(SESSION_EXIT_ROOTFS);
		child_exec(cfg, launcher, exefd);
		/* NOTREACHED */
	}

	if (root >= 0) {
		if (fchdir(root) != 0)
			_exit(SESSION_EXIT_ROOTFS);
		(void)close(root);
	}

	/*
	 * A container on the switch, or on nat (byol): its port, the tap or
	 * the veth's peer, is in this, the monitor's, netns until moved into
	 * the new one -- by a netlink socket opened here, before the
	 * unshare, which stays in this netns, and the port's index here; on
	 * nat the host end's index too, its proof.  All gone before PID 1.
	 */
	nl = -1;
	portidx = hostidx = 0;
	if (cfg->kind == SESSION_KIND_CONTAINER &&
	    (cfg->net == SESSION_NET_SWITCH || cfg->net == SESSION_NET_NAT)) {
		struct net_tap	nt;
		char		port[IFNAMSIZ];

		if (cfg->net == SESSION_NET_SWITCH)
			(void)snprintf(port, sizeof(port), "swmc%u",
			    (unsigned)cfg->net_tag);
		else if (session_net_plan(cfg, &nt) != 0 ||
		    net_veth_peer(&nt, port, sizeof(port)) != 0 ||
		    (hostidx = (int)if_nametoindex(nt.ifname)) == 0)
			_exit(SESSION_EXIT_NET);
		if ((portidx = (int)if_nametoindex(port)) == 0 ||
		    (nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
		    NETLINK_ROUTE)) == -1)
			_exit(SESSION_EXIT_NET);
	}

	clone_flags = CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS |
	    CLONE_NEWIPC | CLONE_NEWCGROUP;
	if (cfg->net != SESSION_NET_HOST)
		clone_flags |= CLONE_NEWNET;

	if (unshare(clone_flags) != 0)
		_exit(SESSION_EXIT_UNSHARE);
	if (nl != -1) {
		if (child_net_port(cfg, nl, portidx, hostidx) != 0)
			_exit(SESSION_EXIT_NET);
		(void)close(nl);
	}

	/*
	 * A fresh netns has lo DOWN; none has 127.0.0.1 only if someone
	 * raises it.  Done here while still privileged.
	 */
	if (cfg->net == SESSION_NET_NONE && setup_loopback() != 0)
		_exit(SESSION_EXIT_NET);

	/*
	 * Block relay-forwarded signals before forking so the
	 * intermediate child can install handlers before any
	 * signal arrives.
	 */
	block_fwd_signals(&old);

	/*
	 * Fork to enter the new PID namespace as PID 1.
	 * The intermediate child stays alive to relay signals
	 * and exit status.
	 */
	pid = fork();
	if (pid < 0)
		_exit(SESSION_EXIT_FORK);
	if (pid > 0) {
		/*
		 * Intermediate relay: close leaked compositor fds,
		 * drop privileges.  When identity change is configured,
		 * change uid/gid to match the grandchild so signal
		 * delivery works without CAP_KILL.
		 */
		close_all_but(NULL, 0);
		if (chdir("/") != 0)
			_exit(SESSION_EXIT_CHDIR);
		if (cfg->run_uid != 0)
			become(cfg->run_uid, cfg->run_gid, NULL, 0, 0);
		else if (drop_caps() != 0)
			_exit(SESSION_EXIT_CAPS);
		/*
		 * The launcher dying must cascade: the relay dies with
		 * the compositor or monitor, the reaper dies with the
		 * relay, PID 1 takes the namespace.  Same rule as the
		 * reaper's: armed after the identity change that would
		 * clear it, before seccomp forbids prctl.  A launcher
		 * already dead never delivers — recheck.
		 */
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
			_exit(SESSION_EXIT_PDEATH);
		if (getppid() != launcher)
			_exit(SESSION_EXIT_PDEATH);
		/*
		 * The relay is a copy of the launcher, the root monitor, and
		 * ends by the signal its container's exit names
		 * (propagate_exit): never dumpable, whatever
		 * fs.suid_dumpable made of the identity change.
		 */
		if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
			_exit(SESSION_EXIT_CAPS);
		if (cfg->seccomp != SESSION_SECCOMP_NONE &&
		    seccomp_relay_install() != 0)
			_exit(SESSION_EXIT_SECCOMP);
		relay_and_exit(pid, &old);
		/* NOTREACHED */
	}

	/*
	 * Grandchild: PID 1 in the new namespace.  Death containment
	 * is armed as the first instruction: if the relay is killed
	 * before reaper_exec() re-arms this after the identity change,
	 * PID 1 must still die with it, or the namespace outlives its
	 * host pid with nobody left to tell the compositor.  The
	 * microseconds before this prctl are covered by the launcher's
	 * unconditional cgroup: session_cleanup() writes cgroup.kill.
	 * No getppid() recheck here: PID 1's parent lives outside
	 * this PID namespace, so getppid() reads 0 whether the relay
	 * is alive or dead — the arm-after-death sliver stays with
	 * the cgroup.kill backstop.
	 */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0)
		_exit(SESSION_EXIT_PDEATH);

	/*
	 * Close all inherited fds except the bus fd.  Move the bus
	 * fd to fd 3 (lowest slot above stderr) and keep only that.
	 * This prevents compositor fds (DRM, GPU, Wayland) from
	 * leaking into the namespace while keeping the bus channel
	 * alive for child_exec().
	 */
	{
		/* Safe: we own this memory post-fork, const is advisory. */
		struct session_config	*c = (struct session_config *)cfg;
		int			 bfd = cfg->bus_fd, keep[3], nkeep = 1;
		int			*fds[2], nfd, i;

		/*
		 * The share dirfd, opened by the monitor, must survive this
		 * sweep to reach the bind in setup_rootfs_inner, and the
		 * point's gate to its wait after the home's mount.  Each
		 * moved clear of the bus's slot (3) first, then kept.
		 */
		fds[0] = cfg->share ? &c->share_fd : NULL;
		fds[1] = &c->point_gate;
		for (i = 0; i < 2; i++) {
			if (fds[i] == NULL || *fds[i] <= 0)
				continue;
			if ((nfd = fcntl(*fds[i], F_DUPFD_CLOEXEC, 4)) < 0)
				_exit(SESSION_EXIT_FDSETUP);
			(void)close(*fds[i]);
			*fds[i] = keep[nkeep++] = nfd;
		}
		if (bfd != 3) {
			if (dup2(bfd, 3) < 0)
				_exit(SESSION_EXIT_FDSETUP);
			(void)close(bfd);
		}
		c->bus_fd = 3;
		keep[0] = 3;
		close_all_but(keep, nkeep);
	}
	(void)sigprocmask(SIG_SETMASK, &old, NULL);

	if (setup_rootfs(cfg) != 0)
		_exit(SESSION_EXIT_ROOTFS);
	point_gate_wait(cfg);	/* its home mounted: its point first */

	reaper_exec(cfg, &old);
	/* NOTREACHED */
}

/* cgroup.kill is asynchronous: how long rmdir may wait for it. */
#define CGROUP_RMDIR_TRIES	50
#define CGROUP_RMDIR_STEP_MS	10

const char *
session_cgroup_root(int kind)
{
	return (kind == SESSION_KIND_GFX ? SESSION_CGROUP_GFX_ROOT :
	    SESSION_CGROUP_ROOT);
}

uint32_t
session_cgroup_oom(const char *name)
{
	char			path[SESSION_PATH_MAX], buf[512], *p;
	unsigned long long	mib;
	ssize_t			n;
	int			fd;

	if (validate_session_name(name) != 0 ||
	    snprintf_safe(path, sizeof(path), "%s/%s/memory.events",
	    SESSION_CGROUP_ROOT, name) != 0 ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	/* A line "oom_kill N", N its kills: one at the start or after \n. */
	for (p = buf; (p = strstr(p, "oom_kill ")) != NULL; p++)
		if (p == buf || p[-1] == '\n')
			break;
	if (p == NULL || strtoull(p + 9, NULL, 10) == 0)
		return (0);
	/* The bound it was killed at, in MiB, at least 1. */
	if (snprintf_safe(path, sizeof(path), "%s/%s/memory.max",
	    SESSION_CGROUP_ROOT, name) != 0 ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (1);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	buf[n > 0 ? n : 0] = '\0';
	mib = strtoull(buf, NULL, 10) >> 20;
	return (mib == 0 || mib > UINT32_MAX ? 1 : (uint32_t)mib);
}

const char *
session_cfg_cgroup_root(const struct session_config *cfg)
{
	return (cfg->gfxvm ? SESSION_CGROUP_GFXVM_ROOT :
	    session_cgroup_root(cfg->kind));
}

/*
 * The cgroup name under root killed and removed: each task in it killed
 * (cgroup.kill), then an rmdir, tries times, CGROUP_RMDIR_STEP_MS
 * apart.  0 gone, or -1.
 */
static int
cgroup_end(const char *root, const char *name, int tries)
{
	char	path[SESSION_PATH_MAX], kpath[SESSION_PATH_MAX];
	int	i;

	if (name == NULL || name[0] == '\0' ||
	    strlen(name) >= SESSION_NAME_MAX ||
	    validate_session_name(name) != 0 ||
	    snprintf_safe(path, sizeof(path), "%s/%s", root, name) != 0 ||
	    snprintf_safe(kpath, sizeof(kpath), "%s/cgroup.kill", path) != 0)
		return (-1);

	/*
	 * Whatever the session left running goes first: cgroup.kill
	 * takes every process in the group, so a namespace that
	 * outlived its host pid dies here.  The write can fail two
	 * ways that look alike — no cgroup directory at all, or a
	 * kernel too old for cgroup.kill — so no early return on
	 * ENOENT: the rmdir below is the arbiter, and rmdir of a
	 * missing directory already reports clean.
	 */
	(void)sys_put(kpath, "1");

	/*
	 * Remove the per-session cgroup directory.  The kill above is
	 * asynchronous; EBUSY means the group is still emptying, so
	 * give it a bounded moment.
	 */
	for (i = 0; i < tries; i++) {
		if (i > 0)
			(void)poll(NULL, 0, CGROUP_RMDIR_STEP_MS);
		if (rmdir(path) == 0 || errno == ENOENT)
			return (0);
		if (errno != EBUSY)
			return (-1);
	}
	return (-1);
}

/*
 * The cgroup name under root: the most it held said, then ended
 * (cgroup_end), waited for.
 */
static int
cgroup_remove(const char *root, const char *name)
{
	static const char	*peaks[] = {
	    "pids.peak", "memory.peak", "memory.swap.peak"
	};
	char			 kpath[SESSION_PATH_MAX], peak[32];
	size_t			 p;
	ssize_t			 n;
	int			 fd;

	/*
	 * The most it held at once, said before the group goes: what its
	 * pids.max and memory.max must allow -- tasks (threads, each),
	 * bytes, swapped bytes.  A kernel with no such file, or no group,
	 * says nothing of it.
	 */
	for (p = 0; name != NULL && validate_session_name(name) == 0 &&
	    p < sizeof(peaks) / sizeof(peaks[0]); p++) {
		if (snprintf_safe(kpath, sizeof(kpath), "%s/%s/%s", root,
		    name, peaks[p]) != 0 ||
		    (fd = open(kpath, O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		n = read(fd, peak, sizeof(peak) - 1);
		(void)close(fd);
		if (n <= 0)
			continue;
		peak[n] = '\0';
		peak[strcspn(peak, "\n")] = '\0';
		warnx("%s %s: %s %s", strcmp(root, SESSION_CGROUP_GFX_ROOT) ==
		    0 ? "vmm-gfx" : strcmp(root, SESSION_CGROUP_GFXVM_ROOT) ==
		    0 ? "gfx VM" : "session", name, peaks[p], peak);
	}
	return (cgroup_end(root, name, CGROUP_RMDIR_TRIES));
}

/*
 * Set up cgroup v2 resource limits for a session.
 *
 * Creates the per-session cgroup directory under its root
 * (session_cgroup_root), enables memory/pids/cpu controllers, writes
 * the requested limits, and moves the child process into the cgroup.
 *
 * Called from the parent after fork, before signaling the child
 * to proceed with namespace setup.  The child inherits the cgroup
 * membership; all its descendants (grandchild, reaper, app) end
 * up in the same cgroup.
 */
static int
cgroup_setup(const struct session_config *cfg, pid_t child_pid)
{
	const char	*root = session_cfg_cgroup_root(cfg);
	char		 path[SESSION_PATH_MAX];
	char		 value[CGROUP_VALUE_MAX];

	/*
	 * Create the parent cgroup, the sessions' or the vmm-gfx's.  0755
	 * per cgroup2 convention: control files stay root-writable, and an
	 * unprivileged lookup under the root gets an honest ENOENT instead
	 * of EACCES.
	 */
	if (mkdir_beneath(AT_FDCWD, root, 0755) != 0)
		return (-1);
	/* mkdir mode is umask-filtered; pin it. */
	if (chmod(root, 0755) != 0)
		return (-1);

	/*
	 * Memory accounting is unconditional: a VM's guest RAM (and
	 * any session's footprint) must be charged to the session
	 * cgroup whether or not a limit is configured, or "OOM kills
	 * the right thing" is a claim, not a property.  Accounting
	 * without limits costs next to nothing.
	 */
	(void)sys_put(SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
	    "+memory");
	if (snprintf_safe(path, sizeof(path), "%s/cgroup.subtree_control",
	    root) != 0)
		return (-1);
	(void)sys_put(path, "+memory");

	/*
	 * Enable controllers at each level of the hierarchy.
	 * Write one controller at a time — the kernel processes
	 * subtree_control writes atomically, so requesting an
	 * unavailable controller would block all others.
	 * These writes are idempotent.
	 */
	if (cfg->cg_mem_max != 0 || cfg->cg_mem_high != 0 ||
	    cfg->cg_swap_max != 0) {
		(void)sys_put(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
		    "+memory");
		if (sys_put(path, "+memory") != 0)
			return (-1);
	}
	if (cfg->cg_pids_max != 0) {
		(void)sys_put(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
		    "+pids");
		if (sys_put(path, "+pids") != 0)
			return (-1);
	}
	if (cfg->cg_cpu_weight != 0 || cfg->cg_cpu_max != 0) {
		(void)sys_put(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
		    "+cpu");
		if (sys_put(path, "+cpu") != 0)
			return (-1);
	}
	if (cfg->cg_io_idle) {
		(void)sys_put(
		    SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control", "+io");
		if (sys_put(path, "+io") != 0)
			return (-1);
	}

	/* Create per-session cgroup. */
	if (snprintf_safe(path, sizeof(path), "%s/%s", root, cfg->name) != 0)
		return (-1);
	/*
	 * 0755, pinned past the umask: the dom0's F2 panel, the compositor
	 * unprivileged, reads its counters (memory.current, pids.current,
	 * cpu.stat); the control files stay root's to write, and a container
	 * sees no sibling's from its own cgroup namespace.
	 */
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		return (-1);
	if (chmod(path, 0755) != 0)
		return (-1);

	/* Write resource limits. */
	if (cfg->cg_mem_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    "%s/%s/memory.max",
		    root, cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu",
		    (unsigned long long)session_mem_max(cfg)) != 0)
			return (-1);
		if (sys_put(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_mem_high != 0) {
		if (snprintf_safe(path, sizeof(path),
		    "%s/%s/memory.high",
		    root, cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu",
		    (unsigned long long)cfg->cg_mem_high) != 0)
			return (-1);
		if (sys_put(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_swap_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    "%s/%s/memory.swap.max",
		    root, cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu",
		    (unsigned long long)cfg->cg_swap_max) != 0)
			return (-1);
		if (sys_put(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_pids_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    "%s/%s/pids.max",
		    root, cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%u",
		    cfg->cg_pids_max) != 0)
			return (-1);
		if (sys_put(path, value) != 0)
			return (-1);
	}

	if (cfg->cg_cpu_weight != 0) {
		if (snprintf_safe(path, sizeof(path),
		    "%s/%s/cpu.weight",
		    root, cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%u",
		    cfg->cg_cpu_weight) != 0)
			return (-1);
		if (sys_put(path, value) != 0)
			return (-1);
	}

	/*
	 * The idle I/O class (BLK_CGROUP_IOPRIO): ttvm reads a
	 * whole home off the store and its I/O waits on every other's,
	 * which mq-deadline honours (io.weight needs iocost, off here).
	 */
	if (cfg->cg_io_idle) {
		if (snprintf_safe(path, sizeof(path), "%s/%s/io.prio.class",
		    root, cfg->name) != 0)
			return (-1);
		if (sys_put(path, "idle") != 0)
			return (-1);
	}

	/*
	 * cpu.max is the ceiling cpu.weight is not: quota out of the
	 * kernel's 100 ms period.  100 percent = one full CPU, so a
	 * spinning guest burns its budget, not the machine's idle.
	 */
	if (cfg->cg_cpu_max != 0) {
		if (snprintf_safe(path, sizeof(path),
		    "%s/%s/cpu.max",
		    root, cfg->name) != 0)
			return (-1);
		if (snprintf_safe(value, sizeof(value), "%llu 100000",
		    (unsigned long long)cfg->cg_cpu_max * 1000) != 0)
			return (-1);
		if (sys_put(path, value) != 0)
			return (-1);
	}

	/*
	 * A vmm-gfx's memory: past its memory.max the kernel kills the
	 * whole group, never a thread of it alone, which would leave
	 * fences that never signal; and in a global OOM it is the first
	 * taken, before dom0.
	 */
	if (cfg->kind == SESSION_KIND_GFX) {
		if (snprintf_safe(path, sizeof(path), "%s/%s/memory.oom.group",
		    root, cfg->name) != 0 || sys_put(path, "1") != 0)
			return (-1);
		if (snprintf_safe(path, sizeof(path), "/proc/%d/oom_score_adj",
		    (int)child_pid) != 0 || sys_put(path, "1000") != 0)
			return (-1);
	}

	/*
	 * No swap for a vmm-gfx, where its bound would not hold its pages,
	 * nor for a VM given a card: its guest RAM is pinned for the card's
	 * DMA, so swap could only take the VMM's own pages, and at the
	 * bound a swap-out still in flight holds its page, the reclaim
	 * fails and the kernel kills the VM.
	 */
	if (cfg->kind == SESSION_KIND_GFX || cfg->vfio_container != 0) {
		if (snprintf_safe(path, sizeof(path), "%s/%s/memory.swap.max",
		    root, cfg->name) != 0 || sys_put(path, "0") != 0)
			return (-1);
	}

	/* Move child into the cgroup. */
	if (snprintf_safe(path, sizeof(path),
	    "%s/%s/cgroup.procs", root, cfg->name) != 0)
		return (-1);
	if (snprintf_safe(value, sizeof(value), "%d",
	    (int)child_pid) != 0)
		return (-1);
	if (sys_put(path, value) != 0)
		return (-1);

	return (0);
}

/* The bus pair's ends that are still open (session_launch). */
static void
close_bus_pair(int *sv)
{
	if (sv[0] >= 0)
		(void)close(sv[0]);
	if (sv[1] >= 0)
		(void)close(sv[1]);
	sv[0] = sv[1] = -1;
}

int
session_bus_pair(const struct session_config *cfg, int sv[2])
{
	/*
	 * The trunk's bus takes no descriptor either way: the kernel
	 * checks the receiver's flag, so the compositor's end stops a port
	 * leaving the process that holds them all, and the VMM's end, which
	 * -T checks, stops a descriptor queueing in it.  Both, before the
	 * fork.  A VM's
	 * carries its framebuffer's descriptor to the compositor, whose end
	 * takes it; the VMM's end takes none, which a VMM on a 3D GPU path
	 * checks.  A container's or a daemon's end takes the frame buffers
	 * dom0 gives it, each beside its BUF_GIVE; dom0 sends no other.
	 */
	if (cfg->net == SESSION_NET_TRUNK || cfg->backup || cfg->devvm)
		return (net_rights_pair(SOCK_STREAM, NET_RIGHTS_OFF_BOTH, sv));
	return (net_rights_pair(SOCK_STREAM, cfg->kind == SESSION_KIND_VM ?
	    NET_RIGHTS_OFF_1 : 0, sv));
}

pid_t
session_launch(struct session_config *cfg)
{
	sigset_t	set, oset, pend;
	pid_t		pid;
	ssize_t		nw;
	int		sv[2];
	int		sync_fd[2];
	int		root = -1;
	int		sig;
	char		errbuf[256];
	char		byte;

	errbuf[0] = '\0';
	if (session_config_validate(cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("session config invalid: %s", errbuf);
		return (-1);
	}

	/*
	 * A container's or a daemon's root, pinned and checked here, root,
	 * before the fork: only root can change what was checked, and the
	 * child uses this fd, never the path.  A VM never pivots, nor a
	 * vmm-gfx; an image session roots on its image.
	 */
	if (cfg->kind != SESSION_KIND_VM && cfg->kind != SESSION_KIND_GFX &&
	    cfg->image == NULL && (session_rootfs_pin(cfg->rootfs,
	    SESSION_ROOTS_ROOT, &root, errbuf, sizeof(errbuf)) != 0 ||
	    session_rootfs_ok(root, cfg, errbuf, sizeof(errbuf)) != 0)) {
		warnx("session %s: %s", cfg->name, errbuf);
		if (root >= 0)
			(void)close(root);
		return (-1);
	}

	/*
	 * Create a socketpair for bus communication.  sv[0] stays
	 * with the compositor (caller), sv[1] goes to the daemon
	 * via fd inheritance + execve -f.
	 *
	 * SOCK_CLOEXEC ensures the compositor's end does not leak
	 * into subsequent sessions.  The child clears CLOEXEC on
	 * its end before execve.  A vmm-gfx has no bus: it speaks only
	 * to its VM, on -R.  Nor has the gfx VM: no one reads it, and its
	 * ports and trunk are its own.
	 */
	sv[0] = sv[1] = -1;
	if (cfg->kind != SESSION_KIND_GFX && !cfg->gfxvm && !cfg->diskvm &&
	    session_bus_pair(cfg, sv) != 0) {
		if (root >= 0)
			(void)close(root);
		return (-1);
	}

	/*
	 * Sync pipe for cgroup setup.  The child blocks on
	 * read(sync_fd[0]) until the parent has created the
	 * cgroup, written limits, and moved the child into it.
	 * One byte means proceed; EOF means cgroup setup failed.
	 */
	if (pipe2(sync_fd, O_CLOEXEC) != 0) {
		close_bus_pair(sv);
		if (root >= 0)
			(void)close(root);
		return (-1);
	}

	cfg->bus_fd = sv[1];

	pid = fork();
	/* The child has the pin (its cwd, then closed), or nobody does. */
	if (pid != 0 && root >= 0)
		(void)close(root);
	if (pid < 0) {
		close_bus_pair(sv);
		(void)close(sync_fd[0]);
		(void)close(sync_fd[1]);
		return (-1);
	}

	if (pid == 0) {
		if (sv[0] >= 0)		/* the compositor's end, not ours */
			(void)close(sv[0]);
		(void)close(sync_fd[1]);
		/*
		 * Standard error into the monitor's pipe (mon_log.h), before
		 * anything is said: every line of the session goes through
		 * the monitor's budget.  Standard output stays: a VM's guest
		 * serial, budgeted by its VMM (vmm/serial.c); /dev/null for
		 * the rest.
		 */
		if (cfg->log_fd > 0 && cfg->log_fd != STDERR_FILENO) {
			if (dup2(cfg->log_fd, STDERR_FILENO) < 0)
				_exit(SESSION_EXIT_FDSETUP);
			(void)close(cfg->log_fd);
		}
		child_setup(cfg, sync_fd[0], root);
		/* NOTREACHED */
	}

	/* Parent: close daemon's end, keep compositor's end. */
	if (sv[1] >= 0)
		(void)close(sv[1]);
	sv[1] = -1;			/* closed; not closed again */
	(void)close(sync_fd[0]);

	/*
	 * Every session gets a cgroup, limits or not: it is the one handle
	 * that can always kill whatever the namespace still holds — the
	 * backstop for the instants before PID 1 arms its parent-death
	 * signal.  The limit writes stay conditional.
	 *
	 * Set up cgroup resource limits before signaling the child to
	 * proceed.  On failure, close the sync pipe without writing — the
	 * child sees EOF and exits SESSION_EXIT_CGROUP.
	 */
	if (cgroup_setup(cfg, pid) != 0) {
		(void)close(sync_fd[1]);
		(void)waitpid(pid, NULL, 0);
		(void)cgroup_remove(session_cfg_cgroup_root(cfg), cfg->name);
		close_bus_pair(sv);
		return (-1);
	}

	/*
	 * Signal child to proceed.  Block SIGPIPE so a broken pipe (child
	 * died) yields EPIPE instead of killing the compositor.  Per-thread
	 * mask via sigprocmask — safe even if compositor becomes
	 * multi-threaded (on Linux, sigprocmask is per-thread when linked
	 * against glibc).
	 */
	sigemptyset(&set);
	sigaddset(&set, SIGPIPE);
	(void)sigprocmask(SIG_BLOCK, &set, &oset);

	byte = 1;
	for (;;) {
		nw = write(sync_fd[1], &byte, 1);
		if (nw < 0 && errno == EINTR)
			continue;
		break;
	}

	/* Drain pending SIGPIPE before restoring mask. */
	sigpending(&pend);
	if (sigismember(&pend, SIGPIPE))
		(void)sigwait(&set, &sig);
	(void)sigprocmask(SIG_SETMASK, &oset, NULL);

	if (nw != 1) {
		(void)close(sync_fd[1]);
		(void)waitpid(pid, NULL, 0);
		(void)cgroup_remove(session_cfg_cgroup_root(cfg), cfg->name);
		close_bus_pair(sv);
		return (-1);
	}
	(void)close(sync_fd[1]);

	cfg->bus_fd = sv[0];

	/*
	 * Return the intermediate child PID.  This child:
	 * - Forwards signals to the grandchild (PID 1
	 *   in the new namespace).
	 * - Exits with the grandchild's exit status.
	 * So session_wait() and session_kill() both work on
	 * this PID.
	 */
	return (pid);
}

int
session_wait(pid_t pid)
{
	int	status;

	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		break;
	}

	return (status);
}

int
session_kill(pid_t pid, int grace_ms, int timeout_ms, int *statusp)
{
	struct pollfd	dummy;
	pid_t		ret;
	int		elapsed, step, status, sent;

	if (statusp != NULL)
		*statusp = -1;

	/*
	 * Already reaped by whoever owns SIGCHLD: gone is gone, and
	 * kill(0)/kill(-1) must never leave this function.
	 */
	if (pid <= 0)
		return (0);

	if (grace_ms < 0)
		grace_ms = 0;
	if (timeout_ms < 0)
		timeout_ms = 0;

	/*
	 * Poll in KILL_POLL_STEP_MS steps.  For grace_ms nothing is sent:
	 * the session ends itself (its children killed, waited for, then
	 * itself).  An end reaped before the SIGTERM is the session's own,
	 * whatever its status.  After it, an end by the signal sent is ours.
	 */
	sent = 0;
	elapsed = 0;
	step = KILL_POLL_STEP_MS;
	for (;;) {
		ret = waitpid(pid, &status, WNOHANG);
		if (ret > 0) {
			/*
			 * Launch failures are reaped HERE — the
			 * compositor's DESTROY beats the monitor's
			 * SIGCHLD sweep — so the SESSION_EXIT_*
			 * strings reach a log here, or from a caller
			 * that takes the end by statusp and names it.
			 */
			if (statusp == NULL && WIFEXITED(status) &&
			    WEXITSTATUS(status) != 0) {
				const char	*es;

				es = session_exit_str(WEXITSTATUS(status));
				warnx("session child %d exited %d%s%s",
				    (int)pid, WEXITSTATUS(status),
				    es != NULL ? ": " : "",
				    es != NULL ? es : "");
			} else if (statusp == NULL && WIFSIGNALED(status)) {
				warnx("session child %d killed by "
				    "signal %d", (int)pid,
				    WTERMSIG(status));
			}
			if (statusp != NULL && !(sent && WIFSIGNALED(status) &&
			    WTERMSIG(status) == SIGTERM))
				*statusp = status;
			return (0);
		}
		if (ret < 0) {
			if (errno == ECHILD)
				return (0);	/* already reaped */
			return (-1);
		}
		if (!sent && elapsed >= grace_ms) {
			if (kill(pid, SIGTERM) != 0 && errno != ESRCH)
				return (-1);
			sent = 1;
			elapsed = 0;
			continue;
		}
		if (sent && elapsed >= timeout_ms)
			break;

		/* Sleep via poll with no fds. */
		memset(&dummy, 0, sizeof(dummy));
		dummy.fd = -1;
		(void)poll(&dummy, 1, step);
		elapsed += step;
	}

	/* Still alive — SIGKILL. */
	if (kill(pid, SIGKILL) != 0 && errno != ESRCH)
		return (-1);

	for (;;) {
		if (waitpid(pid, &status, 0) >= 0) {
			if (statusp != NULL && !(WIFSIGNALED(status) &&
			    (WTERMSIG(status) == SIGTERM ||
			    WTERMSIG(status) == SIGKILL)))
				*statusp = status;
			break;
		}
		if (errno == EINTR)
			continue;
		if (errno != ECHILD)
			return (-1);
		break;
	}

	return (0);
}

int
session_cleanup(const char *name)
{
	return (cgroup_remove(SESSION_CGROUP_ROOT, name));
}

int
session_cgroup_gone(const char *root, const char *name)
{
	return (cgroup_end(root, name, 1));
}

/* A process's start time, field 22 of its stat: 0 for none. */
static unsigned long long
proc_start(pid_t pid)
{
	char			 path[64], buf[1024], *p;
	unsigned long long	 t = 0;
	ssize_t			 n;
	int			 fd, f;

	(void)snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	/* Past the comm, which may hold spaces: field 3 on. */
	if ((p = strrchr(buf, ')')) == NULL)
		return (0);
	for (f = 2; f < 22 && p != NULL; f++)
		p = strchr(p + 1, ' ');
	if (p != NULL)
		t = strtoull(p + 1, NULL, 10);
	return (t);
}

/*
 * The sessions' cgroups this monitor's: the owner SESSION_CGROUP_ROOT
 * names (SESSION_CGROUP_OWNER, "pid start") when that process still
 * runs, else this one, written there.  1 ours now, 0 another live
 * monitor's, -1 said.
 */
static int
cgroup_own(void)
{
	char			 rec[64], self[64];
	unsigned long long	 start;
	ssize_t			 n;
	int			 pid;

	if (mkdir_beneath(AT_FDCWD, SESSION_CGROUP_ROOT, 0755) != 0) {
		warn("monitor: %s", SESSION_CGROUP_ROOT);
		return (-1);
	}
	(void)snprintf(self, sizeof(self), "%d %llu", (int)getpid(),
	    proc_start(getpid()));
	n = getxattr(SESSION_CGROUP_ROOT, SESSION_CGROUP_OWNER, rec,
	    sizeof(rec) - 1);
	if (n > 0) {
		rec[n] = '\0';
		if (sscanf(rec, "%d %llu", &pid, &start) == 2 &&
		    pid != (int)getpid() && start != 0 &&
		    proc_start((pid_t)pid) == start)
			return (0);
	}
	if (setxattr(SESSION_CGROUP_ROOT, SESSION_CGROUP_OWNER, self,
	    strlen(self), 0) != 0) {
		warn("monitor: %s: %s", SESSION_CGROUP_ROOT,
		    SESSION_CGROUP_OWNER);
		return (-1);
	}
	return (1);
}

/* The real uid of the first task in the cgroup at path; 0 none. */
static uid_t
cgroup_uid(const char *path)
{
	char	p[SESSION_PATH_MAX], line[128];
	FILE	*f;
	uid_t	 uid = 0;
	int	 pid = 0;

	if (snprintf_safe(p, sizeof(p), "%s/cgroup.procs", path) != 0 ||
	    (f = fopen(p, "re")) == NULL)
		return (0);
	if (fscanf(f, "%d", &pid) != 1)
		pid = 0;
	(void)fclose(f);
	(void)snprintf(p, sizeof(p), "/proc/%d/status", pid);
	if (pid <= 0 || (f = fopen(p, "re")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "Uid: %u", &uid) == 1)
			break;
	(void)fclose(f);
	return (uid);
}

int
session_cgroups_left(void (*stays)(const char *, const char *, uid_t))
{
	static const char	*roots[] = { SESSION_CGROUP_ROOT,
	    SESSION_CGROUP_GFX_ROOT, SESSION_CGROUP_GFXVM_ROOT };
	char			 path[SESSION_PATH_MAX];
	struct dirent		*de;
	DIR			*d;
	size_t			 r;
	int			 n = 0;

	switch (cgroup_own()) {
	case 0:
		warnx("monitor: another monitor runs; what it holds is its");
		return (0);
	case -1:
		return (-1);
	}
	for (r = 0; r < sizeof(roots) / sizeof(roots[0]); r++) {
		if ((d = opendir(roots[r])) == NULL)
			continue;
		while ((de = readdir(d)) != NULL) {
			if (de->d_type != DT_DIR || de->d_name[0] == '.' ||
			    validate_session_name(de->d_name) != 0 ||
			    snprintf_safe(path, sizeof(path), "%s/%s",
			    roots[r], de->d_name) != 0)
				continue;
			warnx("monitor: %s, left by a run before: its tasks "
			    "killed", path);
			n++;
			if (cgroup_remove(roots[r], de->d_name) == 0)
				continue;
			warnx("monitor: %s stays; what it holds is held till "
			    "it goes", path);
			stays(roots[r], de->d_name, cgroup_uid(path));
		}
		(void)closedir(d);
	}
	return (n);
}

int
session_gfx_cleanup(const char *name)
{
	return (cgroup_remove(SESSION_CGROUP_GFX_ROOT, name));
}

int
session_gfxvm_cleanup(const char *name)
{
	return (cgroup_remove(SESSION_CGROUP_GFXVM_ROOT, name));
}

int
session_cgroup_mem_max(const char *root, const char *name, uint64_t bytes)
{
	char	path[SESSION_PATH_MAX], value[CGROUP_VALUE_MAX];

	if (name != NULL && validate_session_name(name) != 0)
		return (-1);
	if ((name != NULL ? snprintf_safe(path, sizeof(path),
	    "%s/%s/memory.max", root, name) : snprintf_safe(path,
	    sizeof(path), "%s/memory.max", root)) != 0 ||
	    snprintf_safe(value, sizeof(value), "%llu",
	    (unsigned long long)bytes) != 0)
		return (-1);
	return (sys_put(path, value));
}

int
session_gfxvm_parent(uint64_t bytes)
{
	/*
	 * As cgroup_setup makes a root: 0755, and the memory controller on
	 * at the top and here, so each child's use counts in the parent.
	 */
	if (mkdir_beneath(AT_FDCWD, SESSION_CGROUP_GFXVM_ROOT, 0755) != 0 ||
	    chmod(SESSION_CGROUP_GFXVM_ROOT, 0755) != 0)
		return (-1);
	(void)sys_put(SESSION_CGROUP_V2_ROOT "/cgroup.subtree_control",
	    "+memory");
	if (sys_put(SESSION_CGROUP_GFXVM_ROOT "/cgroup.subtree_control",
	    "+memory") != 0)
		return (-1);
	return (session_cgroup_mem_max(SESSION_CGROUP_GFXVM_ROOT, NULL,
	    bytes));
}

/* The cgroup name under root, made when not there, 0755 past the umask. */
static int
cgroup_dir(const char *root, const char *name)
{
	char	path[SESSION_PATH_MAX];

	if (snprintf_safe(path, sizeof(path), "%s/%s", root, name) != 0 ||
	    mkdir_beneath(AT_FDCWD, path, 0755) != 0)
		return (-1);
	return (chmod(path, 0755));
}

int
session_dom0_floor(const char *root, uint64_t host, pid_t pid)
{
	char	path[SESSION_PATH_MAX], value[CGROUP_VALUE_MAX];

	if (host <= SESSION_DOM0_MEM_MIN)
		return (-1);
	/* The memory controller on at root, as cgroup_setup turns it on. */
	if (snprintf_safe(path, sizeof(path), "%s/cgroup.subtree_control",
	    root) != 0)
		return (-1);
	(void)sys_put(path, "+memory");
	if (cgroup_dir(root, SESSION_CGROUP_DOM0_NAME) != 0 ||
	    snprintf_safe(path, sizeof(path), "%s/%s/memory.min", root,
	    SESSION_CGROUP_DOM0_NAME) != 0 ||
	    snprintf_safe(value, sizeof(value), "%llu",
	    (unsigned long long)SESSION_DOM0_MEM_MIN) != 0 ||
	    sys_put(path, value) != 0)
		return (-1);
	if (cgroup_dir(root, SESSION_CGROUP_GFX_NAME) != 0 ||
	    session_cgroup_mem_max(root, SESSION_CGROUP_GFX_NAME,
	    host - SESSION_DOM0_MEM_MIN) != 0)
		return (-1);
	if (snprintf_safe(path, sizeof(path), "%s/%s/cgroup.procs", root,
	    SESSION_CGROUP_DOM0_NAME) != 0 ||
	    snprintf_safe(value, sizeof(value), "%d", (int)pid) != 0)
		return (-1);
	return (sys_put(path, value));
}
