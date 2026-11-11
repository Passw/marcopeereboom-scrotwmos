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
 * wl_panel.c -- the dom0's panels:
 * MOD+F1..F12, drawn by the compositor over the focused output, never by
 * a client.  One is open at a time.  While it is, the input is the dom0's
 * (dom0_owns_input): every key press is the panel's, and a click reaches
 * nothing (guru_button).  MOD+Fn only opens its panel; Esc closes it, and
 * a panel a real keyboard opened only a real Esc closes, so no program can
 * take the user's panel away and leave its own fake showing.  Under the
 * lock only F10 opens, above the lock, and the lock keeps its seat.
 * Built: F1 help, F2 top, F3 log, F4 alerts, F5 network, F6 disks, F7
 * devices, F8 machine, F9 iommu, F10 power, F11 time travel
 * (wl_f11.c), F12 settings.  And one with no Fn key: MOD+Shift+W, the
 * iconified windows.
 * Its words are ours but the world's, the sessions', the disks' and the
 * links' names, the cpu's model and the log's lines, which are escaped.
 */

#include "wl.h"
#include "bin/swm-wl/guru_set.h"
#include "bin/swm-wl/wl_f11.h"
#include "bin/swm-wl/wl_f6.h"
#include "bin/swm-wl/wl_gate.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_top.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/privsep.h"
#include "lib/libsession/net_relay.h"
#include "lib/libsession/session.h"
#include "lib/libswm/safe_text.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <dirent.h>
#include <err.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PANEL_NONE	(-1)	/* no panel open; 1..12 are */
#define PANEL_LINES	8
#define PANEL_ROWS	36	/* the grid has at least these, */
#define PANEL_COLS	112	/* and these, when k allows */
#define PANEL_RAW	256	/* a line's words */
#define PANEL_ESC	(4 * PANEL_RAW)	/* safe_text: a byte at most \xNN */
#define PANEL_TEXT	(sizeof("+@stp;") - 1 + PANEL_ESC)

#define PANEL_GREEN	0xff33ff66U
#define PANEL_BLACK	0xff000000U
#define PANEL_DIM	0xff1f9f3fU	/* the tabs not open, the hints */

/* The tabs and the title bar: each panel's name. */
#define PANEL_LAST	12	/* F1 to this: the tab row, the keys */
static const char	*panel_name[PANEL_LAST + 1] = {
	"", "help", "top", "log", "alerts", "network", "disks", "usb",
	"machine", "iommu", "power", "backups", "settings"
};

static struct wlr_scene_tree	*panel_tree;	/* above the lock */
static struct wlr_scene_tree	*sheet;		/* one open panel, drawn */
static struct wlr_output	*panel_output;
static struct wl_listener	 panel_output_destroy;
static int			 panel_open = PANEL_NONE;
static bool			 panel_real;	/* a real keyboard opened it */
static bool			 panel_drawn;	/* its words are on the glass */
#ifdef SWM_DOM0
static uint64_t			 eye_t0;	/* the end's start, 0: not yet */
#endif
/*
 * The body's lines, rows 5 to the grid's g.rows - 3 (PANEL_EDGE rows are
 * not the body's), as panel_draw last drew them: the panels that scroll
 * page by it (F1, F3, F9).  A key before a draw, or between a resize and
 * its draw, or after a draw that gave up, pages by the last height.
 */
#define PANEL_EDGE	7
static int			 panel_body;
static int			 panel_width = 80;	/* the body's columns */

static void	panel_close(void);
static void	panel_draw(void);
static struct wlr_output *panel_where(void);

/*
 * F2 top: a row per session the config names, its numbers from the
 * session's cgroup, never a name from inside it.  Sampled on open and
 * once a second while open, never otherwise.  Below them the display
 * GPU's engines, a row each, and dom0's own GPU clients, from the
 * monitor (GPU_TOP), while F2 is open alone: its PMU events are open as
 * long as F2 is.
 */
#define F2_ROWS		5
#define F2_NONE		(-1)	/* a counter that could not be read */
#define F2_TICK_MS	1000
#define PANEL_HIST	60	/* a graph's samples, one a second */
#define F2_GRAPH_COL	85	/* where F2's graph starts, past its words */
#define F2_GPU_LINE	8	/* the engines' header; rows below it */
#define F2_LINES	(F2_GPU_LINE + 1 + HELPER_GPU_ENGINES + 1)
/* The table's columns: the header's and each row's, sessions' and GPU's. */
#define F2_FMT		"%c %-12.12s %-9s %8s %-5s %6s %6s %8s %6s %10s"
_Static_assert(GPU_TOP_NONE == F2_NONE, "a busy not known is F2's");

struct f2_row {
	char		name[SWM_SESSION_NAME_MAX];
	bool		up;	/* its bus session runs */
	int		kind;	/* SWM_SESSION_* */
	uint32_t	uid;	/* session_uid; 0 unset */
	uint64_t	up_ms;	/* when it was first seen up, this run */
	long long	mem;	/* MiB */
	long long	swap;	/* MiB, memory.swap.current */
	long long	ram;	/* MiB a VM was given; F2_NONE */
	long long	pids;
	long long	usec;	/* cpu.stat usage_usec */
	int		cpu;	/* tenths of a percent since the last sample */
	int		hist[PANEL_HIST];	/* cpu, oldest first; F2_NONE */
	int		nhist;
};

/* A sample onto a graph's history, oldest first, the oldest dropped. */
static void
panel_hist_push(int *hist, int *n, int v)
{
	if (*n < PANEL_HIST) {
		hist[(*n)++] = v;
		return;
	}
	memmove(hist, hist + 1, sizeof(hist[0]) * (PANEL_HIST - 1));
	hist[PANEL_HIST - 1] = v;
}

static struct f2_row		 f2[F2_ROWS];
static int			 f2_n, f2_more, f2_sel;
/* The session Delete asked to end, by name: rows move on each sample. */
static char			 f2_ask[SWM_SESSION_NAME_MAX];
static uint64_t			 f2_ms;		/* when f2 was sampled */
static struct wl_event_source	*f2_timer;
/* The GPU's last two samples, and each engine's busy, oldest first. */
static struct helper_gpu_top	 f2g_was, f2g_now;
static bool			 f2g_on;	/* sampled since F2 opened */
static int			 f2g_hist[HELPER_GPU_ENGINES][PANEL_HIST];
static int			 f2g_nhist[HELPER_GPU_ENGINES];

/*
 * One counter of session name's cgroup: the file's first number, or the
 * number after key on its line (cpu.stat); F2_NONE when it cannot be
 * read.  The name is the config's, which only [A-Za-z0-9_-] passes.
 */
static long long
f2_counter(const char *name, const char *file, const char *key)
{
	char		 path[PATH_MAX], line[128], k[64];
	FILE		*f;
	long long	 v = F2_NONE, n;

	if (snprintf(path, sizeof(path), SESSION_CGROUP_ROOT "/%s/%s", name,
	    file) >= (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
		return (F2_NONE);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (key == NULL) {
			if (sscanf(line, "%lld", &n) == 1)
				v = n;
			break;
		}
		if (sscanf(line, "%63s %lld", k, &n) == 2 &&
		    strcmp(k, key) == 0) {
			v = n;
			break;
		}
	}
	(void)fclose(f);
	return (v);
}

/*
 * Sample every session the config names (not the host, not a name only
 * a workspace gave): up or not, its kind and uid, memory, tasks, and the
 * share of one cpu since the last sample of the same row, onto that
 * row's graph.  A row's history and the time it came up go with its
 * name, since the rows are built anew each sample.
 */
static void
f2_sample(void)
{
	struct swm_session	*ss;
	struct f2_row		 old[F2_ROWS];
	uint64_t		 now = session_now_ms(), dt;
	long long		 mem;
	int			 i, j, m, oldn = f2_n;

	memcpy(old, f2, sizeof(old));
	dt = now - f2_ms;
	f2_ms = now;
	f2_n = f2_more = 0;
	if (ctx == NULL || ctx->num_screens < 1)
		return;
	TAILQ_FOREACH(ss, &ctx->screens[0]->sessions, entry) {
		if (ss->host || !ss->defined)
			continue;
		if (f2_n == F2_ROWS) {
			f2_more++;
			continue;
		}
		i = f2_n++;
		(void)snprintf(f2[i].name, sizeof(f2[i].name), "%s",
		    ss->name);
		f2[i].up = bus_session_for_name(ss->name) != NULL;
		f2[i].kind = ss->isolation;
		f2[i].uid = ss->uid;
		mem = f2_counter(ss->name, "memory.current", NULL);
		f2[i].mem = mem == F2_NONE ? F2_NONE : mem / (1024 * 1024);
		mem = f2_counter(ss->name, "memory.swap.current", NULL);
		f2[i].swap = mem == F2_NONE ? F2_NONE : mem / (1024 * 1024);
		f2[i].ram = ss->isolation != SWM_SESSION_VM ? F2_NONE :
		    (long long)((ss->vm_ram != 0 ? ss->vm_ram :
		    SESSION_VM_RAM_DEFAULT) >> 20);
		f2[i].pids = f2_counter(ss->name, "pids.current", NULL);
		f2[i].usec = f2_counter(ss->name, "cpu.stat", "usage_usec");
		f2[i].cpu = F2_NONE;
		f2[i].nhist = 0;
		f2[i].up_ms = f2[i].up ? now : 0;
		for (j = 0, m = -1; j < oldn && m == -1; j++)
			if (strcmp(old[j].name, f2[i].name) == 0)
				m = j;
		if (m != -1) {
			if (old[m].usec != F2_NONE && f2[i].usec != F2_NONE &&
			    f2[i].usec >= old[m].usec && dt > 0)
				f2[i].cpu = (int)((f2[i].usec - old[m].usec) /
				    (long long)dt);
			memcpy(f2[i].hist, old[m].hist, sizeof(f2[i].hist));
			f2[i].nhist = old[m].nhist;
			if (f2[i].up && old[m].up)
				f2[i].up_ms = old[m].up_ms;
		}
		panel_hist_push(f2[i].hist, &f2[i].nhist,
		    f2[i].up ? f2[i].cpu : F2_NONE);
	}
	if (f2_sel >= f2_n)
		f2_sel = f2_n > 0 ? f2_n - 1 : 0;
}

/* A number, or "-" when it could not be read. */
static const char *
f2_num(char *buf, size_t len, long long v)
{
	if (v == F2_NONE)
		return ("-");
	(void)snprintf(buf, len, "%lld", v);
	return (buf);
}

/* Tenths of a percent, "12.3", or "-" when not known. */
static const char *
f2_tenths(char *buf, size_t len, int v)
{
	if (v == F2_NONE)
		return ("-");
	(void)snprintf(buf, len, "%d.%d", v / 10, v % 10);
	return (buf);
}

/*
 * The GPU from the monitor, onto each engine's graph; a reply refused or
 * no monitor leaves none, so no GPU is drawn.
 */
static void
f2_gpu_sample(void)
{
	uint32_t	i;

	if (privsep_monitor_fd < 0)
		return;
	f2g_was = f2g_now;
	if (privsep_gpu_top(&f2g_now, 0) != 0)
		memset(&f2g_now, 0, sizeof(f2g_now));
	f2g_on = true;
	for (i = 0; i < f2g_now.neng; i++) {
		if (i >= f2g_was.neng ||
		    strcmp(f2g_was.eng[i].name, f2g_now.eng[i].name) != 0)
			f2g_nhist[i] = 0;
		panel_hist_push(f2g_hist[i], &f2g_nhist[i],
		    gpu_top_engine(&f2g_was, &f2g_now, i));
	}
}

/* F2 closed: the monitor's PMU events with it, the graphs anew. */
static void
f2_gpu_end(void)
{
	if (f2g_on)
		(void)privsep_gpu_top(&f2g_now, 1);
	f2g_on = false;
	memset(&f2g_was, 0, sizeof(f2g_was));
	memset(&f2g_now, 0, sizeof(f2g_now));
	memset(f2g_nhist, 0, sizeof(f2g_nhist));
}

/*
 * F2's GPU lines, idx from F2_GPU_LINE: the header, each engine and its
 * busy, dom0's clients'.  None without a GPU: no PMU, no client.
 */
static void
f2_gpu_line(char *raw, size_t len, int idx)
{
	char		busy[16];
	uint32_t	i;

	if (f2g_now.neng == 0 && f2g_now.n == 0)
		return;
	if (idx == F2_GPU_LINE) {
		(void)snprintf(raw, len, F2_FMT "  gpu, last 60 s", ' ',
		    "engine", "", "", "", "", "gpu %", "", "", "");
		return;
	}
	i = (uint32_t)(idx - F2_GPU_LINE - 1);
	if (i < f2g_now.neng)
		(void)snprintf(raw, len, F2_FMT, ' ', f2g_now.eng[i].name, "",
		    "", "", "", f2_tenths(busy, sizeof(busy),
		    gpu_top_engine(&f2g_was, &f2g_now, i)), "", "", "");
	else if (i == f2g_now.neng)
		(void)snprintf(raw, len, F2_FMT, ' ', "dom0", "", "", "", "",
		    f2_tenths(busy, sizeof(busy),
		    gpu_top_owner_busy(&f2g_was, &f2g_now, "")), "", "", "");
}

/* Line idx of F2 into raw. */
static void
f2_line(char *raw, size_t len, int idx)
{
	const struct f2_row	*r;
	char			 cpu[16], gpu[16], mem[24], pids[24], uid[16];
	char			 up[24];
	long long		 s;

	if (idx == 0 && f2_ask[0] != '\0') {
		(void)snprintf(raw, len, "End session %s?  y ends it, "
		    "any other key keeps it", f2_ask);
		return;
	}
	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Enter opens    "
		    "Delete ends (y confirms)    Esc closes");
		return;
	}
	/* 80 columns of words; the graph from F2_GRAPH_COL, past them. */
	if (idx == 1) {
		(void)snprintf(raw, len, F2_FMT "  cpu, last 60 s", ' ',
		    "session", "kind", "uid", "state", "cpu %", "gpu %",
		    "mem MiB", "tasks", "up");
		return;
	}
	if (idx >= F2_GPU_LINE) {
		f2_gpu_line(raw, len, idx);
		return;
	}
	if (f2_n == 0 && idx == 2) {
		(void)snprintf(raw, len, "  no sessions");
		return;
	}
	if (idx - 2 >= f2_n) {
		if (idx - 2 == f2_n && f2_more > 0)
			(void)snprintf(raw, len, "  and %d more", f2_more);
		return;
	}
	r = &f2[idx - 2];
	if (r->uid == 0)
		(void)snprintf(uid, sizeof(uid), "-");
	else
		(void)snprintf(uid, sizeof(uid), "%" PRIu32, r->uid);
	if (!r->up || r->up_ms == 0)
		(void)snprintf(up, sizeof(up), "-");
	else {
		s = (long long)((session_now_ms() - r->up_ms) / 1000);
		(void)snprintf(up, sizeof(up), "%lldd %02lld:%02lld",
		    s / 86400, s % 86400 / 3600, s % 3600 / 60);
	}
	(void)snprintf(raw, len, F2_FMT, idx - 2 == f2_sel ? '>' : ' ',
	    r->name, r->kind == SWM_SESSION_VM ? "vm" :
	    r->kind == SWM_SESSION_CONTAINER ? "container" : "none", uid,
	    r->up ? "up" : "down", f2_tenths(cpu, sizeof(cpu), r->cpu),
	    f2_tenths(gpu, sizeof(gpu), gpu_top_owner_busy(&f2g_was,
	    &f2g_now, r->name)), f2_num(mem, sizeof(mem), r->mem),
	    f2_num(pids, sizeof(pids), r->pids), up);
}

/*
 * F2 opened on a session: Enter on its row.  A
 * container's processes, from its cgroup's cgroup.procs (a leaf the
 * monitor made, root's, which the world cannot write) and /proc: each
 * its pid, its share of one cpu since the last sample, its resident
 * memory, its name (the world's own words, escaped when drawn) and how
 * long it has run; the busiest first, F2_PROCS rows about the selection.
 * At most F2_PIDS_MAX are read a sample, since a world makes as many as
 * its cap allows, and the rest are counted.  A VM is opaque: its
 * processes are the guest's.  Sampled on open and once a second, only
 * while open.  One row apart.
 */
#define F2_PROCS	20
#define F2_PIDS_MAX	512
#define F2_DLINES	(5 + F2_PROCS + 2)

struct f2_proc {
	pid_t		pid;
	long long	ticks;		/* utime + stime */
	int		cpu;		/* tenths of a percent; F2_NONE */
	long long	rss;		/* KiB */
	long long	age;		/* seconds */
	char		comm[16];
};

static struct f2_proc	 f2p[F2_PIDS_MAX], f2p_old[F2_PIDS_MAX];
static int		 f2p_n, f2p_oldn, f2p_more, f2p_sel;
static uint64_t		 f2p_ms;
static char		 f2_open[SWM_SESSION_NAME_MAX];	/* "" for the list */

/* One /proc/pid/stat into p: 0, or -1 when it is gone or unreadable. */
static int
f2_proc_read(pid_t pid, struct f2_proc *p, long hz, long page, double up)
{
	char		 path[64], buf[1024], *o, *c;
	long long	 ut, st, start, rss;
	FILE		*f;
	size_t		 n;

	(void)snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
	if ((f = fopen(path, "re")) == NULL)
		return (-1);
	n = fread(buf, 1, sizeof(buf) - 1, f);
	(void)fclose(f);
	buf[n] = '\0';
	/* The name is between the first '(' and the last ')': it may hold
	 * either. */
	if ((o = strchr(buf, '(')) == NULL || (c = strrchr(buf, ')')) == NULL ||
	    c < o)
		return (-1);
	*c = '\0';
	(void)strlcpy(p->comm, o + 1, sizeof(p->comm));
	/* Fields 3 on: state 3, utime 14, stime 15, starttime 22, rss 24. */
	if (sscanf(c + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u "
	    "%lld %lld %*d %*d %*d %*d %*d %*d %lld %*u %lld", &ut, &st,
	    &start, &rss) != 4)
		return (-1);
	p->pid = pid;
	p->ticks = ut + st;
	p->cpu = F2_NONE;
	p->rss = rss * page / 1024;
	p->age = up > (double)start / hz ? (long long)(up - (double)start /
	    hz) : 0;
	return (0);
}

/* The busiest first, then the biggest. */
static int
f2_proc_cmp(const void *a, const void *b)
{
	const struct f2_proc	*x = a, *y = b;

	if (x->cpu != y->cpu)
		return (x->cpu < y->cpu ? 1 : -1);
	if (x->rss != y->rss)
		return (x->rss < y->rss ? 1 : -1);
	return (x->pid < y->pid ? -1 : x->pid > y->pid);
}

static void
f2_proc_sample(void)
{
	char		 path[PATH_MAX], line[32];
	uint64_t	 now = session_now_ms(), dt;
	long		 hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
	double		 up = 0;
	FILE		*f;
	long		 v;
	int		 j;

	memcpy(f2p_old, f2p, sizeof(f2p));
	f2p_oldn = f2p_n;
	dt = now - f2p_ms;
	f2p_ms = now;
	f2p_n = f2p_more = 0;
	if (f2_open[0] == '\0' || hz < 1 || page < 1)
		return;
	/* A VM's processes are the guest's: no table, so nothing to read. */
	for (j = 0; j < f2_n; j++)
		if (strcmp(f2[j].name, f2_open) == 0 &&
		    f2[j].kind == SWM_SESSION_VM)
			return;
	if ((f = fopen("/proc/uptime", "re")) != NULL) {
		if (fscanf(f, "%lf", &up) != 1)
			up = 0;
		(void)fclose(f);
	}
	if (snprintf(path, sizeof(path), SESSION_CGROUP_ROOT "/%s/cgroup.procs",
	    f2_open) >= (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "%ld", &v) != 1 || v < 1)
			continue;
		if (f2p_n == F2_PIDS_MAX) {
			f2p_more++;
			continue;
		}
		if (f2_proc_read((pid_t)v, &f2p[f2p_n], hz, page, up) != 0)
			continue;
		for (j = 0; j < f2p_oldn; j++)
			if (f2p_old[j].pid == f2p[f2p_n].pid &&
			    f2p[f2p_n].ticks >= f2p_old[j].ticks && dt > 0)
				f2p[f2p_n].cpu = (int)((f2p[f2p_n].ticks -
				    f2p_old[j].ticks) * 1000000 /
				    ((long long)hz * (long long)dt));
		f2p_n++;
	}
	(void)fclose(f);
	qsort(f2p, (size_t)f2p_n, sizeof(f2p[0]), f2_proc_cmp);
	if (f2p_sel >= f2p_n)
		f2p_sel = f2p_n > 0 ? f2p_n - 1 : 0;
}

/* F2 opened: line idx into raw. */
static void
f2_detail_line(char *raw, size_t len, int idx)
{
	const struct f2_row	*r = NULL;
	const struct f2_proc	*p;
	char			 mem[48], age[48], swap[48];
	int			 i, top;

	for (i = 0; i < f2_n; i++)
		if (strcmp(f2[i].name, f2_open) == 0)
			r = &f2[i];
	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Esc back to the "
		    "sessions");
		return;
	}
	if (r == NULL) {
		if (idx == 1)
			(void)snprintf(raw, len, "  %s: no longer in the config",
			    f2_open);
		return;
	}
	if (idx == 1) {
		(void)snprintf(raw, len, "  %s   %s   %s   uid %" PRIu32
		    "   %.24s tasks   %.24s MiB   swap %.24s MiB", r->name,
		    r->kind == SWM_SESSION_VM ? "vm" :
		    r->kind == SWM_SESSION_CONTAINER ? "container" : "none",
		    r->up ? "up" : "down", r->uid,
		    f2_num(age, sizeof(age), r->pids),
		    f2_num(mem, sizeof(mem), r->mem),
		    f2_num(swap, sizeof(swap), r->swap));
		return;
	}
	if (idx == 2) {
		if (r->up)
			(void)snprintf(raw, len, "  cpu, last 60 s");
		return;
	}
	if (r->kind == SWM_SESSION_VM) {
		if (idx == 4)
			(void)snprintf(raw, len, "  memory    %s MiB given, %s "
			    "MiB resident (its VMM's), swap %s MiB",
			    f2_num(age, sizeof(age), r->ram),
			    f2_num(mem, sizeof(mem), r->mem),
			    f2_num(swap, sizeof(swap), r->swap));
		else if (idx == 6)
			(void)snprintf(raw, len, "  A VM is opaque: its "
			    "processes are the guest's own business.");
		else if (idx == 7)
			(void)snprintf(raw, len, "  Its balloon: the pages its "
			    "guest hands back leave the resident.");
		return;
	}
	/* The table's header, or, on its line, that there is none. */
	if (idx == 4) {
		if (f2p_n == 0)
			(void)snprintf(raw, len, "  no processes%s", r->up ?
			    "" : ": the session is down");
		else
			(void)snprintf(raw, len, "  %7s  %6s  %9s  %-15s  %10s",
			    "pid", "cpu %", "mem", "command", "since");
		return;
	}
	if (idx >= 5 && idx < 5 + F2_PROCS) {
		top = f2p_sel < F2_PROCS ? 0 : f2p_sel - F2_PROCS + 1;
		i = top + idx - 5;
		if (i >= f2p_n)
			return;
		p = &f2p[i];
		(void)panel_bytes(mem, sizeof(mem), (uint64_t)p->rss << 10);
		(void)snprintf(age, sizeof(age), "%lldd %02lld:%02lld",
		    p->age / 86400, p->age % 86400 / 3600, p->age % 3600 / 60);
		if (p->cpu == F2_NONE)
			(void)snprintf(raw, len, "%c %7ld  %6s  %9s  %-15s  %10s",
			    i == f2p_sel ? '>' : ' ', (long)p->pid, "-", mem,
			    p->comm, age);
		else
			(void)snprintf(raw, len, "%c %7ld  %4d.%d  %9s  %-15s  "
			    "%10s", i == f2p_sel ? '>' : ' ', (long)p->pid,
			    p->cpu / 10, p->cpu % 10, mem, p->comm, age);
		return;
	}
	if (idx == 5 + F2_PROCS && f2p_more > 0)
		(void)snprintf(raw, len, "  and %d more, not read: the first "
		    "%d are", f2p_more, F2_PIDS_MAX);
	else if (idx == 5 + F2_PROCS + 1)
		(void)snprintf(raw, len, "  %d processes; a name is the "
		    "world's own words, escaped", f2p_n + f2p_more);
}

/*
 * F6 disks: the whole disks the kernel has, each its size,
 * whether it is removable, and its reads and writes a second with the
 * last minute as a graph; below, the dom0's mounts on those disks, each
 * its df, /swmdata's too ("swmdata's df is the only true
 * number"); then the sessions' images, each its du, from the monitor.
 * One row apart.  Enter opens a disk: its reads and writes apart, and its
 * partitions, each its size and, mounted, where and its df.  "open a
 * disk should not open a world": nothing is read from inside a
 * partition -- no label, no UUID, no image on it -- and a mount on a
 * loop device, an image's, is never shown.  The disks and the mounts
 * are sampled on open (a first statfs can be slow, a vfat's), the
 * partitions on Enter; the reads and writes once a second, in the
 * rings.
 */
#define F6_ROWS		5
#define F6_MOUNTS	8
#define F6_MROWS	4	/* the mounts the list has room for */
#define F6_PARTS	8
#define F6_IMAGES	10	/* the images the list has room for */
#define F6_LINES	(17 + F6_IMAGES + 2)	/* the place's last */
#define F6_DLINES	(6 + F6_PARTS + 1)
#define F6_GRAPH_COL	63	/* the list's graph: col 3, 58 of words, 2 */
#define F6_DGRAPH_COL	26	/* an opened disk's two, past 21 of words */
#define F6_RATE_MIN	1024	/* KiB/s: a graph's least full height */

struct f6_row {
	char		name[NAME_MAX + 1];
	long long	mib;
	bool		removable;
	long long	rd, wr;		/* sectors read, written; F2_NONE */
	int		rd_hist[PANEL_HIST];	/* KiB/s, oldest first */
	int		wr_hist[PANEL_HIST];
	int		nhist;
};

struct f6_mount {
	char		part[NAME_MAX + 1];	/* its partition, or disk */
	char		on[64];
	char		fs[16];
	long long	mib, used, avail;	/* F2_NONE: not read */
};

struct f6_part {
	char		name[NAME_MAX + 1];
	long long	mib;
	long long	nr;		/* its number; F2_NONE the disk itself */
};

static struct f6_row		 f6[F6_ROWS];
static int			 f6_n, f6_more, f6_sel;
static bool			 f6_looked;
static uint64_t			 f6_ms;		/* the rings' last second */
static struct f6_mount		 f6m[F6_MOUNTS];
static int			 f6m_n, f6m_more;
static struct f6_part		 f6p[F6_PARTS];
static int			 f6p_n, f6p_more;
static char			 f6_open[NAME_MAX + 1];	/* "" the list */

/*
 * The sessions' images, from the monitor (DISK_STATUS): each session's
 * root (a VM's disk) and home, what each takes on swmdata, its du, and
 * its reads and writes a second and since the session started
 * (/sys/dev/block/M:m/stat); a session with none, one row (wl_f6.c).
 * Asked on open and once a second while F6 is open, as F5's; no rings.
 */
static struct helper_disk_status f6ds;
static struct f6_img		 f6i[F6_IMAGES];
static int			 f6i_n, f6i_more;
static bool			 f6i_ok;	/* the monitor answered */
static uint64_t			 f6i_ms;	/* the last asked */

