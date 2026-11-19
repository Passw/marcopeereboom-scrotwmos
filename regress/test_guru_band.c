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
 * test_guru_band -- the guru's band, drawn by the real swm-wl, headless
 * on two outputs, its pixels read from grim's shots by ppm_region.  Every
 * wait is on the thing itself: a line in a log, or a shot that shows it;
 * none is a sleep standing in for it.
 *
 * Only a real keyboard or pointer continues a band; every device here is a
 * client's (wtype, wlrctl), so the legs prove that a client cannot: its Esc,
 * its Enter, its click and its binding under a band change nothing.  A real
 * device's continue is not reached headless.  Every client's exit status is
 * checked, and a window's own words are the witness of what reached it.
 *
 * As a user: a refused spawn raises its alert; the band is amber on both
 * outputs, its border blinks between amber and black, and the bar under
 * it never shows; below the band the output is black, and a click there or
 * on the band reaches no window and continues nothing; the band has
 * the keyboard, so the window loses it and a client's keys reach nothing;
 * nothing of the band shows over a client's lock, the count of what
 * waits is said, and the band is back when the lock goes; a reload
 * (SIGHUP) keeps the alert that waits.
 *
 * As root (-r), the real monitor, in a mount namespace of the test's own:
 * a tmpfs /run, and /etc under an overlay (its layers on that tmpfs)
 * carrying the test's dom0.fstab, so the host's /etc is never written.
 * A /swmdata line not mounted is the monitor's dead end, sent once on
 * the sync channel; a /srv line not mounted, recoverable, on the async
 * channel, and a mounted one not raised.  The band is red over a black
 * output; a window that maps under it is not given the seat, and a
 * client's keys and click reach nothing.  Each channel's burst draws by
 * itself; the amber band is over black too, and has the keyboard as the
 * dead end does; with no band, a window is focused and
 * a client's click, key and binding reach it: the controls of the rest.
 *
 * With -p, the dom0 build's panels (panel_legs), run as a user.
 *
 * After the user legs (relaunch_legs): a session that is down starts
 * again on the next spawn into it, with no alert.
 *
 * With -P, the same build as root under its real monitor (root_panel_legs):
 * F3 and F5 drawn from what the monitor answers.
 *
 * usage: test_guru_band swm-wl ppm_region [-r | -p dom0-swm-wl |
 *     -P dom0-swm-wl]
 */

#define _GNU_SOURCE

#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <regex.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

#define AMBER		"ffb000"
#define RED		"ff3326"
#define GREEN		"33ff66"
#define DIM		"1f9f3f"	/* the panels' hints, their foot */
#define WAIT_TENTHS	150		/* a log line, 15 s */
#define BLINK_SHOTS	40		/* a blink seen both ways */

static int		 tests, failures, in_ns;
static const char	*swm, *ppm;
static char		 work[PATH_MAX], rundir[PATH_MAX + 8], sock[64];
static char		 tc[PATH_MAX], lc[PATH_MAX];	/* the test clients */
static char		 smd[PATH_MAX];		/* the build's scrotwmd */
static pid_t		 wm = -1;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
	(void)fflush(stdout);
}

/* Nothing ran: say why; with FAIL_ON_SKIP=1 that is the failure. */
static void __attribute__((__noreturn__))
skip(const char *why)
{
	const char	*f = getenv("FAIL_ON_SKIP");

	printf("SKIP: %s\n", why);
	if (f != NULL && strcmp(f, "1") == 0) {
		printf("FAIL_ON_SKIP: this suite did not run at all\n");
		exit(1);
	}
	exit(0);
}

static void
tenth(void)
{
	struct timespec	ts = { 0, 100000000 };

	(void)nanosleep(&ts, NULL);
}

/* 1 while the compositor runs; it is reaped, or not ours, when gone. */
static int
alive(void)
{
	if (wm <= 0)
		return (0);
	if (waitpid(wm, NULL, WNOHANG) != 0) {
		wm = -1;
		return (0);
	}
	return (1);
}

/*
 * How many lines of file match the extended regex pat, each without its
 * newline so '$' ends it; -1 for a bad pat.
 */
static int
lines(const char *file, const char *pat)
{
	regex_t	 re;
	FILE	*f;
	char	 line[1024];
	int	 n = 0;

	if (regcomp(&re, pat, REG_EXTENDED | REG_NOSUB) != 0)
		return (-1);
	if ((f = fopen(file, "r")) != NULL) {
		while (fgets(line, sizeof(line), f) != NULL) {
			line[strcspn(line, "\n")] = '\0';
			if (regexec(&re, line, 0, NULL, 0) == 0)
				n++;
		}
		(void)fclose(f);
	}
	regfree(&re);
	return (n);
}

/* The bindings F1 listed when it last opened ("panel 1: keys, N"), or -1. */
static int
keys_count(const char *file)
{
	FILE		*f;
	char		 line[1024];
	const char	*p;
	int		 n = -1;

	if ((f = fopen(file, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if ((p = strstr(line, "panel 1: keys, ")) != NULL)
			n = atoi(p + 15);
	(void)fclose(f);
	return (n);
}

/*
 * Until file has more than above lines matching pat: 1, or 0 when
 * WAIT_TENTHS passed, or the compositor is gone and the log is all.
 */
static int
seen(const char *file, const char *pat, int above)
{
	int	i;

	for (i = 0; i < WAIT_TENTHS; i++) {
		if (lines(file, pat) > above)
			return (1);
		if (!alive())
			return (lines(file, pat) > above);
		tenth();
	}
	return (0);
}

/* The display the compositor serves, from its log; 0 when it came. */
static int
display(const char *log)
{
	FILE	*f;
	char	 line[1024], *p, path[PATH_MAX + 80];
	int	 i;

	for (i = 0; i < WAIT_TENTHS && alive(); i++, tenth()) {
		if ((f = fopen(log, "r")) == NULL)
			continue;
		sock[0] = '\0';
		while (fgets(line, sizeof(line), f) != NULL)
			if ((p = strstr(line, "Running on Wayland display ")) !=
			    NULL && sscanf(p + 27, "%63s", sock) == 1)
				break;
		(void)fclose(f);
		(void)snprintf(path, sizeof(path), "%s/%s", rundir, sock);
		if (sock[0] != '\0' && access(path, F_OK) == 0)
			return (0);
	}
	return (-1);
}

/* A child on the compositor's display: out to file (NULL: /dev/null). */
static pid_t
spawn(const char *const argv[], const char *out)
{
	pid_t	pid;
	int	fd;

	if ((pid = fork()) != 0)
		return (pid);
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
	(void)setenv("WAYLAND_DISPLAY", sock, 1);
	(void)setenv("XDG_RUNTIME_DIR", rundir, 1);
	(void)unsetenv("DISPLAY");
	if ((fd = open(out != NULL ? out : "/dev/null",
	    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644)) != -1) {
		(void)dup2(fd, STDOUT_FILENO);
		(void)dup2(fd, STDERR_FILENO);
		if (fd > STDERR_FILENO)
			(void)close(fd);
	}
	execvp(argv[0], (char *const *)(uintptr_t)argv);
	_exit(127);
}

/* Run argv on the compositor's display; its exit status, or -1. */
static int
run(const char *const argv[])
{
	pid_t	pid;
	int	st;

	if ((pid = spawn(argv, NULL)) == -1)
		return (-1);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

static void
reap(pid_t pid)
{
	if (pid <= 0)
		return;
	(void)kill(pid, SIGTERM);
	(void)waitpid(pid, NULL, 0);
}

/* A shot of output into work/name.ppm; 0 when taken. */
static int
shot(const char *output, const char *name, char *path, size_t len)
{
	if ((size_t)snprintf(path, len, "%s/%s.ppm", work, name) >= len)
		return (-1);
	return (run((const char *[]){ "grim", "-t", "ppm", "-o", output, path,
	    NULL }));
}

/* ppm_region's verdict: 0 in [lo, hi] %, 1 outside, 2 an error. */
static int
region(const char *path, const char *color, int x0, int y0, int x1, int y1,
    const char *lo, const char *hi)
{
	char	a[4][16];

	(void)snprintf(a[0], sizeof(a[0]), "%d", x0);
	(void)snprintf(a[1], sizeof(a[1]), "%d", y0);
	(void)snprintf(a[2], sizeof(a[2]), "%d", x1);
	(void)snprintf(a[3], sizeof(a[3]), "%d", y1);
	if (color == NULL)
		return (run((const char *[]){ ppm, path, a[0], a[1], a[2], a[3],
		    lo, hi, NULL }));
	return (run((const char *[]){ ppm, "-c", color, path, a[0], a[1],
	    a[2], a[3], lo, hi, NULL }));
}

/* Some of color in the region: text on the band's interior. */
static int
some(const char *path, const char *color, int x0, int y0, int x1, int y1)
{
	return (region(path, color, x0, y0, x1, y1, "1", "60") == 0);
}

/*
 * None of color in the region (NULL: nothing but black): under 0.01%, and
 * said so, not an error.
 */
static int
none(const char *path, const char *color, int x0, int y0, int x1, int y1)
{
	return (region(path, color, x0, y0, x1, y1, "0.01", "100") == 1);
}

/* Any of color in the region at all: the band is up. */
static int
any(const char *path, const char *color, int x0, int y0, int x1, int y1)
{
	return (region(path, color, x0, y0, x1, y1, "0.01", "100") == 0);
}

/*
 * The pointer to x y on the first output, pinned to its corner first; 0
 * when wlrctl took both moves.
 */
static int
point(int x, int y)
{
	char	xs[16], ys[16];

	(void)snprintf(xs, sizeof(xs), "%d", x);
	(void)snprintf(ys, sizeof(ys), "%d", y);
	if (run((const char *[]){ "wlrctl", "pointer", "move", "-5000",
	    "-5000", NULL }) != 0)
		return (-1);
	return (run((const char *[]){ "wlrctl", "pointer", "move", xs, ys,
	    NULL }));
}

/* A client's left click; 0 when wlrctl took it. */
static int
click(void)
{
	return (run((const char *[]){ "wlrctl", "pointer", "click", "left",
	    NULL }));
}

/* swm-wl on conf, its log into log: headless, two outputs. */
static void
start(const char *conf, const char *log, int root)
{
	int	fd;

	if ((wm = fork()) != 0)
		return;
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
	if ((fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
	    0644)) == -1)
		_exit(127);
	(void)dup2(fd, STDOUT_FILENO);
	(void)dup2(fd, STDERR_FILENO);
	if (fd > STDERR_FILENO)
		(void)close(fd);
	(void)setenv("HOME", root ? "/" : work, 1);
	(void)setenv("WLR_BACKENDS", "headless", 1);
	(void)setenv("WLR_RENDERER", "pixman", 1);
	(void)setenv("WLR_HEADLESS_OUTPUTS", "2", 1);
	(void)setenv("XDG_RUNTIME_DIR", rundir, 1);
	(void)unsetenv("WAYLAND_DISPLAY");
	(void)unsetenv("DISPLAY");
	(void)unsetenv("LD_PRELOAD");
	execl(swm, swm, "-f", conf, (char *)NULL);
	_exit(127);
}

static void
stop(void)
{
	int	i;

	if (wm <= 0)
		return;
	(void)kill(wm, SIGTERM);
	for (i = 0; i < 100 && alive(); i++)
		tenth();
	if (alive()) {
		(void)kill(wm, SIGKILL);
		(void)waitpid(wm, NULL, 0);
	}
	wm = -1;
}

static int
write_file(const char *path, const char *text)
{
	FILE	*f;
	int	 fd, rc;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
	    0644)) == -1)
		return (-1);
	if ((f = fdopen(fd, "w")) == NULL) {
		(void)close(fd);
		return (-1);
	}
	rc = fputs(text, f) == EOF ? -1 : 0;
	return (fclose(f) != 0 ? -1 : rc);
}

/* The band's interior: under its top border, over its five lines. */
#define IN	40, 20, 1240, 200
/* The band's strip, the top of the output. */
#define STRIP	0, 0, 1280, 220

static const char	layer_conf[] =
    "modkey\t\t\t= Mod1\n"
    "session_default\t\t= host\n"
    "bar_font\t\t= Terminus:style=Bold:pixelsize=20\n"
    "wayland_output_width\t= 1280\n"
    "wayland_output_height\t= 800\n";

/*
 * The seat given back goes first to a layer surface that holds the
 * keyboard exclusively (layer_give_keyboard): a launcher up over a
 * window when the lock comes has the keyboard again when it goes, and
 * the window under it does not.  The lock stands in for a band, which a
 * client cannot continue; both give the seat back the same way.
 */
