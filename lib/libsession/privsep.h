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

#ifndef _SESSION_PRIVSEP_H_
#define _SESSION_PRIVSEP_H_

#include <sys/types.h>		/* dev_t, ino_t */

#include <net/if.h>		/* IFNAMSIZ */
#include <stdint.h>

#include "lib/libsession/net_dhcp.h"	/* NET_DHCP_NTP_MAX */
#include "lib/libsession/helper.h"	/* struct helper_fw */
#include "lib/libsession/session.h"	/* struct session_pins */

/*
 * privsep — privilege separation for the compositor.
 *
 * OpenSSH/OpenNTPD single-binary model: the compositor starts as root,
 * forks early.  The parent keeps root and becomes the session monitor.
 * The child drops to real uid/gid and runs the compositor.
 *
 * If not started as root, privsep_init() is a no-op — the compositor
 * runs normally with session[none] only (no container support).
 *
 * RULE: if euid == 0, privileges are ALWAYS dropped, unconditionally,
 * even if zero container sessions are configured.
 */

/* Maximum sessions the monitor tracks concurrently. */
#define MONITOR_MAX_SESSIONS	256
/* The descriptors the monitor and the compositor may hold (privsep_init). */
#define MONITOR_NOFILE		16384

/*
 * Global monitor fd.  Set by privsep_init() in the child (compositor)
 * process.  -1 if not running in privsep mode (not started as root).
 * Used by driver_privsep to send CREATE/DESTROY requests.
 */
extern int	privsep_monitor_fd;

/*
 * The compositor's end of the sync channel (mon_sync.h), set with it by
 * privsep_init; -1 when not in privsep mode (privsep does not start
 * without it).
 * The monitor sends the net VM's port plan on it; the compositor relays
 * it (net_relay.h) and sends back what the agent answers.
 */
extern int	privsep_sync_fd;

/*
 * The compositor's end of the async channel (mon_async.h), set with it by
 * privsep_init; -1 when not in privsep mode (privsep does not start
 * without it).  The monitor sends the alerts on it; the compositor only
 * reads.
 */
extern int	privsep_async_fd;

/*
 * Compositor exit status that asks the root monitor to power the box
 * off (dom0 power button).  The compositor is unprivileged and never
 * calls reboot(2) itself; it exits with this status, the monitor reaps
 * it, tears the sessions and seat down, and calls reboot(RB_POWER_OFF)
 * as PID 1 alone: off it (byol, any build) the run ends and the host
 * stays up.
 * A value outside the 0/1/errx range so it can't be a normal exit.
 */
#define PRIVSEP_EXIT_POWEROFF	120

/*
 * Compositor exit status to reboot (F10's reboot): as PRIVSEP_EXIT_POWEROFF,
 * the sessions and seat torn down (the disks synced and unmounted) first,
 * then, as PID 1 alone, reboot(RB_AUTOBOOT), as on any other exit, but said
 * as asked for.  Off PID 1 the run ends.
 */
#define PRIVSEP_EXIT_REBOOT	123	/* clear of SESSION_EXIT_* */

/*
 * Compositor exit status for a config it refused to start on.  The
 * monitor as PID 1 powers off on it, as on PRIVSEP_EXIT_POWEROFF: a
 * reboot would boot the same config and refuse it again, unlocking the
 * disks each time.  Off PID 1 it is an exit like any other.  Clear of
 * SESSION_EXIT_*.
 */
#define PRIVSEP_EXIT_CONFIG	122

/*
 * rootfs="/" in the privsep monitor: session_allow_host_rootfs
 * (session.h), set by --rootfsislash-is-ok-with-me before privsep_init();
 * the monitor inherits it across the fork.  Dev and tests only: a
 * SWM_HOST_ROOTFS build, never the dom0's.
 */

/*
 * Runtime USB hotplug toggle (allow_hotplug in dom0.conf).  Default 0: the
 * appliance honors only input present at power-on and the monitor runs no
 * uevent relay, so a device inserted while running is never delivered (the
 * BadUSB defense).  The compositor sets this from the config BEFORE
 * privsep_init(); the monitor inherits it across the fork.  Fail closed.
 */
