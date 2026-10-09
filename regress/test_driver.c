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
 * test_driver — unit tests for session driver interface.
 *
 * Tests driver lookup, init, and driver-none create/destroy.
 * driver-container tests require CAP_SYS_ADMIN and are in test_session.
 */

#include "lib/libsession/driver.h"
#include "lib/libsession/session_uid.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/wait.h>

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TEST_DESTROY_TIMEOUT_MS	5000

static int	pass_count;
static int	fail_count;
static int	skip_count;

#define ASSERT(cond, msg) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL %s:%d: %s\n",			\
		    __func__, __LINE__, msg);				\
		fail_count++;						\
		return;							\
	}								\
} while (0)

#define PASS(name) do {							\
	printf("  PASS  %s\n", name);					\
	pass_count++;							\
} while (0)

#define SKIP(name) do {							\
	printf("  SKIP  %s\n", name);					\
	skip_count++;							\
} while (0)

/* --- lookup tests ------------------------------------------------------- */

static void
test_lookup_none(void)
{
	const struct session_driver	*d;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup(\"none\") returned NULL");
	ASSERT(strcmp(d->name, "none") == 0, "name mismatch");
	PASS("lookup_none");
}

static void
test_lookup_container(void)
{
	const struct session_driver	*d;

	d = session_driver_lookup("container");
	ASSERT(d != NULL, "lookup(\"container\") returned NULL");
	ASSERT(strcmp(d->name, "container") == 0, "name mismatch");
	PASS("lookup_container");
}

static void
test_lookup_privsep(void)
{
	const struct session_driver	*d;

	d = session_driver_lookup("privsep");
	ASSERT(d != NULL, "lookup(\"privsep\") returned NULL");
	ASSERT(strcmp(d->name, "privsep") == 0, "name mismatch");
	PASS("lookup_privsep");
}

static void
test_lookup_unknown(void)
{
	const struct session_driver	*d;

	d = session_driver_lookup("vm");
	ASSERT(d == NULL, "lookup(\"vm\") should return NULL");

	d = session_driver_lookup("");
	ASSERT(d == NULL, "lookup(\"\") should return NULL");

	d = session_driver_lookup(NULL);
	ASSERT(d == NULL, "lookup(NULL) should return NULL");

	PASS("lookup_unknown");
}

/* --- driver-none tests -------------------------------------------------- */

static void
test_none_init(void)
{
	const struct session_driver	*d;
	int				 rv;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	rv = d->init();
	ASSERT(rv == 0, "none init should always succeed");

	PASS("none_init");
}

/*
 * Find scrotwmd binary.  Paths are cwd-relative: from regress/
 * (../build/bin/scrotwmd/scrotwmd) or from the repo root.
 */
static const char *
find_scrotwmd(void)
{
	static char	path[PATH_MAX];
	const char	*try[] = {
		"../build/bin/scrotwmd/scrotwmd",
		"build/bin/scrotwmd/scrotwmd",
		NULL,
	};
	int		i;

	for (i = 0; try[i] != NULL; i++) {
		if (access(try[i], X_OK) == 0) {
			if (realpath(try[i], path) != NULL)
				return (path);
		}
	}
	return (NULL);
}

/* Sibling helper binary in the same build directory as this test. */
static const char *
find_helper(const char *name)
{
	static char	path[PATH_MAX];
	char		self[PATH_MAX];
	ssize_t		n;
	char		*p;

	n = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (n <= 0)
		return (NULL);
	self[n] = '\0';
	p = strrchr(self, '/');
	if (p == NULL)
		return (NULL);
	*p = '\0';
	if ((size_t)snprintf(path, sizeof(path), "%s/%s", self, name) >=
	    sizeof(path))
		return (NULL);
	if (access(path, X_OK) != 0)
		return (NULL);
	return (path);
}

/*
 * ignore_term's readiness byte: it is past execve, its TERM ignored.  On
 * a miss the helper is killed and reaped here: a failed test leaves no
 * pid behind that TERM cannot end.
 */
