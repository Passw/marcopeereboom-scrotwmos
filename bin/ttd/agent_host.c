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
 * agent_host.c -- byol's place agent (doc/design-byol-timetravel.md,
 * its design): what a dom0 runs in its backup VM, the same serve.c,
 * place.c and agent.c of bin/swm-backup, run as a child of ttd on the
 * box.  No VM: byol is the box itself.  libtt's tt_host vm_* are its
 * start; the child's mounts are in a namespace of its own, the place at
 * AGENT_MNT, gone with it.
 */

#include "bin/ttd/agent_host.h"
#include "bin/swm-backup/agent.h"
#include "bin/swm-backup/serve.h"
#include "lib/libsession/mon_tm.h"	/* tm_place_net, TM_NET_* */
#include "lib/libsession/session.h"	/* SESSION_REACH_FULL */
#include "lib/libcompat/closefrom.h"

#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define AGENT_MNT	"/run/swm-place"
#define AGENT_POINT_FD	3		/* the point, in the child */
#define AGENT_BUS_FD	4		/* its end of the bus */

const char		*agent_mnt = AGENT_MNT;
static char		 place_disk[32];	/* the child's */
static pid_t		 agent_pid = -1;	/* ttd's: one at a time */

int
agent_disk(char *out, size_t len)
{
	if (place_disk[0] == '\0' ||
	    (size_t)snprintf(out, len, "%s", place_disk) >= len)
		return (-1);
	return (0);
}

/* The point libtt gave the job, a copy's source; none: OK, no source. */
unsigned
agent_point(int *src)
{
	*src = fcntl(AGENT_POINT_FD, F_DUPFD_CLOEXEC, 0);
	return (BACKUP_OK);
}

/* dfd's whole disk's name under /sys/block, into place_disk.  0, or -1. */
static int
disk_name(int dfd)
{
	struct stat	 st;
	char		 p[64], real[PATH_MAX];
	const char	*base;

	if (fstat(dfd, &st) != 0 || !S_ISBLK(st.st_mode) ||
	    (size_t)snprintf(p, sizeof(p), "/sys/dev/block/%u:%u",
	    major(st.st_rdev), minor(st.st_rdev)) >= sizeof(p) ||
	    realpath(p, real) == NULL || (base = strrchr(real, '/')) == NULL ||
	    strlcpy(place_disk, base + 1, sizeof(place_disk)) >=
	    sizeof(place_disk))
		return (-1);
	return (0);
}

int
ttd_vm_net(void *arg, uint32_t kind, int reach, int *busy, int *wait)
{
	*busy = agent_pid != -1;
	*wait = 0;
	/* The box's own network: no switch to wait for. */
	return (tm_place_net(kind, 1, SESSION_REACH_FULL));
}

/*
 * The agent forked on dfd (the place's disk, -1 none) and pfd (the
 * point, -1 none), serve.c on its end of the bus, *bus ttd's.  dfd is
 * libtt's O_EXCL open of the whole disk: the child takes the disk's
 * name from it and closes it, so its partition mounts.  Its pid, or -1.
 */
pid_t
ttd_vm_start(void *arg, int dfd, int pfd, int reach, int *bus)
{
	int	sv[2], b, p;
	pid_t	pid;

	*bus = -1;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		warn("ttd: place: the agent's bus");
		return (-1);
	}
	if ((pid = fork()) == -1) {
		warn("ttd: place: fork");
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-1);
	}
	if (pid == 0) {
		/* Both above where they go first: either may be 3 or 4. */
		b = fcntl(sv[1], F_DUPFD, 10);
		p = pfd >= 0 ? fcntl(pfd, F_DUPFD, 10) : -1;
		place_disk[0] = '\0';
		if (b < 0 || (pfd >= 0 && p < 0) ||
		    (dfd >= 0 && disk_name(dfd) != 0) ||
		    unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    dup2(b, AGENT_BUS_FD) != AGENT_BUS_FD ||
		    (p >= 0 ? dup2(p, AGENT_POINT_FD) != AGENT_POINT_FD :
		    close(AGENT_POINT_FD) != 0 && errno != EBADF)) {
			warn("ttd: place: the agent");
			_exit(1);
		}
		/* Nothing of ttd's past them: no store, no socket, no disk. */
		closefrom(AGENT_BUS_FD + 1);
		serve(AGENT_BUS_FD);
		sync();
		agent_unmount();
		_exit(0);
	}
	(void)close(sv[1]);
	agent_pid = pid;
	*bus = sv[0];
	return (pid);
}

void
ttd_vm_reaped(void *arg, int child)
{
	agent_pid = -1;
}

void
ttd_vm_end(void *arg)
{
	agent_pid = -1;
}
