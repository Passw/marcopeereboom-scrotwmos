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


#include "bin/scrotwmd/guest_wifi.h"
#include "bin/scrotwmd/guest.h"
#include "lib/libsession/net_agent.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_wifi.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_caps.h"

#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <linux/capability.h>
#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/if_link.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

#define WPA_CAPS	((1ULL << CAP_NET_ADMIN) | (1ULL << CAP_NET_RAW))
#define WPA_REPLY	8192	/* a scan's text, at most */
#define WPA_WAIT_MS	2000	/* a command's answer */

/*
 * The supplicant's filter (wpa_start), installed before its exec: what
 * it was measured to call on the QCA9377 (start, scans, a
 * join, the control socket; the kernel's audit lines of a filter that
 * logged), its exec of itself, and the stale control socket and
 * directory removed on a start after an end.  Anything else ends it.
 * The x86_64 calls its musl makes, by their *at forms on aarch64.
 * Read from its source: its sockets' families and protocols -- nl80211
 * and rtnetlink, never nf_tables or xfrm, which CAP_NET_ADMIN would
 * reach -- its interface ioctls, and opens that create nothing, so it
 * writes no file it could exec in place of itself.
 */
#define WPA_O_LARGEFILE	0100000	/* the kernel's, which musl may add */
#define WPA_OPEN(nr, a)							\
	SECCOMP_ALLOW_ARG(nr, a, O_RDONLY),				\
	SECCOMP_ALLOW_ARG(nr, a, O_RDONLY | O_NONBLOCK),		\
	SECCOMP_ALLOW_ARG(nr, a, O_RDONLY | WPA_O_LARGEFILE),		\
	SECCOMP_ALLOW_ARG(nr, a, O_RDONLY | O_NONBLOCK | WPA_O_LARGEFILE),	\
	SECCOMP_ALLOW_ARG(nr, a, O_RDWR)	/* its start's /dev/null */
static const struct seccomp_rule	wpa_rules[] = {
	SECCOMP_ALLOW_ARG(SYS_execveat, 4, AT_EMPTY_PATH),
	/* musl's start, memory, signals */
	SECCOMP_ALLOW(SYS_set_tid_address),
	SECCOMP_ALLOW(SYS_brk),
	SECCOMP_ALLOW(SYS_mmap),
	SECCOMP_ALLOW(SYS_munmap),
	SECCOMP_ALLOW(SYS_rt_sigaction),
	SECCOMP_ALLOW(SYS_rt_sigprocmask),
	SECCOMP_ALLOW(SYS_rt_sigreturn),
	SECCOMP_ALLOW(SYS_getpid),
	SECCOMP_ALLOW(SYS_uname),
	SECCOMP_ALLOW(SYS_getrandom),
	SECCOMP_ALLOW(SYS_clock_gettime),
	/* its loop */
	SECCOMP_ALLOW(SYS_epoll_create1),
	SECCOMP_ALLOW(SYS_epoll_ctl),
	SECCOMP_ALLOW(SYS_epoll_pwait),
	SECCOMP_ALLOW(SYS_pselect6),
	/* files: /dev/urandom, its control directory */
	WPA_OPEN(SYS_openat, 2),
	SECCOMP_ALLOW(SYS_read),
	SECCOMP_ALLOW(SYS_readv),
	SECCOMP_ALLOW(SYS_write),
	SECCOMP_ALLOW(SYS_writev),
	SECCOMP_ALLOW(SYS_lseek),
	SECCOMP_ALLOW(SYS_fcntl),
	SECCOMP_ALLOW(SYS_close),
#ifdef SYS_open
	SECCOMP_ALLOW(SYS_arch_prctl),
	WPA_OPEN(SYS_open, 1),
	SECCOMP_ALLOW(SYS_readlink),
	SECCOMP_ALLOW(SYS_mkdir),
	SECCOMP_ALLOW(SYS_chmod),
	SECCOMP_ALLOW(SYS_unlink),
	SECCOMP_ALLOW(SYS_rmdir),
#else
	SECCOMP_ALLOW(SYS_readlinkat),
	SECCOMP_ALLOW(SYS_mkdirat),
	SECCOMP_ALLOW(SYS_fchmodat),
	SECCOMP_ALLOW(SYS_unlinkat),
#endif
	/* nl80211 and rtnetlink, EAPOL, its control socket, an ioctl's */
	SECCOMP_ALLOW_ARG2(SYS_socket, 0, AF_NETLINK, 2, NETLINK_GENERIC),
	SECCOMP_ALLOW_ARG2(SYS_socket, 0, AF_NETLINK, 2, NETLINK_ROUTE),
	SECCOMP_ALLOW_ARG2(SYS_socket, 0, AF_PACKET, 2, 0),
	SECCOMP_ALLOW_ARG2(SYS_socket, 0, AF_PACKET, 2,
	    __builtin_bswap16(ETH_P_PAE)),
	SECCOMP_ALLOW_ARG2(SYS_socket, 0, AF_UNIX, 2, 0),
	SECCOMP_ALLOW_ARG2(SYS_socket, 0, AF_INET, 2, 0),
	SECCOMP_ALLOW(SYS_bind),
	SECCOMP_ALLOW(SYS_connect),
	SECCOMP_ALLOW(SYS_getsockname),
	SECCOMP_ALLOW(SYS_setsockopt),
	SECCOMP_ALLOW(SYS_getsockopt),
	SECCOMP_ALLOW(SYS_sendto),
	SECCOMP_ALLOW(SYS_recvfrom),
	SECCOMP_ALLOW(SYS_sendmsg),
	SECCOMP_ALLOW(SYS_recvmsg),
	/*
	 * the card's flags, MAC, index, name and address; stdio's probe;
	 * a control socket's send queue
	 */
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCGIFFLAGS),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCSIFFLAGS),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCGIFHWADDR),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCSIFHWADDR),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCGIFINDEX),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCGIFNAME),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, SIOCGIFADDR),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, TIOCGWINSZ),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, TIOCOUTQ),
	SECCOMP_ALLOW(SYS_exit),
	SECCOMP_ALLOW(SYS_exit_group),
};

