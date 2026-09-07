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

#include "kernel/osrelease.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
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
	ssize_t		 n;
	int		 fd;

	if (len == 0 || key == NULL)
		return (-1);
	out[0] = '\0';
	keylen = strlen(key);
	/*
	 * Links are followed: os-release(5) puts the file under /usr/lib
	 * and links /etc to it, and Void does.  A hostile disk could
	 * point the link at a pseudo-file, but this runs after the
	 * switch_root into the guest's own disk — the guest is already
	 * confined by the VM boundary, and the ID is charset-checked and
	 * length-capped before it reaches the host log.  The plain-file
	 * check and the never-waiting open only keep out a device or a
	 * fifo.  The switch_root scopes the read to the guest's own disk
	 * and is no boundary for a PID 1 with capabilities; none is
	 * needed — the VM is the boundary, and nothing read here leaves
	 * it but the checked ID.
	 */
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		return (-1);
	}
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
	size_t	i;

	if (len > OSRELEASE_ID_MAX + 1)
		len = OSRELEASE_ID_MAX + 1;
	if (conf_value(path, "ID=", id, len) != 0)
		return (-1);
	for (i = 0; id[i] != '\0'; i++)
		if (!id_char(id[i])) {
			id[0] = '\0';
			return (-1);
		}
	return (0);
}
