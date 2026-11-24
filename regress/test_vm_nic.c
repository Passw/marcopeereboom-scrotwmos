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
 * test_vm_nic -- a VM's NICs (vm_nic.c), on vm_nic.c and vm_conf.c
 * alone: create's -n words, a list in vm_brs' order; each NIC's netdev
 * and device in the YAML, lan0's first; the address on vmfull0 picked
 * from every VM's YAML as read (a quoted value too), past the highest,
 * then the lowest free, none when .2 to .191 are taken (the rest
 * podman's), past the last one given (a removed highest one last too);
 * the seed's words for the NIC on vmfull0, its resolver the gateway,
 * for vmguest0 and vmisolated0 together, vmisolated0's no gateway, and
 * the refusals; the bridges' keys the tool's, no word of qemu's.  The
 * port forwards (fwds): their words and refusals, list -v's join, every
 * guest's in a pool of YAMLs (one with no address and a host port again
 * skipped), to vmguest0's address, never vmisolated0's, a YAML's list
 * kept a list, the key the tool's and refused when not a forward, the
 * box's own ports refused.  A VM's NICs on a bridge (taps): their tap
 * names, ids, bridges and MACs; one off lan0 and vm_brs', or with no
 * MAC, refused.  The pins: every VM NIC's by its tap, a second MAC
 * refused.
 */

#include "installer/vm.h"
#include "lib/libsession/net_nat.h"
#include "tally.h"

#include <netinet/in.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* An address of the subnet, host order, its last byte h. */
#define NAT(h)	(vm_brs[0].net | (h))
/* vmguest0's, vmisolated0's. */
#define GUEST(h) (vm_brs[1].net | (h))
#define FULL	(vm_brs[0].name)

/*
 * The pick of n VMs' YAML as vm reads it (vm_map_merge), the hs[i]'th
 * "vmfull0: 10.83.87.<h>" each, quoted when quoted.  UINT32_MAX when a
 * YAML is not read.
 */
static uint32_t
pick_of(const unsigned *hs, size_t n, int quoted, uint32_t top)
{
	struct vm_map	*ms;
	char		 y[64], why[128];
	uint32_t	 a = 0;
	size_t		 i;

	if ((ms = calloc(n + 1, sizeof(*ms))) == NULL)
		return (UINT32_MAX);
	for (i = 0; i < n && a == 0; i++) {
		(void)snprintf(y, sizeof(y), quoted ?
		    "m: 1G\nvmfull0: \"10.83.87.%u\"\n" :
		    "m: 1G\nvmfull0: 10.83.87.%u\n", hs[i]);
		if (vm_map_merge(&ms[i], "f.yaml", y, strlen(y), why,
		    sizeof(why)) != 0)
			a = UINT32_MAX;
	}
	if (a == 0)
		a = vm_br_pick(&vm_brs[0], ms, n, top);
	for (i = 0; i < n; i++)
		vm_map_free(&ms[i]);
	free(ms);
	return (a);
}
/* The YAML m makes, past its head; malloc'd. */
static char *
yaml_of(const struct vm_map *m)
{
	return (vm_map_yaml(m, NULL));
}

