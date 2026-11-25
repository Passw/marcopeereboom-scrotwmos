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
 * swmtool vmnat -- byol's bridges for its headless guests, vm_brs
 * (vm.h: vmfull0, vmguest0, vmisolated0), the runit service of its own
 * (byol_vmnat, fill.c): each bridge made when missing, its MAC 02:00
 * and the gateway's address; IPv6 off on it; its gw/VM_BR_BITS its
 * address; up; IPv4 forwarding on; then the rules, net_nat_bridge's:
 * a full or guest subnet masqueraded out any other device, a guest
 * one's never to the LAN, an isolated one's never forwarded at all,
 * nothing from outside opening a flow in, no IPv6 through any, a full
 * or guest bridge's DNS to its gateway sent on to the host's resolver.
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
 * the gateway its resolver.  A VM's run step makes its taps, as root,
 * by their names (net_tap_vm_name), ports of vm_brs' or lan0, and hands
 * qemu their fds: each pinned by its name.  The fd's holder may set its
 * tap's MAC (SIOCSIFHWADDR on the fd): the bridge would then send it
 * the frames for that MAC, another guest's or the router's.  vmnat
 * watches rtnetlink's links (tap_sweep) and deletes such a tap; the
 * pins' way out (pin-fwd, pin-out) drops those frames meanwhile.
 *
 * A user's containers (doc/design-byol-containers.md, "Rootless", "The
 * network"): vmnat lays their NICs, on CT_NAT_SOCK, the place helper's
 * socket rules (ct_helper_take: the peer's uid against the records, a
 * child per connection, its deadline, the per-uid limits).  A request
 * asks; vmnat names: the MACs and the bridges' addresses from the pool
 * root's guests share (vm_text_read's third directory, the records in
 * CT_NAT_DIR), lan0 from root's grant (ct allow -l), the forwards on
 * the granted ports alone, never a port a root guest's YAML holds (read
 * first).  The pairs into the namespace whose fd the user's run sends
 * (nat_ns_ok), the ports CT_VETH_USER's, each pinned to its record on
 * every bridge; lan0: dhcp's keeper, ct_run.c's, in its own cgroup.
 * Its lease is learned here, on the host's side (nat_snoop): a DHCPACK
 * the bridge sends out the container's port, never what the user's own
 * namespace hears; pinned while it holds.
 * The snoop's socket is open only while such a port is pinned, and
 * reads VMNAT_SNOOP_MAX frames a wake.
 * A change re-lays the forwards and pins at most once a second.
 * A lay that fails takes the bridges down before the run ends: no
 * guest's frame crosses one without its rules.
 */

#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/nsfs.h>
#include <linux/rtnetlink.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libsession/beneath.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/net_dns.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/sysfs.h"
#include "ct.h"		/* CT_VETH_PREFIX, CT_NAT_SOCK */
#include "vm.h"
#include "sv.h"

#define VMNAT_LOG	"vmnat"	/* its lines' word, every bridge's */
#define VMNAT_RETRY_S	60	/* a failed lay, the run ended this late */
#define VMNAT_FWD_MASK	"0x4000"	/* 01:80:c2:00:00:0e, LLDP, forwarded */
#define VMNAT_SNOOP_MAX	64	/* the snoop's frames a wake */
#define VMNAT_ADDR_SET	3	/* addr_assign_type's NET_ADDR_SET */

/*
 * The guests' resolver, their gateway's 53 sent on to the host's
 * (net_nat_bridge_dns): /etc/resolv.conf's first server a guest can
 * reach, as a byol monitor picks its nat clients' (net_dns_host_pick),
 * read again NET_DNS_HOSTW_SETTLE_MS after the file's last change
 * (net_dns_hostw, inotify), so a new lease or network's resolver serves
 * the running guests; one in the bridges' block is refused.  None -- no file, a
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

/*
 * The guests pinned (vm_pins): a VM's NICs, on each bridge of vm_brs at
 * most one each of its addresses, on lan0 as many, and root's
 * containers', twice VMNAT_PINS; a user's containers' lan0 NICs
 * (nat_lan_pins) after them, VMNAT_PINS more.
 */
#define VMNAT_PINS	(VM_BRS * (~VM_BR_MASK + 1))
static struct net_nat_pin	pin[3 * VMNAT_PINS];
static size_t			npin;

/* A HUP's lay, at most once a second: due (ms; 0 none), the last one. */
#define VMNAT_LAY_MS	1000
static long long		lay_due, lay_last;

/*
 * A user's containers' socket's: its book (ct_user.c), the ct user (the
 * keepers' ids), and a connection's
 * whole time, its lay's too (vm_lock waits behind a root create's).
 */
#define VMNAT_CONN_S	60
static struct ct_book	nat_book;
static uid_t		nat_ct_uid = (uid_t)-1;
static gid_t		nat_ct_gid;
static char		keep_cg[PATH_MAX];	/* a keeper's: its run's */
static pid_t		nat_main;		/* vmnat's, the HUP's */

/*
 * The user's lan0: dhcp ports nat_lan_pins pinned, whose leases the
 * snoop learns: the port, its MAC, whose; and the soonest lease's end
 * (ms, sv_now_ms's; 0 none), a lay due then.
 */
struct nat_lan {
	char	port[IFNAMSIZ];
	uint8_t	mac[VM_MAC_LEN];
	char	user[VM_USER_MAX + 1];
	char	name[VM_NAME_MAX + 1];
};
static struct nat_lan	nat_lans[VMNAT_PINS];
static size_t		nnat_lans;
static long long	lease_due;

static size_t	nat_lan_pins(struct net_nat_pin *, size_t, size_t);
static void	nat_prune(void);
static int	nat_lan_ok(const struct vm_map *, const struct ct_record *);

/* Why a refused server is no guest's resolver, for the log. */
static const char *
resolv_refused_why(uint32_t a)
{
	const char	*why;

	if ((a & VM_BR_BLOCK_MASK) == VM_BR_BLOCK)
		return ("on a guests' bridge, its replies not sent back");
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
		    "%u.%u.%u.%u, the host's", VMNAT_LOG, a >> 24,
		    (a >> 16) & 0xff, (a >> 8) & 0xff, a & 0xff);
	else if (resolv_refused != 0)
		(void)snprintf(line, sizeof(line), "%s: no DNS: the host has "
		    "no resolver a guest can use: refused %u.%u.%u.%u, %s",
		    VMNAT_LOG, a >> 24, (a >> 16) & 0xff, (a >> 8) & 0xff,
		    a & 0xff, resolv_refused_why(a));
	else
		(void)snprintf(line, sizeof(line), "%s: no DNS: the host has "
		    "no resolver a guest can use: %s", VMNAT_LOG, resolv_why);
	if (strcmp(line, said) == 0)
		return;
	(void)strlcpy(said, line, sizeof(said));
	printf("%s\n", line);
	(void)fflush(stdout);
}

/*
 * The host's resolver now, one in the bridges' block refused; 0, none, and
 * resolv_refused and resolv_why say why.
 */
static uint32_t
resolv_pick(void)
{
	net_dns_hostw_follow(&resolv);
	return (net_dns_host_pick(VM_BR_BLOCK, VM_BR_BLOCK_MASK,
	    &resolv_refused, resolv_why, sizeof(resolv_why)));
}

/*
 * net_dns_serve's apply: bridge-dns alone, for dns; then each full or
 * guest bridge's DNS flows to its gateway flushed, so a guest's next
 * query, from a port it used, is the new resolver's.  0, -1 said.
 */