static void
layer_legs(void)
{
	char	conf[PATH_MAX + 16], log[PATH_MAX + 16];
	char	win[PATH_MAX + 16], lay[PATH_MAX + 16], out[PATH_MAX + 16];
	pid_t	cw, cl, lk, kb;
	int	lf, wf;

	(void)snprintf(conf, sizeof(conf), "%s/y.conf", work);
	(void)snprintf(log, sizeof(log), "%s/y.log", work);
	(void)snprintf(win, sizeof(win), "%s/ywin.out", work);
	(void)snprintf(lay, sizeof(lay), "%s/ylay.out", work);
	(void)snprintf(out, sizeof(out), "%s/ylock.out", work);
	if (write_file(conf, layer_conf) != 0)
		skip("cannot write the config");
	start(conf, log, 0);
	check(display(log) == 0, "the compositor starts, for the launcher");
	/* Headless has no keyboard until a client makes one: this one lasts. */
	kb = spawn((const char *[]){ "wtype", "-s", "20000", NULL }, NULL);
	cw = spawn((const char *[]){ tc, "-t", "underwin", "-d", "30000",
	    NULL }, win);
	check(seen(win, "^FOCUS_IN$", 0), "a window has the keyboard");
	cl = spawn((const char *[]){ tc, "-l", "3", "-t", "launcher", "-d",
	    "30000", NULL }, lay);
	check(seen(lay, "^FOCUS_IN$", 0),
	    "a launcher (an exclusive layer surface) takes it");
	lf = lines(lay, "^FOCUS_IN$");
	wf = lines(win, "^FOCUS_IN$");
	lk = spawn((const char *[]){ lc, "-u", "-d", "3000", NULL }, out);
	check(seen(out, "^LOCKED$", 0) && seen(out, "^UNLOCKED$", 0) &&
	    seen(lay, "^FOCUS_IN$", lf) && lines(win, "^FOCUS_IN$") == wf,
	    "the lock gone, the launcher has the keyboard again, not the "
	    "window under it");
	reap(lk);
	reap(cl);
	reap(kb);
	reap(cw);
	stop();
}

/*
 * The band's config.  It starts on the host session alone: work, which
 * cannot start as a user, would raise its boot alert (#02030001) and bring
 * the band at once.  WORK, read again with MOD+q before the spawn, adds
 * it: a reload starts no session, so the spawn into it is refused and its
 * alert is the band's first.
 */
static const char	user_conf[] =
    "modkey\t\t\t= Mod1\n"
    "bar_font\t\t= Terminus:style=Bold:pixelsize=20\n"
    "wayland_output_width\t= 1280\n"
    "wayland_output_height\t= 800\n";
#define WORK								\
    "session_default\t\t= work\n"					\
    "session_isolation[work]\t= container\n"				\
    "session_daemon[work]\t= /nonexistent/scrotwmd\n"			\
    "session_uid[work]\t= 500001\n"

#define REFUSED	"alert #03010002\\.00000001 work: .* "

static void
user_legs(void)
{
	char	conf[PATH_MAX + 16], log[PATH_MAX + 16], p[PATH_MAX + 32];
	char	out[PATH_MAX + 16], win[PATH_MAX + 16];
	char	more[sizeof(user_conf) + sizeof(WORK)];
	pid_t	lk, cw, mh;
	int	i, on = 0, off = 0, bleed = 0, text = 0, b, c, k, l, w;

	(void)snprintf(conf, sizeof(conf), "%s/a.conf", work);
	(void)snprintf(log, sizeof(log), "%s/a.log", work);
	(void)snprintf(win, sizeof(win), "%s/win.out", work);
	(void)snprintf(more, sizeof(more), "%s"
	    "session_default\t\t= host\n", user_conf);
	if (write_file(conf, more) != 0)
		skip("cannot write the config");
	start(conf, log, 0);
	check(display(log) == 0,
	    "the compositor starts, headless, two outputs");
	/* No words: the strip is amber only while the border is lit. */
	if (lines(log, "no usable font") != 0)
		skip("no usable font here: the band would have no words");

	check(shot("HEADLESS-1", "base", p, sizeof(p)) == 0 &&
	    none(p, AMBER, STRIP),
	    "before an alert, no amber on the band's strip");

	/* A window under the band, its own words its witness. */
	cw = spawn((const char *[]){ tc, "-t", "guruwin", "-d", "60000",
	    NULL }, win);
	check(seen(win, "^MAPPED$", 0),
	    "a window maps, under the band's strip");

	/*
	 * A workspace key past workspace_limit (10 here) is refused and
	 * said, the number row both ways, and the window keeps its focus.
	 */
	w = lines(win, "^FOCUS_OUT$");
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "ctrl", "-k",
	    "1", "-m", "ctrl", "-m", "alt", NULL }) == 0 &&
	    seen(log, "workspace 11 is past workspace_limit \\(10\\): "
	    "refused", 0) &&
	    run((const char *[]){ "wtype", "-M", "alt", "-M", "ctrl", "-M",
	    "shift", "-k", "1", "-m", "shift", "-m", "ctrl", "-m", "alt",
	    NULL }) == 0 &&
	    seen(log, "workspace 11 is past workspace_limit \\(10\\): "
	    "refused", 1) && lines(win, "^FOCUS_OUT$") == w,
	    "a workspace key past workspace_limit is refused and said");

	(void)snprintf(more, sizeof(more), "%s" WORK, user_conf);
	check(write_file(conf, more) == 0 &&
	    run((const char *[]){ "wtype", "-M", "alt", "-k", "q", "-m",
	    "alt", NULL }) == 0 && seen(log, "reloading config", 0) &&
	    lines(log, "session work: launch") == 0,
	    "MOD+q reads work in, and starts no session");

	/* The pointer held still where the band will come. */
	check(point(640, 60) == 0 && seen(win, "^PTR enter ", 0),
	    "the pointer rests on the window, where the band will be");
	l = lines(win, "^PTR leave$");

	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "shift", "-k",
	    "Return", "-m", "shift", "-m", "alt", NULL }) == 0 &&
	    seen(log, REFUSED "raised", 0),
	    "a refused spawn raises its alert");
	check(seen(win, "^PTR leave$", l),
	    "the band come under the still pointer takes it from the window");

	/* Shots until the border was seen on and off; each takes its time. */
	for (i = 0; i < BLINK_SHOTS && (on == 0 || off == 0); i++) {
		if (shot("HEADLESS-1", "blink", p, sizeof(p)) != 0)
			continue;
		if (some(p, AMBER, IN))
			text++;
		if (region(p, AMBER, 0, 0, 1280, 4, "90", "100") == 0)
			on++;
		else if (none(p, AMBER, 0, 0, 1280, 4)) {
			off++;
			/* Off is black, never gone: the bar is under it. */
			if (!none(p, NULL, 0, 0, 1280, 4))
				bleed++;
		}
	}
	check(text > 0 && text == on + off,
	    "the band's interior carries amber text in every shot");
	check(on > 0 && off > 0, "its border blinks, seen on and off");
	check(off > 0 && bleed == 0,
	    "blinked off, its border is black: the bar under it never shows");

	check(shot("HEADLESS-2", "two", p, sizeof(p)) == 0 &&
	    any(p, AMBER, STRIP), "the second output has its band too");

	/*
	 * The band is dom0's frame (doc/design-gfx-all-vm.md, decision
	 * 7): below its strip the output is black, the window under it not
	 * drawn, and a click there is the band's.  wlrctl's round trip
	 * fences the click: the shot is after it.  What reached the window
	 * is read once its CLOSED fences it, below.
	 */
	b = lines(win, "^PTR button ");
	c = lines(win, "^CONFIGURED ");
	k = lines(win, "^(KEY|MODS) ");
	check(point(640, 600) == 0 && click() == 0 &&
	    shot("HEADLESS-1", "below", p, sizeof(p)) == 0 &&
	    any(p, AMBER, STRIP) && none(p, NULL, 0, 300, 1280, 800) &&
	    lines(log, "dismissed") == 0,
	    "below the band the output is black, and a click there leaves "
	    "the band");

	check(point(640, 60) == 0 && click() == 0 &&
	    lines(log, "dismissed") == 0 &&
	    shot("HEADLESS-1", "on", p, sizeof(p)) == 0 &&
	    any(p, AMBER, STRIP),
	    "a client's click on the band does not continue it");

	/*
	 * The band has the keyboard, as a dead end does: the window lost
	 * it when the band came, and a client's keys reach neither the
	 * window nor a binding, and continue nothing -- its Esc included;
	 * a real keyboard's Esc continues it (not reached headless).
	 */
	check(seen(win, "^FOCUS_OUT$", w), "the band takes the keyboard from "
	    "the window");
	check(run((const char *[]){ "wtype", "-k", "Escape", "-M", "alt",
	    "-k", "q", "-m", "alt", NULL }) == 0 &&
	    lines(log, "dismissed") == 0 &&
	    lines(log, "reloading config") == 1 &&
	    shot("HEADLESS-1", "keys", p, sizeof(p)) == 0 &&
	    any(p, AMBER, STRIP),
	    "a client's Esc and Mod+q run no binding, and do not continue "
	    "the band");

	/*
	 * Nor a button binding: Mod+Button1 is move, which floats the
	 * focused window, and a window floated is configured anew.
	 */
	mh = spawn((const char *[]){ "wtype", "-M", "alt", "-s", "3000", "-m",
	    "alt", NULL }, NULL);
	check(point(640, 600) == 0 && click() == 0 &&
	    lines(log, "dismissed") == 0,
	    "Mod held and a click below the band: the band stays");
	reap(mh);

	/*
	 * The close comes after all of the above on the window's own
	 * socket: once it says CLOSED, nothing sent before is left.
	 */
	check(run((const char *[]){ "wlrctl", "toplevel", "close",
	    "title:guruwin", NULL }) == 0 && seen(win, "^CLOSED$", 0) &&
	    lines(win, "^PTR button ") == b &&
	    lines(win, "^(KEY|MODS) ") == k &&
	    lines(win, "^CONFIGURED ") == c,
	    "no click, key or binding under the band reached the window");
	reap(cw);

	/*
	 * The lock: its covers hide whatever is under them, so the pixels
	 * prove only that nothing of the band shows over it (the band's
	 * tree disabled under it is untested).
	 */
	(void)snprintf(out, sizeof(out), "%s/lock.out", work);
	lk = spawn((const char *[]){ lc, "-u", "-d", "8000", NULL }, out);
	check(seen(out, "^LOCKED$", 0) &&
	    seen(log, "guru: 1 alert waits under the lock", 0) &&
	    shot("HEADLESS-1", "locked", p, sizeof(p)) == 0 &&
	    none(p, AMBER, STRIP),
	    "nothing of the band shows over the lock, and the count is said");
	check(seen(out, "^UNLOCKED$", 0) &&
	    shot("HEADLESS-1", "unlocked", p, sizeof(p)) == 0 &&
	    any(p, AMBER, STRIP), "the lock gone, the band is back");
	reap(lk);

	/* Its keys are the band's, so the reload is SIGHUP's. */
	check(wm > 0 && kill(wm, SIGHUP) == 0 &&
	    seen(log, "reloading config", 0) &&
	    shot("HEADLESS-1", "reload", p, sizeof(p)) == 0 &&
	    any(p, AMBER, STRIP) && lines(log, "dismissed") == 0,
	    "a reload keeps the alert that waits");
	stop();
	layer_legs();
}

