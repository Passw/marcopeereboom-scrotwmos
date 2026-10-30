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
 * The monitor's book for a VM's vmm-gfx (mon_gfx.h).  The order of a
 * start (doc/design-vmm-gfx.md, decision 2): the socket pair, the end pipe
 * and the frame channel's pair (doc/design-vm-frames.md) first, then
 * vmm-gfx, then the VMM; the monitor keeps the pipe's read end alone, and
 * the compositor's end of the frame channel only until the CREATE answer
 * carries it.  Each launch's child keeps only what its config names
 * (session_bus_fds): vmm-gfx its socket end and its frame channel's end,
 * the VMM its own end and the pipe's write end; every other descriptor
 * here is close-on-exec.  The end (decisions 7, 12): any event on the
 * pipe kills vmm-gfx; a vmm-gfx that ends while its VM runs takes the
 * VM's GPU, and the user is told once.  It is never started again for
 * that VM.  Its cgroup goes at the later of the two reaps, vmm-gfx's and
 * the VMM's: the VMM's mappings keep its blobs, charged to it, until then.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* pipe2 */
#endif

#include "lib/libsession/mon_gfx.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/privsep.h"	/* MONITOR_MAX_SESSIONS */
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "vmm/vmm.h"			/* VGPU_HV_SIZE */

#include <sys/socket.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

_Static_assert(SESSION_GFX_UIDS >= MONITOR_MAX_SESSIONS,
    "a vmm-gfx uid for each of the monitor's slots");

void
mon_gfx_init(struct mon_gfx *g)
{
	memset(g, 0, sizeof(*g));
	g->pid = -1;
	g->end = -1;
}

int
mon_gfx_config(struct session_config *cfg, const struct session_config *vm,
    int slot, const struct mon_gfx_gpu *gpu, int fd, int ffd, char *errbuf,
    size_t errlen)
{
	uint64_t	 ram;
	uid_t		 uid;

	/* The screen's is the monitor's own, of no slot (mon_screen.h). */
	if (vm->screen)
		uid = SCREEN_GFX_UID;
	else if (slot < 0 || (unsigned)slot >= SESSION_GFX_UIDS) {
		(void)snprintf(errbuf, errlen, "slot %d has no vmm-gfx uid",
		    slot);
		return (-1);
	} else
		uid = SESSION_GFX_UID(slot);
	/*
	 * Its memory: the VM's guest RAM and the virtual GPU's host-visible
	 * region, the most host GPU memory the guest maps at once (decision
	 * 6, reopened by the measure).  A sum past 64 bits is no bound.
	 */
	if (mon_gfx_mem(vm->vm_ram, &ram) != 0) {
		(void)snprintf(errbuf, errlen, "guest RAM %llu and the GPU's "
		    "region overflow memory.max",
		    (unsigned long long)vm->vm_ram);
		return (-1);
	}
	/* Its cgroup: scrotwm-gfx/<name>. */
	if (mon_gfx_fill(cfg, vm->screen ? SCREEN_GFX_NAME : vm->name, uid,
	    "vmm-gfx", gpu, fd, ffd, errbuf, errlen) != 0)
		return (-1);
	cfg->vm_gpu = vm->vm_gpu;
	/* Its CPU the VM's own. */
	cfg->cg_mem_max = ram;
	cfg->cg_cpu_max = vm->cg_cpu_max;
	cfg->cg_cpu_weight = vm->cg_cpu_weight;
	/* The screen's: its import channel's end (mon_gfx_launch). */
	cfg->screen = vm->screen;
	cfg->gfx_import = vm->screen ? vm->gfx_import : 0;
	return (session_config_validate(cfg, errbuf, errlen));
}

int
mon_gfx_mem(uint64_t ram, uint64_t *bytes)
{
	if (ram == 0)
		ram = SESSION_VM_RAM_DEFAULT;
	return (__builtin_add_overflow(ram, VGPU_HV_SIZE, bytes) ? -1 : 0);
}

