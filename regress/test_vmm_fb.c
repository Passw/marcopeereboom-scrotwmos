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
 * The pixel window, from the compositor's side of the socket.
 *
 * Stands in for the compositor: takes the launcher's end of a
 * socketpair, runs swm-vmm against it, and interrogates what arrives.
 * The properties asserted here are the ones a reviewer asked for and
 * that nothing else can check — that the descriptor is a capability
 * cut down to reading, that it is sealed at a fixed size, and that it
 * arrives before the guest says anything, since the VMM and the guest
 * must not share a sequence space.  Then the guest's side of the
 * window: its compositor announces no region of its own (the VMM's is
 * the only one) and ships no frame before a client maps, so the first
 * thing it says after OUTPUT_SIZE is the answer to a PING; and a
 * SHUTDOWN is answered by the guest's own power-off, which is what
 * ends the VMM — not the deadline, which exits 0 too.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* F_SETPIPE_SZ */
#endif

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "vmm/vmm_exit.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	tests, failures;

/* The size the host claims, small enough to check every pixel of. */
#define FB_W	64
#define FB_H	48


static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		failures++;
		printf("  FAIL: %s\n", what);
	}
}

/*
 * Receive the prologue exactly as the compositor does: on a throwaway
 * connection, before the real one exists, so the VMM's message never
 * enters the guest's sequence space.
 */
static int
take_prologue(int fd, struct bus_shm_create *body, int *passed)
{
	struct bus_conn	pro;
	struct bus_msg	msg;

	bus_conn_init(&pro, fd, BUS_ROLE_COMPOSITOR);
	if (bus_conn_recv_fd(&pro, &msg, passed) != 0)
		return (-1);
	if (msg.hdr.type != BUS_MSG_SHM_CREATE) {
		if (*passed >= 0)
			(void)close(*passed);
		*passed = -1;
		return (-1);
	}
	*body = msg.u.shm_create;
	return (0);
}

/*
 * One VMM, its bus on sv[0] and everything it says — the guest's
 * serial on stdout and the VMM's own record on stderr — on ep[0].
 * Both ends of every pair the child does not keep are closed here, so
 * a later failure path cannot close a number that has since become
 * someone else's.
 */
/*
 * Everything the VMM said, or its last half when it said more than
 * fits: enough to find a line in, and a short read from a signal is
 * not the end of it.
 */
static ssize_t
drain(int fd, char *buf, size_t len)
{
	ssize_t	n, got = 0;

	for (;;) {
		n = read(fd, buf + got, len - 1 - (size_t)got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += n;
		if ((size_t)got >= len - 1) {
			memmove(buf, buf + len / 2, (size_t)got - len / 2);
			got -= len / 2;
		}
	}
	buf[got] = '\0';
	return (got);
}

static pid_t
start_vmm(const char *vmm, const char *blobdir, int *sv, int *ep)
{
	pid_t	pid;

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return (-1);
	}
	if (pid == 0) {
		char	fdarg[16];

		(void)close(sv[0]);
		(void)close(ep[0]);
		if (dup2(ep[1], STDERR_FILENO) != STDERR_FILENO ||
		    dup2(ep[1], STDOUT_FILENO) != STDOUT_FILENO)
			_exit(127);
		(void)close(ep[1]);
		(void)snprintf(fdarg, sizeof(fdarg), "%d", sv[1]);
		if (blobdir != NULL)
			execl(vmm, vmm, "-d", blobdir, "-t", "30", "-f",
			    fdarg, (char *)NULL);
		else
			execl(vmm, vmm, "-t", "30", "-f", fdarg,
			    (char *)NULL);
		_exit(127);
	}
	(void)close(sv[1]);
	(void)close(ep[1]);
	return (pid);
}

