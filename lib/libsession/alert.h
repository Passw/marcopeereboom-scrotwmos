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

#ifndef _SESSION_ALERT_H_
#define _SESSION_ALERT_H_

/*
 * The dom0's alerts.  A code, #DSCCEEEE in the Amiga's layout: D the dead-end
 * digit, 8 a dead end, 0 recoverable; S the subsystem, 1-F; CC the class,
 * 01-FF; EEEE the error, 0001-FFFF.  None of S, CC and EEEE is 0, so no code
 * is 0.  An alert's id is its code and the object it is about,
 * #DSCCEEEE.OOOOOOOO.  One table gives each code two lines: what
 * happened and what to do, there.  scrotwmos(7) carries the
 * same table; test_alert holds the two together.  The monitor raises
 * a dead end on the sync channel and the rest on the async pair -- the
 * net VM's end among them -- the compositor its refused spawns; the
 * guru's band shows them (wl_guru.c).
 */

#include <stddef.h>
#include <stdint.h>

#define ALERT_DEAD		0x80000000U
#define ALERT_CODE(dead, sub, cls, err)					\
	(((dead) ? ALERT_DEAD : 0U) | ((uint32_t)(sub) << 24) |		\
	((uint32_t)(cls) << 16) | (uint32_t)(err))
/* A code's subsystem, its S. */
#define ALERT_SUB(code)		(((code) >> 24) & 0x7f)
/* A code's class, its CC. */
#define ALERT_CLASS(code)	(((code) >> 16) & 0xff)

/* Subsystems. */
#define ALERT_S_DISK		1	/* the monitor: the world's disks */
#define ALERT_S_SESSION		2	/* the monitor: a session ended */
#define ALERT_S_SPAWN		3	/* the compositor: a spawn refused */
#define ALERT_S_ALERT		4	/* the alerts themselves */
#define ALERT_S_NET		5	/* the monitor: the net VM (stage 4) */
#define ALERT_S_POWER		6	/* sleep; the monitor: the battery */
#define ALERT_S_DOM0		7	/* the monitor: the compositor */
#define ALERT_S_GPU		8	/* the monitor: GPUs, and VMs' GPUs */

/* swmdata, the one dead end: nothing of the world can start. */
#define ALERT_SWMDATA_TWO	ALERT_CODE(1, ALERT_S_DISK, 1, 1)
#define ALERT_SWMDATA_NONE	ALERT_CODE(1, ALERT_S_DISK, 1, 2)
#define ALERT_SWMDATA_KEY	ALERT_CODE(1, ALERT_S_DISK, 1, 3)
#define ALERT_SWMDATA_OPEN	ALERT_CODE(1, ALERT_S_DISK, 1, 4)
/* Another fstab line the dom0 did not mount. */
#define ALERT_DISK_LINE		ALERT_CODE(0, ALERT_S_DISK, 2, 1)
/* A session's end: all recoverable. */
#define ALERT_END_HOSTILE	ALERT_CODE(0, ALERT_S_SESSION, 1, 2)
#define ALERT_END_CRASH		ALERT_CODE(0, ALERT_S_SESSION, 1, 3)
#define ALERT_END_REBOOT	ALERT_CODE(0, ALERT_S_SESSION, 1, 4)
#define ALERT_END_FILTER	ALERT_CODE(0, ALERT_S_SESSION, 1, 5)
#define ALERT_END_FAILED	ALERT_CODE(0, ALERT_S_SESSION, 2, 1)
#define ALERT_END_KILLED	ALERT_CODE(0, ALERT_S_SESSION, 2, 2)
/* Killed by its cgroup, out of memory at its memory.max (memory.events). */
#define ALERT_END_OOM		ALERT_CODE(0, ALERT_S_SESSION, 2, 3)
/* Ended by F5's approval of a NIC, to start again on it: one a session. */
#define ALERT_END_UPLINK	ALERT_CODE(0, ALERT_S_SESSION, 2, 4)
/* A session that did not start at boot: the compositor's, no object. */
#define ALERT_START_FAILED	ALERT_CODE(0, ALERT_S_SESSION, 3, 1)
/*
 * A session sent three frame buffers dom0 refused (one of the checks at
 * BUF_ADD, doc/design-containers-gpu.md), a container or a VM, whose
 * vmm-gfx's replies count too (doc/design-vm-frames.md), or kept more of
 * the buffers dom0 gave it than it may (doc/design-dom0-buffers.md): it
 * copies its frames from then on.  An honest session never does.
 */
