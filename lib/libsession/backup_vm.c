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
 * backup_vm.c -- dom0's end of ttvm's bus (backup_vm.h).  The
 * VM is untrusted: a reply is read whole, its header checked, its length
 * held to what the command allows, before a field of it is used; a VM
 * that answers otherwise, or not within vm->ms, is said to and killed.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libsession/backup_vm.h"
#include "lib/libsession/session_caps.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/session.h"	/* SESSION_VM_FILE_MAX */
#include "lib/libsession/session_uid.h"	/* TTVM_UID */
#include "lib/libcompat/closefrom.h"
#include "lib/libdigest/sha256.h"

#define BACKUP_VM_MS	120000		/* a reply's limit: 120 s */
#define BACKUP_VM_RAM	"536870912"	/* 512 MiB */
#define BACKUP_VM_FD	20		/* the fds' floor before the exec */

/* A message's end: vm->ms from now, never past the job's. */
static uint64_t
msg_end(const struct backup_vm *vm)
{
	uint64_t	e = session_now_ms() + (uint64_t)vm->ms;

	return (vm->by_ms != 0 && vm->by_ms < e ? vm->by_ms : e);
}

/* len bytes of one message, all by end (msg_end's), not each poll's. */
static int
io_full(struct backup_vm *vm, void *p, size_t len, int wr, uint64_t end)
{
	char		*c = p;
	struct pollfd	 pf;
	ssize_t		 n;
	uint64_t	 t;
	int		 rv;

	while (len > 0) {
		if ((t = session_now_ms()) >= end) {
			if (vm->by_ms != 0 && t >= vm->by_ms)
				vm->late = 1;
			return (-1);
		}
		pf.fd = vm->bus;
		pf.events = wr ? POLLOUT : POLLIN;
		if ((rv = poll(&pf, 1, (int)(end - t))) < 0 && errno == EINTR)
			continue;
		if (rv == 0)
			continue;	/* the end's check above */
		if (rv != 1)
			return (-1);
		n = wr ? send(vm->bus, c, len, MSG_NOSIGNAL) :
		    read(vm->bus, c, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return (-1);
		c += n;
		len -= (size_t)n;
	}
	return (0);
}

int
backup_vm_cmd(struct backup_vm *vm, uint16_t type, const void *p1,
    size_t l1, const void *p2, size_t l2, struct backup_reply *r,
    size_t *extra, uint32_t max)
{
	struct backup_hdr	h;
	uint64_t		end;

	*extra = 0;
	memset(r, 0, sizeof(*r));
	/* A job with no end (by_ms 0) is a bug: one PROGRESS holds it. */
	if (vm->bus < 0 || vm->by_ms == 0 || l1 + l2 > BACKUP_PAYLOAD_MAX)
		return (-1);
	backup_hdr_set(&h, type, (uint32_t)(l1 + l2));
	end = msg_end(vm);
	if (io_full(vm, &h, sizeof(h), 1, end) != 0 ||
	    (l1 > 0 && io_full(vm, (void *)(uintptr_t)p1, l1, 1, end) != 0) ||
	    (l2 > 0 && io_full(vm, (void *)(uintptr_t)p2, l2, 1, end) != 0))
		return (-1);
	if (max > BACKUP_PAYLOAD_MAX - sizeof(*r))
		max = BACKUP_PAYLOAD_MAX - sizeof(*r);
	/* Each PROGRESS restarts the limit; anything else is the reply. */
	for (;;) {
		end = msg_end(vm);
		if (io_full(vm, &h, sizeof(h), 0, end) != 0)
			return (-1);
		if (!backup_hdr_ok(&h, BACKUP_PROGRESS) || h.len != 0)
			break;
		vm->beats++;
	}
	if (!backup_reply_ok(&h, max) || io_full(vm, r, sizeof(*r), 0,
	    end) != 0)
		return (-1);
	*extra = h.len - sizeof(*r);
	if (*extra > 0 && io_full(vm, vm->buf, *extra, 0, end) != 0)
		return (-1);
	return (r->code > BACKUP_OTHER ? -1 : (int)r->code);
}

/* fd above BACKUP_VM_FD, close-on-exec, the first kept: the caller's. */
static int
high(int fd)
{
	int	h;

	if (fd < 0)
		return (-1);
	h = fcntl(fd, F_DUPFD_CLOEXEC, BACKUP_VM_FD);
	return (h);
}

/* path opened with flags, above BACKUP_VM_FD (high): its fd, or -1. */
static int
high_open(const char *path, int flags)
{
	int	fd, h;

	if ((fd = open(path, flags | O_CLOEXEC)) < 0)
		return (-1);
	h = high(fd);
	(void)close(fd);
	return (h);
}

/*
 * The VMM's identity, as the monitor's launch gives ttvm
 * (session_backup_config): TTVM_UID and its group, no other group, no
 * new privileges.  A caller that is not root has none to drop.
 */
static int
drop(void)
{
	uid_t	u = TTVM_UID;

	if (geteuid() == 0 && session_caps_setid(u, u) != 0)
		return (-1);
	return (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
}

/*
 * swm-vmm (vmm) as ttvm, booting kernel, the tree's signed blob
 * held to hash (-k -B -K, as the monitor launches a VM): place_fd its
 * place disk (-b; -1 none: a network place), point_fd its point (-r; -1
 * none), log its console's file (-1 dom0's stderr), net_fd a NIC's tap
 * (-n, with the kernel's ip= as -N; -1 none).  The fds are the caller's,
 * still open after.  swm-vmm and /dev/kvm are opened as the caller (11,
 * run by its fd; 10, -M): TTVM_UID (drop) may reach neither by its
 * path.  0, or -1.
 */
static int
start(struct backup_vm *vm, const char *vmm, int kernel, const char *hash,
    int place_fd, int point_fd, int log, int net_fd, const char *netip)
{
	char	*argv[26];
	int	 sv[2], pf = -1, rf = -1, lf = -1, bf = -1, kf = -1, nf = -1;
	int	 xf = -1, mf = -1, i = 0, nul;
	pid_t	 parent;

	memset(vm, 0, sizeof(*vm));
	vm->pid = -1;
	vm->bus = -1;
	vm->ms = BACKUP_VM_MS;
	if ((vm->buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL)
		return (-1);
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		free(vm->buf);
		vm->buf = NULL;
		return (-1);
	}
	/* Out of the way of 5 to 8 first, so no dup2 lands on another. */
	if ((place_fd >= 0 && (pf = high(place_fd)) < 0) ||
	    (point_fd >= 0 && (rf = high(point_fd)) < 0) ||
	    (log >= 0 && (lf = high(log)) < 0) || (bf = high(sv[1])) < 0 ||
	    (kf = high(kernel)) < 0 || (net_fd >= 0 && (nf = high(net_fd)) <
	    0) || (net_fd >= 0 && netip == NULL) ||
	    (xf = high_open(vmm, O_RDONLY)) < 0 ||
	    (mf = high_open("/dev/kvm", O_RDWR)) < 0)
		goto fail;
	/* The tree's signed blob, resolved and held to its digest. */
	argv[i++] = (char *)vmm;
	argv[i++] = (char *)"-k";
	argv[i++] = (char *)"8";
	argv[i++] = (char *)"-B";
	argv[i++] = (char *)"-K";
	argv[i++] = (char *)hash;
	argv[i++] = (char *)"-p";
	argv[i++] = (char *)"-m";
	argv[i++] = (char *)BACKUP_VM_RAM;
	argv[i++] = (char *)"-f";
	argv[i++] = (char *)"7";
	argv[i++] = (char *)"-M";
	argv[i++] = (char *)"10";
	if (pf >= 0) {
		argv[i++] = (char *)"-b";
		argv[i++] = (char *)"5";
	}
	if (rf >= 0) {
		argv[i++] = (char *)"-r";
		argv[i++] = (char *)"6";
	}
	if (nf >= 0) {
		argv[i++] = (char *)"-n";
		argv[i++] = (char *)"9";
		argv[i++] = (char *)"-N";
		argv[i++] = (char *)(uintptr_t)netip;
	}
	argv[i] = NULL;
	parent = getpid();
	if ((vm->pid = fork()) == -1)
		goto fail;
	if (vm->pid == 0) {
		/*
		 * The child holds only stdio, the disks and the bus before it
		 * runs swm-vmm: a monitor's GPU files and every other, swept
		 * (doc/design-dom0-priority.md, Rule 3).  Its stdin /dev/null:
		 * never rescue's terminal.
		 */
		if ((nul = open("/dev/null", O_RDONLY)) < 0 ||
		    dup2(nul, 0) < 0 || (pf >= 0 && dup2(pf, 5) < 0) ||
		    (rf >= 0 && dup2(rf, 6) < 0) || dup2(bf, 7) < 0 ||
		    dup2(kf, 8) < 0 || (nf >= 0 && dup2(nf, 9) < 0) ||
		    dup2(mf, 10) < 0 || dup2(xf, 11) < 0 ||
		    fcntl(11, F_SETFD, FD_CLOEXEC) != 0 ||
		    (lf >= 0 && (dup2(lf, 1) < 0 || dup2(lf, 2) < 0)))
			_exit(127);
		(void)close(3);
		(void)close(4);
		if (pf < 0)
			(void)close(5);
		if (rf < 0)
			(void)close(6);
		if (nf < 0)
			(void)close(9);
		closefrom(12);
		(void)setpgid(0, 0);
		/*
		 * Its caller gone, it goes: an orphan would hold the place's
		 * O_EXCL.  After the drop, which clears it; its exec keeps it.
		 */
		if (drop() != 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
		    getppid() != parent)
			_exit(127);
		fexecve(11, argv, environ);
		_exit(127);
	}
	(void)close(sv[1]);
	vm->bus = sv[0];
	sv[0] = sv[1] = -1;
	i = 0;
fail:
	if (pf >= 0)
		(void)close(pf);
	if (rf >= 0)
		(void)close(rf);
	if (lf >= 0)
		(void)close(lf);
	if (bf >= 0)
		(void)close(bf);
	if (kf >= 0)
		(void)close(kf);
	if (nf >= 0)
		(void)close(nf);
	if (xf >= 0)
		(void)close(xf);
	if (mf >= 0)
		(void)close(mf);
	if (sv[0] >= 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		free(vm->buf);
		vm->buf = NULL;
		return (-1);
	}
	return (0);
}

int
backup_vm_start_tree(struct backup_vm *vm, const char *root, int place_fd,
    int point_fd, int log, char *err, size_t errlen)
{
	return (backup_vm_start_tree_net(vm, root, place_fd, point_fd, log, -1,
	    NULL, err, errlen));
}

int
backup_vm_start_tree_net(struct backup_vm *vm, const char *root,
    int place_fd, int point_fd, int log, int net_fd, const char *netip,
    char *err, size_t errlen)
{
	static const char *const	 cand[] = { "bin/swm-vmm",
	    "build/vmm/swm-vmm" };
	char				 vmm[PATH_MAX], blob[PATH_MAX];
	char				 hash[SHA256_HEX];
	size_t				 k;
	off_t				 size;
	int				 kfd, rv;

	for (k = 0; k < sizeof(cand) / sizeof(cand[0]); k++)
		if (snprintf(vmm, sizeof(vmm), "%s/%s", root, cand[k]) <
		    (int)sizeof(vmm) && access(vmm, X_OK) == 0)
			break;
	if (k == sizeof(cand) / sizeof(cand[0])) {
		(void)snprintf(err, errlen, "no swm-vmm in %s", root);
		return (-1);
	}
	/* Opened as the launcher opens a VM's, the tree as hostile media. */
	if ((kfd = kernel_blob_resolve(root, NULL, "ttvm",
	    (off_t)SESSION_VM_FILE_MAX, blob, sizeof(blob), hash, sizeof(hash),
	    &size, err, errlen)) < 0)
		return (-1);
	rv = start(vm, vmm, kfd, hash, place_fd, point_fd, log, net_fd, netip);
	(void)close(kfd);
	if (rv != 0)
		(void)snprintf(err, errlen, "swm-vmm did not start");
	return (rv);
}

int
backup_vm_attach(struct backup_vm *vm, int bus)
{
	memset(vm, 0, sizeof(*vm));
	vm->pid = -1;
	vm->bus = bus;
	vm->ms = BACKUP_VM_MS;
	return ((vm->buf = malloc(BACKUP_PAYLOAD_MAX)) == NULL ? -1 : 0);
}

/* The VM reaped within ms: 1 when it powered off of itself. */
static int
reaped(struct backup_vm *vm, int ms)
{
	int	st, i;

	if (vm->pid == -1)
		return (1);
	for (i = 0; i < ms / 100; i++) {
		if (waitpid(vm->pid, &st, WNOHANG) == vm->pid) {
			vm->pid = -1;
			return (WIFEXITED(st) && WEXITSTATUS(st) == 0);
		}
		(void)poll(NULL, 0, 100);
	}
	return (0);
}

void
backup_vm_kill(struct backup_vm *vm)
{
	int	st;

	if (vm->pid > 0) {
		(void)kill(vm->pid, SIGKILL);
		(void)waitpid(vm->pid, &st, 0);
		vm->pid = -1;
	}
	if (vm->bus >= 0)
		(void)close(vm->bus);
	vm->bus = -1;
	free(vm->buf);
	vm->buf = NULL;
}

int
backup_vm_done(struct backup_vm *vm)
{
	struct backup_reply	r;
	size_t			extra;
	int			ok;

	ok = backup_vm_cmd(vm, BACKUP_DONE, NULL, 0, NULL, 0, &r, &extra,
	    0) == BACKUP_OK && reaped(vm, vm->ms);
	backup_vm_kill(vm);
	return (ok ? 0 : -1);
}

int
backup_vm_mount_usb(struct backup_vm *vm, const char *uuid, const char *path,
    struct backup_reply *r, char *uuid_out)
{
	return (backup_vm_mount_usb_flags(vm, 0, uuid, path, r, uuid_out));
}

int
backup_vm_mount_usb_flags(struct backup_vm *vm, unsigned flags,
    const char *uuid, const char *path, struct backup_reply *r,
    char *uuid_out)
{
	struct backup_mount	m;
	size_t			extra;
	int			rc;

	memset(&m, 0, sizeof(m));
	m.kind = BACKUP_USB;
	m.flags = flags;
	if (snprintf(m.uuid, sizeof(m.uuid), "%s", uuid) >=
	    (int)sizeof(m.uuid) || snprintf(m.path, sizeof(m.path), "%s",
	    path) >= (int)sizeof(m.path))
		return (BACKUP_BAD);
	rc = backup_vm_cmd(vm, BACKUP_MOUNT, &m, sizeof(m), NULL, 0, r, &extra,
	    BACKUP_UUID_TEXT);
	/* The UUID is the record's address: out of shape, -1. */
	if (rc == BACKUP_OK && (extra != BACKUP_UUID_TEXT ||
	    !backup_uuid_ok(vm->buf)))
		return (-1);
	if (rc == BACKUP_OK && uuid_out != NULL)
		memcpy(uuid_out, vm->buf, BACKUP_UUID_TEXT);
	return (rc);
}

int
backup_vm_mount_net(struct backup_vm *vm, unsigned kind, const char *addr,
    const char *user, const char *pass, struct backup_reply *r)
{
	return (backup_vm_mount_net_flags(vm, 0, kind, addr, "", user, pass,
	    r));
}

int
backup_vm_mount_net_flags(struct backup_vm *vm, unsigned flags,
    unsigned kind, const char *addr, const char *path, const char *user,
    const char *pass, struct backup_reply *r)
{
	struct backup_mount	m;
	size_t			extra;
	int			rc;

	memset(&m, 0, sizeof(m));
	m.kind = kind;
	m.flags = flags;
	if ((kind != BACKUP_NFS && kind != BACKUP_SMB) ||
	    snprintf(m.addr, sizeof(m.addr), "%s", addr) >=
	    (int)sizeof(m.addr) || snprintf(m.path, sizeof(m.path), "%s",
	    path) >= (int)sizeof(m.path) || snprintf(m.user, sizeof(m.user),
	    "%s", user != NULL ? user : "") >= (int)sizeof(m.user) ||
	    snprintf(m.pass, sizeof(m.pass), "%s", pass != NULL ? pass : "") >=
	    (int)sizeof(m.pass)) {
		explicit_bzero(&m, sizeof(m));
		return (BACKUP_BAD);
	}
	rc = backup_vm_cmd(vm, BACKUP_MOUNT, &m, sizeof(m), NULL, 0, r, &extra,
	    BACKUP_UUID_TEXT);
	explicit_bzero(&m, sizeof(m));		/* held the SMB password */
	return (rc);
}

/* A name in its wire field, NUL-padded; -1 when it does not fit. */
static int
wire_name(char n[BACKUP_NAME_MAX], const char *name)
{
	memset(n, 0, BACKUP_NAME_MAX);
	return (snprintf(n, BACKUP_NAME_MAX, "%s", name) >= BACKUP_NAME_MAX ?
	    -1 : 0);
}

int
backup_vm_get(struct backup_vm *vm, const char *name, void *out, size_t max,
    size_t *len)
{
	struct backup_reply	r;
	char			n[BACKUP_NAME_MAX];
	int			rc;

	*len = 0;
	if (wire_name(n, name) != 0)
		return (BACKUP_BAD);
	rc = backup_vm_cmd(vm, BACKUP_GET, n, sizeof(n), NULL, 0, &r, len,
	    (uint32_t)max);
	if (rc == BACKUP_OK)
		memcpy(out, vm->buf, *len);
	return (rc);
}

int
backup_vm_put(struct backup_vm *vm, const char *name, const void *p,
    size_t len)
{
	struct backup_reply	r;
	char			n[BACKUP_NAME_MAX];
	size_t			extra;

	if (wire_name(n, name) != 0)
		return (BACKUP_BAD);
	return (backup_vm_cmd(vm, BACKUP_PUT, n, sizeof(n), p, len, &r,
	    &extra, 0));
}

int
backup_vm_unlink(struct backup_vm *vm, const char *name)
{
	struct backup_reply	r;
	char			n[BACKUP_NAME_MAX];
	size_t			extra;

	if (wire_name(n, name) != 0)
		return (BACKUP_BAD);
	return (backup_vm_cmd(vm, BACKUP_UNLINK, n, sizeof(n), NULL, 0, &r,
	    &extra, 0));
}

int
backup_vm_list(struct backup_vm *vm, size_t *len)
{
	struct backup_reply	r;
	int			rc;

	rc = backup_vm_cmd(vm, BACKUP_LIST, NULL, 0, NULL, 0, &r, len,
	    BACKUP_PAYLOAD_MAX);
	/* Each name NUL-ended: the last byte, when there are any. */
	if (rc == BACKUP_OK && *len > 0 && vm->buf[*len - 1] != '\0')
		return (-1);
	return (rc);
}

int
backup_vm_read(struct backup_vm *vm, const char *name, uint64_t off,
    uint32_t len, void *out, uint32_t *got)
{
	struct backup_read	rd;
	struct backup_reply	r;
	size_t			extra;
	int			rc;

	*got = 0;
	memset(&rd, 0, sizeof(rd));
	if (snprintf(rd.name, sizeof(rd.name), "%s", name) >=
	    (int)sizeof(rd.name) || len > BACKUP_READ_MAX)
		return (BACKUP_BAD);
	rd.off = off;
	rd.len = len;
	rd.flags = off % 512 == 0 && len % 512 == 0 ? BACKUP_READ_DIRECT : 0;
	rc = backup_vm_cmd(vm, BACKUP_READ, &rd, sizeof(rd), NULL, 0, &r,
	    &extra, len);
	if (rc == BACKUP_OK) {
		memcpy(out, vm->buf, extra);
		*got = (uint32_t)extra;
	}
	return (rc);
}

int
backup_vm_copy(struct backup_vm *vm, const struct backup_copy *c,
    const struct backup_range *r, const void *man, char part[BACKUP_PART_LEN],
    uint64_t *written)
{
	struct backup_reply	 rp;
	size_t			 extra, rl = (size_t)c->nranges * sizeof(*r);
	char			*p;
	int			 rc;

	*written = 0;
	memset(part, 0, BACKUP_PART_LEN);
	if (rl + c->manlen > BACKUP_PAYLOAD_MAX - sizeof(*c) ||
	    (p = malloc(rl + c->manlen + 1)) == NULL)
		return (BACKUP_BAD);
	memcpy(p, r, rl);
	memcpy(p + rl, man, c->manlen);
	rc = backup_vm_cmd(vm, BACKUP_COPY, c, sizeof(*c), p, rl + c->manlen,
	    &rp, &extra, BACKUP_PART_LEN);
	free(p);
	if (rc == BACKUP_OK) {
		if (extra != BACKUP_PART_LEN ||
		    memchr(vm->buf, '\0', BACKUP_PART_LEN) == NULL)
			return (-1);
		memcpy(part, vm->buf, BACKUP_PART_LEN);
		*written = rp.a;
	}
	return (rc);
}

int
backup_vm_publish(struct backup_vm *vm, const char *name, const char *part)
{
	struct backup_publish	p;
	struct backup_reply	r;
	size_t			extra;

	memset(&p, 0, sizeof(p));
	if (snprintf(p.name, sizeof(p.name), "%s", name) >=
	    (int)sizeof(p.name) || snprintf(p.part, sizeof(p.part), "%s",
	    part) >= (int)sizeof(p.part))
		return (BACKUP_BAD);
	return (backup_vm_cmd(vm, BACKUP_PUBLISH, &p, sizeof(p), NULL, 0, &r,
	    &extra, 0));
}

/* The whole disk fd is, its name under /sys/block, into out.  0, or -1. */
static int
backup_disk_name(int fd, char *out, size_t len)
{
	struct stat	 st;
	char		 p[64], real[PATH_MAX];
	const char	*base;

	if (fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode) ||
	    (size_t)snprintf(p, sizeof(p), "/sys/dev/block/%u:%u",
	    major(st.st_rdev), minor(st.st_rdev)) >= sizeof(p) ||
	    realpath(p, real) == NULL || (base = strrchr(real, '/')) == NULL ||
	    strlcpy(out, base + 1, len) >= len)
		return (-1);
	return (0);
}

/* prog exec'd with disk ("-" none) its argument, as backup_agent_on says. */
static pid_t
backup_agent_spawn(const char *prog, const char *disk, int point_fd,
    int *bus)
{
	int	sv[2], b, p;
	pid_t	pid;

	*bus = -1;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);
	if ((pid = fork()) == 0) {
		(void)signal(SIGTERM, SIG_DFL);
		(void)signal(SIGINT, SIG_DFL);
		(void)signal(SIGPIPE, SIG_DFL);
		/* Both above where they go first: either may be 3 or 4. */
		b = fcntl(sv[1], F_DUPFD, 10);
		p = point_fd >= 0 ? fcntl(point_fd, F_DUPFD, 10) : -1;
		if (b < 0 || (point_fd >= 0 && p < 0) || dup2(b, 4) != 4 ||
		    (p >= 0 ? dup2(p, 3) != 3 :
		    close(3) != 0 && errno != EBADF))
			_exit(127);
		closefrom(5);
		execl(prog, "ttd-place", disk, (char *)NULL);
		_exit(127);
	}
	(void)close(sv[1]);
	if (pid == -1) {
		(void)close(sv[0]);
		return (-1);
	}
	*bus = sv[0];
	return (pid);
}

pid_t
backup_agent_on(const char *prog, int disk_fd, int point_fd, int *bus)
{
	char	disk[32] = "-";

	*bus = -1;
	if (disk_fd >= 0 && backup_disk_name(disk_fd, disk,
	    sizeof(disk)) != 0) {
		errno = ENODEV;
		return (-1);
	}
	return (backup_agent_spawn(prog, disk, point_fd, bus));
}

int
backup_agent_start(struct backup_vm *vm, const char *prog, int disk_fd,
    char *err, size_t errlen)
{
	pid_t	pid;
	int	bus;

	if ((pid = backup_agent_on(prog, disk_fd, -1, &bus)) < 0) {
		(void)snprintf(err, errlen, "%s: %s", prog, strerror(errno));
		return (-1);
	}
	if (backup_vm_attach(vm, bus) != 0) {
		(void)close(bus);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		(void)snprintf(err, errlen, "no memory");
		return (-1);
	}
	vm->pid = pid;
	return (0);
}
