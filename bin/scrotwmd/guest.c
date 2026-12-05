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
 * guest-std init: scrotwmd as a VM guest's PID 1, under our blob or
 * the host's kernel.
 *
 * Root does the little that needs root, and forks: it says hello on
 * the serial console; inserts the modules the initramfs brought, if
 * any (modules_load); holds the guest's Mesa the VMM gave beside the
 * kernel, on native context (gmesa_take); makes /dev/vda the root when
 * the VMM attached a disk, and bumps the boot count it holds
 * (root_switch); deletes the initramfs it came from, all but that Mesa
 * (initramfs_delete); mounts what a userland needs to run
 * (runtime_mounts), makes the session's user its runtime directory and
 * its home (user_places), gives it the GPU device's render node, with
 * sysfs (gpu_node), and binds that Mesa over the root's (mesa_bind);
 * with a whole NVIDIA GPU it holds instead the firmware and the glibc
 * compositor the VMM gave, binds the firmware over the root's
 * (gfw_take, gfw_bind), and checks the root's NVIDIA libraries and
 * makes the driver's device files (nv_ready).
 * The child execs this same program as the guest's compositor, with
 * the environment the host's launcher would have given a daemon and
 * its output on a pipe: still root, it maps the pixel window named on
 * the command line (fb_open), opens the wire on the lowest vport it
 * finds (open_wire), drops to the user the launcher named on the same
 * command line — never root, never the volume's word — and returns
 * into main() to be the compositor scrotwmd already is, holding the
 * wire and the window that PID 1 never had.  PID 1 keeps the console:
 * it relays the compositor's lines under a prefix nothing else can
 * write, says the child's identity from the kernel's own record of
 * it, waits for that child alone, and ends the guest — exit 0 is the
 * power-off, anything else a reboot, which the VMM tells apart.
 */

#include "bin/scrotwmd/chromium_flags.h"
#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/stop_budget.h"
#include "bin/scrotwmd/guest_gpu.h"
#include "bin/scrotwmd/guest_kms.h"
#include "lib/libsession/net_rec.h"
#include "bin/scrotwmd/guest_mesa.h"
#include "bin/scrotwmd/guest_nv.h"
#include "bin/scrotwmd/guest_wifi.h"
#include "bin/swm-ntp/swm_ntp.h"

#include "kernel/count.h"
#include "kernel/fb_cmdline.h"
#include "lib/libcompat/closefrom.h"
#include "kernel/resolv.h"
#include "kernel/modules.h"
#include "kernel/osrelease.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_port.h"
#include "lib/libsession/dev_agent.h"
#include "lib/libsession/gfxvm_agent.h"
#include "lib/libsession/gfxvm_jail.h"
#include "lib/libsession/sysfs.h"		/* sys_line */
#include "lib/libsession/seccomp.h"
#include "lib/libsession/net_agent.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_ntp.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_caps.h"
#include "lib/libsession/session_uid.h"
#include "lib/libsession/stop_order.h"
#include "lib/libcompat/strl.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <net/if_arp.h>

#include <linux/capability.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/seccomp.h>
#include <linux/module.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VPORT_TRIES	50	/* x TICK_MS */

#define DISK_DEV	"/dev/vda"
#define DISK_MNT	"/mnt"
#define DISK_LOWER	"/lower"	/* a read-only disk, under the overlay */
#define DISK_UPPER	"/upper"	/* the tmpfs over it */
#define DISK_WRITES	"/.writes"	/* the tmpfs's writes, read-only */
#define DISK_COUNT	"/swm-boot"	/* on the root, once the disk is it */
#define ROOT_OSRELEASE	"/etc/os-release"
#define DISK_TRIES	50	/* x 100ms */

#define MODULES_LIST	"/modules.list"
#define MODULES_GPU	"/modules.gpu"	/* NVIDIA's, with the archive */
#define MODULES_COMPUTE	"/modules.compute"	/* uvm, on the word */
#define MODULES_KERNEL	"/modules.kernel"
#define MODULES_BUF	4096
#define PROBE_FD	3	/* the compute proof's own file, in its child */
#define MODULE_PASSES	4

/* A bound of our own on the command line, above any arch's. */
#define CMDLINE_MAX	4096

/* The identity a guest with no user named runs its userland as. */
#define NOBODY_NAME	"nobody"
#define NOBODY_ID	65534U

/* What the launcher's child_exec gives a daemon; the same here. */
#define GUEST_PATH	"/usr/bin:/bin:/usr/local/bin"
/*
 * loksh, so the guest's login shell reads the ksh .profile the volume
 * carries -- the same shell the container gets by config.  The disk
 * provides it; deriving the shell from the guest's own passwd is the
 * identity work still to do.
 */
#define GUEST_SHELL	"/bin/loksh"

/* The compositor's option, in the argv PID 1 execs it with. */
#define GUEST_ARGV0	"scrotwmd"
#define GUEST_OPTION	"-g"

/*
 * The sweep before the root goes read-only (stop_order.h): SIGHUP, then
 * SIGTERM, then SIGKILL.  5 s at most: after the compositor's own stop
 * and its X server's, below dom0's 19 s (stop_budget.h).
 */
static const struct stop_plan	sweep_plan = {
	.hup_ms = GUEST_SWEEP_HUP_MS,
	.term_ms = GUEST_SWEEP_TERM_MS,
	.kill_ms = GUEST_SWEEP_KILL_MS,
};

/*
 * The compositor's console lines come through PID 1, under a prefix
 * PID 1 never writes for itself, at most this many bytes a boot.
 *
 * The number matters, and it is smaller than the host's: the VMM cuts
 * the whole serial at SERIAL_BUDGET (vmm/serial.c) and drops
 * every byte after it, PID 1's included.  A relay budget above that
 * one would never bind — the userland would spend the host's cap
 * first and take PID 1's verdict down with it, which is the one line
 * the host must have.  So PID 1 stops relaying well before, and what
 * is left over is the witness's.
 */
#define LOG_PREFIX	"[compositor] "
#define LOG_PREFIX_MAX	(sizeof("[compositor ") + SESSION_USER_MAX + 2)
#define LOG_LINE_MAX	1024
#define LOG_BUDGET	(256UL * 1024)

/*
 * How long the child has to drop its privileges, from the fork.  It
 * opens the window and scans for its port first, so the deadline must
 * outlast that scan or PID 1 kills a compositor that is merely early.
 */
#define TICK_MS		100
#define DISK_SAY_MS	5000
#define DISK_SAY_END_MS	120000
/* When the compositor's NVIDIA libraries are listed from its maps. */
#define MAPS_SAY_MS	30000
#define DROP_TIMEOUT_MS	(4 * VPORT_TRIES * TICK_MS)


/*
 * What every line this process writes begins with.  The name is
 * added as soon as the cmdline has been read, because from then on
 * more than one guest can be writing to the same descriptor — the
 * VMMs of two VM sessions share the compositor's stdout — and a line
 * that does not say whose it is cannot be read as either's.  Lines
 * from before that point are the ones no name exists for yet.
 *
 * It is also the reason guest_say() takes a whole line: the prefix
 * and the line leave in one write(2), so nothing can land between
 * them.
 */
#define GUEST_TAG	"guest-std "

static char	guest_tag[sizeof(GUEST_TAG) + SESSION_USER_MAX + 1] =
		    GUEST_TAG;
static size_t	guest_tag_len = sizeof(GUEST_TAG) - 1;

static void
guest_tag_set(const char *name)
{
	int	n;

	n = snprintf(guest_tag, sizeof(guest_tag), GUEST_TAG "%s ", name);
	if (n < 0 || (size_t)n >= sizeof(guest_tag)) {
		/* Cannot happen: name is bounded by SESSION_USER_MAX. */
		(void)snprintf(guest_tag, sizeof(guest_tag), GUEST_TAG);
		n = (int)sizeof(GUEST_TAG) - 1;
	}
	guest_tag_len = (size_t)n;
}

/*
 * What a relayed compositor line begins with.  It names the session
 * for the same reason guest_say's tag does: two guests write to one
 * descriptor, and a line that does not say whose it is is no
 * evidence about either.
 */
static char	log_prefix[LOG_PREFIX_MAX] = LOG_PREFIX;
static size_t	log_prefix_len = sizeof(LOG_PREFIX) - 1;

static void
log_prefix_set(const char *name)
{
	int	n;

	n = snprintf(log_prefix, sizeof(log_prefix), "[compositor %s] ",
	    name);
	if (n < 0 || (size_t)n >= sizeof(log_prefix)) {
		(void)snprintf(log_prefix, sizeof(log_prefix), LOG_PREFIX);
		n = (int)sizeof(LOG_PREFIX) - 1;
	}
	log_prefix_len = (size_t)n;
}

void
guest_say(const char *s)
{
	static int	tagged = -1;
	struct iovec	iov[2];
	int		n = 0;

	/*
	 * Only PID 1 names itself.  Both roles say things through
	 * here, but PID 1 writes to the console the VMM relays and the
	 * compositor writes to a pipe PID 1 reads — and PID 1 puts its
	 * own prefix on every line that comes up it, so a tag here as
	 * well would name the line twice.  Read once: the compositor is
	 * reached through execve, so a flag set before the fork would
	 * not survive to it, and its pid would.
	 */
	if (tagged < 0)
		tagged = getpid() == 1;
	if (s == NULL) {
		tagged = 0;	/* a child of PID 1's that says its own */
		return;
	}
	if (tagged) {
		iov[n].iov_base = guest_tag;
		iov[n].iov_len = guest_tag_len;
		n++;
	}
	iov[n].iov_base = (void *)(uintptr_t)s;
	iov[n].iov_len = strlen(s);
	n++;
	(void)writev(STDOUT_FILENO, iov, n);
}

static void
say_err(const char *what, int e)
{
	char	line[LOG_LINE_MAX];

	(void)snprintf(line, sizeof(line), "%s errno=%d\n", what, e);
	guest_say(line);
}

/*
 * A small whole file into buf as a string, its final newline dropped;
 * empty when it is not there.
 */
static void
read_line(const char *file, char *buf, size_t len)
{
	ssize_t	nr;
	int	fd;

	buf[0] = '\0';
	fd = open(file, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	nr = read(fd, buf, len - 1);
	(void)close(fd);
	if (nr < 0)
		nr = 0;
	buf[nr] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
}

/*
 * The modules the initramfs brought, when it brought any, from one of
 * its lists: a host kernel is modular, and our devices are files
 * under /lib/modules until they are inserted (MODULES_LIST,
 * make guestrd's); our own blob has every driver built in but NVIDIA's
 * and nouveau, their modules, the DRM helpers first, for a VM with a
 * whole NVIDIA GPU (MODULES_GPU, read when the VMM gave the gpu-fw
 * archive, that GPU's sign; nouveau last, the GPU already NVIDIA's, so
 * it never probes it until nouveau_ready moves it), and nothing else
 * happens.  The list is in load order, but a module refused for a
 * symbol it needs is tried again once the rest are in, so the order
 * need only be roughly right.  The archive was built for one kernel
 * version and says which; a different kernel running is said before
 * the first insert, since every one will fail on its version magic.
 */
static void
modules_load(const char *list)
{
	static char	buf[MODULES_BUF];
	struct utsname	u;
	char		*path[MODULES_MAX], magic[4], kver[80], line[200];
	ssize_t		 nr;
	int		 err[MODULES_MAX];
	int		 fd, n, i, pass, pending, loaded, e, flags, over;

	fd = open(list, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	nr = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (nr < 0)
		nr = 0;
	buf[nr] = '\0';
	if (nr == (ssize_t)sizeof(buf) - 1)
		guest_say("modules list longer than its buffer\n");

	memset(&u, 0, sizeof(u));
	(void)uname(&u);
	read_line(MODULES_KERNEL, kver, sizeof(kver));
	if (strcmp(kver, u.release) != 0) {
		(void)snprintf(line, sizeof(line),
		    "kernel skew: initramfs for %s, running %s\n",
		    kver, u.release);
		guest_say(line);
	}

	/* A list that exists is always answered, even an empty one. */
	memset(err, 0, sizeof(err));
	n = modules_parse(buf, path, MODULES_MAX, &over);
	if (over > 0) {
		(void)snprintf(line, sizeof(line),
		    "modules list has %d more than I insert\n", over);
		guest_say(line);
	}

	loaded = 0;
	for (pass = 0; pass < MODULE_PASSES; pass++) {
		pending = 0;
		for (i = 0; i < n; i++) {
			if (path[i] == NULL)
				continue;
			fd = open(path[i], O_RDONLY | O_CLOEXEC);
			if (fd < 0) {
				say_err(path[i], errno);
				path[i] = NULL;
				continue;
			}
			/*
			 * A plain ELF is inserted as it is, and make guestrd
			 * packs nothing else; anything else is handed to
			 * the kernel to unpack, if it speaks the format.
			 */
			e = 0;
			flags = MODULE_INIT_COMPRESSED_FILE;
			if (read(fd, magic, sizeof(magic)) ==
			    (ssize_t)sizeof(magic) &&
			    memcmp(magic, "\177ELF", sizeof(magic)) == 0)
				flags = 0;
			if (syscall(SYS_finit_module, fd, "", flags) != 0 &&
			    errno != EEXIST)
				e = errno;
			(void)close(fd);
			if (e == 0) {
				path[i] = NULL;
				loaded++;
			} else {
				err[i] = e;	/* the last reason, said */
				pending++;
			}
		}
		if (pending == 0)
			break;
	}
	for (i = 0; i < n; i++)
		if (path[i] != NULL)
			say_err(path[i], err[i]);
	(void)snprintf(line, sizeof(line),
	    "modules %d loaded for %s from %s\n", loaded, u.release, list);
	guest_say(line);
}

/*
 * This process the session's user, for good: the compositor's own, and
 * the compute proof's child.  The same two phases the host's launcher
 * runs around its own identity change, and for the same reasons: the
 * halves have to straddle the setuid, and one implementation is the
 * only way the reasoning in session_caps.h can be true of both.  Phase
 * 1 takes no_new_privs, the ambient set and the bounding set while this
 * is still root; the one supplementary group kept is the shared group,
 * when the machine has a share, so the setgid /share directory the host
 * serves is writable, else none; then the gid and uid; phase 2 after it,
 * as setuid emptied the permitted, effective and ambient sets and this
 * empties the inheritable one, which setuid does not touch; and not
 * dumpable, so nothing at the same uid reads this process's memory or
 * descriptors.  0, or -1 said.
 */
int
guest_user_become(const struct guest_user *u)
{
	gid_t	sg = (gid_t)u->share_gid;

	if (session_caps_drop_phase1(0) != 0) {
		say_err("capability bounding set", errno);
		return (-1);
	}
	if ((u->share_gid != 0 ? setgroups(1, &sg) : setgroups(0, NULL)) !=
	    0 || setgid((gid_t)u->gid) != 0 || setuid((uid_t)u->uid) != 0 ||
	    getuid() != (uid_t)u->uid || geteuid() != (uid_t)u->uid ||
	    getgid() != (gid_t)u->gid) {
		say_err("the identity drop failed", errno);
		return (-1);
	}
	if (session_caps_drop_phase2(0) != 0) {
		say_err("capability sets", errno);
		return (-1);
	}
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
		say_err("not dumpable", errno);
		return (-1);
	}
	return (0);
}

/*
 * The compute proof: the archive's gpu-probe, run once as the session's
 * user, never as PID 1 (NVIDIA's closed library runs as the user or
 * not at all), its lines said as PID 1's, its exit when it is not 0.
 * Takes probe.  About two seconds, CUDA's start the most of it, in the
 * serve loop after the compositor is long up.
 */
static void
probe_run(int probe, const struct guest_user *u)
{
	static char	 name[] = "gpu-probe", home[sizeof("HOME=") +
			    sizeof(u->home)];
	char		*argv[] = { name, NULL }, *envp[] = { home, NULL };
	FILE		*f;
	char		 line[LOG_LINE_MAX - 16], said[LOG_LINE_MAX];
	pid_t		 pid;
	int		 p[2], st = -1, nullfd;

	(void)snprintf(home, sizeof(home), "HOME=%s", u->home);
	if (pipe2(p, O_CLOEXEC) != 0) {
		say_err("gpu: probe: pipe", errno);
		(void)close(probe);
		return;
	}
	if ((pid = fork()) == -1) {
		say_err("gpu: probe: fork", errno);
		(void)close(p[0]);
		(void)close(p[1]);
		(void)close(probe);
		return;
	}
	if (pid == 0) {
		if (guest_user_become(u) != 0)
			_exit(1);
		/*
		 * Its stdio, the proof as PROBE_FD, and nothing else of PID
		 * 1's: swept, not left to close-on-exec alone.
		 */
		nullfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
		if (nullfd < 0 || dup2(nullfd, STDIN_FILENO) != STDIN_FILENO ||
		    dup2(p[1], STDOUT_FILENO) != STDOUT_FILENO ||
		    dup2(p[1], STDERR_FILENO) != STDERR_FILENO ||
		    dup2(probe, PROBE_FD) != PROBE_FD ||
		    fcntl(PROBE_FD, F_SETFD, FD_CLOEXEC) != 0)
			_exit(1);
		closefrom(PROBE_FD + 1);
		(void)fexecve(PROBE_FD, argv, envp);
		_exit(127);
	}
	(void)close(p[1]);
	(void)close(probe);
	if ((f = fdopen(p[0], "r")) == NULL)
		(void)close(p[0]);
	while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		(void)snprintf(said, sizeof(said), "gpu: probe: %s\n", line);
		guest_say(said);
	}
	if (f != NULL)
		(void)fclose(f);
	if (waitpid(pid, &st, 0) == pid && (!WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)) {
		(void)snprintf(said, sizeof(said), "gpu: probe: exit %d\n",
		    WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		guest_say(said);
	}
}

/*
 * The loader shut behind the modules, for good: nothing that runs after
 * this, PID 1 or the root's programs, inserts a module (kernel/
 * modules.h).  A kernel with no loader has no knob, and that is said
 * nothing of; any other refusal is said, as it would be a kernel with a
 * loader left open.
 */
static void
modules_shut(void)
{
	int	proc;

	proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (proc < 0) {
		say_err("modules: /proc", errno);
		return;
	}
	if (modules_seal(proc) == 0)
		guest_say("modules: the loader shut\n");
	else if (errno != ENOENT)
		say_err("modules: the loader not shut", errno);
	(void)close(proc);
}

/*
 * The disk on DISK_MNT.  A disk the VMM offers read-only (a disposable's)
 * is mounted read-only under an overlay whose writes go to tmpfs: the
 * userland writes where it likes, and all it wrote ends with the guest.
 * Otherwise the disk itself, read-write.  0, or -1 said.
 */
static int
root_mount(void)
{
	int	fd, ro = 0;

	if ((fd = open(DISK_DEV, O_RDONLY | O_CLOEXEC)) < 0) {
		say_err("disk open failed", errno);
		return (-1);
	}
	if (ioctl(fd, BLKROGET, &ro) != 0) {
		say_err("disk read-only state unknown", errno);
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	if (!ro) {
		if (mount(DISK_DEV, DISK_MNT, "xfs", MS_NODEV | MS_NOSUID,
		    NULL) != 0) {
			say_err("disk mount failed", errno);
			return (-1);
		}
		return (0);
	}
	(void)mkdir(DISK_LOWER, 0755);
	(void)mkdir(DISK_UPPER, 0755);
	/* A log to replay cannot be replayed here: refused, not skipped. */
	if (mount(DISK_DEV, DISK_LOWER, "xfs", MS_RDONLY | MS_NODEV |
	    MS_NOSUID, NULL) != 0) {
		say_err("read-only disk mount failed", errno);
		return (-1);
	}
	if (mount("tmpfs", DISK_UPPER, "tmpfs", MS_NODEV | MS_NOSUID,
	    "mode=0755") != 0 ||
	    mkdir(DISK_UPPER "/u", 0755) != 0 ||
	    mkdir(DISK_UPPER "/w", 0755) != 0 ||
	    mount("overlay", DISK_MNT, "overlay", MS_NODEV | MS_NOSUID,
	    "lowerdir=" DISK_LOWER ",upperdir=" DISK_UPPER "/u,workdir="
	    DISK_UPPER "/w") != 0) {
		say_err("root overlay failed", errno);
		(void)umount(DISK_UPPER);
		(void)umount(DISK_LOWER);
		return (-1);
	}
	/*
	 * What the userland wrote, read-only in the root it gets: the job
	 * at a disposable's end packs it (scrotwmctl(1)).  Without it the
	 * guest runs all the same; the pack then says it found nothing.
	 */
	if ((mkdir(DISK_MNT DISK_WRITES, 0755) != 0 && errno != EEXIST) ||
	    mount(DISK_UPPER "/u", DISK_MNT DISK_WRITES, NULL, MS_BIND,
	    NULL) != 0)
		say_err("root: the writes not shown at " DISK_WRITES, errno);
	else if (mount(NULL, DISK_MNT DISK_WRITES, NULL, MS_REMOUNT |
	    MS_BIND | MS_RDONLY | MS_NODEV | MS_NOSUID, NULL) != 0) {
		/* Never a writable way into the upper layer. */
		say_err("root: the writes not read-only at " DISK_WRITES,
		    errno);
		(void)umount(DISK_MNT DISK_WRITES);
	}
	guest_say("root read-only, writes in memory\n");
	return (0);
}

/* What root_mount mounted, for a switch that did not happen. */
static void
root_unmount(void)
{
	(void)umount(DISK_MNT DISK_WRITES);
	(void)umount(DISK_MNT);
	(void)umount(DISK_UPPER);
	(void)umount(DISK_LOWER);
}

/*
 * The root: the disk the VMM attached, when it did.  Mounted — nodev,
 * nosuid: it carries the userland, and nothing on it is ever setuid
 * or a device node — then made the root the way switch_root does it:
 * /dev and /proc moved onto it, the mount moved onto /, a chroot into
 * it.  We stay PID 1; our pages and descriptors survive.  Then the
 * boot count the root holds (count.c: a file the guest owns, believed
 * only when it is a plain file holding a number) is read, written
 * back one higher and said — the proof that what one boot wrote the
 * next boot reads — and the userland's name, when the root carries
 * an os-release.  Returns 1 switched; 0 when there is no disk, or one
 * that will not mount, said and served on from the initramfs; -1 for
 * a namespace half-switched — one move done, the next refused —
 * which is not served on.
 */
static int
root_switch(void)
{
	char		buf[OSRELEASE_ID_MAX + 32], id[OSRELEASE_ID_MAX + 1];
	struct stat	st;
	unsigned long	n;
	int		i;

	for (i = 0; i < DISK_TRIES; i++) {
		if (access(DISK_DEV, F_OK) == 0)
			break;
		(void)poll(NULL, 0, TICK_MS);
	}
	if (i == DISK_TRIES) {
		guest_say("no disk\n");
		return (0);
	}
	(void)mkdir(DISK_MNT, 0755);
	if (root_mount() != 0)
		return (0);
	/*
	 * Where the moves land, on the volume; already there is fine,
	 * as long as it is a directory: a link there would send the
	 * moves where the disk's author pointed, and PID 1 places its
	 * devtmpfs where it chooses.
	 */
	if ((mkdir(DISK_MNT "/dev", 0755) != 0 && errno != EEXIST) ||
	    (mkdir(DISK_MNT "/proc", 0555) != 0 && errno != EEXIST) ||
	    lstat(DISK_MNT "/dev", &st) != 0 || !S_ISDIR(st.st_mode) ||
	    lstat(DISK_MNT "/proc", &st) != 0 || !S_ISDIR(st.st_mode)) {
		say_err("root: no /dev or /proc directory on the disk",
		    errno);
		root_unmount();
		return (0);
	}
	/* Nothing has moved yet: refused here, the initramfs serves on. */
	if (mount("/dev", DISK_MNT "/dev", NULL, MS_MOVE, NULL) != 0) {
		say_err("root: /dev would not move", errno);
		root_unmount();
		return (0);
	}
	/* From here a refusal leaves a namespace nobody should serve on. */
	if (mount("/proc", DISK_MNT "/proc", NULL, MS_MOVE, NULL) != 0) {
		say_err("root: /proc would not move", errno);
		return (-1);
	}
	if (chdir(DISK_MNT) != 0 ||
	    mount(".", "/", NULL, MS_MOVE, NULL) != 0 ||
	    chroot(".") != 0 || chdir("/") != 0) {
		say_err("root: the switch failed", errno);
		return (-1);
	}
	/*
	 * Make the mount tree recursively private, the way any init does.
	 * A guest app that builds its own sandbox -- a browser's zygote --
	 * unshares a user and mount namespace and then makes "/" private
	 * inside it; the kernel refuses that ("cannot change root
	 * filesystem propagation") when "/" is still the shared mount PID 1
	 * inherited, and the zygote dies ("Zygote process exited
	 * prematurely").  Doing it once here, before any app runs, is what
	 * lets the nested namespace succeed.  Non-fatal: a guest with no
	 * such app still boots.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		say_err("root: make-private failed (nested sandboxes may fail)",
		    errno);
	guest_say("root on " DISK_DEV "\n");

	n = count_read(DISK_COUNT) + 1;
	if (count_write(DISK_COUNT, n) != 0) {
		say_err("disk write failed", errno);
	} else {
		(void)snprintf(buf, sizeof(buf), "disk boot %lu\n", n);
		guest_say(buf);
	}
	if (osrelease_id(ROOT_OSRELEASE, id, sizeof(id)) == 0) {
		(void)snprintf(buf, sizeof(buf), "userland %s\n", id);
		guest_say(buf);
	}
	return (1);
}

/*
 * The command line, read once: the one input the guest gets that did
 * not come from us, parsed by kernel/fb_cmdline.c, which a test can
 * hand hostile strings without booting anything.
 */
static void
cmdline_read(char *buf, size_t len)
{
	ssize_t	n;
	int	fd;

	buf[0] = '\0';
	fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, buf, len - 1);
	(void)close(fd);
	if (n < 0)
		n = 0;
	buf[n] = '\0';
}

/*
 * The identity the userland runs as: the session_uid the launcher was
 * given, on the command line, parsed bounded, the floor enforced and
 * (uid_t)-1 refused.  Never the volume's passwd: the volume is the
 * userland's and would name what it liked.  No user named — a VMM
 * started by hand — is nobody, said; never root.
 */
static void
user_parse(const char *cmdline, struct guest_user *u, int say)
{
	u->share_gid = share_cmdline_gid(cmdline);
	(void)share_cmdline_peers(cmdline, u->share_peers,
	    sizeof(u->share_peers));
	if (user_cmdline_parse(cmdline, u->name, sizeof(u->name), &u->uid,
	    &u->gid) != 0) {
		(void)strlcpy(u->name, NOBODY_NAME, sizeof(u->name));
		u->uid = u->gid = NOBODY_ID;
		/*
		 * Said once, by PID 1; the compositor parses the same
		 * line quietly.
		 */
		if (say)
			guest_say("no user named: userland runs as "
			    "nobody\n");
	}
	/*
	 * From here every line this guest writes says which guest it
	 * is.  Both roles do it: PID 1 and the compositor parse the
	 * same cmdline and write to the same descriptor.
	 */
	guest_tag_set(u->name);
	log_prefix_set(u->name);
}

/*
 * Map the pixel window.  The VMM put a shared region in our physical
 * address space and told us where on the command line; the host maps
 * the same pages, so what the compositor writes there is what it
 * composites.  We never see the descriptor and do not need it — an
 * address is the whole of our side.  STRICT_DEVMEM lets /dev/mem
 * reach reserved regions and not RAM, which is exactly the distinction
 * the VMM drew in e820 — so this succeeds for the window and would
 * fail for guest memory.
 *
 * What the mapping's caching is, the guest kernel decides, and the
 * address has nothing to do with it: with the MTRRs left at zero a
 * KVM guest answers uncachable for every range, wherever the window
 * sits.  What makes it write-back is the default memory type the VMM
 * sets on the vcpu (setup_mtrr in vmm/arch_x86_64.c), which is why
 * CONFIG_MTRR is pinned in the guest's fragment.  O_SYNC is left off
 * because it would ask for uncached outright (x86 maps /dev/mem
 * UC_MINUS under O_DSYNC) and a frame copied here sixty times a
 * second would crawl.
 */
static void
fb_open(const char *cmdline, struct guest_wire *gw)
{
	uint64_t	base, size;
	void		*p;
	char		why[GGPU_LINE];
	int		fd;

	gw->fb = NULL;
	gw->fb_size = 0;
	gw->card = -1;
	if (fb_cmdline_parse(cmdline, &base, &size) != 0)
		return;

	/*
	 * The GPU device, when the VMM gave one (-G): the frames go into its
	 * dumb buffers, which the VMM flushes into the window, and the
	 * window is not mapped here (guest_kms.h).  The driver is built in
	 * and has probed before /init runs.  Only a virtio_gpu card with a
	 * scanout (ggpu_fb_card): a VM given a whole GPU has none, and its
	 * card0 is the real GPU's, whose dumb buffers dom0 never sees.  Any
	 * other card is closed, and the window used.
	 */
	if ((fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC)) >= 0) {
		if (ggpu_fb_card(fd, why, sizeof(why))) {
			gw->card = fd;
			gw->fb_size = size;
			guest_say("pixel window: on the GPU device\n");
			return;
		}
		guest_say(why);
		guest_say("\n");
		(void)close(fd);
	} else if (errno != ENOENT)
		say_err("GPU device unopened, the window used", errno);

	fd = open("/dev/mem", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		guest_say("no /dev/mem\n");
		return;
	}
	p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, (off_t)base);
	(void)close(fd);
	if (p == MAP_FAILED) {
		guest_say("pixel window unmapped\n");
		return;
	}
	gw->fb = p;
	gw->fb_size = size;
	guest_say("pixel window ready\n");
}