int
mon_gfx_fill(struct session_config *cfg, const char *name, uid_t uid,
    const char *who, const struct mon_gfx_gpu *gpu, int fd, int ffd,
    char *errbuf, size_t errlen)
{
	if (session_uid_own(uid, who, errbuf, errlen) != 0)
		return (-1);
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = name;
	cfg->rootfs = "/";		/* never pivots to it */
	cfg->daemon_path = gpu->daemon;
	cfg->kind = SESSION_KIND_GFX;
	cfg->net = SESSION_NET_NONE;
	cfg->seccomp = SESSION_SECCOMP_BASIC;
	cfg->session_uid = uid;
	cfg->run_uid = uid;
	cfg->run_gid = uid;
	cfg->gpu = 1;			/* the render node's group */
	cfg->gfx_fd = fd;
	cfg->gfx_frame = ffd;
	cfg->gfx_node = gpu->node;
	cfg->gfx_minor = gpu->minor;
	cfg->gfx_sys = gpu->sys;
	/* Its tasks four times the measure's peak. */
	cfg->cg_pids_max = GFX_PIDS_MAX;
	cfg->bus_fd = -1;
	return (0);
}

int
mon_gfx_path(const char *path)
{
	return (path != NULL && (strcmp(path, "nctx") == 0 ||
	    strcmp(path, "venus") == 0));
}

static void
close_if(int *fd)
{
	if (*fd >= 0)
		(void)close(*fd);
	*fd = -1;
}

pid_t
mon_gfx_launch(struct mon_gfx *g, struct session_config *vm, int slot,
    const struct mon_gfx_gpu *gpu, pid_t (*launch)(struct session_config *),
    uint32_t *alert)
{
	struct session_config	gcfg;
	char			errbuf[256];
	pid_t			pid, gpid;
	int			sv[2] = { -1, -1 }, ep[2] = { -1, -1 };
	int			fp[2] = { -1, -1 }, ip[2] = { -1, -1 };

	*alert = 0;
	if (!mon_gfx_path(vm->vm_gpu))
		return (launch(vm));
	if (gpu->daemon == NULL || gpu->minor < 0)
		(void)snprintf(errbuf, sizeof(errbuf), "%s",
		    gpu->daemon == NULL ? "no vmm-gfx the monitor may run" :
		    "no render node on the display GPU");
	else if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, sv) != 0 ||
	    pipe2(ep, O_CLOEXEC) != 0)
		(void)snprintf(errbuf, sizeof(errbuf), "its socket or end "
		    "pipe: %s", strerror(errno));
	else {
		/*
		 * The frame channel (doc/design-vm-frames.md, decision 3), of
		 * the same kind: end 0 the compositor's, taking descriptors;
		 * end 1 vmm-gfx's, taking none.  Without it the VM keeps its
		 * path and its frames are copied: a line, no alert.
		 */
		if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fp) != 0)
			warnx("gpu: %s: vmm-gfx: its frame channel: %s; its "
			    "frames copied", vm->name, strerror(errno));
		/*
		 * The screen's import channel (doc/design-gfx-all-vm.md,
		 * decision 5): end 0 the compositor's, taking none; end 1
		 * vmm-gfx's, which alone takes descriptors.  The screen has
		 * no use without it, nor without its frame channel.
		 */
		if (vm->screen && fp[1] >= 0 && net_rights_pair(SOCK_SEQPACKET,
		    NET_RIGHTS_OFF_0, ip) != 0)
			warnx("gpu: %s: vmm-gfx: its import channel: %s",
			    vm->name, strerror(errno));
		vm->gfx_import = ip[1] >= 0 ? ip[1] : 0;
		if (vm->screen && ip[1] < 0)
			(void)snprintf(errbuf, sizeof(errbuf), "no frame "
			    "channel or no import channel");
		else if (mon_gfx_config(&gcfg, vm, slot, gpu, sv[1],
		    fp[1] >= 0 ? fp[1] : 0, errbuf, sizeof(errbuf)) == 0) {
			if ((gpid = launch(&gcfg)) < 0)
				(void)snprintf(errbuf, sizeof(errbuf), "the "
				    "launch failed");
			else {
				g->pid = gpid;
				g->killed = g->woke = g->gone = 0;
				g->cg = 1;
				g->end = ep[0];
			}
		}
	}
	/* vmm-gfx has its ends, or nobody does. */
	close_if(&sv[1]);
	close_if(&fp[1]);
	close_if(&ip[1]);
	vm->gfx_import = 0;
	if (g->pid == -1) {
		close_if(&sv[0]);
		close_if(&fp[0]);
		close_if(&ip[0]);
		close_if(&ep[0]);
		close_if(&ep[1]);
		/* The screen with no GPU draws nothing: not started. */
		if (vm->screen) {
			warnx("gpu: %s: vmm-gfx: %s; not started", vm->name,
			    errbuf);
			*alert = ALERT_GPU_LOST;
			return (-1);
		}
		/* The next path down, with an alert (decision 11). */
		warnx("gpu: %s: vmm-gfx: %s; no GPU given", vm->name, errbuf);
		vm->vm_gpu = "none";
		*alert = ALERT_GPU_LOST;
		return (launch(vm));
	}
	vm->gfx_fd = sv[0];
	vm->gfx_end = ep[1];
	pid = launch(vm);
	/* The VMM has its end and the pipe's write end, or nobody does. */
	close_if(&vm->gfx_fd);
	close_if(&vm->gfx_end);
	vm->gfx_fd = vm->gfx_end = 0;
	/*
	 * The compositor's end, never the VMM's: into the VM's config after
	 * its launch, for the CREATE answer, whose sender closes it.
	 */
	if (pid < 0) {
		close_if(&fp[0]);
		close_if(&ip[0]);
		mon_gfx_kill(g);
	}
	vm->gfx_frame = fp[0] >= 0 ? fp[0] : 0;
	vm->gfx_import = ip[0] >= 0 ? ip[0] : 0;
	return (pid);
}