/* A number read from /sys/class/block/name/file, or F2_NONE. */
static long long
f6_sys(const char *name, const char *file)
{
	char		 path[PATH_MAX];
	FILE		*f;
	long long	 v = F2_NONE;

	if (snprintf(path, sizeof(path), "/sys/class/block/%s/%s", name,
	    file) >= (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
		return (F2_NONE);
	if (fscanf(f, "%lld", &v) != 1)
		v = F2_NONE;
	(void)fclose(f);
	return (v);
}

/*
 * A whole disk, not a partition (it has no partition file), not empty
 * (a drive with no medium, an unbound nbd), and not the kernel's own
 * loop, ram, zram or device-mapper nodes.
 */
static bool
f6_disk(const char *name)
{
	static const char *const	 skip[] = { "loop", "ram", "zram",
	    "dm-" };
	size_t				 i;
	long long			 sectors;

	for (i = 0; i < sizeof(skip) / sizeof(skip[0]); i++)
		if (strncmp(name, skip[i], strlen(skip[i])) == 0)
			return (false);
	sectors = f6_sys(name, "size");
	return (f6_sys(name, "partition") == F2_NONE && sectors != F2_NONE &&
	    sectors > 0);
}

/* The disks; one the rings had keeps its last minute. */
static void
f6_sample(void)
{
	struct f6_row	 old[F6_ROWS];
	struct f6_row	*r;
	struct dirent	*de;
	DIR		*d;
	int		 oldn = f6_n, i;

	memcpy(old, f6, sizeof(old));
	f6_looked = true;
	f6_n = f6_more = 0;
	if ((d = opendir("/sys/class/block")) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || !f6_disk(de->d_name))
			continue;
		if (f6_n == F6_ROWS) {
			f6_more++;
			continue;
		}
		r = &f6[f6_n++];
		memset(r, 0, sizeof(*r));
		(void)snprintf(r->name, sizeof(r->name), "%s", de->d_name);
		r->rd = r->wr = F2_NONE;
		for (i = 0; i < oldn; i++)
			if (strcmp(old[i].name, r->name) == 0)
				*r = old[i];
		r->mib = f6_sys(de->d_name, "size") / 2048;
		r->removable = f6_sys(de->d_name, "removable") == 1;
	}
	(void)closedir(d);
}

/* One second onto F6's rings: each disk's reads and writes. */
static void
f6_ring(void)
{
	char		 path[PATH_MAX];
	uint64_t	 now = session_now_ms(), dt;
	int		 i, n, kib[2];

	if (!f6_looked)
		f6_sample();
	dt = f6_ms == 0 ? 0 : now - f6_ms;
	f6_ms = now;
	for (i = 0; i < f6_n; i++) {
		kib[0] = kib[1] = F2_NONE;
		if (snprintf(path, sizeof(path), "/sys/class/block/%s/stat",
		    f6[i].name) < (int)sizeof(path))
			f6_io(path, &f6[i].rd, &f6[i].wr, dt, kib);
		n = f6[i].nhist;
		panel_hist_push(f6[i].rd_hist, &n, kib[0]);
		panel_hist_push(f6[i].wr_hist, &f6[i].nhist, kib[1]);
	}
}

/*
 * The block device maj:min, followed down through device-mapper to what
 * it sits on (a crypt mapping has one slave): its partition or whole
 * disk into part.  -1 for one on a loop device (an image's) or on
 * nothing the kernel names.
 */
static int
f6_dev(unsigned int maj, unsigned int min, char *part, size_t len)
{
	char		 path[PATH_MAX], link[PATH_MAX];
	const char	*b;
	struct dirent	*de;
	DIR		*d;
	ssize_t		 n;
	int		 depth;

	(void)snprintf(path, sizeof(path), "/sys/dev/block/%u:%u", maj, min);
	if ((n = readlink(path, link, sizeof(link) - 1)) < 0)
		return (-1);
	link[n] = '\0';
	b = strrchr(link, '/');
	(void)strlcpy(part, b == NULL ? link : b + 1, len);
	for (depth = 0; depth < 4 && strncmp(part, "dm-", 3) == 0; depth++) {
		(void)snprintf(path, sizeof(path), "/sys/class/block/%s/slaves",
		    part);
		if ((d = opendir(path)) == NULL)
			return (-1);
		part[0] = '\0';
		while ((de = readdir(d)) != NULL)
			if (de->d_name[0] != '.') {
				(void)strlcpy(part, de->d_name, len);
				break;
			}
		(void)closedir(d);
		if (part[0] == '\0')
			return (-1);
	}
	if (strncmp(part, "dm-", 3) == 0 || strncmp(part, "loop", 4) == 0)
		return (-1);
	return (0);
}

/*
 * The dom0's mounts on the disks listed, from its mountinfo (the monitor
 * and the compositor share one namespace): a filesystem's own root only,
 * not a bind of a part of it; each its df.
 */
static void
f6_mounts(void)
{
	struct f6_mount	*m;
	struct statvfs	 sv;
	FILE		*f;
	char		*line = NULL, *p, part[NAME_MAX + 1], disk[PATH_MAX];
	char		 root[PATH_MAX], on[PATH_MAX], fs[16];
	size_t		 cap = 0;
	unsigned int	 maj, min;
	int		 i;
	bool		 ours;

	f6m_n = f6m_more = 0;
	if ((f = fopen("/proc/self/mountinfo", "re")) == NULL)
		return;
	while (getline(&line, &cap, f) != -1) {
		/* PATH_MAX - 1 */
		if (sscanf(line, "%*d %*d %u:%u %4095s %4095s", &maj, &min,
		    root, on) != 4 || strcmp(root, "/") != 0 ||
		    (p = strstr(line, " - ")) == NULL ||
		    sscanf(p + 3, "%15s", fs) != 1 ||
		    f6_dev(maj, min, part, sizeof(part)) != 0)
			continue;
		/* Its disk: itself, or a partition's parent in sysfs. */
		(void)strlcpy(disk, part, sizeof(disk));
		if (f6_sys(part, "partition") != F2_NONE) {
			(void)snprintf(root, sizeof(root), "/sys/class/block/%s",
			    part);
			if (realpath(root, disk) == NULL ||
			    (p = strrchr(disk, '/')) == NULL)
				continue;
			*p = '\0';
			if ((p = strrchr(disk, '/')) != NULL)
				memmove(disk, p + 1, strlen(p + 1) + 1);
		}
		for (i = 0, ours = false; i < f6_n; i++)
			ours = ours || strcmp(f6[i].name, disk) == 0;
		if (!ours)
			continue;
		if (f6m_n == F6_MOUNTS) {
			f6m_more++;
			continue;
		}
		m = &f6m[f6m_n++];
		(void)strlcpy(m->part, part, sizeof(m->part));
		(void)strlcpy(m->on, on, sizeof(m->on));
		(void)strlcpy(m->fs, fs, sizeof(m->fs));
		m->mib = m->used = m->avail = F2_NONE;
		if (statvfs(on, &sv) == 0) {
			m->mib = (long long)(sv.f_blocks * sv.f_frsize >> 20);
			m->used = (long long)((sv.f_blocks - sv.f_bfree) *
			    sv.f_frsize >> 20);
			m->avail = (long long)(sv.f_bavail * sv.f_frsize >> 20);
		}
	}
	free(line);
	(void)fclose(f);
}

/*
 * Ask the monitor for the sessions' images, and each one's reads and
 * writes since the last ask: an image listed then keeps its counts.
 */
static void
f6_images(void)
{
	struct f6_img				 old[F6_IMAGES], *im;
	const struct helper_disk_session	*s;
	char					 path[PATH_MAX];
	uint64_t				 now, was;
	uint32_t				 i;
	int					 j, k, n, oldn;

	memcpy(old, f6i, sizeof(old));
	oldn = f6i_n;
	now = session_now_ms();
	was = f6i_ms;
	f6i_ms = now;
	f6i_n = f6i_more = 0;
	f6i_ok = privsep_disk_status(&f6ds) == 0;
	for (i = 0; i < f6ds.n; i++) {
		s = &f6ds.s[i];
		n = s->nimg == 0 ? 1 : (int)s->nimg;
		for (k = 0; k < n; k++) {
			if (f6i_n == F6_IMAGES) {
				f6i_more++;
				continue;
			}
			im = &f6i[f6i_n++];
			memset(im, 0, sizeof(*im));
			(void)strlcpy(im->session, s->name,
			    sizeof(im->session));
			im->kind = s->kind;
			im->mib = im->rd = im->wr = F2_NONE;
			im->kib[0] = im->kib[1] = F2_NONE;
			if (s->nimg == 0) {
				im->which = F6_IMG_NONE;
				continue;
			}
			im->which = k == 1 ? F6_IMG_HOME :
			    s->kind == HELPER_DISK_VM ? F6_IMG_DISK : F6_IMG_ROOT;
			im->dev = s->img[k].dev;
			if (s->img[k].bytes != HELPER_DISK_UNREAD)
				im->mib = (long long)(s->img[k].bytes >> 20);
			for (j = 0; j < oldn; j++)
				if (old[j].which == im->which &&
				    old[j].dev == im->dev &&
				    strcmp(old[j].session, im->session) == 0) {
					im->rd = old[j].rd;
					im->wr = old[j].wr;
				}
			(void)snprintf(path, sizeof(path),
			    "/sys/dev/block/%u:%u/stat", major((dev_t)im->dev),
			    minor((dev_t)im->dev));
			f6_io(path, &im->rd, &im->wr, now - was, im->kib);
		}
	}
}

/* The opened disk's partitions by number; none, the disk itself. */
static void
f6_parts(const char *disk)
{
	struct f6_part	 t;
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX];
	long long	 nr;
	int		 i, j;

	f6p_n = f6p_more = 0;
	(void)snprintf(path, sizeof(path), "/sys/class/block/%s", disk);
	if ((d = opendir(path)) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.' ||
			    snprintf(path, sizeof(path), "%s/%s", disk,
			    de->d_name) >= (int)sizeof(path) ||
			    (nr = f6_sys(path, "partition")) == F2_NONE)
				continue;
			if (f6p_n == F6_PARTS) {
				f6p_more++;
				continue;
			}
			(void)strlcpy(f6p[f6p_n].name, de->d_name,
			    sizeof(f6p[f6p_n].name));
			f6p[f6p_n].mib = f6_sys(path, "size") / 2048;
			f6p[f6p_n++].nr = nr;
		}
		(void)closedir(d);
	}
	if (f6p_n == 0) {
		(void)strlcpy(f6p[0].name, disk, sizeof(f6p[0].name));
		f6p[0].mib = f6_sys(disk, "size") / 2048;
		f6p[f6p_n++].nr = F2_NONE;
	}
	for (i = 1; i < f6p_n; i++)
		for (j = i; j > 0 && f6p[j - 1].nr > f6p[j].nr; j--) {
			t = f6p[j];
			f6p[j] = f6p[j - 1];
			f6p[j - 1] = t;
		}
}

/* A ring's newest sample. */
#define F6_LAST(h, n)	((n) > 0 ? (h)[(n) - 1] : F2_NONE)

/*
 * The focused workspace's session's name into out, "" when it has none:
 * the session F11 and F6's place line are about.
 */
static void
panel_session(char *out, size_t len)
{
	struct swm_session	*ss;

	ss = ws_spawn_session(wscr.base.r_focus != NULL ?
	    wscr.base.r_focus->ws : NULL);
	(void)strlcpy(out, ss != NULL ? ss->name : "", len);
}

/*
 * F6's last line: the focused workspace's session's backup place, as
 * F11's Backup field; none, its record names none.  A session the
 * monitor does not run (host, or none) has no place: no line.
 */
static void
f6_place(char *raw, size_t len)
{
	char		pl[160], name[SESSION_NAME_MAX];
	uint32_t	i;

	panel_session(name, sizeof(name));
	for (i = 0; i < f6ds.n; i++)
		if (strcmp(f6ds.s[i].name, name) == 0) {
			panel_place(pl, sizeof(pl), &f6ds.s[i].place,
			    time(NULL));
			(void)snprintf(raw, len, "  backup of %s: %s", name,
			    pl);
			return;
		}
}

/*
 * Line idx of F6's list into raw, one row apart: the disks from line 2,
 * the mounts from line 10, the sessions' images from line 17.
 */
static void
f6_line(char *raw, size_t len, int idx)
{
	const struct f6_row	*r;
	const struct f6_mount	*m;
	char			 a[32], b[32], c[32];
	int			 more;

	if (idx == 0)
		(void)snprintf(raw, len, "Up/Down selects    Enter opens    "
		    "Esc closes");
	else if (idx == 1)
		(void)snprintf(raw, len, "  %-10s %10s %11s %11s  %-9s  "
		    "last minute", "device", "size", "read/s", "write/s", "");
	else if (idx == 2 && f6_n == 0)
		(void)snprintf(raw, len, "  no disks");
	else if (idx >= 2 && idx - 2 < f6_n) {
		r = &f6[idx - 2];
		(void)snprintf(raw, len, "%c %-10.10s %10s %11s %11s  %-9s",
		    idx - 2 == f6_sel ? '>' : ' ', r->name,
		    panel_gib(a, sizeof(a), r->mib),
		    panel_rate(b, sizeof(b), F6_LAST(r->rd_hist, r->nhist)),
		    panel_rate(c, sizeof(c), F6_LAST(r->wr_hist, r->nhist)),
		    r->removable ? "removable" : "");
	} else if (idx == F6_ROWS + 2 && f6_more > 0)
		(void)snprintf(raw, len, "  and %d more", f6_more);
	else if (idx == 9 && f6m_n == 0)
		(void)snprintf(raw, len, "  nothing mounted");
	else if (idx == 9)
		(void)snprintf(raw, len, "  %-10s %-20s %-6s %10s %10s %10s",
		    "mounted", "on", "fs", "size", "used", "free");
	else if (idx >= 10 && idx - 10 < f6m_n && idx - 10 < F6_MROWS) {
		m = &f6m[idx - 10];
		(void)snprintf(raw, len, "  %-10.10s %-20.20s %-6.6s %10s "
		    "%10s %10s", m->part, m->on, m->fs,
		    panel_gib(a, sizeof(a), m->mib), panel_gib(b, sizeof(b), m->used),
		    panel_gib(c, sizeof(c), m->avail));
	} else if (idx == 10 + F6_MROWS &&
	    (more = f6m_n - F6_MROWS + f6m_more) > 0)
		(void)snprintf(raw, len, "  and %d more", more);
	else if (idx == 16 && !f6i_ok)
		(void)snprintf(raw, len, "  session images: no monitor");
	else if (idx == 16 && f6i_n == 0)
		(void)snprintf(raw, len, "  session images: none");
	else if (idx == 16)
		f6_img_head(raw, len);
	else if (idx >= 17 && idx - 17 < f6i_n)
		f6_img_line(raw, len, &f6i[idx - 17]);
	else if (idx == 17 + F6_IMAGES && f6i_more > 0)
		(void)snprintf(raw, len, "  and %d more", f6i_more);
	else if (idx == 18 + F6_IMAGES && f6i_ok)
		f6_place(raw, len);
}

/*
 * F6 opened on a disk: its reads and writes, each with its graph, then
 * its partitions from line 6, one row apart.
 */
static void
f6_detail_line(char *raw, size_t len, int idx)
{
	const struct f6_row	*r = NULL;
	const struct f6_mount	*m;
	const struct f6_part	*p;
	char			 a[32], b[32], c[32], d[32];
	int			 i;

	for (i = 0; i < f6_n; i++)
		if (strcmp(f6[i].name, f6_open) == 0)
			r = &f6[i];
	if (idx == 0) {
		(void)snprintf(raw, len, "Esc: disks");
		return;
	}
	if (r == NULL) {
		if (idx == 1)
			(void)snprintf(raw, len, "  %.64s: gone", f6_open);
		return;
	}
	if (idx == 1)
		(void)snprintf(raw, len, "  %.64s   %s%s", r->name,
		    panel_gib(a, sizeof(a), r->mib),
		    r->removable ? "   removable" : "");
	else if (idx == 2)
		(void)snprintf(raw, len, "  reads   %11s",
		    panel_rate(a, sizeof(a), F6_LAST(r->rd_hist, r->nhist)));
	else if (idx == 3)
		(void)snprintf(raw, len, "  writes  %11s",
		    panel_rate(a, sizeof(a), F6_LAST(r->wr_hist, r->nhist)));
	else if (idx == 5)
		(void)snprintf(raw, len, "  %-12s %10s  %-6s %-20s %10s %10s "
		    "%10s", "partition", "size", "fs", "on", "size", "used",
		    "free");
	else if (idx >= 6 && idx - 6 < f6p_n) {
		p = &f6p[idx - 6];
		for (i = 0, m = NULL; i < f6m_n && m == NULL; i++)
			if (strcmp(f6m[i].part, p->name) == 0)
				m = &f6m[i];
		if (m == NULL)
			(void)snprintf(raw, len, "  %-12.12s %10s  %-6s %-20s",
			    p->name, panel_gib(a, sizeof(a), p->mib), "-", "-");
		else
			(void)snprintf(raw, len, "  %-12.12s %10s  %-6.6s "
			    "%-20.20s %10s %10s %10s", p->name,
			    panel_gib(a, sizeof(a), p->mib), m->fs, m->on,
			    panel_gib(b, sizeof(b), m->mib),
			    panel_gib(c, sizeof(c), m->used),
			    panel_gib(d, sizeof(d), m->avail));
	} else if (idx == 6 + F6_PARTS && f6p_more > 0)
		(void)snprintf(raw, len, "  and %d more", f6p_more);
}
/*
 * F7 usb: the dom0's devices.  The input devices
 * the compositor was handed, from its record (main.c): each its name --
 * the device's own words, escaped when drawn: a BadUSB names itself what
 * it likes -- its kind, where it is plugged (its phys), when it came,
 * and whether it was taken, refused by the hotplug lock, or is gone,
 * newest first.  Then the USB devices, not the hubs but a waiting one,
 * each its port,
 * vendor and product, its firmware's release (bcdDevice) and class, not
 * its name (its lock, f7_line) and no
 * time (a sysfs node's times move).  A device of class 00 or ef
 * (miscellaneous) says nothing by its class: its interfaces' classes are
 * shown, every configuration's, from its descriptors as the kernel cached
 * them at enumeration -- read without the device's lock, a waiting one's
 * too: what an accept binds.  A class not known, or none read: "unknown".
 * Then the
 * outputs, each its name,
 * make and model, mode, scale and place, and the one with the focus.
 * Nothing from inside a world.  One row apart, sampled on open.  Its scan
 * key, r (rescan), asks the monitor for a 30 s window, and the
 * USB devices plugged in since the boot, unauthorized -- no driver -- are
 * listed first as waiting, sampled each tick while it lasts; Up and Down
 * mark one, Enter accepts it, Esc ends
 * the scan.  d (delete) removes the marked one (#open-wake-5): its
 * authorization off, shown removed until a scan brings it back.  A real
 * keyboard's alone.  F7 is not open under the lock, so neither is its
 * scan ("No, refused").  The keys first on the foot, so its cut never
 * takes one.
 */
#define F7_INPUTS	10
#define F7_USBS		6
#define F7_OUTS		4
#define F7_LINES	29
#define F7_IFCLS	4	/* a class 00 or ef device's interfaces' */
#define F7_DESC		4096	/* its descriptors read, at most */

struct f7_in {
	char		name[64];
	char		phys[48];
	int		kind;		/* INPUT_REC_* */
	uint64_t	at_ms;
	bool		refused, gone;
};

struct f7_usb {
	char		port[NAME_MAX + 1];
	unsigned int	vid, pid, cls;
	unsigned int	bcd;		/* bcdDevice: its firmware's release */
	unsigned char	ifcls[F7_IFCLS]; /* class 00, ef: its interfaces' */
	int		nif;		/* ifcls held */
	bool		ifmore;		/* more than ifcls, or unread */
	bool		waiting;	/* unauthorized: no driver yet */
	bool		removed;	/* waiting, F7 put it out */
};

struct f7_out {
	char		name[32];
	char		what[64];	/* make and model */
	int		w, h, mhz, x, y;
	float		scale;
	bool		focus;
};

static struct f7_in	f7i[INPUT_RECS];
static int		f7i_n;
static struct f7_usb	f7u[F7_USBS];
static int		f7u_n, f7u_more;
static int		f7u_wait, f7_sel;	/* waiting rows, the marked */
static char		f7_mark[NAME_MAX + 1];	/* the marked one's port */
static char		f7_gone[F7_USBS][HELPER_DEVICE_NAME]; /* removed */
static int		f7_ngone;
static uint64_t		f7_scan_until;		/* session_now_ms; 0 for none */
#define F7_SCAN_MS	30000			/* the monitor's window */
static struct f7_out	f7o[F7_OUTS];
static int		f7o_n, f7o_more;

/* The first line of path into buf, its newline cut; "" if none. */
static void
f7_read(const char *path, char *buf, size_t len)
{
	FILE	*f;

	buf[0] = '\0';
	if ((f = fopen(path, "re")) == NULL)
		return;
	if (fgets(buf, (int)len, f) == NULL)
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	(void)fclose(f);
}

static void
f7_sample(void)
{
	const struct input_rec		*rec;
	struct wlr_output_layout_output	*lo;
	struct wlr_output		*focus = panel_where();
	struct f7_in			 t;
	struct f7_usb			 u;
	struct dirent			*de;
	DIR				*d;
	FILE				*f;
	unsigned char			 db[F7_DESC];
	char				 path[PATH_MAX], v[16], w[4];
	size_t				 dn, o;
	int				 i, j, k, n;

	/* The record, newest first: a device refused now is never "more". */
	rec = input_recs(&n);
	for (f7i_n = 0; f7i_n < n; f7i_n++) {
		(void)strlcpy(f7i[f7i_n].name, rec[f7i_n].name,
		    sizeof(f7i[f7i_n].name));
		f7i[f7i_n].kind = rec[f7i_n].kind;
		f7i[f7i_n].at_ms = rec[f7i_n].at_ms;
		f7i[f7i_n].refused = rec[f7i_n].refused;
		f7i[f7i_n].gone = rec[f7i_n].gone;
		f7i[f7i_n].phys[0] = '\0';
		if (!rec[f7i_n].gone && rec[f7i_n].sysname[0] != '\0' &&
		    snprintf(path, sizeof(path),
		    "/sys/class/input/%s/device/phys", rec[f7i_n].sysname) <
		    (int)sizeof(path))
			f7_read(path, f7i[f7i_n].phys, sizeof(f7i[f7i_n].phys));
	}
	for (i = 1; i < f7i_n; i++)
		for (j = i; j > 0 && f7i[j - 1].at_ms < f7i[j].at_ms; j--) {
			t = f7i[j];
			f7i[j] = f7i[j - 1];
			f7i[j - 1] = t;
		}

	/*
	 * The USB devices: B-P, not an interface (B-P:C.I), not a hub.  A
	 * waiting one (authorized 0) is listed first and never one of the
	 * "more": a full list gives a taken one's row up for it.
	 */
	f7u_n = f7u_more = f7u_wait = 0;
	if ((d = opendir("/sys/bus/usb/devices")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (strchr(de->d_name, '-') == NULL ||
			    strchr(de->d_name, ':') != NULL)
				continue;
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/bDeviceClass", de->d_name);
			f7_read(path, v, sizeof(v));
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/authorized", de->d_name);
			f7_read(path, w, sizeof(w));
			/* A waiting hub is listed: behind it, nothing comes. */
			if (v[0] == '\0' || (strtoul(v, NULL, 16) == 0x09 &&
			    w[0] != '0'))
				continue;
			i = f7u_n;
			if (f7u_n == F7_USBS) {
				for (i = 0; i < F7_USBS && (w[0] != '0' ||
				    f7u[i].waiting); i++)
					;
				f7u_more++;
				if (i == F7_USBS)
					continue;
			} else
				f7u_n++;
			(void)strlcpy(f7u[i].port, de->d_name,
			    sizeof(f7u[i].port));
			f7u[i].cls = (unsigned int)strtoul(v, NULL, 16);
			f7u[i].waiting = w[0] == '0';
			for (j = 0; j < f7_ngone && strcmp(f7_gone[j],
			    de->d_name) != 0; j++)
				;
			f7u[i].removed = f7u[i].waiting && j < f7_ngone;
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/idVendor", de->d_name);
			f7_read(path, v, sizeof(v));
			f7u[i].vid = (unsigned int)strtoul(v, NULL, 16);
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/idProduct", de->d_name);
			f7_read(path, v, sizeof(v));
			f7u[i].pid = (unsigned int)strtoul(v, NULL, 16);
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/bcdDevice", de->d_name);
			f7_read(path, v, sizeof(v));
			f7u[i].bcd = (unsigned int)strtoul(v, NULL, 16);
			/*
			 * Class 00 or ef: each interface descriptor's class,
			 * every configuration's, each once.  The device
			 * descriptor first (18 bytes), then each
			 * configuration's, each descriptor its length and
			 * its type first.
			 */
			f7u[i].nif = 0;
			f7u[i].ifmore = false;
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/descriptors", de->d_name);
			if ((f7u[i].cls != 0x00 && f7u[i].cls != 0xef) ||
			    (f = fopen(path, "re")) == NULL)
				continue;
			dn = fread(db, 1, sizeof(db), f);
			(void)fclose(f);
			f7u[i].ifmore = dn == sizeof(db);
			for (o = 18; o + 2 <= dn && db[o] >= 2; o += db[o]) {
				if (db[o + 1] != 0x04 || db[o] < 9 ||
				    o + 9 > dn)
					continue;
				for (k = 0; k < f7u[i].nif &&
				    f7u[i].ifcls[k] != db[o + 5]; k++)
					;
				if (k < f7u[i].nif)
					continue;
				if (f7u[i].nif == F7_IFCLS) {
					f7u[i].ifmore = true;
					break;
				}
				f7u[i].ifcls[f7u[i].nif++] = db[o + 5];
			}
		}
		(void)closedir(d);
	}
	for (i = 0; i < f7u_n; i++)
		if (f7u[i].waiting) {
			u = f7u[i];
			f7u[i] = f7u[f7u_wait];
			f7u[f7u_wait++] = u;
		}
	/* The mark is a port: a device come since keeps it where it was. */
	for (i = 0; i < f7u_n && strcmp(f7u[i].port, f7_mark) != 0; i++)
		;
	if (i < f7u_n)
		f7_sel = i;
	else if (f7_sel >= f7u_n)
		f7_sel = f7u_n > 0 ? f7u_n - 1 : 0;
	f7_mark[0] = '\0';
	if (f7_sel < f7u_n)
		(void)strlcpy(f7_mark, f7u[f7_sel].port, sizeof(f7_mark));

	/* The outputs, as the layout has them. */
	f7o_n = f7o_more = 0;
	wl_list_for_each(lo, &output_layout->outputs, link) {
		if (f7o_n == F7_OUTS) {
			f7o_more++;
			continue;
		}
		(void)strlcpy(f7o[f7o_n].name, lo->output->name,
		    sizeof(f7o[f7o_n].name));
		(void)snprintf(f7o[f7o_n].what, sizeof(f7o[f7o_n].what),
		    "%.31s %.31s", lo->output->make != NULL ?
		    lo->output->make : "", lo->output->model != NULL ?
		    lo->output->model : "");
		f7o[f7o_n].w = lo->output->width;
		f7o[f7o_n].h = lo->output->height;
		f7o[f7o_n].mhz = lo->output->refresh;
		f7o[f7o_n].scale = lo->output->scale;
		f7o[f7o_n].x = lo->x;
		f7o[f7o_n].y = lo->y;
		f7o[f7o_n].focus = lo->output == focus;
		f7o_n++;
	}
}

/* A USB device's or interface's class (usb.org's base class codes). */
static const char *
f7_class(unsigned int cls)
{
	switch (cls) {
	case 0x01:
		return ("audio");
	case 0x02:
		return ("communications");
	case 0x03:
		return ("human interface");
	case 0x05:
		return ("physical");
	case 0x06:
		return ("image");
	case 0x07:
		return ("printer");
	case 0x08:
		return ("mass storage");
	case 0x09:
		return ("hub");
	case 0x0a:
		return ("cdc data");
	case 0x0b:
		return ("smart card");
	case 0x0d:
		return ("content security");
	case 0x0e:
		return ("video");
	case 0x0f:
		return ("healthcare");
	case 0x10:
		return ("audio/video");
	case 0x11:
		return ("billboard");
	case 0x12:
		return ("usb-c bridge");
	case 0x13:
		return ("bulk display");
	case 0x3c:
		return ("i3c");
	case 0xdc:
		return ("diagnostic");
	case 0xe0:
		return ("wireless");
	case 0xef:
		return ("miscellaneous");
	case 0xfe:
		return ("application");
	case 0xff:
		return ("vendor's own");
	default:
		return ("unknown");
	}
}

/*
 * Line idx of F7 into raw: the inputs from line 2, the USB devices from
 * line 15, the outputs from line 24.
 */
static void
f7_line(char *raw, size_t len, int idx)
{
	static const char	*kind[] = { "", "keyboard", "pointer", "touch",
				    "tablet", "pad", "switch" };
	const struct f7_in	*in;
	const struct f7_usb	*u;
	const struct f7_out	*o;
	char			 came[32], cls[F7_IFCLS * 24];
	uint64_t		 s, now;
	int			 i;

	now = session_now_ms();
	if (idx == 0 && now < f7_scan_until)
		(void)snprintf(raw, len, "scanning, %" PRIu64 " s left    "
		    "Up Down mark    Enter accepts the device marked    Esc "
		    "ends", (f7_scan_until - now + 999) / 1000);
	else if (idx == 0)
		(void)snprintf(raw, len, "Up Down mark    d delete    %sEsc "
		    "closes    a device plugged in now: %s", allow_hotplug ? "" :
		    "r rescan    ", allow_hotplug ? "taken" :
		    "refused, once the boot's are in");
	else if (idx == 1)
		(void)snprintf(raw, len, "  %-13s %-8s %9s  %-22s %s", "input",
		    "kind", "came", "where", "name");
	else if (idx == 2 && f7i_n == 0)
		(void)snprintf(raw, len, "  none handed to the compositor");
	else if (idx >= 2 && idx - 2 < f7i_n && idx - 2 < F7_INPUTS) {
		/* The name last: escaped, it can be four cells a byte. */
		in = &f7i[idx - 2];
		s = in->at_ms / 1000;
		(void)snprintf(came, sizeof(came), "%" PRIu64 ":%02" PRIu64
		    ":%02" PRIu64, s / 3600, s % 3600 / 60, s % 60);
		(void)snprintf(raw, len, "  %-13s %-8s %9s  %-22.22s %.28s",
		    in->refused ? (in->gone ? "refused, gone" : "refused") :
		    (in->gone ? "gone" : "taken"),
		    in->kind >= INPUT_REC_KEYBOARD &&
		    in->kind <= INPUT_REC_SWITCH ? kind[in->kind] : "-", came,
		    in->phys[0] != '\0' ? in->phys : "-", in->name);
	} else if (idx == 2 + F7_INPUTS && f7i_n > F7_INPUTS)
		(void)snprintf(raw, len, "  and %d more", f7i_n - F7_INPUTS);
	else if (idx == 14)
		(void)snprintf(raw, len, "  %-12s %-9s %-5s %-18s %s", "usb",
		    "id", "fw", "state", "class");
	else if (idx == 15 && f7u_n == 0)
		(void)snprintf(raw, len, "  no USB devices");
	else if (idx >= 15 && idx - 15 < f7u_n) {
		/*
		 * Not its product string: reading it takes the device's
		 * lock, held through its probe, which a BadUSB stretches for
		 * seconds a transfer -- on the compositor's loop.
		 */
		u = &f7u[idx - 15];
		cls[0] = '\0';
		for (i = 0; i < u->nif; i++)
			(void)snprintf(cls + strlen(cls), sizeof(cls) -
			    strlen(cls), "%s%s", i > 0 ? ", " : "",
			    f7_class(u->ifcls[i]));
		(void)snprintf(raw, len,
		    "%c %-12.12s %04x:%04x %2x.%02x %-18s %02x %s%s",
		    idx - 15 == f7_sel ? '>' : ' ', u->port, u->vid & 0xffff,
		    u->pid & 0xffff, u->bcd >> 8 & 0xff, u->bcd & 0xff,
		    u->removed ? "removed" : u->waiting ?
		    "waiting: no driver" : "", u->cls & 0xff, u->cls != 0x00 &&
		    u->cls != 0xef ? f7_class(u->cls) : u->nif > 0 ? cls :
		    "unknown", u->ifmore ? ", more" : "");
	} else if (idx == 15 + F7_USBS && f7u_more > 0)
		(void)snprintf(raw, len, "  and %d more", f7u_more);
	else if (idx == 23)
		(void)snprintf(raw, len, "  %-12s %-32s %-16s %5s  %s",
		    "output", "make, model", "mode", "scale", "at");
	else if (idx >= 24 && idx - 24 < f7o_n) {
		o = &f7o[idx - 24];
		(void)snprintf(raw, len, "  %-12.12s %-32.32s %5dx%-5d%3d Hz "
		    "%5.2f  %d,%d%s", o->name, o->what, o->w, o->h,
		    (o->mhz + 500) / 1000, (double)o->scale, o->x, o->y,
		    o->focus ? "  the focus" : "");
	} else if (idx == 24 + F7_OUTS && f7o_more > 0)
		(void)snprintf(raw, len, "  and %d more", f7o_more);
}

/*
 * F8 machine: the cpus, each core's use, the memory and the
 * swap, the battery, its draw and its time left, the fan, and how long
 * it has been up, from /proc and /sys; never the kernel's command line.
 * Below, each firmware that says its version, as the monitor read it
 * (FW_STATUS): the BIOS, the microcode, a GPU's blobs, each disk's.
 * Sampled on open and once a second while open; the rings from the
 * start.  Each session's memory is on F2, opened or listed.
 */
#define F8_FW_LINE	12	/* the firmware's first, then one row apart */
#define F8_FW_ROWS	16	/* the firmware listed at most */
#define F8_LINES	(F8_FW_LINE + 1 + F8_FW_ROWS)
#define F8_CORES	64	/* the cores drawn a bar each */
#define F8_BAR_COL	13	/* where the memory's and the cores' bars start */
static long		 f8_cpus;
static long long	 f8_mem, f8_avail, f8_cache;	/* MiB */
static long long	 f8_swap, f8_swap_free;		/* MiB */
static long long	 f8_up;			/* seconds */
static char		 f8_model[128];
static char		 f8_load[32];		/* /proc/loadavg's three */
static int		 f8_bat = F2_NONE;	/* percent */
static char		 f8_bat_status[16];
static long long	 f8_bat_mw = F2_NONE;	/* its draw, milliwatts */
static long long	 f8_bat_min = F2_NONE;	/* to empty or to full */
/* The fans, from the monitor (FAN_STATUS): its last pass, each 5 s. */
static struct helper_fan_status	 f8fs;
static bool			 f8fs_ok;
/* The firmware's versions, from the monitor (FW_STATUS): F8's and F1's. */
static struct helper_fw_status	 panel_fw;
static bool			 panel_fw_ok;

