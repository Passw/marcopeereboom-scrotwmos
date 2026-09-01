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
 * vm_wire_test — the host end of the wire, and the
 * launcher of it.
 *
 *   vm_wire_test <socket>   connect to qemu's virtconsole chardev
 *                           (the oracle where swm-vmm cannot
 *                           run) and speak the bus: HELLO, PING.
 *   vm_wire_test -s         a VM is a session: launch swm-vmm through
 *                           the none driver exactly as the compositor
 *                           would — socketpair, -f <fd> — speak the
 *                           bus, SHUTDOWN, destroy.
 *   vm_wire_test -s -k      the same, but kill -9 the VMM after the
 *                           handshake: the bus must read EOF, nothing
 *                           else.  Death is contained, not fatal.
 *
 * Exit 0 is the verdict.  The VMM inherits our stdout, so its serial
 * console lands in whatever log the harness gave us.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/driver.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>

#define EOF_WAIT_MS	10000	/* a dead VMM's socket closes at once */
#define DESTROY_MS	10000	/* TERM, then this, then KILL */
#define SHUTDOWN_GRACE_MS 2000	/* the contract: SHUTDOWN, a deadline, TERM */

/*
 * The grace is a contract constant, not a truth: a loaded box can
 * stall the guest past it, and the signals harness wants it at zero
 * to land TERM mid-SHUTDOWN on purpose.  SWM_SHUTDOWN_GRACE_MS
 * overrides; absent or unparsable means the default.
 */
static int
shutdown_grace(void)
{
	const char	*s;
	char		*end;
	long		 v;

	s = getenv("SWM_SHUTDOWN_GRACE_MS");
	if (s == NULL || *s == '\0')
		return (SHUTDOWN_GRACE_MS);
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < 0 || v > 60000)
		return (SHUTDOWN_GRACE_MS);
	return ((int)v);
}

/* build/regress/vm_wire_test -> build/vmm/swm-vmm, no PATH search. */
static void
find_vmm(char *buf, size_t len)
{
	ssize_t	n;
	char	*p;
	int	 i;

	n = readlink("/proc/self/exe", buf, len - 1);
	if (n <= 0)
		errx(1, "cannot resolve own path");
	buf[n] = '\0';
	for (i = 0; i < 3; i++) {
		p = strrchr(buf, '/');
		if (p == NULL)
			errx(1, "unexpected binary location");
		*p = '\0';
	}
	if (strlcat(buf, "/build/vmm/swm-vmm", len) >= len)
		errx(1, "vmm path too long");
}

/*
 * A VM session opens with a prologue the guest knows nothing about:
 * the VMM hands over the pixel window before the guest exists.  It
 * has to be taken off the socket with a bare read, before any bus
 * connection is built, or the bus sees SHM_CREATE where it expects
 * HELLO_ACK — and, worse, would put the VMM into the sequence space
 * the guest is about to start counting in.
 *
 * Returns the descriptor, or -1 when the VMM offered no window.
 */
static int
take_fb_prologue(int fd)
{
	struct bus_hdr		hdr;
	struct bus_shm_create	body;
	struct msghdr		mh;
	struct cmsghdr		*cp;
	struct iovec		iov[2];
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	ssize_t			n;
	int			passed = -1;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &body;
	iov[1].iov_len = sizeof(body);

	memset(&mh, 0, sizeof(mh));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	mh.msg_iov = iov;
	mh.msg_iovlen = 2;
	mh.msg_control = cmsg_buf.buf;
	mh.msg_controllen = sizeof(cmsg_buf.buf);

	do {
		n = recvmsg(fd, &mh, 0);
	} while (n == -1 && errno == EINTR);
	if (n != (ssize_t)(sizeof(hdr) + sizeof(body)) ||
	    hdr.type != BUS_MSG_SHM_CREATE)
		return (-1);

	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp)) {
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS)
			memcpy(&passed, CMSG_DATA(cp), sizeof(int));
	}
	return (passed);
}

/* The bus, client side: the fb prologue, then HELLO, then PING. */
static void
speak(struct bus_conn *conn)
{
	int	fbfd;

	fbfd = take_fb_prologue(conn->fd);
	if (fbfd >= 0) {
		printf("WIRE FB-WINDOW-OK\n");
		(void)close(fbfd);
	}
	if (bus_conn_handshake_client(conn) != 0)
		errx(1, "handshake failed");
	printf("WIRE HANDSHAKE-OK (peer v%u.%u)\n",
	    (unsigned)conn->peer_major, (unsigned)conn->peer_minor);
	if (bus_conn_ping(conn) != 0)
		errx(1, "ping failed");
	printf("WIRE PONG-OK\n");
	(void)fflush(stdout);
}

/* The peer is gone when its socket reads EOF; bounded, never assumed. */
static int
wait_eof(int fd)
{
	struct pollfd	pfd;
	char		b;
	ssize_t		n;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, EOF_WAIT_MS) <= 0)
		return (0);
	n = read(fd, &b, 1);
	return (n == 0);
}

