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
 * test_swm_ntp -- what is ours in swm-ntp (bin/swm-ntp; 3d), no root and
 * no VM: the time socket taken (swm_ntp_init); the net VM's clock minus
 * dom0's read on /dev/ptp_kvm, its sign; the records -- an OFFSET while
 * ntpd says synced, one per NET_TIME_SEND, and the STEP past 128 ms alone
 * (the -s gate); parse_config's servers; adjfreq's units; the NSS
 * answers; the stubs; and pledge as seccomp, each promise set in a child
 * that is killed for what it does not hold.  The calls that reach the
 * kernel are stubbed here by --wrap: ioctl, open, adjtimex,
 * clock_gettime, and the capability drops; __real_settimeofday and
 * __real_imsg_compose, swm_ntp.c's own, are this file's.
 */

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/timex.h>
#include <sys/wait.h>

#include <linux/capability.h>
#include <linux/ptp_clock.h>

#include <arpa/inet.h>

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <syslog.h>
#include <string.h>
#include <unistd.h>

#include "ntpd.h"
#include "md5.h"
#include "swm_ntp.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/seccomp.h"
#include "lib/libsession/session_caps.h"
#include "tally.h"


#define S		NET_TIME_NS

/* ntp.c's, which this test does not link. */
struct ntpd_conf	*conf;

/* --- the wraps ----------------------------------------------------------- */

static int		ptp_errno;		/* 0: the triple below */
static int64_t		ptp_dev = 1000 * S, ptp_sys = 1000 * S + 5000000;
static int		ptp_fake = -1;		/* open's /dev/ptp_kvm */
static int64_t		boot_ns = 1000 * S;
static struct timex	adj_last;
static long		adj_freq;		/* the kernel's, ppm << 16 */
static int		caps_calls, set_calls, compose_calls;
static struct timeval	set_tv;
static int		set_rv;		/* the step's return */
static int64_t		set_after = -1;	/* d after it; -1 kept */
static int		ptp_fails;	/* EINVAL for the next n */
static struct timeval	now_tv = { 1790000000, 500000 };
/* Calls made to fail: the next one each, when set. */
static int		fail_ptp_open, fail_caps, fail_gtod, fail_adjtimex;
static int		fail_readlink, fail_pipe2, fail_calloc, fail_strdup;

int	__real_ioctl(int, unsigned long, ...);
int	__wrap_ioctl(int, unsigned long, ...);
int	__real_open(const char *, int, ...);
int	__wrap_open(const char *, int, ...);
int	__wrap_adjtimex(struct timex *);
int	__real_clock_gettime(clockid_t, struct timespec *);
int	__wrap_clock_gettime(clockid_t, struct timespec *);
int	__wrap_session_caps_drop_phase2(uint64_t);
int	__wrap_gettimeofday(struct timeval *, void *);
int	__real_settimeofday(const struct timeval *, const void *);
int	__wrap_settimeofday(const struct timeval *, const void *);
int	__real_imsg_compose(struct imsgbuf *, uint32_t, uint32_t, pid_t, int,
	    const void *, size_t);
int	__wrap_imsg_compose(struct imsgbuf *, uint32_t, uint32_t, pid_t, int,
	    const void *, size_t);
ssize_t	__real_readlink(const char *, char *, size_t);
ssize_t	__wrap_readlink(const char *, char *, size_t);
int	__real_pipe2(int *, int);
int	__wrap_pipe2(int *, int);
void	*__real_calloc(size_t, size_t);
void	*__wrap_calloc(size_t, size_t);
char	*__real_strdup(const char *);
char	*__wrap_strdup(const char *);
struct passwd	*__wrap_getpwnam(const char *);
struct servent	*__wrap_getservbyname(const char *, const char *);
void		 __wrap_endservent(void);

static void
put(struct ptp_clock_time *t, int64_t ns)
{
	t->sec = ns / S;
	t->nsec = (uint32_t)(ns % S);
}

int
__wrap_ioctl(int fd, unsigned long req, ...)
{
	struct ptp_sys_offset_precise	*p;
	va_list				 ap;
	void				*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (fd != ptp_fake || req != PTP_SYS_OFFSET_PRECISE)
		return (__real_ioctl(fd, req, arg));
	if (ptp_fails > 0) {
		ptp_fails--;
		errno = EINVAL;
		return (-1);
	}
	if (ptp_errno != 0) {
		errno = ptp_errno;
		return (-1);
	}
	p = arg;
	put(&p->device, ptp_dev);
	put(&p->sys_realtime, ptp_sys);
	return (0);
}

