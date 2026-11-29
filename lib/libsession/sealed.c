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

/* sealed.c -- a world's sealed record: see sealed.h. */

#include "lib/libsession/sealed.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
sealed_read(int dirfd, const uint8_t master[KEYS_MASTER_LEN],
    const char *name, uint8_t *pt, size_t len)
{
	uint8_t		 blob[KEYS_BLOB_OVERHEAD + SEALED_PT_MAX + 1], *p;
	struct stat	 st;
	size_t		 plen;
	ssize_t		 r;
	int		 fd, rv = -1;

	if (len > SEALED_PT_MAX)
		return (-1);
	/* O_NONBLOCK: a FIFO planted at the name cannot stall the open. */
	if ((fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC)) < 0)
		return (errno == ENOENT ? 1 : -1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		return (-1);
	}
	r = read(fd, blob, sizeof(blob));
	(void)close(fd);
	if (r > 0 && keys_blob_open(master, name, blob, (size_t)r, &p,
	    &plen) == 0 && plen == len) {
		memcpy(pt, p, len);
		rv = 0;
	}
	explicit_bzero(blob, sizeof(blob));
	return (rv);
}

int
sealed_put(int dirfd, const char *name, const uint8_t *blob, size_t n)
{
	char	tmp[KEYS_BLOB_NAME_LEN + 8];
	int	fd, ok;

	if (snprintf(tmp, sizeof(tmp), "%s.new", name) >= (int)sizeof(tmp))
		return (-1);
	(void)unlinkat(dirfd, tmp, 0);
	if ((fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) == -1)
		return (-1);
	ok = write(fd, blob, n) == (ssize_t)n && fsync(fd) == 0;
	(void)close(fd);
	if (!ok || renameat(dirfd, tmp, dirfd, name) != 0) {
		(void)unlinkat(dirfd, tmp, 0);
		return (-1);
	}
	return (fsync(dirfd) == 0 ? 0 : -1);
}