/*
 * The graphs' rings, once a second: the whole machine's cpu in tenths
 * of a percent (/proc/stat), and the cpu's temperature in tenths of a
 * degree from the first hwmon sensor of a cpu kind, found once.
 */
#define F8_GRAPH_COL	50
#define F8_TEMP_MAX	1000	/* 100.0 C: a graph's full height */
static int		 f8_cpu_hist[PANEL_HIST], f8_ncpu;
static int		 f8_temp_hist[PANEL_HIST], f8_ntemp;
static long long	 f8_ptotal = F2_NONE, f8_pidle;
static int		 f8_cpu_now = F2_NONE, f8_temp_now = F2_NONE;
/* Each core's use since the last second; the cores the last had. */
static long long	 f8_core_ptotal[F8_CORES], f8_core_pidle[F8_CORES];
static int		 f8_core_now[F8_CORES], f8_ncore, f8_core_had;
static char		 f8_temp_name[32], f8_temp_path[64];
static bool		 f8_temp_looked;

/*
 * The cpu's sensor, its temp1_input: the first of these kinds any hwmon
 * has, in this order.  Each is a register read; no ACPI zone (acpitz),
 * whose read runs the firmware, often through the EC, for tens of
 * milliseconds -- on the compositor's loop, once a second.
 */
static void
f8_temp_find(void)
{
	static const char	*cpu[] = { "coretemp", "k10temp", "zenpower",
				    "cpu_thermal" };
	char			 path[64], name[32];
	FILE			*f;
	size_t			 j;
	int			 i;

	f8_temp_looked = true;
	for (j = 0; j < sizeof(cpu) / sizeof(cpu[0]); j++)
		for (i = 0; i < 32; i++) {
			(void)snprintf(path, sizeof(path),
			    "/sys/class/hwmon/hwmon%d/name", i);
			if ((f = fopen(path, "re")) == NULL)
				continue;
			name[0] = '\0';
			if (fgets(name, sizeof(name), f) != NULL)
				name[strcspn(name, "\n")] = '\0';
			(void)fclose(f);
			if (strcmp(name, cpu[j]) != 0)
				continue;
			(void)snprintf(f8_temp_path, sizeof(f8_temp_path),
			    "/sys/class/hwmon/hwmon%d/temp1_input", i);
			(void)strlcpy(f8_temp_name, name,
			    sizeof(f8_temp_name));
			return;
		}
}

/* One second onto F8's graphs: the cpu since the last, and the heat. */
static void
f8_ring(void)
{
	char		 line[256], name[16];
	long long	 v[8], total, idle;
	FILE		*f;
	int		 i, c;

	f8_cpu_now = F2_NONE;
	f8_ncore = 0;
	/* The whole machine's line, then a line a core; then the rest. */
	if ((f = fopen("/proc/stat", "re")) != NULL) {
		while (fgets(line, sizeof(line), f) != NULL &&
		    strncmp(line, "cpu", 3) == 0) {
			if (sscanf(line, "%15s %lld %lld %lld %lld %lld %lld "
			    "%lld %lld", name, &v[0], &v[1], &v[2], &v[3],
			    &v[4], &v[5], &v[6], &v[7]) != 9)
				continue;
			for (i = 0, total = 0; i < 8; i++)
				total += v[i];
			idle = v[3] + v[4];
			if (strcmp(name, "cpu") == 0) {
				if (f8_ptotal != F2_NONE && total > f8_ptotal &&
				    idle >= f8_pidle)
					f8_cpu_now = (int)(1000 - 1000 *
					    (idle - f8_pidle) /
					    (total - f8_ptotal));
				f8_ptotal = total;
				f8_pidle = idle;
				continue;
			}
			if (f8_ncore == F8_CORES)
				continue;
			c = f8_ncore++;
			f8_core_now[c] = F2_NONE;
			if (c < f8_core_had && total > f8_core_ptotal[c] &&
			    idle >= f8_core_pidle[c])
				f8_core_now[c] = (int)(1000 - 1000 *
				    (idle - f8_core_pidle[c]) /
				    (total - f8_core_ptotal[c]));
			f8_core_ptotal[c] = total;
			f8_core_pidle[c] = idle;
		}
		(void)fclose(f);
	}
	f8_core_had = f8_ncore;
	panel_hist_push(f8_cpu_hist, &f8_ncpu, f8_cpu_now);
	if (!f8_temp_looked)
		f8_temp_find();
	f8_temp_now = F2_NONE;
	if (f8_temp_path[0] != '\0' && (f = fopen(f8_temp_path, "re")) != NULL) {
		if (fscanf(f, "%d", &i) == 1 && i > 0)
			f8_temp_now = i / 100;
		(void)fclose(f);
	}
	panel_hist_push(f8_temp_hist, &f8_ntemp, f8_temp_now);
}

