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

#ifndef _SESSION_MON_SCRUB_H_
#define _SESSION_MON_SCRUB_H_

/*
 * mon_scrub -- the monitor's hand-off of a held GPU (doc/design-gpu-
 * handoff.md, "The cycle of one held GPU"): a take child binds vfio-pci
 * and opens the container and the group; a probe child proves checks 3
 * and 5 and reads the ROM on them; ready, the monitor keeps both for a
 * guest VM; or a hold child resets the card and holds it again on
 * pci-stub.  After a guest's end, the hold, and the card held for the
 * rest of the boot.  One GPU at a time, never blocking: the loop calls
 * mon_scrub_tick each pass, and every sysfs write is in a child.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/gpu.h"
#include "lib/libsession/mon_probe.h"
#include "lib/libsession/session.h"

/* A card's functions the hand-off moves, the GPU's first. */
#define MON_SCRUB_FNS		8
#define MON_SCRUB_ADDR		16	/* dddd:bb:dd.f */
/* What a child says of its writes: each one and its time. */
#define MON_SCRUB_TEXT		960
/* The take's and the probe's child's deadline. */
#define HAND_MS			10000
/*
 * The hold child's deadline: an FLR's and a bus reset's 60 s waits, and
 * 5 s; a child's reap after SIGKILL: the kernel's 60 s wait, and 5 s,
 * then "hand-off wedged" (doc/design-gpu-handoff.md, "Bounds").
 */
#define HAND_HOLD_MS		125000
#define HAND_REAP_MS		65000
/* A bus reset's trylock that is busy (EAGAIN): tried this often, apart. */
#define HAND_EAGAIN_TRIES	5
#define HAND_EAGAIN_MS		200
/*
 * The group's open that says EBUSY, tried this often, apart: a VM's KVM
 * holds the group's file (KVM_DEV_VFIO_FILE_ADD) until the VM is
 * destroyed, which can come after its VMM is reaped.
 */
#define HAND_BUSY_TRIES		10
#define HAND_BUSY_MS		200
#define HAND_LINK_TRIES		500	/* a late link watched: 5 s */
#define HAND_LINK_MS		10

_Static_assert(MON_SCRUB_FNS == MON_PROBE_FNS &&
    MON_SCRUB_ADDR == MON_PROBE_ADDR, "the probe takes the job's functions");

/* One hand-off: a GPU's card, from the box (mon_scrub_job_of). */
struct mon_scrub_job {
	char			fn[MON_SCRUB_FNS][MON_SCRUB_ADDR];
	size_t			nfn;
	int			group;		/* its IOMMU group */
	int			flr;		/* check 5 passed by FLR */
	char			bridge[MON_SCRUB_ADDR];	/* its bus's reset */
	char			root[MON_SCRUB_ADDR];	/* its root port, or "" */
	int			alone;		/* alone on its bus */
	int			net;		/* a NIC: to the cycle after its guest */
	struct gpu_rom_id	id;		/* its record's; ids read */
};

/*
 * The monitor's parts, and the tests' fakes of them.  A NULL now, fork,
 * kill or write is the real one: CLOCK_MONOTONIC in ms, fork, kill, and
 * a write of a sysfs file (the children's).  alert raises a GPU's alert,
 * say logs a "gpu:" line.  vfio is the probe child's VFIO (NULL: the kernel's);
 * rom_read reads a GPU's record and note (gpu_rom_rec_read's 0, 1 or
 * -1; *has_note 1 with a note), NULL as no world: no record.  note
 * writes a GPU's note (sealed by the monitor, written by a child of its
 * own), note_drop removes it; NULL writes none.  record seals and
 * writes an approved record (F9's), 0 or -1; NULL: no world, none.
 * open is the hold child's open of the group (NULL: open).
 */
