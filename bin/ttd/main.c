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
 * ttd -- byol's time travel (doc/design-byol-timetravel.md): libtt's
 * second host (doc/design-libtt.md), its one image byol's root in the
 * store, taken as a dom0 takes a home's points.  A runit service, root's.
 * What time travel does is libtt's; ttd holds what only a host has: the
 * clock, the store, the end, and a socket for swmtool tt.  The record
 * and a session's directory are libtt's for a host with no world's
 * master (tt_plain_*); off holds no points (tt_off_none).
 *
 * Its memory is locked: ttd lives on the root it suspends for a point,
 * and a page of it read from there under the suspend would wait for the
 * resume that it is to do.  The store is opened once, for the same
 * reason: no path is walked from the root while it is held.
 */

#include "lib/libtt/tt.h"
#include "lib/libsession/mon_points.h"	/* points_hour, _parse */
#include "lib/libsession/mon_place.h"	/* place_kind_name, _code_name */
#include "lib/libsession/mon_tm.h"	/* tm_place_net */
#include "lib/libsession/backup_vm.h"	/* backup_vm_start_tree_net */
#include "lib/libsession/net_nat.h"	/* net_nat_tt_place */
#include "lib/libsession/net_tap.h"	/* net_tap_bridged */
#include "lib/libsession/session.h"	/* SESSION_IMAGE_ROOT, _POINTS_ROOT */
#include "lib/libsession/dom0_fstab.h"	/* dom0_mount_of */
#include "installer/install.h"		/* PLAN_STORE_* */
#include "installer/vm.h"		/* VMNAT_* */
#include "bin/ttd/ttd.h"

#include <linux/fs.h>		/* FITRIM */
#include <linux/netlink.h>	/* NETLINK_ROUTE */

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <net/if.h>		/* IFNAMSIZ */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TTD_SESSION	PLAN_STORE_SESSION	/* the one image, libtt's */
#define TTD_END_MS	10000	/* a running point's time to end, at SIGTERM */
#define TTD_READ_MS	2000	/* a client's message, whole */
/* A message: its command, a place's password and an SMB account's. */
#define TTD_MSG		(TTD_LINE + KEYS_WORLD_PASS_MAX + \
			    KEYS_PLACE_PASS_MAX + 3)

static volatile sig_atomic_t	quit;
static int			store_fd = -1;
/* The root's mount, FITRIM's. */
static int			root_fd = -1;
/*
 * The root image's key, the disk key, read from its live
 * mapping at start (dmcrypt_key_read): locked with the rest of ttd
 * (mlockall), never written anywhere.  No key, no ttd.
 */
static uint8_t			root_key[KEYS_HOME_KEY_LEN];

static uint64_t
ttd_now_ms(void *arg)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/* The kernel's clock synced (openntpd's adjtime): an hour named is true. */
static int
ttd_clock_synced(void *arg)
{
	struct timex	tx;

	memset(&tx, 0, sizeof(tx));
	return (adjtimex(&tx) != -1 && (tx.status & STA_UNSYNC) == 0);
}

static int
ttd_quitting(void *arg)
{
	return (quit != 0);
}

/* The store, opened at the start: a copy of its fd, the caller's. */
static int
ttd_store_open(void *arg)
{
	return (fcntl(store_fd, F_DUPFD_CLOEXEC, 0));
}

/*
 * The store's one time (doc/design-timemachine.md): a dom0's is its
 * directory's, given back to every image so none tells which world was
 * used.  byol's has one world: its directory's time, nothing stamped.
 */
static int
ttd_store_one(void *arg, time_t *t)
{
	struct stat	st;

	if (fstat(store_fd, &st) != 0)
		return (-1);
	*t = st.st_mtime;
	return (0);
}

static void
ttd_none(void *arg)
{
}

static int
ttd_yes(void *arg)
{
	return (1);
}

/* The record is under no key that changes: nothing to seal again. */
static int
ttd_reseal(void *arg, int dfd, const char *dir)
{
	return (0);
}

static int
ttd_adopt(void *arg, int dfd, const char *dir, const char *label)
{
	return (0);
}

