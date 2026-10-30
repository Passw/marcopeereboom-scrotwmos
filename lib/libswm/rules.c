/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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
 * Window rules / quirks.
 * Pure logic — no I/O, no platform calls (POSIX regex only).
 */

#include "lib/libswm/swm_internal.h"

struct swm_quirk_list	quirks = TAILQ_HEAD_INITIALIZER(quirks);

/* --- String table for quirk names ---------------------------------------- */

static const char *quirkname[] = {
	"NONE",		/* config string for "no value" */
	"FLOAT",
	"TRANSSZ",
	"ANYWHERE",
	"XTERM_FONTADJ",
	"FULLSCREEN",
	"FOCUSPREV",
	"NOFOCUSONMAP",
	"FOCUSONMAP_SINGLE",
	"OBEYAPPFOCUSREQ",
	"IGNOREPID",
	"IGNORESPAWNWS",
	"NOFOCUSCYCLE",
	"MINIMALBORDER",
	"MAXIMIZE",
	"BELOW",
	"ICONIFY",
	"IGNOREURGENT",
	"NOFOCUSPOINTER",
	"NOTILE",
};

/* --- Window type name table ---------------------------------------------- */

static struct swm_window_type	window_types[] = {
	{"DESKTOP",	SWM_WT_DESKTOP},
	{"DOCK",	SWM_WT_DOCK},
	{"TOOLBAR",	SWM_WT_TOOLBAR},
	{"MENU",	SWM_WT_MENU},
	{"UTILITY",	SWM_WT_UTILITY},
	{"SPLASH",	SWM_WT_SPLASH},
	{"DIALOG",	SWM_WT_DIALOG},
	{"DROPDOWN_MENU", SWM_WT_DROPDOWN_MENU},
	{"POPUP_MENU",	SWM_WT_POPUP_MENU},
	{"TOOLTIP",	SWM_WT_TOOLTIP},
	{"NOTIFICATION", SWM_WT_NOTIFICATION},
	{"COMBO",	SWM_WT_COMBO},
	{"DND",		SWM_WT_DND},
	{"NORMAL",	SWM_WT_NORMAL},
};

/* --- Helpers ------------------------------------------------------------- */

/*
 * Compile a regex wrapped in ^...$ anchors, with REG_EXTENDED | REG_NOSUB.
 * Returns 0 on success, non-zero on error (same as regcomp).
 */
int
regcompopt(regex_t *preg, const char *regex)
{
	int	ret;
	char	*str;

	if (asprintf(&str, "^%s$", regex) == -1)
		err(1, "regcompopt: asprintf");
	ret = regcomp(preg, str, REG_EXTENDED | REG_NOSUB);
	free(str);

	return (ret);
}


/* Remove backslash escapes from selector strings. */
void
unescape_selector(char *str)
{
	char *cp;

	for (cp = str; *str != '\0'; ++str, ++cp) {
		if (*str == '\\' && (*(str + 1) == ':' || *(str + 1) == ']' ||
		    *(str + 1) == '['))
			++str;

		*cp = *str;
	}
	*cp = '\0';
}

/* Parse a window type string ("DIALOG,SPLASH,...") into SWM_WT_* flags. */
static int
parse_window_type(const char *str, uint32_t *flags, char **emsg)
{
	char			*tmp, *cp, *name;
	int			i;

	if (str == NULL || flags == NULL)
		return (1);

	if ((cp = tmp = strdup(str)) == NULL)
		err(1, "parse_window_type: strdup");

	*flags = 0;
	while ((name = strsep(&cp, SWM_CONF_DELIMLIST)) != NULL) {
		name = cleanopt(name);
		if (*name == '\0')
			continue;

		for (i = 0; i < LENGTH(window_types); i++) {
			if (strcasecmp(name, window_types[i].name) == 0) {
				DNPRINTF(SWM_D_CONF, "type: [%s]\n", name);
				*flags |= window_types[i].flag;
				break;
			}
		}
		if (i >= LENGTH(window_types)) {
			ALLOCSTR(emsg, "invalid window type: %s", name);
			DNPRINTF(SWM_D_CONF, "invalid window type: [%s]\n",
			    name);
			free(tmp);
			return (1);
		}
	}

	free(tmp);
	return (0);
}

/* --- Quirk parsing ------------------------------------------------------- */