int
__wrap_open(const char *path, int flags, ...)
{
	va_list	ap;
	int	mode;

	va_start(ap, flags);
	mode = va_arg(ap, int);
	va_end(ap);
	if (strcmp(path, SWM_NTP_PTP) == 0 && fail_ptp_open) {
		fail_ptp_open = 0;
		errno = ENOENT;
		return (-1);
	}
	if (strcmp(path, SWM_NTP_PTP) == 0)
		return (ptp_fake = __real_open("/dev/null", O_RDONLY |
		    O_CLOEXEC));
	return (__real_open(path, flags, mode));
}

int
__wrap_adjtimex(struct timex *tx)
{
	if (fail_adjtimex) {
		fail_adjtimex = 0;
		errno = EPERM;
		return (-1);
	}
	adj_last = *tx;
	if (tx->modes & ADJ_FREQUENCY)
		adj_freq = tx->freq;
	tx->freq = adj_freq;
	return (TIME_OK);
}

int
__wrap_clock_gettime(clockid_t c, struct timespec *ts)
{
	if (c != CLOCK_BOOTTIME)
		return (__real_clock_gettime(c, ts));
	ts->tv_sec = boot_ns / S;
	ts->tv_nsec = boot_ns % S;
	return (0);
}

int
__wrap_session_caps_drop_phase2(uint64_t keep)
{
	if (fail_caps) {
		fail_caps = 0;
		errno = EPERM;
		return (-1);
	}
	caps_calls += keep == 1ULL << CAP_SYS_TIME;
	return (0);
}

int
__real_settimeofday(const struct timeval *tv, const void *tz)
{
	(void)tz;
	set_calls++;
	set_tv = *tv;
	if (set_rv != 0) {
		errno = EPERM;
		return (-1);
	}
	if (set_after != -1)
		ptp_sys = ptp_dev + set_after;
	return (0);
}

/* The net VM's clock as the step reads it: now_tv, fixed. */
int
__wrap_gettimeofday(struct timeval *tv, void *tz)
{
	(void)tz;
	if (fail_gtod) {
		fail_gtod = 0;
		errno = EINVAL;
		return (-1);
	}
	*tv = now_tv;
	return (0);
}

int
__real_imsg_compose(struct imsgbuf *ib, uint32_t type, uint32_t peer,
    pid_t pid, int fd, const void *data, size_t len)
{
	(void)ib;
	(void)type;
	(void)peer;
	(void)pid;
	(void)fd;
	(void)data;
	(void)len;
	compose_calls++;
	return (1);
}

ssize_t
__wrap_readlink(const char *path, char *buf, size_t len)
{
	if (fail_readlink) {
		fail_readlink = 0;
		errno = ENOENT;
		return (-1);
	}
	return (__real_readlink(path, buf, len));
}

int
__wrap_pipe2(int *p, int flags)
{
	if (fail_pipe2) {
		fail_pipe2 = 0;
		errno = EMFILE;
		return (-1);
	}
	return (__real_pipe2(p, flags));
}

void *
__wrap_calloc(size_t n, size_t sz)
{
	if (fail_calloc) {
		fail_calloc = 0;
		errno = ENOMEM;
		return (NULL);
	}
	return (__real_calloc(n, sz));
}

char *
__wrap_strdup(const char *s)
{
	if (fail_strdup) {
		fail_strdup = 0;
		errno = ENOMEM;
		return (NULL);
	}
	return (__real_strdup(s));
}

#ifdef COVER
/*
 * The cover build: pledge's filter recorded, not installed -- a child
 * the filter kills writes no coverage -- so pledge.c's own lines run
 * here; the kill rows are the plain build's.  A child that aborts
 * writes its coverage first.
 */
void	__gcov_dump(void);
int	__wrap_seccomp_install_rules(const struct seccomp_rule *, int, uint32_t);
static int	installs, install_n, install_rv;

int
__wrap_seccomp_install_rules(const struct seccomp_rule *r, int n,
    uint32_t deny)
{
	(void)r;
	(void)deny;
	installs++;
	install_n = n;
	return (install_rv);
}

static void
dump_abort(int sig)
{
	(void)sig;
	__gcov_dump();
	(void)signal(SIGABRT, SIG_DFL);
	(void)raise(SIGABRT);
}
#endif

/* --- rows ---------------------------------------------------------------- */

static int	agent = -1;	/* the agent's end of the time socket */

static void	fresh_socket(void);
static int	settime(int64_t);
static int	child(void (*)(void));
static void	caps_fail(void);
static void	adjtime_answer(int);

/* The one record the agent's end holds now; op 0 when none. */
static struct bus_net_time
taken(void)
{
	struct bus_net_time	r;

	memset(&r, 0, sizeof(r));
	if (recv(agent, &r, sizeof(r), MSG_DONTWAIT) != (ssize_t)sizeof(r))
		memset(&r, 0, sizeof(r));
	return (r);
}

