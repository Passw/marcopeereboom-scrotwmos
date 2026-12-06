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
#include "lib/libsession/session_caps.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/swmdata.h"
#include "lib/libsession/blkdisk.h"
#include "lib/libsession/mon_disk.h"
#include "lib/libsession/qz.h"
#include "lib/libsession/sealed.h"
#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_top.h"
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
#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/mon_netfw.h"
#include "lib/libsession/mon_wifi.h"
#include "lib/libsession/mon_warm.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/monitor_keys.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_rec.h"
#include "lib/libsession/net_trunk.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_tap.h"	/* NET_TAP_PREFIX */
#include "lib/libsession/net_time.h"
#include "lib/libsession/swap_part.h"
#include "lib/libsession/sysfs.h"
#include "lib/libsession/world_mark.h"
#include "lib/libkeys/keys.h"
#include "lib/libtt/tt.h"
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
#include <sched.h>		/* setns */
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/closefrom.h"
#include "lib/libcompat/mount_api.h"
#include "lib/libcompat/strl.h"
#include "lib/libcompat/timingsafe.h"
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>	/* makedev: a render node */
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/timex.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#include <arpa/inet.h>		/* ntohl: a lease's rules */
#ifdef __linux__
#include <linux/capability.h>
#include <linux/fs.h>		/* BLKGETSIZE64: the swap's size */
#include <linux/if_tun.h>
#include <linux/landlock.h>	/* the sensors' readers' cage */
#include <linux/netlink.h>
#include <linux/rtnetlink.h>	/* RTMGRP_IPV4_IFADDR: byol's addresses */
#endif

/* Maximum timeout for DESTROY requests (30 seconds). */
#define MONITOR_TIMEOUT_MAX_MS	30000

/*
 * A port on the switch, a session's or ttvm's: the pair's
 * switch end, held for its owner's life so it outlives a restart of the
 * net VM's VMM; -1 none.  The client end is the VMM's alone.  The monitor
 * never polls it or looks at a frame: a frame the guest sends must never wake
 * root.  Released but its tag not yet dropped by the net VM, it is held:
 * open, and a session's slot not free, until the DROPPED or the reap of the
 * trunk that held it (monitor_port_free).
 */
struct monitor_port {
	int		fd;
	int		reach;		/* SESSION_REACH_* */
	int		held;
};

/* Monitor-side session tracking. */
struct monitor_session {
	char		name[SESSION_NAME_MAX];
	pid_t		child_pid;
	uid_t		uid;		/* session_uid, for the uniqueness check */
	gid_t		share_gid;	/* its share's group; 0 none */
	int		kind;		/* SESSION_KIND_*: names its end */
	int		nat;		/* a nat NIC: flushed at its end, the
					 * slot held till that is done */
	uint32_t	veth;		/* a byol container's veth: its /30's
					 * index, 0 none; deleted at its end */
	int		active;
	int		lock_fd;	/* a template's monitor lock + dirty guard; -1 = none */
	/*
	 * A container's port is its tap, sent only once it is seen in the
	 * container's netns (tap_moved, monitor_tap_ready).
	 */
	struct monitor_port	port;
	int		tap;
	int		tap_moved;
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
	/*
	 * A session VM's quiesce socket, the monitor's end (its VMM's is
	 * -Q): libtt's to freeze the guest before its disk's point.  0
	 * none.
	 */
	int		qz_fd;
	/*
	 * Its hot-plug slot's socket, the monitor's end (its VMM's is -H),
	 * made with the quiesce's: 0 none.
	 */
	int		hot_fd;
	/*
	 * Its start held for its home's point (monitor_gate_pair), the
	 * monitor's end until libtt takes it.  0 none.
	 */
	int		point_gate;
	struct dmcrypt	dc_home;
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
	 * back (monitor_vm_gpu_end); gpu_sig is the last signal sent.  A
	 * session ended for an uplink (monitor_nic_waits_end) the same.
	 */
	int		gpu;
	/*
	 * Its config asked a network, and it got none for want of a NIC
	 * (net_trunk_nic_waits): ended when F5 approves one, by the
	 * destroy's signals below, so its next start is on the switch;
	 * uplink_end once so, its end no alert of its own.
	 */
	int		nic_waits;
	int		uplink_end;
	int		gpu_destroy;
	int		gpu_sig;
	uint64_t	gpu_term_at;
	uint64_t	gpu_kill_at;
	/*
	 * Its cgroup outlived its end (session_cleanup), or a run before's
	 * (session_cgroups_left): the root it is under, NULL none.  The
	 * slot, and so its uid, held till the group is gone
	 * (monitor_ends_again).
	 */
	const char	*cg_stays;
};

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
int				privsep_dev_vm;
int				privsep_byol;
int				privsep_byol_peers;

const char *
privsep_run(void)
{
	return (privsep_byol ? "byol" : "a test's init");
}


/*
 * Compositor identity — saved before fork, used by the monitor
 * to force run_uid/run_gid on CREATE requests.  A compromised
 * compositor must not choose what identity runs in the container.
 */
static uid_t			monitor_compositor_uid;
static gid_t			monitor_compositor_gid;

static struct monitor_session	msessions[MONITOR_MAX_SESSIONS];
/* ttvm's port, NET_TAG_BACKUP's (tth_vm_net). */
static struct monitor_port	monitor_backup = { .fd = -1 };
/*
 * dev.vm's, NET_TAG_UPLINK's: its pair's switch end, held for dev.vm's
 * life, -1 none; the port is a copy of it, the switch's only while the
 * gate stands (monitor_uplink_gate), so a DEL closes the copy and the
 * virtio-net keeps its peer.  The gate: the owner's consent, read as the
 * monitor starts, and the compositor's word of the one device dev.vm has
 * let in, kept as its identity (DEVVM_UPLINK): the consent's adapter.
 * Its rate the adapter's speed as dev.vm says it, at most
 * DEVVM_UPLINK_MBPS (monitor_uplink_rate).
 */
#define DEVVM_UPLINK_MBPS	10000
static int			monitor_uplink_end = -1;
static struct monitor_port	monitor_uplink = { .fd = -1 };
static struct monitor_uplink_rec monitor_uplink_rec;
static int			monitor_uplink_consent;
static int			monitor_uplink_let;
static uint8_t			monitor_uplink_let_id[MONITOR_UPLINK_ID];
static uint32_t			monitor_uplink_mbps;	/* 0 unknown */
static void	monitor_uplink_gate(void);
/*
 * The sessions, a bit by their slot, whose sources the screen's last
 * SCENEs held (SCREEN_SCENE): counted at each end of the screen.
 */
static struct mon_slots		monitor_screen_in_scene;

/*
 * GPU hang blame (mon_hang.h): the monitor's own reader on /dev/kmsg,
 * from the end at the loop's start; the join's waiting records; the
 * reaped vmm-gfx pids and the ends that excuse an H with no pid; dom0's
 * and no one's hangs, and the trip, whose flag is never cleared while the
 * monitor runs.
 */
static int			monitor_hang_fd = -1;
static struct mon_hang_join	monitor_hang_join;
static struct mon_hang_grace	monitor_hang_grace;
static struct mon_hang_ends	monitor_hang_ends;
static struct mon_hang_trip	monitor_hang_trip;
/*
 * F9's record of this boot's hangs (helper.h): the counts, the last
 * HELPER_HANGS_LAST, the records lost, the full resets; and the run-time
 * gate, its reason, and whether the trip was a wedge.
 */
static struct helper_gpu_hangs	monitor_hang_book;
static int			monitor_hang_gate_ok;
static int			monitor_hang_wedged;
static void			monitor_hang_gate(void);
_Static_assert(NET_TAG_BACKUP - 1 == MONITOR_MAX_SESSIONS,
    "a switch port for each slot, and the backup's");

/* dom0_net = dhcp in dom0.conf; see privsep.h.  Default 0. */
int				privsep_dhcp;

/* rescue in dom0.conf; see privsep.h.  Default "". */
_Static_assert(PRIVSEP_RESCUE_MAX == SESSION_NAME_MAX,
    "the rescue session's name is a session name");
char				privsep_rescue[PRIVSEP_RESCUE_MAX];

/* points in dom0.conf; see privsep.h.  Default on. */
int				privsep_points = 1;

/* The sessions' pins; see privsep.h.  Unarmed by default. */
_Static_assert(HELPER_SCENE_NAMES == MONITOR_MAX_SESSIONS &&
    HELPER_DISK_SESSIONS == MONITOR_MAX_SESSIONS &&
    HELPER_GPU_OWNERS > MONITOR_MAX_SESSIONS &&
    TT_HOMES >= MONITOR_MAX_SESSIONS,
    "each per-session table holds every slot");
_Static_assert(SESSION_PINS_MAX == MONITOR_MAX_SESSIONS,
    "a pin for every session the monitor runs");
struct session_pins		privsep_pins;

/* net_uplink = auto in the config; see privsep.h. */
int				privsep_uplink;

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
static int			monitor_dhcp_nonic;	/* "no NIC" said */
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
 * The box device_gpu_hold read, kept for the monitor: PID 1 is the
 * monitor after the fork on dom0, so it needs no second scan.  Byol or a
 * test's init never holds: GPU_BOX_NOT_PID1.
 */
static struct dev_box	devs = { .disp = -1 };

/*
 * The held GPUs' hand-off (mon_scrub.h): one GPU at a time.
 */
static struct mon_scrub		monitor_scrub = { .phase = MON_SCRUB_IDLE,
				    .child = -1, .ch = -1 };
/*
 * A NIC measured on this box (mon_nicm.h): F9's; its scratch VM's control
 * end, kept till its reap (-1 none), and its VMM's stderr, its own beside
 * the trunk's; the net VM's kernel digest, which a record binds (ok 0:
 * none read).
 */
static struct mon_nicm		monitor_nicm = { .g = -1, .pid = -1,
				    .group = -1 };
static int			monitor_nicm_ctl = -1;
static struct mon_log		monitor_nicm_out;
static uint8_t			monitor_netvm_kernel[GPU_ROM_SHA];
static int			monitor_netvm_kernel_ok;
/*
 * The gfx VM (mon_gfxvm.h): the monitor's own child, its display backend,
 * its slots' vmm-gfx beside it; its VMM's stderr and each slot's
 * vmm-gfx's.  mon_gfxvm_init at the loop's start, before any session.
 */
static struct mon_gfxvm		monitor_gfxvm;
static struct mon_log		monitor_gfxvm_out;
static struct mon_log		monitor_gfxvm_slot_out[GFXVM_SLOTS];
/*
 * The screen VM (mon_screen.h): the monitor's own child, its vmm-gfx
 * beside it; its VMM's stderr and its vmm-gfx's; its vmm-gfx's hangs,
 * counted as a VM's.  mon_screen_init at the loop's start.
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
/*
 * The units a VM was given whole: each its index in the box, -1 past the
 * last, and their functions, -F's list.  The trunk's NICs; dev.vm's xHCIs.
 */
struct monitor_units {
	int	g[SESSION_VFIO_GROUPS];
	char	fns[SESSION_VFIO_GROUPS * MON_SCRUB_FNS * MON_SCRUB_ADDR];
};
static struct monitor_units	monitor_trunk_units = { { -1, -1, -1, -1 },
				    "" };
static struct monitor_units	monitor_devvm_units = { { -1, -1, -1, -1 },
				    "" };

/* How many units u has. */
static size_t
monitor_units_n(const struct monitor_units *u)
{
	size_t	n;

	for (n = 0; n < SESSION_VFIO_GROUPS && u->g[n] >= 0; n++)
		;
	return (n);
}

/*
 * dev.vm: its VMM, -1 none; its bus, the compositor's end, until it is
 * handed on (monitor_devvm_hand); its stderr; and whether it ran this boot.
 * Once a boot: after it its controllers stay held till power off (the hold
 * after a guest), and nothing starts it again.
 */
static pid_t			monitor_devvm_pid = -1;
static int			monitor_devvm_bus = -1;
static struct mon_log		monitor_devvm_out;
static int			monitor_devvm_ran;

/*
 * Whether the net VM takes dev.vm's link: the world has a network, dev.vm
 * runs in it, and the owner's consent stands.
 */
static int
monitor_devvm_link(void)
{
	return (privsep_uplink && privsep_dev_vm && monitor_uplink_consent);
}

/*
 * Whether the net VM has a NIC to route through: the world has a network
 * (net_uplink = auto), and one of the box's NICs goes round the
 * hand-off's cycle (mon_scrub_cycles), its gate passed, or dev.vm's
 * adapter has the owner's consent to be one and the dom0 takes no lease
 * of its own, whose NAT a session keeps.
 */
static int
monitor_nics_ok(void)
{
	size_t	g;

	if (monitor_devvm_link() && !monitor_nat_nic)
		return (1);
	for (g = 0; privsep_uplink && g < devs.ng; g++)
		if (gpu_is_net(&devs.fn[devs.g[g].fi]) &&
		    mon_scrub_cycles(&devs, g))
			return (1);
	return (0);
}

/*
 * Why no NIC is given (HELPER_NET_UPLINK_*), of the box's NIC that came
 * furthest towards it (mon_scrub_uplink), and that NIC in *f (NULL with
 * no NIC in the box): the one reason F5 and the alert say.
 */
static uint32_t
monitor_uplink_why(const struct gpu_fn **f)
{
	uint32_t	why;
	int		g;

	why = mon_scrub_uplink(&devs, &g, NULL);
	*f = g >= 0 ? &devs.fn[devs.g[g].fi] : NULL;
	return (why);
}

/*
 * swmdata's directory as PID 1 has it mounted (-1 none): the clock's
 * floor, the dom0's log, the GPUs' records.  And dom0's clock (3d,
 * net_time.h): the rules' state.
 */
static int			monitor_swmdata_dir = -1;
/* swmdata's own, over its disks (swmdata.h), at monitor_swm_at. */
static struct swmdata	monitor_swmdata;
static int		monitor_swm_at = -1;
/* F6's add of a disk to it (mon_disk.h). */
static struct mon_disk	monitor_disk;	/* mon_disk_init, the boot's */
/* swmdata's partition, /dev/..., once open: the swap is on its disk. */
static char		monitor_swm_dev[300];
static struct net_time		monitor_time;
static int			monitor_time_init;	/* the box's init */
static int			monitor_time_synced;	/* net time taken */
static long long		monitor_time_floor_ms;	/* last written */
#define MONITOR_TIME_FLOOR_MS	(3600LL * 1000)		/* hourly */

/* The log's home on swmdata, and the crash's mark (monitor_boot_log_open). */
#define MONITOR_BOOT_LOG_DIR	SESSION_SWMDATA_ROOT "/log"
#define MONITOR_BOOT_LOGS	5

/* The async channel's monitor end (mon_async.h): the alerts, droppable. */
static struct mon_async		monitor_alerts = { .fd = -1 };

/*
 * byol: the host's resolver for the nat clients, its file watched and read
 * (monitor_resolv_read).
 */
static struct {
	struct net_dns_hostw	w;		/* the file's watch */
	long long		due_ms;		/* a read due; 0: none */
	uint32_t		dns;		/* in force; 0: none */
	char			said[160];	/* the last line said */
} monitor_resolv = { NET_DNS_HOSTW_INIT, 0, 0, "" };

static void	monitor_trunk_kill(const char *why);
static int	monitor_gfxvm_reaped(pid_t pid, int status);
static void	monitor_gfxvm_stop(void);
static int	monitor_screen_reaped(pid_t pid, int status);
static void	monitor_screen_stop(void);
static void	monitor_gfxvm_end(const char *why);
static int	monitor_trunk_can_run(void);
static void	monitor_gfx_find(void);
static void	monitor_units_end(struct monitor_units *, const char *, int);
static void	monitor_devvm_gone(int status);
static void	monitor_trunk_gone(int status, uint32_t code, int raise);
static uint32_t	monitor_nic_revoke(const struct gpu_rom_id *id);
static void	monitor_nicm_gone(void);
static void	monitor_waiters(struct net_trunk_waiter *);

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

/* Tag's port: a slot's, ttvm's (NET_TAG_BACKUP), dev.vm's (_UPLINK). */
static struct monitor_port *
monitor_port_of(uint32_t tag)
{
	return (tag == NET_TAG_BACKUP ? &monitor_backup :
	    tag == NET_TAG_UPLINK ? &monitor_uplink :
	    &msessions[tag - 1].port);
}

