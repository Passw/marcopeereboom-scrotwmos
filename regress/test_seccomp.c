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
 * The denylist, the appliance compositor's: exec is refused, a path
 * and an ELF in a memfd alike, and everything else goes through.  An
 * exec the filter missed would replace the child before it reports.
 */

#define _GNU_SOURCE	/* AT_EMPTY_PATH */

#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_app.h"

#include <linux/kvm.h>
#include <linux/seccomp.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

/* A request whose low word is KVM_RUN's and whose high word is not 0. */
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
		SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_RUN_HIGH),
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
	/* A 64-bit request matches only whole: the high word counts. */
	r[n++] = (ioctl(-1, (unsigned long)KVM_RUN_HIGH) == -1 &&
	    errno == EBADF) ? '1' : '0';
	/* A plain rule. */
	r[n++] = (syscall(SYS_getpid) > 0) ? '1' : '0';
	/* Unlisted. */
	r[n++] = (syscall(SYS_getppid) == -1 && errno == EPERM) ? '1' : '0';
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

/* Run a child, collect its bytes; "" when it did not report. */
static const char *
run(void (*fn)(int), char *buf, size_t len)
{
	ssize_t	n;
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
	n = read(p[0], buf, len - 1);
	buf[n > 0 ? n : 0] = '\0';
	(void)close(p[0]);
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

	fprintf(stderr, "--- test_seccomp ---\n");

	r = run(probe_rules, buf, sizeof(buf));
	CHECK(strlen(r) == 5, "the filtered child ran every probe and reported");
	CHECK(r[0] == '1',
	    "an argument rule lets ioctl through for the request it names");
	CHECK(r[1] == '1',
	    "the same syscall with another request is denied");
	CHECK(r[2] == '1',
	    "a 64-bit argument value is matched whole, high word included");
	CHECK(r[3] == '1', "a plain rule lets its syscall through");
	CHECK(r[4] == '1', "an unlisted syscall gets the deny action");

	r = run(probe_deny, buf, sizeof(buf));
	CHECK(strlen(r) == 3 && r[0] == '1',
	    "seccomp_install_deny refuses an exec by path with EPERM");
	CHECK(strlen(r) == 3 && r[1] == '1',
	    "seccomp_install_deny refuses an ELF exec'd from a memfd");
	CHECK(strlen(r) == 3 && r[2] == '1',
	    "seccomp_install_deny lets an unlisted syscall through");

	r = run(probe_list, buf, sizeof(buf));
	CHECK(strlen(r) == 2 && r[0] == '1' && r[1] == '1',
	    "the plain-list wrapper builds the same filter");

	r = run(probe_app, buf, sizeof(buf));
	CHECK(strlen(r) == 2 && r[0] == '1',
	    "seccomp_app_install lets a listed syscall through");
	CHECK(strlen(r) == 2 && r[1] == '1',
	    "seccomp_app_install denies an unlisted syscall with EPERM");

	/* Refused before anything is installed: this process stays free. */
	for (i = 0; i < SECCOMP_MAX_RULES + 1; i++) {
		rules[i].nr = SYS_getpid;
		rules[i].arg = SECCOMP_ARG_ANY;
		rules[i].value = 0;
	}
	CHECK(seccomp_install_rules(rules, SECCOMP_MAX_RULES + 1,
	    SECCOMP_RET_ERRNO | EPERM) == -1,
	    "a list over the cap is refused");
	CHECK(seccomp_install_rules(rules, 0, SECCOMP_RET_ERRNO | EPERM) == -1,
	    "an empty list is refused");
	rules[0].arg = 6;
	CHECK(seccomp_install_rules(rules, 1, SECCOMP_RET_ERRNO | EPERM) == -1,
	    "an argument index past the sixth is refused");
	CHECK(syscall(SYS_getppid) > 0,
	    "and none of those refusals installed a filter here");

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
