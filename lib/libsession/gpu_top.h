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

#ifndef _SESSION_GPU_TOP_H_
#define _SESSION_GPU_TOP_H_

/*
 * gpu_top -- F2's GPU, the display GPU's busy (GPU_TOP, helper.h).  The
 * monitor's half: i915's perf PMU, each engine's busy counter as
 * intel_gpu_top opens it, and every process's DRM clients from
 * /proc/<pid>/fdinfo, each its owner by its cgroup, each client's busy
 * since the last sample added to its owner's.  The compositor's half:
 * two samples into percents.  The paths are a root's (sysroot,
 * procroot) and the perf calls ops, so a test runs both on fakes.  xe
 * has no PMU here: its clients alone are read.
 *
 * The walk runs in the monitor's loop, which the compositor waits on, so
 * it has a budget a call: at most GPU_TOP_PROCS processes opened,
 * GPU_TOP_FDS descriptors looked at and GPU_TOP_FDINFOS fdinfo files
 * read, and of each a quarter for one owner, so no session's processes
 * or clients crowd out another's; each owner keeps at most
 * GPU_TOP_OWNER_CLIENTS clients.  What the budget leaves is counted.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/helper.h"

#define GPU_TOP_NONE	(-1)	/* a busy not known: F2_NONE */

#define GPU_TOP_PROCS		1024	/* processes opened a call */
#define GPU_TOP_FDS		8192	/* descriptors looked at a call */
#define GPU_TOP_FDINFOS		512	/* DRM descriptors' fdinfo read */
#define GPU_TOP_OWNER_SHARE	4	/* one owner's: a quarter of each */
#define GPU_TOP_OWNER_CLIENTS	32	/* clients an owner keeps */

/* The perf calls: NULL is the kernel's. */
struct gpu_top_ops {
	int		(*open)(uint32_t type, uint64_t config, int cpu);
	ssize_t		(*read)(int, void *, size_t);
};

/* i915's PMU, its engines' busy events open; n 0 none. */
struct gpu_top_pmu {
	int		fd[HELPER_GPU_ENGINES];
	char		name[HELPER_GPU_ENGINES][HELPER_GPU_ENGINE_NAME];
	int		n;
	int		opened;		/* tried since the last close */
};

/* A DRM client: its fdinfo's counters as last read. */
struct gpu_top_client {
	uint64_t	id;		/* drm-client-id */
	uint64_t	busy[HELPER_GPU_CLASSES];	/* ns, xe cycles */
	uint64_t	total[HELPER_GPU_CLASSES];	/* xe's; 0 i915 */
	uint32_t	cap[HELPER_GPU_CLASSES];	/* 0: the class absent */
	uint32_t	gen;		/* the sample it was last seen in */
};

/* An owner: its clients and their busy summed, ns per engine. */
struct gpu_top_owner {
	char			name[SESSION_NAME_MAX];	/* "" dom0 */
	int			used;
	uint64_t		busy[HELPER_GPU_CLASSES];
	int			n;
	struct gpu_top_client	c[GPU_TOP_OWNER_CLIENTS];
	int			procs, fds, fdinfos;	/* this call's */
};

/* The budget a call: GPU_TOP_*'s, smaller in a test. */
struct gpu_top_budget {
	int		procs, fds, fdinfos;
};

/* The monitor's: the PMU, the owners, and this call's spend. */
struct gpu_top {
	struct gpu_top_pmu	pmu;
	struct gpu_top_budget	b;
	uint32_t		gen;
	uint64_t		ns;		/* the last sample's; 0 none */
	uint64_t		dt;		/* this call's since it */
	struct gpu_top_owner	o[HELPER_GPU_OWNERS];
	int			procs, fds, fdinfos;
	uint32_t		more;
};

/* g empty, its budget GPU_TOP_*'s. */
void	gpu_top_init(struct gpu_top *g);
/*
 * F2 closed: the owners forgotten, the PMU's events kept open for the
 * engines' graphs (gpu_top_engines); a PMU not opened is tried again.
 */
void	gpu_top_end(struct gpu_top *g);
/*
 * The engines alone at ns into *t, F2 open or not: the PMU opened on the
 * first and read, one read an engine; no process walked, no owner.
 */
