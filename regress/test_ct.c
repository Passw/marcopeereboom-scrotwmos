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
 * test_ct -- swmtool ct with no privilege: nothing run, no namespace,
 * no cgroup.
 *
 *   conf      ct_conf_parse (vm_conf.c): the defaults (runsvdir over
 *	       Void's default services, no limit, no net); each key; init
 *	       split at blanks, or a list; each refusal at its line: an
 *	       unknown key, a bad size, number, net or bind, a value twice,
 *	       a box's init (/sbin/init, runit, runit-init, /etc/runit/2),
 *	       a relative init, and vm's YAML rules (an anchor); version 1
 *	       taken, a newer one or one not a number refused
 *   range     ct_range_scan (vm_deps.c): a container's line found, two
 *	       containers' each; refused: no line, short, out of the
 *	       window, meeting another line (the build range); start 0:
 *	       the lowest aligned start no line meets, ct's lines and the
 *	       build's skipped over
 *   service   sv_lay (sv.c) into a sandbox: a container's run, no
 *	       control/t; a temporary one's run, down and finish; a VM's
 *	       control/t
 *   past      seccomp_install_past: a syscall past the last ENOSYS
 *   nl        seccomp_install_deny_rules: nftables' and xfrm's netlink
 *	       refused, rtnetlink's made
 *   pid1      ct_pid1_words: the cgroup exact, the uid, the parent
 *   killed    the kill's mark: made, read, cleared, no link followed;
 *	       vm list -v and ct list -v say it
 *   args      swmtool ct: usage, a bad name, not root (a user with no
 *	       record; --temp, create -P, allow, deny, placed, userboot
 *	       refused), allow's refusals, list with none
 *   disk      the size parse (ct_size) -d and a size's disk take, a
 *	       root's project id from its range, a place's from its uid,
 *	       the sum a user's cap holds, the wrapper's disk file
 *   rootless  ct_subid_retire, ct_subid_starts, ct_range_scan as a
 *	       user's place (vm_deps.c), the helper's wire (ct_place_req_ok),
 *	       its disk (a create's alone, 0 to 2^62)
 *	       and what a user's YAML may not have (ct_user_refuse)
 *   spent     a failed create's range spent and merged: 4000 leave one
 *	       line; ct_range_new's start free in both files, they apart;
 *	       shadow's lock (ct_subid_lock): a dead pid's removed, a live
 *	       one's waited on and refused; two waiters on one
 *	       stale lock hold it in turn
 *   net       vmnat's wire (ct_nat_req_ok), a user's YAML that asks for
 *	       its NICs, root's record of them (vmnat's), the record's
 *	       grants (ct allow -f, -l), a user's port's pin (vm_pins)
 */

#include "installer/ct.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/net_nat.h"	/* struct net_nat_pin */
#include "lib/libsession/seccomp.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#include <linux/dqblk_xfs.h>
#include <linux/fs.h>		/* FS_IOC_FSGETXATTR */
#include <linux/netlink.h>
#include <linux/quota.h>
#include <netinet/in.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	W[] = "/tmp/test_ct.XXXXXX";

/* ct_conf_parse of y: its return, c, err in why. */
static int
conf(const char *y, struct ct_conf *c, char *why, size_t n)
{
	why[0] = '\0';
	return (ct_conf_parse("t.yaml", y, strlen(y), c, why, n));
}

/* y refused, its why starting with want. */
static void
refused(const char *y, const char *want, const char *what)
{
	struct ct_conf	c;
	char		why[512];
	int		rc;

	rc = conf(y, &c, why, sizeof(why));
	tally_check(rc == -1 && strncmp(why, want, strlen(want)) == 0,
	    "conf: %s refused (\"%s\")", what, why);
}

/* y's version as a map reads it (vm_version_of); -1 not read. */
static int
version_of(const char *y)
{
	struct vm_map	m = { NULL, 0 };
	char		why[256];
	int		v = -1;

	if (vm_map_merge(&m, "t.yaml", y, strlen(y), CT_VERSION, why,
	    sizeof(why)) == 0)
		v = vm_version_of(&m);
	vm_map_free(&m);
	return (v);
}

/* A container's lan0 line's first words, its MAC. */
#define L	"lan0,mac=52:54:00:1a:2b:3c,"

/* A container's nic line l refused, its why "t.yaml:1: nic: <l>: want...". */
static void
refused_nic(const char *l, const char *want, const char *what)
{
	char	y[256], w[512];

	(void)snprintf(y, sizeof(y), "nic: \"%s\"\n", l);
	(void)snprintf(w, sizeof(w), "t.yaml:1: nic: %s: %s", l, want);
	refused(y, w, what);
}

/* W/rel's words, n bytes at most; "" when unread. */
static void
slurp(const char *rel, char *b, size_t n)
{
	char	p[PATH_MAX];
	ssize_t	r;
	int	fd;

	b[0] = '\0';
	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	if ((fd = open(p, O_RDONLY)) < 0)
		return;
	if ((r = read(fd, b, n - 1)) > 0)
		b[r] = '\0';
	(void)close(fd);
}

/* W/rel's mode, or -1. */
static mode_t
mode_of(const char *rel)
{
	struct stat	sb;
	char		p[PATH_MAX];

	(void)snprintf(p, sizeof(p), "%s/%s", W, rel);
	return (lstat(p, &sb) == 0 ? sb.st_mode & 07777 : (mode_t)-1);
}

/*
 * out has a row whose first word is name and whose word col (from 0) is
 * want: the stop column, after vmfull0 (vm, 8) or after range (ct, 8);
 * ct's ip after stop (9, -a's 10).
 */
static int
has_row(const char *out, const char *name, int col, const char *want)
{
	const char	*l;
	char		 row[512], w[12][32];
	size_t		 n;

	for (l = out; *l != '\0'; l += n + (l[n] == '\n')) {
		n = strcspn(l, "\n");
		if (n >= sizeof(row))
			continue;
		memcpy(row, l, n);
		row[n] = '\0';
		if (sscanf(row, "%31s %31s %31s %31s %31s %31s %31s %31s %31s "
		    "%31s %31s %31s", w[0], w[1], w[2], w[3], w[4], w[5], w[6],
		    w[7], w[8], w[9], w[10], w[11]) <= col ||
		    strcmp(w[0], name) != 0)
			continue;
		return (strcmp(w[col], want) == 0);
	}
	return (0);
}

/* cmd's output (stdout and stderr) into out, n bytes; its exit, or -1. */
static int
run(const char *cmd, char *out, size_t n)
{
	FILE	*f;
	size_t	 k;
	int	 st;

	out[0] = '\0';
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	k = fread(out, 1, n - 1, f);
	out[k] = '\0';
	st = pclose(f);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static void
t_conf(void)
{
	struct ct_conf	c;
	char		why[512], lw[CT_LAN_STR];
	int		rc;

	rc = conf("net: none\n", &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[0], CT_INIT) == 0 &&
	    strcmp(c.init[1], "-P") == 0 && strcmp(c.init[2], CT_SVDIR) == 0 &&
	    c.init[3] == NULL && c.memory == -1 && c.cpus == 0 &&
	    c.pids == -1 && c.net == CT_NET_NONE && c.nbind == 0,
	    "conf: defaults, runsvdir -P %s, no limit (%s)", CT_SVDIR, why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("init: /usr/bin/httpd  web\t--port 3000\nmemory: 1G\n"
	    "cpus: 2\npids: 4096\nnet: host\nbind:\n  - /srv/d:/data\n"
	    "  - /srv/r:/etc/ro:ro\n", &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[0], "/usr/bin/httpd") == 0 &&
	    strcmp(c.init[1], "web") == 0 && strcmp(c.init[2], "--port") ==
	    0 && strcmp(c.init[3], "3000") == 0 && c.init[4] == NULL &&
	    c.memory == 1073741824 && c.cpus == 2 && c.pids == 4096 &&
	    c.net == CT_NET_HOST && c.nbind == 2 &&
	    strcmp(c.bind[0].host, "/srv/d") == 0 &&
	    strcmp(c.bind[0].path, "/data") == 0 && !c.bind[0].ro &&
	    strcmp(c.bind[1].path, "/etc/ro") == 0 && c.bind[1].ro &&
	    !c.bind[0].dev && !c.bind[1].dev,
	    "conf: each key; init split at blanks; bind :ro (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("bind: /dev/dri/renderD128:/dev/dri/renderD128\n", &c, why,
	    sizeof(why));
	tally_check(rc == 0 && c.nbind == 1 && c.bind[0].dev &&
	    strcmp(c.bind[0].path, "/dev/dri/renderD128") == 0,
	    "conf: a bind under /dev taken, a device's (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("init:\n  - /bin/sh\n  - -c\n  - sleep 1\nmemory: 512M\n",
	    &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[0], "/bin/sh") == 0 &&
	    strcmp(c.init[1], "-c") == 0 && strcmp(c.init[2], "sleep 1") ==
	    0 && c.init[3] == NULL && c.memory == 512 * 1048576,
	    "conf: init a list, an item one word, its blanks kept; 512M (%s)",
	    why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("nic: " L "addr=192.168.1.50/24,via=192.168.1.1\n", &c, why,
	    sizeof(why));
	tally_check(rc == 0 && c.net == CT_NET_BRIDGE && c.nnic == 1 &&
	    strcmp(c.nic[0].br, "lan0") == 0 && c.nic[0].mac[3] == 0x1a &&
	    c.nic[0].mac[5] == 0x3c && c.nat[0] == 0 && !c.asked &&
	    c.lan.addr == 0xC0A80132 && c.lan.bits == 24 &&
	    c.lan.gw == 0xC0A80101 && c.lan.dns == 0,
	    "conf: a lan0 nic line, its mac, its address and gateway (%s)",
	    why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("nic: " L "dhcp\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.net == CT_NET_BRIDGE && c.nnic == 1 &&
	    c.lan.dhcp && c.lan.addr == 0 && c.lan.gw == 0,
	    "conf: lan0's dhcp, no address of its own (%s)", why);
	if (rc == 0) {
		ct_lan_str(&c.lan, lw, sizeof(lw));
		tally_check(strcmp(lw, "dhcp") == 0,
		    "conf: lan0's dhcp said back as dhcp (%s)", lw);
		ct_conf_free(&c);
	} else
		tally_check(0, "conf: lan0's dhcp said back: no conf");
	rc = conf("nic:\n  - lan0,mac=52:54:00:00:00:01,addr=10.0.0.9/8,"
	    "via=10.0.0.1,dns=10.0.0.53\n  - vmfull0,mac=52:54:00:00:00:02,"
	    "addr=10.83.87.7\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.net == CT_NET_BRIDGE && c.nnic == 2 &&
	    strcmp(c.nic[0].br, "lan0") == 0 &&
	    strcmp(c.nic[1].br, "vmfull0") == 0 && c.nic[0].mac[5] == 1 &&
	    c.nic[1].mac[5] == 2 && c.nat[0] == (vm_brs[0].net | 7) &&
	    c.lan.addr == 0x0A000009 && c.lan.bits == 8 &&
	    c.lan.dns == 0x0A000035,
	    "conf: lan0 and vmfull0, each its line, its mac, vmfull0's "
	    "address, lan0's resolver (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("nic:\n  - vmguest0,mac=52:54:00:00:00:03,addr=10.83.86.7\n"
	    "  - vmisolated0,mac=52:54:00:00:00:04,addr=10.83.85.7\n", &c,
	    why, sizeof(why));
	tally_check(rc == 0 && c.nnic == 2 && strcmp(c.nic[0].br,
	    "vmguest0") == 0 && strcmp(c.nic[1].br, "vmisolated0") == 0 &&
	    c.nat[0] == 0 && c.nat[1] == (vm_brs[1].net | 7) &&
	    c.nat[2] == (vm_brs[2].net | 7),
	    "conf: vmguest0 and vmisolated0, each its address (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("nic:\n  - lan0,dhcp\n  - vmfull0\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.asked && c.nnic == 2 && c.lan.dhcp &&
	    c.nat[0] == 0, "conf: a user's, each line its net alone, lan0's "
	    "dhcp asked (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("init: [/bin/sh, -c, \"trap '' TERM; while :; do sleep 1; "
	    "done\"]\n", &c, why, sizeof(why));
	tally_check(rc == 0 && strcmp(c.init[2], "trap '' TERM; while :; do "
	    "sleep 1; done") == 0 && c.init[3] == NULL,
	    "conf: a flow list's quoted item one word (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);

	rc = conf("version: 1\nnet: none\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.net == CT_NET_NONE,
	    "conf: version 1 taken (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	rc = conf("version: 2\nnet: none\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.net == CT_NET_NONE,
	    "conf: version 2 taken (%s)", why);
	if (rc == 0)
		ct_conf_free(&c);
	tally_check(version_of("version: 2\nnet: none\n") == 2 &&
	    version_of("version: 1\nnet: lan0\n") == 1 &&
	    version_of("version: 02\n") == 2 && version_of("net: none\n") ==
	    0, "version: a map's read, 2, 1, 02 as 2, none 0 (vmnat's "
	    "record refused but at CT_VERSION's)");
	refused("version: 3\nnet: none\n", "t.yaml:1: version: a newer "
	    "swmtool's format; this one reads 0 to 2", "a newer version");
	refused("version: x\n", "t.yaml:1: version: not a number",
	    "a version not a number");
	refused("drive: x\n", "t.yaml:1: drive: not a container's key",
	    "an unknown key");
	refused("memory: 1X\n", "t.yaml:1: memory: a size", "a bad size");
	refused("memory: 0\n", "t.yaml:1: memory: a size", "a size of 0");
	refused("memory: [1G, 2G]\n", "t.yaml:1: memory: one value",
	    "a size twice");
	refused("cpus: 0\n", "t.yaml:1: cpus: one number", "0 CPUs");
	refused("cpus: 1025\n", "t.yaml:1: cpus: one number", "1025 CPUs");
	refused("pids: 2x\n", "t.yaml:1: pids: one number", "a bad pids");
	refused("net: wifi\n", "t.yaml:1: net: none or host: a NIC is a nic "
	    "line", "a bad net");
	refused("net: vmfull0\n", "t.yaml:1: net: none or host: a NIC is a "
	    "nic line", "version 1's net of a bridge");
	refused("net: [none, host]\n", "t.yaml:1: net: one value, none or "
	    "host", "none in a list");
	refused("net: none\nnic: " L "dhcp\n", "t.yaml: net: none or host, "
	    "with no nic", "net none with a NIC");
	refused("mac: 52:54:00:00:00:01\n", "t.yaml:1: mac: not a "
	    "container's key", "version 1's mac");
	refused("lan0: dhcp\n", "t.yaml:1: lan0: not a container's key",
	    "version 1's lan0");
	refused("vmfull0: 10.83.87.5\n", "t.yaml:1: vmfull0: not a "
	    "container's key", "version 1's bridge address");
	refused("nic: vmnat0,mac=52:54:00:00:00:01,addr=10.83.87.5\n",
	    "t.yaml:1: nic: vmnat0,mac=52:54:00:00:00:01,addr=10.83.87.5: net "
	    "not one of", "vmnat0, no alias of vmfull0");
	refused("nic:\n  - vmisolated0,mac=52:54:00:00:00:01,addr=10.83.85.5\n"
	    "  - vmguest0,mac=52:54:00:00:00:02,addr=10.83.86.5\n",
	    "t.yaml:3: nic: lan0, then vmfull0,vmguest0,vmisolated0, each "
	    "once", "the bridges out of order");
	refused("nic:\n  - " L "dhcp\n  - lan0,mac=52:54:00:00:00:02,dhcp\n",
	    "t.yaml:3: nic: lan0, then vmfull0,vmguest0,vmisolated0, each "
	    "once", "lan0 twice");
	refused("nic:\n  - vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.5\n"
	    "  - lan0,mac=52:54:00:00:00:02,dhcp\n", "t.yaml:3: nic: lan0, "
	    "then vmfull0", "vmfull0 before lan0");
	refused("nic: user,dhcp\n", "t.yaml:1: nic: lan0 or one of vmfull0,"
	    "vmguest0,vmisolated0: a container has no user net", "a user net");
	refused("nic:\n  - lan0,dhcp\n  - vmfull0,mac=52:54:00:00:00:01,"
	    "addr=10.83.87.5\n", "t.yaml: nic: each line whole, or each its "
	    "net alone (a user's)", "a line whole beside one asked");
	refused("nic: lan0,mac=53:54:00:00:00:01,dhcp\n", "t.yaml:1: nic: "
	    "mac=: a MAC of the pool's", "a group's MAC");
	refused("nic: lan0,mac=02:00:00:00:00:01,dhcp\n", "t.yaml:1: nic: "
	    "mac=: a MAC of the pool's", "a MAC not the pool's");
	refused_nic("lan0,mac=52:54:00:00:00:01x,dhcp", "mac=", "a MAC and "
	    "more");
	refused_nic("vmfull0,mac=52:54:00:00:00:01", "addr= alone, its "
	    "bridge's", "vmfull0, no address");
	refused_nic("vmisolated0,mac=52:54:00:00:00:01,addr=10.83.87.5",
	    "addr= alone, its bridge's", "vmfull0's address on vmisolated0");
	refused_nic("vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.200",
	    "addr= alone, its bridge's", "an address past the pool");
	refused_nic("lan0,mac=52:54:00:00:00:01", "no dhcp",
	    "lan0 of no way");
	refused_nic(L "addr=224.0.0.5/24,via=224.0.0.1", "addr=<addr>/<bits>",
	    "a multicast address");
	refused_nic(L "addr=127.0.0.5/8,via=127.0.0.1", "addr=<addr>/<bits>",
	    "a loopback address");
	refused_nic(L "addr=192.168.1.5/24,via=192.168.1.255", "an address "
	    "of its subnet, the gateway on it", "the broadcast as the gateway");
	refused_nic(L "addr=192.168.1.5/24,via=192.168.1.0", "an address of "
	    "its subnet, the gateway on it", "the network as the gateway");
	refused_nic(L "addr=10.83.87.50/24,via=10.83.87.1", "an address of "
	    "the LAN's, not the bridges' block", "vmfull0's subnet");
	refused_nic(L "addr=10.83.85.50/24,via=10.83.85.1", "an address of "
	    "the LAN's, not the bridges' block", "vmisolated0's subnet");
	refused_nic(L "addr=192.168.1.5/24", "addr=<addr>/<bits>,via=",
	    "lan0 with no gateway");
	refused_nic(L "addr=192.168.1.5,via=192.168.1.1", "addr=<addr>/<bits>",
	    "lan0 with no bits");
	refused_nic(L "addr=192.168.1.5/33,via=192.168.1.1",
	    "addr=<addr>/<bits>", "33 bits");
	refused_nic(L "addr=192.168.1.5/24,via=192.168.2.1", "an address of "
	    "its subnet, the gateway on it", "a gateway off its subnet");
	refused_nic(L "addr=192.168.1.0/24,via=192.168.1.1", "an address of "
	    "its subnet", "the subnet's own address");
	refused_nic(L "addr=192.168.1.5/24,via=192.168.1.1,dns=",
	    "dns=: not mac=", "dns= with no address");
	refused_nic(L "addr=192.168.1.5/24,via=192.168.1.1,dhcp",
	    "addr=<addr>/<bits>", "a static address and dhcp");
	refused("bind: /srv:/proc/x\n", "t.yaml:1: bind: /dev, or a path "
	    "under /proc or /sys", "a bind under /proc");
	refused("bind: /srv:/sys\n", "t.yaml:1: bind: /dev, or a path under "
	    "/proc or /sys", "a bind on /sys");
	refused("bind: /dev/dri:/dev\n", "t.yaml:1: bind: /dev, or a path "
	    "under /proc or /sys", "a bind on /dev itself");
	refused("bind: /dev/tty0:/dev/console\n", "t.yaml:1: bind: a node "
	    "pid 1 lays in /dev itself", "a bind over pid 1's console");
	refused("bind: /dev/tty0:/dev/pts/0\n", "t.yaml:1: bind: a node "
	    "pid 1 lays in /dev itself", "a bind beneath pid 1's devpts");
	refused("bind: /dev/zero:/dev/null\n", "t.yaml:1: bind: a node "
	    "pid 1 lays in /dev itself", "a bind over a node pid 1 binds");
	refused("bind: /dev/zero:/dev/stdin\n", "t.yaml:1: bind: a node "
	    "pid 1 lays in /dev itself", "a bind over a link pid 1 makes");
	refused("bind: srv:/d\n", "t.yaml:1: bind: host:path", "a relative "
	    "host");
	refused("bind: /srv:/a/../etc\n", "t.yaml:1: bind: host:path",
	    "a path with ..");
	refused("bind: /srv\n", "t.yaml:1: bind: host:path", "no path");
	refused("bind: /srv:/d:rw\n", "t.yaml:1: bind: host:path", "rw");
	refused("bind: /srv:/d/\n", "t.yaml:1: bind: host:path",
	    "a path ending in /");
	refused("init: /sbin/init\n", "t.yaml: init: /sbin/init: a box's",
	    "/sbin/init");
	refused("init: /usr/bin/runit-init\n", "t.yaml: init: /usr/bin/"
	    "runit-init: a box's", "runit-init");
	refused("init: /etc/runit/2\n", "t.yaml: init: /etc/runit/2: a box's",
	    "runit's stage 2");
	refused("init: sh\n", "t.yaml: init: sh: not absolute",
	    "a relative init");
	refused("init:\n", "t.yaml:1: init: a value", "an empty init");
	refused("net: &a none\n", "t.yaml:1: an anchor", "an anchor");
	refused("net: none\nnet: host\n", "t.yaml:2: net: twice",
	    "a key twice");
}

static void
t_range(void)
{
	unsigned long	next;
	char		why[256];
	const char	*two = "marco:100000:65536\n-ct:1073741824:65536\n"
	    "scrotwmos-build:196608:65536\n# a comment\n"
	    "-ct:1073872896:65536\n";
	int		rc;

	rc = ct_range_scan(two, strlen(two), ct_at.owner, 1073741824, &next,
	    why, sizeof(why));
	tally_check(rc == 0, "range: -ct:1073741824, 2^30, found (%s)", why);
	rc = ct_range_scan(two, strlen(two), ct_at.owner, 1073872896, &next,
	    why, sizeof(why));
	tally_check(rc == 0, "range: a second container's (%s)", why);
	rc = ct_range_scan(two, strlen(two), ct_at.owner, 0, &next, why,
	    sizeof(why));
	tally_check(rc == 0 && next == 1073807360, "range: free, the first "
	    "gap from 2^30: %lu (%s)", next, why);
	next = 0;
	rc = ct_range_scan("marco:100000:65536\n", 19, ct_at.owner, 0, &next,
	    why, sizeof(why));
	tally_check(rc == 0 && next == 1073741824, "range: a stock subuid's "
	    "first, 2^30: %lu (%s)", next, why);
	rc = ct_range_scan(two, strlen(two), ct_at.owner, 1073938432, &next,
	    why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "no -ct:1073938432:65536") == 0,
	    "range: no line refused (%s)", why);
	/* The ct user's line from before: an account's, newuidmap's to map. */
	rc = ct_range_scan("ct:1073741824:65536\n", 20, ct_at.owner,
	    1073741824, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "no -ct:1073741824:65536") == 0,
	    "range: the ct user's line no root container's (%s)", why);
	rc = ct_range_scan("-ct:1073741824:4096\n", 20, ct_at.owner,
	    1073741824, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "-ct:1073741824:4096: not 65536 "
	    "ids") == 0, "range: short refused (%s)", why);
	rc = ct_range_scan("-ct:327680:65536\n", 17, ct_at.owner, 327680,
	    &next, why, sizeof(why));
	tally_check(rc == -1 && strncmp(why, "-ct 327680:65536: not", 21) == 0,
	    "range: below 2^30, among the tree's ids, refused (%s)", why);
	rc = ct_range_scan("-ct:2147483648:65536\n", 21, ct_at.owner,
	    2147483648UL, &next, why, sizeof(why));
	tally_check(rc == -1 && strncmp(why, "-ct 2147483648:65536: not",
	    25) == 0, "range: 2^31 up refused (%s)", why);
	rc = ct_range_scan("-ct:1073741824:65536\nbig:1073700000:100000\n", 43,
	    ct_at.owner, 1073741824, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "-ct 1073741824:65536 meets "
	    "big's 1073700000:100000") == 0,
	    "range: meeting another's line refused (%s)", why);
	rc = ct_range_scan("-ct:x:1\n", 8, ct_at.owner, 1073741824, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strcmp(why, "line 1: not name:start:count") ==
	    0, "range: a bad line refused (%s)", why);
	/* A VM's ids (vm_ids): its own name, -vm-<name>, never ct's. */
	rc = ct_range_scan("-vm-web:1073741824:65536\n", 25, "-vm-web",
	    1073741824, &next, why, sizeof(why));
	tally_check(rc == 0, "range: a VM's ids, -vm-web's line (%s)", why);
	rc = ct_range_scan("-vm-web:1073741824:65536\n", 25, "-vm-we",
	    1073741824, &next, why, sizeof(why));
	tally_check(rc == -1, "range: a VM's ids, a shorter name's not");
	rc = ct_range_scan("-vm-web:1073741824:65536\n", 25, CT_OWNER, 0,
	    &next, why, sizeof(why));
	tally_check(rc == 0 && next == 1073807360, "range: a VM's ids, no "
	    "container's range (%lu)", next);
}

