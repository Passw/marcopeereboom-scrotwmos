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
 * test_media_done -- media-init's done_ask(), the question at INSTALL OK
 * and UPDATE OK on metal: "Exit to (S)hell, (H)alt or (R)eboot?
 * [r]", on a pty.  The functions are taken from the script itself,
 * not copied; the reboot, the power off and the shell are stand-ins that
 * say which ran.  Each leg types some bytes before the question (as in a
 * long install) and one answer each time line() waits for its line, then
 * reads what ran.
 *
 * line() leaves the tty sane (echo on) when it waits; the pty starts with
 * the echo off, and the harness turns it off again before each answer, so
 * echo on means line() threw away what came before and waits.
 *
 *   answers   Enter, r and reboot reboot; h, halt and shutdown power
 *	       off.
 *   shell     s and shell run the shell, and the question is asked
 *	       again.
 *   again     any other answer asks again.
 *   stale     an Enter or a line typed before the question is thrown
 *	       away: the answer after it counts.
 *   sane      the tty is canonical after (the echo is the harness's).
 *
 * And update_now(), the task update, with this binary as swmtool (run
 * by that name): a password prompt as ask_secret's, Ctrl-C caught,
 * "banana12" taken, any other "wrong password" and asked again.
 *   again     a wrong password, then the right one: "Update complete."
 *	       on the screen, and the question.
 *   ctrl-c    Ctrl-C at the password: "Stopped.", a shell, then back to
 *	       the wizard; swmtool's exit 3, nothing written.
 */

#include <sys/wait.h>

#include <err.h>
#include <libgen.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>

#include "tally.h"

#define MEDIA_INIT	"../scripts/appliance/media-init"
#define PROMPT		"Exit to (S)hell, (H)alt or (R)eboot? [r] "
#define PW_PROMPT	"Password? (will not echo) "
#define WAIT_MS		5000
#define POLL_NS		5000000L	/* 5 ms */
#define ANSWERS_MAX	3

static const char	done_script[] =
    "eval \"$(sed -n '/^line() {/,/^}/p; /^show() {/,/^}/p;"
    " /^no_answer() {/,/^}/p; /^done_ask() {/,/^}/p' \"$1\")\"\n"
    "exec 9>&1\n"
    "tell() { :; }\n"
    "say() { printf '%s\\n' \"${2-$1}\" > \"$TTY\"; }\n"
    "reboot_now() { echo reboot >&9; exit 0; }\n"
    "off() { echo shutdown >&9; exit 0; }\n"
    "setsid() { echo shell >&9; }\n"
    "done_ask 'INSTALL OK'\n";

/*
 * update_now() and what it runs, from the script; /run/ a directory of
 * the test's ($RUN), swmtool this binary on PATH.  What ran to fd 9.
 */
static const char	update_script[] =
    "eval \"$(sed -n '/^line() {/,/^}/p; /^show() {/,/^}/p;"
    " /^no_answer() {/,/^}/p; /^done_ask() {/,/^}/p;"
    " /^stopped() {/,/^}/p; /^update_failed() {/,/^}/p;"
    " /^update_now() {/,/^}/p' \"$1\" | sed \"s|/run/|$RUN/|g\")\"\n"
    "exec 9>&1\n"
    "NOTHING=3\n"
    "LOG=$RUN/log\n"
    "tell() { :; }\n"
    "say() { printf '%s\\n' \"${2-$1}\" > \"$TTY\"; }\n"
    "reboot_now() { echo reboot >&9; exit 0; }\n"
    "off() { echo shutdown >&9; exit 0; }\n"
    "setsid() { echo shell >&9; }\n"
    "update_now\n"
    "echo wizard >&9\n";

/* swmtool's stand-in: a password asked as ask_secret asks it. */
static volatile sig_atomic_t	got_int;

static void
on_int(int sig)
{
	(void)sig;
	got_int = 1;
}

static int
swmtool(void)
{
	struct sigaction	sa;
	struct termios		tio, off;
	char			l[128];
	size_t			n;
	int			c = EOF, tty = tcgetattr(STDIN_FILENO, &tio) == 0;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_int;
	(void)sigaction(SIGINT, &sa, NULL);	/* no SA_RESTART */
	off = tio;
	off.c_lflag &= ~(tcflag_t)ECHO;
	for (;;) {
		if (tty)
			(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &off);
		printf(PW_PROMPT);
		(void)fflush(stdout);
		n = 0;
		while (!got_int && (c = getchar()) != EOF && c != '\n')
			if (n + 1 < sizeof(l))
				l[n++] = (char)c;
		l[n] = '\0';
		if (c == EOF && n == 0 && !got_int)
			return (3);
		if (tty)
			(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &tio);
		printf("\n");
		if (got_int) {
			printf("interrupted: nothing taken\n");
			return (3);
		}
		if (strcmp(l, "banana12") == 0)
			return (0);
		printf("swmtool: wrong password\n");
	}
}

/* The last run's screen. */
static char	last[8192];

/* What the screen said: appended from the pty's master, nothing waited. */
static void
drain(int m, char *scr, size_t cap, size_t *len)
{
	ssize_t	n;

	while (*len + 1 < cap &&
	    (n = read(m, scr + *len, cap - 1 - *len)) > 0)
		*len += (size_t)n;
	scr[*len] = '\0';
}

static size_t
pw_prompts(const char *scr)
{
	const char	*p;
	size_t		 n = 0;

	for (p = scr; (p = strstr(p, PW_PROMPT)) != NULL; p++)
		n++;
	return (n);
}

static int
prompts(const char *scr)
{
	const char	*p;
	int		 n = 0;

	for (p = scr; (p = strstr(p, PROMPT)) != NULL; p++)
		n++;
	return (n);
}

/*
 * Run done_ask() on a fresh pty: before is typed first, then each answer
 * once line() waits.  What ran (its lines, ',' between) into out; the
 * prompts the screen showed into *asked; *sane set if the tty came back
 * canonical (its echo the harness turned off).  0, or -1 if line() never waited or the script
 * never ended.
 */
static int
run_done(const char *script, const char *before, const char *const *answers,
    char *out, size_t cap, int *asked, int *sane)
{
	struct timespec	 pause = { 0, POLL_NS };
	struct termios	 tio;
	struct pollfd	 pfd;
	long long	 end = now_ms() + WAIT_MS;
	static char	 scr[8192];
	size_t		 len = 0, slen = 0, i, pw = 0;
	ssize_t		 n;
	pid_t		 pid, r;
	int		 m, sl, po[2], st, ok = 1;
	char		*name;

	out[0] = scr[0] = '\0';
	*sane = 0;
	*asked = 0;
	if (openpty(&m, &sl, NULL, NULL, NULL) != 0)
		err(1, "openpty");
	if ((name = ttyname(sl)) == NULL)
		err(1, "ttyname");
	if (fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK) != 0)
		err(1, "fcntl");
	if (tcgetattr(sl, &tio) != 0)
		err(1, "tcgetattr");
	tio.c_lflag &= ~ECHO;
	if (tcsetattr(sl, TCSANOW, &tio) != 0)
		err(1, "tcsetattr");
	if (pipe(po) != 0)
		err(1, "pipe");
	if (*before != '\0' &&
	    write(m, before, strlen(before)) != (ssize_t)strlen(before))
		err(1, "write before");
	(void)fflush(NULL);
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (pid == 0) {
		if (setenv("TTY", name, 1) != 0 ||
		    dup2(po[1], STDOUT_FILENO) < 0)
			_exit(127);
		closefrom(STDERR_FILENO + 1);
		execl("/bin/sh", "sh", "-c", script, "sh", MEDIA_INIT,
		    (char *)NULL);
		_exit(127);
	}
	(void)close(po[1]);

	for (i = 0; ok && answers[i] != NULL; i++) {
		const char	*a = answers[i];

		/* "P:": at swmtool's next password prompt. */
		if (strncmp(a, "P:", 2) == 0) {
			pw++;
			while (ok && pw_prompts(scr) < pw) {
				drain(m, scr, sizeof(scr), &slen);
				ok = now_ms() < end;
				(void)nanosleep(&pause, NULL);
			}
			a += 2;
			if (ok && write(m, a, strlen(a)) != (ssize_t)strlen(a))
				ok = 0;
			continue;
		}
		/* line() waits: the echo back on. */
		while (ok && (tcgetattr(sl, &tio) != 0 ||
		    (tio.c_lflag & (ICANON | ECHO)) != (ICANON | ECHO))) {
			drain(m, scr, sizeof(scr), &slen);
			ok = now_ms() < end;
			(void)nanosleep(&pause, NULL);
		}
		tio.c_lflag &= ~ECHO;
		if (ok && (tcsetattr(sl, TCSANOW, &tio) != 0 ||
		    write(m, a, strlen(a)) != (ssize_t)strlen(a)))
			ok = 0;
	}

	/* What ran, to the pipe's end. */
	pfd.fd = po[0];
	pfd.events = POLLIN;
	while (now_ms() < end) {
		drain(m, scr, sizeof(scr), &slen);
		if (poll(&pfd, 1, 100) <= 0)
			continue;
		if (len + 1 >= cap ||
		    (n = read(po[0], out + len, cap - 1 - len)) <= 0)
			break;
		len += (size_t)n;
	}
	while (len > 0 && out[len - 1] == '\n')
		len--;
	out[len] = '\0';
	for (i = 0; i < len; i++)
		if (out[i] == '\n')
			out[i] = ',';
	/* Its end: the pipe can close a moment before the shell exits. */
	while ((r = waitpid(pid, &st, WNOHANG)) == 0 && now_ms() < end)
		(void)nanosleep(&pause, NULL);
	if (r != pid) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &st, 0);
		ok = 0;
	}
	drain(m, scr, sizeof(scr), &slen);
	*asked = prompts(scr);
	(void)snprintf(last, sizeof(last), "%s", scr);
	if (tcgetattr(sl, &tio) == 0)
		*sane = (tio.c_lflag & ICANON) != 0;
	(void)close(po[0]);
	(void)close(m);
	(void)close(sl);
	return (ok ? 0 : -1);
}

