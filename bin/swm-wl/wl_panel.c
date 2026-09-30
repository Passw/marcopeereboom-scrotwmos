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
 * lock only F9 and F10 open, above the lock, and the lock keeps its seat.
 * Built: F1 help, F2 top, F3 log, F4 alerts, F5 network, F6 disks, F7
 * devices, F8 machine, F9 about, F10 power; F11 and F12 reserved.
 * Its words are ours but the world's, the sessions', the disks' and the
 * links' names, the cpu's model and the log's lines, which are escaped.
 */

#include "wl.h"
#include "bin/swm-wl/guru_set.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/privsep.h"
#include "lib/libsession/session.h"
#include "lib/libswm/safe_text.h"

#include <sys/socket.h>
#include <sys/utsname.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <dirent.h>
#include <err.h>
#include <inttypes.h>
#include <limits.h>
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
static const char	*panel_name[11] = {
	"", "help", "top", "log", "alerts", "network", "disks", "devices",
	"machine", "about", "power"
};

static struct wlr_scene_tree	*panel_tree;	/* above the lock */
static struct wlr_scene_tree	*sheet;		/* one open panel, drawn */
static struct wlr_output	*panel_output;
static struct wl_listener	 panel_output_destroy;
static int			 panel_open = PANEL_NONE;
static bool			 panel_real;	/* a real keyboard opened it */
static bool			 panel_drawn;	/* its words are on the glass */

static void	panel_close(void);

/*
 * F2 top: a row per session the config names, its numbers from the
 * session's cgroup, never a name from inside it.  Sampled on open and
 * once a second while open, never otherwise.
 */
#define F2_ROWS		5
#define F2_NONE		(-1)	/* a counter that could not be read */
#define F2_TICK_MS	1000

struct f2_row {
	char		name[SWM_SESSION_NAME_MAX];
	bool		up;	/* its bus session runs */
	long long	mem;	/* MiB */
	long long	pids;
	long long	usec;	/* cpu.stat usage_usec */
	int		cpu;	/* tenths of a percent since the last sample */
};

static struct f2_row		 f2[F2_ROWS];
static int			 f2_n, f2_more, f2_sel;
/* The session Delete asked to end, by name: rows move on each sample. */
static char			 f2_ask[SWM_SESSION_NAME_MAX];
static uint64_t			 f2_ms;		/* when f2 was sampled */
static struct wl_event_source	*f2_timer;

