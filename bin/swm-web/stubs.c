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
 * Backend stubs for web backend.
 *
 * libswm's config.o and keybind.o reference functions that live in
 * the X11 backend (color allocation, keysym resolution, etc.).
 * These stubs satisfy the linker for the web backend.
 */

#include <strings.h>

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"

/* The web backend's key names, both ways. */
static const struct {
	const char	*name;
	uint32_t	 sym;
} web_keys[] = {
	{ "Return",		SWM_XK_Return },
	{ "Tab",		SWM_XK_Tab },
	{ "Delete",		SWM_XK_Delete },
	{ "space",		SWM_XK_space },
	{ "Left",		SWM_XK_Left },
	{ "Up",			SWM_XK_Up },
	{ "Right",		SWM_XK_Right },
	{ "Down",		SWM_XK_Down },
	{ "comma",		SWM_XK_comma },
	{ "period",		SWM_XK_period },
	{ "minus",		SWM_XK_minus },
	{ "equal",		SWM_XK_equal },
	{ "slash",		SWM_XK_slash },
	{ "backslash",		SWM_XK_backslash },
	{ "bracketleft",	SWM_XK_bracketleft },
	{ "bracketright",	SWM_XK_bracketright },
	{ "grave",		SWM_XK_grave },
	{ "F1",			SWM_XK_F1 },
	{ "F2",			SWM_XK_F2 },
	{ "F3",			SWM_XK_F3 },
	{ "F4",			SWM_XK_F4 },
	{ "F5",			SWM_XK_F5 },
	{ "F6",			SWM_XK_F6 },
	{ "F7",			SWM_XK_F7 },
	{ "F8",			SWM_XK_F8 },
	{ "F9",			SWM_XK_F9 },
	{ "F10",		SWM_XK_F10 },
	{ "F11",		SWM_XK_F11 },
	{ "F12",		SWM_XK_F12 },
	{ "KP_Home",		SWM_XK_KP_Home },
	{ "KP_Left",		SWM_XK_KP_Left },
	{ "KP_Up",		SWM_XK_KP_Up },
	{ "KP_Right",		SWM_XK_KP_Right },
	{ "KP_Down",		SWM_XK_KP_Down },
	{ "KP_Prior",		SWM_XK_KP_Prior },
	{ "KP_Next",		SWM_XK_KP_Next },
	{ "KP_End",		SWM_XK_KP_End },
	{ "KP_Begin",		SWM_XK_KP_Begin },
};

/*
 * Keysym resolution for the web backend.
 *
 * Translates X11-style key names ("Return", "j", "F1") to keysym
 * values so parsebinding() works for config-file and runtime keybind
 * customization.  Covers the same names XStringToKeysym() would return
 * for the keysyms used in spectrwm's default bindings.
 */
uint32_t
get_string_keysym(const char *name)
{
	size_t	i;

	if (name == NULL || name[0] == '\0')
		return (SWM_NO_SYMBOL);

	/* Single character: letter or digit. */
	if (name[1] == '\0') {
		char	c = name[0];

		if (c >= 'a' && c <= 'z')
			return ((uint32_t)c);
		if (c >= 'A' && c <= 'Z')
			return ((uint32_t)(c + 32));	/* lowercase */
		if (c >= '0' && c <= '9')
			return ((uint32_t)c);
		return (SWM_NO_SYMBOL);
	}

	/* Named key lookup (case-insensitive). */
	for (i = 0; i < sizeof(web_keys) / sizeof(web_keys[0]); i++) {
		if (strcasecmp(name, web_keys[i].name) == 0)
			return (web_keys[i].sym);
	}

	return (SWM_NO_SYMBOL);
}

/* The inverse, for the chords: a letter or digit, or the table's name. */
int
get_keysym_string(uint32_t ks, char *buf, size_t len)
{
	size_t	i;

	if (len < 2)
		return (-1);
	if ((ks >= 'a' && ks <= 'z') || (ks >= '0' && ks <= '9')) {
		buf[0] = (char)ks;
		buf[1] = '\0';
		return (0);
	}
	for (i = 0; i < sizeof(web_keys) / sizeof(web_keys[0]); i++)
		if (web_keys[i].sym == ks)
			return (strlcpy(buf, web_keys[i].name, len) < len ? 0 :
			    -1);
	buf[0] = '\0';
	return (-1);
}

/* Config option stubs — return success without doing anything. */
int
setconfcolor(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
setconfcolorlist(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
setconfregion(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
swm_started(void)
{
	return (0);	/* the configuration is applied once */
}

int
setautorun(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
setlayout(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
setkeymapping(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
setconfcancelkey(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}

int
setconfsession(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	(void)asop;
	(void)selector;
	(void)value;
	(void)flags;
	(void)emsg;
	return (0);
}
