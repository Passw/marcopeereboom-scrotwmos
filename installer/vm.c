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
 * swmtool vm -- byol's VMs: Void's qemu, each VM a runit service.
 *
 *   swmtool vm start [--temp] <name>	run it (a temporary VM: -snapshot)
 *   swmtool vm stop <name>		QMP system_powerdown, then a kill
 *   swmtool vm restart <name>		stop, start
 *   swmtool vm list [-v]		name, state, pid, uptime, boot, mac, ip;
 *					-v: a block each, all its YAML says
 *   swmtool vm top			each VM's row, a second apart (vm_top.c)
 *   swmtool vm console <name>		its console on this terminal
 *   swmtool vm enable|disable <name>	autostart at boot, or not
 *   swmtool vm run [--temp] <name>	runit's: qemu, as the VM's own ids
 *   swmtool vm term <name>		runit's control/t: the power button
 *   swmtool vm create <name> <image> <size> [-s disk] [-n nics] [-p]
 *					a VM, a base image copied (vm_image.c)
 *   swmtool vm clone <src> <dst>	a stopped VM copied whole
 *   swmtool vm rm <name> [-k]		its YAML, service, seed, disk (-k kept)
 *   swmtool vm pass <name>		its password
 *   swmtool vm image list | rm <image>	the base images
 *   swmtool vm image build <os> ...	a base image (vm_image.c)
 *   swmtool vm image serve <dir> <path>...  guestfwd's, a build's files
 *
 * A VM is VM_DIR/<name>.yaml (vm_conf.c).  Its service, /etc/sv/vm-<name>,
 * runs `swmtool vm run <name>`, which reads the YAML, makes VM_RUN/<name>
 * the VM's own ids' (QMP's and the console's sockets; vm_ids), and execs
 * qemu in the foreground as them, under -sandbox (vm_conf.c): runsv is
 * its parent and starts it again after a crash.  Its control/t,
 * `swmtool vm term <name>`, makes runit's TERM (sv down, the box's
 * stage 3) QMP's system_powerdown: runsv waits for it, VM_STOP_WAIT_S
 * at most, before its own TERM.  Its service, its link, its down file
 * and its console are sv.c's, swmtool ct's too.
 *
 * A temporary VM (--temp, or a YAML with snapshot) runs with -snapshot:
 * its writes are discarded; its service is sv.c's temporary one.
 */

#include "installer/install.h"	/* usage_of */
#include "installer/sv.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/sysfs.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#include <arpa/inet.h>

#include <linux/if_tun.h>		/* IFF_VNET_HDR */
#include <linux/netlink.h>		/* NETLINK_ROUTE */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VM_KILL_WAIT_S	5	/* SIGTERM to SIGKILL */
#define VM_QMP_WAIT_S	15	/* qemu's start to its QMP greeting */

/* fill.c's byol_links put the installed swmtool there. */
const struct sv_kind	vm_kind = { "vm", VM_DIR, VM_RUN, "/etc/sv",
    "/var/service", "/var/log", "/usr/local/bin/swmtool", 1, 0, vm_sock_ids,
    VM_VERSION };

static const struct usage_line	vm_use[] = {
	{ "start", "start [--temp] <name>" },
	{ "stop", "stop <name>" },
	{ "restart", "restart <name>" },
	{ "console", "console <name>" },
	{ "enable", "enable <name>" },
	{ "disable", "disable <name>" },
	{ "list", "list [-v]" },
	{ "top", "top" },
	{ "create", "create <name> <image> <size> [-s disk] "
	    "[-n lan0," VM_BR_NAMES "] [-p]" },
	{ "clone", "clone <src> <dst>" },
	{ "rm", "rm <name> [-k]" },
	{ "pass", "pass <name>" },
	{ "port", "port <name> add | rm <proto:host:guest>" },
	{ "image", "image list | rm <image> | build <image> ..." },
};

/* sub's usage line, or every sub's (usage_of). */
static void
vm_usage(const char *sub)
{
	usage_of("vm", sub, vm_use, sizeof(vm_use) / sizeof(vm_use[0]));
}

/* qemu for this machine: qemu-system-<uname -m>. */
static void
qemu_bin(char *b, size_t n)
{
	struct utsname	u;

	if (uname(&u) != 0)
		(void)strlcpy(u.machine, "x86_64", sizeof(u.machine));
	(void)snprintf(b, n, "qemu-system-%s", u.machine);
}

