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
 * wl_panel.c -- the dom0's panels: MOD+F1..F12, drawn by the compositor over
 * the focused output, never by a client.  One is open at a time.  While it
 * is, the input is the dom0's (dom0_owns_input): every key press is the
 * panel's, and a click reaches nothing (guru_button).  MOD+Fn only opens its
 * panel; Esc closes it, and a panel a real keyboard opened only a real Esc
 * closes, so no program can take the user's panel away and leave its own fake
 * showing.  Under the lock only F10 opens, above the lock, and the lock keeps
 * its seat.  Built: F1 help, F2 top, F3 log, F4 alerts, F5 network, F6 disks,
 * F7 devices, F8 machine, F9 iommu, F10 power, F11 time travel (wl_f11.c),
 * F12 settings.  And one with no Fn key: MOD+Shift+W, the iconified windows.
 * Its words are ours but the world's, the sessions', the disks' and the
 * links' names, the cpu's model and the log's lines, which are escaped.
 */

#include "wl.h"
#include "bin/swm-wl/wl_answer.h"
#include "bin/swm-wl/guru_set.h"
#include "bin/swm-wl/wl_f11.h"
#include "bin/swm-wl/wl_f2.h"
#include "bin/swm-wl/wl_f6.h"
#include "bin/swm-wl/wl_f7.h"
#include "bin/swm-wl/wl_f9.h"
#include "bin/swm-wl/wl_fscreen.h"
#include "bin/swm-wl/wl_gate.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_top.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/privsep.h"
#include "lib/libsession/net_relay.h"
#include "lib/libsession/session.h"
#include "lib/libsession/sysfs.h"	/* sys_block_name */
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
/*
 * The keys line (wl_fscreen.h), on a screen with a key table: the key
 * shown first, Left/Right's; the keys still to its right; the table it
 * was for, so a new screen or level starts at its first.  The help page,
 * open: the keys and state it lists.
 */
static int			 keys_first, keys_right;
static int			 sel_row = -1;	/* the inverse row's, drawn */
static const struct panel_keys	*keys_was;
static const struct panel_keys	*panel_help;
static int			 help_state;
static int			 help_top;	/* its lines scrolled past */
/* A popup up (wl_fscreen.h): every key its own, NULL none. */
static const struct panel_popup	*panel_pop;

static void	panel_close(void);
static void	panel_draw(void);
static struct wlr_output *panel_where(void);

/*
 * F2 top: a row per session the config names, its numbers from the
 * session's cgroup, never a name from inside it.  Sampled on open and
 * once a second while open, never otherwise.  Below them, one line apart,
 * the display GPU's engines, a row each, and dom0's own GPU clients, from
 * the monitor (GPU_TOP): the engines once a second on the rings' tick, F2
 * open or not, as the sessions' cpu; the clients while F2 is open alone.
 * A row each, as many as there are; the rows follow each other; Up and
 * Down select a session or an engine, Enter opens it, and the list
 * scrolls to the selection under its header.
 */
#define F2_NONE		(-1)	/* a counter that could not be read */
#define F2_TICK_MS	1000
#define PANEL_HIST	60	/* a graph's samples, one a second */
#define F2_GRAPH_COL	85	/* where F2's graph starts, past its words */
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

/* The rows, and the last sample's, f2_cap each. */
static struct f2_row		*f2, *f2_old;
static int			 f2_n, f2_cap;
static int			 f2_sel;	/* a session's, then an engine's */
static int			 f2_top;	/* the lines scrolled past */
/* d's popup, panel_pop: the session asked about, by name. */
static struct f2_end		 f2_pop;
_Static_assert(sizeof(f2_pop.name) == SWM_SESSION_NAME_MAX,
    "a popup's session is a session's name");
static uint64_t			 f2_ms;		/* when f2 was sampled */
static struct wl_event_source	*f2_timer;
/*
 * The GPU's last two samples, and each engine's busy, oldest first, by
 * its name: sampled on the rings' tick, F2 open or not, as the CPU's.
 */
static struct helper_gpu_top	 f2g_was, f2g_now;
static struct helper_gpu_top	 f2g_in, f2g_end;	/* replies, as they come */
static bool			 f2g_on;	/* its clients asked, F2 open */
static struct gpu_top_hist	 f2g_hist;
_Static_assert(GPU_TOP_HIST == PANEL_HIST, "a GPU graph is F2's minute");
/* The engine Enter opened, by name, "" none; its processes' first shown. */
static char			 f2e_open[HELPER_GPU_ENGINE_NAME];
static int			 f2e_top;

/* The rows Up and Down select: the sessions, then the engines. */
static int
f2_rows(void)
{
	return (f2_n + (int)f2g_now.neng);
}

/* The selection on a row, the sessions' or the engines' as they are. */
static void
f2_sel_clamp(void)
{
	f2_sel = panel_step(f2_sel, 0, f2_rows() - 1);
}

/* The engine opened's processes, and how many the body shows. */
static int
f2e_count(void)
{
	int	row[HELPER_GPU_PROCS];

	return (f2e_rows(&f2g_now, gpu_top_class(f2e_open), row));
}

static int
f2e_shown(void)
{
	return (panel_body + 1 - F2E_ROW0 > 0 ? panel_body + 1 - F2E_ROW0 :
	    0);
}

/* The first shown, so the last fills the body when the rows shrink. */
static void
f2e_clamp(void)
{
	f2e_top = panel_step(f2e_top, 0, f2e_count() - f2e_shown());
}

/* The engines' header's line: past the sessions, one line apart. */
static int
f2_gpu_head(void)
{
	return (2 + (f2_n > 0 ? f2_n : 1) + 1);
}

/* The list's lines: to the engines' header, the engines and dom0's. */
static int
f2_lines(void)
{
	if (f2g_now.neng == 0 && f2g_now.n == 0)
		return (f2_gpu_head());
	return (f2_gpu_head() + 1 + (int)f2g_now.neng + 1);
}

/* The lines the body shows under the header, from line 2. */
static int
f2_shown(void)
{
	return (panel_body - 1 > 1 ? panel_body - 1 : 1);
}

/* The selection's line, f2_line's. */
static int
f2_sel_line(void)
{
	return (f2_sel < f2_n ? 2 + f2_sel : f2_gpu_head() + 1 + f2_sel -
	    f2_n);
}

/*
 * The list scrolled so the selection is shown, and dom0's line with the
 * last engine; never past the last line.
 */
static void
f2_scroll(void)
{
	int	line, need, most;

	line = f2_sel_line();
	need = f2_sel == f2_rows() - 1 && f2_sel >= f2_n ? f2_lines() - 1 :
	    line;
	if (line < 2 + f2_top)
		f2_top = line - 2;
	if (need > 1 + f2_top + f2_shown())
		f2_top = need - 1 - f2_shown();
	most = f2_lines() - 2 - f2_shown();
	if (f2_top > most)
		f2_top = most;
	if (f2_top < 0)
		f2_top = 0;
}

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
	struct f2_row		*old, *p;
	uint64_t		 now = session_now_ms(), dt;
	long long		 mem;
	int			 i, j, m, n = 0, oldn = f2_n;

	dt = now - f2_ms;
	f2_ms = now;
	if (ctx == NULL || ctx->num_screens < 1) {
		f2_n = 0;
		return;
	}
	TAILQ_FOREACH(ss, &ctx->screens[0]->sessions, entry)
		n += !ss->host && ss->defined;
	/* Room for each, the last sample's kept beside. */
	if (n > f2_cap) {
		if ((p = reallocarray(f2_old, (size_t)n, sizeof(*p))) != NULL)
			f2_old = p;
		if (p != NULL &&
		    (p = reallocarray(f2, (size_t)n, sizeof(*p))) != NULL) {
			f2 = p;
			f2_cap = n;
		} else
			warn("panel 2: %d sessions", n);
	}
	old = f2_old;
	if (oldn > 0)
		memcpy(old, f2, sizeof(*old) * (size_t)oldn);
	f2_n = 0;
	TAILQ_FOREACH(ss, &ctx->screens[0]->sessions, entry) {
		if (ss->host || !ss->defined || f2_n == f2_cap)
			continue;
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
	f2_sel_clamp();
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

/*
 * The GPU's reply: onto each engine's graph (gpu_top_hist_push).  A reply
 * refused leaves none, so no GPU is drawn; one asked with the clients
 * that came after F2 closed, its clients dropped.
 */
static void
f2_gpu_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	f2g_was = f2g_now;
	if (rc == 0)
		f2g_now = f2g_in;
	else
		memset(&f2g_now, 0, sizeof(f2g_now));
	if (!f2g_on)
		f2g_now.n = f2g_now.nc = 0;
	gpu_top_hist_push(&f2g_hist, &f2g_was, &f2g_now, session_now_ms());
	f2_sel_clamp();
	if (panel_open == 2)
		panel_draw();
}

/*
 * The GPU from the monitor, never waited on (privsep_async_gpu_top): the
 * engines alone, one PMU read, F2 closed; with the clients, F2 open.  Its
 * reply comes to f2_gpu_done; one still to come skips this tick, so a
 * slow monitor never holds the loop.
 */
static void
f2_gpu_sample(bool clients)
{
	if (privsep_monitor_fd < 0 || privsep_async_pending(f2_gpu_done))
		return;
	privsep_async_gpu_top(&f2g_in, clients ? HELPER_GPU_TOP_SAMPLE :
	    HELPER_GPU_TOP_ENGINES, f2_gpu_done, NULL);
	f2g_on = f2g_on || clients;
}

/* END's reply: nothing in it. */
static void
f2_gpu_end_done(int rc, const char *err, void *arg)
{
	(void)rc;
	(void)err;
	(void)arg;
}

/*
 * F2 closed: the monitor forgets the clients; the engines' samples go on,
 * so the next tick's busy is its second's.
 */
static void
f2_gpu_end(void)
{
	if (f2g_on)
		(void)privsep_async_gpu_top(&f2g_end, HELPER_GPU_TOP_END,
		    f2_gpu_end_done, NULL);
	f2g_on = false;
	f2g_now.n = f2g_now.nc = 0;	/* its clients, F2's alone */
}

/*
 * F2's GPU lines, idx from f2_gpu_head(): the header, each engine and
 * its busy, dom0's clients'.  None without a GPU: no PMU, no client.
 */
static void
f2_gpu_line(char *raw, size_t len, int idx)
{
	char		busy[16];
	uint32_t	i;

	if (f2g_now.neng == 0 && f2g_now.n == 0)
		return;
	if (idx == f2_gpu_head()) {
		f2_gpu_row(raw, len, ' ', "engine", "gpu %", true);
		return;
	}
	i = (uint32_t)(idx - f2_gpu_head() - 1);
	if (i < f2g_now.neng)
		f2_gpu_row(raw, len, PANEL_DRILL, f2g_now.eng[i].name,
		    f2_tenths(busy, sizeof(busy),
		    gpu_top_engine(&f2g_was, &f2g_now, i)), false);
	else if (i == f2g_now.neng)
		f2_gpu_row(raw, len, ' ', "dom0", f2_tenths(busy, sizeof(busy),
		    gpu_top_owner_busy(&f2g_was, &f2g_now, "")), false);
}

/* Line idx of F2 into raw. */
static void
f2_line(char *raw, size_t len, int idx)
{
	const struct f2_row	*r;
	struct f2_cols		 c;
	char			 cpu[16], gpu[16], mem[24], pids[24], uid[16];
	char			 up[24];
	long long		 s;

	/* 80 columns of words; the graph from F2_GRAPH_COL, past them. */
	if (idx == 1) {
		f2_head(raw, len);
		return;
	}
	if (idx >= f2_gpu_head()) {
		f2_gpu_line(raw, len, idx);
		return;
	}
	if (f2_n == 0 && idx == 2) {
		(void)snprintf(raw, len, "  no sessions");
		return;
	}
	if (idx - 2 >= f2_n)
		return;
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
	c.name = r->name;
	c.kind = r->kind == SWM_SESSION_VM ? "vm" :
	    r->kind == SWM_SESSION_CONTAINER ? "container" : "none";
	c.uid = uid;
	c.state = r->up ? "up" : "down";
	c.cpu = f2_tenths(cpu, sizeof(cpu), r->cpu);
	c.gpu = f2_tenths(gpu, sizeof(gpu), gpu_top_owner_busy(&f2g_was,
	    &f2g_now, r->name));
	c.mem = f2_num(mem, sizeof(mem), r->mem);
	c.tasks = f2_num(pids, sizeof(pids), r->pids);
	c.up = up;
	f2_row(raw, len, &c);
}

/*
 * F2 opened on a session: Enter on its row.  A container's processes, from
 * its cgroup's cgroup.procs (a leaf the monitor made, root's, which the world
 * cannot write) and /proc: each its pid, its share of one cpu since the last
 * sample, its resident memory, its name (the world's own words, escaped when
 * drawn) and how long it has run; the busiest first, as many rows as the body
 * holds about the selection.  At most F2_PIDS_MAX are read a sample, since a
 * world makes as many as its cap allows; its tasks are on line 1.  A VM
 * is opaque: its processes are the guest's.  Sampled on open and once a
 * second, only while open.  One row apart.
 */
#define F2_PIDS_MAX	512
#define F2_DLINES	(5 + F2_PIDS_MAX)

struct f2_proc {
	pid_t		pid;
	long long	ticks;		/* utime + stime */
	int		cpu;		/* tenths of a percent; F2_NONE */
	long long	rss;		/* KiB */
	long long	age;		/* seconds */
	char		comm[16];
};

static struct f2_proc	 f2p[F2_PIDS_MAX], f2p_old[F2_PIDS_MAX];
static int		 f2p_n, f2p_oldn, f2p_sel;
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
	f2p_n = 0;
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
		if (f2p_n == F2_PIDS_MAX)
			break;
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
	f2p_sel = panel_step(f2p_sel, 0, f2p_n - 1);
}

/* An opened session's process rows the body shows, from line 5. */
static int
f2p_shown(void)
{
	return (panel_body - 4 > 1 ? panel_body - 4 : 1);
}

/* The first shown, so the selection is. */
static int
f2p_top(void)
{
	return (f2p_sel < f2p_shown() ? 0 : f2p_sel - f2p_shown() + 1);
}

