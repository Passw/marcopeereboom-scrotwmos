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
 * test_backup_wire -- ttvm's wire (vmm/backup_wire.h) parsed
 * at its guest end, on the host: the agent's own command loop
 * (lib/libtt/serve.c) in a child on a socket pair, its mount this
 * test's (a scratch directory beside this binary), fed records that are
 * short, long, of no known type, cut off, or with fields that do not
 * end.  Each must be refused (BAD) or end the bus, never used.  And at
 * dom0's end (lib/libsession/backup_vm.c), against an agent of this
 * test's that answers each command with the bytes a row gives: replies
 * out of shape must give -1 (the VM killed), never a field used.  And
 * the VM's start: a tree of this test's, signed with a key made here
 * (signify, or SKIP), its swm-vmm a script that says what its stdin is.
 * No root, no KVM.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libtt/place.h"
#include "lib/libtt/serve.h"
#include "lib/libsession/backup_vm.h"
#include "tally.h"

#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <malloc.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define C1	"c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1c1"
#define WAIT_MS	5000
#define UUID	"0123abcd-0000-4000-8000-00000000c0de"


/* The scratch directory: the "file system" this test's mount gives. */
static int	root_fd = -1;

static uint32_t	mounted_flags(void);

/*
 * The agent's mount here: m's path below the scratch directory.  Its
 * flags written to the scratch's "flags" file, for the test to read: the
 * agent's child has no other way back.
 */
unsigned
agent_mount(const struct agent_host *h, const struct backup_mount *m,
    char uuid[BACKUP_UUID_TEXT], int *dfd, int *net, uint32_t *why)
{
	int	fd;

	if ((fd = openat(root_fd, "flags", O_CREAT | O_TRUNC | O_WRONLY |
	    O_CLOEXEC, 0600)) >= 0) {
		(void)write(fd, &m->flags, sizeof(m->flags));
		(void)close(fd);
	}
	*net = m->kind != BACKUP_USB;
	(void)snprintf(uuid, BACKUP_UUID_TEXT, "%s", UUID);
	*dfd = place_open(root_fd, m->path, place_make_mode(m->flags));
	return (*dfd >= 0 ? BACKUP_OK : BACKUP_ABSENT);
}

/* Nothing mounted here to undo. */
void
agent_unmount(const struct agent_host *h)
{
}

/* No point: a VM for list, restore or the scrub. */
static unsigned
test_point(int *src)
{
	*src = -1;
	return (BACKUP_OK);
}

static const struct agent_host test_host = { .point = test_point };