/* name's argv, its YAML read and checked; *snapshot as the YAML says. */
static int
vm_argv_of(const char *name, int temp, struct vm_argv *a, int *snapshot)
{
	char	file[PATH_MAX], qemu[96], why[512], *buf;
	size_t	len;
	int	rc;

	if (sv_yaml_read(&vm_kind, name, &buf, &len, file, sizeof(file)) != 0) {
		warn("%s", file);
		return (-1);
	}
	qemu_bin(qemu, sizeof(qemu));
	memset(a, 0, sizeof(*a));
	rc = vm_argv_make(qemu, name, temp, file, buf, len, a, snapshot, why,
	    sizeof(why));
	free(buf);
	if (rc != 0) {
		warnx("%s", why);
		vm_argv_free(a);
	}
	return (rc);
}

int
vm_sock_ids(const char *name, uid_t *uid, gid_t *gid)
{
	int	rc;

	if (name != NULL && (rc = vm_ids(VM_IDS, name, uid, gid)) != 1)
		return (rc);
	return (sv_user(VM_USER, uid, gid));
}

/* name's QMP, greeted and in command mode.  0, or -1. */
static int
qmp_open(const char *name, struct qmp *q)
{
	char	p[PATH_MAX], desc[8];

	(void)snprintf(p, sizeof(p), VM_RUN "/%s/qmp", name);
	q->n = 0;
	if ((q->fd = sock_open(p, 0, vm_sock_ids, name)) < 0)
		return (-1);
	if (qmp_next(q, qmp_deadline(VM_QMP_REPLY_MS), desc, sizeof(desc)) !=
	    QMP_GREETING || qmp_exec(q, "qmp_capabilities") != 0) {
		(void)close(q->fd);
		return (-1);
	}
	return (0);
}

int
vm_start(const char *name, int temp)
{
	struct vm_argv	 a;
	struct qmp	*q;
	struct sv	 s;
	char		 link[SV_PATH];
	gid_t		 kvm;
	int		 snapshot, i, lk, rc;

	/*
	 * Not while it is built, under VM_DIR's lock: no create or clone
	 * writes its YAML between.  The YAML first, and the kvm group the
	 * run gives qemu: either wrong is said here, not in a service log.
	 */
	if ((lk = vm_lock()) < 0)
		return (1);
	rc = vm_building(name) || vm_argv_of(name, temp, &a, &snapshot) != 0;
	(void)close(lk);
	if (rc != 0)
		return (1);
	vm_argv_free(&a);
	temp |= snapshot;
	if (vm_kvm(&kvm) != 0)
		return (1);
	if ((rc = sv_start(&vm_kind, name, temp)) != 0)
		return (rc < 0 ? 1 : 0);
	sv_link_path(&vm_kind, link, sizeof(link), name, temp);
	if ((q = malloc(sizeof(*q))) == NULL) {
		warn("malloc");
		return (1);
	}
	for (i = 0; i < VM_QMP_WAIT_S * 10; i++) {
		if (qmp_open(name, q) == 0) {
			(void)close(q->fd);
			break;
		}
		sv_nap_ms(100);
	}
	free(q);
	rc = 1;
	if (i == VM_QMP_WAIT_S * 10)
		warnx("%s: no QMP in %d s", name, VM_QMP_WAIT_S);
	else if (sv_status(link, &s) == 0 && s.up) {
		printf("%s: up%s, pid %ld\n", name, temp ? ", temp" : "",
		    (long)s.pid);
		rc = 0;
	} else
		warnx("%s: down", name);
	return (rc);
}

/* The mark of name's kill: VM_DIR/<name>.killed, beside its YAML. */
static void
vm_killed_path(const char *name, char *b, size_t n)
{
	(void)snprintf(b, n, VM_DIR "/%s.killed", name);
}

/* name's last stop needed the kill (on), or ended clean. */
static void
vm_killed(const char *name, int on)
{
	char	p[SV_PATH];

	vm_killed_path(name, p, sizeof(p));
	sv_killed_mark(p, on);
}