static int
resolv_apply(uint32_t dns, void *arg)
{
	size_t	i;

	(void)arg;
	if (net_nat_bridge_dns(vm_brs, VM_BRS, dns) != 0) {
		warn("%s: the guests' resolver not written", VMNAT_LOG);
		return (-1);
	}
	for (i = 0; i < VM_BRS; i++)
		if (NET_NAT_BR_OUT(&vm_brs[i]) &&
		    net_nat_ct_flush_dns(vm_brs[i].net, vm_brs[i].mask,
		    vm_brs[i].gw) < 0) {
			warn("%s: the guests' DNS flows not flushed",
			    vm_brs[i].name);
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
	nat_prune();
	if (vm_text_read(&t, 1) != 0)
		warnx("%s: forwards and pins not read; none laid", VMNAT_LOG);
	else {
		k = vm_fwds(&t, n, VM_FWD_MAX);
		npin = vm_pins(&t, pin, 2 * VMNAT_PINS);
		npin += nat_lan_pins(pin, npin, sizeof(pin) / sizeof(pin[0]));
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
	printf("%s: %zu forward%s\n", VMNAT_LOG, nfwd, nfwd == 1 ? "" : "s");
	printf("%s: %zu guest%s pinned\n", VMNAT_LOG, npin, npin == 1 ? "" :
	    "s");
	(void)fflush(stdout);
}

/* The pins laid, as fwd_read read them.  0, or -1 said. */
static int
pin_lay(void)
{
	if (net_nat_bridge_pin(vm_brs, VM_BRS, "lan0", CT_VETH_PREFIX,
	    CT_VETH_USER, NET_VM_TAP_PREFIX, pin, npin) == 0)
		return (0);
	warn("%s: pins not laid", VMNAT_LOG);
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
		warn("%s: the forwards' flows not flushed", VMNAT_LOG);
		return (-1);
	}
	if (n > 0) {
		printf("%s: %d flow%s of the forwards flushed\n", VMNAT_LOG, n,
		    n == 1 ? "" : "s");
		(void)fflush(stdout);
	}
	return (0);
}

/*
 * net_nat_bridge's rules, then the forwards'; a guest bridge shut, the
 * host's subnets past the rules' room, said.  0, or -1 said.
 */
static int
rules_lay(void)
{
	size_t	i;
	int	r;

	if ((r = net_nat_bridge(vm_brs, VM_BRS, resolv_dns)) < 0) {
		warn("%s: NAT rules not laid", VMNAT_LOG);
		return (-1);
	}
	for (i = 0; r == 1 && i < VM_BRS; i++)
		if (vm_brs[i].reach == NET_NAT_BR_GUEST)
			printf("%s: the host on past %d subnets outside the "
			    "private ranges: its guests reach nothing but "
			    "their resolver till fewer\n", vm_brs[i].name,
			    NET_NAT_BR_LANS);
	(void)fflush(stdout);
	if (net_nat_bridge_fwd(vm_brs, VM_BRS, fwd, nfwd) != 0) {
		warn("%s: forwards not laid", VMNAT_LOG);
		return (-1);
	}
	return (0);
}

/*
 * Every bridge of vm_brs up, or down so nothing crosses one without its
 * rules, with say each said; one not made, nothing crosses.  0, or -1
 * said.
 */
static int
brs_up(int up, int say)
{
	struct nl_link	l;
	size_t		i;
	int		rq, rc = 0;

	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		return (-1);
	}
	for (i = 0; i < VM_BRS; i++) {
		if (nl_link_get(vm_brs[i].name, 0, &l) != 0)
			continue;
		if (nl_link_up(rq, l.index, up) != 0) {
			warn("%s: not %s", vm_brs[i].name, up ? "up" : "down");
			rc = -1;
		} else if (!up && say)
			printf("%s: down till the rules are laid\n",
			    vm_brs[i].name);
	}
	(void)close(rq);
	(void)fflush(stdout);
	return (rc);
}

/*
 * A lay failed: every bridge down (brs_up), then the run's end
 * VMNAT_RETRY_S on (runit's again, which lays them and brings them
 * up).  1.
 */
static int
vmnat_fail(void)
{
	(void)brs_up(0, 1);
	(void)sleep(VMNAT_RETRY_S);
	return (1);
}

/*
 * The bridge b over rq, made when missing, as vmnat_lay says, but up:
 * its index into *index.  0, or -1 said.
 */
static int
br_lay(int rq, const struct net_nat_br *b, int *index)
{
	struct nl_link	l;
	struct stat	sb;
	char		sys[PATH_MAX], p[PATH_MAX + 32];
	uint8_t		mac[NL_LINK_MAC] = { 0x02, 0x00,
	    (b->gw >> 24) & 0xff, (b->gw >> 16) & 0xff,
	    (b->gw >> 8) & 0xff, b->gw & 0xff };

	(void)snprintf(sys, sizeof(sys), "/sys/class/net/%s/bridge", b->name);
	if (nl_link_get(b->name, 0, &l) != 0 &&
	    (nl_link_bridge(rq, b->name, mac) != 0 ||
	    nl_link_get(b->name, 0, &l) != 0)) {
		warn("%s: not made", b->name);
		return (-1);
	}
	if (stat(sys, &sb) != 0) {
		warnx("%s: not a bridge", b->name);
		return (-1);
	}
	if (net_if_sysctl("ipv6", b->name, "disable_ipv6", "1\n", 1) != 0) {
		warn("%s: IPv6 not off", b->name);
		return (-1);
	}
	/*
	 * No MAC learned from a link-local destination's frame (a guest's
	 * forged source would take another's traffic), and LLDP's sent on
	 * through prerouting, the pins', not up to the host.
	 */
	(void)snprintf(p, sizeof(p), "%s/no_linklocal_learn", sys);
	if (sys_put(p, "1") != 0) {
		warn("%s: link-local learning not off", b->name);
		return (-1);
	}
	(void)snprintf(p, sizeof(p), "%s/group_fwd_mask", sys);
	if (sys_put(p, VMNAT_FWD_MASK) != 0) {
		warn("%s: group_fwd_mask not " VMNAT_FWD_MASK, b->name);
		return (-1);
	}
	*index = l.index;
	return (0);
}

/*
 * The bridges vmnat made that vm_brs names no more (a box's vmnat0 from
 * before them, up till the reboot that follows an update): each bridge
 * whose own MAC is br_lay's mark, 02:00 and an address of VM_BR_BLOCK,
 * and whose name is none of vm_brs', deleted over rq, else down; its
 * ports, the guests' taps and veths, off it till they start again.  No
 * guest is left on a bridge with no pins and no rules.  0, or -1 said.
 */
static int
br_old_gone(int rq)
{
	struct dirent	*e;
	struct nl_link	 l;
	struct stat	 sb;
	DIR		*d;
	char		 sys[PATH_MAX];
	uint32_t	 a;
	int		 rc = 0;

	if ((d = opendir("/sys/class/net")) == NULL) {
		warn("/sys/class/net");
		return (-1);
	}
	while ((e = readdir(d)) != NULL) {
		(void)snprintf(sys, sizeof(sys), "/sys/class/net/%s/bridge",
		    e->d_name);
		if (e->d_name[0] == '.' || vm_br_named(e->d_name) != NULL ||
		    stat(sys, &sb) != 0 || nl_link_get(e->d_name, 0, &l) != 0)
			continue;
		a = (uint32_t)l.own[2] << 24 | (uint32_t)l.own[3] << 16 |
		    (uint32_t)l.own[4] << 8 | l.own[5];
		if (l.own[0] != 0x02 || l.own[1] != 0x00 ||
		    (a & VM_BR_BLOCK_MASK) != VM_BR_BLOCK)
			continue;
		if (nl_link_del(rq, l.name) == 0)
			printf("%s: vmnat's, none of its bridges now: deleted, "
			    "its guests off it\n", l.name);
		else if (nl_link_up(rq, l.index, 0) == 0)
			printf("%s: vmnat's, none of its bridges now: down\n",
			    l.name);
		else {
			warn("%s: vmnat's, none of its bridges now: up still",
			    l.name);
			rc = -1;
		}
	}
	(void)closedir(d);
	(void)fflush(stdout);
	return (rc);
}

/*
 * The bridges vmnat no longer names gone (br_old_gone), then vm_brs,
 * their addresses, forwarding and the rules (above).  0, -1 said.
 */
static int
vmnat_lay(void)
{
	int	idx[VM_BRS], rq, i, rc = -1;

	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		return (-1);
	}
	if (br_old_gone(rq) != 0)
		goto out;
	for (i = 0; i < VM_BRS; i++)
		if (br_lay(rq, &vm_brs[i], &idx[i]) != 0)
			goto out;
	/*
	 * The pins and the rules before a bridge is up, and forwarding
	 * after them: no frame meets one bare.
	 */
	if (pin_lay() != 0)
		goto out;
	for (i = 0; i < VM_BRS; i++)
		if (nl_addr_set(rq, idx[i], vm_brs[i].gw, VM_BR_BITS) != 0) {
			warn("%s: no address", vm_brs[i].name);
			goto out;
		}
	if (rules_lay() != 0)
		goto out;
	if (net_ip_forward(1) != 0) {
		warn("IPv4 forwarding not on");
		goto out;
	}
	for (i = 0; i < VM_BRS; i++)
		if (nl_link_up(rq, idx[i], 1) != 0) {
			warn("%s: not up", vm_brs[i].name);
			goto out;
		}
	rc = 0;
out:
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
 * The conntrack entries opened from outside into each bridge's subnet,
 * and from a guest bridge's to its LAN (net_nat_ct_flush_lan), while the
 * rules were gone or before a subnet was the host's, flushed: the drops
 * hold a new flow only.  0, -1 said.
 */
static int
vmnat_ct(void)
{
	size_t	i;

	for (i = 0; i < VM_BRS; i++) {
		if (net_nat_ct_flush_in(vm_brs[i].net, vm_brs[i].mask) < 0) {
			warn("%s: flows in not flushed", vm_brs[i].name);
			return (-1);
		}
		if (vm_brs[i].reach == NET_NAT_BR_GUEST &&
		    net_nat_ct_flush_lan(vm_brs[i].net, vm_brs[i].mask) < 0) {
			warn("%s: flows to the LAN not flushed",
			    vm_brs[i].name);
			return (-1);
		}
	}
	return (0);
}

/*
 * After a deletion heard, or events lost: the rules looked for once, and
 * laid again when not all there, the bridges down meanwhile.  Our own lay's flushes are events too,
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
		warn("%s: rules not read", VMNAT_LOG);
		return (-1);
	}
	if (r == 1 && p == 1)
		return (0);
	/* Down while the rules are laid again: none crosses a bare one. */
	if (brs_up(0, 0) != 0 || rules_lay() != 0 || pin_lay() != 0 ||
	    vmnat_ct() != 0 || brs_up(1, 0) != 0)
		return (-1);
	if (++laid == 1)
		printf("%s: rules flushed, laid again\n", VMNAT_LOG);
	else if ((laid & (laid - 1)) == 0)
		printf("%s: rules flushed, laid again: %lu times\n",
		    VMNAT_LOG, laid);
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

