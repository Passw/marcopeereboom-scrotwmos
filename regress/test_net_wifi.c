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
 * test_net_wifi -- the net VM's words with its supplicant (net_wifi.h):
 * a scan's text, as wpa_supplicant 2.11 prints it, read into the bus's
 * record; the dom0's choice made its network commands.
 */

#include "lib/libsession/net_wifi.h"
#include "tally.h"

#include <stdio.h>
#include <string.h>

static const char	scan[] =
    "bssid / frequency / signal level / flags / ssid\n"
    "aa:bb:cc:00:00:01\t2412\t-71\t[WPA2-PSK-CCMP][ESS]\thome\n"
    "aa:bb:cc:00:00:02\t5180\t-48\t[RSN-SAE-CCMP][ESS]\thome\n"
    "aa:bb:cc:00:00:03\t2437\t-60\t[ESS]\tcaf\\xc3\\xa9 \\\"open\\\"\n"
    "aa:bb:cc:00:00:04\t2462\t-80\t[WPA2-EAP-CCMP][ESS]\twork\n"
    "aa:bb:cc:00:00:05\t2462\t-90\t[WPA2-PSK-CCMP][ESS]\t\n"
    "aa:bb:cc:00:00:08\t2462\t-95\t[RSN-SAE-CCMP][ESS]\t\\x00\\x00\\x00\\x00\n"
    "aa:bb:cc:00:00:06\t2462\t-30\t[ESS]\t\\q bad\n"
    "junk\n"
    "aa:bb:cc:00:00:07\t2462\t-55\t[WPA2-PSK-CCMP][ESS]\t"
    "0123456789abcdef0123456789abcdefX\n";

int
main(void)
{
	struct bus_net_wifi_scan	ws;
	struct bus_net_wifi_join	j;
	char				cmd[NET_WIFI_CMDS][NET_WIFI_CMD];
	size_t				n;

	tally_plan(9);
	tally_check(net_wifi_scan_parse(scan, &ws) == 0 &&
	    bus_msg_validate_net_wifi_scan(&ws) == 0 && ws.n == 5,
	    "scan: five networks, each one an SSID or a hidden security; a "
	    "bad escape, a long SSID and junk passed by; a record the bus "
	    "takes");
	tally_check(ws.net[0].ssid_len == 4 &&
	    memcmp(ws.net[0].ssid, "home", 4) == 0 &&
	    ws.net[0].signal == -48 &&
	    ws.net[0].sec == (BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE),
	    "scan: home its strongest BSS, both its BSSes' security, first");
	tally_check(ws.net[1].ssid_len == 12 &&
	    memcmp(ws.net[1].ssid, "caf\xc3\xa9 \"open\"", 12) == 0 &&
	    ws.net[1].sec == BUS_WIFI_SEC_OPEN,
	    "scan: an escaped SSID decoded, open");
	tally_check(ws.net[2].sec == BUS_WIFI_SEC_OTHER &&
	    ws.net[3].ssid_len == 0 && ws.net[3].sec == BUS_WIFI_SEC_PSK &&
	    ws.net[4].ssid_len == 0 && ws.net[4].sec == BUS_WIFI_SEC_SAE &&
	    ws.net[4].signal == -95,
	    "scan: enterprise is other; two hidden networks kept, last, one "
	    "named with zeros, each its own security");
	tally_check(net_wifi_scan_parse("bssid / frequency / signal level / "
	    "flags / ssid", &ws) == 0 && ws.n == 0 &&
	    net_wifi_scan_parse("FAIL\n", &ws) == -1,
	    "scan: none found; no header, refused");

	memset(&j, 0, sizeof(j));
	j.kind = BUS_WIFI_JOIN_PSK;
	j.flags = BUS_WIFI_HIDDEN;
	j.ssid_len = 4;
	memcpy(j.ssid, "home", 4);
	j.key_len = BUS_WIFI_PMK_LEN;
	memset(j.key, 0xab, BUS_WIFI_PMK_LEN);
	tally_check(net_wifi_join_cmds(&j, 0, cmd, &n) == 0 && n == 5 &&
	    strcmp(cmd[0], "SET_NETWORK 0 ssid 686f6d65") == 0 &&
	    strcmp(cmd[1], "SET_NETWORK 0 scan_ssid 1") == 0 &&
	    strcmp(cmd[2], "SET_NETWORK 0 key_mgmt WPA-PSK") == 0 &&
	    strncmp(cmd[3], "SET_NETWORK 0 psk abababab", 26) == 0 &&
	    strlen(cmd[3]) == 18 + 64 &&
	    strcmp(cmd[4], "SET_NETWORK 0 ieee80211w 1") == 0,
	    "join: WPA2, hidden: its SSID in hex, a directed probe, its PMK");
	memset(&j, 0, sizeof(j));
	j.kind = BUS_WIFI_JOIN_SAE;
	j.ssid_len = 4;
	memcpy(j.ssid, "home", 4);
	j.key_len = 10;
	memcpy(j.key, "pa\"ss word", 10);
	tally_check(net_wifi_join_cmds(&j, 3, cmd, &n) == 0 && n == 5 &&
	    strcmp(cmd[1], "SET_NETWORK 3 key_mgmt SAE") == 0 &&
	    strcmp(cmd[2], "SET_NETWORK 3 sae_password \"pa\"ss word\"") ==
	    0 && strcmp(cmd[3], "SET_NETWORK 3 ieee80211w 2") == 0 &&
	    strcmp(cmd[4], "SET sae_pwe 2") == 0,
	    "join: WPA3: its password quoted whole, protection required, "
	    "hash-to-element allowed");
	j.key_len = 7;
	tally_check(net_wifi_join_cmds(&j, 3, cmd, &n) == -1 && n == 0,
	    "join: a record the bus refuses, no command");
	memset(&j, 0, sizeof(j));
	tally_check(net_wifi_join_cmds(&j, 0, cmd, &n) == -1,
	    "join: none is no network to say");
	explicit_bzero(cmd, sizeof(cmd));
	return (tally_done());
}