/*
 * The wire port: the lowest-numbered vport the guest has (bus_port.h),
 * tried VPORT_TRIES times, TICK_MS apart, by both its callers.
 */
static int
open_wire(void)
{
	return (bus_port_open("/dev", VPORT_TRIES, TICK_MS));
}

/* Say what the guest actually has; grep-able evidence. */
static void
wire_report(void)
{
	DIR		*d;
	struct dirent	*e;

	char	line[LOG_LINE_MAX];
	size_t	n;

	n = (size_t)snprintf(line, sizeof(line), "no wire port; /dev has:");
	d = opendir("/dev");
	if (d != NULL) {
		while ((e = readdir(d)) != NULL) {
			if (strncmp(e->d_name, "vport", 5) != 0 &&
			    strncmp(e->d_name, "hvc", 3) != 0 &&
			    strncmp(e->d_name, "virtio", 6) != 0)
				continue;
			if (n >= sizeof(line) - 2)
				break;
			n += (size_t)snprintf(line + n, sizeof(line) - n,
			    " %s", e->d_name);
			if (n >= sizeof(line))
				n = sizeof(line) - 1;
		}
		(void)closedir(d);
	}
	if (n < sizeof(line) - 1) {
		line[n++] = '\n';
		line[n] = '\0';
	}
	guest_say(line);
}


/*
 * What a userland needs mounted, on the volume or on the initramfs
 * alike: /run for the compositor's socket, /tmp, a devpts for the
 * terminals a program opens, /dev/shm for the buffers a client shares.
 * Each mount point is made where it should be and judged before it
 * is mounted on: a link the volume planted there would take the
 * tmpfs wherever it pointed, and PID 1 places its mounts where it
 * chooses — the rule root_switch holds for /dev and /proc.  Returns
 * 0, or -1 with the reason said.
 */
static int
mount_one(const char *what, const char *where, const char *fs,
    unsigned long flags, const char *data, mode_t dirmode)
{
	struct stat	st;

	if (mkdir(where, dirmode) != 0 && errno != EEXIST) {
		say_err(where, errno);
		return (-1);
	}
	if (lstat(where, &st) != 0 || !S_ISDIR(st.st_mode)) {
		char	line[LOG_LINE_MAX];

		(void)snprintf(line, sizeof(line),
		    "not a directory, not mounted on: %s\n", where);
		guest_say(line);
		return (-1);
	}
	if (mount(what, where, fs, flags, data) != 0) {
		say_err(where, errno);
		return (-1);
	}
	return (0);
}

int
guest_sysfs(void)
{
	static int	done;

	if (!done && mount_one("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL, 0555) == 0)
		done = 1;
	return (done ? 0 : -1);
}

/*
 * The two on the volume are the userland's ground: without them there
 * is nothing to run a compositor on, so a refusal ends the guest.  The
 * two under /dev are on PID 1's own devtmpfs; a refusal there is said
 * and what needs them says its own piece.
 */
static int
runtime_mounts(void)
{
	if (mount_one("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=0755", 0755) != 0 ||
	    mount_one("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=1777", 01777) != 0)
		return (-1);
	(void)mount_one("devpts", "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
	    "mode=0620,ptmxmode=0666", 0755);
	(void)mount_one("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=1777", 01777);
	return (0);
}

/*
 * The shared directory, when the machine has one.  The host serves it
 * over virtio-fs under the tag "share"; the guest mounts it only when
 * the command line says the device is there, so a VM without a share
 * attempts nothing and a real mount failure of a share that should be
 * present is said, not mistaken for its absence.  nosuid,nodev like the
 * container's bind; a peer group owns the files, so it stays writable.
 */
static void
share_mount(const char *cmdline)
{
	if (!share_cmdline_present(cmdline))
		return;
	if (mount_one("share", "/share", "virtiofs", MS_NOSUID | MS_NODEV,
	    NULL, 0755) != 0)
		guest_say("share: the machine has one but /share did not "
		    "mount\n");
}

/*
 * A switch client's resolver, and a nat client's of a dom0 with the
 * lease or of byol: its gateway, the dns0 its ip= carries, where the
 * volume's /etc/resolv.conf names it -- a file bound over (the empty one
 * a fill makes among them), or one a link names made on /run
 * (resolv_bind) -- or the volume's own kept, said.  A client with no dns0
 * (a test's init's nat VM, no lease) keeps its volume's.
 * Never fatal: a guest with the volume's resolver still runs.
 */
static void
resolv_place(const char *cmdline)
{
	struct in_addr	in;
	char		why[96], line[128], a[INET_ADDRSTRLEN];
	uint32_t	dns;
	int		root;

	if ((dns = ip_dns0_cmdline(cmdline)) == 0)
		return;
	if ((root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1) {
		say_err("resolv: /", errno);
		return;
	}
	(void)resolv_bind(root, dns, why, sizeof(why));
	(void)close(root);
	in.s_addr = htonl(dns);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	(void)snprintf(line, sizeof(line), "resolv: %s: %s\n", a, why);
	guest_say(line);
}

/*
 * The user's places.  The runtime directory is ours to make, on the
 * tmpfs just mounted, and made through a descriptor on it so no name
 * on the volume is ever followed there.  The home is on the volume,
 * which is the userland's and not trusted: /home is opened without
 * following a link, the directory is made and judged by name relative
 * to it and never followed either, and a link or a file where the
 * home should be sends the user to /tmp, said.  Only a directory made
 * here is given to the user; one the volume already had keeps its
 * owner.
 */
static void
user_places(struct guest_user *u)
{
	struct stat	st, root;
	char		id[16];
	int		fd, ufd, made;

	(void)snprintf(u->rundir, sizeof(u->rundir), "/run/user/%u", u->uid);
	(void)snprintf(id, sizeof(id), "%u", u->uid);
	fd = open("/run", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || stat("/", &root) != 0 ||
	    st.st_dev == root.st_dev) {
		guest_say("runtime directory: /run is not our "
		    "tmpfs\n");
		if (fd >= 0)
			(void)close(fd);
	} else {
		/*
		 * Made and then opened, never reopened by name: the
		 * descriptor is what the id is made and given away
		 * under, so no name on the way is resolved twice.
		 */
		ufd = -1;
		if (mkdirat(fd, "user", 0755) != 0 && errno != EEXIST)
			say_err("runtime directory: /run/user", errno);
		else
			ufd = openat(fd, "user", O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW | O_CLOEXEC);
		(void)close(fd);
		if (ufd < 0)
			say_err("runtime directory: /run/user", errno);
		else {
			if ((mkdirat(ufd, id, 0700) != 0 && errno != EEXIST) ||
			    fchownat(ufd, id, (uid_t)u->uid, (gid_t)u->gid,
			    AT_SYMLINK_NOFOLLOW) != 0)
				say_err("runtime directory", errno);
			(void)close(ufd);
		}
	}

	(void)strlcpy(u->home, "/tmp", sizeof(u->home));
	fd = open("/home", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT && mkdir("/home", 0755) == 0)
		fd = open("/home", O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC);
	if (fd < 0) {
		say_err("no /home directory; home is /tmp", errno);
		return;
	}
	made = mkdirat(fd, u->name, 0700) == 0;
	if (!made && errno != EEXIST) {
		say_err("home not made; home is /tmp", errno);
		(void)close(fd);
		return;
	}
	if (fstatat(fd, u->name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
	    !S_ISDIR(st.st_mode)) {
		guest_say("the home on the volume is not a "
		    "directory; home is /tmp\n");
		(void)close(fd);
		return;
	}
	if (made && fchownat(fd, u->name, (uid_t)u->uid, (gid_t)u->gid,
	    AT_SYMLINK_NOFOLLOW) != 0)
		say_err("home not given to its user", errno);
	(void)close(fd);
	(void)snprintf(u->home, sizeof(u->home), "/home/%s", u->name);
}

/*
 * The GPU device's render node, the user's alone (guest_gpu.h): the
 * compositor and the browsers run as the user, and nothing of the
 * root's has run yet.  /dev/dri is on PID 1's own devtmpfs; with no
 * device there is none, and nothing to say.  With one, sysfs too,
 * where libdrm, wlroots and Mesa find the device's facts: the guest's
 * kernel's own, it shows nothing of dom0.  The session's alone: the
 * net VM never comes here, and has none.  A refusal is said, and the
 * compositor, finding no GPU, draws with pixman.
 */
static void
gpu_node(const struct guest_user *u)
{
	int	dri, sys;

	dri = open("/dev/dri", O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC);
	if (dri < 0) {
		if (errno != ENOENT)
			say_err("gpu: /dev/dri", errno);
		return;
	}
	sys = guest_sysfs() == 0 ? open("/sys/class/drm", O_RDONLY |
	    O_DIRECTORY | O_CLOEXEC) : -1;
	(void)ggpu_nodes(dri, sys, u->uid, u->gid);
	if (sys >= 0)
		(void)close(sys);
	(void)close(dri);
}

/*
 * The overlay PID 1 took before the switch, bound over the root's Mesa
 * (guest_mesa.h): after /run is mounted, as the overlay's directory goes
 * there, and before the root's first program, the D-Bus daemon the
 * compositor starts, runs.
 */
static void
mesa_bind(int mesa)
{
	int	root;

	root = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (root < 0) {
		say_err("mesa: /", errno);
		(void)close(mesa);
		return;
	}
	(void)gmesa_bind(mesa, root);
	(void)close(root);
}

/*
 * NVIDIA's stack (guest_nv.h), after the GPU's render node is the
 * user's and before the fork: the root's NVIDIA libraries and the
 * firmware the kernel driver's version, the compositor's libraries in
 * the root, then the driver's device files the user's, and the GPU's
 * primary node, which NVIDIA's EGL opens for a Wayland client
 * (ggpu_cards); with compute, uvm's two device files too, said.  gnv,
 * the archive's compositor, back when all of it holds; else closed,
 * said, and -1: the agent draws, with pixman.
 */
static int
nv_ready(int gnv, const struct guest_user *u, int compute)
{
	struct gnv_node	nodes[GNV_NODES_MAX];
	char		ver[GNV_VERSION_MAX], line[GNV_LINE];
	int		proc, root, dev, dri, sys, n = -1, ok = -1, uvm;

	proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	root = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	dev = open("/dev", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (proc >= 0 && root >= 0 && dev >= 0 &&
	    gnv_check(proc, root, ver, sizeof(ver)) == 0 &&
	    gnv_loads(gnv) == 0 &&
	    (n = gnv_devices(proc, nodes, GNV_NODES_MAX, compute)) > 0 &&
	    gnv_nodes(dev, nodes, n, (uid_t)u->uid, (gid_t)u->gid) == 0)
		ok = 0;
	if (ok == 0 && (dri = open("/dev/dri", O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) == -1)
		say_err("gpu: /dev/dri", errno);
	else if (ok == 0) {
		sys = open("/sys/class/drm", O_RDONLY | O_DIRECTORY |
		    O_CLOEXEC);
		if (ggpu_cards(dri, sys, u->uid, u->gid) == 0)
			guest_say("gpu: no primary node given: NVIDIA's EGL "
			    "finds no Wayland display\n");
		if (sys >= 0)
			(void)close(sys);
		(void)close(dri);
	}
	if (proc >= 0)
		(void)close(proc);
	if (root >= 0)
		(void)close(root);
	if (dev >= 0)
		(void)close(dev);
	if (ok != 0) {
		guest_say("gpu: no compositor on NVIDIA's stack: the agent, "
		    "with pixman\n");
		(void)close(gnv);
		return (-1);
	}
	(void)snprintf(line, sizeof(line), "gpu: NVIDIA's stack %s: %d "
	    "device files, the compositor the archive's\n", ver, n);
	guest_say(line);
	if (compute && (uvm = gnv_uvm_nodes(nodes, n)) > 0) {
		(void)snprintf(line, sizeof(line), "gpu: compute: uvm, %d "
		    "device files\n", uvm);
		guest_say(line);
	}
	return (gnv);
}

/* The root holds NVIDIA's libraries of the kernel driver's version. */
static int
nv_libs(void)
{
	char	ver[GNV_VERSION_MAX];
	int	proc, root, ok = 0;

	proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	root = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (proc >= 0 && root >= 0)
		ok = gnv_libs(proc, root, ver, sizeof(ver)) == 0;
	if (proc >= 0)
		(void)close(proc);
	if (root >= 0)
		(void)close(root);
	return (ok);
}

/*
 * No NVIDIA stack in the root: before the GPU's render node is the
 * user's, the root's NVK looked for, the compositor's libraries, then
 * the GPU moved to nouveau.  gnv, the archive's compositor, back when
 * all of it holds: Mesa in the root draws.  Else closed, said, and -1:
 * the agent draws, with pixman.
 */
static int
nouveau_ready(int gnv)
{
	int	root, sys, ok = -1;

	root = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	sys = guest_sysfs() == 0 ? open("/sys", O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC) : -1;
	if (root >= 0 && sys >= 0 && gnv_nvk(root) == 0 &&
	    gnv_loads(gnv) == 0 && gnv_nouveau(sys) == 0)
		ok = 0;
	if (root >= 0)
		(void)close(root);
	if (sys >= 0) {
		(void)close(sys);
	}
	if (ok != 0) {
		guest_say("gpu: no compositor on nouveau: the agent, with "
		    "pixman\n");
		(void)close(gnv);
		return (-1);
	}
	guest_say("gpu: nouveau, the compositor the archive's\n");
	return (gnv);
}

/*
 * The end: what is written is written, the root is left clean, then
 * the host's ACPI sleep, or its reset register.  A root that is the
 * disk cannot be unmounted by the process living on it, so it is
 * remounted read-only, which quiesces the filesystem and closes its
 * log: the next boot mounts it clean instead of recovering it.  On
 * the initramfs it is a no-op.
 */
static void __attribute__((__noreturn__))
guest_halt(int cmd)
{
	guest_qz_end();
	sync();
	if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_NODEV |
	    MS_NOSUID, NULL) != 0)
		say_err("root remount read-only failed", errno);
	(void)reboot(cmd);
	for (;;)
		pause();
}

/*
 * PID 1's own report, from proc, the honest maximum: nothing on the
 * host can look inside the guest, and a process can at least say what
 * it holds.  Every descriptor is listed — the console's three and the
 * compositor's log pipe are what it should be — and any mapping of
 * /dev/mem is named; the suites want the line that says exactly that.
 */
static void
init_report(void)
{
	char		 line[512], item[16], maps[512];
	DIR		*d;
	struct dirent	*e;
	FILE		*f;
	int		 fds[32], n = 0, i, j, t, mine, window = 0;

	d = opendir("/proc/self/fd");
	mine = d != NULL ? dirfd(d) : -1;
	if (d != NULL) {
		while ((e = readdir(d)) != NULL) {
			if (e->d_name[0] < '0' || e->d_name[0] > '9')
				continue;
			t = (int)strtoul(e->d_name, NULL, 10);
			if (t == mine)
				continue;
			if (n < (int)(sizeof(fds) / sizeof(fds[0])))
				fds[n++] = t;
		}
		(void)closedir(d);
	}
	for (i = 1; i < n; i++) {
		for (j = i; j > 0 && fds[j - 1] > fds[j]; j--) {
			t = fds[j];
			fds[j] = fds[j - 1];
			fds[j - 1] = t;
		}
	}
	f = fopen("/proc/self/maps", "r");
	if (f != NULL) {
		while (fgets(maps, sizeof(maps), f) != NULL)
			if (strstr(maps, "/dev/mem") != NULL)
				window = 1;
		(void)fclose(f);
	}
	(void)strlcpy(line, "init holds fds", sizeof(line));
	for (i = 0; i < n; i++) {
		(void)snprintf(item, sizeof(item), " %d", fds[i]);
		(void)strlcat(line, item, sizeof(line));
	}
	if (strlcat(line, window ? " and a window\n" : " and no window\n",
	    sizeof(line)) >= sizeof(line))
		(void)strlcpy(line, "init holds more fds than fit "
		    "on a line\n", sizeof(line));
	guest_say(line);
}

/*
 * The one thing about the compositor's descriptors that is worth
 * saying, from the kernel's record and not the compositor's word:
 * whether it still holds /dev/mem.  It opens that as root to map the
 * window and must close it immediately — the mapping is what it
 * needs, and a live descriptor to physical memory in the process
 * that also parses the userland's Wayland traffic is the one leak
 * that would matter.  Everything else it holds is its own: an
 * epoll, its signalfds, its socket, the fonts and keymaps it reads
 * off the volume, and how many there are depends only on when this
 * sample lands.
 */
static void
holdings_report(pid_t child)
{
	char		 path[64], link[128], out[96];
	struct dirent	*e;
	DIR		*d;
	ssize_t		 n;
	int		 dfd, mem = 0;

	(void)snprintf(path, sizeof(path), "/proc/%d/fd", (int)child);
	d = opendir(path);
	if (d == NULL) {
		say_err("compositor holdings unreadable", errno);
		return;
	}
	dfd = dirfd(d);
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		n = readlinkat(dfd, e->d_name, link, sizeof(link) - 1);
		if (n < 0)
			continue;
		link[n] = '\0';
		if (strcmp(link, "/dev/mem") == 0)
			mem = 1;
	}
	(void)closedir(d);
	(void)snprintf(out, sizeof(out), "compositor holds %s\n",
	    mem ? "/dev/mem" : "no /dev/mem");
	guest_say(out);
}

/*
 * The child's identity, from the kernel: /proc/<pid>/status, not the
 * child's own word — which is the point, so it reads everything the
 * drop was supposed to do, not only the uid.  The groups it says it
 * cleared and the capabilities setuid was supposed to take are read
 * back here; a compositor holding either is not the unprivileged
 * thing this guest promised, whatever its uid says.
 *
 * Returns 1 once the whole drop is seen — the line is said — or once
 * the child turned out to be someone else, which ends it; 0 while the
 * drop is not yet whole: still root, caught mid-drop, or no status to
 * read.
 */
static int
identity_report(pid_t child, const struct guest_user *u)
{
	FILE		*f;
	char		path[64], line[256], out[288], groups[128];
	unsigned long long capeff = 1, capprm = 1, capinh = 1, capbnd = 1;
	unsigned	uid[4], gid[4];
	int		got_uid = 0, got_gid = 0, nnp = -1;

	groups[0] = '\0';
	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)child);
	f = fopen(path, "r");
	if (f == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "Uid:\t%u\t%u\t%u\t%u", &uid[0], &uid[1],
		    &uid[2], &uid[3]) == 4)
			got_uid = 1;
		else if (sscanf(line, "Gid:\t%u\t%u\t%u\t%u", &gid[0], &gid[1],
		    &gid[2], &gid[3]) == 4)
			got_gid = 1;
		else if (strncmp(line, "Groups:", 7) == 0) {
			(void)strlcpy(groups, line + 7, sizeof(groups));
			groups[strcspn(groups, "\n")] = '\0';
		} else if (sscanf(line, "CapEff:\t%llx", &capeff) == 1)
			;
		else if (sscanf(line, "CapPrm:\t%llx", &capprm) == 1)
			;
		else if (sscanf(line, "CapInh:\t%llx", &capinh) == 1)
			;
		else if (sscanf(line, "CapBnd:\t%llx", &capbnd) == 1)
			;
		else
			(void)sscanf(line, "NoNewPrivs:\t%d", &nnp);
	}
	(void)fclose(f);
	if (!got_uid || !got_gid)
		return (0);
	/*
	 * Still settling: root before the drop, and the drop's own steps
	 * are not atomic — the uid changes, then the groups, then no new
	 * privileges — so a sample caught mid-drop is not a verdict.  Wait
	 * for all of it: every id the session's and no-new-privileges set.
	 * The whole thing is bounded by the caller's deadline, which ends
	 * a compositor that never gets there.
	 */
	if (uid[0] == 0 && uid[1] == 0 && uid[2] == 0 && uid[3] == 0)
		return (0);
	/*
	 * The drop clears every supplementary group -- except the shared
	 * group the guest keeps when the machine has a share, so the setgid
	 * /share directory is writable.  With a share, the one allowed group
	 * is share_gid; without one, none.  Any other group, or any leftover
	 * capability, is a botched drop.
	 */
	if (!groups_field_ok(groups, u->share_gid) || capeff != 0 ||
	    capprm != 0 || capinh != 0 || capbnd != 0) {
		(void)snprintf(out, sizeof(out), "compositor keeps "
		    "groups '%s' caps %llx/%llx/%llx/%llx: ended\n",
		    groups, capeff, capprm, capinh, capbnd);
		guest_say(out);
		(void)kill(child, SIGKILL);
		return (1);
	}
	if (uid[0] != u->uid || uid[1] != u->uid || uid[2] != u->uid ||
	    uid[3] != u->uid || gid[0] != u->gid || gid[1] != u->gid ||
	    gid[2] != u->gid || gid[3] != u->gid || nnp != 1) {
		/* A uid that is neither root nor the session's is a real
		 * wrong, not a mid-drop sample: end it.  Otherwise wait. */
		if ((uid[0] != 0 && uid[0] != u->uid) ||
		    (gid[0] != 0 && gid[0] != u->gid)) {
			(void)snprintf(out, sizeof(out), "compositor "
			    "is uid %u gid %u, not %s's %u: ended\n", uid[0],
			    gid[0], u->name, u->uid);
			guest_say(out);
			(void)kill(child, SIGKILL);
			return (1);
		}
		return (0);
	}
	/* The tag already says whose guest this is. */
	(void)snprintf(out, sizeof(out),
	    "compositor uid %u gid %u nnp 1 bnd 0\n", u->uid, u->gid);
	guest_say(out);
	holdings_report(child);
	return (1);
}