/* The agent's end of a socket pair, served in a child; dom0's end. */
static int
agent(pid_t *pid)
{
	int	sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if ((*pid = fork()) == 0) {
		(void)close(sv[0]);
		serve(sv[1], &test_host);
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
		tally_check(send_hdr(fd, &h, NULL, 0, &r, NULL, 0, NULL) == -1,
		    "%s", what);
		agent_end(fd, pid);
	}

	/* Unterminated: a header for 100 bytes, 10 sent, then the end. */
	fd = agent(&pid);
	backup_hdr_set(&h, BACKUP_GET, 100);
	tally_check(write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) &&
	    write(fd, what, 10) == 10 && shutdown(fd, SHUT_WR) == 0 &&
	    ended(fd), "guest: a record cut off: the bus ended, nothing "
	    "answered");
	agent_end(fd, pid);

	fd = agent(&pid);
	tally_check(cmd(fd, 99, NULL, 0) == BACKUP_BAD &&
	    cmd(fd, BACKUP_REPLY, NULL, 0) == BACKUP_BAD,
	    "guest: a type it does not take (99, a REPLY): BAD, the bus kept");
	tally_check(cmd(fd, BACKUP_DONE, NULL, 0) == BACKUP_OK && ended(fd),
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
	tally_check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_LIST, NULL, 0) == BACKUP_BAD &&
	    cmd(fd, BACKUP_PUT, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_UNLINK, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: GET, LIST, PUT, UNLINK, READ before a MOUNT: BAD");

	mount_set(&m, BACKUP_USB, "");
	memset(big, 0, sizeof(big));
	memcpy(big, &m, sizeof(m));
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m) - 1) == BACKUP_BAD &&
	    cmd(fd, BACKUP_MOUNT, big, sizeof(big)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_MOUNT, NULL, 0) == BACKUP_BAD,
	    "guest: a MOUNT short, long or empty: BAD");
	m.kind = 7;
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT of no known kind: BAD");
	mount_set(&m, BACKUP_USB, "");
	memset(m.uuid, 'a', sizeof(m.uuid));
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT whose UUID does not end: BAD, not ABSENT");
	mount_set(&m, BACKUP_USB, "");
	memset(m.path, 'a', sizeof(m.path));
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT whose path does not end: BAD");
	mount_set(&m, BACKUP_SMB, "");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/share");
	memset(m.pass, 'p', sizeof(m.pass));
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT whose password does not end: BAD");
	mount_set(&m, BACKUP_USB, "");
	m.flags = 0x80;
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a MOUNT with a bit it does not know: BAD");

	mount_set(&m, BACKUP_USB, "");
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_OK,
	    "guest: a MOUNT in shape, mounted");
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD,
	    "guest: a second MOUNT: BAD");

	memset(name, 'a', sizeof(name));
	tally_check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_GET, name, sizeof(name) - 1) == BACKUP_BAD,
	    "guest: a GET whose name does not end, or short: BAD");
	memset(name, 0, sizeof(name));
	(void)snprintf(name, sizeof(name), "../x");
	tally_check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD,
	    "guest: a GET of ../x: BAD");
	tally_check(cmd(fd, BACKUP_LIST, name, 1) == BACKUP_BAD,
	    "guest: a LIST with a payload: BAD");
	tally_check(cmd(fd, BACKUP_PUT, name, sizeof(name) - 1) == BACKUP_BAD,
	    "guest: a PUT shorter than its name: BAD");
	memset(two, 0, sizeof(two));
	tally_check(cmd(fd, BACKUP_UNLINK, two, 0) == BACKUP_BAD &&
	    cmd(fd, BACKUP_UNLINK, two, sizeof(two) - 1) == BACKUP_BAD,
	    "guest: an UNLINK empty, or not whole names: BAD");
	memset(two, 'a', sizeof(two));
	tally_check(cmd(fd, BACKUP_UNLINK, two, sizeof(two)) == BACKUP_BAD,
	    "guest: an UNLINK whose names do not end: BAD");
	memset(&c, 0, sizeof(c));
	tally_check(cmd(fd, BACKUP_COPY, &c, sizeof(c) - 1) == BACKUP_BAD &&
	    cmd(fd, BACKUP_COPY, &c, sizeof(c)) == BACKUP_BAD,
	    "guest: a COPY short, or with no point: BAD");
	tally_check(cmd(fd, BACKUP_READ, &rd, sizeof(rd) - 1) == BACKUP_BAD,
	    "guest: a READ short: BAD");
	rd.flags = 0x80;
	tally_check(cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: a READ with a flag it does not know: BAD");
	rd.flags = 0;
	rd.len = BACKUP_READ_MAX + 1;
	tally_check(cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: a READ past its max: BAD");
	memset(rd.name, 'a', sizeof(rd.name));
	rd.len = 1;
	tally_check(cmd(fd, BACKUP_READ, &rd, sizeof(rd)) == BACKUP_BAD,
	    "guest: a READ whose name does not end: BAD");
	memset(&pb, 0, sizeof(pb));
	(void)snprintf(pb.name, sizeof(pb.name), "h0");
	tally_check(cmd(fd, BACKUP_PUBLISH, &pb,
	    sizeof(pb) - 1) == BACKUP_BAD &&
	    cmd(fd, BACKUP_PUBLISH, &pb, sizeof(pb)) == BACKUP_BAD,
	    "guest: a PUBLISH short, or not a copy's name: BAD");
	memset(pb.part, 'a', sizeof(pb.part));
	(void)snprintf(pb.name, sizeof(pb.name), "%s", C1);
	tally_check(cmd(fd, BACKUP_PUBLISH, &pb, sizeof(pb)) == BACKUP_BAD,
	    "guest: a PUBLISH whose part does not end: BAD");
	tally_check(cmd(fd, BACKUP_DONE, NULL, 0) == BACKUP_OK && ended(fd),
	    "guest: still served after each, DONE the end");
	agent_end(fd, pid);
	(void)unlinkat(root_fd, "lock", 0);
	(void)mounted_flags();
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
	tally_check(held >= 0 && cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) ==
	    BACKUP_LOCKED, "guest: a MOUNT whose lock another holds: LOCKED");
	tally_check(cmd(fd, BACKUP_GET, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_LIST, NULL, 0) == BACKUP_BAD,
	    "guest: after it, GET and LIST: BAD, the place let go");
	if (held >= 0)
		(void)close(held);
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_OK,
	    "guest: the lock free, a MOUNT again: mounted");
	(void)cmd(fd, BACKUP_DONE, NULL, 0);
	agent_end(fd, pid);
	(void)unlinkat(root_fd, "lock", 0);
	(void)mounted_flags();
}