/* No image keyed apart: the root, the one image, is keyed as a home. */
static int
ttd_key_none(void *arg, const char *image, uint8_t *out, size_t len)
{
	return (-1);
}

/* The root's key, its home key: the one image there is. */
static int
ttd_home_key(void *arg, const char *image, uint8_t *out, size_t len)
{
	if (len != sizeof(root_key))
		return (-1);
	memcpy(out, root_key, len);
	return (0);
}

static size_t
ttd_world(void *arg, const struct keys_place_rec *rec, const uint8_t *key,
    uint64_t gen, uint8_t *out, size_t cap)
{
	return (0);
}

/*
 * A record's screen hash: dom0's re-wraps a place's header when its
 * screen password changes (at an unlock).  byol has no screen password
 * and no unlock, so the place's password stands alone: zeros, one hash.
 */
static int
ttd_screen_hash(void *arg, uint8_t *out, size_t len)
{
	memset(out, 0, len);
	return (0);
}

/* swmtool tt is root's alone (the socket's peer, ttd_client): no password. */
static int
ttd_screen_check(void *arg, const char *pass, int *throttled)
{
	*throttled = 0;
	return (1);
}

/* A point mounts in the box's own namespace, at /points/<hour>. */
static int
ttd_session_ns(void *arg, const char *session)
{
	return (open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC));
}

static const char *
ttd_label(void *arg, size_t i, const char **session)
{
	if (i > 0) {
		*session = NULL;
		return (NULL);
	}
	*session = TTD_SESSION;
	return (PLAN_STORE_ROOT_IMG);
}

/*
 * ttvm (doc/design-byol-timetravel.md, "The tools"): libtt's tt_host
 * vm_*, as dom0's monitor starts it, from the byol tree (its swm-vmm and
 * the signed index's ttvm blob).  kvm: /dev/kvm opened at ttd's start;
 * without it no copy runs, and none falls back to one on the box.
 * ttd_tt: the network place in vmnat's tt-place while a job runs, 0 none.
 */
#define TTD_TREE	"/" INSTALL_BYOL_TREE
static int			kvm;
static uint32_t			ttd_tt;

/* A place's address out of tt-place: ttvm reaches it no more. */
static void
ttd_tt_out(void)
{
	if (ttd_tt != 0 && net_nat_tt_place(ttd_tt, 0) != 0)
		warn("ttd: place: its address not out of tt-place");
	ttd_tt = 0;
}

/* The box's own network, vmnat0's: no switch to wait for, none busy. */
static int
ttd_vm_net(void *arg, uint32_t kind, int reach, int *busy, int *wait)
{
	*busy = *wait = 0;
	return (tm_place_net(kind, 1, SESSION_REACH_FULL));
}

/*
 * ttvm's NIC for a network place, place (host order): its tap on
 * VMNAT_BR, ttvm's own (vm.h VMNAT_TTVM), the place put in tt-place, so
 * vmnat's chains let ttvm reach it on NFS's or SMB's port alone; the
 * kernel's ip= into ip.  The tap's fd, or -1 said.
 */
static int
ttd_vm_nic(uint32_t place, char *ip, size_t len)
{
	static const uint8_t	mac[VM_MAC_LEN] = VMNAT_TTVM_MAC;
	struct in_addr		a, g, m;
	char			tap[IFNAMSIZ], as[INET_ADDRSTRLEN];
	char			gs[INET_ADDRSTRLEN], ms[INET_ADDRSTRLEN];
	int			rq, fd;

	net_tap_vm_name(tap, sizeof(tap), mac, 0);
	if ((rq = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) < 0) {
		warn("ttd: place: rtnetlink");
		return (-1);
	}
	fd = net_tap_bridged(rq, tap, VMNAT_BR);
	(void)close(rq);
	if (fd < 0) {
		warnx("ttd: place: no %s (swmtool vmnat): no network copy",
		    VMNAT_BR);
		return (-1);
	}
	if (net_nat_tt_place(place, 1) != 0) {
		warn("ttd: place: the place not put in tt-place");
		(void)close(fd);
		return (-1);
	}
	ttd_tt = place;
	a.s_addr = htonl(VMNAT_TTVM);
	g.s_addr = htonl(VMNAT_GW);
	m.s_addr = htonl(VMNAT_MASK);
	(void)snprintf(ip, len, "%s::%s:%s:::off",
	    inet_ntop(AF_INET, &a, as, sizeof(as)),
	    inet_ntop(AF_INET, &g, gs, sizeof(gs)),
	    inet_ntop(AF_INET, &m, ms, sizeof(ms)));
	return (fd);
}

