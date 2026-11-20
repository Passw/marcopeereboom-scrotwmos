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
 * netplace_run -- a command run beside the network place's server
 * (netplace.h): the server up in a network namespace of this process's
 * own, the command run in it with the server's addresses in its
 * environment, the server stopped after.  byol's place on NFS
 * (test_ttd.sh nfs): the test mounts the export, the place.
 * usage: netplace_run <dir> <tree> <command> [<arg>]...
 * Its command's exit; 77, no server image (make -C regress netplace-vm);
 * 1, the server not up.
 */

#include <sys/wait.h>

#include <err.h>
#include <stdlib.h>
#include <unistd.h>

#include "netplace.h"

int
main(int argc, char *argv[])
{
	struct netplace	np;
	pid_t		pid;
	int		rc, st;

	if (argc < 4)
		errx(2, "usage: netplace_run <dir> <tree> <command> "
		    "[<arg>]...");
	if ((rc = netplace_up(&np, argv[1], argv[2])) != 0)
		return (rc > 0 ? 77 : 1);
	if (setenv("NETPLACE_NFS", NETPLACE_NFS, 1) != 0 ||
	    setenv("NETPLACE_NFS_SQUASH", NETPLACE_NFS_SQUASH, 1) != 0 ||
	    setenv("NETPLACE_SMB", NETPLACE_SMB, 1) != 0 ||
	    setenv("NETPLACE_SMB_USER", NETPLACE_SMB_USER, 1) != 0 ||
	    setenv("NETPLACE_SMB_PASS", NETPLACE_SMB_PASS, 1) != 0)
		err(1, "setenv");
	if ((pid = fork()) == 0) {
		execvp(argv[3], argv + 3);
		err(127, "%s", argv[3]);
	}
	if (pid == -1)
		warn("netplace_run: fork");
	st = -1;
	while (pid > 0 && waitpid(pid, &st, 0) == -1)
		;
	netplace_stop(&np, 0);
	return (pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 1);
}
