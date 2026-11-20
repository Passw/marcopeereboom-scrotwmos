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
#include "lib/libsession/mon_place.h"	/* place_net_parse */
#include "lib/libsession/session.h"	/* SESSION_POINTS_ROOT */
#include "bin/ttd/ttd.h"

#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/*
 * swmtool, by root's PATH: a byol's /usr/local/bin, the media's
 * /opt/scrotwmos/bin.  It lays a staged root's kernels on the ESP, and
 * runs the install tt restore is.
 */
#define TT_SWMTOOL	"swmtool"
#define TT_SECRET	(KEYS_PLACE_PASS_MAX + 1)

static volatile sig_atomic_t	quit;
static struct tt_child		child;
/* The terminal as it was, while a secret's echo is off. */
static struct termios		tty_was;
static volatile sig_atomic_t	tty_off;
/* The place's password, again, and an SMB account's: wiped at the end. */
static char			pass[TT_SECRET], again[TT_SECRET];
static char			cred[TT_SECRET];

static void
tt_signal(int sig)
{
	/* A secret's prompt: the terminal's echo back, then the end. */
	if (tty_off) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &tty_was);
		_exit(1);
	}
	quit = 1;
}

static pid_t
tt_place_start(int dfd, int pfd, int reach, uint32_t kind, uint32_t place,
    int *bus)
{
	return (tt_child_job(&child, dfd, pfd, bus));
}

static void
tt_place_end(void)
{
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: tt status|on|off|take|delete|copy\n"
	    "       tt mount|umount YYYYMMDDTHHZ\n"
	    "       tt back YYYYMMDDTHHZ|undo\n"
	    "       tt place DISK|nfs:IP:/EXPORT|smb://[USER@]IP/SHARE\n"
	    "       tt restore [install option ...] ANSWER-FILE\n");
	exit(2);
}

/*
 * tt restore: byol's install from a place, its place read
 * on the metal, as every tt verb is: swmtool install --on-metal, whose
 * restore step forks its place children before it reads a secret.  The
 * one install, the one restore; ttvm's when the box has KVM (swmtool
 * install alone).  No return.
 */
static void
tt_restore(int argc, char *argv[])
{
	static char	  sw[] = TT_SWMTOOL, in[] = "install";
	static char	  om[] = "--on-metal";
	char		**av;
	int		  i;

	if (argc < 3)
		usage();
	if ((av = calloc((size_t)argc + 2, sizeof(*av))) == NULL)
		err(1, "calloc");
	av[0] = sw;
	av[1] = in;
	av[2] = om;
	for (i = 2; i < argc; i++)
		av[i + 1] = argv[i];
	execvp(av[0], av);
	err(1, "%s", TT_SWMTOOL);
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
	struct termios	 raw;
	size_t		 n = 0;
	int		 c, bad = 0;

	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &tty_was) == 0) {
		fprintf(stderr, "%s: ", prompt);
		raw = tty_was;
		raw.c_lflag &= ~(tcflag_t)ECHO;
		tty_off = 1;
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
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
		fprintf(stderr, "\n");
	}
	if (n == 0 || bad) {
		explicit_bzero(buf, TT_SECRET);
		return (-1);
	}
	return (0);
}

/*
 * tt place's secrets: the place's password, a new one, twice on a
 * terminal; an SMB place's account's.  *smb said.  0, or -1 said.
 */
static int
tt_place_secrets(const char *where, int *smb)
{
	char		 addr[KEYS_PLACE_ADDR_MAX], user[KEYS_PLACE_USER_MAX];
	const char	*why;
	uint32_t	 kind = 0;
	int		 tty = isatty(STDIN_FILENO);

	if (place_net_parse(where, "", &kind, addr, sizeof(addr), user,
	    sizeof(user), &why) < 0) {
		warnx("place: %s: %s", where, why);
		return (-1);
	}
	*smb = kind == KEYS_PLACE_SMB;
	if (tt_secret("The place's password", pass) != 0 ||
	    (tty && (tt_secret("Again", again) != 0 ||
	    strcmp(pass, again) != 0)) ||
	    (*smb && tt_secret("The account's password", cred) != 0)) {
		warnx("place: no password, a bad one, or two that differ");
		return (-1);
	}
	return (0);
}

/* What libtt started, run to its end, or to a signal. */
static void
tt_run(struct tt *t)
{
	for (;;) {
		tt_byol_reap(t);
		tt_tick(t);
		if (tt_idle(t) || quit)
			return;
		(void)poll(NULL, 0, 200);
	}
}

/*
 * A point mounted by an earlier run (its map's removal deferred, done at
 * the unmount, tt_open_drop): unmounted.  This run's libtt knows none.
 * 0, or 1 refused, said.
 */
static int
tt_umount(const char *arg)
{
	char	p[PATH_MAX];
	time_t	hour;

	if (points_hour_parse(arg, &hour) != 0) {
		printf("refused: %s: not an hour (YYYYMMDDTHHZ)\n", arg);
		return (1);
	}
	(void)snprintf(p, sizeof(p), SESSION_POINTS_ROOT "/%s", arg);
	if (umount2(p, UMOUNT_NOFOLLOW) != 0) {
		printf("refused: %s: %s\n", p, strerror(errno));
		return (1);
	}
	(void)rmdir(p);
	printf("ok: %s unmounted\n", p);
	return (0);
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
tt_do(struct tt *t, const char *verb, char *cmd, int smb)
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
		rc = tt_byol_do(t, stdout, cmd, pass, smb ? cred : NULL) != 0;
	tt_run(t);
	if (rc == 0 && job) {
		(void)strlcpy(cmd, "status", TTD_LINE);
		(void)tt_byol_do(t, stdout, cmd, NULL, NULL);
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
		.place_end = tt_place_end,
		.quit = &quit,
	};
	struct sigaction	 sa;
	struct tt		*t;
	char			 cmd[TTD_LINE];
	size_t			 i;
	int			 rc, smb = 0;

	if (argc >= 2 && strcmp(argv[1], "restore") == 0)
		tt_restore(argc, argv);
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
	if (strcmp(argv[1], "umount") == 0)
		return (tt_umount(argv[2]));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = tt_signal;
	sa.sa_flags = SA_RESTART;
	(void)sigemptyset(&sa.sa_mask);
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0 ||
	    signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "sigaction");
	/* The place children first: nothing of a key in their memory. */
	if (tt_child_fork(&child) != 0)
		return (1);
	b.on_demand = strcmp(argv[1], "copy") != 0 &&
	    strcmp(argv[1], "place") != 0;
	if ((t = tt_byol_open(&b)) == NULL) {
		tt_child_end(&child);
		errx(1, "no time travel");
	}
	(void)setvbuf(stdin, NULL, _IONBF, 0);	/* no stdio copy of a secret */
	if (strcmp(argv[1], "place") == 0 && tt_place_secrets(argv[2],
	    &smb) != 0)
		rc = 1;
	else {
		explicit_bzero(again, sizeof(again));
		tt_byol_points(0);
		rc = tt_do(t, argv[1], cmd, smb);
	}
	explicit_bzero(pass, sizeof(pass));
	explicit_bzero(again, sizeof(again));
	explicit_bzero(cred, sizeof(cred));
	tt_byol_close(t);
	tt_child_end(&child);
	return (rc);
}