struct mon_scrub_ops {
	uint64_t	(*now)(void);
	pid_t		(*fork)(void);
	int		(*kill)(pid_t, int);
	int		(*write)(const char *, const char *, const char *);
	void		(*alert)(uint32_t, size_t);
	void		(*say)(const char *);
	const struct mon_vfio_ops *vfio;
	int		(*rom_read)(const struct gpu_rom_id *,
			    struct gpu_rom_rec *, struct gpu_rom_note *,
			    int *has_note);
	void		(*note)(const struct gpu_rom_note *);
	int		(*record)(const struct gpu_rom_rec *);
	/* The record removed: 0, 1 there was none, -1 it stays. */
	int		(*record_drop)(const struct gpu_rom_id *);
	void		(*note_drop)(const struct gpu_rom_id *);
	int		(*open)(const char *, int);
	/*
	 * pass the screen's, under the lock screen's backoff: 1 a match;
	 * 0, *throttled set inside its wait.
	 */
	int		(*screen_check)(const char *pass, int *throttled);
};

/* Where a hand-off is. */
#define MON_SCRUB_IDLE		0
#define MON_SCRUB_TAKE		1	/* the take child's answer */
#define MON_SCRUB_TAKE_REAP	2	/* a killed take child's reap */
#define MON_SCRUB_HOLD		5	/* the hold child's answer */
#define MON_SCRUB_HOLD_REAP	6	/* the hold child's reap */
#define MON_SCRUB_PROBE		7	/* the probe child's answer */
#define MON_SCRUB_PROBE_REAP	8	/* the probe child's reap */
#define MON_SCRUB_TAKEN_REAP	9	/* the take's reap, then the probe */

struct mon_scrub {
	const struct mon_scrub_ops	*ops;
	const char		*sysroot;	/* /sys */
	const char		*dev;		/* /dev */
	int			 phase;		/* MON_SCRUB_* */
	struct dev_one		*o;		/* the GPU's state */
	size_t			 g;		/* its index, for its alert */
	struct mon_scrub_job	 job;
	char			 fns[MON_SCRUB_FNS * MON_SCRUB_ADDR];
	pid_t			 child;		/* take, probe or hold, or -1 */
	int			 ch;		/* its answer's end, or -1 */
	uint64_t		 by;		/* ms: the next deadline */
	int			 left;		/* not held after the hold */
	int			 reset_bad;
	int			 after;		/* the hold after a guest */
	int			 busy;		/* the hold: a descriptor lives */
	int			 vfio[2];	/* the take's container, group */
	struct mon_probe_ans	 probe;
	int			 held;		/* GPU_HELD_*, for the hold */
	int			 held_check;
	uint32_t		 held_alert;
	uint64_t		 reap_by;	/* a killed child's reap, ms */
	char			 text[2 * MON_SCRUB_TEXT];	/* the writes */
};

void	mon_scrub_init(struct mon_scrub *, const struct mon_scrub_ops *,
	    const char *sysroot, const char *dev);

/*
 * Whether a hand-off may take a GPU in hand-off state (GPU_HAND_*): the
 * monitor's take only one to check; a guest VM (guest 1) only a ready
 * one.  1 or 0.
 */
int	mon_scrub_hand_ok(uint8_t state, int guest);

/*
 * Whether a sleep cuts a card's power: suspend-to-idle leaves a card in a
 * guest powered (kernel/patches/0013); any other sleep cuts it, and the
 * guest cannot be told.  1 unless <sysroot>/power/mem_sleep has s2idle
 * selected.
 */
int	mon_scrub_sleep_cuts(const char *sysroot);
/*
 * The GPU a sleep would kill, or -1: one in use in a guest, when the
 * sleep cuts its power.  A NIC in use is the trunk's, which the monitor
 * ends before such a sleep and starts again after it.
 */
int	mon_scrub_sleep_kills(const struct dev_box *, const char *sysroot);