static int
helper_ready(pid_t pid, int fd)
{
	struct pollfd	pfd;
	char		b;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 5000) == 1 && read(fd, &b, 1) == 1 && b == 'R')
		return (1);
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, NULL, 0);
	(void)close(fd);
	return (0);
}

/*
 * The KILL escalation, observed.  Every well-behaved daemon dies on
 * TERM, so without a target that refuses, deleting the SIGKILL path
 * passes every suite.  ignore_term refuses: destroy must ride out
 * its TERM window (proving TERM was really ignored), escalate, and
 * come back reaped — bounded by the watchdog, never hanging.
 */
static void
test_none_kill_escalation(void)
{
	const struct session_driver	*d;
	struct session_config		 cfg;
	struct timespec			 t0, t1;
	const char			*daemon;
	long long			 ms;
	pid_t				 pid;
	int				 rv;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	daemon = find_helper("ignore_term");
	if (daemon == NULL) {
		SKIP("none_kill_escalation (ignore_term not found)");
		return;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "esc";
	cfg.rootfs = "/";
	cfg.daemon_path = daemon;
	cfg.net = SESSION_NET_HOST;

	pid = d->create(&cfg);
	ASSERT(pid > 0, "create returned <= 0");

	/*
	 * Wait for the helper's readiness byte: TERM must not land in
	 * its fork-to-exec window, where the default action still
	 * rules and the escalation never gets its stubborn target.
	 */
	ASSERT(helper_ready(pid, cfg.bus_fd), "helper never came up");

	(void)alarm(30);	/* a hung escalation is a FAIL, not a hang */
	ASSERT(clock_gettime(CLOCK_MONOTONIC, &t0) == 0, "clock_gettime");
	rv = d->destroy(pid, cfg.name, 300);
	ASSERT(clock_gettime(CLOCK_MONOTONIC, &t1) == 0, "clock_gettime");
	(void)alarm(0);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;

	ASSERT(rv == 0, "destroy of a TERM-ignoring daemon failed");
	ASSERT(ms >= 300, "TERM was not ignored: helper is broken");
	ASSERT(ms < 5000, "KILL escalation took too long");
	ASSERT(waitpid(pid, NULL, WNOHANG) < 0 && errno == ECHILD,
	    "destroy did not reap the escalated pid");

	(void)close(cfg.bus_fd);
	PASS("none_kill_escalation");
}

/*
 * The compositor blocks TERM, HUP, INT and CHLD for its signalfd
 * sources, and a blocked mask outlives fork and execve.  The daemon
 * must start with none blocked, or none_destroy's TERM never lands
 * and the compositor's event loop sits out the whole timeout (the
 * compositor e2e's junk session: nineteen seconds frozen).
 */
static void
test_none_daemon_mask_clear(void)
{
	const struct session_driver	*d;
	struct session_config		 cfg;
	sigset_t			 block, old;
	const char			*daemon;
	char				 path[64], line[128];
	unsigned long long		 blk = ~0ULL;
	FILE				*f;
	pid_t				 pid;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	daemon = find_helper("ignore_term");
	if (daemon == NULL) {
		SKIP("none_daemon_mask_clear (ignore_term not found)");
		return;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "mask";
	cfg.rootfs = "/";
	cfg.daemon_path = daemon;
	cfg.net = SESSION_NET_HOST;

	sigemptyset(&block);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGHUP);
	sigaddset(&block, SIGINT);
	sigaddset(&block, SIGCHLD);
	ASSERT(sigprocmask(SIG_BLOCK, &block, &old) == 0, "sigprocmask");
	pid = d->create(&cfg);
	(void)sigprocmask(SIG_SETMASK, &old, NULL);
	ASSERT(pid > 0, "create returned <= 0");

	/* After the readiness byte the helper is past execve. */
	ASSERT(helper_ready(pid, cfg.bus_fd), "helper never came up");

	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	f = fopen(path, "r");
	if (f != NULL) {
		while (fgets(line, sizeof(line), f) != NULL)
			if (sscanf(line, "SigBlk: %llx", &blk) == 1)
				break;
		(void)fclose(f);
	}
	(void)d->destroy(pid, cfg.name, 300);
	(void)close(cfg.bus_fd);

	ASSERT(blk == 0, "the daemon kept the compositor's blocked signals");
	PASS("none_daemon_mask_clear");
}

/*
 * Destroy after someone else reaped the pid — the compositor's
 * SIGCHLD sweep in production.  Must return 0 fast: no timeout
 * polling, no SIGKILL into a recycled pid.  Portable twin of the
 * KVM harness's WIRE DESTROY-REAPED-OK leg.
 */
static void
test_none_destroy_reaped(void)
{
	const struct session_driver	*d;
	struct session_config		 cfg;
	struct timespec			 t0, t1;
	const char			*daemon;
	long long			 ms;
	pid_t				 pid;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	daemon = find_helper("ignore_term");
	if (daemon == NULL) {
		SKIP("none_destroy_reaped (ignore_term not found)");
		return;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "reaped";
	cfg.rootfs = "/";
	cfg.daemon_path = daemon;
	cfg.net = SESSION_NET_HOST;

	pid = d->create(&cfg);
	ASSERT(pid > 0, "create returned <= 0");

	/* Play the sweep: kill and reap before the driver runs. */
	ASSERT(kill(pid, SIGKILL) == 0, "kill");
	ASSERT(waitpid(pid, NULL, 0) == pid, "waitpid");

	ASSERT(clock_gettime(CLOCK_MONOTONIC, &t0) == 0, "clock_gettime");
	ASSERT(d->destroy(pid, cfg.name, TEST_DESTROY_TIMEOUT_MS) == 0,
	    "destroy of a reaped pid failed");
	ASSERT(clock_gettime(CLOCK_MONOTONIC, &t1) == 0, "clock_gettime");
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;
	ASSERT(ms < 1000, "destroy of a reaped pid polled its timeout");

	/* The sweep's stamp: pid -1 means nothing to signal at all. */
	ASSERT(d->destroy(-1, cfg.name, TEST_DESTROY_TIMEOUT_MS) == 0,
	    "destroy of pid -1 must be a fast no-op");

	(void)close(cfg.bus_fd);
	PASS("none_destroy_reaped");
}

/*
 * The container driver's pid<=0 path runs unprivileged: nothing to
 * signal, but the name-keyed cleanup must still run and report clean
 * when there is no cgroup to clean.
 */
static void
test_container_destroy_reaped(void)
{
	const struct session_driver	*d;

	d = session_driver_lookup("container");
	ASSERT(d != NULL, "lookup failed");
	ASSERT(d->destroy(-1, "no-such-session", 100) == 0,
	    "container destroy of pid -1 must still clean up by name");
	PASS("container_destroy_reaped");
}

/*
 * Launch scrotwmd via driver-none, do a bus PING/PONG, then destroy.
 * This exercises the full lifecycle through the vtable.
 */
static void
test_none_lifecycle(void)
{
	const struct session_driver	*d;
	struct session_config		 cfg;
	struct bus_conn			 conn;
	const char			*daemon;
	const char			*orig_xrd;
	const char			*orig_renderer;
	const char			*orig_backends;
	char				 tmpdir[256];
	pid_t				 pid;
	int				 rv;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	daemon = find_scrotwmd();
	if (daemon == NULL) {
		SKIP("none_lifecycle (scrotwmd not found)");
		return;
	}

	/*
	 * Isolate from the live Wayland session: use a private
	 * XDG_RUNTIME_DIR so scrotwmd binds wayland-0 in a
	 * tempdir instead of colliding with the running compositor.
	 */
	(void)snprintf(tmpdir, sizeof(tmpdir),
	    "/tmp/scrotwm-driver-XXXXXX");
	ASSERT(mkdtemp(tmpdir) != NULL, "mkdtemp");

	orig_xrd = getenv("XDG_RUNTIME_DIR");
	orig_renderer = getenv("WLR_RENDERER");
	orig_backends = getenv("WLR_BACKENDS");
	(void)setenv("XDG_RUNTIME_DIR", tmpdir, 1);
	(void)setenv("WLR_RENDERER", "pixman", 1);
	(void)setenv("WLR_BACKENDS", "headless", 1);

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "test";
	cfg.rootfs = "/";
	cfg.daemon_path = daemon;
	cfg.net = SESSION_NET_HOST;

	pid = d->create(&cfg);
	ASSERT(pid > 0, "create returned <= 0");

	rv = d->get_bus_fd(&cfg);
	ASSERT(rv >= 0, "get_bus_fd returned < 0");
	ASSERT(rv == cfg.bus_fd, "get_bus_fd != cfg.bus_fd");

	/* Handshake over the bus. */
	bus_conn_init(&conn, cfg.bus_fd, BUS_ROLE_COMPOSITOR);

	rv = bus_conn_handshake_client(&conn);
	ASSERT(rv == 0, "handshake failed");

	/*
	 * scrotwmd sends SHM_CREATE with a memfd after handshake.
	 * Receive it via recv_fd so the ancillary fd is extracted
	 * and closed properly.
	 */
	{
		struct bus_msg	shm_msg;
		int		shm_fd = -1;

		rv = bus_conn_recv_fd(&conn, &shm_msg, &shm_fd);
		ASSERT(rv == 0, "recv SHM_CREATE failed");
		ASSERT(shm_msg.hdr.type == BUS_MSG_SHM_CREATE,
		    "expected SHM_CREATE after handshake");
		ASSERT(shm_msg.u.shm_create.shm_id == 1, "shm_id != 1");
		ASSERT(shm_msg.u.shm_create.size > 0, "shm size == 0");
		ASSERT(shm_fd >= 0, "no memfd received");
		if (shm_fd >= 0)
			(void)close(shm_fd);
	}

	rv = bus_conn_ping(&conn);
	ASSERT(rv == 0, "ping failed");

	/* Clean shutdown via bus SHUTDOWN message. */
	{
		struct bus_msg	msg;

		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SHUTDOWN;
		msg.hdr.len = 0;
		rv = bus_conn_send(&conn, &msg);
		ASSERT(rv == 0, "send SHUTDOWN failed");
	}

	rv = d->destroy(pid, "test", TEST_DESTROY_TIMEOUT_MS);
	ASSERT(rv == 0, "destroy failed");

	(void)close(cfg.bus_fd);

	/* Restore environment and clean up tmpdir. */
	if (orig_xrd != NULL)
		(void)setenv("XDG_RUNTIME_DIR", orig_xrd, 1);
	else
		(void)unsetenv("XDG_RUNTIME_DIR");
	if (orig_renderer != NULL)
		(void)setenv("WLR_RENDERER", orig_renderer, 1);
	else
		(void)unsetenv("WLR_RENDERER");
	if (orig_backends != NULL)
		(void)setenv("WLR_BACKENDS", orig_backends, 1);
	else
		(void)unsetenv("WLR_BACKENDS");
	{
		char	sock[512];

		(void)snprintf(sock, sizeof(sock), "%s/wayland-0", tmpdir);
		(void)unlink(sock);
		(void)snprintf(sock, sizeof(sock), "%s/wayland-0.lock",
		    tmpdir);
		(void)unlink(sock);
	}
	(void)rmdir(tmpdir);

	PASS("none_lifecycle");
}

static void
test_none_get_bus_fd_before_create(void)
{
	const struct session_driver	*d;
	struct session_config		 cfg;
	int				 rv;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	memset(&cfg, 0, sizeof(cfg));
	cfg.bus_fd = -1;

	rv = d->get_bus_fd(&cfg);
	ASSERT(rv == -1, "get_bus_fd should return -1 before create");

	PASS("none_get_bus_fd_before_create");
}

static void
test_none_create_bad_path(void)
{
	const struct session_driver	*d;
	struct session_config		 cfg;
	pid_t				 pid;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "test";
	cfg.rootfs = "/";
	cfg.net = SESSION_NET_HOST;

	/* NULL daemon_path. */
	cfg.daemon_path = NULL;
	pid = d->create(&cfg);
	ASSERT(pid < 0, "NULL daemon_path rejected");

	/* Empty daemon_path. */
	cfg.daemon_path = "";
	pid = d->create(&cfg);
	ASSERT(pid < 0, "empty daemon_path rejected");

	/* Relative daemon_path (no PATH search). */
	cfg.daemon_path = "scrotwmd";
	pid = d->create(&cfg);
	ASSERT(pid < 0, "relative daemon_path rejected");

	PASS("none_create_bad_path");
}

/*
 * A VM's NIC is the monitor's to give: the none driver refuses nat and
 * switch by name, before it forks, and says why on stderr.
 */
static void
test_none_vm_nic_refused(void)
{
	static const struct {
		int		 net;
		const char	*say;
	} t[] = {
		{ SESSION_NET_NAT, "net nat needs the privsep monitor" },
		{ SESSION_NET_SWITCH, "net switch needs the privsep monitor" },
	};
	const struct session_driver	*d;
	struct session_config		 cfg;
	char				 said[512];
	ssize_t				 n;
	size_t				 i;
	pid_t				 pid;
	int				 p[2], saved, err;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "lookup failed");
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(&cfg, 0, sizeof(cfg));
		cfg.name = "vm";
		cfg.rootfs = "/";
		cfg.daemon_path = "/bin/true";
		cfg.kind = SESSION_KIND_VM;
		cfg.session_uid = SESSION_UID_FLOOR;
		cfg.net = t[i].net;

		ASSERT(pipe(p) == 0, "pipe");
		(void)fflush(stderr);
		saved = dup(STDERR_FILENO);
		ASSERT(saved >= 0 && dup2(p[1], STDERR_FILENO) >= 0, "dup2");
		pid = d->create(&cfg);
		err = errno;
		(void)fflush(stderr);
		(void)dup2(saved, STDERR_FILENO);
		(void)close(saved);
		(void)close(p[1]);
		n = read(p[0], said, sizeof(said) - 1);
		(void)close(p[0]);
		said[n > 0 ? n : 0] = '\0';
		ASSERT(pid < 0 && err == EINVAL &&
		    strstr(said, t[i].say) != NULL, t[i].say);
	}
	PASS("none_vm_nic_refused");
}