/* A number of /sys/class/power_supply/psy/file, not below 0, or F2_NONE. */
static long long
f8_psy(const char *psy, const char *file)
{
	char		 path[PATH_MAX];
	FILE		*f;
	long long	 v = F2_NONE;

	if (snprintf(path, sizeof(path), "/sys/class/power_supply/%s/%s",
	    psy, file) >= (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
		return (F2_NONE);
	if (fscanf(f, "%lld", &v) != 1 || v < 0)
		v = F2_NONE;
	(void)fclose(f);
	return (v);
}

/*
 * The battery's draw and its time to empty (discharging) or to full
 * (charging), from its energy in uWh and power in uW, or its charge in
 * uAh, current in uA and voltage in uV, whichever its driver has.
 */
static void
f8_draw(const char *psy)
{
	long long	 rate, now, full, uv;
	bool		 charging;

	f8_bat_mw = f8_bat_min = F2_NONE;
	charging = strcmp(f8_bat_status, "Charging") == 0;
	if ((rate = f8_psy(psy, "power_now")) != F2_NONE) {
		now = f8_psy(psy, "energy_now");
		full = f8_psy(psy, "energy_full");
		f8_bat_mw = rate / 1000;
	} else if ((rate = f8_psy(psy, "current_now")) != F2_NONE) {
		now = f8_psy(psy, "charge_now");
		full = f8_psy(psy, "charge_full");
		if ((uv = f8_psy(psy, "voltage_now")) != F2_NONE)
			f8_bat_mw = rate / 1000 * (uv / 1000) / 1000;
	} else
		return;
	if (rate <= 0 || now == F2_NONE)
		return;
	if (charging && full != F2_NONE && full >= now)
		f8_bat_min = (full - now) * 60 / rate;
	else if (strcmp(f8_bat_status, "Discharging") == 0)
		f8_bat_min = now * 60 / rate;
}

/* The first battery the kernel has: its charge and whether it drains. */
static void
f8_battery(void)
{
	struct dirent	*d;
	DIR		*dir;
	FILE		*f;
	char		 path[PATH_MAX], v[32];
	int		 n;

	f8_bat = F2_NONE;
	f8_bat_status[0] = '\0';
	f8_bat_mw = f8_bat_min = F2_NONE;
	if ((dir = opendir("/sys/class/power_supply")) == NULL)
		return;
	while (f8_bat == F2_NONE && (d = readdir(dir)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/type", d->d_name);
		if ((f = fopen(path, "re")) == NULL)
			continue;
		v[0] = '\0';
		if (fgets(v, sizeof(v), f) != NULL)
			v[strcspn(v, "\n")] = '\0';
		(void)fclose(f);
		if (strcmp(v, "Battery") != 0)
			continue;
		/*
		 * Not a device's own (a HID mouse's, a BadUSB's): its
		 * capacity is a control transfer to it, 5 s at most, on the
		 * loop, each tick.
		 */
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/scope", d->d_name);
		if ((f = fopen(path, "re")) != NULL) {
			v[0] = '\0';
			if (fgets(v, sizeof(v), f) != NULL)
				v[strcspn(v, "\n")] = '\0';
			(void)fclose(f);
			if (strcmp(v, "Device") == 0)
				continue;
		}
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/capacity", d->d_name);
		if ((f = fopen(path, "re")) != NULL) {
			if (fscanf(f, "%d", &n) == 1 && n >= 0 && n <= 100)
				f8_bat = n;
			(void)fclose(f);
		}
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/status", d->d_name);
		if ((f = fopen(path, "re")) != NULL) {
			if (fgets(f8_bat_status, sizeof(f8_bat_status),
			    f) != NULL)
				f8_bat_status[strcspn(f8_bat_status,
				    "\n")] = '\0';
			(void)fclose(f);
		}
		if (f8_bat != F2_NONE)
			f8_draw(d->d_name);
	}
	(void)closedir(dir);
}

/* The number after key in /proc/meminfo, in MiB, or F2_NONE. */
static long long
f8_meminfo(const char *key)
{
	char		 line[128], k[64];
	long long	 v = F2_NONE, n;
	FILE		*f;

	if ((f = fopen("/proc/meminfo", "re")) == NULL)
		return (F2_NONE);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%63[^:]: %lld", k, &n) == 2 &&
		    strcmp(k, key) == 0) {
			v = n / 1024;
			break;
		}
	(void)fclose(f);
	return (v);
}

static void
f8_sample(void)
{
	char		 line[256], *p;
	double		 up;
	FILE		*f;

	f8_cpus = sysconf(_SC_NPROCESSORS_ONLN);
	f8_mem = f8_meminfo("MemTotal");
	f8_avail = f8_meminfo("MemAvailable");
	f8_cache = f8_meminfo("Cached");
	f8_swap = f8_meminfo("SwapTotal");
	f8_swap_free = f8_meminfo("SwapFree");
	f8fs_ok = privsep_fan_status(&f8fs) == 0;
	panel_fw_ok = privsep_fw_status(&panel_fw) == 0;
	f8_load[0] = '\0';
	if ((f = fopen("/proc/loadavg", "re")) != NULL) {
		if (fgets(line, sizeof(line), f) != NULL &&
		    (p = strchr(line, ' ')) != NULL &&
		    (p = strchr(p + 1, ' ')) != NULL &&
		    (p = strchr(p + 1, ' ')) != NULL) {
			*p = '\0';
			(void)strlcpy(f8_load, line, sizeof(f8_load));
		}
		(void)fclose(f);
	}
	f8_battery();
	f8_up = F2_NONE;
	if ((f = fopen("/proc/uptime", "re")) != NULL) {
		if (fscanf(f, "%lf", &up) == 1 && up >= 0)
			f8_up = (long long)up;
		(void)fclose(f);
	}
	f8_model[0] = '\0';
	if ((f = fopen("/proc/cpuinfo", "re")) != NULL) {
		while (fgets(line, sizeof(line), f) != NULL)
			if (strncmp(line, "model name", 10) == 0 &&
			    (p = strchr(line, ':')) != NULL) {
				p += strspn(p + 1, " \t") + 1;
				p[strcspn(p, "\n")] = '\0';
				(void)snprintf(f8_model, sizeof(f8_model), "%s",
				    p);
				break;
			}
		(void)fclose(f);
	}
}

/*
 * Line idx of F8 into raw.  Lines 2 and 3 keep to 46 columns: their
 * graphs start at F8_GRAPH_COL; line 5 is the memory's bar, no words;
 * line 8's bars, a core each, start at F8_BAR_COL.
 */
static void
f8_line(char *raw, size_t len, int idx)
{
	char		a[64], b[64], c[32], d[32];
	size_t		o;
	uint32_t	i;

	switch (idx) {
	case 0:
		(void)snprintf(raw, len, "once a second    Esc closes");
		break;
	case 1:
		if (f8_model[0] != '\0')
			(void)snprintf(raw, len, "  cpu       %.60s, %ld "
			    "threads", f8_model, f8_cpus);
		else
			(void)snprintf(raw, len, "  cpu       %ld threads",
			    f8_cpus);
		break;
	case 2:
		if (f8_cpu_now == F2_NONE)
			(void)snprintf(raw, len, "  cpu use     -   load %s",
			    f8_load);
		else
			(void)snprintf(raw, len, "  cpu use   %3d %%   load %s",
			    (f8_cpu_now + 5) / 10, f8_load);
		break;
	case 3:
		if (f8_temp_now == F2_NONE)
			(void)snprintf(raw, len, "  temp      no cpu sensor");
		else
			(void)snprintf(raw, len, "  temp      %3d C   %.16s",
			    (f8_temp_now + 5) / 10, f8_temp_name);
		break;
	case 4:
		(void)snprintf(raw, len, "  memory    %s: used %s, cache %s, "
		    "available %s", panel_gib(a, sizeof(a), f8_mem),
		    panel_gib(b, sizeof(b), f8_mem == F2_NONE ||
		    f8_avail == F2_NONE ? F2_NONE : f8_mem - f8_avail),
		    panel_gib(c, sizeof(c), f8_cache),
		    panel_gib(d, sizeof(d), f8_avail));
		break;
	case 6:
		if (f8_bat == F2_NONE) {
			(void)snprintf(raw, len, "  battery   none");
			break;
		}
		a[0] = b[0] = '\0';
		if (f8_bat_mw != F2_NONE)
			(void)snprintf(a, sizeof(a), ", %lld.%lld W",
			    f8_bat_mw / 1000, f8_bat_mw % 1000 / 100);
		if (f8_bat_min != F2_NONE)
			(void)snprintf(b, sizeof(b), ", %lld:%02lld %s",
			    f8_bat_min / 60, f8_bat_min % 60,
			    strcmp(f8_bat_status, "Charging") == 0 ?
			    "to full" : "left");
		(void)snprintf(raw, len, "  battery   %d %%, %.15s%s%s",
		    f8_bat, f8_bat_status[0] != '\0' ? f8_bat_status : "-",
		    a, b);
		break;
	case 8:
		(void)snprintf(raw, len, "  cores");
		break;
	case 9:
		if (f8_swap == F2_NONE || f8_swap == 0)
			(void)snprintf(raw, len, "  swap      none");
		else
			(void)snprintf(raw, len, "  swap      %s of %s used",
			    panel_gib(a, sizeof(a), f8_swap_free == F2_NONE ?
			    F2_NONE : f8_swap - f8_swap_free),
			    panel_gib(b, sizeof(b), f8_swap));
		break;
	case 10:
		/* Each hwmon's name, then its fans: "dell_smm 3104 3087". */
		if (!f8fs_ok) {
			(void)snprintf(raw, len, "  fan       not read: no "
			    "monitor to ask");
			break;
		}
		if (f8fs.n == 0) {
			(void)snprintf(raw, len, "  fan       none the kernel "
			    "reads");
			break;
		}
		o = (size_t)snprintf(raw, len, "  fan      ");
		for (i = 0; i < f8fs.n && o < len; i++) {
			if (i == 0 || strcmp(f8fs.f[i].name,
			    f8fs.f[i - 1].name) != 0)
				o += (size_t)snprintf(raw + o, len - o,
				    " %.16s", f8fs.f[i].name);
			if (o >= len)
				break;
			if (f8fs.f[i].rpm == HELPER_FAN_ASLEEP)
				o += (size_t)snprintf(raw + o, len - o,
				    " asleep");
			else if (f8fs.f[i].rpm == HELPER_FAN_UNREAD)
				o += (size_t)snprintf(raw + o, len - o, " -");
			else
				o += (size_t)snprintf(raw + o, len - o, " %u",
				    f8fs.f[i].rpm);
		}
		if (o < len)
			(void)snprintf(raw + o, len - o, " rpm");
		break;
	case 7:
		if (f8_up == F2_NONE)
			(void)snprintf(raw, len, "  up        -");
		else
			(void)snprintf(raw, len,
			    "  up        %lldd %02lld:%02lld", f8_up / 86400,
			    f8_up % 86400 / 3600, f8_up % 3600 / 60);
		break;
	default:
		/* The firmware, a line each: what, its version, the rest. */
		i = (uint32_t)(idx - F8_FW_LINE);
		if (idx < F8_FW_LINE)
			break;
		if (!panel_fw_ok) {
			if (i == 0)
				(void)snprintf(raw, len, "  firmware  not read: "
				    "no monitor to ask");
		} else if (panel_fw.n == 0) {
			if (i == 0)
				(void)snprintf(raw, len, "  firmware  none says "
				    "its version");
		} else if (i < F8_FW_ROWS && i < panel_fw.n)
			(void)snprintf(raw, len, "  %-9s %-12.12s %-28.39s %.40s",
			    i == 0 ? "firmware" : "", panel_fw.f[i].what,
			    panel_fw.f[i].ver, panel_fw.f[i].about);
		else if (i == F8_FW_ROWS && panel_fw.n > F8_FW_ROWS)
			(void)snprintf(raw, len, "            and %u more",
			    panel_fw.n - F8_FW_ROWS);
		break;
	}
}

/*
 * F4 alerts: the guru's, as the band shows them one at a time: those
 * waiting and the lost line, then those continued this boot, each its
 * id, what happened, its session and how often, F4_LIST at a time about
 * the selected one; then the selected one taken apart -- its code's
 * digits named, what happened, what to do, where the log is.  RAM only.
 * One row apart, as F3.
 */
#define F4_LIST		8
#define F4_DETAIL	(2 + F4_LIST + 1)	/* the first line of it */
#define F4_LINES	(F4_DETAIL + 11)

static int	f4_sel;

/* The subsystems' names, S of #DSCCEEEE (alert.h). */
/* How many alerts F4 lists: those waiting, the lost line, those done. */
static int
f4_count(void)
{
	struct guru_alert	a;
	bool			waiting;
	int			n = 0;

	while (guru_list(n, &a, &waiting))
		n++;
	return (n);
}

/* The detail's line d (0..10) of alert a into raw. */
static void
f4_detail(char *raw, size_t len, int d, const struct guru_alert *a)
{
	const struct alert_words	*w = alert_words(a->code);
	uint32_t			 sub, cls, err;
	char				 id[ALERT_ID_LEN], obj[32];

	sub = (a->code >> 24) & 0x0f;	/* one hex digit, below D's */
	cls = (a->code >> 16) & 0xff;
	err = a->code & 0xffff;
	alert_object(obj, sizeof(obj), a->code, a->object);
	switch (d) {
	case 0:
		alert_id(id, a->code, a->object);
		(void)snprintf(raw, len, "  %s%s%s", id,
		    a->name[0] != '\0' ? "  " : "", a->name);
		break;
	case 1:
		(void)snprintf(raw, len, "  %c  %" PRIX32 "  %02" PRIX32
		    "  %04" PRIX32 "   %08" PRIX32, alert_dead(a->code) ? '8' :
		    '0', sub, cls, err, a->object);
		break;
	case 2:
		(void)snprintf(raw, len, "  |  |  |   |      `- %s", obj);
		break;
	case 3:
		(void)snprintf(raw, len, "  |  |  |   `- error %04" PRIX32, err);
		break;
	case 4:
		(void)snprintf(raw, len, "  |  |  `- class %02" PRIX32, cls);
		break;
	case 5:
		(void)snprintf(raw, len, "  |  `- subsystem %" PRIX32 ": %s",
		    sub, alert_sub_name(a->code));
		break;
	case 6:
		(void)snprintf(raw, len, "  `- %s", alert_dead(a->code) ?
		    "8: a dead end" : "0: recoverable");
		break;
	case 8:
		(void)snprintf(raw, len, "  what happened   %s",
		    w != NULL ? w->what : "?");
		break;
	case 9:
		(void)snprintf(raw, len, "  what to do      %s",
		    w != NULL ? w->todo : "?");
		break;
	default:
		break;
	}
}

static void
f4_line(char *raw, size_t len, int idx)
{
	const struct alert_words	*w;
	struct guru_alert		 a;
	char				 id[ALERT_ID_LEN], n[32];
	bool				 waiting;
	int				 top, i;

	if (idx == 0) {
		(void)snprintf(raw, len, "%d waiting    Up/Down selects    "
		    "Esc closes", guru_waiting());
		return;
	}
	if (idx == 1) {
		if (!guru_list(0, &a, &waiting))
			(void)snprintf(raw, len, "  none this boot");
		else
			(void)snprintf(raw, len, "  %-7s  %-18s  %s", "",
			    "alert", "what happened");
		return;
	}
	if (idx >= F4_DETAIL) {
		if (guru_list(f4_sel, &a, &waiting))
			f4_detail(raw, len, idx - F4_DETAIL, &a);
		return;
	}
	if (idx >= 2 + F4_LIST)
		return;
	top = f4_sel < F4_LIST ? 0 : f4_sel - F4_LIST + 1;
	i = top + idx - 2;
	if (!guru_list(i, &a, &waiting))
		return;
	alert_id(id, a.code, a.object);
	w = alert_words(a.code);
	n[0] = '\0';
	if (a.count > 1)
		(void)snprintf(n, sizeof(n), " x%" PRIu32, a.count);
	(void)snprintf(raw, len, "%c %-7s  %s  %s%s%s%s", i == f4_sel ? '>' :
	    ' ', waiting ? "waiting" : "done", id, w != NULL ? w->what : "?",
	    a.name[0] != '\0' ? "  " : "", a.name, n);
}

/*
 * A key on F4: Up and Down select an alert, only a real keyboard's on
 * an F4 a real keyboard opened, as F2's.
 */
static void
f4_key(xkb_keysym_t sym, bool real)
{
	int	n;

	if (panel_real && !real) {
		warnx("panel 4: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	n = f4_count();
	if (sym == XKB_KEY_Up && f4_sel > 0)
		f4_sel--;
	else if (sym == XKB_KEY_Down && f4_sel < n - 1)
		f4_sel++;
	else
		return;
	panel_draw();
}

/*
 * F10 power, a menu (#open-panels-v3): lock the screen, sleep (the lock
 * first), reboot, power off, each on Enter; under the
 * lock, no lock; under the items, the last sleep's line, the monitor's
 * why it ended.  Enter acts only when a real keyboard opened F10,
 * pressed it, and F10 is drawn, as the power off alone did.  None of
 * these is 0.  The selection is the item, never its place: a client
 * that locks or unlocks changes the list, and a real Enter must never
 * land on an item it did not choose.
 */
#define F10_LOCK	1
#define F10_REBOOT	2
#define F10_OFF		3
#define F10_SLEEP	4
#define F10_ITEMS	4

static int	f10_sel = F10_LOCK;

/* The items the menu has now, into it[F10_ITEMS]: how many. */
static int
f10_items(int it[F10_ITEMS])
{
	int	n = 0;

	if (!session_locked())
		it[n++] = F10_LOCK;
	it[n++] = F10_SLEEP;
	it[n++] = F10_REBOOT;
	it[n++] = F10_OFF;
	return (n);
}

/* The selected item's place in it[n]; -1 when it is not in the list. */
static int
f10_at(const int it[F10_ITEMS], int n)
{
	int	i;

	for (i = 0; i < n; i++)
		if (it[i] == f10_sel)
			return (i);
	return (-1);
}

static void
f10_line(char *raw, size_t len, int idx)
{
	int	it[F10_ITEMS], n;

	n = f10_items(it);
	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Enter does it    "
		    "Esc closes");
		return;
	}
	if (idx - 1 < n) {
		(void)snprintf(raw, len, "%c %-18s %s", it[idx - 1] == f10_sel ?
		    '>' : ' ', it[idx - 1] == F10_LOCK ? "lock the screen" :
		    it[idx - 1] == F10_SLEEP ? "sleep" :
		    it[idx - 1] == F10_REBOOT ? "reboot" : "power off",
		    it[idx - 1] == F10_LOCK ? "world password unlocks" :
		    it[idx - 1] == F10_SLEEP ? "locks first, wakes to lock" :
		    "stops sessions first");
		return;
	}
	if (idx == n + 2)
		(void)snprintf(raw, len, "  real keyboard only");
	else if (idx == n + 3 && dom0_sleep_last()[0] != '\0')
		(void)snprintf(raw, len, "  last sleep: %s", dom0_sleep_last());
}

static void
f10_key(xkb_keysym_t sym, bool real)
{
	int	it[F10_ITEMS], n, at;

	/* On an F10 a real keyboard opened, no client moves or acts. */
	if (panel_real && !real) {
		warnx("panel 10: a client's keyboard does nothing here");
		return;
	}
	n = f10_items(it);
	at = f10_at(it, n);
	switch (sym) {
	case XKB_KEY_Up:
		f10_sel = it[at > 0 ? at - 1 : 0];
		panel_draw();
		return;
	case XKB_KEY_Down:
		f10_sel = it[at == -1 ? 0 : at < n - 1 ? at + 1 : n - 1];
		panel_draw();
		return;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		break;
	default:
		return;
	}
	if (!real || !panel_real) {
		warnx("panel 10: a client's keyboard does nothing here");
		return;
	}
	if (!panel_drawn) {
		warnx("panel 10: not drawn; nothing done");
		return;
	}
	/* The list changed under the selection (a lock came or went). */
	if (at == -1) {
		warnx("panel 10: the menu changed; nothing done");
		f10_sel = it[0];
		panel_draw();
		return;
	}
	switch (f10_sel) {
	case F10_LOCK:
		warnx("panel 10: locking the screen");
		panel_close();
		dom0_lock_activate();
		break;
#ifdef SWM_DOM0
	case F10_SLEEP:
		warnx("panel 10: sleeping");
		panel_close();
		dom0_sleep("panel 10");
		break;
	case F10_REBOOT:
		warnx("panel 10: rebooting");
		action_reboot();
		break;
	case F10_OFF:
		warnx("panel 10: powering off");
		action_poweroff();
		break;
#endif
	default:
		break;
	}
}

/*
 * F3 log: this boot's lines from the kernel log, the monitor's to read
 * (LOG_TAIL): every line written from userspace -- the dom0's, and the
 * sessions' daemons', which write the same log -- never the kernel's.
 * The body's rows of them, newest last.  At the foot it follows the
 * log; scrolled back (back records from the last), the page is held at
 * the log's end then (end, its seq, as LOG_TAIL gave it), so lines that
 * come, or that the kernel drops from the log's start, never move it.
 * A word, typed after "/", keeps only the lines that hold it (case
 * ignored).  Left steps to the boot before, as the monitor saved its log
 * on swmdata (up to four), Right back toward this one.  Sampled on open,
 * on a key, and once a second while open and following this boot.
 */
#define F3_LINES	(1 + HELPER_LOG_LINES)

static struct helper_log_tail	 f3;
static bool			 f3_ok;
static char			 f3_match[HELPER_LOG_MATCH];
static bool			 f3_typing;	/* "/" typed, no Enter yet */
static uint64_t			 f3_end;	/* 0: following */
static uint32_t			 f3_back;	/* records from the last */
static uint32_t			 f3_boot;	/* 0 this; boots before */
/* The log's lines on the body, at most a reply's. */
static uint32_t
f3_rows(void)
{
	return ((uint32_t)(panel_body < HELPER_LOG_LINES ? panel_body :
	    HELPER_LOG_LINES));
}

static void
f3_sample(void)
{
	f3_ok = privsep_log_tail(f3_boot, f3_end, f3_back, f3_match,
	    &f3) == 0;
}

/* The lines drawn: the body's rows of the newest the reply holds. */
static uint32_t
f3_shown(void)
{
	if (!f3_ok)
		return (0);
	return (f3.n < f3_rows() ? f3.n : f3_rows());
}

/* Line idx of F3 into raw. */
static void
f3_line(char *raw, size_t len, int idx)
{
	uint32_t	n, b;

	n = f3_shown();
	if (idx == 0 && f3_typing)
		(void)snprintf(raw, len, "filter: %s_    Enter keeps    "
		    "Esc clears", f3_match);
	else if (idx == 0 && f3_ok) {
		b = f3.total > f3_back ? f3.total - f3_back : 0;
		if (f3_boot > 0)
			(void)snprintf(raw, len, "%u boot%s before: ", f3_boot,
			    f3_boot > 1 ? "s" : "");
		else
			raw[0] = '\0';
		if (n > 0)
			(void)snprintf(raw + strlen(raw), len - strlen(raw),
			    "lines %u-%u of %u", b - n + 1, b, f3.total);
		else
			(void)snprintf(raw + strlen(raw), len - strlen(raw),
			    "no lines of %u", f3.total);
		if (f3_match[0] != '\0')
			(void)snprintf(raw + strlen(raw), len - strlen(raw),
			    " holding \"%s\"", f3_match);
		(void)snprintf(raw + strlen(raw), len - strlen(raw),
		    "    Up Down PgUp PgDn scroll    Left Right boots    "
		    "/ filters    Esc closes");
	} else if (idx == 0)
		(void)snprintf(raw, len, "this boot, newest last, once a "
		    "second    Esc closes");
	else if (!f3_ok && idx == 1)
		(void)snprintf(raw, len, "  no log here: no monitor to read "
		    "it");
	else if (f3_ok && (uint32_t)(idx - 1) < f3.n)
		(void)snprintf(raw, len, "  %s", f3.line[idx - 1]);
}

/*
 * A key on F3: Up and Down scroll a line, Page Up and Page Down a page,
 * Left and Right step a boot back and forth;
 * "/" starts a word, printable keys and Backspace edit it, each asked
 * again as typed, Enter keeps it (Esc clears it, panel_key).  Only a
 * real keyboard's on an F3 a real keyboard opened, as F9's.
 */
static void
f3_key(xkb_keysym_t sym, bool real)
{
	size_t		len;
	uint32_t	max, page, back;

	if (panel_real && !real) {
		warnx("panel 3: a client's keyboard cannot scroll or filter");
		return;
	}
	if (f3_typing) {
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			f3_typing = false;
			warnx("panel 3: the filter kept");
			panel_draw();
			return;
		}
		len = strlen(f3_match);
		if (sym == XKB_KEY_BackSpace && len > 0)
			f3_match[len - 1] = '\0';
		else if (sym >= 0x20 && sym <= 0x7e &&
		    len + 1 < sizeof(f3_match)) {
			f3_match[len] = (char)sym;	/* ASCII keysyms */
			f3_match[len + 1] = '\0';
		} else
			return;
		f3_end = 0;
		f3_back = 0;
		f3_sample();
		panel_draw();
		return;
	}
	if (sym == XKB_KEY_slash) {
		warnx("panel 3: a filter typed");
		f3_typing = true;
		f3_match[0] = '\0';
		f3_end = 0;
		f3_back = 0;
		f3_sample();
		panel_draw();
		return;
	}
	if ((sym == XKB_KEY_Left && f3_boot + 1 < HELPER_LOG_BOOTS) ||
	    (sym == XKB_KEY_Right && f3_boot > 0)) {
		f3_boot += sym == XKB_KEY_Left ? 1 : -1;
		f3_end = 0;
		f3_back = 0;
		f3_sample();
		warnx("panel 3: %u boot%s before, %u lines", f3_boot,
		    f3_boot == 1 ? "" : "s", f3_ok ? f3.total : 0);
		panel_draw();
		return;
	}
	if (!f3_ok)
		return;
	max = f3.total > f3_rows() ? f3.total - f3_rows() : 0;
	page = f3_rows() > 1 ? f3_rows() - 1 : 1;
	back = f3_back;
	if (sym == XKB_KEY_Up && back < max)
		back++;
	else if (sym == XKB_KEY_Down && back > 0)
		back--;
	else if (sym == XKB_KEY_Prior && back < max)
		back = max - back > page ? back + page : max;
	else if (sym == XKB_KEY_Next && back > 0)
		back = back > page ? back - page : 0;
	else
		return;
	/* Held where the page was; at the foot, following again. */
	f3_end = back > 0 ? f3.end : 0;
	f3_back = back;
	f3_sample();
	panel_draw();
}

/* No filter, at the newest: on open, and Esc while a word is typed. */
static void
f3_clear(void)
{
	f3_typing = false;
	f3_match[0] = '\0';
	f3_end = 0;
	f3_back = 0;
	f3_sample();
}

/*
 * F5 network: the uplink, the net VM, the dom0's own address and where
 * the sessions sit, as the monitor holds them (NET_STATUS).  The net VM's
 * lease is the net VM's and not here.  Then the net VM's Wi-Fi
 * too: its link, and a row a network,
 * each the last scan saw and each of the world's list (WIFI, LIST: names,
 * never a passphrase).  Up and Down pick one; Enter on one not in the
 * list takes its passphrase, typed masked, Enter keeps it (WIFI, ADD),
 * Esc drops it; a hidden one (a row a security) takes its name first,
 * typed in clear, and is saved KEYS_WIFI_HIDDEN, so the net VM asks for
 * it by name; Delete forgets one of the list (FORGET).  A real
 * keyboard's alone, as F12's.  The passphrase lives here only while it
 * is typed, and is wiped at the save and at Esc.  Sampled on open and
 * once a second while open.
 */
static struct helper_net_status	 f5;
static bool			 f5_ok;
#define F5_WIFI_ROWS	(BUS_WIFI_SCAN_MAX + KEYS_WIFI_SLOTS + 1) /* Other */
/*
 * The lines: the Internet, its address, route and name servers, the
 * Wi-Fi (F5_WIFI), the uplink's mode (F5_UPLINK), multihome's standby
 * (F5_STANDBY), the sessions; a line apart, the networks, each a row,
 * and what is typed alone a line under them (f5_typed_line).
 */
#define F5_WIFI		5	/* the Wi-Fi's link */
#define F5_UPLINK	6	/* the uplink's mode, U's */
#define F5_STANDBY	7	/* multihome's other lease */
#define F5_MEASURE	9	/* a NIC measured here (mon_nicm_f5_line) */
#define F5_WIFI_FIRST	11	/* the first network's line */
/*
 * The network top (f5_top_line) sits a line under what is typed, the
 * Wi-Fi's last line, in the rows the body has left (panel_net_at): no
 * Wi-Fi row and no passphrase is ever pushed off by it.
 */
#define F5_LINES	(F5_WIFI_FIRST + F5_WIFI_ROWS + 4 + HELPER_NET_PORTS + 1)
struct f5_net {
	struct bus_wifi_net	net;
	bool			known;
	bool			seen;
	bool			other;	/* the last row: one named by hand */
};
/*
 * The network top's rows: the uplink's, then each port a session has, by
 * tag, f5_nrow of them.  Each tag's last minute, rx and tx
 * KiB/s, filled as the net VM's counters come (panel_net_sampled), a
 * device's alone: a new ifindex starts it again.  [0] the uplink's.
 */
struct f5_ring {
	int		rx[PANEL_HIST];
	int		tx[PANEL_HIST];
	int		n;
	uint64_t	ifindex;
};
_Static_assert(NET_RATE_NONE == F2_NONE, "a rate not known, a gap");
static struct f5_ring		 f5_ring[1 + HELPER_NET_PORTS];
static uint32_t			 f5_tag[1 + HELPER_NET_PORTS];
static int			 f5_nrow;
static struct f5_net		 f5_net[F5_WIFI_ROWS];
static size_t			 f5_nnet;
static size_t			 f5_sel;
/* The MEASURE row selected, Enter's: only while its approval waits. */
static bool			 f5_on_measure;
static int			 f5_typing;	/* 0, F5_NAME or F5_PASS */
#define F5_NAME		1		/* a hidden network's name */
#define F5_PASS		2
static char			 f5_pass[KEYS_WIFI_PASS_MAX + 1];
static struct bus_wifi_net	 f5_for;	/* the network typed for */
static bool			 f5_hidden;	/* f5_for a hidden row's */
static char			 f5_msg[96];

static int
f5_net_cmp(const void *a, const void *b)
{
	const struct bus_wifi_net	*x = &((const struct f5_net *)a)->net;
	const struct bus_wifi_net	*y = &((const struct f5_net *)b)->net;

	int				 c;

	c = bus_wifi_ssid_cmp(x->ssid, x->ssid_len, y->ssid, y->ssid_len);
	/* Hidden ones are a row a security (net_wifi_scan_parse). */
	return (c != 0 || x->ssid_len != 0 ? c : x->sec - y->sec);
}

/*
 * The networks the scans saw, each kept F5_KEEP_MS past the last scan
 * that had it, with its signal then: a weak one one scan misses keeps
 * its row, so the rows under it do not move each scan.  Emptied while
 * the radio is off or gone; the oldest gives way when it is full.
 */
#define F5_KEEP_MS	90000	/* three of the net VM's scans */
struct f5_kept {
	struct bus_wifi_net	net;
	uint64_t		at;	/* the last scan that had it, ms */
};
static struct f5_kept	f5_kept[BUS_WIFI_SCAN_MAX];
static size_t		f5_nkept;

static void
f5_keep(const struct net_relay *r)
{
	uint64_t	now = session_now_ms();
	size_t		i, k, old;

	if (r->wifi_link.state == 0 || r->wifi_link.state == BUS_WIFI_LINK_DOWN)
		f5_nkept = 0;
	for (i = 0; i < r->wifi_scan.n && i < BUS_WIFI_SCAN_MAX; i++) {
		for (k = 0; k < f5_nkept && f5_net_cmp(&(struct f5_net){
		    .net = f5_kept[k].net }, &(struct f5_net){
		    .net = r->wifi_scan.net[i] }) != 0; k++)
			;
		if (k == f5_nkept && f5_nkept < BUS_WIFI_SCAN_MAX)
			f5_nkept++;
		else if (k == f5_nkept) {
			for (k = old = 0; k < f5_nkept; k++)
				if (f5_kept[k].at < f5_kept[old].at)
					old = k;
			k = old;
		}
		f5_kept[k].net = r->wifi_scan.net[i];
		f5_kept[k].at = now;
	}
	for (k = 0; k < f5_nkept;)
		if (now - f5_kept[k].at > F5_KEEP_MS)
			f5_kept[k] = f5_kept[--f5_nkept];
		else
			k++;
}

/*
 * The rows: the kept scans' (f5_keep) and the list's, by name.  A scan
 * reorders its networks by signal, and a weak one comes and goes, but a
 * list by name of what was seen lately stays put: a row is the same
 * network from one look to the next.
 * The selection stays on its network as a new network joins the list: the
 * Enter, and a passphrase being typed, are for the network chosen.
 */
static void
f5_wifi_sample(void)
{
	static struct helper_wifi	 b;
	const struct net_relay		*r = trunk_relay();
	struct bus_wifi_net		 sel;
	char				 err[HELPER_ERR_MAX + 1];
	size_t				 i, k;
	bool				 listed, had = f5_sel < f5_nnet, other;

	other = had && f5_net[f5_sel].other;
	had = had && !other;
	if (had)
		sel = f5_net[f5_sel].net;
	memset(&b, 0, sizeof(b));
	b.mode = HELPER_WIFI_LIST;
	listed = privsep_wifi(&b, err, sizeof(err)) == 0;
	f5_nnet = 0;
	/* Each row whole: a slot the last look's Other row held is not one. */
	f5_keep(r);
	for (i = 0; i < f5_nkept; i++) {
		memset(&f5_net[f5_nnet], 0, sizeof(f5_net[f5_nnet]));
		f5_net[f5_nnet].net = f5_kept[i].net;
		f5_net[f5_nnet++].seen = true;
	}
	for (k = 0; listed && k < KEYS_WIFI_SLOTS; k++) {
		if (b.names[k].ssid_len == 0)
			continue;
		for (i = 0; i < f5_nnet && bus_wifi_ssid_cmp(f5_net[i].net.ssid,
		    f5_net[i].net.ssid_len, b.names[k].ssid,
		    b.names[k].ssid_len) != 0; i++)
			;
		if (i == f5_nnet) {
			memset(&f5_net[i], 0, sizeof(f5_net[i]));
			memcpy(f5_net[i].net.ssid, b.names[k].ssid,
			    KEYS_WIFI_SSID_MAX);
			f5_net[i].net.ssid_len = b.names[k].ssid_len;
			f5_nnet++;
		}
		f5_net[i].known = true;
	}
	qsort(f5_net, f5_nnet, sizeof(f5_net[0]), f5_net_cmp);
	for (i = 0; had && i < f5_nnet; i++)
		if (f5_net_cmp(&f5_net[i], &(struct f5_net){ .net = sel }) ==
		    0) {
			f5_sel = i;
			break;
		}
	/* With the radio on, one more: a network not in the scan, by name. */
	if (r->wifi_link.state != 0 &&
	    r->wifi_link.state != BUS_WIFI_LINK_DOWN) {
		memset(&f5_net[f5_nnet], 0, sizeof(f5_net[f5_nnet]));
		f5_net[f5_nnet++].other = true;
		if (other)
			f5_sel = f5_nnet - 1;	/* it stays on Other */
	}
	if (f5_sel >= f5_nnet)
		f5_sel = f5_nnet > 0 ? f5_nnet - 1 : 0;
	explicit_bzero(&b, sizeof(b));
}

/* The top's rows: the uplink, then each port NET_STATUS names. */
static void
f5_top_sample(void)
{
	uint32_t	tag;
	int		n = 0;

	f5_tag[n++] = 0;
	for (tag = 1; f5_ok && tag <= HELPER_NET_PORTS; tag++)
		if (f5.port_name[tag - 1][0] != '\0')
			f5_tag[n++] = tag;
	f5_nrow = n;
}

void
panel_net_sampled(void)
{
	struct net_rate	 rt;
	struct f5_ring	*g;
	uint32_t	 tag;
	int		 n;

	for (tag = 0; tag <= HELPER_NET_PORTS; tag++) {
		g = &f5_ring[tag];
		(void)net_relay_rate(trunk_relay(), tag, &rt);
		if (rt.ifindex != g->ifindex) {
			g->n = 0;
			g->ifindex = rt.ifindex;
		}
		if (g->ifindex == 0)
			continue;
		n = g->n;
		panel_hist_push(g->rx, &n, rt.rx_kib);
		panel_hist_push(g->tx, &g->n, rt.tx_kib);
	}
}

static int	f5_typed_line(void);

/* The top's header line: one under the line of what is typed. */
static int
f5_top_first(void)
{
	return (f5_typed_line() + 2);
}

/* Line idx of the top into raw, "" when none. */
static void
f5_top_line(char *raw, size_t len, int idx)
{
	struct net_rate	rt;
	uint32_t	tag;
	int		row;

	switch (panel_net_at(idx, f5_top_first(), panel_body, f5_nrow, &row)) {
	case PANEL_NET_HEAD:
		panel_net_head(raw, len);
		break;
	case PANEL_NET_ROW:
		tag = f5_tag[row];
		(void)net_relay_rate(trunk_relay(), tag, &rt);
		panel_net_row(raw, len, tag == 0 ? "uplink" :
		    f5.port_name[tag - 1], &rt);
		break;
	case PANEL_NET_MORE:
		(void)snprintf(raw, len, "  and %d more", row);
		break;
	default:
		break;
	}
}

static void
f5_sample(void)
{
	char		a[HELPER_NET_NAME];
	uint16_t	v, d;

	f5_ok = privsep_net_status(&f5) == 0;
	f5_top_sample();
	f5_wifi_sample();
	/* Selectable while its approval waits; alone, selected. */
	if (mon_nicm_f5_key(&f5, '\r', a, &v, &d) == 0)
		f5_on_measure = false;
	else if (f5_nnet == 0)
		f5_on_measure = true;
}

/* An SSID as F5 shows it: its printable ASCII, "?" for any other byte. */
static void
f5_ssid(char *s, size_t len, const struct bus_wifi_net *n)
{
	size_t	i;

	for (i = 0; i < n->ssid_len && i + 1 < len; i++)
		s[i] = n->ssid[i] >= 0x20 && n->ssid[i] <= 0x7e ?
		    (char)n->ssid[i] : '?';
	s[i] = '\0';
	if (n->ssid_len == 0)
		(void)strlcpy(s, "(hidden)", len);
}

/*
 * Whether f5_for is WPA3 alone: saved SAE, its password the net VM's and
 * longer than WPA2's 63; else WPA2, its PMK alone leaving the monitor.
 */
static bool
f5_sae(void)
{
	return ((f5_for.sec & (BUS_WIFI_SEC_SAE | BUS_WIFI_SEC_PSK)) ==
	    BUS_WIFI_SEC_SAE);
}

/* The typed passphrase dropped, its bytes wiped. */
static void
f5_type_end(void)
{
	explicit_bzero(f5_pass, sizeof(f5_pass));
	f5_typing = 0;
}

/* Why a saved network is not seen: the row's and Enter's one word. */
static const char *
f5_unseen(void)
{
	uint64_t	st = trunk_relay()->wifi_link.state;

	return (st == BUS_WIFI_LINK_DOWN ? "Wi-Fi off" : st == 0 ?
	    "not scanned yet" : "not in range");
}

/* A scan's signal in words: what a person reads off a bar. */
static const char *
f5_signal(int dbm)
{
	return (dbm >= -60 ? "strong" : dbm >= -70 ? "good" : dbm >= -80 ?
	    "weak" : "poor");
}

/* The line under the list: what is typed, or the last save's answer. */
static int
f5_typed_line(void)
{
	return (F5_WIFI_FIRST + (f5_nnet > 0 ? (int)f5_nnet : 0) + 1);
}

/*
 * The Wi-Fi's line: its link, and why when it is off; then the list's
 * head, each network a row, and what is typed alone under them.
 */
static void
f5_wifi_line(char *raw, size_t len, int idx)
{
	static const char *const	 sec[] = { "other", "open", "WPA2",
					    "WPA3", "WPA2/3" };
	const struct net_relay		*r = trunk_relay();
	const struct f5_net		*n;
	char				 s[BUS_WIFI_SSID_MAX + 1];
	char				 mask[KEYS_WIFI_PASS_MAX + 1];
	size_t				 i = (size_t)(idx - F5_WIFI_FIRST);
	int				 k;

	if (idx == F5_WIFI) {
		f5_ssid(s, sizeof(s), &r->wifi_link.net);
		/* What F5 asked, till the net VM says it did. */
		if (r->wifi_link.state != 0 && trunk_wifi_asked_off() !=
		    (r->wifi_link.state == BUS_WIFI_LINK_DOWN)) {
			(void)snprintf(raw, len, "  Wi-Fi      turning %s",
			    trunk_wifi_asked_off() ? "off" : "on");
			return;
		}
		switch (r->wifi_link.state) {
		case 0:
			if (f5.trunk == HELPER_NET_TRUNK_READY)
				(void)snprintf(raw, len, "  Wi-Fi      none: "
				    "the net VM has no Wi-Fi card");
			else
				(void)snprintf(raw, len, "  Wi-Fi      not up "
				    "yet");
			break;
		case BUS_WIFI_LINK_OFF:
			(void)snprintf(raw, len, "  Wi-Fi      on, not joined");
			break;
		case BUS_WIFI_LINK_JOINING:
			(void)snprintf(raw, len, "  Wi-Fi      joining %s", s);
			break;
		case BUS_WIFI_LINK_DOWN:
			(void)snprintf(raw, len, "  Wi-Fi      off: W turns "
			    "it on");
			break;
		case BUS_WIFI_LINK_UP:
			(void)snprintf(raw, len, "  Wi-Fi      up: %s%s", s,
			    r->uplink.state == BUS_NET_UPLINK_LEASE &&
			    r->uplink.kind == BUS_NET_UPLINK_WIRED ? ", standing "
			    "by while wired is up" : "");
			break;
		default:
			(void)snprintf(raw, len, "  Wi-Fi      could not join "
			    "%s: check its passphrase", s);
			break;
		}
		return;
	}
	if (idx == F5_WIFI_FIRST - 1) {
		/* The scan's own count: the Other row and the saved are not. */
		if (r->wifi_link.state != 0 &&
		    r->wifi_link.state != BUS_WIFI_LINK_DOWN &&
		    r->wifi_scan.n == 0)
			(void)snprintf(raw, len, "  Networks   none in range");
		else if (f5_nnet > 0)
			(void)snprintf(raw, len, "  Networks");
		else if (r->wifi_link.state == BUS_WIFI_LINK_DOWN)
			(void)snprintf(raw, len, "  Networks   none: Wi-Fi is "
			    "off");
		return;
	}
	/* What is typed, or the last save's answer: alone, a line apart. */
	if (idx == f5_typed_line()) {
		if (f5_typing == F5_NAME) {
			f5_ssid(s, sizeof(s), &f5_for);
			(void)snprintf(raw, len, "  Name of the hidden network: "
			    "%s_", f5_for.ssid_len > 0 ? s : "");
		} else if (f5_typing) {
			memset(mask, '*', strlen(f5_pass));
			mask[strlen(f5_pass)] = '\0';
			f5_ssid(s, sizeof(s), &f5_for);
			(void)snprintf(raw, len, "  Passphrase for %s: %s_", s,
			    mask);
			explicit_bzero(mask, sizeof(mask));
		} else if (f5_msg[0] != '\0')
			(void)snprintf(raw, len, "  %s", f5_msg);
		return;
	}
	if (idx < F5_WIFI_FIRST || i >= f5_nnet)
		return;
	n = &f5_net[i];
	if (n->other) {
		(void)snprintf(raw, len, "%s Other network: type its name "
		    "(WPA2)", i == f5_sel && !f5_on_measure ? ">" : " ");
		return;
	}
	f5_ssid(s, sizeof(s), &n->net);
	k = n->net.sec & BUS_WIFI_SEC_SAE ?
	    (n->net.sec & BUS_WIFI_SEC_PSK ? 4 : 3) :
	    n->net.sec & BUS_WIFI_SEC_PSK ? 2 :
	    n->net.sec & BUS_WIFI_SEC_OPEN ? 1 : 0;
	if (n->seen)
		(void)snprintf(raw, len, "%s %-32s  %-6s %-7s %s",
		    i == f5_sel && !f5_on_measure ? ">" : " ", s,
		    n->known ? "saved" : "",
		    sec[k], f5_signal(n->net.signal));
	else
		(void)snprintf(raw, len, "%s %-32s  %-6s %-7s %s",
		    i == f5_sel && !f5_on_measure ? ">" : " ", s, "saved", "",
		    f5_unseen());
}

/*
 * Printable keys (ASCII keysyms) and Backspace edit buf, n bytes of at
 * most max, the rest zeros: its new n.
 */
static size_t
f5_edit(uint8_t *buf, size_t n, size_t max, xkb_keysym_t sym)
{
	if (sym == XKB_KEY_BackSpace && n > 0)
		buf[--n] = 0;
	else if (sym >= 0x20 && sym <= 0x7e && n < max)
		buf[n++] = (uint8_t)sym;
	return (n);
}

/*
 * m measures the card not measured (NIC_MEASURE, START); Enter on the
 * MEASURE row approves the one that passed, as F5 shows it (APPROVE);
 * Up from the first network, or Down from the row, moves on or off it.
 * f5_key's real keyboard alone.  1 the key was the measurement's, else 0.
 */
static int
f5_measure_key(xkb_keysym_t sym)
{
	char		addr[HELPER_NET_NAME];
	uint16_t	vendor, device;
	uint32_t	act;
	int		rc;

	if (mon_nicm_f5_key(&f5, '\r', addr, &vendor, &device) != 0 &&
	    ((sym == XKB_KEY_Up && !f5_on_measure && f5_sel == 0) ||
	    (sym == XKB_KEY_Down && f5_on_measure && f5_nnet > 0))) {
		f5_on_measure = sym == XKB_KEY_Up;
		panel_draw();
		return (1);
	}
	/* On the row, the networks' keys are not its. */
	if (f5_on_measure && (sym == XKB_KEY_Up || sym == XKB_KEY_Delete ||
	    sym == XKB_KEY_KP_Delete || sym == XKB_KEY_BackSpace))
		return (1);
	act = mon_nicm_f5_key(&f5, sym == XKB_KEY_m || sym == XKB_KEY_M ?
	    'm' : (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
	    f5_on_measure ? '\r' : 0, addr, &vendor, &device);
	if (act == 0)
		return (0);
	rc = privsep_nic_measure(act, addr, vendor, device);
	if (rc != HELPER_NICM_OK)
		(void)snprintf(f5_msg, sizeof(f5_msg), "MEASURE %s: %s", addr,
		    mon_nicm_answer(rc < 0 ? HELPER_NICM_MAX + 1 :
		    (uint32_t)rc));
	warnx("panel 5: %s %s: %s", act == HELPER_NICM_START ? "measure" :
	    "approve", addr, mon_nicm_answer(rc < 0 ? HELPER_NICM_MAX + 1 :
	    (uint32_t)rc));
	f5_sample();
	panel_draw();
	return (1);
}

/*
 * A key on F5's networks: a real keyboard's alone.  Typing, printable
 * keys and Backspace edit the hidden network's name, Enter ending it, or
 * the passphrase, Enter saving it with the
 * network it was typed for (WIFI, ADD), never the row a later scan put
 * there, and wiping it; else Up and Down pick, Enter on a network starts
 * the passphrase -- on a hidden one its name first; on a saved one, typed
 * again, the monitor sends it past its cap (mon_wifi_given) -- Delete
 * forgets a saved one, W turns the radio off or on.  Esc while typing
 * is panel_key's.
 */
static void
f5_key(xkb_keysym_t sym, enum key_trust key)
{
	static struct helper_wifi	 b;
	struct keys_settings		 s;
	const struct f5_net		*n = &f5_net[f5_sel];
	char				 err[HELPER_ERR_MAX + 1];

	if (!panel_may_act(key, KEY_REAL, panel_real, panel_drawn)) {
		warnx("panel 5: a client's keyboard cannot use F5");
		return;
	}
	if (f5_typing) {
		if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
		    f5_typing == F5_NAME) {
			if (f5_for.ssid_len > 0)
				f5_typing = F5_PASS;
		} else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			memset(&b, 0, sizeof(b));
			b.mode = HELPER_WIFI_ADD;
			memcpy(b.net.ssid, f5_for.ssid, KEYS_WIFI_SSID_MAX);
			b.net.ssid_len = f5_for.ssid_len;
			b.net.flags = (f5_sae() ? KEYS_WIFI_SAE : 0) |
			    (f5_hidden ? KEYS_WIFI_HIDDEN : 0);
			(void)strlcpy(b.net.pass, f5_pass, sizeof(b.net.pass));
			f5_type_end();
			if (privsep_wifi(&b, err, sizeof(err)) != 0)
				(void)snprintf(f5_msg, sizeof(f5_msg),
				    "Not saved: %.80s", err);
			else {
				(void)snprintf(f5_msg, sizeof(f5_msg),
				    "Saved");
				trunk_wifi_again();
			}
			explicit_bzero(&b, sizeof(b));
			warnx("panel 5: a network %s", f5_msg[0] == 'S' ?
			    "saved" : "not saved");
		} else if (f5_typing == F5_NAME)
			f5_for.ssid_len = (uint8_t)f5_edit(f5_for.ssid,
			    f5_for.ssid_len, KEYS_WIFI_SSID_MAX, sym);
		else
			(void)f5_edit((uint8_t *)f5_pass, strlen(f5_pass),
			    f5_sae() ? KEYS_WIFI_PASS_MAX : KEYS_WIFI_PSK_MAX, sym);
		f5_sample();
		panel_draw();
		return;
	}
	f5_msg[0] = '\0';
	if (f5_measure_key(sym))
		return;
	switch (sym) {
	case XKB_KEY_Up:
		if (f5_sel > 0)
			f5_sel--;
		break;
	case XKB_KEY_Down:
		if (f5_sel + 1 < f5_nnet)
			f5_sel++;
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (f5_sel >= f5_nnet)
			break;
		if (n->other) {
			memset(&f5_for, 0, sizeof(f5_for));
			f5_for.sec = BUS_WIFI_SEC_PSK;
			f5_hidden = true;
			f5_typing = F5_NAME;
		} else if (!n->seen)
			(void)snprintf(f5_msg, sizeof(f5_msg), "Saved, %s: "
			    "Delete forgets it", f5_unseen());
		else if (!(n->net.sec & (BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE)))
			(void)snprintf(f5_msg, sizeof(f5_msg), "Only a WPA2 or "
			    "WPA3 network can be saved");
		else {
			f5_for = n->net;
			f5_hidden = n->net.ssid_len == 0;
			f5_typing = f5_hidden ? F5_NAME : F5_PASS;
		}
		break;
	case XKB_KEY_w:
	case XKB_KEY_W:
		if (trunk_relay()->wifi_link.state == 0) {
			(void)snprintf(f5_msg, sizeof(f5_msg), "No Wi-Fi card "
			    "in the net VM");
			break;
		}
		warnx("panel 5: Wi-Fi turning %s", trunk_wifi_toggle() ?
		    "off" : "on");
		break;
	case XKB_KEY_u:
	case XKB_KEY_U:
		if (trunk_relay()->wifi_link.state == 0) {
			(void)snprintf(f5_msg, sizeof(f5_msg), "No Wi-Fi card "
			    "in the net VM: wired is the one uplink");
			break;
		}
		/* The next mode, saved in the world's settings and sent. */
		settings_now(&s);
		s.uplink = (uint8_t)(s.uplink % KEYS_SET_UPLINK_MAX + 1);
		if (settings_set(&s, err, sizeof(err)) != 0)
			(void)snprintf(f5_msg, sizeof(f5_msg), "Not saved: "
			    "%.80s", err);
		else
			warnx("panel 5: uplink %s",
			    bus_net_mode_name(s.uplink - 1));
		break;
	case XKB_KEY_Delete:
	case XKB_KEY_KP_Delete:
	case XKB_KEY_BackSpace:		/* a Mac keyboard's delete */
		if (f5_sel >= f5_nnet || !n->known)
			break;
		memset(&b, 0, sizeof(b));
		b.mode = HELPER_WIFI_FORGET;
		memcpy(b.net.ssid, n->net.ssid, KEYS_WIFI_SSID_MAX);
		b.net.ssid_len = n->net.ssid_len;
		if (privsep_wifi(&b, err, sizeof(err)) == 0) {
			(void)snprintf(f5_msg, sizeof(f5_msg), "Forgotten");
			trunk_wifi_again();
		} else
			(void)snprintf(f5_msg, sizeof(f5_msg), "Not forgotten");
		explicit_bzero(&b, sizeof(b));
		warnx("panel 5: a network %s", f5_msg[0] == 'F' ?
		    "forgotten" : "not forgotten");
		break;
	default:
		return;
	}
	f5_sample();
	panel_draw();
}

/* An IPv4 address, network byte order, into a (INET_ADDRSTRLEN). */
static const char *
f5_ip(char *a, size_t len, uint32_t ip)
{
	struct in_addr	in;

	in.s_addr = ip;
	if (inet_ntop(AF_INET, &in, a, (socklen_t)len) == NULL)
		(void)snprintf(a, len, "?");
	return (a);
}

/* F5's Internet line: up and how, or why not. */
static void
f5_internet(char *raw, size_t len)
{
	const struct net_relay	*r = trunk_relay();
	char			 a[INET_ADDRSTRLEN];
	char			 s[BUS_WIFI_SSID_MAX + 1];

	if (r->uplink.state == BUS_NET_UPLINK_LEASE) {
		f5_ssid(s, sizeof(s), &r->wifi_link.net);
		(void)snprintf(raw, len, "  Internet   up: %s%s, %s",
		    r->uplink.kind == BUS_NET_UPLINK_WIFI ? "Wi-Fi " : "wired",
		    r->uplink.kind == BUS_NET_UPLINK_WIFI ? s : "",
		    f5_ip(a, sizeof(a), r->uplink.addr));
		return;
	}
	/* A dom0 with a network of its own: a dev run's, a byol's. */
	switch (f5.dom0) {
	case HELPER_NET_DOM0_HOST:
		(void)snprintf(raw, len, "  Internet   the host's: %s",
		    privsep_run());
		return;
	case HELPER_NET_DOM0_BOUND:
		(void)snprintf(raw, len, "  Internet   up: the dom0's own, %s",
		    f5.dom0_if);
		return;
	case HELPER_NET_DOM0_WAIT:
		(void)snprintf(raw, len, "  Internet   %s", f5.dom0_if[0] ==
		    '\0' ? "off: no network card" : "asking for an address");
		return;
	default:
		break;
	}
	if (f5.uplink == HELPER_NET_UPLINK_NONE) {
		(void)snprintf(raw, len, "  Internet   off: no network in "
		    "world");
		return;
	}
	if (f5.uplink != HELPER_NET_UPLINK_HELD) {
		static const char *const	why[HELPER_NET_UPLINK_MAX + 1] = {
			[HELPER_NET_UPLINK_GROUP] = "shares IOMMU group",
			[HELPER_NET_UPLINK_UNLISTED] = "not listed",
			[HELPER_NET_UPLINK_REFUSED] = "unsafe",
			[HELPER_NET_UPLINK_IMPOSSIBLE] = "kernel cannot pass it",
			[HELPER_NET_UPLINK_UNMEASURED] = "not measured",
			[HELPER_NET_UPLINK_GATE] = "failed DMA checks",
			[HELPER_NET_UPLINK_ROM] = "ROM not approved: F9",
			[HELPER_NET_UPLINK_NOT] = "held, not given",
		};

		if (f5.uplink_name[0] == '\0' || why[f5.uplink] == NULL)
			(void)snprintf(raw, len, "  Internet   off: no network "
			    "card");
		else
			(void)snprintf(raw, len, "  Internet   off: %s %04x:%04x "
			    "%s", f5.uplink_name, f5.uplink_vendor,
			    f5.uplink_device, why[f5.uplink]);
		return;
	}
	switch (f5.trunk) {
	case HELPER_NET_TRUNK_READY:
		(void)snprintf(raw, len, "  Internet   no address yet: %s",
		    r->wifi_link.state == BUS_WIFI_LINK_OFF ?
		    "join a network below" : r->wifi_link.state ==
		    BUS_WIFI_LINK_DOWN ? "none on wired, Wi-Fi off" :
		    "asking for one");
		break;
	case HELPER_NET_TRUNK_START:
		(void)snprintf(raw, len, "  Internet   starting");
		break;
	case HELPER_NET_TRUNK_WAIT:
		(void)snprintf(raw, len, "  Internet   down: the net VM "
		    "stopped %u times; it starts again soon", f5.fails);
		break;
	case HELPER_NET_TRUNK_IDLE:
		(void)snprintf(raw, len, "  Internet   off: no session uses "
		    "it");
		break;
	case HELPER_NET_TRUNK_NO_VMM:
		(void)snprintf(raw, len, "  Internet   off for this boot: no "
		    "swm-vmm the net VM may run: update by stick");
		break;
	case HELPER_NET_TRUNK_DNS:
	case HELPER_NET_TRUNK_NTP:
		(void)snprintf(raw, len, "  Internet   off for this boot: %s is "
		    "not one address the net VM may use: fix the config",
		    f5.trunk == HELPER_NET_TRUNK_DNS ? "net_dns" : "net_ntp");
		break;
	case HELPER_NET_TRUNK_OFF:
		(void)snprintf(raw, len, "  Internet   off: the window manager "
		    "is ending");
		break;
	default:
		(void)snprintf(raw, len, "  Internet   stopping");
		break;
	}
}