extern int	privsep_allow_hotplug;

/*
 * byol: swm-wl off PID 1.  A container no net VM routes gets the host's
 * NAT, as a VM (net_trunk_nat_path).  byol_peers, with byol alone: the
 * nat clients reach one another by their own addresses (net_nat_ensure's
 * peer); 0, the default, keeps them apart.  Set before privsep_init();
 * the monitor inherits them across the fork.  0 as PID 1: the box's
 * init, or a PID namespace's (a test's).
 */
extern int	privsep_byol;
extern int	privsep_byol_peers;
/*
 * What a run not the box's init is called in the logs: "byol", or "a
 * test's init" (PID 1 of a PID namespace; mon_screen says the same).
 */
const char	*privsep_run(void);
int		 privsep_box_init(void);

/*
 * A /dev/kmsg record's text when userspace wrote it, NULL for the
 * kernel's (privsep.c): the F3 panel's filter, and its unit test's.
 */
char	*kmsg_user_text(char *rec);

/*
 * The world's share (privsep.c), the monitor's at boot, and its unit
 * test's: its image in the store, mapped under the key of the world's
 * share blob there (monitor_keys_share) and mounted xfs, nosuid and
 * nodev, at SESSION_SHARE_ROOT, for share_dir to name.  0 mounted, 1 the
 * world has none, -1 failed (nothing left).  monitor_share_close
 * unmounts and unmaps it.
 */
int	monitor_share_open(void);
void	monitor_share_close(void);

/*
 * The swap (privsep.c), the monitor's at boot: the partition the
 * install named "swap" on swmdata's disk (swap_part_find), mapped plain
 * under a random key made for this boot alone and wiped at once, a
 * fresh header written, then swapon.  0 on, 1 the disk has no swap, -1
 * failed (nothing left).
 * monitor_swap_close turns it off and unmaps it.
 */
int	monitor_swap_open(void);
void	monitor_swap_close(void);

/*
 * The world's VM kernels (privsep.c), the monitor's at boot: its kernel
 * store (monitor_keys_kernels) mapped and mounted xfs read-only, nosuid,
 * nodev and noexec over the launcher's tree's build/, so the launcher
 * reads build/kernel from it.  0 mounted, 1 no world held (the tree's
 * own build/ stays), -1 failed (nothing left: no VM starts).
 * monitor_kernels_close unmounts and unmaps it.
 */
int	monitor_kernels_open(void);
void	monitor_kernels_close(void);

/*
 * dom0_net = dhcp in dom0.conf (default none): the root monitor takes a
 * wired address itself (net_dhcp; only in a build with SWM_DOM0_DHCP, and
 * only as PID 1).
 * Set before privsep_init(), like privsep_allow_hotplug.  Fail closed.
 */
extern int	privsep_dhcp;

/*
 * rescue in dom0.conf: the name of the one session a rescue world runs, ""
 * for none.  That session is root: every capability, no seccomp, the host's
 * network, the real /dev and /swmdata.  Any other session is refused beside
 * it.  Read only by PID 1, before privsep_init(), from the world's sealed
 * config: nothing the compositor sends can ask for it.  Fail closed.
 */
#define PRIVSEP_RESCUE_MAX	64	/* SESSION_NAME_MAX */
extern char	privsep_rescue[PRIVSEP_RESCUE_MAX];
/*
 * dev_vm = 1 in dom0.conf (default 0): at the boot window's close the
 * monitor holds each xHCI with no input behind it, its IOMMU group whole,
 * for dev.vm.  Set before privsep_init(), like privsep_allow_hotplug.  Fail
 * closed: unset or 0 is off.
 */
extern int	privsep_dev_vm;

/*
 * points in dom0.conf: whether the monitor keeps a home's points.  Set
 * before privsep_init(), like privsep_allow_hotplug; on unless an
 * explicit 0.
 */
extern int	privsep_points;

/* And each session's pin, the same way (session.h).  Fail closed. */
extern struct session_pins	privsep_pins;

/*
 * net_uplink = auto in the config: the world has a network, the net VM
 * taking the box's PCI NICs whole; 0, none: unset, or any other value, said.
 * Set before privsep_init() in both builds.  Fail closed.
 */