/* F2 opened: line idx into raw. */
static void
f2_detail_line(char *raw, size_t len, int idx)
{
	const struct f2_row	*r = NULL;
	const struct f2_proc	*p;
	struct f2d		 d;
	char			 mem[48], age[48], swap[48], ram[48], uid[16];
	char			 tasks[24], pid[24], cpu[16];
	int			 i, top;

	for (i = 0; i < f2_n; i++)
		if (strcmp(f2[i].name, f2_open) == 0)
			r = &f2[i];
	memset(&d, 0, sizeof(d));
	if (r != NULL) {
		(void)snprintf(uid, sizeof(uid), "%" PRIu32, r->uid);
		d.kind = r->kind == SWM_SESSION_VM ? "vm" :
		    r->kind == SWM_SESSION_CONTAINER ? "container" : "none";
		d.uid = uid;
		d.tasks = f2_num(tasks, sizeof(tasks), r->pids);
		d.mem = f2_num(mem, sizeof(mem), r->mem);
		d.swap = f2_num(swap, sizeof(swap), r->swap);
		d.ram = f2_num(ram, sizeof(ram), r->ram);
		d.up = r->up;
		d.vm = r->kind == SWM_SESSION_VM;
		d.nproc = f2p_n;
	}
	if (r == NULL || idx < 5 || d.vm) {
		f2d_line(raw, len, idx, r != NULL ? &d : NULL, f2_open);
		return;
	}
	top = f2p_top();
	i = top + idx - 5;
	if (i >= f2p_n)
		return;
	p = &f2p[i];
	(void)panel_bytes(mem, sizeof(mem), (uint64_t)p->rss << 10);
	(void)snprintf(age, sizeof(age), "%lldd %02lld:%02lld",
	    p->age / 86400, p->age % 86400 / 3600, p->age % 3600 / 60);
	(void)snprintf(pid, sizeof(pid), "%ld", (long)p->pid);
	f2d_proc(raw, len, pid, f2_tenths(cpu, sizeof(cpu), p->cpu), mem,
	    p->comm, age);
}

/*
 * F6 disks: the whole disks the kernel has, each its size, whether it is
 * removable, and its reads and writes a second with the last minute as a
 * graph; below, the dom0's mounts on those disks, each its df, /swmdata's too
 * ("We need to df swmdata that's the only true number"); then the sessions'
 * images, each its du, from the monitor.  One row apart.  Enter opens a disk:
 * its reads and writes apart, and its partitions, each its size and, mounted,
 * where and its df.  "open a disk should not open a world": nothing is read
 * from inside a partition -- no label, no UUID, no image on it -- and a mount
 * on a loop device, an image's, is never shown.  The disks and the mounts are
 * sampled on open (a first statfs can be slow, a vfat's), the partitions on
 * Enter; the reads and writes once a second, in the rings.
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
static struct helper_disk_status f6ds, f6ds_in;	/* in: the reply as it comes */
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
	char		 path[PATH_MAX];
	struct dirent	*de;
	DIR		*d;
	int		 depth;

	if (sys_block_name(maj, min, part, len) != 0)
		return (-1);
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
 * The running sessions' images from the monitor (DISK_STATUS's reply),
 * and each one's reads and writes since the last: an image listed then
 * keeps its counts.
 */