/*
 * F5's Uplink line: the mode, the world's settings', U's; with no Wi-Fi
 * link, the net VM's NIC and its kind, or none.  Wired by its class
 * (0x0200), as the uplink's rank; any other class "other": 0x0280 is
 * Wi-Fi only with a wireless driver, and the dom0 binds none.
 */
static void
f5_uplink(char *raw, size_t len)
{
	static const char *const	why[] = {
		"Wi-Fi when the cable is out",
		"wired when Wi-Fi is not joined",
		"Wi-Fi not used",
		"wired not used",
		"wired carries, Wi-Fi leased and ready to take over",
	};
	struct keys_settings		s;

	if (trunk_relay()->wifi_link.state == 0) {
		if (f5.uplink != HELPER_NET_UPLINK_HELD)
			(void)snprintf(raw, len, "  Uplink     none");
		else
			(void)snprintf(raw, len, "  Uplink     %s %s",
			    f5.uplink_name, (f5.uplink_cls >> 8) ==
			    GPU_NET_WIRED ? "wired" : "other");
		return;
	}
	settings_now(&s);
	(void)snprintf(raw, len, "  Uplink     %s: %s",
	    bus_net_mode_name(s.uplink - 1), why[s.uplink - 1]);
}

/*
 * F5's Standby line: multihome's other lease, the link that carries the
 * moment this one's cable is out; none outside the mode both.
 */
static void
f5_standby(char *raw, size_t len)
{
	const struct bus_net_uplink	*u = &trunk_relay()->uplink;
	struct keys_settings		 s;
	char				 a[INET_ADDRSTRLEN];
	char				 b[INET_ADDRSTRLEN];

	settings_now(&s);
	if (s.uplink - 1 != BUS_NET_MODE_BOTH)
		(void)snprintf(raw, len, "  Standby    none");
	else if (u->state != BUS_NET_UPLINK_LEASE || u->sb_kind == 0)
		(void)snprintf(raw, len, "  Standby    none yet: the other "
		    "link holds no lease");
	else
		(void)snprintf(raw, len, "  Standby    %s %s/%d, %s%s",
		    u->sb_kind == BUS_NET_UPLINK_WIFI ? "Wi-Fi" : "wired",
		    f5_ip(a, sizeof(a), u->sb_addr),
		    __builtin_popcount(ntohl(u->sb_mask)), u->sb_router != 0 ?
		    "default via " : "no router", u->sb_router != 0 ?
		    f5_ip(b, sizeof(b), u->sb_router) : "");
}

/*
 * Line idx of F5 into raw: the Internet, its address, route and name
 * servers -- the net VM's lease, else the dom0's own -- the Wi-Fi, the
 * sessions; a line apart, the networks, and what is typed under them;
 * a line apart again, the network top, in the rows left.
 */
static void
f5_line(char *raw, size_t len, int idx)
{
	const struct bus_net_uplink	*u = &trunk_relay()->uplink;
	const uint32_t			*dns;
	char				 a[INET_ADDRSTRLEN], b[INET_ADDRSTRLEN];
	char				 c[INET_ADDRSTRLEN];
	uint32_t			 addr, mask, router, ndns;
	uint64_t			 state;
	uint16_t			 v, d;
	char				 m[HELPER_NET_NAME];
	bool				 lease;

	if (idx == 0) {
		state = trunk_relay()->wifi_link.state;
		/* One Enter, the selected row's. */
		if (f5_on_measure && !f5_typing) {
			(void)snprintf(raw, len, "Up Down pick    Enter approve"
			    "    Esc closes");
			return;
		}
		(void)snprintf(raw, len, "%s%s%s%s%s", f5_typing ? "" :
		    mon_nicm_f5_key(&f5, 'm', m, &v, &d) != 0 ?
		    "m measure    " : "", f5_typing ? "Enter saves    "
		    "Esc drops" : "Up Down pick    Enter join    Delete "
		    "forgets    ", f5_typing || state == 0 ? "" :
		    trunk_wifi_asked_off() ? "W Wi-Fi on    " :
		    "W Wi-Fi off    ", f5_typing || state == 0 ? "" :
		    "U uplink    ", f5_typing ? "" : "Esc closes");
		return;
	}
	if (!f5_ok) {
		if (idx == 1)
			(void)snprintf(raw, len, "  Internet   unknown: no "
			    "monitor to ask");
		return;
	}
	if (u->state == BUS_NET_UPLINK_LEASE) {
		lease = true;
		addr = u->addr;
		mask = u->mask;
		router = u->router;
		ndns = u->ndns;
		dns = u->dns;
	} else {
		lease = f5.dom0 == HELPER_NET_DOM0_BOUND;
		addr = f5.addr;
		mask = f5.mask;
		router = f5.router;
		ndns = f5.ndns;
		dns = f5.dns;
	}
	/* The top, under the Wi-Fi's lines. */
	if (idx >= f5_top_first()) {
		f5_top_line(raw, len, idx);
		return;
	}
	switch (idx) {
	case 1:
		f5_internet(raw, len);
		break;
	case 2:
		if (!lease)
			(void)snprintf(raw, len, "  Address    none");
		else
			(void)snprintf(raw, len, "  Address    %s/%d",
			    f5_ip(a, sizeof(a), addr),
			    __builtin_popcount(ntohl(mask)));
		break;
	case 3:
		if (!lease)
			(void)snprintf(raw, len, "  Route      none");
		else
			(void)snprintf(raw, len, "  Route      %s%s",
			    router != 0 ? "default via " : "none: the lease "
			    "names no router", router != 0 ?
			    f5_ip(a, sizeof(a), router) : "");
		break;
	case 4:
		if (!lease)
			(void)snprintf(raw, len, "  DNS        none");
		/* The net VM's: the one its clients go to, not the list. */
		else if (u->state == BUS_NET_UPLINK_LEASE)
			(void)snprintf(raw, len, "  DNS        %s", u->serve != 0 ?
			    f5_ip(a, sizeof(a), u->serve) : "none: lease DNS "
			    "refused");
		else if (ndns == 0)
			(void)snprintf(raw, len, "  DNS        none: lease names "
			    "none");
		else
			(void)snprintf(raw, len, "  DNS        %s%s%s%s%s",
			    f5_ip(a, sizeof(a), dns[0]),
			    ndns > 1 ? " " : "",
			    ndns > 1 ? f5_ip(b, sizeof(b), dns[1]) : "",
			    ndns > 2 ? " " : "",
			    ndns > 2 ? f5_ip(c, sizeof(c), dns[2]) : "");
		break;
	case F5_UPLINK:
		f5_uplink(raw, len);
		break;
	case F5_STANDBY:
		f5_standby(raw, len);
		break;
	case F5_STANDBY + 1:
		(void)snprintf(raw, len, "  Sessions   %u online, %u without "
		    "a network", f5.on_switch + f5.on_tap, f5.without);
		break;
	case F5_MEASURE:
		mon_nicm_f5_line(&f5, raw, len);
		if (f5_on_measure && raw[0] != '\0')
			raw[0] = '>';
		break;
	default:
		if (idx >= F5_WIFI)
			f5_wifi_line(raw, len, idx);
		break;
	}
}

/*
 * F9 iommu: what the machine has to keep a device from
 * the memory it was not given, and how it is set.  The cpu's
 * virtualization; the IOMMU's kind and each unit, a VT-d unit's
 * interrupt remapping, queued invalidation, pass-through, scalable mode
 * and posted interrupts from its cap and ecap (the VT-d spec's bits), an
 * AMD-Vi unit's features as hex; the groups' domain types counted, DMA-FQ
 * said lazy; the Intel ME or the AMD PSP, from the monitor's FW_STATUS:
 * each reads every page and no IOMMU stops it, so F9 says so whenever
 * one answered; then each PCI device by its group, its address, its
 * slot's name, its class and its driver.  A group of more than one
 * function, its bridges not counted, is marked shared, with its group in
 * hex to tell two such groups apart: none of them is kept from the
 * others' memory.  A group a guest's VMM has (vfio) is marked with the
 * VM's session, from GPU_STATUS.  Sampled on open from sysfs, plain
 * attributes, no
 * device lock (a group's type takes the group's mutex, held while a
 * device joins or leaves it, not through a probe); Up and Down scroll the devices a row, Page Up and Page
 * Down a page, a real keyboard's alone on an F9 one opened, as F1.
 */
#define F9_UNITS	3
#define F9_DEVS		96
/*
 * The fixed lines: the CPU, the IOMMU and its units, the groups, as many
 * as this host has; a line under them the approval, alone (f9_appr_l),
 * always said; then the scrolled lines, from f9_dev0: the GPU part, the
 * ME's note, the devices' table, a line apart each.
 */

struct f9_unit {
	char		name[16];
	char		ver[8];
	char		used[12], supp[12];
	uint64_t	cap, ecap;	/* VT-d's; AMD-Vi's features in ecap */
};

struct f9_dev {
	char		addr[16];
	char		slot[16];
	char		drv[24];
	unsigned int	cls;
	int		group;		/* -1: none */
	bool		shared;
	char		vm[HELPER_GPU_USER];	/* its group's VM, or "" */
};

static char		f9_cpu[16];
static char		f9_kind[8];	/* "VT-d", "AMD-Vi", "" */
static struct f9_unit	f9u[F9_UNITS];
static int		f9u_n, f9u_more;
static int		f9_ngroups;
static int		f9_appr_l, f9_dev0;	/* f9_sample's */
static int		f9_types[5];	/* DMA, DMA-FQ, identity, blocked, ? */
static struct f9_dev	f9d[F9_DEVS];
static int		f9d_n, f9d_more, f9_top;
/*
 * The GPU part, the first lines F9 scrolls: the monitor's box (GPU_STATUS,
 * the gate's results), each GPU and what a VM gets on it, in words from
 * gpu.c's table, "and N more" past them; then this boot's GPU hangs
 * (gpu_hang_line): the shared paths' state, the counts and the last
 * hangs.  At most F9_GPU_LINES.
 */
#define F9_GPU_LINES	48
#define F9_GPU_COLS	200
static char		f9g[F9_GPU_LINES][F9_GPU_COLS];
static int		f9g_n;
static int		f9_note_n;	/* the ME's note's lines, as last drawn */
static int		f9_gpu_n(void);

/* The devices' rows: the body's from f9_dev0 down, 0 when it ends above. */
static int
f9_rows(void)
{
	return (panel_body >= f9_dev0 ? panel_body - f9_dev0 + 1 : 0);
}

/*
 * The lines F9 scrolls: the GPU part, the ME's note and a line, the
 * devices' header, each device, "and N more".
 */
static int
f9_len(void)
{
	return (f9_gpu_n() + f9_note_n + 1 + 1 + f9d_n + (f9d_more > 0));
}

/* A path set in words: "native context, gfx VM (Venus)", "no path". */
static void
f9_paths(char *buf, size_t len, uint8_t paths)
{
	static const uint8_t	bit[] = { GPU_NCTX, GPU_GFXVM, GPU_VFIO };
	size_t			i;

	buf[0] = '\0';
	for (i = 0; i < sizeof(bit) / sizeof(bit[0]); i++)
		if (paths & bit[i])
			(void)snprintf(buf + strlen(buf), len - strlen(buf),
			    "%s%s", buf[0] != '\0' ? ", " : "",
			    gpu_path_words((size_t)gpu_path_slot(bit[i])));
	if (buf[0] == '\0')
		(void)strlcpy(buf, "no path", len);
}

static void	f9_gpu_add(const char *, ...)
		    __attribute__((__format__(__printf__, 1, 2)));
