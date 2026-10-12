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

#include "lib/libcompat/mount_api.h"

#ifdef SWM_NEED_MOUNT_API

#include <sys/syscall.h>
#include <unistd.h>

/* The mount API by syscall(2), on a libc without it (mount_api.h). */
int
open_tree(int dfd, const char *path, unsigned int flags)
{
	return ((int)syscall(SYS_open_tree, dfd, path, flags));
}

int
mount_setattr(int dfd, const char *path, unsigned int flags,
    struct mount_attr *attr, size_t size)
{
	return ((int)syscall(SYS_mount_setattr, dfd, path, flags, attr, size));
}

int
move_mount(int from_dfd, const char *from, int to_dfd, const char *to,
    unsigned int flags)
{
	return ((int)syscall(SYS_move_mount, from_dfd, from, to_dfd, to,
	    flags));
}

int
fsopen(const char *fsname, unsigned int flags)
{
	return ((int)syscall(SYS_fsopen, fsname, flags));
}

int
fsconfig(int fd, unsigned int cmd, const char *key, const void *value,
    int aux)
{
	return ((int)syscall(SYS_fsconfig, fd, cmd, key, value, aux));
}

int
fsmount(int fd, unsigned int flags, unsigned int attr_flags)
{
	return ((int)syscall(SYS_fsmount, fd, flags, attr_flags));
}

#endif /* SWM_NEED_MOUNT_API */
