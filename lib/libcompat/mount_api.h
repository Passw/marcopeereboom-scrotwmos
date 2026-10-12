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

#ifndef LIBCOMPAT_MOUNT_API_H
#define LIBCOMPAT_MOUNT_API_H

#include <sys/mount.h>	/* the mount API where libc has it; features.h */

/*
 * The new mount API -- open_tree(2), mount_setattr(2), move_mount(2),
 * fsopen(2), fsconfig(2), fsmount(2), and struct mount_attr with its
 * MOUNT_ATTR_*, OPEN_TREE_*, MOVE_MOUNT_*, FSOPEN_*, FSCONFIG_* and
 * FSMOUNT_* flags.  glibc >= 2.36 has the calls in <sys/mount.h>; older
 * glibc and musl do not, so the dom0's musl build had no prototype for
 * them.  On a libc that lacks them, the kernel's <linux/mount.h> has the
 * struct and the flags, and mount_api.c the calls, by syscall(2).
 * __GLIBC_PREREQ stays nested behind defined(__GLIBC__), as closefrom.h's.
 */
#if defined(__linux__)
#  if defined(__GLIBC__)
#    if !__GLIBC_PREREQ(2, 36)
#      define SWM_NEED_MOUNT_API 1
#    endif
#  else
#    define SWM_NEED_MOUNT_API 1	/* musl: no mount API */
#  endif
#endif

#ifdef SWM_NEED_MOUNT_API
#include <linux/mount.h>
#include <stddef.h>

int	open_tree(int, const char *, unsigned int);
int	mount_setattr(int, const char *, unsigned int, struct mount_attr *,
	    size_t);
int	move_mount(int, const char *, int, const char *, unsigned int);
int	fsopen(const char *, unsigned int);
int	fsconfig(int, unsigned int, const char *, const void *, int);
int	fsmount(int, unsigned int, unsigned int);
#endif

#endif /* LIBCOMPAT_MOUNT_API_H */