extern int		privsep_uplink;

/*
 * net_dns in the config: the clients' resolver the operator names,
 * host order, 0 for none -- the router then takes the lease's.
 * privsep_dns_bad when it was there but is not one address (too long, a
 * selector, not a dotted quad, or given twice): the monitor starts no
 * trunk and takes no lease.  Fail closed.
 */
extern uint32_t		privsep_dns;
extern int		privsep_dns_bad;

/*
 * net_ntp in the config: the net VM's time servers the operator
 * names, host order (net_ntp_conf), n 0 for none -- the net VM then
 * takes the lease's.  bad when it was there but is not a list
 * net_ntp_conf takes: the monitor starts no trunk.  Fail closed.
 */
struct privsep_ntp {
	uint32_t	a[NET_DHCP_NTP_MAX];
	int		n;
	int		bad;
};
extern struct privsep_ntp	privsep_ntp;

/*
 * Fork and set up privilege separation.
 *
 * If euid == 0:
 *   - Creates a socketpair for monitor ↔ compositor IPC
 *   - fork(): parent enters monitor loop (never returns)
 *   - Child drops to real uid/gid, sets privsep_monitor_fd
 *   - Returns 0
 *
 * If euid != 0:
 *   - privsep_monitor_fd stays -1
 *   - Returns 0 (not an error — just no privsep)
 *
 * Returns -1 on fatal error (fork failed, privdrop failed,
 * started as real root without sudo/setuid).
 */
int	privsep_init(void);

/*
 * Power the machine off: sync, then reboot(RB_POWER_OFF), reboot(2) being
 * Linux's one syscall for every machine-state change -- as PID 1 alone:
 * any other process is not the box's to switch off (a PID 1 in a pid
 * namespace of its own ends only that namespace).  Returns on failure or
 * off PID 1, said.  The monitor's exit path, and PID 1 before the fork on
 * a config it cannot run on.
 */
void	privsep_power_off(void);

/*
 * Ask the root monitor to verify a lock-screen password against its held
 * screen hash.  The compositor holds no unlock secret, so the check is a
 * monitor RPC.  Returns 0 iff the password matches, -1 otherwise (deny, no
 * monitor, or wire error).  The password is a secret: this wipes every
 * local buffer that held it before returning, on every path.  The caller
 * must wipe its own copy.
 */
int	privsep_screen_verify(const char *pass);
/*
 * The F3 panel's lines, LOG_TAIL (helper.h): boot, end, back, match; 0
 * or -1.
 */
struct helper_log_tail;
int	privsep_log_tail(uint32_t, uint64_t, uint32_t, const char *,
	    struct helper_log_tail *);
/* The F5 panel's network, NET_STATUS (helper.h); 0 or -1. */
struct helper_net_status;
int	privsep_net_status(struct helper_net_status *);
/* The F6 panel's sessions' images, DISK_STATUS (helper.h); 0 or -1. */
struct helper_disk_status;
int	privsep_disk_status(struct helper_disk_status *);
/*
 * The F2 panel's GPU, GPU_TOP (helper.h), checked: what a
 * HELPER_GPU_TOP_*; 0 or -1.
 */
struct helper_gpu_top;
int	privsep_gpu_top(struct helper_gpu_top *, uint32_t what);
/*
 * The F8 panel's sensors, SENSOR_STATUS (helper.h), f8 1 while F8 is open;
 * 0 or -1.
 */
struct helper_sensor_status;
int	privsep_sensor_status(struct helper_sensor_status *, uint32_t f8);

