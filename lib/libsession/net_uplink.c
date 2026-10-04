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

#define _GNU_SOURCE	/* unshare, CLONE_NEWNET */

#include "net_uplink.h"
#include "net_nl.h"
#include "net_trunk.h"
#include "net_tap.h"
#include "session.h"		/* session_tree_file_ok */
#include "lib/libcompat/closefrom.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <net/if.h>
#include <netinet/in.h>
#include <linux/ethtool.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>

#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
say(char *why, size_t len, const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	(void)vsnprintf(why, len, fmt, ap);
	va_end(ap);
	return (-1);
}

/* The driver ethtool names for a link, or "" when it names none. */
static void
if_driver(int s, const char *name, char *drv, size_t len)
{
	struct ethtool_drvinfo	di;
	struct ifreq		ifr;

	drv[0] = '\0';
	memset(&di, 0, sizeof(di));
	di.cmd = ETHTOOL_GDRVINFO;
	net_ifr(&ifr, name);
	ifr.ifr_data = (void *)&di;
	if (ioctl(s, SIOCETHTOOL, &ifr) == 0)
		(void)snprintf(drv, len, "%.*s", (int)sizeof(di.driver),
		    di.driver);
}

void
net_uplink_driver(const char *ifname, char *drv, size_t len)
{
	int	s;

	drv[0] = '\0';
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return;
	if_driver(s, ifname, drv, len);
	(void)close(s);
}

/* Whether any address, IPv4 or IPv6, sits on the named link. */
static int
if_addressed(const char *name)
{
	struct ifaddrs	*ifa, *p;
	int		 any = 0;

	if (getifaddrs(&ifa) != 0)
		return (-1);
	for (p = ifa; p != NULL && !any; p = p->ifa_next)
		any = p->ifa_addr != NULL && strcmp(p->ifa_name, name) == 0 &&
		    (p->ifa_addr->sa_family == AF_INET ||
		    p->ifa_addr->sa_family == AF_INET6);
	freeifaddrs(ifa);
	return (any);
}

int
net_uplink_check(const char *ifname, char *why, size_t len)
{
	struct ifreq	ifr;
	char		drv[32];
	int		s, rc, addressed;

	if (ifname[0] == '\0' || ifname[0] == '.' ||
	    strchr(ifname, '/') != NULL || strlen(ifname) >= IFNAMSIZ)
		return (say(why, len, "\"%s\" is not a link name", ifname));
	if (strcmp(ifname, NET_UPLINK_AUTO) == 0)
		return (say(why, len, "\"%s\" is a reserved name", ifname));
	if (if_nametoindex(ifname) == 0)
		return (say(why, len, "link %s does not exist", ifname));
	if (net_if_attr(ifname, "master", NULL, 0) == 0)
		return (say(why, len, "link %s is a bridge or bond port",
		    ifname));
	if (net_if_attr(ifname, "tun_flags", NULL, 0) == 0)
		return (say(why, len, "link %s is a tun or tap", ifname));
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (say(why, len, "link %s: socket: %s", ifname,
		    strerror(errno)));
	if_driver(s, ifname, drv, sizeof(drv));
	net_ifr(&ifr, ifname);
	rc = ioctl(s, SIOCGIFFLAGS, &ifr);
	(void)close(s);
	/* Not Ethernet, loopback, wireless, a dummy: none is either. */
	if (!net_if_wired(ifname) && strcmp(drv, "veth") != 0)
		return (say(why, len, "link %s is not a wired NIC or a veth",
		    ifname));
	if (rc != 0)
		return (say(why, len, "link %s: its flags: %s", ifname,
		    strerror(errno)));
	if (ifr.ifr_flags & IFF_UP)
		return (say(why, len, "link %s is up, so in use", ifname));
	if ((addressed = if_addressed(ifname)) != 0)
		return (say(why, len, addressed == 1 ?
		    "link %s holds an address" :
		    "link %s: its addresses cannot be read", ifname));
	return (0);
}

