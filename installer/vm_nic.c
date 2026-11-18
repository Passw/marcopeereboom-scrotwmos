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
 * A VM's NICs, create's and clone's (vm_image.c): -n's word, each NIC's
 * netdev and device in the YAML, its address on VMNAT_BR picked, that
 * NIC's words for the seed, and its address as list says it (vm.c);
 * the forwards to that address, their words and every guest's
 * (vm_fwd.c's port, vmnat's rules).  No file read, no qemu: regress runs
 * them on maps and text of its own (test_vm_nic).
 */

#include "installer/ct.h"		/* CT_VETH_HOST */
#include "installer/vm.h"
#include "lib/libsession/net_nat.h"

#include <arpa/inet.h>
#include <net/if.h>			/* IFNAMSIZ */

#include <netinet/in.h>

#include <err.h>
#include <stdio.h>
#include <string.h>

/* The NIC i's netdev id: n<i>. */
#define NIC_ID_MAX	12

int
vm_nics_parse(const char *s)
{
	if (strcmp(s, "lan0") == 0)
		return (VM_NIC_LAN0);
	if (strcmp(s, VMNAT_BR) == 0)
		return (VM_NIC_VMNAT);
	if (strcmp(s, "both") == 0)
		return (VM_NIC_LAN0 | VM_NIC_VMNAT);
	return (-1);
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
vm_nat_addr_of(const char *s, size_t n, uint32_t *a)
{
	struct in_addr	in;
	char		b[16];

	if (n == 0 || n >= sizeof(b))
		return (0);
	memcpy(b, s, n);
	b[n] = '\0';
	if (inet_pton(AF_INET, b, &in) != 1)
		return (0);
	*a = ntohl(in.s_addr);
	return (*a >= VMNAT_FIRST && *a <= VMNAT_LAST);
}

int
vm_nat_addr_get(const struct vm_map *m, uint32_t *a)
{
	const struct vm_opt	*o;

	if ((o = vm_map_get(m, VMNAT_BR)) == NULL)
		return (0);
	return (o->n == 1 && o->v[0] != NULL &&
	    vm_nat_addr_of(o->v[0], strlen(o->v[0]), a) ? 1 : -1);
}

uint32_t
vm_nat_pick(const struct vm_map *m, size_t n)
{
	struct vm_opt	*o;
	uint8_t		 taken[(~VMNAT_MASK + 1) / 8];
	uint32_t	 a, top = 0, h;
	size_t		 i, j;

	memset(taken, 0, sizeof(taken));
	for (i = 0; i < n; i++) {
		if ((o = vm_map_get(&m[i], VMNAT_BR)) == NULL)
			continue;
		for (j = 0; j < o->n; j++) {
			if (o->v[j] == NULL ||
			    !vm_nat_addr_of(o->v[j], strlen(o->v[j]), &a))
				continue;
			h = a & ~VMNAT_MASK;
			taken[h / 8] |= (uint8_t)(1U << (h % 8));
			if (a > top)
				top = a;
		}
	}
	for (a = top != 0 ? top + 1 : VMNAT_FIRST; a <= VMNAT_LAST; a++)
		if (!(taken[(a & ~VMNAT_MASK) / 8] &
		    (1U << ((a & ~VMNAT_MASK) % 8))))
			return (a);
	for (a = VMNAT_FIRST; a <= VMNAT_LAST; a++)
		if (!(taken[(a & ~VMNAT_MASK) / 8] &
		    (1U << ((a & ~VMNAT_MASK) % 8))))
			return (a);
	return (0);
}

/*
 * The value of v's comma part key (with its '='), into b (n bytes): 1,
 * or 0 when v has none or it does not fit.
 */
static int
part(const char *v, const char *key, char *b, size_t n)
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
vm_nat_seed(const struct vm_map *m, struct vm_nat_seed *s, char *why,
    size_t len)
{
	struct vm_opt	*o;
	char		 id[NIC_ID_MAX], b[NIC_ID_MAX];
	uint32_t	 a;
	size_t		 j;
	int		 nic = 0;

	memset(s, 0, sizeof(*s));
	id[0] = '\0';
	if ((o = vm_map_get(m, "netdev")) != NULL)
		for (j = 0; j < o->n && id[0] == '\0'; j++)
			if (o->v[j] != NULL &&
			    strncmp(o->v[j], "bridge,", 7) == 0 &&
			    part(o->v[j], "br=", b, sizeof(b)) &&
			    strcmp(b, VMNAT_BR) == 0)
				(void)part(o->v[j], "id=", id, sizeof(id));
	if (id[0] != '\0' && (o = vm_map_get(m, "device")) != NULL)
		for (j = 0; j < o->n && !nic; j++)
			nic = o->v[j] != NULL &&
			    part(o->v[j], "netdev=", b, sizeof(b)) &&
			    strcmp(b, id) == 0 &&
			    part(o->v[j], "mac=", s->mac, sizeof(s->mac));
	if ((o = vm_map_get(m, VMNAT_BR)) == NULL && id[0] == '\0')
		return (0);
	if (o == NULL || !nic) {
		(void)snprintf(why, len, VMNAT_BR ": %s", o == NULL ?
		    "a NIC, no address" : "an address, no NIC with a MAC");
		return (-1);
	}
	if (vm_nat_addr_get(m, &a) != 1) {
		(void)snprintf(why, len, VMNAT_BR ": not an address of its "
		    "subnet");
		return (-1);
	}
	vm_nat_seed_set(s, NULL, a);
	return (1);
}

void
vm_nat_seed_set(struct vm_nat_seed *s, const char *mac, uint32_t a)
{
	struct in_addr	in;

	if (mac != NULL)
		(void)strlcpy(s->mac, mac, sizeof(s->mac));
	in.s_addr = htonl(a);
	(void)inet_ntop(AF_INET, &in, s->gw, sizeof(s->gw));
	(void)snprintf(s->addr, sizeof(s->addr), "%s/%d", s->gw, VMNAT_BITS);
	in.s_addr = htonl(VMNAT_GW);
	(void)inet_ntop(AF_INET, &in, s->gw, sizeof(s->gw));
	(void)strlcpy(s->dns, s->gw, sizeof(s->dns));
}

int
vm_nat_addr(const struct vm_map *m, const uint8_t *mac, char *s, size_t n)
{
	struct vm_nat_seed	ns;
	uint8_t			b[VM_MAC_LEN];
	char			why[128];
	size_t			l;

	if (vm_nat_seed(m, &ns, why, sizeof(why)) != 1)
		return (0);
	if (mac != NULL && (vm_mac_parse(ns.mac, b) != 0 ||
	    memcmp(b, mac, VM_MAC_LEN) != 0))
		return (0);
	if ((l = strcspn(ns.addr, "/")) >= n)
		return (0);
	memcpy(s, ns.addr, l);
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
	    fwd_port(e + 1, &e, &f->guest) != 0 || *e != '\0')
		return (-1);
	return (0);
}

