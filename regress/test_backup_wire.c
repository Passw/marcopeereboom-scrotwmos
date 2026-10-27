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
 * test_backup_wire -- the backup VM's wire (vmm/backup_wire.h) parsed
 * at its guest end, on the host: the agent's own command loop
 * (bin/swm-backup/serve.c) in a child on a socket pair, its mount this
 * test's (a scratch directory beside this binary), fed records that are
 * short, long, of no known type, cut off, or with fields that do not
 * end.  Each must be refused (BAD) or end the bus, never used.  And at
 * dom0's end (lib/libsession/backup_vm.c), against an agent of this
 * test's that answers each command with the bytes a row gives: replies
 * out of shape must give -1 (the VM killed), never a field used.  No
 * root, no KVM.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bin/swm-backup/place.h"
#include "bin/swm-backup/serve.h"
#include "lib/libsession/backup_vm.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define C1	"c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1"
#define WAIT_MS	5000
#define UUID	"0123abcd-0000-4000-8000-00000000c0de"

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

/* The scratch directory: the "file system" this test's mount gives. */
static int	root_fd = -1;

/* The agent's mount here: m's path below the scratch directory. */
unsigned
agent_mount(const struct backup_mount *m, char uuid[BACKUP_UUID_TEXT],
    int *dfd, int *net)
{
	*net = m->kind != BACKUP_USB;
	(void)snprintf(uuid, BACKUP_UUID_TEXT, "%s", UUID);
	*dfd = openat(root_fd, m->path[0] != '\0' ? m->path : ".",
	    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	return (*dfd >= 0 ? BACKUP_OK : BACKUP_ABSENT);
}

/* Nothing mounted here to undo. */
void
agent_unmount(void)
{
}

/* No point: a VM for list, restore or the scrub. */
unsigned
agent_point(int *src)
{
	*src = -1;
	return (BACKUP_OK);
}

/* The agent's end of a socket pair, served in a child; dom0's end. */
static int
agent(pid_t *pid)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if ((*pid = fork()) == 0) {
		(void)close(sv[0]);
		serve(sv[1]);
		_exit(0);
	}
	(void)close(sv[1]);
	return (sv[0]);
}

/* The agent gone: its end closed, the child reaped. */
static void
agent_end(int fd, pid_t pid)
{
	int	st;

	(void)close(fd);
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
}

static int
readn(int fd, void *p, size_t n)
{
	struct pollfd	pf;
	ssize_t		r;
	size_t		got = 0;

	while (got < n) {
		pf.fd = fd;
		pf.events = POLLIN;
		if (poll(&pf, 1, WAIT_MS) != 1)
			return (-1);
		if ((r = read(fd, (char *)p + got, n - got)) <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return (-1);
		}
		got += (size_t)r;
	}
	return (0);
}

/*
 * One record to the agent: a header of type t (len its payload's, its
 * fields as given), the payload; then its REPLY's code, its extra bytes
 * into x (at most xmax), *xlen their count.  -1 when the agent sent no
 * REPLY (the bus ended).  PROGRESS records skipped.
 */
static int
send_hdr(int fd, const struct backup_hdr *h, const void *p, size_t len,
    struct backup_reply *r, void *x, size_t xmax, size_t *xlen)
{
	static char		skip[64];
	struct backup_hdr	rh;
	size_t			n;

	if (write(fd, h, sizeof(*h)) != (ssize_t)sizeof(*h) ||
	    (len > 0 && write(fd, p, len) != (ssize_t)len))
		return (-1);
	for (;;) {
		if (readn(fd, &rh, sizeof(rh)) != 0)
			return (-1);
		if (rh.type != BACKUP_PROGRESS)
			break;
		if (rh.len > sizeof(skip) || readn(fd, skip, rh.len) != 0)
			return (-1);
	}
	if (!backup_hdr_ok(&rh, BACKUP_REPLY) || rh.len < sizeof(*r) ||
	    readn(fd, r, sizeof(*r)) != 0)
		return (-1);
	n = rh.len - sizeof(*r);
	if (xlen != NULL)
		*xlen = n;
	if (n > xmax || (n > 0 && readn(fd, x, n) != 0))
		return (-1);
	return ((int)r->code);
}