static void
f6_images_done(int rc, const char *err, void *arg)
{
	struct f6_img				 old[F6_IMAGES], *im;
	const struct helper_disk_session	*s;
	char					 path[PATH_MAX];
	uint64_t				 now, was;
	uint32_t				 i;
	int					 j, k, n, oldn;

	(void)err;
	(void)arg;
	memcpy(old, f6i, sizeof(old));
	oldn = f6i_n;
	now = session_now_ms();
	was = f6i_ms;
	f6i_ms = now;
	f6i_n = f6i_more = 0;
	f6i_ok = rc == 0;
	f6ds = f6ds_in;
	if (!f6i_ok)
		memset(&f6ds, 0, sizeof(f6ds));
	for (i = 0; i < f6ds.n; i++) {
		s = &f6ds.s[i];
		if (s->stopped)		/* F11's disaster recovery's alone */
			continue;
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
			im->placed = s->place.kind != 0;
			memcpy(im->last, s->img[k].last, sizeof(im->last));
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
	if (panel_open == 6)
		panel_draw();
}

/* The monitor asked for the sessions' images, never waited on. */
static void
f6_images(void)
{
	if (privsep_async_pending(f6_images_done))
		return;
	privsep_async_disk_status(&f6ds_in, f6_images_done, NULL);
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
 * F6's last line: the focused workspace's session's backup state, in
 * F11's words, or "Backups NOT enabled".  A session the monitor does
 * not run (host, or none) has no place: no line.
 */
static void
f6_place(char *raw, size_t len)
{
	const struct helper_disk_place	*p;
	char				 name[SESSION_NAME_MAX];
	uint32_t			 i;

	panel_session(name, sizeof(name));
	for (i = 0; i < f6ds.n; i++)
		if (!f6ds.s[i].stopped && strcmp(f6ds.s[i].name, name) == 0) {
			p = &f6ds.s[i].place;
			(void)snprintf(raw, len, "  Backup of %s    %s", name,
			    p->kind != 0 ? panel_place_state(p) :
			    panel_place_kind(p));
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
		f6_img_line(raw, len, &f6i[idx - 17], time(NULL));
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
 * F7 usb: "Name the dom0's devices".  The input devices the compositor was
 * handed, from its record (main.c): each its name -- the device's own words,
 * escaped when drawn: a BadUSB names itself what it likes -- its kind, where
 * it is plugged (its phys), when it came, and whether it was taken, refused
 * by the hotplug lock, or is gone, newest first.  Then the USB devices, not
 * the hubs but a waiting one, each its port, vendor and product, its
 * firmware's release (bcdDevice) and class, not its name (its lock, f7_line)
 * and no time (a sysfs node's times move).  A device of class 00 or ef
 * (miscellaneous) says nothing by its class: its interfaces' classes are
 * shown, every configuration's, from its descriptors as the kernel cached
 * them at enumeration -- read without the device's lock, a waiting one's too:
 * what an accept binds.  A class not known, or none read: "unknown".
 * Then the outputs, each
 * its name, make and model, mode, scale and place, and the one with the
 * focus.  Nothing from inside a world.  One row apart, sampled on open.  Its
 * scan: r (rescan) asks the monitor for a 30 s window, and the USB devices
 * plugged in since the boot, unauthorized -- no driver -- are listed first as
 * waiting, sampled each tick while it lasts; Up and Down mark one, Enter
 * accepts it ("an explict accept this device"), Esc ends the scan.  d
 * (delete) removes the marked one: its authorization off, shown removed until
 * a scan brings it back.  A real keyboard's alone.  F7 is not open under the
 * lock, so neither is its scan ("No, refused").  The keys first on the foot,
 * so its cut never takes one ("d for delete and r for rescan, mentioned at
 * the bottom").  Enter on a USB row, not one a scan accepts, opens its detail
 * ("Enter should print more information about the usb device", wl_f7.c); Esc
 * goes back.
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
static struct f7_detail	f7d;		/* the USB device Enter opened */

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

	if (f7d.port[0] != '\0') {
		/* A device opened: its lines, its key at the foot. */
		f7_detail_line(&f7d, idx, raw, len);
		return;
	}
	now = session_now_ms();
	if (idx == 0 && now < f7_scan_until)
		(void)snprintf(raw, len, "scanning, %" PRIu64 " s left    "
		    "Up Down mark    Enter accepts the device marked    Esc "
		    "ends", (f7_scan_until - now + 999) / 1000);
	else if (idx == 0)
		(void)snprintf(raw, len, "Up Down mark    Enter opens    "
		    "d delete    %sEsc "
		    "closes    hotplug: %s", allow_hotplug ? "" :
		    "r rescan    ", allow_hotplug ? "taken" : "refused");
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
 * F8 machine: the cpus, each core's use, the memory and the swap, the
 * battery, its draw and its time left, and how long it has been up, from
 * /proc and /sys; never the kernel's command line.  Below, one row apart,
 * each hwmon's readings, as the monitor read them (SENSOR_STATUS): its fans,
 * temperatures, voltages, currents and power; then each firmware that says
 * its version (FW_STATUS): the BIOS, the microcode, a GPU's blobs, each
 * disk's.  Sampled on open and once a second while open; the rings from the
 * start.  Each session's memory is on F2, opened or listed.
 */
#define F8_SENS_LINE	10	/* the sensors' first, then one row apart */
#define F8_SENS_ROWS	16	/* the hwmons listed at most */
#define F8_FW_ROWS	16	/* the firmware listed at most */
#define F8_LINES	(F8_SENS_LINE + F8_SENS_ROWS + 2 + 1 + F8_FW_ROWS)
#define F8_CORES	64	/* the cores drawn a bar each */
#define F8_BAR_COL	13	/* where the memory's and the cores' bars start */
static long		 f8_cpus;
static long long	 f8_mem, f8_avail, f8_cache;	/* MiB */
static long long	 f8_swap, f8_swap_free;		/* MiB */
static long long	 f8_up;			/* seconds */
static char		 f8_model[128];
static char		 f8_load[32];		/* /proc/loadavg's three */
/*
 * The sensors and the batteries, from the monitor (SENSOR_STATUS): its
 * readers' last passes, the hwmons' each 5 s, the batteries' each 5 s
 * while F8 is open; f8ss_in the reply as it comes; a row each hwmon,
 * f8_srow[r] its first reading, f8_nsrow the rows.  None read here: the
 * firmware runs through the EC for a battery's read and an ACPI zone's,
 * seconds on some boxes ("all acpi reads and sensor reads must be
 * async"); nor waited on: a monitor slow to answer holds no frame.
 */
static struct helper_sensor_status	 f8ss, f8ss_in;
static bool				 f8ss_ok;
static uint32_t				 f8_srow[F8_SENS_ROWS];
static uint32_t				 f8_nsrow;
/* The firmware's versions, from the monitor (FW_STATUS): F8's, F9's, F1's. */
static struct helper_fw_status	 panel_fw, panel_fw_in;
static bool			 panel_fw_ok;

/* FW_STATUS's reply: the versions, and the panel drawn again. */
static void
panel_fw_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	panel_fw_ok = rc == 0;
	if (panel_fw_ok)
		panel_fw = panel_fw_in;
	else
		memset(&panel_fw, 0, sizeof(panel_fw));
	if (panel_open == 1 || panel_open == 8 || panel_open == 9)
		panel_draw();
}

/* The firmware's versions asked, never waited on; one asked, none more. */
static void
panel_fw_ask(void)
{
	if (!privsep_async_pending(panel_fw_done))
		privsep_async_fw_status(&panel_fw_in, panel_fw_done, NULL);
}

/*
 * The graphs' rings, once a second: the whole machine's cpu in tenths
 * of a percent (/proc/stat), and the cpu's temperature in tenths of a
 * degree from the monitor's last pass (f8_temp).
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
static char		 f8_temp_name[32];

/* SENSOR_STATUS's reply into f8ss, and its rows; none refused. */
static void
f8_sensors_done(int rc, const char *err, void *arg)
{
	uint32_t	i;

	(void)err;
	(void)arg;

	f8ss_ok = rc == 0;
	if (f8ss_ok)
		f8ss = f8ss_in;
	else
		memset(&f8ss, 0, sizeof(f8ss));
	for (i = 0, f8_nsrow = 0; i < f8ss.n; i++)
		if (i == 0 || f8ss.s[i].hwmon != f8ss.s[i - 1].hwmon) {
			if (f8_nsrow < F8_SENS_ROWS)
				f8_srow[f8_nsrow] = i;
			f8_nsrow++;
		}
	if (panel_open == 8)
		panel_draw();
}

/*
 * The monitor's last passes asked, never waited on
 * (privsep_async_sensor_status), F8 open or not, so its battery reader
 * reads the draw while it is; the reply comes to f8_sensors_done, one
 * still to come skips this tick.  None with no monitor.
 */
static void
f8_sensors(void)
{
	if (privsep_monitor_fd < 0) {
		f8ss_ok = false;
		f8_nsrow = 0;
		return;
	}
	if (!privsep_async_pending(f8_sensors_done))
		(void)privsep_async_sensor_status(&f8ss_in, panel_open == 8,
		    f8_sensors_done, NULL);
}

/*
 * The cpu's temperature in tenths of a degree, or F2_NONE: the temp1 of
 * the first hwmon of these kinds in f8ss, in this order, its name into
 * f8_temp_name.  No ACPI zone (acpitz).
 */
static int
f8_temp(void)
{
	static const char		*cpu[] = { "coretemp", "k10temp",
					    "zenpower", "cpu_thermal" };
	const struct helper_sensor	*s;
	size_t				 j;
	uint32_t			 i;

	for (j = 0; j < sizeof(cpu) / sizeof(cpu[0]); j++)
		for (i = 0; i < f8ss.n; i++) {
			s = &f8ss.s[i];
			if (s->hwmon == HELPER_SENSOR_POWERCAP ||
			    s->kind != HELPER_SENSOR_TEMP || s->chan != 1 ||
			    strcmp(s->name, cpu[j]) != 0)
				continue;
			(void)strlcpy(f8_temp_name, s->name,
			    sizeof(f8_temp_name));
			return (s->value > 0 && s->value / 100 <= INT_MAX ?
			    (int)(s->value / 100) : F2_NONE);
		}
	return (F2_NONE);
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
	f8_sensors();
	f8_temp_now = f8_temp();
	panel_hist_push(f8_temp_hist, &f8_ntemp, f8_temp_now);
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
	panel_fw_ask();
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
 * A reading in its kind's words: rpm, whole degrees, volts and amps to a
 * hundredth, watts to a tenth; "-" for one not read or past them, and
 * for a temperature under 20 K, a firmware's junk (an ACPI zone's _TMP
 * of 10 K on a NUC11).
 */
static void
f8_reading(char *buf, size_t len, uint32_t kind, int64_t v)
{
	static const int	 div[HELPER_SENSOR_KINDS] = { 1, 1000, 1000,
				    1000, 1000000 };
	static const int	 dec[HELPER_SENSOR_KINDS] = { 1, 1, 100, 100,
				    10 };
	long long		 a, q, r;

	a = v < 0 ? -(long long)(v + 1) + 1 : (long long)v;
	if (v <= HELPER_SENSOR_ASLEEP || a > LLONG_MAX / 100 ||
	    (kind == HELPER_SENSOR_TEMP && v < -253150)) {
		(void)snprintf(buf, len, "-");
		return;
	}
	/* Rounded to the last digit shown, half away from zero. */
	a = (a * dec[kind] + div[kind] / 2) / div[kind];
	q = a / dec[kind];
	r = a % dec[kind];
	if (dec[kind] == 1)
		(void)snprintf(buf, len, "%s%lld", v < 0 ? "-" : "", q);
	else
		(void)snprintf(buf, len, "%s%lld.%0*lld", v < 0 ? "-" : "", q,
		    dec[kind] == 100 ? 2 : 1, r);
}

/*
 * A RAPL zone's name as F8 words it: its client CPU's uncore is its GPU,
 * psys the whole platform; a name not here as the kernel has it.
 */
static const char *
f8_rapl_word(const char *zone)
{
	static const char	*word[][2] = { { "package-0", "package" },
				    { "uncore", "gpu" }, { "psys", "system" },
				    { "dram", "memory" } };
	size_t			 i;

	for (i = 0; i < sizeof(word) / sizeof(word[0]); i++)
		if (strcmp(zone, word[i][0]) == 0)
			return (word[i][1]);
	return (zone);
}

/*
 * F8's sensor row row (0 the first): a hwmon's name, then each kind it
 * has, its word, its readings and its unit: "nuc_ec  fan 1317 rpm  temp
 * 73 57 C".  RAPL's zones are the row "rapl", each reading its zone's
 * word: "rapl  package 4.1 core 0.5 gpu 0.0 system 14.0 W".  A hwmon
 * asleep is that word once; past F8_SENS_ROWS, how many more.
 */
static void
f8_sensor_row(char *raw, size_t len, uint32_t row)
{
	static const char		*word[HELPER_SENSOR_KINDS] = { "fan",
					    "temp", "volt", "curr", "power" };
	static const char		*unit[HELPER_SENSOR_KINDS] = { "rpm",
					    "C", "V", "A", "W" };
	const struct helper_sensor	*r;
	char				 v[32];
	size_t				 o;
	uint32_t			 i, end;
	int				 rapl;

	if (!f8ss_ok) {
		(void)snprintf(raw, len, "  sensors   not read: no monitor to "
		    "ask");
		return;
	}
	if (f8ss.n == 0) {
		(void)snprintf(raw, len, "  sensors   none the kernel reads");
		return;
	}
	if (row == F8_SENS_ROWS) {
		(void)snprintf(raw, len, "            and %u more",
		    f8_nsrow - F8_SENS_ROWS);
		return;
	}
	i = f8_srow[row];
	end = row + 1 < f8_nsrow && row + 1 < F8_SENS_ROWS ?
	    f8_srow[row + 1] : f8ss.n;
	rapl = f8ss.s[i].hwmon == HELPER_SENSOR_POWERCAP;
	o = (size_t)snprintf(raw, len, "  %-9s %-16s", row == 0 ?
	    "sensors" : "", rapl ? "rapl" : f8ss.s[i].name);
	if (f8ss.s[i].value == HELPER_SENSOR_ASLEEP) {
		if (o < len)
			(void)snprintf(raw + o, len - o, " asleep");
		return;
	}
	for (; i < end && o < len; i++) {
		r = &f8ss.s[i];
		if (rapl)
			o += (size_t)snprintf(raw + o, len - o, " %s",
			    f8_rapl_word(r->name));
		else if (i == f8_srow[row] || r->kind != r[-1].kind)
			o += (size_t)snprintf(raw + o, len - o, "%s%s",
			    i == f8_srow[row] ? " " : "  ", word[r->kind]);
		f8_reading(v, sizeof(v), r->kind, r->value);
		if (o < len)
			o += (size_t)snprintf(raw + o, len - o, " %s", v);
		if (o < len && (i + 1 == end || r[1].kind != r->kind))
			o += (size_t)snprintf(raw + o, len - o, " %s",
			    unit[r->kind]);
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
	uint32_t	i, n;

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
		if (!f8ss_ok || f8ss.p.pct < 0) {
			(void)snprintf(raw, len, "  battery   none");
			break;
		}
		a[0] = b[0] = '\0';
		if (f8ss.p.mw >= 0)
			(void)snprintf(a, sizeof(a), ", %lld.%lld W",
			    (long long)f8ss.p.mw / 1000,
			    (long long)f8ss.p.mw % 1000 / 100);
		if (f8ss.p.min >= 0)
			(void)snprintf(b, sizeof(b), ", %lld:%02lld %s",
			    (long long)f8ss.p.min / 60,
			    (long long)f8ss.p.min % 60,
			    strcmp(f8ss.p.status, "Charging") == 0 ?
			    "to full" : "left");
		(void)snprintf(raw, len, "  battery   %d %%, %.15s%s%s",
		    (int)f8ss.p.pct, f8ss.p.status[0] != '\0' ?
		    f8ss.p.status : "-", a, b);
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
	case 7:
		if (f8_up == F2_NONE)
			(void)snprintf(raw, len, "  up        -");
		else
			(void)snprintf(raw, len,
			    "  up        %lldd %02lld:%02lld", f8_up / 86400,
			    f8_up % 86400 / 3600, f8_up % 3600 / 60);
		break;
	default:
		/* The sensors, a hwmon a line; a blank; then the firmware. */
		if (idx < F8_SENS_LINE)
			break;
		i = (uint32_t)(idx - F8_SENS_LINE);
		n = !f8ss_ok || f8ss.n == 0 ? 1 : f8_nsrow > F8_SENS_ROWS ?
		    F8_SENS_ROWS + 1 : f8_nsrow;
		if (i < n) {
			f8_sensor_row(raw, len, i);
			break;
		}
		if (i == n)
			break;
		/* The firmware, a line each: what, its version, the rest. */
		i -= n + 1;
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
 * F10 power, a menu: lock the screen, sleep (the lock first), reboot, power
 * off, each on Enter; under the lock, no lock; under the items, the last
 * sleep's line, the monitor's why it ended.  Enter acts only when a real
 * keyboard opened F10, pressed it, and F10 is drawn, as the power off alone
 * did.  None of these is 0.  The selection is the item, never its place: a
 * client that locks or unlocks changes the list, and a real Enter must never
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
		dom0_sleep();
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

static struct helper_log_tail	f3_in;		/* the reply, as it comes */
static bool			f3_again;	/* asked while one was out */
static void	f3_sample(void);

/* LOG_TAIL's reply: the page; one asked meanwhile, asked now. */
static void
f3_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	/* Asked again meanwhile (scrolled, a match typed): this one stale. */
	if (f3_again) {
		f3_again = false;
		f3_sample();
		return;
	}
	f3_ok = rc == 0;
	if (f3_ok)
		f3 = f3_in;
	else
		memset(&f3, 0, sizeof(f3));
	if (panel_open == 3)
		panel_draw();
}

/*
 * The log's page asked, never waited on: as the panel holds it now; one
 * still out, asked again once it is in.
 */
static void
f3_sample(void)
{
	if (privsep_async_pending(f3_done)) {
		f3_again = true;
		return;
	}
	privsep_async_log_tail(f3_boot, f3_end, f3_back, f3_match, &f3_in,
	    f3_done, NULL);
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
 * lease is the net VM's and not here.  Then the net VM's Wi-Fi: its link, and
 * a row a network, each the last scan saw and each of the world's list (WIFI,
 * LIST: names, never a passphrase).  Up and Down pick one; Enter on one not
 * in the list takes its passphrase, typed masked, Enter keeps it (WIFI, ADD),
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
#define F5_WIFI_FIRST	11	/* the first network's line */
/*
 * The network top (f5_top_line) sits a line under what is typed, the
 * Wi-Fi's last line, in the rows the body has left (panel_net_at): no
 * Wi-Fi row and no passphrase is ever pushed off by it.
 */
#define F5_LINES	(F5_WIFI_FIRST + F5_WIFI_ROWS + 4 + HELPER_NET_NICS + \
			    HELPER_NET_PORTS + 1)
struct f5_net {
	struct bus_wifi_net	net;
	bool			known;
	bool			seen;
	bool			other;	/* the last row: one named by hand */
};
/*
 * The network top's rows: each NIC the trunk has, its role
 * (panel_nic_role), then each port a session has, by tag, f5_nrow of
 * them, scrolled to f5_top.  Each count's last minute, rx and tx KiB/s,
 * filled as the net VM's counters come (panel_net_sampled), a device's
 * alone: a new ifindex starts it again.  By net_relay_rate's tag: [0]
 * the uplink's, a port's, a NIC's (NET_RELAY_NIC); -1 none.
 */
struct f5_trow {
	const char	*name;
	const char	*role;
	int		 tag;		/* the counters'; -1 none */
};
struct f5_ring {
	int		rx[PANEL_HIST];
	int		tx[PANEL_HIST];
	int		n;
	uint64_t	ifindex;
};
_Static_assert(NET_RATE_NONE == F2_NONE, "a rate not known, a gap");
static struct f5_ring		 f5_ring[NET_RELAY_KEYS];
static struct f5_trow		 f5_row[HELPER_NET_NICS + HELPER_NET_PORTS];
static int			 f5_nrow, f5_top;
static struct f5_net		 f5_net[F5_WIFI_ROWS];
static size_t			 f5_nnet;
static size_t			 f5_sel;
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
static struct helper_wifi	f5_list;	/* WIFI LIST's reply, as it comes */

static void
f5_wifi_done(int rc, const char *err, void *arg)
{
	struct helper_wifi		*bp = &f5_list;
	const struct net_relay		*r = trunk_relay();
	struct bus_wifi_net		 sel;
	size_t				 i, k;
	bool				 listed, had = f5_sel < f5_nnet, other;

	other = had && f5_net[f5_sel].other;
	had = had && !other;
	if (had)
		sel = f5_net[f5_sel].net;
	(void)err;
	(void)arg;
	listed = rc == 0;
	f5_nnet = 0;
	/* Each row whole: a slot the last look's Other row held is not one. */
	f5_keep(r);
	for (i = 0; i < f5_nkept; i++) {
		memset(&f5_net[f5_nnet], 0, sizeof(f5_net[f5_nnet]));
		f5_net[f5_nnet].net = f5_kept[i].net;
		f5_net[f5_nnet++].seen = true;
	}
	for (k = 0; listed && k < KEYS_WIFI_SLOTS; k++) {
		if (bp->names[k].ssid_len == 0)
			continue;
		for (i = 0; i < f5_nnet && bus_wifi_ssid_cmp(f5_net[i].net.ssid,
		    f5_net[i].net.ssid_len, bp->names[k].ssid,
		    bp->names[k].ssid_len) != 0; i++)
			;
		if (i == f5_nnet) {
			memset(&f5_net[i], 0, sizeof(f5_net[i]));
			memcpy(f5_net[i].net.ssid, bp->names[k].ssid,
			    KEYS_WIFI_SSID_MAX);
			f5_net[i].net.ssid_len = bp->names[k].ssid_len;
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
	explicit_bzero(bp, sizeof(*bp));
	if (panel_open == 5)
		panel_draw();
}

/* The saved networks' names asked, never waited on (f5_wifi_done). */
static void
f5_wifi_sample(void)
{
	if (privsep_async_pending(f5_wifi_done))
		return;
	memset(&f5_list, 0, sizeof(f5_list));
	f5_list.mode = HELPER_WIFI_LIST;
	privsep_async_wifi(&f5_list, f5_wifi_done, NULL);
}

/*
 * The top's rows: each network function NET_STATUS names, by its
 * address, and its role, its counters the net VM's of the same function
 * (nic_at) while both are of one trunk (gen), else "-"; with none, the
 * uplink's alone; then each port NET_STATUS names.
 */
static void
f5_top_sample(void)
{
	const struct net_relay	*r = trunk_relay();
	const char		*up;
	uint32_t		 i, tag;
	int			 n = 0, role, k;

	up = f5.uplink == HELPER_NET_UPLINK_HELD ? f5.up.name : "";
	for (i = 0; f5_ok && i < f5.nnic; i++) {
		role = panel_nic_role(f5.nic, f5.nnic, i, &r->uplink, up);
		k = net_relay_nic(r, f5.gen, f5.nic_at[i]);
		f5_row[n].name = f5.nic[i].name;
		f5_row[n].role = panel_nic_role_name(role);
		f5_row[n++].tag = k >= 0 ? NET_RELAY_NIC(k) : -1;
	}
	if (n == 0) {
		f5_row[n].name = "uplink";
		f5_row[n].role = panel_nic_role_name(PANEL_NIC_UPLINK);
		f5_row[n++].tag = 0;
	}
	for (tag = 1; f5_ok && tag <= HELPER_NET_PORTS; tag++)
		if (f5.port_name[tag - 1][0] != '\0') {
			f5_row[n].name = f5.port_name[tag - 1];
			f5_row[n].role = "session";
			f5_row[n++].tag = (int)tag;
		}
	f5_nrow = n;
}

void
panel_net_sampled(void)
{
	struct net_rate	 rt;
	struct f5_ring	*g;
	uint32_t	 tag;
	int		 n;

	for (tag = 0; tag < NET_RELAY_KEYS; tag++) {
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

/* Whether the top's rows are more than the body holds: it scrolls. */
static bool
f5_cut(void)
{
	return (f5_nrow > panel_body - f5_top_first());
}

/* The top a page up (dir -1) or down (1), held to its rows. */
static void
f5_scroll(int dir)
{
	int	page = panel_body - f5_top_first() - 1;

	f5_top = panel_net_top(f5_top_first(), panel_body, f5_nrow,
	    panel_net_top(f5_top_first(), panel_body, f5_nrow, f5_top) +
	    dir * (page > 1 ? page : 1));
}

/* Line idx of the top into raw, "" when none. */
static void
f5_top_line(char *raw, size_t len, int idx)
{
	struct net_rate	rt;
	int		row;

	switch (panel_net_at(idx, f5_top_first(), panel_body, f5_nrow, f5_top,
	    &row)) {
	case PANEL_NET_HEAD:
		panel_net_head(raw, len);
		break;
	case PANEL_NET_ROW:
		/* No tag, no counters: every rate "-". */
		(void)net_relay_rate(trunk_relay(), f5_row[row].tag < 0 ?
		    UINT32_MAX : (uint32_t)f5_row[row].tag, &rt);
		panel_net_row(raw, len, f5_row[row].name, f5_row[row].role,
		    &rt);
		break;
	default:
		break;
	}
}

static struct helper_net_status	f5_in;	/* NET_STATUS's reply, as it comes */

/* NET_STATUS's reply: the network, its rows. */
static void
f5_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	f5_ok = rc == 0;
	if (f5_ok)
		f5 = f5_in;
	else
		memset(&f5, 0, sizeof(f5));
	f5_top_sample();
	if (panel_open == 5)
		panel_draw();
}

/* The network and the saved names asked, never waited on. */
static void
f5_sample(void)
{
	if (!privsep_async_pending(f5_done))
		privsep_async_net_status(&f5_in, f5_done, NULL);
	f5_wifi_sample();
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
			gpu_net_f5_wifi(&f5, raw, len);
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
		    "(WPA2)", i == f5_sel ? ">" : " ");
		return;
	}
	f5_ssid(s, sizeof(s), &n->net);
	k = n->net.sec & BUS_WIFI_SEC_SAE ?
	    (n->net.sec & BUS_WIFI_SEC_PSK ? 4 : 3) :
	    n->net.sec & BUS_WIFI_SEC_PSK ? 2 :
	    n->net.sec & BUS_WIFI_SEC_OPEN ? 1 : 0;
	if (n->seen)
		(void)snprintf(raw, len, "%s %-32s  %-6s %-7s %s",
		    i == f5_sel ? ">" : " ", s,
		    n->known ? "saved" : "",
		    sec[k], f5_signal(n->net.signal));
	else
		(void)snprintf(raw, len, "%s %-32s  %-6s %-7s %s",
		    i == f5_sel ? ">" : " ", s, "saved", "",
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

/* F5's uplink asked: its save answered. */
static uint8_t	f5_uplink_asked;

static void
f5_uplink_told(int rc, const char *err)
{
	if (rc != 0)
		(void)snprintf(f5_msg, sizeof(f5_msg), "Not saved: %.80s", err);
	else
		warnx("panel 5: uplink %s",
		    bus_net_mode_name(f5_uplink_asked - 1));
	if (panel_open == 5)
		panel_draw();
}

/* WIFI ADD's or FORGET's answer (arg 1 an ADD): said, the list asked again. */
static void
f5_wifi_told(int rc, const char *err, void *arg)
{
	bool	add = arg != NULL;

	if (add)
		explicit_bzero(arg, sizeof(struct helper_wifi));
	if (rc == 0) {
		(void)snprintf(f5_msg, sizeof(f5_msg), add ? "Saved" :
		    "Forgotten");
		trunk_wifi_again();
	} else if (add)
		(void)snprintf(f5_msg, sizeof(f5_msg), "Not saved: %.80s",
		    err);
	else
		(void)snprintf(f5_msg, sizeof(f5_msg), "Not forgotten");
	warnx("panel 5: a network %s", add ? (rc == 0 ? "saved" :
	    "not saved") : (rc == 0 ? "forgotten" : "not forgotten"));
	f5_sample();
	if (panel_open == 5)
		panel_draw();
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
			privsep_async_wifi(&b, f5_wifi_told, &b);
			explicit_bzero(&b, sizeof(b));	/* sent: the passphrase */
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
	switch (sym) {
	case XKB_KEY_Up:
		if (f5_sel > 0)
			f5_sel--;
		break;
	case XKB_KEY_Down:
		if (f5_sel + 1 < f5_nnet)
			f5_sel++;
		break;
	case XKB_KEY_Prior:
	case XKB_KEY_Next:
		f5_scroll(sym == XKB_KEY_Prior ? -1 : 1);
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
			    "in net VM");
			break;
		}
		warnx("panel 5: Wi-Fi turning %s", trunk_wifi_toggle() ?
		    "off" : "on");
		break;
	case XKB_KEY_u:
	case XKB_KEY_U:
		if (trunk_relay()->wifi_link.state == 0) {
			(void)snprintf(f5_msg, sizeof(f5_msg), "No Wi-Fi card "
			    "in net VM: wired only");
			break;
		}
		/* The next mode, saved in the world's settings and sent. */
		settings_now(&s);
		s.uplink = (uint8_t)(s.uplink % KEYS_SET_UPLINK_MAX + 1);
		f5_uplink_asked = s.uplink;
		if (settings_set(&s, f5_uplink_told) != 0)
			(void)snprintf(f5_msg, sizeof(f5_msg), "Not saved: "
			    "busy");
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
		privsep_async_wifi(&b, f5_wifi_told, NULL);
		explicit_bzero(&b, sizeof(b));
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
	/* A dom0 with a network of its own: byol's, a test's init's. */
	switch (f5.dom0) {
	case HELPER_NET_DOM0_HOST:
		(void)snprintf(raw, len, "  Internet   host's: %s",
		    privsep_run());
		return;
	case HELPER_NET_DOM0_BOUND:
		(void)snprintf(raw, len, "  Internet   up: dom0's own, %s",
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
		gpu_net_f5_off(&f5, raw, len);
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
 * link, the net VM's NIC and its kind by its class (gpu_kind), or none.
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
			    f5.up.name, gpu_kind(f5.up.cls));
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
	bool				 lease;

	if (idx == 0) {
		state = trunk_relay()->wifi_link.state;
		(void)snprintf(raw, len, "%s%s%s%s%s", f5_typing ?
		    "Enter saves    Esc drops" : "Up Down pick    Enter join"
		    "    Delete forgets    ", f5_typing || state == 0 ? "" :
		    trunk_wifi_asked_off() ? "W Wi-Fi on    " :
		    "W Wi-Fi off    ", f5_typing || state == 0 ? "" :
		    "U uplink    ", f5_typing || !f5_cut() ? "" :
		    "PgUp PgDn scroll    ", f5_typing ? "" : "Esc closes");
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
	default:
		if (idx >= F5_WIFI)
			f5_wifi_line(raw, len, idx);
		break;
	}
}

/*
 * F9 iommu: what the machine has to keep a device from the memory it was not
 * given, and how it is set.  The cpu's virtualization; the IOMMU's kind; the
 * groups' domain types counted, DMA-FQ said lazy; the paths a VM can get on
 * the GPUs (GPU_STATUS); then, scrolled, each unit, a VT-d unit's interrupt
 * remapping, queued invalidation, pass-through, scalable mode and posted
 * interrupts from its cap and ecap (the VT-d spec's bits), an AMD-Vi unit's
 * features as hex; the Intel ME or the AMD PSP, from the monitor's FW_STATUS:
 * each reads every page and no IOMMU stops it, so F9 says so whenever one
 * answered; the approval records (GPU_ROMS); then the device table
 * (wl_f9.c): a row each PCI function, the bridges last.  Enter opens a
 * row's detail (wl_f9.c), a GPU's lines among it, Esc goes back; m on a
 * network card not measured opens it and asks to measure it.  Sampled on
 * open from sysfs, plain attributes, no device lock (a group's type
 * takes the group's mutex, held while a device joins or leaves it, not
 * through a probe), again each second while a measure runs; Up and Down
 * select a row, Page Up and Page Down scroll a page, a real keyboard's
 * alone on an F9 one opened, as F1.
 */
#define F9_UNITS	64
/*
 * The fixed lines: the CPU, the IOMMU, the groups, as this host has
 * them, the GPUs' paths; a line under them the approval, alone
 * (f9_appr_l), always said; then the scrolled lines, from f9_dev0: the
 * units, the ME's note, the records, the device table, a line apart.
 */

struct f9_unit {
	char		name[16];
	char		ver[8];
	char		used[12], supp[12];
	uint64_t	cap, ecap;	/* VT-d's; AMD-Vi's features in ecap */
};

static char		f9_cpu[16];
static char		f9_kind[8];	/* "VT-d", "AMD-Vi", "" */
static struct f9_unit	f9u[F9_UNITS];
static int		f9u_n;
static int		f9_ngroups;
static int		f9_appr_l, f9_dev0;	/* f9_sample's */
static int		f9_types[5];	/* DMA, DMA-FQ, identity, blocked, ? */
static struct f9_table	f9t;
static struct f9_view	f9v;
static struct f9_detail	f9d;		/* the row Enter opened */
/*
 * From the monitor's box (GPU_STATUS): the paths a VM can get, or why
 * none, a fixed line; the display GPU's preempt timeouts, its detail's.
 */
static char		f9_gpus[128];
static char		f9_preempt[F9_DCOLS];
static int		f9_note_n;	/* the ME's note's lines, as last drawn */
static int		f9_part_n = -1;	/* f9_part, as last said */

/*
 * F9's approval (doc/design-gpu-approval.md): the last answer's words,
 * and the row they are of, on the sample after it (f9_answer_new), gone
 * at the next or at Enter.
 */
static struct helper_gpu_status	 f9_gs;
static bool			 f9_gs_ok;
static char			 f9_answer[96];
static bool			 f9_answer_new;
static char			 f9_answer_at[HELPER_GPU_ADDR];
static const char		*f9_answer_tag = "APPROVE";
/*
 * F9's ROM records (GPU_ROMS), read with GPU_STATUS; the record Delete
 * asked to evict, its row's, its address "" for none.
 */
static struct helper_gpu_roms	 f9_roms;
static bool			 f9_roms_ok;
static struct helper_gpu_rom	 f9_ev;
/* NET_STATUS's measure, read with GPU_STATUS: each network row's. */
static struct helper_net_status	 f9_ns;
static bool			 f9_ns_ok;

/* The scrolled lines: the body's from f9_dev0 down, 0 when it ends above. */
static int
f9_rows(void)
{
	return (panel_body >= f9_dev0 ? panel_body - f9_dev0 + 1 : 0);
}

/* The units' lines in the part: their header, each, a line under. */
static int
f9_units_n(void)
{
	return (f9u_n > 0 ? f9u_n + 2 : 0);
}

/*
 * The part above the device table, its lines: the units, the ME's note,
 * the records, a line under each.
 */
static int
f9_part(void)
{
	return (f9_units_n() + f9_note_n + 1 +
	    f9_rom_lines(f9_roms_ok ? &f9_roms : NULL) + 1);
}

static void	f9_cat(char *, size_t, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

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
	int		  i, n;

	card[0] = '\0';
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
				f9_cat(f9_preempt, sizeof(f9_preempt),
				    "%s%.12s %sms", f9_preempt[0] != '\0' ?
				    ", " : "", e[i]->d_name, v);
		}
		free(e[i]);
	}
	free(e);
}

/*
 * GPU_STATUS, GPU_ROMS and NET_STATUS from the monitor; the paths line,
 * and the display GPU's preempt timeouts.
 */
static struct helper_gpu_status	f9_gs_in;	/* the replies, as they come */
static struct helper_gpu_roms	f9_roms_in;
static struct helper_net_status	f9_ns_in;
static bool			f9_again;	/* asked while one was out */
static void	f9_sample(void);
static void	f9_sample_rest(unsigned);
static struct ans_f9	f9_ans;	/* samples sent, y's, the card acted on */
static bool		f9_pinned;	/* its password buffers mlocked */
static void	f9_act(const struct f9_detail *);
static void	f9_acted(void);

/* GPU_STATUS's reply: the GPUs' line, the display GPU's timeouts. */
static void
f9_gs_done(int rc, const char *err, void *arg)
{
	struct helper_gpu_status	*sp = &f9_gs;
	uint32_t			 i;

	(void)err;
	(void)arg;
	f9_gs_ok = rc == 0;
	if (f9_gs_ok)
		f9_gs = f9_gs_in;
	else
		memset(&f9_gs, 0, sizeof(f9_gs));
	f9_preempt[0] = '\0';
	f9_gpus_line(f9_gs_ok ? sp : NULL, f9_gpus, sizeof(f9_gpus));
	for (i = 0; f9_gs_ok && i < sp->n; i++)
		if (sp->g[i].where == GPU_DISPLAY)
			f9_gpu_preempt(sp->g[i].addr);
}

static void
f9_roms_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	f9_roms_ok = rc == 0;
	if (f9_roms_ok)
		f9_roms = f9_roms_in;
	else
		memset(&f9_roms, 0, sizeof(f9_roms));
}

/* NET_STATUS's, the last of the three: the table on all three. */
static void
f9_ns_done(int rc, const char *err, void *arg)
{
	(void)err;
	f9_ns_ok = rc == 0;
	if (f9_ns_ok)
		f9_ns = f9_ns_in;
	else
		memset(&f9_ns, 0, sizeof(f9_ns));
	f9_sample_rest((unsigned)(uintptr_t)arg);
	if (f9_again) {
		f9_again = false;
		f9_sample();
	}
	if (panel_open == 9)
		panel_draw();
}

/*
 * GPU_STATUS, GPU_ROMS and NET_STATUS asked, never waited on; their
 * replies in order (f9_gs_done, f9_roms_done, f9_ns_done), the table
 * filled on the last.  Three still out: asked again once they are in.
 */
static void
f9_gpu_sample(void)
{
	if (privsep_async_pending(f9_ns_done)) {
		f9_again = true;
		return;
	}
	privsep_async_gpu_status(&f9_gs_in, f9_gs_done, NULL);
	privsep_async_gpu_roms(&f9_roms_in, f9_roms_done, NULL);
	privsep_async_net_status(&f9_ns_in, f9_ns_done,
	    (void *)(uintptr_t)ans_f9_sample(&f9_ans));
}

/*
 * F9's approval line, always drawn alone: the record Delete asked about,
 * the last answer, the first GPU that waits by its name, else the first
 * NIC measured, or nothing.
 */
static char		f9_appr[F9_DCOLS];

/* A device's name, from its row: the words before the row's first ",". */
static void
f9_dev_name(const struct helper_gpu *h, char *buf, size_t len)
{
	const struct gpu_row	*r = gpu_status_row(h);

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
	const char			*at = NULL;
	char				 name[64], w[96];
	int				 i, k;

	k = gpu_approve_wait(sp, w, sizeof(w));
	if (k >= 0) {
		f9_dev_name(&sp->g[k], name, sizeof(name));
		at = sp->g[k].addr;
	}
	for (i = 0; at == NULL && i < f9t.n; i++)
		if (f9t.d[i].meas == F9_MEAS_OK) {
			(void)snprintf(name, sizeof(name), "NIC");
			at = f9t.d[i].addr;
		}
	if (f9_ev.addr[0] != '\0')
		(void)snprintf(f9_appr, sizeof(f9_appr), "  %-7s  %s %04x:%04x "
		    "%s record?   y: yes", f9_ev.kind == HELPER_ROM_KIND_NIC ?
		    "DELETE" : "EVICT", f9_ev.addr, f9_ev.vendor, f9_ev.device,
		    f9_ev.kind == HELPER_ROM_KIND_NIC ? "NIC" : "ROM");
	else if (f9_answer[0] != '\0' && at != NULL)
		/* The answer, and the next that waits: none hidden. */
		(void)snprintf(f9_appr, sizeof(f9_appr), "  %-7s  %s     "
		    "%s: Enter", f9_answer_tag, f9_answer, at);
	else if (f9_answer[0] != '\0')
		(void)snprintf(f9_appr, sizeof(f9_appr), "  %-7s  %s",
		    f9_answer_tag, f9_answer);
	else if (at != NULL)
		(void)snprintf(f9_appr, sizeof(f9_appr), "  APPROVE  %s  %s: "
		    "Enter", name, at);
	else
		(void)snprintf(f9_appr, sizeof(f9_appr), "  APPROVE  nothing "
		    "waits");
}

/* The row Enter opened, its lines from this sample. */
static void
f9_detail_sample(void)
{
	if (f9d.addr[0] == '\0')
		return;
	f9_detail_fill(&f9d, &f9t, f9_gs_ok ? &f9_gs : NULL, f9_roms_ok ?
	    &f9_roms : NULL, f9_preempt, strcmp(f9_answer_at, f9d.addr) ==
	    0 ? f9_answer : NULL);
}

/* Units by name, a number's digits counted first: dmar2 before dmar10. */
static int
f9_unitcmp(const void *a, const void *b)
{
	const char	*x = ((const struct f9_unit *)a)->name;
	const char	*y = ((const struct f9_unit *)b)->name;

	if (strlen(x) != strlen(y))
		return (strlen(x) < strlen(y) ? -1 : 1);
	return (strcmp(x, y));
}

static void
f9_sample(void)
{
	static const char	*dtype[] = { "DMA", "DMA-FQ", "identity",
				    "blocked" };
	struct dirent		*de;
	DIR			*d;
	FILE			*f;
	static char		 cpu[8192];	/* /proc/cpuinfo's start */
	char			 path[PATH_MAX], v[64], *p, *e;
	size_t			 cn;
	static int		 said = -1;
	int			 k;

	if (!f9_answer_new)
		f9_answer[0] = f9_answer_at[0] = '\0';
	f9_answer_new = false;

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

	/* The units: dmarN (VT-d) or ivhdN (AMD-Vi), by number. */
	f9_kind[0] = '\0';
	f9u_n = 0;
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
			if (f9u_n == F9_UNITS)
				continue;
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
		qsort(f9u, (size_t)f9u_n, sizeof(f9u[0]), f9_unitcmp);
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
	/* The GPUs' paths under the groups, the approval a line under. */
	f9_appr_l = 3 + (f9_ngroups > 0) + 2;
	f9_dev0 = f9_appr_l + 2;
	if (said != f9_appr_l) {
		warnx("panel 9: approve line %d", f9_appr_l);
		said = f9_appr_l;
	}

	/* GPU_STATUS and the rest; the device table once they are in. */
	f9_gpu_sample();
}

/*
 * The device table on GPU_STATUS, GPU_ROMS and NET_STATUS, the row open
 * on all; then a y asked meanwhile: the card confirmed on this sample,
 * then acted on (f9_act).
 */
static void
f9_sample_rest(unsigned seq)
{
	struct gpu_fn	*fn;
	size_t		 fnn;

	fn = gpu_scan("/sys", &fnn);
	f9_table_fill(&f9t, fn, fn != NULL ? fnn : 0, f9_gs_ok ? &f9_gs :
	    NULL, f9_roms_ok ? &f9_roms : NULL, f9_ns_ok ? &f9_ns : NULL);
	free(fn);
	f9_appr_build();
	f9_detail_sample();
	/*
	 * y confirmed on a sample asked after it, never one out before, and
	 * only while the row open is still its card and its act.
	 */
	if (!ans_f9_ready(&f9_ans, seq, f9d.addr, f9d.ask_act,
	    f9d.ask_vendor, f9d.ask_device, f9d.ask_act == F9_ACT_MEASURE ?
	    "MEASURE" : "APPROVE"))
		return;
	if (f9_detail_confirm(&f9d))
		f9_act(&f9d);
	else {
		(void)strlcpy(f9_answer, "refused: no longer waits",
		    sizeof(f9_answer));
		f9_acted();
	}
	ans_f9_cancel(&f9_ans);	/* a ROM's password, sent or not */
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

/* Unit k's line of the part, its header at -1. */
static void
f9_unit_line(int k, char *raw, size_t len)
{
	const struct f9_unit	*u = &f9u[k];

	if (k == -1)
		(void)snprintf(raw, len, "  %-8s %-5s %-10s %-13s %-13s "
		    "%-9s %-11s %s", "unit", "ver", "irq remap", "queued inval",
		    "pass-through", "scalable", "posted irq", "domains");
	else if (strcmp(f9_kind, "AMD-Vi") == 0)
		(void)snprintf(raw, len, "  %-8.8s features %016" PRIx64,
		    u->name, u->ecap);
	else
		/* VT-d: ecap QI 1, IR 3, PT 6, SMTS 43; cap PI 59. */
		(void)snprintf(raw, len, "  %-8.8s %-5.5s %-10s %-13s %-13s "
		    "%-9s %-11s %s of %s", u->name, u->ver,
		    u->ecap >> 3 & 1 ? "yes" : "no",
		    u->ecap >> 1 & 1 ? "yes" : "no",
		    u->ecap >> 6 & 1 ? "yes" : "no",
		    u->ecap >> 43 & 1 ? "yes" : "no",
		    u->cap >> 59 & 1 ? "yes" : "no",
		    u->used[0] != '\0' ? u->used : "?",
		    u->supp[0] != '\0' ? u->supp : "?");
}

/*
 * The part's line i, above the device table: the units, the ME's note,
 * the records (wl_f9.c), a line under each.
 */
static void
f9_part_line(int i, const char *note, char *raw, size_t len)
{
	if (i < 0)
		return;
	if (i < f9_units_n()) {
		if (i <= f9u_n)
			f9_unit_line(i - 1, raw, len);
		return;
	}
	i -= f9_units_n();
	if (i < f9_note_n) {
		f9_wrap(note, panel_width - 2, 2, i, raw, len);
		return;
	}
	f9_rom_line(f9_roms_ok ? &f9_roms : NULL, &f9t, f9_view_rec(&f9v,
	    &f9t), i - f9_note_n - 1, raw, len);
}

static void
f9_line(char *raw, size_t len, int idx)
{
	static const char	*type[] = { "strict (DMA)", "lazy (DMA-FQ)",
				    "identity: not translated", "blocked",
				    "unknown" };
	char			 note[256];
	int			 i, k;

	if (f9d.addr[0] != '\0') {
		/* A row opened: its lines in the body, its keys at the foot. */
		f9_detail_line(&f9d, panel_width, panel_body, idx - 1, raw,
		    len);
		return;
	}
	f9_note(note, sizeof(note));
	if ((k = f9_wrap_n(note, panel_width - 2, 2)) != f9_note_n)
		warnx("panel 9: note %d lines", k);
	f9_note_n = k;
	/* The device table's header this far down the scrolled lines. */
	if ((k = f9_part()) != f9_part_n)
		warnx("panel 9: part %d lines", k);
	f9_part_n = k;
	if (idx == 0) {
		/* Drawn first: the selection kept in the table as it is now. */
		f9_view_fix(&f9v, &f9t, f9_rows(), f9_part());
		k = f9_view_dev(&f9v, &f9t);
		(void)snprintf(raw, len, "Up/Down selects    Enter opens    "
		    "%s%sPgUp PgDn scroll    Esc closes",
		    k >= 0 && f9t.d[k].meas == F9_MEAS_CAN ?
		    "m measures    " : "",
		    f9_view_rec(&f9v, &f9t) >= 0 ? "Delete evicts    " : "");
	}
	else if (idx == 1)
		(void)snprintf(raw, len, "  %-8s %s", "cpu", f9_cpu[0] != '\0' ?
		    f9_cpu : "none, or off in the firmware");
	else if (idx == 2 && f9_kind[0] == '\0')
		(void)snprintf(raw, len, "  %-8s none: every device can reach "
		    "all memory", "iommu");
	else if (idx == 2)
		(void)snprintf(raw, len, "  %-8s %s, %d unit%s", "iommu",
		    f9_kind, f9u_n, f9u_n == 1 ? "" : "s");
	else if (idx == f9_appr_l - 3 && f9_ngroups > 0) {
		(void)snprintf(raw, len, "  %-8s %d:", "groups", f9_ngroups);
		for (k = 0, i = 0; k < 5; k++)
			if (f9_types[k] > 0)
				(void)snprintf(raw + strlen(raw), len -
				    strlen(raw), "%s %d %s", i++ > 0 ? "," :
				    "", f9_types[k], type[k]);
	} else if (idx == f9_appr_l - 2)
		(void)snprintf(raw, len, "  %-8s %s", "gpus", f9_gpus);
	else if (idx == f9_appr_l)
		(void)snprintf(raw, len, "%s", f9_appr);
	else if (idx >= f9_dev0 && idx - f9_dev0 < f9_rows())
		/* The part, the device table straight under it. */
		f9_part_line(f9_view_line(&f9v, &f9t, f9_rows(), f9_part(),
		    idx - f9_dev0, raw, len), note, raw, len);
}

/*
 * Delete asks to evict the record selected in the records' table, a
 * card's here or one not in the box; y then evicts it (GPU_REVOKE), any
 * other key asks no more.  A real keyboard's alone, on an F9 a real
 * keyboard opened and drew, as the approval's.
 */
/* GPU_REVOKE's answer (arg the record's address): said, F9 sampled. */
static void
f9_evict_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)strlcpy(f9_answer, gpu_revoke_words(rc < 0 ||
	    rc > HELPER_REVOKE_MAX ? HELPER_REVOKE_MAX + 1 : (uint32_t)rc),
	    sizeof(f9_answer));
	warnx("panel 9: %s: %s", (const char *)arg, f9_answer);
	f9_answer_new = true;
	f9_sample();
	if (panel_open == 9)
		panel_draw();
}

static bool
f9_evict_key(xkb_keysym_t sym, bool real)
{
	static char	addr[sizeof(f9_ev.addr)];

	if (f9_ev.addr[0] != '\0') {
		f9_answer_tag = f9_ev.kind == HELPER_ROM_KIND_NIC ? "DELETE" :
		    "EVICT";
		f9_answer_at[0] = '\0';
		if (sym == XKB_KEY_y && real && panel_real && panel_drawn) {
			(void)strlcpy(addr, f9_ev.addr, sizeof(addr));
			privsep_async_gpu_revoke(&f9_ev, f9_evict_done, addr);
			f9_ev.addr[0] = '\0';	/* asked: no more */
			return (true);
		} else
			(void)strlcpy(f9_answer, "not evicted",
			    sizeof(f9_answer));
		warnx("panel 9: %s: %s", f9_ev.addr, f9_answer);
		f9_ev.addr[0] = '\0';
		f9_answer_new = true;
		f9_sample();
		panel_draw();
		return (true);
	}
	if (sym != XKB_KEY_Delete)
		return (false);
	if (!real || !panel_real || !panel_drawn) {
		warnx("panel 9: a client's keyboard evicts nothing");
		return (true);
	}
	f9_answer_tag = "EVICT";
	f9_answer[0] = '\0';
	/* A record's row of the records' table: its record. */
	if (!f9_roms_ok || f9_view_rec(&f9v, &f9t) < 0)
		(void)strlcpy(f9_answer, "no record", sizeof(f9_answer));
	else
		f9_ev = f9_roms.r[f9_view_rec(&f9v, &f9t)];
	f9_appr_build();
	panel_draw();
	return (true);
}

/*
 * y on a row's detail, after a sample of now confirmed it (f9_detail_
 * confirm): its ROM approved (GPU_APPROVE, its ids, so another card
 * there is refused too); a NIC measured or approved (NIC_MEASURE); the
 * answer into f9_answer.
 */
/*
 * An act's answer in f9_answer: said, shown on this sample's lines (gone
 * at the next), F9 sampled again.
 */
static void
f9_acted(void)
{
	warnx("panel 9: %s: %s", f9_ans.addr, f9_answer);
	f9_answer_tag = f9_ans.tag;
	(void)strlcpy(f9_answer_at, f9_ans.addr, sizeof(f9_answer_at));
	f9_answer_new = true;
	f9_sample();
	if (panel_open == 9)
		panel_draw();
}

static uint32_t	f9_act_act;	/* NIC_MEASURE's act asked */

/* GPU_APPROVE's answer (arg non-NULL), or NIC_MEASURE's. */
static void
f9_act_done(int rc, const char *err, void *arg)
{
	(void)err;
	if (arg != NULL)
		(void)strlcpy(f9_answer, gpu_approve_words(rc < 0 ||
		    rc > HELPER_APPROVE_MAX ? HELPER_APPROVE_MAX + 1 :
		    (uint32_t)rc), sizeof(f9_answer));
	else
		f9_meas_answer(f9_answer, sizeof(f9_answer), f9_act_act,
		    rc < 0 || rc > HELPER_NICM_MAX ? -1 : rc, f9_gs_ok ?
		    &f9_gs : NULL, f9_ans.addr);
	f9_acted();
}

/* The act asked, never waited on; its answer to f9_act_done. */
static void
f9_act(const struct f9_detail *d)
{
	static int	rom;

	if (d->ask_act == F9_ACT_ROM) {
		privsep_async_gpu_approve(d->addr, d->ask_vendor,
		    d->ask_device, f9_ans.pass, f9_act_done, &rom);
		return;
	}
	f9_act_act = d->ask_act == F9_ACT_NIC ? HELPER_NICM_APPROVE :
	    HELPER_NICM_START;
	privsep_async_nic_measure(f9_act_act, d->addr, d->ask_vendor,
	    d->ask_device, f9_act_done, NULL);
}

/*
 * A key on a row's detail (f9_detail_press).  On a row with an act
 * (F9_ACT_*: a GPU whose ROM waits, a NIC not measured, one measured),
 * Enter asks; y then does it, any other key asks no more; a ROM's asks
 * the screen's password, Enter sends it.  A real
 * keyboard's alone, on an F9 a real keyboard opened and drew, as F10's
 * Enter.  Before it acts, F9 samples again: the card asked about must
 * still have that act at its address.  Up, Down, Page Up and Page Down
 * scroll it.
 */
static void
f9_detail_keys(xkb_keysym_t sym, const char *utf8, size_t utf8_len,
    bool real)
{
	int	key;

	key = sym == XKB_KEY_Up ? F9_UP : sym == XKB_KEY_Down ? F9_DOWN :
	    sym == XKB_KEY_Prior ? F9_PGUP : sym == XKB_KEY_Next ? F9_PGDN :
	    sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter ? F9_ENTER :
	    sym == XKB_KEY_BackSpace ? F9_BACK :
	    sym == XKB_KEY_y ? F9_YES : F9_OTHER;
	switch (f9_detail_press(&f9d, key, utf8, utf8_len, real &&
	    panel_real && panel_drawn, panel_width, panel_body)) {
	case F9_DK_DRAW:
		panel_draw();
		break;
	case F9_DK_REFUSED:
		warnx("panel 9: a client's keyboard approves nothing");
		break;
	case F9_DK_NO:
		warnx("panel 9: %s: not %s", f9d.addr,
		    f9d.ask_act == F9_ACT_MEASURE ? "measured" : "approved");
		f9_sample();
		panel_draw();
		break;
	case F9_DK_APPROVE:
		/* A sample asked now; once in, confirmed, then acted on. */
		ans_f9_yes(&f9_ans, f9d.addr, f9d.ask_act, f9d.ask_vendor,
		    f9d.ask_device, f9d.pw.pass);
		ans_pass_clear(&f9d.pw);
		f9_sample();
		panel_draw();
		break;
	}
}

/*
 * A key on F9: Up and Down select a record's row or a device's, one
 * list, the lines scrolled to it; Enter opens it; m opens a network
 * card not measured and asks to measure it; Page Up and Page Down
 * scroll a page; only a real keyboard's on an F9 a real keyboard
 * opened, as F1's.
 * Opened, f9_detail_keys; Esc (panel_key) goes back.
 */
static void
f9_key(xkb_keysym_t sym, const char *utf8, size_t utf8_len, bool real)
{
	bool	m;
	int	key, dev = f9_view_dev(&f9v, &f9t);

	if (panel_real && !real) {
		warnx("panel 9: a client's keyboard cannot scroll");
		return;
	}
	if (f9d.addr[0] != '\0') {
		f9_detail_keys(sym, utf8, utf8_len, real);
		return;
	}
	if (f9_evict_key(sym, real))
		return;
	m = sym == XKB_KEY_m && dev >= 0 && f9t.d[dev].meas == F9_MEAS_CAN;
	/* Enter on a record's row: its record. */
	if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
	    f9_detail_rec(&f9d, f9_roms_ok ? &f9_roms : NULL,
	    f9_view_rec(&f9v, &f9t)) == 0) {
		ans_f9_cancel(&f9_ans);
		warnx("panel 9: opening record %s", f9d.addr);
		f9_answer[0] = f9_answer_at[0] = '\0';
		f9_appr_build();
		f9_detail_sample();
		panel_draw();
		return;
	}
	ans_f9_cancel(&f9_ans);	/* any open: a y before was not for it */
	if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || m) &&
	    f9_detail_open(&f9d, &f9t, dev) == 0) {
		warnx("panel 9: opening device %s", f9d.addr);
		f9_answer[0] = f9_answer_at[0] = '\0';
		f9_appr_build();
		f9_detail_sample();
		/* m: the measure asked, as Enter on the row opened asks. */
		if (m && f9d.act == F9_ACT_MEASURE)
			(void)f9_detail_press(&f9d, F9_ENTER, NULL, 0, real &&
			    panel_real && panel_drawn, panel_width,
			    panel_body);
		panel_draw();
		return;
	}
	key = sym == XKB_KEY_Up ? F9_UP : sym == XKB_KEY_Down ? F9_DOWN :
	    sym == XKB_KEY_Prior ? F9_PGUP : sym == XKB_KEY_Next ? F9_PGDN : 0;
	if (key != 0 && f9_view_key(&f9v, &f9t, f9_rows(), f9_part(), key))
		panel_draw();
}

/*
 * About, line i (0..4): the version (mk/version.mk), the commit's
 * date, the kernel, the world's name (outside words, escaped when drawn),
 * the BIOS and the microcode (FW_STATUS, read as F1 opens).  F1's
 * About ("about goes in help").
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
 * F1 help: the window manager explained, live.  "keys" is every binding the
 * compositor holds when F1 opens, its chord and its action's line (the action
 * table's, scrotwmos.conf(5)'s words); the tutorial names the key each step
 * is bound to now; the rest is the man page's text and the dom0's own.  Up
 * and Down move between the sections, Page Up and Page Down scroll the one
 * selected.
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
	"F2   top: the sessions, the GPU engines; Enter opens one",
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
	"To end a world's session: F2, select it, d, y.  Its",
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

static struct helper_tm_status	f11_st_in;	/* the reply, as it comes */
static struct helper_disk_status f11_ds_in;	/* DISK_STATUS's, for it */
static struct helper_tm_rows	f11_rows_in;	/* TM_LIST's, as it comes */
/* What the state and the browse page out were asked for. */
static struct ans_for	f11_st_for, f11_page_for;
static void	f11_sample(void);
static void	f11_page(void);

/* TM_LIST's reply: 0 the page, 1 being read, -1 refused (err). */
static void
f11_page_done(int rc, const char *err, void *arg)
{
	(void)arg;
	/* Asked for another page than F11 shows now: dropped, asked again. */
	if (!ans_for_same(&f11_page_for, f11.session, f11.share,
	    (long long)f11.hour, f11.path, (long long)f11.top)) {
		if (f11_wants_list(&f11))
			f11_page();
		return;
	}
	if (rc == 0 && f11_rows_in.reading)
		rc = 1;
	else if (rc > 0)
		rc = -1;
	f11.rows = f11_rows_in;
	f11_listed(&f11, rc, err);
	if (rc < 0)
		warnx("panel 11: the point's directory: %s", err);
	else if (rc == 0)
		warnx("panel 11: a page of the point: %u of %u rows",
		    f11.rows.n, f11.rows.count);
	if (panel_open == 11)
		panel_draw();
}

/* The browse page F11 wants, from the monitor, never waited on. */
static void
f11_page(void)
{
	if (privsep_async_pending(f11_page_done))
		return;
	ans_for_set(&f11_page_for, f11.session, f11.share, (long long)f11.hour,
	    f11.path, (long long)f11.top);
	privsep_async_tm_list(f11.session, f11.share, f11.hour, f11.path,
	    (uint32_t)f11.top, &f11_rows_in, f11_page_done, NULL);
}

/* TM_STATUS's reply: the state. */
static void
f11_sample_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	/* Asked for another session than F11 shows now: dropped, asked. */
	if (!ans_for_same(&f11_st_for, f11.session, f11.share, 0, NULL, 0)) {
		f11_sample();
		return;
	}
	f11.ok = rc == 0 && f11.session[0] != '\0';
	if (f11.ok)
		f11.st = f11_st_in;
	else
		memset(&f11.st, 0, sizeof(f11.st));
	f11_sampled(&f11);
	if (f11_wants_list(&f11))
		f11_page();
	if (panel_open == 11)
		panel_draw();
}

