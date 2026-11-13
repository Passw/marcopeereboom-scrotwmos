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
 * test_gpu_top -- F2's GPU (lib/libsession/gpu_top.c) on fakes: i915's and
 * xe's fdinfo; a process's owner by its cgroup; i915's PMU in a fake
 * sysfs, its events opened in class order through fake perf calls; the
 * DRM clients of a fake /proc, each id once, summed by owner, one owner's
 * many never another's loss; the walk's budget; a process read through
 * its directory's descriptor; two samples into busy.
 */

#include "lib/libsession/gpu_top.h"
#include "tally.h"

#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	root[256];	/* mkdtemp's */

/* root/path made, its directories with it, holding text. */
static void
put(const char *path, const char *text)
{
	char	full[PATH_MAX], *s;
	FILE	*f;

	(void)snprintf(full, sizeof(full), "%s/%s", root, path);
	for (s = full + strlen(root) + 1; (s = strchr(s, '/')) != NULL; s++) {
		*s = '\0';
		(void)mkdir(full, 0700);
		*s = '/';
	}
	if ((f = fopen(full, "w")) == NULL)
		err(1, "%s", full);
	(void)fputs(text, f);
	(void)fclose(f);
}

/* root/path a link to to, its directories made. */
static void
link_to(const char *path, const char *to)
{
	char	full[PATH_MAX], *s;

	(void)snprintf(full, sizeof(full), "%s/%s", root, path);
	for (s = full + strlen(root) + 1; (s = strchr(s, '/')) != NULL; s++) {
		*s = '\0';
		(void)mkdir(full, 0700);
		*s = '/';
	}
	if (symlink(to, full) != 0 && errno != EEXIST)
		err(1, "%s", full);
}

static const char	i915_fd[] =
	"pos:\t0\nflags:\t02100002\nmnt_id:\t26\nino:\t1035\n"
	"drm-driver:\ti915\ndrm-client-id:\t%d\ndrm-pdev:\t0000:00:02.0\n"
	"drm-total-resident-memory:\t1024 KiB\n"
	"drm-engine-render:\t%d ns\ndrm-engine-copy:\t0 ns\n"
	"drm-engine-video:\t%d ns\ndrm-engine-capacity-video:\t2\n"
	"drm-engine-video-enhance:\t0 ns\n";

static void
test_fdinfo(void)
{
	struct gpu_top_client	c;
	char			t[1024];

	(void)snprintf(t, sizeof(t), i915_fd, 7, 123456789, 5000);
	tally_check(gpu_top_fdinfo(t, &c) == 1 && c.id == 7 &&
	    c.busy[0] == 123456789 && c.busy[1] == 0 && c.busy[2] == 5000 &&
	    c.cap[0] == 1 && c.cap[2] == 2 && c.cap[3] == 1 && c.cap[4] == 0 &&
	    c.total[0] == 0,
	    "i915: its id, each class's ns, video's capacity 2 not a busy");
	tally_check(gpu_top_fdinfo("drm-driver: xe\ndrm-client-id: 4\n"
	    "drm-cycles-rcs: 2500\ndrm-total-cycles-rcs: 10000\n"
	    "drm-cycles-vcs: 0\ndrm-total-cycles-vcs: 10000\n"
	    "drm-engine-capacity-vcs: 2\n", &c) == 1 && c.id == 4 &&
	    c.busy[0] == 2500 && c.total[0] == 10000 && c.cap[2] == 2,
	    "xe: its cycles and its clock's");
	tally_check(gpu_top_fdinfo("drm-driver:\tamdgpu\ndrm-client-id:\t3\n"
	    "drm-engine-gfx:\t100 ns\n", &c) == 0,
	    "another driver: no client");
	tally_check(gpu_top_fdinfo("drm-driver:\ti915x\ndrm-client-id:\t3\n",
	    &c) == 0 && gpu_top_fdinfo("drm-driver:\ti915\n"
	    "drm-engine-render:\t5 ns\n", &c) == 0,
	    "a driver only like i915, no client id: none");
}

static const char *
slot_of(const char *leaf, void *arg)
{
	(void)arg;
	return (strcmp(leaf, "gfxvm-slot2") == 0 ? "vm2" : NULL);
}

static int
owner_is(const char *cg, const char *want)
{
	char	o[SESSION_NAME_MAX];

	memset(o, 'x', sizeof(o));
	gpu_top_owner(cg, slot_of, NULL, o);
	return (strcmp(o, want) == 0);
}

