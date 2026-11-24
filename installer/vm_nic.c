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
 * byol's bridges, vm_brs, and a VM's NICs, create's and clone's
 * (vm_image.c): -n's words, each NIC's netdev and device in the YAML,
 * its address on its bridge picked, those NICs' words for the seed, and its
 * address as list says it (vm.c); its NICs on a bridge, the taps the run
 * step makes (vm_taps), and every guest's pins (vm_pins, vmnat's); the
 * forwards to that address, their words and every guest's (vm_fwd.c's port,
 * vmnat's rules).  No file read, no qemu: regress runs them on maps and
 * text of its own (test_vm_nic).
 */

#include "installer/ct.h"		/* CT_VETH_HOST */
#include "installer/vm.h"
#include "lib/libsession/net_nat.h"
#include "lib/libsession/net_tap.h"

#include <arpa/inet.h>
#include <net/if.h>			/* IFNAMSIZ */

#include <netinet/in.h>

#include <err.h>
#include <stdio.h>
#include <string.h>

/* The NIC i's netdev id: n<i>. */
#define NIC_ID_MAX	12

const struct net_nat_br	vm_brs[VM_BRS] = {
	{ VM_BR_FULL, 0x0A535700U, VM_BR_MASK, 0x0A535701U,
	    NET_NAT_BR_FULL },		/* 10.83.87.0/24 */
	{ VM_BR_GUEST, 0x0A535600U, VM_BR_MASK, 0x0A535601U,
	    NET_NAT_BR_GUEST },		/* 10.83.86.0/24 */
	{ VM_BR_ISOLATED, 0x0A535500U, VM_BR_MASK, 0x0A535501U,
	    NET_NAT_BR_ISOLATED }	/* 10.83.85.0/24 */
};

const struct net_nat_br *
vm_br_named(const char *name)
{
	size_t	i;

	for (i = 0; i < VM_BRS; i++)
		if (strcmp(vm_brs[i].name, name) == 0)
			return (&vm_brs[i]);
	return (NULL);
}

int
vm_br_route(const struct net_nat_br *b, int *route)
{
	if (!NET_NAT_BR_OUT(b) || !*route)
		return (0);
	*route = 0;
	return (1);
}

/* The bit of -n's word w, n bytes: VM_NIC_LAN0, VM_NIC_BR(i); 0 none. */
static int
nic_bit(const char *w, size_t n)
{
	size_t	i;

	if (n == 4 && strncmp(w, "lan0", 4) == 0)
		return (VM_NIC_LAN0);
	for (i = 0; i < VM_BRS; i++)
		if (strlen(vm_brs[i].name) == n &&
		    strncmp(w, vm_brs[i].name, n) == 0)
			return (VM_NIC_BR(i));
	return (0);
}

int
vm_nics_parse(const char *s)
{
	size_t	n;
	int	bit, bits = 0;

	for (;;) {
		n = strcspn(s, ",");
		if ((bit = nic_bit(s, n)) == 0 || (bits & bit))
			return (-1);
		bits |= bit;
		if (s[n] == '\0')
			return (bits);
		s += n + 1;
	}
}

void
vm_nics_str(int bits, char *b, size_t n)
{
	const char	*br[1 + VM_BRS];
	int		 i, nb = vm_nics_names(bits, br);

	b[0] = '\0';
	for (i = 0; i < nb; i++) {
		if (i > 0)
			(void)strlcat(b, ",", n);
		(void)strlcat(b, br[i], n);
	}
}

int
vm_nics_names(int bits, const char *br[1 + VM_BRS])
{
	size_t	i;
	int	n = 0;

	if (bits & VM_NIC_LAN0)
		br[n++] = "lan0";
	for (i = 0; i < VM_BRS; i++)
		if (bits & VM_NIC_BR(i))
			br[n++] = vm_brs[i].name;
	return (n);
}

int
vm_nics_fwd(void)
{
	size_t	i;
	int	bits = 0;

	for (i = 0; i < VM_BRS; i++)
		if (NET_NAT_BR_OUT(&vm_brs[i]))
			bits |= VM_NIC_BR(i);
	return (bits);
}

int
vm_br_keys(const struct vm_map *m)
{
	size_t	i;
	int	bits = 0;

	for (i = 0; i < VM_BRS; i++)
		if (vm_map_get(m, vm_brs[i].name) != NULL)
			bits |= VM_NIC_BR(i);
	return (bits);
}

