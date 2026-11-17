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
 * frame_send -- an Ethernet frame on a link, as raw as a guest may send
 * one, for test_byol_vmnat's pins.
 *
 *   frame_send IFACE HEX	the frame HEX (its bytes, two hex digits
 *				each, blanks skipped) sent once on IFACE
 *   frame_send -r IFACE MARK SECS
 *				the frames IFACE takes in SECS seconds
 *				holding the bytes MARK counted, printed
 *
 * Exit 0, or 1 said.
 */

#include <sys/socket.h>

#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>

#include <err.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAME_MAX	1514

/* IFACE's packet socket, bound, all types.  fd, or exits. */
static int
link_open(const char *ifname, struct sockaddr_ll *sll)
{
	int	fd;

	memset(sll, 0, sizeof(*sll));
	sll->sll_family = AF_PACKET;
	sll->sll_protocol = htons(ETH_P_ALL);
	if ((sll->sll_ifindex = (int)if_nametoindex(ifname)) == 0)
		err(1, "%s", ifname);
	if ((fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC,
	    htons(ETH_P_ALL))) == -1)
		err(1, "packet socket");
	if (bind(fd, (struct sockaddr *)sll, sizeof(*sll)) != 0)
		err(1, "%s", ifname);
	return (fd);
}

/* HEX's bytes into f: their count, or exits. */
static size_t
hex_bytes(const char *hex, unsigned char *f)
{
	size_t	n = 0;
	int	hi = -1, v;

	for (; *hex != '\0'; hex++) {
		if (*hex == ' ' || *hex == ':' || *hex == '\n')
			continue;
		if (*hex >= '0' && *hex <= '9')
			v = *hex - '0';
		else if (*hex >= 'a' && *hex <= 'f')
			v = *hex - 'a' + 10;
		else if (*hex >= 'A' && *hex <= 'F')
			v = *hex - 'A' + 10;
		else
			errx(1, "not hex: %c", *hex);
		if (hi < 0)
			hi = v;
		else {
			if (n == FRAME_MAX)
				errx(1, "over %d bytes", FRAME_MAX);
			f[n++] = (unsigned char)(hi << 4 | v);
			hi = -1;
		}
	}
	if (hi >= 0 || n < ETH_HLEN)
		errx(1, "not a frame");
	return (n);
}

/* Does f (n bytes) hold mark (m bytes)?  1 or 0. */
static int
holds(const unsigned char *f, size_t n, const char *mark, size_t m)
{
	size_t	i;

	for (i = 0; i + m <= n; i++)
		if (memcmp(f + i, mark, m) == 0)
			return (1);
	return (0);
}

int
main(int argc, char **argv)
{
	struct sockaddr_ll	sll;
	struct pollfd		pfd;
	struct timespec		t0, t;
	unsigned char		f[FRAME_MAX + 64];
	size_t			n;
	ssize_t			r;
	long			secs, ms;
	int			fd, count = 0;

	if (argc == 3) {
		fd = link_open(argv[1], &sll);
		n = hex_bytes(argv[2], f);
		if (sendto(fd, f, n, 0, (struct sockaddr *)&sll,
		    sizeof(sll)) != (ssize_t)n)
			err(1, "send");
		return (0);
	}
	if (argc != 5 || strcmp(argv[1], "-r") != 0 ||
	    (secs = strtol(argv[4], NULL, 10)) <= 0 || secs > 60) {
		fprintf(stderr, "usage: frame_send IFACE HEX | "
		    "-r IFACE MARK SECS\n");
		return (1);
	}
	fd = link_open(argv[2], &sll);
	pfd.fd = fd;
	pfd.events = POLLIN;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		(void)clock_gettime(CLOCK_MONOTONIC, &t);
		ms = secs * 1000 - ((t.tv_sec - t0.tv_sec) * 1000 +
		    (t.tv_nsec - t0.tv_nsec) / 1000000);
		if (ms <= 0)
			break;
		if (poll(&pfd, 1, (int)ms) <= 0)
			continue;
		if ((r = recv(fd, f, sizeof(f), 0)) > 0 &&
		    holds(f, (size_t)r, argv[3], strlen(argv[3])))
			count++;
	}
	printf("%d\n", count);
	return (0);
}
