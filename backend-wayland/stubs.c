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
 * Backend config handlers for the Wayland backend.
 *
 * These implement the extern symbols that libswm's configopt[] dispatch
 * table references.  Some are fully functional (keysym resolution,
 * cancel key, autorun, layout, keymapping), others are parse-and-store
 * stubs that will be completed when their dependent subsystems exist
 * (color, region).
 */

#include "wl.h"

#include <ctype.h>
#include <xkbcommon/xkbcommon.h>

extern int			workspace_limit;
extern struct swm_layout	layouts[];

/* --- Cancel key ---------------------------------------------------------- */

uint32_t		cancel_key = 0xff1b;	/* XKB_KEY_Escape */
uint32_t		cancel_keycode = 0;

/* --- PID tracking for autorun -------------------------------------------- */

struct pid_e {
	TAILQ_ENTRY(pid_e)	entry;
	pid_t			pid;
	int			ws;
};
TAILQ_HEAD(pid_list, pid_e);

static struct pid_list	pidlist = TAILQ_HEAD_INITIALIZER(pidlist);

/* --- Keysym resolution --------------------------------------------------- */

/*
 * Keysym resolution for the Wayland backend.
 *
 * Uses xkb_keysym_from_name() which handles all standard X11 keysym
 * names (Return, Tab, F1, j, space, etc.) — the same namespace as
 * XStringToKeysym() but without Xlib.
 */
uint32_t
get_string_keysym(const char *name)
{
	xkb_keysym_t	sym;

	if (name == NULL || name[0] == '\0')
		return (SWM_NO_SYMBOL);

	sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
	if (sym == XKB_KEY_NoSymbol) {
		/* Try case-insensitive as fallback. */
		sym = xkb_keysym_from_name(name,
		    XKB_KEYSYM_CASE_INSENSITIVE);
	}

	if (sym == XKB_KEY_NoSymbol)
		return (SWM_NO_SYMBOL);

	return ((uint32_t)sym);
}

/* --- setconfcancelkey ---------------------------------------------------- */

int
setconfcancelkey(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	uint32_t	ks;
	char		*name, *cp;

	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((cp = name = strdup(value)) == NULL)
		err(1, "setconfcancelkey: strdup");

	cp += strcspn(cp, SWM_CONF_WHITESPACE);
	*cp = '\0';

	if ((ks = get_string_keysym(name)) == SWM_NO_SYMBOL) {
		ALLOCSTR(emsg, "invalid key");
		free(name);
		return (1);
	}
	free(name);

	cancel_key = ks;
	DNPRINTF(SWM_D_KEY, "cancel_key = %u\n", cancel_key);

	return (0);
}

/* --- setautorun ---------------------------------------------------------- */