static long long
monitor_now_ms(void)
{
	return ((long long)session_now_ms());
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
 * The monitor's reads and writes end on its quit: a compositor wedged
 * mid-message, or a full socketpair, cannot park it past its shutdown
 * deadline -- the caller's error path kills every session.
 */
static int
readn(int fd, void *buf, size_t n)
{
	return (read_exact(fd, buf, n, &monitor_quit));
}

static int
writen(int fd, const void *buf, size_t n)
{
	return (write_exact(fd, buf, n, &monitor_quit));
}

/*
 * Send a helper_resp with its descriptors: bus_fd, and after it
 * frame_fd, a VM's frame channel.  If bus_fd < 0, none goes (an error
 * response); if frame_fd < 0, bus_fd alone.
 */
static int
send_resp(int ctl_fd, const struct helper_resp *resp, int bus_fd,
    int frame_fd)
{
	ssize_t	n;
	int	fds[2] = { bus_fd, frame_fd };

	do {
		n = net_fds_send(ctl_fd, resp, sizeof(*resp), fds,
		    bus_fd < 0 ? 0 : frame_fd < 0 ? 1 : 2, 0);
	} while (n == -1 && errno == EINTR);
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

/* A reply of status alone, no pid, no descriptor.  0 sent, -1 not. */
static int
send_status(int ctl_fd, uint32_t status)
{
	struct helper_resp	resp;

	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.status = status;
	resp.pid = -1;
	return (send_resp(ctl_fd, &resp, -1, -1));
}

/* A reply of 0 with a record after it.  0 sent, -1 the stream is dead. */
static int
send_record(int ctl_fd, const void *rec, size_t len)
{
	return (send_status(ctl_fd, 0) != 0 ||
	    writen(ctl_fd, rec, len) != 0 ? -1 : 0);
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

/*
 * What the monitor alone refuses a compositor's CREATE, before
 * session_config_validate judges the config as any launcher does: the
 * sessions that are the monitor's own, a name outside the wire's
 * grammar, the host's root, and an image with no master to open it.
 */
static int
helper_validate(const struct session_config *cfg, char *errbuf, size_t errlen)
{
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
	if (!session_name_valid(cfg->name)) {
		(void)snprintf(errbuf, errlen,
		    "name must be 1-%d chars of [A-Za-z0-9_-]",
		    SESSION_NAME_MAX - 1);
		return (-1);
	}
	/*
	 * Nothing the monitor launches roots on the host but a VM, whose
	 * rootfs is a placeholder the launch never pivots to; a dev build
	 * may allow it (session_host_rootfs_ok).
	 */
	if (cfg->rootfs != NULL && strcmp(cfg->rootfs, "/") == 0 &&
	    cfg->kind != SESSION_KIND_VM) {
		if (!session_host_rootfs_ok()) {
			(void)snprintf(errbuf, errlen,
			    "rootfs must not be host root");
			return (-1);
		}
		warnx("privsep: allowing rootfs=/");
	}
	/*
	 * Fail closed: the monitor must hold the world master to derive
	 * the image key.  A box that is not data-unlocked cannot open an
	 * encrypted image and must NEVER fall back to a plaintext store,
	 * so refuse at the gate rather than reach dmcrypt_open keyless.
	 */
	if (cfg->image != NULL && cfg->image[0] != '\0' &&
	    !monitor_keys_have()) {
		(void)snprintf(errbuf, errlen,
		    "image needs the world master (not data-unlocked)");
		return (-1);
	}
	return (0);
}

/* ------------------------------------------------------------------ */
/* Monitor session tracking                                           */
/* ------------------------------------------------------------------ */

_Static_assert(SESSION_DISP_UIDS >= MONITOR_MAX_SESSIONS,
    "a disposable uid for each slot");

/*
 * Is the slot taken: live, or still ending (its port, its vmm-gfx, whose
 * cgroup is under it, its own cgroup, or its nat's conntrack entries).  A
 * disposable's uid is free only with its slot (monitor_disp_uid).
 */
static int
monitor_slot_held(const struct monitor_session *ms)
{
	return (ms->port.held || mon_gfx_holds(&ms->gfx, ms->active) ||
	    ms->cg_stays != NULL || ms->nat);
}

/*
 * A uid for a disposable: the first of SESSION_DISP_UID's that no held
 * slot has, else 0.
 */
static uid_t
monitor_disp_uid(void)
{
	unsigned int	n;
	int		i;

	for (n = 0; n < SESSION_DISP_UIDS; n++) {
		for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
			if (monitor_slot_held(&msessions[i]) &&
			    msessions[i].uid == SESSION_DISP_UID(n))
				break;
		if (i == MONITOR_MAX_SESSIONS)
			return (SESSION_DISP_UID(n));
	}
	return (0);
}

/* Slot i, free, made a new one's. */
static struct monitor_session *
monitor_slot_take(int i)
{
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
	clrbit(monitor_screen_in_scene.b, i);
	msessions[i].lock_fd = -1;
	msessions[i].port.fd = -1;
	mon_gfx_init(&msessions[i].gfx);
	mon_log_init(&msessions[i].out);
	mon_log_init(&msessions[i].gfx_out);
	return (&msessions[i]);
}

static struct monitor_session *
monitor_alloc_session(void)
{
	int	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if (!monitor_slot_held(&msessions[i]))
			return (monitor_slot_take(i));
	return (NULL);
}

/*
 * A cgroup a run before left that stays (session_cgroups_left): held in
 * a slot, by its name and the uid of a task in it, till it goes -- a
 * vmm-gfx's in the slot whose vmm-gfx uid it is, so neither uid is
 * given again while its tasks run.  No slot free: said.
 */
static void
monitor_cgroup_stays(const char *root, const char *name, uid_t uid)
{
	struct monitor_session	*ms = NULL;
	int			 i;

	if (strcmp(root, SESSION_CGROUP_GFX_ROOT) == 0)
		for (i = 0; i < MONITOR_MAX_SESSIONS && ms == NULL; i++)
			if (SESSION_GFX_UID(i) == uid &&
			    !monitor_slot_held(&msessions[i]))
				ms = monitor_slot_take(i);
	if (ms == NULL && (ms = monitor_alloc_session()) == NULL) {
		warnx("monitor: %s/%s stays, and no slot holds it", root,
		    name);
		return;
	}
	(void)strlcpy(ms->name, name, sizeof(ms->name));
	ms->uid = uid;
	ms->cg_stays = root;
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
 * the one time.  A point's .part a power cut left is unlinked.  The
 * directory is given the one time; monitor_store_stamp gives it to every
 * file after.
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

/*
 * Time travel's host (lib/libtt/tt.h): what only the monitor has, for
 * libtt.  ttvm is the monitor's own (session_backup_config): its output
 * here, and an NFS or SMB place's port on the switch monitor_backup.
 */
static struct mon_log		monitor_place_out;
static pid_t	monitor_launch(struct session_config *cfg);
static void	monitor_diskvm_end(struct monitor_session *ms, int placed);
static int	screen_check(const char *pass, int *throttled, int *noverif);
static void	monitor_port_release(struct monitor_port *, uint32_t);

static uint64_t
tth_now_ms(void *arg)
{
	return ((uint64_t)monitor_now_ms());
}

static int
tth_clock_synced(void *arg)
{
	return (monitor_time_synced);
}

static int
tth_quitting(void *arg)
{
	return (monitor_quit);
}

/* The image store on swmdata, opened: libtt's every session's tt/. */
static int
tth_store_open(void *arg)
{
	return (open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC));
}

static int
tth_store_one(void *arg, time_t *t)
{
	*t = monitor_store_one.tv_sec;
	return (monitor_store_timed ? 0 : -1);
}

static void
tth_store_put(void *arg)
{
	monitor_store_time_put();
}

static int
tth_keys_ready(void *arg)
{
	return (monitor_keys_have());
}

static int
tth_record(void *arg, int dfd, const char *dir, struct keys_place_rec *r)
{
	return (monitor_keys_rec(dfd, dir, r));
}

static int
tth_record_put(void *arg, int dfd, const char *dir,
    const struct keys_place_rec *r)
{
	return (monitor_keys_rec_write(dfd, dir, r));
}

/* The session's record sealed again, and the world's, its settings. */
static int
tth_record_reseal(void *arg, int dfd, const char *dir)
{
	int	sfd, rc;

	rc = monitor_keys_rec_reseal(dfd, dir);
	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || monitor_keys_place_reseal(sfd) < 0)
		rc = -1;
	if (sfd >= 0)
		(void)close(sfd);
	return (rc);
}

/* A flat point's name, under the held master: points_move's. */
static int
tth_flat_name(const void *arg, const char *label, const char *hour,
    char out[POINTS_NAME_LEN + 1])
{
	return (monitor_keys_point_name(label, hour, out));
}

/*
 * The old flat store into a home's new directory: its points and
 * anchor (points_move), then the world's record's place.
 */
static int
tth_adopt(void *arg, int dfd, const char *dir, const char *label)
{
	struct points_found	f[POINTS_MAX];
	struct timespec		one;
	char			an[POINTS_NAME_LEN + 1];
	int			sfd, rc = 0;
	long			n;

	if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (points_oldest(sfd, &one) != 0 ||
	    monitor_keys_anchor_name(label, an) != 0 ||
	    (n = points_move(sfd, dfd, tth_flat_name, NULL, label, an,
	    one.tv_sec, f, POINTS_MAX)) < 0)
		rc = -1;
	else if (n > 0)
		warnx("monitor: points: %ld moved into the session's "
		    "directory", n);
	if (monitor_keys_place_move(sfd, dfd, dir) < 0)
		rc = -1;
	(void)close(sfd);
	monitor_store_time_put();
	return (rc);
}

static struct keys_place_rec *
tth_record_scratch(void *arg)
{
	return (monitor_keys_place_scratch());
}

static int		monitor_share_key(uint8_t *out, size_t len);
static const char	*monitor_pin_label(const char *, int);

/* Image's key: the share's read from its blob each time, held nowhere. */
static int
tth_home_key(void *arg, const char *image, uint8_t *out, size_t len)
{
	if (strcmp(image, TT_SHARE) == 0)
		return (monitor_share_key(out, len));
	return (monitor_keys_home_key(out, len));
}

/* The world's file for a place's job: the dom0's config, the store's record. */
static size_t
tth_world(void *arg, const struct keys_place_rec *rec, const uint8_t *key,
    uint64_t gen, uint8_t *out, size_t cap)
{
	size_t	rv = 0;
	int	rfd, sfd;

	if ((rfd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (0);
	if ((sfd = tth_store_open(arg)) >= 0) {
		rv = monitor_keys_world_seal(rfd, sfd, rec, key, gen, out,
		    cap);
		(void)close(sfd);
	}
	(void)close(rfd);
	return (rv);
}

/* A VM's disk's or a root's key: keys_data_key of its label. */
static int
tth_image_key(void *arg, const char *label, uint8_t *out, size_t len)
{
	return (monitor_keys_session_key(label, out, len));
}

static int
tth_screen_hash(void *arg, uint8_t *out, size_t len)
{
	return (monitor_keys_screen_hash(out, len));
}

/*
 * Session's mount namespace, by its first process: the monitor's own
 * child, not reaped while the session is active, so its pid is its own.
 */
static int
tth_session_ns(void *arg, const char *session)
{
	char	p[64];
	int	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if (msessions[i].active && msessions[i].kind ==
		    SESSION_KIND_CONTAINER &&
		    strcmp(msessions[i].name, session) == 0) {
			(void)snprintf(p, sizeof(p), "/proc/%d/ns/mnt",
			    (int)msessions[i].child_pid);
			return (open(p, O_RDONLY | O_CLOEXEC));
		}
	return (-1);
}

/* pass the screen's, its backoff: F11's TM_SET's, F9's GPU_APPROVE's. */
static int
monitor_pass_check(const char *pass, int *throttled)
{
	int	noverif;

	return (screen_check(pass, throttled, &noverif));
}

static int
tth_screen_check(void *arg, const char *pass, int *throttled)
{
	(void)arg;
	return (monitor_pass_check(pass, throttled));
}

/* 1: a session of the world is in its share (a pin's session_share). */
static int
monitor_world_shares(void)
{
	size_t	i;

	for (i = 0; i < privsep_pins.n; i++)
		if (privsep_pins.pin[i].share)
			return (1);
	return (0);
}

/* 1: the session named name is rescue's (privsep_rescue). */
static int
monitor_is_rescue(const char *name)
{
	return (privsep_rescue[0] != '\0' && strcmp(name, privsep_rescue) == 0);
}

/* A store path of the session named name's pin as its label; NULL none. */
static const char *
monitor_pin_label(const char *name, int image)
{
	const char	*p;
	size_t		 i, rl = strlen(SESSION_IMAGE_ROOT);

	for (i = 0; i < privsep_pins.n; i++) {
		if (strcmp(privsep_pins.pin[i].name, name) != 0)
			continue;
		p = image ? privsep_pins.pin[i].image : privsep_pins.pin[i].home;
		if (strncmp(p, SESSION_IMAGE_ROOT "/", rl + 1) == 0 &&
		    p[rl + 1] != '\0')
			return (p + rl + 1);
	}
	return (NULL);
}

/* The home of the session named name, as its label; NULL if none. */
static const char *
monitor_home_label(const char *name)
{
	return (monitor_pin_label(name, 0));
}

/*
 * The session ms's disk whose points libtt takes: its home's, or a VM
 * session's own disk, which holds its home; 0 none.
 */
static int
monitor_points_disk(const struct monitor_session *ms)
{
	return (ms->have_dc_home || (ms->kind == SESSION_KIND_VM &&
	    ms->have_dc));
}

static int
tth_dir(void *arg, const char *session, char *out)
{
	return (monitor_keys_tt_dir(session, out));
}

static const char *
tth_label(void *arg, size_t i, const char **session)
{
	const char	*l;

	if (i >= privsep_pins.n)
		return (NULL);
	*session = privsep_pins.pin[i].name;
	return ((l = monitor_home_label(privsep_pins.pin[i].name)) != NULL ?
	    l : "");
}

/*
 * An NFS or SMB place's path for ttvm: no NIC for the net VM
 * routes nothing; a net VM not ready, or its uplink with no lease yet,
 * waits.
 */
static int
tth_vm_net(void *arg, uint32_t kind, int reach, int *busy, int *wait)
{
	*busy = monitor_backup.fd != -1 || monitor_backup.held;
	*wait = !monitor_trunk.ready || !monitor_trunk.lease;
	return (tm_place_net(kind, net_trunk_nat_path(0,
	    monitor_trunk_can_run(), monitor_nics_ok(), 0, 0, TTVM_UID) ==
	    SESSION_NET_SWITCH, reach));
}

/*
 * ttvm launched on dfd (the place's disk, -1 none; the VMM's
 * open is this one, so its O_EXCL holds) and pfd, the point; reach 0: no
 * NIC.  Its bus in *bus; its pid, or -1 said.
 */
static pid_t
tth_vm_start(void *arg, int dfd, int pfd, int reach, uint32_t kind,
    uint32_t place, int *bus)
{
	struct session_config	cfg;
	char			errbuf[256];
	pid_t			pid;

	if (!monitor_tree_bin_ok(monitor_trunk_vmm, errbuf, sizeof(errbuf)) ||
	    session_backup_config(&cfg, monitor_trunk_vmm, dfd, pfd, reach,
	    errbuf, sizeof(errbuf)) != 0 ||
	    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("monitor: place: no ttvm: %s", errbuf);
		return (-1);
	}
	if (reach != 0 && session_net_open(&cfg, errbuf, sizeof(errbuf)) !=
	    0) {
		warnx("monitor: place: no port for ttvm: %s", errbuf);
		session_vm_files_close(&cfg);
		return (-1);
	}
	pid = monitor_launch(&cfg);
	session_vm_files_close(&cfg);
	/* The switch end the trunk's, the VMM's end its own now. */
	if (pid >= 0 && cfg.net_port > 0) {
		monitor_backup.fd = cfg.net_port;
		monitor_backup.reach = cfg.reach;
		cfg.net_port = 0;
	}
	session_net_close(&cfg);
	if (pid < 0) {
		warnx("monitor: place: ttvm did not start");
		(void)session_cleanup(TTVM_NAME);
		return (-1);
	}
	monitor_out_take(&monitor_place_out, &monitor_out_main, "place");
	*bus = cfg.bus_fd;
	return (pid);
}

/* ttvm's end: its output closed, its files gone. */
static void
tth_vm_end(void *arg)
{
	monitor_out_close(&monitor_place_out);
	(void)session_cleanup(TTVM_NAME);
}

/* ttvm reaped: its port released; a VM whose child never ran ends. */
static void
tth_vm_reaped(void *arg, int child)
{
	monitor_port_release(&monitor_backup, NET_TAG_BACKUP);
	if (!child)
		tth_vm_end(arg);
}

static struct tt	*monitor_tt;	/* NULL: time travel off */

/*
 * A session's home, mapped, or a VM session's disk: libtt's to take
 * points of, its session held at its start until the hour's (its gate,
 * monitor_gate_pair).  A gate libtt does not take is closed: the session
 * goes.
 */
static void
monitor_tt_home(struct monitor_session *ms)
{
	struct tt_dev	 d;

	memset(&d, 0, sizeof(d));
	d.vm = !ms->have_dc_home;
	if ((d.label = monitor_pin_label(ms->name, d.vm)) != NULL) {
		d.slot = (int)(ms - msessions);
		d.session = ms->name;
		d.dc = d.vm ? &ms->dc : &ms->dc_home;
		d.qz_fd = d.vm && ms->qz_fd > 0 ? ms->qz_fd : -1;
		d.reach = ms->port.reach;
		d.uid = ms->uid;
		d.gid = ms->uid;	/* session_uid is its group too (run_gid) */
		d.share_gid = ms->share_gid;
		d.gate = ms->point_gate;
		if (tt_home_add(monitor_tt, &d) == 0)
			ms->point_gate = 0;	/* libtt's */
		else
			warnx("monitor: points: session %s: its home not "
			    "taken", ms->name);
	}
	if (ms->point_gate > 0) {
		(void)close(ms->point_gate);
		ms->point_gate = 0;
	}
}

/*
 * A container session's root, mapped: libtt's in the session's root
 * slot, its points of its label.  Not rescue's own root, which a
 * rollback runs on.
 */
static void
monitor_tt_root(const struct monitor_session *ms)
{
	struct tt_dev	 d;

	if (!ms->have_dc || ms->kind != SESSION_KIND_CONTAINER ||
	    monitor_is_rescue(ms->name))
		return;
	memset(&d, 0, sizeof(d));
	d.root = 1;
	d.qz_fd = -1;
	if ((d.label = monitor_pin_label(ms->name, 1)) == NULL)
		return;
	d.slot = TT_ROOT_SLOT((int)(ms - msessions));
	d.session = ms->name;
	d.dc = &ms->dc;
	d.uid = d.gid = 0;	/* a root is root's, never the session's */
	if (tt_home_add(monitor_tt, &d) != 0)
		warnx("monitor: points: session %s: its root not taken",
		    ms->name);
}

static const struct tt_host	monitor_tt_host = {
	.now_ms = tth_now_ms,
	.clock_synced = tth_clock_synced,
	.quitting = tth_quitting,
	.store_open = tth_store_open,
	.store_one = tth_store_one,
	.store_put = tth_store_put,
	.keys_ready = tth_keys_ready,
	.record = tth_record,
	.record_put = tth_record_put,
	.record_reseal = tth_record_reseal,
	.record_scratch = tth_record_scratch,
	.adopt = tth_adopt,
	.home_key = tth_home_key,
	.image_key = tth_image_key,
	.world = tth_world,
	.screen_hash = tth_screen_hash,
	.screen_check = tth_screen_check,
	.session_ns = tth_session_ns,
	.label = tth_label,
	.dir = tth_dir,
	.vm_net = tth_vm_net,
	.vm_start = tth_vm_start,
	.vm_reaped = tth_vm_reaped,
	.vm_end = tth_vm_end,
};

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
static void	monitor_session_reaped(struct monitor_session *, int);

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
	monitor_port_release(&ms->port, monitor_slot_tag(ms));
	/*
	 * A byol container's veth: no fd holds it, as a tap's does, so it
	 * is deleted here, its peer with it, before the flush below.
	 */
	if (ms->veth != 0) {
		struct net_tap	nt;

		if (net_tap_plan(ms->veth, &nt) != 0 ||
		    net_veth_close(&nt) != 0)
			warn("session %s: delete its veth", ms->name);
		ms->veth = 0;
	}
	/*
	 * A nat session's conntrack entries and its cap's count go with it
	 * (its /30 is its session_nat_index's): a dead session's flows hold
	 * no room for days, and a uid used again is never held past its cap.
	 * A flush that fails holds the slot, and so its index, till one is
	 * done (monitor_ends_again): the next start never takes its flows.
	 */
	if (ms->nat) {
		if (net_nat_ct_flush(session_nat_index(ms->uid)) == 0)
			ms->nat = 0;
		else
			warn("session %s: flush its conntrack entries; its slot "
			    "is held till they go", ms->name);
	}
	/*
	 * Its home's point child may hold the device suspended: then libtt
	 * closes the home after the child's reap and the resume, never while
	 * suspended (tt_home_gone).
	 */
	/* A VM's disk the same: its point child may hold it suspended. */
	if (monitor_points_disk(ms) && tt_home_gone(monitor_tt,
	    (int)(ms - msessions))) {
		if (ms->have_dc_home)
			ms->have_dc_home = 0;
		else
			ms->have_dc = 0;
	}
	/* A container's root, the same: its point child may hold it. */
	if (ms->have_dc && ms->kind == SESSION_KIND_CONTAINER &&
	    tt_home_gone(monitor_tt, TT_ROOT_SLOT((int)(ms - msessions))))
		ms->have_dc = 0;
	if (ms->have_dc_home) {
		(void)dmcrypt_close(&ms->dc_home);
		ms->have_dc_home = 0;
	}
	if (ms->have_dc) {
		(void)dmcrypt_close(&ms->dc);
		ms->have_dc = 0;
	}
	/* A container's disk VM, serving it, stopped: its disk let go. */
	if (ms->kind == SESSION_KIND_CONTAINER)
		monitor_diskvm_end(ms, 0);
	/* Its VMM gone: the disks given to it let go, its slot's socket. */
	if (ms->hot_fd > 0) {
		mon_disk_gone(&monitor_disk, ms->name);
		(void)close(ms->hot_fd);
		ms->hot_fd = 0;
	}
	if (ms->qz_fd > 0) {
		(void)close(ms->qz_fd);
		ms->qz_fd = 0;
	}
	if (ms->point_gate > 0) {
		(void)close(ms->point_gate);
		ms->point_gate = 0;
	}
	/* What rescue's swmtool open left mapped goes with rescue. */
	if (monitor_is_rescue(ms->name))
		mapped |= dmcrypt_reap(DMCRYPT_OPEN_PREFIX, NULL, NULL) == 0;
	/* Closed, so written: its use moved the times the store keeps one. */
	if (mapped)
		monitor_store_stamp();
}

/*
 * A session's end, on every path one ends by: its template's monitor
 * lock let go -- a clean exit (0) clears the dirty mark, any other end
 * leaves it so the next start refuses until resumed --, what it holds
 * in the monitor released, its cgroup gone, its slot free.  Its vmm-gfx
 * goes with it, unjudged, and their cgroup once both are reaped.
 */
static void
monitor_session_end(struct monitor_session *ms, int clean)
{
	session_template_unlock(ms->lock_fd, clean);
	ms->lock_fd = -1;
	monitor_session_release(ms);
	ms->cg_stays = session_cleanup(ms->name) != 0 ? SESSION_CGROUP_ROOT :
	    NULL;
	if (ms->cg_stays != NULL)
		warnx("session %s: its cgroup stays; its slot and uid are "
		    "held till it goes", ms->name);
	ms->active = 0;
	mon_gfx_kill(&ms->gfx);
	monitor_gfx_cgroup_ends(ms);
}

/*
 * A port released at its owner's end, tag its tag on the switch: if the
 * net VM was told of the port, its DEL goes there and the port is held
 * until the DROPPED; otherwise the control DEL, if the trunk took the
 * port -- one that fails ends the trunk, and the next takes only the
 * live ports -- and the port is closed.
 */
static void
monitor_port_release(struct monitor_port *p, uint32_t tag)
{
	if (p->fd == -1 || p->held)
		return;
	switch (net_trunk_release(&monitor_trunk, tag,
	    (uint64_t)monitor_now_ms())) {
	case 1:
		p->held = 1;
		warnx("trunk: tag %u held until the net VM drops it",
		    (unsigned)tag);
		break;
	case -1:
		monitor_trunk_kill("failed a control DEL");
		/* FALLTHROUGH */
	default:
		(void)close(p->fd);
		p->fd = -1;
		break;
	}
}

/*
 * A held port freed: the net VM dropped its tag, or the trunk that held
 * it is gone.  Its switch end is closed; a session's slot takes a
 * session again.
 */
static void
monitor_port_free(struct monitor_port *p)
{
	if (!p->held)
		return;
	if (p->fd != -1)
		(void)close(p->fd);
	p->fd = -1;
	p->held = 0;
}

/* Every held port freed: the trunk's reap, the monitor's end. */
static void
monitor_held_free_all(void)
{
	int	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		monitor_port_free(&msessions[i].port);
	monitor_port_free(&monitor_backup);
	monitor_port_free(&monitor_uplink);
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
/* The child warming the VMs' blobs (mon_warm.h); -1 when none runs. */
static pid_t			monitor_warm_pid = -1;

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
	(void)monitor_crash_mark(getpid() == 1 && monitor_swmdata_dir != -1 ?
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
 * The battery: the box's init's alone.  Every system battery (type Battery,
 * scope not Device: a HID mouse's capacity is a control transfer to it), the
 * fullest counted -- a laptop with two drains one before the other -- read
 * each MONITOR_BAT_DRAIN_MS while one discharges, each MONITOR_BAT_AC_MS
 * otherwise, each MONITOR_BAT_F8_MS while F8 is open (its draw too, read
 * then alone), and at once on a power_supply uevent (monitor_power_every):
 * the firmware runs through the EC each read, so the battery's reader child
 * reads them (monitor_power, monitor_sense), never a loop; each record it
 * sends judged (monitor_battery).  Discharging, at BAT_LOW_PCT or below
 * ALERT_BATTERY_LOW, at BAT_OFF_PCT or below ALERT_BATTERY_OFF, both amber,
 * each once a crossing and again only once it charged back above; at
 * BAT_DOWN_PCT or below the clean power-off, its alert first if it was not
 * up, the monitor's quit path.
 */
#define MONITOR_BAT_DRAIN_MS	30000
#define MONITOR_BAT_AC_MS	300000
#define MONITOR_BAT_F8_MS	5000
#define BAT_LOW_PCT		15
#define BAT_OFF_PCT		5
#define BAT_DOWN_PCT		3
static int		monitor_bat_said;	/* the last level raised; 0 */
static long long	monitor_bat_down;	/* when 3% was read; 0 none */
#define MONITOR_BAT_EVENT_MS	5000	/* an event's read: so far apart */

/* A number of a power supply's file dir/file, not below 0, or -1. */
static long long
monitor_psy_num(const char *dir, const char *file)
{
	char		v[32];
	long long	n;

	if (sys_line(dir, file, v, sizeof(v)) != 0 ||
	    sscanf(v, "%lld", &n) != 1 || n < 0)
		return (-1);
	return (n);
}

/*
 * The battery dir's draw and its time to empty (discharging) or to full
 * (charging), from its energy in uWh and power in uW, or its charge in
 * uAh, current in uA and voltage in uV, whichever its driver has.
 */
static void
monitor_power_draw(const char *dir, struct helper_power *p)
{
	long long	rate, now, full, uv;

	if ((rate = monitor_psy_num(dir, "power_now")) >= 0) {
		now = monitor_psy_num(dir, "energy_now");
		full = monitor_psy_num(dir, "energy_full");
		p->mw = rate / 1000;
	} else if ((rate = monitor_psy_num(dir, "current_now")) >= 0) {
		now = monitor_psy_num(dir, "charge_now");
		full = monitor_psy_num(dir, "charge_full");
		if ((uv = monitor_psy_num(dir, "voltage_now")) >= 0)
			p->mw = rate / 1000 * (uv / 1000) / 1000;
	} else
		return;
	if (rate <= 0 || now < 0)
		return;
	if (strcmp(p->status, "Charging") == 0 && full >= now)
		p->min = (full - now) * 60 / rate;
	else if (strcmp(p->status, "Discharging") == 0)
		p->min = now * 60 / rate;
}

/* No battery read: F8 shows none, the judge judges nothing. */
#define MONITOR_POWER_NONE	{ .full = -1, .pct = -1, .mw = -1, .min = -1 }

/*
 * The power supplies under sysroot (/sys) into *p (privsep.h, its unit
 * test's): the fullest system battery's percent and whether one drains,
 * or AC is offline ("AC offline means draining"); the first's percent and
 * status, and with draw (F8 open) its draw and time left, F8's.
 */
void
monitor_power(const char *sysroot, struct helper_power *p, int draw)
{
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX];
	FILE		*f;
	int		 mains = 0, online = 0, i;

	*p = (struct helper_power)MONITOR_POWER_NONE;
	(void)snprintf(path, sizeof(path), "%s/class/power_supply", sysroot);
	if ((d = opendir(path)) == NULL)
		return;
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
		if (strcmp(a[3], "Discharging") == 0)
			p->drain = 1;
		i = (int)strtol(a[2], NULL, 10);
		if (i < 0 || i > 100)
			continue;
		if (i > p->full)
			p->full = i;
		if (p->pct >= 0)
			continue;
		p->pct = i;
		(void)strlcpy(p->status, a[3], sizeof(p->status));
		if (!draw)
			continue;
		(void)snprintf(path, sizeof(path), "%s/class/power_supply/%s",
		    sysroot, de->d_name);
		monitor_power_draw(path, p);
	}
	(void)closedir(d);
	if (mains && !online)
		p->drain = 1;
}

long long
monitor_power_every(const struct helper_power *p, int f8)
{

	if (f8)
		return (MONITOR_BAT_F8_MS);
	return (p->drain ? MONITOR_BAT_DRAIN_MS : MONITOR_BAT_AC_MS);
}

/*
 * One record of the reader, *p, judged at now: 0 for nothing done or no
 * battery, the alert code raised, or 1 for the power-off begun
 * (privsep.h, its unit test's).
 */
int
monitor_battery(const struct helper_power *p, long long now)
{
	int	pct = p->full, drain = p->drain != 0, rv = 0;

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
		 * poll still at it, a draining poll's 30 s on -- not an
		 * event's, which the firmware sends in a burst, its 0 cached
		 * the second (battery.c) -- as a glitch at boot or a
		 * battery's insert reads 0 for a moment.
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
 * The dom0's log: PID 1 points every stderr at /dev/kmsg, and this reads it
 * back, one record a read, for the log on swmdata below and the F3 panel's
 * LOG_TAIL.  fn has each record kfd holds now, from where kfd last read; a
 * record overwritten under the reader (EPIPE) is skipped.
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
 * with swmdata mounted (monitor_swmdata_dir open), the boots before are
 * rotated, the kernel log so far is written to boot-0.log in one sync,
 * and, O_APPEND, what each pass of the loop hears, in one sync before
 * the loop goes on:
 * a crash or a power loss keeps every pass but the one being
 * written.  A guest's boot says 300 lines in a burst, and the loop
 * serves the worlds; O_SYNC made it wait for each.  At
 * the end the rest, then both closed, before swmdata is unmounted.  A
 * byol's or a test's init's monitor never writes the host.  Best
 * effort: a failure only loses the log.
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

/* What kmsg holds, written, in one sync; the log closed if it cannot be. */
static void
monitor_boot_log_sync(void)
{
	monitor_kmsg_read(monitor_kmsg_fd, monitor_boot_log_write,
	    &monitor_log_fd);
	if (monitor_log_fd >= 0 && fdatasync(monitor_log_fd) != 0) {
		(void)close(monitor_log_fd);
		monitor_log_fd = -1;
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
	 * One sync, not one a record: O_SYNC on each record of a boot
	 * holds the compositor back for seconds on a slow disk.
	 */
	monitor_log_fd = fd;
	monitor_boot_log_sync();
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
	monitor_boot_log_sync();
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

	if (readn(ctl_fd, &req, sizeof(req)) != 0 ||
	    req.boot >= HELPER_LOG_BOOTS) {
		warnx("monitor: a bad LOG_TAIL body");
		return (-1);	/* the stream is dead */
	}
	req.match[sizeof(req.match) - 1] = '\0';
	monitor_log_tail(monitor_kmsg_each, MONITOR_BOOT_LOG_DIR, &req, &out);
	return (send_record(ctl_fd, &out, sizeof(out)));
}

_Static_assert(HELPER_NET_NAME == IFNAMSIZ, "an interface's name");
_Static_assert(HELPER_NET_DNS == NET_DHCP_DNS_MAX, "a lease's name servers");
_Static_assert(HELPER_NET_PORTS == NET_SWITCH_PORTS, "a name a port");
_Static_assert(HELPER_NET_NICS == BUS_NET_STATS_NICS,
    "a row a trunk function, its counters NET_STATS's");

/*
 * NET_STATUS: the network as the monitor holds it -- the uplink, the net
 * VM's trunk, the dom0's own lease, and how many sessions sit where --
 * for the F5 panel.  No body; the reply is a status and the record.
 */
static int
handle_net_status(int ctl_fd)
{
	struct helper_net_status	 out;
	uint64_t			 now;
	int				 i, wifi, with, live = 0;

	memset(&out, 0, sizeof(out));
	now = (uint64_t)monitor_now_ms();
	/*
	 * The uplink: none without net_uplink = auto; else the trunk's first
	 * NIC, or one ready for the next trunk (the trunk's state says why
	 * none runs: no switch port live), or none given and why, with that
	 * NIC's address, if any (mon_scrub_net_uplink).
	 */
	out.uplink = HELPER_NET_UPLINK_NONE;
	if (privsep_uplink || monitor_trunk_units.g[0] >= 0) {
		out.uplink = mon_scrub_net_uplink(&devs,
		    monitor_trunk_units.g[0], mon_nicm_busy(&monitor_nicm) ?
		    monitor_nicm.g : -1, &i, &with);
		if (i >= 0)
			dev_net_card(&devs, (size_t)i, with, &out.up);
	}
	/* The Wi-Fi card F5 names: the trunk's, or why no VM has it. */
	out.wifi = mon_scrub_net_wifi(&devs, monitor_trunk_units.g,
	    SESSION_VFIO_GROUPS, &wifi, &with);
	if (wifi >= 0)
		dev_net_card(&devs, (size_t)wifi, with, &out.wifi_card);
	/* Each network function the trunk has, a row of F5's network top. */
	if (monitor_trunk_units.g[0] >= 0)
		out.nnic = dev_net_trunk(&devs, monitor_trunk_units.fns,
		    out.nic, out.nic_at);
	/* The NIC measured on this box, this boot's last. */
	if (monitor_nicm.g >= 0) {
		(void)strlcpy(out.measure_addr, monitor_nicm.id.addr,
		    sizeof(out.measure_addr));
		out.measure_vendor = (uint16_t)monitor_nicm.id.vendor;
		out.measure_device = (uint16_t)monitor_nicm.id.device;
		out.measure_step = monitor_nicm.step;
		out.measure_fail = monitor_nicm.fail;
		if (monitor_nicm.step == HELPER_NICM_STEP_OK) {
			struct net_trunk_waiter	w[MONITOR_MAX_SESSIONS];

			monitor_waiters(w);
			out.measure_ends = (uint32_t)net_trunk_waits_n(w,
			    MONITOR_MAX_SESSIONS);
		}
	}
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (!msessions[i].active)
			continue;
		if (msessions[i].port.fd >= 0) {
			out.on_switch++;
			live++;
			(void)strlcpy(out.port_name[i], msessions[i].name,
			    sizeof(out.port_name[i]));
		} else if (msessions[i].nat)
			out.on_tap++;
		else
			out.without++;
	}
	if (monitor_backup.fd >= 0)
		(void)strlcpy(out.port_name[NET_TAG_BACKUP - 1], "(backup)",
		    sizeof(out.port_name[0]));
	if (monitor_uplink.fd >= 0)
		(void)strlcpy(out.port_name[NET_TAG_UPLINK - 1], "(dev.vm)",
		    sizeof(out.port_name[0]));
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
		    HELPER_NET_TRUNK_NO_VMM : privsep_dns_bad ?
		    HELPER_NET_TRUNK_DNS : privsep_ntp.bad ?
		    HELPER_NET_TRUNK_NTP : HELPER_NET_TRUNK_OFF;
	else
		out.trunk = net_trunk_due_ms(&monitor_trunk, live, now) ==
		    NET_TRUNK_NOT_DUE ? HELPER_NET_TRUNK_IDLE :
		    HELPER_NET_TRUNK_WAIT;
	if (privsep_byol)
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
	return (send_record(ctl_fd, &out, sizeof(out)));
}
/*
 * The kernel's uevents, heard by uevent_relay_pump on the loop's socket,
 * -1 when none: the box's init's for the run (a power_supply event polls
 * the battery), allow_hotplug's too.  Re-sent to libudev-zero's group for the
 * run with allow_hotplug; otherwise only until uevent_relay_until --
 * MONITOR_WAKE_MS after a sleep's wake, or MONITOR_SCAN_MS from F7's scan --
 * and only the devices whose stamp is kept, a USB one authorized; an ACCEPT
 * inside it alone.  uevent_wake_until is a CHECK's window: those, and a VT's
 * return's, which relays and authorizes nothing.
 *
 * The boot: the box's init takes every device until monitor_boot_until,
 * MONITOR_BOOT_MS after the last USB device's add or input's CHECK; every
 * uevent is relayed, every CHECK taken.  With allow_hotplug=0 it waits for
 * the compositor's first CHECK (MONITOR_BOOT_WAIT), so a slow start refuses
 * no boot input.  Then, with allow_hotplug=0, device_shut; and 0.
 */
#define MONITOR_WAKE_MS	10000
#define MONITOR_SCAN_MS	30000
#define MONITOR_BOOT_MS	11000
#define MONITOR_BOOT_WAIT	LLONG_MAX	/* no input's CHECK yet */
static int		uevent_fd = -1;
static long long	uevent_wake_until;	/* ms; 0 for no window */
static long long	uevent_relay_until;	/* ms: a wake's or a scan's */
static long long	monitor_boot_until;	/* ms; 0 once the boot is in */
static struct monitor_shut	monitor_shut;	/* the boot's SHUT, owed */
static int		uevent_relay_open(void);
static int		monitor_node_dir(char *, size_t);

/*
 * The stamps of the dom0's devices: every USB device present when the
 * boot window closed, hubs too, each input the compositor took at boot,
 * each device F7's scan accepted; each a hash of the cheap attributes,
 * and of those and the strings.
 */
#define DEVICE_STAMPS	64
static struct {
	uint8_t	cheap[SHA256_LEN];
	uint8_t	full[SHA256_LEN];
} device_stamps[DEVICE_STAMPS];
static int	device_nstamps;

/* A port's name fits DEVICE's name (sys_usb_port_ok). */
_Static_assert(SYS_USB_PORT == HELPER_DEVICE_NAME, "a USB port's name");

/*
 * The stamp of the device name names, under sysroot (/sys), SHA-256: an
 * input node's sysname ("event" and digits), the device behind it, or a
 * USB device's port.  A USB device's: its port path (the device's
 * directory's name), idVendor, idProduct, bcdDevice and the class triple
 * into cheap, then on with serial, manufacturer and product into full
 * when strings (read under the device's lock: only when the cheap one
 * matched; cached at enumeration, an unauthorized device's too).  Any
 * other input's (i8042, i2c-hid, the lid): the path of its inputN's parent
 * under devices (inputN is renumbered on a probe, its parent is not), the
 * inputN's name and id, into both.  An attribute absent counts as empty.  0,
 * 1 when name is neither or lies outside devices, -1 when unreadable.
 */
static void	device_hash(const char *, const char *, const char *const [],
		    size_t, size_t, uint8_t [SHA256_LEN], uint8_t [SHA256_LEN]);
static int	device_stamps_do(const char *, uint32_t, const uint8_t [SHA256_LEN],
		    const uint8_t [SHA256_LEN]);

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
	const char			*v[BUS_DEV_ATTRS + BUS_DEV_STRS];
	char				 path[PATH_MAX], ev[PATH_MAX], where[PATH_MAX];
	char				 dev[PATH_MAX], top[PATH_MAX];
	char				 buf[BUS_DEV_ATTRS + BUS_DEV_STRS][256];
	char				*p;
	size_t				 i, toplen, nattr, ncheap;
	ssize_t				 n;
	int				 fd, r, port;

	_Static_assert(sizeof(usb) / sizeof(usb[0]) == BUS_DEV_ATTRS +
	    BUS_DEV_STRS && sizeof(inp) / sizeof(inp[0]) <= sizeof(usb) /
	    sizeof(usb[0]), "a stamp's values, a record's fields");
	port = sys_usb_port_ok(name);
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
	if (dev[0] != '\0') {
		attr = usb;
		nattr = sizeof(usb) / sizeof(usb[0]);
		ncheap = 6;			/* the strings after */
		(void)strlcpy(where, strrchr(dev, '/') + 1, sizeof(where));
	} else {
		attr = inp;
		nattr = ncheap = sizeof(inp) / sizeof(inp[0]);
		(void)strlcpy(dev, ev, sizeof(dev));
		*strrchr(dev, '/') = '\0';	/* inputN */
		p = strrchr(dev, '/');
		if ((size_t)(p - dev) <= toplen)
			return (1);
		*p = '\0';			/* its parent */
		(void)strlcpy(where, dev + toplen, sizeof(where));
		*p = '/';
	}
	if (!strings)
		nattr = ncheap;
	for (i = 0; i < nattr; i++) {
		buf[i][0] = '\0';
		v[i] = buf[i];
		r = snprintf(path, sizeof(path), "%s/%s", dev, attr[i]);
		if (r >= 0 && (size_t)r < sizeof(path) &&
		    (fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
			n = read(fd, buf[i], sizeof(buf[i]) - 1);
			(void)close(fd);
			buf[i][n > 0 ? n : 0] = '\0';
			buf[i][strcspn(buf[i], "\n")] = '\0';
		}
	}
	device_hash(attr == usb ? "usb" : "input", where, v, nattr, ncheap,
	    cheap, full);
	return (0);
}

/*
 * The stamp of what a device is (tag), where (its port, or its input's
 * parent) and its values, SHA-256, each with its NUL: tag, where and the
 * first ncheap of the n values into cheap, then on with the rest into
 * full; with no more than ncheap, cheap is full.
 */
static void
device_hash(const char *tag, const char *where, const char *const v[],
    size_t n, size_t ncheap, uint8_t cheap[SHA256_LEN],
    uint8_t full[SHA256_LEN])
{
	struct sha256_ctx	c, s;
	size_t			i;

	sha256_init(&c);
	sha256_update(&c, tag, strlen(tag) + 1);
	sha256_update(&c, where, strlen(where) + 1);
	for (i = 0; i < n; i++) {
		if (i == ncheap) {
			s = c;
			sha256_final(&s, cheap);
		}
		sha256_update(&c, v[i], strlen(v[i]) + 1);
	}
	sha256_final(&c, full);
	if (n <= ncheap)
		memcpy(cheap, full, SHA256_LEN);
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
		if (i == device_nstamps)
			return (1);
	}
	if (device_stamp(sysroot, name, 1, cheap, full) != 0)
		return (1);
	return (device_stamps_do(name, mode, cheap, full));
}

/* A dev.vm device's record hashed (device_hash), its fields in order. */
static void
device_vm_hash(const struct bus_dev_usb *u, const char *tag,
    const char *where, uint8_t cheap[SHA256_LEN], uint8_t full[SHA256_LEN])
{
	const char	*v[BUS_DEV_ATTRS + BUS_DEV_STRS];
	size_t		 i;

	for (i = 0; i < BUS_DEV_ATTRS; i++)
		v[i] = u->attr[i];
	for (i = 0; i < BUS_DEV_STRS; i++)
		v[BUS_DEV_ATTRS + i] = u->str[i];
	device_hash(tag, where, v, BUS_DEV_ATTRS + BUS_DEV_STRS,
	    BUS_DEV_ATTRS, cheap, full);
}

/*
 * A dev.vm device's stamp, of its record as the compositor holds it
 * (bus_dev_usb's fields, in device_stamp's order, "devvm" for "usb": no
 * port of dev.vm's is the dom0's), kept, dropped or checked as
 * device_stamp_keep's.  0 for taken, dropped or kept, 1 for no or a
 * record not valid.
 */
int
device_vm_keep(const struct bus_dev_usb *u, uint32_t mode)
{
	uint8_t	cheap[SHA256_LEN], full[SHA256_LEN];

	if (bus_msg_validate_dev_usb(u) != 0 || !sys_usb_port_ok(u->port))
		return (1);
	device_vm_hash(u, "devvm", u->port, cheap, full);
	return (device_stamps_do(u->port, mode, cheap, full));
}

/*
 * The adapter's identity, which the uplink's consent names: its record
 * hashed with no port, so it is the adapter in any of dev.vm's ports.
 */
_Static_assert(SHA256_LEN == MONITOR_UPLINK_ID, "an identity is a SHA-256");
static void
monitor_uplink_id(const struct bus_dev_usb *u, uint8_t id[SHA256_LEN])
{
	uint8_t	cheap[SHA256_LEN];

	device_vm_hash(u, "uplink", "", cheap, id);
}

/*
 * ACCEPT, REMOVE of dev.vm's device u, as device_accept of the dom0's:
 * one not authorized (ACCEPT) or authorized (REMOVE), still the id F7
 * drew, stamped or its stamp dropped (device_vm_keep); dev.vm is told by
 * the compositor on the yes.  0, or 1 for no.
 */
int
device_vm_accept(const struct bus_dev_usb *u, uint32_t id, uint32_t mode)
{
	uint32_t	have;
	int		on = mode == HELPER_DEVICE_ACCEPT;

	if (bus_msg_validate_dev_usb(u) != 0 || (mode != HELPER_DEVICE_ACCEPT &&
	    mode != HELPER_DEVICE_REMOVE) || (u->authorized != 0) == on)
		return (1);
	have = (uint32_t)strtoul(u->attr[BUS_DEV_VENDOR], NULL, 16) << 16 |
	    (uint32_t)strtoul(u->attr[BUS_DEV_PRODUCT], NULL, 16);
	if (id == 0 || id != have)
		return (1);
	return (device_vm_keep(u, on ? HELPER_DEVICE_TAKE :
	    HELPER_DEVICE_REMOVE));
}

/*
 * The kept stamps: TAKE keeps (cheap, full), REMOVE drops it, CHECK
 * finds it, by full; name the device's, for a full set's words.  0 for
 * taken, dropped or found, 1 for no.
 */
static int
device_stamps_do(const char *name, uint32_t mode,
    const uint8_t cheap[SHA256_LEN], const uint8_t full[SHA256_LEN])
{
	int	i;

	if (mode != HELPER_DEVICE_CHECK && mode != HELPER_DEVICE_TAKE &&
	    mode != HELPER_DEVICE_REMOVE)
		return (1);
	for (i = 0; i < device_nstamps; i++)
		if (memcmp(full, device_stamps[i].full, SHA256_LEN) == 0) {
			if (mode == HELPER_DEVICE_REMOVE)
				device_stamps[i] =
				    device_stamps[--device_nstamps];
			return (0);
		}
	if (mode == HELPER_DEVICE_CHECK)
		return (1);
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

/* val into the sysfs file sysroot/rel; 0, or -1 unsaid. */
static int
device_put(const char *sysroot, const char *rel, const char *val)
{
	char	path[PATH_MAX];
	int	r;

	r = snprintf(path, sizeof(path), "%s/%s", sysroot, rel);
	if (r < 0 || (size_t)r >= sizeof(path) || sys_put(path, val) != 0)
		return (-1);
	return (0);
}

/* device_put, a failure said: 0, or -1. */
static int
device_write(const char *sysroot, const char *rel, const char *val)
{
	if (device_put(sysroot, rel, val) != 0) {
		warn("monitor: %s", rel);
		return (-1);
	}
	return (0);
}

/* "0" into sysroot/rel, a failure said unless quiet: 0, or -1. */
static int
device_off(const char *sysroot, const char *rel, int quiet)
{
	if (quiet)
		return (device_put(sysroot, rel, "0"));
	return (device_write(sysroot, rel, "0"));
}

/*
 * SHUT: the boot window closed.  USB authorization off -- usbcore's default,
 * for a root hub that comes later, and each root hub's -- so a device plugged
 * from now on enumerates but binds no driver until accepted; and every USB
 * device present, hubs too, stamped ("Every USB device present").  0, 1 when
 * a write failed (said).  again: a failed SHUT's retry (monitor_shut_tick),
 * the writes alone, unsaid; nothing stamped, as a device plugged since is no
 * boot device.
 */
int
device_shut(const char *sysroot, int again)
{
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX], rel[PATH_MAX];
	int		 no = 0;

	if (device_off(sysroot, "module/usbcore/parameters/"
	    "authorized_default", again) != 0)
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
			if (device_off(sysroot, rel, again) != 0)
				no = 1;
		} else if (!again && sys_usb_port_ok(de->d_name))
			(void)device_stamp_keep(sysroot, de->d_name,
			    HELPER_DEVICE_TAKE);
	}
	(void)closedir(d);
	return (no);
}

/*
 * The boot's SHUT, while owed: again each pass, its writes alone after the
 * first; a failed spell said once and ALERT_USB_SHUT raised once, a SHUT
 * that holds after one said too.
 */
void
monitor_shut_tick(struct monitor_shut *s, struct mon_async *m,
    const char *sysroot, uint64_t now)
{
	if (!s->owed)
		return;
	if (device_shut(sysroot, s->said) == 0) {
		if (s->said)
			warnx("monitor: USB authorization off");
		s->owed = s->said = 0;
		return;
	}
	if (s->said)
		return;
	s->said = 1;
	warnx("monitor: USB authorization not all off; again each pass");
	mon_async_raise(m, ALERT_USB_SHUT, ALERT_OBJ_NONE, NULL, now);
}

/*
 * ACCEPT: the USB device at port, unauthorized and still the id F7 drew
 * (vendor << 16 | product), stamped and authorized: its drivers bind.
 * REMOVE: one authorized, its stamp dropped and its authorization off: its
 * drivers unbind, and a wake does not take it back.  0, 1 when port is not a
 * USB device, is another id or already so, or the stamp or the write fails.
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

	if (!sys_usb_port_ok(port))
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
 * drivers then binding; the usb subsystem's are never re-sent.  The input
 * subsystem's: every remove (libinput keeps a dead device's syspath
 * otherwise, and takes no new one on it), and an event node's add whose stamp
 * is kept.
 */
int
uevent_wake_pass(const char *sysroot, const char *buf, size_t len)
{
	const char	*p, *action, *subsys, *name;
	char		 rel[PATH_MAX];

	action = sys_uevent_field(buf, len, "ACTION");
	subsys = sys_uevent_field(buf, len, "SUBSYSTEM");
	if (strcmp(subsys, "usb") == 0) {
		if (strcmp(action, "add") == 0 &&
		    strcmp(sys_uevent_field(buf, len, "DEVTYPE"),
		    "usb_device") == 0 &&
		    (p = strrchr(sys_uevent_field(buf, len, "DEVPATH"),
		    '/')) != NULL &&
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
	name = sys_uevent_field(buf, len, "DEVNAME");
	if (strcmp(action, "add") != 0 || strncmp(name, "input/", 6) != 0)
		return (0);
	return (device_stamp_keep(sysroot, name + 6, HELPER_DEVICE_CHECK) ==
	    0);
}

/*
 * DEVICE: the body, the mode done, the status said.  A CHECK is taken in the
 * boot, and a yes after it only inside a window, a wake's, a VT's return's or
 * a scan's: outside one, a device copying a kept stamp is not taken.  An
 * ACCEPT only in a wake's or a scan's.  SCAN is the box's init's alone,
 * and only with allow_hotplug=0 ("No, as today"): authorization stays on
 * otherwise.  REMOVE is the box's init's, either way ("just mark it
 * removed").  KEPT, a port's, at any time: F7's detail asks, nothing
 * taken.  TAKE and SHUT are the monitor's own now, refused.  A bad body
 * is a no; the stream stays in step.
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
	struct mon_slots		 in;
	uint32_t			 k;
	int				 i, rv = -1;

	memset(&in, 0, sizeof(in));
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
				setbit(in.b, i);
	}
	monitor_screen_in_scene = in;
	rv = send_status(ctl_fd, body->n <= HELPER_SCENE_NAMES ? 0 : 1);
out:
	free(body);
	return (rv);
}

static int
handle_device(int ctl_fd)
{
	static const char	*what[] = { "a bad mode", "take", "check",
				    "shut", "scan", "accept", "end", "remove", "kept" };
	struct helper_device	body;
	long long		now;
	int			no = 1, gated, plain, vm;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		warnx("monitor: failed to read DEVICE body");
		return (-1);	/* stream dead */
	}
	body.name[sizeof(body.name) - 1] = '\0';
	now = monitor_now_ms();
	gated = monitor_time_init && !privsep_allow_hotplug;
	plain = body.id == 0;		/* every mode's but ACCEPT's, REMOVE's */
	/*
	 * dev.vm's device (vm, its port not ""): name "", its record valid
	 * before a field is read, under the same windows; never the boot's
	 * (dev.vm starts after its window), never a scan's start or end.
	 */
	body.vm.port[sizeof(body.vm.port) - 1] = '\0';
	vm = body.vm.port[0] != '\0';
	if (vm && (body.name[0] != '\0' ||
	    bus_msg_validate_dev_usb(&body.vm) != 0 ||
	    !sys_usb_port_ok(body.vm.port)))
		no = 1;
	else if (plain && body.mode == HELPER_DEVICE_CHECK &&
	    monitor_boot_until != 0) {
		if (!vm) {
			no = device_stamp_keep("/sys", body.name,
			    HELPER_DEVICE_TAKE);
			monitor_boot_until = now + MONITOR_BOOT_MS;
		}
	} else if (plain && body.mode == HELPER_DEVICE_CHECK &&
	    now < uevent_wake_until)
		no = vm ? device_vm_keep(&body.vm, body.mode) :
		    device_stamp_keep("/sys", body.name, body.mode);
	else if (!vm && plain && body.mode == HELPER_DEVICE_SCAN && gated) {
		if (uevent_fd < 0)
			uevent_fd = uevent_relay_open();
		if (uevent_fd >= 0) {
			if (uevent_wake_until < now + MONITOR_SCAN_MS)
				uevent_wake_until = now + MONITOR_SCAN_MS;
			if (uevent_relay_until < now + MONITOR_SCAN_MS)
				uevent_relay_until = now + MONITOR_SCAN_MS;
			no = 0;
		}
	} else if (!vm && plain && body.mode == HELPER_DEVICE_END && gated) {
		if (uevent_wake_until > now)
			uevent_wake_until = now;
		if (uevent_relay_until > now)
			uevent_relay_until = now;	/* nothing relayed */
		no = 0;
	} else if ((body.mode == HELPER_DEVICE_ACCEPT && gated &&
	    now < uevent_relay_until) || (body.mode == HELPER_DEVICE_REMOVE &&
	    monitor_time_init))
		no = vm ? device_vm_accept(&body.vm, body.id, body.mode) :
		    device_accept("/sys", body.name, body.id, body.mode);
	else if (plain && body.mode == HELPER_DEVICE_KEPT &&
	    (vm || sys_usb_port_ok(body.name)))
		no = vm ? device_vm_keep(&body.vm, HELPER_DEVICE_CHECK) :
		    device_stamp_keep("/sys", body.name, HELPER_DEVICE_CHECK);
	warnx("monitor: device %s%s: %s: %s", body.vm.port[0] != '\0' ?
	    "dev.vm " : "", body.vm.port[0] == '\0' ? body.name :
	    sys_usb_port_ok(body.vm.port) ? body.vm.port : "?",
	    body.mode <= HELPER_DEVICE_KEPT ? what[body.mode] : what[0],
	    no ? "no" : "yes");
	return (send_status(ctl_fd, no ? 1 : 0));
}

/* How long the trunk's end may take before a sleep that cuts its NICs. */
#define MONITOR_SLEEP_TRUNK_MS	10000

/*
 * Before a sleep that cuts a card's power (mon_scrub_sleep_cuts): the
 * trunk, if it holds NICs, ended and reaped here, by its pid -- its NICs
 * to the hold, none in use across the sleep -- and raised to no glass, as
 * the sleep is the user's.  The tick starts the next after the wake, once
 * its NICs are at rest again, and the plan is replayed.  0, or -1 when it
 * was not reaped in MONITOR_SLEEP_TRUNK_MS (its end left to the loop).
 */
static int
monitor_trunk_sleep_end(void)
{
	struct timespec	 ts = { 0, 10 * 1000 * 1000 };
	pid_t		 pid = monitor_trunk.pid, w = 0;
	uint32_t	 code;
	int		 status, ms;

	if (pid == -1 || monitor_trunk_units.g[0] < 0)
		return (0);
	monitor_trunk_kill("ends for the sleep, which cuts its NICs' power");
	for (ms = 0; ms < MONITOR_SLEEP_TRUNK_MS; ms += 10) {
		if ((w = waitpid(pid, &status, WNOHANG)) == pid ||
		    (w == -1 && errno != EINTR))
			break;
		(void)nanosleep(&ts, NULL);
	}
	if (w != pid) {
		warnx("trunk: pid %d not reaped in %d ms", (int)pid,
		    MONITOR_SLEEP_TRUNK_MS);
		return (-1);
	}
	code = net_trunk_reaped(&monitor_trunk, pid, status,
	    (uint64_t)monitor_now_ms());
	monitor_trunk_gone(status, code, 0);
	return (0);
}

/*
 * The networks whose keys went to the net VM this boot (mon_wifi_given):
 * CHOOSE, on each scan, answers past the cap with none.  The operator's
 * first unlock after a wake from sleep starts it again: a new place, and
 * the operator there, which a wake alone (a bag, the RTC) is not.
 */
static struct mon_wifi_given	monitor_wifi_given;
static int			monitor_wifi_slept;

/* CLOCK_BOOTTIME less CLOCK_MONOTONIC, in ms: what the box slept so far. */
static long long
monitor_sleep_gap(void)
{
	struct timespec	b, m;

	if (clock_gettime(CLOCK_BOOTTIME, &b) != 0 ||
	    clock_gettime(CLOCK_MONOTONIC, &m) != 0)
		return (0);
	return (((long long)b.tv_sec - m.tv_sec) * 1000 +
	    ((long long)b.tv_nsec - m.tv_nsec) / 1000000);
}

/*
 * SLEEP: "mem" to /sys/power/state, which returns on the wake; the machine
 * chooses what mem is (/sys/power/mem_sleep).  The compositor has the lock
 * drawn first.  Only the box's init, the appliance's monitor
 * (monitor_time_init: PID 1 of the first PID namespace, not of an unshare's):
 * byol's or a test's init's never sleeps the host it runs on.  No body;
 * the reply is a status, or the error.  The relay is bound before the
 * write, so what the kernel says of a resume's devices while userspace
 * is frozen waits in its socket, and runs MONITOR_WAKE_MS after the
 * wake.  A GPU in a guest refuses a sleep that cuts its power; the
 * trunk's NICs end with the trunk first (monitor_trunk_sleep_end).
 * After the write, the kernel's reason, a line
 * each (mon_sleep_why).  Wake off across the write for each PCI function and
 * USB device with no keyboard below it, back after it (mon_sleep_wake_off),
 * what is off, kept and left on said; the ACPI wake list, what is still on,
 * said at the first sleep.
 */
_Static_assert(MON_SLEEP_LINE <= HELPER_SLEEP_WHY &&
    HELPER_SLEEP_WHY <= HELPER_ERR_MAX, "a sleep's line fits the reply");

/*
 * END: the box is going down (privsep_async_end): libtt told, then
 * answered, so no new point or copy starts, a running copy ends, and the
 * sessions the compositor stops after the answer get their last points
 * (tt_ending).  A crash's end never says so: a VM killed would put a
 * disk not shut down over its hour's quiesced point.  No body.
 */
static int
handle_end(int ctl_fd)
{
	warnx("monitor: the box is going down");
	tt_ending(monitor_tt);
	return (send_status(ctl_fd, 0) != 0 ? -1 : 0);
}

static int
handle_sleep(int ctl_fd)
{
	struct mon_sleep_stats	 st, after;
	struct mon_sleep_why	 why;
	struct mon_sleep_wake	 wk;
	static int		 said_wake;
	char			 err[HELPER_ERR_MAX], wake[512];
	long long		 gap;
	int			 fd, g, i, opened, werr;

	if (!monitor_time_init) {
		warnx("monitor: sleep refused: not box init");
		send_error(ctl_fd, "sleep refused: not box init");
		return (0);
	}
	if (mon_nicm_sleep_refused(&monitor_nicm) != NULL) {
		(void)strlcpy(err, mon_nicm_sleep_refused(&monitor_nicm),
		    sizeof(err));
		warnx("monitor: %s", err);
		send_error(ctl_fd, err);
		return (0);
	}
	if ((g = mon_scrub_sleep_kills(&devs, "/sys")) >= 0) {
		(void)snprintf(err, sizeof(err), "sleep refused: GPU %s in VM, "
		    "power cut", devs.fn[devs.g[g].fi].addr);
		warnx("monitor: %s", err);
		send_error(ctl_fd, err);
		return (0);
	}
	if (mon_scrub_sleep_cuts("/sys") && monitor_trunk_sleep_end() != 0) {
		(void)strlcpy(err, "sleep refused: net VM not ended",
		    sizeof(err));
		warnx("monitor: %s", err);
		send_error(ctl_fd, err);
		return (0);
	}
	if (uevent_fd < 0)
		uevent_fd = uevent_relay_open();
	mon_sleep_wake_off("/sys", &wk);
	if (wk.incap > 0)
		warnx("monitor: sleep: inputs cap: %d of %d", MON_SLEEP_INPUTS,
		    wk.incap);
	if (wk.off[0] != '\0')
		warnx("monitor: sleep: %s", wk.off);
	if (wk.kept[0] != '\0')
		warnx("monitor: sleep: %s", wk.kept);
	if (wk.left[0] != '\0')
		warnx("monitor: sleep: %s", wk.left);
	if (!said_wake && mon_sleep_wake_enabled("/proc", wake,
	    sizeof(wake)) == 0) {
		warnx("monitor: sleep: %s", wake);
		said_wake = 1;
	}
	gap = monitor_sleep_gap();
	warnx("monitor: sleeping");
	mon_sleep_stats("/sys", &st);
	werr = errno = 0;
	if ((fd = open("/sys/power/state", O_WRONLY | O_CLOEXEC)) < 0 ||
	    write(fd, "mem", 3) != 3)
		werr = errno != 0 ? errno : EIO;
	if ((opened = fd >= 0))
		(void)close(fd);
	mon_sleep_stats("/sys", &after);
	if (mon_sleep_wake_back("/sys", &wk) != 0)
		for (i = 0; i < wk.n; i++)
			if (wk.dev[i].lost != 0)
				warnx("monitor: sleep: wake not restored: %s%s",
				    wk.dev[i].addr, wk.dev[i].lost ==
				    MON_SLEEP_LOST_CHANGED ? " changed" : "");
	mon_sleep_why("/sys", "/proc", &st, &after, opened, werr,
	    (monitor_sleep_gap() - gap) / 1000, &why);
	for (i = 0; i < why.n; i++)
		warnx("monitor: sleep: %s", why.line[i]);
	if (werr != 0) {
		send_error(ctl_fd, why.line[0]);
		return (0);
	}
	warnx("monitor: awake");
	monitor_wifi_slept = 1;
	if (!privsep_allow_hotplug && uevent_fd >= 0) {
		uevent_wake_until = uevent_relay_until = monitor_now_ms() +
		    MONITOR_WAKE_MS;
		warnx("monitor: the stamped devices back for %d s",
		    MONITOR_WAKE_MS / 1000);
	}
	memset(err, 0, sizeof(err));
	(void)strlcpy(err, why.line[0], HELPER_SLEEP_WHY);
	return (send_record(ctl_fd, err, HELPER_SLEEP_WHY));
}

_Static_assert(HELPER_DISK_SESSIONS == MONITOR_MAX_SESSIONS,
    "a session a row");

/* What an image's backing file takes, path in dfd ("": dfd itself). */
static uint64_t
monitor_disk_bytes(int dfd, const char *path)
{
	struct stat	st;

	return (dfd >= 0 && fstatat(dfd, path, &st, path[0] == '\0' ?
	    AT_EMPTY_PATH : AT_SYMLINK_NOFOLLOW) == 0 ?
	    (uint64_t)st.st_blocks * 512 : HELPER_DISK_UNREAD);
}

/* A session's kind as DISK_STATUS says it. */
static uint32_t
monitor_disk_kind(int kind)
{
	return (kind == SESSION_KIND_VM ? HELPER_DISK_VM :
	    kind == SESSION_KIND_CONTAINER ? HELPER_DISK_CONTAINER :
	    HELPER_DISK_DAEMON);
}

/*
 * A stopped session's image, label in the store sfd: no device, what its
 * backing file takes, and its newest copy (root: a container's root's,
 * its own record's) into img; its place into pl.
 */
static void
monitor_disk_unmapped(int sfd, const char *session, const char *label,
    int root, struct helper_disk_image *img, struct helper_disk_place *pl)
{
	img->dev = 0;
	img->bytes = monitor_disk_bytes(sfd, label);
	tt_place_stopped(monitor_tt, session, root ? label : NULL, pl);
	memcpy(img->last, pl->last, sizeof(pl->last));
}

/*
 * DISK_STATUS's stopped sessions: each of the world's pins with no
 * session running, its kind and images as its pin names them, each from
 * the store and its record; its place its home's (a VM's disk's).  A
 * running session is a pin's (session_pin_ok, pins armed; with none
 * armed, none stopped), so the rows never pass the sessions' bound.
 * Pins gone bad launch nothing (session_pin_ok): none said.  Rescue has
 * no points (monitor_tt_root), and a shape's pin is its starts', each
 * used once on a read-only disk: no row.
 */
static void
monitor_disk_stopped(struct helper_disk_status *out)
{
	struct helper_disk_session	*s;
	struct helper_disk_place	 pl;
	const char			*root, *home;
	size_t				 p;
	int				 i, up, sfd;

	if (privsep_pins.bad)
		return;
	sfd = tth_store_open(NULL);
	for (p = 0; p < privsep_pins.n && out->n < HELPER_DISK_SESSIONS; p++) {
		/* As session_pin_ok names them: case aside. */
		for (i = 0, up = 0; i < MONITOR_MAX_SESSIONS && !up; i++)
			up = msessions[i].active && strcasecmp(
			    msessions[i].name, privsep_pins.pin[p].name) == 0;
		if (up || monitor_is_rescue(privsep_pins.pin[p].name) ||
		    privsep_pins.pin[p].sclass == SESSION_CLASS_DISPOSABLE)
			continue;
		s = &out->s[out->n++];
		(void)strlcpy(s->name, privsep_pins.pin[p].name,
		    sizeof(s->name));
		s->stopped = 1;
		s->kind = monitor_disk_kind(privsep_pins.pin[p].kind);
		root = monitor_pin_label(s->name, 1);
		home = monitor_home_label(s->name);
		/* A VM's disk holds its home: its points are the session's. */
		if (s->kind == HELPER_DISK_VM && root != NULL)
			monitor_disk_unmapped(sfd, s->name, root, 0,
			    &s->img[s->nimg++], &s->place);
		if (s->kind == HELPER_DISK_CONTAINER && root != NULL)
			monitor_disk_unmapped(sfd, s->name, root, 1,
			    &s->img[s->nimg++], &pl);
		if (s->kind == HELPER_DISK_CONTAINER && home != NULL)
			monitor_disk_unmapped(sfd, s->name, home, 0,
			    &s->img[s->nimg++], &s->place);
		out->nimg += s->nimg;
	}
	if (sfd >= 0)
		(void)close(sfd);
}

/* One mapped image: its dm device and what its backing file takes. */
static void
monitor_disk_image(const struct dmcrypt *dc, struct helper_disk_image *img)
{
	img->dev = (uint64_t)dc->dev;
	img->bytes = monitor_disk_bytes(dc->img_fd, "");
}

/*
 * The sensors: the monitor's reader child's (monitor_sense), as a firmware's
 * read -- Dell SMM, a ThinkPad's or a NUC's EC, an ASUS or HP WMI method, an
 * ACPI zone -- takes seconds, and a loop that waits on it waits with every
 * client ("ec is dog slow and must run async").  Every hwmon's every reading,
 * fans, temperatures, voltages, currents and power, then the batteries
 * (monitor_power), in one pass each MONITOR_SENSOR_MS ("read all fans every 5
 * or 10 second"; "the same for temps and other readings"), whether F8 is open
 * or not ("always so we can later react"); SENSOR_STATUS hands the last pass
 * the monitor took to F8.
 */
#define MONITOR_SENSOR_MS	5000
#define MONITOR_SENSOR_HWMONS	64	/* the hwmons looked at, in order */
#define MONITOR_SENSOR_CHANS	32	/* a kind's files looked at, per hwmon */
static struct helper_sensor_status	monitor_sensor_status = {
	.p = MONITOR_POWER_NONE		/* till the battery's first record */
};
static long long			monitor_sensor_next;

static int
monitor_sensor_cmp(const void *a, const void *b)
{
	unsigned int	x = *(const unsigned int *)a;
	unsigned int	y = *(const unsigned int *)b;

	return (x < y ? -1 : x > y);
}

/*
 * The numbers N of the names pre N suf ("hwmon" N, "temp" N "_input") in
 * the directory dir, into n[], in order, at most max: their count.  N is
 * digits alone, and suf ends the name.
 */
static int
monitor_sensor_list(const char *dir, const char *pre, const char *suf,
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
	qsort(n, (size_t)k, sizeof(n[0]), monitor_sensor_cmp);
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
	/* Its driver now: one may have bound since the scan (dev.vm's xHCI). */
	gpu_driver(sysroot, f->addr, f->drv, sizeof(f->drv));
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

/* Each function of unit g held: 1 when each is, else 0. */
static int
dev_hold_unit(const char *sysroot, struct dev_box *box, size_t g)
{
	size_t	j;
	int	held = 1;

	for (j = 0; j < box->n; j++)
		if (dev_of_unit(box, g, j)) {
			if (!box->fn[j].held)
				gpu_hold_fn(sysroot, &box->fn[j]);
			held = held && box->fn[j].held;
		}
	return (held);
}

/*
 * Every NIC's unit, its IOMMU group, display GPU or none: the dom0 has
 * no NIC driver, and the net VM takes them.  Only a group of network
 * functions alone: one that also holds another device (an xHCI, a disk, the
 * chipset) stays the dom0's, and its NIC, not held, goes to no VM.  Said.
 */
static void
net_hold_groups(const char *sysroot, struct dev_box *box)
{
	struct dev_one	*o;
	size_t		 g;
	int		 with;

	for (g = 0; g < box->ng; g++) {
		o = &box->g[g];
		if (!gpu_is_net(&box->fn[o->fi]))
			continue;
		if (!dev_net_alone(box, g, &with)) {
			warnx("gpu: %s: %s: not held, no VM gets it",
			    box->fn[o->fi].addr, with >= 0 ? "its IOMMU group "
			    "holds more than NICs" : "no IOMMU group");
			continue;
		}
		(void)dev_hold_unit(sysroot, box, g);
	}
}

const struct dev_box *
device_box(void)
{
	return (&devs);
}

/* Each check GPU g failed or left unproven, in words, one line. */
static void
gpu_report_gate(const struct dev_box *box, size_t g)
{
	const struct dev_one	*o = &box->g[g];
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
 * The gate on each held GPU of the box device_gpu_hold kept, each said in
 * a line: plain attributes, no config space, so nothing held is woken.
 * Byol's or a test's init's box holds none.
 */
void
device_gpu_gate(const char *sysroot)
{
	struct dev_box	*box = &devs;
	size_t		 i;

	for (i = 0; i < box->ng; i++)
		if (dev_box_usable(box, i) && (int)box->g[i].fi != box->disp &&
		    box->fn[box->g[i].fi].held) {
			gpu_gate(sysroot, box, i, GPU_EXPECT_STUB);
			gpu_report_gate(box, i);
		}
}

/*
 * Whether a USB device of <sysroot>/bus/usb/devices (a port's, not a root
 * hub's or an interface's) sits under a member of unit g.  A member whose
 * path does not resolve, or a list unread, may have one: 1, fail closed.
 */
static int
devvm_usb_under(const char *sysroot, const struct dev_box *box, size_t g)
{
	size_t	j, n;

	for (j = 0; j < box->n; j++)
		if (dev_of_unit(box, g, j) && (sys_usb_under(sysroot,
		    box->fn[j].addr, NULL, 0, &n) != 0 || n > 0))
			return (1);
	return (0);
}

/*
 * dev.vm's units of the box at the boot window's close (dev_vm=1 in
 * dom0.conf): each xHCI's, not on Thunderbolt, its group what dev.vm may
 * take (dev_usb_alone), with no USB device on it, and the gate refusing it
 * nothing a hold answers, held whole as a NIC's is, then gated; the cycle
 * readies it.  What was there at boot stays the dom0's, as allow_hotplug=0
 * keeps it: the keyboard, the mouse, the stick the dom0 booted from, a
 * backup place; and one the gate refuses, which no VM could take.  Said.
 * Each xHCI's place recorded (HELPER_USB_*), with dev_vm=0 (on 0) as off.
 * Once a boot, in the loop: each unbind is xhci_hcd's.
 * XXX a unit held in part goes back to its drivers, its ports live.
 */
void
device_devvm_hold(const char *sysroot, int on)
{
	struct dev_box	*box = &devs;
	const char	*addr;
	size_t		 g;
	int		 with;

	for (g = 0; g < box->ng; g++) {
		if (box->g[g].where != GPU_USB || !dev_box_usable(box, g))
			continue;
		addr = box->fn[box->g[g].fi].addr;
		if (!on) {
			box->g[g].usb = HELPER_USB_OFF;
			continue;
		}
		if (!dev_usb_alone(box, g, &with)) {
			box->g[g].usb = with >= 0 ? HELPER_USB_GROUP :
			    HELPER_USB_NO_GROUP;
			warnx("dev.vm: %s: %s%s: the dom0's", addr, with >= 0 ?
			    "its IOMMU group holds " : "no IOMMU group",
			    with >= 0 ? box->fn[with].addr : "");
			continue;
		}
		if (devvm_usb_under(sysroot, box, g)) {
			box->g[g].usb = HELPER_USB_BOOT;
			warnx("dev.vm: %s: a USB device on it at boot: the "
			    "dom0's", addr);
			continue;
		}
		gpu_gate(sysroot, box, g, GPU_EXPECT_STUB);
		if ((box->g[g].fails & ~GPU_GATE_BY_HOLD) != 0) {
			box->g[g].usb = HELPER_USB_GATE;
			gpu_report_gate(box, g);
			warnx("dev.vm: %s: the gate refuses it: the dom0's",
			    addr);
			continue;
		}
		box->g[g].usb = dev_hold_unit(sysroot, box, g) ?
		    HELPER_USB_DEVVM : HELPER_USB_GATE;
		warnx("dev.vm: %s %s", addr, box->g[g].usb == HELPER_USB_DEVVM ?
		    "held, its IOMMU group whole" : "not held whole: the gate "
		    "refuses it");
		/* Its rows as held: the boot's, on xhci_hcd, matched none. */
		dev_box_unit_rows(box, g);
		gpu_gate(sysroot, box, g, GPU_EXPECT_STUB);
		gpu_report_gate(box, g);
	}
}

/*
 * The gate at the monitor loop's start, the alert channel up: an alert
 * for each held GPU an allowed row would give a VM and that fails a
 * check, once (gpu_gate_alert); an unproven check raises none.
 */
static void
monitor_gpu_gate(void)
{
	static const uint32_t	 nic_code[HELPER_NET_UPLINK_MAX + 1] = {
		[HELPER_NET_UPLINK_GROUP] = ALERT_NET_NIC_GROUP,
		[HELPER_NET_UPLINK_NO_GROUP] = ALERT_NET_NIC_NO_GROUP,
		[HELPER_NET_UPLINK_NOT_HELD] = ALERT_NET_NIC_NOT_HELD,
		[HELPER_NET_UPLINK_UNLISTED] = ALERT_NET_NIC_UNLISTED,
		[HELPER_NET_UPLINK_REFUSED] = ALERT_NET_NIC_REFUSED,
		[HELPER_NET_UPLINK_IMPOSSIBLE] = ALERT_NET_NIC_IMPOSSIBLE,
		[HELPER_NET_UPLINK_UNMEASURED] = ALERT_NET_NIC_UNMEASURED,
		[HELPER_NET_UPLINK_GATE] = ALERT_NET_NIC_GATE,
	};
	const struct gpu_fn	*nic;
	uint32_t		 code, why;
	size_t			 i;
	int			 f;

	device_gpu_gate("/sys");
	/* Whether the firmware fenced DMA before the kernel. */
	if (devs.box == GPU_BOX_READ) {
		if ((f = gpu_dmar_flags("/sys")) < 0)
			warnx("gpu: no DMAR table");
		else
			warnx("gpu: DMAR flags %#x: the firmware's DMA opt-in "
			    "%s", f, (f & GPU_DMAR_OPT_IN) ? "set" : "not set");
	}
	for (i = 0; i < devs.ng; i++)
		if (dev_box_usable(&devs, i) && (int)devs.g[i].fi != devs.disp &&
		    devs.fn[devs.g[i].fi].held &&
		    (code = gpu_gate_alert(&devs, i)) != 0)
			mon_async_raise(&monitor_alerts, code,
			    alert_gpu_obj(devs.fn[devs.g[i].fi].addr, i),
			    NULL, (uint64_t)monitor_now_ms());
	/*
	 * No NIC for the net VM: no network, said once with why, as F5 says
	 * it.  One that cycles is past these: its ROM's approval raises the
	 * GPU's own alert; a reason with no code of its own is said in the
	 * log alone.
	 */
	if (privsep_uplink && (devs.box == GPU_BOX_READ ||
	    devs.box == GPU_BOX_NO_DISPLAY) && !monitor_nics_ok()) {
		why = monitor_uplink_why(&nic);
		code = nic == NULL ? ALERT_NET_NO_NIC : nic_code[why];
		warnx("trunk: no NIC can go to the net VM: no network%s%s%s%s",
		    nic != NULL ? "; the furthest " : "",
		    nic != NULL ? nic->addr : "", nic != NULL ? ": " : "",
		    nic != NULL ? gpu_net_words(why) : "");
		if (code != 0)
			mon_async_raise(&monitor_alerts, code,
			    ALERT_OBJ_NONE, MON_ASYNC_NAME_NONE,
			    (uint64_t)monitor_now_ms());
	}
}

/*
 * Each GPU's rows said, one line a path: what it can give a VM -- the
 * GPUs and NICs of a box read, a box with no display GPU its NICs alone
 * (dev_box_usable), byol's shared box its display GPU (native context).
 */
static void
gpu_report_rows(const struct dev_box *box)
{
	const struct dev_one	*g;
	const struct gpu_row	*r;
	size_t			 i, p;
	int			 any, notrun;

	for (i = 0; i < box->ng; i++) {
		g = &box->g[i];
		if (!dev_box_usable(box, i) && (box->box != GPU_BOX_SHARED ||
		    (int)g->fi != box->disp))
			continue;
		for (any = 0, p = 0; p < GPU_PATHS; p++) {
			if ((r = g->row[p]) == NULL)
				continue;
			any = 1;
			notrun = box->box != GPU_BOX_SHARED &&
			    r->state == GPU_ALLOWED &&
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
gpu_report(const char *sysroot, struct dev_box *box, int released)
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
		warnx("gpu: no display GPU found: no GPU held, no VM gets "
		    "a GPU");
	gpu_report_rows(box);
	return (held);
}

/*
 * The box read and its gate's fixed facts, the hold's and byol's
 * (device_gpu_read) alike: 0, or -1 said, the PCI devices unreadable.
 */
static int
device_box_scan(const char *sysroot, const char *iomem, const char *cmdline,
    struct dev_box *box)
{

	if (dev_box_read(sysroot, iomem, box) != 0) {
		warn("gpu: the PCI devices");
		return (-1);
	}
	dev_box_facts(sysroot, cmdline, box);
	return (0);
}

/*
 * The GPUs at boot.  The kernel's pci-stub holds every display-class and
 * accelerator-class device (host.fragment's command line); this pass, PID
 * 1's bringup (bin/swm-wl/main.c) as soon as /sys and /dev are up, before
 * anything looks for the display GPU, releases the display GPU to its own
 * driver and keeps the rest for VMs: every other GPU, and the functions of
 * its card in its slot (its vendor's audio, USB-C or UCSI: an AMD APU's
 * slot also holds the CPU's USB and PSP, another vendor's, which keep their
 * drivers).  No display GPU found: every GPU released, nothing held.  No
 * pci-stub (a kernel that holds none): nothing written.  The ids not
 * removed: nothing released (it would go back to pci-stub).  The gate's
 * fixed facts are read before the hold, while every port is awake under
 * pci-stub (cmdline: /proc/cmdline, NULL for none).  Each GPU's table rows
 * are matched after the release, on the drivers then bound, and the box
 * kept.  Returns the functions held, read back, or -1 when the PCI devices
 * cannot be read.
 */
int
device_gpu_hold(const char *sysroot, const char *iomem, const char *cmdline)
{
	struct dev_box	*box = &devs;
	struct gpu_fn	*fn;
	struct stat	 st;
	char		 p[PATH_MAX];
	size_t		 i;
	int		 found, released;

	dev_box_free(box);
	box->box = GPU_BOX_NO_STUB;
	if (snprintf(p, sizeof(p), "%s/bus/pci/drivers/pci-stub", sysroot) >=
	    (int)sizeof(p) || stat(p, &st) != 0)
		return (0);
	if (device_box_scan(sysroot, iomem, cmdline, box) != 0)
		return (-1);
	if (gpu_test_nic)
		warnx("gpu: a TEST release: qemu's e1000e is given whole to "
		    "the net VM; never ship it");
	fn = box->fn;
	found = box->disp >= 0;
	released = device_write(sysroot, "bus/pci/drivers/pci-stub/remove_id",
	    GPU_STUB_DISPLAY) == 0 && device_write(sysroot,
	    "bus/pci/drivers/pci-stub/remove_id", GPU_STUB_ACCEL) == 0;
	if (found)
		gpu_hold_slots(sysroot, fn, box->n);
	net_hold_groups(sysroot, box);
	for (i = 0; released && i < box->n; i++)
		if (gpu_is_gpu(&fn[i]) && (!found || fn[i].boot) &&
		    strcmp(fn[i].drv, "pci-stub") == 0)
			gpu_release_fn(sysroot, &fn[i]);
	dev_box_rows(box);
	return (gpu_report(sysroot, box, released));
}

/*
 * byol's GPUs (a VM session draws on the GPU by native context).
 * byol's swm-wl is no PID 1 and its kernel, Void's, has no
 * pci-stub: nothing is held or released, every GPU keeps its driver.  The
 * box is read as the hold reads it -- the display GPU, the gate's fixed
 * facts, each GPU's table rows -- so the gate and the VMs' shared paths
 * see the GPUs; without it every VM fell to software rendering.  No whole
 * GPU goes to a VM: none is held, and the box is GPU_BOX_SHARED, so no
 * screen VM or gfx VM starts.
 */
static void
device_gpu_read(const char *sysroot, const char *iomem, const char *cmdline)
{
	struct dev_box	*box = &devs;
	int		 ok;

	dev_box_free(box);
	ok = device_box_scan(sysroot, iomem, cmdline, box) == 0;
	/* Every verdict: the screen's band reads it (mon_screen_off). */
	box->nohold = 1;
	if (!ok)
		return;
	/* Shared, none held: the gates go by it (GPU_BOX_SHARED). */
	if (box->box == GPU_BOX_READ)
		box->box = GPU_BOX_SHARED;
	dev_box_rows(box);
	(void)gpu_report(sysroot, box, 1);
}

/*
 * RAPL's energy counters, energy_uj, root's and 0400: opened by the reader
 * as root, before it drops every capability (monitor_rapl_open), then
 * read through those (monitor_rapl_read), by the zone's name
 * (intel-rapl:N, intel-rapl:N:M); a zone not opened so read by its path.
 */
#define MONITOR_RAPL_ZONE	48	/* "intel-rapl:" and two numbers */
static struct {
	char	zone[MONITOR_RAPL_ZONE];
	int	fd;
} monitor_rapl_fds[MONITOR_SENSOR_CHANS];
static int	monitor_rapl_nfd;

static void
monitor_rapl_open_one(const char *dir, const char *zone)
{
	char	path[PATH_MAX];
	int	fd;

	if (monitor_rapl_nfd == MONITOR_SENSOR_CHANS ||
	    strlen(zone) >= MONITOR_RAPL_ZONE ||
	    snprintf(path, sizeof(path), "%s/%s/energy_uj", dir, zone) >=
	    (int)sizeof(path) ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return;
	(void)strlcpy(monitor_rapl_fds[monitor_rapl_nfd].zone, zone,
	    MONITOR_RAPL_ZONE);
	monitor_rapl_fds[monitor_rapl_nfd++].fd = fd;
}

static void
monitor_rapl_open(const char *sysroot)
{
	unsigned int	pk[MONITOR_SENSOR_CHANS], sub[MONITOR_SENSOR_CHANS];
	char		dir[PATH_MAX], pre[32], zone[MONITOR_RAPL_ZONE];
	int		np, ns, i, j;

	if (snprintf(dir, sizeof(dir), "%s/class/powercap", sysroot) >=
	    (int)sizeof(dir))
		return;
	np = monitor_sensor_list(dir, "intel-rapl:", "", pk,
	    MONITOR_SENSOR_CHANS);
	for (i = 0; i < np; i++) {
		(void)snprintf(zone, sizeof(zone), "intel-rapl:%u", pk[i]);
		monitor_rapl_open_one(dir, zone);
		(void)snprintf(pre, sizeof(pre), "intel-rapl:%u:", pk[i]);
		ns = monitor_sensor_list(dir, pre, "", sub,
		    MONITOR_SENSOR_CHANS);
		for (j = 0; j < ns; j++) {
			(void)snprintf(zone, sizeof(zone), "%s%u", pre, sub[j]);
			monitor_rapl_open_one(dir, zone);
		}
	}
}

/* zone's energy_uj into v: through its fd opened as root, else its path. */
static int
monitor_rapl_read(const char *zdir, const char *zone, char *v, size_t len)
{
	ssize_t	n;
	int	i;

	for (i = 0; i < monitor_rapl_nfd; i++)
		if (strcmp(monitor_rapl_fds[i].zone, zone) == 0) {
			n = pread(monitor_rapl_fds[i].fd, v, len - 1, 0);
			if (n <= 0)
				return (-1);
			v[n] = '\0';
			v[strcspn(v, "\n")] = '\0';
			return (0);
		}
	return (sys_line(zdir, "energy_uj", v, len));
}

/*
 * The CPU's power (kernel/host.fragment.x86_64), after the hwmons: a power
 * reading each powercap zone, intel-rapl:N then its intel-rapl:N:M, its
 * name the zone's (package-0, core, uncore, psys, dram; "zone" with no
 * name file), its uW the zone's energy_uj since the last pass over the
 * time since.  A zone's first pass, or one unread the last, is
 * UNREAD; a counter less than it was wrapped at max_energy_range_uj.
 */
static void
monitor_sensor_rapl(const char *sysroot, long long now,
    struct helper_sensor_status *out)
{
	static long long	 was[MONITOR_SENSOR_CHANS], wasat;
	unsigned int		 pk[MONITOR_SENSOR_CHANS];
	unsigned int		 sub[MONITOR_SENSOR_CHANS];
	char			 dir[PATH_MAX], zone[PATH_MAX], pre[32], v[32];
	char			 zname[MONITOR_RAPL_ZONE];
	struct helper_sensor	*r;
	long long		 e, d, max;
	int			 np, ns, i, j, c = 0;

	if (snprintf(dir, sizeof(dir), "%s/class/powercap", sysroot) >=
	    (int)sizeof(dir))
		np = 0;
	else
		np = monitor_sensor_list(dir, "intel-rapl:", "", pk,
		    MONITOR_SENSOR_CHANS);
	for (i = 0; i < np; i++) {
		(void)snprintf(pre, sizeof(pre), "intel-rapl:%u:", pk[i]);
		ns = monitor_sensor_list(dir, pre, "", sub,
		    MONITOR_SENSOR_CHANS);
		/* The package's zone (j -1), then each of its own. */
		for (j = -1; j < ns && c < MONITOR_SENSOR_CHANS &&
		    out->n < HELPER_SENSORS; j++, c++) {
			r = &out->s[out->n++];
			r->hwmon = HELPER_SENSOR_POWERCAP;
			r->kind = HELPER_SENSOR_POWER;
			r->chan = (uint32_t)c;
			r->value = HELPER_SENSOR_UNREAD;
			if (j < 0)
				(void)snprintf(zname, sizeof(zname),
				    "intel-rapl:%u", pk[i]);
			else
				(void)snprintf(zname, sizeof(zname), "%s%u",
				    pre, sub[j]);
			if (snprintf(zone, sizeof(zone), "%s/%s", dir, zname) >=
			    (int)sizeof(zone)) {
				was[c] = -1;
				continue;
			}
			if (sys_line(zone, "name", r->name,
			    sizeof(r->name)) != 0)
				(void)strlcpy(r->name, "zone",
				    sizeof(r->name));
			if (monitor_rapl_read(zone, zname, v, sizeof(v)) != 0 ||
			    sscanf(v, "%lld", &e) != 1 || e < 0) {
				was[c] = -1;
				continue;
			}
			d = e - was[c];
			if (d < 0 && sys_line(zone, "max_energy_range_uj", v,
			    sizeof(v)) == 0 && sscanf(v, "%lld", &max) == 1 &&
			    max >= was[c])
				d += max;
			if (wasat > 0 && now > wasat && was[c] >= 0 &&
			    d >= 0 && d <= LLONG_MAX / 1000)
				r->value = d * 1000 / (now - wasat);
			was[c] = e;
		}
	}
	for (; c < MONITOR_SENSOR_CHANS; c++)
		was[c] = -1;
	wasat = now;
}

/*
 * One pass under sysroot (/sys) at now, into *out: 0 for not yet its
 * time, 1 for a pass done (privsep.h, its unit test's).  A hwmon's
 * readings of a kind are its own files, or its device's where an old
 * driver registered it with no attributes of its own (f71882fg,
 * w83627hf: hwmonN/device/fanN_input, its name there too).  A hwmon whose
 * device is runtime-suspended is not read, as the read would wake it (an
 * Intel Arc dGPU, i915's fan1_input, never sleeping under a pass each
 * 5 s): each reading is HELPER_SENSOR_ASLEEP.  The CPU's power last,
 * monitor_sensor_rapl's.
 */
int
monitor_sensors(const char *sysroot, long long now,
    struct helper_sensor_status *out)
{
	static const char	*kind[HELPER_SENSOR_KINDS] = { "fan", "temp",
				    "in", "curr", "power" };
	unsigned int		 hw[MONITOR_SENSOR_HWMONS];
	unsigned int		 ch[MONITOR_SENSOR_CHANS];
	char			 dir[PATH_MAX], fdir[PATH_MAX], path[PATH_MAX];
	char			 name[HELPER_SENSOR_NAME], pm[16];
	const char		*at;
	struct helper_sensor	*r;
	FILE			*fp;
	long long		 v;
	int			 nhw, nch, i, j, k, asleep;

	if (now < monitor_sensor_next)
		return (0);
	monitor_sensor_next = now + MONITOR_SENSOR_MS;
	memset(out, 0, sizeof(*out));
	if (snprintf(dir, sizeof(dir), "%s/class/hwmon", sysroot) >=
	    (int)sizeof(dir))
		return (1);
	nhw = monitor_sensor_list(dir, "hwmon", "", hw, MONITOR_SENSOR_HWMONS);
	for (i = 0; i < nhw && out->n < HELPER_SENSORS; i++) {
		if (snprintf(dir, sizeof(dir), "%s/class/hwmon/hwmon%u",
		    sysroot, hw[i]) >= (int)sizeof(dir) ||
		    snprintf(fdir, sizeof(fdir), "%s/device", dir) >=
		    (int)sizeof(fdir))
			continue;
		if (sys_line(dir, "name", name, sizeof(name)) != 0)
			(void)sys_line(fdir, "name", name, sizeof(name));
		asleep = sys_line(fdir, "power/runtime_status", pm,
		    sizeof(pm)) == 0 && strcmp(pm, "suspended") == 0;
		for (k = 0; k < HELPER_SENSOR_KINDS; k++) {
			/* Its own files, else its device's. */
			at = dir;
			nch = monitor_sensor_list(dir, kind[k], "_input", ch,
			    MONITOR_SENSOR_CHANS);
			if (nch == 0) {
				at = fdir;
				nch = monitor_sensor_list(fdir, kind[k],
				    "_input", ch, MONITOR_SENSOR_CHANS);
			}
			for (j = 0; j < nch && out->n < HELPER_SENSORS; j++) {
				r = &out->s[out->n++];
				(void)strlcpy(r->name, name, sizeof(r->name));
				r->hwmon = hw[i];
				r->kind = (uint32_t)k;
				r->chan = ch[j];
				r->value = asleep ? HELPER_SENSOR_ASLEEP :
				    HELPER_SENSOR_UNREAD;
				if (asleep || snprintf(path, sizeof(path),
				    "%s/%s%u_input", at, kind[k], ch[j]) >=
				    (int)sizeof(path) ||
				    (fp = fopen(path, "re")) == NULL)
					continue;
				if (fscanf(fp, "%lld", &v) == 1 &&
				    v > HELPER_SENSOR_ASLEEP)
					r->value = v;
				(void)fclose(fp);
			}
		}
	}
	monitor_sensor_rapl(sysroot, now, out);
	return (1);
}

/*
 * The readers (monitor_sense_start): the monitor's children that read
 * what the firmware may hold for seconds, and send each pass on their
 * end, SENSE_FD, as one record; the monitor polls its ends and keeps the
 * last record of each (monitor_sense_read), so a slow read holds a
 * reader alone, never the monitor's loop nor a client waiting on it.
 * Two, so a hwmon's read stuck in the kernel never starves the battery's:
 * MONITOR_SENSE_HW, every hwmon and RAPL zone each MONITOR_SENSOR_MS;
 * MONITOR_SENSE_BAT, the power supplies each monitor_power_every, and at
 * once when the monitor asks (a power_supply uevent, F8 opened: struct
 * sense_cmd).
 *
 * Its cage: its end alone, as the hand-off's children; the held master is
 * not in its copy (MADV_WIPEONFORK, monitor_keys.c), nor is any other key
 * (each is zeroed after its use).  As root, chroot to sysroot, so nothing
 * but /sys is there to open; RAPL's energy_uj, root's and 0400, opened
 * then (monitor_rapl_open); then SENSE_UID with no capability, so it
 * reads what anyone may and writes nothing; it dies with the monitor;
 * Landlock, where the kernel has it, reading sysroot's class and devices
 * alone; then its filter: open, read, a directory's entries, its memory,
 * a send with no address to the monitor, the clock, a wait on its end,
 * and exit.  A cage that fails exits MONITOR_SENSE_CAGE, before its first
 * record.
 */
#define SENSE_FD	3
#define SENSE_WAIT_MAX	300000	/* a reader's start again: at most so far */
#define SENSE_LIVED	2	/* records a life that resets its wait */
#define MONITOR_BAT_LATE_MS	30000	/* a battery record past its due */

/* The monitor's ask, on the battery reader's end. */
struct sense_cmd {
	uint32_t	f8;		/* 1: F8 open: the draw read too */
	uint32_t	fresh;		/* 1: a pass now */
};

static const struct seccomp_rule	sense_rules[] = {
#ifdef SYS_open
	SECCOMP_ALLOW(SYS_open),
#endif
	SECCOMP_ALLOW(SYS_openat),
	SECCOMP_ALLOW(SYS_read),
	SECCOMP_ALLOW(SYS_lseek),
	SECCOMP_ALLOW(SYS_pread64),		/* RAPL's counters, opened as root */
	SECCOMP_ALLOW(SYS_close),
	SECCOMP_ALLOW(SYS_readv),		/* musl's stdio */
	SECCOMP_ALLOW_ARG(SYS_fcntl, 1, F_SETFD),	/* musl's O_CLOEXEC */
	SECCOMP_ALLOW(SYS_getdents64),
#ifdef SYS_fstat
	SECCOMP_ALLOW(SYS_fstat),
#endif
	SECCOMP_ALLOW_ARG(SYS_newfstatat, 3, AT_EMPTY_PATH),
	SECCOMP_ALLOW_ARG(SYS_sendto, 4, 0),	/* dest_addr NULL */
#ifdef SYS_poll
	SECCOMP_ALLOW(SYS_poll),
#endif
	SECCOMP_ALLOW(SYS_ppoll),
	SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_NONE),
	SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_READ),
	SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_READ | PROT_WRITE),
	SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_NONE),
	SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_READ),
	SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_READ | PROT_WRITE),
	SECCOMP_ALLOW(SYS_munmap),
	SECCOMP_ALLOW(SYS_mremap),
	SECCOMP_ALLOW(SYS_brk),
	SECCOMP_ALLOW(SYS_madvise),
	SECCOMP_ALLOW(SYS_clock_gettime),
	SECCOMP_ALLOW(SYS_rt_sigreturn),
	SECCOMP_ALLOW(SYS_restart_syscall),
	SECCOMP_ALLOW(SYS_exit),
	SECCOMP_ALLOW(SYS_exit_group),
};

/*
 * Landlock: dir/class and dir/devices read -- the classes the readers
 * list and the devices their links lead to -- nothing else opened,
 * nothing written; dir not there, refused.
 * 0, or 0 with nothing done where the kernel has no Landlock (dom0's:
 * its chroot does it); -1 when the kernel has it and refused.
 */
static int
sense_landlock(const char *dir)
{
#ifdef SYS_landlock_create_ruleset
	static const char		*sub[] = { "class", "devices" };
	struct landlock_ruleset_attr	ra;
	struct landlock_path_beneath_attr	pb;
	int				rs, rv = -1, top, i, ok;

	memset(&ra, 0, sizeof(ra));
	ra.handled_access_fs = LANDLOCK_ACCESS_FS_EXECUTE |
	    LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
	    LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_REMOVE_DIR |
	    LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
	    LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
	    LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO |
	    LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
	rs = (int)syscall(SYS_landlock_create_ruleset, &ra, sizeof(ra), 0);
	if (rs < 0)
		return (errno == ENOSYS || errno == EOPNOTSUPP ? 0 : -1);
	if ((top = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		goto out;
	for (i = 0; i < 2; i++) {
		memset(&pb, 0, sizeof(pb));
		pb.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE |
		    LANDLOCK_ACCESS_FS_READ_DIR;
		if ((pb.parent_fd = openat(top, sub[i], O_PATH | O_DIRECTORY |
		    O_CLOEXEC)) < 0)
			continue;	/* a tree with none: nothing there */
		ok = syscall(SYS_landlock_add_rule, rs,
		    LANDLOCK_RULE_PATH_BENEATH, &pb, 0) == 0;
		(void)close(pb.parent_fd);
		if (!ok)
			goto out;
	}
	if (syscall(SYS_landlock_restrict_self, rs, 0) == 0)
		rv = 0;
out:
	if (top >= 0)
		(void)close(top);
	(void)close(rs);
	return (rv);
#else
	(void)dir;
	return (0);
#endif
}

/*
 * The reader's cage (above) on sysroot: the root it reads under from now,
 * "" after the chroot; NULL when a step failed.
 */
static int	monitor_sense_cage_fails;	/* its unit test's: each fails */

static const char *
sense_cage(const char *sysroot, int kind, pid_t parent)
{
	struct rlimit	zero = { 0, 0 };
	const char	*root = sysroot;

	if (monitor_sense_cage_fails)
		return (NULL);
	if (geteuid() == 0) {
		if (chroot(sysroot) != 0 || chdir("/") != 0)
			return (NULL);
		root = "";
	}
	/* RAPL's counters opened while it may, then no capability. */
	if (kind == MONITOR_SENSE_HW)
		monitor_rapl_open(root);
	if (geteuid() == 0 && session_caps_become(SENSE_UID, SENSE_UID, NULL,
	    0, 0) != 0)
		return (NULL);
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 ||
	    getppid() != parent ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    sense_landlock(root[0] != '\0' ? root : "/") != 0 ||
	    setrlimit(RLIMIT_NPROC, &zero) != 0 ||
	    setrlimit(RLIMIT_FSIZE, &zero) != 0 ||
	    seccomp_install_rules(sense_rules, (int)(sizeof(sense_rules) /
	    sizeof(sense_rules[0])), SECCOMP_RET_KILL_PROCESS) != 0)
		return (NULL);
	return (root);
}

/*
 * The reader's life: caged, then a pass when it is due -- MONITOR_SENSE_HW each
 * MONITOR_SENSOR_MS, MONITOR_SENSE_BAT each monitor_power_every -- and the
 * monitor's asks on its end; its end closed, it exits 0.
 */
static void __attribute__((noreturn))
sense_run(const char *sysroot, int kind, pid_t parent)
{
	static struct helper_sensor_status	s;
	struct sense_cmd			c;
	struct pollfd				pfd;
	const char				*root;
	long long				wait, next = 0;
	int					f8 = 0;

	(void)signal(SIGTERM, SIG_DFL);
	(void)signal(SIGINT, SIG_DFL);
	if ((root = sense_cage(sysroot, kind, parent)) == NULL)
		_exit(MONITOR_SENSE_CAGE);
	monitor_sensor_next = 0;	/* its first pass at once */
	for (;;) {
		if (kind == MONITOR_SENSE_HW) {
			if (monitor_sensors(root, monitor_now_ms(), &s) == 1 &&
			    send(SENSE_FD, &s, sizeof(s), MSG_NOSIGNAL) !=
			    (ssize_t)sizeof(s))
				_exit(0);
			next = monitor_sensor_next;
		} else if (monitor_now_ms() >= next) {
			monitor_power(root, &s.p, f8);
			if (send(SENSE_FD, &s, sizeof(s), MSG_NOSIGNAL) !=
			    (ssize_t)sizeof(s))
				_exit(0);
			next = monitor_now_ms() + monitor_power_every(&s.p, f8);
		}
		wait = next - monitor_now_ms();
		pfd.fd = SENSE_FD;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, wait < 0 ? 0 : (int)wait) <= 0)
			continue;
		/* An ask, or the monitor's end closed (0). */
		if (read(SENSE_FD, &c, sizeof(c)) != (ssize_t)sizeof(c))
			_exit(0);
		if (c.fresh || (c.f8 && !f8))
			next = 0;
		f8 = c.f8 != 0;
	}
}