/* The pid in the last "session live: launched (pid N" line; -1 none. */
static pid_t
live_pid(const char *log)
{
	FILE	*f;
	char	 line[512], *p;
	long	 n;
	pid_t	 pid = -1;

	if ((f = fopen(log, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if ((p = strstr(line, "session live: launched (pid ")) != NULL &&
		    (n = strtol(p + 28, NULL, 10)) > 1)
			pid = (pid_t)n;
	(void)fclose(f);
	return (pid);
}

/*
 * A session that is down starts again on the next spawn into it, the
 * boot's way: a none session running the real scrotwmd, its daemon killed
 * (the test's own child's child), is gone; the spawn's key starts it again
 * and the program lands, with no alert -- where the alert used to be the only
 * answer until a reboot.
 */
static void
relaunch_legs(void)
{
	char	conf[PATH_MAX + 16], log[PATH_MAX + 16];
	char	text[4 * PATH_MAX], d[PATH_MAX], t[PATH_MAX];
	pid_t	pid;

	/* A session's daemon is an absolute path (no PATH search). */
	if (realpath(smd, d) == NULL || realpath(tc, t) == NULL)
		skip("no scrotwmd beside the build's swm-wl (make scrotwmd)");
	(void)snprintf(conf, sizeof(conf), "%s/l.conf", work);
	(void)snprintf(log, sizeof(log), "%s/l.log", work);
	(void)snprintf(text, sizeof(text),
	    "modkey\t\t\t= Mod1\n"
	    "session_default\t\t= live\n"
	    "session_isolation[live]\t= none\n"
	    "session_daemon[live]\t= %s\n"
	    "program[term]\t\t= %s -t relaunched -d 30000\n"
	    "bar_font\t\t= Terminus:style=Bold:pixelsize=20\n"
	    "wayland_output_width\t= 1280\n"
	    "wayland_output_height\t= 800\n", d, t);
	if (write_file(conf, text) != 0)
		skip("cannot write the config");
	start(conf, log, 0);
	check(display(log) == 0 && seen(log, "session live: launched", 0),
	    "the compositor starts, and session live with it");
	pid = live_pid(log);
	check(pid > 1 && kill(pid, SIGKILL) == 0 &&
	    seen(log, "session live: .*session gone", 0),
	    "its daemon killed, session live is gone");
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "shift", "-k",
	    "Return", "-m", "shift", "-m", "alt", NULL }) == 0 &&
	    seen(log, "session live is down; starting it again", 0) &&
	    seen(log, "session live: launched", 1) &&
	    seen(log, "session live: surface [0-9]+ created", 0) &&
	    lines(log, "alert #03010002") == 0,
	    "the next spawn into it starts it again, and its program maps; "
	    "no alert");

	/*
	 * A reload that changes its isolation: down again, the session is
	 * not the one the boot launched, and the spawn fails closed.
	 */
	(void)snprintf(text, sizeof(text),
	    "modkey\t\t\t= Mod1\n"
	    "session_default\t\t= live\n"
	    "session_isolation[live]\t= container\n"
	    "session_uid[live]\t= 500001\n"
	    "session_daemon[live]\t= %s\n"
	    "program[term]\t\t= %s -t relaunched -d 30000\n"
	    "bar_font\t\t= Terminus:style=Bold:pixelsize=20\n"
	    "wayland_output_width\t= 1280\n"
	    "wayland_output_height\t= 800\n", d, t);
	pid = live_pid(log);
	check(write_file(conf, text) == 0 && wm > 0 &&
	    kill(wm, SIGHUP) == 0 &&
	    seen(log, "reloading config", 0) && pid > 1 &&
	    kill(pid, SIGKILL) == 0 &&
	    seen(log, "session live: .*session gone", 1),
	    "reloaded as a container, its daemon killed, it is gone again");
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "shift", "-k",
	    "Return", "-m", "shift", "-m", "alt", NULL }) == 0 &&
	    seen(log, "session live is down, and not as the boot launched", 0) &&
	    seen(log, "alert #03010002", 0) &&
	    lines(log, "session live is down; starting it again") == 1,
	    "a session a reload changed does not start again; the spawn is "
	    "refused");
	stop();
}

static const char	root_conf[] =
    "modkey\t\t\t= Mod1\n"
    "session_default\t\t= host\n"
    "bar_at_bottom\t\t= 1\n"
    "bar_font\t\t= Terminus:style=Bold:pixelsize=20\n"
    "wayland_output_width\t= 1280\n"
    "wayland_output_height\t= 800\n";

#define SWM_LINE	"/dev/null /swmdata ext4 defaults\n"
#define SRV_LINE	"/dev/null /srv/guruband ext4 defaults\n"
#define OK_LINE		"/dev/null /srv/guruok ext4 defaults\n"

#define DEADEND	"#81010004\\.FFFFFFFF"
#define DISK	"#01020001\\.FFFFFFFF"

/* The test's own tmpfs: nothing set-id, no device, nothing run from it. */
#define TMPFS	(MS_NOSUID | MS_NODEV | MS_NOEXEC)

/*
 * The test's own mounts: private, a tmpfs /run holding the overlay's
 * layers (root's alone), /etc as that overlay, and a tmpfs /srv with
 * guruok mounted in it when /srv exists (the host is never written:
 * no mount point is made on it).  With /srv, 1; without, 0; -1 failed.
 */
static int
namespace(void)
{
	char	opt[256];
	int	srv;

	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", "/run", "tmpfs", TMPFS, "mode=0755") != 0)
		return (-1);
	in_ns = 1;
	(void)snprintf(opt, sizeof(opt), "lowerdir=/etc,upperdir=%s,"
	    "workdir=%s", "/run/guru-etc-up", "/run/guru-etc-work");
	if (mkdir("/run/guru-etc-up", 0755) != 0 ||
	    mkdir("/run/guru-etc-work", 0700) != 0 ||
	    mount("overlay", "/etc", "overlay", 0, opt) != 0)
		return (-1);
	if (mkdir("/etc/scrotwmos", 0755) != 0 && errno != EEXIST)
		return (-1);
	(void)umount2("/swmdata", MNT_DETACH);	/* a host that has one */
	srv = access("/srv", F_OK) == 0;
	if (srv && (mount("tmpfs", "/srv", "tmpfs", TMPFS, "mode=0755") != 0 ||
	    mkdir("/srv/guruok", 0755) != 0 ||
	    mkdir("/srv/guruband", 0755) != 0 ||
	    mount("tmpfs", "/srv/guruok", "tmpfs", TMPFS, NULL) != 0))
		return (-1);
	return (srv);
}

/* Start as root on fstab and text; 0 when the compositor serves. */
static int
root_start(const char *fstab, const char *text, const char *name, char *log,
    size_t len)
{
	char	conf[PATH_MAX + 16];

	stop();
	(void)snprintf(conf, sizeof(conf), "%s/r.conf", work);
	(void)snprintf(log, len, "%s/%s.log", work, name);
	if (write_file("/etc/scrotwmos/dom0.fstab", fstab) != 0 ||
	    write_file(conf, text) != 0)
		return (-1);
	start(conf, log, 1);
	return (display(log));
}

/*
 * As root from sudo (-r, -P): root's work, which the user may pass
 * through and not read; the user's is the runtime dir alone, for its
 * socket; then the test's mounts.  namespace()'s 1 or 0.
 */
static int
root_setup(void)
{
	const char	*uid = getenv("SUDO_UID");
	char		*end = NULL;
	unsigned long	 u = 0;
	int		 srv;

	if (geteuid() != 0)
		skip("-r and -P need root");
	errno = 0;
	if (uid != NULL && uid[0] != '\0')
		u = strtoul(uid, &end, 10);
	if (u == 0 || errno != 0 || end == NULL || *end != '\0' ||
	    u >= UINT32_MAX)
		skip("-r and -P need sudo from a user: the compositor drops "
		    "to it");
	(void)snprintf(rundir, sizeof(rundir), "%s/run", work);
	if (chmod(work, 0711) != 0 || mkdir(rundir, 0700) != 0 ||
	    chown(rundir, (uid_t)u, (gid_t)-1) != 0)
		skip("cannot give the runtime dir to the user");
	if ((srv = namespace()) < 0)
		skip("no mount namespace, tmpfs /run or overlay /etc");
	return (srv);
}

static void
root_legs(void)
{
	char		 log[PATH_MAX + 16], p[PATH_MAX + 32];
	char		 win[PATH_MAX + 16];
	pid_t		 cp;
	int		 i, up = 0, srv;

	srv = root_setup();
	check(root_start(SWM_LINE SRV_LINE OK_LINE SWM_LINE, root_conf, "r",
	    log, sizeof(log)) == 0,
	    "the compositor starts as root, with the test's dom0.fstab");
	if (lines(log, "no usable font") != 0)
		skip("no usable font here: the band would have no words");
	check(seen(log, "monitor: dead end " DEADEND " sent", 0) &&
	    seen(log, "one went already", 0) &&
	    lines(log, "monitor: dead end .* sent") == 1,
	    "the monitor sends swmdata's dead end once, on the sync channel");
	check(seen(log, "alert " DEADEND " \\.: .* raised", 0),
	    "the compositor raises it");
	check(seen(log, "alert " DISK " \\.: .* raised", 0),
	    "and the /srv line not mounted, on the async channel");
	if (srv)
		check(lines(log, "monitor: /srv/guruok is not mounted") == 0 &&
		    lines(log, "monitor: /srv/guruband is not mounted") == 1,
		    "a line that is mounted is not raised");
	else
		printf("  SKIP: no /srv here: a mounted line\n");
	check(shot("HEADLESS-1", "dead", p, sizeof(p)) == 0 &&
	    some(p, RED, IN) && none(p, NULL, 0, 300, 1280, 800),
	    "the dead end is red, over a black output, its bar too");

	/*
	 * A window that maps under it is not given the seat: wlrctl finds
	 * it (0) but not active (1, no match, never a crash), and it never
	 * hears it has the keyboard.
	 */
	(void)snprintf(win, sizeof(win), "%s/rwin.out", work);
	cp = spawn((const char *[]){ tc, "-t", "guruwin", "-d", "30000",
	    NULL }, win);
	for (i = 0; i < WAIT_TENTHS && !up; i++, tenth())
		up = run((const char *[]){ "wlrctl", "toplevel", "find",
		    "title:guruwin", NULL }) == 0;
	check(up && run((const char *[]){ "wlrctl", "toplevel", "find",
	    "title:guruwin", "state:active", NULL }) == 1 &&
	    lines(win, "^(FOCUS_IN|ACTIVATED)$") == 0,
	    "a window that maps under the dead end is not focused");

	/* A client's keys and click: its binding not run, nothing continued. */
	check(run((const char *[]){ "wtype", "-M", "alt", "-k", "q", "-m",
	    "alt", NULL }) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    point(640, 600) == 0 && click() == 0 &&
	    lines(log, "reloading config") == 0 &&
	    lines(log, "dismissed") == 0 &&
	    lines(win, "^(KEY|PTR) ") == 0 &&
	    shot("HEADLESS-1", "still", p, sizeof(p)) == 0 &&
	    some(p, RED, IN),
	    "a client's binding, Enter and click do nothing to it");
	reap(cp);

	/*
	 * Each channel's burst draws by itself.  Amber, the band is over a
	 * black output too, and has the keyboard as the dead end does: a
	 * window that maps is not focused, and a client's click below the
	 * band, its key and its binding reach nothing.  The window's CLOSED
	 * fences what was sent to it.
	 */
	check(root_start(SRV_LINE, root_conf, "srv", log, sizeof(log)) == 0 &&
	    seen(log, "alert " DISK " \\.: .* raised", 0) &&
	    shot("HEADLESS-1", "srv", p, sizeof(p)) == 0 &&
	    some(p, AMBER, IN) && none(p, NULL, 0, 300, 1280, 800),
	    "the async channel alone: the band drawn, amber, over black");
	(void)snprintf(win, sizeof(win), "%s/rwin2.out", work);
	cp = spawn((const char *[]){ tc, "-t", "guruwin", "-d", "30000",
	    NULL }, win);
	for (i = 0, up = 0; i < WAIT_TENTHS && !up; i++, tenth())
		up = run((const char *[]){ "wlrctl", "toplevel", "find",
		    "title:guruwin", NULL }) == 0;
	check(up && run((const char *[]){ "wlrctl", "toplevel", "find",
	    "title:guruwin", "state:active", NULL }) == 1 &&
	    lines(win, "^(FOCUS_IN|ACTIVATED)$") == 0,
	    "a window that maps under the amber band is not focused");
	check(point(640, 600) == 0 && click() == 0 &&
	    run((const char *[]){ "wtype", "-k", "Return", "-M", "alt", "-k",
	    "q", "-m", "alt", NULL }) == 0 &&
	    run((const char *[]){ "wlrctl", "toplevel", "close",
	    "title:guruwin", NULL }) == 0 && seen(win, "^CLOSED$", 0) &&
	    lines(win, "^(PTR button|KEY) ") == 0 &&
	    lines(log, "reloading config") == 0,
	    "a client's click below it, its key and its binding reach "
	    "nothing");
	reap(cp);

	/* With no band: the controls of every leg above. */
	check(root_start("", root_conf, "none", log, sizeof(log)) == 0,
	    "the compositor starts with nothing to raise");
	(void)snprintf(win, sizeof(win), "%s/rwin3.out", work);
	cp = spawn((const char *[]){ tc, "-t", "guruwin", "-d", "30000",
	    NULL }, win);
	check(seen(win, "^FOCUS_IN$", 0) &&
	    run((const char *[]){ "wlrctl", "toplevel", "find",
	    "title:guruwin", "state:active", NULL }) == 0,
	    "with no band, the window that maps is focused");
	check(point(640, 600) == 0 && click() == 0 &&
	    seen(win, "^PTR button 272 pressed$", 0) &&
	    run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(win, "^KEY [0-9]+ pressed$", 0),
	    "and a client's click and key reach it: the witness's control");
	check(run((const char *[]){ "wtype", "-M", "alt", "-k", "q", "-m",
	    "alt", NULL }) == 0 && seen(log, "reloading config", 0),
	    "and a client's binding runs");
	reap(cp);
	check(root_start(SWM_LINE, root_conf, "swm", log, sizeof(log)) == 0 &&
	    seen(log, "alert " DEADEND " \\.: .* raised", 0) &&
	    shot("HEADLESS-1", "swm", p, sizeof(p)) == 0 &&
	    some(p, RED, IN),
	    "the sync channel alone: the band drawn, red");
	stop();
}

/*
 * The panels' config: work cannot start as a user, so the boot raises its
 * alert (#02030001); guru_grab off, the band takes no key from a panel.
 */