void	gpu_top_engines(struct gpu_top *g, const char *sysroot,
	    const struct gpu_top_ops *, uint64_t ns, struct helper_gpu_top *t);

/*
 * One sample at ns into *t: the PMU opened on the first and read, then
 * the clients of every process under procroot, within the budget.
 */
typedef const char *(*gpu_top_slot_fn)(const char *slot, void *arg);
void	gpu_top_sample(struct gpu_top *g, const char *sysroot,
	    const char *procroot, const struct gpu_top_ops *, gpu_top_slot_fn,
	    void *arg, uint64_t ns, struct helper_gpu_top *t);

/*
 * The busy events of sysroot's bus/event_source/devices/i915 opened, the
 * engines in i915's class order (rcs, bcs, vcs, vecs, ccs), once until a
 * close: no PMU, no events, or none opened leaves n 0.
 */
void	gpu_top_pmu_init(struct gpu_top_pmu *);
void	gpu_top_pmu_open(struct gpu_top_pmu *, const char *sysroot,
	    const struct gpu_top_ops *);
void	gpu_top_pmu_close(struct gpu_top_pmu *);
/* Each engine's counter into t->eng; one not read is left out. */
void	gpu_top_pmu_read(const struct gpu_top_pmu *,
	    const struct gpu_top_ops *, struct helper_gpu_top *t);

/*
 * The owner of a process from its /proc/<pid>/cgroup text into owner: a
 * session's (scrotwm/<name>), a VM's by its vmm-gfx (scrotwm-gfx/<name>),
 * a gfx VM slot's client's (scrotwm-gfxvm/<slot>, by slot, NULL none);
 * "" dom0's, the screen's vmm-gfx and any other.
 */
void	gpu_top_owner(const char *cgroup, gpu_top_slot_fn, void *arg,
	    char owner[SESSION_NAME_MAX]);

/* One fdinfo's text into *c: 1 an i915 or xe client, 0 not. */
int	gpu_top_fdinfo(const char *text, struct gpu_top_client *c);

/*
 * One process, through its /proc directory's descriptor dfd, so a pid
 * reused mid-read is never another's: its owner, then its DRM clients,
 * within g's budget.  The walk's, and a test's.
 */
void	gpu_top_process(struct gpu_top *g, int dfd, gpu_top_slot_fn,
	    void *arg);

/*
 * The compositor's: engine i's busy between was and now, tenths of a
 * percent, or GPU_TOP_NONE (no earlier sample, not the same engine).
 */
int	gpu_top_engine(const struct helper_gpu_top *was,
	    const struct helper_gpu_top *now, uint32_t i);
/*
 * owner's ("" dom0's) busy between was and now: its busiest engine
 * class's, tenths of a percent, at most 1000; GPU_TOP_NONE when it is not
 * in both, or its count went back.
 */
int	gpu_top_owner_busy(const struct helper_gpu_top *was,
	    const struct helper_gpu_top *now, const char *owner);

/*
 * The compositor's last minute of each engine, a sample a second on the
 * rings' tick, F2 open or not (gpu_top_engines), kept by the engine's
 * name: an engine not read one second costs its own second alone.  ms
 * of the last push; 0 none.
 */
#define GPU_TOP_HIST	60
struct gpu_top_hist {
	char		name[HELPER_GPU_ENGINES][HELPER_GPU_ENGINE_NAME];
	int		v[HELPER_GPU_ENGINES][GPU_TOP_HIST];	/* oldest first */
	int		n[HELPER_GPU_ENGINES];
	uint64_t	ms;
};

/*
 * One sample at ms onto h: first a GPU_TOP_NONE for each whole second
 * since the last push past the first, a tick missed, onto every engine
 * kept; then each of now's engines' busy (gpu_top_engine), one
 * new to h in a slot no engine of now holds, from empty; an engine kept
 * but not in now, a GPU_TOP_NONE.
 */
void	gpu_top_hist_push(struct gpu_top_hist *h,
	    const struct helper_gpu_top *was, const struct helper_gpu_top *now,
	    uint64_t ms);
/* name's history in h, its length in *n; NULL, *n 0, when none. */
const int *gpu_top_hist_of(const struct gpu_top_hist *h, const char *name,
	    int *n);

#endif /* _SESSION_GPU_TOP_H_ */