/* The forwards' words, join, every guest's, a list kept, the key. */
static void
fwds(void)
{
	static const char *const	bad[] = { "tcp:0:80", "tcp:65536:80",
	    "sctp:1:1", "tcp:8080", "tcp:8080:80:1", "tcp:08080:80",
	    "tcp:8080:80 ", "TCP:1:2", "tcp::80", "", NULL };
	static const char *const	own[] = { "tcp:22:22", "tcp:53:53",
	    "udp:53:53", "udp:67:67", "udp:68:68", "udp:123:123",
	    "udp:546:1", "udp:547:1", NULL };
	static const char *const	ys[] = {
	    "vmfull0: 10.83.87.5\nforward:\n  - tcp:8080:80\n  - udp:53:53\n",
	    "vmfull0: 10.83.87.6\nforward:\n  - tcp:8080:81\n  - tcp:2222:22\n"
	    "  - tcp:22:22\n",
	    "m: 1G\nforward:\n  - tcp:9:9\n" };
	static char			t1[] = "tcp:1:2", t2[] = "udp:3:4";
	static char *const		two[] = { t1, t2 };
	struct net_nat_fwd		f, g[8];
	struct vm_text			t;
	struct vm_argv			a = { NULL, 0, 0 };
	struct vm_map			m = { NULL, 0 };
	const char			*y;
	char				b[64], why[128], *out;
	size_t				i, n;
	int				ok = 1, snap = 0, rc;

	tally_check(vm_fwd_parse("tcp:8080:80", &f) == 0 &&
	    f.proto == IPPROTO_TCP && f.host == 8080 && f.guest == 80 &&
	    vm_fwd_parse("udp:65535:1", &f) == 0 && f.proto == IPPROTO_UDP &&
	    f.host == 65535 && f.guest == 1,
	    "fwd: tcp:8080:80 and udp:65535:1 taken");
	for (i = 0; bad[i] != NULL; i++)
		ok &= vm_fwd_parse(bad[i], &f) == -1;
	tally_check(ok, "fwd: a port 0, past 65535, a leading 0, another "
	    "protocol, a word short or over, a blank: refused");
	for (i = 0, ok = 1; own[i] != NULL; i++)
		ok &= vm_fwd_parse(own[i], &f) == -1 &&
		    vm_fwd_reserved(f.proto, f.host);
	tally_check(ok && vm_fwd_parse("udp:22:22", &f) == 0 &&
	    vm_fwd_parse("tcp:67:67", &f) == 0 && !vm_fwd_reserved(IPPROTO_TCP,
	    2222), "fwd: the box's own ports refused (tcp 22, 53; udp 53, "
	    "67, 68, 123, 546, 547), whatever listens; the other protocol's "
	    "taken");
	vm_join(NULL, 0, b, sizeof(b));
	tally_check(strcmp(b, "-") == 0, "fwd: none joined, -");
	vm_join(two, 2, b, sizeof(b));
	tally_check(strcmp(b, "tcp:1:2,udp:3:4") == 0, "fwd: two joined, %s",
	    b);

	/* A pool: .5's two; .6's 8080 again skipped, its 22 kept; none's. */
	memset(&t, 0, sizeof(t));
	t.m = calloc(3, sizeof(*t.m));
	for (i = 0; t.m != NULL && i < 3; i++)
		if (vm_map_merge(&t.m[i], "f.yaml", ys[i], strlen(ys[i]), why,
		    sizeof(why)) == 0)
			t.nm++;
	n = t.nm == 3 ? vm_fwds(&t, g, 8) : 0;
	tally_check(n == 2 && g[0].host == 8080 && g[0].guest == 80 &&
	    g[0].addr == NAT(5) && g[1].host == 2222 && g[1].addr == NAT(6) &&
	    vm_fwd_same(&g[0], &g[0]) && !vm_fwd_same(&g[0], &g[1]),
	    "fwds: every guest's, a host port again, the box's own (udp 53, "
	    "tcp 22) and one of no address skipped (%zu)", n);
	n = t.nm == 3 ? vm_fwds(&t, g, 1) : 0;
	tally_check(n == 1, "fwds: max of them, the rest said");
	for (i = 0; i < t.nm; i++)
		vm_map_free(&t.m[i]);
	free(t.m);

	/* A one-item list written as a list; a scalar as a scalar. */
	y = "forward:\n  - tcp:1:2\ninit: a b\n";
	rc = vm_map_merge(&m, "f.yaml", y, strlen(y), why, sizeof(why));
	out = rc == 0 ? vm_map_yaml(&m, NULL) : NULL;
	tally_check(out != NULL && strcmp(out, "forward:\n  - tcp:1:2\n"
	    "init: \"a b\"\n") == 0, "map: a list of one kept a list: %s",
	    out != NULL ? out : why);
	free(out);
	vm_map_free(&m);

	/* The key the tool's, no qemu word; not a forward refused. */
	y = "forward:\n  - tcp:8080:80\nm: 1G\n";
	rc = vm_conf_parse("f.yaml", y, strlen(y), &a, &snap, why,
	    sizeof(why));
	tally_check(rc == 0 && a.n == 2 && strcmp(a.v[0], "-m") == 0,
	    "fwd: the tool's key, no qemu word");
	vm_argv_free(&a);
	y = "forward: tcp:0:80\nm: 1G\n";
	tally_check(vm_conf_parse("f.yaml", y, strlen(y), &a, &snap, why,
	    sizeof(why)) != 0 && strstr(why, "proto:host:guest") != NULL,
	    "fwd: not a forward refused: %s", why);
	vm_argv_free(&a);
}

