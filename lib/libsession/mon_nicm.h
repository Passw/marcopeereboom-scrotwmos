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

#ifndef _SESSION_MON_NICM_H_
#define _SESSION_MON_NICM_H_

/*
 * mon_nicm -- a NIC measured on its box (doc/design-nic-measure.md): the
 * release's steps (check-handoff's hostnic leg) on the box's own card,
 * driven by the hand-off (mon_scrub) as for any held card.  Its row
 * turns allowed for the measurement (dev_box_here); the cycle takes and
 * probes it, "ready"; a scratch VM, the net VM's kernel, is given it and
 * killed after MON_NICM_SETTLE_MS; the hold resets it, the cycle takes
 * it again; a second scratch VM; the hold; then held, its release row
 * back, until F5's approval records it.  One at a time, never blocking:
 * the loop calls mon_nicm_tick each pass, after the hand-off's.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_rom.h"

/* A scratch VM's run with the card, before its kill. */
#define MON_NICM_SETTLE_MS	10000
/*
 * The whole measurement's bound, from its start: past it, FAILED:
 * timeout, so the trunk it holds off never stays off for the boot.
 */
#define MON_NICM_DEADLINE_MS	120000

/*
 * The monitor's parts, and the tests' fakes.  now: CLOCK_MONOTONIC in
 * ms.  launch: a scratch VM given card g whole (monitor_give_whole), its
 * kernel's sha256 into kernel; its VMM's pid, or -1 (the card then as
 * it was).  kill: SIGKILL to it.  say: a "nicm:" line.  record: the
 * approved record sealed and written, 0, or -1; NULL no world.  box:
 * the box's identity (gpu_box_ident), 0, or -1 none.
 */
struct mon_nicm_ops {
	uint64_t	(*now)(void);
	pid_t		(*launch)(size_t g, uint8_t kernel[GPU_ROM_SHA]);
	void		(*kill)(pid_t);
	void		(*say)(const char *);
	int		(*record)(const struct gpu_nic_rec *);
	int		(*box)(uint8_t out[GPU_ROM_SHA]);
};

/* Where a measurement is: what it waits on. */
#define MON_NICM_IDLE		0	/* none runs */
#define MON_NICM_READY1		1	/* the first take: "ready" */
#define MON_NICM_VM1		2	/* the first scratch VM */
#define MON_NICM_READY2		3	/* the hold, the take: "ready" */
#define MON_NICM_VM2		4	/* the second scratch VM */
#define MON_NICM_BACK		5	/* the last hold: "to check" */
#define MON_NICM_DRAIN		6	/* failed: a take or probe's end */

struct mon_nicm {
	const struct mon_nicm_ops	*ops;
	int			 phase;		/* MON_NICM_* */
	int			 g;		/* the card, -1 none */
	uint32_t		 step;		/* HELPER_NICM_STEP_* */
	uint32_t		 fail;		/* FAILED: the step short */
	struct gpu_rom_id	 id;		/* its address and ids */
	int			 group;
	pid_t			 pid;		/* the scratch VM's, or -1 */
	int			 killed;	/* the settle's kill sent */
	uint64_t		 at;		/* its launch, ms */
	uint64_t		 start;		/* the start, ms */
	uint8_t			 kernel[GPU_ROM_SHA];	/* both VMs' */
};

void	mon_nicm_init(struct mon_nicm *, const struct mon_nicm_ops *);

/*
 * The measurement of the box's card at addr started: a held NIC whose
 * release row is "none" or "deferred" (dev_box_measurable), its gate
 * passed at boot, to check (never taken), none running.  HELPER_NICM_*.
 */
uint32_t	mon_nicm_start(struct mon_nicm *, struct dev_box *,
		    const char *addr);

/*
 * Whether F5's START may run at all: only a box with no network for want
 * of a measurement -- no trunk on an allowed NIC (trunk_nic 0), the
 * uplink's reason (HELPER_NET_UPLINK_*) "not measured".  HELPER_NICM_OK,
 * or HELPER_NICM_BUSY.
 */