/* A record's path, or its lease's (ext), user's name's, into b. */
static void
nat_path(char *b, size_t n, const char *user, const char *name,
    const char *ext)
{
	(void)snprintf(b, n, CT_NAT_DIR "/%s/%s%s", user, name, ext);
}

/*
 * top/<user>/, made when missing, and top, root's: top 0711, listed by
 * no user; <user>/ 0750, its group the user's own (useradd's group of
 * the user's name, no members, no other account's primary group, not
 * gid 0), so their own ct list -v reads their record and lease and no
 * other user's, and they write none.  A user with no group of their
 * own, or no account now: 0700, root's alone.  0, or -1 (errno).
 */
static int
nat_user_dir(const char *top, const char *user)
{
	struct passwd	*pw;
	struct group	*gr;
	gid_t		 gid = 0;
	int		 t, u = -1, rc = -1;

	if ((pw = getpwnam(user)) != NULL && pw->pw_gid != 0 &&
	    (gr = getgrgid(pw->pw_gid)) != NULL &&
	    strcmp(gr->gr_name, user) == 0 && gr->gr_mem[0] == NULL)
		gid = pw->pw_gid;
	setpwent();
	while (gid != 0 && (pw = getpwent()) != NULL)
		if (pw->pw_gid == gid && strcmp(pw->pw_name, user) != 0)
			gid = 0;
	endpwent();
	if ((mkdir(top, 0711) != 0 && errno != EEXIST) || (t = open(top,
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (fchown(t, 0, 0) == 0 && fchmod(t, 0711) == 0 &&
	    (mkdirat(t, user, 0700) == 0 || errno == EEXIST) &&
	    (u = openat(t, user, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) >= 0 && fchown(u, 0, gid) == 0 &&
	    fchmod(u, gid != 0 ? 0750 : 0700) == 0)
		rc = 0;
	if (u >= 0)
		(void)close(u);
	(void)close(t);
	return (rc);
}

/* A peer let in: a user's with a record. */
static int
nat_known(uid_t uid)
{
	return (ct_user_known(uid));
}

/* user's container name, its root roots/<name> root's place's: 1 or 0. */
static int
nat_ct_there(const char *user, const char *name)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), CT_USERS "/%s.yaml", user);
	if (lstat(p, &sb) != 0 || !S_ISREG(sb.st_mode))
		return (0);
	(void)snprintf(p, sizeof(p), CT_USERS "/%s/roots/%s", user, name);
	return (lstat(p, &sb) == 0 && S_ISDIR(sb.st_mode));
}

/* A record: whose, which container. */
struct nat_rec {
	char	user[VM_USER_MAX + 1];
	char	name[VM_NAME_MAX + 1];
};

/*
 * Every record (CT_NAT_DIR/<user>/<name>.yaml), sorted, into *r
 * (free(3)): how many, or -1 said.
 */
static int
nat_recs(struct nat_rec **r)
{
	struct sv_kind	 k;
	struct vm_name	*u, *nm;
	struct nat_rec	*x;
	char		 dir[PATH_MAX];
	int		 nu, n, i, j, got = 0;

	*r = NULL;
	if ((nu = ct_nat_users(CT_NAT_DIR, &u)) < 0)
		return (-1);
	for (i = 0; i < nu; i++) {
		ct_nat_kind(&k, dir, sizeof(dir), u[i].s);
		if ((n = sv_scan(&k, &nm)) <= 0)
			continue;
		if ((x = reallocarray(*r, (size_t)(got + n), sizeof(**r))) ==
		    NULL) {
			warn("reallocarray");
			free(nm);
			break;
		}
		*r = x;
		for (j = 0; j < n; j++, got++) {
			(void)strlcpy(x[got].user, u[i].s, sizeof(x[got].user));
			(void)strlcpy(x[got].name, nm[j].s,
			    sizeof(x[got].name));
		}
		free(nm);
	}
	free(u);
	return (got);
}

/* The record at path into m (merged, 1), none there (0), or -1 said. */
static int
nat_map_read(const char *path, struct vm_map *m)
{
	char	why[512], *b;
	size_t	n;
	int	rc;

	if ((rc = vm_file_read(path, VM_CONF_MAX, &b, &n)) != 0)
		return (rc == 1 ? 0 : -1);
	rc = vm_map_merge(m, path, b, n, CT_VERSION, why, sizeof(why));
	if (rc != 0)
		warnx("%s", why);
	free(b);
	return (rc == 0 ? 1 : -1);
}

/* m (path's) parsed as ct's YAML into c, its NICs a user's.  0, -1 said. */
static int
nat_conf(const char *path, const struct vm_map *m, struct ct_conf *c)
{
	char	why[512], *s;
	size_t	i;
	int	rc;

	if ((s = vm_map_yaml(m, NULL)) == NULL) {
		warn("%s", path);
		return (-1);
	}
	rc = ct_conf_parse(path, s, strlen(s), c, why, sizeof(why));
	free(s);
	if (rc != 0) {
		warnx("%s", why);
		return (-1);
	}
	for (i = 0; i < c->nnic; i++)
		c->nic[i].user = 1;
	return (0);
}

/* lan0's static address a held by another record of user's than name's? */
static int
nat_lan_held(const char *user, const char *name, uint32_t a)
{
	struct nat_rec	*r;
	struct vm_map	 m;
	struct ct_lan	 l;
	struct vm_opt	*o;
	char		 p[PATH_MAX];
	int		 k, i, held = 0;

	if ((k = nat_recs(&r)) <= 0)
		return (k < 0);
	for (i = 0; i < k && !held; i++) {
		if (strcmp(r[i].user, user) != 0 ||
		    strcmp(r[i].name, name) == 0)
			continue;
		memset(&m, 0, sizeof(m));
		nat_path(p, sizeof(p), r[i].user, r[i].name, ".yaml");
		if (nat_map_read(p, &m) == 1 &&
		    (o = vm_map_get(&m, "lan0")) != NULL && o->n == 1 &&
		    o->v[0] != NULL && ct_lan_parse(o->v[0], &l) == NULL &&
		    !l.dhcp && l.addr == a)
			held = 1;
		vm_map_free(&m);
	}
	free(r);
	return (held);
}

/*
 * q's forwards onto m (VM_FWD_KEY's, none: the key gone): each on a port
 * rec grants, none on a host port a guest of t holds but this record
 * (its forwards' address self), the box's VM_FWD_MAX at most.  NULL, or
 * why.
 */
static const char *
nat_fwds(const struct ct_nat_req *q, const struct ct_record *rec,
    struct vm_text *t, uint32_t self, struct vm_map *m)
{
	struct net_nat_fwd	f[VM_FWD_MAX], x;
	char			s[32];
	size_t			i, j, n, others = 0;

	n = vm_fwds(t, f, VM_FWD_MAX);
	for (j = 0; j < n; j++)
		others += f[j].addr != self;
	if (others + q->nfwd > VM_FWD_MAX)
		return ("the box's forwards are all taken");
	vm_map_del(m, VM_FWD_KEY);
	for (i = 0; i < q->nfwd; i++) {
		if (!ct_granted(rec, q->fwd[i].host))
			return ("a forward on a port root did not grant "
			    "(ct allow -f)");
		memset(&x, 0, sizeof(x));
		x.proto = q->fwd[i].proto;
		x.host = q->fwd[i].host;
		for (j = 0; j < n; j++)
			if (f[j].addr != self && vm_fwd_same(&f[j], &x))
				return ("a forward's host port is another "
				    "guest's");
		(void)snprintf(s, sizeof(s), "%s:%u:%u", x.proto ==
		    IPPROTO_TCP ? "tcp" : "udp", x.host, q->fwd[i].guest);
		if (vm_map_add(m, VM_FWD_KEY, s) != 0)
			return ("no memory");
		vm_map_get(m, VM_FWD_KEY)->list = 1;
	}
	return (NULL);
}

/* A request's NIC code c's bridge (ct_nat_req_ok's: one of them). */
static const char *
nat_br(uint8_t c)
{
	return (c == CT_NAT_LAN ? "lan0" : vm_brs[c - CT_NAT_BR].name);
}

/*
 * The NICs q asks for into m, a record new or as it was (old: m's own
 * net, mac and bridge addresses kept when its NICs are q's): the MACs
 * (vm_mac_new) and each bridge's address (vm_br_take) from t's pool,
 * every guest's and record's; lan0 a grant of rec's, dhcp, or a static
 * address no other record of user's holds, the one m had first.  NULL,
 * or why.
 */
static const char *
nat_nics_of(const struct ct_nat_req *q, const struct ct_record *rec,
    const char *user, struct vm_text *t, struct vm_map *m)
{
	const struct vm_opt		*o;
	struct ct_lan			 l;
	char				 mac[VM_MAC_STR], seed[VM_NAME_MAX +
	    VM_USER_MAX + 2], a[INET_ADDRSTRLEN], ls[CT_LAN_STR];
	uint32_t			 had = 0;
	size_t				 i, k, nn = 0;
	int				 same;

	for (i = 0; i < CT_NICS_MAX && q->nic[i] != CT_NAT_NONE; i++)
		nn++;
	o = vm_map_get(m, "net");
	same = o != NULL && o->n == nn;
	for (i = 0; same && i < nn; i++)
		same = o->v[i] != NULL && strcmp(o->v[i], nat_br(q->nic[i])) ==
		    0;
	if ((o = vm_map_get(m, "lan0")) != NULL && o->n == 1 &&
	    o->v[0] != NULL && ct_lan_parse(o->v[0], &l) == NULL && !l.dhcp)
		had = l.addr;
	if (!same) {
		vm_map_del(m, "net");
		vm_map_del(m, "mac");
		vm_br_keys_del(m);
		(void)snprintf(seed, sizeof(seed), "%s.%s", user, q->name);
		for (i = 0; i < nn; i++) {
			if (vm_mac_new(t, seed, mac) != 0)
				return ("no MAC free");
			if (vm_map_add(m, "net", nat_br(q->nic[i])) != 0 ||
			    vm_map_add(m, "mac", mac) != 0)
				return ("no memory");
			vm_map_get(m, "net")->list = 1;
			vm_map_get(m, "mac")->list = 1;
			if (q->nic[i] >= CT_NAT_BR &&
			    vm_br_take(m, &vm_brs[q->nic[i] - CT_NAT_BR], t, a,
			    sizeof(a)) != 0)
				return ("a bridge's address: none free");
		}
	}
	vm_map_del(m, "lan0");
	for (i = 0; i < nn && q->nic[i] != CT_NAT_LAN; i++)
		continue;
	if (i == nn)
		return (NULL);
	/* lan0: dhcp asked; else a static grant, m's own first. */
	for (k = 0; k < rec->nlan; k++)
		if (q->dhcp ? rec->lan[k].dhcp : !rec->lan[k].dhcp &&
		    rec->lan[k].addr == had)
			break;
	for (i = 0; !q->dhcp && k == rec->nlan && i < rec->nlan; i++)
		if (!rec->lan[i].dhcp &&
		    !nat_lan_held(user, q->name, rec->lan[i].addr))
			k = i;
	if (k == rec->nlan)
		return (q->dhcp ? "lan0: dhcp: root did not grant it (ct "
		    "allow -l dhcp)" : "lan0: no static address of root's "
		    "grants free (ct allow -l)");
	ct_lan_str(&rec->lan[k], ls, sizeof(ls));
	return (vm_map_add(m, "lan0", ls) != 0 ? "no memory" : NULL);
}

/*
 * user's record for q's container, laid under the guests' lock: with
 * nics (CT_NAT_NICS) its NICs too (nat_nics_of), a record made if none;
 * else its forwards alone, a record there (1 with none: the next start
 * lays them, q's forwards checked against rec's grants alone).  The
 * record written, parsed into c (nics).  0, 1, or -1 with why.
 */
static int
nat_lay(const struct ct_nat_req *q, const struct ct_record *rec,
    const char *user, int nics, struct ct_conf *c, const char **why)
{
	struct vm_text		 t;
	struct vm_map		 m = { NULL, 0 };
	char			 p[PATH_MAX], head[128];
	uint32_t		 self = 0;
	size_t			 i;
	int			 lk, had, rc = -1;

	*why = NULL;
	nat_path(p, sizeof(p), user, q->name, ".yaml");
	if ((lk = vm_lock()) < 0) {
		*why = "the guests' lock not taken";
		return (-1);
	}
	if (vm_text_load(&t) != 0) {
		*why = "the guests' YAMLs not read";
		(void)close(lk);
		return (-1);
	}
	if ((had = nat_map_read(p, &m)) < 0)
		*why = "its record not read";
	else if (!nics && !had) {
		for (i = 0; i < q->nfwd; i++)
			if (!ct_granted(rec, q->fwd[i].host))
				*why = "a forward on a port root did not "
				    "grant (ct allow -f)";
		rc = *why == NULL ? 1 : -1;
	} else if (nics && (*why = nat_nics_of(q, rec, user, &t, &m)) != NULL)
		;
	else if (q->nfwd > 0 && vm_fwd_addr_get(&m, &self) != 1)
		*why = VM_FWD_WHY;
	else if ((*why = nat_fwds(q, rec, &t, self, &m)) != NULL)
		;
	else {
		(void)snprintf(head, sizeof(head), "# swmtool vmnat: %s's %s\n",
		    user, q->name);
		if (nat_user_dir(CT_NAT_DIR, user) != 0 ||
		    vm_version_set(&m, CT_VERSION) != 0 ||
		    vm_yaml_write(p, &m, head) != 0)
			*why = "its record not written";
		else if (nics && nat_conf(p, &m, c) != 0)
			*why = "its record not read back";
		else
			rc = 0;
	}
	vm_map_free(&m);
	vm_text_free(&t);
	(void)close(lk);
	return (rc);
}

/* user's name's keeper, its cgroup's processes, killed.  Quiet. */
static void
nat_keep_kill(const char *user, const char *name)
{
	char	p[PATH_MAX];

	(void)snprintf(p, sizeof(p), CT_NAT_KEEP_CG "/%s.%s/cgroup.kill",
	    user, name);
	(void)sys_put(p, "1");
}

/*
 * lan0: dhcp's resolver file, CT_LEASE_RESOLV in the run's directory,
 * CT_USERS_RUN/<user>/<name>/ (the user's, uid's): root's, 0644, made
 * new beneath it by fd, no link followed; pid 1 binds it read-only on
 * /etc/resolv.conf.  Its fd (the keeper's, written in place), or -1.
 */
static int
nat_resolv(const char *user, uid_t uid, const char *name)
{
	struct stat	sb;
	int		r, u = -1, d = -1, fd = -1;

	if ((r = open(CT_USERS_RUN, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || (u = openat(r, user, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || fstat(u, &sb) != 0 ||
	    sb.st_uid != uid || (d = openat(u, name, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || fstat(d, &sb) != 0 ||
	    sb.st_uid != uid)
		goto out;
	(void)unlinkat(d, CT_LEASE_RESOLV, 0);
	if ((fd = openat(d, CT_LEASE_RESOLV, O_RDWR | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644)) >= 0 &&
	    (fchown(fd, 0, 0) != 0 || fchmod(fd, 0644) != 0)) {
		(void)close(fd);
		fd = -1;
	}
out:
	if (fd < 0)
		warn("%s/%s/%s/" CT_LEASE_RESOLV, CT_USERS_RUN, user, name);
	if (d >= 0)
		(void)close(d);
	if (u >= 0)
		(void)close(u);
	if (r >= 0)
		(void)close(r);
	return (fd);
}

/* A keeper's run there: its cgroup holds a process.  1 or 0. */
static int
nat_live(const struct ct_keep *k)
{
	(void)k;
	return (ct_cg_populated(keep_cg) == 1);
}

/*
 * lan0: dhcp's keeper for user's (uid's) name, c's NIC in ns: forked,
 * its own session, in CT_NAT_KEEP_CG/<user>.<name> (root's), the
 * resolver file laid (nat_resolv); then ct_keep as the ct user, its end
 * its run's cgroup's emptying (nat_live).  Its lease is not told here:
 * vmnat learns it on the host's side (nat_snoop).  The connection,
 * fd, not its.  0, or -1 said.
 */
static int
nat_keep_start(const char *user, uid_t uid, const char *name,
    const struct ct_conf *c, int ns, int fd)
{
	struct ct_keep	k;
	char		cg[PATH_MAX], p[PATH_MAX + 16], me[16];
	pid_t		pid;
	int		rfd;

	if (nat_ct_uid == (uid_t)-1) {
		warnx("%s: lan0: dhcp: no ct user for its keeper", name);
		return (-1);
	}
	(void)snprintf(cg, sizeof(cg), CT_NAT_KEEP_CG "/%s.%s", user, name);
	if (vm_id_free(NET_DHCP_UID, "the DHCP engine") != 0 ||
	    (mkdir(CT_NAT_KEEP_CG, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(cg, 0755) != 0 && errno != EEXIST)) {
		warn("%s", cg);
		return (-1);
	}
	if ((rfd = nat_resolv(user, uid, name)) < 0)
		return (-1);
	if ((pid = fork()) < 0) {
		warn("fork");
		(void)close(rfd);
		return (-1);
	}
	if (pid == 0) {
		(void)close(fd);
		(void)alarm(0);
		(void)setsid();
		(void)snprintf(p, sizeof(p), "%s/cgroup.procs", cg);
		(void)snprintf(me, sizeof(me), "%d", (int)getpid());
		(void)snprintf(keep_cg, sizeof(keep_cg), CT_USERS_CG
		    "/%lu/%s/ct", (unsigned long)uid, name);
		if (sys_put(p, me) != 0)
			_exit(1);
		memset(&k, 0, sizeof(k));
		k.name = name;
		k.user = user;
		(void)ct_lan_eth(c, k.eth);
		k.ns = ns;
		k.rfd = rfd;
		k.ack = -1;
		k.uid = nat_ct_uid;
		k.gid = nat_ct_gid;
		k.live = nat_live;
		ct_keep(&k);
	}
	(void)close(rfd);
	return (0);
}

/* ns a net namespace, its owner's user namespace uid's, not vmnat's. */
static const char *
nat_ns_ok(int ns, uid_t uid)
{
	struct stat	sb;
	uid_t		owner;
	int		u;

	if (ns < 0)
		return ("no net namespace sent");
	if (ioctl(ns, NS_GET_NSTYPE) != CLONE_NEWNET)
		return ("not a net namespace");
	if ((u = ioctl(ns, NS_GET_USERNS)) < 0)
		return ("its user namespace not read");
	if (ioctl(u, NS_GET_OWNER_UID, &owner) != 0 || owner != uid) {
		(void)close(u);
		return ("not the peer's");
	}
	(void)close(u);
	if (fstat(ns, &sb) != 0 || ct_net_mine(&sb) != 0)
		return ("vmnat's own");
	return (NULL);
}

/*
 * One request whole within CT_PLACE_DEADLINE_S, nothing past it, an fd
 * sent with it into *ns (none: -1; past one, all closed, refused).
 * NULL, or why.
 */
#define NAT_FDS		4	/* fds a request's buffer takes in, to close */
static const char *
nat_recv(int fd, struct ct_nat_req *q, int *ns)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(NAT_FDS * sizeof(int))];
	}			 cm;
	struct timeval		 tv = { CT_PLACE_DEADLINE_S, 0 };
	struct msghdr		 mh;
	struct cmsghdr		*c;
	struct iovec		 iov;
	ssize_t			 n;
	size_t			 i, k;
	int			 fds[NAT_FDS], nfd = 0;
	char			 extra;

	*ns = -1;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
		return ("not read");
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	iov.iov_base = q;
	iov.iov_len = sizeof(*q);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	n = recvmsg(fd, &mh, MSG_WAITALL | MSG_CMSG_CLOEXEC);
	/* Every fd sent taken, the first kept, any more closed, refused. */
	for (c = n > 0 ? CMSG_FIRSTHDR(&mh) : NULL; c != NULL;
	    c = CMSG_NXTHDR(&mh, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
			continue;
		k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (i = 0; i < k; i++) {
			if (nfd < NAT_FDS)
				memcpy(&fds[nfd], CMSG_DATA(c) + i *
				    sizeof(int), sizeof(int));
			nfd++;
		}
	}
	for (i = 1; i < (size_t)nfd && i < NAT_FDS; i++)
		(void)close(fds[i]);
	if (nfd > 1 || (mh.msg_flags & MSG_CTRUNC)) {
		if (nfd > 0)
			(void)close(fds[0]);
		return ("one fd at most");
	}
	if (nfd == 1)
		*ns = fds[0];
	if (n != (ssize_t)sizeof(*q))
		return ("a short or slow request");
	if (recv(fd, &extra, 1, MSG_DONTWAIT) > 0)
		return ("one request per connection");
	return (NULL);
}

/* a, lan0's gateway (/proc/net/route's default via lan0)?  1 or 0. */
static int
nat_lan_gw(uint32_t a)
{
	char		 l[256], ifn[32];
	unsigned int	 dst, gw;
	FILE		*f;
	int		 hit = 0;

	if ((f = fopen("/proc/net/route", "re")) == NULL)
		return (0);
	while (!hit && fgets(l, sizeof(l), f) != NULL)
		hit = sscanf(l, "%31s %x %x", ifn, &dst, &gw) == 3 &&
		    strcmp(ifn, "lan0") == 0 && dst == 0 && ntohl(gw) == a;
	(void)fclose(f);
	return (hit);
}

/* a, an address of the host's on lan0?  1 or 0. */
static int
nat_lan_mine(uint32_t a)
{
	struct ifaddrs	*ifa, *i;
	int		 hit = 0;

	if (getifaddrs(&ifa) != 0)
		return (0);
	for (i = ifa; i != NULL && !hit; i = i->ifa_next)
		hit = i->ifa_addr != NULL && i->ifa_addr->sa_family ==
		    AF_INET && strcmp(i->ifa_name, "lan0") == 0 &&
		    ntohl(((struct sockaddr_in *)(void *)i->ifa_addr)->
		    sin_addr.s_addr) == a;
	freeifaddrs(ifa);
	return (hit);
}

/* a, a static lan0 address root granted any user (ct allow -l)?  1, 0. */
static int
nat_lan_granted(uint32_t a)
{
	struct ct_record	 rec;
	struct dirent		*d;
	DIR			*dp;
	char			 u[VM_USER_MAX + 1];
	size_t			 i, n;
	int			 hit = 0;

	if ((dp = opendir(CT_USERS)) == NULL)
		return (0);
	while (!hit && (d = readdir(dp)) != NULL) {
		n = strlen(d->d_name);
		if (n <= 5 || n - 5 > VM_USER_MAX ||
		    strcmp(d->d_name + n - 5, ".yaml") != 0)
			continue;
		(void)snprintf(u, sizeof(u), "%.*s", (int)(n - 5), d->d_name);
		if (!ct_user_name_ok(u) || ct_record_read(u, &rec) != 0)
			continue;
		for (i = 0; i < rec.nlan; i++)
			hit |= !rec.lan[i].dhcp && rec.lan[i].addr == a;
	}
	(void)closedir(dp);
	return (hit);
}

/*
 * lan0: dhcp's lease for user's name, learned (nat_snoop): l, till exp
 * (time(3)'s; 0 l a NAK's, taken away).  Its record lan0: dhcp's and
 * root's grant dhcp still; one in the bridges' block, not lan0's rule
 * (ct_lan_ok), a static address root granted, the host's lan0 address
 * or its gateway refused.  Written root's in CT_NAT_RUN, 0644, its
 * directory the user's to read alone (nat_user_dir).  NULL, or why.
 */
static const char *
nat_leased(const char *user, const char *name, const struct ct_lan *l,
    time_t exp)
{
	struct ct_record	 rec;
	struct ct_conf		 c;
	struct vm_map		 m = { NULL, 0 };
	struct in_addr		 in;
	const char		*why;
	char			 p[PATH_MAX], t[PATH_MAX + 8], b[96];
	char			 a[INET_ADDRSTRLEN];
	size_t			 i;
	int			 fd, n, dhcp;

	nat_path(p, sizeof(p), user, name, ".yaml");
	memset(&c, 0, sizeof(c));
	dhcp = nat_map_read(p, &m) == 1 && nat_conf(p, &m, &c) == 0 &&
	    c.lan.dhcp && ct_record_read(user, &rec) == 0;
	ct_conf_free(&c);
	vm_map_free(&m);
	for (i = 0; dhcp && i < rec.nlan && !rec.lan[i].dhcp; i++)
		continue;
	if (!dhcp || i == rec.nlan)
		return ("no lan0: dhcp of root's grant");
	ct_nat_lease_path(p, sizeof(p), user, name);
	if (l->addr == 0)
		return (unlink(p) != 0 && errno != ENOENT ? "not taken away" :
		    NULL);
	if ((l->addr & VM_BR_BLOCK_MASK) == VM_BR_BLOCK)
		return ("a lease in the guests' bridges' block");
	if ((why = ct_lan_ok(l)) != NULL)
		return (why);
	if (nat_lan_granted(l->addr))
		return ("a lease of a static address root granted");
	if (nat_lan_mine(l->addr))
		return ("a lease of the host's lan0 address");
	if (nat_lan_gw(l->addr))
		return ("a lease of lan0's gateway");
	if (nat_user_dir(CT_NAT_RUN, user) != 0)
		return ("not written");
	in.s_addr = htonl(l->addr);
	(void)inet_ntop(AF_INET, &in, a, sizeof(a));
	n = snprintf(b, sizeof(b), "%s/%d %lld\n", a, l->bits,
	    (long long)exp);
	(void)snprintf(t, sizeof(t), "%s.new", p);
	(void)unlink(t);
	if ((fd = open(t, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0644)) < 0 || write(fd, b, (size_t)n) != n ||
	    close(fd) != 0 || rename(t, p) != 0) {
		(void)unlink(t);
		return ("not written");
	}
	return (NULL);
}

/*
 * One connection, vmnat's child: the request (nat_recv, ct_nat_req_ok);
 * the peer's record, its user's; then the request done and the lay asked
 * of vmnat (HUP),
 * its answer sent.  Its exit.
 */
static int
nat_serve(int fd, uid_t uid)
{
	struct ct_nat_req	 q;
	struct ct_record	 rec;
	struct ct_conf		 c;
	struct passwd		*pw;
	const char		*why;
	char			 user[VM_USER_MAX + 1], p[PATH_MAX];
	int			 ns;

	memset(&c, 0, sizeof(c));
	if ((why = nat_recv(fd, &q, &ns)) != NULL ||
	    (why = ct_nat_req_ok(&q)) != NULL)
		goto refuse;
	if ((pw = getpwuid(uid)) == NULL)
		why = "not allowed";
	else
		(void)strlcpy(user, pw->pw_name, sizeof(user));
	if (why == NULL && q.op == CT_NAT_NICS)
		why = nat_ns_ok(ns, uid);
	else if (why == NULL && ns >= 0)
		why = "no fd but a NICs'";
	if (why != NULL)
		goto refuse;
	if (ct_record_read(user, &rec) != 0 || rec.uid != uid ||
	    !nat_ct_there(user, q.name)) {
		why = "not allowed";
		goto refuse;
	}
	if (nat_lay(&q, &rec, user, q.op == CT_NAT_NICS, &c, &why) == 0 &&
	    q.op == CT_NAT_NICS) {
		nat_keep_kill(user, q.name);
		ct_nat_lease_path(p, sizeof(p), user, q.name);
		(void)unlink(p);
		if (ct_nics_give(q.name, &c, ns) != 0)
			why = "its NICs not laid";
		else if (c.lan.dhcp && nat_keep_start(user, uid, q.name, &c,
		    ns, fd) != 0)
			why = "no keeper of its lease";
	}
	ct_conf_free(&c);
	if (why != NULL)
		goto refuse;
	(void)kill(nat_main, SIGHUP);
	why = q.op == CT_NAT_NICS ? "NICs laid" : "forwards";
	printf("%s: %s's %s: %s\n", VMNAT_LOG, user, q.name, why);
	(void)fflush(stdout);
	ct_ans_send(fd, 0, 0, NULL);
	return (0);
refuse:
	ct_conf_free(&c);
	printf("%s: uid %lu refused: %s\n", VMNAT_LOG, (unsigned long)uid,
	    why);
	(void)fflush(stdout);
	ct_ans_send(fd, -1, 0, why);
	return (1);
}

/* user's name's keeper's cgroup, emptied (cgroup.kill) and removed. */
static void
nat_keep_gone(const char *user, const char *name)
{
	char	p[PATH_MAX];
	int	i;

	nat_keep_kill(user, name);
	(void)snprintf(p, sizeof(p), CT_NAT_KEEP_CG "/%s.%s", user, name);
	for (i = 0; i < 50 && rmdir(p) != 0 && errno == EBUSY; i++)
		(void)usleep(20000);
}

/*
 * user's name's record held to rec, root's grants now (fwd_read's, at
 * every lay): a forward on a port no more granted taken out, the record
 * written again; its lan0 no more granted, its keeper's gone (the pins
 * leave its port none: nat_lan_pins).  Said.
 */
static void
nat_regrant(const char *user, const char *name, const struct ct_record *rec)
{
	struct net_nat_fwd	 x;
	struct vm_map		 m = { NULL, 0 };
	struct vm_opt		*o;
	char			 p[PATH_MAX], head[128];
	size_t			 j;
	int			 cut = 0;

	nat_path(p, sizeof(p), user, name, ".yaml");
	if (nat_map_read(p, &m) != 1)
		return;
	o = vm_map_get(&m, VM_FWD_KEY);
	for (j = 0; o != NULL && j < o->n;) {
		if (o->v[j] != NULL && vm_fwd_parse(o->v[j], &x) == 0 &&
		    ct_granted(rec, x.host)) {
			j++;
			continue;
		}
		free(o->v[j]);
		memmove(&o->v[j], &o->v[j + 1], (o->n - j - 1) *
		    sizeof(*o->v));
		o->n--;
		cut++;
	}
	if (o != NULL && o->n == 0)
		vm_map_del(&m, VM_FWD_KEY);
	(void)snprintf(head, sizeof(head), "# swmtool vmnat: %s's %s\n",
	    user, name);
	if (cut > 0 && vm_yaml_write(p, &m, head) == 0)
		printf("%s: %s's %s: %d forward%s no more granted, taken "
		    "out\n", VMNAT_LOG, user, name, cut, cut == 1 ? "" : "s");
	if (!nat_lan_ok(&m, rec))
		nat_keep_gone(user, name);
	vm_map_free(&m);
}

/*
 * The records whose container is gone (its root, its user's record),
 * their leases and their keepers' cgroups, removed; the rest held to
 * their user's grants (nat_regrant): before a read, so their pool's
 * addresses, ports and pins are free, and no record outlasts a grant.
 * A keeper's cgroup emptied (its run's end) removed.
 */
static void
nat_prune(void)
{
	struct ct_record	 rec;
	struct nat_rec		*r;
	struct vm_name		*u;
	struct dirent		*d;
	DIR			*dp;
	static const char	*const top[2] = { CT_NAT_DIR, CT_NAT_RUN };
	char			 p[PATH_MAX], q[PATH_MAX];
	int			 k, i, j;

	if ((k = nat_recs(&r)) < 0)
		return;
	for (i = 0; i < k; i++) {
		if (nat_ct_there(r[i].user, r[i].name)) {
			if (ct_record_read(r[i].user, &rec) == 0)
				nat_regrant(r[i].user, r[i].name, &rec);
			continue;
		}
		nat_path(p, sizeof(p), r[i].user, r[i].name, ".yaml");
		(void)unlink(p);
		ct_nat_lease_path(p, sizeof(p), r[i].user, r[i].name);
		(void)unlink(p);
		nat_keep_gone(r[i].user, r[i].name);
		printf("%s: %s's %s: its container gone, its record removed\n",
		    VMNAT_LOG, r[i].user, r[i].name);
	}
	free(r);
	/*
	 * A user's directories with no record left gone, a deny's too; the
	 * rest's group the account's now (nat_user_dir), so a removed
	 * user's gid, given again, reads none of theirs.  Each top's own
	 * users, CT_NAT_DIR's first: a lease's directory whose user has no
	 * record's left goes whole.
	 */
	for (j = 0; j < 2; j++) {
		if ((k = ct_nat_users(top[j], &u)) <= 0)
			continue;
		for (i = 0; i < k; i++) {
			(void)snprintf(p, sizeof(p), "%s/%s", top[j], u[i].s);
			if (rmdir(p) == 0 || errno != ENOTEMPTY)
				continue;
			(void)snprintf(q, sizeof(q), CT_NAT_DIR "/%s", u[i].s);
			if (!vm_there(q))
				(void)remove_beneath(AT_FDCWD, p);
			else
				(void)nat_user_dir(top[j], u[i].s);
		}
		free(u);
	}
	if ((dp = opendir(CT_NAT_KEEP_CG)) == NULL)
		return;
	while ((d = readdir(dp)) != NULL)
		if (d->d_name[0] != '.' && d->d_type == DT_DIR) {
			(void)snprintf(p, sizeof(p), CT_NAT_KEEP_CG "/%s",
			    d->d_name);
			(void)rmdir(p);
		}
	(void)closedir(dp);
}

/*
 * A record's lan0 (m's) of rec's grants: dhcp granted, or its static
 * address one root granted.  None: 1 too (no lan0 to hold).  1 or 0.
 */
static int
nat_lan_ok(const struct vm_map *m, const struct ct_record *rec)
{
	const struct vm_opt	*o;
	struct ct_lan		 l;
	size_t			 i;

	if ((o = vm_map_get(m, "lan0")) == NULL || o->n != 1 ||
	    o->v[0] == NULL || ct_lan_parse(o->v[0], &l) != NULL)
		return (o == NULL);
	for (i = 0; i < rec->nlan; i++)
		if (l.dhcp ? rec->lan[i].dhcp : !rec->lan[i].dhcp &&
		    rec->lan[i].addr == l.addr)
			return (1);
	return (0);
}

/*
 * user's name's lan0: dhcp port (nic, its index's name) on the snoop's
 * list, and its lease learned, CT_NAT_RUN's, while it holds: its
 * address, the soonest end kept (lease_due); 0, none or ended.
 */
static uint32_t
nat_lan_lease(const char *user, const char *name, const struct ct_nic *nic)
{
	struct nat_lan	*l;
	struct in_addr	 in;
	long long	 exp, now = time(NULL);
	char		 p[PATH_MAX], peer[IFNAMSIZ], *b, *e;
	size_t		 len;
	uint32_t	 a = 0;

	if (nnat_lans < sizeof(nat_lans) / sizeof(nat_lans[0])) {
		l = &nat_lans[nnat_lans++];
		ct_nic_names(nic, 0, l->port, peer);
		memcpy(l->mac, nic->mac, sizeof(l->mac));
		(void)strlcpy(l->user, user, sizeof(l->user));
		(void)strlcpy(l->name, name, sizeof(l->name));
	}
	ct_nat_lease_path(p, sizeof(p), user, name);
	if (vm_file_read(p, 96, &b, &len) != 0)
		return (0);
	if ((e = strchr(b, ' ')) != NULL) {
		*e++ = '\0';
		exp = strtoll(e, NULL, 10);
		b[strcspn(b, "/")] = '\0';
		if (exp > now && inet_pton(AF_INET, b, &in) == 1) {
			a = ntohl(in.s_addr);
			if (lease_due == 0 || sv_now_ms() + (exp - now) *
			    1000 < lease_due)
				lease_due = sv_now_ms() + (exp - now) * 1000;
		}
	}
	free(b);
	return (a);
}

/*
 * A user's containers' lan0 NICs pinned after p's first n (max of them
 * all), the static addresses first, then the leases: its port
 * (ct_nic_names', CT_VETH_USER's), its MAC; its address its record's
 * static one, its lease's (CT_NAT_RUN) while it holds one, else none:
 * a lease's asking alone and IPv6 (net_nat_bridge_pin).  An address
 * any pin has already: none; a MAC any pin has: no pin.  lan0 root no
 * more grants (nat_lan_ok): no pin, so its port sends nothing.  How
 * many.
 */
static size_t
nat_lan_pins(struct net_nat_pin *p, size_t n, size_t max)
{
	struct nat_rec		*r;
	struct ct_record	 rec;
	struct ct_conf		 c;
	struct vm_map		 m;
	const char		*u, *nm;
	char			 path[PATH_MAX], eth[IFNAMSIZ], peer[IFNAMSIZ];
	uint32_t		 a;
	size_t			 got = 0;
	int			 k, i, x, pass;

	nnat_lans = 0;
	lease_due = 0;
	if ((k = nat_recs(&r)) <= 0)
		return (0);
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < k && n + got < max; i++) {
			u = r[i].user;
			nm = r[i].name;
			memset(&m, 0, sizeof(m));
			memset(&c, 0, sizeof(c));
			nat_path(path, sizeof(path), u, nm, ".yaml");
			if (nat_map_read(path, &m) != 1 ||
			    nat_conf(path, &m, &c) != 0 ||
			    (x = ct_lan_eth(&c, eth)) < 0 ||
			    c.lan.dhcp != pass ||
			    ct_record_read(u, &rec) != 0 ||
			    !nat_lan_ok(&m, &rec)) {
				vm_map_free(&m);
				ct_conf_free(&c);
				continue;
			}
			a = c.lan.addr;
			if (c.lan.dhcp)
				a = nat_lan_lease(u, nm, &c.nic[x]);
			if (vm_pin_mac_taken(p, n + got, c.nic[x].mac)) {
				warnx("lan0: %s's %s: a second guest's MAC: "
				    "not pinned", u, nm);
				vm_map_free(&m);
				ct_conf_free(&c);
				continue;
			}
			if (a != 0 && vm_pin_taken(p, n + got, a)) {
				warnx("lan0: %s's %s: a second guest's "
				    "address: not pinned to it", u, nm);
				a = 0;
			}
			memset(&p[n + got], 0, sizeof(p[0]));
			memcpy(p[n + got].mac, c.nic[x].mac,
			    sizeof(p[0].mac));
			ct_nic_names(&c.nic[x], x, p[n + got].port, peer);
			p[n + got].addr = a;
			got++;
			vm_map_free(&m);
			ct_conf_free(&c);
		}
	free(r);
	return (got);
}

/*
 * The snoop's socket: every link's frames, a filter's (classic BPF)
 * IPv4 UDP from 67 to 68 alone, unfragmented.  Its fd, or -1 said.
 */
static int
nat_snoop_open(void)
{
	static struct sock_filter	f[] = {
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETH_P_IP, 0, 10),
		BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 23),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IPPROTO_UDP, 0, 8),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 20),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x3fff, 6, 0),
		BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 14),
		BPF_STMT(BPF_LD | BPF_H | BPF_IND, 14),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 67, 0, 3),
		BPF_STMT(BPF_LD | BPF_H | BPF_IND, 16),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 68, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, 0xffff),
		BPF_STMT(BPF_RET | BPF_K, 0),
	};
	struct sock_fprog		pr = { sizeof(f) / sizeof(f[0]), f };
	int				fd;

	/* ETH_P_ALL: a tap's, which alone sees what a link sends. */
	if ((fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    htons(ETH_P_ALL))) < 0 || setsockopt(fd, SOL_SOCKET,
	    SO_ATTACH_FILTER, &pr, sizeof(pr)) != 0) {
		warn("lan0: the leases' snoop");
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * A DHCP reply's options (o, n bytes) read: its type, mask, router and
 * lease time (s).  0, or -1 not well formed.
 */
static int
nat_dhcp_opts(const uint8_t *o, size_t n, int *type, uint32_t *mask,
    uint32_t *router, uint32_t *secs)
{
	size_t	i;

	*type = 0;
	*mask = *router = *secs = 0;
	for (i = 0; i < n && o[i] != 255;) {
		if (o[i] == 0) {
			i++;
			continue;
		}
		if (i + 2 > n || i + 2 + o[i + 1] > n)
			return (-1);
		if (o[i] == 53 && o[i + 1] == 1)
			*type = o[i + 2];
		else if (o[i] == 1 && o[i + 1] == 4)
			memcpy(mask, o + i + 2, 4);
		else if (o[i] == 3 && o[i + 1] >= 4)
			memcpy(router, o + i + 2, 4);
		else if (o[i] == 51 && o[i + 1] == 4)
			memcpy(secs, o + i + 2, 4);
		i += 2 + o[i + 1];
	}
	*mask = ntohl(*mask);
	*router = ntohl(*router);
	*secs = ntohl(*secs);
	return (0);
}

/*
 * The snoop's socket open while a lan0: dhcp port is pinned (nat_lans),
 * closed while none is: *fd, -1 when closed.
 */
static void
nat_snoop_follow(int *fd)
{
	if (nnat_lans > 0 && *fd < 0)
		*fd = nat_snoop_open();
	else if (nnat_lans == 0 && *fd >= 0) {
		(void)close(*fd);
		*fd = -1;
	}
}

/*
 * The snoop's frames, VMNAT_SNOOP_MAX at most, the rest the next wake's
 * (poll's level): a DHCPACK (or NAK) the
 * host sends out a user's lan0: dhcp port (PACKET_OUTGOING: the
 * bridge's, from the LAN's server or the host -- a user's port sends no
 * UDP from 67, net_nat's pins), to its MAC, is that container's lease
 * (nat_leased), the lay due.  What the container's own namespace hears
 * never comes here.
 */
static void
nat_snoop(int fd)
{
	struct sockaddr_ll	 sll;
	struct ct_lan		 l;
	socklen_t		 sl;
	const uint8_t		*b, *u;
	const char		*why;
	uint8_t			 f[1600];
	uint32_t		 mask, router, secs, yi;
	char			 ifn[IF_NAMESIZE];
	ssize_t			 n;
	size_t			 i, ihl;
	int			 type, k;

	for (k = 0; k < VMNAT_SNOOP_MAX; k++) {
		sl = sizeof(sll);
		if ((n = recvfrom(fd, f, sizeof(f), 0, (struct sockaddr *)&sll,
		    &sl)) <= 0)
			return;
		if (sll.sll_pkttype != PACKET_OUTGOING || n < 14 + 20 ||
		    if_indextoname((unsigned int)sll.sll_ifindex, ifn) == NULL)
			continue;
		for (i = 0; i < nnat_lans && strcmp(nat_lans[i].port, ifn);
		    i++)
			continue;
		ihl = (size_t)(f[14] & 0x0f) * 4;
		/* udp's 8, then op .. chaddr 44, sname, file, the cookie. */
		if (i == nnat_lans || (size_t)n < 14 + ihl + 8 + 240)
			continue;
		u = f + 14 + ihl + 8;
		b = u + 28;		/* chaddr */
		if (u[0] != 2 || u[1] != 1 || u[2] != 6 ||
		    memcmp(b, nat_lans[i].mac, VM_MAC_LEN) != 0 ||
		    memcmp(u + 236, "\x63\x82\x53\x63", 4) != 0 ||
		    nat_dhcp_opts(u + 240, (size_t)n - (size_t)(u + 240 - f),
		    &type, &mask, &router, &secs) != 0 ||
		    (type != 5 && type != 6))
			continue;
		memcpy(&yi, u + 16, 4);
		memset(&l, 0, sizeof(l));
		if (type == 5) {
			l.addr = ntohl(yi);
			l.bits = net_dhcp_mask_bits(mask);
			l.gw = router;
		}
		if ((why = nat_leased(nat_lans[i].user, nat_lans[i].name, &l,
		    time(NULL) + (secs == 0 ? 1 : (time_t)secs))) != NULL)
			printf("%s: lan0: %s's %s: a lease refused: %s\n",
			    VMNAT_LOG, nat_lans[i].user, nat_lans[i].name, why);
		else
			printf("%s: lan0: %s's %s: %s\n", VMNAT_LOG,
			    nat_lans[i].user, nat_lans[i].name, type == 5 ?
			    "leased" : "its lease taken back");
		(void)fflush(stdout);
		if (why == NULL && lay_due == 0)
			lay_due = sv_now_ms();
	}
}

/*
 * rtnetlink's link group and IPv4 address group joined: its fd,
 * nonblocking, or -1 said.  Joined before the first lay and sweep, so no
 * MAC set and no subnet of the host's after them goes unheard: with none,
 * vmnat does not run (a guest bridge's LAN would stay the old one).
 */
static int
link_watch(void)
{
	struct sockaddr_nl	sa;
	int			fd;

	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    NETLINK_ROUTE)) == -1 || bind(fd, (struct sockaddr *)&sa,
	    sizeof(sa)) != 0) {
		warn("rtnetlink's links");
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * br's ports that are VMs' taps (NET_VM_TAP_PREFIX) with a MAC set since
 * they were made (addr_assign_type NET_ADDR_SET: the run step sets
 * none; the fd's holder's SIOCSIFHWADDR does), deleted over rq, said:
 * the bridge would send that tap the frames of the MAC it took.
 */
static void
tap_sweep_br(int rq, const char *br)
{
	struct dirent	*e;
	DIR		*d;
	char		 dir[PATH_MAX];

	(void)snprintf(dir, sizeof(dir), "/sys/class/net/%s/brif", br);
	if ((d = opendir(dir)) == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, NET_VM_TAP_PREFIX,
		    sizeof(NET_VM_TAP_PREFIX) - 1) != 0)
			continue;
		(void)snprintf(dir, sizeof(dir), "/sys/class/net/%s",
		    e->d_name);
		if (sys_num(dir, "addr_assign_type", 0) != VMNAT_ADDR_SET)
			continue;
		if (nl_link_del(rq, e->d_name) != 0)
			warn("%s: its MAC set since it was made, not deleted",
			    e->d_name);
		else
			printf("%s: %s: its MAC set since it was made: "
			    "deleted\n", br, e->d_name);
	}
	(void)closedir(d);
	(void)fflush(stdout);
}

