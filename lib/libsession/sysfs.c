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

/* Reading sysfs: see sysfs.h. */

#include "lib/libsession/sysfs.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
sys_line(const char *dir, const char *file, char *buf, size_t len)
{
	char	path[PATH_MAX];
	FILE	*fp;

	buf[0] = '\0';
	if (snprintf(path, sizeof(path), "%s/%s", dir, file) >=
	    (int)sizeof(path) || (fp = fopen(path, "re")) == NULL)
		return (-1);
	if (fgets(buf, (int)len, fp) == NULL)
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	(void)fclose(fp);
	return (0);
}

int
sys_uevent(const char *dir, const char *key, char *buf, size_t len)
{
	char	path[PATH_MAX], text[4096], want[64], *p;
	size_t	n;
	ssize_t	r;
	int	fd;

	if (snprintf(path, sizeof(path), "%s/uevent", dir) >=
	    (int)sizeof(path) || snprintf(want, sizeof(want), "\n%s=", key) >=
	    (int)sizeof(want) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	r = read(fd, text + 1, sizeof(text) - 2);
	(void)close(fd);
	if (r <= 0)
		return (-1);
	text[0] = '\n';			/* the first line is a line too */
	text[r + 1] = '\0';
	if ((p = strstr(text, want)) == NULL)
		return (-1);
	p += strlen(want);
	if ((n = strcspn(p, "\n")) >= len)
		return (-1);
	memcpy(buf, p, n);
	buf[n] = '\0';
	return (0);
}

int
sys_disk_of(const char *sysroot, const char *name, char *out)
{
	char	p[PATH_MAX];

	return (snprintf(p, sizeof(p), "%s/%s/..", sysroot, name) <
	    (int)sizeof(p) && realpath(p, out) != NULL ? 0 : -1);
}