uint32_t	mon_nicm_start_gate(int trunk_nic, uint32_t uplink_why);

/*
 * Whether the compositor raises ALERT_SLEEP_REFUSED for a refused sleep,
 * why the monitor's words: once a measurement for "sleep refused: NIC
 * measuring" (*said kept between asks), every other.  1 or 0.
 */
int	mon_nicm_sleep_alert(const char *why, int *said);

/* Whether one runs: the trunk waits, its name the scratch VM's.  1 or 0. */
int	mon_nicm_busy(const struct mon_nicm *);
/*
 * Why a sleep is refused while one runs: "sleep refused: NIC measuring"
 * (its scratch VM has the card, the sleep would cut it); NULL none.
 */
const char	*mon_nicm_sleep_refused(const struct mon_nicm *);

/*
 * Each pass: the card's hand-off state read, the next step started; a
 * VM's settle and kill; past MON_NICM_DEADLINE_MS, FAILED: timeout.  A
 * failure waits for a take or probe under way to end, and sends a card
 * it left ready to the hold.  The poll's wait, at most 1000 ms.
 */
int	mon_nicm_tick(struct mon_nicm *, struct dev_box *);

/*
 * A reaped child: the scratch VM's ends it (mon_scrub_end, its exit's
 * reason), the hold next.  1 it was ours, else 0.
 */
int	mon_nicm_reaped(struct mon_nicm *, struct dev_box *, pid_t,
	    int status);

/*
 * F5's approval of the card at addr, vendor:device as F5 showed them:
 * the measurement passed (HELPER_NICM_STEP_OK), the record written
 * (ops->record, bound to ops->box's box: none, HELPER_NICM_WRITE), its
 * row allowed (dev_box_here) and the card to check:
 * the cycle takes it for the net VM.  now: the day, s since 1970.
 * HELPER_NICM_*.
 */
uint32_t	mon_nicm_approve(struct mon_nicm *, struct dev_box *,
		    const char *addr, uint16_t vendor, uint16_t device,
		    uint64_t now);

/*
 * Card g's record read at the monitor's start (rc as gpu_nic_rec_read
 * returned it, rec its record): one that holds for its ids, address,
 * box, group and kernel turns its row allowed (dev_box_here).  1 it does, 0
 * not; *why GPU_NIC_REC_*, -1 no record, MON_NICM_ROW_WINS a release
 * row not "none" nor "deferred".
 */
#define MON_NICM_ROW_WINS	(-2)
int	mon_nicm_apply(struct dev_box *, size_t g, const struct gpu_rom_id *id,
	    int rc, const struct gpu_nic_rec *rec,
	    const uint8_t kernel[GPU_ROM_SHA], const uint8_t box[GPU_ROM_SHA],
	    int *why);

/* A step in F5's words: "held", "given", ... "FAILED". */
const char	*mon_nicm_words(uint32_t step);

/* NIC_MEASURE's answer in F5's words. */
const char	*mon_nicm_answer(uint32_t code);

/*
 * F5's measure line from NET_STATUS s into buf ("" none), and the act
 * its key takes (HELPER_NICM_START on m, HELPER_NICM_APPROVE on Enter),
 * or 0: none.  A card not measured as the uplink's reason: "MEASURE
 * <addr> <vvvv:dddd>  m: measure"; one measuring: "MEASURE <addr>:
 * <step>"; passed: "... OK  Enter: approve <addr> <vvvv:dddd>"; failed:
 * "... FAILED: <step>", and "m: again" while it is the uplink's.  key
 * is 'm' or '\r'; the card's address and ids into addr
 * (HELPER_NET_NAME), *vendor, *device.
 */
struct helper_net_status;
void		mon_nicm_f5_line(const struct helper_net_status *s, char *buf,
		    size_t len);
uint32_t	mon_nicm_f5_key(const struct helper_net_status *s, int key,
		    char *addr, uint16_t *vendor, uint16_t *device);

#endif /* _SESSION_MON_NICM_H_ */
