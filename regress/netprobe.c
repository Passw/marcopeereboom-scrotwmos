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
 * netprobe — network truth probe, run INSIDE a session container.
 *
 * Static binary so it works on any distro root.  DNS is a raw UDP
 * query (dnstcp: TCP) against the first resolv.conf nameserver —
 * deliberately no getaddrinfo: static glibc NSS would dlopen the
 * rootfs's libnss and the probe would measure glibc compatibility, not
 * the network.
 *
 * Usage: netprobe <tag> dns <name> [port] | dnstcp <name>
 *        netprobe <tag> tcp <ipv4> <port>
 *        netprobe <tag> self
 *        netprobe <tag> mounts
 *        netprobe <tag> xt | xthi
 *        netprobe <tag> sock raw|packet|alg|vsock
 *        netprobe <tag> msend <group> <port>
 *        netprobe <tag> mrecv <group> <port> <ifaddr> <secs>
 *
 * Prints "NETPROBE <tag> <CHECK>-OK" or "...-FAIL" markers for the
 * e2e harness to grep out of the session log.  Always exits 0; the
 * marker is the verdict.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PROBE_TIMEOUT_MS	3000
#define DNS_PORT		53
#define DNS_QUERY_ID		0x5757

static const char	*tag;

static void
verdict(const char *check, int ok)
{
	printf("NETPROBE %s %s-%s\n", tag, check, ok ? "OK" : "FAIL");
	fflush(stdout);
}

/*
 * First IPv4 nameserver from /etc/resolv.conf, or -1.
 */
static int
resolv_nameserver(struct in_addr *out)
{
	FILE	*f;
	char	 line[256], addr[64];

	f = fopen("/etc/resolv.conf", "r");
	if (f == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "nameserver %63s", addr) != 1)
			continue;
		if (inet_pton(AF_INET, addr, out) == 1) {
			fclose(f);
			return (0);
		}
	}
	fclose(f);
	return (-1);
}

/*
 * Minimal DNS A query: header + QNAME + QTYPE/QCLASS, over UDP, or over
 * TCP (tcp: a 2-byte length before each message).  Success is a response
 * with our id, RCODE 0, and at least one answer.
 */
static int
probe_dns(const char *name, int tcp, int port)
{
	struct timeval		 tv = { PROBE_TIMEOUT_MS / 1000, 0 };
	struct sockaddr_in	 sin;
	struct pollfd		 pfd;
	struct in_addr		 ns;
	uint8_t			 pkt[512], resp[512];
	const char		*label, *dot;
	size_t			 off, len;
	uint8_t			 lp[2];
	ssize_t			 n;
	int			 fd, rcode, ancount;

	if (resolv_nameserver(&ns) != 0)
		return (0);

	memset(pkt, 0, sizeof(pkt));
	pkt[0] = DNS_QUERY_ID >> 8;
	pkt[1] = DNS_QUERY_ID & 0xff;
	pkt[2] = 0x01;			/* RD */
	pkt[5] = 0x01;			/* QDCOUNT = 1 */
	off = 12;

	label = name;
	while (*label != '\0') {
		dot = strchr(label, '.');
		len = (dot != NULL) ? (size_t)(dot - label) : strlen(label);
		if (len == 0 || len > 63 || off + len + 1 >= sizeof(pkt) - 5)
			return (0);
		pkt[off++] = (uint8_t)len;
		memcpy(pkt + off, label, len);
		off += len;
		label += len;
		if (*label == '.')
			label++;
	}
	pkt[off++] = 0;
	pkt[off++] = 0;
	pkt[off++] = 1;			/* QTYPE A */
	pkt[off++] = 0;
	pkt[off++] = 1;			/* QCLASS IN */

	fd = socket(AF_INET, tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
	if (fd == -1)
		return (0);
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)port);
	sin.sin_addr = ns;

	/*
	 * connect() the socket: the kernel then filters foreign
	 * sources and delivers ICMP port-unreachable as ECONNREFUSED
	 * instead of a silent 3s timeout.
	 */
	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == -1) {
		close(fd);
		return (0);
	}
	lp[0] = (uint8_t)(off >> 8);
	lp[1] = (uint8_t)(off & 0xff);
	if ((tcp && send(fd, lp, sizeof(lp), 0) != (ssize_t)sizeof(lp)) ||
	    send(fd, pkt, off, 0) == -1) {
		close(fd);
		return (0);
	}
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (tcp) {
		/* Its length, then that many bytes; SO_RCVTIMEO bounds each. */
		if (recv(fd, lp, sizeof(lp), MSG_WAITALL) !=
		    (ssize_t)sizeof(lp) ||
		    (size_t)(lp[0] << 8 | lp[1]) > sizeof(resp))
			n = -1;
		else
			n = recv(fd, resp, (size_t)(lp[0] << 8 | lp[1]),
			    MSG_WAITALL);
	} else if (poll(&pfd, 1, PROBE_TIMEOUT_MS) == 1)
		n = recv(fd, resp, sizeof(resp), 0);
	else
		n = -1;
	close(fd);
	if (n < 12)
		return (0);
	if (resp[0] != pkt[0] || resp[1] != pkt[1])
		return (0);
	if ((resp[2] & 0x80) == 0)	/* QR: must be a response */
		return (0);
	rcode = resp[3] & 0x0f;
	ancount = (resp[6] << 8) | resp[7];
	return (rcode == 0 && ancount > 0);
}

