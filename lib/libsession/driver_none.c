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

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

extern char **environ;

#define KILL_TIMEOUT_MS		5000
#define KILL_POLL_STEP_MS	100

static int
none_init(void)
{
	return (0);
}

/*
 * Fork and exec the daemon with the bus fd.  No namespaces, no
 * pivot_root, no seccomp.  The daemon gets "-f <fd>" just like the
 * container path, so scrotwmd works identically; a VM also gets the
 * files the config names, opened and hashed here as the monitor
 * would, on their descriptors with the digests the VMM must find.
 */
static pid_t
none_create(struct session_config *cfg)
{
	char	*argv[SESSION_ARGV_MAX];
	char	 argbuf[SESSION_ARGBUF_MAX];
	char	 errbuf[256];
	char	**envp;
	pid_t	 pid;
	int	 sv[2], keep[SESSION_KEEP_MAX], nkeep, flags, i;
	int	 nenv, ei;

	/*
	 * The same validator the other two drivers reach, so a rule
	 * written once holds for all three.  A session with no
	 * isolation runs on the host's root, and session_bus_launch
	 * hands it "/" for the rootfs the contract asks for.
	 */
	if (session_config_validate(cfg, errbuf, sizeof(errbuf)) != 0) {
		warnx("session %s: %s",
		    cfg->name != NULL ? cfg->name : "-", errbuf);
		errno = EINVAL;
		return (-1);
	}

	/* Require absolute path — no PATH search. */
	if (cfg->daemon_path[0] != '/') {
		errno = EINVAL;
		return (-1);
	}

	/*
	 * A VM's NIC is not this driver's to give.  nat requires the guest's
	 * own empty netns (which the none driver never unshares) plus the
	 * monitor's privileged host-netns tap and NAT setup.  Refuse it here
	 * rather than half-provide it -- even as root, this driver would
	 * mutate the host's forwarding/nftables and run the VMM in the host
	 * netns with no containment.  switch needs the monitor to hold the
	 * port's switch end.  Both want the privsep monitor.
	 */
	if (session_net_vm_nic(cfg->net)) {
		warnx("session %s: net %s needs the privsep monitor",
		    cfg->name != NULL ? cfg->name : "-",
		    session_net_nic_name(cfg->net));
		errno = EINVAL;
		return (-1);
	}

	/*
	 * The environment, built before the fork because the child may
	 * not allocate: what this process has, with the keys the config
	 * named in front of it.  getenv(3) answers with the first
	 * match, so a session_env key wins over the same name in the
	 * compositor's own environment.
	 *
	 * Inheriting is this driver's contract — no isolation is no
	 * isolation — but inheriting and then dropping session_env was
	 * a key that silently did nothing, which is the same defect a
	 * VM's session_env is refused for.  Now every driver either
	 * honours the key or refuses it.
	 */
	for (nenv = 0; environ[nenv] != NULL; nenv++)
		;
	envp = calloc((size_t)cfg->nenvp + (size_t)nenv + 1, sizeof(*envp));
	if (envp == NULL)
		return (-1);
	ei = 0;
	for (i = 0; i < cfg->nenvp; i++)
		envp[ei++] = (char *)cfg->envp[i];
	for (i = 0; i < nenv; i++)
		envp[ei++] = environ[i];
	envp[ei] = NULL;

	if (session_vm_files_open(cfg, errbuf, sizeof(errbuf)) != 0) {
		free(envp);
		warnx("session %s: %s",
		    cfg->name != NULL ? cfg->name : "-", errbuf);
		errno = EINVAL;
		return (-1);
	}

	/*
	 * The launcher's pair: the session's end takes no descriptor, as a
	 * VMM on a 3D GPU path checks (session_bus_pair).
	 */
	if (session_bus_pair(cfg, sv) != 0) {
		session_vm_files_close(cfg);
		free(envp);
		return (-1);
	}

	pid = fork();
	if (pid < 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		session_vm_files_close(cfg);
		free(envp);
		return (-1);
	}

	if (pid == 0) {
		sigset_t	empty;

		/* Child: close compositor's end. */
		(void)close(sv[0]);
		cfg->bus_fd = sv[1];

		/*
		 * What the child hands on — the bus and a VM's files —
		 * is close-on-exec until here.  No isolation: nothing
		 * else is closed.
		 */
		nkeep = session_bus_fds(cfg, keep);
		for (i = 0; i < nkeep; i++) {
			flags = fcntl(keep[i], F_GETFD);
			if (flags < 0 ||
			    fcntl(keep[i], F_SETFD, flags & ~FD_CLOEXEC) != 0)
				_exit(SESSION_EXIT_EXEC);
		}
		/*
		 * A VM's GPU device on the no-GPU path, -G none, as the
		 * monitor gives every VM (monitor_vm_gpu); this driver reads
		 * no GPUs.
		 */
		if (cfg->kind == SESSION_KIND_VM && cfg->vm_gpu == NULL)
			cfg->vm_gpu = "none";
		if (session_bus_argv(cfg, argv, argbuf, sizeof(argbuf)) != 0)
			_exit(SESSION_EXIT_FDSETUP);

		/*
		 * The compositor keeps its signals blocked for its
		 * signalfd sources (wl_event_loop_add_signal), and a mask
		 * outlives execve: the daemon would never see the TERM
		 * none_destroy() sends, and the compositor would sit in
		 * its timeout.  Reset, as the other drivers' child does
		 * (session.c).
		 */
		sigemptyset(&empty);
		(void)sigprocmask(SIG_SETMASK, &empty, NULL);
		execve(cfg->daemon_path, argv, envp);
		_exit(SESSION_EXIT_EXEC);
	}

	/* Parent: close daemon's end and the files; keep compositor's end. */
	(void)close(sv[1]);
	session_vm_files_close(cfg);
	free(envp);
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
