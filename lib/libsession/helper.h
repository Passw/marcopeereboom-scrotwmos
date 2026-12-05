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

#ifndef _SESSION_HELPER_H_
#define _SESSION_HELPER_H_

/*
 * helper — privsep wire format for compositor ↔ session monitor.
 *
 * Single-binary privsep model (OpenSSH/OpenNTPD pattern): the
 * compositor forks early, parent stays root as session monitor,
 * child drops privileges and runs the compositor.  They communicate
 * over a socketpair using these wire format structures.
 *
 * Request flow (compositor → monitor):
 *   helper_cmd      command header (op code)
 *   helper_req      CREATE: session config + string table
 *   helper_destroy  DESTROY: session name + pid
 *
 * Response flow (monitor → compositor):
 *   helper_resp     bus_fd via SCM_RIGHTS, and a VM's frame channel after
 *                   it (CREATE), or status (DESTROY)
 *
 * Nothing asynchronous rides this wire: it is request and reply.  The
 * monitor's two unprompted paths to the compositor are the sync channel
 * (mon_sync.h: "sync" for nothing lost unseen, not for blocking) and the
 * async channel (mon_async.h: what may be dropped).
 */

#include "lib/libsession/session.h"
#include "lib/libkeys/keys.h"		/* KEYS_SCREEN_PASS_MAX */
#include "lib/libbus/bus_msg.h"		/* the Wi-Fi records */
#include "lib/libsession/vfio_place.h"	/* VFIO_FN_MAX */

#include <limits.h>			/* NAME_MAX, PATH_MAX */
#include <stddef.h>
#include <stdint.h>

/* Magic values for wire format validation. */
#define HELPER_MAGIC_REQ	0x53574D48U	/* "SWMH" */
#define HELPER_MAGIC_RESP	0x53574D52U	/* "SWMR" */

#define HELPER_VERSION		72	/* v72: DEVVM_UPLINK, SETTINGS' devvm;
					 * v71: NET_STATUS's port_name
					 * a port more, dev.vm's;
					 * v70: DISK_STATUS's hot-plug use
					 * and who, DISK_ADD's kind, DISK_GIVE;
					 * v69: DISK_STATUS's disks and add,
					 * DISK_ADD, F6's;
					 * v68: TM_LIST names its point;
					 * v67: END, the box going down;
					 * v66: a place's address and
					 * the disk it was found on;
					 * v65: DISK_STATUS's phrase
					 * and share;
					 * v64: DISK_STATUS's stopped
					 * sessions;
					 * v63: TM_STATUS's mounted and
					 * bytes for each point, no open
					 * hour, the last n's or c's end;
					 * TM_SET's CLOSE an hour, TAKE,
					 * CONSOLIDATE;
					 * v62: TM_SET's OFF and DELETE
					 * and GPU_APPROVE carry the
					 * screen's password;
					 * v61: SENSOR_STATUS's body,
					 * f8;
					 * v60: SENSOR_STATUS's
					 * batteries, p;
					 * v59: SENSOR_STATUS's rapl
					 * row, the CPU's power;
					 * v58: SENSOR_STATUS, every
					 * hwmon reading, FAN_STATUS's;
					 * v57: NET_STATUS's nic, each
					 * network function the trunk has,
					 * and nic_at, where it is in the
					 * net VM;
					 * v56: GPU_TOP's engine wait and
					 * sema, the GPU's frequency and
					 * rc6, each process's clients,
					 * F2's engine opened;
					 * v55: GPU_TOP's ENGINES, the
					 * engines alone, F2 closed;
					 * v54: NET_STATUS's nic, each
					 * NIC the trunk has;
					 * v53: DEVICE's KEPT, F7's
					 * detail: a stamp kept, asked;
					 * v52: GPU_APPROVE's vendor and
					 * device, the card's at addr; the
					 * refusal OTHER;
					 * v51: GPU_STATUS's net, each
					 * network function's reason, and
					 * wifi, F5's Wi-Fi card; the
					 * reason MEASURING;
					 * v50: NET_STATUS's Wi-Fi card,
					 * each card's group sharer; the
					 * reasons UNREAD, HOST, NO_STUB,
					 * NO_GROUP, NOT_HELD;
					 * v49: NET_STATUS's port names,
					 * F5's network top;
					 * v48: GPU_TOP, F2's GPU;
					 * v47: GPU_ROMS's how: a
					 * record approved at install;
					 * v46: NET_STATUS's measure_ends;
					 * v45: NIC_MEASURE, a NIC
					 * measured on its box (F5);
					 * NET_STATUS's measurement;
					 * GPU_ROMS's and GPU_REVOKE's
					 * kind; GPU_HELD_MEASURED;
					 * v44: SLEEP's why line;
					 * v43: NET_STATUS's uplink ids
					 * and class; UNMEASURED;
					 * v42: GPU_ROMS and GPU_REVOKE,
					 * F9's records and their evict;
					 * v41: WIFI, F5's networks and the
					 * net VM's one choice;
					 * v40: TM_STATUS and TM_SET name
					 * the session; DISK_STATUS a place
					 * for each session; TM_SET opens and
					 * closes a point in its session;
					 * TM_LIST, a page of it; TM_SET's
					 * LOOK, a path's versions;
					 * v39: SETTINGS, F12's;
					 * v38: TM_STATUS's anchor_bytes;
					 * v37: TM_STATUS and TM_SET, F11's;
					 * v36: GPU_STATUS's middle path the
					 * gfx VM's, no Venus in dom0;
					 * v35: GPU_STATUS without a scrub;
					 * v34: GPU_APPROVE, F9's approval;
					 * v33: GPU_STATUS's hand-off, each
					 * GPU's;
					 * v32: GPU_STATUS's cls, each GPU's;
					 * v31: SCREEN_SCENE, whose sources
					 * the screen's last SCENEs held;
					 * v30: CREATE's reach, not its net;
					 * v29: CREATE's answer, a VM's frame
					 * channel after the bus;
					 * v28: GPU_STATUS's ats, each GPU's;
					 * v27: GPU_STATUS, the gate's, F9's;
					 * v26: vm_vcpus, a VM's processors;
					 * v25: LOG_TAIL's boot, a saved one;
					 * v24: FW_STATUS, F8's and F1's;
					 * v23: LOG_TAIL's request, an end,
					 * a page back and a word; 120 lines;
					 * v22: FAN_STATUS, the F8 panel's;
					 * v21: DEVICE's REMOVE, the boot's
					 * TAKE and SHUT the monitor's;
					 * v20: DEVICE, F7's scan, USB auth;
					 * v19: INPUT_STAMP, a wake, a VT;
					 * v18: SLEEP, F10's and the lid's;
					 * v17: DISK_STATUS, the F6 panel's;
					 * v16: LOG_TAIL, 30 lines, not 14;
					 * v15: NET_STATUS, the F5 panel's;
					 * v14: LOG_TAIL, the F3 panel's lines;
					 * v13: - the reserved notify: the
					 * one async path is mon_sync.h */
/*
 * The CREATE request's fixed strings, in wire order: name, rootfs, image,
 * home, daemon, kernel, initrd, disk, share_dir.  One count for the
 * serializer and the deserializer, so the two cannot drift apart together.
 */
#define HELPER_FIXED_STRINGS	9

/* Operation codes for monitor requests. */
#define HELPER_OP_CREATE	1
#define HELPER_OP_DESTROY	2
#define HELPER_OP_SCREEN_VERIFY	3
#define HELPER_OP_LOG_TAIL	4	/* the kernel log's last user lines */
#define HELPER_OP_NET_STATUS	5	/* the network, as the monitor holds it */
#define HELPER_OP_DISK_STATUS	6	/* the sessions' images, their du */
#define HELPER_OP_SLEEP		7	/* the machine to sleep, "mem" */
#define HELPER_OP_DEVICE	8	/* the devices: stamps, the scan */
#define HELPER_OP_SENSOR_STATUS	9	/* the sensors, as the monitor read them */
#define HELPER_OP_FW_STATUS	10	/* the firmware's versions */
#define HELPER_OP_GPU_STATUS	11	/* the GPUs, their rows and gate */
#define HELPER_OP_SCREEN_SCENE	12	/* whose sources the screen draws */
#define HELPER_OP_GPU_APPROVE	13	/* a held GPU's ROM approved in F9 */
#define HELPER_OP_TM_STATUS	14	/* F11: the points and the place */
#define HELPER_OP_TM_SET	15	/* F11: points on, off, deleted */
#define HELPER_OP_SETTINGS	16	/* F12: the world's settings */
#define HELPER_OP_TM_LIST	17	/* a page of a mounted point */
#define HELPER_OP_WIFI		18	/* F5: the world's networks, a choice */
#define HELPER_OP_GPU_ROMS	19	/* F9: the world's ROM records */
#define HELPER_OP_GPU_REVOKE	20	/* F9: a ROM record evicted */
#define HELPER_OP_NIC_MEASURE	21	/* F5: a NIC measured, approved */
#define HELPER_OP_GPU_TOP	22	/* F2: the display GPU's busy */
#define HELPER_OP_END		23	/* the box going down: F10, power */
#define HELPER_OP_DISK_ADD	24	/* F6: a disk added to swmdata */
#define HELPER_OP_DISK_GIVE	25	/* F6: a hot-plug disk given, ejected */
#define HELPER_OP_DEVVM_UPLINK	26	/* dev.vm's uplink: let in, consent */

/* Maximum total size of the string table (64 KiB). */
#define HELPER_STR_MAX		(64 * 1024)

/* Maximum error message length in helper_resp. */
#define HELPER_ERR_MAX		256
/*
 * SLEEP: no request body; on the wake, a helper_resp (status 0) then
 * HELPER_SLEEP_WHY bytes, the monitor's line of why the sleep ended,
 * NUL-padded (mon_sleep_why); a refusal is an error's words.
 */
#define HELPER_SLEEP_WHY	160

