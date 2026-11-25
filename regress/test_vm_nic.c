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
 * alone: create's -n words, a list in vm_brs' order; a nic line read
 * (its net, MAC, dhcp or addr=, any order, a MAC with '-' or capitals)
 * and the lines refused (no net, another net, no MAC on a bridge, no
 * dhcp, dhcp on a bridge of vm_brs, an address off its bridge's pool,
 * a part twice or of qemu's); create's lines written back as read, a
 * list of one kept a list; qemu's words of the lines, in the key's
 * place, user net with no MAC; a line refused at its line; the NICs of
 * a VM, each its place and a bridge NIC its tap, lan0 twice taken, a
 * bridge of vm_brs twice and past max refused; the address on vmfull0
 * picked from every guest's YAML as read (a VM's nic line, a
 * container's, a quoted value too), past
 * the highest, then the lowest free, none when .2 to .191 are taken
 * (the rest podman's), past the last one given (a removed highest one
 * last too); a VM's address key from before nic none of its; the
 * seed's words for the NIC on vmfull0, its resolver the gateway, for
 * vmguest0 and vmisolated0 together, vmisolated0's no gateway.  The
 * port forwards (fwds): their words and refusals, list -v's join, every
 * guest's in a pool of YAMLs (one with no address and a host port again
 * skipped), to vmguest0's address, never vmisolated0's, a YAML's list
 * kept a list, the key the tool's and refused when not a forward, the
 * box's own ports refused.  The pins: every VM NIC's by its tap, a
 * container's by its port, a second MAC refused.  A container's line
 * (ct): lan0's static address read and written back, a VM's refused; a
 * user's line of its net alone; lan0's words refused.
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
#define ISO(h)	(vm_brs[2].net | (h))
#define FULL	(vm_brs[0].name)
/* A container's lan0 NIC's first words; its static line. */
#define M	"lan0,mac=52:54:00:00:00:01,"
#define STATIC	"lan0,mac=52:54:00:1c:3e:72,addr=192.168.1.50/24," \
		"via=192.168.1.1,dns=192.168.1.53"

/*
 * The pick of n guests' YAML as vm reads it (vm_map_merge), the hs[i]'th
 * address on vmfull0 each: a VM's nic line, every third a container's,
 * after its static lan0 line, quoted when quoted.  UINT32_MAX when a
 * YAML is not read.
 */
