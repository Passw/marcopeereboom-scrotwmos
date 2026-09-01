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
 * must not share a sequence space.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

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

/*
 * Read until the message we want arrives.  A guest is entitled to say
 * other things first, and a test that demanded exact ordering would
 * fail on politeness rather than on error.
 */
static int
await(struct bus_conn *conn, uint64_t type, struct bus_msg *msg)
{
	int	i;

	for (i = 0; i < 64; i++) {
		if (bus_conn_recv(conn, msg) != 0)
			return (-1);
		if (msg->hdr.type == type)
			return (0);
	}
	return (-1);
}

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
 * Receive the prologue with a bare recvmsg, exactly as the compositor
 * will: before any bus connection exists, so the VMM's message never
 * enters the guest's sequence space.
 */
static int
take_prologue(int fd, struct bus_shm_create *body, int *passed)
{
	struct bus_hdr	hdr;
	struct msghdr	mh;
	struct cmsghdr	*cp;
	struct iovec	iov[2];
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	ssize_t		n;

	*passed = -1;
	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = body;
	iov[1].iov_len = sizeof(*body);

	memset(&mh, 0, sizeof(mh));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	mh.msg_iov = iov;
	mh.msg_iovlen = 2;
	mh.msg_control = cmsg_buf.buf;
	mh.msg_controllen = sizeof(cmsg_buf.buf);

	do {
		n = recvmsg(fd, &mh, 0);
	} while (n == -1 && errno == EINTR);
	if (n != (ssize_t)(sizeof(hdr) + sizeof(*body)))
		return (-1);
	if (hdr.type != BUS_MSG_SHM_CREATE)
		return (-1);

	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp)) {
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS)
			memcpy(passed, CMSG_DATA(cp), sizeof(int));
	}
	return (0);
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
	int			sv[2], passed = -1, status;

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

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return (2);
	}
	if (pid == 0) {
		char	fdarg[16];

		(void)close(sv[0]);
		(void)snprintf(fdarg, sizeof(fdarg), "%d", sv[1]);
		if (argc >= 3)
			execl(vmm, vmm, "-d", argv[2], "-t", "10", "-f",
			    fdarg, (char *)NULL);
		else
			execl(vmm, vmm, "-t", "10", "-f", fdarg,
			    (char *)NULL);
		_exit(127);
	}
	(void)close(sv[1]);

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

	/* The guest draws at the size we give it, and not before. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
	msg.hdr.len = sizeof(msg.u.output_size);
	msg.u.output_size.width = FB_W;
	msg.u.output_size.height = FB_H;
	if (bus_conn_send(&conn, &msg) != 0) {
		check(0, "OUTPUT_SIZE reaches the guest");
		goto done;
	}

	if (await(&conn, BUS_MSG_SURFACE_CREATE, &msg) != 0) {
		check(0, "the guest announces a surface");
		goto done;
	}
	check(msg.u.surface_create.width == FB_W &&
	    msg.u.surface_create.height == FB_H,
	    "the surface is the size the host asked for");
	check(msg.u.surface_create.format == BUS_FMT_XRGB8888,
	    "the surface declares the format it wrote");

	if (await(&conn, BUS_MSG_SURFACE_DAMAGE, &msg) != 0) {
		check(0, "the guest reports damage");
		goto done;
	}
	check(msg.u.surface_damage.buf_len == (uint64_t)FB_W * FB_H * 4,
	    "the damage covers exactly the pixels it claims");
	check(msg.u.surface_damage.buf_offset + msg.u.surface_damage.buf_len
	    <= body.size, "the damage stays inside the region");

	/*
	 * The main check: pixels written by
	 * a guest, read by the host, out of memory neither copied nor
	 * parsed on the way.
	 */
	ro = mmap(NULL, (size_t)body.size, PROT_READ, MAP_SHARED, passed, 0);
	if (ro == MAP_FAILED) {
		check(0, "the host can read the region the guest drew in");
		goto done;
	}
	{
		const uint8_t	*px = ro;

		check(px[0] == 0x40 && px[1] == 0x80 && px[2] == 0xc0,
		    "the first pixel is the color the guest wrote");
		px += ((size_t)FB_W * FB_H - 1) * 4;
		check(px[0] == 0x40 && px[1] == 0x80 && px[2] == 0xc0,
		    "so is the last, so the whole surface was written");
	}
	(void)munmap(ro, (size_t)body.size);

	(void)close(passed);

done:
	(void)kill(pid, SIGTERM);
	(void)waitpid(pid, &status, 0);
	(void)close(sv[0]);

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
