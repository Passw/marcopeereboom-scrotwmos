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
 * test_seccomp — the allowlist builder, with a real filter in a
 * child and the kernel as the oracle.  A plain rule lets its syscall
 * through and an unlisted one gets the deny; an argument rule lets
 * ioctl through for the one request it names — the call reaches the
 * kernel and fails on the bad descriptor, EBADF, which the filter
 * could not have produced — and denies the same syscall with any
 * other request, including one that differs only in the high word
 * of a 64-bit argument.  The parent proves the builder refuses a
 * list over the cap, an empty one and an argument index that does
 * not exist, before any filter is installed.  No root: NO_NEW_PRIVS
 * is all a filter needs.
 *
 * A two-argument rule (the VMM's 3D tail) matches only both: recvmsg
 * on its descriptor with its flags reaches the kernel, on another
 * descriptor or with other flags it is denied; mmap held to its prot
 * and flags refuses PROT_EXEC, MAP_FIXED and anonymous memory.
 *
 * The denylist, the appliance compositor's: exec is refused, a path
 * and an ELF in a memfd alike, and everything else goes through.  An
 * exec the filter missed would replace the child before it reports.
 */

#define _GNU_SOURCE	/* AT_EMPTY_PATH */

#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_app.h"
#include "lib/libsession/seccomp_dom0.h"
#include "tally.h"

#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <linux/kvm.h>
#include <linux/seccomp.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


/* KVM_RUN's request with a high word: the kernel reads the low one alone. */
#define KVM_RUN_HIGH	(((uint64_t)1 << 32) | KVM_RUN)

/*
 * The child under test: install, probe, report one byte per probe on
 * the pipe (write is allowed), leave by exit_group (allowed).  A
 * probe's byte is '1' when it went as the filter should make it go.
 */
static void
probe_rules(int out)
{
	static const struct seccomp_rule	rules[] = {
		SECCOMP_ALLOW(SYS_write),
		SECCOMP_ALLOW(SYS_exit_group),
		SECCOMP_ALLOW(SYS_rt_sigreturn),
		SECCOMP_ALLOW(SYS_getpid),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_GET_API_VERSION),
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_GET_REGS),
	};
	char	r[8];
	int	n = 0;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_install_rules(rules, 6, SECCOMP_RET_ERRNO | EPERM) != 0)
		_exit(2);
	/* The named request reaches the kernel: EBADF, not EPERM. */
	r[n++] = (ioctl(-1, KVM_GET_API_VERSION) == -1 && errno == EBADF) ?
	    '1' : '0';
	/* The same syscall with another request is denied. */
	r[n++] = (ioctl(-1, KVM_RUN) == -1 && errno == EPERM) ? '1' : '0';
	/* An _IOR request sign-extended, as musl's ioctl(int, int) sends it. */
	r[n++] = (syscall(SYS_ioctl, -1, (long)(int)KVM_GET_REGS) == -1 &&
	    errno == EBADF) ? '1' : '0';
	/* And not, as glibc's sends it. */
	r[n++] = (syscall(SYS_ioctl, -1, (unsigned long)KVM_GET_REGS) == -1 &&
	    errno == EBADF) ? '1' : '0';
	/* A high word makes no other request one the list names. */
	r[n++] = (syscall(SYS_ioctl, -1, KVM_RUN_HIGH) == -1 &&
	    errno == EPERM) ? '1' : '0';
	/* A plain rule. */
	r[n++] = (syscall(SYS_getpid) > 0) ? '1' : '0';
	/* Unlisted. */
	r[n++] = (syscall(SYS_getppid) == -1 && errno == EPERM) ? '1' : '0';
	(void)write(out, r, (size_t)n);
	_exit(0);
}

/*
 * Two-argument rules, the VMM's 3D tail's shape: recvmsg held to one
 * descriptor and one flags word, both; mmap held to its prot and flags.
 * An allowed call reaches the kernel and fails there (EBADF, on a
 * number nothing holds); one that differs in either argument, the high
 * word of the second among them, is denied.
 */
#define TWO_FD		900
#define TWO_FLAGS	(MSG_DONTWAIT | MSG_CMSG_CLOEXEC)