/*
 * Request: compositor → helper.
 *
 * Fixed-size header followed by nstrings NUL-terminated strings
 * in a fixed order:
 *   name, rootfs, image, daemon_path, kernel_path, initrd_path, disk_path,
 *   share_dir,
 *   mount[0].src, mount[0].dst, ..., mount[N-1].src, mount[N-1].dst,
 *   envp[0], ..., envp[N-1],
 *   argv[0], ..., argv[N-1]
 *
 * Total string count: 8 + (2 * nmounts) + nenvp + nargv.  image, a VM's
 * three paths, and share_dir, are empty strings when the config names
 * none.
 */
struct helper_req {
	uint32_t	magic;		/* HELPER_MAGIC_REQ */
	uint32_t	version;	/* HELPER_VERSION */
	uint32_t	gpu;
	uint32_t	reach;		/* SESSION_REACH_*, never the net */
	uint32_t	seccomp;	/* SESSION_SECCOMP_* */
	uint32_t	nmounts;
	uint32_t	nenvp;
	uint32_t	nargv;		/* 0 = bus mode */
	uint32_t	run_uid;
	uint32_t	run_gid;
	uint32_t	session_uid;	/* the session's own uid, validated */
	uint32_t	share;		/* opt-in: bind share_dir at /share */
	uint32_t	share_gid;	/* the sharers' group */
	uint64_t	cg_mem_max;
	uint64_t	cg_mem_high;
	uint64_t	cg_swap_max;
	uint32_t	cg_pids_max;
	uint32_t	cg_cpu_weight;
	uint32_t	cg_cpu_max;	/* percent of one CPU; 0 = none */
	uint32_t	kind;		/* SESSION_KIND_* */
	uint32_t	sclass;		/* SESSION_CLASS_* */
	uint32_t	resume;		/* clear a crash-dirty template */
	uint32_t	gpu_use;	/* SESSION_GPU_* */
	uint64_t	vm_ram;		/* guest RAM bytes; 0 = VMM default */
	uint32_t	vm_vcpus;	/* guest vcpus; 0 = session_vm_vcpus */
	uint32_t	mount_flags[SESSION_MOUNTS_MAX];
	uint32_t	nstrings;	/* expected string count */
	uint32_t	str_total;	/* total bytes of string data */
};

/*
 * Response: helper → compositor.
 *
 * On success (status == 0): bus_fd sent as SCM_RIGHTS ancillary; for a VM
 * on a 3D path, the compositor's end of its frame channel after it.
 * On failure (status != 0): errlen bytes of error text follow.
 */
struct helper_resp {
	uint32_t	magic;		/* HELPER_MAGIC_RESP */
	uint32_t	status;		/* 0 = success */
	int32_t		pid;		/* child PID (valid on success) */
	uint32_t	errlen;		/* error string length (on failure) */
};

/*
 * Command header — first thing read by the monitor on each request.
 * Determines which request body follows.
 */
struct helper_cmd {
	uint32_t	magic;		/* HELPER_MAGIC_REQ */
	uint32_t	version;	/* HELPER_VERSION */
	uint32_t	op;		/* HELPER_OP_* */
	uint32_t	pad;		/* reserved, must be 0 */
};

/*
 * Destroy request body (follows helper_cmd with op=DESTROY).
 * Fixed-size, no string table needed.
 */
struct helper_destroy {
	int32_t		pid;		/* session child PID to kill */
	int32_t		timeout_ms;	/* kill timeout */
	char		name[SESSION_NAME_MAX];	/* for cgroup cleanup */
};

/*
 * Screen-verify request body (follows helper_cmd with op=SCREEN_VERIFY).
 *
 * The compositor holds no unlock secret: the lock-screen password is
 * shipped to the root monitor, which owns the salted-bcrypt screen hash
 * and answers match/deny.  The password is a secret in transit -- both
 * sides explicit_bzero every buffer that holds it, on every path.  The
 * reply is a plain helper_resp (status 0 = match, nonzero = deny), no
 * error string and no fd.
 */
struct helper_screen_verify {
	char		pass[KEYS_SCREEN_PASS_MAX + 1];	/* NUL-terminated */
};

/*
 * LOG_TAIL (the dom0's F3 panel): the request body is a helper_log_req; the
 * reply is a helper_resp (status 0, no fd, no error) then a helper_log_tail,
 * zeroed and filled.  Of the kernel log's records written from userspace (a
 * kernel record never) that hold match (a substring, ASCII case ignored; ""
 * holds every one) and come before end (a record's seq; 0 is past the
 * newest), the reply is up to HELPER_LOG_LINES of them, oldest first, that
 * end back records before the last; total is how many hold match before end,
 * and end the one the reply counted to: the panel sends it back to keep its
 * page where it is as the log grows and wraps.  back past total gives n 0.
 * Each text NUL-terminated and cut to fit.  The monitor makes match
 * NUL-terminated; the compositor checks n against total - back and each
 * NUL.  boot 0 is this boot's kernel log; 1 to HELPER_LOG_BOOTS - 1 a
 * boot before, its log as the monitor saved it on swmdata (none saved:
 * n and total 0); one past ends the stream.
 */
#define HELPER_LOG_LINES	120	/* the tallest F3 a screen holds */
#define HELPER_LOG_LINE		200
#define HELPER_LOG_MATCH	32
#define HELPER_LOG_BOOTS	5	/* this boot and the saved four */
struct helper_log_req {
	uint64_t	end;		/* records before this seq; 0 all */
	uint32_t	back;		/* records skipped from the last */
	uint32_t	boot;		/* 0 this; < HELPER_LOG_BOOTS */
	char		match[HELPER_LOG_MATCH];	/* NUL-terminated */
};
_Static_assert(sizeof(struct helper_log_req) == 16 + HELPER_LOG_MATCH,
    "helper_log_req is packed");

struct helper_log_tail {
	uint32_t	n;		/* lines filled, <= HELPER_LOG_LINES */
	uint32_t	total;		/* records that hold match before end */
	uint64_t	end;		/* the end counted to, to send back */
	char		line[HELPER_LOG_LINES][HELPER_LOG_LINE];
};
_Static_assert(sizeof(struct helper_log_tail) ==
    16 + HELPER_LOG_LINES * HELPER_LOG_LINE, "helper_log_tail is packed");

/*
 * NET_STATUS (the dom0's F5 panel): no request body; the reply is a
 * helper_resp (status 0, no fd, no error) then this, zeroed and filled from
 * what the monitor holds.  The net VM's own lease is the net VM's: no record
 * brings it to the dom0, so it is not here.  Every state is non-zero; the
 * compositor refuses any other value and makes each name NUL-terminated.
 * Addresses are network byte order, as the lease's (net_dhcp.h).
 */
#define HELPER_NET_UPLINK_NONE	1	/* no net_uplink = auto: no network */
#define HELPER_NET_UPLINK_HELD	2	/* the net VM's, or ready for it */
/*
 * None given, and why (gpu.h dev_net_why), of the box's NIC that came
 * furthest towards it (monitor_uplink_why), in the order a NIC gets
 * there: the name "" when the box has none.  The Wi-Fi card's too
 * (wifi): UNREAD with no box scan, no card named.
 */
#define HELPER_NET_UPLINK_UNREAD 3	/* the box's PCI scan failed */
#define HELPER_NET_UPLINK_HOST	4	/* no hold ran: byol, a test's init */
#define HELPER_NET_UPLINK_NO_STUB 5	/* no pci-stub: nothing held */
#define HELPER_NET_UPLINK_GROUP	6	/* its IOMMU group shared */
#define HELPER_NET_UPLINK_NO_GROUP 7	/* in no IOMMU group: not held */
#define HELPER_NET_UPLINK_NOT_HELD 8	/* its group alone, not held */
#define HELPER_NET_UPLINK_UNLISTED 9	/* no row in this release's table */
#define HELPER_NET_UPLINK_REFUSED 10	/* its row: excluded, to no VM */
#define HELPER_NET_UPLINK_IMPOSSIBLE 11	/* its row: the kernel cannot */
#define HELPER_NET_UPLINK_UNMEASURED 12 /* its row: not measured, off */
#define HELPER_NET_UPLINK_GATE	13	/* it failed the gate */
#define HELPER_NET_UPLINK_ROM	14	/* its ROM waits for approval */
#define HELPER_NET_UPLINK_NOT	15	/* held for its hand-off */
#define HELPER_NET_UPLINK_MEASURING 16	/* GPU_STATUS's: measured now */
#define HELPER_NET_UPLINK_MAX	16

/*
 * An xHCI's place (device_devvm_hold), GPU_STATUS's: the dom0's and why, or
 * dev.vm's.
 */
#define HELPER_USB_UNSET	1	/* the boot window still open */
#define HELPER_USB_OFF		2	/* dev_vm = 0 in dom0.conf */
#define HELPER_USB_GROUP	3	/* its group has what dev.vm may not take */
#define HELPER_USB_NO_GROUP	4	/* in no IOMMU group */
#define HELPER_USB_BOOT		5	/* a USB device on it at boot */
#define HELPER_USB_GATE		6	/* the gate refuses it */
#define HELPER_USB_DEVVM	7	/* held for dev.vm */
#define HELPER_USB_MAX		7

/*
 * A NIC measured on its box (mon_nicm.h): how far the measurement came,
 * in its order; FAILED with the step it did not reach.
 */
#define HELPER_NICM_STEP_NONE	0	/* none this boot */
#define HELPER_NICM_STEP_START	1	/* started: the take, the probe */
#define HELPER_NICM_STEP_HELD	2	/* held, gated, taken: ready */
#define HELPER_NICM_STEP_GIVEN	3	/* given whole to a scratch VM */
#define HELPER_NICM_STEP_RESET	4	/* reset, taken again: ready */
#define HELPER_NICM_STEP_AGAIN	5	/* given again */
#define HELPER_NICM_STEP_OK	6	/* back, held: the approval waits */
#define HELPER_NICM_STEP_APPROVED 7	/* recorded: the net VM's */
#define HELPER_NICM_STEP_FAILED	8	/* its fail step not reached */
#define HELPER_NICM_STEP_TIMEOUT 9	/* a fail's alone: past its bound */
#define HELPER_NICM_STEP_MAX	9

