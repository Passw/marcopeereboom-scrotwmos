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
 * sysfs -- reading sysfs: the files the kernel writes one value to, read
 * under a directory a caller names, so a fake tree in a test reads the
 * same.  Reads only.
 */

#ifndef _SYSFS_H_
#define _SYSFS_H_

#include <stddef.h>

/*
 * A sysfs file's first line under dir, its newline cut, into buf (empty
 * when there is none): 0, or -1.
 */
int	sys_line(const char *dir, const char *file, char *buf, size_t len);

/*
 * The value of key in dir/uevent, one KEY=value a line, into buf: 0, or
 * -1 (no file, no such key, or a value longer than len - 1).
 */
int	sys_uevent(const char *dir, const char *key, char *buf, size_t len);

/*
 * The disk of the block device sysroot/name (a /sys/class/block entry):
 * the directory its device sits in, resolved, into out (PATH_MAX).  A
 * partition's is its disk's own directory, so the partitions of one
 * disk have one, and those of two disks two.  0, or -1.
 */
int	sys_disk_of(const char *sysroot, const char *name, char *out);

#endif /* _SYSFS_H_ */