static void
test_owner(void)
{
	tally_check(owner_is("0::/scrotwm/work\n", "work") &&
	    owner_is("0::/scrotwm/work/app/leaf\n", "work"),
	    "a container's process: its session, at any depth");
	tally_check(owner_is("0::/scrotwm-gfx/web\n", "web"),
	    "a vmm-gfx: its VM's");
	tally_check(owner_is("0::/scrotwm-gfxvm/gfxvm-slot2\n", "vm2") &&
	    owner_is("0::/scrotwm-gfxvm/gfxvm-slot1\n", ""),
	    "a gfx VM slot: its client's, none dom0's");
	tally_check(owner_is("0::/scrotwm-gfx/screen-gfx\n", "") &&
	    owner_is("0::/scrotwm-dom0\n", "") && owner_is("0::/\n", "") &&
	    owner_is("", ""), "the screen's vmm-gfx and the rest: dom0's");
	tally_check(owner_is("1:name=x:/scrotwm/no\n0::/scrotwm/yes\n",
	    "yes") && owner_is("0::/scrotwm/..\n", "") &&
	    owner_is("0::/scrotwmx/a\n", ""),
	    "the v2 line alone; no name the rule refuses");
}

/* The fake perf calls: the i'th opened's counter is busy[i]. */
#define FAKE_FDS	(3 * HELPER_GPU_ENGINES + GPU_TOP_GPU)
static uint32_t	got_type;
static uint64_t	got_config[FAKE_FDS];
static int	got_cpu, nopen, fail_config = -1;
static int	fake_fd[FAKE_FDS];
static uint64_t	busy[FAKE_FDS];

static int
fake_open(uint32_t type, uint64_t config, int cpu)
{
	int	fd;

	if ((int)config == fail_config)
		return (-1);
	if ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0)
		err(1, "/dev/null");
	got_type = type;
	got_cpu = cpu;
	got_config[nopen] = config;
	fake_fd[nopen++] = fd;
	return (fd);
}

static ssize_t
fake_read(int fd, void *buf, size_t len)
{
	int	i;

	for (i = 0; i < nopen; i++)
		if (fake_fd[i] == fd && len == sizeof(busy[i])) {
			memcpy(buf, &busy[i], sizeof(busy[i]));
			return ((ssize_t)len);
		}
	return (-1);
}

static const struct gpu_top_ops	fake = { fake_open, fake_read };

static void
test_pmu(void)
{
	struct gpu_top_pmu	p;
	struct helper_gpu_top	t;
	char			sys[PATH_MAX];

	(void)snprintf(sys, sizeof(sys), "%s/sys", root);
	gpu_top_pmu_init(&p);
	gpu_top_pmu_open(&p, sys, &fake);
	tally_check(p.n == 0 && nopen == 0, "no PMU: no engine, no open");
	gpu_top_pmu_close(&p);

	put("sys/bus/event_source/devices/i915/type", "17\n");
	put("sys/bus/event_source/devices/i915/cpumask", "3\n");
	put("sys/bus/event_source/devices/i915/events/vcs0-busy",
	    "config=0x2000\n");
	put("sys/bus/event_source/devices/i915/events/rcs0-busy",
	    "config=0x0\n");
	put("sys/bus/event_source/devices/i915/events/vecs0-busy",
	    "config=0x3000\n");
	put("sys/bus/event_source/devices/i915/events/bcs0-busy",
	    "config=0x1000\n");
	put("sys/bus/event_source/devices/i915/events/rcs0-busy.unit", "ns\n");
	put("sys/bus/event_source/devices/i915/events/rcs0-wait",
	    "config=0x1\n");
	put("sys/bus/event_source/devices/i915/events/actual-frequency",
	    "config=0x100000\n");
	put("sys/bus/event_source/devices/i915/events/rc6-residency",
	    "config=0x100002\n");
	gpu_top_pmu_open(&p, sys, &fake);
	/*
	 * Opened: rcs0's busy and wait, bcs0's, vcs0's, vecs0's busy, then
	 * the GPU's actual-frequency and rc6-residency; no sema, no
	 * requested-frequency.
	 */
	tally_check(p.n == 4 && nopen == 7 && got_type == 17 && got_cpu == 3 &&
	    strcmp(p.name[0], "rcs0") == 0 && strcmp(p.name[1], "bcs0") == 0 &&
	    strcmp(p.name[2], "vcs0") == 0 && strcmp(p.name[3], "vecs0") == 0 &&
	    got_config[0] == 0 && got_config[1] == 0x1 &&
	    got_config[2] == 0x1000 && got_config[3] == 0x2000 &&
	    got_config[4] == 0x3000 && got_config[5] == 0x100000 &&
	    got_config[6] == 0x100002 && p.wait[0] >= 0 && p.sema[0] == -1 &&
	    p.wait[1] == -1 && p.gpu[0] >= 0 && p.gpu[1] == -1 &&
	    p.gpu[2] >= 0, "i915's engines in class order, each its wait "
	    "and sema the PMU has, then the GPU's, on its cpu");
	gpu_top_pmu_open(&p, sys, &fake);
	tally_check(nopen == 7, "opened once until closed");

	memset(&t, 0, sizeof(t));
	busy[0] = 340000000;
	busy[1] = 5000;
	busy[3] = 7;
	busy[5] = 900;
	busy[6] = 123;
	gpu_top_pmu_read(&p, &fake, &t);
	tally_check(t.neng == 4 && t.eng[0].busy == 340000000 &&
	    t.eng[0].wait == 5000 && t.eng[0].have == HELPER_GPU_WAIT &&
	    t.eng[1].busy == 0 && t.eng[1].have == 0 && t.eng[2].busy == 7 &&
	    strcmp(t.eng[3].name, "vecs0") == 0 && t.act == 900 &&
	    t.req == 0 && t.rc6 == 123 &&
	    t.have == (HELPER_GPU_ACT | HELPER_GPU_RC6),
	    "each engine's counters read, the GPU's, each in have");
	gpu_top_pmu_close(&p);
	tally_check(p.n == 0 && p.wait[0] == -1 && p.gpu[0] == -1,
	    "closed: none");

	nopen = 0;
	fail_config = 0x1000;
	gpu_top_pmu_open(&p, sys, &fake);
	tally_check(p.n == 3 && strcmp(p.name[1], "vcs0") == 0,
	    "an event the kernel refuses: left out");
	gpu_top_pmu_close(&p);

	/* No busy event opened: the GPU's never opened either. */
	nopen = 0;
	fail_config = -1;
	put("sys2/bus/event_source/devices/i915/type", "17\n");
	put("sys2/bus/event_source/devices/i915/events/rc6-residency",
	    "config=0x100002\n");
	(void)snprintf(sys, sizeof(sys), "%s/sys2", root);
	gpu_top_pmu_open(&p, sys, &fake);
	tally_check(p.n == 0 && nopen == 0 && p.gpu[2] == -1,
	    "no engine: no GPU event");
	gpu_top_pmu_close(&p);
}