static void
test_init(void)
{
	char	*parent[] = { (char *)"swm-ntp", (char *)"-d",
		    (char *)"-f", (char *)"10.9.0.123", NULL };
	char	*child[] = { (char *)"swm-ntp", (char *)"-P",
		    (char *)"ntp", (char *)"-d", NULL };
	int	sv[2], c;

	(void)close(SWM_NTP_TIME_FD);
	tally_check(swm_ntp_init(4, parent) == -1,
	    "init: no time socket: refused");
	(void)socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	sv[0] = fcntl(sv[0], F_DUPFD, 10);
	sv[1] = fcntl(sv[1], F_DUPFD, 10);
	(void)dup2(sv[0], SWM_NTP_TIME_FD);
	tally_check(swm_ntp_init(4, parent) == -1,
	    "init: a stream on its fd: refused");
	(void)close(sv[0]);
	(void)close(sv[1]);
	(void)close(SWM_NTP_TIME_FD);
	tally_check(swm_ntp_init(4, child) == 0, "init: a child needs none");
	adjtime_answer(1);
	tally_check(compose_calls > 0,
	    "init: a child's IMSG_ADJTIME: no record, "
	    "the message goes");
	(void)socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
	/* Both ends past the time socket's fd, which a dup2 would close. */
	agent = fcntl(sv[1], F_DUPFD, 10);
	(void)dup2(sv[0], SWM_NTP_TIME_FD);
	if (sv[0] != SWM_NTP_TIME_FD)
		(void)close(sv[0]);
	if (sv[1] != SWM_NTP_TIME_FD)
		(void)close(sv[1]);
	tally_check(swm_ntp_init(4, parent) == 0 &&
	    (fcntl(SWM_NTP_TIME_FD, F_GETFD) & FD_CLOEXEC) != 0 &&
	    recv(SWM_NTP_TIME_FD, &c, 1, MSG_DONTWAIT) == 0,
	    "init: the parent takes it, closed on exec, shut for reading");
}

/* In a child: the parent's setup with its capability drop failing. */
static void
caps_fail(void)
{
	fail_caps = 1;
	(void)swm_ntp_parent();
}

static void
test_ptp(void)
{
	int64_t	d = 0;
	int	n = caps_calls, st;

	fail_ptp_open = 1;
	tally_check(swm_ntp_parent() == -1 && caps_calls == n + 1,
	    "parent: no /dev/ptp_kvm: -1, said -- no records");
	tally_check(settime(200 * S) == 0 && taken().op == 0,
	    "parent: a step with no ptp: stepped, no STEP");
	st = child(caps_fail);
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 1,
	    "parent: CAP_SYS_TIME not kept alone: fatal");
	tally_check(swm_ntp_parent() == ptp_fake && ptp_fake >= 0 &&
	    caps_calls == n + 2,
	    "parent: /dev/ptp_kvm opened; CAP_SYS_TIME alone kept");
	set_after = NET_TIME_STEP_MIN + 1;
	tally_check(settime(200 * S) == 0 && taken().op == 0,
	    "parent: a step before the time socket is taken: sent nowhere "
	    "(the branch; nothing here can see a send)");
	set_after = -1;
	ptp_sys = ptp_dev + 5000000;
	tally_check(swm_ntp_ptp(ptp_fake, &d) == 0 && d == 5000000,
	    "ptp: the net VM 5 ms ahead: d = +5 ms (sys_realtime - device)");
	ptp_dev = 100 * S + 7;
	ptp_sys = 99 * S + 999999999;
	tally_check(swm_ntp_ptp(ptp_fake, &d) == 0 && d == -8,
	    "ptp: 8 ns behind, across a second: d = -8");
	ptp_errno = ENODEV;
	tally_check(swm_ntp_ptp(ptp_fake, &d) == -1 && errno == ENODEV,
	    "ptp: ENODEV (not kvm-clock) handed back");
	ptp_errno = EOPNOTSUPP;
	tally_check(swm_ntp_ptp(ptp_fake, &d) == -1 && errno == EOPNOTSUPP,
	    "ptp: EOPNOTSUPP (dom0 not on tsc) handed back");
	ptp_errno = 0;
	ptp_dev = 1000 * S;
	ptp_sys = 1000 * S + 5000000;
}

/* The parent's IMSG_ADJTIME answer, synced as given. */
static void
adjtime_answer(int synced)
{
	(void)__wrap_imsg_compose(NULL, IMSG_ADJTIME, 0, 0, -1, &synced,
	    sizeof(synced));
}

