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
 * ignore_term — a daemon that will not go quietly.
 *
 * Ignores SIGTERM and sleeps forever, so a driver's TERM-then-KILL
 * escalation has something real to escalate on.  Every well-behaved
 * daemon in the suite honors TERM; without this one, deleting the
 * SIGKILL path passes every test.
 *
 * One byte on the bus fd says the ignoring has begun: a TERM that
 * lands in the fork-to-exec window would hit the default action and
 * the test would blame the escalation for a race of its own making.
 */

#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	int	i, fd = -1;

	(void)signal(SIGTERM, SIG_IGN);

	/* Launched as a session daemon: -f <bus fd>. */
	for (i = 1; i < argc - 1; i++) {
		if (argv[i][0] == '-' && argv[i][1] == 'f' &&
		    argv[i][2] == '\0') {
			fd = atoi(argv[i + 1]);
			break;
		}
	}
	if (fd >= 0)
		(void)write(fd, "R", 1);

	for (;;)
		(void)pause();
}
