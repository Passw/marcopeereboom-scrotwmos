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

#include "kernel/modules.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/*
 * Two jobs that one pointer cannot do at once: end each line, and
 * stop at the end of the buffer.  A newline is replaced by a NUL and
 * the walk continues after it; no newline means the line runs to the
 * buffer's end, and the walk stops there.
 */
int
modules_parse(char *buf, char **path, int max, int *over)
{
	char	*p, *nl;
	int	 n;

	n = 0;
	*over = 0;
	for (p = buf; *p != '\0'; p = nl) {
		nl = strchr(p, '\n');
		if (nl != NULL)
			*nl++ = '\0';
		else
			nl = p + strlen(p);
		if (*p == '\0')
			continue;
		if (n < max)
			path[n++] = p;
		else
			(*over)++;
	}
	return (n);
}

int
modules_seal(int proc)
{
	int	fd, e;

	fd = openat(proc, "sys/kernel/modules_disabled", O_WRONLY |
	    O_CLOEXEC);
	if (fd < 0)
		return (-1);
	if (write(fd, "1\n", 2) != 2) {
		e = errno;
		(void)close(fd);
		errno = e;
		return (-1);
	}
	(void)close(fd);
	return (0);
}
