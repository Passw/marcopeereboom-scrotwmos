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
 * uplink_bench -- a USB network adapter as the uplink, against the same
 * adapter direct.  Static, IPv4, on metal:
 *
 *	uplink_bench serve [-p port]
 *	uplink_bench run [-p port] [-t secs] addr
 *	uplink_bench judge base via
 *
 * serve, on a host on the adapter's LAN, answers on TCP and UDP port
 * (UPLINK_PORT), and says "uplink_bench: serving" once both are bound.
 * A TCP stream's first byte names its work: 'U' the client sends till it
 * shuts its side, the bytes taken then said (8 bytes, big end); 'D' and
 * 4 bytes of seconds (big end) the server sends that long; 'C' the
 * 64-byte UDP frames counted since the last 'C' (8 bytes).  A stream
 * silent past UPLINK_WAIT is closed.  A UDP frame's first byte: 'P' sent
 * back whole, 'F' counted.
 *
 * run, against serve's addr, says a line a leg: the round trip of a UDP
 * frame, idle and under four streams up (p50, p99, lost); one and four
 * TCP streams up and down (Mb/s, the bytes the far end took); 64-byte
 * UDP frames a second, taken and sent.  Each leg secs long.  Run it once
 * on a byol box with the adapter (the base), once in a session VM on a
 * dom0 whose uplink is the adapter in dev.vm (via), each output kept.
 *
 * judge holds via to these bars, each line PASS or FAIL, the exit 0
 * when every one passed: each stream leg at least UPLINK_MBPS_MIN; the
 * idle round trip's p99 at most UPLINK_ADD_US over base's.  The frames
 * a second and the loaded round trip said beside base's, no bar.
 *
 * XXX the vCPUs' and VMM threads' CPU, exits a second, the switch's
 * waits and drops, and another session's round trip while the uplink is
 * full: the dom0's to read, not this tool's.
 */

#include "lib/libcompat/rw.h"

#include <sys/socket.h>
#include <sys/time.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include <endian.h>
#include <err.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define UPLINK_PORT	47100
#define UPLINK_SECS	10
#define UPLINK_PINGS	2000
#define UPLINK_FRAME	64
#define UPLINK_BUF	(128 * 1024)
#define UPLINK_STREAMS	4
#define UPLINK_WAIT	5	/* seconds a stream may be silent */
#define UPLINK_MBPS_MIN	900.0	/* at 1500 MTU */
#define UPLINK_ADD_US	100.0	/* the round trip's p99 added */

static struct sockaddr_in	far;
static unsigned			secs = UPLINK_SECS;
/* What a stream sends, and what a down stream's reads land in. */
static char			sendbuf[UPLINK_BUF], sinkbuf[UPLINK_BUF];

static __attribute__((noreturn)) void
usage(void)
{
	fprintf(stderr, "usage: uplink_bench serve [-p port]\n"
	    "       uplink_bench run [-p port] [-t secs] addr\n"
	    "       uplink_bench judge base via\n");
	exit(2);
}

static double
now(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((double)ts.tv_sec + (double)ts.tv_nsec / 1e9);
}

/* s, a decimal from 1 to max, or the exit naming what. */
static unsigned
num_arg(const char *s, unsigned long max, const char *what)
{
	char		*end;
	unsigned long	 v;

	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno != 0 || *end != '\0' || v == 0 || v > max)
		errx(2, "bad %s: %s", what, s);
	return ((unsigned)v);
}

static int
u64_send(int fd, uint64_t v)
{
	v = htobe64(v);
	return (write_exact(fd, &v, sizeof(v), NULL));
}

/* ---- serve ------------------------------------------------------ */

/* A stream's work, in a child: 'U' taken and counted, 'D' sent. */
static void
serve_stream(int fd, char op)
{
	uint64_t	n = 0;
	uint32_t	s;
	ssize_t		r;
	double		end;

	if (op == 'U') {
		while ((r = read(fd, sinkbuf, sizeof(sinkbuf))) != 0) {
			if (r < 0 && errno == EINTR)
				continue;
			if (r < 0)
				_exit(1);
			n += (uint64_t)r;
		}
		_exit(u64_send(fd, n) != 0);
	}
	if (read_exact(fd, &s, sizeof(s), NULL) != 0)
		_exit(1);
	end = now() + be32toh(s);
	while (now() < end)
		if (write_exact(fd, sendbuf, sizeof(sendbuf), NULL) != 0)
			_exit(1);
	_exit(0);
}

