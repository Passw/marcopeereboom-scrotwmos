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

#ifndef _SESSION_MON_WIFI_H_
#define _SESSION_MON_WIFI_H_

/*
 * mon_wifi -- the dom0's one Wi-Fi choice: the world's networks, its sealed
 * record's (keys.h, KEYS_WIFI_SLOTS), matched against the net VM's scan, and
 * the one it is to join sent with its key -- WPA3's password where both the
 * network and the record allow it, else WPA2's PMK, never a WPA2
 * passphrase.  Pure; nothing said.
 */

#include "lib/libbus/bus_msg.h"
#include "lib/libkeys/keys.h"

/* The slot of list that names the SSID of len bytes (1 or more), or -1. */
int	mon_wifi_slot(const struct keys_wifi list[KEYS_WIFI_SLOTS],
	    const uint8_t *ssid, size_t len);

/*
 * The networks whose keys went to the net VM this boot, by SSID: a net
 * VM that forges scans would learn, from which saved network it is sent,
 * the world's places and each one's key.  A scan has MON_WIFI_GIVEN new
 * networks sent until the record is zeroed -- the caller's, at the
 * operator's unlock after a wake -- a rate, not a bound; past it, a
 * network not sent already is not sent until the operator names it in
 * F5, Enter on it or its passphrase typed (mon_wifi_choose's pick,
 * mon_wifi_given_add).
 */
#define MON_WIFI_GIVEN	3
struct mon_wifi_given {
	struct {
		uint8_t		ssid[KEYS_WIFI_SSID_MAX];
		size_t		len;
	}		 net[MON_WIFI_GIVEN + KEYS_WIFI_SLOTS];
	size_t		 n;		/* in net, F5's too */
	size_t		 sent;		/* the scans' new ones, to the cap */
	int		 refused;	/* one was not sent: said once */
};

/* The SSID of len bytes, saved in F5: sent from now, past the cap. */
void	mon_wifi_given_add(struct mon_wifi_given *g, const uint8_t *ssid,
	    size_t len);

/*
 * The JOIN for the list against the scan, into j: F5's pick, the SSID
 * want of want_len bytes (0 none), when the list names it and the scan
 * offers it as it was saved, or it was saved hidden, given (g) past the
 * cap: the operator named it; else the strongest network
 * of the scan the list names (SSID for SSID) that offers the security
 * the slot was saved with, WPA3 (SAE) or WPA2 (PSK); with none seen, the
 * first hidden one of the list, by name, as it was saved -- each one
 * given (g) or, under the cap, given now, else passed by.  j NONE, all
 * zeros, when the list names nothing the scan offers and none is hidden.
 * 0, or -1 for a slot that does not derive (j zeros).  The caller wipes j.
 */
int	mon_wifi_choose(const struct keys_wifi list[KEYS_WIFI_SLOTS],
	    const struct bus_net_wifi_scan *scan, const uint8_t *want,
	    size_t want_len, struct mon_wifi_given *g,
	    struct bus_net_wifi_join *j);

#endif