/*
 * A socket made in the radio's namespace: PID 1 there for the call
 * alone.  A namespace not left is no state to go on in: PID 1 ends, and
 * the VM with it.
 */
static int
radio_socket(const struct guest_wifi *w, int domain, int type, int proto)
{
	int	fd;

	if (setns(w->ns, CLONE_NEWNET) != 0)
		return (-1);
	fd = socket(domain, type | SOCK_CLOEXEC, proto);
	if (setns(w->home, CLONE_NEWNET) != 0)
		abort();
	return (fd);
}

int
guest_wifi_count(const struct guest_wifi *w, struct bus_net_count *c)
{
	struct nl_link	l;
	int		rc;

	memset(c, 0, sizeof(*c));
	if (w->ns == -1 || setns(w->ns, CLONE_NEWNET) != 0)
		return (-1);
	rc = nl_link_get(w->ifname, 0, &l);
	if (setns(w->home, CLONE_NEWNET) != 0)
		abort();
	return (rc != 0 ? -1 : net_agent_count(&l, 0, c));
}

/*
 * Whether the radio's namespace holds an id of another (RTM_GETNSID):
 * rtnetlink takes a target namespace by id (IFLA_TARGET_NETNSID), and
 * an id of the router's would name it for the supplicant as a PID
 * would.  0 when it holds none; -1.
 */
static int
radio_nsids(const struct guest_wifi *w)
{
	static uint8_t	 r[8192];
	struct nlbuf	 b;
	struct rtgenmsg	 g;
	struct nlmsghdr	*h;
	struct pollfd	 p;
	ssize_t		 n;
	int		 s, len, rc = 1;

	memset(&b, 0, sizeof(b));
	memset(&g, 0, sizeof(g));
	g.rtgen_family = AF_UNSPEC;
	nl_msg(&b, RTM_GETNSID, NLM_F_REQUEST | NLM_F_DUMP, 4, &g, sizeof(g));
	nl_msg_end(&b);
	if ((s = radio_socket(w, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)) == -1)
		return (-1);
	if (b.over || send(s, b.buf, b.len, 0) != (ssize_t)b.len) {
		(void)close(s);
		return (-1);
	}
	p.fd = s;
	p.events = POLLIN;
	while (rc == 1 && poll(&p, 1, WPA_WAIT_MS) == 1 &&
	    (n = recv(s, r, sizeof(r), 0)) > 0) {
		len = (int)n;
		for (h = (struct nlmsghdr *)r; rc == 1 && NLMSG_OK(h, len);
		    h = NLMSG_NEXT(h, len))
			if (h->nlmsg_type == NLMSG_DONE)
				rc = 0;
			else	/* an id, or an error */
				rc = -1;
	}
	(void)close(s);
	return (rc == 0 ? 0 : -1);
}

