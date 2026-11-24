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
 * (net_ip_format), a byol nat client's among them.  Byol's host
 * resolver: the host's file found under a root as the host finds it and
 * its servers read (net_dns_host), the pick from them (net_dns_pick), and
 * where its change shows, for the watch (net_dns_host_watch); and, in a
 * user and mount namespace of its own over a tmpfs /etc, the watch
 * (net_dns_hostw) following a link into directories not made yet, and
 * the pick skipping vmfull0's subnet (net_dns_host_pick).
 */

#define _GNU_SOURCE	/* O_PATH */

#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_ntp.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/session.h"
#include "tally.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <arpa/inet.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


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
	tally_check(net_dns_ok(A(9, 9, 9, 9), NULL) &&
	    net_dns_ok(A(10, 9, 0, 1), &nd.lease) &&
	    net_dns_ok(A(192, 168, 1, 1), NULL) &&
	    net_dns_ok(A(100, 63, 255, 255), NULL) &&
	    net_dns_ok(A(100, 128, 0, 1), NULL),
	    "ok: a public one, the LAN's router, a private one, beside the "
	    "block");
	tally_check(!net_dns_ok(0, NULL) && !net_dns_ok(A(0, 1, 2, 3), NULL) &&
	    !net_dns_ok(A(127, 0, 0, 53), NULL) &&
	    !net_dns_ok(A(224, 0, 0, 1), NULL) &&
	    !net_dns_ok(A(255, 255, 255, 255), NULL) &&
	    !net_dns_ok(A(169, 254, 169, 253), NULL) &&
	    !net_dns_ok(A(100, 64, 0, 1), NULL) &&
	    !net_dns_ok(A(100, 127, 255, 254), NULL),
	    "refused: 0/8, 127/8, 224/4 and up, 169.254/16, the client block");
	tally_check(!net_dns_ok(A(10, 9, 0, 50), &nd.lease) &&
	    !net_dns_ok(A(10, 9, 0, 0), &nd.lease) &&
	    !net_dns_ok(A(10, 9, 0, 255), &nd.lease) &&
	    net_dns_ok(A(10, 9, 0, 50), NULL),
	    "refused with a lease: its own, its network, its broadcast");
	tally_check(net_dns_ok(A(223, 255, 255, 255), NULL) &&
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
		if (!tally_check(r == t[i].want && (r != 1 || a == t[i].a),
		    "conf row %zu", i))
			tally_detail("(%d, \"%s\", uplink %d, same %d): "
			    "got %d, "
			    "want %d", t[i].found, t[i].v, t[i].uplink,
			    t[i].same, r, t[i].want);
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
	tally_check(tick(0, &nd, &in_force, &refused) == 0 && applied == 0 &&
	    in_force == 0, "no lease, no net_dns: none, nothing written");
	lease(&nd, 2, A(10, 9, 0, 1), A(9, 9, 9, 9));
	tally_check(tick(0, &nd, &in_force, &refused) == 1 && applied == 1 &&
	    applied_to == A(10, 9, 0, 1) && in_force == A(10, 9, 0, 1),
	    "BOUND: the lease's first server, written once");
	tally_check(tick(0, &nd, &in_force, &refused) == 0 && applied == 1,
	    "renewed, the same: nothing written again");
	lease(&nd, 1, A(10, 9, 0, 2), 0);
	tally_check(tick(0, &nd, &in_force, &refused) == 1 && applied == 2 &&
	    in_force == A(10, 9, 0, 2), "a new server: written");
	lease(&nd, 2, A(169, 254, 1, 1), A(10, 9, 0, 3));
	tally_check(tick(0, &nd, &in_force, &refused) == 1 &&
	    in_force == A(10, 9, 0, 3) && refused == A(169, 254, 1, 1),
	    "the first refused: the next that passes, the refusal kept");
	lease(&nd, 2, A(10, 9, 0, 50), A(127, 0, 0, 53));
	tally_check(tick(0, &nd, &in_force, &refused) == 1 && in_force == 0 &&
	    applied_to == 0 && refused == A(10, 9, 0, 50),
	    "only refused servers: none, the lease kept");
	lease(&nd, 0, 0, 0);
	in_force = A(1, 1, 1, 1);
	tally_check(tick(0, &nd, &in_force, &refused) == 1 && in_force == 0 &&
	    refused == 0, "a lease with no server: none");
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	(void)tick(0, &nd, &in_force, &refused);
	nd.bound = 0;
	tally_check(tick(0, &nd, &in_force, &refused) == 1 && in_force == 0,
	    "LOST, or the engine stopped: none");

	/* net_dns: the operator's, before and beside any lease. */
	memset(&nd, 0, sizeof(nd));
	nd.fd = -1;
	in_force = 0;
	tally_check(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 1 &&
	    in_force == A(9, 9, 9, 9), "net_dns, no lease yet: taken");
	applied = 0;
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	tally_check(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 0 &&
	    applied == 0, "net_dns, and a lease: still net_dns, not the lease's");
	nd.bound = 0;
	tally_check(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 0 &&
	    applied == 0 && in_force == A(9, 9, 9, 9),
	    "net_dns, the lease lost: kept");
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	nd.lease.addr = htonl(A(9, 9, 9, 9));
	tally_check(tick(A(9, 9, 9, 9), &nd, &in_force, &refused) == 1 &&
	    in_force == 0 && refused == A(9, 9, 9, 9),
	    "net_dns the lease makes its own address: none, never the "
	    "lease's server");

	/* A rule that does not commit: -1, what was in force kept. */
	lease(&nd, 1, A(10, 9, 0, 1), 0);
	in_force = A(9, 9, 9, 9);
	apply_fails = 1;
	tally_check(tick(0, &nd, &in_force, &refused) == -1 &&
	    in_force == A(9, 9, 9, 9), "apply failed: -1, in force unchanged");
	apply_fails = 0;
}

