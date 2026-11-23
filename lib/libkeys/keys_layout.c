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

#include "lib/libkeys/keys_layout.h"

#include "lib/libkeys/keys_layout_tab.h"

const struct keys_layout *
keys_layout_at(int i)
{
	return (i >= 0 && i < keys_nlayouts ? &keys_layouts[i] : NULL);
}

const struct keys_layout *
keys_layout_find(const char *name, size_t len)
{
	const char	*n;
	size_t		 i;
	int		 l;

	for (l = 0; l < keys_nlayouts; l++) {
		n = keys_layouts[l].name;
		for (i = 0; i < len && n[i] != '\0' && n[i] == name[i]; i++)
			;
		if (i == len && n[i] == '\0')
			return (&keys_layouts[l]);
	}
	return (NULL);
}

int
keys_layout_char(const struct keys_layout *l, int c)
{
	static const struct keys_layout	*us;
	int				 k, lv;

	if (l == NULL)
		return (c);
	if (us == NULL && (us = keys_layout_find("us", 2)) == NULL)
		return (0);
	for (k = 0; k < KEYS_LAYOUT_KEYS; k++)
		for (lv = 0; lv < 2; lv++)
			if (us->key[lv][k] == c && keys_typeable(c))
				return (keys_typeable(l->key[lv][k]) ?
				    l->key[lv][k] : 0);
	return (0);
}

int
keys_layout_typeable(const struct keys_layout *l, const char *s)
{
	int	u, ok;

	/*
	 * A character is typeable when the stub reads it: some key the
	 * firmware gives as US, read in l, is it.  A key only one layout has
	 * (the ISO key, br's), or AltGr, or a dead key: not.
	 */
	for (; *s != '\0'; s++) {
		ok = 0;
		for (u = 0x20; u <= 0x7e && !ok; u++)
			ok = keys_layout_char(l, u) == (unsigned char)*s;
		if (!ok)
			return (0);
	}
	return (1);
}