/*
 * The card moved to its own network namespace, made here: its wiphy by
 * nl80211, its netdev with it.  The supplicant runs there (wpa_start),
 * so its NET_ADMIN and NET_RAW reach the radio alone, not the trunk, its
 * VLANs or the router's rules.  The router's uplink is GUEST_WPA_UPLINK,
 * an ipvlan on the card, made in the radio's namespace and given to the
 * router's: a frame for its address comes to it; the 4-way's EAPOL,
 * with no address, stays the card's.  The radio's namespace may hold
 * no id of another (radio_nsids); one that does: its ipvlan deleted, so
 * the next card can make its own.  0, or -1.
 */
static int
radio_make(struct guest_wifi *w)
{
	struct nlbuf		 b;
	struct genlmsghdr	 g;
	struct ifinfomsg	 ifi;
	struct ifreq		 ifr;
	size_t			 info, data;
	uint32_t		 u;
	uint16_t		 mode = IPVLAN_MODE_L2;
	int			 s, fam, rc = -1;

	if ((s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	w->home = ioctl(s, SIOCGSKNS);
	(void)close(s);
	if (w->home == -1 || unshare(CLONE_NEWNET) != 0)
		return (-1);
	if ((s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0)) != -1) {
		w->ns = ioctl(s, SIOCGSKNS);
		(void)close(s);
	}
	if (setns(w->home, CLONE_NEWNET) != 0)
		abort();
	if (w->ns == -1)
		return (-1);

	memset(&b, 0, sizeof(b));
	memset(&g, 0, sizeof(g));
	if ((s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_GENERIC)) == -1)
		return (-1);
	g.cmd = NL80211_CMD_SET_WIPHY_NETNS;
	if ((fam = nl_genl_family(s, NL80211_GENL_NAME)) != -1 &&
	    (u = if_nametoindex(w->ifname)) != 0) {
		nl_msg(&b, (uint16_t)fam, NLM_F_REQUEST | NLM_F_ACK, 2, &g,
		    sizeof(g));
		nl_attr(&b, NL80211_ATTR_IFINDEX, &u, sizeof(u));
		u = (uint32_t)w->ns;
		nl_attr(&b, NL80211_ATTR_NETNS_FD, &u, sizeof(u));
		nl_msg_end(&b);
		rc = nl_talk(s, &b, 1);
	}
	(void)close(s);
	if (rc != 0)
		return (-1);

	memset(&b, 0, sizeof(b));
	memset(&ifi, 0, sizeof(ifi));
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, w->ifname, sizeof(ifr.ifr_name));
	if ((s = radio_socket(w, AF_INET, SOCK_DGRAM, 0)) == -1)
		return (-1);
	rc = ioctl(s, SIOCGIFINDEX, &ifr);
	(void)close(s);
	if (rc != 0 || (s = radio_socket(w, AF_NETLINK, SOCK_RAW,
	    NETLINK_ROUTE)) == -1)
		return (-1);
	ifi.ifi_family = AF_UNSPEC;
	nl_msg(&b, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
	    NLM_F_EXCL, 3, &ifi, sizeof(ifi));
	nl_attr_str(&b, IFLA_IFNAME, GUEST_WPA_UPLINK);
	u = (uint32_t)ifr.ifr_ifindex;
	nl_attr(&b, IFLA_LINK, &u, sizeof(u));
	u = (uint32_t)w->home;
	nl_attr(&b, IFLA_NET_NS_FD, &u, sizeof(u));
	info = nl_nest(&b, IFLA_LINKINFO);
	nl_attr_str(&b, IFLA_INFO_KIND, "ipvlan");
	data = nl_nest(&b, IFLA_INFO_DATA);
	nl_attr(&b, IFLA_IPVLAN_MODE, &mode, sizeof(mode));
	nl_nest_end(&b, data);
	nl_nest_end(&b, info);
	nl_msg_end(&b);
	rc = nl_talk(s, &b, 1);
	(void)close(s);
	if (rc != 0)
		return (-1);
	if (radio_nsids(w) == 0)
		return (0);
	if ((s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) != -1) {
		(void)nl_link_del(s, GUEST_WPA_UPLINK);
		(void)close(s);
	}
	return (-1);
}