int
parsequirks(const char *qstr, uint32_t *quirk, int *ws, char **emsg)
{
	char			*str, *cp, *name;
	int			i;

	if (quirk == NULL || qstr == NULL)
		return (1);

	if ((cp = str = strdup(qstr)) == NULL)
		err(1, "parsequirks: strdup");

	*quirk = 0;
	while ((name = strsep(&cp, SWM_Q_DELIM)) != NULL) {
		if (cp)
			cp += (long)strspn(cp, SWM_Q_DELIM);

		if (sscanf(name, "WS[%d]", ws) == 1) {
			if (*ws > 0)
				*ws -= 1;
			if (*ws < -1)
				*ws = -1;
			continue;
		}

		/* When workspace index is unspecified, reset to none. */
		if (strncmp(name, "WS", SWM_QUIRK_LEN) == 0 ||
		    strncmp(name, "WS[]", SWM_QUIRK_LEN) == 0) {
			DNPRINTF(SWM_D_QUIRK, "%s\n", name);
			*ws = -3;
			continue;
		}

		for (i = 0; i < LENGTH(quirkname); i++) {
			if (strncasecmp(name, quirkname[i],
			    SWM_QUIRK_LEN) == 0) {
				DNPRINTF(SWM_D_QUIRK, "%s\n", name);
				if (i == 0) {
					*quirk = 0;
					free(str);
					return (0);
				}
				*quirk |= 1 << (i-1);
				break;
			}
		}
		if (i >= LENGTH(quirkname)) {
			DNPRINTF(SWM_D_QUIRK, "invalid quirk [%s]\n", name);
			ALLOCSTR(emsg, "invalid quirk: %s", name);
			free(str);
			return (1);
		}
	}

	free(str);
	return (0);
}

/* --- Quirk list management ----------------------------------------------- */

void
quirk_insert(const char *class, const char *instance, const char *name,
    uint32_t type, uint8_t mode, uint32_t quirk, int ws)
{
	struct swm_quirk		*qp;
	int			retc, reti, retn;

	DNPRINTF(SWM_D_QUIRK, "class: %s, instance: %s, name: %s, type: %u, "
	    "mode:%u, value: %u, ws: %d\n", class, instance, name, type, mode,
	    quirk, ws);

	if ((qp = malloc(sizeof *qp)) == NULL)
		err(1, "quirk_insert: malloc");

	if ((qp->class = strdup(class)) == NULL)
		err(1, "quirk_insert: strdup");
	if ((qp->instance = strdup(instance)) == NULL)
		err(1, "quirk_insert: strdup");
	if ((qp->name = strdup(name)) == NULL)
		err(1, "quirk_insert: strdup");

	retc = regcompopt(&qp->regex_class, class);
	reti = regcompopt(&qp->regex_instance, instance);
	retn = regcompopt(&qp->regex_name, name);

	if (retc || reti || retn) {
		DNPRINTF(SWM_D_QUIRK, "regex error\n");
		/*
		 * In spectrwm these call add_startup_exception().
		 * That will become an ops callback or error list once
		 * the context is threaded through.
		 */
		if (retc == 0)
			regfree(&qp->regex_class);
		if (reti == 0)
			regfree(&qp->regex_instance);
		if (retn == 0)
			regfree(&qp->regex_name);
		free(qp->class);
		free(qp->instance);
		free(qp->name);
		free(qp);
	} else {
		qp->type = type;
		qp->quirk = quirk;
		qp->mode = mode;
		qp->ws = ws;
		TAILQ_INSERT_TAIL(&quirks, qp, entry);
	}
	DNPRINTF(SWM_D_QUIRK, "leave\n");
}

void
quirk_free(struct swm_quirk *qp)
{
	regfree(&qp->regex_class);
	regfree(&qp->regex_instance);
	regfree(&qp->regex_name);
	free(qp->class);
	free(qp->instance);
	free(qp->name);
	free(qp);
}

void
quirk_remove(struct swm_quirk *qp)
{
	DNPRINTF(SWM_D_QUIRK, "%s:%s [%u]\n", qp->class, qp->name, qp->quirk);

	TAILQ_REMOVE(&quirks, qp, entry);
	quirk_free(qp);

	DNPRINTF(SWM_D_QUIRK, "leave\n");
}

void
clear_quirks(void)
{
	struct swm_quirk		*qp;
#ifndef __clang_analyzer__ /* Suppress false warnings. */
	while ((qp = TAILQ_FIRST(&quirks)) != NULL) {
		quirk_remove(qp);
	}
#endif
}

void
quirk_replace(struct swm_quirk *qp, const char *class, const char *instance,
    const char *name, uint32_t type, uint8_t mode, uint32_t quirk, int ws)
{
	DNPRINTF(SWM_D_QUIRK, "%s:%s:%s:%u %u [%u], ws: %d\n", qp->class,
	    qp->instance, qp->name, qp->type, qp->mode, qp->quirk, qp->ws);

	quirk_remove(qp);
	quirk_insert(class, instance, name, type, mode, quirk, ws);

	DNPRINTF(SWM_D_QUIRK, "leave\n");
}