static void
test_ip(void)
{
	struct net_tap	nt;
	char		buf[80], small[40];

	(void)net_tap_plan(2, &nt);
	tally_check(net_ip_format(&nt, 1, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.64.0.10::100.64.0.9:255.255.255.252:::off:"
	    "100.64.0.9") == 0, "a switch client: dns0 its gateway");
	tally_check(net_ip_format(&nt, 0, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.64.0.10::100.64.0.9:255.255.255.252:::off") == 0,
	    "a nat client: no dns0, dom0 sends no DNS on");
	(void)net_tap_plan(NET_TAP_MAX_INDEX - 1, &nt);
	tally_check(net_ip_format(&nt, 1, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.127.255.254::100.127.255.253:255.255.255.252:::"
	    "off:100.127.255.253") == 0,
	    "the longest there is fits: 70 bytes, net_ip's 80");
	tally_check(net_ip_format(&nt, 1, small, sizeof(small)) == -1,
	    "one that does not fit: -1, never cut");
}

/* A byol nat client's ip=, a uid's /30: dns0 its gateway. */
static void
test_nat_gw(void)
{
	struct net_tap	nt;
	char		buf[80];

	(void)net_tap_plan(1000, &nt);
	tally_check(net_ip_format(&nt, 1, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "100.64.15.162::100.64.15.161:255.255.255.252:::off:"
	    "100.64.15.161") == 0,
	    "a byol nat client of uid 1000: dns0 its gateway");
}

/* A file at path under dir, with its bytes. */
static void
put(const char *dir, const char *path, const char *bytes)
{
	char	p[512];
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, path);
	if ((f = fopen(p, "w")) == NULL)
		return;
	(void)fputs(bytes, f);
	(void)fclose(f);
}

/*
 * A resolver file's servers (net_dns_host_parse), a row a file: the
 * forms a host's DHCP client writes, a comment, IPv6, a blank, a tab, no
 * newline at the end, junk, and past the most.
 */