void
vm_br_keys_del(struct vm_map *m)
{
	size_t	i;

	for (i = 0; i < VM_BRS; i++)
		vm_map_del(m, vm_brs[i].name);
}

int
vm_nic_add(struct vm_map *m, int i, const char *br, const char *mac)
{
	char	nd[IFNAMSIZ + 32], dev[64];

	if (br != NULL)
		(void)snprintf(nd, sizeof(nd), "bridge,id=n%d,br=%s", i, br);
	else
		(void)snprintf(nd, sizeof(nd), "user,id=n%d", i);
	(void)snprintf(dev, sizeof(dev), "virtio-net-pci,netdev=n%d,mac=%s",
	    i, mac);
	return (vm_map_add(m, "netdev", nd) != 0 ||
	    vm_map_add(m, "device", dev) != 0 ? -1 : 0);
}

int
vm_br_addr_of(const struct net_nat_br *b, const char *s, size_t n,
    uint32_t *a)
{
	struct in_addr	in;
	char		buf[INET_ADDRSTRLEN];

	if (n == 0 || n >= sizeof(buf))
		return (0);
	memcpy(buf, s, n);
	buf[n] = '\0';
	if (inet_pton(AF_INET, buf, &in) != 1)
		return (0);
	*a = ntohl(in.s_addr);
	return (*a >= VM_BR_FIRST(b) && *a <= VM_BR_LAST(b));
}

int
vm_br_addr_get(const struct vm_map *m, const struct net_nat_br *b,
    uint32_t *a)
{
	const struct vm_opt	*o;

	if ((o = vm_map_get(m, b->name)) == NULL)
		return (0);
	return (o->n == 1 && o->v[0] != NULL &&
	    vm_br_addr_of(b, o->v[0], strlen(o->v[0]), a) ? 1 : -1);
}

int
vm_fwd_addr_get(const struct vm_map *m, uint32_t *a)
{
	size_t	i;
	int	r;

	for (i = 0; i < VM_BRS; i++)
		if (NET_NAT_BR_OUT(&vm_brs[i]) &&
		    (r = vm_br_addr_get(m, &vm_brs[i], a)) != 0)
			return (r);
	return (0);
}

uint32_t
vm_br_pick(const struct net_nat_br *b, const struct vm_map *m, size_t n,
    uint32_t top)
{
	struct vm_opt	*o;
	uint8_t		 taken[(~VM_BR_MASK + 1) / 8];
	uint32_t	 a, h;
	size_t		 i, j;

	memset(taken, 0, sizeof(taken));
	for (i = 0; i < n; i++) {
		if ((o = vm_map_get(&m[i], b->name)) == NULL)
			continue;
		for (j = 0; j < o->n; j++) {
			if (o->v[j] == NULL ||
			    !vm_br_addr_of(b, o->v[j], strlen(o->v[j]), &a))
				continue;
			h = a & ~VM_BR_MASK;
			taken[h / 8] |= (uint8_t)(1U << (h % 8));
			if (a > top)
				top = a;
		}
	}
	if (top < VM_BR_FIRST(b) || top > VM_BR_LAST(b))
		top = VM_BR_FIRST(b) - 1;
	for (a = top + 1; a <= VM_BR_LAST(b); a++)
		if (!(taken[(a & ~VM_BR_MASK) / 8] &
		    (1U << ((a & ~VM_BR_MASK) % 8))))
			return (a);
	for (a = VM_BR_FIRST(b); a <= VM_BR_LAST(b); a++)
		if (!(taken[(a & ~VM_BR_MASK) / 8] &
		    (1U << ((a & ~VM_BR_MASK) % 8))))
			return (a);
	return (0);
}

int
vm_part(const char *v, const char *key, char *b, size_t n)
{
	size_t	k = strlen(key), len;

	for (;;) {
		len = strcspn(v, ",");
		if (len > k && strncmp(v, key, k) == 0) {
			if (len - k >= n)
				return (0);
			memcpy(b, v + k, len - k);
			b[len - k] = '\0';
			return (1);
		}
		if (v[len] == '\0')
			return (0);
		v += len + 1;
	}
}

int
vm_nic_mac(const struct vm_map *m, const char *id, char *mac, size_t n)
{
	const struct vm_opt	*dev;
	char			 w[NIC_ID_MAX];
	size_t			 j;

	if ((dev = vm_map_get(m, "device")) == NULL)
		return (0);
	for (j = 0; j < dev->n; j++)
		if (dev->v[j] != NULL &&
		    vm_part(dev->v[j], "netdev=", w, sizeof(w)) &&
		    strcmp(w, id) == 0 && vm_part(dev->v[j], "mac=", mac, n))
			return (1);
	return (0);
}

