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

#ifndef _SESSION_NET_WIFI_H_
#define _SESSION_NET_WIFI_H_

/*
 * net_wifi -- the net VM's words with its wpa_supplicant
 * alone: its scan's text read into the
 * bus's record, and the dom0's one choice made the supplicant's network
 * commands.  Pure: the agent owns the control socket.  Nothing here logs
 * an SSID, a scan or a key.
 */

#include <stddef.h>

#include "lib/libbus/bus_msg.h"

/*
 * SCAN_RESULTS' text ("bssid / frequency / signal level / flags / ssid"
 * and a line a BSS) into ws: one network an SSID, its strongest BSS's
 * signal and every security its BSSes offer, the strongest first, at
 * most BUS_WIFI_SCAN_MAX; an SSID decoded as the supplicant encodes it
 * (\xNN, \\, \", \e, \n, \r, \t), one past 32 bytes or that does not
 * decode, and a line that does not parse, passed by.  0, or -1 for a
 * text with no header.
 */
int	net_wifi_scan_parse(const char *text, struct bus_net_wifi_scan *ws);

/*
 * The supplicant's commands for network id from j, a valid JOIN not
 * NONE, into cmd[0..*n), each NUL-terminated in NET_WIFI_CMD bytes: its
 * SSID in hex, a directed probe for a hidden one, then WPA2-PSK with
 * its PMK in hex and management frames protected where offered, or
 * WPA3-SAE with its password, them required and hash-to-element allowed
 * beside hunting-and-pecking (the supplicant's global sae_pwe, 2).  0, or
 * -1 for a j it
 * cannot say.  The caller wipes cmd: it holds the key.
 */
#define NET_WIFI_CMD	256
#define NET_WIFI_CMDS	6
int	net_wifi_join_cmds(const struct bus_net_wifi_join *j, int id,
	    char cmd[NET_WIFI_CMDS][NET_WIFI_CMD], size_t *n);

#endif
