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
 * Tests driver lookup, init, driver-none create/destroy, and the privsep
 * driver's CREATE answer against a fake monitor.
 * driver-container tests require CAP_SYS_ADMIN and are in test_session.
 */

#define _GNU_SOURCE	/* pipe2 */

#include "lib/libsession/driver.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/privsep.h"	/* privsep_monitor_fd */
#include "lib/libsession/session_uid.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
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
 * switch, before it forks, and says why on stderr, by its reach.
 */
static void
test_none_vm_nic_refused(void)
{
	static const struct {
		int		 net, reach;
		const char	*say;
	} t[] = {
		{ SESSION_NET_NAT, SESSION_REACH_LAN,
		    "net lan needs the privsep monitor" },
		{ SESSION_NET_SWITCH, SESSION_REACH_FULL,
		    "net full needs the privsep monitor" },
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
		cfg.reach = t[i].reach;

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

/* --- the privsep driver's CREATE answer --------------------------------- */

/* The descriptors open in this process above stdio. */
static int
open_fds(void)
{
	int	fd, n = 0;

	for (fd = 3; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) != -1)
			n++;
	return (n);
}

/*
 * privsep_create of a session of kind against a fake monitor whose
 * answer, a success, carries the nfds descriptors of fds (it keeps its
 * own copies, closed here).  The answer is queued before the request:
 * the control socket is a stream, each way its own buffer.  The create's
 * pid, and cfg as the driver left it.
 */
static pid_t
privsep_answer(int kind, const int *fds, int nfds,
    struct session_config *cfg)
{
	const struct session_driver	*d;
	struct helper_resp		 resp;
	struct iovec			 iov;
	struct msghdr			 mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	struct cmsghdr			*cp;
	pid_t				 pid = -1;
	int				 sv[2], i;

	memset(cfg, 0, sizeof(*cfg));
	cfg->name = "frame1";
	cfg->rootfs = "/";
	cfg->kind = kind;
	cfg->bus_fd = -1;
	if ((d = session_driver_lookup("privsep")) == NULL ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	memset(&resp, 0, sizeof(resp));
	resp.magic = HELPER_MAGIC_RESP;
	resp.pid = 4242;
	iov.iov_base = &resp;
	iov.iov_len = sizeof(resp);
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (nfds > 0) {
		memset(&cm, 0, sizeof(cm));
		cp = &cm.align;
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN((size_t)nfds * sizeof(int));
		memcpy(CMSG_DATA(cp), fds, (size_t)nfds * sizeof(int));
		mh.msg_control = cm.buf;
		mh.msg_controllen = CMSG_SPACE((size_t)nfds * sizeof(int));
	}
	if (sendmsg(sv[1], &mh, 0) == (ssize_t)sizeof(resp)) {
		privsep_monitor_fd = sv[0];
		pid = d->create(cfg);
		privsep_monitor_fd = -1;
	}
	for (i = 0; i < nfds; i++)
		(void)close(fds[i]);
	(void)close(sv[0]);
	(void)close(sv[1]);
	return (pid);
}

/* cfg's descriptors from a create closed. */
static void
privsep_close(struct session_config *cfg)
{
	if (cfg->bus_fd >= 0)
		(void)close(cfg->bus_fd);
	if (cfg->gfx_frame > 0)
		(void)close(cfg->gfx_frame);
}

/*
 * recv_resp and privsep_create (doc/design-vm-frames.md, decision 3):
 * the bus and a VM's frame channel taken, the second kept only for a VM
 * and only when it is a connected SOCK_SEQPACKET end that takes
 * descriptors; one descriptor, none; a third, its answer refused for
 * MSG_CTRUNC and nothing left open; a container's answer with two leaves
 * no extra descriptor.
 */
static void
test_privsep_answer(void)
{
	struct session_config	cfg;
	int			before, bus[2], fr[2], fds[4], pfd[2], ok;

	before = open_fds();

	/* A VM's two: the bus and its frame channel's end. */
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0 && net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1,
	    fr) == 0, "pairs");
	fds[0] = bus[0];
	fds[1] = fr[0];
	ok = privsep_answer(SESSION_KIND_VM, fds, 2, &cfg) == 4242 &&
	    cfg.bus_fd >= 0 && cfg.gfx_frame > 0 &&
	    net_sock_ok(cfg.gfx_frame, 1) &&
	    fcntl(cfg.gfx_frame, F_GETFD) == FD_CLOEXEC &&
	    write(cfg.gfx_frame, "f", 1) == 1;
	privsep_close(&cfg);
	ok = ok && open_fds() == before + 2;
	(void)close(bus[1]);
	(void)close(fr[1]);
	ASSERT(ok, "a VM's answer: the bus and the frame channel's end "
	    "taking descriptors, close-on-exec, in its config");

	/* One: the bus alone. */
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0, "bus pair");
	ok = privsep_answer(SESSION_KIND_VM, bus, 1, &cfg) == 4242 &&
	    cfg.bus_fd >= 0 && cfg.gfx_frame == 0;
	privsep_close(&cfg);
	(void)close(bus[1]);
	ASSERT(ok && open_fds() == before, "a VM's answer of one: the bus, "
	    "no frame channel");

	/* None: refused, nothing open. */
	ASSERT(privsep_answer(SESSION_KIND_VM, NULL, 0, &cfg) == -1 &&
	    open_fds() == before, "an answer with no descriptor: refused");

	/* A container's two: the second closed. */
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0 && net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1,
	    fr) == 0, "pairs");
	fds[0] = bus[0];
	fds[1] = fr[0];
	ok = privsep_answer(SESSION_KIND_CONTAINER, fds, 2, &cfg) == 4242 &&
	    cfg.bus_fd >= 0 && cfg.gfx_frame == 0 &&
	    open_fds() == before + 3;
	privsep_close(&cfg);
	(void)close(bus[1]);
	(void)close(fr[1]);
	ASSERT(ok && open_fds() == before, "a container's answer of two: the "
	    "bus, the second closed, no extra descriptor");

	/*
	 * A VM's second not a frame channel's end: one that takes none, a
	 * stream, a pipe.  Each closed.
	 */
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0 && net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1,
	    fr) == 0, "pairs");
	fds[0] = bus[0];
	fds[1] = fr[1];
	ok = privsep_answer(SESSION_KIND_VM, fds, 2, &cfg) == 4242 &&
	    cfg.gfx_frame == 0;
	privsep_close(&cfg);
	(void)close(bus[1]);
	(void)close(fr[0]);
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0 && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
	    fr) == 0, "pairs");
	fds[0] = bus[0];
	fds[1] = fr[0];
	ok = ok && privsep_answer(SESSION_KIND_VM, fds, 2, &cfg) == 4242 &&
	    cfg.gfx_frame == 0;
	privsep_close(&cfg);
	(void)close(bus[1]);
	(void)close(fr[1]);
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0 && pipe2(pfd, O_CLOEXEC) == 0, "pair and pipe");
	fds[0] = bus[0];
	fds[1] = pfd[0];
	ok = ok && privsep_answer(SESSION_KIND_VM, fds, 2, &cfg) == 4242 &&
	    cfg.gfx_frame == 0;
	privsep_close(&cfg);
	(void)close(bus[1]);
	(void)close(pfd[1]);
	ASSERT(ok && open_fds() == before, "a VM's second that takes none, "
	    "a stream or a pipe: closed");

	/* Three: no room for the third, MSG_CTRUNC, all closed. */
	ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    bus) == 0 && net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1,
	    fr) == 0 && pipe2(pfd, O_CLOEXEC) == 0, "pairs and pipe");
	fds[0] = bus[0];
	fds[1] = fr[0];
	fds[2] = pfd[0];
	ok = privsep_answer(SESSION_KIND_VM, fds, 3, &cfg) == -1;
	(void)close(bus[1]);
	(void)close(fr[1]);
	(void)close(pfd[1]);
	ASSERT(ok && open_fds() == before, "an answer of three: refused, "
	    "MSG_CTRUNC, nothing left open");
	PASS("privsep_answer");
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
	test_privsep_answer();

	printf("\n%d passed, %d skipped, %d failed\n",
	    pass_count, skip_count, fail_count);
	return (fail_count > 0 ? 1 : 0);
}
