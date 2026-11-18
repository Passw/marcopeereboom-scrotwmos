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
 *					-v: the image it was made over
 *   swmtool vm top			each VM's row, a second apart (vm_top.c)
 *   swmtool vm console <name>		its console on this terminal
 *   swmtool vm enable|disable <name>	autostart at boot, or not
 *   swmtool vm run [--temp] <name>	runit's: qemu, as the VM's own ids
 *   swmtool vm term <name>		runit's control/t: the power button
 *   swmtool vm create <name> <image> <size> [-s disk] [-n nics] [-p]
 *					a VM over a base image (vm_image.c)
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

#include "installer/sv.h"
#include "lib/libsession/beneath.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/net_tap.h"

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
    "/var/service", "/var/log", "/usr/local/bin/swmtool", 1, 0, vm_sock_ids };

static void
vm_usage(void)
{
	fprintf(stderr, "usage: swmtool vm start [--temp] <name>\n"
	    "       swmtool vm stop | restart | console <name>\n"
	    "       swmtool vm enable | disable <name>\n"
	    "       swmtool vm list [-v] | top\n"
	    "       swmtool vm create <name> <image> <size> [-s disk]\n"
	    "                         [-n lan0 | vmnat0 | both] [-p]\n"
	    "       swmtool vm clone <src> <dst>\n"
	    "       swmtool vm rm <name> [-k]\n"
	    "       swmtool vm pass <name>\n"
	    "       swmtool vm port <name> add | rm <proto:host:guest>\n"
	    "       swmtool vm image list | rm <image>\n"
	    "       swmtool vm image build void [--repo URL] [--dir DIR]\n"
	    "       swmtool vm image build fedora-45 [--dir DIR]\n"
	    "       swmtool vm image build openbsd-8.0 [--dir DIR]\n");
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

	if (name != NULL && (rc = vm_ids(name, uid, gid)) != 1)
		return (rc);
	return (sv_user(VM_USER, uid, gid));
}

ssize_t
qmp_line(const struct qmp *q)
{
	const char	*nl;

	if ((nl = memchr(q->b, '\n', q->n)) == NULL)
		return (-1);
	return (nl - q->b);
}

void
qmp_drop(struct qmp *q, size_t len)
{
	memmove(q->b, q->b + len + 1, q->n - len - 1);
	q->n -= len + 1;
}

ssize_t
qmp_read(struct qmp *q)
{
	ssize_t	r;

	if (q->n == sizeof(q->b))
		return (0);
	if ((r = read(q->fd, q->b + q->n, sizeof(q->b) - q->n)) > 0)
		q->n += (size_t)r;
	return (r);
}

/* The next message's kind, an error's desc in desc; QMP_BAD at ms. */
static enum qmp_kind
qmp_next(struct qmp *q, int ms, char *desc, size_t cap)
{
	struct pollfd	pfd = { q->fd, POLLIN, 0 };
	enum qmp_kind	k;
	ssize_t		len;

	for (;;) {
		if ((len = qmp_line(q)) >= 0) {
			k = qmp_msg(q->b, (size_t)len, desc, cap);
			qmp_drop(q, (size_t)len);
			return (k);
		}
		if (poll(&pfd, 1, ms) <= 0 || qmp_read(q) <= 0)
			return (QMP_BAD);
	}
}