static uint32_t
pick_of(const unsigned *hs, size_t n, int quoted, uint32_t top)
{
	struct vm_map	*ms;
	char		 y[192], why[128];
	uint32_t	 a = 0;
	size_t		 i;

	if ((ms = calloc(n + 1, sizeof(*ms))) == NULL)
		return (UINT32_MAX);
	for (i = 0; i < n && a == 0; i++) {
		if (i % 3 == 2)
			(void)snprintf(y, sizeof(y), "nic:\n  - " M
			    "addr=192.168.1.9/24,via=192.168.1.1\n  - %s"
			    "vmfull0,mac=52:54:00:00:02:%02x,"
			    "addr=10.83.87.%u%s\n",
			    quoted ? "\"" : "", (unsigned)i & 0xff, hs[i],
			    quoted ? "\"" : "");
		else
			(void)snprintf(y, sizeof(y), quoted ?
			    "m: 1G\nnic: \"vmfull0,mac=52:54:00:00:01:%02x,"
			    "addr=10.83.87.%u\"\n" : "m: 1G\nnic: vmfull0,"
			    "mac=52:54:00:00:01:%02x,addr=10.83.87.%u\n",
			    (unsigned)i & 0xff, hs[i]);
		if (vm_map_merge(&ms[i], "f.yaml", y, strlen(y), VM_VERSION, why,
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

/* s's NICs as a YAML's nic list, into m.  0, or -1. */
static int
nics_of(struct vm_map *m, const char *const *s, size_t n)
{
	size_t	i;
	int	rc = 0;

	for (i = 0; i < n; i++)
		rc |= vm_map_add(m, VM_NIC_KEY, s[i]);
	return (rc);
}

/* A nic line read, and the lines refused. */
static void
parse(void)
{
	static const char *const	bad[] = {
		"", ",mac=52:54:00:00:00:01,dhcp",
		"lan1,mac=52:54:00:00:00:01,dhcp",
		"vmnat0,mac=52:54:00:00:00:01,addr=10.83.87.5",
		"lan0,dhcp", "vmfull0,addr=10.83.87.5",
		"lan0,mac=52:54:00:00:00:01",
		"user,mac=52:54:00:00:00:01",
		"lan0,mac=52:54:00:00:00:01,addr=10.83.87.5",
		"user,addr=10.83.87.5",
		"vmfull0,mac=52:54:00:00:00:01,dhcp",
		"vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.5,dhcp",
		"vmfull0,mac=52:54:00:00:00:01,addr=10.83.86.5",
		"vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.1",
		"vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.200",
		"vmfull0,mac=52:54:00:00:00:01,addr=10.83.87",
		"lan0,mac=52:54:00:00:00,dhcp",
		"lan0,mac=52:54:00:00:00:0g,dhcp",
		"lan0,mac=52:54:00:00:00:011,dhcp",
		"lan0,mac=,dhcp",
		"lan0,mac=52:54:00:00:00:01,mac=52:54:00:00:00:02,dhcp",
		"lan0,mac=52:54:00:00:00:01,dhcp,dhcp",
		"lan0,mac=52:54:00:00:00:01,dhcp,",
		"lan0,mac=52:54:00:00:00:01,dhcp,model=e1000",
		"user,dhcp,hostfwd=tcp:127.0.0.1:2222-:22",
		"LAN0,mac=52:54:00:00:00:01,dhcp",
		NULL };
	static const char *const	ctbad[] = {
		M "addr=192.168.1.5/24",
		M "addr=192.168.1.5,via=192.168.1.1",
		M "addr=192.168.1.5/33,via=192.168.1.1",
		M "addr=10.83.87.5/24,via=10.83.87.1",
		M "addr=192.168.1.5/24,via=192.168.2.1",
		M "addr=192.168.1.5/24,via=x",
		M "addr=192.168.1.5/24,via=192.168.1.1,dns=224.0.0.1",
		M "addr=192.168.1.5/24,via=192.168.1.1,dhcp",
		M "addr=192.168.1.5/24,via=192.168.1.1,via=192.168.1.2",
		M "via=192.168.1.1,dhcp",
		M "dns=192.168.1.1,dhcp",
		"vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.5,via=10.83.87.1",
		"user,addr=192.168.1.5/24,via=192.168.1.1",
		"vmfull0,dhcp",
		"lan0,via=192.168.1.1",
		NULL };
	struct vm_nic			n;
	char				why[256], b[VM_NIC_STR];
	size_t				i;
	int				ok = 1;

	tally_check(vm_nic_parse("lan0,mac=52:54:00:1c:3e:72,dhcp", 0, &n, why,
	    sizeof(why)) == 0 && strcmp(n.net, "lan0") == 0 &&
	    n.br == NULL && strcmp(n.mac, "52:54:00:1c:3e:72") == 0 &&
	    n.macb[3] == 0x1c && n.macb[5] == 0x72 && n.addr == 0,
	    "parse: lan0, its MAC, dhcp (%s)", why);
	tally_check(vm_nic_parse("vmguest0,mac=52:54:00:6c:cc:e4,"
	    "addr=10.83.86.2", 0, &n, why, sizeof(why)) == 0 &&
	    n.br == &vm_brs[1] && n.addr == GUEST(2) && n.macb[4] == 0xcc,
	    "parse: vmguest0, its MAC, its address (%s)", why);
	tally_check(vm_nic_parse("vmisolated0,addr=10.83.85.191,"
	    "mac=52-54-00-AB-cd-Ef", 0, &n, why, sizeof(why)) == 0 &&
	    n.br == &vm_brs[2] && n.addr == ISO(191) && n.macb[3] == 0xab &&
	    n.macb[5] == 0xef && strcmp(n.mac, "52-54-00-AB-cd-Ef") == 0,
	    "parse: any order, a MAC with '-' and capitals kept as written, "
	    ".191 (%s)", why);
	tally_check(vm_nic_parse("user,dhcp", 0, &n, why, sizeof(why)) == 0 &&
	    n.mac[0] == '\0' && vm_nic_parse("user,mac=52:54:00:00:00:09,"
	    "dhcp", 0, &n, why, sizeof(why)) == 0 && n.macb[5] == 9,
	    "parse: user, its MAC or qemu's (%s)", why);
	for (i = 0; bad[i] != NULL; i++) {
		why[0] = '\0';
		if (vm_nic_parse(bad[i], 0, &n, why, sizeof(why)) != -1 ||
		    why[0] == '\0') {
			tally_detail("not refused: %s", bad[i]);
			ok = 0;
		}
	}
	tally_check(ok, "parse: no net, another net, no MAC on a bridge, no "
	    "dhcp, an address off lan0's and user's or off its pool, dhcp "
	    "on a bridge, a MAC not one, a part twice, empty or qemu's: "
	    "refused");
	(void)vm_nic_parse("lan0,dhcp", 0, &n, why, sizeof(why));
	tally_check(strcmp(why, "lan0,dhcp: no mac=") == 0, "parse: why says "
	    "the line: %s", why);

	/* Written back as read. */
	ok = 1;
	for (i = 0; i < 3; i++) {
		static const char *const	good[] = {
			"lan0,mac=52:54:00:1c:3e:72,dhcp",
			"vmguest0,mac=52:54:00:6c:cc:e4,addr=10.83.86.2",
			"user,dhcp" };

		ok &= vm_nic_parse(good[i], 0, &n, why, sizeof(why)) == 0;
		vm_nic_str(&n, b, sizeof(b));
		ok &= strcmp(b, good[i]) == 0;
	}
	tally_check(ok, "str: each line written as read");

	/* A container's: lan0's static address; a user's, its net alone. */
	tally_check(vm_nic_parse(STATIC, 1, &n, why, sizeof(why)) == 0 &&
	    n.br == NULL && !n.asked && !n.lan.dhcp &&
	    n.lan.addr == 0xC0A80132U && n.lan.bits == 24 &&
	    n.lan.gw == 0xC0A80101U && n.lan.dns == 0xC0A80135U,
	    "ct: lan0's addr=/bits, via=, dns= (%s)", why);
	vm_nic_str(&n, b, sizeof(b));
	tally_check(strcmp(b, STATIC) == 0, "ct: lan0's static line written "
	    "as read: %s", b);
	tally_check(vm_nic_parse(STATIC, 0, &n, why, sizeof(why)) == -1 &&
	    strcmp(why, STATIC ": lan0's addr=: a container's; a VM's lan0 "
	    "is dhcp") == 0, "ct: a VM's lan0 static refused: %s", why);
	ok = 1;
	for (i = 0; i < 3; i++) {
		static const char *const	asked[] = { "lan0", "lan0,dhcp",
		    "vmguest0" };

		ok &= vm_nic_parse(asked[i], 1, &n, why, sizeof(why)) == 0 &&
		    n.asked && n.mac[0] == '\0' && n.addr == 0 &&
		    n.lan.dhcp == (i == 1);
		vm_nic_str(&n, b, sizeof(b));
		ok &= strcmp(b, asked[i]) == 0;
		ok &= vm_nic_parse(asked[i], 0, &n, why, sizeof(why)) == -1;
	}
	tally_check(ok, "ct: a user's line of its net alone, lan0's dhcp "
	    "too, taken and written as read; a VM's refused");
	for (i = 0, ok = 1; ctbad[i] != NULL; i++) {
		why[0] = '\0';
		if (vm_nic_parse(ctbad[i], 1, &n, why, sizeof(why)) != -1 ||
		    why[0] == '\0') {
			tally_detail("not refused: %s", ctbad[i]);
			ok = 0;
		}
	}
	tally_check(ok, "ct: lan0's address with no via= or bits, of the "
	    "bridges' block, the gateway off its subnet, a word not an "
	    "address, dhcp too, a part twice; via= or dns= off lan0; a "
	    "bridge's net with dhcp or no mac=: refused");
	(void)vm_nic_parse("lan0,mac=52:54:00:00:00:01,addr=192.168.1.5/24",
	    1, &n, why, sizeof(why));
	tally_check(strstr(why, ": addr=<addr>/<bits>,via=<gateway>, then "
	    "dns=<addr>") != NULL, "ct: why says the words: %s", why);
}

/*
 * create's lines (vm_nic_add): a list, one or many; qemu's words of
 * them, in the key's place; a line refused at its line.
 */
static void
yaml_words(void)
{
	static const char	two[] = "device: virtio-rng-pci\nnic:\n"
	    "  - lan0,mac=52:54:00:1c:3e:72,dhcp\n"
	    "  - vmguest0,mac=52:54:00:6c:cc:e4,addr=10.83.86.2\n"
	    "drive: file=a.img,if=virtio\n";
	static const char	user[] = "nic: user,dhcp\nm: 1G\n";
	static const char	bad[] = "m: 1G\nnic:\n"
	    "  - lan0,mac=52:54:00:1c:3e:72,dhcp\n"
	    "  - vmfull0,mac=52:54:00:1c:3e:73,dhcp\n";
	struct vm_argv		a = { NULL, 0, 0 };
	struct vm_map		m = { NULL, 0 };
	struct vm_nic		n;
	char			why[256], got[1024], *y;
	size_t			i;
	int			rc, snap;

	memset(&n, 0, sizeof(n));
	(void)strlcpy(n.net, "lan0", sizeof(n.net));
	(void)strlcpy(n.mac, "52:54:00:00:00:01", sizeof(n.mac));
	n.lan.dhcp = 1;
	rc = vm_nic_add(&m, &n);
	y = rc == 0 ? vm_map_yaml(&m, NULL) : NULL;
	tally_check(y != NULL && strcmp(y, "nic:\n"
	    "  - lan0,mac=52:54:00:00:00:01,dhcp\n") == 0,
	    "yaml: one NIC, a list of one, lan0's dhcp said");
	free(y);
	(void)strlcpy(n.net, FULL, sizeof(n.net));
	(void)strlcpy(n.mac, "52:54:00:00:00:02", sizeof(n.mac));
	n.br = &vm_brs[0];
	n.addr = NAT(2);
	rc = vm_nic_add(&m, &n);
	y = rc == 0 ? vm_map_yaml(&m, NULL) : NULL;
	tally_check(y != NULL && strcmp(y, "nic:\n"
	    "  - lan0,mac=52:54:00:00:00:01,dhcp\n"
	    "  - vmfull0,mac=52:54:00:00:00:02,addr=10.83.87.2\n") == 0,
	    "yaml: two, each all of it on one line, no netdev, device or "
	    "bridge key");
	free(y);
	vm_map_free(&m);

	snap = 0;
	rc = vm_conf_parse("f.yaml", two, sizeof(two) - 1, &a, &snap, why,
	    sizeof(why));
	got[0] = '\0';
	for (i = 0; rc == 0 && i < a.n; i++) {
		(void)strlcat(got, a.v[i], sizeof(got));
		(void)strlcat(got, "|", sizeof(got));
	}
	tally_check(rc == 0 && strcmp(got, "-device|virtio-rng-pci|"
	    "-netdev|bridge,id=n0,br=lan0|"
	    "-device|virtio-net-pci,netdev=n0,romfile=,mac=52:54:00:1c:3e:72|"
	    "-netdev|bridge,id=n1,br=vmguest0|"
	    "-device|virtio-net-pci,netdev=n1,romfile=,mac=52:54:00:6c:cc:e4|"
	    "-drive|file=a.img,if=virtio|") == 0,
	    "words: each NIC's netdev and device, in nic's place: %s",
	    rc == 0 ? got : why);
	vm_argv_free(&a);
	rc = vm_conf_parse("f.yaml", user, sizeof(user) - 1, &a, &snap, why,
	    sizeof(why));
	tally_check(rc == 0 && a.n == 6 && strcmp(a.v[1], "user,id=n0") == 0 &&
	    strcmp(a.v[3], "virtio-net-pci,netdev=n0,romfile=") == 0,
	    "words: user net, qemu's MAC: user,id=n0 and no mac=");
	vm_argv_free(&a);
	rc = vm_conf_parse("f.yaml", bad, sizeof(bad) - 1, &a, &snap, why,
	    sizeof(why));
	tally_check(rc != 0 && strncmp(why, "f.yaml:4: nic: vmfull0,", 23) ==
	    0, "words: a line refused at its line: %s", why);
	vm_argv_free(&a);
}

/*
 * A VM's NICs (vm_nics): each its place, n<i>, a bridge NIC its tap's
 * name of its MAC and its number among them; user net none; lan0 and
 * user twice taken; a bridge of vm_brs twice, a line refused, past max
 * refused.
 */
static void
nics(void)
{
	static const char *const	three[] = {
	    "lan0,mac=52:54:00:41:42:43,dhcp", "user,dhcp",
	    "vmfull0,mac=52:54:00:44:45:46,addr=10.83.87.9" };
	static const char *const	twice[] = {
	    "lan0,mac=52:54:00:41:42:43,dhcp",
	    "lan0,mac=52:54:00:41:42:44,dhcp", "user,dhcp", "user,dhcp",
	    "vmguest0,mac=52:54:00:41:42:45,addr=10.83.86.3",
	    "vmguest0,mac=52:54:00:41:42:46,addr=10.83.86.4" };
	struct vm_nic			n[VM_NICS_MAX];
	struct vm_map			m = { NULL, 0 };
	char				why[256], nd[VM_NIC_STR];
	char				dev[VM_NIC_STR];
	int				k;

	(void)nics_of(&m, three, 3);
	k = vm_nics(&m, 0, n, VM_NICS_MAX, why, sizeof(why));
	tally_check(k == 3 && n[0].i == 0 && strcmp(n[0].tap,
	    "swmq4142430") == 0 && n[1].i == 1 && n[1].tap[0] == '\0' &&
	    n[2].i == 2 && strcmp(n[2].tap, "swmq4445461") == 0 &&
	    n[2].addr == NAT(9), "nics: lan0's swmq4142430, user's none, "
	    "vmfull0's swmq4445461 (%d)", k);
	vm_nic_words(&n[2], nd, sizeof(nd), dev, sizeof(dev));
	tally_check(strcmp(nd, "bridge,id=n2,br=vmfull0") == 0 &&
	    strcmp(dev, "virtio-net-pci,netdev=n2,romfile=,"
	    "mac=52:54:00:44:45:46") == 0,
	    "nics: the third's words n2's: %s %s", nd, dev);
	tally_check(vm_nic_id("user,id=n0") && vm_nic_id("e1000,netdev=n12,"
	    "mac=52:54:00:00:00:01") && vm_nic_id("bridge,br=lan0,id=n3") &&
	    !vm_nic_id("user,id=n0x") && !vm_nic_id("user,id=hf0") &&
	    !vm_nic_id("user,id=n") && !vm_nic_id("x,myid=n0"),
	    "nics: ids n<digits> the tool's, in id= or netdev=; n0x, hf0, n "
	    "not");
	tally_check(vm_nics(&m, 0, n, 2, why, sizeof(why)) == -1 &&
	    strstr(why, "past 2") != NULL, "nics: past max refused: %s", why);
	vm_map_free(&m);
	(void)nics_of(&m, twice, 4);
	tally_check(vm_nics(&m, 0, n, VM_NICS_MAX, why, sizeof(why)) == 4 &&
	    strcmp(n[0].tap, "swmq4142430") == 0 &&
	    strcmp(n[1].tap, "swmq4142441") == 0,
	    "nics: lan0 twice, user twice, each its own tap or none");
	vm_map_free(&m);
	(void)nics_of(&m, &twice[4], 2);
	tally_check(vm_nics(&m, 0, n, VM_NICS_MAX, why, sizeof(why)) == -1 &&
	    strcmp(why, "vmguest0: twice") == 0,
	    "nics: a bridge of vm_brs twice refused: %s", why);
	vm_map_free(&m);
	(void)vm_map_add(&m, VM_NIC_KEY, "lan0,dhcp");
	tally_check(vm_nics(&m, 0, n, VM_NICS_MAX, why, sizeof(why)) == -1,
	    "nics: a line refused: %s", why);
	vm_map_free(&m);
	(void)vm_map_add(&m, "m", "1G");
	tally_check(vm_nics(&m, 0, n, VM_NICS_MAX, why, sizeof(why)) == 0,
	    "nics: no nic key, none");
	vm_map_free(&m);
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
	    "nic: vmfull0,mac=52:54:00:00:00:05,addr=10.83.87.5\n"
	    "forward:\n  - tcp:8080:80\n  - udp:53:53\n",
	    "nic: vmfull0,mac=52:54:00:00:00:06,addr=10.83.87.6\nforward:\n"
	    "  - tcp:8080:81\n  - tcp:2222:22\n  - tcp:22:22\n",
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

	/*
	 * A pool: a VM's .5, two; a container's .6, 8080 again skipped, its
	 * 22 kept; none's.
	 */
	memset(&t, 0, sizeof(t));
	t.m = calloc(3, sizeof(*t.m));
	for (i = 0; t.m != NULL && i < 3; i++)
		if (vm_map_merge(&t.m[i], "f.yaml", ys[i], strlen(ys[i]),
		    VM_VERSION, why,
		    sizeof(why)) == 0)
			t.nm++;
	n = t.nm == 3 ? vm_fwds(&t, g, 8) : 0;
	tally_check(n == 2 && g[0].host == 8080 && g[0].guest == 80 &&
	    g[0].addr == NAT(5) && g[1].host == 2222 && g[1].addr == NAT(6) &&
	    vm_fwd_same(&g[0], &g[0]) && !vm_fwd_same(&g[0], &g[1]),
	    "fwds: every guest's, a VM's and a container's, a host port "
	    "again, the box's own (udp 53, tcp 22) and one of no address "
	    "skipped (%zu)", n);
	n = t.nm == 3 ? vm_fwds(&t, g, 1) : 0;
	tally_check(n == 1, "fwds: max of them, the rest said");
	for (i = 0; i < t.nm; i++)
		vm_map_free(&t.m[i]);
	free(t.m);

	/* A one-item list written as a list; a scalar as a scalar. */
	y = "forward:\n  - tcp:1:2\ninit: a b\n";
	rc = vm_map_merge(&m, "f.yaml", y, strlen(y), VM_VERSION, why,
	    sizeof(why));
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
 * The pins (vm_pins): a VM's NICs, each by its tap's name, vmfull0's with
 * its address, lan0's with none; a container's (the last t.nct) MAC of
 * its vmfull0 line, its port's name by the NIC's place; one with no
 * address, and one on lan0 alone, none; a VM whose nic line is refused,
 * or with a user NIC alone, skipped; a second guest at an address taken,
 * or with a MAC taken, refused.
 */
static void
pins(void)
{
	static const char	*ys[] = {
		"nic: vmfull0,mac=52:54:00:0a:0b:0c,addr=10.83.87.5\n",
		"nic: vmfull0,mac=zz,addr=10.83.87.7\n",
		"nic: [\"lan0,mac=52:54:00:41:42:43,dhcp\", "
		"\"vmfull0,mac=52:54:00:44:45:46,addr=10.83.87.8\"]\n",
		"nic: lan0,mac=52:54:00:0a:0b:0c,dhcp\n",
		"nic: user,mac=52:54:00:51:52:53,dhcp\n",
		"nic: [\"lan0,mac=52:54:00:01:02:03,dhcp\", "
		"\"vmfull0,mac=52:54:00:0d:0e:0f,addr=10.83.87.6\"]\n",
		"nic: vmfull0,mac=52:54:00:11:12:13\n",
		"nic: lan0,mac=52:54:00:21:22:23,addr=192.168.1.5/24,"
		"via=192.168.1.1\n",
		"nic: vmfull0,mac=52:54:00:31:32:33,addr=10.83.87.5\n",
	};
	struct net_nat_pin	p[16];
	struct vm_text		t;
	char			why[128];
	size_t			i, n, ny = sizeof(ys) / sizeof(ys[0]);

	memset(&t, 0, sizeof(t));
	t.m = calloc(ny, sizeof(*t.m));
	for (i = 0; t.m != NULL && i < ny; i++)
		if (vm_map_merge(&t.m[i], "p.yaml", ys[i], strlen(ys[i]),
		    VM_VERSION, why,
		    sizeof(why)) == 0)
			t.nm++;
	t.nct = 4;
	n = t.nm == ny ? vm_pins(&t, p, 16) : 0;
	tally_check(n == 4 && p[0].addr == NAT(5) && p[0].mac[3] == 0x0a &&
	    p[0].mac[5] == 0x0c && strcmp(p[0].port, "swmq0a0b0c0") == 0 &&
	    p[1].addr == 0 && strcmp(p[1].port, "swmq4142430") == 0 &&
	    p[2].addr == NAT(8) && strcmp(p[2].port, "swmq4445461") == 0 &&
	    p[3].addr == NAT(6) && p[3].mac[3] == 0x0d &&
	    strcmp(p[3].port, "swmc0d0e0f1") == 0,
	    "pins: a VM's by its tap swmq0a0b0c0, its address; both NICs of "
	    "a VM, lan0's with no address; a container's, its port "
	    "swmc0d0e0f1; none with no address, on lan0 alone or a line "
	    "refused, nor a second at .5, a second MAC, a user NIC (%zu)", n);
	tally_check(vm_pin_mac_taken(p, n, p[1].mac) &&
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
	static const char *const both[] = {
	    "lan0,mac=52:54:00:00:00:01,dhcp",
	    "vmfull0,mac=52:54:00:00:00:02,addr=10.83.87.2" };
	static const char *const pair[] = {
	    "vmguest0,mac=52:54:00:00:00:0a,addr=10.83.86.2",
	    "vmisolated0,mac=52:54:00:00:00:0b,addr=10.83.85.2" };
	static const char	old[] = "netdev: bridge,id=n0,br=vmfull0\n"
	    "device: virtio-net-pci,netdev=n0,mac=52:54:00:00:00:02\n"
	    "vmfull0: 10.83.87.5\n";
	unsigned		all[190];
	struct vm_nat_seed	s[VM_BRS];
	struct vm_map		m = { NULL, 0 };
	char			why[128], ip[16];
	uint32_t		ga;
	size_t			i;
	int			rc;

	tally_plan(63);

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

	parse();
	yaml_words();
	nics();

	/* The seed's words: the NIC on vmfull0's MAC, not lan0's. */
	rc = nics_of(&m, both, 2);
	tally_check(rc == 0 && vm_nat_seed(&m, s, why, sizeof(why)) == 1 &&
	    strcmp(s[0].mac, "52:54:00:00:00:02") == 0 &&
	    strcmp(s[0].addr, "10.83.87.2/24") == 0 &&
	    strcmp(s[0].gw, "10.83.87.1") == 0,
	    "seed: vmfull0's MAC, its address/24, the gateway");
	tally_check(strcmp(s[0].dns, "10.83.87.1") == 0,
	    "seed: the resolver the gateway, never the host's");

	/* list's address on vmfull0: its NIC's, lan0's first or not. */
	ip[0] = '\0';
	tally_check(vm_nat_addr(&m, ip, sizeof(ip)) == 1 &&
	    strcmp(ip, "10.83.87.2") == 0, "list: both, vmfull0's address");
	ip[0] = '\0';
	tally_check(vm_nat_addr(&m, ip, 10) == 0 && ip[0] == '\0',
	    "list: no room, none");
	tally_check(vm_br_on(&m) == VM_NIC_BR(0), "on: vmfull0 alone");
	vm_map_free(&m);

	/* A container's words, from its YAML's MAC and address alone. */
	memset(s, 0, sizeof(s));
	vm_nat_seed_set(&s[0], &vm_brs[0], "52:54:00:aa:bb:cc", NAT(9), 1);
	tally_check(strcmp(s[0].mac, "52:54:00:aa:bb:cc") == 0 &&
	    strcmp(s[0].addr, "10.83.87.9/24") == 0 &&
	    strcmp(s[0].gw, "10.83.87.1") == 0 &&
	    strcmp(s[0].dns, s[0].gw) == 0,
	    "seed: a container's, its MAC and address, the gateway twice");

	/*
	 * Two bridges, vmguest0 and vmisolated0: each its words, vmguest0's
	 * the gateway and resolver, vmisolated0's neither: no route there.
	 */
	rc = nics_of(&m, pair, 2);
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
	vm_map_free(&m);
	(void)nics_of(&m, &pair[1], 1);
	tally_check(vm_fwd_addr_get(&m, &ga) == 0,
	    "fwd: vmisolated0's alone, none: no forward into it");
	vm_map_free(&m);

	/* user net alone, lan0 alone: no NIC on vmfull0, no words. */
	(void)vm_map_add(&m, VM_NIC_KEY, "user,mac=52:54:00:00:00:03,dhcp");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == 0 &&
	    vm_br_on(&m) == 0, "seed: user net alone, no words");
	vm_map_free(&m);
	(void)nics_of(&m, both, 1);
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == 0,
	    "seed: lan0 alone, no vmfull0 words");
	vm_map_free(&m);

	/* Refused: a line not a NIC; its address -1, its seed none. */
	(void)vm_map_add(&m, VM_NIC_KEY, "vmfull0,mac=52:54:00:00:00:05,"
	    "addr=10.83.88.5");
	tally_check(vm_nat_seed(&m, s, why, sizeof(why)) == -1 &&
	    strstr(why, "addr=10.83.88.5") != NULL &&
	    vm_br_addr_get(&m, &vm_brs[0], &ga) == -1 &&
	    vm_br_addr_get(&m, &vm_brs[1], &ga) == -1,
	    "seed: an address off the subnet: %s", why);
	vm_map_free(&m);

	/* A VM's keys from before nic: none of its NICs or addresses. */
	rc = vm_map_merge(&m, "o.yaml", old, sizeof(old) - 1, VM_VERSION, why,
	    sizeof(why));
	tally_check(rc == 0 && vm_br_addr_get(&m, &vm_brs[0], &ga) == 0 &&
	    vm_nat_seed(&m, s, why, sizeof(why)) == 0 && vm_br_on(&m) == 0,
	    "old: netdev, device, a vmfull0 key: no NIC, no address read");
	vm_map_free(&m);

	/* The pick: none taken, .2; past the highest; then the lowest. */
	tally_check(pick_of(two, 0, 0, 0) == NAT(2), "pick: none taken, .2");
	tally_check(pick_of(two, 2, 0, 0) == NAT(4), "pick: .2 .3 taken, .4");
	tally_check(pick_of(two, 2, 1, 0) == NAT(4),
	    "pick: .2 .3 taken, quoted (the YAML as read), .4");
	tally_check(pick_of(hole, 3, 0, 0) == NAT(10),
	    "pick: .2 .4 .9 taken, .9 a container's, .10 (a removed VM's "
	    ".3 last)");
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

	fwds();
	pins();
	return (tally_done());
}