int
net_uplink_allowed(const struct net_uplink_from *f, char *why, size_t len)
{
	struct stat	st;
	char		abs[PATH_MAX], bad[PATH_MAX] = "";

	if (f->dhcp)
		return (say(why, len, "refused beside dom0_net = dhcp"));
	if (!f->trunk)
		return (say(why, len, "refused, no net trunk"));
	if (f->pid1)
		return (0);
	if (f->conf == NULL || realpath(f->conf, abs) == NULL)
		return (say(why, len, "refused, its config cannot be found"));
	if (!session_tree_file_ok(abs, f->operator, 0, bad, sizeof(bad)))
		return (say(why, len, "refused, %s is not a file only root or "
		    "the operator can change", bad));
	/* Past the check nobody else can write a component of abs: the
	 * file there now is the file there stays. */
	if (stat(abs, &st) != 0 || st.st_dev != f->dev ||
	    st.st_ino != f->ino)
		return (say(why, len, "refused, %s is not the file it was "
		    "read from", abs));
	return (0);
}

/* The link the packet socket fd is bound to: its index, or 0 for none. */
static int
bound_index(int fd)
{
	struct sockaddr_ll	sll;
	socklen_t		len = sizeof(sll);

	memset(&sll, 0, sizeof(sll));
	if (getsockname(fd, (struct sockaddr *)&sll, &len) != 0 ||
	    sll.sll_family != AF_PACKET || sll.sll_ifindex <= 0)
		return (0);
	return (sll.sll_ifindex);
}

int
net_uplink_bound(int fd)
{
	return (bound_index(fd) > 0);
}

int
net_uplink_running(int fd)
{
	struct ifreq	ifr;

	memset(&ifr, 0, sizeof(ifr));
	if ((ifr.ifr_ifindex = bound_index(fd)) == 0)
		return (-1);
	if (ioctl(fd, SIOCGIFNAME, &ifr) != 0 ||
	    ioctl(fd, SIOCGIFFLAGS, &ifr) != 0)
		return (-1);
	return ((ifr.ifr_flags & IFF_RUNNING) != 0);
}

/* ------------------------------------------------------------------ */
/* The child: the move, the link set up, the socket                   */
/* ------------------------------------------------------------------ */

/* The features the packet tap must see before: GRO, LRO, and the rest. */
static const char *const merge_features[] = {
	"rx-gro", "rx-lro", "rx-gro-hw", "rx-gro-list",
};
#define NMERGE	(sizeof(merge_features) / sizeof(merge_features[0]))
#define NFEATURES_MAX	1024	/* far past what a kernel names */

/*
 * GRO and LRO off, and read back: a merged frame reaches the packet tap
 * past the MTU, and the device drops it.  Each feature this kernel names
 * is asked off; one still on after is a refusal.  0 or -1.
 */