int
vm_stop(const char *name)
{
	struct qmp	*q;
	struct sv	 s;
	char		 link[SV_PATH];
	int		 temp, up, said = 0;

	if ((up = sv_up(&vm_kind, name, &temp, &s)) < 0) {
		warn("%s", name);
		return (1);
	}
	if (!up) {
		printf("%s: down\n", name);
		return (0);
	}
	sv_link_path(&vm_kind, link, sizeof(link), name, temp);
	/* Wanted down, no signal: runsv starts it no more. */
	if (sv_ctl(link, 'o') != 0)
		return (1);
	if ((q = malloc(sizeof(*q))) == NULL) {
		warn("malloc");
		return (1);
	}
	if (qmp_open(name, q) == 0) {
		if (qmp_exec(q, "system_powerdown") == 0) {
			printf("%s: powerdown\n", name);
			said = 1;
		}
		(void)close(q->fd);
	}
	free(q);
	if (!said)
		warnx("%s: no QMP", name);
	else if (sv_wait_down(link, VM_STOP_WAIT_S) == 0) {
		vm_killed(name, 0);
		printf("%s: down\n", name);
		return (0);
	}
	vm_killed(name, 1);
	printf("%s: kill\n", name);
	/* qemu's TERM, not runsv's d: that is control/t, the power button. */
	if (kill(s.pid, SIGTERM) == 0 && sv_wait_down(link, VM_KILL_WAIT_S) ==
	    0)
		return (0);
	if (sv_ctl(link, 'k') == 0 && sv_wait_down(link, VM_KILL_WAIT_S) == 0)
		return (0);
	warnx("%s: still up", name);
	return (1);
}

int
vm_restart(const char *name)
{
	struct sv	s;
	int		temp;

	if (sv_up(&vm_kind, name, &temp, &s) && vm_stop(name) != 0)
		return (1);
	return (vm_start(name, temp));
}

/*
 * runit's control/t, run by runsv for its TERM (sv down, the box's stage
 * 3's force-stop, runsvdir's HUP): QMP's system_powerdown, then qemu's
 * end waited for, its QMP socket closed, VM_STOP_WAIT_S at most.  0,
 * qemu ended: runsv sends no TERM.  1, no QMP or still up: runsv's TERM.
 */
static int
vm_term(const char *name)
{
	struct qmp	*q;
	struct pollfd	 pfd;
	long long	 end;
	ssize_t		 r;
	int		 left, rc = 1;

	if ((q = malloc(sizeof(*q))) == NULL) {
		warn("malloc");
		return (1);
	}
	if (qmp_open(name, q) != 0) {
		warnx("%s: no QMP", name);
		free(q);
		vm_killed(name, 1);
		return (1);
	}
	if (qmp_exec(q, "system_powerdown") == 0) {
		printf("%s: powerdown\n", name);
		(void)fflush(stdout);
		pfd.fd = q->fd;
		pfd.events = POLLIN;
		end = qmp_deadline(VM_STOP_WAIT_S * 1000);
		while ((left = qmp_left(end)) > 0) {
			if (poll(&pfd, 1, left) <= 0)
				continue;
			/* Events read and dropped; the end is qemu's exit. */
			if ((r = read(q->fd, q->b, sizeof(q->b))) == 0 ||
			    (r < 0 && errno != EINTR && errno != EAGAIN)) {
				rc = 0;
				break;
			}
		}
	}
	(void)close(q->fd);
	free(q);
	vm_killed(name, rc != 0);
	printf("%s: %s\n", name, rc == 0 ? "down" : "still up, TERM");
	return (rc);
}

/* What list says of a VM, its YAML's (vm_row_read). */
struct vm_row {
	struct vm_map	m;
	int		read;		/* m its YAML's */
	int		temp;		/* its YAML's snapshot */
	int		nn;		/* its NICs; -1, refused */
	struct vm_nic	nic[VM_NICS_MAX];
	const uint8_t	*mac;		/* its first NIC's with one, or NULL */
	char		ms[VM_MAC_STR];
	char		nat[INET_ADDRSTRLEN];
};

/*
 * name's YAML into r: its map and its NICs (vm_nics); its first NIC's
 * MAC, as list says it, "-" when none has one, "?" when its YAML is not
 * read, no VM's, or its NICs refused; its address on its first bridge
 * of vm_brs (vm_nat_addr), "-" when it has none.
 */
