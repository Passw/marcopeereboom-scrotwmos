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
 * (vm_image.c): -n's words, each NIC an item of the YAML's nic, its
 * address on its bridge picked, those NICs' words for the seed and for
 * qemu, and its address as list says it (vm.c); its NICs on a bridge,
 * the taps the run step makes, and every guest's pins (vm_pins,
 * vmnat's); the forwards to that address, their words and every guest's
 * (vm_fwd.c's port, vmnat's rules).  No file read, no qemu: regress runs
 * them on maps and text of its own (test_vm_nic).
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
vm_br_on(const struct vm_map *m)
{
	uint32_t	a;
	size_t		i;
	int		bits = 0;

	for (i = 0; i < VM_BRS; i++)
		if (vm_br_addr_get(m, &vm_brs[i], &a) != 0)
			bits |= VM_NIC_BR(i);
	return (bits);
}

/* A NIC line's parts after its net, each once (nic_parts). */
struct nic_words {
	char	mac[VM_MAC_STR];
	char	addr[INET_ADDRSTRLEN + sizeof("/32") - 1];
	char	via[INET_ADDRSTRLEN];
	char	dns[INET_ADDRSTRLEN];
	int	dhcp;
};

/*
 * A part p (n bytes) of key k bytes long, its value into b (bn bytes),
 * once: 0, or -1.
 */
static int
part_take(const char *p, size_t n, size_t k, char *b, size_t bn)
{
	if (b[0] != '\0' || n == k || n - k >= bn)
		return (-1);
	memcpy(b, p + k, n - k);
	b[n - k] = '\0';
	return (0);
}

const char *
vm_ip_str(uint32_t a, char b[INET_ADDRSTRLEN])
{
	struct in_addr	in;

	in.s_addr = htonl(a);
	(void)inet_ntop(AF_INET, &in, b, INET_ADDRSTRLEN);
	return (b);
}

void
vm_nic_of(const char *net, struct vm_nic *n)
{
	memset(n, 0, sizeof(*n));
	(void)strlcpy(n->net, net, sizeof(n->net));
	n->br = vm_br_named(n->net);
}

void
vm_nic_asked(const char *net, int dhcp, struct vm_nic *n)
{
	vm_nic_of(net, n);
	n->asked = 1;
	n->lan.dhcp = n->br == NULL && dhcp;
}

/*
 * s's net, its first part, into n (vm_nic_of), and the parts after it
 * into w: mac=, addr=, via=, dns= and dhcp, each once.  0, or -1 with
 * why.
 */
static int
nic_parts(const char *s, struct vm_nic *n, struct nic_words *w, char *why,
    size_t len)
{
	const char	*p = s;
	char		 net[sizeof(n->net)];
	size_t		 k;
	int		 r;

	memset(w, 0, sizeof(*w));
	if ((k = strcspn(p, ",")) == 0 || k >= sizeof(net)) {
		(void)snprintf(why, len, "%s: no net", s);
		return (-1);
	}
	memcpy(net, p, k);
	net[k] = '\0';
	vm_nic_of(net, n);
	if (n->br == NULL && strcmp(n->net, "lan0") != 0 &&
	    strcmp(n->net, "user") != 0) {
		(void)snprintf(why, len, "%s: net not one of lan0,"
		    VM_BR_NAMES ",user", s);
		return (-1);
	}
	for (p += k; *p == ','; p += k) {
		k = strcspn(++p, ",");
		r = -1;
		if (k > 4 && strncmp(p, "mac=", 4) == 0)
			r = part_take(p, k, 4, w->mac, sizeof(w->mac));
		else if (k > 5 && strncmp(p, "addr=", 5) == 0)
			r = part_take(p, k, 5, w->addr, sizeof(w->addr));
		else if (k > 4 && strncmp(p, "via=", 4) == 0)
			r = part_take(p, k, 4, w->via, sizeof(w->via));
		else if (k > 4 && strncmp(p, "dns=", 4) == 0)
			r = part_take(p, k, 4, w->dns, sizeof(w->dns));
		else if (k == 4 && strncmp(p, "dhcp", 4) == 0 && !w->dhcp) {
			w->dhcp = 1;
			r = 0;
		}
		if (r != 0) {
			(void)snprintf(why, len, "%s: %.*s: not mac=, dhcp, "
			    "addr=, via= or dns=, once", s, (int)k, p);
			return (-1);
		}
	}
	if (w->mac[0] != '\0' && (strlen(w->mac) != VM_MAC_STR - 1 ||
	    vm_mac_parse(w->mac, n->macb) != 0)) {
		(void)snprintf(why, len, "%s: mac=%s: not a MAC", s, w->mac);
		return (-1);
	}
	(void)strlcpy(n->mac, w->mac, sizeof(n->mac));
	return (0);
}