void
vm_fwd_join(char *const *v, size_t n, char *b, size_t len)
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

	for (i = 0; i < t->nm; i++) {
		if ((o = vm_map_get(&t->m[i], VM_FWD_KEY)) == NULL)
			continue;
		if (vm_nat_addr_get(&t->m[i], &a) != 1) {
			warnx("a forward of a guest with no %s address: "
			    "skipped", VMNAT_BR);
			continue;
		}
		for (j = 0; j < o->n; j++) {
			if (o->v[j] == NULL || vm_fwd_parse(o->v[j], &x) != 0) {
				warnx("%s: not a forward: skipped", o->v[j] !=
				    NULL ? o->v[j] : "");
				continue;
			}
			x.addr = a;
			for (k = 0; k < n && !vm_fwd_same(&f[k], &x); k++)
				;
			if (k < n)
				warnx("%s: its host port forwarded already: "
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

/*
 * A container's NIC on VMNAT_BR in m: its MAC into mac, its port's name
 * into port (user: a user's record, CT_VETH_UHOST).  1, 0 (none), or -1
 * (net and mac not in step).
 */
static int
pin_ct(const struct vm_map *m, uint8_t mac[VM_MAC_LEN],
    char port[IFNAMSIZ], int user)
{
	const struct vm_opt	*net, *mo;
	size_t			 i;

	if ((net = vm_map_get(m, "net")) == NULL)
		return (0);
	for (i = 0; i < net->n; i++)
		if (net->v[i] != NULL && strcmp(net->v[i], VMNAT_BR) == 0)
			break;
	if (i == net->n)
		return (0);
	if ((mo = vm_map_get(m, "mac")) == NULL || i >= mo->n ||
	    mo->v[i] == NULL || vm_mac_parse(mo->v[i], mac) != 0)
		return (-1);
	(void)snprintf(port, IFNAMSIZ, user ? CT_VETH_UHOST : CT_VETH_HOST,
	    mac[3], mac[4], mac[5], (int)i);
	return (1);
}

/* p's n pins: one at address a?  1 or 0. */
static int
pin_taken(const struct net_nat_pin *p, size_t n, uint32_t a)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (p[i].addr == a)
			return (1);
	return (0);
}

size_t
vm_pins(const struct vm_text *t, struct net_nat_pin *p, size_t max)
{
	struct vm_nat_seed	s;
	struct in_addr		in;
	char			why[128], as[INET_ADDRSTRLEN];
	uint32_t		a;
	size_t			i, n = 0;
	int			r;

	for (i = 0; i < t->nm && n < max; i++) {
		if ((r = vm_nat_addr_get(&t->m[i], &a)) == 0)
			continue;
		if (r < 0) {
			warnx("%s: an address not its subnet's: not pinned",
			    VMNAT_BR);
			continue;
		}
		in.s_addr = htonl(a);
		(void)inet_ntop(AF_INET, &in, as, sizeof(as));
		if (pin_taken(p, n, a)) {
			warnx("%s %s: a second guest's: not pinned", VMNAT_BR,
			    as);
			continue;
		}
		memset(&p[n], 0, sizeof(p[n]));
		r = pin_ct(&t->m[i], p[n].mac, p[n].port,
		    i >= t->nm - t->nuser);
		if (r == 0) {
			r = vm_nat_seed(&t->m[i], &s, why, sizeof(why));
			if (r == 1 && vm_mac_parse(s.mac, p[n].mac) != 0)
				r = -1;
		}
		if (r == 1)
			p[n++].addr = a;
		else if (r < 0)
			warnx("%s %s: its MAC not read: not pinned", VMNAT_BR,
			    as);
	}
	return (n);
}