/* DISK_STATUS's reply: the world's sessions, the Disaster recovery's. */
static void
f11_disks_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	f11_disks(&f11, &f11_ds_in, rc == 0);
	if (panel_open == 11)
		panel_draw();
}

/*
 * F11's session's state asked, never waited on, none for a workspace
 * with no session; and the world's sessions, for Disaster recovery.
 */
static void
f11_sample(void)
{
	if (!privsep_async_pending(f11_disks_done))
		privsep_async_disk_status(&f11_ds_in, f11_disks_done, NULL);
	if (privsep_async_pending(f11_sample_done))
		return;
	if (f11.session[0] == '\0') {
		f11.ok = false;
		memset(&f11.st, 0, sizeof(f11.st));
		f11_sampled(&f11);
		return;
	}
	ans_for_set(&f11_st_for, f11.session, f11.share, 0, NULL, 0);
	privsep_async_tm_status(f11.session, f11.share, &f11_st_in,
	    f11_sample_done, NULL);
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

/* An F11 act's answer: the mode it answers, and its line's kind. */
static struct {
	uint32_t	mode;
	int		kind;		/* F11_SET, _MOUNT, _NOW, _MAKE */
	struct ans_for	f;		/* asked for */
} f11_act_ctx;

static void
f11_act_done(int rc, const char *err, void *arg)
{
	const char	*ok;

	(void)arg;
	/* Asked for another F11 than this one now: said, never applied. */
	if (!ans_for_same(&f11_act_ctx.f, f11.session, f11.share, 0, NULL,
	    0)) {
		warnx("panel 11: %s: an answer for a session no longer shown: "
		    "%s", f11_act_ctx.f.session, rc == 0 ? "done" : err);
		return;
	}
	rc = rc == 0 ? 0 : -1;
	f11_answer(&f11, f11_act_ctx.mode, rc, err);
	switch (f11_act_ctx.kind) {
	case F11_MOUNT:
		ok = f11_act_ctx.mode == HELPER_TM_OPEN ? "a mount asked" :
		    "an unmount asked";
		break;
	case F11_NOW:
		ok = f11_act_ctx.mode == HELPER_TM_TAKE ? "a point asked" :
		    "a consolidate asked";
		break;
	case F11_MAKE:
		ok = f11.msg[0] != '\0' ? f11.msg : "a place asked";
		break;
	default:
		ok = f11.msg;
		break;
	}
	warnx("panel 11: %s", rc != 0 ? f11.msg : ok);
	f11_sample();
	if (panel_open == 11)
		panel_draw();
}

/* An F11 act about to be asked: what its answer answers, for whom. */
static void
f11_act_sent(uint32_t mode, int kind)
{
	f11_act_ctx.mode = mode;
	f11_act_ctx.kind = kind;
	ans_for_set(&f11_act_ctx.f, f11.session, f11.share, 0, NULL, 0);
}

static void
f11_key(xkb_keysym_t sym, const char *utf8, size_t utf8_len,
    enum key_trust key)
{
	uint32_t	asked = f11.ask;

	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 11: a client's keyboard cannot use F11");
		return;
	}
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
		f11_act_sent(asked, F11_SET);
		privsep_async_tm_set(f11.session, f11.share, asked,
		    asked == HELPER_TM_DELETE ? f11.count : 0, f11.pw.pass,
		    f11_act_done, NULL);
		break;
	case F11_MOUNT:
		panel_draw();
		f11_act_sent(f11.mount, F11_MOUNT);
		privsep_async_tm_point(f11.session, f11.share, f11.mount,
		    f11.hour, f11_act_done, NULL);
		break;
	case F11_NOW:
		panel_draw();
		f11_act_sent(f11.now, F11_NOW);
		privsep_async_tm_point(f11.session, f11.share, f11.now, 0,
		    f11_act_done, NULL);
		break;
	case F11_MAKE:
		panel_draw();
		f11_act_sent(HELPER_TM_PLACE, F11_MAKE);
		privsep_async_tm_place(f11.session, f11.share, f11.dev,
		    f11.pw.pass, f11_act_done, NULL);
		break;
	}
	panel_draw();
}

