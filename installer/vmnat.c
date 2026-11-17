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
 * swmtool vmnat -- byol's NAT bridge for its headless VMs, VMNAT_BR
 * (vm.h), the runit service of its own (byol_vmnat, fill.c): the bridge
 * made when missing, its MAC 02:00 and the gateway's address; IPv6 off
 * on it; VMNAT_GW/VMNAT_BITS its address; up; IPv4 forwarding on; then
 * the rules, net_nat_bridge's: the subnet masqueraded out any other
 * device, nothing from outside opening a flow in, no IPv6 through it,
 * the guests' DNS to the gateway sent on to the host's resolver.
 * Every step sets what it sets whatever was there, so a run again is a
 * no-op.  A failure is said, and the run ends VMNAT_RETRY_S on: runit
 * runs it again.
 *
 * Then it watches, no timer: nftables' change group, joined before the
 * first lay, wakes it on each deletion -- nft flush ruleset, Void's
 * nftables service's finish at each stop and restart, a lost event
 * (ENOBUFS) as one.  It counts its rules, each chain's, once; not all
 * there, they are laid again, the flows opened in from outside meanwhile
 * flushed, and said (vmnat_heal).  Its own lay's flushes wake it too and
 * find the rules there.  A heal that fails ends the run as a lay's does,
 * VMNAT_RETRY_S on.  It watches /etc/resolv.conf too (inotify), and
 * on a change sends the guests' DNS to the new resolver, its old flows
 * flushed (resolv_read).  Its HUP -- runit's 'h', swmtool vm port's and
 * ct port's, a guest's create's, clone's and removal's -- lays the
 * guests' port forwards and pins again from their YAMLs (fwd_read), as
 * its first lay laid them, and flushes the flows of the forwards it
 * changed (fwd_ct).  The pins (net_nat_bridge_pin): a frame in from a
 * guest's port passes only as that guest's own -- its MAC, its address,
 * a container's from its own port -- so no guest takes another's
 * address, forward or the gateway's; a guest not pinned yet sends
 * nothing through.
 * No DHCP: swmtool vm create picks each guest's address and seeds it,
 * the gateway its resolver.  qemu-bridge-helper puts a VM's tap in
 * it (/etc/qemu/bridge.conf allows it, swmtool fill byol-vmnat).
 */

#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <netinet/in.h>

#include <linux/netlink.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/sysfs.h"
#include "ct.h"		/* CT_VETH_PREFIX */
#include "vm.h"
#include "sv.h"

#define VMNAT_SYS	"/sys/class/net/" VMNAT_BR "/bridge"
#define VMNAT_RETRY_S	60	/* a failed lay, the run ended this late */
#define VMNAT_FWD_MASK	"0x4000"	/* 01:80:c2:00:00:0e, LLDP, forwarded */

/*
 * The guests' resolver, their gateway's 53 sent on to the host's
 * (net_nat_bridge_dns): /etc/resolv.conf's first server a guest can
 * reach, as a byol monitor picks its nat clients' (net_dns_host_pick),
 * read again NET_DNS_HOSTW_SETTLE_MS after the file's last change
 * (net_dns_hostw, inotify), so a new lease or network's resolver serves
 * the running guests; one on vmnat0 is refused.  None -- no file, a
 * loopback stub alone -- and 53 to the gateway is dropped, said once with
 * why.
 */
static struct net_dns_hostw	resolv = NET_DNS_HOSTW_INIT;
static uint32_t			resolv_dns;	/* in force; 0: none */
static uint32_t			resolv_refused;	/* none: first refused */
static char			resolv_why[96];	/* none: else why */
static long long		resolv_due;	/* a read due, ms; 0: none */

/*
 * The guests' forwards in force (vm_fwds), the lay's and the heal's; the
 * ones a read changed, added or removed, their flows to flush.
 */
static struct net_nat_fwd	fwd[VM_FWD_MAX];
static size_t			nfwd;
static struct net_nat_fwd	chg[2 * VM_FWD_MAX];
static size_t			nchg;

