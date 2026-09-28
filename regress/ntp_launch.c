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
 * ntp_launch -- swm-ntp started as the net VM's PID 1 starts it (3d,
 * bin/scrotwmd/guest.c ntp_start), for test_swm_ntp_live.sh: the time
 * socket on SWM_NTP_TIME_FD, SWM_NTP_CAPS alone, no_new_privs, TZ=UTC0.
 * It prints each record the socket carries, and how swm-ntp ended, or
 * TIMEOUT (and ends it) after SECONDS.
 *
 * usage: ntp_launch SECONDS PROGRAM ARGS...
 */

#include <sys/socket.h>
#include <sys/wait.h>

#include <linux/capability.h>

#include <err.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "bin/swm-ntp/swm_ntp.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/session_caps.h"

int
main(int argc, char *argv[])
{
	struct bus_net_time	 r;
	struct pollfd		 pfd;
	char			*envp[] = { (char *)"TZ=UTC0", NULL };
	time_t			 end;
	pid_t			 pid;
	int			 sv[2], st;

	if (argc < 3)
		errx(2, "usage: ntp_launch SECONDS PROGRAM ARGS...");
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	(void)setvbuf(stdout, NULL, _IOLBF, 0);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		if (dup2(sv[0], SWM_NTP_TIME_FD) != SWM_NTP_TIME_FD ||
		    session_caps_drop_phase1(SWM_NTP_CAPS) != 0 ||
		    session_caps_drop_phase2(SWM_NTP_CAPS) != 0)
			err(1, "the child's setup");
		execve(argv[2], argv + 2, envp);
		err(1, "execve %s", argv[2]);
	}
	(void)close(sv[0]);
	printf("PID %d\n", (int)pid);
	end = time(NULL) + atoi(argv[1]);
	pfd.fd = sv[1];
	pfd.events = POLLIN;
	while (time(NULL) < end) {
		if (poll(&pfd, 1, 200) > 0 &&
		    recv(sv[1], &r, sizeof(r), 0) == (ssize_t)sizeof(r))
			printf("RECORD op %llu ns %lld\n",
			    (unsigned long long)r.op, (long long)r.ns);
		if (waitpid(pid, &st, WNOHANG) == pid) {
			printf("ENDED %s %d\n", WIFSIGNALED(st) ? "signal" :
			    "status", WIFSIGNALED(st) ? WTERMSIG(st) :
			    WEXITSTATUS(st));
			return (0);
		}
	}
	(void)kill(pid, SIGTERM);
	(void)waitpid(pid, &st, 0);
	printf("TIMEOUT\n");
	return (0);
}