pid_t
monitor_sense_start(const char *sysroot, int kind, int *fd)
{
	pid_t	pid, parent = getpid();
	int	sv[2], c;

	*fd = -1;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if ((pid = fork()) == -1) {
		c = errno;
		(void)close(sv[0]);
		(void)close(sv[1]);
		errno = c;
		return (-1);
	}
	if (pid == 0) {
		if ((c = fcntl(sv[1], F_DUPFD_CLOEXEC, 10)) < 0 ||
		    dup3(c, SENSE_FD, O_CLOEXEC) != SENSE_FD)
			_exit(MONITOR_SENSE_CAGE);
		closefrom(SENSE_FD + 1);
		sense_run(sysroot, kind, parent);
	}
	(void)close(sv[1]);
	*fd = sv[0];
	return (pid);
}

int
monitor_sense_take(int fd, struct helper_sensor_status *out)
{
	static struct helper_sensor_status	s;
	ssize_t					n;
	int					got = 0;

	for (;;) {
		n = recv(fd, &s, sizeof(s), MSG_DONTWAIT | MSG_TRUNC);
		if (n < 0)
			return (errno == EAGAIN || errno == EINTR ? got : -1);
		/* Its end (0), or what is no record. */
		if (n != (ssize_t)sizeof(s) || helper_sensor_status_ok(&s) != 0)
			return (-1);
		*out = s;
		got = 1;
	}
}

