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
 * test_swm_make -- the maker of a session's given buffers (decision 16,
 * (bin/scrotwmd/make.c) on this box's render node: one MAKE
 * of two LINEAR buffers answered with two BUF_ADDs, each its dma-buf
 * beside it, the size and modifier asked, and an exit of 0; once it is
 * reaped, each dma-buf's count reads 1, dom0's fd alone (the maker kept
 * nothing), and every byte reads 0 (a new object).  A MAKE of five, and
 * a message that is no MAKE: exit 2, no buffer.
 *
 * usage: test_swm_make swm-make
 */

#include "bin/swm-wl/wl_fbuf.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures, tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static const char	*maker;
static char		 node[32];

/* The maker on a new bus, its node at fd 4: its pid, the bus in c. */
static pid_t
spawn(struct bus_conn *c)
{
	pid_t	pid;
	int	sv[2], nfd;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    (nfd = open(node, O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	if ((pid = fork()) == 0) {
		if (dup2(sv[1], 3) < 0 || dup2(nfd, 4) < 0)
			_exit(127);
		execl(maker, maker, (char *)NULL);
		_exit(127);
	}
	(void)close(sv[1]);
	(void)close(nfd);
	bus_conn_init(c, sv[0], BUS_ROLE_COMPOSITOR);
	if (pid < 0 || bus_conn_handshake_client(c) != 0)
		return (-1);
	return (pid);
}

static int
reap(pid_t pid)
{
	int	st;

	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* Every byte of a LINEAR buffer's first stride * h bytes is 0. */
static int
zero(int fd, uint64_t len)
{
	const uint8_t	*p;
	uint64_t	 i;
	int		 ok = 1;

	if ((p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0)) == MAP_FAILED)
		return (0);
	for (i = 0; i < len && ok; i++)
		ok = p[i] == 0;
	(void)munmap((void *)(uintptr_t)p, len);
	return (ok);
}

static void
made(void)
{
	struct bus_conn	c;
	struct bus_msg	m;
	pid_t		pid;
	int		fd[2] = { -1, -1 }, i, ok = 1, rc;

	if ((pid = spawn(&c)) < 0) {
		check(0, "the maker starts and says hello");
		return;
	}
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_MAKE;
	m.hdr.len = sizeof(m.u.make);
	m.u.make.epoch = 5;
	m.u.make.width = 1280;
	m.u.make.height = 720;
	m.u.make.format = BUS_BUF_XRGB8888;
	m.u.make.modifier = 0;
	m.u.make.n = 2;
	(void)bus_conn_send(&c, &m);
	for (i = 0; i < 2; i++) {
		ok &= bus_conn_recv_fd(&c, &m, &fd[i]) == 0 &&
		    m.hdr.type == BUS_MSG_BUF_ADD && fd[i] >= 0 &&
		    m.u.buf_add.epoch == 5 &&
		    m.u.buf_add.serial == (uint64_t)i + 1 &&
		    m.u.buf_add.width == 1280 && m.u.buf_add.height == 720 &&
		    m.u.buf_add.modifier == 0 && m.u.buf_add.planes == 1 &&
		    m.u.buf_add.stride[0] >= 1280 * 4 &&
		    bus_msg_validate_buf_add(&m.u.buf_add) == 0;
		if (i == 0 && ok)
			ok &= zero(fd[0], m.u.buf_add.stride[0] * 720);
	}
	rc = reap(pid);
	check(ok && rc == 0, "a MAKE of two: two BUF_ADDs of the size and "
	    "modifier asked, each its dma-buf, the first all 0; exit 0");
	check(fbuf_count(fd[0], "/proc/self/fdinfo") == 1 &&
	    fbuf_count(fd[1], "/proc/self/fdinfo") == 1,
	    "reaped, each dma-buf's count is 1: dom0's fd alone");
	for (i = 0; i < 2; i++)
		if (fd[i] >= 0)
			(void)close(fd[i]);
	bus_conn_close(&c);
	(void)close(bus_conn_fd(&c));
}

/* msg sent: the maker exits 2, and nothing comes back. */
static void
refused(const struct bus_msg *msg, const char *what)
{
	struct bus_conn	c;
	struct bus_msg	m;
	pid_t		pid;
	int		fd = -1, got;

	if ((pid = spawn(&c)) < 0) {
		check(0, what);
		return;
	}
	(void)bus_conn_send(&c, msg);
	got = bus_conn_recv_fd(&c, &m, &fd) == 0;
	if (fd >= 0)
		(void)close(fd);
	check(!got && reap(pid) == 2, what);
	bus_conn_close(&c);
	(void)close(bus_conn_fd(&c));
}

int
main(int argc, char *argv[])
{
	struct bus_msg	m;
	struct stat	st;
	int		i;

	printf("=== test_swm_make ===\n");
	if (argc != 2) {
		fprintf(stderr, "usage: test_swm_make swm-make\n");
		return (2);
	}
	maker = argv[1];
	for (i = 128; i < 192; i++) {
		(void)snprintf(node, sizeof(node), "/dev/dri/renderD%d", i);
		if (stat(node, &st) == 0 && S_ISCHR(st.st_mode) &&
		    access(node, R_OK | W_OK) == 0)
			break;
	}
	if (i == 192) {
		printf("  SKIP: no render node\n");
		return (0);
	}
	made();
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_MAKE;
	m.hdr.len = sizeof(m.u.make);
	m.u.make.epoch = 5;
	m.u.make.width = 64;
	m.u.make.height = 64;
	m.u.make.format = BUS_BUF_XRGB8888;
	m.u.make.n = BUS_BUF_LIVE + 1;
	refused(&m, "a MAKE of five: exit 2, no buffer");
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_PING;
	refused(&m, "a PING in place of a MAKE: exit 2, no buffer");
	printf("\n--- %d/%d passed, %d failed ---\n", tests - failures, tests,
	    failures);
	return (failures > 0);
}