static void
test_offset(void)
{
	struct bus_net_time	r;
	double			d = 0.5;
	int			n0;

	fresh_socket();
	n0 = compose_calls;
	adjtime_answer(0);
	tally_check(taken().op == 0 && compose_calls == n0 + 1,
	    "offset: not synced: none sent; the answer still goes");
	adjtime_answer(1);
	r = taken();
	tally_check(r.op == BUS_NET_TIME_OFFSET && (int64_t)r.ns == 5000000,
	    "offset: synced: one OFFSET, d read on /dev/ptp_kvm");
	boot_ns += NET_TIME_SEND - 1;
	adjtime_answer(1);
	tally_check(taken().op == 0, "offset: 1 ns short of 34 s: none");
	boot_ns += 1;
	adjtime_answer(1);
	tally_check(taken().op == BUS_NET_TIME_OFFSET, "offset: at 34 s: one");
	boot_ns += NET_TIME_SEND;
	(void)__wrap_imsg_compose(NULL, IMSG_ADJTIME, 0, 0, -1, &d,
	    sizeof(d));
	(void)__wrap_imsg_compose(NULL, IMSG_ADJFREQ, 0, 0, -1, &n0,
	    sizeof(n0));
	tally_check(taken().op == 0,
	    "offset: the engine's IMSG_ADJTIME (a double), another type: none");
	ptp_errno = ENODEV;
	adjtime_answer(1);
	tally_check(taken().op == 0, "offset: /dev/ptp_kvm fails: none, said");
	ptp_errno = 0;
}

/*
 * ntpd_settime's call, the clock it wants d ns from now_tv (d a whole
 * number of us); set_calls counts the steps taken.  The return.
 */
static int
settime(int64_t d)
{
	struct timeval	tv;
	int64_t		us;

	us = (int64_t)now_tv.tv_usec + (d % S) / 1000;
	tv.tv_sec = now_tv.tv_sec + d / S + (us < 0 ? -1 : us / 1000000);
	tv.tv_usec = (us % 1000000 + 1000000) % 1000000;
	errno = 0;
	return (__wrap_settimeofday(&tv, NULL));
}

/* A fresh time socket on SWM_NTP_TIME_FD, the parent's, its agent's end. */
static void
fresh_socket(void)
{
	char	*parent[] = { (char *)"swm-ntp", (char *)"-d", NULL };
	int	 sv[2];

	if (agent != -1)
		(void)close(agent);
	(void)socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
	agent = fcntl(sv[1], F_DUPFD, 10);
	(void)dup2(sv[0], SWM_NTP_TIME_FD);
	if (sv[0] != SWM_NTP_TIME_FD)
		(void)close(sv[0]);
	if (sv[1] != SWM_NTP_TIME_FD)
		(void)close(sv[1]);
	(void)swm_ntp_init(2, parent);
}

static void
test_step(void)
{
	struct bus_net_time	r;
	struct timeval		big;
	int			n;

	fresh_socket();
	set_after = 5000000;		/* 5 ms off dom0 after: no STEP */
	n = set_calls;
	tally_check(settime(NET_TIME_OFFSET_MAX) == -1 && errno == EAGAIN &&
	    set_calls == n && taken().op == 0,
	    "step: 128 ms: not stepped, the kernel slews it");
	tally_check(settime(-NET_TIME_OFFSET_MAX) == -1 && set_calls == n,
	    "step: -128 ms: not stepped");
	tally_check(settime(NET_TIME_OFFSET_MAX + 1000) == 0 &&
	    set_calls == n + 1 &&
	    set_tv.tv_sec == now_tv.tv_sec && set_tv.tv_usec ==
	    now_tv.tv_usec + 128001 && taken().op == 0,
	    "step: 128 ms + 1 us: stepped to the clock asked; 5 ms off dom0 "
	    "after: no STEP, the OFFSETs follow");
	tally_check(settime(-NET_TIME_OFFSET_MAX - 1000) == 0 &&
	    set_calls == n + 2,
	    "step: -128 ms - 1 us: stepped back");
	set_after = NET_TIME_STEP_MIN;
	tally_check(settime(200 * S) == 0 && taken().op == 0,
	    "step: 128 ms off dom0 after, exactly: no STEP");
	set_after = NET_TIME_STEP_MIN + 1;
	tally_check(settime(200 * S) == 0 &&
	    (r = taken()).op == BUS_NET_TIME_STEP &&
	    (int64_t)r.ns == NET_TIME_STEP_MIN + 1,
	    "step: 128 ms + 1 ns off after: one STEP, d read after the step");
	set_after = -NET_TIME_STEP_MIN - 1;
	tally_check(settime(-200 * S) == 0 && (r = taken()).op ==
	    BUS_NET_TIME_STEP && (int64_t)r.ns == -NET_TIME_STEP_MIN - 1,
	    "step: back, 128 ms + 1 ns behind dom0 after: one STEP");
	set_rv = -1;
	n = set_calls;
	tally_check(settime(200 * S) == -1 && errno == EPERM &&
	    set_calls == n + 1 &&
	    taken().op == 0, "step: the step fails: -1, no STEP");
	set_rv = 0;
	ptp_errno = ENODEV;
	tally_check(settime(200 * S) == 0 && taken().op == 0,
	    "step: /dev/ptp_kvm fails after it: no STEP, said");
	ptp_errno = 0;
	ptp_fails = 2;
	tally_check(settime(200 * S) == 0 && taken().op == BUS_NET_TIME_STEP &&
	    ptp_fails == 0, "step: a read a tick crossed (EINVAL) twice: read "
	    "again, one STEP");
	ptp_fails = 3;
	tally_check(settime(200 * S) == 0 && taken().op == 0 && ptp_fails == 0,
	    "step: EINVAL three times: no STEP");
	n = set_calls;
	big.tv_sec = INT64_MIN;
	big.tv_usec = 0;
	tally_check(__wrap_settimeofday(&big, NULL) == 0 && set_calls == n + 1,
	    "step: a clock no subtraction reaches: stepped, no overflow");
	big.tv_sec = now_tv.tv_sec + 2;
	tally_check(__wrap_settimeofday(&big, NULL) == 0 && set_calls == n + 2,
	    "step: two seconds on: stepped, d not read for it");
	fail_gtod = 1;
	tally_check(settime(200 * S) == -1 && set_calls == n + 2,
	    "step: the clock not read: -1, no step");
	set_after = -1;
	ptp_sys = ptp_dev + 5000000;
}

