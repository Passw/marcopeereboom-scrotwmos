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

#include "lib/libsession/seccomp_relay.h"
#include "lib/libsession/seccomp.h"

#include <fcntl.h>

/* The relay's and the reaper's: waitpid and the signal forwarding loop. */
static const int relay[] = {
	SYS_wait4,
	SYS_kill,
	SYS_clock_gettime,	/* the reaper's stop (stop_order.c) */
	SYS_clock_nanosleep,
	SYS_tgkill,
	SYS_tkill,		/* older glibc raise() uses tkill, not tgkill */
	SYS_getpid,
	SYS_gettid,
	SYS_rt_sigaction,
	SYS_rt_sigprocmask,
	SYS_rt_sigreturn,
	SYS_exit_group,
	SYS_restart_syscall,
};
#define NRELAY	(int)(sizeof(relay) / sizeof(relay[0]))

/*
 * The reaper's stop, past the relay's: /proc and a process's stat read
 * only, with the flags stop_order.c opens them with; its children
 * signalled by pidfd.
 */
static const struct seccomp_rule	stop[] = {
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDONLY | O_DIRECTORY | O_CLOEXEC),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDONLY | O_CLOEXEC),
	SECCOMP_ALLOW(SYS_getdents64),
	SECCOMP_ALLOW(SYS_read),
	SECCOMP_ALLOW(SYS_close),
	SECCOMP_ALLOW_ARG(SYS_pidfd_open, 1, 0),
	SECCOMP_ALLOW(SYS_pidfd_send_signal),
};
#define NSTOP	(int)(sizeof(stop) / sizeof(stop[0]))

_Static_assert(NRELAY + NSTOP <= SECCOMP_MAX_RULES,
    "the reaper's filter exceeds SECCOMP_MAX_RULES");

int
seccomp_relay_install(void)
{
	return (seccomp_install(relay, NRELAY, SECCOMP_RET_KILL_PROCESS));
}

int
seccomp_reaper_install(void)
{
	struct seccomp_rule	r[NRELAY + NSTOP];
	int			i;

	for (i = 0; i < NRELAY; i++)
		r[i] = (struct seccomp_rule)SECCOMP_ALLOW(relay[i]);
	for (i = 0; i < NSTOP; i++)
		r[NRELAY + i] = stop[i];
	return (seccomp_install_rules(r, NRELAY + NSTOP,
	    SECCOMP_RET_KILL_PROCESS));
}
