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
 * wl_f5.c -- F5 network's words (wl_f5.h).
 */

#include "bin/swm-wl/wl_f5.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/gpu.h"	/* gpu_net_f5_off, gpu_kind */

#include <arpa/inet.h>
#include <netinet/in.h>

#include <stdio.h>
#include <string.h>

/* A passphrase's stars, at most: past KEYS_WIFI_PASS_MAX, its 93. */
#define F5_STARS	96

static const struct panel_key	f5_key[] = {
	{ "Enter", "join", "join selected network",
	    PANEL_S_ROWS | F5_S_JOIN },
	{ "d", "delete", "delete selected saved network",
	    PANEL_S_ROWS | F5_S_SAVED },
	{ "w", "Wi-Fi off", "turn Wi-Fi off", F5_S_ON },
	{ "w", "Wi-Fi on", "turn Wi-Fi on", F5_S_OFF },
	{ "u", "next uplink", "change to next uplink mode", F5_S_CARD },
};

static const char *const	f5_note[] = {
	"Enter joins a saved network. On another, Enter asks for the "
	    "passphrase.",
	"d deletes the passphrase too. d asks first.",
	"Wi-Fi stays off until you turn it on again, or the next boot.",
	"If w or u can stop the Internet, F5 asks first.",
	"Uplink modes, in order of u:",
	"  wired first   Wi-Fi when wired has no link",
	"  Wi-Fi first   wired when Wi-Fi is not joined",
	"  wired only    Wi-Fi not used",
	"  Wi-Fi only    wired not used",
	"  both          wired carries, Wi-Fi on standby",
	"Other network joins a hidden WPA2 network by its name.",
	"If a card shows \"not measured\", measure it on F9.",
	"F5 keeps the saved networks and the uplink mode in the world "
	    "settings.",
};

const struct panel_keys	f5_keys = { f5_key,
	(int)(sizeof(f5_key) / sizeof(f5_key[0])), f5_note,
	(int)(sizeof(f5_note) / sizeof(f5_note[0])),
	PANEL_S_ROWS | PANEL_S_SCROLLS | F5_S_JOIN | F5_S_SAVED | F5_S_CARD |
	F5_S_ON | F5_S_OFF };

/* An IPv4 address, network byte order, into a (INET_ADDRSTRLEN). */
static const char *
f5_ip(char *a, size_t len, uint32_t ip)
{
	struct in_addr	in;

	in.s_addr = ip;
	if (inet_ntop(AF_INET, &in, a, (socklen_t)len) == NULL)
		(void)snprintf(a, len, "?");
	return (a);
}

void
f5_ssid(char *s, size_t len, const struct bus_wifi_net *n)
{
	size_t	i;

	for (i = 0; i < n->ssid_len && i + 1 < len; i++)
		s[i] = n->ssid[i] >= 0x20 && n->ssid[i] <= 0x7e ?
		    (char)n->ssid[i] : '?';
	s[i] = '\0';
	if (n->ssid_len == 0)
		(void)strlcpy(s, "hidden", len);
}

/* Whether v has an address: the net VM's lease, else the dom0's own. */
static bool
f5_lease(const struct f5_view *v)
{
	return (v->r->uplink.state == BUS_NET_UPLINK_LEASE ||
	    v->s->dom0 == HELPER_NET_DOM0_BOUND);
}

int
f5_heads(const struct f5_view *v, enum f5_head *kind)
{
	int	n = 0;

	kind[n++] = F5_INTERNET;
	if (!v->ok)
		return (n);
	if (f5_lease(v)) {
		kind[n++] = F5_ADDRESS;
		kind[n++] = F5_ROUTE;
		kind[n++] = F5_DNS;
	}
	kind[n++] = F5_WIFI;
	/* No Wi-Fi and no card held: the Internet line says why. */
	if (v->r->wifi_link.state != 0 ||
	    v->s->uplink == HELPER_NET_UPLINK_HELD)
		kind[n++] = F5_UPLINK;
	if (v->mode == BUS_NET_MODE_BOTH)
		kind[n++] = F5_STANDBY;
	kind[n++] = F5_SESSIONS;
	if (v->s->without > 0)
		kind[n++] = F5_OFFLINE;
	return (n);
}

