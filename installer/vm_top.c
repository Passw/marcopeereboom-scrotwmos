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
 * swmtool vm top and ct top -- byol's guests, a row each, a second
 * apart: name, state, CPU%, memory, the disk's read and write rates, the
 * net's, uptime.  One top over a kind (struct vt_kind): the rows are
 * the guests its list finds (scan, state); more than the screen holds,
 * it scrolls to the selected one.
 *
 * No read waits in the loop.  A reader child scans the guests and has
 * the kind sample each when the loop asks, once a tick, and sends a
 * record each (struct vt_sample) and an empty one last; the loop takes
 * them when they come, and asks again only after.  A VM's sample is
 * /proc/<qemu pid>/stat and status, and its taps, each its
 * /dev/net/tun fd and that fd's fdinfo, and their sysfs counters
 * (vt_net); a container's is its cgroup's and its veths' (ct.c).  No
 * link, "-".  A VM's disk is QMP's query-blockstats, each VM's socket
 * non-blocking in the loop's one poll: connect, greeting,
 * qmp_capabilities, the query, closed, within VT_QMP_MS, or that VM's
 * disk is "-" this tick.  QMP takes one client at a time: the socket is
 * held no longer, and not at all while an action runs on the VM.
 *
 * Keys: u start, d stop, r restart, c console, Up and Down the row, q
 * quit.  start, stop and restart are the kind's own, each in a child of
 * its own process group, its lines the status line; the loop never
 * waits on one.  The console leaves the alternate screen, runs the
 * kind's console in a child, and comes back when it ends (Ctrl-]).
 *
 * The terminal: raw, the alternate screen, the cursor hidden; as it was
 * again on every way out: q, a signal, an error.  No curses: each frame
 * homes the cursor, writes the lines, each cleared to its end, and
 * clears below (vt_screen); SIGWINCH draws it again at the new size.
 */

#include "installer/sv.h"
#include "lib/libcompat/closefrom.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define VT_TICK_MS	1000
#define VT_QMP_MS	900	/* a VM's query, its connect to its return */
#define VT_STATUS	128
#define VT_PROC_MAX	8192	/* /proc/<pid>/status's bytes */

/* The reader's record: a guest, one scan; an empty name ends the scan. */
struct vt_sample {
	char		 name[VT_NAME_MAX + 1];
	int32_t		 state;		/* enum vm_state */
	int32_t		 pid;
	int64_t		 at_ms;		/* CLOCK_MONOTONIC, read at */
	int64_t		 boot_ms;	/* CLOCK_BOOTTIME, read at */
	struct vt_stats	 st;		/* the kind's sample */
};

/* A VM's QMP this tick. */
enum vt_q {
	Q_IDLE = 0,
	Q_GREET,		/* connected, its greeting awaited */
	Q_CAPS,			/* qmp_capabilities sent */
	Q_STATS			/* query-blockstats sent */
};

struct vt_row {
	struct vt_sample s;
	/* CPU: the last sample's ticks, at, and pid; CPU% from it. */
	uint64_t	 c0;
	int64_t		 ms0;
	int32_t		 pid0;
	int		 have0;
	int64_t		 cpu10;
	/* The disk: the last totals, when, whose; the rates from them. */
	uint64_t	 rd0, wr0;
	int64_t		 dms0;
	int32_t		 dpid0;
	int		 have_d;
	int64_t		 rd, wr;
	/* The net: the last totals, when, of which links; the rates. */
	uint64_t	 rx0, tx0;
	int64_t		 nms0;
	struct vt_taps	 taps0;
	int32_t		 npid0;
	int64_t		 rx, tx;
	/* QMP: its lines, its state, its deadline. */
	struct qmp	*q;
	enum vt_q	 qs;
	int64_t		 qdl;
	/* An action: its child and its lines. */
	pid_t		 apid;
	int		 afd;
	char		 ab[VT_STATUS];
	size_t		 an;
};

static volatile sig_atomic_t	vt_quit, vt_winch;