/*
 * ttvm on dfd (the place's disk, -1 none; the VMM's open is this one,
 * so its O_EXCL holds) and pfd (the point, -1 none), a network place's
 * NIC with place (ttd_vm_nic), its console ttd's log.  Its bus in *bus;
 * its pid, or -1 said.
 */
static pid_t
ttd_vm_start(void *arg, int dfd, int pfd, int reach, uint32_t place,
    int *bus)
{
	struct backup_vm	vm;
	char			err[256], ip[64];
	int			nfd = -1, rc;

	*bus = -1;
	if (!kvm) {
		warnx("ttd: place: no KVM: no copy");
		return (-1);
	}
	if (place != 0 && (nfd = ttd_vm_nic(place, ip, sizeof(ip))) < 0)
		return (-1);
	rc = backup_vm_start_tree_net(&vm, TTD_TREE, dfd, pfd, -1, nfd,
	    nfd >= 0 ? ip : NULL, err, sizeof(err));
	if (nfd >= 0)
		(void)close(nfd);
	if (rc != 0) {
		warnx("ttd: place: ttvm: %s", err);
		ttd_tt_out();
		return (-1);
	}
	/* libtt drives its bus with its own; nothing of ours is kept. */
	free(vm.buf);
	*bus = vm.bus;
	return (vm.pid);
}

/* ttvm's end, the job's: its place out of tt-place. */
static void
ttd_vm_end(void *arg)
{
	ttd_tt_out();
}

/* ttvm reaped: a VM whose job's child never ran ends here. */
static void
ttd_vm_reaped(void *arg, int child)
{
	if (!child)
		ttd_vm_end(arg);
}

/*
 * The store under 1% free: the root before a rollback goes, as every
 * point then does.  A staged one stays: the ESP has its kernels.
 */
static int
ttd_store_full(void *arg)
{
	if (unlinkat(store_fd, PLAN_STORE_ROOT_PREV, 0) != 0)
		return (0);
	/* syncfs: XFS frees its blocks (inodegc) before the room is read. */
	(void)syncfs(store_fd);
	warnx("ttd: the store under 1%% free: the root before the rollback "
	    "deleted");
	return (1);
}

static const struct tt_host	ttd_host = {
	.locked = 1,
	.now_ms = ttd_now_ms,
	.clock_synced = ttd_clock_synced,
	.quitting = ttd_quitting,
	.store_open = ttd_store_open,
	.store_one = ttd_store_one,
	.store_put = ttd_none,
	.keys_ready = ttd_yes,
	.record = tt_plain_record,
	.record_put = tt_plain_record_put,
	.record_reseal = ttd_reseal,
	.record_scratch = tt_plain_scratch,
	.dir = tt_plain_dir,
	.adopt = ttd_adopt,
	.image_key = ttd_key_none,
	.home_key = ttd_home_key,
	.world = ttd_world,
	.screen_hash = ttd_screen_hash,
	.screen_check = ttd_screen_check,
	.session_ns = ttd_session_ns,
	.store_full = ttd_store_full,
	.label = ttd_label,
	.vm_net = ttd_vm_net,
	.vm_start = ttd_vm_start,
	.vm_reaped = ttd_vm_reaped,
	.vm_end = ttd_vm_end,
};

/*
 * The directory the root (dev) is mounted at, opened: a byol's /, a
 * test's own.  -1 (said) when none is.
 */
static int
ttd_root_dir(dev_t dev)
{
	char	dir[PATH_MAX];
	int	fd = -1;

	if (dom0_mount_of(dev, dir, sizeof(dir)) == 0)
		fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		warnx("ttd: the root is not mounted: no FITRIM");
	return (fd);
}