/*
 * Nonblocking connect with timeout.
 */
static int
probe_tcp(const char *ip, const char *port)
{
	struct sockaddr_in	 sin;
	struct pollfd		 pfd;
	socklen_t		 elen;
	unsigned long		 pnum;
	char			*end;
	int			 fd, err, rv;

	errno = 0;
	pnum = strtoul(port, &end, 10);
	if (errno != 0 || end == port || *end != '\0' ||
	    pnum < 1 || pnum > 65535)
		return (0);

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)pnum);
	if (inet_pton(AF_INET, ip, &sin.sin_addr) != 1)
		return (0);

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd == -1)
		return (0);

	rv = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
	if (rv == 0) {
		close(fd);
		return (1);
	}
	/*
	 * Only EINPROGRESS earns a poll.  A synchronous failure
	 * (ENETUNREACH in an empty netns) leaves the socket
	 * POLLOUT-writable with SO_ERROR already consumed — polling
	 * it would report a false success.
	 */
	if (errno != EINPROGRESS && errno != EINTR) {
		close(fd);
		return (0);
	}

	pfd.fd = fd;
	pfd.events = POLLOUT;
	pfd.revents = 0;
	if (poll(&pfd, 1, PROBE_TIMEOUT_MS) != 1) {
		close(fd);
		return (0);
	}
	err = 0;
	elen = sizeof(err);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0)
		err = 1;
	close(fd);
	return (err == 0);
}

/*
 * Loopback round trip: listen on 127.0.0.1, connect to self, accept.
 */
static int
probe_self(void)
{
	struct sockaddr_in	 sin;
	socklen_t		 slen;
	int			 lfd, cfd, afd;
	int			 ok = 0;

	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd == -1)
		return (0);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin.sin_port = 0;
	if (bind(lfd, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(lfd, 1) != 0) {
		close(lfd);
		return (0);
	}
	slen = sizeof(sin);
	if (getsockname(lfd, (struct sockaddr *)&sin, &slen) != 0) {
		close(lfd);
		return (0);
	}

	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd == -1) {
		close(lfd);
		return (0);
	}
	if (connect(cfd, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
		afd = accept(lfd, NULL, NULL);
		if (afd != -1) {
			ok = 1;
			close(afd);
		}
	}
	close(cfd);
	close(lfd);
	return (ok);
}

static void
probe_mounts(void)
{
	FILE	*f;
	char	 line[1024];

	f = fopen("/proc/mounts", "r");
	if (f == NULL) {
		verdict("MOUNTS", 0);
		return;
	}
	while (fgets(line, sizeof(line), f) != NULL)
		printf("NETPROBE %s MOUNT: %s", tag, line);
	fclose(f);
	fflush(stdout);
	verdict("MOUNTS", 1);
}

static void
usage(void)
{
	fprintf(stderr, "usage: netprobe <tag> dns <name> [port] | "
	    "dnstcp <name> | "
	    "tcp <ipv4> <port> | self | mounts | xt | xthi | "
	    "sock raw|packet|alg|vsock | "
	    "msend <group> <port> | mrecv <group> <port> <ifaddr> <secs>\n");
	exit(1);
}

/*
 * A socket of kind refused with the errno a container's should get: raw
 * (an ICMP raw socket) and packet EPERM, no CAP_NET_RAW; alg and vsock
 * EAFNOSUPPORT, its filter's.  1 when refused so.
 */