/* The flags the last MOUNT handed the agent's mount; ~0 none. */
static uint32_t
mounted_flags(void)
{
	uint32_t	f = ~0U;
	int		fd;

	if ((fd = openat(root_fd, "flags", O_RDONLY | O_CLOEXEC)) >= 0) {
		if (read(fd, &f, sizeof(f)) != (ssize_t)sizeof(f))
			f = ~0U;
		(void)close(fd);
	}
	(void)unlinkat(root_fd, "flags", 0);
	return (f);
}

/* A file below the scratch directory, made with its bytes. */
static void
put_bytes(const char *name, const void *p, size_t n)
{
	int	fd;

	if ((fd = openat(root_fd, name, O_CREAT | O_TRUNC | O_WRONLY |
	    O_CLOEXEC, 0600)) >= 0) {
		(void)write(fd, p, n);
		(void)close(fd);
	}
}

static void
put_file(const char *name, const char *text)
{
	put_bytes(name, text, strlen(text));
}

static int
exists(const char *name)
{
	struct stat	st;

	return (fstatat(root_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0);
}

/*
 * A read-only MOUNT (rescue's list and open): mounted read-only, no
 * probe, no lock, no sweep, every command that writes refused; one on a
 * directory the agent cannot write mounts, where a copy's mount is
 * refused.
 */
static void
test_mount_ro(void)
{
	struct backup_mount	m;
	struct backup_reply	r;
	struct backup_hdr	h;
	struct backup_copy	c;
	struct backup_publish	pb;
	char			name[BACKUP_NAME_MAX], x[256];
	char			put[BACKUP_NAME_MAX + 2];
	size_t			xl;
	pid_t			pid;
	int			fd;

	(void)mkdirat(root_fd, "ro", 0700);
	put_file("ro/h0", "header");
	put_file("ro/" C1, "data, its manifest lost");
	fd = agent(&pid);
	mount_set(&m, BACKUP_USB, "ro");
	m.flags = BACKUP_MOUNT_RO;
	backup_hdr_set(&h, BACKUP_MOUNT, sizeof(m));
	tally_check(send_hdr(fd, &h, &m, sizeof(m), &r, x, sizeof(x), &xl) ==
	    BACKUP_OK && r.flags == 0 && xl == BACKUP_UUID_TEXT &&
	    mounted_flags() == BACKUP_MOUNT_RO,
	    "ro: MOUNT read-only: mounted so, no probe's flags");
	tally_check(!exists("ro/lock") && !exists("ro/probe.part") &&
	    exists("ro/" C1), "ro: no lock made, no probe, the orphan kept "
	    "(no sweep)");
	memset(name, 0, sizeof(name));
	(void)snprintf(name, sizeof(name), "h0");
	backup_hdr_set(&h, BACKUP_GET, sizeof(name));
	tally_check(send_hdr(fd, &h, name, sizeof(name), &r, x, sizeof(x),
	    &xl) ==
	    BACKUP_OK && xl == 6 && memcmp(x, "header", 6) == 0 &&
	    cmd(fd, BACKUP_LIST, NULL, 0) == BACKUP_OK,
	    "ro: GET and LIST served");
	memset(put, 0, sizeof(put));
	(void)snprintf(put, sizeof(put), "h1");
	memset(&c, 0, sizeof(c));
	memset(&pb, 0, sizeof(pb));
	(void)snprintf(pb.name, sizeof(pb.name), "%s", C1);
	(void)snprintf(pb.part, sizeof(pb.part), "0123abcd");
	tally_check(cmd(fd, BACKUP_PUT, put, sizeof(put)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_UNLINK, name, sizeof(name)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_COPY, &c, sizeof(c)) == BACKUP_BAD &&
	    cmd(fd, BACKUP_PUBLISH, &pb, sizeof(pb)) == BACKUP_BAD &&
	    !exists("ro/h1") && exists("ro/h0"),
	    "ro: PUT, UNLINK, COPY, PUBLISH: BAD, nothing changed");
	(void)cmd(fd, BACKUP_DONE, NULL, 0);
	agent_end(fd, pid);

	/* A place this agent cannot write: a full or read-only one. */
	if (geteuid() != 0 && fchmodat(root_fd, "ro", 0500, 0) == 0) {
		fd = agent(&pid);
		mount_set(&m, BACKUP_USB, "ro");
		tally_check(cmd(fd, BACKUP_MOUNT, &m,
		    sizeof(m)) == BACKUP_REFUSED,
		    "ro: a place not writable, a copy's MOUNT: REFUSED");
		m.flags = BACKUP_MOUNT_RO;
		tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_OK &&
		    cmd(fd, BACKUP_LIST, NULL, 0) == BACKUP_OK,
		    "ro: a place not writable, a read-only MOUNT: mounted, "
		    "listed");
		(void)cmd(fd, BACKUP_DONE, NULL, 0);
		agent_end(fd, pid);
		(void)fchmodat(root_fd, "ro", 0700, 0);
	} else
		printf("  SKIP: ro: as root a mode does not stop a write\n");
	(void)mounted_flags();
	(void)unlinkat(root_fd, "ro/h0", 0);
	(void)unlinkat(root_fd, "ro/" C1, 0);
	(void)unlinkat(root_fd, "ro/h1", 0);
	(void)unlinkat(root_fd, "ro/lock", 0);
	(void)unlinkat(root_fd, "ro", AT_REMOVEDIR);
}

