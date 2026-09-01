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

#include "kernel/fb_cmdline.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
fb_cmdline_parse(const char *line, uint64_t *base, uint64_t *size)
{
	const char	*buf = line, *p;
	char		*end;
	unsigned long	 kib, addr;

	if (line == NULL)
		return (-1);

	/*
	 * A parameter, not a substring.  strstr alone would accept
	 * "notswm_fb=" and "init=/bin/shswm_fb=" — the token has to
	 * begin the line or follow a space to be the token we mean.
	 */
	for (p = buf;; p++) {
		p = strstr(p, "swm_fb=");
		if (p == NULL)
			return (-1);
		if (p == buf || p[-1] == ' ')
			break;
	}
	p += strlen("swm_fb=");

	errno = 0;
	kib = strtoul(p, &end, 10);
	if (errno != 0 || end == p || *end != 'K' || kib == 0)
		return (-1);
	/*
	 * Bound before multiplying, not after.  kib is whatever the
	 * line said, and kib * 1024 wraps silently for values a line
	 * can trivially contain.  A window larger than this is not a
	 * window, it is a mistake or an attack.
	 */
	if (kib > FB_MAX_KIB)
		return (-1);
	if (end[1] != '@' || end[2] != '0' || end[3] != 'x')
		return (-1);

	p = end + 4;
	errno = 0;
	addr = strtoul(p, &end, 16);
	if (errno != 0 || end == p || addr == 0)
		return (-1);
	/* mmap of an unaligned offset fails; say why here instead. */
	if (addr % (unsigned long)getpagesize() != 0)
		return (-1);
	/* One token: anything but a separator after it is a malformed line. */
	if (*end != '\0' && *end != ' ' && *end != '\n')
		return (-1);

	*base = (uint64_t)addr;
	*size = (uint64_t)kib * 1024;
	return (0);
}