/* The Internet's value into val: up and how, or why not; 0, val's. */
static int
f5_internet(char *val, size_t len, const struct f5_view *v)
{
	const struct helper_net_status	*s = v->s;

	if (!v->ok) {
		(void)snprintf(val, len, "unknown: no monitor");
		return (0);
	}
	if (v->r->uplink.state == BUS_NET_UPLINK_LEASE) {
		(void)snprintf(val, len, "up: %s", v->r->uplink.kind ==
		    BUS_NET_UPLINK_WIFI ? "Wi-Fi" : "wired");
		return (0);
	}
	/* A dom0 with a network of its own: byol's, a test's init's. */
	switch (s->dom0) {
	case HELPER_NET_DOM0_HOST:
		(void)snprintf(val, len, "host's: %s", v->run);
		return (0);
	case HELPER_NET_DOM0_BOUND:
		(void)snprintf(val, len, "up: dom0's own, %s", s->dom0_if);
		return (0);
	case HELPER_NET_DOM0_WAIT:
		(void)snprintf(val, len, "%s", s->dom0_if[0] == '\0' ?
		    "off: no network card" : "asking for address");
		return (0);
	default:
		break;
	}
	if (s->uplink == HELPER_NET_UPLINK_NONE) {
		(void)snprintf(val, len, "off: no network in world");
		return (0);
	}
	if (s->uplink != HELPER_NET_UPLINK_HELD)
		return (-1);	/* the card's reason, gpu_net_f5_off's */
	switch (s->trunk) {
	case HELPER_NET_TRUNK_READY:
		(void)snprintf(val, len, "no address: %s",
		    v->r->wifi_link.state == BUS_WIFI_LINK_OFF ?
		    "no network joined" : v->r->wifi_link.state ==
		    BUS_WIFI_LINK_DOWN ? "wired has none, Wi-Fi off" :
		    "asking for one");
		break;
	case HELPER_NET_TRUNK_START:
		(void)snprintf(val, len, "starting");
		break;
	case HELPER_NET_TRUNK_WAIT:
		(void)snprintf(val, len, "down: net VM stopped %u times, "
		    "restarting", s->fails);
		break;
	case HELPER_NET_TRUNK_IDLE:
		(void)snprintf(val, len, "off: no session uses it");
		break;
	case HELPER_NET_TRUNK_NO_VMM:
		(void)snprintf(val, len, "off this boot: no usable swm-vmm");
		break;
	case HELPER_NET_TRUNK_DNS:
	case HELPER_NET_TRUNK_NTP:
		(void)snprintf(val, len, "off this boot: %s invalid",
		    s->trunk == HELPER_NET_TRUNK_DNS ? "net_dns" : "net_ntp");
		break;
	case HELPER_NET_TRUNK_OFF:
		(void)snprintf(val, len, "off: window manager ending");
		break;
	default:
		(void)snprintf(val, len, "stopping");
		break;
	}
	return (0);
}

/* The Wi-Fi's value into val: its link; 0, val's, -1 the card's words. */
static int
f5_wifi(char *val, size_t len, const struct f5_view *v)
{
	const struct net_relay	*r = v->r;
	char			 s[BUS_WIFI_SSID_MAX + 1];

	f5_ssid(s, sizeof(s), &r->wifi_link.net);
	/* What F5 asked, till the net VM says it did. */
	if (r->wifi_link.state != 0 && v->wifi_off !=
	    (r->wifi_link.state == BUS_WIFI_LINK_DOWN)) {
		(void)snprintf(val, len, "turning %s", v->wifi_off ? "off" :
		    "on");
		return (0);
	}
	switch (r->wifi_link.state) {
	case 0:
		return (-1);	/* no link: the card, gpu_net_f5_wifi's */
	case BUS_WIFI_LINK_OFF:
		(void)snprintf(val, len, "on, not joined");
		break;
	case BUS_WIFI_LINK_JOINING:
		(void)snprintf(val, len, "joining %s", s);
		break;
	case BUS_WIFI_LINK_DOWN:
		(void)snprintf(val, len, "off this boot");
		break;
	case BUS_WIFI_LINK_UP:
		(void)snprintf(val, len, "joined: %s", s);
		break;
	default:
		(void)snprintf(val, len, "join failed: %s", s);
		break;
	}
	return (0);
}

/* Multihome's other lease: the link that carries when this one ends. */
static void
f5_standby(char *val, size_t len, const struct f5_view *v)
{
	const struct bus_net_uplink	*u = &v->r->uplink;

	if (u->state != BUS_NET_UPLINK_LEASE || u->sb_kind == 0)
		(void)snprintf(val, len, "none: other link has no lease");
	else
		(void)snprintf(val, len, "%s", u->sb_kind ==
		    BUS_NET_UPLINK_WIFI ? "Wi-Fi" : "wired");
}

