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
 * tt -- byol's time travel, bare (doc/design-byol-timetravel.md, "The
 * tools"): libtt's byol host (lib/libtt/byol.c) in this process, no
 * daemon, no VM.  A run does its command and what that starts, to its
 * end: a point only when asked (tt take), and tt copy is ttd's hourly
 * pass (the hour's point, then a copy to the place), cron's to run.  tt
 * place's run is one too: the place made, its first copy.  A place's
 * job runs in a place child (lib/libtt/child.c), forked before the key
 * is read: the kernel that holds the key parses the place.  One writer:
 * tt refuses while ttd runs (swmtool tt is its way in) or another tt
 * does.
 *
 * Exit: 0 done, 1 refused or failed (a point not made, a place's job
 * that failed), 2 usage, 3 ttd or another tt runs.
 */

#include "lib/libtt/byol.h"
#include "lib/libtt/child.h"
#include "lib/libsession/mon_points.h"	/* points_hour_parse */
#include "lib/libkeys/keys.h"		/* KEYS_PLACE_PASS_MAX */
#include "lib/libsession/session.h"	/* SESSION_POINTS_ROOT */
#include "bin/ttd/ttd.h"

#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/*
 * swmtool, by root's PATH: a byol's /usr/local/bin, the media's
 * /opt/scrotwmos/bin.  It lays a staged root's kernels on the ESP.
 */
#define TT_SWMTOOL	"swmtool"
#define TT_SECRET	(KEYS_PLACE_PASS_MAX + 1)

static volatile sig_atomic_t	quit;
static struct tt_child		child;
/* The terminal as it was, while a secret's echo is off. */
static struct termios		tty_was;
static volatile sig_atomic_t	tty_off;
/*
 * The place's password, and again: on secrets' pages (tt_byol_secret,
 * WIPEONFORK), so no child of a job holds them; wiped at the end.
 */
static char			*pass, *again;

static void
tt_signal(int sig)
{
	/* A secret's prompt (SIGQUIT too): the echo back, then the end. */
	if (tty_off) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &tty_was);
		_exit(1);
	}
	quit = 1;
}

static pid_t
tt_place_start(int sfd, int pfd, int *bus)
{
	return (tt_child_job(&child, sfd, pfd, bus));
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: tt status|on|off|take|delete|copy\n"
	    "       tt mount|umount YYYYMMDDTHHZ\n"
	    "       tt back YYYYMMDDTHHZ|undo\n"
	    "       tt place DIR\n");
	exit(2);
}

/* 1: ttd answers on its socket. */
static int
tt_ttd_runs(void)
{
	struct sockaddr_un	sun;
	int			s, up;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, TTD_SOCKET, sizeof(sun.sun_path));
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return (0);
	up = connect(s, (struct sockaddr *)&sun, sizeof(sun)) == 0;
	(void)close(s);
	return (up);
}

/* One writer (byol.h TT_LOCK): 0, or 3 said. */
static int
tt_alone(void)
{
	if (tt_ttd_runs()) {
		warnx("ttd runs: swmtool tt is its way in");
		return (3);
	}
	if (tt_byol_lock() != 0) {
		warnx("%s: ttd or another tt runs", TT_LOCK);
		return (3);
	}
	return (0);
}

/*
 * A secret off stdin, a line, into buf (TT_SECRET): echo off on a
 * terminal, the prompt said there, the echo back at a signal.  0, or -1
 * (none, too long, or a NUL in it).
 */
static int
tt_secret(const char *prompt, char *buf)
{
	struct sigaction	 sa, old_quit;
	struct termios		 raw;
	size_t			 n = 0;
	int			 c, bad = 0;

	/* The echo off before the prompt: a key typed at it is not shown. */
	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &tty_was) == 0) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = tt_signal;
		(void)sigemptyset(&sa.sa_mask);
		(void)sigaction(SIGQUIT, &sa, &old_quit);
		raw = tty_was;
		raw.c_lflag &= ~(tcflag_t)ECHO;
		tty_off = 1;
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
		fprintf(stderr, "%s: ", prompt);
	}
	while ((c = getchar()) != EOF && c != '\n')
		if (c == '\0' || n == TT_SECRET - 1)
			bad = 1;	/* read to its end, refused */
		else
			buf[n++] = (char)c;
	buf[n] = '\0';
	if (tty_off) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &tty_was);
		tty_off = 0;
		(void)sigaction(SIGQUIT, &old_quit, NULL);
		fprintf(stderr, "\n");
	}
	if (n == 0 || bad) {
		explicit_bzero(buf, TT_SECRET);
		return (-1);
	}
	return (0);
}

/*
 * tt place's secret: the place's password, a new one, twice on a
 * terminal.  0, or -1 said.
 */