/*
 * The calls not waited on (driver_privsep.c): each the sync call's
 * request, sent, its reply taken in order as the monitor's end turns
 * readable, from the compositor's loop (privsep_async_take: 1 one taken,
 * 0 none queued, -1 the stream dead), checked as the sync call checks
 * it, done(rc, err, arg) called then: rc 0, the monitor's status (> 0:
 * its refusal, or GPU_APPROVE's, GPU_REVOKE's and NIC_MEASURE's answer),
 * or -1 with the record zeroed and why in err.  The record is written
 * then, never before, so it outlives the call (static).  done is called
 * once for each call, never inside the call: one not sent -- no monitor,
 * the stream dead, the queue full, a request refused here -- fails from
 * privsep_async_flush, which privsep_async_defer (the compositor's)
 * runs from an idle source.  privsep_async_pending: one of done's is
 * out, so a tick skips.  privsep_async_watch, the compositor's: 1 when a
 * reply is to come, 0 when none is.
 *
 * The stream dead (privsep_stream_dead): a reply lost or out of step, a
 * command half written.  Every call queued fails with -1, every call
 * after is refused, and privsep_async_dead (the compositor's) is called
 * once: it is never used again.
 *
 * CREATE (privsep_async_create): cfg's request; its answer into *c, the
 * session's pid and its bus's end and a VM's frame channel, each -1
 * when none; the session recorded for its DESTROY.  DESTROY
 * (privsep_async_destroy): told, its failure said; nothing waits.
 *
 * privsep_sync_refused, the compositor's once its loop runs: a sync call
 * then is refused (-1, "a call that waits, refused in the loop", said
 * once an op), with no exception; so a call that waits cannot come back
 * into the loop.  privsep_async_drain, a sync call's: out of the loop
 * alone.
 */
typedef void	(*privsep_done_fn)(int rc, const char *err, void *arg);
struct helper_disk_status;
struct helper_fw_status;
struct helper_log_tail;
struct helper_net_status;
struct helper_gpu_status;
struct helper_gpu_roms;
struct helper_gpu_rom;
struct helper_tm_status;
struct helper_tm_rows;
struct helper_wifi;
struct helper_settings;
void	privsep_async_gpu_top(struct helper_gpu_top *, uint32_t what,
	    privsep_done_fn, void *);
void	privsep_async_sensor_status(struct helper_sensor_status *,
	    uint32_t f8, privsep_done_fn, void *);
void	privsep_async_disk_status(struct helper_disk_status *,
	    privsep_done_fn, void *);
void	privsep_async_fw_status(struct helper_fw_status *, privsep_done_fn,
	    void *);
void	privsep_async_log_tail(uint32_t boot, uint64_t end, uint32_t back,
	    const char *match, struct helper_log_tail *, privsep_done_fn,
	    void *);
void	privsep_async_net_status(struct helper_net_status *, privsep_done_fn,
	    void *);
void	privsep_async_gpu_status(struct helper_gpu_status *, privsep_done_fn,
	    void *);
void	privsep_async_gpu_roms(struct helper_gpu_roms *, privsep_done_fn,
	    void *);
void	privsep_async_tm_status(const char *session, int share,
	    struct helper_tm_status *, privsep_done_fn, void *);
void	privsep_async_tm_set(const char *session, int share, uint32_t mode,
	    uint32_t count, const char *pass, privsep_done_fn, void *);
void	privsep_async_tm_point(const char *session, int share, uint32_t mode,
	    time_t hour, privsep_done_fn, void *);
void	privsep_async_tm_list(const char *session, int share, time_t hour,
	    const char *path, uint32_t off, struct helper_tm_rows *,
	    privsep_done_fn, void *);
void	privsep_async_tm_place(const char *session, int share, uint64_t dev,
	    const char *pass, privsep_done_fn, void *);
/*
 * DISK_ADD (helper.h): F6's disk name, of diskseq seq, added to swmdata
 * (kind HELPER_ADD_SPACE) or made a hot-plug disk (HELPER_ADD_HOT) under
 * the screen's password pass, wiped here once sent; its end in
 * DISK_STATUS.  DISK_GIVE: the disk given to session, or ejected (op).
 */
void	privsep_async_disk_add(const char *name, uint64_t seq, uint32_t kind,
	    const char *pass, privsep_done_fn, void *);
void	privsep_async_disk_give(const char *name, uint64_t seq,
	    const char *session, uint32_t op, privsep_done_fn, void *);
void	privsep_async_wifi(struct helper_wifi *, privsep_done_fn, void *);
void	privsep_async_settings(struct helper_settings *, privsep_done_fn,
	    void *);