/* NIC_MEASURE's answers (mon_nicm_start, mon_nicm_approve). */
#define HELPER_NICM_OK		0
#define HELPER_NICM_NONE	1	/* no such card */
#define HELPER_NICM_ROW		2	/* its release row wins: not measured */
#define HELPER_NICM_BUSY	3	/* a measurement runs, or not at rest */
#define HELPER_NICM_GATE	4	/* it failed the gate at boot */
#define HELPER_NICM_NOT_OK	5	/* approve: no measurement passed */
#define HELPER_NICM_NO_WORLD	6	/* no world's master, no swmdata */
#define HELPER_NICM_WRITE	7	/* the record not written */
#define HELPER_NICM_MAX		7

#define HELPER_NET_TRUNK_OFF	1	/* cannot run: the monitor ending, or
					 * no channel (monitor_trunk_can_run) */
#define HELPER_NET_TRUNK_NO_VMM	2	/* no swm-vmm the trunk may run */
#define HELPER_NET_TRUNK_IDLE	3	/* none runs: no switch port is live */
#define HELPER_NET_TRUNK_WAIT	4	/* none runs: its start waits */
#define HELPER_NET_TRUNK_START	5	/* runs, no READY yet */
#define HELPER_NET_TRUNK_READY	6	/* runs, READY taken */
#define HELPER_NET_TRUNK_STOP	7	/* killed, not yet reaped */
#define HELPER_NET_TRUNK_DNS	8	/* off for the boot: a bad net_dns */
#define HELPER_NET_TRUNK_NTP	9	/* off for the boot: a bad net_ntp */
#define HELPER_NET_TRUNK_MAX	9

#define HELPER_NET_DOM0_HOST	1	/* not PID 1: the host's network */
#define HELPER_NET_DOM0_NONE	2	/* PID 1, no dom0_net = dhcp */
#define HELPER_NET_DOM0_WAIT	3	/* dhcp, no lease yet */
#define HELPER_NET_DOM0_BOUND	4	/* dhcp, a lease applied */

#define HELPER_NET_NAME		16	/* IFNAMSIZ */
#define HELPER_NET_DNS		3	/* NET_DHCP_DNS_MAX */
#define HELPER_NET_PORTS	258	/* NET_SWITCH_PORTS */
#define HELPER_NET_NICS		VFIO_FN_MAX	/* the trunk's functions */
/*
 * A network function F5 names: its address ("" none), ids and class; the
 * function its IOMMU group shares (dev_net_alone), "" none, and its class.
 */
struct helper_net_card {
	char		name[HELPER_NET_NAME];
	uint16_t	vendor;
	uint16_t	device;
	uint32_t	cls;		/* its class, subclass, prog-if */
	uint32_t	with_cls;
	char		with[HELPER_NET_NAME];
};
struct helper_net_status {
	uint32_t	uplink;		/* HELPER_NET_UPLINK_* */
	uint32_t	trunk;		/* HELPER_NET_TRUNK_* */
	uint32_t	dom0;		/* HELPER_NET_DOM0_* */
	uint32_t	fails;		/* the trunk's ends in a row */
	uint64_t	gen;		/* the trunk's generation */
	uint64_t	up_s;		/* the running trunk's age; 0: none */
	struct helper_net_card up;	/* the uplink's NIC */
	char		dom0_if[HELPER_NET_NAME];	/* DOM0_WAIT, _BOUND */
	uint32_t	addr;		/* DOM0_BOUND: the lease's */
	uint32_t	mask;
	uint32_t	router;		/* 0: no default route */
	uint32_t	ndns;		/* <= HELPER_NET_DNS */
	uint32_t	dns[HELPER_NET_DNS];
	uint32_t	on_switch;	/* sessions on a switch port */
	uint32_t	on_tap;		/* on the dom0's tap */
	uint32_t	without;	/* on neither */
	/* The NIC measured on this box this boot (mon_nicm), "" none. */
	char		measure_addr[HELPER_NET_NAME];
	uint16_t	measure_vendor;
	uint16_t	measure_device;
	uint32_t	measure_step;	/* HELPER_NICM_STEP_* */
	uint32_t	measure_fail;	/* FAILED: the step not reached */
	uint32_t	measure_ends;	/* OK: the sessions approval ends */
	/*
	 * Each switch port's session, by tag - 1, while it has its port:
	 * F5's network top names the net VM's counters by them; "(backup)"
	 * ttvm's, NET_TAG_BACKUP; "" none.
	 */
	char		port_name[HELPER_NET_PORTS][SESSION_NAME_MAX];
	/*
	 * The box's Wi-Fi card, the network function F5 names for it, one in
	 * the trunk first (dev_net_unwired): HELPER_NET_UPLINK_HELD in the net
	 * VM's trunk, else why not (dev_net_why); 0 with none; UNREAD with no
	 * scan.
	 */
	uint32_t	wifi;
	uint32_t	pad;		/* 0 */
	struct helper_net_card wifi_card;
	/*
	 * Each network function given to the trunk, in the VMM's order
	 * (-A), nnic of them: F5's network top, a row each (its role:
	 * panel_nic_role); and where each is in the net VM, on bus 0, slot
	 * << 3 | function (vfio_place), one VFIO_PLACE_OK takes and each its
	 * own, which NET_STATS names its counters by.  Past nnic, zeros.
	 */
	uint32_t	nnic;		/* <= HELPER_NET_NICS */
	uint32_t	pad2;		/* 0 */
	struct helper_net_card nic[HELPER_NET_NICS];
	uint32_t	nic_at[HELPER_NET_NICS];
};
_Static_assert(sizeof(struct helper_net_card) == 2 * HELPER_NET_NAME + 12,
    "helper_net_card is packed");
_Static_assert(sizeof(struct helper_net_status) ==
    32 + 2 * sizeof(struct helper_net_card) + 2 * HELPER_NET_NAME + 16 +
    4 * HELPER_NET_DNS + 12 + 16 + HELPER_NET_PORTS * SESSION_NAME_MAX + 8 +
    8 + HELPER_NET_NICS * (sizeof(struct helper_net_card) + 4),
    "helper_net_status is packed");

/*
 * DISK_STATUS (the dom0's F6 panel): no request body; the reply is a
 * helper_resp (status 0, no fd, no error) then this, zeroed and filled: each
 * session the monitor runs, its kind and its images -- the root, or a VM's
 * disk, first, then the home -- each its dm device and what its backing file
 * takes on swmdata, its du ("Do du for containers and vms"), and its backup
 * place.  Only this world's: the monitor runs no other's.  Then each of the
 * world's sessions that is stopped (stopped 1), its kind and images as its
 * sealed pin names them, each image's dev 0, its backing file's bytes, its
 * newest copy, and its place, all from its record (tt_place_stopped).
 * Then when the recovery phrase was last shown (the world's record,
 * swmtool place phrase; 0 never), and whether the world has a share (a
 * session in it, mapped or not) and the share's place, as a session's.
 * Every kind is non-zero; the compositor refuses any other value, an n
 * or an nimg past its bound or the two counts apart, and makes each name
 * NUL-terminated.
 */
#define HELPER_DISK_SESSIONS	256	/* MONITOR_MAX_SESSIONS */
#define HELPER_DISK_IMAGES	2	/* the root or a VM's disk, the home */

#define HELPER_DISK_DAEMON	1
#define HELPER_DISK_VM		2
#define HELPER_DISK_CONTAINER	3

#define HELPER_DISK_UNREAD	UINT64_MAX	/* bytes: its fstat failed */

struct helper_disk_image {
	uint64_t	dev;		/* the dm device, makedev() */
	uint64_t	bytes;		/* its backing file's blocks, x 512 */
	char		last[16];	/* its newest copy's hour, "" none */
};
/*
 * A session's backup place: none, a session whose record says none, or
 * with no home; absent, a record whose place no job reached this boot,
 * with the newest copy's hour the record keeps from any boot before; then
 * running, or the last job's code (mon_place.h PLACE_*), the newest
 * copy's hour, the place's free bytes, and whether it cannot reflink
 * (daily whole copies).  kind is the record's KEYS_PLACE_*, 0 none.  addr
 * is the record's address, as swmtool place init made it, the session's
 * directory last ("usb:<UUID>/<path>/<session>",
 * "nfs:<IP>:/<export>/<session>", "smb://<IP>/<share>/<session>"), cut to
 * the field and NUL-terminated; dev a disk place's block device as the
 * job last found it, while it is there ("" none, or pulled since).
 */
#define HELPER_PLACE_ADDR	128
#define HELPER_PLACE_NONE	0
#define HELPER_PLACE_DONE	1
#define HELPER_PLACE_RUNNING	2
#define HELPER_PLACE_ABSENT	3
#define HELPER_PLACE_F_NOREFLINK 0x1
#define HELPER_PLACE_F_OLDHDR	0x2	/* its header under an old password */
#define HELPER_PLACE_F_LATE	0x4	/* copies keep timing out */
#define HELPER_PLACE_F_NONET	0x8	/* an NFS or SMB place, no network */
struct helper_disk_place {
	uint32_t	state;		/* HELPER_PLACE_* */
	uint32_t	code;		/* DONE's: PLACE_* */
	uint32_t	flags;		/* HELPER_PLACE_F_* */
	uint32_t	kind;		/* KEYS_PLACE_*, 0 none */
	char		last[16];	/* "YYYYMMDDTHHZ", "" none */
	uint64_t	free;		/* bytes */
	char		addr[HELPER_PLACE_ADDR];
	char		dev[16];	/* sd*, NUL-terminated */
};
struct helper_disk_session {
	char			 name[SESSION_NAME_MAX];
	uint32_t		 kind;		/* HELPER_DISK_* */
	uint32_t		 nimg;		/* <= HELPER_DISK_IMAGES */
	uint32_t		 stopped;	/* 1: not running */
	uint32_t		 pad;
	struct helper_disk_image img[HELPER_DISK_IMAGES];
	struct helper_disk_place place;
};
/*
 * DISK_STATUS's disks: each whole disk of the box
 * (swmdata_disks', and swmdata's own), its name, its use, and when it may
 * not be added the words why (swmdata_may_add); its hot-plug use
 * (mon_disk_status), given the session who has it; then the last add
 * (DISK_ADD): its state, its disk, done the space it added, and its words
 * (refused, why; done, its space to come at the next start).  Every
 * string NUL-terminated, the compositor makes sure.
 */
