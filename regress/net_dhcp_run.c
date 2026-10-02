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
 * net_dhcp_run -- the monitor's side of the dom0 DHCP client, run the way
 * privsep.c runs it, on a named interface, for test_net_dhcp_wire.c.
 * Root, in a throwaway network namespace.  It prints the engine's sandbox a second
 * in, then one line per change of lease, and stops the engine at the end;
 * net_dhcp itself logs how the engine ended.  The engine is this binary
 * exec'd again (net_dhcp_engine_main), as it is swm-wl in the dom0.
 *
 * usage: net_dhcp_run IFNAME|- RESOLV SECONDS
 *   IFNAME "-": pick the NIC the way the monitor does.
 */

#define _GNU_SOURCE

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"

#include <arpa/inet.h>

#include <err.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* One field of /proc/<pid>/status, as text; "?" when absent. */
static void
status_field(pid_t pid, const char *key, char *out, size_t len)
{
	char	path[64], line[256];
	size_t	klen = strlen(key);
	FILE	*fp;

	(void)snprintf(out, len, "?");
	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((fp = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (strncmp(line, key, klen) == 0 && line[klen] == ':') {
			(void)snprintf(out, len, "%s", line + klen + 1 +
			    strspn(line + klen + 1, " \t"));
			out[strcspn(out, " \t\n")] = '\0';
			break;
		}
	}
	(void)fclose(fp);
}

static void
sandbox(pid_t pid)
{
	char	uid[32], sc[32], nnp[32], path[64], a[64], b[64];
	ssize_t	na, nb;

	status_field(pid, "Uid", uid, sizeof(uid));
	status_field(pid, "Seccomp", sc, sizeof(sc));
	status_field(pid, "NoNewPrivs", nnp, sizeof(nnp));
	(void)snprintf(path, sizeof(path), "/proc/%d/ns/net", (int)pid);
	na = readlink(path, a, sizeof(a) - 1);
	nb = readlink("/proc/self/ns/net", b, sizeof(b) - 1);
	if (na > 0)
		a[na] = '\0';
	if (nb > 0)
		b[nb] = '\0';
	printf("run: engine uid %s seccomp %s nonewprivs %s netns %s\n",
	    uid, sc, nnp, na > 0 && nb > 0 && strcmp(a, b) != 0 ? "own" :
	    "shared");
}

/*
 * The resolver the net VM's PID 1 would send its clients to, from this
 * lease alone (net_dns_want, no net_dns): its address, or none, and the
 * address it refused on the way.
 */
static void
say_dns(const struct net_dhcp *nd)
{
	struct in_addr	in;
	uint32_t	want, refused;
	char		a[INET_ADDRSTRLEN], r[INET_ADDRSTRLEN];

	want = net_dns_want(0, nd, &refused);
	in.s_addr = htonl(refused);
	(void)inet_ntop(AF_INET, &in, r, sizeof(r));
	in.s_addr = htonl(want);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	printf("run: dns %s refused %s\n", want != 0 ? a : "none",
	    refused != 0 ? r : "none");
}

static long long
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int
main(int argc, char *argv[])
{
	struct net_dhcp		nd;
	struct net_dhcp_lease	last;
	struct pollfd		pfd;
	char			a[INET_ADDRSTRLEN], r[INET_ADDRSTRLEN];
	long long		start, end;
	int			checked = 0, was = 0;

	net_dhcp_engine_main(argc, argv);
	if (argc != 4)
		errx(2, "usage: net_dhcp_run IFNAME|- RESOLV SECONDS");
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (net_dhcp_init(&nd, argv[2], "monitor") != 0)
		errx(1, "init");
	if (net_dhcp_start(&nd, strcmp(argv[1], "-") == 0 ? NULL : argv[1],
	    0) != 0) {
		printf("run: start failed\n");
		return (1);
	}
	printf("run: engine on %s\n", nd.ifname);
	memset(&last, 0, sizeof(last));
	start = now_ms();
	end = start + atoi(argv[3]) * 1000LL;

	while (now_ms() < end) {
		if (!checked && now_ms() >= start + 1000 && nd.pid > 0) {
			sandbox(nd.pid);
			checked = 1;
		}
		pfd.fd = nd.fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 100) <= 0 || nd.fd < 0)
			continue;
		if (net_dhcp_dispatch(&nd) != 0) {
			net_dhcp_stop(&nd);
			printf("run: engine ended\n");
			continue;
		}
		if (nd.bound && (!was || memcmp(&last, &nd.lease,
		    sizeof(last)) != 0)) {
			(void)inet_ntop(AF_INET, &nd.lease.addr, a, sizeof(a));
			(void)inet_ntop(AF_INET, &nd.lease.router, r,
			    sizeof(r));
			printf("run: bound %s/%d router %s dns %u ntp %u\n",
			    a, __builtin_popcount(ntohl(nd.lease.mask)), r,
			    (unsigned)nd.lease.ndns, (unsigned)nd.lease.nntp);
			last = nd.lease;
			say_dns(&nd);
		} else if (!nd.bound && was) {
			printf("run: lost\n");
			say_dns(&nd);
		}
		was = nd.bound;
	}
	if (nd.fd >= 0)
		net_dhcp_stop(&nd);
	printf("run: done\n");
	return (0);
}