int
vm_taps(const struct vm_map *m, struct vm_tap *t, size_t max, char *why,
    size_t len)
{
	const struct vm_opt	*nd;
	size_t			 i, n = 0;

	if ((nd = vm_map_get(m, "netdev")) == NULL)
		return (0);
	for (i = 0; i < nd->n; i++) {
		if (nd->v[i] == NULL || strncmp(nd->v[i], "bridge,", 7) != 0)
			continue;
		if (n == max) {
			(void)snprintf(why, len, "past %zu NICs on bridge",
			    max);
			return (-1);
		}
		memset(&t[n], 0, sizeof(t[n]));
		t[n].netdev = nd->v[i];
		if (!vm_part(nd->v[i], "id=", t[n].id, sizeof(t[n].id)) ||
		    !vm_part(nd->v[i], "br=", t[n].br, sizeof(t[n].br))) {
			(void)snprintf(why, len, "%s: no id or br", nd->v[i]);
			return (-1);
		}
		if (strcmp(t[n].br, "lan0") != 0 &&
		    vm_br_named(t[n].br) == NULL) {
			(void)snprintf(why, len, "%s: bridge not one of "
			    "lan0," VM_BR_NAMES, nd->v[i]);
			return (-1);
		}
		if (!vm_nic_mac(m, t[n].id, t[n].mac, sizeof(t[n].mac)) ||
		    vm_mac_parse(t[n].mac, t[n].addr) != 0) {
			(void)snprintf(why, len, "%s: no device with MAC",
			    nd->v[i]);
			return (-1);
		}
		net_tap_vm_name(t[n].name, sizeof(t[n].name), t[n].addr,
		    (int)n);
		n++;
	}
	return ((int)n);
}

int
vm_nat_seed(const struct vm_map *m, struct vm_nat_seed s[VM_BRS], char *why,
    size_t len)
{
	const struct net_nat_br	*b;
	struct vm_tap		 t[VM_TAPS_MAX];
	uint32_t		 a;
	size_t			 i;
	int			 j, k, has, n = 0, route = 1;

	if ((k = vm_taps(m, t, VM_TAPS_MAX, why, len)) < 0)
		return (-1);
	for (i = 0; i < VM_BRS; i++) {
		b = &vm_brs[i];
		for (j = 0; j < k && strcmp(t[j].br, b->name) != 0; j++)
			continue;
		has = vm_map_get(m, b->name) != NULL;
		if (!has && j == k)
			continue;
		if (!has || j == k) {
			(void)snprintf(why, len, "%s: %s", b->name, j == k ?
			    "address, no NIC with MAC" : "NIC, no address");
			return (-1);
		}
		if (vm_br_addr_get(m, b, &a) != 1) {
			(void)snprintf(why, len, "%s: not address of subnet",
			    b->name);
			return (-1);
		}
		memset(&s[n], 0, sizeof(s[n]));
		vm_nat_seed_set(&s[n++], b, t[j].mac, a, vm_br_route(b,
		    &route));
	}
	return (n);
}

void
vm_nat_seed_set(struct vm_nat_seed *s, const struct net_nat_br *b,
    const char *mac, uint32_t a, int route)
{
	struct in_addr	in;
	char		as[INET_ADDRSTRLEN];

	if (mac != NULL)
		(void)strlcpy(s->mac, mac, sizeof(s->mac));
	in.s_addr = htonl(a);
	(void)inet_ntop(AF_INET, &in, as, sizeof(as));
	(void)snprintf(s->addr, sizeof(s->addr), "%s/%d", as, VM_BR_BITS);
	s->gw[0] = s->dns[0] = '\0';
	if (!route)
		return;
	in.s_addr = htonl(b->gw);
	(void)inet_ntop(AF_INET, &in, s->gw, sizeof(s->gw));
	(void)strlcpy(s->dns, s->gw, sizeof(s->dns));
}

int
vm_nat_addr(const struct vm_map *m, char *s, size_t n)
{
	struct vm_nat_seed	ns[VM_BRS];
	char			why[128];
	size_t			l;

	if (vm_nat_seed(m, ns, why, sizeof(why)) < 1)
		return (0);
	if ((l = strcspn(ns[0].addr, "/")) >= n)
		return (0);
	memcpy(s, ns[0].addr, l);
	s[l] = '\0';
	return (1);
}