#define HELPER_DEVS		16
#define HELPER_DEV_NAME		32
#define HELPER_DEV_WHY		64
#define HELPER_DEV_SYSTEM	1	/* swmdata's: its partition's, or added */
#define HELPER_DEV_NEW		2	/* may be added */
#define HELPER_DEV_NOT		3	/* may not be: why says */
#define HELPER_HOT_NO		0	/* not for hot-plug: swmdata's, in use */
#define HELPER_HOT_OTHER	1	/* not ours: erased for it, or given as is */
#define HELPER_HOT_YOURS	2	/* this world's hot-plug disk */
#define HELPER_HOT_GIVEN	3	/* given to the session who */
#define HELPER_HOT_SAFE		4	/* ejected: safe to remove */
#define HELPER_HOT_BACKUPS	5	/* a backup place's (F11): never given */
struct helper_disk_dev {
	char		name[HELPER_DEV_NAME];
	uint32_t	use;		/* HELPER_DEV_* */
	uint32_t	hot;		/* HELPER_HOT_* */
	uint64_t	seq;		/* its diskseq: the disk, not its name */
	char		why[HELPER_DEV_WHY];
	char		who[SESSION_NAME_MAX];	/* GIVEN's session */
};
#define HELPER_ADD_NONE		0
#define HELPER_ADD_RUNNING	1
#define HELPER_ADD_DONE		2
#define HELPER_ADD_REFUSED	3
#define HELPER_ADD_WHY		128
struct helper_disk_add_state {
	uint32_t	state;		/* HELPER_ADD_* */
	uint32_t	kind;		/* DISK_ADD's: HELPER_ADD_SPACE, _HOT */
	uint64_t	sectors;	/* done: the space it added */
	char		name[HELPER_DEV_NAME];
	char		why[HELPER_ADD_WHY];
};
_Static_assert(sizeof(struct helper_disk_dev) == HELPER_DEV_NAME + 16 +
    HELPER_DEV_WHY + SESSION_NAME_MAX, "helper_disk_dev is packed");
_Static_assert(sizeof(struct helper_disk_add_state) == 16 + HELPER_DEV_NAME +
    HELPER_ADD_WHY, "helper_disk_add_state is packed");

struct helper_disk_status {
	uint32_t			n;	/* <= HELPER_DISK_SESSIONS */
	uint32_t			nimg;	/* the sessions' together */
	struct helper_disk_session	s[HELPER_DISK_SESSIONS];
	int64_t				phrase;	/* s, UTC; 0 never */
	uint32_t			share;	/* 1: the world has one */
	uint32_t			pad;
	struct helper_disk_place	share_place;
	uint32_t			ndevs;	/* <= HELPER_DEVS */
	uint32_t			pad2;
	struct helper_disk_dev		devs[HELPER_DEVS];
	struct helper_disk_add_state	add;
};
_Static_assert(sizeof(struct helper_disk_place) ==
    40 + HELPER_PLACE_ADDR + 16,
    "helper_disk_place is packed");
_Static_assert(sizeof(struct helper_disk_session) ==
    SESSION_NAME_MAX + 16 + 32 * HELPER_DISK_IMAGES +
    sizeof(struct helper_disk_place),
    "helper_disk_session is packed");
_Static_assert(sizeof(struct helper_disk_status) ==
    8 + HELPER_DISK_SESSIONS * sizeof(struct helper_disk_session) + 16 +
    sizeof(struct helper_disk_place) + 8 +
    HELPER_DEVS * sizeof(struct helper_disk_dev) +
    sizeof(struct helper_disk_add_state),
    "helper_disk_status is packed");

/*
 * GPU_TOP (the dom0's F2 panel): the display GPU's busy, as the monitor
 * reads it -- the perf events and every process's fdinfo are root's.  The
 * request is this body, what: SAMPLE, F2 open, the engines and the
 * clients; ENGINES, the engines alone, once a second F2 open or not, for
 * their graphs; END, F2 closed, the clients forgotten, its reply the
 * record zeroed.  The PMU's events open on the first and stay open.
 * Another what is refused.  The reply is a helper_resp (status 0) then
 * helper_gpu_top's head (HELPER_GPU_TOP_HEAD bytes) and after it its
 * neng engines, n owners and nc processes, no more: as long as what is
 * there.  ns, the monitor's monotonic clock at the read; each engine
 * i915's PMU counts (rcs0, bcs0, vcs0, ...), its busy, wait and sema ns
 * since the open, have the wait and sema read; the GPU's actual and
 * requested frequency (MHz times seconds) and rc6 (ns), have each read;
 * each owner of a DRM client of i915 or xe -- a session, by its cgroup, a
 * VM's by its vmm-gfx, "" dom0 -- each engine class's busy ns since F2
 * opened, summed over its clients by the monitor and divided by the
 * class's engines (gpu_top.h); each process with a client, its owner, pid
 * and comm (its own words), the classes its clients have and each class's
 * busy ns per engine in the dt since the last SAMPLE, the busiest first.
 * more: the processes, descriptors and clients the walk's budget left
 * unread.  The compositor takes two samples' difference; it refuses an
 * neng, an n or an nc past its bound before it reads them, or an owner no
 * session name, and makes each name NUL-terminated.
 */
#define HELPER_GPU_ENGINES	16	/* PMU engines read */
#define HELPER_GPU_ENGINE_NAME	8	/* "vecs0" and a NUL */
#define HELPER_GPU_OWNERS	264	/* MONITOR_MAX_SESSIONS, dom0, spare */
#define HELPER_GPU_CLASSES	5	/* render, copy, video, enhance, compute */
#define HELPER_GPU_OWNER_CLIENTS 32	/* clients an owner keeps */
/*
 * Processes with a client, F2's list: the busiest, HELPER_GPU_LISTED
 * owners' worth; the rest counted in more (gpu_top.c).
 */
#define HELPER_GPU_LISTED	40
#define HELPER_GPU_PROCS	(HELPER_GPU_LISTED * HELPER_GPU_OWNER_CLIENTS)
#define HELPER_GPU_COMM		16	/* /proc/<pid>/comm's, NUL'd */

#define HELPER_GPU_TOP_SAMPLE	0	/* the engines and the clients */
#define HELPER_GPU_TOP_END	1	/* F2 closed: the clients forgotten */
#define HELPER_GPU_TOP_ENGINES	2	/* the engines alone */

/* have: the counters read. */
#define HELPER_GPU_WAIT		0x01	/* an engine's */
#define HELPER_GPU_SEMA		0x02
#define HELPER_GPU_ACT		0x04	/* the GPU's */
#define HELPER_GPU_REQ		0x08
#define HELPER_GPU_RC6		0x10

struct helper_gpu_top_req {
	uint32_t	what;		/* HELPER_GPU_TOP_* */
};
_Static_assert(sizeof(struct helper_gpu_top_req) == 4,
    "helper_gpu_top_req is packed");

struct helper_gpu_engine {
	char		name[HELPER_GPU_ENGINE_NAME];
	uint64_t	busy;		/* ns */
	uint64_t	wait;		/* ns */
	uint64_t	sema;		/* ns */
	uint32_t	have;		/* HELPER_GPU_WAIT, _SEMA */
	uint32_t	pad;
};
struct helper_gpu_owner {
	char		name[SESSION_NAME_MAX];		/* "" dom0 */
	uint64_t	busy[HELPER_GPU_CLASSES];	/* ns, per engine */
};
struct helper_gpu_proc {
	char		owner[SESSION_NAME_MAX];	/* "" dom0 */
	char		comm[HELPER_GPU_COMM];
	uint32_t	pid;
	uint32_t	cls;		/* bit k: a client has class k */
	uint64_t	busy[HELPER_GPU_CLASSES];	/* ns per engine, dt */
};
struct helper_gpu_top {
	uint64_t			ns;
	uint32_t			neng;	/* <= HELPER_GPU_ENGINES */
	uint32_t			n;	/* <= HELPER_GPU_OWNERS */
	uint32_t			more;	/* left unread */
	uint32_t			have;	/* HELPER_GPU_ACT, _REQ, _RC6 */
	uint64_t			act;	/* MHz s */
	uint64_t			req;	/* MHz s */
	uint64_t			rc6;	/* ns */
	uint64_t			dt;	/* p's busy's; 0 none */
	uint32_t			nc;	/* <= HELPER_GPU_PROCS */
	uint32_t			pad;
	struct helper_gpu_engine	eng[HELPER_GPU_ENGINES];
	struct helper_gpu_owner		o[HELPER_GPU_OWNERS];
	struct helper_gpu_proc		p[HELPER_GPU_PROCS];
};
/* The reply's head: helper_gpu_top to its first engine. */
#define HELPER_GPU_TOP_HEAD	offsetof(struct helper_gpu_top, eng)
_Static_assert(HELPER_GPU_TOP_HEAD == 64, "helper_gpu_top's head is packed");
_Static_assert(sizeof(struct helper_gpu_engine) == 40,
    "helper_gpu_engine is packed");
_Static_assert(sizeof(struct helper_gpu_owner) == SESSION_NAME_MAX +
    8 * HELPER_GPU_CLASSES, "helper_gpu_owner is packed");
_Static_assert(sizeof(struct helper_gpu_proc) == SESSION_NAME_MAX +
    HELPER_GPU_COMM + 8 + 8 * HELPER_GPU_CLASSES,
    "helper_gpu_proc is packed");
_Static_assert(sizeof(struct helper_gpu_top) == 64 + 40 * HELPER_GPU_ENGINES +
    HELPER_GPU_OWNERS * sizeof(struct helper_gpu_owner) +
    HELPER_GPU_PROCS * sizeof(struct helper_gpu_proc),
    "helper_gpu_top is packed");