static void
vm_row_read(const char *name, struct vm_row *r)
{
	struct vm_argv	 a;
	char		 file[PATH_MAX], why[512], *buf;
	size_t		 len;
	int		 i;

	memset(r, 0, sizeof(*r));
	memset(&a, 0, sizeof(a));
	r->nn = -1;
	(void)strlcpy(r->nat, "-", sizeof(r->nat));
	(void)strlcpy(r->ms, "?", sizeof(r->ms));
	if (sv_yaml_read(&vm_kind, name, &buf, &len, file, sizeof(file)) != 0)
		return;
	(void)vm_conf_parse(file, buf, len, &a, &r->temp, why, sizeof(why));
	if (vm_map_merge(&r->m, file, buf, len, VM_VERSION, why,
	    sizeof(why)) == 0) {
		r->read = 1;
		r->nn = vm_nics(&r->m, r->nic, VM_NICS_MAX, why, sizeof(why));
		(void)vm_nat_addr(&r->m, r->nat, sizeof(r->nat));
	}
	free(buf);
	vm_argv_free(&a);
	for (i = 0; i < r->nn && r->mac == NULL; i++)
		if (r->nic[i].mac[0] != '\0')
			r->mac = r->nic[i].macb;
	if (r->mac != NULL)
		(void)snprintf(r->ms, sizeof(r->ms),
		    "%02x:%02x:%02x:%02x:%02x:%02x", r->mac[0], r->mac[1],
		    r->mac[2], r->mac[3], r->mac[4], r->mac[5]);
	else if (r->nn >= 0)
		(void)strlcpy(r->ms, "-", sizeof(r->ms));
}

/*
 * key's values in r's YAML, a line each, key: value; "none" for no
 * value, "?" its YAML not read.
 */
static void
vm_row_say(const struct vm_row *r, const char *key)
{
	const struct vm_opt	*o;
	size_t			 i;

	if (!r->read || (o = vm_map_get(&r->m, key)) == NULL || o->n == 0) {
		printf("  %s: %s\n", key, r->read ? "none" : "?");
		return;
	}
	for (i = 0; i < o->n; i++)
		printf("  %s: %s\n", key, o->v[i] != NULL ? o->v[i] : "?");
}

/* mac's address in lan0's neighbour table nb (nn of them) into b: 0, or -1. */
static int
vm_lan_addr(const struct nl_neigh *nb, int nn, const uint8_t *mac, char *b,
    size_t n)
{
	int	at;

	if ((at = nl_neigh_by_mac(nb, nn, mac)) < 0 ||
	    inet_ntop(AF_INET, &nb[at].addr, b, n) == NULL)
		return (-1);
	return (0);
}

/*
 * The NIC c's address into b (n bytes): on a bridge of vm_brs, its
 * addr=; on lan0, up, its MAC's in lan0's neighbour table (nb, nn);
 * else "none".
 */
static void
vm_nic_addr(const struct vm_nic *c, int up, const struct nl_neigh *nb,
    int nn, char *b, size_t n)
{
	struct in_addr	in;

	if (c->br != NULL) {
		in.s_addr = htonl(c->addr);
		(void)inet_ntop(AF_INET, &in, b, n);
	} else if (!up || vm_lan_addr(nb, nn, c->macb, b, n) != 0)
		(void)strlcpy(b, "none", n);
}

/*
 * list -v's nic lines of r: a bridge NIC's bridge, mac and ip; a user
 * NIC's mac; each of qemu's own words, a netdev, its device's mac=.
 */