/*
 * place init's MOUNT: the path made, a leading "/" the root; any other
 * MOUNT makes nothing; read-only and make at once refused.
 */
static void
test_mount_make(void)
{
	struct backup_mount	m;
	pid_t			pid;
	int			fd;

	fd = agent(&pid);
	mount_set(&m, BACKUP_USB, "absent");
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_ABSENT &&
	    !exists("absent"), "make: a copy's MOUNT of a path not there: "
	    "ABSENT, nothing made");
	m.flags = BACKUP_MOUNT_RO;
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_ABSENT &&
	    !exists("absent"), "make: a read-only MOUNT of it: ABSENT, "
	    "nothing made");
	m.flags = BACKUP_MOUNT_RO | BACKUP_MOUNT_MAKE;
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_BAD &&
	    !exists("absent"), "make: read-only and make at once: BAD");
	mount_set(&m, BACKUP_USB, "/made/backups");
	m.flags = BACKUP_MOUNT_MAKE;
	tally_check(cmd(fd, BACKUP_MOUNT, &m, sizeof(m)) == BACKUP_OK &&
	    exists("made/backups/lock"), "make: place init's MOUNT of "
	    "/made/backups: made below the root, mounted");
	(void)cmd(fd, BACKUP_DONE, NULL, 0);
	agent_end(fd, pid);
	(void)mounted_flags();
	(void)unlinkat(root_fd, "made/backups/lock", 0);
	(void)unlinkat(root_fd, "made/backups", AT_REMOVEDIR);
	(void)unlinkat(root_fd, "made", AT_REMOVEDIR);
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
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_OK && strcmp(type, "nfs4") == 0 &&
	    strcmp(src, "10.0.0.1:/export") == 0 && strcmp(opts,
	    "vers=4.2,addr=10.0.0.1,soft,timeo=100,retrans=3") == 0,
	    "net: NFS, its source and options");
	(void)snprintf(m.addr, sizeof(m.addr), "[fd00::1]:/export");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_OK && strstr(opts, "addr=fd00::1,") != NULL,
	    "net: NFS over v6, the address out of its brackets");
	(void)snprintf(m.addr, sizeof(m.addr), "nas.lan:/export");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: NFS by a name, not an address: BAD");
	(void)snprintf(m.addr, sizeof(m.addr), "10.0.0.1/export");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: NFS with no \":/\": BAD");

	mount_set(&m, BACKUP_SMB, "");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/share/dir");
	(void)snprintf(m.user, sizeof(m.user), "u");
	(void)snprintf(m.pass, sizeof(m.pass), "p");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_OK && strcmp(type, "cifs") == 0 &&
	    strcmp(src, "//10.0.0.1/share/dir") == 0 &&
	    strstr(opts, "prefixpath") == NULL && strstr(opts, "unc=") == NULL &&
	    strstr(opts, "username=u,password=p,") != NULL,
	    "net: SMB, the share its source, the directory below it");
	(void)snprintf(m.user, sizeof(m.user), "u,uid=0");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the user: BAD");
	(void)snprintf(m.user, sizeof(m.user), "u");
	(void)snprintf(m.pass, sizeof(m.pass), "p,uid=0");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the password: BAD");
	(void)snprintf(m.pass, sizeof(m.pass), "p");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/sh,uid=0");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the share (unc=): BAD");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1/share/d,uid=0");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB, a comma in the directory: BAD");
	(void)snprintf(m.addr, sizeof(m.addr), "//10.0.0.1//x");
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
	    BACKUP_BAD, "net: SMB with no share: BAD");
	m.kind = BACKUP_USB;
	tally_check(net_args(&m, src, sizeof(src), &type, opts, sizeof(opts)) ==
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
 * The fake agent: one command read whole, its payload kept in the
 * scratch's "seen" file (seen() reads it), ans written, its end closed.
 * dom0's end, attached as the monitor attaches its VM's, into vm.
 */
static pid_t
fake(struct backup_vm *vm)
{
	static char		pl[4096];
	struct backup_hdr	h;
	struct timespec		ts;
	pid_t			pid;
	int			sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)close(sv[0]);
		if (readn(sv[1], &h, sizeof(h)) == 0 && h.len <= sizeof(pl) &&
		    (h.len == 0 || readn(sv[1], pl, h.len) == 0)) {
			put_bytes("seen", pl, h.len);
			(void)write(sv[1], ans, nans);
		}
		_exit(0);
	}
	(void)close(sv[1]);
	if (backup_vm_attach(vm, sv[0]) != 0 ||
	    clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return (-1);
	vm->ms = WAIT_MS;
	/* The job's end, as the monitor gives one: none is refused. */
	vm->by_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec /
	    1000000 + 10 * WAIT_MS;
	return (pid);
}