/* The name servers: the net VM's own, else the dom0 lease's list. */
static void
f5_dns(char *val, size_t len, const struct f5_view *v)
{
	const struct bus_net_uplink	*u = &v->r->uplink;
	const uint32_t			*dns = v->s->dns;
	char				 a[INET_ADDRSTRLEN], b[INET_ADDRSTRLEN];
	char				 c[INET_ADDRSTRLEN];
	uint32_t			 n = v->s->ndns;

	/* The net VM's: the one its clients go to, not the list. */
	if (u->state == BUS_NET_UPLINK_LEASE)
		(void)snprintf(val, len, "%s", u->serve != 0 ?
		    f5_ip(a, sizeof(a), u->serve) : "none: lease DNS refused");
	else if (n == 0)
		(void)snprintf(val, len, "none: none in lease");
	else
		(void)snprintf(val, len, "%s%s%s%s%s",
		    f5_ip(a, sizeof(a), dns[0]), n > 1 ? " " : "",
		    n > 1 ? f5_ip(b, sizeof(b), dns[1]) : "", n > 2 ? " " : "",
		    n > 2 ? f5_ip(c, sizeof(c), dns[2]) : "");
}

void
f5_head_line(char *raw, size_t len, const struct f5_view *v,
    enum f5_head kind)
{
	static const char *const	 label[F5_HEADS] = { "Internet",
					    "Address", "Route", "DNS", "Wi-Fi",
					    "Uplink", "Standby", "Sessions",
					    "Offline" };
	const struct bus_net_uplink	*u = &v->r->uplink;
	const struct helper_net_status	*s = v->s;
	char				 val[128], a[INET_ADDRSTRLEN];
	uint32_t			 addr, mask, router;
	bool				 net = u->state == BUS_NET_UPLINK_LEASE;

	raw[0] = '\0';
	addr = net ? u->addr : s->addr;
	mask = net ? u->mask : s->mask;
	router = net ? u->router : s->router;
	switch (kind) {
	case F5_INTERNET:
		if (f5_internet(val, sizeof(val), v) != 0)
			gpu_net_f5_off(s, val, sizeof(val));
		break;
	case F5_ADDRESS:
		(void)snprintf(val, sizeof(val), "%s/%d",
		    f5_ip(a, sizeof(a), addr), __builtin_popcount(ntohl(mask)));
		break;
	case F5_ROUTE:
		(void)snprintf(val, sizeof(val), "%s%s", router != 0 ?
		    "default via " : "none: no router in lease", router != 0 ?
		    f5_ip(a, sizeof(a), router) : "");
		break;
	case F5_DNS:
		f5_dns(val, sizeof(val), v);
		break;
	case F5_WIFI:
		if (f5_wifi(val, sizeof(val), v) != 0)
			gpu_net_f5_wifi(s, val, sizeof(val));
		break;
	case F5_UPLINK:
		/* No Wi-Fi link: the net VM's card and its kind. */
		if (v->r->wifi_link.state != 0)
			(void)snprintf(val, sizeof(val), "%s",
			    bus_net_mode_name((uint64_t)v->mode));
		else
			(void)snprintf(val, sizeof(val), "%s %s", s->up.name,
			    gpu_kind(s->up.cls));
		break;
	case F5_STANDBY:
		f5_standby(val, sizeof(val), v);
		break;
	case F5_SESSIONS:
		(void)snprintf(val, sizeof(val), "%u online",
		    s->on_switch + s->on_tap);
		break;
	case F5_OFFLINE:
		(void)snprintf(val, sizeof(val), "%u session%s", s->without,
		    s->without == 1 ? "" : "s");
		break;
	default:
		return;
	}
	(void)panel_status(raw, len, label[kind], val);
}

/* The networks' columns: the header's and each row's. */
#define F5_ROW	"  %-32s  %-6s %-8s %s"

const char *
f5_unseen(const struct f5_view *v)
{
	uint64_t	st = v->r->wifi_link.state;

	return (st == BUS_WIFI_LINK_DOWN ? "Wi-Fi off" : st == 0 ?
	    "not scanned yet" : "not in range");
}

void
f5_net_head(char *raw, size_t len, const struct f5_view *v, size_t nnet)
{
	raw[0] = '\0';
	if (nnet > 0)
		(void)snprintf(raw, len, F5_ROW, "network", "saved",
		    "security", "signal");
	else if (v->r->wifi_link.state == BUS_WIFI_LINK_DOWN)
		(void)panel_status(raw, len, "Networks",
		    "none: Wi-Fi off");
	/* The radio on, a scan of none: the rows are saved ones, Other. */
	if (v->r->wifi_link.state != 0 &&
	    v->r->wifi_link.state != BUS_WIFI_LINK_DOWN &&
	    v->r->wifi_scan.n == 0)
		(void)panel_status(raw, len, "Networks",
		    "none in range");
}