/*
 * A VM's NICs on a bridge (vm_taps): both, lan0's n0 then vmfull0's n1,
 * each its tap's name of its MAC and number, its id, bridge and MAC as
 * written; user net none; a bridge but lan0 and vmfull0, a NIC whose
 * device has no MAC, and one with no br refused.
 */
static void
taps(void)
{
	static const char	*bad[] = {
		"netdev: bridge,id=n0,br=docker0\n"
		"device: virtio-net-pci,netdev=n0,mac=52:54:00:01:02:03\n",
		"netdev: bridge,id=n0,br=lan0\n"
		"device: virtio-net-pci,netdev=n1,mac=52:54:00:01:02:03\n",
		"netdev: bridge,id=n0\n"
		"device: virtio-net-pci,netdev=n0,mac=52:54:00:01:02:03\n",
		NULL };
	struct vm_tap		t[VM_TAPS_MAX];
	struct vm_map		m = { NULL, 0 };
	char			why[128];
	size_t			i;
	int			n, ok = 1;

	(void)vm_nic_add(&m, 0, "lan0", "52:54:00:41:42:43");
	(void)vm_nic_add(&m, 1, FULL, "52:54:00:44:45:46");
	(void)vm_nic_add(&m, 2, NULL, "52:54:00:47:48:49");
	n = vm_taps(&m, t, VM_TAPS_MAX, why, sizeof(why));
	tally_check(n == 2 && strcmp(t[0].name, "swmq4142430") == 0 &&
	    strcmp(t[0].br, "lan0") == 0 && strcmp(t[0].id, "n0") == 0 &&
	    strcmp(t[0].mac, "52:54:00:41:42:43") == 0 &&
	    strcmp(t[0].netdev, "bridge,id=n0,br=lan0") == 0 &&
	    strcmp(t[1].name, "swmq4445461") == 0 &&
	    strcmp(t[1].br, FULL) == 0 && t[1].addr[5] == 0x46,
	    "taps: lan0's swmq4142430 (n0), vmfull0's swmq4445461 (n1), user "
	    "net none (%d)", n);
	tally_check(vm_taps(&m, t, 1, why, sizeof(why)) == -1 &&
	    strstr(why, "past 1") != NULL, "taps: past max refused: %s", why);
	vm_map_free(&m);
	for (i = 0; bad[i] != NULL; i++) {
		memset(&m, 0, sizeof(m));
		why[0] = '\0';
		ok &= vm_map_merge(&m, "t.yaml", bad[i], strlen(bad[i]), why,
		    sizeof(why)) == 0 && vm_taps(&m, t, VM_TAPS_MAX, why,
		    sizeof(why)) == -1;
		vm_map_free(&m);
	}
	tally_check(ok, "taps: a bridge but lan0 and vmfull0, no MAC, no br: "
	    "refused");
}

/*
 * The pins (vm_pins): a VM's NICs, each by its tap's name, vmfull0's with
 * its address, lan0's with none; a container's MAC of its net list's
 * vmfull0 place and its port's name; one with no address, and one on
 * lan0 alone, none; a VM's MAC not read, or on another bridge, skipped;
 * a second guest at an address taken, or with a MAC taken, refused.
 */