/* The payload the fake agent was last sent, at most n bytes; its length. */
static size_t
seen(void *p, size_t n)
{
	ssize_t	got = -1;
	int	fd;

	if (p != NULL && (fd = openat(root_fd, "seen", O_RDONLY |
	    O_CLOEXEC)) >= 0) {
		got = read(fd, p, n);
		(void)close(fd);
	}
	(void)unlinkat(root_fd, "seen", 0);
	return (got > 0 ? (size_t)got : 0);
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
	tally_check(dom0_list(&beats) == BACKUP_OK && beats == 2,
	    "dom0: two PROGRESS then the REPLY: two beats, OK");
	ans_hdr(BACKUP_PROGRESS, sizeof(n));
	ans_put(&n, sizeof(n));
	ans_reply(BACKUP_OK, 0);
	tally_check(dom0_list(&beats) == -1 && beats == 0,
	    "dom0: a PROGRESS with a payload: -1, out of shape");
}

/* A header of the agent's, its every field as given. */
static void
ans_raw(uint32_t magic, uint16_t t, uint16_t version, uint32_t len,
    uint32_t zero)
{
	struct backup_hdr	h;

	h.magic = magic;
	h.type = t;
	h.version = version;
	h.len = len;
	h.zero = zero;
	ans_put(&h, sizeof(h));
}

/* dom0's calls, each against ans: its code. */
static int
call_list(struct backup_vm *vm)
{
	size_t	len;

	return (backup_vm_list(vm, &len));
}

static int
call_get(struct backup_vm *vm)
{
	char	out[4];
	size_t	len;

	return (backup_vm_get(vm, "h0", out, sizeof(out), &len));
}

static char	got_uuid[BACKUP_UUID_TEXT];

static int
call_mount(struct backup_vm *vm)
{
	struct backup_reply	r;

	memset(got_uuid, 0, sizeof(got_uuid));
	return (backup_vm_mount_usb(vm, "", "", &r, got_uuid));
}

static int
call_copy(struct backup_vm *vm)
{
	struct backup_copy	c;
	char			part[BACKUP_PART_LEN];
	uint64_t		w;

	memset(&c, 0, sizeof(c));
	(void)snprintf(c.name, sizeof(c.name), "%s", C1);
	return (backup_vm_copy(vm, &c, NULL, "", part, &w));
}

static uint32_t	got_read;

static int
call_read(struct backup_vm *vm)
{
	char	out[512];

	return (backup_vm_read(vm, "h0", 0, sizeof(out), out, &got_read));
}

/* One call against the bytes in ans; ans emptied after. */
static int
dom0(int (*call)(struct backup_vm *))
{
	struct backup_vm	vm;
	pid_t			pid;
	int			rc;

	pid = fake(&vm);
	rc = call(&vm);
	fake_end(&vm, pid);
	nans = 0;
	(void)seen(NULL, 0);
	return (rc);
}

/* A MOUNT's reply with uuid (BACKUP_UUID_TEXT bytes) after it. */
static void
ans_uuid(const char *uuid, size_t n)
{
	char	u[BACKUP_UUID_TEXT];

	memset(u, 0, sizeof(u));
	memcpy(u, uuid, n);
	ans_reply(BACKUP_OK, sizeof(u));
	ans_put(u, sizeof(u));
}

/*
 * dom0's parse of a hostile agent's replies: each out of shape gives -1
 * (the caller kills the VM) and no field of it is used.
 */