/* The guests pinned (vm_pins): at most one each of VMNAT_BR's addresses. */
#define VMNAT_PINS	(~VMNAT_MASK + 1)
static struct net_nat_pin	pin[VMNAT_PINS];
static size_t			npin;

/* Why a refused server is no guest's resolver, for the log. */
static const char *
resolv_refused_why(uint32_t a)
{
	const char	*why;

	if ((a & VMNAT_MASK) == VMNAT_NET)
		return ("on " VMNAT_BR ", its replies not sent back");
	return ((why = net_dns_why(a)) != NULL ? why : "refused");
}

/* The resolver in force, said when it is not the last said. */
static void
resolv_say(void)
{
	static char	said[160];
	char		line[sizeof(said)];
	uint32_t	a = resolv_dns != 0 ? resolv_dns : resolv_refused;

	if (resolv_dns != 0)
		(void)snprintf(line, sizeof(line), "%s: guests' resolver "
		    "%u.%u.%u.%u, the host's", VMNAT_BR, a >> 24,
		    (a >> 16) & 0xff, (a >> 8) & 0xff, a & 0xff);
	else if (resolv_refused != 0)
		(void)snprintf(line, sizeof(line), "%s: no DNS: the host has "
		    "no resolver a guest can use: refused %u.%u.%u.%u, %s",
		    VMNAT_BR, a >> 24, (a >> 16) & 0xff, (a >> 8) & 0xff,
		    a & 0xff, resolv_refused_why(a));
	else
		(void)snprintf(line, sizeof(line), "%s: no DNS: the host has "
		    "no resolver a guest can use: %s", VMNAT_BR, resolv_why);
	if (strcmp(line, said) == 0)
		return;
	(void)strlcpy(said, line, sizeof(said));
	printf("%s\n", line);
	(void)fflush(stdout);
}

/*
 * The host's resolver now, one on vmnat0 refused; 0, none, and
 * resolv_refused and resolv_why say why.
 */
static uint32_t
resolv_pick(void)
{
	net_dns_hostw_follow(&resolv);
	return (net_dns_host_pick(VMNAT_NET, VMNAT_MASK, &resolv_refused,
	    resolv_why, sizeof(resolv_why)));
}

/*
 * net_dns_serve's apply: bridge-dns alone, for dns; then the DNS flows
 * to the gateway flushed, so a guest's next query, from a port it used,
 * is the new resolver's.  0, -1 said.
 */
static int
resolv_apply(uint32_t dns, void *arg)
{
	(void)arg;
	if (net_nat_bridge_dns(VMNAT_BR, VMNAT_NET, VMNAT_MASK, VMNAT_GW,
	    dns) != 0) {
		warn("%s: the guests' resolver not written", VMNAT_BR);
		return (-1);
	}
	if (net_nat_ct_flush_dns(VMNAT_NET, VMNAT_MASK, VMNAT_GW) < 0) {
		warn("%s: the guests' DNS flows not flushed", VMNAT_BR);
		return (-1);
	}
	return (0);
}

/* The file read again, bridge-dns rebuilt on a change.  0, -1 said. */
static int
resolv_read(void)
{
	resolv_due = 0;
	if (net_dns_serve(resolv_pick(), &resolv_dns, resolv_apply, NULL) ==
	    -1)
		return (-1);
	resolv_say();
	return (0);
}

/* f in g (n of them), every word the same. */
static int
fwd_in(const struct net_nat_fwd *f, const struct net_nat_fwd *g, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (g[i].proto == f->proto && g[i].host == f->host &&
		    g[i].guest == f->guest && g[i].addr == f->addr)
			return (1);
	return (0);
}

/*
 * The guests' forwards read from every VM's and container's YAML into
 * fwd, said; the ones not in force before, and those no more, into chg.
 * A YAML not read or not parsed is skipped and said, its guest's
 * forwards none; none read at all, none laid: a removed forward is
 * never kept.  One on a port the host listens on now (vm_fwd_listened)
 * is skipped and said: its packets are the host's.
 */