/* A DRM descriptor of pid: fd its link, its fdinfo client id busy ns. */
static void
drm_fd(int pid, int fd, int id, long long ns)
{
	char	path[64], text[1024];

	(void)snprintf(path, sizeof(path), "proc/%d/fd/%d", pid, fd);
	link_to(path, "/dev/dri/renderD128");
	(void)snprintf(path, sizeof(path), "proc/%d/fdinfo/%d", pid, fd);
	(void)snprintf(text, sizeof(text), i915_fd, id, (int)ns, 0);
	put(path, text);
}

/* owner's record in t, NULL none. */
static const struct helper_gpu_owner *
rec(const struct helper_gpu_top *t, const char *owner)
{
	uint32_t	i;

	for (i = 0; i < t->n; i++)
		if (strcmp(t->o[i].name, owner) == 0)
			return (&t->o[i]);
	return (NULL);
}

static void
test_clients(void)
{
	static struct gpu_top		g;
	static struct helper_gpu_top	t, was;
	const struct helper_gpu_owner	*o;
	char				proc[PATH_MAX], sys[PATH_MAX];
	char				text[1024];

	(void)snprintf(proc, sizeof(proc), "%s/proc", root);
	(void)snprintf(sys, sizeof(sys), "%s/nosys", root);
	/* dom0's compositor, the card. */
	put("proc/10/cgroup", "0::/scrotwm-dom0\n");
	link_to("proc/10/fd/9", "/dev/dri/card0");
	(void)snprintf(text, sizeof(text), i915_fd, 1, 1000, 0);
	put("proc/10/fdinfo/9", text);
	/* A container's process: its render node twice, one client. */
	put("proc/20/cgroup", "0::/scrotwm/work/app\n");
	put("proc/20/comm", "app\n");
	drm_fd(20, 5, 2, 2000);
	drm_fd(20, 6, 2, 2000);
	link_to("proc/20/fd/7", "/dev/null");
	(void)snprintf(text, sizeof(text), i915_fd, 99, 1, 0);
	put("proc/20/fdinfo/7", text);	/* not a DRM node's: never read */
	/* A VM's vmm-gfx, and a child of it with its descriptor. */
	put("proc/30/cgroup", "0::/scrotwm-gfx/web\n");
	(void)snprintf(text, sizeof(text), i915_fd, 3, 3000, 4000);
	link_to("proc/30/fd/4", "/dev/dri/renderD128");
	put("proc/30/fdinfo/4", text);
	put("proc/31/cgroup", "0::/scrotwm-gfx/web\n");
	link_to("proc/31/fd/4", "/dev/dri/renderD128");
	put("proc/31/fdinfo/4", text);
	/* Not a process; a process with no descriptors to read. */
	put("proc/self/cgroup", "0::/scrotwm/work\n");
	put("proc/40/cgroup", "0::/scrotwm/work\n");

	gpu_top_init(&g);
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 1000000000ULL, &t);
	tally_check(t.n == 3 && t.more == 0 && t.neng == 0 &&
	    rec(&t, "") != NULL && rec(&t, "work") != NULL &&
	    rec(&t, "web") != NULL && g.o[0].n + g.o[1].n + g.o[2].n == 3,
	    "each client once, by its id, its owner by its cgroup");

	/* A second later: work's client 0.5 s busier, web's gone. */
	was = t;
	drm_fd(20, 5, 2, 500002000);
	(void)snprintf(text, sizeof(text), "%s/proc/20/fd/6", root);
	(void)unlink(text);
	(void)snprintf(text, sizeof(text), "%s/proc/30/fd/4", root);
	(void)unlink(text);
	(void)snprintf(text, sizeof(text), "%s/proc/31/fd/4", root);
	(void)unlink(text);
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 2000000000ULL, &t);
	tally_check(t.nc == 2 && t.dt == 1000000000ULL && t.p[0].pid == 20 &&
	    strcmp(t.p[0].owner, "work") == 0 &&
	    strcmp(t.p[0].comm, "app") == 0 && t.p[0].cls == 0xf &&
	    t.p[0].busy[0] == 500000000 && t.p[0].busy[1] == 0 &&
	    gpu_top_proc_busy(&t, &t.p[0], 0) == 500 &&
	    gpu_top_proc_busy(&t, &t.p[0], 4) == GPU_TOP_NONE &&
	    t.p[1].pid == 10 && t.p[1].owner[0] == '\0' &&
	    t.p[1].comm[0] == '\0' && gpu_top_proc_busy(&t, &t.p[1], 0) == 0,
	    "each process with a client: its owner, pid, comm, classes and "
	    "busy in dt, the busiest first");
	o = rec(&t, "work");
	tally_check(o != NULL && o->busy[0] == 500000000 &&
	    gpu_top_owner_busy(&was, &t, "work") == 500 &&
	    gpu_top_owner_busy(&was, &t, "") == 0 && rec(&t, "web") == NULL &&
	    gpu_top_owner_busy(&was, &t, "web") == GPU_TOP_NONE,
	    "the monitor sums a client's busy since its last read; one gone, "
	    "its owner none");

	/*
	 * One session opens the node 40 times, each a client of its own:
	 * it keeps GPU_TOP_OWNER_CLIENTS, the rest counted; another's
	 * client after it is still read.
	 */
	{
		int	fd;

		put("proc/50/cgroup", "0::/scrotwm/greedy\n");
		for (fd = 10; fd < 50; fd++)
			drm_fd(50, fd, 1000 + fd, 0);
		put("proc/60/cgroup", "0::/scrotwm-gfx/web\n");
		drm_fd(60, 3, 7, 0);
	}
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 3000000000ULL, &t);
	tally_check(rec(&t, "greedy") != NULL && rec(&t, "web") != NULL &&
	    rec(&t, "work") != NULL && t.more == 40 - GPU_TOP_OWNER_CLIENTS,
	    "one owner's many clients: it keeps its share, no other starved");
	{
		uint32_t	i, greedy = 0;

		for (i = 0; i < t.nc; i++)
			greedy += t.p[i].pid == 50;
		tally_check(t.nc == 4 && greedy == 1,
		    "a process's many clients: one row");
	}
	gpu_top_end(&g);
	tally_check(g.pmu.n == 0 && g.ns == 0 && !g.o[0].used &&
	    g.b.procs == GPU_TOP_PROCS, "the end: the clients forgotten");
}