/*
 * Why a sleep ended as it did: the kernel's failed suspends before the
 * write (<sysroot>/power/suspend_stats/fail), so only a new failure is
 * said, and the GPE counts; both read again right after it (after).
 * mon_sleep_why makes each line said, "sleep: " left off.  A write that
 * took: "woken by irq N (NAME) after S s" (<sysroot>/power/pm_wakeup_irq,
 * its name from <procroot>/interrupts), or "slept S s"; the GPEs whose
 * counts rose (<sysroot>/firmware/acpi/interrupts/gpeXX), the largest
 * rise first, in the parens: "woken by irq 9 (acpi, gpe 6D) after 0 s".
 * One that failed: "refused by DEV (step STEP, ERRNO)" on a new failure,
 * then "write failed: EBUSY"; a state file not opened, "state not
 * opened: ENOENT" alone.  opened is whether /sys/power/state opened,
 * werr the errno, 0 when the write took; slept_s the seconds asleep.
 * line[0] goes to F10 (HELPER_SLEEP_WHY).  No GPE files: no GPEs read.
 * A wake at 0 s, or a refusal, names the PCI functions and USB devices
 * whose power/wakeup_count rose, after the GPEs: "woken by irq 9 (acpi,
 * gpe 6D: 0000:00:14.3) after 0 s", "slept 0 s (gpe 6D)", "slept 0 s
 * (1-2)", "write failed: EBUSY, gpe 6D" (on line[0], the refusal's when
 * there is one).  Functions on one GPE all count its wake: a count is
 * a suspect, not the proof.
 */
#define MON_SLEEP_LINE	160
#define MON_SLEEP_LINES	3

#define MON_SLEEP_GPES	256	/* gpe00 to gpeFF */
#define MON_SLEEP_GPE_SAID 4	/* a line's GPEs, at most */

#define MON_SLEEP_ADDR	24	/* "0000:00:14.3", "1-10.4.4.4", a NUL */
#define MON_SLEEP_DEVS	128	/* the devices with a wake count, kept */
#define MON_SLEEP_PCI_SEEN 256	/* the PCI functions looked at */

struct mon_sleep_stats {
	unsigned long long	fail;
	unsigned long long	gpe[MON_SLEEP_GPES];
	int			ndev;
	char			dev[MON_SLEEP_DEVS][MON_SLEEP_ADDR];
	unsigned long long	woke[MON_SLEEP_DEVS];	/* wakeup_count */
};

struct mon_sleep_why {
	int	n;
	char	line[MON_SLEEP_LINES][MON_SLEEP_LINE];
};

void	mon_sleep_stats(const char *sysroot, struct mon_sleep_stats *);
void	mon_sleep_why(const char *sysroot, const char *procroot,
	    const struct mon_sleep_stats *before,
	    const struct mon_sleep_stats *after, int opened, int werr,
	    long long slept_s, struct mon_sleep_why *);

/*
 * Wake off for a sleep, kept on the way to a keyboard: each PCI function
 * in <sysroot>/bus/pci/devices and each USB device in
 * <sysroot>/bus/usb/devices (an interface skipped) whose power/wakeup
 * reads "enabled" gets "disabled", unless a keyboard of
 * <sysroot>/class/input sits below it (its path under the device's).
 * The Thunderbolt xHCI with nothing on it, a root port, a hub, a mouse
 * (a nudge after the Enter), a stick, a NIC with a driver or without:
 * each wakes the box at once; the keyboard's xHCI, its root hub, its
 * hubs and the keyboard itself still wake it.  A Bluetooth keyboard
 * through uhid (bus 0005, under <sysroot>/devices/virtual) keeps each
 * USB Bluetooth adapter's way up (an interface of class e0).  A
 * keyboard: KEY_ESC to KEY_S (udev's test).  No wakeup file: skipped.
 * off is "wake off: 0000:00:0d.0 usb3 ...", empty when none was set;
 * kept "wake kept: 0000:00:14.0 usb1 1-2"; left "wake left on: ..." for
 * each enabled one not set (its path not resolved, past
 * MON_SLEEP_WAKE_MAX, a write refused), empty when none; kept "wake
 * kept: none" only when nothing enabled is left, empty when some is
 * left on.  incap: the keyboards found when more than MON_SLEEP_INPUTS
 * (some looked under, not all), else 0.
 * mon_sleep_wake_back writes "enabled" back to each after the wake,
 * the same device alone (its path, its vendor, product and serial as
 * when set): the count not restored; lost 1 for a write that failed, 2
 * for a device changed.
 */
#define MON_SLEEP_WAKE_MAX	32
#define MON_SLEEP_INPUTS	16	/* keyboards and adapters looked under */
#define MON_SLEEP_USB_SEEN	128	/* the USB devices looked at */
#define MON_SLEEP_REAL		192	/* a device's resolved path */
#define MON_SLEEP_ID		96	/* "8086:9a13", "046d:c31c:SERIAL" */
#define MON_SLEEP_LIST		(16 + MON_SLEEP_WAKE_MAX * MON_SLEEP_ADDR)