/* The kind's user: none, sockets are not opened here. */
static int
no_user(const char *name, uid_t *uid, gid_t *gid)
{
	(void)name;
	(void)uid;
	(void)gid;
	return (-1);
}

static void
t_service(void)
{
	char			 sv[PATH_MAX], svc[PATH_MAX], run[PATH_MAX];
	char			 b[1024];
	struct sv_kind		 ct = { "ct", "/nonexistent", NULL, NULL,
	    NULL, "/var/log", "/usr/local/bin/swmtool", 0, 1, no_user,
	    CT_VERSION };
	struct sv_kind		 vm = { "vm", "/nonexistent", NULL, NULL,
	    NULL, "/var/log", "/usr/local/bin/swmtool", 1, 0, no_user,
	    VM_VERSION };

	(void)snprintf(sv, sizeof(sv), "%s/sv", W);
	(void)snprintf(svc, sizeof(svc), "%s/service", W);
	(void)snprintf(run, sizeof(run), "%s/run", W);
	(void)mkdir(sv, 0755);
	ct.sv = vm.sv = sv;
	ct.service = vm.service = svc;
	ct.run = vm.run = run;

	tally_check(sv_lay(&ct, "web", 0) == 0, "service: ct web laid");
	slurp("sv/ct-web/run", b, sizeof(b));
	tally_check(strcmp(b, "#!/bin/sh\n# scrotwmos: swmtool ct, web\n"
	    "exec 2>&1\nexec /usr/local/bin/swmtool ct run web\n") == 0 &&
	    mode_of("sv/ct-web/run") == 0755, "service: its run, 0755 (%s)",
	    b);
	slurp("sv/ct-web/log/run", b, sizeof(b));
	tally_check(strcmp(b, "#!/bin/sh\nmkdir -p /var/log/ct-web\nexec svlogd "
	    "-tt /var/log/ct-web\n") == 0 && mode_of("sv/ct-web/log/run") ==
	    0755, "service: its log, svlogd in /var/log/ct-web (%s)", b);
	tally_check(mode_of("sv/ct-web/control") == (mode_t)-1 &&
	    mode_of("sv/ct-web/down") == (mode_t)-1,
	    "service: no control/t (runsv's TERM is the stop), no down");
	slurp("sv/ct-web/finish", b, sizeof(b));
	tally_check(strcmp(b, "#!/bin/sh\n# scrotwmos: what its run left goes "
	    "when it stops.\nexec /usr/local/bin/swmtool ct finish web\n") == 0 &&
	    mode_of("sv/ct-web/finish") == 0755,
	    "service: its finish cleans what the run left (%s)", b);
	tally_check(sv_lay(&ct, "web", 1) == 0, "service: temp laid");
	slurp("run/web.sv/run", b, sizeof(b));
	tally_check(strstr(b, "ct run --temp web\n") != NULL,
	    "service: temp's run --temp (%s)", b);
	slurp("run/web.sv/finish", b, sizeof(b));
	tally_check(strstr(b, "swmtool ct finish web\nexec rm -f ") != NULL &&
	    strstr(b, "/service/ct-web.temp\n") != NULL &&
	    mode_of("run/web.sv/down") == 0644,
	    "service: temp's finish removes its link; down (%s)", b);
	tally_check(sv_lay(&vm, "t1", 0) == 0, "service: vm t1 laid");
	slurp("sv/vm-t1/control/t", b, sizeof(b));
	tally_check(strstr(b, "exec /usr/local/bin/swmtool vm term t1\n") !=
	    NULL, "service: a VM's control/t, its power button (%s)", b);
	tally_check(mode_of("sv/vm-t1/finish") == (mode_t)-1,
	    "service: a VM's no finish");
}