/* cmd executed: its return, events skipped.  0, or -1 (its error said). */
static int
qmp_exec(struct qmp *q, const char *cmd)
{
	enum qmp_kind	k;
	char		line[128], desc[256];
	int		n;

	n = snprintf(line, sizeof(line), "{\"execute\":\"%s\"}\n", cmd);
	if (write(q->fd, line, (size_t)n) != n)
		return (-1);
	while ((k = qmp_next(q, 5000, desc, sizeof(desc))) == QMP_EVENT)
		;
	if (k == QMP_ERROR)
		warnx("qmp %s: %s", cmd, desc);
	return (k == QMP_RETURN ? 0 : -1);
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
	if (qmp_next(q, 5000, desc, sizeof(desc)) != QMP_GREETING ||
	    qmp_exec(q, "qmp_capabilities") != 0) {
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
	struct timespec	 t0, t;
	long		 left;
	ssize_t		 r;
	int		 rc = 1;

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
		(void)clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			(void)clock_gettime(CLOCK_MONOTONIC, &t);
			left = VM_STOP_WAIT_S * 1000L - ((t.tv_sec -
			    t0.tv_sec) * 1000L + (t.tv_nsec - t0.tv_nsec) /
			    1000000L);
			if (left <= 0)
				break;
			if (poll(&pfd, 1, (int)left) <= 0)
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

/* What list -v says of a VM past its MAC, its YAML's (vm_mac_of). */
struct vm_row {
	char	img[VM_IMAGE_MAX + 1];
	char	nat[INET_ADDRSTRLEN];
	char	fwd[128];
	int	first;		/* the VMNAT_BR NIC the one of its MAC */
};

/*
 * name's MAC (vm_mac, its YAML's) into mac, and as list says it into s:
 * "-" when it has none, "?" when its YAML is not read or no VM's; into
 * r, the image it was made over (vm_image_of), "?" when its YAML is not
 * read, its address on VMNAT_BR (vm_nat_addr), "-" when it has none,
 * first 1 when that NIC is the one of mac, and its forwards
 * (vm_fwd_join), "-" none.  1 when it has a MAC, else 0.
 */
static int
vm_mac_of(const char *name, uint8_t mac[VM_MAC_LEN], char *s, size_t n,
    struct vm_row *r)
{
	struct vm_argv	 a;
	struct vm_map	 m = { NULL, 0 };
	struct vm_opt	*o;
	char		 file[PATH_MAX], why[512], *buf;
	size_t		 len;
	int		 snapshot, rc = -1;

	memset(&a, 0, sizeof(a));
	(void)strlcpy(r->img, "?", sizeof(r->img));
	(void)strlcpy(r->nat, "-", sizeof(r->nat));
	(void)strlcpy(r->fwd, "?", sizeof(r->fwd));
	r->first = 0;
	if (sv_yaml_read(&vm_kind, name, &buf, &len, file, sizeof(file)) == 0) {
		vm_image_of(buf, len, r->img, sizeof(r->img));
		if (vm_conf_parse(file, buf, len, &a, &snapshot, why,
		    sizeof(why)) == 0)
			rc = vm_mac(&a, mac);
		if (vm_map_merge(&m, file, buf, len, why, sizeof(why)) == 0) {
			o = vm_map_get(&m, VM_FWD_KEY);
			vm_fwd_join(o != NULL ? o->v : NULL, o != NULL ? o->n :
			    0, r->fwd, sizeof(r->fwd));
			if (vm_nat_addr(&m, NULL, r->nat, sizeof(r->nat)) &&
			    rc == 1)
				r->first = vm_nat_addr(&m, mac, r->nat,
				    sizeof(r->nat));
		}
		free(buf);
		vm_argv_free(&a);
		vm_map_free(&m);
	}
	if (rc == 1)
		(void)snprintf(s, n, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0],
		    mac[1], mac[2], mac[3], mac[4], mac[5]);
	else
		(void)strlcpy(s, rc == 0 ? "-" : "?", n);
	return (rc == 1);
}

/*
 * A VM's address is its first NIC's, the one of its mac.  On lan0, its
 * MAC's in lan0's neighbour table, read once, no packet sent: the
 * guest's own ARP put it there (lan0_link.c's arp_accept), or the box's
 * talk with it; no lan0: none read.  On VMNAT_BR, its YAML's, the
 * address create picked and seeded.  -v adds each VM's address on
 * VMNAT_BR, down or up, its last stop's kill, its port forwards and the
 * image it was made over.
 */
static int
vm_list(int verbose)
{
	struct vm_name	*names;
	struct nl_link	 lan0;
	struct nl_neigh	*nb = NULL;
	enum vm_state	 st;
	uint8_t		 mac[VM_MAC_LEN];
	struct vm_row	 r;
	char		 up[32], pid[16], ms[18], ip[INET_ADDRSTRLEN];
	char		 kp[SV_PATH];
	pid_t		 p;
	time_t		 since;
	int		 n, i, at, nn = 0, bridge;

	if ((n = sv_scan(&vm_kind, &names)) < 0)
		return (1);
	if ((bridge = nl_link_get("lan0", 0, &lan0) == 0) &&
	    ((nb = calloc(NL_NEIGH_MAX, sizeof(*nb))) == NULL ||
	    (nn = nl_neigh_dump(lan0.index, nb, NL_NEIGH_MAX)) < 0))
		nn = 0;
	printf("%-*s %-5s %-8s %-7s %-4s %-17s %-*s%-*s%s\n", VM_NAME_MAX / 2,
	    "name", "state", "pid", "uptime", "boot", "mac",
	    verbose ? INET_ADDRSTRLEN : 0, "ip",
	    verbose ? INET_ADDRSTRLEN : 0, verbose ? VMNAT_BR : "",
	    verbose ? " stop forward         image" : "");
	for (i = 0; i < n; i++) {
		if ((st = sv_state(&vm_kind, names[i].s, &p, &since)) == VM_UP ||
		    st == VM_TEMP) {
			(void)snprintf(pid, sizeof(pid), "%ld", (long)p);
			vm_uptime_str(up, sizeof(up), time(NULL) - since);
		} else {
			(void)strlcpy(pid, "-", sizeof(pid));
			(void)strlcpy(up, "-", sizeof(up));
		}
		(void)strlcpy(ip, "-", sizeof(ip));
		if (vm_mac_of(names[i].s, mac, ms, sizeof(ms), &r) &&
		    st != VM_DOWN) {
			if (r.first)
				(void)strlcpy(ip, r.nat, sizeof(ip));
			else if ((at = nl_neigh_by_mac(nb, nn, mac)) >= 0)
				(void)inet_ntop(AF_INET, &nb[at].addr, ip,
				    sizeof(ip));
		}
		printf("%-*s %-5s %-8s %-7s %-4s %-17s %-*s%-*s",
		    VM_NAME_MAX / 2, names[i].s, st == VM_DOWN ? "down" :
		    st == VM_TEMP ? "temp" : st == VM_UNKNOWN ? "?" : "up",
		    pid, up, sv_boot(&vm_kind, names[i].s), ms,
		    verbose ? INET_ADDRSTRLEN : 0, ip,
		    verbose ? INET_ADDRSTRLEN : 0, verbose ? r.nat : "");
		if (verbose) {
			vm_killed_path(names[i].s, kp, sizeof(kp));
			printf(" %-4s %-15s %s", sv_killed(kp), r.fwd, r.img);
		}
		printf("\n");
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
	if (setgroups(1, &kvm) != 0 || setresgid(gid, gid, gid) != 0 ||
	    setresuid(uid, uid, uid) != 0) {
		warn("uid %lu", (unsigned long)uid);
		return (-1);
	}
	if (setuid(0) == 0) {
		warnx("uid %lu: root again", (unsigned long)uid);
		return (-1);
	}
	return (0);
}

/*
 * Tap t made, as root, a port of its bridge, up, over the rtnetlink
 * socket rq: one of its name left (a qemu gone, a tap made persistent by
 * its fd's holder) deleted first.  No owner, not persistent: no user
 * but the fd's holder reaches it.  Its fd, kept open across exec, or -1
 * said.
 */
static int
vm_tap_make(int rq, const struct vm_tap *t)
{
	struct nl_link	br, l;
	int		fd;

	if (nl_link_get(t->name, 0, &l) == 0 && nl_link_del(rq, t->name) != 0) {
		warn("%s: a stale one not deleted", t->name);
		return (-1);
	}
	if (nl_link_get(t->br, 0, &br) != 0) {
		warnx("%s: no bridge %s", t->name, t->br);
		return (-1);
	}
	if ((fd = net_tap_fd(t->name, IFF_VNET_HDR)) == -1) {
		warn("%s", t->name);
		return (-1);
	}
	if (nl_link_get(t->name, 0, &l) != 0 ||
	    net_if_sysctl("ipv6", t->name, "disable_ipv6", "1\n", 1) != 0 ||
	    nl_link_master(rq, l.index, br.index) != 0 ||
	    nl_link_up(rq, l.index, 1) != 0 || fcntl(fd, F_SETFD, 0) != 0) {
		warn("%s: not a port of %s", t->name, t->br);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/*
 * name's NICs on a bridge (vm_taps of its YAML): each one's tap made
 * (vm_tap_make) and its netdev word in a, the YAML's, replaced by
 * tap,id=<id>,fd=<n>; then vmnat told, which pins each tap by its name.
 * 0, or -1 said.
 */
static int
vm_taps_make(const char *name, struct vm_argv *a)
{
	struct vm_tap	 t[VM_TAPS_MAX];
	struct vm_map	 m = { NULL, 0 };
	char		 file[PATH_MAX], why[512], *buf, *w;
	size_t		 len, j;
	int		 rq, fd, i, n, rc = -1;

	if (sv_yaml_read(&vm_kind, name, &buf, &len, file, sizeof(file)) != 0) {
		warn("%s", file);
		return (-1);
	}
	if (vm_map_merge(&m, file, buf, len, why, sizeof(why)) != 0 ||
	    (n = vm_taps(&m, t, VM_TAPS_MAX, why, sizeof(why))) < 0) {
		warnx("%s: %s", file, why);
		goto out;
	}
	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) == -1) {
		warn("rtnetlink");
		goto out;
	}
	for (i = 0; i < n; i++) {
		for (j = 0; j + 1 < a->n; j++)
			if (strcmp(a->v[j], "-netdev") == 0 &&
			    strcmp(a->v[j + 1], t[i].netdev) == 0)
				break;
		if (j + 1 >= a->n) {
			warnx("%s: %s not in its words", name, t[i].netdev);
			break;
		}
		if ((fd = vm_tap_make(rq, &t[i])) == -1)
			break;
		if (asprintf(&w, "tap,id=%s,fd=%d", t[i].id, fd) == -1) {
			warn("%s", t[i].name);
			break;
		}
		free(a->v[j + 1]);
		a->v[j + 1] = w;
	}
	(void)close(rq);
	if (i == n) {
		if (n > 0)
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
	if ((rc = vm_ids(name, &uid, &gid)) == 1)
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
			vm_usage();
			return (2);
		}
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not a VM name", argv[0]);
		return (2);
	}
	if (!vm_image_name_ok(argv[1])) {
		warnx("%s: not an image name", argv[1]);
		return (2);
	}
	if (!vm_name_ok(argv[2])) {
		warnx("%s: not a size name", argv[2]);
		return (2);
	}
	return (vm_create(argv[0], argv[1], argv[2], disk, ask, nics));
}

int
cmd_vm(int argc, char **argv)
{
	const char	*cmd;
	char		 qemu[96];
	const char	*need[] = { qemu, NULL };
	int		 temp = 0, keep = 0;

	if (argc < 2) {
		vm_usage();
		return (2);
	}
	cmd = argv[1];
	argc -= 2;
	argv += 2;
	/* Root first, then what each runs: said before anything is done. */
	if (strcmp(cmd, "create") == 0 || strcmp(cmd, "clone") == 0 ||
	    strcmp(cmd, "start") == 0 || (strcmp(cmd, "image") == 0 &&
	    argc >= 1 && strcmp(argv[0], "build") == 0)) {
		if (vm_root("vm") != 0)
			return (1);
		if (strcmp(cmd, "start") == 0) {
			qemu_bin(qemu, sizeof(qemu));
			if (vm_need(need) != 0)
				return (1);
		} else if (strcmp(cmd, "image") != 0 &&
		    vm_need(vm_need_disk) != 0)
			return (1);
	}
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
			warnx("%s: not an image name", argv[1]);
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
			warnx("%s: not a VM name", argv[0]);
			return (2);
		}
		return (vm_root("vm") != 0 ? 1 : vm_port(&vm_kind, argv[0],
		    strcmp(argv[1], "add") == 0, argv[2], NULL));
	}
	if (strcmp(cmd, "clone") == 0 && argc == 2) {
		if (!vm_name_ok(argv[0]) || !vm_name_ok(argv[1])) {
			warnx("%s: not a VM name", vm_name_ok(argv[0]) ?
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
		vm_usage();
		return (2);
	}
	if (!vm_name_ok(argv[0])) {
		warnx("%s: not a VM name", argv[0]);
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
	vm_usage();
	return (2);
}