void
setquirk(const char *class, const char *instance, const char *name,
    uint32_t type, uint8_t mode, uint32_t quirk, int ws)
{
	struct swm_quirk		*qp;

	DNPRINTF(SWM_D_QUIRK, "%s:%s:%s:%u %u [%u] ws: %d\n", class, instance,
	    name, type, mode, quirk, ws);

#ifndef __clang_analyzer__ /* Suppress false warnings. */
	/* Remove/replace existing quirk. */
	TAILQ_FOREACH(qp, &quirks, entry) {
		if (strcmp(qp->class, class) == 0 &&
		    strcmp(qp->instance, instance) == 0 &&
		    strcmp(qp->name, name) == 0 &&
		    qp->type == type) {
			if (quirk == 0 && ws == -2)
				quirk_remove(qp);
			else
				quirk_replace(qp, class, instance, name, type,
				    mode, quirk, ws);
			goto out;
		}
	}
#endif

	/* Only insert if quirk is not NONE or forced ws is set. */
	if (quirk || ws != -2)
		quirk_insert(class, instance, name, type, mode, quirk, ws);
out:
	DNPRINTF(SWM_D_QUIRK, "leave\n");
}

/* --- Config interface ---------------------------------------------------- */

int
setconfquirk(uint8_t asop, const char *selector, const char *value, int flags,
    char **emsg)
{
	char			*str, *cp, *class;
	char			*instance = NULL, *name = NULL, *type = NULL;
	int			retval, count = 0, ws = -2;
	uint32_t		qrks, wintype = 0;

	/* Suppress warning. */
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC | SWM_ASOP_ADD | SWM_ASOP_SUBTRACT,
	    emsg))
		return (1);

	if (selector == NULL || strlen(selector) == 0)
		return (0);

	if ((str = strdup(selector)) == NULL)
		err(1, "setconfquirk: strdup");

	/* Find non-escaped colon. */
	class = cp = str;
	if (*cp == ':') {
		*cp = '\0';
		++count;
	}

	for (++cp; *cp != '\0'; ++cp) {
		if (*cp == ':' && *(cp - 1) != '\\') {
			*cp = '\0';
			++count;
		}
	}

	/* Class */
	unescape_selector(class);

	/* Instance */
	if (count) {
		instance = class + strlen(class) + 1;
		unescape_selector(instance);
	} else {
		instance = (char *)".*";  /* default; never modified */
	}

	/* Name */
	if (count > 1) {
		name = instance + strlen(instance) + 1;
		unescape_selector(name);
	} else {
		name = (char *)".*";  /* default; never modified */
	}

	/* Type */
	if (count > 2) {
		type = name + strlen(name) + 1;
		unescape_selector(type);
		if (parse_window_type(type, &wintype, emsg)) {
			free(str);
			return (1);
		}
	}

	DNPRINTF(SWM_D_CONF, "class: %s, instance: %s, name: %s, type: %u\n",
	    class, instance, name, wintype);

	if ((retval = parsequirks(value, &qrks, &ws, emsg)) == 0)
		setquirk(class, instance, name, wintype, asop, qrks, ws);

	free(str);
	return (retval);
}

/* --- Default quirks ------------------------------------------------------ */

void
setup_quirks(void)
{
	setquirk(".*", ".*", ".*", SWM_WT_SPLASH | SWM_WT_DIALOG,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT, -2);
	setquirk(".*", ".*", ".*", SWM_WT_TOOLBAR | SWM_WT_UTILITY,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE, -2);
	setquirk(".*", ".*", ".*", SWM_WT_NOTIFICATION,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE |
	    SWM_Q_MINIMALBORDER | SWM_Q_NOFOCUSONMAP, -2);
	setquirk("MPlayer", "xv", ".*", 0, SWM_ASOP_BASIC,
	    SWM_Q_FLOAT | SWM_Q_FULLSCREEN | SWM_Q_FOCUSPREV, -2);
	setquirk("OpenOffice.org 3.2", "VCLSalFrame", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT, -2);
	setquirk("Firefox-bin", "firefox-bin", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_TRANSSZ, -2);
	setquirk("Firefox", "Dialog", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT, -2);
	setquirk("Gimp", "gimp", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE, -2);
	setquirk("XTerm", "xterm", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_XTERM_FONTADJ, -2);
	setquirk("xine", "Xine Window", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE, -2);
	setquirk("Xitk", "Xitk Combo", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE, -2);
	setquirk("xine", "xine Panel", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE, -2);
	setquirk("Xitk", "Xine Window", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_ANYWHERE, -2);
	setquirk("xine", "xine Video Fullscreen Window", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FULLSCREEN | SWM_Q_FLOAT, -2);
	setquirk("pcb", "pcb", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT, -2);
	setquirk("SDL_App", "SDL_App", ".*", 0,
	    SWM_ASOP_BASIC, SWM_Q_FLOAT | SWM_Q_FULLSCREEN, -2);
}