void
mon_gfx_kill(struct mon_gfx *g)
{
	if (g->pid > 0 && !g->killed) {
		(void)kill(g->pid, SIGKILL);
		g->killed = 1;
	}
	close_if(&g->end);
}

void
mon_gfx_end_event(struct mon_gfx *g)
{
	g->woke = 1;
	mon_gfx_kill(g);
}

void
mon_gfx_client(struct mon_gfx *g, int end)
{
	mon_gfx_init(g);
	g->end = end;
}

void
mon_gfx_client_end(struct mon_gfx *g, uint64_t now_ms)
{
	if (g->end < 0)
		return;
	close_if(&g->end);
	/* After the monitor's take (killed), its own act: no loss judged. */
	g->woke = !g->killed;
	g->gone = 1;
	g->gone_ms = now_ms;
}

int
mon_gfx_reaped(struct mon_gfx *g, pid_t pid, uint64_t now_ms)
{
	if (pid <= 0 || pid != g->pid)
		return (0);
	g->pid = -1;
	g->gone = 1;
	g->gone_ms = now_ms;
	return (1);
}

uint32_t
mon_gfx_judge(struct mon_gfx *g, int vm_active, uint64_t now_ms)
{
	if (!g->gone)
		return (0);
	/*
	 * The VM's end, or a VMM that never started; or the monitor's own
	 * kill.  A VMM may be on its way out: it closes -R and -E before its
	 * exit tears down its guest, so vmm-gfx can be reaped first.
	 */
	if (!vm_active || (g->killed && !g->woke)) {
		g->gone = 0;
		return (0);
	}
	if (now_ms - g->gone_ms < MON_GFX_JUDGE_MS)
		return (0);
	g->gone = 0;
	return (ALERT_GPU_LOST);
}

int
mon_gfx_busy(const struct mon_gfx *g)
{
	return (g->pid > 0);
}

int
mon_gfx_cgroup_ends(struct mon_gfx *g, int vm_active)
{
	if (!g->cg || vm_active || mon_gfx_busy(g))
		return (0);
	g->cg = 0;
	return (1);
}

int
mon_gfx_holds(const struct mon_gfx *g, int vm_active)
{
	return (vm_active || mon_gfx_busy(g));
}
