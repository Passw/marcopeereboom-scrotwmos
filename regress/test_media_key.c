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
 * test_media_key -- media-init's key(), the one key read at INSTALL OK
 * on metal (Esc reboots, Enter powers off), on a pty.  The function is
 * taken from the script itself, not copied.  Each leg types some bytes
 * before the question (as in a long install) and some once key() waits
 * for its key -- the pty raw with VMIN 1 -- then reads what key() said.
 *
 *   enter     Enter is 0a (the tty maps CR); Esc alone is 1b.
 *   arrow     an arrow key (Esc [ A in one write) is not a lone Esc.
 *   stale     an Enter or an Esc typed before the question is thrown
 *	       away: the key after it is the answer.
 *   sane      the tty is canonical with echo again after each read.
 */

#include <sys/wait.h>

#include <err.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MEDIA_INIT	"../scripts/appliance/media-init"
#define WAIT_MS		5000
#define POLL_NS		5000000L	/* 5 ms */

static const char	script[] =
    "eval \"$(sed -n '/^key() {/,/^}/p' \"$1\")\"; key";

static int	failures;
static int	tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond) {
		printf("  PASS: %s\n", what);
	} else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static long long
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * Run key() on a fresh pty: before is typed first, after once key()
 * waits for its key.  Its answer (the trailing newline cut) into out;
 * *sane is set if the tty came back canonical with echo.  0, or -1 if
 * key() never waited or never ended.
 */
static int
run_key(const char *before, const char *after, char *out, size_t cap,
    int *sane)
{
	struct timespec	 pause = { 0, POLL_NS };
	struct termios	 tio;
	struct pollfd	 pfd;
	long long	 end = now_ms() + WAIT_MS;
	size_t		 len = 0;
	ssize_t		 n;
	pid_t		 pid, r;
	int		 m, sl, po[2], st, ok = 1;
	char		*name;

	out[0] = '\0';
	*sane = 0;
	if (openpty(&m, &sl, NULL, NULL, NULL) != 0)
		err(1, "openpty");
	if ((name = ttyname(sl)) == NULL)
		err(1, "ttyname");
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

	/* key() waits for its key: raw, one byte, no timer. */
	while (ok && (tcgetattr(sl, &tio) != 0 ||
	    (tio.c_lflag & ICANON) != 0 || tio.c_cc[VMIN] != 1 ||
	    tio.c_cc[VTIME] != 0)) {
		ok = now_ms() < end;
		(void)nanosleep(&pause, NULL);
	}
	if (ok && write(m, after, strlen(after)) != (ssize_t)strlen(after))
		ok = 0;

	/* Its answer, to the pipe's end. */
	pfd.fd = po[0];
	pfd.events = POLLIN;
	while (now_ms() < end) {
		if (poll(&pfd, 1, 100) <= 0)
			continue;
		if (len + 1 >= cap ||
		    (n = read(po[0], out + len, cap - 1 - len)) <= 0)
			break;
		len += (size_t)n;
	}
	out[len] = '\0';
	out[strcspn(out, "\n")] = '\0';
	/* Its end: the pipe can close a moment before the shell exits. */
	while ((r = waitpid(pid, &st, WNOHANG)) == 0 && now_ms() < end)
		(void)nanosleep(&pause, NULL);
	if (r != pid) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &st, 0);
		ok = 0;
	}
	if (tcgetattr(sl, &tio) == 0)
		*sane = (tio.c_lflag & (ICANON | ECHO)) == (ICANON | ECHO);
	(void)close(po[0]);
	(void)close(m);
	(void)close(sl);
	return (ok ? 0 : -1);
}

/*
 * Does key() open $TTY once, and read and set it on that one descriptor?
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
	if ((k = strstr(buf, "\nkey() {\n")) == NULL ||
	    (e = strstr(k, "\n}\n")) == NULL)
		return (0);
	*e = '\0';
	for (p = k; (p = strstr(p, "\"$TTY\"")) != NULL; p++)
		seen++;
	return (seen == 1 && strstr(k, "exec 3< \"$TTY\"") != NULL);
}

int
main(void)
{
	static const struct {
		const char	*before, *after, *want, *what;
	} legs[] = {
		{ "", "\r", "0a", "Enter is 0a" },
		{ "", "\033", "1b", "Esc alone is 1b" },
		{ "", "\033[A", "1b+", "an arrow (Esc [ A) is not a lone Esc" },
		{ "", "\033OP", "1b+", "F1 (Esc O P) is not a lone Esc" },
		{ "\r", "\033", "1b", "an Enter typed before the question "
		    "is thrown away" },
		{ "\033", "\r", "0a", "an Esc typed before the question "
		    "is thrown away" },
		{ "x\033[Ay\r", "\033", "1b", "a line typed before the "
		    "question is thrown away" },
	};
	char	out[64], what[256];
	size_t	i;
	int	sane, rc;

	if (access(MEDIA_INIT, R_OK) != 0)
		err(1, "%s", MEDIA_INIT);
	printf("=== media-init key(): Esc reboots, Enter powers off ===\n");
	check(tty_opened_once(), "key() opens the tty once: a virtual console's "
	    "settings go back to cooked at its last close");
	for (i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) {
		rc = run_key(legs[i].before, legs[i].after, out, sizeof(out),
		    &sane);
		(void)snprintf(what, sizeof(what), "%s (said \"%s\")",
		    legs[i].what, out);
		check(rc == 0 && strcmp(out, legs[i].want) == 0, what);
		(void)snprintf(what, sizeof(what), "the tty is sane after: "
		    "%s", legs[i].what);
		check(rc == 0 && sane, what);
	}
	printf("test_media_key: %d tests, %d failed\n", tests, failures);
	return (failures != 0);
}
