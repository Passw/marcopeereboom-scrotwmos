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
 * The boot count on the guest's disk; see count.h.  The disk will be
 * the guest's own, so the file is whatever the guest made it: opened
 * without following a link and without blocking on a fifo, taken only
 * when it is a regular file, and its text believed only when it is a
 * number and nothing else.
 */

#include "kernel/count.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define COUNT_OPEN	(O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)

unsigned long
count_read(const char *path)
{
	struct stat	st;
	char		buf[32], *end;
	unsigned long	n;
	ssize_t		nr;
	int		fd;

	fd = open(path, O_RDONLY | COUNT_OPEN);
	if (fd < 0)
		return (0);
	nr = -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
		nr = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (nr <= 0)
		return (0);
	buf[nr] = '\0';
	if (buf[0] < '0' || buf[0] > '9')
		return (0);
	errno = 0;
	n = strtoul(buf, &end, 10);
	if (errno != 0 || end == buf)
		return (0);
	if (*end == '\n')
		end++;
	if (*end != '\0')	/* a second line, or junk: not a count */
		return (0);
	return (n);
}

int
count_write(const char *path, unsigned long n)
{
	struct stat	st;
	char		buf[32];
	const char	*p;
	ssize_t		nw;
	size_t		left;
	int		fd, rv;

	rv = snprintf(buf, sizeof(buf), "%lu\n", n);
	if (rv < 0 || (size_t)rv >= sizeof(buf))
		return (-1);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | COUNT_OPEN, 0644);
	if (fd < 0)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		return (-1);
	}
	p = buf;
	left = (size_t)rv;
	while (left > 0) {
		nw = write(fd, p, left);
		if (nw < 0 && errno == EINTR)
			continue;
		if (nw <= 0) {		/* a target that takes nothing */
			(void)close(fd);
			return (-1);
		}
		p += nw;
		left -= (size_t)nw;
	}
	if (fsync(fd) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (close(fd) == 0 ? 0 : -1);
}
