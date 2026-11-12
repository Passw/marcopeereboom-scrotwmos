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
 * gpu_top.c -- F2's GPU (gpu_top.h).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* O_CLOEXEC on old headers */
#endif

#include "lib/libsession/gpu_top.h"
#include "lib/libsession/session.h"

#include <sys/syscall.h>

#include <linux/perf_event.h>

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GPU_TOP_PMU	"/bus/event_source/devices/i915"
#define GPU_TOP_TEXT	4096	/* an fdinfo's, a cgroup's bytes read */
#define GPU_TOP_DRI	"/dev/dri/"
#define GPU_TOP_CAP_MAX	64	/* engines of one class */

/*
 * The engine classes, i915's uapi order: each its fdinfo name, i915's then
 * xe's, and its PMU events' prefix.
 */
static const struct {
	const char	*i915;
	const char	*xe;
} gpu_top_class[HELPER_GPU_CLASSES] = {
	{ "render", "rcs" },
	{ "copy", "bcs" },
	{ "video", "vcs" },
	{ "video-enhance", "vecs" },
	{ "compute", "ccs" },
};

/* name's class, by either name; -1 none. */
static int
class_of(const char *name, size_t len)
{
	int	k;

	for (k = 0; k < HELPER_GPU_CLASSES; k++)
		if ((strlen(gpu_top_class[k].i915) == len &&
		    strncmp(name, gpu_top_class[k].i915, len) == 0) ||
		    (strlen(gpu_top_class[k].xe) == len &&
		    strncmp(name, gpu_top_class[k].xe, len) == 0))
			return (k);
	return (-1);
}

/*
 * The file name under dfd, at most len - 1 bytes, NUL-ended: its length
 * or -1.
 */