/*
 * The socket's two ends: an OFFSET with no room is lost at once, never
 * waited for; with the agent gone, EPIPE, never SIGPIPE.
 */
static void
test_send(void)
{
	struct bus_net_time	r;
	int			n;

	fresh_socket();
	memset(&r, 0, sizeof(r));
	for (n = 0; send(SWM_NTP_TIME_FD, &r, sizeof(r), MSG_DONTWAIT) ==
	    (ssize_t)sizeof(r); n++)
		;
	boot_ns += NET_TIME_SEND;
	adjtime_answer(1);
	tally_check(n > 0 && errno == EAGAIN,
	    "send: a full socket: the OFFSET lost at once, never waited for");
	(void)close(agent);
	agent = -1;
	boot_ns += NET_TIME_SEND;
	adjtime_answer(1);
	set_after = NET_TIME_STEP_MIN + 1;
	tally_check(settime(200 * S) == 0,
	    "send: the agent gone: EPIPE, no SIGPIPE, swm-ntp lives");
	set_after = -1;
	fresh_socket();
}

static int
peers(void)
{
	struct ntp_peer	*p;
	int		 n = 0;

	TAILQ_FOREACH(p, &conf->ntp_peers, entry)
		n++;
	return (n);
}

static void
config_calloc(void)
{
	static struct ntpd_conf	c;

	fail_calloc = 1;
	(void)parse_config("10.9.0.123", &c);
}

static void
config_strdup(void)
{
	static struct ntpd_conf	c;

	fail_strdup = 1;
	(void)parse_config("10.9.0.123", &c);
}

static void
test_config(void)
{
	static struct ntpd_conf	c;
	struct ntp_peer		*p;
	struct sockaddr_in	*sin;
	int			 st;

	tally_check(parse_config("10.9.0.123,9.9.9.9", &c) == 0 && conf == &c &&
	    peers() == 2 && c.settime == 1,
	    "config: two servers, settime (OpenNTPD's -s)");
	p = TAILQ_FIRST(&c.ntp_peers);
	sin = (struct sockaddr_in *)&p->addr->ss;
	tally_check(sin->sin_family == AF_INET &&
	    ntohl(sin->sin_addr.s_addr) == 0x0A09007BU &&
	    p->state == STATE_DNS_DONE && p->addr_head.a == p->addr &&
	    strcmp(p->addr_head.name, "10.9.0.123") == 0 && p->weight == 1,
	    "config: the first, 10.9.0.123, numeric, as parse.y's server");
	tally_check(parse_config("1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4", &c) == 0 &&
	    peers() == SWM_NTP_SERVERS, "config: four, the most");
	tally_check(parse_config("1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4,5.5.5.5",
	    &c) ==
	    -1, "config: five: refused");
	tally_check(parse_config("::1", &c) == -1 &&
	    parse_config("pool.ntp.org", &c) == -1 &&
	    parse_config("", &c) == -1 && parse_config("1.1.1.1,", &c) == -1,
	    "config: IPv6, a name, empty, a trailing comma: refused");
	tally_check(parse_config("111.111.111.111,111.111.111.111,111.111.111.111,"
	    "111.111.111.111,111.111.111.111,1", &c) == -1,
	    "config: too long: refused");
	st = child(config_calloc);
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 1,
	    "config: no memory for an address: fatal");
	st = child(config_strdup);
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 1,
	    "config: no memory for a name: fatal");
}