/*
 * One relayed line, under the prefix, within the budget.  Prefix,
 * line and newline go out as one write: the kernel prints to this
 * same console, and three writes let a printk land between the
 * prefix and the words it vouches for.  A carriage return would do
 * the same to a terminal by hand, so the line is copied with those
 * dropped.  The VMM's serial filter drops them too; this is the
 * second of the two, on the side that knows the prefix is what a
 * carriage return would overwrite.
 *
 * The budget is spent when the next line would not fit, not when it
 * would overflow: at equality the notice itself must still fit, or
 * the relay goes silent with nothing said about why.
 */
#define LOG_LINE_COST(len)	((len) + log_prefix_len + 1)

static void
relay_line(const char *line, size_t len, unsigned long *budget)
{
	char	out[LOG_PREFIX_MAX + LOG_LINE_MAX];
	size_t	i, n;

	if (*budget == 0)
		return;
	if (LOG_LINE_COST(len) >= *budget) {
		*budget = 0;
		(void)snprintf(out, sizeof(out), "%.*slog budget spent; the "
		    "rest is dropped\n", (int)log_prefix_len, log_prefix);
		guest_say(out);
		return;
	}
	*budget -= LOG_LINE_COST(len);
	memcpy(out, log_prefix, log_prefix_len);
	n = log_prefix_len;
	for (i = 0; i < len && n < sizeof(out) - 1; i++)
		out[n++] = line[i] == '\r' ? ' ' : line[i];
	out[n++] = '\n';
	(void)write(STDOUT_FILENO, out, n);
}

static void
relay_lines(char *buf, size_t *have, unsigned long *budget)
{
	char	*nl, *p;
	size_t	 len;

	p = buf;
	while ((nl = memchr(p, '\n', *have - (size_t)(p - buf))) != NULL) {
		relay_line(p, (size_t)(nl - p), budget);
		p = nl + 1;
	}
	len = *have - (size_t)(p - buf);
	if (len == LOG_LINE_MAX) {
		/* A line longer than the buffer: relayed as it stands. */
		relay_line(p, len, budget);
		len = 0;
	}
	memmove(buf, p, len);
	*have = len;
}

/*
 * The root disk's kernel counters for the session's first two minutes,
 * every DISK_SAY_MS: a cold start's reads, for the log.  Sectors read
 * are the third field, its ms the fourth.
 */
static void
disk_say(uint64_t born, uint64_t *last)
{
	char	buf[160], line[200];
	ssize_t	n;
	uint64_t	t = session_now_ms();
	int	fd;

	if (t - born > DISK_SAY_END_MS || t - *last < DISK_SAY_MS)
		return;
	*last = t;
	if ((fd = open("/sys/block/vda/stat", O_RDONLY | O_CLOEXEC)) < 0)
		return;
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return;
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	(void)snprintf(line, sizeof(line), "disk: at %ld ms: %s\n", t - born,
	    buf);
	guest_say(line);
}

/*
 * What is left of the guest once its compositor is gone: everything
 * else swept, the root left clean, and the end the compositor's
 * status asks for — exit 0 is the power-off, anything else a reboot,
 * which the VMM tells apart.
 */
static void __attribute__((__noreturn__))
guest_end(int status)
{
	struct stop_res	res;
	char		line[96];
	pid_t		all = STOP_ALL;

	/*
	 * The drain is bounded like every other wait in this file.  A
	 * task in uninterruptible sleep does not leave on SIGKILL
	 * until its I/O returns, and the device it is waiting on may
	 * be one the VMM has already wedged — so an unbounded drain
	 * here is PID 1 never reaching the sync and the read-only
	 * remount below, and the next boot handing a dirty log to the
	 * in-kernel filesystem as root.  A task that will not die is
	 * still not dead when the deadline passes; the difference is
	 * that the volume is clean.
	 */
	stop_order(&all, 1, &sweep_plan, NULL, stop_reap_wait, NULL, &res);
	if (res.killed != 0)
		guest_say("sweep: killed what SIGHUP and SIGTERM left\n");

	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		guest_halt(RB_POWER_OFF);
	if (WIFEXITED(status))
		(void)snprintf(line, sizeof(line),
		    "compositor ended: status %d\n",
		    WEXITSTATUS(status));
	else if (WIFSIGNALED(status))
		(void)snprintf(line, sizeof(line),
		    "compositor ended: signal %d\n",
		    WTERMSIG(status));
	else
		(void)strlcpy(line, "compositor ended: unreaped\n",
		    sizeof(line));
	guest_say(line);
	guest_halt(RB_AUTOBOOT);
}

/*
 * Root PID 1, after the fork: the console is its alone.  It relays the
 * compositor's lines under the prefix, says the child's identity once
 * the kernel shows the drop — or ends a child that has not dropped in
 * time, or dropped to someone else — waits for the pipe to close and
 * the child to be gone, sweeps what it left (a program still writing
 * would refuse the read-only remount), and ends the guest.  Exit 0 is
 * the guest's power-off, the way SHUTDOWN always ended it; anything
 * else is a reboot, exit 4 at the VMM: a userland that died is not a
 * guest that chose to end, and the serial carries the status.
 */
static void __attribute__((__noreturn__))
guest_serve(pid_t child, int logfd, const struct guest_user *u, int probe)
{
	struct pollfd	pfd;
	static char	buf[LOG_LINE_MAX];
	unsigned long	budget = LOG_BUDGET;
	size_t		have = 0;
	ssize_t		r;
	uint64_t	born, disk_last = 0;
	pid_t		p;
	int		status = -1, st, seen = 0, eof = 0, reaped = 0;
	int		maps_said = 0, proc, root;

	init_report();
	(void)fcntl(logfd, F_SETFL, O_NONBLOCK);
	born = session_now_ms();
	while (!eof) {
		disk_say(born, &disk_last);
		/*
		 * Once, when it draws: what a warm of its libraries would
		 * read; and the compute proof, when this is a compute session.
		 */
		if (!maps_said && session_now_ms() - born > MAPS_SAY_MS) {
			maps_said = 1;
			proc = open("/proc", O_RDONLY | O_DIRECTORY |
			    O_CLOEXEC);
			root = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
			if (proc >= 0 && root >= 0)
				(void)gnv_maps(proc, root, child);
			if (proc >= 0)
				(void)close(proc);
			if (root >= 0)
				(void)close(root);
			if (probe >= 0) {
				probe_run(probe, u);
				probe = -1;
			}
		}
		if (!seen) {
			seen = identity_report(child, u);
			if (!seen && session_now_ms() - born > DROP_TIMEOUT_MS) {
				guest_say("compositor did not drop "
				    "its privileges in time: ended\n");
				(void)kill(child, SIGKILL);
				seen = 1;
			}
		}
		pfd.fd = logfd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, TICK_MS) <= 0) {
			/*
			 * The pipe closing is the usual end, but it is
			 * the child's death that matters: anything it
			 * left holding fd 1 or 2 would keep this loop
			 * running over a compositor that is already
			 * gone, and no deadline stands behind it.
			 */
			if (!reaped && waitpid(child, &st, WNOHANG) == child) {
				status = st;
				reaped = 1;
				eof = 1;
			}
			continue;
		}
		r = read(logfd, buf + have, sizeof(buf) - have);
		if (r > 0) {
			have += (size_t)r;
			relay_lines(buf, &have, &budget);
		} else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
			eof = 1;
		}
	}
	if (have > 0)
		relay_line(buf, have, &budget);
	(void)close(logfd);

	for (; !reaped; ) {
		p = waitpid(child, &st, 0);
		if (p == child) {
			status = st;
			break;
		}
		if (p < 0 && errno == ECHILD)
			break;
	}

	guest_end(status);
}

/*
 * The child, between the fork and the exec: its output on the pipe
 * PID 1 relays, nothing on its stdin, and this same program run
 * again as the compositor with the environment the host's launcher
 * would have given a daemon — the one place the guest's environment
 * is made, at an exec, as child_exec makes a daemon's.  /proc/self/exe
 * is the agent's own inode, which the deleted initramfs no longer
 * names and which is exec'd all the same.  On NVIDIA's stack (gnv, not
 * -1) the compositor is the archive's glibc build instead, by its
 * descriptor; its ld.so and libraries are the root's.  Should that exec
 * fail, the agent all the same, said.
 */
static void __attribute__((__noreturn__))
child_exec(const struct guest_user *u, int logfd, int gnv)
{
	char		 path[sizeof("PATH=") + sizeof(GUEST_PATH)];
	char		 rundir[sizeof("XDG_RUNTIME_DIR=") + sizeof(u->rundir)];
	char		 home[sizeof("HOME=") + sizeof(u->home)];
	char		 user[sizeof("USER=") + sizeof(u->name)];
	char		 shell[sizeof("SHELL=") + sizeof(GUEST_SHELL)];
	char		 lang[sizeof("LANG=") + CONF_LOCALE_MAX];
	char		 locale[CONF_LOCALE_MAX + 1];
	char		 argv0[] = GUEST_ARGV0, option[] = GUEST_OPTION;
	char *const	 argv[] = { argv0, option, NULL };
	/*
	 * Sized by its own initializer, with one spare slot for the
	 * optional LANG: a hand-counted bound and a hand-incremented
	 * index would let the next variable anyone adds run off the end
	 * of a stack array, as root, one syscall from execve, with
	 * nothing to warn about it.
	 */
	char		*envp[] = { path, rundir, home, user, shell,
			     NULL, NULL };
	int		 nullfd;

	(void)snprintf(path, sizeof(path), "PATH=%s", GUEST_PATH);
	(void)snprintf(rundir, sizeof(rundir), "XDG_RUNTIME_DIR=%s",
	    u->rundir);
	(void)snprintf(home, sizeof(home), "HOME=%s", u->home);
	(void)snprintf(user, sizeof(user), "USER=%s", u->name);
	(void)snprintf(shell, sizeof(shell), "SHELL=%s", GUEST_SHELL);
	/*
	 * The locale the volume asks for.  A VM takes no session_env —
	 * that key reaches a session's daemon, and a VM's daemon is the
	 * VMM on the host's side — so what a guest's programs run with
	 * comes from the guest: the volume tool writes locale.conf when
	 * it makes the disk, and this reads it.
	 *
	 * Through the reader that already knows this file's shape and
	 * this disk's manners: os-release and locale.conf are one
	 * format, and conf_value opens without waiting on a fifo, takes
	 * only a regular file, splits on newlines rather than on a
	 * buffer's end, and refuses a value it cannot hold instead of
	 * cutting one down.  This runs as root, before the drop, on a
	 * file the session's own userland wrote.
	 */
	lang[0] = '\0';
	if (conf_value("/etc/locale.conf", "LANG=", locale,
	    sizeof(locale)) == 0)
		(void)snprintf(lang, sizeof(lang), "LANG=%s", locale);

	if (lang[0] != '\0')
		envp[sizeof(envp) / sizeof(envp[0]) - 2] = lang;

	nullfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (nullfd < 0 || dup2(nullfd, STDIN_FILENO) != STDIN_FILENO ||
	    dup2(logfd, STDOUT_FILENO) != STDOUT_FILENO ||
	    dup2(logfd, STDERR_FILENO) != STDERR_FILENO) {
		/* Still on the console here: fd 1 is PID 1's. */
		say_err("compositor stdio", errno);
		_exit(1);
	}
	(void)close(nullfd);
	(void)close(logfd);
	if (gnv >= 0) {
		(void)fexecve(gnv, argv, envp);
		say_err("compositor exec on NVIDIA's stack; the agent instead",
		    errno);
	}
	(void)execve("/proc/self/exe", argv, envp);
	/* Down the pipe now, and PID 1 relays it. */
	say_err("compositor exec", errno);
	_exit(1);
}

/*
 * Raise the file-descriptor and process ceilings the way an init system
 * would.  A normal Linux userland has systemd/PAM lift RLIMIT_NOFILE off
 * the kernel's stingy 1024 soft / 4096 hard default and RLIMIT_NPROC off
 * its small init default; here the compositor IS PID 1, so nothing does,
 * and every descendant -- a browser and its one-process-per-tab
 * renderers -- inherits those floors.  A browser holds tens of thousands
 * of descriptors across many tabs and forks a process per tab; at 4096
 * fds it dies with EMFILE and at the NPROC cap its renderers fail to
 * fork, both only under load and both invisible to the sandbox.  Raise
 * them here, as root PID 1 before the fork, so the compositor and every
 * child inherit the headroom; the later uid drop keeps the pair, since
 * rlimits survive setuid.  NOFILE's hard limit may not exceed the
 * kernel's fs.nr_open, so clamp to it.  Non-fatal: a guest that could
 * not raise a limit still runs, just closer to the floor.
 */
/* What an init would grant: a browser's many-tab fd fan-out, and room
 * for its process-per-tab, both far above PID 1's inherited floor. */
#define GUEST_NOFILE_MAX	1048576UL	/* clamped to fs.nr_open */
#define GUEST_NPROC_MAX		65536

static void
guest_raise_limits(void)
{
	struct rlimit	rl;
	FILE		*f;
	unsigned long	want = GUEST_NOFILE_MAX, nr_open;

	f = fopen("/proc/sys/fs/nr_open", "re");
	if (f != NULL) {
		if (fscanf(f, "%lu", &nr_open) == 1 && nr_open < want)
			want = nr_open;
		(void)fclose(f);
	}
	rl.rlim_cur = want;
	rl.rlim_max = want;
	if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
		say_err("setrlimit NOFILE", errno);

	rl.rlim_cur = GUEST_NPROC_MAX;
	rl.rlim_max = GUEST_NPROC_MAX;
	if (setrlimit(RLIMIT_NPROC, &rl) != 0)
		say_err("setrlimit NPROC", errno);
}