int
monitor_sense_ask(int fd, int f8, int fresh)
{
	struct sense_cmd	c;

	memset(&c, 0, sizeof(c));
	c.f8 = f8 != 0;
	c.fresh = fresh != 0;
	return (send(fd, &c, sizeof(c), MSG_DONTWAIT | MSG_NOSIGNAL) ==
	    (ssize_t)sizeof(c) ? 0 : -1);
}

/*
 * The monitor's readers, MONITOR_SENSE_HW and MONITOR_SENSE_BAT: each one's pid and end,
 * -1 none; its next start, and the wait before the one after it, which
 * doubles each life that ends, to SENSE_WAIT_MAX, and is
 * MONITOR_SENSOR_MS again once one lived SENSE_LIVED records (one
 * dying after its first never storms); its last end's status; whether
 * its going was said, and its cage's failure (once each, till a record).
 */
static struct monitor_sense {
	const char	*what;
	pid_t		 pid;
	int		 fd;
	int		 status;	/* its exit's, -1 none */
	int		 nrec;		/* records this life */
	int		 down_said;
	int		 cage_said;
	long long	 next;
	long long	 wait;
} monitor_sense[MONITOR_SENSE_KINDS] = {
	{ "sensors", -1, -1, -1, 0, 0, 0, 0, MONITOR_SENSOR_MS },
	{ "battery", -1, -1, -1, 0, 0, 0, 0, MONITOR_SENSOR_MS },
};

/*
 * The battery's reader's records: the last one's time, 0 none; when the next
 * is due, past which the battery is unread (ALERT_BATTERY_UNREAD, once); F8
 * open, as the compositor last said; a fresh read wanted (a power_supply
 * uevent), and the last asked.
 */
static long long	monitor_bat_rec;
static long long	monitor_bat_due;
static int		monitor_bat_unread_said;
static int		monitor_bat_had;	/* the last record had one */
static int		monitor_sense_f8;
static int		monitor_bat_ask;
static long long	monitor_bat_asked;
static uint32_t		monitor_sense_alert;	/* the last raised, its test's */
static int		monitor_bat_judged;	/* monitor_battery's last */
/* Where the readers read, and a record's lateness: their unit test's too. */
static const char	*monitor_sense_root = "/sys";
static long long	monitor_sense_late = MONITOR_BAT_LATE_MS;
static int		monitor_sense_judge;	/* judged, not the box's init */

/* The battery's policy on: the box's init's (or its unit test's). */
static int
monitor_bat_policy(void)
{
	return (monitor_time_init || monitor_sense_judge);
}

/*
 * A system battery in the box, for an alert with no record to say so:
 * a power supply of type Battery, scope not Device -- its type and scope
 * the kernel's own, read with no call to the firmware.  Asked once,
 * again after a power_supply uevent.
 */
static int	monitor_bat_there = -1;

static int
monitor_bat_present(void)
{
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX], type[32], scope[32];

	if (monitor_bat_there != -1)
		return (monitor_bat_there);
	monitor_bat_there = 0;
	(void)snprintf(dir, sizeof(dir), "%s/class/power_supply",
	    monitor_sense_root);
	if ((d = opendir(dir)) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' ||
		    snprintf(dir, sizeof(dir), "%s/class/power_supply/%s",
		    monitor_sense_root, de->d_name) >= (int)sizeof(dir) ||
		    sys_line(dir, "type", type, sizeof(type)) != 0 ||
		    strcmp(type, "Battery") != 0)
			continue;
		if (sys_line(dir, "scope", scope, sizeof(scope)) != 0 ||
		    strcmp(scope, "Device") != 0)
			monitor_bat_there = 1;
	}
	(void)closedir(d);
	return (monitor_bat_there);
}

/* A reader's alert raised: on the async pair, and kept for its test. */
static void
monitor_sense_raise(uint32_t code, long long now)
{
	monitor_sense_alert = code;
	mon_async_raise(&monitor_alerts, code, ALERT_OBJ_NONE, NULL,
	    (uint64_t)now);
}

/* The battery's next record due by now + ms, unless due sooner. */
static void
monitor_bat_due_by(long long now, long long ms)
{
	if (monitor_bat_due == 0 || now + ms < monitor_bat_due)
		monitor_bat_due = now + ms;
}

/* The battery's reader asked: F8's state, and a fresh read or not. */
static void
monitor_bat_ask_now(int fresh)
{
	long long	now = monitor_now_ms();

	if (monitor_sense[MONITOR_SENSE_BAT].fd < 0 ||
	    monitor_sense_ask(monitor_sense[MONITOR_SENSE_BAT].fd, monitor_sense_f8,
	    fresh) != 0)
		return;
	if (fresh) {
		monitor_bat_asked = now;
		monitor_bat_ask = 0;
		monitor_bat_due_by(now, monitor_sense_late);
	}
}

/*
 * Each reader started when its time comes; one gone said once a state
 * (its cage's failure an alert, the battery's), its next start backed
 * off.  Then the battery: a fresh read asked, at most each
 * MONITOR_BAT_EVENT_MS (the firmware sends uevents in a burst); a record
 * past its due, ALERT_BATTERY_UNREAD once -- the low alerts and the
 * power-off wait on a record, so its policy stays as the last record
 * left it, never cleared by no record.
 */
static void
monitor_sense_tick(void)
{
	struct monitor_sense	*m;
	long long		 now = monitor_now_ms();
	int			 k, st;

	if (monitor_bat_due == 0)
		monitor_bat_due = now + monitor_sense_late;
	for (k = 0; k < MONITOR_SENSE_KINDS; k++) {
		m = &monitor_sense[k];
		if (m->pid != -1 || m->fd != -1)
			continue;
		if (m->status != -1 || m->nrec > 0) {	/* a life ended */
			st = m->status;
			if (st != -1 && WIFEXITED(st) &&
			    WEXITSTATUS(st) == MONITOR_SENSE_CAGE &&
			    m->nrec == 0) {
				if (!m->cage_said) {
					warnx("monitor: %s: the reader's cage "
					    "failed", m->what);
					if (k == MONITOR_SENSE_BAT &&
					    monitor_bat_policy() &&
					    monitor_bat_present())
						monitor_sense_raise(
						    ALERT_BATTERY_CAGE, now);
				}
				m->cage_said = 1;
			} else if (!m->down_said)
				warnx("monitor: %s: the reader ended; again "
				    "in %lld s, then backed off", m->what,
				    m->wait / 1000);
			m->down_said = 1;
			m->next = now + m->wait;
			m->wait = m->wait * 2 > SENSE_WAIT_MAX ?
			    SENSE_WAIT_MAX : m->wait * 2;
			m->status = -1;
			m->nrec = 0;
		}
		if (now < m->next)
			continue;
		if ((m->pid = monitor_sense_start(monitor_sense_root, k,
		    &m->fd)) == -1) {
			if (!m->down_said)
				warn("monitor: %s: no reader", m->what);
			m->down_said = 1;
			m->next = now + m->wait;
			continue;
		}
		if (k == MONITOR_SENSE_BAT && monitor_sense_f8)
			monitor_bat_ask_now(0);
	}
	if (monitor_bat_ask && now - monitor_bat_asked >= MONITOR_BAT_EVENT_MS)
		monitor_bat_ask_now(1);
	if (now > monitor_bat_due && !monitor_bat_unread_said &&
	    !monitor_sense[MONITOR_SENSE_BAT].cage_said && monitor_bat_policy() &&
	    (monitor_bat_had || (monitor_bat_rec == 0 && monitor_bat_present()))) {
		monitor_bat_unread_said = 1;
		warnx("monitor: battery: no record for %lld s: unread",
		    (now - (monitor_bat_rec != 0 ? monitor_bat_rec :
		    monitor_bat_due - monitor_sense_late)) / 1000);
		monitor_sense_raise(ALERT_BATTERY_UNREAD, now);
	}
}

/*
 * Reader k's end readable: its last record kept, the hwmons' or the
 * batteries' part of monitor_sensor_status; the battery's judged on it
 * (the box's init's), its next due set.  Its end, or what is no record,
 * closes it, the reader killed, reaped (monitor_sense_reaped) and started
 * again (monitor_sense_tick).
 */
static void
monitor_sense_read(int k)
{
	static struct helper_sensor_status	s;
	struct monitor_sense			*m = &monitor_sense[k];
	long long				now;
	int					rc;

	rc = monitor_sense_take(m->fd, &s);
	if (rc > 0) {
		now = monitor_now_ms();
		if (m->down_said || m->cage_said)
			warnx("monitor: %s: the reader reads again", m->what);
		m->nrec++;
		m->down_said = m->cage_said = 0;
		if (m->nrec >= SENSE_LIVED)
			m->wait = MONITOR_SENSOR_MS;
		if (k == MONITOR_SENSE_HW) {
			monitor_sensor_status.n = s.n;
			memcpy(monitor_sensor_status.s, s.s, sizeof(s.s));
		} else {
			monitor_sensor_status.p = s.p;
			if (monitor_bat_unread_said)
				warnx("monitor: battery: read again");
			monitor_bat_unread_said = 0;
			monitor_bat_rec = now;
			monitor_bat_had = s.p.full >= 0;
			monitor_bat_due = now + monitor_power_every(&s.p,
			    monitor_sense_f8) + monitor_sense_late;
			if (monitor_time_init || monitor_sense_judge)
				monitor_bat_judged = monitor_battery(&s.p, now);
		}
	}
	if (rc >= 0)
		return;
	(void)close(m->fd);
	m->fd = -1;
	if (m->pid != -1)
		(void)kill(m->pid, SIGKILL);
}

/* pid one of the readers: its status kept, for its tick; 1, or 0. */
static int
monitor_sense_reaped(pid_t pid, int status)
{
	int	k;

	for (k = 0; k < MONITOR_SENSE_KINDS; k++)
		if (pid == monitor_sense[k].pid) {
			monitor_sense[k].pid = -1;
			monitor_sense[k].status = status;
			if (WIFSIGNALED(status) && WTERMSIG(status) != SIGKILL)
				warnx("monitor: %s: the reader killed by "
				    "signal %d", monitor_sense[k].what,
				    WTERMSIG(status));
			return (1);
		}
	return (0);
}

void
monitor_sense_set_f8(int f8)
{
	if ((f8 != 0) == monitor_sense_f8)
		return;
	monitor_sense_f8 = f8 != 0;
	monitor_bat_ask_now(monitor_sense_f8);
}

void
monitor_sense_uevent(void)
{
	monitor_bat_ask = 1;	/* its reader, a fresh read */
	monitor_bat_there = -1;	/* a battery come or gone */
}

void
monitor_sense_step(const char *sysroot, int ms, int late_ms, int policy,
    struct monitor_sense_view *v)
{
	struct pollfd	pfd[MONITOR_SENSE_KINDS];
	long long	end = monitor_now_ms() + ms;
	pid_t		pid;
	int		k, st;

	monitor_sense_root = sysroot;
	monitor_sense_late = late_ms > 0 ? late_ms : MONITOR_BAT_LATE_MS;
	monitor_sense_judge = policy != 0;
	do {
		for (k = 0; k < MONITOR_SENSE_KINDS; k++)
			if (monitor_sense[k].pid != -1 &&
			    (pid = waitpid(monitor_sense[k].pid, &st,
			    WNOHANG)) > 0)
				(void)monitor_sense_reaped(pid, st);
		monitor_sense_tick();
		for (k = 0; k < MONITOR_SENSE_KINDS; k++) {
			pfd[k].fd = monitor_sense[k].fd;
			pfd[k].events = POLLIN;
			pfd[k].revents = 0;
		}
		(void)poll(pfd, MONITOR_SENSE_KINDS, 20);
		for (k = 0; k < MONITOR_SENSE_KINDS; k++)
			if (pfd[k].fd >= 0 && pfd[k].revents != 0)
				monitor_sense_read(k);
	} while (monitor_now_ms() < end);
	memset(v, 0, sizeof(*v));
	for (k = 0; k < MONITOR_SENSE_KINDS; k++) {
		v->pid[k] = monitor_sense[k].pid;
		v->fd[k] = monitor_sense[k].fd;
		v->wait[k] = monitor_sense[k].wait;
		v->next[k] = monitor_sense[k].next;
		v->down_said[k] = monitor_sense[k].down_said;
		v->cage_said[k] = monitor_sense[k].cage_said;
	}
	v->unread_said = monitor_bat_unread_said;
	v->due = monitor_bat_due;
	v->alert = monitor_sense_alert;
	v->judged = monitor_bat_judged;
	v->n = monitor_sensor_status.n;
	v->v0 = monitor_sensor_status.n > 0 ?
	    monitor_sensor_status.s[0].value : 0;
	v->p = monitor_sensor_status.p;
}

void
monitor_sense_cage_fail(int fail)
{
	monitor_sense_cage_fails = fail != 0;
}

void
monitor_sense_stop(void)
{
	int	k, st;

	for (k = 0; k < MONITOR_SENSE_KINDS; k++) {
		if (monitor_sense[k].fd != -1)
			(void)close(monitor_sense[k].fd);
		if (monitor_sense[k].pid != -1) {
			(void)kill(monitor_sense[k].pid, SIGKILL);
			(void)waitpid(monitor_sense[k].pid, &st, 0);
		}
		monitor_sense[k].pid = -1;
		monitor_sense[k].fd = -1;
		monitor_sense[k].status = -1;
		monitor_sense[k].nrec = 0;
		monitor_sense[k].down_said = monitor_sense[k].cage_said = 0;
		monitor_sense[k].next = 0;
		monitor_sense[k].wait = MONITOR_SENSOR_MS;
	}
	monitor_bat_rec = monitor_bat_due = monitor_bat_asked = 0;
	monitor_bat_unread_said = monitor_bat_had = monitor_bat_ask = 0;
	monitor_sense_f8 = 0;
	monitor_sense_alert = 0;
	monitor_bat_judged = 0;
	monitor_bat_there = -1;
	monitor_sense_judge = 0;
	monitor_sensor_status = (struct helper_sensor_status){
		.p = MONITOR_POWER_NONE
	};
}

/*
 * SENSOR_STATUS: the sensors and batteries as the readers' last passes
 * read them, for the F8 panel.  Its body, F8 open or not: on a change
 * the battery's reader told, F8's opening a fresh read with the draw.
 * The reply is a status and the record.
 */
static int
handle_sensor_status(int ctl_fd)
{
	struct helper_sensor_req	req;

	if (readn(ctl_fd, &req, sizeof(req)) != 0) {
		warnx("monitor: failed to read SENSOR_STATUS body");
		return (-1);	/* stream dead */
	}
	monitor_sense_set_f8(req.f8 != 0);
	return (send_record(ctl_fd, &monitor_sensor_status,
	    sizeof(monitor_sensor_status)));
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
			    "on: reads all memory, past the IOMMU");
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
				    "on: reads all memory, past the IOMMU");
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

	(void)monitor_firmware("/sys", "/proc", monitor_kmsg_each,
	    monitor_now_ms(), &monitor_fw_kept, &monitor_fw_status);
	return (send_record(ctl_fd, &monitor_fw_status,
	    sizeof(monitor_fw_status)));
}

/*
 * GPU_STATUS: the box device_gpu_hold kept and the gate filled, as codes
 * (gpu_status_pack), each network function's state (dev_net_state),
 * and each GPU's ATS read now (gpu_status_ats); a dev
 * run's box is GPU_BOX_NOT_PID1.  No body; the
 * reply is a status and the record.
 */
static int
handle_gpu_status(int ctl_fd)
{
	struct helper_gpu_status	s;
	size_t				n;

	n = monitor_units_n(&monitor_trunk_units);
	gpu_status_pack(&devs, monitor_trunk_units.g, n,
	    mon_nicm_busy(&monitor_nicm) ? monitor_nicm.g : -1, &s);
	gpu_status_ats("/sys", &devs, mon_scrub_resetting(&monitor_scrub,
	    &devs), &s);
	/* This boot's hangs, and the shared paths' state, the trip first. */
	s.hangs = monitor_hang_book;
	if (monitor_hang_trip.tripped)
		s.hangs.shared = monitor_hang_wedged ? HELPER_SHARED_WEDGE :
		    HELPER_SHARED_TRIP;
	else if (!monitor_hang_gate_ok)
		s.hangs.shared = HELPER_SHARED_BOX;
	else
		s.hangs.shared = HELPER_SHARED_ON;
	return (send_record(ctl_fd, &s, sizeof(s)));
}

/*
 * A request's fields, as the compositor must lay them: every byte of buf
 * from off to cap zero (zeros_from); a string NUL-terminated, zeros
 * after (nul_field_ok), and not empty (str_field_ok); a password,
 * passlen 1 to KEYS_SCREEN_PASS_MAX bytes with no NUL, zeros after
 * (pass_field_ok).
 */
static int
zeros_from(const char *buf, size_t cap, size_t off)
{
	for (; off < cap; off++)
		if (buf[off] != '\0')
			return (0);
	return (1);
}

static int
nul_field_ok(const char *s, size_t cap)
{
	const char	*e = memchr(s, '\0', cap);

	return (e != NULL && zeros_from(s, cap, (size_t)(e - s)));
}

static int
str_field_ok(const char *s, size_t cap)
{
	return (s[0] != '\0' && nul_field_ok(s, cap));
}

static int
pass_field_ok(const char *pass, size_t cap, uint32_t passlen)
{
	return (passlen > 0 && passlen <= KEYS_SCREEN_PASS_MAX &&
	    passlen <= cap && memchr(pass, '\0', passlen) == NULL &&
	    zeros_from(pass, cap, passlen));
}

/*
 * A request's session field (helper.h, TM_STATUS): a string, as
 * str_field_ok's, a name session_name_valid takes.
 */
static int
tm_session_ok(const char s[SESSION_NAME_MAX])
{
	return (str_field_ok(s, SESSION_NAME_MAX) && session_name_valid(s));
}

/*
 * TM_STATUS: the session asked for, checked, and libtt's status of its
 * home.
 */
static int
handle_tm_status(int ctl_fd)
{
	static struct helper_tm_status	 out;
	struct helper_tm_ask		 ask;

	if (readn(ctl_fd, &ask, sizeof(ask)) != 0)
		return (-1);	/* the stream is dead */
	if (!tm_session_ok(ask.session) || ask.share > 1 || ask.pad != 0) {
		send_error(ctl_fd, "a request F11 does not make");
		return (0);
	}
	tt_status(monitor_tt, ask.session, (int)ask.share, &out);
	return (send_record(ctl_fd, &out, sizeof(out)));
}

/*
 * TM_LIST: the body checked whole (its session as TM_STATUS's, zero
 * zero, the path NUL-terminated, every byte after it zero), then
 * libtt's page of the point of hour, mounted (tt_list), which checks the
 * path's parts.
 */
static int
handle_tm_list(int ctl_fd)
{
	static struct helper_tm_list	 b;
	static struct helper_tm_rows	 out;
	const char			*why = NULL;
	int				 rc;

	if (readn(ctl_fd, &b, sizeof(b)) != 0)
		return (-1);	/* the stream is dead */
	/* Its path may be empty, unlike TM_SET's look. */
	if (!tm_session_ok(b.session) || b.share > 1 ||
	    !nul_field_ok(b.path, sizeof(b.path)))
		why = "a request F11 does not make";
	if (why == NULL && (rc = tt_list(monitor_tt, b.session, (int)b.share,
	    (time_t)b.hour, b.path, b.off, &out, &why)) < 0 && why == NULL)
		why = "the point's directory did not answer";
	if (why != NULL) {
		send_error(ctl_fd, why);
		return (0);
	}
	if (rc > 0) {	/* its child reads: F11 asks again */
		memset(&out, 0, sizeof(out));
		out.reading = 1;
	}
	return (send_record(ctl_fd, &out, sizeof(out)));
}

/*
 * TM_SET: the body checked whole (its session as TM_STATUS's, every
 * field the mode does not use zero, a password's bytes past its length
 * zero, none NUL within it, a look's path NUL-terminated and zeros after
 * it), then libtt's (tt_set), which checks the path's parts.
 */
static int
handle_tm_set(int ctl_fd)
{
	static struct helper_tm_set	 b;
	const char			*why = NULL;
	int				 ok;

	if (readn(ctl_fd, &b, sizeof(b)) != 0) {
		explicit_bzero(&b, sizeof(b));
		return (-1);	/* the stream is dead */
	}
	/* The screen's password for the modes that ask it, none else. */
	ok = HELPER_TM_ASKS(b.mode) ? pass_field_ok(b.pass, sizeof(b.pass),
	    b.passlen) : b.passlen == 0 && zeros_from(b.pass, sizeof(b.pass), 0);
	/* LOOK's path; every other mode's all zeros. */
	ok = ok && (b.mode == HELPER_TM_LOOK ? str_field_ok(b.path,
	    sizeof(b.path)) : zeros_from(b.path, sizeof(b.path), 0));
	if (!tm_session_ok(b.session) ||
	    b.mode < HELPER_TM_ON || b.mode > HELPER_TM_CONSOLIDATE ||
	    b.share > 1 || !ok ||
	    ((b.mode == HELPER_TM_OPEN || b.mode == HELPER_TM_CLOSE) !=
	    (b.hour > 0)) || b.hour < 0 ||
	    (b.mode != HELPER_TM_DELETE && b.count != 0) ||
	    (b.mode != HELPER_TM_PLACE && b.dev != 0)) {
		why = "a request F11 does not make";
		warnx("monitor: points: F11 refused: %s", why);
	} else
		(void)tt_set(monitor_tt, b.session, (int)b.share, b.mode,
		    b.count, b.dev, (time_t)b.hour, b.path, b.pass, NULL, &why);
	explicit_bzero(b.pass, sizeof(b.pass));	/* held the password */
	if (why != NULL) {
		send_error(ctl_fd, why);
		return (0);
	}
	return (send_status(ctl_fd, 0));
}

/*
 * DISK_ADD: F6's disk added to swmdata for good, or made a hot-plug disk
 * (helper.h, mon_disk.h), after the screen's password, its backoff
 * F11's.  The body checked whole first; the add then runs, its end in
 * DISK_STATUS.
 */
static int
handle_disk_add(int ctl_fd)
{
	struct helper_disk_add	 b;
	const char		*why = NULL;
	int			 throttled, ok;

	if (readn(ctl_fd, &b, sizeof(b)) != 0) {
		explicit_bzero(&b, sizeof(b));	/* its password */
		return (-1);	/* the stream is dead */
	}
	/* A kernel's disk name: no "/" reaches "/dev/%s". */
	if (!str_field_ok(b.name, sizeof(b.name)) || !disk_name_ok(b.name) ||
	    b.kind > HELPER_ADD_HOT ||
	    !pass_field_ok(b.pass, sizeof(b.pass), b.passlen))
		why = "a request F6 does not make";
	else if (monitor_swm_at < 0)
		why = "this machine's disk is not open";
	else {
		ok = monitor_pass_check(b.pass, &throttled);
		/* Wiped before the add's child: it holds no password. */
		explicit_bzero(b.pass, sizeof(b.pass));
		why = !ok ? (throttled ? "wait a moment, then try again" :
		    "the password is wrong") : mon_disk_add(&monitor_disk,
		    &monitor_swmdata, b.name, b.seq, b.kind);
	}
	explicit_bzero(b.pass, sizeof(b.pass));	/* held the password */
	if (why != NULL) {
		warnx("monitor: disk %s: not added: %s",
		    str_field_ok(b.name, sizeof(b.name)) &&
		    disk_name_ok(b.name) ? b.name : "?", why);
		send_error(ctl_fd, why);
		return (0);
	}
	return (send_status(ctl_fd, 0));
}