static void
probe_two(int out)
{
	static const struct seccomp_rule	rules[] = {
		SECCOMP_ALLOW(SYS_write),
		SECCOMP_ALLOW(SYS_exit_group),
		SECCOMP_ALLOW(SYS_rt_sigreturn),
		SECCOMP_ALLOW_ARG2(SYS_recvmsg, 0, TWO_FD, 2, TWO_FLAGS),
		SECCOMP_ALLOW_ARG2(SYS_mmap, 2, PROT_READ | PROT_WRITE, 3,
		    MAP_SHARED | MAP_FIXED_NOREPLACE),
	};
	char	r[8];
	int	n = 0;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_install_rules(rules, 5, SECCOMP_RET_ERRNO | EPERM) != 0)
		_exit(2);
	/* Both arguments its own: the kernel answers. */
	r[n++] = (syscall(SYS_recvmsg, TWO_FD, NULL, TWO_FLAGS) == -1 &&
	    errno == EBADF) ? '1' : '0';
	/* Another descriptor, the same flags: denied. */
	r[n++] = (syscall(SYS_recvmsg, TWO_FD + 1, NULL, TWO_FLAGS) == -1 &&
	    errno == EPERM) ? '1' : '0';
	/* The descriptor, other flags: denied. */
	r[n++] = (syscall(SYS_recvmsg, TWO_FD, NULL, MSG_DONTWAIT) == -1 &&
	    errno == EPERM) ? '1' : '0';
	/* The second argument's high word counts. */
	r[n++] = (syscall(SYS_recvmsg, TWO_FD, NULL,
	    ((uint64_t)1 << 32) | TWO_FLAGS) == -1 && errno == EPERM) ?
	    '1' : '0';
	/* mmap: its prot and flags, on a number nothing holds. */
	r[n++] = (syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_FIXED_NOREPLACE, TWO_FD, 0) == -1 &&
	    errno == EBADF) ? '1' : '0';
	/* PROT_EXEC, or MAP_FIXED, or anonymous memory: denied. */
	r[n++] = (syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE |
	    PROT_EXEC, MAP_SHARED | MAP_FIXED_NOREPLACE, TWO_FD, 0) == -1 &&
	    errno == EPERM) ? '1' : '0';
	r[n++] = (syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_FIXED, TWO_FD, 0) == -1 && errno == EPERM) ?
	    '1' : '0';
	r[n++] = (syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == -1 && errno == EPERM) ?
	    '1' : '0';
	(void)write(out, r, (size_t)n);
	_exit(0);
}

/* The plain-list wrapper, the shape session.c uses. */
static void
probe_list(int out)
{
	static const int	list[] = {
		SYS_write, SYS_exit_group, SYS_rt_sigreturn, SYS_getpid,
	};
	char	r[4];
	int	n = 0;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_install(list, 4, SECCOMP_RET_ERRNO | EPERM) != 0)
		_exit(2);
	r[n++] = (syscall(SYS_getpid) > 0) ? '1' : '0';
	r[n++] = (syscall(SYS_getppid) == -1 && errno == EPERM) ? '1' : '0';
	(void)write(out, r, (size_t)n);
	_exit(0);
}

/* The denylist: no exec, by path or from a memfd; nothing else denied. */
static void
probe_deny(int out)
{
	static const int	 no_exec[] = { SYS_execve, SYS_execveat };
	char			*av[] = { (char *)"true", NULL };
	char			*ev[] = { NULL };
	char			 r[4], b[4096];
	ssize_t			 n;
	int			 in, mfd, i = 0;

	/* A program that runs, in a memfd, before the filter. */
	if ((in = open("/bin/true", O_RDONLY)) < 0 ||
	    (mfd = (int)syscall(SYS_memfd_create, "elf", 0)) < 0)
		_exit(2);
	while ((n = read(in, b, sizeof(b))) > 0)
		if (write(mfd, b, (size_t)n) != n)
			_exit(2);
	(void)close(in);
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_install_deny(no_exec, 2, SECCOMP_RET_ERRNO | EPERM) != 0)
		_exit(2);
	r[i++] = (execve("/bin/true", av, ev) == -1 && errno == EPERM) ?
	    '1' : '0';
	r[i++] = (syscall(SYS_execveat, mfd, "", av, ev, AT_EMPTY_PATH) ==
	    -1 && errno == EPERM) ? '1' : '0';
	r[i++] = (syscall(SYS_getppid) > 0) ? '1' : '0';
	(void)write(out, r, (size_t)i);
	_exit(0);
}

/*
 * The shared app allowlist, armed through seccomp_app_install() — the
 * one lib/libsession and the guest's compositor both call.  It denies
 * with EPERM, so a listed syscall goes through and an unlisted one
 * (mount, never in a graphical userland's list) comes back EPERM,
 * proving the process is filtered and the deny action is the guest's.
 */