static void
test_host_parse(void)
{
	static const struct {
		const char	*f;
		uint32_t	 n, d0, d1, d2;
	} t[] = {
		{ "", 0, 0, 0, 0 },
		{ "nameserver 192.168.1.1\n", 1, A(192, 168, 1, 1), 0, 0 },
		{ "# Generated by dhcpcd\nsearch lan\nnameserver 10.0.0.1\n"
		    "nameserver 9.9.9.9\n", 2, A(10, 0, 0, 1), A(9, 9, 9, 9),
		    0 },
		{ "nameserver fe80::1%wlan0\nnameserver 1.1.1.1", 1,
		    A(1, 1, 1, 1), 0, 0 },
		{ "nameserver\t8.8.8.8  # x\n", 1, A(8, 8, 8, 8), 0, 0 },
		{ "#nameserver 8.8.8.8\n nameserver 8.8.4.4\n"
		    "nameservers 1.2.3.4\nnameserver\nnameserver 1.2.3\n",
		    0, 0, 0, 0 },
		{ "nameserver 127.0.0.53\n", 1, A(127, 0, 0, 53), 0, 0 },
		{ "nameserver 1.1.1.1\nnameserver 2.2.2.2\n"
		    "nameserver 3.3.3.3\nnameserver 4.4.4.4\n", 3,
		    A(1, 1, 1, 1), A(2, 2, 2, 2), A(3, 3, 3, 3) },
	};
	struct net_dhcp_lease	l;
	size_t			i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(&l, 0xa5, sizeof(l));
		net_dns_host_parse(t[i].f, strlen(t[i].f), &l);
		if (!tally_check(l.ndns == t[i].n && ntohl(l.dns[0]) ==
		    t[i].d0 && ntohl(l.dns[1]) == t[i].d1 &&
		    ntohl(l.dns[2]) == t[i].d2 &&
		    l.addr == 0 && l.mask == 0, "host parse row %zu", i))
			tally_detail("got %u servers", l.ndns);
	}
}

/*
 * The host's file under a root (net_dns_host), and the pick from it: a
 * file; none; a directory; a FIFO, judged before it is opened; a file
 * past the limit, its last line cut; a link into run/, relative and
 * absolute, both followed in the root; one out of it held inside; one to
 * nothing; and a loopback stub, which the pick refuses.
 */
