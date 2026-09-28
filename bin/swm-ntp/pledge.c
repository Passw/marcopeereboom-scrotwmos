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
 * pledge.c -- pledge(2) for the vendored ntpd, as a seccomp allowlist
 * (lib/libsession/seccomp.h); anything else kills the process.  Only
 * the three promise sets ntpd makes are known, each once:
 *
 *	"stdio inet"		the engine, chrooted, as _ntp
 *	"stdio dns"		the dns engine, as _ntp: idle, every server
 *				numeric
 *	"stdio settime proc exec"	the parent, root: set to "stdio
 *				settime" -- its constraints, which were the
 *				proc and exec, are stubbed -- plus wait4, to
 *				reap its engine, and the ptp ioctl
 *				(swm_ntp_parent), matched by its command:
 *				the helper matches one argument, and the
 *				parent opens nothing more once filtered
 *
 * None may make a socket but AF_INET, set the clock (the parent aside),
 * send a signal, or exec.  Any other promise, execpromises, or a second
 * pledge is EINVAL: a pledge only narrows, and ntpd narrows none.
 * Requires no_new_privs, which PID 1 set.  One path of upstream's the
 * parent's list does not hold: writefreq's ftruncate and fsync of the
 * drift file, /var/db/ntpd.drift, which it opens only when /var/db is
 * there -- and the net VM's image has none (readfreq: "creating new",
 * then no file), so the frequency is learned again at each start.
 */

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <linux/ptp_clock.h>
#include <linux/seccomp.h>

#include <errno.h>
#include <string.h>

#include "compat.h"
#include "swm_ntp.h"
#include "lib/libsession/seccomp.h"

/*
 * What every promise set holds: stdio, OpenBSD's, as glibc makes it.
 * adjtime is among it, as OpenBSD's stdio has adjtime(NULL, &old): the
 * engine reads the slew left (getoffset); a set takes CAP_SYS_TIME,
 * which no child holds, and the kernel refuses it.
 */
#define STDIO								\
	SECCOMP_ALLOW(SYS_read), SECCOMP_ALLOW(SYS_write),		\
	SECCOMP_ALLOW(SYS_readv), SECCOMP_ALLOW(SYS_writev),		\
	SECCOMP_ALLOW(SYS_close), SECCOMP_ALLOW(SYS_fstat),		\
	SECCOMP_ALLOW(SYS_newfstatat), SECCOMP_ALLOW(SYS_lseek),	\
	SECCOMP_ALLOW(SYS_brk), SECCOMP_ALLOW(SYS_mmap),		\
	SECCOMP_ALLOW(SYS_munmap), SECCOMP_ALLOW(SYS_mremap),		\
	SECCOMP_ALLOW(SYS_madvise), SECCOMP_ALLOW(SYS_mprotect),	\
	SECCOMP_ALLOW(SYS_clock_gettime), SECCOMP_ALLOW(SYS_gettimeofday), \
	SECCOMP_ALLOW(SYS_clock_nanosleep), SECCOMP_ALLOW(SYS_nanosleep), \
	SECCOMP_ALLOW(SYS_getpid), SECCOMP_ALLOW(SYS_gettid),		\
	SECCOMP_ALLOW(SYS_getrandom), SECCOMP_ALLOW(SYS_futex),		\
	SECCOMP_ALLOW(SYS_rt_sigaction), SECCOMP_ALLOW(SYS_rt_sigprocmask), \
	SECCOMP_ALLOW(SYS_rt_sigreturn), SECCOMP_ALLOW(SYS_exit),	\
	SECCOMP_ALLOW(SYS_exit_group), SECCOMP_ALLOW(SYS_ppoll),	\
	SECCOMP_ALLOW(SYS_fcntl), SECCOMP_ALLOW(SYS_sendmsg),		\
	SECCOMP_ALLOW(SYS_recvmsg), SECCOMP_ALLOW(SYS_sendto),		\
	SECCOMP_ALLOW(SYS_recvfrom), SECCOMP_ALLOW(SYS_getuid),		\
	SECCOMP_ALLOW(SYS_geteuid), SECCOMP_ALLOW(SYS_getgid),		\
	SECCOMP_ALLOW(SYS_getegid), SECCOMP_ALLOW(SYS_restart_syscall),	\
	SECCOMP_ALLOW(SYS_adjtimex), SECCOMP_ALLOW(SYS_clock_adjtime),	\
	POLL

#ifdef SYS_poll
#define POLL	SECCOMP_ALLOW(SYS_poll)
#else
#define POLL	SECCOMP_ALLOW(SYS_ppoll)
#endif

/* inet and dns: IPv4 datagrams, the way the engines use them. */
#define INET								\
	SECCOMP_ALLOW_ARG(SYS_socket, 0, AF_INET),			\
	SECCOMP_ALLOW(SYS_connect), SECCOMP_ALLOW(SYS_bind),		\
	SECCOMP_ALLOW(SYS_setsockopt), SECCOMP_ALLOW(SYS_getsockopt),	\
	SECCOMP_ALLOW(SYS_getsockname), SECCOMP_ALLOW(SYS_getpeername)

static const struct seccomp_rule engine[] = { STDIO, INET };
static const struct seccomp_rule dns[] = { STDIO, INET };
static const struct seccomp_rule parent[] = {
	STDIO,
	SECCOMP_ALLOW(SYS_clock_settime), SECCOMP_ALLOW(SYS_settimeofday),
	SECCOMP_ALLOW(SYS_wait4),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, PTP_SYS_OFFSET_PRECISE),
};

#define N(a)	((int)(sizeof(a) / sizeof((a)[0])))

int
pledge(const char *promises, const char *execpromises)
{
	static int	pledged;
	int		rc;

	if (execpromises != NULL || promises == NULL || pledged) {
		errno = EINVAL;
		return (-1);
	}
	if (strcmp(promises, "stdio inet") == 0)
		rc = seccomp_install_rules(engine, N(engine),
		    SECCOMP_RET_KILL_PROCESS);
	else if (strcmp(promises, "stdio dns") == 0)
		rc = seccomp_install_rules(dns, N(dns),
		    SECCOMP_RET_KILL_PROCESS);
	else if (strcmp(promises, "stdio settime proc exec") == 0) {
		(void)swm_ntp_parent();
		rc = seccomp_install_rules(parent, N(parent),
		    SECCOMP_RET_KILL_PROCESS);
	} else {
		errno = EINVAL;
		return (-1);
	}
	if (rc == 0)
		pledged = 1;
	return (rc);
}