static void	f9_cat(char *, size_t, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

/* The next GPU part line, printf-style; none past F9_GPU_LINES - 1. */
static void
f9_gpu_add(const char *fmt, ...)
{
	va_list	ap;

	if (f9g_n >= F9_GPU_LINES - 1)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(f9g[f9g_n++], F9_GPU_COLS, fmt, ap);
	va_end(ap);
}

/* buf, len bytes, a string: fmt appended, cut at its end. */
static void
f9_cat(char *buf, size_t len, const char *fmt, ...)
{
	va_list	ap;
	size_t	n = strlen(buf);

	va_start(ap, fmt);
	(void)vsnprintf(buf + n, len - n, fmt, ap);
	va_end(ap);
}

static int
f9_namecmp(const struct dirent **a, const struct dirent **b)
{
	return (strcmp((*a)->d_name, (*b)->d_name));
}

/*
 * The display GPU's preempt timeouts, each engine's, by name,
 * one line: how long a job has to give way to another before the kernel
 * resets the engine.  The display GPU is addr's DRM card; none on a
 * driver without them.
 */
static void
f9_gpu_preempt(const char *addr)
{
	struct dirent	**e = NULL, *de;
	DIR		 *d;
	char		  path[PATH_MAX], card[64], v[16];
	char		  line[F9_GPU_COLS];
	int		  i, n;

	card[0] = line[0] = '\0';
	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/drm", addr);
	if ((d = opendir(path)) == NULL)
		return;
	while (card[0] == '\0' && (de = readdir(d)) != NULL)
		if (strncmp(de->d_name, "card", 4) == 0)
			(void)strlcpy(card, de->d_name, sizeof(card));
	(void)closedir(d);
	(void)snprintf(path, sizeof(path), "/sys/class/drm/%s/engine", card);
	if (card[0] == '\0' ||
	    (n = scandir(path, &e, NULL, f9_namecmp)) < 0)
		return;
	for (i = 0; i < n; i++) {
		if (e[i]->d_name[0] != '.') {
			(void)snprintf(path, sizeof(path), "/sys/class/drm/%s/"
			    "engine/%s/preempt_timeout_ms", card,
			    e[i]->d_name);
			f7_read(path, v, sizeof(v));
			if (v[0] != '\0')
				f9_cat(line, sizeof(line), "%s%.12s %sms",
				    line[0] != '\0' ? ", " : "", e[i]->d_name, v);
		}
		free(e[i]);
	}
	free(e);
	if (line[0] != '\0')
		f9_gpu_add("  %-8s %s", "preempt", line);
}

/* One GPU's two lines: what it is, and what a VM gets on it and why. */
static void
f9_gpu_one(const struct helper_gpu *h)
{
	const struct gpu_row	*r = NULL;
	char			 w[96], why[F9_GPU_COLS], hw[160];
	size_t			 p, k;

	for (p = HELPER_GPU_PATHS; r == NULL && p-- > 0;)
		if (h->row[p] != GPU_ROW_NONE)
			r = &gpu_rows[h->row[p]];
	f9_gpu_add("  %-8s %s %04x:%04x %s, %s, %s, %s%s%s",
	    h->cls == GPU_CLASS_ACCEL ? "accel" : h->cls == GPU_CLASS_NETWORK ?
	    "nic" : "gpu", h->addr, h->vendor, h->device,
	    h->where == GPU_DISPLAY ? "display" :
	    h->held ? "held" : "released", h->drv[0] != '\0' ? h->drv :
	    "no driver", h->ats & HELPER_ATS_UNREAD ? "ATS not read" :
	    h->ats & HELPER_ATS_ON ? "ATS on" : h->ats & HELPER_ATS_CAP ?
	    "ATS off" : "no ATS",
	    r != NULL ? "row '" : "not in the table",
	    r != NULL ? r->gpu : "", r != NULL ? "'" : "");
	if (r == NULL && !h->held)
		return;
	f9_paths(w, sizeof(w), h->paths);
	why[0] = '\0';
	for (p = 0; p < HELPER_GPU_PATHS; p++)
		if (h->row[p] != GPU_ROW_NONE &&
		    gpu_rows[h->row[p]].state != GPU_ALLOWED)
			f9_cat(why, sizeof(why), "; %s %s (%s)",
			    gpu_path_words(p),
			    gpu_state_words(gpu_rows[h->row[p]].state),
			    gpu_rows[h->row[p]].why);
	if (h->held && h->first == GPU_GATE_NOT_RUN)
		f9_cat(why, sizeof(why), "; gate not run");
	else if (h->held && h->fails == 0 && h->unproven == 0)
		f9_cat(why, sizeof(why), "; gate passed");
	for (k = 0; h->held && k < gpu_nchecks; k++)
		if (h->fails & (1U << gpu_checks[k].code))
			f9_cat(why, sizeof(why), "; %u: %s",
			    gpu_checks[k].code, gpu_checks[k].words);
		else if ((h->unproven & (1U << gpu_checks[k].code)) &&
		    gpu_checks[k].unproven != NULL)
			f9_cat(why, sizeof(why), "; %s",
			    gpu_checks[k].unproven);
	/* The hand-off's words (doc/design-gpu-handoff.md, "What F4, F9
	 * and the log show"). */
	gpu_hand_status_line(h, hw, sizeof(hw));
	if (hw[0] != '\0')
		f9_cat(why, sizeof(why), "; %s", hw);
	f9_gpu_add("  %-8s %s%s", "", w, why);
}

/*
 * The GPU part: GPU_STATUS from the monitor, in words, its first line
 * its header.  Its length printed when it changes, for the tests.
 */
/*
 * F9's approval (doc/design-gpu-approval.md): the GPU Enter asked about,
 * "" none; the last answer's words, until F9 closes.
 */
static struct helper_gpu_status	 f9_gs;
static char			 f9_ask[HELPER_GPU_ADDR];
static char			 f9_answer[96];
static const char		*f9_answer_tag = "APPROVE";
/*
 * F9's ROM records (GPU_ROMS), read with the GPU part; the record Delete
 * asked to evict, its address "" for none, and its index for Tab.
 */
static struct helper_gpu_roms	 f9_roms;
static bool			 f9_roms_ok;
static struct helper_gpu_rom	 f9_ev;
static uint32_t			 f9_ev_i;

/* The GPU in this boot's status that rom names, or NULL. */
static const struct helper_gpu *
f9_rom_gpu(const struct helper_gpu_rom *rom)
{
	uint32_t	i;

	for (i = 0; i < f9_gs.n && i < HELPER_GPUS; i++)
		if (strcmp(f9_gs.g[i].addr, rom->addr) == 0 &&
		    f9_gs.g[i].vendor == rom->vendor &&
		    f9_gs.g[i].device == rom->device)
			return (&f9_gs.g[i]);
	return (NULL);
}

/*
 * The ROM part, under the hangs: each record of the world's, its GPU,
 * where its ROM came from, how much is watched, the digest's start,
 * the approval's day, and the GPU's state in this boot or "not in this
 * box".
 */
static void
f9_rom_part(void)
{
	const struct helper_gpu_rom	*r;
	const struct helper_gpu		*h;
	char				 hw[160], line[F9_GPU_COLS];
	uint32_t			 i;

	f9_roms_ok = privsep_gpu_roms(&f9_roms) == 0;
	if (!f9_roms_ok)
		f9_gpu_add("  %-8s not read (no monitor, or a bad reply)",
		    "roms");
	else if (f9_roms.status == HELPER_ROMS_NO_WORLD)
		f9_gpu_add("  %-8s none: no world's swmdata", "roms");
	else if (f9_roms.status == HELPER_ROMS_UNREAD)
		f9_gpu_add("  %-8s not read: /swmdata/gpu did not read",
		    "roms");
	else if (f9_roms.n == 0)
		f9_gpu_add("  %-8s none recorded", "roms");
	else
		f9_gpu_add("  %-8s %u recorded%s", "roms",
		    f9_roms.n + f9_roms.more, "     Delete evicts one");
	for (i = 0; f9_roms_ok && i < f9_roms.n; i++) {
		if (f9g_n >= F9_GPU_LINES - 2) {
			f9_gpu_add("  %-8s and %u more", "",
			    f9_roms.n - i + f9_roms.more);
			return;
		}
		r = &f9_roms.r[i];
		if ((h = f9_rom_gpu(r)) != NULL)
			gpu_hand_status_line(h, hw, sizeof(hw));
		else
			(void)strlcpy(hw, "not in box", sizeof(hw));
		gpu_rom_line(r, hw[0] != '\0' ? hw : "here", line,
		    sizeof(line));
		f9_gpu_add("  %-8s %s", "", line);
	}
	if (f9_roms_ok && f9_roms.more > 0)
		f9_gpu_add("  %-8s and %u more", "", f9_roms.more);
}

static void
f9_gpu_sample(void)
{
	struct helper_gpu_status	*sp = &f9_gs;
	static int			 said = -1;
	char				 w[96], hw[F9_GPU_COLS - 12];
	uint32_t			 i, gave = 0;
	int				 ok, nh, k;

	f9g_n = 0;
	ok = privsep_gpu_status(sp) == 0;
	for (i = 0; ok && i < sp->n; i++)
		gave |= sp->g[i].paths;
	f9_paths(w, sizeof(w), (uint8_t)gave);
	if (!ok)
		f9_gpu_add("  %-8s not read (no monitor, or a bad reply)",
		    "gpus");
	else if (sp->box == GPU_BOX_NOT_PID1)
		f9_gpu_add("  %-8s not held (not PID 1)", "gpus");
	else if (sp->box == GPU_BOX_NO_STUB)
		f9_gpu_add("  %-8s not held (no pci-stub)", "gpus");
	else if (sp->box == GPU_BOX_SCAN_FAILED)
		f9_gpu_add("  %-8s none (PCI not read)", "gpus");
	else if (sp->box == GPU_BOX_NO_DISPLAY)
		f9_gpu_add("  %-8s none (no display GPU)", "gpus");
	else if (sp->box == GPU_BOX_SHARED)
		f9_gpu_add("  %-8s %s (shared, none held)", "gpus", w);
	else
		f9_gpu_add("  %-8s %s", "gpus", w);
	for (i = 0; ok && i < sp->n; i++)
		if (sp->g[i].where == GPU_DISPLAY)
			f9_gpu_preempt(sp->g[i].addr);
	/* Room kept for the hangs' lines below the GPUs. */
	nh = ok ? 3 + (int)sp->hangs.nlast : 0;
	for (i = 0; ok && i < sp->n && f9g_n + 2 + nh < F9_GPU_LINES; i++)
		f9_gpu_one(&sp->g[i]);
	if (ok && sp->n - i + sp->more > 0)
		(void)snprintf(f9g[f9g_n++], F9_GPU_COLS, "  %-8s %u more", "",
		    sp->n - i + sp->more);
	for (k = 0; ok && f9g_n < F9_GPU_LINES - 1 &&
	    gpu_hang_line(&sp->hangs, k, hw, sizeof(hw)); k++)
		(void)snprintf(f9g[f9g_n++], F9_GPU_COLS, "  %-8s %s",
		    k == 0 ? "hangs" : "", hw);
	f9_rom_part();
	/* A line between the GPUs and the devices' table. */
	if (f9g_n > 0)
		f9g[f9g_n++][0] = '\0';
	if (said != f9g_n) {
		warnx("panel 9: gpu part %d lines", f9g_n);
		said = f9g_n;
	}
}

/*
 * F9's approval line, always drawn alone: the GPU Enter asked about, the
 * last answer, the first that waits by its name, or nothing.
 */
static char		f9_appr[F9_GPU_COLS];
static bool		f9_waits;	/* a device waits: Enter acts */

/* A device's name, from its row: the words before the row's first ",". */
static void
f9_dev_name(const struct helper_gpu *h, char *buf, size_t len)
{
	const struct gpu_row	*r = NULL;
	size_t			 p;

	for (p = HELPER_GPU_PATHS; r == NULL && p-- > 0;)
		if (h->row[p] != GPU_ROW_NONE)
			r = &gpu_rows[h->row[p]];
	if (r != NULL)
		(void)snprintf(buf, len, "%.*s", (int)strcspn(r->gpu, ","),
		    r->gpu);
	else
		(void)snprintf(buf, len, "%s %s", h->cls == GPU_CLASS_NETWORK ?
		    "network card" : "GPU", h->addr);
}

static void
f9_appr_build(void)
{
	const struct helper_gpu_status	*sp = &f9_gs;
	char				 name[64], w[96];
	uint32_t			 i;
	int				 k;

	f9_waits = false;
	if (f9_ev.addr[0] != '\0' && f9_ev.kind == HELPER_ROM_KIND_NIC)
		(void)snprintf(f9_appr, sizeof(f9_appr), "  DELETE   %s "
		    "%04x:%04x: %s     y yes   %sother key: no",
		    f9_ev.addr, f9_ev.vendor, f9_ev.device,
		    f9_ev.how == GPU_ROM_HOW_INSTALL ? "approved at install" :
		    "measured here", f9_roms.n > 1 ?
		    "Tab next   " : "");
	else if (f9_ev.addr[0] != '\0')
		(void)snprintf(f9_appr, sizeof(f9_appr), "  EVICT    %s "
		    "%04x:%04x: remove its ROM record? the GPU is held until "
		    "approved again     y yes   %sother key: no",
		    f9_ev.addr, f9_ev.vendor, f9_ev.device, f9_roms.n > 1 ?
		    "Tab next   " : "");
	else if (f9_ask[0] != '\0') {
		/* The device asked about by its name, its address kept. */
		(void)strlcpy(name, f9_ask, sizeof(name));
		for (i = 0; i < sp->n && i < HELPER_GPUS; i++)
			if (strcmp(sp->g[i].addr, f9_ask) == 0)
				f9_dev_name(&sp->g[i], name, sizeof(name));
		(void)snprintf(f9_appr, sizeof(f9_appr), "  APPROVE  %s: "
		    "record its ROM as it reads now?     y yes   other key: "
		    "no", name);
	} else if (f9_answer[0] != '\0')
		(void)snprintf(f9_appr, sizeof(f9_appr), "  %-7s  %s",
		    f9_answer_tag, f9_answer);
	else if ((k = gpu_approve_wait(sp, w, sizeof(w))) >= 0) {
		f9_dev_name(&sp->g[k], name, sizeof(name));
		f9_waits = true;
		(void)snprintf(f9_appr, sizeof(f9_appr), "  APPROVE  %s (%s)"
		    "     Enter approves", name, w);
	} else
		(void)snprintf(f9_appr, sizeof(f9_appr), "  APPROVE  nothing "
		    "waits");
}

static void
f9_sample(void)
{
	static const char	*dtype[] = { "DMA", "DMA-FQ", "identity",
				    "blocked" };
	struct f9_dev		 t;
	const struct helper_gpu	*h;
	struct gpu_fn		*fn;
	size_t			 fnn, fi;
	struct dirent		*de;
	DIR			*d;
	FILE			*f;
	static char		 cpu[8192];	/* /proc/cpuinfo's start */
	char			 path[PATH_MAX], v[64], *p, *e;
	size_t			 cn;
	static int		 said = -1;
	int			 i, j, k;

	/* The cpu's flags: vmx or svm, the first cpu's, its line whole. */
	f9_cpu[0] = '\0';
	if ((f = fopen("/proc/cpuinfo", "re")) != NULL) {
		cn = fread(cpu, 1, sizeof(cpu) - 2, f);
		(void)fclose(f);
		cpu[cn] = '\0';
		if ((p = strstr(cpu, "\nflags")) != NULL &&
		    (e = strchr(p + 1, '\n')) != NULL) {
			e[0] = ' ';
			e[1] = '\0';
			if (strstr(p, " vmx ") != NULL)
				(void)strlcpy(f9_cpu, "vmx (VT-x)",
				    sizeof(f9_cpu));
			else if (strstr(p, " svm ") != NULL)
				(void)strlcpy(f9_cpu, "svm (AMD-V)",
				    sizeof(f9_cpu));
		}
	}

	/* The units: dmarN (VT-d) or ivhdN (AMD-Vi). */
	f9_kind[0] = '\0';
	f9u_n = f9u_more = 0;
	if ((d = opendir("/sys/class/iommu")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			if (strncmp(de->d_name, "dmar", 4) == 0)
				(void)strlcpy(f9_kind, "VT-d", sizeof(f9_kind));
			else if (strncmp(de->d_name, "ivhd", 4) == 0)
				(void)strlcpy(f9_kind, "AMD-Vi",
				    sizeof(f9_kind));
			else
				continue;
			if (f9u_n == F9_UNITS) {
				f9u_more++;
				continue;
			}
			(void)strlcpy(f9u[f9u_n].name, de->d_name,
			    sizeof(f9u[f9u_n].name));
			(void)snprintf(path, sizeof(path),
			    "/sys/class/iommu/%s/intel-iommu/version",
			    de->d_name);
			f7_read(path, f9u[f9u_n].ver, sizeof(f9u[f9u_n].ver));
			(void)snprintf(path, sizeof(path),
			    "/sys/class/iommu/%s/%s",
			    de->d_name, de->d_name[0] == 'd' ?
			    "intel-iommu/cap" : "amd-iommu/cap");
			f7_read(path, v, sizeof(v));
			f9u[f9u_n].cap = strtoull(v, NULL, 16);
			(void)snprintf(path, sizeof(path),
			    "/sys/class/iommu/%s/%s",
			    de->d_name, de->d_name[0] == 'd' ?
			    "intel-iommu/ecap" : "amd-iommu/features");
			f7_read(path, v, sizeof(v));
			f9u[f9u_n].ecap = strtoull(v, NULL, 16);
			(void)snprintf(path, sizeof(path),
			    "/sys/class/iommu/%s/intel-iommu/domains_used",
			    de->d_name);
			f7_read(path, f9u[f9u_n].used, sizeof(f9u[f9u_n].used));
			(void)snprintf(path, sizeof(path),
			    "/sys/class/iommu/%s/intel-iommu/domains_supported",
			    de->d_name);
			f7_read(path, f9u[f9u_n].supp, sizeof(f9u[f9u_n].supp));
			f9u_n++;
		}
		(void)closedir(d);
	}

	/* The groups' domain types. */
	f9_ngroups = 0;
	memset(f9_types, 0, sizeof(f9_types));
	if ((d = opendir("/sys/kernel/iommu_groups")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			f9_ngroups++;
			(void)snprintf(path, sizeof(path),
			    "/sys/kernel/iommu_groups/%s/type", de->d_name);
			f7_read(path, v, sizeof(v));
			for (k = 0; k < 4 && strcmp(v, dtype[k]) != 0; k++)
				;
			f9_types[k]++;
		}
		(void)closedir(d);
	}
	/* The approval a line under the groups; the GPU part under it. */
	f9_appr_l = (f9u_n > 0 ? 4 + f9u_n + (f9u_more > 0) : 3) +
	    (f9_ngroups > 0) + 1;
	f9_dev0 = f9_appr_l + 2;
	if (said != f9_appr_l) {
		warnx("panel 9: approve line %d", f9_appr_l);
		said = f9_appr_l;
	}

	/* The devices, each its group, slot, class and driver (gpu_scan). */
	f9d_n = f9d_more = 0;
	if ((fn = gpu_scan("/sys", &fnn)) != NULL) {
		for (fi = 0; fi < fnn; fi++) {
			if (f9d_n == F9_DEVS) {
				f9d_more++;
				continue;
			}
			memset(&t, 0, sizeof(t));
			(void)strlcpy(t.addr, fn[fi].addr, sizeof(t.addr));
			t.cls = fn[fi].cls;
			t.group = fn[fi].group;
			(void)strlcpy(t.drv, fn[fi].drv[0] != '\0' ?
			    fn[fi].drv : "none", sizeof(t.drv));
			f9d[f9d_n++] = t;
		}
		free(fn);
	}
	f9_gpu_sample();
	/* A slot names its bus and device: domain:bus:dev, no function. */
	if ((d = opendir("/sys/bus/pci/slots")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/pci/slots/%s/address", de->d_name);
			f7_read(path, v, sizeof(v));
			for (i = 0; v[0] != '\0' && i < f9d_n; i++)
				if (strncmp(f9d[i].addr, v, strlen(v)) == 0 &&
				    f9d[i].addr[strlen(v)] == '.')
					(void)strlcpy(f9d[i].slot, de->d_name,
					    sizeof(f9d[i].slot));
		}
		(void)closedir(d);
	}
	/* By group, then address; none last. */
	for (i = 1; i < f9d_n; i++)
		for (j = i; j > 0 && ((unsigned int)f9d[j - 1].group >
		    (unsigned int)f9d[j].group || (f9d[j - 1].group ==
		    f9d[j].group && strcmp(f9d[j - 1].addr, f9d[j].addr) >
		    0)); j--) {
			t = f9d[j];
			f9d[j] = f9d[j - 1];
			f9d[j - 1] = t;
		}
	/* Shared: more than one function in its group, bridges not. */
	for (i = 0; i < f9d_n; i++) {
		for (j = k = 0; j < f9d_n; j++)
			if (f9d[j].group == f9d[i].group &&
			    f9d[j].cls >> 16 != 0x06)
				k++;
		f9d[i].shared = f9d[i].group >= 0 && f9d[i].cls >> 16 !=
		    0x06 && k > 1;
	}
	/* A VM's: the group a guest's VMM has, its functions but bridges. */
	for (fi = 0; fi < f9_gs.n; fi++) {
		h = &f9_gs.g[fi];
		if (h->hand != GPU_HAND_IN_USE || h->user[0] == '\0')
			continue;
		for (j = 0; j < f9d_n && strcmp(f9d[j].addr, h->addr) != 0;
		    j++)
			;
		for (i = 0; i < f9d_n; i++)
			if (i == j || (j < f9d_n && f9d[j].group >= 0 &&
			    f9d[i].group == f9d[j].group &&
			    f9d[i].cls >> 16 != 0x06))
				(void)strlcpy(f9d[i].vm, h->user,
				    sizeof(f9d[i].vm));
	}
	f9_appr_build();
}

/* A PCI device's base class (the PCI SIG's codes), in words. */
static const char *
f9_class(unsigned int cls)
{
	static const char *const	base[] = { "unclassified", "storage",
					    "network", "display", "multimedia",
					    "memory", "bridge", "communication",
					    "system peripheral", "input",
					    "docking station", "processor",
					    "serial bus", "wireless",
					    "intelligent i/o", "satellite",
					    "encryption", "signal processing",
					    "accelerator", "instrumentation" };

	cls >>= 16;
	if (cls < sizeof(base) / sizeof(base[0]))
		return (base[cls]);
	return (cls == 0xff ? "vendor's own" : "unknown");
}

/*
 * Line k of s wrapped at w columns, at spaces (a word longer than w is
 * cut), the first indented two, the rest hang; "" past its last line.
 */
static void
f9_wrap(const char *s, int w, int hang, int k, char *raw, size_t len)
{
	const char	*p = s, *e, *brk;
	int		 n, in = 2;

	raw[0] = '\0';
	if (w < 8 + hang)
		w = 8 + hang;
	for (n = 0; *p != '\0'; n++, in = hang) {
		for (e = p, brk = NULL; *e != '\0' && in + (e - p) < w + 2;
		    e++)
			if (*e == ' ')
				brk = e;
		if (*e == '\0' || *e == ' ' || brk == NULL)
			brk = e;
		if (n == k) {
			(void)snprintf(raw, len, "%*s%.*s", in, "",
			    (int)(brk - p), p);
			return;
		}
		for (p = brk; *p == ' '; p++)
			;
	}
}

/*
 * The ME's or the PSP's note, from the monitor's FW_STATUS read as F9
 * opened, into note: what it is, and that no IOMMU stops it.
 */
static void
f9_note(char *note, size_t len)
{
	const struct helper_fw	*me = NULL;	/* the ME or the PSP */
	bool			 psp = false;
	int			 k;

	for (k = 0; panel_fw_ok && k < (int)panel_fw.n && me == NULL; k++)
		if (strcmp(panel_fw.f[k].what, "intel me") == 0 ||
		    (psp = strcmp(panel_fw.f[k].what, "amd psp") == 0))
			me = &panel_fw.f[k];
	if (!panel_fw_ok)
		(void)snprintf(note, len, "NOTE: Intel ME, AMD PSP: not read, "
		    "no monitor to ask");
	else if (me == NULL)
		(void)snprintf(note, len, "NOTE: no Intel ME or AMD PSP "
		    "answered");
	else
		(void)snprintf(note, len, "NOTE: %s is ON, firmware %.20s: %s "
		    "own computer in the %s, under the OS and the IOMMU. It "
		    "reads all memory, and you cannot turn it off.%s",
		    psp ? "AMD PSP" : "Intel ME", me->ver,
		    psp ? "AMD's" : "Intel's", psp ? "CPU" : "chipset",
		    psp ? "" : " The US government can.");
}

/* The lines s takes wrapped at w, as f9_wrap wraps it. */
static int
f9_wrap_n(const char *s, int w, int hang)
{
	char	raw[256];
	int	n;

	for (n = 0; n < 8; n++) {
		f9_wrap(s, w, hang, n, raw, sizeof(raw));
		if (raw[0] == '\0')
			break;
	}
	return (n);
}

/*
 * GPU part line i wrapped at the body's width, its later lines under
 * the text past its label: their count, and line k of them into raw
 * (raw NULL: the count alone).
 */
static int
f9_gpu_wrap(int i, int k, char *raw, size_t len)
{
	if (f9g[i][0] == '\0') {
		if (raw != NULL)
			raw[0] = '\0';
		return (1);
	}
	if (raw != NULL)
		f9_wrap(f9g[i] + 2, panel_width - 2, 11, k, raw, len);
	return (f9_wrap_n(f9g[i] + 2, panel_width - 2, 11));
}

/* The GPU part's lines on the screen, wrapped. */
static int
f9_gpu_n(void)
{
	int	i, n = 0;

	for (i = 0; i < f9g_n; i++)
		n += f9_gpu_wrap(i, 0, NULL, 0);
	return (n);
}

static void
f9_line(char *raw, size_t len, int idx)
{
	static const char	*type[] = { "strict (DMA)", "lazy (DMA-FQ)",
				    "identity: not translated", "blocked",
				    "unknown" };
	const struct f9_unit	*u;
	const struct f9_dev	*p;
	char			 note[256];
	char			 g[16], with[64];
	int			 i, k, n;

	f9_note(note, sizeof(note));
	if ((k = f9_wrap_n(note, panel_width - 2, 2)) != f9_note_n)
		warnx("panel 9: note %d lines", k);
	f9_note_n = k;
	if (idx == 0)
		(void)snprintf(raw, len, "%sUp Down PgUp PgDn scroll    Esc "
		    "closes", f9_waits ? "Enter approves    " : "");
	else if (idx == 1)
		(void)snprintf(raw, len, "  %-8s %s", "cpu", f9_cpu[0] != '\0' ?
		    f9_cpu : "none, or off in the firmware");
	else if (idx == 2 && f9_kind[0] == '\0')
		(void)snprintf(raw, len, "  %-8s none: every device can reach "
		    "all memory", "iommu");
	else if (idx == 2)
		(void)snprintf(raw, len, "  %-8s %s, %d unit%s", "iommu",
		    f9_kind, f9u_n + f9u_more, f9u_n + f9u_more == 1 ? "" :
		    "s");
	else if (idx == 3 && f9u_n > 0)
		(void)snprintf(raw, len, "  %-8s %-5s %-10s %-13s %-13s "
		    "%-9s %-11s %s", "unit", "ver", "irq remap", "queued inval",
		    "pass-through", "scalable", "posted irq", "domains");
	else if (idx >= 4 && idx - 4 < f9u_n &&
	    strcmp(f9_kind, "AMD-Vi") == 0) {
		u = &f9u[idx - 4];
		(void)snprintf(raw, len, "  %-8.8s features %016" PRIx64,
		    u->name, u->ecap);
	} else if (idx >= 4 && idx - 4 < f9u_n) {
		/* VT-d: ecap QI 1, IR 3, PT 6, SMTS 43; cap PI 59. */
		u = &f9u[idx - 4];
		(void)snprintf(raw, len, "  %-8.8s %-5.5s %-10s %-13s %-13s "
		    "%-9s %-11s %s of %s", u->name, u->ver,
		    u->ecap >> 3 & 1 ? "yes" : "no",
		    u->ecap >> 1 & 1 ? "yes" : "no",
		    u->ecap >> 6 & 1 ? "yes" : "no",
		    u->ecap >> 43 & 1 ? "yes" : "no",
		    u->cap >> 59 & 1 ? "yes" : "no",
		    u->used[0] != '\0' ? u->used : "?",
		    u->supp[0] != '\0' ? u->supp : "?");
	} else if (idx == 4 + f9u_n && f9u_more > 0)
		(void)snprintf(raw, len, "  and %d more", f9u_more);
	else if (idx == f9_appr_l - 2 && f9_ngroups > 0) {
		(void)snprintf(raw, len, "  %-8s %d:", "groups", f9_ngroups);
		for (k = 0, i = 0; k < 5; k++)
			if (f9_types[k] > 0)
				(void)snprintf(raw + strlen(raw), len -
				    strlen(raw), "%s %d %s", i++ > 0 ? "," :
				    "", f9_types[k], type[k]);
	} else if (idx == f9_appr_l)
		(void)snprintf(raw, len, "%s", f9_appr);
	else if (idx >= f9_dev0 && idx - f9_dev0 < f9_rows()) {
		i = f9_top + idx - f9_dev0;
		for (k = 0; k < f9g_n; k++) {
			if (i < (n = f9_gpu_wrap(k, 0, NULL, 0))) {
				(void)f9_gpu_wrap(k, i, raw, len);
				return;
			}
			i -= n;
		}
		/* The ME's note, last before the devices, a line under it. */
		if (i < f9_note_n) {
			f9_wrap(note, panel_width - 2, 2, i, raw, len);
			return;
		}
		i -= f9_note_n;
		if (i == 0)
			return;
		i--;
		if (i == 0) {
			(void)snprintf(raw, len, "  %5s  %-13s  %-8s  %-17s  "
			    "%-20s", "group", "address", "slot", "class",
			    "driver");
			if (f9_len() > f9_rows())
				(void)snprintf(raw + strlen(raw), len -
				    strlen(raw), "  (%d of %d)", f9_top + 1,
				    f9_len());
			return;
		}
		i--;
		if (i == f9d_n && f9d_more > 0) {
			(void)snprintf(raw, len, "  and %d more", f9d_more);
			return;
		}
		if (i >= f9d_n)
			return;
		p = &f9d[i];
		if (p->group >= 0)
			(void)snprintf(g, sizeof(g), "%d", p->group);
		else
			(void)strlcpy(g, "-", sizeof(g));
		with[0] = '\0';
		if (p->shared)
			f9_cat(with, sizeof(with), "  shared [%x]", p->group);
		if (p->vm[0] != '\0')
			f9_cat(with, sizeof(with), "  vm [%s]", p->vm);
		(void)snprintf(raw, len, "  %5s  %-13.13s  %-8.8s  %-17s  "
		    "%-20.20s%s", g, p->addr, p->slot[0] != '\0' ? p->slot :
		    "-", f9_class(p->cls), p->drv, with);
	}
}

/*
 * A key on F9: Up and Down scroll the devices a row, Page Up and Page
 * Down a page; only a real keyboard's on an F9 a real keyboard opened,
 * as F1's.
 */
/*
 * Delete asks to evict the first ROM record; Tab the next, round to the
 * first; y then evicts it (GPU_REVOKE), any other key asks no more.  A
 * real keyboard's alone, on an F9 a real keyboard opened and drew, as
 * the approval's.
 */
static bool
f9_evict_key(xkb_keysym_t sym, bool real)
{
	int	rc;

	if (f9_ev.addr[0] != '\0') {
		if (sym == XKB_KEY_Tab && f9_roms.n > 1) {
			f9_ev_i = (f9_ev_i + 1) % f9_roms.n;
			f9_ev = f9_roms.r[f9_ev_i];
			f9_appr_build();
			panel_draw();
			return (true);
		}
		f9_answer_tag = f9_ev.kind == HELPER_ROM_KIND_NIC ? "DELETE" :
		    "EVICT";
		if (sym == XKB_KEY_y && real && panel_real && panel_drawn) {
			rc = privsep_gpu_revoke(&f9_ev);
			(void)strlcpy(f9_answer, gpu_revoke_words(rc < 0 ?
			    HELPER_REVOKE_MAX + 1 : (uint32_t)rc),
			    sizeof(f9_answer));
		} else
			(void)strlcpy(f9_answer, "not evicted",
			    sizeof(f9_answer));
		warnx("panel 9: %s: %s", f9_ev.addr, f9_answer);
		f9_ev.addr[0] = '\0';
		f9_sample();
		panel_draw();
		return (true);
	}
	if (sym != XKB_KEY_Delete || f9_ask[0] != '\0')
		return (false);
	if (!real || !panel_real || !panel_drawn) {
		warnx("panel 9: a client's keyboard evicts nothing");
		return (true);
	}
	f9_answer_tag = "EVICT";
	f9_answer[0] = '\0';
	if (!f9_roms_ok || f9_roms.n == 0)
		(void)strlcpy(f9_answer, "no ROM record to evict",
		    sizeof(f9_answer));
	else {
		f9_ev_i = 0;
		f9_ev = f9_roms.r[0];
	}
	f9_appr_build();
	panel_draw();
	return (true);
}

/*
 * Enter asks to approve the first GPU held for its ROM; y then approves
 * it (GPU_APPROVE), any other key asks no more.  A real keyboard's
 * alone, on an F9 a real keyboard opened and drew, as F10's Enter.
 */
static bool
f9_approve_key(xkb_keysym_t sym, bool real)
{
	char		w[96];
	int		i, rc;

	if (f9_evict_key(sym, real))
		return (true);
	if (f9_ask[0] != '\0') {
		f9_answer_tag = "APPROVE";
		if (sym == XKB_KEY_y && real && panel_real && panel_drawn) {
			rc = privsep_gpu_approve(f9_ask);
			(void)strlcpy(f9_answer, gpu_approve_words(rc < 0 ?
			    HELPER_APPROVE_MAX + 1 : (uint32_t)rc),
			    sizeof(f9_answer));
			warnx("panel 9: %s: %s", f9_ask, f9_answer);
		} else
			warnx("panel 9: %s: not approved", f9_ask);
		f9_ask[0] = '\0';
		f9_sample();
		panel_draw();
		return (true);
	}
	if (sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter)
		return (false);
	if (!real || !panel_real || !panel_drawn) {
		warnx("panel 9: a client's keyboard approves nothing");
		return (true);
	}
	f9_answer_tag = "APPROVE";
	f9_answer[0] = '\0';
	if ((i = gpu_approve_wait(&f9_gs, w, sizeof(w))) < 0)
		(void)strlcpy(f9_answer, "no GPU waits to be approved",
		    sizeof(f9_answer));
	else
		(void)strlcpy(f9_ask, f9_gs.g[i].addr, sizeof(f9_ask));
	f9_sample();
	panel_draw();
	return (true);
}

static void
f9_key(xkb_keysym_t sym, bool real)
{
	int	max = f9_len() - f9_rows(), page;

	if (panel_real && !real) {
		warnx("panel 9: a client's keyboard cannot scroll");
		return;
	}
	if (f9_approve_key(sym, real))
		return;
	if (max < 0)
		max = 0;
	page = f9_rows() > 1 ? f9_rows() - 1 : 1;
	if (sym == XKB_KEY_Up && f9_top > 0)
		f9_top--;
	else if (sym == XKB_KEY_Down && f9_top < max)
		f9_top++;
	else if (sym == XKB_KEY_Next && f9_top < max)
		f9_top = f9_top + page < max ? f9_top + page : max;
	else if (sym == XKB_KEY_Prior && f9_top > 0)
		f9_top = f9_top > page ? f9_top - page : 0;
	else
		return;
	panel_draw();
}

/*
 * About, line i (0..4): the version (scripts/version.sh), the commit's
 * date, the kernel, the world's name (outside words, escaped when drawn),
 * the BIOS and the microcode (FW_STATUS, read as F1 opens).  F1's
 * About.
 */
static void
about_line(char *raw, size_t len, int i)
{
	const struct helper_fw	*bios = NULL, *ucode = NULL;
	struct utsname		 u;
	char			 host[256];
	uint32_t		 j;

	switch (i) {
	case 0:
		/* A release's version, or a nightly's or dev build's commit. */
		(void)snprintf(raw, len, "%s %s", SWM_NAME, buildstr);
		break;
	case 1:
#ifdef SWM_BUILDDATE
		(void)snprintf(raw, len, "built %s", SWM_BUILDDATE);
#endif
		break;
	case 2:
		if (uname(&u) == 0)
			(void)snprintf(raw, len, "kernel %s", u.release);
		break;
	case 3:
		if (gethostname(host, sizeof(host)) == 0) {
			host[sizeof(host) - 1] = '\0';
			(void)snprintf(raw, len, "world %.64s", host);
		}
		break;
	case 4:
		/* The BIOS and the microcode, as F8 lists them. */
		for (j = 0; j < panel_fw.n; j++)
			if (strcmp(panel_fw.f[j].what, "bios") == 0)
				bios = &panel_fw.f[j];
			else if (strcmp(panel_fw.f[j].what, "microcode") == 0)
				ucode = &panel_fw.f[j];
		if (bios != NULL || ucode != NULL)
			(void)snprintf(raw, len, "firmware%s%s%s%s%s%s%s",
			    bios != NULL ? " bios " : "",
			    bios != NULL ? bios->ver : "",
			    bios != NULL && bios->about[0] != '\0' ? ", " : "",
			    bios != NULL ? bios->about : "",
			    bios != NULL && ucode != NULL ? ";" : "",
			    ucode != NULL ? " microcode " : "",
			    ucode != NULL ? ucode->ver : "");
		break;
	default:
		break;
	}
}

/*
 * F1 help: the window manager explained, live.  "keys" is
 * every binding the compositor holds when F1 opens, its chord and its
 * action's line (the action table's, scrotwmos.conf(5)'s words); the
 * tutorial names the key each step is bound to now; the rest is the man
 * page's text and the dom0's own.  Up and Down move between the sections,
 * Page Up and Page Down scroll the one selected.
 */
#define F1_SECTIONS	10
#define F1_KEYS		256	/* the bindings listed at most */
#define F1_CHORD	24	/* the chord's column */
#define F1_ABOUT	(F1_SECTIONS - 1)
#define F1_KEYS_SEC	0
#define F1_TUTOR_SEC	4

static int	f1_sel, f1_top;

/* A section's lines on screen: the body's from line 3 down. */
static int
f1_rows(void)
{
	return (panel_body >= 3 ? panel_body - 2 : 0);
}
static char	f1_keys[F1_KEYS][PANEL_RAW];
static int	f1_nkeys;
static char	f1_tutor[16][PANEL_RAW];
static int	f1_ntutor;

static const char *const	f1_name[F1_SECTIONS] = {
	"keys", "tiling", "layouts", "window states", "tutorial", "panels",
	"worlds", "alerts", "power", "about"
};

/* The text sections, NULL-ended; "keys" and the tutorial are built. */
static const char *const	f1_tiling[] = {
	"HOW TILING WORKS",
	"The window manager places every window for you. A new",
	"window takes its share of the screen, and the others make",
	"room. Nothing overlaps unless you ask for it, and there are",
	"no title bars to drag.",
	"",
	"Each monitor is a region, and each region shows one",
	"workspace. A workspace splits its region in two: the",
	"master area holds the main window, and the stack area",
	"holds the rest. The layout decides how the two are placed.",
	"You move focus, swap windows, and grow or shrink the",
	"master area from the keyboard.",
	"",
	"A program starts on the workspace in front of you, in that",
	"workspace's session. A window cannot move to a workspace",
	"that belongs to another session.",
	NULL
};
static const char *const	f1_layouts[] = {
	"LAYOUTS (STACK MODES)",
	"vertical: The master area is on the left and the stack",
	"area on the right. The stack windows tile top to bottom.",
	"vertical flipped: The same, with the two areas swapped.",
	"horizontal: The master area is on top and the stack area",
	"below. The stack windows tile left to right.",
	"horizontal flipped: The same, with the two areas swapped.",
	"max: The focused window fills the region, except for the",
	"bar.",
	"floating: Nothing is tiled. Every window can be moved and",
	"resized.",
	NULL
};
static const char *const	f1_states[] = {
	"WINDOW STATES",
	"Each state has a toggle action.",
	"floating: The window sits above the tiles and can be moved",
	"and resized anywhere.",
	"below: The window floats, but below the others.",
	"maximized: The window fills the work area, the region",
	"without the bar. It stops being maximized when another",
	"window takes the focus.",
	"fullscreen: The window fills the whole region. It stays",
	"fullscreen when another window takes the focus.",
	"free: The window floats and belongs to no workspace or",
	"region. It stays on screen everywhere until you hide it.",
	NULL
};
static const char *const	f1_panels[] = {
	"PANELS",
	"F1   help: this, and about",
	"F2   top: the sessions; Enter opens one",
	"F3   log: this boot's lines, Left the boots before; / filters",
	"F4   alerts: each taken apart",
	"F5   network: the uplink, the net VM, the sessions",
	"F6   disks: reads, writes, mounts; Enter opens one",
	"F7   usb: a scan, accept and remove; the inputs, the outputs",
	"F8   machine: cpu, heat, fans, memory, battery",
	"F9   iommu: each device's group, the shared and a VM's marked",
	"F10  power: lock, sleep, reboot, power off",
	"F11  backups: the points of your home, the backup place",
	"F12  settings: the pointer and the keyboard",
	"",
	"The keys section names the chord that opens each.  Esc",
	"closes a panel.  Under the lock only F10 opens.",
	NULL
};
static const char *const	f1_worlds[] = {
	"WORLDS AND SESSIONS",
	"A world is what you open at boot, with its name and",
	"password: its own encrypted disks and key, and its own",
	"sessions.",
	"",
	"A session is where programs run inside a world: a sealed",
	"container or a virtual machine.  F2 lists them; Enter",
	"opens one and shows what runs in it.",
	"",
	"The dom0 draws the screen and these panels, and runs",
	"nothing of its own.",
	NULL
};
static const char *const	f1_alerts[] = {
	"ALERTS",
	"Amber, a Recoverable Alert: something stopped; the rest",
	"goes on.",
	"Red, a Software Failure: something the dom0 needs is gone.",
	"",
	"Either has the keyboard until it is continued: Esc, or a",
	"click on it (and Enter for red).  F4 lists them and takes",
	"each apart; F3 has the log.",
	"",
	"An alert never asks for a password.  One that does is not",
	"the dom0's.",
	NULL
};
static const char *const	f1_power[] = {
	"POWER",
	"Power is the dom0's: F10, or the power button.",
	"Sleep, from F10 or the lid closed, locks the screen first;",
	"the machine wakes to the lock.",
	"",
	"A world cannot halt the machine: halt in a world is",
	"refused, by design.",
	"",
	"To end a world's session: F2, select it, Delete, y.  Its",
	"next program starts it again.",
	NULL
};
static const char *const *const	f1_text[F1_SECTIONS] = {
	NULL, f1_tiling, f1_layouts, f1_states, NULL, f1_panels,
	f1_worlds, f1_alerts, f1_power, NULL
};

/*
 * An action's line for binding bp: "n" the binding's number where the
 * action is numbered (ws_%d's "Switch to workspace n."); a program's
 * binding its program's name alone ("term").
 */
static void
f1_line_of(const struct swm_binding *bp, char *out, size_t len)
{
	const char	*d = actions[bp->action].desc, *p;
	size_t		 o = 0;

	out[0] = '\0';
	if (bp->spawn_name != NULL) {
		(void)snprintf(out, len, "%.40s", bp->spawn_name);
		return;
	}
	if (d == NULL)
		d = actions[bp->action].name;
	for (p = d; *p != '\0' && o + 12 < len; p++) {
		if (*p == 'n' && p > d && p[-1] == ' ' &&
		    (p[1] == '.' || p[1] == ' ' || p[1] == '\'') &&
		    strstr(actions[bp->action].name, "%d") != NULL)
			o += (size_t)snprintf(out + o, len - o, "%d", bp->num);
		else
			out[o++] = *p;
	}
	out[o] = '\0';
}

/* Bindings in the action table's order, then by their number. */
static int
f1_key_cmp(const void *a, const void *b)
{
	const struct swm_binding	*x = *(const struct swm_binding *const *)a;
	const struct swm_binding	*y = *(const struct swm_binding *const *)b;

	if (x->action != y->action)
		return (x->action < y->action ? -1 : 1);
	if (x->num != y->num)
		return (x->num < y->num ? -1 : 1);
	return (0);
}

/* The chord of the first binding of action a, number num, program spawn. */
static int
f1_chord_of(enum swm_actionid a, int num, const char *spawn, char *out,
    size_t len)
{
	struct swm_binding	*bp;

	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		if (bp->action != a || bp->num != num ||
		    (spawn != NULL && (bp->spawn_name == NULL ||
		    strcmp(bp->spawn_name, spawn) != 0)))
			continue;
		if (binding_chord(bp, out, len) == 0)
			return (0);
	}
	(void)snprintf(out, len, "(not bound)");
	return (-1);
}

/*
 * The live sections, built as F1 opens: every binding, and the tutorial
 * with the keys its steps are bound to now.  Its move goes to the first
 * other workspace of the focused one's session, the only kind a move
 * may reach, and its last step back to where it began; a session with
 * no other workspace has no move to show.  A num of F1_WS_OTHER or
 * F1_WS_START is one of those, resolved here.
 */
#define F1_WS_OTHER	(-1)
#define F1_WS_START	(-2)

static void
f1_build(void)
{
	static const struct {
		enum swm_actionid	 a;
		int			 num;
		const char		*spawn;
		const char		*what;
	} steps[] = {
		{ FN_SPAWN_CUSTOM, 0, "term", "Open a terminal." },
		{ FN_SPAWN_CUSTOM, 0, "term", "Open a second one beside it." },
		{ FN_FOCUS_NEXT, 0, NULL, "Move the focus to the other one." },
		{ FN_SWAP_MAIN, 0, NULL, "Make it the main window." },
		{ FN_CYCLE_LAYOUT, 0, NULL, "Switch layouts. Press it again." },
		{ FN_MASTER_GROW, 0, NULL, "Grow the master area." },
		{ FN_MVWS_N, F1_WS_OTHER, NULL,
		    "Send the window to workspace" },
		{ FN_WS_N, F1_WS_OTHER, NULL, "Follow it to workspace" },
		{ FN_WIND_DEL, 0, NULL, "Close the window." },
		{ FN_WS_N, F1_WS_START, NULL, "Go back to workspace" },
	};
	struct swm_binding	*bp, *bs[F1_KEYS];
	struct swm_workspace	*cur, *ws;
	char			 chord[40], line[PANEL_RAW - 48], what[48];
	size_t			 i;
	int			 n = 0, k, num, start, other = -1;

	RB_FOREACH(bp, swm_binding_tree, &bindings)
		if (n < F1_KEYS)
			bs[n++] = bp;
	qsort(bs, (size_t)n, sizeof(bs[0]), f1_key_cmp);
	f1_nkeys = 0;
	for (i = 0; i < (size_t)n; i++) {
		if (binding_chord(bs[i], chord, sizeof(chord)) != 0)
			continue;
		f1_line_of(bs[i], line, sizeof(line));
		(void)snprintf(f1_keys[f1_nkeys++], PANEL_RAW, "%-*s %s",
		    F1_CHORD - 1, chord, line);
	}
	warnx("panel 1: keys, %d bindings", f1_nkeys);
	cur = wscr.base.r_focus != NULL ? wscr.base.r_focus->ws : NULL;
	start = cur != NULL ? cur->idx : 0;
	for (k = 0; cur != NULL && other == -1 && k < workspace_limit; k++)
		if (k != cur->idx && (ws = get_workspace(&wscr.base, k)) !=
		    NULL && ws_spawn_session(ws) == ws_spawn_session(cur))
			other = k;
	if (other >= 0)
		warnx("panel 1: the tutorial moves to workspace %d", other + 1);
	else
		warnx("panel 1: the tutorial has no workspace to move to");
	f1_ntutor = 0;
	for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		num = steps[i].num;
		(void)strlcpy(what, steps[i].what, sizeof(what));
		if (num == F1_WS_OTHER || num == F1_WS_START) {
			num = (num == F1_WS_OTHER ? other : start) + 1;
			if (num > 0)
				(void)snprintf(what, sizeof(what), "%s %d.",
				    steps[i].what, num);
			else
				(void)snprintf(what, sizeof(what), "%s: none "
				    "of this session", steps[i].what);
		}
		chord[0] = '\0';
		if (num > 0 || steps[i].num == 0)
			(void)f1_chord_of(steps[i].a, num, steps[i].spawn,
			    chord, sizeof(chord));
		(void)snprintf(f1_tutor[f1_ntutor++], PANEL_RAW,
		    "%2zu  %-34s %s", i + 1, what, chord);
	}
}

/* Line i of the section selected, "" past its end. */
static const char *
f1_text_line(int i)
{
	const char *const	*t;
	int			 k;

	if (f1_sel == F1_KEYS_SEC)
		return (i < f1_nkeys ? f1_keys[i] : "");
	if (f1_sel == F1_TUTOR_SEC)
		return (i < f1_ntutor ? f1_tutor[i] : "");
	if ((t = f1_text[f1_sel]) == NULL)
		return ("");
	for (k = 0; k < i && t[k] != NULL; k++)
		;
	return (t[k] != NULL ? t[k] : "");
}

/* A section's length, its heading left out where it has one. */
static int
f1_text_len(void)
{
	const char *const	*t;
	int			 k;

	if (f1_sel == F1_KEYS_SEC)
		return (f1_nkeys);
	if (f1_sel == F1_TUTOR_SEC)
		return (f1_ntutor);
	if ((t = f1_text[f1_sel]) == NULL)
		return (0);
	for (k = 0; t[k] != NULL; k++)
		;
	return (k - 1);
}

