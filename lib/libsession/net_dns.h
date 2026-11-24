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
 * net_dns -- which resolver the switch's clients are sent to.  The net VM's
 * PID 1 decides; net_nat_dns writes the decision into the kernel.  The
 * operator's net_dns first, else the lease's first DNS server that one check
 * accepts, else none.  A dom0 that holds the lease decides the same for its
 * nat clients; a byol monitor, and swmtool vmnat for its bridges' guests,
 * take the host's resolver file's servers as the lease's (net_dns_host).
 * No DNS is parsed here or anywhere in the net VM.
 */

#ifndef _NET_DNS_H_
#define _NET_DNS_H_

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

struct net_dhcp;
struct stat;
struct net_dhcp_lease;

/*
 * Whether a (host order) may be the clients' resolver: not 0/8, 127/8,
 * 224/4 and up, 169.254/16 (AWS's resolver among them: name another
 * with net_dns) or the client block; and, with a lease, not its own
 * address nor its subnet's network or broadcast address.  1 or 0.
 */
int	net_dns_ok(uint32_t a, const struct net_dhcp_lease *l);

/*
 * Why a may be no clients' resolver whatever the lease, net_dns_ok's
 * first check, in words for the log ("a loopback stub alone",
 * "link-local", ...); NULL when it may be.
 */
const char	*net_dns_why(uint32_t a);

/*
 * Whether a key the uplink's config file alone may give -- net_dns,
 * net_ntp -- was read as it must be: found is conf_early's result for
 * the key (1, 0 or -1) and st the file it read; uplink whether the
 * uplink's key was read, from upst.  0: none wanted -- absent, or no
 * uplink; -1: refused -- read twice, or from another file than the
 * uplink's; 1: its value is to be read.
 */
int	net_conf_with_uplink(int found, const struct stat *st, int uplink,
	    const struct stat *upst);

/*
 * net_dns as the config gives it, decided for the monitor: found is
 * conf_early's result for the key (1, 0 or -1), v its value and st the
 * file it read; uplink whether its router's key was read, from upst (the
 * monitor passes 1 and st: the key alone decides).  0: none -- absent, or with no such key
 * (the caller says so); 1 with *a, host order: one address that passes
 * net_dns_ok, read from that key's own file; -1: anything else, and the
 * monitor starts no trunk and takes no lease.
 */
int	net_dns_conf(int found, const char *v, const struct stat *st,
	    int uplink, const struct stat *upst, uint32_t *a);

/*
 * The resolver wanted now: conf (net_dns, host order; 0 unset) when it
 * passes net_dns_ok against the applied lease, if any -- and 0, never the
 * lease's server, when it does not; with no conf, the applied lease's
 * first DNS server that passes, else 0.  *refused is the first address
 * refused on the way (0: none), for the log.
 */
uint32_t	net_dns_want(uint32_t conf, const struct net_dhcp *nd,
		    uint32_t *refused);

/*
 * net_dns_want's choice against the lease l (NULL: none held), for a
 * caller that holds l before it is applied -- dom0's apply.
 */
uint32_t	net_dns_pick(uint32_t conf, const struct net_dhcp_lease *l,
		    uint32_t *refused);

/*
 * The host's resolver file: etc/resolv.conf under root, a directory's
 * descriptor, as the host finds it -- a link followed inside root, never
 * a magic link -- and a regular file, judged by an O_PATH descriptor
 * before anything else opens it (a FIFO would block a read's open).  Its
 * descriptor, opened with flags (O_PATH to bind, O_RDONLY to read: the
 * same inode again, through /proc/self/fd), or -1.  A byol monitor
 * reads it (net_dns_host).
 */
int	net_dns_host_open(int root, int flags);

/*
 * A resolver file's name servers, from its n bytes at buf, into l, zeroed
 * first: each "nameserver" line's IPv4 address, network order, in the
 * file's order, NET_DHCP_DNS_MAX at most; an IPv6 one or one not an
 * address skipped.  l holds no address, so net_dns_pick holds each
 * server to net_dns_ok alone.
 */
void	net_dns_host_parse(const char *buf, size_t n,
	    struct net_dhcp_lease *l);

/*
 * The host's resolver file under root (net_dns_host_open) read into l
 * (net_dns_host_parse): its first NET_DNS_HOST_MAX bytes, a last line
 * the limit cuts dropped.  0, or -1 with errno: none, not a regular file
 * (EINVAL), or unread.
 */
#define NET_DNS_HOST_MAX	8192
int	net_dns_host(int root, struct net_dhcp_lease *l);

/*
 * Where a change of the host's /etc/resolv.conf shows, for its watch:
 * link the file's link text as readlink gives it (NULL: not a link) --
 * an absolute one from the root, a relative one from /etc, folded by the
 * kernel when watched -- split into its directory, dir (dlen bytes), and
 * its last name, name (nlen).  The link's text, not the file it reaches,
 * so a target not there yet, or replaced by rename, is still watched.
 * Its first hop alone.  0, or -1: no last name, or it does not fit.
 */
int	net_dns_host_watch(const char *link, char *dir, size_t dlen,
	    char *name, size_t nlen);

/*
 * The host's /etc/resolv.conf watched by inotify, a byol monitor's for
 * its nat clients and swmtool vmnat's for its bridges' guests: /etc, and
 * the directory its link's text names (net_dns_host_watch) -- its nearest
 * ancestor while it is not made, for the name below, so each directory
 * made down the path is heard -- so a file written in place, one
 * replaced by rename and a link turned to another target are all heard.
 * A read is due NET_DNS_HOSTW_SETTLE_MS after the last event: a file
 * written in steps is read once, whole.
 */
#define NET_DNS_HOSTW_SETTLE_MS	250
struct net_dns_hostw {
	int	fd;			/* inotify, non-blocking; -1: none */
	int	etc;			/* /etc's watch */
	int	dir;			/* the link's directory's; -1: none */
	char	name[NAME_MAX + 1];	/* the name watched for in it */
};
#define NET_DNS_HOSTW_INIT	{ -1, -1, -1, "" }

/* The inotify and /etc's watch.  0, or -1 with errno, w->fd -1. */
int	net_dns_hostw_open(struct net_dns_hostw *w);

/*
 * The link's directory's watch, as its text names it now, or its nearest
 * ancestor's; none for a file.  Before each read: the link may have
 * turned, or a directory been made.
 */
void	net_dns_hostw_follow(struct net_dns_hostw *w);

/*
 * The watch's events, read till none is left: 1 when one is the file's
 * (or the link's directory's watch went, or events were lost) and a read
 * is due; 0 when none is.
 */
int	net_dns_hostw_event(struct net_dns_hostw *w);

/*
 * The host's resolver now (host order): the first server of /etc/
 * resolv.conf net_dns_pick takes (net_dns_host), one in net/mask (host
 * order; mask 0: none) skipped -- the guests' bridges' block, whose
 * replies never pass its DNAT back.  0 when none: *refused the first
 * refused (0: none), why what else, for the log ("" none).
 */
uint32_t	net_dns_host_pick(uint32_t net, uint32_t mask,
		    uint32_t *refused, char *why, size_t len);

/*
 * Bring the resolver in force (*in_force, host order; 0 none) to want:
 * nothing when they match (0); else apply(want, arg) -- net_nat_dns, with
 * its ports and uplink in arg -- and on its success *in_force = want (1);
 * on its failure -1, *in_force as it was.
 */
int	net_dns_serve(uint32_t want, uint32_t *in_force,
	    int (*apply)(uint32_t, void *), void *arg);

#endif