#define DISKVM_MNT	"/run/disk"	/* in the container */

/*
 * A container's hot-plug disk goes to a disk VM of its own, never to
 * dom0's kernel: the VM's kernel mounts it, its PID 1 serves it over
 * FUSE, and the container sees it at /run/disk, the FUSE mount the
 * monitor made there, whose /dev/fuse the VM's VMM alone holds.  Its
 * VMM's end is the mount's: a request waiting fails, none hangs.  One
 * disk a session, so one disk VM a container, each its slot's uid; its
 * quiesce and hot-plug sockets are the container's slot's, as a VM's.
 */
struct monitor_diskvm {
	struct monitor_session	*ms;		/* the container; NULL free */
	char			 name[DISKVM_NAME_MAX];
	pid_t			 pid;
	struct mon_log		 out;
};
static struct monitor_diskvm	monitor_diskvms[DISKVM_UIDS];
_Static_assert(DISKVM_UIDS >= HELPER_DEVS, "a disk VM for each disk");

static void	qz_pair_make(const char *, int *, int *,
		    struct session_config *);

/* The disk VM serving the container ms, or NULL. */
static struct monitor_diskvm *
diskvm_of(const struct monitor_session *ms)
{
	size_t	i;

	for (i = 0; i < DISKVM_UIDS; i++)
		if (monitor_diskvms[i].ms == ms)
			return (&monitor_diskvms[i]);
	return (NULL);
}

/*
 * In the container who's mount namespace (a child: the monitor never
 * enters one): mfd moved onto /run/disk, made; or, mfd -1, /run/disk
 * unmounted, detached (a shell in it keeps it until it leaves), and
 * gone.  Only while the container's first process is not reaped: its
 * pid names its namespace.  0, or -1.
 */
static int
diskvm_place(const char *who, int mfd)
{
	pid_t	pid;
	int	nsfd, st;

	if ((nsfd = tth_session_ns(NULL, who)) < 0)
		return (-1);
	if ((pid = fork()) == 0) {
		/* The namespace at 3, the mount at 4, nothing else of ours. */
		if ((nsfd = fcntl(nsfd, F_DUPFD, 10)) < 0)
			_exit(1);
		if (mfd >= 0 && (mfd = fcntl(mfd, F_DUPFD, 10)) < 0)
			_exit(1);
		if (dup2(nsfd, 3) != 3)
			_exit(1);
		if (mfd >= 0 && dup2(mfd, 4) != 4)
			_exit(1);
		closefrom(mfd >= 0 ? 5 : 4);
		if (setns(3, CLONE_NEWNS) != 0 || chdir("/") != 0)
			_exit(1);
		if (mfd < 0) {
			(void)umount2(DISKVM_MNT, MNT_DETACH | UMOUNT_NOFOLLOW);
			(void)rmdir(DISKVM_MNT);
			_exit(0);
		}
		if (mkdir(DISKVM_MNT, 0755) != 0 && errno != EEXIST)
			_exit(1);
		if (move_mount(4, "", AT_FDCWD, DISKVM_MNT,
		    MOVE_MOUNT_F_EMPTY_PATH) != 0)
			_exit(1);
		_exit(0);
	}
	(void)close(nsfd);
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * A FUSE mount on fuse (/dev/fuse, open), detached: nosuid, nodev,
 * noexec, its files the kernel's to check against uid's, others let
 * in as the container's own may be.  Its fd, or -1.
 */
static int
diskvm_mount(int fuse, uid_t uid)
{
	char	fd[16], id[16];
	int	fsfd, mfd = -1;

	(void)snprintf(fd, sizeof(fd), "%d", fuse);
	(void)snprintf(id, sizeof(id), "%u", (unsigned)uid);
	if ((fsfd = fsopen("fuse", FSOPEN_CLOEXEC)) == -1)
		return (-1);
	if (fsconfig(fsfd, FSCONFIG_SET_STRING, "source", "disk", 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "fd", fd, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "rootmode", "40000", 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "user_id", id, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_STRING, "group_id", id, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_FLAG, "default_permissions", NULL,
	    0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_SET_FLAG, "allow_other", NULL, 0) == 0 &&
	    fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == 0)
		mfd = fsmount(fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_NOSUID |
		    MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC);
	(void)close(fsfd);
	return (mfd);
}

/*
 * d's end, its VMM gone (status its wait status, or -1: stopped here):
 * the disk given through it let go, the container's sockets to it
 * closed, /run/disk unmounted in the container while it runs (placed),
 * and the slot free.
 */
static void
diskvm_gone(struct monitor_diskvm *d, int status, int placed)
{
	struct monitor_session	*ms = d->ms;

	if (status != -1)
		warnx("monitor: %s for %s ended (status %d)", d->name,
		    ms->name, status);
	mon_disk_gone(&monitor_disk, ms->name);
	if (placed)
		(void)diskvm_place(ms->name, -1);
	monitor_out_close(&d->out);
	if (ms->qz_fd > 0)
		(void)close(ms->qz_fd);
	if (ms->hot_fd > 0)
		(void)close(ms->hot_fd);
	ms->qz_fd = ms->hot_fd = 0;
	(void)session_cleanup(d->name);
	d->ms = NULL;
	d->pid = -1;
}

/*
 * The disk VM serving ms, if one runs, stopped: its PID 1 asked to let
 * the disk go first, so its last writes reach the disk; then its end
 * as above.  placed: the container runs, its /run/disk unmounted too.
 */
static void
monitor_diskvm_end(struct monitor_session *ms, int placed)
{
	struct monitor_diskvm	*d;

	if ((d = diskvm_of(ms)) == NULL)
		return;
	if (ms->qz_fd > 0 && mon_disk_given(&monitor_disk, ms->name))
		(void)qz_ask(ms->qz_fd, QZ_LETGO, 0, QZ_LET, QZ_WAIT_MS);
	if (d->pid > 0)
		(void)session_kill(d->pid, 0, 5000, NULL);
	diskvm_gone(d, -1, placed);
}

/* who's disk pulled: the disk VM serving the container who stopped. */
static void
monitor_diskvm_pulled(const char *who)
{
	size_t	i;

	for (i = 0; i < DISKVM_UIDS; i++)
		if (monitor_diskvms[i].ms != NULL &&
		    strcmp(monitor_diskvms[i].ms->name, who) == 0) {
			monitor_diskvm_end(monitor_diskvms[i].ms, 1);
			return;
		}
}

/* The reaper's: 1 when pid was a disk VM's, its end taken; 0 else. */
static int
monitor_diskvm_reaped(pid_t pid, int status)
{
	size_t	i;

	for (i = 0; i < DISKVM_UIDS; i++)
		if (monitor_diskvms[i].ms != NULL &&
		    monitor_diskvms[i].pid == pid) {
			diskvm_gone(&monitor_diskvms[i], status, 1);
			return (1);
		}
	return (0);
}

/*
 * A disk VM started for the container s: its /dev/fuse the mount placed
 * at /run/disk in the container, its sockets s's.  NULL, or why; the VM
 * not started, nothing of it is left.
 */
static const char *
monitor_diskvm_start(struct monitor_session *s)
{
	struct session_config	 cfg;
	struct monitor_diskvm	*d = NULL;
	char			 errbuf[256];
	size_t			 i;
	int			 fuse, mfd;

	for (i = 0; i < DISKVM_UIDS && d == NULL; i++)
		if (monitor_diskvms[i].ms == NULL)
			d = &monitor_diskvms[i];
	if (d == NULL)
		return ("no disk VM is free");
	if (!monitor_tree_bin_ok(monitor_trunk_vmm, errbuf, sizeof(errbuf)))
		return ("no swm-vmm to run its disk VM");
	if ((fuse = open("/dev/fuse", O_RDWR | O_CLOEXEC)) < 0)
		return ("no /dev/fuse for its mount");
	if ((mfd = diskvm_mount(fuse, s->uid)) < 0 ||
	    diskvm_place(s->name, mfd) != 0) {
		if (mfd >= 0)
			(void)close(mfd);
		(void)close(fuse);
		return ("its /run/disk could not be made");
	}
	(void)close(mfd);
	d->ms = s;
	if (session_diskvm_config(&cfg, d->name, monitor_trunk_vmm,
	    (unsigned)(d - monitor_diskvms), fuse, s->name, s->uid, errbuf,
	    sizeof(errbuf)) != 0 ||
	    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("monitor: disk VM for %s: %s", s->name, errbuf);
		(void)close(fuse);
		diskvm_gone(d, -1, 1);
		return ("its disk VM did not start");
	}
	qz_pair_make(d->name, &s->qz_fd, &s->hot_fd, &cfg);
	d->pid = monitor_launch(&cfg);
	session_vm_files_close(&cfg);
	/* The VMM has its own: the mount ends with it alone. */
	(void)close(fuse);
	if (cfg.qz_fd > 0)
		(void)close(cfg.qz_fd);
	if (cfg.hot_fd > 0)
		(void)close(cfg.hot_fd);
	if (d->pid < 0 || s->qz_fd <= 0 || s->hot_fd <= 0) {
		monitor_diskvm_end(s, 1);
		return ("its disk VM did not start");
	}
	monitor_out_take(&d->out, &monitor_out_main, d->name);
	warnx("monitor: %s for %s started (pid %d)", d->name, s->name,
	    (int)d->pid);
	return (NULL);
}

/*
 * F6's disk name of diskseq seq to the session s, through its slot
 * (mon_disk_give): a container's the disk VM's, started first.  NULL, or
 * why.
 */
static const char *
monitor_disk_give(struct monitor_session *s, const char *name,
    uint64_t seq)
{
	const char	*why;

	if (s->kind == SESSION_KIND_CONTAINER && diskvm_of(s) == NULL &&
	    (why = monitor_diskvm_start(s)) != NULL)
		return (why);
	return (mon_disk_give(&monitor_disk, name, seq, s->name,
	    s->hot_fd > 0 ? s->hot_fd : -1, s->qz_fd > 0 ? s->qz_fd : -1));
}

/*
 * DISK_GIVE: F6's hot-plug disk given to a running session, or ejected
 * (helper.h, mon_disk.h).  The session's by name: a container's through
 * a disk VM of its own (monitor_diskvm_give); a VM with no slot (none
 * made: no quiesce, no -H) refused.
 */
static int
handle_disk_give(int ctl_fd)
{
	struct helper_disk_give		 b;
	char				 err[128];
	struct monitor_session		*s = NULL;
	const char			*why;
	int				 i;

	if (readn(ctl_fd, &b, sizeof(b)) != 0)
		return (-1);	/* the stream is dead */
	if (!str_field_ok(b.name, sizeof(b.name)) || !disk_name_ok(b.name) ||
	    !str_field_ok(b.session, sizeof(b.session)) || b.pad != 0 ||
	    (b.op != HELPER_GIVE && b.op != HELPER_EJECT)) {
		send_error(ctl_fd, "a request F6 does not make");
		return (0);
	}
	for (i = 0; i < MONITOR_MAX_SESSIONS && s == NULL; i++)
		if (msessions[i].active && b.session[0] != '\0' &&
		    strcmp(msessions[i].name, b.session) == 0)
			s = &msessions[i];
	if (s != NULL && monitor_tt != NULL &&
	    tt_point_running(monitor_tt, (int)(s - msessions)))
		/* The point child asks on the quiesce socket now. */
		why = "a point of it is being taken: try again in a minute";
	else if (b.op == HELPER_GIVE && monitor_node_dir(err,
	    sizeof(err)) != 0)
		why = "no place for its crypt";
	else if (b.op == HELPER_GIVE)
		why = s == NULL ? "no such session runs" :
		    monitor_disk_give(s, b.name, b.seq);
	else
		why = mon_disk_eject(&monitor_disk, b.name, b.seq, b.session,
		    s != NULL && s->qz_fd > 0 ? s->qz_fd : -1);
	/* A container with no disk given: its disk VM stopped, its mount. */
	if (s != NULL && s->kind == SESSION_KIND_CONTAINER &&
	    !mon_disk_given(&monitor_disk, s->name))
		monitor_diskvm_end(s, 1);
	if (why != NULL) {
		warnx("monitor: disk %s: %s: %s", b.name, b.op == HELPER_GIVE ?
		    "not given" : "not ejected", why);
		send_error(ctl_fd, why);
		return (0);
	}
	return (send_status(ctl_fd, 0));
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
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || (monitor_keys_place(sfd, &r) < 0 &&
	    b.mode == HELPER_SETTINGS_GET))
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
	return (send_record(ctl_fd, &b, sizeof(b)));
}

/*
 * WIFI (helper.h): the world's networks, read from its record, and for
 * CHOOSE the one the net VM is to join (mon_wifi_choose), F5's pick,
 * net's SSID, first; ADD and FORGET written before the answer.  No
 * SSID, scan or key is said; every copy of the record and of the request
 * is wiped.
 */
static int
handle_wifi(int ctl_fd)
{
	static struct keys_place_rec	 r;
	static struct helper_wifi	 b;
	static char			 bad[HELPER_ERR_MAX + 1];
	static const char		 nopass[sizeof(b.net.pass)];
	const char			*why = NULL;
	int				 sfd = -1, i, w = 0;

	if (readn(ctl_fd, &b, sizeof(b)) != 0) {
		explicit_bzero(&b, sizeof(b));
		return (-1);	/* the stream is dead */
	}
	memset(&r, 0, sizeof(r));
	memset(&b.join, 0, sizeof(b.join));
	memset(b.names, 0, sizeof(b.names));
	if (b.mode < HELPER_WIFI_CHOOSE || b.mode > HELPER_WIFI_LIST ||
	    b.zero != 0 || (b.mode == HELPER_WIFI_CHOOSE &&
	    (bus_msg_validate_net_wifi_scan(&b.scan) != 0 ||
	    b.net.ssid_len > KEYS_WIFI_SSID_MAX || b.net.flags != 0 ||
	    memcmp(b.net.pass, nopass, sizeof(nopass)) != 0)))
		why = "a request F5 does not make";
	else if ((sfd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    monitor_keys_place(sfd, &r) < 0)
		why = "the record does not open";
	else if (b.mode == HELPER_WIFI_CHOOSE) {
		if (mon_wifi_choose(r.wifi, &b.scan, b.net.ssid,
		    b.net.ssid_len, &monitor_wifi_given, &b.join) != 0)
			why = "a network that does not derive";
		else if (monitor_wifi_given.refused == 1) {
			monitor_wifi_given.refused = 2;	/* said once */
			warnx("monitor: wifi: the net VM asked for a saved "
			    "network past the %d a boot sends: not sent, "
			    "until F5 names it", MON_WIFI_GIVEN);
		}
	} else if (b.mode == HELPER_WIFI_ADD) {
		if ((i = mon_wifi_slot(r.wifi, b.net.ssid, b.net.ssid_len)) < 0)
			for (i = 0; i < KEYS_WIFI_SLOTS &&
			    r.wifi[i].ssid_len != 0; i++)
				;
		if (i == KEYS_WIFI_SLOTS)
			why = "no slot free";
		else {
			r.wifi[i] = b.net;
			w = 1;
		}
	} else if (b.mode == HELPER_WIFI_FORGET) {
		if ((i = mon_wifi_slot(r.wifi, b.net.ssid, b.net.ssid_len)) >= 0) {
			explicit_bzero(&r.wifi[i], sizeof(r.wifi[i]));
			w = 1;
		}
	}
	/* The record checks each slot whole: a bad passphrase refused. */
	if (why == NULL && w && monitor_keys_place_write(sfd, &r) != 0) {
		(void)snprintf(bad, sizeof(bad), "the network is not written "
		    "(a passphrase of %d to %d printable bytes, WPA2 to %d; an "
		    "SSID of 1 to %d)", KEYS_WIFI_PASS_MIN, KEYS_WIFI_PASS_MAX,
		    KEYS_WIFI_PSK_MAX, KEYS_WIFI_SSID_MAX);
		why = bad;
	} else if (why == NULL && w) {
		monitor_store_time_put();
		warnx("monitor: wifi: the networks saved");
	}
	/* The names for F5's list; never with a scan's answer. */
	for (i = 0; why == NULL && b.mode != HELPER_WIFI_CHOOSE &&
	    i < KEYS_WIFI_SLOTS; i++) {
		memcpy(b.names[i].ssid, r.wifi[i].ssid, KEYS_WIFI_SSID_MAX);
		b.names[i].ssid_len = r.wifi[i].ssid_len;
		b.names[i].flags = r.wifi[i].flags;
	}
	explicit_bzero(&r, sizeof(r));	/* held the place's keys */
	explicit_bzero(&b.net, sizeof(b.net));
	memset(&b.scan, 0, sizeof(b.scan));
	if (sfd >= 0)
		(void)close(sfd);
	if (why != NULL) {
		explicit_bzero(&b, sizeof(b));
		warnx("monitor: wifi: F5 refused: %s", why);
		send_error(ctl_fd, why);
		return (0);
	}
	i = send_record(ctl_fd, &b, sizeof(b));
	explicit_bzero(&b, sizeof(b));
	return (i);
}

/*
 * When the recovery phrase was last shown, from the world's record: read
 * once the keys are held, and kept (only swmtool, in rescue or the
 * installer, writes it).  A record that names no place (its place moved
 * to a session's) keeps the time too.  0 never, or no record.
 */
static int64_t
monitor_disk_phrase(void)
{
	static int64_t		 shown;
	static int		 tried;
	struct keys_place_rec	*r;
	int			 sfd;

	if (tried || !monitor_keys_have())
		return (shown);
	tried = 1;
	/* The record holds the place's keys: the secrets' page for it. */
	if ((sfd = tth_store_open(NULL)) < 0 ||
	    (r = monitor_keys_place_scratch()) == NULL) {
		warnx("monitor: the world's record is not read: no phrase "
		    "time");
		if (sfd >= 0)
			(void)close(sfd);
		return (shown);
	}
	if (monitor_keys_place(sfd, r) >= 0)
		shown = r->phrase;
	else
		warnx("monitor: the world's record does not open: no phrase "
		    "time");
	explicit_bzero(r, sizeof(*r));
	(void)close(sfd);
	return (shown);
}

/*
 * DISK_STATUS: each session the monitor runs, its kind and its images,
 * the root (a VM's disk) then the home, each its dm device and its du,
 * for the F6 panel; then the world's stopped sessions, for F11's
 * disaster recovery (monitor_disk_stopped).  No body; the reply is a
 * status and the record.
 */
static int
handle_disk_status(int ctl_fd)
{
	static struct helper_disk_status	 out;
	struct helper_disk_session		*s;
	struct helper_disk_place		 pl;
	uint32_t				 k;
	int					 i;

	memset(&out, 0, sizeof(out));
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (!msessions[i].active)
			continue;
		s = &out.s[out.n++];
		(void)strlcpy(s->name, msessions[i].name, sizeof(s->name));
		s->kind = monitor_disk_kind(msessions[i].kind);
		/* A home is a container image's (session_config_validate). */
		if (msessions[i].have_dc) {
			monitor_disk_image(&msessions[i].dc,
			    &s->img[s->nimg++]);
			if (msessions[i].have_dc_home)
				monitor_disk_image(&msessions[i].dc_home,
				    &s->img[s->nimg++]);
		}
		out.nimg += s->nimg;
		tt_place_status(monitor_tt, s->name, 0, &s->place);
		/* Each image's newest copy: a container's root its own. */
		for (k = 0; k < s->nimg; k++) {
			tt_place_status(monitor_tt, s->name, k == 0 &&
			    s->kind == HELPER_DISK_CONTAINER, &pl);
			memcpy(s->img[k].last, pl.last, sizeof(pl.last));
		}
	}
	monitor_disk_stopped(&out);
	out.phrase = monitor_disk_phrase();
	/* A world whose pins share has a share, mapped or not: counted. */
	out.share = (uint32_t)(tt_share_status(monitor_tt,
	    &out.share_place) || monitor_world_shares());
	/* After the places: their disks are never given or erased. */
	mon_disk_status(&monitor_disk, &monitor_swmdata, monitor_swm_dev, &out);
	return (send_record(ctl_fd, &out, sizeof(out)));
}

/*
 * GPU_TOP: F2's GPU (gpu_top.h).  The PMU's events stay open from the
 * first call, the engines read once a second F2 open or not; the clients
 * are kept from F2's first sample to its end; the walk has its budget a
 * call.  A gfx VM slot's vmm-gfx is its client session's.
 */
static struct gpu_top	monitor_gpu_top;
static int		monitor_gpu_top_init;

static const char *
monitor_gpu_slot(const char *leaf, void *arg)
{
	const char	*name;
	int		 slot, c;

	(void)arg;
	for (slot = 1; slot <= GFXVM_SLOTS; slot++)
		if ((name = mon_gfxvm_slot_name(slot)) != NULL &&
		    strcmp(name, leaf) == 0) {
			c = monitor_gfxvm.s[slot - 1].client;
			return (c >= 0 && c < MONITOR_MAX_SESSIONS &&
			    msessions[c].active ? msessions[c].name : NULL);
		}
	return (NULL);
}

static int
handle_gpu_top(int ctl_fd)
{
	static struct helper_gpu_top	out;
	struct helper_gpu_top_req	req;
	struct timespec			ts;
	uint64_t			ns;

	if (readn(ctl_fd, &req, sizeof(req)) != 0) {
		warnx("monitor: failed to read GPU_TOP body");
		return (-1);	/* stream dead */
	}
	if (!monitor_gpu_top_init) {
		gpu_top_init(&monitor_gpu_top);
		monitor_gpu_top_init = 1;
	}
	memset(&out, 0, sizeof(out));
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	ns = (uint64_t)ts.tv_sec * 1000000000 + (uint64_t)ts.tv_nsec;
	switch (req.what) {
	case HELPER_GPU_TOP_END:
		gpu_top_end(&monitor_gpu_top);
		break;
	case HELPER_GPU_TOP_ENGINES:
		gpu_top_engines(&monitor_gpu_top, "/sys", NULL, ns, &out);
		break;
	case HELPER_GPU_TOP_SAMPLE:
		gpu_top_sample(&monitor_gpu_top, "/sys", "/proc", NULL,
		    monitor_gpu_slot, NULL, ns, &out);
		break;
	default:
		send_error(ctl_fd, "GPU_TOP: what unknown");
		return (0);
	}
	/* Its head, then the engines, owners and processes there are. */
	return (send_status(ctl_fd, 0) != 0 ||
	    writen(ctl_fd, &out, HELPER_GPU_TOP_HEAD) != 0 ||
	    writen(ctl_fd, out.eng, out.neng * sizeof(out.eng[0])) != 0 ||
	    writen(ctl_fd, out.o, out.n * sizeof(out.o[0])) != 0 ||
	    writen(ctl_fd, out.p, out.nc * sizeof(out.p[0])) != 0 ? -1 : 0);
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

	/* A destroy's own signal is the end asked for. */
	if (ms->gpu_destroy && WIFSIGNALED(status) &&
	    WTERMSIG(status) == ms->gpu_sig)
		return;
	/* So is an approval's, however its VMM exits: its alert was raised. */
	if (ms->uplink_end) {
		warnx("session %s: ended for the uplink", ms->name);
		return;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
		es = session_end_str(ms->kind == SESSION_KIND_VM,
		    WEXITSTATUS(status));
		warnx("session %s: exited %d%s%s", ms->name,
		    WEXITSTATUS(status), es != NULL ? ": " : "",
		    es != NULL ? es : "");
	} else if (WIFSIGNALED(status))
		warnx("session %s: killed by signal %d", ms->name,
		    WTERMSIG(status));
	code = alert_for_end(ms->kind == SESSION_KIND_VM, status,
	    session_cgroup_oom(ms->name));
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

/*
 * The trunk reaped, its VMM's raw wait status, code its end's alert
 * (net_trunk_reaped): said; raised to the glass when raise -- at the
 * longest wait, said once, only a hostile or filtered end still -- and
 * its restarts come to the longest wait; its NICs to the hold, its
 * cgroup gone, every slot freed.  The tick starts the next.
 */
static void
monitor_trunk_gone(int status, uint32_t code, int raise)
{
	if (WIFSIGNALED(status))
		warnx("trunk: killed by signal %d", WTERMSIG(status));
	else
		warnx("trunk: exited %d", WEXITSTATUS(status));
	/* Out of memory: its object the bound it hit, in MiB. */
	if (raise && (!monitor_trunk.rs.cap_said || alert_rank(code) >= 2))
		mon_async_raise(&monitor_alerts, code, code == ALERT_NET_OOM ?
		    session_cgroup_oom(NET_TRUNK_NAME) : ALERT_OBJ_NONE,
		    MON_ASYNC_NAME_NONE, (uint64_t)monitor_now_ms());
	monitor_out_close(&monitor_trunk_out);
	monitor_units_end(&monitor_trunk_units, "trunk", status);
	if (raise)
		monitor_trunk_capped();
	(void)session_cleanup(NET_TRUNK_NAME);
	/* A fresh net VM holds nothing: no slot waits. */
	monitor_held_free_all();
}

/*
 * What outlived its session's end, tried again each pass of the loop (a
 * second at most): a cgroup that stays, and a nat's conntrack entries
 * whose flush failed.  Its slot is free once both are gone.
 */
static void
monitor_ends_again(void)
{
	struct monitor_session	*ms;
	int			 i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		ms = &msessions[i];
		if (ms->active)
			continue;
		if (ms->cg_stays != NULL &&
		    session_cgroup_gone(ms->cg_stays, ms->name) == 0) {
			ms->cg_stays = NULL;
			warnx("session %s: its cgroup is gone", ms->name);
		}
		if (ms->nat &&
		    net_nat_ct_flush(session_nat_index(ms->uid)) == 0) {
			ms->nat = 0;
			warnx("session %s: its conntrack entries are gone",
			    ms->name);
		}
	}
}

