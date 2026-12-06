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
#include "bin/swm-wl/wl_f1.h"
#include "bin/swm-wl/wl_f2.h"
#include "bin/swm-wl/wl_f3.h"
#include "bin/swm-wl/wl_f4.h"
#include "bin/swm-wl/wl_f5.h"
#include "bin/swm-wl/wl_f6.h"
#include "bin/swm-wl/wl_devvm.h"
#include "bin/swm-wl/wl_f7.h"
#include "bin/swm-wl/wl_f8.h"
#include "bin/swm-wl/wl_f9.h"
#include "bin/swm-wl/wl_f10.h"
#include "bin/swm-wl/wl_f12.h"
#include "bin/swm-wl/wl_fscreen.h"
#include "bin/swm-wl/wl_gate.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_top.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/mon_nicm.h"
#include "lib/libsession/mon_place.h"	/* place_state_word */
#include "lib/libsession/privsep.h"
#include "lib/libsession/net_relay.h"
#include "lib/libsession/session.h"
#include "lib/libsession/sysfs.h"	/* sys_block_name, sys_usb_port_ok */
#include "lib/libswm/safe_text.h"

#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>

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
 * A screen's popup p up, its answer answer, while up says so (its words
 * built now); else gone, when it was the one up.
 */
static void
panel_pop_show(struct panel_popup *p, bool up,
    void (*answer)(enum panel_answer, const char *, size_t, enum key_trust,
    void *))
{
	if (up) {
		p->answer = answer;
		panel_pop = p;
	} else if (panel_pop == p)
		panel_pop = NULL;
}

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
 * images, each its du, from the monitor.  The focused session's backup
 * first; the groups one blank line apart, the body scrolled by PgUp and
 * PgDn (wl_fscreen.h's keys line).  Enter opens a disk:
 * its reads and writes apart, and its partitions, each its size and, mounted,
 * where and its df.  "open a disk should not open a world": nothing is read
 * from inside a partition -- no label, no UUID, no image on it -- and a mount
 * on a loop device, an image's, is never shown.  The disks and the mounts are
 * sampled on open (a first statfs can be slow, a vfat's), the partitions on
 * Enter; the reads and writes once a second, in the rings.
 */
#define F6_ROWS		5
#define F6_MOUNTS	8
#define F6_PARTS	8
#define F6_IMAGES	10
#define F6_DLINES	(6 + F6_PARTS + 1)
#define F6_GRAPH_COL	79	/* the list's graph: col 3, 74 of words, 2 */
/* An opened disk's two: col 3, a status line with an 11-cell rate, 2. */
#define F6_DGRAPH_COL	(3 + PANEL_STATUS_COL + 11 + 2)
#define F6_RATE_MIN	1024	/* KiB/s: a graph's least full height */

/*
 * A disk: its name, size and model (sysfs); its row in the DISK_STATUS
 * last answered (dev, zero none), what its use word and its add are
 * from, so a shows what its row drew.
 */
struct f6_row {
	char		name[NAME_MAX + 1];
	long long	mib;
	char		model[F6_MODEL];
	struct helper_disk_dev dev;
	bool		removable;
	long long	rd, wr;		/* sectors read, written; F2_NONE */
	int		rd_hist[PANEL_HIST];	/* KiB/s, oldest first */
	int		wr_hist[PANEL_HIST];
	int		nhist;
};

struct f6_part {
	char		name[NAME_MAX + 1];
	long long	mib;
	long long	nr;		/* its number; F2_NONE the disk itself */
};

static struct f6_row		 f6[F6_ROWS];
static int			 f6_n, f6_more;
static struct f6_nav		 f6v;		/* the selection, the scroll */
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
static int			 f6i_runs;	/* the sessions running */
static bool			 f6i_ok;	/* the monitor answered */
static uint64_t			 f6i_ms;	/* the last asked */

/*
 * F6's add, F11's place's
 * way: a on a new disk asks in a popup, with the screen's password, and
 * DISK_ADD sends it; its state on the list's first line, from
 * DISK_STATUS's add, asked once a second as the images.  It erases a
 * disk: a kept keyboard's alone, as F11's place (f11_act_needs).
 */
static struct f6_add		 f6a;
static struct f6_ask		 f6q;
static struct panel_popup	 f6_pop;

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
 * (a drive with no medium), and not a node the kernel makes of its own
 * (sys_not_disk).
 */
static bool
f6_disk(const char *name)
{
	long long	sectors;

	if (sys_not_disk(name))
		return (false);
	sectors = f6_sys(name, "size");
	return (f6_sys(name, "partition") == F2_NONE && sectors != F2_NONE &&
	    sectors > 0);
}

/*
 * The disks; one the rings had keeps its last minute.  The selection is
 * held to the disks there are now.
 */
static void
f6_sample(void)
{
	struct f6_row	 old[F6_ROWS];
	struct f6_row	*r;
	struct dirent	*de;
	DIR		*d;
	char		 dir[PATH_MAX];
	int		 oldn = f6_n, i;

	memcpy(old, f6, sizeof(old));
	f6_looked = true;
	f6_n = f6_more = 0;
	if ((d = opendir("/sys/class/block")) == NULL) {
		f6_nav_disks(&f6v, 0);
		return;
	}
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
		(void)snprintf(dir, sizeof(dir), "/sys/class/block/%s/device",
		    de->d_name);
		(void)sys_text(dir, "model", r->model, sizeof(r->model));
	}
	(void)closedir(d);
	f6_nav_disks(&f6v, f6_n);	/* a disk gone: the selection on one */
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
 * it sits on (sys_under): its partition or whole disk into part.  -1 for
 * one on a loop device (an image's) or on nothing the kernel names.
 */
static int
f6_dev(unsigned int maj, unsigned int min, char *part, size_t len)
{
	if (sys_under(maj, min, part, len) != 0)
		return (-1);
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
	const struct helper_disk_dev		*d;
	char					 path[PATH_MAX];
	uint64_t				 now, was;
	uint32_t				 i;
	int					 j, k, oldn;

	(void)err;
	(void)arg;
	memcpy(old, f6i, sizeof(old));
	oldn = f6i_n;
	now = session_now_ms();
	was = f6i_ms;
	f6i_ms = now;
	f6i_n = f6i_more = f6i_runs = 0;
	f6i_ok = rc == 0;
	f6ds = f6ds_in;
	if (!f6i_ok)
		memset(&f6ds, 0, sizeof(f6ds));
	else
		f6_add_status(&f6a, &f6ds.add);
	/* Each disk's row of it, drawn and used from here. */
	for (j = 0; j < f6_n; j++) {
		d = f6_dev_of(&f6ds, f6[j].name);
		if (d != NULL)
			f6[j].dev = *d;
		else
			memset(&f6[j].dev, 0, sizeof(f6[j].dev));
	}
	for (i = 0; i < f6ds.n; i++) {
		s = &f6ds.s[i];
		if (s->stopped)		/* F11's disaster recovery's alone */
			continue;
		f6i_runs++;
		for (k = 0; k < (int)s->nimg; k++) {	/* none: no row */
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
			im->which = k == 1 ? F6_IMG_HOME : F6_IMG_ROOT;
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
 * The focused workspace's session's backup state, in F11's words, or
 * "NOT enabled"; its name into name.  NULL for a session the monitor
 * does not run, host or none: no line.
 */
static const char *
f6_place(char *name, size_t len)
{
	const struct helper_disk_place	*p;
	uint32_t			 i;

	panel_session(name, len);
	for (i = 0; i < f6ds.n; i++)
		if (!f6ds.s[i].stopped && strcmp(f6ds.s[i].name, name) == 0) {
			p = &f6ds.s[i].place;
			return (p->kind != 0 ? place_state_word(p) :
			    "NOT enabled");
		}
	return (NULL);
}

/*
 * Whether the images show their backup column: only while a listed
 * image's session has backups on, else every row says "NOT enabled".
 */
static bool
f6_backup(void)
{
	int	i;

	for (i = 0; i < f6i_n; i++)
		if (f6i[i].placed)
			return (true);
	return (false);
}

/* F6's list's groups now (wl_f6.c's f6_layout). */
static void
f6_at_now(struct f6_at *a)
{
	struct f6_have	h;
	char		name[SESSION_NAME_MAX];

	h.place = f6_place(name, sizeof(name)) != NULL;
	h.disks = f6_n;
	h.disks_more = f6_more;
	h.mounts = f6m_n;
	h.mounts_more = f6m_more;
	h.images_ok = f6i_ok;
	h.images = f6i_n;
	h.images_more = f6i_more;
	h.add = f6_add_shown(&f6a);
	f6_layout(a, &h);
}

/* Disk j's line on the list, f6_line's. */
static int
f6_disk_at(int j)
{
	struct f6_at	a;

	f6_at_now(&a);
	return (a.disks + 1 + j);
}

/* The list's selected disk's line; -1 none. */
static int
f6_sel_line(void)
{
	struct f6_at	a;

	f6_at_now(&a);
	return (f6_nav_line(&f6v, &a, f6_n));
}

/* F6's list's lines, the keys line's too. */
static int
f6_lines(void)
{
	struct f6_at	a;

	f6_at_now(&a);
	return (a.n);
}

/* The disk name's row, NULL none. */
static const struct f6_row *
f6_row_of(const char *name)
{
	int	i;

	for (i = 0; i < f6_n; i++)
		if (strcmp(f6[i].name, name) == 0)
			return (&f6[i]);
	return (NULL);
}

/* Line idx of F6's list into raw (f6_layout). */
static void
f6_line(char *raw, size_t len, int idx)
{
	const struct f6_row	*r;
	const char		*v;
	char			 name[SESSION_NAME_MAX];
	char			 label[SESSION_NAME_MAX + 16];
	struct f6_at		 a;
	int			 i;

	f6_at_now(&a);
	if (idx == a.add)
		f6_add_line(raw, len, &f6a);
	else if (idx == a.place) {
		v = f6_place(name, sizeof(name));
		(void)snprintf(label, sizeof(label), "Backup of %s", name);
		(void)panel_status(raw, len, label, v);
	} else if (idx >= a.disks && idx < a.mounts - 1) {
		i = idx - a.disks - 1;
		if (f6_n == 0)
			(void)panel_status(raw, len, "no disks", NULL);
		else if (i < 0)
			f6_disk_head(raw, len);
		else if (i < f6_n) {
			r = &f6[i];
			f6_disk_line(raw, len, r->name, r->mib,
			    F6_LAST(r->rd_hist, r->nhist),
			    F6_LAST(r->wr_hist, r->nhist), r->removable,
			    f6_use(&r->dev, &f6a, r->name));
		} else
			f6_more_line(raw, len, f6_more);
	} else if (idx >= a.mounts && idx < a.images - 1) {
		i = idx - a.mounts - 1;
		if (f6m_n == 0)
			(void)panel_status(raw, len, "nothing mounted", NULL);
		else if (i < 0)
			f6_mount_head(raw, len);
		else if (i < f6m_n)
			f6_mount_line(raw, len, &f6m[i]);
		else
			f6_more_line(raw, len, f6m_more);
	} else if (idx >= a.images && idx < a.n) {
		i = idx - a.images - 1;
		if (!f6i_ok)
			(void)panel_status(raw, len, "Images",
			    "monitor does not answer");
		else if (f6i_n == 0)
			(void)panel_status(raw, len, "Images", f6i_runs == 0 ?
			    "no session runs" : "no session has an image");
		else if (i < 0)
			f6_img_head(raw, len, f6_backup());
		else if (i < f6i_n)
			f6_img_line(raw, len, &f6i[i], time(NULL),
			    f6_backup());
		else
			f6_more_line(raw, len, f6i_more);
	}
}

/*
 * F6 opened on a disk: its reads and writes, each with its graph, then
 * its partitions from line 6, one row apart.
 */
static void
f6_detail_line(char *raw, size_t len, int idx)
{
	const struct f6_row	*r;
	const struct f6_mount	*m;
	const struct f6_part	*p;
	int			 i;

	if ((r = f6_row_of(f6_open)) == NULL) {
		if (idx == 1)
			(void)panel_status(raw, len, f6_open, "removed");
		return;
	}
	if (idx == 1)
		f6_open_head(raw, len, r->name, r->mib, r->removable);
	else if (idx == 2)
		f6_rate_line(raw, len, "read/s", F6_LAST(r->rd_hist,
		    r->nhist));
	else if (idx == 3)
		f6_rate_line(raw, len, "write/s", F6_LAST(r->wr_hist,
		    r->nhist));
	else if (idx == 5)
		f6_part_head(raw, len);
	else if (idx >= 6 && idx - 6 < f6p_n) {
		p = &f6p[idx - 6];
		for (i = 0, m = NULL; i < f6m_n && m == NULL; i++)
			if (strcmp(f6m[i].part, p->name) == 0)
				m = &f6m[i];
		f6_part_line(raw, len, p->name, p->mib, m);
	} else if (idx == 6 + f6p_n && f6p_more > 0)
		f6_more_line(raw, len, f6p_more);
}

/*
 * F6's own keys and *state (wl_fscreen.h): on the list, Enter on a disk,
 * a on a new one while no add runs, g on one to plug in and out, e on
 * one a session has, and PgUp/PgDn while its lines are
 * more than the body; a disk opened, Esc back alone.
 */
static const struct panel_keys *
f6_keys_now(int *state)
{
	const struct helper_disk_dev	*d;

	if (f6_open[0] != '\0') {
		*state = PANEL_S_BACK;
		return (&f6_keys_open);
	}
	*state = (f6_n > 0 ? PANEL_S_ROWS : 0) |
	    (f6_lines() - 1 > panel_body ? PANEL_S_SCROLLS : 0);
	if (f6_n == 0)
		return (&f6_keys_list);
	d = &f6[f6v.sel].dev;
	if (f6a.st.state != HELPER_ADD_RUNNING && (d->use == HELPER_DEV_NEW ||
	    d->hot == HELPER_HOT_OTHER))
		*state |= F6_S_ADD;
	else if (d->use == HELPER_DEV_NOT && d->hot == HELPER_HOT_NO)
		*state |= F6_S_WHY;
	if (d->hot == HELPER_HOT_OTHER || d->hot == HELPER_HOT_YOURS ||
	    d->hot == HELPER_HOT_SAFE)
		*state |= F6_S_GIVE;
	if (d->hot == HELPER_HOT_GIVEN)
		*state |= F6_S_EJECT;
	return (&f6_keys_list);
}
/*
 * F7 usb: "Name the dom0's devices".  At the top, status lines: whether new
 * USB devices are blocked until a scan or accepted at once (allow_hotplug),
 * the blocked ones' ports, a scan's time left, and the last act's error
 * until the next key.  Then the input devices the compositor was handed,
 * from its record (main.c), newest first: whether it uses one, refused it
 * by the hotplug lock, or it is gone, its kind, its USB port, and its
 * name -- the device's own words, escaped when drawn: a BadUSB names itself
 * what it likes.  Then the USB devices, not the hubs but a blocked one,
 * each its port, vendor and product, state and class, not its name (its
 * lock, f7_line) and no time (a sysfs node's times move).  A device of
 * class 00 or ef (miscellaneous) says nothing by its class: its
 * interfaces' classes are shown, every configuration's, from its
 * descriptors as the kernel cached them at enumeration -- read without the
 * device's lock, a blocked one's too: what an accept binds.  A class not
 * known, or none read: "unknown".  Then dev.vm's devices, as its bus said
 * them, "in dev.vm" in their class: its port names, its record's lines
 * (wl_devvm.h); accepted, the monitor keeps its stamp and dev.vm
 * authorizes it; removed, dev.vm puts it out.  Then the outputs, each
 * its name, make and model, mode and scale, and the one with the focus.
 * Nothing from inside a world.  Sampled on open.  The rows' words are
 * wl_f7.c's, its keys too (wl_fscreen.h): Up and Down select a USB device,
 * PgUp and PgDn scroll.  r asks the monitor for a 30 s scan window: the USB
 * devices plugged in since the boot, unauthorized -- no driver -- are listed
 * first as blocked, sampled each tick while it lasts; a accepts the one
 * selected, after its popup; s stops the scan, and so does Esc, closing F7.
 * d removes the one selected, after its popup: its authorization off,
 * shown removed until a scan brings it back.  A real keyboard's alone.
 * F7 is not open under the lock, so neither is its scan.  Enter on a USB
 * row opens its detail (wl_f7.c); Esc goes back.
 */
#define F7_USBS		32
#define F7_OUTS		8

struct f7_in {
	char		name[64];
	char		port[NAME_MAX + 1];	/* its USB device's; "-" */
	int		kind;		/* INPUT_REC_* */
	uint64_t	at_ms;
	bool		refused, gone;
};

/*
 * A USB device, the dom0's or dev.vm's (vm, its record rec as its bus last
 * said it).  dev.vm's ports name its own buses, so a port is a device's with
 * vm beside it (f7_key).
 */
struct f7_usb {
	char			port[NAME_MAX + 1];
	unsigned int		vid, pid, cls;
	char			what[F7_CLASSES];	/* its classes' words */
	bool			waiting;	/* unauthorized: no driver yet */
	bool			removed;	/* waiting, F7 put it out */
	bool			vm;
	struct bus_dev_usb	rec;
};
struct f7_key {
	char	port[HELPER_DEVICE_NAME];
	bool	vm;
};

struct f7_out {
	char		name[32];
	char		what[64];	/* make and model */
	int		w, h, mhz;
	float		scale;
	bool		focus;
};

static struct f7_in	f7i[INPUT_RECS];
static int		f7i_n;
static struct f7_usb	f7u[F7_USBS];
static int		f7u_n, f7u_more;
static int		f7u_wait, f7_sel;	/* waiting rows, the marked */
static struct f7_key	f7_mark;		/* the marked one */
static struct f7_key	f7_gone[F7_USBS];	/* removed */
static int		f7_ngone;
static uint64_t		f7_scan_until;		/* session_now_ms; 0 for none */
#define F7_SCAN_MS	30000			/* the monitor's window */
static struct f7_out	f7o[F7_OUTS];
static int		f7o_n, f7o_more;
static struct f7_detail	f7d;		/* the USB device Enter opened */
static struct f7_usb	f7d_u;		/* its row, as opened */
static int		f7_top, f7d_top;	/* lines scrolled past */
static char		f7_err[96];	/* the last act's error, "" */
static struct f7_ask	f7_pop;		/* d's or a's popup */
static struct f7_usb	f7_pop_u;	/* the row the question is on */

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

/* Whether k names u: its port, the dom0's or dev.vm's. */
static bool
f7_is(const struct f7_key *k, const struct f7_usb *u)
{
	return (k->vm == u->vm && strcmp(k->port, u->port) == 0);
}

/* k naming u. */
static void
f7_key_of(struct f7_key *k, const struct f7_usb *u)
{
	(void)strlcpy(k->port, u->port, sizeof(k->port));
	k->vm = u->vm;
}

/*
 * The row for the device at port (vm: dev.vm's), zeroed, its port, vm,
 * waiting and removed (F7 put it out, f7_gone) set: the next one, or with
 * the list full a taken one's row a waiting one takes; counted in "more"
 * then, and NULL when there is none to give up.
 */
static struct f7_usb *
f7_row(const char *port, bool vm, bool waiting)
{
	struct f7_usb	*r;
	int		 i = f7u_n;

	if (f7u_n == F7_USBS) {
		for (i = 0; i < F7_USBS && (!waiting || f7u[i].waiting); i++)
			;
		f7u_more++;
		if (i == F7_USBS)
			return (NULL);
	} else
		f7u_n++;
	r = &f7u[i];
	memset(r, 0, sizeof(*r));
	(void)strlcpy(r->port, port, sizeof(r->port));
	r->vm = vm;
	r->waiting = waiting;
	for (i = 0; i < f7_ngone && !f7_is(&f7_gone[i], r); i++)
		;
	r->removed = waiting && i < f7_ngone;
	return (r);
}

static void
f7_sample(void)
{
	const struct input_rec		*rec;
	struct wlr_output_layout_output	*lo;
	struct wlr_output		*focus = panel_where();
	struct f7_in			 t;
	const struct devvm_usbs		*vm;
	struct f7_usb			 u, *r;
	struct dirent			*de;
	DIR				*d;
	char				 path[PATH_MAX], v[16], w[4];
	int				 i, j, n;
	size_t				 k;
	unsigned char			 seen[F7_SEEN];

	/* The record, newest first: a device refused now is never "more". */
	rec = input_recs(&n);
	for (f7i_n = 0; f7i_n < n; f7i_n++) {
		(void)strlcpy(f7i[f7i_n].name, rec[f7i_n].name,
		    sizeof(f7i[f7i_n].name));
		f7i[f7i_n].kind = rec[f7i_n].kind;
		f7i[f7i_n].at_ms = rec[f7i_n].at_ms;
		f7i[f7i_n].refused = rec[f7i_n].refused;
		f7i[f7i_n].gone = rec[f7i_n].gone;
		(void)strlcpy(f7i[f7i_n].port, "-", sizeof(f7i[f7i_n].port));
		if (!rec[f7i_n].gone)
			f7_input_port("/sys", rec[f7i_n].sysname,
			    f7i[f7i_n].port, sizeof(f7i[f7i_n].port));
	}
	for (i = 1; i < f7i_n; i++)
		for (j = i; j > 0 && f7i[j - 1].at_ms < f7i[j].at_ms; j--) {
			t = f7i[j];
			f7i[j] = f7i[j - 1];
			f7i[j - 1] = t;
		}

	/*
	 * The USB devices: B-P, not an interface (B-P:C.I), not a hub; then
	 * dev.vm's, as its bus said them.  A waiting one (authorized 0) is
	 * listed first and never one of the "more": a full list gives a taken
	 * one's row up for it (f7_row).
	 */
	f7u_n = f7u_more = f7u_wait = 0;
	if ((d = opendir("/sys/bus/usb/devices")) != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (!sys_usb_port_ok(de->d_name))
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
			if ((r = f7_row(de->d_name, false, w[0] == '0')) == NULL)
				continue;
			r->cls = (unsigned int)strtoul(v, NULL, 16);
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/idVendor", de->d_name);
			f7_read(path, v, sizeof(v));
			r->vid = (unsigned int)strtoul(v, NULL, 16);
			(void)snprintf(path, sizeof(path),
			    "/sys/bus/usb/devices/%s/idProduct", de->d_name);
			f7_read(path, v, sizeof(v));
			r->pid = (unsigned int)strtoul(v, NULL, 16);
			f7_classes("/sys", de->d_name, r->what,
			    sizeof(r->what), seen);
		}
		(void)closedir(d);
	}
	vm = devvm_devices();
	for (k = 0; k < vm->n; k++) {
		if ((r = f7_row(vm->d[k].port, true,
		    !vm->d[k].authorized)) == NULL)
			continue;
		r->rec = vm->d[k];
		r->vid = (unsigned int)strtoul(r->rec.attr[BUS_DEV_VENDOR], NULL,
		    16);
		r->pid = (unsigned int)strtoul(r->rec.attr[BUS_DEV_PRODUCT],
		    NULL, 16);
		r->cls = (unsigned int)strtoul(r->rec.attr[BUS_DEV_CLASS], NULL,
		    16);
		/* Its interfaces are dev.vm's: its own class, or none. */
		(void)snprintf(r->what, sizeof(r->what), "%s%s", r->cls == 0 ?
		    "" : f7_class(r->cls), r->cls == 0 ? "in dev.vm" :
		    ", in dev.vm");
	}
	for (i = 0; i < f7u_n; i++)
		if (f7u[i].waiting) {
			u = f7u[i];
			f7u[i] = f7u[f7u_wait];
			f7u[f7u_wait++] = u;
		}
	/* The mark is a device: one come since keeps it where it was. */
	for (i = 0; i < f7u_n && !f7_is(&f7_mark, &f7u[i]); i++)
		;
	if (i < f7u_n)
		f7_sel = i;
	else if (f7_sel >= f7u_n)
		f7_sel = f7u_n > 0 ? f7u_n - 1 : 0;
	f7_mark.port[0] = '\0';
	if (f7_sel < f7u_n)
		f7_key_of(&f7_mark, &f7u[f7_sel]);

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
		f7o[f7o_n].focus = lo->output == focus;
		f7o_n++;
	}
}

/*
 * F7's list's lines, as f7_line numbers them: the status lines from 1;
 * a line apart, the inputs' header, the USB devices' and the outputs';
 * end, the lines in all, line 0 too.
 */
struct f7_at {
	int	nstat, in, usb, out, end;
};

static void
f7_layout(struct f7_at *a)
{
	a->nstat = 2 + (session_now_ms() < f7_scan_until) +
	    (f7_err[0] != '\0');
	a->in = 1 + a->nstat + 1;
	a->usb = a->in + 1 + (f7i_n > 0 ? f7i_n : 1) + 1;
	a->out = a->usb + 1 + (f7u_n > 0 ? f7u_n : 1) + (f7u_more > 0) + 1;
	a->end = a->out + 1 + f7o_n + (f7o_more > 0);
}

static int
f7_lines(void)
{
	struct f7_at	a;

	f7_layout(&a);
	return (a.end);
}

/* The selected USB row's line; -1 none. */
static int
f7_sel_line(void)
{
	struct f7_at	a;

	f7_layout(&a);
	return (f7u_n > 0 ? a.usb + 1 + f7_sel : -1);
}

/* The list's lines a page holds: the body's. */
static int
f7_shown(void)
{
	return (panel_body > 1 ? panel_body : 1);
}

/*
 * The list scrolled so the selection is shown, and the status lines with
 * the first row, the outputs with the last; never past the last line.
 */
static void
f7_scroll(void)
{
	int	lo, hi, most = f7_lines() - 1 - f7_shown();

	if ((lo = hi = f7_sel_line()) > 0) {
		if (f7_sel == 0)
			lo = 1;
		if (f7_sel == f7u_n - 1)
			hi = f7_lines() - 1;
		if (hi > f7_top + f7_shown())
			f7_top = hi - f7_shown();
		if (lo < f7_top + 1)
			f7_top = lo - 1;
	}
	if (f7_top > most)
		f7_top = most;
	if (f7_top < 0)
		f7_top = 0;
}

/* Status line k: blocked, new devices, a scan's time, the last error. */
static void
f7_stat(char *raw, size_t len, int k)
{
	char		v[96];
	uint64_t	now = session_now_ms();
	int		i;

	if (k == 0) {
		v[0] = '\0';
		for (i = 0; i < f7u_wait; i++) {
			if (i > 0)
				(void)strlcat(v, ", ", sizeof(v));
			if (f7u[i].vm)
				(void)strlcat(v, "dev.vm ", sizeof(v));
			(void)strlcat(v, f7u[i].port, sizeof(v));
		}
		(void)panel_status(raw, len, "blocked", v[0] != '\0' ? v :
		    "none");
	} else if (k == 1)
		(void)panel_status(raw, len, "new devices", allow_hotplug ?
		    "accepted at once" : "blocked until scan");
	else if (k == 2 && now < f7_scan_until) {
		(void)snprintf(v, sizeof(v), "%" PRIu64 " s left",
		    (f7_scan_until - now + 999) / 1000);
		(void)panel_status(raw, len, "scan", v);
	} else if (k >= 2 && f7_err[0] != '\0')
		(void)panel_status(raw, len, "error", f7_err);
}

/* Line idx of F7 into raw, f7_layout's; a device opened, its detail's. */
static void
f7_line(char *raw, size_t len, int idx)
{
	static const char	*kind[] = { "", "keyboard", "pointer", "touch",
				    "tablet", "pad", "switch" };
	const struct f7_in	*in;
	const struct f7_usb	*u;
	const struct f7_out	*o;
	struct f7_at		 a;
	int			 k;

	raw[0] = '\0';
	if (f7d.port[0] != '\0') {
		f7_detail_line(&f7d, idx, raw, len);
		return;
	}
	f7_layout(&a);
	if (idx >= 1 && idx <= a.nstat)
		f7_stat(raw, len, idx - 1);
	else if (idx == a.in)
		f7_in_head(raw, len);
	else if (idx > a.in && idx < a.usb - 1 && f7i_n == 0)
		(void)snprintf(raw, len, "  no input devices");
	else if (idx > a.in && idx < a.usb - 1) {
		/* The name last: escaped, it can be four cells a byte. */
		in = &f7i[idx - a.in - 1];
		f7_in_row(raw, len, in->gone ? "gone" : in->refused ?
		    "refused" : "in use", in->kind >= INPUT_REC_KEYBOARD &&
		    in->kind <= INPUT_REC_SWITCH ? kind[in->kind] : "-",
		    in->port, in->name);
	} else if (idx == a.usb)
		f7_usb_head(raw, len);
	else if (idx == a.usb + 1 && f7u_n == 0)
		(void)snprintf(raw, len, "  no USB devices");
	else if (idx > a.usb && idx - a.usb - 1 < f7u_n) {
		/*
		 * Not its product string: reading it takes the device's
		 * lock, held through its probe, which a BadUSB stretches for
		 * seconds a transfer -- on the compositor's loop.
		 */
		u = &f7u[idx - a.usb - 1];
		f7_usb_row(raw, len, u->port, u->vid, u->pid, u->removed ?
		    "removed" : u->waiting ? "blocked" : "accepted", u->what);
	} else if (idx == a.usb + 1 + f7u_n && f7u_more > 0)
		(void)snprintf(raw, len, "  and %d more", f7u_more);
	else if (idx == a.out)
		f7_out_head(raw, len);
	else if (idx > a.out && (k = idx - a.out - 1) < f7o_n) {
		o = &f7o[k];
		f7_out_row(raw, len, o->name, o->what, o->w, o->h,
		    (o->mhz + 500) / 1000, (double)o->scale, o->focus);
	} else if (idx == a.out + 1 + f7o_n && f7o_more > 0)
		(void)snprintf(raw, len, "  and %d more", f7o_more);
}

/* F7's own keys and *state now (wl_fscreen.h). */
static const struct panel_keys *
f7_keys_now(int *state)
{
	bool	scan = session_now_ms() < f7_scan_until;

	if (f7d.port[0] != '\0') {
		*state = PANEL_S_BACK | (f7d.n > f7_shown() ?
		    PANEL_S_SCROLLS : 0);
		return (&f7_keys_open);
	}
	*state = (f7u_n > 0 ? PANEL_S_ROWS : 0) |
	    (f7_lines() - 1 > f7_shown() ? PANEL_S_SCROLLS : 0) |
	    (scan ? F7_S_SCAN : allow_hotplug ? 0 : F7_S_CAN_SCAN) |
	    (f7_sel < f7u_wait ? F7_S_BLOCKED : f7_sel < f7u_n ?
	    F7_S_ACCEPTED : 0);
	return (&f7_keys_list);
}

/*
 * F8 machine: the cpus, each core's use, the memory and the swap, the
 * battery, its power use and its time left, and how long it has been up,
 * from /proc and /sys; never the kernel's command line.  Under that head,
 * scrolled, each hwmon's readings, as the monitor read them
 * (SENSOR_STATUS), Enter opens one; then each firmware that says its
 * version (FW_STATUS): the BIOS, the microcode, a GPU's blobs, each
 * disk's.  Its words in wl_f8.c.  Sampled on open and once a second while
 * open; the rings from the start.  Each session's memory is F2's ("F2
 * opened, plus F2 list").
 */
#define F8_CORES	64	/* the cores drawn a bar each */
_Static_assert(F8_NONE == F2_NONE, "a value not read is F2's");
static long		 f8_cpus;
static long long	 f8_mem, f8_avail;		/* MiB */
static long long	 f8_swap, f8_swap_free;		/* MiB */
static long long	 f8_up;			/* seconds */
static char		 f8_model[128];
/* Where F8 is: its selection, scrolls, a sensor opened (wl_f8.h). */
static struct f8_view	 f8v;
/*
 * The sensors and the batteries, from the monitor (SENSOR_STATUS): its
 * readers' last passes, the hwmons' each 5 s, the batteries' each 5 s
 * while F8 is open; f8ss_in the reply as it comes; f8s its rows, a row
 * each hwmon (wl_f8.c).  None read here: the
 * firmware runs through the EC for a battery's read and an ACPI zone's,
 * seconds on some machines; nor waited on: a monitor slow to answer
 * holds no frame.
 */
static struct helper_sensor_status	 f8ss, f8ss_in;
static bool				 f8ss_ok;
static struct f8_sensors		 f8s;

static void	f1_about(void);	/* F1's About, the firmware read again */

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
	if (panel_open == 1)
		f1_about();	/* About, with the firmware now */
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
#define F8_TEMP_MAX	1000	/* 100.0 C: a graph's full height */
static int		 f8_cpu_hist[PANEL_HIST], f8_ncpu;
static int		 f8_temp_hist[PANEL_HIST], f8_ntemp;
static long long	 f8_ptotal = F2_NONE, f8_pidle;
static int		 f8_cpu_now = F2_NONE, f8_temp_now = F2_NONE;
/* Each core's use since the last second; the cores the last had. */
static long long	 f8_core_ptotal[F8_CORES], f8_core_pidle[F8_CORES];
static int		 f8_core_now[F8_CORES], f8_ncore, f8_core_had;

/* SENSOR_STATUS's reply into f8ss, and its rows; none refused. */
static void
f8_sensors_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;

	f8ss_ok = rc == 0;
	if (f8ss_ok)
		f8ss = f8ss_in;
	else
		memset(&f8ss, 0, sizeof(f8ss));
	f8_sensors_rows(&f8s, f8ss_ok ? &f8ss : NULL);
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
		f8_sensors_rows(&f8s, NULL);
		return;
	}
	if (!privsep_async_pending(f8_sensors_done))
		(void)privsep_async_sensor_status(&f8ss_in, panel_open == 8,
		    f8_sensors_done, NULL);
}

/*
 * The cpu's temperature in tenths of a degree, or F2_NONE: the temp1 of
 * the first cpu's hwmon in f8ss (f8_cpu_hwmon).  No ACPI zone (acpitz).
 */
static int
f8_temp(void)
{
	const struct helper_sensor	*s;
	uint32_t			 i;

	for (i = 0; i < f8ss.n; i++) {
		s = &f8ss.s[i];
		if (s->hwmon == HELPER_SENSOR_POWERCAP ||
		    s->kind != HELPER_SENSOR_TEMP || s->chan != 1 ||
		    !f8_cpu_hwmon(s->name))
			continue;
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
	f8_swap = f8_meminfo("SwapTotal");
	f8_swap_free = f8_meminfo("SwapFree");
	panel_fw_ask();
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

/* F8's head as sampled, for wl_f8.c's words. */
static void
f8_head_now(struct f8_head *h)
{
	h->model = f8_model;
	h->cpus = f8_cpus;
	h->use = f8_cpu_now;
	h->temp = f8_temp_now;
	h->mem = f8_mem;
	h->avail = f8_avail;
	h->swap = f8_swap;
	h->swap_free = f8_swap_free;
	h->up = f8_up;
	h->bat = f8ss_ok ? &f8ss.p : NULL;
}

static int
f8_head_n(void)
{
	struct f8_head	h;

	f8_head_now(&h);
	return (f8_head_lines(&h));
}

static const struct helper_fw_status *
f8_fw(void)
{
	return (panel_fw_ok ? &panel_fw : NULL);
}

/* What F8's view is over now: its rows, the firmware, the head, the body. */
static const struct f8_over *
f8_over(void)
{
	static struct f8_over	o;

	o.s = &f8s;
	o.fw = f8_fw();
	o.head = f8_head_n();
	o.body = panel_body;
	return (&o);
}

/* Line idx (1..) of F8 into raw. */
static void
f8_line(char *raw, size_t len, int idx)
{
	struct f8_head	h;
	int		n;

	raw[0] = '\0';
	if (f8v.opened) {
		f8_sensor_line(raw, len, &f8s, f8_view_row(&f8v, f8_over()),
		    idx - 1);
		return;
	}
	f8_head_now(&h);
	n = f8_head_lines(&h);
	if (idx <= n)
		f8_head_line(raw, len, &h, idx);
	else
		f8_list_line(raw, len, &f8s, f8_fw(), idx - n - 1);
}

/* F8 back from a sensor opened to the list: whether one was. */
static bool
f8_back(void)
{
	if (!f8v.opened)
		return (false);
	warnx("panel 8: back to the sensors");
	f8v.opened = false;
	return (true);
}

/*
 * A key on F8 (f8_view_key).  On an F8 a real keyboard opened, a
 * client's key moves nothing.
 */
static void
f8_key(xkb_keysym_t sym, enum key_trust key)
{
	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 8: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	switch (f8_view_key(&f8v, f8_over(), sym)) {
	case F8_DID_NOTHING:
		return;
	case F8_DID_OPEN:
		warnx("panel 8: opening sensor %s", f8v.open_name);
		break;
	case F8_DID_MOVE:
		break;
	}
	panel_draw();
}

/*
 * F4 alerts: the guru's, a row each (wl_f4.c), and under them what to do
 * about the selected one; Enter opens it, Esc goes back.  The selection
 * and the alert opened are the alert, by its serial, never its place: a
 * new alert moves the rows, and Up/Down or Enter must never land on one
 * not chosen.  RAM only.  One row apart, as F3.
 */
static int			f4_sel, f4_top, f4d_top;
static struct guru_alert	f4_pick;	/* the selected one */
static bool			f4_picked, f4_pwait;	/* and waiting */
static struct guru_alert	f4_opened;	/* Enter's */
static bool			f4_open, f4_owait;
static struct f4_text		f4d;
static struct f4_cols		f4_c;	/* the list's columns, f4_sync's */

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

/* The rows the body shows: under the header, over the what to do. */
static int
f4_shown(void)
{
	return (panel_body - 3 > 1 ? panel_body - 3 : 1);
}

/*
 * The selection on its alert, or on its place when it is gone; the list
 * scrolled to it; the alert opened as it is now, its scroll held.
 */
static void
f4_sync(void)
{
	int	n;

	n = f4_count();
	f4_cols(&f4_c, guru_list);
	f4_sel = f4_place(&f4_pick, f4_picked, f4_sel, guru_list);
	f4_picked = guru_list(f4_sel, &f4_pick, &f4_pwait);
	if (f4_sel < f4_top)
		f4_top = f4_sel;
	if (f4_sel >= f4_top + f4_shown())
		f4_top = f4_sel - f4_shown() + 1;
	f4_top = panel_step(f4_top, 0, n - f4_shown());
	if (f4_open) {
		(void)f4_find(&f4_opened, &f4_owait, guru_list);
		f4_detail(&f4d, &f4_opened, f4_owait, privsep_byol);
		f4d_top = panel_step(f4d_top, 0, f4d.n - panel_body);
	}
}

/* The lines F4 has, synced: the keys line's, then the body's. */
static int
f4_lines(void)
{
	int	n;

	f4_sync();
	if (f4_open)
		return (1 + f4d.n - f4d_top);
	n = f4_count() - f4_top;
	if (n > f4_shown())
		n = f4_shown();
	return (n == 0 ? 2 : 2 + n + 2);
}

/* F4's line idx, after f4_lines: the header, the rows, the what to do. */
static void
f4_line(char *raw, size_t len, int idx)
{
	struct guru_alert	a;
	bool			waiting;
	int			shown;

	if (f4_open) {
		if (idx >= 1 && f4d_top + idx - 1 < f4d.n)
			(void)snprintf(raw, len, "%s",
			    f4d.line[f4d_top + idx - 1]);
		return;
	}
	if (!f4_picked) {
		if (idx == 1)
			f4_none(raw, len);
		return;
	}
	shown = f4_count() - f4_top;
	if (shown > f4_shown())
		shown = f4_shown();
	if (idx == 1)
		f4_head(raw, len, &f4_c);
	else if (idx >= 2 && idx < 2 + shown &&
	    guru_list(f4_top + idx - 2, &a, &waiting))
		f4_row(raw, len, &a, waiting, &f4_c);
	else if (idx == 3 + shown)
		f4_todo(raw, len, &f4_pick, privsep_byol, &f4_c);
}

/*
 * A key on F4: Up and Down select an alert, PgUp and PgDn a page of them,
 * Enter opens it; opened, they scroll it.  Only a real keyboard's on an
 * F4 a real keyboard opened, as F2's.  The list first as it is now: the
 * selection moves from the alert chosen, never from a stale place.
 */
static void
f4_key(xkb_keysym_t sym, bool real)
{
	char	id[ALERT_ID_LEN];
	int	d, n;

	if (panel_real && !real) {
		warnx("panel 4: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	f4_sync();
	n = f4_open ? panel_body : f4_shown();
	d = 0;
	if (sym == XKB_KEY_Up)
		d = -1;
	else if (sym == XKB_KEY_Down)
		d = 1;
	else if (sym == XKB_KEY_Prior)
		d = -n;
	else if (sym == XKB_KEY_Next)
		d = n;
	if (f4_open) {
		if (d == 0)
			return;
		f4d_top = panel_step(f4d_top, d, f4d.n - panel_body);
	} else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
		if (!f4_picked)
			return;
		f4_opened = f4_pick;
		f4_owait = f4_pwait;
		f4_open = true;
		f4d_top = 0;
		alert_id(id, f4_opened.code, f4_opened.object);
		warnx("panel 4: opening alert %s", id);
	} else {
		if (d == 0 || !f4_picked)
			return;
		f4_sel = panel_step(f4_sel, d, f4_count() - 1);
		f4_picked = guru_list(f4_sel, &f4_pick, &f4_pwait);
	}
	panel_draw();
}

#ifdef SWM_DOM0
static struct f10_end	f10_pop;	/* r's or p's box, panel_pop */

/* r's or p's box answered: y reboots or powers off, any other key not. */
static void
f10_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	bool	ok;

	(void)utf8;
	(void)len;
	(void)arg;
	ok = a == PANEL_YES && panel_may_act(trust, KEY_REAL, panel_real,
	    panel_drawn);
	panel_pop = NULL;
	panel_draw();
	if (!ok)
		warnx("panel 10: %s cancelled", f10_pop.p.label);
	else if (f10_pop.reboot) {
		warnx("panel 10: rebooting");
		action_reboot();
	} else {
		warnx("panel 10: powering off");
		action_poweroff();
	}
}

/*
 * r's or p's box, the sessions counted now: again each tick while it is
 * up, as sessions start and stop under it.
 */
static void
f10_ask(bool reboot)
{
	f10_end_confirm(&f10_pop, reboot, session_bus_count());
	f10_pop.p.answer = f10_answer;
	panel_pop = &f10_pop.p;
}
#endif

/*
 * F10 power: l locks and s sleeps (the lock first) at once; r reboots
 * and p powers off after their box's y.  Each key and the box's y act
 * only when a real keyboard opened F10, pressed them, and F10 is drawn.
 * The body is the last sleep's line, the monitor's why it ended.
 */
static void
f10_key(xkb_keysym_t sym, enum key_trust key)
{
	if (sym != XKB_KEY_l && sym != XKB_KEY_s && sym != XKB_KEY_r &&
	    sym != XKB_KEY_p)
		return;
	if (!panel_may_act(key, KEY_REAL, panel_real, true)) {
		warnx("panel 10: a client's keyboard does nothing here");
		return;
	}
	if (!panel_drawn) {
		warnx("panel 10: not drawn; nothing done");
		return;
	}
	switch (sym) {
	case XKB_KEY_l:
		if (session_locked())
			return;
		warnx("panel 10: locking the screen");
		panel_close();
		dom0_lock_activate();
		break;
#ifdef SWM_DOM0
	case XKB_KEY_s:
		warnx("panel 10: sleeping");
		panel_close();
		dom0_sleep();
		break;
	case XKB_KEY_r:
	case XKB_KEY_p:
		f10_ask(sym == XKB_KEY_r);
		warnx("panel 10: asking to %s", f10_pop.p.label);
		panel_draw();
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
 * ignored); the word on the body's last row while typed.  b steps to the
 * boot before, as the monitor saved its log on swmdata (up to four), l
 * back to this one.  Its keys on the keys line, its lines counted on the
 * bottom border (wl_f3.c).  Sampled on open, on a key, and once a second
 * while open and following this boot.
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

/* Line idx of F3 into raw: its keys line is wl_fscreen.h's. */
static void
f3_line(char *raw, size_t len, int idx)
{
	if (!f3_ok && idx == 1)
		(void)strlcpy(raw, F3_NO_REPLY, len);
	else if (f3_ok && idx > 0 && (uint32_t)(idx - 1) < f3.n)
		(void)snprintf(raw, len, "  %s", f3.line[idx - 1]);
}

/* F3's state now, its PANEL_* (wl_f3.c). */
static int
f3_state(void)
{
	return (f3_state_of(f3_typing, f3_ok, f3_ok ? f3.total : 0, f3_rows(),
	    f3_boot));
}

/* The bottom border's: the lines shown, of which boot, with which word. */
static void
f3_status(char *raw, size_t len)
{
	uint32_t	n, b;

	n = f3_shown();
	b = f3.total > f3_back ? f3.total - f3_back : 0;
	/* Typed, the word is on the prompt row: not twice. */
	f3_foot(raw, len, f3_boot, b - n + 1, n, f3.total, f3_typing ? "" :
	    f3_match);
}

/*
 * A key on F3: Up and Down scroll a line, Page Up and Page Down a page,
 * b steps a boot back, l to this boot;
 * "/" starts a word, printable keys and Backspace edit it, each asked
 * again as typed, Enter keeps it (Esc clears it, panel_key).  Only a
 * real keyboard's on an F3 a real keyboard opened, as F9's.
 */
static void
f3_key(xkb_keysym_t sym, bool real)
{
	size_t		len;
	uint32_t	max, page, back;
	int		state;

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
	/* /, b and l act only where the keys line shows them. */
	state = f3_state();
	if (sym == XKB_KEY_slash && (state & F3_S_LOG)) {
		warnx("panel 3: a filter typed");
		f3_typing = true;
		f3_match[0] = '\0';
		f3_end = 0;
		f3_back = 0;
		f3_sample();
		panel_draw();
		return;
	}
	if ((sym == XKB_KEY_b && (state & F3_S_LOG) && (state & F3_S_OLDER)) ||
	    (sym == XKB_KEY_l && (state & F3_S_PAST))) {
		f3_boot = sym == XKB_KEY_b ? f3_boot + 1 : 0;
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
 * LIST: names, never a passphrase).  Up and Down select one; Enter on a
 * saved one in range joins it (trunk_wifi_pick); on another, opens a box
 * that takes its passphrase, typed masked, Enter keeps it (WIFI, ADD) and
 * joins it, Esc drops it; a hidden one (a row a security) takes its
 * name first, typed in clear, and is saved KEYS_WIFI_HIDDEN, so the net
 * VM asks for it by name; d asks, then deletes one of the list (FORGET).
 * A real keyboard's alone, as F12's.  The passphrase lives here only
 * while it is typed, and is wiped at the save and at Esc.  The words are
 * wl_f5.c's, the keys line and the boxes wl_fscreen.c's.  Sampled on open
 * and once a second while open.
 */
static struct helper_net_status	 f5;
static bool			 f5_ok;
#define F5_WIFI_ROWS	(BUS_WIFI_SCAN_MAX + KEYS_WIFI_SLOTS + 1) /* Other */
/*
 * The lines: the head's (f5_heads), a line apart the networks' header
 * and each network a row, a line apart the last act's result, a line
 * apart the network top (f5_top_line) in the rows the body has left
 * (panel_net_at): no network row is ever pushed off by it.
 */
#define F5_LINES	(F5_HEADS + 2 + 1 + F5_WIFI_ROWS + 2 + 1 + \
			    HELPER_NET_NICS + HELPER_NET_PORTS + 1)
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
/* The popup up, panel_pop's while it is F5's: what it asks. */
static int			 f5_typing;	/* 0 or an F5_ASK_* */
#define F5_ASK_NAME	1		/* a hidden network's name */
#define F5_ASK_PASS	2		/* its passphrase */
#define F5_ASK_DELETE	3		/* d: y deletes f5_for */
#define F5_ASK_RADIO	4		/* w: y turns the radio off */
#define F5_ASK_MODE	5		/* u: y saves f5_uplink_asked */
static struct f5_pop		 f5_pop;
static char			 f5_pass[KEYS_WIFI_PASS_MAX + 1];
static struct bus_wifi_net	 f5_for;	/* the network typed for */
static bool			 f5_hidden;	/* f5_for a hidden row's */
/* The last act's result, and the network it was for. */
static char			 f5_msg[160];
static char			 f5_name[BUS_WIFI_SSID_MAX + 1];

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
		role = panel_nic_role(f5.nic, f5.nic_at, f5.nnic, i,
		    &r->uplink, up);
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

/* What F5 shows now, for wl_f5.c's words. */
static void
f5_view(struct f5_view *v)
{
	struct keys_settings	s;

	settings_now(&s);
	v->r = trunk_relay();
	v->s = &f5;
	v->ok = f5_ok;
	v->wifi_off = trunk_wifi_asked_off();
	v->mode = (int)s.uplink - 1;
	v->devvm = !devvm_uplink_consented() ? -1 : s.devvm == KEYS_SET_ON;
	v->run = privsep_run();
}

/* The head's lines, their kinds into kind: how many. */
static int
f5_nhead(enum f5_head *kind)
{
	struct f5_view	v;

	f5_view(&v);
	return (f5_heads(&v, kind));
}

/*
 * F5's lines now (f5_layout): the networks' list with an answer and a
 * Wi-Fi card or a network saved; the result with one.
 */
static void
f5_lay(struct f5_layout *l)
{
	enum f5_head	kind[F5_HEADS];
	uint64_t	st = trunk_relay()->wifi_link.state;

	f5_layout(l, f5_nhead(kind), f5_ok && (st != 0 || f5_nnet > 0),
	    f5_nnet, f5_msg[0] != '\0');
}

/* The networks' header's line; 0 with none. */
static int
f5_list_line(void)
{
	struct f5_layout	l;

	f5_lay(&l);
	return (l.list);
}

/* The top's header line. */
static int
f5_top_first(void)
{
	struct f5_layout	l;

	f5_lay(&l);
	return (l.top);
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

/* The network, the saved names and dev.vm's consent asked, never waited on. */
static void
f5_sample(void)
{
	if (!privsep_async_pending(f5_done))
		privsep_async_net_status(&f5_in, f5_done, NULL);
	devvm_uplink_ask();
	f5_wifi_sample();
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

/* The popup's question dropped, a typed passphrase's bytes wiped. */
static void
f5_type_end(void)
{
	explicit_bzero(f5_pass, sizeof(f5_pass));
	explicit_bzero(f5_pop.field, sizeof(f5_pop.field));
	f5_typing = 0;
	if (panel_pop == &f5_pop.p)
		panel_pop = NULL;
}

/*
 * F5's settings, the world's, saved and sent (settings_set): s whole,
 * what it is in words for the answer ("uplink", "dev.vm order"); a save
 * still out, "busy".  The answer said, or why not.
 */
static uint8_t		 f5_uplink_asked;	/* u's mode, asked first */
static const char	*f5_saving;

static void
f5_told(int rc, const char *err)
{
	if (rc != 0)
		(void)snprintf(f5_msg, sizeof(f5_msg), "%s not saved: %.80s",
		    f5_saving, err);
	else
		warnx("panel 5: %s saved", f5_saving);
	if (panel_open == 5)
		panel_draw();
}

static void
f5_save(const struct keys_settings *s, const char *what)
{
	f5_saving = what;
	if (settings_set(s, f5_told) != 0)
		(void)snprintf(f5_msg, sizeof(f5_msg), "%s not saved: busy",
		    what);
}

/* Uplink mode, a KEYS_SET_UPLINK_*, saved. */
static void
f5_uplink_set(uint8_t mode)
{
	struct keys_settings	s;

	settings_now(&s);
	s.uplink = mode;
	f5_save(&s, "uplink");
}

/*
 * WIFI ADD's or FORGET's answer (arg 1 an ADD): said with its network's
 * name, f5_name, the list asked again.
 */
static void
f5_wifi_told(int rc, const char *err, void *arg)
{
	bool	add = arg != NULL;

	if (add)
		explicit_bzero(arg, sizeof(struct helper_wifi));
	if (rc == 0) {
		(void)snprintf(f5_msg, sizeof(f5_msg), "%s: %s", add ?
		    "saved" : "deleted", f5_name);
		if (add)
			trunk_wifi_pick(&f5_for);	/* f5_busy held it */
		else
			trunk_wifi_again();
	} else if (add)
		(void)snprintf(f5_msg, sizeof(f5_msg), "not saved: %s, %.80s",
		    f5_name, err);
	else
		(void)snprintf(f5_msg, sizeof(f5_msg), "not deleted: %s",
		    f5_name);
	warnx("panel 5: a network %s", add ? (rc == 0 ? "saved" :
	    "not saved") : (rc == 0 ? "deleted" : "not deleted"));
	f5_sample();
	if (panel_open == 5)
		panel_draw();
}

static void	f5_answer(enum panel_answer, const char *, size_t,
		    enum key_trust, void *);

/* The popup for what f5_typing asks, its words now; panel_pop's. */
static void
f5_ask(void)
{
	struct f5_view	v;
	char		s[BUS_WIFI_SSID_MAX + 1];

	f5_view(&v);
	f5_ssid(s, sizeof(s), &f5_for);
	switch (f5_typing) {
	case F5_ASK_NAME:
		f5_name_box(&f5_pop, f5_for.ssid_len > 0 ? s : "");
		break;
	case F5_ASK_PASS:
		f5_pass_box(&f5_pop, s, f5_sae(), strlen(f5_pass));
		break;
	case F5_ASK_DELETE:
		f5_delete_box(&f5_pop, s);
		break;
	case F5_ASK_RADIO:
		f5_stop_box(&f5_pop, &v, F5_RADIO_OFF);
		break;
	default:
		f5_stop_box(&f5_pop, &v, f5_uplink_asked - 1);
		break;
	}
	f5_pop.p.answer = f5_answer;
	panel_pop = &f5_pop.p;
}

/*
 * The passphrase typed, with the network it was typed for (WIFI, ADD),
 * never the row a later scan put there; wiped once sent.
 */
static void
f5_join(void)
{
	static struct helper_wifi	 b;

	memset(&b, 0, sizeof(b));
	b.mode = HELPER_WIFI_ADD;
	memcpy(b.net.ssid, f5_for.ssid, KEYS_WIFI_SSID_MAX);
	b.net.ssid_len = f5_for.ssid_len;
	b.net.flags = (f5_sae() ? KEYS_WIFI_SAE : 0) |
	    (f5_hidden ? KEYS_WIFI_HIDDEN : 0);
	(void)strlcpy(b.net.pass, f5_pass, sizeof(b.net.pass));
	f5_ssid(f5_name, sizeof(f5_name), &f5_for);
	f5_type_end();
	privsep_async_wifi(&b, f5_wifi_told, &b);
	explicit_bzero(&b, sizeof(b));	/* sent: the passphrase */
}

/* d's y: f5_for deleted from the world's list (WIFI, FORGET). */
static void
f5_delete(void)
{
	static struct helper_wifi	 b;

	memset(&b, 0, sizeof(b));
	b.mode = HELPER_WIFI_FORGET;
	memcpy(b.net.ssid, f5_for.ssid, KEYS_WIFI_SSID_MAX);
	b.net.ssid_len = f5_for.ssid_len;
	f5_ssid(f5_name, sizeof(f5_name), &f5_for);
	privsep_async_wifi(&b, f5_wifi_told, NULL);
	explicit_bzero(&b, sizeof(b));
}

/*
 * F5's popup answered, a real keyboard's alone on a drawn F5 a real
 * keyboard opened.  Typing, a printable ASCII key and Backspace edit the
 * hidden network's name, Enter ending it, or the passphrase, Enter
 * sending it; y does what d, w or u asked; Esc, or any other key on a y
 * popup, drops it.
 */
static void
f5_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	size_t	n;
	int	what = f5_typing;
	uint8_t	c;

	(void)arg;
	if (!panel_may_act(trust, KEY_REAL, panel_real, panel_drawn)) {
		warnx("panel 5: a client's keyboard cannot answer F5");
		return;
	}
	switch (a) {
	case PANEL_TYPED:
	case PANEL_ERASE:
		c = len == 1 && (uint8_t)utf8[0] >= 0x20 &&
		    (uint8_t)utf8[0] <= 0x7e ? (uint8_t)utf8[0] : 0;
		if (what == F5_ASK_NAME) {
			if (a == PANEL_ERASE && f5_for.ssid_len > 0)
				f5_for.ssid[--f5_for.ssid_len] = 0;
			else if (c != 0 && f5_for.ssid_len < KEYS_WIFI_SSID_MAX)
				f5_for.ssid[f5_for.ssid_len++] = c;
		} else if (what == F5_ASK_PASS) {
			n = strlen(f5_pass);
			if (a == PANEL_ERASE && n > 0)
				f5_pass[n - 1] = '\0';
			else if (c != 0 && n < (f5_sae() ? KEYS_WIFI_PASS_MAX :
			    KEYS_WIFI_PSK_MAX))
				f5_pass[n] = (char)c;
		}
		f5_ask();
		break;
	case PANEL_YES:
		if (what == F5_ASK_NAME) {
			if (f5_for.ssid_len > 0)
				f5_typing = F5_ASK_PASS;
			f5_ask();
			break;
		}
		/* Short of WPA2's and WPA3's least: Enter waits. */
		if (what == F5_ASK_PASS && strlen(f5_pass) < F5_PASS_MIN) {
			f5_ask();
			break;
		}
		if (what == F5_ASK_PASS)
			f5_join();	/* then the passphrase wiped */
		else
			f5_type_end();
		if (what == F5_ASK_DELETE)
			f5_delete();
		else if (what == F5_ASK_RADIO)
			warnx("panel 5: Wi-Fi turning %s", trunk_wifi_toggle() ?
			    "off" : "on");
		else if (what == F5_ASK_MODE)
			f5_uplink_set(f5_uplink_asked);
		f5_sample();
		break;
	default:
		warnx("panel 5: %s", what == F5_ASK_NAME || what ==
		    F5_ASK_PASS ? "the network typed dropped" : "kept");
		f5_type_end();
		break;
	}
	panel_draw();
}

/*
 * Whether a WIFI ADD or FORGET waits for its answer: a new one waits
 * too, so each answer names its own network (f5_name).
 */
static bool
f5_busy(void)
{
	if (!privsep_async_pending(f5_wifi_told))
		return (false);
	(void)snprintf(f5_msg, sizeof(f5_msg), "busy: last change not "
	    "answered");
	return (true);
}

/*
 * A key on F5's networks: a real keyboard's alone.  Up and Down select,
 * PgUp and PgDn scroll the top; Enter on a saved network in range joins
 * it with its saved passphrase, the monitor's pick this boot, sent past
 * its cap (mon_wifi_given); on another it asks its passphrase, on a
 * hidden one its name first; d asks, then deletes a saved one; w turns
 * the radio off or on, u saves the next uplink mode, each asking first
 * when it stops the link the Internet is on; v, while the consent to
 * dev.vm's link stands, saves its place, first or last.
 */
static void
f5_key(xkb_keysym_t sym, enum key_trust key)
{
	const struct f5_net	*n = &f5_net[f5_sel];
	struct f5_view		 v;
	struct keys_settings	 s;
	uint8_t			 mode;

	if (!panel_may_act(key, KEY_REAL, panel_real, panel_drawn)) {
		warnx("panel 5: a client's keyboard cannot use F5");
		return;
	}
	f5_view(&v);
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
		f5_msg[0] = '\0';
		if (f5_busy())
			break;
		switch (f5_enter(f5_msg, sizeof(f5_msg), &v, n)) {
		case F5_ENTER_OTHER:
			memset(&f5_for, 0, sizeof(f5_for));
			f5_for.sec = BUS_WIFI_SEC_PSK;
			f5_hidden = true;
			f5_typing = F5_ASK_NAME;
			break;
		case F5_ENTER_PICK:
			trunk_wifi_pick(&n->net);
			warnx("panel 5: a saved network picked");
			break;
		case F5_ENTER_TYPE:
			f5_for = n->net;
			f5_hidden = n->net.ssid_len == 0;
			f5_typing = f5_hidden ? F5_ASK_NAME : F5_ASK_PASS;
			break;
		default:
			break;
		}
		if (f5_typing)
			f5_ask();
		break;
	case XKB_KEY_d:
		if (f5_sel >= f5_nnet || !n->known)
			return;
		f5_msg[0] = '\0';
		if (f5_busy())
			break;
		f5_for = n->net;
		f5_typing = F5_ASK_DELETE;
		f5_ask();
		break;
	case XKB_KEY_w:
	case XKB_KEY_W:
		if (v.r->wifi_link.state == 0)
			return;
		f5_msg[0] = '\0';
		if (f5_stops(&v, F5_RADIO_OFF)) {
			f5_typing = F5_ASK_RADIO;
			f5_ask();
			break;
		}
		warnx("panel 5: Wi-Fi turning %s", trunk_wifi_toggle() ?
		    "off" : "on");
		break;
	case XKB_KEY_u:
	case XKB_KEY_U:
		if (v.r->wifi_link.state == 0)
			return;
		f5_msg[0] = '\0';
		/* The next mode, saved in the world's settings and sent. */
		settings_now(&s);
		mode = (uint8_t)(s.uplink % KEYS_SET_UPLINK_MAX + 1);
		if (f5_stops(&v, mode - 1)) {
			f5_uplink_asked = mode;
			f5_typing = F5_ASK_MODE;
			f5_ask();
			break;
		}
		f5_uplink_set(mode);
		break;
	case XKB_KEY_v:
	case XKB_KEY_V:
		if (v.devvm < 0)
			return;
		f5_msg[0] = '\0';
		settings_now(&s);
		s.devvm = v.devvm == 1 ? KEYS_SET_OFF : KEYS_SET_ON;
		f5_save(&s, "dev.vm order");
		break;
	default:
		return;
	}
	f5_sample();
	panel_draw();
}

/* F5's state now, its keys' (wl_f5.h). */
static int
f5_state(void)
{
	const struct f5_net	*n = &f5_net[f5_sel];
	struct f5_view		 v;
	bool			 join;

	f5_view(&v);
	/* Enter joins Other, or one seen that is WPA2 or WPA3. */
	join = f5_sel < f5_nnet && (n->other || (n->seen &&
	    (n->net.sec & (BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE))));
	return (f5_keys_state(f5_list_line() > 0 && f5_nnet > 0, join,
	    f5_sel < f5_nnet && f5_net[f5_sel].known,
	    trunk_relay()->wifi_link.state != 0, trunk_wifi_asked_off(),
	    f5_ok && f5_cut(), v.devvm));
}

/* The selected network's line, drawn inverse; -1 none. */
static int
f5_sel_line(void)
{
	int	l = f5_list_line();

	return (l > 0 && f5_sel < f5_nnet ? l + 1 + (int)f5_sel : -1);
}

/*
 * Line idx of F5 into raw: the head (f5_heads); a line apart, the
 * networks' header and rows; a line apart, the last act's result; a
 * line apart again, the network top, in the rows left.
 */
static void
f5_line(char *raw, size_t len, int idx)
{
	struct f5_view		v;
	struct f5_layout	l;
	enum f5_head		kind[F5_HEADS];
	int			nh;

	f5_view(&v);
	nh = f5_heads(&v, kind);
	if (idx >= 1 && idx <= nh) {
		f5_head_line(raw, len, &v, kind[idx - 1]);
		return;
	}
	if (!f5_ok)
		return;
	f5_lay(&l);
	if (idx >= l.top)
		f5_top_line(raw, len, idx);
	else if (l.list > 0 && idx == l.list)
		f5_net_head(raw, len, &v, f5_nnet);
	else if (l.list > 0 && idx > l.list && idx <= l.list + (int)f5_nnet)
		f5_net_row(raw, len, &v, &f5_net[idx - l.list - 1]);
	else if (l.result > 0 && idx == l.result)
		f5_result(raw, len, f5_msg);
}

/*
 * F9 iommu: what the machine has to keep a device from the memory it was not
 * given, and how it is set.  First, alone, the approval: what waits, or the
 * last answer.  Then the cpu's virtualization; the IOMMU's kind; the groups
 * counted, those not strict said; the paths a VM can get on the GPUs
 * (GPU_STATUS); then, scrolled, each unit, a VT-d unit's interrupt
 * remapping, queued invalidation, pass-through, scalable mode and posted
 * interrupts from its cap and ecap (the VT-d spec's bits), an AMD-Vi unit
 * by its name; a line apart, the Intel ME or the AMD PSP, from the
 * monitor's FW_STATUS: each reads every page and no IOMMU stops it, so F9
 * says so in a note; a line apart, the approval records (GPU_ROMS); then
 * the device table (wl_f9.c): a row each PCI function, the bridges last.
 * Enter opens a row's detail (wl_f9.c), a
 * GPU's lines among it, Esc goes back; m on a network card that waits for
 * its measure opens it and asks to measure it; d asks to delete a record.
 * Every question is a popup (wl_fscreen.h).  Sampled on open from sysfs,
 * plain attributes, no device lock (a group's type takes the group's mutex,
 * held while a device joins or leaves it, not through a probe), again each
 * second while a measure runs; Up and Down select a row, Page Up and Page
 * Down scroll a page, a real keyboard's alone on an F9 one opened, as F1.
 */
#define F9_UNITS	64
/*
 * The fixed lines: the approval, alone, a line under it; the CPU, the
 * IOMMU, the groups, as this host has them, the GPUs' paths; then the
 * scrolled lines, from f9_dev0: the units, the ME's note, the records, the
 * device table, a line apart.
 */
#define F9_APPR_L	1
#define F9_CPU_L	(F9_APPR_L + 2)
/* The gpus line: under the groups when the host has them. */
#define F9_GPUS_L	(F9_CPU_L + 2 + (f9_ngroups > 0))

struct f9_unit {
	char		name[16];
	uint64_t	cap, ecap;	/* VT-d's */
};

static char		f9_cpu[16];
static char		f9_kind[8];	/* "VT-d", "AMD-Vi", "" */
static struct f9_unit	f9u[F9_UNITS];
static int		f9u_n;
static int		f9_ngroups;
static int		f9_dev0;	/* f9_sample's */
static int		f9_types[F9_GTYPES];	/* by domain type, DMA first */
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
 * F9's approval: the last answer's words, and the row they are of, on
 * the sample after it (f9_answer_new), gone at the next or at Enter.
 */
static struct helper_gpu_status	 f9_gs;
static bool			 f9_gs_ok;
static char			 f9_answer[96];
static bool			 f9_answer_new;
static char			 f9_answer_at[HELPER_GPU_ADDR];
static const char		*f9_answer_tag = "APPROVE";
/*
 * F9's ROM records (GPU_ROMS), read with GPU_STATUS; the record d asked
 * to delete, its row's, its address "" for none; its popup, and the
 * question's on a row opened.
 */
static struct helper_gpu_roms	 f9_roms;
static bool			 f9_roms_ok;
static struct helper_gpu_rom	 f9_ev;
static struct f9_pop		 f9_pop;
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
 * The display GPU's preempt timeouts, each engine's, by name, one line:
 * how long a job has to give way to another before the kernel resets
 * the engine.  The display GPU is addr's DRM card; none on a driver
 * without them.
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
static void	f9_pop_sync(void);
static struct ans_f9	f9_ans;	/* samples sent, y's, the card acted on */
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

/* NET_STATUS's, the last of the four: the table on all four. */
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
 * GPU_STATUS, GPU_ROMS, DEVVM_UPLINK and NET_STATUS asked, never waited
 * on; their replies in order (f9_gs_done, f9_roms_done, devvm_uplink_ask's,
 * f9_ns_done), the table filled on the last.  Four still out: asked
 * again once they are in.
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
	devvm_uplink_ask();
	privsep_async_net_status(&f9_ns_in, f9_ns_done,
	    (void *)(uintptr_t)ans_f9_sample(&f9_ans));
}

/* F9's approval line, the body's first, always drawn alone (wl_f9.c). */
static char		f9_appr[F9_DCOLS];

static void
f9_appr_build(void)
{
	f9_appr_line(f9_appr, sizeof(f9_appr), &f9t, &f9_gs, f9_answer_tag,
	    f9_answer);
}

/* The row Enter opened, its lines from this sample. */
static void
f9_detail_sample(void)
{
	static struct f9_usbs		 usb;
	const struct helper_devvm_uplink	*w;
	struct f9_uplink		 up;

	if (f9d.addr[0] == '\0')
		return;
	/* The open row's USB devices, when it is an xHCI the dom0 keeps. */
	f9_usb_read(&usb, "/sys", f9d.addr, f9_gs_ok ? &f9_gs : NULL);
	/* dev.vm's uplink, the monitor's word and what dev.vm let in. */
	memset(&up, 0, sizeof(up));
	if ((w = devvm_uplink_word()) != NULL) {
		up.read = true;
		up.m = *w;
	}
	up.let_in = devvm_let_in(devvm_devices(), &up.one);
	f9_detail_fill(&f9d, &f9t, f9_gs_ok ? &f9_gs : NULL, f9_roms_ok ?
	    &f9_roms : NULL, &usb, &up, f9_preempt, strcmp(f9_answer_at,
	    f9d.addr) == 0 ? f9_answer : NULL);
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
				(void)strlcpy(f9_cpu, "VT-x",
				    sizeof(f9_cpu));
			else if (strstr(p, " svm ") != NULL)
				(void)strlcpy(f9_cpu, "AMD-V",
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
	/*
	 * The GPUs' paths under the groups, the scrolled lines a line under
	 * them.
	 */
	f9_dev0 = F9_GPUS_L + 2;
	if (said != f9_dev0) {
		warnx("panel 9: table line %d", f9_dev0);
		said = f9_dev0;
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
	f9_view_filled(&f9v, &f9t);
	f9_appr_build();
	f9_detail_sample();
	f9_pop_sync();	/* a question its sample unasked: gone */
	/*
	 * y confirmed on a sample asked after it, never one out before, and
	 * only while the row open is still its card and its act.
	 */
	if (!ans_f9_ready(&f9_ans, seq, f9d.addr, f9d.ask_act,
	    f9d.ask_vendor, f9d.ask_device, f9_act_confirm(f9d.ask_act)))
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
	f9_me_note(note, len, panel_fw_ok, me == NULL ? NULL : psp ?
	    "AMD PSP" : "Intel ME", me != NULL ? me->ver : "");
}

/* Unit k's line of the part, its header at -1. */
static void
f9_unit(int k, char *raw, size_t len)
{
	f9_unit_line(raw, len, k >= 0 ? f9u[k].name : NULL,
	    strcmp(f9_kind, "AMD-Vi") == 0, k >= 0 ? f9u[k].cap : 0,
	    k >= 0 ? f9u[k].ecap : 0);
}

/*
 * The part's line i, above the device table: the units, the ME's note,
 * the records (wl_f9.c), a line under each.
 */
static void
f9_part_line(int i, char *raw, size_t len)
{
	char	note[F9_ME_NOTE];

	if (i < 0)
		return;
	if (i < f9_units_n()) {
		if (i <= f9u_n)
			f9_unit(i - 1, raw, len);
		return;
	}
	i -= f9_units_n();
	if (i < f9_note_n) {
		f9_note(note, sizeof(note));
		f9_wrap(note, panel_width - 2, 2, i, raw, len);
		return;
	}
	f9_rom_line(f9_roms_ok ? &f9_roms : NULL, &f9t, i - f9_note_n - 1,
	    raw, len);
}

/* The table's view kept on its rows as they are now: drawn first. */
static void
f9_view_now(void)
{
	char	note[F9_ME_NOTE];
	int	k;

	f9_note(note, sizeof(note));
	if ((k = f9_wrap_n(note, panel_width - 2, 2)) != f9_note_n)
		warnx("panel 9: note %d lines", k);
	f9_note_n = k;
	if ((k = f9_part()) != f9_part_n)
		warnx("panel 9: part %d lines", k);
	f9_part_n = k;
	f9_view_fix(&f9v, &f9t, f9_rows(), f9_part());
}

static void
f9_line(char *raw, size_t len, int idx)
{
	if (f9d.addr[0] != '\0') {
		/* A row opened: its lines in the body. */
		f9_detail_line(&f9d, panel_width, panel_body, idx - 1, raw,
		    len);
		return;
	}
	if (idx == F9_APPR_L)
		(void)snprintf(raw, len, "%s", f9_appr);
	else if (idx == F9_CPU_L)
		f9_cpu_line(raw, len, f9_cpu);
	else if (idx == F9_CPU_L + 1)
		f9_iommu_line(raw, len, f9_kind, f9u_n);
	else if (idx == F9_CPU_L + 2 && f9_ngroups > 0)
		f9_groups_line(raw, len, f9_ngroups, f9_types);
	else if (idx == F9_GPUS_L)
		(void)panel_status(raw, len, "gpus", f9_gpus);
	else if (idx >= f9_dev0 && idx - f9_dev0 < f9_rows())
		/* The part, the device table straight under it. */
		f9_part_line(f9_view_line(&f9v, &f9t, f9_rows(), f9_part(),
		    idx - f9_dev0, raw, len), raw, len);
}

/*
 * d asks to delete the record selected in the records' table, a card's
 * here or one not in the box, in a popup; y then deletes it (GPU_REVOKE),
 * any other key asks no more.  A real keyboard's alone, on an F9 a real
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

/* The delete popup answered: y deletes, any other key keeps it. */
static void
f9_delete_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	static char	addr[sizeof(f9_ev.addr)];

	(void)utf8;
	(void)len;
	(void)arg;
	f9_answer_tag = "DELETE";
	f9_answer_at[0] = '\0';
	if (a == PANEL_YES && panel_may_act(trust, KEY_REAL, panel_real,
	    panel_drawn)) {
		(void)strlcpy(addr, f9_ev.addr, sizeof(addr));
		privsep_async_gpu_revoke(&f9_ev, f9_evict_done, addr);
		f9_ev.addr[0] = '\0';	/* asked: no more */
		f9_pop_sync();
		panel_draw();
		return;
	}
	(void)strlcpy(f9_answer, "not deleted", sizeof(f9_answer));
	warnx("panel 9: %s: %s", f9_ev.addr, f9_answer);
	f9_ev.addr[0] = '\0';
	f9_answer_new = true;
	f9_sample();
	f9_pop_sync();
	panel_draw();
}

static bool
f9_delete_key(xkb_keysym_t sym, bool real)
{
	if (sym != XKB_KEY_d)
		return (false);
	if (!real || !panel_real || !panel_drawn) {
		warnx("panel 9: a client's keyboard deletes nothing");
		return (true);
	}
	f9_answer_tag = "DELETE";
	f9_answer[0] = '\0';
	/* A record's row of the records' table: its record. */
	if (!f9_roms_ok || f9_view_rec(&f9v, &f9t) < 0)
		(void)strlcpy(f9_answer, "no record", sizeof(f9_answer));
	else {
		f9_ev = f9_roms.r[f9_view_rec(&f9v, &f9t)];
		warnx("panel 9: asking to delete record %s", f9_ev.addr);
	}
	f9_appr_build();
	f9_pop_sync();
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

/* DEVVM_UPLINK's CONSENT or REVOKE (f9_act): its answer, heard first. */
static void
f9_up_done(int rc, const char *err, void *arg)
{
	(void)arg;
	(void)strlcpy(f9_answer, rc != 0 ? err : devvm_uplink_consented() ?
	    "uplink on: consent recorded" : "uplink off: record deleted",
	    sizeof(f9_answer));
	f9_acted();
}

/* The act asked, never waited on; its answer to f9_act_done. */
static void
f9_act(const struct f9_detail *d)
{
	static int	rom;

	if (d->ask_act == F9_ACT_UPLINK || d->ask_act == F9_ACT_UPLINK_OFF) {
		/* The adapter asked about: the monitor checks it is the one. */
		if (d->ask_act == F9_ACT_UPLINK)
			devvm_uplink_act(HELPER_UPLINK_CONSENT, &d->ask_dev,
			    f9_ans.pass, f9_up_done);
		else
			devvm_uplink_act(HELPER_UPLINK_REVOKE, &d->ask_dev,
			    NULL, f9_up_done);
		return;
	}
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

/* What f9_detail_press asked of the panel (F9_DK_*), done. */
static void
f9_detail_done(int rc)
{
	f9_pop_sync();
	switch (rc) {
	case F9_DK_DRAW:
		panel_draw();
		break;
	case F9_DK_REFUSED:
		warnx("panel 9: a client's keyboard approves nothing");
		panel_draw();
		break;
	case F9_DK_NO:
		warnx("panel 9: %s: %s cancelled", f9d.addr,
		    f9_act_name(f9d.ask_act));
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
 * A row's question answered in its popup: y, or for a ROM's the
 * password and Enter, does it; any other key, or Esc, does not.  A
 * real keyboard's alone, on an F9 a real keyboard opened and drew.
 */
static void
f9_ask_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	(void)arg;
	f9_detail_done(f9_ask_key(&f9d, a, utf8, len,
	    panel_may_act(trust, KEY_REAL, panel_real, panel_drawn),
	    panel_width, panel_body));
}

/*
 * F9's popup as its state has it: the record d asked to delete, else the
 * row open's question; with neither, none.  Its words made again each
 * time: the password's stars, a sample's sessions.
 */
static void
f9_pop_sync(void)
{
	if (f9_ev.addr[0] != '\0') {
		f9_pop_delete(&f9_pop, &f9_ev);
		f9_pop.p.answer = f9_delete_answer;
	} else if (f9d.addr[0] != '\0' && f9d.ask) {
		f9_pop_ask(&f9_pop, &f9d, &f9t, f9_gs_ok ? &f9_gs : NULL);
		f9_pop.p.answer = f9_ask_answer;
	} else {
		if (panel_pop == &f9_pop.p)
			panel_pop = NULL;
		return;
	}
	if (panel_open == 9)
		panel_pop = &f9_pop.p;
}

/*
 * A key on a row's detail (f9_detail_press).  On a row with an act
 * (F9_ACT_*: a GPU whose ROM waits, a NIC that waits for its measure, one
 * measured), Enter asks in a popup (f9_ask_answer).  A real keyboard's
 * alone, on an F9 a real keyboard opened and drew, as F10's keys.
 * Before it acts, F9 samples again: the card asked about must still have
 * that act at its address.  Up, Down, Page Up and Page Down scroll it.
 */
static void
f9_detail_keys(xkb_keysym_t sym, bool real)
{
	int	key;

	key = sym == XKB_KEY_Up ? F9_UP : sym == XKB_KEY_Down ? F9_DOWN :
	    sym == XKB_KEY_Prior ? F9_PGUP : sym == XKB_KEY_Next ? F9_PGDN :
	    sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter ? F9_ENTER :
	    F9_OTHER;
	f9_detail_done(f9_detail_press(&f9d, key, NULL, 0, real &&
	    panel_real && panel_drawn, panel_width, panel_body));
}

/*
 * A key on F9: Up and Down select a record's row or a device's, one
 * list, the lines scrolled to it; Enter opens it; m opens a network
 * card that waits for its measure and asks to measure it; d asks to
 * delete a record; Page Up and Page Down scroll a page; only a real
 * keyboard's on an F9 a real keyboard opened, as F1's.
 * Opened, f9_detail_keys; Esc (panel_key) goes back.
 */
static void
f9_key(xkb_keysym_t sym, bool real)
{
	bool	m;
	int	key, dev = f9_view_dev(&f9v, &f9t);

	if (panel_real && !real) {
		warnx("panel 9: a client's keyboard cannot scroll");
		return;
	}
	if (f9d.addr[0] != '\0') {
		f9_detail_keys(sym, real);
		return;
	}
	if (f9_delete_key(sym, real))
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
		f9_pop_sync();
		panel_draw();
		return;
	}
	key = sym == XKB_KEY_Up ? F9_UP : sym == XKB_KEY_Down ? F9_DOWN :
	    sym == XKB_KEY_Prior ? F9_PGUP : sym == XKB_KEY_Next ? F9_PGDN : 0;
	if (key != 0 && f9_view_key(&f9v, &f9t, f9_rows(), f9_part(), key))
		panel_draw();
}

/*
 * F9's own keys and *state now (panel_keys_now): a row opened, its act;
 * the table, its rows, what the one selected has.
 */
static const struct panel_keys *
f9_keys_now(int *state)
{
	if (f9d.addr[0] != '\0') {
		*state = f9_detail_state(&f9d, panel_width, panel_body);
		return (&f9_keys_open);
	}
	f9_view_now();
	*state = f9_view_state(&f9v, &f9t, f9_rows(), f9_part());
	return (&f9_keys_list);
}

/* F9's selected row's line (panel_sel_line), -1 none or a row opened. */
static int
f9_sel_line(void)
{
	int	i;

	if (f9d.addr[0] != '\0')
		return (-1);
	f9_view_now();
	i = f9_view_sel(&f9v, &f9t, f9_rows(), f9_part());
	return (i < 0 ? -1 : f9_dev0 + i);
}

/*
 * F1 help: the window manager explained, live (wl_f1.c has its words).
 * The index, a row a section; Enter opens one as its page, Esc goes back
 * to the index.  "keys" is every binding the compositor holds when F1
 * opens, its chord and its action's line (the action table's,
 * scrotwmos.conf(5)'s words); the tutorial names the key each step is
 * bound to now; About is the system's, read as it is drawn.  On a page
 * Up and Down scroll a line, Page Up and Page Down a page.
 */
#define F1_KEYS		256	/* the bindings listed at most */
#define F1_CHORD	24	/* the chord's column */
#define F1_ABOUT_N	5	/* About's lines at most */

static struct f1_view	f1v;	/* the index or a page, wl_f1.h */
static char	f1_bound[F1_KEYS][PANEL_RAW];
static int	f1_nbound;
static char	f1_tutor[16][PANEL_RAW];
static int	f1_ntutor;
static char	f1_about_l[F1_ABOUT_N][PANEL_RAW];
static int	f1_nabout;

/* An About line, label and value; none for an empty value or past the last. */
static void
f1_about_add(const char *label, const char *value)
{
	if (value[0] != '\0' && f1_nabout < F1_ABOUT_N)
		f1_about_row(f1_about_l[f1_nabout++], PANEL_RAW, label, value);
}

/*
 * About, from the system: the version (mk/version.mk), the commit's date,
 * the kernel, the BIOS's version and the microcode's (FW_STATUS, asked as
 * F1 opens, read again as it comes, panel_fw_done).
 */
static void
f1_about(void)
{
	struct utsname	u;
	uint32_t	j;

	f1_nabout = 0;
	f1_about_add("version", buildstr);
#ifdef SWM_BUILDDATE
	f1_about_add("built", SWM_BUILDDATE);
#endif
	if (uname(&u) == 0)
		f1_about_add("kernel", u.release);
	/* As F8 lists them; F8 has the BIOS's vendor and date. */
	for (j = 0; j < panel_fw.n; j++)
		if (strcmp(panel_fw.f[j].what, "bios") == 0)
			f1_about_add("bios", panel_fw.f[j].ver);
	for (j = 0; j < panel_fw.n; j++)
		if (strcmp(panel_fw.f[j].what, "microcode") == 0)
			f1_about_add("microcode", panel_fw.f[j].ver);
}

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
	(void)snprintf(out, len, "not bound");
	return (-1);
}

/*
 * The live sections, built as F1 opens: every binding, and the tutorial
 * with the keys its steps are bound to now.  Its move goes to the first
 * other workspace of the focused one's session, the only kind a move
 * may reach, and its last step back to where it began; a session with
 * no other workspace has neither step, the rest numbered on.  A num of
 * F1_WS_OTHER or F1_WS_START is one of those, resolved here.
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
		{ FN_SPAWN_CUSTOM, 0, "term", "Open a second terminal." },
		{ FN_FOCUS_NEXT, 0, NULL,
		    "Move the focus to the first terminal." },
		{ FN_SWAP_MAIN, 0, NULL, "Make it the main window." },
		{ FN_CYCLE_LAYOUT, 0, NULL, "Change to the next layout." },
		{ FN_MASTER_GROW, 0, NULL, "Make the master area larger." },
		{ FN_MVWS_N, F1_WS_OTHER, NULL,
		    "Send the window to workspace" },
		{ FN_WS_N, F1_WS_OTHER, NULL, "Follow the window to workspace" },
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
	f1_nbound = 0;
	for (i = 0; i < (size_t)n; i++) {
		if (binding_chord(bs[i], chord, sizeof(chord)) != 0)
			continue;
		f1_line_of(bs[i], line, sizeof(line));
		(void)snprintf(f1_bound[f1_nbound++], PANEL_RAW, "%-*s %s",
		    F1_CHORD - 1, chord, line);
	}
	warnx("panel 1: keys, %d bindings", f1_nbound);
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
		if (num == F1_WS_OTHER || num == F1_WS_START) {
			if (other < 0)
				continue;
			num = (num == F1_WS_OTHER ? other : start) + 1;
			(void)snprintf(what, sizeof(what), "%s %d.",
			    steps[i].what, num);
		} else
			(void)strlcpy(what, steps[i].what, sizeof(what));
		(void)f1_chord_of(steps[i].a, num, steps[i].spawn, chord,
		    sizeof(chord));
		(void)snprintf(f1_tutor[f1_ntutor], PANEL_RAW, "%2d  %-38s %s",
		    f1_ntutor + 1, what, chord);
		f1_ntutor++;
	}
}

/*
 * The open page's lines, and its line k: the built ones, About's, or the
 * text's.
 */
static int
f1_page_n(void)
{
	return (f1v.sel == F1_KEYS_SEC ? f1_nbound : f1v.sel == F1_TUTOR_SEC ?
	    f1_ntutor : f1v.sel == F1_ABOUT ? f1_nabout : f1_text_n(f1v.sel));
}

static const char *
f1_page_text(int k)
{
	const char	*t;

	t = f1v.sel == F1_KEYS_SEC ? f1_bound[k] : f1v.sel == F1_TUTOR_SEC ?
	    f1_tutor[k] : f1v.sel == F1_ABOUT ? f1_about_l[k] :
	    f1_text(f1v.sel, k);
	return (t != NULL ? t : "");
}

/* F1's view now: the body's lines and the open page's, as last drawn. */
static struct f1_view *
f1_now(void)
{
	f1v.rows = panel_body;
	f1v.n = f1_page_n();
	f1v.text = f1_page_text;
	return (&f1v);
}

/*
 * A key on F1: on the index Up and Down select a section, Page Up and
 * Page Down a page of them, and Enter opens it; on a page Up and Down
 * scroll a line, Page Up and Page Down a page.  Only a real keyboard's
 * on an F1 a real keyboard opened, as F2's.
 */
static void
f1_key(xkb_keysym_t sym, bool real)
{
	struct f1_view	*v = f1_now();
	int		 page = f1_page_step(v), d;

	if (panel_real && !real) {
		warnx("panel 1: a client's keyboard cannot use help");
		return;
	}
	if (!v->page && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter)) {
		warnx("panel 1: opening %s", f1_name(v->sel));
		v->page = true;
		v->top = 0;
		if (v->sel == F1_ABOUT)
			f1_about();
		panel_draw();
		return;
	}
	d = sym == XKB_KEY_Up ? -1 : sym == XKB_KEY_Down ? 1 :
	    sym == XKB_KEY_Prior ? -page : sym == XKB_KEY_Next ? page : 0;
	if (d == 0)
		return;
	f1_move(v, d);
	panel_draw();
}

/*
 * F11 time travel (bin/swm-wl/wl_f11.c): asked on open and each
 * second, as F6.  Asking and acting take, on an F11 a real keyboard opened
 * and drew, as F2's, a real keyboard for "on" and a kept one for the
 * rest (f11_act_needs).
 */
static struct f11	f11;
/* F11's question, panel_pop while it is up. */
static struct panel_popup	f11_pop;
static void	f11_pop_sync(void);
static void	f11_pop_answer(enum panel_answer, const char *, size_t,
	    enum key_trust, void *);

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
	f11_pop_sync();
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
		    "do that: it was not there at boot or accepted on the USB "
		    "screen");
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
	f11_pop_sync();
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

/*
 * What a key or a popup's answer left to do (f11_press, f11_pop_answered),
 * asked F11's question before it: the act sent, its password wiped as
 * soon as the request holds it; the popup up or down; drawn.
 */
static void
f11_did(enum f11_do d, uint32_t asked)
{
	switch (d) {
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
		f11_sent(&f11);	/* the request has it */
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
		f11_sent(&f11);	/* the request has it */
		break;
	}
	f11_pop_sync();
	panel_draw();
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
	f11_did(f11_press(&f11, sym, utf8, utf8_len, f11_may, &key), asked);
}

/*
 * F11's question up or gone: the F screens' popup (wl_fscreen.h) its
 * words now, its password's stars too, or none.
 */
static void
f11_pop_sync(void)
{
	panel_pop_show(&f11_pop, f11_popup(&f11, &f11_pop), f11_pop_answer);
}

/*
 * F11's popup answered (panel_popup_key, a real keyboard's already when
 * F11 is): F11's own key for it (f11_pop_answered), its gates on trust.
 */
static void
f11_pop_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	uint32_t	asked = f11.ask;

	(void)arg;
	f11_did(f11_pop_answered(&f11, a, utf8, len, f11_may, &trust),
	    asked);
}

/*
 * A list panel's rows (the iconified windows', the disposables'): n of
 * them, the selected one at at, -1 when it is not in the list.
 * panel_list_top: the first row drawn, so the selection stays in the
 * body.  panel_list_key: a key on a list panel: LIST_MOVE, select *to
 * (Up, Down); LIST_GONE, the list changed under the selection, select
 * the first; LIST_PICK, act on at (a real Enter on a list drawn);
 * LIST_NONE, nothing.  On a list a real keyboard opened, no client
 * moves or acts.
 */
enum list_do { LIST_NONE, LIST_MOVE, LIST_GONE, LIST_PICK };

static int
panel_list_top(int at)
{
	return (at >= panel_body ? at - panel_body + 1 : 0);
}

static enum list_do
panel_list_key(int panel, xkb_keysym_t sym, bool real, int n, int at,
    int *to)
{
	*to = 0;
	if (panel_real && !real) {
		warnx("panel %d: a client's keyboard does nothing here", panel);
		return (LIST_NONE);
	}
	switch (sym) {
	case XKB_KEY_Up:
		*to = at > 0 ? at - 1 : 0;
		return (n > 0 ? LIST_MOVE : LIST_NONE);
	case XKB_KEY_Down:
		*to = at == -1 ? 0 : at < n - 1 ? at + 1 : n - 1;
		return (n > 0 ? LIST_MOVE : LIST_NONE);
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		break;
	default:
		return (LIST_NONE);
	}
	if (!panel_drawn) {
		warnx("panel %d: not drawn; nothing done", panel);
		return (LIST_NONE);
	}
	if (at == -1) {
		warnx("panel %d: the list changed; nothing done", panel);
		return (LIST_GONE);
	}
	return (LIST_PICK);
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
	return (panel_list_top(un_at(u)));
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
	int		 n, at, to;

	n = un_list(&u);
	at = un_at(&u);
	switch (panel_list_key(PANEL_UNICONIFY, sym, real, n, at, &to)) {
	case LIST_MOVE:
		un_sel = u.w[to]->handle;
		panel_draw();
		return;
	case LIST_GONE:
		un_first();
		panel_draw();
		return;
	case LIST_PICK:
		break;
	default:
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
 * The disposables (MOD+Shift+P), a panel with no Fn key: the dom0 runs
 * no search program.  Its rows are the shapes that the session of the
 * workspace it opened on lists (session_disposable); a real Enter starts
 * the one selected on that workspace (disposable_start).  The selection
 * is the shape's name: a reload that changes the list moves the rows.
 * A session that lists none: one line says so.
 */
#define PANEL_DISPOSABLE	14

static int		dp_ws = -1;	/* the workspace it opened on */
static char		dp_sel[SWM_SESSION_NAME_MAX];	/* "": none */

/* The session of the workspace it opened on, and its shapes: how many. */
static int
dp_list(struct swm_session **cs)
{
	struct swm_workspace	*ws;

	ws = workspace_lookup(&wscr.base, dp_ws);
	*cs = ws != NULL ? ws_spawn_session(ws) : NULL;
	return (*cs != NULL ? (*cs)->nshapes : 0);
}

/* The selected shape's row; -1 when it is not in the list. */
static int
dp_at(const struct swm_session *cs, int n)
{
	int	i;

	for (i = 0; i < n; i++)
		if (strcmp(cs->shapes[i], dp_sel) == 0)
			return (i);
	return (-1);
}

static void
dp_pick(const struct swm_session *cs, int i)
{
	(void)strlcpy(dp_sel, cs->shapes[i], sizeof(dp_sel));
}

/* The first row selected; none, "". */
static void
dp_first(void)
{
	struct swm_session	*cs;

	dp_sel[0] = '\0';
	if (dp_list(&cs) > 0)
		dp_pick(cs, 0);
}

/* The first row drawn: the selection stays in the body. */
static int
dp_top(void)
{
	struct swm_session	*cs;
	int			 n;

	n = dp_list(&cs);
	return (panel_list_top(dp_at(cs, n)));
}


static void
dp_line(char *raw, size_t len, int idx)
{
	struct swm_session	*cs;
	int			 n, i;

	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Enter starts "
		    "it    Esc closes");
		return;
	}
	if ((n = dp_list(&cs)) == 0) {
		if (idx == 1)
			(void)snprintf(raw, len, "  This workspace's session "
			    "starts no disposable.");
		return;
	}
	if ((i = dp_top() + idx - 1) >= n)
		return;
	(void)snprintf(raw, len, "%c %s", strcmp(cs->shapes[i], dp_sel) == 0 ?
	    '>' : ' ', cs->shapes[i]);
}

static void
dp_key(xkb_keysym_t sym, bool real)
{
	struct swm_session	*cs;
	struct swm_workspace	*ws;
	int			 n, at, to;

	n = dp_list(&cs);
	at = dp_at(cs, n);
	switch (panel_list_key(PANEL_DISPOSABLE, sym, real, n, at, &to)) {
	case LIST_MOVE:
		dp_pick(cs, to);
		panel_draw();
		return;
	case LIST_GONE:
		dp_first();
		panel_draw();
		return;
	case LIST_PICK:
		break;
	default:
		return;
	}
	if ((ws = workspace_lookup(&wscr.base, dp_ws)) == NULL)
		return;
	warnx("panel %d: disposable %s to start", PANEL_DISPOSABLE, dp_sel);
	panel_close();
	disposable_start(ws, cs->shapes[at]);
}

/* MOD+Shift+P: the list opens, for the focused workspace's session. */
void
panel_disposable(bool real)
{
	struct swm_region	*r = wscr.base.r_focus;

	if (r == NULL || r->ws == NULL)
		return;
	/* A client's keys never move a list a real keyboard opened. */
	if (panel_open == PANEL_NONE || !panel_real || real)
		dp_ws = r->ws->idx;
	panel_toggle(PANEL_DISPOSABLE, real);
}

/*
 * scrotwmctl's clients (MOD+Shift+U, ctl_clients), a panel with no Fn
 * key, a real keyboard's alone: no program opens it (main.c).  Each
 * client of the control socket: those that wait first, then those that
 * ask nothing yet, then the approved; its pid, uid and program as read
 * at its connect (ctl_rows) and what it asks.  No row is selected until
 * a key moves to one: not at the open, not after a decision, not when
 * the row selected goes.  Enter approves the one selected, if it waits;
 * Delete refuses it, or revokes its approval, its jobs stopped
 * (ctl_keyboard_decide).  Only a keyboard as trusted as ctl_act_needs
 * says, on the list drawn, decides: a client, of this uid like every
 * client of the socket, approves nothing, its own connection or another.
 * The selection is the client's id, never its place: one that comes or
 * goes moves the rows, never the selection.
 */
#define PANEL_CTL	15
#define CTL_ROWS	64
/* The appliance is PID 1 (swm_is_pid1), the dom0 build's alone. */
#ifdef SWM_DOM0
#define CTL_PID1	swm_is_pid1
#else
#define CTL_PID1	0
#endif

static uint64_t		ctl_sel;	/* the client selected; 0 none */

static int
ctl_list(struct ctl_row *rows)
{
	return (ctl_rows(rows, CTL_ROWS));
}

/* The selected client's row; -1 when none is, or it is gone. */
static int
ctl_at(const struct ctl_row *rows, int n)
{
	int	i;

	for (i = 0; i < n && ctl_sel != 0; i++)
		if (rows[i].id == ctl_sel)
			return (i);
	return (-1);
}

static int
ctl_top(void)
{
	struct ctl_row	rows[CTL_ROWS];
	int		n;

	n = ctl_list(rows);
	return (panel_list_top(ctl_at(rows, n)));
}

static void
ctl_line(char *raw, size_t len, int idx)
{
	struct ctl_row	rows[CTL_ROWS];
	int		n, i;

	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Enter approves    "
		    "Delete refuses or revokes    Esc closes");
		return;
	}
	if ((n = ctl_list(rows)) == 0) {
		if (idx == 1)
			(void)snprintf(raw, len, "  No client of scrotwmctl.");
		return;
	}
	if ((i = ctl_top() + idx - 1) >= n)
		return;
	(void)snprintf(raw, len, "%c %-8s pid %d uid %u %s: %s",
	    rows[i].id == ctl_sel ? '>' : ' ', rows[i].approved ? "approved" :
	    rows[i].waits ? "waits" : "idle", (int)rows[i].pid,
	    (unsigned)rows[i].uid, rows[i].exe, rows[i].asks);
}

static void
ctl_key(xkb_keysym_t sym, enum key_trust key)
{
	struct ctl_row	rows[CTL_ROWS];
	int		n, at, to;
	bool		yes = true;

	n = ctl_list(rows);
	at = ctl_at(rows, n);
	if (sym == XKB_KEY_Delete || sym == XKB_KEY_BackSpace) {
		/* As Enter's pick: on the list drawn, a row selected. */
		if (!panel_drawn || at == -1) {
			ctl_sel = 0;
			panel_draw();
			return;
		}
		yes = false;
	} else {
		switch (panel_list_key(PANEL_CTL, sym, key != KEY_PROGRAM, n,
		    at, &to)) {
		case LIST_MOVE:
			ctl_sel = rows[to].id;
			panel_draw();
			return;
		case LIST_GONE:
			ctl_sel = 0;
			panel_draw();
			return;
		case LIST_PICK:
			break;
		default:
			return;
		}
	}
	if (!panel_may_act(key, ctl_act_needs(CTL_PID1), panel_real,
	    panel_drawn)) {
		warnx("panel %d: this keyboard decides nothing here",
		    PANEL_CTL);
		return;
	}
	(void)ctl_keyboard_decide(rows[at].id, yes);
	ctl_sel = 0;
	panel_draw();
}

/*
 * A real keyboard's MOD+Shift+U: the list opens, over any panel, or
 * stays (Esc closes it).
 */
void
panel_ctl(void)
{
	panel_toggle(PANEL_CTL, true);
}

/* The clients changed: the list, if open, drawn again. */
void
panel_ctl_changed(void)
{
	if (panel_open == PANEL_CTL)
		panel_draw();
}

/*
 * F12 settings: the world's pointer and keyboard, a row each, as in
 * force now (settings_now); the rows' words and steps in wl_f12.c.  Up
 * and Down select; + and - change the row selected, written to the
 * world's record at once and set on every device.  A change takes a real
 * keyboard's key on an F12 a real keyboard opened and drew, so a program
 * cannot change a setting unseen; a program's keys do nothing.
 */
static int		f12_sel;
/* A failed save's reason, "" none: the body's first line says it. */
static char		f12_msg[PANEL_RAW - PANEL_STATUS_COL -
			    sizeof("failed: ")];

/* A setting's save answered: not saved, the body says why. */
static void
f12_told(int rc, const char *err)
{
	if (rc != 0) {
		warnx("panel 12: not saved: %s", err);
		(void)strlcpy(f12_msg, err, sizeof(f12_msg));
	}
	if (panel_open == 12)
		panel_draw();
}

static void
f12_key(xkb_keysym_t sym, enum key_trust key)
{
	struct keys_settings	s;

	if (panel_real && key == KEY_PROGRAM) {
		warnx("panel 12: a client's keyboard cannot use F12");
		return;
	}
	if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) {
		f12_sel = panel_step(f12_sel, sym == XKB_KEY_Up ? -1 : 1,
		    F12_ROWS - 1);
		panel_draw();
		return;
	}
	/* Saved, the row shows its new value; not, the body says why. */
	settings_now(&s);
	switch (f12_change(&s, f12_sel, sym, key, panel_real, panel_drawn)) {
	case F12_NONE:
		return;
	case F12_REFUSED:
		warnx("panel 12: a client's keyboard cannot change a setting");
		return;
	default:
		break;
	}
	f12_msg[0] = '\0';
	if (settings_set(&s, f12_told) != 0)
		(void)strlcpy(f12_msg, "busy, press again", sizeof(f12_msg));
	panel_draw();
}

