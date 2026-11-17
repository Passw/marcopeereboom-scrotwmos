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

#ifndef SWM_BENEATH_H
#define SWM_BENEATH_H

#include <sys/types.h>

#include <dirent.h>

#include <stdint.h>

/*
 * rel opened beneath dirfd by openat2, the rule every open of a name
 * nobody vouches for keeps: no symlink and no magic link anywhere in it,
 * never above dirfd.  resolve adds to the rule (RESOLVE_NO_XDEV), mode is
 * for O_CREAT, and O_CLOEXEC is always set.  The fd, or -1 with errno
 * set.
 */
int	openat_beneath(int dirfd, const char *rel, int flags, mode_t mode,
	    uint64_t resolve);

/*
 * mkdir -p of path under dirfd -- from "/" when it is absolute -- each
 * directory made with mode: no component is reached through a link,
 * and none goes up.  0, or -1 with errno: ELOOP a link where a
 * directory is wanted, ENOTDIR a file there, EINVAL ".." or no path.
 */
int	mkdir_beneath(int dirfd, const char *path, mode_t mode);
/*
 * The directory dirfd as a stream of its own, from its start, for one
 * listing; closedir ends it, and dirfd stays the caller's at its
 * offset.  NULL with errno.
 */
DIR	*opendir_at(int dirfd);

/*
 * name in dirfd gone, and when it is a directory all beneath it: each
 * directory opened by its parent's fd, O_NOFOLLOW, each name removed
 * by unlinkat, so a link anywhere in it is removed, never followed,
 * whoever swaps one in.  0, or -1 with errno; what could go is gone.
 */
int	remove_beneath(int dirfd, const char *name);

/* shift_beneath's ranges: n ids each, uids uf to ut, gids gf to gt. */
struct shift {
	unsigned long	uf, ut, gf, gt, n;
};

/*
 * name in dirfd and all beneath it, each owner moved from [uf, uf + n)
 * to [ut, ut + n) and each group from [gf, gf + n) to [gt, gt + n): a
 * link anywhere in it chowned, never followed; each directory opened by
 * its parent's fd, O_NOFOLLOW; a file's setuid and setgid bits as they
 * were; each POSIX ACL's named ids moved too.  An id outside its from
 * range stops it, ERANGE: what is there is not that range's.  The tree
 * must hold still (no process of the range's running).  0, or -1 with
 * errno; what was moved stays moved.
 */
int	shift_beneath(int dirfd, const char *name, const struct shift *r);

#endif /* SWM_BENEATH_H */