#define MON_SLEEP_LOST_WRITE	1
#define MON_SLEEP_LOST_CHANGED	2

struct mon_sleep_dev {
	char	bus[4];				/* "pci", "usb" */
	char	addr[MON_SLEEP_ADDR];
	char	real[MON_SLEEP_REAL];
	char	id[MON_SLEEP_ID];
	int	lost;
};

struct mon_sleep_wake {
	int			n;
	struct mon_sleep_dev	dev[MON_SLEEP_WAKE_MAX];
	int			incap;
	char			off[MON_SLEEP_LIST];
	char			kept[MON_SLEEP_LIST];
	char			left[MON_SLEEP_LIST];
};

void	mon_sleep_wake_off(const char *sysroot, struct mon_sleep_wake *);
int	mon_sleep_wake_back(const char *sysroot, struct mon_sleep_wake *);
/*
 * The ACPI devices <procroot>/acpi/wakeup has enabled (Device, Status
 * columns), as "wake enabled: XHC GLAN ...", "wake enabled: none" for
 * none, into buf.  0, or -1 when the file does not open.  At most 512
 * rows read.
 */
int	mon_sleep_wake_enabled(const char *procroot, char *buf, size_t len);

/*
 * Whether GPU g goes round the cycle at all: held, its gate run at boot
 * with no check failed, its VFIO row allowed, not the display GPU, its
 * box usable for it (dev_box_usable).  1 or 0.
 */
int	mon_scrub_cycles(const struct dev_box *, size_t g);

/*
 * Why no NIC is given (HELPER_NET_UPLINK_*), of the box's NIC that came
 * furthest towards it, its index in the box in *g (-1 with no NIC, UNREAD
 * with no scan of the box): each
 * NIC's dev_net_why, mon_scrub_cycles's steps in its order.  Of two as
 * far: one held (its group NICs alone) before one not, then wired before
 * wireless, then the first scanned.  Its dev_net_why's with in *with
 * (-1; with may be NULL).
 */
uint32_t	mon_scrub_uplink(const struct dev_box *, int *g, int *with);

/*
 * F5's uplink: HELPER_NET_UPLINK_HELD with the trunk's NIC (trunk, its
 * index in the box, -1 none) or, with none, a NIC the cycle made ready
 * for the next trunk -- the trunk's state says why none runs; else
 * mon_scrub_uplink's reason.  Never measuring, the card a measurement
 * has (mon_nicm_busy; -1 none): its row is the measurement's, not an
 * allowed release row or an applied record.  The NIC's index in *g, -1
 * none; mon_scrub_uplink's with in *with, -1 held (with may be NULL).
 */
uint32_t	mon_scrub_net_uplink(const struct dev_box *, int trunk,
		    int measuring, int *g, int *with);

/*
 * F5's Wi-Fi card, dev_net_unwired's, the trunk's n NICs' (trunk) first,
 * its index in *g (-1 none): dev_net_state on the trunk's n NICs, its
 * with in *with (-1); 0 with no such card; UNREAD with no scan of the
 * box.
 */
uint32_t	mon_scrub_net_wifi(const struct dev_box *, const int *trunk,
		    size_t n, int *g, int *with);

/*
 * Whether every NIC that goes round the cycle has come to rest: ready,
 * held or in use, none taken, probed or held mid-way.  The trunk starts
 * only then, as it takes its NICs once, at its start.  1 or 0.
 */
int	mon_scrub_net_settled(const struct dev_box *);

/*
 * The GPU the cycle takes next: held, its gate run at boot with no check
 * failed, its VFIO row allowed, to check, or its guest ended; the first,
 * or -1.  None on a box not usable for it (mon_scrub_cycles).
 */
int	mon_scrub_pick(const struct dev_box *);

/*
 * The box's GPUs a reset may hold, bit g each: the one a take, probe or
 * hold child works on, and each a guest has or just left (its VMM's
 * close resets it).  A config read of one waits for the reset's end.
 */
uint32_t	mon_scrub_resetting(const struct mon_scrub *,
		    const struct dev_box *);