/*
 * DEVICE (the dom0's devices): this body, a mode and a name, an input node's
 * sysname ("event" and digits) or a USB device's port ("1-2.3"), the monitor
 * refusing any other.  CHECK asks whether its stamp is kept, a yes only
 * inside a window; in the boot, the monitor's own debounce, it is taken and
 * stamped.  SCAN, no name: F7's 30 s window; END ends it (Esc, F7 closing).
 * ACCEPT, a port and the id F7 drew there, vendor << 16 | product: that
 * unauthorized USB device, if it still is that id, stamped and authorized,
 * inside a window.  REMOVE, the same: that authorized one, its stamp dropped
 * and its authorization off.  KEPT, a port: whether its stamp is kept, at
 * any time, nothing taken (F7's detail).  id is 0 for every other mode.
 * TAKE and SHUT are the monitor's alone, refused on the wire.  With vm (its
 * port not "") the device is dev.vm's, its record as the compositor holds
 * it, name "": CHECK, ACCEPT, REMOVE and KEPT on its stamp alone
 * (device_vm_keep), under the same windows, ACCEPT of one not authorized,
 * REMOVE of one authorized, each of that id; the compositor sends its AUTH
 * on a yes.  The reply is a plain helper_resp, status 0 for done, 1 for no
 * (a full set, a bad body, another id, outside a window), no fd, no error.
 */
#define HELPER_DEVICE_TAKE	1
#define HELPER_DEVICE_CHECK	2
#define HELPER_DEVICE_SHUT	3
#define HELPER_DEVICE_SCAN	4
#define HELPER_DEVICE_ACCEPT	5
#define HELPER_DEVICE_END	6
#define HELPER_DEVICE_REMOVE	7
#define HELPER_DEVICE_KEPT	8
#define HELPER_DEVICE_NAME	32

/*
 * SCREEN_SCENE: the sessions whose sources the screen's last SCENEs held,
 * by name, sent when they change.  At each end of the screen the monitor
 * counts them (mon_screen_ended).  The reply is a status alone.
 */
#define HELPER_SCENE_NAMES	256	/* MONITOR_MAX_SESSIONS */
struct helper_screen_scene {
	uint32_t	n;		/* 0 to HELPER_SCENE_NAMES */
	uint32_t	pad;
	char		name[HELPER_SCENE_NAMES][SESSION_NAME_MAX];
};
_Static_assert(sizeof(struct helper_screen_scene) ==
    8 + HELPER_SCENE_NAMES * SESSION_NAME_MAX,
    "helper_screen_scene is packed");

/*
 * TM_STATUS: the body a session's name (helper_tm_ask: NUL-terminated,
 * every byte after it zero, a name session_name_valid takes), the reply a
 * status, then this, of that session's home.  home 0: the session has no
 * home image, and nothing else is filled.  on and its source, the store's
 * size and free bytes and its room (mon_points.h POINTS_ROOM_*), the
 * bytes the home image takes, the free bytes read an hour apart (nfree of
 * them, oldest first, since this boot), the last point child's result
 * (POINTS_* + 1; 0 none this boot), the place as DISK_STATUS has it, the
 * keep set's count after a week (the worst case's K), and the points'
 * hours, newest first, as the monitor last found them.  Then a place made
 * in F11: the job's state and its words; the USB disks the box admitted,
 * each its device number, size and name, which F11 offers when there is
 * no place; and the bytes only the anchor holds (the place's next copy's
 * base, mon_points.h points_unshared), as the hour's look last found
 * them, 0 none.  Then the last mount or unmount (TM_SET's OPEN, CLOSE):
 * under way, done or refused, with its words; and for each of hours,
 * whether its point is mounted in the session and the bytes its file
 * takes on disk.  Then the last n or c (TM_SET's TAKE, CONSOLIDATE):
 * which, under way, done or refused; a take's end (POINTS_* + 1) and its
 * time (taken, or the newest point it matched); a consolidate's count of
 * points deleted.  Then a look for a path's versions (TM_SET's LOOK): its
 * state, the points looked at of how many, its words when refused, and
 * when done the versions, newest first: each point where the path
 * changed, its hour, its kind there (HELPER_TM_KIND_*, 0 not there), its
 * size, what came of it from the version before it (HELPER_TM_WHAT_*),
 * and for a directory the names added, gone and changed in it.
 */
#define HELPER_TM_SRC_CONF	0	/* dom0.conf's points line */
#define HELPER_TM_SRC_F11	1	/* set in F11 */
#define HELPER_TM_FREES		24
#define HELPER_TM_POINTS	512	/* POINTS_MAX */
#define HELPER_TM_DISKS		8	/* MONITOR_PLACE_DISKS */
#define HELPER_TM_MAKE_NONE	0
#define HELPER_TM_MAKE_RUNNING	1
#define HELPER_TM_MAKE_DONE	2
#define HELPER_TM_MAKE_REFUSED	3
#define HELPER_TM_OPEN_NONE	0
#define HELPER_TM_OPEN_RUNNING	1	/* a mount or an unmount */
#define HELPER_TM_OPEN_DONE	2
#define HELPER_TM_OPEN_REFUSED	3
#define HELPER_TM_WHAT_CHANGED	1
#define HELPER_TM_WHAT_ADDED	2	/* not in the point before it */
#define HELPER_TM_WHAT_GONE	3	/* not in this point */
#define HELPER_TM_WHAT_OLDEST	4	/* there in the oldest point */
struct helper_tm_version {
	int64_t		hour;
	uint64_t	size;
	uint32_t	kind;		/* HELPER_TM_KIND_*, 0 not there */
	uint32_t	what;		/* HELPER_TM_WHAT_* */
	uint32_t	added, gone, changed;	/* a directory's names */
	uint32_t	pad;
};
struct helper_tm_disk {
	uint64_t	dev;
	uint64_t	bytes;
	char		name[16];	/* sd*, NUL-terminated */
};
struct helper_tm_ask {
	char		session[SESSION_NAME_MAX];
	uint32_t	share;		/* 1: the share's points */
	uint32_t	pad;
};
struct helper_tm_status {
	uint32_t			home;
	uint32_t			on;
	uint32_t			src;	/* HELPER_TM_SRC_* */
	uint32_t			room;	/* POINTS_ROOM_* */
	uint64_t			store_size;
	uint64_t			store_free;
	uint64_t			home_bytes;
	uint32_t			nfree;	/* <= HELPER_TM_FREES */
	uint32_t			last;	/* POINTS_* + 1, 0 none */
	uint64_t			frees[HELPER_TM_FREES];
	struct helper_disk_place	place;
	uint32_t			keep_week;
	uint32_t			npoints; /* <= HELPER_TM_POINTS */
	int64_t				hours[HELPER_TM_POINTS];
	uint32_t			make;	/* HELPER_TM_MAKE_* */
	uint32_t			ndisks;	/* <= HELPER_TM_DISKS */
	char				make_why[160];
	struct helper_tm_disk		disks[HELPER_TM_DISKS];
	uint64_t			anchor_bytes;
	uint32_t			open;	/* HELPER_TM_OPEN_* */
	uint32_t			pad2;
	char				open_why[96];
	uint8_t				mounted[HELPER_TM_POINTS];
	uint64_t			bytes[HELPER_TM_POINTS];
	uint32_t			now;	/* HELPER_TM_MAKE_* */
	uint32_t			now_mode; /* TAKE, CONSOLIDATE */
	uint32_t			now_code; /* a take's POINTS_* + 1 */
	uint32_t			now_count; /* deleted */
	int64_t				now_time;
	uint32_t			share_there; /* the world has a share */
	uint32_t			vm;	/* a VM's disk: no open, no look */
	uint32_t			newest_qz; /* its newest's POINTS_QZ_* */
	uint32_t			pad3;
	uint32_t			look;	/* HELPER_TM_OPEN_* */
	uint32_t			look_done, look_of;
	uint32_t			nversions; /* <= HELPER_TM_POINTS */
	char				look_why[96];
	struct helper_tm_version	versions[HELPER_TM_POINTS];
};
_Static_assert(sizeof(struct helper_tm_version) == 40,
    "helper_tm_version is packed");
_Static_assert(sizeof(struct helper_tm_status) ==
    48 + 8 * HELPER_TM_FREES + sizeof(struct helper_disk_place) + 8 +
    8 * HELPER_TM_POINTS + 8 + 160 +
    32 * HELPER_TM_DISKS + 8 + 8 + 96 + 9 * HELPER_TM_POINTS + 24 + 8 + 8 +
    16 +
    96 + 40 * HELPER_TM_POINTS, "helper_tm_status is packed");

/*
 * TM_SET, for session (as TM_STATUS's): its points on, off, every one
 * deleted (count the points the question showed: the delete only while
 * that is still the count), a USB disk made its place (dev its device
 * number), its point of hour mounted in it at /points/<hour> (the
 * share's at /points/share/<hour>), that one unmounted, a point taken
 * now (TAKE) or the points thinned now (CONSOLIDATE), or a look for
 * path's versions (relative, beneath the point as TM_LIST's;
 * NUL-terminated, every byte after it zero), its end in TM_STATUS.
 * Off, a delete and a place carry the screen's password
 * (HELPER_TM_ASKS): pass, passlen its length, every byte after it zero.
 * Every field the mode does not use zero.  The reply a status, an error
 * string the reason when refused ("busy", the count moved, the password
 * wrong); a place's job then runs, its end in TM_STATUS.  Both sides
 * wipe pass.
 */
#define HELPER_TM_ON		1
#define HELPER_TM_OFF		2
#define HELPER_TM_DELETE	3
#define HELPER_TM_PLACE		4
#define HELPER_TM_OPEN		5	/* m: hour's point mounted */
#define HELPER_TM_CLOSE		6	/* u: hour's point unmounted */
#define HELPER_TM_LOOK		7	/* path's versions, every point */
#define HELPER_TM_TAKE		8	/* n: a point now */
#define HELPER_TM_CONSOLIDATE	9	/* c: the thinning now */
/* The modes that carry the screen's password. */
#define HELPER_TM_ASKS(m)	((m) == HELPER_TM_OFF || \
				 (m) == HELPER_TM_DELETE || \
				 (m) == HELPER_TM_PLACE)