/*
 * The iconified windows (MOD+Shift+W), a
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

/* A setting's save answered: not saved, the row says why. */
static void
f12_told(int rc, const char *err)
{
	if (rc != 0) {
		warnx("panel 12: not saved: %s", err);
		(void)snprintf(f12_msg, sizeof(f12_msg), "Not saved: %.*s",
		    (int)(sizeof(f12_msg) - sizeof("Not saved: ")), err);
	}
	if (panel_open == 12)
		panel_draw();
}

static void
f12_key(xkb_keysym_t sym, enum key_trust key)
{
	struct keys_settings	s;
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
	if (settings_set(&s, f12_told) != 0)
		(void)snprintf(f12_msg, sizeof(f12_msg), "Not saved: busy");
	panel_draw();
}

/*
 * The open screen's own keys and *state, its PANEL_* now; NULL, a screen
 * not on wl_fscreen.h yet.  The help page's, those it was opened on.
 */
static const struct panel_keys *
panel_keys_now(int *state)
{
	if (panel_open != 2)
		return (NULL);
	if (f2_open[0] != '\0') {
		*state = PANEL_S_BACK | (f2p_n > 0 ? PANEL_S_ROWS : 0) |
		    (f2p_n > f2p_shown() ? PANEL_S_SCROLLS : 0);
		return (&f2_keys_session);
	}
	if (f2e_open[0] != '\0') {
		*state = PANEL_S_BACK | (f2e_count() > f2e_shown() ?
		    PANEL_S_SCROLLS : 0);
		return (&f2_keys_engine);
	}
	*state = (f2_rows() > 0 ? PANEL_S_ROWS : 0) |
	    (f2_lines() - 2 > f2_shown() ? PANEL_S_SCROLLS : 0) |
	    (f2_sel < f2_n && f2[f2_sel].up ? F2_S_ENDS : 0);
	return (&f2_keys_list);
}

