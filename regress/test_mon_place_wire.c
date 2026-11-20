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
 * test_mon_place_wire -- the copy child's work (mon_place.c) against a
 * backup agent of this test's own on a socket pair: a hostile or broken
 * VM, each answer scripted, each command it was sent kept; each job in
 * a child caged as the monitor's copy child is (place_cage), so a call
 * its filter lacks fails the leg.  No root, no KVM.
 *
 *   cage       an openat after place_cage: the child dies of SIGSYS;
 *              a stat of a path too, AT_EMPTY_PATH given; a statx of
 *              an fd, its path NULL, allowed
 *   out        a result as a hostile child sends it, every byte set:
 *              taken, its code failed, each string ended in its field
 *
 *   list-hang  the scrub: the record's copy listed, its manifest's GET
 *              never answered: the job unreachable, never a scrub of
 *              "no copy" nor the record's copy called damaged
 *   list-io    a copy: a listed copy's GET answered IO: unreachable, no
 *              COPY sent on a list it could not read
 *   endless    a copy: COPY answered with a PROGRESS each second, never
 *              its end; the job's end 4 s away: took too long by 6 s,
 *              where each PROGRESS restarting the limit ran on forever
 *   drip       the LIST's reply a byte a second, the message limit 3 s:
 *              unreachable by 6 s, where a limit for each byte took the
 *              whole reply at last
 *
 * Then against the place agent (the guest's place.c on a directory):
 *
 *   place-*    a first copy whole, a delta off the anchor, a scrub, each
 *              caged, each copy its point's bytes
 *   codes      MOUNT refused or absent, COPY full or failing, PUBLISH
 *              finding another writer, the place's lock held by another,
 *              a record's address no place's: each its own code, DONE
 *              sent, nothing copied, the record's anchor kept
 *   world      the world's file: none given, or no magic, none put;
 *              given, w1 and w0 its bytes, opened by the header's home
 *              key; w0's put lost: failed, w1 the new one first; both
 *              rotted, put again
 *   pick       the world's file picked: the newer that opens, by the
 *              header's key or the phrase; a torn one passed over;
 *              another's phrase refused; none there
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libsession/backup_vm.h"
#include "lib/libtt/place.h"
#include "lib/libsession/mon_place.h"
#include "lib/libsession/mon_points.h"
#include "lib/libsession/mon_tm.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <linux/fiemap.h>
#include <linux/fs.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define C1	"c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1"


/* What the agent does with a GET: hang (no answer), or answer code. */
#define GET_HANG	-1
/* The agent's script beside get: LIST empty, COPY endless, LIST dripped. */
#define AG_EMPTY	0x1
#define AG_ENDLESS	0x2
#define AG_DRIP		0x4

static int
readn(int fd, void *p, size_t n)
{
	ssize_t	r;
	size_t	got = 0;

	while (got < n) {
		if ((r = read(fd, (char *)p + got, n - got)) <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return (-1);
		}
		got += (size_t)r;
	}
	return (0);
}

static int
reply(int fd, uint32_t code, uint32_t flags, uint64_t a, const void *p,
    size_t len)
{
	struct backup_hdr	h;
	struct backup_reply	r;

	memset(&h, 0, sizeof(h));
	h.magic = BACKUP_MAGIC;
	h.type = BACKUP_REPLY;
	h.version = BACKUP_VERSION;
	h.len = (uint32_t)(sizeof(r) + len);
	memset(&r, 0, sizeof(r));
	r.code = code;
	r.flags = flags;
	r.a = a;
	r.b = 1ULL << 40;
	return (write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) &&
	    write(fd, &r, sizeof(r)) == (ssize_t)sizeof(r) && (len == 0 ||
	    write(fd, p, len) == (ssize_t)len) ? 0 : -1);
}

/* A PROGRESS, as the agent sends one while a command runs. */
static int
progress(int fd)
{
	struct backup_hdr	h;

	memset(&h, 0, sizeof(h));
	h.magic = BACKUP_MAGIC;
	h.type = BACKUP_PROGRESS;
	h.version = BACKUP_VERSION;
	return (write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) ? 0 : -1);
}

/* len bytes of p one a second. */
static void
trickle(int fd, const void *p, size_t len)
{
	const uint8_t	*b = p;
	size_t		 i;

	for (i = 0; i < len; i++) {
		if (write(fd, b + i, 1) != 1)
			_exit(0);
		(void)sleep(1);
	}
}

/* The LIST's reply one byte a second: its header, its reply, then p. */
static void
drip(int fd, const void *p, size_t len)
{
	struct backup_hdr	h;
	struct backup_reply	r;

	memset(&h, 0, sizeof(h));
	h.magic = BACKUP_MAGIC;
	h.type = BACKUP_REPLY;
	h.version = BACKUP_VERSION;
	h.len = (uint32_t)(sizeof(r) + len);
	memset(&r, 0, sizeof(r));
	r.code = BACKUP_OK;
	trickle(fd, &h, sizeof(h));
	trickle(fd, &r, sizeof(r));
	trickle(fd, p, len);
}

/* The scripted agent's place's header, h0 and h1 both: rec0's. */
static uint8_t	hdr0[KEYS_PLACE_HDR_LEN];

/*
 * The agent: MOUNT answered (every probe flag, a UUID), a READ of h0 or
 * h1 the header hdr0, LIST one copy
 * (C1 and its manifest; none with AG_EMPTY; dripped with AG_DRIP), GET
 * as get says, COPY endless with AG_ENDLESS, DONE answered and the end;
 * any other command answered BAD, or OK with AG_ENDLESS (the copy's way
 * there).  Each command's type written to log.
 */
static void
agent(int fd, int get, int how, int log)
{
	static uint8_t		pl[64 * 1024];
	struct backup_hdr	h;
	char			uuid[BACKUP_UUID_TEXT];
	static const char	names[] = C1 "\0" C1 ".m";
	uint16_t		t;

	for (;;) {
		if (readn(fd, &h, sizeof(h)) != 0 || h.len > sizeof(pl) ||
		    readn(fd, pl, h.len) != 0)
			_exit(0);
		t = h.type;
		(void)write(log, &t, sizeof(t));
		switch (h.type) {
		case BACKUP_MOUNT:
			memset(uuid, 0, sizeof(uuid));
			(void)snprintf(uuid, sizeof(uuid), "1234");
			(void)reply(fd, BACKUP_OK, BACKUP_P_NEED |
			    BACKUP_P_CLONE, 1ULL << 39, uuid, sizeof(uuid));
			break;
		case BACKUP_LIST:
			if (how & AG_DRIP)
				drip(fd, names, sizeof(names));
			else
				(void)reply(fd, BACKUP_OK, 0, 0, names,
				    how & AG_EMPTY ? 0 : sizeof(names));
			break;
		case BACKUP_COPY:
			if (!(how & AG_ENDLESS)) {
				(void)reply(fd, BACKUP_BAD, 0, 0, NULL, 0);
				break;
			}
			for (;;) {
				if (progress(fd) != 0)
					_exit(0);
				(void)sleep(1);
			}
		case BACKUP_READ:
			if (strcmp((char *)pl, "h0") == 0 ||
			    strcmp((char *)pl, "h1") == 0) {
				(void)reply(fd, BACKUP_OK, 0, sizeof(hdr0),
				    hdr0, sizeof(hdr0));
				break;
			}
			(void)reply(fd, how & AG_ENDLESS ? BACKUP_OK :
			    BACKUP_BAD, 0, 0, NULL, 0);
			break;
		case BACKUP_GET:
			if (get == GET_HANG)
				(void)pause();
			(void)reply(fd, (uint32_t)get, 0, 0, NULL, 0);
			break;
		case BACKUP_DONE:
			(void)reply(fd, BACKUP_OK, 0, 0, NULL, 0);
			_exit(0);
		default:
			(void)reply(fd, how & AG_ENDLESS ? BACKUP_OK :
			    BACKUP_BAD, 0, 0, NULL, 0);
		}
	}
}

/*
 * The place agent: the guest's own work in a place (lib/libtt/place.c)
 * on a directory of this test's, the point read from src, each command
 * as swm-tt takes it, the lock taken and the place
 * swept at MOUNT.  A fault answers a command of its type, and name when
 * not "", with its code instead (once, when once); FAULT_FLIP leaves a
 * COPY written and its manifest's .part changed after, a dropped write;
 * FAULT_DROP answers a PUT OK and writes nothing, and FAULT_CACHE a GET
 * with the dropped PUT's bytes: a write the disk lost, its page cache
 * answering for it.
 */
#define FAULT_FLIP	1000
#define FAULT_DROP	1001
#define FAULT_CACHE	1002
#define FAULT_CARRIED	1003	/* a COPY's data .part, byte 0 changed after */
#define FAULTS_MAX	4
struct fault {
	uint16_t	 type;
	const char	*name;
	uint32_t	 code;
	int		 once;
};

/* A command's name, as its payload holds it; "" for one with none. */
static const char *
pl_name(uint16_t type, const uint8_t *pl, uint32_t len)
{
	size_t	at = type == BACKUP_GET || type == BACKUP_PUT ||
		    type == BACKUP_UNLINK || type == BACKUP_COPY ||
		    type == BACKUP_READ || type == BACKUP_PUBLISH ? 0 : len;

	if (at + BACKUP_NAME_MAX > len ||
	    memchr(pl + at, '\0', BACKUP_NAME_MAX) == NULL)
		return ("");
	return ((const char *)pl + at);
}

static struct fault *
fault_of(struct fault *f, uint16_t type, const char *name)
{
	int	i;

	for (i = 0; i < FAULTS_MAX; i++)
		if (f[i].type == type && (f[i].name == NULL ||
		    f[i].name[0] == '\0' || strcmp(f[i].name, name) == 0))
			return (&f[i]);
	return (NULL);
}

/* A COPY's data .part, its first byte changed. */
static void
flip_data(int dfd, const char *name, const char *part)
{
	char	n[BACKUP_NAME_MAX + BACKUP_PART_LEN + 16];
	uint8_t	b;
	int	fd;

	(void)snprintf(n, sizeof(n), "%s.%s.part", name, part);
	if ((fd = openat(dfd, n, O_RDWR)) < 0)
		return;
	if (pread(fd, &b, 1, 0) == 1) {
		b ^= 0xff;
		(void)pwrite(fd, &b, 1, 0);
	}
	(void)fsync(fd);
	(void)close(fd);
}

/* A COPY's manifest .part, its last byte changed: a write the disk lost. */
static void
flip_man(int dfd, const char *name, const char *part)
{
	char	mp[BACKUP_NAME_MAX + BACKUP_PART_LEN + sizeof(".m.part")];
	uint8_t	b;
	off_t	end;
	int	fd;

	(void)snprintf(mp, sizeof(mp), "%s.%s.m.part", name, part);
	if ((fd = openat(dfd, mp, O_RDWR)) < 0)
		return;
	if ((end = lseek(fd, 0, SEEK_END)) > 0 &&
	    pread(fd, &b, 1, end - 1) == 1) {
		b ^= 0x5a;
		(void)pwrite(fd, &b, 1, end - 1);
		(void)fsync(fd);
	}
	(void)close(fd);
}