/* A password's field, TM_SET's and GPU_APPROVE's: its NUL, whole words. */
#define HELPER_PASS		(KEYS_SCREEN_PASS_MAX + 8)
struct helper_tm_set {
	char		session[SESSION_NAME_MAX];
	uint32_t	mode;		/* HELPER_TM_* */
	uint32_t	count;		/* DELETE's */
	uint64_t	dev;		/* PLACE's */
	int64_t		hour;		/* OPEN's, CLOSE's: a point's, UTC */
	char		path[PATH_MAX];	/* LOOK's */
	uint32_t	passlen;	/* 1 to KEYS_SCREEN_PASS_MAX */
	uint32_t	share;		/* 1: the world's share */
	char		pass[HELPER_PASS];
};
_Static_assert(sizeof(struct helper_tm_set) == SESSION_NAME_MAX + 32 +
    PATH_MAX + HELPER_PASS,
    "helper_tm_set is packed");

/*
 * DISK_ADD: the whole disk name, its seq as
 * DISK_STATUS gave it (a disk come in under that name since is not it),
 * one DISK_STATUS says may be: kind HELPER_ADD_SPACE, added to swmdata
 * for good; HELPER_ADD_HOT, erased and tagged a hot-plug disk of this
 * world's (one DISK_STATUS says is HELPER_HOT_OTHER); with the screen's
 * password: pass, passlen its length, every byte after it zero; name
 * NUL-terminated, every byte after it zero.  The reply a status, or an
 * error string when refused (the password wrong, the disk not one that
 * may be added, an add under way); the add then runs, its end in
 * DISK_STATUS's add.  Both sides wipe pass.
 */
struct helper_disk_add {
	char		name[HELPER_DEV_NAME];
	uint64_t	seq;		/* DISK_STATUS's, of that disk */
	uint32_t	passlen;	/* 1 to KEYS_SCREEN_PASS_MAX */
	uint32_t	kind;		/* HELPER_ADD_SPACE, HELPER_ADD_HOT */
	char		pass[HELPER_PASS];
};
#define HELPER_ADD_SPACE	0
#define HELPER_ADD_HOT		1
_Static_assert(sizeof(struct helper_disk_add) == HELPER_DEV_NAME + 16 +
    HELPER_PASS, "helper_disk_add is packed");

/*
 * DISK_GIVE: op HELPER_GIVE, the whole disk name of diskseq seq
 * (DISK_STATUS's) given to the running VM session session, raw when not
 * ours, through its crypt when this world's; HELPER_EJECT, the disk let
 * go by the session that has it (its PID 1 first, session F6's word for
 * who has it), or given to none: then it is safe to remove, and no
 * device is deleted.  Strings NUL-terminated, every byte after zero.
 * The reply a status, or the words why not.
 */
#define HELPER_GIVE		1
#define HELPER_EJECT		2
struct helper_disk_give {
	char		name[HELPER_DEV_NAME];
	uint64_t	seq;
	char		session[SESSION_NAME_MAX];
	uint32_t	op;		/* HELPER_GIVE, HELPER_EJECT */
	uint32_t	pad;
};
_Static_assert(sizeof(struct helper_disk_give) == HELPER_DEV_NAME + 16 +
    SESSION_NAME_MAX, "helper_disk_give is packed");

/*
 * TM_LIST: a page of the directory path beneath the point of hour mounted
 * in session's namespace (TM_SET's OPEN).  The body: the session as
 * TM_STATUS's, the page's first row, the point's hour, and the path,
 * relative, NUL-terminated, every byte after it zero, no empty part, no
 * "." or ".."; "" the point's top.  The reply a status, then count (the
 * directory's rows) and n rows from off, directories first, each by name:
 * its kind, size and modify time, the name NUL-terminated; or reading 1
 * and no rows: the monitor's child reads the page, and F11 asks again
 * each tick until it is there.  Refused, an error string: that point not
 * mounted, no such directory, the child did not answer.
 */
#define HELPER_TM_ROWS		32
#define HELPER_TM_KIND_FILE	1
#define HELPER_TM_KIND_DIR	2
#define HELPER_TM_KIND_LINK	3
#define HELPER_TM_KIND_OTHER	4
struct helper_tm_list {
	char		session[SESSION_NAME_MAX];
	uint32_t	off;
	uint32_t	share;		/* 1: the share's point of hour */
	int64_t		hour;		/* the point's, a mounted one */
	char		path[PATH_MAX];
};
struct helper_tm_row {
	char		name[NAME_MAX + 1];
	uint32_t	kind;		/* HELPER_TM_KIND_* */
	uint32_t	pad;
	uint64_t	size;
	int64_t		mtime;
};
struct helper_tm_rows {
	uint32_t		count;
	uint32_t		n;	/* <= HELPER_TM_ROWS */
	uint32_t		reading;	/* 1: not yet, ask again */
	uint32_t		pad;
	struct helper_tm_row	row[HELPER_TM_ROWS];
};
_Static_assert(sizeof(struct helper_tm_list) == SESSION_NAME_MAX + 16 +
    PATH_MAX, "helper_tm_list is packed");
_Static_assert(sizeof(struct helper_tm_row) == NAME_MAX + 1 + 24,
    "helper_tm_row is packed");
_Static_assert(sizeof(struct helper_tm_rows) == 16 + HELPER_TM_ROWS *
    sizeof(struct helper_tm_row), "helper_tm_rows is packed");

/*
 * SETTINGS: F12's, the world's, in its place record.  GET reads them; SET
 * writes s, checked whole (keys_settings_ok, zero zero), its rename the
 * commit, before the answer.  The reply a status then a helper_settings,
 * mode the request's and s the record's after it; refused, an error
 * string ("the record does not open", "a request F12 does not make").
 * The monitor logs no value.
 */
#define HELPER_SETTINGS_GET	1
#define HELPER_SETTINGS_SET	2
struct helper_settings {
	uint32_t		mode;	/* HELPER_SETTINGS_* */
	uint32_t		zero;
	struct keys_settings	s;
};
_Static_assert(sizeof(struct helper_settings) == 20,
    "helper_settings is packed");

/*
 * WIFI: the world's networks, in its place record (keys.h, KEYS_WIFI_SLOTS).
 * CHOOSE: scan, the net VM's last (net_relay), against the list; the reply's
 * join is the one network to join and its key (mon_wifi_choose), or NONE; no
 * names; net's SSID, 0 to 32 bytes (0 none), F5's pick, joined first when
 * the list names it and the scan offers it or it is hidden, net's other
 * fields zeros.  ADD: net, an SSID, a passphrase and whether hidden,
 * F5's, into the slot of its SSID or the first free, written before the
 * answer.  FORGET: net's SSID removed.  LIST: the reply's names, each
 * slot's SSID and flags, no passphrase.  The reply a status then this,
 * mode the request's; refused, an error ("the record does not open",
 * "no slot free", "a request F5 does not make").  The monitor logs no
 * SSID, scan or key; each side wipes this once it is done with it.
 */
#define HELPER_WIFI_CHOOSE	1
#define HELPER_WIFI_ADD		2
#define HELPER_WIFI_FORGET	3
#define HELPER_WIFI_LIST	4
struct helper_wifi_name {
	uint8_t		ssid[KEYS_WIFI_SSID_MAX];
	uint8_t		ssid_len;	/* 0: the slot is empty */
	uint8_t		flags;		/* KEYS_WIFI_HIDDEN, KEYS_WIFI_SAE */
	uint8_t		pad[6];
};
struct helper_wifi {
	uint32_t		 mode;	/* HELPER_WIFI_* */
	uint32_t		 zero;
	struct bus_net_wifi_scan	 scan;	/* CHOOSE's */
	struct keys_wifi	 net;	/* ADD's; FORGET's, CHOOSE's SSID */
	struct bus_net_wifi_join	 join;	/* CHOOSE's answer */
	struct helper_wifi_name	 names[KEYS_WIFI_SLOTS];	/* LIST's */
};

struct helper_device {
	uint32_t		mode;	/* HELPER_DEVICE_* */
	uint32_t		id;	/* ACCEPT's vendor << 16 | product */
	char			name[HELPER_DEVICE_NAME];	/* NUL-terminated */
	struct bus_dev_usb	vm;	/* dev.vm's device; port "": none */
};
_Static_assert(sizeof(struct helper_device) ==
    8 + HELPER_DEVICE_NAME + sizeof(struct bus_dev_usb),
    "helper_device is packed");

/*
 * DEVVM_UPLINK: dev.vm's uplink, its port on the switch only while the
 * owner's consent stands and the adapter it names is the one device of
 * dev.vm's let in.  LET_IN, the compositor's, each time its table or
 * its adapter's speed changes: n, the devices authorized, dev the one
 * when n is 1, and mbps the speed dev.vm says (DEV_LINK's, 0 unknown),
 * its port's rate; mbps 0 in every other mode.
 * GET, F9's.  CONSENT: dev the adapter F9 showed, still the one let in,
 * recorded on swmdata under the screen's password pass, both sides
 * wiping it.  REVOKE: the record removed.  The reply a status then this:
 * consent 1 while it stands, dev its adapter's ids alone; open 1 while
 * the port is the switch's, held till the net VM drops it too; no pass.
 * n, mbps and pass are 0 in every mode but their own.  Refused, an
 * error's words.
 */
#define HELPER_UPLINK_LET_IN	1
#define HELPER_UPLINK_GET	2
#define HELPER_UPLINK_CONSENT	3
#define HELPER_UPLINK_REVOKE	4
struct helper_devvm_uplink {
	uint32_t		mode;	/* HELPER_UPLINK_* */
	uint32_t		n;	/* LET_IN's */
	uint32_t		consent;
	uint32_t		open;
	uint32_t		mbps;	/* LET_IN's */
	uint32_t		zero;
	struct bus_dev_usb	dev;
	char			pass[HELPER_PASS];
};
_Static_assert(sizeof(struct helper_devvm_uplink) ==
    24 + sizeof(struct bus_dev_usb) + HELPER_PASS,
    "helper_devvm_uplink is packed");