/*
 * The open screen's selected row, its line as panel_words numbers them,
 * drawn inverse; -1 none, or a screen not on wl_fscreen.h yet.
 */
static int
panel_sel_line(void)
{
	if (panel_open != 2 || panel_help != NULL)
		return (-1);
	if (f2_open[0] != '\0')
		return (f2p_n > 0 ? 5 + f2p_sel - f2p_top() : -1);
	if (f2e_open[0] != '\0' || f2_rows() == 0)
		return (-1);
	return (f2_sel_line());
}

/*
 * F2's popup answered: y ends the session named when d asked, the
 * existing DESTROY, only a real keyboard's on a drawn F2 a real keyboard
 * opened; any other key keeps it.
 */
static void
f2_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	(void)utf8;
	(void)len;
	(void)arg;
	if (a == PANEL_YES && panel_may_act(trust, KEY_REAL,
	    panel_real, panel_drawn)) {
		warnx("panel 2: ending session %s", f2_pop.name);
		(void)session_bus_end(f2_pop.name);
		f2_sample();
	} else
		warnx("panel 2: session %s kept", f2_pop.name);
	panel_pop = NULL;
	panel_draw();
}

/*
 * Line 0, a screen with a key table's keys line: the popup's keys while
 * one is up, else its keys from the one shown first, a new state's from
 * its first.
 */
static void
panel_keys_words(char *raw, size_t len, const struct panel_keys *k,
    int state)
{
	if (k != keys_was) {
		keys_was = k;
		keys_first = 0;
	}
	if (panel_pop != NULL)
		panel_popup_keys(raw, len, panel_pop);
	else
		keys_right = panel_keys_line(raw, len, k, state, panel_width,
		    &keys_first);
}

/* The help page's lines, its header in, from line 1. */
static int
help_lines(void)
{
	char	raw[PANEL_RAW];

	return (panel_help_line(raw, sizeof(raw), panel_help, help_state,
	    panel_width, 0));
}

