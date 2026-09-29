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
 * bulk_serve -- a host past the net VM's uplink for test_vm_switch:
 * on ADDR:PORT, each connection is sent BYTES bytes of 'z' and
 * closed, until SECONDS have passed.  Full-size frames, through the NAT,
 * that a client counts.  Prints one line a connection: its peer and the
 * bytes sent.
 *
 * With "hold" (4c-2's carrier leg): each connection's accept stamped,
 * half its bytes sent and stamped, then held until SIGUSR1 (or SECONDS),
 * the rest sent, and its close stamped -- CLOCK_MONOTONIC ms, the clock
 * test_vm_switch stamps its link's down and up with -- so a row can say
 * the flow spanned the outage.  The send timeout is then 60 s: a link
 * down 3 s and TCP's backoff after it is no short count.
 *
 * usage: bulk_serve ADDR PORT BYTES SECONDS [hold]
 */

#include <sys/socket.h>
#include <sys/time.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long long
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* Up to n bytes of buf sent on c: the count sent. */
static long
send_n(int c, const char *buf, size_t max, long n)
{
	long	sent;
	ssize_t	r;

	for (sent = 0; sent < n; sent += r) {
		r = n - sent < (long)max ? n - sent : (long)max;
		if ((r = send(c, buf, (size_t)r, MSG_NOSIGNAL)) <= 0)
			break;
	}
	return (sent);
}

int
main(int argc, char *argv[])
{
	struct sockaddr_in	sin, peer;
	socklen_t		len;
	static char		buf[65536];
	struct pollfd		pfd;
	struct timeval		to = { 10, 0 };
	struct timespec		left;
	sigset_t		usr1;
	long			total, sent;
	time_t			end;
	int			s, c, one = 1, hold = 0;

	if (argc == 6 && strcmp(argv[5], "hold") == 0) {
		hold = 1;
		to.tv_sec = 60;
	} else if (argc != 5)
		errx(2, "usage: bulk_serve ADDR PORT BYTES SECONDS [hold]");
	/* Blocked before any connection, so no SIGUSR1 is lost. */
	(void)sigemptyset(&usr1);
	(void)sigaddset(&usr1, SIGUSR1);
	(void)sigprocmask(SIG_BLOCK, &usr1, NULL);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)atoi(argv[2]));
	if (inet_pton(AF_INET, argv[1], &sin.sin_addr) != 1)
		errx(2, "%s: not an address", argv[1]);
	total = atol(argv[3]);
	end = time(NULL) + atoi(argv[4]);
	memset(buf, 'z', sizeof(buf));
	if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1 ||
	    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(s, 4) != 0)
		err(1, "listen");
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("bulk_serve: up on %s:%s\n", argv[1], argv[2]);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (time(NULL) < end) {
		pfd.revents = 0;
		if (poll(&pfd, 1, 1000) <= 0)
			continue;
		len = sizeof(peer);
		if ((c = accept(s, (struct sockaddr *)&peer, &len)) == -1)
			continue;
		/* A client that stalls or resets is a short count, said. */
		(void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));
		if (!hold)
			sent = send_n(c, buf, sizeof(buf), total);
		else {
			printf("bulk_serve: accepted %lld\n", mono_ms());
			sent = send_n(c, buf, sizeof(buf), total / 2);
			printf("bulk_serve: half %lld\n", mono_ms());
			left.tv_sec = end - time(NULL);
			left.tv_nsec = 0;
			while (left.tv_sec > 0 &&
			    sigtimedwait(&usr1, NULL, &left) == -1 &&
			    errno == EINTR)
				;
			if (sent == total / 2)
				sent += send_n(c, buf, sizeof(buf),
				    total - total / 2);
		}
		printf("bulk_serve: %s sent %ld\n", inet_ntoa(peer.sin_addr),
		    sent);
		(void)close(c);
		if (hold)
			printf("bulk_serve: closed %lld\n", mono_ms());
	}
	return (0);
}
