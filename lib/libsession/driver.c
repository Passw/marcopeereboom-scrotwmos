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
 * driver.c — session driver registry.
 */

#include "lib/libsession/driver.h"

#include <stddef.h>
#include <string.h>
#include <strings.h>

static const struct session_driver *drivers[] = {
	&session_driver_none,
	&session_driver_container,
	&session_driver_privsep,
};

#define NDRIVERS	(sizeof(drivers) / sizeof(drivers[0]))

const struct session_driver *
session_driver_lookup(const char *name)
{
	size_t	i;

	if (name == NULL)
		return (NULL);

	for (i = 0; i < NDRIVERS; i++) {
		if (strcasecmp(drivers[i]->name, name) == 0)
			return (drivers[i]);
	}

	return (NULL);
}