/* A port, 1 to 65535, of s's digits up to its end or a ':'. */
static int
fwd_port(const char *s, const char **end, uint16_t *p)
{
	unsigned long	v = 0;
	const char	*e;

	for (e = s; *e >= '0' && *e <= '9' && e - s < 6; e++)
		v = v * 10 + (unsigned long)(*e - '0');
	if (e == s || *s == '0' || v > 65535 || (*e != '\0' && *e != ':'))
		return (-1);
	*p = (uint16_t)v;
	*end = e;
	return (0);
}

int
vm_fwd_reserved(uint8_t proto, uint16_t p)
{
	static const struct {
		uint8_t		proto;
		uint16_t	port;
	} own[] = {
		{ IPPROTO_TCP, 22 }, { IPPROTO_TCP, 53 }, { IPPROTO_UDP, 53 },
		{ IPPROTO_UDP, 67 }, { IPPROTO_UDP, 68 }, { IPPROTO_UDP, 123 },
		{ IPPROTO_UDP, 546 }, { IPPROTO_UDP, 547 },
	};
	size_t	i;

	for (i = 0; i < sizeof(own) / sizeof(own[0]); i++)
		if (own[i].proto == proto && own[i].port == p)
			return (1);
	return (0);
}

int
vm_fwd_parse(const char *s, struct net_nat_fwd *f)
{
	const char	*e;

	memset(f, 0, sizeof(*f));
	if (strncmp(s, "tcp:", 4) == 0)
		f->proto = IPPROTO_TCP;
	else if (strncmp(s, "udp:", 4) == 0)
		f->proto = IPPROTO_UDP;
	else
		return (-1);
	if (fwd_port(s + 4, &e, &f->host) != 0 || *e != ':' ||
	    fwd_port(e + 1, &e, &f->guest) != 0 || *e != '\0' ||
	    vm_fwd_reserved(f->proto, f->host))
		return (-1);
	return (0);
}

void
vm_join(char *const *v, size_t n, char *b, size_t len)
{
	size_t	i;

	(void)strlcpy(b, n == 0 ? "-" : "", len);
	for (i = 0; i < n; i++) {
		if (i > 0)
			(void)strlcat(b, ",", len);
		(void)strlcat(b, v[i] != NULL ? v[i] : "?", len);
	}
}

int
vm_fwd_same(const struct net_nat_fwd *a, const struct net_nat_fwd *b)
{
	return (a->proto == b->proto && a->host == b->host);
}

size_t
vm_fwds(const struct vm_text *t, struct net_nat_fwd *f, size_t max)
{
	const struct vm_opt	*o;
	struct net_nat_fwd	 x;
	uint32_t		 a;
	size_t			 i, j, k, n = 0;
	char			 nw[VM_NICS_STR];

	for (i = 0; i < t->nm; i++) {
		if ((o = vm_map_get(&t->m[i], VM_FWD_KEY)) == NULL)
			continue;
		if (vm_fwd_addr_get(&t->m[i], &a) != 1) {
			vm_nics_str(vm_nics_fwd(), nw, sizeof(nw));
			warnx("forward of guest with no address on %s: "
			    "skipped", nw);
			continue;
		}
		for (j = 0; j < o->n; j++) {
			if (o->v[j] == NULL || vm_fwd_parse(o->v[j], &x) != 0) {
				warnx("%s: not forward: skipped", o->v[j] !=
				    NULL ? o->v[j] : "");
				continue;
			}
			x.addr = a;
			for (k = 0; k < n && !vm_fwd_same(&f[k], &x); k++)
				;
			if (k < n)
				warnx("%s: host port forwarded already: "
				    "skipped", o->v[j]);
			else if (n == max)
				warnx("%s: past %zu forwards: skipped",
				    o->v[j], max);
			else
				f[n++] = x;
		}
	}
	return (n);
}

int
vm_pin_taken(const struct net_nat_pin *p, size_t n, uint32_t a)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (p[i].addr == a)
			return (1);
	return (0);
}

int
vm_pin_mac_taken(const struct net_nat_pin *p, size_t n, const uint8_t *mac)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (memcmp(p[i].mac, mac, VM_MAC_LEN) == 0)
			return (1);
	return (0);
}

/*
 * A guest's pin into p[*n] (max), said and left out when its address
 * (not 0) or its MAC a pin before has.
 */