static void
f1_line(char *raw, size_t len, int idx)
{
	char		right[PANEL_RAW];
	const char	*head;
	int		i;

	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down a section    PgUp/PgDn "
		    "scroll    Esc closes");
		return;
	}
	if (idx == 1) {
		head = f1_sel == F1_ABOUT ? "ABOUT" : f1_sel == F1_KEYS_SEC ?
		    "KEYS" : f1_sel == F1_TUTOR_SEC ? "TUTORIAL" :
		    f1_text_line(0);
		(void)snprintf(raw, len, "  %-16s  %s", "SECTIONS", head);
		if (f1_text_len() > f1_rows())
			(void)snprintf(raw + strlen(raw), len - strlen(raw),
			    "  (%d of %d)", f1_top + 1, f1_text_len());
		return;
	}
	i = idx - 3;		/* the section list and its text */
	if (i < 0 || i >= f1_rows())
		return;
	right[0] = '\0';
	if (f1_sel == F1_ABOUT)
		about_line(right, sizeof(right), i);
	else
		(void)strlcpy(right, f1_text_line(f1_top + i +
		    (f1_sel == F1_KEYS_SEC || f1_sel == F1_TUTOR_SEC ? 0 : 1)),
		    sizeof(right));
	(void)snprintf(raw, len, "%c %-16s  %s", i < F1_SECTIONS &&
	    i == f1_sel ? '>' : ' ', i < F1_SECTIONS ? f1_name[i] : "", right);
}

/*
 * A key on F1: Up and Down move between the sections, Page Up and Page
 * Down scroll the one selected; only a real keyboard's on an F1 a real
 * keyboard opened, as F2's.
 */
static void
f1_key(xkb_keysym_t sym, bool real)
{
	int	page, max;

	if (panel_real && !real) {
		warnx("panel 1: a client's keyboard cannot move the section");
		return;
	}
	page = f1_rows() > 1 ? f1_rows() - 1 : 1;
	max = f1_text_len() - f1_rows();
	if (sym == XKB_KEY_Up && f1_sel > 0) {
		f1_sel--;
		f1_top = 0;
	} else if (sym == XKB_KEY_Down && f1_sel < F1_SECTIONS - 1) {
		f1_sel++;
		f1_top = 0;
	} else if (sym == XKB_KEY_Next && max > 0 && f1_top < max)
		f1_top = f1_top + page < max ? f1_top + page : max;
	else if (sym == XKB_KEY_Prior && f1_top > 0)
		f1_top = f1_top > page ? f1_top - page : 0;
	else
		return;
	panel_draw();
}

/*
 * F11 time travel (bin/swm-wl/wl_f11.c): asked on open and each
 * second, as F6.  Asking and acting take, on an F11 a real keyboard opened
 * and drew, as F2's, a real keyboard for "on" and a kept one for the
 * rest (f11_act_needs).
 */
static struct f11	f11;
static bool		f11_pinned;

/* The browse page F11 wants, from the monitor. */
static void
f11_page(void)
{
	char	err[HELPER_ERR_MAX + 1];
	int	rc;

	err[0] = '\0';
	rc = privsep_tm_list(f11.session, f11.share, f11.path,
	    (uint32_t)f11.top, &f11.rows, err, sizeof(err));
	f11_listed(&f11, rc, err);
	if (rc < 0)
		warnx("panel 11: the point's directory: %s", err);
}

/*
 * F11's session's state, none asked for a workspace with no session;
 * then the browse page, once the open asked for is done.
 */
static void
f11_sample(void)
{
	f11.ok = f11.session[0] != '\0' &&
	    privsep_tm_status(f11.session, f11.share, &f11.st) == 0;
	f11_sampled(&f11);
	if (f11_wants_list(&f11))
		f11_page();
}

/* f11_gate: arg the key's trust.  A keyboard not kept is told why. */
static bool
f11_may(struct f11 *f, uint32_t mode, void *arg)
{
	enum key_trust	key = *(enum key_trust *)arg;

	if (panel_may_act(key, f11_act_needs(mode), panel_real, panel_drawn))
		return (true);
	if (key != KEY_PROGRAM && panel_may_act(KEY_KEPT, f11_act_needs(mode),
	    panel_real, panel_drawn)) {
		(void)snprintf(f->msg, sizeof(f->msg), "This keyboard cannot "
		    "do that: it was not there at boot or accepted in F7");
		warnx("panel 11: %s", f->msg);
	} else
		warnx("panel 11: a client's keyboard cannot ask");
	return (false);
}

static void
f11_key(xkb_keysym_t sym, const char *utf8, size_t utf8_len,
    enum key_trust key)
{
	char		err[HELPER_ERR_MAX + 1];
	uint32_t	asked = f11.ask;
	int		rc;

	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 11: a client's keyboard cannot use F11");
		return;
	}
	err[0] = '\0';
	switch (f11_press(&f11, sym, utf8, utf8_len, f11_may, &key)) {
	case F11_NONE:
		return;
	case F11_SAMPLE:
		f11_sample();
		panel_draw();
		break;
	case F11_DRAW:
		if (asked == 0 && f11.ask != 0)
			warnx("panel 11: %s", f11.ask == HELPER_TM_PLACE ?
			    "asking for a place" : "asking");
		else if (asked != 0 && f11.ask == 0)
			warnx("panel 11: kept as it is");
		if (f11_wants_list(&f11))
			f11_page();
		break;
	case F11_SET:
		panel_draw();
		rc = privsep_tm_set(f11.session, f11.share, f11.ask, f11.ask ==
		    HELPER_TM_DELETE ? f11.count : 0, err, sizeof(err));
		f11_answer(&f11, asked, rc, err);
		warnx("panel 11: %s", f11.msg);
		f11_sample();
		break;
	case F11_LOOK:
		panel_draw();
		rc = privsep_tm_look(f11.session, f11.share, f11.look_path, err,
		    sizeof(err));
		f11_answer(&f11, HELPER_TM_LOOK, rc, err);
		warnx("panel 11: %s", rc != 0 ? f11.msg : "a look asked");
		f11_sample();
		break;
	case F11_POINT:
		panel_draw();
		rc = privsep_tm_point(f11.session, f11.share, f11.ask,
		    f11.hour, err,
		    sizeof(err));
		f11_answer(&f11, asked != 0 ? asked : f11.ask, rc, err);
		warnx("panel 11: %s", rc != 0 ? f11.msg : "a point asked");
		f11_sample();
		break;
	case F11_MAKE:
		panel_draw();
		rc = privsep_tm_place(f11.session, f11.share, f11.dev,
		    f11.pass, err,
		    sizeof(err));
		f11_answer(&f11, HELPER_TM_PLACE, rc, err);
		warnx("panel 11: %s", f11.msg[0] != '\0' ? f11.msg :
		    "a place asked");
		f11_sample();
		break;
	}
	panel_draw();
}

/*
 * The iconified windows (MOD+Shift+W, doc/design-uniconify-list.md), a
 * panel with no Fn key: the dom0 runs no search program
 * (DOM0_RUNS_NOTHING).  Its rows are uniconify's (win_iconified_each),
 * each the window's session, by the dom0's name for it, then the
 * window's title, the session's words.  The selection is the window's
 * handle, never its place: a window that goes or comes moves the rows,
 * and a real Enter must land on the one chosen.  No handle is 0.
 */
#define PANEL_UNICONIFY	13
#define UN_MAX		256

struct un_rows {
	struct swm_win	*w[UN_MAX];
	int		 n;
};

static unsigned long	un_sel;		/* the window's handle; 0: none */

static void
un_add(struct swm_win *w, void *arg)
{
	struct un_rows	*u = arg;

	if (u->n < UN_MAX)
		u->w[u->n++] = w;
}

/* The rows now, on the focused region: how many. */
static int
un_list(struct un_rows *u)
{
	struct swm_region	*r = wscr.base.r_focus;

	u->n = 0;
	if (r != NULL && r->ws != NULL)
		win_iconified_each(r, un_add, u);
	return (u->n);
}

/* The selected window's row; -1 when it is not in the list. */
static int
un_at(const struct un_rows *u)
{
	int	i;

	for (i = 0; i < u->n; i++)
		if (u->w[i]->handle == un_sel)
			return (i);
	return (-1);
}

/* The first row selected; none, 0. */
static void
un_first(void)
{
	struct un_rows	u;

	un_sel = un_list(&u) > 0 ? u.w[0]->handle : 0;
}

/* The first row drawn: the selection stays in the body. */
static int
un_top(const struct un_rows *u)
{
	int	at = un_at(u);

	return (at >= panel_body ? at - panel_body + 1 : 0);
}

static void
un_line(char *raw, size_t len, int idx)
{
	struct un_rows	 u;
	struct swm_win	*w;
	struct wl_win	*ww;
	int		 i;

	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Enter restores "
		    "it    Esc closes");
		return;
	}
	if (un_list(&u) == 0) {
		if (idx == 1)
			(void)snprintf(raw, len, "  No window is iconified.");
		return;
	}
	if ((i = un_top(&u) + idx - 1) >= u.n)
		return;
	w = u.w[i];
	ww = WL_WIN(w);
	(void)snprintf(raw, len, "%c %-16.16s %s", w->handle == un_sel ?
	    '>' : ' ', wl_win_is_bus(ww) && ww->bus_session != NULL ?
	    bus_session_name(ww->bus_session) : "dom0",
	    w->win_name != NULL ? w->win_name : "(untitled)");
}

static void
un_key(xkb_keysym_t sym, bool real)
{
	struct un_rows	 u;
	struct swm_win	*w;
	int		 n, at;

	/* On a list a real keyboard opened, no client moves or acts. */
	if (panel_real && !real) {
		warnx("panel %d: a client's keyboard does nothing here",
		    PANEL_UNICONIFY);
		return;
	}
	n = un_list(&u);
	at = un_at(&u);
	switch (sym) {
	case XKB_KEY_Up:
		if (n > 0)
			un_sel = u.w[at > 0 ? at - 1 : 0]->handle;
		panel_draw();
		return;
	case XKB_KEY_Down:
		if (n > 0)
			un_sel = u.w[at == -1 ? 0 : at < n - 1 ? at + 1 :
			    n - 1]->handle;
		panel_draw();
		return;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		break;
	default:
		return;
	}
	if (!panel_drawn) {
		warnx("panel %d: not drawn; nothing done", PANEL_UNICONIFY);
		return;
	}
	/* The list changed under the selection (a window went). */
	if (at == -1) {
		warnx("panel %d: the list changed; nothing done",
		    PANEL_UNICONIFY);
		un_first();
		panel_draw();
		return;
	}
	w = u.w[at];
	warnx("panel %d: window %lu restored", PANEL_UNICONIFY, w->handle);
	panel_close();
	uniconify_win(w);
}

/* MOD+Shift+W: the list opens, when a window is iconified. */
void
panel_uniconify(bool real)
{
	struct un_rows	u;

	if (un_list(&u) == 0)
		return;
	panel_toggle(PANEL_UNICONIFY, real);
}

/*
 * F12 settings (doc/design-settings.md): the world's pointer and
 * keyboard, a row each, as in force now (settings_now).  Up and Down
 * select; Left and Right change the row selected, written to the world's
 * record at once and set on every device.  A change takes a
 * real keyboard's key on an F12 a real keyboard opened and drew
 * itself; a program's keys do nothing.
 */
#define F12_SPEED	0
#define F12_PROFILE	1
#define F12_NATURAL	2
#define F12_TAP		3
#define F12_LEFT	4
#define F12_CURSOR	5
#define F12_DELAY	6
#define F12_RATE	7
#define F12_ROWS	8
#define F12_LINES	(1 + F12_ROWS + 2)
#define F12_DELAY_STEP	50	/* ms */
#define F12_RATE_STEP	5	/* keys a second */

static const uint16_t	f12_cursors[] = { 16, 24, 32, 48 };
static int		f12_sel;
static char		f12_msg[PANEL_RAW - 2];	/* a row's, less its indent */

static const char *
f12_on(uint8_t v)
{
	return (v == KEYS_SET_ON ? "on" : "off");
}

static void
f12_line(char *raw, size_t len, int idx)
{
	struct keys_settings	s;
	char			v[64];
	int			row = idx - 1;

	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Left/Right changes "
		    "it, saved at once    Esc closes");
		return;
	}
	if (idx == F12_ROWS + 2) {
		(void)snprintf(raw, len, "  %s", f12_msg[0] != '\0' ? f12_msg :
		    "These are this world's; each world keeps its own.");
		return;
	}
	if (row < 0 || row >= F12_ROWS)
		return;
	settings_now(&s);
	switch (row) {
	case F12_SPEED:
		(void)snprintf(v, sizeof(v), "%+.1f   (-1.0 slow, 1.0 fast)",
		    (s.speed - 11) / 10.0);
		break;
	case F12_PROFILE:
		(void)snprintf(v, sizeof(v), "%s", s.profile == KEYS_SET_FLAT ?
		    "flat" : "adaptive");
		break;
	case F12_NATURAL:
		(void)snprintf(v, sizeof(v), "%s", f12_on(s.natural));
		break;
	case F12_TAP:
		(void)snprintf(v, sizeof(v), "%s", f12_on(s.tap));
		break;
	case F12_LEFT:
		(void)snprintf(v, sizeof(v), "%s", f12_on(s.left));
		break;
	case F12_CURSOR:
		(void)snprintf(v, sizeof(v), "%u px", s.cursor);
		break;
	case F12_DELAY:
		(void)snprintf(v, sizeof(v), "%u ms before a held key repeats",
		    s.delay);
		break;
	default:
		(void)snprintf(v, sizeof(v), "%u keys a second", s.rate);
		break;
	}
	(void)snprintf(raw, len, "%c %-22s %s", row == f12_sel ? '>' : ' ',
	    row == F12_SPEED ? "pointer speed" : row == F12_PROFILE ?
	    "pointer acceleration" : row == F12_NATURAL ?
	    "natural scrolling" : row == F12_TAP ? "tap to click" :
	    row == F12_LEFT ? "left-handed" : row == F12_CURSOR ?
	    "cursor size" : row == F12_DELAY ? "key repeat delay" :
	    "key repeat rate", v);
}

/* The row's value one step on, dir -1 or 1, in its range. */
static void
f12_step(struct keys_settings *s, int row, int dir)
{
	size_t	i, n = sizeof(f12_cursors) / sizeof(f12_cursors[0]);
	int	v;

	switch (row) {
	case F12_SPEED:
		v = s->speed + dir;
		s->speed = (uint8_t)(v < 1 ? 1 : v > KEYS_SET_SPEED_MAX ?
		    KEYS_SET_SPEED_MAX : v);
		break;
	case F12_PROFILE:
		s->profile = s->profile == KEYS_SET_FLAT ? KEYS_SET_ADAPTIVE :
		    KEYS_SET_FLAT;
		break;
	case F12_NATURAL:
		s->natural = s->natural == KEYS_SET_ON ? KEYS_SET_OFF :
		    KEYS_SET_ON;
		break;
	case F12_TAP:
		s->tap = s->tap == KEYS_SET_ON ? KEYS_SET_OFF : KEYS_SET_ON;
		break;
	case F12_LEFT:
		s->left = s->left == KEYS_SET_ON ? KEYS_SET_OFF : KEYS_SET_ON;
		break;
	case F12_CURSOR:
		/* The first size at or past it; down, the one before. */
		for (i = 0; i < n - 1 && f12_cursors[i] < s->cursor; i++)
			;
		if (dir < 0)
			i = i > 0 ? i - 1 : 0;
		else if (f12_cursors[i] == s->cursor && i < n - 1)
			i++;
		s->cursor = f12_cursors[i];
		break;
	case F12_DELAY:
		v = s->delay + dir * F12_DELAY_STEP;
		s->delay = (uint16_t)(v < KEYS_SET_DELAY_MIN ?
		    KEYS_SET_DELAY_MIN : v > KEYS_SET_DELAY_MAX ?
		    KEYS_SET_DELAY_MAX : v);
		break;
	default:
		v = s->rate + dir * F12_RATE_STEP;
		s->rate = (uint8_t)(v < F12_RATE_STEP ? F12_RATE_STEP :
		    v > KEYS_SET_RATE_MAX ? KEYS_SET_RATE_MAX : v);
		break;
	}
}

static void
f12_key(xkb_keysym_t sym, enum key_trust key)
{
	struct keys_settings	s;
	char			err[HELPER_ERR_MAX + 1];
	int			dir;

	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 12: a client's keyboard cannot use F12");
		return;
	}
	switch (sym) {
	case XKB_KEY_Up:
		if (f12_sel > 0)
			f12_sel--;
		panel_draw();
		return;
	case XKB_KEY_Down:
		if (f12_sel < F12_ROWS - 1)
			f12_sel++;
		panel_draw();
		return;
	case XKB_KEY_Left:
		dir = -1;
		break;
	case XKB_KEY_Right:
		dir = 1;
		break;
	default:
		return;
	}
	if (!panel_may_act(key, KEY_REAL, panel_real, panel_drawn)) {
		warnx("panel 12: a client's keyboard cannot change a setting");
		return;
	}
	/* Saved, the row shows its new value; not, it says why. */
	settings_now(&s);
	f12_step(&s, f12_sel, dir);
	f12_msg[0] = '\0';
	if (settings_set(&s, err, sizeof(err)) != 0) {
		warnx("panel 12: not saved: %s", err);
		(void)snprintf(f12_msg, sizeof(f12_msg), "Not saved: %.*s",
		    (int)(sizeof(f12_msg) - sizeof("Not saved: ")), err);
	}
	panel_draw();
}

/* Line idx of panel n into raw; "" for none. */
static void
panel_words(char *raw, size_t len, int n, int idx)
{
	raw[0] = '\0';
	switch (n) {
	case 1:
		f1_line(raw, len, idx);
		break;
	case 2:
		if (f2_open[0] != '\0')
			f2_detail_line(raw, len, idx);
		else
			f2_line(raw, len, idx);
		break;
	case 3:
		f3_line(raw, len, idx);
		break;
	case 4:
		f4_line(raw, len, idx);
		break;
	case 5:
		f5_line(raw, len, idx);
		break;
	case 6:
		if (f6_open[0] != '\0')
			f6_detail_line(raw, len, idx);
		else
			f6_line(raw, len, idx);
		break;
	case 7:
		f7_line(raw, len, idx);
		break;
	case 8:
		f8_line(raw, len, idx);
		break;
	case 10:
		f10_line(raw, len, idx);
		break;
	case 11:
		f11_line(&f11, time(NULL), idx, raw, len);
		break;
	case 12:
		f12_line(raw, len, idx);
		break;
	case 9:
		f9_line(raw, len, idx);
		break;
	case PANEL_UNICONIFY:
		un_line(raw, len, idx);
		break;
	default:
		break;
	}
}

/* The output the panel is drawn on: the focused region's. */
static struct wlr_output *
panel_where(void)
{
	struct swm_region	*r = wscr.base.r_focus;

	if (r == NULL)
		r = TAILQ_FIRST(&wscr.base.rl);
	return (r != NULL ? WL_REGION(r)->output : NULL);
}

static void
panel_output_destroy_handler(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	panel_close();
}

static void
panel_watch(struct wlr_output *o)
{
	if (panel_output == o)
		return;
	if (panel_output != NULL)
		wl_list_remove(&panel_output_destroy.link);
	panel_output = o;
	if (o != NULL) {
		panel_output_destroy.notify = panel_output_destroy_handler;
		wl_signal_add(&o->events.destroy, &panel_output_destroy);
	}
}

/* The panel's grid on its output: cells of cw x lh drawn k times over. */
struct panel_grid {
	int	cw, lh, k;
	int	cols, rows;
	int	px, py;		/* the grid's corner, centred on the output */
};

/*
 * Words at cell (row, col), w cells wide, fg on bg: rendered once at the
 * bar font's size and drawn k times that, nearest-neighbour, so a bitmap
 * font stays sharp.  Through safe_text, markup off.  0, or -1 when
 * nothing was drawn.
 */
static int
panel_put(const struct panel_grid *g, int row, int col, int w,
    const char *raw, uint32_t fg, uint32_t bg)
{
	struct wlr_scene_buffer	*sb;
	struct wlr_buffer	*buf;
	char			 esc[PANEL_ESC], text[PANEL_TEXT];

	if (col >= g->cols || w < 1)
		return (-1);
	if (col + w > g->cols)
		w = g->cols - col;
	(void)safe_text(esc, sizeof(esc), raw);
	(void)snprintf(text, sizeof(text), "+@stp;%s", esc);
	if ((buf = bar_text_buffer(text, w * g->cw, g->lh, 0, fg, bg)) == NULL)
		return (-1);
	sb = wlr_scene_buffer_create(sheet, buf);
	wlr_buffer_drop(buf);
	if (sb == NULL)
		return (-1);
	wlr_scene_buffer_set_dest_size(sb, w * g->cw * g->k, g->lh * g->k);
	wlr_scene_buffer_set_filter_mode(sb, WLR_SCALE_FILTER_NEAREST);
	wlr_scene_node_set_position(&sb->node, g->px + col * g->cw * g->k,
	    g->py + row * g->lh * g->k);
	return (0);
}

/*
 * A panel that scrolls marks, where the eye is, that it has more: at
 * the body's foot, on the border, right.
 */
static void
panel_more(const struct panel_grid *g, bool above, bool below)
{
	char	raw[32];
	int	w;

	if (!above && !below)
		return;
	(void)snprintf(raw, sizeof(raw), " more %s%s%s ", above ? "above" :
	    "", above && below ? " and " : "", below ? "below" : "");
	w = (int)strlen(raw);
	if (g->rows < 3 || g->cols - 3 - w < 0)
		return;
	(void)panel_put(g, g->rows - 2, g->cols - 3 - w, w, raw, PANEL_GREEN,
	    PANEL_BLACK);
}

/* Tab i into buf, its width: named but at fit 2, where only the open one is. */
static int
panel_tab(char *buf, size_t len, int i, int fit)
{
	if (fit < 2 || i == panel_open)
		(void)snprintf(buf, len, " F%d %s ", i, panel_name[i]);
	else
		(void)snprintf(buf, len, " F%d ", i);
	return ((int)strlen(buf));
}

/* A green line of the frame. */
static void
panel_rect(int x, int y, int w, int h, const float color[4])
{
	struct wlr_scene_rect	*r;

	if ((r = wlr_scene_rect_create(sheet, w, h, color)) != NULL)
		wlr_scene_node_set_position(&r->node, x, y);
}

/*
 * A graph in row, from col for at most PANEL_HIST cells to the border:
 * one bar a sample, the newest on the right, three quarters of a row
 * high at max, a sample of 0 a tick, one not read (F2_NONE) a gap, over
 * a dim axis.  Rects, not glyphs: safe_text lets no byte past ASCII by.
 */
static void
panel_graph(const struct panel_grid *g, int row, int col, const int *hist,
    int n, int max, const float fg[4], const float dim[4])
{
	int	cells, w, h, hh, x0, x, bw, base, i, lead;

	cells = g->cols - 4 - col;
	if (cells > PANEL_HIST)
		cells = PANEL_HIST;
	if (cells < 4 || max < 1 || n < 1)
		return;
	w = cells * g->cw * g->k;
	hh = g->lh * g->k * 3 / 4;
	if (hh < 2)
		hh = 2;
	x0 = g->px + col * g->cw * g->k;
	base = g->py + row * g->lh * g->k + (g->lh * g->k + hh) / 2;
	panel_rect(x0, base, w, 1, dim);
	lead = PANEL_HIST - n;
	for (i = 0; i < n; i++) {
		if (hist[i] == F2_NONE)
			continue;
		x = x0 + (lead + i) * w / PANEL_HIST;
		bw = x0 + (lead + i + 1) * w / PANEL_HIST - x - 1;
		if (bw < 1)
			bw = 1;
		h = (int)((long long)(hist[i] < max ? hist[i] : max) * hh / max);
		if (h < g->k)
			h = g->k;
		panel_rect(x, base - h, bw, h, fg);
	}
}

/*
 * The open panel's graphs, beside its words: F2's cpu for each session
 * that is up, its scale one cpu or the most the window saw; F5's
 * traffic; F6's reads and writes; F8's cpu, its temperature, and its
 * memory as a bar, used then cache, dim.
 */
static void
panel_graphs(const struct panel_grid *g, const float fg[4],
    const float dim[4])
{
	int	j, i, k, max, r, cells, x0, w, used, cache, hh, y;
	int	sum[PANEL_HIST], bx, bw, bh, busy;

	if (panel_open == 2)
		for (j = 0; j < f2_n; j++) {
			/* Its line, 2 + j; opened, line 2, one row apart. */
			r = f2_open[0] != '\0' ? 6 : 5 + (1 + j) * 2;
			if (!f2[j].up || r > g->rows - 3 || (f2_open[0] != '\0' &&
			    strcmp(f2[j].name, f2_open) != 0))
				continue;
			for (i = 0, max = 1000; i < f2[j].nhist; i++)
				if (f2[j].hist[i] > max)
					max = f2[j].hist[i];
			panel_graph(g, r, f2_open[0] != '\0' ? 20 :
			    F2_GRAPH_COL, f2[j].hist, f2[j].nhist, max, fg,
			    dim);
		}
	/* The GPU's engines, on their rows of the list; the scale 100 %. */
	if (panel_open == 2 && f2_open[0] == '\0')
		for (j = 0; j < (int)f2g_now.neng; j++) {
			r = 5 + (F2_GPU_LINE + 1 + j - 1) * 2;
			if (r > g->rows - 3)
				break;
			panel_graph(g, r, F2_GRAPH_COL, f2g_hist[j],
			    f2g_nhist[j], 1000, fg, dim);
		}
	/*
	 * F6's: a disk's reads and writes together on its row of the list,
	 * apart on its own lines opened; the scale 1 MiB/s or the most the
	 * window saw.
	 */
	if (panel_open == 6)
		for (j = 0; j < f6_n; j++) {
			if (f6_open[0] != '\0' &&
			    strcmp(f6[j].name, f6_open) != 0)
				continue;
			for (i = 0, max = F6_RATE_MIN; i < f6[j].nhist; i++) {
				sum[i] = f6[j].rd_hist[i] == F2_NONE ?
				    F2_NONE : f6[j].rd_hist[i] +
				    f6[j].wr_hist[i];
				if (f6_open[0] != '\0') {
					if (f6[j].rd_hist[i] > max)
						max = f6[j].rd_hist[i];
					if (f6[j].wr_hist[i] > max)
						max = f6[j].wr_hist[i];
				} else if (sum[i] > max)
					max = sum[i];
			}
			if (f6_open[0] != '\0' && 7 <= g->rows - 3) {
				panel_graph(g, 6, F6_DGRAPH_COL, f6[j].rd_hist,
				    f6[j].nhist, max, fg, dim);
				panel_graph(g, 7, F6_DGRAPH_COL, f6[j].wr_hist,
				    f6[j].nhist, max, fg, dim);
			} else if (f6_open[0] == '\0' &&
			    (r = 6 + j) <= g->rows - 3)
				panel_graph(g, r, F6_GRAPH_COL, sum,
				    f6[j].nhist, max, fg, dim);
		}
	/*
	 * F5's: each top row's rx and tx together, F6's scale, on its line
	 * (panel_net_at), one row apart, while the monitor answered.
	 */
	if (panel_open == 5 && f5_ok)
		for (k = f5_top_first() + 1; k <= panel_body; k++) {
			const struct f5_ring	*f;

			if (panel_net_at(k, f5_top_first(), panel_body,
			    f5_nrow, &j) != PANEL_NET_ROW)
				continue;
			f = &f5_ring[f5_tag[j]];
			for (i = 0, max = F6_RATE_MIN; i < f->n; i++) {
				sum[i] = f->rx[i] == F2_NONE ||
				    f->tx[i] == F2_NONE ? F2_NONE :
				    f->rx[i] > INT_MAX - f->tx[i] ? INT_MAX :
				    f->rx[i] + f->tx[i];
				if (sum[i] > max)
					max = sum[i];
			}
			if ((r = 4 + k) <= g->rows - 3)
				panel_graph(g, r, PANEL_NET_GRAPH_COL, sum,
				    f->n, max, fg, dim);
		}
	if (panel_open != 8)
		return;
	panel_graph(g, 7, F8_GRAPH_COL, f8_cpu_hist, f8_ncpu, 1000, fg, dim);
	if (f8_temp_path[0] != '\0')
		panel_graph(g, 9, F8_GRAPH_COL, f8_temp_hist, f8_ntemp,
		    F8_TEMP_MAX, fg, dim);
	cells = g->cols - 4 - F8_BAR_COL;
	if (cells > PANEL_HIST)
		cells = PANEL_HIST;
	w = cells * g->cw * g->k;
	x0 = g->px + F8_BAR_COL * g->cw * g->k;
	/*
	 * Line 8, row 19: a bar a core, three quarters of a row high at all
	 * its time busy, a tick when idle, over a dim axis, as a graph's.
	 */
	if (cells >= 4 && f8_ncore > 0 && 19 <= g->rows - 3) {
		hh = g->lh * g->k * 3 / 4;
		y = g->py + 19 * g->lh * g->k + (g->lh * g->k + hh) / 2;
		panel_rect(x0, y, w, 1, dim);
		for (j = 0; j < f8_ncore; j++) {
			if (f8_core_now[j] == F2_NONE)
				continue;
			bx = x0 + j * w / f8_ncore;
			bw = x0 + (j + 1) * w / f8_ncore - bx - g->k;
			busy = f8_core_now[j] < 0 ? 0 : f8_core_now[j] > 1000 ?
			    1000 : f8_core_now[j];
			bh = busy * hh / 1000;
			if (bh < g->k)
				bh = g->k;
			panel_rect(bx, y - bh, bw < 1 ? 1 : bw, bh, fg);
		}
	}
	/* Line 5, row 13: the memory. */
	if (cells < 4 || f8_mem < 1 || f8_avail == F2_NONE || 13 > g->rows - 3)
		return;
	hh = g->lh * g->k / 2;
	y = g->py + 13 * g->lh * g->k + (g->lh * g->k - hh) / 2;
	used = (int)((long long)w * (f8_mem - f8_avail) / f8_mem);
	cache = f8_cache == F2_NONE ? 0 :
	    (int)((long long)w * f8_cache / f8_mem);
	if (used + cache > w)
		cache = w - used;
	panel_rect(x0, y + hh, w, 1, dim);
	if (used > 0)
		panel_rect(x0, y, used, hh, fg);
	if (cache > 0)
		panel_rect(x0 + used, y, cache, hh, dim);
}

/*
 * Draw the open panel over its whole output: a black
 * cover; a grid of the bar font's cells scaled to the output; the title
 * bar, inverse, with the panel's name, the alerts waiting, the world and
 * the clock; the tabs F1..F12; a border round the body; the panel's lines
 * inside it and its keys on the hint line at the foot.  Every line goes
 * through safe_text, drawn with markup off.  Drawn anew on open, on a
 * layout change, and once a second while open, for the clock.
 */