/*
 * The store, and the root as libtt's one home: its dm-crypt's name (a
 * point's suspend, dom0's), its image's fd (the clone's source), node
 * and key (root_key).  0, or -1 said.
 */
static int
ttd_root(struct dmcrypt *dc, struct tt_dev *d)
{
	struct stat	st;

	memset(dc, 0, sizeof(*dc));
	dc->img_fd = dc->loop_fd = dc->loop_nr = -1;
	(void)strlcpy(dc->name, PLAN_STORE_NAME PLAN_STORE_ROOT_SUFFIX,
	    sizeof(dc->name));
	(void)strlcpy(dc->node, PLAN_STORE_ROOTDEV, sizeof(dc->node));
	if ((store_fd = open(SESSION_IMAGE_ROOT, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0 || (dc->img_fd = openat(store_fd,
	    PLAN_STORE_ROOT_IMG, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    stat(PLAN_STORE_ROOTDEV, &st) != 0 || !S_ISBLK(st.st_mode)) {
		warn("ttd: the store, the root's image or its device");
		return (-1);
	}
	dc->dev = st.st_rdev;
	if (dmcrypt_key_read(dc->name, root_key, sizeof(root_key)) != 0) {
		warnx("ttd: the root's key is not in its mapping");
		return (-1);
	}
	root_fd = ttd_root_dir(st.st_rdev);
	memset(d, 0, sizeof(*d));
	d->slot = 0;
	d->session = TTD_SESSION;
	d->label = PLAN_STORE_ROOT_IMG;
	d->dc = dc;
	d->qz_fd = -1;
	return (0);
}

static void
ttd_signal(int sig)
{
	quit = 1;
}

/* The socket swmtool tt talks to, root's alone. */
static int
ttd_listen(void)
{
	struct sockaddr_un	sun;
	int			s;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, TTD_SOCKET, sizeof(sun.sun_path));
	(void)unlink(TTD_SOCKET);
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    0)) < 0 || bind(s, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    chmod(TTD_SOCKET, 0600) != 0 || listen(s, 4) != 0)
		err(1, "ttd: %s", TTD_SOCKET);
	return (s);
}

/* A point or a copy running, by the status: 1, or 0. */
/*
 * The root's FITRIM, once an hour when no point or mount runs, before
 * libtt's space check: what the root deleted goes back to
 * the store, unless a point holds it.
 */
static void
ttd_trim(struct tt *t)
{
	static time_t		trimmed = -1;
	struct fstrim_range	r;
	time_t			hour = time(NULL) / 3600;
	time_t			a;

	if (root_fd < 0 || hour == trimmed)
		return;
	if (!tt_idle(t))
		return;
	trimmed = hour;
	memset(&r, 0, sizeof(r));
	r.len = UINT64_MAX;
	/* Its time said: the loop waits on it, clients and points too. */
	a = time(NULL);
	if (ioctl(root_fd, FITRIM, &r) != 0)
		warn("ttd: the root's FITRIM");
	else
		warnx("ttd: the root's FITRIM: %llu MiB of free space trimmed "
		    "in %lld s", (unsigned long long)(r.len >> 20),
		    (long long)(time(NULL) - a));
}

/* A point of the status mounted: 1, or 0. */
static int
ttd_mounted(const struct helper_tm_status *st)
{
	uint32_t	i;

	for (i = 0; i < st->npoints && i < HELPER_TM_POINTS; i++)
		if (st->mounted[i])
			return (1);
	return (0);
}

/*
 * The newest copy's age, hour its name ("" none): a place that stopped
 * taking copies says so, whatever its last job said.
 */
static void
ttd_say_age(FILE *f, const char *hour)
{
	time_t		t;
	long long	h;

	if (hour[0] == '\0' || points_hour_parse(hour, &t) != 0)
		return;
	h = ((long long)time(NULL) - (long long)t) / 3600;
	if (h < 0)
		h = 0;
	if (h < 48)
		fprintf(f, "  newest copy %lld hour%s old\n", h, h == 1 ? "" :
		    "s");
	else
		fprintf(f, "  newest copy %lld days old\n", h / 24);
}

/*
 * The place, as dom0's F11 words it (place_kind_name, place_state_word,
 * place_code_name): its kind and where, its newest copy, its state and
 * its last job's end; with none, the disks the box admitted, one of
 * which tt place takes.
 */
static void
ttd_say_place(FILE *f, const struct helper_tm_status *st)
{
	const struct helper_disk_place	*p = &st->place;
	uint32_t			 i;

	if (p->kind == 0) {
		fprintf(f, "place: none\n");
		for (i = 0; i < st->ndisks && i < HELPER_TM_DISKS; i++)
			fprintf(f, "  disk %s  %llu GiB\n", st->disks[i].name,
			    (unsigned long long)(st->disks[i].bytes >> 30));
		return;
	}
	fprintf(f, "place: %s %s, newest copy %s\n", place_kind_name(p->kind),
	    p->dev[0] != '\0' ? p->dev : p->addr,
	    p->last[0] != '\0' ? p->last : "none");
	if (!kvm)
		fprintf(f, "  no copies: no KVM\n");
	ttd_say_age(f, p->last);
	fprintf(f, "  %s\n", place_state_word(p));
	if (p->state == HELPER_PLACE_DONE)
		fprintf(f, "  last job: %s\n", place_code_name((int)p->code));
	if (p->free != 0)
		fprintf(f, "  %llu GiB free\n",
		    (unsigned long long)(p->free >> 30));
}

/* The points, a line each: the hour, its bytes, mounted or not. */
static void
ttd_say_status(FILE *f, const struct helper_tm_status *st)
{
	char		hour[POINTS_HOUR_LEN + 1];
	uint32_t	i;

	fprintf(f, "time travel: %s\n", st->on ? "on" : "off");
	fprintf(f, "store: %llu MiB, %llu MiB free\n",
	    (unsigned long long)(st->store_size >> 20),
	    (unsigned long long)(st->store_free >> 20));
	fprintf(f, "points: %u\n", st->npoints);
	for (i = 0; i < st->npoints && i < HELPER_TM_POINTS; i++) {
		if (points_hour((time_t)st->hours[i], hour) != 0)
			(void)strlcpy(hour, "?", sizeof(hour));
		fprintf(f, "  %s  %llu MiB%s\n", hour,
		    (unsigned long long)(st->bytes[i] >> 20),
		    st->mounted[i] ? "  mounted" : "");
	}
	ttd_say_place(f, st);
	if (st->make_why[0] != '\0')
		fprintf(f, "%s\n", st->make_why);
}

/*
 * A command's answer: "ok" or "refused: why" last.  count a delete's, hour
 * a mount's or an unmount's.  0, or -1.
 */
static int
ttd_set(FILE *f, struct tt *t, uint32_t mode, uint32_t count, time_t hour)
{
	char		 none[1] = "";
	const char	*why = NULL;

	if (tt_set(t, TTD_SESSION, 0, mode, count, 0, hour, "", none, NULL,
	    &why) != 0) {
		fprintf(f, "refused: %s\n", why != NULL ? why : "?");
		return (-1);
	}
	return (0);
}

/*
 * tt back: hour's point staged as the next boot's root, or with hour 0
 * the root before a rollback (tt back undo), both through libtt's
 * tt_stage, which marks it for swm-exchange.  0, or -1 said.
 */
static int
ttd_back(FILE *f, struct tt *t, time_t hour)
{
	const char	*why;
	int		 rc;

	if (hour != 0)
		rc = tt_point_stage(t, TTD_SESSION, hour, store_fd,
		    PLAN_STORE_ROOT_NEXT, PLAN_STORE_BACK_XATTR, &why);
	else if ((rc = tt_stage(store_fd, PLAN_STORE_ROOT_PREV, store_fd,
	    PLAN_STORE_ROOT_NEXT, PLAN_STORE_BACK_XATTR, &why)) != 0 &&
	    faccessat(store_fd, PLAN_STORE_ROOT_PREV, F_OK,
	    AT_SYMLINK_NOFOLLOW) != 0)
		why = "no root before a rollback to go back to";
	if (rc != 0)
		fprintf(f, "refused: %s\n", why);
	return (rc);
}

/*
 * arg a disk, its name (sdX) or a path to its node (/dev/sdX,
 * /dev/disk/by-id/...), its device number into *dev: libtt's make takes
 * it only when it is one the box admitted (a USB disk, its own O_EXCL
 * open).  0, or -1 said.
 */
static int
ttd_disk(FILE *f, const char *arg, dev_t *dev)
{
	struct stat	 st;
	char		 p[PATH_MAX];

	if (strchr(arg, '/') != NULL ? realpath(arg, p) == NULL ||
	    strncmp(p, "/dev/", 5) != 0 : arg[0] == '\0' ||
	    strchr(arg, '.') != NULL || (size_t)snprintf(p, sizeof(p),
	    "/dev/%s", arg) >= sizeof(p)) {
		fprintf(f, "refused: %s: not a disk\n", arg);
		return (-1);
	}
	if (stat(p, &st) != 0 || !S_ISBLK(st.st_mode)) {
		fprintf(f, "refused: %s: not a disk\n", arg);
		return (-1);
	}
	*dev = st.st_rdev;
	return (0);
}

/*
 * tt place: a USB disk, or a network place (place_net_parse: nfs:...,
 * smb://...), made the place by libtt's make, pass its password, cred an
 * SMB account's (both wiped by tt_set).  0, or -1 said.
 */
static int
ttd_place(FILE *f, struct tt *t, const char *where, char *pass, char *cred)
{
	const char	*why = NULL, *path = "";
	char		 addr[KEYS_PLACE_ADDR_MAX], user[KEYS_PLACE_USER_MAX];
	uint32_t	 kind;
	dev_t		 dev = 0;
	int		 r;

	if (pass == NULL || pass[0] == '\0') {
		fprintf(f, "refused: no password\n");
		return (-1);
	}
	/* Its kind alone: a disk is ttd's to check, an address libtt's. */
	r = place_net_parse(where, "", &kind, addr, sizeof(addr), user,
	    sizeof(user), &why);
	if (r < 0) {
		fprintf(f, "refused: %s: %s\n", where, why);
		return (-1);
	}
	if (r == 0)
		path = where;
	else if (ttd_disk(f, where, &dev) != 0)
		return (-1);
	if (tt_set(t, TTD_SESSION, 0, HELPER_TM_PLACE, 0, (uint64_t)dev, 0,
	    path, pass, cred, &why) != 0) {
		fprintf(f, "refused: %s\n", why != NULL ? why : "?");
		return (-1);
	}
	return (0);
}

/* arg an hour (YYYYMMDDTHHZ) into *hour: 0, or -1 said. */
static int
ttd_hour(FILE *f, const char *arg, time_t *hour)
{
	if (points_hour_parse(arg, hour) == 0)
		return (0);
	fprintf(f, "refused: %s: not an hour (YYYYMMDDTHHZ)\n", arg);
	return (-1);
}

/*
 * A client's message, to its EOF, into msg (cap long), within
 * TTD_READ_MS: a client that trickles keeps no point waiting on the
 * loop.  Its lines split: the command, then a place's password and an
 * SMB account's (NULL none).  0, or -1 (none, short, cut or too long).
 */
static int
ttd_read(int fd, char *msg, size_t cap, char **pass, char **cred)
{
	struct timespec	 now, end;
	struct timeval	 tv;
	size_t		 got = 0;
	ssize_t		 n = -1;
	long		 ms;

	(void)clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += TTD_READ_MS / 1000;
	for (;;) {
		(void)clock_gettime(CLOCK_MONOTONIC, &now);
		ms = (end.tv_sec - now.tv_sec) * 1000 +
		    (end.tv_nsec - now.tv_nsec) / 1000000;
		if (ms <= 0 || got == cap - 1)
			return (-1);
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv,
		    sizeof(tv)) != 0 || (n = read(fd, msg + got,
		    cap - 1 - got)) <= 0)
			break;
		got += (size_t)n;
	}
	if (n < 0 || got == 0)
		return (-1);
	msg[got] = '\0';
	*pass = *cred = NULL;
	if ((*pass = strchr(msg, '\n')) != NULL) {
		*(*pass)++ = '\0';
		if ((*cred = strchr(*pass, '\n')) != NULL) {
			*(*cred)++ = '\0';
			(*cred)[strcspn(*cred, "\n")] = '\0';
		}
	}
	return (strlen(msg) < TTD_LINE ? 0 : -1);
}