/* A scan's signal in words: what a person reads off a bar. */
static const char *
f5_signal(int dbm)
{
	return (dbm >= -60 ? "strong" : dbm >= -70 ? "good" : dbm >= -80 ?
	    "weak" : "poor");
}

void
f5_net_row(char *raw, size_t len, const struct f5_view *v,
    const struct f5_net *n)
{
	static const char *const	sec[] = { "other", "open", "WPA2",
					    "WPA3", "WPA2/3" };
	char				s[BUS_WIFI_SSID_MAX + 1];
	int				k;

	if (n->other) {
		(void)snprintf(raw, len, F5_ROW, "Other network", "", "WPA2",
		    "");
		return;
	}
	f5_ssid(s, sizeof(s), &n->net);
	k = n->net.sec & BUS_WIFI_SEC_SAE ?
	    (n->net.sec & BUS_WIFI_SEC_PSK ? 4 : 3) :
	    n->net.sec & BUS_WIFI_SEC_PSK ? 2 :
	    n->net.sec & BUS_WIFI_SEC_OPEN ? 1 : 0;
	if (n->seen)
		(void)snprintf(raw, len, F5_ROW, s, n->known ? "saved" : "",
		    sec[k], f5_signal(n->net.signal));
	else
		(void)snprintf(raw, len, F5_ROW, s, "saved", "",
		    f5_unseen(v));
}

enum f5_enter
f5_enter(char *msg, size_t len, const struct f5_view *v,
    const struct f5_net *n)
{
	const struct bus_net_wifi_link	*l = &v->r->wifi_link;
	char				 s[BUS_WIFI_SSID_MAX + 1];

	msg[0] = '\0';
	if (n->other)
		return (F5_ENTER_OTHER);
	f5_ssid(s, sizeof(s), &n->net);
	if (!n->seen)
		(void)snprintf(msg, len, "%s: %s", s, f5_unseen(v));
	else if (!(n->net.sec & (BUS_WIFI_SEC_PSK | BUS_WIFI_SEC_SAE)))
		(void)snprintf(msg, len, "%s: not WPA2 or WPA3", s);
	else if (!n->known)
		return (F5_ENTER_TYPE);
	else if (l->state == BUS_WIFI_LINK_UP &&
	    bus_wifi_ssid_cmp(l->net.ssid, l->net.ssid_len, n->net.ssid,
	    n->net.ssid_len) == 0)
		(void)snprintf(msg, len, "joined: %s", s);
	else {
		(void)snprintf(msg, len, "joining: %s", s);
		return (F5_ENTER_PICK);
	}
	return (F5_ENTER_NONE);
}

/* e emptied: no body, no field, no caution; an Enter box. */
static void
f5_pop_new(struct f5_pop *e)
{
	memset(&e->p, 0, sizeof(e->p));
	e->p.ask = e->ask;
	e->p.key = "Enter";
}

void
f5_name_box(struct f5_pop *e, const char *typed)
{
	f5_pop_new(e);
	(void)snprintf(e->ask, sizeof(e->ask), "Join a hidden network?");
	e->p.body[0] = "Type the network name. Then type the passphrase.";
	e->p.body[1] = "This box is for WPA2 networks only.";
	(void)snprintf(e->field, sizeof(e->field), "Name        %s_", typed);
	e->p.field = e->field;
	e->p.label = "next";
}

void
f5_pass_box(struct f5_pop *e, const char *name, bool sae, bool saved,
    size_t ntyped, size_t max)
{
	char	stars[F5_STARS + 1];

	if (ntyped > F5_STARS)
		ntyped = F5_STARS;
	memset(stars, '*', ntyped);
	stars[ntyped] = '\0';

	f5_pop_new(e);
	(void)snprintf(e->ask, sizeof(e->ask), "Join \"%s\"?", name);
	(void)snprintf(e->body[0], sizeof(e->body[0]), "Type the passphrase: "
	    "%s, %d to %zu characters.", sae ? "WPA3" : "WPA2", F5_PASS_MIN,
	    max);
	e->p.body[0] = e->body[0];
	e->p.body[1] = saved ? "F5 replaces the saved passphrase." :
	    "F5 adds the network to the saved networks.";
	e->p.body[2] = "F5 does not show the passphrase.";
	if (ntyped < F5_PASS_MIN)
		e->p.body[3] = "Enter joins at 8 characters or more.";
	(void)snprintf(e->field, sizeof(e->field), "Passphrase  %s_", stars);
	e->p.field = e->field;
	e->p.label = "join";
}