/*
 * GPU g's hand-off from the box: its card's functions as held, its
 * group, its reset.  0, or -1 (too many functions, no
 * group).
 */
int	mon_scrub_job_of(const struct dev_box *, size_t g,
	    struct mon_scrub_job *);

/*
 * The hand-off of one GPU to check, its state o (index g, for its
 * alert): the take, then the probe.  Refused (-1) unless idle and o is to
 * check.
 */
int	mon_scrub_start(struct mon_scrub *, const struct mon_scrub_job *,
	    struct dev_one *o, size_t g);

/*
 * A pass of the loop: what the child's end has, ch 1 when the poll found
 * it ready, then the deadlines.  The wait the loop may poll for, in ms,
 * at most 1000.
 */
int	mon_scrub_step(struct mon_scrub *, int ch);

/* At the loop's pass: start the next GPU of box if idle, then step. */
int	mon_scrub_tick(struct mon_scrub *, struct dev_box *, int ch);

/* A child reaped: 1 when it was the hand-off's (the VMM, a child). */
int	mon_scrub_reaped(struct mon_scrub *, pid_t, int status);

/* The descriptor the loop polls: the child's answer; -1. */
int	mon_scrub_ch(const struct mon_scrub *);

/* The monitor stops: its child killed, no hold after. */
void	mon_scrub_stop(struct mon_scrub *);

/*
 * Ready GPU g of box given to the guest VM vm (doc/design-gpu-handoff.md,
 * "A VM's start"): the monitor's container and group moved into
 * *container and *group, its card's functions into fns, the GPU "in use"
 * by vm, its note (ops->note) with vm's name and now (s since 1970).
 * 0, or -1 when g is not ready or fns has no room, nothing moved.
 */
int	mon_scrub_give(struct mon_scrub *, struct dev_box *box, size_t g,
	    const char *vm, uint64_t now, int *container, int *group,
	    char *fns, size_t len);

/*
 * The end of the guest that had GPU g: why it ends (GPU_HELD_*, NONE for
 * a plain end), the check a refusal names, the alert to raise after the
 * hold (0 for none).  The GPU goes to "ended", its descriptors, if the
 * monitor still held them, closed; the cycle's tick runs its hold, then
 * holds it for the rest of the boot, used, or for why.
 */
void	mon_scrub_end(struct dev_box *box, size_t g, int why, int check,
	    uint32_t alert);

/*
 * A guest's VMM's end, its raw wait status, as the monitor takes it
 * (doc/design-gpu-handoff.md, "When the VMM ends"): GPU_HELD_NONE for
 * exits 0 to 4, 9 and a signal; SETUP for 5; REFUSED, *check 3, 5 or 8,
 * for 6, 7 and 8; TAKEN for 10; the alert into *alert.  Pure.
 */
int	mon_scrub_end_why(int status, int *check, uint32_t *alert);

/*
 * F9's approval of the GPU at addr (doc/design-gpu-approval.md), the
 * card of vendor and device there and in its last reading, else
 * HELPER_APPROVE_OTHER: held
 * for its ROM (no record, changed, or a record that does not open), its
 * last probe's reading, as of now (s since 1970), recorded through
 * ops->record once pass is the screen's (ops->screen_check, last); then
 * "to check", whose probe finds the record.  A ROM changed after a guest
 * is refused in this boot.  HELPER_APPROVE_OK, or the refusal (helper.h
 * HELPER_APPROVE_*).
 */
int	mon_scrub_approve(struct mon_scrub *, struct dev_box *box,
	    const char *addr, uint16_t vendor, uint16_t device,
	    const char *pass, uint64_t now);

/*
 * F9's evict: the record of GPU id removed by ops->record_drop.  The
 * GPU, if in the box as that card: ready, ended with "no recorded ROM",
 * so the hold after it holds it for that; in use, its guest keeps it
 * and the hold at its end holds it; taking, probing or holding, refused,
 * as its probe may have read the record.  A GPU no longer in the box:
 * its record alone.  HELPER_REVOKE_OK, or the refusal.
 */
int	mon_scrub_revoke(struct mon_scrub *, struct dev_box *box,
	    const struct gpu_rom_id *id);

#endif /* _SESSION_MON_SCRUB_H_ */