static void
pins(void)
{
	static const char	*ys[] = {
		"netdev: bridge,id=n1,br=vmfull0\n"
		"device: virtio-net-pci,netdev=n1,mac=52:54:00:0a:0b:0c\n"
		"vmfull0: 10.83.87.5\n",
		"net: [lan0, vmfull0]\nmac: [52:54:00:01:02:03, "
		"52:54:00:0d:0e:0f]\nvmfull0: 10.83.87.6\n",
		"net: vmfull0\nmac: 52:54:00:11:12:13\n",
		"net: lan0\nmac: 52:54:00:21:22:23\n",
		"netdev: bridge,id=n1,br=vmfull0\n"
		"device: virtio-net-pci,netdev=n1,mac=zz\n"
		"vmfull0: 10.83.87.7\n",
		"net: vmfull0\nmac: 52:54:00:31:32:33\nvmfull0: 10.83.87.5\n",
		"netdev: [\"bridge,id=n0,br=lan0\", "
		"\"bridge,id=n1,br=vmfull0\"]\n"
		"device: [\"virtio-net-pci,netdev=n0,mac=52:54:00:41:42:43\", "
		"\"virtio-net-pci,netdev=n1,mac=52:54:00:44:45:46\"]\n"
		"vmfull0: 10.83.87.8\n",
		"netdev: bridge,id=n0,br=lan0\n"
		"device: virtio-net-pci,netdev=n0,mac=52:54:00:0a:0b:0c\n",
		"netdev: bridge,id=n0,br=docker0\n"
		"device: virtio-net-pci,netdev=n0,mac=52:54:00:51:52:53\n",
	};
	struct net_nat_pin	p[16];
	struct vm_text		t;
	char			why[128];
	size_t			i, n, ny = sizeof(ys) / sizeof(ys[0]);

	memset(&t, 0, sizeof(t));
	t.m = calloc(ny, sizeof(*t.m));
	for (i = 0; t.m != NULL && i < ny; i++)
		if (vm_map_merge(&t.m[i], "p.yaml", ys[i], strlen(ys[i]), why,
		    sizeof(why)) == 0)
			t.nm++;
	n = t.nm == ny ? vm_pins(&t, p, 16) : 0;
	tally_check(n == 4 && p[0].addr == NAT(5) && p[0].mac[3] == 0x0a &&
	    p[0].mac[5] == 0x0c && strcmp(p[0].port, "swmq0a0b0c0") == 0 &&
	    p[1].addr == NAT(6) && p[1].mac[3] == 0x0d &&
	    strcmp(p[1].port, "swmc0d0e0f1") == 0 &&
	    p[2].addr == 0 && strcmp(p[2].port, "swmq4142430") == 0 &&
	    p[3].addr == NAT(8) && strcmp(p[3].port, "swmq4445461") == 0,
	    "pins: a VM's by its tap swmq0a0b0c0, its address; a "
	    "container's, its port swmc0d0e0f1; both NICs of a VM, lan0's "
	    "with no address; none with no address or off vmfull0, nor a "
	    "second at .5, a second MAC, docker0's (%zu)", n);
	tally_check(vm_pin_mac_taken(p, n, p[2].mac) &&
	    vm_pin_taken(p, n, NAT(8)) && !vm_pin_taken(p, n, NAT(9)),
	    "pins: a MAC and an address taken said");
	n = t.nm == ny ? vm_pins(&t, p, 1) : 0;
	tally_check(n == 1, "pins: max of them");
	for (i = 0; i < t.nm; i++)
		vm_map_free(&t.m[i]);
	free(t.m);
}