void
f5_delete_box(struct f5_pop *e, const char *name, size_t nsaved)
{
	f5_pop_new(e);
	(void)snprintf(e->ask, sizeof(e->ask), "Delete \"%s\"?", name);
	e->p.body[0] = "F5 deletes the network and its passphrase from the "
	    "saved networks.";
	e->p.body[1] = "Kept: the other saved networks.";
	(void)snprintf(e->body[2], sizeof(e->body[2]), "Saved networks: %zu "
	    "now, %zu after.", nsaved, nsaved > 0 ? nsaved - 1 : 0);
	e->p.body[2] = e->body[2];
	e->p.caution = "Make sure that you know the passphrase. F5 deletes it.";
	e->p.key = "y";
	e->p.label = "delete";
}

bool
f5_stops(const struct f5_view *v, int mode)
{
	const struct bus_net_uplink	*u = &v->r->uplink;

	if (u->state != BUS_NET_UPLINK_LEASE)
		return (false);
	if (mode == F5_RADIO_OFF)
		return (u->kind == BUS_NET_UPLINK_WIFI && !v->wifi_off);
	return ((u->kind == BUS_NET_UPLINK_WIFI &&
	    mode == BUS_NET_MODE_WIRED_ONLY) ||
	    (u->kind == BUS_NET_UPLINK_WIRED &&
	    mode == BUS_NET_MODE_WIFI_ONLY));
}

void
f5_stop_box(struct f5_pop *e, const struct f5_view *v, int mode)
{
	const bool	 wifi = v->r->uplink.kind == BUS_NET_UPLINK_WIFI;
	const char	*on = wifi ? "Wi-Fi" : "wired";
	const char	*other = wifi ? "Wired" : "Wi-Fi";
	char		 s[BUS_WIFI_SSID_MAX + 1];
	bool		 takes;

	f5_pop_new(e);
	e->p.key = "y";
	f5_ssid(s, sizeof(s), &v->r->wifi_link.net);
	if (wifi)
		(void)snprintf(e->body[0], sizeof(e->body[0]), "Wi-Fi carries "
		    "the Internet now: %s.", s);
	else
		(void)snprintf(e->body[0], sizeof(e->body[0]), "Wired carries "
		    "the Internet now.");
	if (mode == F5_RADIO_OFF) {
		(void)snprintf(e->ask, sizeof(e->ask), "Turn Wi-Fi off?");
		(void)snprintf(e->body[1], sizeof(e->body[1]), "Wi-Fi stays "
		    "off until you turn it on again, or the next boot.");
		takes = v->mode != BUS_NET_MODE_WIFI_ONLY;
		e->p.label = "Wi-Fi off";
	} else {
		(void)snprintf(e->ask, sizeof(e->ask), "Change uplink to %s?",
		    bus_net_mode_name((uint64_t)mode));
		(void)snprintf(e->body[1], sizeof(e->body[1]), "In %s, the net "
		    "VM does not use %s.", bus_net_mode_name((uint64_t)mode),
		    on);
		takes = true;
		e->p.label = bus_net_mode_name((uint64_t)mode);
	}
	if (takes)
		(void)snprintf(e->body[2], sizeof(e->body[2]), "%s takes over "
		    "only if it gets an address.", other);
	else
		(void)snprintf(e->body[2], sizeof(e->body[2]), "No other link "
		    "takes over.");
	(void)snprintf(e->body[3], sizeof(e->body[3]), "Sessions that can "
	    "lose the Internet: %u.", v->s->on_switch + v->s->on_tap);
	e->p.body[0] = e->body[0];
	e->p.body[1] = e->body[1];
	e->p.body[2] = "Kept: the saved networks and their passphrases.";
	e->p.body[3] = e->body[2];
	e->p.body[4] = e->body[3];
}

int
f5_keys_state(bool rows, bool join, bool saved, bool card, bool off,
    bool scrolls)
{
	return ((rows ? PANEL_S_ROWS : 0) | (scrolls ? PANEL_S_SCROLLS : 0) |
	    (rows && join ? F5_S_JOIN : 0) |
	    (rows && saved ? F5_S_SAVED : 0) |
	    (card ? F5_S_CARD | (off ? F5_S_OFF : F5_S_ON) : 0));
}

void
f5_layout(struct f5_layout *l, int nhead, bool list, size_t nnet,
    bool result)
{
	int	above;

	l->list = list ? nhead + 2 : 0;
	above = list ? l->list + (int)nnet : nhead;
	l->result = result ? above + 2 : 0;
	l->top = (result ? l->result : above) + 2;
}

void
f5_result(char *raw, size_t len, const char *msg)
{
	(void)panel_status(raw, len, "Result", msg);
}