/*
 * The groups' messages on ev (link_watch's) read and dropped.  1 when
 * one was an IPv4 address's, or some were lost (ENOBUFS): the host's
 * subnets, a guest bridge's LAN, may have changed; else 0.  Exits on a
 * socket closed or broken.
 */
static int
link_read(int ev)
{
	static uint8_t	 buf[32768];
	struct nlmsghdr	*h;
	ssize_t		 n;
	int		 len, addr = 0;

	while ((n = recv(ev, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
		len = (int)n;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len))
			addr |= h->nlmsg_type == RTM_NEWADDR ||
			    h->nlmsg_type == RTM_DELADDR;
	}
	if (n == -1 && errno == ENOBUFS)
		addr = 1;
	else if (n == 0 || (n == -1 && errno != EAGAIN && errno != EINTR))
		err(1, "rtnetlink's links");
	return (addr);
}

/* Every bridge's VMs' taps swept (tap_sweep_br): vm_brs' and lan0. */
static void
tap_sweep(void)
{
	size_t	i;
	int	rq;

	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		return;
	}
	for (i = 0; i < VM_BRS; i++)
		tap_sweep_br(rq, vm_brs[i].name);
	tap_sweep_br(rq, "lan0");
	(void)close(rq);
}

/*
 * The signals, as a signalfd's reads, its fd in hup: a HUP the lay due
 * (fwd_lay), VMNAT_LAY_MS after the last at the soonest; a CHLD the
 * connections' children reaped.
 */