static void
probe_app(int out)
{
	char	r[4];
	int	n = 0;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_app_install() != 0)
		_exit(2);
	/* Allowed: getpid is in the list. */
	r[n++] = (syscall(SYS_getpid) > 0) ? '1' : '0';
	/* Denied with EPERM, not killed: mount is never in the list. */
	r[n++] = (syscall(SYS_mount, "none", "/", "tmpfs", 0UL, NULL) == -1 &&
	    errno == EPERM) ? '1' : '0';
	(void)write(out, r, (size_t)n);
	_exit(0);
}

/*
 * The dom0 compositor's filter, its action an errno nothing else returns,
 * so a refusal is the filter's and not the kernel's: each call it lists,
 * clone with each namespace flag and not without one, and a call it
 * does not list.
 */
#define DOM0_ERRNO	ENOTRECOVERABLE

static char
dom0_refused(long rv)
{
	return ((rv == -1 && errno == DOM0_ERRNO) ? '1' : '0');
}

static void
probe_dom0(int out)
{
	static const unsigned long	newflags[] = {
		CLONE_NEWNS, CLONE_NEWUTS, CLONE_NEWIPC, CLONE_NEWUSER,
		CLONE_NEWPID, CLONE_NEWNET, CLONE_NEWCGROUP,
	};
	char		r[32];
	size_t		i;
	long		rv;
	int		n = 0, st;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_dom0_compositor(SECCOMP_RET_ERRNO | DOM0_ERRNO) != 0)
		_exit(2);
	r[n++] = dom0_refused(syscall(SYS_execve, "/bin/true", NULL, NULL));
	r[n++] = dom0_refused(syscall(SYS_ptrace, 0L, 0L, 0L, 0L));
	r[n++] = dom0_refused(syscall(SYS_process_vm_readv, 1L, NULL, 0L,
	    NULL, 0L, 0L));
	r[n++] = dom0_refused(syscall(SYS_bpf, 0L, NULL, 0L));
	r[n++] = dom0_refused(syscall(SYS_keyctl, 0L, 0L));
	r[n++] = dom0_refused(syscall(SYS_mount, "none", "/", "tmpfs", 0UL,
	    NULL));
	r[n++] = dom0_refused(syscall(SYS_fsopen, "tmpfs", 0UL));
	r[n++] = dom0_refused(syscall(SYS_open_tree, AT_FDCWD, "/", 0UL));
	r[n++] = dom0_refused(syscall(SYS_chroot, "/"));
	r[n++] = dom0_refused(syscall(SYS_unshare, (long)CLONE_NEWUSER));
	r[n++] = dom0_refused(syscall(SYS_setns, 0L, 0L));
	r[n++] = dom0_refused(syscall(SYS_clone3, NULL, 0UL));
	r[n++] = dom0_refused(syscall(SYS_io_uring_setup, 1L, NULL));
	/* clone with each namespace flag: refused; plain clone: a child. */
	for (i = 0; i < sizeof(newflags) / sizeof(newflags[0]); i++)
		r[n++] = dom0_refused(syscall(SYS_clone,
		    newflags[i] | SIGCHLD, NULL, NULL, NULL, 0L));
	rv = syscall(SYS_clone, (unsigned long)SIGCHLD, NULL, NULL, NULL, 0L);
	if (rv == 0)
		_exit(0);
	r[n++] = (rv > 0 && waitpid((pid_t)rv, &st, 0) == (pid_t)rv) ?
	    '1' : '0';
	r[n++] = (syscall(SYS_getpid) > 0) ? '1' : '0';
	(void)write(out, r, (size_t)n);
	_exit(0);
}

/*
 * The dom0 compositor's DRM call list (doc/design-gfx-all-vm.md, Rule 1),
 * on /dev/null, where every ioctl the filter passes fails ENOTTY: one it
 * lists passes to the kernel, KMS's, a dumb buffer's, PRIME's, a
 * timeline's, i915's GEM_CREATE and GETPARAM; an ioctl of another type
 * passes; then the one of probe_drm_kill's argument, which must kill.
 */
static unsigned long	drm_kill_req;

static char
dom0_passed(long rv)
{
	return ((rv == -1 && errno == ENOTTY) ? '1' : '0');
}