static void
pagent_cmd(int fd, int dfd, int src, int *lock, uint16_t type, uint8_t *pl,
    uint32_t len, uint8_t *buf, int flip)
{
	struct backup_copy	c;
	struct backup_read	rd;
	struct backup_publish	pb;
	char			uuid[BACKUP_UUID_TEXT], part[BACKUP_PART_LEN];
	uint64_t		room, size, written = 0;
	uint32_t		i, got32 = 0, probe;
	size_t			got = 0;
	unsigned		code;

	switch (type) {
	case BACKUP_MOUNT:
		probe = place_probe(dfd);
		memset(uuid, 0, sizeof(uuid));
		(void)snprintf(uuid, sizeof(uuid), "1234");
		if ((*lock = place_lock(dfd)) < 0) {
			(void)reply(fd, BACKUP_LOCKED, probe, 0, NULL, 0);
			break;
		}
		place_sweep(dfd);
		code = place_room(dfd, &room, &size);
		(void)reply(fd, code, probe, room, uuid, sizeof(uuid));
		break;
	case BACKUP_GET:
		code = place_get(dfd, (char *)pl, buf, BACKUP_PAYLOAD_MAX -
		    sizeof(struct backup_reply), &got);
		(void)reply(fd, code, 0, got, buf, code == BACKUP_OK ? got : 0);
		break;
	case BACKUP_PUT:
		(void)reply(fd, place_put(dfd, (char *)pl, pl + BACKUP_NAME_MAX,
		    len - BACKUP_NAME_MAX), 0, 0, NULL, 0);
		break;
	case BACKUP_LIST:
		code = place_list(dfd, (char *)buf, BACKUP_PAYLOAD_MAX -
		    sizeof(struct backup_reply), &got);
		(void)reply(fd, code, 0, got, buf, code == BACKUP_OK ? got : 0);
		break;
	case BACKUP_UNLINK:
		for (i = 0; i + BACKUP_NAME_MAX <= len; i += BACKUP_NAME_MAX)
			(void)place_unlink(dfd, (char *)pl + i);
		(void)reply(fd, BACKUP_OK, 0, 0, NULL, 0);
		break;
	case BACKUP_COPY:
		memcpy(&c, pl, sizeof(c));
		code = place_write(dfd, src, &c, (const void *)(pl + sizeof(c)),
		    pl + sizeof(c) + (size_t)c.nranges *
		    sizeof(struct backup_range), part, &written);
		if (code == BACKUP_OK && flip == 1)
			flip_man(dfd, c.name, part);
		if (code == BACKUP_OK && flip == 2)
			flip_data(dfd, c.name, part);
		(void)reply(fd, code, 0, written, part, code == BACKUP_OK ?
		    sizeof(part) : 0);
		break;
	case BACKUP_READ:
		memcpy(&rd, pl, sizeof(rd));
		code = place_read(dfd, rd.name, rd.off, rd.len,
		    (rd.flags & BACKUP_READ_DIRECT) != 0, buf, &got32);
		(void)reply(fd, code, 0, got32, buf, code == BACKUP_OK ?
		    got32 : 0);
		break;
	case BACKUP_PUBLISH:
		memcpy(&pb, pl, sizeof(pb));
		(void)reply(fd, place_publish(dfd, pb.name, pb.part, 0), 0, 0,
		    NULL, 0);
		break;
	default:
		(void)reply(fd, BACKUP_BAD, 0, 0, NULL, 0);
	}
}

static void
pagent(int fd, int dfd, int src, struct fault *f, int log)
{
	/* What a dropped PUT kept: a header, or a world's file. */
	static uint8_t		 cache[KEYS_WORLD_LEN];
	struct backup_hdr	 h;
	struct fault		*hit;
	uint8_t			*pl, *buf;
	size_t			 clen = 0;
	uint16_t		 t;
	int			 lock = -1, flip;

	if ((pl = malloc(BACKUP_PAYLOAD_MAX)) == NULL ||
	    posix_memalign((void **)&buf, 4096, BACKUP_PAYLOAD_MAX) != 0)
		_exit(0);
	for (;;) {
		if (readn(fd, &h, sizeof(h)) != 0 ||
		    h.len > BACKUP_PAYLOAD_MAX || readn(fd, pl, h.len) != 0)
			_exit(0);
		t = h.type;
		(void)write(log, &t, sizeof(t));
		if (h.type == BACKUP_DONE) {
			(void)reply(fd, BACKUP_OK, 0, 0, NULL, 0);
			_exit(0);
		}
		flip = 0;
		if ((hit = fault_of(f, h.type, pl_name(h.type, pl,
		    h.len))) != NULL) {
			if (hit->once)
				hit->type = 0;
			if (hit->code == FAULT_DROP &&
			    h.len - BACKUP_NAME_MAX <= sizeof(cache)) {
				clen = h.len - BACKUP_NAME_MAX;
				memcpy(cache, pl + BACKUP_NAME_MAX, clen);
				(void)reply(fd, BACKUP_OK, 0, 0, NULL, 0);
				continue;
			}
			if (hit->code == FAULT_CACHE) {
				(void)reply(fd, BACKUP_OK, 0, clen, cache,
				    clen);
				continue;
			}
			if (hit->code != FAULT_FLIP &&
			    hit->code != FAULT_CARRIED) {
				(void)reply(fd, hit->code, 0, 0, NULL, 0);
				continue;
			}
			flip = hit->code == FAULT_FLIP ? 1 : 2;
		}
		pagent_cmd(fd, dfd, src, &lock, h.type, pl, h.len, buf, flip);
	}
}

/*
 * One job: the agent (the place agent on dfd when it is not -1, else the
 * scripted one, get and how), and the job in a child caged as the
 * monitor's copy child is (place_cage), its result in o.  Its code
 * (JOB_CAGED: its filter killed it; -100 the rig), and in sent[] the
 * commands the agent was given, nsent of them.
 */
static int	sent_has(const uint16_t *, size_t, uint16_t);

#define JOB_CAGED	-200
struct rig {
	int		 get, how;
	int		 dfd;
	struct fault	 f[FAULTS_MAX];
	int		 vm_ms, by_s;
	struct place_job j;
	struct place_out o;
	uint16_t	 sent[64];
	size_t		 nsent;
};

/* The record a rig's job starts from: the place usb:1234/, C1 newest. */
static struct keys_place_rec	rec0;

static void
rig_init(struct rig *r, int mode, int pfd)
{
	memset(r, 0, sizeof(*r));
	r->dfd = -1;
	r->vm_ms = 500;
	r->by_s = 60;		/* every job has an end; 0 is refused */
	r->j.mode = mode;
	r->j.rec = rec0;
	r->j.point_fd = pfd;
	(void)snprintf(r->j.hour, sizeof(r->j.hour), "20261025T09Z");
	r->j.anchor_fd = -1;
	r->j.keys_fd = -1;
	r->j.now = 1792900800 + 3600 + 60;
}

static int
run_job(struct rig *r)
{
	struct timespec		ts;
	struct backup_vm	vm;
	int			sv[2], lg[2], rs[2], st, src, code = -100;
	ssize_t			n;
	pid_t			pid, jp;

	memset(&r->o, 0, sizeof(r->o));
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    pipe(lg) != 0)
		return (-100);
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		(void)close(lg[0]);
		if (r->dfd < 0)
			agent(sv[1], r->get, r->how, lg[1]);
		/* The point its own open file, as the VM's disk is. */
		src = -1;
		if (r->j.point_fd >= 0) {
			char	pp[64];

			(void)snprintf(pp, sizeof(pp), "/proc/self/fd/%d",
			    r->j.point_fd);
			src = open(pp, O_RDONLY | O_CLOEXEC);
		}
		pagent(sv[1], r->dfd, src, r->f, lg[1]);
	}
	(void)close(sv[1]);
	(void)close(lg[1]);
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	if (r->by_s > 0)
		r->j.by_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec /
		    1000000 + (uint64_t)r->by_s * 1000;
	if (pipe(rs) != 0)
		return (-100);
	if ((jp = fork()) == 0) {
		(void)close(rs[0]);
		if (place_cage() != 0 || backup_vm_attach(&vm, sv[0]) != 0)
			_exit(1);
		vm.ms = r->vm_ms;
		(void)place_run(&vm, &r->j, &r->o);
		backup_vm_kill(&vm);
		_exit(write(rs[1], &r->o, sizeof(r->o)) ==
		    (ssize_t)sizeof(r->o) ? 0 : 1);
	}
	(void)close(rs[1]);
	(void)close(sv[0]);
	if (read(rs[0], &r->o, sizeof(r->o)) == (ssize_t)sizeof(r->o))
		code = r->o.code;
	(void)close(rs[0]);
	if (jp > 0 && waitpid(jp, &st, 0) == jp && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGSYS)
		code = JOB_CAGED;
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
	r->nsent = 0;
	while ((n = read(lg[0], &r->sent[r->nsent], sizeof(r->sent[0]))) ==
	    (ssize_t)sizeof(r->sent[0]) && r->nsent < 63)
		r->nsent++;
	(void)close(lg[0]);
	return (code);
}

/*
 * A stat in a caged child: of "/" with AT_EMPTY_PATH, or with fd of
 * /proc/self/exe and a NULL path.  Its signal, or 0 when it exited 0.
 */
static int
caged_stat(long nr, int fd_only)
{
	struct statx	sx;
	struct stat	sb;
	pid_t		pid;
	int		fd, st;

	if ((pid = fork()) == 0) {
		if ((fd = open("/proc/self/exe", O_RDONLY)) < 0 ||
		    place_cage() != 0)
			_exit(2);
		if (nr == SYS_statx)
			(void)syscall(nr, fd_only ? fd : AT_FDCWD, fd_only ?
			    NULL : "/", AT_EMPTY_PATH, STATX_INO, &sx);
		else
			(void)syscall(nr, AT_FDCWD, "/", &sb, AT_EMPTY_PATH);
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		return (-1);
	return (WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
}

/* The cage itself: an open after it, and the child dies of SIGSYS. */
static void
cage_test(void)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == 0) {
		if (place_cage() != 0)
			_exit(2);
		(void)openat(AT_FDCWD, "/", O_RDONLY | O_DIRECTORY);
		_exit(0);
	}
	tally_check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGSYS, "cage: an openat in the copy child's "
	    "filter kills it (SIGSYS)");

	/* FIEMAP as musl's ioctl(int, int) passes it: sign-extended. */
	if ((pid = fork()) == 0) {
		struct fiemap	fm;
		int		fd;

		if ((fd = open("/proc/self/exe", O_RDONLY)) < 0 ||
		    place_cage() != 0)
			_exit(2);
		memset(&fm, 0, sizeof(fm));
		fm.fm_length = 4096;
		(void)syscall(SYS_ioctl, fd, (long)(int)FS_IOC_FIEMAP, &fm);
		(void)syscall(SYS_ioctl, fd, (unsigned long)FS_IOC_FIEMAP,
		    &fm);
		_exit(0);
	}
	tally_check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "cage: FIEMAP, its request sign-extended "
	    "as musl passes it or not as glibc: allowed");

	/* A stat by fd alone: AT_EMPTY_PATH with a path resolves it. */
	tally_check(caged_stat(SYS_statx, 0) == SIGSYS &&
	    caged_stat(SYS_newfstatat,
	    0) == SIGSYS, "cage: statx and newfstatat of a path, AT_EMPTY_PATH "
	    "given: killed (SIGSYS)");
	tally_check(caged_stat(SYS_statx, 1) == 0,
	    "cage: statx of an fd, its path "
	    "NULL: allowed");
}

static int
sent_has(const uint16_t *sent, size_t n, uint16_t t)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (sent[i] == t)
			return (1);
	return (0);
}

/*
 * The place agent's place: a directory, its headers written as a place
 * init writes them, a home beside it whose points are its clones, and the
 * record (prec) each job starts from and is merged into after.
 */
#define T0		1792900800	/* 2026-10-25T08Z */
#define HOME_SIZE	(4 << 20)
static char			 top[] = "/var/tmp/test_mon_place_wire.XXXXXX";
static int			 pdfd = -1, sdfd = -1, hfd = -1;
static struct keys_place_rec	 prec;
static uint8_t			 phdr[KEYS_PLACE_HDR_LEN];