/*
 * Write a short string to a /proc/sys knob; missing knob is ignored.
 */
static void
guest_sysctl(const char *path, const char *val)
{
	int	fd;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	(void)write(fd, val, strlen(val));
	(void)close(fd);
}

/*
 * Kernel trace knobs for diagnosing a guest program that dies where a
 * container one does not.  Seccomp audit logging turns a
 * -DSECCOMP_APP_DEBUG_LOG build's allowed-but-recorded syscalls into an
 * audit trail on the console (the guest kernel has CONFIG_AUDIT);
 * harmless strict, where SECCOMP_RET_ERRNO does not log.  Fatal-signal
 * printing makes a process that dies by an uncaught signal name its
 * faulting address and mapping on the console -- how a SIGBUS from a
 * short mmap or a full tmpfs is told from a plain crash.  Both are
 * near-silent in normal use and need /proc.
 */
static void
guest_debug_knobs(void)
{
	guest_sysctl("/proc/sys/kernel/seccomp/actions_logged", "log\n");
	guest_sysctl("/proc/sys/kernel/print-fatal-signals", "1\n");
}

/*
 * The trunk's agent, the child PID 1 forks (guest_net_trunk): the wire
 * opened and its connection set up while it is still root, then the
 * cage (net_agent_cage: no capability, a filter of read, write, writev,
 * ppoll and exit), then the bus, as the server, and the compositor's port
 * plan, one message at a time (net_agent.c), each port asked of PID 1 on
 * pid1 -- a VLAN on lower, the trunk's device, made by PID 1, which the
 * agent names in its log alone.  Its log is guest_say, which
 * decided to tag each line when PID 1 said "hello", before this fork --
 * it would ask getpid, which the cage does not let through, only on a
 * first call.  The time socket, shut for writing, carries swm-ntp's
 * records, each relayed as NET_TIME (net_agent_time).  The uplink
 * socket, ufd, the uplink's lease and, with a card, the supplicant's
 * scans and link up (net_agent_rec), the dom0's choice down.  Any end is
 * its exit, and PID 1 powers off on it.
 */
static void __attribute__((__noreturn__))
guest_net_agent(const char *lower, int pid1, int tfd, int ufd, int card)
{
	struct net_agent	a;
	struct bus_conn		bus;
	struct bus_msg		in, reply;
	struct pollfd		pfd[3];
	static struct net_agent_rec	ur;
	uint8_t			buf[sizeof(struct bus_net_time) + 1];
	ssize_t			n;
	int			fd, rc;

	if ((fd = open_wire()) < 0) {
		wire_report();
		_exit(1);
	}
	bus_port_wait(fd, VPORT_TRIES, TICK_MS);
	/* Judged by fstat, which the cage does not let through. */
	bus_conn_init(&bus, fd, BUS_ROLE_SESSION);
	if (shutdown(tfd, SHUT_WR) != 0) {
		say_err("net: the time socket", errno);
		_exit(1);
	}
	if (net_agent_cage() != 0) {
		say_err("net: the agent's cage", errno);
		_exit(1);
	}
	if (bus_conn_handshake_server(&bus) != 0) {
		guest_say("net: no bus handshake\n");
		_exit(1);
	}
	memset(&a, 0, sizeof(a));
	a.lower = lower;
	a.peer_minor = bus.peer_minor;
	a.say = guest_say;
	a.pid1 = pid1;
	a.uplink = ufd;
	a.card = card;
	guest_say("net: the agent is on the bus\n");
	pfd[0].fd = fd;
	pfd[1].fd = tfd;
	pfd[2].fd = ufd;
	pfd[0].events = pfd[1].events = pfd[2].events = POLLIN;
	for (;;) {
		if (ppoll(pfd, 3, NULL, NULL) < 0) {
			if (errno == EINTR)
				continue;
			_exit(1);
		}
		if (pfd[1].revents & (POLLHUP | POLLERR | POLLNVAL))
			_exit(1);	/* PID 1's end, gone */
		if (pfd[1].revents != 0) {
			n = read(tfd, buf, sizeof(buf));
			if ((rc = net_agent_time(&a, buf, n, &reply)) < 0)
				_exit(1);
			if (rc == 1 && bus_conn_send(&bus, &reply) != 0)
				_exit(1);
		}
		if (pfd[2].revents & (POLLHUP | POLLERR | POLLNVAL))
			_exit(1);
		if (pfd[2].revents != 0) {
			n = read(ufd, &ur, sizeof(ur));
			if ((rc = net_agent_rec(&a, &ur, n, &reply)) < 0)
				_exit(1);
			if (rc == 1 && bus_conn_send(&bus, &reply) != 0)
				_exit(1);
		}
		if (pfd[0].revents == 0)
			continue;
		/* The vport gives no EOF: the VMM halts on a hang-up. */
		if (bus_conn_recv(&bus, &in) != 0)
			_exit(1);
		rc = net_agent_msg(&a, &in, &reply);
		/* A JOIN holds the key: gone once it is down. */
		if (in.hdr.type == BUS_MSG_NET_WIFI_JOIN)
			explicit_bzero(&in, sizeof(in));
		if (rc < 0)
			_exit(1);
		if (rc == 1 && bus_conn_send(&bus, &reply) != 0)
			_exit(1);
	}
}

/*
 * Whether each network function a driver took has its netdev: ath10k
 * makes its own from a work queue after its firmware loads, past the
 * probe, so net_agent_links could look before it is there.  With sysfs
 * mounted (net_sys).  1 all there, or 0 one not yet.
 */
static int
nics_named(void)
{
	char		 dir[64 + sizeof(((struct dirent *)0)->d_name)];
	char		 cls[16];
	struct dirent	*d;
	DIR		*dp;
	int		 rv = 1;

	if ((dp = opendir("/sys/bus/pci/devices")) != NULL) {
		while (rv == 1 && (d = readdir(dp)) != NULL) {
			if (d->d_name[0] == '.')
				continue;
			(void)snprintf(dir, sizeof(dir), "/sys/bus/pci/devices/"
			    "%s", d->d_name);
			if (sys_line(dir, "class", cls, sizeof(cls)) != 0 ||
			    strncmp(cls, "0x02", 4) != 0)
				continue;
			(void)snprintf(dir, sizeof(dir), "/sys/bus/pci/devices/"
			    "%s/driver", d->d_name);
			if (access(dir, F_OK) != 0)
				continue;	/* no driver: no netdev coming */
			(void)snprintf(dir, sizeof(dir), "/sys/bus/pci/devices/"
			    "%s/net", d->d_name);
			if (access(dir, F_OK) != 0)
				rv = 0;
		}
		(void)closedir(dp);
	}
	return (rv);
}

/* How long the net VM waits on a NIC's netdev (nics_named). */
#define GUEST_NIC_WAIT_MS	15000

/*
 * Between two DHCP engines on the uplink, a pause: an engine looks for a
 * server for as long as it runs, so one ends only on a fault (its NIC
 * gone, a lease refused), and this keeps a fault from spinning.
 */
#define GUEST_DHCP_RETRY_MS	5000

/* How often PID 1 reads the uplink's carrier. */
#define GUEST_UPLINK_TICK_MS	1000

/*
 * A DEL's conntrack flushed (net_nat_ct_flush), said before the agent
 * is answered: its "down" line comes after this one.  0 or -1.
 */
static int
flush_said(uint32_t tag)
{
	char	line[64];

	if (net_nat_ct_flush(tag) != 0)
		return (-1);
	(void)snprintf(line, sizeof(line), "net: tag %u: its conntrack "
	    "flushed\n", tag);
	guest_say(line);
	return (0);
}

/* A port's reach, before it comes up (net_nat_reach), said. */
static int
reach_said(uint32_t tag, uint32_t reach)
{
	char	line[64];

	if (net_nat_reach(tag, reach, 0) != 0)
		return (-1);
	(void)snprintf(line, sizeof(line), "net: tag %u: reaches %s\n", tag,
	    session_reach_name((int)reach));
	guest_say(line);
	return (0);
}

/*
 * A port asked by the agent (net_agent_port_serve), on s and trunk,
 * PID 1's: an ADD's reach set (reach_said) when routed, the router's
 * sets there (net_router: an uplink), and the port up, a DEL down
 * and its conntrack flushed (flush_said).  0, or -1: a bad record, a
 * reach not set, a port not up or down, a failed flush or an answer
 * that did not go, and the net VM stops.
 */
static int
port_serve(int fd, int s, const char *trunk, int routed)
{
	uint32_t	op, tag;

	if (net_agent_port_serve(fd, s, trunk, flush_said, routed ?
	    reach_said : NULL, &op, &tag) >= 0)
		return (0);
	say_err("net: a port the agent asked", errno);
	return (-1);
}

/* Where the clients' resolver's rules go (net_nat_dns): the router's. */
struct dns_rules {
	char		 ports[IFNAMSIZ + 1];
	const char	*uplink;
};

static int
dns_apply(uint32_t a, void *arg)
{
	const struct dns_rules	*r = arg;

	return (net_nat_dns(r->ports, r->uplink, a));
}

/*
 * The clients' resolver, brought to what is wanted now (net_dns_want):
 * net_dns, conf, else the lease's.  A change is said; a rule that does
 * not commit is -1: the net VM stops.  0 otherwise.
 */
static int
dns_tick(const struct dns_rules *rules, uint32_t conf,
    const struct net_dhcp *nd, uint32_t *in_force)
{
	struct in_addr	in;
	uint32_t	want, refused;
	char		line[96], a[INET_ADDRSTRLEN];
	int		r;

	want = net_dns_want(conf, nd, &refused);
	if ((r = net_dns_serve(want, in_force, dns_apply,
	    (void *)rules)) == -1) {
		say_err("net: dns: the rules", errno);
		return (-1);
	}
	if (r == 0)
		return (0);
	in.s_addr = htonl(want != 0 ? want : refused);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	if (want != 0)
		(void)snprintf(line, sizeof(line), "net: dns: clients to %s "
		    "(%s)\n", a, conf != 0 ? "net_dns" : "the lease");
	else if (refused != 0)
		(void)snprintf(line, sizeof(line), "net: dns: none (%s "
		    "refused)\n", a);
	else
		(void)strlcpy(line, "net: dns: none\n", sizeof(line));
	guest_say(line);
	return (0);
}

/*
 * The net VM's time: swm-ntp -- OpenBSD's ntpd, bin/swm-ntp -- on the
 * operator's servers (net_ntp, swm_ntp=), else the lease's
 * (net_ntp_want), started again GUEST_NTP_RETRY_MS after it ends, and
 * stopped when the list changes.  Its records go to the agent on the
 * time socket, whose other end is PID 1's, tfd, for the net VM's
 * life.
 */
_Static_assert(NET_NTP_MAX == NET_DHCP_NTP_MAX,
    "swm_ntp= carries as many servers as a lease");
#define GUEST_NTP_RETRY_MS	5000
#define GUEST_NTP_PROG		"/swm-ntp"

struct ntp_run {
	int		tfd;		/* the time socket, PID 1's end */
	pid_t		pid;		/* swm-ntp; -1: none */
	int		started;	/* one ran this boot: no step now */
	uint64_t	stopping;	/* SIGTERM'd then, not reaped; 0 */
	int		n;		/* its servers, host order */
	uint32_t	srv[NET_DHCP_NTP_MAX];
	uint64_t	next;		/* no start before */
	int		said;		/* which "none" said: 1 no servers,
					 * 2 all refused; 0 neither */
	int		nconf;		/* net_ntp's servers; 0 none */
	uint32_t	conf[NET_DHCP_NTP_MAX];
	char		on[IFNAMSIZ];	/* the uplink its rules name */
	int		logfd;		/* its stdout and stderr; -1 */
	char		log[LOG_LINE_MAX];
	size_t		have;		/* bytes of log held */
	unsigned long	budget;		/* its log, the net VM's life */
};

/*
 * The KVM clock's PTP device named for swm-ntp, as udev names it:
 * SWM_NTP_PTP, a link to the ptpN whose clock_name is ptp_kvm's.  The
 * NICs the net VM is given register clocks of their own (e1000e, igb,
 * igc), before or after it, so no N names it.  With sysfs mounted
 * (net_sys).  0, or -1 said.
 */
static int
ptp_link(void)
{
	char		 dir[64 + sizeof(((struct dirent *)0)->d_name)];
	char		 name[64];
	struct dirent	*d;
	DIR		*dp;
	int		 rv = -1;

	if ((dp = opendir("/sys/class/ptp")) != NULL) {
		while (rv == -1 && (d = readdir(dp)) != NULL) {
			if (strncmp(d->d_name, "ptp", 3) != 0)
				continue;
			(void)snprintf(dir, sizeof(dir), "/sys/class/ptp/%s",
			    d->d_name);
			if (sys_line(dir, "clock_name", name,
			    sizeof(name)) != 0 ||
			    strcmp(name, SWM_NTP_PTP_NAME) != 0)
				continue;
			if (symlink(d->d_name, SWM_NTP_PTP) != 0)
				say_err(SWM_NTP_PTP, errno);
			else
				rv = 0;
		}
		(void)closedir(dp);
	}
	if (rv == -1)
		guest_say("net: no KVM PTP clock: no time records for dom0\n");
	return (rv);
}

/*
 * The NICs the net VM was given, each a row of F5's network top
 * (stats_say): read from sysfs while net_sys has it; the radio's, in
 * its own namespace, net_radio, -1 none.
 */
static struct net_nic	net_nic[BUS_NET_STATS_NICS];
static int		net_nnic, net_radio = -1;

/*
 * The place of the NIC a lease is on (net_nic's at), BUS_MSG_NET_UPLINK's:
 * the link ifname's, or the radio's when wifi (its ipvlan on the card);
 * 0 not known.
 */
static uint8_t
nic_at(const char *ifname, int wifi)
{
	int	i;

	if (wifi)
		return (net_radio >= 0 ? (uint8_t)net_nic[net_radio].at : 0);
	for (i = 0; i < net_nnic; i++)
		if (strcmp(net_nic[i].name, ifname) == 0)
			return ((uint8_t)net_nic[i].at);
	return (0);
}

/*
 * What the net VM reads of sysfs, mounted for the reads alone (it keeps
 * none): each NIC's netdev waited on, GUEST_NIC_WAIT_MS at most (a card
 * whose driver holds it with no firmware costs that); then the KVM
 * clock, named once every NIC has made its own; and the NICs.
 */
static void
net_sys(void)
{
	int	i;

	if (mount_one("sysfs", "/sys", "sysfs", MS_RDONLY | MS_NOSUID |
	    MS_NODEV | MS_NOEXEC, NULL, 0555) != 0) {
		guest_say("net: no sysfs: no NIC wait, no KVM PTP clock\n");
		return;
	}
	for (i = 0; !nics_named() && i < GUEST_NIC_WAIT_MS / 100; i++)
		(void)usleep(100000);
	if (!nics_named())
		guest_say("net: a NIC has no netdev after 15 s: without it\n");
	(void)ptp_link();
	net_nnic = net_agent_nics("/sys", net_nic, BUS_NET_STATS_NICS);
	(void)umount("/sys");
}

/*
 * swm-ntp, forked and exec'd: stdin /dev/null; stdout and stderr a pipe
 * PID 1 relays under a budget (ntp_log), as it does a compositor's, so a
 * process that parses the network does not spend the console; the time
 * socket on SWM_NTP_TIME_FD, and no other descriptor -- each moved past
 * 10 close-on-exec first, which no dup2 onto its own number can undo;
 * SWM_NTP_CAPS alone, no_new_privs; its chroot, SWM_NTP_EMPTY, made.
 * Its first start of the boot steps the net VM when far off; any later
 * one is marked SWM_NTP_NOSTEP.  In the child, nothing returns.
 */
static void
ntp_start(struct ntp_run *r, const uint32_t *srv, int n)
{
	char		 list[NET_DHCP_NTP_MAX * (INET_ADDRSTRLEN + 1)];
	char		*argv[] = { (char *)"swm-ntp", (char *)"-d",
			    (char *)"-f", list, NULL };
	/*
	 * TZ, a rule and no zone file: with none, glibc's localtime
	 * opens /etc/localtime each call, and the parent's filter kills
	 * an open (bin/swm-ntp/pledge.c).  The net VM has no zones.
	 */
	char		*envp[] = { (char *)"TZ=UTC0", NULL, NULL };
	char		 line[LOG_LINE_MAX];
	pid_t		 pid;
	int		 lp[2], t, w, nul;

	if (net_ntp_list(srv, n, list, sizeof(list)) != 0)
		return;
	if (r->started)
		envp[1] = (char *)SWM_NTP_NOSTEP "=1";
	(void)mkdir("/var", 0755);
	(void)mkdir(SWM_NTP_EMPTY, 0755);
	if (pipe2(lp, O_CLOEXEC) != 0) {
		say_err("net: ntp: pipe", errno);
		r->next = session_now_ms() + GUEST_NTP_RETRY_MS;
		return;
	}
	if ((pid = fork()) < 0) {
		say_err("net: ntp: fork", errno);
		(void)close(lp[0]);
		(void)close(lp[1]);
		r->next = session_now_ms() + GUEST_NTP_RETRY_MS;
		return;
	}
	if (pid == 0) {
		if ((t = fcntl(r->tfd, F_DUPFD_CLOEXEC, 10)) == -1 ||
		    (w = fcntl(lp[1], F_DUPFD_CLOEXEC, 10)) == -1 ||
		    (nul = open("/dev/null", O_RDONLY | O_CLOEXEC)) == -1 ||
		    dup2(nul, STDIN_FILENO) != STDIN_FILENO ||
		    dup2(w, STDOUT_FILENO) != STDOUT_FILENO ||
		    dup2(w, STDERR_FILENO) != STDERR_FILENO ||
		    dup2(t, SWM_NTP_TIME_FD) != SWM_NTP_TIME_FD ||
		    syscall(SYS_close_range, (unsigned int)SWM_NTP_TIME_FD + 1,
		    ~0U, 0U) != 0 ||
		    (close(3) != 0 && errno != EBADF) ||
		    session_caps_drop_phase1(SWM_NTP_CAPS) != 0 ||
		    session_caps_drop_phase2(SWM_NTP_CAPS) != 0)
			_exit(126);
		(void)execve(GUEST_NTP_PROG, argv, envp);
		_exit(127);
	}
	(void)close(lp[1]);
	if (r->logfd != -1)
		(void)close(r->logfd);
	r->logfd = lp[0];
	r->have = 0;
	r->pid = pid;
	r->started = 1;
	r->n = n;
	memcpy(r->srv, srv, sizeof(*srv) * (size_t)n);
	(void)snprintf(line, sizeof(line), "net: ntp: swm-ntp on %s (%s)\n",
	    list, r->nconf > 0 ? "net_ntp" : "the lease");
	guest_say(line);
}

/*
 * swm-ntp's log, readable: relayed line by line under "[swm-ntp] " --
 * the net VM runs no compositor, whose prefix it would be -- within the
 * budget; its end, the last part line relayed and the pipe closed.
 */
static void
ntp_log(struct ntp_run *r)
{
	ssize_t	n;

	n = read(r->logfd, r->log + r->have, sizeof(r->log) - r->have);
	if (n > 0) {
		r->have += (size_t)n;
		relay_lines(r->log, &r->have, &r->budget);
		return;
	}
	if (n < 0 && (errno == EINTR || errno == EAGAIN))
		return;
	if (r->have > 0)
		relay_line(r->log, r->have, &r->budget);
	r->have = 0;
	(void)close(r->logfd);
	r->logfd = -1;
}

/*
 * The servers wanted now, against those swm-ntp runs on: a change stops
 * it -- SIGTERM, then SIGKILL after GUEST_NTP_RETRY_MS -- and it is
 * started on the new ones once reaped, their rules (net_nat_ntp: _ntp
 * reaches these alone) committed first.  -1 when those rules do not
 * commit: the net VM stops.
 */
static int
ntp_tick(struct ntp_run *r, const struct net_dhcp *nd,
    const struct dns_rules *rules)
{
	uint32_t	want[NET_DHCP_NTP_MAX], refused;
	int		n;

	n = net_ntp_want(r->conf, r->nconf, nd, want, &refused);
	if (r->pid != -1) {
		/* Its rules name the uplink: a new one is a change too. */
		if (r->stopping == 0 && (n != r->n ||
		    memcmp(want, r->srv, sizeof(*want) * (size_t)n) != 0 ||
		    strcmp(r->on, rules->uplink) != 0)) {
			guest_say("net: ntp: the servers or the uplink "
			    "changed; swm-ntp stopped\n");
			(void)kill(r->pid, SIGTERM);
			r->stopping = session_now_ms();
		} else if (r->stopping != 0 &&
		    session_now_ms() - r->stopping > GUEST_NTP_RETRY_MS)
			(void)kill(r->pid, SIGKILL);
		return (0);
	}
	if (n == 0) {
		/* Each "none" once: no lease, then one refusing them all. */
		if (r->said != (refused == 0 ? 1 : 2))
			guest_say(refused == 0 ? "net: ntp: no servers\n" :
			    r->nconf > 0 ? "net: ntp: net_ntp's servers "
			    "refused: none\n" : "net: ntp: the lease's "
			    "servers refused: none\n");
		r->said = refused == 0 ? 1 : 2;
		return (0);
	}
	r->said = 0;
	if (session_now_ms() < r->next)
		return (0);
	if (net_nat_ntp(rules->uplink, want, n) != 0) {
		say_err("net: ntp: the rules", errno);
		return (-1);
	}
	(void)strlcpy(r->on, rules->uplink, sizeof(r->on));
	ntp_start(r, want, n);
	return (0);
}

