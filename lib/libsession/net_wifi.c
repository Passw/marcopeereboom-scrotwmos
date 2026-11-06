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

#include "lib/libsession/net_wifi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCAN_HEADER	"bssid / frequency / signal level / flags / ssid"

static int
hex(int c)
{
	if (c >= '0' && c <= '9')
		return (c - '0');
	if (c >= 'a' && c <= 'f')
		return (c - 'a' + 10);
	if (c >= 'A' && c <= 'F')
		return (c - 'A' + 10);
	return (-1);
}

/*
 * An SSID as printf_encode wrote it, s to its end e, into n: 0, or -1.
 * A name of zeros hides the network as an empty one does: length 0.
 */
static int
ssid_decode(const char *s, const char *e, struct bus_wifi_net *n)
{
	size_t	i;
	int	hi, lo, c;

	n->ssid_len = 0;
	while (s < e) {
		c = (unsigned char)*s++;
		if (c == '\\') {
			if (s == e)
				return (-1);
			switch (c = *s++) {
			case '\\':
			case '"':
				break;
			case 'e':
				c = 0x1b;
				break;
			case 'n':
				c = '\n';
				break;
			case 'r':
				c = '\r';
				break;
			case 't':
				c = '\t';
				break;
			case 'x':
				if (e - s < 2 || (hi = hex(s[0])) < 0 ||
				    (lo = hex(s[1])) < 0)
					return (-1);
				c = hi << 4 | lo;
				s += 2;
				break;
			default:
				return (-1);
			}
		}
		if (n->ssid_len == BUS_WIFI_SSID_MAX)
			return (-1);
		n->ssid[n->ssid_len++] = (uint8_t)c;
	}
	for (i = 0; i < n->ssid_len && n->ssid[i] == 0; i++)
		;
	if (i == n->ssid_len)
		n->ssid_len = 0;
	return (0);
}

/* The security a BSS's flags offer, BUS_WIFI_SEC_*. */
static uint8_t
sec_of(const char *f, const char *e)
{
	char	b[256];
	size_t	len = (size_t)(e - f);
	uint8_t	sec = 0;

	if (len >= sizeof(b))
		len = sizeof(b) - 1;
	memcpy(b, f, len);
	b[len] = '\0';
	if (strstr(b, "PSK") != NULL)
		sec |= BUS_WIFI_SEC_PSK;
	if (strstr(b, "SAE") != NULL)
		sec |= BUS_WIFI_SEC_SAE;
	if (strstr(b, "EAP") != NULL || strstr(b, "WEP") != NULL ||
	    strstr(b, "OWE") != NULL)
		sec |= BUS_WIFI_SEC_OTHER;
	if (sec == 0 && strstr(b, "WPA") == NULL && strstr(b, "RSN") == NULL)
		sec = BUS_WIFI_SEC_OPEN;
	return (sec != 0 ? sec : BUS_WIFI_SEC_OTHER);
}

/* One BSS's line, s to its end e, into n: 0, or -1. */
static int
bss_parse(const char *s, const char *e, struct bus_wifi_net *n)
{
	const char	*t[5];
	char		 num[8];
	long		 sig;
	int		 k;

	memset(n, 0, sizeof(*n));
	t[0] = s;
	for (k = 1; k < 5; k++) {
		while (s < e && *s != '\t')
			s++;
		if (s == e)
			return (-1);
		t[k] = ++s;
	}
	/* The signal, in dBm: field 3. */
	if (t[3] - t[2] - 1 <= 0 || (size_t)(t[3] - t[2] - 1) >= sizeof(num))
		return (-1);
	memcpy(num, t[2], (size_t)(t[3] - t[2] - 1));
	num[t[3] - t[2] - 1] = '\0';
	sig = strtol(num, NULL, 10);
	n->signal = (int8_t)(sig > 0 ? 0 : sig < -127 ? -127 : sig);
	n->sec = sec_of(t[3], t[4] - 1);
	return (ssid_decode(t[4], e, n));
}

