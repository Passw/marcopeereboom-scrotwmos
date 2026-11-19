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

#include "lib/libsession/vfio_place.h"

#include <stdio.h>
#include <string.h>

/* One address, s's n bytes, into *f: 0, or -1. */
static int
addr_parse(const char *s, size_t n, struct vfio_place *f)
{
	unsigned	seg, bus, dev, fn;
	size_t		i;

	if (n != VFIO_ADDR_LEN - 1)
		return (-1);
	for (i = 0; i < n; i++) {
		if (i == 4 || i == 7) {
			if (s[i] != ':')
				return (-1);
		} else if (i == 10) {
			if (s[i] != '.')
				return (-1);
		} else if (strchr("0123456789abcdef", s[i]) == NULL)
			return (-1);
	}
	memcpy(f->addr, s, n);
	f->addr[n] = '\0';
	if (sscanf(f->addr, "%4x:%2x:%2x.%1x", &seg, &bus, &dev, &fn) != 4 ||
	    dev > 31 || fn > 7)
		return (-1);
	f->seg = (uint16_t)seg;
	f->bus = (uint8_t)bus;
	f->devfn = (uint8_t)(dev << 3 | fn);
	return (0);
}

const char *
vfio_place(const char *list, struct vfio_place *p, int *n)
{
	static char	 many[32];
	const char	*s = list;
	size_t		 len;
	int		 i, j, nslot, low;

	*n = 0;
	for (;;) {
		len = strcspn(s, ",");
		if (*n == VFIO_FN_MAX) {
			(void)snprintf(many, sizeof(many),
			    "more than %d functions", VFIO_FN_MAX);
			return (many);
		}
		if (addr_parse(s, len, &p[*n]) != 0)
			return ("not 0000:bb:dd.f, lower-case hex, a list");
		(*n)++;
		if (s[len] == '\0')
			break;
		s += len + 1;
	}
	for (i = nslot = 0; i < *n; i++) {
		for (j = 0; j < i; j++) {
			if (p[i].seg != p[j].seg || p[i].bus != p[j].bus)
				continue;
			if (p[i].devfn == p[j].devfn)
				return ("a function named twice");
			if (p[i].devfn >> 3 == p[j].devfn >> 3)
				break;
		}
		p[i].slot = j < i ? p[j].slot : (uint8_t)(VFIO_SLOT + nslot++);
	}
	/* Each function less its slot's lowest: every slot has its 0. */
	for (i = 0; i < *n; i++) {
		low = 7;
		for (j = 0; j < *n; j++)
			if (p[j].slot == p[i].slot && (p[j].devfn & 7) < low)
				low = p[j].devfn & 7;
		p[i].fn = (uint8_t)((p[i].devfn & 7) - low);
	}
	return (NULL);
}