static void
test_host(void)
{
	struct net_dhcp_lease	l;
	char			tmpl[] = "/tmp/test_net_dns.XXXXXX";
	char			big[NET_DNS_HOST_MAX + 64];
	char			p[512], *d;
	uint32_t		ref;
	int			root, r;

	if ((d = mkdtemp(tmpl)) == NULL) {
		tally_fail("host: mkdtemp: %s", strerror(errno));
		return;
	}
	(void)snprintf(p, sizeof(p), "%s/etc", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/run", d);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/run/resolvconf", d);
	(void)mkdir(p, 0755);
	root = open(d, O_PATH | O_DIRECTORY | O_CLOEXEC);

	errno = 0;
	tally_check(net_dns_host(root, &l) == -1 &&
	    errno == ENOENT, "host: no file: -1, ENOENT");

	put(d, "etc/resolv.conf", "nameserver 192.168.1.1\n");
	tally_check(net_dns_host(root, &l) == 0 &&
	    net_dns_pick(0, &l, &ref) == A(192, 168, 1, 1),
	    "host: a file: its server");

	/* The limit falls inside the second server's address. */
	memset(big, '#', sizeof(big));
	memcpy(big, "nameserver 9.9.9.9\n", 19);
	big[19 + 100] = '\n';
	memcpy(big + NET_DNS_HOST_MAX - 20, "\nnameserver 10.0.0.12\n", 23);
	big[NET_DNS_HOST_MAX + 3] = '\0';
	put(d, "etc/resolv.conf", big);
	tally_check(net_dns_host(root, &l) == 0 && l.ndns == 1 &&
	    ntohl(l.dns[0]) == A(9, 9, 9, 9),
	    "host: past the limit: the cut line dropped, never 10.0.0.1");

	put(d, "etc/resolv.conf", "");
	tally_check(net_dns_host(root, &l) == 0 &&
	    l.ndns == 0 && net_dns_pick(0, &l, &ref) == 0 && ref == 0,
	    "host: an empty file: none, nothing refused");

	put(d, "etc/resolv.conf", "nameserver 127.0.0.1\n");
	tally_check(net_dns_host(root, &l) == 0 &&
	    net_dns_pick(0, &l, &ref) == 0 && ref == A(127, 0, 0, 1),
	    "host: a loopback stub: none, 127.0.0.1 refused");

	put(d, "etc/resolv.conf", "nameserver 127.0.0.53\n"
	    "nameserver 10.1.2.3\n");
	tally_check(net_dns_host(root, &l) == 0 &&
	    net_dns_pick(0, &l, &ref) == A(10, 1, 2, 3) &&
	    ref == A(127, 0, 0, 53), "host: a stub, then a server: the server");

	r = net_dns_host_open(root, O_PATH);
	tally_check(r != -1, "host: opened O_PATH, as a byol container's "
	    "bind opens it");
	if (r != -1)
		(void)close(r);

	(void)snprintf(p, sizeof(p), "%s/etc/resolv.conf", d);
	(void)unlink(p);
	(void)mkdir(p, 0755);
	errno = 0;
	tally_check(net_dns_host(root, &l) == -1 &&
	    errno == EINVAL && net_dns_host_open(root, O_PATH) == -1,
	    "host: a directory: -1, EINVAL, O_PATH too");
	(void)rmdir(p);

	(void)mkfifo(p, 0644);
	errno = 0;
	tally_check(net_dns_host(root, &l) == -1 && errno == EINVAL,
	    "host: a FIFO: -1, EINVAL, and no open waits on a writer");
	(void)unlink(p);

	put(d, "run/resolvconf/resolv.conf", "nameserver 9.9.9.9\n");
	(void)symlink("../run/resolvconf/resolv.conf", p);
	tally_check(net_dns_host(root, &l) == 0 &&
	    net_dns_pick(0, &l, &ref) == A(9, 9, 9, 9),
	    "host: a link into run/: its file read");

	(void)unlink(p);
	(void)symlink("/run/resolvconf/resolv.conf", p);
	tally_check(net_dns_host(root, &l) == 0 &&
	    net_dns_pick(0, &l, &ref) == A(9, 9, 9, 9),
	    "host: an absolute link: followed in the root, not the box's");

	(void)unlink(p);
	(void)symlink("../../../../../../../etc/hosts", p);
	put(d, "etc/hosts", "nameserver 8.8.8.8\n");
	tally_check(net_dns_host(root, &l) == 0 &&
	    net_dns_pick(0, &l, &ref) == A(8, 8, 8, 8),
	    "host: a link up past the root: held inside it");

	(void)unlink(p);
	(void)symlink("/run/nothing/resolv.conf", p);
	errno = 0;
	tally_check(net_dns_host(root, &l) == -1 &&
	    errno == ENOENT, "host: a link to nothing: -1, ENOENT");

	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/etc/hosts", d);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/run/resolvconf/resolv.conf", d);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/run/resolvconf", d);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/run", d);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/etc", d);
	(void)rmdir(p);
	(void)close(root);
	(void)rmdir(d);
}

/*
 * Where a change of the host's file shows (net_dns_host_watch), a row a
 * link text: none (a file), relative, absolute, at the root, up from
 * /etc, a target not there yet, and none that names a file.
 */