/* A bridge NIC s's way, w's: addr= alone, its bridge's.  0, or -1. */
static int
nic_way_br(const char *s, struct vm_nic *n, const struct nic_words *w,
    char *why, size_t len)
{
	if (w->addr[0] == '\0' || w->dhcp || w->via[0] != '\0' ||
	    w->dns[0] != '\0' || !vm_br_addr_of(n->br, w->addr,
	    strlen(w->addr), &n->addr)) {
		(void)snprintf(why, len, "%s: addr= alone, its bridge's, no "
		    "dhcp", s);
		return (-1);
	}
	return (0);
}

/*
 * lan0's or user's s's way, w's: dhcp; or, ct, a container's lan0, its
 * static address (ct_lan_set).  0, or -1 with why.
 */
static int
nic_way_lan(const char *s, int ct, struct vm_nic *n,
    const struct nic_words *w, char *why, size_t len)
{
	static const char	how[] = "addr=<addr>/<bits>,via=<gateway>, "
	    "then dns=<addr> if it names its resolver; or dhcp";
	const char		*bad;

	if (w->addr[0] == '\0' && w->via[0] == '\0' && w->dns[0] == '\0') {
		if (!w->dhcp) {
			(void)snprintf(why, len, "%s: no dhcp", s);
			return (-1);
		}
		n->lan.dhcp = 1;
		return (0);
	}
	if (strcmp(n->net, "lan0") != 0)
		bad = "addr=, via= and dns=: lan0's";
	else if (!ct)
		bad = "lan0's addr=: a container's; a VM's lan0 is dhcp";
	else if (w->dhcp)
		bad = how;
	else
		bad = ct_lan_set(&n->lan, w->addr, w->via, w->dns[0] != '\0' ?
		    w->dns : NULL, how);
	if (bad != NULL) {
		(void)snprintf(why, len, "%s: %s", s, bad);
		return (-1);
	}
	return (0);
}

int
vm_nic_parse(const char *s, int ct, struct vm_nic *n, char *why, size_t len)
{
	struct nic_words	w;

	memset(n, 0, sizeof(*n));
	if (nic_parts(s, n, &w, why, len) != 0)
		return (-1);
	/*
	 * A user's own container YAML: its net alone, lan0's dhcp asked
	 * too; vmnat's record has the rest.
	 */
	if (ct && strcmp(n->net, "user") != 0 && w.mac[0] == '\0' &&
	    w.addr[0] == '\0' && w.via[0] == '\0' && w.dns[0] == '\0' &&
	    (n->br == NULL || !w.dhcp)) {
		n->asked = 1;
		n->lan.dhcp = w.dhcp;
		return (0);
	}
	if (w.mac[0] == '\0' && strcmp(n->net, "user") != 0) {
		(void)snprintf(why, len, "%s: no mac=", s);
		return (-1);
	}
	if (n->br != NULL)
		return (nic_way_br(s, n, &w, why, len));
	return (nic_way_lan(s, ct, n, &w, why, len));
}