/*
 * The budget: few processes, few descriptors, a quarter each to one
 * owner; the rest counted, the walk cut.
 */
static void
test_budget(void)
{
	static struct gpu_top		g;
	static struct helper_gpu_top	t;
	char				proc[PATH_MAX], sys[PATH_MAX];
	int				fd;

	(void)snprintf(proc, sizeof(proc), "%s/proc", root);
	(void)snprintf(sys, sizeof(sys), "%s/nosys", root);
	gpu_top_init(&g);
	/* 7 processes in the fake /proc (10, 20, 30, 31, 40, 50, 60). */
	g.b.procs = 3;
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 1, &t);
	tally_check(g.procs == 3 && t.more >= 4,
	    "past the processes' budget: not opened, counted");

	gpu_top_init(&g);
	g.b.fds = 16;	/* one owner: 4 */
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 1, &t);
	for (fd = 0; fd < HELPER_GPU_OWNERS; fd++)
		if (strcmp(g.o[fd].name, "greedy") == 0)
			break;
	tally_check(fd < HELPER_GPU_OWNERS && g.o[fd].fds == 4 &&
	    g.o[fd].n == 4 && g.fds <= 16 && t.more > 0,
	    "a process's descriptors past its owner's share: cut, counted");

	gpu_top_init(&g);
	g.b.fdinfos = 8;	/* one owner: 2 */
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 1, &t);
	tally_check(rec(&t, "greedy") != NULL && g.fdinfos <= 8 &&
	    rec(&t, "web") != NULL && rec(&t, "work") != NULL,
	    "the fdinfo reads' budget: each owner its share");
	gpu_top_end(&g);
}