/*
 * The open screen's own keys and *state, its PANEL_* now; NULL, a screen
 * not on wl_fscreen.h yet.  The help page's, those it was opened on.
 */
static const struct panel_keys *
panel_keys_now(int *state)
{
	if (panel_open == 1)
		return (f1_keys(f1_now(), state));
	if (panel_open == 3) {
		*state = f3_state();
		return (&f3_keys);
	}
	if (panel_open == 4 && f4_open) {
		*state = PANEL_S_BACK | (f4d.n > panel_body ? PANEL_S_SCROLLS :
		    0);
		return (&f4_keys_open);
	}
	if (panel_open == 4) {
		*state = (f4_picked ? PANEL_S_ROWS : 0) |
		    (f4_count() > f4_shown() ? PANEL_S_SCROLLS : 0);
		return (&f4_keys_list);
	}
	if (panel_open == 5) {
		*state = f5_state();
		return (&f5_keys);
	}
	if (panel_open == 6)
		return (f6_keys_now(state));
	if (panel_open == 7)
		return (f7_keys_now(state));
	if (panel_open == 8)
		return (f8_view_keys(&f8v, f8_over(), state));
	if (panel_open == 9)
		return (f9_keys_now(state));
	if (panel_open == 10) {
		*state = session_locked() ? 0 : F10_S_UNLOCKED;
#ifdef SWM_DOM0
		*state |= F10_S_POWER;
#endif
		return (&f10_keys);
	}
	if (panel_open == 12) {
		*state = PANEL_S_ROWS;
		return (&f12_keys);
	}
	if (panel_open == 11)
		return (f11_keys_now(&f11, state));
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
	if (panel_help != NULL)
		return (-1);
	if (panel_open == 1)
		return (f1_sel_line(f1_now()));
	if (panel_open == 4)
		return (f4_open || !f4_picked ? -1 : 2 + f4_sel - f4_top);
	if (panel_open == 5)
		return (f5_sel_line());
	if (panel_open == 6)
		return (f6_open[0] == '\0' ? f6_sel_line() : -1);
	if (panel_open == 7)
		return (f7d.port[0] != '\0' ? -1 : f7_sel_line());
	if (panel_open == 8)
		return (f8_view_sel_line(&f8v, f8_over()));
	if (panel_open == 9)
		return (f9_sel_line());
	if (panel_open == 12)
		return (f12_sel_line(f12_sel, f12_msg[0] != '\0'));
	if (panel_open == 11)
		return (f11_sel_line(&f11));
	if (panel_open != 2)
		return (-1);
	if (f2_open[0] != '\0')
		return (f2p_n > 0 ? 5 + f2p_sel - f2p_top() : -1);
	if (f2e_open[0] != '\0' || f2_rows() == 0)
		return (-1);
	return (f2_sel_line());
}