static void
hour(int k, char out[16])
{
	memset(out, 0, 16);
	(void)points_hour(T0 + (time_t)k * 3600, out);
}

static int
file_put(int dfd, const char *name, const void *p, size_t len)
{
	int	fd, rv;

	(void)unlinkat(dfd, name, 0);
	if ((fd = openat(dfd, name, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0)
		return (-1);
	rv = write(fd, p, len) == (ssize_t)len ? 0 : -1;
	(void)close(fd);
	return (rv);
}

/* len bytes of p written into name in dfd at off. */
static int
write_at(int dfd, const char *name, const void *p, size_t len, off_t off)
{
	int	fd, rv;

	if ((fd = openat(dfd, name, O_WRONLY)) < 0)
		return (-1);
	rv = pwrite(fd, p, len, off) == (ssize_t)len ? 0 : -1;
	(void)close(fd);
	return (rv);
}

/* name's bytes in dfd, at most max; its length, or -1. */
static ssize_t
file_get(int dfd, const char *name, void *p, size_t max)
{
	ssize_t	n;
	int	fd;

	if ((fd = openat(dfd, name, O_RDONLY)) < 0)
		return (-1);
	n = read(fd, p, max);
	(void)close(fd);
	return (n);
}

static int
place_setup(void)
{
	uint8_t	hk[KEYS_HOME_KEY_LEN], b[4096];
	int	i;

	if (mkdtemp(top) == NULL || (sdfd = open(top, O_RDONLY |
	    O_DIRECTORY)) < 0 || mkdirat(sdfd, "place", 0700) != 0 ||
	    (pdfd = openat(sdfd, "place", O_RDONLY | O_DIRECTORY)) < 0 ||
	    (hfd = openat(sdfd, "home", O_RDWR | O_CREAT | O_EXCL, 0600)) < 0 ||
	    ftruncate(hfd, HOME_SIZE) != 0)
		return (-1);
	/* Data in the first and third chunks, holes between. */
	memset(b, 'h', sizeof(b));
	for (i = 0; i < 8; i++)
		if (pwrite(hfd, b, sizeof(b), (off_t)i * 65536) != sizeof(b) ||
		    pwrite(hfd, b, sizeof(b), (2 << 20) + (off_t)i * 8192) !=
		    sizeof(b))
			return (-1);
	memset(&prec, 0, sizeof(prec));
	memset(hk, 0x42, sizeof(hk));
	prec.kind = KEYS_PLACE_USB;
	(void)snprintf(prec.addr, sizeof(prec.addr), "usb:1234/");
	if (keys_place_new(&prec.place, hk, "home") != 0 ||
	    keys_place_header(&prec.place, "pw", phdr, sizeof(phdr)) !=
	    sizeof(phdr) || file_put(pdfd, "h0", phdr, sizeof(phdr)) != 0 ||
	    file_put(pdfd, "h1", phdr, sizeof(phdr)) != 0)
		return (-1);
	memcpy(prec.hdr, phdr, sizeof(prec.hdr));
	return (0);
}

/* tm_place_begin's write and launch: the store is prec, the job r's. */
static int
pjob_write(void *arg, const struct keys_place_rec *r)
{
	(void)arg;
	(void)r;
	return (0);
}

static int
pjob_launch(void *arg, const struct keys_place_rec *j)
{
	(void)arg;
	(void)j;
	return (0);
}

/* The home cloned to point.<k> beside it, open read-only. */
static int
point(int k)
{
	char	n[32];
	int	fd, ok;

	(void)snprintf(n, sizeof(n), "point.%d", k);
	(void)unlinkat(sdfd, n, 0);
	if ((fd = openat(sdfd, n, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0)
		return (-1);
	ok = ioctl(fd, FICLONE, hfd) == 0;
	(void)close(fd);
	return (ok ? openat(sdfd, n, O_RDONLY | O_CLOEXEC) : -1);
}

/*
 * A job at hour k on the place, the record prec as it is, the job's copy
 * of it as the monitor's (tm_place_begin: no place master): a copy's of
 * the home's point now, its anchor moved after as the monitor's anchor
 * child moves it; the result merged into prec.  The rig's faults as set.
 */
static int
pjob(struct rig *r, int mode, int k)
{
	struct tm_merged	m;
	uint32_t		was;
	int			pfd = -1, rc;

	if (mode == PLACE_JOB_COPY && (pfd = point(k)) < 0)
		return (-100);
	r->dfd = pdfd;
	r->vm_ms = 30000;	/* the place's fsyncs on a busy disk */
	r->j.mode = mode;
	if (tm_place_begin(&prec, &r->j.rec, mode, &was, pjob_write,
	    pjob_launch, NULL) != 0) {
		if (pfd >= 0)
			(void)close(pfd);
		return (-100);
	}
	r->j.point_fd = pfd;
	hour(k, r->j.hour);
	r->j.now = T0 + (time_t)k * 3600 + 60;
	r->j.anchor_fd = mode == PLACE_JOB_COPY ? openat(sdfd, "anchor",
	    O_RDONLY | O_CLOEXEC) : -1;
	rc = run_job(r);
	if (rc == PLACE_COPIED && mode == PLACE_JOB_COPY) {
		place_anchor_end(&r->o, place_anchor_move(sdfd, "anchor", pfd,
		    &r->o.anchor) == 0);
		rc = r->o.code;
	}
	if (rc >= 0)
		tm_place_merge(&prec, &r->o, mode, was, 0, r->j.now, &m);
	if (r->j.anchor_fd >= 0)
		(void)close(r->j.anchor_fd);
	if (pfd >= 0)
		(void)close(pfd);
	printf("    the job: %s: %s\n", rc >= 0 ? place_code_name(rc) :
	    "the rig", r->o.why);
	return (rc);
}

/* A copy job whose COPY holds max ranges (runs_max). */
static int
pjob_max(struct rig *r, int k, size_t max)
{
	r->j.runs_max = max;
	return (pjob(r, PLACE_JOB_COPY, k));
}

/* The place's copy of hour k is the home's point of hour k, byte for byte. */
static int
copy_is(int k)
{
	static uint8_t	a[HOME_SIZE + 1], b[HOME_SIZE + 1];
	char		h[16], name[KEYS_COPY_NAME_LEN + 1], pn[32];

	hour(k, h);
	(void)snprintf(pn, sizeof(pn), "point.%d", k);
	return (keys_copy_name(prec.place.names, h, name) == 0 &&
	    file_get(pdfd, name, a, sizeof(a)) == HOME_SIZE &&
	    file_get(sdfd, pn, b, sizeof(b)) == HOME_SIZE &&
	    memcmp(a, b, HOME_SIZE) == 0);
}

/* A job's end with nothing written: no copy, DONE sent, the anchor kept. */
static int
nothing(const struct rig *r)
{
	static const struct keys_place_anchor	none;

	return (!r->o.clean && memcmp(&r->o.anchor, &none,
	    sizeof(none)) == 0 && sent_has(r->sent, r->nsent, BACKUP_DONE));
}

/*
 * Each code a job ends with that no other row gives: a MOUNT refused,
 * absent, or locked by another (the lock held here); a COPY full or
 * failing; a PUBLISH that finds another writer; a record whose address
 * is no place's.
 */
static void
code_rows(void)
{
	static const struct {
		uint16_t	 type;
		uint32_t	 code;
		int		 want;
		const char	*what;
	} row[] = {
		{ BACKUP_MOUNT, BACKUP_REFUSED, PLACE_REFUSED,
		    "codes: MOUNT refused (the probe): refused" },
		{ BACKUP_MOUNT, BACKUP_ABSENT, PLACE_ABSENT,
		    "codes: MOUNT absent: absent" },
		{ BACKUP_COPY, BACKUP_FULL, PLACE_FULL,
		    "codes: COPY full: full" },
		{ BACKUP_COPY, BACKUP_IO, PLACE_FAILED,
		    "codes: COPY failing: failed" },
		{ BACKUP_PUBLISH, BACKUP_OTHER, PLACE_WRITER,
		    "codes: PUBLISH finds another writer: another writer" },
	};
	struct keys_place_anchor	was = prec.anchor;
	struct rig			r;
	size_t				i;
	int				rc, lk, k = 10;

	for (i = 0; i < sizeof(row) / sizeof(row[0]); i++, k++) {
		rig_init(&r, PLACE_JOB_COPY, -1);
		r.f[0].type = row[i].type;
		r.f[0].code = row[i].code;
		rc = pjob(&r, PLACE_JOB_COPY, k);
		tally_check(rc == row[i].want && nothing(&r) &&
		    (row[i].type != BACKUP_MOUNT || r.nsent == 2) &&
		    memcmp(&prec.anchor, &was, sizeof(was)) == 0, "%s", row[i].what);
	}
	if ((lk = place_lock(pdfd)) < 0) {
		tally_check(0, "codes: the place's lock held here");
		return;
	}
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	(void)close(lk);
	tally_check(rc == PLACE_LOCKED && nothing(&r) && r.nsent == 2,
	    "codes: the place's lock another's: locked, MOUNT and DONE alone");

	rig_init(&r, PLACE_JOB_COPY, -1);
	(void)snprintf(prec.addr, sizeof(prec.addr), "usb:no-slash");
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	(void)snprintf(prec.addr, sizeof(prec.addr), "usb:1234/");
	tally_check(rc == PLACE_FAILED && nothing(&r) && r.nsent == 1 &&
	    strstr(r.o.why, "address") != NULL, "codes: a record's address "
	    "no place's: failed, no MOUNT sent");
}

/* A byte of the place's copy of hour k changed, at off: rot. */
static int
rot(int k, off_t off)
{
	char	h[16], name[KEYS_COPY_NAME_LEN + 1];
	uint8_t	b;
	int	fd, rv = -1;

	hour(k, h);
	if (keys_copy_name(prec.place.names, h, name) != 0 ||
	    (fd = openat(pdfd, name, O_RDWR)) < 0)
		return (-1);
	if (pread(fd, &b, 1, off) == 1) {
		b ^= 0x80;
		rv = pwrite(fd, &b, 1, off) == 1 && fsync(fd) == 0 ? 0 : -1;
	}
	(void)close(fd);
	return (rv);
}

/*
 * The record's copy as the scrub and a copy's base read it (base_check):
 * rotted, the scrub names its chunk and hour; the next copy whole; that
 * one rotted and the record unclean, the copy after reads it first and
 * is whole; its manifest gone, the scrub says gone.
 */
static void
base_rows(void)
{
	struct rig	r;
	char		h[16], h1[16], name[KEYS_COPY_NAME_LEN + 3];
	int		rc;

	/* A READ the place fails (an NFS timeout): no verdict, kept. */
	hour(2, h);
	(void)keys_copy_name(prec.place.names, h, name);
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	r.f[0].type = BACKUP_READ;
	r.f[0].name = name;
	r.f[0].code = BACKUP_IO;
	r.f[0].once = 1;
	rc = pjob(&r, PLACE_JOB_SCRUB, 19);
	tally_check(rc == PLACE_UNREACHABLE && r.o.bad[0] == '\0' &&
	    strcmp(prec.anchor.hour, h) == 0, "base: a READ of the record's "
	    "copy failing with an I/O error: unreachable, no copy called "
	    "damaged, the anchor kept");
	prec.flags |= KEYS_PLACE_UNCLEAN;
	rig_init(&r, PLACE_JOB_COPY, -1);
	r.f[0] = (struct fault){ BACKUP_READ, name, BACKUP_IO, 1 };
	rc = pjob(&r, PLACE_JOB_COPY, 19);
	prec.flags &= ~KEYS_PLACE_UNCLEAN;
	tally_check(rc == PLACE_UNREACHABLE && r.o.bad[0] == '\0' &&
	    !sent_has(r.sent, r.nsent, BACKUP_COPY) &&
	    strcmp(prec.anchor.hour, h) == 0, "base: unclean, its base's "
	    "READ failing: unreachable, no whole copy for it");

	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = rot(2, 4096 + 7) == 0 ? pjob(&r, PLACE_JOB_SCRUB, 20) : -100;
	tally_check(rc == PLACE_DAMAGED && strcmp(r.o.bad, h) == 0 &&
	    strstr(r.o.why, "chunk 0") != NULL && prec.anchor.copy[0] == '\0',
	    "base: the record's copy rotted: the scrub damaged, its chunk and "
	    "hour named, the anchor dropped");
	/* Copy 1 has the same chunk 0 (the delta wrote at 3 MiB): named. */
	hour(1, h1);
	tally_check(rc == PLACE_DAMAGED && strstr(r.o.why,
	    "the same chunk in 1 more") != NULL && strstr(r.o.why, h1) != NULL,
	    "shared: the scrub names the other copy with the bad chunk's "
	    "hash at its index");
	hour(2, h);
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, 21);
	tally_check(rc == PLACE_COPIED && r.o.whole && copy_is(21),
	    "base: the copy after, whole");

	hour(21, h);
	prec.flags |= KEYS_PLACE_UNCLEAN;
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = rot(21, (2 << 20) + 9) == 0 ? pjob(&r, PLACE_JOB_COPY, 22) :
	    -100;
	tally_check(rc == PLACE_COPIED && r.o.whole && strcmp(r.o.bad,
	    h) == 0 &&
	    strstr(r.o.why, "the last copy is damaged") != NULL &&
	    copy_is(22), "base: the record unclean, its copy rotted: read "
	    "back first, the copy whole");

	hour(22, h);
	(void)keys_copy_name(prec.place.names, h, name);
	(void)strlcat(name, ".m", sizeof(name));
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = unlinkat(pdfd, name, 0) == 0 ? pjob(&r, PLACE_JOB_SCRUB, 23) :
	    -100;
	tally_check(rc == PLACE_DAMAGED && strstr(r.o.why,
	    "gone from the place") !=
	    NULL, "base: the record's copy's manifest gone: the scrub says "
	    "gone");
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, 24);
	tally_check(rc == PLACE_COPIED && r.o.whole && copy_is(24),
	    "base: the copy after, whole");
}

/* h0 and h1 on the place are want's bytes. */
static int
hdrs_are(const uint8_t *want)
{
	uint8_t	h[KEYS_PLACE_HDR_LEN + 1];

	return (file_get(pdfd, "h0", h, sizeof(h)) == KEYS_PLACE_HDR_LEN &&
	    memcmp(h, want, KEYS_PLACE_HDR_LEN) == 0 &&
	    file_get(pdfd, "h1", h, sizeof(h)) == KEYS_PLACE_HDR_LEN &&
	    memcmp(h, want, KEYS_PLACE_HDR_LEN) == 0);
}

/*
 * The place's newest copy restores through h0 and h1 alone, as rescue's
 * place list and open do: each opens under the password "pw" to the
 * place's keys and the home's key, and copy k's manifest opens under it.
 */
static int
restores(int k)
{
	static uint8_t		h[KEYS_PLACE_HDR_LEN + 1], m[1 << 20];
	struct keys_place	p;
	char			hr[16], name[KEYS_COPY_NAME_LEN + 1];
	char			mn[sizeof(name) + 2];
	uint8_t			*pt;
	size_t			ptlen;
	ssize_t			n;
	int			i, ok = 1;

	hour(k, hr);
	for (i = 0; i < 2 && ok; i++) {
		ok = file_get(pdfd, i == 0 ? "h0" : "h1", h, sizeof(h)) ==
		    KEYS_PLACE_HDR_LEN && keys_place_open(h, KEYS_PLACE_HDR_LEN,
		    "pw", NULL, &p) == 0 && memcmp(p.manifest,
		    prec.place.manifest, sizeof(p.manifest)) == 0 &&
		    memcmp(p.home, prec.place.home, sizeof(p.home)) == 0 &&
		    keys_copy_name(p.names, hr, name) == 0;
		(void)snprintf(mn, sizeof(mn), "%s.m", name);
		ok = ok && (n = file_get(pdfd, mn, m, sizeof(m))) > 0 &&
		    keys_blob_open(p.manifest, name, m, (size_t)n, &pt,
		    &ptlen) == 0;
	}
	explicit_bzero(&p, sizeof(p));
	return (ok);
}

/*
 * The world's file (doc/design-points-later.md, F) at each job, sealed
 * as the monitor seals it: none given, or bytes with no magic, none put;
 * given, w1 and w0 its bytes, opened by the header's home key to the
 * master and the record; w0's put lost: the job failed, w1 already the
 * new file, w0 the old (w1 first); both rotted, the next job's put both.
 */
static int
world_seal(const struct keys_place_rec *rec, const uint8_t *m, uint64_t gen,
    uint8_t *out)
{
	static struct keys_world_state	s;
	static uint8_t			pt[KEYS_WORLD_PT_LEN];
	size_t				n;
	int				ok;

	memset(&s, 0, sizeof(s));
	memset(pt, 0, sizeof(pt));
	s.rec = *rec;
	memcpy(s.conf, "points = on\n", 12);
	s.conflen = 12;
	memcpy(s.host, "alpha", 5);
	s.hostlen = 5;
	ok = (n = keys_world_state_build(&s, pt + KEYS_WORLD_BODY_HDR,
	    KEYS_WORLD_BODY_LEN)) != 0 && keys_world_seal(m, rec->place.home,
	    gen, pt, n, out, KEYS_WORLD_LEN) == KEYS_WORLD_LEN;
	explicit_bzero(&s, sizeof(s));
	explicit_bzero(pt, sizeof(pt));
	return (ok);
}

/*
 * A place directory's world files picked (place_world_pick), no VM, on a
 * record of their own: the newer that opens, in w1 or in w0, by the
 * header's key; a phrase its own master's alone; another's refused; one
 * that opens to no world's state, or torn, passed over; none there.  And
 * fetched (place_world_fetch) over the bus from the place agent, byte for
 * byte.
 */
static void
pick_rows(void)
{
	static struct place_world_seen	ws, fs;
	static struct keys_world_state	st;
	static struct keys_place_rec	rec;
	static uint8_t			body[KEYS_WORLD_BODY_LEN];
	static uint8_t			pt[KEYS_WORLD_PT_LEN];
	static struct fault		nf[FAULTS_MAX];
	static const uint8_t		zero[KEYS_MASTER_LEN];
	struct backup_vm		vm;
	uint8_t				hk[KEYS_HOME_KEY_LEN];
	uint8_t				m[KEYS_MASTER_LEN], m2[KEYS_MASTER_LEN];
	uint8_t				m3[KEYS_MASTER_LEN];
	uint8_t				got[KEYS_MASTER_LEN];
	uint8_t				pk[KEYS_PHRASE_KEY_LEN];
	uint8_t				pk3[KEYS_PHRASE_KEY_LEN];
	pid_t				pid;
	int				sv[2], nul, st_;

	memset(hk, 0x5c, sizeof(hk));
	memset(&rec, 0, sizeof(rec));
	rec.kind = KEYS_PLACE_USB;
	(void)snprintf(rec.addr, sizeof(rec.addr), "usb:1234/pick");
	(void)keys_place_new(&rec.place, hk, "pick");
	(void)keys_place_header(&rec.place, "pw", rec.hdr, sizeof(rec.hdr));
	memset(m, 0x44, sizeof(m));
	memset(m2, 0x45, sizeof(m2));
	memset(m3, 0x46, sizeof(m3));
	keys_phrase_key(m, pk);
	keys_phrase_key(m3, pk3);
	memset(&ws, 0, sizeof(ws));
	ws.there[0] = ws.there[1] = 1;
	ws.len[0] = ws.len[1] = KEYS_WORLD_LEN;
	/* w0 m's at 7, w1 m2's at 9, both under the header's key. */
	tally_check(world_seal(&rec, m, 7, ws.w[0]) && world_seal(&rec, m2, 9,
	    ws.w[1]) && place_world_pick(&ws, hk, NULL, got, &st, body) ==
	    1 && memcmp(got, m2, sizeof(m2)) == 0 && st.hostlen == 5,
	    "pick: the header's key opens both, the newer, w1, taken");
	tally_check(world_seal(&rec, m3, 11, ws.w[0]) &&
	    place_world_pick(&ws, hk, NULL, got, &st, body) == 1 &&
	    memcmp(got, m3, sizeof(m3)) == 0, "pick: the newer in w0 taken");
	(void)world_seal(&rec, m, 7, ws.w[0]);
	tally_check(place_world_pick(&ws, NULL, pk, got, &st, body) == 1 &&
	    memcmp(got, m, sizeof(m)) == 0, "pick: a phrase opens its own "
	    "master's alone");
	tally_check(place_world_pick(&ws, NULL, pk3, got, &st, body) == -1 &&
	    memcmp(got, zero, sizeof(got)) == 0, "pick: another world's "
	    "phrase: there, none opens, no master given");
	/* w1, the newer, opens to no world's state: w0 taken. */
	memset(pt, 0, sizeof(pt));
	memset(pt + KEYS_WORLD_BODY_HDR, 0x77, 100);
	tally_check(keys_world_seal(m2, hk, 9, pt, 100, ws.w[1],
	    KEYS_WORLD_LEN) == KEYS_WORLD_LEN && place_world_pick(&ws, hk,
	    NULL, got, &st, body) == 1 && memcmp(got, m, sizeof(m)) == 0,
	    "pick: the newer no world's state, the older taken");
	(void)world_seal(&rec, m2, 9, ws.w[1]);
	/* w1, the newer, torn: w0 taken. */
	ws.len[1] = 0;
	tally_check(place_world_pick(&ws, hk, NULL, got, &st, body) == 1 &&
	    memcmp(got, m, sizeof(m)) == 0, "pick: the newer torn, the older "
	    "taken");
	memset(&fs, 0, sizeof(fs));
	tally_check(place_world_pick(&fs, NULL, pk, got, &st, body) == 0,
	    "pick: none there");
	/* w0 another release's, w1 torn: -2, said so. */
	ws.w[0][8] ^= 2;
	tally_check(place_world_pick(&ws, hk, NULL, got, &st, body) == -2 &&
	    memcmp(got, zero, sizeof(got)) == 0, "pick: another release's "
	    "file, none other opens: -2, no master given");
	ws.w[0][8] ^= 2;

	/* Fetched as a job would, over the bus from the place agent. */
	ws.len[1] = KEYS_WORLD_LEN;
	(void)unlinkat(pdfd, "w0", 0);
	(void)unlinkat(pdfd, "w1", 0);
	if (file_put(pdfd, "w0", ws.w[0], KEYS_WORLD_LEN) != 0 ||
	    file_put(pdfd, "w1", ws.w[1], KEYS_WORLD_LEN) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    (nul = open("/dev/null", O_WRONLY | O_CLOEXEC)) < 0) {
		tally_check(0, "pick: the agent's rig");
		return;
	}
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		pagent(sv[1], pdfd, -1, nf, nul);
		_exit(0);
	}
	(void)close(sv[1]);
	(void)close(nul);
	tally_check(pid > 0 && backup_vm_attach(&vm, sv[0]) == 0 &&
	    (vm.by_ms = (uint64_t)now_ms() + 10000,
	    place_world_fetch(&vm, &fs)) == 0 &&
	    fs.there[0] && fs.there[1] && fs.len[0] == KEYS_WORLD_LEN &&
	    fs.len[1] == KEYS_WORLD_LEN && memcmp(fs.w[0], ws.w[0],
	    KEYS_WORLD_LEN) == 0 && memcmp(fs.w[1], ws.w[1],
	    KEYS_WORLD_LEN) == 0, "pick: w0 and w1 fetched over the bus, "
	    "byte for byte");
	(void)close(sv[0]);
	if (pid > 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &st_, 0);
	}
	(void)unlinkat(pdfd, "w0", 0);
	(void)unlinkat(pdfd, "w1", 0);
	explicit_bzero(&st, sizeof(st));
	explicit_bzero(&ws, sizeof(ws));
	explicit_bzero(&fs, sizeof(fs));
}