#define ALERT_BUF_REFUSED	ALERT_CODE(0, ALERT_S_SESSION, 4, 1)
/*
 * dom0 could not make a session's frame buffers (out of GPU memory,
 * doc/design-dom0-buffers.md): that session copies until the screen
 * changes.
 */
#define ALERT_BUF_NOMEM		ALERT_CODE(0, ALERT_S_SESSION, 4, 2)
/* A spawn the compositor refused. */
#define ALERT_SPAWN_NOSESSION	ALERT_CODE(0, ALERT_S_SPAWN, 1, 1)
#define ALERT_SPAWN_NODAEMON	ALERT_CODE(0, ALERT_S_SPAWN, 1, 2)
#define ALERT_SPAWN_DOM0	ALERT_CODE(0, ALERT_S_SPAWN, 1, 3)
/*
 * Alerts dropped on the way, by the monitor or the compositor.  Its
 * object is not a session's but the most severe code lost (alert_rank),
 * never ALERT_OBJ_NONE, whichever raises it.
 */
#define ALERT_LOST		ALERT_CODE(0, ALERT_S_ALERT, 1, 1)
/*
 * The net VM's end: the monitor starts it again, so each is
 * recoverable.  Its own ends, as a VM session's are told apart; one the
 * monitor killed it for, the reason in its 'trunk:' line; and its
 * restarts at the longest wait.  Name ".", object ALERT_OBJ_NONE.
 */
#define ALERT_NET_HOSTILE	ALERT_CODE(0, ALERT_S_NET, 1, 2)
#define ALERT_NET_CRASH		ALERT_CODE(0, ALERT_S_NET, 1, 3)
#define ALERT_NET_REBOOT	ALERT_CODE(0, ALERT_S_NET, 1, 4)
#define ALERT_NET_FILTER	ALERT_CODE(0, ALERT_S_NET, 1, 5)
#define ALERT_NET_FAILED	ALERT_CODE(0, ALERT_S_NET, 2, 1)
#define ALERT_NET_KILLED	ALERT_CODE(0, ALERT_S_NET, 2, 2)
#define ALERT_NET_STOPPED	ALERT_CODE(0, ALERT_S_NET, 2, 3)
#define ALERT_NET_OOM		ALERT_CODE(0, ALERT_S_NET, 2, 4)
#define ALERT_NET_KILL		ALERT_CODE(0, ALERT_S_NET, 3, 1)
#define ALERT_NET_BACKOFF	ALERT_CODE(0, ALERT_S_NET, 4, 1)
/*
 * No PCI NIC goes to the net VM at power-on, and why, of the NIC that came
 * furthest (HELPER_NET_UPLINK_*, monitor_uplink_why): none in the box, it
 * shares its IOMMU group, it is in none, its group alone but not held, this
 * release has no row for it, its row refuses it as unsafe (excluded),
 * its row says the kernel cannot pass it (impossible), its row is not
 * measured (unmeasured, deferred), or it failed the gate.  A ROM to
 * approve raises the GPU's own alert.  Name ".", object ALERT_OBJ_NONE.
 */
#define ALERT_NET_NO_NIC	ALERT_CODE(0, ALERT_S_NET, 5, 1)
#define ALERT_NET_NIC_GROUP	ALERT_CODE(0, ALERT_S_NET, 5, 2)
#define ALERT_NET_NIC_UNLISTED	ALERT_CODE(0, ALERT_S_NET, 5, 3)
#define ALERT_NET_NIC_REFUSED	ALERT_CODE(0, ALERT_S_NET, 5, 4)
#define ALERT_NET_NIC_GATE	ALERT_CODE(0, ALERT_S_NET, 5, 5)
#define ALERT_NET_NIC_UNMEASURED ALERT_CODE(0, ALERT_S_NET, 5, 6)
#define ALERT_NET_NIC_IMPOSSIBLE ALERT_CODE(0, ALERT_S_NET, 5, 7)
#define ALERT_NET_NIC_NO_GROUP	ALERT_CODE(0, ALERT_S_NET, 5, 8)
#define ALERT_NET_NIC_NOT_HELD	ALERT_CODE(0, ALERT_S_NET, 5, 9)
/*
 * The net VM's time stepped dom0's clock more than 30 days
 * (NET_TIME_STEP_FAR), at most once a boot: a dead RTC, or a time source
 * that lies.  Name ".", object ALERT_OBJ_NONE.
 */
