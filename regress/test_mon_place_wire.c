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
 *   cage       an openat after place_cage: the child dies of SIGSYS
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
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libsession/backup_vm.h"
#include "lib/libsession/mon_place.h"

#include <sys/socket.h>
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

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
	fflush(stdout);
}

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

/* A PROGRESS, as the agent sends one during a COPY. */
static int
progress(int fd, uint64_t written)
{
	struct backup_hdr	h;

	memset(&h, 0, sizeof(h));
	h.magic = BACKUP_MAGIC;
	h.type = BACKUP_PROGRESS;
	h.version = BACKUP_VERSION;
	h.len = sizeof(written);
	return (write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) &&
	    write(fd, &written, sizeof(written)) == (ssize_t)sizeof(written) ?
	    0 : -1);
}

/* The LIST's reply one byte a second. */
static void
drip(int fd, const void *p, size_t len)
{
	static uint8_t		b[sizeof(struct backup_hdr) +
				    sizeof(struct backup_reply) + 64];
	struct backup_hdr	h;
	struct backup_reply	r;
	size_t			i, n;

	memset(&h, 0, sizeof(h));
	h.magic = BACKUP_MAGIC;
	h.type = BACKUP_REPLY;
	h.version = BACKUP_VERSION;
	h.len = (uint32_t)(sizeof(r) + len);
	memset(&r, 0, sizeof(r));
	r.code = BACKUP_OK;
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), &r, sizeof(r));
	memcpy(b + sizeof(h) + sizeof(r), p, len);
	n = sizeof(h) + sizeof(r) + len;
	for (i = 0; i < n; i++) {
		if (write(fd, b + i, 1) != 1)
			_exit(0);
		(void)sleep(1);
	}
}

/*
 * The agent: MOUNT answered (every probe flag, a UUID), LIST one copy
 * (C1 and its manifest; none with AG_EMPTY; dripped with AG_DRIP), GET
 * as get says, COPY endless with AG_ENDLESS, DONE answered and the end;
 * any other command answered BAD, or OK with AG_ENDLESS (the copy's way
 * there).  Each command's type written to log.
 */
static void
agent(int fd, int get, int how, int log)
{
	uint64_t		w = 0;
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
				if (progress(fd, w += 1 << 20) != 0)
					_exit(0);
				(void)sleep(1);
			}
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
 * One job against the agent, in a child caged as the monitor's copy
 * child is (place_cage): its code (JOB_CAGED: its filter killed it), and
 * in sent[] the commands the agent was given, *nsent of them.
 */
#define JOB_CAGED	-200
static int
run_job(int mode, int get, int how, int vm_ms, int by_s, int pfd,
    uint16_t *sent, size_t *nsent)
{
	struct timespec		ts;
	struct backup_vm	vm;
	struct place_job	j;
	struct place_out	o;
	uint8_t			hk[KEYS_HOME_KEY_LEN];
	int			sv[2], lg[2], rs[2], st, code = -100;
	ssize_t			n;
	pid_t			pid, jp;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0 ||
	    pipe(lg) != 0)
		return (-100);
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		(void)close(lg[0]);
		agent(sv[1], get, how, lg[1]);
	}
	(void)close(sv[1]);
	(void)close(lg[1]);
	memset(&j, 0, sizeof(j));
	j.mode = mode;
	memset(hk, 0x42, sizeof(hk));
	j.rec.kind = KEYS_PLACE_USB;
	(void)snprintf(j.rec.addr, sizeof(j.rec.addr), "usb:1234/");
	(void)keys_place_new(&j.rec.place, hk, "home");
	/* The record's newest copy is C1. */
	memcpy(j.rec.anchor.copy, C1, sizeof(C1));
	(void)snprintf(j.rec.anchor.hour, sizeof(j.rec.anchor.hour),
	    "20261025T08Z");
	j.rec.anchor.seq = 1;
	j.point_fd = pfd;
	(void)snprintf(j.hour, sizeof(j.hour), "20261025T09Z");
	j.anchor_fd = -1;
	j.now = 1792900800 + 3600 + 60;
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	if (by_s > 0)
		j.by_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec /
		    1000000 + (uint64_t)by_s * 1000;
	if (pipe(rs) != 0)
		return (-100);
	if ((jp = fork()) == 0) {
		(void)close(rs[0]);
		if (place_cage() != 0 || backup_vm_attach(&vm, sv[0]) != 0)
			_exit(1);
		vm.ms = vm_ms;
		(void)place_run(&vm, &j, &o);
		backup_vm_kill(&vm);
		_exit(write(rs[1], &o.code, sizeof(o.code)) ==
		    (ssize_t)sizeof(o.code) ? 0 : 1);
	}
	(void)close(rs[1]);
	(void)close(sv[0]);
	if (read(rs[0], &code, sizeof(code)) != (ssize_t)sizeof(code))
		code = -100;
	(void)close(rs[0]);
	if (jp > 0 && waitpid(jp, &st, 0) == jp && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGSYS)
		code = JOB_CAGED;
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
	*nsent = 0;
	while ((n = read(lg[0], &sent[*nsent], sizeof(sent[0]))) ==
	    (ssize_t)sizeof(sent[0]) && *nsent < 63)
		(*nsent)++;
	(void)close(lg[0]);
	return (code);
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
	check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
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
	check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "cage: FIEMAP, its request sign-extended "
	    "as musl passes it or not as glibc: allowed");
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