/*
 * seccomp_install_past in a child: pidfd_open, past the last, ENOSYS;
 * getppid, before it, its answer.
 */
static void
t_past(void)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == 0) {
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
		    seccomp_install_past(SYS_pidfd_open - 1,
		    SECCOMP_RET_ERRNO | ENOSYS) != 0)
			_exit(2);
		if (syscall(SYS_pidfd_open, getpid(), 0) != -1 ||
		    errno != ENOSYS)
			_exit(3);
		_exit(getppid() > 0 ? 0 : 4);
	}
	st = -1;
	if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st))
		st = WEXITSTATUS(st);
	tally_check(st == 0, "past: a syscall past the last ENOSYS, one before "
	    "it answered (%d)", st);
}

/*
 * seccomp_install_deny_rules in a child, ct_filter's shape for a
 * container with NICs: a netlink socket of nftables' or xfrm's refused,
 * rtnetlink's made.
 */
static void
t_nl(void)
{
	static const struct seccomp_rule	r[] = {
		{ SYS_socket, 0, AF_NETLINK, 2, NETLINK_NETFILTER },
		{ SYS_socket, 0, AF_NETLINK, 2, NETLINK_XFRM },
	};
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
		    seccomp_install_deny_rules(r, 2, SECCOMP_RET_ERRNO |
		    EPROTONOSUPPORT) != 0)
			_exit(2);
		if (socket(AF_NETLINK, SOCK_RAW, NETLINK_NETFILTER) != -1 ||
		    errno != EPROTONOSUPPORT ||
		    socket(AF_NETLINK, SOCK_RAW, NETLINK_XFRM) != -1 ||
		    errno != EPROTONOSUPPORT)
			_exit(3);
		/*
		 * The kernel reads the family and protocol as ints: a high
		 * word on either is no way past the rule.
		 */
		if (syscall(SYS_socket, (unsigned long)AF_NETLINK |
		    0xFFFFFFFF00000000UL, (unsigned long)SOCK_RAW,
		    (unsigned long)NETLINK_NETFILTER | 0x100000000UL) != -1 ||
		    errno != EPROTONOSUPPORT)
			_exit(5);
		_exit((fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)) >= 0 ?
		    0 : 4);
	}
	st = -1;
	if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st))
		st = WEXITSTATUS(st);
	tally_check(st == 0, "nl: nftables' and xfrm's netlink refused, a "
	    "high word on its family and protocol too; rtnetlink's made (%d)",
	    st);
}

/*
 * A tree past the fd limit's depth, 1100 directories deep, a file at the
 * bottom: remove_beneath and shift_beneath (ids to themselves) walk it
 * with 64 fds, one held at a time.
 */
static void
t_deep(void)
{
	struct shift	r = { getuid(), getuid(), getgid(), getgid(), 1 };
	struct rlimit	rl = { 64, 64 }, was;
	char		p[PATH_MAX];
	pid_t		pid;
	int		st, fd, sub, i;

	(void)snprintf(p, sizeof(p), "%s/deep", W);
	if ((pid = fork()) == 0) {
		if (mkdir(p, 0755) != 0 || (fd = open(p, O_RDONLY |
		    O_DIRECTORY)) < 0)
			_exit(2);
		for (i = 0; i < 1100; i++) {
			if (mkdirat(fd, "d", 0755) != 0 || (sub = openat(fd,
			    "d", O_RDONLY | O_DIRECTORY)) < 0)
				_exit(3);
			(void)close(fd);
			fd = sub;
		}
		if ((sub = openat(fd, "f", O_WRONLY | O_CREAT, 0644)) < 0)
			_exit(4);
		(void)close(sub);
		(void)close(fd);
		if (getrlimit(RLIMIT_NOFILE, &was) != 0 ||
		    setrlimit(RLIMIT_NOFILE, &rl) != 0)
			_exit(5);
		/* By W's fd, as create's: shift_acl reads through it. */
		if ((fd = open(W, O_RDONLY | O_DIRECTORY)) < 0 ||
		    shift_beneath(fd, "deep", &r) != 0)
			_exit(6);
		if (remove_beneath(fd, "deep") != 0)
			_exit(7);
		_exit(access(p, F_OK) == 0 ? 8 : 0);
	}
	st = -1;
	if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st))
		st = WEXITSTATUS(st);
	tally_check(st == 0, "deep: a tree 1100 deep shifted and removed with "
	    "64 fds (%d)", st);
}

/*
 * A child in a user namespace of its own, its maps unwritten, held till
 * *hold is closed: its pid, or -1 (no user namespace here).
 */
static pid_t
userns_child(int *hold)
{
	pid_t	pid;
	char	c = 'n';
	int	p[2], q[2];

	if (pipe2(p, O_CLOEXEC) != 0)
		return (-1);
	if (pipe2(q, O_CLOEXEC) != 0 || (pid = fork()) < 0) {
		(void)close(p[0]);
		(void)close(p[1]);
		return (-1);
	}
	if (pid == 0) {
		(void)close(p[1]);
		(void)close(q[0]);
		if (unshare(CLONE_NEWUSER) == 0)
			c = 'y';
		if (write(q[1], &c, 1) == 1)
			(void)read(p[0], &c, 1);
		_exit(0);
	}
	(void)close(p[0]);
	(void)close(q[1]);
	if (read(q[0], &c, 1) != 1 || c != 'y') {
		(void)close(p[1]);
		(void)close(q[0]);
		(void)waitpid(pid, NULL, 0);
		return (-1);
	}
	(void)close(q[0]);
	*hold = p[1];
	return (pid);
}

static void
userns_end(pid_t pid, int hold)
{
	(void)close(hold);
	(void)waitpid(pid, NULL, 0);
}

/* pid's uid_map and gid_map, their words one blank apart, into b. */
static void
maps_words(pid_t pid, char *b, size_t n)
{
	static const char *const	 file[] = { "uid_map", "gid_map" };
	char				 p[64], t[256], *w, *s;
	size_t				 i, k = 0;
	ssize_t				 r;
	int				 fd;

	b[0] = '\0';
	for (i = 0; i < sizeof(file) / sizeof(file[0]); i++) {
		(void)snprintf(p, sizeof(p), "/proc/%d/%s", (int)pid, file[i]);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		r = read(fd, t, sizeof(t) - 1);
		(void)close(fd);
		t[r > 0 ? r : 0] = '\0';
		for (s = t; (w = strsep(&s, " \t\n")) != NULL;)
			if (*w != '\0' && k < n)
				k += (size_t)snprintf(b + k, n - k, "%s%s",
				    k > 0 ? " " : "", w);
	}
}

/*
 * ct_pid1_open's refusal: a process not in <name>/ct (this test's child,
 * in a user namespace of its own) gets no fd, and no map is written.
 */
static void
t_pid1_open(void)
{
	char	m[256];
	pid_t	pid;
	int	hold, fd;

	if ((pid = userns_child(&hold)) < 0) {
		tally_skip("pid1: open: no user namespace here");
		return;
	}
	fd = ct_pid1_open("web", pid, getuid(), getpid(), "uid_map",
	    O_WRONLY);
	maps_words(pid, m, sizeof(m));
	tally_check(fd < 0 && m[0] == '\0', "pid1: open: a process not in "
	    "web/ct refused, no map written (%s)", m);
	if (fd >= 0)
		(void)close(fd);
	userns_end(pid, hold);
}

/*
 * test_ct_boot's, as root in its box: a child in a user namespace of its
 * own tried by ct_pid1_open (name's cgroup, uid 0, this its parent) in
 * another cgroup, then in CT_CGROUP/<name>/ct with another uid, another
 * parent, then all its own; its maps after.  Said on one line: each
 * try's "refused" or "opened", then the maps' words or "none".  0, or 1.
 */
static int
pid1_inner(const char *name)
{
	static const char *const	 how[] = { "cgroup", "uid", "parent",
	    "right" };
	char				 dir[PATH_MAX], p[PATH_MAX + 16];
	char				 v[16], m[256];
	pid_t				 pid;
	size_t				 i;
	int				 hold, fd, ok, n;

	(void)snprintf(dir, sizeof(dir), "%s/%s/ct", ct_at.cgroup, name);
	if ((pid = userns_child(&hold)) < 0)
		return (1);
	for (i = 0; i < sizeof(how) / sizeof(how[0]); i++) {
		if (i == 1) {
			(void)snprintf(p, sizeof(p), "%s/cgroup.procs", dir);
			n = snprintf(v, sizeof(v), "%d", (int)pid);
			ok = (fd = open(p, O_WRONLY | O_CLOEXEC)) >= 0 &&
			    write(fd, v, (size_t)n) == n;
			if (fd >= 0)
				(void)close(fd);
			if (!ok) {
				fprintf(stderr, "%s: not written\n", p);
				userns_end(pid, hold);
				return (1);
			}
		}
		fd = ct_pid1_open(name, pid, i == 1 ? 1 : 0, i == 2 ? 1 :
		    getpid(), "uid_map", O_WRONLY);
		ok = fd >= 0;
		if (fd >= 0)
			(void)close(fd);
		printf("%s %s ", how[i], ok ? "opened" : "refused");
	}
	maps_words(pid, m, sizeof(m));
	printf("maps %s\n", m[0] != '\0' ? m : "none");
	userns_end(pid, hold);
	return (0);
}

/*
 * ct_pid1_words, the one check of a container's pid 1 (ct exec's, the
 * mover's): its cgroup exactly <name>/ct, a nested one or another's
 * refused; its uid; its parent when asked.
 */
static void
t_pid1(void)
{
	static const char	st[] = "Name:\tsh\nPPid:\t42\n"
	    "Uid:\t1073741824\t1073741824\t1073741824\t1073741824\n";
	static const char	ok[] = "0::/" CT_CGROUP_NAME "/web/ct\n";

	tally_check(ct_pid1_words("web", ok, st, 1073741824, 0) &&
	    ct_pid1_words("web", ok, st, 1073741824, 42),
	    "pid1: its cgroup, uid and parent");
	tally_check(!ct_pid1_words("web", "0::/x/" CT_CGROUP_NAME
	    "/web/ct\n", st, 1073741824, 0) &&
	    !ct_pid1_words("web", "0::/" CT_CGROUP_NAME "/web/ct/x\n", st,
	    1073741824, 0) && !ct_pid1_words("we", "0::/" CT_CGROUP_NAME
	    "/web/ct\n", st, 1073741824, 0) && !ct_pid1_words("web",
	    "0::/" CT_CGROUP_NAME "/web/run\n", st, 1073741824, 0),
	    "pid1: a nested cgroup, a deeper one, another's, run's refused");
	tally_check(!ct_pid1_words("web", ok, st, 64124, 0) &&
	    !ct_pid1_words("web", ok, st, 1073741824, 43) &&
	    !ct_pid1_words("web", ok, "PPid:\t42\n", 1073741824, 0),
	    "pid1: another uid, another parent, no Uid line refused");
}