/*
 * win->quirks from the configured list, by class/instance/name/type;
 * whoever owns the window's names fills win->class_name/instance_name/
 * win_name and calls this on manage and again on a reload.  Returns the
 * workspace the matching quirks force, -2 for none (spectrwm's rule: a
 * subtract of the one forced takes it back, -3 takes any back).
 */
int
win_match_quirks(struct swm_win *win)
{
	extern int		workspace_limit;
	struct swm_quirk	*qp;
	const char		*class, *instance, *name;
	int			force_ws = -2;

	class = win->class_name ? win->class_name : "";
	instance = win->instance_name ? win->instance_name : "";
	name = win->win_name ? win->win_name : "";

	win->quirks = 0;
	TAILQ_FOREACH(qp, &quirks, entry) {
		if (regexec(&qp->regex_class, class, 0, NULL, 0) != 0 ||
		    regexec(&qp->regex_instance, instance, 0, NULL, 0) != 0 ||
		    regexec(&qp->regex_name, name, 0, NULL, 0) != 0 ||
		    (qp->type != 0 && !(win->type & qp->type)))
			continue;
		DNPRINTF(SWM_D_CLASS, "matched quirk: %s:%s:%s:%u mode: %u, "
		    "mask: %#x, ws: %d\n", qp->class, qp->instance, qp->name,
		    qp->type, qp->mode, qp->quirk, qp->ws);
		switch (qp->mode) {
		case SWM_ASOP_ADD:
			win->quirks |= qp->quirk;
			break;
		case SWM_ASOP_SUBTRACT:
			win->quirks &= ~qp->quirk;
			break;
		case SWM_ASOP_BASIC:
		default:
			win->quirks = qp->quirk;
			break;
		}

		if (qp->ws == -2)
			continue;
		if (qp->ws >= -1 && qp->ws < workspace_limit) {
			if (qp->mode == SWM_ASOP_SUBTRACT) {
				if (qp->ws == force_ws)
					force_ws = -2;
			} else
				force_ws = qp->ws;
		} else if (qp->ws == -3)
			force_ws = -2;
	}

	return (force_ws);
}

/* flags with what win's quirks say a managed window is. */
uint32_t
win_quirk_flags(const struct swm_win *win, uint32_t flags)
{
	if (win->quirks & SWM_Q_FLOAT)
		flags |= SWM_F_ABOVE;
	if (win->quirks & SWM_Q_ANYWHERE)
		flags |= SWM_F_MANUAL;
	if (win->quirks & SWM_Q_BELOW)
		flags |= SWM_F_BELOW;
	if (win->quirks & SWM_Q_MAXIMIZE)
		flags |= SWM_F_MAXIMIZED;
	return (flags);
}

/* Both, on a window managed with its flags as they are. */
int
win_apply_quirks(struct swm_win *win)
{
	int	force_ws;

	force_ws = win_match_quirks(win);
	win->ewmh_flags = win_quirk_flags(win, win->ewmh_flags);
	return (force_ws);
}

/*
 * Should this window receive focus when it maps?  Consults
 * SWM_Q_NOFOCUSONMAP and SWM_Q_FOCUSONMAP_SINGLE — the latter only
 * focuses the first window of its class on the workspace (mirrors
 * spectrwm's map focus logic).  A window that maps on a workspace
 * other than the focused region's takes no focus: the user is
 * elsewhere, on another screen or another workspace, and keeps the
 * keyboard there.
 */
bool
win_focus_on_map(struct swm_win *win)
{
	struct swm_win	*w;

	if (win->quirks & SWM_Q_NOFOCUSONMAP)
		return (false);

	if (win->s != NULL && win->s->r_focus != NULL &&
	    win->s->r_focus->ws != win->ws)
		return (false);

	if (win->quirks & SWM_Q_FOCUSONMAP_SINGLE && win->ws != NULL) {
		TAILQ_FOREACH(w, &win->ws->winlist, entry) {
			if (w == win || !w->mapped)
				continue;
			if (w->class_name != NULL &&
			    win->class_name != NULL &&
			    strcmp(w->class_name, win->class_name) == 0)
				return (false);
		}
	}

	return (true);
}