/*
 * SENSOR_STATUS (the dom0's F8 panel): the body, helper_sensor_req: f8 1
 * while F8 is open, so the reader reads the batteries' draw, each
 * MONITOR_SENSOR_MS, as F8 shows them; the reply is a helper_resp (status 0,
 * no fd, no error) then this, zeroed and filled: every reading the kernel
 * has, each hwmon's fanN_input, tempN_input, inN_input, currN_input and
 * powerN_input, as the monitor read them on its last pass (each
 * MONITOR_SENSOR_MS), in the hwmons' order, then the kinds', then the
 * channels'.  Then the CPU's power, RAPL's: its hwmon
 * HELPER_SENSOR_POWERCAP, a power reading each powercap zone,
 * intel-rapl:N then its intel-rapl:N:M, chan their order, name the
 * zone's (package-0, core, uncore, psys, dram).  value is the
 * hwmon's own unit (rpm, millidegrees C, mV, mA, uW),
 * HELPER_SENSOR_UNREAD where the read failed (a rapl zone's first pass),
 * or HELPER_SENSOR_ASLEEP where its device is runtime-suspended and was
 * not read.  Then the batteries, p, from the battery reader's last pass:
 * the fullest system battery's percent and whether one drains (the
 * monitor's battery poll), the first's percent, status, and, while F8
 * is open, its draw and time left; full, pct, mw and min -1, none
 * read, till its first pass.  The monitor's reader children read them
 * (privsep.c, monitor_sense): one the hwmons and RAPL, one the
 * batteries; the monitor hands on the last record of each.
 * helper_sensor_status_ok refuses an n past HELPER_SENSORS, a kind past
 * the last or a percent past 100, and makes each name and the status
 * NUL-terminated: the monitor's check of its readers' records, the
 * compositor's of the monitor's.
 */
#define HELPER_SENSORS		128
#define HELPER_SENSOR_NAME	32
#define HELPER_SENSOR_UNREAD	INT64_MIN	/* value: its read failed */
#define HELPER_SENSOR_ASLEEP	(INT64_MIN + 1)	/* value: its device asleep */
#define HELPER_SENSOR_POWERCAP	UINT32_MAX	/* hwmon: a RAPL zone */

#define HELPER_SENSOR_FAN	0	/* fanN_input, rpm */
#define HELPER_SENSOR_TEMP	1	/* tempN_input, millidegrees C */
#define HELPER_SENSOR_IN	2	/* inN_input, mV */
#define HELPER_SENSOR_CURR	3	/* currN_input, mA */
#define HELPER_SENSOR_POWER	4	/* powerN_input, uW */
#define HELPER_SENSOR_KINDS	5

struct helper_sensor {
	char		name[HELPER_SENSOR_NAME];	/* hwmon's, zone's */
	uint32_t	hwmon;			/* N of hwmonN, or POWERCAP */
	uint32_t	kind;			/* HELPER_SENSOR_FAN ... */
	uint32_t	chan;			/* N of its file's name */
	uint32_t	pad;			/* 0 */
	int64_t		value;			/* or HELPER_SENSOR_UNREAD */
};
#define HELPER_POWER_STATUS	16
struct helper_power {
	int32_t		full;		/* the fullest system battery's %, -1 */
	uint32_t	drain;		/* 1: one discharges, or AC is offline */
	int32_t		pct;		/* the first system battery's %, -1 */
	uint32_t	pad;		/* 0 */
	int64_t		mw;		/* its draw in mW, or -1 */
	int64_t		min;		/* its minutes to empty or full, or -1 */
	char		status[HELPER_POWER_STATUS];	/* its status */
};
struct helper_sensor_status {
	uint32_t		n;		/* <= HELPER_SENSORS */
	uint32_t		pad;		/* 0 */
	struct helper_sensor	s[HELPER_SENSORS];
	struct helper_power	p;
};
_Static_assert(sizeof(struct helper_sensor) == HELPER_SENSOR_NAME + 24,
    "helper_sensor is packed");
_Static_assert(sizeof(struct helper_power) == 32 + HELPER_POWER_STATUS,
    "helper_power is packed");
_Static_assert(sizeof(struct helper_sensor_status) ==
    8 + HELPER_SENSORS * sizeof(struct helper_sensor) +
    sizeof(struct helper_power), "helper_sensor_status is packed");
struct helper_sensor_req {
	uint32_t	f8;		/* 1: F8 is open */
};
_Static_assert(sizeof(struct helper_sensor_req) == 4,
    "helper_sensor_req is packed");

/*
 * FW_STATUS (the dom0's F8 panel, F9 and F1's About): no request body; the
 * reply is a helper_resp (status 0, no fd, no error) then this, zeroed
 * and filled: each firmware the machine runs that says its version, as
 * the monitor read it at most MONITOR_FW_MS ago -- the BIOS, the EC, the
 * CPU's microcode, the ME, the AMD PSP and its TEE, each UEFI capsule
 * (ESRT), each NVMe and disk, each Thunderbolt router, a GPU's blobs
 * (amdgpu's sysfs; i915's and xe's from the kernel's own log lines).
 * what names it ("bios", "nvme0", "i915 GuC"), ver is its version, about
 * is the rest (a model, a file, a GUID).  The compositor refuses an n
 * past HELPER_FWS or an empty what, and makes each string NUL-terminated.
 */
#define HELPER_FWS		24
#define HELPER_FW_WHAT		16
#define HELPER_FW_VER		40
#define HELPER_FW_ABOUT		40

struct helper_fw {
	char		what[HELPER_FW_WHAT];
	char		ver[HELPER_FW_VER];
	char		about[HELPER_FW_ABOUT];
};
struct helper_fw_status {
	uint32_t		n;		/* <= HELPER_FWS */
	uint32_t		pad;		/* 0 */
	struct helper_fw	f[HELPER_FWS];
};
_Static_assert(sizeof(struct helper_fw) ==
    HELPER_FW_WHAT + HELPER_FW_VER + HELPER_FW_ABOUT, "helper_fw is packed");
_Static_assert(sizeof(struct helper_fw_status) ==
    8 + HELPER_FWS * sizeof(struct helper_fw),
    "helper_fw_status is packed");

/*
 * GPU_STATUS (F9): no request body; the reply is a helper_resp (status 0,
 * no fd, no error) then this, the monitor's box (lib/libsession/gpu.h),
 * the one way the gate's results leave the monitor.  Codes, not words:
 * the compositor turns them into words from gpu.c's table, and refuses
 * the whole reply when a code is out of range (gpu_status_check).  row[]
 * is each path's row, an index into gpu_rows, for native context, the
 * gfx VM (Venus) and VFIO; paths is the set of paths some VM could get on
 * the GPU.
 */
#define HELPER_GPUS		16	/* gpu.h DEV_MAX: every GPU kept */
#define HELPER_GPU_PATHS	3	/* row[]: NCTX, GFXVM, VFIO */
#define HELPER_GPU_ADDR		16
#define HELPER_GPU_DRV		16
#define HELPER_GPU_USER		32	/* gpu_rom.h GPU_ROM_SESSION */
#define GPU_ROW_NONE		0xffff
#define HELPER_GPU_MORE		0xffff	/* more's bound: a count, not a size */
/* ats: the ATS capability; enabled (ATS Control); config not read. */
#define HELPER_ATS_CAP		0x0001
#define HELPER_ATS_ON		0x0002
#define HELPER_ATS_UNREAD	0x0004

struct helper_gpu {
	char		addr[HELPER_GPU_ADDR];	/* dddd:bb:dd.f */
	uint16_t	vendor, device;
	uint8_t		where;		/* GPU_EXTERNAL ... GPU_USB */
	uint8_t		held;		/* read back: 0 or 1 */
	uint8_t		first;		/* 0, 1-8, GPU_GATE_NOT_RUN */
	uint8_t		paths;		/* GPU_NCTX | GPU_GFXVM | GPU_VFIO */
	uint16_t	row[HELPER_GPU_PATHS];	/* or GPU_ROW_NONE */
	uint16_t	fails;		/* bit N: check N failed */
	uint16_t	unproven;	/* bit N: check N not proven */
	uint16_t	ats;		/* HELPER_ATS_*, the GPU's own */
	char		drv[HELPER_GPU_DRV];	/* "" for none */
	uint8_t		cls;		/* gpu.h GPU_CLASS_*, F9's word */
	/*
	 * A network function's HELPER_NET_UPLINK_* (gpu.h dev_net_state):
	 * MEASURING, HELD in the net VM's trunk, else why not; 0 for any
	 * other.  wifi: 1 for each network function not wired, F9's "wifi".
	 * usb: an xHCI's HELPER_USB_*, its place; 0 for any other.
	 */
	uint8_t		net;
	uint8_t		wifi;
	uint8_t		usb;
	/*
	 * Its hand-off: gpu.h GPU_HAND_* and GPU_HELD_*, the check a hold
	 * names, the ROM's source (gpu_rom.h GPU_ROM_SRC_*), the last
	 * probe's proven and refused checks, the ROM's watched length and
	 * its region's size in KiB, and the guest it was last given to,
	 * NUL'd.
	 */
	uint8_t		hand;
	uint8_t		hand_why;
	uint8_t		hand_check;
	uint8_t		rom_src;
	uint16_t	proven;
	uint16_t	refused;
	uint32_t	rom_kib;
	uint32_t	bar_kib;
	char		user[HELPER_GPU_USER];
};
/*
 * This boot's GPU hangs, for F9: the counts by owner, the records lost,
 * the full resets, the last HELPER_HANGS_LAST hangs, and the shared
 * paths' state with its reason.
 */
