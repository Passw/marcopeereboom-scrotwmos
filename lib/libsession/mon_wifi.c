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

#include "lib/libsession/mon_wifi.h"

#include <string.h>

/* The slot of list that names n, or -1. */
static int
named(const struct keys_wifi list[KEYS_WIFI_SLOTS],
    const struct bus_wifi_net *n)
{
	int	i;

	for (i = 0; i < KEYS_WIFI_SLOTS; i++)
		if (list[i].ssid_len != 0 && list[i].ssid_len == n->ssid_len &&
		    memcmp(list[i].ssid, n->ssid, n->ssid_len) == 0)
			return (i);
	return (-1);
}

/* j for slot w: SAE with its password, or PSK with its PMK.  0, or -1. */
static int
join_of(const struct keys_wifi *w, int sae, int hidden,
    struct bus_net_wifi_join *j)
{
	memset(j, 0, sizeof(*j));
	memcpy(j->ssid, w->ssid, w->ssid_len);
	j->ssid_len = w->ssid_len;
	j->flags = hidden ? BUS_WIFI_HIDDEN : 0;
	if (sae) {
		j->kind = BUS_WIFI_JOIN_SAE;
		j->key_len = strlen(w->pass);
		memcpy(j->key, w->pass, j->key_len);
		return (0);
	}
	j->kind = BUS_WIFI_JOIN_PSK;
	j->key_len = BUS_WIFI_PMK_LEN;
	if (keys_wifi_pmk(w, j->key) != 0) {
		explicit_bzero(j, sizeof(*j));
		return (-1);
	}
	return (0);
}

int
mon_wifi_choose(const struct keys_wifi list[KEYS_WIFI_SLOTS],
    const struct bus_net_wifi_scan *scan, struct bus_net_wifi_join *j)
{
	uint64_t	i;
	int		k;

	memset(j, 0, sizeof(*j));
	/* The scan is the strongest first: the first the list names. */
	for (i = 0; i < scan->n && i < BUS_WIFI_SCAN_MAX; i++) {
		if ((k = named(list, &scan->net[i])) < 0 ||
		    (scan->net[i].sec & (BUS_WIFI_SEC_SAE | BUS_WIFI_SEC_PSK)) ==
		    0)
			continue;
		return (join_of(&list[k], (scan->net[i].sec &
		    BUS_WIFI_SEC_SAE) != 0, (list[k].flags & KEYS_WIFI_HIDDEN) !=
		    0, j));
	}
	for (k = 0; k < KEYS_WIFI_SLOTS; k++)
		if (list[k].ssid_len != 0 &&
		    (list[k].flags & KEYS_WIFI_HIDDEN) != 0)
			return (join_of(&list[k], 0, 1, j));
	return (0);
}