static void
test_dom0_replies(void)
{
	struct backup_reply	r;
	char			x[64];

	ans_raw(0x12345678, BACKUP_REPLY, BACKUP_VERSION, sizeof(r), 0);
	ans_put(&r, sizeof(r));
	tally_check(dom0(call_list) == -1,
	    "dom0: a reply's magic not BKUP: -1");
	ans_raw(BACKUP_MAGIC, BACKUP_LIST, BACKUP_VERSION, sizeof(r), 0);
	memset(&r, 0, sizeof(r));
	ans_put(&r, sizeof(r));
	tally_check(dom0(call_list) == -1, "dom0: a record not a REPLY: -1");
	ans_raw(BACKUP_MAGIC, BACKUP_REPLY, BACKUP_VERSION + 1, sizeof(r),
	    0);
	ans_put(&r, sizeof(r));
	tally_check(dom0(call_list) == -1,
	    "dom0: a reply of another version: -1");
	ans_raw(BACKUP_MAGIC, BACKUP_REPLY, BACKUP_VERSION, sizeof(r), 1);
	ans_put(&r, sizeof(r));
	tally_check(dom0(call_list) == -1, "dom0: a reply's zero word set: -1");
	ans_raw(BACKUP_MAGIC, BACKUP_REPLY, BACKUP_VERSION, sizeof(r) - 1,
	    0);
	ans_put(&r, sizeof(r) - 1);
	tally_check(dom0(call_list) == -1,
	    "dom0: a reply shorter than its fixed part: -1");
	ans_reply(BACKUP_OK, 8);
	ans_put("12345678", 8);
	tally_check(dom0(call_get) == -1,
	    "dom0: a GET's file longer than the caller takes: -1");
	ans_reply(BACKUP_OK, 10);
	ans_put("abc", 3);
	tally_check(dom0(call_list) == -1, "dom0: a reply cut mid-payload: -1");
	ans_reply(BACKUP_OK, 0);
	nans -= sizeof(r) / 2;
	tally_check(dom0(call_list) == -1,
	    "dom0: a reply cut in its fixed part: "
	    "-1");
	tally_check(dom0(call_list) == -1, "dom0: no reply at all, the bus "
	    "closed: -1");
	ans_reply(BACKUP_UNFIT + 1, 0);
	tally_check(dom0(call_list) == -1, "dom0: a code past the last: -1");
	ans_reply(BACKUP_OK, 4);
	ans_put("a\0bc", 4);
	tally_check(dom0(call_list) == -1,
	    "dom0: a LIST whose last name does not "
	    "end: -1");
	ans_reply(BACKUP_OK, 4);
	ans_put("a\0b\0", 4);
	tally_check(dom0(call_list) == BACKUP_OK, "dom0: a LIST in shape: OK");

	ans_reply(BACKUP_OK, 0);
	tally_check(dom0(call_mount) == -1,
	    "dom0: a MOUNT's reply with no UUID: "
	    "-1");
	memset(x, 'a', sizeof(x));
	ans_reply(BACKUP_OK, BACKUP_UUID_TEXT);
	ans_put(x, BACKUP_UUID_TEXT);
	tally_check(dom0(call_mount) == -1,
	    "dom0: a MOUNT's UUID that does not "
	    "end: -1");
	ans_uuid("", 0);
	tally_check(dom0(call_mount) == -1 && got_uuid[0] == '\0',
	    "dom0: an empty UUID: -1 (usb:/ a dead record)");
	ans_uuid("a/b", 3);
	tally_check(dom0(call_mount) == -1 && got_uuid[0] == '\0',
	    "dom0: a UUID with a slash: -1, not used");
	ans_uuid("\x1b[2J", 4);
	tally_check(dom0(call_mount) == -1 && got_uuid[0] == '\0',
	    "dom0: a UUID with a terminal escape: -1, not used");
	ans_uuid("0123456789abcdef0123456789abcdef01234", 37);
	tally_check(dom0(call_mount) == -1, "dom0: a UUID of 37 bytes: -1");
	ans_uuid(UUID, strlen(UUID));
	tally_check(dom0(call_mount) == BACKUP_OK && strcmp(got_uuid,
	    UUID) == 0,
	    "dom0: a UUID in shape: OK, taken");
	ans_uuid("ABCD-1234", 9);
	tally_check(dom0(call_mount) == BACKUP_OK && strcmp(got_uuid,
	    "ABCD-1234") ==
	    0, "dom0: an upper-case UUID: OK");

	memset(x, 'a', sizeof(x));
	ans_reply(BACKUP_OK, BACKUP_PART_LEN);
	ans_put(x, BACKUP_PART_LEN);
	tally_check(dom0(call_copy) == -1,
	    "dom0: a COPY's part that does not end: "
	    "-1");
	ans_reply(BACKUP_OK, 0);
	tally_check(dom0(call_copy) == -1,
	    "dom0: a COPY's reply with no part: -1");
	ans_reply(BACKUP_OK, 600);
	tally_check(dom0(call_read) == -1,
	    "dom0: a READ's bytes past its length: "
	    "-1");
	ans_reply(BACKUP_OK, 100);
	memset(x, 'r', sizeof(x));
	ans_put(x, 64);
	ans_put(x, 36);
	tally_check(dom0(call_read) == BACKUP_OK && got_read == 100,
	    "dom0: a short READ (the file's end): OK, its length");
}