/*
 * ct list -a, root's, in a user and mount namespace of the test's own
 * (tmpfs on /var/lib, /run, /sys/fs/cgroup): a user's record and roots/,
 * one container up by its cgroup, its run this shell, one down, a
 * staged create's .new. not a row; root's own beside them, its owner
 * root.  The rows read by the header's place, as a shell reader would.
 * -v's ip of the one up: vmnat's record's (lan0 then vmfull0), lan0's
 * lease's, its end after it.
 */
static void
t_list_all(void)
{
	char	cmd[3 * PATH_MAX], out[4096];
	int	rc;

	(void)snprintf(cmd, sizeof(cmd), "unshare --map-root-user --mount sh "
	    "-c 'mount -t tmpfs t /var/lib && mount -t tmpfs t /run && "
	    "mount -t tmpfs t /sys/fs/cgroup && "
	    "u=/var/lib/scrotwmos/ct-users && "
	    "g=/sys/fs/cgroup/scrotwmos-ct-users/1000 && "
	    "mkdir -p /var/lib/scrotwmos/ct $u/u1/roots/box1 $u/u1/roots/box2 "
	    "$u/u1/roots/.new.box3 $g/box1/ct $g/box1/run && "
	    "chmod 711 $u/u1 $u/u1/roots && printf \"uid: 1000\\n\" > "
	    "$u/u1.yaml && echo \"net: none\" > /var/lib/scrotwmos/ct/c1.yaml "
	    "&& printf \"populated 1\\nfrozen 0\\n\" > "
	    "$g/box1/ct/cgroup.events && echo $$ > $g/box1/run/cgroup.procs "
	    "&& n=/var/lib/scrotwmos/ct-users-net/u1 && mkdir -p $n "
	    "/run/ct-users-net/u1 && printf \"nic:\\n"
	    "  - lan0,mac=52:54:00:0a:0b:0c,dhcp\\n"
	    "  - vmfull0,mac=52:54:00:0a:0b:0d,addr=10.83.87.9\\n\" > "
	    "$n/box1.yaml && "
	    "echo \"10.9.0.50/24 99\" > /run/ct-users-net/u1/box1.lease "
	    "&& %s ct list -a && %s ct list -v -a' 2>&1", SWMTOOL, SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 0 && strstr(out, "name             owner            "
	    "state pid      uptime  boot\n") != NULL &&
	    has_row(out, "c1", 1, "root") && has_row(out, "box1", 1, "u1") &&
	    has_row(out, "box1", 2, "up") && has_row(out, "box2", 2,
	    "down") && strstr(out, ".new.") == NULL,
	    "list -a: root's and a user's, owner and state by cgroup (%d)\n%s",
	    rc, out);
	tally_check(rc == 0 && strstr(out, "\n  owner: u1\n  boot: ?\n"
	    "  stop: ?\n") != NULL && strstr(out, "\n  range: 0\n  disk: ?\n"
	    "  forward: ?\n") != NULL && strstr(out, "c1: down\n"
	    "  owner: root\n") != NULL,
	    "list -v -a: a block each, a user's range by its root, its "
	    "YAML's words \"?\" (%d)\n%s", rc, out);
	tally_check(strstr(out, "\n  nic: bridge lan0, mac 52:54:00:0a:0b:0c, "
	    "ip 10.9.0.50\n  nic: bridge vmfull0, mac 52:54:00:0a:0b:0d, ip "
	    "10.83.87.9\n") != NULL && strstr(out, "box2: down\n  owner: u1\n"
	    "  boot: ?\n  stop: ?\n  net: ?\n") != NULL &&
	    strstr(out, "c1: down\n  owner: root\n  boot: -\n  stop: -\n"
	    "  net: none\n") != NULL,
	    "list -v -a: vm list -v's nic lines, up, vmnat's record's and "
	    "lease's; no record, net ?; root's net none\n%s", out);
	(void)snprintf(cmd, sizeof(cmd), "%s ct top -v 2>&1; %s ct list -x "
	    "-a 2>&1", SWMTOOL, SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc != 0 && strstr(out, "usage") != NULL,
	    "list/top: a flag not theirs refused (%d)", rc);
}

/*
 * The kill's mark (sv.c): made, read "kill", gone, read "-"; a link
 * planted at its path not followed.  vm list -v and ct list -v, in a user
 * and mount namespace of the test's own (tmpfs on /var/lib, /run): a VM
 * and a container with the mark "kill", one without "-".
 */
static void
t_killed(void)
{
	char	p[PATH_MAX], t[PATH_MAX], cmd[2 * PATH_MAX], out[2048];
	int	rc;

	(void)snprintf(p, sizeof(p), "%s/a.killed", W);
	sv_killed_mark(p, 1);
	tally_check(strcmp(sv_killed(p), "kill") == 0, "killed: marked");
	sv_killed_mark(p, 0);
	tally_check(strcmp(sv_killed(p), "-") == 0, "killed: cleared");
	(void)snprintf(t, sizeof(t), "%s/elsewhere", W);
	(void)symlink(t, p);
	sv_killed_mark(p, 1);
	tally_check(access(t, F_OK) != 0 && strcmp(sv_killed(p), "?") == 0,
	    "killed: a link at its path not followed, read \"?\"");
	(void)snprintf(cmd, sizeof(cmd), "unshare --map-root-user --mount sh "
	    "-c 'mount -t tmpfs t /var/lib && mount -t tmpfs t /run && "
	    "mkdir -p /var/lib/scrotwmos/vm /var/lib/scrotwmos/ct /run/ct/c1 "
	    "&& cd /var/lib/scrotwmos && echo \"m: 1G\" > vm/v1.yaml && "
	    "echo \"m: 1G\" > vm/v2.yaml && : > vm/v1.killed && "
	    "echo \"net: none\" > ct/c1.yaml && echo \"net: none\" > ct/c2.yaml "
	    "&& : > /run/ct/c1/killed && %s vm list -v && %s ct list -v' "
	    "2>&1", SWMTOOL, SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 0 &&
	    strstr(out, "v1: down\n  boot: -\n  stop: kill\n") != NULL &&
	    strstr(out, "v2: down\n  boot: -\n  stop: -\n") != NULL &&
	    strstr(out, "c1: down\n  boot: -\n  stop: kill\n  net: none\n") !=
	    NULL && strstr(out, "c2: down\n  boot: -\n  stop: -\n") != NULL,
	    "killed: list -v says kill for the marked, - else (%d)\n%s", rc,
	    out);
}

/*
 * port, in a user, mount and net namespace of its own (a tmpfs on
 * /var/lib, no listener): ct port adds a forward to a container with a
 * vmfull0 address, its YAML's list, list -v saying it; the same again, a
 * guest with no address, a host port a VM forwards, not a forward,
 * refused; rm takes it, again refused.  vmnat not running, said.
 */
static void
t_port(void)
{
	char	cmd[2048], out[4096];
	int	rc;

	(void)snprintf(cmd, sizeof(cmd), "unshare --map-root-user --mount "
	    "--net sh -c 'mount -t tmpfs t /var/lib && mount -t tmpfs t /run "
	    "&& mkdir -p /var/lib/scrotwmos/vm /var/lib/scrotwmos/ct && "
	    "cd /var/lib/scrotwmos && printf \"nic: vmfull0,"
	    "mac=52:54:00:0a:0b:0c,addr=10.83.87.9\\n\" > ct/c1.yaml && "
	    "echo \"net: none\" > ct/c2.yaml && printf \"nic: vmfull0,"
	    "mac=52:54:00:0a:0b:0e,addr=10.83.87.10\\nforward:\\n"
	    "  - tcp:18081:81\\n\" > vm/v1.yaml; "
	    "t=%s; $t ct port c1 add tcp:18080:80; echo R1=$?; "
	    "grep -c \"^  - tcp:18080:80$\" ct/c1.yaml; "
	    "$t ct port c1 add tcp:18080:80; echo R2=$?; "
	    "$t ct port c2 add tcp:18082:80; echo R3=$?; "
	    "$t ct port c1 add tcp:18081:80; echo R4=$?; "
	    "$t ct port c1 add tcp:1:2:3; echo R5=$?; "
	    "$t ct list -v | sed -n \"/^c1:/,/^[^ ]/s/^  forward: /L=/p\"; "
	    "$t ct port c1 rm tcp:18080:80; echo R6=$?; "
	    "$t ct port c1 rm tcp:18080:80; echo R7=$?; "
	    "grep -c forward ct/c1.yaml' 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 1 && strstr(out, "R1=0\n1\n") != NULL &&
	    strstr(out, "vmnat not running") != NULL &&
	    strstr(out, "L=tcp:18080:80\n") != NULL,
	    "port: a forward added, its YAML's list, list -v; vmnat said "
	    "(%d)\n%s", rc, out);
	tally_check(strstr(out, "has tcp:18080:80 already\nR2=1") != NULL &&
	    strstr(out, "no address on vmfull0,vmguest0: a forward needs "
	    "one\nR3=1") != NULL &&
	    strstr(out, "forwarded already\nR4=1") != NULL &&
	    strstr(out, "R5=2") != NULL,
	    "port: the same again, no address, a VM's host port, not a "
	    "forward: refused\n%s", out);
	tally_check(strstr(out, "forward tcp:18080:80 removed") != NULL &&
	    strstr(out, "R6=0") != NULL &&
	    strstr(out, "no forward tcp:18080:80\nR7=1\n0") != NULL,
	    "port: rm takes it, the key gone; again refused\n%s", out);
}