static void
world_rows(void)
{
	static uint8_t			wf[KEYS_WORLD_LEN + 1];
	static uint8_t			old[KEYS_WORLD_LEN];
	static uint8_t			body[KEYS_WORLD_BODY_LEN];
	static struct keys_world_state	s;
	uint8_t				m[KEYS_MASTER_LEN];
	uint8_t				got[KEYS_MASTER_LEN];
	uint64_t			gen;
	size_t				n;
	struct rig			r;
	uint8_t				b;
	int				rc, k = 90;

	memset(m, 0x33, sizeof(m));
	(void)unlinkat(pdfd, "w0", 0);
	(void)unlinkat(pdfd, "w1", 0);
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	tally_check(rc == PLACE_COPIED && file_get(pdfd, "w0", wf,
	    sizeof(wf)) < 0 && file_get(pdfd, "w1", wf, sizeof(wf)) < 0,
	    "world: a job given none puts none");
	rig_init(&r, PLACE_JOB_COPY, -1);
	memset(r.j.world, 0x5a, sizeof(r.j.world));
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	tally_check(rc == PLACE_COPIED && file_get(pdfd, "w0", wf,
	    sizeof(wf)) < 0 && file_get(pdfd, "w1", wf, sizeof(wf)) < 0,
	    "world: bytes with no magic: none put");

	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = world_seal(&prec, m, 7, r.j.world) ?
	    pjob(&r, PLACE_JOB_COPY, k++) : -100;
	tally_check(rc == PLACE_COPIED && file_get(pdfd, "w0", wf,
	    sizeof(wf)) == KEYS_WORLD_LEN && memcmp(wf, r.j.world,
	    KEYS_WORLD_LEN) == 0 && file_get(pdfd, "w1", wf, sizeof(wf)) ==
	    KEYS_WORLD_LEN && memcmp(wf, r.j.world, KEYS_WORLD_LEN) == 0,
	    "world: w1 and w0 the job's file");
	tally_check(keys_world_open(wf, KEYS_WORLD_LEN, prec.place.home,
	    NULL, got, &gen, body, sizeof(body), &n) == 0 &&
	    memcmp(got, m, sizeof(m)) == 0 && gen == 7 &&
	    keys_world_state_parse(body, n, &s) == 0 && s.hostlen == 5 &&
	    memcmp(s.host, "alpha", 5) == 0 && memcmp(s.rec.place.master,
	    prec.place.master, KEYS_PLACE_KEY_LEN) == 0,
	    "world: opened by the header's home key: the master, the place's "
	    "keys, the host");

	memcpy(old, r.j.world, sizeof(old));
	rig_init(&r, PLACE_JOB_COPY, -1);
	r.f[0] = (struct fault){ BACKUP_PUT, "w0", FAULT_DROP, 0 };
	rc = world_seal(&prec, m, 8, r.j.world) ?
	    pjob(&r, PLACE_JOB_COPY, k++) : -100;
	tally_check(rc == PLACE_FAILED && strstr(r.o.why, "world's file "
	    "written did not read back") != NULL && file_get(pdfd, "w1", wf,
	    sizeof(wf)) == KEYS_WORLD_LEN && memcmp(wf, r.j.world,
	    KEYS_WORLD_LEN) == 0 && file_get(pdfd, "w0", wf, sizeof(wf)) ==
	    KEYS_WORLD_LEN && memcmp(wf, old, KEYS_WORLD_LEN) == 0,
	    "world: w0's put lost: the job failed, w1 already the new file, "
	    "w0 the old");

	/*
	 * A copy that ends before it is said to be written (its LIST
	 * fails): the world's files as they were, as a pull then finds them.
	 */
	memcpy(old, r.j.world, sizeof(old));
	rig_init(&r, PLACE_JOB_COPY, -1);
	r.f[0] = (struct fault){ BACKUP_LIST, "", BACKUP_IO, 0 };
	rc = world_seal(&prec, m, 10, r.j.world) ?
	    pjob(&r, PLACE_JOB_COPY, k++) : -100;
	tally_check(rc != PLACE_COPIED && rc != -100 && file_get(pdfd, "w1",
	    wf, sizeof(wf)) == KEYS_WORLD_LEN && memcmp(wf, old,
	    KEYS_WORLD_LEN) == 0 && file_get(pdfd, "w0", wf, sizeof(wf)) ==
	    KEYS_WORLD_LEN, "world: a copy ended before it is said written: "
	    "the world's file not put");

	b = 0x5a;
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = world_seal(&prec, m, 9, r.j.world) && write_at(pdfd, "w0", &b, 1,
	    KEYS_WORLD_LEN - 50) == 0 && write_at(pdfd, "w1", &b, 1,
	    KEYS_WORLD_LEN - 50) == 0 ? pjob(&r, PLACE_JOB_SCRUB, k++) : -100;
	tally_check(rc == PLACE_SCRUBBED && file_get(pdfd, "w0", wf,
	    sizeof(wf)) == KEYS_WORLD_LEN && memcmp(wf, r.j.world,
	    KEYS_WORLD_LEN) == 0 && file_get(pdfd, "w1", wf, sizeof(wf)) ==
	    KEYS_WORLD_LEN && memcmp(wf, r.j.world, KEYS_WORLD_LEN) == 0,
	    "world: both rotted, a scrub's put both again");
	explicit_bzero(&s, sizeof(s));
	explicit_bzero(m, sizeof(m));
}

