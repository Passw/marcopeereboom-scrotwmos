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

#include "lib/libsession/session_uid.h"

#include <stdint.h>
#include <string.h>

uid_t
session_uid(const char *name)
{
	const unsigned char	*p;
	uint32_t		 h = 2166136261U;	/* FNV-1a offset basis */

	for (p = (const unsigned char *)name; *p != '\0'; p++) {
		h ^= *p;
		h *= 16777619U;				/* FNV prime */
	}
	return ((uid_t)(SESSION_UID_BASE + h % SESSION_UID_RANGE));
}

int
session_user_ok(const char *name)
{
	size_t	i, n;

	if (name == NULL)
		return (0);
	n = strlen(name);
	if (n == 0 || n > SESSION_USER_MAX)
		return (0);
	if (name[0] == '-' || name[0] == '.')
		return (0);
	for (i = 0; i < n; i++) {
		unsigned char	c = (unsigned char)name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
			return (0);
	}
	return (1);
}
