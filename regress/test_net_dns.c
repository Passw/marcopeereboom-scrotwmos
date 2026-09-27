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
 * test_net_dns -- the switch's clients' resolver, no root, no VM:
 * which address may be one (net_dns_ok); which is wanted, the operator's
 * net_dns or the lease's (net_dns_want), through a lease's life as the
 * net VM's PID 1 sees it -- bound, renewed, changed, lost, stopped --
 * with the rules written only on a change (net_dns_serve, a counting
 * stub for net_nat_dns); and a client's ip= with its dns0, the gateway
 * (net_ip_format).
 */

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/session.h"

#include <sys/stat.h>

#include <arpa/inet.h>

#include <stdio.h>
#include <string.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

#define A(a, b, c, d)	((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

/* A bound lease: 10.9.0.50/24, its servers as given (host order). */
static void
lease(struct net_dhcp *nd, uint32_t n, uint32_t d0, uint32_t d1)
{
	memset(nd, 0, sizeof(*nd));
	nd->fd = -1;
	nd->pid = -1;
	nd->bound = 1;
	nd->lease.addr = htonl(A(10, 9, 0, 50));
	nd->lease.mask = htonl(A(255, 255, 255, 0));
	nd->lease.router = htonl(A(10, 9, 0, 1));
	nd->lease.ndns = n;
	nd->lease.dns[0] = htonl(d0);
	nd->lease.dns[1] = htonl(d1);
}

static void
test_ok(void)
{
	struct net_dhcp	nd;

	lease(&nd, 0, 0, 0);
	CHECK(net_dns_ok(A(9, 9, 9, 9), NULL) &&
	    net_dns_ok(A(10, 9, 0, 1), &nd.lease) &&
	    net_dns_ok(A(192, 168, 1, 1), NULL) &&
	    net_dns_ok(A(100, 63, 255, 255), NULL) &&
	    net_dns_ok(A(100, 128, 0, 1), NULL),
	    "ok: a public one, the LAN's router, a private one, beside the "
	    "block");
	CHECK(!net_dns_ok(0, NULL) && !net_dns_ok(A(0, 1, 2, 3), NULL) &&
	    !net_dns_ok(A(127, 0, 0, 53), NULL) &&
	    !net_dns_ok(A(224, 0, 0, 1), NULL) &&
	    !net_dns_ok(A(255, 255, 255, 255), NULL) &&
	    !net_dns_ok(A(169, 254, 169, 253), NULL) &&
	    !net_dns_ok(A(100, 64, 0, 1), NULL) &&
	    !net_dns_ok(A(100, 127, 255, 254), NULL),
	    "refused: 0/8, 127/8, 224/4 and up, 169.254/16, the client block");
	CHECK(!net_dns_ok(A(10, 9, 0, 50), &nd.lease) &&
	    !net_dns_ok(A(10, 9, 0, 0), &nd.lease) &&
	    !net_dns_ok(A(10, 9, 0, 255), &nd.lease) &&
	    net_dns_ok(A(10, 9, 0, 50), NULL),
	    "refused with a lease: its own, its network, its broadcast");
	CHECK(net_dns_ok(A(223, 255, 255, 255), NULL) &&
	    !net_dns_ok(A(224, 0, 0, 0), NULL) &&
	    net_dns_ok(A(126, 255, 255, 255), NULL) &&
	    net_dns_ok(A(128, 0, 0, 1), NULL) &&
	    net_dns_ok(A(1, 0, 0, 0), NULL) &&
	    net_dns_ok(A(169, 253, 255, 255), NULL) &&
	    net_dns_ok(A(169, 255, 0, 1), NULL),
	    "the edges: 223.255.255.255, 126/8, 128/8, 1/8, 169.253 and 169.255 "
	    "pass; 224.0.0.0 does not");
}

/*
 * net_dns as the monitor takes it (net_dns_conf), a row a case: absent,
 * one address, no net_uplink beside it, a bad, zero, refused or
 * too-long one, and one from another file than net_uplink's.
 */
static void
test_conf(void)
{
	static const struct {
		int		 found, uplink, same;
		const char	*v;
		int		 want;
		uint32_t	 a;
	} t[] = {
		{ 0, 1, 1, "", 0, 0 },
		{ 1, 1, 1, "9.9.9.9", 1, A(9, 9, 9, 9) },
		{ 1, 1, 1, "10.9.0.53", 1, A(10, 9, 0, 53) },
		{ 1, 0, 1, "9.9.9.9", 0, 0 },
		{ -1, 0, 1, "", 0, 0 },
		{ -1, 1, 1, "", -1, 0 },
		{ 1, 1, 1, "9.9.9", -1, 0 },
		{ 1, 1, 1, "0.0.0.0", -1, 0 },
		{ 1, 1, 1, "127.0.0.1", -1, 0 },
		{ 1, 1, 1, "100.64.0.1", -1, 0 },
		{ 1, 1, 1, "169.254.169.253", -1, 0 },
		{ 1, 1, 0, "9.9.9.9", -1, 0 },
	};
	struct stat	st, up;
	uint32_t	a;
	size_t		i;
	int		r;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(&st, 0, sizeof(st));
		memset(&up, 0, sizeof(up));
		st.st_dev = up.st_dev = 7;
		st.st_ino = up.st_ino = 42;
		if (!t[i].same)
			st.st_ino = 43;
		a = 0;
		r = net_dns_conf(t[i].found, t[i].v, &st, t[i].uplink, &up, &a);
		if (r != t[i].want || (r == 1 && a != t[i].a)) {
			fprintf(stderr, "FAIL: conf row %zu (%d, \"%s\", "
			    "uplink %d, same %d): got %d, want %d\n", i,
			    t[i].found, t[i].v, t[i].uplink, t[i].same, r,
			    t[i].want);
			failures++;
		}
		tests++;
	}
	fprintf(stderr, "  ok: conf: the net_dns table ran (%zu rows)\n", i);
}