static void
test_compat(void)
{
	struct passwd	*pw;
	struct servent	*se;
	struct pollfd	 pfd;
	int64_t		 f = 1000LL << 32, old = 0;	/* 1 ppm, ns/s << 32 */
	int		 mib[2] = { CTL_KERN, KERN_SECURELVL }, lvl = 7;
	size_t		 sz = sizeof(lvl);
	char		 path[256];

	tally_check(adjfreq(&f, NULL) == 0 &&
	    (adj_last.modes & ADJ_FREQUENCY) &&
	    adj_last.freq == 1L << 16, "adjfreq: 1 ppm is 65536 (ppm << 16)");
	f = -(500000LL << 32);				/* -500 ppm */
	tally_check(adjfreq(&f, &old) == 0 && adj_last.freq == -(500L << 16) &&
	    old == f, "adjfreq: -500 ppm, set and read back");
	tally_check(adjfreq(NULL, &old) == 0 && adj_last.modes == 0 && old == f,
	    "adjfreq: a read sets nothing");
	fail_adjtimex = 1;
	tally_check(adjfreq(&f, &old) == -1 && errno == EPERM,
	    "adjfreq: adjtimex refused: -1");
	tally_check(sysctl(mib, 2, &lvl, &sz, NULL, 0) == 0 && lvl == 0 &&
	    sz == sizeof(int), "sysctl: the securelevel is 0");
	mib[1] = 1;
	sz = sizeof(lvl);
	tally_check(sysctl(mib, 2, &lvl, &sz, NULL, 0) == -1 && errno == EINVAL,
	    "sysctl: any other: EINVAL");
	mib[1] = KERN_SECURELVL;
	sz = 1;
	tally_check(sysctl(mib, 2, &lvl, &sz, NULL, 0) == -1,
	    "sysctl: a short buffer: EINVAL");
	sz = sizeof(lvl);
	tally_check(sysctl(mib, 3, &lvl, &sz, NULL, 0) == -1 &&
	    sysctl(mib, 2, &lvl, &sz, &lvl, 0) == -1 &&
	    sysctl(mib, 2, &lvl, &sz, NULL, 1) == -1,
	    "sysctl: three levels, a new value, a new length: EINVAL");
	mib[0] = 2;
	tally_check(sysctl(mib, 2, &lvl, &sz, NULL, 0) == -1,
	    "sysctl: not CTL_KERN: EINVAL");
	mib[0] = CTL_KERN;
	tally_check(getexecpath(path, sizeof(path)) == 0 && path[0] == '/' &&
	    getexecpath(path, 2) == -1 && errno == ENAMETOOLONG,
	    "getexecpath: /proc/self/exe; a short buffer refused");
	fail_readlink = 1;
	tally_check(getexecpath(path, sizeof(path)) == -1,
	    "getexecpath: no /proc/self/exe: -1");
	pw = __wrap_getpwnam(NTPD_USER);
	tally_check(pw != NULL && pw->pw_uid == SWM_NTP_UID &&
	    pw->pw_gid == SWM_NTP_UID &&
	    strcmp(pw->pw_dir, SWM_NTP_EMPTY) == 0 &&
	    __wrap_getpwnam("root") == NULL,
	    "getpwnam: _ntp alone, uid 123, /var/empty; no /etc read");
	se = __wrap_getservbyname("ntp", "udp");
	tally_check(se != NULL && ntohs((uint16_t)se->s_port) == 123 &&
	    __wrap_getservbyname("ntp", "tcp") == NULL &&
	    __wrap_getservbyname("domain", "udp") == NULL,
	    "getservbyname: ntp/udp alone, 123");
	__wrap_endservent();
	pfd.fd = control_init(NULL);
	pfd.events = POLLIN;
	fail_pipe2 = 1;
	tally_check(control_init(NULL) == -1, "control: no pipe: -1");
	tally_check(pfd.fd >= 0 && poll(&pfd, 1, 0) == 0,
	    "control: a descriptor that never wakes the engine");
	tally_check(control_check(NULL) == 0 && control_listen(0) == 0 &&
	    control_accept(0) == 0 && control_dispatch_msg(NULL, NULL) == 0 &&
	    setup_listeners(NULL, NULL, (u_int *)&lvl) == 0 && lvl == 0 &&
	    server_dispatch(0, NULL) == 0 && sensor_scan() == 0 &&
	    constraint_init(NULL) == 0 && constraint_query(NULL, 0) == 0 &&
	    constraint_check(0) == 0 && priv_constraint_dispatch(NULL) == 0 &&
	    unveil("/", "x") == 0,
	    "stubs: no control, listener, sensor or constraint");
	sensor_init();
	sensor_query(NULL);
	constraint_purge();
	constraint_reset();
	constraint_msg_dns(0, NULL, 0);
	constraint_msg_result(0, NULL, 0);
	constraint_msg_close(0, NULL, 0);
	priv_constraint_msg(0, NULL, 0, NULL, 0, NULL);
	priv_constraint_kill(0);
	priv_constraint_check_child(0, 0);
	setproctitle("x");
	freezero(NULL, 0);
	freezero(strdup("x"), 2);
}