static void
vm_show_nics(const struct vm_row *r, int up, const struct nl_neigh *nb,
    int nn)
{
	const struct vm_opt	*nd, *dev;
	char			 addr[INET_ADDRSTRLEN], id[VM_NIC_STR];
	char			 w[VM_NIC_STR], mac[VM_NIC_STR];
	size_t			 i, j;

	if (r->nn < 0)
		printf("  nic: ?\n");
	for (i = 0; r->nn > 0 && i < (size_t)r->nn; i++) {
		if (r->nic[i].tap[0] == '\0') {
			printf("  nic: user, mac %s\n", r->nic[i].mac[0] !=
			    '\0' ? r->nic[i].mac : "none");
			continue;
		}
		vm_nic_addr(&r->nic[i], up, nb, nn, addr, sizeof(addr));
		printf("  nic: bridge %s, mac %s, ip %s\n", r->nic[i].net,
		    r->nic[i].mac, addr);
	}
	nd = r->read ? vm_map_get(&r->m, "netdev") : NULL;
	dev = r->read ? vm_map_get(&r->m, "device") : NULL;
	for (i = 0; nd != NULL && i < nd->n; i++) {
		(void)strlcpy(mac, "none", sizeof(mac));
		for (j = 0; dev != NULL && nd->v[i] != NULL && vm_part(nd->v[i],
		    "id=", id, sizeof(id)) && j < dev->n; j++)
			if (dev->v[j] != NULL && vm_part(dev->v[j], "netdev=",
			    w, sizeof(w)) && strcmp(w, id) == 0 &&
			    !vm_part(dev->v[j], "mac=", mac, sizeof(mac)))
				(void)strlcpy(mac, "none", sizeof(mac));
		printf("  nic: qemu words, mac %s\n", mac);
	}
	if (r->nn == 0 && nd == NULL)
		printf("  nic: none\n");
}

/*
 * list -v's block of name, state st: its facts a line each, a key of
 * many values a line for each value.
 */
static void
vm_show(const char *name, enum vm_state st, const char *pid, const char *up,
    const struct vm_row *r, const struct nl_neigh *nb, int nn)
{
	char	kp[SV_PATH];
	uid_t	uid;
	gid_t	gid;
	int	k;

	if (st == VM_UP || st == VM_TEMP)
		printf("%s: %s, pid %s, %s\n", name, st == VM_TEMP ? "temp" :
		    "up", pid, up);
	else
		printf("%s: %s\n", name, st == VM_DOWN ? "down" : "?");
	vm_killed_path(name, kp, sizeof(kp));
	printf("  boot: %s\n  stop: %s\n  temp: %s\n",
	    sv_boot(&vm_kind, name), sv_killed(kp), !r->read ? "?" :
	    r->temp ? "yes" : "no");
	vm_row_say(r, VM_IMAGE_KEY);
	if ((k = vm_ids(VM_IDS, name, &uid, &gid)) == 0)
		printf("  uid: %lu\n", (unsigned long)uid);
	else
		printf("  uid: %s\n", k == 1 ? "none" : "?");
	vm_row_say(r, "smp");
	vm_row_say(r, "m");
	vm_drives_show(name, r->read ? &r->m : NULL);
	vm_show_nics(r, st == VM_UP || st == VM_TEMP, nb, nn);
	vm_row_say(r, VM_FWD_KEY);
}

/*
 * A VM's addresses, up: on lan0, its first NIC's MAC's in lan0's
 * neighbour table, read once, no packet sent: the guest's own ARP put it
 * there (lan0_link.c's arp_accept), or the box's talk with it; no lan0:
 * none read.  On a bridge of vm_brs, its YAML's, the address create
 * picked and seeded, first NIC or not: its first bridge's.  Both:
 * lan0's, then that one.  -v, a block each in place of the row
 * (vm_show).
 */