static const char	panel_conf[] =
    "modkey\t\t\t= Mod1\n"
    "session_default\t\t= host\n"
    "workspace_limit\t\t= 22\n"
    "session_isolation[work]\t= container\n"
    "session_daemon[work]\t= /nonexistent/scrotwmd\n"
    "session_uid[work]\t= 500001\n"
    "workspace_session[2]\t= work\n"
    "guru_grab\t\t= 0\n"
    "bar_font\t\t= Terminus:style=Bold:pixelsize=20\n"
    "wayland_output_width\t= 1280\n"
    "wayland_output_height\t= 800\n";

/*
 * Shots of both outputs as work/name-1.ppm and -2: 1 when either shows
 * the panels' green, 0 when neither does, -1 when a shot failed.  The
 * panel is drawn on the focused output, whichever that is.
 */
static int
green(const char *name)
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[PATH_MAX + 32], n[64];
	int			 i, g = 0;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p, sizeof(p)) != 0)
			return (-1);
		if (some(p, GREEN, 0, 0, 1280, 800))
			g = 1;
	}
	return (g);
}

/*
 * Whether either output's shot shows color in the box x0,y0..x1,y1: 1,
 * 0, or -1 when a shot failed.
 */
static int
cells_in(const char *name, const char *color, int x0, int y0, int x1,
    int y1)
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[PATH_MAX + 32], n[64];
	int			 i, g = 0;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p, sizeof(p)) != 0)
			return (-1);
		if (any(p, color, x0, y0, x1, y1))
			g = 1;
	}
	return (g);
}

/* The panels' green in the box: a graph's bars. */
static int
cells(const char *name, int x0, int y0, int x1, int y1)
{
	return (cells_in(name, GREEN, x0, y0, x1, y1));
}

/*
 * F8's graphs at 1280x800 (k = 1), all from column 53, x 530, a body
 * line i on row 4 + i: the cpu's, line 2, row 6, bars three quarters of
 * a row high on a base at y 137; the box x 550..1090, y 122..138 holds
 * bars and no words.  The memory's bar, line 6, row 10: y 205..215; its
 * first cells hold the used part of any machine.
 */
#define F8_CPU_CELLS	550, 122, 1090, 138
#define F8_MEM_CELLS	531, 206, 540, 214
/*
 * Its cores' bars, line 3, row 7: a base at y 157, a bar or a tick a core
 * above it, the box x 531..1099, y 142..158, no words.  The sensors' first
 * row, under the head (f8_sens_row, mon 1 with a monitor): drawn a hwmon
 * or none.
 */
#define F8_CORE_CELLS	531, 142, 1099, 158
#define F8_SENS_Y0(mon)	(f8_sens_row(mon) * 20 + 2)
#define F8_SENS_Y1(mon)	(f8_sens_row(mon) * 20 + 18)
#define F8_SENS(mon)	F8_SENS_Y0(mon), F8_SENS_Y1(mon)
#define F8_TEXT_COL	3	/* a line's first cell: its text's column 0 */
/* A status line's value: wl_fscreen.h's PANEL_STATUS_COL. */
#define STATUS_COL	18

/* A sysfs file's first line, its newline cut, into buf ("" for none). */
static void
sys_line(const char *path, char *buf, size_t len)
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

/*
 * The row of F8's first sensor line on this host: under its head, 10
 * lines, 13 with a system battery as monitor_power finds one; body line
 * i on row 4 + i, the head's last blank.  The battery comes from the
 * monitor (SENSOR_STATUS): with none, mon 0, no battery's lines.
 */
static int
f8_sens_row(int mon)
{
	char		 path[PATH_MAX], v[32];
	struct dirent	*de;
	DIR		*d;
	int		 n = 10, pct;

	if (!mon || (d = opendir("/sys/class/power_supply")) == NULL)
		return (4 + n + 1);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/type", de->d_name);
		sys_line(path, v, sizeof(v));
		if (strcmp(v, "Battery") != 0)
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/scope", de->d_name);
		sys_line(path, v, sizeof(v));
		if (strcmp(v, "Device") == 0)
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/class/power_supply/%s/capacity", de->d_name);
		sys_line(path, v, sizeof(v));
		if (sscanf(v, "%d", &pct) != 1 || pct < 0 || pct > 100)
			continue;
		n = 13;
		break;
	}
	(void)closedir(d);
	return (4 + n + 1);
}

/*
 * The length, in cells, of F8's first sensor row on this host, from the
 * monitor's pass as monitor_sensors takes it: the first hwmon in number
 * order with a reading, "> sensors      ", its name in 13, then each kind
 * it has (fan, temp, in, curr, power, its own files else its device's),
 * "word" for the first and "  word" after, each reading as wl_f8.c writes
 * it ("-" for none), and " unit"; a suspended device's hwmon "asleep"
 * alone.  The row for no reading at all, "  sensors      none", is 19.
 */
static int
sensor_row_len(void)
{
	static const char	*kind[] = { "fan", "temp", "in", "curr",
				    "power" };
	static const char	*word[] = { "fan", "temperature", "voltage",
				    "current", "power" };
	static const char	*unit[] = { "rpm", "C", "V", "A", "W" };
	static const int	 div[] = { 1, 1000, 1000, 1000, 1000000 };
	static const int	 dec[] = { 1, 1, 100, 100, 10 };
	char			 path[160], pm[16], v[32];
	const char		*sub;
	long long		 x, a;
	int			 h, k, c, n, m, head, len, own, asleep;

	for (h = 0; h < 64; h++) {
		(void)snprintf(path, sizeof(path),
		    "/sys/class/hwmon/hwmon%d/device/power/runtime_status", h);
		sys_line(path, pm, sizeof(pm));
		asleep = strcmp(pm, "suspended") == 0;
		/* "> sensors" to its value, the name's 13 */
		head = STATUS_COL + 13;
		len = head;
		for (k = 0, n = 0; k < 5; k++) {
			own = 0;
			for (c = 0; c < 32 && !own; c++) {
				(void)snprintf(path, sizeof(path),
				    "/sys/class/hwmon/hwmon%d/%s%d_input", h,
				    kind[k], c);
				own = access(path, F_OK) == 0;
			}
			sub = own ? "" : "/device";
			for (c = 0, m = 0; c < 32; c++) {
				(void)snprintf(path, sizeof(path),
				    "/sys/class/hwmon/hwmon%d%s/%s%d_input", h,
				    sub, kind[k], c);
				if (access(path, F_OK) != 0)
					continue;
				if (m++ == 0)
					len += (n == 0 ? 0 : 2) +
					    (int)strlen(word[k]);
				n++;
				sys_line(path, v, sizeof(v));
				if (sscanf(v, "%lld", &x) != 1 ||
				    (k == 1 && x < -253150)) {
					len += 2;	/* " -" */
					continue;
				}
				a = x < 0 ? -x : x;
				a = (a * dec[k] + div[k] / 2) / div[k];
				(void)snprintf(v, sizeof(v), "%s%lld%s",
				    x < 0 ? "-" : "", a / dec[k],
				    dec[k] == 1 ? "" : dec[k] == 100 ?
				    ".00" : ".0");
				len += 1 + (int)strlen(v);
			}
			if (m > 0)
				len += 1 + (int)strlen(unit[k]);
		}
		if (n > 0)
			return (asleep ? head + 6 : len);	/* "asleep" */
	}
	return (19);
}

/*
 * The length, in cells, of F7's USB row row (0 the first) on this host,
 * 0 for none: its device in the directory's order, not an interface,
 * not a hub (the test boxes' are authorized: none waiting; six at
 * most).  36 cells to the class: the drill mark and a space, the port
 * in 12, a space, the id in 9 and the state in 8, two spaces after
 * each (wl_f7.c's f7_usb_row); then the class in f7_class's words
 * ("unknown" for a class it has none for), or for class 00 or ef its
 * interfaces' classes, every configuration's, each once, four at most,
 * joined by ", ", then ", more" past four; "unknown" when none is
 * read.
 */
static int
usb_line_len(int row)
{
	static const char	*word[] = { "01audio", "02communications",
				    "03human interface", "05physical",
				    "06image", "07printer", "08mass storage",
				    "09hub", "0acdc data", "0bsmart card",
				    "0dcontent security", "0evideo",
				    "0fhealthcare", "10audio/video",
				    "11billboard", "12usb-c bridge",
				    "13bulk display", "3ci3c", "dcdiagnostic",
				    "e0wireless", "efmiscellaneous",
				    "feapplication", "ffvendor's own" };
	unsigned char		 db[4096];
	char			 path[PATH_MAX], v[16];
	struct dirent		*de;
	DIR			*d;
	FILE			*f;
	size_t			 dn, o, w;
	unsigned int		 cls[4];
	int			 i, k, n = 0, len = 36, more = 0;

	if ((d = opendir("/sys/bus/usb/devices")) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		if (strchr(de->d_name, '-') == NULL ||
		    strchr(de->d_name, ':') != NULL)
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/usb/devices/%s/bDeviceClass", de->d_name);
		sys_line(path, v, sizeof(v));
		if (v[0] != '\0' && strtoul(v, NULL, 16) != 0x09 &&
		    row-- == 0)
			break;
	}
	if (de == NULL) {
		(void)closedir(d);
		return (0);
	}
	cls[n++] = (unsigned int)strtoul(v, NULL, 16);
	if (cls[0] == 0x00 || cls[0] == 0xef) {
		n = 0;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/usb/devices/%s/descriptors", de->d_name);
		if ((f = fopen(path, "re")) != NULL) {
			dn = fread(db, 1, sizeof(db), f);
			(void)fclose(f);
			more = dn == sizeof(db);
			for (o = 18; o + 2 <= dn && db[o] >= 2; o += db[o]) {
				if (db[o + 1] != 0x04 || db[o] < 9 ||
				    o + 9 > dn)
					continue;
				for (k = 0; k < n && cls[k] != db[o + 5]; k++)
					;
				if (k < n)
					continue;
				if (n == 4) {
					more = 1;
					break;
				}
				cls[n++] = db[o + 5];
			}
		}
		if (n == 0)
			len += 7;			/* "unknown" */
	}
	(void)closedir(d);
	for (i = 0; i < n; i++) {
		len += i > 0 ? 2 : 0;
		for (w = 0; w < sizeof(word) / sizeof(word[0]) &&
		    strtoul((char [3]){ word[w][0], word[w][1], '\0' }, NULL,
		    16) != cls[i]; w++)
			;
		len += w < sizeof(word) / sizeof(word[0]) ?
		    (int)strlen(word[w] + 2) : 7;	/* "unknown" */
	}
	return (len + (more ? 6 : 0));
}

/* F7's USB rows on this host: usb_line_len's, "no USB devices" one. */
static int
usb_rows(void)
{
	int	n = 0;

	while (n < 8 && usb_line_len(n) > 0)
		n++;
	return (n > 0 ? n : 1);
}

/*
 * F7, one row apart: its status, two lines; a blank; the inputs' head
 * and, headless, "no input devices"; a blank; the USB head, and its
 * first device, line 8, row 12: y 242..258, selected on open, drawn
 * inverse (the test boxes have one); a blank, the outputs' head, and
 * the first output, a headless one here, under it.
 */
#define F7_USB		242, 258
#define F7_USB_Y0	242	/* its first row's top; a row is 20 pixels */
#define F7_OUT_Y0	(F7_USB_Y0 + 20 * (usb_rows() + 2))
#define F7_OUTPUT	F7_OUT_Y0, F7_OUT_Y0 + 16
/*
 * F7's foot, the keys line, row 39: y 782..798, from column 2: the
 * shared keys line (wl_fscreen.c), an accepted device selected.
 */
#define F7_FOOT_Y0	782
#define F7_FOOT_COL	2
#define F7_FOOT		"Esc close    Up/Down select    Enter open    " \
			"r scan    d remove    h help"

/*
 * Whether either output's shot has lo..hi % of the panels' green in rows
 * y0..y1, from x0 to 1000, inside its border at 1280 wide: 1, 0, or -1
 * when a shot failed.
 */
static int
green_in(const char *name, int x0, int y0, int y1, const char *lo,
    const char *hi)
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[PATH_MAX + 32], n[64];
	int			 i, g = 0;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p, sizeof(p)) != 0)
			return (-1);
		if (region(p, GREEN, x0, y0, 1000, y1, lo, hi) == 0)
			g = 1;
	}
	return (g);
}

/*
 * A line the panel drew in rows y0..y1, across the panel's middle: its
 * words green on black.  A line it did not, black.
 */
static int
rows_at(const char *name, int x0, int y0, int y1)
{
	return (green_in(name, x0, y0, y1, "1", "60"));
}

/* The same from x 200, past a line's first words. */
static int
rows(const char *name, int y0, int y1)
{
	return (rows_at(name, 200, y0, y1));
}