/* dom0's read-only MOUNT: the flag on the wire, the UUID taken. */
static void
test_dom0_mount_ro(void)
{
	struct backup_mount	m;
	struct backup_reply	r;
	struct backup_vm	vm;
	char			uuid[BACKUP_UUID_TEXT], out[BACKUP_UUID_TEXT];
	pid_t			pid;
	int			rc;

	memset(uuid, 0, sizeof(uuid));
	(void)snprintf(uuid, sizeof(uuid), "%s", UUID);
	ans_reply(BACKUP_OK, sizeof(uuid));
	ans_put(uuid, sizeof(uuid));
	pid = fake(&vm);
	rc = backup_vm_mount_usb_flags(&vm, BACKUP_MOUNT_RO, "", "backups",
	    &r, out);
	fake_end(&vm, pid);
	nans = 0;
	tally_check(rc == BACKUP_OK && seen(&m, sizeof(m)) == sizeof(m) &&
	    m.kind == BACKUP_USB && m.flags == BACKUP_MOUNT_RO &&
	    strcmp(m.path, "backups") == 0 && strcmp(out, UUID) == 0,
	    "dom0: a read-only USB MOUNT: BACKUP_MOUNT_RO on the wire");
	ans_reply(BACKUP_OK, 0);
	pid = fake(&vm);
	rc = backup_vm_mount_net_flags(&vm, BACKUP_MOUNT_RO, BACKUP_NFS,
	    "10.0.0.1:/x", "backups/ab", "", "", &r);
	fake_end(&vm, pid);
	nans = 0;
	tally_check(rc == BACKUP_OK && seen(&m, sizeof(m)) == sizeof(m) &&
	    m.kind == BACKUP_NFS && m.flags == BACKUP_MOUNT_RO &&
	    strcmp(m.path, "backups/ab") == 0,
	    "dom0: a read-only NFS MOUNT: BACKUP_MOUNT_RO and its path on the "
	    "wire");
}

static char	tree[PATH_MAX];