int
main(void)
{
	uint16_t	sent[64];
	size_t		nsent;
	char		pt[] = "/var/tmp/test_mon_place_wire.XXXXXX";
	time_t		t0;
	int		rc, pfd;

	printf("the copy child against an agent of the test's own:\n");
	(void)signal(SIGPIPE, SIG_IGN);
	cage_test();

	rc = run_job(PLACE_JOB_SCRUB, GET_HANG, 0, 500, 0, -1, sent, &nsent);
	printf("    the job: %s, %zu commands\n", rc >= 0 ? place_code_name(rc) :
	    "the rig", nsent);
	check(rc == PLACE_UNREACHABLE, "list-hang: the scrub's manifest "
	    "never answered: unreachable, not a scrub nor a damage");

	if ((pfd = mkstemp(pt)) < 0 || ftruncate(pfd, 1 << 20) != 0 ||
	    pwrite(pfd, "x", 1, 4096) != 1) {
		check(0, "list-io: a point file");
		return (1);
	}
	(void)unlink(pt);
	rc = run_job(PLACE_JOB_COPY, BACKUP_IO, 0, 500, 0, pfd, sent, &nsent);
	printf("    the job: %s, %zu commands%s\n", rc >= 0 ?
	    place_code_name(rc) : "the rig", nsent, sent_has(sent, nsent,
	    BACKUP_COPY) ? ", a COPY among them" : "");
	check(rc == PLACE_UNREACHABLE && !sent_has(sent, nsent, BACKUP_COPY),
	    "list-io: a listed copy's manifest not read: unreachable, no "
	    "COPY on a list it could not read");

	/* Old code ran these on forever: the alarm fails the test then. */
	(void)alarm(60);
	t0 = time(NULL);
	rc = run_job(PLACE_JOB_COPY, BACKUP_OK, AG_EMPTY | AG_ENDLESS, 2000,
	    4, pfd, sent, &nsent);
	printf("    the job: %s after %lld s%s\n", rc >= 0 ?
	    place_code_name(rc) : "the rig", (long long)(time(NULL) - t0),
	    sent_has(sent, nsent, BACKUP_COPY) ? ", in its COPY" : "");
	check(rc == PLACE_LATE && time(NULL) - t0 <= 6 && sent_has(sent,
	    nsent, BACKUP_COPY), "endless: a PROGRESS each second, never the "
	    "end: took too long at the job's end");

	t0 = time(NULL);
	rc = run_job(PLACE_JOB_SCRUB, BACKUP_OK, AG_DRIP, 3000, 0, -1, sent,
	    &nsent);
	printf("    the job: %s after %lld s\n", rc >= 0 ? place_code_name(rc) :
	    "the rig", (long long)(time(NULL) - t0));
	check(rc == PLACE_UNREACHABLE && time(NULL) - t0 <= 6, "drip: the "
	    "LIST's reply a byte a second: unreachable at the message's "
	    "limit, not a byte's");
	(void)alarm(0);
	(void)close(pfd);

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