static void
argb_to_float(uint32_t argb, float c[4])
{
	c[0] = (float)((argb >> 16) & 0xff) / 255.0f;
	c[1] = (float)((argb >> 8) & 0xff) / 255.0f;
	c[2] = (float)(argb & 0xff) / 255.0f;
	c[3] = 1.0f;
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

static uint64_t
f2_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/*
 * Sample every session the config names (not the host, not a name only
 * a workspace gave): up or not, memory, tasks, and the share of one cpu
 * since the last sample of the same row.
 */
static void
f2_sample(void)
{
	struct swm_session	*ss;
	struct f2_row		 old[F2_ROWS];
	uint64_t		 now = f2_now_ms(), dt;
	long long		 mem;
	int			 i, j, oldn = f2_n;

	memcpy(old, f2, sizeof(old));
	dt = now - f2_ms;
	f2_ms = now;
	f2_n = f2_more = 0;
	if (ctx == NULL || ctx->num_screens < 1)
		return;
	TAILQ_FOREACH(ss, &ctx->screens[0].sessions, entry) {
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
		mem = f2_counter(ss->name, "memory.current", NULL);
		f2[i].mem = mem == F2_NONE ? F2_NONE : mem / (1024 * 1024);
		f2[i].pids = f2_counter(ss->name, "pids.current", NULL);
		f2[i].usec = f2_counter(ss->name, "cpu.stat", "usage_usec");
		f2[i].cpu = F2_NONE;
		for (j = 0; j < oldn; j++)
			if (strcmp(old[j].name, f2[i].name) == 0 &&
			    old[j].usec != F2_NONE && f2[i].usec != F2_NONE &&
			    f2[i].usec >= old[j].usec && dt > 0)
				f2[i].cpu = (int)((f2[i].usec - old[j].usec) /
				    (long long)dt);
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

/* Line idx of F2 into raw. */
static void
f2_line(char *raw, size_t len, int idx)
{
	const struct f2_row	*r;
	char			 cpu[16], mem[24], pids[24];

	if (idx == 0 && f2_ask[0] != '\0') {
		(void)snprintf(raw, len, "End session %s?  y ends it, "
		    "any other key keeps it", f2_ask);
		return;
	}
	if (idx == 0) {
		(void)snprintf(raw, len, "Up/Down selects    Delete ends "
		    "the session (y confirms)    Esc closes");
		return;
	}
	if (idx == 1) {
		(void)snprintf(raw, len, "  %-16s %-5s %7s %9s %6s", "session",
		    "state", "cpu %", "mem MiB", "tasks");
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
	if (r->cpu == F2_NONE)
		(void)snprintf(cpu, sizeof(cpu), "-");
	else
		(void)snprintf(cpu, sizeof(cpu), "%d.%d", r->cpu / 10,
		    r->cpu % 10);
	(void)snprintf(raw, len, "%c %-16s %-5s %7s %9s %6s",
	    idx - 2 == f2_sel ? '>' : ' ', r->name, r->up ? "up" : "down",
	    cpu, f2_num(mem, sizeof(mem), r->mem),
	    f2_num(pids, sizeof(pids), r->pids));
}

/*
 * F6 disks: the whole disks the kernel has, each its size and whether
 * it is removable; no label, no model, and nothing of swmdata: its
 * filesystem is every world's, so even how full it is would say what
 * the other worlds hold.  Sampled on open.
 */
#define F6_ROWS		5

struct f6_row {
	char		name[NAME_MAX + 1];
	long long	mib;
	bool		removable;
};

static struct f6_row		 f6[F6_ROWS];
static int			 f6_n, f6_more;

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

static void
f6_sample(void)
{
	struct dirent	*de;
	DIR		*d;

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
		(void)snprintf(f6[f6_n].name, sizeof(f6[f6_n].name), "%s",
		    de->d_name);
		f6[f6_n].mib = f6_sys(de->d_name, "size") / 2048;
		f6[f6_n].removable = f6_sys(de->d_name, "removable") == 1;
		f6_n++;
	}
	(void)closedir(d);
}

/* MiB as GiB with one decimal, or "-". */
static const char *
f6_gib(char *buf, size_t len, long long mib)
{
	if (mib == F2_NONE)
		return ("-");
	(void)snprintf(buf, len, "%lld.%lld GiB", mib / 1024,
	    (mib % 1024) * 10 / 1024);
	return (buf);
}

/* Line idx of F6 into raw: rows 2 to F6_ROWS + 1, then "and N more". */
static void
f6_line(char *raw, size_t len, int idx)
{
	char	a[32];

	if (idx == 0)
		(void)snprintf(raw, len, "sampled on open    Esc closes");
	else if (idx == 1)
		(void)snprintf(raw, len, "  %-12s %12s", "device", "size");
	else if (idx - 2 < f6_n)
		(void)snprintf(raw, len, "  %-12s %12s%s", f6[idx - 2].name,
		    f6_gib(a, sizeof(a), f6[idx - 2].mib),
		    f6[idx - 2].removable ? "  removable" : "");
	else if (idx == F6_ROWS + 2 && f6_more > 0)
		(void)snprintf(raw, len, "  and %d more", f6_more);
}

/*
 * F7 devices: the kernel's input devices by kind and count, no name,
 * sorted by what they can send (capabilities/ev): a relative axis is a
 * pointer, an absolute one a touchpad, tablet or touch screen, a key
 * that repeats a keyboard; and whether one plugged in now is taken.
 * Sampled on open.
 */
#define EV_BIT(ev, b)	(((ev) >> (b)) & 1UL)

static int	f7_kbd, f7_ptr, f7_abs, f7_other;

static void
f7_sample(void)
{
	char		 path[PATH_MAX];
	struct dirent	*de;
	unsigned long	 ev;
	FILE		*f;
	DIR		*d;
	int		 ok;

	f7_kbd = f7_ptr = f7_abs = f7_other = 0;
	if ((d = opendir("/sys/class/input")) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "input", 5) != 0 ||
		    snprintf(path, sizeof(path),
		    "/sys/class/input/%s/capabilities/ev", de->d_name) >=
		    (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
			continue;
		ok = fscanf(f, "%lx", &ev) == 1;
		(void)fclose(f);
		if (!ok)
			continue;
		if (EV_BIT(ev, 2))		/* EV_REL */
			f7_ptr++;
		else if (EV_BIT(ev, 3))		/* EV_ABS */
			f7_abs++;
		else if (EV_BIT(ev, 20))	/* EV_REP */
			f7_kbd++;
		else
			f7_other++;
	}
	(void)closedir(d);
}

/* Line idx of F7 into raw. */
static void
f7_line(char *raw, size_t len, int idx)
{
	extern bool	allow_hotplug;

	switch (idx) {
	case 0:
		(void)snprintf(raw, len, "sampled on open    Esc closes");
		break;
	case 1:
		(void)snprintf(raw, len, "  %-28s %5s", "kind", "count");
		break;
	case 2:
		(void)snprintf(raw, len, "  %-28s %5d", "keyboards", f7_kbd);
		break;
	case 3:
		(void)snprintf(raw, len, "  %-28s %5d", "pointers", f7_ptr);
		break;
	case 4:
		(void)snprintf(raw, len, "  %-28s %5d",
		    "touchpads, tablets, touch", f7_abs);
		break;
	case 5:
		(void)snprintf(raw, len, "  %-28s %5d",
		    "other (buttons, switches)", f7_other);
		break;
	case 7:
		(void)snprintf(raw, len, "  a device plugged in now: %s",
		    allow_hotplug ? "taken (allow_hotplug)" :
		    "refused, once the boot's devices are in");
		break;
	default:
		break;
	}
}

/*
 * F8 machine: the cpus, the memory and how long it has been up, from
 * /proc; never the kernel's command line.  Sampled on open.
 */
static long		 f8_cpus;
static long long	 f8_mem, f8_avail;	/* MiB */
static long long	 f8_up;			/* seconds */
static char		 f8_model[128];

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

/* Line idx of F8 into raw. */
static void
f8_line(char *raw, size_t len, int idx)
{
	char	a[32], b[32];

	switch (idx) {
	case 0:
		(void)snprintf(raw, len, "sampled on open    Esc closes");
		break;
	case 2:
		(void)snprintf(raw, len, "  cpus      %ld", f8_cpus);
		break;
	case 3:
		if (f8_model[0] != '\0')
			(void)snprintf(raw, len, "  cpu       %s", f8_model);
		break;
	case 4:
		(void)snprintf(raw, len, "  memory    %s, %s available",
		    f6_gib(a, sizeof(a), f8_mem),
		    f6_gib(b, sizeof(b), f8_avail));
		break;
	case 5:
		if (f8_up == F2_NONE)
			(void)snprintf(raw, len, "  up        -");
		else
			(void)snprintf(raw, len,
			    "  up        %lldd %02lld:%02lld", f8_up / 86400,
			    f8_up % 86400 / 3600, f8_up % 3600 / 60);
		break;
	default:
		break;
	}
}

/*
 * F4 alerts: the guru's, as the band shows them one at a time: those
 * waiting and the lost line, then those continued this boot, each its
 * id, what happened, its session and how often.  RAM only; drawn on
 * open.
 */
static void
f4_line(char *raw, size_t len, int idx)
{
	const struct alert_words	*w;
	struct guru_alert		 a;
	char				 id[ALERT_ID_LEN], n[32];
	bool				 waiting;

	if (idx == 0) {
		(void)snprintf(raw, len, "%d waiting    Esc closes",
		    guru_waiting());
		return;
	}
	if (idx == 1 && !guru_list(0, &a, &waiting)) {
		(void)snprintf(raw, len, "  none this boot");
		return;
	}
	if (!guru_list(idx - 1, &a, &waiting))
		return;
	alert_id(id, a.code, a.object);
	w = alert_words(a.code);
	n[0] = '\0';
	if (a.count > 1)
		(void)snprintf(n, sizeof(n), " x%" PRIu32, a.count);
	(void)snprintf(raw, len, "%c %s  %s%s%s%s", waiting ? '>' : ' ', id,
	    w != NULL ? w->what : "?", a.name[0] != '\0' ? "  " : "", a.name,
	    n);
}

/*
 * F3 log: this boot's last lines from the kernel log, the monitor's to
 * read (LOG_TAIL): every line written from userspace -- the dom0's, and
 * the sessions' daemons', which write the same log -- never the kernel's.
 * Sampled on open and once a second while open.
 */
#define F3_LINES	(1 + HELPER_LOG_LINES)

static struct helper_log_tail	 f3;
static bool			 f3_ok;

static void
f3_sample(void)
{
	f3_ok = privsep_log_tail(&f3) == 0;
}

/* Line idx of F3 into raw. */
static void
f3_line(char *raw, size_t len, int idx)
{
	if (idx == 0)
		(void)snprintf(raw, len, "this boot, newest last, once a second    "
		    "Esc closes");
	else if (!f3_ok && idx == 1)
		(void)snprintf(raw, len, "  no log here: no monitor to read "
		    "it");
	else if (f3_ok && (uint32_t)(idx - 1) < f3.n)
		(void)snprintf(raw, len, "  %s", f3.line[idx - 1]);
}

/*
 * F5 network: the uplink, the net VM, the dom0's own address and where
 * the sessions sit, as the monitor holds them (NET_STATUS).  The net VM's
 * lease is the net VM's and not here.  Wi-Fi waits on the net VM owning
 * the card.  Sampled on open and once a second while open.
 */
static struct helper_net_status	 f5;
static bool			 f5_ok;

static void
f5_sample(void)
{
	f5_ok = privsep_net_status(&f5) == 0;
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

/* Line idx of F5 into raw. */
static void
f5_line(char *raw, size_t len, int idx)
{
	char		a[INET_ADDRSTRLEN], b[INET_ADDRSTRLEN];
	char		c[INET_ADDRSTRLEN];
	uint64_t	up;
	int		bits;

	if (idx == 0) {
		(void)snprintf(raw, len, "once a second    "
		    "Esc closes");
		return;
	}
	if (!f5_ok) {
		if (idx == 1)
			(void)snprintf(raw, len, "  no network to show: no "
			    "monitor to ask");
		return;
	}
	switch (idx) {
	case 1:
		if (f5.uplink == HELPER_NET_UPLINK_NONE)
			(void)snprintf(raw, len, "  uplink    none named");
		else
			(void)snprintf(raw, len, "  uplink    %s, %s",
			    f5.uplink_name, f5.uplink == HELPER_NET_UPLINK_HELD ?
			    "held for the net VM" : "not held (F3 says why)");
		break;
	case 2:
		up = f5.up_s;
		switch (f5.trunk) {
		case HELPER_NET_TRUNK_OFF:
			(void)snprintf(raw, len, "  net VM    off for this run "
			    "(F3 says why)");
			break;
		case HELPER_NET_TRUNK_NO_VMM:
			(void)snprintf(raw, len, "  net VM    none: no swm-vmm "
			    "it may run");
			break;
		case HELPER_NET_TRUNK_IDLE:
			(void)snprintf(raw, len, "  net VM    not running: no "
			    "session on the switch");
			break;
		case HELPER_NET_TRUNK_WAIT:
			(void)snprintf(raw, len, "  net VM    not running: its "
			    "start waits, %u ended in a row", f5.fails);
			break;
		case HELPER_NET_TRUNK_START:
			(void)snprintf(raw, len, "  net VM    starting, "
			    "generation %" PRIu64, f5.gen);
			break;
		case HELPER_NET_TRUNK_READY:
			(void)snprintf(raw, len, "  net VM    ready, generation "
			    "%" PRIu64 ", up %" PRIu64 "d %02" PRIu64 ":%02"
			    PRIu64, f5.gen, up / 86400, up % 86400 / 3600,
			    up % 3600 / 60);
			break;
		default:
			(void)snprintf(raw, len, "  net VM    stopping");
			break;
		}
		break;
	case 3:
		switch (f5.dom0) {
		case HELPER_NET_DOM0_HOST:
			(void)snprintf(raw, len, "  dom0      a dev run: the "
			    "host's network");
			break;
		case HELPER_NET_DOM0_NONE:
			(void)snprintf(raw, len, "  dom0      no address of its "
			    "own");
			break;
		case HELPER_NET_DOM0_WAIT:
			(void)snprintf(raw, len, "  dom0      %s, asking DHCP "
			    "for an address", f5.dom0_if);
			break;
		default:
			bits = __builtin_popcount(ntohl(f5.mask));
			if (f5.router != 0)
				(void)snprintf(raw, len, "  dom0      %s, %s/%d "
				    "via %s", f5.dom0_if,
				    f5_ip(a, sizeof(a), f5.addr), bits,
				    f5_ip(b, sizeof(b), f5.router));
			else
				(void)snprintf(raw, len, "  dom0      %s, %s/%d, "
				    "no route", f5.dom0_if,
				    f5_ip(a, sizeof(a), f5.addr), bits);
			break;
		}
		break;
	case 4:
		if (f5.dom0 != HELPER_NET_DOM0_BOUND || f5.ndns == 0)
			break;
		(void)snprintf(raw, len, "  dns       %s%s%s%s%s",
		    f5_ip(a, sizeof(a), f5.dns[0]),
		    f5.ndns > 1 ? " " : "",
		    f5.ndns > 1 ? f5_ip(b, sizeof(b), f5.dns[1]) : "",
		    f5.ndns > 2 ? " " : "",
		    f5.ndns > 2 ? f5_ip(c, sizeof(c), f5.dns[2]) : "");
		break;
	case 5:
		(void)snprintf(raw, len, "  sessions  %u on the switch, %u on "
		    "the dom0's tap, %u without", f5.on_switch, f5.on_tap,
		    f5.without);
		break;
	case 6:
		(void)snprintf(raw, len, "  Wi-Fi     not yet: the net VM "
		    "must own the card first");
		break;
	default:
		break;
	}
}

/* Line idx of panel n into raw; "" for none. */
static void
panel_words(char *raw, size_t len, int n, int idx)
{
	static const char	*help[PANEL_LINES] = {
		"Esc closes",
		"MOD+F1  this help           MOD+F2  top: the sessions",
		"MOD+F3  log                 MOD+F4  alerts",
		"MOD+F5  network             MOD+F6  disks",
		"MOD+F7  devices             MOD+F8  machine",
		"MOD+F9  about               MOD+F10 power off",
		"",
		"Under the lock only F9 and F10 open."
	};
	static const char	*power[PANEL_LINES] = {
		"Enter powers the machine off    Esc closes",
		"",
		"Enter powers the machine off.",
		"",
		"Only a real keyboard's Enter, on a panel a real keyboard opened.",
		"", "", ""
	};
	struct utsname		 u;
	char			 host[256];

	raw[0] = '\0';
	switch (n) {
	case 1:
		(void)snprintf(raw, len, "%s", help[idx]);
		break;
	case 2:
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
		f6_line(raw, len, idx);
		break;
	case 7:
		f7_line(raw, len, idx);
		break;
	case 8:
		f8_line(raw, len, idx);
		break;
	case 10:
		(void)snprintf(raw, len, "%s", power[idx]);
		break;
	case 9:
		switch (idx) {
		case 0:
			(void)snprintf(raw, len, "Esc closes");
			break;
		case 2:
			(void)snprintf(raw, len, "%s %s", SWM_NAME,
			    SWM_VERSION);
			break;
		case 3:
			/* A build string only when it says more. */
			if (strcmp(buildstr, SWM_VERSION) != 0)
				(void)snprintf(raw, len, "build %s",
				    buildstr);
			break;
		case 4:
			if (uname(&u) == 0)
				(void)snprintf(raw, len, "kernel %s",
				    u.release);
			break;
		case 5:
			/* The world's name: outside words, escaped below. */
			if (gethostname(host, sizeof(host)) == 0) {
				host[sizeof(host) - 1] = '\0';
				(void)snprintf(raw, len, "world %s", host);
			}
			break;
		default:
			break;
		}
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

/* A green line of the frame. */
static void
panel_rect(int x, int y, int w, int h, const float color[4])
{
	struct wlr_scene_rect	*r;

	if ((r = wlr_scene_rect_create(sheet, w, h, color)) != NULL)
		wlr_scene_node_set_position(&r->node, x, y);
}

/*
 * Draw the open panel over its whole output: a black
 * cover; a grid of the bar font's cells scaled to the output; the title
 * bar, inverse, with the panel's name, the alerts waiting, the world and
 * the clock; the tabs F1..F10; a border round the body; the panel's lines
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
	float			 green[4], black[4];
	int			 i, c, r, n, w, t, x0, x1, y0, y1, nl, step;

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
	(void)snprintf(left, sizeof(left), " scrotwmos   MOD+F%d %s",
	    panel_open, panel_open >= 1 && panel_open <= 10 ?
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

	/* The tabs: F1..F10, the open one inverse. */
	for (i = 1, c = 2; i <= 10 && c < g.cols; i++) {
		(void)snprintf(tab, sizeof(tab), " F%d %s ", i, panel_name[i]);
		w = (int)strlen(tab);
		(void)panel_put(&g, 2, c, w, tab,
		    i == panel_open ? PANEL_BLACK : PANEL_DIM,
		    i == panel_open ? PANEL_GREEN : PANEL_BLACK);
		c += w + 1;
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
	 * The body: the panel's lines from row 5, two rows apart (F3, a
	 * log, one); its line 0, its keys, on the hint line at the foot.
	 */
	nl = panel_open == 3 ? F3_LINES : PANEL_LINES;
	step = panel_open == 3 ? 1 : 2;
	for (i = 0; i < nl; i++) {
		panel_words(raw, sizeof(raw), panel_open, i);
		if (raw[0] == '\0')
			continue;
		r = i == 0 ? g.rows - 1 : 5 + (i - 1) * step;
		if (r > g.rows - 3 && i != 0)
			break;
		if (panel_put(&g, r, i == 0 ? 2 : 3, g.cols - 6, raw,
		    i == 0 ? PANEL_DIM : PANEL_GREEN, PANEL_BLACK) == 0)
			panel_drawn = true;
	}
}

bool
panel_shown(void)
{
	return (panel_open != PANEL_NONE);
}

/*
 * Once a second while a panel is open: F2, F3 and F5 sampled again, and
 * every panel drawn again, for the title bar's clock.
 */
static int
f2_tick(void *data)
{
	(void)data;
	if (panel_open == 2)
		f2_sample();
	else if (panel_open == 3)
		f3_sample();
	else if (panel_open == 5)
		f5_sample();
	else if (panel_open == PANEL_NONE)
		return (0);
	panel_draw();
	if (f2_timer != NULL)
		(void)wl_event_source_timer_update(f2_timer, F2_TICK_MS);
	return (0);
}

static void
f2_arm(bool on)
{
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
f2_key(xkb_keysym_t sym, bool real)
{
	/* On an F2 a real keyboard opened, no client moves the selection. */
	if (panel_real && !real) {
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
		if (sym == XKB_KEY_y && real && panel_real && panel_drawn) {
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
	switch (sym) {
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
		if (!real || !panel_real) {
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

static void
panel_close(void)
{
	if (panel_open == PANEL_NONE)
		return;
	warnx("panel %d: closed", panel_open);
	f2_arm(false);
	f2_ask[0] = '\0';	/* a question dies with its panel */
	panel_open = PANEL_NONE;
	panel_draw();
	/* Refused while the lock or a dead end still has it. */
	seat_give_back();
}

/*
 * MOD+Fn: panel n opens; pressed again on the open one it only redraws
 * it (never a close: a program's fake could then take its place).  Under
 * the lock only F9 and F10, and the lock keeps its seat: the panel has
 * the keys without it.  real: a real keyboard pressed it, which the
 * panel keeps (panel_key).  A panel with nowhere to be drawn does not
 * open.
 */
void
panel_toggle(int n, bool real)
{
	bool	took;

	if (n == panel_open) {
		/* A real press takes a client's F2 over, from the top row. */
		if (n == 2 && real && !panel_real) {
			f2_sel = 0;
			f2_ask[0] = '\0';
		}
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
	if (session_locked() && n != 9 && n != 10) {
		warnx("panel %d: not under the lock", n);
		return;
	}
	if (n < 1 || n > 10) {
		warnx("panel %d: reserved", n);
		return;
	}
	took = panel_open == PANEL_NONE && !session_locked();
	panel_open = n;
	panel_real = real;
	switch (n) {
	case 2:
		f2_sel = 0;
		f2_ask[0] = '\0';
		f2_sample();
		break;
	case 6:
		f6_sample();
		break;
	case 7:
		f7_sample();
		break;
	case 8:
		f8_sample();
		break;
	case 3:
		f3_sample();
		break;
	case 5:
		f5_sample();
		break;
	default:
		break;
	}
	panel_draw();
	if (sheet == NULL) {
		warnx("panel %d: no output to draw it on", n);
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
 * keyboard opened only a real Esc.  On F10 Enter powers the machine off
 * only when a real keyboard both opened the panel and pressed Enter, and
 * its words were drawn: a program cannot open F10 and wait for the
 * user's next Enter, nor power off through a panel nobody could read.
 */
void
panel_key(xkb_keysym_t sym, bool real)
{
	if (sym == XKB_KEY_Escape) {
		if (panel_real && !real) {
			warnx("panel %d: a client's Esc cannot close a panel a "
			    "keyboard opened", panel_open);
			return;
		}
		panel_close();
		return;
	}
	if (panel_open == 2) {
		f2_key(sym, real);
		return;
	}
	if (panel_open != 10 ||
	    (sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter))
		return;
	if (!real || !panel_real) {
		warnx("panel 10: a client's keyboard cannot power off");
		return;
	}
	if (!panel_drawn) {
		warnx("panel 10: not drawn; no power off");
		return;
	}
	warnx("panel 10: powering off");
#ifdef SWM_DOM0
	action_poweroff();
#endif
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
	if (session_locked() && panel_open != 9 && panel_open != 10) {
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
	panel_tree = NULL;
}