void	privsep_async_sleep(char *why, privsep_done_fn, void *);
/*
 * END: the box is going down (F10's reboot or power off, the power key).
 * The monitor marks it before it answers, so each session that stops
 * after the answer gets its last point.
 */
void	privsep_async_end(privsep_done_fn, void *);
void	privsep_sleep_line(char *msg, size_t len, const char *err);
/* DEVICE of name, or with vm not NULL of that dev.vm device (name ""). */
void	privsep_async_device(const char *name, const struct bus_dev_usb *vm,
	    uint32_t mode, uint32_t id, privsep_done_fn, void *);
void	privsep_async_screen_scene(const char *const *names, size_t n,
	    privsep_done_fn, void *);
void	privsep_async_gpu_approve(const char *addr, uint16_t vendor,
	    uint16_t device, const char *pass, privsep_done_fn, void *);
void	privsep_async_gpu_revoke(const struct helper_gpu_rom *,
	    privsep_done_fn, void *);
/*
 * DEVVM_UPLINK (helper.h): b's mode, and LET_IN's n and dev or CONSENT's
 * dev; CONSENT's password pass, wiped here once sent.  The answer into
 * *b, its pass zeros.
 */
struct helper_devvm_uplink;
void	privsep_async_devvm_uplink(struct helper_devvm_uplink *b,
	    const char *pass, privsep_done_fn, void *);
void	privsep_async_nic_measure(uint32_t act, const char *addr,
	    uint16_t vendor, uint16_t device, privsep_done_fn, void *);
void	privsep_async_screen_verify(const char *pass, privsep_done_fn,
	    void *);
int	privsep_async_pending(privsep_done_fn);
int	privsep_async_take(void);
void	privsep_async_flush(void);
int	privsep_stream_dead(void);
/* Unit tests' alone: a dead stream forgotten (driver_privsep.c). */
void	privsep_async_test_revive(void);
void	privsep_async_drain(void);
extern void	(*privsep_async_watch)(int);
extern int	privsep_sync_refused;
extern void	(*privsep_async_defer)(void);
extern void	(*privsep_async_dead)(void);
struct session_config;
struct privsep_create_answer {
	pid_t	pid;			/* -1 none */
	int	bus_fd;			/* -1 none */
	int	frame_fd;		/* -1 none */
	char	name[SESSION_NAME_MAX];	/* the session's */
};
void	privsep_async_create(struct session_config *,
	    struct privsep_create_answer *, privsep_done_fn, void *);
void	privsep_async_destroy(const char *name, int timeout_ms);

/* The firmware's versions for F8 and F1, FW_STATUS (helper.h); 0 or -1. */
struct helper_fw_status;
int	privsep_fw_status(struct helper_fw_status *);
/* The GPUs for F9, GPU_STATUS (helper.h), checked; 0 or -1. */
struct helper_gpu_status;
int	privsep_gpu_status(struct helper_gpu_status *);
/*
 * F11's state of session's home, or share 1 of the world's share through
 * the session (so in every call below), TM_STATUS (helper.h), checked;
 * 0 or -1.
 */
struct helper_tm_status;
int	privsep_tm_status(const char *session, int share,
	    struct helper_tm_status *);
/*
 * TM_SET for session: its points on, off or deleted (HELPER_TM_*, count
 * DELETE's), pass the screen's password for an off or a delete.  0, or
 * -1 with the monitor's reason in err.
 */
int	privsep_tm_set(const char *session, int share, uint32_t mode,
	    uint32_t count, const char *pass, char *err, size_t errlen);
/*
 * TM_SET's PLACE: the USB disk dev made session's place under pass.  0
 * the job started, its end in TM_STATUS; or -1 with the reason in err.
 */
int	privsep_tm_place(const char *session, int share, uint64_t dev,
	    const char *pass, char *err, size_t errlen);
/*
 * TM_SET's OPEN, session's point of hour mounted at /points/<hour> in it,
 * or its CLOSE, that one unmounted.  0 the child started, its end in
 * TM_STATUS; or -1 with the reason in err.
 */
int	privsep_tm_point(const char *session, int share, uint32_t mode,
	    time_t hour, char *err, size_t errlen);
