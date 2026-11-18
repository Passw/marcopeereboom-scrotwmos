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

/* A slot's SSID and keys go whole into the bus's JOIN and back. */
_Static_assert(KEYS_WIFI_SSID_MAX == BUS_WIFI_SSID_MAX &&
    KEYS_WIFI_PMK_LEN == BUS_WIFI_PMK_LEN &&
    KEYS_WIFI_PASS_MAX <= BUS_WIFI_KEY_MAX &&
    KEYS_WIFI_PASS_MIN == BUS_WIFI_KEY_MIN, "the Wi-Fi sizes agree");

int
mon_wifi_slot(const struct keys_wifi list[KEYS_WIFI_SLOTS],
    const uint8_t *ssid, size_t len)
{
	int	i;

	for (i = 0; len != 0 && i < KEYS_WIFI_SLOTS; i++)
		if (bus_wifi_ssid_cmp(list[i].ssid, list[i].ssid_len, ssid,
		    len) == 0)
			return (i);
	return (-1);
}

/*
 * j for slot w, as it was saved: SAE with its password, or PSK with its
 * PMK.  Never the scan's say: a net VM that marks a WPA2 network SAE
 * gets no passphrase.  0, or -1.
 */
static int
join_of(const struct keys_wifi *w, struct bus_net_wifi_join *j)
{
	memset(j, 0, sizeof(*j));
	memcpy(j->ssid, w->ssid, w->ssid_len);
	j->ssid_len = w->ssid_len;
	j->flags = (w->flags & KEYS_WIFI_HIDDEN) != 0 ? BUS_WIFI_HIDDEN : 0;
	if ((w->flags & KEYS_WIFI_SAE) != 0) {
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

/* Whether the SSID of len bytes is in g, and, when put, put there. */
static int
given(struct mon_wifi_given *g, const uint8_t *ssid, size_t len, int put)
{
	size_t	i;

	for (i = 0; i < g->n; i++)
		if (bus_wifi_ssid_cmp(g->net[i].ssid, g->net[i].len, ssid,
		    len) == 0)
			return (1);
	if (put && g->n < sizeof(g->net) / sizeof(g->net[0])) {
		memcpy(g->net[g->n].ssid, ssid, len);
		g->net[g->n++].len = len;
	}
	return (0);
}

void
mon_wifi_given_add(struct mon_wifi_given *g, const uint8_t *ssid,
    size_t len)
{
	if (len != 0 && len <= KEYS_WIFI_SSID_MAX)
		(void)given(g, ssid, len, 1);
}

/*
 * j for slot w, if the boot may send it (g): one sent already, or, under
 * the cap, a new one, counted once its key derives.  1 sent; 0 passed
 * by, j zeros; -1 a slot that does not derive.
 */
static int
send_of(struct mon_wifi_given *g, const struct keys_wifi *w,
    struct bus_net_wifi_join *j)
{
	int	had = given(g, w->ssid, w->ssid_len, 0);

	if (!had && g->sent >= MON_WIFI_GIVEN) {
		g->refused = 1;
		return (0);
	}
	if (join_of(w, j) != 0)
		return (-1);
	if (!had) {
		(void)given(g, w->ssid, w->ssid_len, 1);
		g->sent++;
	}
	return (1);
}

int
mon_wifi_choose(const struct keys_wifi list[KEYS_WIFI_SLOTS],
    const struct bus_net_wifi_scan *scan, const uint8_t *want,
    size_t want_len, struct mon_wifi_given *g, struct bus_net_wifi_join *j)
{
	uint64_t	i;
	int		k, rc, pick;

	memset(j, 0, sizeof(*j));
	/* F5's pick is the operator's: sent past the cap.  Hidden, by name. */
	if ((k = mon_wifi_slot(list, want, want_len)) >= 0 &&
	    (list[k].flags & KEYS_WIFI_HIDDEN) != 0) {
		mon_wifi_given_add(g, want, want_len);
		return (send_of(g, &list[k], j) < 0 ? -1 : 0);
	}
	/*
	 * The scan is the strongest first: F5's pick, then the first the
	 * list names, each that offers the security it was saved with.
	 */
	for (pick = want_len != 0; pick >= 0; pick--)
		for (i = 0; i < scan->n && i < BUS_WIFI_SCAN_MAX; i++) {
			if ((k = mon_wifi_slot(list, scan->net[i].ssid,
			    scan->net[i].ssid_len)) < 0 ||
			    (pick && bus_wifi_ssid_cmp(list[k].ssid,
			    list[k].ssid_len, want, want_len) != 0) ||
			    (scan->net[i].sec & ((list[k].flags &
			    KEYS_WIFI_SAE) != 0 ? BUS_WIFI_SEC_SAE :
			    BUS_WIFI_SEC_PSK)) == 0)
				continue;
			if (pick)
				mon_wifi_given_add(g, want, want_len);
			if ((rc = send_of(g, &list[k], j)) != 0)
				return (rc < 0 ? -1 : 0);
		}
	for (k = 0; k < KEYS_WIFI_SLOTS; k++)
		if (list[k].ssid_len != 0 &&
		    (list[k].flags & KEYS_WIFI_HIDDEN) != 0 &&
		    (rc = send_of(g, &list[k], j)) != 0)
			return (rc < 0 ? -1 : 0);
	return (0);
}
