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
 * place_poke -- a hostile client of swmtool ct's place helper, for
 * test_ct_rootless.sh: each mode one way to break the wire, the answer
 * printed as "<status> <why>" (or "closed", "none" by the deadline).
 *
 *   good <name> <image>  one request, as the client sends it
 *   rm <name>            a rm's request, no client's checks before it
 *   clone <src> <dst>    a clone's request, likewise
 *   big                  a request and more bytes after it
 *   garbage              a request's size of random bytes
 *   short                ten bytes, then the write side shut
 *   slow <secs>          ten bytes, then silence: the seconds it took
 *			  the helper to answer and close
 *   flood <n>            n connections held open, silent, then one
 *			  more's answer
 *   nat <name> <ns|->    to vmnat's socket: name's NICs asked, vmnat0,
 *			  the fd of the net namespace file ns sent (-:
 *			  none)
 *   nat2 <name> <ns>     the same, ns's fd sent twice
 *   natfd <name> <fd>    the same, the fd already open as fd
 *   lease <user> <name>  to vmnat's socket: a lease told, as a keeper
 *			  once did (vmnat learns leases on its own side)
 */

#include "installer/ct.h"

#include <sys/random.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>

#include <err.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int
dial_at(const char *sock)
{
	struct sockaddr_un	sun;
	int			fd;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, sock, sizeof(sun.sun_path));
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "%s", sock);
	return (fd);
}

static int
dial(void)
{
	return (dial_at(CT_PLACE_SOCK));
}

static int	answer(int, int);

/* q to vmnat's socket, ns (-1: none) with it n times, its answer printed. */
static int
nat(const struct ct_nat_req *q, int ns, int n)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	}		 cm;
	int		 two[2];
	struct msghdr	 mh;
	struct cmsghdr	*c;
	struct iovec	 iov;
	int		 fd;

	memset(&mh, 0, sizeof(mh));
	iov.iov_base = (void *)(uintptr_t)q;
	iov.iov_len = sizeof(*q);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (ns >= 0) {
		memset(&cm, 0, sizeof(cm));
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		two[0] = two[1] = ns;
		mh.msg_controllen = CMSG_SPACE((size_t)n * sizeof(int));
		c->cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
		memcpy(CMSG_DATA(c), two, (size_t)n * sizeof(int));
	}
	fd = dial_at(CT_NAT_SOCK);
	(void)sendmsg(fd, &mh, MSG_NOSIGNAL);
	return (answer(fd, 90));
}

/* The answer on fd, waited for secs at most, printed.  0, or 1. */
static int
answer(int fd, int secs)
{
	struct ct_place_ans	a;
	struct pollfd		p = { fd, POLLIN, 0 };
	ssize_t			n;

	if (poll(&p, 1, secs * 1000) <= 0) {
		printf("none\n");
		return (1);
	}
	n = recv(fd, &a, sizeof(a), MSG_WAITALL);
	if (n != (ssize_t)sizeof(a)) {
		printf("closed\n");
		return (1);
	}
	a.why[sizeof(a.why) - 1] = '\0';
	printf("%d %s\n", (int)a.status, a.status == 0 ? "done" : a.why);
	return (0);
}

static void
req(struct ct_place_req *q, const char *name, const char *image)
{
	memset(q, 0, sizeof(*q));
	q->magic = CT_PLACE_MAGIC;
	q->op = CT_PLACE_CREATE;
	q->disk = 1LL << 30;		/* a create takes a limit */
	(void)strlcpy(q->name, name, sizeof(q->name));
	(void)strlcpy(q->image, image, sizeof(q->image));
}