/* swm-ntp reaped: said, and started again after a pause. */
static void
ntp_reaped(struct ntp_run *r, int st)
{
	char	line[64];

	if (WIFSIGNALED(st))
		(void)snprintf(line, sizeof(line), "net: ntp: swm-ntp ended: "
		    "signal %d\n", WTERMSIG(st));
	else
		(void)snprintf(line, sizeof(line), "net: ntp: swm-ntp ended: "
		    "status %d\n", WEXITSTATUS(st));
	guest_say(line);
	r->pid = -1;
	r->stopping = 0;
	r->next = session_now_ms() + GUEST_NTP_RETRY_MS;
}

/*
 * The uplink's carrier, from net_watch each GUEST_UPLINK_TICK_MS: its
 * carrier_up_count through net_dhcp_link -- an up edge tells the engine,
 * which asks for its address again.  With no engine, net_watch's carrier
 * gate starts one once the cable is back.  An edge says a line, at most
 * one a minute (lim), with the kernel's count, which counts the flaps a
 * read misses; when that line is this tick's edge, sent, dispatch says
 * next whether the lease holds.  The baseline says none; a LINK_UP the
 * engine could not take is said.
 */
static void
uplink_tick(struct net_dhcp *nd, const char *uplink,
    struct net_carrier_line *lim)
{
	char	line[96];
	int	r, sent;

	r = net_dhcp_link(nd, net_dhcp_ups(uplink));
	sent = r == 1 && nd->fd != -1;
	if (r == -1)
		guest_say("net: uplink edge not sent to the engine\n");
	if (nd->ups < 0)
		return;
	if (lim->state == NET_CARRIER_NONE) {
		lim->state = (int)nd->ups;	/* the baseline: no line */
		return;
	}
	if (net_carrier_line(lim, (int)nd->ups, session_now_ms())) {
		(void)snprintf(line, sizeof(line), "net: uplink carrier up "
		    "again (%u, count %ld)\n", lim->changes, nd->ups);
		guest_say(line);
		nd->holds = sent;
	}
}

/*
 * The uplink's lease, or none, to the agent on afd at each change from
 * *said (state 0 before the first), on the radio when wifi, with the
 * clients' resolver in force (dns_tick's, host order; 0 or UINT32_MAX
 * none), and sb's, multihome's standby on the other link, when it holds
 * one with carrier, each with its NIC's place (nic_at); for the monitor's
 * network place and F5 (BUS_MSG_NET_UPLINK).  Sent without a wait, as
 * the supplicant's records are: one that did not go goes on the next
 * pass.
 */
static void
uplink_lease_say(int afd, const struct net_dhcp *nd, const struct net_dhcp *sb,
    int wifi, uint32_t in_force, struct bus_net_uplink *said)
{
	struct net_agent_rec	r;
	struct bus_net_uplink	*u = &r.u.uplink;
	uint32_t		 i;

	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_UPLINK;
	u->state = BUS_NET_UPLINK_NONE;
	/* A lease on a link with no carrier serves no one: none. */
	if (nd->bound && nd->lease.addr != 0 &&
	    net_dhcp_carrier(nd->ifname) != 0) {
		u->state = BUS_NET_UPLINK_LEASE;
		u->kind = wifi ? BUS_NET_UPLINK_WIFI : BUS_NET_UPLINK_WIRED;
		u->at = nic_at(nd->ifname, wifi);
		u->addr = nd->lease.addr;
		u->mask = nd->lease.mask;
		u->router = nd->lease.router;
		for (i = 0; i < nd->lease.ndns && i < BUS_NET_UPLINK_DNS; i++)
			u->dns[u->ndns++] = nd->lease.dns[i];
		if (in_force != UINT32_MAX)
			u->serve = htonl(in_force);
		/* Multihome's standby, its lease on the other link. */
		if (sb->bound && sb->lease.addr != 0 &&
		    net_dhcp_carrier(sb->ifname) != 0) {
			u->sb_kind = wifi ? BUS_NET_UPLINK_WIRED :
			    BUS_NET_UPLINK_WIFI;
			u->sb_addr = sb->lease.addr;
			u->sb_mask = sb->lease.mask;
			u->sb_router = sb->lease.router;
			u->sb_at = nic_at(sb->ifname, !wifi);
		}
	}
	if (memcmp(u, said, sizeof(*u)) == 0)
		return;
	if (send(afd, &r, sizeof(r), MSG_DONTWAIT | MSG_NOSIGNAL) ==
	    (ssize_t)sizeof(r))
		*said = *u;
}

/*
 * The counters, F5's network top, to the agent on wf's socket each
 * GUEST_UPLINK_TICK_MS (net_agent_stats, BUS_MSG_NET_STATS): the
 * uplink's, each port's on trunk and each NIC's, the radio's in its
 * namespace.  Sent without a wait; one that did not go is the next
 * second's.
 */
static void
stats_say(const struct guest_wifi *wf, const char *trunk, const char *uplink)
{
	static struct net_agent_rec	r;

	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_STATS;
	net_agent_stats(trunk, uplink, net_nic, net_nnic, session_now_ms(),
	    &r.u.stats);
	if (net_radio >= 0)
		(void)guest_wifi_count(wf, &r.u.stats.nic[net_radio].c);
	(void)send(wf->afd, &r, sizeof(r), MSG_DONTWAIT | MSG_NOSIGNAL);
}

/*
 * The uplink, from net_watch each GUEST_UPLINK_TICK_MS with both a wired
 * NIC and a radio, by F5's mode (BUS_NET_MODE_*): WIRED_ONLY or
 * WIFI_ONLY, that one at once; WIRED or WIFI, that one, the first, while
 * it has carrier (or it cannot be read), else the other -- the fallback.
 * dev.vm's link, ranked after every NIC, is never the first unless F5
 * put it first (devvm_first).
 * The first's carrier must have held GUEST_UPLINK_HOLD ticks with no flap
 * (its carrier_up_count the same): a flapping link does not switch each
 * second, and a boot's wired NIC, still negotiating, is not left.  A
 * change stops the engine, which removes the lease: its address and
 * route go, and the clients' resolver and the time stop too (ntp_tick
 * starts it again on the new uplink); *in_force is made one no
 * resolver is, so the next dns_tick commits its rule again on the new
 * uplink's name (rules->uplink is uplink) -- net_dns's as well as a
 * lease's.  The lease's rules follow its NIC (net_nat_lease_hook).  The
 * new uplink's engine starts at once (uplink_move).
 */
#define GUEST_UPLINK_HOLD	5
struct uplink_hold {
	char		 first[IFNAMSIZ];	/* the link it holds for */
	int		 ticks;	/* its carrier's, unbroken, up or down */
	long		 ups;	/* its carrier_up_count then */
	int		 up;	/* its carrier then */
};

/* The uplink moved to want, a link of kind: its engine stopped, said. */
static void
uplink_move(struct net_dhcp *nd, char *uplink, const char *want,
    const char *kind, struct net_carrier_line *lim, uint64_t *next,
    uint32_t *in_force)
{
	char	line[64];

	net_dhcp_stop(nd);
	nd->ups = -1;
	net_carrier_line_init(lim);
	*next = 0;
	*in_force = UINT32_MAX;
	(void)strlcpy(uplink, want, IFNAMSIZ);
	(void)snprintf(line, sizeof(line), "net: uplink: %s (%s)\n", kind,
	    want);
	guest_say(line);
}

static void
uplink_pick(struct net_dhcp *nd, char *uplink, const char *wired,
    const char *radio, uint64_t mode, int devvm_first,
    struct net_carrier_line *lim, uint64_t *next, uint32_t *in_force,
    struct uplink_hold *h)
{
	const char	*first, *want;
	long		 ups;
	int		 up;

	if (wired[0] == '\0' || radio[0] == '\0')
		return;
	if (mode == BUS_NET_MODE_WIRED_ONLY || mode == BUS_NET_MODE_WIFI_ONLY)
		want = mode == BUS_NET_MODE_WIRED_ONLY ? wired : radio;
	else {
		first = mode == BUS_NET_MODE_WIFI || (!devvm_first &&
		    strcmp(wired, NET_UPLINK_DEV) == 0) ? radio : wired;
		up = net_dhcp_carrier(first) != 0;
		ups = net_dhcp_ups(first);
		if (strcmp(first, h->first) != 0 || up != h->up ||
		    ups != h->ups)
			h->ticks = 0;
		else if (h->ticks < GUEST_UPLINK_HOLD)
			h->ticks++;
		(void)strlcpy(h->first, first, sizeof(h->first));
		h->up = up;
		h->ups = ups;
		if (h->ticks < GUEST_UPLINK_HOLD)
			return;
		want = up ? first : first == wired ? radio : wired;
	}
	if (strcmp(want, uplink) != 0)
		uplink_move(nd, uplink, want, want == wired ? "wired" :
		    "Wi-Fi", lim, next, in_force);
}

/*
 * Multihome (BUS_NET_MODE_BOTH): a lease on each link, the carrying
 * one's engine nd, the other's sb.  Each default route has its link's
 * metric, so the kernel sends on the lower one while it has carrier
 * (ignore_routes_with_linkdown, net_router) and on the other at once
 * when it has none.  The rules (net_nat_lease) let a port's packet out
 * either link, masqueraded, and drop each lease's subnet.
 */
#define GUEST_METRIC_WIRED	100
#define GUEST_METRIC_WIFI	600

struct lease_rules {
	const char		*ports;
	const struct net_dhcp	*nd;	/* the carrying link's engine */
	const struct net_dhcp	*sb;	/* the other's, multihome's */
};

/*
 * net_dhcp's apply for either engine: the lease l on e's link, and the
 * other engine's beside it when that one holds a lease.  0, or -1.
 */
static int
lease_hook(const struct net_dhcp *e, const struct net_dhcp_lease *l,
    const void *arg)
{
	const struct lease_rules	*r = arg;
	const struct net_dhcp		*o = e == r->nd ? r->sb : r->nd;
	struct net_nat_up		 also;
	uint32_t			 net, mask, onet, omask;

	net_nat_lease_nets(e, l, &net, &mask, &onet, &omask);
	if (!o->bound || o->lease.addr == 0)
		return (net_nat_lease(r->ports, e->ifname, net, mask, onet,
		    omask, NULL));
	also.oif = o->ifname;
	also.mask = ntohl(o->lease.mask);
	also.net = ntohl(o->lease.addr) & also.mask;
	return (net_nat_lease(r->ports, e->ifname, net, mask, onet, omask,
	    &also));
}

/*
 * The standby engine stopped (multihome left, or its engine failed):
 * its lease gone, the rules again for the carrying one's alone -- out
 * nowhere with none.  0, or -1 when they do not commit.
 */
static int
standby_stop(struct net_dhcp *sb, const struct net_dhcp *nd,
    const struct lease_rules *r)
{
	if (sb->fd == -1 && !sb->bound)
		return (0);
	net_dhcp_stop(sb);
	if (nd->bound)
		return (lease_hook(nd, &nd->lease, r));
	return (net_nat_lease(r->ports, "", 0, 0, 0, 0, NULL));
}

/*
 * Multihome's tick, both links present: the other link's engine started
 * once it has carrier and its pause after an end passed, its link's
 * edges sent; then the carrying link, wired while its cable has carrier
 * and it holds a lease (or Wi-Fi holds none), else Wi-Fi.  A change
 * swaps the engines and their retry times -- neither stops, no lease is
 * lost -- flushes the flows masqueraded to the old link's address, which
 * the new route would send with it, and makes *in_force one no resolver
 * is, as uplink_pick does, so the clients'
 * resolver and the time move to the new link.
 */
static void
both_pick(struct net_dhcp *nd, struct net_dhcp *sb, char *uplink,
    const char *wired, const char *radio, struct net_carrier_line *lim,
    uint64_t *next, uint64_t *snext, uint32_t *in_force)
{
	struct net_dhcp	 t;
	const char	*other = strcmp(uplink, wired) == 0 ? radio : wired;
	const char	*want;
	char		 line[64];
	uint64_t	 n;
	int		 wl;

	if (sb->fd == -1 && session_now_ms() >= *snext &&
	    net_dhcp_carrier(other) != 0) {
		sb->metric = other == wired ? GUEST_METRIC_WIRED :
		    GUEST_METRIC_WIFI;
		if (net_dhcp_start(sb, other, 0) != 0)
			*snext = session_now_ms() + GUEST_DHCP_RETRY_MS;
	}
	if (sb->fd != -1 &&
	    net_dhcp_link(sb, net_dhcp_ups(other)) == -1)
		guest_say("net: standby edge not sent to the engine\n");
	/* The wired link's engine and the radio's, whichever carries. */
	wl = strcmp(uplink, wired) == 0;
	want = net_dhcp_carrier(wired) != 0 && ((wl ? nd : sb)->bound ||
	    !(wl ? sb : nd)->bound) ? wired : radio;
	if (strcmp(want, uplink) == 0)
		return;
	t = *nd;
	*nd = *sb;
	*sb = t;
	n = *next;
	*next = *snext;
	*snext = n;
	/* A flow masqueraded to the old link's address starts again. */
	if (sb->bound && sb->lease.addr != 0 &&
	    net_nat_ct_flush_masq(ntohl(sb->lease.addr)) != 0)
		say_err("net: uplink: the old link's flows", errno);
	net_carrier_line_init(lim);
	*in_force = UINT32_MAX;
	(void)strlcpy(uplink, want, IFNAMSIZ);
	(void)snprintf(line, sizeof(line), "net: uplink: %s (%s), the other "
	    "leased\n", want == wired ? "wired" : "Wi-Fi", want);
	guest_say(line);
}

/*
 * The wired link, wired, of the net VM's wired NICs (net_agent_wired),
 * from net_watch each GUEST_UPLINK_TICK_MS: one whose cable has been out
 * NET_AGENT_HOLD ticks (*out) gives way to another with carrier --
 * multihome's both_pick, each pass, has moved the uplink to Wi-Fi by
 * then.  The engine on the old NIC stops: the uplink's, which moves with
 * it (uplink_move), or multihome's standby, which starts again on the
 * new one (both_pick).  0, or -1 when the standby's rules do not commit.
 */
static int
wired_pick(const struct net_links *nl, int devvm_first, char *wired,
    int *out, char *uplink, struct net_dhcp *nd, struct net_dhcp *sb,
    const struct lease_rules *lr, struct net_carrier_line *lim,
    uint64_t *next, uint32_t *in_force)
{
	const char	*want = net_agent_wired(nl, wired, out, devvm_first);
	char		 line[64];

	if (strcmp(want, wired) == 0)
		return (0);
	if (strcmp(uplink, wired) == 0)
		uplink_move(nd, uplink, want, "wired", lim, next, in_force);
	else if (strcmp(sb->ifname, wired) == 0 && standby_stop(sb, nd,
	    lr) != 0)
		return (-1);
	(void)snprintf(line, sizeof(line), "net: wired: %s, %s no carrier\n",
	    want, wired);
	(void)strlcpy(wired, want, IFNAMSIZ);
	guest_say(line);
	return (0);
}

/*
 * dev.vm's link (NET_UPLINK_DEV, its port's device, there while its tag
 * is added): its adapter as the last NET_DEVVM_LINK said it, and whether
 * its MAC is one a link may take -- not zero, multicast or broadcast,
 * not NET_TRUNK_MAC and no other link's, a NIC's or the radio's, nor one
 * that cannot be read.  Down is where it starts and where it goes on a
 * MAC refused, a carrier lost or the port gone.
 */
static struct bus_dev_link	devvm_link;
static int			devvm_mac_ok;

/* A link's MAC, by name, against mac: 1 the same, or unread; 0 another. */
static int
devvm_mac_same(int s, const char *name, const uint8_t *mac)
{
	struct ifreq	ifr;

	net_ifr(&ifr, name);
	return (ioctl(s, SIOCGIFHWADDR, &ifr) != 0 ||
	    memcmp(ifr.ifr_hwaddr.sa_data, mac, BUS_DEV_LINK_MAC) == 0);
}

static int
devvm_mac_take(int s, const struct net_links *nl, const char *radio,
    const uint8_t *mac)
{
	static const uint8_t	 tmac[] = NET_TRUNK_MAC;
	static const uint8_t	 none[BUS_DEV_LINK_MAC];
	int			 i;

	if (memcmp(mac, none, sizeof(none)) == 0 || (mac[0] & 1) != 0 ||
	    memcmp(mac, tmac, sizeof(tmac)) == 0)
		return (0);
	for (i = 0; i < nl->nwired; i++)
		if (strcmp(nl->wired[i], NET_UPLINK_DEV) != 0 &&
		    devvm_mac_same(s, nl->wired[i], mac))
			return (0);
	/* The radio by its uplink here: its card is in a netns of its own. */
	return (radio[0] == '\0' || !devvm_mac_same(s, radio, mac));
}

/* The link down: 0, or -1 when it is not there or does not go down. */
static int
devvm_down(int s)
{
	struct ifreq	ifr;

	net_ifr(&ifr, NET_UPLINK_DEV);
	if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0)
		return (-1);
	if ((ifr.ifr_flags & IFF_UP) == 0)
		return (0);
	ifr.ifr_flags &= ~IFF_UP;
	return (ioctl(s, SIOCSIFFLAGS, &ifr) == 0 ? 0 : -1);
}

/* The adapter's MAC the link's, set while it is down: 0, or -1. */
static int
devvm_mac_set(int s)
{
	struct ifreq	ifr;

	net_ifr(&ifr, NET_UPLINK_DEV);
	if (ioctl(s, SIOCGIFHWADDR, &ifr) != 0)
		return (-1);
	if (memcmp(ifr.ifr_hwaddr.sa_data, devvm_link.mac,
	    BUS_DEV_LINK_MAC) == 0)
		return (0);
	if (devvm_down(s) != 0)
		return (-1);
	net_ifr(&ifr, NET_UPLINK_DEV);
	ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
	memcpy(ifr.ifr_hwaddr.sa_data, devvm_link.mac, BUS_DEV_LINK_MAC);
	return (ioctl(s, SIOCSIFHWADDR, &ifr) == 0 ? 0 : -1);
}

/*
 * The link as the record says, when it is there: up, IPv6 off, with the
 * adapter's MAC while that MAC is good and the carrier up; down else.
 * Its carrier so for every pick (net_dhcp_devvm).  Each change said.
 */
static void
devvm_apply(int s)
{
	static int	said = -1;
	struct ifreq	ifr;
	char		line[64];
	int		there, up;

	net_ifr(&ifr, NET_UPLINK_DEV);
	there = ioctl(s, SIOCGIFFLAGS, &ifr) == 0;
	up = there && devvm_mac_ok && devvm_link.carrier == 1 &&
	    devvm_mac_set(s) == 0 && net_if_up_nov6(NET_UPLINK_DEV) == 0;
	if (there && !up)
		(void)devvm_down(s);
	net_dhcp_devvm(up);
	if (up == said)
		return;
	said = up;
	(void)snprintf(line, sizeof(line), "net: dev.vm: its link %s\n",
	    up ? "up" : "down");
	guest_say(line);
}

/* NET_DEVVM_LINK r, the agent's: kept, its MAC judged, applied. */
static void
devvm_take(int s, const struct net_links *nl, const char *radio,
    const struct bus_dev_link *r)
{
	devvm_link = *r;
	devvm_mac_ok = devvm_mac_take(s, nl, radio, r->mac);
	if (!devvm_mac_ok && r->carrier == 1)
		guest_say("net: dev.vm: its adapter's MAC refused\n");
	devvm_apply(s);
}

/* The uplink's mode and dev.vm's place, F5's, kept in wf, said. */
static void
mode_take(struct guest_wifi *wf, const struct bus_net_uplink_mode *m)
{
	char	line[80];

	wf->mode = m->mode;
	wf->devvm_first = m->devvm == 1;
	(void)snprintf(line, sizeof(line), "net: uplink: %s, dev.vm's link "
	    "%s\n", bus_net_mode_name(wf->mode), wf->devvm_first ? "first" :
	    "last");
	guest_say(line);
}

/*
 * The agent's record on wf's afd: dev.vm's link (devvm_take); the
 * uplink's mode (mode_take); the Wi-Fi's, for a card (guest_wifi_agent);
 * any other dropped.  Each wiped: a JOIN holds a key.
 */
static void
agent_rec(struct guest_wifi *wf, int s, const struct net_links *nl,
    const char *radio)
{
	static struct net_agent_rec	r;

	if (recv(wf->afd, &r, sizeof(r), MSG_DONTWAIT) == (ssize_t)sizeof(r)) {
		if (r.type == BUS_MSG_NET_DEVVM_LINK &&
		    bus_msg_validate_dev_link(&r.u.devvm) == 0)
			devvm_take(s, nl, radio, &r.u.devvm);
		else if (r.type == BUS_MSG_NET_UPLINK_MODE &&
		    bus_msg_validate_net_uplink_mode(&r.u.mode) == 0)
			mode_take(wf, &r.u.mode);
		else if (wf->ifname[0] != '\0')
			guest_wifi_agent(wf, &r);
	}
	explicit_bzero(&r, sizeof(r));
}

/*
 * Multihome: the mode both, with a wired NIC and a radio to hold it;
 * dev.vm's link holds no standby beside a radio unless F5 put it first.
 */
static int
both(const struct guest_wifi *wf, const char *wired, const char *radio)
{
	return (wf->mode == BUS_NET_MODE_BOTH && wired[0] != '\0' &&
	    (wf->devvm_first || strcmp(wired, NET_UPLINK_DEV) != 0) &&
	    radio[0] != '\0');
}

