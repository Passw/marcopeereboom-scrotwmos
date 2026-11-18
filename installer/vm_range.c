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
 * The build range (VM_RANGE): a build's work as root of a user and a pid
 * namespace of its own over subordinate ids no account has, its writes
 * held beneath its work directory.  vmb_build's (vm_image_fedora.c), for
 * every build's work.  A container's range (ct_range) is checked the same
 * way, and its abstract sockets scoped by the same Landlock (ct_scope).
 */

#include "installer/install.h"
#include "installer/ct.h"

#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <linux/landlock.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * An entry of the account file path (group: /etc/group's, else
 * /etc/passwd's) whose id is in [start, start + count): said.  Local
 * files alone, no other NSS source.  0 when none, or -1.
 */
static int
range_taken(const char *path, int group, unsigned long start,
    unsigned long count, const char *what)
{
	struct passwd	*pw;
	struct group	*gr;
	const char	*name;
	FILE		*f;
	unsigned long	 id;
	int		 rc = 0;

	if ((f = fopen(path, "re")) == NULL) {
		warn("%s", path);
		return (-1);
	}
	for (;;) {
		if (group) {
			if ((gr = fgetgrent(f)) == NULL)
				break;
			id = gr->gr_gid;
			name = gr->gr_name;
		} else {
			if ((pw = fgetpwent(f)) == NULL)
				break;
			id = pw->pw_uid;
			name = pw->pw_name;
		}
		if (id >= start && id - start < count) {
			warnx("%s: %s's id %lu in %s %lu:%lu", path,
			    name, id, what, start, count);
			rc = -1;
			break;
		}
	}
	(void)fclose(f);
	return (rc);
}

int
vm_range(uid_t *uid, gid_t *gid)
{
	static const char *const	 file[2] = { "/etc/subuid",
	    "/etc/subgid" };
	unsigned long			 start[2], next;
	char				 b[VM_SUBID_MAX + 2], why[256];
	ssize_t				 n;
	int				 i;

	for (i = 0; i < 2; i++) {
		if ((n = vt_slurp(file[i], b, sizeof(b))) < 0 &&
		    errno != ENOENT) {
			warn("%s", file[i]);
			return (-1);
		}
		if (n >= 0 && vm_range_scan(b, (size_t)n, &start[i], &next,
		    why, sizeof(why)) != 0) {
			warnx("%s: %s", file[i], why);
			return (-1);
		}
		if (n < 0 || start[i] == 0) {
			warnx("%s: no " VM_RANGE " range; swmtool update "
			    "lays it", file[i]);
			return (-1);
		}
	}
	if (range_taken("/etc/passwd", 0, start[0], VM_RANGE_IDS,
	    VM_RANGE) != 0 || range_taken("/etc/group", 1, start[1],
	    VM_RANGE_IDS, VM_RANGE) != 0)
		return (-1);
	*uid = (uid_t)start[0];
	*gid = (gid_t)start[1];
	return (0);
}

int
ct_range(const char *owner, uid_t uid, gid_t gid)
{
	static const char *const	 file[2] = { "/etc/subuid",
	    "/etc/subgid" };
	unsigned long			 id[2] = { uid, gid }, next;
	char				 b[VM_SUBID_MAX + 2], why[256];
	ssize_t				 n;
	int				 i;

	for (i = 0; i < 2; i++) {
		if ((n = vt_slurp(file[i], b, sizeof(b))) < 0) {
			warn("%s", file[i]);
			return (-1);
		}
		if (ct_range_scan(b, (size_t)n, owner, id[i], &next, why,
		    sizeof(why)) != 0) {
			warnx("%s: %s", file[i], why);
			return (-1);
		}
	}
	return (range_taken("/etc/passwd", 0, id[0], VM_RANGE_IDS,
	    owner) != 0 || range_taken("/etc/group", 1, id[1],
	    VM_RANGE_IDS, owner) != 0 ? -1 : 0);
}

int
vm_id_free(unsigned long id, const char *what)
{
	static const char *const	 file[2] = { "/etc/subuid",
	    "/etc/subgid" };
	unsigned long			 start, count;
	char				 b[VM_SUBID_MAX + 2], *l, *e;
	ssize_t				 n;
	int				 i;

	if (range_taken("/etc/passwd", 0, id, 1, what) != 0 ||
	    range_taken("/etc/group", 1, id, 1, what) != 0)
		return (-1);
	for (i = 0; i < 2; i++) {
		if ((n = vt_slurp(file[i], b, sizeof(b))) < 0) {
			if (errno == ENOENT)
				continue;
			warn("%s", file[i]);
			return (-1);
		}
		b[n] = '\0';
		for (l = b; *l != '\0'; l = *e != '\0' ? e + 1 : e) {
			e = l + strcspn(l, "\n");
			if (sscanf(l, "%*[^:\n]:%lu:%lu", &start,
			    &count) == 2 && id >= start && id - start < count) {
				warnx("%s: a line over %s's id %lu", file[i],
				    what, id);
				return (-1);
			}
		}
	}
	return (0);
}