int
setautorun(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct pid_e		*p;
	int			ws_id, argc = 0, n;
	pid_t			pid;
	char			*ap, *sp, *str;
	char			**argv = NULL;

	(void)selector;
	(void)flags;

	if (getenv("SWM_STARTED") || getenv("SWM_RESTART"))
		return (0);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	n = 0;
	if (sscanf(value, "ws[%d]:%n", &ws_id, &n) != 1 || n == 0 ||
	    value[n] == '\0') {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	value += n;
	if (ws_id > 0)
		ws_id--;
	if (ws_id < -1 || ws_id >= workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
		return (1);
	}

	if ((sp = str = expand_tilde(value)) == NULL)
		err(1, "setautorun: expand_tilde");

	while ((ap = strsep(&sp, " \t")) != NULL) {
		if (*ap == '\0')
			continue;
		DNPRINTF(SWM_D_SPAWN, "arg [%s]\n", ap);
		argc++;
		if ((argv = realloc(argv, argc * sizeof(char *))) == NULL)
			err(1, "setautorun: realloc");
		argv[argc - 1] = ap;
	}

	if (argc == 0) {
		free(argv);
		free(str);
		ALLOCSTR(emsg, "empty command");
		return (1);
	}

	if ((argv = realloc(argv, (argc + 1) * sizeof(char *))) == NULL)
		err(1, "setautorun: realloc");
	argv[argc] = NULL;

	if ((pid = fork()) == 0) {
		/* child */
		setsid();
		execvp(argv[0], argv);
		_exit(1);
	}
	free(argv);
	free(str);

	if (pid > 0) {
		/* parent */
		p = calloc(1, sizeof(*p));
		if (p == NULL)
			return (1);
		TAILQ_INSERT_TAIL(&pidlist, p, entry);
		p->pid = pid;
		p->ws = ws_id;
	}

	return (0);
}

/* --- setlayout ----------------------------------------------------------- */

int
setlayout(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_workspace	*ws;
	int			ws_id, x, mg, ma, si, ar, n;
	int			st = SWM_V_STACK;
	bool			c = false, f = false;

	(void)selector;
	(void)flags;

	if (getenv("SWM_STARTED"))
		return (0);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	n = 0;
	if (sscanf(value, "ws[%d]:%d:%d:%d:%d:%n",
	    &ws_id, &mg, &ma, &si, &ar, &n) != 5 || n == 0 ||
	    value[n] == '\0') {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	value += n;
	ws_id--;
	if (ws_id < 0 || ws_id >= workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
		return (1);
	}

	if (strcasecmp(value, "vertical") == 0)
		st = SWM_V_STACK;
	else if (strcasecmp(value, "vertical_flip") == 0) {
		st = SWM_V_STACK;
		f = true;
	} else if (strcasecmp(value, "vertical_center") == 0) {
		st = SWM_V_STACK;
		c = true;
	} else if (strcasecmp(value, "vertical_center_flip") == 0) {
		st = SWM_V_STACK;
		c = true;
		f = true;
	} else if (strcasecmp(value, "horizontal") == 0)
		st = SWM_H_STACK;
	else if (strcasecmp(value, "horizontal_flip") == 0) {
		st = SWM_H_STACK;
		f = true;
	} else if (strcasecmp(value, "horizontal_center") == 0) {
		st = SWM_H_STACK;
		c = true;
	} else if (strcasecmp(value, "horizontal_center_flip") == 0) {
		st = SWM_H_STACK;
		c = true;
		f = true;
	} else if (strcasecmp(value, "max") == 0 ||
	    strcasecmp(value, "fullscreen") == 0)
		st = SWM_MAX_STACK;
	else if (strcasecmp(value, "floating") == 0)
		st = SWM_FLOATING_STACK;
	else {
		ALLOCSTR(emsg, "invalid layout: %s", value);
		return (1);
	}

	/* Wayland backend: single screen via ctx. */
	ws = get_workspace(ctx->screens, ws_id);
	if (ws == NULL)
		return (0);

	ws->cur_layout = &layouts[st];
	ws->always_raise = (ar != 0);

	if (ws->cur_layout->l_config == NULL ||
	    st == SWM_MAX_STACK)
		return (0);

	ws->cur_layout->l_config(ws, SWM_ARG_ID_STACKINIT);

	/* master grow */
	for (x = 0; x < abs(mg); x++) {
		ws->cur_layout->l_config(ws, mg >= 0 ?
		    SWM_ARG_ID_MASTERGROW : SWM_ARG_ID_MASTERSHRINK);
	}
	/* master add */
	for (x = 0; x < abs(ma); x++) {
		ws->cur_layout->l_config(ws, ma >= 0 ?
		    SWM_ARG_ID_MASTERADD : SWM_ARG_ID_MASTERDEL);
	}
	/* stack inc */
	for (x = 0; x < abs(si); x++) {
		ws->cur_layout->l_config(ws, si >= 0 ?
		    SWM_ARG_ID_STACKINC : SWM_ARG_ID_STACKDEC);
	}
	/* Apply flip */
	if (f)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_FLIPLAYOUT);
	/* Apply center */
	if (c)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_CENTERLAYOUT);

	return (0);
}

/* --- setkeymapping ------------------------------------------------------- */

int
setkeymapping(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	char	*keymapping_file;

	(void)selector;
	(void)flags;

	DNPRINTF(SWM_D_KEY, "enter\n");

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((keymapping_file = expand_tilde(value)) == NULL)
		err(1, "setkeymapping: expand_tilde");

	clear_keybindings();
	/* load new key bindings; if it fails, revert to default bindings */
	if (conf_load(keymapping_file)) {
		ALLOCSTR(emsg, "failed to load '%s'", keymapping_file);
		free(keymapping_file);
		clear_keybindings();
		setup_keybindings();
		return (1);
	}

	free(keymapping_file);

	DNPRINTF(SWM_D_KEY, "leave\n");
	return (0);
}

/* --- Color stubs --------------------------------------------------------- */

/*
 * Color handling is a no-op until bar text rendering and border drawing
 * are implemented.  Parse-and-discard for now to avoid config file errors.
 */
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

/* --- Region stub --------------------------------------------------------- */

/*
 * Manual region configuration is not yet supported on the Wayland backend.
 * Regions are created automatically from wl_output events.
 */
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
