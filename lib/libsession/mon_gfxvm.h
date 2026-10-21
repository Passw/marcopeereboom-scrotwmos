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

#ifndef _MON_GFXVM_H_
#define _MON_GFXVM_H_

/*
 * mon_gfxvm -- the monitor's book for the gfx VM (doc/design-gfx-vm.md,
 * "The monitor: start, clients, end"), its display backend: the configs
 * of its VMM and of its slots' vmm-gfx in dom0, its start and its
 * restarts, the slots, each client's ADD and DEL, a slot's take, and its
 * end.  The monitor (privsep.c) launches, polls and reaps; this decides.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/mon_gfx.h"
#include "vmm/vgpu_trunk.h"		/* GFXVM_SLOTS */

struct session_config;

/*
 * The gfx VM's size (doc/design-gfx-vm.md, "Bounds"): its RAM, at most
 * VCON_MMIO_BASE's 3.25 GiB, and its VMM's own over it; its vCPUs and
 * its cpu.max, percent of one CPU; an idle slot's vmm-gfx's memory.max,
 * the share of no client.  The measure (doc/gpu.md, "The gfx VM against
 * Venus in dom0") kept them: four clients at 4K ran in this RAM, its VMM
 * at most 38 MiB over it; the role used at most 0.85 of its 4 CPUs; an
 * idle slot at most 1.7 MiB, 4.8 MiB just after its DEL.  The gfx VM's
 * own need of RAM is not measured: its VMM touches all of it.
 */
#define GFXVM_RAM		(3ULL << 30)
#define GFXVM_VMM_MEM		(64ULL << 20)
#define GFXVM_VCPUS		4
#define GFXVM_CPU_MAX		400
#define GFXVM_SLOT_IDLE		(256ULL << 20)

/* Its restarts, as the net VM's (lib/libsession/net_trunk.h). */
#define GFXVM_RETRY_MS		1000		/* the first restart's wait */
#define GFXVM_BACKOFF_MS	64000		/* the longest wait */
#define GFXVM_STABLE_MS		60000		/* lived this long: reset */

/* One slot: its vmm-gfx in dom0 and its client. */
struct mon_gfxvm_slot {
	struct mon_gfx	gfx;		/* its vmm-gfx: pid, end pipe, cg */
	int		client;		/* the monitor's session index; -1 */
	int		del;		/* its client reaped: its DEL owed */
	int		out;		/* taken, or its vmm-gfx ended: no
					 * client until the next start */
};

struct mon_gfxvm {
	pid_t			pid;	/* its VMM; -1 none */
	int			ctl;	/* -W, the monitor's end; -1 none */
	int			killed;	/* killed, not reaped: send nothing */
	uint64_t		start_ms;
	uint64_t		next_ms;	/* no start before */
	unsigned		fails;		/* ends in a row: the backoff */
	int			at_cap;		/* the last wait the longest */
	int			cap_said;	/* said once, until a reset */
	int			took;		/* a slot went out this start:
						 * its end resets nothing */
	struct mon_gfxvm_slot	s[GFXVM_SLOTS];	/* slot n at n - 1 */
};

/* No gfx VM, no slot vmm-gfx, no wait. */
void	mon_gfxvm_init(struct mon_gfxvm *v);

/*
 * Milliseconds until a gfx VM is due to start: 0 when due now (none
 * runs, allowed -- its row allowed and the shared paths on -- and the wait
 * over), MON_GFXVM_NOT_DUE when none will be.  So it starts with the
 * monitor, not at its first client (decision 8).
 */
#define MON_GFXVM_NOT_DUE	UINT64_MAX
uint64_t	mon_gfxvm_due_ms(const struct mon_gfxvm *v, int allowed,
		    uint64_t now);

/*
 * The gfx VM's VMM's config into cfg: GFXVM_NAME, GFXVM_VMM_UID -- refused
 * when a user or group has it --, the signed gfxvm image, GFXVM_RAM and
 * GFXVM_VCPUS, memory.max GFXVM_RAM + GFXVM_VMM_MEM, cpu.max
 * GFXVM_CPU_MAX, -W ctl and each slot's -Y (y[n - 1]: its socket, frame
 * channel and end pipe's write end), under the role's parent cgroup.
 * 0, or -1 with why in errbuf.
 */
int	mon_gfxvm_config(struct session_config *cfg, const char *daemon,
	    int ctl, int y[GFXVM_SLOTS][3], char *errbuf, size_t errlen);

/*
 * Slot slot's vmm-gfx's config into cfg, as mon_gfx_config's for a VM's,
 * on its socket end fd and frame channel end ffd: "gfxvm-slot<n>", -G nctx
 * and -S (decision 40), GFXVM_GFX_UID(slot) -- refused when a user or
 * group has it --, memory.max GFXVM_SLOT_IDLE, cpu.max GFXVM_CPU_MAX,
 * under the role's parent cgroup.  0, or -1 with why in errbuf.
 */
int	mon_gfxvm_slot_config(struct session_config *cfg, int slot,
	    const struct mon_gfx_gpu *gpu, int fd, int ffd, char *errbuf,
	    size_t errlen);