static void
sig_read(int hup)
{
	struct signalfd_siginfo	si;
	long long		now;

	while (read(hup, &si, sizeof(si)) == (ssize_t)sizeof(si))
		if (si.ssi_signo == SIGCHLD)
			ct_helper_reap(&nat_book);
		else if (lay_due == 0) {
			now = sv_now_ms();
			lay_due = lay_last + VMNAT_LAY_MS > now ? lay_last +
			    VMNAT_LAY_MS : now;
		}
}

/*
 * A connection to CT_NAT_SOCK let in (ct_helper_take) and served by a
 * child of its own (nat_serve), shut (n of them, vmnat's own fds)
 * closed in it, VMNAT_CONN_S its whole time.  Never waited on.
 */
static void
nat_take(int lfd, const int *shut, size_t n)
{
	sigset_t	set;
	uid_t		uid;
	pid_t		pid;
	size_t		j;
	int		fd, slot;

	if ((fd = ct_helper_take(lfd, &nat_book, nat_known, &uid,
	    &slot)) < 0)
		return;
	(void)fflush(stdout);
	if ((pid = fork()) < 0) {
		ct_ans_send(fd, -1, 0, "busy");
		(void)close(fd);
		return;
	}
	if (pid == 0) {
		for (j = 0; j < n; j++)
			if (shut[j] >= 0)
				(void)close(shut[j]);
		(void)sigemptyset(&set);
		(void)sigprocmask(SIG_SETMASK, &set, NULL);
		(void)alarm(VMNAT_CONN_S);
		_exit(nat_serve(fd, uid));
	}
	nat_book.kid[slot].pid = pid;
	nat_book.kid[slot].uid = uid;
	(void)close(fd);
}