int
main(void)
{
	static const unsigned	two[] = { 2, 3 };
	static const unsigned	hole[] = { 2, 4, 9 };
	static const unsigned	top[] = { 3, 191, 200 };
	static const char	keys[] = "vmfull0: 10.83.87.5\n"
	    "vmguest0: 10.83.86.5\nm: 1G\n";
	unsigned		all[190];
	struct vm_nat_seed	s[VM_BRS];
	struct vm_argv		a = { NULL, 0, 0 };
	struct vm_map		m = { NULL, 0 };
	char			why[128], ip[16], *y;
	uint32_t		ga;
	size_t			i;
	int			rc, snap = 0;

	tally_plan(45);

	/* -n's words. */
	tally_check(vm_nics_parse("lan0") == VM_NIC_LAN0 &&
	    vm_nics_parse("vmfull0") == VM_NIC_BR(0) &&
	    vm_nics_parse("vmguest0,vmisolated0") == (VM_NIC_BR(1) |
	    VM_NIC_BR(2)) && vm_nics_parse("vmguest0,lan0") == (VM_NIC_LAN0 |
	    VM_NIC_BR(1)), "-n: lan0, vmfull0, a list in any order");
	tally_check(vm_nics_parse("") == -1 && vm_nics_parse("lan1") == -1 &&
	    vm_nics_parse("vmnat0") == -1 && vm_nics_parse("both") == -1 &&
	    vm_nics_parse("lan0,lan0") == -1 && vm_nics_parse("lan0,") == -1,
	    "-n: vmnat0, both, one twice, an empty word, anything else "
	    "refused");
	vm_nics_str(VM_NIC_LAN0 | VM_NIC_BR(1) | VM_NIC_BR(2), why,
	    VM_NICS_STR);
	tally_check(strcmp(why, "lan0,vmguest0,vmisolated0") == 0,
	    "-n: said back in vm_brs' order: %s", why);

	/* The YAML's lines: both, lan0's NIC first. */
	rc = vm_nic_add(&m, 0, "lan0", "52:54:00:00:00:01") |
	    vm_nic_add(&m, 1, FULL, "52:54:00:00:00:02") |
	    vm_map_add(&m, FULL, "10.83.87.2");
	y = yaml_of(&m);
	tally_check(rc == 0 && y != NULL && strcmp(y, "netdev:\n"
	    "  - bridge,id=n0,br=lan0\n  - bridge,id=n1,br=vmfull0\n"
	    "device:\n  - virtio-net-pci,netdev=n0,mac=52:54:00:00:00:01\n"
	    "  - virtio-net-pci,netdev=n1,mac=52:54:00:00:00:02\n"
	    "vmfull0: 10.83.87.2\n") == 0, "yaml: both, n0 lan0, n1 vmfull0");
	free(y);

	/* The seed's words: the NIC on vmfull0's MAC, not lan0's. */
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == 1 &&
	    strcmp(s[0].mac, "52:54:00:00:00:02") == 0 &&
	    strcmp(s[0].addr, "10.83.87.2/24") == 0 &&
	    strcmp(s[0].gw, "10.83.87.1") == 0,
	    "seed: vmfull0's MAC, its address/24, the gateway");
	tally_check(strcmp(s[0].dns, "10.83.87.1") == 0,
	    "seed: the resolver the gateway, never the host's");

	/* A container's words, from its YAML's MAC and address alone. */
	memset(s, 0, sizeof(s));
	vm_nat_seed_set(&s[0], &vm_brs[0], "52:54:00:aa:bb:cc", NAT(9), 1);
	tally_check(strcmp(s[0].mac, "52:54:00:aa:bb:cc") == 0 &&
	    strcmp(s[0].addr, "10.83.87.9/24") == 0 &&
	    strcmp(s[0].gw, "10.83.87.1") == 0 &&
	    strcmp(s[0].dns, s[0].gw) == 0,
	    "seed: a container's, its MAC and address, the gateway twice");
	vm_map_free(&m);

	/*
	 * Two bridges, vmguest0 and vmisolated0: each its words, vmguest0's
	 * the gateway and resolver, vmisolated0's neither: no route there.
	 */
	rc = vm_nic_add(&m, 0, "vmguest0", "52:54:00:00:00:0a") |
	    vm_nic_add(&m, 1, "vmisolated0", "52:54:00:00:00:0b") |
	    vm_map_add(&m, "vmguest0", "10.83.86.2") |
	    vm_map_add(&m, "vmisolated0", "10.83.85.2");
	tally_check(rc == 0 && vm_nat_seed(&m, s, why, sizeof(why)) == 2 &&
	    strcmp(s[0].mac, "52:54:00:00:00:0a") == 0 &&
	    strcmp(s[0].addr, "10.83.86.2/24") == 0 &&
	    strcmp(s[0].gw, "10.83.86.1") == 0 &&
	    strcmp(s[0].dns, "10.83.86.1") == 0 &&
	    strcmp(s[1].mac, "52:54:00:00:00:0b") == 0 &&
	    strcmp(s[1].addr, "10.83.85.2/24") == 0 && s[1].gw[0] == '\0' &&
	    s[1].dns[0] == '\0', "seed: vmguest0 its gateway, vmisolated0 "
	    "none (%s)", why);
	tally_check(vm_fwd_addr_get(&m, &ga) == 1 && ga == GUEST(2),
	    "fwd: a guest's forwards to its vmguest0 address");
	vm_map_del(&m, "vmguest0");
	tally_check(vm_fwd_addr_get(&m, &ga) == 0,
	    "fwd: vmisolated0's alone, none: no forward into it");
	vm_map_free(&m);
	(void)vm_nic_add(&m, 0, "vmisolated0", "52:54:00:00:00:0c");
	(void)vm_map_add(&m, "vmisolated0", "10.83.87.2");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == -1,
	    "seed: vmfull0's address on vmisolated0 refused");
	vm_map_free(&m);
	rc = vm_nic_add(&m, 0, "lan0", "52:54:00:00:00:01") |
	    vm_nic_add(&m, 1, FULL, "52:54:00:00:00:02") |
	    vm_map_add(&m, FULL, "10.83.87.2");

	/* list's address on vmfull0: its NIC's, lan0's first or not. */
	ip[0] = '\0';
	tally_check(vm_nat_addr(&m, ip, sizeof(ip)) == 1 &&
	    strcmp(ip, "10.83.87.2") == 0, "list: both, vmfull0's address");
	ip[0] = '\0';
	tally_check(vm_nat_addr(&m, ip, 10) == 0 && ip[0] == '\0',
	    "list: no room, none");
	vm_map_free(&m);
	(void)vm_nic_add(&m, 0, FULL, "52-54-00-00-00-02");
	(void)vm_map_add(&m, FULL, "10.83.87.9");
	tally_check(vm_nat_addr(&m, ip, sizeof(ip)) == 1 &&
	    strcmp(ip, "10.83.87.9") == 0,
	    "list: vmfull0 alone, its MAC with '-', its address");
	vm_map_free(&m);

	/* user net alone, lan0 alone: no NIC on vmfull0, no words. */
	rc = vm_nic_add(&m, 0, NULL, "52:54:00:00:00:03");
	y = yaml_of(&m);
	tally_check(rc == 0 && y != NULL && strcmp(y, "netdev: user,id=n0\n"
	    "device: virtio-net-pci,netdev=n0,mac=52:54:00:00:00:03\n") == 0 &&
	    vm_nat_seed(&m, s, why, sizeof(why)) == 0,
	    "yaml: user net, n0; seed: no vmfull0 words");
	free(y);
	vm_map_free(&m);
	rc = vm_nic_add(&m, 0, "lan0", "52:54:00:00:00:04");
	tally_check(rc == 0 && vm_nat_seed(&m, s, why, sizeof(why)) == 0,
	    "seed: lan0 alone, no vmfull0 words");
	vm_map_free(&m);

	/* Refused: a NIC with no address, an address with no NIC, one off. */
	(void)vm_nic_add(&m, 0, FULL, "52:54:00:00:00:05");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == -1 &&
	    strstr(why, "no address") != NULL, "seed: NIC, no address: %s",
	    why);
	(void)vm_map_add(&m, FULL, "10.83.88.5");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == -1 &&
	    strstr(why, "not address") != NULL,
	    "seed: an address off the subnet: %s", why);
	vm_map_del(&m, FULL);
	(void)vm_map_add(&m, FULL, "10.83.87.1");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == -1,
	    "seed: the gateway's address refused");
	vm_map_free(&m);
	(void)vm_nic_add(&m, 0, "lan0", "52:54:00:00:00:06");
	(void)vm_map_add(&m, FULL, "10.83.87.7");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == -1 &&
	    strstr(why, "no NIC") != NULL, "seed: an address, no NIC: %s",
	    why);
	vm_map_free(&m);

	/* The pick: none taken, .2; past the highest; then the lowest. */
	tally_check(pick_of(two, 0, 0, 0) == NAT(2), "pick: none taken, .2");
	tally_check(pick_of(two, 2, 0, 0) == NAT(4), "pick: .2 .3 taken, .4");
	tally_check(pick_of(two, 2, 1, 0) == NAT(4),
	    "pick: .2 .3 taken, quoted (the YAML as read), .4");
	tally_check(pick_of(hole, 3, 0, 0) == NAT(10),
	    "pick: .2 .4 .9 taken, .10 (a removed VM's .3 last)");
	tally_check(pick_of(hole, 2, 0, NAT(9)) == NAT(10),
	    "pick: .9 given last, now removed: .10, not .9 again");
	tally_check(pick_of(two, 2, 0, NAT(191)) == NAT(4),
	    "pick: .191 given last, none past it: the lowest free, .4");
	tally_check(pick_of(top, 3, 0, 0) == NAT(2),
	    "pick: .191 taken, the lowest free, .2; .200 a container's");
	for (i = 0; i < 190; i++)
		all[i] = (unsigned)i + 2;
	tally_check(pick_of(all, 190, 0, 0) == 0,
	    "pick: .2 to .191 taken, none");

	/* The key the tool's: no word of qemu's. */
	rc = vm_conf_parse("f.yaml", keys, strlen(keys), &a, &snap, why,
	    sizeof(why));
	tally_check(rc == 0 && a.n == 2 && strcmp(a.v[0], "-m") == 0,
	    "vmfull0, vmguest0: the tool's keys, no qemu word");
	vm_argv_free(&a);

	fwds();
	taps();
	pins();
	return (tally_done());
}