static struct termios	vt_was;
static int		vt_on;		/* raw, the alternate screen */

static void
vt_sig(int sig)
{
	if (sig == SIGWINCH)
		vt_winch = 1;
	else if (sig != SIGCHLD)
		vt_quit = 1;
}

static int64_t
clock_ms(clockid_t id)
{
	struct timespec	ts;

	(void)clock_gettime(id, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* All of s to the terminal. */
static void
vt_put(const char *s, size_t n)
{
	ssize_t	r;

	while (n > 0) {
		if ((r = write(STDOUT_FILENO, s, n)) < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		s += r;
		n -= (size_t)r;
	}
}

/* The terminal raw and the alternate screen, or as it was. */
static void
term_on(void)
{
	struct termios	raw = vt_was;
	static const char	on[] = "\033[?1049h\033[?25l\033[H\033[2J";

	cfmakeraw(&raw);
	(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
	vt_put(on, sizeof(on) - 1);
	vt_on = 1;
}

static void
term_off(void)
{
	static const char	off[] = "\033[?25h\033[?1049l";

	if (!vt_on)
		return;
	vt_put(off, sizeof(off) - 1);
	(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &vt_was);
	vt_on = 0;
}

/* A child's signals as they were before swmtool took them. */
static void
sig_default(const sigset_t *mask)
{
	static const int	sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT,
	    SIGWINCH, SIGCHLD, SIGPIPE };
	size_t			i;

	for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		(void)signal(sigs[i], SIG_DFL);
	(void)sigprocmask(SIG_SETMASK, mask, NULL);
}

/* k's rows: its own scan, else its sv kind's guests.  n, or -1. */
static int
kind_scan(const struct vt_kind *k, struct vt_name **names)
{
	struct vm_name	*v;
	int		 n, i;

	if (k->scan != NULL)
		return (k->scan(names));
	*names = NULL;
	if ((n = sv_scan(k->sv, &v)) <= 0)
		return (n);
	if ((*names = calloc((size_t)n, sizeof(**names))) == NULL) {
		free(v);
		return (-1);
	}
	for (i = 0; i < n; i++)
		(void)strlcpy((*names)[i].s, v[i].s, sizeof((*names)[i].s));
	free(v);
	return (n);
}

/*
 * The reader: a scan for each byte the loop sends, a record for each
 * VM and an empty one last; gone when the loop's end closes.  Its
 * reads may wait: the loop does not.
 */
static void __attribute__((noreturn))
reader(const struct vt_kind *k, int fd, const sigset_t *mask)
{
	struct vt_sample	 s;
	struct vt_name		*names;
	time_t			 since;
	pid_t			 pid;
	ssize_t			 r;
	int			 n, i, nul;
	char			 c;

	sig_default(mask);
	(void)signal(SIGPIPE, SIG_IGN);
	if ((nul = open("/dev/null", O_RDWR | O_CLOEXEC)) >= 0) {
		(void)dup2(nul, STDIN_FILENO);
		(void)dup2(nul, STDOUT_FILENO);
		(void)dup2(nul, STDERR_FILENO);
	}
	if (fd != 3) {
		(void)dup2(fd, 3);
		fd = 3;
	}
	closefrom(4);
	for (;;) {
		if ((r = recv(fd, &c, 1, 0)) <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			_exit(0);
		}
		if ((n = kind_scan(k, &names)) < 0)
			n = 0;
		for (i = 0; i <= n; i++) {
			memset(&s, 0, sizeof(s));
			if (i < n) {
				(void)strlcpy(s.name, names[i].s,
				    sizeof(s.name));
				s.state = (int32_t)(k->state != NULL ?
				    k->state(s.name, &pid, &since) :
				    sv_state(k->sv, s.name, &pid, &since));
				s.pid = (int32_t)pid;
			}
			if (i < n && s.state != VM_DOWN && s.pid > 0) {
				/* The times its numbers are read at, first. */
				s.at_ms = clock_ms(CLOCK_MONOTONIC);
				s.boot_ms = clock_ms(CLOCK_BOOTTIME);
				k->sample(s.name, (pid_t)s.pid, &s.st);
			}
			if (send(fd, &s, sizeof(s), 0) != (ssize_t)sizeof(s))
				_exit(0);
		}
		free(names);
	}
}

/* The whole of top's state. */
struct vt {
	const struct vt_kind *k;
	struct vt_row	*rows;
	int		 n;
	struct vt_sample *next;		/* a scan coming in */
	int		 nn;
	int		 sel, top;
	int		 rfd;		/* the reader's socket */
	pid_t		 rpid;
	int		 asked;		/* a scan asked, not all in */
	long		 hz;		/* the clock's ticks a second */
	long		 cpu_hz;	/* the kind's cpu units a second */
	char		 status[VT_STATUS];
	sigset_t	 mask;		/* the signals as they were */
};

/*
 * The disk's totals rd and wr at ms: the rates since the last ones when
 * ok (the same guest's, read before), else "-"; the totals kept.  A VM's
 * by QMP, a container's by its sample.
 */
static void
disk_rates(struct vt_row *w, uint64_t rd, uint64_t wr, int64_t ms, int ok)
{
	if (ok) {
		w->rd = vt_rate(w->rd0, w->dms0, rd, ms);
		w->wr = vt_rate(w->wr0, w->dms0, wr, ms);
	} else
		w->rd = w->wr = -1;
	w->rd0 = rd;
	w->wr0 = wr;
	w->dms0 = ms;
}

static void
qmp_end(struct vt_row *w, int failed)
{
	if (w->qs != Q_IDLE) {
		(void)close(w->q->fd);
		w->qs = Q_IDLE;
	}
	if (failed)
		w->rd = w->wr = -1;
}

/* A VM's query begun: its socket connected, its greeting awaited. */
static void
qmp_begin(struct vt_row *w, int64_t now)
{
	char	p[VT_NAME_MAX + 32];
	int	fd;

	(void)snprintf(p, sizeof(p), VM_RUN "/%s/qmp", w->s.name);
	if ((fd = sock_open(p, 1, vm_sock_ids, w->s.name)) < 0) {
		w->rd = w->wr = -1;
		return;
	}
	if (w->q == NULL && (w->q = malloc(sizeof(*w->q))) == NULL) {
		(void)close(fd);
		w->rd = w->wr = -1;
		return;
	}
	w->q->fd = fd;
	w->q->n = 0;
	w->qs = Q_GREET;
	w->qdl = now + VT_QMP_MS;
}

/* A command to QMP: all of it at once, the socket fresh.  0, or -1. */
static int
qmp_send(struct vt_row *w, const char *cmd)
{
	size_t	n = strlen(cmd);

	return (write(w->q->fd, cmd, n) == (ssize_t)n ? 0 : -1);
}

/* QMP's bytes: its lines, each taking the query a step on. */
static void
qmp_input(struct vt_row *w, int64_t now)
{
	enum qmp_kind	k;
	uint64_t	rd, wr;
	ssize_t		len, r;

	r = qmp_read(w->q);
	if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
		qmp_end(w, 1);
		return;
	}
	while (w->qs != Q_IDLE && (len = qmp_line(w->q)) >= 0) {
		k = qmp_msg(w->q->b, (size_t)len, NULL, 0);
		if (k == QMP_EVENT) {
			qmp_drop(w->q, (size_t)len);
			continue;
		}
		switch (w->qs) {
		case Q_GREET:
			if (k != QMP_GREETING || qmp_send(w,
			    "{\"execute\":\"qmp_capabilities\"}\n") != 0)
				goto fail;
			w->qs = Q_CAPS;
			break;
		case Q_CAPS:
			if (k != QMP_RETURN || qmp_send(w,
			    "{\"execute\":\"query-blockstats\"}\n") != 0)
				goto fail;
			w->qs = Q_STATS;
			break;
		case Q_STATS:
			if (k != QMP_RETURN || qmp_blockstats(w->q->b,
			    (size_t)len, &rd, &wr) != 0)
				goto fail;
			disk_rates(w, rd, wr, now, w->have_d);
			w->have_d = 1;
			qmp_end(w, 0);
			return;
		case Q_IDLE:
			break;
		}
		qmp_drop(w->q, (size_t)len);
	}
	return;
fail:
	qmp_end(w, 1);
}

static void
row_free(struct vt_row *w)
{
	qmp_end(w, 1);
	free(w->q);
	w->q = NULL;
	if (w->afd >= 0)
		(void)close(w->afd);	/* its child goes on, SIGPIPE ignored */
}

/* A scan in whole: the rows are its VMs, each one's last state kept. */
static void
scan_done(struct vt *t)
{
	struct vt_row	*rows, *w;
	char		 sel[VM_NAME_MAX + 1] = "";
	int		 i, j;

	if (t->sel < t->n)
		(void)strlcpy(sel, t->rows[t->sel].s.name, sizeof(sel));
	if ((rows = calloc((size_t)t->nn + 1, sizeof(*rows))) == NULL)
		return;
	for (i = 0; i < t->nn; i++) {
		w = &rows[i];
		for (j = 0; j < t->n; j++)
			if (t->rows[j].s.name[0] != '\0' &&
			    strcmp(t->rows[j].s.name, t->next[i].name) == 0)
				break;
		if (j < t->n) {
			*w = t->rows[j];
			t->rows[j].s.name[0] = '\0';
		} else {
			w->afd = -1;
			w->cpu10 = w->rd = w->wr = -1;
		}
		w->s = t->next[i];
		if (w->s.st.proc && w->have0 && w->pid0 == w->s.pid)
			w->cpu10 = vt_cpu10(w->c0, w->ms0, w->s.st.cpu,
			    w->s.at_ms, t->cpu_hz);
		else
			w->cpu10 = -1;
		w->c0 = w->s.st.cpu;
		w->ms0 = w->s.at_ms;
		w->pid0 = w->s.pid;
		w->have0 = w->s.st.proc;
		/* The disk read with the sample, not by QMP: its rates here. */
		if (!t->k->qmp) {
			disk_rates(w, w->s.st.rd, w->s.st.wr, w->s.at_ms,
			    w->s.st.disk && w->have_d && w->dpid0 == w->s.pid);
			w->dpid0 = w->s.pid;
			w->have_d = w->s.st.disk;
		}
		/* The same links, by ifindex, of the same guest a tick on. */
		if (vt_taps_same(&w->taps0, &w->s.st.taps) &&
		    w->npid0 == w->s.pid) {
			w->rx = vt_rate(w->rx0, w->nms0, w->s.st.nrx,
			    w->s.at_ms);
			w->tx = vt_rate(w->tx0, w->nms0, w->s.st.ntx,
			    w->s.at_ms);
		} else
			w->rx = w->tx = -1;
		w->rx0 = w->s.st.nrx;
		w->tx0 = w->s.st.ntx;
		w->nms0 = w->s.at_ms;
		w->taps0 = w->s.st.taps;
		w->npid0 = w->s.pid;
		if (w->s.state == VM_DOWN) {
			qmp_end(w, 1);
			w->have_d = 0;
		}
	}
	for (j = 0; j < t->n; j++)
		if (t->rows[j].s.name[0] != '\0')
			row_free(&t->rows[j]);
	free(t->rows);
	t->rows = rows;
	t->n = t->nn;
	t->nn = 0;
	for (i = 0; i < t->n; i++)
		if (strcmp(t->rows[i].s.name, sel) == 0)
			break;
	if (i < t->n)
		t->sel = i;
	else if (t->sel >= t->n)
		t->sel = t->n > 0 ? t->n - 1 : 0;
}

/* The reader's records as they come; a scan in whole, the rows. */
static int
reader_input(struct vt *t)
{
	struct vt_sample	 s, *nx;
	ssize_t			 r;
	int			 got = 0;

	while ((r = recv(t->rfd, &s, sizeof(s), MSG_DONTWAIT)) ==
	    (ssize_t)sizeof(s)) {
		s.name[sizeof(s.name) - 1] = '\0';
		if (s.name[0] == '\0') {
			scan_done(t);
			t->asked = 0;
			got = 1;
			continue;
		}
		if ((nx = reallocarray(t->next, (size_t)t->nn + 1,
		    sizeof(*nx))) == NULL)
			continue;
		t->next = nx;
		t->next[t->nn++] = s;
	}
	if (r == 0 || (r > 0 && r != (ssize_t)sizeof(s)) ||
	    (r < 0 && errno != EAGAIN && errno != EINTR))
		return (-1);
	return (got);
}

/* An action's lines: the last whole one the status line. */
static void
act_input(struct vt *t, struct vt_row *w)
{
	const char	*pre = program_invocation_short_name;
	char		*nl, *s;
	size_t		 pl = strlen(pre);
	ssize_t		 r;

	r = read(w->afd, w->ab + w->an, sizeof(w->ab) - 1 - w->an);
	if (r <= 0) {
		if (r < 0 && (errno == EAGAIN || errno == EINTR))
			return;
		(void)close(w->afd);
		w->afd = -1;
		return;
	}
	w->an += (size_t)r;
	w->ab[w->an] = '\0';
	while ((nl = memchr(w->ab, '\n', w->an)) != NULL) {
		*nl = '\0';
		s = w->ab;
		/* warnx's "swmtool: " not said again. */
		if (strncmp(s, pre, pl) == 0 && strncmp(s + pl, ": ", 2) == 0)
			s += pl + 2;
		if (*s != '\0')
			(void)strlcpy(t->status, s, sizeof(t->status));
		w->an -= (size_t)(nl + 1 - w->ab);
		memmove(w->ab, nl + 1, w->an);
	}
	if (w->an == sizeof(w->ab) - 1)
		w->an = 0;		/* a line past the status's room */
}

/* u, d or r on the selected guest: the kind's own, in a child. */
static void
act(struct vt *t, struct vt_row *w, int key)
{
	const char	*what = key == 'u' ? "start" : key == 'd' ? "stop" :
			    "restart";
	int		 p[2], nul, rc;
	pid_t		 pid;

	if (w->apid > 0) {
		(void)snprintf(t->status, sizeof(t->status), "%s: busy",
		    w->s.name);
		return;
	}
	qmp_end(w, 1);
	if (pipe2(p, O_CLOEXEC | O_NONBLOCK) != 0)
		return;
	if ((pid = fork()) < 0) {
		(void)close(p[0]);
		(void)close(p[1]);
		return;
	}
	if (pid == 0) {
		(void)setpgid(0, 0);
		sig_default(&t->mask);
		(void)signal(SIGPIPE, SIG_IGN);
		(void)fcntl(p[1], F_SETFL, 0);
		if ((nul = open("/dev/null", O_RDONLY)) >= 0)
			(void)dup2(nul, STDIN_FILENO);
		(void)dup2(p[1], STDOUT_FILENO);
		(void)dup2(p[1], STDERR_FILENO);
		closefrom(STDERR_FILENO + 1);
		setvbuf(stdout, NULL, _IOLBF, 0);
		rc = key == 'u' ? t->k->start(w->s.name, 0) : key == 'd' ?
		    t->k->stop(w->s.name) : t->k->restart(w->s.name);
		(void)fflush(stdout);
		_exit(rc);
	}
	(void)close(p[1]);
	w->apid = pid;
	w->afd = p[0];
	w->an = 0;
	(void)snprintf(t->status, sizeof(t->status), "%s: %s", w->s.name,
	    what);
}

/*
 * c on the selected guest: the terminal as it was, the kind's console
 * in a child, the loop's screen again when it ends.  A signal to top
 * ends the console first.
 */
static void
console(struct vt *t, struct vt_row *w)
{
	pid_t	pid;
	int	st, killed = 0;

	if (w->s.state == VM_DOWN) {
		(void)snprintf(t->status, sizeof(t->status), "%s: down",
		    w->s.name);
		return;
	}
	term_off();
	if ((pid = fork()) < 0) {
		term_on();
		return;
	}
	if (pid == 0) {
		sig_default(&t->mask);
		closefrom(STDERR_FILENO + 1);
		_exit(t->k->console != NULL ? t->k->console(w->s.name) :
		    sv_console(t->k->sv, w->s.name));
	}
	for (;;) {
		if (vt_quit && !killed) {
			(void)kill(pid, SIGTERM);
			killed = 1;
		}
		if (waitpid(pid, &st, WNOHANG) != 0)
			break;
		(void)sigsuspend(&t->mask);
	}
	term_on();
	vt_winch = 1;
}

/* The rows as the screen says them, and the frame written. */
static int
draw(struct vt *t)
{
	struct winsize	 ws;
	struct vt_view	*v;
	static char	*out;
	static size_t	 cap;
	size_t		 need;
	ssize_t		 len;
	int		 i, cols = 80, lines = 24, avail;

	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
	    ws.ws_row > 0) {
		cols = ws.ws_col;
		lines = ws.ws_row;
	}
	if ((v = calloc((size_t)t->n + 1, sizeof(*v))) == NULL)
		return (-1);
	for (i = 0; i < t->n; i++) {
		struct vt_row	*w = &t->rows[i];
		int		 up = w->s.state != VM_DOWN && w->s.st.proc;
		int		 mem = w->s.state != VM_DOWN && w->s.st.memr;

		v[i].name = w->s.name;
		v[i].state = (enum vm_state)w->s.state;
		v[i].cpu10 = up ? w->cpu10 : -1;
		v[i].mem = mem ? (int64_t)w->s.st.mem : -1;
		v[i].rd = w->s.state != VM_DOWN ? w->rd : -1;
		v[i].wr = w->s.state != VM_DOWN ? w->wr : -1;
		v[i].rx = w->s.state != VM_DOWN ? w->rx : -1;
		v[i].tx = w->s.state != VM_DOWN ? w->tx : -1;
		v[i].up = up ? vt_uptime(w->s.st.start, w->s.boot_ms, t->hz) :
		    -1;
	}
	avail = lines > 2 ? lines - 2 : 0;
	t->top = vt_scroll(t->sel, t->top, t->n, avail);
	need = vt_screen_cap(cols, lines);
	if (need > cap) {
		free(out);
		if ((out = malloc(need)) == NULL) {
			cap = 0;
			free(v);
			return (-1);
		}
		cap = need;
	}
	len = vt_screen(out, cap, v, t->n, t->sel, t->top, cols, lines,
	    t->k->mem, t->status[0] != '\0' ? t->status :
	    "u start  d stop  r restart  c console  q quit");
	free(v);
	if (len < 0)
		return (-1);
	vt_put(out, (size_t)len);
	return (0);
}

/* The keys' bytes, read at now: the actions, the arrows, q. */
static void
keys(struct vt *t, const char *b, size_t n, struct vt_esc *esc, int64_t now)
{
	size_t	i;
	int	k;

	for (i = 0; i < n; i++) {
		switch ((k = vt_key(esc, (unsigned char)b[i], now))) {
		case VT_KEY_UP:
			if (t->sel > 0)
				t->sel--;
			break;
		case VT_KEY_DOWN:
			if (t->sel + 1 < t->n)
				t->sel++;
			break;
		case 'q':
			vt_quit = 1;
			return;
		case 'u':
		case 'd':
		case 'r':
			if (t->sel < t->n)
				act(t, &t->rows[t->sel], k);
			break;
		case 'c':
			if (t->sel < t->n)
				console(t, &t->rows[t->sel]);
			break;
		}
	}
}

int
vt_top(const struct vt_kind *kind)
{
	struct sigaction	 sa;
	struct pollfd		*pfd = NULL;
	struct timespec		 ts;
	struct vt		 t;
	sigset_t		 block;
	int64_t			 now, tick, wake;
	char			 b[64];
	ssize_t			 r;
	size_t			 np;
	struct vt_esc		 esc = { VT_ESC_NONE, 0 };
	uid_t			 su;
	gid_t			 sg;
	int			 sv[2], i, k, dirty = 1, rc = 0, st;
	static const int	 sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT,
	    SIGWINCH, SIGCHLD };

	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) ||
	    tcgetattr(STDIN_FILENO, &vt_was) != 0) {
		warnx("top: not a terminal");
		return (1);
	}
	memset(&t, 0, sizeof(t));
	t.k = kind;
	t.hz = sysconf(_SC_CLK_TCK);
	t.cpu_hz = kind->cpu_hz == VT_HZ_TICKS ? t.hz : kind->cpu_hz;
	/*
	 * Not root, nor the services' own user (an allowed user's own
	 * containers): runit's supervise unread, each state "?".
	 */
	if (geteuid() != 0 && (kind->sv->user == NULL ||
	    kind->sv->user(NULL, &su, &sg) != 0 || su != geteuid()))
		(void)strlcpy(t.status, "not root: states unread  q quit",
		    sizeof(t.status));
	/* The signals blocked but in ppoll and sigsuspend: none lost. */
	(void)sigemptyset(&block);
	for (i = 0; i < (int)(sizeof(sigs) / sizeof(sigs[0])); i++)
		(void)sigaddset(&block, sigs[i]);
	(void)sigprocmask(SIG_BLOCK, &block, &t.mask);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("socketpair");
		(void)sigprocmask(SIG_SETMASK, &t.mask, NULL);
		return (1);
	}
	if ((t.rpid = fork()) < 0) {
		warn("fork");
		(void)close(sv[0]);
		(void)close(sv[1]);
		(void)sigprocmask(SIG_SETMASK, &t.mask, NULL);
		return (1);
	}
	if (t.rpid == 0) {
		(void)close(sv[0]);
		reader(kind, sv[1], &t.mask);
	}
	(void)close(sv[1]);
	t.rfd = sv[0];
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = vt_sig;
	(void)sigemptyset(&sa.sa_mask);
	for (i = 0; i < (int)(sizeof(sigs) / sizeof(sigs[0])); i++)
		(void)sigaction(sigs[i], &sa, NULL);
	(void)signal(SIGPIPE, SIG_IGN);
	term_on();

	tick = clock_ms(CLOCK_MONOTONIC);
	while (!vt_quit) {
		now = clock_ms(CLOCK_MONOTONIC);
		if (now >= tick) {
			if (!t.asked) {
				if (send(t.rfd, "s", 1, MSG_DONTWAIT) != 1) {
					warnx("top: reader gone");
					rc = 1;
					break;
				}
				t.asked = 1;
			}
			for (i = 0; i < t.n && kind->qmp; i++)
				if (t.rows[i].s.state != VM_DOWN &&
				    t.rows[i].apid == 0 &&
				    t.rows[i].qs == Q_IDLE)
					qmp_begin(&t.rows[i], now);
			tick = now >= tick + VT_TICK_MS ? now + VT_TICK_MS :
			    tick + VT_TICK_MS;
			dirty = 1;
		}
		wake = tick;
		for (i = 0; i < t.n; i++) {
			struct vt_row	*w = &t.rows[i];

			if (w->qs != Q_IDLE && now >= w->qdl) {
				qmp_end(w, 1);	/* no answer: "-" */
				dirty = 1;
			}
			if (w->qs != Q_IDLE && w->qdl < wake)
				wake = w->qdl;
			if (w->apid > 0 && w->afd < 0 &&
			    waitpid(w->apid, &st, WNOHANG) != 0) {
				w->apid = 0;
				dirty = 1;
			}
		}
		if (dirty || vt_winch) {
			vt_winch = 0;
			dirty = 0;
			if (draw(&t) != 0) {
				warnx("top: no memory");
				rc = 1;
				break;
			}
		}
		np = 2 + 2 * (size_t)t.n;
		free(pfd);
		if ((pfd = calloc(np, sizeof(*pfd))) == NULL) {
			warnx("top: no memory");
			rc = 1;
			break;
		}
		pfd[0].fd = STDIN_FILENO;
		pfd[1].fd = t.rfd;
		for (i = 0; i < t.n; i++) {
			pfd[2 + 2 * i].fd = t.rows[i].qs != Q_IDLE ?
			    t.rows[i].q->fd : -1;
			pfd[3 + 2 * i].fd = t.rows[i].afd;
		}
		for (k = 0; k < (int)np; k++)
			pfd[k].events = POLLIN;
		wake -= now;
		if (wake < 0)
			wake = 0;
		ts.tv_sec = wake / 1000;
		ts.tv_nsec = (wake % 1000) * 1000000L;
		if (ppoll(pfd, np, &ts, &t.mask) < 0) {
			if (errno == EINTR)
				continue;
			warn("top: poll");
			rc = 1;
			break;
		}
		now = clock_ms(CLOCK_MONOTONIC);
		if (pfd[1].revents != 0) {
			if ((k = reader_input(&t)) < 0) {
				warnx("top: reader gone");
				rc = 1;
				break;
			}
			dirty |= k;
		}
		/* The rows as they were at the poll, before a key moves them. */
		for (i = 0; i < t.n && 2 + 2 * i < (int)np; i++) {
			struct vt_row	*w = &t.rows[i];

			if (pfd[2 + 2 * i].revents != 0 && w->qs != Q_IDLE &&
			    pfd[2 + 2 * i].fd == w->q->fd) {
				qmp_input(w, now);
				dirty = 1;
			}
			if (pfd[3 + 2 * i].revents != 0 && w->afd >= 0 &&
			    pfd[3 + 2 * i].fd == w->afd) {
				act_input(&t, w);
				dirty = 1;
			}
		}
		if (pfd[0].revents != 0) {
			if ((r = read(STDIN_FILENO, b, sizeof(b))) > 0) {
				keys(&t, b, (size_t)r, &esc, now);
				dirty = 1;
			} else if (r == 0 || (errno != EAGAIN &&
			    errno != EINTR))
				break;		/* the terminal gone */
		}
	}
	term_off();
	free(pfd);
	for (i = 0; i < t.n; i++)
		row_free(&t.rows[i]);
	free(t.rows);
	free(t.next);
	(void)close(t.rfd);
	(void)kill(t.rpid, SIGKILL);
	while (waitpid(t.rpid, &st, 0) < 0 && errno == EINTR)
		;
	(void)sigprocmask(SIG_SETMASK, &t.mask, NULL);
	return (rc);
}

/* A VM's numbers: qemu's /proc and its taps (vt_net). */
static void
vm_sample(const char *name, pid_t pid, struct vt_stats *st)
{
	char	p[64], b[VT_PROC_MAX];
	ssize_t	r;

	(void)name;
	st->proc = vt_pid_stat(pid, &st->cpu, &st->start) == 0;
	(void)snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
	r = vt_slurp(p, b, sizeof(b));
	st->memr = r > 0 && vt_proc_rss(b, (size_t)r, &st->mem) == 0;
	(void)vt_net("/proc", "/sys", pid, &st->taps, &st->nrx, &st->ntx);
}

static const struct vt_kind	vm_vt = {
	&vm_kind, "rss", 1, VT_HZ_TICKS, vm_sample, vm_start, vm_stop,
	vm_restart, NULL, NULL, NULL
};

int
vm_top(void)
{
	return (vt_top(&vm_vt));
}