/*
 * PID 1's watch on the net VM (guest_net_trunk), every child reaped, a
 * second at a time: each port the agent asks for on pid1 (port_serve,
 * on s and trunk); with an uplink, its lease -- the engine served, and
 * started again GUEST_DHCP_RETRY_MS after one ends -- and the clients'
 * resolver, each pass (dns_tick: net_dns, conf, from the first).  And
 * the net VM's time, each pass (ntp_tick): swm-ntp on the lease's
 * servers, its log relayed (ntp_log).  On a 1 s deadline, the wired
 * link of nl's wired NICs (wired_pick), the uplink picked between wired
 * and radio (uplink_pick) and its carrier (uplink_tick); its lease said
 * to the agent (uplink_lease_say); and the counters, uplink or none,
 * each second (stats_say).  The agent's status when it ends, or -1 when
 * it cannot be reaped, a port or its flush fails, or the resolver's or
 * the time servers' rules do not commit.
 */
static int
net_watch(pid_t agent, int s, const char *trunk, char *uplink,
    const struct net_links *nl, char *wired, const char *radio, int pid1,
    const struct dns_rules *rules, uint32_t conf, struct ntp_run *ntp,
    struct guest_wifi *wf)
{
	struct net_dhcp		nd;
	struct net_dhcp		sb;
	struct lease_rules	lr;
	struct net_carrier_line	lim;
	struct bus_net_uplink	said;
	struct uplink_hold	hold = { "", 0, -1, 0 };
	struct pollfd		pfd[6];
	uint64_t		next = 0, snext = 0, tick = 0, stick = 0;
	uint32_t		in_force = 0;
	pid_t			p;
	int			st, wout = 0;

	memset(&said, 0, sizeof(said));	/* state 0: none said yet */
	(void)net_dhcp_init(&nd, NULL, "net");	/* no resolver file here */
	(void)net_dhcp_init(&sb, NULL, "net");
	net_carrier_line_init(&lim);
	lr.ports = rules->ports;
	lr.nd = &nd;
	lr.sb = &sb;
	nd.apply = sb.apply = lease_hook;	/* the lease's rules, first */
	nd.apply_arg = sb.apply_arg = &lr;
	pfd[0].fd = pid1;
	pfd[0].events = POLLIN;
	for (;;) {
		if (uplink[0] != '\0' &&
		    dns_tick(rules, conf, &nd, &in_force) != 0)
			return (-1);
		if (uplink[0] != '\0' && ntp_tick(ntp, &nd, rules) != 0)
			return (-1);
		if (uplink[0] != '\0' && session_now_ms() >= tick) {
			tick = session_now_ms() + GUEST_UPLINK_TICK_MS;
			if (wired_pick(nl, wf->devvm_first, wired, &wout, uplink,
			    &nd, &sb, &lr, &lim, &next, &in_force) != 0)
				return (-1);
			if (!both(wf, wired, radio)) {
				if (standby_stop(&sb, &nd, &lr) != 0)
					return (-1);
				uplink_pick(&nd, uplink, wired, radio,
				    wf->mode, wf->devvm_first, &lim, &next,
				    &in_force, &hold);
			}
			uplink_tick(&nd, uplink, &lim);
		}
		if (session_now_ms() >= stick) {
			stick = session_now_ms() + GUEST_UPLINK_TICK_MS;
			stats_say(wf, trunk, uplink);
		}
		pfd[1].fd = nd.fd;		/* -1: poll ignores it */
		pfd[1].events = POLLIN;
		pfd[2].fd = ntp->logfd;		/* -1 too */
		pfd[2].events = POLLIN;
		/* The supplicant's events and the agent's choices. */
		guest_wifi_tick(wf, session_now_ms());
		pfd[3].fd = wf->ev;
		pfd[3].events = POLLIN;
		pfd[4].fd = wf->afd;
		pfd[4].events = POLLIN;
		pfd[5].fd = sb.fd;
		pfd[5].events = POLLIN;
		pfd[0].revents = pfd[1].revents = pfd[2].revents = 0;
		pfd[3].revents = pfd[4].revents = pfd[5].revents = 0;
		(void)poll(pfd, 6, 1000);
		if (pfd[2].revents != 0)
			ntp_log(ntp);
		if (pfd[3].revents != 0)
			guest_wifi_event(wf);
		if (pfd[4].revents != 0)
			agent_rec(wf, s, nl, radio);
		if (pfd[0].revents != 0) {
			if (port_serve(pid1, s, trunk, uplink[0] != '\0') != 0)
				return (-1);
			devvm_apply(s);	/* its port added or gone */
		}
		if (pfd[1].revents != 0 && net_dhcp_dispatch(&nd) != 0) {
			net_dhcp_stop(&nd);
			next = session_now_ms() + GUEST_DHCP_RETRY_MS;
		}
		if (pfd[5].revents != 0 && net_dhcp_dispatch(&sb) != 0) {
			if (standby_stop(&sb, &nd, &lr) != 0)
				return (-1);
			snext = session_now_ms() + GUEST_DHCP_RETRY_MS;
		}
		/*
		 * Multihome's pick each pass, before the lease is said: a
		 * cable out mid-poll is the other link's lease at once.
		 */
		if (uplink[0] != '\0' && both(wf, wired, radio))
			both_pick(&nd, &sb, uplink, wired, radio, &lim, &next,
			    &snext, &in_force);
		uplink_lease_say(wf->afd, &nd, &sb, radio[0] != '\0' &&
		    strcmp(uplink, radio) == 0, in_force, &said);
		while ((p = waitpid(-1, &st, WNOHANG)) > 0 && p != agent) {
			if (p == ntp->pid)
				ntp_reaped(ntp, st);
			else if (!guest_wifi_reaped(wf, p, st, session_now_ms()) &&
			    !net_dhcp_reaped(&nd, p, st))
				(void)net_dhcp_reaped(&sb, p, st);
		}
		if (p == agent)
			return (st);
		if (p < 0 && errno != ECHILD && errno != EINTR)
			return (-1);
		/*
		 * An engine with carrier, or before the link is up (none
		 * can be read): with the cable out, a lapsed lease forks no
		 * engine a minute; the cable back, the next pass starts one.
		 */
		nd.metric = strcmp(uplink, wired) == 0 ? GUEST_METRIC_WIRED :
		    GUEST_METRIC_WIFI;
		if (uplink[0] != '\0' && nd.fd == -1 && session_now_ms() >= next &&
		    net_dhcp_carrier(uplink) != 0 &&
		    net_dhcp_start(&nd, uplink, 0) != 0)
			next = session_now_ms() + GUEST_DHCP_RETRY_MS;
	}
}

/*
 * The first number in the file at path after key (NULL: at its start);
 * 0 when there is none.
 */
static unsigned long
file_num(const char *path, const char *key)
{
	char		buf[256];
	char		*p = buf, *end;
	unsigned long	v;
	ssize_t		n;
	int		fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	if (key != NULL && (p = strstr(buf, key)) == NULL)
		return (0);
	if (key != NULL)
		p += strlen(key);
	while (*p == ' ')
		p++;
	errno = 0;
	v = strtoul(p, &end, 10);
	return (errno != 0 || end == p ? 0 : v);
}

/*
 * The net VM's free memory and its conntrack table's size, said once:
 * "net: memory available <kB> kB; conntrack max <n>, buckets <n>,
 * time_wait <s>".  The table at its full count must fit in half the
 * memory (NET_NAT_CAP); the e2e reads the line.
 */
static void
mem_say(void)
{
	char	line[128];

	(void)snprintf(line, sizeof(line), "net: memory available %lu kB; "
	    "conntrack max %lu, buckets %lu, time_wait %lu\n",
	    file_num("/proc/meminfo", "MemAvailable:"),
	    file_num("/proc/sys/net/netfilter/nf_conntrack_max", NULL),
	    file_num("/proc/sys/net/netfilter/nf_conntrack_buckets", NULL),
	    file_num("/proc/sys/net/netfilter/"
	    "nf_conntrack_tcp_timeout_time_wait", NULL));
	guest_say(line);
}

/*
 * The router, with an uplink: net_nat.c's rules for the ports under
 * "<trunk>." -- committed before the uplink comes up, which net_dhcp_start
 * does -- then forwarding on; rules says where the clients' resolver's
 * go.  0 or -1.  With no uplink, nothing.
 */
static int
net_router(const char *trunk, const char *uplink, struct dns_rules *rules)
{
	if (uplink[0] == '\0')
		return (0);
	(void)snprintf(rules->ports, sizeof(rules->ports), "%s.", trunk);
	rules->uplink = uplink;
	/*
	 * The table sized for every client's cap, its hash widened, before
	 * any flow; and the memory it may take said, for the record.
	 */
	if (net_nat_ct_size(NET_NAT_BUCKETS, NET_SWITCH_PORTS) != 0)
		return (-1);
	mem_say();
	/*
	 * A route out a link with no carrier is passed over: multihome's
	 * other lease carries the moment the cable is out (both_pick).
	 */
	if (net_sysctl("ipv4", "conf/all/ignore_routes_with_linkdown", "1\n",
	    0) != 0)
		return (-1);
	/* The lease's rules, out nowhere till one. */
	if (net_nat_ensure(rules->ports, uplink, 0) != 0 ||
	    net_nat_lease(rules->ports, "", 0, 0, 0, 0, NULL) != 0 ||
	    net_nat_uplink_close(rules->ports) != 0 || net_ip_forward(1) != 0)
		return (-1);
	return (0);
}

/*
 * The net VM's role (swm_net=trunk, which only -T writes): the policy
 * first, then the trunk's device -- a VLAN device will not open on a
 * lower device that is down -- as PID 1, with every capability; then the
 * agent, forked, which asks PID 1 for each port up and down, on a socket
 * of its own, as the compositor relays the monitor's plan: no port
 * at boot; PID 1 makes and removes the VLAN devices and flushes a DEL's
 * conntrack, and the agent holds no device.  With an uplink, the
 * router's rules, then PID 1 holds its lease (net_watch): net_dhcp,
 * as the monitor runs it in dom0 -- the engine this init exec'd again,
 * sandboxed -- IPv6 off on the uplink, each record checked and applied
 * here, never by the agent.  The clients' resolver: the operator's
 * net_dns, swm_dns= on the command line, checked again here -- a bad one
 * is a config error, not served on -- else the lease's.  The net VM's
 * time: swm-ntp on the operator's servers (net_ntp, swm_ntp=, checked
 * again here the same way), else the lease's (ntp_tick), its records to
 * the agent on the time socket, relayed as NET_TIME, read on the KVM
 * clock (ptp_link).  No user, no share, no compositor.  PID 1 powers off
 * when the agent ends, or when anything before it fails: a trunk half
 * set up is not served on.
 */
static void __attribute__((__noreturn__))
guest_net_trunk(const char *cmdline)
{
	struct dns_rules	rules;
	struct ntp_run		ntp;
	struct guest_wifi	wf;
	static struct net_links	nl;
	char			uplink[IFNAMSIZ], wifi[IFNAMSIZ];
	char			wired[IFNAMSIZ];
	const char	       *radio, *trunk = nl.trunk;
	char			line[64];
	uint32_t		conf = 0, ntpconf[NET_NTP_MAX];
	pid_t			pid;
	int			s, st, fl[2], tm[2], wp[2], named, nntp, i, k;
	int			bad, devlink;

	memset(&rules, 0, sizeof(rules));
	if ((named = net_dns_cmdline(cmdline, &conf)) == -1 ||
	    (named == 1 && !net_dns_ok(conf, NULL))) {
		guest_say("net: a bad swm_dns\n");
		guest_halt(RB_POWER_OFF);
	}
	bad = (nntp = net_ntp_cmdline(cmdline, ntpconf)) == -1;
	for (i = 0; i < nntp; i++)
		bad |= !net_dns_ok(ntpconf[i], NULL);
	if (bad) {
		guest_say("net: a bad swm_ntp\n");
		guest_halt(RB_POWER_OFF);
	}
	if ((devlink = net_devvm_cmdline(cmdline)) == -1) {
		guest_say("net: a bad swm_devvm\n");
		guest_halt(RB_POWER_OFF);
	}
	net_sys();
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fl) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, tm) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, wp) != 0) {
		say_err("net: socket", errno);
		guest_halt(RB_POWER_OFF);
	}
	if (net_agent_links(s, &nl) != 0) {
		guest_say("net: no trunk device\n");
		guest_halt(RB_POWER_OFF);
	}
	/*
	 * dev.vm's link, the monitor's word (swm_devvm), the last wired one,
	 * by name: there while its tag is added, its carrier dev.vm's
	 * (devvm_apply).  With no NIC it is the uplink the router's rules
	 * name.
	 */
	if (devlink && nl.nwired == NET_AGENT_LINKS)
		guest_say("net: dev.vm's link: no room past the NICs\n");
	else if (devlink)
		(void)strlcpy(nl.wired[nl.nwired++], NET_UPLINK_DEV, IFNAMSIZ);
	/*
	 * A card to its own namespace: the router's uplink an ipvlan on it.
	 * One that fails costs that card alone: the next is tried, and the
	 * wired NICs serve on.  One card serves: the bus carries one Wi-Fi
	 * link, one scan and one join.
	 */
	wifi[0] = '\0';
	for (i = 0; i < nl.nradio; i++) {
		if (guest_wifi_init(&wf, nl.radio[i], wp[0]) == 0) {
			(void)strlcpy(wifi, nl.radio[i], sizeof(wifi));
			break;
		}
		say_err("net: wifi: a card's namespace; not that card", errno);
		(void)close(wf.ns);
		(void)close(wf.home);
	}
	if (wifi[0] == '\0')
		(void)guest_wifi_init(&wf, "", wp[0]);	/* none */
	/* The card's counters are its namespace's (stats_say). */
	for (i = 0; wifi[0] != '\0' && i < net_nnic; i++)
		if (strcmp(net_nic[i].name, wifi) == 0) {
			net_nic[i].name[0] = '\0';
			net_radio = i;
		}
	/*
	 * Two uplinks, wired and the radio, the wired one first; net_watch
	 * picks (uplink_pick), and which wired NIC (wired_pick).
	 */
	(void)strlcpy(wired, nl.nwired > 0 ? nl.wired[0] : "", sizeof(wired));
	radio = wifi[0] != '\0' ? GUEST_WPA_UPLINK : "";
	(void)strlcpy(uplink, wired[0] != '\0' ? wired : radio, IFNAMSIZ);
	if (named == 1 && uplink[0] == '\0')
		guest_say("net: swm_dns, but no uplink: no clients' resolver\n");
	if (net_port_policy() != 0 || net_if_up(s, trunk) != 0 ||
	    net_router(trunk, uplink, &rules) != 0) {
		say_err("net: the trunk", errno);
		guest_halt(RB_POWER_OFF);
	}
	/*
	 * Each wired NIC up after the router's rules, IPv6 off, as
	 * net_dhcp_start brings an uplink: its carrier read even while
	 * another link is the uplink.  One that does not come up costs that
	 * NIC alone: it leaves the list, and the uplink, the next.
	 */
	for (i = k = 0; i < nl.nwired; i++)
		if (strcmp(nl.wired[i], NET_UPLINK_DEV) != 0 &&
		    net_if_up_nov6(nl.wired[i]) != 0)
			say_err("net: a wired NIC; not that NIC", errno);
		else if (k++ != i)
			memcpy(nl.wired[k - 1], nl.wired[i], IFNAMSIZ);
	nl.nwired = k;
	if (wired[0] != '\0' && (k == 0 || strcmp(wired, nl.wired[0]) != 0)) {
		(void)strlcpy(wired, k > 0 ? nl.wired[0] : "", sizeof(wired));
		(void)strlcpy(uplink, wired[0] != '\0' ? wired : radio,
		    IFNAMSIZ);
	}
	if ((pid = fork()) < 0) {
		say_err("net: fork", errno);
		guest_halt(RB_POWER_OFF);
	}
	if (pid == 0) {
		/* The ports' socket stays PID 1's: the agent asks. */
		(void)close(s);
		(void)close(fl[0]);
		(void)close(tm[0]);
		(void)close(wp[0]);
		(void)close(wf.ns);
		(void)close(wf.home);
		guest_net_agent(trunk, fl[1], tm[1], wp[1], wifi[0] != '\0');
	}
	(void)close(fl[1]);
	(void)close(tm[1]);
	(void)close(wp[1]);
	memset(&ntp, 0, sizeof(ntp));
	ntp.tfd = tm[0];
	ntp.pid = -1;
	ntp.logfd = -1;
	ntp.budget = LOG_BUDGET;
	ntp.nconf = nntp;
	memcpy(ntp.conf, ntpconf, sizeof(*ntpconf) * (size_t)nntp);
	(void)strlcpy(log_prefix, "[swm-ntp] ", sizeof(log_prefix));
	log_prefix_len = strlen(log_prefix);
	st = net_watch(pid, s, trunk, uplink, &nl, wired, radio, fl[0], &rules,
	    conf, &ntp, &wf);
	if (st == -1)
		(void)strlcpy(line, "net: the agent ended, unreaped, or a "
		    "port or rule failed\n", sizeof(line));
	else if (WIFSIGNALED(st))
		(void)snprintf(line, sizeof(line), "net: the agent ended: "
		    "signal %d\n", WTERMSIG(st));
	else
		(void)snprintf(line, sizeof(line), "net: the agent ended: "
		    "status %d\n", WEXITSTATUS(st));
	guest_say(line);
	guest_halt(RB_POWER_OFF);
}

/* The gfx VM's trunk, console port 2, and how long it may take to come. */
#define GFX_TRUNK_PORT		"/dev/vport0p2"
#define GFX_TRUNK_WAIT_MS	10000
#define GFX_TRUNK_READ		4096	/* a page: what one read gives */
#define GFX_VIRGLHACK		"/sys/module/virtio_gpu/parameters/virglhack"
#define GFX_VMM_GFX		"/vmm-gfx"	/* the gfx VM's build */
#define GFX_DRM_CLASS		"/sys/class/drm"
#define GFX_REAP_MS		1000	/* PID 1 looks for its children at least */
/*
 * The agent's send buffer to a vmm-gfx: what a client may send ahead of
 * its vmm-gfx's reads, 256 of SUBMIT's longest pieces.  A vmm-gfx that
 * falls further behind is ended, as one that will not read; the agent
 * never waits on one slot.
 */
#define GFX_AGENT_SNDBUF	(256 * \
				    (int)(sizeof(struct vgw_submit) + VGW_PIECE_MAX))

/*
 * The agent's cage: no capability, and a filter of what it reads and
 * writes with -- the trunk, its vmm-gfx sockets with their descriptors,
 * PID 1's socket -- its poll, its closes and its exit.  send(2) is
 * sendto with no address.
 */
static int
gfx_agent_cage(void)
{
	static const struct seccomp_rule	rules[] = {
		SECCOMP_ALLOW(SYS_read),
		SECCOMP_ALLOW(SYS_write),
		SECCOMP_ALLOW(SYS_writev),
		SECCOMP_ALLOW(SYS_recvmsg),
		SECCOMP_ALLOW(SYS_sendmsg),
		SECCOMP_ALLOW_ARG(SYS_sendto, 4, 0),
		SECCOMP_ALLOW(SYS_ppoll),
		SECCOMP_ALLOW(SYS_close),
		SECCOMP_ALLOW(SYS_exit),
		SECCOMP_ALLOW(SYS_exit_group),
		SECCOMP_ALLOW(SYS_rt_sigreturn),
		SECCOMP_ALLOW(SYS_restart_syscall),
	};

	return (session_caps_confine(rules,
	    sizeof(rules) / sizeof(rules[0])));
}

/* PID 1's socket: one request, then its byte and a spawn's end.  -1. */
static int
gfx_ask(int pid1, const struct gfxvm_req *q, int *fd)
{
	uint8_t	b;
	int	fds[NET_REC_FDS], nfd, i;

	*fd = -1;
	if (send(pid1, q, sizeof(*q), MSG_NOSIGNAL) != (ssize_t)sizeof(*q))
		return (-1);
	if (net_fds_recv(pid1, &b, 1, fds, &nfd, MSG_CMSG_CLOEXEC) != 1)
		b = 1;
	if (b == 0 && nfd == 1)
		*fd = fds[0];
	else
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
	return (b == 0 ? 0 : -1);
}

static int
gfx_spawn(void *ctx, uint32_t slot, uint32_t tag, uint64_t ram, uint32_t cpu)
{
	struct gfxvm_req	q;
	int			fd;

	memset(&q, 0, sizeof(q));
	q.op = GFXVM_REQ_SPAWN;
	q.slot = slot;
	q.tag = tag;
	q.cpu = cpu;
	q.ram = ram;
	if (gfx_ask(*(int *)ctx, &q, &fd) != 0 && errno == EPIPE)
		_exit(1);	/* PID 1 is gone */
	return (fd);
}

static void
gfx_kill(void *ctx, uint32_t slot)
{
	struct gfxvm_req	q;
	int			fd;

	memset(&q, 0, sizeof(q));
	q.op = GFXVM_REQ_KILL;
	q.slot = slot;
	/*
	 * A kill PID 1 could not send is said; the slot's next spawn waits
	 * for it to empty, and is refused, its ADD ended, past the bound.
	 */
	if (gfx_ask(*(int *)ctx, &q, &fd) != 0)
		guest_say("gfx: a vmm-gfx's jail would not take its kill\n");
}

static int
gfx_send(void *ctx, int fd, const void *msg, size_t len)
{
	(void)ctx;
	return (send(fd, msg, len, MSG_DONTWAIT | MSG_NOSIGNAL) ==
	    (ssize_t)len ? 0 : -1);
}