static int
cmd(int fd, uint16_t t, const void *p, size_t len)
{
	struct backup_hdr	h;
	struct backup_reply	r;
	static char		x[4096];
	size_t			xl;

	backup_hdr_set(&h, t, (uint32_t)len);
	return (send_hdr(fd, &h, p, len, &r, x, sizeof(x), &xl));
}

/* 1 when the agent ended the bus: no REPLY, its end closed. */
static int
ended(int fd)
{
	char	c;

	return (readn(fd, &c, 1) != 0);
}

static void
mount_set(struct backup_mount *m, unsigned kind, const char *path)
{
	memset(m, 0, sizeof(*m));
	m->kind = kind;
	(void)snprintf(m->path, sizeof(m->path), "%s", path);
}

/* A header out of shape: the agent ends the bus, answers nothing. */
static void
test_headers(void)
{
	static const struct {
		const char	*what;
		uint32_t	 magic, len, zero;
		uint16_t	 version;
	} bad[] = {
		{ "a header's magic not BKUP", 0x12345678, 0, 0,
		    BACKUP_VERSION },
		{ "a header of another version", BACKUP_MAGIC, 0, 0,
		    BACKUP_VERSION + 1 },
		{ "a header's zero word set", BACKUP_MAGIC, 0, 1,
		    BACKUP_VERSION },
		{ "a payload past the max", BACKUP_MAGIC,
		    BACKUP_PAYLOAD_MAX + 1, 0, BACKUP_VERSION },
	};
	struct backup_hdr	h;
	struct backup_reply	r;
	char			what[128];
	size_t			i;
	pid_t			pid;
	int			fd;

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		fd = agent(&pid);
		memset(&h, 0, sizeof(h));
		h.magic = bad[i].magic;
		h.type = BACKUP_LIST;
		h.version = bad[i].version;
		h.len = bad[i].len;
		h.zero = bad[i].zero;
		(void)snprintf(what, sizeof(what), "guest: %s: the bus "
		    "ended, nothing answered", bad[i].what);
		check(send_hdr(fd, &h, NULL, 0, &r, NULL, 0, NULL) == -1,
		    what);
		agent_end(fd, pid);
	}

	/* Unterminated: a header for 100 bytes, 10 sent, then the end. */
	fd = agent(&pid);
	backup_hdr_set(&h, BACKUP_GET, 100);
	check(write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) &&
	    write(fd, what, 10) == 10 && shutdown(fd, SHUT_WR) == 0 &&
	    ended(fd), "guest: a record cut off: the bus ended, nothing "
	    "answered");
	agent_end(fd, pid);

	fd = agent(&pid);
	check(cmd(fd, 99, NULL, 0) == BACKUP_BAD &&
	    cmd(fd, BACKUP_REPLY, NULL, 0) == BACKUP_BAD,
	    "guest: a type it does not take (99, a REPLY): BAD, the bus kept");
	check(cmd(fd, BACKUP_DONE, NULL, 0) == BACKUP_OK && ended(fd),
	    "guest: DONE answered, then the end");
	agent_end(fd, pid);
}

