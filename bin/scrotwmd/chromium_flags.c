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
 * The root's Chromium flags' shape; the profile's stale lock
 * (chromium_flags.h).
 */

#include "bin/scrotwmd/chromium_flags.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static int
in(const char *set, char c)
{
	return (c != '\0' && strchr(set, c) != NULL);
}

int
chromium_flags_ok(const char *line)
{
	static const char	name[] =
	    "abcdefghijklmnopqrstuvwxyz0123456789-";
	static const char	value[] = "0123456789.";
	const char		*p = line;

	if (strlen(line) == 0 || strlen(line) > CHROMIUM_FLAGS_MAX)
		return (0);
	for (;;) {
		/* "--", then a name of one or more. */
		if (p[0] != '-' || p[1] != '-' || !in(name, p[2]))
			return (0);
		for (p += 2; in(name, *p); p++)
			;
		/* Optionally "=" and a value of one or more. */
		if (*p == '=') {
			if (!in(value, *++p))
				return (0);
			while (in(value, *p))
				p++;
		}
		if (*p == '\0')
			return (1);
		/* One space between words, and a word after it. */
		if (*p++ != ' ')
			return (0);
	}
}

int
chromium_unlock(int homefd)
{
	static const char	*profile[] = {
	    "chromium", "google-chrome" };
	static const char	*single[] = {
	    "SingletonLock", "SingletonCookie", "SingletonSocket" };
	size_t			 i, j;
	int			 cfd, pfd, n = 0;

	cfd = openat(homefd, ".config", O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC);
	if (cfd < 0)
		return (0);
	for (i = 0; i < sizeof(profile) / sizeof(profile[0]); i++) {
		pfd = openat(cfd, profile[i], O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC);
		if (pfd < 0)
			continue;
		for (j = 0; j < sizeof(single) / sizeof(single[0]); j++)
			if (unlinkat(pfd, single[j], 0) == 0)
				n++;
		(void)close(pfd);
	}
	(void)close(cfd);
	return (n);
}