static void
test_watch(void)
{
	static const struct {
		const char	*link, *dir, *name;
		int		 r;
	} t[] = {
		{ NULL, "/etc", "resolv.conf", 0 },
		{ "resolv.conf.dhcp", "/etc", "resolv.conf.dhcp", 0 },
		{ "../run/systemd/resolve/stub-resolv.conf",
		    "/etc/../run/systemd/resolve", "stub-resolv.conf", 0 },
		{ "/run/resolvconf/resolv.conf", "/run/resolvconf",
		    "resolv.conf", 0 },
		{ "/resolv.conf", "/", "resolv.conf", 0 },
		{ "/run/nothing-yet/resolv.conf", "/run/nothing-yet",
		    "resolv.conf", 0 },
		{ "/run/x/", NULL, NULL, -1 },
		{ "/run/x/..", NULL, NULL, -1 },
		{ "", NULL, NULL, -1 },
	};
	char	dir[64], name[32];
	size_t	i;
	int	r;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		r = net_dns_host_watch(t[i].link, dir, sizeof(dir), name,
		    sizeof(name));
		tally_check(r == t[i].r && (r != 0 || (strcmp(dir,
		    t[i].dir) == 0 && strcmp(name, t[i].name) == 0)),
		    "watch row %zu", i);
	}
	tally_check(net_dns_host_watch("/run/resolvconf/resolv.conf", dir, 8,
	    name, sizeof(name)) == -1, "watch: a directory that does not fit");
}

/*
 * The net VM's time servers (3d, net_ntp_want): the lease's option 42,
 * each held to net_dns_ok, in its order; and swm-ntp's -f list.
 */
static void
test_ntp(void)
{
	struct net_dhcp	nd;
	uint32_t	want[NET_DHCP_NTP_MAX], ref, big[NET_DHCP_NTP_MAX + 1];
	char		buf[80];

	memset(&nd, 0, sizeof(nd));
	tally_check(net_ntp_want(NULL, 0, &nd, want, &ref) == 0 && ref == 0,
	    "ntp: no lease, no servers");
	lease(&nd, 0, 0, 0);
	tally_check(net_ntp_want(NULL, 0, &nd, want, &ref) == 0 && ref == 0,
	    "ntp: a lease with no option 42, no servers");
	nd.lease.nntp = 3;
	nd.lease.ntp[0] = htonl(A(127, 0, 0, 123));
	nd.lease.ntp[1] = htonl(A(10, 9, 0, 123));
	nd.lease.ntp[2] = htonl(A(10, 9, 0, 50));	/* the lease's own */
	tally_check(net_ntp_want(NULL, 0, &nd, want, &ref) == 1 && want[0] ==
	    A(10, 9, 0, 123) && ref == A(127, 0, 0, 123),
	    "ntp: 127/8 and the lease's own refused, as a resolver's are");
	nd.lease.nntp = NET_DHCP_NTP_MAX;
	nd.lease.ntp[0] = htonl(A(9, 9, 9, 9));
	nd.lease.ntp[2] = htonl(A(8, 8, 8, 8));
	nd.lease.ntp[3] = htonl(A(1, 1, 1, 1));
	tally_check(net_ntp_want(NULL, 0, &nd, want,
	    &ref) == NET_DHCP_NTP_MAX &&
	    want[0] == A(9, 9, 9, 9) && want[3] == A(1, 1, 1, 1) && ref == 0,
	    "ntp: four servers, in the lease's order");
	nd.lease.nntp = NET_DHCP_NTP_MAX + 1;
	tally_check(net_ntp_want(NULL, 0, &nd, want, &ref) == NET_DHCP_NTP_MAX,
	    "ntp: a count past the most read no further");
	nd.bound = 0;
	tally_check(net_ntp_want(NULL, 0, &nd, want, &ref) == 0,
	    "ntp: a lease not applied, no servers");
	tally_check(net_ntp_list(want, 2, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "9.9.9.9,10.9.0.123") == 0,
	    "ntp list: two, comma between");
	tally_check(net_ntp_list(want, 1, buf, sizeof(buf)) == 0 &&
	    strcmp(buf, "9.9.9.9") == 0, "ntp list: one");
	tally_check(net_ntp_list(want, 0, buf, sizeof(buf)) == -1 &&
	    net_ntp_list(big, NET_DHCP_NTP_MAX + 1, buf, sizeof(buf)) == -1,
	    "ntp list: none, and past the most, refused");
	tally_check(net_ntp_list(want, 2, buf, 18) == -1 &&
	    net_ntp_list(want, 2, buf, 19) == 0,
	    "ntp list: a buffer a byte short, refused; exact, taken");
}