static int
vm_list(int verbose)
{
	struct vm_name	*names;
	struct nl_link	 lan0;
	struct nl_neigh	*nb = NULL;
	enum vm_state	 st;
	struct vm_row	 r;
	char		 up[32], pid[16], ip[2 * INET_ADDRSTRLEN];
	char		 lan[INET_ADDRSTRLEN], *w[2];
	pid_t		 p;
	time_t		 since;
	size_t		 nw;
	int		 n, i, nn = 0, bridge;

	if ((n = sv_scan(&vm_kind, &names)) < 0)
		return (1);
	if ((bridge = nl_link_get("lan0", 0, &lan0) == 0) &&
	    ((nb = calloc(NL_NEIGH_MAX, sizeof(*nb))) == NULL ||
	    (nn = nl_neigh_dump(lan0.index, nb, NL_NEIGH_MAX)) < 0))
		nn = 0;
	if (!verbose)
		printf("%-*s %-5s %-8s %-7s %-4s %-17s %s\n", VM_NAME_MAX / 2,
		    "name", "state", "pid", "uptime", "boot", "mac", "ip");
	for (i = 0; i < n; i++) {
		if ((st = sv_state(&vm_kind, names[i].s, &p, &since)) == VM_UP ||
		    st == VM_TEMP) {
			(void)snprintf(pid, sizeof(pid), "%ld", (long)p);
			vm_uptime_str(up, sizeof(up), time(NULL) - since);
		} else {
			(void)strlcpy(pid, "-", sizeof(pid));
			(void)strlcpy(up, "-", sizeof(up));
		}
		vm_row_read(names[i].s, &r);
		if (verbose) {
			vm_show(names[i].s, st, pid, up, &r, nb, nn);
			vm_map_free(&r.m);
			continue;
		}
		nw = 0;
		if (r.mac != NULL && st != VM_DOWN) {
			if (vm_lan_addr(nb, nn, r.mac, lan, sizeof(lan)) == 0)
				w[nw++] = lan;
			if (strcmp(r.nat, "-") != 0)
				w[nw++] = r.nat;
		}
		vm_join(w, nw, ip, sizeof(ip));
		printf("%-*s %-5s %-8s %-7s %-4s %-17s %s\n", VM_NAME_MAX / 2,
		    names[i].s, st == VM_DOWN ? "down" : st == VM_TEMP ?
		    "temp" : st == VM_UNKNOWN ? "?" : "up", pid, up,
		    sv_boot(&vm_kind, names[i].s), r.ms, ip);
		vm_map_free(&r.m);
	}
	free(names);
	free(nb);
	/* No bridge: a Wi-Fi uplink, which a bridge cannot take. */
	if (!bridge)
		printf("lan0: none\n");
	return (0);
}

static int
vm_enable(const char *name, int on)
{
	struct vm_argv	a;
	int		snapshot;

	if (vm_argv_of(name, 0, &a, &snapshot) != 0)
		return (1);
	vm_argv_free(&a);
	if (on && snapshot) {
		warnx("%s: temp, no autostart", name);
		return (1);
	}
	return (sv_enable(&vm_kind, name, on));
}

int
vm_become(uid_t uid, gid_t gid)
{
	gid_t	kvm;

	if (vm_kvm(&kvm) != 0)
		return (-1);
	return (sv_become(uid, gid, &kvm));
}

/*
 * name's NICs on a bridge (vm_nics of its YAML): each one's tap made
 * (net_tap_bridged) and its -netdev word in a (vm_nic_words') replaced
 * by tap,id=n<i>,fd=<n>; then vmnat told, which pins each tap by its
 * name.  0, or -1 said.
 */
static int
vm_taps_make(const char *name, struct vm_argv *a)
{
	struct vm_nic	 nic[VM_NICS_MAX];
	struct vm_map	 m = { NULL, 0 };
	char		 file[PATH_MAX], why[512], *buf, *w;
	char		 nd[VM_NIC_STR], dev[VM_NIC_STR];
	size_t		 len, j;
	int		 rq, fd, i, n, taps = 0, rc = -1;

	if (sv_yaml_read(&vm_kind, name, &buf, &len, file, sizeof(file)) != 0) {
		warn("%s", file);
		return (-1);
	}
	if (vm_map_merge(&m, file, buf, len, VM_VERSION, why,
	    sizeof(why)) != 0 ||
	    (n = vm_nics(&m, nic, VM_NICS_MAX, why, sizeof(why))) < 0) {
		warnx("%s: %s", file, why);
		goto out;
	}
	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		goto out;
	}
	for (i = 0; i < n; i++) {
		if (nic[i].tap[0] == '\0')
			continue;
		vm_nic_words(&nic[i], nd, sizeof(nd), dev, sizeof(dev));
		for (j = 0; j + 1 < a->n; j++)
			if (strcmp(a->v[j], "-netdev") == 0 &&
			    strcmp(a->v[j + 1], nd) == 0)
				break;
		if (j + 1 >= a->n) {
			warnx("%s: %s not in words", name, nd);
			break;
		}
		if ((fd = net_tap_bridged(rq, nic[i].tap, nic[i].net)) == -1)
			break;
		if (asprintf(&w, "tap,id=n%d,fd=%d", nic[i].i, fd) == -1) {
			warn("%s", nic[i].tap);
			break;
		}
		free(a->v[j + 1]);
		a->v[j + 1] = w;
		taps++;
	}
	(void)close(rq);
	if (i == n) {
		if (taps > 0)
			(void)vm_nat_hup();
		rc = 0;
	}