static void
gfx_close(void *ctx, int fd)
{
	(void)ctx;
	(void)close(fd);
}

/* Bytes onto the trunk, whole; any failure is the agent's end. */
static void
gfx_put(int fd, const uint8_t *p, size_t n)
{
	if (write_exact(fd, p, n, NULL) != 0)
		_exit(1);
}

/*
 * One read of a vmm-gfx's socket: a message and up to two descriptors,
 * close-on-exec; a third the kernel closes.  A message cut, or its
 * descriptors cut, reads as broken: -2, the descriptors that came
 * closed.  The read's length, 0 at a hang-up, -1 none waiting.
 */
static ssize_t
gfx_recv(int fd, uint8_t *buf, size_t len, int *fds, int *nfd)
{
	ssize_t	n;

	n = net_fds_recv(fd, buf, len, fds, nfd,
	    MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return (-1);
	if (n < 0 && (errno == EPROTO || errno == EINVAL))
		return (-2);
	return (n < 0 ? 0 : n);
}

/*
 * The gfx VM's agent, the child PID 1 forks (guest_gfx_trunk): its cage
 * (gfx_agent_cage), then the trunk and each tag's vmm-gfx, polled
 * together, each read handed to gfxvm_agent.c and each answer written
 * whole on the trunk; a vmm-gfx asked of PID 1 on pid1, and ended there.
 * Any end of the trunk, or of PID 1, is its exit, and PID 1 powers off
 * on it.
 */
static void __attribute__((__noreturn__))
guest_gfx_agent(int fd, int pid1)
{
	static struct gfxvm_agent	a;
	static uint8_t			in[GFX_TRUNK_READ];
	static uint8_t			out[GFXVM_AGENT_ROOM(GFX_TRUNK_READ)];
	static uint8_t			gin[GFXVM_AGENT_GFX_READ];
	static uint8_t			gout[GFXVM_AGENT_GFX_ROOM];
	static int			ctx;
	static const struct gfxvm_agent_ops	ops = {
		&ctx, gfx_spawn, gfx_kill, gfx_send, gfx_close
	};
	struct pollfd			pfd[1 + GFXVM_SLOTS];
	size_t				nout;
	ssize_t				n;
	int				fds[2], nfd, i;

	ctx = pid1;
	guest_say(NULL);	/* its lines its own, not PID 1's */
	gfxvm_agent_init(&a, guest_say, &ops);
	if (gfx_agent_cage() != 0) {
		say_err("gfx: the agent's cage", errno);
		_exit(1);
	}
	guest_say("gfx: the agent reads the trunk\n");
	for (;;) {
		pfd[0].fd = fd;
		pfd[0].events = POLLIN;
		for (i = 0; i < GFXVM_SLOTS; i++) {
			pfd[1 + i].fd = a.slot[i].fd;
			pfd[1 + i].events = POLLIN;
		}
		for (i = 0; i < 1 + GFXVM_SLOTS; i++)
			pfd[i].revents = 0;
		if (ppoll(pfd, 1 + GFXVM_SLOTS, NULL, NULL) < 0) {
			if (errno == EINTR)
				continue;
			_exit(1);
		}
		for (i = 0; i < GFXVM_SLOTS; i++) {
			if (pfd[1 + i].revents == 0 ||
			    pfd[1 + i].fd != a.slot[i].fd)
				continue;
			n = gfx_recv(a.slot[i].fd, gin, sizeof(gin), fds, &nfd);
			if (n == -1)
				continue;
			if (gfxvm_agent_gfx(&a, (uint32_t)i + 1, gin,
			    n == -2 ? -1 : n, fds, nfd, gout, sizeof(gout),
			    &nout) != 0)
				_exit(1);
			gfx_put(fd, gout, nout);
		}
		if (pfd[0].revents == 0)
			continue;
		n = read(fd, in, sizeof(in));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			_exit(1);
		if (gfxvm_agent_feed(&a, in, (size_t)n, out, sizeof(out),
		    &nout) != 0) {
			guest_say("gfx: a record its VMM never writes\n");
			_exit(1);
		}
		gfx_put(fd, out, nout);
	}
}

/* The slots PID 1 killed and has not seen empty and removed yet. */
static int	gfx_killed[GFXVM_SLOTS];

/*
 * Each slot's console: its vmm-gfx's stderr a pipe PID 1 reads, each
 * line relayed as the compositor's are, under "[vmm-gfx N] ", within
 * GFX_LOG_BUDGET bytes a slot for the gfx VM's life.  Four slots'
 * budgets and PID 1's own lines stay well inside the VMM's SERIAL_BUDGET
 * (vmm/vmm.h), past which every byte is dropped, PID 1's verdicts
 * with them; and a client that makes its vmm-gfx talk spends only its
 * own slot's.
 */
#define GFX_LOG_BUDGET		(128UL * 1024)
#define GFX_LOG_PREFIX		"[vmm-gfx %u] "

struct gfx_log {
	int		fd;		/* the pipe's read end; -1 none */
	size_t		have;		/* bytes of a line held */
	unsigned long	budget;
	char		buf[LOG_LINE_MAX];
};
static struct gfx_log	gfx_logs[GFXVM_SLOTS];

/*
 * Slot's log read, its whole lines relayed; at its end, the rest of a
 * line relayed and the pipe closed.  last: nothing more will come, as
 * its jail is gone, so a read that would wait is its end too.
 */
static void
gfx_log_read(uint32_t slot, int last)
{
	struct gfx_log	*l = &gfx_logs[slot - 1];
	ssize_t		 n;

	if (l->fd == -1)
		return;
	(void)snprintf(log_prefix, sizeof(log_prefix), GFX_LOG_PREFIX, slot);
	log_prefix_len = strlen(log_prefix);
	n = read(l->fd, l->buf + l->have, sizeof(l->buf) - l->have);
	if (n > 0) {
		l->have += (size_t)n;
		relay_lines(l->buf, &l->have, &l->budget);
		return;
	}
	if (n < 0 && (errno == EINTR || (errno == EAGAIN && !last)))
		return;
	if (l->have > 0)
		relay_line(l->buf, l->have, &l->budget);
	l->have = 0;
	(void)close(l->fd);
	l->fd = -1;
}

/* Slot's log ended at its next vmm-gfx, its jail gone: what is left read. */
static void
gfx_log_end(uint32_t slot)
{
	while (gfx_logs[slot - 1].fd != -1)
		gfx_log_read(slot, 1);
}

/*
 * Slot's render node: the virtio-gpu device whose ACPI _UID is the
 * slot's, read through sysfs, never by the order the kernel found them
 * in.  virtio_gpu makes its DRM device a child of the virtio-mmio
 * platform device, so the node's device is that one, with the firmware
 * node beside it.  Its minor, or -1 when the gfx VM has none for the slot
 * (no -Y).
 */
static int
gfx_slot_node(uint32_t slot)
{
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX], uid[16], *end;
	int		 minor = -1;

	if ((d = opendir(GFX_DRM_CLASS)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL && minor < 0) {
		if (strncmp(de->d_name, "renderD", 7) != 0)
			continue;
		if (snprintf(dir, sizeof(dir), "%s/%s/device/firmware_node",
		    GFX_DRM_CLASS, de->d_name) >= (int)sizeof(dir) ||
		    sys_line(dir, "uid", uid, sizeof(uid)) != 0)
			continue;
		if (strtoul(uid, &end, 10) == GFXVM_SLOT_ACPI_UID(slot) &&
		    end != uid && *end == '\0')
			minor = atoi(de->d_name + 7);
	}
	(void)closedir(d);
	return (minor);
}

/*
 * The slot's node given to its uid, 0600, while its vmm-gfx lives, and
 * back to root at its end.  Back to root is no revoke: a killed vmm-gfx
 * still alive keeps its open node, but every holder of a slot's node is
 * that slot's one uid.  0, or -1 said.
 */
static int
gfx_node_own(int minor, uid_t uid)
{
	char	path[64], line[160];

	if (minor < 0)
		return (0);
	(void)snprintf(path, sizeof(path), "/dev/dri/renderD%d", minor);
	if (chown(path, uid, uid) != 0 || chmod(path, 0600) != 0) {
		(void)snprintf(line, sizeof(line), "gfx: %s: %s\n", path,
		    strerror(errno));
		guest_say(line);
		return (-1);
	}
	return (0);
}

/*
 * PID 1's answer to one request of the agent's (gfxvm_jail.h): a spawn
 * ends the slot's last jail first, then makes the vmm-gfx's socket pair
 * -- its end taking no descriptor, the agent's taking them -- and its
 * jail, and sends the agent's end back; a kill ends the slot's jail.
 * One byte back, 0 done.  -1 when the agent is gone, or asked what it
 * never asks.
 */
static int
gfx_serve(int s, int exe)
{
	static const char	*argv0 = "vmm-gfx";
	struct gfxvm_req	q;
	char			name[32];
	char			*argv[8];
	uint8_t			b = 1;
	pid_t			pid;
	int			sv[2] = { -1, -1 }, lp[2] = { -1, -1 }, off = 0;
	int			minor;
	int			sndbuf = GFX_AGENT_SNDBUF;
	ssize_t			n;

	n = recv(s, &q, sizeof(q), MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return (0);
	if (n != (ssize_t)sizeof(q) || q.slot < 1 || q.slot > GFXVM_SLOTS ||
	    (q.op != GFXVM_REQ_SPAWN && q.op != GFXVM_REQ_KILL))
		return (-1);
	/*
	 * A kill does not wait: the slot empties while the agent goes on,
	 * and PID 1's tick removes it (gfxvm_jail_reap), a killed slot
	 * alone.  A spawn waits for
	 * the slot's last jail to end, GFXVM_KILL_MS at most.
	 */
	if ((q.op == GFXVM_REQ_KILL ? gfxvm_jail_kill(GFXVM_CG_ROOT,
	    (int)q.slot) : gfxvm_jail_stop(GFXVM_CG_ROOT, (int)q.slot)) == 0)
		b = 0;
	minor = gfx_slot_node(q.slot);
	(void)gfx_node_own(minor, 0);
	gfx_killed[q.slot - 1] = q.op == GFXVM_REQ_KILL;
	if (q.op == GFXVM_REQ_SPAWN && b == 0) {
		b = 1;
		(void)snprintf(name, sizeof(name), "client-%u", q.tag);
		argv[0] = (char *)(uintptr_t)argv0;
		argv[1] = (char *)(uintptr_t)"-G";
		argv[2] = (char *)(uintptr_t)"venus";
		argv[3] = (char *)(uintptr_t)"-R";
		argv[4] = (char *)(uintptr_t)"3";
		argv[5] = (char *)(uintptr_t)"-n";
		argv[6] = name;
		argv[7] = NULL;
		/* The slot's last log read to its end; a pipe for the next. */
		gfx_log_end(q.slot);
		if (exe >= 0 && pipe2(lp, O_CLOEXEC) == 0 &&
		    fcntl(lp[0], F_SETFL, O_NONBLOCK) == 0 &&
		    socketpair(AF_UNIX, SOCK_SEQPACKET |
		    SOCK_CLOEXEC, 0, sv) == 0 && setsockopt(sv[1], SOL_SOCKET,
		    SO_PASSRIGHTS, &off, sizeof(off)) == 0 &&
		    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUFFORCE, &sndbuf,
		    sizeof(sndbuf)) == 0 &&
		    gfx_node_own(minor, GFXVM_UID(q.slot)) == 0 &&
		    (pid = gfxvm_jail_start(GFXVM_CG_ROOT, (int)q.slot, q.ram,
		    q.cpu, exe, sv[1], lp[1], argv, minor)) > 0)
			b = 0;
		if (sv[1] != -1)
			(void)close(sv[1]);
		if (lp[1] != -1)
			(void)close(lp[1]);
		if (b == 0)
			gfx_logs[q.slot - 1].fd = lp[0];
		else if (lp[0] != -1)
			(void)close(lp[0]);
		if (b != 0)
			(void)gfx_node_own(minor, 0);
	}
	n = net_fds_send(s, &b, 1, &sv[0], b == 0 && sv[0] != -1,
	    MSG_NOSIGNAL);
	if (sv[0] != -1)
		(void)close(sv[0]);
	return (n == 1 ? 0 : -1);
}

/*
 * dev.vm's input nodes, its USB input devices' (dev_agent_input_node):
 * opened at their add, closed at their remove or when a read fails; one
 * past DEV_INPUTS said and not read.
 */
#define DEV_INPUTS	16
static struct {
	int	fd;		/* -1: none */
	char	node[32];
} dev_in[DEV_INPUTS];

static void
dev_input_uevent(const char *buf, size_t n)
{
	char	node[sizeof(dev_in[0].node)];
	int	i, r;

	if ((r = dev_agent_input_node(buf, n, node, sizeof(node))) == 0)
		return;
	for (i = 0; i < DEV_INPUTS; i++) {
		if (r == 2 && dev_in[i].fd >= 0 &&
		    strcmp(dev_in[i].node, node) == 0) {
			(void)close(dev_in[i].fd);
			dev_in[i].fd = -1;
			return;
		}
		if (r == 1 && dev_in[i].fd < 0) {
			if ((dev_in[i].fd = open(node, O_RDONLY | O_NONBLOCK |
			    O_CLOEXEC)) < 0)
				say_err(node, errno);
			else
				(void)strlcpy(dev_in[i].node, node,
				    sizeof(dev_in[i].node));
			return;
		}
	}
	if (r == 1)
		guest_say("dev: input nodes full: one not read\n");
}

/*
 * Input node i's events on the bus, an INPUT at each frame's end or full,
 * what is left at the read's end: a frame split across reads is the
 * compositor's to join.  0, or -1 when the bus failed.  A node that
 * fails its read is closed: its device is gone.
 */
static int
dev_input_read(int i, struct bus_conn *bus)
{
	static struct bus_msg	out;
	struct input_event	ev[64];
	ssize_t			n;
	size_t			k;

	if ((n = read(dev_in[i].fd, ev, sizeof(ev))) <= 0) {
		if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
			(void)close(dev_in[i].fd);
			dev_in[i].fd = -1;
		}
		return (0);
	}
	dev_agent_input_init(&out);
	for (k = 0; k < (size_t)n / sizeof(ev[0]); k++)
		if (dev_agent_input_add(&out, ev[k].type, ev[k].code,
		    ev[k].value) == 1) {
			if (bus_conn_send(bus, &out) != 0)
				return (-1);
			dev_agent_input_init(&out);
		}
	if (out.u.dev_input.n > 0 && bus_conn_send(bus, &out) != 0)
		return (-1);
	return (0);
}

/*
 * dev.vm's links, by index, 0 none: its switch port, the VMM's
 * virtio-net, and the one USB adapter whose frames go through it, each
 * redirected whole to the other (nl_redirect), both up and promiscuous.
 * A second adapter is said and left down: two would join two LANs.
 */
static struct {
	int	port;
	int	nic;
} dev_net;

/* Link l, new or changed, or gone; its requests over rt. */
static void
dev_link(int rt, const struct nl_link *l, int gone)
{
	const unsigned int	on = IFF_UP | IFF_PROMISC;
	char			line[96];

	if (gone) {
		if (l->index == dev_net.nic) {
			dev_net.nic = 0;
			(void)snprintf(line, sizeof(line), "dev: %s: the "
			    "adapter gone\n", l->name);
			guest_say(line);
		}
		return;
	}
	if (l->index == dev_net.port || l->index == dev_net.nic)
		return;
	switch (dev_agent_link("/sys", l->name)) {
	case DEV_LINK_PORT:
		if (dev_net.port == 0)
			dev_net.port = l->index;
		return;
	case DEV_LINK_USB:
		break;
	default:
		return;
	}
	if (dev_net.port == 0 || dev_net.nic != 0) {
		(void)snprintf(line, sizeof(line), "dev: %s: an adapter not "
		    "used: %s\n", l->name, dev_net.port == 0 ? "no port" :
		    "one is used");
		guest_say(line);
		return;
	}
	if (nl_redirect(rt, l->index, dev_net.port) != 0 ||
	    nl_redirect(rt, dev_net.port, l->index) != 0 ||
	    nl_link_flags(rt, dev_net.port, on, on) != 0 ||
	    nl_link_flags(rt, l->index, on, on) != 0) {
		say_err("dev: the adapter's redirect", errno);
		return;
	}
	dev_net.nic = l->index;
	(void)snprintf(line, sizeof(line), "dev: %s: the adapter, its frames "
	    "through the port\n", l->name);
	guest_say(line);
}

/*
 * The adapter's state to the compositor (DEV_LINK), when it changed since
 * the last said: its MAC, carrier and speed, or zeros with none.  0, or
 * -1 when the bus failed.
 */
static int
dev_link_say(struct bus_conn *bus)
{
	static struct bus_dev_link	said;
	static int			once;
	struct bus_msg			out;
	struct nl_link			l;
	int				have;

	if (bus->peer_minor < BUS_MINOR_DEV_LINK)
		return (0);
	have = dev_net.nic != 0 && nl_link_get(NULL, dev_net.nic, &l) == 0;
	memset(&out, 0, sizeof(out));
	dev_agent_link_rec("/sys", have ? l.name : NULL, have ? l.own : NULL,
	    have && (l.flags & IFF_UP) != 0 && l.carrier == 1,
	    &out.u.dev_link);
	if (once && memcmp(&out.u.dev_link, &said, sizeof(said)) == 0)
		return (0);
	once = 1;
	said = out.u.dev_link;
	out.hdr.type = BUS_MSG_DEV_LINK;
	out.hdr.len = sizeof(out.u.dev_link);
	return (bus_conn_send(bus, &out));
}

/* Every link sysfs has, as dev_link: at the start, and after an overrun. */
static void
dev_link_walk(int rt)
{
	struct nl_link	 l;
	struct dirent	*e;
	DIR		*d;

	/* An adapter whose end went in the overrun: none. */
	if (dev_net.nic != 0 && nl_link_get(NULL, dev_net.nic, &l) != 0)
		dev_net.nic = 0;
	if ((d = opendir("/sys/class/net")) == NULL) {
		say_err("dev: /sys/class/net", errno);
		return;
	}
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.' && nl_link_get(e->d_name, 0, &l) == 0)
			dev_link(rt, &l, 0);
	(void)closedir(d);
}

/* The link group's messages on lfd, as dev_link. */
static void
dev_link_read(int lfd, int rt)
{
	static char		 buf[8192];
	const struct nlmsghdr	*h;
	struct nl_link		 l;
	ssize_t			 n;
	size_t			 left;

	while ((n = recv(lfd, buf, sizeof(buf), MSG_DONTWAIT)) != 0) {
		if (n < 0) {
			if (errno == ENOBUFS)
				dev_link_walk(rt);	/* some lost */
			else if (errno != EINTR)
				return;
			continue;
		}
		left = (size_t)n;
		for (h = (const struct nlmsghdr *)buf; NLMSG_OK(h, left);
		    h = NLMSG_NEXT(h, left))
			if ((h->nlmsg_type == RTM_NEWLINK ||
			    h->nlmsg_type == RTM_DELLINK) &&
			    nl_link_parse(h, &l) == 0)
				dev_link(rt, &l, h->nlmsg_type == RTM_DELLINK);
	}
}

/*
 * The device VM's role (swm_dev=usb, which only -O writes): its kernel held
 * to what dev.vm is given -- no modules, and no USB device authorized at its
 * arrival on any of the controllers' root hubs, nor an interface of one,
 * read back from sysfs as 0 --
 * then its bus, on which the compositor's handshake comes first, each device
 * said (dev_agent.h) and each AUTH carried out.  The kernel's uevents are
 * heard before the walk, so no device comes unsaid between them; one said
 * twice the compositor takes as its state.  The policy is the dom0's: dev.vm
 * binds nothing it was not told to.  The input nodes of the devices it was
 * told to bind are read, their events on the bus (dev_input_read).  A
 * network adapter it was told to bind has its frames redirected through
 * the switch port and back (dev_link), the links' changes heard as the
 * uevents are, before the walk, and its carrier, MAC and speed said at
 * each change (dev_link_say).  PID 1
 * reaps, and powers off on anything that fails, the bus's end too.  No user,
 * no share, no compositor of its own.
 */