/*
 * A pid reused mid-read: the walk holds its directory's descriptor, so
 * what it reads after is the process it opened, never the new one.
 */
static void
test_dirfd(void)
{
	static struct gpu_top	g;
	char			path[PATH_MAX], moved[PATH_MAX];
	int			dfd, i;

	put("proc/70/cgroup", "0::/scrotwm/first\n");
	drm_fd(70, 3, 70, 0);
	(void)snprintf(path, sizeof(path), "%s/proc/70", root);
	(void)snprintf(moved, sizeof(moved), "%s/gone70", root);
	if ((dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		err(1, "%s", path);
	/* The pid taken by another while the walk holds it. */
	if (rename(path, moved) != 0)
		err(1, "rename");
	put("proc/70/cgroup", "0::/scrotwm/second\n");
	drm_fd(70, 3, 71, 0);
	gpu_top_init(&g);
	g.gen = 1;
	gpu_top_process(&g, 70, dfd, NULL, NULL);
	(void)close(dfd);
	for (i = 0; i < HELPER_GPU_OWNERS; i++)
		if (g.o[i].used)
			break;
	tally_check(i < HELPER_GPU_OWNERS && strcmp(g.o[i].name, "first") == 0 &&
	    g.o[i].n == 1 && g.o[i].c[0].id == 70 && g.o[i].c[0].pid == 70,
	    "a process read through its directory's descriptor alone");
}

/*
 * Past HELPER_GPU_PROCS processes with a client: the busiest sent, the
 * rest counted.
 */
static void
test_procs(void)
{
	static struct gpu_top		g;
	static struct helper_gpu_top	t;
	char				proc[PATH_MAX], sys[PATH_MAX];
	char				path[64], text[1024];
	int				pid, n = HELPER_GPU_PROCS + 2;

	(void)snprintf(proc, sizeof(proc), "%s/manyproc", root);
	(void)snprintf(sys, sizeof(sys), "%s/nosys", root);
	for (pid = 100; pid < 100 + n; pid++) {
		(void)snprintf(path, sizeof(path), "manyproc/%d/cgroup", pid);
		(void)snprintf(text, sizeof(text), "0::/scrotwm/s%d\n",
		    pid % 5);
		put(path, text);
		(void)snprintf(path, sizeof(path), "manyproc/%d/fd/3", pid);
		link_to(path, "/dev/dri/renderD128");
		(void)snprintf(path, sizeof(path), "manyproc/%d/fdinfo/3", pid);
		(void)snprintf(text, sizeof(text), i915_fd, pid, 0, 0);
		put(path, text);
	}
	gpu_top_init(&g);
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 1000000000ULL, &t);
	/* pid 100 busy, the next a second after. */
	(void)snprintf(text, sizeof(text), i915_fd, 100, 300000000, 0);
	put("manyproc/100/fdinfo/3", text);
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 2000000000ULL, &t);
	tally_check(t.nc == HELPER_GPU_PROCS && t.more == 2 &&
	    t.p[0].pid == 100 && t.p[0].busy[0] == 300000000 &&
	    t.p[1].pid == 101, "past the processes sent: the busiest, "
	    "the rest counted");
	gpu_top_end(&g);
}