/*
 * The place's headers at each job's mount (hdr_check), held to the
 * record's, with no place master (the job's copy has none): one gone,
 * one rotted, one another place's, both gone: each written again from
 * the record, and the place restores after.  A record that keeps no
 * header (made before it did): nothing to hold them to, the job goes
 * on.  A password change's: h1 then h0, each read back off the place: a
 * write the disk lost while its cache answers is found, not called
 * done; once done, the record keeps the new header.
 */
static void	rotate_rows(int);

static void
hdr_rows(void)
{
	static uint8_t		other[KEYS_PLACE_HDR_LEN], nhdr[sizeof(phdr)];
	struct keys_place	op, np;
	struct rig		r;
	uint8_t			b;
	int			rc, k = 30;

	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = unlinkat(pdfd, "h0", 0) == 0 ? pjob(&r, PLACE_JOB_COPY, k++) :
	    -100;
	tally_check(rc == PLACE_COPIED && hdrs_are(phdr) && strstr(r.o.why,
	    "header h0 written again") != NULL, "hdr: h0 gone: written "
	    "again from the record, the copy made, the log says so");

	b = phdr[sizeof(phdr) - 30] ^ 1;
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = write_at(pdfd, "h1", &b, 1, sizeof(phdr) - 30) == 0 ?
	    pjob(&r, PLACE_JOB_SCRUB, k++) : -100;
	tally_check(rc == PLACE_SCRUBBED && hdrs_are(phdr) && strstr(r.o.why,
	    "header h1 written again") != NULL, "hdr: a byte of h1's sealed "
	    "part rotted: the scrub writes it again");

	memset(op.home, 0, sizeof(op.home));
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = keys_place_new(&op, op.home, "home") == 0 &&
	    keys_place_header(&op, "pw", other, sizeof(other)) ==
	    sizeof(other) && file_put(pdfd, "h0", other, sizeof(other)) == 0 ?
	    pjob(&r, PLACE_JOB_COPY, k++) : -100;
	tally_check(rc == PLACE_COPIED && hdrs_are(phdr), "hdr: h0 another "
	    "place's, under the same password: not this record's, written "
	    "again");

	/*
	 * The share's job (decision 33), both headers another share's: not
	 * written over, the job refused; one of them alone another's is
	 * written again, as a home's.
	 */
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	r.j.share = 1;
	rc = file_put(pdfd, "h0", other, sizeof(other)) == 0 &&
	    file_put(pdfd, "h1", other, sizeof(other)) == 0 ?
	    pjob(&r, PLACE_JOB_SCRUB, k) : -100;
	tally_check(rc == PLACE_REFUSED && hdrs_are(other) &&
	    strstr(r.o.why, "another share's copies") != NULL,
	    "hdr: the share's directory, both headers another's: refused, "
	    "kept");
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	r.j.share = 1;
	rc = file_put(pdfd, "h1", phdr, sizeof(phdr)) == 0 ?
	    pjob(&r, PLACE_JOB_SCRUB, k) : -100;
	tally_check(rc == PLACE_SCRUBBED && hdrs_are(phdr),
	    "hdr: the share's, one header another's: written again");

	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = unlinkat(pdfd, "h0", 0) == 0 && unlinkat(pdfd, "h1", 0) == 0 ?
	    pjob(&r, PLACE_JOB_COPY, k++) : -100;
	tally_check(rc == PLACE_COPIED && hdrs_are(phdr) && strstr(r.o.why,
	    "headers h1 and h0 written again") != NULL, "hdr: both gone: "
	    "written again from the record, the copy made, F6's why says so");
	tally_check(restores(k - 1),
	    "hdr: both gone, written again: each opens "
	    "with the password, the copy made after restores");

	/* Made before the record kept it: held to nothing, no PUT. */
	memcpy(other, prec.hdr, sizeof(other));
	memset(prec.hdr, 0, sizeof(prec.hdr));
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = unlinkat(pdfd, "h0", 0) == 0 ? pjob(&r, PLACE_JOB_COPY, k++) :
	    -100;
	tally_check(rc == PLACE_COPIED && !sent_has(r.sent, r.nsent,
	    BACKUP_PUT) &&
	    keys_place_hdr_none(prec.hdr), "hdr: a record that keeps no "
	    "header: the job goes on, nothing written (the unlock's re-wrap "
	    "fills it)");
	memcpy(prec.hdr, other, sizeof(prec.hdr));
	(void)file_put(pdfd, "h0", phdr, sizeof(phdr));

	/* A password change pending: the new master, the new header. */
	np = prec.place;
	if (keys_place_rekey(&np) != 0 ||
	    keys_place_header(&np, "pw2", nhdr, sizeof(nhdr)) !=
	    sizeof(nhdr)) {
		tally_check(0, "hdr: a password change's header");
		return;
	}
	memcpy(prec.old, prec.place.master, sizeof(prec.old));
	prec.place = np;
	memcpy(prec.hdr, nhdr, sizeof(nhdr));
	prec.flags |= KEYS_PLACE_PENDING;
	rig_init(&r, PLACE_JOB_COPY, -1);
	r.f[0] = (struct fault){ BACKUP_PUT, "h1", FAULT_DROP, 0 };
	r.f[1] = (struct fault){ BACKUP_GET, "h1", FAULT_CACHE, 0 };
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	tally_check(rc == PLACE_FAILED && r.o.rewrapped == 0 &&
	    (prec.flags & KEYS_PLACE_PENDING) && hdrs_are(phdr) &&
	    !sent_has(r.sent, r.nsent, BACKUP_COPY), "hdr: the new h1 lost "
	    "on the disk, its cache answering: found by the read-back, the "
	    "change still pending, nothing copied");
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	tally_check(rc == PLACE_COPIED && r.o.rewrapped == np.gen &&
	    !(prec.flags & KEYS_PLACE_PENDING) && hdrs_are(nhdr) &&
	    memcmp(prec.hdr, nhdr, sizeof(nhdr)) == 0, "hdr: the change "
	    "done, h1 and h0 the new header, the record keeps it");
	memcpy(phdr, nhdr, sizeof(phdr));
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = pjob(&r, PLACE_JOB_SCRUB, k++);
	tally_check(rc == PLACE_SCRUBBED && strstr(r.o.why, "written again") ==
	    NULL, "hdr: the next job's check: both the record's");
}

