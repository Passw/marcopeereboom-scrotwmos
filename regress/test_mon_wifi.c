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
 * test_mon_wifi -- the dom0's one Wi-Fi choice (mon_wifi.h): the world's
 * list against a scan, and the JOIN it makes.
 */

#include "lib/libsession/mon_wifi.h"
#include "lib/libcompat/strl.h"
#include "tally.h"

#include <string.h>

static void
slot(struct keys_wifi *w, const char *ssid, const char *pass, uint8_t flags)
{
	memset(w, 0, sizeof(*w));
	w->ssid_len = (uint8_t)strlen(ssid);
	memcpy(w->ssid, ssid, w->ssid_len);
	(void)strlcpy(w->pass, pass, sizeof(w->pass));
	w->flags = flags;
}

static void
seen(struct bus_net_wifi_scan *s, const char *ssid, uint8_t sec, int sig)
{
	struct bus_wifi_net	*n = &s->net[s->n++];

	n->ssid_len = (uint8_t)strlen(ssid);
	memcpy(n->ssid, ssid, n->ssid_len);
	n->sec = sec;
	n->signal = (int8_t)sig;
}

int
main(void)
{
	static struct keys_wifi		list[KEYS_WIFI_SLOTS];
	static struct bus_net_wifi_scan	scan;
	static struct bus_net_wifi_join	j;
	static struct mon_wifi_given	g;
	uint8_t				pmk[KEYS_WIFI_PMK_LEN];

	tally_plan(20);
	slot(&list[2], "home", "correct horse", 0);
	slot(&list[5], "cafe", "espresso!", 0);
	seen(&scan, "neighbor", BUS_WIFI_SEC_SAE, -30);
	seen(&scan, "cafe", BUS_WIFI_SEC_PSK, -50);
	seen(&scan, "home", BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE, -60);
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && j.ssid_len == 4 &&
	    memcmp(j.ssid, "cafe", 4) == 0 && j.key_len == BUS_WIFI_PMK_LEN &&
	    keys_wifi_pmk(&list[5], pmk) == 0 &&
	    memcmp(j.key, pmk, sizeof(pmk)) == 0 &&
	    bus_msg_validate_net_wifi_join(&j) == 0,
	    "choose: the strongest the list names, WPA2: its PMK, never the "
	    "passphrase; the unknown stronger one passed by");
	scan.net[1].sec = BUS_WIFI_SEC_OPEN;
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && memcmp(j.ssid, "home", 4) == 0 &&
	    j.key_len == BUS_WIFI_PMK_LEN && keys_wifi_pmk(&list[2], pmk) == 0 &&
	    memcmp(j.key, pmk, sizeof(pmk)) == 0,
	    "choose: an open network of the list passed by; one saved WPA2 "
	    "that offers WPA3 too: its PMK");
	scan.net[2].sec = BUS_WIFI_SEC_SAE;
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_NONE,
	    "choose: one saved WPA2 the scan says is WPA3 alone: passed by, "
	    "its passphrase kept");
	slot(&list[2], "home", "correct horse", KEYS_WIFI_SAE);
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_SAE && memcmp(j.ssid, "home", 4) == 0 &&
	    j.key_len == 13 && memcmp(j.key, "correct horse", 13) == 0 &&
	    bus_msg_validate_net_wifi_join(&j) == 0,
	    "choose: one saved WPA3 that offers it: its password");
	scan.net[2].sec = BUS_WIFI_SEC_PSK;
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_NONE,
	    "choose: one saved WPA3 that offers WPA2 alone: passed by");
	memset(&scan, 0, sizeof(scan));
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_NONE,
	    "choose: none seen and none hidden: NONE");
	slot(&list[9], "attic", "up the stairs", KEYS_WIFI_HIDDEN);
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && (j.flags & BUS_WIFI_HIDDEN) &&
	    memcmp(j.ssid, "attic", 5) == 0,
	    "choose: none seen: the hidden one, asked for by name");
	seen(&scan, "home", BUS_WIFI_SEC_SAE, -80);
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_SAE && !(j.flags & BUS_WIFI_HIDDEN) &&
	    memcmp(j.ssid, "home", 4) == 0,
	    "choose: one seen beats a hidden one");
	memset(list, 0, sizeof(list));
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_NONE, "choose: an empty list: NONE");

	/* cafe, home and attic went this boot: the cap, MON_WIFI_GIVEN. */
	slot(&list[0], "home", "correct horse", 0);
	slot(&list[1], "work", "open plan office", 0);
	slot(&list[3], "lab", "fume hood!", 0);
	memset(&scan, 0, sizeof(scan));
	seen(&scan, "work", BUS_WIFI_SEC_PSK, -40);
	seen(&scan, "lab", BUS_WIFI_SEC_PSK, -50);
	seen(&scan, "home", BUS_WIFI_SEC_PSK, -90);
	tally_check(MON_WIFI_GIVEN == 3 && g.sent == 3 &&
	    mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && memcmp(j.ssid, "home", 4) == 0 &&
	    g.refused == 1,
	    "choose: past the cap, saved networks not sent yet passed by "
	    "(the forged scan's probe), one sent already still sent");
	scan.n = 2;
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_NONE,
	    "choose: past the cap, none sent already: NONE");
	slot(&list[4], "cellar", "under the stairs", KEYS_WIFI_HIDDEN);
	scan.n = 0;
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_NONE,
	    "choose: past the cap, a hidden one not sent yet: NONE");
	memset(&list[4], 0, sizeof(list[4]));
	scan.n = 2;
	mon_wifi_given_add(&g, (const uint8_t *)"lab", 3);
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && memcmp(j.ssid, "lab", 3) == 0,
	    "choose: one F5 names is sent, past the cap");
	mon_wifi_given_add(&g, (const uint8_t *)"work", 4);
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && memcmp(j.ssid, "work", 4) == 0 &&
	    g.n == 5 && g.sent == 3,
	    "choose: a second F5 save past the cap: sent, the first kept");
	memset(&g, 0, sizeof(g));
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == 0 &&
	    j.kind == BUS_WIFI_JOIN_PSK && memcmp(j.ssid, "work", 4) == 0 &&
	    g.n == 1, "choose: a wake starts the count again");
	/* F5's pick, Enter on a saved network: work -40, lab -50 seen. */
	g.sent = MON_WIFI_GIVEN;
	tally_check(mon_wifi_choose(list, &scan, (const uint8_t *)"lab", 3,
	    &g, &j) == 0 && j.kind == BUS_WIFI_JOIN_PSK &&
	    memcmp(j.ssid, "lab", 3) == 0 && j.ssid_len == 3 && g.n == 2 &&
	    g.sent == MON_WIFI_GIVEN,
	    "choose: F5's pick over a stronger one, sent past the cap, not "
	    "counted");
	tally_check(mon_wifi_choose(list, &scan, (const uint8_t *)"home", 4,
	    &g, &j) == 0 && j.kind == BUS_WIFI_JOIN_PSK &&
	    memcmp(j.ssid, "work", 4) == 0 &&
	    mon_wifi_choose(list, &scan, (const uint8_t *)"nowhere", 7,
	    &g, &j) == 0 && memcmp(j.ssid, "work", 4) == 0 && g.n == 2,
	    "choose: a pick not seen, or not saved: the strongest saved, as "
	    "before, nothing given");
	scan.net[1].sec = BUS_WIFI_SEC_SAE;
	tally_check(mon_wifi_choose(list, &scan, (const uint8_t *)"lab", 3,
	    &g, &j) == 0 && memcmp(j.ssid, "work", 4) == 0,
	    "choose: a pick saved WPA2 the scan says is WPA3 alone: passed by");
	scan.net[1].sec = BUS_WIFI_SEC_PSK;
	slot(&list[6], "attic", "up the stairs", KEYS_WIFI_HIDDEN);
	tally_check(mon_wifi_choose(list, &scan, (const uint8_t *)"attic", 5,
	    &g, &j) == 0 && j.kind == BUS_WIFI_JOIN_PSK &&
	    (j.flags & BUS_WIFI_HIDDEN) && memcmp(j.ssid, "attic", 5) == 0 &&
	    g.n == 3, "choose: a pick saved hidden: asked for by name over a "
	    "seen one, given");
	memset(&list[6], 0, sizeof(list[6]));
	memset(&g, 0, sizeof(g));
	slot(&list[1], "work", "short", 0);
	scan.n = 1;
	tally_check(mon_wifi_choose(list, &scan, NULL, 0, &g, &j) == -1 &&
	    j.kind == BUS_WIFI_JOIN_NONE && g.n == 0 && g.sent == 0,
	    "choose: a slot that does not derive is not counted");
	explicit_bzero(&j, sizeof(j));
	explicit_bzero(pmk, sizeof(pmk));
	return (tally_done());
}