/*
 * One client, one command (ttd.h): status, on, off, take, delete, mount
 * <hour>, umount <hour>, back <hour>, back undo, place <where> with its
 * password's line, and an SMB account's.  Every secret in msg, wiped.
 */
static void
ttd_client(int s, struct tt *t)
{
	static struct helper_tm_status	st;
	struct ucred			cr;
	socklen_t			len = sizeof(cr);
	char				msg[TTD_MSG];
	char				*cmd = msg, *arg, *pass, *cred;
	time_t				hour;
	FILE				*f;
	int				fd;

	if ((fd = accept4(s, NULL, NULL, SOCK_CLOEXEC)) < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 ||
	    cr.uid != 0 || (f = fdopen(fd, "w")) == NULL) {
		(void)close(fd);
		return;
	}
	if (ttd_read(fd, msg, sizeof(msg), &pass, &cred) != 0) {
		explicit_bzero(msg, sizeof(msg));
		fprintf(f, "refused: the command did not come whole\n");
		(void)fclose(f);
		return;
	}
	if ((arg = strchr(cmd, ' ')) != NULL)
		*arg++ = '\0';
	memset(&st, 0, sizeof(st));
	tt_status(t, TTD_SESSION, 0, &st);
	if (arg == NULL && strcmp(cmd, "status") == 0)
		ttd_say_status(f, &st);
	else if (arg == NULL && strcmp(cmd, "on") == 0) {
		if (ttd_set(f, t, HELPER_TM_ON, 0, 0) == 0)
			fprintf(f, "ok: time travel on\n");
	} else if (arg == NULL && strcmp(cmd, "off") == 0) {
		/* The switch; its points go at a tick (tt_off_none). */
		if (ttd_set(f, t, HELPER_TM_OFF, 0, 0) == 0)
			fprintf(f, "ok: time travel off, its %u points "
			    "deleted %s\n", st.npoints, ttd_mounted(&st) ?
			    "once its point is unmounted" : !tt_idle(t) ?
			    "once the point or copy running ends" : "now");
	} else if (arg != NULL && strcmp(cmd, "mount") == 0) {
		if (ttd_hour(f, arg, &hour) == 0 &&
		    ttd_set(f, t, HELPER_TM_OPEN, 0, hour) == 0)
			fprintf(f, "ok: mounting it at " SESSION_POINTS_ROOT
			    "/%s\n", arg);
	} else if (arg != NULL && strcmp(cmd, "umount") == 0) {
		if (ttd_hour(f, arg, &hour) == 0 &&
		    ttd_set(f, t, HELPER_TM_CLOSE, 0, hour) == 0)
			fprintf(f, "ok: unmounting " SESSION_POINTS_ROOT
			    "/%s\n", arg);
	} else if (arg != NULL && strcmp(cmd, "back") == 0 &&
	    strcmp(arg, "undo") == 0) {
		if (ttd_back(f, t, 0) == 0)
			fprintf(f, "ok: the next boot boots the root as it was "
			    "before the rollback\n");
	} else if (arg != NULL && strcmp(cmd, "back") == 0) {
		if (ttd_hour(f, arg, &hour) == 0 && ttd_back(f, t, hour) == 0)
			fprintf(f, "ok: the next boot boots the point %s; the "
			    "root now kept as the one before (tt back undo)\n",
			    arg);
	} else if (arg != NULL && strcmp(cmd, "place") == 0) {
		if (ttd_place(f, t, arg, pass, cred) == 0)
			fprintf(f, "ok: making the place at %s; tt status says "
			    "when it is made\n", arg);
	} else if (arg == NULL && strcmp(cmd, "take") == 0) {
		if (ttd_set(f, t, HELPER_TM_TAKE, 0, 0) == 0)
			fprintf(f, "ok: a point is being taken\n");
	} else if (arg == NULL && strcmp(cmd, "delete") == 0) {
		if (st.npoints == 0)
			fprintf(f, "refused: no points to delete\n");
		else if (ttd_set(f, t, HELPER_TM_DELETE, st.npoints, 0) == 0)
			fprintf(f, "ok: %u points deleted\n", st.npoints);
	} else
		fprintf(f, "refused: %s%s%s?\n", cmd, arg != NULL ? " " : "",
		    arg != NULL ? arg : "");
	explicit_bzero(msg, sizeof(msg));	/* a place's passwords */
	(void)fclose(f);
}