static void
probe_drm(int out)
{
	static const unsigned long	ok[] = {
		DRM_IOCTL_VERSION, DRM_IOCTL_MODE_ATOMIC,
		DRM_IOCTL_MODE_ADDFB2, DRM_IOCTL_MODE_CREATE_DUMB,
		DRM_IOCTL_PRIME_HANDLE_TO_FD, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL,
		DRM_IOCTL_GEM_CLOSE, DRM_IOCTL_I915_GEM_CREATE,
		DRM_IOCTL_I915_GETPARAM,
		/* Not DRM's: FIONREAD's type is the tty's. */
		FIONREAD,
		/* ADDFB2 with another size of its struct: the same call. */
		(DRM_IOCTL_MODE_ADDFB2 & ~(0x3fffUL << 16)) | (8UL << 16),
	};
	char	r[16];
	size_t	i;
	int	n = 0, fd, v = 0;

	if ((fd = open("/dev/null", O_RDWR | O_CLOEXEC)) == -1 ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_dom0_compositor(SECCOMP_RET_ERRNO | DOM0_ERRNO) != 0)
		_exit(2);
	for (i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
		r[n++] = dom0_passed(ioctl(fd, ok[i], &v));
	(void)write(out, r, (size_t)n);
	/* musl's ioctl takes an int: the request sign-extended. */
	if (drm_kill_req != 0)
		(void)syscall(SYS_ioctl, fd, (long)(int)drm_kill_req, &v);
	(void)write(out, "!", 1);
	_exit(0);
}

/*
 * A child's bytes from its pipe, to its end: a child writes its report
 * in more than one write, and one read could return between them.  fd
 * is closed.
 */
static void
collect(int fd, char *buf, size_t len)
{
	ssize_t	n;
	size_t	off = 0;

	while (off < len - 1 &&
	    (n = read(fd, buf + off, len - 1 - off)) > 0)
		off += (size_t)n;
	buf[off] = '\0';
	(void)close(fd);
}

/* The status of a child under the dom0 filter that makes req last. */
static int
drm_killed(unsigned long req, char *buf, size_t len)
{
	pid_t	pid;
	int	p[2], status = 0;

	buf[0] = '\0';
	drm_kill_req = req;
	if (pipe(p) != 0 || (pid = fork()) < 0)
		return (0);
	if (pid == 0) {
		(void)close(p[0]);
		probe_drm(p[1]);
	}
	(void)close(p[1]);
	collect(p[0], buf, len);
	(void)waitpid(pid, &status, 0);
	return (WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);
}

/* Run a child, collect its bytes; "" when it did not report. */
static const char *
run(void (*fn)(int), char *buf, size_t len)
{
	pid_t	pid;
	int	p[2], status;

	buf[0] = '\0';
	if (pipe(p) != 0)
		return (buf);
	pid = fork();
	if (pid < 0)
		return (buf);
	if (pid == 0) {
		(void)close(p[0]);
		fn(p[1]);
		_exit(3);
	}
	(void)close(p[1]);
	collect(p[0], buf, len);
	(void)waitpid(pid, &status, 0);
	return (buf);
}

int
main(void)
{
	struct seccomp_rule	rules[SECCOMP_MAX_RULES + 1];
	char			buf[16];
	const char		*r;
	int			i;

	tally_unplanned();
	fprintf(stderr, "--- test_seccomp ---\n");

	r = run(probe_rules, buf, sizeof(buf));
	tally_check(strlen(r) == 7,
	    "the filtered child ran every probe and reported");
	tally_check(strlen(r) == 7 && r[0] == '1',
	    "an argument rule lets ioctl through for the request it names");
	tally_check(strlen(r) == 7 && r[1] == '1',
	    "the same syscall with another request is denied");
	tally_check(strlen(r) == 7 && r[2] == '1' && r[3] == '1',
	    "an _IOR request matched on its low word: sign-extended as musl "
	    "sends it, or not as glibc does");
	tally_check(strlen(r) == 7 && r[4] == '1',
	    "a request's high word lets no other request through");
	tally_check(strlen(r) == 7 && r[5] == '1',
	    "a plain rule lets its syscall through");
	tally_check(strlen(r) == 7 && r[6] == '1',
	    "an unlisted syscall gets the deny action");

	r = run(probe_two, buf, sizeof(buf));
	tally_check(strlen(r) == 8, "the two-argument child ran every probe");
	tally_check(strlen(r) == 8 && r[0] == '1',
	    "a two-argument rule lets recvmsg through on its fd and flags");
	tally_check(strlen(r) == 8 && r[1] == '1' && r[2] == '1',
	    "a two-argument rule matches only both: recvmsg on another fd, "
	    "or with other flags, denied");
	tally_check(strlen(r) == 8 && r[3] == '1',
	    "the second argument is matched whole, high word included");
	tally_check(strlen(r) == 8 && r[4] == '1' && r[5] == '1' &&
	    r[6] == '1' && r[7] == '1', "mmap held to its prot and "
	    "flags: PROT_EXEC, MAP_FIXED and anonymous memory denied");

	r = run(probe_deny, buf, sizeof(buf));
	tally_check(strlen(r) == 3 && r[0] == '1',
	    "seccomp_install_deny refuses an exec by path with EPERM");
	tally_check(strlen(r) == 3 && r[1] == '1',
	    "seccomp_install_deny refuses an ELF exec'd from a memfd");
	tally_check(strlen(r) == 3 && r[2] == '1',
	    "seccomp_install_deny lets an unlisted syscall through");

	r = run(probe_list, buf, sizeof(buf));
	tally_check(strlen(r) == 2 && r[0] == '1' && r[1] == '1',
	    "the plain-list wrapper builds the same filter");

	{
		char	dbuf[32];

		r = run(probe_dom0, dbuf, sizeof(dbuf));
		tally_check(strlen(r) == 22,
		    "the dom0 filter's child reported");
		tally_check(strspn(r, "1") >= 13,
		    "the dom0 filter refuses exec, "
		    "ptrace, process_vm_readv, bpf, keyctl, mount, fsopen, "
		    "open_tree, chroot, unshare, setns, clone3, io_uring");
		tally_check(strlen(r) == 22 && strspn(r + 13, "1") >= 7,
		    "the dom0 filter refuses clone with each namespace flag");
		tally_check(strlen(r) == 22 && r[20] == '1',
		    "the dom0 filter lets a plain clone through");
		tally_check(strlen(r) == 22 && r[21] == '1',
		    "the dom0 filter lets an unlisted call through");
		if (strlen(r) == 22 && strspn(r, "1") != 22)
			fprintf(stderr, "    dom0 probes: %s\n", r);

		tally_check(!drm_killed(0, dbuf, sizeof(dbuf)) &&
		    strcmp(dbuf, "11111111111!") == 0,
		    "the dom0 filter's DRM call list: KMS, a dumb buffer, "
		    "PRIME, a timeline, a handle's close, i915's GEM_CREATE "
		    "and GETPARAM pass, an ioctl not DRM's, and one of the "
		    "list with another struct size");
		if (strcmp(dbuf, "11111111111!") != 0)
			fprintf(stderr, "    DRM probes: %s\n", dbuf);
		tally_check(drm_killed(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, dbuf,
		    sizeof(dbuf)) && strchr(dbuf, '!') == NULL,
		    "the dom0 filter kills i915's GPU context create");
		tally_check(drm_killed(DRM_IOCTL_I915_GEM_EXECBUFFER2_WR, dbuf,
		    sizeof(dbuf)) && strchr(dbuf, '!') == NULL,
		    "the dom0 filter kills i915's execbuffer");
		tally_check(drm_killed(DRM_IOCTL_GEM_OPEN, dbuf,
		    sizeof(dbuf)) &&
		    strchr(dbuf, '!') == NULL,
		    "the dom0 filter kills a DRM ioctl off its list (GEM_OPEN)");
		tally_check(drm_killed(DRM_IOCTL_I915_GEM_MMAP_OFFSET, dbuf,
		    sizeof(dbuf)) && strchr(dbuf, '!') == NULL,
		    "the dom0 filter kills another i915 ioctl (MMAP_OFFSET)");
	}

	r = run(probe_app, buf, sizeof(buf));
	tally_check(strlen(r) == 2 && r[0] == '1',
	    "seccomp_app_install lets a listed syscall through");
	tally_check(strlen(r) == 2 && r[1] == '1',
	    "seccomp_app_install denies an unlisted syscall with EPERM");

	/* Refused before anything is installed: this process stays free. */
	for (i = 0; i < SECCOMP_MAX_RULES + 1; i++) {
		rules[i].nr = SYS_getpid;
		rules[i].arg = SECCOMP_ARG_ANY;
		rules[i].value = 0;
		rules[i].arg2 = 0;
		rules[i].value2 = 0;
	}
	tally_check(seccomp_install_rules(rules, SECCOMP_MAX_RULES + 1,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "a list over the cap is refused");
	tally_check(seccomp_install_rules(rules, 0,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "an empty list is refused");
	rules[0].arg = 6;
	tally_check(seccomp_install_rules(rules, 1,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "an argument index past the sixth is refused");
	rules[0].arg = 2;
	rules[0].arg2 = 2;
	tally_check(seccomp_install_rules(rules, 1,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "a second argument not after the first is refused");
	rules[0].arg = SECCOMP_ARG_ANY;
	rules[0].arg2 = 3;
	tally_check(seccomp_install_rules(rules, 1,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "a second argument with no first is refused");
	rules[0].arg = 2;
	rules[0].arg2 = 6;
	tally_check(seccomp_install_rules(rules, 1,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "a second argument past the sixth is refused");
	tally_check(syscall(SYS_getppid) > 0,
	    "and none of those refusals installed a filter here");

	return (tally_done());
}