static int
probe_sock(const char *kind)
{
	int	fd, want;

	if (strcmp(kind, "raw") == 0) {
		fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
		want = EPERM;
	} else if (strcmp(kind, "packet") == 0) {
		fd = socket(AF_PACKET, SOCK_RAW, 0);
		want = EPERM;
	} else if (strcmp(kind, "alg") == 0) {
		fd = socket(AF_ALG, SOCK_SEQPACKET, 0);
		want = EAFNOSUPPORT;
	} else if (strcmp(kind, "vsock") == 0) {
		fd = socket(AF_VSOCK, SOCK_STREAM, 0);
		want = EAFNOSUPPORT;
	} else
		return (0);
	if (fd >= 0) {
		close(fd);
		return (0);
	}
	return (errno == want);
}

/* One UDP datagram to the multicast group:port, TTL 1, as mDNS's. */
static int
probe_msend(const char *group, const char *port)
{
	struct sockaddr_in	sin;
	unsigned char		ttl = 1;
	int			fd, ok;

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)atoi(port));
	if (inet_pton(AF_INET, group, &sin.sin_addr) != 1 ||
	    (fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		return (0);
	ok = setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl,
	    sizeof(ttl)) == 0 && sendto(fd, "netprobe", 8, 0,
	    (struct sockaddr *)&sin, sizeof(sin)) == 8;
	close(fd);
	return (ok);
}

/*
 * The group joined on the link of ifaddr, port bound, secs at most for
 * one datagram: 1 when one came.
 */
static int
probe_mrecv(const char *group, const char *port, const char *ifaddr,
    const char *secs)
{
	struct sockaddr_in	sin;
	struct ip_mreq		mr;
	struct pollfd		pfd;
	char			b[64];
	int			fd, on = 1, ok = 0;

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)atoi(port));
	if (inet_pton(AF_INET, group, &mr.imr_multiaddr) != 1 ||
	    inet_pton(AF_INET, ifaddr, &mr.imr_interface) != 1 ||
	    (fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		return (0);
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 &&
	    bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 &&
	    setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr,
	    sizeof(mr)) == 0) {
		printf("NETPROBE %s MRECV: joined\n", tag);
		fflush(stdout);
		pfd.fd = fd;
		pfd.events = POLLIN;
		ok = poll(&pfd, 1, atoi(secs) * 1000) == 1 &&
		    recv(fd, b, sizeof(b), 0) > 0;
	}
	close(fd);
	return (ok);
}

/*
 * The old tables' write, iptables' replace (IPT_SO_SET_REPLACE, 64) at
 * IPPROTO_IP, on a UDP socket, no table given, as a raw syscall, its
 * level and name each with a high word of ones too (hi): the kernel
 * reads ints.  OK when a filter refuses it (EPERM); with the
 * capability and no filter the kernel's own refusal is another errno.
 */
static int
probe_xt(int hi)
{
	unsigned long	level = IPPROTO_IP, name = 64;
	int		fd;
	long		r;

	if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		return (0);
	if (hi) {
		level |= 0xFFFFFFFF00000000UL;
		name |= 0xFFFFFFFF00000000UL;
	}
	r = syscall(SYS_setsockopt, fd, level, name, NULL, 0UL);
	(void)close(fd);
	return (r == -1 && errno == EPERM);
}

int
main(int argc, char **argv)
{
	if (argc < 3)
		usage();
	tag = argv[1];

	if (strcmp(argv[2], "dns") == 0 && (argc == 4 || argc == 5))
		verdict("DNS", probe_dns(argv[3], 0, argc == 5 ?
		    atoi(argv[4]) : DNS_PORT));
	else if (strcmp(argv[2], "dnstcp") == 0 && argc == 4)
		verdict("DNSTCP", probe_dns(argv[3], 1, DNS_PORT));
	else if (strcmp(argv[2], "tcp") == 0 && argc == 5)
		verdict("TCP", probe_tcp(argv[3], argv[4]));
	else if (strcmp(argv[2], "self") == 0 && argc == 3)
		verdict("SELF", probe_self());
	else if (strcmp(argv[2], "mounts") == 0 && argc == 3)
		probe_mounts();
	else if (strcmp(argv[2], "xt") == 0 && argc == 3)
		verdict("XT", probe_xt(0));
	else if (strcmp(argv[2], "xthi") == 0 && argc == 3)
		verdict("XTHI", probe_xt(1));
	else if (strcmp(argv[2], "sock") == 0 && argc == 4)
		verdict("SOCK", probe_sock(argv[3]));
	else if (strcmp(argv[2], "msend") == 0 && argc == 5)
		verdict("MSEND", probe_msend(argv[3], argv[4]));
	else if (strcmp(argv[2], "mrecv") == 0 && argc == 7)
		verdict("MRECV", probe_mrecv(argv[3], argv[4], argv[5],
		    argv[6]));
	else
		usage();

	return (0);
}
