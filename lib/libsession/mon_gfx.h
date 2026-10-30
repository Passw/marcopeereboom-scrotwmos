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

#ifndef _MON_GFX_H_
#define _MON_GFX_H_

/*
 * mon_gfx -- the monitor's book for one VM's vmm-gfx
 * (doc/design-vmm-gfx.md, "How it starts", "When vmm-gfx ends"): its
 * config, the start order, the end pipe, the reap and the alert's rule.
 * The monitor's loop polls the end pipe and reaps; this decides.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

struct session_config;

/*
 * How long a vmm-gfx reaped while its VMM is still active waits to be
 * judged, in ms: a VMM that ended its device on its way out (-R and -E
 * closed, then its guest's RAM and its KVM VM torn down) is reaped within
 * it, and its vmm-gfx's end is then no loss.
 */
#define MON_GFX_JUDGE_MS	5000

/*
 * vmm-gfx's tasks, its pids.max: four times the most the measure saw,
 * 22 on Venus (5 on native context), a multiple of 64 above it
 * (doc/design-vmm-gfx.md, "Bounds").
 */
#define GFX_PIDS_MAX	128

/* One VM's vmm-gfx, in its session's slot. */
struct mon_gfx {
	pid_t		pid;		/* vmm-gfx; -1 none, or reaped */
	int		end;		/* the end pipe's read end; -1 none */
	int		killed;		/* the monitor killed it */
	int		woke;		/* the end pipe had its event */
	int		gone;		/* reaped, not yet judged */
	int		cg;		/* its cgroup, still to remove */
	uint64_t	gone_ms;	/* when, the monitor's clock */
};

/* Where the monitor found vmm-gfx and the display GPU's render node. */
struct mon_gfx_gpu {
	const char	*daemon;	/* the binary; NULL when not found */
	const char	*node;		/* /dev/dri/renderD<minor> */
	int		 minor;		/* -1: no render node */
	const char	*sys;		/* /sys */
};

/* No vmm-gfx, nothing open. */
void	mon_gfx_init(struct mon_gfx *g);

/*
 * Whether path, a VM's -G, is a 3D one, vmm-gfx's: nctx or venus.  1 or
 * 0.
 */
int	mon_gfx_path(const char *path);

/*
 * The config of the vmm-gfx of VM vm in slot, on socket end fd and frame
 * channel end ffd (0: none, no -F), into cfg: SESSION_KIND_GFX, -G the
 * VM's path, its uid SESSION_GFX_UID(slot) -- refused when a user or
 * group has it --, memory.max the VM's guest RAM and VGPU_HV_SIZE
 * (refused when the sum overflows), pids.max GFX_PIDS_MAX, cpu.max and
 * cpu.weight the VM's own, the render node and sysfs of gpu.  0, or -1
 * with why in errbuf.
 */
int	mon_gfx_config(struct session_config *cfg,
	    const struct session_config *vm, int slot,
	    const struct mon_gfx_gpu *gpu, int fd, int ffd, char *errbuf,
	    size_t errlen);

/*
 * A vmm-gfx's memory.max for a guest of RAM ram (0 the default): the
 * RAM and VGPU_HV_SIZE.  0, or -1 on overflow.
 */
int	mon_gfx_mem(uint64_t ram, uint64_t *bytes);

/*
 * What every vmm-gfx's config has, into cfg: SESSION_KIND_GFX named
 * name, uid its uid (session_uid_own, who for the refusal), the render
 * node and sysfs of gpu, the socket end fd and frame channel end ffd,
 * pids.max GFX_PIDS_MAX.  0, or -1 with why in errbuf.  The caller adds
 * its -G path, memory.max and CPU, and validates.
 */
int	mon_gfx_fill(struct session_config *cfg, const char *name, uid_t uid,
	    const char *who, const struct mon_gfx_gpu *gpu, int fd, int ffd,
	    char *errbuf, size_t errlen);

