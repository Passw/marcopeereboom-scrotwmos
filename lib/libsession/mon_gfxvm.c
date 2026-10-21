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
 * The monitor's book for the gfx VM (mon_gfxvm.h; doc/design-gfx-vm.md,
 * "The monitor: start, clients, end").  The gfx VM is the monitor's own
 * child, as the net VM is: a fixed config, a fixed uid, the signed gfxvm
 * image, started with the monitor whenever its row is allowed, never at
 * a client.  On its display backend each of its four slots has a vmm-gfx
 * in dom0, native context with -S, launched before the VMM, which gets
 * each slot's socket, frame channel and end pipe as -Y.  The monitor
 * keeps the end pipes' read ends, one a slot vmm-gfx, as for a VM's.
 *
 * A client: the monitor takes a free slot, makes the port's pair, sends
 * ADD with the port's end on -W, and launches the client's VMM with
 * -G venus and the other end; it keeps neither.  After the client's VMM
 * is reaped, its DEL; the slot is free only once the gfx VM's VMM took
 * it, as the net VM's slots wait for theirs.
 *
 * Its end, any: every port hangs up, so each client's device ends and
 * its end pipe tells the monitor, which says ALERT_GPU_LOST once for it
 * (mon_gfx.h).  A slot's vmm-gfx that ends, by a take or on its own,
 * leaves its slot out until the next start; with every slot out, or a
 * slot out and no client, the gfx VM is ended.  The restart waits as the
 * net VM's does, and an end after a slot went out resets nothing, so
 * hangs cannot game the reset.
 *
 * Not thread-safe: the monitor's loop alone calls it.  Time is the
 * caller's CLOCK_MONOTONIC, milliseconds.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* SO_SNDBUFFORCE */
#endif

#include "lib/libsession/mon_gfxvm.h"
#include "lib/libsession/net_switch.h"	/* net_rights_pair */
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "vmm/vmm.h"			/* VGPU_HV_SIZE, VCON_MMIO_BASE */

#include <sys/socket.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

_Static_assert(GFXVM_SLOTS == GFXVM_GFX_UIDS,
    "a dom0 vmm-gfx uid for each of the gfx VM's slots");
_Static_assert(GFXVM_RAM <= VCON_MMIO_BASE,
    "the gfx VM's RAM ends below its first device window");
_Static_assert(GFXVM_CPU_MAX <= SESSION_CPU_MAX_PCT,
    "the gfx VM's cpu.max past the monitor's ceiling");

static const char *const	slot_names[GFXVM_SLOTS] = {
	GFXVM_SLOT_NAME "1", GFXVM_SLOT_NAME "2",
	GFXVM_SLOT_NAME "3", GFXVM_SLOT_NAME "4"
};

static void
slots_empty(struct mon_gfxvm *v)
{
	int	i;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		v->s[i].client = -1;
		v->s[i].del = 0;
		v->s[i].out = 0;
	}
}

void
mon_gfxvm_init(struct mon_gfxvm *v)
{
	int	i;

	memset(v, 0, sizeof(*v));
	v->pid = -1;
	v->ctl = -1;
	for (i = 0; i < GFXVM_SLOTS; i++)
		mon_gfx_init(&v->s[i].gfx);
	slots_empty(v);
}

uint64_t
mon_gfxvm_due_ms(const struct mon_gfxvm *v, int allowed, uint64_t now)
{
	int	i;

	if (v->pid != -1 || !allowed)
		return (MON_GFXVM_NOT_DUE);
	/* The last run's slots' vmm-gfx reaped first: their names are its. */
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (mon_gfx_busy(&v->s[i].gfx))
			return (MON_GFXVM_NOT_DUE);
	return (now >= v->next_ms ? 0 : v->next_ms - now);
}

/* A uid the monitor keeps: no user or group may have it. */
static int
uid_own(uid_t uid, const char *who, char *errbuf, size_t errlen)
{
	const char	*real;

	if ((real = session_id_real(uid)) == NULL)
		return (0);
	(void)snprintf(errbuf, errlen, "%s's uid %u is a real %s", who,
	    (unsigned)uid, real);
	return (-1);
}

int
mon_gfxvm_config(struct session_config *cfg, const char *daemon, int ctl,
    int y[GFXVM_SLOTS][3], char *errbuf, size_t errlen)
{
	int	i, k;

	if (uid_own(GFXVM_VMM_UID, "the gfx VM", errbuf, errlen) != 0)
		return (-1);
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = GFXVM_NAME;
	cfg->rootfs = "/";		/* a VM never pivots */
	cfg->daemon_path = daemon;
	cfg->kind = SESSION_KIND_VM;
	cfg->net = SESSION_NET_NONE;
	cfg->seccomp = SESSION_SECCOMP_BASIC;
	cfg->session_uid = GFXVM_VMM_UID;
	cfg->run_uid = GFXVM_VMM_UID;
	cfg->run_gid = GFXVM_VMM_UID;
	cfg->vm_ram = GFXVM_RAM;
	cfg->vm_vcpus = GFXVM_VCPUS;
	cfg->cg_mem_max = GFXVM_RAM + GFXVM_VMM_MEM;
	cfg->cg_cpu_max = GFXVM_CPU_MAX;
	cfg->bus_fd = -1;		/* none: session_launch makes none */
	cfg->gfxvm = 1;
	cfg->gfxvm_ctl = ctl;
	for (i = 0; y != NULL && i < GFXVM_SLOTS; i++)
		for (k = 0; k < 3; k++)
			cfg->gfxvm_y[i][k] = y[i][k];
	return (session_config_validate(cfg, errbuf, errlen));
}

