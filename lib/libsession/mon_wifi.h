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
 * mon_wifi -- the dom0's one Wi-Fi choice
 * #open-devroute): the world's networks, its sealed record's
 * (keys.h, KEYS_WIFI_SLOTS), matched against the net VM's scan, and the
 * one it is to join sent with its key -- WPA3's password where both the
 * network and the record allow it, else WPA2's PMK, never a WPA2
 * passphrase.  Pure; nothing said.
 */

#include "lib/libbus/bus_msg.h"
#include "lib/libkeys/keys.h"

/* The slot of list that names the SSID of len bytes (1 or more), or -1. */
int	mon_wifi_slot(const struct keys_wifi list[KEYS_WIFI_SLOTS],
	    const uint8_t *ssid, size_t len);

/*
 * The JOIN for the list against the scan, into j: the strongest network
 * of the scan the list names (SSID for SSID) that offers the security
 * the slot was saved with, WPA3 (SAE) or WPA2 (PSK); with none seen, the
 * first hidden one of the list, by name, as it was saved.  j NONE, all
 * zeros, when the list names nothing the scan offers and none is hidden.
 * 0, or -1 for a slot that does not derive (j zeros).  The caller wipes j.
 */
int	mon_wifi_choose(const struct keys_wifi list[KEYS_WIFI_SLOTS],
	    const struct bus_net_wifi_scan *scan,
	    struct bus_net_wifi_join *j);

#endif