static int
offloads_off(int s, const char *name)
{
	struct {
		struct ethtool_sset_info	info;
		uint32_t			count;
	}				 ss;
	struct ethtool_gstrings		*gs = NULL;
	struct ethtool_sfeatures	*sf = NULL;
	struct ethtool_gfeatures	*gf = NULL;
	struct ifreq			 ifr;
	uint32_t			 n, blocks, i, j, want[NMERGE];
	size_t				 nwant = 0;
	int				 rc = -1;

	memset(&ss, 0, sizeof(ss));
	ss.info.cmd = ETHTOOL_GSSET_INFO;
	ss.info.sset_mask = 1ULL << ETH_SS_FEATURES;
	net_ifr(&ifr, name);
	ifr.ifr_data = (void *)&ss;
	if (ioctl(s, SIOCETHTOOL, &ifr) != 0 || ss.info.sset_mask == 0)
		return (-1);
	n = ss.count;
	blocks = (n + 31) / 32;
	if (n == 0 || n > NFEATURES_MAX ||
	    (gs = calloc(1, sizeof(*gs) +
	    (size_t)n * ETH_GSTRING_LEN)) == NULL ||
	    (sf = calloc(1, sizeof(*sf) +
	    blocks * sizeof(sf->features[0]))) == NULL ||
	    (gf = calloc(1, sizeof(*gf) +
	    blocks * sizeof(gf->features[0]))) == NULL)
		goto out;
	gs->cmd = ETHTOOL_GSTRINGS;
	gs->string_set = ETH_SS_FEATURES;
	gs->len = n;
	ifr.ifr_data = (void *)gs;
	if (ioctl(s, SIOCETHTOOL, &ifr) != 0)
		goto out;
	for (i = 0; i < n; i++)
		for (j = 0; j < NMERGE; j++)
			if (strncmp((char *)gs->data + i * ETH_GSTRING_LEN,
			    merge_features[j], ETH_GSTRING_LEN) == 0 &&
			    nwant < NMERGE)
				want[nwant++] = i;
	sf->cmd = ETHTOOL_SFEATURES;
	sf->size = blocks;
	for (j = 0; j < nwant; j++)
		sf->features[want[j] / 32].valid |= 1U << (want[j] % 32);
	ifr.ifr_data = (void *)sf;
	if (nwant > 0 && ioctl(s, SIOCETHTOOL, &ifr) < 0)
		goto out;
	gf->cmd = ETHTOOL_GFEATURES;
	gf->size = blocks;
	ifr.ifr_data = (void *)gf;
	if (ioctl(s, SIOCETHTOOL, &ifr) != 0)
		goto out;
	for (j = 0; j < nwant; j++)
		if (gf->features[want[j] / 32].active &
		    (1U << (want[j] % 32)))
			goto out;
	rc = 0;
out:
	free(gs);
	free(sf);
	free(gf);
	return (rc);
}

/*
 * The socket's filter: to this host, broadcast or multicast only -- not
 * another host's, nor one going out; no VLAN tag; no frame past
 * NET_UPLINK_FRAME_MAX.  The kernel moves an in-band 802.1Q or 802.1ad
 * tag into the frame's auxdata before any packet socket sees it
 * (skb_vlan_untag), a double tag's outer one included, so the auxdata's
 * flag is every tagged frame.  A frame passes whole: it is no longer
 * than NET_UPLINK_FRAME_MAX by then.
 */
#define F_DROP	7
static const struct sock_filter uplink_filter[] = {
	/* 0 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, SKF_AD_OFF + SKF_AD_PKTTYPE),
	/* 1 */ BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, PACKET_MULTICAST,
		    F_DROP - 2, 0),
	/* 2 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		    SKF_AD_OFF + SKF_AD_VLAN_TAG_PRESENT),
	/* 3 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, F_DROP - 4),
	/* 4 */ BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0),
	/* 5 */ BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, NET_UPLINK_FRAME_MAX,
		    F_DROP - 6, 0),
	/* 6 */ BPF_STMT(BPF_RET | BPF_K, NET_UPLINK_FRAME_MAX),
	/* 7 */ BPF_STMT(BPF_RET | BPF_K, 0),
};
_Static_assert(sizeof(uplink_filter) / sizeof(uplink_filter[0]) ==
    F_DROP + 1, "the drop is the filter's last instruction");

/* The packet socket, in the link's netns: -1 with why on failure. */
static int
packet_open(const char *name, char *why, size_t len)
{
	struct sock_fprog	prog;
	struct sockaddr_ll	sll;
	int			fd, one = 1, idx;

	if ((idx = (int)if_nametoindex(name)) == 0)
		return (say(why, len, "link %s: gone after the move", name));
	prog.len = sizeof(uplink_filter) / sizeof(uplink_filter[0]);
	prog.filter = (struct sock_filter *)uplink_filter;
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = idx;
	/* Protocol 0: nothing queues on it before the bind. */
	if ((fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0)) == -1 ||
	    setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog,
	    sizeof(prog)) != 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_LOCK_FILTER, &one,
	    sizeof(one)) != 0 ||
	    setsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one,
	    sizeof(one)) != 0 ||
	    bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
		(void)say(why, len, "link %s: the packet socket: %s", name,
		    strerror(errno));
		if (fd != -1)
			(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * The child's answer: why (empty on success) and, on success, the socket
 * in SCM_RIGHTS.
 */
static void
answer(int ch, const char *why, int fd)
{
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*cm;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	}		 u;

	memset(&msg, 0, sizeof(msg));
	iov.iov_base = (void *)why;
	iov.iov_len = strlen(why) + 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (fd != -1) {
		memset(&u, 0, sizeof(u));
		msg.msg_control = u.buf;
		msg.msg_controllen = sizeof(u.buf);
		cm = CMSG_FIRSTHDR(&msg);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &fd, sizeof(int));
	}
	(void)sendmsg(ch, &msg, MSG_NOSIGNAL);
}

