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
 * privsep — single-binary privilege separation.
 *
 * OpenSSH/OpenNTPD model: one binary, fork early, parent keeps root
 * as the session monitor, child drops to real uid/gid and runs the
 * compositor.  The monitor handles CREATE/DESTROY requests over a
 * socketpair and does all privileged operations (namespaces, cgroups,
 * mknod, pivot_root) via session_launch().
 *
 * The monitor is the ONLY code that retains root.  Keep it small,
 * auditable, and paranoid about its inputs.
 */

#define _GNU_SOURCE

#include "lib/libsession/privsep.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/seat.h"
#include "lib/libsession/session.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/mon_async.h"
#include "lib/libsession/mon_gfx.h"
#include "lib/libsession/mon_gfxvm.h"
#include "lib/libsession/mon_screen.h"
#include "lib/libsession/mon_hang.h"
#include "lib/libsession/mon_log.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_tm.h"
#include "lib/libsession/mon_scrub.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/monitor_keys.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_trunk.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_tap.h"	/* NET_TAP_PREFIX, net_carrier_line */
#include "lib/libsession/net_uplink.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/swap_part.h"
#include "lib/libsession/sysfs.h"
#include "lib/libsession/world_mark.h"
#include "lib/libkeys/keys.h"
#include "lib/libdigest/sha256.h"

#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <pwd.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/strl.h"
#include "lib/libcompat/timingsafe.h"
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>	/* makedev: a render node */
#include <sys/syscall.h>
#include <sys/timex.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#include <arpa/inet.h>		/* ntohl: a lease's rules */
#ifdef __linux__
#include <linux/capability.h>
#include <linux/fs.h>		/* BLKGETSIZE64: the swap's size */
#include <linux/if_tun.h>
#include <linux/netlink.h>
#endif

/* Maximum timeout for DESTROY requests (30 seconds). */
#define MONITOR_TIMEOUT_MAX_MS	30000

/* Monitor-side session tracking. */
struct monitor_session {
	char		name[SESSION_NAME_MAX];
	pid_t		child_pid;
	uid_t		uid;		/* session_uid, for the uniqueness check */
	int		kind;		/* SESSION_KIND_*: names its end */
	int		nat;		/* a nat NIC: flushed at its end */
	int		active;
	int		lock_fd;	/* a template's monitor lock + dirty guard; -1 = none */
	/*
	 * A switch session's port: the pair's switch end, held for the
	 * session's life so it outlives a restart of the net VM's VMM
	 * (doc/open-questions.html #open-netvm); -1 = none.  The client end
	 * is the VMM's alone.  The monitor never polls it or looks at a
	 * frame: a frame the guest sends must never wake root.  A container's
	 * port is its tap, sent only once it is seen in the
	 * container's netns (tap_moved, monitor_tap_ready).
	 */
	int		port;
	int		tap;
	int		tap_moved;
	int		reach;		/* the port's SESSION_REACH_* */
	/*
	 * Released, but its port's tag not yet dropped by the net VM:
	 * the slot is not free, and port stays open, until the DROPPED, or
	 * the reap of the trunk that held it (monitor_held_free).
	 */
	int		held;
	/*
	 * The layer-2 dm-crypt mapping for an encrypted session image.  The
	 * MONITOR owns it: the mapping is host-global kernel state that outlives
	 * the session's namespaced children, so it must be torn down here,
	 * unconditionally, on session exit -- a crashed world must not strand a
	 * live decrypted mapping a later decoy/rescue boot could read.
	 * have_dc gates dc: dmcrypt_close on a zeroed handle would close fd 0.
	 */
	int		have_dc;
	struct dmcrypt	dc;
	/* The world's home image, mapped the same way (session_home). */
	int		have_dc_home;
	struct dmcrypt	dc_home;
	/* The hour a point of its home was last tried (monitor_points_tick). */
	time_t		pt_hour;
	time_t		pt_newest;	/* the newest point at the boot, 0 */
	int		pt_newest_known;
	/*
	 * A VM's vmm-gfx on a 3D path (mon_gfx.h): its pid, its end pipe's
	 * read end, whether the monitor killed it, and whether for the pipe's
	 * event.  The slot is free only once it is reaped too.
	 */
	struct mon_gfx	gfx;
	/*
	 * Its launches' standard error through the monitor (mon_log.h):
	 * the session's own, and its vmm-gfx's.  -1 none.
	 */
	struct mon_log	out;
	struct mon_log	gfx_out;
	/* Its GPU hangs (mon_hang.h): zeroed with the slot at each launch. */
	struct mon_hang_tally	hangs;
	/*
	 * The box's GPU its VMM was given whole, its index + 1, 0 none (a
	 * zeroed slot has none).  Such a VM is never
	 * waited on: its VMM's exit runs VFIO's close reset, which can wait
	 * 60 s.  A destroy sends SIGTERM at gpu_term_at and SIGKILL at
	 * gpu_kill_at (ms, 0 done) from the loop, and its reap gives the GPU
	 * back (monitor_vm_gpu_end); gpu_sig is the last signal sent.
	 */
	int		gpu;
	int		gpu_destroy;
	int		gpu_sig;
	uint64_t	gpu_term_at;
	uint64_t	gpu_kill_at;
};

int				privsep_monitor_fd = -1;
int				privsep_sync_fd = -1;
int				privsep_async_fd = -1;

/*
 * The screen-unlock brute-force throttle.  It lives here, in the root
 * monitor, because the compositor it defends against is the caller: a
 * consecutive-deny count and the CLOCK_MONOTONIC time before which the
 * next attempt is denied without running bcrypt (handle_screen_verify).
 * The monitor loop is single-threaded, so it never sleeps to throttle.
 */
#define SCREEN_THROTTLE_FIRST_S	1	/* the window after the first deny */
#define SCREEN_THROTTLE_MAX_S	60	/* doubling stops here */
static unsigned int		screen_fails;
static struct timespec		screen_notbefore;
/*
 * Runtime USB hotplug, off by default (the appliance's BadUSB defense).  Set by
 * the compositor from allow_hotplug in dom0.conf BEFORE privsep_init(), so the
 * root monitor -- the only process with CAP_NET_ADMIN -- knows whether to run
 * the uevent relay below.  Fail closed: anything but an explicit 1 leaves it 0.
 */
int				privsep_allow_hotplug;
int				privsep_byol;


/*
 * Compositor identity — saved before fork, used by the monitor
 * to force run_uid/run_gid on CREATE requests.  A compromised
 * compositor must not choose what identity runs in the container.
 */
static uid_t			monitor_compositor_uid;
static gid_t			monitor_compositor_gid;

static struct monitor_session	msessions[MONITOR_MAX_SESSIONS];
/*
 * The sessions, a bit by their slot, whose sources the screen's last
 * SCENEs held (SCREEN_SCENE): counted at each end of the screen.
 */
static uint64_t			monitor_screen_in_scene;

/*
 * GPU hang blame (doc/design-gpu-blame.md; mon_hang.h): the monitor's own
 * reader on /dev/kmsg, from the end at the loop's start; the join's
 * waiting records; the reaped vmm-gfx pids and the ends that excuse an H
 * with no pid; dom0's and no one's hangs, and the trip, whose flag is
 * never cleared while the monitor runs.
 */
static int			monitor_hang_fd = -1;
static struct mon_hang_join	monitor_hang_join;
static struct mon_hang_grace	monitor_hang_grace;
static struct mon_hang_ends	monitor_hang_ends;
static struct mon_hang_trip	monitor_hang_trip;
/*
 * F9's record of this boot's hangs (helper.h): the counts, the last
 * HELPER_HANGS_LAST, the records lost, the full resets; and the run-time
 * gate (doc/design-gpu-blame.md, "Turning the shared paths on"), its
 * reason, and whether the trip was a wedge.
 */
static struct helper_gpu_hangs	monitor_hang_book;
static int			monitor_hang_gate_ok;
static int			monitor_hang_wedged;
static void			monitor_hang_gate(void);
_Static_assert(NET_NAT_CLIENTS == MONITOR_MAX_SESSIONS,
    "the conntrack table is sized for every session a client");

/* dom0_net = dhcp in dom0.conf; see privsep.h.  Default 0. */
int				privsep_dhcp;

/* rescue in dom0.conf; see privsep.h.  Default "". */
_Static_assert(PRIVSEP_RESCUE_MAX == SESSION_NAME_MAX,
    "the rescue session's name is a session name");
char				privsep_rescue[PRIVSEP_RESCUE_MAX];

/* points in dom0.conf; see privsep.h.  Default on. */
int				privsep_points = 1;

/* The sessions' pins; see privsep.h.  Unarmed by default. */
_Static_assert(SESSION_PINS_MAX == MONITOR_MAX_SESSIONS,
    "a pin for every session the monitor runs");
struct session_pins		privsep_pins;

/* net_uplink in the config; see privsep.h.  "" for none. */
char				privsep_uplink[IFNAMSIZ];
const char			*privsep_uplink_conf;
dev_t				privsep_uplink_dev;
ino_t				privsep_uplink_ino;

/* net_dns in the config; see privsep.h. */
uint32_t			privsep_dns;
int				privsep_dns_bad;

/* net_ntp in the config; see privsep.h. */
struct privsep_ntp		privsep_ntp;

/*
 * The dom0's DHCP engine (monitor_dhcp_tick).  File scope: reap_sessions
 * reaps the engine too, and says how it ended.
 */
static struct net_dhcp		monitor_dhcp = { .fd = -1, .pid = -1 };
static int			monitor_dhcp_on;	/* dom0_net dhcp, PID 1 */
static int			monitor_nat_nic;	/* a nat VM gets a tap */
static int			monitor_dhcp_closed;	/* uplink closed */
static int			monitor_dhcp_maxidx;	/* 0: any NIC */
static unsigned int		monitor_dhcp_fails;	/* ends, no lease */
static long long		monitor_dhcp_start_ms, monitor_dhcp_next_ms;
static long long		monitor_dhcp_link_ms;	/* the next link read */

/*
 * The net VM's trunk (monitor_trunk_tick, net_trunk.c): the monitor's own
 * child, as the DHCP engine is.  File scope: a session's release sends
 * its port's DEL, and reap_sessions reaps the trunk too.  The VMM is the
 * one in the monitor's own tree ("" when none: no trunk); off once the
 * monitor is going down.
 */
static struct net_trunk		monitor_trunk = { .pid = -1, .ctl = -1 };
static struct mon_log		monitor_trunk_out;	/* the VMM's stderr */
/*
 * The read ends of the last launch's pipe (monitor_launch): a vmm-gfx's,
 * and any other launch's.  Its caller takes them (monitor_out_take); -1
 * none.
 */
static int			monitor_out_main = -1, monitor_out_gfx = -1;
/*
 * The held GPUs' hand-off (mon_scrub.h, doc/design-gpu-handoff.md): one
 * GPU at a time.
 */
static struct mon_scrub		monitor_scrub = { .phase = MON_SCRUB_IDLE,
				    .child = -1, .ch = -1 };
/*
 * The gfx VM (mon_gfxvm.h, doc/design-gfx-vm.md): the monitor's own child,
 * its display backend, its slots' vmm-gfx beside it; its VMM's stderr and
 * each slot's vmm-gfx's.  mon_gfxvm_init at the loop's start, before any
 * session.
 */
static struct mon_gfxvm		monitor_gfxvm;
static struct mon_log		monitor_gfxvm_out;
static struct mon_log		monitor_gfxvm_slot_out[GFXVM_SLOTS];
/*
 * The screen VM (mon_screen.h, doc/design-gfx-all-vm.md): the monitor's
 * own child, its vmm-gfx beside it; its VMM's stderr and its vmm-gfx's;
 * its vmm-gfx's hangs, counted as a VM's.  mon_screen_init at the loop's
 * start.
 */
static struct mon_screen	monitor_screen;
static struct mon_log		monitor_screen_out;
static struct mon_log		monitor_screen_gfx_out;
static struct mon_hang_tally	monitor_screen_hangs;
/* /swmdata/gpu, the held GPUs' records and notes (gpu_rom.h); -1 none. */
static int			monitor_gpu_dir = -1;
static char			monitor_trunk_vmm[SESSION_PATH_MAX];
static int			monitor_trunk_off;
static uid_t			monitor_trunk_owner;	/* the operator */
/* A VM's vmm-gfx, in the monitor's own tree ("" when none). */
static char			monitor_gfx_bin[SESSION_PATH_MAX];
static int			monitor_stdout_sock;	/* saved stdout */
static int			monitor_stderr_sock;	/* fd 2 */
static int			monitor_uplink = -1;	/* net_uplink.h */
static struct net_carrier_line	monitor_carrier;	/* its line */
/*
 * The uplink taken again: its pin and the watch's book; a take on
 * the tick, not waited for -- its answer's end in the loop's poll, due by
 * by_ms; the last CLOCK_BOOTTIME less
 * CLOCK_MONOTONIC, for a resume; and when each uplink alert was last said,
 * at most one a minute.
 */
static struct net_trunk_uplink	monitor_upl;
static struct {
	int		ch;		/* the answer's end; -1: none */
	pid_t		pid;		/* the child; -1: reaped */
	char		name[IFNAMSIZ];
	uint64_t	by_ms;
} monitor_take = { -1, -1, "", 0 };
static int64_t			monitor_boot_gap = -1;
#define MONITOR_UPL_ALERTS	4		/* 5/1 .. 5/4 */
static uint64_t			monitor_upl_said[MONITOR_UPL_ALERTS];
#define MONITOR_LINKS_MAX	64
#define MONITOR_UPL_QUIET_MS	60000

/*
 * dom0's clock (net_time.h): the rules' state, and swmdata's
 * directory, where the floor lives (PID 1 only, -1 none).
 */
static struct net_time		monitor_time;
static int			monitor_time_dir = -1;
static int			monitor_time_init;	/* the box's init */
static int			monitor_time_synced;	/* net time taken */
static long long		monitor_time_floor_ms;	/* last written */
#define MONITOR_TIME_FLOOR_MS	(3600LL * 1000)		/* hourly */

/* The log's home on swmdata, and the crash's mark (monitor_boot_log_open). */
#define MONITOR_BOOT_LOG_DIR	SESSION_SWMDATA_ROOT "/log"
#define MONITOR_BOOT_LOGS	5

/* The async channel's monitor end (mon_async.h): the alerts, droppable. */
static struct mon_async		monitor_alerts = { .fd = -1 };

static void	monitor_trunk_kill(const char *why);
static int	monitor_gfxvm_reaped(pid_t pid, int status);
static void	monitor_gfxvm_stop(void);
static int	monitor_screen_reaped(pid_t pid, int status);
static void	monitor_screen_stop(void);
static void	monitor_gfxvm_end(const char *why);
static int	monitor_trunk_can_run(void);
static void	monitor_gfx_find(void);
static void	monitor_upl_alert(uint32_t code);

/*
 * The trunk's VMM, or a VM's vmm-gfx, is a file the operator's tree may
 * be trusted with -- the rule its verifier marker is held to
 * (session_tree_file_ok) -- and one its own uid can run (S_IXOTH: the
 * trunk runs as NET_TRUNK_UID, vmm-gfx as a uid of its slot, where the
 * monitor's root passes any x bit), checked when it is found and again
 * before each start: the process that holds every port, or a VM's GPU,
 * never runs a binary another uid could have put there, and a candidate
 * that cannot run does not hide one that can.  The path that failed goes
 * in bad.
 */
static int
monitor_tree_bin_ok(const char *path, char *bad, size_t badlen)
{
	return (session_tree_file_ok(path, monitor_trunk_owner, S_IXOTH, bad,
	    badlen));
}

/* A slot's port tag: the slot + 1, as the net VM plans it (net_tap.h). */
static uint32_t
monitor_slot_tag(const struct monitor_session *ms)
{
	return ((uint32_t)(ms - msessions) + 1);
}

static long long
monitor_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * A session's line onto the monitor's own standard error, whole, in one
 * write: the kernel's log on dom0 (bin/swm-wl/main.c), one record a line.
 */
static void
monitor_out_line(void *arg, const char *line, size_t len)
{
	(void)arg;
	(void)write(STDERR_FILENO, line, len);
}

/* The launch's read end *fd into l, under name; *fd -1 after. */
static void
monitor_out_take(struct mon_log *l, int *fd, const char *name)
{
	if (*fd >= 0)
		mon_log_open(l, *fd, name, (uint64_t)monitor_now_ms(),
		    monitor_out_line, NULL);
	*fd = -1;
}

/* l's last lines out, its pipe closed. */
static void
monitor_out_close(struct mon_log *l)
{
	mon_log_close(l, (uint64_t)monitor_now_ms(), monitor_out_line, NULL);
}

/* ------------------------------------------------------------------ */
/* I/O helpers (monitor side)                                         */
/* ------------------------------------------------------------------ */

/*
 * Set by the VT signal handlers.  The kernel asks for the console
 * with a signal, and answering it involves talking to the client and
 * to DRM — neither of which belongs in signal context.  The handler
 * records that it happened; the loop does the work.
 */
static volatile sig_atomic_t	monitor_vt_release;
static volatile sig_atomic_t	monitor_vt_acquire;

static void
monitor_vt_relhandler(int sig)
{
	(void)sig;
	monitor_vt_release = 1;
}

static void
monitor_vt_acqhandler(int sig)
{
	(void)sig;
	monitor_vt_acquire = 1;
}

/* Set by the monitor's SIGTERM/SIGINT handler; see monitor_loop(). */
static volatile sig_atomic_t	monitor_quit;

/*
 * Read exactly n bytes.  Returns 0 on success, -1 on error/short.
 * A SIGTERM/SIGINT-interrupted read fails instead of retrying so a
 * compositor wedged mid-message cannot park the monitor past its
 * shutdown deadline — the caller's error path kills all sessions.
 */
static int
readn(int fd, void *buf, size_t n)
{
	uint8_t	*p;
	ssize_t	 nr;

	p = buf;
	while (n > 0) {
		nr = read(fd, p, n);
		if (nr < 0) {
			if (errno == EINTR) {
				if (monitor_quit)
					return (-1);
				continue;
			}
			return (-1);
		}
		if (nr == 0)
			return (-1);	/* EOF */
		p += nr;
		n -= (size_t)nr;
	}
	return (0);
}

/*
 * Write exactly n bytes.  Returns 0 on success, -1 on error.
 * Fails on a quit-interrupted write for the same reason readn()
 * does — a full socketpair must not park the monitor past its
 * shutdown deadline.
 */
static int
writen(int fd, const void *buf, size_t n)
{
	const uint8_t	*p;
	ssize_t		 nw;

	p = buf;
	while (n > 0) {
		nw = write(fd, p, n);
		if (nw < 0) {
			if (errno == EINTR) {
				if (monitor_quit)
					return (-1);
				continue;
			}
			return (-1);
		}
		p += nw;
		n -= (size_t)nw;
	}
	return (0);
}

/*
 * Send a helper_resp with its ancillary fds via SCM_RIGHTS: bus_fd, and
 * after it frame_fd, a VM's frame channel (doc/design-vm-frames.md,
 * its design).  If bus_fd < 0, no ancillary data is sent (error
 * response); if frame_fd < 0, bus_fd alone.
 *
 * The const cast on iov_base is intentional — sendmsg(2) never
 * writes through iov_base, but struct iovec declares it void *.
 */
static int
send_resp(int ctl_fd, const struct helper_resp *resp, int bus_fd,
    int frame_fd)
{
	struct iovec	iov;
	struct msghdr	mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(2 * sizeof(int))];
	} cmsg_buf;
	struct cmsghdr	*cp;
	size_t		 nfds;
	ssize_t		 n;
	int		 fds[2] = { bus_fd, frame_fd };

	iov.iov_base = (void *)resp;
	iov.iov_len = sizeof(*resp);

	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;

	if (bus_fd >= 0) {
		nfds = frame_fd >= 0 ? 2 : 1;
		memset(&cmsg_buf, 0, sizeof(cmsg_buf));
		cp = &cmsg_buf.align;
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN(nfds * sizeof(int));
		memcpy(CMSG_DATA(cp), fds, nfds * sizeof(int));
		mh.msg_control = cmsg_buf.buf;
		mh.msg_controllen = CMSG_SPACE(nfds * sizeof(int));
	}

	for (;;) {
		n = sendmsg(ctl_fd, &mh, 0);
		if (n >= 0)
			break;
		if (errno == EINTR)
			continue;
		return (-1);
	}
	return (n == (ssize_t)sizeof(*resp) ? 0 : -1);
}

/* Send an error response with a message string. */
static void
send_error(int ctl_fd, const char *msg)
{
	struct helper_resp	resp;
	size_t			 len;

	len = strlen(msg);
	if (len > HELPER_ERR_MAX)
		len = HELPER_ERR_MAX;

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = 1;
	resp.pid = -1;
	resp.errlen = (uint32_t)len;

	(void)send_resp(ctl_fd, &resp, -1, -1);
	(void)writen(ctl_fd, msg, len);
}

/*
 * CREATE's answer for a session launched as pid: cfg's bus_fd, and after
 * it a VM's frame channel, the compositor's end (mon_gfx_launch).  The
 * monitor keeps neither, sent or not -- the compositor owns them now --
 * so both are closed here and taken out of cfg.  0 sent, -1 not.
 */
int
monitor_create_answer(int ctl_fd, pid_t pid, struct session_config *cfg)
{
	struct helper_resp	resp;
	int			rv;

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = 0;
	resp.pid = (int32_t)pid;
	resp.errlen = 0;

	rv = send_resp(ctl_fd, &resp, cfg->bus_fd, cfg->gfx_frame > 0 ?
	    cfg->gfx_frame : -1);
	(void)close(cfg->bus_fd);
	cfg->bus_fd = -1;
	if (cfg->gfx_frame > 0)
		(void)close(cfg->gfx_frame);
	cfg->gfx_frame = 0;
	return (rv);
}

/* ------------------------------------------------------------------ */
/* Input validation (monitor side — untrusted input)                  */
/* ------------------------------------------------------------------ */

/* Reject paths containing ".." components (traversal attack). */
static int
path_has_dotdot(const char *path)
{
	const char	*p;

	if (path == NULL)
		return (0);

	p = path;
	while ((p = strstr(p, "..")) != NULL) {
		if ((p == path || *(p - 1) == '/') &&
		    (*(p + 2) == '\0' || *(p + 2) == '/'))
			return (1);
		p += 2;
	}
	return (0);
}

/*
 * Validate deserialized session_config.  The monitor runs as root —
 * it must not trust any input from the unprivileged compositor.
 */
static int
helper_validate(const struct session_config *cfg, char *errbuf, size_t errlen)
{
	int	i;

	/* The trunk is the monitor's own, never a compositor's CREATE. */
	if (cfg->net == SESSION_NET_TRUNK) {
		(void)snprintf(errbuf, errlen, "net trunk is the monitor's own");
		return (-1);
	}
	/* So is a VM's vmm-gfx: the monitor starts it with its VM. */
	if (cfg->kind == SESSION_KIND_GFX) {
		(void)snprintf(errbuf, errlen, "vmm-gfx is the monitor's own");
		return (-1);
	}

	/* Name: the one session-name rule (session.h session_name_valid). */
	if (!session_name_valid(cfg->name)) {
		(void)snprintf(errbuf, errlen,
		    "name must be 1-%d chars of [A-Za-z0-9_-]",
		    SESSION_NAME_MAX - 1);
		return (-1);
	}

	/* Rootfs: absolute, no traversal, not host root. */
	if (cfg->rootfs != NULL && cfg->rootfs[0] != '\0') {
		if (cfg->rootfs[0] != '/') {
			(void)snprintf(errbuf, errlen,
			    "rootfs must be absolute");
			return (-1);
		}
		/*
		 * A daemon must never pivot to the host root — that
		 * is the whole point of the rootfs.  A VM never
		 * pivots at all: its rootfs is a placeholder the
		 * launch path ignores, so "/" is the one honest
		 * value for it.
		 */
		if (cfg->rootfs[0] == '/' && cfg->rootfs[1] == '\0' &&
		    cfg->kind != SESSION_KIND_VM) {
#ifdef SWM_HOST_ROOTFS
			if (!session_allow_host_rootfs) {
#endif
				(void)snprintf(errbuf, errlen,
				    "rootfs must not be host root");
				return (-1);
#ifdef SWM_HOST_ROOTFS
			}
			warnx("privsep: allowing rootfs=/ "
			    "(--rootfsislash-is-ok-with-me)");
#endif
		}
		if (path_has_dotdot(cfg->rootfs)) {
			(void)snprintf(errbuf, errlen,
			    "rootfs contains '..'");
			return (-1);
		}
	}

	/* Daemon path: absolute, no traversal. */
	if (cfg->daemon_path != NULL && cfg->daemon_path[0] != '\0') {
		if (cfg->daemon_path[0] != '/') {
			(void)snprintf(errbuf, errlen,
			    "daemon_path must be absolute");
			return (-1);
		}
		if (path_has_dotdot(cfg->daemon_path)) {
			(void)snprintf(errbuf, errlen,
			    "daemon_path contains '..'");
			return (-1);
		}
	}

	/*
	 * The world's home image: only for a container rooted on an
	 * image -- the home is mounted into that read-only root.  A VM's home
	 * lives inside its own image.  Its path is the one image rule
	 * (session_image_path_valid), which session_config_validate checks
	 * right after this.
	 */
	if (cfg->home != NULL && cfg->home[0] != '\0') {
		if (cfg->image != NULL && strcmp(cfg->home, cfg->image) == 0) {
			(void)snprintf(errbuf, errlen,
			    "home is an image of its own, not the root's");
			return (-1);
		}
		if (cfg->kind != SESSION_KIND_CONTAINER || cfg->image == NULL ||
		    cfg->image[0] == '\0') {
			(void)snprintf(errbuf, errlen,
			    "home is for a container rooted on an image");
			return (-1);
		}
	}

	/*
	 * Encrypted session image.  The compositor is unprivileged and
	 * the monitor will open this path as root: its path is the one image
	 * rule (session_image_path_valid, SESSION_IMAGE_ROOT "/" and a
	 * label), which session_config_validate checks right after this; the
	 * consumer (dmcrypt open) confines the open beneath the image root.
	 */
	if (cfg->image != NULL && cfg->image[0] != '\0') {
		/*
		 * An image IS the backing store -- only a container or a VM has
		 * one, and it replaces the rootfs entirely.  A config that also
		 * names a real rootfs (anything but the VM's "/" placeholder) is
		 * ambiguous about where the root comes from; refuse it rather
		 * than silently pick one (session.h: image != NULL => rootfs is
		 * ignored, both-real is a validate-time error).
		 */
		if (cfg->kind != SESSION_KIND_CONTAINER &&
		    cfg->kind != SESSION_KIND_VM) {
			(void)snprintf(errbuf, errlen,
			    "image is for container or vm sessions");
			return (-1);
		}
		if (cfg->rootfs != NULL && cfg->rootfs[0] != '\0' &&
		    strcmp(cfg->rootfs, "/") != 0) {
			(void)snprintf(errbuf, errlen,
			    "image and rootfs are mutually exclusive");
			return (-1);
		}
		/*
		 * The image IS the VM disk, so it also excludes disk_path (and
		 * the VM's other files): if both were set, session_vm_files_open
		 * would open the decrypted mapper node into disk_fd and then let
		 * disk_path overwrite it -- leaking the root block-device fd and
		 * booting the plaintext disk while the key was already spent.
		 * Fail closed at the gate.
		 */
		if ((cfg->disk_path != NULL && cfg->disk_path[0] != '\0') ||
		    (cfg->kernel_path != NULL && cfg->kernel_path[0] != '\0') ||
		    (cfg->initrd_path != NULL && cfg->initrd_path[0] != '\0')) {
			(void)snprintf(errbuf, errlen,
			    "image excludes disk_path/kernel/initrd");
			return (-1);
		}
		/*
		 * A template's crash-dirty mark is an xattr on the disk inode; an
		 * image's disk is an ephemeral mknod'd block node (no user.*
		 * xattrs, mknod'd fresh every boot), so image + template is
		 * incoherent -- refuse it rather than fail obscurely in
		 * session_template_lock.
		 */
		if (cfg->sclass == SESSION_CLASS_TEMPLATE) {
			(void)snprintf(errbuf, errlen,
			    "image sessions cannot be templates");
			return (-1);
		}
		/*
		 * Fail closed: the monitor must hold the world master to derive
		 * the image key.  A box that is not data-unlocked cannot open an
		 * encrypted image and must NEVER fall back to a plaintext store,
		 * so refuse at the gate rather than reach dmcrypt_open keyless.
		 */
		if (!monitor_keys_have()) {
			(void)snprintf(errbuf, errlen,
			    "image needs the world master (not data-unlocked)");
			return (-1);
		}
	}

	/*
	 * A VM's files: absolute, no traversal, and only a VM names
	 * them.  What they are is found when the monitor opens them,
	 * as the compositor's user.
	 */
	{
		const struct {
			const char	*what;
			const char	*path;
		} vmf[3] = {
			{ "kernel_path", cfg->kernel_path },
			{ "initrd_path", cfg->initrd_path },
			{ "disk_path", cfg->disk_path },
		};

		for (i = 0; i < 3; i++) {
			if (vmf[i].path == NULL)
				continue;
			if (cfg->kind != SESSION_KIND_VM) {
				(void)snprintf(errbuf, errlen,
				    "%s is for vm sessions", vmf[i].what);
				return (-1);
			}
			if (vmf[i].path[0] != '/') {
				(void)snprintf(errbuf, errlen,
				    "%s must be absolute", vmf[i].what);
				return (-1);
			}
			if (path_has_dotdot(vmf[i].path)) {
				(void)snprintf(errbuf, errlen,
				    "%s contains '..'", vmf[i].what);
				return (-1);
			}
		}
	}

	/* Mount paths: absolute, no traversal. */
	for (i = 0; i < cfg->nmounts; i++) {
		if (cfg->mounts[i].src != NULL &&
		    cfg->mounts[i].src[0] != '/') {
			(void)snprintf(errbuf, errlen,
			    "mount[%d].src must be absolute", i);
			return (-1);
		}
		if (path_has_dotdot(cfg->mounts[i].src)) {
			(void)snprintf(errbuf, errlen,
			    "mount[%d].src contains '..'", i);
			return (-1);
		}
		if (cfg->mounts[i].dst != NULL &&
		    cfg->mounts[i].dst[0] != '/') {
			(void)snprintf(errbuf, errlen,
			    "mount[%d].dst must be absolute", i);
			return (-1);
		}
		if (path_has_dotdot(cfg->mounts[i].dst)) {
			(void)snprintf(errbuf, errlen,
			    "mount[%d].dst contains '..'", i);
			return (-1);
		}
	}

	return (0);
}

/* ------------------------------------------------------------------ */
/* Monitor session tracking                                           */
/* ------------------------------------------------------------------ */

static struct monitor_session *
monitor_alloc_session(void)
{
	int	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (!msessions[i].held && !mon_gfx_holds(&msessions[i].gfx,
		    msessions[i].active)) {
			/*
			 * Belt and suspenders: every exit path already clears
			 * have_dc/lock_fd/port, but zero the reused slot so a
			 * future missed teardown can never present a stale live
			 * dc (or a stale lock_fd or port) as a fresh session --
			 * though a missed port close is then a leak.  A
			 * vmm-gfx's output pipe whose hang-up was not read
			 * yet is closed first.
			 */
			monitor_out_close(&msessions[i].out);
			monitor_out_close(&msessions[i].gfx_out);
			memset(&msessions[i], 0, sizeof(msessions[i]));
			/* A new session in the slot: no screen end counted. */
			mon_screen_forget(&monitor_screen, i);
			monitor_screen_in_scene &= ~(1ULL << i);
			msessions[i].lock_fd = -1;
			msessions[i].port = -1;
			mon_gfx_init(&msessions[i].gfx);
			mon_log_init(&msessions[i].out);
			mon_log_init(&msessions[i].gfx_out);
			return (&msessions[i]);
		}
	}
	return (NULL);
}

/*
 * The image store's one time, kept (session_store_stamp): after swmdata is
 * mounted -- a crash, or a boot before this one, leaves moved times -- and
 * after a session's mappings close.  No store (no swmdata), nothing to do.
 */
static void
monitor_store_stamp(void)
{
	int	fd;

	if ((fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if (session_store_stamp(fd) != 0)
		warn("monitor: the image store's one time");
	(void)close(fd);
}

/*
 * The store's one time, taken as swmdata mounts: the oldest modify time in
 * it, the directory's and its files'.  A power cut during a point leaves
 * the directory at that hour, and the images no world had open still hold
 * the one time (doc/design-timemachine.md, "The store's one time, kept").
 * A point's .part a power cut left is unlinked.  The directory is given
 * the one time; monitor_store_stamp gives it to every file after.
 */
static struct timespec		monitor_store_one;
static int			monitor_store_timed;

static void
monitor_store_time_init(void)
{
	struct timespec	 ts[2];
	int		 fd, n;

	if ((fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if ((n = tm_parts_sweep(fd)) > 0)
		warnx("monitor: points: %d file%s a power cut left (a point "
		    "or the anchor half made), removed", n, n == 1 ? "" : "s");
	if (points_oldest(fd, &monitor_store_one) != 0) {
		(void)close(fd);
		return;
	}
	ts[0] = ts[1] = monitor_store_one;
	if (futimens(fd, ts) != 0)
		warn("monitor: the image store's one time");
	else
		monitor_store_timed = 1;
	(void)close(fd);
}

/* The store and every file in it given the one time back. */
static void
monitor_store_time_put(void)
{
	struct timespec	ts[2];
	int		fd;

	if (!monitor_store_timed)
		return;
	ts[0] = ts[1] = monitor_store_one;
	if ((fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || futimens(fd, ts) != 0)
		warn("monitor: the image store's one time");
	if (fd >= 0)
		(void)close(fd);
	monitor_store_stamp();
}

/* A home's backup place's job (monitor_place_start, below). */
#define MONITOR_PLACE_RETRY_MS	(15 * 60 * 1000)	/* after a failure */
#define MONITOR_PLACE_WAIT_MS	2000	/* the net VM not ready yet */
#define MONITOR_PLACE_DISKS	TM_PLACE_DISKS
struct monitor_place_disk {
	dev_t	dev;
	char	name[32];		/* /dev/<name>, a whole disk's */
};
static struct {
	pid_t		child;		/* -1: none */
	pid_t		vmm;		/* -1: none, or reaped */
	int		ch;		/* the child's answer */
	int		child_done;
	uint64_t	done_ms;	/* the child's reap, its VM's grace */
	int		status;
	int		killed;
	int		mode;		/* PLACE_JOB_COPY, _SCRUB */
	dev_t		disk;		/* the disk the job has */
	uint32_t	was;		/* the record's unclean flag before */
	struct tm_round	r;		/* the round: poked at the boot */
	struct place_out last;		/* F6's */
	int		have_last;
	int		running;	/* F6: a job under way */
	int		pending;	/* F6: a header under an old password */
	uint32_t	kind;		/* F6: the record's KEYS_PLACE_*, 0 none */
	char		newest[16];	/* F6: the record's newest copy's hour */
	uint64_t	by_ms;		/* the job's end (tm_place_by) */
	int		late;		/* killed past by_ms */
	/*
	 * A copy's: the point file it read, held for the anchor's move after
	 * (a name could be another file by then; -1 none), and the anchor's
	 * name.
	 */
	int		point_fd;
	char		anchor[POINTS_NAME_LEN + 1];
	int		moving;		/* child: the anchor's, o its copy's */
	struct place_out o;
	/*
	 * An NFS or SMB place's VM: its switch end, NET_TAG_BACKUP,
	 * -1 none; held from the reap until the net VM drops the tag; the
	 * world's reach it had; and F6's "no network for the backup VM".
	 */
	int		port;
	int		held;
	int		reach;
	int		nonet;
	/*
	 * An F11 make's key child (place_make_child): the password and the
	 * home key, no bus; its answer, the place's keys and header.
	 */
	pid_t		keys;
	int		keys_ch;
} monitor_place = { .child = -1, .vmm = -1, .ch = -1, .r = { .poke = 1 },
    .point_fd = -1, .port = -1, .keys = -1, .keys_ch = -1 };

/*
 * The re-wrap child (doc/design-timemachine-place.md, "A password
 * change"): at an unlock whose password is not the one the place's
 * header was last wrapped under, a new place master and the new header
 * under that password, made in a child (bcrypt_pbkdf, never in the
 * loop), the password wiped here once it is forked.  Its answer: the new
 * master, the generation and the header, which the monitor puts in the
 * record, pending; the place's next job writes h1 then h0, and its end
 * clears the pending.
 */
struct monitor_rewrap_out {
	uint8_t		master[KEYS_PLACE_KEY_LEN];
	uint64_t	gen;
	uint8_t		hdr[KEYS_PLACE_HDR_LEN];
};
static struct {
	pid_t		pid;		/* -1: none */
	int		ch;
	int		done;
	uint64_t	from;		/* the gen it rekeyed */
} monitor_rewrap = { .pid = -1, .ch = -1 };
static struct mon_log		monitor_place_out;
static pid_t	monitor_launch(struct session_config *cfg);
static void	monitor_place_kill(const char *why);

/*
 * A home's points (doc/design-timemachine.md): one point child at a
 * time, never waited for.  reap_sessions reaps it; the tick then resumes
 * the home's device (0 unless the child was killed in its suspend),
 * closes a home its session released meanwhile, unlinks a .part left,
 * gives the store its one time back and says what came of it.  No log
 * line names a home, a point or an hour: the log is on swmdata.
 */
#define MONITOR_POINT_MS	60000	/* five times the worst freeze */
#define MONITOR_POINT_ROOM_MS	60000	/* the 1% rule's check */
static struct {
	pid_t		pid;		/* -1: none */
	int		status;
	int		reaped;
	int		killed;
	uint64_t	by_ms;
	int		slot;		/* its home's session; -1 */
	char		dm[128];	/* struct dmcrypt's name */
	char		name[POINTS_NAME_LEN + 1];
	struct dmcrypt	held;		/* released during the point */
	int		have_held;
	char		unresumed[128];	/* a home a resume left suspended */
} monitor_point = { .pid = -1, .slot = -1, .held = { .img_fd = -1,
    .loop_fd = -1, .loop_nr = -1 } };
static struct points_job	monitor_point_job;
static struct points_found	monitor_point_found[POINTS_MAX];
static uint64_t			monitor_point_room_ms;
static int			monitor_points_noreflink;
static int			monitor_points_dropped;
_Static_assert(POINTS_NAME_LEN == KEYS_POINT_NAME_LEN,
    "a point's name is keys_point_name's");

static int
monitor_points_name(const void *arg, const char *label, const char *hour,
    char out[POINTS_NAME_LEN + 1])
{
	return (monitor_keys_point_name(label, hour, out));
}

/* The home of the session named name, as its label; NULL if none. */
static const char *
monitor_points_label(const char *name)
{
	size_t	i, rl = strlen(SESSION_IMAGE_ROOT);

	for (i = 0; i < privsep_pins.n; i++)
		if (strcmp(privsep_pins.pin[i].name, name) == 0 &&
		    strncmp(privsep_pins.pin[i].home, SESSION_IMAGE_ROOT "/",
		    rl + 1) == 0 && privsep_pins.pin[i].home[rl + 1] != '\0')
			return (privsep_pins.pin[i].home + rl + 1);
	return (NULL);
}

/*
 * F11's switch (doc/design-timemachine.md, "F11"): the record's TM flags,
 * read at the first pass before the points' first act, set by TM_SET.
 * Set, it wins; not set, dom0.conf's points line decides.
 */
static struct {
	int		read;
	uint32_t	tm;		/* KEYS_PLACE_TM_* */
	/* F11's status: what TM_STATUS sends, kept, not found each ask. */
	long		npoints;	/* the booted home's; -1 not found */
	int		homed;		/* listed with the home mapped */
	time_t		hours[POINTS_MAX];	/* newest first */
	uint64_t	frees[HELPER_TM_FREES];	/* an hour apart */
	uint32_t	nfree;
	time_t		free_hour;	/* the last reading's */
	uint32_t	last;		/* the last child's POINTS_* + 1 */
	uint32_t	make;		/* HELPER_TM_MAKE_*: F11's place */
	char		make_why[160];
	uint64_t	anchor_bytes;	/* the hour's look's: its own */
} monitor_tm = { .npoints = -1 };
_Static_assert(POINTS_MAX == HELPER_TM_POINTS, "F11's points are POINTS_MAX");

/* The store's free bytes, one reading an hour, the last HELPER_TM_FREES. */
static void
monitor_tm_free(uint64_t free)
{
	time_t	h = time(NULL) / 3600;

	if (monitor_tm.nfree > 0 && h == monitor_tm.free_hour)
		return;
	monitor_tm.free_hour = h;
	if (monitor_tm.nfree == HELPER_TM_FREES) {
		memmove(monitor_tm.frees, monitor_tm.frees + 1,
		    (HELPER_TM_FREES - 1) * sizeof(monitor_tm.frees[0]));
		monitor_tm.nfree--;
	}
	monitor_tm.frees[monitor_tm.nfree++] = free;
}

static int
monitor_points_on(void)
{
	return ((monitor_tm.tm & KEYS_PLACE_TM_SET) ?
	    (monitor_tm.tm & KEYS_PLACE_TM_ON) != 0 : privsep_points);
}

static struct monitor_session *monitor_place_home(const char **label);
static int	screen_check(const char *pass, int *throttled, int *noverif);
struct place_out;
static void	monitor_place_made(struct place_out *o);

/*
 * The booted home's points into monitor_tm, newest first: at the first
 * pass and after each point child, never each ask (points_find makes the
 * name of every hour back to the store's one time).
 */
static void
monitor_tm_list(void)
{
	struct points_found	*f = monitor_point_found;
	const char		*label;
	long			 n, i;
	int			 sfd;

	monitor_tm.npoints = -1;
	if (monitor_place_home(&label) == NULL)
		return;
	monitor_tm.homed = 1;
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	n = points_find(sfd, monitor_points_name, NULL, label,
	    monitor_store_one.tv_sec, points_top(time(NULL)), f, POINTS_MAX);
	(void)close(sfd);
	for (i = 0; i < n; i++)
		monitor_tm.hours[i] = f[i].hour;
	monitor_tm.npoints = n;
}

/* The record's switch into monitor_tm; one that does not open, none. */
static void
monitor_tm_read(void)
{
	struct keys_place_rec	r;
	int			sfd, rc;

	monitor_tm.read = 1;
	monitor_tm.tm = 0;
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if ((rc = monitor_keys_place(sfd, &r)) < 0)
		warnx("monitor: points: the record does not open: dom0.conf "
		    "decides");
	else
		monitor_tm.tm = r.flags & KEYS_PLACE_TM;
	if (monitor_tm.tm & KEYS_PLACE_TM_SET)
		warnx("monitor: points: %s, set in F11",
		    monitor_tm.tm & KEYS_PLACE_TM_ON ? "on" : "off");
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
}

/*
 * The point child: monitor_point_job, with the store at 3 and the image
 * at 4, nothing else of the monitor's past stdio: another image's flock
 * must not live on in it.
 */
#define POINT_FD_STORE	3
#define POINT_FD_IMG	4
#define POINT_FD_DEV	5	/* the home's device, synced before a compare */
static int
monitor_points_fork(void)
{
	struct points_job	*j = &monitor_point_job;
	pid_t			 pid;
	int			 hs, hi = -1, hd = -1;

	if ((pid = fork()) != 0)
		return (pid < 0 ? -1 : (int)pid);
	if ((hs = fcntl(j->store_fd, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (j->img_fd >= 0 && (hi = fcntl(j->img_fd, F_DUPFD_CLOEXEC, 10)) <
	    0) || (j->dev_fd >= 0 && (hd = fcntl(j->dev_fd, F_DUPFD_CLOEXEC,
	    10)) < 0) || dup3(hs, POINT_FD_STORE, O_CLOEXEC) !=
	    POINT_FD_STORE || (hi >= 0 && dup3(hi, POINT_FD_IMG, O_CLOEXEC) !=
	    POINT_FD_IMG) || (hd >= 0 && dup3(hd, POINT_FD_DEV, O_CLOEXEC) !=
	    POINT_FD_DEV))
		_exit(POINTS_FAILED);
	closefrom(POINT_FD_DEV + 1);
	j->store_fd = POINT_FD_STORE;
	j->img_fd = hi >= 0 ? POINT_FD_IMG : -1;
	j->dev_fd = hd >= 0 ? POINT_FD_DEV : -1;
	_exit(points_run(j));
}

/* The child started on the job: its state, and the store fd closed. */
static void
monitor_points_start(int slot, const char *dm, const char *name)
{
	int	pid = monitor_points_fork();

	(void)close(monitor_point_job.store_fd);
	if (monitor_point_job.dev_fd >= 0)
		(void)close(monitor_point_job.dev_fd);
	monitor_point_job.dev_fd = -1;
	if (pid < 0) {
		warn("monitor: points: fork");
		return;
	}
	monitor_point.pid = (pid_t)pid;
	monitor_point.reaped = monitor_point.killed = 0;
	monitor_point.by_ms = (uint64_t)monitor_now_ms() + MONITOR_POINT_MS;
	monitor_point.slot = slot;
	(void)strlcpy(monitor_point.dm, dm, sizeof(monitor_point.dm));
	(void)strlcpy(monitor_point.name, name, sizeof(monitor_point.name));
}

static int	monitor_points_thin_said;	/* "thinning waits", once */

/*
 * The clock's gate (tm_clock) for ms's home: the newest hour is its
 * newest point as the boot found it, or copied, the record's last copy
 * (0 none), when that is newer: a store with no points still has the
 * place's history to lose.  Unknown until the home's first point tick.
 */
static void
monitor_clock(const struct monitor_session *ms, time_t copied,
    struct tm_clock *ck)
{
	tm_clock(time(NULL), monitor_time_synced, ms->pt_newest_known,
	    ms->pt_newest > copied ? ms->pt_newest : copied,
	    monitor_store_one.tv_sec, ck);
}

/*
 * A drop's why while more points wait than one child's list holds
 * (POINTS_MAX): monitor_points_finish drops the rest.  "" none.
 */
static char	monitor_points_more[96];

/*
 * Every point of the world's homes deleted, in point children, a list
 * of POINTS_MAX each; again, the rest after a full one: a list whose
 * first name is the last one's means its unlinks failed, and it stops.
 */
static void
monitor_points_drop(const char *why, int again)
{
	struct points_job	*j = &monitor_point_job;
	static char		 first[POINTS_NAME_LEN + 1];
	size_t			 i, k;
	long			 n;
	time_t			 now = time(NULL);
	int			 sfd;

	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	/* No point or copy runs: what a killed one left goes first. */
	(void)tm_parts_sweep(sfd);
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	for (i = 0; i < privsep_pins.n && j->nthin < POINTS_MAX; i++) {
		const char	*l = monitor_points_label(
				    privsep_pins.pin[i].name);

		if (l == NULL)
			continue;
		/* The anchor goes with the points: the next copy whole. */
		if (j->nthin < POINTS_MAX &&
		    monitor_keys_anchor_name(l, j->thin[j->nthin]) == 0 &&
		    faccessat(sfd, j->thin[j->nthin], F_OK,
		    AT_SYMLINK_NOFOLLOW) == 0)
			j->nthin++;
		if ((n = points_find(sfd, monitor_points_name,
		    NULL, l, monitor_store_one.tv_sec, points_top(now),
		    monitor_point_found, POINTS_MAX - j->nthin)) <= 0)
			continue;
		for (k = 0; k < (size_t)n; k++)
			memcpy(j->thin[j->nthin++], monitor_point_found[k].name,
			    POINTS_NAME_LEN + 1);
	}
	if (j->nthin == 0 || (again && strcmp(j->thin[0], first) == 0)) {
		(void)close(sfd);
		return;
	}
	memcpy(first, j->thin[0], sizeof(first));
	if (j->nthin == POINTS_MAX)
		(void)strlcpy(monitor_points_more, why,
		    sizeof(monitor_points_more));
	if (!again)
		warnx("monitor: points: %s: every point goes", why);
	monitor_points_start(-1, "", "");
}

/*
 * A point of ms's home for the hour: none when one is there, or the store
 * is under 5% free (its thinning still runs); else the child, with the
 * thinning's list.  take 0 (points off in F11): no point, the kept ones
 * thinned as the keep set says, the child only when one goes.
 */
static void
monitor_points_take(struct monitor_session *ms, time_t hour, int take)
{
	struct points_job	*j = &monitor_point_job;
	struct points_found	*f = monitor_point_found;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	char			 h[POINTS_HOUR_LEN + 1];
	int			 sfd, plan;
	const char		*label;
	long			 n;

	if ((label = monitor_points_label(ms->name)) == NULL)
		return;
	if (statvfs(SESSION_IMAGE_ROOT, &sv) != 0)
		return;
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if ((n = points_find(sfd, monitor_points_name, NULL, label,
	    monitor_store_one.tv_sec, points_top(time(NULL)), f,
	    POINTS_MAX)) < 0 || points_hour(hour, h) != 0) {
		warnx("monitor: points: the points' names");
		(void)close(sfd);
		return;
	}
	/* The clock's gate: the newest as the boot found it. */
	if (!ms->pt_newest_known) {
		ms->pt_newest = n > 0 ? f[0].hour : 0;
		ms->pt_newest_known = 1;
	}
	monitor_clock(ms, 0, &ck);
	if (take && !ck.point) {
		warnx("monitor: points: the clock is behind the newest point: "
		    "no point");
		(void)close(sfd);
		return;
	}
	if (!ck.thin && !monitor_points_thin_said) {
		monitor_points_thin_said = 1;
		warnx("monitor: points: thinning waits: the clock is not "
		    "confirmed");
	}
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	plan = tm_points_plan(f, n, hour, time(NULL), take, points_room(
	    sv.f_bavail, sv.f_blocks), ck.thin, tm_points_newest(f, n,
	    time(NULL), monitor_time_synced), j);
	if (plan == TM_PT_EXISTS)
		warnx("monitor: points: this hour's is there");
	if (plan == TM_PT_LOW)
		warnx("monitor: points: the store is under %d%% free: "
		    "no point", POINTS_LOW_PCT);
	if (plan == TM_PT_EXISTS || plan == TM_PT_NONE ||
	    (plan == TM_PT_LOW && j->nthin == 0)) {
		(void)close(sfd);
		return;
	}
	if (plan == TM_PT_THIN || plan == TM_PT_LOW) {
		monitor_points_start(-1, "", "");
		return;
	}
	j->img_fd = ms->dc_home.img_fd;
	/* Its file system synced before the compare (mon_points.h). */
	j->dev_fd = open(ms->dc_home.node, O_RDONLY | O_CLOEXEC);
	(void)strlcpy(j->dm, ms->dc_home.name, sizeof(j->dm));
	if (monitor_points_name(NULL, label, h, j->name) != 0) {
		if (j->dev_fd >= 0)
			(void)close(j->dev_fd);
		(void)close(sfd);
		return;
	}
	monitor_points_start((int)(ms - msessions), j->dm, j->name);
}

/*
 * The child reaped: its home's device resumed, and seen so (else kept,
 * and tried each pass after); a home its session released meanwhile
 * closed.
 */
static void
monitor_points_device(void)
{
	if (monitor_point.dm[0] != '\0' && !tm_resumed(monitor_point.dm,
	    dmcrypt_resume, dmcrypt_suspended)) {
		warnx("monitor: points: the home did not resume: trying again");
		(void)strlcpy(monitor_point.unresumed, monitor_point.dm,
		    sizeof(monitor_point.unresumed));
	}
	if (monitor_point.have_held) {
		(void)dmcrypt_close(&monitor_point.held);
		monitor_point.have_held = 0;
	}
}

/*
 * The monitor's end: a point child killed and reaped, its home resumed
 * and what it held closed, before the sessions go (no tick runs after;
 * a .part is the next boot's sweep).
 */
static void
monitor_points_stop(void)
{
	if (monitor_point.pid != -1) {
		(void)session_kill(monitor_point.pid, 0, 5000, NULL);
		monitor_point.pid = -1;
		monitor_points_device();
		monitor_point.dm[0] = '\0';
	}
	if (monitor_point.unresumed[0] != '\0' &&
	    !tm_resumed(monitor_point.unresumed, dmcrypt_resume,
	    dmcrypt_suspended))
		warnx("monitor: points: the home did not resume");
	monitor_point.unresumed[0] = '\0';
	monitor_points_more[0] = '\0';
}

/* The child reaped: the device resumed, what it held closed, said. */
static void
monitor_points_finish(void)
{
	static const char *const	 what[] = { "a point taken",
					    "unchanged: no point",
					    "this hour's is there",
					    "the store has no reflink: no points",
					    "points thinned", "a point failed" };
	char				 part[POINTS_NAME_LEN + sizeof(".part")];
	char				 why[sizeof(monitor_points_more)];
	int				 code = -1, fd;

	monitor_points_device();
	if (monitor_point.name[0] != '\0' && (fd = open(SESSION_IMAGE_ROOT,
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		(void)snprintf(part, sizeof(part), "%s.part",
		    monitor_point.name);
		(void)unlinkat(fd, part, 0);
		(void)close(fd);
	}
	if (WIFEXITED(monitor_point.status))
		code = WEXITSTATUS(monitor_point.status);
	if (code == POINTS_NOREFLINK)
		monitor_points_noreflink = 1;
	if (monitor_point.killed)
		warnx("monitor: points: the point child, past %d s, killed",
		    MONITOR_POINT_MS / 1000);
	else if (code < POINTS_TAKEN || code > POINTS_FAILED)
		warnx("monitor: points: the point child died");
	else
		warnx("monitor: points: %s", what[code]);
	monitor_store_time_put();
	/*
	 * Every world's place record sealed again at each point, the
	 * decoy's none too; a new point, its copy to the place.
	 */
	if (monitor_place.child == -1 &&
	    (fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		if (monitor_keys_place_reseal(fd) < 0)
			warnx("monitor: place: the record is not sealed again");
		(void)close(fd);
		monitor_store_time_put();
	}
	if (code == POINTS_TAKEN)
		tm_round_poke(&monitor_place.r);
	monitor_point.pid = -1;
	monitor_point.slot = -1;
	monitor_point.dm[0] = monitor_point.name[0] = '\0';
	monitor_tm.last = code >= POINTS_TAKEN && code <= POINTS_FAILED &&
	    !monitor_point.killed ? (uint32_t)code + 1 : POINTS_FAILED + 1;
	/* A drop with more than one list holds: the rest now. */
	(void)strlcpy(why, monitor_points_more, sizeof(why));
	monitor_points_more[0] = '\0';
	if (why[0] != '\0' && code == POINTS_THINNED && !monitor_point.killed)
		monitor_points_drop(why, 1);
	monitor_tm_list();
}

static time_t	monitor_anchor_hour;	/* the anchor's last look */

/*
 * Once an hour, before the hour's point: the booted world's anchor
 * dropped, in a point child, when tm_anchor_drop says why.
 * Points off kills a running copy first, as the 1% rule does; for the
 * rest a copy runs to its end, and the look is tried each pass after.  1
 * when the pass is the drop's.
 */
static int
monitor_anchor_check(time_t hour)
{
	struct points_job	*j = &monitor_point_job;
	struct keys_place_rec	 r;
	struct monitor_session	*ms;
	struct statvfs		 sv;
	struct tm_clock		 ck;
	const char		*label, *why = NULL;
	char			 a[POINTS_NAME_LEN + 1];
	time_t			 copied = 0;
	int			 sfd, rc, afd;
	int64_t			 own;

	if ((ms = monitor_place_home(&label)) == NULL ||
	    monitor_keys_anchor_name(label, a) != 0 ||
	    statvfs(SESSION_IMAGE_ROOT, &sv) != 0 ||
	    (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		monitor_tm.anchor_bytes = 0;
		monitor_anchor_hour = hour;
		return (0);
	}
	/* A record that does not open: nothing known, the anchor kept. */
	if (faccessat(sfd, a, F_OK, AT_SYMLINK_NOFOLLOW) == 0 &&
	    (rc = monitor_keys_place(sfd, &r)) >= 0) {
		if (rc == 0 && r.anchor.copy[0] != '\0' &&
		    points_hour_parse(r.anchor.hour, &copied) != 0)
			copied = 0;
		explicit_bzero(&r, sizeof(r));
		monitor_clock(ms, copied, &ck);
		why = tm_anchor_drop(monitor_points_on(), points_room(
		    sv.f_bavail, sv.f_blocks), ck.thin, time(NULL), copied);
	}
	if (why == NULL) {
		/* Kept: what it alone holds, F11's. */
		monitor_tm.anchor_bytes = 0;
		if ((afd = openat(sfd, a, O_RDONLY | O_NOFOLLOW |
		    O_CLOEXEC)) >= 0) {
			if ((own = points_unshared(afd)) > 0)
				monitor_tm.anchor_bytes = (uint64_t)own;
			(void)close(afd);
		}
		(void)close(sfd);
		monitor_anchor_hour = hour;
		return (0);
	}
	if (monitor_place.child != -1) {
		if (!monitor_points_on())
			monitor_place_kill(why);
		(void)close(sfd);
		return (0);
	}
	warnx("monitor: place: the anchor dropped: %s", why);
	monitor_tm.anchor_bytes = 0;
	memset(j, 0, sizeof(*j));
	j->img_fd = j->dev_fd = -1;
	j->store_fd = sfd;
	memcpy(j->thin[0], a, sizeof(a));
	j->nthin = 1;
	monitor_anchor_hour = hour;
	monitor_points_start(-1, "", "");
	return (1);
}

/*
 * Each pass: a live child finished or, past its time, killed; each
 * minute the 1% rule; each hour the anchor's look; points = 0 drops the
 * points once; each hour, the first mapped home with no try this hour
 * gets its point.  One at a time.
 */
static void
monitor_points_tick(void)
{
	struct monitor_session	*ms;
	struct statvfs		 sv;
	uint64_t		 now = (uint64_t)monitor_now_ms();
	time_t			 t, hour;
	size_t			 i;

	/* A home left suspended: resumed before anything else, no point. */
	if (monitor_point.unresumed[0] != '\0') {
		if (tm_resumed(monitor_point.unresumed, dmcrypt_resume,
		    dmcrypt_suspended)) {
			warnx("monitor: points: the home resumed");
			monitor_point.unresumed[0] = '\0';
		}
		return;
	}
	if (monitor_point.pid != -1) {
		if (monitor_point.reaped)
			monitor_points_finish();
		else if (!monitor_point.killed && now >= monitor_point.by_ms) {
			(void)kill(monitor_point.pid, SIGKILL);
			monitor_point.killed = 1;
		}
		return;
	}
	if (!monitor_store_timed || monitor_quit)
		return;
	if (now >= monitor_point_room_ms) {
		monitor_point_room_ms = now + MONITOR_POINT_ROOM_MS;
		if (statvfs(SESSION_IMAGE_ROOT, &sv) != 0)
			sv.f_blocks = 0;
		else
			monitor_tm_free((uint64_t)sv.f_bavail * sv.f_frsize);
		if (sv.f_blocks != 0 &&
		    points_room(sv.f_bavail, sv.f_blocks) == POINTS_ROOM_FULL) {
			/* A copy holds a point and the anchor: it goes first. */
			if (monitor_place.child != -1) {
				monitor_place_kill("the store is under 1% "
				    "free");
				monitor_point_room_ms = 0;
				return;
			}
			monitor_points_drop("the store is under 1% free", 0);
			return;
		}
	}
	/* The master held first: a world's record is its. */
	if (!monitor_tm.read && monitor_keys_have()) {
		monitor_tm_read();
		monitor_tm_list();
	}
	/* The home mapped after that pass: F11's list once more, its. */
	if (monitor_tm.read && !monitor_tm.homed)
		monitor_tm_list();
	t = time(NULL);
	hour = t - t % 3600;
	if (monitor_tm.read && monitor_anchor_hour != hour &&
	    monitor_anchor_check(hour))
		return;
	/*
	 * Off by dom0.conf, F11 not set: every point goes, once, and never
	 * under a running copy, which holds a point and moves the anchor.
	 */
	if (!monitor_points_on() && !(monitor_tm.tm & KEYS_PLACE_TM_SET)) {
		if (tm_points_drop_now(0, monitor_tm.tm,
		    monitor_points_dropped, monitor_place.child != -1)) {
			monitor_points_dropped = 1;
			monitor_points_drop("points = 0", 0);
		}
		return;
	}
	if (monitor_points_noreflink)
		return;
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		ms = &msessions[i];
		if (!tm_point_due(ms->have_dc_home, ms->pt_hour, hour,
		    dmcrypt_mounted, ms->dc_home.node))
			continue;
		ms->pt_hour = hour;
		monitor_points_take(ms, hour, monitor_points_on());
		return;
	}
}

/*
 * A home's backup place (doc/design-timemachine-place.md, "Copying", "The
 * scrub", "The place gone"): one copy child at a time, never waited for,
 * never during a point; its VM the monitor's own (session_backup_config,
 * alone), launched here, its bus given to the child.  After each point, at
 * the boot's first pass and when a USB disk comes, the record is read: a
 * world whose record says none starts no VM.  The candidates are the USB
 * disks the box authorized, opened O_EXCL (the boot disk, swmdata's,
 * refuses that), the one the place was last found on first; one that
 * says absent, the next.  Both reaped, the child's result: only the
 * anchor's fields and the unclean flag merged into the record as it is
 * then, the store its one time back.  A copy is marked unclean in
 * the record before it starts, so a power cut leaves it so; a job that
 * wrote nothing puts the flag back.  No log line names a home or an hour.
 */

/*
 * The USB disks the box authorized: /sys/block's whole disks under a USB
 * device whose authorized is 1, the place's last first.  How many.
 */
static size_t
monitor_place_disks(struct monitor_place_disk *d, size_t max)
{
	struct dirent	*de;
	struct stat	 st;
	char		 p[PATH_MAX + 32], real[PATH_MAX], *slash;
	size_t		 n = 0, i;
	DIR		*dir;
	int		 fd, ok;

	if ((dir = opendir("/sys/block")) == NULL)
		return (0);
	while (n < max && (de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "sd", 2) != 0 ||
		    strlen(de->d_name) >= sizeof(d[n].name))
			continue;
		(void)snprintf(p, sizeof(p), "/sys/block/%s/device",
		    de->d_name);
		if (realpath(p, real) == NULL || strstr(real, "/usb") == NULL)
			continue;
		/* Up to the USB device: the directory with authorized. */
		ok = 0;
		while ((slash = strrchr(real, '/')) != NULL && slash != real) {
			*slash = '\0';
			(void)snprintf(p, sizeof(p), "%s/idVendor", real);
			if (access(p, F_OK) != 0)
				continue;
			(void)snprintf(p, sizeof(p), "%s/authorized", real);
			if ((fd = open(p, O_RDONLY | O_CLOEXEC)) >= 0) {
				char	c = '0';

				ok = read(fd, &c, 1) == 1 && c == '1';
				(void)close(fd);
			}
			break;
		}
		(void)snprintf(p, sizeof(p), "/dev/%s", de->d_name);
		if (!ok || stat(p, &st) != 0 || !S_ISBLK(st.st_mode))
			continue;
		d[n].dev = st.st_rdev;
		(void)strlcpy(d[n].name, de->d_name, sizeof(d[n].name));
		n++;
	}
	(void)closedir(dir);
	for (i = 1; i < n; i++)
		if (d[i].dev == monitor_place.r.found) {
			struct monitor_place_disk	t = d[0];

			d[0] = d[i];
			d[i] = t;
			break;
		}
	return (n);
}

/* The first home's session: its label, or NULL. */
static struct monitor_session *
monitor_place_home(const char **label)
{
	size_t	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if (msessions[i].active && msessions[i].have_dc_home &&
		    (*label = monitor_points_label(msessions[i].name)) != NULL)
			return (&msessions[i]);
	return (NULL);
}

/*
 * The copy child: the job, its fds at 3 (the answer), 4 (the bus), 5 (the
 * point), 6 (the anchor), both read-only, and 7 (a make's key child),
 * nothing else of the monitor's past stdio, no store (the anchor moves
 * after, in a child of its own); the result written to 3.
 */
#define PLACE_FD_CH	3
#define PLACE_FD_BUS	4
#define PLACE_FD_POINT	5
#define PLACE_FD_ANCHOR	6
#define PLACE_FD_KEYS	7
#define PLACE_FDS	5
static pid_t
monitor_place_fork(struct place_job *j, int ch, int bus)
{
	struct backup_vm	vm;
	struct place_out	o;
	int			src[PLACE_FDS], h[PLACE_FDS], i;
	int			dst[PLACE_FDS] = { PLACE_FD_CH, PLACE_FD_BUS,
				    PLACE_FD_POINT, PLACE_FD_ANCHOR,
				    PLACE_FD_KEYS };
	pid_t			pid;

	if ((pid = fork()) != 0)
		return (pid);
	src[0] = ch;
	src[1] = bus;
	src[2] = j->point_fd;
	src[3] = j->anchor_fd;
	src[4] = j->keys_fd;
	/* Out of the way first, so no dup lands on another. */
	for (i = 0; i < PLACE_FDS; i++)
		if ((h[i] = src[i] < 0 ? -1 : fcntl(src[i], F_DUPFD_CLOEXEC,
		    10)) < 0 && src[i] >= 0)
			_exit(PLACE_FAILED);
	for (i = 0; i < PLACE_FDS; i++)
		if (h[i] >= 0 && dup3(h[i], dst[i], O_CLOEXEC) != dst[i])
			_exit(PLACE_FAILED);
	closefrom(PLACE_FD_KEYS + 1);
	for (i = 2; i < PLACE_FDS; i++)
		if (h[i] < 0)
			(void)close(dst[i]);
	j->point_fd = h[2] >= 0 ? PLACE_FD_POINT : -1;
	j->anchor_fd = h[3] >= 0 ? PLACE_FD_ANCHOR : -1;
	j->keys_fd = h[4] >= 0 ? PLACE_FD_KEYS : -1;
	if (place_cage() != 0 || backup_vm_attach(&vm, PLACE_FD_BUS) != 0)
		_exit(PLACE_FAILED);
	(void)place_run(&vm, j, &o);
	explicit_bzero(j, sizeof(*j));
	(void)writen(PLACE_FD_CH, &o, sizeof(o));
	_exit(o.code);
}

/*
 * Every point and the anchor kept; the place's job killed, its VM too,
 * or the VM alone when its child never started.
 */
static void
monitor_place_kill(const char *why)
{
	if (monitor_place.killed || (monitor_place.child == -1 &&
	    monitor_place.vmm == -1))
		return;
	warnx("monitor: place: %s: the copy killed", why);
	if (monitor_place.child != -1)
		(void)kill(monitor_place.child, SIGKILL);
	if (monitor_place.vmm != -1)
		(void)kill(monitor_place.vmm, SIGKILL);
	monitor_place.killed = 1;
}

/*
 * The backup VM launched on dfd (the place's disk, -1 none; the VMM's
 * open is this one, so its O_EXCL holds) and j's point, and the child
 * forked on j: the job runs.  reach 0: no NIC; else an NFS or SMB place's
 * port on the switch, NET_TAG_BACKUP, its switch end kept in
 * monitor_place.port for the trunk's tick until the reap releases it.  0,
 * or -1 said.  The caller closes its fds.
 */
static int
monitor_place_launch(struct place_job *j, int dfd, int reach)
{
	struct session_config	cfg;
	char			errbuf[256];
	int			cv[2] = { -1, -1 }, rc = -1;
	pid_t			pid;

	if (!monitor_tree_bin_ok(monitor_trunk_vmm, errbuf, sizeof(errbuf)) ||
	    session_backup_config(&cfg, monitor_trunk_vmm, dfd, j->point_fd,
	    reach, errbuf, sizeof(errbuf)) != 0 ||
	    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("monitor: place: no backup VM: %s", errbuf);
		return (-1);
	}
	if (reach != 0 && session_net_open(&cfg, errbuf, sizeof(errbuf)) !=
	    0) {
		warnx("monitor: place: no port for the backup VM: %s", errbuf);
		session_vm_files_close(&cfg);
		return (-1);
	}
	pid = monitor_launch(&cfg);
	session_vm_files_close(&cfg);
	/* The switch end the trunk's, the VMM's end its own now. */
	if (pid >= 0 && cfg.net_port > 0) {
		monitor_place.port = cfg.net_port;
		monitor_place.reach = cfg.reach;
		cfg.net_port = 0;
	}
	session_net_close(&cfg);
	if (pid < 0) {
		warnx("monitor: place: the backup VM did not start");
		(void)session_cleanup(BACKUP_NAME);
		return (-1);
	}
	monitor_out_take(&monitor_place_out, &monitor_out_main, "place");
	monitor_place.vmm = pid;
	monitor_place.killed = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0) {
		monitor_place_kill("no answer for its child");
		(void)close(cfg.bus_fd);
		goto out;
	}
	pid = monitor_place_fork(j, cv[1], cfg.bus_fd);
	(void)close(cfg.bus_fd);	/* the child's now */
	if (pid < 0) {
		warn("monitor: place: fork");
		monitor_place_kill("no child for it");
		goto out;
	}
	monitor_place.child = pid;
	monitor_place.ch = cv[0];
	cv[0] = -1;
	monitor_place.child_done = monitor_place.killed = 0;
	monitor_place.moving = 0;
	monitor_place.by_ms = j->by_ms;
	monitor_place.late = 0;
	monitor_place.mode = j->mode;
	monitor_place.running = 1;
	rc = 0;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	return (rc);
}

/* tm_place_begin's write and launch, for monitor_place_start. */
struct monitor_place_go {
	int		 sfd, dfd, reach;
	struct place_job *j;
};

static int
monitor_place_rec_put(void *arg, const struct keys_place_rec *r)
{
	const struct monitor_place_go	*bc = arg;
	int				 rc;

	rc = monitor_keys_place_write(bc->sfd, r);
	monitor_store_time_put();
	return (rc);
}

static int
monitor_place_go(void *arg, const struct keys_place_rec *r)
{
	const struct monitor_place_go	*bc = arg;

	bc->j->rec = *r;
	return (monitor_place_launch(bc->j, bc->dfd, bc->reach));
}

/*
 * A job on the place: the record read (none: nothing), something new
 * for a copy (tm_copy_new), a candidate disk not tried this round, a
 * copy's record marked unclean (a scrub's not: it writes no copy), the
 * VM launched, the child forked.  0 when one runs, -1 when none could,
 * 1 when it waits (a network place's port, the net VM or the uplink's
 * carrier not ready yet), 2 a network place with no network: again at
 * the retry.
 */
static int
monitor_place_start(int mode)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	struct monitor_session		*ms;
	struct points_found		*f = monitor_point_found;
	struct place_job		 j;
	char				 dev[64];
	const char			*label;
	dev_t				 devs[MONITOR_PLACE_DISKS];
	struct tm_clock			 ck;
	struct keys_place_rec		*rec;
	time_t				 copied;
	struct monitor_place_go		 bc;
	struct stat			 st;
	size_t				 n, i;
	long				 np, pick, nw;
	int				 sfd = -1, dfd = -1, pfd = -1, afd = -1;
	int				 rc = -1, r, net;

	memset(&j, 0, sizeof(j));
	j.keys_fd = -1;
	/* The record on the secrets' page: the copy child forks with it. */
	if ((ms = monitor_place_home(&label)) == NULL ||
	    (rec = monitor_keys_place_scratch()) == NULL)
		return (-1);
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if ((r = monitor_keys_place(sfd, rec)) != 0) {
		if (r < 0)
			warnx("monitor: place: the record does not open");
		goto out;			/* none: no VM, ever */
	}
	/* F6's absent: the place the record names, and its newest copy. */
	monitor_place.kind = rec->kind;
	memcpy(monitor_place.newest, rec->anchor.hour,
	    sizeof(monitor_place.newest));
	monitor_place.newest[sizeof(monitor_place.newest) - 1] = '\0';
	monitor_place.pending = (rec->flags & KEYS_PLACE_PENDING) != 0;
	/*
	 * An NFS or SMB place: the backup VM's own port on the net
	 * VM's switch, of the booted world's reach.  With no such path no
	 * job runs, and F6 says so: never "absent", never dom0's tap.  A port
	 * the net VM has not dropped yet waits for the next round.
	 */
	/* An uplink with no carrier routes nothing; one unread yet, wait. */
	net = tm_place_net(rec->kind, net_trunk_nat_path(0,
	    monitor_trunk_can_run(), monitor_uplink > 0 &&
	    monitor_carrier.state != 0, 0, 0, BACKUP_UID) ==
	    SESSION_NET_SWITCH, ms->reach);
	if (net == TM_NET_NO) {
		if (!monitor_place.nonet)
			warnx("monitor: place: no network for the backup VM");
		monitor_place.nonet = 1;
		rc = 2;			/* again at the retry */
		goto out;
	}
	monitor_place.nonet = 0;
	if (net == TM_NET_SWITCH && (monitor_place.port != -1 ||
	    monitor_place.held))
		goto out;
	/* The net VM routes the port once it is ready: the job waits. */
	if (net == TM_NET_SWITCH && (!monitor_trunk.ready ||
	    monitor_carrier.state != 1)) {
		rc = 1;
		goto out;
	}
	if (mode == PLACE_JOB_COPY) {
		if ((np = points_find(sfd, monitor_points_name, NULL, label,
		    monitor_store_one.tv_sec, points_top(time(NULL)), f,
		    POINTS_MAX)) <= 0 || (nw = tm_points_newest(f, np,
		    time(NULL), monitor_time_synced)) < 0 ||
		    points_hour(f[nw].hour, j.hour) != 0 ||
		    !tm_copy_new(rec, j.hour) ||
		    (pfd = openat(sfd, f[nw].name, O_RDONLY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0)
			goto out;		/* nothing new to copy: no VM */
	}
	/* A USB place's disk; a network place has none. */
	n = net == TM_NET_NONE ? monitor_place_disks(d, MONITOR_PLACE_DISKS) :
	    0;
	for (i = 0; i < n; i++)
		devs[i] = d[i].dev;
	while (dfd < 0 && (pick = tm_round_pick(&monitor_place.r, mode, devs,
	    n)) >= 0) {
		(void)snprintf(dev, sizeof(dev), "/dev/%s", d[pick].name);
		if ((dfd = open(dev, O_RDWR | O_EXCL | O_CLOEXEC |
		    O_NOCTTY)) >= 0)
			monitor_place.disk = d[pick].dev;
		else if (mode == PLACE_JOB_SCRUB)
			break;		/* the place's own disk alone */
	}
	if (dfd < 0 && net == TM_NET_NONE)
		goto absent;			/* no disk to try: the round ends */
	if (net == TM_NET_SWITCH)
		monitor_place.disk = 0;
	if (monitor_keys_anchor_name(label, monitor_place.anchor) != 0)
		goto out;
	afd = openat(sfd, monitor_place.anchor, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC);
	j.mode = mode;
	j.point_fd = pfd;
	j.anchor_fd = afd;
	j.now = time(NULL);
	/* Its end from the home's size, not from anything the child says. */
	j.by_ms = tm_place_by((uint64_t)monitor_now_ms(),
	    fstat(ms->dc_home.img_fd, &st) == 0 ? (uint64_t)st.st_blocks *
	    512 : 0);
	/* The place's thinning waits for the clock as the store's does. */
	if (rec->anchor.copy[0] == '\0' ||
	    points_hour_parse(rec->anchor.hour, &copied) != 0)
		copied = 0;
	monitor_clock(ms, copied, &ck);
	j.thin_wait = !ck.thin;
	/* A copy unclean until it ends, a power cut leaving it so (begin). */
	bc.sfd = sfd;
	bc.dfd = dfd;
	bc.reach = net == TM_NET_SWITCH ? ms->reach : 0;
	bc.j = &j;
	if ((r = tm_place_begin(rec, &j.rec, mode, &monitor_place.was,
	    monitor_place_rec_put, monitor_place_go, &bc)) == -1)
		warnx("monitor: place: the record is not written");
	rc = r == 0 ? 0 : -1;
	/* The point the copy reads is the one the anchor moves to. */
	if (rc == 0 && pfd >= 0) {
		monitor_place.point_fd = pfd;
		pfd = -1;
	}
	goto out;
absent:
	if (!monitor_place.have_last)
		warnx("monitor: place: %s not there, newest copy %s",
		    place_kind_name(rec->kind), monitor_place.newest[0] !=
		    '\0' ? monitor_place.newest : "none");
out:
	explicit_bzero(rec, sizeof(*rec));
	explicit_bzero(&j, sizeof(j));
	if (dfd >= 0)
		(void)close(dfd);	/* the VMM's open holds O_EXCL */
	if (pfd >= 0)
		(void)close(pfd);
	if (afd >= 0)
		(void)close(afd);
	if (sfd >= 0)
		(void)close(sfd);
	return (rc);
}

/*
 * The anchor child: the point file the copy read (pfd), cloned
 * over the anchor in the store (place_anchor_move), its fields from a,
 * written to 3.  Its fds at 3 (the answer), 4 (the store) and 5 (the
 * point); no bus, nothing of the VM's: the copy child that spoke to it is
 * gone.
 */
static pid_t
monitor_anchor_fork(int ch, int sfd, int pfd,
    const struct keys_place_anchor *a)
{
	struct keys_place_anchor	na = *a;
	int				src[3], h[3], i;
	pid_t				pid;

	if ((pid = fork()) != 0)
		return (pid);
	src[0] = ch;
	src[1] = sfd;
	src[2] = pfd;
	for (i = 0; i < 3; i++)
		if ((h[i] = fcntl(src[i], F_DUPFD_CLOEXEC, 10)) < 0)
			_exit(1);
	for (i = 0; i < 3; i++)
		if (dup3(h[i], 3 + i, O_CLOEXEC) != 3 + i)
			_exit(1);
	closefrom(6);
	if (place_anchor_move(4, monitor_place.anchor, 5, &na) != 0)
		_exit(1);
	_exit(writen(3, &na, sizeof(na)) == 0 ? 0 : 1);
}

/* The copy's point file closed: its job's end. */
static void
monitor_place_point_close(void)
{
	if (monitor_place.point_fd >= 0)
		(void)close(monitor_place.point_fd);
	monitor_place.point_fd = -1;
}

/*
 * A copy's published (monitor_place.o): its anchor moved next, in the
 * anchor child, to the point file the copy read, the job's slot its
 * until it is reaped.  0, or -1: no child, the anchor not moved.
 */
static int
monitor_place_move(void)
{
	int	sfd, pfd, cv[2] = { -1, -1 }, rc = -1;
	pid_t	pid;

	pfd = monitor_place.point_fd;
	monitor_place.point_fd = -1;
	if (pfd < 0 || (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		if (pfd >= 0)
			(void)close(pfd);
		return (-1);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0)
		goto out;
	if ((pid = monitor_anchor_fork(cv[1], sfd, pfd,
	    &monitor_place.o.anchor)) < 0) {
		warn("monitor: place: the anchor's fork");
		goto out;
	}
	monitor_place.child = pid;
	monitor_place.ch = cv[0];
	cv[0] = -1;
	monitor_place.child_done = 0;
	monitor_place.moving = 1;
	rc = 0;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	if (pfd >= 0)
		(void)close(pfd);
	(void)close(sfd);
	return (rc);
}

/*
 * The child and the VM reaped: a copy's anchor moved next (the anchor
 * child, monitor_place_move); then the result merged into the record.
 */
static void
monitor_place_finish(void)
{
	struct keys_place_rec		 r;
	struct keys_place_anchor	 a;
	struct place_out		 o;
	struct tm_merged		 m;
	ssize_t				 got;
	int				 sfd, have;

	memset(&o, 0, sizeof(o));
	if (monitor_place.moving) {
		/* The anchor child's: the new anchor's fields, or nothing. */
		got = read(monitor_place.ch, &a, sizeof(a));
		(void)close(monitor_place.ch);
		monitor_place.ch = -1;
		monitor_place.moving = 0;
		monitor_place.child = -1;
		o = monitor_place.o;
		explicit_bzero(&monitor_place.o, sizeof(monitor_place.o));
		if (got == (ssize_t)sizeof(a))
			o.anchor = a;
		place_anchor_end(&o, got == (ssize_t)sizeof(a));
		goto merge;
	}
	got = read(monitor_place.ch, &o, sizeof(o));
	(void)close(monitor_place.ch);
	monitor_place.ch = -1;
	if (got == (ssize_t)sizeof(o))
		place_out_take(&o);
	else {
		memset(&o, 0, sizeof(o));
		o.code = monitor_place.late ? PLACE_LATE :
		    monitor_place.killed ? PLACE_UNREACHABLE : PLACE_FAILED;
		(void)snprintf(o.why, sizeof(o.why), "%s",
		    monitor_place.late ? "took too long: killed past its end" :
		    monitor_place.killed ? "the copy killed" :
		    "the copy child died");
	}
	monitor_out_close(&monitor_place_out);
	(void)session_cleanup(BACKUP_NAME);
	monitor_place.child = -1;
	if (!(o.code == PLACE_COPIED && monitor_place.mode == PLACE_JOB_COPY &&
	    !monitor_place.killed))
		monitor_place_point_close();	/* no anchor to move */
	if (monitor_place.mode == PLACE_JOB_MAKE) {
		monitor_place.running = 0;
		monitor_place_made(&o);
		return;
	}
	/* Published: the anchor next, before the record. */
	if (o.code == PLACE_COPIED && monitor_place.mode == PLACE_JOB_COPY &&
	    !monitor_place.killed) {
		monitor_place.o = o;
		if (monitor_place_move() == 0)
			return;
		explicit_bzero(&monitor_place.o, sizeof(monitor_place.o));
		place_anchor_end(&o, 0);
	}
merge:
	monitor_place.running = 0;
	monitor_place.last = o;
	monitor_place.have_last = 1;
	/* A scrub's why: "no copy to scrub" is not a scrub of one. */
	warnx("monitor: place: %s%s%s%s%s", place_code_name(o.code),
	    o.code == PLACE_COPIED && o.whole ? ", whole" : "",
	    o.checked ? ", its base read back whole first (cut short last "
	    "time)" : "", monitor_place.mode == PLACE_JOB_SCRUB &&
	    o.why[0] != '\0' ? ": " : "", monitor_place.mode ==
	    PLACE_JOB_SCRUB ? o.why : "");
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	/* The record as it is now: a password change may have moved it. */
	have = monitor_keys_place(sfd, &r) == 0;
	if (!have)
		memset(&r, 0, sizeof(r));	/* the merge's verdicts alone */
	tm_place_merge(&r, &o, monitor_place.mode, monitor_place.was,
	    monitor_place.killed, (int64_t)time(NULL), &m);
	if (have) {
		monitor_place.pending = (r.flags & KEYS_PLACE_PENDING) != 0;
		if (monitor_keys_place_write(sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		monitor_store_time_put();
	}
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	if (o.code == PLACE_DAMAGED || o.bad[0] != '\0')
		warnx("monitor: place: a copy is damaged: the next copy whole");
	if (m.due && o.code == PLACE_COPIED)
		warnx("monitor: place: a scrub is due");
	tm_round_end(&monitor_place.r, monitor_place.mode, &o, &m,
	    monitor_place.disk, (uint64_t)monitor_now_ms(),
	    MONITOR_PLACE_RETRY_MS);
}

/*
 * The re-wrap child: the job's keys, home key, label and password, its
 * answer at 3, nothing else of the monitor's.
 */
static pid_t
monitor_rewrap_fork(struct keys_place *p, const char *pass, int ch)
{
	struct monitor_rewrap_out	o;
	pid_t				pid;
	int				h;

	if ((pid = fork()) != 0)
		return (pid);
	if ((h = fcntl(ch, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    dup3(h, PLACE_FD_CH, O_CLOEXEC) != PLACE_FD_CH)
		_exit(1);
	closefrom(PLACE_FD_CH + 1);
	memset(&o, 0, sizeof(o));
	if (keys_place_rekey(p) != 0 ||
	    keys_place_header(p, pass, o.hdr, sizeof(o.hdr)) != sizeof(o.hdr))
		_exit(1);
	memcpy(o.master, p->master, sizeof(o.master));
	o.gen = p->gen;
	explicit_bzero(p, sizeof(*p));
	(void)writen(PLACE_FD_CH, &o, sizeof(o));
	explicit_bzero(&o, sizeof(o));
	_exit(0);
}

/*
 * An unlock granted with pass: when the world's place's header was
 * wrapped under another password (the record's screen hash not the
 * boot's), or the record keeps none (made before it did: keys.h), the
 * re-wrap child.  One at a time; the next unlock tries again.
 */
static void
monitor_place_rewrap(const char *pass)
{
	struct keys_place_rec	 r;
	struct keys_place	 p;
	struct monitor_session	*ms;
	uint8_t			 sh[KEYS_SCREEN_HASH_LEN];
	const char		*label;
	int			 sfd, cv[2] = { -1, -1 };
	pid_t			 pid;

	if (monitor_rewrap.pid != -1 ||
	    (ms = monitor_place_home(&label)) == NULL ||
	    monitor_keys_screen_hash(sh, sizeof(sh)) != 0 ||
	    (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	memset(&p, 0, sizeof(p));
	if (monitor_keys_place(sfd, &r) != 0 ||
	    (timingsafe_bcmp(r.screen, sh, sizeof(sh)) == 0 &&
	    !keys_place_hdr_none(r.hdr)))
		goto out;		/* none, or kept under this one */
	p = r.place;
	(void)strlcpy(p.label, label, sizeof(p.label));
	if (monitor_keys_home_key(p.home, sizeof(p.home)) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cv) != 0 ||
	    fcntl(cv[0], F_SETFL, O_NONBLOCK) != 0)
		goto out;
	if ((pid = monitor_rewrap_fork(&p, pass, cv[1])) < 0) {
		warn("monitor: place: the re-wrap's fork");
		goto out;
	}
	warnx("monitor: place: %s: the header re-wrapped",
	    keys_place_hdr_none(r.hdr) ? "the record keeps no header" :
	    "a new password");
	monitor_rewrap.pid = pid;
	monitor_rewrap.ch = cv[0];
	monitor_rewrap.done = 0;
	monitor_rewrap.from = r.place.gen;
	cv[0] = -1;
out:
	if (cv[0] >= 0)
		(void)close(cv[0]);
	if (cv[1] >= 0)
		(void)close(cv[1]);
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(sh, sizeof(sh));
	(void)close(sfd);
}

/*
 * The re-wrap child reaped: the record, if its generation is still the
 * one rekeyed, pending: the old master kept (the place's headers' until
 * the next job writes the new ones), the new master, generation and
 * header, the boot's screen hash.
 */
static void
monitor_rewrap_finish(void)
{
	struct monitor_rewrap_out	o;
	struct keys_place_rec		r;
	ssize_t				got;
	int				sfd;

	got = read(monitor_rewrap.ch, &o, sizeof(o));
	(void)close(monitor_rewrap.ch);
	monitor_rewrap.ch = -1;
	monitor_rewrap.pid = -1;
	if (got != (ssize_t)sizeof(o)) {
		warnx("monitor: place: the re-wrap child died");
		explicit_bzero(&o, sizeof(o));
		return;
	}
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		explicit_bzero(&o, sizeof(o));
		return;
	}
	if (monitor_keys_place(sfd, &r) == 0 &&
	    r.place.gen == monitor_rewrap.from && o.gen == r.place.gen + 1 &&
	    monitor_keys_screen_hash(r.screen, sizeof(r.screen)) == 0) {
		if (!(r.flags & KEYS_PLACE_PENDING))
			memcpy(r.old, r.place.master, sizeof(r.old));
		memcpy(r.place.master, o.master, sizeof(o.master));
		r.place.gen = o.gen;
		memcpy(r.hdr, o.hdr, sizeof(r.hdr));
		r.flags |= KEYS_PLACE_PENDING;
		if (monitor_keys_place_write(sfd, &r) != 0)
			warnx("monitor: place: the record is not written");
		else {
			monitor_place.pending = 1;
			tm_round_poke(&monitor_place.r);	/* the headers */
		}
		monitor_store_time_put();
	}
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&o, sizeof(o));
	(void)close(sfd);
}

/*
 * Each pass: a job's end merged once both are reaped; else, poked or a
 * scrub due, the next job.  Never during a point: the point's child
 * holds the store's device suspended.
 */
static void
monitor_place_tick(void)
{
	int	mode, r;

	if (monitor_rewrap.pid != -1 && monitor_rewrap.done)
		monitor_rewrap_finish();
	if (monitor_place.child != -1) {
		switch (tm_place_tick((uint64_t)monitor_now_ms(),
		    monitor_place.by_ms, monitor_place.killed,
		    monitor_place.child_done, monitor_place.done_ms,
		    monitor_place.vmm != -1)) {
		case TM_TICK_END:
			monitor_place_finish();
			break;
		case TM_TICK_LATE:
			monitor_place.late = 1;
			monitor_place_kill("past its time");
			break;
		case TM_TICK_VMM:
			(void)kill(monitor_place.vmm, SIGKILL);
			break;
		}
		return;
	}
	/* Points off: no copy, but a header the place still needs. */
	monitor_place.r.off = !monitor_points_on() && !monitor_place.pending;
	if (monitor_quit || !monitor_store_timed || monitor_point.pid != -1 ||
	    monitor_place.vmm != -1 || (mode = tm_round_next(&monitor_place.r,
	    (uint64_t)monitor_now_ms())) < 0)
		return;
	if ((r = monitor_place_start(mode)) == 1 || r == 2)
		tm_round_wait(&monitor_place.r, mode,
		    (uint64_t)monitor_now_ms(), r == 1 ?
		    MONITOR_PLACE_WAIT_MS : MONITOR_PLACE_RETRY_MS);
	else if (r != 0)
		tm_round_over(&monitor_place.r, mode);
}

/*
 * A block device's uevent: a USB whole disk's add starts a round (a job
 * runs only with something new, tm_copy_new); the place's disk's remove
 * said, and its job killed (the place unclean: its flag stays); its
 * medium changed, its job killed and the round anew.
 */
static void
monitor_place_uevent(const char *buf, size_t n)
{
	switch (tm_uevent(buf, n, monitor_place.disk)) {
	case TM_UE_USB_ADD:
		tm_round_poke(&monitor_place.r);
		break;
	case TM_UE_PULLED:
		/*
		 * Said with no copy too: one may have failed on it first.
		 * The anchor's move needs no disk: the copy is published.
		 */
		if (monitor_place.child != -1 && !monitor_place.moving)
			monitor_place_kill("the place's disk was pulled");
		else
			warnx("monitor: place: the place's disk was pulled");
		break;
	case TM_UE_CHANGED:
		/* Its writes else the other card's: the job dies now. */
		if (monitor_place.child != -1 && !monitor_place.moving)
			monitor_place_kill("the place's medium changed");
		else
			warnx("monitor: place: the place's medium changed");
		tm_round_poke(&monitor_place.r);	/* found anew */
		break;
	}
}

/*
 * vmm-gfx's cgroup, once vmm-gfx and its VMM are both reaped: the blobs
 * the VMM still maps stay charged to it until then.  Its removal is
 * tried once, so one that fails is said.
 */
static void
monitor_gfx_cgroup_ends(struct monitor_session *ms)
{
	if (mon_gfx_cgroup_ends(&ms->gfx, ms->active) &&
	    session_gfx_cleanup(ms->name) != 0)
		warnx("vmm-gfx %s: its cgroup stays", ms->name);
}

static void	monitor_vm_gpu_end(struct monitor_session *, int);

/*
 * Release what a session holds in the monitor: its port and its layer-2
 * dm-crypt mappings.  Called from every session-exit path (reap,
 * kill-all, DESTROY, and the create failure paths), and by
 * monitor_image_setup on its own failure, before the port is made: the
 * mapping is host-global kernel state, so it must come down
 * unconditionally whenever the session it belongs to goes away.  Safe to
 * call twice.  The template lock is not here: each path says whether its
 * end was clean.
 */
static void
monitor_session_release(struct monitor_session *ms)
{
	int	mapped = ms->have_dc || ms->have_dc_home, slot;

	/* A whole GPU not given back by its reap: a launch that never ran. */
	monitor_vm_gpu_end(ms, -1);

	/* Its last lines out, before its end's own. */
	monitor_out_close(&ms->out);
	/*
	 * A client of the gfx VM: its slot's DEL owed, sent by the tick; the
	 * slot is free once the gfx VM's VMM takes it.  Its end pipe closed.
	 */
	if ((slot = mon_gfxvm_release(&monitor_gfxvm,
	    (int)(ms - msessions))) != 0) {
		warnx("gfx VM: slot %d: %s ended; its DEL owed", slot,
		    ms->name);
		mon_gfx_kill(&ms->gfx);
	}
	if (ms->port != -1 && !ms->held) {
		/*
		 * If the net VM was told of the port, its DEL goes there and
		 * the slot is held, the port open, until the DROPPED;
		 * otherwise the control DEL, if the trunk took the port --
		 * one that fails ends the trunk, and the next takes only the
		 * live ports -- and the port is closed.
		 */
		switch (net_trunk_release(&monitor_trunk, monitor_slot_tag(ms),
		    (uint64_t)monitor_now_ms())) {
		case 1:
			ms->held = 1;
			warnx("trunk: tag %u held until the net VM drops it",
			    (unsigned)monitor_slot_tag(ms));
			break;
		case -1:
			monitor_trunk_kill("failed a control DEL");
			/* FALLTHROUGH */
		default:
			(void)close(ms->port);
			ms->port = -1;
			break;
		}
	}
	/*
	 * A nat session's conntrack entries and its cap's count go with it
	 * (its /30 is its uid's): a dead session's flows hold no room for
	 * days, and a uid used again is never held past its cap.
	 */
	if (ms->nat) {
		if (net_nat_ct_flush(ms->uid) != 0)
			warn("session %s: flush its conntrack entries",
			    ms->name);
		ms->nat = 0;
	}
	/*
	 * Its home's point child may hold the device suspended: the home is
	 * closed after the child's reap and the resume (monitor_points_tick),
	 * never while suspended.
	 */
	if (ms->have_dc_home && monitor_point.pid != -1 &&
	    monitor_point.slot == (int)(ms - msessions)) {
		monitor_point.held = ms->dc_home;
		monitor_point.have_held = 1;
		ms->have_dc_home = 0;
		if (!monitor_point.killed) {
			(void)kill(monitor_point.pid, SIGKILL);
			monitor_point.killed = 1;
		}
	}
	if (ms->have_dc_home) {
		(void)dmcrypt_close(&ms->dc_home);
		ms->have_dc_home = 0;
	}
	if (ms->have_dc) {
		(void)dmcrypt_close(&ms->dc);
		ms->have_dc = 0;
	}
	/* What rescue's swmtool open left mapped goes with rescue. */
	if (privsep_rescue[0] != '\0' && strcmp(ms->name, privsep_rescue) == 0)
		mapped |= dmcrypt_reap(DMCRYPT_OPEN_PREFIX) == 0;
	/* Closed, so written: its use moved the times the store keeps one. */
	if (mapped)
		monitor_store_stamp();
}

/*
 * A held slot freed: the net VM dropped its tag, or the trunk that held
 * its port is gone.  Its switch end is closed; the slot takes a session
 * again.
 */
static void
monitor_held_free(struct monitor_session *ms)
{
	if (!ms->held)
		return;
	if (ms->port != -1)
		(void)close(ms->port);
	ms->port = -1;
	ms->held = 0;
}

/*
 * The backup VM gone: its port, NET_TAG_BACKUP, released as a session's
 * is (monitor_session_release): held until the net VM drops the tag, or
 * closed now.
 */
static void
monitor_place_port_release(void)
{
	if (monitor_place.port == -1 || monitor_place.held)
		return;
	switch (net_trunk_release(&monitor_trunk, NET_TAG_BACKUP,
	    (uint64_t)monitor_now_ms())) {
	case 1:
		monitor_place.held = 1;
		break;
	case -1:
		monitor_trunk_kill("failed a control DEL");
		/* FALLTHROUGH */
	default:
		(void)close(monitor_place.port);
		monitor_place.port = -1;
		break;
	}
}

/* The backup VM's held port freed, as monitor_held_free a slot's. */
static void
monitor_place_port_free(void)
{
	if (!monitor_place.held)
		return;
	if (monitor_place.port != -1)
		(void)close(monitor_place.port);
	monitor_place.port = -1;
	monitor_place.held = 0;
}

/* Every held slot freed: the trunk's reap, the monitor's end. */
static void
monitor_held_free_all(void)
{
	int	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		monitor_held_free(&msessions[i]);
	monitor_place_port_free();
}

static void
monitor_sigchld(int sig)
{
	(void)sig;
	/* Just interrupt poll() — reap happens in the main loop. */
}

/*
 * SIGTERM/SIGINT: request an orderly shutdown.  The handler only sets
 * a flag (async-signal-safe); the loop forwards the signal to the
 * compositor so teardown flows through the normal DESTROY requests.
 */
/* monitor_quit is declared above readn(), which checks it on EINTR. */

/*
 * Compositor child pid.  Cleared by reap_sessions() the moment the
 * compositor is reaped so the quit path can never signal a recycled
 * pid as root.
 */
static pid_t			monitor_child_pid = -1;

/*
 * Set when the compositor exits with PRIVSEP_EXIT_POWEROFF (dom0 power
 * button) or, as PID 1, PRIVSEP_EXIT_CONFIG (a config it refused).  Read
 * on the monitor's exit path: after the sessions and seat are down,
 * reboot(RB_POWER_OFF) as PID 1 (privsep_power_off) instead of the
 * reboot or _exit(0) it would do.
 */
static int			monitor_poweroff;

/*
 * Record the compositor's exit status: note a poweroff request; say a
 * reboot one (PRIVSEP_EXIT_REBOOT), which the exit path does as PID 1 on
 * any exit but a power off; say a crash, marked on swmdata for the next
 * boot's alert when PID 1 has it mounted.
 */
static void
note_compositor_exit(int status)
{
	monitor_child_pid = -1;
	(void)monitor_crash_mark(getpid() == 1 && monitor_time_dir != -1 ?
	    MONITOR_BOOT_LOG_DIR : NULL, status, monitor_quit);
	if (!WIFEXITED(status))
		return;
	if (WEXITSTATUS(status) == PRIVSEP_EXIT_POWEROFF) {
		warnx("monitor: the compositor asked to power off");
		monitor_poweroff = 1;
	}
	if (WEXITSTATUS(status) == PRIVSEP_EXIT_REBOOT)
		warnx("monitor: the compositor asked to reboot");
	if (WEXITSTATUS(status) == PRIVSEP_EXIT_CONFIG && getpid() == 1) {
		warnx("monitor: the compositor refused its config; powering "
		    "off, as a reboot would refuse it again");
		monitor_poweroff = 1;
	}
}

/*
 * The battery: the monitor's, the
 * box's init alone, so the firmware run through the EC each read stalls
 * the monitor's loop, never the compositor's.  Every system battery
 * (type Battery, scope not Device: a HID mouse's capacity is a control
 * transfer to it), the fullest counted -- a ThinkPad drains one before
 * the other -- each MONITOR_BAT_DRAIN_MS while one discharges, each
 * MONITOR_BAT_AC_MS otherwise.  Discharging, at
 * BAT_LOW_PCT or below ALERT_BATTERY_LOW, at BAT_OFF_PCT or below
 * ALERT_BATTERY_OFF, both amber ("Amber band, urgent words"), each once
 * a crossing and again only once it charged back above; at BAT_DOWN_PCT
 * or below the clean power-off, its alert first if it was not up, the
 * monitor's quit path ("Power off cleanly"; sleep is not offered).
 */
#define MONITOR_BAT_DRAIN_MS	30000
#define MONITOR_BAT_AC_MS	300000
#define BAT_LOW_PCT		15
#define BAT_OFF_PCT		5
#define BAT_DOWN_PCT		3
static long long	monitor_bat_next;
static int		monitor_bat_said;	/* the last level raised; 0 */
static long long	monitor_bat_down;	/* when 3% was read; 0 none */
static long long	monitor_bat_polled;	/* the last poll's time */
#define MONITOR_BAT_EVENT_MS	5000	/* an event's poll: so far apart */

/*
 * One poll under sysroot (/sys) at now: 0 for nothing done or no
 * battery, the alert code raised, or 1 for the power-off begun
 * (privsep.h, its unit test's).
 */
int
monitor_battery(const char *sysroot, long long now)
{
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX];
	FILE		*f;
	int		 pct = -1, drain = 0, mains = 0, online = 0, i, rv = 0;

	if (now < monitor_bat_next)
		return (0);
	monitor_bat_polled = now;
	(void)snprintf(path, sizeof(path), "%s/class/power_supply", sysroot);
	if ((d = opendir(path)) == NULL) {
		monitor_bat_next = now + MONITOR_BAT_AC_MS;
		return (0);
	}
	while ((de = readdir(d)) != NULL) {
		static const char *const	at[] = { "type", "scope",
			"capacity", "status" };
		char				a[4][32];

		if (de->d_name[0] == '.')
			continue;
		for (i = 0; i < 4; i++) {
			a[i][0] = '\0';
			(void)snprintf(path, sizeof(path),
			    "%s/class/power_supply/%s/%s", sysroot, de->d_name,
			    at[i]);
			if (strcmp(at[i], "capacity") == 0 &&
			    (strcmp(a[0], "Battery") != 0 ||
			    strcmp(a[1], "Device") == 0))
				break;		/* read no device's capacity */
			if ((f = fopen(path, "re")) == NULL)
				continue;
			if (fgets(a[i], sizeof(a[i]), f) == NULL)
				a[i][0] = '\0';
			a[i][strcspn(a[i], "\n")] = '\0';
			(void)fclose(f);
		}
		if (strcmp(a[0], "Mains") == 0) {	/* AC: online or not */
			mains = 1;
			(void)snprintf(path, sizeof(path),
			    "%s/class/power_supply/%s/online", sysroot,
			    de->d_name);
			if ((f = fopen(path, "re")) != NULL) {
				if (fgetc(f) == '1')
					online = 1;
				(void)fclose(f);
			}
			continue;
		}
		if (i < 4 || a[2][0] == '\0')
			continue;
		i = (int)strtol(a[2], NULL, 10);
		if (i >= 0 && i <= 100 && i > pct)
			pct = i;
		if (strcmp(a[3], "Discharging") == 0)
			drain = 1;
	}
	(void)closedir(d);
	if (mains && !online)
		drain = 1;	/* "AC offline means draining" */
	monitor_bat_next = now + (drain ? MONITOR_BAT_DRAIN_MS :
	    MONITOR_BAT_AC_MS);
	if (pct < 0 || !drain || pct > BAT_DOWN_PCT)
		monitor_bat_down = 0;
	if (pct < 0)
		return (0);
	if (pct > BAT_LOW_PCT)
		monitor_bat_said = 0;
	else if (pct > BAT_OFF_PCT && monitor_bat_said == BAT_OFF_PCT)
		monitor_bat_said = BAT_LOW_PCT;
	if (!drain)
		return (0);
	if (pct <= BAT_DOWN_PCT) {
		if (monitor_poweroff && monitor_quit)
			return (0);	/* begun */
		/*
		 * Said first, its alert if none was up; and only on the next
		 * poll still at it ("Confirm on the next poll"), a draining
		 * poll's 30 s on -- not an event's, which the firmware sends
		 * in a burst, its 0 cached the second (battery.c) -- as a
		 * glitch at boot or a battery's insert reads 0 for a moment.
		 */
		if (monitor_bat_down != 0 &&
		    now - monitor_bat_down < MONITOR_BAT_DRAIN_MS)
			return (0);	/* not yet the next poll */
		if (monitor_bat_down == 0) {
			monitor_bat_down = now > 0 ? now : 1;
			warnx("monitor: battery at %d%%, draining: powering "
			    "off if the next poll agrees", pct);
			if (monitor_bat_said == BAT_OFF_PCT)
				return (0);
			monitor_bat_said = BAT_OFF_PCT;
			mon_async_raise(&monitor_alerts, ALERT_BATTERY_OFF,
			    ALERT_OBJ_NONE, NULL, (uint64_t)now);
			return ((int)ALERT_BATTERY_OFF);
		}
		warnx("monitor: battery at %d%%, draining: powering off", pct);
		monitor_poweroff = 1;
		monitor_quit = 1;
		return (1);
	}
	if (pct <= BAT_OFF_PCT && monitor_bat_said != BAT_OFF_PCT) {
		monitor_bat_said = BAT_OFF_PCT;
		rv = (int)ALERT_BATTERY_OFF;
	} else if (pct <= BAT_LOW_PCT && monitor_bat_said == 0) {
		monitor_bat_said = BAT_LOW_PCT;
		rv = (int)ALERT_BATTERY_LOW;
	}
	if (rv != 0) {
		warnx("monitor: battery at %d%%, draining", pct);
		mon_async_raise(&monitor_alerts, (uint32_t)rv, ALERT_OBJ_NONE,
		    NULL, (uint64_t)now);
	}
	return (rv);
}

/*
 * The dom0's log: PID 1 points every
 * stderr at /dev/kmsg, and this reads it back, one record a read, for
 * the log on swmdata below and the F3 panel's LOG_TAIL.  fn has each
 * record kfd holds now, from where kfd last read; a record overwritten
 * under the reader (EPIPE) is skipped.
 */
static void
monitor_kmsg_read(int kfd, void (*fn)(char *, size_t, void *), void *arg)
{
	char	rec[8192];
	ssize_t	n;

	for (;;) {
		n = read(kfd, rec, sizeof(rec) - 1);
		if (n < 0 && errno == EPIPE)
			continue;
		if (n <= 0)
			break;
		rec[n] = '\0';
		fn(rec, (size_t)n, arg);
	}
}

/* Every record the kernel log holds, from its start. */
static void
monitor_kmsg_each(void (*fn)(char *, size_t, void *), void *arg)
{
	int	kfd;

	if ((kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
		return;
	monitor_kmsg_read(kfd, fn, arg);
	(void)close(kfd);
}

/*
 * A /dev/kmsg record's text when userspace wrote it, else NULL: the
 * header is "pri,seq,time,flags;" and a kernel record's facility (pri's
 * high bits) is 0, which a writer cannot claim (the kernel makes it
 * LOG_USER).  The text ends at the record's first newline; the lines
 * after it are the record's dictionary.  rec is NUL-terminated, cut.
 */
char *
kmsg_user_text(char *rec)
{
	char	*semi, *end;
	long	 pri;

	errno = 0;
	pri = strtol(rec, &end, 10);
	if (errno != 0 || end == rec || *end != ',' || pri < 0 ||
	    (pri >> 3) == 0 || (semi = strchr(end, ';')) == NULL)
		return (NULL);
	semi++;
	semi[strcspn(semi, "\n")] = '\0';
	return (semi);
}

/*
 * The log: PID 1's, on swmdata, the last MONITOR_BOOT_LOGS boots kept
 * and the older rotated out, so a metal box
 * with no serial console leaves its record behind.  At the loop's start,
 * with swmdata mounted (monitor_time_dir open), the boots before are
 * rotated, the kernel log so far is written to boot-0.log in one sync,
 * and, O_APPEND | O_SYNC, each record after as the loop hears it: a
 * crash or a power loss keeps every line but the one being written.  At
 * the end the rest, then both closed, before swmdata is unmounted.  A
 * dev run's monitor never writes the host.  Best effort: a failure only
 * loses the log.
 */
static int	monitor_log_fd = -1;	/* boot-0.log, appended */
static int	monitor_kmsg_fd = -1;	/* the kernel log, read for it */

static void
monitor_boot_log_write(char *rec, size_t n, void *arg)
{
	int	*lfd = arg;

	if (*lfd >= 0 && write(*lfd, rec, n) != (ssize_t)n) {
		(void)close(*lfd);
		*lfd = -1;
	}
}

int
monitor_boot_log_open(const char *dir, const char *kmsg)
{
	char	from[PATH_MAX], to[PATH_MAX];
	int	fd, i;

	if (mkdir(dir, 0700) != 0 && errno != EEXIST)
		return (-1);
	for (i = MONITOR_BOOT_LOGS - 1; i > 0; i--) {
		(void)snprintf(from, sizeof(from), "%s/boot-%d.log", dir,
		    i - 1);
		(void)snprintf(to, sizeof(to), "%s/boot-%d.log", dir, i);
		(void)rename(from, to);
	}
	(void)snprintf(to, sizeof(to), "%s/boot-0.log", dir);
	if ((fd = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
		return (-1);
	if ((monitor_kmsg_fd = open(kmsg, O_RDONLY | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		(void)close(fd);
		return (-1);
	}
	/*
	 * The backlog in one sync, not one a record: O_SYNC wrote each
	 * of a boot's 840 in about 35 ms on a spinning disk, 30 s before
	 * the compositor drew.  Then O_SYNC again,
	 * for each record after.
	 */
	monitor_kmsg_read(monitor_kmsg_fd, monitor_boot_log_write, &fd);
	if (fd >= 0 && fsync(fd) == 0)
		monitor_log_fd = open(to, O_WRONLY | O_APPEND | O_SYNC |
		    O_NOFOLLOW | O_CLOEXEC);
	if (fd >= 0)
		(void)close(fd);
	if (monitor_log_fd < 0) {
		(void)close(monitor_kmsg_fd);
		monitor_kmsg_fd = -1;
		return (-1);
	}
	return (0);
}

void
monitor_boot_log_more(int end)
{
	if (monitor_kmsg_fd < 0)
		return;
	monitor_kmsg_read(monitor_kmsg_fd, monitor_boot_log_write,
	    &monitor_log_fd);
	if (!end && monitor_log_fd >= 0)
		return;
	(void)close(monitor_kmsg_fd);
	monitor_kmsg_fd = -1;
	if (monitor_log_fd >= 0)
		(void)close(monitor_log_fd);
	monitor_log_fd = -1;
}

/*
 * A compositor end no one asked for is a crash: a signal, or an exit
 * that is none of 0, the power off, the reboot and the refused config.
 * Said in words, the signal's name too; then, with dir, dir/crashed is
 * made, synced, the next boot's to find (monitor_crash_seen).  1 a
 * crash, 0 not; a mark not made only loses the next boot's alert.
 */
int
monitor_crash_mark(const char *dir, int status, int asked)
{
	char	path[PATH_MAX];
	int	fd;

	if (asked)
		return (0);
	if (WIFSIGNALED(status))
		warnx("monitor: swm-wl crashed: signal %d, %s; the worlds "
		    "stop, then the machine restarts", WTERMSIG(status),
		    strsignal(WTERMSIG(status)));
	else if (WIFEXITED(status) && WEXITSTATUS(status) != 0 &&
	    WEXITSTATUS(status) != PRIVSEP_EXIT_POWEROFF &&
	    WEXITSTATUS(status) != PRIVSEP_EXIT_REBOOT &&
	    WEXITSTATUS(status) != PRIVSEP_EXIT_CONFIG)
		warnx("monitor: swm-wl crashed: exit %d; the worlds stop, "
		    "then the machine restarts", WEXITSTATUS(status));
	else
		return (0);
	if (dir == NULL || snprintf(path, sizeof(path), "%s/crashed",
	    dir) >= (int)sizeof(path))
		return (1);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0 || fsync(fd) != 0)
		warn("monitor: the crash's mark %s", path);
	if (fd >= 0)
		(void)close(fd);
	return (1);
}

/*
 * The boot before crashed: dir/crashed was there, and is gone now, so
 * its alert is raised once.  1 it was, 0 not.
 */
int
monitor_crash_seen(const char *dir)
{
	char	path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/crashed", dir) >=
	    (int)sizeof(path))
		return (0);
	if (unlink(path) == 0)
		return (1);
	if (errno != ENOENT)
		warn("monitor: the crash's mark %s", path);
	return (0);
}

/*
 * LOG_TAIL's page: of the user records before end that hold match, those
 * at [lo, hi) counted from the oldest go to t, in order; last is the seq
 * of the last record counted.
 */
struct monitor_log_page {
	struct helper_log_tail	*t;
	const char		*match;
	uint64_t		 end, last;
	uint32_t		 seen;	/* records that hold match */
	uint32_t		 lo, hi;
};

static void
monitor_log_keep(char *rec, size_t n, void *arg)
{
	struct monitor_log_page	*p = arg;
	unsigned long long	 seq;
	char			*text, *c, *e;

	(void)n;
	if ((c = strchr(rec, ',')) == NULL)
		return;
	errno = 0;
	seq = strtoull(c + 1, &e, 10);
	if (errno != 0 || e == c + 1 || *e != ',' ||
	    (p->end != 0 && seq >= p->end))
		return;
	p->last = seq;
	if ((text = kmsg_user_text(rec)) == NULL ||
	    strcasestr(text, p->match) == NULL)
		return;
	if (p->seen >= p->lo && p->seen < p->hi &&
	    p->t->n < HELPER_LOG_LINES)
		(void)strlcpy(p->t->line[p->t->n++], text, HELPER_LOG_LINE);
	p->seen++;
}

/*
 * A saved boot's log, path, record by record to fn as monitor_kmsg_read
 * gives the kernel's: a record is a line that starts with its priority's
 * digit; a dictionary's lines, indented, are not records.  None saved,
 * nothing.
 */
static void
monitor_log_file_each(const char *path,
    void (*fn)(char *, size_t, void *), void *arg)
{
	FILE	*f;
	char	*line = NULL;
	size_t	 cap = 0;
	ssize_t	 n;
	int	 fd;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	if ((f = fdopen(fd, "r")) == NULL) {
		(void)close(fd);
		return;
	}
	while ((n = getline(&line, &cap, f)) > 0)
		if (isdigit((unsigned char)line[0]))
			fn(line, (size_t)n, arg);
	free(line);
	(void)fclose(f);
}

/*
 * One pass of LOG_TAIL's over the log req names: boot 0 this boot's,
 * each's; a boot before, dir's boot-N.log.
 */
static void
monitor_log_pass(void (*each)(void (*)(char *, size_t, void *), void *),
    const char *dir, uint32_t boot, struct monitor_log_page *p)
{
	char	path[PATH_MAX];

	if (boot == 0)
		each(monitor_log_keep, p);
	else if (dir != NULL && snprintf(path, sizeof(path), "%s/boot-%u.log",
	    dir, boot) < (int)sizeof(path))
		monitor_log_file_each(path, monitor_log_keep, p);
}

/*
 * LOG_TAIL's reply into *out (helper.h): one pass over the log counts the
 * records before end that hold match, a second keeps the page that ends
 * back before the last.  The end counted to goes back in the reply, so a
 * record written between the passes, or after, never moves the page; one
 * the kernel drops from the log's start only shortens it from the top.
 * each is monitor_kmsg_each, or the unit test's; dir holds the boots
 * before, boot-1.log on.
 */
void
monitor_log_tail(void (*each)(void (*)(char *, size_t, void *), void *),
    const char *dir, const struct helper_log_req *req,
    struct helper_log_tail *out)
{
	struct monitor_log_page	p;

	memset(out, 0, sizeof(*out));
	memset(&p, 0, sizeof(p));
	p.t = out;
	p.match = req->match;
	p.end = req->end;
	p.last = UINT64_MAX;
	monitor_log_pass(each, dir, req->boot, &p);
	if (p.end == 0)
		p.end = p.last == UINT64_MAX ? 0 : p.last + 1;
	out->end = p.end;
	out->total = p.seen;
	if (req->back >= p.seen || p.end == 0)
		return;
	p.hi = p.seen - req->back;
	p.lo = p.hi > HELPER_LOG_LINES ? p.hi - HELPER_LOG_LINES : 0;
	p.seen = 0;
	monitor_log_pass(each, dir, req->boot, &p);
}

_Static_assert(HELPER_LOG_BOOTS == MONITOR_BOOT_LOGS, "the boots kept");

/*
 * LOG_TAIL: the body is a helper_log_req, a boot past the kept ends the
 * stream as a short one does, its match made NUL-terminated here; the
 * reply is a status and the fixed tail.
 */
static int
handle_log_tail(int ctl_fd)
{
	static struct helper_log_tail	 out;
	struct helper_log_req		 req;
	struct helper_resp		 resp;

	if (readn(ctl_fd, &req, sizeof(req)) != 0 ||
	    req.boot >= HELPER_LOG_BOOTS) {
		warnx("monitor: a bad LOG_TAIL body");
		return (-1);	/* the stream is dead */
	}
	req.match[sizeof(req.match) - 1] = '\0';
	monitor_log_tail(monitor_kmsg_each, MONITOR_BOOT_LOG_DIR, &req, &out);
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &out, sizeof(out)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}

_Static_assert(HELPER_NET_NAME == IFNAMSIZ, "an interface's name");
_Static_assert(HELPER_NET_DNS == NET_DHCP_DNS_MAX, "a lease's name servers");

/*
 * NET_STATUS: the network as the monitor holds it -- the uplink, the net
 * VM's trunk, the dom0's own lease, and how many sessions sit where --
 * for the F5 panel.  No body; the reply is a status and the record.
 */
static int
handle_net_status(int ctl_fd)
{
	struct helper_net_status	 out;
	struct helper_resp		 resp;
	uint64_t			 now;
	int				 i, live = 0;

	memset(&out, 0, sizeof(out));
	now = (uint64_t)monitor_now_ms();
	if (privsep_uplink[0] == '\0')
		out.uplink = HELPER_NET_UPLINK_NONE;
	else {
		out.uplink = monitor_uplink != -1 ? HELPER_NET_UPLINK_HELD :
		    HELPER_NET_UPLINK_NOT;
		(void)strlcpy(out.uplink_name, privsep_uplink,
		    sizeof(out.uplink_name));
	}
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (!msessions[i].active)
			continue;
		if (msessions[i].port >= 0) {
			out.on_switch++;
			live++;
		} else if (msessions[i].nat)
			out.on_tap++;
		else
			out.without++;
	}
	out.gen = monitor_trunk.gen;
	out.fails = monitor_trunk.rs.fails;
	if (monitor_trunk.pid != -1) {
		out.trunk = monitor_trunk.killed ? HELPER_NET_TRUNK_STOP :
		    monitor_trunk.ready ? HELPER_NET_TRUNK_READY :
		    HELPER_NET_TRUNK_START;
		out.up_s = now > monitor_trunk.start_ms ?
		    (now - monitor_trunk.start_ms) / 1000 : 0;
	} else if (!monitor_trunk_can_run())
		out.trunk = monitor_trunk_vmm[0] == '\0' ?
		    HELPER_NET_TRUNK_NO_VMM : HELPER_NET_TRUNK_OFF;
	else
		out.trunk = net_trunk_due_ms(&monitor_trunk, live, now) ==
		    NET_TRUNK_NOT_DUE ? HELPER_NET_TRUNK_IDLE :
		    HELPER_NET_TRUNK_WAIT;
	if (getpid() != 1)
		out.dom0 = HELPER_NET_DOM0_HOST;
	else if (!monitor_dhcp_on)
		out.dom0 = HELPER_NET_DOM0_NONE;
	else {
		out.dom0 = monitor_dhcp.bound ? HELPER_NET_DOM0_BOUND :
		    HELPER_NET_DOM0_WAIT;
		(void)strlcpy(out.dom0_if, monitor_dhcp.ifname,
		    sizeof(out.dom0_if));
		if (monitor_dhcp.bound) {
			out.addr = monitor_dhcp.lease.addr;
			out.mask = monitor_dhcp.lease.mask;
			out.router = monitor_dhcp.lease.router;
			out.ndns = monitor_dhcp.lease.ndns < HELPER_NET_DNS ?
			    monitor_dhcp.lease.ndns : HELPER_NET_DNS;
			memcpy(out.dns, monitor_dhcp.lease.dns,
			    out.ndns * sizeof(out.dns[0]));
		}
	}
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &out, sizeof(out)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}
/*
 * The kernel's uevents, heard by uevent_relay_pump on the loop's socket,
 * -1 when none: the box's init's for the run (a power_supply event polls
 * the battery), allow_hotplug's too.  Re-sent to
 * libudev-zero's group for the run with allow_hotplug; otherwise only
 * until uevent_relay_until -- MONITOR_WAKE_MS after a sleep's wake
 * (#open-wake-1, "10 s"), or MONITOR_SCAN_MS from F7's scan
 * (#open-wake-2, "30 s") -- and only the devices whose stamp is kept,
 * a USB one authorized; an ACCEPT inside it alone.  uevent_wake_until
 * is a CHECK's window: those, and a VT's return's (#open-wake-vt),
 * which relays and authorizes nothing.
 *
 * The boot: the box's
 * init takes every device until monitor_boot_until, MONITOR_BOOT_MS after
 * the last USB device's add or input's CHECK; every uevent is relayed,
 * every CHECK taken.  With allow_hotplug=0 it waits for the compositor's
 * first CHECK (MONITOR_BOOT_WAIT), so a slow start refuses no boot input.
 * Then, with allow_hotplug=0, device_shut; and 0.
 */
#define MONITOR_WAKE_MS	10000
#define MONITOR_SCAN_MS	30000
#define MONITOR_BOOT_MS	11000
#define MONITOR_BOOT_WAIT	LLONG_MAX	/* no input's CHECK yet */
static int		uevent_fd = -1;
static long long	uevent_wake_until;	/* ms; 0 for no window */
static long long	uevent_relay_until;	/* ms: a wake's or a scan's */
static long long	monitor_boot_until;	/* ms; 0 once the boot is in */
static int		uevent_relay_open(void);

/*
 * The stamps of the dom0's devices (a wake, a VT's return,
 * #open-wake-2): every USB device present when the boot window closed,
 * hubs too, each input the compositor took at boot, each device F7's
 * scan accepted; each a hash of the cheap attributes, and of those and
 * the strings.
 */
#define DEVICE_STAMPS	64
static struct {
	uint8_t	cheap[SHA256_LEN];
	uint8_t	full[SHA256_LEN];
} device_stamps[DEVICE_STAMPS];
static int	device_nstamps;

/* A USB device's port, "B-P" or "B-P.P...": digits, one '-', dots. */
static int
device_port_ok(const char *s)
{
	size_t	n = strlen(s);

	return (n > 2 && n < HELPER_DEVICE_NAME && isdigit((unsigned char)s[0])
	    && strspn(s, "0123456789-.") == n && strchr(s, '-') ==
	    strrchr(s, '-') && strchr(s, '-') != NULL && strstr(s, "-.") ==
	    NULL && strstr(s, "..") == NULL && s[n - 1] != '-' &&
	    s[n - 1] != '.');
}

/*
 * The stamp of the device name names, under sysroot (/sys), SHA-256: an
 * input node's sysname ("event" and digits), the device behind it, or a
 * USB device's port.  A USB device's: its port path (the device's
 * directory's name), idVendor, idProduct, bcdDevice and the class triple
 * into cheap, then on with serial, manufacturer and product into full
 * when strings (read under the device's lock: only when the cheap one
 * matched; cached at enumeration, an unauthorized device's too).  Any
 * other input's (i8042, i2c-hid, the lid, #open-wake-vt): the path of its
 * inputN's parent under devices (inputN is renumbered on a probe, its
 * parent is not), the inputN's name and id, into both.  An attribute
 * absent counts as empty.  0, 1 when name is neither or lies outside
 * devices, -1 when unreadable.
 */
static int
device_stamp(const char *sysroot, const char *name, int strings,
    uint8_t cheap[SHA256_LEN], uint8_t full[SHA256_LEN])
{
	static const char *const	 usb[] = { "idVendor", "idProduct",
		"bcdDevice", "bDeviceClass", "bDeviceSubClass",
		"bDeviceProtocol", "serial", "manufacturer", "product" };
	static const char *const	 inp[] = { "name", "id/bustype",
		"id/vendor", "id/product", "id/version" };
	const char *const		*attr;
	struct sha256_ctx		 c, s;
	char				 path[PATH_MAX], ev[PATH_MAX];
	char				 dev[PATH_MAX], top[PATH_MAX], buf[256];
	char				*p;
	size_t				 i, toplen, nattr, ncheap;
	ssize_t				 n;
	int				 fd, r, port;

	port = device_port_ok(name);
	if (!port && (strncmp(name, "event", 5) != 0 || name[5] == '\0' ||
	    strspn(name + 5, "0123456789") != strlen(name + 5) ||
	    strlen(name + 5) > 9))
		return (1);
	r = snprintf(path, sizeof(path), "%s/devices", sysroot);
	if (r < 0 || (size_t)r >= sizeof(path) || realpath(path, top) == NULL)
		return (-1);
	toplen = strlen(top);
	r = snprintf(path, sizeof(path), port ? "%s/bus/usb/devices/%s" :
	    "%s/class/input/%s", sysroot, name);
	if (r < 0 || (size_t)r >= sizeof(path) || realpath(path, ev) == NULL)
		return (-1);
	if (strncmp(ev, top, toplen) != 0 || ev[toplen] != '/')
		return (1);
	(void)strlcpy(dev, ev, sizeof(dev));
	while (dev[0] != '\0') {
		r = snprintf(path, sizeof(path), "%s/idVendor", dev);
		if (r >= 0 && (size_t)r < sizeof(path) &&
		    access(path, F_OK) == 0)
			break;
		if (port)
			return (1);	/* a port is the device itself */
		p = strrchr(dev, '/');
		*p = '\0';
		if (strlen(dev) <= toplen)
			dev[0] = '\0';		/* devices reached: not USB */
	}
	sha256_init(&c);
	if (dev[0] != '\0') {
		attr = usb;
		nattr = sizeof(usb) / sizeof(usb[0]);
		ncheap = 6;			/* the strings after */
		sha256_update(&c, "usb", 4);
		p = strrchr(dev, '/') + 1;
		sha256_update(&c, p, strlen(p) + 1);
	} else {
		attr = inp;
		nattr = ncheap = sizeof(inp) / sizeof(inp[0]);
		(void)strlcpy(dev, ev, sizeof(dev));
		*strrchr(dev, '/') = '\0';	/* inputN */
		p = strrchr(dev, '/');
		if ((size_t)(p - dev) <= toplen)
			return (1);
		*p = '\0';			/* its parent */
		sha256_update(&c, "input", 6);
		sha256_update(&c, dev + toplen, strlen(dev + toplen) + 1);
		*p = '/';
	}
	for (i = 0; i < nattr; i++) {
		if (i == ncheap) {
			s = c;
			sha256_final(&s, cheap);
			if (!strings)
				return (0);
		}
		buf[0] = '\0';
		r = snprintf(path, sizeof(path), "%s/%s", dev, attr[i]);
		if (r >= 0 && (size_t)r < sizeof(path) &&
		    (fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
			n = read(fd, buf, sizeof(buf) - 1);
			(void)close(fd);
			buf[n > 0 ? n : 0] = '\0';
			buf[strcspn(buf, "\n")] = '\0';
		}
		sha256_update(&c, buf, strlen(buf) + 1);
	}
	sha256_final(&c, full);
	if (ncheap == nattr)
		memcpy(cheap, full, SHA256_LEN);
	return (0);
}

/*
 * TAKE stamps the device name names and keeps it, REMOVE drops its
 * stamp if kept; CHECK says whether its stamp is kept, a USB device's
 * strings read only when a kept cheap one matched, so a stranger costs
 * no device lock (privsep.h).  0 for taken, dropped or kept, 1 for no.
 */
int
device_stamp_keep(const char *sysroot, const char *name, uint32_t mode)
{
	uint8_t	cheap[SHA256_LEN], full[SHA256_LEN];
	int	i;

	if (mode == HELPER_DEVICE_CHECK) {
		if (device_stamp(sysroot, name, 0, cheap, full) != 0)
			return (1);
		for (i = 0; i < device_nstamps; i++)
			if (memcmp(cheap, device_stamps[i].cheap,
			    SHA256_LEN) == 0)
				break;
		if (i == device_nstamps ||
		    device_stamp(sysroot, name, 1, cheap, full) != 0)
			return (1);
		for (i = 0; i < device_nstamps; i++)
			if (memcmp(full, device_stamps[i].full,
			    SHA256_LEN) == 0)
				return (0);
		return (1);
	}
	if ((mode != HELPER_DEVICE_TAKE && mode != HELPER_DEVICE_REMOVE) ||
	    device_stamp(sysroot, name, 1, cheap, full) != 0)
		return (1);
	for (i = 0; i < device_nstamps; i++)
		if (memcmp(full, device_stamps[i].full, SHA256_LEN) == 0) {
			if (mode == HELPER_DEVICE_REMOVE)
				device_stamps[i] =
				    device_stamps[--device_nstamps];
			return (0);
		}
	if (mode == HELPER_DEVICE_REMOVE)
		return (0);		/* none kept: none to drop */
	if (device_nstamps == DEVICE_STAMPS) {
		warnx("monitor: device %s: %d stamps kept, no room", name,
		    DEVICE_STAMPS);
		return (1);
	}
	memcpy(device_stamps[device_nstamps].cheap, cheap, SHA256_LEN);
	memcpy(device_stamps[device_nstamps].full, full, SHA256_LEN);
	device_nstamps++;
	return (0);
}

/* val into the sysfs file sysroot/rel; 0, or -1 said. */
static int
device_write(const char *sysroot, const char *rel, const char *val)
{
	char	path[PATH_MAX];
	int	r;

	r = snprintf(path, sizeof(path), "%s/%s", sysroot, rel);
	if (r < 0 || (size_t)r >= sizeof(path) || sys_put(path, val) != 0) {
		warn("monitor: %s", rel);
		return (-1);
	}
	return (0);
}

/*
 * SHUT: the boot window closed.  USB authorization off --
 * usbcore's default, for a root hub that comes later, and each root
 * hub's -- so a device plugged from now on enumerates but binds no
 * driver until accepted; and every USB device present, hubs too, stamped
 * at once.  0, 1 when a write failed (said).
 */
int
device_shut(const char *sysroot)
{
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX], rel[PATH_MAX];
	int		 no = 0;

	if (device_write(sysroot, "module/usbcore/parameters/"
	    "authorized_default", "0") != 0)
		no = 1;
	(void)snprintf(path, sizeof(path), "%s/bus/usb/devices", sysroot);
	if ((d = opendir(path)) == NULL)
		return (1);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "usb", 3) == 0 &&
		    strspn(de->d_name + 3, "0123456789") ==
		    strlen(de->d_name + 3) && de->d_name[3] != '\0') {
			(void)snprintf(rel, sizeof(rel),
			    "bus/usb/devices/%s/authorized_default",
			    de->d_name);
			if (device_write(sysroot, rel, "0") != 0)
				no = 1;
		} else if (device_port_ok(de->d_name))
			(void)device_stamp_keep(sysroot, de->d_name,
			    HELPER_DEVICE_TAKE);
	}
	(void)closedir(d);
	return (no);
}

/*
 * ACCEPT: the USB device
 * at port, unauthorized and still the id F7 drew (vendor << 16 |
 * product), stamped and authorized: its drivers bind.  REMOVE
 * takes one authorized, its stamp
 * dropped and its authorization off: its drivers unbind, and a wake does
 * not take it back.  0, 1 when port is not a USB device, is another id
 * or already so, or the stamp or the write fails.
 */
int
device_accept(const char *sysroot, const char *port, uint32_t id,
    uint32_t mode)
{
	static const char *const	 at[] = { "authorized", "idVendor",
		"idProduct" };
	char				 rel[64], path[PATH_MAX], v[3][8];
	unsigned long			 vid, pid;
	size_t				 i;
	ssize_t				 n;
	int				 fd, on;

	if (!device_port_ok(port))
		return (1);
	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		if (snprintf(path, sizeof(path), "%s/bus/usb/devices/%s/%s",
		    sysroot, port, at[i]) >= (int)sizeof(path) ||
		    (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
			return (1);
		n = read(fd, v[i], sizeof(v[i]) - 1);
		(void)close(fd);
		v[i][n > 0 ? n : 0] = '\0';
	}
	vid = strtoul(v[1], NULL, 16);
	pid = strtoul(v[2], NULL, 16);
	on = mode == HELPER_DEVICE_ACCEPT;
	if ((mode != HELPER_DEVICE_ACCEPT && mode != HELPER_DEVICE_REMOVE) ||
	    v[0][0] != (on ? '0' : '1') || id == 0 || vid != id >> 16 ||
	    pid != (id & 0xffff))
		return (1);
	(void)snprintf(rel, sizeof(rel), "bus/usb/devices/%s/authorized", port);
	if (device_stamp_keep(sysroot, port, on ? HELPER_DEVICE_TAKE :
	    HELPER_DEVICE_REMOVE) != 0 ||
	    device_write(sysroot, rel, on ? "1" : "0") != 0)
		return (1);
	return (0);
}

/*
 * A kernel uevent's payload in a window (privsep.h): 1 to re-send it, 0
 * not.  A USB device's add whose stamp is kept is authorized here, its
 * drivers then binding; the usb subsystem's are never
 * re-sent.  The input subsystem's: every remove (libinput keeps a dead
 * device's syspath otherwise, and takes no new one on it), and an event
 * node's add whose stamp is kept.
 */
int
uevent_wake_pass(const char *sysroot, const char *buf, size_t len)
{
	const char	*p, *end, *e, *action = "", *subsys = "", *name = "";
	const char	*type = "", *path = "";
	char		 rel[PATH_MAX];

	end = buf + len;
	for (p = buf; p < end; p = e + 1) {
		if ((e = memchr(p, '\0', (size_t)(end - p))) == NULL)
			break;
		if (strncmp(p, "ACTION=", 7) == 0)
			action = p + 7;
		else if (strncmp(p, "SUBSYSTEM=", 10) == 0)
			subsys = p + 10;
		else if (strncmp(p, "DEVNAME=", 8) == 0)
			name = p + 8;
		else if (strncmp(p, "DEVTYPE=", 8) == 0)
			type = p + 8;
		else if (strncmp(p, "DEVPATH=", 8) == 0)
			path = p + 8;
	}
	if (strcmp(subsys, "usb") == 0) {
		if (strcmp(action, "add") == 0 &&
		    strcmp(type, "usb_device") == 0 &&
		    (p = strrchr(path, '/')) != NULL &&
		    device_stamp_keep(sysroot, p + 1, HELPER_DEVICE_CHECK) ==
		    0) {
			(void)snprintf(rel, sizeof(rel),
			    "bus/usb/devices/%s/authorized", p + 1);
			if (device_write(sysroot, rel, "1") == 0)
				warnx("monitor: usb %s: stamped: authorized",
				    p + 1);
		}
		return (0);
	}
	if (strcmp(subsys, "input") != 0)
		return (0);
	if (strcmp(action, "remove") == 0)
		return (1);
	if (strcmp(action, "add") != 0 || strncmp(name, "input/", 6) != 0)
		return (0);
	return (device_stamp_keep(sysroot, name + 6, HELPER_DEVICE_CHECK) ==
	    0);
}

/*
 * DEVICE: the
 * body, the mode done, the status said.  A CHECK is taken in the boot,
 * and a yes after it only inside a window, a wake's, a VT's return's or
 * a scan's: outside one, a device copying a kept stamp is not taken.  An
 * ACCEPT only in a wake's or a scan's.  SCAN is the box's init's alone,
 * and only with allow_hotplug=0 ("No, as today"): authorization stays on
 * otherwise.  REMOVE is the box's init's, either way ("just mark it
 * removed").  TAKE and SHUT are the monitor's own now, refused.  A bad
 * body is a no; the stream stays in step.
 */
/*
 * SCREEN_SCENE: the sessions, by name, whose sources the screen's last
 * SCENEs held, kept as a bit by slot; a name of no live session counts
 * nothing.
 */
static int
handle_screen_scene(int ctl_fd)
{
	struct helper_screen_scene	*body;
	struct helper_resp		 resp;
	uint64_t			 in = 0;
	uint32_t			 k;
	int				 i, rv = -1;

	if ((body = calloc(1, sizeof(*body))) == NULL)
		return (-1);
	if (readn(ctl_fd, body, sizeof(*body)) != 0) {
		warnx("monitor: failed to read SCREEN_SCENE body");
		goto out;	/* stream dead */
	}
	for (k = 0; k < body->n && k < HELPER_SCENE_NAMES; k++) {
		body->name[k][sizeof(body->name[k]) - 1] = '\0';
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
			if (msessions[i].active &&
			    strcmp(msessions[i].name, body->name[k]) == 0)
				in |= 1ULL << i;
	}
	monitor_screen_in_scene = in;
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = body->n <= HELPER_SCENE_NAMES ? 0 : 1;
	resp.pid = -1;
	rv = send_resp(ctl_fd, &resp, -1, -1) != 0 ? -1 : 0;
out:
	free(body);
	return (rv);
}

static int
handle_device(int ctl_fd)
{
	static const char	*what[] = { "a bad mode", "take", "check",
				    "shut", "scan", "accept", "end", "remove" };
	struct helper_device	body;
	struct helper_resp	resp;
	long long		now;
	int			no = 1, gated, plain;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		warnx("monitor: failed to read DEVICE body");
		return (-1);	/* stream dead */
	}
	body.name[sizeof(body.name) - 1] = '\0';
	now = monitor_now_ms();
	gated = monitor_time_init && !privsep_allow_hotplug;
	plain = body.id == 0;		/* every mode's but ACCEPT's, REMOVE's */
	if (plain && body.mode == HELPER_DEVICE_CHECK &&
	    monitor_boot_until != 0) {
		no = device_stamp_keep("/sys", body.name, HELPER_DEVICE_TAKE);
		monitor_boot_until = now + MONITOR_BOOT_MS;	/* an input in */
	} else if (plain && body.mode == HELPER_DEVICE_CHECK &&
	    now < uevent_wake_until)
		no = device_stamp_keep("/sys", body.name, body.mode);
	else if (plain && body.mode == HELPER_DEVICE_SCAN && gated) {
		if (uevent_fd < 0)
			uevent_fd = uevent_relay_open();
		if (uevent_fd >= 0) {
			if (uevent_wake_until < now + MONITOR_SCAN_MS)
				uevent_wake_until = now + MONITOR_SCAN_MS;
			if (uevent_relay_until < now + MONITOR_SCAN_MS)
				uevent_relay_until = now + MONITOR_SCAN_MS;
			no = 0;
		}
	} else if (plain && body.mode == HELPER_DEVICE_END && gated) {
		if (uevent_wake_until > now)
			uevent_wake_until = now;
		if (uevent_relay_until > now)
			uevent_relay_until = now;	/* nothing relayed */
		no = 0;
	} else if (body.mode == HELPER_DEVICE_ACCEPT && gated &&
	    now < uevent_relay_until)
		no = device_accept("/sys", body.name, body.id, body.mode);
	else if (body.mode == HELPER_DEVICE_REMOVE && monitor_time_init)
		no = device_accept("/sys", body.name, body.id, body.mode);
	warnx("monitor: device %s: %s: %s", body.name,
	    body.mode <= HELPER_DEVICE_REMOVE ? what[body.mode] : what[0],
	    no ? "no" : "yes");
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = no ? 1 : 0;
	resp.pid = -1;
	return (send_resp(ctl_fd, &resp, -1, -1) != 0 ? -1 : 0);
}

/*
 * SLEEP: "mem" to
 * /sys/power/state, which returns on the wake; the machine chooses what
 * mem is (/sys/power/mem_sleep).  The compositor has the lock drawn
 * first.  Only the box's init, the appliance's monitor (monitor_time_init:
 * PID 1 of the first PID namespace, not of an unshare's): a dev run's
 * never sleeps the host it runs on.  No body; the reply is a status, or
 * the error.  The relay is bound before the write, so what the kernel
 * says of a resume's devices while userspace is frozen waits in its
 * socket, and runs MONITOR_WAKE_MS after the wake.
 */
static int
handle_sleep(int ctl_fd)
{
	struct helper_resp	 resp;
	char			 err[HELPER_ERR_MAX];
	int			 fd;

	if (!monitor_time_init) {
		warnx("monitor: sleep refused: not the box's init");
		send_error(ctl_fd, "sleep is the appliance's");
		return (0);
	}
	if (uevent_fd < 0)
		uevent_fd = uevent_relay_open();
	warnx("monitor: sleeping");
	if ((fd = open("/sys/power/state", O_WRONLY | O_CLOEXEC)) < 0 ||
	    write(fd, "mem", 3) != 3) {
		(void)snprintf(err, sizeof(err), "sleep: /sys/power/state: %s",
		    strerror(errno));
		if (fd >= 0)
			(void)close(fd);
		warnx("monitor: %s", err);
		send_error(ctl_fd, err);
		return (0);
	}
	(void)close(fd);
	warnx("monitor: awake");
	if (!privsep_allow_hotplug && uevent_fd >= 0) {
		uevent_wake_until = uevent_relay_until = monitor_now_ms() +
		    MONITOR_WAKE_MS;
		warnx("monitor: the stamped devices back for %d s",
		    MONITOR_WAKE_MS / 1000);
	}
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	return (send_resp(ctl_fd, &resp, -1, -1) != 0 ? -1 : 0);
}

_Static_assert(HELPER_DISK_SESSIONS == MONITOR_MAX_SESSIONS,
    "a session a row");

/* One mapped image: its dm device and what its backing file takes. */
static void
monitor_disk_image(const struct dmcrypt *dc, struct helper_disk_image *img)
{
	struct stat	st;

	img->dev = (uint64_t)dc->dev;
	img->bytes = dc->img_fd >= 0 && fstat(dc->img_fd, &st) == 0 ?
	    (uint64_t)st.st_blocks * 512 : HELPER_DISK_UNREAD;
}

/*
 * The fans: the monitor's, so a
 * firmware fan's read -- Dell SMM, a ThinkPad's EC, an ASUS or HP WMI
 * method -- stalls the monitor's loop, never the compositor's ("use
 * monitor loop").  Every hwmon's every fanN_input, each
 * MONITOR_FAN_MS, whether F8 is
 * open or not; FAN_STATUS hands the last
 * pass to F8.
 */
#define MONITOR_FAN_MS		5000
#define MONITOR_FAN_HWMONS	64	/* the hwmons looked at, in order */
#define MONITOR_FAN_CHANS	16	/* fanN_input looked at, per hwmon */
static struct helper_fan_status	monitor_fan_status;
static long long		monitor_fan_next;

static int
monitor_fan_cmp(const void *a, const void *b)
{
	unsigned int	x = *(const unsigned int *)a;
	unsigned int	y = *(const unsigned int *)b;

	return (x < y ? -1 : x > y);
}

/*
 * The numbers N of the names pre N suf ("hwmon" N, "fan" N "_input") in
 * the directory dir, into n[], in order, at most max: their count.  N is
 * digits alone, and suf ends the name.
 */
static int
monitor_fan_list(const char *dir, const char *pre, const char *suf,
    unsigned int *n, int max)
{
	struct dirent	*de;
	DIR		*d;
	char		*end;
	unsigned long	 v;
	size_t		 pl = strlen(pre);
	int		 k = 0;

	if ((d = opendir(dir)) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL && k < max) {
		if (strncmp(de->d_name, pre, pl) != 0 ||
		    de->d_name[pl] < '0' || de->d_name[pl] > '9')
			continue;
		errno = 0;
		v = strtoul(de->d_name + pl, &end, 10);
		if (errno != 0 || v > UINT_MAX || strcmp(end, suf) != 0)
			continue;
		n[k++] = (unsigned int)v;
	}
	(void)closedir(d);
	qsort(n, (size_t)k, sizeof(n[0]), monitor_fan_cmp);
	return (k);
}

/* The ids the command line gave pci-stub, as remove_id takes them. */
#define GPU_STUB_DISPLAY \
	"ffffffff ffffffff ffffffff ffffffff 30000 ff0000"
#define GPU_STUB_ACCEL \
	"ffffffff ffffffff ffffffff ffffffff 120000 ff0000"

/*
 * Hold f: driver_override pci-stub, so no driver of dom0's can bind it,
 * then unbound from whatever has it, and runtime power management on.
 * pci-stub never drops the probe's runtime PM reference; unbound, f lets
 * its port suspend, and reaches D3cold with it where the platform allows.
 * The VM's hand-off binds vfio-pci.  A
 * failed override goes no further: an unbind would hand f to whichever
 * driver matches.
 */
static void
gpu_hold_fn(const char *sysroot, struct gpu_fn *f)
{
	char	rel[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/driver_override",
	    f->addr);
	if (device_write(sysroot, rel, "pci-stub") != 0)
		return;
	if (f->drv[0] != '\0') {
		(void)snprintf(rel, sizeof(rel), "bus/pci/drivers/%s/unbind",
		    f->drv);
		(void)device_write(sysroot, rel, f->addr);
	}
	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/power/control",
	    f->addr);
	(void)device_write(sysroot, rel, "auto");
	gpu_driver(sysroot, f->addr, f->drv, sizeof(f->drv));
	f->held = 1;
}

/* Release f from pci-stub to its own driver: override cleared, probed. */
static void
gpu_release_fn(const char *sysroot, struct gpu_fn *f)
{
	char	rel[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "bus/pci/devices/%s/driver_override",
	    f->addr);
	if (device_write(sysroot, rel, "\n") != 0 ||
	    device_write(sysroot, "bus/pci/drivers/pci-stub/unbind",
	    f->addr) != 0)
		return;
	(void)device_write(sysroot, "bus/pci/drivers_probe", f->addr);
	gpu_driver(sysroot, f->addr, f->drv, sizeof(f->drv));
}

/* Every GPU not in the display GPU's slot, with its card's functions. */
static void
gpu_hold_slots(const char *sysroot, struct gpu_fn *fn, size_t n)
{
	size_t	i, j;

	for (i = 0; i < n; i++) {
		if (!gpu_is_gpu(&fn[i]) || fn[i].boot)
			continue;
		for (j = 0; j < n; j++) {
			if (fn[j].held || fn[j].boot ||
			    !gpu_same_slot(fn[i].addr, fn[j].addr))
				continue;
			if (j == i || (!gpu_is_gpu(&fn[j]) &&
			    gpu_is_card_fn(&fn[i], &fn[j])))
				gpu_hold_fn(sysroot, &fn[j]);
		}
	}
}

/*
 * The box device_gpu_hold read, kept for the monitor: PID 1 is the
 * monitor after the fork on dom0, so it needs no second scan.  A dev run
 * never holds: GPU_BOX_NOT_PID1.
 */
static struct gpu_box	gpu_box = { .disp = -1 };

const struct gpu_box *
device_gpu_box(void)
{
	return (&gpu_box);
}

/* Each check GPU g failed or left unproven, in words, one line. */
static void
gpu_report_gate(const struct gpu_box *box, size_t g)
{
	const struct gpu_one	*o = &box->g[g];
	char			 line[512];
	size_t			 i;

	if (o->fails == 0 && o->unproven == 0) {
		warnx("gpu: %s gate passed", box->fn[o->fi].addr);
		return;
	}
	line[0] = '\0';
	for (i = 0; i < gpu_nchecks; i++) {
		if (o->fails & (1U << gpu_checks[i].code))
			(void)snprintf(line + strlen(line),
			    sizeof(line) - strlen(line), "; %u: %s",
			    gpu_checks[i].code, gpu_check_words(
			    gpu_checks[i].code, o->why7));
		else if ((o->unproven & (1U << gpu_checks[i].code)) &&
		    gpu_checks[i].unproven != NULL)
			(void)snprintf(line + strlen(line),
			    sizeof(line) - strlen(line), "; %s",
			    gpu_checks[i].unproven);
	}
	/* Check 7's item; check 8's root port, the path's last bridge. */
	if ((o->fails & (1U << GPU_GATE_GROUP)) && o->why7 == GPU_WHY7_TOPOLOGY)
		(void)snprintf(line + strlen(line), sizeof(line) - strlen(line),
		    " (%s)", o->topo);
	if ((o->fails & (1U << GPU_GATE_ATS)) && o->facts.nbr > 0)
		(void)snprintf(line + strlen(line), sizeof(line) - strlen(line),
		    "; root port %s", o->facts.br[o->facts.nbr - 1].addr);
	warnx("gpu: %s gate %s%s", box->fn[o->fi].addr,
	    o->fails != 0 ? "failed" : "not proven", line);
}

/*
 * The gate on each held GPU of the box device_gpu_hold kept (doc/gpu.md),
 * each said in a line: plain attributes, no config space, so nothing
 * held is woken.  A dev run's box holds none.
 */
void
device_gpu_gate(const char *sysroot)
{
	struct gpu_box	*box = &gpu_box;
	long long	 t0 = monitor_now_ms();
	size_t		 i;

	if (box->box != GPU_BOX_READ)
		return;
	for (i = 0; i < box->ng; i++)
		if ((int)box->g[i].fi != box->disp &&
		    box->fn[box->g[i].fi].held) {
			gpu_gate(sysroot, box, i, GPU_EXPECT_STUB);
			gpu_report_gate(box, i);
		}
	warnx("gpu: the gate in %lld ms", monitor_now_ms() - t0);
}

/*
 * The gate at the monitor loop's start, the alert channel up: an alert
 * for each held GPU an allowed row would give a VM and that fails a
 * check, once (gpu_gate_alert); an unproven check raises none.
 */
static void
monitor_gpu_gate(void)
{
	uint32_t	code;
	size_t		i;
	int		f;

	device_gpu_gate("/sys");
	/* Whether the firmware fenced DMA before the kernel (Risk 6). */
	if (gpu_box.box == GPU_BOX_READ) {
		if ((f = gpu_dmar_flags("/sys")) < 0)
			warnx("gpu: no DMAR table");
		else
			warnx("gpu: DMAR flags %#x: the firmware's DMA opt-in "
			    "%s", f, (f & GPU_DMAR_OPT_IN) ? "set" : "not set");
	}
	for (i = 0; gpu_box.box == GPU_BOX_READ && i < gpu_box.ng; i++)
		if ((int)gpu_box.g[i].fi != gpu_box.disp &&
		    gpu_box.fn[gpu_box.g[i].fi].held &&
		    (code = gpu_gate_alert(&gpu_box, i)) != 0)
			mon_async_raise(&monitor_alerts, code,
			    alert_gpu_obj(gpu_box.fn[gpu_box.g[i].fi].addr, i),
			    NULL, (uint64_t)monitor_now_ms());
}

/* Each GPU's rows said, one line a path: what it can give a VM. */
static void
gpu_report_rows(const struct gpu_box *box)
{
	const struct gpu_one	*g;
	const struct gpu_row	*r;
	size_t			 i, p;
	int			 any, notrun;

	for (i = 0; i < box->ng; i++) {
		g = &box->g[i];
		for (any = 0, p = 0; p < GPU_PATHS; p++) {
			if ((r = g->row[p]) == NULL)
				continue;
			any = 1;
			notrun = r->state == GPU_ALLOWED &&
			    (int)p == gpu_path_slot(GPU_VFIO) &&
			    g->first == GPU_GATE_NOT_RUN;
			warnx("gpu: %s row '%s': %s %s%s",
			    box->fn[g->fi].addr, r->gpu, gpu_path_words(p),
			    gpu_state_words(r->state),
			    notrun ? ", gate not run" : "");
		}
		if (!any)
			warnx("gpu: %s no row: not in the table, no VM gets it",
			    box->fn[g->fi].addr);
	}
	if (box->more != 0)
		warnx("gpu: %zu more GPUs: no row, no VM gets them",
		    box->more);
}

/* Each hold and release read back and said; the functions held. */
static int
gpu_report(const char *sysroot, struct gpu_box *box, int released)
{
	struct gpu_fn	*fn = box->fn;
	size_t		 i;
	int		 held = 0, found = box->disp >= 0;

	for (i = 0; i < box->n; i++) {
		if (fn[i].held) {
			if (gpu_is_held(sysroot, &fn[i])) {
				warnx("gpu: %s held", fn[i].addr);
				held++;
			} else {
				warnx("gpu: %s NOT held (%s)", fn[i].addr,
				    fn[i].drv);
			}
			continue;
		}
		if (!gpu_is_gpu(&fn[i]) || (found && !fn[i].boot))
			continue;
		if (!released || fn[i].drv[0] == '\0' ||
		    strcmp(fn[i].drv, "pci-stub") == 0)
			warnx("gpu: %s %s has no driver of its own", fn[i].addr,
			    found ? "the display GPU" : "a GPU");
		else
			warnx("gpu: %s on %s", fn[i].addr, fn[i].drv);
	}
	if (!found)
		warnx("gpu: no display GPU found: nothing held, no VM gets "
		    "a GPU");
	else
		gpu_report_rows(box);
	return (held);
}

/*
 * The GPUs at boot (doc/gpu.md, the driver policy).  The kernel's
 * pci-stub holds every display-class and
 * accelerator-class device (host.fragment's command line); this pass,
 * PID 1's bringup (bin/swm-wl/main.c) as soon as /sys and /dev are up,
 * before anything looks for the display GPU, releases the display
 * GPU to its own driver and keeps the rest for VMs: every other GPU, and
 * the functions of its card in its slot (its vendor's audio, USB-C or
 * UCSI: an AMD APU's slot also holds the CPU's USB and PSP, another
 * vendor's, which keep their drivers).  No display GPU found: every GPU
 * released, nothing held.  No pci-stub (a kernel that holds none):
 * nothing written.  The ids not removed: nothing released (it would go
 * back to pci-stub).  The gate's fixed facts are read before the hold,
 * while every port is awake under pci-stub (cmdline: /proc/cmdline, NULL
 * for none).  Each GPU's table rows are matched after the
 * release, on the drivers then bound, and the box kept.  Returns the
 * functions held, read back, or -1 when the PCI devices cannot be read.
 */
int
device_gpu_hold(const char *sysroot, const char *iomem, const char *cmdline)
{
	struct gpu_box	*box = &gpu_box;
	struct gpu_fn	*fn;
	struct stat	 st;
	char		 p[PATH_MAX];
	size_t		 i;
	int		 found, released;
	long long	 t0;

	gpu_box_free(box);
	box->box = GPU_BOX_NO_STUB;
	if (snprintf(p, sizeof(p), "%s/bus/pci/drivers/pci-stub", sysroot) >=
	    (int)sizeof(p) || stat(p, &st) != 0)
		return (0);
	if (gpu_box_read(sysroot, iomem, box) != 0) {
		warn("gpu: the PCI devices");
		return (-1);
	}
	t0 = monitor_now_ms();
	gpu_box_facts(sysroot, cmdline, box);
	warnx("gpu: the fixed facts in %lld ms", monitor_now_ms() - t0);
	fn = box->fn;
	found = box->disp >= 0;
	released = device_write(sysroot, "bus/pci/drivers/pci-stub/remove_id",
	    GPU_STUB_DISPLAY) == 0 && device_write(sysroot,
	    "bus/pci/drivers/pci-stub/remove_id", GPU_STUB_ACCEL) == 0;
	if (found)
		gpu_hold_slots(sysroot, fn, box->n);
	for (i = 0; released && i < box->n; i++)
		if (gpu_is_gpu(&fn[i]) && (!found || fn[i].boot) &&
		    strcmp(fn[i].drv, "pci-stub") == 0)
			gpu_release_fn(sysroot, &fn[i]);
	gpu_box_rows(box);
	return (gpu_report(sysroot, box, released));
}

/*
 * One pass under sysroot (/sys) at now, into *out: 0 for not yet its
 * time, 1 for a pass done (privsep.h, its unit test's).  A hwmon's fans
 * are its own files, or its device's where an old driver registered it
 * with no attributes of its own (f71882fg, w83627hf: hwmonN/device/
 * fanN_input, its name there too).  A fan whose device is runtime-
 * suspended is not read, as the read would wake it (an Intel Arc dGPU,
 * i915's fan1_input, never sleeping under a pass each 5 s): it is
 * HELPER_FAN_ASLEEP.
 */
int
monitor_fans(const char *sysroot, long long now, struct helper_fan_status *out)
{
	unsigned int		 hw[MONITOR_FAN_HWMONS], ch[MONITOR_FAN_CHANS];
	char			 dir[PATH_MAX], fdir[PATH_MAX], path[PATH_MAX];
	char			 name[HELPER_FAN_NAME], pm[16];
	struct helper_fan	*f;
	FILE			*fp;
	int			 nhw, nch, i, j, asleep;

	if (now < monitor_fan_next)
		return (0);
	monitor_fan_next = now + MONITOR_FAN_MS;
	memset(out, 0, sizeof(*out));
	if (snprintf(dir, sizeof(dir), "%s/class/hwmon", sysroot) >=
	    (int)sizeof(dir))
		return (1);
	nhw = monitor_fan_list(dir, "hwmon", "", hw, MONITOR_FAN_HWMONS);
	for (i = 0; i < nhw && out->n < HELPER_FANS; i++) {
		if (snprintf(dir, sizeof(dir), "%s/class/hwmon/hwmon%u",
		    sysroot, hw[i]) >= (int)sizeof(dir) ||
		    snprintf(fdir, sizeof(fdir), "%s/device", dir) >=
		    (int)sizeof(fdir))
			continue;
		nch = monitor_fan_list(dir, "fan", "_input", ch,
		    MONITOR_FAN_CHANS);
		if (nch == 0 && (nch = monitor_fan_list(fdir, "fan", "_input",
		    ch, MONITOR_FAN_CHANS)) == 0)
			continue;
		if (sys_line(dir, "name", name, sizeof(name)) != 0)
			(void)sys_line(fdir, "name", name,
			    sizeof(name));
		asleep = sys_line(fdir, "power/runtime_status", pm,
		    sizeof(pm)) == 0 && strcmp(pm, "suspended") == 0;
		for (j = 0; j < nch && out->n < HELPER_FANS; j++) {
			if (ch[j] == 0)
				continue;
			f = &out->f[out->n++];
			(void)strlcpy(f->name, name, sizeof(f->name));
			f->chan = ch[j];
			f->rpm = asleep ? HELPER_FAN_ASLEEP : HELPER_FAN_UNREAD;
			if (asleep)
				continue;
			/* Its own file, else its device's. */
			if (snprintf(path, sizeof(path), "%s/fan%u_input",
			    dir, ch[j]) >= (int)sizeof(path))
				continue;
			if ((fp = fopen(path, "re")) == NULL) {
				if (snprintf(path, sizeof(path),
				    "%s/fan%u_input", fdir, ch[j]) >=
				    (int)sizeof(path) ||
				    (fp = fopen(path, "re")) == NULL)
					continue;
			}
			if (fscanf(fp, "%u", &f->rpm) != 1 ||
			    f->rpm >= HELPER_FAN_ASLEEP)
				f->rpm = HELPER_FAN_UNREAD;
			(void)fclose(fp);
		}
	}
	return (1);
}

/*
 * FAN_STATUS: the fans as the monitor's last pass read them, for the F8
 * panel.  No body; the reply is a status and the record.
 */
static int
handle_fan_status(int ctl_fd)
{
	struct helper_resp	resp;

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &monitor_fan_status,
	    sizeof(monitor_fan_status)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}

/*
 * The firmware's versions (FW_STATUS, F8 and F1's About): read when they
 * ask, at most each MONITOR_FW_MS -- a version changes with a flash and a
 * boot, a GPU's blob with its driver's probe.  The monitor's: ESRT, the
 * ME and the kernel log are root's.
 */
#define MONITOR_FW_MS		10000
#define MONITOR_FW_DIRS		64	/* the names looked at, per directory */
static struct monitor_fw_kept	monitor_fw_kept;
static struct helper_fw_status	monitor_fw_status;

/* s, its blanks cut at both ends, in place. */
static char *
monitor_fw_trim(char *s)
{
	size_t	n;

	while (*s == ' ' || *s == '\t')
		s++;
	n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
		s[--n] = '\0';
	return (s);
}

/* One more, unless out is full or it has no version; each cut to fit. */
static void
monitor_fw_add(struct helper_fw_status *out, const char *what,
    const char *ver, const char *about)
{
	struct helper_fw	*f;

	if (out->n >= HELPER_FWS || what[0] == '\0' || ver[0] == '\0')
		return;
	f = &out->f[out->n++];
	(void)strlcpy(f->what, what, sizeof(f->what));
	(void)strlcpy(f->ver, ver, sizeof(f->ver));
	(void)strlcpy(f->about, about, sizeof(f->about));
}

/*
 * dir's names that start with pre, sorted, at most MONITOR_FW_DIRS: their
 * count, in *v (monitor_fw_free's); 0 when dir cannot be read.
 */
static int
monitor_fw_names(const char *dir, const char *pre, struct dirent ***v)
{
	struct dirent	**d;
	int		  n, i, k = 0;

	*v = NULL;
	if ((n = scandir(dir, &d, NULL, alphasort)) < 0)
		return (0);
	for (i = 0; i < n; i++) {
		if (k < MONITOR_FW_DIRS &&
		    strncmp(d[i]->d_name, pre, strlen(pre)) == 0)
			d[k++] = d[i];
		else
			free(d[i]);
	}
	*v = d;
	return (k);
}

static void
monitor_fw_free(struct dirent **v, int n)
{
	while (n > 0)
		free(v[--n]);
	free(v);
}

/*
 * A kernel record that says a firmware file's version, kept in *k by its
 * driver and kind ("i915 GuC"), the last said: "i915 0000:00:02.0: [drm]
 * GT0: GuC firmware i915/mtl_guc_70.bin version 70.36.0", "xe 0000:00:02.0:
 * [drm] Finished loading DMC firmware i915/lnl_dmc.bin (v2.22)"; a
 * version starts with a digit ("version (none)" is none).  The kernel's
 * alone: a record userspace wrote has a facility.
 */
static void
monitor_fw_log(char *rec, size_t n, void *arg)
{
	struct monitor_fw_kept	*k = arg;
	struct helper_fw	 f;
	char			*text, *p, *kind, *file, *ver;
	size_t			 dl, kl, fl, vl;
	uint32_t		 i;

	(void)n;
	if (kmsg_user_text(rec) != NULL || (text = strchr(rec, ';')) == NULL)
		return;
	text++;
	text[strcspn(text, "\n")] = '\0';
	if ((p = strstr(text, " firmware ")) == NULL)
		return;
	for (kind = p; kind > text && kind[-1] != ' '; kind--)
		;
	kl = (size_t)(p - kind);
	file = p + strlen(" firmware ");
	if (strncmp(file, "from ", 5) == 0)
		file += 5;
	fl = strcspn(file, " ");
	ver = file + fl;
	if (strncmp(ver, " version ", 9) == 0) {
		ver += 9;
		vl = strcspn(ver, " ,;");
	} else if (strncmp(ver, " (v", 3) == 0) {
		ver += 3;
		if (ver[vl = strcspn(ver, ")")] != ')')
			return;
	} else
		return;
	dl = strspn(text, "abcdefghijklmnopqrstuvwxyz0123456789_");
	if (dl == 0 || text[dl] != ' ' || kl == 0 || kl > 8 ||
	    strspn(kind, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	    "0123456789") < kl || fl == 0 || memchr(file, '/', fl) == NULL ||
	    vl == 0 || vl >= HELPER_FW_VER || ver[0] < '0' || ver[0] > '9')
		return;
	memset(&f, 0, sizeof(f));
	(void)snprintf(f.what, sizeof(f.what), "%.*s %.*s", (int)dl, text,
	    (int)kl, kind);
	(void)snprintf(f.ver, sizeof(f.ver), "%.*s", (int)vl, ver);
	(void)snprintf(f.about, sizeof(f.about), "%.*s", (int)fl, file);
	for (i = 0; i < k->n && strcmp(k->f[i].what, f.what) != 0; i++)
		;
	if (i < MONITOR_FW_LOG) {
		k->f[i] = f;
		if (i == k->n)
			k->n++;
	}
}

int
monitor_firmware(const char *sysroot, const char *procroot,
    void (*each)(void (*)(char *, size_t, void *), void *),
    long long now, struct monitor_fw_kept *kept,
    struct helper_fw_status *out)
{
	static const char *const	 amd[] = { "smc", "sos", "mec", "dmcub",
					    "vcn" };
	static const char *const	 esrt[] = { "uefi", "uefi system",
					    "uefi device", "uefi driver" };
	struct dirent			**v;
	char				 dir[PATH_MAX], sub[PATH_MAX];
	char				 a[128], b[128], c[128], line[256];
	char				*p, *e;
	unsigned long long		 n;
	FILE				*fp;
	size_t				 j;
	uint32_t			 i;
	int				 nv, k;

	if (now < kept->next)
		return (0);
	kept->next = now + MONITOR_FW_MS;
	memset(out, 0, sizeof(*out));

	/* The BIOS and the EC, as DMI has them. */
	if (snprintf(dir, sizeof(dir), "%s/class/dmi/id", sysroot) <
	    (int)sizeof(dir)) {
		(void)sys_line(dir, "bios_version", a, sizeof(a));
		(void)sys_line(dir, "bios_vendor", b, sizeof(b));
		(void)sys_line(dir, "bios_date", c, sizeof(c));
		(void)snprintf(line, sizeof(line), "%s%s%s",
		    monitor_fw_trim(b), b[0] != '\0' && c[0] != '\0' ? ", " :
		    "", monitor_fw_trim(c));
		monitor_fw_add(out, "bios", monitor_fw_trim(a), line);
		(void)sys_line(dir, "ec_firmware_release", a,
		    sizeof(a));
		monitor_fw_add(out, "ec", monitor_fw_trim(a), "");
	}

	/* The CPU's microcode: the first cpu's, as all have it. */
	if (snprintf(sub, sizeof(sub), "%s/cpuinfo", procroot) <
	    (int)sizeof(sub) && (fp = fopen(sub, "re")) != NULL) {
		while (fgets(line, sizeof(line), fp) != NULL)
			if (strncmp(line, "microcode", 9) == 0 &&
			    (p = strchr(line, ':')) != NULL) {
				p[1 + strcspn(p + 1, "\n")] = '\0';
				monitor_fw_add(out, "microcode",
				    monitor_fw_trim(p + 1), "cpu0");
				break;
			}
		(void)fclose(fp);
	}

	/*
	 * The ME: its first line, "0:16.1.30.2307", the running one; what it
	 * is, for F8, in place of its device's name.
	 */
	if (snprintf(dir, sizeof(dir), "%s/class/mei", sysroot) <
	    (int)sizeof(dir) && (nv = monitor_fw_names(dir, "mei", &v)) > 0) {
		if (snprintf(sub, sizeof(sub), "%s/%s", dir, v[0]->d_name) <
		    (int)sizeof(sub) &&
		    sys_line(sub, "fw_ver", a, sizeof(a)) == 0) {
			p = (e = strchr(a, ':')) != NULL ? e + 1 : a;
			monitor_fw_add(out, "intel me", monitor_fw_trim(p),
			    "on, reads all memory: see F9");
		}
		monitor_fw_free(v, nv);
	}

	/*
	 * The AMD PSP, as ccp holds it, each PCI function a "0000:" name: its
	 * boot loader's version, what it is, as the ME's; its TEE's.  A
	 * function that says neither (a CCP alone) is not listed.
	 */
	if (snprintf(dir, sizeof(dir), "%s/bus/pci/drivers/ccp", sysroot) <
	    (int)sizeof(dir) && (nv = monitor_fw_names(dir, "0", &v)) > 0) {
		for (k = 0; k < nv; k++) {
			if (snprintf(sub, sizeof(sub), "%s/%s", dir,
			    v[k]->d_name) >= (int)sizeof(sub))
				continue;
			if (sys_line(sub, "bootloader_version", a,
			    sizeof(a)) == 0)
				monitor_fw_add(out, "amd psp",
				    monitor_fw_trim(a),
				    "on, reads all memory: see F9");
			if (sys_line(sub, "tee_version", a,
			    sizeof(a)) == 0)
				monitor_fw_add(out, "amd psp tee",
				    monitor_fw_trim(a), v[k]->d_name);
		}
		monitor_fw_free(v, nv);
	}

	/* A GPU's blobs: amdgpu's sysfs, then the log's (i915's, xe's). */
	if (snprintf(dir, sizeof(dir), "%s/class/drm", sysroot) <
	    (int)sizeof(dir) && (nv = monitor_fw_names(dir, "card", &v)) > 0) {
		for (k = 0; k < nv; k++) {
			if (strchr(v[k]->d_name, '-') != NULL)
				continue;	/* a connector */
			for (j = 0; j < sizeof(amd) / sizeof(amd[0]); j++) {
				if (snprintf(sub, sizeof(sub),
				    "%s/%s/device/fw_version", dir,
				    v[k]->d_name) >= (int)sizeof(sub) ||
				    snprintf(b, sizeof(b), "%s_fw_version",
				    amd[j]) >= (int)sizeof(b) ||
				    sys_line(sub, b, a, sizeof(a)) != 0)
					continue;
				(void)snprintf(c, sizeof(c), "amdgpu %s",
				    amd[j]);
				monitor_fw_add(out, c, monitor_fw_trim(a),
				    v[k]->d_name);
			}
		}
		monitor_fw_free(v, nv);
	}
	if (each != NULL)
		each(monitor_fw_log, kept);
	for (i = 0; i < kept->n; i++)
		monitor_fw_add(out, kept->f[i].what, kept->f[i].ver,
		    kept->f[i].about);

	/* Each UEFI capsule ESRT names: its kind, its version, its GUID. */
	if (snprintf(dir, sizeof(dir), "%s/firmware/efi/esrt/entries",
	    sysroot) < (int)sizeof(dir) &&
	    (nv = monitor_fw_names(dir, "entry", &v)) > 0) {
		for (k = 0; k < nv; k++) {
			if (snprintf(sub, sizeof(sub), "%s/%s", dir,
			    v[k]->d_name) >= (int)sizeof(sub) ||
			    sys_line(sub, "fw_version", a,
			    sizeof(a)) != 0)
				continue;
			errno = 0;
			n = strtoull(a, &e, 0);
			if (errno != 0 || e == a || n > UINT32_MAX)
				continue;
			(void)snprintf(a, sizeof(a), "0x%08llx", n);
			(void)sys_line(sub, "fw_type", b, sizeof(b));
			j = strtoul(b, &e, 10);
			if (e == b || j >= sizeof(esrt) / sizeof(esrt[0]))
				j = 0;
			(void)sys_line(sub, "fw_class", c, sizeof(c));
			monitor_fw_add(out, esrt[j], a, monitor_fw_trim(c));
		}
		monitor_fw_free(v, nv);
	}

	/* Each Thunderbolt router's NVM. */
	if (snprintf(dir, sizeof(dir), "%s/bus/thunderbolt/devices",
	    sysroot) < (int)sizeof(dir) &&
	    (nv = monitor_fw_names(dir, "", &v)) > 0) {
		for (k = 0; k < nv; k++) {
			if (v[k]->d_name[0] == '.' ||
			    snprintf(sub, sizeof(sub), "%s/%s", dir,
			    v[k]->d_name) >= (int)sizeof(sub) ||
			    sys_line(sub, "nvm_version", a,
			    sizeof(a)) != 0)
				continue;
			(void)sys_line(sub, "device_name", b,
			    sizeof(b));
			(void)snprintf(c, sizeof(c), "tb %.12s", v[k]->d_name);
			monitor_fw_add(out, c, monitor_fw_trim(a),
			    monitor_fw_trim(b));
		}
		monitor_fw_free(v, nv);
	}

	/* Each NVMe, then each disk: its firmware's revision, its model. */
	if (snprintf(dir, sizeof(dir), "%s/class/nvme", sysroot) <
	    (int)sizeof(dir) && (nv = monitor_fw_names(dir, "nvme", &v)) > 0) {
		for (k = 0; k < nv; k++) {
			if (snprintf(sub, sizeof(sub), "%s/%s", dir,
			    v[k]->d_name) >= (int)sizeof(sub) ||
			    sys_line(sub, "firmware_rev", a,
			    sizeof(a)) != 0)
				continue;
			(void)sys_line(sub, "model", b, sizeof(b));
			monitor_fw_add(out, v[k]->d_name, monitor_fw_trim(a),
			    monitor_fw_trim(b));
		}
		monitor_fw_free(v, nv);
	}
	if (snprintf(dir, sizeof(dir), "%s/block", sysroot) <
	    (int)sizeof(dir) && (nv = monitor_fw_names(dir, "sd", &v)) > 0) {
		for (k = 0; k < nv; k++) {
			if (snprintf(sub, sizeof(sub), "%s/%s/device", dir,
			    v[k]->d_name) >= (int)sizeof(sub) ||
			    sys_line(sub, "rev", a, sizeof(a)) != 0)
				continue;
			(void)sys_line(sub, "model", b, sizeof(b));
			monitor_fw_add(out, v[k]->d_name, monitor_fw_trim(a),
			    monitor_fw_trim(b));
		}
		monitor_fw_free(v, nv);
	}
	return (1);
}

/*
 * FW_STATUS: the firmware's versions, read again when the last read is
 * MONITOR_FW_MS old.  No body; the reply is a status and the record.
 */
static int
handle_fw_status(int ctl_fd)
{
	struct helper_resp	resp;

	(void)monitor_firmware("/sys", "/proc", monitor_kmsg_each,
	    monitor_now_ms(), &monitor_fw_kept, &monitor_fw_status);
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &monitor_fw_status,
	    sizeof(monitor_fw_status)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}

/*
 * GPU_STATUS: the box device_gpu_hold kept and the gate filled, as codes
 * (gpu_status_pack), and each GPU's ATS read now (gpu_status_ats); a dev
 * run's box is GPU_BOX_NOT_PID1.  No body; the
 * reply is a status and the record.
 */
static int
handle_gpu_status(int ctl_fd)
{
	struct helper_gpu_status	s;
	struct helper_resp		resp;

	gpu_status_pack(&gpu_box, &s);
	gpu_status_ats("/sys", &gpu_box, mon_scrub_resetting(&monitor_scrub,
	    &gpu_box), &s);
	/* This boot's hangs, and the shared paths' state, the trip first. */
	s.hangs = monitor_hang_book;
	if (monitor_hang_trip.tripped)
		s.hangs.shared = monitor_hang_wedged ? HELPER_SHARED_WEDGE :
		    HELPER_SHARED_TRIP;
	else if (!monitor_hang_gate_ok)
		s.hangs.shared = HELPER_SHARED_BOX;
	else
		s.hangs.shared = HELPER_SHARED_ON;
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &s, sizeof(s)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}

/* The place, for F6 and F11: running, or the last job's end; a header
 * pending; a record's place no job reached, its newest copy. */
static void
monitor_place_status(struct helper_disk_place *p)
{
	memset(p, 0, sizeof(*p));
	if (monitor_place.pending)
		p->flags |= HELPER_PLACE_F_OLDHDR;
	if (monitor_place.r.nlate >= TM_PLACE_LATE_ALERT)
		p->flags |= HELPER_PLACE_F_LATE;
	if (monitor_place.nonet)
		p->flags |= HELPER_PLACE_F_NONET;
	p->kind = monitor_place.kind;
	if (monitor_place.running)
		p->state = HELPER_PLACE_RUNNING;
	else if (!monitor_place.have_last && monitor_place.kind != 0) {
		p->state = HELPER_PLACE_ABSENT;
		memcpy(p->last, monitor_place.newest, sizeof(p->last));
	} else if (monitor_place.have_last) {
		p->state = HELPER_PLACE_DONE;
		p->code = (uint32_t)monitor_place.last.code;
		p->free = monitor_place.last.free;
		p->flags |= monitor_place.last.noreflink ?
		    HELPER_PLACE_F_NOREFLINK : 0;
		memcpy(p->last, monitor_place.last.last, sizeof(p->last));
	}
	p->last[sizeof(p->last) - 1] = '\0';
}

/* The USB disks the box admitted, each its device, size and name. */
static void
monitor_tm_disks(struct helper_tm_status *out)
{
	struct monitor_place_disk	d[MONITOR_PLACE_DISKS];
	char				p[64], b[32];
	size_t				n, i;
	ssize_t				k;
	int				fd;

	_Static_assert(MONITOR_PLACE_DISKS == HELPER_TM_DISKS,
	    "F11's disks are the place's candidates");
	n = monitor_place_disks(d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n; i++) {
		out->disks[i].dev = (uint64_t)d[i].dev;
		(void)strlcpy(out->disks[i].name, d[i].name,
		    sizeof(out->disks[i].name));
		(void)snprintf(p, sizeof(p), "/sys/block/%s/size", d[i].name);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) >= 0) {
			k = read(fd, b, sizeof(b) - 1);
			(void)close(fd);
			b[k > 0 ? k : 0] = '\0';
			out->disks[i].bytes = strtoull(b, NULL, 10) * 512;
		}
	}
	out->ndisks = (uint32_t)n;
}

/*
 * TM_STATUS (doc/design-timemachine.md, "F11"): the switch, the store's
 * room, the home's size, the hourly free readings, the last point's end,
 * the place, the keep set's week and the points as last found.  No body.
 */
static int
handle_tm_status(int ctl_fd)
{
	static struct helper_tm_status	 out;
	static time_t			 wk[7 * 24];
	static int			 keep[7 * 24];
	struct monitor_session		*ms;
	struct helper_resp		 resp;
	struct statvfs			 sv;
	struct stat			 st;
	const char			*label;
	time_t				 now = time(NULL);
	long				 i;

	memset(&out, 0, sizeof(out));
	if ((ms = monitor_place_home(&label)) != NULL) {
		out.home = 1;
		out.on = (uint32_t)monitor_points_on();
		out.src = monitor_tm.tm & KEYS_PLACE_TM_SET ?
		    HELPER_TM_SRC_F11 : HELPER_TM_SRC_CONF;
		if (statvfs(SESSION_IMAGE_ROOT, &sv) == 0) {
			out.store_size = (uint64_t)sv.f_blocks * sv.f_frsize;
			out.store_free = (uint64_t)sv.f_bavail * sv.f_frsize;
			out.room = (uint32_t)points_room(sv.f_bavail,
			    sv.f_blocks);
		}
		if (fstat(ms->dc_home.img_fd, &st) == 0)
			out.home_bytes = (uint64_t)st.st_blocks * 512;
		out.nfree = monitor_tm.nfree;
		memcpy(out.frees, monitor_tm.frees, sizeof(out.frees));
		out.last = monitor_tm.last;
		monitor_place_status(&out.place);
		/* The worst case's K: a point an hour for a week, kept. */
		for (i = 0; i < 7 * 24; i++)
			wk[i] = now - now % 3600 - (time_t)i * 3600;
		out.keep_week = (uint32_t)points_keep(wk, 7 * 24, now, keep);
		for (i = 0; i < monitor_tm.npoints; i++)
			out.hours[i] = (int64_t)monitor_tm.hours[i];
		out.npoints = monitor_tm.npoints > 0 ?
		    (uint32_t)monitor_tm.npoints : 0;
		out.make = monitor_tm.make;
		out.anchor_bytes = monitor_tm.anchor_bytes;
		memcpy(out.make_why, monitor_tm.make_why,
		    sizeof(out.make_why));
		/* No place: the disks F11 offers. */
		if (monitor_place.kind == 0)
			monitor_tm_disks(&out);
	}
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &out, sizeof(out)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}

/* The record's switch set to tm (KEYS_PLACE_TM_*), sealed.  0, -1. */
static int
monitor_tm_write(uint32_t tm)
{
	struct keys_place_rec	r;
	int			sfd, rc = -1;

	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (monitor_keys_place(sfd, &r) >= 0) {
		r.flags = (r.flags & ~KEYS_PLACE_TM) | tm;
		rc = monitor_keys_place_write(sfd, &r);
		monitor_store_time_put();
	}
	explicit_bzero(&r, sizeof(r));
	(void)close(sfd);
	return (rc);
}

/*
 * The make's key child (place_make_child): the password, the home key
 * and label, the bus child's socket at 4, its answer to the monitor at
 * 3, nothing else of the monitor's; no bus, no VM.
 */
static pid_t
monitor_place_keys_fork(const char *pass, const uint8_t *home,
    const char *label, int kfd, int ch)
{
	struct place_made	m;
	pid_t			pid;
	int			h[2];

	if ((pid = fork()) != 0)
		return (pid);
	if ((h[0] = fcntl(ch, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (h[1] = fcntl(kfd, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    dup3(h[0], PLACE_FD_CH, O_CLOEXEC) != PLACE_FD_CH ||
	    dup3(h[1], PLACE_FD_BUS, O_CLOEXEC) != PLACE_FD_BUS)
		_exit(1);
	closefrom(PLACE_FD_BUS + 1);
	(void)place_make_child(PLACE_FD_BUS, PLACE_FD_CH, pass, home, label,
	    &m);
	explicit_bzero(&m, sizeof(m));
	_exit(0);
}

/*
 * F11's make (doc/design-timemachine.md, "A USB disk made the place at
 * run time"): dev one of the USB disks the box admitted, opened O_EXCL
 * (the boot disk and a mounted one refuse it) and checked to be dev, that
 * open the backup VM's; the job a make.  The password and the home key
 * go to the key child alone, and pass is wiped here before the bus child
 * forks: the child that parses the disk's replies never holds them.  0
 * started, or -1 with the reason in *why.
 */
static int
monitor_place_make(dev_t dev, char *pass, const char **why)
{
	struct monitor_place_disk	 d[MONITOR_PLACE_DISKS];
	struct place_job		 j;
	struct stat			 st;
	uint8_t				 home[KEYS_HOME_KEY_LEN];
	char				 path[64];
	const char			*label;
	size_t				 n, i;
	int				 kv[2] = { -1, -1 }, cm[2] = { -1, -1 };
	int				 dfd = -1, rc = -1;
	pid_t				 pid;

	memset(&j, 0, sizeof(j));
	j.point_fd = j.anchor_fd = j.keys_fd = -1;
	*why = "the backup VM did not start";
	if (monitor_place_home(&label) == NULL) {
		*why = "this world has no home image";
		return (-1);
	}
	n = monitor_place_disks(d, MONITOR_PLACE_DISKS);
	for (i = 0; i < n && d[i].dev != dev; i++)
		;
	if (i == n) {
		*why = "not a USB disk the box admitted: accept it in F7";
		return (-1);
	}
	(void)snprintf(path, sizeof(path), "/dev/%s", d[i].name);
	if ((dfd = open(path, O_RDWR | O_EXCL | O_CLOEXEC | O_NOCTTY)) < 0) {
		*why = errno == EBUSY ? "this disk is in use: the boot disk, "
		    "or mounted" : "the disk does not open";
		return (-1);
	}
	if (fstat(dfd, &st) != 0 || !S_ISBLK(st.st_mode) || st.st_rdev !=
	    dev) {
		*why = "the disk changed: look again";
		goto out;
	}
	if (monitor_keys_home_key(home, sizeof(home)) != 0) {
		*why = "the home's key is not held";
		goto out;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, kv) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cm) != 0 ||
	    fcntl(cm[0], F_SETFL, O_NONBLOCK) != 0 ||
	    (pid = monitor_place_keys_fork(pass, home, label, kv[1],
	    cm[1])) < 0) {
		*why = "no key child for it";
		goto out;
	}
	explicit_bzero(pass, strlen(pass));
	explicit_bzero(home, sizeof(home));
	monitor_place.keys = pid;
	monitor_place.keys_ch = cm[0];
	cm[0] = -1;
	(void)close(kv[1]);	/* the bus child's end its alone: EOF ends it */
	kv[1] = -1;
	j.mode = PLACE_JOB_MAKE;
	j.keys_fd = kv[0];
	j.now = time(NULL);
	j.by_ms = (uint64_t)monitor_now_ms() + TM_PLACE_MAKE_MS;
	if ((rc = monitor_place_launch(&j, dfd, 0)) == 0) {
		*why = NULL;
		monitor_place.disk = dev;
		monitor_tm.make = HELPER_TM_MAKE_RUNNING;
		monitor_tm.make_why[0] = '\0';
		warnx("monitor: place: F11 makes one");
	} else {
		(void)kill(monitor_place.keys, SIGKILL);	/* the reap's */
		(void)close(monitor_place.keys_ch);
		monitor_place.keys_ch = -1;
	}
out:
	explicit_bzero(home, sizeof(home));
	for (i = 0; i < 2; i++) {
		if (kv[i] >= 0)
			(void)close(kv[i]);
		if (cm[i] >= 0)
			(void)close(cm[i]);
	}
	(void)close(dfd);	/* the VMM's open holds O_EXCL */
	return (rc);
}

/*
 * The make's key child's answer, once the bus child is reaped (it wrote
 * the monitor's first, then the bus child's): m, or a refusal.  The key
 * child killed if it is still there.
 */
static void
monitor_place_keys_take(struct place_made *m)
{
	if (monitor_place.keys_ch == -1 || read(monitor_place.keys_ch, m,
	    sizeof(*m)) != (ssize_t)sizeof(*m)) {
		memset(m, 0, sizeof(*m));
		m->verdict = -1;
	}
	m->why[sizeof(m->why) - 1] = '\0';
	if (monitor_place.keys_ch != -1)
		(void)close(monitor_place.keys_ch);
	monitor_place.keys_ch = -1;
	if (monitor_place.keys != -1)
		(void)kill(monitor_place.keys, SIGKILL);	/* the reap's */
}

/*
 * F11's make reaped: a place made or adopted, as the bus child put it
 * and the key child judged it, written into the record (the world's must
 * still have none): the key child's keys and header, its address the
 * disk's file system by UUID, its screen hash the one the password
 * matched; the next copy poked.  Its words for TM_STATUS.
 */
static void
monitor_place_made(struct place_out *o)
{
	struct keys_place_rec	r;
	struct place_made	m;
	uint32_t		tm;
	int			sfd = -1, ok = 0;

	monitor_place_keys_take(&m);
	monitor_tm.make = HELPER_TM_MAKE_REFUSED;
	(void)snprintf(monitor_tm.make_why, sizeof(monitor_tm.make_why),
	    "%s", o->why[0] != '\0' ? o->why : place_code_name(o->code));
	if ((o->code == PLACE_MADE && m.verdict != 0) ||
	    (o->code == PLACE_ADOPTED && m.verdict != 1))
		(void)snprintf(monitor_tm.make_why,
		    sizeof(monitor_tm.make_why), "the key child's verdict is "
		    "not the make's");
	else if ((o->code == PLACE_MADE || o->code == PLACE_ADOPTED) &&
	    (sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		if (monitor_keys_place(sfd, &r) != 1)
			(void)snprintf(monitor_tm.make_why,
			    sizeof(monitor_tm.make_why), "the world has a "
			    "place already");
		else {
			tm = r.flags & KEYS_PLACE_TM;
			memset(&r, 0, sizeof(r));
			r.kind = KEYS_PLACE_USB;
			r.flags = tm;
			r.place = m.place;
			memcpy(r.hdr, m.hdr, sizeof(r.hdr));
			ok = snprintf(r.addr, sizeof(r.addr), "usb:%s/",
			    o->uuid) < (int)sizeof(r.addr) &&
			    monitor_keys_screen_hash(r.screen,
			    sizeof(r.screen)) == 0 &&
			    monitor_keys_place_write(sfd, &r) == 0;
			monitor_store_time_put();
			if (!ok)
				(void)snprintf(monitor_tm.make_why,
				    sizeof(monitor_tm.make_why), "the world's "
				    "record of it is not written");
		}
		explicit_bzero(&r, sizeof(r));
		(void)close(sfd);
	}
	explicit_bzero(&m, sizeof(m));
	if (ok) {
		monitor_tm.make = HELPER_TM_MAKE_DONE;
		(void)snprintf(monitor_tm.make_why,
		    sizeof(monitor_tm.make_why), "%s",
		    o->code == PLACE_MADE ? "the place is made" :
		    "the place is adopted, its copies kept");
		monitor_place.kind = KEYS_PLACE_USB;
		monitor_place.newest[0] = '\0';
		monitor_place.r.found = monitor_place.disk;
		tm_round_poke(&monitor_place.r);
	}
	warnx("monitor: place: F11: %s", monitor_tm.make_why);
}

/*
 * TM_SET: points on, off, every point deleted, or a USB disk made the
 * place, each checked: the body whole (every field the mode does not use
 * zero, a password's bytes past its length zero, none NUL within it), a
 * home, no point child, copy or re-wrap running, a delete's count still
 * the count; a place's: none yet, the password the screen hash's under
 * the lock screen's backoff, the disk as monitor_place_make takes it.
 * The switch is written to the record before the answer: its rename the
 * commit.
 */
static int
handle_tm_set(int ctl_fd)
{
	struct keys_place_rec	 r;
	struct helper_tm_set	 b;
	struct helper_resp	 resp;
	const char		*label, *why = NULL;
	char			 msg[96];
	size_t			 i;
	int			 sfd, throttled, noverif, zeros = 1;

	if (readn(ctl_fd, &b, sizeof(b)) != 0) {
		explicit_bzero(&b, sizeof(b));
		return (-1);	/* the stream is dead */
	}
	for (i = b.mode == HELPER_TM_PLACE && b.passlen < sizeof(b.pass) ?
	    b.passlen : 0; i < sizeof(b.pass); i++)
		zeros = zeros && b.pass[i] == '\0';
	if (b.mode < HELPER_TM_ON || b.mode > HELPER_TM_PLACE ||
	    b.zero != 0 || !zeros ||
	    (b.mode != HELPER_TM_DELETE && b.count != 0) ||
	    (b.mode != HELPER_TM_PLACE && (b.dev != 0 || b.passlen != 0)) ||
	    (b.mode == HELPER_TM_PLACE && (b.passlen == 0 || b.passlen >
	    KEYS_SCREEN_PASS_MAX || memchr(b.pass, '\0', b.passlen) != NULL)))
		why = "a request F11 does not make";
	else if (monitor_place_home(&label) == NULL)
		why = "this world has no home image: no points";
	else if (monitor_point.pid != -1 || monitor_place.child != -1 ||
	    monitor_rewrap.pid != -1 || !monitor_tm.read)
		why = "busy: a point or a copy is running; try again in a "
		    "minute";
	else if (b.mode == HELPER_TM_DELETE) {
		monitor_tm_list();
		if (monitor_tm.npoints <= 0)
			why = "no points to delete";
		else if ((uint32_t)monitor_tm.npoints != b.count)
			why = "the points changed: look again";
	} else if (b.mode == HELPER_TM_PLACE) {
		if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC)) < 0 ||
		    monitor_keys_place(sfd, &r) != 1)
			why = "the world has a place already";
		explicit_bzero(&r, sizeof(r));
		if (sfd >= 0)
			(void)close(sfd);
		if (why == NULL && !screen_check(b.pass, &throttled,
		    &noverif))
			why = throttled ? "the password was wrong: wait, then "
			    "try again" : "the password is wrong";
		if (why == NULL && monitor_place_make((dev_t)b.dev, b.pass,
		    &why) != 0 && why == NULL)
			why = "the backup VM did not start";
	}
	explicit_bzero(b.pass, sizeof(b.pass));	/* held the password */
	if (why == NULL && (b.mode == HELPER_TM_ON || b.mode ==
	    HELPER_TM_OFF) && monitor_tm_write(KEYS_PLACE_TM_SET |
	    (b.mode == HELPER_TM_ON ? KEYS_PLACE_TM_ON : 0)) != 0)
		why = "the switch is not written";
	if (why != NULL) {
		warnx("monitor: points: F11 refused: %s", why);
		send_error(ctl_fd, why);
		return (0);
	}
	if (b.mode == HELPER_TM_DELETE) {
		(void)snprintf(msg, sizeof(msg), "points: %u deleted in F11",
		    b.count);
		monitor_points_drop(msg, 0);
	} else if (b.mode != HELPER_TM_PLACE) {
		monitor_tm.tm = KEYS_PLACE_TM_SET | (b.mode == HELPER_TM_ON ?
		    KEYS_PLACE_TM_ON : 0);
		if (b.mode == HELPER_TM_ON)
			warnx("monitor: points: on, set in F11");
		else
			warnx("monitor: points: off, set in F11, %ld kept",
			    monitor_tm.npoints > 0 ? monitor_tm.npoints : 0);
	}
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	return (send_resp(ctl_fd, &resp, -1, -1) != 0 ? -1 : 0);
}

/*
 * SETTINGS: F12's, read from the world's record, or set in it whole
 * (helper.h): a SET's body checked first, the record's other fields kept,
 * its rename the commit before the answer.  The log says what, never a
 * value.
 */
static int
handle_settings(int ctl_fd)
{
	struct keys_place_rec	 r;
	struct helper_settings	 b;
	struct helper_resp	 resp;
	const char		*why = NULL;
	int			 sfd = -1;

	if (readn(ctl_fd, &b, sizeof(b)) != 0)
		return (-1);	/* the stream is dead */
	memset(&r, 0, sizeof(r));
	if ((b.mode != HELPER_SETTINGS_GET && b.mode != HELPER_SETTINGS_SET) ||
	    b.zero != 0 || (b.mode == HELPER_SETTINGS_GET ? memcmp(&b.s,
	    &r.settings, sizeof(b.s)) != 0 : !keys_settings_ok(&b.s)))
		why = "a request F12 does not make";
	else if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || monitor_keys_place(sfd, &r) < 0)
		why = "the record does not open";
	else if (b.mode == HELPER_SETTINGS_SET) {
		r.settings = b.s;
		if (monitor_keys_place_write(sfd, &r) != 0)
			why = "the settings are not written";
		else {
			monitor_store_time_put();
			warnx("monitor: settings saved");
		}
	}
	b.s = r.settings;
	explicit_bzero(&r, sizeof(r));	/* held the place's keys */
	if (sfd >= 0)
		(void)close(sfd);
	if (why != NULL) {
		warnx("monitor: settings: F12 refused: %s", why);
		send_error(ctl_fd, why);
		return (0);
	}
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &b, sizeof(b)) != 0)
		return (-1);
	return (0);
}

/*
 * DISK_STATUS: each session the monitor runs, its kind and its images,
 * the root (a VM's disk) then the home, each its dm device and its du,
 * for the F6 panel.  No body; the reply is a status and the record.
 */
static int
handle_disk_status(int ctl_fd)
{
	static struct helper_disk_status	 out;
	struct helper_disk_session		*s;
	struct helper_resp			 resp;
	int					 i;

	memset(&out, 0, sizeof(out));
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (!msessions[i].active)
			continue;
		s = &out.s[out.n++];
		(void)strlcpy(s->name, msessions[i].name, sizeof(s->name));
		s->kind = msessions[i].kind == SESSION_KIND_VM ?
		    HELPER_DISK_VM : msessions[i].kind ==
		    SESSION_KIND_CONTAINER ? HELPER_DISK_CONTAINER :
		    HELPER_DISK_DAEMON;
		/* A home is a container image's (session_config_validate). */
		if (msessions[i].have_dc) {
			monitor_disk_image(&msessions[i].dc,
			    &s->img[s->nimg++]);
			if (msessions[i].have_dc_home)
				monitor_disk_image(&msessions[i].dc_home,
				    &s->img[s->nimg++]);
		}
		out.nimg += s->nimg;
	}
	monitor_place_status(&out.place);
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	if (send_resp(ctl_fd, &resp, -1, -1) != 0 ||
	    writen(ctl_fd, &out, sizeof(out)) != 0)
		return (-1);	/* the stream is dead */
	return (0);
}

void
privsep_power_off(void)
{
	if (getpid() != 1) {
		warnx("monitor: power off refused: not PID 1, so not the "
		    "box's to switch off; this run ends, the host stays up");
		return;
	}
	sync();
	(void)reboot(RB_POWER_OFF);
	warn("power off: reboot(RB_POWER_OFF)");
}

/*
 * The monitor's original stdout, saved before monitor_close_fds()
 * nulls fd 1: a VM's guest console rides its child's stdout and is
 * the only boot diagnostic a guest has, so kind=vm children get the
 * real one back for the duration of their launch.
 */
static int			monitor_saved_stdout = -1;

static void	monitor_stdout_expose(void);
static void	monitor_stdout_null(void);

static void
monitor_sigterm(int sig)
{
	(void)sig;
	monitor_quit = 1;
}

/*
 * A session ended that no one asked to end (an exit 0 is neither said
 * nor raised): said, with why -- the SESSION_EXIT_* strings are
 * useless if the one who reaps it stays silent -- and raised on the
 * async channel, the user's to see (a VM's end named by its VMM's code;
 * a container's never hostile).  The reaper, and a destroy whose kill
 * reaps an end the session came to on its own, both come here.
 */
static void
monitor_session_ended(struct monitor_session *ms, int status)
{
	const char	*es;
	uint32_t	 code;

	if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
		es = session_end_str(ms->kind == SESSION_KIND_VM,
		    WEXITSTATUS(status));
		warnx("session %s: exited %d%s%s", ms->name,
		    WEXITSTATUS(status), es != NULL ? ": " : "",
		    es != NULL ? es : "");
	} else if (WIFSIGNALED(status))
		warnx("session %s: killed by signal %d", ms->name,
		    WTERMSIG(status));
	code = alert_for_end(ms->kind == SESSION_KIND_VM, status);
	if (code != 0)
		mon_async_raise(&monitor_alerts, code, monitor_slot_tag(ms),
		    ms->name, (uint64_t)monitor_now_ms());
}

/*
 * The net VM's restarts come to the longest wait, said once until a trunk
 * lives: its ends, or its starts that failed.
 */
static void
monitor_trunk_capped(void)
{
	if (net_trunk_capped(&monitor_trunk))
		mon_async_raise(&monitor_alerts, ALERT_NET_BACKOFF,
		    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE,
		    (uint64_t)monitor_now_ms());
}

/* Reap dead session children, clean up their cgroups. */
static void
reap_sessions(void)
{
	pid_t		pid;
	uint32_t	code;
	int		status, i, quiet;

	for (;;) {
		pid = waitpid(-1, &status, WNOHANG);
		if (pid <= 0)
			break;
		if (pid == monitor_child_pid) {
			note_compositor_exit(status);
			continue;
		}
		if (net_dhcp_reaped(&monitor_dhcp, pid, status))
			continue;	/* its socket's hang-up stops it */
		if (pid == monitor_take.pid) {
			monitor_take.pid = -1;	/* its answer's end says */
			continue;
		}
		if (pid == monitor_point.pid) {	/* the tick finishes it */
			monitor_point.status = status;
			monitor_point.reaped = 1;
			continue;
		}
		/* The copy child and its VM: the tick merges the result. */
		if (pid == monitor_place.child) {
			monitor_place.status = status;
			monitor_place.child_done = 1;
			monitor_place.done_ms = (uint64_t)monitor_now_ms();
			continue;
		}
		if (pid == monitor_place.vmm) {
			monitor_place.vmm = -1;
			monitor_place_port_release();
			/* A VM whose child never ran: its end is here. */
			if (monitor_place.child == -1) {
				monitor_out_close(&monitor_place_out);
				(void)session_cleanup(BACKUP_NAME);
			}
			continue;
		}
		if (pid == monitor_rewrap.pid) {
			monitor_rewrap.done = 1;
			continue;
		}
		if (pid == monitor_place.keys) {	/* its answer is read */
			monitor_place.keys = -1;
			continue;
		}
		/* The hand-off's take, probe or hold child. */
		if (mon_scrub_reaped(&monitor_scrub, pid, status))
			continue;
		quiet = monitor_trunk.quiet && pid == monitor_trunk.pid;
		if ((code = net_trunk_reaped(&monitor_trunk, pid, status,
		    (uint64_t)monitor_now_ms())) != 0) {
			if (WIFSIGNALED(status))
				warnx("trunk: killed by signal %d",
				    WTERMSIG(status));
			else
				warnx("trunk: exited %d", WEXITSTATUS(status));
			/*
			 * Its end to the glass -- at the longest wait,
			 * said once, only a hostile or filtered end still --
			 * and its restarts come to the longest wait.
			 */
			if (!(quiet && code == ALERT_NET_KILL) &&
			    (!monitor_trunk.rs.cap_said ||
			    alert_rank(code) >= 2))
				mon_async_raise(&monitor_alerts, code,
				    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE,
				    (uint64_t)monitor_now_ms());
			monitor_out_close(&monitor_trunk_out);
			/* A take's restart is no end, nor a wait. */
			if (!quiet)
				monitor_trunk_capped();
			(void)session_cleanup(NET_TRUNK_NAME);
			/* A fresh net VM holds nothing: no slot waits. */
			monitor_held_free_all();
			continue;	/* the tick starts the next */
		}
		/* The gfx VM's VMM or a slot's vmm-gfx (monitor_gfxvm_reaped). */
		if (monitor_gfxvm_reaped(pid, status))
			continue;
		/* The screen's VMM or its vmm-gfx (monitor_screen_reaped). */
		if (monitor_screen_reaped(pid, status))
			continue;
		/*
		 * A VM's vmm-gfx, judged after the pass.  Its cgroup goes only
		 * once its VMM is reaped too: the blobs the VMM still maps stay
		 * charged to it until then.
		 */
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
			if (mon_gfx_reaped(&msessions[i].gfx, pid,
			    (uint64_t)monitor_now_ms()))
				break;
		if (i < MONITOR_MAX_SESSIONS) {
			/*
			 * Its number, its VM's for a hang record that comes
			 * after the reap; its end, for an H with no pid.
			 */
			mon_hang_grace_add(&monitor_hang_grace, (uint32_t)pid,
			    msessions[i].name, (uint64_t)monitor_now_ms());
			mon_hang_end_add(&monitor_hang_ends,
			    (uint64_t)monitor_now_ms());
			if (WIFSIGNALED(status))
				warnx("vmm-gfx %s: killed by signal %d",
				    msessions[i].name, WTERMSIG(status));
			else
				warnx("vmm-gfx %s: exited %d",
				    msessions[i].name, WEXITSTATUS(status));
			monitor_out_close(&msessions[i].gfx_out);
			monitor_gfx_cgroup_ends(&msessions[i]);
			continue;
		}
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
			if (msessions[i].active &&
			    msessions[i].child_pid == pid) {
				/* A destroy's own signal is the end asked for. */
				if (!(msessions[i].gpu_destroy &&
				    WIFSIGNALED(status) && WTERMSIG(status) ==
				    msessions[i].gpu_sig))
					monitor_session_ended(&msessions[i],
					    status);
				monitor_vm_gpu_end(&msessions[i], status);
				/*
				 * A template's monitor lock and its dirty
				 * mark: a clean exit (exit 0) clears the mark,
				 * any other end leaves it so the next start
				 * refuses until resumed.  Closing the fd
				 * releases the flock (the one-writer serialization
				 * is the VMM's own write lease, released when the
				 * guest dies).
				 */
				session_template_unlock(msessions[i].lock_fd,
				    WIFEXITED(status) && WEXITSTATUS(status) == 0);
				msessions[i].lock_fd = -1;
				monitor_session_release(&msessions[i]);
				(void)session_cleanup(msessions[i].name);
				msessions[i].active = 0;
				/*
				 * Its vmm-gfx goes with it, unjudged; its
				 * cgroup now, if vmm-gfx was reaped first.
				 */
				mon_gfx_kill(&msessions[i].gfx);
				monitor_gfx_cgroup_ends(&msessions[i]);
				break;
			}
		}
	}
	/*
	 * vmm-gfx's ends, at every pass: ALERT_GPU_LOST when one ended while
	 * its VM runs, and the VMM is still active MON_GFX_JUDGE_MS on.  A
	 * VMM reaped before that was ending: no alert.
	 */
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if ((code = mon_gfx_judge(&msessions[i].gfx,
		    msessions[i].active, (uint64_t)monitor_now_ms())) != 0) {
			warnx("gpu: %s: vmm-gfx ended; the VM runs on with no "
			    "GPU", msessions[i].name);
			mon_async_raise(&monitor_alerts, code,
			    monitor_slot_tag(&msessions[i]), msessions[i].name,
			    (uint64_t)monitor_now_ms());
		}
}

/* Kill all active sessions (compositor died), and the trunk for good. */
static void
kill_all_sessions(void)
{
	pid_t	pid;
	int	i;

	monitor_trunk_off = 1;
	if (monitor_trunk.pid != -1) {
		(void)session_kill(monitor_trunk.pid, 0, 5000, NULL);
		(void)net_trunk_reaped(&monitor_trunk, monitor_trunk.pid, 0,
		    (uint64_t)monitor_now_ms());
		monitor_out_close(&monitor_trunk_out);
		(void)session_cleanup(NET_TRUNK_NAME);
	}
	monitor_held_free_all();
	/* The gfx VM and its slots' vmm-gfx, for good. */
	monitor_gfxvm_stop();
	/* The screen VM and its vmm-gfx, for good. */
	monitor_screen_stop();
	/* The hand-off's child: killed, no hold after. */
	mon_scrub_stop(&monitor_scrub);
	/* A re-wrap: killed, reaped; the record stays as it was. */
	if (monitor_rewrap.pid != -1) {
		(void)session_kill(monitor_rewrap.pid, 0, 5000, NULL);
		(void)close(monitor_rewrap.ch);
		monitor_rewrap.ch = -1;
		monitor_rewrap.pid = -1;
	}
	/* A make's key child: killed, reaped; nothing written. */
	if (monitor_place.keys != -1) {
		(void)session_kill(monitor_place.keys, 0, 5000, NULL);
		monitor_place.keys = -1;
	}
	if (monitor_place.keys_ch != -1) {
		(void)close(monitor_place.keys_ch);
		monitor_place.keys_ch = -1;
	}
	/* A copy, its child and VM: killed, reaped here, the place unclean. */
	if (monitor_place.child != -1 || monitor_place.vmm != -1) {
		monitor_place_kill("the monitor ends");
		(void)session_kill(monitor_place.child, 0, 5000, NULL);
		(void)session_kill(monitor_place.vmm, 0, 5000, NULL);
		monitor_place.child = monitor_place.vmm = -1;
		monitor_out_close(&monitor_place_out);
		(void)session_cleanup(BACKUP_NAME);
	}
	monitor_place_point_close();
	/* A point: before the sessions, so each home closes resumed. */
	monitor_points_stop();

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		/* Each vmm-gfx with its VMM, reaped here: none is judged. */
		if (mon_gfx_busy(&msessions[i].gfx)) {
			pid = msessions[i].gfx.pid;
			mon_gfx_kill(&msessions[i].gfx);
			(void)session_kill(pid, 0, 5000, NULL);
			(void)mon_gfx_reaped(&msessions[i].gfx, pid, 0);
			(void)mon_gfx_judge(&msessions[i].gfx, 0, 0);
			monitor_out_close(&msessions[i].gfx_out);
		}
		if (msessions[i].active) {
			(void)session_kill(msessions[i].child_pid, 0, 5000,
			    NULL);
			/* The compositor died: a template update is interrupted,
			 * so it stays dirty (not a clean exit). */
			session_template_unlock(msessions[i].lock_fd, 0);
			msessions[i].lock_fd = -1;
			monitor_session_release(&msessions[i]);
			(void)session_cleanup(msessions[i].name);
			msessions[i].active = 0;
		}
		/* vmm-gfx's cgroup once both are reaped. */
		monitor_gfx_cgroup_ends(&msessions[i]);
	}
}

/* ------------------------------------------------------------------ */
/* Monitor request handlers                                           */
/* ------------------------------------------------------------------ */

/* Root-only directory for the dm-crypt mapper nodes (mode 0700). */
#define MONITOR_IMAGE_NODE_DIR	SEAT_SOCK_DIR "/img"

/* Make the mapper-node directory: root-only, created on first use. */
static int
monitor_node_dir(char *errbuf, size_t errlen)
{
	if (mkdir(SEAT_SOCK_DIR, 0700) != 0 && errno != EEXIST) {
		(void)snprintf(errbuf, errlen, "image node dir %s: %s",
		    SEAT_SOCK_DIR, strerror(errno));
		return (-1);
	}
	if (mkdir(MONITOR_IMAGE_NODE_DIR, 0700) != 0 && errno != EEXIST) {
		(void)snprintf(errbuf, errlen, "image node dir %s: %s",
		    MONITOR_IMAGE_NODE_DIR, strerror(errno));
		return (-1);
	}
	return (0);
}

/*
 * Open a session image for the monitor to map.  The path is the untrusted
 * compositor's word and the monitor opens it as root, so the resolution is
 * confined AND hardened: the image must live under SESSION_IMAGE_ROOT, and
 * openat2 resolves it RESOLVE_BENEATH that directory (cannot escape it) with
 * RESOLVE_NO_SYMLINKS (no symlink component anywhere -- no swap can point the
 * open at another inode).  Without the confinement, a compromised compositor
 * could name ANY root-owned file plus its own key and turn the VM-disk/dm-crypt
 * path into an arbitrary-file read primitive (the guest reads a known transform
 * of the file's bytes).  The result must also be a regular file owned by root.
 * The fd, not the path, is then handed to dmcrypt_open, so the very inode
 * validated here is the one mapped -- no TOCTOU window.
 *
 * Returns an owned fd, or -1 with errbuf filled.
 */
static int
monitor_open_image_fd(const char *image, char *errbuf, size_t errlen)
{
	struct stat	st;
	const char	*rel;
	size_t		 rootlen;
	int		 dirfd, fd;

	/*
	 * Must be under the image store.  Strip the "root/" prefix to a path
	 * relative to the store dirfd; RESOLVE_BENEATH then guarantees it cannot
	 * climb back out even if the prefix check were somehow fooled (it is not:
	 * helper_validate already barred '..', and RESOLVE_NO_SYMLINKS bars
	 * symlink escapes).
	 */
	rootlen = strlen(SESSION_IMAGE_ROOT);
	if (strncmp(image, SESSION_IMAGE_ROOT "/", rootlen + 1) != 0) {
		(void)snprintf(errbuf, errlen,
		    "image %s: outside the image store", image);
		return (-1);
	}
	rel = image + rootlen + 1;

	dirfd = open(SESSION_IMAGE_ROOT, O_DIRECTORY | O_PATH | O_CLOEXEC);
	if (dirfd < 0) {
		(void)snprintf(errbuf, errlen, "image store %s: %s",
		    SESSION_IMAGE_ROOT, strerror(errno));
		return (-1);
	}
	fd = blob_openat(dirfd, rel, image, O_RDWR, BLOB_ANY_SIZE, &st,
	    errbuf, errlen);
	(void)close(dirfd);
	if (fd < 0)
		return (-1);
	if (st.st_uid != 0) {
		(void)snprintf(errbuf, errlen, "image %s: not root-owned", image);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * 1 if path is the root of a mount, as the kernel says (statx's
 * STATX_ATTR_MOUNT_ROOT, Linux 5.8): not a device number against its
 * parent's, which a btrfs subvolume or a bind mount would fool, and not
 * through a symlink.
 */
static int
monitor_mounted(const char *path)
{
	struct statx	sx;

	return (statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, 0, &sx) == 0 &&
	    (sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0 &&
	    (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0);
}

/*
 * A disk line not opened, raised: a dead end (swmdata's) on
 * the sync channel, the first of the boot only (a later one is said, not
 * sent); a recoverable code on the async channel.  Before the loop, into
 * pairs made moments before and still empty: nothing waits for room.  A
 * dead end that cannot be sent means the compositor is gone, which the
 * helper wire's hang-up ends.
 */
static void
monitor_disk_alert(int sync_fd, uint32_t code)
{
	static int		sent;
	struct mon_sync_rec	r;
	char			id[ALERT_ID_LEN];

	if (!alert_dead(code)) {
		mon_async_raise(&monitor_alerts, code, ALERT_OBJ_NONE, NULL,
		    (uint64_t)monitor_now_ms());
		return;
	}
	alert_id(id, code, ALERT_OBJ_NONE);
	if (sent) {
		warnx("monitor: dead end %s: %s; one went already", id,
		    alert_words(code)->what);
		return;
	}
	memset(&r, 0, sizeof(r));
	r.op = MON_SYNC_DEADEND;
	r.gen = MON_SYNC_GEN_NONE;
	r.tag = code;
	if (net_rec_send(sync_fd, &r, sizeof(r), -1) != 0) {
		warn("monitor: dead end %s not sent", id);
		return;
	}
	sent = 1;
	warnx("monitor: dead end %s sent: %s", id, alert_words(code)->what);
}

/*
 * The world's mark (world_mark.h, doc/design-gfx-all-vm.md, "The trusted
 * path"), derived from the master now held, to the compositor, which draws
 * it on the lock: once, before the loop, into the pair made moments
 * before, as a dead end goes (monitor_disk_alert).  No master, no world
 * open: no mark, and the lock shows none.  One that cannot be sent means
 * the compositor is gone, which the helper wire's hang-up ends.
 */
static void
monitor_mark(int sync_fd)
{
	struct mon_sync_rec	r;
	struct world_mark	m;

	if (monitor_keys_mark(&m) != 0)
		return;
	memset(&r, 0, sizeof(r));
	r.op = MON_SYNC_MARK;
	r.gen = MON_SYNC_GEN_NONE;
	r.tag = world_mark_pack(&m);
	explicit_bzero(&m, sizeof(m));
	if (net_rec_send(sync_fd, &r, sizeof(r), -1) != 0)
		warn("monitor: the world's mark not sent");
	else
		warnx("monitor: the world's mark sent");
	explicit_bzero(&r, sizeof(r));
}

/*
 * Layer 1 (M7 D1): read dom0.fstab, and open and mount each crypt line -- the
 * swmdata FDE -- with the shared disk key from the boot handoff, before the
 * monitor serves a request (the session images live on it).  The key is
 * taken once and wiped here, so it is resident only for this call.  With no
 * key a crypt disk stays shut (fail closed) and image sessions then refuse.
 * The mappings live for the box's life.  The node names start with '.',
 * which no session name may (validate_name), so they cannot collide.
 * Every line not opened is raised (monitor_disk_alert).  Plain lines are
 * PID 1's, mounted before the fork, when there was no channel to say so;
 * one that is not a mount point now failed or was refused there, and is
 * raised here.
 */
#define MONITOR_DISKS_MAX	4
static struct dmcrypt	monitor_disks[MONITOR_DISKS_MAX];
static char		monitor_disk_mnt[MONITOR_DISKS_MAX][256];
static int		monitor_ndisks;
/* swmdata's partition, /dev/..., once open: the swap is on its disk. */
static char		monitor_swm_dev[300];

static void
monitor_disks_open(int sync_fd)
{
	struct dom0_fstab_ent	 e;
	FILE			*ff;
	uint8_t			 key[KEYS_DISK_KEY_LEN];
	char			 src[300], node[SESSION_PATH_MAX], err[128];
	char			 boot[DOM0_BOOT_PART_LEN];
	int			 have, n = 0, fd, rc, swm, booted;

	/*
	 * Take the key first: with no fstab, or no crypt line in it, it is
	 * wiped all the same.  Else the monitor would hold it for the box's
	 * life.
	 */
	have = monitor_keys_take_disk_key(key, sizeof(key)) == 0;
	if ((ff = fopen(DOM0_FSTAB_PATH, "r")) == NULL) {
		explicit_bzero(key, sizeof(key));
		return;
	}
	/* swmdata is on the boot disk, when the stub named it. */
	if ((booted = dom0_boot_part(boot, sizeof(boot)) == 0))
		warnx("monitor: the boot partition: %s", boot);
	else
		warnx("monitor: no boot partition named: swmdata may be on "
		    "any disk");
	while ((rc = dom0_fstab_next(ff, &e)) != 0) {
		if (rc < 0) {
			monitor_disk_alert(sync_fd, ALERT_DISK_LINE);
			continue;
		}
		swm = strcmp(e.mnt, SESSION_SWMDATA_ROOT) == 0;
		if (!e.crypt) {
			if (!monitor_mounted(e.mnt)) {
				warnx("monitor: %s is not mounted", e.mnt);
				monitor_disk_alert(sync_fd, swm ?
				    ALERT_SWMDATA_OPEN : ALERT_DISK_LINE);
			}
			continue;
		}
		if (!have) {
			warnx("monitor: no disk key: %s stays shut", e.mnt);
			monitor_disk_alert(sync_fd, swm ? ALERT_SWMDATA_KEY :
			    ALERT_DISK_LINE);
			continue;
		}
		if (n >= MONITOR_DISKS_MAX) {
			warnx("monitor: more than %d crypt disks: %s stays "
			    "shut", n, e.mnt);
			monitor_disk_alert(sync_fd, swm ? ALERT_SWMDATA_OPEN :
			    ALERT_DISK_LINE);
			continue;	/* each line after is raised too */
		}
		if ((rc = dom0_fstab_resolve(&e, booted ? boot : NULL, src,
		    sizeof(src))) != 0) {
			warnx("monitor: %s stays shut", e.mnt);
			monitor_disk_alert(sync_fd, !swm ? ALERT_DISK_LINE :
			    rc == -2 ? ALERT_SWMDATA_TWO : ALERT_SWMDATA_NONE);
			continue;
		}
		if (monitor_node_dir(err, sizeof(err)) != 0) {
			warnx("monitor: %s: %s stays shut", err, e.mnt);
			monitor_disk_alert(sync_fd, swm ? ALERT_SWMDATA_OPEN :
			    ALERT_DISK_LINE);
			continue;
		}
		(void)snprintf(node, sizeof(node), "%s/.disk%d",
		    MONITOR_IMAGE_NODE_DIR, n);
		if ((fd = open(src, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0) {
			warn("monitor: open %s", src);
			monitor_disk_alert(sync_fd, swm ? ALERT_SWMDATA_OPEN :
			    ALERT_DISK_LINE);
			continue;
		}
		/* dmcrypt_open owns fd (closes it on failure too). */
		if (dmcrypt_open(fd, key, sizeof(key),
		    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL,
		    &monitor_disks[n]) != 0) {
			warnx("monitor: cannot open %s (%s)", e.dev, src);
			monitor_disk_alert(sync_fd, swm ? ALERT_SWMDATA_KEY :
			    ALERT_DISK_LINE);
			continue;
		}
		if (dom0_fstab_mount_one(&e, monitor_disks[n].node) != 0) {
			(void)dmcrypt_close(&monitor_disks[n]);
			monitor_disk_alert(sync_fd, swm ? ALERT_SWMDATA_OPEN :
			    ALERT_DISK_LINE);
			continue;
		}
		(void)snprintf(monitor_disk_mnt[n], sizeof(monitor_disk_mnt[n]),
		    "%s", e.mnt);
		/* Its disk holds the swap (monitor_swap_open). */
		if (swm)
			(void)snprintf(monitor_swm_dev, sizeof(monitor_swm_dev),
			    "%s", src);
		monitor_ndisks = ++n;
	}
	explicit_bzero(key, sizeof(key));
	(void)fclose(ff);
	if (monitor_ndisks > 0) {
		monitor_store_time_init();
		monitor_store_stamp();
		(void)monitor_share_open();
		(void)monitor_kernels_open();
		(void)monitor_swap_open();
	}
}

/*
 * Open and map one encrypted image under the image store at node, into dc.
 * A short bounded retry: a just-torn-down mapping of the same image can
 * briefly still hold the one-writer flock (the loop's fput of the backing
 * file can be deferred past dmcrypt_close), so a fast "destroy world X;
 * recreate world X" would otherwise fail spuriously on flock.  A handful
 * of short waits covers that window; a genuinely bad image just fails
 * after them.  Returns 0, or -1 with errbuf filled and dc unused.
 */
static int
monitor_image_map(const char *path, const uint8_t *key, size_t keylen,
    const char *node, struct dmcrypt *dc, const char *what, char *errbuf,
    size_t errlen)
{
	struct timespec	ts = { 0, 40000000 };	/* 40 ms */
	int		ifd, tries;

	for (tries = 0; ; tries++) {
		ifd = monitor_open_image_fd(path, errbuf, errlen);
		if (ifd < 0)
			return (-1);	/* confinement/stat error: no retry */
		/* dmcrypt_open owns ifd (closes it on failure too). */
		if (dmcrypt_open(ifd, key, keylen, DMCRYPT_LUKS2_OFFSET_SECTORS,
		    node, NULL, dc) == 0)
			return (0);
		if (tries >= 4) {
			(void)snprintf(errbuf, errlen,
			    "%s: cannot open the dm-crypt mapping", what);
			return (-1);
		}
		(void)nanosleep(&ts, NULL);
	}
}

/*
 * One of the world's images up for the box's life: label's, in the store,
 * mapped under key at the node .<what> into dc, its xfs mounted at dir
 * with flags.  The caller wipes key.  0, or -1 said.
 */
static int
monitor_image_up(const char *label, const uint8_t *key, size_t keylen,
    const char *what, struct dmcrypt *dc, const char *dir,
    unsigned long flags)
{
	char	path[SESSION_PATH_MAX], node[SESSION_PATH_MAX], err[128];

	(void)snprintf(path, sizeof(path), "%s/%s", SESSION_IMAGE_ROOT, label);
	(void)snprintf(node, sizeof(node), "%s/.%s", MONITOR_IMAGE_NODE_DIR,
	    what);
	if (monitor_node_dir(err, sizeof(err)) != 0 ||
	    monitor_image_map(path, key, keylen, node, dc, what, err,
	    sizeof(err)) != 0) {
		warnx("monitor: %s", err);
		return (-1);
	}
	(void)mkdir(dir, 0755);
	if (mount(dc->node, dir, "xfs", flags, NULL) != 0) {
		warn("monitor: mount the %s at %s", what, dir);
		(void)dmcrypt_close(dc);
		return (-1);
	}
	warnx("monitor: %s on", what);
	return (0);
}

/* The world's share, up for the box's life (privsep.h). */
static struct dmcrypt	monitor_share;
static int		monitor_share_up;

int
monitor_share_open(void)
{
	uint8_t	key[KEYS_SHARE_KEY_LEN];
	char	label[SESSION_IMAGE_LABEL_MAX + 1];
	int	fd, rc;

	if ((fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (1);
	rc = monitor_keys_share(fd, key, sizeof(key), label, sizeof(label));
	(void)close(fd);
	if (rc < 0)
		warnx("monitor: the share's blob does not open");
	else if (rc == 0 && monitor_image_up(label, key, sizeof(key), "share",
	    &monitor_share, SESSION_SHARE_ROOT, MS_NOSUID | MS_NODEV) != 0)
		rc = -1;
	explicit_bzero(key, sizeof(key));	/* its last use */
	monitor_share_up = rc == 0;
	return (rc);
}

void
monitor_share_close(void)
{
	if (!monitor_share_up)
		return;
	if (umount2(SESSION_SHARE_ROOT, 0) != 0)
		warn("monitor: umount %s", SESSION_SHARE_ROOT);
	(void)dmcrypt_close(&monitor_share);
	monitor_share_up = 0;
	monitor_store_stamp();	/* its use moved the share's times */
}

/* The world's VM kernels, up for the box's life (privsep.h). */
static struct dmcrypt	monitor_kernels;
static char		monitor_kernels_dir[SESSION_PATH_MAX];

int
monitor_kernels_open(void)
{
	uint8_t	key[KEYS_DATA_KEY_LEN];
	char	label[KEYS_BLOB_NAME_LEN + 1], tree[SESSION_PATH_MAX];
	char	err[128];
	int	rc;

	if ((rc = monitor_keys_kernels(label, key, sizeof(key))) != 0)
		return (rc);
	if (session_launcher_tree(tree, sizeof(tree), NULL, err,
	    sizeof(err)) != 0) {
		warnx("monitor: the kernels: %s", err);
		rc = -1;
	} else if (snprintf(monitor_kernels_dir, sizeof(monitor_kernels_dir),
	    "%s/build", tree) >= (int)sizeof(monitor_kernels_dir)) {
		warnx("monitor: the kernels: %s/build: too long", tree);
		rc = -1;
	} else {
		rc = monitor_image_up(label, key, sizeof(key), "kernels",
		    &monitor_kernels, monitor_kernels_dir, MS_RDONLY |
		    MS_NOSUID | MS_NODEV | MS_NOEXEC);
	}
	explicit_bzero(key, sizeof(key));	/* its last use */
	if (rc != 0)
		monitor_kernels_dir[0] = '\0';
	return (rc);
}

void
monitor_kernels_close(void)
{
	if (monitor_kernels_dir[0] == '\0')
		return;
	if (umount2(monitor_kernels_dir, 0) != 0)
		warn("monitor: umount %s", monitor_kernels_dir);
	(void)dmcrypt_close(&monitor_kernels);
	monitor_kernels_dir[0] = '\0';
	monitor_store_stamp();	/* its use moved the store's times */
}

/* The world's swap, up for the box's life (privsep.h). */
static struct dmcrypt	monitor_swap;
static int		monitor_swap_up;

/*
 * The swap partition beside swmdata (swap_part_find: the GPT name the
 * install gave, on swmdata's disk) mapped plain under key at node.  Key
 * is the caller's to wipe.  0, or -1 said.
 */
static int
monitor_swap_map(const uint8_t *key, size_t keylen, const char *node)
{
	char		dev[300], err[128];
	struct stat	sb;
	int		fd;

	if (monitor_swm_dev[0] == '\0' || swap_part_find("/sys/class/block",
	    monitor_swm_dev, dev, sizeof(dev)) != 0) {
		warnx("monitor: no swap partition beside swmdata");
		return (-1);
	}
	if ((fd = open(dev, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0 ||
	    fstat(fd, &sb) != 0 || !S_ISBLK(sb.st_mode)) {
		warn("monitor: the swap partition %s", dev);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	if (monitor_node_dir(err, sizeof(err)) != 0) {
		warnx("monitor: %s", err);
		(void)close(fd);
		return (-1);
	}
	/* dmcrypt_open owns fd, on failure too. */
	if (dmcrypt_open(fd, key, keylen, 0, node, NULL, &monitor_swap) != 0) {
		warnx("monitor: the swap partition does not map");
		return (-1);
	}
	return (0);
}

/* The mapped swap's page 0, written anew each boot.  0, or -1 said. */
static int
monitor_swap_header(void)
{
	uint8_t		 uuid[SWAP_HDR_UUID_LEN], *page = NULL;
	uint64_t	 bytes = 0;
	long		 sc = sysconf(_SC_PAGESIZE);
	size_t		 ps = sc > 0 ? (size_t)sc : 0;
	int		 fd, rc = -1;

	if (ps == 0 || (page = malloc(ps)) == NULL ||
	    (fd = open(monitor_swap.node, O_RDWR | O_CLOEXEC)) < 0) {
		warn("monitor: the swap's mapping");
		free(page);
		return (-1);
	}
	if (ioctl(fd, BLKGETSIZE64, &bytes) == 0 &&
	    getentropy(uuid, sizeof(uuid)) == 0 &&
	    swap_hdr_make(page, ps, bytes, uuid) == 0 &&
	    pwrite(fd, page, ps, 0) == (ssize_t)ps && fsync(fd) == 0)
		rc = 0;
	else
		warn("monitor: the swap's header");
	(void)close(fd);
	free(page);
	return (rc);
}

int
monitor_swap_open(void)
{
	uint8_t		key[KEYS_SWAP_KEY_LEN];
	char		node[SESSION_PATH_MAX];
	int		fd, rc;

	if ((fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (1);
	rc = monitor_keys_swap(fd, key, sizeof(key));
	(void)close(fd);
	if (rc == 0) {
		(void)snprintf(node, sizeof(node), "%s/.swap",
		    MONITOR_IMAGE_NODE_DIR);
		rc = monitor_swap_map(key, sizeof(key), node);
	} else if (rc < 0)
		warnx("monitor: the swap's blob does not open");
	explicit_bzero(key, sizeof(key));	/* its last use */
	if (rc != 0)
		return (rc);
	if (monitor_swap_header() != 0)
		goto fail;
	if (swapon(monitor_swap.node, 0) != 0) {
		warn("monitor: swapon");
		goto fail;
	}
	monitor_swap_up = 1;
	warnx("monitor: swap on");
	return (0);
fail:
	(void)dmcrypt_close(&monitor_swap);
	return (-1);
}

void
monitor_swap_close(void)
{
	if (!monitor_swap_up)
		return;
	if (swapoff(monitor_swap.node) != 0)
		warn("monitor: swapoff");
	(void)dmcrypt_close(&monitor_swap);
	monitor_swap_up = 0;
}

/*
 * Stand up the layer-2 dm-crypt mapping for cfg->image and record it on the
 * monitor session (ms owns the handle for the session's life).  Fills
 * cfg->image_node with the mapper node path the launch path mounts (container)
 * or opens as the disk (VM).  The KEY never came over the wire: the monitor
 * derives it here from its own held world master, uses it, and wipes it.
 * Its label is the image's path in the store (monitor_keys_session_key =
 * keys_data_key(master, label)): two images of one world are keyed
 * apart (A and B name one root: one key), and an image named for its session
 * keeps the key it had when the label was the session name.  Then the
 * world's home image, when the session names one, under the home key the
 * handoff carried.  Returns 0, or -1 with errbuf filled and nothing left
 * mapped.
 */
static int
monitor_image_setup(struct monitor_session *ms, struct session_config *cfg,
    char *errbuf, size_t errlen)
{
	char		 node[SESSION_PATH_MAX];
	const char	*label;
	uint8_t		 key[KEYS_DATA_KEY_LEN];
	uint8_t		 hkey[KEYS_HOME_KEY_LEN];
	size_t		 rootlen = sizeof(SESSION_IMAGE_ROOT) - 1;
	int		 rv = -1;

	if (monitor_node_dir(errbuf, errlen) != 0)
		return (-1);
	if (snprintf(node, sizeof(node), "%s/%s", MONITOR_IMAGE_NODE_DIR,
	    cfg->name) >= (int)sizeof(node)) {
		(void)snprintf(errbuf, errlen, "image node path too long");
		return (-1);
	}
	/* session_config_validate held it to SESSION_IMAGE_ROOT "/" label. */
	label = cfg->image + rootlen + 1;

	/*
	 * Derive this image's layer-2 key from the monitor's held master --
	 * once, here, wiped on every exit below.  helper_validate already
	 * refused the image if the monitor holds no master, but check again:
	 * this is the last gate before a keyless dmcrypt_open.
	 */
	if (monitor_keys_session_key(label, key, sizeof(key)) != 0) {
		(void)snprintf(errbuf, errlen,
		    "image %s: cannot derive the key for label '%s'", cfg->name,
		    label);
		goto out;	/* key holds no secret on this path; uniform anyway */
	}
	if (monitor_image_map(cfg->image, key, sizeof(key), node, &ms->dc,
	    cfg->name, errbuf, errlen) != 0)
		goto out;
	ms->have_dc = 1;
	if (strlcpy(cfg->image_node, ms->dc.node, sizeof(cfg->image_node)) >=
	    sizeof(cfg->image_node)) {
		(void)snprintf(errbuf, errlen, "image node path too long");
		goto out;
	}

	if (cfg->home != NULL) {
		if (monitor_keys_home_key(hkey, sizeof(hkey)) != 0) {
			(void)snprintf(errbuf, errlen,
			    "home %s: the boot handoff carried no home key",
			    cfg->name);
			goto out;
		}
		if (snprintf(node, sizeof(node), "%s/%s.home",
		    MONITOR_IMAGE_NODE_DIR, cfg->name) >= (int)sizeof(node)) {
			(void)snprintf(errbuf, errlen, "home node path too long");
			goto out;
		}
		if (monitor_image_map(cfg->home, hkey, sizeof(hkey), node,
		    &ms->dc_home, "home", errbuf, errlen) != 0)
			goto out;
		ms->have_dc_home = 1;
		if (strlcpy(cfg->home_node, ms->dc_home.node,
		    sizeof(cfg->home_node)) >= sizeof(cfg->home_node)) {
			(void)snprintf(errbuf, errlen, "home node path too long");
			goto out;
		}
	}
	/*
	 * Which images: the session's name beside its images' names, what a
	 * proof checks.  A TEST build's boot_log leaves this line on swmdata,
	 * which every world reads; a release build keeps it in the kernel
	 * ring only.
	 */
	warnx("monitor: session %s: root image %s%s%s", cfg->name, label,
	    cfg->home != NULL ? ", home " : "", cfg->home != NULL ?
	    cfg->home + (strncmp(cfg->home, SESSION_IMAGE_ROOT "/",
	    rootlen + 1) == 0 ? rootlen + 1 : 0) : "");
	rv = 0;
out:
	if (rv != 0)
		monitor_session_release(ms);
	explicit_bzero(key, sizeof(key));	/* the derived world key */
	explicit_bzero(hkey, sizeof(hkey));	/* the world's home key */
	return (rv);
}

/*
 * Launch a session: a CREATE's, or the trunk the monitor starts itself.
 * SIGCHLD is blocked across session_launch(), which double-forks and
 * waitpids its intermediate child: our handler must not reap it first.
 * A VM gets the monitor's real stdout for its guest console for the
 * launch -- the trunk only where that is no socket, and the monitor's
 * stderr likewise, as its VMM refuses a socket in stdio (vmm/main.c);
 * /dev/null otherwise.
 */
static pid_t
monitor_launch(struct session_config *cfg)
{
	sigset_t	mask, omask;
	pid_t		pid;
	int		trunk, err2 = -1, nullfd, lp[2] = { -1, -1 };
	int		*keep;

	/* A trunk's stdio is no socket: the net VM's (-T), the gfx VM's (-W). */
	trunk = cfg->net == SESSION_NET_TRUNK ||
	    (cfg->gfxvm && cfg->kind == SESSION_KIND_VM);
	/*
	 * Its standard error a pipe of the monitor's (mon_log.h).  With no
	 * pipe it keeps the monitor's, said.
	 */
	keep = cfg->kind == SESSION_KIND_GFX ? &monitor_out_gfx :
	    &monitor_out_main;
	if (*keep >= 0)
		(void)close(*keep);
	*keep = -1;
	if (pipe2(lp, O_CLOEXEC) != 0 ||
	    fcntl(lp[0], F_SETFL, O_NONBLOCK) != 0) {
		warn("session %s: its output pipe; its lines unbudgeted",
		    cfg->name);
		if (lp[0] >= 0)
			(void)close(lp[0]);
		if (lp[1] >= 0)
			(void)close(lp[1]);
		lp[0] = lp[1] = -1;
	}
	cfg->log_fd = lp[1] > 0 ? lp[1] : 0;
	sigemptyset(&mask);
	sigaddset(&mask, SIGCHLD);
	(void)sigprocmask(SIG_BLOCK, &mask, &omask);
	if (cfg->kind == SESSION_KIND_VM && !(trunk && monitor_stdout_sock))
		monitor_stdout_expose();
	if (trunk && monitor_stderr_sock &&
	    (nullfd = open("/dev/null", O_WRONLY | O_CLOEXEC)) >= 0) {
		/* No saved copy, no swap: the monitor keeps its log. */
		if ((err2 = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3)) >= 0)
			(void)dup2(nullfd, STDERR_FILENO);
		(void)close(nullfd);
	}
	pid = session_launch(cfg);
	if (err2 >= 0) {
		(void)dup2(err2, STDERR_FILENO);
		(void)close(err2);
	}
	if (cfg->kind == SESSION_KIND_VM)
		monitor_stdout_null();
	(void)sigprocmask(SIG_SETMASK, &omask, NULL);
	/* The child has the write end, or nobody does. */
	if (lp[1] >= 0)
		(void)close(lp[1]);
	cfg->log_fd = 0;
	if (pid >= 0)
		*keep = lp[0];
	else if (lp[0] >= 0)
		(void)close(lp[0]);
	return (pid);
}

/* The hand-off's parts (mon_scrub.h): its alert, the GPU its object. */
static void
monitor_scrub_alert(uint32_t code, size_t g)
{
	mon_async_raise(&monitor_alerts, code,
	    alert_gpu_obj(gpu_box.fn[gpu_box.g[g].fi].addr, g), NULL,
	    (uint64_t)monitor_now_ms());
}

static void
monitor_scrub_say(const char *line)
{
	warnx("%s", line);
}

static int
monitor_scrub_rom(const struct gpu_rom_id *id, struct gpu_rom_rec *rec,
    struct gpu_rom_note *note, int *has_note)
{
	return (monitor_keys_gpu(monitor_gpu_dir, id, rec, note, has_note));
}

/*
 * /swmdata/gpu, the monitor's, 0700, made as the clock's floor's place
 * is: on a mounted swmdata only (PID 1), never through a link.  None: no
 * record is read, and every held GPU stays "no recorded ROM".
 */
static void
monitor_gpu_dir_open(void)
{
	struct stat	st;

	if (monitor_time_dir < 0)
		return;
	if (mkdirat(monitor_time_dir, "gpu", 0700) != 0 && errno != EEXIST) {
		warn("gpu: %s/gpu", SESSION_SWMDATA_ROOT);
		return;
	}
	if ((monitor_gpu_dir = openat(monitor_time_dir, "gpu", O_RDONLY |
	    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("gpu: %s/gpu", SESSION_SWMDATA_ROOT);
		return;
	}
	if (fstat(monitor_gpu_dir, &st) != 0 || st.st_uid != 0 ||
	    (st.st_mode & 077) != 0) {
		warnx("gpu: %s/gpu is not root's alone: no record read",
		    SESSION_SWMDATA_ROOT);
		(void)close(monitor_gpu_dir);
		monitor_gpu_dir = -1;
	}
}

/*
 * A sealed file of /swmdata/gpu, as the clock's floor is written: a new
 * file beside it, written and fsync'd, renamed over it, the directory
 * fsync'd.  0, or -1.
 */
static int
monitor_gpu_put(int dir, const char *name, const uint8_t *blob, size_t n)
{
	char	tmp[KEYS_BLOB_NAME_LEN + 8];
	int	fd, ok;

	if (snprintf(tmp, sizeof(tmp), "%s.new", name) >= (int)sizeof(tmp))
		return (-1);
	(void)unlinkat(dir, tmp, 0);
	if ((fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) == -1)
		return (-1);
	ok = write(fd, blob, n) == (ssize_t)n && fsync(fd) == 0;
	(void)close(fd);
	if (!ok || renameat(dir, tmp, dir, name) != 0) {
		(void)unlinkat(dir, tmp, 0);
		return (-1);
	}
	return (fsync(dir) == 0 ? 0 : -1);
}

/*
 * A GPU's note (doc/design-gpu-handoff.md, "The note"): sealed here, then
 * written by a child of the monitor's, which closes every descriptor but
 * the directory's first (monitor_gpu_put).  The give never waits for it;
 * its child's reap is the loop's.  No world, no directory: none written.
 */
static void
monitor_gpu_note(const struct gpu_rom_note *note)
{
	uint8_t	 blob[KEYS_BLOB_OVERHEAD + GPU_ROM_NOTE_LEN];
	char	 name[KEYS_BLOB_NAME_LEN + 1];
	size_t	 n;
	pid_t	 pid;

	if (monitor_gpu_dir < 0 || (n = monitor_keys_gpu_note(note, name,
	    blob, sizeof(blob))) == 0) {
		warnx("gpu: %s: no note written: no world", note->id.addr);
		return;
	}
	if ((pid = fork()) == -1) {
		warn("gpu: %s: no note written", note->id.addr);
		explicit_bzero(blob, sizeof(blob));
		return;
	}
	if (pid == 0) {
		if (dup2(monitor_gpu_dir, 3) != 3)
			_exit(1);
		closefrom(4);
		_exit(monitor_gpu_put(3, name, blob, n) == 0 ? 0 : 1);
	}
	explicit_bzero(blob, sizeof(blob));
	warnx("gpu: %s: its note: %s%s", note->id.addr, note->session,
	    note->changed ? ", the ROM changed after it" : "");
}

/*
 * F9's approval: the record sealed and written here, the user's answer
 * waiting on it (a file of a few hundred bytes).  0, or -1.
 */
static int
monitor_gpu_record(const struct gpu_rom_rec *rec)
{
	uint8_t	blob[KEYS_BLOB_OVERHEAD + GPU_ROM_REC_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	size_t	n;
	int	rc;

	if (monitor_gpu_dir < 0 || (n = monitor_keys_gpu_rec(rec, name, blob,
	    sizeof(blob))) == 0)
		return (-1);
	rc = monitor_gpu_put(monitor_gpu_dir, name, blob, n);
	explicit_bzero(blob, sizeof(blob));
	warnx("gpu: %s: %s: its ROM (%s, %llu bytes, %llu watched, "
	    "%02x%02x%02x%02x%02x%02x%02x%02x)", rec->id.addr, rc == 0 ?
	    "approved in F9, recorded" : "the approval's record not written",
	    gpu_rom_src_words(rec->src), (unsigned long long)rec->len,
	    (unsigned long long)rec->watched, rec->sha[0], rec->sha[1],
	    rec->sha[2], rec->sha[3], rec->sha[4], rec->sha[5], rec->sha[6],
	    rec->sha[7]);
	return (rc);
}

/* A GPU's note removed: its guest's use was checked. */
static void
monitor_gpu_note_drop(const struct gpu_rom_id *id)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (monitor_gpu_dir < 0 || monitor_keys_gpu_note_name(id, name) != 0)
		return;
	if (unlinkat(monitor_gpu_dir, name, 0) != 0 && errno != ENOENT)
		warn("gpu: %s: its note stays", id->addr);
	else
		warnx("gpu: %s: its note removed: its last guest's use "
		    "checked", id->addr);
}

static const struct mon_scrub_ops	monitor_scrub_ops = {
	.alert = monitor_scrub_alert,
	.say = monitor_scrub_say,
	.rom_read = monitor_scrub_rom,
	.note = monitor_gpu_note,
	.note_drop = monitor_gpu_note_drop,
	.record = monitor_gpu_record,
};

/*
 * GPU_APPROVE (F9): the held GPU named approved, its ROM as its last
 * probe read it recorded (mon_scrub_approve).  The reply's status is the
 * answer.
 */
static int
handle_gpu_approve(int ctl_fd)
{
	struct helper_gpu_approve	body;
	struct helper_resp		resp;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		warnx("monitor: failed to read GPU_APPROVE body");
		return (-1);	/* stream dead */
	}
	body.addr[sizeof(body.addr) - 1] = '\0';
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = -1;
	resp.status = gpu_addr_ok(body.addr) ? mon_scrub_approve(
	    &monitor_scrub, &gpu_box, body.addr, (uint64_t)time(NULL)) :
	    HELPER_APPROVE_NONE;
	if (resp.status != HELPER_APPROVE_OK)
		warnx("gpu: %s: %s", body.addr,
		    gpu_approve_words((uint32_t)resp.status));
	return (send_resp(ctl_fd, &resp, -1, -1) != 0 ? -1 : 0);
}

/* A VM's functions on -F: the launch reads them, after the give. */
static char	monitor_vm_fns[MON_SCRUB_FNS * MON_SCRUB_ADDR];

/*
 * Why no GPU is ready for vm, in one line: the first GPU of the cycle's,
 * in use by another or not ready, and its state.  No alert: no check
 * failed.  A box whose GPUs never go round the cycle says nothing.
 */
static void
monitor_vm_no_gpu(const char *vm)
{
	const struct gpu_one	*o;
	char			 w[160];
	size_t			 g;

	for (g = 0; g < gpu_box.ng; g++) {
		if (!mon_scrub_cycles(&gpu_box, g))
			continue;
		o = &gpu_box.g[g];
		if (o->hand == GPU_HAND_HELD)
			continue;
		gpu_hand_line(o, w, sizeof(w));
		warnx("gpu: %s: %s %s%s%s", vm, gpu_box.fn[o->fi].addr,
		    o->hand == GPU_HAND_IN_USE ? "" : "not ready (", w,
		    o->hand == GPU_HAND_IN_USE ? "" : ")");
		return;
	}
}

/*
 * The whole GPU for a guest VM (doc/design-gpu-handoff.md, "A VM's
 * start"): the GPU gpu_name names; its gate and topology read again,
 * expecting vfio-pci; the tree with its probe's proofs; then given, its
 * container, group and functions into cfg and its index into *given.  A
 * gate that fails holds the GPU for the boot; a tree that falls leaves
 * it ready; each says its line and raises its alert, the GPU its object
 * and the VM's name.  The VM falls to the next path.
 */
static void
monitor_vm_whole(struct session_config *cfg, struct gpu_pick *pick,
    int *given)
{
	struct gpu_vm	 vm;
	struct gpu_one	*o;
	const char	*addr;
	char		 line[GPU_VMM_LINE_MAX + GPU_TOPO_LINE];
	uint32_t	 code = 0;
	int		 g, c, gr, n;

	*given = -1;
	pick->path = GPU_NONE;
	if ((g = gpu_name(&gpu_box, GPU_ROLE_GUEST)) < 0) {
		monitor_vm_no_gpu(cfg->name);
		return;
	}
	o = &gpu_box.g[g];
	addr = gpu_box.fn[o->fi].addr;
	gpu_gate("/sys", &gpu_box, (size_t)g, GPU_EXPECT_VFIO);
	if (o->fails != 0) {
		(void)snprintf(line, sizeof(line), "gpu: %s: %s: the gate at "
		    "its start: %u: %s%s%s; held for the boot", cfg->name,
		    addr, o->first, gpu_check_words(o->first, o->why7),
		    o->why7 == GPU_WHY7_TOPOLOGY ? ", " : "",
		    o->why7 == GPU_WHY7_TOPOLOGY ? o->topo : "");
		code = ALERT_GPU_CHECK(o->first);
		mon_scrub_end(&gpu_box, (size_t)g, o->why7 ==
		    GPU_WHY7_TOPOLOGY ? GPU_HELD_TOPOLOGY : GPU_HELD_GATE,
		    o->first, 0);
		goto said;
	}
	vm.gpu = addr;
	vm.nctx = 0;
	vm.gfxvm = 0;
	gpu_tree(&gpu_box, &vm, &o->hand_at, pick);
	if (pick->path != GPU_VFIO) {
		n = pick->fell & 0x0f;
		if (pick->fell & GPU_FELL_UNPROVEN)
			(void)snprintf(line, sizeof(line), "gpu: %s: %s not "
			    "given: %u: %s, not proven", cfg->name, addr, n,
			    gpu_check_words((uint8_t)n, o->why7));
		else
			(void)snprintf(line, sizeof(line), "gpu: %s: %s not "
			    "given: %#x", cfg->name, addr, pick->fell);
		code = n >= 1 && n <= 8 ? ALERT_GPU_CHECK(n) :
		    ALERT_GPU_NOT_GIVEN;
		pick->path = GPU_NONE;
		goto said;
	}
	if (mon_scrub_give(&monitor_scrub, &gpu_box, (size_t)g, cfg->name,
	    (uint64_t)time(NULL), &c, &gr, monitor_vm_fns,
	    sizeof(monitor_vm_fns)) != 0) {
		warnx("gpu: %s: %s not given: not ready", cfg->name, addr);
		pick->path = GPU_NONE;
		return;
	}
	cfg->vfio_container = c;
	cfg->vfio_group = gr;
	cfg->vfio_fns = monitor_vm_fns;
	*given = g;
	return;
said:
	warnx("%s", line);
	mon_async_raise(&monitor_alerts, code, alert_gpu_obj(addr, (size_t)g),
	    cfg->name, (uint64_t)monitor_now_ms());
}

/*
 * A VM's end, its VMM's raw wait status, or -1 for a launch that never
 * ran: its whole GPU, if it had one, goes to the hold (the end's table,
 * mon_scrub_end_why); every end goes through it.
 */
static void
monitor_vm_gpu_end(struct monitor_session *ms, int status)
{
	uint32_t	alert = 0;
	int		why = GPU_HELD_NONE, check = 0;

	size_t		g;

	if (ms->gpu <= 0)
		return;
	g = (size_t)ms->gpu - 1;
	if (status != -1)
		why = mon_scrub_end_why(status, &check, &alert);
	mon_scrub_end(&gpu_box, g, why, check, alert);
	warnx("gpu: %s: %s back: the hold next%s", ms->name,
	    gpu_box.fn[gpu_box.g[g].fi].addr,
	    why != GPU_HELD_NONE ? ", then held for the boot" : "");
	ms->gpu = 0;
	ms->gpu_destroy = ms->gpu_sig = 0;
	ms->gpu_term_at = ms->gpu_kill_at = 0;
}

/*
 * A destroy's signals to VMs with a GPU, each at its time, from the loop:
 * never a wait.  The reap ends them.
 */
static void
monitor_vm_gpu_kills(void)
{
	struct monitor_session	*ms;
	uint64_t		 now = (uint64_t)monitor_now_ms();
	int			 i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		ms = &msessions[i];
		if (!ms->active || !ms->gpu_destroy)
			continue;
		if (ms->gpu_term_at != 0 && now >= ms->gpu_term_at) {
			ms->gpu_term_at = 0;
			ms->gpu_sig = SIGTERM;
			(void)kill(ms->child_pid, SIGTERM);
		}
		if (ms->gpu_kill_at != 0 && now >= ms->gpu_kill_at) {
			ms->gpu_kill_at = 0;
			ms->gpu_sig = SIGKILL;
			(void)kill(ms->child_pid, SIGKILL);
		}
	}
}

/*
 * A VM's GPU device: the tree asked for its path and the path its VMM is
 * given (-G), into cfg.  A held GPU goes only to a VM whose session_gpu
 * asks for it (SESSION_GPU_GRAPHICS), never to the next VM to start.  Its
 * image has native-context Mesa when the tree's signed index says so
 * and the monitor holds the overlay to it (session_nctx_open): only a VM
 * on the tree's guest-std, never one on a kernel of its own; else, with
 * a line in F3, the tree picks Venus or none.  The overlay goes with the
 * VM only on native context, and is closed on any other path.  A VM
 * with a whole GPU (vfio_group) takes the GSP firmware instead
 * (session_gpufw_open), never the overlay.  A path not given: its line
 * into line, and its alert (gpu_vmm_path), said and raised once the VM
 * has started; else 0.  The gfx VM's pick (doc/design-gfx-vm.md, decision
 * 7), while a slot of it is free: its slot into *gfxvm, and the next path
 * down into *fallback, for an ADD that fails; else *gfxvm 0.  The whole
 * GPU first (monitor_vm_whole): given, its index into *given, else -1.
 */
static uint32_t
monitor_vm_gpu(struct session_config *cfg, char *line, size_t len,
    int *gfxvm, const char **fallback, int *given)
{
	struct gpu_vm	vm;
	struct gpu_pick	pick;
	char		root[SESSION_PATH_MAX], why[256];
	char		fline[GPU_VMM_LINE_MAX];
	uint32_t	code;
	int		shared;

	vm.gpu = NULL;
	vm.nctx = 0;
	vm.gfxvm = mon_gfxvm_free(&monitor_gfxvm) != 0;
	*gfxvm = 0;
	*fallback = "none";
	why[0] = '\0';
	*given = -1;
	if (cfg->gpu_use == SESSION_GPU_GRAPHICS)
		monitor_vm_whole(cfg, &pick, given);
	if (cfg->kernel_path == NULL) {
		if (session_launcher_tree(root, sizeof(root), NULL, line,
		    len) != 0)
			(void)snprintf(why, sizeof(why), "%s: %s",
			    cfg->vfio_group > 0 ? "gpu: no firmware" :
			    "mesa: no native context", line);
		else if (cfg->vfio_group > 0)
			(void)session_gpufw_open(root, cfg, why, sizeof(why));
		else
			vm.nctx = session_nctx_open(root, cfg, why,
			    sizeof(why));
	}
	if (why[0] != '\0')
		warnx("session %s: %s", cfg->name, why);
	if (*given < 0)
		gpu_tree(device_gpu_box(), &vm, NULL, &pick);
	/*
	 * The shared paths only with the gate and no trip
	 * (doc/design-gpu-blame.md, "Turning the shared paths on"): the
	 * gate read again at each VM start on a shared path while it holds.
	 */
	if (monitor_hang_gate_ok &&
	    !monitor_hang_trip.tripped &&
	    (pick.path == GPU_NCTX || pick.path == GPU_GFXVM))
		monitor_hang_gate();
	shared = gpu_shared(monitor_hang_gate_ok, monitor_hang_trip.tripped);
	code = gpu_vmm_path(&pick, cfg->name, shared, &cfg->vm_gpu, line,
	    len);
	if (code == 0 && pick.path == GPU_GFXVM &&
	    (*gfxvm = mon_gfxvm_free(&monitor_gfxvm)) != 0) {
		vm.gfxvm = 0;
		gpu_tree(device_gpu_box(), &vm, NULL, &pick);
		pick.fell = 0;
		(void)gpu_vmm_path(&pick, cfg->name, shared, fallback, fline,
		    sizeof(fline));
	}
	if (code == ALERT_GPU_SHARED_OFF) {
		if (monitor_hang_trip.tripped)
			(void)snprintf(line, len, "gpu: %s: shared paths off "
			    "until reboot: GPU hangs no VM was named for; no "
			    "GPU given", cfg->name);
		else
			(void)snprintf(line, len, "gpu: %s: shared paths off: "
			    "%s; no GPU given", cfg->name,
			    monitor_hang_book.why);
	}
	code = gpu_shared_alert(monitor_hang_trip.tripped, code);
	if (vm.nctx && strcmp(cfg->vm_gpu, "nctx") != 0) {
		(void)close(cfg->initrd_fd);
		cfg->initrd_fd = 0;
		cfg->initrd_hash[0] = '\0';
	}
	return (code);
}

/*
 * Where a vmm-gfx runs from, a VM's (mon_gfx_launch) or a gfx VM slot's,
 * found at each start: the binary of the monitor's own tree, and the
 * display GPU's render node, read from sysfs and held to be DRM's
 * character device of that minor.
 */
static void
monitor_gfx_node(struct mon_gfx_gpu *gpu, char *node, size_t len)
{
	const struct gpu_box	*box = device_gpu_box();
	struct stat		 st;

	gpu->daemon = NULL;
	gpu->node = node;
	gpu->minor = -1;
	gpu->sys = "/sys";
	node[0] = '\0';
	monitor_gfx_find();
	if (monitor_gfx_bin[0] != '\0')
		gpu->daemon = monitor_gfx_bin;
	if (box->disp < 0 || (gpu->minor = sys_render_minor("/sys",
	    box->fn[box->disp].addr)) < 0)
		return;
	if (snprintf(node, len, "/dev/dri/renderD%d", gpu->minor) >=
	    (int)len || stat(node, &st) != 0 || !S_ISCHR(st.st_mode) ||
	    st.st_rdev != makedev(SYS_DRM_MAJOR, (unsigned)gpu->minor))
		gpu->minor = -1;
}

/* A VM's, on a 3D path only: for another, nothing is looked for. */
static void
monitor_gfx_gpu(const struct session_config *cfg, struct mon_gfx_gpu *gpu,
    char *node, size_t len)
{
	if (cfg->kind == SESSION_KIND_VM && mon_gfx_path(cfg->vm_gpu)) {
		monitor_gfx_node(gpu, node, len);
		return;
	}
	gpu->daemon = NULL;
	gpu->node = node;
	gpu->minor = -1;
	gpu->sys = "/sys";
	node[0] = '\0';
}

/*
 * A client of the gfx VM (doc/design-gfx-vm.md, "A client's start"), in
 * slot, the one free at its pick: its port's pair (mon_gfxvm_port), its
 * end pipe and its frame channel's pair (end 0 the compositor's, taking
 * descriptors; end 1 the gfx VM's VMM's, taking none); ADD with the
 * port's end 0 and the frame channel's end 1 on -W; then the client's
 * VMM, -G venus, the port's end 1 as -R and the pipe's write end as -E.
 * The monitor keeps the pipe's read end, and the compositor's end only
 * until the CREATE answer carries it (doc/design-gfx-vm.md, "Frames to
 * dom0").  A frame channel that cannot be made: frames copied, a line.
 * A port, pipe or ADD that fails: the next path down (fallback), as for
 * a VM not a client, with ALERT_GPU_NOT_GIVEN.  The VMM's pid, or -1.
 */
static pid_t
monitor_gfxvm_client(struct monitor_session *ms, struct session_config *cfg,
    int slot, const char *fallback, const struct mon_gfx_gpu *gpu,
    uint32_t *alert)
{
	const char	*why = NULL;
	pid_t		 pid;
	uint64_t	 max;
	uint32_t	 lost;
	int		 sv[2] = { -1, -1 }, ep[2] = { -1, -1 }, err = 0;
	int		 fp[2] = { -1, -1 }, idx = (int)(ms - msessions);

	*alert = 0;
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fp) != 0)
		warnx("gpu: %s: the gfx VM: its frame channel: %s; its frames "
		    "copied", ms->name, strerror(errno));
	if (mon_gfxvm_port(sv) != 0)
		why = "its port";
	else if (pipe2(ep, O_CLOEXEC) != 0)
		why = "its end pipe";
	else if (mon_gfxvm_slot_mem(cfg->vm_ram, &max) != 0 ||
	    mon_gfxvm_slot_max(slot, max) != 0)
		why = "its slot's memory.max";
	else if (mon_gfxvm_add(&monitor_gfxvm, slot, idx, sv[0], fp[1],
	    cfg->vm_ram, (uint32_t)cfg->cg_cpu_max) != 0)
		why = "its ADD";
	err = errno;
	/* The gfx VM's VMM has the port's and the channel's ends, or nobody. */
	if (sv[0] >= 0)
		(void)close(sv[0]);
	if (fp[1] >= 0)
		(void)close(fp[1]);
	if (why != NULL) {
		warnx("gpu: %s: the gfx VM's slot %d: %s: %s; %s instead",
		    ms->name, slot, why, strerror(err), fallback);
		/* The slot back to the share of no client. */
		if (mon_gfxvm_slot_max(slot, GFXVM_SLOT_IDLE) != 0)
			warnx("gfx VM: slot %d's memory.max not written back",
			    slot);
		/*
		 * An ADD the VMM's end refused for good (it hung up): no
		 * client gets in again, so the gfx VM ends and restarts.
		 */
		if (strcmp(why, "its ADD") == 0 && err != EAGAIN &&
		    err != ENOBUFS && err != EINVAL)
			monitor_gfxvm_end("failed an ADD");
		if (sv[1] >= 0)
			(void)close(sv[1]);
		if (ep[0] >= 0)
			(void)close(ep[0]);
		if (ep[1] >= 0)
			(void)close(ep[1]);
		if (fp[0] >= 0)
			(void)close(fp[0]);
		cfg->vm_gpu = fallback;
		pid = mon_gfx_launch(&ms->gfx, cfg, idx, gpu, monitor_launch,
		    &lost);
		*alert = lost != 0 ? lost : ALERT_GPU_NOT_GIVEN;
		return (pid);
	}
	warnx("gpu: %s: the gfx VM's slot %d", ms->name, slot);
	cfg->gfx_fd = sv[1];
	cfg->gfx_end = ep[1];
	pid = monitor_launch(cfg);
	/* The VMM has its end and the pipe's write end, or nobody does. */
	(void)close(sv[1]);
	(void)close(ep[1]);
	cfg->gfx_fd = cfg->gfx_end = 0;
	if (pid < 0) {
		(void)close(ep[0]);
		if (fp[0] >= 0)
			(void)close(fp[0]);
	} else
		mon_gfx_client(&ms->gfx, ep[0]);
	/* The compositor's end, for the CREATE answer, which closes it. */
	cfg->gfx_frame = pid >= 0 && fp[0] >= 0 ? fp[0] : 0;
	return (pid);
}

/*
 * Handle CREATE request.
 * Returns 0 on success or recoverable error (stream is synced).
 * Returns -1 on protocol error (stream is desynced, monitor must exit).
 *
 * Protocol errors happen when the header is corrupt or the string
 * table cannot be read — the stream has unknown bytes pending and
 * no way to resynchronize.  Following OpenSSH's model, any framing
 * violation is fatal.
 */
static int
handle_create(int ctl_fd)
{
	struct helper_req	 hdr;
	struct session_config	 cfg;
	struct monitor_session	*ms = NULL;
	uint8_t			*strtab;
	char			 errbuf[256];
	char			 name_copy[SESSION_NAME_MAX];
	char			 gpuline[GPU_VMM_LINE_MAX] = "";
	char			 gfxnode[SESSION_PATH_MAX];
	struct mon_gfx_gpu	 gfxgpu;
	pid_t			 child_pid;
	int			 i, lock_fd = -1, ct, st;
	uint32_t		 gpucode = 0, gfxcode = 0;
	const char		*gfxvm_down = "none";
	int			 gfxvm_slot = 0, given = -1;

	/* Read request header. */
	strtab = NULL;
	if (readn(ctl_fd, &hdr, sizeof(hdr)) != 0) {
		warnx("monitor: failed to read CREATE header");
		return (-1);	/* stream dead */
	}

	/*
	 * Validate header before reading string table.  If any of
	 * these fail, the string table bytes remain in the socket
	 * buffer and the stream is desynced — fatal.
	 */
	if (hdr.magic != HELPER_MAGIC_REQ) {
		warnx("monitor: bad CREATE request magic: 0x%08x",
		    hdr.magic);
		return (-1);
	}
	if (hdr.version != HELPER_VERSION) {
		warnx("monitor: bad CREATE version: %u", hdr.version);
		return (-1);
	}
	if (hdr.str_total > HELPER_STR_MAX) {
		warnx("monitor: CREATE string table too large: %u",
		    hdr.str_total);
		return (-1);
	}

	/* Read string table — after this, the full message is consumed. */
	if (hdr.str_total > 0) {
		strtab = malloc(hdr.str_total);
		if (strtab == NULL) {
			send_error(ctl_fd, "malloc failed");
			return (-1);	/* can't drain, fatal */
		}
		if (readn(ctl_fd, strtab, hdr.str_total) != 0) {
			warnx("monitor: failed to read string table");
			free(strtab);
			return (-1);	/* stream dead */
		}
	}

	/*
	 * From here on, the full message has been consumed.
	 * Errors are application-level — stream stays synced.
	 */

	/*
	 * Deserialize.  From here every application-level failure unwinds
	 * through the ladder at the end of the function: out_free releases
	 * the argv array and the string table, out_files also closes a VM's
	 * files, out_share also closes the share -- each rung falling into
	 * the next, in the reverse of the order they were acquired.
	 * helper_req_deserialize memset the config, so cfg.argv is NULL or a
	 * valid array on every path from here, and out_free frees it safely.
	 */
	{
		int	drv;

		drv = helper_req_deserialize(&hdr, strtab, hdr.str_total,
		    &cfg, errbuf, sizeof(errbuf));
		if (drv != 0) {
			send_error(ctl_fd, errbuf);
			goto out_free;
		}
	}

	/*
	 * Identity is the monitor's to set, never the compositor's.  An
	 * unprivileged compositor that chose the uid could escalate to
	 * any user.  A container runs as its own session_uid: its own
	 * identity, owning its own files.  session_run_uid decides;
	 * session_uid_ok validates the number below, before any fork.
	 */
	if (session_runs_as_own_uid(cfg.kind, cfg.session_uid)) {
		cfg.run_uid = cfg.session_uid;
		cfg.run_gid = cfg.session_uid;
	} else {
		cfg.run_uid = monitor_compositor_uid;
		cfg.run_gid = monitor_compositor_gid;
	}

	/*
	 * Force seccomp on, same shape as the uid force: the filter
	 * is policy the monitor enforces, not a favor the compositor
	 * asks for.  A compromised compositor sending seccomp=none
	 * must not strip the last line of defense off its sessions.
	 */
	cfg.seccomp = SESSION_SECCOMP_BASIC;

	/*
	 * A rescue world (privsep.h): its one session, a container, is root
	 * with its power, and it runs alone -- any other session is refused.
	 * PID 1 read the name from the sealed config before the fork; the
	 * compositor cannot ask for this, only be refused.  After the forces
	 * above: this is the one session they do not bind.  Any session only
	 * as that config pins it (privsep_pins), never on another's image.
	 */
	if (session_rescue_ok(&cfg, privsep_rescue, errbuf,
	    sizeof(errbuf)) != 0 || session_pin_ok(&cfg, &privsep_pins,
	    errbuf, sizeof(errbuf)) != 0 || session_share_peers(&cfg,
	    &privsep_pins, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_free;
	}
	/* Validate (monitor is root — paranoid about all input). */
	if (helper_validate(&cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_free;
	}
	if (session_config_validate(&cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_free;
	}

	/*
	 * Reject duplicate session names: a slot holds its name until its
	 * vmm-gfx, whose cgroup is under it, is reaped too.
	 */
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (mon_gfx_holds(&msessions[i].gfx, msessions[i].active) &&
		    cfg.name != NULL &&
		    strcmp(msessions[i].name, cfg.name) == 0) {
			send_error(ctl_fd, msessions[i].active ?
			    "duplicate session name" :
			    "session name still held by its ending vmm-gfx");
			goto out_free;
		}
	}

	/*
	 * session_uid, validated by the monitor because the compositor
	 * is untrusted.  session_uid_ok holds the whole policy: a
	 * container or vm needs one, it clears the floor and stays below
	 * (uid_t)-1, it is not a real user's number, and no live session
	 * already holds it -- one uid for two sessions is one session
	 * reading the other's files.  This is the authority, unique among
	 * this monitor's sessions; the compositor checks the same for a
	 * clearer message.  (Two monitors share no uid space: a share is one
	 * world's, its sessions' alone.)
	 */
	{
		uid_t	taken[MONITOR_MAX_SESSIONS];
		size_t	ntaken = 0;

		for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
			if (msessions[i].active)
				taken[ntaken++] = msessions[i].uid;
		if (session_uid_ok(cfg.session_uid, cfg.kind, taken, ntaken,
		    errbuf, sizeof(errbuf)) != 0) {
			send_error(ctl_fd, errbuf);
			goto out_free;
		}
	}

	/* Find a slot. */
	ms = monitor_alloc_session();
	if (ms == NULL) {
		send_error(ctl_fd, "max sessions reached");
		goto out_free;
	}

	/*
	 * Copy name before session_launch — session_launch takes a
	 * non-const pointer and could theoretically modify cfg.
	 */
	if (cfg.name != NULL)
		(void)strlcpy(name_copy, cfg.name, sizeof(name_copy));
	else
		name_copy[0] = '\0';

	/*
	 * The layer-2 encrypted image, if any: the monitor opens the dm-crypt
	 * mapping HERE (root; ioctl-only) before the launch, so the container
	 * can mount the decrypted node and the VM can open it as its disk.  It
	 * derives the key from its own held master (no key on the wire), uses it,
	 * and wipes it inside monitor_image_setup.  The mapping is recorded on ms
	 * and torn down unconditionally on session exit.
	 */
	/*
	 * The display GPU's render node: every container has it, no other
	 * session does.  The monitor decides, whatever the wire says.
	 */
	cfg.gpu = session_kind_gpu(cfg.kind);
	if (cfg.image != NULL &&
	    monitor_image_setup(ms, &cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_free;
	}

	/*
	 * A VM's files are opened here, by the monitor, as the session's
	 * own uid (run_uid is the session_uid after the flip above), hashed
	 * and recorded, and reach the VMM as descriptors with the digests
	 * it must find.  The signed blob is the exception: the session uid
	 * cannot reach the tree, so the monitor opens it as itself (the
	 * launcher) and verifies it against the tree's signature.
	 */
	if (cfg.kind == SESSION_KIND_VM &&
	    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_free;
	}
	/* Never the net VM: no CREATE asks for the trunk (helper_validate). */
	if (cfg.kind == SESSION_KIND_VM)
		gpucode = monitor_vm_gpu(&cfg, gpuline, sizeof(gpuline),
		    &gfxvm_slot, &gfxvm_down, &given);
	/* Its whole GPU, the slot's from here: every end gives it back. */
	ms->gpu = given + 1;

	/*
	 * The share is opened and validated here, by the monitor, not the
	 * untrusted compositor.  The fd pins the validated inode; the
	 * container binds by path and refuses unless the bound inode is
	 * this one, so a rename cannot swap the directory under it.
	 */
	if (cfg.share &&
	    session_share_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_files;
	}

	/*
	 * A VM's NIC: a nat VM's tap and its routing/NAT, built here, by the
	 * monitor, in the host netns while still privileged; or a switch VM's
	 * port pair.  The tap or the port's client end is inherited by the
	 * launch and handed to the VMM; the VMM keeps its own empty netns.
	 */
	cfg.net_tag = monitor_slot_tag(ms);
	/*
	 * A nat session means the port.
	 * With a trunk that can run and an uplink for it, a nat VM or
	 * container takes the switch and the net VM routes it; without (no
	 * net VM, as in a rescue world, or no uplink), a VM the dom0's tap
	 * and NAT below, as before, or none; a container the host's network
	 * on BYOL, else none, never the dom0's tap
	 * (net_trunk_nat_path).  The reach goes with it.
	 */
	if (cfg.net == SESSION_NET_NAT) {
		ct = cfg.kind == SESSION_KIND_CONTAINER;
		cfg.net = net_trunk_nat_path(ct, monitor_trunk_can_run(),
		    monitor_uplink != -1, monitor_nat_nic, privsep_byol,
		    cfg.run_uid);
		if (cfg.net == SESSION_NET_SWITCH)
			warnx("session %s: %s, on the switch: the net VM "
			    "routes it", cfg.name != NULL ? cfg.name : "-",
			    session_reach_name(cfg.reach));
		else if (cfg.net == SESSION_NET_HOST)
			warnx("session %s: %s, but no net VM routes it: the "
			    "host's network", cfg.name != NULL ? cfg.name :
			    "-", session_reach_name(cfg.reach));
		else if (cfg.net == SESSION_NET_NONE)
			warnx("session %s: %s, %s", cfg.name != NULL ?
			    cfg.name : "-", session_reach_name(cfg.reach),
			    !ct ? "but the dom0 takes no lease; no NIC" :
			    cfg.run_uid == 0 ? "as uid 0: no network" :
			    "but no net VM routes it: no network");
	}
	/* dom0's lease DNATs a nat client's gateway 53 (monitor_lease_apply). */
	cfg.net_gw_dns = monitor_dhcp_on;
	if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_share;
	}

	/*
	 * A template's monitor lock, taken before the launch so a second
	 * session updating the same image, or a crash-dirty image, is
	 * refused at the monitor without starting a guest.  This is the
	 * earlier, clearer refusal, not the one-writer authority: the VMM's
	 * own F_OFD_SETLK write lease on the disk serializes writers even
	 * when two guests reach the same image another way.  The flock keys
	 * on the image inode, not the session name (duplicate names are
	 * refused separately above), so two different names pointing at one
	 * image are turned away here.  It is held for the session's life (in
	 * ms->lock_fd); a dirty mark on the image outlives a crash.
	 */
	if (cfg.sclass == SESSION_CLASS_TEMPLATE &&
	    session_template_lock(&cfg, &lock_fd, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_net;
	}

	/* After every check, so a refused CREATE logs no grant. */
	if (cfg.rescue)
		warnx("monitor: session %s: rescue, root with every "
		    "capability", cfg.name);

	/*
	 * The privileged part: create the namespace jail.  A VM on a 3D path
	 * gets its vmm-gfx first, then its VMM (mon_gfx_launch); the slot
	 * has its name from here, which vmm-gfx's cgroup is under.
	 */
	(void)strlcpy(ms->name, name_copy, sizeof(ms->name));
	monitor_gfx_gpu(&cfg, &gfxgpu, gfxnode, sizeof(gfxnode));
	if (gfxvm_slot != 0)
		child_pid = monitor_gfxvm_client(ms, &cfg, gfxvm_slot,
		    gfxvm_down, &gfxgpu, &gfxcode);
	else
		child_pid = mon_gfx_launch(&ms->gfx, &cfg,
		    (int)(ms - msessions), &gfxgpu, monitor_launch, &gfxcode);
	/*
	 * Their standard error, the monitor's to read: the session's own and
	 * its vmm-gfx's, if it got one.  A failed launch's slot release
	 * closes them.
	 */
	{
		char	gname[MON_LOG_NAME];

		(void)snprintf(gname, sizeof(gname), "vmm-gfx %s", ms->name);
		monitor_out_take(&ms->out, &monitor_out_main, ms->name);
		monitor_out_take(&ms->gfx_out, &monitor_out_gfx, gname);
	}
	/*
	 * The port's switch end is the monitor's: into the slot whether the
	 * launch worked or not, so the release on every path closes it.
	 */
	if (cfg.net_port > 0) {
		ms->port = cfg.net_port;
		ms->tap = cfg.kind == SESSION_KIND_CONTAINER;
		ms->reach = cfg.reach;
		cfg.net_port = 0;
	}
	/* The child has them, or nobody does. */
	session_vm_files_close(&cfg);
	session_share_close(&cfg);
	session_net_close(&cfg);

	if (child_pid < 0) {
		send_error(ctl_fd, "session_launch failed");
		/*
		 * Fail safe: leave the template dirty.  The mark was set, and
		 * a resume may have carried a genuinely dirty image past the
		 * refusal; nothing repaired it, so the monitor cannot vouch it
		 * clean.  A transient launch failure then needs resume again.
		 */
		session_template_unlock(lock_fd, 0);
		/* The launch never happened: release the port and the image. */
		monitor_session_release(ms);
		/* Clean up partially-created cgroup. */
		(void)session_cleanup(name_copy);
		free((void *)cfg.argv);
		free(strtab);
		return (0);
	}

	/* Record session in monitor table; its name is in from the launch. */
	ms->child_pid = child_pid;
	ms->uid = cfg.session_uid;
	ms->kind = cfg.kind;
	ms->nat = cfg.net == SESSION_NET_NAT;
	ms->lock_fd = lock_fd;		/* -1 unless a template */
	ms->active = 1;

	/* The answer: the bus's end, a VM's frame channel's; neither kept. */
	if (monitor_create_answer(ctl_fd, child_pid, &cfg) != 0) {
		(void)session_kill(child_pid, 0, 5000, &st);
		monitor_vm_gpu_end(ms, st);
		mon_gfx_kill(&ms->gfx);
		/* Killed mid-update: leave the template dirty. */
		session_template_unlock(ms->lock_fd, 0);
		ms->lock_fd = -1;
		monitor_session_release(ms);
		(void)session_cleanup(name_copy);
		ms->active = 0;
	} else if (gpucode != 0) {
		warnx("%s", gpuline);
		mon_async_raise(&monitor_alerts, gpucode, monitor_slot_tag(ms),
		    name_copy, (uint64_t)monitor_now_ms());
	} else if (gpuline[0] != '\0' && gfxcode == 0)
		warnx("%s", gpuline);
	else if (gfxcode != 0) {
		/* Its vmm-gfx did not start: the next path down, said. */
		mon_async_raise(&monitor_alerts, gfxcode, monitor_slot_tag(ms),
		    name_copy, (uint64_t)monitor_now_ms());
	}

	free((void *)cfg.argv);
	free(strtab);
	return (0);

	/*
	 * The pre-launch unwind, reached only by goto.  The template lock is
	 * the last thing taken before the launch, so no pre-launch failure
	 * ever holds it; its cleanup lives on the post-launch paths above.
	 */
out_net:
	session_net_close(&cfg);
	/* FALLTHROUGH */
out_share:
	session_share_close(&cfg);
	/* FALLTHROUGH */
out_files:
	session_vm_files_close(&cfg);
	/* FALLTHROUGH */
out_free:
	/*
	 * A dm-crypt mapping stood up before the failure must come down: the
	 * session never launched, so nothing else will release it.  Safe when
	 * ms is NULL (early failures) or has no mapping (have_dc gates it).
	 * The port is -1 here: it moves into the slot only after the launch,
	 * and out_net closed both ends.
	 */
	if (ms != NULL)
		monitor_session_release(ms);
	free((void *)cfg.argv);
	free(strtab);
	return (0);
}

/*
 * Handle DESTROY request.
 * Returns 0 on success or recoverable error, -1 on stream error.
 */
static int
handle_destroy(int ctl_fd)
{
	struct helper_destroy	 dreq;
	struct helper_resp	 resp;
	struct monitor_session	*ms;
	char			 errbuf[128];
	int			 i, timeout, st;

	if (readn(ctl_fd, &dreq, sizeof(dreq)) != 0) {
		warnx("monitor: failed to read DESTROY body");
		return (-1);	/* stream dead */
	}

	/* NUL-terminate name (paranoia). */
	dreq.name[SESSION_NAME_MAX - 1] = '\0';

	/*
	 * Validate the name — the same rule as CREATE.
	 * A compromised compositor must not feed path separators
	 * into session_cleanup() which operates on cgroup paths.
	 */
	if (!session_name_valid(dreq.name)) {
		(void)snprintf(errbuf, sizeof(errbuf),
		    "destroy name must be 1-%d chars of [A-Za-z0-9_-]",
		    SESSION_NAME_MAX - 1);
		send_error(ctl_fd, errbuf);
		return (0);	/* message fully read, stream synced */
	}

	/* Find session. */
	ms = NULL;
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (msessions[i].active &&
		    strcmp(msessions[i].name, dreq.name) == 0) {
			ms = &msessions[i];
			break;
		}
	}

	if (ms == NULL) {
		/*
		 * Session not found — might have already been reaped
		 * by SIGCHLD.  Not an error, just acknowledge.
		 */
		memset(&resp, 0, sizeof(resp));
		resp.magic = HELPER_MAGIC_RESP;
		resp.status = 0;
		resp.pid = -1;
		resp.errlen = 0;
		(void)send_resp(ctl_fd, &resp, -1, -1);
		return (0);
	}

	/*
	 * Cap timeout to prevent a compromised compositor from
	 * stalling the monitor indefinitely.
	 */
	timeout = dreq.timeout_ms;
	if (timeout <= 0)
		timeout = 5000;
	if (timeout > MONITOR_TIMEOUT_MAX_MS)
		timeout = MONITOR_TIMEOUT_MAX_MS;

	/*
	 * Kill and clean up.  An end the kill did not cause -- a crash the
	 * compositor saw first by its bus closing, or a launch whose daemon
	 * died before the handshake -- is the session's own: said by name
	 * and raised as the reaper would, since session_kill reaps it and
	 * the reaper never sees it.  session_kill says no end its own
	 * SIGTERM or SIGKILL caused: that is the destroy asked for.  The
	 * compositor sent the session its SHUTDOWN first, so it has the
	 * timeout to end itself before any signal.
	 */
	/*
	 * A VM with a whole GPU is never waited on: its VMM's exit runs
	 * VFIO's close reset, which can wait 60 s.  Its signals come from
	 * the loop at the times session_kill keeps (monitor_vm_gpu_kills),
	 * and its reap ends it and gives the GPU back.
	 */
	if (ms->gpu > 0) {
		ms->gpu_destroy = 1;
		ms->gpu_term_at = (uint64_t)monitor_now_ms() + (uint64_t)timeout;
		ms->gpu_kill_at = ms->gpu_term_at + (uint64_t)timeout;
		goto answer;
	}
	(void)session_kill(ms->child_pid, timeout, timeout, &st);
	if (st != -1)
		monitor_session_ended(ms, st);
	/*
	 * session_kill reaps the child itself, so reap_sessions never sees
	 * it -- release the template lock here or the flock leaks for the
	 * monitor's life and the image can never be updated again.  A
	 * session that ended itself clean (exit 0) clears the dirty mark,
	 * as in reap_sessions; a forced destroy is an interrupted update,
	 * so it stays dirty.
	 */
	session_template_unlock(ms->lock_fd,
	    st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	ms->lock_fd = -1;
	monitor_session_release(ms);
	(void)session_cleanup(ms->name);
	ms->active = 0;
	/*
	 * Its vmm-gfx goes with it; the reap frees the slot.  Its cgroup now,
	 * if vmm-gfx was reaped first; else at that reap.
	 */
	mon_gfx_kill(&ms->gfx);
	monitor_gfx_cgroup_ends(ms);

answer:
	/* Send success. */
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = 0;
	resp.pid = -1;
	resp.errlen = 0;

	(void)send_resp(ctl_fd, &resp, -1, -1);
	return (0);
}

/*
 * SCREEN_VERIFY: the compositor holds no unlock secret (M7 Design A), so it
 * ships the typed lock-screen password here and the monitor -- which owns the
 * salted-bcrypt screen hash -- answers match/deny.  The password is a secret:
 * it is wiped the instant the verdict is computed, before the reply is sent,
 * on every path.  The reply is a bare status, no error string, no fd.
 * Consecutive denies open a growing window in which every attempt is
 * denied unchecked (see screen_notbefore), so a compromised compositor
 * cannot brute-force the password at bcrypt speed.
 *
 * Returns 0 on a handled request (stream stays synced), -1 only if the wire
 * is dead (caller tears the monitor down).
 */
/*
 * pass against the screen hash, the lock screen's backoff around it (F11's
 * TM_SET shares it): inside the window a deny opened, a deny without
 * bcrypt, *throttled set; a clock that cannot be read fails closed the
 * same way.  *noverif: no handoff, nothing to verify.  1 a match.
 */
static int
screen_check(const char *pass, int *throttled, int *noverif)
{
	struct timespec	now, t;
	time_t		delay;
	unsigned int	i;
	int		match = 0;

	*noverif = 0;
	*throttled = clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
	    now.tv_sec < screen_notbefore.tv_sec ||
	    (now.tv_sec == screen_notbefore.tv_sec &&
	    now.tv_nsec < screen_notbefore.tv_nsec);
	if (*throttled)
		return (0);
	if (!monitor_keys_have())
		*noverif = 1;	/* no handoff: nothing to verify */
	else
		match = (monitor_keys_screen_verify(pass) == 0);
	/*
	 * A deny that ran the check opens the next window: the first is
	 * SCREEN_THROTTLE_FIRST_S, each consecutive deny doubles it up to
	 * SCREEN_THROTTLE_MAX_S; a grant resets it.  A throttled deny does
	 * not extend it.  The window starts when the verdict is known.
	 */
	if (match) {
		screen_fails = 0;
		screen_notbefore.tv_sec = 0;
		screen_notbefore.tv_nsec = 0;
	} else {
		if (screen_fails < UINT_MAX)
			screen_fails++;
		delay = SCREEN_THROTTLE_FIRST_S;
		for (i = 1; i < screen_fails &&
		    delay < SCREEN_THROTTLE_MAX_S; i++)
			delay *= 2;
		if (delay > SCREEN_THROTTLE_MAX_S)
			delay = SCREEN_THROTTLE_MAX_S;
		/* On a clock error keep the request's time. */
		if (clock_gettime(CLOCK_MONOTONIC, &t) == 0)
			now = t;
		screen_notbefore.tv_sec = now.tv_sec + delay;
		screen_notbefore.tv_nsec = now.tv_nsec;
	}
	return (match);
}

static int
handle_screen_verify(int ctl_fd)
{
	struct helper_screen_verify	body;
	struct helper_resp		resp;
	int				match, throttled, noverif;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		explicit_bzero(&body, sizeof(body));	/* partial password */
		warnx("monitor: failed to read SCREEN_VERIFY body");
		return (-1);	/* stream dead */
	}

	/* NUL-terminate defensively: an untrusted compositor fills this. */
	body.pass[sizeof(body.pass) - 1] = '\0';
	match = screen_check(body.pass, &throttled, &noverif);
	/* A new password: the place's header re-wrapped under it. */
	if (match)
		monitor_place_rewrap(body.pass);
	explicit_bzero(&body, sizeof(body));	/* held the password */

	/* The auth outcome only, as sshd logs one: never the attempt. */
	warnx("monitor: screen unlock %s%s", match ? "granted" : "denied",
	    throttled ? " (throttled)" :
	    noverif ? " (no screen verifier)" : "");

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = match ? 0 : 1;
	resp.pid = -1;
	resp.errlen = 0;
	(void)send_resp(ctl_fd, &resp, -1, -1);
	return (0);
}

/* ------------------------------------------------------------------ */
/* Monitor main loop                                                  */
/* ------------------------------------------------------------------ */

/*
 * Close all fds in the monitor except stderr and the control
 * socketpair.  Redirect stdin/stdout to /dev/null to prevent
 * fd reuse confusion.  The monitor inherits fds from before
 * fork — close them to shrink the attack surface.
 */
static void
monitor_close_fds(int ctl_fd, int seat_fd, int chan_fd, int async_fd)
{
	long	maxfd;
	int	devnull, fd;

	monitor_saved_stdout = dup(STDOUT_FILENO);

	devnull = open("/dev/null", O_RDWR);
	if (devnull >= 0) {
		(void)dup2(devnull, STDIN_FILENO);
		(void)dup2(devnull, STDOUT_FILENO);
		if (devnull > STDERR_FILENO && devnull != ctl_fd)
			(void)close(devnull);
	}

	maxfd = sysconf(_SC_OPEN_MAX);
	if (maxfd < 0 || maxfd > 65536)
		maxfd = 1024;

	for (fd = STDERR_FILENO + 1; fd < (int)maxfd; fd++) {
		if (fd != ctl_fd && fd != monitor_saved_stdout &&
		    fd != seat_fd && fd != chan_fd && fd != async_fd)
			(void)close(fd);
	}
}

/* Hand the saved stdout to a VM child's launch window... */
static void
monitor_stdout_expose(void)
{
	if (monitor_saved_stdout >= 0)
		(void)dup2(monitor_saved_stdout, STDOUT_FILENO);
}

/* ...and take it back the moment the launch returns. */
static void
monitor_stdout_null(void)
{
	int	nullfd;

	if (monitor_saved_stdout < 0)
		return;
	nullfd = open("/dev/null", O_RDWR);
	if (nullfd >= 0) {
		(void)dup2(nullfd, STDOUT_FILENO);
		if (nullfd > STDERR_FILENO)
			(void)close(nullfd);
	}
}

/*
 * Monitor loop — runs as root in the parent process.
 * Never returns.  Handles CREATE/DESTROY requests from the
 * compositor (child) and reaps session children on SIGCHLD.
 *
 * SIGTERM/SIGINT are forwarded to the compositor: its clean shutdown
 * destroys sessions through normal DESTROY requests, and its EOF ends
 * the loop.  If the compositor does not finish within a deadline, the
 * monitor kills everything itself — killing the monitor must never
 * leave root-owned session children behind that the user cannot
 * signal.
 */
#define MONITOR_QUIT_DEADLINE_MS	10000

/*
 * Kernel uevent relay -- for the run when privsep_allow_hotplug
 * (allow_hotplug=1), and a sleep's window otherwise (handle_sleep).  The
 * compositor's libinput links libudev-zero, whose hotplug monitor listens
 * on netlink group 0x4, a group only a device manager rebroadcasts kernel
 * uevents onto.  The daemonless appliance has none, so without this relay a
 * device inserted while running is never delivered to the compositor -- which
 * is exactly the default (allow_hotplug=0): the vector stays shut.  When an
 * operator opts in, the root monitor (it has CAP_NET_ADMIN; the compositor
 * child does not) binds the kernel group (1) and re-sends each event to 0x4.
 * Its buffer holds a resume's burst, said while the monitor slept.
 */
#ifdef __linux__
static int
uevent_relay_open(void)
{
	struct sockaddr_nl	sa;
	int			fd, sz = 1024 * 1024;

	fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    NETLINK_KOBJECT_UEVENT);
	if (fd < 0) {
		warn("monitor: uevent relay socket");
		return (-1);
	}
	if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &sz, sizeof(sz)) != 0)
		warn("monitor: uevent relay buffer");
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = 1;			/* the kernel's uevent group */
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		warn("monitor: uevent relay bind");
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * Hear what the kernel said: a power_supply event brings the battery's
 * poll forward; re-send it with allow_hotplug, or before
 * uevent_relay_until only what uevent_wake_pass passes; else drop it.
 */
static void
uevent_relay_pump(void)
{
	struct sockaddr_nl	dst;
	char			buf[8192];
	ssize_t			n;

	memset(&dst, 0, sizeof(dst));
	dst.nl_family = AF_NETLINK;
	dst.nl_groups = 0x4;			/* libudev-zero's monitor group */
	for (;;) {
		struct iovec	iov;
		struct msghdr	hdr;

		n = recv(uevent_fd, buf, sizeof(buf), 0);
		if (n <= 0)
			break;			/* drained (EAGAIN) or error */
		/* A battery's or AC's change: poll it now. */
		if (n > 23 && memmem(buf, (size_t)n, "SUBSYSTEM=power_supply",
		    23) != NULL)
			monitor_bat_next = monitor_bat_polled +
			    MONITOR_BAT_EVENT_MS < monitor_bat_next ?
			    monitor_bat_polled + MONITOR_BAT_EVENT_MS :
			    monitor_bat_next;
		/* A disk come or gone: the backup place's (privsep.c). */
		monitor_place_uevent(buf, (size_t)n);
		/* A started boot: a USB device's add holds it open. */
		if (monitor_boot_until != 0 &&
		    monitor_boot_until != MONITOR_BOOT_WAIT &&
		    memmem(buf, (size_t)n, "SUBSYSTEM=usb", 14) != NULL &&
		    memmem(buf, (size_t)n, "DEVTYPE=usb_device", 19) != NULL &&
		    strncmp(buf, "add@", 4) == 0)
			monitor_boot_until = monitor_now_ms() + MONITOR_BOOT_MS;
		if (!privsep_allow_hotplug && monitor_boot_until == 0 &&
		    (monitor_now_ms() >= uevent_relay_until ||
		    !uevent_wake_pass("/sys", buf, (size_t)n)))
			continue;	/* not a wake's or a scan's: dropped */
		memset(&iov, 0, sizeof(iov));
		iov.iov_base = buf;
		iov.iov_len = (size_t)n;
		memset(&hdr, 0, sizeof(hdr));
		hdr.msg_name = &dst;
		hdr.msg_namelen = sizeof(dst);
		hdr.msg_iov = &iov;
		hdr.msg_iovlen = 1;
		(void)sendmsg(uevent_fd, &hdr, 0); /* re-broadcast to 0x4 */
	}
}
#else
static int	uevent_relay_open(void) { return (-1); }
static void	uevent_relay_pump(void) { }
#endif

/*
 * The dom0's wired address (net_dhcp; only a SWM_DOM0_DHCP build has it,
 * elsewhere it is stubs), when dom0.conf says dom0_net = dhcp and the
 * monitor is PID 1.  With no engine running, try again: the NIC may
 * enumerate late
 * (USB) or come back after an unplug (with allow_hotplug on; off, a NIC
 * plugged in again is a new one).  An engine that ends without a lease,
 * or a start that fails on a NIC, waits MONITOR_DHCP_RETRY_MS, doubled
 * for each such end in a row, up to MONITOR_DHCP_BACKOFF_MS
 * (session_backoff), so a rogue server cannot keep the monitor
 * restarting it.  With allow_hotplug off, the NICs there
 * MONITOR_DHCP_COLDPLUG_MS after the monitor's start are the only ones it
 * takes, whether an engine runs then or not: every NIC plugged in later
 * has a higher index (the BadUSB default the uevent relay keeps for
 * input).  Before the first address, the uplink is closed to connections
 * opened from outside (net_nat_uplink_close); if it cannot be, there is
 * no address.  Each MONITOR_DHCP_LINK_MS the NIC's carrier_up_count goes
 * to net_dhcp_link, as the net VM's PID 1 does (uplink_tick): an up edge,
 * after a resume or a cable plugged back, has the engine ask again.
 */
#define MONITOR_DHCP_RETRY_MS		5000
#define MONITOR_DHCP_BACKOFF_MS		60000
#define MONITOR_DHCP_COLDPLUG_MS	15000
#define MONITOR_DHCP_LINK_MS		1000

/* Wait longer each time, up to MONITOR_DHCP_BACKOFF_MS. */
static void
monitor_dhcp_backoff(void)
{
	monitor_dhcp_next_ms = monitor_now_ms() +
	    (long long)session_backoff(&monitor_dhcp_fails,
	    MONITOR_DHCP_RETRY_MS, MONITOR_DHCP_BACKOFF_MS);
}

static void
monitor_dhcp_tick(void)
{
	long long	now = monitor_now_ms();

	if (!monitor_dhcp_on)
		return;
	if (!privsep_allow_hotplug && monitor_dhcp_maxidx == 0 &&
	    now >= monitor_dhcp_start_ms + MONITOR_DHCP_COLDPLUG_MS)
		monitor_dhcp_maxidx = net_dhcp_ifindex_max();
	/* The NIC's name stays after the engine stops: the baseline holds. */
	if (monitor_dhcp.ifname[0] != '\0' && now >= monitor_dhcp_link_ms) {
		monitor_dhcp_link_ms = now + MONITOR_DHCP_LINK_MS;
		if (net_dhcp_link(&monitor_dhcp,
		    net_dhcp_ups(monitor_dhcp.ifname)) == -1)
			warnx("monitor: dhcp: %s: link edge not sent to the "
			    "engine", monitor_dhcp.ifname);
	}
	if (monitor_dhcp.fd >= 0 || now < monitor_dhcp_next_ms)
		return;
	monitor_dhcp_next_ms = now + MONITOR_DHCP_RETRY_MS;
	if (!monitor_dhcp_closed) {
		if (net_nat_uplink_close(NET_TAP_PREFIX) != 0) {
			warnx("monitor: dhcp: cannot close the uplink; no "
			    "address");
			monitor_dhcp_on = 0;
			return;
		}
		monitor_dhcp_closed = 1;
	}
	/* No NIC to take (-2) is quiet; a failure on one backs off. */
	if (net_dhcp_start(&monitor_dhcp, NULL, monitor_dhcp_maxidx) == -1)
		monitor_dhcp_backoff();
}

/*
 * The dom0's apply for a lease: the nat clients' rules (net_nat_lease_hook),
 * then their resolver -- net_dns, else the lease's first that net_dns_ok
 * passes (net_dns_pick), which a client asks at its gateway (dns0 in its
 * ip=) -- as the net VM's PID 1 does for its clients.  Either
 * failing refuses the lease.  monitor_dns_drop empties the resolver's
 * rules when the lease goes.
 */
static int	monitor_dns_set;	/* net_nat_dns holds a resolver */

static int
monitor_lease_apply(const struct net_dhcp *nd, const struct net_dhcp_lease *l,
    const void *ports)
{
	struct in_addr	in;
	uint32_t	dns, refused;
	char		a[INET_ADDRSTRLEN];

	if (net_nat_lease_hook(nd, l, ports) != 0)
		return (-1);
	dns = net_dns_pick(privsep_dns, l, &refused);
	if (net_nat_dns(ports, nd->ifname, dns) != 0)
		return (-1);
	monitor_dns_set = dns != 0;
	in.s_addr = htonl(dns != 0 ? dns : refused);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	if (dns != 0)
		warnx("monitor: dhcp: nat clients' resolver %s (%s)", a,
		    privsep_dns != 0 ? "net_dns" : "the lease");
	else
		warnx("monitor: dhcp: no nat clients' resolver%s%s",
		    refused != 0 ? ", refused " : "", refused != 0 ? a : "");
	return (0);
}

/*
 * The lease gone (lost, or its engine stopped): its resolver's DNAT and
 * accept go with it, so no route made before the next lease reaches the
 * old resolver ahead of the LAN drops.  If they cannot be emptied, no
 * more leases (fail closed).
 */
static void
monitor_dns_drop(void)
{
	if (!monitor_dns_set || monitor_dhcp.bound)
		return;
	if (net_nat_dns(NET_TAP_PREFIX, "", 0) != 0) {
		warn("monitor: dhcp: the nat clients' resolver stays; no "
		    "address");
		monitor_dhcp_on = 0;
		net_dhcp_stop(&monitor_dhcp);
		return;
	}
	monitor_dns_set = 0;
}

/* The engine is done (it ended, or broke the protocol): stop it, wait. */
static void
monitor_dhcp_ended(void)
{
	net_dhcp_stop(&monitor_dhcp);
	monitor_dns_drop();
	monitor_dhcp_backoff();
}

/*
 * A binary of the monitor's own tree, out, from cand (n of them): the
 * tree the signed blobs are verified in (session_launcher_tree_root),
 * never a compositor's session_daemon -- beside it in a package (bin/
 * under /usr/local) or built in a checkout (build/).  "" when none: then
 * what needs it is off, said once with what.
 */
static void
monitor_tree_find(const char *what, const char *const *cand, size_t n,
    char *out, size_t len)
{
	char	root[SESSION_PATH_MAX], errbuf[256];
	char	bad[SESSION_PATH_MAX] = "";
	size_t	i;

	out[0] = '\0';
	if (session_launcher_tree(root, sizeof(root), &monitor_trunk_owner,
	    errbuf, sizeof(errbuf)) != 0) {
		warnx("monitor: no %s: %s", what, errbuf);
		return;
	}
	for (i = 0; i < n; i++) {
		if (snprintf(out, len, "%s/%s", root, cand[i]) < (int)len &&
		    monitor_tree_bin_ok(out, bad, sizeof(bad)))
			return;
	}
	out[0] = '\0';
	warnx("monitor: no %s: no %s in %s that others can run and only root "
	    "or the operator can change (last: %s)", what,
	    strrchr(cand[0], '/') + 1, root, bad);
}

/*
 * The trunk's VMM, swm-vmm: the process that holds every port runs what
 * the monitor found.  "" when none: then there is no trunk.
 */
static void
monitor_trunk_find(void)
{
	static const char *const	cand[] = {
		"bin/swm-vmm", "build/vmm/swm-vmm"
	};

	monitor_tree_find("net trunk", cand, sizeof(cand) / sizeof(cand[0]),
	    monitor_trunk_vmm, sizeof(monitor_trunk_vmm));
}

/*
 * A VM's vmm-gfx (doc/design-vmm-gfx.md), found as the trunk's VMM is,
 * at each start of one.  "" when none: a VM on a 3D path then gets no
 * GPU, and an alert.
 */
static void
monitor_gfx_find(void)
{
	static const char *const	cand[] = {
		"bin/vmm-gfx", "build/vmm-gfx/vmm-gfx"
	};

	monitor_tree_find("vmm-gfx", cand, sizeof(cand) / sizeof(cand[0]),
	    monitor_gfx_bin, sizeof(monitor_gfx_bin));
}

/*
 * The net VM's uplink (net_uplink.h), once, when the config names a link
 * the monitor may take (net_uplink_allowed).  After the compositor's
 * fork, so the compositor never holds it.  The monitor keeps the socket
 * for every trunk it starts.  No uplink: said, and the trunk runs
 * without one.
 */
static void
monitor_uplink_open(void)
{
	struct net_uplink_from	f;
	struct nl_link		l;
	char			why[256], drv[NET_TRUNK_DRIVER];
	char			pick[IFNAMSIZ];

	if (privsep_uplink[0] == '\0')
		return;
	memset(&f, 0, sizeof(f));
	f.conf = privsep_uplink_conf;
	f.dev = privsep_uplink_dev;
	f.ino = privsep_uplink_ino;
	f.operator = monitor_trunk_owner;
	f.pid1 = getpid() == 1;
	f.dhcp = privsep_dhcp && f.pid1;
	f.trunk = monitor_trunk_vmm[0] != '\0';
	if (net_uplink_allowed(&f, why, sizeof(why)) != 0) {
		warnx("monitor: net_uplink %s: %s", privsep_uplink, why);
		return;
	}
	/*
	 * The clients' resolver, from the file the uplink was taken from
	 * (net_dns_conf): a bad one, no trunk.
	 */
	if (privsep_dns_bad) {
		warnx("monitor: net_dns: not one address the clients may "
		    "resolve through; no net trunk");
		monitor_trunk_off = 1;
		return;
	}
	/* The net VM's time servers, the same way (net_ntp_conf). */
	if (privsep_ntp.bad) {
		warnx("monitor: net_ntp: not a list of time servers the net "
		    "VM may ask; no net trunk");
		monitor_trunk_off = 1;
		return;
	}
	/*
	 * auto: the wired NIC net_if_pick names, no link brought up.  From
	 * here on its kernel name is the uplink's, for the tick and each
	 * line said.  None: absent, as a named link that is not there.
	 */
	if (strcmp(privsep_uplink, NET_UPLINK_AUTO) == 0) {
		if (net_if_pick(pick, sizeof(pick), 0, 0) != 0) {
			warnx("monitor: uplink auto: no wired NIC; not taken");
			monitor_upl_alert(ALERT_NET_UPLINK_ABSENT);
			return;
		}
		warnx("monitor: uplink auto is %s", pick);
		(void)strlcpy(privsep_uplink, pick, sizeof(privsep_uplink));
	}
	/*
	 * The first take, by the index read with its MACs: the pin,
	 * kept for a take again -- none for a NIC with no permanent MAC,
	 * whose MAC is random at each probe.  Not there: said, and never
	 * taken (hotplug off).
	 */
	if (nl_link_get(privsep_uplink, 0, &l) != 0) {
		warnx("monitor: uplink %s is not there; not taken",
		    privsep_uplink);
		monitor_upl_alert(ALERT_NET_UPLINK_ABSENT);
		return;
	}
	/* By the kernel's name: the configured one may be an altname. */
	net_uplink_driver(l.name, drv, sizeof(drv));
	net_trunk_pin_of(&l, drv, &monitor_upl.pin);
	if (net_trunk_pin_none(&monitor_upl.pin))
		warnx("monitor: uplink %s has no permanent MAC: it is not "
		    "taken again once it goes", privsep_uplink);
	if ((monitor_uplink = net_uplink_open(l.name, l.index,
	    net_trunk_pin_none(&monitor_upl.pin) ? NULL : &monitor_upl.pin,
	    why, sizeof(why))) == -1) {
		warnx("monitor: no uplink: %s", why);
		net_trunk_uplink_failed(&monitor_upl,
		    (uint64_t)monitor_now_ms());
	} else {
		warnx("monitor: uplink %s, in a netns of its own",
		    privsep_uplink);
		net_trunk_uplink_taken(&monitor_upl,
		    (uint64_t)monitor_now_ms());
	}
}

/* The uplink for the next trunk: the monitor's copy, 0 for none. */
static int
monitor_uplink_take(void)
{
	return (monitor_uplink > 0 ? monitor_uplink : 0);
}

/* An uplink alert, at most one of each a minute. */
static void
monitor_upl_alert(uint32_t code)
{
	uint64_t	now = (uint64_t)monitor_now_ms();
	size_t		i = (code & 0xffff) - 1;

	if (i < MONITOR_UPL_ALERTS) {
		if (monitor_upl_said[i] != 0 &&
		    now - monitor_upl_said[i] < MONITOR_UPL_QUIET_MS)
			return;
		monitor_upl_said[i] = now;
	}
	mon_async_raise(&monitor_alerts, code, ALERT_OBJ_NONE,
	    MON_ASYNC_NAME_NONE, now);
}

/*
 * The uplink's socket unbound: its NIC went away.  No restart
 * (by design): the socket closed, and monitor_link sends the trunk
 * LINK down, so its net VM keeps its lease and flows; the dead socket in
 * its VMM is inert.  GONE is said only if no take follows within
 * NET_TRUNK_GONE_GRACE_MS; a NIC with no pin never comes back, which
 * ABSENT says now.
 */
static void
monitor_uplink_gone(void)
{
	(void)close(monitor_uplink);
	monitor_uplink = -1;
	warnx("monitor: uplink %s is gone; the net VM keeps its lease, with "
	    "no carrier", privsep_uplink);
	if (net_trunk_pin_none(&monitor_upl.pin))
		monitor_upl_alert(ALERT_NET_UPLINK_ABSENT);
}

/*
 * A take's answer: its end readable (ready), or the tick past its
 * due.  Past due, the child is killed and its end closed, never waited
 * for -- a child stuck on a dying NIC may not die at once; the reap
 * collects it.  The socket: the uplink, and the trunk restarted to get
 * it, quietly -- the 'trunk:' line says why.
 */
static void
monitor_uplink_took(int ready, uint64_t now)
{
	char	why[256];
	int	fd;

	if (monitor_take.ch == -1 || (!ready && now < monitor_take.by_ms))
		return;
	if (!ready) {
		if (monitor_take.pid > 0)
			(void)kill(monitor_take.pid, SIGKILL);
		(void)close(monitor_take.ch);
		monitor_take.ch = -1;
		warnx("monitor: uplink %s back as %s, not taken: no answer in "
		    "%d ms", privsep_uplink, monitor_take.name,
		    NET_UPLINK_WAIT_MS);
		net_trunk_uplink_failed(&monitor_upl, now);
		return;
	}
	fd = net_uplink_open_end(monitor_take.ch, monitor_take.pid, why,
	    sizeof(why));
	monitor_take.ch = -1;
	monitor_take.pid = -1;
	if (fd == -1) {
		warnx("monitor: uplink %s back as %s, not taken: %s",
		    privsep_uplink, monitor_take.name, why);
		net_trunk_uplink_failed(&monitor_upl, now);
		return;
	}
	monitor_uplink = fd;
	net_trunk_uplink_taken(&monitor_upl, now);
	net_carrier_line_init(&monitor_carrier);
	warnx("monitor: uplink %s taken again, as %s", privsep_uplink,
	    monitor_take.name);
	if (monitor_trunk.pid != -1 && !monitor_trunk.killed) {
		monitor_trunk.quiet = 1;
		monitor_trunk_kill("takes its uplink again");
	}
}

/* A link the uplink's watch reads (net_nl's keep): the pin's, or the name. */
static int
monitor_upl_keep(const struct nl_link *l, void *arg)
{
	(void)arg;
	return (net_trunk_pin_near(&monitor_upl.pin, l) ||
	    strcmp(l->name, privsep_uplink) == 0);
}

/*
 * The uplink's watch on the tick, before a trunk starts: gone,
 * taken again by its pin under any name, or another NIC under its name
 * refused -- the book decides (net_trunk_uplink_tick).  The links are
 * read only when a take is due, at most once a second, and only those
 * that may matter, each driver asked for alone; never while a take's
 * child lives.
 */
static void
monitor_uplink_tick(uint64_t now)
{
	static uint64_t	read_ms;
	static int	over_said;
	struct nl_link	links[MONITOR_LINKS_MAX];
	char		drv[MONITOR_LINKS_MAX][NET_TRUNK_DRIVER], why[256];
	const char	*dp[MONITOR_LINKS_MAX];
	int		n = 0, i, w;

	if (privsep_uplink[0] == '\0')
		return;
	if (net_trunk_uplink_gone_due(&monitor_upl, now))
		monitor_upl_alert(ALERT_NET_UPLINK_GONE);
	if (monitor_take.ch != -1 || monitor_take.pid != -1)
		return;
	if (net_trunk_uplink_due(&monitor_upl, now)) {
		if (now - read_ms < 1000)
			return;
		read_ms = now;
		if ((n = nl_link_all(links, MONITOR_LINKS_MAX,
		    monitor_upl_keep, NULL)) < 0) {
			if (!over_said)
				warnx("monitor: uplink %s: the links could "
				    "not be read", privsep_uplink);
			over_said = 1;
			n = 0;
		}
	}
	for (i = 0; i < n; i++) {
		net_uplink_driver(links[i].name, drv[i], sizeof(drv[i]));
		dp[i] = drv[i];
	}
	switch (net_trunk_uplink_tick(&monitor_upl, monitor_uplink > 0 &&
	    net_uplink_bound(monitor_uplink), links, dp, n, privsep_uplink,
	    now, &w)) {
	case NET_TRUNK_UPLINK_GONE:
		monitor_uplink_gone();
		break;
	case NET_TRUNK_UPLINK_TAKE:
		(void)strlcpy(monitor_take.name, links[w].name,
		    sizeof(monitor_take.name));
		monitor_take.ch = net_uplink_open_start(links[w].name,
		    links[w].index, &monitor_upl.pin, &monitor_take.pid, why,
		    sizeof(why));
		monitor_take.by_ms = now + NET_UPLINK_WAIT_MS;
		if (monitor_take.ch == -1) {
			monitor_take.pid = -1;
			warnx("monitor: uplink %s back as %s, not taken: %s",
			    privsep_uplink, links[w].name, why);
			net_trunk_uplink_failed(&monitor_upl, now);
		}
		break;
	case NET_TRUNK_UPLINK_REFUSE:
		/* Said once for each NIC by the book: no minute's limit. */
		warnx("monitor: uplink %s: another NIC holds its name (%s, "
		    "%02x:%02x:%02x:%02x:%02x:%02x); not taken",
		    privsep_uplink, links[w].name, links[w].own[0],
		    links[w].own[1], links[w].own[2], links[w].own[3],
		    links[w].own[4], links[w].own[5]);
		mon_async_raise(&monitor_alerts, ALERT_NET_UPLINK_REFUSED,
		    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE, now);
		break;
	default:
		break;
	}
	if (net_trunk_uplink_capped(&monitor_upl))
		monitor_upl_alert(ALERT_NET_UPLINK_NOTTAKEN);
}

/*
 * The uplink's carrier to the trunk, on the tick: the trunk the
 * monitor holds an uplink for got it at its start (monitor_uplink_take).
 * No uplink (gone): down, sent until the trunk takes it.  A resume:
 * down held NET_TRUNK_RESUME_HOLD_MS, then the reading -- apart, so
 * the VMM applies both and the net VM's carrier moves: it asks for its
 * lease again.  A line a change, at most one a minute
 * (net_carrier_line).
 */
static void
monitor_link(void)
{
	static uint64_t	down_until;
	struct timespec	b, m;
	uint64_t	now = (uint64_t)monitor_now_ms();
	int		r;

	if (clock_gettime(CLOCK_BOOTTIME, &b) == 0 &&
	    clock_gettime(CLOCK_MONOTONIC, &m) == 0 &&
	    net_trunk_resumed(&monitor_boot_gap, net_trunk_boot_gap(&b, &m)) &&
	    monitor_uplink > 0) {
		warnx("monitor: a resume: the uplink's carrier sent again");
		down_until = now + NET_TRUNK_RESUME_HOLD_MS;
	}
	if (monitor_uplink <= 0 || now < down_until) {
		if (net_trunk_link(&monitor_trunk, 0) != 0)
			monitor_trunk_kill("could not be sent its uplink's "
			    "carrier");
		return;
	}
	r = net_uplink_running(monitor_uplink);
	if (net_carrier_line(&monitor_carrier, r, now))
		warnx("monitor: uplink %s carrier %s (%u changes)",
		    privsep_uplink, monitor_carrier.state == 1 ? "up" :
		    monitor_carrier.state == 0 ? "down" : "unread",
		    monitor_carrier.changes);
	if (net_trunk_link(&monitor_trunk, r) != 0)
		monitor_trunk_kill("could not be sent its uplink's carrier");
}

/*
 * Whether the trunk has ended, or is ending, of itself: waitable (the
 * child left for the reap, WNOWAIT), or exiting -- its bus closes before
 * it is a zombie, and a kill then would be taken for the monitor's.
 */
static int
monitor_trunk_ended(pid_t pid)
{
	siginfo_t	si;
	char		path[64], buf[1024];
	ssize_t		n;
	int		fd;

	memset(&si, 0, sizeof(si));
	if (waitid(P_PID, pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 &&
	    si.si_pid != 0)
		return (1);
	(void)snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	return (net_trunk_exiting(buf) == 1);
}

/* Kill the trunk by its pid; it is sent nothing until the reap. */
static void
monitor_trunk_kill(const char *why)
{
	int	ours;

	if (monitor_trunk.pid == -1 || monitor_trunk.killed)
		return;
	/*
	 * A trunk that has ended already -- of its own, or killed by
	 * another -- still is fenced, but its end is not the monitor's,
	 * and its alert names what it died of.
	 */
	ours = !monitor_trunk_ended(monitor_trunk.pid);
	if (ours) {
		warnx("trunk: pid %d %s, killing it", (int)monitor_trunk.pid,
		    why);
		(void)kill(monitor_trunk.pid, SIGKILL);
	} else {
		warnx("trunk: pid %d %s; it had ended", (int)monitor_trunk.pid,
		    why);
	}
	net_trunk_killed(&monitor_trunk, ours);
}

/* CLOCK_BOOTTIME in ns: the time rules' clock, which no step moves. */
static int64_t
monitor_boot_ns(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_BOOTTIME, &ts);
	return ((int64_t)ts.tv_sec * NET_TIME_NS + ts.tv_nsec);
}

/*
 * The inode of the first PID namespace (PROC_PID_INIT_INO, a kernel
 * constant not in its uapi): PID 1 in any other namespace -- a root
 * `unshare -p` -- is not the box's init, and the clock is not
 * namespaced.
 */
#define MONITOR_PID_INIT_INO	0xEFFFFFFCU

/*
 * dom0's clock at boot, before any record counts.  As the box's
 * init -- PID 1 of the first PID namespace: the floor read from swmdata
 * when it is mounted by now -- plain by init, or crypt by
 * monitor_disks_open -- and none, said, when it is not (no later mount
 * comes); a clock behind that
 * floor, or behind NET_TIME_FLOOR_MIN, stepped up to it -- so a dead
 * RTC starts within a STEP's year -- and then sampled.  A dev run is not
 * the box's clock: it judges and logs each record, applies none, and
 * holds no CAP_SYS_TIME from here, in its bounding, permitted, effective
 * or inheritable set.
 */
static void
monitor_time_boot(void)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	data[2];
	struct timespec			ts;
	struct stat			st, root;
	const char			*why;
	int64_t				floor = 0, to;
	int				have = 0;

	net_time_init(&monitor_time);
	monitor_time_init = getpid() == 1 &&
	    stat("/proc/self/ns/pid", &st) == 0 &&
	    st.st_ino == MONITOR_PID_INIT_INO;
	if (!monitor_time_init) {
		if (prctl(PR_CAPBSET_DROP, CAP_SYS_TIME, 0, 0, 0) != 0)
			warn("time: CAP_SYS_TIME left in the bounding set");
		memset(&hdr, 0, sizeof(hdr));
		hdr.version = _LINUX_CAPABILITY_VERSION_3;
		if (syscall(SYS_capget, &hdr, data) != 0)
			warn("time: CAP_SYS_TIME held: capget");
		else {
			data[0].permitted &= ~(1U << CAP_SYS_TIME);
			data[0].effective &= ~(1U << CAP_SYS_TIME);
			data[0].inheritable &= ~(1U << CAP_SYS_TIME);
			if (syscall(SYS_capset, &hdr, data) != 0)
				warn("time: CAP_SYS_TIME held: capset");
		}
		net_time_judged(&monitor_time, 0, monitor_boot_ns());
		warnx("time: a dev run: records judged and logged, none "
		    "applied");
		return;
	}
	if ((monitor_time_dir = open(SESSION_SWMDATA_ROOT, O_RDONLY |
	    O_DIRECTORY | O_CLOEXEC)) == -1)
		warn("time: %s: no floor", SESSION_SWMDATA_ROOT);
	else if (fstat(monitor_time_dir, &st) != 0 || stat("/", &root) != 0 ||
	    st.st_dev == root.st_dev) {
		warnx("time: %s not mounted: no floor", SESSION_SWMDATA_ROOT);
		(void)close(monitor_time_dir);
		monitor_time_dir = -1;
	} else if (net_time_floor_read(monitor_time_dir, &floor, &why) != 0)
		warnx("time: floor: %s", why);
	else
		have = 1;
	if (clock_gettime(CLOCK_REALTIME, &ts) == 0 &&
	    (to = net_time_floor_step(ts.tv_sec, have, floor)) != -1) {
		ts.tv_sec = (time_t)to;
		ts.tv_nsec = 0;
		if (clock_settime(CLOCK_REALTIME, &ts) != 0)
			warn("time: a step to the floor");
		else
			warnx("time: the clock was behind its floor, %lld; "
			    "stepped to it", (long long)to);
	}
	(void)clock_gettime(CLOCK_REALTIME, &ts);
	net_time_judged(&monitor_time, ts.tv_sec, monitor_boot_ns());
	monitor_time_floor_ms = monitor_now_ms();
}

/*
 * The floor, as PID 1 with swmdata: net_time_floor_sec's, hourly and
 * when now; none after a backward STEP.
 */
static void
monitor_time_floor(int now)
{
	const char	*why;
	int64_t		sec;

	if (monitor_time_dir == -1)
		return;
	if (!now && monitor_now_ms() - monitor_time_floor_ms <
	    MONITOR_TIME_FLOOR_MS)
		return;
	monitor_time_floor_ms = monitor_now_ms();
	if ((sec = net_time_floor_sec(&monitor_time, monitor_boot_ns())) == -1)
		return;
	if (net_time_floor_write(monitor_time_dir, sec, &why) != 0)
		warnx("time: floor not written: %s", why);
}

/*
 * A TIME record the net VM sent (net_trunk_chan_rec took its shape):
 * judged by net_time's rules; taken, it goes to the kernel as PID 1, and
 * is said in a dev run.  A refusal is said at most once a second.
 */
static void
monitor_time_rec(const struct mon_sync_rec *r)
{
	static struct net_time_say	say;
	const char			*why, *what;
	int64_t				d = (int64_t)r->addr, now;
	int				rc, n;

	what = r->tag == NET_TIME_STEP ? "step" : "offset";
	now = monitor_boot_ns();
	why = net_time_take(&monitor_time, r->tag, d, now, monitor_time_init,
	    clock_adjtime, &rc);
	if (why == NULL)
		monitor_time_synced = 1;	/* the clock's gate (mon_tm) */
	if (why != NULL) {
		if ((n = net_time_say(&say, now)) > 0)
			warnx("time: %s of %lld ns refused, %s (%d refused)",
			    what, (long long)d, why, n);
		return;
	}
	if (r->tag == NET_TIME_OFFSET && monitor_time.taken != d &&
	    !monitor_time_init)
		warnx("time: offset of %lld ns taken as %lld, its budget; a dev "
		    "run applies none", (long long)d,
		    (long long)monitor_time.taken);
	else if (!monitor_time_init)
		warnx("time: %s of %lld ns taken; a dev run applies none",
		    what, (long long)d);
	else if (rc == -1)
		warn("time: %s of %lld ns", what, (long long)d);
	else if (r->tag == NET_TIME_STEP)
		warnx("time: stepped by %lld ns", (long long)d);
}

/*
 * What the compositor relays on the sync channel (mon_sync.h), read to
 * EAGAIN or for at most MON_SYNC_BURST records a pass -- a compositor
 * that writes without a pause holds the root loop no longer -- and before
 * the relay's deadlines are judged, so a DROPPED that waited while the
 * monitor was busy counts.  The rules are net_trunk_chan_rec's; here, what
 * each asks for.  A refused record is counted and said at most once a
 * second.  The channel's end: the compositor is gone, and its hang-up on
 * the helper wire ends the monitor.
 */
static void
monitor_chan_drain(void)
{
	static long long	said_ms;
	static int		refused;
	struct mon_sync_rec	r;
	int			i, fd, act;

	for (i = 0; monitor_trunk.chan != -1 && i < MON_SYNC_BURST; i++) {
		if (net_rec_recv(monitor_trunk.chan, &r, sizeof(r), &fd) != 0) {
			if (errno == EAGAIN)
				break;
			if (errno == EPROTO) {
				refused++;
				continue;
			}
			(void)close(monitor_trunk.chan);
			monitor_trunk.chan = -1;
			break;
		}
		switch ((act = net_trunk_chan_rec(&monitor_trunk, &r, fd))) {
		case NET_TRUNK_REC_READY:
			warnx("trunk: ready, generation %llu",
			    (unsigned long long)r.gen);
			net_time_ready(&monitor_time, monitor_boot_ns());
			break;
		case NET_TRUNK_REC_TIME:
			monitor_time_rec(&r);
			break;
		case NET_TRUNK_REC_FREE:
		case NET_TRUNK_REC_FREE_KILL:
			if (r.tag == NET_TAG_BACKUP)
				monitor_place_port_free();
			else
				monitor_held_free(&msessions[r.tag - 1]);
			warnx("trunk: tag %llu dropped by the net VM; control "
			    "DEL sent, slot free", (unsigned long long)r.tag);
			if (act == NET_TRUNK_REC_FREE_KILL)
				monitor_trunk_kill("failed a control DEL");
			break;
		case NET_TRUNK_REC_KILL:
			monitor_trunk_kill("lost its bus at the compositor");
			break;
		case NET_TRUNK_REC_BAD:
			refused++;
			break;
		case NET_TRUNK_REC_NONE:	/* stale */
			break;
		default:
			warnx("sync channel: unknown action %d", act);
			break;
		}
		if (fd != -1)
			(void)close(fd);
	}
	if (refused > 0 && monitor_now_ms() - said_ms >= 1000) {
		warnx("sync channel: %d records refused", refused);
		said_ms = monitor_now_ms();
		refused = 0;
	}
}

/*
 * A container's tap goes to the trunk only from the container's netns
 * (stage 5): its device's netns (TUNGETDEVNETNS) the launcher's, not
 * the monitor's -- never a tap still here, whose frames would be the
 * dom0's own going up the trunk as the container's.  Asked until it is
 * seen moved: a tap never comes back (tun has no netns refund, and the
 * container no CAP_NET_ADMIN in dom0's user namespace), and the ioctl
 * waits on rtnl.  The launcher drained it (child_net_port); a launcher
 * that cannot move it exits, SESSION_EXIT_NET, and the session ends: the
 * move's deadline is the launch's own.  The stat of
 * the launcher's netns, a relay of another uid and not dumpable, needs
 * the monitor's CAP_SYS_PTRACE.  1 when it may go.
 */
static int
monitor_tap_ready(struct monitor_session *ms)
{
	struct stat	dev, ns, self;
	char		path[64];
	int		fd, ok;

	if (ms->tap_moved)
		return (1);
	if ((fd = ioctl(ms->port, TUNGETDEVNETNS)) == -1)
		return (0);
	ok = fstat(fd, &dev) == 0;
	(void)close(fd);
	(void)snprintf(path, sizeof(path), "/proc/%d/ns/net",
	    (int)ms->child_pid);
	ok = ok && stat(path, &ns) == 0 &&
	    stat("/proc/self/ns/net", &self) == 0 &&
	    dev.st_dev == ns.st_dev && dev.st_ino == ns.st_ino &&
	    (dev.st_dev != self.st_dev || dev.st_ino != self.st_ino);
	ms->tap_moved = ok;
	return (ok);
}

/*
 * Whether a trunk can run: a trusted swm-vmm found, not turned off (a bad
 * net_dns or net_ntp), the monitor not ending, and its channel to the
 * compositor open.  The tick starts one on it; a nat VM takes the switch
 * on it (with an uplink, handle_create).
 */
static int
monitor_trunk_can_run(void)
{
	return (!monitor_trunk_off && !monitor_quit &&
	    monitor_trunk_vmm[0] != '\0' && monitor_trunk.chan != -1);
}

/*
 * The trunk, each pass of the loop: read what the compositor relayed and
 * judge the relay's deadlines; start one when a switch port is live and
 * the wait is over, and hand the compositor its bus; then send every live
 * port it was not sent, on the control socket and, once READY, on the
 * sync channel (net_trunk.c).  A CREATE of a switch session never waits on
 * it.  The poll's wait: 1 s for SIGCHLD, sooner when a start comes due.
 */
static int
monitor_trunk_tick(void)
{
	struct session_config	cfg;
	char			errbuf[256], bad[SESSION_PATH_MAX] = "";
	uint64_t		now, due;
	pid_t			pid;
	int			ports[NET_SWITCH_PORTS];
	int			reach[NET_SWITCH_PORTS];
	int			i, ctl, live = 0;
	int			startable;
	uint64_t		taps = 0;

	monitor_chan_drain();
	now = (uint64_t)monitor_now_ms();
	if (net_trunk_overdue(&monitor_trunk, now))
		monitor_trunk_kill("had no reply through the compositor "
		    "within the relay's deadline");
	/* The uplink before a start: none starts on a gone one. */
	monitor_uplink_took(0, now);
	monitor_uplink_tick(now);
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		ports[i] = msessions[i].active ? msessions[i].port : -1;
		reach[i] = msessions[i].reach;
		if (ports[i] >= 0 && msessions[i].tap) {
			taps |= NET_TRUNK_TAG_BIT(i + 1);
			if ((monitor_trunk.sent & NET_TRUNK_TAG_BIT(i + 1)) ==
			    0 && !monitor_tap_ready(&msessions[i]))
				ports[i] = -1;	/* not in its netns yet */
		}
		if (ports[i] >= 0)
			live++;
	}
	/* The backup VM's, while its VM runs. */
	ports[NET_TAG_BACKUP - 1] = monitor_place.held ? -1 :
	    monitor_place.port;
	reach[NET_TAG_BACKUP - 1] = monitor_place.reach;
	if (ports[NET_TAG_BACKUP - 1] >= 0)
		live++;
	startable = monitor_trunk_can_run();
	if (startable && net_trunk_due_ms(&monitor_trunk, live, now) == 0) {
		pid = -1;
		if (!monitor_tree_bin_ok(monitor_trunk_vmm, bad, sizeof(bad))) {
			warnx("trunk: %s: %s is no longer trusted, or the "
			    "trunk cannot run it", monitor_trunk_vmm, bad);
		} else if (net_trunk_config(&cfg, monitor_trunk_vmm, errbuf,
		    sizeof(errbuf)) != 0 ||
		    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
			warnx("trunk: %s", errbuf);
		} else if (session_net_open(&cfg, errbuf,
		    sizeof(errbuf)) != 0) {
			warnx("trunk: %s", errbuf);
			session_vm_files_close(&cfg);
		} else {
			cfg.net_uplink = monitor_uplink_take();
			if (cfg.net_uplink > 0) {
				cfg.net_dns = privsep_dns;
				memcpy(cfg.net_ntp, privsep_ntp.a,
				    sizeof(cfg.net_ntp));
				cfg.net_ntp_n = privsep_ntp.n;
			}
			pid = monitor_launch(&cfg);
			ctl = cfg.net_port;	/* the monitor's control end */
			cfg.net_port = 0;
			session_vm_files_close(&cfg);
			session_net_close(&cfg);	/* the VMM's end */
			if (pid < 0) {
				(void)close(ctl);
				(void)session_cleanup(NET_TRUNK_NAME);
				warnx("trunk: the launch failed");
			} else {
				net_trunk_started(&monitor_trunk, pid, ctl,
				    now);
				monitor_out_take(&monitor_trunk_out,
				    &monitor_out_main, "trunk");
				warnx("trunk: started (pid %d) for %d ports",
				    (int)pid, live);
				/* Its bus, the compositor's end: no copy. */
				if (net_trunk_bus(&monitor_trunk,
				    cfg.bus_fd) != 0)
					monitor_trunk_kill("could not be "
					    "handed its bus");
			}
		}
		if (pid < 0) {
			net_trunk_start_failed(&monitor_trunk, now);
			monitor_trunk_capped();
		}
	}
	if (net_trunk_ctl_owed(&monitor_trunk, ports, taps, now) != 0)
		monitor_trunk_kill("stopped taking ports");
	if (net_trunk_chan_owed(&monitor_trunk, ports, reach) != 0)
		monitor_trunk_kill("could not be sent its ports on the sync "
		    "channel");
	monitor_link();
	due = startable ? net_trunk_due_ms(&monitor_trunk, live, now) :
	    NET_TRUNK_NOT_DUE;
	return (due < 1000 ? (int)due : 1000);
}

/*
 * The gfx VM's end, by the monitor (mon_gfxvm.h): its VMM and its slots'
 * vmm-gfx killed, said.  The reaps do the rest: every client's device
 * ends with its port, and its end pipe tells.
 */
static void
monitor_gfxvm_end(const char *why)
{
	if (monitor_gfxvm.pid == -1 || monitor_gfxvm.killed)
		return;
	warnx("gfx VM: %s; ended", why);
	mon_gfxvm_kill(&monitor_gfxvm);
}

/* Each slot's vmm-gfx, one not started, and the slot's pipes closed. */
static void
monitor_gfxvm_slots_kill(int y[GFXVM_SLOTS][3])
{
	int	i, k;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		mon_gfx_kill(&monitor_gfxvm.s[i].gfx);
		for (k = 0; k < 3; k++)
			if (y[i][k] >= 0) {
				(void)close(y[i][k]);
				y[i][k] = -1;
			}
	}
}

/*
 * The gfx VM's start (doc/design-gfx-vm.md, "Its start"): the role's
 * parent cgroup and its memory.max; each slot's vmm-gfx in dom0, -G nctx
 * -S on the display GPU's render node, its socket and frame channel of
 * the kind a VM's are -- end 0 the gfx VM's VMM's, taking descriptors;
 * end 1 vmm-gfx's, taking none --, and its end pipe; then the VMM, -W the
 * control socket's end that takes descriptors, the monitor's end taking
 * none, and the four slots as -Y.  The monitor keeps -W's other end and
 * the end pipes' read ends.  Any failure: what started killed, the wait.
 */
static void
monitor_gfxvm_start(uint64_t now)
{
	struct session_config	cfg;
	struct mon_gfx_gpu	gpu;
	char			node[64], errbuf[256], bad[SESSION_PATH_MAX];
	int			y[GFXVM_SLOTS][3], sv[2] = { -1, -1 };
	int			rs[2], fs[2], ep[2], i, k;
	pid_t			pid = -1;

	for (i = 0; i < GFXVM_SLOTS; i++)
		for (k = 0; k < 3; k++)
			y[i][k] = -1;
	bad[0] = '\0';
	errbuf[0] = '\0';
	if (monitor_trunk_vmm[0] == '\0' ||
	    !monitor_tree_bin_ok(monitor_trunk_vmm, bad, sizeof(bad))) {
		warnx("gfx VM: %s: %s is not trusted, or cannot be run",
		    monitor_trunk_vmm, bad);
		(void)strlcpy(errbuf, "no swm-vmm the monitor may run",
		    sizeof(errbuf));
		goto fail;
	}
	monitor_gfx_node(&gpu, node, sizeof(node));
	if (gpu.daemon == NULL || gpu.minor < 0) {
		(void)snprintf(errbuf, sizeof(errbuf), "%s",
		    gpu.daemon == NULL ? "no vmm-gfx the monitor may run" :
		    "no render node on the display GPU");
		goto fail;
	}
	if (session_gfxvm_parent(mon_gfxvm_parent_max()) != 0) {
		(void)snprintf(errbuf, sizeof(errbuf), "its parent cgroup: %s",
		    strerror(errno));
		goto fail;
	}
	for (i = 0; i < GFXVM_SLOTS; i++) {
		mon_gfx_init(&monitor_gfxvm.s[i].gfx);
		rs[0] = rs[1] = fs[0] = fs[1] = ep[0] = ep[1] = -1;
		if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, rs) != 0 ||
		    net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fs) != 0 ||
		    pipe2(ep, O_CLOEXEC) != 0)
			(void)snprintf(errbuf, sizeof(errbuf), "slot %d's "
			    "socket, frame channel or end pipe: %s", i + 1,
			    strerror(errno));
		else if (mon_gfxvm_slot_config(&cfg, i + 1, &gpu, rs[1], fs[1],
		    errbuf, sizeof(errbuf)) == 0) {
			if ((pid = monitor_launch(&cfg)) < 0)
				(void)snprintf(errbuf, sizeof(errbuf), "slot "
				    "%d's vmm-gfx: the launch failed", i + 1);
			else {
				monitor_gfxvm.s[i].gfx.pid = pid;
				monitor_gfxvm.s[i].gfx.cg = 1;
				monitor_gfxvm.s[i].gfx.end = ep[0];
				ep[0] = -1;
				monitor_out_take(&monitor_gfxvm_slot_out[i],
				    &monitor_out_gfx, cfg.name);
			}
		}
		/* vmm-gfx has its ends, or nobody does. */
		y[i][0] = rs[0];
		y[i][1] = fs[0];
		y[i][2] = ep[1];
		if (rs[1] >= 0)
			(void)close(rs[1]);
		if (fs[1] >= 0)
			(void)close(fs[1]);
		if (ep[0] >= 0)
			(void)close(ep[0]);
		if (!mon_gfx_busy(&monitor_gfxvm.s[i].gfx))
			goto fail;
	}
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv) != 0) {
		(void)snprintf(errbuf, sizeof(errbuf), "its control socket: %s",
		    strerror(errno));
		goto fail;
	}
	pid = -1;
	if (mon_gfxvm_config(&cfg, monitor_trunk_vmm, sv[1], y, errbuf,
	    sizeof(errbuf)) == 0 && session_vm_files_open(&cfg, errbuf,
	    sizeof(errbuf)) == 0) {
		if ((pid = monitor_launch(&cfg)) < 0)
			(void)snprintf(errbuf, sizeof(errbuf), "the launch "
			    "failed");
		session_vm_files_close(&cfg);
	}
	/* The VMM has its ends, or nobody does. */
	(void)close(sv[1]);
	for (i = 0; i < GFXVM_SLOTS; i++)
		for (k = 0; k < 3; k++) {
			(void)close(y[i][k]);
			y[i][k] = -1;
		}
	if (pid < 0) {
		(void)close(sv[0]);
		(void)session_gfxvm_cleanup(GFXVM_NAME);
		goto fail;
	}
	mon_gfxvm_started(&monitor_gfxvm, pid, sv[0], now);
	monitor_out_take(&monitor_gfxvm_out, &monitor_out_main, "gfx VM");
	warnx("gfx VM: started (pid %d), %d slots", (int)pid, GFXVM_SLOTS);
	return;
fail:
	warnx("gfx VM: not started: %s", errbuf);
	monitor_gfxvm_slots_kill(y);
	mon_gfxvm_start_failed(&monitor_gfxvm, now);
	if (mon_gfxvm_capped(&monitor_gfxvm))
		warnx("gfx VM: its restarts at the longest wait");
}

/*
 * The gfx VM, each pass of the loop (mon_gfxvm.h): the owed DELs; its end
 * when no slot is left; its start when due -- its row allowed, the shared
 * paths on, the monitor not ending.  The poll's wait: 1 s, sooner when a
 * start comes due.
 */
static int
monitor_gfxvm_tick(void)
{
	uint64_t	now = (uint64_t)monitor_now_ms(), due;
	int		allowed, owed[GFXVM_SLOTS], i;

	for (i = 0; i < GFXVM_SLOTS; i++)
		owed[i] = monitor_gfxvm.s[i].del;
	if (mon_gfxvm_dels(&monitor_gfxvm) != 0)
		monitor_gfxvm_end("failed a control DEL");
	/* A DEL taken: its slot's vmm-gfx back to the share of no client. */
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (owed[i] && !monitor_gfxvm.s[i].del &&
		    mon_gfx_busy(&monitor_gfxvm.s[i].gfx) &&
		    mon_gfxvm_slot_max(i + 1, GFXVM_SLOT_IDLE) != 0)
			warnx("gfx VM: slot %d's memory.max not written back",
			    i + 1);
	if (mon_gfxvm_end_due(&monitor_gfxvm))
		monitor_gfxvm_end("no slot left in it");
	allowed = !monitor_quit && monitor_hang_gate_ok &&
	    !monitor_hang_trip.tripped && gpu_gfxvm_allowed(&gpu_box);
	if (mon_gfxvm_due_ms(&monitor_gfxvm, allowed, now) == 0)
		monitor_gfxvm_start(now);
	due = mon_gfxvm_due_ms(&monitor_gfxvm, allowed, now);
	return (due < 1000 ? (int)due : 1000);
}

/*
 * A reaped pid, the gfx VM's: its VMM, every slot's vmm-gfx killed and
 * its cgroup gone; or a slot's vmm-gfx, that slot out, its cgroup gone.
 * 1 when it was one of them.
 */
static int
monitor_gfxvm_reaped(pid_t pid, int status)
{
	uint64_t	now = (uint64_t)monitor_now_ms();
	int		slot, c, i;

	if (mon_gfxvm_reaped(&monitor_gfxvm, pid, now)) {
		if (WIFSIGNALED(status))
			warnx("gfx VM: killed by signal %d", WTERMSIG(status));
		else
			warnx("gfx VM: exited %d", WEXITSTATUS(status));
		monitor_out_close(&monitor_gfxvm_out);
		for (i = 0; i < GFXVM_SLOTS; i++)
			mon_gfx_kill(&monitor_gfxvm.s[i].gfx);
		(void)session_gfxvm_cleanup(GFXVM_NAME);
		if (mon_gfxvm_capped(&monitor_gfxvm))
			warnx("gfx VM: its restarts at the longest wait");
		return (1);
	}
	c = -1;
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (monitor_gfxvm.s[i].gfx.pid == pid)
			c = monitor_gfxvm.s[i].client;
	if ((slot = mon_gfxvm_slot_reaped(&monitor_gfxvm, pid, now)) == 0)
		return (0);
	/* Its number its client's for a hang record after the reap. */
	if (c >= 0)
		mon_hang_grace_add(&monitor_hang_grace, (uint32_t)pid,
		    msessions[c].name, now);
	mon_hang_end_add(&monitor_hang_ends, now);
	if (WIFSIGNALED(status))
		warnx("gfx VM: slot %d's vmm-gfx killed by signal %d; the slot "
		    "is out", slot, WTERMSIG(status));
	else
		warnx("gfx VM: slot %d's vmm-gfx exited %d; the slot is out",
		    slot, WEXITSTATUS(status));
	monitor_out_close(&monitor_gfxvm_slot_out[slot - 1]);
	monitor_gfxvm.s[slot - 1].gfx.cg = 0;
	if (session_gfxvm_cleanup(mon_gfxvm_slot_name(slot)) != 0)
		warnx("gfx VM: slot %d's cgroup stays", slot);
	return (1);
}

/* The gfx VM for good, the monitor ending: each killed and reaped here. */
static void
monitor_gfxvm_stop(void)
{
	pid_t	pid;
	int	i;

	for (i = 0; i < GFXVM_SLOTS; i++)
		if ((pid = monitor_gfxvm.s[i].gfx.pid) > 0) {
			mon_gfx_kill(&monitor_gfxvm.s[i].gfx);
			(void)session_kill(pid, 0, 5000, NULL);
			(void)monitor_gfxvm_reaped(pid, 0);
		}
	if ((pid = monitor_gfxvm.pid) > 0) {
		mon_gfxvm_kill(&monitor_gfxvm);
		(void)session_kill(pid, 0, 5000, NULL);
		(void)monitor_gfxvm_reaped(pid, 0);
	}
}

/*
 * The screen's end, by the monitor (mon_screen.h): its VMM and its vmm-gfx
 * killed, said.  The reaps do the rest; swm-wl reads the end on its bus.
 */
static void
monitor_screen_end(const char *why)
{
	if (!mon_screen_running(&monitor_screen))
		return;
	warnx("screen: %s; ended", why);
	mon_screen_kill(&monitor_screen);
}

/*
 * The screen VM's start (doc/design-gfx-all-vm.md, "The screen VM"): its
 * VMM from the monitor's own tree on the signed screen image, its vmm-gfx
 * first on the display GPU's render node, with its frame and import
 * channels (mon_gfx_launch); then its three ends to the compositor on the
 * sync channel.  Any failure: what started killed, the wait.
 */
static void
monitor_screen_start(uint64_t now)
{
	struct session_config	cfg;
	struct mon_gfx_gpu	gpu;
	char			node[64], errbuf[256], bad[SESSION_PATH_MAX];
	uint32_t		alert;
	pid_t			pid = -1;
	int			fd[3];

	errbuf[0] = bad[0] = '\0';
	if (monitor_trunk_vmm[0] == '\0' ||
	    !monitor_tree_bin_ok(monitor_trunk_vmm, bad, sizeof(bad))) {
		warnx("screen: %s: %s is not trusted, or cannot be run",
		    monitor_trunk_vmm, bad);
		(void)strlcpy(errbuf, "no swm-vmm the monitor may run",
		    sizeof(errbuf));
		goto fail;
	}
	monitor_gfx_node(&gpu, node, sizeof(node));
	mon_gfx_init(&monitor_screen.gfx);
	if (mon_screen_config(&cfg, monitor_trunk_vmm, errbuf,
	    sizeof(errbuf)) != 0 || session_vm_files_open(&cfg, errbuf,
	    sizeof(errbuf)) != 0)
		goto fail;
	pid = mon_gfx_launch(&monitor_screen.gfx, &cfg, 0, &gpu,
	    monitor_launch, &alert);
	session_vm_files_close(&cfg);
	if (mon_gfx_busy(&monitor_screen.gfx))
		monitor_out_take(&monitor_screen_gfx_out, &monitor_out_gfx,
		    SCREEN_GFX_NAME);
	if (pid < 0) {
		(void)strlcpy(errbuf, "the launch failed", sizeof(errbuf));
		goto fail;
	}
	mon_screen_started(&monitor_screen, pid, now);
	monitor_out_take(&monitor_screen_out, &monitor_out_main, "screen");
	fd[0] = cfg.bus_fd;
	fd[1] = cfg.gfx_frame;
	fd[2] = cfg.gfx_import;
	if (mon_screen_ends(&monitor_screen, monitor_trunk.chan, fd) != 0) {
		monitor_screen_end("its ends did not reach the compositor");
		return;
	}
	warnx("screen: started (pid %d, vmm-gfx %d)", (int)pid,
	    (int)monitor_screen.gfx.pid);
	return;
fail:
	warnx("screen: not started: %s", errbuf);
	mon_gfx_kill(&monitor_screen.gfx);
	mon_screen_start_failed(&monitor_screen, now);
	if (mon_screen_capped(&monitor_screen))
		mon_async_raise(&monitor_alerts, ALERT_SCREEN_BACKOFF,
		    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE, now);
}

/*
 * The screen, each pass of the loop: its start when due -- the box can
 * start it (mon_screen_off: a display GPU on i915 with its render node,
 * the shared paths on, no trip), the monitor not ending.  A box that
 * cannot is said once a boot, the log's line and the band that names
 * why, and makes no start: no wait, no backoff band.  The poll's wait:
 * 1 s, sooner when a start comes due.
 */
static int
monitor_screen_tick(void)
{
	static int	render = -1, said;
	struct mon_gfx_gpu gpu;
	uint64_t	now = (uint64_t)monitor_now_ms(), due;
	uint32_t	off;
	char		node[64], why[sizeof(monitor_hang_book.why) + 64];
	int		on;

	/* The display GPU's render node, found once: it stays. */
	if (render == -1) {
		monitor_gfx_node(&gpu, node, sizeof(node));
		render = gpu.minor >= 0;
	}
	off = mon_screen_off(device_gpu_box(), render, monitor_hang_gate_ok,
	    monitor_hang_book.why, monitor_hang_trip.tripped, why,
	    sizeof(why));
	if (off != 0 && !said && !monitor_quit) {
		said = 1;
		warnx("screen: not started: %s; the desktop draws with the "
		    "CPU", why);
		/* The trip raised its own band; a dev run raises none. */
		if (off != MON_SCREEN_OFF_DEV && off != ALERT_GPU_HANGS_OFF)
			mon_async_raise(&monitor_alerts, off, ALERT_OBJ_NONE,
			    MON_ASYNC_NAME_NONE, now);
	}
	on = !monitor_quit && off == 0;
	if (mon_screen_due_ms(&monitor_screen, on, now) == 0)
		monitor_screen_start(now);
	due = mon_screen_due_ms(&monitor_screen, on, now);
	return (due < 1000 ? (int)due : 1000);
}

/*
 * A reaped pid, the screen's: its VMM, its vmm-gfx killed; or its
 * vmm-gfx, its VMM killed, its number the screen's for a hang record
 * after the reap.  Each end said and banded, once a start; each cgroup
 * gone.  1 when it was one of them.
 */
/*
 * An end of the screen: the sessions whose sources its last SCENEs held
 * counted (mon_screen_ended), each at its third end in a row named in a
 * band.  The next screen's SCENEs are its own.
 */
static void
monitor_screen_named(uint64_t now)
{
	uint64_t	named;
	int		i;

	named = mon_screen_ended(&monitor_screen, monitor_screen_in_scene);
	monitor_screen_in_scene = 0;
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if ((named & 1ULL << i) && msessions[i].active) {
			warnx("screen: session %s's windows were up at %d "
			    "ends in a row", msessions[i].name,
			    SCREEN_ENDS_NAMED);
			mon_async_raise(&monitor_alerts, ALERT_SCREEN_NAMED,
			    monitor_slot_tag(&msessions[i]), msessions[i].name,
			    now);
		}
}

static int
monitor_screen_reaped(pid_t pid, int status)
{
	uint64_t	now = (uint64_t)monitor_now_ms();
	int		vmm, ran;

	ran = mon_screen_running(&monitor_screen);
	if ((vmm = mon_screen_reaped(&monitor_screen, pid, now)) == 0 &&
	    !mon_screen_gfx_reaped(&monitor_screen, pid, now))
		return (0);
	if (WIFSIGNALED(status))
		warnx("screen: %s killed by signal %d", vmm ? "its VMM" :
		    "its vmm-gfx", WTERMSIG(status));
	else
		warnx("screen: %s exited %d", vmm ? "its VMM" : "its vmm-gfx",
		    WEXITSTATUS(status));
	if (vmm) {
		monitor_out_close(&monitor_screen_out);
		(void)session_cleanup(SCREEN_NAME);
		if (mon_screen_capped(&monitor_screen))
			mon_async_raise(&monitor_alerts, ALERT_SCREEN_BACKOFF,
			    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE, now);
	} else {
		mon_hang_grace_add(&monitor_hang_grace, (uint32_t)pid,
		    SCREEN_NAME, now);
		mon_hang_end_add(&monitor_hang_ends, now);
		monitor_out_close(&monitor_screen_gfx_out);
		monitor_screen.gfx.cg = 0;
		(void)session_gfx_cleanup(SCREEN_GFX_NAME);
	}
	if (vmm && ran && !monitor_quit)
		monitor_screen_named(now);
	/* After a trip it does not start again: the trip's band says so. */
	if (ran && !monitor_quit && !monitor_hang_trip.tripped)
		mon_async_raise(&monitor_alerts, ALERT_SCREEN_ENDED,
		    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE, now);
	return (1);
}

/* The screen for good, the monitor ending: each killed and reaped here. */
static void
monitor_screen_stop(void)
{
	pid_t	pid;

	if ((pid = monitor_screen.gfx.pid) > 0 &&
	    mon_gfx_busy(&monitor_screen.gfx)) {
		mon_gfx_kill(&monitor_screen.gfx);
		(void)session_kill(pid, 0, 5000, NULL);
		(void)monitor_screen_reaped(pid, 0);
	}
	if ((pid = monitor_screen.pid) > 0) {
		mon_screen_kill(&monitor_screen);
		(void)session_kill(pid, 0, 5000, NULL);
		(void)monitor_screen_reaped(pid, 0);
	}
}

/*
 * GPU hang blame's reader (doc/design-gpu-blame.md, "Where the records
 * come from"): /dev/kmsg for the monitor alone, read-only, non-blocking,
 * moved past the last record at the loop's start (decision 2): records
 * from before are not counted, no session ran then.  A reader that does
 * not open is said; blame then sees no hang.
 */
static void
monitor_hang_open(void)
{
	if ((monitor_hang_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK |
	    O_CLOEXEC)) < 0) {
		warn("gpu: the kernel log, for hang blame");
		return;
	}
	if (lseek(monitor_hang_fd, 0, SEEK_END) < 0) {
		warn("gpu: the kernel log's end, for hang blame");
		(void)close(monitor_hang_fd);
		monitor_hang_fd = -1;
	}
}

/*
 * The run-time gate (gpu_hang_gate), checks 1 to 6: at the loop's start,
 * after the reader, and again at each VM start on a shared path while it
 * holds; a failure turns the shared paths off for this boot, said once.
 */
static void
monitor_hang_gate(void)
{
	struct utsname	u;

	if (monitor_hang_fd < 0)
		(void)strlcpy(monitor_hang_book.why, "the kernel log is not "
		    "read", sizeof(monitor_hang_book.why));
	else if (uname(&u) != 0)
		(void)strlcpy(monitor_hang_book.why, "the kernel's release is "
		    "not read", sizeof(monitor_hang_book.why));
	else if (gpu_hang_gate("/sys", "/proc", u.release, &gpu_box,
	    monitor_hang_book.why, sizeof(monitor_hang_book.why))) {
		monitor_hang_gate_ok = 1;
		return;
	}
	warnx("gpu: shared paths off: %s", monitor_hang_book.why);
	monitor_hang_gate_ok = 0;
}

/* One hang into F9's book: its owner's count, the newest of the last. */
_Static_assert(MON_HANG_NOONE == HELPER_HANG_NOONE &&
    MON_HANG_VM == HELPER_HANG_VM &&
    MON_HANG_CONTAINER == HELPER_HANG_CONTAINER &&
    MON_HANG_DOM0 == HELPER_HANG_DOM0,
    "a hang's owner, as F9's record says it");

static void
monitor_hang_book_add(uint32_t kind, const char *name, uint64_t usec)
{
	struct helper_gpu_hangs	*b = &monitor_hang_book;

	if (kind > HELPER_HANG_DOM0)
		return;
	b->count[kind]++;
	memmove(&b->last[1], &b->last[0], (HELPER_HANGS_LAST - 1) *
	    sizeof(b->last[0]));
	memset(&b->last[0], 0, sizeof(b->last[0]));
	b->last[0].usec = usec;
	b->last[0].kind = kind;
	if (name != NULL)
		(void)strlcpy(b->last[0].name, name, sizeof(b->last[0].name));
	if (b->nlast < HELPER_HANGS_LAST)
		b->nlast++;
}

/* The kernel's time now, the records' clock, in microseconds. */
static uint64_t
monitor_kernel_usec(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

/*
 * The trip ("The trip"): its flag set for good, every live vmm-gfx
 * killed as a take kills one, ALERT_GPU_HANGS_OFF once.
 */
static void
monitor_hang_trip_now(const char *why)
{
	int	i;

	warnx("gpu: %s; every VM's shared path off until reboot", why);
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if (mon_gfx_busy(&msessions[i].gfx))
			mon_gfx_kill(&msessions[i].gfx);
	/* The gfx VM's slots are dom0 vmm-gfx on the shared paths too. */
	monitor_gfxvm_end("the shared paths are off");
	/* So is the screen's: dom0 draws with pixman (decision 12). */
	monitor_screen_end("the shared paths are off");
	mon_async_raise(&monitor_alerts, ALERT_GPU_HANGS_OFF, ALERT_OBJ_NONE,
	    MON_ASYNC_NAME_NONE, (uint64_t)monitor_now_ms());
}

/* A VM's hang, slot ms: its line, its band, its take. */
static void
monitor_hang_vm(struct monitor_session *ms, uint64_t usec)
{
	unsigned	minute;
	int		act, slot;

	act = mon_hang_count_vm(&ms->hangs, usec, &minute);
	monitor_hang_book_add(HELPER_HANG_VM, ms->name, usec);
	warnx("gpu: %s: GPU hang, %u in the last minute (VM)", ms->name,
	    minute);
	if (act & MON_HANG_DO_BAND)
		mon_async_raise(&monitor_alerts, ALERT_GPU_HANG,
		    monitor_slot_tag(ms), ms->name, (uint64_t)monitor_now_ms());
	if (act & MON_HANG_DO_TAKE) {
		warnx("gpu: %s: too many GPU hangs; vmm-gfx killed, the VM "
		    "runs on with no GPU", ms->name);
		/*
		 * A client of the gfx VM: its slot taken, the slot's vmm-gfx
		 * killed, the slot out until the next start (decision 9).
		 * Else the monitor's own kill: mon_gfx_judge raises no loss.
		 */
		if ((slot = mon_gfxvm_slot_of(&monitor_gfxvm,
		    (int)(ms - msessions))) != 0) {
			mon_gfxvm_take(&monitor_gfxvm, slot);
			/* Its device's end is the take's: no loss. */
			ms->gfx.killed = 1;
		} else
			mon_gfx_kill(&ms->gfx);
		mon_async_raise(&monitor_alerts, ALERT_GPU_TAKEN,
		    monitor_slot_tag(ms), ms->name, (uint64_t)monitor_now_ms());
	}
}

/*
 * The screen's hang (doc/design-gfx-all-vm.md, "Hangs"): counted as a
 * VM's, its line; a take ends the screen, which restarts with its wait
 * not reset (mon_screen.h).  One after its vmm-gfx's reap: its line.
 */
static void
monitor_hang_screen(uint64_t usec, int grace)
{
	unsigned	minute;
	int		act;

	monitor_hang_book_add(HELPER_HANG_VM, SCREEN_NAME, usec);
	if (grace) {
		warnx("gpu: screen: GPU hang after its vmm-gfx ended");
		return;
	}
	act = mon_hang_count_vm(&monitor_screen_hangs, usec, &minute);
	warnx("gpu: screen: GPU hang, %u in the last minute", minute);
	if (act & MON_HANG_DO_TAKE) {
		warnx("gpu: screen: too many GPU hangs; ended, restarted after "
		    "its wait");
		mon_screen_take(&monitor_screen);
	}
}

/* One hang the join gave: its owner at once, then what it does. */
static void
monitor_hang(const struct mon_hang_ev *ev)
{
	struct mon_hang_sess	s[MONITOR_MAX_SESSIONS];
	struct mon_hang_owner	o;
	unsigned		minute;
	char			pid[32];
	int			i;

	if (ev->what == MON_HANG_WEDGE) {
		if (mon_hang_count_wedge(&monitor_hang_trip)) {
			monitor_hang_wedged = 1;
			monitor_hang_trip_now("the GPU is wedged");
		}
		return;
	}
	/* The capture of a hang whose owner just ended: logged alone. */
	if (ev->pid == 0 && ev->kind == MON_HANG_H &&
	    mon_hang_end_take(&monitor_hang_ends, (uint64_t)monitor_now_ms())) {
		warnx("gpu: a GPU hang record with no pid after a vmm-gfx "
		    "ended; not counted");
		return;
	}
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		s[i].name = msessions[i].active ||
		    mon_gfx_busy(&msessions[i].gfx) ? msessions[i].name : NULL;
		s[i].vm = msessions[i].kind == SESSION_KIND_VM;
		s[i].live = msessions[i].active;
		s[i].gfx = mon_gfx_busy(&msessions[i].gfx) &&
		    msessions[i].gfx.pid > 0 ? (uint32_t)msessions[i].gfx.pid :
		    0;
		/* A client of the gfx VM: its slot's vmm-gfx is its own. */
		if ((s[i].gfxvm = mon_gfxvm_slot_of(&monitor_gfxvm, i)) != 0)
			s[i].gfx = mon_gfx_busy(&monitor_gfxvm.s[s[i].gfxvm -
			    1].gfx) ? (uint32_t)monitor_gfxvm.s[s[i].gfxvm -
			    1].gfx.pid : 0;
	}
	mon_hang_owner("/proc", ev->pid, s, MONITOR_MAX_SESSIONS,
	    mon_gfx_busy(&monitor_screen.gfx) && monitor_screen.gfx.pid > 0 ?
	    (uint32_t)monitor_screen.gfx.pid : 0, &monitor_hang_grace,
	    (uint64_t)monitor_now_ms(), &o);
	if (ev->kind == MON_HANG_F)
		monitor_hang_book.full++;
	if (ev->pid != 0)
		(void)snprintf(pid, sizeof(pid), "pid %u", ev->pid);
	else
		(void)strlcpy(pid, "no pid", sizeof(pid));
	switch (o.who) {
	case MON_HANG_SCREEN:
		monitor_hang_screen(ev->usec, o.grace);
		return;
	case MON_HANG_VM:
		if (o.grace) {
			monitor_hang_book_add(HELPER_HANG_VM, o.name, ev->usec);
			warnx("gpu: %s: GPU hang after its vmm-gfx ended (VM)",
			    o.name);
			return;
		}
		monitor_hang_vm(&msessions[o.slot], ev->usec);
		return;
	case MON_HANG_CONTAINER:
		monitor_hang_book_add(HELPER_HANG_CONTAINER, o.name, ev->usec);
		if (mon_hang_count_container(&msessions[o.slot].hangs,
		    ev->usec, &minute) & MON_HANG_DO_BAND)
			mon_async_raise(&monitor_alerts, ALERT_GPU_HANG,
			    monitor_slot_tag(&msessions[o.slot]), o.name,
			    (uint64_t)monitor_now_ms());
		warnx("gpu: %s: GPU hang, %u in the last minute (container)",
		    o.name, minute);
		return;
	default:
		break;
	}
	i = mon_hang_count_noone(&monitor_hang_trip, ev->usec, &minute);
	monitor_hang_book_add(o.who == MON_HANG_DOM0 ? HELPER_HANG_DOM0 :
	    HELPER_HANG_NOONE, NULL, ev->usec);
	if (o.who == MON_HANG_DOM0)
		warnx("gpu: dom0: GPU hang (%s), %u in the last minute named "
		    "no VM", pid, minute);
	else
		warnx("gpu: GPU hang of no session (%s), %u in the last "
		    "minute named no VM", pid, minute);
	if (i & MON_HANG_DO_TRIP)
		monitor_hang_trip_now("three GPU hangs in a minute named no "
		    "VM");
}

/* One record read: a hang record of the display GPU, joined. */
static void
monitor_hang_rec(const char *buf, size_t len, void *arg)
{
	struct mon_hang_rec	r;
	struct mon_hang_ev	ev[MON_HANG_EV_MAX];
	const struct gpu_fn	*d;
	size_t			n, i;

	(void)arg;
	/* A user's record, skipped before any parse. */
	if (!mon_hang_kernel(buf, len) || gpu_box.box != GPU_BOX_READ ||
	    gpu_box.disp < 0)
		return;
	d = &gpu_box.fn[gpu_box.disp];
	if (mon_hang_parse(buf, len, d->addr, d->drv, &r) == MON_HANG_NONE)
		return;
	if (r.kind == MON_HANG_BAD)
		warnx("gpu: a GPU hang record not understood");
	n = mon_hang_join(&monitor_hang_join, &r, ev);
	for (i = 0; i < n; i++)
		monitor_hang(&ev[i]);
}

/*
 * A pass of the reader: at most MON_HANG_PASS records, each lost run one
 * hang of no one (decision 9), then the joins whose window has ended.
 * Drained before the pass's session lines and before reap_sessions, so a
 * record lands before the reap of the vmm-gfx it names.
 */
static void
monitor_hang_pass(void)
{
	struct mon_hang_ev	ev[MON_HANG_WAIT_MAX];
	struct mon_hang_ev	lost_ev;
	unsigned		lost = 0, k;
	size_t			n, i;

	if (monitor_hang_fd < 0)
		return;
	if (mon_hang_drain(monitor_hang_fd, read, monitor_hang_rec, NULL,
	    &lost) < 0) {
		warn("gpu: the kernel log ended; hang blame reads no more");
		(void)close(monitor_hang_fd);
		monitor_hang_fd = -1;
	}
	for (k = 0; k < lost; k++) {
		monitor_hang_book.lost++;
		warnx("gpu: kernel records lost; counted as a GPU hang of no "
		    "session");
		memset(&lost_ev, 0, sizeof(lost_ev));
		lost_ev.what = MON_HANG_HANG;
		lost_ev.kind = MON_HANG_BAD;
		lost_ev.usec = monitor_kernel_usec();
		monitor_hang(&lost_ev);
	}
	n = mon_hang_expire(&monitor_hang_join, monitor_kernel_usec(), ev);
	for (i = 0; i < n; i++)
		monitor_hang(&ev[i]);
}

/*
 * The monitor's own descriptors in its poll set, pfd[0] to pfd[13]; then
 * each slot's VM end pipe, its output pipe and its vmm-gfx's.
 */
#define MONITOR_PFD_OWN	14
/*
 * Then the gfx VM's: its VMM's stderr, each slot's end pipe, each slot's
 * vmm-gfx's stderr.
 */
#define MONITOR_PFD_GFXVM	(MONITOR_PFD_OWN + 3 * MONITOR_MAX_SESSIONS)
/*
 * Then the screen's: its VMM's stderr, its vmm-gfx's end pipe and its
 * vmm-gfx's stderr.
 */
#define MONITOR_PFD_SCREEN	(MONITOR_PFD_GFXVM + 1 + 2 * GFXVM_SLOTS)
#define MONITOR_PFD_PLACE	(MONITOR_PFD_SCREEN + 3)	/* its VMM's */
#define MONITOR_PFD_N		(MONITOR_PFD_PLACE + 1)

/*
 * One pass of the sessions' output (mon_log.h): each pipe the poll found
 * ready read once, all of them together at most MON_LOG_PASS of lines;
 * the trunk's first, then the slots from where the last pass stopped, so
 * a full pass leaves no slot unread for good.  A pipe that hung up is
 * closed by its read.
 */
static void
monitor_out_pass(const struct pollfd *pfd)
{
	static int	next;
	size_t		pass = 0;
	uint64_t	now = (uint64_t)monitor_now_ms();
	int		i, j, k;

	if (pfd[9].fd >= 0 && pfd[9].revents != 0)
		(void)mon_log_read(&monitor_trunk_out, now, &pass,
		    monitor_out_line, NULL);
	k = MONITOR_PFD_GFXVM;
	if (pfd[k].fd >= 0 && pfd[k].revents != 0)
		(void)mon_log_read(&monitor_gfxvm_out, now, &pass,
		    monitor_out_line, NULL);
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (pfd[k + 1 + GFXVM_SLOTS + i].fd >= 0 &&
		    pfd[k + 1 + GFXVM_SLOTS + i].revents != 0)
			(void)mon_log_read(&monitor_gfxvm_slot_out[i], now,
			    &pass, monitor_out_line, NULL);
	k = MONITOR_PFD_SCREEN;
	if (pfd[k].fd >= 0 && pfd[k].revents != 0)
		(void)mon_log_read(&monitor_screen_out, now, &pass,
		    monitor_out_line, NULL);
	if (pfd[k + 2].fd >= 0 && pfd[k + 2].revents != 0)
		(void)mon_log_read(&monitor_screen_gfx_out, now, &pass,
		    monitor_out_line, NULL);
	k = MONITOR_PFD_PLACE;
	if (pfd[k].fd >= 0 && pfd[k].revents != 0)
		(void)mon_log_read(&monitor_place_out, now, &pass,
		    monitor_out_line, NULL);
	for (j = 0; j < MONITOR_MAX_SESSIONS; j++) {
		i = (next + j) % MONITOR_MAX_SESSIONS;
		k = MONITOR_PFD_OWN + MONITOR_MAX_SESSIONS + 2 * i;
		if (pfd[k].fd >= 0 && pfd[k].revents != 0)
			(void)mon_log_read(&msessions[i].out, now, &pass,
			    monitor_out_line, NULL);
		if (pfd[k + 1].fd >= 0 && pfd[k + 1].revents != 0)
			(void)mon_log_read(&msessions[i].gfx_out, now, &pass,
			    monitor_out_line, NULL);
	}
	next = (next + 1) % MONITOR_MAX_SESSIONS;
}

static void
monitor_loop(int ctl_fd, pid_t compositor_pid, int seat_fd, int chan_fd,
    int async_fd)
{
	struct sigaction	sa;
	/* The monitor's own, then each slot's pipes (MONITOR_PFD_N). */
	struct pollfd		pfd[MONITOR_PFD_N];
	struct helper_cmd	cmd;
	struct stat		st;
	long long		quit_deadline_ms, now_ms;
	int			nfds, quit_forwarded, seat_client;
	uint64_t		lnow;
	int			i, k;
	int			child_gone;	/* broke on compositor EOF/HUP */
	int			trunk_wait;	/* ms, monitor_trunk_tick */
	int			gfxvm_wait;	/* ms, monitor_gfxvm_tick */
	int			hand_wait;	/* ms, mon_scrub_tick */

	/*
	 * The floor, before any record: after monitor_disks_open mounted a
	 * crypt swmdata.
	 */
	monitor_time_boot();
	/*
	 * swmdata mounted: the log, as it comes; the boot before's crash,
	 * its alert.
	 */
	if (getpid() == 1 && monitor_time_dir != -1) {
		(void)monitor_boot_log_open(MONITOR_BOOT_LOG_DIR, "/dev/kmsg");
		if (monitor_crash_seen(MONITOR_BOOT_LOG_DIR)) {
			warnx("monitor: the boot before ended in a swm-wl "
			    "crash");
			mon_async_raise(&monitor_alerts, ALERT_DOM0_CRASH,
			    ALERT_OBJ_NONE, NULL, (uint64_t)monitor_now_ms());
		}
	}
	monitor_gpu_gate();
	monitor_gpu_dir_open();
	mon_gfxvm_init(&monitor_gfxvm);
	mon_log_init(&monitor_gfxvm_out);
	mon_screen_init(&monitor_screen);
	mon_log_init(&monitor_screen_out);
	mon_log_init(&monitor_screen_gfx_out);
	memset(&monitor_screen_hangs, 0, sizeof(monitor_screen_hangs));
	for (i = 0; i < GFXVM_SLOTS; i++)
		mon_log_init(&monitor_gfxvm_slot_out[i]);
	monitor_hang_open();
	monitor_hang_gate();
	seat_client = -1;

	/*
	 * Kernel uevents: relayed for the run with allow_hotplug=1, and for
	 * the box's init heard always -- a battery's or AC's change polls the
	 * battery at once -- relayed
	 * then only inside a window.  A failure loses hotplug and the event,
	 * not the monitor: the poll's timer stays.
	 */
	if ((privsep_allow_hotplug || monitor_time_init) &&
	    (uevent_fd = uevent_relay_open()) >= 0)
		warnx("monitor: kernel uevents heard%s", privsep_allow_hotplug ?
		    " and relayed (allow_hotplug=1)" : "");
	/* The boot's devices, every one, until it is in. */
	if (monitor_time_init)
		monitor_boot_until = privsep_allow_hotplug ?
		    monitor_now_ms() + MONITOR_BOOT_MS : MONITOR_BOOT_WAIT;

	/*
	 * The wired address: only when dom0.conf asks (dom0_net = dhcp), and
	 * only as PID 1, the appliance -- a dev run's monitor must never take
	 * the host's NIC or its resolver file.  The resolver file is written
	 * empty before any session can bind it.  An appliance with no address
	 * gives a nat VM no NIC (monitor_nat_nic): no tap, no forwarding in
	 * the dom0 (XXX move nat onto the switch); a dev run keeps
	 * the tap, as its host owns the NIC.
	 */
	monitor_dhcp_on = privsep_dhcp && getpid() == 1 &&
	    net_dhcp_init(&monitor_dhcp, NET_DHCP_RESOLV, "monitor") == 0;
	if (privsep_dhcp && getpid() == 1 && !monitor_dhcp_on)
		warnx("monitor: dom0_net = dhcp, but no DHCP client in this "
		    "build or no resolver file: no address");
	/* A net_dns that is not one address: no lease (fail closed). */
	if (monitor_dhcp_on && privsep_dns_bad) {
		warnx("monitor: dom0_net = dhcp, but net_dns is not one "
		    "address in this file: no address");
		monitor_dhcp_on = 0;
	}
	/*
	 * The nat clients' rules before any lease: out
	 * nowhere until one, then the masquerade out its NIC alone and its
	 * subnet dropped, set before its address (net_nat_lease_hook).  No
	 * rules, no address.
	 */
	if (monitor_dhcp_on && (net_nat_ensure(NET_TAP_PREFIX, NULL) != 0 ||
	    net_nat_lease(NET_TAP_PREFIX, "", 0, 0, 0, 0) != 0)) {
		warn("monitor: the nat clients' rules");
		monitor_dhcp_on = 0;
	}
	if (monitor_dhcp_on) {
		monitor_dhcp.apply = monitor_lease_apply;
		monitor_dhcp.apply_arg = NET_TAP_PREFIX;
	}
	monitor_nat_nic = getpid() != 1 || monitor_dhcp_on;
	monitor_dhcp_start_ms = monitor_now_ms();
	monitor_dhcp_next_ms = monitor_dhcp_start_ms;

	/*
	 * The net VM's trunk: its VMM from the monitor's own tree, and
	 * whether the stdio a VM is lent is a socket, which the trunk's VMM
	 * refuses (monitor_launch gives it /dev/null there).
	 */
	net_trunk_init(&monitor_trunk);
	monitor_trunk.chan = chan_fd;
	monitor_trunk_find();
	/*
	 * No slot has a vmm-gfx, nor an end pipe to poll, nor any launch
	 * an output pipe.
	 */
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		mon_gfx_init(&msessions[i].gfx);
		mon_log_init(&msessions[i].out);
		mon_log_init(&msessions[i].gfx_out);
	}
	mon_log_init(&monitor_trunk_out);
	/* The hand-off, on the box's held GPUs. */
	mon_scrub_init(&monitor_scrub, &monitor_scrub_ops, "/sys", "/dev");
	mon_log_init(&monitor_place_out);
	monitor_uplink_open();
	net_carrier_line_init(&monitor_carrier);
	monitor_stdout_sock = monitor_saved_stdout >= 0 &&
	    fstat(monitor_saved_stdout, &st) == 0 && S_ISSOCK(st.st_mode);
	monitor_stderr_sock = fstat(STDERR_FILENO, &st) == 0 &&
	    S_ISSOCK(st.st_mode);

	/*
	 * Take the console, if the launcher told us there is one.
	 * Everywhere else — ssh, headless tests, a session with no VT
	 * at all — this does nothing and switching stays refused.
	 */
	if (seat_fd >= 0 && seat_vt_setup() != -1) {
		struct sigaction	vsa;

		memset(&vsa, 0, sizeof(vsa));
		vsa.sa_handler = monitor_vt_relhandler;
		(void)sigaction(seat_vt_relsig(), &vsa, NULL);
		vsa.sa_handler = monitor_vt_acqhandler;
		(void)sigaction(seat_vt_acqsig(), &vsa, NULL);
	}

	/* SIGCHLD for session children — just interrupts poll(). */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = monitor_sigchld;
	sa.sa_flags = SA_NOCLDSTOP;
	(void)sigaction(SIGCHLD, &sa, NULL);

	/* SIGPIPE: compositor might close the socketpair. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	(void)sigaction(SIGPIPE, &sa, NULL);

	/* SIGTERM/SIGINT: orderly shutdown via the compositor. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = monitor_sigterm;
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGINT, &sa, NULL);

	monitor_child_pid = compositor_pid;
	quit_forwarded = 0;
	quit_deadline_ms = 0;
	child_gone = 0;

	for (;;) {
		if (monitor_quit) {
			now_ms = monitor_now_ms();
			if (!quit_forwarded) {
				quit_forwarded = 1;
				quit_deadline_ms = now_ms +
				    MONITOR_QUIT_DEADLINE_MS;
				if (monitor_child_pid > 0)
					(void)kill(monitor_child_pid,
					    SIGTERM);
			} else if (now_ms >= quit_deadline_ms) {
				warnx("monitor: compositor did not "
				    "shut down, killing sessions");
				if (monitor_child_pid > 0)
					(void)kill(monitor_child_pid,
					    SIGKILL);
				break;
			}
		}

		/*
		 * Always try to reap — cheap (non-blocking waitpid)
		 * and avoids the race where SIGCHLD arrives between
		 * flag check and reap.
		 */
		monitor_hang_pass();
		reap_sessions();
		monitor_points_tick();
		monitor_place_tick();	/* their copies to its place */
		/*
		 * The alerts: an ALERT_LOST while any are lost (mon_async.h);
		 * the async end is never polled.
		 */
		mon_async_pass(&monitor_alerts, (uint64_t)monitor_now_ms());

		pfd[0].fd = ctl_fd;
		pfd[0].events = POLLIN;
		pfd[0].revents = 0;
		/*
		 * The seat listener and its one client.  A negative fd
		 * makes poll(2) ignore the slot, which is how the
		 * client slot stays empty until the compositor
		 * connects, and how both vanish when the seat is not
		 * being served at all.
		 */
		pfd[1].fd = seat_fd;
		pfd[1].events = POLLIN;
		pfd[1].revents = 0;
		pfd[2].fd = seat_client;
		pfd[2].events = POLLIN;
		pfd[2].revents = 0;
		pfd[3].fd = uevent_fd;		/* -1 => poll ignores it */
		pfd[3].events = POLLIN;
		pfd[3].revents = 0;
		monitor_dhcp_tick();
		pfd[4].fd = monitor_dhcp.fd;	/* -1 => poll ignores it */
		pfd[4].events = POLLIN;
		pfd[4].revents = 0;

		/* The trunk: started, sent, and its end polled for room only
		 * while an ADD waits -- never for input (net_trunk.c). */
		trunk_wait = monitor_trunk_tick();
		/* A destroy's signals to VMs with a GPU, at their times. */
		monitor_vm_gpu_kills();
		/* The hand-off: one at a time, after the gate, never waited. */
		hand_wait = monitor_quit ? mon_scrub_step(&monitor_scrub, 0) :
		    mon_scrub_tick(&monitor_scrub, &gpu_box, 0);
		if (hand_wait < trunk_wait)
			trunk_wait = hand_wait;
		/* The gfx VM: its DELs, its end, its start (mon_gfxvm.h). */
		gfxvm_wait = monitor_gfxvm_tick();
		if (gfxvm_wait < trunk_wait)
			trunk_wait = gfxvm_wait;
		/* The screen VM: its start (mon_screen.h). */
		gfxvm_wait = monitor_screen_tick();
		if (gfxvm_wait < trunk_wait)
			trunk_wait = gfxvm_wait;
		monitor_time_floor(0);
		if (monitor_time_init)	/* the battery, the box's init's */
			(void)monitor_battery("/sys", monitor_now_ms());
		(void)monitor_fans("/sys", monitor_now_ms(),
		    &monitor_fan_status);
		/*
		 * The boot is in: with allow_hotplug=0 USB authorization
		 * off, every USB device stamped; said either way.
		 */
		if (monitor_boot_until != 0 &&
		    monitor_now_ms() >= monitor_boot_until) {
			monitor_boot_until = 0;
			if (privsep_allow_hotplug)
				warnx("monitor: the boot's devices are in; "
				    "runtime hotplug allowed (allow_hotplug=1)");
			else
				warnx("monitor: the boot's devices are in; "
				    "runtime hotplug refused (allow_hotplug=0)%s",
				    device_shut("/sys") == 0 ? "" :
				    ", USB authorization not all off");
		}
		pfd[5].fd = net_trunk_wants_write(&monitor_trunk) ?
		    monitor_trunk.ctl : -1;
		pfd[5].events = POLLOUT;
		pfd[5].revents = 0;
		/* The sync channel: what the compositor relays wakes the
		 * loop, whose tick reads it; room, while a record waits. */
		pfd[6].fd = monitor_trunk.chan;
		pfd[6].events = POLLIN |
		    (net_trunk_chan_wants_write(&monitor_trunk) ? POLLOUT : 0);
		pfd[6].revents = 0;
		/* An uplink's take: the child's answer. */
		pfd[7].fd = monitor_take.ch;
		pfd[7].events = POLLIN;
		pfd[7].revents = 0;
		/* The kernel log's new records, for the log on swmdata. */
		pfd[8].fd = monitor_kmsg_fd;	/* -1 => poll ignores it */
		pfd[8].events = POLLIN;
		pfd[8].revents = 0;
		/* The kernel log, for hang blame (monitor_hang_pass). */
		pfd[10].fd = monitor_hang_fd;	/* -1 => poll ignores it */
		pfd[10].events = POLLIN;
		pfd[10].revents = 0;
		/* The hand-off: its child's answer.  12 and 13 not used. */
		pfd[11].fd = mon_scrub_ch(&monitor_scrub);
		pfd[11].events = POLLIN;
		pfd[11].revents = 0;
		pfd[12].fd = pfd[13].fd = -1;
		pfd[12].revents = pfd[13].revents = 0;
		/*
		 * Each VM's end pipe, any event its end (mon_gfx.h); never
		 * read.  At most one wake a VM: its first event closes it.
		 */
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
			pfd[MONITOR_PFD_OWN + i].fd = msessions[i].gfx.end;
			pfd[MONITOR_PFD_OWN + i].events = POLLIN;
			pfd[MONITOR_PFD_OWN + i].revents = 0;
		}
		/*
		 * Each launch's output pipe (mon_log.h), the trunk's too: read
		 * after the poll, a pass at most MON_LOG_PASS of lines; one
		 * whose budget is spent not polled until it comes back.
		 */
		lnow = (uint64_t)monitor_now_ms();
		pfd[9].fd = mon_log_wants(&monitor_trunk_out, lnow) ?
		    monitor_trunk_out.fd : -1;
		pfd[9].events = POLLIN;
		pfd[9].revents = 0;
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
			k = MONITOR_PFD_OWN + MONITOR_MAX_SESSIONS + 2 * i;
			pfd[k].fd = mon_log_wants(&msessions[i].out, lnow) ?
			    msessions[i].out.fd : -1;
			pfd[k].events = POLLIN;
			pfd[k].revents = 0;
			pfd[k + 1].fd = mon_log_wants(&msessions[i].gfx_out,
			    lnow) ? msessions[i].gfx_out.fd : -1;
			pfd[k + 1].events = POLLIN;
			pfd[k + 1].revents = 0;
		}

		/*
		 * The gfx VM's: its VMM's stderr, each slot's end pipe (any
		 * event the slot's device's end, never read), each slot's
		 * vmm-gfx's stderr.
		 */
		k = MONITOR_PFD_GFXVM;
		pfd[k].fd = mon_log_wants(&monitor_gfxvm_out, lnow) ?
		    monitor_gfxvm_out.fd : -1;
		pfd[k].events = POLLIN;
		pfd[k].revents = 0;
		for (i = 0; i < GFXVM_SLOTS; i++) {
			pfd[k + 1 + i].fd = monitor_gfxvm.s[i].gfx.end;
			pfd[k + 1 + i].events = POLLIN;
			pfd[k + 1 + i].revents = 0;
			pfd[k + 1 + GFXVM_SLOTS + i].fd = mon_log_wants(
			    &monitor_gfxvm_slot_out[i], lnow) ?
			    monitor_gfxvm_slot_out[i].fd : -1;
			pfd[k + 1 + GFXVM_SLOTS + i].events = POLLIN;
			pfd[k + 1 + GFXVM_SLOTS + i].revents = 0;
		}
		k = MONITOR_PFD_SCREEN;
		pfd[k].fd = mon_log_wants(&monitor_screen_out, lnow) ?
		    monitor_screen_out.fd : -1;
		pfd[k + 1].fd = monitor_screen.gfx.end;
		pfd[k + 2].fd = mon_log_wants(&monitor_screen_gfx_out, lnow) ?
		    monitor_screen_gfx_out.fd : -1;
		for (i = 0; i < 3; i++) {
			pfd[k + i].events = POLLIN;
			pfd[k + i].revents = 0;
		}
		/* The backup VM's VMM's stderr. */
		k = MONITOR_PFD_PLACE;
		pfd[k].fd = mon_log_wants(&monitor_place_out, lnow) ?
		    monitor_place_out.fd : -1;
		pfd[k].events = POLLIN;
		pfd[k].revents = 0;

		/* 1 s for SIGCHLD; sooner when a trunk is due to start. */
		nfds = poll(pfd, MONITOR_PFD_N,
		    trunk_wait);
		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			break;	/* poll error */
		}
		if (nfds == 0)
			continue;

		/*
		 * A VM's GPU device ended, or its VMM did: vmm-gfx killed,
		 * the pipe closed unread.  The reap judges the alert.
		 */
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
			if (pfd[MONITOR_PFD_OWN + i].fd >= 0 &&
			    pfd[MONITOR_PFD_OWN + i].revents != 0) {
				/* A client of the gfx VM has no vmm-gfx. */
				if (msessions[i].gfx.pid == -1) {
					warnx("gpu: %s: the GPU device ended",
					    msessions[i].name);
					mon_gfx_client_end(&msessions[i].gfx,
					    (uint64_t)monitor_now_ms());
					continue;
				}
				warnx("gpu: %s: the GPU device ended; vmm-gfx "
				    "killed", msessions[i].name);
				mon_gfx_end_event(&msessions[i].gfx);
			}
		/* A gfx VM slot's device ended: its vmm-gfx killed. */
		for (i = 0; i < GFXVM_SLOTS; i++)
			if (pfd[MONITOR_PFD_GFXVM + 1 + i].fd >= 0 &&
			    pfd[MONITOR_PFD_GFXVM + 1 + i].revents != 0) {
				warnx("gfx VM: slot %d's device ended; its "
				    "vmm-gfx killed", i + 1);
				mon_gfx_end_event(&monitor_gfxvm.s[i].gfx);
			}
		/* The screen's device ended: its vmm-gfx killed. */
		if (pfd[MONITOR_PFD_SCREEN + 1].fd >= 0 &&
		    pfd[MONITOR_PFD_SCREEN + 1].revents != 0) {
			warnx("screen: its device ended; its vmm-gfx killed");
			mon_gfx_end_event(&monitor_screen.gfx);
		}

		/* Hang records before the pass's session lines (decision 2). */
		monitor_hang_pass();

		/* The sessions' output, a pass's worth (monitor_out_pass). */
		monitor_out_pass(pfd);

		/*
		 * The kernel asked for the console and is holding the
		 * switch open until it hears back.  Answer before any
		 * other work: everything else can wait a loop, and a
		 * user pressing Ctrl-Alt-F1 cannot.
		 */
		if (monitor_vt_release) {
			monitor_vt_release = 0;
			seat_vt_release(seat_client);
		}
		/*
		 * A VT's return: the seat enabled, libinput adds every device
		 * again, and each taken at boot comes back, its stamp checked
		 * inside the window opened here first.
		 */
		if (monitor_vt_acquire) {
			monitor_vt_acquire = 0;
			uevent_wake_until = monitor_now_ms() + MONITOR_WAKE_MS;
			seat_vt_acquire(seat_client);
		}

		/* Re-broadcast kernel uevents to the compositor's hotplug
		 * monitor (allow_hotplug=1, or a wake's window). */
		if (uevent_fd >= 0 && (pfd[3].revents & POLLIN))
			uevent_relay_pump();

		/* The kernel log's new records, appended to its log. */
		if (pfd[8].fd >= 0 && (pfd[8].revents & (POLLIN | POLLERR)))
			monitor_boot_log_more(0);

		/*
		 * The trunk's control end hung up while an ADD waited: the
		 * VMM closed it and lives on, and would take no port again.
		 * Kill it; the reap starts the next.
		 */
		if (pfd[5].fd >= 0 && (pfd[5].revents & (POLLHUP | POLLERR)))
			monitor_trunk_kill("hung up its control end");

		if (pfd[7].fd >= 0 && pfd[7].revents != 0)
			monitor_uplink_took(1, (uint64_t)monitor_now_ms());

		/* The hand-off's child answered. */
		if (pfd[11].fd >= 0 && pfd[11].revents != 0)
			(void)mon_scrub_step(&monitor_scrub, 1);

		/* A lease from the DHCP engine, or its end. */
		if (monitor_dhcp.fd >= 0 && pfd[4].revents != 0) {
			if (net_dhcp_dispatch(&monitor_dhcp) != 0)
				monitor_dhcp_ended();
			else if (monitor_dhcp.bound)
				monitor_dhcp_fails = 0;
			else
				monitor_dns_drop();	/* lost */
		}

		/*
		 * One client at a time: the compositor.  A second
		 * connection is refused by closing it rather than by
		 * queueing, so a stranger cannot sit in the backlog
		 * waiting for the real client to die.
		 */
		if (seat_fd >= 0 && (pfd[1].revents & POLLIN)) {
			int	newfd = seat_server_accept(seat_fd,
				    monitor_child_pid);

			if (newfd >= 0) {
				if (seat_client >= 0)
					(void)close(newfd);
				else
					seat_client = newfd;
			}
		}

		if (seat_client >= 0 && (pfd[2].revents & (POLLIN | POLLHUP))) {
			/*
			 * Bounded by the socket's receive timeout, so a
			 * half-sent message costs the monitor a stall
			 * and not its life.  Session work waits behind
			 * it; that is the price of one loop, and the
			 * reason the timeout is short.
			 */
			if (seat_server_dispatch(seat_client) != 0) {
				(void)close(seat_client);
				seat_client = -1;
				seat_server_reset();
			}
		}

		if (!(pfd[0].revents & (POLLIN | POLLHUP)))
			continue;

		/*
		 * Check POLLIN first — on Linux, POLLIN and POLLHUP
		 * can arrive simultaneously.  Read pending data before
		 * checking for hangup, so the last message is not lost.
		 */
		if (pfd[0].revents & POLLIN) {
			/* Read command header. */
			if (readn(ctl_fd, &cmd, sizeof(cmd)) != 0) {
				/* EOF — compositor closed its end. */
				child_gone = 1;
				kill_all_sessions();
				break;
			}

			if (cmd.magic != HELPER_MAGIC_REQ) {
				warnx("monitor: bad command magic: 0x%08x",
				    cmd.magic);
				goto fatal;
			}

			if (cmd.version != HELPER_VERSION) {
				warnx("monitor: bad command version: %u",
				    cmd.version);
				goto fatal;
			}

			switch (cmd.op) {
			case HELPER_OP_CREATE:
				if (handle_create(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_DESTROY:
				if (handle_destroy(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_LOG_TAIL:
				if (handle_log_tail(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_NET_STATUS:
				if (handle_net_status(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_FAN_STATUS:
				if (handle_fan_status(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_FW_STATUS:
				if (handle_fw_status(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_GPU_STATUS:
				if (handle_gpu_status(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_DISK_STATUS:
				if (handle_disk_status(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_DEVICE:
				if (handle_device(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_SCREEN_SCENE:
				if (handle_screen_scene(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_GPU_APPROVE:
				if (handle_gpu_approve(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_TM_STATUS:
				if (handle_tm_status(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_SETTINGS:
				if (handle_settings(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_TM_SET:
				if (handle_tm_set(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_SLEEP:
				if (handle_sleep(ctl_fd) != 0)
					goto fatal;
				break;
			case HELPER_OP_SCREEN_VERIFY:
				if (handle_screen_verify(ctl_fd) != 0)
					goto fatal;
				break;
			default:
				warnx("monitor: unknown op: %u", cmd.op);
				goto fatal;
			}
		} else if (pfd[0].revents & (POLLHUP | POLLERR)) {
			/* Compositor died — kill all sessions and exit. */
			child_gone = 1;
			kill_all_sessions();
			break;
		}
		continue;

	fatal:
		/*
		 * Protocol error — stream is desynced and cannot be
		 * recovered.  Kill all sessions and exit.  This matches
		 * OpenSSH's model where any framing violation is fatal.
		 */
		warnx("monitor: protocol error, killing all sessions");
		kill_all_sessions();
		break;
	}

	if (uevent_fd >= 0)
		(void)close(uevent_fd);
	net_dhcp_stop(&monitor_dhcp);

	/*
	 * If we broke on the compositor's EOF/HUP before reap_sessions()
	 * saw it, reap it now so its poweroff request (if any) is recorded.
	 * ONLY on those exits: EOF/HUP means it closed the socket, i.e. it
	 * is exiting, so this blocking waitpid is bounded.  On the fatal
	 * (protocol-error) exit the compositor may still be alive; blocking
	 * on it here would hang the monitor and rob PR_SET_PDEATHSIG of the
	 * chance to take the child down when we _exit.  So skip it there.
	 */
	if (child_gone && monitor_child_pid > 0) {
		int	status;

		if (waitpid(monitor_child_pid, &status, 0) == monitor_child_pid)
			note_compositor_exit(status);
	}

	/*
	 * Belt-and-suspenders: kill any remaining sessions on every
	 * exit path.  Harmless if already called — second pass finds
	 * all sessions inactive and does nothing.
	 */
	kill_all_sessions();

	/*
	 * Take the seat down with us.  Startup unlinks a stale socket
	 * so a leftover is survivable, but a root-created node
	 * outliving the process that answered on it is the kind of
	 * litter that later reads as a running service.
	 */
	if (seat_client >= 0)
		(void)close(seat_client);
	seat_vt_teardown();
	seat_server_reset();
	if (seat_fd >= 0) {
		(void)close(seat_fd);
		(void)unlink(SEAT_SOCK_PATH);
		(void)rmdir(SEAT_SOCK_DIR);
	}

	(void)close(ctl_fd);

	/*
	 * Scrub the world master before the box goes down.  This is the real
	 * exit tail -- monitor_loop never returns to its caller -- so the wipe
	 * MUST be here to run on every path below: poweroff, PID-1 reboot, and
	 * _exit.  On a warm reboot DRAM is not cleared by firmware, so leaving
	 * the 32-byte master resident is a remanence hole; monitor_keys_clear
	 * closes it.
	 */
	monitor_keys_clear();

	/* The clock's floor, and the dom0's log, on swmdata. */
	monitor_time_floor(1);
	if (monitor_time_dir != -1)
		(void)close(monitor_time_dir);	/* else swmdata stays busy */
	monitor_time_dir = -1;
	if (monitor_gpu_dir != -1)
		(void)close(monitor_gpu_dir);	/* on swmdata too */
	monitor_gpu_dir = -1;
	monitor_boot_log_more(1);

	/*
	 * The sessions are down: unmount the share and the crypt disks
	 * cleanly and tear their mappings down, so the filesystem is
	 * consistent at power-off (no log replay needed) and no decrypted
	 * mapping outlives the monitor.
	 */
	sync();
	monitor_swap_close();
	monitor_kernels_close();
	monitor_share_close();
	while (monitor_ndisks > 0) {
		monitor_ndisks--;
		if (umount2(monitor_disk_mnt[monitor_ndisks], 0) != 0)
			warn("monitor: umount %s",
			    monitor_disk_mnt[monitor_ndisks]);
		(void)dmcrypt_close(&monitor_disks[monitor_ndisks]);
	}

	/*
	 * dom0 power button: the compositor asked for poweroff.  Sessions
	 * and seat are down, so shut the box down -- as PID 1 alone
	 * (privsep_power_off).  Only returns on failure or off PID 1, then
	 * falls through below.
	 */
	if (monitor_poweroff)
		privsep_power_off();

	/*
	 * On the dom0 appliance the monitor IS PID 1 (swm-wl is /init) and
	 * nothing supervises it -- there is no runit here.  An _exit(0) from
	 * PID 1 panics the kernel ("Attempted to kill init"), and the signed
	 * cmdline carries panic=... only as a backstop, so a wedged box helps
	 * no one.  When we are PID 1, REBOOT on any unexpected compositor exit:
	 * the appliance recovers by restarting rather than hanging.  reboot()
	 * returns only on failure, then we fall through to _exit.
	 */
	if (getpid() == 1)
		reboot(RB_AUTOBOOT);

	_exit(0);
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

int
privsep_init(void)
{
	const char	*env_uid, *env_gid;
	struct passwd	*pw;
	uid_t		 ruid, euid;
	gid_t		 rgid;
	int		 seat_fd;
	pid_t		 pid;
	int		 sv[2], nv[2], av[2];

	euid = geteuid();

	/* Not root — no privsep, no monitor. */
	if (euid != 0) {
		privsep_monitor_fd = -1;
		return (0);
	}

	ruid = getuid();
	rgid = getgid();

	/*
	 * Determine the user identity to drop to.
	 *
	 * If ruid != 0 (setuid binary), use the real uid/gid.
	 *
	 * If ruid == 0 (sudo or root login), check SUDO_UID/SUDO_GID.
	 * sudo(8) sets these to the invoking user's identity.
	 * Without them we have no identity to drop to — refuse.
	 */
	if (ruid == 0) {
		unsigned long	val;
		char		*ep;

		env_uid = getenv("SUDO_UID");
		env_gid = getenv("SUDO_GID");
		if (env_uid == NULL || env_gid == NULL) {
			warnx("privsep: running as root with no SUDO_UID/"
			    "SUDO_GID; start via sudo, not as root");
			return (-1);
		}

		errno = 0;
		val = strtoul(env_uid, &ep, 10);
		if (*ep != '\0' || errno != 0 || val == 0 ||
		    val > (unsigned long)UINT32_MAX) {
			warnx("privsep: invalid SUDO_UID: %s", env_uid);
			return (-1);
		}
		ruid = (uid_t)val;

		errno = 0;
		val = strtoul(env_gid, &ep, 10);
		if (*ep != '\0' || errno != 0 ||
		    val > (unsigned long)UINT32_MAX) {
			warnx("privsep: invalid SUDO_GID: %s", env_gid);
			return (-1);
		}
		rgid = (gid_t)val;

		if (rgid == 0) {
			warnx("privsep: SUDO_GID is 0; "
			    "cannot drop to gid 0");
			return (-1);
		}

		/* Verify uid maps to a real user. */
		if (getpwuid(ruid) == NULL) {
			warnx("privsep: SUDO_UID %u does not map "
			    "to a user", (unsigned)ruid);
			return (-1);
		}
	}

	/*
	 * sudo(8) with env_reset (the default) strips XDG_RUNTIME_DIR
	 * and resets HOME to /root.  After privdrop the compositor runs
	 * as the user but with root's HOME — config, fonts, everything
	 * goes to the wrong place.  We do not set env vars; just warn
	 * so the user knows what to pass.
	 */
	if (getenv("XDG_RUNTIME_DIR") == NULL)
		warnx("privsep: XDG_RUNTIME_DIR not set; "
		    "use 'sudo -E' or pass it explicitly");

	/* Check HOME mismatch separately; scoped for pw/home locals. */
	{
		const char	*home;

		home = getenv("HOME");
		pw = getpwuid(ruid);
		if (pw != NULL && home != NULL &&
		    strcmp(home, pw->pw_dir) != 0)
			warnx("privsep: HOME=%s but user home is %s; "
			    "use 'sudo -E' or 'sudo HOME=%s ...'",
			    home, pw->pw_dir, pw->pw_dir);
	}

	/*
	 * Save compositor identity for monitor-side enforcement.
	 * The monitor forces these on every CREATE request — the
	 * unprivileged compositor must not choose exec identity.
	 */
	monitor_compositor_uid = ruid;
	monitor_compositor_gid = rgid;

	/* Control socketpair for monitor ↔ compositor. */
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("privsep: socketpair");
		return (-1);
	}

	/*
	 * The sync channel (mon_sync.h), beside it: the monitor's port plan
	 * for the net VM's trunk, relayed by the compositor.  Without it
	 * privsep does not start, as without the helper wire: a kernel
	 * before 6.16 cannot make the monitor's end refuse descriptors, and
	 * 6.16 is the floor (doc/open-questions.html #open-chan).
	 */
	if (mon_sync_pair(nv) != 0) {
		warn("privsep: no sync channel%s", errno == ENOPROTOOPT ?
		    " (SO_PASSRIGHTS needs Linux 6.16)" : "");
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-1);
	}

	/*
	 * The async channel (mon_async.h): the alerts, which a loss leaves
	 * nothing wrong by.  One way: the monitor shuts its own end for
	 * reading.  Without it privsep does not start either.
	 */
	if (mon_async_pair(av) != 0) {
		warn("privsep: no async channel");
		(void)close(sv[0]);
		(void)close(sv[1]);
		(void)close(nv[0]);
		(void)close(nv[1]);
		return (-1);
	}

	/*
	 * The seat listener has to exist before the compositor does.
	 * The child connects as soon as wlroots reaches libseat, and
	 * a listener created after the fork is a race the child loses
	 * on a fast machine.
	 *
	 * Failure here is not fatal.  Sessions do not need a seat, and
	 * a compositor pointed at a socket that never appears learns
	 * so from libseat with a better message than we could give.
	 */
	seat_fd = seat_server_listen(ruid, rgid);
	if (seat_fd == -1)
		warn("privsep: seat listener");

	pid = fork();
	if (pid < 0) {
		warn("privsep: fork");
		if (seat_fd >= 0)
			(void)close(seat_fd);
		(void)close(sv[0]);
		(void)close(sv[1]);
		(void)close(nv[0]);
		(void)close(nv[1]);
		(void)close(av[0]);
		(void)close(av[1]);
		return (-1);
	}

	if (pid > 0) {
		/*
		 * Parent: session monitor.  Stays root.
		 * Close compositor's end, enter monitor loop.
		 * Never returns.
		 */
		(void)close(sv[0]);
		(void)close(nv[1]);
		(void)close(av[1]);
		/*
		 * The sweep before monitor_disks_open: the mappings it
		 * makes keep their fds (struct dmcrypt), and a sweep after
		 * would close them, so a mapping's close at the end would
		 * close whatever had their numbers since.
		 */
		monitor_close_fds(sv[1], seat_fd, nv[0], av[0]);
		/*
		 * Die when the launcher dies.  The monitor is root and
		 * holds the sessions; orphaned, it would keep them and
		 * the compositor child alive with no one to reach them.
		 * SIGTERM so monitor_loop's handler tears the sessions
		 * down; the compositor child, which arms its own
		 * PR_SET_PDEATHSIG, follows when this exits.
		 */
		if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0)
			warn("privsep: PR_SET_PDEATHSIG");
		/*
		 * The monitor holds the world master for the box's life, so it
		 * must never be core-dumpable or ptrace-able: it stays root (a
		 * privdrop would clear dumpable for free, but the monitor never
		 * drops), so set it explicitly.  PR_SET_DUMPABLE(0) also blocks
		 * ptrace of the secret-holder.  Do this BEFORE reading the master.
		 */
		if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
			warn("privsep: PR_SET_DUMPABLE");
		{
			struct rlimit	rl = { 0, 0 };

			if (setrlimit(RLIMIT_CORE, &rl) != 0)
				warn("privsep: RLIMIT_CORE");
		}
		/*
		 * M7 Design A: read the world master from the stub's boot handoff
		 * HERE -- in the root monitor, AFTER the fork, so the compositor
		 * child never inherits it -- and destroy the handoff file.  A
		 * missing handoff is not fatal (encrypted sessions then refuse);
		 * the monitor holds the master for the box's life and derives each
		 * session's image key itself.
		 *
		 * The child cannot read the file meanwhile.  The kernel made
		 * it 0400 root.  Until its privdrop the child opens only the
		 * passwd and group databases: getpwuid, initgroups, setgid,
		 * setuid to a non-zero uid (privsep_init refuses uid 0),
		 * which clears every capability, then a check that the drop
		 * stuck.
		 *
		 * Only as PID 1, the dom0 appliance (as swm-wl gates its init
		 * bringup): a dev run under a shell is not the boot, and a
		 * /swm-handoff on that host is none of its business.
		 */
		if (getpid() == 1)
			(void)monitor_keys_load(KEYS_HANDOFF_PATH);
		monitor_mark(nv[0]);
		/*
		 * The alerts' end first: a disk line monitor_disks_open
		 * cannot open is raised on it (monitor_disk_alert).
		 */
		mon_async_init(&monitor_alerts, av[0]);
		monitor_disks_open(nv[0]);	/* layer 1: swmdata */
		/* The async end as it stands: -1 if the compositor went. */
		monitor_loop(sv[1], pid, seat_fd, nv[0], monitor_alerts.fd);
		/* NOTREACHED (monitor_loop scrubs the master + _exit/reboots). */
		_exit(0);
	}

	/*
	 * Child: compositor.  Drop privileges unconditionally.
	 */
	(void)close(sv[1]);
	if (seat_fd >= 0)
		(void)close(seat_fd);
	(void)close(nv[0]);
	(void)close(av[0]);
	/* Their failures below end the compositor. */
	privsep_sync_fd = nv[1];
	privsep_async_fd = av[1];

	/*
	 * The compositor runs as the user, so it gets the user's login
	 * groups — no more, and no less.  Clearing them instead looks
	 * safer and is not: it drops below what a login shell for the
	 * same uid already has, and takes the device groups with it.
	 * seatd's socket is root:_seatd, so a groupless compositor
	 * cannot open a seat, and libseat reports that four frames
	 * later as "Failed to start a DRM session" — a graphics error
	 * for a credentials bug.  Same shape as the VMM losing kvm.
	 *
	 * The session children are the opposite case and stay
	 * groupless: they are isolated workloads, not the user.
	 */
	pw = getpwuid(ruid);
	if (pw != NULL) {
		if (initgroups(pw->pw_name, rgid) != 0) {
			warn("privsep: initgroups(%s)", pw->pw_name);
			(void)close(sv[0]);
			return (-1);
		}
	} else if (setgroups(0, NULL) != 0) {
		warn("privsep: setgroups");
		(void)close(sv[0]);
		return (-1);
	}
	if (setgid(rgid) != 0) {
		warn("privsep: setgid(%d)", (int)rgid);
		(void)close(sv[0]);
		return (-1);
	}
	if (setuid(ruid) != 0) {
		warn("privsep: setuid(%d)", (int)ruid);
		(void)close(sv[0]);
		return (-1);
	}

	/* Verify the drop stuck. */
	if (geteuid() != ruid || getegid() != rgid) {
		warnx("privsep: privdrop verification failed "
		    "(euid=%d egid=%d, expected uid=%d gid=%d)",
		    (int)geteuid(), (int)getegid(),
		    (int)ruid, (int)rgid);
		(void)close(sv[0]);
		return (-1);
	}
	/*
	 * Not dumpable by its own call, whatever the suid_dumpable sysctl
	 * says: the compositor's table holds the display's master file,
	 * which raises GPU priority (doc/design-dom0-priority.md, Rule 5),
	 * so no program of its uid may trace it or take its descriptors
	 * (pidfd_getfd needs the right to trace).
	 */
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
		warn("privsep: PR_SET_DUMPABLE");
		(void)close(sv[0]);
		return (-1);
	}

	privsep_monitor_fd = sv[0];
	return (0);
}