int
vm_kvm(gid_t *gid)
{
	struct group	*gr;

	if ((gr = getgrnam("kvm")) == NULL) {
		warnx("no group kvm: /dev/kvm's");
		return (-1);
	}
	/* kvm of gid 0 would hand the work root's group. */
	if (gr->gr_gid == 0) {
		warnx("group kvm: gid 0, root's");
		return (-1);
	}
	*gid = gr->gr_gid;
	return (0);
}

int
vm_id_map(int fd, unsigned long base, const struct vm_id_ext *x)
{
	char	b[128];
	int	n;

	n = snprintf(b, sizeof(b), "0 %lu %lu\n", base, VM_RANGE_IDS);
	if (x != NULL)
		n += snprintf(b + n, sizeof(b) - (size_t)n, "%lu %lu %lu\n",
		    x->in, x->out, x->n);
	return (write(fd, b, (size_t)n) == n ? 0 : -1);
}

/* /proc/<pid>/<file>'s map, vm_id_map's.  0, or -1 said. */
static int
id_map(pid_t pid, const char *file, unsigned long base,
    const struct vm_id_ext *x)
{
	char	p[64];
	int	fd, rc;

	(void)snprintf(p, sizeof(p), "/proc/%d/%s", (int)pid, file);
	if ((fd = open(p, O_WRONLY | O_CLOEXEC)) < 0) {
		warn("%s", p);
		return (-1);
	}
	rc = vm_id_map(fd, base, x);
	if (close(fd) != 0)
		rc = -1;
	if (rc != 0)
		warn("%s", p);
	return (rc);
}

/* A Landlock rule: access beneath path, or to it. */
static int
ll_rule(int rs, const char *path, int flags, uint64_t access)
{
	struct landlock_path_beneath_attr	pb;
	int					rc;

	memset(&pb, 0, sizeof(pb));
	pb.allowed_access = access;
	if ((pb.parent_fd = open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC |
	    flags)) < 0) {
		warn("%s", path);
		return (-1);
	}
	if ((rc = (int)syscall(SYS_landlock_add_rule, rs,
	    LANDLOCK_RULE_PATH_BENEATH, &pb, 0)) != 0)
		warn("Landlock: %s", path);
	(void)close(pb.parent_fd);
	return (rc);
}

/*
 * The work's whole environment, so every tool it starts has that alone:
 * PATH run_cmd's, HOME and TMPDIR w, LANG C.  Nothing of the caller's:
 * root's /root is 0700 to the range, and SSH_AUTH_SOCK names a path
 * socket, which Landlock does not scope, so the work could use root's
 * ssh-agent.  0, or -1 said.
 */
static int
range_env(const char *w)
{
	if (clearenv() != 0 || setenv("PATH", INSTALL_EXEC_PATH, 1) != 0 ||
	    setenv("HOME", w, 1) != 0 || setenv("TMPDIR", w, 1) != 0 ||
	    setenv("LANG", "C", 1) != 0) {
		warn("environment");
		return (-1);
	}
	return (0);
}

/*
 * No write but beneath w, and to /dev/null; with kvm, /dev/kvm written
 * and its ioctls, qemu's KVM.  Reads and runs left.  The rights held:
 * write a file, make and remove each kind, and by the kernel's ABI
 * refer (2), truncate (3) and a device's ioctls (5): every write right
 * this header names.  From ABI 6 no abstract socket and no signal
 * reaches past the work's own.  No Landlock: refused, for the work
 * could write anything its ids own or anyone may write.  0, or -1 said.
 */
static int
range_landlock(const char *w, int kvm)
{
	struct landlock_ruleset_attr	ra;
	uint64_t			wr, null, dev;
	int				abi, rs, rc = -1;

	abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0,
	    LANDLOCK_CREATE_RULESET_VERSION);
	if (abi < 1) {
		warnx("Landlock: not in this kernel (lsm=landlock, "
		    "CONFIG_SECURITY_LANDLOCK): nothing would hold the "
		    "build's writes to its work directory");
		return (-1);
	}
	wr = LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
	    LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
	    LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
	    LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO |
	    LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
	null = dev = LANDLOCK_ACCESS_FS_WRITE_FILE;
	if (abi >= 2)
		wr |= LANDLOCK_ACCESS_FS_REFER;
	if (abi >= 3) {
		wr |= LANDLOCK_ACCESS_FS_TRUNCATE;
		null |= LANDLOCK_ACCESS_FS_TRUNCATE;
	}
	if (abi >= 5) {
		wr |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
		dev |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
	}
	memset(&ra, 0, sizeof(ra));
	ra.handled_access_fs = wr;
	if (abi >= 6)
		ra.scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET |
		    LANDLOCK_SCOPE_SIGNAL;
	if ((rs = (int)syscall(SYS_landlock_create_ruleset, &ra, sizeof(ra),
	    0)) < 0) {
		warn("Landlock");
		return (-1);
	}
	if (ll_rule(rs, w, O_DIRECTORY, wr) == 0 &&
	    ll_rule(rs, "/dev/null", 0, null) == 0 &&
	    (!kvm || ll_rule(rs, "/dev/kvm", 0, dev) == 0)) {
		if ((rc = (int)syscall(SYS_landlock_restrict_self, rs, 0)) != 0)
			warn("Landlock");
	}
	(void)close(rs);
	return (rc);
}