static void
test_busy(void)
{
	static struct helper_gpu_top	was, now;

	memset(&was, 0, sizeof(was));
	memset(&now, 0, sizeof(now));
	now.ns = 5000000000ULL;
	now.neng = 2;
	(void)strlcpy(now.eng[0].name, "rcs0", sizeof(now.eng[0].name));
	(void)strlcpy(now.eng[1].name, "bcs0", sizeof(now.eng[1].name));
	now.n = 1;
	tally_check(gpu_top_engine(&was, &now, 0) == GPU_TOP_NONE &&
	    gpu_top_owner_busy(&was, &now, "") == GPU_TOP_NONE,
	    "a first sample: nothing known");

	was = now;
	now.ns += 1000000000ULL;
	now.eng[0].busy = 340000000;
	now.eng[1].busy = 2000000000;
	tally_check(gpu_top_engine(&was, &now, 0) == 340 &&
	    gpu_top_engine(&was, &now, 1) == 1000 &&
	    gpu_top_engine(&was, &now, 2) == GPU_TOP_NONE,
	    "an engine: tenths of its second, at most 100 %%");

	was.n = now.n = 2;
	(void)strlcpy(was.o[1].name, "work", sizeof(was.o[1].name));
	now.o[1] = was.o[1];
	now.o[1].busy[0] = 300000000;
	now.o[1].busy[2] = 600000000;
	now.o[0].busy[0] = 12000000;
	tally_check(gpu_top_owner_busy(&was, &now, "work") == 600 &&
	    gpu_top_owner_busy(&was, &now, "") == 12 &&
	    gpu_top_owner_busy(&was, &now, "none") == GPU_TOP_NONE,
	    "an owner: its busiest class; one not sent: none");
	now.o[1].busy[0] = 3000000000ULL;
	tally_check(gpu_top_owner_busy(&was, &now, "work") == 1000,
	    "at most 100 %%");
	was.o[1].busy[2] = 700000000;
	tally_check(gpu_top_owner_busy(&was, &now, "work") == GPU_TOP_NONE,
	    "a count gone back: none");

	/* wait and sema, read in both alone. */
	was.eng[0].have = HELPER_GPU_WAIT | HELPER_GPU_SEMA;
	now.eng[0].have = HELPER_GPU_WAIT;
	now.eng[0].wait = 100000000;
	now.eng[0].sema = 5;
	tally_check(gpu_top_engine_of(&was, &now, 0, HELPER_GPU_WAIT) == 100 &&
	    gpu_top_engine_of(&was, &now, 0, HELPER_GPU_SEMA) ==
	    GPU_TOP_NONE && gpu_top_engine_of(&was, &now, 1,
	    HELPER_GPU_WAIT) == GPU_TOP_NONE &&
	    gpu_top_engine_of(&was, &now, 5, HELPER_GPU_WAIT) ==
	    GPU_TOP_NONE, "wait and sema: tenths, read in both alone");
	was.eng[0].wait = 200000000;
	tally_check(gpu_top_engine_of(&was, &now, 0, HELPER_GPU_WAIT) ==
	    GPU_TOP_NONE, "a wait gone back: none");

	/* The GPU's: MHz s over the second, rc6 ns over it. */
	was.have = now.have = HELPER_GPU_ACT | HELPER_GPU_RC6;
	was.act = 1000;
	now.act = 1350;
	was.rc6 = 0;
	now.rc6 = 850000000;
	tally_check(gpu_top_gpu(&was, &now, HELPER_GPU_ACT) == 350 &&
	    gpu_top_gpu(&was, &now, HELPER_GPU_RC6) == 850 &&
	    gpu_top_gpu(&was, &now, HELPER_GPU_REQ) == GPU_TOP_NONE,
	    "the GPU: its MHz, its rc6; one not read none");
	now.act = 999;
	tally_check(gpu_top_gpu(&was, &now, HELPER_GPU_ACT) == GPU_TOP_NONE,
	    "a frequency gone back: none");
	now.act = UINT64_MAX;
	tally_check(gpu_top_gpu(&was, &now, HELPER_GPU_ACT) == GPU_TOP_NONE,
	    "a frequency past an int: none");
	now.act = 1001 + (uint64_t)INT_MAX;
	tally_check(gpu_top_gpu(&was, &now, HELPER_GPU_ACT) == GPU_TOP_NONE,
	    "MHz past an int: none");
	was.ns = 0;
	tally_check(gpu_top_gpu(&was, &now, HELPER_GPU_RC6) == GPU_TOP_NONE,
	    "no earlier sample: none");

	tally_check(gpu_top_class("rcs0") == 0 && gpu_top_class("vecs1") == 3 &&
	    gpu_top_class("ccs0") == 4 && gpu_top_class("vcs") == -1 &&
	    gpu_top_class("xyz0") == -1 &&
	    strcmp(gpu_top_class_name(2), "video") == 0 &&
	    strcmp(gpu_top_class_name(-1), "-") == 0 &&
	    strcmp(gpu_top_class_name(HELPER_GPU_CLASSES), "-") == 0,
	    "an engine's class by its name");

	now.dt = 0;
	now.p[0].cls = 1;
	now.p[0].busy[0] = 5;
	tally_check(gpu_top_proc_busy(&now, &now.p[0], 0) == GPU_TOP_NONE &&
	    gpu_top_proc_busy(&now, &now.p[0], -1) == GPU_TOP_NONE &&
	    gpu_top_proc_busy(&now, &now.p[0], HELPER_GPU_CLASSES) ==
	    GPU_TOP_NONE, "a process: no dt or no class, none");
	now.dt = 1000;
	now.p[0].busy[0] = 2000;
	tally_check(gpu_top_proc_busy(&now, &now.p[0], 0) == 1000,
	    "a process: at most 100 %%");
}