/*
 * The forwards and pins read and laid again, "laid" said when they are
 * in force.  0, or -1 said (not laid: the run ends, runit's again).
 */
static int
fwd_lay(void)
{
	lay_due = 0;
	lay_last = sv_now_ms();
	fwd_read();
	if (net_nat_bridge_fwd(vm_brs, VM_BRS, fwd, nfwd) != 0) {
		warn("%s: forwards not laid", VMNAT_LOG);
		return (-1);
	}
	if (pin_lay() != 0 || fwd_ct() != 0)
		return (-1);
	/* Said once in force: a waiter's frames meet the new pins. */
	printf("%s: laid\n", VMNAT_LOG);
	(void)fflush(stdout);
	return (0);
}

int
cmd_vmnat(int argc, char **argv)
{
	struct passwd	*pw;
	struct pollfd	 pfd[6];
	sigset_t	 set;
	long long	 now, due;
	const char	*e = NULL;
	long		 rfd = -1;
	size_t		 i;
	int		 fd, hup, lfd, sfd = -1, ev, addr, shut[6];

	/* --ready-fd N: one byte there once the bridge is laid, then shut. */
	if (argc == 3 && strcmp(argv[1], "--ready-fd") == 0) {
		errno = 0;
		rfd = strtol(argv[2], (char **)&e, 10);
		if (errno != 0 || *e != '\0' || rfd < 3 || rfd > INT_MAX)
			rfd = -1;
	}
	if (argc != 1 && rfd < 0) {
		fprintf(stderr, "usage: swmtool vmnat [--ready-fd N]\n");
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
	(void)sigaddset(&set, SIGCHLD);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0 ||
	    (hup = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC)) == -1)
		err(1, "SIGHUP");
	nat_main = getpid();
	/* The keepers' ids; none: a user's lan0: dhcp is refused. */
	if ((pw = getpwnam(CT_USER)) != NULL) {
		nat_ct_uid = pw->pw_uid;
		nat_ct_gid = pw->pw_gid;
	}
	fwd_read();
	if ((ev = link_watch()) < 0 || (fd = nft_watch()) < 0 ||
	    vmnat_lay() != 0 || vmnat_ct() != 0 || fwd_ct() != 0)
		return (vmnat_fail());
	tap_sweep();
	for (i = 0; i < VM_BRS; i++)
		printf("%s: %u.%u.%u.%u/%d, %s\n", vm_brs[i].name,
		    vm_brs[i].gw >> 24, (vm_brs[i].gw >> 16) & 0xff,
		    (vm_brs[i].gw >> 8) & 0xff, vm_brs[i].gw & 0xff, VM_BR_BITS,
		    vm_brs[i].reach == NET_NAT_BR_FULL ? "internet and LAN" :
		    vm_brs[i].reach == NET_NAT_BR_GUEST ? "internet, no LAN" :
		    "host alone");
	if (rfd >= 0) {
		(void)write((int)rfd, "", 1);
		(void)close((int)rfd);
	}
	resolv_say();
	/* A user's containers' socket; none, said: root's guests alone. */
	if ((lfd = ct_helper_listen(CT_NAT_SOCK)) >= 0)
		printf("%s: a user's NICs on %s\n", VMNAT_LOG, CT_NAT_SOCK);
	(void)fflush(stdout);
	nat_snoop_follow(&sfd);
	shut[0] = fd;
	shut[1] = resolv.fd;
	shut[2] = hup;
	shut[3] = lfd;
	shut[4] = sfd;
	shut[5] = ev;
	pfd[0].fd = fd;
	pfd[0].events = POLLIN;
	pfd[1].fd = resolv.fd;		/* -1: poll ignores it */
	pfd[1].events = POLLIN;
	pfd[2].fd = hup;
	pfd[2].events = POLLIN;
	pfd[3].fd = lfd;
	pfd[3].events = POLLIN;
	pfd[4].events = POLLIN;
	pfd[5].fd = ev;
	pfd[5].events = POLLIN;
	for (;;) {
		pfd[0].revents = pfd[1].revents = pfd[2].revents = 0;
		pfd[3].revents = pfd[4].revents = pfd[5].revents = 0;
		/* The snoop's, as the last lay found the lan0: dhcp ports. */
		nat_snoop_follow(&sfd);
		pfd[4].fd = shut[4] = sfd;
		/* No timer but a read or a lay due: a wait on events alone. */
		now = sv_now_ms();
		due = resolv_due;
		if (due == 0 || (lay_due != 0 && lay_due < due))
			due = lay_due;
		/* A lease's end: its pin gone then. */
		if (lease_due != 0 && (due == 0 || lease_due < due))
			due = lease_due;
		if (poll(pfd, 6, due == 0 ? -1 : due <= now ? 0 :
		    (int)(due - now)) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		if (pfd[1].revents != 0 && net_dns_hostw_event(&resolv))
			resolv_due = sv_now_ms() + NET_DNS_HOSTW_SETTLE_MS;
		if (pfd[2].revents != 0)
			sig_read(hup);
		if (pfd[3].revents != 0)
			nat_take(lfd, shut, 6);
		if (pfd[4].revents != 0)
			nat_snoop(sfd);
		/* A subnet of the host's new or gone: a guest bridge's LAN. */
		if (pfd[5].revents != 0) {
			addr = link_read(ev);
			tap_sweep();
			if (addr) {
				if (rules_lay() != 0 || vmnat_ct() != 0)
					return (vmnat_fail());
				printf("%s: the host's subnets changed: rules "
				    "laid\n", VMNAT_LOG);
				(void)fflush(stdout);
			}
		}
		if (lease_due != 0 && sv_now_ms() >= lease_due &&
		    lay_due == 0)
			lay_due = sv_now_ms();
		/* Not written or not healed: the run ends, runit's again. */
		if ((lay_due != 0 && sv_now_ms() >= lay_due &&
		    fwd_lay() != 0) ||
		    (resolv_due != 0 && sv_now_ms() >= resolv_due &&
		    resolv_read() != 0) ||
		    (pfd[0].revents != 0 && nft_events(fd) &&
		    vmnat_heal() != 0))
			return (vmnat_fail());
	}
}
