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
 * swm-exchange -- byol's rollback at boot (doc/design-byol-timetravel.md,
 * decision 8), in the initramfs before the root is mapped: a staged
 * point (SESSION_STORE_ROOT_NEXT, marked) swapped with the root by one
 * renameat2(RENAME_EXCHANGE), the old root then named
 * SESSION_STORE_ROOT_PREV, the root's mark cleared.  A stage is marked
 * before its rename, so that rename is its one commit.  Each step is one
 * the next boot does again or skips, so a power cut anywhere boots the
 * old root or the new one:
 *   a stage a cut stopped   its .part: removed
 *   the next one marked     the swap not done: swapped
 *   the next one unmarked   the old root: named the previous one
 *   the root marked         swapped, its mark not cleared: cleared
 * usage: swm-exchange <images dir>.  0, nothing or all done; 1 said.
 */

#include "lib/libsession/session.h"	/* SESSION_STORE_* */

#include <sys/stat.h>
#include <sys/xattr.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

/*
 * name in dfd carries the rollback's mark: 1, 0, or -1 (none there).  A
 * read that fails but for ENOENT or ENODATA is no answer: the tool stops.
 */
static int
marked(int dfd, const char *name)
{
	char	v[16];
	int	fd, rc;

	if ((fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		if (errno != ENOENT)
			err(1, "swm-exchange: %s", name);
		return (-1);
	}
	rc = fgetxattr(fd, SESSION_STORE_BACK_XATTR, v, sizeof(v)) >= 0;
	if (rc == 0 && errno != ENODATA)
		err(1, "swm-exchange: %s: its mark", name);
	(void)close(fd);
	return (rc);
}

/* The root's mark, from a swap before, cleared, or the tool stops. */
static void
root_unmark(int dfd)
{
	int	fd;

	if (marked(dfd, SESSION_STORE_ROOT_IMG) != 1)
		return;
	if ((fd = openat(dfd, SESSION_STORE_ROOT_IMG,
	    O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    fremovexattr(fd, SESSION_STORE_BACK_XATTR) != 0 ||
	    fsync(fd) != 0)
		err(1, "swm-exchange: the root's mark");
	(void)close(fd);
}

int
main(int argc, char *argv[])
{
	int	dfd;

	if (argc != 2) {
		fprintf(stderr, "usage: swm-exchange <images dir>\n");
		return (2);
	}
	if ((dfd = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		err(1, "swm-exchange: %s", argv[1]);
	if (unlinkat(dfd, SESSION_STORE_ROOT_NEXT ".part", 0) == 0 &&
	    fsync(dfd) != 0)
		err(1, "swm-exchange: a cut stage's removal");
	/*
	 * A mark a swap before left on the root, first: swapped out, it
	 * would read as a stage and come back unasked.
	 */
	root_unmark(dfd);
	if (marked(dfd, SESSION_STORE_ROOT_NEXT) == 1) {
		if (renameat2(dfd, SESSION_STORE_ROOT_NEXT, dfd,
		    SESSION_STORE_ROOT_IMG, RENAME_EXCHANGE) != 0 ||
		    fsync(dfd) != 0)
			err(1, "swm-exchange: the swap");
		warnx("swm-exchange: the root rolled back to its point");
	}
	if (marked(dfd, SESSION_STORE_ROOT_NEXT) == 0 &&
	    (renameat(dfd, SESSION_STORE_ROOT_NEXT, dfd,
	    SESSION_STORE_ROOT_PREV) != 0 || fsync(dfd) != 0))
		err(1, "swm-exchange: the previous root's name");
	root_unmark(dfd);
	(void)close(dfd);
	return (0);
}
