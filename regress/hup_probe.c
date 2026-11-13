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
 * A stand-in for an X11 Chromium's browser (test_compositor_e2e 9x),
 * run as a file named chromium.  It logs UP, waits for SIGHUP and logs
 * the sender's comm (HUP name), takes a second, as a browser saving its
 * session, logs GONE and exits 129.  No SIGHUP in 30 s: TIMEOUT.
 *
 * Usage: hup_probe log
 */

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void
say(const char *log, const char *line)
{
	int	fd;

	if ((fd = open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC,
	    0644)) < 0)
		return;
	(void)write(fd, line, strlen(line));
	(void)close(fd);
}

int
main(int argc, char *argv[])
{
	struct timespec	 wait = { 30, 0 }, save = { 1, 0 };
	siginfo_t	 si;
	sigset_t	 set;
	char		 path[32], comm[32], line[64];
	ssize_t		 len;
	int		 fd;

	if (argc != 2)
		return (2);
	sigemptyset(&set);
	sigaddset(&set, SIGHUP);
	(void)sigprocmask(SIG_BLOCK, &set, NULL);
	say(argv[1], "UP\n");
	if (sigtimedwait(&set, &si, &wait) != SIGHUP) {
		say(argv[1], "TIMEOUT\n");
		return (1);
	}
	(void)strncpy(comm, "?", sizeof(comm));
	(void)snprintf(path, sizeof(path), "/proc/%d/comm", (int)si.si_pid);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
		if ((len = read(fd, comm, sizeof(comm) - 1)) > 0)
			comm[len] = '\0';
		comm[strcspn(comm, "\n")] = '\0';
		(void)close(fd);
	}
	(void)snprintf(line, sizeof(line), "HUP %s\n", comm);
	say(argv[1], line);
	(void)nanosleep(&save, NULL);
	say(argv[1], "GONE\n");
	return (129);
}