/*
 * Does line() open $TTY once, and read and set it on that one descriptor?
 * A virtual console resets its termios at its last close (the VT driver),
 * so a stty in an open of its own is undone as it exits -- on metal, not
 * on the pty the legs below run on, which keeps its settings.  1 if so.
 */
static int
tty_opened_once(void)
{
	char	buf[65536], *k, *e, *p;
	FILE	*f;
	size_t	n;
	int	seen = 0;

	if ((f = fopen(MEDIA_INIT, "re")) == NULL)
		return (0);
	n = fread(buf, 1, sizeof(buf) - 1, f);
	(void)fclose(f);
	buf[n] = '\0';
	if ((k = strstr(buf, "\nline() {\n")) == NULL ||
	    (e = strstr(k, "\n}\n")) == NULL)
		return (0);
	*e = '\0';
	for (p = k; (p = strstr(p, "\"$TTY\"")) != NULL; p++)
		seen++;
	return (seen == 1 && strstr(k, "exec 3< \"$TTY\"") != NULL);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char	*before;
		const char	*answers[ANSWERS_MAX + 1];
		const char	*want, *what;
		int		 asked;
	} legs[] = {
		{ "", { "\r", NULL }, "reboot", "Enter reboots", 1 },
		{ "", { "reboot\r", NULL }, "reboot", "reboot reboots", 1 },
		{ "", { "shutdown\r", NULL }, "shutdown",
		    "shutdown powers off", 1 },
		{ "", { "shell\r", "\r", NULL }, "shell,reboot",
		    "shell runs a shell, then asks again", 2 },
		{ "", { "r\r", NULL }, "reboot", "r reboots", 1 },
		{ "", { "h\r", NULL }, "shutdown", "h powers off", 1 },
		{ "", { "halt\r", NULL }, "shutdown", "halt powers off", 1 },
		{ "", { "s\r", "\r", NULL }, "shell,reboot",
		    "s runs a shell, then asks again", 2 },
		{ "", { "bogus\r", "shutdown\r", NULL }, "shutdown",
		    "any other answer said, asked again", 2 },
		{ "\r", { "shutdown\r", NULL }, "shutdown",
		    "an Enter typed before the question is thrown away", 1 },
		{ "x\033[Ay\r", { "shutdown\r", NULL }, "shutdown",
		    "a line typed before the question is thrown away", 1 },
	};
	static const char *const	bogus[] = { "bogus\r", "r\r", NULL };
	static const char *const	again[] = { "P:wrong-one\n",
	    "P:banana12\n", "\r", NULL }, *intr[] = { "P:\003", NULL };
	char	out[64], what[256], dir[] = "/var/tmp/media-done.XXXXXX";
	char	self[PATH_MAX], p[PATH_MAX + 32], path[PATH_MAX * 2];
	size_t	i;
	int	sane, asked, rc;

	if (argc > 0 && strcmp(basename(argv[0]), "swmtool") == 0)
		return (swmtool());
	tally_plan(39);
	if (access(MEDIA_INIT, R_OK) != 0)
		err(1, "%s", MEDIA_INIT);
	printf("=== media-init done_ask(): reboot, shell, shutdown ===\n");
	tally_check(tty_opened_once(),
	    "line() opens the tty once: a virtual console's "
	    "settings go back to cooked at its last close");
	for (i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) {
		rc = run_done(done_script, legs[i].before, legs[i].answers, out,
		    sizeof(out), &asked, &sane);
		(void)snprintf(what, sizeof(what), "%s (ran \"%s\")",
		    legs[i].what, out);
		tally_check(rc == 0 && strcmp(out, legs[i].want) == 0,
		    "%s", what);
		(void)snprintf(what, sizeof(what), "asked %d time(s), want "
		    "%d: %s", asked, legs[i].asked, legs[i].what);
		tally_check(rc == 0 && asked == legs[i].asked, "%s", what);
		(void)snprintf(what, sizeof(what), "the tty is sane after: "
		    "%s", legs[i].what);
		tally_check(rc == 0 && sane, "%s", what);
	}
	rc = run_done(done_script, "", bogus, out, sizeof(out), &asked, &sane);
	tally_check(rc == 0 && strcmp(out, "reboot") == 0 && strstr(last,
	    "'bogus' is not an answer. Type s, h or r.") != NULL,
	    "another answer said, with the answers taken");

	/* update_now(): this binary as swmtool, /run/ a directory. */
	printf("=== media-init update_now(): wrong password, Ctrl-C ===\n");
	if (realpath("/proc/self/exe", self) == NULL || mkdtemp(dir) == NULL)
		err(1, "realpath, or mkdtemp");
	(void)snprintf(p, sizeof(p), "%s/swmtool", dir);
	if (symlink(self, p) != 0)
		err(1, "symlink %s", p);
	(void)snprintf(path, sizeof(path), "%s:%s", dir,
	    getenv("PATH") != NULL ? getenv("PATH") : "/usr/bin:/bin");
	if (setenv("PATH", path, 1) != 0 || setenv("RUN", dir, 1) != 0)
		err(1, "setenv");
	rc = run_done(update_script, "", again, out, sizeof(out), &asked,
	    &sane);
	tally_check(rc == 0 && strcmp(out, "reboot") == 0 &&
	    strstr(last, "Update complete.") != NULL,
	    "wrong password, then right: Update complete., the exit asked "
	    "(ran \"%s\")", out);
	tally_check(rc == 0 && strstr(last, "swmtool: wrong password") !=
	    NULL && pw_prompts(last) == 2,
	    "wrong password said, asked again");
	rc = run_done(update_script, "", intr, out, sizeof(out), &asked,
	    &sane);
	tally_check(rc == 0 && strcmp(out, "shell,wizard") == 0,
	    "Ctrl-C at password: shell, then wizard (ran \"%s\")", out);
	tally_check(rc == 0 && strstr(last,
	    "Stopped. Nothing was written.") != NULL &&
	    strstr(last, "Update failed") == NULL,
	    "Ctrl-C at password: stopped, nothing written");
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/log", dir);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/urc", dir);
	(void)unlink(p);
	(void)rmdir(dir);
	return (tally_done());
}
