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
 * Backend stubs for unit tests.
 *
 * libswm's config.o and keybind.o reference functions that live in
 * the X11 backend (color allocation, keysym resolution, etc.).
 * These stubs satisfy the linker for test builds.
 */

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"

/* Global context pointer (normally in backend main.c). */
struct swm_ctx	*ctx;

/* Keysym resolution (normally uses XStringToKeysym). */
uint32_t
get_string_keysym(const char *name)
{
	(void)name;
	return (SWM_NO_SYMBOL);
}

/* Config option stubs — all return success without doing anything. */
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