/* argv run to its end: 0 when it exited 0. */
static int
run(char *const argv[])
{
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if ((fd = open("/dev/null", O_RDWR)) >= 0) {
			(void)dup2(fd, 0);
			(void)dup2(fd, 1);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

static int
tree_file(const char *rel, const char *text, mode_t mode)
{
	char	p[2 * PATH_MAX];
	int	fd, ok;

	(void)snprintf(p, sizeof(p), "%s/%s", tree, rel);
	if ((fd = open(p, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, mode)) < 0)
		return (-1);
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* This test's binary into the tree at rel, executable. */
static int
self_copy(const char *rel)
{
	char	p[2 * PATH_MAX], buf[65536];
	ssize_t	n;
	int	in, out, ok = 1;

	(void)snprintf(p, sizeof(p), "%s/%s", tree, rel);
	if ((in = open("/proc/self/exe", O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	if ((out = open(p, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC,
	    0700)) < 0) {
		(void)close(in);
		return (-1);
	}
	while (ok && (n = read(in, buf, sizeof(buf))) > 0)
		ok = write(out, buf, (size_t)n) == n;
	ok = ok && n == 0;
	(void)close(in);
	return (close(out) == 0 && ok ? 0 : -1);
}

/* Run as the tree's swm-vmm: where its stdin goes, to its bus (fd 7). */
static int
fake_vmm(void)
{
	char	p[PATH_MAX];
	ssize_t	n;

	if ((n = readlink("/proc/self/fd/0", p, sizeof(p) - 1)) < 0)
		return (1);
	p[n++] = '\n';
	return (write(7, p, (size_t)n) == n ? 0 : 1);
}

/*
 * A tree backup_vm_start_tree takes: a signed index naming a backup blob
 * (any bytes: this swm-vmm boots nothing), the key that signed it, and
 * bin/swm-vmm this test's own binary, which, run as swm-vmm (fake_vmm),
 * writes where its stdin goes to its bus (fd 7): start() runs swm-vmm by
 * its fd, close-on-exec, which a script's interpreter could not open.
 * 0, or -1 (no signify here: SKIP).
 */
static int
tree_make(const char *scratch)
{
	static const char *const	dirs[] = { "", "/bin", "/kernel",
	    "/kernel/keys", "/build", "/build/kernel" };
	char				p[2 * PATH_MAX], sec[2 * PATH_MAX];
	char				pub[2 * PATH_MAX], idx[2 * PATH_MAX];
	char				sig[2 * PATH_MAX];
	size_t				i;

	(void)snprintf(tree, sizeof(tree), "%s/tree", scratch);
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s%s", tree, dirs[i]);
		if (mkdir(p, 0700) != 0)
			return (-1);
	}
	(void)snprintf(sec, sizeof(sec), "%s/kernel.sec", tree);
	(void)snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", tree);
	(void)snprintf(idx, sizeof(idx), "%s/build/kernel/index", tree);
	(void)snprintf(sig, sizeof(sig), "%s/build/kernel/index.sig", tree);
	{
		char *const	gen[] = { (char *)"signify", (char *)"-G",
		    (char *)"-n", (char *)"-p", pub, (char *)"-s", sec, NULL };
		char *const	sign[] = { (char *)"signify", (char *)"-S",
		    (char *)"-s", sec, (char *)"-m", idx, (char *)"-x", sig,
		    NULL };

		if (self_copy("bin/swm-vmm") != 0 ||
		    tree_file("build/kernel/blob", "not a kernel", 0600) != 0 ||
		    tree_file("build/kernel/index", "ttvm 1 "
		    "0000000000000000000000000000000000000000000000000000000000000000"
		    " blob\n", 0600) != 0 || run(gen) != 0 || run(sign) != 0)
			return (-1);
	}
	return (0);
}

static void
tree_rm(void)
{
	static const char *const	files[] = { "bin/swm-vmm",
	    "build/kernel/blob", "build/kernel/index",
	    "build/kernel/index.sig", "kernel/keys/kernel.pub",
	    "kernel.sec" };
	static const char *const	dirs[] = { "/build/kernel", "/build",
	    "/kernel/keys", "/kernel", "/bin", "" };
	char				p[2 * PATH_MAX];
	size_t				i;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", tree, files[i]);
		(void)unlink(p);
	}
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s%s", tree, dirs[i]);
		(void)rmdir(p);
	}
}

/*
 * The VM started from a tree: its stdin /dev/null, never the caller's
 * (rescue's terminal); a start that fails after the reply's buffer is
 * made frees it.
 */
static void
test_dom0_start(const char *scratch)
{
	struct backup_vm	vm;
	struct rlimit		rl, low;
	struct pollfd		pf;
	char			err[256], said[64];
	size_t			before;
	ssize_t			n = -1;
	int			pp[2], saved, k, rc;

	if (tree_make(scratch) != 0) {
		printf("  SKIP: start: no signed tree (signify)\n");
		tree_rm();
		return;
	}
	if (access("/dev/kvm", R_OK | W_OK) != 0) {
		printf("  SKIP: start: no /dev/kvm\n");
		tree_rm();
		return;
	}
	memset(said, 0, sizeof(said));
	if (pipe(pp) != 0 || (saved = dup(0)) < 0 || dup2(pp[0], 0) < 0) {
		tally_check(0, "start: a pipe as this test's stdin");
		return;
	}
	rc = backup_vm_start_tree(&vm, tree, -1, -1, -1, err, sizeof(err));
	(void)dup2(saved, 0);
	(void)close(saved);
	(void)close(pp[0]);
	(void)close(pp[1]);
	if (rc == 0) {
		pf.fd = vm.bus;
		pf.events = POLLIN;
		if (poll(&pf, 1, WAIT_MS) == 1)
			n = read(vm.bus, said, sizeof(said) - 1);
		backup_vm_kill(&vm);
	}
	tally_check(rc == 0 && n > 0 && strcmp(said, "/dev/null\n") == 0,
	    "start: swm-vmm's stdin /dev/null, not the caller's");

	/* One fd left: the kernel's open takes it, the socket pair fails. */
	if ((k = dup(0)) < 0 || getrlimit(RLIMIT_NOFILE, &rl) != 0) {
		tally_check(0, "start: the fd limit");
		return;
	}
	(void)close(k);
	low = rl;
	low.rlim_cur = (rlim_t)k + 2;
	memset(&vm, 0, sizeof(vm));
	before = mallinfo2().hblkhd;
	rc = setrlimit(RLIMIT_NOFILE, &low) == 0 ? backup_vm_start_tree(&vm,
	    tree, -1, -1, -1, err, sizeof(err)) : 0;
	(void)setrlimit(RLIMIT_NOFILE, &rl);
	tally_check(rc == -1 && vm.buf == NULL && mallinfo2().hblkhd == before,
	    "start: no socket pair: -1, the reply's buffer freed");
	tree_rm();
}

int
main(int argc, char **argv)
{
	char	d[PATH_MAX], b[PATH_MAX];

	tally_unplanned();
	(void)argc;
	(void)snprintf(b, sizeof(b), "%s", argv[0]);
	if (strcmp(basename(b), "swm-vmm") == 0)
		return (fake_vmm());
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
	test_mount_ro();
	test_mount_make();
	test_net();
	test_progress();
	test_dom0_mount_ro();
	test_dom0_replies();
	test_dom0_start(d);
	(void)close(root_fd);
	if (rmdir(d) != 0)
		perror(d);
	return (tally_done());
}