/* The child's two descriptors, as engine_exec keeps its own. */
#define CHILD_FD_CH	3		/* its answer's end */
#define CHILD_FD_NL	4		/* netlink, opened in dom0's netns */

/*
 * The child, from fork to exit: its answer's end and a netlink socket
 * opened in dom0's netns at fixed numbers, nothing else of the monitor's
 * past stdio; then the move, the link set up, the socket.
 */
static void __attribute__((__noreturn__))
uplink_child(const char *name, int idx, const struct net_trunk_pin *pin,
    int ch, int nl)
{
	struct ifinfomsg	 ifi;
	struct ifreq		 ifr;
	struct nl_link		 l;
	struct nlbuf		*b;
	char			 why[160], drv[NET_TRUNK_DRIVER];
	int			 ns, s = -1, fd, hc, hn, v;

	why[0] = '\0';
	if ((hc = fcntl(ch, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    (hn = fcntl(nl, F_DUPFD_CLOEXEC, 10)) < 0 ||
	    dup3(hc, CHILD_FD_CH, O_CLOEXEC) != CHILD_FD_CH ||
	    dup3(hn, CHILD_FD_NL, O_CLOEXEC) != CHILD_FD_NL)
		_exit(1);		/* no answer: the parent sees the end */
	closefrom(CHILD_FD_NL + 1);
	ch = CHILD_FD_CH;
	nl = CHILD_FD_NL;
	/*
	 * The link again, by index, the last read before the move: its
	 * driver by the name it has, then the link read again, so the
	 * driver and the MACs are one link's (net_trunk_move).
	 */
	if (nl_link_get(NULL, idx, &l) != 0) {
		(void)say(why, sizeof(why), "link %s: index %d is gone", name,
		    idx);
		goto fail;
	}
	net_uplink_driver(l.name, drv, sizeof(drv));
	if (nl_link_get(NULL, idx, &l) != 0) {
		(void)say(why, sizeof(why), "link %s: index %d is gone", name,
		    idx);
		goto fail;
	}
	if ((v = net_trunk_move(&l, name, pin, drv)) != NET_TRUNK_MOVE_OK) {
		(void)say(why, sizeof(why), "link %s, not moved: %s", name,
		    net_trunk_move_why(v));
		goto fail;
	}
	if (unshare(CLONE_NEWNET) != 0 ||
	    (ns = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC)) == -1) {
		(void)say(why, sizeof(why), "a netns of its own: %s",
		    strerror(errno));
		goto fail;
	}
	if ((b = calloc(1, sizeof(*b))) == NULL) {
		(void)say(why, sizeof(why), "out of memory");
		goto fail;
	}
	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = idx;
	nl_msg(b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifi,
	    sizeof(ifi));
	nl_attr(b, IFLA_NET_NS_FD, &ns, sizeof(ns));
	nl_msg_end(b);
	if (nl_talk(nl, b, 1) != 0) {
		(void)say(why, sizeof(why), "link %s: the move: %s", name,
		    strerror(errno));
		goto fail;
	}
	(void)close(nl);
	(void)close(ns);
	/* Here: lo, down, and the link, down. */
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1 ||
	    offloads_off(s, name) != 0) {
		(void)say(why, sizeof(why), "link %s: GRO and LRO would not "
		    "go off", name);
		goto fail;
	}
	net_ifr(&ifr, name);
	ifr.ifr_mtu = NET_UPLINK_MTU;
	if (ioctl(s, SIOCSIFMTU, &ifr) != 0 || net_if_up_nov6(name) != 0) {
		(void)say(why, sizeof(why), "link %s: MTU %d, IPv6 off and "
		    "up: %s", name, NET_UPLINK_MTU, strerror(errno));
		goto fail;
	}
	if ((fd = packet_open(name, why, sizeof(why))) == -1)
		goto fail;
	answer(ch, "", fd);
	_exit(0);
fail:
	answer(ch, why, -1);
	_exit(1);
}