static int
run_socket(const char *path)
{
	struct sockaddr_un	 sun;
	struct bus_conn		 conn;
	int			 fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd == -1)
		err(1, "socket");
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlcpy(sun.sun_path, path, sizeof(sun.sun_path)) >=
	    sizeof(sun.sun_path))
		errx(1, "socket path too long");
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "connect %s", path);
	bus_conn_init(&conn, fd, BUS_ROLE_COMPOSITOR);
	speak(&conn);
	(void)close(fd);
	return (0);
}

/*
 * A VM is a session.  The none driver does what the monitor's recipe
 * will do without the cgroup and identity: socketpair, fork, exec
 * swm-vmm -f <fd>.  Then the compositor's side of the contract:
 * SHUTDOWN over the bus, destroy (TERM, deadline, KILL), EOF.
 */
static int
run_session(int kill9)
{
	static char			 vmm[PATH_MAX];
	const struct session_driver	*d = &session_driver_none;
	struct session_config		 cfg;
	struct bus_conn			 conn;
	struct bus_msg			 msg;
	struct timespec			 t0, t1;
	long long			 ms;
	pid_t				 pid;

	find_vmm(vmm, sizeof(vmm));
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "wire";
	cfg.rootfs = "/";
	cfg.daemon_path = vmm;
	cfg.net = SESSION_NET_HOST;
	if (d->init() != 0)
		errx(1, "driver init failed");
	pid = d->create(&cfg);
	if (pid <= 0)
		err(1, "create failed");
	printf("WIRE SESSION pid %d bus fd %d\n", (int)pid, cfg.bus_fd);
	(void)fflush(stdout);

	bus_conn_init(&conn, cfg.bus_fd, BUS_ROLE_COMPOSITOR);
	speak(&conn);

	if (kill9) {
		if (kill(pid, SIGKILL) != 0)
			err(1, "kill");
		if (!wait_eof(cfg.bus_fd))
			errx(1, "no EOF after SIGKILL");
		printf("WIRE EOF-OK after kill\n");
		if (waitpid(pid, NULL, 0) != pid)
			err(1, "waitpid");
		printf("WIRE REAPED-OK\n");
		/*
		 * Destroy after the reap: the compositor's SIGCHLD
		 * sweep wins this race in production, so the driver
		 * must treat an already-reaped pid as gone — ESRCH on
		 * the kill, ECHILD on the wait — quickly, not by
		 * polling out its timeout and SIGKILLing a recycled
		 * pid.  The deadline check is the regression's teeth.
		 */
		if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
			err(1, "clock_gettime");
		if (d->destroy(pid, cfg.name, DESTROY_MS) != 0)
			errx(1, "destroy after reap failed");
		if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0)
			err(1, "clock_gettime");
		ms = (t1.tv_sec - t0.tv_sec) * 1000 +
		    (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (ms > 1000)
			errx(1, "destroy of a reaped pid took %lld ms",
			    (long long)ms);
		printf("WIRE DESTROY-REAPED-OK\n");
		(void)close(cfg.bus_fd);
		return (0);
	}

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	if (bus_conn_send(&conn, &msg) != 0)
		errx(1, "send SHUTDOWN failed");
	printf("WIRE SHUTDOWN-SENT\n");
	(void)fflush(stdout);
	/*
	 * The contract gives the guest a deadline to act on SHUTDOWN
	 * before TERM: the agent needs vcpu time to read it, say so on
	 * serial, and power off.
	 */
	(void)poll(NULL, 0, shutdown_grace());
	if (d->destroy(pid, cfg.name, DESTROY_MS) != 0)
		errx(1, "destroy failed");
	printf("WIRE DESTROY-OK\n");
	if (!wait_eof(cfg.bus_fd))
		errx(1, "no EOF after destroy");
	printf("WIRE EOF-OK\n");
	(void)close(cfg.bus_fd);
	return (0);
}

int
main(int argc, char **argv)
{
	int	ch, spawn = 0, kill9 = 0;

	/*
	 * The VMM can die between our handshake and our next send;
	 * that must surface as an errx with a reason, not death by
	 * SIGPIPE with no diagnostic.  libbus sends MSG_NOSIGNAL,
	 * this is the belt to that suspenders.
	 */
	(void)signal(SIGPIPE, SIG_IGN);

	while ((ch = getopt(argc, argv, "sk")) != -1) {
		switch (ch) {
		case 's':
			spawn = 1;
			break;
		case 'k':
			kill9 = 1;
			break;
		default:
			errx(1, "usage: vm_wire_test <socket> | -s [-k]");
		}
	}
	argc -= optind;
	argv += optind;
	if (spawn && argc == 0)
		return (run_session(kill9));
	if (!spawn && !kill9 && argc == 1)
		return (run_socket(argv[0]));
	errx(1, "usage: vm_wire_test <socket> | -s [-k]");
}
