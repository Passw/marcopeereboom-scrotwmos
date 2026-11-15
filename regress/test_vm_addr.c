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
 * test_vm_addr -- swmtool vm list's MAC and address columns: a VM's MAC
 * from its YAML's words (vm_conf.c), the kernel's neighbour messages
 * read (net_nl.c) on messages made here as the kernel lays them, and the
 * newest neighbour of a MAC picked.  No socket.
 */

#include "installer/vm.h"
#include "lib/libsession/net_nl.h"
#include "tally.h"

#include <sys/socket.h>

#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include <arpa/inet.h>

#include <stdio.h>
#include <string.h>

/* A YAML, and vm_mac's answer: 1 and the MAC, 0 none, -1 no MAC. */
static const struct {
	const char	*yaml;
	int		 rc;
	const char	*mac;
} macs[] = {
	{ "netdev: bridge,id=n0,br=lan0\n"
	  "device: virtio-net-pci,netdev=n0,mac=52:54:00:12:34:01\n",
	  1, "52:54:00:12:34:01" },
	{ "device: virtio-net-pci,netdev=n0,mac=52:54:00:AB:cd:Ef\n",
	  1, "52:54:00:ab:cd:ef" },
	{ "device: e1000,mac=52-54-00-12-34-02,netdev=n0\n",
	  1, "52:54:00:12:34:02" },
	{ "nic: bridge,br=lan0,model=virtio,mac=52:54:00:12:34:03\n",
	  1, "52:54:00:12:34:03" },
	/* Two NICs: the first's. */
	{ "device:\n  - virtio-rng-pci\n"
	  "  - virtio-net-pci,netdev=n0,mac=52:54:00:12:34:04\n"
	  "  - virtio-net-pci,netdev=n1,mac=52:54:00:12:34:05\n",
	  1, "52:54:00:12:34:04" },
	{ "m: 1G\nnic:\n  - user,mac=52:54:00:12:34:06\n"
	  "device: e1000,mac=52:54:00:12:34:07\n", 1, "52:54:00:12:34:06" },
	/* None: user net, qemu's own MAC; a mac= not a NIC's. */
	{ "netdev: user,id=n0\ndevice: virtio-net-pci,netdev=n0\n", 0, NULL },
	{ "m: 1G\n", 0, NULL },
	{ "netdev: bridge,id=n0,br=lan0,mac=52:54:00:12:34:08\n", 0, NULL },
	{ "drive: file=mac=52:54:00:12:34:09\n", 0, NULL },
	{ "device: virtio-net-pci,romfile=a,,mac=52:54:00:12:34:0a\n",
	  0, NULL },
	{ "device: virtio-net-pci,mymac=52:54:00:12:34:0b\n", 0, NULL },
	/* No MAC. */
	{ "device: e1000,mac=52:54:00:12:34\n", -1, NULL },
	{ "device: e1000,mac=52:54:00:12:34:0g\n", -1, NULL },
	{ "device: e1000,mac=52:54:00:12:34:011\n", -1, NULL },
	{ "device: e1000,mac=52:54:00:12:34:01x,netdev=n0\n", -1, NULL },
	{ "device: e1000,mac=52:54:00.12:34:01\n", -1, NULL },
	{ "device: e1000,mac=\n", -1, NULL },
};

/*
 * One neighbour message into b as the kernel lays it (neigh_fill_info):
 * an ndmsg, NDA_DST, NDA_LLADDR (lllen bytes, none at 0), NDA_CACHEINFO
 * (its updated, none when ci is 0).  Its length.
 */
static size_t
neigh_msg(uint8_t *b, size_t cap, uint16_t type, uint8_t family, int index,
    const char *dst, const uint8_t *ll, size_t lllen, int ci,
    uint32_t updated)
{
	struct nlmsghdr		*h = (struct nlmsghdr *)b;
	struct ndmsg		*ndm;
	struct rtattr		*a;
	struct nda_cacheinfo	 c;
	struct in_addr		 in;
	size_t			 len;

	memset(b, 0, cap);
	len = NLMSG_LENGTH(sizeof(*ndm));
	ndm = NLMSG_DATA(h);
	ndm->ndm_family = family;
	ndm->ndm_ifindex = index;
	ndm->ndm_state = ll != NULL ? NUD_REACHABLE : NUD_INCOMPLETE;
	(void)inet_pton(AF_INET, dst, &in);
	a = (struct rtattr *)(b + NLMSG_ALIGN(len));
	a->rta_type = NDA_DST;
	a->rta_len = RTA_LENGTH(sizeof(in));
	memcpy(RTA_DATA(a), &in, sizeof(in));
	len = NLMSG_ALIGN(len) + RTA_ALIGN(a->rta_len);
	if (lllen > 0) {
		a = (struct rtattr *)(b + len);
		a->rta_type = NDA_LLADDR;
		a->rta_len = (unsigned short)RTA_LENGTH(lllen);
		memcpy(RTA_DATA(a), ll, lllen);
		len += RTA_ALIGN(a->rta_len);
	}
	if (ci) {
		memset(&c, 0, sizeof(c));
		c.ndm_updated = updated;
		c.ndm_used = updated;
		c.ndm_confirmed = updated;
		a = (struct rtattr *)(b + len);
		a->rta_type = NDA_CACHEINFO;
		a->rta_len = RTA_LENGTH(sizeof(c));
		memcpy(RTA_DATA(a), &c, sizeof(c));
		len += RTA_ALIGN(a->rta_len);
	}
	h->nlmsg_len = (uint32_t)len;
	h->nlmsg_type = type;
	h->nlmsg_flags = NLM_F_MULTI;
	return (len);
}