/* Each command out of shape, before and after a MOUNT. */
static void
test_commands(void)
{
	struct backup_mount	m;
	struct backup_read	rd;
	struct backup_copy	c;
	struct backup_publish	pb;
	char			name[BACKUP_NAME_MAX], two[2 * BACKUP_NAME_MAX];
	char			big[sizeof(m) + 1];
	pid_t			pid;
	int			fd;

	fd = agent(&pid);
	memset(name, 0, sizeof(name));
	(void)snprintf(name, sizeof(name), "h0");
	memset(&rd, 0, sizeof(rd));
	(void)snprintf(rd.name, sizeof(rd.name), "h0");
	check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_LIST, NULL, 0) == BACKUP_BAD &&
	    cmd(fd, BACKUP_PUT, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_UNLINK, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: GET, LIST, PUT, UNLINK, READ before a MOUNT: BAD");

	mount_set(&m, BACKUP_USB, "");
	memset(big, 0, sizeof(big));
	memcpy(big, &m, sizeof(m));
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m) - 1) == BACKUP_BAD &&
	    cmd(fd, BACKUP_MOUNT, big, sizeof(big)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_MOUNT, NULL, 0) == BACKUP_BAD,
	    "guest: a MOUNT short, long or empty: BAD");
	m.kind = 7;
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT of no known kind: BAD");
	mount_set(&m, BACKUP_USB, "");
	memset(m.uuid, 'a', sizeof(m.uuid));
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT whose UUID does not end: BAD, not ABSENT");
	mount_set(&m, BACKUP_USB, "");
	memset(m.path, 'a', sizeof(m.path));
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT whose path does not end: BAD");
	mount_set(&m, BACKUP_SMB, "");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/share");
	memset(m.pass, 'p', sizeof(m.pass));
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT whose password does not end: BAD");
	mount_set(&m, BACKUP_USB, "");
	m.zero = 0x80;
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT with a bit it does not know: BAD");

	mount_set(&m, BACKUP_USB, "");
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_OK,
	    "guest: a MOUNT in shape, mounted");
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a second MOUNT: BAD");

	memset(name, 'a', sizeof(name));
	check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_GET, name, sizeof(name) - 1) == BACKUP_BAD,
	    "guest: a GET whose name does not end, or short: BAD");
	memset(name, 0, sizeof(name));
	(void)snprintf(name, sizeof(name), "../x");
	check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD,
	    "guest: a GET of ../x: BAD");
	check(cmd(fd, BACKUP_LIST, name, 1) == BACKUP_BAD,
	    "guest: a LIST with a payload: BAD");
	check(cmd(fd, BACKUP_PUT, name, sizeof(name) - 1) == BACKUP_BAD,
	    "guest: a PUT shorter than its name: BAD");
	memset(two, 0, sizeof(two));
	check(cmd(fd, BACKUP_UNLINK, two, 0) == BACKUP_BAD &&
	    cmd(fd, BACKUP_UNLINK, two, sizeof(two) - 1) == BACKUP_BAD,
	    "guest: an UNLINK empty, or not whole names: BAD");
	memset(two, 'a', sizeof(two));
	check(cmd(fd, BACKUP_UNLINK, two, sizeof(two)) == BACKUP_BAD,
	    "guest: an UNLINK whose names do not end: BAD");
	memset(&c, 0, sizeof(c));
	check(cmd(fd, BACKUP_COPY, &c, sizeof(c) - 1) == BACKUP_BAD &&
	    cmd(fd, BACKUP_COPY, &c, sizeof(c)) == BACKUP_BAD,
	    "guest: a COPY short, or with no point: BAD");
	check(cmd(fd, BACKUP_READ, &rd, sizeof(rd) - 1) == BACKUP_BAD,
	    "guest: a READ short: BAD");
	rd.flags = 0x80;
	check(cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: a READ with a flag it does not know: BAD");
	rd.flags = 0;
	rd.len = BACKUP_READ_MAX + 1;
	check(cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: a READ past its max: BAD");
	memset(rd.name, 'a', sizeof(rd.name));
	rd.len = 1;
	check(cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: a READ whose name does not end: BAD");
	memset(&pb, 0, sizeof(pb));
	(void)snprintf(pb.name, sizeof(pb.name), "h0");
	check(cmd(fd, BACKUP_PUBLISH, &pb, sizeof(pb) - 1) == BACKUP_BAD &&
	    cmd(fd, BACKUP_PUBLISH, &pb, sizeof(pb)) == BACKUP_BAD,
	    "guest: a PUBLISH short, or not a copy's name: BAD");
	memset(pb.part, 'a', sizeof(pb.part));
	(void)snprintf(pb.name, sizeof(pb.name), "%s", C1);
	check(cmd(fd, BACKUP_PUBLISH, &pb, sizeof(pb)) == BACKUP_BAD,
	    "guest: a PUBLISH whose part does not end: BAD");
	check(cmd(fd, BACKUP_DONE, NULL, 0) == BACKUP_OK && ended(fd),
	    "guest: still served after each, DONE the end");
	agent_end(fd, pid);
	(void)unlinkat(root_fd, "lock", 0);
}

/*
 * A MOUNT that fails after the place's directory opened (another writer
 * holds the lock): the place let go, nothing served on it, a MOUNT
 * again taken.
 */
static void
test_mount_failed(void)
{
	struct backup_mount	m;
	char			name[BACKUP_NAME_MAX];
	pid_t			pid;
	int			fd, held;

	/* After the fork: the child inherits no fd of the lock. */
	fd = agent(&pid);
	held = place_lock(root_fd);
	mount_set(&m, BACKUP_USB, "");
	memset(name, 0, sizeof(name));
	(void)snprintf(name, sizeof(name), "h0");
	check(held >= 0 && cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) ==
	    BACKUP_LOCKED, "guest: a MOUNT whose lock another holds: LOCKED");
	check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_LIST, NULL, 0) == BACKUP_BAD,
	    "guest: after it, GET and LIST: BAD, the place let go");
	if (held >= 0)
		(void)close(held);
	check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_OK,
	    "guest: the lock free, a MOUNT again: mounted");
	(void)cmd(fd, BACKUP_DONE, NULL, 0);
	agent_end(fd, pid);
	(void)unlinkat(root_fd, "lock", 0);
}