static void
fwd_read(void)
{
	struct net_nat_fwd	n[VM_FWD_MAX];
	struct vm_text		t;
	size_t			i, k, nn = 0;

	npin = 0;
	if (vm_text_read(&t, 1) != 0)
		warnx("%s: forwards and pins not read; none laid", VMNAT_BR);
	else {
		k = vm_fwds(&t, n, VM_FWD_MAX);
		npin = vm_pins(&t, pin, VMNAT_PINS);
		vm_text_free(&t);
		for (i = 0; i < k; i++)
			if (vm_fwd_listened(n[i].proto, n[i].host) == 0)
				n[nn++] = n[i];
			else
				warnx("%s %u: the host's own socket; its "
				    "forward skipped", n[i].proto ==
				    IPPROTO_TCP ? "tcp" : "udp", n[i].host);
	}
	nchg = 0;
	for (i = 0; i < nfwd; i++)
		if (!fwd_in(&fwd[i], n, nn))
			chg[nchg++] = fwd[i];
	for (i = 0; i < nn; i++)
		if (!fwd_in(&n[i], fwd, nfwd))
			chg[nchg++] = n[i];
	memcpy(fwd, n, nn * sizeof(*n));
	nfwd = nn;
	printf("%s: %zu forward%s\n", VMNAT_BR, nfwd, nfwd == 1 ? "" : "s");
	printf("%s: %zu guest%s pinned\n", VMNAT_BR, npin, npin == 1 ? "" :
	    "s");
	(void)fflush(stdout);
}

/* The pins laid, as fwd_read read them.  0, or -1 said. */
static int
pin_lay(void)
{
	if (net_nat_bridge_pin(VMNAT_BR, CT_VETH_PREFIX, pin, npin) == 0)
		return (0);
	warn("%s: pins not laid", VMNAT_BR);
	return (-1);
}

/* The pins in force, each set's elements too: 1, 0, or -1. */
static int
pin_laid(void)
{
	size_t	i, nct = 0;

	for (i = 0; i < npin; i++)
		nct += pin[i].port[0] != '\0';
	return (net_nat_pin_laid(npin, nct));
}

/*
 * The flows the changed forwards took (chg), flushed once they are laid,
 * their count said: one a removed forward sent to its guest goes, and
 * one to the host's own port a new forward now takes.  0, or -1 said.
 */
static int
fwd_ct(void)
{
	int	n;

	if ((n = net_nat_ct_flush_fwd(chg, nchg)) < 0) {
		warn("%s: the forwards' flows not flushed", VMNAT_BR);
		return (-1);
	}
	if (n > 0) {
		printf("%s: %d flow%s of the forwards flushed\n", VMNAT_BR, n,
		    n == 1 ? "" : "s");
		(void)fflush(stdout);
	}
	return (0);
}

