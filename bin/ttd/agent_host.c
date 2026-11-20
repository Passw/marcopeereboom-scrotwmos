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
 * ttd-place -- byol's place agent (doc/design-byol-timetravel.md,
 * decision 9): what a dom0 runs in its backup VM, libtt's serve.c,
 * place.c and agent.c, run on the box.  ttd forks and execs it for libtt
 * (tt_host vm_start): a process of its own, nothing of ttd's memory in it
 * (the root's key, libtt's secrets).  Its mounts are in a namespace of its
 * own, the place at AGENT_MNT, gone with it.
 * usage: ttd-place <disk>|-  (<disk>: the place's, its name under
 * /sys/block; -: a network place's job, or none); its point at fd 3
 * (closed: none), its end of the bus at fd 4.
 */

#include "lib/libtt/agent.h"
#include "lib/libtt/serve.h"

#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>

#include <err.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

#define AGENT_MNT	"/run/swm-place"
#define AGENT_POINT_FD	3
#define AGENT_BUS_FD	4

static char	 place_disk[32];

static int
place_disk_name(char *out, size_t len)
{
	if (place_disk[0] == '\0' ||
	    (size_t)snprintf(out, len, "%s", place_disk) >= len)
		return (-1);
	return (0);
}

/* The point ttd gave the job, a copy's source; none: OK, no source. */
static unsigned
place_point(int *src)
{
	*src = fcntl(AGENT_POINT_FD, F_DUPFD_CLOEXEC, 0);
	return (BACKUP_OK);
}

static const struct agent_host place_host = {
	.mnt = AGENT_MNT,
	.disk = place_disk_name,
	.point = place_point,
};

int
main(int argc, char *argv[])
{
	if (argc != 2 || (strcmp(argv[1], "-") != 0 &&
	    (size_t)snprintf(place_disk, sizeof(place_disk), "%s", argv[1]) >=
	    sizeof(place_disk))) {
		fprintf(stderr, "usage: ttd-place <disk>|-\n");
		return (2);
	}
	/* An SMB account's password passes by: no swap, no core of it. */
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0 ||
	    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
		err(1, "ttd-place: its memory");
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		err(1, "ttd-place: a mount namespace");
	serve(AGENT_BUS_FD, &place_host);
	/* The unmount writes the place's file system out. */
	agent_unmount(&place_host);
	return (0);
}