/*
 * The operator's servers (net_ntp, 3d-3): over the lease's, each held to
 * the lease as the lease's are; none passing is none, never the lease's;
 * no lease, none at all -- no route, and the boot's one step unspent.
 */
static void
test_ntp_conf_want(void)
{
	struct net_dhcp	nd;
	uint32_t	want[NET_DHCP_NTP_MAX], ref;
	const uint32_t	conf[] = { A(192, 0, 2, 1), A(10, 9, 0, 50),
			    A(192, 0, 2, 2) };
	const uint32_t	own[] = { A(10, 9, 0, 50), A(10, 9, 0, 255) };

	memset(&nd, 0, sizeof(nd));
	tally_check(net_ntp_want(conf, 3, &nd, want, &ref) == 0 && ref == 0,
	    "ntp conf: no lease, no servers -- not net_ntp's either");
	lease(&nd, 0, 0, 0);
	nd.lease.nntp = 1;
	nd.lease.ntp[0] = htonl(A(10, 9, 0, 123));
	tally_check(net_ntp_want(conf, 3, &nd, want, &ref) == 2 &&
	    want[0] == A(192, 0, 2, 1) && want[1] == A(192, 0, 2, 2) &&
	    ref == A(10, 9, 0, 50),
	    "ntp conf: net_ntp's, in order, over the lease's; the lease's own "
	    "address refused");
	tally_check(net_ntp_want(own, 2, &nd, want, &ref) == 0 &&
	    ref == A(10, 9, 0, 50),
	    "ntp conf: all refused against the lease: none, never the lease's");
	tally_check(net_ntp_want(conf, 0, &nd, want, &ref) == 1 &&
	    want[0] == A(10, 9, 0, 123),
	    "ntp conf: none named, the lease's");
	nd.lease.nntp = 0;
	tally_check(net_ntp_want(conf, 3, &nd, want, &ref) == 2 &&
	    want[0] == A(192, 0, 2, 1),
	    "ntp conf: a lease with no option 42: net_ntp's still");
}

/*
 * net_ntp as the monitor takes it (net_ntp_conf), a row a case, as
 * net_dns's table: absent, no net_uplink, another file (same 0: another
 * inode, 2: another device), and each list the format refuses.
 */