static void
t_args(void)
{
	char	cmd[PATH_MAX + 64], out[1024];
	int	rc;

	(void)snprintf(cmd, sizeof(cmd), "%s ct 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2 && strncmp(out, "usage: swmtool ct start", 23) ==
	    0, "args: no command: usage, 2 (%d)", rc);
	(void)snprintf(cmd, sizeof(cmd), "%s ct frob web 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2, "args: an unknown command: 2 (%d)", rc);
	(void)snprintf(cmd, sizeof(cmd), "%s ct start ../x 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2 && strstr(out, "../x: not container's name") !=
	    NULL, "args: a bad name: 2 (%s)", out);
	if (geteuid() != 0) {
		(void)snprintf(cmd, sizeof(cmd), "%s ct start web 2>&1",
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 1 && strstr(out, ": not allowed: swmtool "
		    "ct allow ") != NULL,
		    "args: start, a user with no record: refused (%s)", out);
		(void)snprintf(cmd, sizeof(cmd), "%s ct exec web id 2>&1",
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 1 && strstr(out, ": not allowed: swmtool "
		    "ct allow ") != NULL,
		    "args: exec, a user with no record: refused (%s)", out);
		(void)snprintf(cmd, sizeof(cmd), "%s ct start --temp web 2>&1",
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 2 && strstr(out, "web: --temp is root's") !=
		    NULL, "args: a user's --temp: refused (%s)", out);
		(void)snprintf(cmd, sizeof(cmd), "%s ct create web void-1 "
		    "small -n none -P xbps 2>&1", SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 2 && strstr(out, "-a's address, -P and -p "
		    "are root's create's") != NULL, "args: a user's create -P: refused "
		    "(%s)", out);
		(void)snprintf(cmd, sizeof(cmd), "%s ct allow nobody 2>&1; "
		    "%s ct deny nobody 2>&1; %s ct placed 2>&1; "
		    "%s ct userboot nobody 2>&1", SWMTOOL, SWMTOOL, SWMTOOL,
		    SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(strcmp(out, "ct: needs root\nct: needs root\n"
		    "ct: needs root\nct: needs root\n") == 0,
		    "args: allow, deny, placed, userboot: root's (%s)", out);
	} else {
		tally_skip("args: not root's refusals: root");
		tally_skip("args: not root's refusals: root");
		tally_skip("args: not root's refusals: root");
		tally_skip("args: not root's refusals: root");
		tally_skip("args: not root's refusals: root");
	}
	(void)snprintf(cmd, sizeof(cmd), "%s ct allow ../x 2>&1; echo R=$?; "
	    "%s ct allow Bob 2>&1; %s ct allow a -q 1 2>&1; "
	    "%s ct allow a -p 0 2>&1; %s ct allow a -d 512M 2>&1", SWMTOOL,
	    SWMTOOL, SWMTOOL, SWMTOOL, SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(strstr(out, "../x: not a user's name\nR=2\n") != NULL &&
	    strstr(out, "Bob: not a user's name") != NULL &&
	    strstr(out, "usage: swmtool ct allow <user> [-m size] "
	    "[-p pids] [-d disk]") != NULL &&
	    strstr(out, "-p 0: 1 to ") != NULL &&
	    strstr(out, "-d 512M: a size, 1G at least") != NULL,
	    "args: allow's refusals before root: a bad name, no -q, -p 0, "
	    "-d below the place's own (%s)", out);
	(void)snprintf(cmd, sizeof(cmd), "%s ct start --temp 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2, "args: --temp with no name: usage (%d)", rc);
	(void)snprintf(cmd, sizeof(cmd), "%s ct list -x 2>&1", SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 2, "args: list -x: usage (%d)", rc);
}

/* ct_subid_edit of in, add or take out start's line: out, and rc. */
static int
edit(const char *in, unsigned long start, int add, char *out, size_t n)
{
	char	*b;
	size_t	 len;
	int	 rc;

	out[0] = '\0';
	if ((rc = ct_subid_edit(in, strlen(in), CT_USER, start, add, &b,
	    &len)) < 0)
		return (rc);
	(void)snprintf(out, n, "%.*s", (int)len, b);
	free(b);
	return (rc);
}

static void
t_subid(void)
{
	const char	*f = "marco:100000:65536\nscrotwmos-build:196608:65536";
	char		 out[512], in[512];
	int		 rc;

	rc = edit(f, 262144, 1, out, sizeof(out));
	tally_check(rc == 0 && strcmp(out, "marco:100000:65536\n"
	    "scrotwmos-build:196608:65536\nct:262144:65536\n") == 0,
	    "subid: added after the last line, its newline made (%s)", out);
	(void)strlcpy(in, out, sizeof(in));
	rc = edit(in, 262144, 1, out, sizeof(out));
	tally_check(rc == 1 && strstr(out, "ct:262144:65536\nct:") == NULL,
	    "subid: added again: there once (%d)", rc);
	rc = edit("ct:262144:65536\r\nct:327680:65536\n", 262144, 0, out,
	    sizeof(out));
	tally_check(rc == 1 && strcmp(out, "ct:327680:65536\n") == 0,
	    "subid: taken out (a CR too), the other kept (%s)", out);
	rc = edit("ct:2621440:65536\nct:262144:6553\n", 262144, 0, out,
	    sizeof(out));
	tally_check(rc == 0 && strcmp(out, "ct:2621440:65536\n"
	    "ct:262144:6553\n") == 0,
	    "subid: only its line whole taken out (%s)", out);
	rc = edit("", 131072, 1, out, sizeof(out));
	tally_check(rc == 0 && strcmp(out, "ct:131072:65536\n") == 0,
	    "subid: an empty file its first line (%s)", out);
}

/* An access ACL on path: its owner's, a named user u, a named group g. */
struct acl_x {
	uint32_t	v;
	struct {
		uint16_t	tag, perm;
		uint32_t	id;
	}		e[6];
};

static int
acl_put(const char *path, uint32_t u, uint32_t g)
{
	struct acl_x	a = { 2, {
		{ 0x01, 7, (uint32_t)-1 },	/* the owner */
		{ 0x02, 5, u },			/* a named user */
		{ 0x04, 5, (uint32_t)-1 },	/* the owning group */
		{ 0x08, 5, g },			/* a named group */
		{ 0x10, 5, (uint32_t)-1 },	/* the mask */
		{ 0x20, 5, (uint32_t)-1 }	/* others */
	} };

	return (setxattr(path, "system.posix_acl_access", &a, sizeof(a), 0));
}

/* path's access ACL's named user and group into *u, *g.  0, or -1. */
static int
acl_ids(const char *path, uint32_t *u, uint32_t *g)
{
	struct acl_x	a;

	if (getxattr(path, "system.posix_acl_access", &a, sizeof(a)) !=
	    (ssize_t)sizeof(a))
		return (-1);
	*u = a.e[1].id;
	*g = a.e[3].id;
	return (0);
}

/*
 * The shift's checks, run as root of a user namespace over the caller's
 * subordinate ids (unshare --map-auto): each a PASS or FAIL line.
 */
static int
shift_inner(const char *d)
{
	struct shift	 r = { 1000, 2000, 1000, 2000, 100 };
	struct stat	 sb, eb, ea;
	uint32_t	 au, ag;
	char		 p[PATH_MAX], q[PATH_MAX];
	int		 fd, dfd, ok;

#define AT(rel)	(snprintf(p, sizeof(p), "%s/shift/%s", d, rel), p)
#define SAY(c, what)	printf("%s %s\n", (c) ? "PASS" : "FAIL", what)
	if (mkdir(AT(""), 0755) != 0 ||
	    mkdir(AT("t"), 0755) != 0 || mkdir(AT("t/sub"), 0755) != 0 ||
	    (fd = open(AT("t/f"), O_WRONLY | O_CREAT, 0755)) < 0 ||
	    close(fd) != 0 || chmod(AT("t/f"), 04755) != 0 ||
	    (fd = open(AT("t/sub/g"), O_WRONLY | O_CREAT, 0644)) < 0 ||
	    close(fd) != 0 || (snprintf(q, sizeof(q), "%s/shift/t/f", d),
	    link(q, AT("t/sub/h"))) != 0 ||
	    symlink("/etc/passwd", AT("t/l")) != 0 ||
	    lchown(AT("t"), 1000, 1000) != 0 ||
	    lchown(AT("t/f"), 1001, 1001) != 0 ||
	    chmod(AT("t/f"), 04755) != 0 ||
	    lchown(AT("t/sub"), 1003, 1003) != 0 ||
	    lchown(AT("t/sub/g"), 1004, 1004) != 0 ||
	    lchown(AT("t/l"), 1002, 1002) != 0 ||
	    acl_put(AT("t/sub"), 1005, 1006) != 0 ||
	    stat("/etc/passwd", &eb) != 0) {
		printf("FAIL tree: %s\n", strerror(errno));
		return (1);
	}
	dfd = open(AT(""), O_RDONLY | O_DIRECTORY);
	ok = shift_beneath(dfd, "t", &r) == 0;
	SAY(ok, "shift: done");
	SAY(lstat(AT("t"), &sb) == 0 && sb.st_uid == 2000 &&
	    sb.st_gid == 2000, "shift: the top moved");
	SAY(lstat(AT("t/f"), &sb) == 0 && sb.st_uid == 2001 &&
	    (sb.st_mode & 07777) == 04755, "shift: setuid kept");
	SAY(lstat(AT("t/sub/g"), &sb) == 0 && sb.st_uid == 2004 &&
	    lstat(AT("t/sub/h"), &sb) == 0 && sb.st_uid == 2001,
	    "shift: beneath, a hard link once");
	SAY(acl_ids(AT("t/sub"), &au, &ag) == 0 && au == 2005 && ag == 2006,
	    "shift: an ACL's named user and group moved");
	SAY(lstat(AT("t/l"), &sb) == 0 && sb.st_uid == 2002 &&
	    stat("/etc/passwd", &ea) == 0 && ea.st_uid == eb.st_uid,
	    "shift: a link moved, never followed");
	(void)lchown(AT("t/sub/g"), 1500, 1500);
	r.uf = r.gf = 2000;
	r.ut = r.gt = 3000;
	SAY(shift_beneath(dfd, "t", &r) == -1 && errno == ERANGE,
	    "shift: an id outside the range stops it");
	/* Its ids no one's outside: gone from in here. */
	(void)close(dfd);
	(void)remove_beneath(AT_FDCWD, AT(""));
#undef AT
#undef SAY
	return (0);
}

static void
t_shift(const char *self)
{
	char		 cmd[2 * PATH_MAX + 64], out[2048], *l, *e;
	int		 n = 0;

	(void)snprintf(cmd, sizeof(cmd), "unshare --map-auto --map-root-user "
	    "%s shift %s 2>&1", self, W);
	(void)run(cmd, out, sizeof(out));
	for (l = out; *l != '\0'; l = e) {
		e = l + strcspn(l, "\n");
		if (*e == '\n')
			*e++ = '\0';
		if (strncmp(l, "PASS ", 5) == 0)
			tally_check(1, "%s", l + 5);
		else if (strncmp(l, "FAIL ", 5) == 0)
			tally_check(0, "%s", l + 5);
		else
			continue;
		n++;
	}
	if (n == 0)
		tally_skip("shift: no user namespace over subordinate ids "
		    "(%s)", out);
	for (; n < 7 && n > 0; n++)
		tally_check(0, "shift: a check unrun");
}

/*
 * create -a dhcp, as root of a user, mount and net namespace of its own
 * (a lan0 bridge, a box user of its own): a subuid line over the DHCP
 * engine's uid refused, then a passwd entry on it; neither, past it.
 */
static void
t_dhcp_id(void)
{
	char	cmd[3072], out[2048], *r1, *r2;
	int	rc;

	(void)snprintf(cmd, sizeof(cmd), "mkdir -p %s/id && cd %s/id && "
	    "echo x:499990:20 > u1 && : > u2 && cat /etc/passwd > p && "
	    "echo d:x:499999:1::/:/bin/false >> p && "
	    "unshare --map-root-user --mount --net sh -c 'mount -t tmpfs t "
	    "/var/lib && mount -t tmpfs t /run && mount -t tmpfs t /etc/sv && "
	    "mount -t tmpfs t /root && mkdir -p /etc/sv/swm-wl /root/.ssh && "
	    "printf \"SWM_USER=\\047root\\047\\n\" > /etc/sv/swm-wl/run && "
	    "echo ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIExample k > "
	    "/root/.ssh/id_ed25519.pub && mkdir -p -m 0700 "
	    "/var/lib/scrotwmos/ct/images/void-1 && ip link add lan0 type "
	    "bridge && mount -t sysfs s /sys && "
	    "t=\"%s ct create c1 void-1 small -n lan0 -a dhcp\" && "
	    "mount --bind u1 /etc/subuid && { $t; echo R1=$?; } && "
	    "mount --bind u2 /etc/subuid && { $t; echo R2=$?; } && "
	    "mount --bind p /etc/passwd && { $t; echo R3=$?; }' 2>&1", W, W,
	    SWMTOOL);
	rc = run(cmd, out, sizeof(out));
	tally_check(rc == 0 && strstr(out, "/etc/subuid: line over "
	    "DHCP engine's id 499999\nR1=1\n") != NULL &&
	    (r1 = strstr(out, "R1=1\n")) != NULL &&
	    (r2 = strstr(r1, "R2=")) != NULL &&
	    memmem(r1, (size_t)(r2 - r1), "DHCP engine", 11) == NULL &&
	    strstr(r2, "/etc/passwd: d's id "
	    "499999 in DHCP engine 499999:1\nR3=1\n") != NULL,
	    "create -a dhcp: a subuid line, then a passwd entry, over the "
	    "engine's uid refused; neither, past it (%d)\n%s", rc, out);
}

/* p's whole contents, a file made or replaced.  0, or -1. */
static int
put_file(const char *p, const char *s, mode_t mode)
{
	int	fd, rc;

	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode)) <
	    0)
		return (-1);
	rc = write(fd, s, strlen(s)) == (ssize_t)strlen(s) &&
	    fchmod(fd, mode) == 0 ? 0 : -1;
	(void)close(fd);
	return (rc);
}

/*
 * One tree, W/<t>, its entries made in order (fwd) or the other way:
 * the same tree either way, whatever order the directory lists.
 */
static int
sum_tree(const char *t, int fwd)
{
	static const char *const	dirs[] = { "", "/d", "/d/e" };
	char				p[PATH_MAX], q[PATH_MAX];
	int				i, rc = 0;

	for (i = 0; i < 3; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s%s", W, t, dirs[i]);
		rc |= mkdir(p, 0755);
	}
	for (i = 0; i < 3; i++) {
		switch (fwd ? i : 2 - i) {
		case 0:
			(void)snprintf(p, sizeof(p), "%s/%s/a", W, t);
			rc |= put_file(p, "one", 0644);
			break;
		case 1:
			(void)snprintf(p, sizeof(p), "%s/%s/d/e/b", W, t);
			rc |= put_file(p, "two", 0755);
			break;
		default:
			(void)snprintf(q, sizeof(q), "%s/%s/d/l", W, t);
			rc |= symlink("e/b", q);
			break;
		}
	}
	return (rc);
}

/* W/sb's sum, against s1: same (1) or not (0); -1 unread. */
static int
sum_same(const char *s1)
{
	char	p[PATH_MAX], s2[SHA256_HEX];

	(void)snprintf(p, sizeof(p), "%s/sb", W);
	if (ct_tree_sum(AT_FDCWD, p, s2) != 0)
		return (-1);
	return (strcmp(s1, s2) == 0);
}

/* rel in W: one of four buffers, so a call may take two of them. */
static const char *
wp(const char *rel)
{
	static char	p[4][PATH_MAX];
	static int	k;

	k = (k + 1) % 4;
	(void)snprintf(p[k], sizeof(p[k]), "%s/%s", W, rel);
	return (p[k]);
}

/*
 * The tree sum: one tree's the same, any order; each change a new one,
 * the change undone the sum back.  The writer and the reader as an
 * image's are: sealed, checked ok; changed, bad; no sum, none.
 */
static void
t_sum(void)
{
	char	s1[SHA256_HEX], s3[SHA256_HEX];
	int	rc, dfd;

	rc = sum_tree("sa", 1);
	rc |= sum_tree("sb", 0);
	rc |= ct_tree_sum(AT_FDCWD, wp("sa"), s1);
	rc |= ct_tree_sum(AT_FDCWD, wp("sa"), s3);
	tally_check(rc == 0 && strcmp(s1, s3) == 0 && sum_same(s1) == 1,
	    "sum: one tree, made in either order, read twice: one sum");
	rc = put_file(wp("sb/a"), "One", 0644);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a file's content changed: another sum");
	rc = put_file(wp("sb/a"), "one", 0644);
	tally_check(rc == 0 && sum_same(s1) == 1,
	    "sum: the content back: the sum back");
	rc = chmod(wp("sb/d/e/b"), 04755);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a file's mode changed (setuid): another sum");
	rc = chmod(wp("sb/d/e/b"), 0755);
	rc |= chmod(wp("sb/d"), 0700);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a directory's mode changed: another sum");
	rc = chmod(wp("sb/d"), 0755);
	rc |= chmod(wp("sb"), 0700);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: the top's mode changed: another sum");
	rc = chmod(wp("sb"), 0755);
	rc |= unlink(wp("sb/d/l"));
	rc |= symlink("../a", wp("sb/d/l"));
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a link's target changed: another sum");
	rc = unlink(wp("sb/d/l"));
	rc |= put_file(wp("sb/d/l"), "e/b", 0777);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a link made a file, its text the target: another sum");
	rc = unlink(wp("sb/d/l"));
	rc |= symlink("e/b", wp("sb/d/l"));
	rc |= rename(wp("sb/a"), wp("sb/d/a"));
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a file moved, its content the same: another sum");
	rc = rename(wp("sb/d/a"), wp("sb/a"));
	rc |= put_file(wp("sb/d/e/c\nd"), "", 0644);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a file named with a newline added: another sum");
	rc = unlink(wp("sb/d/e/c\nd"));
	rc |= unlink(wp("sb/a"));
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a file removed: another sum");
	rc = put_file(wp("sb/a"), "one", 0644);
	rc |= link(wp("sb/a"), wp("sb/d/h"));
	rc |= ct_tree_sum(AT_FDCWD, wp("sb"), s3);
	tally_check(rc == 0 && sum_same(s1) == 0,
	    "sum: a hard link added: another sum");
	rc = unlink(wp("sb/d/h"));
	rc |= put_file(wp("sb/d/h"), "one", 0644);
	tally_check(rc == 0 && sum_same(s3) == 0,
	    "sum: a hard link and a copy of its file: not one sum");
	rc = unlink(wp("sb/d/h"));
	if (setxattr(wp("sb/a"), "user.swm", "x", 1, 0) == 0) {
		tally_check(sum_same(s1) == 0,
		    "sum: an xattr added: another sum");
		(void)removexattr(wp("sb/a"), "user.swm");
	} else
		tally_skip("sum: an xattr added: no user xattrs here");
	tally_check(rc == 0 && sum_same(s1) == 1,
	    "sum: the tree as it was: its first sum");
	/* The writer and the reader, an image's. */
	if ((dfd = open(W, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		tally_fail("sum: %s", W);
		return;
	}
	rc = ct_sum_check(dfd, "sb", dfd, "sb");
	tally_check(rc == CT_SUM_NONE, "sum: no sum: none (%d)", rc);
	rc = ct_sum_seal(dfd, "sb", dfd, "sb", 0) != 0 ? -1 :
	    ct_sum_check(dfd, "sb", dfd, "sb");
	tally_check(rc == CT_SUM_OK && ct_sum_read(dfd, "sb", s3) == 0 &&
	    strcmp(s3, s1) == 0, "sum: sealed: ok, its file the sum (%d)", rc);
	(void)put_file(wp("sb/a"), "One", 0644);
	rc = ct_sum_check(dfd, "sb", dfd, "sb");
	tally_check(rc == CT_SUM_BAD, "sum: changed after the seal: bad (%d)",
	    rc);
	(void)unlink(wp("sb.sha256"));
	(void)put_file(wp("sb.sha256"), "short\n", 0444);
	rc = ct_sum_check(dfd, "sb", dfd, "sb");
	tally_check(rc == -1, "sum: a malformed sum file: refused (%d)", rc);
	(void)close(dfd);
}

/* create, clone, rm, pass, image: refused before root is asked. */
static void
t_create_args(void)
{
	static const struct {
		const char	*args, *want;
		int		 rc;
	} t[] = {
		{ "create web void-1", "usage:", 2 },
		{ "create web void-1 small -n wat", "-n wat: of lan0,vmfull0,"
		    "vmguest0,vmisolated0 (a comma list), none or host", 2 },
		{ "create web void-1 small -n vmnat0", "-n vmnat0: of lan0,"
		    "vmfull0", 2 },
		{ "create web void-1 small -P a,,b", "-P a,,b: not list", 2 },
		{ "create web void-1 small -n lan0 -a dhcpx", "-a dhcpx: "
		    "<addr>/<bits> via <gateway>, then dns <addr> if it names "
		    "its resolver; or dhcp", 2 },
		{ "create web void-1 small -a '10.0.0.5/8 via 10.0.0.1 x'",
		    "<addr>/<bits> via <gateway>", 2 },
		{ "create web void-1 small -d 0", "-d 0: size: digits, then "
		    "K, M, G or T", 2 },
		{ "create web void-1 small -d 10GB", "-d 10GB: size", 2 },
		{ "create ../w void-1 small", "../w void-1 small: name", 2 },
		{ "clone web ../x", "web ../x: not containers' names", 2 },
		{ "image frob", "usage:", 2 },
		{ "image check ../x", "../x: not image's name", 2 },
	};
	char		cmd[PATH_MAX + 128], out[1024];
	size_t		i;
	int		rc;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		(void)snprintf(cmd, sizeof(cmd), "%s ct %s 2>&1", SWMTOOL,
		    t[i].args);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == t[i].rc && strstr(out, t[i].want) != NULL,
		    "args: ct %s: %d, \"%s\" (%d: %s)", t[i].args, t[i].rc,
		    t[i].want, rc, out);
	}
	if (geteuid() != 0) {
		/* A user's rm is theirs once allowed: refused till then. */
		(void)snprintf(cmd, sizeof(cmd), "%s ct rm web 2>&1", SWMTOOL);
		rc = run(cmd, out, sizeof(out));
		tally_check(rc == 1 && strstr(out, "not allowed") != NULL,
		    "args: rm by a user not allowed: refused (%s)", out);
	} else
		tally_skip("args: rm not root: root");
}

/* dir/name's sum written beside it, as ct_image_take writes it.  0 or 1. */
static int
seal_inner(const char *dir, const char *name)
{
	int	dfd, rc;

	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		perror(dir);
		return (1);
	}
	/* As ct_image_take: pending, then placed once the tree is there. */
	rc = ct_sum_seal(dfd, name, dfd, name, 1) != 0 ||
	    ct_sum_place(dfd, name) != 0;
	if (rc != 0)
		perror(name);
	(void)close(dfd);
	return (rc != 0);
}