static void __attribute__((__noreturn__))
guest_dev_usb(void)
{
	static struct bus_msg	 in, out;
	static char		 ev[8192];
	struct sockaddr_nl	 sa;
	struct sockaddr_nl	 la;
	struct bus_conn		 bus;
	struct pollfd		 pfd[3 + DEV_INPUTS];
	struct dirent		*e;
	DIR			*d;
	socklen_t		 salen;
	ssize_t			 n;
	char			 p[PATH_MAX], q[PATH_MAX], v[16], line[96];
	int			 hubs = 0, devs = 0, st, fd, ufd, lfd, rt, rc;
	int			 i;

	if (access("/proc/modules", F_OK) == 0) {
		guest_say("dev: a kernel with modules\n");
		guest_halt(RB_POWER_OFF);
	}
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = 1;			/* the kernel's uevent group */
	if (mount_one("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL, 0555) != 0 ||
	    (ufd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC,
	    NETLINK_KOBJECT_UEVENT)) < 0 ||
	    bind(ufd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    (d = opendir("/sys/bus/usb/devices")) == NULL) {
		say_err("dev: /sys/bus/usb/devices and its uevents", errno);
		guest_halt(RB_POWER_OFF);
	}
	/* The links' changes, heard before the walk, as the uevents. */
	memset(&la, 0, sizeof(la));
	la.nl_family = AF_NETLINK;
	la.nl_groups = RTMGRP_LINK;
	if ((lfd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) < 0 || bind(lfd, (struct sockaddr *)&la,
	    sizeof(la)) != 0 || (rt = socket(AF_NETLINK, SOCK_RAW |
	    SOCK_CLOEXEC, NETLINK_ROUTE)) < 0) {
		say_err("dev: the links", errno);
		guest_halt(RB_POWER_OFF);
	}
	dev_link_walk(rt);
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, "usb", 3) == 0) {
			/*
			 * A root hub: its devices wait for dom0's word, their
			 * interfaces for the agent's.
			 */
			if (snprintf(p, sizeof(p), "/sys/bus/usb/devices/%s",
			    e->d_name) >= (int)sizeof(p) ||
			    sys_line(p, "authorized_default", v,
			    sizeof(v)) != 0 || strcmp(v, "0") != 0 ||
			    snprintf(q, sizeof(q), "%s/interface_authorized_"
			    "default", p) >= (int)sizeof(q) ||
			    sys_put(q, "0") != 0 || sys_line(p,
			    "interface_authorized_default", v,
			    sizeof(v)) != 0 || strcmp(v, "0") != 0) {
				guest_say("dev: a root hub authorizes its "
				    "devices\n");
				guest_halt(RB_POWER_OFF);
			}
			hubs++;
		} else if (sys_usb_port_ok(e->d_name))
			devs++;
	}
	if (hubs == 0) {
		guest_say("dev: no root hub\n");
		guest_halt(RB_POWER_OFF);
	}
	/* Each xHCI has two root hubs: USB 2's and USB 3's. */
	(void)snprintf(line, sizeof(line), "dev: %d root hub(s), %d "
	    "device(s), authorization off\n", hubs, devs);
	guest_say(line);
	if ((fd = open_wire()) < 0) {
		guest_say("dev: no bus\n");
		guest_halt(RB_POWER_OFF);
	}
	bus_port_wait(fd, VPORT_TRIES, TICK_MS);
	bus_conn_init(&bus, fd, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&bus) != 0 ||
	    bus.peer_minor < BUS_MINOR_DEV) {
		guest_say("dev: no bus handshake\n");
		guest_halt(RB_POWER_OFF);
	}
	rewinddir(d);
	while ((e = readdir(d)) != NULL)
		if (dev_agent_usb("/sys", e->d_name, &out) == 0 &&
		    bus_conn_send(&bus, &out) != 0) {
			guest_say("dev: the bus ended\n");
			guest_halt(RB_POWER_OFF);
		}
	(void)closedir(d);
	if (dev_link_say(&bus) != 0) {
		guest_say("dev: the bus ended\n");
		guest_halt(RB_POWER_OFF);
	}
	guest_say("dev: on the bus\n");
	pfd[0].fd = fd;
	pfd[1].fd = ufd;
	pfd[2].fd = lfd;
	for (i = 0; i < DEV_INPUTS; i++)
		dev_in[i].fd = -1;
	for (;;) {
		for (i = 0; i < 3 + DEV_INPUTS; i++) {
			if (i >= 3)
				pfd[i].fd = dev_in[i - 3].fd;
			pfd[i].events = POLLIN;
			pfd[i].revents = 0;
		}
		if (poll(pfd, 3 + DEV_INPUTS, 1000) < 0 && errno != EINTR) {
			say_err("dev: poll", errno);
			guest_halt(RB_POWER_OFF);
		}
		while (waitpid(-1, &st, WNOHANG) > 0)
			continue;
		/* The kernel's alone: a sender of its own is not. */
		salen = sizeof(sa);
		if (pfd[1].revents != 0 && (n = recvfrom(ufd, ev, sizeof(ev),
		    MSG_DONTWAIT, (struct sockaddr *)&sa, &salen)) > 0 &&
		    sa.nl_pid == 0) {
			dev_input_uevent(ev, (size_t)n);
			if (dev_agent_uevent("/sys", ev, (size_t)n, &out) ==
			    1 && bus_conn_send(&bus, &out) != 0)
				break;
		}
		if (pfd[2].revents != 0) {
			dev_link_read(lfd, rt);
			if (dev_link_say(&bus) != 0)
				break;
		}
		for (i = 0; i < DEV_INPUTS; i++)
			if (pfd[3 + i].revents != 0 && dev_in[i].fd >= 0 &&
			    dev_input_read(i, &bus) != 0)
				break;
		if (i < DEV_INPUTS)
			break;
		if (pfd[0].revents == 0)
			continue;
		if (bus_conn_recv(&bus, &in) != 0)
			break;
		if ((rc = dev_agent_msg("/sys", &in, &out, guest_say)) < 0) {
			guest_say("dev: a message not dev.vm's\n");
			guest_halt(RB_POWER_OFF);
		}
		if (rc == 1 && bus_conn_send(&bus, &out) != 0)
			break;
	}
	guest_say("dev: the bus ended\n");
	guest_halt(RB_POWER_OFF);
}

/*
 * The gfx VM's role (swm_gfx=trunk, which only -W writes): its kernel
 * held to what the gfx VM is given -- no modules, and virtio-gpu's
 * virglhack read back from sysfs as 1, its counter that never reuses
 * a resource id -- then the cgroup of the jails, /vmm-gfx when the
 * image has one, its trunk, console port 2, which must come, then the
 * agent, forked and caged, which holds the trunk and asks PID 1 for
 * each vmm-gfx.  PID 1 makes and ends their jails, relays each one's
 * stderr on its slot's console (gfx_log_read), and reaps.  No user,
 * no share, no compositor, no bus of its own.  PID 1 powers off when
 * the agent ends, or when anything before it fails.
 */
static void __attribute__((__noreturn__))
guest_gfx_trunk(void)
{
	struct timespec	ts = { 0, 10 * 1000 * 1000 };
	struct pollfd	p[1 + GFXVM_SLOTS];
	char		line[64], hack[3];
	pid_t		pid, r;
	uint32_t	s;
	int		fd = -1, i, st, exe, ag[2];

	if (access("/proc/modules", F_OK) == 0) {
		guest_say("gfx: a kernel with modules\n");
		guest_halt(RB_POWER_OFF);
	}
	if (mount_one("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL, 0555) != 0 || (fd = open(GFX_VIRGLHACK,
	    O_RDONLY | O_CLOEXEC)) < 0 || read(fd, hack, sizeof(hack)) != 2 ||
	    memcmp(hack, "1\n", 2) != 0) {
		guest_say("gfx: virtio-gpu's virglhack not read back as 1\n");
		guest_halt(RB_POWER_OFF);
	}
	(void)close(fd);
	fd = -1;
	if (mount("cgroup2", "/sys/fs/cgroup", "cgroup2", MS_NOSUID |
	    MS_NODEV | MS_NOEXEC, NULL) != 0 ||
	    gfxvm_jail_init(GFXVM_CG_ROOT) != 0) {
		say_err("gfx: the cgroup of the jails", errno);
		guest_halt(RB_POWER_OFF);
	}
	if ((exe = open(GFX_VMM_GFX, O_PATH | O_CLOEXEC)) < 0)
		guest_say("gfx: no " GFX_VMM_GFX ": each client is ended\n");
	for (i = 0; i < GFX_TRUNK_WAIT_MS / 10 && fd < 0; i++) {
		if ((fd = open(GFX_TRUNK_PORT, O_RDWR | O_CLOEXEC)) < 0)
			(void)nanosleep(&ts, NULL);
	}
	if (fd < 0) {
		say_err("gfx: no trunk, " GFX_TRUNK_PORT, errno);
		guest_halt(RB_POWER_OFF);
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ag) != 0 ||
	    (pid = fork()) < 0) {
		say_err("gfx: the agent", errno);
		guest_halt(RB_POWER_OFF);
	}
	if (pid == 0) {
		(void)close(ag[0]);
		if (exe >= 0)
			(void)close(exe);
		guest_gfx_agent(fd, ag[1]);
	}
	(void)close(fd);
	(void)close(ag[1]);
	for (s = 0; s < GFXVM_SLOTS; s++) {
		gfx_logs[s].fd = -1;
		gfx_logs[s].budget = GFX_LOG_BUDGET;
	}
	st = -1;
	for (;;) {
		p[0].fd = ag[0];
		p[0].events = POLLIN;
		p[0].revents = 0;
		/* A slot with no log is -1: poll passes over it. */
		for (s = 0; s < GFXVM_SLOTS; s++) {
			p[1 + s].fd = gfx_logs[s].fd;
			p[1 + s].events = POLLIN;
			p[1 + s].revents = 0;
		}
		(void)poll(p, 1 + GFXVM_SLOTS, GFX_REAP_MS);
		for (s = 0; s < GFXVM_SLOTS; s++)
			if (p[1 + s].revents != 0)
				gfx_log_read(s + 1, 0);
		if ((p[0].revents & POLLIN) != 0 &&
		    gfx_serve(ag[0], exe) != 0)
			break;
		/*
		 * Every child: the agent, and each jail's first process,
		 * whose exit is said: a jail that failed its steps exits
		 * GFXVM_JAIL_EXIT_*.  Then each slot that has emptied.
		 */
		while ((r = waitpid(-1, &i, WNOHANG)) > 0) {
			if (r == pid) {
				st = i;
				continue;
			}
			(void)snprintf(line, sizeof(line), "gfx: a jail "
			    "ended: %s %d\n", WIFEXITED(i) ? "status" :
			    "signal", WIFEXITED(i) ? WEXITSTATUS(i) :
			    WTERMSIG(i));
			guest_say(line);
		}
		for (r = 1; r <= GFXVM_SLOTS; r++)
			if (gfx_killed[r - 1] &&
			    gfxvm_jail_reap(GFXVM_CG_ROOT, (int)r))
				gfx_killed[r - 1] = 0;
		if (st != -1 || (p[0].revents & (POLLHUP | POLLERR)) != 0)
			break;
	}
	for (s = 1; s <= GFXVM_SLOTS; s++)
		gfx_log_read(s, 1);
	if (st == -1)
		(void)waitpid(pid, &st, 0);
	if (st != -1 && WIFSIGNALED(st))
		(void)snprintf(line, sizeof(line), "gfx: the agent ended: "
		    "signal %d\n", WTERMSIG(st));
	else
		(void)snprintf(line, sizeof(line), "gfx: the agent ended: "
		    "status %d\n", st != -1 ? WEXITSTATUS(st) : -1);
	guest_say(line);
	guest_halt(RB_POWER_OFF);
}

void
guest_init(void)
{
	static char		cmdline[CMDLINE_MAX];
	struct guest_user	u;
	uint32_t		dns, ntp[NET_NTP_MAX];
	pid_t			pid;
	int			oldroot, switched, logp[2], fd, mesa, dri, gfx;
	int			fw, fwkept = 0, newroot, gnv, nv = 1, compute;
	int			probe = -1, mkfs, dsk;

	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	/*
	 * The kernel opened the console as our 0, 1 and 2, or none of
	 * them when it had no console yet.  Whichever is missing is the
	 * console now, or /dev/null: an fd we open later must never be
	 * one of them, or guest_say() would write into it.
	 */
	while ((fd = open("/dev/console", O_RDWR | O_NOCTTY)) >= 0 ||
	    (fd = open("/dev/null", O_RDWR)) >= 0)
		if (fd > STDERR_FILENO) {
			(void)close(fd);
			break;
		}

	guest_say("hello\n");

	/*
	 * Needs devtmpfs for /dev/vda and /dev/mem, procfs for the
	 * cmdline; modules before the root switch, since under a host
	 * kernel /dev/vda exists only once they are in, and NVIDIA's
	 * once the archive that goes with the GPU is seen.  The root
	 * switch moves both along; the window and the wire are opened on
	 * the moved ones.  A namespace half-switched is not served on.
	 */
	(void)mount("proc", "/proc", "proc", 0, NULL);
	guest_debug_knobs();
	modules_load(MODULES_LIST);
	cmdline_read(cmdline, sizeof(cmdline));
	memset(&u, 0, sizeof(u));
	user_parse(cmdline, &u, 1);

	/*
	 * The gfx VM has no disk and no Mesa of its own to keep: its
	 * root is its initramfs, and it does not wait for a disk to come.
	 */
	gfx = gfx_role_cmdline(cmdline);
	/* The device VM has neither: its devices are the controllers'. */
	switch (dev_role_cmdline(cmdline)) {
	case DEV_ROLE_NONE:
		break;
	case DEV_ROLE_USB:
		guest_dev_usb();
		/* NOTREACHED */
	default:
		guest_say("dev: a bad swm_dev, or beside another's word\n");
		guest_halt(RB_POWER_OFF);
	}
	/* The disk VM has no root of its own: its disk is the hot-plug one. */
	if ((dsk = disk_role_cmdline(cmdline)) < 0) {
		guest_say("disk: a bad swm_disk, or beside another's word\n");
		guest_halt(RB_POWER_OFF);
	}
	oldroot = gfx == GFX_ROLE_NONE ?
	    open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
	/*
	 * The guest's Mesa for the root's programs, when the VMM gave it
	 * and the device is native context's: held across the switch, as
	 * the initramfs it is in is unreachable after it.
	 */
	mesa = -1;
	if (oldroot >= 0) {
		dri = open("/dev/dri", O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC);
		mesa = gmesa_take(oldroot, dri);
		if (dri >= 0)
			(void)close(dri);
	}
	/*
	 * The GSP firmware, when the VMM gave it in place of the overlay:
	 * held across the switch as the overlay is, and bound over the
	 * root's own before the initramfs goes, for a driver that asks
	 * again after it.
	 */
	fw = oldroot >= 0 && mesa < 0 ? gfw_take(oldroot) : -1;
	/* With it, the compositor on NVIDIA's stack, held as the firmware. */
	gnv = fw >= 0 ? gnv_take(oldroot) : -1;
	/*
	 * And NVIDIA's kernel driver, the blob's modules, uvm's with it on
	 * the session's word; then no more.
	 */
	compute = fw >= 0 && gpu_cmdline_compute(cmdline);
	if (fw >= 0)
		modules_load(MODULES_GPU);
	if (compute) {
		modules_load(MODULES_COMPUTE);
		/* The compute proof, held as the compositor is. */
		probe = gnv_probe_take(oldroot);
	}
	modules_shut();
	/* The hot-plug disk's mkfs, held as the proof: never the volume's. */
	mkfs = oldroot >= 0 ? guest_take_file(oldroot, GUEST_MKFS,
	    "disk: no mkfs") : -1;
	switched = gfx == GFX_ROLE_NONE && dsk == DISK_ROLE_NONE ?
	    root_switch() : 0;
	if (switched < 0)
		guest_halt(RB_POWER_OFF);
	if (switched > 0 && fw >= 0 && (newroot = open("/", O_PATH |
	    O_DIRECTORY | O_CLOEXEC)) >= 0) {
		/*
		 * Kept by the delete only when the bind holds it.  A root
		 * without NVIDIA's stack keeps its own firmware: nouveau's.
		 */
		if (gnv >= 0)
			nv = nv_libs();
		if (nv)
			fwkept = gfw_bind(fw, newroot) == 0;
		else
			(void)close(fw);
		(void)close(newroot);
	} else if (fw >= 0) {
		(void)close(fw);	/* served from the initramfs, in place */
	}
	if (switched > 0 && oldroot >= 0)
		initramfs_delete(oldroot, mesa >= 0 ? GMESA_DIR : fwkept ?
		    GFW_DIR : NULL);
	if (oldroot >= 0)
		(void)close(oldroot);

	if (runtime_mounts() != 0)
		guest_halt(RB_POWER_OFF);
	switch (gfx) {
	case GFX_ROLE_NONE:
		break;
	case GFX_ROLE_TRUNK:
		guest_gfx_trunk();
		/* NOTREACHED */
	default:
		guest_say("gfx: a bad swm_gfx, or beside another's word\n");
		guest_halt(RB_POWER_OFF);
	}
	switch (net_role_cmdline(cmdline)) {
	case NET_ROLE_NONE:
		/*
		 * Only the trunk's VMM writes swm_dns, swm_ntp and swm_devvm,
		 * beside swm_net=trunk.
		 */
		if (net_dns_cmdline(cmdline, &dns) != 0) {
			guest_say("net: swm_dns without swm_net=trunk\n");
			guest_halt(RB_POWER_OFF);
		}
		if (net_ntp_cmdline(cmdline, ntp) != 0) {
			guest_say("net: swm_ntp without swm_net=trunk\n");
			guest_halt(RB_POWER_OFF);
		}
		if (net_devvm_cmdline(cmdline) != 0) {
			guest_say("net: swm_devvm without swm_net=trunk\n");
			guest_halt(RB_POWER_OFF);
		}
		break;
	case NET_ROLE_TRUNK:
		guest_net_trunk(cmdline);
		/* NOTREACHED */
	default:
		guest_say("net: an unknown swm_net role\n");
		guest_halt(RB_POWER_OFF);
	}
	/*
	 * The session's name as the hostname, before any program: a
	 * browser's profile lock names it, and one the next boot sees
	 * as another computer's is never taken back.
	 */
	if (sethostname(u.name, strlen(u.name)) != 0)
		say_err("hostname", errno);
	share_mount(cmdline);
	user_places(&u);
	/* A lock a killed browser left, while nothing runs to hold one. */
	if ((fd = open(u.home, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) >= 0) {
		if (chromium_unlock(fd) > 0)
			guest_say("chromium: stale lock removed\n");
		(void)close(fd);
	}
	if (gnv >= 0 && !nv)
		gnv = nouveau_ready(gnv);
	gpu_node(&u);
	if (mesa >= 0)
		mesa_bind(mesa);
	if (gnv >= 0 && nv)
		gnv = nv_ready(gnv, &u, compute);

	/* Lift the fd/process ceilings before the compositor and its apps
	 * are forked, so they inherit an init's headroom, not PID 1's floor. */
	guest_raise_limits();

	/* Give the session uid a passwd record, for the bus and the
	 * guest's programs; /run is the tmpfs runtime_mounts made. */
	session_user_ensure(u.uid, u.gid, u.name, NULL, NULL);
	/* The share's other sessions, by name, and its group. */
	if (u.share_gid != 0)
		session_share_names(u.share_peers, u.share_gid, u.uid);
	/*
	 * The resolver after the user's /run places, the passwd copies and the
	 * runtime directory -- a link into one is refused -- and before the
	 * volume's first code on guest-std, the bus.  The bus's /run/dbus
	 * comes after, the user's: the compositor starts the bus as the user
	 * (guest_compositor).
	 */
	resolv_place(cmdline);
	if (session_dbus_dir(u.uid, u.gid) != 0)
		say_err("dbus: /run/dbus", errno);

	/* The quiesce's port, PID 1's alone: open before the child is. */
	if (guest_qz_open(mkfs, &u, dsk == DISK_ROLE_FUSE) != 0)
		guest_say("quiesce: no port, the points crash-consistent\n");
	/* The disk VM runs nothing but its quiesce, which serves the disk. */
	if (dsk == DISK_ROLE_FUSE) {
		guest_qz_start();
		for (;;)
			(void)pause();
	}
	if (pipe2(logp, O_CLOEXEC) != 0) {
		say_err("log pipe", errno);
		guest_halt(RB_POWER_OFF);
	}
	pid = fork();
	if (pid < 0) {
		say_err("fork", errno);
		guest_halt(RB_POWER_OFF);
	}
	if (pid == 0) {
		(void)close(logp[0]);
		child_exec(&u, logp[1], gnv);
		/* NOTREACHED */
	}
	(void)close(logp[1]);
	guest_qz_start();
	if (gnv >= 0)
		(void)close(gnv);
	/* A probe with no compositor on NVIDIA's stack has no driver to probe. */
	if (gnv < 0 && probe >= 0) {
		(void)close(probe);
		probe = -1;
	}
	guest_serve(pid, logp[0], &u, probe);
}

/*
 * The compositor's side, in the exec'd child, still root: everything
 * the compositor holds is opened here, and the privilege that opened
 * it dropped before main() gets it back.  The mapping survives the
 * drop; the descriptors are the process's; nothing below can be
 * reopened by name once the identity is the user's, which is the
 * point.  Only PID 1 starts a compositor this way.
 */
void
guest_compositor(struct guest_wire *gw)
{
	static char		cmdline[CMDLINE_MAX];
	struct guest_user	u;
	int			fd;

	memset(gw, 0, sizeof(*gw));
	gw->fd = -1;
	if (getppid() != 1 || getuid() != 0) {
		guest_say("-g is the guest's: its init starts the compositor\n");
		_exit(1);
	}
	cmdline_read(cmdline, sizeof(cmdline));
	memset(&u, 0, sizeof(u));
	user_parse(cmdline, &u, 0);

	fb_open(cmdline, gw);

	if ((fd = open_wire()) < 0) {
		/* No bus: nothing to serve, and PID 1 powers off. */
		wire_report();
		_exit(0);
	}

	/* Orphans of what the compositor runs come to it, not to PID 1. */
	if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0)
		say_err("subreaper", errno);

	/*
	 * The drop, then no way back: no new privileges however the
	 * volume's files are marked, and not dumpable, so nothing at the
	 * same uid can read this process's memory or descriptors — the
	 * kernel does that on a uid change already; said here so it
	 * stays true whatever a distro kernel or a later change does.
	 */
	if (guest_user_become(&u) != 0)
		_exit(1);
	/*
	 * The guest's system bus, the user's: its uid, no capability and
	 * no_new_privs, as a container's.  Not its filter: the compositor
	 * installs that once its backend is up (main.c); a container's
	 * bus starts under the app's.
	 */
	session_dbus_system_start();

	bus_port_wait(fd, VPORT_TRIES, TICK_MS);
	guest_say("wire ready\n");
	gw->fd = fd;
}