int
main(void)
{
	static const uint8_t	 m1[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x01 };
	static const uint8_t	 m2[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x02 };
	static const uint8_t	 ib[20] = { 1 };
	struct nl_neigh		 n, v[4];
	struct vm_argv		 a;
	struct nlmsghdr		*h;
	uint8_t			 b[256], mac[VM_MAC_LEN];
	char			 why[256], got[18], ip[INET_ADDRSTRLEN];
	size_t			 i, len;
	int			 snap, rc;

	tally_plan((int)(sizeof(macs) / sizeof(macs[0])) + 12);

	for (i = 0; i < sizeof(macs) / sizeof(macs[0]); i++) {
		memset(&a, 0, sizeof(a));
		memset(mac, 0, sizeof(mac));
		rc = vm_conf_parse("f.yaml", macs[i].yaml,
		    strlen(macs[i].yaml), &a, &snap, why, sizeof(why)) == 0 ?
		    vm_mac(&a, mac) : -2;
		(void)snprintf(got, sizeof(got),
		    "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2],
		    mac[3], mac[4], mac[5]);
		tally_check(rc == macs[i].rc && (rc != 1 ||
		    strcmp(got, macs[i].mac) == 0),
		    "mac %zu: %d %s (got %d %s)", i, macs[i].rc, macs[i].mac != NULL ? macs[i].mac : "",
		    rc, got);
		vm_argv_free(&a);
	}

	/* A neighbour: its link, address, MAC, age. */
	h = (struct nlmsghdr *)b;
	(void)neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET, 7, "10.9.0.50",
	    m1, 6, 1, 1234);
	rc = nl_neigh_parse(h, &n);
	(void)inet_ntop(AF_INET, &n.addr, ip, sizeof(ip));
	tally_check(rc == 0 && n.index == 7 && strcmp(ip, "10.9.0.50") == 0 &&
	    memcmp(n.mac, m1, 6) == 0 && n.age == 1234,
	    "neigh: link 7, 10.9.0.50, its MAC, age 1234 (%s)", ip);
	(void)neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET, 7, "10.9.0.51",
	    m1, 6, 0, 0);
	tally_check(nl_neigh_parse(h, &n) == 0 && n.age == UINT32_MAX,
	    "neigh: no cache info, its age unknown");
	/* No neighbour. */
	(void)neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET, 7, "10.9.0.52",
	    NULL, 0, 1, 5);
	tally_check(nl_neigh_parse(h, &n) == -1,
	    "neigh: no MAC (incomplete, failed): none");
	(void)neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET, 7, "10.9.0.53",
	    ib, sizeof(ib), 1, 5);
	tally_check(nl_neigh_parse(h, &n) == -1,
	    "neigh: a link address not a MAC: none");
	(void)neigh_msg(b, sizeof(b), RTM_DELNEIGH, AF_INET, 7, "10.9.0.54",
	    m1, 6, 1, 5);
	tally_check(nl_neigh_parse(h, &n) == -1, "neigh: RTM_DELNEIGH: none");
	(void)neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET6, 7, "10.9.0.55",
	    m1, 6, 1, 5);
	tally_check(nl_neigh_parse(h, &n) == -1, "neigh: not IPv4: none");
	(void)neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET, 0, "10.9.0.56",
	    m1, 6, 1, 5);
	tally_check(nl_neigh_parse(h, &n) == -1, "neigh: no link: none");
	len = neigh_msg(b, sizeof(b), RTM_NEWNEIGH, AF_INET, 7, "10.9.0.57",
	    m1, 6, 0, 0);
	h->nlmsg_len = (uint32_t)(len - 4);	/* the MAC cut short */
	tally_check(nl_neigh_parse(h, &n) == -1,
	    "neigh: an attribute past the message: not read, none");
	h->nlmsg_len = NLMSG_LENGTH(sizeof(struct ndmsg)) - 1;
	tally_check(nl_neigh_parse(h, &n) == -1,
	    "neigh: shorter than its ndmsg: none");

	/* A MAC's newest neighbour: the least age. */
	memset(v, 0, sizeof(v));
	memcpy(v[0].mac, m1, 6);
	v[0].addr = htonl(0x0a090032);
	v[0].age = 3000;
	memcpy(v[1].mac, m2, 6);
	v[1].addr = htonl(0x0a09003c);
	v[1].age = 10;
	memcpy(v[2].mac, m1, 6);
	v[2].addr = htonl(0x0a090033);
	v[2].age = 20;
	memcpy(v[3].mac, m1, 6);
	v[3].addr = htonl(0x0a090034);
	v[3].age = UINT32_MAX;
	tally_check(nl_neigh_by_mac(v, 4, m1) == 2,
	    "by mac: the newest of three, not the first");
	tally_check(nl_neigh_by_mac(v, 4, m2) == 1, "by mac: the one");
	mac[5] = 0x99;
	memcpy(mac, m1, 5);
	tally_check(nl_neigh_by_mac(v, 4, mac) == -1 &&
	    nl_neigh_by_mac(NULL, 0, m1) == -1,
	    "by mac: none for a MAC not there, none in no table");

	return (tally_done());
}