/*
 * TM_SET's LOOK: path's versions in every one of session's points.  0
 * the child started, its end in TM_STATUS; or -1 with the reason in err.
 */
int	privsep_tm_look(const char *session, int share, const char *path,
	    char *err, size_t errlen);
/*
 * TM_LIST: a page of path beneath session's point of hour, mounted, from
 * row off, into *rows, checked.  0, or -1 with the reason in err.
 */
struct helper_tm_rows;
int	privsep_tm_list(const char *session, int share, time_t hour,
	    const char *path, uint32_t off, struct helper_tm_rows *rows,
	    char *err, size_t errlen);
/*
 * SETTINGS: F12's, HELPER_SETTINGS_GET or _SET (*s sent).  0 with *s the
 * record's, or -1 with the monitor's reason in err.
 */
struct keys_settings;
int	privsep_settings(uint32_t mode, struct keys_settings *s, char *err,
	    size_t errlen);
/*
 * WIFI: F5's networks and the net VM's one choice (helper.h); 0 with *b
 * the answer, or -1 with the monitor's reason in err and *b wiped.
 */
struct helper_wifi;
int	privsep_wifi(struct helper_wifi *b, char *err, size_t errlen);
/*
 * SLEEP: the machine to sleep; returns on the wake.  0 with the monitor's
 * line of why it ended in msg ("woken by irq 123 (xhci_hcd) after 0 s"),
 * or -1 with its reason (or why it could not be asked) there.
 */
int	privsep_sleep(char *msg, size_t len);
/*
 * DEVICE, mode a HELPER_DEVICE_*: CHECK asks whether the stamp of the device
 * name names (an input node's sysname, or a USB port) is kept, taken in the
 * boot; SCAN opens F7's window and END ends it; ACCEPT takes the USB device
 * at port name if it is id (vendor << 16 | product; 0 for the other modes),
 * REMOVE puts it out; KEPT asks whether a USB port's stamp is kept, at
 * any time, taking nothing.  0 for done; -1 for no, no monitor, or a wire
 * error.
 */
int	privsep_device(const char *name, uint32_t mode, uint32_t id);

/*
 * SCREEN_SCENE: the n sessions, by name, whose sources the screen's last
 * SCENEs held.  0, or -1 for no monitor or no answer.
 */
int	privsep_screen_scene(const char *const *names, size_t n);
/*
 * F9's approval of the held GPU at addr, the card of vendor and device
 * F9 showed, under the screen's password pass (GPU_APPROVE): the
 * monitor's answer, HELPER_APPROVE_*, or -1 with no answer.
 */
int	privsep_gpu_approve(const char *addr, uint16_t vendor,
	    uint16_t device, const char *pass);
/*
 * F9's records (GPU_ROMS), checked (gpu_roms_check), into *r: 0, or -1
 * with *r zeroed.
 */
struct helper_gpu_roms;
struct helper_gpu_rom;
int	privsep_gpu_roms(struct helper_gpu_roms *r);
/*
 * F9's evict of the record rom names (GPU_REVOKE): the monitor's answer,
 * HELPER_REVOKE_*, or -1 with no answer.
 */
int	privsep_gpu_revoke(const struct helper_gpu_rom *rom);
/*
 * F5's measurement of the NIC at addr on this box, or its approval with
 * vendor:device as F5 showed them (NIC_MEASURE, act HELPER_NICM_START or
 * _APPROVE): the monitor's answer, HELPER_NICM_*, or -1 with no answer.
 */
int	privsep_nic_measure(uint32_t act, const char *addr, uint16_t vendor,
	    uint16_t device);

/*
 * The monitor's side of DEVICE (privsep.c), and its unit test's, under
 * sysroot (/sys): the stamp of the device name names taken and kept,
 * dropped, or checked; USB authorization off and every USB device
 * stamped; the USB device at port accepted or removed (mode) -- each 0
 * for done, 1 for no.  And a uevent's payload in a window: 1 to re-send
 * it to libudev-zero, 0 not, a stamped USB device's add authorized.
 * device_gpu_hold: the GPUs at boot under sysroot and iomem
 * (/proc/iomem), the display GPU released to its driver, the rest held
 * by pci-stub for VMs, the gate's fixed facts read first (cmdline,
 * /proc/cmdline); the functions held, or -1.
 */
