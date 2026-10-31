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
 * test_wl_log -- the compositors' wlroots log sink (bin/swm-wl/wl_log.c)
 * writes each line whole, in one write: the kernel log makes each write a
 * line.  stderr is a packet socket here, which keeps each write's bounds
 * as the kernel log does.
 */

#include "bin/swm-wl/wl_log.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

/* The next write, NUL-ended, its length; -1 for none. */
static ssize_t
next(int fd, char *buf, size_t len)
{
	ssize_t	n;

	n = recv(fd, buf, len - 1, MSG_DONTWAIT);
	buf[n > 0 ? n : 0] = '\0';
	return (n);
}

int
main(void)
{
	char	buf[4096], longer[2000];
	ssize_t	n;
	int	sv[2], saved, out, keep;

	printf("=== test_wl_log ===\n");
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 ||
	    (saved = dup(STDERR_FILENO)) < 0 ||
	    dup2(sv[0], STDERR_FILENO) < 0)
		return (1);
	memset(longer, 'x', sizeof(longer) - 1);
	longer[sizeof(longer) - 1] = '\0';

	wlr_log_init(WLR_INFO, swm_wlr_log);
	wlr_log(WLR_INFO, "surface %d committed", 4);
	wlr_log(WLR_ERROR, "two\nlines");
	wlr_log(WLR_INFO, "%s", longer);
	wlr_log(WLR_DEBUG, "below the verbosity");
	(void)dup2(saved, STDERR_FILENO);

	n = next(sv[1], buf, sizeof(buf));
	check(n > 0 && strstr(buf, ": [INFO] [") != NULL &&
	    strstr(buf, "] surface 4 committed\n") != NULL &&
	    strchr(buf, '\n') == buf + n - 1,
	    "one write: \"prog: [INFO] [file:line] text\", its newline last");
	n = next(sv[1], buf, sizeof(buf));
	check(n > 0 && strstr(buf, ": [ERROR] [") != NULL &&
	    strstr(buf, "] two lines\n") != NULL,
	    "a newline in the text is a space: one line");
	n = next(sv[1], buf, sizeof(buf));
	check(n == 1024 && buf[n - 1] == '\n' && strchr(buf, '\n') ==
	    buf + n - 1, "a line past 1024 bytes is cut to 1024, newline kept");
	check(next(sv[1], buf, sizeof(buf)) < 0,
	    "no write for a line below the verbosity");

	/* A guest's console is the VMM's stdout: the log, as stderr is. */
	if ((saved = dup(STDERR_FILENO)) < 0 ||
	    (out = dup(STDOUT_FILENO)) < 0 || (keep = dup(sv[0])) < 0)
		return (1);
	swm_log_to(keep);
	(void)!write(STDOUT_FILENO, "guest\n", 6);
	(void)!write(STDERR_FILENO, "dom0\n", 5);
	(void)dup2(out, STDOUT_FILENO);
	(void)dup2(saved, STDERR_FILENO);
	(void)next(sv[1], buf, sizeof(buf));
	check(strcmp(buf, "guest\n") == 0, "stdout is the log");
	(void)next(sv[1], buf, sizeof(buf));
	check(strcmp(buf, "dom0\n") == 0, "stderr is the log");
	check(fcntl(keep, F_GETFD) == -1, "the fd given is closed");

	printf("\n--- %d/%d passed, %d failed, 0 skipped ---\n",
	    tests - failures, tests, failures);
	return (failures > 0);
}