void
vm_nic_str(const struct vm_nic *n, char *b, size_t len)
{
	char	as[INET_ADDRSTRLEN], gs[INET_ADDRSTRLEN], ds[INET_ADDRSTRLEN];
	size_t	l;

	(void)snprintf(b, len, "%s%s%s", n->net, n->mac[0] != '\0' ?
	    ",mac=" : "", n->mac);
	l = strlen(b);
	if (n->br != NULL && n->addr != 0)
		(void)snprintf(b + l, len - l, ",addr=%s",
		    vm_ip_str(n->addr, as));
	else if (n->br == NULL && n->lan.addr != 0)
		(void)snprintf(b + l, len - l, ",addr=%s/%d,via=%s%s%s",
		    vm_ip_str(n->lan.addr, as), n->lan.bits,
		    vm_ip_str(n->lan.gw, gs), n->lan.dns != 0 ? ",dns=" : "",
		    n->lan.dns != 0 ? vm_ip_str(n->lan.dns, ds) : "");
	else if (n->br == NULL && n->lan.dhcp)
		(void)strlcat(b, ",dhcp", len);
}
int
vm_nic_add(struct vm_map *m, const struct vm_nic *n)
{
	char	b[VM_NIC_STR];

	vm_nic_str(n, b, sizeof(b));
	if (vm_map_add(m, VM_NIC_KEY, b) != 0)
		return (-1);
	vm_map_get(m, VM_NIC_KEY)->list = 1;
	return (0);
}

int
vm_nics(const struct vm_map *m, int ct, struct vm_nic *n, size_t max,
    char *why, size_t len)
{
	const struct vm_opt	*o;
	size_t			 i, j, taps = 0;

	if ((o = vm_map_get(m, VM_NIC_KEY)) == NULL)
		return (0);
	for (i = 0; i < o->n; i++) {
		if (i == max) {
			(void)snprintf(why, len, "past %zu NICs", max);
			return (-1);
		}
		if (o->v[i] == NULL) {
			(void)snprintf(why, len, VM_NIC_KEY ": empty");
			return (-1);
		}
		if (vm_nic_parse(o->v[i], ct, &n[i], why, len) != 0)
			return (-1);
		for (j = 0; j < i; j++)
			if (n[i].br != NULL && n[j].br == n[i].br) {
				(void)snprintf(why, len, "%s: twice",
				    n[i].net);
				return (-1);
			}
		n[i].i = (int)i;
		if (strcmp(n[i].net, "user") != 0)
			net_tap_vm_name(n[i].tap, sizeof(n[i].tap), n[i].macb,
			    (int)taps++);
	}
	return ((int)i);
}

int
vm_nic_id(const char *v)
{
	static const char *const	key[] = { "id=n", "netdev=n" };
	size_t				i, k, l, d;

	for (;; v += l + 1) {
		l = strcspn(v, ",");
		for (i = 0; i < sizeof(key) / sizeof(key[0]); i++) {
			k = strlen(key[i]);
			for (d = k; d < l && v[d] >= '0' && v[d] <= '9'; d++)
				continue;
			if (l > k && d == l && strncmp(v, key[i], k) == 0)
				return (1);
		}
		if (v[l] == '\0')
			return (0);
	}
}

void
vm_nic_words(const struct vm_nic *n, char *nd, size_t ndn, char *dev,
    size_t devn)
{
	if (strcmp(n->net, "user") != 0)
		(void)snprintf(nd, ndn, "bridge,id=n%d,br=%s", n->i, n->net);
	else
		(void)snprintf(nd, ndn, "user,id=n%d", n->i);
	(void)snprintf(dev, devn, "virtio-net-pci,netdev=n%d,romfile=%s%s",
	    n->i, n->mac[0] != '\0' ? ",mac=" : "", n->mac);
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
	struct vm_nic	n[VM_NICS_MAX];
	char		why[128];
	int		i, k;

	if ((k = vm_nics(m, 1, n, VM_NICS_MAX, why, sizeof(why))) < 0)
		return (-1);
	for (i = 0; i < k; i++)
		if (n[i].br == b && !n[i].asked) {
			*a = n[i].addr;
			return (1);
		}
	return (0);
}

int
vm_lan_get(const struct vm_map *m, struct ct_lan *l)
{
	struct vm_nic	n[VM_NICS_MAX];
	char		why[128];
	int		i, k;

	if ((k = vm_nics(m, 1, n, VM_NICS_MAX, why, sizeof(why))) < 0)
		return (-1);
	for (i = 0; i < k; i++)
		if (strcmp(n[i].net, "lan0") == 0) {
			*l = n[i].lan;
			return (1);
		}
	return (0);
}

