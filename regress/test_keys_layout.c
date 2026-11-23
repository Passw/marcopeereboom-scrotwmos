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
 * test_keys_layout -- one layout for every password reader: the boot
 * stub's keys (the firmware's, US) read in the install's layout; a
 * password refused where a character needs AltGr; each layout one the
 * installer takes (answer.c) with a console map; and that map, kbd's,
 * the stick's console and byol's, typing no character on a plain or
 * Shift key that the table does not refuse or type there too; and each
 * key a password's character is typed on read back to it at the stub.
 * The table is the keymaps' compile (make release holds it to
 * mkkeymap -t).
 */
#include "installer/install.h"
#include "lib/libkeys/keys_layout.h"
#include "tally.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The layout of name, or NULL. */
static const struct keys_layout *
lay(const char *name)
{
	return (keys_layout_find(name, strlen(name)));
}

/* An evdev keycode of the keypad. */
static int
keypad(int k)
{
	return (k == 55 || (k >= 71 && k <= 83) || k == 96 || k == 98 ||
	    k == 117 || k == 121);
}

/*
 * kbd's map m for l (loadkeys -m, plain_map and shift_map): each key
 * below KEYS_LAYOUT_KEYS that types a printable ASCII c other than l's
 * there types one l refuses, so no password holds it.  The keypad is
 * not compared: the boot reads it as the main block's key of its US
 * character, as the firmware gives no other.  -1 when
 * loadkeys does not run; else the keys that break it, said.
 */
static int
kbd_agrees(const struct keys_layout *l, const char *m)
{
	char	 cmd[128], line[512], one[2] = { 0, 0 }, *p;
	FILE	*f;
	int	 map = -1, k = 0, bad = 0, t, c, x;
	unsigned long v;

	(void)snprintf(cmd, sizeof(cmd), "loadkeys -m %s 2>/dev/null", m);
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strstr(line, "plain_map[") != NULL ||
		    strstr(line, "shift_map[") != NULL) {
			map = strstr(line, "shift_map[") != NULL;
			k = 0;
			continue;
		}
		if (strstr(line, "};") != NULL) {
			map = -1;
			continue;
		}
		for (p = line; map >= 0 && (p = strstr(p, "0x")) != NULL;
		    k++) {
			v = strtoul(p, &p, 16);
			t = (int)(v >> 8) & 0xf;
			c = (t == 0 || t == 0xb) ? (int)(v & 0xff) : 0;
			if (k >= KEYS_LAYOUT_KEYS || keypad(k) || c < 0x20 ||
			    c > 0x7e)
				continue;
			x = l->key[map][k];
			one[0] = (char)c;
			if (x != c && keys_layout_typeable(l, one)) {
				tally_detail("%s: key %d %s: %s types %c, "
				    "the table %d", l->name, k, map ?
				    "Shift" : "plain", m, c, x);
				bad++;
			}
		}
	}
	if (pclose(f) != 0 && bad == 0)
		return (-1);
	return (bad);
}

/*
 * Every plain or Shift key of every layout that types a character the
 * check takes types it at the stub too: the firmware gives that key's
 * US character, which the stub reads back to it.  The ones that break
 * it, said.
 */
static int
round_trip(void)
{
	const struct keys_layout	*l, *us = lay("us");
	char				 one[2] = { 0, 0 };
	int				 i, k, lv, c, bad = 0;

	for (i = 0; (l = keys_layout_at(i)) != NULL; i++)
		for (k = 0; k < KEYS_LAYOUT_KEYS; k++)
			for (lv = 0; lv < 2; lv++) {
				c = l->key[lv][k];
				one[0] = (char)c;
				if (keypad(k) || c < 0x20 || c > 0x7e ||
				    !keys_layout_typeable(l, one) ||
				    keys_layout_char(l, us->key[lv][k]) == c)
					continue;
				/* Another key types it: this one the check
				 * cannot tell apart, so it must agree. */
				tally_detail("%s: key %d %s types %c, the stub "
				    "reads %c", l->name, k, lv ? "Shift" :
				    "plain", c, keys_layout_char(l,
				    us->key[lv][k]));
				bad++;
			}
	return (bad);
}

int
main(void)
{
	const struct keys_layout	*de = lay("de"), *fr = lay("fr");
	const struct keys_layout	*l;
	const char			*m;
	int				 i, n, r;

	for (n = 0; keys_layout_at(n) != NULL; n++)
		;
	tally_plan(5 + 2 * n);

	tally_check(de != NULL && fr != NULL && lay("us") != NULL &&
	    lay("xx") == NULL && lay("d") == NULL,
	    "layouts found by name, a prefix not");
	tally_check(de != NULL && keys_layout_char(de, 'y') == 'z' &&
	    keys_layout_char(de, 'z') == 'y' &&
	    keys_layout_char(de, '/') == '-' &&
	    keys_layout_char(NULL, 'y') == 'y',
	    "de: the firmware's US keys read in de; none: as US");
	tally_check(fr != NULL && keys_layout_char(fr, '1') == '&' &&
	    keys_layout_char(fr, '!') == '1' &&
	    keys_layout_char(fr, 'q') == 'a',
	    "fr: digits with Shift, a where US has q");
	tally_check(de != NULL && !keys_layout_typeable(de, "a@b") &&
	    !keys_layout_typeable(de, "{") &&
	    !keys_layout_typeable(de, "<") && !keys_layout_typeable(de, ">") &&
	    keys_layout_typeable(de, "Zy-_!?") &&
	    keys_layout_typeable(lay("us"), "a@b{}"),
	    "de: AltGr's and the ISO key's characters not typeable, the "
	    "rest are");

	tally_check(round_trip() == 0, "every key a password's character is "
	    "typed on, the stub reads as that character");

	for (i = 0; (l = keys_layout_at(i)) != NULL; i++) {
		m = answer_console(l->name);
		tally_check(m != NULL && answer_valid("keyboard", l->name),
		    "%s: a keyboard the installer takes, console map %s",
		    l->name, m != NULL ? m : "none");
		if (m == NULL || (r = kbd_agrees(l, m)) < 0)
			tally_skip_note(1, "%s: loadkeys -m %s did not run",
			    l->name, m != NULL ? m : "?");
		else
			tally_check(r == 0, "%s: %s types nothing on a plain "
			    "or Shift key the table types otherwise", l->name,
			    m);
	}
	return (tally_done());
}