/* A selected row in y0..y1, drawn inverse (wl_fscreen.h): mostly green. */
static int
inverse(const char *name, int y0, int y1)
{
	return (green_in(name, 200, y0, y1, "60", "100"));
}

/*
 * Whether a selected row in y0..y1, drawn inverse to x 1250, has its
 * words end at cell end on either output: black in the three cells
 * before it, and none from cell past on, its green alone: 1, 0, or -1.
 */
static int
inverse_end(const char *name, int end, int past, int y0, int y1)
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[PATH_MAX + 32], n[64];
	int			 i;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p, sizeof(p)) != 0)
			return (-1);
		if (any(p, "000000", (end - 3) * 10, y0, end * 10, y1) &&
		    none(p, "000000", past * 10, y0, 1240, y1))
			return (1);
	}
	return (0);
}

/*
 * The panel fills the output, a grid of the bar font's cells: at 1280x800
 * with the test's 20-pixel font, 128 columns of 10 by 40 rows of 20, drawn
 * once (k = 1), from the output's corner.  A panel's line i (1..) is at grid
 * row 5 + (i - 1) * 2, one row apart for F3.
 *
 * F5's lines 5 and 6 (the Wi-Fi, the uplink), one row apart since F5
 * is one screen, rows 9 and 10: y 182..198 and 202..218, a
 * box each from the text's column.  Drawn only from the monitor's
 * answer; with none, F5 draws its line 1.  A host with no Wi-Fi card
 * draws them short ("Uplink  none"): each is looked for alone, any of
 * its cells, not a part of the panel's width.
 */
#define F5_WIFI		F8_TEXT_COL * 10, 182, 1270, 198
#define F5_UPLINK	F8_TEXT_COL * 10, 202, 1270, 218
/*
 * F3's lines 3 to 6, rows 7 to 10: y 142..218, below the line F3 draws
 * with no monitor.
 */
#define F3_ROWS		142, 218
/*
 * F3's line 20, row 24: y 482..498; LOG_TAIL held 14 before v16.  Its
 * line 33, row 37, the body's last: y 742..758; LOG_TAIL held 30 before
 * v23.  -P writes forty lines of its own, so both are there.
 */
#define F3_DEEP		482, 498
#define F3_FOOT		742, 758
/*
 * F4, one row apart: an alert opened, its code taken apart, row 15: y
 * 302..318.  The list there, with an alert or two, is black.
 */
#define F4_CODE		302, 318
/*
 * F10's keys line, dim at the foot from column 2 (y 782..798): its end,
 * columns 61..68, x 610..680, holds "h help" with no lock up and is
 * empty under the lock, where the line has no "l lock" and ends at
 * column 59.  F10's status line, its line 1, row 5: y 102..118.
 */
#define F10_FOOT_END	610, 782, 680, 798
#define F10_STATUS	102, 118
/*
 * F9, a line each 20 pixels: line l at y F9_Y(l) to 16 below.  The
 * approval on line 1, alone; the cpu on 3, its iommu line on 4, at 162.
 * The rest moves with this host's groups: the gpus line under them; a
 * line under it the scrolled lines, from the line the compositor printed
 * ("panel 9: table line N"): the part above the devices (units, the ME's
 * note, records), as many lines as printed ("panel 9: part N lines");
 * then the devices' header, and the devices straight under it, each a
 * '>' first, the one selected inverse.  Enter opens a device: its lines
 * from line 1, its device line longer than the approval's.
 */
#define F9_Y(l)		(82 + 20 * (l))
#define F9_APPR_Y	F9_Y(1)
#define F9_IOMMU_Y	F9_Y(4)
/* The body's last line, 33 (row 37, the body's last at 40 rows). */
#define F9_BODY_END	33
/* The approval when nothing waits, the words F9 draws. */
#define F9_NOWAIT	(STATUS_COL + (int)sizeof("nothing waits") - 1)
/* F9's gpus line's words: no monitor; a monitor, not PID 1. */
#define G9_NOMON	((int)sizeof("not read: no monitor") - 1)
#define G9_NOPID1	((int)sizeof("not held: not PID 1") - 1)
/* The ME's note wraps at the body's columns, 128 less 6, less its indent. */
#define F9_NOTE_COLS	120

/*
 * What F9 said of its lines, the last time ("panel 9: <what> N"): its
 * table line, its part's length; -1 when it never did.
 */
static int
f9_said(const char *log, const char *what)
{
	FILE	*f;
	char	 line[1024], pre[64], *p;
	int	 n = -1;

	(void)snprintf(pre, sizeof(pre), "panel 9: %s ", what);
	if ((f = fopen(log, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if ((p = strstr(line, pre)) != NULL)
			(void)sscanf(p + strlen(pre), "%d", &n);
	(void)fclose(f);
	return (n);
}


/*
 * The length, in cells, of line k of s wrapped at w columns at spaces, a
 * word longer than w cut, indented two, as F9 wraps its note; 0 past its
 * last line.
 */
static int
wrap_len(const char *s, int w, int k)
{
	const char	*p = s, *e, *brk;
	int		 n;

	for (n = 0; *p != '\0'; n++) {
		for (e = p, brk = NULL; *e != '\0' && e - p < w; e++)
			if (*e == ' ')
				brk = e;
		if (*e == '\0' || *e == ' ' || brk == NULL)
			brk = e;
		if (n == k)
			return (2 + (int)(brk - p));
		for (p = brk; *p == ' '; p++)
			;
	}
	return (0);
}

/*
 * This host's IOMMU units, as F9 reads them: dmarN (VT-d) or ivhdN
 * (AMD-Vi) in /sys/class/iommu; their kind in kind, NULL with none.
 */
static int
iommu_units(const char **kind)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	*kind = NULL;
	if ((d = opendir("/sys/class/iommu")) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "dmar", 4) == 0)
			*kind = "VT-d";
		else if (strncmp(de->d_name, "ivhd", 4) == 0)
			*kind = "AMD-Vi";
		else
			continue;
		n++;
	}
	(void)closedir(d);
	return (n);
}

/*
 * The length, in cells, of F9's iommu line on this host: "  iommu    ",
 * then the kind and its units ("VT-d, 2 units"), or none's words.
 */
static int
iommu_line_len(void)
{
	const char	*kind;
	int		 n;

	n = iommu_units(&kind);
	if (kind == NULL)
		return (STATUS_COL +
		    (int)strlen("none: devices reach all memory"));
	return (STATUS_COL + (int)strlen(kind) + 2 +
	    snprintf(NULL, 0, "%d", n) + (n == 1 ? 5 : 6));
}

/*
 * F9's device table on this host (bin/swm-wl/wl_f9.c), as F9 lists it
 * with no GPU_STATUS entry (no monitor, or one not PID 1, holds none):
 * each function not a bridge (class 06) by address, its row's length in
 * cells into len[], 81 cells to its state, then the state by its driver
 * ("no driver", "held" for pci-stub or vfio-pci, else "in use").  The
 * rows, at most max; the bridges into *bridges.
 */
#define F9_STATE_COL	81
static int
iommu_rows(int len[], int max, int *bridges)
{
	static char	 addr[128][16];
	char		 drv[128][24];
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX], v[64], l[256], t[16], *p;
	ssize_t		 n;
	int		 i, j, nd = 0;

	*bridges = 0;
	if ((d = opendir("/sys/bus/pci/devices")) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL && nd < 128 && nd < max) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/class", de->d_name);
		sys_line(path, v, sizeof(v));
		if (strtoul(v, NULL, 16) >> 16 == 0x06) {
			(*bridges)++;
			continue;
		}
		(void)strlcpy(addr[nd], de->d_name, sizeof(addr[nd]));
		drv[nd][0] = '\0';
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/driver", de->d_name);
		if ((n = readlink(path, l, sizeof(l) - 1)) > 0) {
			l[n] = '\0';
			p = strrchr(l, '/');
			(void)strlcpy(drv[nd], p != NULL ? p + 1 : l,
			    sizeof(drv[nd]));
		}
		len[nd] = F9_STATE_COL + (int)strlen(drv[nd][0] == '\0' ?
		    "no driver" : strcmp(drv[nd], "pci-stub") == 0 ||
		    strcmp(drv[nd], "vfio-pci") == 0 ? "held" : "in use");
		nd++;
	}
	(void)closedir(d);
	for (i = 1; i < nd; i++)
		for (j = i; j > 0 && strcmp(addr[j - 1], addr[j]) > 0; j--) {
			(void)strlcpy(t, addr[j], sizeof(t));
			(void)strlcpy(addr[j], addr[j - 1], sizeof(addr[j]));
			(void)strlcpy(addr[j - 1], t, sizeof(addr[j - 1]));
			n = len[j];
			len[j] = len[j - 1];
			len[j - 1] = (int)n;
		}
	return (nd);
}

/*
 * F2 opened on a session, one row apart: its processes' table header, or
 * "work: down", line 4, row 8: y 162..178, from x 30.  The list's one session is line 2, row 6,
 * and with no GPU no engine follows it, so row 8 is blank there.
 */
#define F2_OPENED	162, 178
/*
 * F1, one row apart: a page's line 23, row 30: y 602..618.  The keys
 * page, every binding the compositor holds, reaches it; the index's ten
 * rows and About's five lines at most end above it.
 */
#define F1_DEEP		602, 618
/*
 * A page's line 31, row 37, the body's last at 40 rows: y 742..758.
 * The keys reach it since the body sets the page (27 lines before); the
 * test's config holds more than 31 bindings, the defaults.
 */
#define F1_FOOT		742, 758
/*
 * F2's first session row, line 2, row 6, its graph from column 78 (x
 * 780) for 46 cells, on a base at y 137: the box x 790..1230, y
 * 122..138.  Opened,
 * its first process, line 5, row 9: y 182..198, drawn only for a
 * process ("no processes" is on line 4), the one selected: inverse.
 */
#define F2_LIVE_GRAPH	790, 122, 1230, 138
#define F2_FIRST_PROC	182, 198
/*
 * F6, one row apart, its groups one blank row apart: with no backup
 * line (no monitor, or no session in focus), its first disk is line 2,
 * row 6, selected and drawn inverse, its graph black on the green from
 * column 63 (x 630) for 60 cells on a base at y 137, the box x
 * 640..1220, y 122..138.  Then the mounts and the images, where the
 * disks' count puts them (f6_groups).  Opened: the reads' graph, row 6,
 * from column 34 for 60 cells, its newest a tick even idle, the box x
 * 350..940, y 122..138; the first partition, line 6, row 10: y 202..218.
 */
#define F6_LIST_GRAPH	640, 122, 1220, 138
#define F6_READS	350, 122, 940, 138
#define F6_PART		202, 218
#define F6_GROUPS	8	/* the most f6_groups counts */

/*
 * F6's body in groups, from one shot of each output: rows 5 to 37 lit
 * on either from x 200, each run of lit rows a group.  Each group's
 * rows into len, at most F6_GROUPS; the groups, or -1 when a shot
 * failed.
 */
static int
f6_groups(const char *name, int len[F6_GROUPS])
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[2][PATH_MAX + 32], n[64];
	int			 i, r, lit, was = 0, k = 0;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p[i], sizeof(p[i])) != 0)
			return (-1);
	}
	for (r = 5; r <= 37; r++) {
		lit = any(p[0], GREEN, 200, r * 20 + 2, 1000, r * 20 + 18) ||
		    any(p[1], GREEN, 200, r * 20 + 2, 1000, r * 20 + 18);
		if (lit && !was && k < F6_GROUPS)
			len[k++] = 0;
		if (lit && k > 0)
			len[k - 1]++;
		was = lit;
	}
	return (k);
}

/*
 * The first disk's graph on F6's list: the selected row drawn inverse,
 * most of its box green, and its bars black on the green: 1, 0, or -1
 * when a shot failed.
 */
static int
f6_graph(const char *name)
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[PATH_MAX + 32], n[64];
	int			 i, g = 0;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p, sizeof(p)) != 0)
			return (-1);
		if (region(p, GREEN, F6_LIST_GRAPH, "60", "100") == 0 &&
		    any(p, "000000", F6_LIST_GRAPH))
			g = 1;
	}
	return (g);
}

/*
 * Whether either output's shot shows the panel over all of it: its
 * title bar (row 0) green behind its words, at least half, and its
 * border's foot, a line at y 770 (row 38), across the bottom: 1, 0, or
 * -1 when a shot failed.
 */
static int
fills(const char *name)
{
	static const char	*outs[2] = { "HEADLESS-1", "HEADLESS-2" };
	char			 p[PATH_MAX + 32], n[64];
	int			 i, g = 0;

	for (i = 0; i < 2; i++) {
		(void)snprintf(n, sizeof(n), "%s-%d", name, i + 1);
		if (shot(outs[i], n, p, sizeof(p)) != 0)
			return (-1);
		if (region(p, GREEN, 0, 2, 1280, 18, "50", "100") == 0 &&
		    region(p, GREEN, 0, 768, 1280, 773, "15", "100") == 0)
			g = 1;
	}
	return (g);
}

