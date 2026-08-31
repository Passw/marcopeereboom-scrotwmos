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
 * driver_none — session driver with no isolation.
 *
 * Fork+exec with a bus socketpair but no namespaces, no seccomp,
 * no cgroups.  This is what you run today on any platform — macOS,
 * OpenBSD, Linux without CAP_SYS_ADMIN.  The bus protocol still
 * works; there's just no isolation boundary.
 */

#include "lib/libsession/driver.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define KILL_TIMEOUT_MS		5000
#define KILL_POLL_STEP_MS	100

static int
none_init(void)
{
	return (0);
}

/*
 * Fork and exec the daemon with the bus fd.  No namespaces, no
 * pivot_root, no seccomp.  The daemon gets "-f <fd>" just like
 * the container path, so scrotwmd works identically.
 */
static pid_t
none_create(struct session_config *cfg)
{
	pid_t	pid;
	char	fdstr[16];
	int	sv[2];
	int	flags;

	if (cfg->daemon_path == NULL || cfg->daemon_path[0] == '\0') {
		errno = EINVAL;
		return (-1);
	}

	/* Require absolute path — no PATH search. */
	if (cfg->daemon_path[0] != '/') {
		errno = EINVAL;
		return (-1);
	}

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);

	pid = fork();
	if (pid < 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-1);
	}

	if (pid == 0) {
		/* Child: close compositor's end. */
		(void)close(sv[0]);

		/* Clear CLOEXEC on the bus fd so it survives exec. */
		flags = fcntl(sv[1], F_GETFD);
		if (flags < 0)
			_exit(SESSION_EXIT_EXEC);
		if (fcntl(sv[1], F_SETFD, flags & ~FD_CLOEXEC) != 0)
			_exit(SESSION_EXIT_EXEC);

		(void)snprintf(fdstr, sizeof(fdstr), "%d", sv[1]);

		/*
		 * Exec the daemon.  argv = { daemon_path, "-f", fdstr, NULL }.
		 * envp inherits from parent (no isolation, no env scrubbing).
		 */
		execl(cfg->daemon_path, cfg->daemon_path,
		    "-f", fdstr, (char *)NULL);
		_exit(SESSION_EXIT_EXEC);
	}

	/* Parent: close daemon's end, keep compositor's end. */
	(void)close(sv[1]);
	cfg->bus_fd = sv[0];

	return (pid);
}

static int
none_destroy(pid_t pid, const char *name, int timeout_ms)
{
	pid_t	ret;
	int	elapsed, status;

	(void)name;	/* no cgroup to clean up */

	/* Already reaped by whoever owns SIGCHLD: nothing to signal. */
	if (pid <= 0)
		return (0);

	if (kill(pid, SIGTERM) != 0 && errno != ESRCH)
		return (-1);

	if (timeout_ms <= 0)
		timeout_ms = KILL_TIMEOUT_MS;

	elapsed = 0;
	while (elapsed < timeout_ms) {
		ret = waitpid(pid, &status, WNOHANG);
		if (ret > 0)
			return (0);
		if (ret < 0) {
			/*
			 * ECHILD: a SIGCHLD reaper got there first.
			 * Gone is gone — polling out the timeout here
			 * would freeze the caller's event loop, then
			 * SIGKILL a pid the kernel may have recycled.
			 */
			if (errno == ECHILD)
				return (0);
			return (-1);
		}
		(void)poll(NULL, 0, KILL_POLL_STEP_MS);
		elapsed += KILL_POLL_STEP_MS;
	}

	if (kill(pid, SIGKILL) != 0 && errno != ESRCH)
		return (-1);

	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ECHILD)
				return (0);
			return (-1);
		}
		break;
	}

	return (0);
}

static int
none_get_bus_fd(struct session_config *cfg)
{
	return (cfg->bus_fd);
}

const struct session_driver session_driver_none = {
	.name		= "none",
	.init		= none_init,
	.create		= none_create,
	.destroy	= none_destroy,
	.get_bus_fd	= none_get_bus_fd,
};