const char *
mon_gfxvm_slot_name(int slot)
{
	return (slot >= 1 && slot <= GFXVM_SLOTS ? slot_names[slot - 1] :
	    NULL);
}

int
mon_gfxvm_slot_config(struct session_config *cfg, int slot,
    const struct mon_gfx_gpu *gpu, int fd, int ffd, char *errbuf,
    size_t errlen)
{
	if (mon_gfxvm_slot_name(slot) == NULL) {
		(void)snprintf(errbuf, errlen, "no gfx VM slot %d", slot);
		return (-1);
	}
	if (uid_own(GFXVM_GFX_UID(slot), "a gfx VM slot's vmm-gfx", errbuf,
	    errlen) != 0)
		return (-1);
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = slot_names[slot - 1];
	cfg->rootfs = "/";		/* never pivots to it */
	cfg->daemon_path = gpu->daemon;
	cfg->kind = SESSION_KIND_GFX;
	cfg->net = SESSION_NET_NONE;
	cfg->seccomp = SESSION_SECCOMP_BASIC;
	cfg->session_uid = GFXVM_GFX_UID(slot);
	cfg->run_uid = GFXVM_GFX_UID(slot);
	cfg->run_gid = GFXVM_GFX_UID(slot);
	cfg->gpu = 1;			/* the render node's group */
	cfg->vm_gpu = "nctx";
	cfg->gfx_fd = fd;
	cfg->gfx_frame = ffd;
	cfg->gfx_node = gpu->node;
	cfg->gfx_minor = gpu->minor;
	cfg->gfx_sys = gpu->sys;
	cfg->cg_mem_max = GFXVM_SLOT_IDLE;
	cfg->cg_pids_max = GFX_PIDS_MAX;
	cfg->cg_cpu_max = GFXVM_CPU_MAX;
	cfg->bus_fd = -1;
	cfg->gfxvm = 1;
	return (session_config_validate(cfg, errbuf, errlen));
}

int
mon_gfxvm_slot_mem(uint64_t ram, uint64_t *bytes)
{
	if (ram == 0)
		ram = SESSION_VM_RAM_DEFAULT;
	return (__builtin_add_overflow(ram, VGPU_HV_SIZE, bytes) ? -1 : 0);
}

int
mon_gfxvm_slot_max(int slot, uint64_t bytes)
{
	if (mon_gfxvm_slot_name(slot) == NULL)
		return (-1);
	return (session_cgroup_mem_max(SESSION_CGROUP_GFXVM_ROOT,
	    slot_names[slot - 1], bytes));
}

uint64_t
mon_gfxvm_parent_max(void)
{
	/* A client's RAM ends below the console's window, as every VM's. */
	return (GFXVM_RAM + GFXVM_VMM_MEM + GFXVM_SLOTS *
	    (VCON_MMIO_BASE + 2 * VGPU_HV_SIZE));
}

void
mon_gfxvm_started(struct mon_gfxvm *v, pid_t pid, int ctl, uint64_t now)
{
	v->pid = pid;
	v->ctl = ctl;
	v->killed = 0;
	v->took = 0;
	v->start_ms = now;
	slots_empty(v);
}

/* The next start waits: RETRY, doubled for each end in a row, capped. */
static void
backoff(struct mon_gfxvm *v, uint64_t now)
{
	uint64_t	wait;

	wait = session_backoff(&v->fails, GFXVM_RETRY_MS, GFXVM_BACKOFF_MS);
	v->next_ms = now + wait;
	v->at_cap = wait >= GFXVM_BACKOFF_MS;
}

void
mon_gfxvm_start_failed(struct mon_gfxvm *v, uint64_t now)
{
	backoff(v, now);
}

int
mon_gfxvm_ready(const struct mon_gfxvm *v)
{
	return (v->pid != -1 && !v->killed && v->ctl != -1);
}

int
mon_gfxvm_free(const struct mon_gfxvm *v)
{
	int	i;

	if (!mon_gfxvm_ready(v))
		return (0);
	for (i = 0; i < GFXVM_SLOTS; i++)
		if (v->s[i].client == -1 && !v->s[i].del && !v->s[i].out &&
		    mon_gfx_busy(&v->s[i].gfx))
			return (i + 1);
	return (0);
}