/*
 * The open screen's prompt row while it takes typed input (PANEL_S_PROMPT)
 * into raw; false: none, or a screen not on wl_fscreen.h yet.
 */
static bool
panel_prompt_now(char *raw, size_t len)
{
	if (panel_help != NULL || panel_open != 3 || !f3_typing)
		return (false);
	panel_prompt(raw, len, F3_PROMPT, f3_match);
	return (true);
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
		panel_popup_keys(raw, len, panel_pop, panel_width);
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
	struct keys_settings	 s;
	int			 state;

	raw[0] = '\0';
	if (panel_help != NULL) {
		if (idx == 0)
			panel_help_keys(raw, len, help_lines() - 1 >
			    panel_body - 1 ? PANEL_S_SCROLLS : 0, panel_width);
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
		f1_line(raw, len, idx, f1_now());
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
		if (idx == 1)
			f10_status(raw, len, dom0_sleep_last());
		break;
	case 11:
		f11_line(&f11, time(NULL), idx, raw, len);
		break;
	case 12:
		settings_now(&s);
		f12_line(raw, len, idx, &s, f12_msg);
		break;
	case 9:
		f9_line(raw, len, idx);
		break;
	case PANEL_UNICONIFY:
		un_line(raw, len, idx);
		break;
	case PANEL_DISPOSABLE:
		dp_line(raw, len, idx);
		break;
	case PANEL_CTL:
		ctl_line(raw, len, idx);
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
 * memory as a bar, the used part.
 */
static void
panel_graphs(const struct panel_grid *g, const float fg[4],
    const float dim[4])
{
	int	j, i, k, max, r, cells, x0, w, used, hh, y;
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
	 * window saw.  A disk's row on the list: its line less the lines
	 * scrolled.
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
			    (r = 4 + f6_disk_at(j) - f6v.top) >= 5 &&
			    r <= g->rows - 3)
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
	if (panel_open != 8 || f8v.opened)
		return;
	/* The head's: body line i on row 4 + i, each from F8_GRAPH_COL. */
	panel_graph(g, 4 + F8_L_USE, F8_GRAPH_COL, f8_cpu_hist, f8_ncpu, 1000,
	    fg, dim);
	if (f8_temp_now != F2_NONE)
		panel_graph(g, 4 + F8_L_TEMP, F8_GRAPH_COL, f8_temp_hist,
		    f8_ntemp, F8_TEMP_MAX, fg, dim);
	cells = g->cols - 4 - F8_GRAPH_COL;
	if (cells > PANEL_HIST)
		cells = PANEL_HIST;
	w = cells * g->cw * g->k;
	x0 = g->px + F8_GRAPH_COL * g->cw * g->k;
	/*
	 * The threads' line: a bar a thread, three quarters of a row high at
	 * all its time busy, a tick when idle, over a dim axis, as a graph's.
	 */
	r = 4 + F8_L_THREADS;
	if (cells >= 4 && f8_ncore > 0 && r <= g->rows - 3) {
		hh = g->lh * g->k * 3 / 4;
		y = g->py + r * g->lh * g->k + (g->lh * g->k + hh) / 2;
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
	/* The memory's line: the used part of a bar. */
	r = 4 + F8_L_MEM;
	if (cells < 4 || f8_mem < 1 || f8_avail == F2_NONE || r > g->rows - 3)
		return;
	hh = g->lh * g->k / 2;
	y = g->py + r * g->lh * g->k + (g->lh * g->k - hh) / 2;
	used = (int)((long long)w * (f8_mem - f8_avail) / f8_mem);
	panel_rect(x0, y + hh, w, 1, dim);
	if (used > 0)
		panel_rect(x0, y, used, hh, fg);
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
	char			 prompt[PANEL_RAW];
	float			 green[4], black[4], dim[4];
	const float		 shade[4] = { 0, 0, 0, 0.6f };
	int			 i, c, r, w, t, fit, x0, x1, y0, y1, nl, skip;
	int			 hold, idx, sel, ask;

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
	else if (panel_open == PANEL_DISPOSABLE)
		(void)snprintf(left, sizeof(left), " scrotwmos   MOD+Shift+P "
		    "disposables");
	else if (panel_open == PANEL_CTL)
		(void)snprintf(left, sizeof(left), " scrotwmos   MOD+Shift+U "
		    "scrotwmctl");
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
	 * apart; its line 0, its keys, on the hint line at the foot.  Typed
	 * input's prompt (panel_prompt_now) is on the last row, a blank row
	 * over it, the lines stop above.  F1 and F9 page by the body's
	 * height, F3 asks for more than it holds and draws the newest that
	 * fit; what each scrolls to, or F3's count, is on the body's bottom
	 * border.
	 */
	panel_body = g.rows - PANEL_EDGE;	/* g.rows >= 8 here */
	panel_width = g.cols - 6;
	/* The rows typed input's prompt takes: it, a blank row over it. */
	ask = 0;
	if (panel_body > 2 && panel_prompt_now(prompt, sizeof(prompt)))
		ask = 2;
	panel_body -= ask;
	nl = panel_help != NULL ? 1 + help_lines() :
	    panel_open == 1 || panel_open == 9 ||
	    panel_open == PANEL_UNICONIFY ||
	    panel_open == PANEL_DISPOSABLE ||
	    panel_open == PANEL_CTL ? 1 + panel_body :
	    panel_open == 3 ? F3_LINES :
	    panel_open == 4 ? f4_lines() :
	    panel_open == 2 ? (f2_open[0] != '\0' ? F2_DLINES :
	    f2e_open[0] != '\0' ? F2E_LINES : f2_lines()) :
	    panel_open == 6 ? (f6_open[0] != '\0' ? F6_DLINES : f6_lines()) :
	    panel_open == 7 ? (f7d.port[0] != '\0' ? 1 + f7d.n : f7_lines()) :
	    panel_open == 8 ? f8_view_lines(&f8v, f8_over()) :
	    panel_open == 11 ? F11_LINES :
	    panel_open == 12 ? F12_LINES : panel_open == 5 ? F5_LINES :
	    PANEL_LINES;
	/* F2's list scrolls under its header, line 1, held; F6's all of it. */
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
	if (panel_open == 6 && f6_open[0] == '\0' && panel_help == NULL) {
		struct f6_at	a;

		f6_at_now(&a);
		f6_nav_view(&f6v, f6_n, &a, panel_body);
		skip = f6v.top;
	}
	if (panel_open == 7 && panel_help == NULL) {
		f7_scroll();
		f7d_top = panel_step(f7d_top, 0, f7d.n - f7_shown());
		skip = f7d.port[0] != '\0' ? f7d_top : f7_top;
	}
	/* F8's list under its head; a sensor's readings under its name. */
	if (panel_open == 8 && panel_help == NULL) {
		f8_view_clamp(&f8v, f8_over());
		hold = f8_view_hold(&f8v, f8_over());
		skip = f8_view_skip(&f8v);
	}
	sel = panel_sel_line();
	sel_row = -1;
	for (i = 0; i < nl - skip; i++) {
		idx = i <= hold ? i : i + skip;
		panel_words(raw, sizeof(raw), panel_open, idx);
		if (raw[0] == '\0')
			continue;
		r = i == 0 ? g.rows - 1 : 4 + i;
		if (r > g.rows - 3 - ask && i != 0)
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
	if (ask)
		(void)panel_put(&g, g.rows - 3, 3, g.cols - 6, prompt,
		    PANEL_GREEN, PANEL_BLACK);
	if (panel_open == 3 && f3_ok) {
		f3_status(raw, sizeof(raw));
		panel_foot(&g, raw);
	} else if (panel_open == 4 && f4_open)
		panel_more(&g, f4d_top > 0, f4d_top + panel_body < f4d.n);
	else if (panel_open == 4)
		panel_more(&g, f4_top > 0, f4_top + f4_shown() < f4_count());
	else if (panel_open == 2 && f2e_open[0] != '\0')
		panel_more(&g, f2e_top > 0, f2e_top + f2e_shown() <
		    f2e_count());
	else if (panel_open == 2 && f2_open[0] != '\0')
		panel_more(&g, f2p_top() > 0, f2p_top() + f2p_shown() < f2p_n);
	else if (panel_open == 2)
		panel_more(&g, f2_top > 0, 1 + f2_top + f2_shown() <
		    f2_lines() - 1);
	else if (panel_open == 6 && f6_open[0] == '\0')
		panel_more(&g, f6v.top > 0, f6v.top + panel_body <
		    f6_lines() - 1);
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
	} else if (panel_open == 7)
		panel_more(&g, skip > 0, skip + f7_shown() < nl - 1);
	else if (panel_open == 8) {
		int	top = f8_view_skip(&f8v);

		panel_more(&g, top > 0, top + f8_view_shown(&f8v, f8_over()) <
		    f8_view_scrolled(&f8v, f8_over()));
	} else if (panel_open == 1 && f1v.page) {
		if (f1_foot(raw, sizeof(raw), f1_now()) == 0)
			panel_foot(&g, raw);
	} else if (panel_open == 1) {
		bool	above, below;

		f1_index_more(f1_now(), &above, &below);
		panel_more(&g, above, below);
	} else if (panel_open == PANEL_UNICONIFY) {
		struct un_rows	u;
		int		top;

		(void)un_list(&u);
		top = un_top(&u);
		panel_more(&g, top > 0, top + panel_body < u.n);
	} else if (panel_open == PANEL_DISPOSABLE) {
		struct swm_session	*cs;
		int			 top;

		top = dp_top();
		panel_more(&g, top > 0, top + panel_body < dp_list(&cs));
	} else if (panel_open == PANEL_CTL) {
		struct ctl_row	rows[CTL_ROWS];
		int		top;

		top = ctl_top();
		panel_more(&g, top > 0, top + panel_body < ctl_list(rows));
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
#ifdef SWM_DOM0
	if (panel_pop == &f10_pop.p)
		f10_ask(f10_pop.reboot);
#endif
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

static void	f6_pop_answer(enum panel_answer, const char *, size_t,
	    enum key_trust, void *);

/*
 * F6's question up or gone: the F screens' popup its words now, the
 * password's stars too, or none.
 */
static void
f6_pop_sync(void)
{
	panel_pop_show(&f6_pop, f6_popup(&f6q, &f6_pop), f6_pop_answer);
}

/* DISK_ADD's answer for disk arg, its own copy: the add started, or why not. */
static void
f6_add_done(int rc, const char *err, void *arg)
{
	char	*name = arg;

	f6_add_answer(&f6a, rc, err);
	if (rc != 0)
		warnx("panel 6: disk %s not added: %s", name != NULL ? name :
		    "?", err);
	else
		warnx("panel 6: disk %s being added", name != NULL ? name :
		    "?");
	free(name);
	f6_images();
	if (panel_open == 6)
		panel_draw();
}

/* A give or an eject asked: its disk and session, for its answer. */
struct f6_req {
	char		disk[HELPER_DEV_NAME];
	char		who[SESSION_NAME_MAX];
	uint32_t	op;
};

/* DISK_GIVE's answer: the list's first line says it. */
static void
f6_give_done(int rc, const char *err, void *arg)
{
	struct f6_req	*r = arg;
	char		 w[sizeof(f6a.said)];

	if (r == NULL)
		return;
	if (rc == 0 && r->op == HELPER_GIVE)
		(void)snprintf(w, sizeof(w), "%s given to %s.", r->disk,
		    r->who);
	else if (rc == 0)
		(void)snprintf(w, sizeof(w), "%s is safe to remove.", r->disk);
	else
		(void)snprintf(w, sizeof(w), "%s not %s: %s.", r->disk,
		    r->op == HELPER_GIVE ? "given" : "ejected",
		    err != NULL ? err : "");
	f6_said(&f6a, w);
	warnx("panel 6: %s", w);
	free(r);
	f6_images();
	if (panel_open == 6)
		panel_draw();
}

/* Disk of diskseq seq given to session who, or ejected from it (op). */
static void
f6_give(const char *disk, uint64_t seq, const char *who, uint32_t op)
{
	struct f6_req	*r;

	if ((r = calloc(1, sizeof(*r))) == NULL)
		return;
	(void)strlcpy(r->disk, disk, sizeof(r->disk));
	(void)strlcpy(r->who, who, sizeof(r->who));
	r->op = op;
	warnx("panel 6: disk %s: %s %s", disk, op == HELPER_GIVE ?
	    "giving to" : "ejecting from", who);
	privsep_async_disk_give(disk, seq, who, op, f6_give_done, r);
}

/*
 * F6's popup answered (panel_popup_key): a cancel at once; the rest
 * only from a keyboard the add needs, on an F6 a real keyboard opened
 * and drew.  The password sent is wiped at once, as F11's.
 */
static void
f6_pop_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	uint32_t	kind;

	(void)arg;
	if (a != PANEL_CANCEL &&
	    !panel_may_act(trust, KEY_KEPT, panel_real, panel_drawn)) {
		warnx("panel 6: this keyboard cannot add a disk");
		return;
	}
	kind = f6q.ask == F6_ASK_HOT ? HELPER_ADD_HOT : HELPER_ADD_SPACE;
	switch (f6_pop_answered(&f6q, a, utf8, len)) {
	case F6_ADD:
		warnx("panel 6: %s disk %s", kind == HELPER_ADD_HOT ?
		    "preparing" : "adding", f6q.disk);
		f6_add_sent(&f6a, f6q.disk, kind);
		privsep_async_disk_add(f6q.disk, f6q.seq, kind, f6q.pw.pass,
		    f6_add_done, strdup(f6q.disk));
		f6_ask_end(&f6q);	/* the request has the password */
		break;
	case F6_GIVE:
		f6_give(f6q.disk, f6q.seq, f6q.give, HELPER_GIVE);
		f6_ask_end(&f6q);
		break;
	default:
		break;
	}
	f6_pop_sync();
	panel_draw();
}

/*
 * a on F6's list: the selected disk's add asked, or why not, from a
 * keyboard the add needs; a keyboard plugged in after boot is told.
 */
static void
f6_add_key(enum key_trust key)
{
	const struct f6_row	*r = &f6[f6v.sel];
	const char		*name = r->name;

	if (panel_may_act(key, KEY_KEPT, panel_real, panel_drawn))
		f6_ask_add(&f6q, &r->dev, &f6a, name, r->mib, r->model,
		    r->removable);
	else if (key != KEY_PROGRAM && panel_real && panel_drawn)
		f6_not(&f6q, name, "this keyboard cannot add a disk: it was "
		    "not there at boot or accepted on the USB screen");
	else {
		warnx("panel 6: a client's keyboard cannot add a disk");
		return;
	}
	warnx("panel 6: %s %s", f6q.ask != F6_ASK_NOT ? "asking to add" :
	    "cannot add", name);
	f6_pop_sync();
}

/*
 * g on F6's list: the selected disk's session asked (f6_ask_give); e:
 * it ejected from the session that has it.  From a keyboard the add
 * needs, as a's.
 */
static void
f6_give_key(bool give, enum key_trust key)
{
	const struct f6_row	*r = &f6[f6v.sel];

	if (!panel_may_act(key, KEY_KEPT, panel_real, panel_drawn)) {
		warnx("panel 6: this keyboard cannot give or eject a disk");
		return;
	}
	if (!give) {
		if (r->dev.hot == HELPER_HOT_GIVEN)
			f6_give(r->name, r->dev.seq, r->dev.who, HELPER_EJECT);
		return;
	}
	f6_ask_give(&f6q, &r->dev, &f6ds, r->name);
	f6_pop_sync();
}

/*
 * A key on F6: Up and Down select a disk, the list scrolled to show it
 * when drawn (f6_nav_view), and Enter opens it while it is shown and
 * still a disk; a asks to add it (f6_add_key), g to give it and e to
 * eject it (f6_give_key); PgUp and PgDn scroll the
 * list a body at a time; no disk, Up and Down scroll (wl_f6.c).  A real
 * keyboard's only on an F6 a real keyboard opened, as F2's.  Opened, no
 * key but Esc (panel_key).
 */
static void
f6_key(xkb_keysym_t sym, enum key_trust key)
{
	struct f6_at	a;
	bool		real = key != KEY_PROGRAM;

	if (panel_real && !real) {
		warnx("panel 6: a client's keyboard cannot move the "
		    "selection");
		return;
	}
	if (f6_open[0] != '\0')
		return;
	f6_at_now(&a);
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (f6_n == 0 || !f6_nav_shown(&f6v, f6_n, &a, panel_body))
			return;
		if (!f6_disk(f6[f6v.sel].name)) {
			warnx("panel 6: disk %s is gone", f6[f6v.sel].name);
			return;
		}
		(void)strlcpy(f6_open, f6[f6v.sel].name, sizeof(f6_open));
		warnx("panel 6: opening disk %s", f6_open);
		f6_parts(f6_open);
		break;
	case XKB_KEY_a:
		if (f6_n == 0 || !f6_nav_shown(&f6v, f6_n, &a, panel_body))
			return;
		f6_add_key(key);
		break;
	case XKB_KEY_g:
	case XKB_KEY_e:
		if (f6_n == 0 || !f6_nav_shown(&f6v, f6_n, &a, panel_body))
			return;
		f6_give_key(sym == XKB_KEY_g, key);
		break;
	case XKB_KEY_Up:
	case XKB_KEY_Down:
		f6_nav_move(&f6v, sym == XKB_KEY_Up ? -1 : 1, f6_n, &a,
		    panel_body);
		break;
	case XKB_KEY_Prior:
	case XKB_KEY_Next:
		f6_nav_page(&f6v, sym == XKB_KEY_Prior ? -1 : 1, &a,
		    panel_body);
		break;
	default:
		return;
	}
	panel_draw();
}

/* The inputs the compositor was handed, as wl_f7.c takes them: their count. */
static int
f7_takes(struct f7_take take[INPUT_RECS])
{
	const struct input_rec	*rec;
	int			 i, n;

	rec = input_recs(&n);
	for (i = 0; i < n && i < INPUT_RECS; i++) {
		take[i].sysname = rec[i].sysname;
		take[i].refused = rec[i].refused;
		take[i].gone = rec[i].gone;
	}
	return (i);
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
	struct f7_take		 take[INPUT_RECS];
	int			 i, n;
	bool			 removed = false;

	for (n = 0; n < f7_ngone; n++)
		if (f7_is(&f7_gone[n], &f7d_u))
			removed = true;
	if (f7d_u.vm) {
		f7_detail_fill_vm(&f7d, devvm_same(devvm_devices(),
		    &f7d_u.rec), removed, kept);
		return;
	}
	i = f7_takes(take);
	f7_detail_fill(&f7d, "/sys", take, i, removed, kept);
}

static struct f7_key	f7_kept;		/* KEPT asked of */
static int		f7_kept_last = F7_KEPT_UNREAD;	/* its last answer */

/* DEVICE KEPT's answer: the detail filled, if its device is still open. */
static void
f7_kept_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	if (!f7_is(&f7_kept, &f7d_u))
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
	if (!f7_is(&f7_kept, &f7d_u))
		f7_kept_last = F7_KEPT_UNREAD;
	f7_detail_fill_now(f7_kept_last);
	if ((!f7d_u.vm && !f7_detail_safe("/sys", f7d.port)) ||
	    privsep_async_pending(f7_kept_done))
		return;
	f7_key_of(&f7_kept, &f7d_u);
	(void)privsep_async_device(f7d_u.vm ? "" : f7d.port, f7d_u.vm ?
	    &f7d_u.rec : NULL, HELPER_DEVICE_KEPT, 0, f7_kept_done, NULL);
}

/*
 * F7's DEVICE acts' answers, never waited on: the act and its port and
 * id, as asked (f7_act_ctx).  A refusal said on F7's error line too.
 */
static struct {
	uint32_t	mode;
	uint32_t	id;
	struct f7_usb	u;		/* the row asked of; port "": none */
} f7_act_ctx;

static void
f7_act_done(int rc, const char *err, void *arg)
{
	uint32_t	id = f7_act_ctx.id;
	bool		told;

	(void)err;
	(void)arg;
	switch (f7_act_ctx.mode) {
	case HELPER_DEVICE_SCAN:
		if (rc != 0) {
			warnx("panel 7: the monitor refused the scan");
			(void)strlcpy(f7_err, "scan refused by monitor",
			    sizeof(f7_err));
			break;
		}
		warnx("panel 7: scanning for %d s", F7_SCAN_MS / 1000);
		f7_scan_until = session_now_ms() + F7_SCAN_MS;
		f7_ngone = 0;		/* a rescan brings them back */
		f7_sel = 0;
		f7_mark.port[0] = '\0';
		break;
	case HELPER_DEVICE_ACCEPT:
		/*
		 * dev.vm's: the monitor's yes is its stamp, kept; dev.vm
		 * binds it on the AUTH, not sent if the device changed or
		 * its bus is gone.
		 */
		told = rc != 0 || !f7_act_ctx.u.vm ||
		    devvm_set(&f7_act_ctx.u.rec, 1) == 0;
		warnx("panel 7: usb %s%s %04x:%04x: %s", f7_act_ctx.u.vm ?
		    "dev.vm " : "", f7_act_ctx.u.port, id >> 16, id & 0xffff,
		    rc != 0 ? "the monitor refused it" : told ? "accepted" :
		    "stamped, but dev.vm not told: changed, or its bus gone");
		if (!told)
			(void)snprintf(f7_err, sizeof(f7_err), "accept of %.16s:"
			    " changed in dev.vm, or dev.vm gone",
			    f7_act_ctx.u.port);
		if (rc != 0)
			(void)snprintf(f7_err, sizeof(f7_err), "accept of %.16s"
			    " refused: device changed or scan over",
			    f7_act_ctx.u.port);
		break;
	case HELPER_DEVICE_REMOVE:
		if (rc != 0) {
			warnx("panel 7: usb %s %04x:%04x: the monitor refused "
			    "it", f7_act_ctx.u.port, id >> 16, id & 0xffff);
			(void)snprintf(f7_err, sizeof(f7_err), "remove of %.16s"
			    " refused by monitor", f7_act_ctx.u.port);
			break;
		}
		if (f7_act_ctx.u.vm && devvm_set(&f7_act_ctx.u.rec, 0) != 0)
			warnx("panel 7: usb dev.vm %s: gone, or its bus",
			    f7_act_ctx.u.port);
		warnx("panel 7: usb %s%s %04x:%04x: removed", f7_act_ctx.u.vm ?
		    "dev.vm " : "", f7_act_ctx.u.port, id >> 16, id & 0xffff);
		if (f7_ngone < F7_USBS)
			f7_key_of(&f7_gone[f7_ngone++], &f7_act_ctx.u);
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

/* A DEVICE act asked of u (NULL: none), never waited on; one out, refused. */
static void
f7_act(uint32_t mode, const struct f7_usb *u, uint32_t id)
{
	if (privsep_async_pending(f7_act_done)) {
		warnx("panel 7: busy: the last act not answered yet");
		(void)strlcpy(f7_err, "busy: last act not answered",
		    sizeof(f7_err));
		return;
	}
	f7_act_ctx.mode = mode;
	f7_act_ctx.id = id;
	memset(&f7_act_ctx.u, 0, sizeof(f7_act_ctx.u));
	if (u != NULL)
		f7_act_ctx.u = *u;
	privsep_async_device(f7_act_ctx.u.vm ? "" : f7_act_ctx.u.port,
	    f7_act_ctx.u.vm ? &f7_act_ctx.u.rec : NULL, mode, id, f7_act_done,
	    NULL);
}

/* A scan ended by s or F7 closing: the monitor's window with it. */
static void
f7_scan_end(void)
{
	if (session_now_ms() < f7_scan_until)
		privsep_async_device("", NULL, HELPER_DEVICE_END, 0, f7_end_done,
		    NULL);
	f7_scan_until = 0;
}

/*
 * F7's popup answered: y removes or accepts the device asked of, at the
 * id drawn when asked -- the monitor refuses another there -- only a real
 * keyboard's on a drawn F7 a real keyboard opened; any other key keeps it.
 */
static void
f7_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	(void)utf8;
	(void)len;
	(void)arg;
	panel_pop = NULL;
	if (a == PANEL_YES && panel_may_act(trust, KEY_REAL, panel_real,
	    panel_drawn)) {
		warnx("panel 7: usb %s: %s", f7_pop.port, f7_pop.accept ?
		    "accepting" : "removing");
		f7_act(f7_pop.accept ? HELPER_DEVICE_ACCEPT :
		    HELPER_DEVICE_REMOVE, &f7_pop_u, f7_pop.id);
	} else
		warnx("panel 7: usb %s kept as it was", f7_pop.port);
	panel_draw();
}

/* The selected USB device's popup, a's or d's, up. */
static void
f7_ask(bool accept, uint32_t id)
{
	struct f7_take	take[INPUT_RECS];
	int		n = f7_takes(take);

	f7_pop_u = f7u[f7_sel];
	if (f7_pop_u.vm)
		f7_ask_fill_vm(&f7_pop, &f7_pop_u.rec, id, accept);
	else if (f7_ask_fill(&f7_pop, "/sys", f7u[f7_sel].port, id, take, n,
	    accept) != 0) {
		(void)snprintf(f7_err, sizeof(f7_err), "%s gone",
		    f7u[f7_sel].port);
		return;
	}
	warnx("panel 7: asking to %s usb %s", accept ? "accept" : "remove",
	    f7_pop.port);
	f7_pop.p.answer = f7_answer;
	panel_pop = &f7_pop.p;
}

/* Whether F7's words are on the glass: an act on what nobody read, none. */
static bool
f7_drawn(void)
{
	if (!panel_drawn)
		warnx("panel 7: not drawn: the key does nothing");
	return (panel_drawn);
}

/*
 * A key on F7, a real keyboard's only on an F7 a real keyboard opened:
 * Up and Down select a USB device, PgUp and PgDn a page of them -- on a
 * device opened, they scroll its lines.  Enter opens the one selected.  r
 * scans -- the monitor opens its window, refused with allow_hotplug=1 or
 * off the appliance -- and while it lasts a asks to accept a blocked
 * device selected, s stops it.  d asks to remove the one selected if it
 * has its driver, shown removed until a scan.  Each key clears the last
 * error.
 */
static void
f7_key(xkb_keysym_t sym, bool real)
{
	uint32_t	id = 0;
	int		d;
	bool		scan = session_now_ms() < f7_scan_until;

	if (!real || !panel_real) {
		warnx("panel 7: a client's keyboard cannot scan, accept or "
		    "remove");
		if (real) {
			(void)strlcpy(f7_err, "keys refused: F7 opened by a "
			    "program", sizeof(f7_err));
			panel_draw();
		}
		return;
	}
	d = sym == XKB_KEY_Up ? -1 : sym == XKB_KEY_Down ? 1 :
	    sym == XKB_KEY_Prior ? -f7_shown() : sym == XKB_KEY_Next ?
	    f7_shown() : 0;
	if (f7d.port[0] != '\0') {
		if (d == 0)
			return;
		f7d_top = panel_step(f7d_top, d, f7d.n - f7_shown());
		panel_draw();
		return;
	}
	f7_err[0] = '\0';
	if (f7_sel < f7u_n)
		id = (f7u[f7_sel].vid & 0xffff) << 16 |
		    (f7u[f7_sel].pid & 0xffff);
	switch (sym) {
	case XKB_KEY_r:
		if (allow_hotplug || scan || !f7_drawn())
			return;
		f7_act(HELPER_DEVICE_SCAN, NULL, 0);
		break;
	case XKB_KEY_s:
		if (!scan || !f7_drawn())
			return;
		warnx("panel 7: the scan stopped");
		f7_scan_end();
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (f7_sel >= f7u_n ||
		    f7_detail_open(&f7d, f7u[f7_sel].port) != 0)
			return;
		f7d_u = f7u[f7_sel];
		warnx("panel 7: opening usb %s", f7d.port);
		f7d_top = 0;
		f7_detail_sample();
		panel_draw();
		return;
	case XKB_KEY_a:
		if (!scan || f7_sel >= f7u_wait)
			return;
		f7_ask(true, id);
		break;
	case XKB_KEY_d:
		if (f7_sel < f7u_wait || f7_sel >= f7u_n)
			return;
		f7_ask(false, id);
		break;
	default:
		if (d == 0)
			return;
		if (f7u_n == 0) {	/* no rows: the lines themselves */
			f7_top = panel_step(f7_top, d, f7_lines() - 1 -
			    f7_shown());
			break;
		}
		f7_sel = panel_step(f7_sel, d, f7u_n - 1);
		f7_key_of(&f7_mark, &f7u[f7_sel]);
		f7_sample();
		break;
	}
	panel_draw();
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
	f8v.opened = false;	/* a sensor too */
	f6_open[0] = '\0';	/* a disk too */
	f6_ask_end(&f6q);	/* and F6's question, its password */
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
		if (n == 8 && real && !panel_real) {
			f8_view_reset(&f8v);
		}
		if (n == 3 && real && !panel_real) {
			f3_boot = 0;
			f3_clear();
		}
		if (n == 6 && real && !panel_real) {
			memset(&f6v, 0, sizeof(f6v));
			f6_open[0] = '\0';
			f6_ask_end(&f6q);
			f6_pop_sync();
		}
		/* And F11's: a client's question never meets a real y. */
		if (n == 11 && real && !panel_real) {
			f11.ask = 0;
			ans_pass_clear(&f11.pw);
			f11_pop_sync();	/* its popup gone with it */
		}
		/* And F12's: a client's row never meets a real + or -. */
		if (n == 12 && real && !panel_real)
			f12_sel = 0;
		/* And the list's: a client's selection, the same. */
		if (n == PANEL_UNICONIFY && real && !panel_real)
			un_first();
		if (n == PANEL_DISPOSABLE && real && !panel_real)
			dp_first();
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
	if ((n < 1 || n > 12) && n != PANEL_UNICONIFY &&
	    n != PANEL_DISPOSABLE && n != PANEL_CTL) {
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
		memset(&f6v, 0, sizeof(f6v));
		f6_open[0] = '\0';
		f6_ask_end(&f6q);
		f6_add_open(&f6a);
		f6_sample();
		f6_mounts();
		f6_images();
		break;
	case 7:
		f7_sel = f7_top = f7d_top = 0;
		f7_scan_until = 0;
		f7d.port[0] = '\0';
		f7_err[0] = '\0';
		f7_sample();
		break;
	case 8:
		f8_view_reset(&f8v);
		f8_sensors();
		f8_sample();
		break;
	case 9:
		memset(&f9v, 0, sizeof(f9v));
		f9v.opened = true;
		memset(&f9d, 0, sizeof(f9d));
		ans_f9_cancel(&f9_ans);
		f9_answer[0] = f9_answer_at[0] = '\0';
		f9_ev.addr[0] = '\0';
		f9_pop_sync();	/* no question up */
		f9_sample();
		panel_fw_ask();
		break;
	case 1:
		memset(&f1v, 0, sizeof(f1v));
		f1_build();
		panel_fw_ask();
		break;
	case PANEL_UNICONIFY:
		un_first();
		break;
	case PANEL_DISPOSABLE:
		dp_first();
		break;
	case PANEL_CTL:
		ctl_sel = 0;
		break;
	case 4:
		f4_sel = f4_top = 0;
		f4_picked = f4_open = false;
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
 * keyboard opened only a real Esc.  On F10 a key acts (lock, sleep, and
 * reboot or power off after the box's y) only when a real keyboard both
 * opened the panel and pressed it, and its words were drawn: a program
 * cannot open F10 and wait for the user's next key, nor act through a
 * panel nobody could read.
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
		if (panel_open == 1 && f1v.page) {
			warnx("panel 1: back to the sections");
			f1v.page = false;
			f1v.top = 0;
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
		if (panel_open == 4 && f4_open) {
			warnx("panel 4: back to the alerts");
			f4_open = false;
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
		if (panel_open == 9 && f9d.addr[0] != '\0') {
			warnx("panel 9: back to the devices");
			ans_f9_cancel(&f9_ans);	/* Esc: no y waits */
			f9d.addr[0] = '\0';
			f9d.ask = false;
			ans_pass_clear(&f9d.pw);
			panel_draw();
			return;
		}
		if (panel_open == 3 && f3_typing) {
			warnx("panel 3: the filter cleared");
			f3_clear();
			panel_draw();
			return;
		}
		if (panel_open == 8 && f8_back()) {
			panel_draw();
			return;
		}
		if (panel_open == 7 && f7d.port[0] != '\0') {
			warnx("panel 7: back to usb");
			f7d.port[0] = '\0';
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
	if (panel_open == 8) {
		f8_key(sym, key);
		return;
	}
	if (panel_open == 6) {
		f6_key(sym, key);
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
		f10_key(sym, key);
	if (panel_open == PANEL_UNICONIFY)
		un_key(sym, real);
	if (panel_open == PANEL_DISPOSABLE)
		dp_key(sym, real);
	if (panel_open == PANEL_CTL)
		ctl_key(sym, key);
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
	/* The screens' password buffers pinned before they hold a byte. */
	ans_pin(f6q.pw.pass, sizeof(f6q.pw.pass), "panel 6");
	ans_pin(f9d.pw.pass, sizeof(f9d.pw.pass), "panel 9");
	ans_pin(f9_ans.pass, sizeof(f9_ans.pass), "panel 9");
	ans_pin(f11.pw.pass, sizeof(f11.pw.pass), "panel 11");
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