out:
	vm_map_free(&m);
	free(buf);
	return (rc);
}

/*
 * runit's run: the YAML read, the VM's ids (a VM from before them takes
 * them here), VM_RUN/<name> theirs, its taps made by root
 * (vm_taps_make), then qemu exec'd as them, in VM_DIR (a disk's path
 * may be its own).  A run directory of other ids (a VM from before
 * them, a name made again) is emptied first: nothing in it is these
 * ids' to write.
 */
static int
vm_run(const char *name, int temp)
{
	struct vm_argv	a;
	struct stat	sb;
	char		dir[SV_PATH];
	uid_t		uid;
	gid_t		gid;
	int		snapshot, fd, rc;

	if (vm_argv_of(name, temp, &a, &snapshot) != 0)
		return (1);
	if ((rc = vm_ids(VM_IDS, name, &uid, &gid)) == 1)
		rc = vm_ids_take(name, &uid, &gid);
	if (rc != 0)
		return (1);
	(void)snprintf(dir, sizeof(dir), VM_RUN "/%s", name);
	if (lstat(dir, &sb) == 0 && sb.st_uid != uid &&
	    remove_beneath(AT_FDCWD, dir) != 0) {
		warn("%s", dir);
		return (1);
	}
	if ((mkdir(VM_RUN, 0755) != 0 && errno != EEXIST) ||
	    (mkdir(dir, 0700) != 0 && errno != EEXIST)) {
		warn("%s", dir);
		return (1);
	}
	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 || fchown(fd, uid, gid) != 0 ||
	    fchmod(fd, 0700) != 0) {
		warn("%s", dir);
		return (1);
	}
	(void)close(fd);
	if (vm_taps_make(name, &a) != 0)
		return (1);
	if (chdir(VM_DIR) != 0) {
		warn(VM_DIR);
		return (1);
	}
	if (vm_become(uid, gid) != 0)
		return (1);
	execvp(a.v[0], a.v);
	warn("%s", a.v[0]);
	return (1);
}

/*
 * create's words: <name> <image> <size>, then -s <disk>, -n <nics> and
 * -p, once each.
 */
static int
vm_create_args(int argc, char **argv)
{
	const char	*disk = NULL;
	int		 i, ask = 0, nics = 0;

	for (i = 3; i < argc; i++) {
		if (strcmp(argv[i], "-s") == 0 && disk == NULL && i + 1 < argc)
			disk = argv[++i];
		else if (strcmp(argv[i], "-n") == 0 && nics == 0 &&
		    i + 1 < argc && (nics = vm_nics_parse(argv[i + 1])) > 0)
			i++;
		else if (strcmp(argv[i], "-p") == 0 && !ask)
			ask = 1;
		else {
			vm_usage("create");
			return (2);
		}
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not VM name", argv[0]);
		return (2);
	}
	if (!vm_image_name_ok(argv[1])) {
		warnx("%s: not image name", argv[1]);
		return (2);
	}
	if (!vm_name_ok(argv[2])) {
		warnx("%s: not size name", argv[2]);
		return (2);
	}
	return (vm_create(argv[0], argv[1], argv[2], disk, ask, nics));
}

/*
 * cmd writes root's files (its VMs, services, images, run directories):
 * 1, or 0 (list, top, console, pass, image list, image serve: they read,
 * or run as the build's work).
 */
static int
vm_root_cmd(const char *cmd, int argc, char **argv)
{
	static const char *const	root[] = { "create", "clone", "start",
	    "stop", "restart", "enable", "disable", "rm", "port", "run",
	    "term", NULL };
	size_t				i;

	for (i = 0; root[i] != NULL; i++)
		if (strcmp(cmd, root[i]) == 0)
			return (1);
	return (strcmp(cmd, "image") == 0 && argc >= 1 &&
	    (strcmp(argv[0], "build") == 0 || strcmp(argv[0], "rm") == 0));
}

