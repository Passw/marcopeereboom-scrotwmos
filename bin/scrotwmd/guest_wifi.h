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

#ifndef _GUEST_WIFI_H_
#define _GUEST_WIFI_H_

/*
 * guest_wifi -- the net VM's supplicant, its PID 1's: started on the Wi-Fi
 * card when the net VM has one, the card and it in a network namespace of
 * their own, chrooted to a directory of /dev/urandom alone as _wpa with
 * NET_ADMIN and NET_RAW alone, under a filter of the calls it was measured to
 * make, its output never read (it names networks); its control socket asked
 * to scan, its scans and its link sent to the agent (net_agent_rec), the
 * dom0's one choice from the agent made its network.  Nothing here logs an
 * SSID, a scan or a key.
 */

#include <sys/types.h>

#include <net/if.h>
#include <stdint.h>

#include "lib/libbus/bus_msg.h"

struct net_agent_rec;

#define GUEST_WPA_PROG		"/wpa_supplicant"
#define GUEST_WPA_ROOT		"/var/wpa"	/* its chroot */
#define GUEST_WPA_CTRL		"/c"		/* its control dir, in it */
#define GUEST_WPA_SCAN_MS	30000		/* a scan this often */
#define GUEST_WPA_RETRY_MS	5000		/* a start after its end */
#define GUEST_WPA_BACKOFF	6		/* to 2^6 times that, ends on end */
#define GUEST_WPA_UID		124		/* _wpa, uid and gid; _ntp 123 */
#define GUEST_WPA_UPLINK	"wifi0"		/* the router's, on the card */

struct guest_wifi {
	char			 ifname[IFNAMSIZ];	/* "": no card */
	int			 afd;		/* the agent's Wi-Fi socket */
	int			 ns;		/* the radio's namespace; -1 */
	int			 home;		/* the router's, PID 1's; -1 */
	pid_t			 pid;		/* the supplicant; -1 none */
	int			 cmd;		/* its control socket; -1 */
	int			 ev;		/* its events, attached; -1 */
	int			 id;		/* the network made; -1 */
	uint64_t		 next;		/* the next start or scan, ms */
	unsigned int		 ends;		/* since its link was last up */
	int			 off;		/* the radio off, as F5 asked */
	pid_t			 killed;	/* the supplicant radio_off killed; -1 */
	uint64_t		 mode;		/* the uplink's, BUS_NET_MODE_* */
	int			 devvm_first;	/* and dev.vm's link first */
	struct bus_net_wifi_link link;		/* the state last sent */
	struct bus_wifi_net	 want;		/* the network chosen */
};

/*
 * For the card ifname ("" none) and the agent's socket afd: the card
 * moved to its own namespace, GUEST_WPA_UPLINK on it the router's.  0,
 * or -1, errno set.
 */
int	guest_wifi_init(struct guest_wifi *w, const char *ifname, int afd);
/*
 * The card's own counters, F5's (net_agent_count), read in the radio's
 * namespace, PID 1 there for the read alone: 0, or -1 with *c zeros.
 */
int	guest_wifi_count(const struct guest_wifi *w, struct bus_net_count *c);
/*
 * On PID 1's tick, at now (ms): the supplicant started, after a pause
 * past its end of GUEST_WPA_RETRY_MS, doubled for each end since its link
 * was last up, to GUEST_WPA_BACKOFF doublings: a crash in its parsers,
 * reached from the air, is not tried again at once; its sockets opened
 * once it serves them; a scan asked each GUEST_WPA_SCAN_MS.
 */
void	guest_wifi_tick(struct guest_wifi *w, uint64_t now);
/* Its events readable on ev: a scan's results or the link sent on. */
void	guest_wifi_event(struct guest_wifi *w);
/*
 * The agent's record r, read on afd: the dom0's choice made, or none.
 * r, a JOIN's key in it, the caller's to wipe.
 */
void	guest_wifi_agent(struct guest_wifi *w, const struct net_agent_rec *r);
/*
 * Whether pid, reaped with status st at now (ms), was the supplicant's:
 * its sockets closed, its status said.
 */
int	guest_wifi_reaped(struct guest_wifi *w, pid_t pid, int st,
	    uint64_t now);

#endif
