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

#ifndef _MON_SCREEN_H_
#define _MON_SCREEN_H_

/*
 * mon_screen -- the monitor's book for the screen VM: its VMM's config,
 * its vmm-gfx's in mon_gfx, its start, its end, its take, the restart's
 * wait; and the sessions named after three ends.  The monitor (privsep.c)
 * launches, polls and reaps; this decides.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/session.h"	/* struct session_restart */
#include "lib/libsession/mon_gfx.h"
#include "lib/libsession/privsep.h"	/* MONITOR_MAX_SESSIONS */

struct session_config;
struct dev_box;

/*
 * The screen VM's size: guest-std's kernel and swm-screen with its Mesa,
 * no user session; the buffers it draws are the GPU's, outside its RAM.
 * Measured values set them; its VMM's own memory over its RAM is the
 * net VM's.
 */
#define SCREEN_VM_RAM		(512ULL << 20)
#define SCREEN_VM_VCPUS		2
#define SCREEN_VMM_MEM		(64ULL << 20)

/*
 * Its restarts wait as the net VM's do (lib/libsession/net_trunk.h): 1 s,
 * doubling to 64 s, reset once it lived 60 s.  A take counts as an end
 * and does not reset the wait.
 */
#define SCREEN_RETRY_MS		1000
#define SCREEN_BACKOFF_MS	64000
#define SCREEN_STABLE_MS	60000

/* The ends in a row whose last SCENE held a session's source: named. */
#define SCREEN_ENDS_NAMED	3

struct mon_screen {
	pid_t		pid;		/* its VMM; -1 none */
	uint64_t	gen;		/* + 1 at each start, never 0 */
	int		killed;		/* killed, not reaped */
	uint64_t	start_ms;
	struct session_restart rs;	/* its wait, said once at the cap */
	int		took;		/* taken this start: its end resets
					 * nothing */
	struct mon_gfx	gfx;		/* its vmm-gfx: pid, end pipe, cg */
	/*
	 * Each session's ends in a row whose last SCENE held its source,
	 * by the monitor's index.
	 */
	unsigned	ends[MONITOR_MAX_SESSIONS];
};

/* No screen, no vmm-gfx, no wait, no session named. */
void	mon_screen_init(struct mon_screen *s);

/*
 * Whether the screen VM can start this boot, and if not, why: 0, it
 * can.  Else the band that names why -- ALERT_SCREEN_OFF_GPU, the box
 * has no display GPU on i915 whose GPU table row allows native context,
 * with a render node (render: the display GPU's was found);
 * ALERT_SCREEN_OFF_GATE, it fails the GPU sharing gate, gate_why its
 * reason; ALERT_GPU_HANGS_OFF, hangs tripped the shared paths off,
 * whose band the trip raised -- or MON_SCREEN_OFF_DEV, a test's init or
 * byol (nohold, any verdict), which holds no GPU and raises no band.
 * None of these changes before reboot: the monitor makes no start and
 * waits for none.  why gets the log's words.
 */
#define MON_SCREEN_OFF_DEV	1U
uint32_t	mon_screen_off(const struct dev_box *box, int render,
		    int gate_ok, const char *gate_why, int tripped, char *why,
		    size_t len);

/*
 * Milliseconds until the screen VM is due to start: 0 when due now (none
 * runs, its vmm-gfx of the last start reaped, on -- mon_screen_off 0,
 * the monitor not ending -- and the wait over), MON_SCREEN_NOT_DUE when
 * it will not be.  It starts with the monitor.
 */
#define MON_SCREEN_NOT_DUE	UINT64_MAX
uint64_t	mon_screen_due_ms(const struct mon_screen *s, int on,
		    uint64_t now);

/*
 * The screen VM's VMM's config into cfg: SCREEN_NAME, SCREEN_UID --
 * refused when a user or group has it --, the signed screen image,
 * SCREEN_VM_RAM and SCREEN_VM_VCPUS, memory.max SCREEN_VM_RAM +
 * SCREEN_VMM_MEM, -G nctx, and nothing else: no network, share or disk.
 * mon_gfx_launch gives it its vmm-gfx (SCREEN_GFX_UID, -F, -I) before it,
 * the console port carries its bus.  0, or -1 with why in errbuf.
 */
int	mon_screen_config(struct session_config *cfg, const char *daemon,
	    char *errbuf, size_t errlen);

/*
 * Its three ends for the compositor (mon_sync.h, MON_SYNC_SCREEN) of this
 * start's gen on chan, each closed here, sent or not: fd[0] its bus,
 * fd[1] its vmm-gfx's frame channel, fd[2] its import channel.  0, or
 * -1 when one did not go (EAGAIN too): the monitor ends the screen.
 */
int	mon_screen_ends(const struct mon_screen *s, int chan, int fd[3]);

/* The screen started, pid, at now.  Or its start failed: wait. */
void	mon_screen_started(struct mon_screen *s, pid_t pid, uint64_t now);
void	mon_screen_start_failed(struct mon_screen *s, uint64_t now);

/* Whether the screen VM runs: started, not killed.  1 or 0. */
int	mon_screen_running(const struct mon_screen *s);

/*
 * A take: three hangs in a minute named the screen's vmm-gfx.  The
 * screen ends, its wait not reset.
 */
void	mon_screen_take(struct mon_screen *s);

/* SIGKILL to its VMM, once, and to its vmm-gfx. */
void	mon_screen_kill(struct mon_screen *s);

/*
 * Whether pid, reaped at now, is the screen's VMM: then it is gone, its
 * vmm-gfx killed, and its next start waits: RETRY, doubled for each end
 * in a row up to BACKOFF, reset when it lived STABLE and was not taken.
 * 1 or 0.
 */
int	mon_screen_reaped(struct mon_screen *s, pid_t pid, uint64_t now);

/*
 * Whether pid, reaped at now, is the screen's vmm-gfx: then the screen
 * ends too, its VMM killed: a screen with no GPU draws nothing.  1 or 0.
 */
int	mon_screen_gfx_reaped(struct mon_screen *s, pid_t pid, uint64_t now);

/* Whether the backoff came to its longest wait: 1 once, until a reset. */
int	mon_screen_capped(struct mon_screen *s);

/* A set of the monitor's slots, a bit each. */
struct mon_slots {
	uint64_t	w[(MONITOR_MAX_SESSIONS + 63) / 64];
};

static inline void
mon_slots_set(struct mon_slots *m, int i)
{
	m->w[i / 64] |= 1ULL << (i % 64);
}

static inline void
mon_slots_clear(struct mon_slots *m, int i)
{
	m->w[i / 64] &= ~(1ULL << (i % 64));
}

static inline int
mon_slots_has(const struct mon_slots *m, int i)
{
	return ((m->w[i / 64] >> (i % 64)) & 1);
}

/*
 * An end of the screen, and the sessions whose sources were in its last
 * SCENE, by the monitor's index: each one's count of ends in a row up by
 * one, every other's back to 0.  The sessions whose count came to
 * SCREEN_ENDS_NAMED into named, their counts back to 0: a hostile
 * session can feed the screen pixels that crash it.
 */
void	mon_screen_ended(struct mon_screen *s, const struct mon_slots *in_scene,
	    struct mon_slots *named);

/* The session at index idx ended: its count gone with it. */
void	mon_screen_forget(struct mon_screen *s, int idx);

#endif /* _MON_SCREEN_H_ */
