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

/* A NIC measured on its box.  See mon_nicm.h. */

#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_scrub.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "lib/libcompat/strl.h"

static void
say(const struct mon_nicm *m, const char *fmt, ...)
{
	char	line[160];
	int	n;
	va_list	ap;

	if (m->ops->say == NULL)
		return;
	n = snprintf(line, sizeof(line), "nicm: %s: ", m->id.addr);
	va_start(ap, fmt);
	if (n > 0 && (size_t)n < sizeof(line))
		(void)vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	m->ops->say(line);
}

void
mon_nicm_init(struct mon_nicm *m, const struct mon_nicm_ops *ops)
{
	memset(m, 0, sizeof(*m));
	m->ops = ops;
	m->g = -1;
	m->pid = -1;
	m->group = -1;
}

int
mon_nicm_busy(const struct mon_nicm *m)
{
	return (m->phase != MON_NICM_IDLE || m->pid != -1);
}

uint32_t
mon_nicm_start_gate(int trunk_nic, uint32_t uplink_why)
{
	return (!trunk_nic && uplink_why == HELPER_NET_UPLINK_UNMEASURED ?
	    HELPER_NICM_OK : HELPER_NICM_BUSY);
}

#define SLEEP_NICM	"sleep refused: NIC measuring"

int
mon_nicm_sleep_alert(const char *why, int *said)
{
	if (why == NULL || strcmp(why, SLEEP_NICM) != 0) {
		*said = 0;
		return (why != NULL);
	}
	if (*said)
		return (0);
	*said = 1;
	return (1);
}

const char *
mon_nicm_sleep_refused(const struct mon_nicm *m)
{
	return (mon_nicm_busy(m) ? SLEEP_NICM : NULL);
}

/* The box's card at addr, or -1. */
static int
card(const struct dev_box *box, const char *addr)
{
	size_t	g;

	for (g = 0; g < box->ng; g++)
		if (strcmp(box->fn[box->g[g].fi].addr, addr) == 0)
			return ((int)g);
	return (-1);
}

/*
 * The measurement failed short of step: the card's release row back; a
 * card left ready to the hold, back to check; the scratch VM, if one
 * runs, killed (its reap still ends the card).
 */
static void
fail(struct mon_nicm *m, struct dev_box *box, uint32_t step)
{
	m->step = HELPER_NICM_STEP_FAILED;
	m->fail = step;
	m->phase = MON_NICM_DRAIN;
	(void)dev_box_here(box, (size_t)m->g, 0);
	if (m->pid != -1 && !m->killed && m->ops->kill != NULL) {
		m->ops->kill(m->pid);
		m->killed = 1;
	}
	say(m, "FAILED: %s", mon_nicm_words(step));
}

uint32_t
mon_nicm_start(struct mon_nicm *m, struct dev_box *box, const char *addr)
{
	struct dev_one	*o;
	int		 g;

	if ((g = card(box, addr)) < 0 || !gpu_is_net(&box->fn[box->g[g].fi]))
		return (HELPER_NICM_NONE);
	if (!dev_box_measurable(box, (size_t)g))
		return (HELPER_NICM_ROW);
	o = &box->g[g];
	if (mon_nicm_busy(m) || dev_box_is_here(box, (size_t)g) ||
	    o->hand != GPU_HAND_CHECK)
		return (HELPER_NICM_BUSY);
	if (o->first != 0 || o->fails != 0 || o->boot_fails != 0)
		return (HELPER_NICM_GATE);
	if (dev_box_here(box, (size_t)g, 1) != 0)
		return (HELPER_NICM_ROW);
	m->g = g;
	m->phase = MON_NICM_READY1;
	m->step = HELPER_NICM_STEP_START;
	m->fail = 0;
	m->killed = 0;
	m->start = m->ops->now();
	memset(&m->id, 0, sizeof(m->id));
	(void)strlcpy(m->id.addr, addr, sizeof(m->id.addr));
	m->id.vendor = box->fn[o->fi].vendor;
	m->id.device = box->fn[o->fi].device;
	m->group = box->fn[o->fi].group;
	memset(m->kernel, 0, sizeof(m->kernel));
	say(m, "started");
	return (HELPER_NICM_OK);
}