/* In a child: fn, and how the child ended. */
static int
child(void (*fn)(void))
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == 0) {
#ifdef COVER
		(void)signal(SIGABRT, dump_abort);
#endif
		fn();
		exit(0);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		return (-1);
	return (st);
}

static void
md5(void)
{
	MD5_CTX	c;
	uint8_t	d[MD5_DIGEST_LENGTH];

	MD5Init(&c);
	MD5Update(&c, "", 0);
	MD5Final(d, &c);
}

static void
md5_update(void)
{
	MD5_CTX	c;

	MD5Update(&c, "", 0);
}

static void
md5_final(void)
{
	MD5_CTX	c;
	uint8_t	d[MD5_DIGEST_LENGTH];

	MD5Final(d, &c);
}

static void
constraint_child(void)
{
	priv_constraint_child("/", 0, 0);
}

static void
test_aborts(void)
{
	int	st;

	st = child(md5);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
	    "md5: never called; called, it aborts");
	st = child(md5_update);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
	    "md5: update too");
	st = child(md5_final);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
	    "md5: final too");
	st = child(constraint_child);
	tally_check(WIFEXITED(st) && WEXITSTATUS(st) != 0,
	    "constraints: no child to run: fatal");
}

/* --- pledge -------------------------------------------------------------- */

static const char	*promise;

static void
nnp(void)
{
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		_exit(90);
}

/* Pledge promise, then do what the row names; exit 0 when it lived. */
static void
p_open(void)
{
	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)open("/dev/null", O_RDONLY);
}

static void
p_inet(void)
{
	int	s;

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) == -1)
		_exit(92);
	(void)close(s);
}

static void
p_inet6(void)
{
	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)socket(AF_INET6, SOCK_DGRAM, 0);
}

static void
p_unix(void)
{
	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)socket(AF_UNIX, SOCK_DGRAM, 0);
}

static void
p_settime(void)
{
	struct timespec	ts = { 0, 0 };

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)syscall(SYS_clock_settime, CLOCK_REALTIME, &ts);
}

static void
p_exec(void)
{
	char	*argv[] = { (char *)"true", NULL };

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)execve("/bin/true", argv, argv + 1);
}

static void
p_again(void)
{
	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	_exit(pledge("stdio inet", NULL) == -1 && errno == EINVAL ? 0 : 93);
}

static void
p_ptp(void)
{
	struct ptp_sys_offset_precise	p;
	int				fd;

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	fd = ptp_fake;
	(void)__real_ioctl(fd, PTP_SYS_OFFSET_PRECISE, &p);	/* ENOTTY */
}

static void
p_fionread(void)
{
	int	n;

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)__real_ioctl(0, FIONREAD, &n);
}

static void
p_adjtime(void)
{
	struct timex	tx;

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	memset(&tx, 0, sizeof(tx));
	(void)syscall(SYS_adjtimex, &tx);
}

/* ntpd_settime's localtime under the parent's filter, TZ as given. */
static void
p_localtime(void)
{
	time_t	t = 0;

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)localtime(&t);
	(void)localtime(&t);
}

static void
p_settimeofday(void)
{
	struct timeval	tv = { 0, 0 };

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)syscall(SYS_settimeofday, &tv, NULL);
}

static void
p_wait4(void)
{
	int	st;

	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)waitpid(-1, &st, WNOHANG);
}

/* writefreq's ftruncate, on a file opened before the pledge. */
static void
p_ftruncate(void)
{
	FILE	*fp;

	nnp();
	if ((fp = tmpfile()) == NULL)
		_exit(94);
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)ftruncate(fileno(fp), 0);
}

/* writefreq's fsync, on a file opened before the pledge. */
static void
p_fsync(void)
{
	FILE	*fp;

	nnp();
	if ((fp = tmpfile()) == NULL)
		_exit(94);
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)fsync(fileno(fp));
}