/* A key with alt held, by a client's keyboard; 0 when wtype took it. */
static int
alt(const char *key)
{
	return (run((const char *[]){ "wtype", "-M", "alt", "-k", key, "-m",
	    "alt", NULL }));
}

/*
 * The dom0's lock, in a run of its own (-p): with no monitor it never
 * unlocks.  MOD+Shift+Delete's "lock" goes to the dom0's own lock, and
 * both say so; under it F10 has no l lock key, and a client's s, r and
 * p on it do nothing.
 */
static void
lock_legs(void)
{
	char	conf[PATH_MAX + 16], log[PATH_MAX + 16];

	(void)snprintf(conf, sizeof(conf), "%s/k.conf", work);
	(void)snprintf(log, sizeof(log), "%s/k.log", work);
	if (write_file(conf, panel_conf) != 0)
		skip("cannot write the config");
	start(conf, log, 0);
	check(display(log) == 0, "the dom0 compositor starts, for the lock");
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "shift", "-k",
	    "Delete", "-m", "shift", "-m", "alt", NULL }) == 0 &&
	    seen(log, "spawn_custom: lock: the dom0's own lock", 0) &&
	    seen(log, "lock: the screen is locked", 0),
	    "MOD+Shift+Delete locks the screen, and the log says so");
	/* No flip is pending on an idle desktop: both outputs at once. */
	check(seen(log, "lock: committed to 2 outputs in one commit", 0),
	    "the lock is committed to both outputs in one call");
	/*
	 * The lock takes keys from the start: Enter submits what was typed
	 * to the verifier, which is not here.  The key again under the lock
	 * reaches dom0, not the field: Enter alone submits nothing.
	 */
	check(run((const char *[]){ "wtype", "x", "-k", "Return", NULL }) == 0 &&
	    seen(log, "driver-privsep: no screen verifier", 0),
	    "the lock takes keys from the start");
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "shift", "-k",
	    "Delete", "-m", "shift", "-m", "alt", "-k", "Return", NULL }) ==
	    0 && seen(log, "spawn_custom: lock: the dom0.s own lock", 1) &&
	    lines(log, "lock: the screen is locked") == 1 &&
	    lines(log, "driver-privsep: no screen verifier") == 1 &&
	    alive(), "the lock key under the lock reaches dom0, not the field");
	check(alt("F10") == 0 && seen(log, "panel 10: open", 0) &&
	    green("klock10") == 1 && rows("klock10s", F10_STATUS) == 1 &&
	    cells_in("klock10f", DIM, F10_FOOT_END) == 0,
	    "under the lock F10 opens: sleep, reboot, power off, no lock");
	check(run((const char *[]){ "wtype", "-k", "s", "-k", "r", "-k", "p",
	    NULL }) == 0 &&
	    seen(log, "panel 10: a client's keyboard does nothing here", 0) &&
	    alive() && lines(log, "powering off") == 0 &&
	    lines(log, "rebooting") == 0 && lines(log, "sleeping") == 0 &&
	    lines(log, "panel 10: asking") == 0,
	    "a client's s, r and p on it do nothing");
	stop();
}

/*
 * The dom0 build's panels (-p): MOD+F1..F12, drawn green over the
 * focused output; its keys are the panel's; MOD+Fn only opens and Esc
 * closes; F10's keys are refused from a client's keyboard (the real one
 * that powers off is not reached headless); under the lock only F10
 * opens, drawn over it, and what does not open is read from the log,
 * not from missing pixels.  With workspace_limit = 22 the number row
 * reaches workspace 11.
 */
static void
panel_legs(void)
{
	char	conf[PATH_MAX + 16], log[PATH_MAX + 16];
	char	win[PATH_MAX + 16], out[PATH_MAX + 16];
	pid_t	cw, lk;
	char	more[sizeof(panel_conf) + 64];
	int	a9, dy, fi, fo, g = 0, g9, gm, gp, gy, i, nk, nl, ok, r;
	int	rows9, s, sh, y, y0, nd, nb, dl[128];
	int	glen[F6_GROUPS], ng;
	char	nm[32], sp[PATH_MAX + 32];

	(void)snprintf(conf, sizeof(conf), "%s/p.conf", work);
	(void)snprintf(log, sizeof(log), "%s/p.log", work);
	(void)snprintf(win, sizeof(win), "%s/pwin.out", work);
	if (write_file(conf, panel_conf) != 0)
		skip("cannot write the config");
	start(conf, log, 0);
	check(display(log) == 0, "the dom0 compositor starts, headless");
	if (lines(log, "no usable font") != 0)
		skip("no usable font here: the panels would have no words");
	cw = spawn((const char *[]){ tc, "-t", "panelwin", "-d", "60000",
	    NULL }, win);
	check(seen(win, "^FOCUS_IN$", 0) && green("pbase") == 0,
	    "a window has the keyboard, and nothing is green");

	fo = lines(win, "^FOCUS_OUT$");
	check(alt("F1") == 0 && seen(log, "panel 1: open", 0) &&
	    green("p1") == 1 && seen(win, "^FOCUS_OUT$", fo),
	    "MOD+F1 draws help green over the output, and takes the keyboard");
	check(fills("p1fill") == 1,
	    "the panel fills the output: its title bar across the top, its "
	    "border at the foot");
	fi = lines(win, "^FOCUS_IN$");
	check(alt("q") == 0 && alt("F1") == 0 && green("p1again") == 1 &&
	    lines(log, "panel 1: closed") == 0 &&
	    lines(log, "reloading config") == 0,
	    "its keys are the panel's (MOD+q reloads nothing), and MOD+F1 "
	    "again only redraws it: MOD+Fn never closes");
	/*
	 * Help's index, a row a section; Enter opens one as its page, Esc
	 * goes back: the keys page fills the body, About does not.
	 */
	check(rows("p1index", F1_DEEP) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 1: opening keys", 0) &&
	    rows("p1keys", F1_DEEP) == 1 && rows("p1foot", F1_FOOT) == 1 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 1: back to the sections", 0) &&
	    rows("p1back", F1_DEEP) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Down", "-k", "Down", "-k",
	    "Down", "-k", "Down", "-k", "Down", "-k", "Down", "-k", "Down",
	    "-k", "Down", "-k", "Down", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 1: opening about", 0) &&
	    rows("p1about", F1_DEEP) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 1: back to the sections", 1) &&
	    lines(log, "panel 1: closed") == 0,
	    "help's index opens a section as its page, keys deep, About "
	    "short, and Esc goes back to the index");
	/*
	 * The tutorial's move goes where a move may: workspace 2 is work's,
	 * workspace 1 the host's (session_default), so the first other
	 * workspace of the host's is 3.
	 */
	check(seen(log, "panel 1: the tutorial moves to workspace 3$", 0),
	    "the tutorial's move goes to a workspace of this session: 3, not "
	    "work's 2");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 1: closed", 0), "Esc closes it");
	/*
	 * The keys are the compositor's: a binding the config adds, read
	 * again with MOD+q, is one more line when F1 opens next.
	 */
	nk = keys_count(log);
	nl = lines(log, "panel 1: keys, ");
	(void)snprintf(more, sizeof(more), "%sbind[flip_layout]\t= "
	    "MOD+Control+y\n", panel_conf);
	check(nk > 0 && write_file(conf, more) == 0 &&
	    alt("q") == 0 && seen(log, "reloading config", 0) &&
	    alt("F1") == 0 && seen(log, "panel 1: keys, ", nl) &&
	    keys_count(log) == nk + 1 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 1: closed", 1),
	    "F1's keys are the live bindings: one the config adds is listed");
	check(seen(win, "^FOCUS_IN$", fi) && green("p1off") == 0,
	    "closed, nothing is green and the window has the keyboard back");

	/*
	 * F9 is the IOMMU (About is F1's): its iommu line and its device rows
	 * end where this host's do, to the cell -- each device's state --
	 * under its part, moved down by the length the compositor printed.
	 */
	check(alt("F9") == 0 && seen(log, "panel 9: open", 0) &&
	    green("p9") == 1, "MOD+F9 draws iommu");
	i = iommu_line_len();
	check(cells("p9iommuend", (F8_TEXT_COL + i - 3) * 10, F9_IOMMU_Y,
	    (F8_TEXT_COL + i) * 10, F9_IOMMU_Y + 16) == 1 &&
	    cells("p9iommupast", (F8_TEXT_COL + i) * 10, F9_IOMMU_Y, 1270,
	    F9_IOMMU_Y + 16) == 0, "F9 names this host's IOMMU and its units");
	/*
	 * The approval first, alone: its words end to the cell, the line
	 * under them blank and the cpu's under that.
	 */
	check(cells("p9appr", (F8_TEXT_COL + F9_NOWAIT - 3) * 10, F9_APPR_Y,
	    (F8_TEXT_COL + F9_NOWAIT) * 10, F9_APPR_Y + 16) == 1 &&
	    cells("p9apprpast", (F8_TEXT_COL + F9_NOWAIT) * 10, F9_APPR_Y,
	    1270, F9_APPR_Y + 16) == 0 &&
	    cells("p9apprgap", F8_TEXT_COL * 10, F9_Y(2), 1270,
	    F9_Y(2) + 16) == 0 &&
	    cells("p9apprcpu", F8_TEXT_COL * 10, F9_Y(3), 1270,
	    F9_Y(3) + 16) == 1,
	    "F9's approval first, alone: nothing waits");
	/*
	 * The scrolled lines from the line printed, a line under the gpus
	 * line; not placed, the gpus line and the devices not looked for.
	 */
	a9 = f9_said(log, "table line");
	printf("  (F9: the table from line %d)\n", a9);
	if (a9 < 7 || a9 >= F9_BODY_END - 1)
		goto f9keys;
	gy = F9_Y(a9 - 2);
	dy = F9_Y(a9 + 1);
	rows9 = F9_BODY_END - a9;
	/*
	 * The gpus line under the groups: as a user no monitor answers, as
	 * root under one it is no PID 1; it ends where those words do.
	 */
	gm = cells("p9gpu", (F8_TEXT_COL + STATUS_COL + G9_NOMON - 3) * 10, gy,
	    (F8_TEXT_COL + STATUS_COL + G9_NOMON) * 10, gy + 16) == 1 &&
	    cells("p9gpupast", (F8_TEXT_COL + STATUS_COL + G9_NOMON) * 10, gy,
	    1270, gy + 16) == 0;
	gp = cells("p9gpu1", (F8_TEXT_COL + STATUS_COL + G9_NOPID1 - 3) * 10,
	    gy, (F8_TEXT_COL + STATUS_COL + G9_NOPID1) * 10, gy + 16) == 1 &&
	    cells("p9gpu1past", (F8_TEXT_COL + STATUS_COL + G9_NOPID1) * 10,
	    gy, 1270, gy + 16) == 0;
	check(gm || gp, "F9's gpus line over the table: no monitor, or not "
	    "PID 1");
	/*
	 * The part above the devices (g9 lines) in F9's scrolled lines,
	 * rows9 + 1 of them: the header straight under it, then the rows
	 * as many as fit, the bridges after them (wl_f9.c).  Each row a
	 * '>' first; the one selected inverse, lit past its words.
	 */
	g9 = f9_said(log, "part");
	nd = iommu_rows(dl, 128, &nb);
	sh = g9 >= 0 && g9 < rows9 ? rows9 - g9 : 0;
	/* Row r's y: under the header, g9 lines down. */
	y0 = dy + 20 * (g9 >= 0 ? g9 : 0);
	for (ok = 1, r = 0; r < sh && r < nd && ok; r++) {
		i = dl[r];
		y = y0 + 20 * r;
		(void)snprintf(nm, sizeof(nm), "p9dev%dend", r);
		ok = cells(nm, (F8_TEXT_COL + i - 3) * 10, y,
		    (F8_TEXT_COL + i) * 10, y + 16) == 1;
		(void)snprintf(nm, sizeof(nm), "p9dev%dpast", r);
		ok = ok && cells(nm, (F8_TEXT_COL + i) * 10, y, 1270,
		    y + 16) == (r == 0);
		(void)snprintf(nm, sizeof(nm), "p9dev%dmark", r);
		ok = ok && cells(nm, F8_TEXT_COL * 10, y,
		    (F8_TEXT_COL + 1) * 10, y + 16) == 1;
	}
	printf("  (F9: %d of %d device rows looked at, %d bridges)\n", r,
	    nd, nb);
	check(ok && r > 0, "F9 lists this host's devices by address, each "
	    "its state, the first selected");
	/* Down selects the second row, Up the first: the inverse moves. */
	if (sh >= 2 && nd >= 2) {
		check(run((const char *[]){ "wtype", "-k", "Down", NULL }) ==
		    0 && cells("p9down1", (F8_TEXT_COL + dl[1]) * 10, y0 + 20,
		    1270, y0 + 36) == 1 &&
		    cells("p9down0", (F8_TEXT_COL + dl[0]) * 10, y0, 1270,
		    y0 + 16) == 0,
		    "Down selects F9's second device");
		check(run((const char *[]){ "wtype", "-k", "Up", NULL }) ==
		    0 && cells("p9up0", (F8_TEXT_COL + dl[0]) * 10, y0, 1270,
		    y0 + 16) == 1 &&
		    cells("p9up1", (F8_TEXT_COL + dl[1]) * 10, y0 + 20, 1270,
		    y0 + 36) == 0,
		    "and Up the first");
	}
	/*
	 * Enter opens the first device: its device line where the approval
	 * was, longer than it; Esc goes back to the table, F9 still open.
	 */
	if (r > 0) {
		check(run((const char *[]){ "wtype", "-k", "Return", NULL }) ==
		    0 && seen(log, "panel 9: opening device", 0) &&
		    cells("p9device", (F8_TEXT_COL + F9_NOWAIT) * 10,
		    F9_APPR_Y, 1270, F9_APPR_Y + 16) == 1,
		    "Enter opens F9's device: its lines, its device first");
		check(run((const char *[]){ "wtype", "-k", "Return", "-k",
		    "y", NULL }) == 0 &&
		    seen(log, "panel 9: a client's keyboard approves nothing",
		    0) && lines(log, "approved: ") == 0 &&
		    lines(log, "panel 9: opening device") == 1,
		    "F9's device: a client's Enter and y approve nothing");
		i = iommu_line_len();
		check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) ==
		    0 && seen(log, "panel 9: back to the devices", 0) &&
		    lines(log, "panel 9: closed") == 0 &&
		    cells("p9back", (F8_TEXT_COL + i - 3) * 10, F9_IOMMU_Y,
		    (F8_TEXT_COL + i) * 10, F9_IOMMU_Y + 16) == 1 &&
		    cells("p9backpast", (F8_TEXT_COL + i) * 10, F9_IOMMU_Y,
		    1270, F9_IOMMU_Y + 16) == 0,
		    "Esc goes back to F9's devices");
	}