/* A scratch VM given the ready card: the next phase, or the fail. */
static void
launch(struct mon_nicm *m, struct dev_box *box, int phase, uint32_t step)
{
	uint8_t	k[GPU_ROM_SHA];

	memset(k, 0, sizeof(k));
	m->killed = 0;
	m->pid = m->ops->launch != NULL ? m->ops->launch((size_t)m->g, k) : -1;
	if (m->pid == -1) {
		fail(m, box, step);
		return;
	}
	/* Both VMs on one kernel: the record binds it. */
	if (phase == MON_NICM_VM1)
		memcpy(m->kernel, k, sizeof(k));
	else if (memcmp(m->kernel, k, sizeof(k)) != 0) {
		fail(m, box, step);
		return;
	}
	m->at = m->ops->now();
	m->phase = phase;
	say(m, "scratch VM pid %d", (int)m->pid);
}

int
mon_nicm_tick(struct mon_nicm *m, struct dev_box *box)
{
	struct dev_one	*o;
	uint64_t	 now;

	if (m->phase == MON_NICM_IDLE || m->g < 0 || (size_t)m->g >= box->ng)
		return (1000);
	o = &box->g[m->g];
	if (m->phase != MON_NICM_DRAIN &&
	    m->ops->now() - m->start >= MON_NICM_DEADLINE_MS)
		fail(m, box, HELPER_NICM_STEP_TIMEOUT);
	switch (m->phase) {
	case MON_NICM_DRAIN:
		/*
		 * Its release row back, the cycle takes it no more; one under
		 * way ends, and a card it left ready goes to the hold, never
		 * to the trunk.
		 */
		if (o->hand == GPU_HAND_TAKING || o->hand == GPU_HAND_PROBING)
			break;
		if (o->hand == GPU_HAND_READY)
			mon_scrub_end(box, (size_t)m->g, GPU_HELD_NONE, 0, 0);
		m->phase = MON_NICM_IDLE;
		break;
	case MON_NICM_READY1:
	case MON_NICM_READY2:
		if (o->hand == GPU_HAND_HELD) {
			fail(m, box, m->phase == MON_NICM_READY1 ?
			    HELPER_NICM_STEP_HELD : HELPER_NICM_STEP_RESET);
			break;
		}
		if (o->hand != GPU_HAND_READY)
			break;
		if (m->phase == MON_NICM_READY1) {
			/* Its subsystem's ids: the probe read them. */
			m->id.subvendor = o->rom.id.subvendor;
			m->id.subdevice = o->rom.id.subdevice;
			m->step = HELPER_NICM_STEP_HELD;
			say(m, "held");
			launch(m, box, MON_NICM_VM1, HELPER_NICM_STEP_GIVEN);
		} else {
			m->step = HELPER_NICM_STEP_RESET;
			say(m, "reset");
			launch(m, box, MON_NICM_VM2, HELPER_NICM_STEP_AGAIN);
		}
		break;
	case MON_NICM_VM1:
	case MON_NICM_VM2:
		now = m->ops->now();
		if (m->killed)
			break;
		if (now - m->at < MON_NICM_SETTLE_MS)
			return (MON_NICM_SETTLE_MS - (now - m->at) < 1000 ?
			    (int)(MON_NICM_SETTLE_MS - (now - m->at)) :
			    1000);
		m->step = m->phase == MON_NICM_VM1 ? HELPER_NICM_STEP_GIVEN :
		    HELPER_NICM_STEP_AGAIN;
		say(m, "%s", mon_nicm_words(m->step));
		m->ops->kill(m->pid);
		m->killed = 1;
		break;
	case MON_NICM_BACK:
		if (o->hand == GPU_HAND_HELD) {
			fail(m, box, HELPER_NICM_STEP_OK);
			break;
		}
		if (o->hand != GPU_HAND_CHECK)
			break;
		/* Held till F5's approval: not the cycle's, not the trunk's. */
		o->hand = GPU_HAND_HELD;
		o->hand_why = GPU_HELD_MEASURED;
		m->step = HELPER_NICM_STEP_OK;
		m->phase = MON_NICM_IDLE;
		say(m, "OK");
		break;
	}
	return (1000);
}