/* The stub for net_nat_dns: how often, and the last address. */
static int		applied;
static uint32_t		applied_to;
static int		apply_fails;

static int
stub_apply(uint32_t a, void *arg)
{
	(void)arg;
	applied++;
	applied_to = a;
	return (apply_fails ? -1 : 0);
}

/* want, then serve: the serve's result; *refused the want's. */
static int
tick(uint32_t conf, const struct net_dhcp *nd, uint32_t *in_force,
    uint32_t *refused)
{
	return (net_dns_serve(net_dns_want(conf, nd, refused), in_force,
	    stub_apply, NULL));
}

static void
test_want(void)
{
	struct net_dhcp	nd;
	uint32_t	in_force = 0, refused;

	memset(&nd, 0, sizeof(nd));
	nd.fd = -1;
	applied = 0;
	CHECK(tick(0, &nd, &in_force, &refused) == 0 && applied == 0 &&
	    in_force == 0, "no lease, no net_dns: none, nothing written");
	lease(&nd, 2, A(10, 9, 0, 1), A(9, 9, 9, 9));
	CHECK(tick(0, &nd, &in_force, &refused) == 1 && applied == 1 &&
	    applied_to == A(10, 9, 0, 1) && in_force == A(10, 9, 0, 1),
	    "BOUND: the lease's first server, written once");
	CHECK(tick(0, &nd, &in_force, &refused) == 0 && applied == 1,
	    "renewed, the same: nothing written again");
	lease(&nd, 1, A(10, 9, 0, 2), 0);
	CHECK(tick(0, &nd, &in_force, &refused) == 1 && applied == 2 &&
	    in_force == A(10, 9, 0, 2), "a new server: written");
	lease(&nd, 2, A(169, 254, 1, 1), A(10, 9, 0, 3));
	CHECK(tick(0, &nd, &in_force, &refused) == 1 &&
	    in_force == A(10, 9, 0, 3) && refused == A(169, 254, 1, 1),
	    "the first refused: the next that passes, the refusal kept");
	lease(&nd, 2, A(10, 9, 0, 50), A(127, 0, 0, 53));
	CHECK(tick(0, &nd, &in_force, &refused) == 1 && in_force == 0 &&
	    applied_to == 0 && refused == A(10, 9, 0, 50),
	    "only refused servers: none, the lease kept");
	lease(&nd, 0, 0, 0);
	in_force = A(1, 1, 1, 1);
	CHECK(tick(0, &nd, &in_force, &refused) == 1 && in_force == 0 &&
	    refused == 0, "a lease with no server: none");
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	(void)tick(0, &nd, &in_force, &refused);
	nd.bound = 0;
	CHECK(tick(0, &nd, &in_force, &refused) == 1 && in_force == 0,
	    "LOST, or the engine stopped: none");

	/* net_dns: the operator's, before and beside any lease. */
	memset(&nd, 0, sizeof(nd));
	nd.fd = -1;
	in_force = 0;
	CHECK(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 1 &&
	    in_force == A(9, 9, 9, 9), "net_dns, no lease yet: taken");
	applied = 0;
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	CHECK(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 0 &&
	    applied == 0, "net_dns, and a lease: still net_dns, not the lease's");
	nd.bound = 0;
	CHECK(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 0 &&
	    applied == 0 && in_force == A(9, 9, 9, 9),
	    "net_dns, the lease lost: kept");
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	nd.lease.addr = htonl(A(9, 9, 9, 9));
	CHECK(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 1 &&
	    in_force == 0 && refused == A(9, 9, 9, 9),
	    "net_dns the lease makes its own address: none, never the "
	    "lease's server");

	/* A rule that does not commit: -1, what was in force kept. */
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	in_force = A(9, 9, 9, 9);
	apply_fails = 1;
	CHECK(tick(0, &nd, &in_force, &refused) == -1 &&
	    in_force == A(9, 9, 9, 9), "apply failed: -1, in force unchanged");
	apply_fails = 0;
}

static void
test_ip(void)
{
	struct net_tap	nt;
	char		buf[80], small[40];

	(void)net_tap_plan(2, &nt);
	CHECK(net_ip_format(&nt, 1, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.64.0.10::100.64.0.9:255.255.255.252:::off:"
	    "100.64.0.9") == 0, "a switch client: dns0 its gateway");
	CHECK(net_ip_format(&nt, 0, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.64.0.10::100.64.0.9:255.255.255.252:::off") == 0,
	    "a nat client: no dns0, dom0 sends no DNS on");
	(void)net_tap_plan(NET_TAP_MAX_INDEX - 1, &nt);
	CHECK(net_ip_format(&nt, 1, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.127.255.254::100.127.255.253:255.255.255.252:::"
	    "off:100.127.255.253") == 0,
	    "the longest there is fits: 70 bytes, net_ip's 80");
	CHECK(net_ip_format(&nt, 1, small, sizeof(small)) == -1,
	    "one that does not fit: -1, never cut");
}

int
main(void)
{
	test_ok();
	test_conf();
	test_want();
	test_ip();
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
