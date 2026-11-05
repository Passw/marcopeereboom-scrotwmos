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
 * swm_ntp.c -- the net VM's own part of swm-ntp (swm_ntp.h).  ntpd runs
 * as upstream wrote it: main is VENDOR/ntpd.c's, renamed ntpd_main, and
 * the loop closes on the net VM's own clock.  Two of its calls are
 * ours, by --wrap, in the parent alone:
 *
 *  - settimeofday, ntpd's one step at its first start of a boot (-s:
 *    parse_config sets it): the net VM is stepped past
 *    NET_TIME_OFFSET_MAX -- the kernel slews at 500 ppm, a day and more
 *    for a minute off, and ntpd says synced only once a slew is done --
 *    else refused, said, and the engine slews.  dom0 is told with a STEP
 *    when the net VM is then past NET_TIME_STEP_MIN off it (128 ms, ntpd
 *    -s at boot); nearer, it follows the OFFSETs.
 *  - imsg_compose of the parent's IMSG_ADJTIME answer, which carries
 *    ntpd's own synced: while synced, an OFFSET record, no sooner than
 *    NET_TIME_SEND after the last.
 *
 * A record is the net VM's clock minus dom0's, read on /dev/ptp_kvm, sent
 * on the time socket as the agent relays it (struct bus_net_time); dom0
 * judges it (lib/libsession/net_time.h).  Nothing here parses what
 * comes from the network: the engine does, chrooted, as _ntp.
 */

#include <linux/capability.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <linux/ptp_clock.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ntpd.h"
#include "swm_ntp.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/net_ntp.h"
#include "lib/libsession/session_caps.h"


_Static_assert(SWM_NTP_UID == NET_NTP_UID, "_ntp, the engine and its rules");
_Static_assert(SWM_NTP_SERVERS == NET_DHCP_NTP_MAX,
    "-f takes every server a lease can name");

static int	parent;		/* no -P: ntpd's privileged parent */
static int	time_fd = -1;	/* the time socket, the parent's */
static int	ptp_fd = -1;	/* /dev/ptp_kvm, the parent's */
static int	sent;		/* an OFFSET went, at sent_ns */
static int64_t	sent_ns;

static int64_t
ns(const struct ptp_clock_time *t)
{
	return ((int64_t)t->sec * NET_TIME_NS + t->nsec);
}

/*
 * ptp_kvm keeps no history for a cross-timestamp, so a read a tick
 * crosses is EINVAL (get_device_system_crosststamp): read again.
 */
#define PTP_TRIES	3

int
swm_ntp_ptp(int fd, int64_t *d)
{
	struct ptp_sys_offset_precise	p;
	int				i;

	for (i = 0; i < PTP_TRIES; i++) {
		memset(&p, 0, sizeof(p));
		if (ioctl(fd, PTP_SYS_OFFSET_PRECISE, &p) == 0) {
			*d = ns(&p.sys_realtime) - ns(&p.device);
			return (0);
		}
		if (errno != EINVAL)
			break;
	}
	return (-1);
}

/*
 * A record for dom0, d read now: an OFFSET goes when the socket has
 * room and is lost, said, when it has none -- the next comes; the one
 * STEP waits for room.  A peer gone is EPIPE, never SIGPIPE.
 */
static void
record(uint64_t op, int64_t d)
{
	struct bus_net_time	r;

	r.op = op;
	r.ns = (uint64_t)d;
	if (send(time_fd, &r, sizeof(r), MSG_NOSIGNAL |
	    (op == NET_TIME_STEP ? 0 : MSG_DONTWAIT)) != (ssize_t)sizeof(r))
		log_warn("the time socket: a record lost");
}

/* d read now, or -1 (said) with no ptp or time socket to use. */
static int
measure(int64_t *d)
{
	if (ptp_fd == -1 || time_fd == -1)
		return (-1);
	if (swm_ntp_ptp(ptp_fd, d) == -1) {
		log_warn("%s", SWM_NTP_PTP);
		return (-1);
	}
	return (0);
}