int
guest_wifi_init(struct guest_wifi *w, const char *ifname, int afd)
{
	memset(w, 0, sizeof(*w));
	w->afd = afd;
	w->pid = w->killed = -1;
	w->cmd = w->ev = w->id = -1;	/* link zeros: none said yet */
	w->ns = w->home = -1;
	if (ifname[0] == '\0')
		return (0);
	(void)strlcpy(w->ifname, ifname, sizeof(w->ifname));
	return (radio_make(w));
}

/*
 * The supplicant, forked to a PID namespace of its own and exec'd from
 * the file opened before its chroot: stdio /dev/null, no other
 * descriptor, in the radio's network namespace -- entered before the
 * sweep, which would close its descriptor -- as _wpa (GUEST_WPA_UID)
 * with NET_ADMIN and NET_RAW alone, held into its exec, under its
 * filter.  In the child, nothing returns.
 */
static void
wpa_start(struct guest_wifi *w, uint64_t now)
{
	char	*argv[] = { (char *)"wpa_supplicant", (char *)"-qq",
		    (char *)"-D", (char *)"nl80211", (char *)"-C",
		    (char *)GUEST_WPA_CTRL, (char *)"-i", w->ifname, NULL };
	char	*envp[] = { NULL };
	pid_t	 pid;
	int	 prog, nul;

	w->next = now + GUEST_WPA_RETRY_MS;
	(void)mkdir("/var", 0755);
	/* Its root: _wpa reaches its directory through it. */
	(void)mkdir(GUEST_WPA_ROOT, 0755);
	(void)chmod(GUEST_WPA_ROOT, 0755);
	(void)mkdir(GUEST_WPA_ROOT GUEST_WPA_CTRL, 0700);
	/* Its control socket made in its own directory, as _wpa. */
	(void)chown(GUEST_WPA_ROOT GUEST_WPA_CTRL, GUEST_WPA_UID,
	    GUEST_WPA_UID);
	/* Each 4-way's SNonce is read from /dev/urandom, getrandom or not. */
	(void)mkdir(GUEST_WPA_ROOT "/dev", 0755);
	(void)mknod(GUEST_WPA_ROOT "/dev/urandom", S_IFCHR | 0444,
	    makedev(1, 9));
	if ((prog = open(GUEST_WPA_PROG, O_RDONLY | O_CLOEXEC)) < 0) {
		guest_say("net: wifi: no supplicant\n");
		return;
	}
	/*
	 * A PID namespace of its own: its CAP_NET_ADMIN is the init user
	 * namespace's, as every namespace here is, and rtnetlink and
	 * nl80211 take a namespace by PID (IFLA_NET_NS_PID, NETNSA_PID,
	 * NL80211_ATTR_PID); in its own, PID 1 is itself.
	 */
	if ((pid = (pid_t)syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, NULL,
	    NULL, 0)) < 0) {
		(void)close(prog);
		return;
	}
	if (pid == 0) {
		if ((nul = open("/dev/null", O_RDWR | O_CLOEXEC)) == -1 ||
		    dup2(nul, STDIN_FILENO) != STDIN_FILENO ||
		    dup2(nul, STDOUT_FILENO) != STDOUT_FILENO ||
		    dup2(nul, STDERR_FILENO) != STDERR_FILENO ||
		    setns(w->ns, CLONE_NEWNET) != 0 ||
		    (prog = fcntl(prog, F_DUPFD_CLOEXEC, 3)) == -1 ||
		    syscall(SYS_close_range, (unsigned int)prog + 1, ~0U,
		    0U) != 0 || chroot(GUEST_WPA_ROOT) != 0 ||
		    chdir("/") != 0 ||
		    session_caps_become(GUEST_WPA_UID, GUEST_WPA_UID, NULL, 0,
		    WPA_CAPS) != 0 ||
		    seccomp_install_rules(wpa_rules, (int)(sizeof(wpa_rules) /
		    sizeof(wpa_rules[0])), SECCOMP_RET_KILL_PROCESS) != 0)
			_exit(126);
		(void)fexecve(prog, argv, envp);
		_exit(127);
	}
	(void)close(prog);
	w->pid = pid;
	guest_say("net: wifi: the supplicant started\n");
}

/*
 * A socket bound at the abstract name "swm-wpa-<name>", connected to the
 * card's.  The supplicant answers to the address it read, from inside
 * its chroot: a path would be resolved there; a name is the same name
 * in the namespace the socket was made in, the radio's.
 */