static void
test_ntp_conf(void)
{
	static const struct {
		int		 found, uplink, same;
		const char	*v;
		int		 want, n;
		uint32_t	 a0, a3;
	} t[] = {
		{ 0, 1, 1, "", 0, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.1", 1, 1, A(192, 0, 2, 1), 0 },
		{ 1, 1, 1, "192.0.2.1,192.0.2.2,192.0.2.3,192.0.2.4", 1, 4,
		    A(192, 0, 2, 1), A(192, 0, 2, 4) },
		{ 1, 1, 1, "255.255.255.1,255.255.255.2,255.255.255.3,"
		    "255.255.255.4", -1, 0, 0, 0 },
		{ 1, 1, 1, "223.255.255.1,223.255.255.2,223.255.255.3,"
		    "223.255.255.4", 1, 4, A(223, 255, 255, 1),
		    A(223, 255, 255, 4) },
		{ 1, 1, 1, "1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4,5.5.5.5", -1, 0,
		    0, 0 },
		{ 1, 0, 1, "192.0.2.1", 0, 0, 0, 0 },
		{ -1, 0, 1, "", 0, 0, 0, 0 },
		{ -1, 1, 1, "", -1, 0, 0, 0 },
		{ 1, 1, 1, "", -1, 0, 0, 0 },
		{ 1, 1, 1, ",", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.1,", -1, 0, 0, 0 },
		{ 1, 1, 1, ",192.0.2.1", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.1,,192.0.2.2", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.1, 192.0.2.2", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.1,192.0.2.1", -1, 0, 0, 0 },
		{ 1, 1, 1, "pool.ntp.org", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.01", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.1,010.0.0.1", -1, 0, 0, 0 },
		{ 1, 1, 1, "127.0.0.1", -1, 0, 0, 0 },
		{ 1, 1, 1, "0.1.2.3", -1, 0, 0, 0 },
		{ 1, 1, 1, "224.0.1.1", -1, 0, 0, 0 },
		{ 1, 1, 1, "169.254.169.123", -1, 0, 0, 0 },
		{ 1, 1, 1, "100.64.0.1", -1, 0, 0, 0 },
		{ 1, 1, 1, "192.0.2.100000000", -1, 0, 0, 0 },
		{ 1, 1, 0, "192.0.2.1", -1, 0, 0, 0 },
		{ 1, 1, 2, "192.0.2.1", -1, 0, 0, 0 },
	};
	struct stat	st, up;
	uint32_t	a[NET_DHCP_NTP_MAX];
	size_t		i;
	int		r, n;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(&st, 0, sizeof(st));
		memset(&up, 0, sizeof(up));
		st.st_dev = up.st_dev = 7;
		st.st_ino = up.st_ino = 42;
		if (t[i].same == 0)
			st.st_ino = 43;
		else if (t[i].same == 2)
			st.st_dev = 8;
		memset(a, 0, sizeof(a));
		n = 0;
		r = net_ntp_conf(t[i].found, t[i].v, &st, t[i].uplink, &up, a,
		    &n);
		if (!tally_check(r == t[i].want && (r != 1 || (n == t[i].n &&
		    a[0] == t[i].a0 && (n != 4 || a[3] == t[i].a3))),
		    "ntp conf row %zu", i))
			tally_detail("(%d, \"%s\", uplink %d, same %d): got %d "
			    "(%d), want %d (%d)", t[i].found, t[i].v,
			    t[i].uplink, t[i].same, r, n, t[i].want, t[i].n);
	}
	fprintf(stderr, "  ok: ntp conf: the net_ntp table ran (%zu rows)\n",
	    i);
}

/* --- the host's file watched (net_dns_hostw), in namespaces of its own -- */

#define HOSTW_ROWS	4
#define HOSTW_SKIP	3	/* the child's exit: no namespace to make */

/* s into the file at path, made or emptied.  0, or -1. */
static int
put_file(const char *path, const char *s)
{
	int	fd, rv;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0644)) == -1)
		return (-1);
	rv = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -1;
	return (close(fd) == 0 ? rv : -1);
}

/* One wait on the watch, 2 s at most: whether a read is due. */
static int
hostw_due(struct net_dns_hostw *w)
{
	struct pollfd	pfd = { w->fd, POLLIN, 0 };

	return (poll(&pfd, 1, 2000) == 1 && net_dns_hostw_event(w));
}