/* xe's cycles as a share of the time since, in the monitor's sum. */
#define XE_FD	"drm-driver:\txe\ndrm-client-id:\t5\n" \
	"drm-cycles-rcs:\t%d\ndrm-total-cycles-rcs:\t%d\n"
static void
test_xe(void)
{
	static struct gpu_top		g;
	static struct helper_gpu_top	t, was;
	char				proc[PATH_MAX], sys[PATH_MAX];
	char				text[256];

	(void)snprintf(proc, sizeof(proc), "%s/xeproc", root);
	(void)snprintf(sys, sizeof(sys), "%s/nosys", root);
	put("xeproc/5/cgroup", "0::/scrotwm/xe\n");
	link_to("xeproc/5/fd/3", "/dev/dri/renderD129");
	(void)snprintf(text, sizeof(text), XE_FD, 1000, 100000);
	put("xeproc/5/fdinfo/3", text);
	gpu_top_init(&g);
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 1000000000ULL, &t);
	was = t;
	(void)snprintf(text, sizeof(text), XE_FD, 3500, 110000);
	put("xeproc/5/fdinfo/3", text);
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, 2000000000ULL, &t);
	tally_check(gpu_top_owner_busy(&was, &t, "xe") == 250,
	    "xe: its cycles against its clock's");
	gpu_top_end(&g);
}

/*
 * The compositor's last minute: ticks missed its gaps; an engine kept by
 * name, so one not read one second costs that second
 * alone, never the others' history; a minute at most.
 */
static void
test_hist(void)
{
	static struct gpu_top_hist	h;
	static struct helper_gpu_top	was, now;
	const int			*v;
	uint64_t			 ms = 1000;
	int				 i, n, m;

	memset(&h, 0, sizeof(h));
	memset(&was, 0, sizeof(was));
	memset(&now, 0, sizeof(now));
	now.neng = 2;
	(void)strlcpy(now.eng[0].name, "rcs0", sizeof(now.eng[0].name));
	(void)strlcpy(now.eng[1].name, "vcs0", sizeof(now.eng[1].name));
	for (i = 0; i < 10; i++, ms += 1000) {
		was = now;
		now.ns = ms * 1000000;
		now.eng[0].busy += 500000000;	/* half busy */
		gpu_top_hist_push(&h, &was, &now, ms);
	}
	v = gpu_top_hist_of(&h, "rcs0", &n);
	tally_check(v != NULL && n == 10 && v[0] == GPU_TOP_NONE &&
	    v[1] == 500 && v[9] == 500, "hist: ten seconds, the first unknown");

	/* No sample 5 s, the monitor's anew: the graph kept. */
	ms += 5000;
	memset(&was, 0, sizeof(was));
	now.ns = ms * 1000000;
	gpu_top_hist_push(&h, &was, &now, ms);
	v = gpu_top_hist_of(&h, "rcs0", &n);
	tally_check(v != NULL && n == 16 && v[9] == 500 &&
	    v[10] == GPU_TOP_NONE && v[14] == GPU_TOP_NONE &&
	    v[15] == GPU_TOP_NONE, "hist: ticks missed: the minute kept, "
	    "their seconds gaps");
	ms += 1000;
	was = now;
	now.ns = ms * 1000000;
	now.eng[0].busy += 1000000000;
	gpu_top_hist_push(&h, &was, &now, ms);
	v = gpu_top_hist_of(&h, "rcs0", &n);
	tally_check(v != NULL && n == 17 && v[1] == 500 && v[16] == 1000,
	    "hist: busy again: onto the same graph");

	/* rcs0 not read one second: vcs0 shifts to index 0, kept. */
	(void)gpu_top_hist_of(&h, "vcs0", &m);
	ms += 1000;
	was = now;
	now.ns = ms * 1000000;
	now.neng = 1;
	now.eng[0] = was.eng[1];
	gpu_top_hist_push(&h, &was, &now, ms);
	(void)gpu_top_hist_of(&h, "vcs0", &n);
	v = gpu_top_hist_of(&h, "rcs0", &i);
	tally_check(n == m + 1 && v != NULL && i == 18 &&
	    v[17] == GPU_TOP_NONE && v[16] == 1000,
	    "hist: an engine not read: its gap alone, none other's lost");

	for (i = 0; i < 100; i++, ms += 1000) {
		now.ns = ms * 1000000;
		gpu_top_hist_push(&h, &now, &now, ms);
	}
	v = gpu_top_hist_of(&h, "vcs0", &n);
	tally_check(v != NULL && n == GPU_TOP_HIST &&
	    gpu_top_hist_of(&h, "bcs0", &m) == NULL && m == 0,
	    "hist: a minute at most; an engine never seen none");
}

