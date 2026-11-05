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
 * swm-ntp -- OpenBSD's ntpd in the net VM,
 * vendored unchanged (VENDOR); what is ours: compat.c (the libc and the
 * stubs), pledge.c (pledge as seccomp), swm_ntp.c (the step's gate and
 * the records that cross to dom0).  The net VM's PID 1 starts it as
 *
 *	swm-ntp -d -f <a.b.c.d[,a.b.c.d...]>
 *
 * as root, with SWM_NTP_CAPS alone and no_new_privs, TZ=UTC0 its one
 * variable, and the time socket (SOCK_SEQPACKET, the agent's other end)
 * on SWM_NTP_TIME_FD.
 */

#ifndef _SWM_NTP_H_
#define _SWM_NTP_H_

#include <stdint.h>

#define SWM_NTP_SERVERS	4		/* -f's list: at most */
#define SWM_NTP_UID	123		/* _ntp, uid and gid */
#define SWM_NTP_EMPTY	"/var/empty"	/* _ntp's home: its chroot */
#define SWM_NTP_TIME_FD	4		/* the time socket, from PID 1 */
/*
 * dom0's clock: ptp_kvm's PTP device, by the link PID 1 makes to the
 * ptpN of that clock_name (the NICs' clocks are ptp devices too), as
 * udev names it.
 */
#define SWM_NTP_PTP	"/dev/ptp_kvm"
#define SWM_NTP_PTP_NAME	"KVM virtual PTP"
#define SWM_NTP_NOSTEP	"SWM_NTP_NOSTEP"	/* set: no step this start */

/*
 * The capabilities PID 1 starts swm-ntp with: the engine's chroot and
 * privilege drop, and the clock.  The parent keeps CAP_SYS_TIME alone
 * once its children run (swm_ntp_parent).
 */
#define SWM_NTP_CAPS	((1ULL << CAP_SYS_CHROOT) | (1ULL << CAP_SETUID) | \
			    (1ULL << CAP_SETGID) | (1ULL << CAP_SYS_TIME))

/*
 * Before ntpd runs, the role from argv: a child (-P) starts as
 * upstream's does; the parent takes the time socket, PID 1's -- a
 * SOCK_SEQPACKET on SWM_NTP_TIME_FD, written here and read by the agent
 * alone -- shut for reading and closed on exec, so neither child ever
 * holds it.  0, or -1 (said) with no time socket.
 */
int	swm_ntp_init(int argc, char *argv[]);

/*
 * The parent's last setup, from its pledge: /dev/ptp_kvm opened, its
 * permitted and effective capabilities down to CAP_SYS_TIME, the time
 * zone read (no file is opened after).  The ptp descriptor, or -1 (no
 * records: said).
 */
int	swm_ntp_parent(void);

/*
 * The net VM's clock minus dom0's, in ns, read on fd
 * (PTP_SYS_OFFSET_PRECISE): 0 with *d, or -1 with errno.
 */
int	swm_ntp_ptp(int fd, int64_t *d);

#endif