static void
panel_draw(void)
{
	struct panel_grid	 g;
	struct wlr_output	*o;
	struct wlr_box		 box;
	struct tm		 tm;
	time_t			 now;
	char			 raw[PANEL_RAW], left[PANEL_RAW], right[PANEL_RAW];
	char			 tab[32], host[256], clock[32];
	float			 green[4], black[4], dim[4];
	int			 i, c, r, n, w, t, fit, x0, x1, y0, y1, nl, step, skip;

	if (sheet != NULL)
		wlr_scene_node_destroy(&sheet->node);
	sheet = NULL;
	panel_drawn = false;
	if (panel_tree == NULL || panel_open == PANEL_NONE ||
	    (o = panel_where()) == NULL) {
		panel_watch(NULL);
		return;
	}
	panel_watch(o);
	wlr_output_layout_get_box(output_layout, o, &box);
	if (box.width <= 0 || box.height <= 0 ||
	    (sheet = wlr_scene_tree_create(panel_tree)) == NULL)
		return;
	wlr_scene_node_set_position(&sheet->node, box.x, box.y);
	argb_to_float(PANEL_GREEN, green);
	argb_to_float(PANEL_BLACK, black);
	argb_to_float(PANEL_DIM, dim);
	(void)wlr_scene_rect_create(sheet, box.width, box.height, black);
	if (!bar_font_ready())
		return;

	/*
	 * The grid: a cell is the bar font's, drawn k times its size, k
	 * the most that keeps PANEL_ROWS rows and PANEL_COLS columns on
	 * the output; the grid then takes as many as the output holds.
	 */
	g.cw = bar_text_width("M");
	g.lh = bar_font_height();
	if (g.cw < 1 || g.lh < 1)
		return;
	g.k = box.height / (PANEL_ROWS * g.lh);
	if (g.k < 1)
		g.k = 1;
	while (g.k > 1 && box.width / (g.cw * g.k) < PANEL_COLS)
		g.k--;
	g.cols = box.width / (g.cw * g.k);
	g.rows = box.height / (g.lh * g.k);
	g.px = (box.width - g.cols * g.cw * g.k) / 2;
	g.py = (box.height - g.rows * g.lh * g.k) / 2;
	if (g.cols < 8 || g.rows < 8)
		return;

	/* The title bar, inverse: the panel on the left; right, the rest. */
	if (panel_open == PANEL_UNICONIFY)
		(void)snprintf(left, sizeof(left), " scrotwmos   MOD+Shift+W "
		    "iconified");
	else
		(void)snprintf(left, sizeof(left), " scrotwmos   MOD+F%d %s",
		    panel_open, panel_open >= 1 && panel_open <= PANEL_LAST ?
		    panel_name[panel_open] : "");
	host[0] = '\0';
	if (gethostname(host, sizeof(host)) != 0)
		host[0] = '\0';
	host[sizeof(host) - 1] = '\0';
	now = time(NULL);
	clock[0] = '\0';
	if (localtime_r(&now, &tm) != NULL)
		(void)strftime(clock, sizeof(clock), "%H:%M:%S %Z", &tm);
	n = guru_waiting();
	(void)snprintf(right, sizeof(right), "%d alert%s waiting   world %.64s   "
	    "%s ", n, n == 1 ? "" : "s", host, clock);
	(void)panel_put(&g, 0, 0, g.cols, "", PANEL_BLACK, PANEL_GREEN);
	(void)panel_put(&g, 0, 0, g.cols / 2, left, PANEL_BLACK,
	    PANEL_GREEN);
	w = (int)strlen(right);
	if (w < g.cols / 2)
		(void)panel_put(&g, 0, g.cols - w, w, right, PANEL_BLACK,
		    PANEL_GREEN);

	/*
	 * The tabs: F1..F12, the open one inverse.  A space apart while they
	 * fit the grid; else none; else only the open one named.
	 */
	for (fit = 0; fit < 2; fit++) {
		for (i = 1, c = 2; i <= PANEL_LAST; i++)
			c += panel_tab(tab, sizeof(tab), i, fit) + (fit == 0);
		if (c <= g.cols)
			break;
	}
	for (i = 1, c = 2; i <= PANEL_LAST && c < g.cols; i++) {
		w = panel_tab(tab, sizeof(tab), i, fit);
		(void)panel_put(&g, 2, c, w, tab,
		    i == panel_open ? PANEL_BLACK : PANEL_DIM,
		    i == panel_open ? PANEL_GREEN : PANEL_BLACK);
		c += w + (fit == 0);
	}

	/* The border round the body, a line through its cells' middles. */
	t = g.k > 1 ? g.k : 1;
	x0 = g.px + g.cw * g.k / 2;
	x1 = g.px + (g.cols - 1) * g.cw * g.k + g.cw * g.k / 2;
	y0 = g.py + 3 * g.lh * g.k + g.lh * g.k / 2;
	y1 = g.py + (g.rows - 2) * g.lh * g.k + g.lh * g.k / 2;
	panel_rect(x0, y0, x1 - x0 + t, t, green);
	panel_rect(x0, y1, x1 - x0 + t, t, green);
	panel_rect(x0, y0, t, y1 - y0 + t, green);
	panel_rect(x1, y0, t, y1 - y0 + t, green);

	/*
	 * The body: the panel's lines from row 5 to g.rows - 3, two rows
	 * apart (F3, a log, one; F8's firmware one); its line 0, its keys, on the hint line
	 * at the foot.  F1 and F9 page by the body's height, F3 asks for
	 * more than it holds and draws the newest that fit; what each
	 * scrolls to is marked at the body's foot.
	 */
	panel_body = g.rows - PANEL_EDGE;	/* g.rows >= 8 here */
	panel_width = g.cols - 6;
	nl = panel_open == 1 || panel_open == 9 ||
	    panel_open == PANEL_UNICONIFY ? 1 + panel_body :
	    panel_open == 3 ? F3_LINES :
	    panel_open == 4 ? F4_LINES :
	    panel_open == 2 ? (f2_open[0] != '\0' ? F2_DLINES : F2_LINES) :
	    panel_open == 6 ? (f6_open[0] != '\0' ? F6_DLINES : F6_LINES) :
	    panel_open == 7 ? F7_LINES : panel_open == 8 ? F8_LINES :
	    panel_open == 11 ? F11_LINES :
	    panel_open == 12 ? F12_LINES : panel_open == 5 ? F5_LINES :
	    PANEL_LINES;
	step = panel_open == 1 || panel_open == 3 || panel_open == 4 ||
	    panel_open == 5 ||
	    (panel_open == 2 && f2_open[0] != '\0') ||
	    panel_open == 6 || panel_open == 7 || panel_open == 9 ||
	    panel_open == 11 || panel_open == PANEL_UNICONIFY ? 1 : 2;
	skip = panel_open == 3 && f3_ok ? (int)(f3.n - f3_shown()) : 0;
	for (i = 0; i < nl - skip; i++) {
		panel_words(raw, sizeof(raw), panel_open, i == 0 ? 0 : i + skip);
		if (raw[0] == '\0')
			continue;
		r = i == 0 ? g.rows - 1 : 5 + (i - 1) * step;
		if (panel_open == 8 && i > F8_FW_LINE)	/* the firmware's */
			r = 5 + (F8_FW_LINE - 1) * step + i - F8_FW_LINE;
		if (r > g.rows - 3 && i != 0)
			break;
		if (panel_put(&g, r, i == 0 ? 2 : 3, g.cols - 6, raw,
		    i == 0 ? PANEL_DIM : PANEL_GREEN, PANEL_BLACK) == 0)
			panel_drawn = true;
	}
	if (panel_open == 3 && f3_ok)
		panel_more(&g, f3_back + f3_shown() < f3.total, f3_back > 0);
	else if (panel_open == 9)
		panel_more(&g, f9_top > 0,
		    f9_top + f9_rows() < f9_len());
	else if (panel_open == 1 && f1_sel != F1_ABOUT)
		panel_more(&g, f1_top > 0, f1_top + f1_rows() < f1_text_len());
	else if (panel_open == PANEL_UNICONIFY) {
		struct un_rows	u;
		int		top;

		(void)un_list(&u);
		top = un_top(&u);
		panel_more(&g, top > 0, top + panel_body < u.n);
	}
	panel_graphs(&g, green, dim);
}

bool
panel_shown(void)
{
	return (panel_open != PANEL_NONE);
}

/*
 * A panel is open, drawn over o; or the end is, over every output: the
 * scene draws it then, never the screen.
 */
bool
panel_on(struct wlr_output *o)
{
#ifdef SWM_DOM0
	if (eye_t0 != 0)
		return (true);
#endif
	return (panel_open != PANEL_NONE && panel_output == o);
}

/*
 * The graphs' rings are filled from the start on the dom0 build, so a
 * panel opened has its last minute; elsewhere only while one is open.
 */
#ifdef SWM_DOM0
#define PANEL_RINGS	true
#else
#define PANEL_RINGS	false
#endif

/*
 * Once a second: F2's rows and F6's and F8's rings sampled, onto the
 * graphs; while a panel is open, F3, F5, F6's images and F8 sampled
 * again, and the panel drawn again, for the title bar's clock.
 */
static int
f2_tick(void *data)
{
	(void)data;
	f2_sample();
	f6_ring();
	f8_ring();
	if (panel_open == 2)
		f2_gpu_sample();
	if (panel_open == 2 && f2_open[0] != '\0')
		f2_proc_sample();
	if (panel_open == 3 && f3_end == 0 && f3_boot == 0)
		f3_sample();	/* scrolled back, or a boot before: held */
	else if (panel_open == 6)
		f6_images();
	else if (panel_open == 5)
		f5_sample();
	else if (panel_open == 7 && session_now_ms() < f7_scan_until)
		f7_sample();	/* the scan's devices, as they come */
	else if (panel_open == 8)
		f8_sample();
	else if (panel_open == 11 && f11.ask == 0)
		f11_sample();	/* a question's count held */
	if (panel_open != PANEL_NONE)
		panel_draw();
	if (f2_timer != NULL && (panel_open != PANEL_NONE || PANEL_RINGS))
		(void)wl_event_source_timer_update(f2_timer, F2_TICK_MS);
	return (0);
}

static void
f2_arm(bool on)
{
	/* The rings' tick keeps its own second: an open never resets it. */
	if (PANEL_RINGS && f2_timer != NULL)
		return;
	on = on || PANEL_RINGS;
	if (on && f2_timer == NULL)
		f2_timer = wl_event_loop_add_timer(
		    wl_display_get_event_loop(wl_dpy), f2_tick, NULL);
	if (f2_timer != NULL)
		(void)wl_event_source_timer_update(f2_timer,
		    on ? F2_TICK_MS : 0);
}

/*
 * A key on F2: Up and Down select a session; Delete asks to end it and y
 * ends it, the existing DESTROY, only when a real keyboard opened the
 * panel and pressed both.  Enter ends nothing: it is the
 * key a person presses for "done".
 */
static void
f2_key(xkb_keysym_t sym, enum key_trust key)
{
	/* On an F2 a real keyboard opened, no client moves the selection. */
	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 2: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	/*
	 * Asked: y ends the session named when Delete asked, any other key
	 * keeps it.  The question and its answer are a real keyboard's on
	 * a drawn F2 a real keyboard opened.
	 */
	if (f2_ask[0] != '\0') {
		if (sym == XKB_KEY_y && panel_may_act(key, KEY_REAL,
		    panel_real, panel_drawn)) {
			warnx("panel 2: ending session %s", f2_ask);
			(void)session_bus_end(f2_ask);
			f2_ask[0] = '\0';
			f2_sample();
		} else {
			warnx("panel 2: session %s kept", f2_ask);
			f2_ask[0] = '\0';
		}
		panel_draw();
		return;
	}
	/* Opened on a session: Up and Down move through its processes. */
	if (f2_open[0] != '\0') {
		if (sym == XKB_KEY_Up && f2p_sel > 0)
			f2p_sel--;
		else if (sym == XKB_KEY_Down && f2p_sel < f2p_n - 1)
			f2p_sel++;
		else
			return;
		panel_draw();
		return;
	}
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (f2_n == 0)
			return;
		(void)strlcpy(f2_open, f2[f2_sel].name, sizeof(f2_open));
		warnx("panel 2: opening session %s", f2_open);
		f2p_n = f2p_sel = 0;
		f2p_ms = session_now_ms();
		f2_proc_sample();
		break;
	case XKB_KEY_Up:
		if (f2_sel > 0)
			f2_sel--;
		break;
	case XKB_KEY_Down:
		if (f2_sel < f2_n - 1)
			f2_sel++;
		break;
	case XKB_KEY_Delete:
	case XKB_KEY_KP_Delete:
		if (key == KEY_PROGRAM || !panel_real) {
			warnx("panel 2: a client's keyboard cannot end a "
			    "session");
			return;
		}
		if (!panel_drawn) {
			warnx("panel 2: not drawn; nothing ended");
			return;
		}
		if (f2_n == 0 || !f2[f2_sel].up) {
			warnx("panel 2: nothing running to end");
			return;
		}
		(void)strlcpy(f2_ask, f2[f2_sel].name, sizeof(f2_ask));
		warnx("panel 2: asking to end session %s", f2_ask);
		break;
	default:
		return;
	}
	panel_draw();
}

/*
 * A key on F6: Up and Down select a disk and Enter opens it, a real
 * keyboard's only on an F6 a real keyboard opened, as F2's.  Opened, no
 * key but Esc (panel_key).
 */
static void
f6_key(xkb_keysym_t sym, bool real)
{
	if (panel_real && !real) {
		warnx("panel 6: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	if (f6_open[0] != '\0')
		return;
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (f6_n == 0)
			return;
		(void)strlcpy(f6_open, f6[f6_sel].name, sizeof(f6_open));
		warnx("panel 6: opening disk %s", f6_open);
		f6_parts(f6_open);
		break;
	case XKB_KEY_Up:
		if (f6_sel > 0)
			f6_sel--;
		break;
	case XKB_KEY_Down:
		if (f6_sel < f6_n - 1)
			f6_sel++;
		break;
	default:
		return;
	}
	panel_draw();
}

/*
 * A key on F7, a real keyboard's only on an F7 a real
 * keyboard opened: Up and Down mark a USB device; d removes the one
 * marked if it has its driver,
 * shown removed until a scan.  r scans -- the monitor opens its window,
 * refused with allow_hotplug=1 or off the appliance -- and while it
 * lasts Enter accepts a waiting device marked.
 */
static void
f7_key(xkb_keysym_t sym, bool real)
{
	uint64_t	now = session_now_ms();
	uint32_t	id = 0;

	if (!real || !panel_real) {
		warnx("panel 7: a client's keyboard cannot scan, accept or "
		    "remove");
		return;
	}
	if (f7_sel < f7u_n)
		id = (f7u[f7_sel].vid & 0xffff) << 16 |
		    (f7u[f7_sel].pid & 0xffff);
	switch (sym) {
	case XKB_KEY_r:
		if (privsep_device("", HELPER_DEVICE_SCAN, 0) != 0) {
			warnx("panel 7: the monitor refused the scan");
			return;
		}
		warnx("panel 7: scanning for %d s", F7_SCAN_MS / 1000);
		f7_scan_until = now + F7_SCAN_MS;
		f7_ngone = 0;		/* a rescan brings them back */
		f7_sel = 0;
		f7_mark[0] = '\0';
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (now >= f7_scan_until || f7_sel >= f7u_wait)
			return;
		/* The id drawn: the monitor refuses another at the port. */
		warnx("panel 7: usb %s %04x:%04x: %s", f7u[f7_sel].port,
		    id >> 16, id & 0xffff, privsep_device(f7u[f7_sel].port,
		    HELPER_DEVICE_ACCEPT, id) == 0 ? "accepted" :
		    "the monitor refused it");
		break;
	case XKB_KEY_d:
		if (f7_sel < f7u_wait || f7_sel >= f7u_n)
			return;
		if (privsep_device(f7u[f7_sel].port, HELPER_DEVICE_REMOVE,
		    id) != 0) {
			warnx("panel 7: usb %s %04x:%04x: the monitor refused "
			    "it", f7u[f7_sel].port, id >> 16, id & 0xffff);
			return;
		}
		warnx("panel 7: usb %s %04x:%04x: removed", f7u[f7_sel].port,
		    id >> 16, id & 0xffff);
		if (f7_ngone < F7_USBS)
			(void)strlcpy(f7_gone[f7_ngone++], f7u[f7_sel].port,
			    sizeof(f7_gone[0]));
		break;
	case XKB_KEY_Up:
		if (f7_sel == 0)
			return;
		f7_sel--;
		(void)strlcpy(f7_mark, f7u[f7_sel].port, sizeof(f7_mark));
		break;
	case XKB_KEY_Down:
		if (f7_sel >= f7u_n - 1)
			return;
		f7_sel++;
		(void)strlcpy(f7_mark, f7u[f7_sel].port, sizeof(f7_mark));
		break;
	default:
		return;
	}
	f7_sample();
	panel_draw();
}

/* A scan ended by Esc or F7 closing: the monitor's window with it. */
static void
f7_scan_end(void)
{
	if (session_now_ms() < f7_scan_until &&
	    privsep_device("", HELPER_DEVICE_END, 0) != 0)
		warnx("panel 7: the monitor did not end the scan");
	f7_scan_until = 0;
}

/* What a panel held, dropped as it closes or another takes its place. */
static void
panel_drop(void)
{
	f2_arm(false);
	f2_gpu_end();		/* the GPU's PMU events, the monitor's */
	f2_ask[0] = '\0';	/* a question dies with its panel */
	f2_open[0] = '\0';	/* and a session opened, the list next */
	f6_open[0] = '\0';	/* a disk too */
	f11_reset(&f11);	/* and F11's question, its password */
	f5_type_end();		/* and a Wi-Fi passphrase half typed */
	f7_scan_end();		/* and a scan, the monitor's window with it */
}

static void
panel_close(void)
{
	if (panel_open == PANEL_NONE)
		return;
	warnx("panel %d: closed", panel_open);
	panel_drop();
	panel_open = PANEL_NONE;
	panel_draw();
	/* Refused while the lock or a dead end still has it. */
	seat_give_back();
}

#ifdef SWM_DOM0
/*
 * The end: F10's power off and reboot, and the power key (action_poweroff,
 * action_reboot).  Every session is told to stop at once and the loop runs
 * on while they do, so the end is drawn: black, and on each output a red
 * eye that pulses.  When the last session is gone (one beat at least), or
 * at EYE_WAIT_MS, as long as one session's destroy would wait, it flashes
 * bright and goes dark, and the loop ends.  The teardown then finds no
 * session left to wait for, or ends the ones that did not stop at once.
 * No timer, no eye: the loop ends at once, as before.
 */
#define EYE_TICK_MS	33		/* a frame */
#define EYE_BEAT_MS	1400		/* one pulse */
#define EYE_FLASH_MS	500		/* bright, then dark */
#define EYE_WAIT_MS	19000		/* BUS_DESTROY_TIMEOUT_MS */
#define EYE_PX		128		/* drawn so, scaled up */
#define EYE_OUTS	8

static struct wl_event_source	*eye_timer;
static struct wlr_scene_buffer	*eye_sb[EYE_OUTS];
static int			 eye_n;
static uint64_t			 eye_flash;	/* 0: not yet */

static uint32_t
eye_c8(float v)
{
	return (v <= 0.0f ? 0 : v >= 1.0f ? 255 : (uint32_t)(v * 255.0f));
}

/*
 * One frame: a red glow around a hot centre, at brightness a (its pulse
 * tops at 1, a flash goes past it), and white, the flash's, mixed in.
 */
static void
eye_draw(float a, float white)
{
	struct wlr_buffer	*buf;
	uint32_t		*px;
	float			 dx, dy, d2, glow, core;
	int			 i, x, y;

	if (eye_n == 0)
		return;
	buf = bar_pixels(EYE_PX, EYE_PX, &px);
	for (y = 0; y < EYE_PX; y++)
		for (x = 0; x < EYE_PX; x++) {
			dx = (x + 0.5f) / (EYE_PX / 2.0f) - 1.0f;
			dy = (y + 0.5f) / (EYE_PX / 2.0f) - 1.0f;
			d2 = dx * dx + dy * dy;
			glow = expf(-d2 * 9.0f);
			core = expf(-d2 * 90.0f);
			px[y * EYE_PX + x] = 0xff000000u |
			    eye_c8(a * (0.85f * glow + core)) << 16 |
			    eye_c8(a * (0.55f * core + white * glow)) << 8 |
			    eye_c8(a * (0.45f * core + white * glow));
		}
	for (i = 0; i < eye_n; i++)
		wlr_scene_buffer_set_buffer(eye_sb[i], buf);
	wlr_buffer_drop(buf);
}

static int
eye_tick(void *data)
{
	uint64_t	now = session_now_ms(), t = now - eye_t0;
	float		f, s;
	int		left = session_bus_left();

	(void)data;
	if (eye_flash == 0 && ((left == 0 && t >= EYE_BEAT_MS) ||
	    t >= EYE_WAIT_MS)) {
		if (left > 0) {
			warnx("the end: %d session(s) not stopped, ended",
			    left);
			session_bus_hurry();
		}
		eye_flash = now;
	}
	if (eye_flash == 0) {
		s = sinf((float)M_PI * (float)t / EYE_BEAT_MS);
		eye_draw(0.35f + 0.65f * s * s, 0.0f);
	} else if ((f = (float)(now - eye_flash) / EYE_FLASH_MS) < 0.3f)
		eye_draw(1.0f + 2.0f * f / 0.3f, f / 0.3f);
	else if (f < 1.0f)
		eye_draw(3.0f * (1.0f - f) / 0.7f, (1.0f - f) / 0.7f);
	else {
		eye_draw(0.0f, 0.0f);
		wl_display_terminate(wl_dpy);
		return (0);
	}
	wl_event_source_timer_update(eye_timer, EYE_TICK_MS);
	return (0);
}

void
panel_the_end(void)
{
	struct wlr_output_layout_output	*lo;
	struct wlr_scene_tree		*tree = NULL;
	struct wlr_scene_rect		*r;
	struct wlr_box			 box;
	float				 black[4];
	int				 side;

	panel_close();
	session_bus_stop_all();
	warnx("the end: %d session(s) told to stop", session_bus_left());
	argb_to_float(PANEL_BLACK, black);
	if (panel_tree != NULL)
		tree = wlr_scene_tree_create(panel_tree);
	wl_list_for_each(lo, &output_layout->outputs, link) {
		wlr_output_layout_get_box(output_layout, lo->output, &box);
		if (tree == NULL || eye_n == EYE_OUTS || box.width <= 0 ||
		    box.height <= 0)
			continue;
		if ((r = wlr_scene_rect_create(tree, box.width, box.height,
		    black)) != NULL)
			wlr_scene_node_set_position(&r->node, box.x, box.y);
		if ((eye_sb[eye_n] = wlr_scene_buffer_create(tree, NULL)) ==
		    NULL)
			continue;
		side = (box.width < box.height ? box.width : box.height) / 2;
		wlr_scene_buffer_set_dest_size(eye_sb[eye_n], side, side);
		wlr_scene_node_set_position(&eye_sb[eye_n]->node,
		    box.x + (box.width - side) / 2,
		    box.y + (box.height - side) / 2);
		eye_n++;
	}
	eye_t0 = session_now_ms();
	if ((eye_timer = wl_event_loop_add_timer(
	    wl_display_get_event_loop(wl_dpy), eye_tick, NULL)) == NULL) {
		wl_display_terminate(wl_dpy);
		return;
	}
	(void)eye_tick(NULL);
}
#endif

/*
 * MOD+Fn: panel n opens; pressed again on the open one it only redraws
 * it (never a close: a program's fake could then take its place).  Under
 * the lock only F10, and the lock keeps its seat: the panel has
 * the keys without it.  real: a real keyboard pressed it, which the
 * panel keeps (panel_key).  A panel with nowhere to be drawn does not
 * open.
 */
void
panel_toggle(int n, bool real)
{
	bool	took;

#ifdef SWM_DOM0
	if (eye_t0 != 0)
		return;		/* the end: no panel over the eye */
#endif
	if (n == panel_open) {
		/* A real press takes a client's F2 over, from the top row. */
		if (n == 2 && real && !panel_real) {
			f2_sel = 0;
			f2_ask[0] = '\0';
			f2_open[0] = '\0';
		}
		if (n == 3 && real && !panel_real) {
			f3_boot = 0;
			f3_clear();
		}
		if (n == 6 && real && !panel_real) {
			f6_sel = 0;
			f6_open[0] = '\0';
		}
		/* And F11's: a client's question never meets a real y. */
		if (n == 11 && real && !panel_real) {
			f11.ask = 0;
			f11_pass_clear(&f11);
		}
		/* And F12's: a client's row never meets a real Left or Right. */
		if (n == 12 && real && !panel_real)
			f12_sel = 0;
		/* And F10's: a client's selection never meets a real Enter. */
		if (n == 10 && real && !panel_real)
			f10_sel = session_locked() ? F10_SLEEP : F10_LOCK;
		/* And the list's: a client's selection, the same. */
		if (n == PANEL_UNICONIFY && real && !panel_real)
			un_first();
		panel_real = panel_real || real;
		panel_draw();
		return;
	}
	/* A panel a real keyboard opened, a client neither closes nor swaps. */
	if (panel_open != PANEL_NONE && panel_real && !real) {
		warnx("panel %d: a client cannot swap a panel a keyboard "
		    "opened", panel_open);
		return;
	}
	if (session_locked() && n != 10) {
		warnx("panel %d: not under the lock", n);
		return;
	}
	if ((n < 1 || n > 12) && n != PANEL_UNICONIFY) {
		warnx("panel %d: reserved", n);
		return;
	}
	took = panel_open == PANEL_NONE && !session_locked();
	if (panel_open != PANEL_NONE)
		panel_drop();
	panel_open = n;
	panel_real = real;
	switch (n) {
	case 2:
		f2_sel = 0;
		f2_ask[0] = '\0';
		f2_open[0] = '\0';
		f2_sample();
		f2_gpu_sample();
		break;
	case 6:
		f6_sel = 0;
		f6_open[0] = '\0';
		f6_sample();
		f6_mounts();
		f6_images();
		break;
	case 7:
		f7_sel = 0;
		f7_scan_until = 0;
		f7_sample();
		break;
	case 8:
		f8_sample();
		break;
	case 9:
		f9_top = 0;
		f9_ask[0] = f9_answer[0] = '\0';
		f9_ev.addr[0] = '\0';
		f9_sample();
		panel_fw_ok = privsep_fw_status(&panel_fw) == 0;
		break;
	case 1:
		f1_sel = 0;
		f1_top = 0;
		f1_build();
		panel_fw_ok = privsep_fw_status(&panel_fw) == 0;
		break;
	case 10:
		f10_sel = session_locked() ? F10_SLEEP : F10_LOCK;
		break;
	case PANEL_UNICONIFY:
		un_first();
		break;
	case 4:
		f4_sel = 0;
		break;
	case 3:
		f3_boot = 0;
		f3_clear();
		break;
	case 5:
		f5_sample();
		break;
	case 11:
		/* Its password's buffer pinned once, as the lock's. */
		if (!f11_pinned) {
			if (mlock(f11.pass, sizeof(f11.pass)) != 0)
				warn("panel 11: mlock the password's buffer");
			f11_pinned = true;
		}
		f11_reset(&f11);
		panel_session(f11.session, sizeof(f11.session));
		f11_sample();
		break;
	case 12:
		f12_sel = 0;
		f12_msg[0] = '\0';
		break;
	default:
		break;
	}
	panel_draw();
	if (sheet == NULL) {
		warnx("panel %d: no output to draw it on", n);
		panel_drop();	/* what it sampled, F2's GPU with it */
		panel_open = PANEL_NONE;
		panel_watch(NULL);
		return;
	}
	warnx("panel %d: open", n);
	f2_arm(true);	/* the clock, and F2, F3 and F5 sampled */
	if (took)
		seat_take("under a panel");
}

/*
 * A key press while a panel is open.  Esc closes it, but a panel a real
 * keyboard opened only a real Esc.  On F10 Enter does the item selected
 * (lock, reboot, power off) only when a real keyboard both opened the
 * panel and pressed Enter, and its words were drawn: a program cannot
 * open F10 and wait for the user's next Enter, nor act through a panel
 * nobody could read.
 */
void
panel_key(xkb_keysym_t sym, const char *utf8, size_t utf8_len,
    enum key_trust key)
{
	bool	real = key != KEY_PROGRAM;

	if (sym == XKB_KEY_Escape) {
		if (panel_real && !real) {
			warnx("panel %d: a client's Esc cannot close a panel a "
			    "keyboard opened", panel_open);
			return;
		}
		/* F2 opened on a session: Esc goes back to the sessions. */
		if (panel_open == 2 && f2_open[0] != '\0') {
			warnx("panel 2: back to the sessions");
			f2_open[0] = '\0';
			panel_draw();
			return;
		}
		if (panel_open == 6 && f6_open[0] != '\0') {
			warnx("panel 6: back to the disks");
			f6_open[0] = '\0';
			panel_draw();
			return;
		}
		if (panel_open == 5 && f5_typing) {
			warnx("panel 5: the network typed dropped");
			f5_type_end();
			panel_draw();
			return;
		}
		if (panel_open == 3 && f3_typing) {
			warnx("panel 3: the filter cleared");
			f3_clear();
			panel_draw();
			return;
		}
		if (panel_open == 7 && session_now_ms() < f7_scan_until) {
			warnx("panel 7: the scan ended");
			f7_scan_end();
			panel_draw();
			return;
		}
		if (panel_open == 11 && f11_back(&f11)) {
			warnx("panel 11: back");
			if (f11_wants_list(&f11))
				f11_page();
			panel_draw();
			return;
		}
		panel_close();
		return;
	}
	if (panel_open == 7) {
		f7_key(sym, real);
		return;
	}
	if (panel_open == 5) {
		f5_key(sym, key);
		return;
	}
	if (panel_open == 2) {
		f2_key(sym, key);
		return;
	}
	if (panel_open == 6) {
		f6_key(sym, real);
		return;
	}
	if (panel_open == 1) {
		f1_key(sym, real);
		return;
	}
	if (panel_open == 4) {
		f4_key(sym, real);
		return;
	}
	if (panel_open == 9) {
		f9_key(sym, real);
		return;
	}
	if (panel_open == 3) {
		f3_key(sym, real);
		return;
	}
	if (panel_open == 11) {
		f11_key(sym, utf8, utf8_len, key);
		return;
	}
	if (panel_open == 12) {
		f12_key(sym, key);
		return;
	}
	if (panel_open == 10)
		f10_key(sym, real);
	if (panel_open == PANEL_UNICONIFY)
		un_key(sym, real);
}

/*
 * The lock came, or the layout changed: a panel the lock does not allow
 * closes, and the one open is drawn where its output now is.
 */
void
panel_refresh(void)
{
	if (panel_open == PANEL_NONE)
		return;
	if (session_locked() && panel_open != 10) {
		panel_close();
		return;
	}
	panel_draw();
}

void
panel_setup(struct wlr_scene_tree *root)
{
	panel_tree = wlr_scene_tree_create(root);
	if (panel_tree == NULL)
		errx(1, "panel_setup: wlr_scene_tree_create failed");
	if (PANEL_RINGS)
		f2_arm(true);	/* the graphs' rings, from the start */
}

/* Before the display goes; the tree goes with the scene. */
void
panel_cleanup(void)
{
	panel_open = PANEL_NONE;
	if (f2_timer != NULL)
		wl_event_source_remove(f2_timer);
	f2_timer = NULL;
	if (sheet != NULL)
		wlr_scene_node_destroy(&sheet->node);
	sheet = NULL;
	panel_watch(NULL);
#ifdef SWM_DOM0
	if (eye_timer != NULL)
		wl_event_source_remove(eye_timer);
	eye_timer = NULL;
	eye_n = 0;		/* the nodes go with the scene */
#endif
	panel_tree = NULL;
}