/* Each child reaped that is libtt's (its tick finishes it). */
static void
ttd_reap(struct tt *t)
{
	pid_t	pid;
	int	status;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
		(void)tt_reaped(t, pid, status);
}

/*
 * The end: no new point, and one running given TTD_END_MS to end inside
 * runit's stop; then what still runs stopped, the root resumed.
 */
static void
ttd_end(struct tt *t)
{
	uint64_t	by = ttd_now_ms(NULL) + TTD_END_MS;

	tt_ending(t);
	for (;;) {
		ttd_reap(t);
		tt_tick(t);
		if (tt_idle(t) || ttd_now_ms(NULL) >= by)
			break;
		(void)poll(NULL, 0, 200);
	}
	tt_stop(t);
}

int
main(int argc, char *argv[])
{
	struct sigaction	sa;
	struct dmcrypt		dc;
	struct tt_dev		d;
	struct pollfd		pfd;
	struct tt		*t;
	int			s, fd;

	if (argc != 1) {
		fprintf(stderr, "usage: ttd\n");
		return (2);
	}
	if (geteuid() != 0)
		errx(1, "ttd: root's");
	/* The disk key and place passwords: in no page out and no core. */
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
		err(1, "ttd: mlockall");
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
		err(1, "ttd: not dumpable");
	/* No KVM: no copy to a place, ever; the points go on. */
	if ((fd = open("/dev/kvm", O_RDWR | O_CLOEXEC)) >= 0) {
		kvm = 1;
		(void)close(fd);
	} else
		warnx("ttd: no KVM: no copy to a place; points go on");
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = ttd_signal;
	sa.sa_flags = SA_RESTART;
	(void)sigemptyset(&sa.sa_mask);
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0 ||
	    signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "ttd: sigaction");
	/* Off until the record's switch says on (tt on); off holds none. */
	if ((t = tt_new(&ttd_host, 0)) == NULL)
		errx(1, "ttd: no memory for time travel");
	tt_off_none(t);
	if (ttd_root(&dc, &d) != 0 || tt_home_add(t, &d) != 0) {
		explicit_bzero(root_key, sizeof(root_key));
		errx(1, "ttd: the root is not a store's image: no time travel");
	}
	/*
	 * /points, as a dom0 session's: a tmpfs whose mount is read-only, a
	 * point mounted at /points/<hour>.  One a ttd before this one left is
	 * detached, with its points' mounts: this libtt knows none of them,
	 * and reaps their maps (tt_open_reap) once they are gone.
	 */
	while (umount2(SESSION_POINTS_ROOT, MNT_DETACH) == 0)
		warnx("ttd: an earlier ttd's " SESSION_POINTS_ROOT " detached");
	if (errno != EINVAL && errno != ENOENT)
		warn("ttd: " SESSION_POINTS_ROOT " left as it was");
	if (session_points_mount() != 0)
		warn("ttd: " SESSION_POINTS_ROOT ": no point mounts");
	/* The record read and the points found before a client asks. */
	tt_tick(t);
	s = ttd_listen();
	warnx("ttd: up, the root %s", PLAN_STORE_ROOTDEV);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (!quit) {
		if (poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLIN))
			ttd_client(s, t);
		/* Each pass: no SIGCHLD to miss. */
		ttd_reap(t);
		ttd_trim(t);
		tt_tick(t);
	}
	ttd_end(t);
	explicit_bzero(root_key, sizeof(root_key));
	(void)unlink(TTD_SOCKET);
	warnx("ttd: down");
	return (0);
}