int
ct_scope(void)
{
	struct landlock_ruleset_attr	ra;
	int				abi, rs, rc;

	abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0,
	    LANDLOCK_CREATE_RULESET_VERSION);
	if (abi < 6) {
		warnx("Landlock: ABI %d, not 6: nothing would hold a "
		    "container on the host's network from the host's abstract "
		    "sockets", abi < 0 ? 0 : abi);
		return (-1);
	}
	memset(&ra, 0, sizeof(ra));
	ra.scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET;
	if ((rs = (int)syscall(SYS_landlock_create_ruleset, &ra, sizeof(ra),
	    0)) < 0) {
		warn("Landlock");
		return (-1);
	}
	if ((rc = (int)syscall(SYS_landlock_restrict_self, rs, 0)) != 0)
		warn("Landlock");
	(void)close(rs);
	return (rc);
}

/*
 * This process unshared (flags, CLONE_NEWUSER among them) and its maps
 * written by a child left outside: root may map any of its ids, the
 * namespace's own root only its one.  uid and gid from 0, then ux and
 * gx past them (NULL none).  0, or -1 said.
 */
static int
ns_mapped(int flags, uid_t uid, gid_t gid, const struct vm_id_ext *ux,
    const struct vm_id_ext *gx)
{
	pid_t	me = getpid(), pid;
	char	c;
	int	fd[2], st, rc;

	if (pipe2(fd, O_CLOEXEC) != 0) {
		warn("pipe");
		return (-1);
	}
	if ((pid = fork()) < 0) {
		warn("fork");
		(void)close(fd[0]);
		(void)close(fd[1]);
		return (-1);
	}
	if (pid == 0) {
		(void)close(fd[1]);
		if (read(fd[0], &c, 1) != 1)
			_exit(1);
		_exit(id_map(me, "uid_map", uid, ux) != 0 ||
		    id_map(me, "gid_map", gid, gx) != 0);
	}
	(void)close(fd[0]);
	if ((rc = unshare(flags)) != 0)
		warn("unshare");
	else if ((rc = write(fd[1], "", 1) == 1 ? 0 : -1) != 0)
		warn("pipe");
	(void)close(fd[1]);
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR) {
			warn("waitpid");
			return (-1);
		}
	return (rc != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0 ? -1 : 0);
}

int
vm_become_ranges(unsigned long from, unsigned long to)
{
	const struct vm_id_ext	x = { VM_RANGE_IDS, to, VM_RANGE_IDS };

	if (ns_mapped(CLONE_NEWUSER, (uid_t)from, (gid_t)from, &x,
	    &x) != 0)
		return (-1);
	if (setgroups(0, NULL) != 0 || setresgid(0, 0, 0) != 0 ||
	    setresuid(0, 0, 0) != 0 ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		warn("the two ranges' namespace");
		return (-1);
	}
	return (0);
}

/*
 * The build's namespaces (ns_mapped).  kvm, when not NULL, the host's
 * kvm gid (vm_kvm), mapped past the range and the work's one group, as
 * a VM's qemu has it.  pid 1 the work; when it exits the kernel
 * kills what it left, and a signal to this one kills it.  No mount
 * namespace: the work mounts nothing.
 */
int
vm_become_range(uid_t uid, gid_t gid, const gid_t *kvm, const char *w)
{
	struct vm_id_ext	gx;
	pid_t			pid;
	gid_t			g = VM_RANGE_KVM;
	int			st;

	if (kvm != NULL) {
		gx.in = VM_RANGE_KVM;
		gx.out = *kvm;
		gx.n = 1;
	}
	if (ns_mapped(CLONE_NEWUSER | CLONE_NEWPID, uid, gid, NULL,
	    kvm != NULL ? &gx : NULL) != 0)
		return (-1);
	if (setgroups(kvm != NULL ? 1 : 0, &g) != 0 ||
	    setresgid(0, 0, 0) != 0 || setresuid(0, 0, 0) != 0 ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		warn(VM_RANGE);
		return (-1);
	}
	if ((pid = fork()) < 0) {
		warn("fork");
		return (-1);
	}
	/*
	 * pid 1 dies with this one, and with it the namespace.  Its
	 * environment range_env's alone, none of the caller's.
	 */
	if (pid == 0)
		return (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 ||
		    range_env(w) != 0 ? -1 : range_landlock(w, kvm != NULL));
	_exit(vmb_reap(pid, NULL, 0, SIGKILL, 0, &st) >= 0 &&
	    WIFEXITED(st) ? WEXITSTATUS(st) : 1);
}