/* An NFS or SMB MOUNT as the agent hands it to mount(2). */
static void
test_net(void)
{
	struct backup_mount	m;
	const char		*type;
	char			src[300], opts[640];

	mount_set(&m, BACKUP_NFS, "");
	(void)snprintf(m.addr, sizeof(m.addr), "10.0.0.1:/export");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_OK && strcmp(type, "nfs4") == 0 &&
	    strcmp(src, "10.0.0.1:/export") == 0 && strcmp(opts,
	    "vers=4.2,addr=10.0.0.1,soft,timeo=100,retrans=3") == 0,
	    "net: NFS, its source and options");
	(void)snprintf(m.addr, sizeof(m.addr), "[fd00::1]:/export");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_OK && strstr(opts, "addr=fd00::1,") != NULL,
	    "net: NFS over v6, the address out of its brackets");
	(void)snprintf(m.addr, sizeof(m.addr), "nas.lan:/export");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: NFS by a name, not an address: BAD");
	(void)snprintf(m.addr, sizeof(m.addr), "10.0.0.1/export");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: NFS with no \":/\": BAD");

	mount_set(&m, BACKUP_SMB, "");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/share/dir");
	(void)snprintf(m.user, sizeof(m.user), "u");
	(void)snprintf(m.pass, sizeof(m.pass), "p");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_OK && strcmp(type, "cifs") == 0 &&
	    strcmp(src, "//10.0.0.1/share") == 0 &&
	    strstr(opts, ",prefixpath=dir") != NULL &&
	    strstr(opts, "username=u,password=p,") != NULL,
	    "net: SMB, the share its source, the directory below it");
	(void)snprintf(m.user, sizeof(m.user), "u,uid=0");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the user: BAD");
	(void)snprintf(m.user, sizeof(m.user), "u");
	(void)snprintf(m.pass, sizeof(m.pass), "p,uid=0");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the password: BAD");
	(void)snprintf(m.pass, sizeof(m.pass), "p");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/sh,uid=0");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the share (unc=): BAD");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/share/d,uid=0");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the directory: BAD");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1//x");
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB with no share: BAD");
	m.kind = BACKUP_USB;
	check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: not a network kind: BAD");
}

