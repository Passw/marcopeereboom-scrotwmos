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
 * its design): what a dom0 runs in its ttvm, libtt's serve.c,
 * place.c and agent.c, run on the box.  swmtool store restore execs it
 * (backup_agent_on): a process of its own, nothing of its caller's
 * memory in it.  Its body is the bare
 * tt's place child's (tt_place_harden, tt_place_serve): its mounts in a
 * namespace of its own, gone with it.
 * usage: ttd-place <disk>|-  (<disk>: the place's, its name under
 * /sys/block; -: a network place's job, or none); its end of the bus at
 * fd 4.  A restore reads: no point.
 */

#include "lib/libtt/child.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define AGENT_BUS_FD	4

int
main(int argc, char *argv[])
{
	if (argc != 2) {
		fprintf(stderr, "usage: ttd-place <disk>|-\n");
		return (2);
	}
	/* The place child's body (lib/libtt/child.c), exec'd: the same. */
	if (tt_place_harden() != 0)
		return (1);
	tt_place_serve(AGENT_BUS_FD, strcmp(argv[1], "-") == 0 ? "" :
	    argv[1], -1);
}