static ssize_t
read_at(int dfd, const char *name, char *buf, size_t len)
{
	ssize_t	n, got = 0;
	int	fd;

	if ((fd = openat(dfd, name, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	while ((size_t)got < len - 1 &&
	    (n = read(fd, buf + got, len - 1 - (size_t)got)) > 0)
		got += n;
	(void)close(fd);
	buf[got] = '\0';
	return (got);
}

/* The same for dir/name. */
static ssize_t
read_text(const char *dir, const char *name, char *buf, size_t len)
{
	char	path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >=
	    (int)sizeof(path))
		return (-1);
	return (read_at(AT_FDCWD, path, buf, len));
}

static int
perf_open(uint32_t type, uint64_t config, int cpu)
{
	struct perf_event_attr	a;

	memset(&a, 0, sizeof(a));
	a.type = type;
	a.size = sizeof(a);
	a.config = config;
	return ((int)syscall(SYS_perf_event_open, &a, -1, cpu, -1,
	    PERF_FLAG_FD_CLOEXEC));
}

static const struct gpu_top_ops	gpu_top_kernel = { perf_open, read };

void
gpu_top_pmu_init(struct gpu_top_pmu *p)
{
	int	i;

	memset(p, 0, sizeof(*p));
	for (i = 0; i < HELPER_GPU_ENGINES; i++)
		p->fd[i] = -1;
}

/*
 * An engine's busy event: "<class><instance>-busy", a class PMU names,
 * into its name and its order, class then instance; -1 not one.
 */
static int
pmu_engine(const char *ev, char name[HELPER_GPU_ENGINE_NAME])
{
	const char	*d, *e;
	char		*end;
	unsigned long	 inst;
	int		 k;

	for (d = ev; *d >= 'a' && *d <= 'z'; d++)
		;
	if (!isdigit((unsigned char)*d) || (e = strchr(d, '-')) == NULL ||
	    strcmp(e, "-busy") != 0 || (size_t)(e - ev) >=
	    HELPER_GPU_ENGINE_NAME)
		return (-1);
	inst = strtoul(d, &end, 10);
	if (end != e || inst > 255 ||
	    (k = class_of(ev, (size_t)(d - ev))) < 0)
		return (-1);
	memcpy(name, ev, (size_t)(e - ev));
	name[e - ev] = '\0';
	return (k << 8 | (int)inst);
}

void
gpu_top_pmu_open(struct gpu_top_pmu *p, const char *sysroot,
    const struct gpu_top_ops *ops)
{
	char		 dir[PATH_MAX], evdir[PATH_MAX], buf[64];
	char		 name[HELPER_GPU_ENGINES][HELPER_GPU_ENGINE_NAME];
	uint64_t	 config[HELPER_GPU_ENGINES];
	int		 order[HELPER_GPU_ENGINES], i, j, n = 0, o, cpu;
	unsigned long	 type;
	unsigned long long cfg;
	struct dirent	*de;
	DIR		*d;
	char		 nm[HELPER_GPU_ENGINE_NAME];

	if (ops == NULL)
		ops = &gpu_top_kernel;
	if (p->opened)
		return;
	p->opened = 1;
	if (snprintf(dir, sizeof(dir), "%s" GPU_TOP_PMU, sysroot) >=
	    (int)sizeof(dir) || snprintf(evdir, sizeof(evdir), "%s/events",
	    dir) >= (int)sizeof(evdir))
		return;
	if (read_text(dir, "type", buf, sizeof(buf)) <= 0 ||
	    sscanf(buf, "%lu", &type) != 1 || type > UINT32_MAX)
		return;
	/* An uncore PMU: its events on the cpu its mask names. */
	if (read_text(dir, "cpumask", buf, sizeof(buf)) <= 0 ||
	    sscanf(buf, "%d", &cpu) != 1 || cpu < 0)
		cpu = 0;
	if ((d = opendir(evdir)) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if ((o = pmu_engine(de->d_name, nm)) < 0 ||
		    read_text(evdir, de->d_name, buf, sizeof(buf)) <= 0 ||
		    sscanf(buf, "config=0x%llx", &cfg) != 1)
			continue;
		/* In order as they come: an insertion. */
		if (n == HELPER_GPU_ENGINES && o >= order[n - 1])
			continue;
		for (i = n < HELPER_GPU_ENGINES ? n++ : n - 1;
		    i > 0 && order[i - 1] > o; i--) {
			order[i] = order[i - 1];
			config[i] = config[i - 1];
			memcpy(name[i], name[i - 1], sizeof(name[i]));
		}
		order[i] = o;
		config[i] = cfg;
		memcpy(name[i], nm, sizeof(name[i]));
	}
	(void)closedir(d);
	for (i = j = 0; i < n; i++) {
		if ((p->fd[j] = ops->open((uint32_t)type, config[i], cpu)) < 0)
			continue;
		memcpy(p->name[j++], name[i], sizeof(name[i]));
	}
	p->n = j;
}

void
gpu_top_pmu_close(struct gpu_top_pmu *p)
{
	int	i;

	for (i = 0; i < p->n; i++)
		if (p->fd[i] >= 0)
			(void)close(p->fd[i]);
	gpu_top_pmu_init(p);
}

void
gpu_top_pmu_read(const struct gpu_top_pmu *p, const struct gpu_top_ops *ops,
    struct helper_gpu_top *t)
{
	uint64_t	v;
	int		i;

	if (ops == NULL)
		ops = &gpu_top_kernel;
	t->neng = 0;
	for (i = 0; i < p->n && t->neng < HELPER_GPU_ENGINES; i++) {
		if (ops->read(p->fd[i], &v, sizeof(v)) != (ssize_t)sizeof(v))
			continue;
		memcpy(t->eng[t->neng].name, p->name[i],
		    sizeof(t->eng[0].name));
		t->eng[t->neng++].busy = v;
	}
}

void
gpu_top_owner(const char *cgroup, gpu_top_slot_fn slot, void *arg,
    char owner[SESSION_NAME_MAX])
{
	static const char	*const root[] = { "/scrotwm/", "/scrotwm-gfx/",
				    "/scrotwm-gfxvm/" };
	char			 leaf[SESSION_NAME_MAX];
	const char		*p, *who;
	size_t			 i, n;

	owner[0] = '\0';
	/* The v2 line, "0::<path>". */
	for (p = cgroup; p != NULL && strncmp(p, "0::", 3) != 0;
	    p = (p = strchr(p, '\n')) != NULL ? p + 1 : NULL)
		;
	if (p == NULL)
		return;
	p += 3;
	for (i = 0; i < sizeof(root) / sizeof(root[0]); i++)
		if (strncmp(p, root[i], strlen(root[i])) == 0)
			break;
	if (i == sizeof(root) / sizeof(root[0]))
		return;
	p += strlen(root[i]);
	n = strcspn(p, "/\n");
	if (n == 0 || n >= sizeof(leaf))
		return;
	memcpy(leaf, p, n);
	leaf[n] = '\0';
	if (i == 2)
		who = slot != NULL ? slot(leaf, arg) : NULL;
	else
		who = i == 1 && strcmp(leaf, SCREEN_GFX_NAME) == 0 ? NULL :
		    leaf;
	if (who != NULL && session_name_valid(who))
		(void)strlcpy(owner, who, SESSION_NAME_MAX);
}

/*
 * The keys an fdinfo's class counters come under (drm-usage-stats.rst):
 * the longest prefix first, so a capacity is never an engine's busy.
 */
#define KEY_BUSY	0	/* i915's ns, xe's cycles */
#define KEY_TOTAL	1	/* xe's clock's cycles */
#define KEY_CAP		2	/* engines of the class */
static const struct {
	const char	*prefix;
	int		 key;
} gpu_top_key[] = {
	{ "drm-engine-capacity-", KEY_CAP },
	{ "drm-total-cycles-", KEY_TOTAL },
	{ "drm-engine-", KEY_BUSY },
	{ "drm-cycles-", KEY_BUSY },
};

int
gpu_top_fdinfo(const char *text, struct gpu_top_client *c)
{
	const char		*l, *v, *e;
	unsigned long long	 n;
	size_t			 klen, plen, i;
	int			 drv = 0, id = 0, k;

	memset(c, 0, sizeof(*c));
	for (l = text; l != NULL && *l != '\0';
	    l = (e = strchr(l, '\n')) != NULL ? e + 1 : NULL) {
		klen = strcspn(l, ":\n");
		if (l[klen] != ':')
			continue;
		v = l + klen + 1;
		v += strspn(v, " \t");
		if (klen == 10 && strncmp(l, "drm-driver", 10) == 0) {
			plen = strcspn(v, " \t\n");
			drv = (plen == 4 && strncmp(v, "i915", 4) == 0) ||
			    (plen == 2 && strncmp(v, "xe", 2) == 0);
			continue;
		}
		if (!isdigit((unsigned char)*v) || sscanf(v, "%llu", &n) != 1)
			continue;
		if (klen == 13 && strncmp(l, "drm-client-id", 13) == 0) {
			c->id = n;
			id = 1;
			continue;
		}
		for (i = 0; i < sizeof(gpu_top_key) / sizeof(gpu_top_key[0]);
		    i++) {
			plen = strlen(gpu_top_key[i].prefix);
			if (klen > plen &&
			    strncmp(l, gpu_top_key[i].prefix, plen) == 0)
				break;
		}
		if (i == sizeof(gpu_top_key) / sizeof(gpu_top_key[0]) ||
		    (k = class_of(l + plen, klen - plen)) < 0)
			continue;
		if (gpu_top_key[i].key == KEY_CAP)
			c->cap[k] = n > GPU_TOP_CAP_MAX ?
			    GPU_TOP_CAP_MAX : (uint32_t)n;
		else if (gpu_top_key[i].key == KEY_TOTAL)
			c->total[k] = n;
		else
			c->busy[k] = n;
		/* A class without a capacity line has one engine. */
		if (c->cap[k] == 0)
			c->cap[k] = 1;
	}
	return (drv && id);
}

void
gpu_top_init(struct gpu_top *g)
{
	memset(g, 0, sizeof(*g));
	gpu_top_pmu_init(&g->pmu);
	g->b.procs = GPU_TOP_PROCS;
	g->b.fds = GPU_TOP_FDS;
	g->b.fdinfos = GPU_TOP_FDINFOS;
}

void
gpu_top_end(struct gpu_top *g)
{
	struct gpu_top_budget	b = g->b;
	struct gpu_top_pmu	p = g->pmu;

	/* A PMU never opened is tried again; one open stays open. */
	if (p.n == 0)
		gpu_top_pmu_close(&p);
	gpu_top_init(g);
	g->pmu = p;
	g->b = b;
}

void
gpu_top_engines(struct gpu_top *g, const char *sysroot,
    const struct gpu_top_ops *ops, uint64_t ns, struct helper_gpu_top *t)
{
	memset(t, 0, sizeof(*t));
	gpu_top_pmu_open(&g->pmu, sysroot, ops);
	t->ns = ns;
	gpu_top_pmu_read(&g->pmu, ops, t);
}

/* One owner's share of a budget, at least one. */
static int
share(int budget)
{
	return (budget / GPU_TOP_OWNER_SHARE > 0 ?
	    budget / GPU_TOP_OWNER_SHARE : 1);
}

/* name's owner, made when new; NULL when every one is taken. */
static struct gpu_top_owner *
owner_of(struct gpu_top *g, const char *name)
{
	struct gpu_top_owner	*free = NULL;
	int			 i;

	for (i = 0; i < HELPER_GPU_OWNERS; i++) {
		if (g->o[i].used && strcmp(g->o[i].name, name) == 0)
			return (&g->o[i]);
		if (free == NULL && (!g->o[i].used ||
		    (g->o[i].n == 0 && g->o[i].procs == 0)))
			free = &g->o[i];
	}
	if (free != NULL) {
		memset(free, 0, sizeof(*free));
		free->used = 1;
		(void)strlcpy(free->name, name, sizeof(free->name));
	}
	return (free);
}

/*
 * Client c, read now, into its owner: its busy since its last read added
 * to the owner's, ns per engine (xe's cycles as a share of the time
 * since); a new one only kept, its busy before this never counted.
 */
static void
client_add(struct gpu_top *g, struct gpu_top_owner *o,
    const struct gpu_top_client *c)
{
	struct gpu_top_client	*p;
	uint64_t		 db, dtot;
	int			 i, k;

	for (i = 0; i < o->n && o->c[i].id != c->id; i++)
		;
	if (i == o->n) {
		if (o->n == GPU_TOP_OWNER_CLIENTS) {
			g->more++;
			return;
		}
		o->c[o->n] = *c;
		o->c[o->n++].gen = g->gen;
		return;
	}
	p = &o->c[i];
	if (p->gen == g->gen)
		return;		/* a dup, or a fork's */
	for (k = 0; k < HELPER_GPU_CLASSES && g->dt != 0; k++) {
		if (c->cap[k] == 0 || c->busy[k] < p->busy[k])
			continue;
		db = c->busy[k] - p->busy[k];
		if (c->total[k] != 0) {
			if (c->total[k] <= p->total[k])
				continue;
			dtot = c->total[k] - p->total[k];
			db = db >= dtot ? g->dt :
			    db * 1000000 / dtot * g->dt / 1000000;
		}
		o->busy[k] += db / c->cap[k];
	}
	*p = *c;
	p->gen = g->gen;
}

void
gpu_top_process(struct gpu_top *g, int dfd, gpu_top_slot_fn slot,
    void *arg)
{
	char			 text[GPU_TOP_TEXT], name[SESSION_NAME_MAX];
	char			 to[sizeof(GPU_TOP_DRI) + 32], path[32];
	struct gpu_top_owner	*o;
	struct gpu_top_client	 c;
	struct dirent		*de;
	DIR			*d;
	ssize_t			 n;
	int			 fdd;

	name[0] = '\0';
	if (read_at(dfd, "cgroup", text, sizeof(text)) > 0)
		gpu_top_owner(text, slot, arg, name);
	if ((o = owner_of(g, name)) == NULL || o->procs >= share(g->b.procs)) {
		g->more++;
		return;
	}
	o->procs++;
	if ((fdd = openat(dfd, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return;
	if ((d = fdopendir(fdd)) == NULL) {
		(void)close(fdd);
		return;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (g->fds >= g->b.fds || o->fds >= share(g->b.fds)) {
			g->more++;
			break;
		}
		g->fds++;
		o->fds++;
		if ((n = readlinkat(fdd, de->d_name, to, sizeof(to) - 1)) < 0)
			continue;
		to[n] = '\0';
		if (strncmp(to, GPU_TOP_DRI, sizeof(GPU_TOP_DRI) - 1) != 0)
			continue;
		if (g->fdinfos >= g->b.fdinfos ||
		    o->fdinfos >= share(g->b.fdinfos)) {
			g->more++;
			break;
		}
		g->fdinfos++;
		o->fdinfos++;
		if (snprintf(path, sizeof(path), "fdinfo/%s", de->d_name) <
		    (int)sizeof(path) &&
		    read_at(dfd, path, text, sizeof(text)) > 0 &&
		    gpu_top_fdinfo(text, &c))
			client_add(g, o, &c);
	}
	(void)closedir(d);
}

void
gpu_top_sample(struct gpu_top *g, const char *sysroot, const char *procroot,
    const struct gpu_top_ops *ops, gpu_top_slot_fn slot, void *arg,
    uint64_t ns, struct helper_gpu_top *t)
{
	struct gpu_top_owner	*o;
	struct dirent		*de;
	DIR			*d;
	int			 i, j, dfd;

	memset(t, 0, sizeof(*t));
	gpu_top_pmu_open(&g->pmu, sysroot, ops);
	t->ns = ns;
	gpu_top_pmu_read(&g->pmu, ops, t);
	g->gen++;
	g->dt = g->ns != 0 && ns > g->ns ? ns - g->ns : 0;
	g->ns = ns;
	g->procs = g->fds = g->fdinfos = 0;
	g->more = 0;
	for (i = 0; i < HELPER_GPU_OWNERS; i++)
		g->o[i].procs = g->o[i].fds = g->o[i].fdinfos = 0;
	if ((d = opendir(procroot)) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] < '1' || de->d_name[0] > '9' ||
			    strspn(de->d_name, "0123456789") !=
			    strlen(de->d_name))
				continue;
			if (g->procs >= g->b.procs) {
				g->more++;	/* past the budget: counted */
				continue;
			}
			g->procs++;
			if ((dfd = openat(dirfd(d), de->d_name, O_RDONLY |
			    O_DIRECTORY | O_CLOEXEC)) < 0)
				continue;
			gpu_top_process(g, dfd, slot, arg);
			(void)close(dfd);
		}
		(void)closedir(d);
	}
	/* The clients not seen are gone; an owner with one is sent. */
	for (i = 0; i < HELPER_GPU_OWNERS; i++) {
		o = &g->o[i];
		for (j = 0; j < o->n;)
			if (o->c[j].gen != g->gen)
				o->c[j] = o->c[--o->n];
			else
				j++;
		if (!o->used || o->n == 0)
			continue;
		(void)strlcpy(t->o[t->n].name, o->name,
		    sizeof(t->o[t->n].name));
		memcpy(t->o[t->n++].busy, o->busy, sizeof(o->busy));
	}
	t->more = g->more;
}

int
gpu_top_engine(const struct helper_gpu_top *was,
    const struct helper_gpu_top *now, uint32_t i)
{
	uint64_t	dt, db;

	if (i >= now->neng || i >= was->neng || was->ns == 0 ||
	    now->ns <= was->ns || strcmp(was->eng[i].name,
	    now->eng[i].name) != 0 || now->eng[i].busy < was->eng[i].busy)
		return (GPU_TOP_NONE);
	dt = now->ns - was->ns;
	db = now->eng[i].busy - was->eng[i].busy;
	return (db >= dt ? 1000 : (int)(db * 1000 / dt));
}

int
gpu_top_owner_busy(const struct helper_gpu_top *was,
    const struct helper_gpu_top *now, const char *owner)
{
	const struct helper_gpu_owner	*c = NULL, *p = NULL;
	uint64_t			 dt, best = 0, v;
	uint32_t			 i;
	int				 k;

	if (was->ns == 0 || now->ns <= was->ns)
		return (GPU_TOP_NONE);
	for (i = 0; i < now->n; i++)
		if (strcmp(now->o[i].name, owner) == 0)
			c = &now->o[i];
	for (i = 0; i < was->n; i++)
		if (strcmp(was->o[i].name, owner) == 0)
			p = &was->o[i];
	if (c == NULL || p == NULL)
		return (GPU_TOP_NONE);
	dt = now->ns - was->ns;
	for (k = 0; k < HELPER_GPU_CLASSES; k++) {
		if (c->busy[k] < p->busy[k])
			return (GPU_TOP_NONE);
		v = c->busy[k] - p->busy[k];
		v = v >= dt ? 1000 : v * 1000 / dt;
		if (v > best)
			best = v;
	}
	return ((int)best);
}

/* v onto a history of GPU_TOP_HIST, oldest first, the oldest dropped. */
static void
hist_put(int *hist, int *n, int v)
{
	if (*n < GPU_TOP_HIST) {
		hist[(*n)++] = v;
		return;
	}
	memmove(hist, hist + 1, sizeof(hist[0]) * (GPU_TOP_HIST - 1));
	hist[GPU_TOP_HIST - 1] = v;
}

/* name's slot in h; -1 none. */
static int
hist_slot(const struct gpu_top_hist *h, const char *name)
{
	int	i;

	for (i = 0; i < HELPER_GPU_ENGINES; i++)
		if (h->name[i][0] != '\0' &&
		    strncmp(h->name[i], name, HELPER_GPU_ENGINE_NAME) == 0)
			return (i);
	return (-1);
}

/* Whether name is one of now's engines. */
static int
hist_in(const struct helper_gpu_top *now, const char *name)
{
	uint32_t	i;

	for (i = 0; i < now->neng && i < HELPER_GPU_ENGINES; i++)
		if (strncmp(now->eng[i].name, name,
		    HELPER_GPU_ENGINE_NAME) == 0)
			return (1);
	return (0);
}

void
gpu_top_hist_push(struct gpu_top_hist *h, const struct helper_gpu_top *was,
    const struct helper_gpu_top *now, uint64_t ms)
{
	uint64_t	gap = 0;
	uint32_t	i;
	int		k, put[HELPER_GPU_ENGINES];

	if (h->ms != 0 && ms > h->ms)
		gap = (ms - h->ms + 500) / 1000;
	gap = gap > 1 ? gap - 1 : 0;
	if (gap > GPU_TOP_HIST)
		gap = GPU_TOP_HIST;
	for (k = 0; k < HELPER_GPU_ENGINES; k++) {
		put[k] = 0;
		for (i = 0; h->name[k][0] != '\0' && i < gap; i++)
			hist_put(h->v[k], &h->n[k], GPU_TOP_NONE);
	}
	for (i = 0; i < now->neng && i < HELPER_GPU_ENGINES; i++) {
		if ((k = hist_slot(h, now->eng[i].name)) == -1) {
			for (k = 0; k < HELPER_GPU_ENGINES &&
			    h->name[k][0] != '\0' && hist_in(now, h->name[k]);
			    k++)
				;
			if (k == HELPER_GPU_ENGINES)
				continue;
			memcpy(h->name[k], now->eng[i].name,
			    HELPER_GPU_ENGINE_NAME);
			h->name[k][HELPER_GPU_ENGINE_NAME - 1] = '\0';
			h->n[k] = 0;
		}
		hist_put(h->v[k], &h->n[k], gpu_top_engine(was, now, i));
		put[k] = 1;
	}
	for (k = 0; k < HELPER_GPU_ENGINES; k++)
		if (h->name[k][0] != '\0' && !put[k])
			hist_put(h->v[k], &h->n[k], GPU_TOP_NONE);
	h->ms = ms;
}

const int *
gpu_top_hist_of(const struct gpu_top_hist *h, const char *name, int *n)
{
	int	k;

	if ((k = hist_slot(h, name)) == -1) {
		*n = 0;
		return (NULL);
	}
	*n = h->n[k];
	return (h->v[k]);
}