/* Reap dead session children, clean up their cgroups. */
static void
reap_sessions(void)
{
	pid_t		pid;
	uint32_t	code;
	int		status, i;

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
		if (pid == monitor_warm_pid) {
			monitor_warm_pid = -1;	/* it said what it read */
			continue;
		}
		if (monitor_sense_reaped(pid, status))
			continue;	/* its tick starts it again */
		/* F6's add: the disk joined to swmdata, or not. */
		if (mon_disk_reaped(&monitor_disk, &monitor_swmdata,
		    SESSION_SWMDATA_ROOT, pid, status))
			continue;
		if (tt_reaped(monitor_tt, pid, status))	/* its tick finishes it */
			continue;
		/* The hand-off's take, probe or hold child. */
		if (mon_scrub_reaped(&monitor_scrub, pid, status))
			continue;
		/* A NIC's measurement's scratch VM: the hold next. */
		if (mon_nicm_reaped(&monitor_nicm, &devs, pid, status)) {
			warnx("nicm: scratch VM pid %d ended", (int)pid);
			monitor_nicm_gone();
			continue;
		}
		if ((code = net_trunk_reaped(&monitor_trunk, pid, status,
		    (uint64_t)monitor_now_ms())) != 0) {
			monitor_trunk_gone(status, code, 1);
			continue;	/* the tick starts the next */
		}
		if (pid == monitor_devvm_pid) {
			monitor_devvm_gone(status);
			continue;
		}
		if (monitor_diskvm_reaped(pid, status))
			continue;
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
				monitor_session_reaped(&msessions[i], status);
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
		monitor_units_end(&monitor_trunk_units, "trunk", 0);
		(void)session_cleanup(NET_TRUNK_NAME);
	}
	/* dev.vm, for good. */
	if (monitor_devvm_pid != -1) {
		(void)session_kill(monitor_devvm_pid, 0, 5000, NULL);
		monitor_devvm_gone(-1);
	}
	/* The disk VMs, their disks let go. */
	for (i = 0; i < (int)DISKVM_UIDS; i++)
		if (monitor_diskvms[i].ms != NULL)
			monitor_diskvm_end(monitor_diskvms[i].ms, 0);
	monitor_held_free_all();
	/* A NIC's measurement's scratch VM, for good. */
	if (monitor_nicm.pid != -1) {
		(void)session_kill(monitor_nicm.pid, 0, 5000, NULL);
		monitor_nicm.pid = -1;
		monitor_nicm_gone();
	}
	/* The gfx VM and its slots' vmm-gfx, for good. */
	monitor_gfxvm_stop();
	/* The screen VM and its vmm-gfx, for good. */
	monitor_screen_stop();
	/* The hand-off's child: killed, no hold after. */
	mon_scrub_stop(&monitor_scrub);
	/* Time travel's children: killed, reaped; the records as they were. */
	tt_stop(monitor_tt);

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
			monitor_session_end(&msessions[i], 0);
		} else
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
monitor_open_image_fd(const char *image, int mode, char *errbuf,
    size_t errlen)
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
	fd = blob_openat(dirfd, rel, image, mode, BLOB_ANY_SIZE, &st,
	    errbuf, errlen);
	(void)close(dirfd);
	if (fd < 0)
		return (-1);
	if (st.st_uid != 0) {
		(void)snprintf(errbuf, errlen, "image %s: not root-owned", image);
		(void)close(fd);
		return (-1);
	}
	/* place world makes an image with no copy an empty file. */
	if (st.st_size == 0) {
		(void)snprintf(errbuf, errlen, "image %s: empty: no copy of it "
		    "was restored (swmtool place restore)", image);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * A disk line not opened, raised: a dead end (swmdata's) on the sync channel,
 * the first of the boot only (a later one is said, not sent); a recoverable
 * code on the async channel.  Before the loop, into pairs made moments before
 * and still empty: nothing waits for room.  A dead end that cannot be sent
 * means the compositor is gone, which the helper wire's hang-up ends.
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
 * The world's mark (world_mark.h), derived from the master now held, to
 * the compositor, which draws it on the lock: once, before the loop, into
 * the pair made moments before, as a dead end goes (monitor_disk_alert).
 * No master, no world open: no mark, and the lock shows none.  One that
 * cannot be sent means the compositor is gone, which the helper wire's
 * hang-up ends.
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
 * Layer 1: read dom0.fstab, and open and mount each crypt line -- the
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

static void
monitor_disks_open(int sync_fd)
{
	struct dom0_fstab_ent	 e;
	FILE			*ff;
	uint8_t			 key[KEYS_DISK_KEY_LEN];
	char			 src[300], node[SESSION_PATH_MAX], err[128];
	char			 boot[DOM0_BOOT_PART_LEN];
	char			 cand[SWMDATA_SCAN_MAX][NAME_MAX + 1];
	const char		*on;
	size_t			 nd;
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
		warnx("monitor: no boot partition named: no disk's table is "
		    "read, swmdata only on a whole disk");
	while ((rc = dom0_fstab_next(ff, &e)) != 0) {
		if (rc < 0) {
			monitor_disk_alert(sync_fd, ALERT_DISK_LINE);
			continue;
		}
		swm = strcmp(e.mnt, SESSION_SWMDATA_ROOT) == 0;
		if (!e.crypt) {
			if (!dom0_mounted(e.mnt)) {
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
		if (swm) {
			/* Over its disks, each by its tag; it owns fd. */
			nd = swmdata_disks(src, cand, SWMDATA_SCAN_MAX);
			rc = swmdata_open(fd, cand, nd, key, sizeof(key), node,
			    NULL, &monitor_swmdata, err, sizeof(err));
			if (rc != 0) {
				warnx("monitor: cannot open %s (%s)", e.dev,
				    src);
				monitor_disk_alert(sync_fd, rc == -2 ?
				    ALERT_SWMDATA_DISK : rc == -3 ?
				    ALERT_SWMDATA_TWO : ALERT_SWMDATA_KEY);
				continue;
			}
			if (swmdata_mount(&e, &monitor_swmdata,
			    "dom0 init") != 0) {
				monitor_disk_alert(sync_fd, ALERT_SWMDATA_OPEN);
				continue;
			}
			on = monitor_swmdata.crypt.node;
			monitor_swm_at = n;
		} else {
			/* dmcrypt_open owns fd (closes it on failure too). */
			if (dmcrypt_open(fd, key, sizeof(key),
			    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL,
			    &monitor_disks[n]) != 0) {
				warnx("monitor: cannot open %s (%s)", e.dev,
				    src);
				monitor_disk_alert(sync_fd, ALERT_DISK_LINE);
				continue;
			}
			if (dom0_fstab_mount_one(&e, monitor_disks[n].node,
			    NULL, "dom0 init") != 0) {
				(void)dmcrypt_close(&monitor_disks[n]);
				monitor_disk_alert(sync_fd, ALERT_DISK_LINE);
				continue;
			}
			on = monitor_disks[n].node;
		}
		dom0_fstab_mounted(&e, on);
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
 * Open and map one encrypted image under the image store at node, into
 * dc, read-only when mode is O_RDONLY (dmcrypt_open maps as the fd is
 * open).  Returns 0, or -1 with errbuf filled and dc unused.
 */
static int
monitor_image_map(const char *path, int mode, const uint8_t *key,
    size_t keylen, const char *node, struct dmcrypt *dc, const char *what,
    char *errbuf, size_t errlen)
{
	int	ifd;

	if ((ifd = monitor_open_image_fd(path, mode, errbuf, errlen)) < 0)
		return (-1);
	/* dmcrypt_open owns ifd (closes it on failure too). */
	if (dmcrypt_open(ifd, key, keylen, DMCRYPT_LUKS2_OFFSET_SECTORS, node,
	    NULL, dc) != 0) {
		(void)snprintf(errbuf, errlen,
		    "%s: cannot open the dm-crypt mapping", what);
		return (-1);
	}
	return (0);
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
	    monitor_image_map(path, O_RDWR, key, keylen, node, dc, what, err,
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
static char		monitor_share_label[SESSION_IMAGE_LABEL_MAX + 1];

/* The share's key and label from its blob: 0, 1 none, -1 said. */
static int
monitor_share_blob(uint8_t *key, size_t len, char *label, size_t labellen)
{
	int	fd, rc;

	if ((fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (1);
	rc = monitor_keys_share(fd, key, len, label, labellen);
	(void)close(fd);
	if (rc < 0)
		warnx("monitor: the share's blob does not open");
	return (rc);
}

static int
monitor_share_key(uint8_t *out, size_t len)
{
	char	label[SESSION_IMAGE_LABEL_MAX + 1];

	return (monitor_share_up && len == KEYS_SHARE_KEY_LEN &&
	    monitor_share_blob(out, len, label, sizeof(label)) == 0 ? 0 : -1);
}

/*
 * The share, up, is libtt's too: an image of the world's in the slot past
 * the sessions', its points taken as a home's, opened and looked in
 * through any session that shares.  At the share's open or libtt's,
 * whichever is last.
 */
static void
monitor_tt_share(void)
{
	struct tt_dev	d;

	if (!monitor_share_up || monitor_tt == NULL)
		return;
	memset(&d, 0, sizeof(d));
	d.slot = TT_SHARE_SLOT;
	d.session = TT_SHARE;
	d.label = monitor_share_label;
	d.dc = &monitor_share;
	if (tt_home_add(monitor_tt, &d) != 0)
		warnx("monitor: points: the share not taken");
}

int
monitor_share_open(void)
{
	uint8_t	key[KEYS_SHARE_KEY_LEN];
	int	rc;

	rc = monitor_share_blob(key, sizeof(key), monitor_share_label,
	    sizeof(monitor_share_label));
	if (rc == 0 && monitor_image_up(monitor_share_label, key, sizeof(key),
	    "share", &monitor_share, SESSION_SHARE_ROOT,
	    MS_NOSUID | MS_NODEV) != 0)
		rc = -1;
	explicit_bzero(key, sizeof(key));	/* its last use */
	monitor_share_up = rc == 0;
	monitor_tt_share();
	return (rc);
}

void
monitor_share_close(void)
{
	if (!monitor_share_up)
		return;
	if (umount2(SESSION_SHARE_ROOT, 0) != 0)
		warn("monitor: umount %s", SESSION_SHARE_ROOT);
	/* Its point child may hold it suspended: then libtt closes it. */
	if (!tt_home_gone(monitor_tt, TT_SHARE_SLOT))
		(void)dmcrypt_close(&monitor_share);
	monitor_share_up = 0;
	monitor_store_stamp();	/* its use moved the share's times */
}

/* The world's VM kernels, up for the box's life (privsep.h). */
static struct dmcrypt	monitor_kernels;
static char		monitor_kernels_dir[SESSION_PATH_MAX];

/*
 * The blobs a VM's launch reads through and hashes -- its kernel, the
 * nctx-mesa archive, a GPU's firmware -- read into the page cache now,
 * by a child (mon_warm.h), so the first launch finds them there: cold,
 * they come off the disk inside a launch the compositor waits on, 100
 * MB of them with gpu-fw, four seconds from a stick.
 */
static void
monitor_kernels_warm(void)
{
	char	path[SESSION_PATH_MAX];

	if (monitor_warm_pid > 0 || snprintf(path, sizeof(path), "%s/kernel",
	    monitor_kernels_dir) >= (int)sizeof(path))
		return;
	monitor_warm_pid = mon_warm_start(path);
}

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
	else
		monitor_kernels_warm();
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

/* The swap, up for the box's life (privsep.h). */
static struct dmcrypt	monitor_swap;
static int		monitor_swap_up;

/*
 * The swap partition beside swmdata (swap_part_find: the GPT name the
 * install gave, on swmdata's disk) mapped plain at node under a key made
 * here, random, never stored: what the last boot paged out no key reads.
 * 0, 1 no swap partition, or -1 said.
 */
static int
monitor_swap_map(const char *node)
{
	uint8_t		key[SWAP_KEY_LEN];
	char		dev[300], err[128];
	struct stat	sb;
	int		fd, rc;

	if (monitor_swm_dev[0] == '\0' || swap_part_find("/sys/class/block",
	    monitor_swm_dev, dev, sizeof(dev)) != 0)
		return (1);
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
	if (getentropy(key, sizeof(key)) != 0) {
		warn("monitor: the swap's key");
		(void)close(fd);
		return (-1);
	}
	/* dmcrypt_open owns fd, on failure too. */
	rc = dmcrypt_open(fd, key, sizeof(key), 0, node, NULL, &monitor_swap);
	explicit_bzero(key, sizeof(key));	/* its last use */
	if (rc != 0) {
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
	char		node[SESSION_PATH_MAX];
	int		rc;

	(void)snprintf(node, sizeof(node), "%s/.swap", MONITOR_IMAGE_NODE_DIR);
	if ((rc = monitor_swap_map(node)) != 0)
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
	if (monitor_image_map(cfg->image, session_disk_mode(cfg) & O_ACCMODE,
	    key, sizeof(key), node, &ms->dc, cfg->name, errbuf, errlen) != 0)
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
		if (monitor_image_map(cfg->home, O_RDWR, hkey, sizeof(hkey),
		    node, &ms->dc_home, "home", errbuf, errlen) != 0)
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
 * launch.  A trunk is started only by the dom0 as PID 1 (its NICs and
 * GPUs are held there alone), whose stdio is no socket, which its VMM
 * refuses (vmm/main.c).
 */
static pid_t
monitor_launch(struct session_config *cfg)
{
	sigset_t	mask, omask;
	pid_t		pid;
	int		lp[2] = { -1, -1 };
	int		*keep;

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
	if (cfg->kind == SESSION_KIND_VM)
		monitor_stdout_expose();
	pid = session_launch(cfg);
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

/*
 * The hand-off's parts (mon_scrub.h): its alert, the GPU its object; a
 * net VM's alert none (alert.h).
 */
static void
monitor_scrub_alert(uint32_t code, size_t g)
{
	mon_async_raise(&monitor_alerts, code, alert_obj_is_gpu(code) ?
	    alert_gpu_obj(devs.fn[devs.g[g].fi].addr, g) : ALERT_OBJ_NONE,
	    NULL, (uint64_t)monitor_now_ms());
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
 * A directory of the monitor's on swmdata (/swmdata/gpu, /swmdata/hotplug),
 * 0700, made as the clock's floor's place is: on a mounted swmdata only
 * (PID 1), never through a link.  Its fd, or -1: none, and no record of
 * its is read or written (no GPU has a recorded ROM, no hot-plug disk is
 * this world's).
 */
static int
monitor_subdir_open(const char *name)
{
	struct stat	st;
	int		fd;

	if (monitor_swmdata_dir < 0)
		return (-1);
	if (mkdirat(monitor_swmdata_dir, name, 0700) != 0 && errno != EEXIST) {
		warn("monitor: %s/%s", SESSION_SWMDATA_ROOT, name);
		return (-1);
	}
	if ((fd = openat(monitor_swmdata_dir, name, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("monitor: %s/%s", SESSION_SWMDATA_ROOT, name);
		return (-1);
	}
	if (fstat(fd, &st) != 0 || st.st_uid != 0 || (st.st_mode & 077) != 0) {
		warnx("monitor: %s/%s is not root's alone: no record read",
		    SESSION_SWMDATA_ROOT, name);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * A GPU's note: sealed here, then written by a child of the monitor's,
 * which closes every descriptor but the directory's first (sealed_put).
 * The give never waits for it; its child's reap is the loop's.  No
 * world, no directory: none written.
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
		_exit(sealed_put(3, name, blob, n) == 0 ? 0 : 1);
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
	rc = sealed_put(monitor_gpu_dir, name, blob, n);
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

/* F9's evict: a GPU's record removed.  0, 1 there was none, -1 it stays. */
static int
monitor_gpu_record_drop(const struct gpu_rom_id *id)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (monitor_gpu_dir < 0 || monitor_keys_gpu_rec_name(id, name) != 0)
		return (-1);
	if (unlinkat(monitor_gpu_dir, name, 0) != 0) {
		if (errno == ENOENT)
			return (1);
		warn("gpu: %s: its record stays", id->addr);
		return (-1);
	}
	if (fsync(monitor_gpu_dir) != 0)
		warn("gpu: %s: its record's removal not synced", id->addr);
	warnx("gpu: %s %04x:%04x: its record evicted in F9", id->addr,
	    id->vendor, id->device);
	return (0);
}

static const struct mon_scrub_ops	monitor_scrub_ops = {
	.alert = monitor_scrub_alert,
	.say = monitor_scrub_say,
	.rom_read = monitor_scrub_rom,
	.note = monitor_gpu_note,
	.note_drop = monitor_gpu_note_drop,
	.record = monitor_gpu_record,
	.record_drop = monitor_gpu_record_drop,
	.screen_check = monitor_pass_check,
};

/*
 * GPU_APPROVE (F9): the held GPU named approved, its ROM as its last
 * probe read it recorded (mon_scrub_approve), the screen's password
 * checked there.  The reply's status is the answer.
 */
static int
handle_gpu_approve(int ctl_fd)
{
	struct helper_gpu_approve	body;
	uint32_t			status;
	size_t				g;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		explicit_bzero(&body, sizeof(body));	/* its password */
		warnx("monitor: failed to read GPU_APPROVE body");
		return (-1);	/* stream dead */
	}
	body.addr[sizeof(body.addr) - 1] = '\0';
	body.pass[sizeof(body.pass) - 1] = '\0';
	status = gpu_addr_ok(body.addr) ? mon_scrub_approve(&monitor_scrub,
	    &devs, body.addr, body.vendor, body.device,
	    body.pass, (uint64_t)time(NULL)) : HELPER_APPROVE_NONE;
	explicit_bzero(body.pass, sizeof(body.pass));
	if (status != HELPER_APPROVE_OK)
		warnx("gpu: %s: %s", body.addr, gpu_approve_words(status));
	/*
	 * A NIC: the trunk took its NICs at its start, without this one.
	 * Ended, the next trunk waits for the NIC's checks (settled) and
	 * takes it.
	 */
	for (g = 0; status == HELPER_APPROVE_OK && g < devs.ng; g++)
		if (strcmp(devs.fn[devs.g[g].fi].addr, body.addr) == 0 &&
		    gpu_is_net(&devs.fn[devs.g[g].fi]))
			monitor_trunk_kill("ends: a NIC approved in F9, the "
			    "next trunk takes it");
	return (send_status(ctl_fd, status));
}

/*
 * GPU_ROMS (F9): the world's records on swmdata, each read and opened
 * here, by address.
 */
static int
handle_gpu_roms(int ctl_fd)
{
	struct gpu_rom_rec	 rec[HELPER_GPU_ROMS];
	struct gpu_nic_rec	 nic[HELPER_GPU_ROMS];
	struct helper_gpu_roms	 r;
	size_t			 i, n = 0, more = 0, nn = 0, nmore = 0;
	int			 rc;

	memset(&r, 0, sizeof(r));
	if (monitor_gpu_dir < 0)
		rc = 1;
	else
		rc = monitor_keys_gpu_list(monitor_gpu_dir, rec,
		    HELPER_GPU_ROMS, &n, &more);
	r.status = rc > 0 ? HELPER_ROMS_NO_WORLD : rc < 0 ?
	    HELPER_ROMS_UNREAD : HELPER_ROMS_OK;
	r.n = (uint32_t)n;
	r.more = (uint32_t)more;
	for (i = 0; i < n; i++) {
		(void)strlcpy(r.r[i].addr, rec[i].id.addr,
		    sizeof(r.r[i].addr));
		r.r[i].vendor = rec[i].id.vendor;
		r.r[i].device = rec[i].id.device;
		r.r[i].subvendor = rec[i].id.subvendor;
		r.r[i].subdevice = rec[i].id.subdevice;
		r.r[i].src = rec[i].src;
		r.r[i].len = rec[i].len;
		r.r[i].watched = rec[i].watched;
		r.r[i].when = rec[i].when;
		r.r[i].how = rec[i].how;
		memcpy(r.r[i].sha, rec[i].sha, sizeof(r.r[i].sha));
	}
	/* Then the NICs measured here, in the room the ROMs left. */
	if (rc == 0 && monitor_keys_nic_list(monitor_gpu_dir, nic,
	    HELPER_GPU_ROMS - n, &nn, &nmore) == 0) {
		for (i = 0; i < nn; i++, r.n++) {
			(void)strlcpy(r.r[r.n].addr, nic[i].id.addr,
			    sizeof(r.r[r.n].addr));
			r.r[r.n].vendor = nic[i].id.vendor;
			r.r[r.n].device = nic[i].id.device;
			r.r[r.n].subvendor = nic[i].id.subvendor;
			r.r[r.n].subdevice = nic[i].id.subdevice;
			r.r[r.n].kind = HELPER_ROM_KIND_NIC;
			r.r[r.n].src = GPU_ROM_SRC_NONE;
			r.r[r.n].when = nic[i].when;
			r.r[r.n].how = nic[i].how;
			memcpy(r.r[r.n].sha, nic[i].kernel,
			    sizeof(r.r[r.n].sha));
		}
		r.more += (uint32_t)nmore;
	}
	return (send_record(ctl_fd, &r, sizeof(r)));
}

/*
 * GPU_REVOKE (F9): the named GPU's record evicted (mon_scrub_revoke).
 * The reply's status is the answer.
 */
static int
handle_gpu_revoke(int ctl_fd)
{
	struct helper_gpu_revoke	body;
	struct gpu_rom_id		id;
	uint32_t			status;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		warnx("monitor: failed to read GPU_REVOKE body");
		return (-1);	/* stream dead */
	}
	body.addr[sizeof(body.addr) - 1] = '\0';
	memset(&id, 0, sizeof(id));
	(void)strlcpy(id.addr, body.addr, sizeof(id.addr));
	id.vendor = body.vendor;
	id.device = body.device;
	id.subvendor = body.subvendor;
	id.subdevice = body.subdevice;
	if (body.kind == HELPER_ROM_KIND_NIC)
		status = gpu_addr_ok(body.addr) ? monitor_nic_revoke(&id) :
		    HELPER_REVOKE_NONE;
	else if (body.kind != HELPER_ROM_KIND_ROM)
		status = HELPER_REVOKE_NONE;
	else
		status = gpu_addr_ok(body.addr) ?
		    mon_scrub_revoke(&monitor_scrub, &devs, &id) :
		    HELPER_REVOKE_NONE;
	if (status != HELPER_REVOKE_OK)
		warnx("gpu: %s: %s", body.addr, gpu_revoke_words(status));
	return (send_status(ctl_fd, status));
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
	const struct dev_one	*o;
	char			 w[160];
	size_t			 g;

	for (g = 0; g < devs.ng; g++) {
		if (!mon_scrub_cycles(&devs, g))
			continue;
		o = &devs.g[g];
		if (o->hand == GPU_HAND_HELD)
			continue;
		gpu_hand_line(o, w, sizeof(w));
		warnx("gpu: %s: %s %s%s%s", vm, devs.fn[o->fi].addr,
		    o->hand == GPU_HAND_IN_USE ? "" : "not ready (", w,
		    o->hand == GPU_HAND_IN_USE ? "" : ")");
		return;
	}
}

/*
 * Device g given whole to who: its gate and topology read again,
 * expecting vfio-pci; the tree with its probe's proofs; then given, its
 * container, group and functions into *c, *gr and fns.  A gate that fails
 * holds it for the boot; a tree that falls leaves it ready; each says its
 * line, tag first, and raises its alert, the device its object and who
 * its session.  0 given; -1 not.
 */
static int
monitor_give_whole(size_t g, const char *tag, const char *who,
    struct gpu_pick *pick, int *c, int *gr, char *fns, size_t fnslen)
{
	struct gpu_vm	 vm;
	struct dev_one	*o = &devs.g[g];
	const char	*addr = devs.fn[o->fi].addr;
	char		 line[GPU_VMM_LINE_MAX + GPU_TOPO_LINE];
	uint32_t	 code;
	int		 n;

	pick->path = GPU_NONE;
	gpu_gate("/sys", &devs, g, GPU_EXPECT_VFIO);
	if (o->fails != 0) {
		(void)snprintf(line, sizeof(line), "%s: %s: the gate at its "
		    "start: %u: %s%s%s; held for the boot", tag, addr,
		    o->first, gpu_check_words(o->first, o->why7),
		    o->why7 == GPU_WHY7_TOPOLOGY ? ", " : "",
		    o->why7 == GPU_WHY7_TOPOLOGY ? o->topo : "");
		code = ALERT_GPU_CHECK(o->first);
		mon_scrub_end(&devs, g, o->why7 == GPU_WHY7_TOPOLOGY ?
		    GPU_HELD_TOPOLOGY : GPU_HELD_GATE, o->first, 0);
		goto said;
	}
	vm.gpu = addr;
	vm.nctx = 0;
	vm.gfxvm = 0;
	gpu_tree(&devs, &vm, &o->hand_at, pick);
	if (pick->path != GPU_VFIO) {
		n = pick->fell & 0x0f;
		if (pick->fell & GPU_FELL_UNPROVEN)
			(void)snprintf(line, sizeof(line), "%s: %s not given: "
			    "%u: %s, not proven", tag, addr, n,
			    gpu_check_words((uint8_t)n, o->why7));
		else
			(void)snprintf(line, sizeof(line), "%s: %s not given: "
			    "%#x", tag, addr, pick->fell);
		code = n >= 1 && n <= 8 ? ALERT_GPU_CHECK(n) :
		    ALERT_GPU_NOT_GIVEN;
		pick->path = GPU_NONE;
		goto said;
	}
	if (mon_scrub_give(&monitor_scrub, &devs, g, who,
	    (uint64_t)time(NULL), c, gr, fns, fnslen) != 0) {
		warnx("%s: %s not given: not ready", tag, addr);
		pick->path = GPU_NONE;
		return (-1);
	}
	return (0);
said:
	warnx("%s", line);
	mon_async_raise(&monitor_alerts, code, alert_gpu_obj(addr, g), who,
	    (uint64_t)monitor_now_ms());
	return (-1);
}

/*
 * The whole GPU for a guest VM: the GPU gpu_name names, given
 * (monitor_give_whole), its container, group and functions into cfg and
 * its index into *given.  The VM falls to the next path.
 */
static void
monitor_vm_whole(struct session_config *cfg, struct gpu_pick *pick,
    int *given)
{
	char	tag[16 + SESSION_NAME_MAX];
	int	g, c, gr;

	*given = -1;
	pick->path = GPU_NONE;
	if ((g = gpu_name(&devs, GPU_ROLE_GUEST)) < 0) {
		monitor_vm_no_gpu(cfg->name);
		return;
	}
	(void)snprintf(tag, sizeof(tag), "gpu: %s", cfg->name);
	if (monitor_give_whole((size_t)g, tag, cfg->name, pick, &c, &gr,
	    monitor_vm_fns, sizeof(monitor_vm_fns)) != 0)
		return;
	cfg->vfio_container = c;
	cfg->vfio_group[0] = gr;
	cfg->vfio_fns = monitor_vm_fns;
	*given = g;
}

/*
 * The units of role for the VM who, its lines tag's: each "ready" one
 * gpu_name names, given as a guest's GPU is (monitor_give_whole), into u.
 * The first one's container is the VMM's, each group its own -V, every
 * function in one list.  One its gate holds, the next; one that stays
 * ready ends the list.  The VM starts with the rest.
 */
static void
monitor_units_give(struct session_config *cfg, int role, const char *tag,
    const char *who, struct monitor_units *u)
{
	struct gpu_pick	 pick;
	char		 fns[MON_SCRUB_FNS * MON_SCRUB_ADDR];
	size_t		 n = 0, off = 0;
	int		 g, c, gr;
	uint8_t		 held;

	u->fns[0] = '\0';
	while (n < SESSION_VFIO_GROUPS && (g = gpu_name(&devs, role)) >= 0) {
		held = devs.g[g].hand;
		if (monitor_give_whole((size_t)g, tag, who, &pick, &c, &gr,
		    fns, sizeof(fns)) != 0) {
			/* Held by its gate, the next; else it stays ready. */
			if (devs.g[g].hand != held)
				continue;
			break;
		}
		/* One container: the VMM puts every group in it. */
		if (n == 0)
			cfg->vfio_container = c;
		else
			(void)close(c);
		cfg->vfio_group[n] = gr;
		off += (size_t)snprintf(u->fns + off, sizeof(u->fns) - off,
		    "%s%s", n != 0 ? "," : "", fns);
		u->g[n++] = g;
		warnx("%s: %s given whole", tag, devs.fn[devs.g[g].fi].addr);
	}
	if (n != 0)
		cfg->vfio_fns = u->fns;
}

/*
 * The end of the VM that has u, its VMM's raw wait status, or -1 for a
 * launch that never ran: each unit to the hold, as a VM's GPU
 * (monitor_vm_gpu_end); after it, a NIC is to check again, any other
 * held till power off.
 */
static void
monitor_units_end(struct monitor_units *u, const char *tag, int status)
{
	uint32_t	alert = 0;
	size_t		i;
	int		why = GPU_HELD_NONE, check = 0;

	if (status != -1)
		why = mon_scrub_end_why(status, &check, &alert);
	for (i = 0; i < SESSION_VFIO_GROUPS && u->g[i] >= 0; i++) {
		mon_scrub_end(&devs, (size_t)u->g[i], why, check, alert);
		warnx("%s: %s back: the hold next", tag,
		    devs.fn[devs.g[u->g[i]].fi].addr);
		u->g[i] = -1;
	}
}

/*
 * dev.vm's bus to the compositor (MON_SYNC_DEVVM), the monitor's copy
 * then closed: no copy.  A channel full now (EAGAIN, ENOBUFS) is tried
 * again the next pass, as the trunk's ports wait for room; any other
 * failure ends dev.vm, whose devices are then gone until power off.
 */
static void
monitor_devvm_hand(void)
{
	struct mon_sync_rec	r;
	int			rc = -1;

	if (monitor_devvm_bus < 0)
		return;
	memset(&r, 0, sizeof(r));
	r.op = MON_SYNC_DEVVM;
	r.gen = MON_SYNC_GEN_NONE;
	if (monitor_trunk.chan >= 0 && (rc = net_rec_send(monitor_trunk.chan,
	    &r, sizeof(r), monitor_devvm_bus)) != 0 && (errno == EAGAIN ||
	    errno == ENOBUFS))
		return;
	if (rc != 0) {
		warnx("dev.vm: pid %d could not be handed its bus, killing it",
		    (int)monitor_devvm_pid);
		(void)kill(monitor_devvm_pid, SIGKILL);
	}
	(void)close(monitor_devvm_bus);
	monitor_devvm_bus = -1;
}

/*
 * dev.vm's start (dev_vm=1), once a boot: when an xHCI is ready and every
 * one that goes round the cycle is at rest, each ready one given whole
 * (monitor_units_give), the tree's swm-vmm as the net VM's
 * (monitor_trunk_vmm), its bus handed to the compositor (MON_SYNC_DEVVM,
 * monitor_devvm_hand).  None given, or a launch that fails: said, and none
 * again this boot.
 */
static void
monitor_devvm_tick(void)
{
	struct session_config	cfg;
	char			errbuf[256], bad[SESSION_PATH_MAX] = "";

	monitor_devvm_hand();
	if (!privsep_dev_vm || monitor_devvm_ran ||
	    !mon_scrub_settled(&devs, GPU_ROLE_DEV) ||
	    gpu_name(&devs, GPU_ROLE_DEV) < 0)
		return;
	monitor_devvm_ran = 1;
	if (!monitor_tree_bin_ok(monitor_trunk_vmm, bad, sizeof(bad))) {
		warnx("dev.vm: no swm-vmm it may run%s%s",
		    bad[0] != '\0' ? ": " : "", bad);
		return;
	}
	if (session_devvm_config(&cfg, monitor_trunk_vmm,
	    monitor_trunk_can_run(), errbuf, sizeof(errbuf)) != 0 ||
	    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("dev.vm: %s", errbuf);
		return;
	}
	if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0)
		warnx("dev.vm: no uplink port: %s", errbuf);
	else if (cfg.net != SESSION_NET_SWITCH)
		warnx("dev.vm: no uplink port: the net VM cannot run");
	monitor_units_give(&cfg, GPU_ROLE_DEV, "dev.vm", DEVVM_NAME,
	    &monitor_devvm_units);
	if (monitor_devvm_units.g[0] < 0) {
		session_vm_files_close(&cfg);
		session_net_close(&cfg);
		warnx("dev.vm: no controller given");
		return;
	}
	monitor_devvm_pid = monitor_launch(&cfg);
	session_vm_files_close(&cfg);
	/* The switch end the monitor's, the VMM's end its own now. */
	if (monitor_devvm_pid >= 0 && cfg.net_port > 0) {
		monitor_uplink_end = cfg.net_port;
		monitor_uplink.reach = cfg.reach;
		cfg.net_port = 0;
	}
	session_net_close(&cfg);
	if (monitor_devvm_pid < 0) {
		monitor_units_end(&monitor_devvm_units, "dev.vm", -1);
		(void)session_cleanup(DEVVM_NAME);
		warnx("dev.vm: the launch failed");
		return;
	}
	monitor_out_take(&monitor_devvm_out, &monitor_out_main, "dev.vm");
	warnx("dev.vm: started (pid %d)", (int)monitor_devvm_pid);
	monitor_devvm_bus = cfg.bus_fd;
	monitor_devvm_hand();
}

/*
 * dev.vm reaped, its VMM's raw wait status, or -1 stopped by the
 * monitor's end: said; its controllers to the hold, held till power off;
 * its bus, if not handed on, and its cgroup gone.  Never again this
 * boot: its devices are gone until power off.
 * XXX an alert of it: "device VM ended: its devices gone until power off".
 */
static void
monitor_devvm_gone(int status)
{
	if (status == -1)
		warnx("dev.vm: stopped");
	else if (WIFSIGNALED(status))
		warnx("dev.vm: killed by signal %d; its devices gone until "
		    "power off", WTERMSIG(status));
	else
		warnx("dev.vm: exited %d; its devices gone until power off",
		    WEXITSTATUS(status));
	monitor_out_close(&monitor_devvm_out);
	monitor_units_end(&monitor_devvm_units, "dev.vm", status);
	if (monitor_devvm_bus >= 0)
		(void)close(monitor_devvm_bus);
	monitor_devvm_bus = -1;
	monitor_devvm_pid = -1;
	if (monitor_uplink_end >= 0)
		(void)close(monitor_uplink_end);
	monitor_uplink_end = -1;
	monitor_uplink_let = 0;
	monitor_uplink_mbps = 0;
	(void)session_cleanup(DEVVM_NAME);
}

/*
 * dev.vm's uplink on the switch while its gate stands: dev.vm runs with
 * its port, the owner's consent stands, and the adapter it names is the
 * one device dev.vm has let in (monitor_uplink_let, the compositor's
 * word).  Its copy made at the gate's open; released at its close, held
 * until the net VM drops it (monitor_port_release).  Each change said; a
 * copy not made, once till one is or the gate shuts.
 */
static void
monitor_uplink_gate(void)
{
	static int	nocopy;
	int		open;

	open = monitor_uplink_end >= 0 && monitor_uplink_consent &&
	    monitor_uplink_let && memcmp(monitor_uplink_let_id,
	    monitor_uplink_rec.id, sizeof(monitor_uplink_let_id)) == 0;
	if (!open)
		nocopy = 0;
	if (open && monitor_uplink.fd == -1) {
		monitor_uplink.fd = fcntl(monitor_uplink_end, F_DUPFD_CLOEXEC,
		    3);
		if (monitor_uplink.fd == -1 && !nocopy)
			warn("dev.vm: no copy of its port");
		else if (monitor_uplink.fd != -1)
			warnx("dev.vm: its uplink %s:%s on the switch",
			    monitor_uplink_rec.vendor,
			    monitor_uplink_rec.product);
		nocopy = monitor_uplink.fd == -1;
	} else if (!open && monitor_uplink.fd != -1 && !monitor_uplink.held) {
		warnx("dev.vm: its uplink off the switch: %s",
		    monitor_uplink_end < 0 ? "dev.vm gone" :
		    !monitor_uplink_consent ? "the consent taken back" :
		    "not the one device let in");
		monitor_port_release(&monitor_uplink, NET_TAG_UPLINK);
	}
}

/*
 * dev.vm's port's rate in bytes a second: its adapter's speed, at most
 * DEVVM_UPLINK_MBPS; a port's gigabit while unknown.
 */
static uint64_t
monitor_uplink_rate(void)
{
	if (monitor_uplink_mbps == 0)
		return (NET_SWITCH_PORT_RATE);
	return ((uint64_t)(monitor_uplink_mbps < DEVVM_UPLINK_MBPS ?
	    monitor_uplink_mbps : DEVVM_UPLINK_MBPS) * 1000000 / 8);
}

/*
 * CONSENT: the adapter u, F9's, still the one let in; a world; then the
 * screen's password, last, under its backoff; then its record written.
 * NULL, or the refusal's words.
 */
static const char *
monitor_uplink_give(const struct bus_dev_usb *u, const char *pass)
{
	struct monitor_uplink_rec	r;
	int				throttled = 0;

	memset(&r, 0, sizeof(r));
	if (!monitor_uplink_let || bus_msg_validate_dev_usb(u) != 0)
		return ("refused: adapter not alone in dev.vm");
	monitor_uplink_id(u, r.id);
	if (memcmp(r.id, monitor_uplink_let_id, sizeof(r.id)) != 0)
		return ("refused: adapter not alone in dev.vm");
	if (monitor_gpu_dir < 0)
		return ("refused: no world swmdata");
	if (!monitor_pass_check(pass, &throttled))
		return (throttled ? "refused: password wrong; wait, try again" :
		    "refused: password wrong");
	(void)strlcpy(r.vendor, u->attr[BUS_DEV_VENDOR], sizeof(r.vendor));
	(void)strlcpy(r.product, u->attr[BUS_DEV_PRODUCT], sizeof(r.product));
	if (monitor_keys_uplink_put(monitor_gpu_dir, &r) != 0)
		return ("refused: record not written");
	monitor_uplink_rec = r;
	monitor_uplink_consent = 1;
	warnx("dev.vm: the uplink's consent given in F9, for %s:%s, recorded",
	    r.vendor, r.product);
	monitor_trunk_kill("ends: dev.vm's uplink consented to in F9, the next "
	    "trunk takes its link");
	return (NULL);
}

/*
 * REVOKE: the consent gone at once, its record removed.  NULL, or the
 * words of a record that stays on swmdata: off now, and on again at the
 * next boot, which the owner is told.
 */
static const char *
monitor_uplink_revoke(void)
{
	int	rc;

	if (monitor_uplink_consent)
		monitor_trunk_kill("ends: dev.vm's uplink taken back in F9, the "
		    "next trunk is without its link");
	monitor_uplink_consent = 0;
	memset(&monitor_uplink_rec, 0, sizeof(monitor_uplink_rec));
	if ((rc = monitor_keys_uplink_drop(monitor_gpu_dir)) < 0)
		return ("record not deleted: back at the next boot");
	if (rc == 0)
		warnx("dev.vm: the uplink's consent taken back in F9");
	return (NULL);
}

/*
 * DEVVM_UPLINK (helper.h): the compositor's LET_IN, the record of the one
 * device let in kept as its identity, none while no dev.vm runs; F9's
 * GET, CONSENT, REVOKE.  The gate judged after each.  The reply, a
 * refusal's words or the state; the password wiped.
 */
static int
handle_devvm_uplink(int ctl_fd)
{
	struct helper_devvm_uplink	 b;
	const char			*why = NULL;

	if (readn(ctl_fd, &b, sizeof(b)) != 0) {
		explicit_bzero(&b, sizeof(b));
		warnx("monitor: failed to read DEVVM_UPLINK body");
		return (-1);	/* stream dead */
	}
	b.pass[sizeof(b.pass) - 1] = '\0';
	if (b.mode < HELPER_UPLINK_LET_IN || b.mode > HELPER_UPLINK_REVOKE ||
	    b.consent != 0 || b.open != 0 || b.zero != 0 ||
	    b.mbps > BUS_DEV_LINK_MBPS ||
	    (b.mode != HELPER_UPLINK_LET_IN && (b.mbps != 0 || b.n != 0)) ||
	    (b.mode != HELPER_UPLINK_CONSENT && b.pass[0] != '\0'))
		why = "a request the compositor does not make";
	else if (b.mode == HELPER_UPLINK_LET_IN) {
		monitor_uplink_let = monitor_devvm_pid != -1 && b.n == 1 &&
		    bus_msg_validate_dev_usb(&b.dev) == 0;
		if (monitor_uplink_let)
			monitor_uplink_id(&b.dev, monitor_uplink_let_id);
		else
			b.mbps = 0;
		if (b.mbps != monitor_uplink_mbps) {
			monitor_uplink_mbps = b.mbps;
			warnx("dev.vm: its uplink's rate %llu Mbit/s%s",
			    (unsigned long long)(monitor_uplink_rate() * 8 /
			    1000000), b.mbps == 0 ? ", its speed unknown" : "");
		}
	} else if (b.mode == HELPER_UPLINK_CONSENT)
		why = monitor_uplink_give(&b.dev, b.pass);
	else if (b.mode == HELPER_UPLINK_REVOKE)
		why = monitor_uplink_revoke();
	explicit_bzero(b.pass, sizeof(b.pass));
	monitor_uplink_gate();
	if (why != NULL) {
		warnx("dev.vm: uplink: %s", why);
		send_error(ctl_fd, why);
		return (0);
	}
	memset(&b.dev, 0, sizeof(b.dev));
	b.consent = monitor_uplink_consent;
	if (b.consent) {
		(void)strlcpy(b.dev.attr[BUS_DEV_VENDOR],
		    monitor_uplink_rec.vendor, sizeof(b.dev.attr[0]));
		(void)strlcpy(b.dev.attr[BUS_DEV_PRODUCT],
		    monitor_uplink_rec.product, sizeof(b.dev.attr[0]));
	}
	b.open = monitor_uplink.fd != -1;
	return (send_record(ctl_fd, &b, sizeof(b)));
}

/* A VM's functions on -F for the scratch VM of a NIC's measurement. */
static char	monitor_nicm_fns[MON_SCRUB_FNS * MON_SCRUB_ADDR];

/* 64 hex digits into out: 0, or -1. */
static int
monitor_hex32(const char *hex, uint8_t out[GPU_ROM_SHA])
{
	unsigned int	v;
	size_t		i;

	if (strlen(hex) != 2 * GPU_ROM_SHA)
		return (-1);
	for (i = 0; i < GPU_ROM_SHA; i++) {
		if (!isxdigit((unsigned char)hex[2 * i]) ||
		    !isxdigit((unsigned char)hex[2 * i + 1]) ||
		    sscanf(hex + 2 * i, "%2x", &v) != 1)
			return (-1);
		out[i] = (uint8_t)v;
	}
	return (0);
}

/*
 * A NIC's measurement's scratch VM (mon_nicm.h): the trunk's config and
 * kernel, the net VM's, under its own name and uid (net_nicm_config), so
 * the trunk runs on beside it; NIC g given whole as the trunk's are
 * (monitor_give_whole), no port ever sent; its control end kept till its
 * reap.  Its pid and its kernel's digest, or -1: the card ready, or
 * ended to the hold.
 */
static pid_t
monitor_nicm_launch(size_t g, uint8_t kernel[GPU_ROM_SHA])
{
	struct session_config	cfg;
	struct gpu_pick		pick;
	char			errbuf[256], bad[SESSION_PATH_MAX] = "";
	pid_t			pid;
	int			c, gr, ctl;

	if (!monitor_trunk_can_run() ||
	    !monitor_tree_bin_ok(monitor_trunk_vmm, bad, sizeof(bad))) {
		warnx("nicm: no swm-vmm the net VM may run%s%s",
		    bad[0] != '\0' ? ": " : "", bad);
		return (-1);
	}
	if (net_nicm_config(&cfg, monitor_trunk_vmm, errbuf,
	    sizeof(errbuf)) != 0 ||
	    session_vm_files_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("nicm: %s", errbuf);
		return (-1);
	}
	if (monitor_hex32(cfg.kernel_hash, kernel) != 0 ||
	    session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("nicm: the scratch VM: %s", cfg.kernel_hash[0] == '\0' ?
		    "no kernel digest" : errbuf);
		session_vm_files_close(&cfg);
		return (-1);
	}
	ctl = cfg.net_port;
	cfg.net_port = 0;
	if (monitor_give_whole(g, "nicm", NET_NICM_NAME, &pick, &c, &gr,
	    monitor_nicm_fns, sizeof(monitor_nicm_fns)) != 0) {
		(void)close(ctl);
		session_vm_files_close(&cfg);
		session_net_close(&cfg);
		return (-1);
	}
	cfg.net_port = ctl;
	cfg.vfio_container = c;
	cfg.vfio_group[0] = gr;
	cfg.vfio_fns = monitor_nicm_fns;
	if (mon_netfw_open("/" KEYS_FIRMWARE_DIR KEYS_FIRMWARE_NETVM, &cfg,
	    errbuf, sizeof(errbuf)) == 0 && errbuf[0] != '\0')
		warnx("nicm: no firmware: %s", errbuf);
	cfg.net_dns = privsep_dns;
	memcpy(cfg.net_ntp, privsep_ntp.a, sizeof(cfg.net_ntp));
	cfg.net_ntp_n = privsep_ntp.n;
	pid = monitor_launch(&cfg);
	cfg.net_port = 0;
	session_vm_files_close(&cfg);
	session_net_close(&cfg);
	if (pid < 0) {
		(void)close(ctl);
		(void)session_cleanup(NET_NICM_NAME);
		mon_scrub_end(&devs, g, GPU_HELD_NONE, 0, 0);
		warnx("nicm: the scratch VM's launch failed");
		return (-1);
	}
	monitor_nicm_ctl = ctl;
	monitor_out_take(&monitor_nicm_out, &monitor_out_main, "nicm");
	return (pid);
}

static uint64_t
monitor_nicm_now(void)
{
	return ((uint64_t)monitor_now_ms());
}

static void
monitor_nicm_kill(pid_t pid)
{
	(void)kill(pid, SIGKILL);
}

/*
 * F5's approval: the NIC's record sealed and written here, the user's
 * answer waiting on it, as F9's ROM record (monitor_gpu_record).
 */
static int
monitor_nicm_record(const struct gpu_nic_rec *rec)
{
	uint8_t	blob[KEYS_BLOB_OVERHEAD + GPU_NIC_REC_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	size_t	n;
	int	rc;

	if (monitor_gpu_dir < 0 || (n = monitor_keys_nic_rec(rec, name, blob,
	    sizeof(blob))) == 0)
		return (-1);
	rc = sealed_put(monitor_gpu_dir, name, blob, n);
	explicit_bzero(blob, sizeof(blob));
	warnx("nicm: %s %04x:%04x: %s", rec->id.addr, rec->id.vendor,
	    rec->id.device, rc == 0 ? "approved in F5, recorded" :
	    "the approval's record not written");
	return (rc);
}

/* The box a record binds (gpu_box_ident): 0, or -1 none, said. */
static int
monitor_nicm_box(uint8_t out[GPU_ROM_SHA])
{
	if (gpu_box_ident("/sys", out) == 0)
		return (0);
	warnx("nicm: no box identity: no record");
	return (-1);
}

static const struct mon_nicm_ops	monitor_nicm_ops = {
	.now = monitor_nicm_now,
	.launch = monitor_nicm_launch,
	.kill = monitor_nicm_kill,
	.say = monitor_scrub_say,
	.record = monitor_nicm_record,
	.box = monitor_nicm_box,
};

/* Its scratch VM reaped: its control end, its output, its cgroup. */
static void
monitor_nicm_gone(void)
{
	if (monitor_nicm_ctl >= 0)
		(void)close(monitor_nicm_ctl);
	monitor_nicm_ctl = -1;
	monitor_out_close(&monitor_nicm_out);
	(void)session_cleanup(NET_NICM_NAME);
}

/* NIC g's identity: its address, its ids and its subsystem's (sysfs). */
static void
monitor_nic_id(size_t g, struct gpu_rom_id *id)
{
	const struct gpu_fn	*f = &devs.fn[devs.g[g].fi];
	char			 dir[PATH_MAX], v[32];

	memset(id, 0, sizeof(*id));
	(void)strlcpy(id->addr, f->addr, sizeof(id->addr));
	id->vendor = f->vendor;
	id->device = f->device;
	if (snprintf(dir, sizeof(dir), "/sys/bus/pci/devices/%s", f->addr) >=
	    (int)sizeof(dir))
		return;
	if (sys_line(dir, "subsystem_vendor", v, sizeof(v)) == 0)
		id->subvendor = (uint32_t)strtoul(v, NULL, 16);
	if (sys_line(dir, "subsystem_device", v, sizeof(v)) == 0)
		id->subdevice = (uint32_t)strtoul(v, NULL, 16);
}

/*
 * The NICs measured here and approved, at the loop's start: each NIC its
 * release row leaves unmeasured, its record read; one that holds for its
 * card, address, group and the net VM's kernel is allowed for the boot
 * (mon_nicm_apply), each said.  The kernel's digest read once, only with
 * such a NIC in the box.
 */
static void
monitor_nic_here(void)
{
	static const char *const	 w[] = {
		[GPU_NIC_REC_DEVICE] = "another card",
		[GPU_NIC_REC_GROUP] = "another IOMMU group",
		[GPU_NIC_REC_KERNEL] = "another net VM kernel",
		[GPU_NIC_REC_BOX] = "another box",
	};
	uint8_t			 boxid[GPU_ROM_SHA];
	char			 root[SESSION_PATH_MAX], blob[SESSION_PATH_MAX];
	char			 hash[SESSION_HASH_MAX], err[256];
	struct gpu_nic_rec	 rec;
	struct gpu_rom_id	 id;
	off_t			 n;
	size_t			 g;
	int			 fd, rc, why, have_box = -1;

	memset(boxid, 0, sizeof(boxid));
	for (g = 0; g < devs.ng; g++) {
		if (!dev_box_measurable(&devs, g))
			continue;
		if (!monitor_netvm_kernel_ok) {
			if (session_launcher_tree(root, sizeof(root), NULL, err,
			    sizeof(err)) != 0 || (fd = kernel_blob_resolve(root,
			    NULL, "netvm", (off_t)SESSION_VM_FILE_MAX, blob,
			    sizeof(blob), hash, sizeof(hash), &n, err,
			    sizeof(err))) < 0) {
				warnx("nicm: the net VM's kernel: %s", err);
				return;
			}
			(void)close(fd);
			if (monitor_hex32(hash, monitor_netvm_kernel) != 0)
				return;
			monitor_netvm_kernel_ok = 1;
		}
		/* The box, read once, with the first NIC that may use it. */
		if (have_box < 0 && (have_box = gpu_box_ident("/sys",
		    boxid) == 0) == 0) {
			warnx("nicm: no box identity: no record used");
			return;
		}
		monitor_nic_id(g, &id);
		rc = monitor_keys_nic(monitor_gpu_dir, &id, &rec);
		if (mon_nicm_apply(&devs, g, &id, rc, &rec,
		    monitor_netvm_kernel, boxid, &why))
			warnx("nicm: %s: %s: allowed", id.addr,
			    rec.how == GPU_ROM_HOW_INSTALL ?
			    "approved at install" : "measured here, approved");
		else if (why >= GPU_NIC_REC_DEVICE && why <= GPU_NIC_REC_BOX)
			warnx("nicm: %s: its record: %s: not used", id.addr,
			    w[why]);
		else if (rc < 0)
			warnx("nicm: %s: its record does not open", id.addr);
	}
}

/*
 * F9's delete of a NIC's record: removed, as a ROM record is
 * (monitor_gpu_record_drop's way); the card, if in the box, its release
 * row back; ready, to the hold; the trunk's, the trunk ended.
 * HELPER_REVOKE_*.
 */
static uint32_t
monitor_nic_revoke(const struct gpu_rom_id *id)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];
	size_t	g, i;

	if (monitor_gpu_dir < 0 || monitor_keys_nic_name(id, name) != 0)
		return (HELPER_REVOKE_NO_WORLD);
	for (g = 0; g < devs.ng; g++)
		if (strcmp(devs.fn[devs.g[g].fi].addr, id->addr) == 0)
			break;
	if (g < devs.ng && (devs.g[g].hand == GPU_HAND_TAKING ||
	    devs.g[g].hand == GPU_HAND_PROBING ||
	    devs.g[g].hand == GPU_HAND_HOLDING || ((int)g == monitor_nicm.g &&
	    mon_nicm_busy(&monitor_nicm))))
		return (HELPER_REVOKE_BUSY);
	if (unlinkat(monitor_gpu_dir, name, 0) != 0) {
		if (errno == ENOENT)
			return (HELPER_REVOKE_NONE);
		warn("nicm: %s: its record stays", id->addr);
		return (HELPER_REVOKE_WRITE);
	}
	if (fsync(monitor_gpu_dir) != 0)
		warn("nicm: %s: its record's removal not synced", id->addr);
	warnx("nicm: %s %04x:%04x: its record deleted in F9", id->addr,
	    id->vendor, id->device);
	if (g == devs.ng || devs.fn[devs.g[g].fi].vendor != id->vendor ||
	    devs.fn[devs.g[g].fi].device != id->device ||
	    !dev_box_is_here(&devs, g))
		return (HELPER_REVOKE_OK);
	(void)dev_box_here(&devs, g, 0);
	if ((int)g == monitor_nicm.g)
		monitor_nicm.step = HELPER_NICM_STEP_NONE;
	if (devs.g[g].hand == GPU_HAND_READY)
		mon_scrub_end(&devs, g, GPU_HELD_NONE, 0, 0);
	for (i = 0; i < SESSION_VFIO_GROUPS; i++)
		if (monitor_trunk_units.g[i] == (int)g)
			monitor_trunk_kill("ends: a NIC's record deleted "
			    "in F9");
	return (HELPER_REVOKE_OK);
}

/*
 * A NIC approved in F5: each session that has no network for want of one
 * (nic_waits) ended, as a destroy ends a VM with a GPU -- SIGTERM now,
 * SIGKILL 5 s on, from the loop, its reap the end -- its alert
 * (ALERT_END_UPLINK) now, its name the session's, none at its end.  A
 * VM's NIC is made at its launch, never added after, so the compositor
 * starts it again at its next spawn (spawn_custom), on the switch.  A
 * record applied at the monitor's start needs none: it comes before any
 * session.
 */
/* The sessions as an approval sees them (net_trunk_waits_n), into w. */
static void
monitor_waiters(struct net_trunk_waiter *w)
{
	int	i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		w[i].name = msessions[i].name;
		w[i].active = msessions[i].active;
		w[i].waits = msessions[i].nic_waits;
		w[i].ending = msessions[i].gpu_destroy ||
		    msessions[i].uplink_end;
	}
}

static void
monitor_nic_waits_end(void)
{
	struct net_trunk_waiter	 w[MONITOR_MAX_SESSIONS];
	struct monitor_session	*ms;
	char			 names[256];
	uint64_t		 now = (uint64_t)monitor_now_ms();
	int			 i;

	monitor_waiters(w);
	if (net_trunk_waits_end(w, MONITOR_MAX_SESSIONS, names,
	    sizeof(names)) == 0)
		return;
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		ms = &msessions[i];
		if (!ms->nic_waits || w[i].waits)
			continue;
		ms->nic_waits = 0;
		ms->uplink_end = 1;
		ms->gpu_destroy = 1;
		ms->gpu_term_at = now;
		ms->gpu_kill_at = now + 5000;
		warnx("session %s: ended for the uplink; its next spawn starts "
		    "it on the switch", ms->name);
		mon_async_raise(&monitor_alerts, ALERT_END_UPLINK,
		    monitor_slot_tag(ms), ms->name, now);
	}
	warnx("NET: sessions restarted for uplink: %s", names);
}

/* The network card at addr: its own reason (dev_net_state), or NONE. */
static uint32_t
monitor_card_why(const char *addr)
{
	size_t	g, n;
	int	with;

	n = monitor_units_n(&monitor_trunk_units);
	for (g = 0; g < devs.ng; g++)
		if (gpu_is_net(&devs.fn[devs.g[g].fi]) &&
		    strcmp(devs.fn[devs.g[g].fi].addr, addr) == 0)
			return (dev_net_state(&devs, monitor_trunk_units.g,
			    n, -1, g, &with));
	return (HELPER_NET_UPLINK_NONE);
}

/*
 * NIC_MEASURE (F9): START measures the NIC named on this box, one not
 * measured, the trunk running on beside its scratch VMs (their own name
 * and uid); APPROVE records the one that passed, and the trunk ended, so
 * the next one takes it.  The reply's status is the answer.
 */
static int
handle_nic_measure(int ctl_fd)
{
	struct helper_nic_measure	body;
	uint32_t			status, why;

	if (readn(ctl_fd, &body, sizeof(body)) != 0) {
		warnx("monitor: failed to read NIC_MEASURE body");
		return (-1);	/* stream dead */
	}
	body.addr[sizeof(body.addr) - 1] = '\0';
	if (!gpu_addr_ok(body.addr) || !privsep_uplink)
		status = HELPER_NICM_NONE;
	else if (body.act == HELPER_NICM_START) {
		/*
		 * Only a card not measured; a trunk on another runs on.
		 * mon_nicm_start says its start or its refusal.
		 */
		why = monitor_card_why(body.addr);
		if ((status = mon_nicm_start_gate(why)) == HELPER_NICM_OK)
			return (send_status(ctl_fd, mon_nicm_start(
			    &monitor_nicm, &devs, body.addr)));
		warnx("nicm: %s: measure refused: %s", body.addr,
		    gpu_net_words(why) != NULL ? gpu_net_words(why) : "?");
		return (send_status(ctl_fd, status));
	} else if (body.act == HELPER_NICM_APPROVE) {
		status = mon_nicm_approve(&monitor_nicm, &devs, body.addr,
		    body.vendor, body.device, (uint64_t)time(NULL));
		if (status == HELPER_NICM_OK) {
			monitor_trunk_kill("ends: a NIC approved in F9, the "
			    "next trunk takes it");
			monitor_nic_waits_end();
		}
	} else
		status = HELPER_NICM_NONE;
	if (status != HELPER_NICM_OK)
		warnx("nicm: %s: %s", body.addr, mon_nicm_answer(status));
	return (send_status(ctl_fd, status));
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
	mon_scrub_end(&devs, g, why, check, alert);
	warnx("gpu: %s: %s back: the hold next%s", ms->name,
	    devs.fn[devs.g[g].fi].addr,
	    why != GPU_HELD_NONE ? ", then held for the boot" : "");
	ms->gpu = 0;
	ms->gpu_destroy = ms->gpu_sig = 0;
	ms->gpu_term_at = ms->gpu_kill_at = 0;
}

/*
 * A session's child reaped, status its wait status (-1: none, a kill
 * that found it gone): its end said, its GPU given back, the session
 * ended -- clean only on an exit of 0; a forced destroy is an
 * interrupted update, so the template stays dirty.
 */
static void
monitor_session_reaped(struct monitor_session *ms, int status)
{
	if (status != -1)
		monitor_session_ended(ms, status);
	monitor_vm_gpu_end(ms, status);
	monitor_session_end(ms,
	    status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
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
 * 1: cfg, a disposable that asks for graphics, would start on path with
 * no GPU.  It is not started then: never on the CPU.
 */
static int
monitor_disp_gpuless(const struct session_config *cfg, const char *path)
{
	return (cfg->sclass == SESSION_CLASS_DISPOSABLE &&
	    cfg->gpu_use == SESSION_GPU_GRAPHICS && (path == NULL ||
	    path[0] == '\0' || strcmp(path, "none") == 0));
}

/*
 * A VM's GPU device: the tree asked for its path and the path its VMM is
 * given (-G), into cfg.  A held GPU goes only to a VM whose session_gpu
 * asks for it (graphics or compute), never to the next VM to start, nor
 * to a disposable: its graphics are a shared path's or none.  Its
 * image has native-context Mesa when the tree's signed index says so
 * and the monitor holds the overlay to it (session_nctx_open): only a VM
 * on the tree's guest-std, never one on a kernel of its own; else, with
 * a line in F3, the tree picks Venus or none.  The overlay goes with the
 * VM only on native context, and is closed on any other path.  A VM
 * with a whole GPU (vfio_group) takes the GSP firmware instead
 * (session_gpufw_open), never the overlay.  A path not given: its line
 * into line, and its alert (gpu_vmm_path), said and raised once the VM
 * has started; else 0.  The gfx VM's pick, while a slot of it is free:
 * its slot into *gfxvm, and the next path down into *fallback, for an ADD
 * that fails; else *gfxvm 0.  The whole GPU first (monitor_vm_whole):
 * given, its index into *given, else -1.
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
	if (cfg->gpu_use != SESSION_GPU_NONE &&
	    cfg->sclass != SESSION_CLASS_DISPOSABLE)
		monitor_vm_whole(cfg, &pick, given);
	if (cfg->kernel_path == NULL) {
		if (session_launcher_tree(root, sizeof(root), NULL, line,
		    len) != 0)
			(void)snprintf(why, sizeof(why), "%s: %s",
			    cfg->vfio_group[0] > 0 ? "gpu: no firmware" :
			    "mesa: no native context", line);
		else if (cfg->vfio_group[0] > 0)
			(void)session_gpufw_open(root, cfg, *given >= 0 ?
			    gpu_fw_family(device_box(), (size_t)*given) : NULL,
			    why, sizeof(why));
		else
			vm.nctx = session_nctx_open(root, cfg, why,
			    sizeof(why));
	}
	if (why[0] != '\0')
		warnx("session %s: %s", cfg->name, why);
	if (*given < 0)
		gpu_tree(device_box(), &vm, NULL, &pick);
	/*
	 * The shared paths only with the gate and no trip: the gate read
	 * again at each VM start on a shared path while it holds.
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
		gpu_tree(device_box(), &vm, NULL, &pick);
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
	/*
	 * A VM whose session_gpu asks for none takes a shared path when one
	 * is given, and draws with the CPU when none is: that is its line,
	 * said, and no alert (a disposable's would cover the screen at each
	 * of its starts).  A disposable that asks for graphics is refused
	 * without one (monitor_disp_gpuless).
	 */
	if (cfg->gpu_use == SESSION_GPU_NONE)
		code = 0;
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
	const struct dev_box	*box = device_box();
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
 * A client of the gfx VM, in slot, the one free at its pick: its port's
 * pair (mon_gfxvm_port), its end pipe and its frame channel's pair (end 0
 * the compositor's, taking descriptors; end 1 the gfx VM's VMM's, taking
 * none); ADD with the port's end 0 and the frame channel's end 1 on -W;
 * then the client's VMM, -G venus, the port's end 1 as -R and the pipe's
 * write end as -E.  The monitor keeps the pipe's read end, and the
 * compositor's end only until the CREATE answer carries it.  A frame
 * channel that cannot be made: frames copied, a line.  A port, pipe or
 * ADD that fails: the next path down (fallback), as for a VM not a
 * client, with ALERT_GPU_NOT_GIVEN; for a disposable that asks for
 * graphics, none is no start (monitor_disp_gpuless).  The VMM's pid, or
 * -1.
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
	else if (mon_gfx_mem(cfg->vm_ram, &max) != 0 ||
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
		*alert = ALERT_GPU_NOT_GIVEN;
		if (monitor_disp_gpuless(cfg, fallback)) {
			warnx("session %s: a disposable that asks for "
			    "graphics is not started without", ms->name);
			return (-1);
		}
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
 * The quiesce and hot-plug sockets of VM name: the monitor's ends into
 * *qz and *hot, the VMM's into cfg (-Q -H); the hot-plug slot, let go
 * through PID 1, with the quiesce alone.
 */
static void
qz_pair_make(const char *name, int *qz, int *hot, struct session_config *cfg)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("monitor: session %s: no quiesce socket", name);
		return;
	}
	*qz = sv[0];
	cfg->qz_fd = sv[1];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("monitor: session %s: no hot-plug slot", name);
		return;
	}
	*hot = sv[0];
	cfg->hot_fd = sv[1];
}

/*
 * A session VM's quiesce: its disk the encrypted image the monitor
 * mapped, not ttvm, the net VM or the gfx VM.  A SOCK_SEQPACKET pair:
 * the VMM's end -Q, cfg's until the launch; the monitor's on ms,
 * libtt's to use.  None made, no quiesce: its points are
 * crash-consistent.  With it, its hot-plug slot's pair (-H) the same
 * way, F6's to give to.
 */
static void
monitor_qz_pair(struct monitor_session *ms, struct session_config *cfg)
{
	if (cfg->kind != SESSION_KIND_VM || !ms->have_dc || cfg->disk_fd <= 0 ||
	    session_disk_ro(cfg) || cfg->gfxvm || cfg->backup ||
	    cfg->net == SESSION_NET_TRUNK)
		return;
	qz_pair_make(ms->name, &ms->qz_fd, &ms->hot_fd, cfg);
}

/*
 * A session whose disk libtt takes points of (monitor_points_disk) waits
 * at its start for the hour's point: a container with its home mounted, a
 * VM before its VMM.  A SOCK_STREAM pair: the session's end point_gate,
 * cfg's until the launch; the monitor's on ms, libtt's from
 * monitor_tt_home, which says go.  None made, it does not wait.
 */
static void
monitor_gate_pair(struct monitor_session *ms, struct session_config *cfg)
{
	int	sv[2];

	if (monitor_tt == NULL || !monitor_points_disk(ms))
		return;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("monitor: session %s: starts before its point", ms->name);
		return;
	}
	ms->point_gate = sv[0];
	cfg->point_gate = sv[1];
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
	if (cfg.sclass == SESSION_CLASS_DISPOSABLE &&
	    (cfg.session_uid = monitor_disp_uid()) == 0) {
		send_error(ctl_fd, "no disposable uid free");
		goto out_free;
	}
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
	 * Rescue's swmtool open maps with this monitor's tag, so the reap as
	 * rescue ends takes its mappings and no other monitor's: the tag in
	 * its environment (dmcrypt_tag), after the check, as the monitor's.
	 */
	if (cfg.name != NULL && monitor_is_rescue(cfg.name)) {
		static char	tagenv[sizeof("SWM_DM_TAG=") + DMCRYPT_TAG_LEN];
		const char	*tag;

		if ((tag = dmcrypt_tag()) == NULL ||
		    cfg.nenvp >= SESSION_ENV_MAX) {
			send_error(ctl_fd,
			    "rescue: no room for its mappings' tag");
			goto out_free;
		}
		(void)snprintf(tagenv, sizeof(tagenv), "SWM_DM_TAG=%s", tag);
		cfg.envp[cfg.nenvp++] = tagenv;
	}

	/*
	 * Reject duplicate session names: a slot holds its name as long as
	 * it is held (monitor_slot_held), its cgroup's name with it.
	 */
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if (monitor_slot_held(&msessions[i]) && cfg.name != NULL &&
		    strcmp(msessions[i].name, cfg.name) == 0) {
			send_error(ctl_fd, msessions[i].active ?
			    "duplicate session name" :
			    "session name still held by its ending session");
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
		if (session_uid_ok(cfg.session_uid, cfg.name, cfg.kind, taken,
		    ntaken, errbuf, sizeof(errbuf)) != 0) {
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
	 * A VM's NIC: a nat VM's tap and its routing/NAT, built below
	 * (session_net_open), by the monitor, in the host netns while still
	 * privileged; or a switch VM's port pair.  The tap or the port's
	 * client end is inherited by the launch and handed to the VMM; the
	 * VMM keeps its own empty netns.  Its path is decided first: a
	 * disposable's kernel follows it (session_flavor).
	 */
	cfg.net_tag = monitor_slot_tag(ms);
	/*
	 * SESSION_NET_NAT means the port.  With a trunk that can run and an
	 * uplink for it, a nat VM or container takes the switch and the net
	 * VM routes it; without (no net VM, as in a rescue world, or no
	 * uplink), a VM the dom0's tap and NAT below, as before, or none; a
	 * container the same NAT on a veth on BYOL, else none, never the
	 * dom0's tap (net_trunk_nat_path).  The reach goes with it.
	 */
	if (cfg.net == SESSION_NET_NAT) {
		ct = cfg.kind == SESSION_KIND_CONTAINER;
		cfg.net = net_trunk_nat_path(ct, monitor_trunk_can_run(),
		    monitor_nics_ok(), monitor_nat_nic, privsep_byol,
		    cfg.run_uid);
		ms->nic_waits = cfg.net == SESSION_NET_NONE &&
		    net_trunk_nic_waits(ct, monitor_trunk_can_run(),
		    monitor_nat_nic, privsep_byol, cfg.run_uid);
		if (cfg.net == SESSION_NET_SWITCH)
			warnx("session %s: %s, on the switch: the net VM "
			    "routes it", cfg.name != NULL ? cfg.name : "-",
			    session_reach_name(cfg.reach));
		else if (cfg.net == SESSION_NET_NONE)
			warnx("session %s: %s, %s", cfg.name != NULL ?
			    cfg.name : "-", session_reach_name(cfg.reach),
			    !ct ? "but the dom0 takes no lease; no NIC" :
			    cfg.run_uid == 0 ? "as uid 0: no network" :
			    "but no net VM routes it: no network");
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
	/* A disposable that asks for graphics: no shared path, no start. */
	if (monitor_disp_gpuless(&cfg, cfg.vm_gpu)) {
		warnx("session %s: %s; a disposable that asks for graphics "
		    "is not started without", cfg.name, gpuline[0] != '\0' ?
		    gpuline : "no GPU path");
		send_error(ctl_fd, "a disposable's graphics: no GPU path");
		goto out_files;
	}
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
	 * A nat client asks its gateway when dom0's lease (monitor_lease_apply)
	 * or, on byol, the host's resolver (monitor_resolv_read) sends 53 on.
	 */
	cfg.net_gw_dns = monitor_dhcp_on || privsep_byol;
	cfg.net_peer = privsep_byol_peers;
	if (session_net_open(&cfg, errbuf, sizeof(errbuf)) != 0) {
		send_error(ctl_fd, errbuf);
		goto out_share;
	}
	/* Its veth is the slot's from here: every end deletes it. */
	ms->veth = cfg.kind == SESSION_KIND_CONTAINER &&
	    cfg.net == SESSION_NET_NAT ? cfg.session_uid : 0;
	/*
	 * On byol a nat client asks its gateway, which has nothing to send on
	 * to when the host's resolver is a loopback stub alone, or none
	 * (monitor_resolv_read): said, as the client has no DNS.
	 */
	if (privsep_byol && cfg.net == SESSION_NET_NAT &&
	    monitor_resolv.dns == 0)
		warnx("session %s: no DNS: the host has no resolver a nat "
		    "client can use (a loopback stub alone, or none)",
		    cfg.name != NULL ? cfg.name : "-");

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
	 * ms->lock_fd); a dirty mark on the image outlives a crash.  A
	 * template is a vm (session_config_validate): no veth is set here.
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
	 * has its name and kind from here, which vmm-gfx's cgroup is under
	 * and its points' gate asks for (monitor_points_disk).
	 */
	(void)strlcpy(ms->name, name_copy, sizeof(ms->name));
	ms->kind = cfg.kind;
	monitor_qz_pair(ms, &cfg);
	monitor_gate_pair(ms, &cfg);
	monitor_gfx_gpu(&cfg, &gfxgpu, gfxnode, sizeof(gfxnode));
	if (gfxvm_slot != 0)
		child_pid = monitor_gfxvm_client(ms, &cfg, gfxvm_slot,
		    gfxvm_down, &gfxgpu, &gfxcode);
	else
		child_pid = mon_gfx_launch(&ms->gfx, &cfg,
		    (int)(ms - msessions), &gfxgpu, monitor_launch, &gfxcode);
	/* The VMM has its quiesce end, or nobody does. */
	if (cfg.qz_fd > 0) {
		(void)close(cfg.qz_fd);
		cfg.qz_fd = 0;
	}
	if (cfg.hot_fd > 0) {
		(void)close(cfg.hot_fd);
		cfg.hot_fd = 0;
	}
	/* The session has its gate's end, or nobody does. */
	if (cfg.point_gate > 0) {
		(void)close(cfg.point_gate);
		cfg.point_gate = 0;
	}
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
		ms->port.fd = cfg.net_port;
		ms->tap = cfg.kind == SESSION_KIND_CONTAINER;
		ms->port.reach = cfg.reach;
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
		ms->lock_fd = lock_fd;
		monitor_session_end(ms, 0);
		free((void *)cfg.argv);
		free(strtab);
		return (0);
	}

	/* Record session in monitor table; its name is in from the launch. */
	ms->child_pid = child_pid;
	ms->uid = cfg.session_uid;
	ms->share_gid = cfg.share ? cfg.share_gid : 0;
	ms->nat = cfg.net == SESSION_NET_NAT;
	ms->lock_fd = lock_fd;		/* -1 unless a template */
	ms->active = 1;
	if (monitor_points_disk(ms))
		monitor_tt_home(ms);
	monitor_tt_root(ms);

	/* The answer: the bus's end, a VM's frame channel's; neither kept. */
	if (monitor_create_answer(ctl_fd, child_pid, &cfg) != 0) {
		(void)session_kill(child_pid, 0, 5000, &st);
		monitor_vm_gpu_end(ms, st);
		/* Killed mid-update: the template stays dirty. */
		monitor_session_end(ms, 0);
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
		(void)send_status(ctl_fd, 0);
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
	/*
	 * session_kill reaps the child itself, so reap_sessions never sees
	 * it: the end is here, or the flock leaks for the monitor's life and
	 * the image can never be updated again.
	 */
	(void)session_kill(ms->child_pid, timeout, timeout, &st);
	monitor_session_reaped(ms, st);

answer:
	(void)send_status(ctl_fd, 0);
	return (0);
}

/*
 * SCREEN_VERIFY: the compositor holds no unlock secret, so it ships the
 * typed lock-screen password here and the monitor -- which owns the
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
 * TM_SET and F9's GPU_APPROVE share it): inside the window a deny opened,
 * a deny without bcrypt, *throttled set; a clock that cannot be read fails
 * closed the same way.  *noverif: no handoff, nothing to verify.  1 a match.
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
		tt_unlock(monitor_tt, body.pass);
	if (match && monitor_wifi_slept) {
		memset(&monitor_wifi_given, 0, sizeof(monitor_wifi_given));
		monitor_wifi_slept = 0;
	}
	explicit_bzero(&body, sizeof(body));	/* held the password */

	/* The auth outcome only, as sshd logs one: never the attempt. */
	warnx("monitor: screen unlock %s%s", match ? "granted" : "denied",
	    throttled ? " (throttled)" :
	    noverif ? " (no screen verifier)" : "");

	(void)send_status(ctl_fd, match ? 0 : 1);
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
 * signal.  The deadline is past the compositor's own end (byol's power
 * off: runit's SIGTERM, bin/swm-wl/main.c the_end): its sessions 19 s at
 * most, then its teardown.  Reached first, the sessions would be killed
 * here (kill_all_sessions), the crash path, before they had stopped.
 */
#define MONITOR_QUIT_DEADLINE_MS	30000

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
	char			pname[HELPER_DEV_NAME], pwho[SESSION_NAME_MAX];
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
		if (strcmp(sys_uevent_field(buf, (size_t)n, "SUBSYSTEM"),
		    "power_supply") == 0)
			monitor_sense_uevent();
		/* A disk come or gone: the backup place's (privsep.c). */
		tt_uevent(monitor_tt, buf, (size_t)n);
		/* A hot-plug disk pulled while a session had it. */
		if (mon_disk_uevent(&monitor_disk, buf, (size_t)n, pname,
		    pwho)) {
			mon_async_raise(&monitor_alerts, ALERT_HOTPLUG_PULLED,
			    ALERT_OBJ_NONE, pwho, (uint64_t)monitor_now_ms());
			/* A container's: its disk VM and mount gone too. */
			monitor_diskvm_pulled(pwho);
		}
		/* A started boot: a USB device's add holds it open. */
		if (monitor_boot_until != 0 &&
		    monitor_boot_until != MONITOR_BOOT_WAIT &&
		    strncmp(buf, "add@", 4) == 0 &&
		    strcmp(sys_uevent_field(buf, (size_t)n, "SUBSYSTEM"),
		    "usb") == 0 &&
		    strcmp(sys_uevent_field(buf, (size_t)n, "DEVTYPE"),
		    "usb_device") == 0)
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
 * plugged in again is a new one).  An engine looks for a server for as
 * long as it runs; one that ends (its NIC gone, the protocol broken), or
 * a start that fails on a NIC, waits MONITOR_DHCP_RETRY_MS, doubled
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
 * after a resume or a cable plugged back, has the engine ask again.  An
 * engine with no lease moves (net_dhcp_moved): at once to a NIC with
 * carrier when its own has none (a cable moved, a NIC plugged in late),
 * and to the next NIC with carrier after NET_DHCP_ROTATE with no sign
 * of a server (a port that came back while another had none); not while
 * the cold-plug window is open; one that holds an address stays.
 */
#define MONITOR_DHCP_RETRY_MS		5000
#define MONITOR_DHCP_BACKOFF_MS		60000
#define MONITOR_DHCP_COLDPLUG_MS	15000
#define MONITOR_DHCP_LINK_MS		1000

static void	monitor_dns_drop(void);

/* Wait longer each time, up to MONITOR_DHCP_BACKOFF_MS. */
static void
monitor_dhcp_backoff(void)
{
	monitor_dhcp_next_ms = monitor_now_ms() +
	    (long long)session_backoff(&monitor_dhcp_fails,
	    MONITOR_DHCP_RETRY_MS, MONITOR_DHCP_BACKOFF_MS);
}

/*
 * The cold-plug window is open: with allow_hotplug off, which NICs are
 * the boot's (monitor_dhcp_maxidx) is not known yet, so no NIC is taken
 * again -- nor brought up -- until it is.
 */
static int
monitor_dhcp_cold(void)
{
	return (!privsep_allow_hotplug && monitor_dhcp_maxidx == 0);
}

static void
monitor_dhcp_tick(void)
{
	long long	now = monitor_now_ms();
	char		name[IFNAMSIZ], was[IFNAMSIZ];

	if (!monitor_dhcp_on)
		return;
	if (monitor_dhcp_cold() &&
	    now >= monitor_dhcp_start_ms + MONITOR_DHCP_COLDPLUG_MS)
		monitor_dhcp_maxidx = net_dhcp_ifindex_max();
	/* The NIC's name stays after the engine stops: the baseline holds. */
	if (monitor_dhcp.ifname[0] != '\0' && now >= monitor_dhcp_link_ms) {
		monitor_dhcp_link_ms = now + MONITOR_DHCP_LINK_MS;
		if (net_dhcp_link(&monitor_dhcp,
		    net_dhcp_ups(monitor_dhcp.ifname)) == -1)
			warnx("monitor: dhcp: %s: link edge not sent to the "
			    "engine", monitor_dhcp.ifname);
		/*
		 * No lease here, another NIC with carrier: that one.  Said
		 * when it is done, as it is: a start that fails leaves the
		 * next to the pick by carrier (net_dhcp_start with no name).
		 */
		if (monitor_dhcp.fd >= 0 && net_dhcp_moved(&monitor_dhcp,
		    monitor_dhcp_cold() ? -1 : monitor_dhcp_maxidx, name,
		    sizeof(name))) {
			(void)strlcpy(was, monitor_dhcp.ifname, sizeof(was));
			net_dhcp_stop(&monitor_dhcp);
			monitor_dns_drop();
			if (net_dhcp_start(&monitor_dhcp, name,
			    monitor_dhcp_maxidx) == 0)
				warnx("monitor: dhcp: %s: no lease; moved to %s",
				    was, name);
			else {
				warnx("monitor: dhcp: %s: no lease; %s not "
				    "started; next, a pick by carrier", was,
				    name);
				monitor_dhcp_backoff();
			}
		}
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
	/*
	 * No NIC to take (-2) is said once: the dom0 kernel has no NIC
	 * driver, PCI or USB (kernel/host.fragment); a PCI NIC is the net
	 * VM's.  The stick updates.  A failure on one backs off.
	 */
	switch (net_dhcp_start(&monitor_dhcp, NULL, monitor_dhcp_maxidx)) {
	case -1:
		monitor_dhcp_backoff();
		break;
	case -2:
		if (!monitor_dhcp_nonic)
			warnx("monitor: dhcp: no NIC the dom0 drives: no "
			    "network here; update by stick");
		monitor_dhcp_nonic = 1;
		break;
	}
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

/*
 * The nat clients' resolver's line, dom0's lease's and byol's alike, into
 * line: who's resolver dns (host order), from from; or none, the first
 * server refused (0: none) and why (NULL: nothing more).
 */
static void
monitor_dns_line(char *line, size_t len, const char *who, uint32_t dns,
    const char *from, uint32_t refused, const char *why)
{
	struct in_addr	in;
	char		a[INET_ADDRSTRLEN];

	in.s_addr = htonl(dns != 0 ? dns : refused);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	if (dns != 0)
		(void)snprintf(line, len, "monitor: %s: nat clients' resolver "
		    "%s (%s)", who, a, from);
	else
		(void)snprintf(line, len, "monitor: %s: no nat clients' "
		    "resolver%s%s%s%s", who, refused != 0 ? ", refused " : "",
		    refused != 0 ? a : "", why != NULL ? ": " : "",
		    why != NULL ? why : "");
}

static int
monitor_lease_apply(const struct net_dhcp *nd, const struct net_dhcp_lease *l,
    const void *ports)
{
	uint32_t	dns, refused;
	char		line[160];

	if (net_nat_lease_hook(nd, l, ports) != 0)
		return (-1);
	dns = net_dns_pick(privsep_dns, l, &refused);
	if (net_nat_dns(ports, nd->ifname, dns) != 0)
		return (-1);
	monitor_dns_set = dns != 0;
	monitor_dns_line(line, sizeof(line), "dhcp", dns, privsep_dns != 0 ?
	    "net_dns" : "the lease", refused, NULL);
	warnx("%s", line);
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
 * A byol monitor's nat clients' resolver: the host's DHCP client holds
 * the lease, and its resolver is the first server of the host's
 * /etc/resolv.conf that net_dns_ok passes (net_dns_host_pick).
 * A client asks its gateway (dns0) and net_nat_dns sends 53 on, as
 * monitor_lease_apply does for a dom0 that holds its own lease -- out any
 * device: the host routes the resolver, and a wlan0 left for an eth0
 * with the same resolver rewrites no file.  The file is watched
 * (net_dns_hostw: /etc, and the directory its link names) and read
 * again NET_DNS_HOSTW_SETTLE_MS after its last change: a running client
 * follows a renewed lease, or another network's resolver, with no
 * restart.  None usable -- no file, no server that passes (a loopback
 * stub's among them) -- empties the rules, said once; a launch never
 * waits on it, and a client keeps its dns0, so the next usable one
 * serves it.
 */

/* The line, unless it was the last said. */
static void
monitor_resolv_say(const char *line)
{
	if (strcmp(line, monitor_resolv.said) == 0)
		return;
	(void)strlcpy(monitor_resolv.said, line, sizeof(monitor_resolv.said));
	warnx("%s", line);
}

/* net_dns_serve's apply: the rules out any device (NULL). */
static int
monitor_resolv_apply(uint32_t dns, void *arg)
{
	(void)arg;
	return (net_nat_dns(NET_TAP_PREFIX, NULL, dns));
}

/* Read the host's file again, write the rules on a change, say it. */
static void
monitor_resolv_read(void)
{
	char		why[96], line[sizeof(monitor_resolv.said)];
	uint32_t	dns, refused;

	monitor_resolv.due_ms = 0;
	net_dns_hostw_follow(&monitor_resolv.w);
	dns = net_dns_host_pick(0, 0, &refused, why, sizeof(why));
	if (net_dns_serve(dns, &monitor_resolv.dns, monitor_resolv_apply,
	    NULL) == -1) {
		(void)snprintf(line, sizeof(line), "monitor: byol: the nat "
		    "clients' resolver not written: %s; again in %d s",
		    strerror(errno), MONITOR_DHCP_RETRY_MS / 1000);
		monitor_resolv_say(line);
		monitor_resolv.due_ms = monitor_now_ms() +
		    MONITOR_DHCP_RETRY_MS;
		return;
	}
	monitor_dns_line(line, sizeof(line), "byol", dns, "the host's",
	    refused, why[0] != '\0' ? why : NULL);
	monitor_resolv_say(line);
}

/* The watch, and the first read: before any launch. */
static void
monitor_resolv_init(void)
{
	if (net_dns_hostw_open(&monitor_resolv.w) != 0)
		warn("monitor: byol: /etc/resolv.conf not watched; the nat "
		    "clients' resolver read once");
	monitor_resolv_read();
}

/* The watch's events: a read due once they settle. */
static void
monitor_resolv_event(void)
{
	if (net_dns_hostw_event(&monitor_resolv.w))
		monitor_resolv.due_ms = monitor_now_ms() +
		    NET_DNS_HOSTW_SETTLE_MS;
}

/* A read when due; the ms until one is, 1000 at most. */
static int
monitor_resolv_tick(void)
{
	long long	now = monitor_now_ms();

	if (monitor_resolv.due_ms == 0)
		return (1000);
	if (now >= monitor_resolv.due_ms) {
		monitor_resolv_read();
		return (1000);
	}
	return (monitor_resolv.due_ms - now < 1000 ?
	    (int)(monitor_resolv.due_ms - now) : 1000);
}

/*
 * byol: the host's IPv4 addresses, watched (rtnetlink), so each subnet it
 * is on stays a nat client's LAN as the host moves: a new network, a
 * renewed lease in another subnet, a link up or down.  On a change, once
 * the events settle, the clients' rules out any device again
 * (net_nat_lease reads the host's subnets): the new ones dropped, the
 * gone ones no longer accepted for a lan client.  The rules made by no
 * nat launch yet (ENOENT): nothing; the first launch reads them.
 */
#define MONITOR_ADDRS_SETTLE_MS	250	/* after the last event */
static struct {
	int		fd;		/* rtnetlink; -1: none */
	long long	due_ms;		/* a rebuild due; 0: none */
} monitor_addrs = { -1, 0 };

static void
monitor_addrs_init(void)
{
	struct sockaddr_nl	sa;

	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_IPV4_IFADDR;
	if ((monitor_addrs.fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK |
	    SOCK_CLOEXEC, NETLINK_ROUTE)) == -1 ||
	    bind(monitor_addrs.fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		warn("monitor: byol: the host's addresses not watched; the "
		    "nat clients' LAN read at each launch alone");
		if (monitor_addrs.fd != -1)
			(void)close(monitor_addrs.fd);
		monitor_addrs.fd = -1;
	}
}

/* The socket drained; a rebuild due once the events settle. */
static void
monitor_addrs_event(void)
{
	char	buf[8192];

	while (recv(monitor_addrs.fd, buf, sizeof(buf), 0) > 0 ||
	    errno == ENOBUFS)
		;
	monitor_addrs.due_ms = monitor_now_ms() + MONITOR_ADDRS_SETTLE_MS;
}

/* A rebuild when due; the ms until one is, 1000 at most. */
static int
monitor_addrs_tick(void)
{
	long long	now = monitor_now_ms();

	if (monitor_addrs.due_ms == 0)
		return (1000);
	if (now < monitor_addrs.due_ms)
		return (monitor_addrs.due_ms - now < 1000 ?
		    (int)(monitor_addrs.due_ms - now) : 1000);
	monitor_addrs.due_ms = 0;
	if (net_nat_lease(NET_TAP_PREFIX, NULL, 0, 0, 0, 0, NULL) != 0 &&
	    errno != ENOENT)
		warn("monitor: byol: the nat clients' LAN rules not rebuilt "
		    "for the host's new addresses");
	return (1000);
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
 * A VM's vmm-gfx, found as the trunk's VMM is, at each start of one.  ""
 * when none: a VM on a 3D path then gets no GPU, and an alert.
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
 * `unshare -p` -- is not the box's init.  Its clock is not namespaced,
 * and its GPU is the host's.
 */
#define MONITOR_PID_INIT_INO	0xEFFFFFFCU

int
privsep_box_init(void)
{
	struct stat	st;

	return (getpid() == 1 && stat("/proc/self/ns/pid", &st) == 0 &&
	    st.st_ino == MONITOR_PID_INIT_INO);
}

/*
 * swmdata, as PID 1 (monitor_swmdata_dir): mounted by now -- plain by
 * init, or crypt by monitor_disks_open -- or none, said (no later mount
 * comes).  dom0's clock at boot, before any record counts.  As the
 * box's init -- PID 1 of the first PID namespace: the floor read from
 * swmdata; a clock behind that
 * floor, or behind NET_TIME_FLOOR_MIN, stepped up to it -- so a dead
 * RTC starts within a STEP's year -- and then sampled.  Byol or a test's
 * init is not the box's clock: it judges and logs each record, applies
 * none, and holds no CAP_SYS_TIME from here, in its bounding, permitted,
 * effective or inheritable set.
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
	if (getpid() == 1 && (monitor_swmdata_dir = open(SESSION_SWMDATA_ROOT,
	    O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1)
		warn("%s: none", SESSION_SWMDATA_ROOT);
	else if (monitor_swmdata_dir != -1 &&
	    (fstat(monitor_swmdata_dir, &st) != 0 || stat("/", &root) != 0 ||
	    st.st_dev == root.st_dev)) {
		warnx("%s not mounted: none", SESSION_SWMDATA_ROOT);
		(void)close(monitor_swmdata_dir);
		monitor_swmdata_dir = -1;
	}
	monitor_time_init = privsep_box_init();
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
		warnx("time: %s: records judged and logged, none applied",
		    privsep_run());
		return;
	}
	if (monitor_swmdata_dir == -1)
		warnx("time: no floor");
	else if (net_time_floor_read(monitor_swmdata_dir, &floor, &why) != 0)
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
 * The floor, as the box's init with swmdata: net_time_floor_sec's,
 * hourly and when now; none after a backward STEP.
 */
static void
monitor_time_floor(int now)
{
	const char	*why;
	int64_t		sec;

	if (monitor_swmdata_dir == -1 || !monitor_time_init)
		return;
	if (!now && monitor_now_ms() - monitor_time_floor_ms <
	    MONITOR_TIME_FLOOR_MS)
		return;
	monitor_time_floor_ms = monitor_now_ms();
	if ((sec = net_time_floor_sec(&monitor_time, monitor_boot_ns())) == -1)
		return;
	if (net_time_floor_write(monitor_swmdata_dir, sec, &why) != 0)
		warnx("time: floor not written: %s", why);
}

/*
 * A TIME record the net VM sent (net_trunk_chan_rec took its shape):
 * judged by net_time's rules; taken, it goes to the kernel as PID 1, and
 * is said by byol or a test's init.  A refusal is said at most once a
 * second.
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
		warnx("time: offset of %lld ns taken as %lld, its budget; %s "
		    "applies none", (long long)d,
		    (long long)monitor_time.taken, privsep_run());
	else if (!monitor_time_init)
		warnx("time: %s of %lld ns taken; %s applies none",
		    what, (long long)d, privsep_run());
	else if (rc == -1)
		warn("time: %s of %lld ns", what, (long long)d);
	else if (r->tag == NET_TIME_STEP) {
		warnx("time: stepped by %lld ns", (long long)d);
		if (net_time_step_far(d))
			mon_async_raise(&monitor_alerts, ALERT_NET_TIME_STEP,
			    ALERT_OBJ_NONE, NULL, (uint64_t)monitor_now_ms());
	}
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
		case NET_TRUNK_REC_UPLINK:
			warnx("trunk: the uplink %s", monitor_trunk.lease ?
			    "holds a lease" : "has no lease");
			break;
		case NET_TRUNK_REC_FREE:
		case NET_TRUNK_REC_FREE_KILL:
			monitor_port_free(monitor_port_of(r.tag));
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
 * A container's tap goes to the trunk only from the container's netns:
 * its device's netns (TUNGETDEVNETNS) the launcher's, not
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
	if ((fd = ioctl(ms->port.fd, TUNGETDEVNETNS)) == -1)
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
 * judge the relay's deadlines; start one when a switch port is live, its
 * NICs are at rest (mon_scrub_settled) and the wait is over, and
 * hand the compositor its bus; then send every live port it was not
 * sent, on the control socket and, once READY, on the sync channel
 * (net_trunk.c).  A CREATE of a switch session never waits on it.  The
 * poll's wait: 1 s for SIGCHLD, sooner when a start comes due.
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
	uint64_t		rate[NET_SWITCH_PORTS];
	int			i, ctl, live = 0;
	int			startable;
	uint8_t			taps[NET_SWITCH_TAG_BYTES] = { 0 };

	monitor_chan_drain();
	now = (uint64_t)monitor_now_ms();
	if (net_trunk_overdue(&monitor_trunk, now))
		monitor_trunk_kill("had no reply through the compositor "
		    "within the relay's deadline");
	/* Each slot's switch port: its tag the slot + 1. */
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		ports[i] = msessions[i].active ? msessions[i].port.fd : -1;
		reach[i] = msessions[i].port.reach;
		if (ports[i] >= 0 && msessions[i].tap) {
			setbit(taps, i);
			if (isclr(monitor_trunk.sent, i) &&
			    !monitor_tap_ready(&msessions[i]))
				ports[i] = -1;	/* not in its netns yet */
		}
		if (ports[i] >= 0)
			live++;
	}
	/* ttvm's, while its VM runs. */
	ports[NET_TAG_BACKUP - 1] = monitor_backup.held ? -1 :
	    monitor_backup.fd;
	reach[NET_TAG_BACKUP - 1] = monitor_backup.reach;
	if (ports[NET_TAG_BACKUP - 1] >= 0)
		live++;
	/*
	 * dev.vm's, while its gate stands, judged again each tick: a held
	 * port freed, or a trunk come again, finds it open again.
	 */
	monitor_uplink_gate();
	ports[NET_TAG_UPLINK - 1] = monitor_uplink.held ? -1 :
	    monitor_uplink.fd;
	reach[NET_TAG_UPLINK - 1] = monitor_uplink.reach;
	if (ports[NET_TAG_UPLINK - 1] >= 0)
		live++;
	/*
	 * A measure's card is ready between its scratch VMs, its row
	 * allowed for them: a trunk started meanwhile would take it.  One
	 * that runs keeps running.
	 */
	startable = monitor_trunk_can_run() &&
	    mon_scrub_settled(&devs, GPU_ROLE_NET) &&
	    !mon_nicm_busy(&monitor_nicm);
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
			if (privsep_uplink)
				monitor_units_give(&cfg, GPU_ROLE_NET, "trunk",
				    NET_TRUNK_NAME, &monitor_trunk_units);
			cfg.net_devvm = monitor_devvm_link();
			if (cfg.vfio_group[0] > 0) {
				/* Their firmware, the NICs' alone (mon_netfw.h). */
				if (mon_netfw_open("/" KEYS_FIRMWARE_DIR
				    KEYS_FIRMWARE_NETVM, &cfg, errbuf,
				    sizeof(errbuf)) == 0 && errbuf[0] != '\0')
					warnx("trunk: no firmware: %s", errbuf);
			}
			/* An uplink's: the NICs', or dev.vm's link. */
			if (cfg.vfio_group[0] > 0 || cfg.net_devvm) {
				cfg.net_dns = privsep_dns;
				memcpy(cfg.net_ntp, privsep_ntp.a,
				    sizeof(cfg.net_ntp));
				cfg.net_ntp_n = privsep_ntp.n;
			}
			pid = monitor_launch(&cfg);
			if (pid < 0)
				monitor_units_end(&monitor_trunk_units,
				    "trunk", -1);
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
	for (i = 0; i < NET_SWITCH_PORTS; i++)
		rate[i] = NET_SWITCH_PORT_RATE;
	rate[NET_TAG_UPLINK - 1] = monitor_uplink_rate();
	if (net_trunk_ctl_owed(&monitor_trunk, ports, rate, taps, now) != 0)
		monitor_trunk_kill("stopped taking ports");
	if (net_trunk_chan_owed(&monitor_trunk, ports, reach) != 0)
		monitor_trunk_kill("could not be sent its ports on the sync "
		    "channel");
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
 * The gfx VM's start: the role's parent cgroup and its memory.max; each
 * slot's vmm-gfx in dom0, -G nctx -S on the display GPU's render node,
 * its socket and frame channel of the kind a VM's are -- end 0 the gfx
 * VM's VMM's, taking descriptors; end 1 vmm-gfx's, taking none --, and
 * its end pipe; then the VMM, -W the control socket's end that takes
 * descriptors, the monitor's end taking none, and the four slots as -Y.
 * The monitor keeps -W's other end and the end pipes' read ends.  Any
 * failure: what started killed, the wait.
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
	/* byol's box is GPU_BOX_SHARED: gpu_gfxvm_allowed starts none. */
	allowed = !monitor_quit && monitor_hang_gate_ok &&
	    !monitor_hang_trip.tripped && gpu_gfxvm_allowed(&devs);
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
 * The screen VM's start: its VMM from the monitor's own tree on the
 * signed screen image, its vmm-gfx first on the display GPU's render
 * node, with its frame and import channels (mon_gfx_launch); then its
 * three ends to the compositor on the sync channel.  Any failure: what
 * started killed, the wait.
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
	/*
	 * Not the box's init (byol, a test's init), there is no screen VM to
	 * start, and the compositor draws as it can: nothing to say
	 * (mon_screen_off: byol's box, nohold, on every verdict; a test's
	 * init's, GPU_BOX_NOT_PID1).
	 */
	off = mon_screen_off(device_box(), render, monitor_hang_gate_ok,
	    monitor_hang_book.why, monitor_hang_trip.tripped, why, sizeof(why));
	if (off != 0 && off != MON_SCREEN_OFF_DEV && !said && !monitor_quit) {
		said = 1;
		warnx("screen: not started: %s; the desktop draws with the "
		    "CPU", why);
		/* The trip raised its own band. */
		if (off != ALERT_GPU_HANGS_OFF)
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
	struct mon_slots	named;
	int			i;

	mon_screen_ended(&monitor_screen, &monitor_screen_in_scene, &named);
	memset(&monitor_screen_in_scene, 0, sizeof(monitor_screen_in_scene));
	for (i = 0; i < MONITOR_MAX_SESSIONS; i++)
		if (isset(named.b, i) && msessions[i].active) {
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
 * GPU hang blame's reader: /dev/kmsg for the monitor alone, read-only,
 * non-blocking, moved past the last record at the loop's start: records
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
	else if (gpu_hang_gate("/sys", "/proc", u.release,
	    privsep_byol ? NULL : GPU_KERNEL_RELEASE, &devs,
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
	/* So is the screen's: dom0 draws with pixman. */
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
		 * killed, the slot out until the next start.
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
 * The screen's hang: counted as a VM's, its line; a take ends the screen,
 * which restarts with its wait not reset (mon_screen.h).  One after its
 * vmm-gfx's reap: its line.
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
	if (!mon_hang_kernel(buf, len) || !dev_box_shares(&devs) ||
	    devs.disp < 0)
		return;
	d = &devs.fn[devs.disp];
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
 * hang of no one, then the joins whose window has ended.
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
 * The monitor's own descriptors in its poll set, pfd[0] to pfd[14]; then
 * each slot's VM end pipe, its output pipe and its vmm-gfx's.
 */
#define MONITOR_PFD_OWN	(13 + MONITOR_SENSE_KINDS)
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
#define MONITOR_PFD_NICM	(MONITOR_PFD_PLACE + 1)	/* a measure's VMM's */
#define MONITOR_PFD_DEVVM	(MONITOR_PFD_NICM + 1)	/* dev.vm's VMM's */
#define MONITOR_PFD_DISKVM	(MONITOR_PFD_DEVVM + 1)	/* each disk VM's */
#define MONITOR_PFD_N		(MONITOR_PFD_DISKVM + DISKVM_UIDS)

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

	if (pfd[8].fd >= 0 && pfd[8].revents != 0)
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
	k = MONITOR_PFD_NICM;
	if (pfd[k].fd >= 0 && pfd[k].revents != 0)
		(void)mon_log_read(&monitor_nicm_out, now, &pass,
		    monitor_out_line, NULL);
	k = MONITOR_PFD_DEVVM;
	if (pfd[k].fd >= 0 && pfd[k].revents != 0)
		(void)mon_log_read(&monitor_devvm_out, now, &pass,
		    monitor_out_line, NULL);
	for (i = 0; i < (int)DISKVM_UIDS; i++)
		if (pfd[MONITOR_PFD_DISKVM + i].fd >= 0 &&
		    pfd[MONITOR_PFD_DISKVM + i].revents != 0)
			(void)mon_log_read(&monitor_diskvms[i].out, now, &pass,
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

/* The compositor's requests, each to its handler. */
static const struct {
	uint32_t	op;
	int		(*handle)(int ctl_fd);
} monitor_ops[] = {
	{ HELPER_OP_CREATE, handle_create },
	{ HELPER_OP_DESTROY, handle_destroy },
	{ HELPER_OP_LOG_TAIL, handle_log_tail },
	{ HELPER_OP_NET_STATUS, handle_net_status },
	{ HELPER_OP_SENSOR_STATUS, handle_sensor_status },
	{ HELPER_OP_FW_STATUS, handle_fw_status },
	{ HELPER_OP_GPU_STATUS, handle_gpu_status },
	{ HELPER_OP_DISK_STATUS, handle_disk_status },
	{ HELPER_OP_GPU_TOP, handle_gpu_top },
	{ HELPER_OP_DEVICE, handle_device },
	{ HELPER_OP_SCREEN_SCENE, handle_screen_scene },
	{ HELPER_OP_GPU_APPROVE, handle_gpu_approve },
	{ HELPER_OP_TM_STATUS, handle_tm_status },
	{ HELPER_OP_SETTINGS, handle_settings },
	{ HELPER_OP_WIFI, handle_wifi },
	{ HELPER_OP_GPU_ROMS, handle_gpu_roms },
	{ HELPER_OP_GPU_REVOKE, handle_gpu_revoke },
	{ HELPER_OP_NIC_MEASURE, handle_nic_measure },
	{ HELPER_OP_TM_SET, handle_tm_set },
	{ HELPER_OP_TM_LIST, handle_tm_list },
	{ HELPER_OP_SLEEP, handle_sleep },
	{ HELPER_OP_END, handle_end },
	{ HELPER_OP_DISK_ADD, handle_disk_add },
	{ HELPER_OP_DISK_GIVE, handle_disk_give },
	{ HELPER_OP_DEVVM_UPLINK, handle_devvm_uplink },
	{ HELPER_OP_SCREEN_VERIFY, handle_screen_verify },
};

static int (*
monitor_op(uint32_t op))(int)
{
	size_t	i;

	for (i = 0; i < sizeof(monitor_ops) / sizeof(monitor_ops[0]); i++)
		if (monitor_ops[i].op == op)
			return (monitor_ops[i].handle);
	return (NULL);
}

static void
monitor_loop(int ctl_fd, pid_t compositor_pid, int seat_fd, int chan_fd,
    int async_fd)
{
	struct sigaction	sa;
	/* The monitor's own, then each slot's pipes (MONITOR_PFD_N). */
	struct pollfd		pfd[MONITOR_PFD_N];
	struct helper_cmd	cmd;
	long long		quit_deadline_ms, now_ms;
	int			nfds, quit_forwarded, seat_client;
	int			(*handle)(int);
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
	if (getpid() == 1 && monitor_swmdata_dir != -1) {
		(void)monitor_boot_log_open(MONITOR_BOOT_LOG_DIR, "/dev/kmsg");
		if (monitor_crash_seen(MONITOR_BOOT_LOG_DIR)) {
			warnx("monitor: the boot before ended in a swm-wl "
			    "crash");
			mon_async_raise(&monitor_alerts, ALERT_DOM0_CRASH,
			    ALERT_OBJ_NONE, NULL, (uint64_t)monitor_now_ms());
		}
	}
	if (privsep_byol)
		device_gpu_read("/sys", "/proc/iomem", "/proc/cmdline");
	monitor_gpu_dir = monitor_subdir_open(SESSION_GPU_DIR);
	/* The uplink's consent, the world's: one that does not open is none. */
	if ((i = monitor_keys_uplink(monitor_gpu_dir, &monitor_uplink_rec)) ==
	    -1)
		warnx("dev.vm: the uplink's consent does not open: none");
	monitor_uplink_consent = i == 0;
	/* The NICs measured here, before the gate says which has none. */
	monitor_nic_here();
	monitor_gpu_gate();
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
	 * battery at once -- relayed then only inside a window.  A failure
	 * loses hotplug and the event, not the monitor: the poll's timer
	 * stays.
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
	 * only as PID 1, the appliance -- byol's monitor must never take
	 * the host's NIC or its resolver file.  The resolver file is written
	 * empty before any session can bind it.  An appliance with no address
	 * gives a nat VM no NIC (monitor_nat_nic): no tap, no forwarding in
	 * the dom0, until stage 5 moves nat onto the switch; byol keeps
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
	 * The nat clients' rules before any lease: out nowhere until one,
	 * then the masquerade out its NIC alone and its subnet dropped,
	 * set before its address (net_nat_lease_hook).  No rules, no
	 * address.
	 */
	if (monitor_dhcp_on && (net_nat_ensure(NET_TAP_PREFIX, NULL, 0) != 0 ||
	    net_nat_lease(NET_TAP_PREFIX, "", 0, 0, 0, 0, NULL) != 0)) {
		warn("monitor: the nat clients' rules");
		monitor_dhcp_on = 0;
	}
	if (monitor_dhcp_on) {
		monitor_dhcp.apply = monitor_lease_apply;
		monitor_dhcp.apply_arg = NET_TAP_PREFIX;
	}
	monitor_nat_nic = privsep_byol || monitor_dhcp_on;
	/* byol: the host's DHCP client's resolver, for the nat clients. */
	if (privsep_byol) {
		monitor_resolv_init();
		monitor_addrs_init();
	}
	monitor_dhcp_start_ms = monitor_now_ms();
	monitor_dhcp_next_ms = monitor_dhcp_start_ms;

	/*
	 * The net VM's trunk: its VMM from the monitor's own tree.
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
	/*
	 * What a run before left runs no more, and what stays holds its
	 * slot: before any session, the slots as they start.
	 */
	(void)session_cgroups_left(monitor_cgroup_stays);
	mon_log_init(&monitor_trunk_out);
	/* The hand-off, on the box's held GPUs. */
	mon_scrub_init(&monitor_scrub, &monitor_scrub_ops, "/sys", "/dev");
	mon_disk_init(&monitor_disk);
	/* Its hot-plug disks' records, and the nodes of their crypts. */
	monitor_disk.hot_dir = monitor_subdir_open(SESSION_HOTPLUG_DIR);
	(void)strlcpy(monitor_disk.node_dir, MONITOR_IMAGE_NODE_DIR,
	    sizeof(monitor_disk.node_dir));
	mon_nicm_init(&monitor_nicm, &monitor_nicm_ops);
	mon_log_init(&monitor_nicm_out);
	mon_log_init(&monitor_place_out);
	mon_log_init(&monitor_devvm_out);
	for (i = 0; i < (int)DISKVM_UIDS; i++) {
		mon_log_init(&monitor_diskvms[i].out);
		monitor_diskvms[i].pid = -1;
	}
	/* Its mappings' tag, before a child that maps one is forked. */
	if (dmcrypt_tag() == NULL)
		warnx("monitor: no tag for its mappings");
	if ((monitor_tt = tt_new(&monitor_tt_host, privsep_points)) == NULL)
		warn("monitor: time travel off");
	monitor_tt_share();
	/*
	 * The clients' resolver and the net VM's time servers, from the
	 * config (net_dns_conf, net_ntp_conf): a bad one, no net trunk.
	 */
	if (privsep_dns_bad || privsep_ntp.bad) {
		warnx("monitor: %s: not one address the net VM may use; no "
		    "net trunk", privsep_dns_bad ? "net_dns" : "net_ntp");
		monitor_trunk_off = 1;
	}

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
		monitor_ends_again();
		tt_tick(monitor_tt);		/* a home's points, their copies */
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
		    mon_scrub_tick(&monitor_scrub, &devs, 0);
		if (hand_wait < trunk_wait)
			trunk_wait = hand_wait;
		/*
		 * A NIC's measurement: its next step, after the hand-off's;
		 * the trunk runs on beside its scratch VMs (net_nicm_config).
		 */
		if (!monitor_quit) {
			hand_wait = mon_nicm_tick(&monitor_nicm, &devs);
			if (hand_wait < trunk_wait)
				trunk_wait = hand_wait;
		}
		/* The gfx VM: its DELs, its end, its start (mon_gfxvm.h). */
		gfxvm_wait = monitor_gfxvm_tick();
		if (gfxvm_wait < trunk_wait)
			trunk_wait = gfxvm_wait;
		/* The screen VM: its start (mon_screen.h). */
		gfxvm_wait = monitor_screen_tick();
		if (gfxvm_wait < trunk_wait)
			trunk_wait = gfxvm_wait;
		/* byol's resolver: read once its file settles. */
		gfxvm_wait = monitor_resolv_tick();
		if (gfxvm_wait < trunk_wait)
			trunk_wait = gfxvm_wait;
		/* byol's addresses: the rules again once they settle. */
		gfxvm_wait = monitor_addrs_tick();
		if (gfxvm_wait < trunk_wait)
			trunk_wait = gfxvm_wait;
		monitor_time_floor(0);
		/* The sensors' and batteries' readers, their ends polled. */
		monitor_sense_tick();
		/*
		 * The boot is in: said either way; with allow_hotplug=0 USB
		 * authorization off, every USB device stamped, owed till
		 * it holds.
		 */
		if (monitor_boot_until != 0 &&
		    monitor_now_ms() >= monitor_boot_until) {
			monitor_boot_until = 0;
			warnx("monitor: the boot's devices are in; runtime "
			    "hotplug %s (allow_hotplug=%d)",
			    privsep_allow_hotplug ? "allowed" : "refused",
			    privsep_allow_hotplug ? 1 : 0);
			monitor_shut.owed = !privsep_allow_hotplug;
			if (!devs.nohold)
				device_devvm_hold("/sys", privsep_dev_vm);
		}
		monitor_shut_tick(&monitor_shut, &monitor_alerts, "/sys",
		    (uint64_t)monitor_now_ms());
		monitor_devvm_tick();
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
		/* The kernel log's new records, for the log on swmdata. */
		pfd[7].fd = monitor_kmsg_fd;	/* -1 => poll ignores it */
		pfd[7].events = POLLIN;
		pfd[7].revents = 0;
		/* The kernel log, for hang blame (monitor_hang_pass). */
		pfd[9].fd = monitor_hang_fd;	/* -1 => poll ignores it */
		pfd[9].events = POLLIN;
		pfd[9].revents = 0;
		/* The hand-off: its child's answer. */
		pfd[10].fd = mon_scrub_ch(&monitor_scrub);
		pfd[10].events = POLLIN;
		pfd[10].revents = 0;
		/* byol: the host's resolver file's watch, its addresses'. */
		pfd[11].fd = monitor_resolv.w.fd;	/* -1: poll ignores it */
		pfd[11].events = POLLIN;
		pfd[12].fd = monitor_addrs.fd;	/* -1: poll ignores it */
		pfd[12].events = POLLIN;
		pfd[11].revents = pfd[12].revents = 0;
		/* The readers: a pass, or an end. */
		for (i = 0; i < MONITOR_SENSE_KINDS; i++) {
			pfd[13 + i].fd = monitor_sense[i].fd;	/* -1: ignored */
			pfd[13 + i].events = POLLIN;
			pfd[13 + i].revents = 0;
		}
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
		pfd[8].fd = mon_log_wants(&monitor_trunk_out, lnow) ?
		    monitor_trunk_out.fd : -1;
		pfd[8].events = POLLIN;
		pfd[8].revents = 0;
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
		/* ttvm's VMM's stderr. */
		k = MONITOR_PFD_PLACE;
		pfd[k].fd = mon_log_wants(&monitor_place_out, lnow) ?
		    monitor_place_out.fd : -1;
		pfd[k].events = POLLIN;
		pfd[k].revents = 0;
		/* A NIC measure's scratch VM's VMM's stderr. */
		k = MONITOR_PFD_NICM;
		pfd[k].fd = mon_log_wants(&monitor_nicm_out, lnow) ?
		    monitor_nicm_out.fd : -1;
		pfd[k].events = POLLIN;
		pfd[k].revents = 0;
		/* dev.vm's VMM's stderr. */
		k = MONITOR_PFD_DEVVM;
		pfd[k].fd = mon_log_wants(&monitor_devvm_out, lnow) ?
		    monitor_devvm_out.fd : -1;
		pfd[k].events = POLLIN;
		pfd[k].revents = 0;
		/* Each disk VM's VMM's stderr. */
		for (i = 0; i < (int)DISKVM_UIDS; i++) {
			k = MONITOR_PFD_DISKVM + i;
			pfd[k].fd = mon_log_wants(&monitor_diskvms[i].out,
			    lnow) ? monitor_diskvms[i].out.fd : -1;
			pfd[k].events = POLLIN;
			pfd[k].revents = 0;
		}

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

		/* Hang records before the pass's session lines. */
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
		if (pfd[7].fd >= 0 && (pfd[7].revents & (POLLIN | POLLERR)))
			monitor_boot_log_more(0);

		/*
		 * The trunk's control end hung up while an ADD waited: the
		 * VMM closed it and lives on, and would take no port again.
		 * Kill it; the reap starts the next.
		 */
		if (pfd[5].fd >= 0 && (pfd[5].revents & (POLLHUP | POLLERR)))
			monitor_trunk_kill("hung up its control end");

		/* A reader sent a pass, or ended. */
		for (i = 0; i < MONITOR_SENSE_KINDS; i++)
			if (pfd[13 + i].fd >= 0 && pfd[13 + i].revents != 0)
				monitor_sense_read(i);

		/* The hand-off's child answered. */
		if (pfd[10].fd >= 0 && pfd[10].revents != 0)
			(void)mon_scrub_step(&monitor_scrub, 1);

		/* The host's resolver file changed (byol). */
		if (pfd[11].fd >= 0 && (pfd[11].revents & POLLIN))
			monitor_resolv_event();
		/* The host's addresses changed (byol). */
		if (pfd[12].fd >= 0 && (pfd[12].revents & POLLIN))
			monitor_addrs_event();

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
				monitor_sense_set_f8(0);	/* its F8 with it */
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

			if ((handle = monitor_op(cmd.op)) == NULL) {
				warnx("monitor: unknown op: %u", cmd.op);
				goto fatal;
			}
			if (handle(ctl_fd) != 0)
				goto fatal;
		} else if (pfd[0].revents & (POLLHUP | POLLERR)) {
			/* Compositor died — kill all sessions and exit. */
			child_gone = 1;
			monitor_sense_set_f8(0);	/* its F8 with it */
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
	if (monitor_resolv.w.fd >= 0)
		(void)close(monitor_resolv.w.fd);
	if (monitor_addrs.fd >= 0)
		(void)close(monitor_addrs.fd);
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
	if (monitor_swmdata_dir != -1)
		(void)close(monitor_swmdata_dir); /* else swmdata busy */
	monitor_swmdata_dir = -1;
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
	/* The share closed, and the ones killed: theirs, before the store goes. */
	tt_last_points(monitor_tt);
	while (monitor_ndisks > 0) {
		monitor_ndisks--;
		if (umount2(monitor_disk_mnt[monitor_ndisks], 0) != 0)
			warn("monitor: umount %s",
			    monitor_disk_mnt[monitor_ndisks]);
		if (monitor_ndisks == monitor_swm_at)
			(void)swmdata_close(&monitor_swmdata);
		else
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
	struct sysinfo	 si;
	int		 seat_fd;
	pid_t		 pid;
	int		 sv[2], nv[2], av[2];

	euid = geteuid();

	/* Not root — no privsep, no monitor. */
	if (euid != 0) {
		privsep_monitor_fd = -1;
		return (0);
	}

	/*
	 * Descriptors for MONITOR_MAX_SESSIONS sessions, each a VM's poll
	 * entries, port, locks and pipes in the monitor and its bus and
	 * frames in the compositor, which keeps the limit past its drop:
	 * MONITOR_NOFILE at least, as root may set it.  Short of it, said;
	 * the box runs fewer.
	 */
	{
		struct rlimit	rl;

		if (getrlimit(RLIMIT_NOFILE, &rl) == 0 &&
		    rl.rlim_cur < MONITOR_NOFILE) {
			if (rl.rlim_max < MONITOR_NOFILE)
				rl.rlim_max = MONITOR_NOFILE;
			rl.rlim_cur = rl.rlim_max;
			if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
				warn("privsep: RLIMIT_NOFILE %d",
				    MONITOR_NOFILE);
		}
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
	 * 6.16 is the floor.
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

	/*
	 * dom0's floor, before the compositor is forked, so it starts in
	 * dom0's cgroup: as the box's init alone, as byol's or a test's host
	 * keeps its own memory policy.
	 */
	if (privsep_box_init() && (sysinfo(&si) != 0 ||
	    session_dom0_floor(SESSION_CGROUP_V2_ROOT,
	    (uint64_t)si.totalram * si.mem_unit, getpid()) != 0))
		warn("privsep: dom0's floor");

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
		 * Read the world master from the stub's boot handoff HERE --
		 * in the root monitor, AFTER the fork, so the compositor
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
		 * bringup): byol under a shell is not the boot, and a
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
	 * which sets the screen's modes, so no program of its uid may
	 * trace it or take its descriptors (pidfd_getfd needs the right
	 * to trace).
	 */
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
		warn("privsep: PR_SET_DUMPABLE");
		(void)close(sv[0]);
		return (-1);
	}

	privsep_monitor_fd = sv[0];
	return (0);
}