static void
p_kill(void)
{
	nnp();
	if (pledge(promise, NULL) != 0)
		_exit(91);
	(void)kill(getpid(), 0);
}

#ifdef COVER
/* A set recorded, not installed; a second pledge refused.  Exit 0. */
static void
p_cover(void)
{
	int	n = installs;

	if (pledge(promise, NULL) != 0 || installs != n + 1 || install_n < 30)
		exit(91);
	exit(pledge(promise, NULL) == -1 && errno == EINVAL ? 0 : 92);
}
#endif

static int
killed(int st)
{
	return (WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS);
}

static int
lived(int st)
{
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void
test_pledge(void)
{
	errno = 0;
	tally_check(pledge("stdio rpath", NULL) == -1 && errno == EINVAL,
	    "pledge: an unknown promise: EINVAL");
	tally_check(pledge("stdio inet", "stdio") == -1 && errno == EINVAL,
	    "pledge: execpromises: EINVAL");
	tally_check(pledge(NULL, NULL) == -1 && errno == EINVAL,
	    "pledge: no promises: EINVAL");
#ifdef COVER
	install_rv = -1;
	tally_check(pledge("stdio inet", NULL) == -1 && installs == 1,
	    "cover: a filter that does not install: -1");
	install_rv = 0;
	promise = "stdio inet";
	tally_check(lived(child(p_cover)),
	    "cover: the engine's set, then no second");
	promise = "stdio dns";
	tally_check(lived(child(p_cover)), "cover: the dns engine's set");
	promise = "stdio settime proc exec";
	tally_check(lived(child(p_cover)), "cover: the parent's set");
#else
	promise = "stdio inet";
	tally_check(killed(child(p_open)), "engine: open() kills it");
	tally_check(lived(child(p_inet)), "engine: an AF_INET socket lives");
	tally_check(killed(child(p_inet6)),
	    "engine: an AF_INET6 socket kills it");
	tally_check(killed(child(p_unix)),
	    "engine: an AF_UNIX socket kills it");
	tally_check(killed(child(p_settime)) && killed(child(p_settimeofday)),
	    "engine: a clock set kills it");
	tally_check(killed(child(p_kill)), "engine: a signal kills it");
	tally_check(lived(child(p_adjtime)),
	    "engine: an adjtime read lives (upstream's getoffset)");
	tally_check(killed(child(p_exec)), "engine: execve kills it");
	tally_check(killed(child(p_ftruncate)) && killed(child(p_fsync)),
	    "engine: ftruncate and fsync kill it");
	tally_check(lived(child(p_again)),
	    "engine: a second pledge, even narrowing: EINVAL");
	promise = "stdio dns";
	tally_check(killed(child(p_open)) && lived(child(p_inet)) &&
	    killed(child(p_inet6)) && killed(child(p_unix)) &&
	    killed(child(p_settime)) && killed(child(p_exec)) &&
	    killed(child(p_kill)),
	    "dns engine: AF_INET alone; no AF_INET6, AF_UNIX, open, clock "
	    "set, signal or exec");
	promise = "stdio settime proc exec";
	tally_check(lived(child(p_adjtime)) && lived(child(p_settime)) &&
	    lived(child(p_settimeofday)) && lived(child(p_wait4)),
	    "parent: adjtimex, clock_settime, settimeofday and wait4 live");
	tally_check(lived(child(p_ftruncate)) && lived(child(p_fsync)),
	    "parent: writefreq's ftruncate and fsync of the drift file live");
	tally_check(killed(child(p_kill)), "parent: a signal kills it");
	tally_check(lived(child(p_ptp)),
	    "parent: the PTP_SYS_OFFSET_PRECISE ioctl lives -- matched by its "
	    "command, on any fd");
	tally_check(killed(child(p_fionread)),
	    "parent: any other ioctl kills it");
	setenv("TZ", "UTC0", 1);
	tally_check(lived(child(p_localtime)),
	    "parent: localtime lives with TZ=UTC0, as PID 1 gives it");
	unsetenv("TZ");
	tally_check(killed(child(p_inet)), "parent: a socket kills it");
	tally_check(killed(child(p_open)) && killed(child(p_exec)),
	    "parent: open and exec kill it (its proc exec were the "
	    "constraints')");
#endif
}

int
main(void)
{
#ifdef COVER
	tally_plan(71);
#else
	tally_plan(86);
#endif
	(void)alarm(60);	/* a send that waits is a failure, not a hang */
	log_init(LOG_TO_STDERR, 0, LOG_DAEMON);
	test_ptp();
	test_init();
	test_offset();
	test_step();
	test_send();
	test_config();
	test_compat();
	test_aborts();
	test_pledge();
	return (tally_done());
}
