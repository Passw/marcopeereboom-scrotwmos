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
 * test_launch_app — launch a Wayland client inside a namespace.
 *
 * By default uses host / as rootfs.  Pass --rootfs <path> to use a
 * dedicated rootfs (created with scripts/mkrootfs.sh).
 *
 * Usage: sudo test_launch_app [--rootfs <path>] <binary> [args...]
 *
 * Examples:
 *     sudo test_launch_app /usr/bin/foot
 *     sudo test_launch_app --rootfs /srv/terminal /usr/bin/foot
 *
 * A --rootfs tree is bound in the roots' store, /srv/tree, in this
 * program's own mount namespace (root_store.h): any tree, root's, with its
 * mount points.
 */

#define _GNU_SOURCE

#include "lib/libsession/session.h"
#include "regress/root_store.h"

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static volatile sig_atomic_t	got_sig;

static void
on_signal(int sig)
{
	got_sig = sig;
}

static int
have_cap_sys_admin(void)
{
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0)
		return (0);
	if (pid == 0) {
		if (unshare(CLONE_NEWUTS) == 0)
			_exit(0);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int
main(int argc, char *argv[])
{
	struct session_config	 cfg;
	struct sigaction	 sa;
	const char		*wayland_display;
	const char		*xdg_runtime_dir;
	const char		*sudo_uid_str;
	const char		*sudo_gid_str;
	const char		*progname;
	const char		*rootfs;
	char			 store[SESSION_PATH_MAX];
	pid_t			 pid;
	int			 status;
	char			 wl_sock_src[256];

	progname = argv[0];
	rootfs = "/";

	if (argc >= 3 && strcmp(argv[1], "--rootfs") == 0) {
		rootfs = argv[2];
		argv += 2;
		argc -= 2;
	}

	if (argc < 2) {
		fprintf(stderr,
		    "usage: %s [--rootfs <path>] <binary> [args...]\n"
		    "\n"
		    "example: sudo %s /usr/bin/foot\n"
		    "         sudo %s --rootfs /srv/base "
		    "/usr/bin/foot\n",
		    progname, progname, progname);
		return (1);
	}

	if (!have_cap_sys_admin()) {
		fprintf(stderr, "need CAP_SYS_ADMIN (run with sudo)\n");
		return (1);
	}

	wayland_display = getenv("WAYLAND_DISPLAY");
	if (wayland_display == NULL) {
		fprintf(stderr, "WAYLAND_DISPLAY not set\n");
		return (1);
	}

	xdg_runtime_dir = getenv("XDG_RUNTIME_DIR");
	if (xdg_runtime_dir == NULL) {
		fprintf(stderr, "XDG_RUNTIME_DIR not set\n");
		return (1);
	}

	/* Get real user's uid/gid from sudo environment. */
	sudo_uid_str = getenv("SUDO_UID");
	sudo_gid_str = getenv("SUDO_GID");
	if (sudo_uid_str == NULL || sudo_gid_str == NULL) {
		fprintf(stderr, "SUDO_UID/SUDO_GID not set (run with sudo)\n");
		return (1);
	}

	/* Build Wayland socket source path. */
	if (snprintf(wl_sock_src, sizeof(wl_sock_src), "%s/%s",
	    xdg_runtime_dir, wayland_display) >= (int)sizeof(wl_sock_src)) {
		fprintf(stderr, "wayland socket path too long\n");
		return (1);
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "app";
	cfg.rootfs = rootfs;
	/* A tree it was given: bound in the roots' store (root_store.h). */
	if (strcmp(rootfs, "/") != 0) {
		if (root_store_bind(rootfs, "tree", store, sizeof(store)) != 0)
			return (1);
		cfg.rootfs = store;
	}
	cfg.daemon_path = argv[1];
	cfg.gpu = 1;
	cfg.net = SESSION_NET_HOST;

	/*
	 * Bind-mount Wayland socket into /tmp inside the namespace.
	 * /tmp is a writable tmpfs, so foot can also write its own
	 * state there.  XDG_RUNTIME_DIR=/tmp makes it find the socket.
	 */
	cfg.mounts[0].src = wl_sock_src;
	cfg.mounts[0].dst = "/tmp/wayland-0";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	cfg.nmounts = 1;

	/* Parse and validate real user's uid/gid. */
	{
		unsigned long	val;
		char		*endp;

		if (*sudo_uid_str == '-') {
			fprintf(stderr, "invalid SUDO_UID: %s\n",
			    sudo_uid_str);
			return (1);
		}
		errno = 0;
		val = strtoul(sudo_uid_str, &endp, 10);
		if (errno != 0 || endp == sudo_uid_str ||
		    *endp != '\0' || val == 0 ||
		    val > (unsigned long)((uid_t)-1)) {
			fprintf(stderr, "invalid SUDO_UID: %s\n",
			    sudo_uid_str);
			return (1);
		}
		cfg.run_uid = (uid_t)val;

		if (*sudo_gid_str == '-') {
			fprintf(stderr, "invalid SUDO_GID: %s\n",
			    sudo_gid_str);
			return (1);
		}
		errno = 0;
		val = strtoul(sudo_gid_str, &endp, 10);
		if (errno != 0 || endp == sudo_gid_str ||
		    *endp != '\0' || val == 0 ||
		    val > (unsigned long)((gid_t)-1)) {
			fprintf(stderr, "invalid SUDO_GID: %s\n",
			    sudo_gid_str);
			return (1);
		}
		cfg.run_gid = (gid_t)val;
	}

	/* Custom exec mode: pass through argv and env. */
	cfg.argv = (const char *const *)&argv[1];
	cfg.envp[0] = "WAYLAND_DISPLAY=wayland-0";
	cfg.envp[1] = "XDG_RUNTIME_DIR=/tmp";
	cfg.envp[2] = "HOME=/tmp";
	cfg.envp[3] = "TERM=xterm-256color";
	cfg.envp[4] = "XDG_SESSION_TYPE=wayland";
	cfg.envp[5] = "LANG=C.UTF-8";
	/*
	 * foot (and any terminal) execs a shell: $SHELL, else the run_uid's
	 * passwd pw_shell.  In a foreign rootfs that uid maps to a service
	 * account whose shell is /sbin/nologin -- which either does not
	 * exist (fedora) or exits at once (ubuntu), so foot never renders.
	 * The real sessions set SHELL via session_env; do the same here.
	 */
	cfg.envp[6] = "SHELL=/bin/sh";
	cfg.nenvp = 7;

	fprintf(stderr, "launching %s in namespace (rootfs=%s)...\n",
	    argv[1], rootfs);
	fprintf(stderr, "  wayland socket: %s -> /tmp/wayland-0\n", wl_sock_src);
	fprintf(stderr, "  gpu: %d, net: host\n", cfg.gpu);
	fprintf(stderr, "  run as: uid %u, gid %u\n",
	    (unsigned)cfg.run_uid, (unsigned)cfg.run_gid);

	{
		char	errbuf[256];

		if (session_config_validate(&cfg, errbuf, sizeof(errbuf)) != 0) {
			fprintf(stderr, "config validation failed: %s\n",
			    errbuf);
			return (1);
		}
	}

	/*
	 * The harness ends this launcher with TERM.  session_wait()
	 * retries EINTR, so the handler only sets a flag and the wait
	 * here is its own loop that lets the signal out — the cgroup
	 * must be cleaned by every exit, not just the natural one.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0) {
		fprintf(stderr, "sigaction failed\n");
		return (1);
	}

	pid = session_launch(&cfg);
	if (pid < 0) {
		fprintf(stderr, "session_launch failed: %s\n",
		    strerror(errno));
		return (1);
	}
	fprintf(stderr, "launched pid=%d, bus_fd=%d\n",
	    (int)pid, cfg.bus_fd);

	/* Wait for the session to exit. */
	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR && got_sig == 0)
				continue;
			if (got_sig != 0) {
				(void)session_kill(pid, 0, 2000, NULL);
				(void)session_cleanup("app");
				return (128 + got_sig);
			}
			fprintf(stderr, "session_wait failed\n");
			(void)session_cleanup("app");
			return (1);
		}
		break;
	}
	(void)session_cleanup("app");

	if (WIFEXITED(status)) {
		const char	*reason;
		int		 code;

		code = WEXITSTATUS(status);
		reason = session_exit_str(code);
		if (reason != NULL)
			fprintf(stderr, "session setup failed: %s (exit %d)\n",
			    reason, code);
		else
			fprintf(stderr, "exited %d\n", code);
		return (code);
	}
	if (WIFSIGNALED(status)) {
		fprintf(stderr, "killed by signal %d\n", WTERMSIG(status));
		return (1);
	}

	return (0);
}