/*
 * The child's answer, within NET_UPLINK_WAIT_MS: the socket, or -1 with
 * why.  A reply with no descriptor carries why.
 */
static int
take_answer(int ch, char *why, size_t len)
{
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*cm;
	struct pollfd	 pfd;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	}		 u;
	char		 text[160];
	ssize_t		 n;
	int		 fd = -1, rc;

	pfd.fd = ch;
	pfd.events = POLLIN;
	pfd.revents = 0;
	while ((rc = poll(&pfd, 1, NET_UPLINK_WAIT_MS)) == -1 &&
	    errno == EINTR)
		continue;
	if (rc <= 0)
		return (say(why, len, "no answer in %d ms",
		    NET_UPLINK_WAIT_MS));
	memset(&msg, 0, sizeof(msg));
	memset(&u, 0, sizeof(u));
	iov.iov_base = text;
	iov.iov_len = sizeof(text) - 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = u.buf;
	msg.msg_controllen = sizeof(u.buf);
	if ((n = recvmsg(ch, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT)) <= 0)
		return (say(why, len, "the child gave no answer"));
	text[n] = '\0';
	for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm))
		if (cm->cmsg_level == SOL_SOCKET &&
		    cm->cmsg_type == SCM_RIGHTS &&
		    cm->cmsg_len == CMSG_LEN(sizeof(int)))
			memcpy(&fd, CMSG_DATA(cm), sizeof(int));
	if (fd == -1)
		return (say(why, len, "%s", text[0] != '\0' ? text :
		    "the child sent no socket"));
	return (fd);
}

int
net_uplink_open_start(const char *ifname, int index,
    const struct net_trunk_pin *pin, pid_t *pid, char *why, size_t len)
{
	char	nm[IF_NAMESIZE];
	int	sv[2], nl;

	if (index <= 0 || if_indextoname((unsigned int)index, nm) == NULL ||
	    strcmp(nm, ifname) != 0)
		return (say(why, len, "link %s is not index %d", ifname,
		    index));
	if (net_uplink_check(ifname, why, len) != 0)
		return (-1);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return (say(why, len, "socketpair: %s", strerror(errno)));
	if ((nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (say(why, len, "netlink: %s", strerror(errno)));
	}
	if ((*pid = fork()) == -1) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		(void)close(nl);
		return (say(why, len, "fork: %s", strerror(errno)));
	}
	if (*pid == 0)
		uplink_child(ifname, index, pin, sv[1], nl);
	(void)close(sv[1]);
	(void)close(nl);
	return (sv[0]);
}

int
net_uplink_open_end(int ch, pid_t pid, char *why, size_t len)
{
	int	fd;

	fd = take_answer(ch, why, len);
	(void)close(ch);
	/* It has answered, or will not: its end, then its reap. */
	if (pid > 0) {
		(void)kill(pid, SIGKILL);
		while (waitpid(pid, NULL, 0) == -1 && errno == EINTR)
			continue;
	}
	return (fd);
}

int
net_uplink_open(const char *ifname, int index,
    const struct net_trunk_pin *pin, char *why, size_t len)
{
	pid_t	pid;
	int	ch;

	if ((ch = net_uplink_open_start(ifname, index, pin, &pid, why,
	    len)) == -1)
		return (-1);
	return (net_uplink_open_end(ch, pid, why, len));
}