/*
 * The rings' tick, F2 closed a minute then opened: the engines alone each
 * second (one PMU read, no walk), so F2 opens on 60 s of real samples, the
 * same as the sessions' cpu; F2 closed again keeps the PMU open and the
 * next second's busy known.
 */
static void
test_always(void)
{
	static struct gpu_top		g;
	static struct gpu_top_hist	h;
	static struct helper_gpu_top	was, now;
	char				proc[PATH_MAX], sys[PATH_MAX];
	const int			*v;
	uint64_t			ms = 1000;
	uint32_t			gen;
	int				i, n, real, opens;

	(void)snprintf(proc, sizeof(proc), "%s/proc", root);
	(void)snprintf(sys, sizeof(sys), "%s/sys", root);
	memset(&h, 0, sizeof(h));
	memset(&now, 0, sizeof(now));
	memset(busy, 0, sizeof(busy));
	nopen = 0;
	fail_config = -1;
	gpu_top_init(&g);
	/* F2 closed: a tick a second, 70 s. */
	for (i = 0; i < 70; i++, ms += 1000) {
		was = now;
		busy[0] += 250000000;		/* rcs0 a quarter busy */
		gpu_top_engines(&g, sys, &fake, ms * 1000000, &now);
		gpu_top_hist_push(&h, &was, &now, ms);
	}
	gen = g.gen;
	tally_check(now.neng == 4 && now.n == 0 && gen == 0 && nopen == 7,
	    "always: F2 closed, the engines alone: no walk, opened once");

	/* F2 opened: the clients too, onto the same graphs. */
	was = now;
	busy[0] += 250000000;
	gpu_top_sample(&g, sys, proc, &fake, NULL, NULL, ms * 1000000, &now);
	gpu_top_hist_push(&h, &was, &now, ms);
	v = gpu_top_hist_of(&h, "rcs0", &n);
	for (i = real = 0; v != NULL && i < n; i++)
		real += v[i] == 250;
	tally_check(n == GPU_TOP_HIST && real == GPU_TOP_HIST &&
	    now.n > 0 && g.gen == gen + 1,
	    "always: F2 opened on 60 s of real samples, the clients walked");

	/* F2 closed: the clients forgotten, the PMU kept, no gap. */
	opens = nopen;
	gpu_top_end(&g);
	ms += 1000;
	was = now;
	busy[0] += 1000000000;
	gpu_top_engines(&g, sys, &fake, ms * 1000000, &now);
	gpu_top_hist_push(&h, &was, &now, ms);
	v = gpu_top_hist_of(&h, "rcs0", &n);
	tally_check(g.pmu.n == 4 && nopen == opens && !g.o[0].used &&
	    v != NULL && n == GPU_TOP_HIST && v[n - 1] == 1000 &&
	    v[n - 2] == 250, "always: F2 closed: the PMU kept, the next "
	    "second known");
	gpu_top_pmu_close(&g.pmu);
}

int
main(void)
{
	const char	*tmp = getenv("TMPDIR");
	char		 cmd[PATH_MAX + 16];

	tally_plan(51);
	printf("F2's GPU:\n");
	(void)snprintf(root, sizeof(root), "%s/test_gpu_top.XXXXXX",
	    tmp != NULL && *tmp != '\0' ? tmp : "/tmp");
	if (mkdtemp(root) == NULL)
		err(1, "mkdtemp");
	test_fdinfo();
	test_owner();
	test_pmu();
	test_clients();
	test_budget();
	test_procs();
	test_dirfd();
	test_busy();
	test_xe();
	test_hist();
	test_always();
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	if (system(cmd) != 0)
		warnx("%s: not removed", root);
	return (tally_done());
}