/*
 * A password change that rotates the manifest and names keys (D19
 * overturned), from k on: the job pins every copy there under the new
 * manifest key before the new headers; the copy it makes is a delta on
 * the old era's base, opened through its pin; a manifest the old key
 * seals after it is pinned by nothing, so no restore takes it.
 */
static void
rotate_rows(int k)
{
	static uint8_t		rhdr[KEYS_PLACE_HDR_LEN], pins[1 << 20];
	static uint8_t		m[1 << 20];
	static struct keys_pins	pp;
	struct keys_place	op, rp;
	const struct keys_pins_era *e;
	struct rig		r;
	uint8_t			sha[KEYS_PLACE_MAN_HASH_LEN], *pt;
	char			hr[16], name[KEYS_COPY_NAME_LEN + 1];
	char			mn[sizeof(name) + 2];
	size_t			ptlen;
	ssize_t			n;
	int			rc, old = k;

	/* A copy under the keys as they are: the old era's newest. */
	rig_init(&r, PLACE_JOB_COPY, -1);
	if ((rc = pjob(&r, PLACE_JOB_COPY, k++)) != PLACE_COPIED) {
		tally_check(0, "rotate: the old era's copy (%d)", rc);
		return;
	}
	op = prec.place;
	rp = prec.place;
	if (keys_place_rotate(&rp) != 0 || keys_place_header(&rp, "pw3", rhdr,
	    sizeof(rhdr)) != sizeof(rhdr)) {
		tally_check(0, "rotate: the new keys and header");
		return;
	}
	/* As the re-wrap's end writes it: the era before, the new keys. */
	memcpy(prec.old, prec.place.master, sizeof(prec.old));
	memcpy(prec.old_manifest, op.manifest, sizeof(prec.old_manifest));
	memcpy(prec.old_names, op.names, sizeof(prec.old_names));
	prec.place = rp;
	memcpy(prec.hdr, rhdr, sizeof(rhdr));
	prec.flags |= KEYS_PLACE_PENDING;
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, k++);
	n = file_get(pdfd, KEYS_PINS_NAME, pins, sizeof(pins));
	hour(old, hr);
	(void)keys_copy_name(op.names, hr, name);
	(void)snprintf(mn, sizeof(mn), "%s.m", name);
	tally_check(rc == PLACE_COPIED && !r.o.whole && hdrs_are(rhdr) &&
	    !(prec.flags & KEYS_PLACE_PENDING) && n > 0 &&
	    keys_pins_open(rp.manifest, pins, (size_t)n, &pp) == 0 &&
	    (n = file_get(pdfd, mn, m, sizeof(m))) > 0 &&
	    (keys_place_man_hash(m, (size_t)n, sha), 1) &&
	    (e = keys_pins_key(&pp, name, sha)) != NULL &&
	    memcmp(e->manifest, op.manifest, sizeof(op.manifest)) == 0 &&
	    memcmp(e->names, op.names, sizeof(op.names)) == 0,
	    "rotate: pins made before the new headers, the old copy pinned "
	    "to its era; the copy a delta on it");
	/*
	 * The old password's holder seals a manifest after it, the old
	 * copy's resealed under another copy's name: it opens under the old
	 * key, but under the new one not, and nothing pins it.
	 */
	{
		static uint8_t	forged[1 << 20];
		char		fname[KEYS_COPY_NAME_LEN + 1];
		size_t		flen = 0;

		hour(old + 100, hr);
		(void)keys_copy_name(op.names, hr, fname);
		rc = (n = file_get(pdfd, mn, m, sizeof(m))) > 0 &&
		    keys_blob_open(op.manifest, name, m, (size_t)n, &pt,
		    &ptlen) == 0 && (flen = keys_blob_seal(op.manifest, fname,
		    pt, ptlen, forged, sizeof(forged))) > 0;
		keys_place_man_hash(forged, flen, sha);
		tally_check(rc && keys_pins_key(&pp, fname, sha) == NULL &&
		    keys_blob_open(rp.manifest, fname, forged, flen, &pt,
		    &ptlen) != 0, "rotate: a manifest the old key seals after: "
		    "pinned by nothing, the new key opens it not");
	}
	memcpy(phdr, rhdr, sizeof(phdr));
	explicit_bzero(&op, sizeof(op));
	explicit_bzero(&rp, sizeof(rp));
	explicit_bzero(&pp, sizeof(pp));
}

/*
 * An F11 make on the place directory dfd: the key child forked here
 * (place_make_child, the password and home key its own), the bus child
 * the rig's caged one, its job's keys_fd the key child's socket; m the
 * key child's answer to the monitor.
 */
#define MAKE_PASS	"a make's password, the key child's"
static int
mjob(struct rig *r, int dfd, const uint8_t *home, struct place_made *m)
{
	int	kv[2], mo[2], st, rc;
	pid_t	kp;

	rig_init(r, PLACE_JOB_MAKE, -1);
	r->dfd = dfd;
	r->vm_ms = 30000;
	memset(m, 0, sizeof(*m));
	m->verdict = -2;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, kv) != 0)
		return (-100);
	if (pipe(mo) != 0 || (kp = fork()) < 0)
		return (-100);
	if (kp == 0) {
		(void)close(kv[0]);
		(void)close(mo[0]);
		(void)place_make_child(kv[1], mo[1], MAKE_PASS, home, "home",
		    m);
		_exit(0);
	}
	(void)close(kv[1]);
	(void)close(mo[1]);
	r->j.keys_fd = kv[0];
	rc = run_job(r);
	(void)close(kv[0]);
	if (read(mo[0], m, sizeof(*m)) != (ssize_t)sizeof(*m))
		m->verdict = -2;
	(void)close(mo[0]);
	(void)waitpid(kp, &st, 0);
	printf("    the make: %s: %s\n", rc >= 0 ? place_code_name(rc) :
	    "the rig", r->o.why);
	return (rc);
}

/* The bus child's job and result hold none of the make's secrets. */
static int
no_secrets(const struct rig *r, const uint8_t *home, const uint8_t *master)
{
	return (memmem(&r->j, sizeof(r->j), MAKE_PASS,
	    strlen(MAKE_PASS)) == NULL && memmem(&r->o, sizeof(r->o),
	    MAKE_PASS, strlen(MAKE_PASS)) == NULL && memmem(&r->j,
	    sizeof(r->j), home, KEYS_HOME_KEY_LEN) == NULL &&
	    memmem(&r->o, sizeof(r->o), home, KEYS_HOME_KEY_LEN) == NULL &&
	    memmem(&r->o, sizeof(r->o), master, KEYS_PLACE_KEY_LEN) == NULL);
}

/*
 * F11's make: the bus child gets the disk's headers and puts
 * the key child's new header; the key child alone holds the password
 * and the home key and judges.  Made on an empty place; adopted after;
 * a place of this label under another home key refused; one
 * another password made refused, never written over.
 */
static void
make_rows(void)
{
	static uint8_t		h[KEYS_PLACE_HDR_LEN + 1];
	struct place_made	m, a;
	struct keys_place	p;
	struct rig		r;
	uint8_t			hk[KEYS_HOME_KEY_LEN], other[KEYS_HOME_KEY_LEN];
	int			mfd, rc;

	memset(hk, 0x5a, sizeof(hk));
	memset(other, 0x6b, sizeof(other));
	if (mkdirat(sdfd, "mk", 0700) != 0 || (mfd = openat(sdfd, "mk",
	    O_RDONLY | O_DIRECTORY)) < 0) {
		tally_check(0, "make: a place directory");
		return;
	}
	rc = mjob(&r, mfd, hk, &m);
	tally_check(rc == PLACE_MADE && m.verdict == 0 && file_get(mfd, "h0", h,
	    sizeof(h)) == KEYS_PLACE_HDR_LEN && memcmp(h, m.hdr,
	    KEYS_PLACE_HDR_LEN) == 0 && file_get(mfd, "h1", h, sizeof(h)) ==
	    KEYS_PLACE_HDR_LEN && memcmp(h, m.hdr, KEYS_PLACE_HDR_LEN) == 0 &&
	    keys_place_open(h, KEYS_PLACE_HDR_LEN, MAKE_PASS, NULL, &p) == 0 &&
	    memcmp(p.home, hk, sizeof(hk)) == 0 &&
	    memcmp(p.master, m.place.master, sizeof(p.master)) == 0,
	    "make: an empty place made: the key child's header on it, h0 and "
	    "h1, the home key in it, the place's keys the monitor's");
	tally_check(rc == PLACE_MADE && no_secrets(&r, hk, m.place.master),
	    "make: the bus child's job and result hold no password, home key "
	    "nor place master");

	rc = mjob(&r, mfd, hk, &a);
	tally_check(rc == PLACE_ADOPTED && a.verdict == 1 &&
	    memcmp(a.place.master,
	    m.place.master, sizeof(a.place.master)) == 0 && memcmp(a.hdr,
	    m.hdr, sizeof(a.hdr)) == 0 && no_secrets(&r, hk, a.place.master),
	    "make: the same home's place adopted, its keys and header the "
	    "record's, nothing secret in the bus child's");

	rc = mjob(&r, mfd, other, &a);
	tally_check(rc == PLACE_REFUSED && a.verdict == -1 && strstr(r.o.why,
	    "another home key") != NULL && file_get(mfd, "h0", h, sizeof(h)) ==
	    KEYS_PLACE_HDR_LEN && memcmp(h, m.hdr, KEYS_PLACE_HDR_LEN) == 0,
	    "make: a place of this home's label under another home key "
	    "refused, said so, its header kept");

	memset(&p, 0, sizeof(p));
	if (keys_place_new(&p, hk, "home") != 0 || keys_place_header(&p,
	    "another password", h, KEYS_PLACE_HDR_LEN) != KEYS_PLACE_HDR_LEN ||
	    file_put(mfd, "h0", h, KEYS_PLACE_HDR_LEN) != 0 ||
	    file_put(mfd, "h1", h, KEYS_PLACE_HDR_LEN) != 0) {
		tally_check(0, "make: a header under another password");
		return;
	}
	rc = mjob(&r, mfd, hk, &a);
	tally_check(rc == PLACE_REFUSED && a.verdict == -1 && strstr(r.o.why,
	    "does not open") != NULL && !sent_has(r.sent, r.nsent, BACKUP_PUT),
	    "make: a header another password made refused, nothing put");
	explicit_bzero(&p, sizeof(p));
	explicit_bzero(&m, sizeof(m));
	explicit_bzero(&a, sizeof(a));
	(void)close(mfd);
}

/*
 * More data runs than a COPY holds (a home of 1.4M runs and more; here
 * runs_max lowers the bound): the whole copy's runs at chunk grain, the
 * copy its point's bytes, its manifest whole to the scrub; the delta
 * after it off that base.
 */