int
mon_nicm_reaped(struct mon_nicm *m, struct dev_box *box, pid_t pid,
    int status)
{
	uint32_t	alert;
	int		why, check, early;

	if (pid <= 0 || pid != m->pid)
		return (0);
	m->pid = -1;
	why = mon_scrub_end_why(status, &check, &alert);
	early = !m->killed;
	/* The card to the hold, as any VM's at its end. */
	mon_scrub_end(box, (size_t)m->g, why, check, alert);
	if (m->phase != MON_NICM_VM1 && m->phase != MON_NICM_VM2)
		return (1);
	if (early || why != GPU_HELD_NONE) {
		fail(m, box, m->phase == MON_NICM_VM1 ?
		    HELPER_NICM_STEP_GIVEN : HELPER_NICM_STEP_AGAIN);
		return (1);
	}
	if (m->phase == MON_NICM_VM1)
		m->phase = MON_NICM_READY2;
	else {
		/* The last hold with its release row: back to check, held. */
		(void)dev_box_here(box, (size_t)m->g, 0);
		m->phase = MON_NICM_BACK;
	}
	return (1);
}

uint32_t
mon_nicm_approve(struct mon_nicm *m, struct dev_box *box, const char *addr,
    uint16_t vendor, uint16_t device, uint64_t now)
{
	struct gpu_nic_rec	 rec;
	struct dev_one		*o;

	if (m->g < 0 || (size_t)m->g >= box->ng ||
	    strcmp(m->id.addr, addr) != 0)
		return (card(box, addr) < 0 ? HELPER_NICM_NONE :
		    HELPER_NICM_NOT_OK);
	o = &box->g[m->g];
	if (m->step != HELPER_NICM_STEP_OK || m->id.vendor != vendor ||
	    m->id.device != device || o->hand != GPU_HAND_HELD ||
	    o->hand_why != GPU_HELD_MEASURED)
		return (HELPER_NICM_NOT_OK);
	if (m->ops->record == NULL)
		return (HELPER_NICM_NO_WORLD);
	memset(&rec, 0, sizeof(rec));
	if (m->ops->box == NULL || m->ops->box(rec.box) != 0)
		return (HELPER_NICM_WRITE);
	rec.id = m->id;
	rec.group = (uint32_t)m->group;
	memcpy(rec.kernel, m->kernel, sizeof(rec.kernel));
	rec.when = now;
	if (m->ops->record(&rec) != 0)
		return (HELPER_NICM_WRITE);
	if (dev_box_here(box, (size_t)m->g, 1) != 0)
		return (HELPER_NICM_ROW);
	/* The full cycle again, for the net VM. */
	o->hand = GPU_HAND_CHECK;
	o->hand_why = GPU_HELD_NONE;
	m->step = HELPER_NICM_STEP_APPROVED;
	say(m, "approved");
	return (HELPER_NICM_OK);
}

int
mon_nicm_apply(struct dev_box *box, size_t g, const struct gpu_rom_id *id,
    int rc, const struct gpu_nic_rec *rec, const uint8_t kernel[GPU_ROM_SHA],
    const uint8_t boxid[GPU_ROM_SHA], int *why)
{
	*why = -1;
	if (rc != 0 || g >= box->ng)
		return (0);
	if ((*why = gpu_nic_rec_holds(rec, id, box->fn[box->g[g].fi].group,
	    kernel, boxid)) != GPU_NIC_REC_HOLDS)
		return (0);
	if (dev_box_here(box, g, 1) != 0) {
		*why = MON_NICM_ROW_WINS;
		return (0);
	}
	return (1);
}

const char *
mon_nicm_words(uint32_t step)
{
	static const char *const	w[] = {
		[HELPER_NICM_STEP_NONE] = "none",
		[HELPER_NICM_STEP_START] = "started",
		[HELPER_NICM_STEP_HELD] = "held",
		[HELPER_NICM_STEP_GIVEN] = "given",
		[HELPER_NICM_STEP_RESET] = "reset",
		[HELPER_NICM_STEP_AGAIN] = "given again",
		[HELPER_NICM_STEP_OK] = "OK",
		[HELPER_NICM_STEP_APPROVED] = "approved",
		[HELPER_NICM_STEP_FAILED] = "FAILED",
		[HELPER_NICM_STEP_TIMEOUT] = "timeout",
	};

	return (step <= HELPER_NICM_STEP_MAX ? w[step] : "?");
}