static int
wpa_socket(const struct guest_wifi *w, const char *name)
{
	struct sockaddr_un	 me, it;
	socklen_t		 len;
	int			 fd;

	memset(&me, 0, sizeof(me));
	memset(&it, 0, sizeof(it));
	me.sun_family = it.sun_family = AF_UNIX;
	len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
	    (size_t)snprintf(me.sun_path + 1, sizeof(me.sun_path) - 1,
	    "swm-wpa-%s", name));
	(void)snprintf(it.sun_path, sizeof(it.sun_path), "%s%s/%s",
	    GUEST_WPA_ROOT, GUEST_WPA_CTRL, w->ifname);
	if ((fd = radio_socket(w, AF_UNIX, SOCK_DGRAM, 0)) == -1)
		return (-1);
	if (bind(fd, (struct sockaddr *)&me, len) != 0 ||
	    connect(fd, (struct sockaddr *)&it, sizeof(it)) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * req on fd and its answer into reply, NUL-terminated, the events a
 * socket attached gets passed by, all within WPA_WAIT_MS: a supplicant
 * that sends events and no answer holds PID 1 no longer.  Its length,
 * or -1.
 */
static ssize_t
wpa_ask(int fd, const char *req, char *reply, size_t len)
{
	struct pollfd	p;
	uint64_t	end, now;
	ssize_t		n;

	if (send(fd, req, strlen(req), 0) != (ssize_t)strlen(req))
		return (-1);
	p.fd = fd;
	p.events = POLLIN;
	end = session_now_ms() + WPA_WAIT_MS;
	for (;;) {
		if ((now = session_now_ms()) >= end ||
		    poll(&p, 1, (int)(end - now)) != 1 ||
		    (n = recv(fd, reply, len - 1, 0)) <= 0)
			return (-1);
		reply[n] = '\0';
		if (reply[0] != '<')	/* not an event */
			return (n);
	}
}

/* The link, sent to the agent when it changes. */
static void
link_say(struct guest_wifi *w, uint64_t state)
{
	struct net_agent_rec	r;

	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_WIFI_LINK;
	r.u.link.state = state;
	if (state != BUS_WIFI_LINK_OFF && state != BUS_WIFI_LINK_DOWN)
		r.u.link.net = w->want;
	if (state == BUS_WIFI_LINK_UP)
		w->ends = 0;
	if (memcmp(&r.u.link, &w->link, sizeof(w->link)) == 0)
		return;
	w->link = r.u.link;
	(void)send(w->afd, &r, sizeof(r), MSG_DONTWAIT | MSG_NOSIGNAL);
}

/* The sockets closed; the network gone with them. */
static void
wpa_close(struct guest_wifi *w)
{
	if (w->cmd != -1)
		(void)close(w->cmd);
	if (w->ev != -1)
		(void)close(w->ev);
	w->cmd = w->ev = w->id = -1;
}

void
guest_wifi_tick(struct guest_wifi *w, uint64_t now)
{
	char	r[64];

	if (w->ifname[0] == '\0' || w->off || now < w->next)
		return;
	if (w->pid == -1) {
		wpa_start(w, now);
		return;
	}
	if (w->cmd == -1) {
		/* Its socket comes once it is up: tried each tick. */
		w->cmd = wpa_socket(w, "cmd");
		w->ev = wpa_socket(w, "ev");
		if (w->cmd == -1 || w->ev == -1 ||
		    wpa_ask(w->ev, "ATTACH", r, sizeof(r)) < 0 ||
		    strncmp(r, "OK", 2) != 0) {
			wpa_close(w);
			w->next = now + 1000;
			return;
		}
		/* The card is up, its network none until the dom0's. */
		if (w->id == -1)
			link_say(w, BUS_WIFI_LINK_OFF);
	}
	/* A scan now and then: FAIL-BUSY while joining is no failure. */
	(void)wpa_ask(w->cmd, "SCAN", r, sizeof(r));
	w->next = now + GUEST_WPA_SCAN_MS;
}

/* A scan's results, read and sent on: none said. */
static void
scan_say(struct guest_wifi *w)
{
	static char		text[WPA_REPLY];
	struct net_agent_rec	r;

	if (wpa_ask(w->cmd, "SCAN_RESULTS", text, sizeof(text)) < 0)
		return;
	memset(&r, 0, sizeof(r));
	r.type = BUS_MSG_NET_WIFI_SCAN;
	if (net_wifi_scan_parse(text, &r.u.scan) == 0)
		(void)send(w->afd, &r, sizeof(r), MSG_DONTWAIT |
		    MSG_NOSIGNAL);
	explicit_bzero(text, sizeof(text));
}

/*
 * The last " key=" of ev, past it: an event says its fields after the
 * SSID, so a name that holds " reason=" is never the one read.  Or NULL.
 */
static const char *
last_field(const char *ev, const char *key)
{
	const char	*p, *at = NULL;

	for (p = ev; (p = strstr(p, key)) != NULL; p++)
		at = p + 1;
	return (at);
}

void
guest_wifi_event(struct guest_wifi *w)
{
	char		 ev[512];
	char		 say[96];
	const char	*why;
	ssize_t		 n;

	if ((n = recv(w->ev, ev, sizeof(ev) - 1, MSG_DONTWAIT)) <= 0)
		return;
	ev[n] = '\0';
	if (strstr(ev, "CTRL-EVENT-SCAN-RESULTS") != NULL)
		scan_say(w);
	else if (w->id != -1 && strstr(ev, "CTRL-EVENT-CONNECTED") != NULL)
		link_say(w, BUS_WIFI_LINK_UP);
	else if (w->id != -1 && (strstr(ev, "CTRL-EVENT-SSID-TEMP-DISABLED") !=
	    NULL || strstr(ev, "CTRL-EVENT-AUTH-REJECT") != NULL)) {
		/* Its reason the supplicant's, the network's name not said. */
		if ((why = last_field(ev, " reason=")) != NULL ||
		    (why = last_field(ev, " status_code=")) != NULL) {
			(void)snprintf(say, sizeof(say),
			    "net: wifi: the join failed: %.*s\n",
			    (int)strcspn(why, " \n"), why);
			guest_say(say);
		}
		link_say(w, BUS_WIFI_LINK_FAILED);
	} else if (w->id != -1 &&
	    strstr(ev, "CTRL-EVENT-DISCONNECTED") != NULL)
		link_say(w, BUS_WIFI_LINK_JOINING);
	explicit_bzero(ev, sizeof(ev));
}

/* ADD_NETWORK's answer, the network's id: a number alone.  Or -1. */
static int
wpa_id(const char *re)
{
	char	*end;
	long	 l;

	errno = 0;
	l = strtol(re, &end, 10);
	if (errno != 0 || end == re || (*end != '\n' && *end != '\0') ||
	    l < 0 || l > INT_MAX)
		return (-1);
	return ((int)l);
}

/*
 * The radio off, as F5 asked: the supplicant killed, its PID namespace
 * and network with it, and the card down, so it neither scans nor
 * answers; its end reaped quietly (guest_wifi_reaped).  The router's
 * uplink on the card loses its carrier, and the wired takes over
 * (uplink_pick).  The net VM's word: the dom0 holding the card off
 * itself is the monitor's, not handled here.
 */
static void
radio_off(struct guest_wifi *w)
{
	struct ifreq	ifr;
	int		s;

	w->off = 1;
	if (w->pid != -1)
		(void)kill(w->pid, SIGKILL);	/* one it cannot ignore */
	w->killed = w->pid;
	wpa_close(w);
	memset(&ifr, 0, sizeof(ifr));
	(void)strlcpy(ifr.ifr_name, w->ifname, sizeof(ifr.ifr_name));
	if ((s = radio_socket(w, AF_INET, SOCK_DGRAM, 0)) != -1) {
		if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
			ifr.ifr_flags &= ~IFF_UP;
			(void)ioctl(s, SIOCSIFFLAGS, &ifr);
		}
		(void)close(s);
	}
	link_say(w, BUS_WIFI_LINK_DOWN);
	guest_say("net: wifi: the radio off\n");
}

