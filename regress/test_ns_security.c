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
 * test_ns_security — verify security invariants inside a namespace.
 *
 * Launches ns_verifier inside a namespace via session_launch().
 * The verifier checks all security properties (caps dropped,
 * NO_NEW_PRIVS, fd cleanup, rootfs read-only, mount flags, etc.)
 * and writes results to the bus fd.
 *
 * Requires CAP_SYS_ADMIN (run with sudo).
 *
 * Usage: sudo test_ns_security <rootfs_path>
 *
 * The rootfs must contain a statically-linked ns_verifier binary
 * at /bin/ns_verifier.  Build it with:
 *   cc -static -o ns_verifier ns_verifier.c
 *   cp ns_verifier <rootfs>/bin/ns_verifier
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

#define READ_TIMEOUT_SEC	5
#define READ_BUF_SIZE		4096
#define MAX_CHECKS		32

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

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

/*
 * Parse ns_verifier output lines.  Each line is:
 *   PASS: <name>
 *   FAIL: <name>: <detail>
 *   DONE: <N> failures
 */
static void
parse_results(const char *buf, size_t len)
{
	const char	*p, *end, *line;
	size_t		 llen;
	int		 verifier_fail_count;
	char		 linebuf[512];

	p = buf;
	end = buf + len;
	verifier_fail_count = -1;

	while (p < end) {
		line = p;
		while (p < end && *p != '\n')
			p++;
		llen = (size_t)(p - line);
		if (p < end)
			p++;	/* skip newline */

		if (llen == 0 || llen >= sizeof(linebuf))
			continue;

		memcpy(linebuf, line, llen);
		linebuf[llen] = '\0';

		if (strncmp(linebuf, "PASS: ", 6) == 0) {
			CHECK(1, linebuf + 6);
		} else if (strncmp(linebuf, "FAIL: ", 6) == 0) {
			CHECK(0, linebuf + 6);
		} else if (strncmp(linebuf, "DONE: ", 6) == 0) {
			verifier_fail_count = atoi(linebuf + 6);
		}
	}

	if (verifier_fail_count < 0) {
		CHECK(0, "verifier produced DONE summary");
	} else {
		CHECK(verifier_fail_count == 0,
		    "verifier reports 0 failures");
	}
}

int
main(int argc, char *argv[])
{
	struct session_config	cfg;
	const char		*rootfs;
	char			 store[SESSION_PATH_MAX];
	ssize_t			total, n;
	pid_t			pid;
	int			status;
	char			buf[READ_BUF_SIZE];

	if (argc < 2) {
		fprintf(stderr, "usage: %s <rootfs_path>\n", argv[0]);
		return (1);
	}
	rootfs = argv[1];

	if (!have_cap_sys_admin()) {
		fprintf(stderr, "SKIP: no CAP_SYS_ADMIN (run with sudo)\n");
		return (0);
	}

	fprintf(stderr, "--- test_ns_security ---\n");

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "nstest";
	cfg.rootfs = rootfs;
	/* A tree it was given: bound in the roots' store (root_store.h). */
	if (strcmp(rootfs, "/") != 0) {
		if (root_store_bind(rootfs, "tree", store, sizeof(store)) != 0)
			return (1);
		cfg.rootfs = store;
	}
	cfg.socket_path = "/unused";
	cfg.daemon_path = "/bin/ns_verifier";
	cfg.gpu = 0;
	cfg.net = SESSION_NET_NONE;
	cfg.nmounts = 0;

	fprintf(stderr, "\nlaunching ns_verifier in namespace "
	    "(rootfs=%s)...\n", rootfs);

	pid = session_launch(&cfg);
	if (pid < 0) {
		fprintf(stderr, "FAIL: session_launch failed\n");
		return (1);
	}
	fprintf(stderr, "launched pid=%d, bus_fd=%d\n",
	    (int)pid, cfg.bus_fd);

	/*
	 * Read verifier output from bus fd.
	 * The verifier writes plain text, not bus protocol.
	 * Read until EOF or buffer full.  Alarm prevents hang
	 * if the verifier deadlocks.
	 */
	signal(SIGALRM, SIG_DFL);
	alarm(READ_TIMEOUT_SEC);
	total = 0;
	for (;;) {
		n = read(cfg.bus_fd, buf + total,
		    sizeof(buf) - (size_t)total - 1);
		if (n <= 0)
			break;
		total += n;
		if ((size_t)total >= sizeof(buf) - 1)
			break;
	}
	alarm(0);
	buf[total] = '\0';
	close(cfg.bus_fd);

	fprintf(stderr, "\n-- verifier output --\n%s", buf);
	fprintf(stderr, "-- end verifier output --\n\n");

	/* Parse and count pass/fail. */
	parse_results(buf, (size_t)total);

	/* Wait for session to exit. */
	status = session_wait(pid);
	if (status < 0) {
		CHECK(0, "session_wait");
	} else if (WIFEXITED(status)) {
		CHECK(WEXITSTATUS(status) == 0,
		    "verifier exited 0 (all checks passed)");
	} else {
		CHECK(0, "verifier killed by signal");
	}

	(void)session_cleanup("nstest");

	fprintf(stderr, "\n--- %d/%d passed ---\n",
	    tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