#define ALERT_NET_TIME_STEP	ALERT_CODE(0, ALERT_S_NET, 6, 1)
/*
 * A NIC's hand-off to the net VM (doc/design-gpu-handoff.md): its VMM
 * could not set it up, or another driver took it; held for the boot.
 * Raised in place of ALERT_GPU_SETUP_FAILED and ALERT_GPU_HAND_TAKEN,
 * whose words are a VM's GPU.  Name ".", object ALERT_OBJ_NONE.
 */
#define ALERT_NET_NIC_SETUP	ALERT_CODE(0, ALERT_S_NET, 7, 1)
#define ALERT_NET_NIC_TAKEN	ALERT_CODE(0, ALERT_S_NET, 7, 2)

/* Sleep: the monitor refused it, or was not asked. */
#define ALERT_SLEEP_REFUSED	ALERT_CODE(0, ALERT_S_POWER, 1, 1)

/*
 * The battery, discharging: at 15% or below, low; at 5% or below, the
 * power-off next (at 3%).  Both amber: the screen stays to save on ("Amber
 * band, urgent words").
 */
#define ALERT_BATTERY_LOW	ALERT_CODE(0, ALERT_S_POWER, 2, 1)
#define ALERT_BATTERY_OFF	ALERT_CODE(0, ALERT_S_POWER, 2, 2)
/*
 * The battery's reader (privsep.c, monitor_sense): no fresh battery record
 * past its due time, so the low alerts and the 3% power-off wait on it;
 * or its cage failed at its start.  Each once, till it reads again.
 */
#define ALERT_BATTERY_UNREAD	ALERT_CODE(0, ALERT_S_POWER, 2, 3)
#define ALERT_BATTERY_CAGE	ALERT_CODE(0, ALERT_S_POWER, 2, 4)

/*
 * The boot before ended in a compositor crash: the monitor marked it
 * (monitor_crash_mark) and raises this at the next boot, once.
 */
#define ALERT_DOM0_CRASH	ALERT_CODE(0, ALERT_S_DOM0, 1, 1)

/*
 * The compositor: the kernel refused the cursor plane on an output, named,
 * so the cursor is drawn into the frame there and its tag, which names
 * the session that has the keyboard, is lost (doc/design-gfx-all-vm.md,
 * "The trusted path").  Once an output a boot.
 */
#define ALERT_CURSOR_PLANE	ALERT_CODE(0, ALERT_S_DOM0, 2, 1)

/*
 * The compositor's stream to the monitor out of step (driver_privsep.c,
 * privsep_stream_dead): a reply lost, or a command half written.  It is
 * used no more: no panel reads the monitor, no session starts or ends
 * through it, the lock's password is never checked.  The compositor's.
 */
#define ALERT_DOM0_MONITOR	ALERT_CODE(0, ALERT_S_DOM0, 3, 1)

/*
 * The monitor: USB authorization not all off at the boot window's close
 * with allow_hotplug=0 (device_shut), so a device plugged binds its
 * drivers unasked.  Tried again each pass of its loop; raised once till it
 * holds.  No object.
 */
#define ALERT_USB_SHUT		ALERT_CODE(0, ALERT_S_DOM0, 4, 1)

/*
 * A held GPU that an allowed row would give a VM failed the gate's check
 * N (doc/gpu.md, the gate), its first: it is given to no VM.  Raised at
 * boot, once each.  Its object is the GPU (alert_gpu_obj), its name ".".
 */
/* ALERT_S_GPU's class whose object is a GPU: the gate's. */
#define ALERT_GPU_C_GATE	1
#define ALERT_GPU_CHECK(n)						\
	ALERT_CODE(0, ALERT_S_GPU, ALERT_GPU_C_GATE, (n))
#define ALERT_GPU_HELD		ALERT_GPU_CHECK(1)
#define ALERT_GPU_TRANSLATE	ALERT_GPU_CHECK(2)
#define ALERT_GPU_IRQ		ALERT_GPU_CHECK(3)
#define ALERT_GPU_DIRECT	ALERT_GPU_CHECK(4)
#define ALERT_GPU_RESET		ALERT_GPU_CHECK(5)
#define ALERT_GPU_FIXED		ALERT_GPU_CHECK(6)
#define ALERT_GPU_GROUP		ALERT_GPU_CHECK(7)
#define ALERT_GPU_ATS		ALERT_GPU_CHECK(8)
/*
 * The hand-off's (doc/design-gpu-handoff.md, "What F4, F9 and the log
 * show"): a held GPU's ROM and its cycle, raised once a boot a GPU and a
 * code, its object the GPU, its name "." or the session's.  A ROM that
 * changed after a guest ranks as a hostile end.
 */
