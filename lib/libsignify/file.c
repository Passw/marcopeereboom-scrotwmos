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
 * The signify file format: the comment header and the base64 line.
 * verify.c reads the pubkey and the signature with it, libkeys a secret
 * key.
 */

#include <sys/types.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "file.h"

/*
 * A signify file is a comment line then one base64 line -- a pubkey, a
 * detached signature or a secret key runs well under 300 bytes.  Read up
 * to this bound and treat a file that fills it as "not a signify file";
 * the bound is far above any real one, so the read-fills-buffer ambiguity
 * at the very top never touches a genuine file.
 */
#define RAW_MAX		4096

/*
 * Standard base64 (RFC 4648) decode; returns bytes written, or -1.  What
 * it decodes may be a secret key: val, which holds its bits, is wiped.
 */
static int
b64_decode(const char *s, size_t slen, uint8_t *out, size_t outmax)
{
	static const char alpha[] =
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	signed char	rev[256];
	size_t		i, o = 0;
	unsigned int	val = 0;
	int		bits = 0, r = -1;

	memset(rev, -1, sizeof(rev));
	for (i = 0; i < sizeof(alpha) - 1; i++)
		rev[(unsigned char)alpha[i]] = (signed char)i;
	for (i = 0; i < slen; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t')
			continue;
		if (rev[c] < 0)
			goto out;
		/* At most 12 bits are live: no shift past the type. */
		val = ((val << 6) | (unsigned int)rev[c]) & 0xfffU;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (o >= outmax)
				goto out;
			out[o++] = (uint8_t)((val >> bits) & 0xff);
		}
	}
	r = (int)o;
out:
	explicit_bzero(&val, sizeof(val));
	return (r);
}

/*
 * A regular file only: a FIFO or a device would block or never end.  The
 * open does not wait for a FIFO's writer.
 */
int
signify_read(const char *path, uint8_t *out, size_t outmax,
    char *err, size_t errlen)
{
	struct stat	sb;
	int		fd, r;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		snprintf(err, errlen, "%s: cannot open", path);
		return (-1);
	}
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		snprintf(err, errlen, "%s: not a regular file", path);
		(void)close(fd);
		return (-1);
	}
	r = signify_read_fd(fd, path, out, outmax, err, errlen);
	(void)close(fd);
	return (r);
}

/*
 * Read from offset 0, whatever the fd's own offset.  raw, which holds the
 * whole file -- a secret key, maybe -- is wiped.
 */
int
signify_read_fd(int fd, const char *name, uint8_t *out, size_t outmax,
    char *err, size_t errlen)
{
	char		raw[RAW_MAX];
	char		*nl, *body, *end;
	ssize_t		n;
	size_t		got = 0;
	int		r = -1;

	while (got < sizeof(raw) - 1) {
		n = pread(fd, raw + got, sizeof(raw) - 1 - got, (off_t)got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			snprintf(err, errlen, "%s: read error", name);
			goto out;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	if (got == 0 || got >= sizeof(raw) - 1) {
		snprintf(err, errlen, "%s: empty or too large for a signify file",
		    name);
		goto out;
	}
	raw[got] = '\0';

	nl = memchr(raw, '\n', got);
	if (nl == NULL) {
		snprintf(err, errlen, "%s: no base64 line", name);
		goto out;
	}
	body = nl + 1;
	end = memchr(body, '\n', (size_t)(raw + got - body));
	if (end == NULL)
		end = raw + got;
	r = b64_decode(body, (size_t)(end - body), out, outmax);
	if (r < 0)
		snprintf(err, errlen, "%s: malformed base64", name);
out:
	explicit_bzero(raw, sizeof(raw));
	return (r);
}