static void
pin_add(struct net_nat_pin *p, size_t *n, size_t max, const uint8_t *mac,
    uint32_t a, const char *port)
{
	struct in_addr	in;
	char		as[INET_ADDRSTRLEN];

	in.s_addr = htonl(a);
	(void)inet_ntop(AF_INET, &in, as, sizeof(as));
	if (*n == max)
		warnx("%s: past %zu pins: not pinned", port, max);
	else if (a != 0 && vm_pin_taken(p, *n, a))
		warnx("%s %s: second guest's: not pinned", port, as);
	else if (vm_pin_mac_taken(p, *n, mac))
		warnx("%s: %02x:%02x:%02x:%02x:%02x:%02x second guest's "
		    "MAC: not pinned", port, mac[0], mac[1], mac[2], mac[3],
		    mac[4], mac[5]);
	else {
		memset(&p[*n], 0, sizeof(p[*n]));
		memcpy(p[*n].mac, mac, VM_MAC_LEN);
		p[*n].addr = a;
		(void)strlcpy(p[*n].port, port, sizeof(p[*n].port));
		(*n)++;
	}
}

/* A VM's pins, its NICs on a bridge (vm_taps), from m into p[*n]. */
static void
pin_vm(const struct vm_map *m, struct net_nat_pin *p, size_t *n, size_t max)
{
	const struct net_nat_br	*b;
	struct vm_tap		 t[VM_TAPS_MAX];
	char			 why[128];
	uint32_t		 a = 0;
	int			 i, k, r;

	if ((k = vm_taps(m, t, VM_TAPS_MAX, why, sizeof(why))) < 0) {
		warnx("%s: not pinned", why);
		return;
	}
	for (i = 0; i < k; i++) {
		a = 0;
		if ((b = vm_br_named(t[i].br)) != NULL &&
		    (r = vm_br_addr_get(m, b, &a)) != 1) {
			warnx("%s: %s: not pinned", t[i].name, r == 0 ?
			    "no address on its bridge" : "address not in "
			    "its bridge's pool");
			continue;
		}
		pin_add(p, n, max, t[i].addr, a, t[i].name);
	}
}

/*
 * A container's pins, its NICs on a bridge of vm_brs in m (user: a
 * user's record, its ports CT_VETH_UHOST), into p[*n]: each its MAC
 * (net and mac in step), its address there and its port's name.
 * Said: one not well formed.
 */
static void
pin_ct(const struct vm_map *m, struct net_nat_pin *p, size_t *n, size_t max,
    int user)
{
	const struct net_nat_br	*b;
	const struct vm_opt	*net, *mo;
	uint8_t			 mac[VM_MAC_LEN];
	char			 port[IFNAMSIZ];
	uint32_t		 a;
	size_t			 i;
	int			 r;

	net = vm_map_get(m, "net");
	mo = vm_map_get(m, "mac");
	for (i = 0; net != NULL && i < net->n; i++) {
		if (net->v[i] == NULL || (b = vm_br_named(net->v[i])) == NULL)
			continue;
		if (mo == NULL || i >= mo->n || mo->v[i] == NULL ||
		    vm_mac_parse(mo->v[i], mac) != 0) {
			warnx("container's net and mac not in step: not "
			    "pinned");
			return;
		}
		(void)snprintf(port, IFNAMSIZ, user ? CT_VETH_UHOST :
		    CT_VETH_HOST, mac[3], mac[4], mac[5], (int)i);
		if ((r = vm_br_addr_get(m, b, &a)) != 1)
			warnx("%s: %s: not pinned", port, r == 0 ? "no "
			    "address on its bridge" : "address not its "
			    "subnet's");
		else
			pin_add(p, n, max, mac, a, port);
	}
}

/* m a container's with a NIC on a bridge of vm_brs (its net's): 1, 0. */
static int
is_ct(const struct vm_map *m)
{
	const struct vm_opt	*net;
	size_t			 i;

	if ((net = vm_map_get(m, "net")) == NULL)
		return (0);
	for (i = 0; i < net->n; i++)
		if (net->v[i] != NULL && vm_br_named(net->v[i]) != NULL)
			return (1);
	return (0);
}

size_t
vm_pins(const struct vm_text *t, struct net_nat_pin *p, size_t max)
{
	size_t	i, n = 0;

	for (i = 0; i < t->nm; i++)
		if (is_ct(&t->m[i]))
			pin_ct(&t->m[i], p, &n, max, i >= t->nm - t->nuser);
		else
			pin_vm(&t->m[i], p, &n, max);
	return (n);
}