#define HELPER_HANGS_LAST	8
#define HELPER_HANG_NAME	64	/* session.h SESSION_NAME_MAX */
#define HELPER_HANG_WHY		96
/* shared: the shared paths are ... */
#define HELPER_SHARED_ON	0	/* on */
#define HELPER_SHARED_BOX	1	/* off by the box's gate: why */
#define HELPER_SHARED_TRIP	2	/* off by three hangs of no VM */
#define HELPER_SHARED_WEDGE	3	/* off by a wedge */
/* kind: whose a hang was, mon_hang.h's enum mon_hang_who. */
#define HELPER_HANG_NOONE	0
#define HELPER_HANG_VM		1
#define HELPER_HANG_CONTAINER	2
#define HELPER_HANG_DOM0	3

struct helper_gpu_hang {
	uint64_t	usec;		/* its first record's kernel time */
	uint32_t	kind;		/* HELPER_HANG_* */
	uint32_t	pad;		/* 0 */
	char		name[HELPER_HANG_NAME];	/* a session's, or "" */
};
struct helper_gpu_hangs {
	uint32_t		count[4];	/* by HELPER_HANG_* */
	uint32_t		lost;		/* reads that lost records */
	uint32_t		full;		/* full resets (F) */
	uint32_t		shared;		/* HELPER_SHARED_* */
	uint32_t		nlast;		/* <= HELPER_HANGS_LAST */
	char			why[HELPER_HANG_WHY];	/* the gate's */
	/* The last hangs, the newest first. */
	struct helper_gpu_hang	last[HELPER_HANGS_LAST];
};
_Static_assert(sizeof(struct helper_gpu_hang) == 80,
    "helper_gpu_hang is packed");
_Static_assert(sizeof(struct helper_gpu_hangs) ==
    32 + HELPER_HANG_WHY + HELPER_HANGS_LAST * 80,
    "helper_gpu_hangs is packed");

/*
 * GPU_APPROVE (F9): the held GPU at addr, its ROM as its last probe read
 * it, recorded as approved.  vendor and device are the card F9 showed:
 * another card at addr is refused (OTHER).  pass the screen's password,
 * NUL-terminated, checked last under the lock screen's backoff (PASS,
 * WAIT); both sides wipe it.  The reply is a helper_resp whose status is
 * 0, approved, or the refusal, one of HELPER_APPROVE_*; gpu.c has their
 * words.
 */
struct helper_gpu_approve {
	char		addr[HELPER_GPU_ADDR];	/* dddd:bb:dd.f, NUL'd */
	uint16_t	vendor, device;
	char		pass[HELPER_PASS];
};
_Static_assert(sizeof(struct helper_gpu_approve) == HELPER_GPU_ADDR + 4 +
    HELPER_PASS, "helper_gpu_approve is packed");
#define HELPER_APPROVE_OK	0
#define HELPER_APPROVE_NONE	1	/* no such GPU */
#define HELPER_APPROVE_NOT_ROM	2	/* not held for its ROM */
#define HELPER_APPROVE_AFTER_VM	3	/* changed after a guest: power off */
#define HELPER_APPROVE_NO_WORLD	4	/* no world's master, no swmdata */
#define HELPER_APPROVE_WRITE	5	/* the record not written */
#define HELPER_APPROVE_OTHER	6	/* another card at addr now */
#define HELPER_APPROVE_PASS	7	/* the password wrong */
#define HELPER_APPROVE_WAIT	8	/* in the wait a wrong one opened */
#define HELPER_APPROVE_MAX	8

/*
 * GPU_ROMS (F9): every ROM record of the world's on swmdata, each as F9
 * approved it, by address, then each NIC measured on this box and
 * approved in F5 (HELPER_ROM_KIND_NIC); GPUs no longer in the box among
 * them; each one's how, approved on the box or at install.  The
 * reply's status says why there is none; F9 finds which are in the box
 * by GPU_STATUS.
 */
#define HELPER_GPU_ROMS		16
struct helper_gpu_rom {
	char		addr[HELPER_GPU_ADDR];	/* dddd:bb:dd.f, NUL'd */
	uint32_t	vendor, device, subvendor, subdevice;
	uint32_t	src;		/* gpu_rom.h GPU_ROM_SRC_* */
	uint32_t	kind;		/* HELPER_ROM_KIND_* */
	uint32_t	how;		/* gpu_rom.h GPU_ROM_HOW_* */
	uint32_t	pad;		/* 0 */
	uint64_t	len, watched;	/* bytes read, bytes the walk covers */
	uint64_t	when;		/* the approval, s since 1970 */
	uint8_t		sha[32];	/* a NIC's: its net VM kernel's */
};
#define HELPER_ROM_KIND_ROM	0	/* a ROM approved in F9 */
#define HELPER_ROM_KIND_NIC	1	/* a NIC measured here: no ROM, no
					 * size, src GPU_ROM_SRC_NONE */
#define HELPER_ROMS_OK		0
#define HELPER_ROMS_NO_WORLD	1	/* no world's master, no swmdata */
#define HELPER_ROMS_UNREAD	2	/* /swmdata/gpu did not read */
#define HELPER_ROMS_MAX		2
struct helper_gpu_roms {
	uint32_t		status;	/* HELPER_ROMS_* */
	uint32_t		n;	/* <= HELPER_GPU_ROMS */
	uint32_t		more;	/* records past n */
	uint32_t		pad;	/* 0 */
	struct helper_gpu_rom	r[HELPER_GPU_ROMS];
};
_Static_assert(sizeof(struct helper_gpu_rom) == 104,
    "helper_gpu_rom is packed");
_Static_assert(sizeof(struct helper_gpu_roms) == 16 + 16 * 104,
    "helper_gpu_roms is packed");

/*
 * GPU_REVOKE (F9): the record of the GPU so named removed.  The GPU, if
 * in the box: ready, held again for want of a record; in use, held
 * when its guest ends; part way through its check, refused.  The
 * reply's status is HELPER_REVOKE_*; gpu.c has their words.
 */
struct helper_gpu_revoke {
	char		addr[HELPER_GPU_ADDR];	/* dddd:bb:dd.f, NUL'd */
	uint32_t	vendor, device, subvendor, subdevice;
	uint32_t	kind;		/* HELPER_ROM_KIND_*: which record */
};
_Static_assert(sizeof(struct helper_gpu_revoke) == HELPER_GPU_ADDR + 20,
    "helper_gpu_revoke is packed");

/*
 * NIC_MEASURE (F5): START measures the NIC at addr on this box
 * (mon_nicm_start); APPROVE records the one that passed, vendor:device as
 * F5 showed it (mon_nicm_approve).  The reply is a helper_resp whose
 * status is HELPER_NICM_*; its progress is NET_STATUS's.
 */
#define HELPER_NICM_START	1
#define HELPER_NICM_APPROVE	2
struct helper_nic_measure {
	uint32_t	act;		/* HELPER_NICM_START, _APPROVE */
	char		addr[HELPER_GPU_ADDR];	/* dddd:bb:dd.f, NUL'd */
	uint16_t	vendor, device;
};
_Static_assert(sizeof(struct helper_nic_measure) == 4 + HELPER_GPU_ADDR + 4,
    "helper_nic_measure is packed");
#define HELPER_REVOKE_OK	0
#define HELPER_REVOKE_NONE	1	/* no record of it */
#define HELPER_REVOKE_BUSY	2	/* its check is running */
#define HELPER_REVOKE_NO_WORLD	3	/* no world's master, no swmdata */
#define HELPER_REVOKE_WRITE	4	/* the record not removed */
#define HELPER_REVOKE_MAX	4

struct helper_gpu_status {
	uint32_t		n;	/* <= HELPER_GPUS */
	uint32_t		box;	/* GPU_BOX_* */
	uint32_t		more;	/* GPUs past n, <= HELPER_GPU_MORE */
	uint32_t		pad;	/* 0 */
	struct helper_gpu	g[HELPER_GPUS];
	struct helper_gpu_hangs	hangs;
};
_Static_assert(sizeof(struct helper_gpu) == 104, "helper_gpu is packed");
_Static_assert(offsetof(struct helper_gpu, vendor) == 16 &&
    offsetof(struct helper_gpu, where) == 20 &&
    offsetof(struct helper_gpu, row) == 24 &&
    offsetof(struct helper_gpu, fails) == 30 &&
    offsetof(struct helper_gpu, unproven) == 32 &&
    offsetof(struct helper_gpu, drv) == 36 &&
    offsetof(struct helper_gpu, cls) == 52 &&
    offsetof(struct helper_gpu, hand) == 56 &&
    offsetof(struct helper_gpu, proven) == 60 &&
    offsetof(struct helper_gpu, rom_kib) == 64 &&
    offsetof(struct helper_gpu, user) == 72, "helper_gpu's fields");
_Static_assert(sizeof(struct helper_gpu_status) ==
    16 + HELPER_GPUS * sizeof(struct helper_gpu) +
    sizeof(struct helper_gpu_hangs), "helper_gpu_status is packed");

/*
 * Serialize a session_config into a helper_req header + string table.
 *
 * On success, sets *hdr to the filled header and *strtab to a
 * malloc'd string table of *strtab_len bytes.  Caller must free
 * *strtab.  Returns 0 on success, -1 on error.
 */
int	helper_req_serialize(const struct session_config *cfg,
	    struct helper_req *hdr, uint8_t **strtab, size_t *strtab_len);

/*
 * Deserialize a helper_req header + string table into a session_config.
 *
 * The cfg structure is zeroed and populated from the wire data.
 * String pointers in cfg point into the strtab buffer — the caller
 * must keep strtab alive as long as cfg is used.
 *
 * Returns 0 on success, -1 on validation error (errbuf filled).
 */
int	helper_req_deserialize(const struct helper_req *hdr,
	    const uint8_t *strtab, size_t strtab_len,
	    struct session_config *cfg, char *errbuf, size_t errlen);

/* A SENSOR_STATUS record checked, its strings ended: 0, or -1 (above). */
int	helper_sensor_status_ok(struct helper_sensor_status *s);

#endif /* _SESSION_HELPER_H_ */