/*
 * test_ct_boot's and test_ct_rootless's: path's project id and
 * PROJINHERIT, "<id> <0|1>"; with id, a change of its id to it tried,
 * "ok" or why (strerror).  0, or 1 unopened.
 */
static int
prj_inner(const char *path, const char *id)
{
	struct fsxattr	fa;
	int		fd, rc;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		printf("%s\n", strerror(errno));
		return (1);
	}
	if ((rc = ioctl(fd, FS_IOC_FSGETXATTR, &fa)) == 0 && id == NULL)
		printf("%u %d\n", fa.fsx_projid,
		    (fa.fsx_xflags & FS_XFLAG_PROJINHERIT) != 0);
	else if (rc == 0) {
		fa.fsx_projid = (uint32_t)strtoul(id, NULL, 10);
		rc = ioctl(fd, FS_IOC_FSSETXATTR, &fa);
		printf("%s\n", rc == 0 ? "ok" : strerror(errno));
	} else
		printf("%s\n", strerror(errno));
	(void)close(fd);
	return (0);
}

/*
 * dir's file system's project id's numbers, "<used> <limit> <inode
 * limit>" in bytes and inodes, or why; with bytes, its limits laid first
 * as create lays them, the id on dir too (ct_disk_lay): a cut create's,
 * or a limit taken off to see it laid again.
 */
static int
quota_inner(const char *dir, const char *id, const char *bytes)
{
	struct fs_disk_quota	d;
	uint32_t		p;
	int			fd, r;

	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		printf("%s\n", strerror(errno));
		return (1);
	}
	p = (uint32_t)strtoul(id, NULL, 10);
	if (bytes != NULL && ct_disk_lay(fd, dir, p,
	    (int64_t)strtoll(bytes, NULL, 10), 1) != 0) {
		(void)close(fd);
		return (1);
	}
	memset(&d, 0, sizeof(d));
	r = (int)syscall(SYS_quotactl_fd, fd, QCMD(Q_XGETQUOTA, PRJQUOTA), p,
	    &d);
	(void)close(fd);
	if (r == 0 || errno == ENOENT)
		printf("%llu %llu %llu\n", (unsigned long long)d.d_bcount * 512,
		    (unsigned long long)d.d_blk_hardlimit * 512,
		    (unsigned long long)d.d_ino_hardlimit);
	else
		printf("%s\n", strerror(errno));
	return (0);
}

/* ct_subid_retire of in for owner: out, and rc. */
static int
retire(const char *in, const char *owner, char *out, size_t n)
{
	char	*b;
	size_t	 len;
	int	 rc;

	out[0] = '\0';
	if ((rc = ct_subid_retire(in, strlen(in), owner, &b, &len)) < 0)
		return (rc);
	(void)snprintf(out, n, "%.*s", (int)len, b);
	free(b);
	return (rc);
}

/*
 * Disk (doc/design-byol-containers.md, "Disk"): the size parse -d and a
 * size's disk take, a root's project id from its range, a place's from
 * its uid, the sum a user's cap is held to, the wrapper's disk file.
 */