const char *
mon_nicm_answer(uint32_t code)
{
	static const char *const	w[] = {
		[HELPER_NICM_OK] = "OK",
		[HELPER_NICM_NONE] = "no such card",
		[HELPER_NICM_ROW] = "release row wins",
		[HELPER_NICM_BUSY] = "busy",
		[HELPER_NICM_GATE] = "failed DMA checks",
		[HELPER_NICM_NOT_OK] = "not measured",
		[HELPER_NICM_NO_WORLD] = "no world",
		[HELPER_NICM_WRITE] = "record not written",
	};

	return (code <= HELPER_NICM_MAX ? w[code] : "no monitor");
}

/*
 * Whether F5 shows s's measurement: one this boot, unless it failed and
 * the uplink's reason is another card not measured, which m offers.
 */
static int
f5_shown(const struct helper_net_status *s)
{
	return (s->measure_step != HELPER_NICM_STEP_NONE &&
	    s->measure_addr[0] != '\0' &&
	    (s->uplink != HELPER_NET_UPLINK_UNMEASURED ||
	    strcmp(s->uplink_name, s->measure_addr) == 0 ||
	    s->measure_step != HELPER_NICM_STEP_FAILED));
}

/*
 * Whether m may start one: the uplink's card not measured, none runs.
 * After a failure too: a card held for its ROM, approved in F9, is to
 * check again; one held for the boot the monitor refuses (busy).
 */
static int
f5_startable(const struct helper_net_status *s)
{
	return (s->uplink == HELPER_NET_UPLINK_UNMEASURED &&
	    s->uplink_name[0] != '\0' && (s->measure_step ==
	    HELPER_NICM_STEP_NONE || s->measure_step ==
	    HELPER_NICM_STEP_FAILED));
}

void
mon_nicm_f5_line(const struct helper_net_status *s, char *buf, size_t len)
{
	buf[0] = '\0';
	if (f5_shown(s)) {
		if (s->measure_step == HELPER_NICM_STEP_FAILED)
			(void)snprintf(buf, len, "  MEASURE %s: FAILED: %s%s",
			    s->measure_addr, mon_nicm_words(s->measure_fail),
			    f5_startable(s) ? "    m: again" : "");
		else if (s->measure_step == HELPER_NICM_STEP_OK && s->measure_ends)
			(void)snprintf(buf, len, "  MEASURE %s: OK    Enter: "
			    "approve %s %04x:%04x, ends %u session%s",
			    s->measure_addr, s->measure_addr, s->measure_vendor,
			    s->measure_device, s->measure_ends,
			    s->measure_ends == 1 ? "" : "s");
		else if (s->measure_step == HELPER_NICM_STEP_OK)
			(void)snprintf(buf, len, "  MEASURE %s: OK    Enter: "
			    "approve %s %04x:%04x", s->measure_addr,
			    s->measure_addr, s->measure_vendor,
			    s->measure_device);
		else
			(void)snprintf(buf, len, "  MEASURE %s: %s",
			    s->measure_addr, mon_nicm_words(s->measure_step));
	} else if (f5_startable(s))
		(void)snprintf(buf, len, "  MEASURE %s %04x:%04x    m: measure",
		    s->uplink_name, s->uplink_vendor, s->uplink_device);
}

uint32_t
mon_nicm_f5_key(const struct helper_net_status *s, int key, char *addr,
    uint16_t *vendor, uint16_t *device)
{
	addr[0] = '\0';
	*vendor = *device = 0;
	if (key == '\r' && f5_shown(s) &&
	    s->measure_step == HELPER_NICM_STEP_OK) {
		(void)strlcpy(addr, s->measure_addr, HELPER_NET_NAME);
		*vendor = s->measure_vendor;
		*device = s->measure_device;
		return (HELPER_NICM_APPROVE);
	}
	if (key == 'm' && f5_startable(s)) {
		(void)strlcpy(addr, s->uplink_name, HELPER_NET_NAME);
		*vendor = s->uplink_vendor;
		*device = s->uplink_device;
		return (HELPER_NICM_START);
	}
	return (0);
}