void
vm_nics_show(const struct vm_nic *n, int k, int more,
    void (*ip)(const struct vm_nic *, void *, char *, size_t), void *arg)
{
	char	a[INET_ADDRSTRLEN];
	int	i;

	if (k < 0)
		printf("  nic: ?\n");
	for (i = 0; i < k; i++) {
		if (strcmp(n[i].net, "user") == 0) {
			printf("  nic: user, mac %s\n", n[i].mac[0] != '\0' ?
			    n[i].mac : "none");
			continue;
		}
		(void)strlcpy(a, "none", sizeof(a));
		if (n[i].br != NULL && !n[i].asked)
			(void)vm_ip_str(n[i].addr, a);
		else if (n[i].br == NULL)
			ip(&n[i], arg, a, sizeof(a));
		printf("  nic: bridge %s, mac %s, ip %s\n", n[i].net,
		    n[i].mac[0] != '\0' ? n[i].mac : "none", a);
	}
	if (k == 0 && !more)
		printf("  nic: none\n");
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
	uint8_t		taken[(~VM_BR_MASK + 1) / 8];
	uint32_t	a, h;
	size_t		i;

	memset(taken, 0, sizeof(taken));
	for (i = 0; i < n; i++) {
		if (vm_br_addr_get(&m[i], b, &a) != 1)
			continue;
		h = a & ~VM_BR_MASK;
		taken[h / 8] |= (uint8_t)(1U << (h % 8));
		if (a > top)
			top = a;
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
			if (b == NULL)
				return (1);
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
vm_nat_seed(const struct vm_map *m, struct vm_nat_seed s[VM_BRS], char *why,
    size_t len)
{
	struct vm_nic	nic[VM_NICS_MAX];
	size_t		i;
	int		j, k, n = 0, route = 1;

	if ((k = vm_nics(m, 0, nic, VM_NICS_MAX, why, len)) < 0)
		return (-1);
	for (i = 0; i < VM_BRS; i++)
		for (j = 0; j < k; j++)
			if (nic[j].br == &vm_brs[i]) {
				memset(&s[n], 0, sizeof(s[n]));
				vm_nat_seed_set(&s[n++], nic[j].br, nic[j].mac,
				    nic[j].addr, vm_br_route(nic[j].br,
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

/* A VM's pins, its NICs on a bridge (vm_nics), from m into p[*n]. */
static void
pin_vm(const struct vm_map *m, struct net_nat_pin *p, size_t *n, size_t max)
{
	struct vm_nic	nic[VM_NICS_MAX];
	char		why[128];
	int		i, k;

	if ((k = vm_nics(m, 0, nic, VM_NICS_MAX, why, sizeof(why))) < 0) {
		warnx("%s: not pinned", why);
		return;
	}
	for (i = 0; i < k; i++)
		if (nic[i].tap[0] != '\0')
			pin_add(p, n, max, nic[i].macb, nic[i].addr,
			    nic[i].tap);
}

/*
 * A container's pins, its NICs on a bridge of vm_brs in m (vm_nics; user:
 * a user's record, its ports CT_VETH_UHOST), into p[*n]: each its MAC,
 * its address there and its port's name.  Said: its NICs refused.
 */
static void
pin_ct(const struct vm_map *m, struct net_nat_pin *p, size_t *n, size_t max,
    int user)
{
	struct vm_nic	nic[VM_NICS_MAX];
	char		port[IFNAMSIZ], why[128];
	int		i, k;

	if ((k = vm_nics(m, 1, nic, VM_NICS_MAX, why, sizeof(why))) < 0) {
		warnx("%s: not pinned", why);
		return;
	}
	for (i = 0; i < k; i++) {
		if (nic[i].br == NULL || nic[i].asked)
			continue;
		(void)snprintf(port, IFNAMSIZ, user ? CT_VETH_UHOST :
		    CT_VETH_HOST, nic[i].macb[3], nic[i].macb[4],
		    nic[i].macb[5], i);
		pin_add(p, n, max, nic[i].macb, nic[i].addr, port);
	}
}

size_t
vm_pins(const struct vm_text *t, struct net_nat_pin *p, size_t max)
{
	size_t	i, n = 0;

	for (i = 0; i < t->nm; i++)
		if (i >= t->nm - t->nuser - t->nct)
			pin_ct(&t->m[i], p, &n, max, i >= t->nm - t->nuser);
		else
			pin_vm(&t->m[i], p, &n, max);
	return (n);
}