static void
t_disk(void)
{
	static const struct {
		const char	*v;
		int64_t		 want;		/* -1: refused */
	} sz[] = {
		{ "10G", 10LL << 30 }, { "512", 512 }, { "1T", 1LL << 40 },
		{ "4194304K", 4LL << 30 }, { "0", -1 }, { "-1", -1 },
		{ "+1G", -1 }, { " 1G", -1 }, { "1X", -1 }, { "1G2", -1 },
		{ "1GB", -1 }, { "", -1 }, { "4194305T", -1 },
		{ "18446744073709551616", -1 },
	};
	const int64_t	set[] = { CT_PLACE_DISK, 10LL << 30, 40LL << 30 };
	const int64_t	skip[] = { -1, 0, 1LL << 30 };
	const int64_t	big[] = { 1LL << 62, 1LL << 62, 1LL << 62 };
	int64_t		v;
	size_t		i;
	char		p[PATH_MAX];
	int		ok, wfd;

	for (i = 0, ok = 1; i < sizeof(sz) / sizeof(sz[0]); i++) {
		v = -1;
		if ((ct_size(sz[i].v, &v) == 0 ? v : -1) != sz[i].want) {
			ok = 0;
			tally_fail("disk: ct_size \"%s\": %lld", sz[i].v,
			    (long long)v);
		}
	}
	tally_check(ok, "disk: the size parse: K to T, bytes; 0, signs, "
	    "blanks, other units and past 2^62 refused");
	tally_check(ct_prj_of(CT_RANGE_FLOOR) == 16384 &&
	    ct_prj_of(CT_RANGE_FLOOR + CT_RANGE_IDS) == 16385 &&
	    ct_prj_of(CT_RANGE_TOP - CT_RANGE_IDS) == 32767,
	    "disk: a range's id its start / 65536, 16384 to 32767");
	tally_check(ct_prj_of(CT_RANGE_TOP) == 0 &&
	    ct_prj_of(CT_RANGE_FLOOR - CT_RANGE_IDS) == 0 &&
	    ct_prj_of(CT_RANGE_FLOOR + 1) == 0 && ct_prj_of(0) == 0,
	    "disk: no id for a start out of the window or unaligned");
	tally_check(ct_prj_place(1000) == 66536 && ct_prj_place(0) == 0 &&
	    ct_prj_place((uid_t)CT_RANGE_FLOOR) == 0 &&
	    ct_prj_place((uid_t)CT_RANGE_FLOOR - 1) > 32767,
	    "disk: a place's id 65536 + uid, past every range's; none for "
	    "root or a range's uid");
	tally_check(ct_disk_sum(set, 3) == CT_PLACE_DISK + (50LL << 30) &&
	    ct_disk_sum(skip, 3) == 1LL << 30 && ct_disk_sum(set, 0) == 0,
	    "disk: the sum, none and 0 counted 0");
	tally_check(ct_disk_sum(big, 3) == INT64_MAX,
	    "disk: a sum past int64 held at its top, never wrapped");
	(void)snprintf(p, sizeof(p), "%s/wrap", W);
	if (mkdir(p, 0700) != 0 || (wfd = open(p, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		tally_fail("disk: %s", p);
		return;
	}
	tally_check(ct_disk_get(wfd, &v) == 1 && v == 0,
	    "disk: no disk file, no limit");
	tally_check(ct_disk_put(wfd, 10LL << 30) == 0 &&
	    mode_of("wrap/disk") == 0644, "disk: the file laid, 0644");
	slurp("wrap/disk", p, sizeof(p));
	tally_check(strcmp(p, "10737418240\n") == 0,
	    "disk: its bytes, one line (%s)", p);
	if (geteuid() == 0)
		tally_check(ct_disk_get(wfd, &v) == 0 && v == 10LL << 30,
		    "disk: read back");
	else
		tally_check(ct_disk_get(wfd, &v) == -1,
		    "disk: a file not root's refused");
	(void)close(wfd);
}

/*
 * Rootless (doc/design-byol-containers.md): deny's retire, a user's
 * ranges by owner, the scan as the user's place, the helper's wire
 * check, and what a user's YAML may not have.
 */
static void
t_rootless(void)
{
	const char		*f = "alice:100000:65536\n"
	    "alice:1073741824:65536\n"
	    "ct:1073807360:65536\nalicex:1073872896:65536\n"
	    "alice:1073938432:65536";
	struct ct_place_req	 q, g;
	struct ct_conf		 c;
	unsigned long		 st[4], next;
	char			 out[512], why[256];
	const char		*w;
	int			 rc;

	rc = retire(f, "alice", out, sizeof(out));
	tally_check(rc == 2 && strcmp(out, "alice:100000:65536\n"
	    "-spent:1073741824:65536\n"
	    "ct:1073807360:65536\nalicex:1073872896:65536\n"
	    "-spent:1073938432:65536\n") == 0,
	    "rootless: retire renames the user's two ranges alone, useradd's "
	    "line and a longer name kept (%d: %s)", rc, out);
	rc = retire("-vm-web:1073741824:65536\n-vm-web2:1073807360:65536\n",
	    "-vm-web", out, sizeof(out));
	tally_check(rc == 1 && strcmp(out, "-spent:1073741824:65536\n"
	    "-vm-web2:1073807360:65536\n") == 0, "vm rm: its ids spent, "
	    "another VM's kept (%d: %s)", rc, out);
	{
		char	*cb;
		size_t	 cl;
		const char *in = "-spent:1074003968:65536\nct:1:65536\n"
		    "-spent:1073741824:65536\n-:1073807360:65536\n"
		    "-spent:1073872896:131072\n";

		rc = ct_subid_coalesce(in, strlen(in), &cb, &cl);
		tally_check(rc == 0 && cl == strlen("ct:1:65536\n"
		    "-:1073807360:65536\n-spent:1073741824:65536\n"
		    "-spent:1073872896:196608\n") && strncmp(cb, "ct:1:65536\n"
		    "-:1073807360:65536\n-spent:1073741824:65536\n"
		    "-spent:1073872896:196608\n", cl) == 0,
		    "rootless: spent ranges merged where one ends at the next, "
		    "a create's - line kept (%.*s)", rc == 0 ? (int)cl : 0,
		    rc == 0 ? cb : "");
		if (rc == 0)
			free(cb);
	}
	rc = retire("ct:1073807360:65536\n", "alice", out, sizeof(out));
	tally_check(rc == 0 && strcmp(out, "ct:1073807360:65536\n") == 0,
	    "rootless: retire with none of theirs: as it was (%d)", rc);
	rc = ct_subid_starts(f, strlen(f), "alice", st, 4);
	tally_check(rc == 2 && st[0] == 1073741824UL &&
	    st[1] == 1073938432UL, "rootless: alice's ranges, two (%d)", rc);
	rc = ct_subid_starts(f, strlen(f), "alice", st, 1);
	tally_check(rc == -1, "rootless: past max: -1 (%d)", rc);
	rc = ct_subid_starts("-:1073741824:65536\n", 19, "-", st, 4);
	tally_check(rc == 1, "rootless: a retired line is the name - (%d)",
	    rc);
	ct_at.owner = "alice";
	rc = ct_range_scan(f, strlen(f), ct_at.owner, 1073741824, &next, why,
	    sizeof(why));
	tally_check(rc == 0, "rootless: the scan as alice's place: her line "
	    "(%s)", rc == 0 ? "" : why);
	rc = ct_range_scan(f, strlen(f), ct_at.owner, 1073807360, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strstr(why, "no alice:1073807360") != NULL,
	    "rootless: alice's place: root's ct line not hers (%s)", why);
	rc = ct_range_scan(f, strlen(f), ct_at.owner, 1073872896, &next, why,
	    sizeof(why));
	tally_check(rc == -1, "rootless: alice's place: alicex's line not "
	    "hers (%s)", why);
	ct_at.owner = CT_USER;
	rc = ct_range_scan("-:1073741824:65536\n", 19, ct_at.owner, 0, &next,
	    why, sizeof(why));
	tally_check(rc == 0 && next == 1073807360UL, "rootless: a retired "
	    "range never given again (%lu)", next);

	memset(&g, 0, sizeof(g));
	g.magic = CT_PLACE_MAGIC;
	g.op = CT_PLACE_CREATE;
	(void)strlcpy(g.name, "web", sizeof(g.name));
	(void)strlcpy(g.image, "void-1", sizeof(g.image));
	g.disk = 10LL << 30;
	tally_check(ct_place_req_ok(&g) == NULL, "wire: a good request");
	q = g;
	q.magic = 0;
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a request") == 0,
	    "wire: a bad magic refused");
	q = g;
	q.op = 7;
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "no such request") == 0,
	    "wire: an unknown op refused");
	q = g;
	memset(q.name, 'a', sizeof(q.name));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a container's name") == 0,
	    "wire: a name with no NUL refused");
	q = g;
	(void)strlcpy(q.name, "../x", sizeof(q.name));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a container's name") == 0,
	    "wire: a path for a name refused");
	q = g;
	(void)strlcpy(q.image, "../../etc", sizeof(q.image));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not an image's name") == 0,
	    "wire: a path for an image refused");
	q = g;
	memset(q.image, 'a', sizeof(q.image));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not an image's name") == 0,
	    "wire: an image with no NUL refused");
	q = g;
	q.op = CT_PLACE_CLONE;
	(void)strlcpy(q.image, "web2", sizeof(q.image));
	q.disk = 0;
	tally_check(ct_place_req_ok(&q) == NULL, "wire: a clone's request, "
	    "its source a container");
	(void)strlcpy(q.image, "../web2", sizeof(q.image));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a container to clone") == 0,
	    "wire: a path for a clone's source refused");
	(void)strlcpy(q.image, "web", sizeof(q.image));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a container to clone") == 0,
	    "wire: a clone onto its own source refused");
	q = g;
	q.op = CT_PLACE_RM;
	q.image[0] = '\0';
	q.disk = 0;
	tally_check(ct_place_req_ok(&q) == NULL, "wire: a rm's request, no "
	    "image");
	(void)strlcpy(q.image, "void-1", sizeof(q.image));
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "a rm names no image") == 0,
	    "wire: a rm naming an image refused");
	q = g;
	q.disk = 0;
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "a create takes a disk limit") == 0,
	    "wire: a create with no disk refused");
	q.disk = -1;
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a size") == 0,
	    "wire: a disk below 0 refused");
	q.disk = (1LL << 62) + 1;
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "not a size") == 0,
	    "wire: a disk past 2^62 refused");
	q.op = CT_PLACE_CLONE;
	(void)strlcpy(q.image, "web2", sizeof(q.image));
	q.disk = 1LL << 30;
	w = ct_place_req_ok(&q);
	tally_check(w != NULL && strcmp(w, "a disk is a create's") == 0,
	    "wire: a clone naming a disk refused: its is src's");
	/* Its words, the disk on 8: the wire's size never moves. */
	tally_check(sizeof(struct ct_place_req) == 120,
	    "wire: the request's size fixed, 120 (%zu)",
	    sizeof(struct ct_place_req));

	memset(&c, 0, sizeof(c));
	c.net = CT_NET_NONE;
	tally_check(ct_user_refuse(&c) == NULL, "user: net none taken");
	c.net = CT_NET_HOST;
	tally_check(ct_user_refuse(&c) == NULL, "user: net host taken");
	c.net = CT_NET_BRIDGE;
	tally_check(ct_user_refuse(&c) != NULL, "user: a bridge that names "
	    "its MAC refused");
	c.asked = 1;
	tally_check(ct_user_refuse(&c) == NULL, "user: a bridge asked for "
	    "taken");
	c.asked = 0;
	c.net = CT_NET_NONE;
	c.nbind = 1;
	c.bind[0].dev = 1;
	w = ct_user_refuse(&c);
	tally_check(w != NULL && strstr(w, "nodev") != NULL,
	    "user: a device bind refused");
}

/*
 * a and b, two subordinate id files' words: the start ct_range_new
 * takes, each file's lowest free one from the other's up till neither
 * moves it.  0 said by why.
 */
static unsigned long
both_next(const char *a, const char *b, char *why, size_t wn)
{
	const char	*f[2] = { a, b };
	unsigned long	 next = 0, was;
	int		 i;

	do {
		was = next;
		for (i = 0; i < 2; i++)
			if (ct_range_scan(f[i], strlen(f[i]), CT_RETIRED, 0,
			    &next, why, wn) != 0)
				return (0);
	} while (next != was);
	return (next);
}

/*
 * A failed create's range, as ct_range_new and the failure take it in
 * *f: added CT_RETIRED's, moved to CT_SPENT, the file coalesced.  0, or
 * -1.
 */
static int
fail_once(char **f, size_t *n)
{
	unsigned long	 next = 0;
	char		 why[256], *a, *b;
	size_t		 al, bl;

	if (ct_range_scan(*f, *n, CT_RETIRED, 0, &next, why,
	    sizeof(why)) != 0 || ct_subid_edit(*f, *n, CT_RETIRED, next, 1,
	    &a, &al) < 0)
		return (-1);
	if (ct_subid_edit(a, al, CT_RETIRED, next, 0, &b, &bl) != 1) {
		free(a);
		return (-1);
	}
	free(a);
	if (ct_subid_edit(b, bl, CT_SPENT, next, 1, &a, &al) < 0) {
		free(b);
		return (-1);
	}
	free(b);
	if (ct_subid_coalesce(a, al, &b, &bl) != 0) {
		free(a);
		return (-1);
	}
	free(a);
	free(*f);
	*f = b;
	*n = bl;
	return (0);
}

/*
 * One round of two waiters on one stale lock: a dead pid's in lock, two
 * children let go at once by a pipe's end, each holding file's lock
 * (ct_subid_lock) while it makes mark (O_EXCL) and holds it
 * T_LOCK_HOLD_MS.  One that found the other's mark, both holding, or
 * got no lock: 1; each alone 0; -1 not run.
 */