int
mon_gfxvm_add(struct mon_gfxvm *v, int slot, int client, int wire,
    int frame, uint64_t ram, uint32_t cpu)
{
	struct vgt_ctl	rec;

	if (slot < 1 || slot > GFXVM_SLOTS || client < 0 ||
	    !mon_gfxvm_ready(v) || v->s[slot - 1].client != -1 ||
	    v->s[slot - 1].del || v->s[slot - 1].out) {
		errno = EINVAL;
		return (-1);
	}
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_ADD;
	rec.slot = (uint32_t)slot;
	rec.ram = ram != 0 ? ram : SESSION_VM_RAM_DEFAULT;
	rec.cpu = cpu;
	if (vgt_ctl_send(v->ctl, &rec, wire, frame) != 0)
		return (-1);
	v->s[slot - 1].client = client;
	return (0);
}

int
mon_gfxvm_port(int sv[2])
{
	int	sz = (int)GFXVM_PORT_SNDBUF, err;

	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv) != 0)
		return (-1);
	if (setsockopt(sv[0], SOL_SOCKET, SO_SNDBUFFORCE, &sz,
	    sizeof(sz)) == 0)
		return (0);
	err = errno;
	(void)close(sv[0]);
	(void)close(sv[1]);
	sv[0] = sv[1] = -1;
	errno = err;
	return (-1);
}

int
mon_gfxvm_slot_of(const struct mon_gfxvm *v, int client)
{
	int	i;

	for (i = 0; client >= 0 && i < GFXVM_SLOTS; i++)
		if (v->s[i].client == client)
			return (i + 1);
	return (0);
}

int
mon_gfxvm_release(struct mon_gfxvm *v, int client)
{
	int	slot;

	if ((slot = mon_gfxvm_slot_of(v, client)) == 0)
		return (0);
	/* The DEL owed has no owner: the session's index is free again. */
	v->s[slot - 1].client = -1;
	if (v->pid != -1)
		v->s[slot - 1].del = 1;
	return (slot);
}

int
mon_gfxvm_dels(struct mon_gfxvm *v)
{
	struct vgt_ctl	rec;
	int		i;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		if (!v->s[i].del)
			continue;
		/* A killed one takes nothing; its reap frees the slot. */
		if (!mon_gfxvm_ready(v))
			return (0);
		memset(&rec, 0, sizeof(rec));
		rec.op = VGT_CTL_DEL;
		rec.slot = (uint32_t)(i + 1);
		if (vgt_ctl_send(v->ctl, &rec, -1, -1) != 0) {
			if (errno == EAGAIN || errno == ENOBUFS)
				return (0);
			return (-1);
		}
		v->s[i].del = 0;
	}
	return (0);
}

void
mon_gfxvm_take(struct mon_gfxvm *v, int slot)
{
	if (slot < 1 || slot > GFXVM_SLOTS)
		return;
	v->s[slot - 1].out = 1;
	v->took = 1;
	mon_gfx_kill(&v->s[slot - 1].gfx);
}

int
mon_gfxvm_end_due(const struct mon_gfxvm *v)
{
	int	i, out = 0, clients = 0;

	if (!mon_gfxvm_ready(v))
		return (0);
	for (i = 0; i < GFXVM_SLOTS; i++) {
		out += v->s[i].out != 0;
		clients += v->s[i].client != -1;
	}
	return (out == GFXVM_SLOTS || (out > 0 && clients == 0));
}

void
mon_gfxvm_kill(struct mon_gfxvm *v)
{
	int	i;

	if (v->pid > 0 && !v->killed) {
		(void)kill(v->pid, SIGKILL);
		v->killed = 1;
	}
	if (v->ctl != -1) {
		(void)close(v->ctl);
		v->ctl = -1;
	}
	for (i = 0; i < GFXVM_SLOTS; i++)
		mon_gfx_kill(&v->s[i].gfx);
}

int
mon_gfxvm_reaped(struct mon_gfxvm *v, pid_t pid, uint64_t now)
{
	if (pid <= 0 || pid != v->pid)
		return (0);
	if (v->ctl != -1) {
		(void)close(v->ctl);
		v->ctl = -1;
	}
	if (!v->took && now - v->start_ms >= GFXVM_STABLE_MS) {
		v->fails = 0;
		v->at_cap = 0;
		v->cap_said = 0;
	}
	v->pid = -1;
	v->killed = 0;
	slots_empty(v);
	backoff(v, now);
	return (1);
}

int
mon_gfxvm_slot_reaped(struct mon_gfxvm *v, pid_t pid, uint64_t now)
{
	int	i;

	for (i = 0; i < GFXVM_SLOTS; i++)
		if (mon_gfx_reaped(&v->s[i].gfx, pid, now)) {
			/*
			 * Out.  A take set took already; one the monitor or
			 * its device's end killed, the gfx VM ending, is none.
			 */
			if (mon_gfxvm_ready(v) && !v->s[i].gfx.killed)
				v->took = 1;
			v->s[i].out = 1;
			return (i + 1);
		}
	return (0);
}

int
mon_gfxvm_capped(struct mon_gfxvm *v)
{
	if (!v->at_cap || v->cap_said)
		return (0);
	v->cap_said = 1;
	return (1);
}