static int
tt_place_secret(void)
{
	if (tt_secret("The place's password", pass) != 0 ||
	    (isatty(STDIN_FILENO) && (tt_secret("Again", again) != 0 ||
	    strcmp(pass, again) != 0))) {
		warnx("place: no password, a bad one, or two that differ");
		return (-1);
	}
	return (0);
}

/* What libtt started, run to its end, or to a signal. */
static void
tt_run(struct tt *t)
{
	struct pollfd	pfd[TT_FDS];

	tt_tick(t);
	while (!tt_idle(t) && !quit)
		(void)tt_byol_wait(t, pfd, 0, 0);
}

/*
 * A rollback staged: the ESP its root's kernels, by swmtool (swmtool tt
 * back's, byol_back_kernels).  0, or 1: not laid (swmtool said why).
 */
static int
tt_back_kernels(void)
{
	pid_t	pid;
	int	st;

	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		execlp(TT_SWMTOOL, "swmtool", "store", "kernels",
		    (char *)NULL);
		warn("%s", TT_SWMTOOL);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)
		return (1);
	return (0);
}

/*
 * The run: what is due first (tt copy's; the record read), the command,
 * what it started, to its end; the status after a place's job.  Its
 * exit.
 */
static int
tt_do(struct tt *t, const char *verb, char *cmd)
{
	int	job = strcmp(verb, "copy") == 0 || strcmp(verb, "place") == 0;
	int	rc = 0;

	tt_run(t);
	/* A signal ends the run: no command after it. */
	if (quit) {
		printf("refused: stopped by a signal\n");
		return (1);
	}
	if (strcmp(verb, "copy") != 0)
		rc = tt_byol_do(t, stdout, cmd, pass) != 0;
	tt_run(t);
	if (rc == 0 && job) {
		(void)strlcpy(cmd, "status", TTD_LINE);
		(void)tt_byol_do(t, stdout, cmd, NULL);
		rc = tt_byol_place_ok(t) != 0;
	}
	if (rc == 0 && strcmp(verb, "take") == 0 && !tt_byol_hour_taken(t)) {
		printf("failed: no point of this hour\n");
		rc = 1;
	}
	if (rc == 0 && strcmp(verb, "back") == 0)
		rc = tt_back_kernels();
	return (rc);
}

int
main(int argc, char *argv[])
{
	static const struct {
		const char	*name;
		int		 argc;	/* 3: an argument after it */
	}			 cmds[] = {
		{ "status", 2 }, { "on", 2 }, { "off", 2 }, { "take", 2 },
		{ "delete", 2 }, { "copy", 2 }, { "mount", 3 },
		{ "umount", 3 }, { "back", 3 }, { "place", 3 }
	};
	struct tt_byol		 b = {
		.place_start = tt_place_start,
		.quit = &quit,
	};
	struct sigaction	 sa;
	struct tt		*t;
	char			 cmd[TTD_LINE];
	size_t			 i;
	int			 rc;

	for (i = 0; argc >= 2 && i < sizeof(cmds) / sizeof(cmds[0]); i++)
		if (strcmp(argv[1], cmds[i].name) == 0)
			break;
	if (i == sizeof(cmds) / sizeof(cmds[0]) || argc != cmds[i].argc ||
	    (size_t)snprintf(cmd, sizeof(cmd), "%s%s%s", argv[1],
	    argc == 3 ? " " : "", argc == 3 ? argv[2] : "") >= sizeof(cmd))
		usage();
	if (geteuid() != 0)
		errx(1, "root's");
	if ((rc = tt_alone()) != 0)
		return (rc);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = tt_signal;
	sa.sa_flags = SA_RESTART;
	(void)sigemptyset(&sa.sa_mask);
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0 ||
	    signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "sigaction");
	/* The place children first: nothing of a key in their memory. */
	if (tt_child_fork(&child, TT_CHILD_JOBS) != 0)
		return (1);
	b.on_demand = strcmp(argv[1], "copy") != 0 &&
	    strcmp(argv[1], "place") != 0;
	if ((t = tt_byol_open(&b)) == NULL) {
		tt_child_end(&child);
		errx(1, "no time travel");
	}
	(void)setvbuf(stdin, NULL, _IONBF, 0);	/* no stdio copy of a secret */
	if ((pass = tt_byol_secret(TT_SECRET)) == NULL ||
	    (again = tt_byol_secret(TT_SECRET)) == NULL)
		rc = 1;
	else if (strcmp(argv[1], "place") == 0 && tt_place_secret() != 0)
		rc = 1;
	else {
		explicit_bzero(again, TT_SECRET);
		tt_byol_points(0);
		rc = tt_do(t, argv[1], cmd);
	}
	if (pass != NULL)
		explicit_bzero(pass, TT_SECRET);
	if (again != NULL)
		explicit_bzero(again, TT_SECRET);
	tt_byol_close(t);
	tt_child_end(&child);
	return (rc);
}