/* The bridge, its address, forwarding and the rules (above).  0, -1 said. */
static int
vmnat_lay(void)
{
	struct nl_link	l;
	struct stat	sb;
	uint8_t		mac[NL_LINK_MAC] = { 0x02, 0x00,
	    (VMNAT_GW >> 24) & 0xff, (VMNAT_GW >> 16) & 0xff,
	    (VMNAT_GW >> 8) & 0xff, VMNAT_GW & 0xff };
	int		rq, rc = -1;

	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		return (-1);
	}
	if (nl_link_get(VMNAT_BR, 0, &l) != 0 &&
	    (nl_link_bridge(rq, VMNAT_BR, mac) != 0 ||
	    nl_link_get(VMNAT_BR, 0, &l) != 0))
		warn("%s: not made", VMNAT_BR);
	else if (stat(VMNAT_SYS, &sb) != 0)
		warnx("%s: not a bridge", VMNAT_BR);
	else if (net_if_sysctl("ipv6", VMNAT_BR, "disable_ipv6", "1\n",
	    1) != 0)
		warn("%s: IPv6 not off", VMNAT_BR);
	/*
	 * No MAC learned from a link-local destination's frame (a guest's
	 * forged source would take another's traffic), and LLDP's sent on
	 * through prerouting, the pins', not up to the host.
	 */
	else if (sys_put(VMNAT_SYS "/no_linklocal_learn", "1") != 0 ||
	    sys_put(VMNAT_SYS "/group_fwd_mask", VMNAT_FWD_MASK) != 0)
		warn("%s: link-local learning not off", VMNAT_BR);
	/* The pins before the bridge is up: no frame meets it bare. */
	else if (pin_lay() != 0)
		rc = -1;
	else if (nl_addr_set(rq, l.index, VMNAT_GW, VMNAT_BITS) != 0)
		warn("%s: no address", VMNAT_BR);
	else if (nl_link_up(rq, l.index, 1) != 0)
		warn("%s: not up", VMNAT_BR);
	else if (net_ip_forward(1) != 0)
		warn("IPv4 forwarding not on");
	else if (net_nat_bridge(VMNAT_BR, VMNAT_NET, VMNAT_MASK, VMNAT_GW,
	    resolv_dns, fwd, nfwd) != 0)
		warn("%s: NAT rules not laid", VMNAT_BR);
	else
		rc = 0;
	(void)close(rq);
	return (rc);
}

/* A message of nftables' group a deletion: a table, chain or rule gone. */
static int
nft_del(const struct nlmsghdr *h)
{
	int	t;

	if ((h->nlmsg_type >> 8) != NFNL_SUBSYS_NFTABLES)
		return (0);
	t = h->nlmsg_type & 0xff;
	return (t == NFT_MSG_DELTABLE || t == NFT_MSG_DELCHAIN ||
	    t == NFT_MSG_DELRULE || t == NFT_MSG_DESTROYTABLE ||
	    t == NFT_MSG_DESTROYCHAIN || t == NFT_MSG_DESTROYRULE);
}

/*
 * nftables' change group, joined: its fd, or -1 said.  Joined before the
 * first lay, so no flush after it goes unheard.
 */
static int
nft_watch(void)
{
	struct sockaddr_nl	sa;
	int			fd, g = NFNLGRP_NFTABLES;

	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_NETFILTER)) == -1 ||
	    bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &g,
	    sizeof(g)) != 0) {
		warn("nftables' events");
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The conntrack entries opened from outside into the subnet while the
 * rules were gone, flushed: the drop holds a new flow only.  0, -1 said.
 */
static int
vmnat_ct(void)
{
	if (net_nat_ct_flush_in(VMNAT_NET, VMNAT_MASK) >= 0)
		return (0);
	warn("%s: flows in not flushed", VMNAT_BR);
	return (-1);
}

/*
 * After a deletion heard, or events lost: the rules looked for once, and
 * laid again when not all there.  Our own lay's flushes are events too,
 * and find the rules there.  Said the first time, then at the 2nd, 4th,
 * 8th ... time with the count: Void's nftables on with no conf flushes
 * the ruleset each second, and the log is not to fill.  0; -1 said when
 * the rules are not read or not laid, or the flows in not flushed.
 */
static int
vmnat_heal(void)
{
	static unsigned long	laid;
	int			r, p;

	if ((r = net_nat_bridge_laid(resolv_dns, nfwd)) < 0 ||
	    (p = pin_laid()) < 0) {
		warn("%s: rules not read", VMNAT_BR);
		return (-1);
	}
	if (r == 1 && p == 1)
		return (0);
	if (net_nat_bridge(VMNAT_BR, VMNAT_NET, VMNAT_MASK, VMNAT_GW,
	    resolv_dns, fwd, nfwd) != 0) {
		warn("%s: NAT rules not laid again", VMNAT_BR);
		return (-1);
	}
	if (pin_lay() != 0)
		return (-1);
	if (vmnat_ct() != 0)
		return (-1);
	if (++laid == 1)
		printf("%s: rules flushed, laid again\n", VMNAT_BR);
	else if ((laid & (laid - 1)) == 0)
		printf("%s: rules flushed, laid again: %lu times\n",
		    VMNAT_BR, laid);
	(void)fflush(stdout);
	return (0);
}

/*
 * nftables' events on fd, read till none is left: 1 when one is a
 * deletion or some were lost (ENOBUFS), 0 when none.  Exits on a socket
 * closed or broken.
 */
static int
nft_events(int fd)
{
	static uint8_t		 buf[65536];
	struct nlmsghdr		*h;
	ssize_t			 n;
	int			 len, del = 0;

	while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
		len = (int)n;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len))
			del |= nft_del(h);
	}
	if (n == -1 && errno == ENOBUFS)
		return (1);	/* overran: what changed is lost */
	if (n == 0)
		errx(1, "nftables' events: closed");
	if (errno != EAGAIN && errno != EINTR)
		err(1, "nftables' events");
	return (del);
}