/* The strongest first; of two as strong, by SSID, so a scan's order holds. */
static int
net_cmp(const void *a, const void *b)
{
	const struct bus_wifi_net	*x = a, *y = b;

	if (x->signal != y->signal)
		return (y->signal - x->signal);
	return (bus_wifi_ssid_cmp(x->ssid, x->ssid_len, y->ssid, y->ssid_len));
}

int
net_wifi_scan_parse(const char *text, struct bus_net_wifi_scan *ws)
{
	struct bus_wifi_net	 n;
	const char		*s, *e;
	uint64_t		 i;

	memset(ws, 0, sizeof(*ws));
	if (strncmp(text, SCAN_HEADER, strlen(SCAN_HEADER)) != 0)
		return (-1);
	if ((s = strchr(text, '\n')) == NULL)
		return (0);	/* the header alone: none seen */
	for (s++; *s != '\0'; s = *e != '\0' ? e + 1 : e) {
		if ((e = strchr(s, '\n')) == NULL)
			e = s + strlen(s);
		if (bss_parse(s, e, &n) != 0)
			continue;
		/*
		 * One an SSID: the strongest, every BSS's security.  Hidden
		 * ones are many networks under one empty name: one a security,
		 * so a row's security is a network's, not its neighbors'.
		 */
		for (i = 0; i < ws->n && (bus_wifi_ssid_cmp(ws->net[i].ssid,
		    ws->net[i].ssid_len, n.ssid, n.ssid_len) != 0 ||
		    (n.ssid_len == 0 && ws->net[i].sec != n.sec)); i++)
			;
		if (i < ws->n) {
			ws->net[i].sec |= n.sec;
			if (n.signal > ws->net[i].signal)
				ws->net[i].signal = n.signal;
		} else if (ws->n < BUS_WIFI_SCAN_MAX)
			ws->net[ws->n++] = n;
	}
	qsort(ws->net, (size_t)ws->n, sizeof(ws->net[0]), net_cmp);
	return (0);
}

int
net_wifi_join_cmds(const struct bus_net_wifi_join *j, int id,
    char cmd[NET_WIFI_CMDS][NET_WIFI_CMD], size_t *n)
{
	char	ssid[2 * BUS_WIFI_SSID_MAX + 1], key[2 * BUS_WIFI_PMK_LEN + 1];
	size_t	i;

	*n = 0;
	if (bus_msg_validate_net_wifi_join(j) != 0 ||
	    j->kind == BUS_WIFI_JOIN_NONE || id < 0)
		return (-1);
	for (i = 0; i < j->ssid_len; i++)
		(void)snprintf(ssid + 2 * i, 3, "%02x", j->ssid[i]);
	(void)snprintf(cmd[(*n)++], NET_WIFI_CMD, "SET_NETWORK %d ssid %s",
	    id, ssid);
	if (j->flags & BUS_WIFI_HIDDEN)
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d scan_ssid 1", id);
	if (j->kind == BUS_WIFI_JOIN_PSK) {
		for (i = 0; i < BUS_WIFI_PMK_LEN; i++)
			(void)snprintf(key + 2 * i, 3, "%02x", j->key[i]);
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d key_mgmt WPA-PSK", id);
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d psk %s", id, key);
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d ieee80211w 1", id);
		explicit_bzero(key, sizeof(key));
	} else {
		/* A quoted string to its last quote: one inside it is kept. */
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d key_mgmt SAE", id);
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d sae_password \"%.*s\"", id,
		    (int)j->key_len, (const char *)j->key);
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD,
		    "SET_NETWORK %d ieee80211w 2", id);
		/* Hash-to-element too: a 6 GHz AP takes it alone. */
		(void)snprintf(cmd[(*n)++], NET_WIFI_CMD, "SET sae_pwe 2");
	}
	return (0);
}