#define ALERT_GPU_C_HAND	5
#define ALERT_GPU_HAND(n)						\
	ALERT_CODE(0, ALERT_S_GPU, ALERT_GPU_C_HAND, (n))
#define ALERT_GPU_ROM_NEW	ALERT_GPU_HAND(1)	/* no recorded ROM */
#define ALERT_GPU_ROM_CHANGED	ALERT_GPU_HAND(2)
#define ALERT_GPU_ROM_CHANGED_VM ALERT_GPU_HAND(3)	/* after a guest */
#define ALERT_GPU_ROM_UNREAD	ALERT_GPU_HAND(4)
#define ALERT_GPU_RECORD_BAD	ALERT_GPU_HAND(5)	/* does not open */
#define ALERT_GPU_RESET_FAILED	ALERT_GPU_HAND(6)
#define ALERT_GPU_SETUP_FAILED	ALERT_GPU_HAND(7)
#define ALERT_GPU_HAND_TAKEN	ALERT_GPU_HAND(8)	/* by another */
#define ALERT_GPU_FD_LIVES	ALERT_GPU_HAND(9)	/* a descriptor */
#define ALERT_GPU_WEDGED	ALERT_GPU_HAND(10)
#define ALERT_GPU_HANDOFF_FAILED ALERT_GPU_HAND(11)	/* take or probe */
#define ALERT_GPU_LEFT		ALERT_GPU_HAND(12)	/* on vfio-pci */
/*
 * A VM started with no GPU: the tree picked a path this build cannot give
 * (doc/design-vm-gpu.md, "The monitor"), and it got -G none.  Its object
 * is the session's slot, as a session's end's is.
 */
#define ALERT_GPU_NOT_GIVEN	ALERT_CODE(0, ALERT_S_GPU, 2, 1)
/*
 * A VM started with no GPU: the tree picked native context or Venus, and
 * the shared paths are off: the box fails hang blame's gate (gpu.h
 * gpu_hang_gate).
 * The session's slot, as ALERT_GPU_NOT_GIVEN's.
 */
#define ALERT_GPU_SHARED_OFF	ALERT_CODE(0, ALERT_S_GPU, 2, 2)
/*
 * GPU hangs that named no VM tripped every VM's shared path off until
 * reboot (doc/design-gpu-blame.md, "The trip"): no object at the trip,
 * then the session's slot at each VM start, in place of
 * ALERT_GPU_SHARED_OFF.  The screen VM is off with them: the band at the
 * trip is also the one that says the desktop draws with the CPU.
 */
#define ALERT_GPU_HANGS_OFF	ALERT_CODE(0, ALERT_S_GPU, 2, 3)
/* A VM's GPU process ended; the VM runs on with no GPU.  The session. */
#define ALERT_GPU_LOST		ALERT_CODE(0, ALERT_S_GPU, 3, 1)
/* A session hung the GPU, its first in its life ("What a hang does"). */
#define ALERT_GPU_HANG		ALERT_CODE(0, ALERT_S_GPU, 3, 2)
/* A VM hung the GPU too often; its vmm-gfx is killed ("The take"). */
#define ALERT_GPU_TAKEN		ALERT_CODE(0, ALERT_S_GPU, 3, 3)
/*
 * The screen VM (doc/design-gfx-all-vm.md, "When the screen ends"): it
 * ended, and restarts by itself, no object; it keeps ending, and its
 * starts wait the longest, no object; a session's sources were in its
 * last SCENE at three of its ends in a row, the session's slot.
 */
#define ALERT_SCREEN_ENDED	ALERT_CODE(0, ALERT_S_GPU, 3, 4)
#define ALERT_SCREEN_BACKOFF	ALERT_CODE(0, ALERT_S_GPU, 3, 5)
#define ALERT_SCREEN_NAMED	ALERT_CODE(0, ALERT_S_GPU, 3, 6)
/*
 * The screen VM cannot start this boot, and the desktop draws with the
 * CPU (doc/design-gfx-all-vm.md, decision 19): the box fails the GPU
 * sharing gate; its display GPU has no native context (no i915 GPU whose
 * row of the GPU table allows it).  Once a boot, no object.
 * A trip's is ALERT_GPU_HANGS_OFF.
 */
#define ALERT_SCREEN_OFF_GATE	ALERT_CODE(0, ALERT_S_GPU, 3, 7)
#define ALERT_SCREEN_OFF_GPU	ALERT_CODE(0, ALERT_S_GPU, 3, 8)
/*
 * A GPU as an alert's object: its address packed, domain << 16 | bus << 8
 * | devfn, for a domain up to 0xfffe; else this | its index in the
 * monitor's box + 1, the order F9 lists them in.  Never 0 (0000:00:00.0
 * is a host bridge), never ALERT_OBJ_NONE (domain 0xffff is the index
 * form's).
 */