int	device_stamp_keep(const char *sysroot, const char *name,
	    uint32_t mode);
int	device_shut(const char *sysroot, int again);
/*
 * The boot's SHUT, owed from the boot window's close with allow_hotplug=0
 * till it holds: tried each pass of the monitor's loop, never waited on;
 * a failed spell said once, and ALERT_USB_SHUT on m once.
 */
struct mon_async;
struct monitor_shut {
	int	owed;		/* SHUT not yet held */
	int	said;		/* failed: said, ALERT_USB_SHUT raised */
};
void	monitor_shut_tick(struct monitor_shut *s, struct mon_async *m,
	    const char *sysroot, uint64_t now);
int	device_gpu_hold(const char *sysroot, const char *iomem,
	    const char *cmdline);
/* The box device_gpu_hold kept: GPU_BOX_NOT_PID1 until it runs. */
struct dev_box;
const struct dev_box	*device_box(void);
/* The gate on each held GPU of that box, each said (privsep.c). */
void	device_gpu_gate(const char *sysroot);
/*
 * dev.vm's units of that box held and gated, at the boot's close; on 0
 * (dev_vm=0), none, each xHCI's place off.
 */
void	device_devvm_hold(const char *sysroot, int on);
int	device_accept(const char *sysroot, const char *port, uint32_t id,
	    uint32_t mode);
/* A dev.vm device's stamp, of its record (privsep.c), as device_stamp_keep. */
int	device_vm_keep(const struct bus_dev_usb *u, uint32_t mode);
/* And its ACCEPT or REMOVE, of that id, as device_accept's. */
int	device_vm_accept(const struct bus_dev_usb *u, uint32_t id, uint32_t mode);
int	uevent_wake_pass(const char *sysroot, const char *buf, size_t len);

/*
 * CREATE's answer (privsep.c), the monitor's, and its unit test's: on
 * ctl_fd, pid and cfg's bus_fd, and a VM's frame channel end after it;
 * both closed, sent or not, and out of cfg.  0 sent, -1 not.
 */
int	monitor_create_answer(int ctl_fd, pid_t pid,
	    struct session_config *cfg);

/*
 * The power supplies (privsep.c), the battery reader's, and its unit test's:
 * under sysroot (/sys) into *p, with draw (F8 open) the first battery's draw
 * and time left too; monitor_power_every, the ms to its next read after *p.
 * The battery's judge, the monitor's: the reader's record *p at now (ms), 0
 * for nothing done, the alert code raised, or 1 for the power-off begun.
 */
void		monitor_power(const char *sysroot, struct helper_power *p,
		    int draw);
long long	monitor_power_every(const struct helper_power *p, int f8);
int		monitor_battery(const struct helper_power *p, long long now);

/*
 * The sensors' pass (privsep.c), the reader's, and its unit test's: under
 * sysroot (/sys) at now (ms), every hwmon's readings into *out; 0 for not yet
 * its time, 1 for a pass done.
 */
int	monitor_sensors(const char *sysroot, long long now,
	    struct helper_sensor_status *out);

/*
 * The monitor's readers of the sensors and the batteries (privsep.c), and
 * their unit test's.  monitor_sense_start forks one of kind on sysroot,
 * MONITOR_SENSE_HW (the hwmons, RAPL) or MONITOR_SENSE_BAT (the power
 * supplies): its pid, and *fd the monitor's end, which it polls; -1 when
 * it could not start.  One whose cage failed exits MONITOR_SENSE_CAGE.
 * monitor_sense_take, the end readable: the last record there into *out,
 * never waiting; 1 one taken, 0 none there, -1 the reader is done (it
 * ended, or sent what is no record).  monitor_sense_ask, on the battery
 * reader's end: F8 open or not, and a fresh read now or not; 0, or -1
 * (its end full or gone).
 */