int
swm_ntp_parent(void)
{
	/*
	 * ntpd_settime's localtime opens no file after the filter: PID 1
	 * gives TZ=UTC0, a rule, which tzset reads now.
	 */
	tzset();
	/*
	 * CAP_SYS_TIME alone, permitted and effective.  The bounding set
	 * stays PID 1's, SWM_NTP_CAPS: narrowing it takes CAP_SETPCAP,
	 * which swm-ntp is not given, and the parent never execs again
	 * (its filter kills execve), so the set is never read.
	 */
	if (session_caps_drop_phase2(1ULL << CAP_SYS_TIME) == -1)
		fatal("keeping CAP_SYS_TIME alone");
	if ((ptp_fd = open(SWM_NTP_PTP, O_RDONLY | O_CLOEXEC)) == -1)
		log_warn("%s: no records for dom0", SWM_NTP_PTP);
	return (ptp_fd);
}

int	__real_settimeofday(const struct timeval *, const void *);
int	__wrap_settimeofday(const struct timeval *, const void *);
int	__real_imsg_compose(struct imsgbuf *, uint32_t, uint32_t, pid_t, int,
	    const void *, size_t);
int	__wrap_imsg_compose(struct imsgbuf *, uint32_t, uint32_t, pid_t, int,
	    const void *, size_t);

/*
 * The step: ntpd_settime hands the clock it wants.  128 ms or less off
 * is the kernel's to slew (the engine goes on to adjtime); more is
 * stepped -- the seconds judged first, which no product overflows --
 * and dom0 is told when then past NET_TIME_STEP_MIN off it.
 */
int
__wrap_settimeofday(const struct timeval *tv, const void *tz)
{
	struct timeval	now;
	int64_t		s, d;

	if (gettimeofday(&now, NULL) == -1)
		return (-1);
	if (__builtin_sub_overflow((int64_t)tv->tv_sec, (int64_t)now.tv_sec,
	    &s))
		s = INT64_MAX;	/* any step that far is taken */
	d = s >= -1 && s <= 1 ? s * NET_TIME_NS +
	    ((int64_t)tv->tv_usec - now.tv_usec) * 1000 : INT64_MAX;
	if (d <= NET_TIME_OFFSET_MAX && d >= -NET_TIME_OFFSET_MAX) {
		log_info("offset %.3fs: 128 ms or less, slewed, not stepped",
		    (double)d / NET_TIME_NS);
		errno = EAGAIN;
		return (-1);
	}
	if (__real_settimeofday(tv, tz) == -1)
		return (-1);
	if (measure(&d) == 0 && (d > NET_TIME_STEP_MIN ||
	    d < -NET_TIME_STEP_MIN))
		record(NET_TIME_STEP, d);
	return (0);
}

/* The parent's IMSG_ADJTIME answer: ntpd's synced, in an int. */
int
__wrap_imsg_compose(struct imsgbuf *ibuf, uint32_t type, uint32_t peer,
    pid_t pid, int fd, const void *data, size_t len)
{
	struct timespec	ts;
	int64_t		now, d;
	int		synced;

	if (parent && type == IMSG_ADJTIME && len == sizeof(synced)) {
		memcpy(&synced, data, sizeof(synced));
		(void)clock_gettime(CLOCK_BOOTTIME, &ts);
		now = (int64_t)ts.tv_sec * NET_TIME_NS + ts.tv_nsec;
		if (synced == 1 && (!sent || now - sent_ns >= NET_TIME_SEND)) {
			if (measure(&d) == 0)
				record(NET_TIME_OFFSET, d);
			sent = 1;
			sent_ns = now;
		}
	}
	return (__real_imsg_compose(ibuf, type, peer, pid, fd, data, len));
}

int
swm_ntp_init(int argc, char *argv[])
{
	socklen_t	len = sizeof(int);
	int		i, type;

	parent = 1;
	for (i = 1; i < argc; i++)
		if (strcmp(argv[i], "-P") == 0)
			parent = 0;
	if (!parent)
		return (0);
	if (getsockopt(SWM_NTP_TIME_FD, SOL_SOCKET, SO_TYPE, &type,
	    &len) == -1 || type != SOCK_SEQPACKET) {
		fprintf(stderr, "swm-ntp: no time socket on fd %d\n",
		    SWM_NTP_TIME_FD);
		return (-1);
	}
	/* On an AF_UNIX socket getsockopt found, neither fails. */
	(void)shutdown(SWM_NTP_TIME_FD, SHUT_RD);
	(void)fcntl(SWM_NTP_TIME_FD, F_SETFD, FD_CLOEXEC);
	time_fd = SWM_NTP_TIME_FD;
	return (0);
}