#define ALERT_GPU_OBJ_INDEX	0xffff0000U
/* The most GPUs a box keeps (gpu.h DEV_MAX): the index form's bound. */
#define ALERT_GPU_INDEX_MAX	16

struct alert_words {
	uint32_t	 code;
	const char	*what;		/* what happened */
	const char	*todo;		/* what to do */
	const char	*byol;		/* what to do on a byol; NULL: todo */
};

/* An alert about no object: never 0, never a session's slot + 1. */
#define ALERT_OBJ_NONE		0xffffffffU

/* "#DSCCEEEE.OOOOOOOO" and its NUL. */
#define ALERT_ID_LEN		19

/* The table, n entries, in code order. */
const struct alert_words	*alert_table(size_t *n);
/*
 * What an alert's name names, as the band labels it: "Output" for an
 * output's (ALERT_CURSOR_PLANE), else "Session".
 */
const char	*alert_name_kind(uint32_t code);
/* A code's words; NULL for a code the table does not have, 0 included. */
const struct alert_words	*alert_words(uint32_t code);
/*
 * What to do, on a byol: its own words (the table's byol column) where
 * the dom0's speak of worlds, rescue, the stick or the F menu, else the
 * dom0's; NULL as alert_words.
 */
const char	*alert_byol_todo(uint32_t code);
/* byol's log, which its band names: the alerts and why. */
#define ALERT_BYOL_LOG		"/var/log/swm-wl.log"
/* 1 if the code is a dead end. */
int				 alert_dead(uint32_t code);
/* A code's subsystem (its S) in a word: "disk", "gpu"; "?" for none. */
const char			*alert_sub_name(uint32_t code);
/*
 * How severe a code is, for what to keep when not all can be: 3 a dead
 * end; 2 a hostile end or a VMM killed by its filter, a session's or the
 * net VM's; 1 any other code the table has; 0 for one it does not.
 */
int				 alert_rank(uint32_t code);
/*
 * The object of a GPU at addr (dddd:bb:dd.f), index in the box: the
 * packed address, or the index form.
 */
uint32_t			 alert_gpu_obj(const char *addr, size_t index);
/*
 * Whether code's object is a GPU (alert_gpu_obj): ALERT_S_GPU's gate and
 * hand-off classes.
 */
#define alert_obj_is_gpu(code)						\
	(ALERT_SUB(code) == ALERT_S_GPU &&				\
	(ALERT_CLASS(code) == ALERT_GPU_C_GATE ||			\
	ALERT_CLASS(code) == ALERT_GPU_C_HAND))
/* Whether object is a GPU's, either form. */
int				 alert_gpu_obj_ok(uint32_t object);
/*
 * An alert's object in words into buf: "no object", "object 0000000N",
 * for a GPU's (alert_obj_is_gpu) "gpu dddd:bb:dd.f" or "gpu N", and
 * for the net VM's out of memory end "its limit N MiB".
 */
void				 alert_object(char *buf, size_t len,
				    uint32_t code, uint32_t object);
/* The code and its object as "#DSCCEEEE.OOOOOOOO" into id. */
void				 alert_id(char id[ALERT_ID_LEN], uint32_t code,
				    uint32_t object);
/*
 * The alert for a session's end, or 0, no code, for an end that raises
 * none (exit 0, or not an end).  vm: the session is a VM, whose VMM
 * names the guest's end in its exit code; only a VM's end can be
 * hostile, since a container sets its own status.  A signal is a kill
 * (ALERT_END_KILLED), but a VM's SIGSYS, its VMM's own filter's
 * (ALERT_END_FILTER), and a SIGKILL with oom set, its cgroup's out of
 * memory kill (ALERT_END_OOM).  status as waitpid(2) gives it; oom
 * whether the cgroup's memory.events counts one (session_cgroup_oom).
 */
uint32_t			 alert_for_end(int vm, int status, int oom);
/*
 * The alert for the net VM's end: ALERT_NET_KILL when the monitor
 * killed it (killed) and that kill ended it (SIGKILL), else its own end
 * as alert_for_end tells a VM's apart, in the net subsystem -- and an
 * exit 0, which ends no session but stops the net VM,
 * ALERT_NET_STOPPED.  Never 0.
 */
uint32_t			 alert_for_trunk_end(int killed, int status,
				    int oom);

#endif