/* Line idx of panel n into raw; "" for none. */
static void
panel_words(char *raw, size_t len, int n, int idx)
{
	const struct panel_keys	*k;
	int			 state;

	raw[0] = '\0';
	if (panel_help != NULL) {
		if (idx == 0)
			panel_help_keys(raw, len, help_lines() - 1 >
			    panel_body - 1 ? PANEL_S_SCROLLS : 0);
		else
			(void)panel_help_line(raw, len, panel_help, help_state,
			    panel_width, idx - 1);
		return;
	}
	if (idx == 0 && (k = panel_keys_now(&state)) != NULL) {
		panel_keys_words(raw, len, k, state);
		return;
	}
	switch (n) {
	case 1:
		f1_line(raw, len, idx);
		break;
	case 2:
		if (f2_open[0] != '\0')
			f2_detail_line(raw, len, idx);
		else if (f2e_open[0] != '\0')
			f2e_line(raw, len, idx, f2e_open, &f2g_was, &f2g_now,
			    f2e_top);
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
 * font stays sharp.  Through panel_text, safe_text's, markup off.  0, or -1 when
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
	panel_text(esc, sizeof(esc), raw, w);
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
 * A status on the body's bottom border, right, where the eye is: a
 * screen's own, or panel_more's.
 */
static void
panel_foot(const struct panel_grid *g, const char *what)
{
	char	raw[PANEL_RAW];
	int	w;

	(void)snprintf(raw, sizeof(raw), " %s ", what);
	w = (int)strlen(raw);
	if (g->rows < 3 || g->cols - 3 - w < 0)
		return;
	(void)panel_put(g, g->rows - 2, g->cols - 3 - w, w, raw, PANEL_GREEN,
	    PANEL_BLACK);
}

/* A panel that scrolls marks that it has more, on the foot. */
static void
panel_more(const struct panel_grid *g, bool above, bool below)
{
	char	raw[32];

	if (!above && !below)
		return;
	(void)snprintf(raw, sizeof(raw), "more %s%s%s", above ? "above" :
	    "", above && below ? " and " : "", below ? "below" : "");
	panel_foot(g, raw);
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
 * a dim axis; on the selected row, inverse, black on its green.  Rects,
 * not glyphs: safe_text lets no byte past ASCII by.
 */
static void
panel_graph(const struct panel_grid *g, int row, int col, const int *hist,
    int n, int max, const float fg[4], const float dim[4])
{
	static const float	ink[4] = { 0, 0, 0, 1 };
	int			cells, w, h, hh, x0, x, bw, base, i, lead;

	if (row == sel_row)
		fg = dim = ink;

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
			/* Its line, 2 + j, scrolled; opened, line 2. */
			r = f2_open[0] != '\0' ? 6 : 6 + j - f2_top;
			if (!f2[j].up || r < 6 || r > g->rows - 3 ||
			    f2e_open[0] != '\0' ||
			    (f2_open[0] != '\0' &&
			    strcmp(f2[j].name, f2_open) != 0))
				continue;
			for (i = 0, max = 1000; i < f2[j].nhist; i++)
				if (f2[j].hist[i] > max)
					max = f2[j].hist[i];
			panel_graph(g, r, f2_open[0] != '\0' ? 20 :
			    F2_GRAPH_COL, f2[j].hist, f2[j].nhist, max, fg,
			    dim);
		}
	/*
	 * The GPU's engines, on their rows of the list; an engine opened, on
	 * its busy's line; the scale 100 %.
	 */
	if (panel_open == 2 && f2_open[0] == '\0')
		for (j = 0; j < (int)f2g_now.neng; j++) {
			const int	*h;
			int		 hn;

			if (f2e_open[0] != '\0' &&
			    strcmp(f2e_open, f2g_now.eng[j].name) != 0)
				continue;
			r = f2e_open[0] != '\0' ? 4 + F2E_GRAPH :
			    5 + f2_gpu_head() + j - f2_top;
			if (r < 6)
				continue;
			if (r > g->rows - 3)
				break;
			if ((h = gpu_top_hist_of(&f2g_hist,
			    f2g_now.eng[j].name, &hn)) != NULL)
				panel_graph(g, r, f2e_open[0] != '\0' ? 20 :
				    F2_GRAPH_COL, h, hn, 1000, fg, dim);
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
			    f5_nrow, f5_top, &j) != PANEL_NET_ROW ||
			    f5_row[j].tag < 0)
				continue;
			f = &f5_ring[f5_row[j].tag];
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
	if (f8_temp_name[0] != '\0')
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
 * Draw the open panel over its whole output: a black cover; a grid of the bar
 * font's cells scaled to the output; the title bar, inverse, with the panel's
 * name, the alerts waiting, the world and the clock; the tabs F1..F12; a
 * border round the body; the panel's lines inside it and its keys on the hint
 * line at the foot.  Every line goes through safe_text, drawn with markup
 * off.  Drawn anew on open, on a layout change, and once a second while open,
 * for the clock.
 */
static void
panel_draw(void)
{
	struct panel_grid	 g;
	struct wlr_output	*o;
	struct wlr_box		 box;
	struct panel_box	 pbox;
	struct tm		 tm;
	time_t			 now;
	char			 raw[PANEL_RAW], left[PANEL_RAW], right[PANEL_RAW];
	char			 tab[32], world[SWM_SESSION_NAME_MAX];
	char			 clock[32];
	float			 green[4], black[4], dim[4];
	const float		 shade[4] = { 0, 0, 0, 0.6f };
	int			 i, c, r, w, t, fit, x0, x1, y0, y1, nl, step, skip;
	int			 hold, idx, sel;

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
	now = time(NULL);
	clock[0] = '\0';
	if (localtime_r(&now, &tm) != NULL)
		(void)strftime(clock, sizeof(clock), "%H:%M:%S %Z", &tm);
	panel_session(world, sizeof(world));
	panel_title_right(right, sizeof(right), guru_waiting(), world, clock);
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
	 * The body: the panel's lines from row 5 to g.rows - 3, one row
	 * apart (F8, F10 and F12 two; F8's firmware one); its line 0, its
	 * keys, on the hint line at the foot.  F1 and F9 page by the body's height, F3 asks for
	 * more than it holds and draws the newest that fit; what each
	 * scrolls to is marked at the body's foot.
	 */
	panel_body = g.rows - PANEL_EDGE;	/* g.rows >= 8 here */
	panel_width = g.cols - 6;
	nl = panel_help != NULL ? 1 + help_lines() :
	    panel_open == 1 || panel_open == 9 ||
	    panel_open == PANEL_UNICONIFY ? 1 + panel_body :
	    panel_open == 3 ? F3_LINES :
	    panel_open == 4 ? F4_LINES :
	    panel_open == 2 ? (f2_open[0] != '\0' ? F2_DLINES :
	    f2e_open[0] != '\0' ? F2E_LINES : f2_lines()) :
	    panel_open == 6 ? (f6_open[0] != '\0' ? F6_DLINES : F6_LINES) :
	    panel_open == 7 ? (f7d.port[0] != '\0' ? 1 + F7_DLINES :
	    F7_LINES) : panel_open == 8 ? F8_LINES :
	    panel_open == 11 ? F11_LINES :
	    panel_open == 12 ? F12_LINES : panel_open == 5 ? F5_LINES :
	    PANEL_LINES;
	step = panel_open == 8 || panel_open == 10 || panel_open == 12 ? 2 :
	    1;
	/* F2's list scrolls under its header, line 1, held. */
	hold = 0;
	skip = panel_open == 3 && f3_ok && panel_help == NULL ?
	    (int)(f3.n - f3_shown()) : 0;
	if (panel_help != NULL) {	/* under its header, held */
		help_top = panel_step(help_top, 0, help_lines() - panel_body);
		hold = 1;
		skip = help_top;
	}
	if (panel_open == 2 && f2_open[0] == '\0' && f2e_open[0] == '\0' &&
	    panel_help == NULL) {
		f2_scroll();
		hold = 1;
		skip = f2_top;
	}
	sel = panel_sel_line();
	sel_row = -1;
	for (i = 0; i < nl - skip; i++) {
		idx = i <= hold ? i : i + skip;
		panel_words(raw, sizeof(raw), panel_open, idx);
		if (raw[0] == '\0')
			continue;
		r = i == 0 ? g.rows - 1 : 5 + (i - 1) * step;
		if (panel_open == 8 && i > F8_SENS_LINE)	/* one row apart */
			r = 5 + (F8_SENS_LINE - 1) * step + i - F8_SENS_LINE;
		if (r > g.rows - 3 && i != 0)
			break;
		if (i != 0 && idx == sel)
			sel_row = r;
		if (panel_put(&g, r, i == 0 ? 2 : 3, g.cols - 6, raw,
		    i == 0 ? PANEL_DIM : idx == sel ? PANEL_BLACK : PANEL_GREEN,
		    idx == sel ? PANEL_GREEN : PANEL_BLACK) == 0)
			panel_drawn = true;
	}
	if (panel_help != NULL) {	/* the help page: its marks alone */
		panel_more(&g, help_top > 0, help_top + panel_body <
		    help_lines());
		return;
	}
	if (panel_open == 3 && f3_ok)
		panel_more(&g, f3_back + f3_shown() < f3.total, f3_back > 0);
	else if (panel_open == 2 && f2e_open[0] != '\0')
		panel_more(&g, f2e_top > 0, f2e_top + f2e_shown() <
		    f2e_count());
	else if (panel_open == 2 && f2_open[0] != '\0')
		panel_more(&g, f2p_top() > 0, f2p_top() + f2p_shown() < f2p_n);
	else if (panel_open == 2)
		panel_more(&g, f2_top > 0, 1 + f2_top + f2_shown() <
		    f2_lines() - 1);
	else if (panel_open == 9) {
		bool	above, below;

		if (f9d.addr[0] != '\0')
			f9_detail_more(&f9d, panel_width, panel_body, &above,
			    &below);
		else
			f9_view_more(&f9v, &f9t, f9_rows(), f9_part(), &above,
			    &below);
		panel_more(&g, above, below);
	} else if (panel_open == 5 && f5_ok && f5_cut()) {
		int	top = panel_net_top(f5_top_first(), panel_body,
			    f5_nrow, f5_top);

		panel_more(&g, top > 0, top + panel_body - f5_top_first() <
		    f5_nrow);
	} else if (panel_open == 1 && f1_sel != F1_ABOUT)
		panel_more(&g, f1_top > 0, f1_top + f1_rows() < f1_text_len());
	else if (panel_open == PANEL_UNICONIFY) {
		struct un_rows	u;
		int		top;

		(void)un_list(&u);
		top = un_top(&u);
		panel_more(&g, top > 0, top + panel_body < u.n);
	}
	panel_graphs(&g, green, dim);

	/* A popup: over all of it dimmed, centred across and down. */
	if (panel_pop != NULL) {
		panel_rect(g.px, g.py, g.cols * g.cw * g.k, g.rows * g.lh * g.k,
		    shade);
		panel_popup_box(&pbox, panel_pop, g.cols - 4, g.rows -
		    PANEL_EDGE + 1);
		panel_box_at(&pbox, g.rows - PANEL_EDGE + 1, g.cols, &r, &c);
		r += 4;		/* the body's, inside its border */
		for (i = 0; i < pbox.n; i++)
			(void)panel_put(&g, r + i, c, pbox.w, pbox.line[i],
			    PANEL_GREEN, PANEL_BLACK);
	}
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
	f2_gpu_sample(panel_open == 2);
	if (panel_open == 2 && f2_open[0] != '\0')
		f2_proc_sample();
	if (panel_open == 2 && f2e_open[0] != '\0')
		f2e_clamp();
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
	else if (panel_open == 9 && f9t.measuring)
		f9_sample();	/* a NIC's measure, step by step */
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
 * A key on F2: Up and Down select a row, PgUp and PgDn a page of them; d
 * asks to end a session and y ends it, the existing DESTROY, only when a
 * real keyboard opened the panel and pressed both.  Enter ends nothing:
 * it is the key a person presses for "done".
 */
static void
f2_key(xkb_keysym_t sym, enum key_trust key)
{
	int	d;

	/* On an F2 a real keyboard opened, no client moves the selection. */
	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 2: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	/* An engine opened: Up and Down scroll its processes. */
	if (f2e_open[0] != '\0') {
		d = sym == XKB_KEY_Up ? -1 : sym == XKB_KEY_Down ? 1 :
		    sym == XKB_KEY_Prior ? -f2e_shown() :
		    sym == XKB_KEY_Next ? f2e_shown() : 0;
		if (d == 0)
			return;
		f2e_top = panel_step(f2e_top, d, f2e_count() - f2e_shown());
		panel_draw();
		return;
	}
	/* Opened on a session: its processes, as the list's rows. */
	if (f2_open[0] != '\0') {
		d = sym == XKB_KEY_Up ? -1 : sym == XKB_KEY_Down ? 1 :
		    sym == XKB_KEY_Prior ? -f2p_shown() :
		    sym == XKB_KEY_Next ? f2p_shown() : 0;
		if (d == 0)
			return;
		f2p_sel = panel_step(f2p_sel, d, f2p_n - 1);
		panel_draw();
		return;
	}
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (f2_sel >= f2_n && f2_sel < f2_rows()) {
			(void)strlcpy(f2e_open, f2g_now.eng[f2_sel - f2_n].name,
			    sizeof(f2e_open));
			warnx("panel 2: opening engine %s", f2e_open);
			f2e_top = 0;
			break;
		}
		if (f2_sel >= f2_n)
			return;
		(void)strlcpy(f2_open, f2[f2_sel].name, sizeof(f2_open));
		warnx("panel 2: opening session %s", f2_open);
		f2p_n = f2p_sel = 0;
		f2p_ms = session_now_ms();
		f2_proc_sample();
		break;
	case XKB_KEY_Up:
		f2_sel = panel_step(f2_sel, -1, f2_rows() - 1);
		break;
	case XKB_KEY_Down:
		f2_sel = panel_step(f2_sel, 1, f2_rows() - 1);
		break;
	case XKB_KEY_Prior:
		f2_sel = panel_step(f2_sel, -f2_shown(), f2_rows() - 1);
		break;
	case XKB_KEY_Next:
		f2_sel = panel_step(f2_sel, f2_shown(), f2_rows() - 1);
		break;
	case XKB_KEY_d:
		if (key == KEY_PROGRAM || !panel_real) {
			warnx("panel 2: a client's keyboard cannot end a "
			    "session");
			return;
		}
		if (!panel_drawn) {
			warnx("panel 2: not drawn; nothing ended");
			return;
		}
		if (f2_sel >= f2_n || !f2[f2_sel].up) {
			warnx("panel 2: nothing running to end");
			return;
		}
		warnx("panel 2: asking to end session %s", f2[f2_sel].name);
		f2_end_confirm(&f2_pop, f2[f2_sel].name, f2[f2_sel].pids,
		    f2[f2_sel].mem);
		f2_pop.p.answer = f2_answer;
		panel_pop = &f2_pop.p;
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
 * The device f7d opened, read once: the inputs the compositor was handed,
 * whether F7 removed it, and the monitor's stamp -- asked only while its
 * strings read without a probe's lock (f7_detail_safe), as the monitor
 * reads them to match.
 */
static void
f7_detail_fill_now(int kept)
{
	const struct input_rec	*rec;
	struct f7_take		 take[INPUT_RECS];
	int			 i, n;
	bool			 removed = false;

	rec = input_recs(&n);
	for (i = 0; i < n && i < INPUT_RECS; i++) {
		take[i].sysname = rec[i].sysname;
		take[i].refused = rec[i].refused;
		take[i].gone = rec[i].gone;
	}
	for (n = 0; n < f7_ngone; n++)
		if (strcmp(f7_gone[n], f7d.port) == 0)
			removed = true;
	f7_detail_fill(&f7d, "/sys", take, i, removed, kept);
}

static char	f7_kept_port[sizeof(f7d.port)];	/* KEPT asked of */
static int	f7_kept_last = F7_KEPT_UNREAD;	/* its last answer */

/* DEVICE KEPT's answer: the detail filled, if its device is still open. */
static void
f7_kept_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	if (strcmp(f7d.port, f7_kept_port) != 0)
		return;
	f7_kept_last = rc == 0 ? F7_KEPT : F7_KEPT_NONE;
	f7_detail_fill_now(f7_kept_last);
	if (panel_open == 7)
		panel_draw();
}

/*
 * The open device's detail: filled at once, kept as last answered for
 * it (else unread), then asked of the monitor (DEVICE KEPT), never
 * waited on (f7_kept_done).
 */
static void
f7_detail_sample(void)
{
	if (strcmp(f7d.port, f7_kept_port) != 0)
		f7_kept_last = F7_KEPT_UNREAD;
	f7_detail_fill_now(f7_kept_last);
	if (!f7_detail_safe("/sys", f7d.port) ||
	    privsep_async_pending(f7_kept_done))
		return;
	(void)strlcpy(f7_kept_port, f7d.port, sizeof(f7_kept_port));
	(void)privsep_async_device(f7d.port, HELPER_DEVICE_KEPT, 0,
	    f7_kept_done, NULL);
}

/*
 * F7's DEVICE acts' answers, never waited on: the act and its port and
 * id, as asked (f7_act_ctx).
 */
static struct {
	uint32_t	mode;
	uint32_t	id;
	char		port[sizeof(f7d.port)];
} f7_act_ctx;

static void
f7_act_done(int rc, const char *err, void *arg)
{
	uint32_t	id = f7_act_ctx.id;

	(void)err;
	(void)arg;
	switch (f7_act_ctx.mode) {
	case HELPER_DEVICE_SCAN:
		if (rc != 0) {
			warnx("panel 7: the monitor refused the scan");
			return;
		}
		warnx("panel 7: scanning for %d s", F7_SCAN_MS / 1000);
		f7_scan_until = session_now_ms() + F7_SCAN_MS;
		f7_ngone = 0;		/* a rescan brings them back */
		f7_sel = 0;
		f7_mark[0] = '\0';
		break;
	case HELPER_DEVICE_ACCEPT:
		warnx("panel 7: usb %s %04x:%04x: %s", f7_act_ctx.port,
		    id >> 16, id & 0xffff, rc == 0 ? "accepted" :
		    "the monitor refused it");
		break;
	case HELPER_DEVICE_REMOVE:
		if (rc != 0) {
			warnx("panel 7: usb %s %04x:%04x: the monitor refused "
			    "it", f7_act_ctx.port, id >> 16, id & 0xffff);
			return;
		}
		warnx("panel 7: usb %s %04x:%04x: removed", f7_act_ctx.port,
		    id >> 16, id & 0xffff);
		if (f7_ngone < F7_USBS)
			(void)strlcpy(f7_gone[f7_ngone++], f7_act_ctx.port,
			    sizeof(f7_gone[0]));
		break;
	default:
		return;
	}
	if (panel_open == 7) {
		f7_sample();
		panel_draw();
	}
}

/* DEVICE END's answer. */
static void
f7_end_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	if (rc != 0)
		warnx("panel 7: the monitor did not end the scan");
}

/* A DEVICE act asked of port, never waited on; one out, refused. */
static void
f7_act(uint32_t mode, const char *port, uint32_t id)
{
	if (privsep_async_pending(f7_act_done)) {
		warnx("panel 7: busy: the last act not answered yet");
		return;
	}
	f7_act_ctx.mode = mode;
	f7_act_ctx.id = id;
	(void)strlcpy(f7_act_ctx.port, port, sizeof(f7_act_ctx.port));
	privsep_async_device(port, mode, id, f7_act_done, NULL);
}

/*
 * A key on F7, a real keyboard's only on an F7 a real keyboard opened: Up and
 * Down mark a USB device; d removes the one marked if it has its driver,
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
	if (f7d.port[0] != '\0')
		return;			/* a device open: Esc alone */
	if (f7_sel < f7u_n)
		id = (f7u[f7_sel].vid & 0xffff) << 16 |
		    (f7u[f7_sel].pid & 0xffff);
	switch (sym) {
	case XKB_KEY_r:
		f7_act(HELPER_DEVICE_SCAN, "", 0);
		return;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if ((now >= f7_scan_until || f7_sel >= f7u_wait) &&
		    f7_sel < f7u_n &&
		    f7_detail_open(&f7d, f7u[f7_sel].port) == 0) {
			warnx("panel 7: opening usb %s", f7d.port);
			f7_detail_sample();
			panel_draw();
			return;
		}
		if (now >= f7_scan_until || f7_sel >= f7u_wait)
			return;
		/* The id drawn: the monitor refuses another at the port. */
		f7_act(HELPER_DEVICE_ACCEPT, f7u[f7_sel].port, id);
		return;
	case XKB_KEY_d:
		if (f7_sel < f7u_wait || f7_sel >= f7u_n)
			return;
		f7_act(HELPER_DEVICE_REMOVE, f7u[f7_sel].port, id);
		return;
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
	if (session_now_ms() < f7_scan_until)
		privsep_async_device("", HELPER_DEVICE_END, 0, f7_end_done,
		    NULL);
	f7_scan_until = 0;
}

/* SENSOR_STATUS with F8 closed: its reply, kept by no one. */
static void
f8_closed_done(int rc, const char *err, void *arg)
{
	(void)rc;
	(void)err;
	(void)arg;
}

/*
 * F8 closed: the monitor told, so its battery reader reads no draw and
 * goes back to its own rates -- on a build whose F8 asks nothing while
 * it is closed (byol's), no tick would tell it.
 */
static void
f8_closed(void)
{
	static struct helper_sensor_status	none;

	if (privsep_monitor_fd >= 0)
		(void)privsep_async_sensor_status(&none, 0, f8_closed_done,
		    NULL);
}

/* What a panel held, dropped as it closes or another takes its place. */
static void
panel_drop(void)
{
	if (panel_open == 8)
		f8_closed();
	f2_arm(false);
	f2_gpu_end();		/* the GPU's clients, the monitor's */
	panel_pop = NULL;	/* a question dies with its panel */
	panel_help = NULL;	/* and a help page */
	keys_was = NULL;	/* and the keys line's place */
	keys_first = 0;
	f2_open[0] = '\0';	/* and a session opened, the list next */
	f2e_open[0] = '\0';	/* an engine opened too */
	f6_open[0] = '\0';	/* a disk too */
	f11_reset(&f11);	/* and F11's question, its password */
	f5_type_end();		/* and a Wi-Fi passphrase half typed */
	f7_scan_end();		/* and a scan, the monitor's window with it */
	f7d.port[0] = '\0';	/* and a USB device opened */
	ans_f9_cancel(&f9_ans);	/* and a y waiting on F9 */
	ans_pass_clear(&f9d.pw);	/* and a ROM's password half typed */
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
			warnx("end: %d sessions not stopped, ended",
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

/*
 * END answered (or failed: no monitor, the stream dead): only now is
 * each session told to stop, so the monitor knows the box is going down
 * before the first one closes, and gives each its last point.
 */
static void
the_end_stop(int rc, const char *err, void *arg)
{
	(void)arg;
	if (rc != 0)
		warnx("end: the monitor not told: %s", err);
	session_bus_stop_all();
	eye_t0 = session_now_ms();	/* the sessions' wait from their stop */
	warnx("end: %d sessions told to stop", session_bus_left());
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
	privsep_async_end(the_end_stop, NULL);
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
		if (real && !panel_real) {
			panel_help = NULL;
			keys_first = 0;
		}
		if (n == 2 && real && !panel_real) {
			f2_sel = f2_top = 0;
			panel_pop = NULL;
			f2_open[0] = '\0';
			f2e_open[0] = '\0';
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
			ans_pass_clear(&f11.pw);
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
		f2_sel = f2_top = 0;
		panel_pop = NULL;
		f2_open[0] = '\0';
		f2e_open[0] = '\0';
		f2_sample();
		f2_gpu_sample(true);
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
		f7d.port[0] = '\0';
		f7_sample();
		break;
	case 8:
		f8_sensors();
		f8_sample();
		break;
	case 9:
		/* Its passwords' buffers pinned once, as F11's. */
		if (!f9_pinned) {
			if (mlock(f9d.pw.pass, sizeof(f9d.pw.pass)) != 0 ||
			    mlock(f9_ans.pass, sizeof(f9_ans.pass)) != 0)
				warn("panel 9: mlock the password's buffers");
			f9_pinned = true;
		}
		memset(&f9v, 0, sizeof(f9v));
		memset(&f9d, 0, sizeof(f9d));
		ans_f9_cancel(&f9_ans);
		f9_answer[0] = f9_answer_at[0] = '\0';
		f9_ev.addr[0] = '\0';
		f9_sample();
		panel_fw_ask();
		break;
	case 1:
		f1_sel = 0;
		f1_top = 0;
		f1_build();
		panel_fw_ask();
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
		f5_top = 0;
		f5_sample();
		break;
	case 11:
		/* Its password's buffer pinned once, as the lock's. */
		if (!f11_pinned) {
			if (mlock(f11.pw.pass, sizeof(f11.pw.pass)) != 0)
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
 * A screen's keys line and help page keys (wl_fscreen.h): h opens the
 * help page, Left/Right scroll the line; the help page open, Up, Down,
 * PgUp and PgDn scroll it and no other key acts.  A popup up has every
 * key its own.  On a panel a real keyboard opened, a client's do nothing.
 * Whether the key was taken.
 */
static bool
panel_keys_key(xkb_keysym_t sym, bool real)
{
	const struct panel_keys	*k;
	int			 state, d;

	if (panel_help != NULL) {
		d = sym == XKB_KEY_Up ? -1 : sym == XKB_KEY_Down ? 1 :
		    sym == XKB_KEY_Prior ? -(panel_body - 1) :
		    sym == XKB_KEY_Next ? panel_body - 1 : 0;
		if (d != 0 && (!panel_real || real)) {
			help_top = panel_step(help_top + d, 0, help_lines() -
			    panel_body);
			panel_draw();
		}
		return (true);
	}
	if ((k = panel_keys_now(&state)) == NULL ||
	    panel_pop != NULL || (state & PANEL_S_PROMPT))
		return (false);
	if (sym != XKB_KEY_h && sym != XKB_KEY_Left && sym != XKB_KEY_Right)
		return (false);
	if (panel_real && !real) {
		warnx("panel %d: a client's keyboard cannot use its keys",
		    panel_open);
		return (true);
	}
	if (sym == XKB_KEY_h) {
		panel_help = k;
		help_state = state;
		help_top = 0;
	} else if (sym == XKB_KEY_Left && keys_first > 0)
		keys_first--;
	else if (sym == XKB_KEY_Right && keys_right > 0)
		keys_first++;
	else
		return (true);
	panel_draw();
	return (true);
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

	/* A popup up has every key, Esc too; a client's not on a real one. */
	if (panel_pop != NULL) {
		if (panel_real && !real) {
			warnx("panel %d: a client's keyboard cannot answer",
			    panel_open);
			return;
		}
		panel_popup_key(panel_pop, sym, utf8, utf8_len, key);
		return;
	}
	if (sym == XKB_KEY_Escape) {
		if (panel_real && !real) {
			warnx("panel %d: a client's Esc cannot close a panel a "
			    "keyboard opened", panel_open);
			return;
		}
		if (panel_help != NULL) {
			panel_help = NULL;
			panel_draw();
			return;
		}
		/* F2 opened on a session: Esc goes back to the sessions. */
		if (panel_open == 2 && f2_open[0] != '\0') {
			warnx("panel 2: back to the sessions");
			f2_open[0] = '\0';
			panel_draw();
			return;
		}
		if (panel_open == 2 && f2e_open[0] != '\0') {
			warnx("panel 2: back to the engines");
			f2e_open[0] = '\0';
			panel_draw();
			return;
		}
		if (panel_open == 6 && f6_open[0] != '\0') {
			warnx("panel 6: back to the disks");
			f6_open[0] = '\0';
			panel_draw();
			return;
		}
		if (panel_open == 9 && f9d.ask && f9d.ask_act == F9_ACT_ROM) {
			warnx("panel 9: %s: not approved", f9d.addr);
			f9d.ask = false;
			ans_pass_clear(&f9d.pw);
			panel_draw();
			return;
		}
		if (panel_open == 9 && f9d.addr[0] != '\0') {
			warnx("panel 9: back to the devices");
			ans_f9_cancel(&f9_ans);	/* Esc: no y waits */
			f9d.addr[0] = '\0';
			f9d.ask = false;
			ans_pass_clear(&f9d.pw);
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
		if (panel_open == 7 && f7d.port[0] != '\0') {
			warnx("panel 7: back to usb");
			f7d.port[0] = '\0';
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
	if (panel_keys_key(sym, real))
		return;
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
		f9_key(sym, utf8, utf8_len, real);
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