/* --- driver vtable completeness ----------------------------------------- */

static void
test_vtable_completeness(void)
{
	const struct session_driver	*d;

	d = session_driver_lookup("none");
	ASSERT(d != NULL, "none lookup");
	ASSERT(d->name != NULL, "none name NULL");
	ASSERT(d->init != NULL, "none init NULL");
	ASSERT(d->create != NULL, "none create NULL");
	ASSERT(d->destroy != NULL, "none destroy NULL");
	ASSERT(d->get_bus_fd != NULL, "none get_bus_fd NULL");

	d = session_driver_lookup("container");
	ASSERT(d != NULL, "container lookup");
	ASSERT(d->name != NULL, "container name NULL");
	ASSERT(d->init != NULL, "container init NULL");
	ASSERT(d->create != NULL, "container create NULL");
	ASSERT(d->destroy != NULL, "container destroy NULL");
	ASSERT(d->get_bus_fd != NULL, "container get_bus_fd NULL");

	d = session_driver_lookup("privsep");
	ASSERT(d != NULL, "privsep lookup");
	ASSERT(d->name != NULL, "privsep name NULL");
	ASSERT(d->init != NULL, "privsep init NULL");
	ASSERT(d->create != NULL, "privsep create NULL");
	ASSERT(d->destroy != NULL, "privsep destroy NULL");
	ASSERT(d->get_bus_fd != NULL, "privsep get_bus_fd NULL");

	PASS("vtable_completeness");
}

int
main(void)
{
	printf("session driver tests\n");

	test_lookup_none();
	test_lookup_container();
	test_lookup_privsep();
	test_lookup_unknown();
	test_none_init();
	test_none_create_bad_path();
	test_none_vm_nic_refused();
	test_vtable_completeness();
	test_none_get_bus_fd_before_create();
	test_none_lifecycle();
	test_none_kill_escalation();
	test_none_daemon_mask_clear();
	test_none_destroy_reaped();
	test_container_destroy_reaped();

	printf("\n%d passed, %d skipped, %d failed\n",
	    pass_count, skip_count, fail_count);
	return (fail_count > 0 ? 1 : 0);
}
