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
 * O_PATH, and so glibc's non-POSIX set.  Stated here rather than left
 * to the build that happens to include this file: the guest build
 * defines it, the host test that compiles the same source did not,
 * and a reader this careful should not depend on which.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kernel/osrelease.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* More than any os-release is; the rest of a longer file is not read. */
#define OSRELEASE_MAX	65536

static int
id_char(char c)
{
	return ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
	    c == '.' || c == '_' || c == '-');
}

/*
 * What a value may hold: an os-release ID's characters, and the two
 * a locale name adds — an upper-case territory and the @ of a
 * modifier.  Each caller narrows this to its own set afterwards; the
 * point of the shared one is that nothing outside it is copied out
 * of a file the guest wrote.
 */
static int
value_char(char c)
{
	return (id_char(c) || (c >= 'A' && c <= 'Z') || c == '@');
}

int
conf_value(const char *path, const char *key, char *out, size_t len)
{
	static char	 buf[OSRELEASE_MAX];
	struct stat	 st;
	const char	*line, *nl, *end, *v;
	size_t		 got, i, vlen, keylen;
	char		 fdpath[sizeof("/proc/self/fd/") + 20];
	ssize_t		 n;
	int		 fd, pfd;

	if (len == 0 || key == NULL)
		return (-1);
	out[0] = '\0';
	keylen = strlen(key);
	/*
	 * Links are followed: os-release(5) puts the file under /usr/lib
	 * and links /etc to it, and Void does.  A hostile disk could
	 * point the link at a pseudo-file, and root is what opens it.
	 *
	 * So the name is resolved without opening anything: O_PATH
	 * walks it and stops, and no driver's ->open() runs.  That is
	 * the part O_NONBLOCK cannot do — a fifo it saves us from, but
	 * a device it does not, and opening one has consequences before
	 * a single byte is read: a volume that names the guest's own
	 * virtio port here has the host flush its queued bus traffic
	 * into a ring with no reader, and the close discards it.
	 *
	 * fstat on that descriptor then says what the name really was,
	 * and only a regular file is opened for reading.  The
	 * switch_root scopes the read to the guest's own disk and is no
	 * boundary for a PID 1 with capabilities; none is needed — the
	 * VM is the boundary, and nothing read here leaves it but the
	 * checked ID.
	 */
	pfd = open(path, O_PATH | O_CLOEXEC);
	if (pfd < 0)
		return (-1);
	if (fstat(pfd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(pfd);
		return (-1);
	}
	/*
	 * The regular file is opened through its own descriptor, so
	 * the name cannot have become something else in between, and
	 * nothing but a regular file is ever opened for reading.
	 */
	if (snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", pfd) >=
	    (int)sizeof(fdpath)) {
		(void)close(pfd);
		return (-1);
	}
	fd = open(fdpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	(void)close(pfd);
	if (fd < 0)
		return (-1);
	for (got = 0; got < sizeof(buf); got += (size_t)n) {
		n = read(fd, buf + got, sizeof(buf) - got);
		if (n < 0 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n < 0) {		/* a real error, not EOF */
			(void)close(fd);
			return (-1);
		}
		if (n == 0)
			break;
	}
	(void)close(fd);

	/*
	 * The first ID= line decides, whatever it holds.  A file cut at
	 * the cap may end mid-line; that line is not read, since the
	 * rest of it was not.
	 */
	for (line = buf; line < buf + got; line = nl) {
		nl = memchr(line, '\n', (size_t)(buf + got - line));
		if (nl == NULL && got == sizeof(buf))
			return (-1);
		end = nl != NULL ? nl : buf + got;
		nl = nl != NULL ? nl + 1 : buf + got;
		if ((size_t)(end - line) < keylen ||
		    memcmp(line, key, keylen) != 0)
			continue;
		v = line + keylen;
		vlen = (size_t)(end - v);
		if (vlen >= 2 && (v[0] == '"' || v[0] == '\'') &&
		    v[vlen - 1] == v[0]) {
			v++;
			vlen -= 2;
		}
		if (vlen < 1 || vlen >= len)
			return (-1);
		for (i = 0; i < vlen; i++)
			if (!value_char(v[i]))
				return (-1);
		memcpy(out, v, vlen);
		out[vlen] = '\0';
		return (0);
	}
	return (-1);
}

/*
 * The userland's ID, which is one key of that file read under the
 * stricter of the two charsets: an ID is lower case, and a value
 * that is not is not an ID.
 */
int
osrelease_id(const char *path, char *id, size_t len)
{
	char	v[OSRELEASE_ID_MAX + 1];
	size_t	i, vlen;

	if (id == NULL || len == 0)
		return (-1);
	id[0] = '\0';
	if (len > sizeof(v))
		len = sizeof(v);
	/*
	 * Read into a local and narrow it there.  The shared charset is
	 * wider than an ID's, so a value read straight into the
	 * caller's buffer would put characters this function is about
	 * to reject into it — and clearing the first byte afterwards
	 * leaves the rest of them behind.  Nothing outside an ID's
	 * charset is ever copied out.
	 */
	if (conf_value(path, "ID=", v, len) != 0)
		return (-1);
	for (i = 0; v[i] != '\0'; i++)
		if (!id_char(v[i]))
			return (-1);
	vlen = i;
	if (vlen >= len)
		return (-1);
	memcpy(id, v, vlen + 1);
	return (0);
}