int
cmd_vm(int argc, char **argv)
{
	const char	*cmd;
	char		 qemu[96], who[32];
	const char	*need[] = { qemu, NULL };
	int		 temp = 0, keep = 0;

	if (argc < 2) {
		vm_usage(NULL);
		return (2);
	}
	cmd = argv[1];
	argc -= 2;
	argv += 2;
	/* Root first, then what each runs: said before anything is done. */
	if (vm_root_cmd(cmd, argc, argv)) {
		(void)snprintf(who, sizeof(who), "vm %s%s%s", cmd,
		    strcmp(cmd, "image") == 0 ? " " : "",
		    strcmp(cmd, "image") == 0 ? argv[0] : "");
		if (vm_root(who) != 0)
			return (1);
	}
	if (strcmp(cmd, "start") == 0) {
		qemu_bin(qemu, sizeof(qemu));
		if (vm_need(need) != 0)
			return (1);
	} else if ((strcmp(cmd, "create") == 0 || strcmp(cmd, "clone") ==
	    0) && vm_need(vm_need_disk) != 0)
		return (1);
	if (strcmp(cmd, "list") == 0 && (argc == 0 || (argc == 1 &&
	    strcmp(argv[0], "-v") == 0)))
		return (vm_list(argc == 1));
	if (strcmp(cmd, "top") == 0 && argc == 0)
		return (vm_top());
	if (strcmp(cmd, "image") == 0 && argc == 1 &&
	    strcmp(argv[0], "list") == 0)
		return (vm_image_list());
	if (strcmp(cmd, "image") == 0 && argc == 2 &&
	    strcmp(argv[0], "rm") == 0) {
		if (!vm_image_name_ok(argv[1])) {
			warnx("%s: not image name", argv[1]);
			return (2);
		}
		return (vm_image_rm(argv[1]));
	}
	if (strcmp(cmd, "image") == 0 && argc >= 1 &&
	    strcmp(argv[0], "build") == 0)
		return (vm_image_build(argc - 1, argv + 1));
	if (strcmp(cmd, "image") == 0 && argc >= 3 &&
	    strcmp(argv[0], "serve") == 0)
		return (vm_image_serve(argv[1], (const char *const *)argv + 2,
		    argc - 2));
	if (strcmp(cmd, "create") == 0 && argc >= 3)
		return (vm_create_args(argc, argv));
	if (strcmp(cmd, "port") == 0 && argc == 3 && (strcmp(argv[1],
	    "add") == 0 || strcmp(argv[1], "rm") == 0)) {
		if (!vm_name_ok(argv[0])) {
			warnx("%s: not VM name", argv[0]);
			return (2);
		}
		return (vm_port(&vm_kind, argv[0], strcmp(argv[1], "add") == 0,
		    argv[2], NULL));
	}
	if (strcmp(cmd, "clone") == 0 && argc == 2) {
		if (!vm_name_ok(argv[0]) || !vm_name_ok(argv[1])) {
			warnx("%s: not VM name", vm_name_ok(argv[0]) ?
			    argv[1] : argv[0]);
			return (2);
		}
		return (vm_clone(argv[0], argv[1]));
	}
	if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "run") == 0) &&
	    argc == 2 && strcmp(argv[0], "--temp") == 0) {
		temp = 1;
		argc--;
		argv++;
	}
	if (strcmp(cmd, "rm") == 0)
		keep = vm_keep_arg(&argc, &argv);
	if (argc != 1) {
		vm_usage(cmd);
		return (2);
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not VM name", argv[0]);
		return (2);
	}
	if (strcmp(cmd, "start") == 0)
		return (vm_start(argv[0], temp));
	if (strcmp(cmd, "stop") == 0)
		return (vm_stop(argv[0]));
	if (strcmp(cmd, "restart") == 0)
		return (vm_restart(argv[0]));
	if (strcmp(cmd, "console") == 0)
		return (sv_console(&vm_kind, argv[0]));
	if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0)
		return (vm_enable(argv[0], strcmp(cmd, "enable") == 0));
	if (strcmp(cmd, "run") == 0)
		return (vm_run(argv[0], temp));
	if (strcmp(cmd, "term") == 0)
		return (vm_term(argv[0]));
	if (strcmp(cmd, "rm") == 0)
		return (vm_rm(argv[0], keep));
	if (strcmp(cmd, "pass") == 0)
		return (vm_pass(argv[0]));
	vm_usage(cmd);
	return (2);
}