/*
 * The uplink's mode (UPLINK_MODE), kept for uplink_pick.  The dom0's
 * choice: RADIO_OFF, the radio off (radio_off); any other
 * while it is off, the radio on, the supplicant started at the next tick
 * and the choice the dom0's again at its first scan.  Else made the
 * supplicant's one network: any before it removed, then added, said and
 * selected; none, removed alone.  The key in every buffer it passed
 * through wiped.
 */
void
guest_wifi_agent(struct guest_wifi *w)
{
	static struct net_agent_rec	 r;
	char				 cmd[NET_WIFI_CMDS][NET_WIFI_CMD];
	char				 re[32];
	size_t				 i, n = 0;
	ssize_t				 got;
	int				 ok, id;

	got = recv(w->afd, &r, sizeof(r), MSG_DONTWAIT);
	if (got == (ssize_t)sizeof(r) && r.type == BUS_MSG_NET_UPLINK_MODE &&
	    bus_msg_validate_net_uplink_mode(&r.u.mode) == 0) {
		w->mode = r.u.mode.mode;
		(void)snprintf(re, sizeof(re), "net: uplink: %s\n",
		    bus_net_mode_name(w->mode));
		guest_say(re);
		goto out;
	}
	if (got != (ssize_t)sizeof(r) || r.type != BUS_MSG_NET_WIFI_JOIN ||
	    bus_msg_validate_net_wifi_join(&r.u.join) != 0 ||
	    w->ifname[0] == '\0')
		goto out;
	if ((r.u.join.flags & BUS_WIFI_RADIO_OFF) != 0) {
		if (!w->off)
			radio_off(w);
		goto out;
	}
	if (w->off) {
		w->off = 0;
		w->ends = 0;
		w->next = 0;
		link_say(w, BUS_WIFI_LINK_OFF);
		guest_say("net: wifi: the radio on\n");
		goto out;
	}
	if (w->cmd == -1)
		goto out;
	(void)wpa_ask(w->cmd, "REMOVE_NETWORK all", re, sizeof(re));
	w->id = -1;
	if (r.u.join.kind == BUS_WIFI_JOIN_NONE) {
		link_say(w, BUS_WIFI_LINK_OFF);
		goto out;
	}
	/*
	 * A step that fails leaves no network made and says the link off: the
	 * dom0 sends its choice again at the next scan.
	 */
	if (wpa_ask(w->cmd, "ADD_NETWORK", re, sizeof(re)) < 0 ||
	    (id = wpa_id(re)) < 0 ||
	    net_wifi_join_cmds(&r.u.join, id, cmd, &n) != 0) {
		link_say(w, BUS_WIFI_LINK_OFF);
		goto out;
	}
	for (ok = 1, i = 0; ok && i < n; i++)
		ok = wpa_ask(w->cmd, cmd[i], re, sizeof(re)) > 0 &&
		    strncmp(re, "OK", 2) == 0;
	(void)snprintf(re, sizeof(re), "SELECT_NETWORK %d", id);
	if (!ok || wpa_ask(w->cmd, re, re, sizeof(re)) <= 0 ||
	    strncmp(re, "OK", 2) != 0) {
		(void)wpa_ask(w->cmd, "REMOVE_NETWORK all", re, sizeof(re));
		link_say(w, BUS_WIFI_LINK_OFF);
		goto out;
	}
	w->id = id;
	memset(&w->want, 0, sizeof(w->want));
	memcpy(w->want.ssid, r.u.join.ssid, r.u.join.ssid_len);
	w->want.ssid_len = (uint8_t)r.u.join.ssid_len;
	w->want.sec = r.u.join.kind == BUS_WIFI_JOIN_SAE ?
	    BUS_WIFI_SEC_SAE : BUS_WIFI_SEC_PSK;
	w->want.signal = -127;
	link_say(w, BUS_WIFI_LINK_JOINING);
out:
	explicit_bzero(cmd, sizeof(cmd));
	explicit_bzero(&r, sizeof(r));
}

int
guest_wifi_reaped(struct guest_wifi *w, pid_t pid, int st, uint64_t now)
{
	char	line[64];

	if (pid == -1 || pid != w->pid)
		return (0);
	w->pid = -1;
	/* radio_off's end, the radio on again since or not: no crash. */
	if (pid == w->killed) {
		w->killed = -1;
		return (1);
	}
	wpa_close(w);
	w->next = now + ((uint64_t)GUEST_WPA_RETRY_MS <<
	    MIN(w->ends, GUEST_WPA_BACKOFF));
	w->ends++;
	link_say(w, BUS_WIFI_LINK_OFF);
	if (WIFSIGNALED(st))
		(void)snprintf(line, sizeof(line), "net: wifi: the supplicant "
		    "ended: signal %d\n", WTERMSIG(st));
	else
		(void)snprintf(line, sizeof(line), "net: wifi: the supplicant "
		    "ended: status %d\n", WEXITSTATUS(st));
	guest_say(line);
	return (1);
}