/*
 * The bytes the fake agent answers its one command with: records built
 * by ans_hdr, ans_put and ans_reply.
 */
static uint8_t	ans[1024];
static size_t	nans;

static void
ans_put(const void *p, size_t n)
{
	if (nans + n <= sizeof(ans)) {
		memcpy(ans + nans, p, n);
		nans += n;
	}
}

static void
ans_hdr(uint16_t t, uint32_t len)
{
	struct backup_hdr	h;

	backup_hdr_set(&h, t, len);
	ans_put(&h, sizeof(h));
}

/* A REPLY's header and fixed part: code, then extra bytes to follow. */
static void
ans_reply(uint32_t code, size_t extra)
{
	struct backup_reply	r;

	ans_hdr(BACKUP_REPLY, (uint32_t)(sizeof(r) + extra));
	memset(&r, 0, sizeof(r));
	r.code = code;
	ans_put(&r, sizeof(r));
}

/*
 * The fake agent: one command read whole, ans written, its end closed.
 * dom0's end, attached as the monitor attaches its VM's, into vm.
 */
static pid_t
fake(struct backup_vm *vm)
{
	static char		pl[4096];
	struct backup_hdr	h;
	pid_t			pid;
	int			sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		if (readn(sv[1], &h, sizeof(h)) == 0 && h.len <= sizeof(pl) &&
		    (h.len == 0 || readn(sv[1], pl, h.len) == 0))
			(void)write(sv[1], ans, nans);
		_exit(0);
	}
	(void)close(sv[1]);
	if (backup_vm_attach(vm, sv[0]) != 0)
		return (-1);
	vm->ms = WAIT_MS;
	return (pid);
}

static void
fake_end(struct backup_vm *vm, pid_t pid)
{
	int	st;

	backup_vm_kill(vm);
	if (pid > 0)
		(void)waitpid(pid, &st, 0);
}

/* A LIST answered with ans: its code, the beats heard into *beats. */
static int
dom0_list(uint32_t *beats)
{
	struct backup_vm	vm;
	size_t			len;
	pid_t			pid;
	int			rc;

	pid = fake(&vm);
	rc = backup_vm_list(&vm, &len);
	*beats = vm.beats;
	fake_end(&vm, pid);
	nans = 0;
	return (rc);
}

/* PROGRESS: a header alone, each one a beat; one with a payload, -1. */
static void
test_progress(void)
{
	uint64_t	n = 1 << 20;
	uint32_t	beats;

	ans_hdr(BACKUP_PROGRESS, 0);
	ans_hdr(BACKUP_PROGRESS, 0);
	ans_reply(BACKUP_OK, 0);
	check(dom0_list(&beats) == BACKUP_OK && beats == 2,
	    "dom0: two PROGRESS then the REPLY: two beats, OK");
	ans_hdr(BACKUP_PROGRESS, sizeof(n));
	ans_put(&n, sizeof(n));
	ans_reply(BACKUP_OK, 0);
	check(dom0_list(&beats) == -1 && beats == 0,
	    "dom0: a PROGRESS with a payload: -1, out of shape");
}

int
main(int argc, char **argv)
{
	char	d[PATH_MAX], b[PATH_MAX];

	(void)argc;
	(void)signal(SIGPIPE, SIG_IGN);
	printf("the backup wire's parsers:\n");
	(void)snprintf(b, sizeof(b), "%s", argv[0]);
	(void)snprintf(d, sizeof(d), "%s/backup-wire.XXXXXX", dirname(b));
	if (mkdtemp(d) == NULL || (root_fd = open(d, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		perror("scratch dir");
		return (1);
	}
	test_headers();
	test_commands();
	test_mount_failed();
	test_net();
	test_progress();
	(void)close(root_fd);
	if (rmdir(d) != 0)
		perror(d);
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