/*
 * Launch VM vm through launch, as session_launch does, and its vmm-gfx
 * first when vm->vm_gpu is a 3D path (nctx, venus): the socket pair
 * (end 0 the VMM's, taking descriptors; end 1 vmm-gfx's, taking none),
 * the end pipe, the frame channel's pair of the same kind (end 0 the
 * compositor's, end 1 vmm-gfx's), close-on-exec, vmm-gfx launched with
 * its two ends alone, as -R and -F, then the VMM with end 0 as -R and
 * the pipe's write end as -E.  The monitor keeps the pipe's read end in
 * g and no socket end but the frame channel's end 0, in vm->gfx_frame
 * once the VMM is launched, for the CREATE answer; 0 when there is none.
 * A frame channel that cannot be made leaves vmm-gfx without -F, the VM
 * on its path, and one line.  A vmm-gfx that cannot start leaves the VM
 * -G none and *alert ALERT_GPU_LOST; a VMM that cannot start, its
 * vmm-gfx killed.  The VMM's pid, or -1.
 */
pid_t	mon_gfx_launch(struct mon_gfx *g, struct session_config *vm,
	    int slot, const struct mon_gfx_gpu *gpu,
	    pid_t (*launch)(struct session_config *), uint32_t *alert);

/* SIGKILL to vmm-gfx, once; the end pipe closed, never read. */
void	mon_gfx_kill(struct mon_gfx *g);

/*
 * Any event on the end pipe -- readable, hang-up, error -- is the end
 * of the VM's GPU device: vmm-gfx killed, the pipe closed unread.
 */
void	mon_gfx_end_event(struct mon_gfx *g);

/*
 * A client of the gfx VM (doc/design-gfx-vm.md, "The client's side"):
 * no vmm-gfx of its own, its end pipe's read end alone, end.
 */
void	mon_gfx_client(struct mon_gfx *g, int end);
/*
 * Any event on such a client's end pipe at now_ms is its GPU device's
 * end: the pipe closed unread, and judged as a vmm-gfx's reap is, so
 * ALERT_GPU_LOST once while its VMM still runs MON_GFX_JUDGE_MS on.
 */
void	mon_gfx_client_end(struct mon_gfx *g, uint64_t now_ms);

/*
 * Whether pid, reaped at now_ms, is g's vmm-gfx: then it is gone.  1 or
 * 0.
 */
int	mon_gfx_reaped(struct mon_gfx *g, pid_t pid, uint64_t now_ms);

/*
 * At each pass, after its reaps: ALERT_GPU_LOST when vmm-gfx ended while
 * its VMM runs -- reaped and not killed by the monitor, or killed for its
 * end pipe's event -- and the VMM is still active (vm_active)
 * MON_GFX_JUDGE_MS after the reap; 0 while it waits, or when the VMM went
 * first.  Once for the VM: its vmm-gfx is reaped once, and never started
 * again.
 */
uint32_t	mon_gfx_judge(struct mon_gfx *g, int vm_active,
		    uint64_t now_ms);

/* Whether vmm-gfx is still to reap.  1 or 0. */
int	mon_gfx_busy(const struct mon_gfx *g);

/*
 * Whether vmm-gfx's cgroup goes now, said once: vmm-gfx was launched and
 * is reaped, and its VMM is no longer active (vm_active 0).  The blobs
 * the VMM still maps after vmm-gfx's end stay charged to that cgroup, in
 * its memory.current and under its memory.max, until the VMM's reap
 * (doc/design-vmm-gfx.md, "When vmm-gfx ends").  1 or 0.
 */
int	mon_gfx_cgroup_ends(struct mon_gfx *g, int vm_active);

/*
 * Whether a slot holds its own -- its name, which vmm-gfx's cgroup is
 * under, and its uid: while its VMM is active (vm_active) or its vmm-gfx
 * is still to reap.  No other session takes the slot or the name until
 * then.  1 or 0.
 */
int	mon_gfx_holds(const struct mon_gfx *g, int vm_active);

#endif /* _MON_GFX_H_ */