#define T_LOCK_ROUNDS	20
#define T_LOCK_HOLD_MS	20
static int
lock_race(const char *file, const char *lock, const char *mark)
{
	static const struct timespec	hold = { 0,
	    T_LOCK_HOLD_MS * 1000000L };
	pid_t				pid, kid[2];
	char				c;
	int				go[2], fd, i, st, both = 0;

	if ((pid = fork()) == 0)
		_exit(0);
	(void)waitpid(pid, NULL, 0);
	(void)unlink(lock);
	if ((fd = open(lock, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0)
		return (-1);
	(void)dprintf(fd, "%ld", (long)pid);
	(void)close(fd);
	if (pipe(go) != 0)
		return (-1);
	for (i = 0; i < 2; i++)
		if ((kid[i] = fork()) == 0) {
			(void)close(go[1]);
			(void)read(go[0], &c, 1);
			if (ct_subid_lock(file) != 0)
				_exit(2);
			if ((fd = open(mark, O_WRONLY | O_CREAT | O_EXCL,
			    0600)) < 0)
				_exit(1);
			(void)close(fd);
			(void)nanosleep(&hold, NULL);
			(void)unlink(mark);
			ct_subid_unlock(file);
			_exit(0);
		}
	(void)close(go[0]);
	(void)close(go[1]);
	for (i = 0; i < 2; i++)
		if (kid[i] < 0 || waitpid(kid[i], &st, 0) != kid[i] ||
		    !WIFEXITED(st) || WEXITSTATUS(st) != 0)
			both = 1;
	return (both);
}

/* Past the 3449 failures a -: line each would take to fill the file. */
#define T_FAILS	4000

/*
 * A create's range: failures spent and merged, the files no longer for
 * them; the files apart after a crash between their renames; shadow's
 * lock, a stale one removed, a held one waited on and refused, two
 * waiters on one stale lock in turn.
 */
static void
t_spent(void)
{
	const char	*drift = "-:1073741824:65536\n";
	const char	*one = "ct:1073741824:65536\n"
	    "-spent:1073807360:262144000\n";
	char		 lock[PATH_MAX + 8], file[PATH_MAX], why[256], *f, *b;
	char		 mark[PATH_MAX];
	unsigned long	 s;
	size_t		 n, bn;
	pid_t		 pid;
	int		 i, fd, rc;

	if ((f = strdup("ct:1073741824:65536\n")) == NULL) {
		tally_fail("strdup");
		return;
	}
	n = strlen(f);
	for (i = 0; i < T_FAILS && fail_once(&f, &n) == 0; i++)
		;
	tally_check(i == T_FAILS && n == strlen(one) &&
	    strncmp(f, one, n) == 0, "spent: %d failed creates, one -spent "
	    "line (%d: %.*s)", T_FAILS, i, (int)n, f);
	rc = fail_once(&f, &n);
	tally_check(rc == 0 && n == strlen(one) && strstr(f,
	    "-spent:1073807360:262209536\n") != NULL, "spent: one more "
	    "merged, the file no longer (%zu bytes)", n);
	free(f);

	s = both_next(drift, "", why, sizeof(why));
	tally_check(s == 1073807360UL, "drift: a line in subuid alone: the "
	    "start past it, free in both (%lu %s)", s, s == 0 ? why : "");
	s = both_next("", drift, why, sizeof(why));
	tally_check(s == 1073807360UL, "drift: a line in subgid alone: the "
	    "same (%lu %s)", s, s == 0 ? why : "");
	s = both_next(drift, "-:1073807360:65536\n", why, sizeof(why));
	tally_check(s == 1073872896UL, "drift: each file a line of its own: "
	    "the start past both (%lu %s)", s, s == 0 ? why : "");

	(void)snprintf(file, sizeof(file), "%s/subuid", W);
	(void)snprintf(lock, sizeof(lock), "%s.lock", file);
	if ((pid = fork()) == 0)
		_exit(0);
	(void)waitpid(pid, NULL, 0);
	if ((fd = open(lock, O_WRONLY | O_CREAT | O_EXCL, 0600)) >= 0) {
		(void)dprintf(fd, "%ld", (long)pid);
		(void)close(fd);
	}
	rc = ct_subid_lock(file);
	b = NULL;
	if (rc == 0 && (fd = open(lock, O_RDONLY)) >= 0)
		(void)vm_fd_read(fd, lock, CT_LOCK_PID, &b, &bn);
	tally_check(rc == 0 && b != NULL && strtol(b, NULL, 10) ==
	    (long)getpid(), "lock: a dead pid's removed, the lock this "
	    "pid's (%d %s)", rc, b != NULL ? b : "none");
	free(b);
	rc = ct_subid_lock(file);
	tally_check(rc == -1 && access(lock, F_OK) == 0, "lock: one a live "
	    "pid holds waited on, then refused, kept (%d)", rc);
	ct_subid_unlock(file);
	tally_check(access(lock, F_OK) != 0, "lock: let go");
	(void)snprintf(mark, sizeof(mark), "%s/held", W);
	for (i = 0; i < T_LOCK_ROUNDS &&
	    (rc = lock_race(file, lock, mark)) == 0; i++)
		;
	tally_check(i == T_LOCK_ROUNDS, "lock: two waiters on one stale lock "
	    "hold it in turn, %d rounds (%d at round %d)", T_LOCK_ROUNDS, rc,
	    i);
}

/*
 * vmnat's socket for a user's containers: its wire (ct_nat_req_ok), a
 * user's YAML that asks (asked), root's record (its NICs, not asked),
 * the record's grants, and a user's port's pin, CT_VETH_UHOST's.
 */
static void
t_net(void)
{
	static const char *const	bad[][2] = {
		{ "nic: vmfull0,mac=52:54:00:00:00:01,addr=10.83.87.5\n",
		    "user: a MAC and a vmfull0 address named" },
		{ "nic: lan0,mac=52:54:00:00:00:02,addr=192.168.1.50/24,"
		    "via=192.168.1.1\n", "user: a MAC and a lan0 address "
		    "named" },
	};
	struct ct_nat_req		 g, q;
	struct ct_record		 r;
	struct ct_conf			 c;
	struct vm_map			 m = { NULL, 0 };
	struct vm_text			 t;
	struct net_nat_pin		 p[4];
	const char			*w;
	char				 why[256];
	const char			*rec = "nic:\n"
	    "  - lan0,mac=52:54:00:aa:bb:cc,dhcp\n"
	    "  - vmfull0,mac=52:54:00:aa:bb:cd,addr=10.83.87.9\nforward:\n"
	    "  - tcp:8080:80\n";
	size_t				 i, n;
	int				 rc;

	memset(&g, 0, sizeof(g));
	g.magic = CT_NAT_MAGIC;
	g.op = CT_NAT_NICS;
	(void)strlcpy(g.name, "web", sizeof(g.name));
	g.nic[0] = CT_NAT_LAN;
	g.nic[1] = CT_NAT_BR;
	g.dhcp = 1;
	g.nfwd = 1;
	g.fwd[0].proto = IPPROTO_TCP;
	g.fwd[0].host = 8080;
	g.fwd[0].guest = 80;
	tally_check(ct_nat_req_ok(&g) == NULL, "nat wire: a good NICs' "
	    "request");
	q = g;
	q.magic = CT_PLACE_MAGIC;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "not a request") == 0, "nat wire: the place helper's "
	    "magic refused");
	q = g;
	q.op = 9;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "no such request") == 0, "nat wire: an unknown op "
	    "refused");
	q = g;
	(void)strlcpy(q.name, "../x", sizeof(q.name));
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "not a container's name") == 0, "nat wire: a path for "
	    "a name refused");
	q = g;
	q.op = 3;		/* a keeper's lease once: no request's now */
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "no such request") == 0, "nat wire: a lease told "
	    "refused, vmnat's to learn");
	q = g;
	q.nic[0] = CT_NAT_BR;
	q.nic[1] = CT_NAT_LAN;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "lan0, then") != NULL, "nat wire: vmfull0 before lan0 "
	    "refused");
	q = g;
	q.nic[0] = CT_NAT_NONE;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "lan0, then") != NULL, "nat wire: a NIC after none "
	    "refused");
	q = g;
	q.nic[1] = CT_NAT_LAN;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "lan0, then") != NULL, "nat wire: lan0 twice refused");
	q = g;
	q.nic[1] = 7;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "lan0, then") != NULL, "nat wire: no such bridge "
	    "refused");
	q = g;
	memset(q.nic, 0, sizeof(q.nic));
	q.nfwd = 0;
	q.dhcp = 0;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "no NIC") == 0, "nat wire: NICs asked for none refused");
	q = g;
	q.nic[0] = CT_NAT_BR;
	q.nic[1] = CT_NAT_NONE;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "dhcp") != NULL, "nat wire: dhcp with no lan0 refused");
	q = g;
	q.nic[1] = CT_NAT_NONE;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "a forward") != NULL, "nat wire: a forward with no "
	    "vmfull0 refused");
	q = g;
	q.nic[1] = CT_NAT_BR + 2;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "a forward") != NULL, "nat wire: a forward on "
	    "vmisolated0 alone refused");
	q = g;
	q.nic[1] = CT_NAT_BR + 1;
	q.nic[2] = CT_NAT_BR + 2;
	tally_check(ct_nat_req_ok(&q) == NULL, "nat wire: lan0, vmguest0 and "
	    "vmisolated0, a forward to vmguest0's: taken");
	q = g;
	q.nfwd = CT_FWD_MAX + 1;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strstr(w, "forwards") != NULL, "nat wire: past " CT_FWD_MAX_S
	    " forwards refused");
	q = g;
	q.fwd[0].proto = 1;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "not a forward") == 0, "nat wire: ICMP's forward "
	    "refused");
	q = g;
	q.fwd[0].host = 0;
	tally_check((w = ct_nat_req_ok(&q)) != NULL &&
	    strcmp(w, "not a forward") == 0, "nat wire: port 0 refused");
	q = g;
	q.op = CT_NAT_PORTS;
	memset(q.nic, 0, sizeof(q.nic));
	q.dhcp = 0;
	tally_check(ct_nat_req_ok(&q) == NULL, "nat wire: the forwards "
	    "alone taken");
	tally_check(sizeof(struct ct_nat_req) == 144, "nat wire: the "
	    "request's size fixed, 144 (%zu)", sizeof(struct ct_nat_req));

	/* A user's YAML asks; root's start refuses it (ct.c's check). */
	memset(&c, 0, sizeof(c));
	rc = conf("nic:\n  - lan0,dhcp\n  - vmfull0\nforward:\n"
	    "  - tcp:8080:80\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.asked && c.nnic == 2 && c.lan.dhcp &&
	    c.nfwd == 1 && ct_user_refuse(&c) == NULL, "user: lan0 and "
	    "vmfull0 asked, dhcp, a forward: taken (%s)", why);
	ct_conf_free(&c);
	rc = conf("nic: lan0\n", &c, why, sizeof(why));
	tally_check(rc == 0 && c.asked && c.lan.addr == 0 && !c.lan.dhcp,
	    "user: lan0 asked, its address root's grant (%s)", why);
	ct_conf_free(&c);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		rc = conf(bad[i][0], &c, why, sizeof(why));
		tally_check(rc == 0 && !c.asked && ct_user_refuse(&c) != NULL,
		    "%s: refused", bad[i][1]);
		ct_conf_free(&c);
	}
	/* Root's record: ct's keys, its NICs named. */
	rc = conf(rec, &c, why, sizeof(why));
	tally_check(rc == 0 && !c.asked && c.nnic == 2 &&
	    c.nic[1].mac[5] == 0xcd && c.nat[0] == 0x0A535709U &&
	    c.lan.dhcp && c.nfwd == 1 &&
	    strcmp(c.nic[0].br, "lan0") == 0, "record: lan0 and vmfull0, "
	    "their MACs, the address, dhcp, a forward (%s)", why);
	ct_conf_free(&c);

	/* The grants: -f's ports, -l's lan0s. */
	memset(&r, 0, sizeof(r));
	tally_check(ct_grant_add(&r, "8080", NULL) == NULL &&
	    ct_grant_add(&r, "443", NULL) == NULL && r.nport == 2 &&
	    ct_granted(&r, 443) && !ct_granted(&r, 80), "grant: two ports");
	tally_check((w = ct_grant_add(&r, "8080", NULL)) != NULL &&
	    strstr(w, "twice") != NULL, "grant: a port twice refused");
	tally_check(ct_grant_add(&r, "0", NULL) != NULL &&
	    ct_grant_add(&r, "65536", NULL) != NULL &&
	    ct_grant_add(&r, "80x", NULL) != NULL, "grant: 0, past 65535, "
	    "not a number refused");
	tally_check(ct_grant_add(&r, NULL, "dhcp") == NULL &&
	    ct_grant_add(&r, NULL, "192.168.1.50/24 via 192.168.1.1") ==
	    NULL && r.nlan == 2, "grant: dhcp and a static lan0");
	tally_check(ct_grant_add(&r, NULL, "dhcp") != NULL &&
	    ct_grant_add(&r, NULL, "192.168.1.50/24 via 192.168.1.1") !=
	    NULL, "grant: dhcp twice, an address twice refused");
	tally_check(ct_grant_add(&r, NULL, "10.83.87.5/24 via 10.83.87.1") !=
	    NULL, "grant: a lan0 on vmfull0's subnet refused");
	rc = vm_map_merge(&m, "u.yaml", "uid: 1000\nports:\n  - 8080\n"
	    "lan0:\n  - dhcp\n  - \"192.168.1.51/24 via 192.168.1.1\"\n",
	    strlen("uid: 1000\nports:\n  - 8080\nlan0:\n  - dhcp\n  - "
	    "\"192.168.1.51/24 via 192.168.1.1\"\n"), CT_VERSION,
	    why, sizeof(why));
	memset(&r, 0, sizeof(r));
	tally_check(rc == 0 && ct_grants_read(&m, &r, why, sizeof(why)) ==
	    0 && r.nport == 1 && r.port[0] == 8080 && r.nlan == 2 &&
	    r.lan[0].dhcp && r.lan[1].addr == 0xc0a80133U, "record: its "
	    "grants read (%s)", why);
	vm_map_free(&m);
	rc = vm_map_merge(&m, "u.yaml", "ports:\n  - 8080\n  - 8080\n",
	    strlen("ports:\n  - 8080\n  - 8080\n"), CT_VERSION, why,
	    sizeof(why));
	tally_check(rc == 0 && ct_grants_read(&m, &r, why, sizeof(why)) ==
	    -1 && strstr(why, "twice") != NULL, "record: a port twice "
	    "refused (%s)", why);
	vm_map_free(&m);

	/* A record's vmfull0 NIC pinned on a user's port, swmu. */
	memset(&t, 0, sizeof(t));
	t.m = &m;
	t.nm = 1;
	t.nuser = 1;
	rc = vm_map_merge(&m, "r.yaml", rec, strlen(rec), CT_VERSION,
	    why, sizeof(why));
	n = rc == 0 ? vm_pins(&t, p, 4) : 0;
	tally_check(n == 1 && strcmp(p[0].port, "swmuaabbcd1") == 0 &&
	    p[0].addr == 0x0A535709U, "record: its vmfull0 port a user's, "
	    "swmuaabbcd1 (%s)", n == 1 ? p[0].port : why);
	t.nuser = 0;
	t.nct = 1;
	n = rc == 0 ? vm_pins(&t, p, 4) : 0;
	tally_check(n == 1 && strcmp(p[0].port, "swmcaabbcd1") == 0,
	    "root's YAML: its port root's, swmcaabbcd1 (%s)", n == 1 ?
	    p[0].port : "none");
	vm_map_free(&m);
}

int
main(int argc, char **argv)
{
	char	b[PATH_MAX + 16];

	if (argc == 3 && strcmp(argv[1], "shift") == 0)
		return (shift_inner(argv[2]));
	/* test_ct_boot's: an image sealed as its build seals it. */
	if (argc == 4 && strcmp(argv[1], "seal") == 0)
		return (seal_inner(argv[2], argv[3]));
	/* The root legs' project ids and limits (test_ct_boot, _rootless). */
	/* test_ct_boot's: ct_pid1_open's refusals, no map written. */
	if (argc == 3 && strcmp(argv[1], "pid1") == 0)
		return (pid1_inner(argv[2]));
	if ((argc == 3 || argc == 4) && strcmp(argv[1], "prj") == 0)
		return (prj_inner(argv[2], argc == 4 ? argv[3] : NULL));
	if ((argc == 4 || argc == 5) && strcmp(argv[1], "quota") == 0)
		return (quota_inner(argv[2], argv[3], argc == 5 ? argv[4] :
		    NULL));
	/*
	 * The fixtures' modes the tests' own, not the caller's umask's: a
	 * group's 002 made a user's record one its group may write, which
	 * is not root's record, and list -a showed none of its rows.
	 */
	(void)umask(022);
	tally_plan(260);
	if (mkdtemp(W) == NULL) {
		tally_fail("mkdtemp");
		return (tally_done());
	}
	t_conf();
	t_range();
	t_service();
	t_past();
	t_nl();
	t_deep();
	t_pid1();
	t_pid1_open();
	t_killed();
	t_list_all();
	t_args();
	t_port();
	t_subid();
	t_shift(argv[0]);
	t_create_args();
	t_disk();
	t_sum();
	t_dhcp_id();
	t_rootless();
	t_spent();
	t_net();
	(void)snprintf(b, sizeof(b), "rm -rf -- %s", W);
	(void)system(b);
	return (tally_done());
}
