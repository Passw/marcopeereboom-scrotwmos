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
 * The monitor's book for the screen VM (mon_screen.h;
 * doc/design-gfx-all-vm.md, "The screen VM").  The screen VM is the
 * monitor's own child, as the net VM and the gfx VM are: a fixed config,
 * a fixed uid, the signed screen image, swm-screen its PID 1, started
 * with the monitor while the shared paths are on.  Its vmm-gfx is a VM's
 * (mon_gfx_launch) with the screen's differences: its uid, CAP_SYS_NICE
 * kept and decision 11's refusals, and the import channel.
 *
 * Its end, any -- a crash, a kill, a take, its vmm-gfx's end -- ends both,
 * and the next start waits as the net VM's does; a take does not reset
 * the wait, so hangs cannot game it.  swm-wl reads the end on its bus and
 * draws with pixman meanwhile (decision 12).
 *
 * Not thread-safe: the monitor's loop alone calls it.  Time is the
 * caller's CLOCK_MONOTONIC, milliseconds.
 */

#include "lib/libsession/mon_screen.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_switch.h"	/* net_rec_send */
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "vmm/vmm.h"			/* VCON_MMIO_BASE */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

_Static_assert(SCREEN_VM_RAM <= VCON_MMIO_BASE,
    "the screen VM's RAM ends below its first device window");
_Static_assert(MONITOR_MAX_SESSIONS <= 64,
    "a session's bit in mon_screen_ended's mask");

void
mon_screen_init(struct mon_screen *s)
{
	memset(s, 0, sizeof(*s));
	s->pid = -1;
	mon_gfx_init(&s->gfx);
}

uint64_t
mon_screen_due_ms(const struct mon_screen *s, int on, uint64_t now)
{
	/* The last start's vmm-gfx reaped first: its name and uid are its. */
	if (s->pid != -1 || !on || mon_gfx_busy(&s->gfx))
		return (MON_SCREEN_NOT_DUE);
	return (now >= s->next_ms ? 0 : s->next_ms - now);
}

int
mon_screen_config(struct session_config *cfg, const char *daemon,
    char *errbuf, size_t errlen)
{
	const char	*real;

	if ((real = session_id_real(SCREEN_UID)) != NULL) {
		(void)snprintf(errbuf, errlen, "the screen VM's uid %u is a "
		    "real %s", (unsigned)SCREEN_UID, real);
		return (-1);
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = SCREEN_NAME;
	cfg->rootfs = "/";		/* a VM never pivots */
	cfg->daemon_path = daemon;
	cfg->kind = SESSION_KIND_VM;
	cfg->net = SESSION_NET_NONE;
	cfg->seccomp = SESSION_SECCOMP_BASIC;
	cfg->session_uid = SCREEN_UID;
	cfg->run_uid = SCREEN_UID;
	cfg->run_gid = SCREEN_UID;
	cfg->vm_ram = SCREEN_VM_RAM;
	cfg->vm_vcpus = SCREEN_VM_VCPUS;
	cfg->cg_mem_max = SCREEN_VM_RAM + SCREEN_VMM_MEM;
	cfg->vm_gpu = "nctx";
	cfg->bus_fd = -1;		/* the launch makes it */
	cfg->screen = 1;
	return (session_config_validate(cfg, errbuf, errlen));
}

int
mon_screen_ends(const struct mon_screen *s, int chan, int fd[3])
{
	struct mon_sync_rec	r;
	int			i, rc = 0;

	for (i = 0; i < 3; i++) {
		memset(&r, 0, sizeof(r));
		r.op = MON_SYNC_SCREEN;
		r.gen = s->gen;
		r.tag = MON_SYNC_SCREEN_BUS + (uint64_t)i;
		if (rc == 0 && (chan < 0 || fd[i] < 0 ||
		    net_rec_send(chan, &r, sizeof(r), fd[i]) != 0))
			rc = -1;
		if (fd[i] >= 0)
			(void)close(fd[i]);
		fd[i] = -1;
	}
	return (rc);
}

void
mon_screen_started(struct mon_screen *s, pid_t pid, uint64_t now)
{
	s->pid = pid;
	if (++s->gen == 0 || s->gen == MON_SYNC_GEN_NONE)
		s->gen = 1;
	s->killed = 0;
	s->took = 0;
	s->start_ms = now;
}

/* The next start waits: RETRY, doubled for each end in a row, capped. */
static void
backoff(struct mon_screen *s, uint64_t now)
{
	uint64_t	wait;

	wait = session_backoff(&s->fails, SCREEN_RETRY_MS, SCREEN_BACKOFF_MS);
	s->next_ms = now + wait;
	s->at_cap = wait >= SCREEN_BACKOFF_MS;
}

void
mon_screen_start_failed(struct mon_screen *s, uint64_t now)
{
	backoff(s, now);
}

int
mon_screen_running(const struct mon_screen *s)
{
	return (s->pid != -1 && !s->killed);
}

void
mon_screen_kill(struct mon_screen *s)
{
	if (s->pid > 0 && !s->killed) {
		(void)kill(s->pid, SIGKILL);
		s->killed = 1;
	}
	mon_gfx_kill(&s->gfx);
}

void
mon_screen_take(struct mon_screen *s)
{
	if (s->pid == -1)
		return;
	s->took = 1;
	mon_screen_kill(s);
}

int
mon_screen_reaped(struct mon_screen *s, pid_t pid, uint64_t now)
{
	if (pid <= 0 || pid != s->pid)
		return (0);
	/* A screen with no VMM has no use for its GPU. */
	mon_gfx_kill(&s->gfx);
	if (!s->took && now - s->start_ms >= SCREEN_STABLE_MS) {
		s->fails = 0;
		s->at_cap = 0;
		s->cap_said = 0;
	}
	s->pid = -1;
	s->killed = 0;
	backoff(s, now);
	return (1);
}

int
mon_screen_gfx_reaped(struct mon_screen *s, pid_t pid, uint64_t now)
{
	if (!mon_gfx_reaped(&s->gfx, pid, now))
		return (0);
	if (s->pid > 0 && !s->killed) {
		(void)kill(s->pid, SIGKILL);
		s->killed = 1;
	}
	return (1);
}

int
mon_screen_capped(struct mon_screen *s)
{
	if (!s->at_cap || s->cap_said)
		return (0);
	s->cap_said = 1;
	return (1);
}

uint64_t
mon_screen_ended(struct mon_screen *s, uint64_t in_scene)
{
	uint64_t	named = 0;
	int		i;

	for (i = 0; i < MONITOR_MAX_SESSIONS; i++) {
		if ((in_scene & 1ULL << i) == 0) {
			s->ends[i] = 0;
			continue;
		}
		if (++s->ends[i] >= SCREEN_ENDS_NAMED) {
			named |= 1ULL << i;
			s->ends[i] = 0;
		}
	}
	return (named);
}

void
mon_screen_forget(struct mon_screen *s, int idx)
{
	if (idx >= 0 && idx < MONITOR_MAX_SESSIONS)
		s->ends[idx] = 0;
}