static int
serve(unsigned port)
{
	struct sockaddr_in	sin;
	struct sockaddr_storage	from;
	struct pollfd		pfd[2];
	struct timeval		tv = { UPLINK_WAIT, 0 };
	socklen_t		flen;
	unsigned char		frame[UPLINK_FRAME];
	uint64_t		frames = 0;
	ssize_t			r;
	char			op;
	int			l, u, c, one = 1;

	if (signal(SIGCHLD, SIG_IGN) == SIG_ERR)
		err(1, "signal");
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)port);
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	if ((l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    bind(l, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(l, 16) != 0)
		err(1, "tcp port %u", port);
	if ((u = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(u, (struct sockaddr *)&sin, sizeof(sin)) != 0)
		err(1, "udp port %u", port);
	printf("uplink_bench: serving on port %u\n", port);
	(void)fflush(stdout);
	pfd[0].fd = l;
	pfd[1].fd = u;
	pfd[0].events = pfd[1].events = POLLIN;
	for (;;) {
		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		while (pfd[1].revents & POLLIN) {
			flen = sizeof(from);
			r = recvfrom(u, frame, sizeof(frame), MSG_DONTWAIT,
			    (struct sockaddr *)&from, &flen);
			if (r <= 0)
				break;
			if (frame[0] == 'F')
				frames++;
			else if (frame[0] == 'P')
				(void)sendto(u, frame, (size_t)r, 0,
				    (struct sockaddr *)&from, flen);
		}
		if (!(pfd[0].revents & POLLIN) ||
		    (c = accept(l, NULL, NULL)) < 0)
			continue;
		if (setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv,
		    sizeof(tv)) != 0 || read_exact(c, &op, 1, NULL) != 0)
			op = 0;
		if (op == 'C') {
			(void)u64_send(c, frames);
			frames = 0;
		} else if (op == 'U' || op == 'D') {
			switch (fork()) {
			case -1:
				warn("fork");
				break;
			case 0:
				(void)close(l);
				(void)close(u);
				serve_stream(c, op);
				/* NOTREACHED */
			default:
				break;
			}
		}
		(void)close(c);
	}
}

/* ---- run -------------------------------------------------------- */

static int
connect_far(char op)
{
	int	fd, one = 1;

	if ((fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		err(1, "socket");
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	if (connect(fd, (struct sockaddr *)&far, sizeof(far)) != 0)
		err(1, "connect %s", inet_ntoa(far.sin_addr));
	if (write_exact(fd, &op, 1, NULL) != 0)
		err(1, "write");
	return (fd);
}

/* 'C': the far end's frames counted since the last. */
static uint64_t
frames_taken(void)
{
	uint64_t	v;
	int		c;

	c = connect_far('C');
	if (read_exact(c, &v, sizeof(v), NULL) != 0)
		errx(1, "the frames' count");
	(void)close(c);
	return (be64toh(v));
}

struct stream {
	pthread_t	t;
	int		up;
	double		end;
	uint64_t	bytes;
	int		failed;
};

/* One stream: up, sent till end, then the far end's count; down, read. */
static void *
stream_run(void *arg)
{
	struct stream	*s = arg;
	uint64_t	 v;
	uint32_t	 t = htobe32(secs);
	ssize_t		 r;
	int		 fd;

	fd = connect_far(s->up ? 'U' : 'D');
	if (s->up) {
		while (now() < s->end)
			if (write_exact(fd, sendbuf, sizeof(sendbuf),
			    NULL) != 0) {
				s->failed = 1;
				break;
			}
		(void)shutdown(fd, SHUT_WR);
		if (read_exact(fd, &v, sizeof(v), NULL) != 0)
			s->failed = 1;
		else
			s->bytes = be64toh(v);
	} else {
		if (write_exact(fd, &t, sizeof(t), NULL) != 0)
			s->failed = 1;
		while (!s->failed &&
		    (r = read(fd, sinkbuf, sizeof(sinkbuf))) != 0) {
			if (r < 0 && errno == EINTR)
				continue;
			if (r < 0)
				s->failed = 1;
			else
				s->bytes += (uint64_t)r;
		}
	}
	(void)close(fd);
	return (NULL);
}

/* n streams, each secs long from now: the time they end. */
static double
streams_start(struct stream *s, int n, int up)
{
	double	end = now() + secs;
	int	i;

	for (i = 0; i < n; i++) {
		memset(&s[i], 0, sizeof(s[i]));
		s[i].up = up;
		s[i].end = end;
		if (pthread_create(&s[i].t, NULL, stream_run, &s[i]) != 0)
			errx(1, "pthread_create");
	}
	return (end);
}

/* The streams joined: their Mb/s over secs, -1 when one failed. */
static double
streams_join(struct stream *s, int n)
{
	uint64_t	bytes = 0;
	int		i, failed = 0;

	for (i = 0; i < n; i++) {
		(void)pthread_join(s[i].t, NULL);
		bytes += s[i].bytes;
		failed |= s[i].failed;
	}
	return (failed ? -1 : (double)bytes * 8 / secs / 1e6);
}

static int
dbl_cmp(const void *a, const void *b)
{
	double	x = *(const double *)a, y = *(const double *)b;

	return ((x > y) - (x < y));
}

/*
 * Round trips of a 64-byte 'P' frame, UPLINK_PINGS of them or as many
 * as end (0: no end) leaves time for: p50, p99, lost.
 */
static void
rtt(const char *what, double end)
{
	static double	us[UPLINK_PINGS];
	struct pollfd	pfd;
	unsigned char	f[UPLINK_FRAME], g[UPLINK_FRAME];
	double		t0;
	int		u, n = 0, lost = 0;
	uint32_t	seq;

	if ((u = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(u, (struct sockaddr *)&far, sizeof(far)) != 0)
		err(1, "udp");
	memset(f, 0, sizeof(f));
	f[0] = 'P';
	pfd.fd = u;
	pfd.events = POLLIN;
	for (seq = 0; seq < UPLINK_PINGS && (end == 0 || now() < end); seq++) {
		memcpy(f + 4, &seq, sizeof(seq));
		t0 = now();
		if (send(u, f, sizeof(f), 0) != (ssize_t)sizeof(f))
			err(1, "send");
		for (;;) {
			if (poll(&pfd, 1, 1000) <= 0) {
				lost++;
				break;
			}
			if (recv(u, g, sizeof(g), 0) == (ssize_t)sizeof(g) &&
			    memcmp(f, g, sizeof(f)) == 0) {
				us[n++] = (now() - t0) * 1e6;
				break;
			}
		}
	}
	(void)close(u);
	if (n == 0) {
		printf("uplink_bench: rtt %s none lost %d\n", what, lost);
		return;
	}
	qsort(us, (size_t)n, sizeof(us[0]), dbl_cmp);
	printf("uplink_bench: rtt %s p50 %.1f us p99 %.1f us lost %d\n", what,
	    us[n / 2], us[(n * 99) / 100], lost);
}

/* 64-byte 'F' frames for secs: taken (the far end's 'C') and sent. */
static void
flood(void)
{
	unsigned char	f[UPLINK_FRAME];
	uint64_t	sent = 0;
	double		end;
	int		u;

	(void)frames_taken();	/* the count from before, dropped */
	if ((u = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(u, (struct sockaddr *)&far, sizeof(far)) != 0)
		err(1, "udp");
	memset(f, 0, sizeof(f));
	f[0] = 'F';
	end = now() + secs;
	while (now() < end)
		if (send(u, f, sizeof(f), 0) == (ssize_t)sizeof(f))
			sent++;
	(void)close(u);
	(void)sleep(1);		/* the last frames in */
	printf("uplink_bench: udp64 %.0f frames/s sent %.0f\n",
	    (double)frames_taken() / secs, (double)sent / secs);
}

static void
leg(const char *name, int n, int up)
{
	struct stream	s[UPLINK_STREAMS];
	double		mbps;

	(void)streams_start(s, n, up);
	mbps = streams_join(s, n);
	if (mbps < 0)
		printf("uplink_bench: %s failed\n", name);
	else
		printf("uplink_bench: %s %.1f Mb/s\n", name, mbps);
	(void)fflush(stdout);
}

static int
run(unsigned port, const char *addr)
{
	struct stream	s[UPLINK_STREAMS];
	double		end;

	memset(&far, 0, sizeof(far));
	far.sin_family = AF_INET;
	far.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, addr, &far.sin_addr) != 1)
		errx(2, "not an IPv4 address: %s", addr);
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "signal");
	memset(sendbuf, 'u', sizeof(sendbuf));
	rtt("idle", 0);
	leg("up1", 1, 1);
	leg("up4", UPLINK_STREAMS, 1);
	leg("down1", 1, 0);
	leg("down4", UPLINK_STREAMS, 0);
	/* Inside the streams' window, past their first second's ramp. */
	end = streams_start(s, UPLINK_STREAMS, 1);
	if (secs > 2)
		(void)sleep(1);
	rtt("load", end);
	(void)streams_join(s, UPLINK_STREAMS);
	flood();
	return (0);
}

/* ---- judge ------------------------------------------------------ */

/*
 * In file f, the line "uplink_bench: <key> " and its number after the
 * word after (after NULL: the first): *v.  0, or -1 when none.
 */
static int
value(const char *f, const char *key, const char *after, double *v)
{
	FILE	*fp;
	char	 line[256], *p;
	size_t	 kl = strlen(key);
	int	 rc = -1;

	if ((fp = fopen(f, "r")) == NULL)
		err(1, "%s", f);
	while (rc != 0 && fgets(line, sizeof(line), fp) != NULL) {
		if (strncmp(line, "uplink_bench: ", 14) != 0 ||
		    strncmp(line + 14, key, kl) != 0 || line[14 + kl] != ' ')
			continue;
		p = line + 14 + kl + 1;
		if (after != NULL) {
			if ((p = strstr(p, after)) == NULL)
				continue;
			p += strlen(after);
		}
		if (sscanf(p, "%lf", v) == 1)
			rc = 0;
	}
	(void)fclose(fp);
	return (rc);
}

static int
judge(const char *base, const char *via)
{
	static const char	*legs[] = { "up1", "up4", "down1", "down4" };
	double			 b, v, b99, v99;
	size_t			 i;
	int			 ok, all = 1;

	for (i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) {
		if (value(via, legs[i], NULL, &v) != 0)
			v = 0;
		if (value(base, legs[i], NULL, &b) != 0)
			b = 0;
		ok = v >= UPLINK_MBPS_MIN;
		printf("uplink_bench: %s %.1f Mb/s, base %.1f, at least %.0f: "
		    "%s\n", legs[i], v, b, UPLINK_MBPS_MIN,
		    ok ? "PASS" : "FAIL");
		all &= ok;
	}
	if (value(base, "rtt idle", "p99 ", &b99) == 0 &&
	    value(via, "rtt idle", "p99 ", &v99) == 0) {
		ok = v99 - b99 <= UPLINK_ADD_US;
		printf("uplink_bench: rtt idle p99 added %.1f us, at most "
		    "%.0f: %s\n", v99 - b99, UPLINK_ADD_US,
		    ok ? "PASS" : "FAIL");
	} else {
		ok = 0;
		printf("uplink_bench: rtt idle p99: none: FAIL\n");
	}
	all &= ok;
	if (value(base, "rtt load", "p99 ", &b) == 0 &&
	    value(via, "rtt load", "p99 ", &v) == 0)
		printf("uplink_bench: rtt load p99 %.1f us, base %.1f\n", v, b);
	if (value(base, "udp64", NULL, &b) == 0 &&
	    value(via, "udp64", NULL, &v) == 0)
		printf("uplink_bench: udp64 %.0f frames/s, base %.0f\n", v, b);
	return (all ? 0 : 1);
}

int
main(int argc, char *argv[])
{
	unsigned	port = UPLINK_PORT;
	const char	*mode;
	int		ch;

	if (argc < 2)
		usage();
	mode = argv[1];
	argc--;
	argv++;
	while ((ch = getopt(argc, argv, "p:t:")) != -1) {
		switch (ch) {
		case 'p':
			port = num_arg(optarg, 65535, "port");
			break;
		case 't':
			secs = num_arg(optarg, 3600, "secs");
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (strcmp(mode, "serve") == 0 && argc == 0)
		return (serve(port));
	if (strcmp(mode, "run") == 0 && argc == 1)
		return (run(port, argv[0]));
	if (strcmp(mode, "judge") == 0 && argc == 2)
		return (judge(argv[0], argv[1]));
	usage();
}