static void
runs_rows(void)
{
	struct rig	r;
	int		i, rc, k = 50;

	for (i = 0; i < 32; i++)
		(void)pwrite(hfd, "r", 1, (1 << 20) + (off_t)i * 16384);
	memset(&prec.anchor, 0, sizeof(prec.anchor));
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob_max(&r, k++, 8);
	tally_check(rc == PLACE_COPIED && r.o.whole && copy_is(k - 1),
	    "runs: 49 data runs, a COPY holding 8: the whole copy at chunk "
	    "grain, its point's bytes");
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = pjob(&r, PLACE_JOB_SCRUB, k++);
	tally_check(rc == PLACE_SCRUBBED,
	    "runs: that copy's manifest and chunks "
	    "whole to the scrub");
	(void)pwrite(hfd, "s", 1, (1 << 20) + 5);
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob_max(&r, k++, 8);
	tally_check(rc == PLACE_COPIED && !r.o.whole && copy_is(k - 1),
	    "runs: the next copy a delta off it");
}

static void
place_rows(void)
{
	struct rig	r;
	char		h[16], name[KEYS_COPY_NAME_LEN + 1];
	int		rc;

	if (place_setup() != 0) {
		tally_check(0, "place: the place, its headers and a home");
		return;
	}
	/* The home's points are its clones, as on dom0. */
	if ((place_probe(pdfd) & BACKUP_P_CLONE) == 0) {
		tally_skip_note(59, "place: no reflink here");
		return;
	}
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, 1);
	tally_check(rc == PLACE_COPIED && r.o.whole && copy_is(1),
	    "place-first: the first copy whole, caged, its point's bytes");

	/* A delta: the anchor's statx and the runs' FIEMAP, caged. */
	(void)pwrite(hfd, "delta", 5, 3 << 20);
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, 2);
	tally_check(rc == PLACE_COPIED && !r.o.whole && copy_is(2),
	    "place-delta: the next copy a delta off the anchor, caged, its "
	    "point's bytes");

	rig_init(&r, PLACE_JOB_SCRUB, -1);
	rc = pjob(&r, PLACE_JOB_SCRUB, 3);
	tally_check(rc == PLACE_SCRUBBED && r.o.clean,
	    "place-scrub: the newest "
	    "copy read back whole");

	code_rows();
	base_rows();
	hdr_rows();
	make_rows();

	/*
	 * A delta's file, byte 0 not the base's and no run of the copy there,
	 * as a VM that reflinked something else leaves it: found, unpublished.
	 */
	(void)pwrite(hfd, "c", 1, 3 << 20);
	rig_init(&r, PLACE_JOB_COPY, -1);
	r.f[0] = (struct fault){ BACKUP_COPY, "", FAULT_CARRIED, 1 };
	rc = pjob(&r, PLACE_JOB_COPY, 38);
	tally_check(rc == PLACE_DAMAGED && !r.o.whole && strstr(r.o.why,
	    "did not read back") != NULL && !sent_has(r.sent, r.nsent,
	    BACKUP_PUBLISH), "carried: a chunk the delta carried is not the "
	    "base's: found, nothing published");
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, 39);
	tally_check(rc == PLACE_COPIED && copy_is(39),
	    "carried: the next copy made");

	/* The manifest's .part read back before the publish. */
	rig_init(&r, PLACE_JOB_COPY, -1);
	r.f[0] = (struct fault){ BACKUP_COPY, "", FAULT_FLIP, 1 };
	rc = pjob(&r, PLACE_JOB_COPY, 40);
	hour(40, h);
	tally_check(rc == PLACE_DAMAGED && !sent_has(r.sent, r.nsent,
	    BACKUP_PUBLISH) && keys_copy_name(prec.place.names, h, name) ==
	    0 && faccessat(pdfd, name, F_OK, 0) != 0, "man-part: a byte of "
	    "the manifest's .part lost after COPY: found, nothing published");
	rig_init(&r, PLACE_JOB_COPY, -1);
	rc = pjob(&r, PLACE_JOB_COPY, 41);
	tally_check(rc == PLACE_COPIED && copy_is(41),
	    "man-part: the next copy "
	    "made");

	runs_rows();
	rotate_rows(60);
	world_rows();
	pick_rows();
}

/* The scratch directory gone, every file in it and in place/. */
static void
place_teardown(void)
{
	char	cmd[64 + sizeof(top)];

	if (sdfd < 0)
		return;
	(void)snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", top);
	(void)system(cmd);
}

/*
 * A place_out as a hostile copy child could send it: every byte set, a
 * code past the last.  Taken, each string ends inside its field.
 */
static void
out_take_test(void)
{
	struct place_out	o;

	memset(&o, 'A', sizeof(o));
	place_out_take(&o);
	tally_check(o.code == PLACE_FAILED && strnlen(o.why, sizeof(o.why)) <
	    sizeof(o.why) && strnlen(o.last, sizeof(o.last)) < sizeof(o.last) &&
	    strnlen(o.bad, sizeof(o.bad)) < sizeof(o.bad) &&
	    strnlen(o.uuid, sizeof(o.uuid)) < sizeof(o.uuid) &&
	    strnlen(o.anchor.copy, sizeof(o.anchor.copy)) <
	    sizeof(o.anchor.copy) && strnlen(o.anchor.hour,
	    sizeof(o.anchor.hour)) < sizeof(o.anchor.hour),
	    "out: a child's result, every byte set: "
	    "its code failed, each string ended in its field");
	o.code = -1;
	place_out_take(&o);
	tally_check(o.code == PLACE_FAILED,
	    "out: a code below the first: failed");
	o.code = PLACE_LATE;
	place_out_take(&o);
	tally_check(o.code == PLACE_LATE, "out: a code of its own kept");
}

/*
 * A session's directory on a place: its name in plain words beneath the
 * path, one slash between; a name no session has, or no room, refused.
 */
static void
sess_path_test(void)
{
	char	o[32];

	tally_check(place_sess_path("", "ab", o, sizeof(o)) == 0 &&
	    strcmp(o, "ab") == 0, "sess path: the place's root, the session");
	tally_check(place_sess_path("backups", "ab", o, sizeof(o)) == 0 &&
	    strcmp(o, "backups/ab") == 0 &&
	    place_sess_path("backups//", "ab", o, sizeof(o)) == 0 &&
	    strcmp(o, "backups/ab") == 0,
	    "sess path: beneath the path, one slash between");
	tally_check(place_sess_path("", "a/b", o, sizeof(o)) == -1 &&
	    place_sess_path("", "..", o, sizeof(o)) == -1 &&
	    place_sess_path("", "", o, sizeof(o)) == -1,
	    "sess path: a name no session has refused");
	tally_check(place_sess_path("0123456789abcdef0123456789", "ab", o,
	    30) ==
	    0 && place_sess_path("0123456789abcdef0123456789", "ab", o, 29) ==
	    -1, "sess path: room for it and its NUL, not one less");
}

/*
 * byol's place, a directory (place_dir_parse): its address "dir:" and
 * the path, the session's below it, one slash between; no ".", no "..",
 * not from "/", a newline, or no room refused.  dom0's parse keeps a
 * path a disk's (1), never a directory.
 */
static void
dir_parse_test(void)
{
	char		 a[64], u[KEYS_PLACE_USER_MAX];
	const char	*why;
	uint32_t	 k = 0;

	tally_check(place_dir_parse("/mnt/nas", "", a, sizeof(a), &why) ==
	    0 && strcmp(a, "dir:/mnt/nas") == 0 &&
	    place_dir_parse("/mnt/nas", "ab", a, sizeof(a), &why) == 0 &&
	    strcmp(a, "dir:/mnt/nas/ab") == 0 &&
	    place_dir_parse("/mnt/nas/", "ab", a, sizeof(a), &why) == 0 &&
	    strcmp(a, "dir:/mnt/nas/ab") == 0,
	    "dir parse: its address, the session's below, one slash");
	tally_check(place_dir_parse("/mnt/..", "", a, sizeof(a), &why) ==
	    -1 && place_dir_parse("/mnt/.", "", a, sizeof(a), &why) == -1 &&
	    place_dir_parse("/../x", "", a, sizeof(a), &why) == -1 &&
	    place_dir_parse("/a/./b", "", a, sizeof(a), &why) == -1 &&
	    place_dir_parse("/mnt//nas", "", a, sizeof(a), &why) == -1 &&
	    place_dir_parse("mnt/nas", "", a, sizeof(a), &why) == -1 &&
	    strcmp(why, PLACE_DIR_ONLY) == 0 &&
	    place_dir_parse("/a\nb", "", a, sizeof(a), &why) == -1 &&
	    place_dir_parse("/mnt/..x", "", a, sizeof(a), &why) == 0,
	    "dir parse: \".\", \"..\", an empty name, not from /, a newline "
	    "refused; ..x a name");
	tally_check(place_dir_parse("/0123456789", "", a, 16, &why) == 0 &&
	    place_dir_parse("/0123456789", "", a, 15, &why) == -1,
	    "dir parse: room for it and its NUL, not one less");
	tally_check(place_net_parse("/dev/sdb", "", &k, a, sizeof(a), u,
	    sizeof(u), &why) == 1 && place_net_parse("/var/place.img", "",
	    &k, a, sizeof(a), u, sizeof(u), &why) == 1,
	    "net parse: a path is dom0's disk, never a directory");
}

/*
 * A session's record (doc/design-libtt.md): stored in its directory
 * under its own master and loaded back; copied into another session's
 * directory, or loaded under another world's master, it does not open;
 * the world's record of parts 1 and 2 moved in, its settings (F12) kept
 * in it alone and not moved; the settings alone are not moved again;
 * moved before a cut that left the old one, the session's stays as it
 * was and the world's keeps its settings alone; a version 1 record
 * read with the default settings; one that does not open kept aside
 * by the store as .bad, one that opens not.
 */