/*
 * The HUP, as a signalfd's read, its fd in hup: the forwards and pins
 * read and laid again.  0, or -1 said (not laid: the run ends, runit's again).
 */
static int
fwd_hup(int hup)
{
	struct signalfd_siginfo	si;

	while (read(hup, &si, sizeof(si)) == (ssize_t)sizeof(si))
		;
	fwd_read();
	if (net_nat_bridge_fwd(VMNAT_BR, VMNAT_NET, VMNAT_MASK, fwd,
	    nfwd) != 0) {
		warn("%s: forwards not laid", VMNAT_BR);
		return (-1);
	}
	return (pin_lay() != 0 ? -1 : fwd_ct());
}

int
cmd_vmnat(int argc, char **argv)
{
	struct pollfd	pfd[3];
	sigset_t	set;
	long long	now;
	int		fd, hup;

	(void)argv;
	if (argc != 1) {
		fprintf(stderr, "usage: swmtool vmnat\n");
		return (2);
	}
	/* Watched before the first read, so no change after it goes unheard. */
	if (net_dns_hostw_open(&resolv) != 0)
		warn("/etc/resolv.conf not watched; the guests' resolver read "
		    "once");
	resolv_dns = resolv_pick();
	/* HUP held from here: one sent during the lay is read after it. */
	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0 ||
	    (hup = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC)) == -1)
		err(1, "SIGHUP");
	fwd_read();
	if ((fd = nft_watch()) < 0 || vmnat_lay() != 0 || vmnat_ct() != 0 ||
	    fwd_ct() != 0) {
		(void)sleep(VMNAT_RETRY_S);
		return (1);
	}
	printf("%s: %u.%u.%u.%u/%d, NAT\n", VMNAT_BR, VMNAT_GW >> 24,
	    (VMNAT_GW >> 16) & 0xff, (VMNAT_GW >> 8) & 0xff, VMNAT_GW & 0xff,
	    VMNAT_BITS);
	resolv_say();
	pfd[0].fd = fd;
	pfd[0].events = POLLIN;
	pfd[1].fd = resolv.fd;		/* -1: poll ignores it */
	pfd[1].events = POLLIN;
	pfd[2].fd = hup;
	pfd[2].events = POLLIN;
	for (;;) {
		pfd[0].revents = pfd[1].revents = pfd[2].revents = 0;
		/* No timer but a read due: a wait on events alone. */
		now = sv_now_ms();
		if (poll(pfd, 3, resolv_due == 0 ? -1 : resolv_due <= now ?
		    0 : (int)(resolv_due - now)) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		if (pfd[1].revents != 0 && net_dns_hostw_event(&resolv))
			resolv_due = sv_now_ms() + NET_DNS_HOSTW_SETTLE_MS;
		/* Not written or not healed: the run ends, runit's again. */
		if ((pfd[2].revents != 0 && fwd_hup(hup) != 0) ||
		    (resolv_due != 0 && sv_now_ms() >= resolv_due &&
		    resolv_read() != 0) ||
		    (pfd[0].revents != 0 && nft_events(fd) &&
		    vmnat_heal() != 0)) {
			(void)sleep(VMNAT_RETRY_S);
			return (1);
		}
	}
}