#define MONITOR_SENSE_HW	0
#define MONITOR_SENSE_BAT	1
#define MONITOR_SENSE_KINDS	2
#define MONITOR_SENSE_CAGE	3
pid_t	monitor_sense_start(const char *sysroot, int kind, int *fd);
int	monitor_sense_take(int fd, struct helper_sensor_status *out);
int	monitor_sense_ask(int fd, int f8, int fresh);

/*
 * The monitor's side of the readers (privsep.c).  monitor_sense_set_f8,
 * F8 open or not as SENSOR_STATUS said, told the battery's reader on a
 * change; monitor_sense_uevent, a power_supply uevent: a fresh read
 * asked.  Their unit test's: monitor_sense_step runs the loop's steps
 * for them for ms under sysroot -- each reaped, the tick (starts, backs
 * off, the battery unread late_ms past its due, 0 the monitor's), each
 * end read, with policy the battery judged on each record and its
 * alerts on, as the box's init's -- and shows their state
 * in *v; monitor_sense_stop ends them and forgets it all.
 */
struct monitor_sense_view {
	pid_t			pid[MONITOR_SENSE_KINDS];
	int			fd[MONITOR_SENSE_KINDS];
	long long		wait[MONITOR_SENSE_KINDS];
	long long		next[MONITOR_SENSE_KINDS];
	int			down_said[MONITOR_SENSE_KINDS];
	int			cage_said[MONITOR_SENSE_KINDS];
	int			unread_said;
	long long		due;
	uint32_t		alert;		/* the last raised, 0 none */
	int			judged;		/* monitor_battery's last */
	uint32_t		n;		/* the hwmons' readings */
	int64_t			v0;		/* the first one's value */
	struct helper_power	p;
};
void	monitor_sense_set_f8(int f8);
void	monitor_sense_uevent(void);
void	monitor_sense_step(const char *sysroot, int ms, int late_ms,
	    int policy, struct monitor_sense_view *v);
void	monitor_sense_stop(void);
/* Its unit test's: each reader started from now fails its cage, or not. */
void	monitor_sense_cage_fail(int fail);

/*
 * The firmware's versions (FW_STATUS, privsep.c), the monitor's, and its
 * unit test's: under sysroot (/sys) and procroot (/proc), and the kernel
 * log's lines each has (monitor_kmsg_each), at now (ms), into *out; 0 for
 * not yet its time, 1 for a pass done.  *kept holds what the log said,
 * pass to pass: a line the log has dropped since is still known.
 */
#define MONITOR_FW_LOG		8
struct monitor_fw_kept {
	long long		next;	/* the next pass's time, ms */
	uint32_t		n;
	struct helper_fw	f[MONITOR_FW_LOG];
};
int	monitor_firmware(const char *sysroot, const char *procroot,
	    void (*each)(void (*)(char *, size_t, void *), void *),
	    long long now, struct monitor_fw_kept *kept,
	    struct helper_fw_status *out);

/*
 * The dom0's log on swmdata (privsep.c), the monitor's and its unit test's:
 * open rotates dir's boot-N.log, opens boot-0.log O_APPEND and writes what
 * kmsg holds, 0 or -1; more appends what kmsg has had since; each, one sync;
 * and with end closes both.
 */
int	monitor_boot_log_open(const char *dir, const char *kmsg);
void	monitor_boot_log_more(int end);

/*
 * A compositor crash (privsep.c): mark says an end no one asked for
 * (asked: the monitor's own quit) and, with dir, leaves dir/crashed; 1
 * a crash.  seen takes the mark away at the next boot: 1 it was there.
 */
int	monitor_crash_mark(const char *dir, int status, int asked);
int	monitor_crash_seen(const char *dir);

/*
 * LOG_TAIL's reply (helper.h, privsep.c), the monitor's and its unit
 * test's: each calls its fn with every kernel log record, oldest first;
 * req's match NUL-terminated; dir holds the boots before (boot-N.log).
 */
struct helper_log_req;
void	monitor_log_tail(void (*each)(void (*)(char *, size_t, void *),
	    void *), const char *dir, const struct helper_log_req *req,
	    struct helper_log_tail *out);

#endif /* _SESSION_PRIVSEP_H_ */