int
main(int argc, char **argv)
{
	struct bus_shm_create	body;
	struct bus_conn		conn;
	struct bus_msg		msg;
	struct stat		sb;
	const char		*vmm;
	pid_t			pid;
	void			*ro, *rw;
	static char		errlog[65536];

	int			sv[2], ep[2], passed = -1, status, ended, last;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <swm-vmm> [blobdir]\n", argv[0]);
		return (2);
	}
	vmm = argv[1];

	printf("--- test_vmm_fb ---\n");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		perror("socketpair");
		return (2);
	}
	/*
	 * The VMM's stderr, its record and its verdict, read at the
	 * end.  A pipe holds 64 KiB by default and the VMM's serial
	 * budget is a megabyte, so a guest that talks more than the
	 * pipe holds blocks the VMM in write(2) — where it stops
	 * serving the bus, and the exchange below blocks forever
	 * against a peer that is waiting on this test to read.  Ask
	 * for room for the whole budget; a kernel that refuses leaves
	 * the default, which is what this was.
	 */
	if (pipe(ep) != 0) {
		perror("pipe");
		return (2);
	}
	(void)fcntl(ep[0], F_SETPIPE_SZ, 1024 * 1024);

	pid = start_vmm(vmm, argc >= 3 ? argv[2] : NULL, sv, ep);
	if (pid < 0)
		return (2);

	if (take_prologue(sv[0], &body, &passed) != 0) {
		check(0, "the VMM announces the window before the guest");
		goto done;
	}
	check(1, "the VMM announces the window before the guest speaks");
	check(body.shm_id != 0, "the announcement names a region");
	check(body.size > 0, "the announcement carries a size");
	check(passed >= 0, "a descriptor rides with it");

	if (passed < 0)
		goto done;

	check(fstat(passed, &sb) == 0 && (size_t)sb.st_size == body.size,
	    "the descriptor is exactly the size announced");

	/*
	 * The compositor reads pixels and never writes them.  A
	 * writable descriptor here would let a compromised compositor
	 * write into memory the guest reads.
	 */
	rw = mmap(NULL, (size_t)body.size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, passed, 0);
	check(rw == MAP_FAILED,
	    "the descriptor cannot be mapped writable");
	if (rw != MAP_FAILED)
		(void)munmap(rw, (size_t)body.size);
	check(write(passed, "x", 1) == -1,
	    "nor written: the region is sealed against writes");

	ro = mmap(NULL, (size_t)body.size, PROT_READ, MAP_SHARED, passed, 0);
	check(ro != MAP_FAILED, "it can be mapped for reading");
	if (ro != MAP_FAILED)
		(void)munmap(ro, (size_t)body.size);

	/* Sealed: the object cannot be resized under the mapping. */
	check(ftruncate(passed, (off_t)body.size / 2) != 0,
	    "the region cannot be shrunk out from under a mapping");

	/*
	 * Now be the compositor properly: the prologue was taken with a
	 * bare recvmsg, so a bus connection built afterwards starts on
	 * the guest's own first message and its sequence numbering.
	 * That this handshake succeeds at all is the evidence that the
	 * VMM and the guest do not share a sequence space.
	 */
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	if (bus_conn_handshake_client(&conn) != 0) {
		check(0, "the guest handshakes after the prologue");
		goto done;
	}
	check(1, "the guest handshakes after the prologue is consumed");

	/*
	 * The guest's compositor draws into the VMM's window and
	 * announces no region of its own; with no client mapped it
	 * ships no frame either.  The stream is ordered, so the first
	 * message after OUTPUT_SIZE and a PING is the PONG, or the guest
	 * said something it must not.
	 */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
	msg.hdr.len = sizeof(msg.u.output_size);
	msg.u.output_size.width = FB_W;
	msg.u.output_size.height = FB_H;
	if (bus_conn_send(&conn, &msg) != 0) {
		check(0, "OUTPUT_SIZE reaches the guest");
		goto done;
	}
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.len = 0;
	if (bus_conn_send(&conn, &msg) != 0 ||
	    bus_conn_recv(&conn, &msg) != 0) {
		check(0, "the guest answers a PING after OUTPUT_SIZE");
		goto done;
	}
	check(msg.hdr.type == BUS_MSG_PONG,
	    "the guest's first word after OUTPUT_SIZE is the PONG: "
	    "no region announced, no frame before a client maps");

	/*
	 * SHUTDOWN ends the guest by its own hand: the compositor
	 * exits, its PID 1 powers the machine off through ACPI, and the
	 * VMM says so and exits 0.  The wire closes first, from our side
	 * of it an EOF; the deadline would exit 0 too, so the VMM's own
	 * line is what proves the power-off.
	 */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	if (bus_conn_send(&conn, &msg) != 0) {
		check(0, "SHUTDOWN reaches the guest");
		goto done;
	}
	/* Nothing else may follow: the next thing on the wire is its end. */
	ended = 1;
	last = -1;
	while (bus_conn_recv(&conn, &msg) == 0) {
		ended = 0;
		last = (int)msg.hdr.type;
	}
	if (!ended)
		printf("    after SHUTDOWN the guest still sent type %d\n",
		    last);
	check(ended, "after SHUTDOWN the wire ends, with nothing else said");
	(void)close(sv[0]);
	sv[0] = -1;
	(void)drain(ep[0], errlog, sizeof(errlog));
	(void)waitpid(pid, &status, 0);
	pid = -1;
	if (!(WIFEXITED(status) && WEXITSTATUS(status) == VMM_EXIT_CLEAN &&
	    strstr(errlog, "guest powered off") != NULL))
		printf("    VMM output:\n%s\n", errlog);
	check(WIFEXITED(status) && WEXITSTATUS(status) == VMM_EXIT_CLEAN &&
	    strstr(errlog, "guest powered off") != NULL,
	    "the guest powered itself off and the VMM exited 0");

	(void)close(passed);
	passed = -1;

	/*
	 * A second guest, whose compositor is made to die: what follows
	 * the prologue is not a HELLO but a message of no type, so the
	 * handshake fails and the compositor exits 1.  Its PID 1 must
	 * then end the guest as a reboot — the FADT's reset register,
	 * exit 4 — not as the clean power-off a SHUTDOWN earns, and the
	 * VMM must say which.  The blob's kernel is a Linux one, which
	 * takes the register only when told to on its command line.
	 */
	(void)close(ep[0]);
	ep[0] = -1;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		check(0, "a second guest could be started");
		goto done;
	}
	if (pipe(ep) != 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		sv[0] = -1;
		check(0, "a second guest could be started");
		goto done;
	}
	pid = start_vmm(vmm, argc >= 3 ? argv[2] : NULL, sv, ep);
	if (pid < 0) {
		check(0, "a second guest could be started");
		goto done;
	}
	if (take_prologue(sv[0], &body, &passed) != 0) {
		check(0, "the second guest's window is announced");
		goto done;
	}
	(void)close(passed);
	passed = -1;
	/*
	 * An OUTPUT_SIZE dressed as a HELLO.  A message of no type dies
	 * in the type table, and a zero body dies on the endian magic,
	 * so neither reaches the handshake's own rule that the first
	 * word must be a HELLO.  This one does: width sits exactly where
	 * hello.endian sits and carries the magic, height where the
	 * major version sits and carries that — so every check after the
	 * type check would pass it, and only the type check can refuse.
	 */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
	msg.hdr.len = sizeof(msg.u.output_size);
	msg.u.output_size.width = BUS_ENDIAN_MAGIC;
	msg.u.output_size.height = BUS_VERSION_MAJOR;
	{
		ssize_t	w;

		w = write(sv[0], &msg.hdr, sizeof(msg.hdr) + msg.hdr.len);
		check(w == (ssize_t)(sizeof(msg.hdr) + msg.hdr.len),
		    "a message that is not a HELLO but would pass every "
		    "check after the type opens the wire");
	}
	(void)drain(ep[0], errlog, sizeof(errlog));
	(void)waitpid(pid, &status, 0);
	pid = -1;
	/*
	 * Exit 4 is the register being written and nothing more: a
	 * panic, a PID 1 that died and a compositor killed for not
	 * dropping all reach it too.  What names this one is PID 1's own
	 * line about the child it reaped, on the guest's serial.
	 */
	if (!(WIFEXITED(status) && WEXITSTATUS(status) == VMM_EXIT_REBOOT &&
	    strstr(errlog, "guest asked to reboot") != NULL &&
	    strstr(errlog, "compositor ended: status 1") != NULL))
		printf("    VMM output:\n%s\n", errlog);
	check(WIFEXITED(status) && WEXITSTATUS(status) == VMM_EXIT_REBOOT &&
	    strstr(errlog, "guest asked to reboot") != NULL &&
	    strstr(errlog, "compositor ended: status 1") != NULL,
	    "a compositor whose handshake fails ends the guest as a reboot: "
	    "exit 4, and PID 1 says it was the compositor");
	(void)close(sv[0]);
	sv[0] = -1;

done:
	if (pid > 0) {
		(void)kill(pid, SIGTERM);
		(void)waitpid(pid, &status, 0);
	}
	if (sv[0] >= 0)
		(void)close(sv[0]);
	if (passed >= 0)
		(void)close(passed);
	if (ep[0] >= 0)
		(void)close(ep[0]);

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