/* Slot slot's cgroup name, "gfxvm-slot<n>"; NULL out of range. */
const char	*mon_gfxvm_slot_name(int slot);

/*
 * A slot's memory.max with a client of guest RAM ram (0 the default):
 * its RAM and VGPU_HV_SIZE, as vmm-gfx's.  0, or -1 on overflow.
 */
int	mon_gfxvm_slot_mem(uint64_t ram, uint64_t *bytes);

/*
 * Slot slot's vmm-gfx's memory.max, bytes: a client's at its ADD
 * (mon_gfxvm_slot_mem), GFXVM_SLOT_IDLE once its DEL is taken.  0 or -1.
 */
int	mon_gfxvm_slot_max(int slot, uint64_t bytes);

/*
 * The role's parent cgroup's memory.max: the gfx VM's RAM and its VMM's,
 * each slot's most with a client, and VGPU_HV_SIZE a slot for the maps
 * a client keeps past a run ("Bounds").
 */
uint64_t	mon_gfxvm_parent_max(void);

/* A gfx VM started, pid and ctl, at now: every slot empty and in. */
void	mon_gfxvm_started(struct mon_gfxvm *v, pid_t pid, int ctl,
	    uint64_t now);
/* The start failed: wait before the next, as after an end. */
void	mon_gfxvm_start_failed(struct mon_gfxvm *v, uint64_t now);

/* Whether a gfx VM runs and takes ADDs: started, not killed.  1 or 0. */
int	mon_gfxvm_ready(const struct mon_gfxvm *v);

/*
 * The first free slot, 1 to GFXVM_SLOTS: no client, no DEL owed, not
 * out, its vmm-gfx running; 0 none, or no gfx VM ready.  A slot is free
 * again only after the gfx VM's VMM took its DEL.
 */
int	mon_gfxvm_free(const struct mon_gfxvm *v);

/*
 * The ADD of client (the monitor's session index) into slot, with its
 * guest RAM, its cpu.max (percent, 0 none), wire, its port's end, and
 * frame, the VMM's end of its compositor's frame channel or -1, sent on
 * ctl.  0: the slot is client's; -1 with errno: not sent, the
 * slot still free.
 */
int	mon_gfxvm_add(struct mon_gfxvm *v, int slot, int client, int wire,
	    int frame, uint64_t ram, uint32_t cpu);

/*
 * A client's port pair into sv, close-on-exec: sv[0] the gfx VM's VMM's,
 * taking no descriptor, its send buffer forced to GFXVM_PORT_SNDBUF
 * (SO_SNDBUFFORCE, the monitor's root work) so an honest client's
 * replies wait in it; sv[1] the client's VMM's, taking one.  0, or -1
 * with errno and neither end open.
 */
int	mon_gfxvm_port(int sv[2]);

/* client's slot, 1 to GFXVM_SLOTS, or 0 when it holds none. */
int	mon_gfxvm_slot_of(const struct mon_gfxvm *v, int client);

/*
 * client was reaped: its slot's DEL owed, sent by mon_gfxvm_dels, and the
 * slot no longer client's, so its index may serve another session.
 * With no gfx VM running the slot is free at once: a fresh one holds
 * nothing.  Its slot, or 0 when it held none.
 */
int	mon_gfxvm_release(struct mon_gfxvm *v, int client);

/*
 * Each owed DEL onto ctl: sent, its slot free; EAGAIN, owed still.  0,
 * or -1 when a send failed otherwise: the monitor kills the gfx VM.
 */
int	mon_gfxvm_dels(struct mon_gfxvm *v);

/*
 * A take of slot (decision 9): the slot out until the next start, its
 * vmm-gfx killed by the monitor.  Its client loses its GPU through its
 * own device's end.
 */
void	mon_gfxvm_take(struct mon_gfxvm *v, int slot);

/*
 * Whether the gfx VM is to end: running, and every slot out, or a slot
 * out and no client in any.  The end goes through the backoff, and,
 * after a slot went out, does not reset it.  1 or 0.
 */
int	mon_gfxvm_end_due(const struct mon_gfxvm *v);

/* SIGKILL to its VMM, once, and to each slot's vmm-gfx; ctl closed. */
void	mon_gfxvm_kill(struct mon_gfxvm *v);

/*
 * Whether pid, reaped at now, is the gfx VM's VMM: then it is gone, every
 * slot empty, each owed DEL dropped, and its next start waits: RETRY,
 * doubled for each end in a row up to BACKOFF, reset when it lived
 * STABLE and no slot went out.  1 or 0.
 */
int	mon_gfxvm_reaped(struct mon_gfxvm *v, pid_t pid, uint64_t now);

/*
 * Whether pid, reaped at now, is a slot's vmm-gfx: then that slot is out
 * until the next start.  The slot, or 0.
 */
int	mon_gfxvm_slot_reaped(struct mon_gfxvm *v, pid_t pid, uint64_t now);

/*
 * Whether the backoff came to its longest wait: 1 once, until it resets.
 */
int	mon_gfxvm_capped(struct mon_gfxvm *v);

#endif /* _MON_GFXVM_H_ */