f9keys:
	check(run((const char *[]){ "wtype", "-k", "d", NULL }) == 0 &&
	    seen(log, "panel 9: a client's keyboard deletes nothing", 0) &&
	    lines(log, "asking to delete record") == 0,
	    "F9: a program's d deletes no ROM record");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 9: closed", 0), "Esc closes F9");
	check(alt("F10") == 0 && seen(log, "panel 10: open", 0) &&
	    rows("p10", F10_STATUS) == 1 &&
	    cells_in("p10f", DIM, F10_FOOT_END) == 1 &&
	    run((const char *[]){ "wtype", "-k", "l", "-k", "s", "-k", "r",
	    "-k", "p", NULL }) == 0 &&
	    seen(log, "panel 10: a client's keyboard does nothing here", 0) &&
	    alive() && lines(log, "powering off") == 0 &&
	    lines(log, "rebooting") == 0 && lines(log, "locking the") == 0 &&
	    lines(log, "sleeping") == 0 && lines(log, "panel 10: asking") == 0,
	    "on F10 a client's l, s, r and p lock, sleep, reboot and power "
	    "off nothing");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 10: closed", 0), "Esc closes F10");
	check(alt("F2") == 0 && seen(log, "panel 2: open", 0) &&
	    green("p2") == 1 &&
	    run((const char *[]){ "wtype", "-k", "Down", "-k", "d",
	    "-k", "y", NULL }) == 0 &&
	    seen(log, "panel 2: a client's keyboard cannot end a session",
	    0) && lines(log, "asking to end") == 0 &&
	    lines(log, "ending session") == 0 &&
	    rows("p2list", F2_OPENED) == 0,
	    "MOD+F2 draws top; a client's d and y end nothing, nor ask");
	check(run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 2: opening session work", 0) &&
	    rows_at("p2open", 30, F2_OPENED) == 1,
	    "Enter opens the session: its processes' table is drawn");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 2: back to the sessions", 0) &&
	    lines(log, "panel 2: closed") == 0 &&
	    rows("p2back", F2_OPENED) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 2: closed", 0),
	    "Esc goes back to the sessions, and Esc again closes");
	check(alt("F6") == 0 && seen(log, "panel 6: open", 0) &&
	    green("p6") == 1, "MOD+F6 draws disks");
	/* Its first disk's graph needs two of the rings' seconds. */
	for (i = 0; i < WAIT_TENTHS && (g = f6_graph("p6io")) == 0;
	    i++)
		tenth();
	ng = f6_groups("p6list", glen);
	check(g == 1 && ng == 3 && glen[0] >= 2 && glen[1] >= 2,
	    "F6 lists a disk with its reads and writes as a graph, and a "
	    "mount below (this box's root is on a disk)");
	check(ng == 3 && glen[2] == 1,
	    "F6's images, with no monitor to ask: says so, and no row");
	/*
	 * Opened: its reads' graph needs a read sample, the ring's second
	 * at the least: the list's graph passes on its axis alone, black on
	 * the selected row, and an idle disk's first sample is a gap.
	 */
	ok = run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 6: opening disk", 0);
	for (i = 0, g = 0; ok && i < WAIT_TENTHS &&
	    (g = cells("p6rd", F6_READS)) == 0; i++)
		tenth();
	check(ok && g == 1 && rows("p6part", F6_PART) == 1 &&
	    f6_groups("p6open", glen) == 2,
	    "Enter opens the disk: its reads' graph and its partitions");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 6: back to the disks", 0) &&
	    lines(log, "panel 6: closed") == 0 &&
	    f6_groups("p6back", glen) == 3 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 6: closed", 0),
	    "Esc goes back to the disks, and Esc again closes");
	check(alt("F7") == 0 && seen(log, "panel 7: open", 0) &&
	    green("p7") == 1 && inverse("p7usb", F7_USB) == 1 &&
	    rows("p7out", F7_OUTPUT) == 1,
	    "MOD+F7 draws usb: a device's row and an output's");
	/*
	 * F7's first two USB rows, 20 pixels apart, end where this host's
	 * devices' classes end, a class 00 or ef device's its interfaces'
	 * classes: each row's last cells lit and none past them, to the
	 * cell.  The first is selected, drawn inverse.  A row with no
	 * device is not looked at.
	 */
	for (ok = 1, r = 0; r < 2; r++) {
		if ((i = usb_line_len(r)) == 0)
			continue;
		y = F7_USB_Y0 + 20 * r;
		ok = ok && (r == 0 ? inverse_end("p7usb0",
		    F8_TEXT_COL + i, F8_TEXT_COL + i, y, y + 16) == 1 :
		    cells("p7usb1end", (F8_TEXT_COL + i - 3) * 10, y,
		    (F8_TEXT_COL + i) * 10, y + 16) == 1 &&
		    cells("p7usb1past", (F8_TEXT_COL + i) * 10, y, 1270,
		    y + 16) == 0);
	}
	check(ok, "F7 names a USB device's class, a class 00 or ef one's by "
	    "its interfaces");
	/* The foot, dim, on the output F7 is on: its last cells, none past. */
	i = (int)strlen(F7_FOOT);
	for (ok = 0, s = 0; s < 2; s++) {
		(void)snprintf(nm, sizeof(nm), "p7foot-%d", s + 1);
		if (shot(s ? "HEADLESS-2" : "HEADLESS-1", nm, sp,
		    sizeof(sp)) != 0)
			break;
		if (none(sp, DIM, (F7_FOOT_COL + i) * 10, F7_FOOT_Y0, 1270,
		    F7_FOOT_Y0 + 16) == 0)
			break;
		ok = ok || any(sp, DIM, (F7_FOOT_COL + i - 3) * 10,
		    F7_FOOT_Y0, (F7_FOOT_COL + i) * 10, F7_FOOT_Y0 + 16);
	}
	check(s == 2 && ok, "F7's foot names d and r and is not cut");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 7: closed", 0), "Esc closes F7");
	check(alt("F8") == 0 && seen(log, "panel 8: open", 0) &&
	    green("p8") == 1, "MOD+F8 draws machine");
	/* Its cpu graph needs two of the rings' seconds: wait for it. */
	for (i = 0; i < WAIT_TENTHS && (g = cells("p8cpu", F8_CPU_CELLS)) == 0;
	    i++)
		tenth();
	check(g == 1 && cells("p8mem", F8_MEM_CELLS) == 1,
	    "F8 draws its cpu graph and its memory bar");
	check(cells("p8cores", F8_CORE_CELLS) == 1 &&
	    rows("p8sens", F8_SENS(0)) == 1,
	    "F8 draws a bar a core, and its sensors' first row (a hwmon, or "
	    "none)");
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 8: closed", 0), "Esc closes F8");
	check(alt("F3") == 0 && seen(log, "panel 3: open", 0) &&
	    green("p3") == 1 && rows("p3rows", F3_ROWS) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 3: closed", 0),
	    "MOD+F3 draws the log (here: no monitor to read it, one row); "
	    "Esc closes");
	/*
	 * Work did not start at boot: its alert, #02030001.FFFFFFFF (a
	 * session's, no object), and F4 opens on it, taken apart.
	 */
	check(seen(log, "alert #02030001\\.FFFFFFFF work: .* raised", 0),
	    "work did not start at boot: its alert is raised");
	check(alt("F4") == 0 && seen(log, "panel 4: open", 0) &&
	    green("p4") == 1 && rows("p4boot", F4_CODE) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 4: opening alert #02030001\\.FFFFFFFF", 0) &&
	    rows("p4open", F4_CODE) == 1 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 4: back to the alerts", 0) &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 4: closed", 0),
	    "MOD+F4 lists the boot's alert; Enter takes it apart, Esc back, "
	    "Esc closes");
	check(alt("F5") == 0 && seen(log, "panel 5: open", 0) &&
	    green("p5") == 1 && cells("p5wifi", F5_WIFI) == 0 &&
	    cells("p5uplink", F5_UPLINK) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 5: closed", 0),
	    "MOD+F5 draws the network (here: no monitor to ask, one row); "
	    "Esc closes");

	/* Under the lock: only F10, and the log says which. */
	(void)snprintf(out, sizeof(out), "%s/plock.out", work);
	lk = spawn((const char *[]){ lc, "-u", "-d", "8000", NULL }, out);
	check(seen(out, "^LOCKED$", 0) && alt("F2") == 0 &&
	    seen(log, "panel 2: not under the lock", 0) &&
	    alt("F9") == 0 && seen(log, "panel 9: not under the lock", 0) &&
	    alt("F10") == 0 && seen(log, "panel 10: open", 1) &&
	    green("pl10") == 1 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 10: closed", 1),
	    "under the lock MOD+F2 and MOD+F9 open nothing and MOD+F10 does, "
	    "drawn over the lock");
	check(seen(out, "^UNLOCKED$", 0), "the lock goes");
	reap(lk);

	/* The number row: workspace 11 is empty, so the window loses it. */
	fo = lines(win, "^FOCUS_OUT$");
	fi = lines(win, "^FOCUS_IN$");
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "ctrl", "-k",
	    "1", "-m", "ctrl", "-m", "alt", NULL }) == 0 &&
	    seen(win, "^FOCUS_OUT$", fo) && alt("1") == 0 &&
	    seen(win, "^FOCUS_IN$", fi),
	    "MOD+Ctrl+1 goes to workspace 11, and MOD+1 back");

	/*
	 * MOD+Shift+q quits nothing in the dom0: its exit is PID 1's
	 * reboot.  The log says so and the compositor runs on.
	 */
	check(run((const char *[]){ "wtype", "-M", "alt", "-M", "shift",
	    "-k", "q", "-m", "shift", "-m", "alt", NULL }) == 0 &&
	    seen(log, "quit: refused", 0) && alive() &&
	    lines(log, "quit: refused") == 1,
	    "MOD+Shift+q quits nothing in the dom0; the compositor runs on");

	/*
	 * Last, since a band then has the keyboard: an alert to take apart.
	 * Workspace 2 is work's, which cannot start as a user, so a spawn
	 * there raises #03010002.00000002; F4 draws its detail.
	 */
	check(alt("2") == 0 &&
	    run((const char *[]){ "wtype", "-M", "alt", "-M", "shift", "-k",
	    "Return", "-m", "shift", "-m", "alt", NULL }) == 0 &&
	    seen(log, "alert #03010002\\.00000002 work: .* raised", 0),
	    "a spawn into work, which will not start, raises its alert");
	check(alt("F4") == 0 && seen(log, "panel 4: open", 1) &&
	    rows("p4list", F4_CODE) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 4: opening alert", 1) &&
	    rows("p4alert", F4_CODE) == 1 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 4: back to the alerts", 1) &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 4: closed", 1),
	    "MOD+F4 lists the alert; Enter takes it apart, Esc back, Esc "
	    "closes");
	reap(cw);
	stop();
	lock_legs();
}

