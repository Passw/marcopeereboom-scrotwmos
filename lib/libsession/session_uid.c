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

#include <sys/types.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

int
session_peers_ok(const char *list)
{
	char		 name[SESSION_USER_MAX + 1], *e;
	const char	*p, *c;
	unsigned long	 u;
	size_t		 n;

	if (list == NULL || *list == '\0' ||
	    strlen(list) >= SESSION_SHARE_PEERS_MAX)
		return (0);
	for (p = list;; p = e + 1) {
		if ((c = strchr(p, ':')) == NULL ||
		    (n = (size_t)(c - p)) > SESSION_USER_MAX)
			return (0);
		memcpy(name, p, n);
		name[n] = '\0';
		if (!session_user_ok(name) || c[1] < '0' || c[1] > '9')
			return (0);
		u = strtoul(c + 1, &e, 10);
		if (session_id_range_check("", "", u, SESSION_UID_FLOOR, NULL,
		    0) != 0 || (*e != ',' && *e != '\0'))
			return (0);
		if (*e == '\0')
			return (1);
	}
}