/* A namespace's root of its own over a tmpfs /etc.  0, or -1. */
static int
hostw_ns(void)
{
	char	map[64];
	uid_t	uid = getuid();
	gid_t	gid = getgid();
	int	fd;

	if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
		return (-1);
	if ((fd = open("/proc/self/setgroups", O_WRONLY | O_CLOEXEC)) != -1) {
		(void)write(fd, "deny", 4);
		(void)close(fd);
	}
	(void)snprintf(map, sizeof(map), "0 %u 1", (unsigned)uid);
	if (put_file("/proc/self/uid_map", map) != 0)
		return (-1);
	(void)snprintf(map, sizeof(map), "0 %u 1", (unsigned)gid);
	if (put_file("/proc/self/gid_map", map) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", "/etc", "tmpfs", 0, NULL) != 0)
		return (-1);
	return (0);
}

/*
 * The child's rows, each a byte '1' or '0' on fd: a link into
 * directories not there yet, each one made heard and the resolver read
 * (no restart, no timer); vmfull0's subnet skipped, the next server
 * taken; it alone, refused; the sessions' pick (mask 0) as it was.
 */
static void
hostw_child(int fd)
{
	struct net_dns_hostw	w = NET_DNS_HOSTW_INIT;
	char			why[96], r[HOSTW_ROWS];
	uint32_t		ref, net = A(10, 83, 87, 0);
	uint32_t		mask = A(255, 255, 255, 0);

	if (hostw_ns() != 0 || mkdir("/etc/t", 0755) != 0 ||
	    symlink("/etc/t/a/b/resolv.conf", "/etc/resolv.conf") != 0 ||
	    net_dns_hostw_open(&w) != 0)
		_exit(HOSTW_SKIP);
	net_dns_hostw_follow(&w);
	r[0] = net_dns_host_pick(0, 0, &ref, why, sizeof(why)) == 0 &&
	    mkdir("/etc/t/a", 0755) == 0 && hostw_due(&w) &&
	    (net_dns_hostw_follow(&w), mkdir("/etc/t/a/b", 0755) == 0) &&
	    hostw_due(&w) && (net_dns_hostw_follow(&w),
	    put_file("/etc/t/a/b/resolv.conf", "nameserver 192.0.2.9\n") == 0) &&
	    hostw_due(&w) && net_dns_host_pick(0, 0, &ref, why,
	    sizeof(why)) == A(192, 0, 2, 9) ? '1' : '0';
	(void)put_file("/etc/t/a/b/resolv.conf",
	    "nameserver 10.83.87.5\nnameserver 192.0.2.9\n");
	r[1] = net_dns_host_pick(net, mask, &ref, why, sizeof(why)) ==
	    A(192, 0, 2, 9) ? '1' : '0';
	(void)put_file("/etc/t/a/b/resolv.conf", "nameserver 10.83.87.5\n");
	r[2] = net_dns_host_pick(net, mask, &ref, why, sizeof(why)) == 0 &&
	    ref == A(10, 83, 87, 5) ? '1' : '0';
	r[3] = net_dns_host_pick(0, 0, &ref, why, sizeof(why)) ==
	    A(10, 83, 87, 5) ? '1' : '0';
	(void)write(fd, r, sizeof(r));
	_exit(0);
}

static void
test_hostw(void)
{
	char	r[HOSTW_ROWS];
	pid_t	pid;
	int	p[2], st;

	memset(r, '0', sizeof(r));
	if (pipe(p) != 0 || (pid = fork()) == -1) {
		tally_fail("hostw: pipe or fork: %s", strerror(errno));
		return;
	}
	if (pid == 0) {
		(void)close(p[0]);
		hostw_child(p[1]);
	}
	(void)close(p[1]);
	(void)read(p[0], r, sizeof(r));
	(void)close(p[0]);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) == HOSTW_SKIP) {
		tally_skip_note(HOSTW_ROWS, "hostw: no user and mount "
		    "namespace of our own");
		return;
	}
	tally_check(r[0] == '1', "hostw: a link into directories not there "
	    "yet: each one made heard, then the file, its resolver read");
	tally_check(r[1] == '1', "hostw: vmfull0's subnet skipped, the next "
	    "server taken");
	tally_check(r[2] == '1', "hostw: vmfull0's subnet alone: none, it "
	    "refused");
	tally_check(r[3] == '1', "hostw: no subnet (the sessions'): the "
	    "first server, as before");
}

int
main(void)
{
	tally_plan(111);
	test_ok();
	test_conf();
	test_want();
	test_ip();
	test_nat_gw();
	test_host_parse();
	test_host();
	test_watch();
	test_hostw();
	test_ntp();
	test_ntp_conf_want();
	test_ntp_conf();
	return (tally_done());
}