/*
 * The dom0 build's panels as root (-P), from the real monitor: F3 draws
 * the log's lines the monitor read (forty the test writes to /dev/kmsg
 * first, so its body is full to its last row), a word no line holds
 * leaves it empty and Esc clears the word, and F5 draws the network
 * in all its rows -- with no monitor both draw a row saying so, and
 * nothing below.
 */
static void
root_panel_legs(void)
{
	char		 log[PATH_MAX + 16], text[4 * PATH_MAX];
	char		 src[PATH_MAX], cmd[2 * PATH_MAX + 64], note[256];
	const char	*p, *kind;
	int		 fd, i, me, ok = 1, g = 0, srv, n, nl;
	int		 glen[F6_GROUPS], ng;

	srv = root_setup();
	check(root_start("", root_conf, "P", log, sizeof(log)) == 0,
	    "the dom0 compositor starts as root, under its monitor");
	if (lines(log, "no usable font") != 0)
		skip("no usable font here: the panels would have no words");
	/*
	 * One open a line: off the dom0 the kernel limits each open of
	 * /dev/kmsg to ten lines in five seconds (printk_devkmsg is
	 * "ratelimit") and drops the rest unsaid; the dom0 lifts it.
	 */
	for (i = 0; ok && i < 40; i++) {
		if ((fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC)) == -1)
			ok = 0;
		else {
			ok = write(fd, "test_guru_band: a line for F3\n",
			    30) == 30;
			(void)close(fd);
		}
	}
	check(ok, "forty lines written to the kernel log");
	check(alt("F3") == 0 && seen(log, "panel 3: open", 0) &&
	    rows("P3rows", F3_ROWS) == 1 && rows("P3deep", F3_DEEP) == 1 &&
	    rows("P3foot", F3_FOOT) == 1,
	    "MOD+F3 draws the log's lines from the monitor to the body's last "
	    "row, past the old thirty");
	check(run((const char *[]){ "wtype", "/zqxjzqxj", NULL }) == 0 &&
	    seen(log, "panel 3: a filter typed", 0) &&
	    run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 3: the filter kept", 0) &&
	    rows("P3none", F3_ROWS) == 0,
	    "F3: / and a word no line holds, kept by Enter, leave the body "
	    "empty");
	check(run((const char *[]){ "wtype", "/", NULL }) == 0 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 3: the filter cleared", 0) &&
	    rows("P3back", F3_FOOT) == 1 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 3: closed", 0),
	    "F3: Esc while a word is typed clears it, the lines back; Esc "
	    "again closes");
	check(alt("F5") == 0 && seen(log, "panel 5: open", 0) &&
	    cells("P5wifi", F5_WIFI) == 1 &&
	    cells("P5uplink", F5_UPLINK) == 1 &&
	    lines(log, "bad net-status response") == 0 &&
	    run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 5: closed", 0),
	    "MOD+F5 draws the network from the monitor, every row; Esc "
	    "closes");

	/*
	 * A session with a cgroup: a container on the real scrotwmd, under
	 * the monitor, on a store root (/srv/live): the dom0 build takes no
	 * host root (SWM_HOST_ROOTFS is a dev build's).  F2's row for
	 * it has its graph, and F2 opened on it lists its processes, read
	 * from its cgroup and /proc.
	 */
	if (realpath(smd, src) == NULL)
		skip("no scrotwmd beside the build's swm-wl (make scrotwmd)");
	/*
	 * The store root, a tmpfs at /srv/live in the test's namespace (the
	 * host is never written): the fixed directories, the host's /usr
	 * bound read-only with its root's links to it, and scrotwmd, the
	 * daemon, at its top.
	 */
	(void)snprintf(cmd, sizeof(cmd), "mount -t tmpfs -o "
	    "mode=0755,nosuid,nodev tmpfs /srv/live && cd /srv/live && "
	    "mkdir -m 0700 .old_root && "
	    "mkdir -p proc sys tmp var/tmp run dev etc usr && "
	    "for l in bin sbin lib lib64; do ln -s \"$(readlink /$l)\" $l; "
	    "done && mount --bind /usr usr && mount -o remount,bind,ro usr && "
	    "install -m 0755 '%s' scrotwmd", src);
	if (!srv || mkdir("/srv/live", 0755) != 0 || system(cmd) != 0)
		skip("cannot make the store root /srv/live in the namespace");
	(void)snprintf(text, sizeof(text), "%s"
	    "session_default\t\t= live\n"
	    "session_isolation[live]\t= container\n"
	    "session_rootfs[live]\t= /srv/live\n"
	    "session_uid[live]\t= 500001\n"
	    "session_daemon[live]\t= /scrotwmd\n", root_conf);
	check(root_start("", text, "Plive", log, sizeof(log)) == 0 &&
	    seen(log, "session live: launched", 0),
	    "under its monitor, with a container live on the real scrotwmd");
	check(alt("F2") == 0 && seen(log, "panel 2: open", 0),
	    "MOD+F2 opens on it");
	/* Its graph needs two of the rings' seconds: wait for it. */
	for (i = 0; i < WAIT_TENTHS && (g = cells("PF2graph",
	    F2_LIVE_GRAPH)) == 0; i++)
		tenth();
	check(g == 1, "F2's row for live has its cpu graph");
	check(run((const char *[]){ "wtype", "-k", "Return", NULL }) == 0 &&
	    seen(log, "panel 2: opening session live", 0) &&
	    inverse("PF2proc", F2_FIRST_PROC) == 1,
	    "F2 opened on live lists its processes from its cgroup");
	/*
	 * F6 asks the monitor for the sessions' images: live is in its
	 * answer, so the backup line of live, the session in focus, comes
	 * first; live, a container on a directory, has no image, so the
	 * images say so in one line.
	 */
	check(run((const char *[]){ "wtype", "-k", "Escape", "-k", "Escape",
	    NULL }) == 0 && seen(log, "panel 2: closed", 0) &&
	    alt("F6") == 0 && seen(log, "panel 6: open", 0) &&
	    (ng = f6_groups("PF6", glen)) == 4 && glen[0] == 1 &&
	    glen[ng - 1] == 1,
	    "F6 has live from DISK_STATUS: its backup line, no image row");
	/*
	 * F8's sensors from the monitor's pass (SENSOR_STATUS): this host's
	 * first hwmon, read here as the monitor reads it, makes the row F8
	 * draws, selected on open, drawn inverse: its words end in its last
	 * cells and none are past them, which the row with no monitor (34
	 * cells) does not, nor a row of another hwmon.  Its readings are
	 * read again by then: a digit more or less moves the end a cell.
	 */
	i = sensor_row_len();
	check(run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 6: closed", 0) && alt("F8") == 0 &&
	    seen(log, "panel 8: open", 0) &&
	    inverse_end("PF8end", F8_TEXT_COL + i, F8_TEXT_COL + i + 2,
	    F8_SENS_Y0(1), F8_SENS_Y1(1)) == 1 &&
	    lines(log, "bad sensor-status response") == 0,
	    "F8 draws this host's first hwmon's readings from the monitor");
	/*
	 * F9 says the ME from the monitor's FW_STATUS: its note, on this
	 * host's version, read here as the monitor reads it, wrapped as F9
	 * wraps it, its first two lines end to the cell; with no ME, "no
	 * Intel ME or AMD PSP answered" and no second line.
	 */
	sys_line("/sys/class/mei/mei0/fw_ver", text, sizeof(text));
	p = strchr(text, ':') != NULL ? strchr(text, ':') + 1 : text;
	if (text[0] != '\0') {
		(void)snprintf(note, sizeof(note), "NOTE: Intel ME is ON, "
		    "firmware %.20s: Intel's own computer in the chipset, "
		    "under the OS and the IOMMU. It reads all memory, and you "
		    "cannot turn it off. The US government can.", p);
		i = wrap_len(note, F9_NOTE_COLS, 0);
		g = wrap_len(note, F9_NOTE_COLS, 1);
	} else {
		i = (int)sizeof("  NOTE: no Intel ME or AMD PSP answered") - 1;
		g = 0;
	}
	ok = run((const char *[]){ "wtype", "-k", "Escape", NULL }) == 0 &&
	    seen(log, "panel 8: closed", 0) && alt("F9") == 0 &&
	    seen(log, "panel 9: open", 0);
	/*
	 * The note at the top of the scrolled lines, under the units'
	 * table when there are units: its header, a line each, a blank
	 * line; the line above the note blank, the line under it too.
	 */
	n = iommu_units(&kind);
	me = F9_Y(f9_said(log, "table line") + (n > 0 ? n + 2 : 0));
	nl = g > 0 ? 2 : 1;
	check(ok && f9_said(log, "table line") > 0 &&
	    cells("PF9gap", F8_TEXT_COL * 10, me - 20, 1270, me - 4) == 0 &&
	    cells("PF9me", (F8_TEXT_COL + i - 3) * 10, me,
	    (F8_TEXT_COL + i) * 10, me + 16) == 1 &&
	    cells("PF9mepast", (F8_TEXT_COL + i) * 10, me, 1270,
	    me + 16) == 0 &&
	    (g == 0 || cells("PF9me2", (F8_TEXT_COL + g - 3) * 10,
	    me + 20, (F8_TEXT_COL + g) * 10, me + 36) == 1) &&
	    cells("PF9me2past", (F8_TEXT_COL + (g > 0 ? g : 0)) * 10,
	    me + 20, 1270, me + 36) == 0 &&
	    cells("PF9gap2", F8_TEXT_COL * 10, me + 20 * nl, 1270,
	    me + 20 * nl + 16) == 0,
	    "F9 says this host's Intel ME from the monitor, its warning "
	    "between the units and the records");
	stop();
}

static void
cleanup(void)
{
	char	cmd[PATH_MAX + 32];

	stop();
	/* The test's mounts go first, then what it wrote, all its own. */
	if (in_ns) {
		(void)umount2("/srv", MNT_DETACH);
		(void)umount2("/etc", MNT_DETACH);
		(void)umount2("/run", MNT_DETACH);
	}
	if (getenv("KEEP") != NULL || work[0] == '\0')
		return;
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", work);
	(void)system(cmd);
}

/* The client next to ppm_region, in the same build directory. */
static void
beside(char *out, size_t len, const char *name)
{
	char	*sl;

	(void)strlcpy(out, ppm, len);
	if ((sl = strrchr(out, '/')) != NULL)
		(void)strlcpy(sl + 1, name, len - (size_t)(sl + 1 - out));
	else
		(void)strlcpy(out, name, len);
}

int
main(int argc, char *argv[])
{
	static const char	*tools[] = { "grim", "wtype", "wlrctl" };
	char			 which[64];
	size_t			 i;
	int			 root = 0, panels = 0, rpanels = 0;

	if (argc == 4 && strcmp(argv[3], "-r") == 0)
		root = 1;
	else if (argc == 5 && strcmp(argv[3], "-P") == 0)
		rpanels = 1;
	else if (argc == 5 && strcmp(argv[3], "-p") == 0)
		panels = 1;
	else if (argc != 3) {
		fprintf(stderr, "usage: test_guru_band swm-wl ppm_region "
		    "[-r | -p dom0-swm-wl | -P dom0-swm-wl]\n");
		return (2);
	}
	panels = panels || rpanels;
	swm = panels ? argv[4] : argv[1];
	ppm = argv[2];
	beside(tc, sizeof(tc), "wl_test_client");
	beside(lc, sizeof(lc), "wl_lock_client");
	beside(smd, sizeof(smd), "../bin/scrotwmd/scrotwmd");
	printf("=== guru band%s ===\n", root ? " (root, the monitor)" :
	    rpanels ? " (the dom0 build's panels, root, the monitor)" :
	    panels ? " (the dom0 build's panels)" : "");
	if (panels && access(swm, X_OK) != 0)
		skip("no dom0 swm-wl (make musl-dom0)");
	if (access(swm, X_OK) != 0 || access(ppm, X_OK) != 0 ||
	    access(tc, X_OK) != 0 || access(lc, X_OK) != 0)
		skip("no swm-wl, ppm_region, wl_test_client or wl_lock_client");
	for (i = 0; i < sizeof(tools) / sizeof(tools[0]); i++) {
		(void)snprintf(which, sizeof(which), "command -v %s "
		    ">/dev/null", tools[i]);
		if (system(which) != 0)
			skip("no grim, wtype or wlrctl");
	}
	(void)snprintf(work, sizeof(work), "/var/tmp/guruband.XXXXXX");
	if (mkdtemp(work) == NULL)
		skip("no work dir");
	(void)snprintf(rundir, sizeof(rundir), "%s", work);
	(void)atexit(cleanup);
	(void)signal(SIGPIPE, SIG_IGN);
	if (root)
		root_legs();
	else if (rpanels)
		root_panel_legs();
	else if (panels)
		panel_legs();
	else {
		user_legs();
		relaunch_legs();
	}
	printf("--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures != 0 || tests == 0);
}