int
main(int argc, char **argv)
{
	struct ct_nat_req	 nq;
	struct ct_place_req	 q;
	struct timespec		 t0, t1;
	unsigned char		 b[sizeof(q) + 64];
	int			 fd, i, n, *fds;

	if (argc == 4 && strcmp(argv[1], "good") == 0) {
		req(&q, argv[2], argv[3]);
		fd = dial();
		(void)send(fd, &q, sizeof(q), MSG_NOSIGNAL);
		return (answer(fd, 600));
	}
	if (argc == 3 && strcmp(argv[1], "rm") == 0) {
		req(&q, argv[2], "");
		q.op = CT_PLACE_RM;
		q.disk = 0;
		fd = dial();
		(void)send(fd, &q, sizeof(q), MSG_NOSIGNAL);
		return (answer(fd, 600));
	}
	if (argc == 4 && strcmp(argv[1], "clone") == 0) {
		req(&q, argv[3], argv[2]);
		q.op = CT_PLACE_CLONE;
		q.disk = 0;
		fd = dial();
		(void)send(fd, &q, sizeof(q), MSG_NOSIGNAL);
		return (answer(fd, 600));
	}
	if (argc == 2 && strcmp(argv[1], "big") == 0) {
		req(&q, "big", "img-1");
		memset(b, 'x', sizeof(b));
		memcpy(b, &q, sizeof(q));
		fd = dial();
		(void)send(fd, b, sizeof(b), MSG_NOSIGNAL);
		return (answer(fd, 30));
	}
	if (argc == 2 && strcmp(argv[1], "garbage") == 0) {
		if (getrandom(b, sizeof(q), 0) != (ssize_t)sizeof(q))
			err(1, "getrandom");
		fd = dial();
		(void)send(fd, b, sizeof(q), MSG_NOSIGNAL);
		return (answer(fd, 30));
	}
	if (argc == 2 && strcmp(argv[1], "short") == 0) {
		fd = dial();
		memset(b, 0, 10);
		(void)send(fd, b, 10, MSG_NOSIGNAL);
		(void)shutdown(fd, SHUT_WR);
		return (answer(fd, 30));
	}
	if (argc == 3 && strcmp(argv[1], "slow") == 0) {
		fd = dial();
		memset(b, 0, 10);
		(void)clock_gettime(CLOCK_MONOTONIC, &t0);
		(void)send(fd, b, 10, MSG_NOSIGNAL);
		n = answer(fd, atoi(argv[2]));
		(void)clock_gettime(CLOCK_MONOTONIC, &t1);
		printf("after %lld s\n", (long long)(t1.tv_sec - t0.tv_sec));
		return (n);
	}
	if (argc == 3 && strcmp(argv[1], "flood") == 0) {
		n = atoi(argv[2]);
		if (n < 1 || n > 1000 || (fds = calloc((size_t)n,
		    sizeof(*fds))) == NULL)
			errx(1, "flood %s", argv[2]);
		for (i = 0; i < n; i++)
			fds[i] = dial();
		/* The helper's loop: each held one forked first. */
		(void)usleep(500000);
		fd = dial();
		return (answer(fd, 30));
	}
	if (argc == 4 && (strcmp(argv[1], "nat") == 0 ||
	    strcmp(argv[1], "nat2") == 0 || strcmp(argv[1], "natfd") == 0 ||
	    strcmp(argv[1], "lease") == 0)) {
		memset(&nq, 0, sizeof(nq));
		nq.magic = CT_NAT_MAGIC;
		if (strcmp(argv[1], "lease") != 0) {
			nq.op = CT_NAT_NICS;
			nq.nic[0] = CT_NAT_VMNAT;
			(void)strlcpy(nq.name, argv[2], sizeof(nq.name));
			if (strcmp(argv[1], "natfd") == 0)
				fd = atoi(argv[3]);
			else if (strcmp(argv[3], "-") == 0)
				fd = -1;
			else if ((fd = open(argv[3], O_RDONLY |
			    O_CLOEXEC)) < 0)
				err(1, "%s", argv[3]);
			return (nat(&nq, fd, strcmp(argv[1], "nat2") == 0 ?
			    2 : 1));
		}
		nq.op = 3;		/* a lease told: no request now */
		(void)strlcpy(nq.name, argv[3], sizeof(nq.name));
		return (nat(&nq, -1, 0));
	}
	fprintf(stderr, "usage: place_poke good <name> <image> | rm <name> | "
	    "clone <src> <dst> | big | "
	    "garbage | short | slow <secs> | flood <n> | nat <name> <ns|-> "
	    "| nat2 <name> <ns> | natfd <name> <fd> | lease <user> <name>\n");
	return (2);
}