static void
rec_test(void)
{
	struct keys_place_rec	r, got;
	uint8_t			m[KEYS_MASTER_LEN], ma[KEYS_MASTER_LEN];
	uint8_t			mb[KEYS_MASTER_LEN], mo[KEYS_MASTER_LEN];
	uint8_t			hk[KEYS_HOME_KEY_LEN];
	char			d[] = "/var/tmp/test_mon_place_rec.XXXXXX";
	char			p[PATH_MAX], name[KEYS_BLOB_NAME_LEN + 1];
	static uint8_t		pt[KEYS_PLACE_REC_LEN];
	uint8_t			env[KEYS_BLOB_OVERHEAD + KEYS_PLACE_REC_LEN];
	size_t			n;
	int			sfd = -1, afd = -1, bfd = -1, fd = -1, ok;

	memset(m, 0x11, sizeof(m));
	memset(mo, 0x22, sizeof(mo));
	memset(hk, 0x42, sizeof(hk));
	memset(&r, 0, sizeof(r));
	r.kind = KEYS_PLACE_USB;
	(void)snprintf(r.addr, sizeof(r.addr), "usb:abcd/");
	ok = keys_place_new(&r.place, hk, "home") == 0 && mkdtemp(d) != NULL && (sfd = open(d, O_RDONLY | O_DIRECTORY)) >=
	    0 && mkdirat(sfd, "a.1", 0700) == 0 &&
	    mkdirat(sfd, "b.2", 0700) == 0 &&
	    (afd = openat(sfd, "a.1", O_RDONLY | O_DIRECTORY)) >= 0 &&
	    (bfd = openat(sfd, "b.2", O_RDONLY | O_DIRECTORY)) >= 0 &&
	    keys_tt_master(m, "a.1", ma) == 0 &&
	    keys_tt_master(m, "b.2", mb) == 0 &&
	    keys_blob_name(m, KEYS_BLOB_PLACE, NULL, name) == 0;
	if (!ok) {
		tally_check(0, "rec: a scratch store");
		return;
	}
	tally_check(place_rec_load(afd, PLACE_REC, ma, &got) == 1,
	    "rec: none there, 1");
	tally_check(place_rec_store(afd, PLACE_REC, ma, &r) == 0 &&
	    place_rec_load(afd, PLACE_REC, ma, &got) == 0 &&
	    strcmp(got.addr, r.addr) == 0 &&
	    faccessat(afd, PLACE_REC ".new", F_OK, 0) != 0,
	    "rec: stored in the session's directory and loaded back");
	(void)snprintf(p, sizeof(p), "%s/a.1/" PLACE_REC, d);
	ok = linkat(afd, PLACE_REC, bfd, PLACE_REC, 0) == 0;
	tally_check(ok && place_rec_load(bfd, PLACE_REC, mb, &got) == -1 &&
	    got.kind == KEYS_PLACE_NONE,
	    "rec: copied into another session's directory, it does not open");
	(void)unlinkat(bfd, PLACE_REC, 0);
	tally_check(keys_tt_master(mo, "a.1", mb) == 0 &&
	    place_rec_load(afd, PLACE_REC, mb, &got) == -1,
	    "rec: under another world's master, it does not open");
	(void)symlinkat(p, bfd, PLACE_REC);
	tally_check(place_rec_load(bfd, PLACE_REC, ma, &got) == -1,
	    "rec: a link planted in the directory is not followed");
	(void)unlinkat(bfd, PLACE_REC, 0);
	/* The world's record, a setting and a network set, moved into b. */
	(void)keys_tt_master(m, "b.2", mb);
	r.settings.natural = KEYS_SET_ON;
	memcpy(r.wifi[0].ssid, "home", 4);
	r.wifi[0].ssid_len = 4;
	(void)snprintf(r.wifi[0].pass, sizeof(r.wifi[0].pass), "password");
	r.phrase = 1792900000;
	ok = place_rec_store(sfd, name, m, &r) == 0;
	tally_check(ok && place_rec_move(sfd, name, m, bfd, mb) == 0 &&
	    place_rec_load(bfd, PLACE_REC, mb, &got) == 0 &&
	    strcmp(got.addr, r.addr) == 0 && got.settings.natural == 0 &&
	    got.wifi[0].ssid_len == 0 && got.wifi[0].pass[0] == '\0' &&
	    got.phrase == 0, "rec: the world's place moved in, not its "
	    "settings, networks or the phrase's time");
	tally_check(place_rec_load(sfd, name, m, &got) == 1 &&
	    got.addr[0] == '\0' && got.settings.natural == KEYS_SET_ON &&
	    got.wifi[0].ssid_len == 4 &&
	    strcmp(got.wifi[0].pass, "password") == 0 &&
	    got.phrase == 1792900000, "rec: the world's record kept, its "
	    "settings, networks and the phrase's time alone");
	r.phrase = 0;
	explicit_bzero(r.wifi, sizeof(r.wifi));
	tally_check(place_rec_move(sfd, name, m, bfd, mb) == 1 &&
	    place_rec_load(sfd, name, m, &got) == 1 &&
	    got.settings.natural == KEYS_SET_ON,
	    "rec: the settings alone not moved again, 1");
	/* A cut after the write: b's stays b's, the world's its settings. */
	(void)snprintf(r.addr, sizeof(r.addr), "usb:ffff/");
	ok = place_rec_store(sfd, name, m, &r) == 0;
	tally_check(ok && place_rec_move(sfd, name, m, bfd, mb) == 0 &&
	    place_rec_load(bfd, PLACE_REC, mb, &got) == 0 &&
	    strcmp(got.addr, "usb:abcd/") == 0 &&
	    place_rec_load(sfd, name, m, &got) == 1 &&
	    got.addr[0] == '\0' && got.settings.natural == KEYS_SET_ON,
	    "rec: moved before a cut: the session's kept, the world's its "
	    "settings");
	/* A version 1 record, the shorter, reads with the default settings. */
	memset(&got, 0, sizeof(got));
	got.flags = KEYS_PLACE_TM_SET;
	(void)keys_place_rec_build(&got, pt);
	pt[0] = 1;
	n = keys_blob_seal(ma, PLACE_REC, pt, KEYS_PLACE_REC_V1_LEN, env,
	    sizeof(env));
	(void)unlinkat(afd, PLACE_REC, 0);
	ok = n > 0 && (fd = openat(afd, PLACE_REC, O_WRONLY | O_CREAT |
	    O_EXCL, 0600)) >= 0 && write(fd, env, n) == (ssize_t)n;
	if (fd >= 0)
		(void)close(fd);
	tally_check(ok && place_rec_load(afd, PLACE_REC, ma, &got) == 1 &&
	    got.flags == KEYS_PLACE_TM_SET && got.settings.natural == 0,
	    "rec: a version 1 record read, its settings the defaults");
	/* One that does not open: kept aside by the store, as .bad. */
	(void)unlinkat(afd, PLACE_REC, 0);
	memset(env, 0x5a, sizeof(env));
	fd = -1;
	ok = (fd = openat(afd, PLACE_REC, O_WRONLY | O_CREAT | O_EXCL,
	    0600)) >= 0 && write(fd, env, sizeof(env)) ==
	    (ssize_t)sizeof(env);
	if (fd >= 0)
		(void)close(fd);
	tally_check(ok && place_rec_load(afd, PLACE_REC, ma, &got) == -1 &&
	    place_rec_store(afd, PLACE_REC, ma, &r) == 0 &&
	    place_rec_load(afd, PLACE_REC, ma, &got) == 0 &&
	    strcmp(got.addr, r.addr) == 0 &&
	    faccessat(afd, PLACE_REC ".bad", F_OK, 0) == 0,
	    "rec: one that does not open, stored over: kept aside as .bad");
	ok = place_rec_store(afd, PLACE_REC, ma, &r) == 0 &&
	    (fd = openat(afd, PLACE_REC ".bad", O_RDONLY)) >= 0 &&
	    read(fd, pt, 1) == 1 && pt[0] == 0x5a;
	if (fd >= 0)
		(void)close(fd);
	tally_check(ok, "rec: one that opens, stored over: not set aside");
	(void)unlinkat(afd, PLACE_REC ".bad", 0);
	explicit_bzero(&got, sizeof(got));
	explicit_bzero(&r, sizeof(r));
	(void)unlinkat(afd, PLACE_REC, 0);
	(void)unlinkat(bfd, PLACE_REC, 0);
	(void)unlinkat(sfd, name, 0);
	(void)close(afd);
	(void)close(bfd);
	(void)unlinkat(sfd, "a.1", AT_REMOVEDIR);
	(void)unlinkat(sfd, "b.2", AT_REMOVEDIR);
	(void)close(sfd);
	(void)rmdir(d);
}

int
main(void)
{
	struct rig	r;
	uint8_t		hk[KEYS_HOME_KEY_LEN];
	char		pt[] = "/var/tmp/test_mon_place_wire.XXXXXX";
	time_t		t0;
	int		rc, pfd;

	tally_plan(91);
	printf("the copy child against an agent of the test's own:\n");
	(void)signal(SIGPIPE, SIG_IGN);
	cage_test();
	out_take_test();
	rec_test();
	sess_path_test();
	dir_parse_test();

	/* The scripted agent's record: its newest copy is C1. */
	memset(hk, 0x42, sizeof(hk));
	rec0.kind = KEYS_PLACE_USB;
	(void)snprintf(rec0.addr, sizeof(rec0.addr), "usb:1234/");
	(void)keys_place_new(&rec0.place, hk, "home");
	memcpy(rec0.anchor.copy, C1, sizeof(C1));
	(void)snprintf(rec0.anchor.hour, sizeof(rec0.anchor.hour),
	    "20261025T08Z");
	rec0.anchor.seq = 1;
	if (keys_place_header(&rec0.place, "pw", hdr0, sizeof(hdr0)) !=
	    sizeof(hdr0)) {
		tally_check(0, "the scripted agent's header");
		return (1);
	}
	memcpy(rec0.hdr, hdr0, sizeof(rec0.hdr));

	rig_init(&r, PLACE_JOB_SCRUB, -1);
	r.get = GET_HANG;
	rc = run_job(&r);
	printf("    the job: %s, %zu commands\n", rc >= 0 ? place_code_name(rc) :
	    "the rig", r.nsent);
	tally_check(rc == PLACE_UNREACHABLE && sent_has(r.sent, r.nsent,
	    BACKUP_GET), "list-hang: the scrub's manifest never answered: "
	    "unreachable, not a scrub nor a damage");

	if ((pfd = mkstemp(pt)) < 0 || ftruncate(pfd, 1 << 20) != 0 ||
	    pwrite(pfd, "x", 1, 4096) != 1) {
		tally_check(0, "list-io: a point file");
		return (1);
	}
	(void)unlink(pt);
	rig_init(&r, PLACE_JOB_COPY, pfd);
	r.get = BACKUP_IO;
	rc = run_job(&r);
	printf("    the job: %s, %zu commands%s\n", rc >= 0 ?
	    place_code_name(rc) : "the rig", r.nsent, sent_has(r.sent, r.nsent,
	    BACKUP_COPY) ? ", a COPY among them" : "");
	tally_check(rc == PLACE_UNREACHABLE && sent_has(r.sent, r.nsent,
	    BACKUP_GET) && !sent_has(r.sent, r.nsent, BACKUP_COPY),
	    "list-io: a listed copy's manifest not read: "
	    "unreachable, no COPY on a list it could not read");

	/* Old code ran these on forever: the alarm fails the test then. */
	(void)alarm(60);
	t0 = time(NULL);
	rig_init(&r, PLACE_JOB_COPY, pfd);
	r.get = BACKUP_OK;
	r.how = AG_EMPTY | AG_ENDLESS;
	r.vm_ms = 2000;
	r.by_s = 4;
	rc = run_job(&r);
	printf("    the job: %s after %lld s%s\n", rc >= 0 ?
	    place_code_name(rc) : "the rig", (long long)(time(NULL) - t0),
	    sent_has(r.sent, r.nsent, BACKUP_COPY) ? ", in its COPY" : "");
	tally_check(rc == PLACE_LATE && time(NULL) - t0 <= 6 && sent_has(r.sent,
	    r.nsent, BACKUP_COPY), "endless: a PROGRESS each second, never "
	    "the end: took too long at the job's end");

	t0 = time(NULL);
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	r.get = BACKUP_OK;
	r.how = AG_DRIP;
	r.vm_ms = 3000;
	rc = run_job(&r);
	printf("    the job: %s after %lld s\n", rc >= 0 ? place_code_name(rc) :
	    "the rig", (long long)(time(NULL) - t0));
	tally_check(rc == PLACE_UNREACHABLE && time(NULL) - t0 <= 6,
	    "drip: the "
	    "LIST's reply a byte a second: unreachable at the message's "
	    "limit, not a byte's");
	/* A job with no end is a bug: refused before a word to the VM. */
	rig_init(&r, PLACE_JOB_SCRUB, -1);
	r.how = AG_ENDLESS;
	r.vm_ms = 2000;
	r.by_s = 0;
	rc = run_job(&r);
	tally_check(rc == PLACE_UNREACHABLE && r.nsent == 0,
	    "no end: a job with "
	    "by_ms 0 sends nothing (backup_vm_cmd refuses it)");
	(void)alarm(0);
	(void)close(pfd);

	(void)alarm(600);
	place_rows();
	(void)alarm(0);
	place_teardown();

	return (tally_done());
}
