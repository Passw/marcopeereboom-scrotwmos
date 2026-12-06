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
 * Configuration parser — dispatch table, value handlers, spawn management.
 *
 * conf_load() and scan_config() are pure POSIX file I/O that any backend
 * can call.
 *
 * setconfcolor/setconfcolorlist (color allocation), setconfregion (region
 * creation) and setconfsession remain in the backend — they are
 * referenced here via extern so the dispatch table compiles.
 */

#include <stdarg.h>

#include "lib/libswm/swm_internal.h"
#include "lib/libswm/conflex.h"

#include <ctype.h>	/* isspace */
#include <strings.h>	/* strcasecmp, strncasecmp */
#include <math.h>	/* isnan, strtof */
#include <errno.h>	/* errno */
#include <limits.h>	/* INT_MIN, INT_MAX */
#include <pwd.h>	/* getpwnam, getpwuid */
#include <sys/stat.h>	/* stat */
#include <unistd.h>	/* getuid, setsid, execvp */
#include <err.h>
#include <fcntl.h>	/* open */
#include <paths.h>	/* _PATH_DEVNULL */
#include <signal.h>	/* SIGPIPE */

/*
 * conf_atoi: safe integer parsing for config values.
 * Returns the parsed value, or dflt if the string is not a valid integer.
 */
static int
conf_atoi(const char *s, int dflt)
{
	long	 val;
	char	*ep;

	if (s == NULL || *s == '\0')
		return (dflt);

	errno = 0;
	val = strtol(s, &ep, 10);
	if (s == ep || *ep != '\0' || errno == ERANGE)
		return (dflt);
	if (val > INT_MAX || val < INT_MIN)
		return (dflt);

	return ((int)val);
}

/* Backend-provided layout functions. */
extern void			plain_stacker(struct swm_workspace *);
extern void			fancy_stacker(struct swm_workspace *);

/*
 * Backend-provided config handlers.  Prototypes now in swm_internal.h
 * so both callers and implementors see them.
 */

/* --- Spawn infrastructure ------------------------------------------------ */

struct spawn_list	spawns = TAILQ_HEAD_INITIALIZER(spawns);
unsigned int		spawn_flags;
char			**spawn_env;	/* wayland_setenv's lines */
int			nspawn_env;

char *
argsep(char **sp) {
	char			*arg, *cp, *next;
	bool			 single_quoted = false, double_quoted = false;

	if (*sp == NULL)
		return (NULL);

	/* Eat and move characters until end of argument is found. */
	for (arg = next = cp = *sp; *cp != '\0'; ++cp) {
		if (!double_quoted && *cp == '\'') {
			/* Eat single-quote. */
			single_quoted = !single_quoted;
		} else if (!single_quoted && *cp == '"') {
			/* Eat double-quote. */
			double_quoted = !double_quoted;
		} else if (!single_quoted && *cp == '\\' && *(cp + 1) == '"') {
			/* Eat backslash; copy escaped character to arg. */
			*next++ = *(++cp);
		} else if (!single_quoted && !double_quoted && *cp == '\\' &&
		    (*(cp + 1) == '\'' || *(cp + 1) == ' ')) {
			/* Eat backslash; move escaped character. */
			*next++ = *(++cp);
		} else if (!single_quoted && !double_quoted &&
		    (*cp == ' ' || *cp == '\t')) {
			/* Terminate argument. */
			*next++ = '\0';
			/* Point sp to beginning of next argument. */
			*sp = ++cp;
			break;
		} else {
			/* Move regular character. */
			*next++ = *cp;
		}
	}

	/* Terminate argument if end of string. */
	if (*cp == '\0') {
		*next = '\0';
		*sp = NULL;
	}

	return (arg);
}

char *
expand_tilde(const char *str)
{
	struct passwd		*ppwd;
	const char		*p, *s = str;
	char			*user, *result = NULL;

	if (s == NULL)
		errx(1, "expand_tilde: NULL string.");

	if (*s == '~') {
		p = ++s;
		while (*p != '\0' && *p != '/')
			p++;

		if (p - s > 0) {
			/* Assume tilde-prefix is a user. */
			if ((user = strndup(s, p - s)) == NULL)
				err(1, "expand_tilde: strndup");
			s = p;

			ppwd = getpwnam(user);
			free(user);
		} else
			ppwd = getpwuid(getuid());

		if (ppwd && asprintf(&result, "%s%s", ppwd->pw_dir, s) == -1)
			err(1, "expand_tilde: asprintf");
	}

	if (result == NULL) {
		if ((result = strdup(str)) == NULL)
			err(1, "expand_tilde: strdup");
	}

	return (result);
}

char *
unescape_value(const char *value)
{
	const char		*vp;
	char			*result, *rp;
	bool			 single_quoted = false, double_quoted = false;

	if (value == NULL)
		return (NULL);

	result = malloc(strlen(value) + 1);
	if (result == NULL)
		err(1, "unescape_value: malloc");

	for (rp = result, vp = value; *vp != '\0'; ++vp) {
		if (*vp == '\'' && !double_quoted)
			single_quoted = !single_quoted;
		else if (*vp == '\"' && !single_quoted)
			double_quoted = !double_quoted;
		else if (*vp == '\\' && ((single_quoted && *(vp + 1) == '\'') ||
		    (double_quoted && *(vp + 1) == '\"') ||
		    (!single_quoted && !double_quoted && *(vp + 1) != '\0')))
			*rp++ = *(++vp);
		else
			*rp++ = *vp;
	}

	/* Ensure result is terminated. */
	*rp = '\0';

	return (result);
}

char *
cleanopt(char *str)
{
	char	*p;

	/* Trim leading/trailing whitespace. */
	str += strspn(str, SWM_CONF_WHITESPACE);
	p = str + strlen(str) - 1;
	while (p > str && strchr(SWM_CONF_WHITESPACE, *p))
		*p-- = '\0';

	return (str);
}

void
spawn_insert(const char *name, const char *args, unsigned int flags)
{
	struct spawn_prog	*sp;
	char			*arg, *cp, *ptr;

	DNPRINTF(SWM_D_SPAWN, "%s[%s]\n", name, args);

	if (args == NULL || *args == '\0')
		return;

	if ((sp = calloc(1, sizeof *sp)) == NULL)
		err(1, "spawn_insert: calloc");
	if ((sp->name = strdup(name)) == NULL)
		err(1, "spawn_insert: strdup");

	/* Convert the arguments to an argument list. */
	if ((ptr = cp = strdup(args)) == NULL)
		err(1, "spawn_insert: strdup");
	while ((arg = argsep(&ptr)) != NULL) {
		/* Null argument; skip it. */
		if (*arg == '\0')
			continue;

		sp->argc++;
		if ((sp->argv = realloc(sp->argv, (sp->argc + 1) *
		    sizeof *sp->argv)) == NULL)
			err(1, "spawn_insert: realloc");
		if ((sp->argv[sp->argc - 1] = strdup(arg)) == NULL)
			err(1, "spawn_insert: strdup");
		sp->argv[sp->argc] = NULL;	/* execvp sentinel */
	}
	free(cp);

	sp->flags = flags;

	if (sp->argv != NULL) {
		DNPRINTF(SWM_D_SPAWN, "arg %d: [%s]\n", sp->argc,
		    sp->argv[sp->argc-1]);
	}

	TAILQ_INSERT_TAIL(&spawns, sp, entry);
	DNPRINTF(SWM_D_SPAWN, "leave\n");
}

void
spawn_remove(struct spawn_prog *sp)
{
	int			 i;

	DNPRINTF(SWM_D_SPAWN, "name: %s\n", sp->name);

	TAILQ_REMOVE(&spawns, sp, entry);
	for (i = 0; i < sp->argc; i++)
		free(sp->argv[i]);
	free(sp->argv);
	free(sp->name);
	free(sp);

	DNPRINTF(SWM_D_SPAWN, "leave\n");
}

/*
 * What a program is spawned with: its own flags, its stdin and stdout
 * closed, and the workspace told unless they say nospawnws.
 */
unsigned int
spawn_child_flags(unsigned int flags)
{
	flags |= SWM_SPAWN_CLOSE_FD;
	if (!(flags & SWM_SPAWN_NOSPAWNWS))
		flags |= SWM_SPAWN_WS;
	return (flags);
}

/*
 * The spawned child's end, after its environment: a session of its own,
 * stdin and stdout on /dev/null when SWM_SPAWN_CLOSE_FD says (no app
 * talks to the baraction script; stderr stays, for errors), SIGPIPE back
 * to default, argv run.  Never returns.
 */
void
spawn_exec(char **argv, unsigned int flags)
{
	int	fd;

	if (setsid() == -1) {
		warn("spawn: setsid");
		_exit(1);
	}
	if (flags & SWM_SPAWN_CLOSE_FD) {
		if ((fd = open(_PATH_DEVNULL, O_RDWR, 0)) == -1) {
			warn("spawn: open");
			_exit(1);
		}
		dup2(fd, STDIN_FILENO);
		dup2(fd, STDOUT_FILENO);
		if (fd > 2)
			close(fd);
	}
	if (signal(SIGPIPE, SIG_DFL) == SIG_ERR) {
		warn("could not reset SIGPIPE");
		_exit(1);
	}
	execvp(argv[0], argv);
	warn("spawn: execvp %s", argv[0]);
	_exit(1);
}

void
clear_spawns(void)
{
	struct spawn_prog	*sp;
#ifndef __clang_analyzer__ /* Suppress false warnings. */
	while ((sp = TAILQ_FIRST(&spawns)) != NULL) {
		spawn_remove(sp);
	}
#endif
}

struct spawn_prog *
spawn_find(const char *name)
{
	struct spawn_prog	*sp;

	TAILQ_FOREACH(sp, &spawns, entry)
		if (strcasecmp(sp->name, name) == 0)
			return (sp);

	return (NULL);
}

/* The $variables of a spawn's arguments that name a color slot. */
static const struct {
	const char	*name;
	int		 slot;
} spawn_colors[] = {
	{ "$bar_border",			SWM_S_COLOR_BAR_BORDER },
	{ "$bar_color",				SWM_S_COLOR_BAR },
	{ "$bar_color_selected",		SWM_S_COLOR_BAR_SELECTED },
	{ "$bar_font_color",			SWM_S_COLOR_BAR_FONT },
	{ "$bar_font_color_selected",		SWM_S_COLOR_BAR_FONT_SELECTED },
	{ "$color_focus",			SWM_S_COLOR_FOCUS },
	{ "$color_focus_free",			SWM_S_COLOR_FOCUS_FREE },
	{ "$color_focus_maximized",		SWM_S_COLOR_FOCUS_MAXIMIZED },
	{ "$color_focus_maximized_free",
	    SWM_S_COLOR_FOCUS_MAXIMIZED_FREE },
	{ "$color_unfocus",			SWM_S_COLOR_UNFOCUS },
	{ "$color_unfocus_free",		SWM_S_COLOR_UNFOCUS_FREE },
	{ "$color_unfocus_maximized",		SWM_S_COLOR_UNFOCUS_MAXIMIZED },
	{ "$color_unfocus_maximized_free",
	    SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE },
	{ "$color_urgent",			SWM_S_COLOR_URGENT },
	{ "$color_urgent_free",			SWM_S_COLOR_URGENT_FREE },
	{ "$color_urgent_maximized",		SWM_S_COLOR_URGENT_MAXIMIZED },
	{ "$color_urgent_maximized_free",
	    SWM_S_COLOR_URGENT_MAXIMIZED_FREE },
};

/*
 * prog's arguments for a spawn on region r, their $variables filled in:
 * a color slot as the backend's menu program takes it (spawn_color),
 * the bar's font the same way (spawn_font), the region's and the workspace's number, the focused
 * window's place as grim -g takes it (the region's with none focused),
 * and -b when the bar is at the bottom.  Returns argc; the caller frees
 * the strings and the array.
 */
int
spawn_expand(struct swm_region *r, struct spawn_prog *prog, char ***ret_args)
{
	struct swm_geometry	g;
	char			**args, *ap, *s;
	size_t			k;
	int			i, c;

	if ((args = calloc(prog->argc + 1, sizeof(*args))) == NULL)
		err(1, "spawn_expand: calloc");

	for (i = c = 0; i < prog->argc; i++) {
		ap = prog->argv[i];
		for (k = 0; k < sizeof(spawn_colors) / sizeof(spawn_colors[0]);
		    k++)
			if (strcasecmp(ap, spawn_colors[k].name) == 0)
				break;
		if (k < sizeof(spawn_colors) / sizeof(spawn_colors[0])) {
			s = spawn_color(r->s, spawn_colors[k].slot);
		} else if (strcasecmp(ap, "$bar_font") == 0) {
			s = spawn_font();
		} else if (strcasecmp(ap, "$region_index") == 0) {
			if (asprintf(&s, "%d", get_region_index(r)) == -1)
				s = NULL;
		} else if (strcasecmp(ap, "$workspace_index") == 0) {
			if (asprintf(&s, "%d", r->ws->idx + 1) == -1)
				s = NULL;
		} else if (strcasecmp(ap, "$window_geometry") == 0) {
			g = r->ws->focus != NULL ? r->ws->focus->g : r->g;
			if (asprintf(&s, "%d,%d %ux%u", g.x, g.y, g.w,
			    g.h) == -1)
				s = NULL;
		} else if (strcasecmp(ap, "$dmenu_bottom") == 0) {
			if (!bar_at_bottom)
				continue;
			s = strdup("-b");
		} else
			s = strdup(ap);
		if (s == NULL)
			err(1, "spawn_expand: %s", ap);
		DNPRINTF(SWM_D_SPAWN, "%s: %s\n", ap, s);
		args[c++] = s;
	}

	*ret_args = args;
	return (c);
}

void
setspawn(const char *name, const char *args, unsigned int flags)
{
	struct spawn_prog	*sp;

	DNPRINTF(SWM_D_SPAWN, "name: %s\n", name);

	if (name == NULL)
		return;

#ifndef __clang_analyzer__ /* Suppress false warnings. */
	/* Remove any old spawn under the same name. */
	if ((sp = spawn_find(name)) != NULL)
		spawn_remove(sp);
#endif

	if (*args != '\0')
		spawn_insert(name, args, flags);
	else
		warnx("error: setspawn: cannot find program: %s", name);

	DNPRINTF(SWM_D_SPAWN, "leave\n");
}

/* --- Spawn flag parser --------------------------------------------------- */

static struct spawn_flag {
	const char	*name;
	unsigned int	 mask;
} spawnflags[] = {
	{"none",		0},
	{"optional",		SWM_SPAWN_OPTIONAL},
	{"nospawnws",		SWM_SPAWN_NOSPAWNWS},
	{"xterm_fontadj",	SWM_SPAWN_XTERM_FONTADJ},
};

static int
parse_spawn_flags(const char *str, uint32_t *flags, char **emsg)
{
	char			*tmp, *cp, *name;
	int			 i, count;

	if (str == NULL || flags == NULL)
		return (1);

	if ((cp = tmp = strdup(str)) == NULL)
		err(1, "parse_spawn_flags: strdup");

	*flags = 0;
	count = 0;
	while ((name = strsep(&cp, SWM_CONF_DELIMLIST)) != NULL) {
		name = cleanopt(name);
		if (*name == '\0')
			continue;

		for (i = 0; i < LENGTH(spawnflags); i++) {
			if (strcmp(name, spawnflags[i].name) == 0) {
				DNPRINTF(SWM_D_CONF, "flag: [%s]\n", name);
				*flags |= spawnflags[i].mask;
				break;
			}
		}
		if (i >= LENGTH(spawnflags)) {
			ALLOCSTR(emsg, "invalid spawn flag: %s", name);
			DNPRINTF(SWM_D_CONF, "invalid spawn flag: [%s]\n",
			    name);
			free(tmp);
			return (1);
		}
		count++;
	}

	if (count == 0) {
		ALLOCSTR(emsg, "missing spawn flag");
		free(tmp);
		return (1);
	}

	free(tmp);
	return (0);
}

/* --- Focus type parser --------------------------------------------------- */

static struct focus_type {
	const char	*name;
	unsigned int	 mask;
} focustypes[] = {
	{"startup",		SWM_FOCUS_TYPE_STARTUP},
	{"border",		SWM_FOCUS_TYPE_BORDER},
	{"layout",		SWM_FOCUS_TYPE_LAYOUT},
	{"map",			SWM_FOCUS_TYPE_MAP},
	{"unmap",		SWM_FOCUS_TYPE_UNMAP},
	{"iconify",		SWM_FOCUS_TYPE_ICONIFY},
	{"uniconify",		SWM_FOCUS_TYPE_UNICONIFY},
	{"configure",		SWM_FOCUS_TYPE_CONFIGURE},
	{"move",		SWM_FOCUS_TYPE_MOVE},
	{"workspace",		SWM_FOCUS_TYPE_WORKSPACE},
};

static int
parse_focus_types(const char *str, uint32_t *ftypes, char **emsg)
{
	char			*tmp, *cp, *name;
	int			 i, count;

	if (str == NULL || ftypes == NULL)
		return (1);

	if ((cp = tmp = strdup(str)) == NULL)
		err(1, "parse_focus_types: strdup");

	*ftypes = 0;
	count = 0;
	while ((name = strsep(&cp, SWM_CONF_DELIMLIST)) != NULL) {
		name = cleanopt(name);
		if (*name == '\0')
			continue;

		for (i = 0; i < LENGTH(focustypes); i++) {
			if (strcmp(name, focustypes[i].name) == 0) {
				DNPRINTF(SWM_D_CONF, "flag: [%s]\n", name);
				*ftypes |= focustypes[i].mask;
				break;
			}
		}
		if (i >= LENGTH(focustypes)) {
			ALLOCSTR(emsg, "invalid focus type: %s", name);
			DNPRINTF(SWM_D_CONF, "invalid focus type: [%s]\n",
			    name);
			free(tmp);
			return (1);
		}
		count++;
	}

	if (count == 0) {
		ALLOCSTR(emsg, "missing focus type");
		free(tmp);
		return (1);
	}

	free(tmp);
	return (0);
}

/* --- Workspace indicator parser ------------------------------------------ */

static struct wsi_flag {
	const char	*name;
	uint32_t	 mask;
} wsiflags[] = {
	{"listcurrent",		SWM_WSI_LISTCURRENT},
	{"listactive",		SWM_WSI_LISTACTIVE},
	{"listempty",		SWM_WSI_LISTEMPTY},
	{"listnamed",		SWM_WSI_LISTNAMED},
	{"listurgent",		SWM_WSI_LISTURGENT},
	{"listall",		SWM_WSI_LISTALL},
	{"hidecurrent",		SWM_WSI_HIDECURRENT},
	{"markcurrent",		SWM_WSI_MARKCURRENT},
	{"markurgent",		SWM_WSI_MARKURGENT},
	{"markactive",		SWM_WSI_MARKACTIVE},
	{"markempty",		SWM_WSI_MARKEMPTY},
	{"printnames",		SWM_WSI_PRINTNAMES},
	{"noindexes",		SWM_WSI_NOINDEXES},
};

int
parse_workspace_indicator(const char *str, uint32_t *mode, char **emsg)
{
	char			*tmp, *cp, *name;
	size_t			 len;
	int			 i;

	if (str == NULL || mode == NULL)
		return (1);

	if ((cp = tmp = strdup(str)) == NULL)
		err(1, "parse_workspace_indicator: strdup");

	*mode = 0;
	while ((name = strsep(&cp, SWM_CONF_DELIMLIST)) != NULL) {
		if (cp)
			cp += (long)strspn(cp, SWM_CONF_WHITESPACE);
		name += strspn(name, SWM_CONF_WHITESPACE);
		len = strcspn(name, SWM_CONF_WHITESPACE);

		for (i = 0; i < LENGTH(wsiflags); i++) {
			if (len == strlen(wsiflags[i].name) &&
			    strncasecmp(name, wsiflags[i].name, len) == 0) {
				DNPRINTF(SWM_D_CONF, "flag: [%s]\n", name);
				*mode |= wsiflags[i].mask;
				break;
			}
		}
		if (i >= LENGTH(wsiflags)) {
			ALLOCSTR(emsg, "invalid flag: %s", name);
			DNPRINTF(SWM_D_CONF, "invalid flag: [%s]\n", name);
			free(tmp);
			return (1);
		}
	}

	free(tmp);
	return (0);
}

/* --- Layout order -------------------------------------------------------- */

int
setlayoutorder(const char *str, char **emsg)
{
	struct swm_layout	*new_layout;
	int			 i;
	char			*s, *cp, *name;

	if (str == NULL)
		return (1);

	if ((cp = s = strdup(str)) == NULL)
		err(1, "setlayoutorder: strdup");

	layout_order_count = 0;

	while ((name = strsep(&cp, SWM_CONF_DELIMLIST)) != NULL) {
		name = cleanopt(name);
		if (*name == '\0')
			continue;

		new_layout = NULL;
		for (i = 0; i < SWM_STACK_COUNT; i++)
			if (strcasecmp(name, layouts[i].name) == 0) {
				new_layout = &layouts[i];
				break;
			}

		if (new_layout == NULL) {
			ALLOCSTR(emsg, "invalid layout: %s", name);
			free(s);
			return (1);
		}

		for (i = 0; i < layout_order_count; i++)
			if (layout_order[i] == new_layout) {
				ALLOCSTR(emsg, "duplicate layout: %s", name);
				free(s);
				return (1);
			}

		layout_order[layout_order_count++] = new_layout;
	}
	free(s);

	if (layout_order_count == 0) {
		ALLOCSTR(emsg, "missing layout");
		return (1);
	}

	return (0);
}

void
layout_order_reset(void)
{
	int		 i;

	for (i = 0; i < SWM_STACK_COUNT; i++)
		layout_order[i] = &layouts[i];
	layout_order_count = i;
}

/* --- Config option flags -------------------------------------------------- */

/*
 * The SWM_S_* enum values used as flags in the dispatch table.
 * Local to config.c — only setconfvalue() and configopt[] use them.
 */
enum {
	SWM_S_ALLOW_HOTPLUG,
	SWM_S_GURU_GRAB,
	SWM_S_BOOT_LOG,
	SWM_S_DHCP,
	SWM_S_SESSION_CLIPBOARD,
	SWM_S_DOM0_NET,
	SWM_S_NET_UPLINK,
	SWM_S_NET_DNS,
	SWM_S_NET_NTP,
	SWM_S_DEV_VM,
	SWM_S_POINTS,
	SWM_S_RESCUE,
	SWM_S_BYOL_PEERS,
	SWM_S_BAR_ACTION,
	SWM_S_BAR_ACTION_EXPAND,
	SWM_S_BAR_AT_BOTTOM,
	SWM_S_BAR_BORDER_WIDTH,
	SWM_S_BAR_ENABLED,
	SWM_S_BAR_ENABLED_WS,
	SWM_S_BAR_FONT,
	SWM_S_BAR_FONT_PUA,
	SWM_S_BAR_FORMAT,
	SWM_S_BAR_JUSTIFY,
	SWM_S_BAR_PADDING_HORIZONTAL,
	SWM_S_BAR_PADDING_VERTICAL,
	SWM_S_BAR_WORKSPACE_LIMIT,
	SWM_S_BORDER_WIDTH,
	SWM_S_BOUNDARY_WIDTH,
	SWM_S_CENTER_ADAPTIVE,
	SWM_S_CENTER_AUTOBALANCE,
	SWM_S_CENTER_NOAUTOSTACK,
	SWM_S_CENTER_NOWRAP,
	SWM_S_CLICK_TO_RAISE,
	SWM_S_WAYLAND_CLIPBOARD_SYNC,
	SWM_S_CLOCK_ENABLED,
	SWM_S_CLOCK_FORMAT,
	SWM_S_CYCLE_EMPTY,
	SWM_S_CYCLE_VISIBLE,
	SWM_S_DIALOG_RATIO,
	SWM_S_DISABLE_BORDER,
	SWM_S_DISABLE_PADDING,
	SWM_S_FOCUS_CLOSE,
	SWM_S_FOCUS_CLOSE_WRAP,
	SWM_S_FOCUS_DEFAULT,
	SWM_S_FULLSCREEN_HIDE_OTHER,
	SWM_S_FULLSCREEN_UNFOCUS,
	SWM_S_ICONIC_ENABLED,
	SWM_S_LAYOUT_ORDER,
	SWM_S_MAX_LAYOUT_MAXIMIZE,
	SWM_S_MAXIMIZE_HIDE_BAR,
	SWM_S_MAXIMIZE_HIDE_OTHER,
	SWM_S_MAXIMIZED_UNFOCUS,
	SWM_S_MOVE_STEP,
	SWM_S_REGION_PADDING,
	SWM_S_RESIZE_STEP,
	SWM_S_SHARE_DIR,
	SWM_S_SHARE_GID,
	SWM_S_SNAP_RANGE,
	SWM_S_SPAWN_ORDER,
	SWM_S_SPAWN_TERM,
	SWM_S_STACK_ENABLED,
	SWM_S_TERM_WIDTH,
	SWM_S_TILE_GAP,
	SWM_S_UNICONIFY_ORDER,
	SWM_S_URGENT_COLLAPSE,
	SWM_S_URGENT_ENABLED,
	SWM_S_VERBOSE_LAYOUT,
	SWM_S_WARP_FOCUS,
	SWM_S_WARP_POINTER,
	SWM_S_NATURAL_SCROLL,
	SWM_S_WAYLAND_CURSOR_SIZE,
	SWM_S_WAYLAND_OUTPUT_HEIGHT,
	SWM_S_WAYLAND_OUTPUT_WIDTH,
	SWM_S_WAYLAND_SCALE,
	SWM_S_WINDOW_CLASS_ENABLED,
	SWM_S_WINDOW_INSTANCE_ENABLED,
	SWM_S_WINDOW_NAME_ENABLED,
	SWM_S_WORKSPACE_AUTOROTATE,
	SWM_S_WORKSPACE_CLAMP,
	SWM_S_WORKSPACE_LIMIT,
	SWM_S_WORKSPACE_INDICATOR,
	SWM_S_WORKSPACE_NAME,
	SWM_S_FOCUS_MARK_NONE,
	SWM_S_FOCUS_MARK_NORMAL,
	SWM_S_FOCUS_MARK_FLOATING,
	SWM_S_FOCUS_MARK_FREE,
	SWM_S_FOCUS_MARK_MAXIMIZED,
	SWM_S_WORKSPACE_MARK_CURRENT,
	SWM_S_WORKSPACE_MARK_CURRENT_SUFFIX,
	SWM_S_WORKSPACE_MARK_URGENT,
	SWM_S_WORKSPACE_MARK_URGENT_SUFFIX,
	SWM_S_WORKSPACE_MARK_ACTIVE,
	SWM_S_WORKSPACE_MARK_ACTIVE_SUFFIX,
	SWM_S_WORKSPACE_MARK_EMPTY,
	SWM_S_WORKSPACE_MARK_EMPTY_SUFFIX,
	SWM_S_STACK_MARK_FLOATING,
	SWM_S_STACK_MARK_MAX,
	SWM_S_STACK_MARK_VERTICAL,
	SWM_S_STACK_MARK_VERTICAL_FLIP,
	SWM_S_STACK_MARK_VERTICAL_CENTER,
	SWM_S_STACK_MARK_VERTICAL_CENTER_FLIP,
	SWM_S_STACK_MARK_HORIZONTAL,
	SWM_S_STACK_MARK_HORIZONTAL_FLIP,
	SWM_S_STACK_MARK_HORIZONTAL_CENTER,
	SWM_S_STACK_MARK_HORIZONTAL_CENTER_FLIP,
};

/* --- The keys the root monitor reads before the fork -------------------- */

int
dom0_net_parse(const char *value)
{
	if (strcmp(value, "none") == 0)
		return (DOM0_NET_NONE);
	if (strcmp(value, "dhcp") == 0)
		return (DOM0_NET_DHCP);
	return (-1);
}

/* conf_early's search: the key, and where its value goes; or each line. */
struct conf_early_arg {
	const char	*key;
	char		*val;
	size_t		 len;
	int		 found;
	int		(*each)(const char *, const char *, const char *,
			    void *);
	void		*earg;
};

/* Every name is read: the schema is the full parse's. */
static int
conf_early_known(const char *name, void *arg, char **emsg)
{
	(void)name;
	(void)arg;
	(void)emsg;
	return (0);
}

/*
 * The key's line, as the lexer read it: a plain '=' on it, with no
 * selector, and a value that fits; anything else stops the read.
 */
static int
conf_early_apply(const char *name, const char *selector, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	struct conf_early_arg	*a = arg;
	size_t			 n = strlen(value);

	if (a->each != NULL)
		return (op == CONF_ASOP_BASIC ? a->each(name, selector, value,
		    a->earg) : 0);
	if (strcasecmp(name, a->key) != 0)
		return (0);
	if (selector != NULL || op != CONF_ASOP_BASIC) {
		ALLOCSTR(emsg, "%s: read before the start with a plain '=' "
		    "alone", name);
		return (1);
	}
	if (n >= a->len) {
		ALLOCSTR(emsg, "%s: the value is too long", name);
		return (1);
	}
	memcpy(a->val, value, n + 1);
	a->found = 1;
	return (0);
}

int
conf_early(const char *path, const char *key, char *val, size_t len,
    struct stat *st)
{
	struct conf_early_arg	 a = { key, val, len, 0, NULL, NULL };
	struct stat		 sb;
	FILE			*fp;

	if (len == 0)
		return (-1);
	val[0] = '\0';
	if (path == NULL || (fp = fopen(path, "re")) == NULL)
		return (0);
	if (fstat(fileno(fp), &sb) != 0) {
		(void)fclose(fp);
		return (0);
	}
	if (conf_lex(fp, path, conf_early_known, conf_early_apply, &a) != 0) {
		val[0] = '\0';
		return (-1);
	}
	if (a.found && st != NULL)
		*st = sb;
	return (a.found);
}

int
conf_early_each(const char *path, int (*each)(const char *, const char *,
    const char *, void *), void *arg)
{
	struct conf_early_arg	 a = { NULL, NULL, 0, 0, each, arg };
	FILE			*fp;

	if (path == NULL || (fp = fopen(path, "re")) == NULL)
		return (-1);
	return (conf_lex(fp, path, conf_early_known, conf_early_apply,
	    &a) != 0 ? -1 : 0);
}

int
conf_early_bool(const char *path, const char *key)
{
	char	v[32];

	return (conf_early(path, key, v, sizeof(v), NULL) == 1 &&
	    conf_atoi(v, 0) != 0);
}

void
dom0_net_early(const char *path, struct dom0_net_early *d)
{
	char	v[16];
	int	n;

	memset(d, 0, sizeof(*d));
	switch (conf_early(path, "dhcp", v, sizeof(v), NULL)) {
	case 0:
		break;
	case 1:
		d->fatal = "the key dhcp is gone: write dom0_net = dhcp";
		return;
	default:
		d->fatal = "it cannot be read before the start (said above)";
		return;
	}
	switch (conf_early(path, "dom0_net", v, sizeof(v), NULL)) {
	case 0:
		return;
	case 1:
		if ((n = dom0_net_parse(v)) == -1)
			d->fatal = "dom0_net is none or dhcp";
		else
			d->dhcp = n == DOM0_NET_DHCP;
		return;
	default:
		d->fatal = "it cannot be read before the start (said above)";
		return;
	}
}

/*
 * Whether s is an X Logical Font Description, by its 14 hyphens
 * ("-misc-fixed-medium-r-*-*-12-*-*-*-*-*-*-*"): a font X11's own
 * machinery draws, which fontconfig and FreeType cannot take.
 */
bool
isxlfd(const char *s)
{
	int	count = 0;

	while ((s = strchr(s, '-')) != NULL) {
		count++;
		s++;
	}
	return (count == 14);
}

/*
 * The keys that take a word: each one's vocabulary, the config file's,
 * its first word for a value the one the value is named by (a later one
 * an alias).
 */
const struct conf_word conf_bar_justify[3] = {
	{ "left", SWM_BAR_JUSTIFY_LEFT },
	{ "center", SWM_BAR_JUSTIFY_CENTER },
	{ "right", SWM_BAR_JUSTIFY_RIGHT },
};
const struct conf_word conf_focus_close[5] = {
	{ "first", SWM_STACK_BOTTOM },
	{ "last", SWM_STACK_TOP },
	{ "next", SWM_STACK_ABOVE },
	{ "previous", SWM_STACK_BELOW },
	{ "prior", SWM_STACK_PRIOR },
};
const struct conf_word conf_focus_default[2] = {
	{ "last", SWM_STACK_TOP },
	{ "first", SWM_STACK_BOTTOM },
};
const struct conf_word conf_fullscreen_unfocus[7] = {
	{ "none", SWM_UNFOCUS_NONE },
	{ "restore", SWM_UNFOCUS_RESTORE },
	{ "iconify", SWM_UNFOCUS_ICONIFY },
	{ "float", SWM_UNFOCUS_FLOAT },
	{ "below", SWM_UNFOCUS_BELOW },
	{ "quick_below", SWM_UNFOCUS_QUICK_BELOW },
	{ "default", SWM_UNFOCUS_NONE },
};
const struct conf_word conf_maximized_unfocus[7] = {
	{ "none", SWM_UNFOCUS_NONE },
	{ "restore", SWM_UNFOCUS_RESTORE },
	{ "iconify", SWM_UNFOCUS_ICONIFY },
	{ "float", SWM_UNFOCUS_FLOAT },
	{ "below", SWM_UNFOCUS_BELOW },
	{ "quick_below", SWM_UNFOCUS_QUICK_BELOW },
	{ "default", SWM_UNFOCUS_RESTORE },
};
const struct conf_word conf_spawn_position[4] = {
	{ "first", SWM_STACK_BOTTOM },
	{ "last", SWM_STACK_TOP },
	{ "next", SWM_STACK_ABOVE },
	{ "previous", SWM_STACK_BELOW },
};
const struct conf_word conf_uniconify_order[3] = {
	{ "workspace", SWM_ORDER_WORKSPACE },
	{ "earliest", SWM_ORDER_EARLIEST },
	{ "latest", SWM_ORDER_LATEST },
};

/*
 * The value of word in a key's vocabulary of n words: 0; or 1 with
 * *emsg, as every setter says it, for a word the key has not.
 */
int
conf_word_value(const struct conf_word *t, size_t n, const char *word,
    int *value, char **emsg)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (strcmp(word, t[i].word) == 0) {
			*value = t[i].value;
			return (0);
		}
	ALLOCSTR(emsg, "invalid value: %s", word);
	return (1);
}

/* The word a key's vocabulary of n names value by; NULL for none. */
const char *
conf_word_name(const struct conf_word *t, size_t n, int value)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (t[i].value == value)
			return (t[i].word);
	return (NULL);
}

/* --- Config handlers ----------------------------------------------------- */

int
setconfvalue(uint8_t asop, const char *selector, const char *value, int flags,
    char **emsg)
{
	struct swm_workspace	*ws;
	int			 i, ws_id, n;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);
	/* The monitor reads these before the fork, with no selector. */
	if (selector != NULL && (flags == SWM_S_ALLOW_HOTPLUG ||
	    flags == SWM_S_BOOT_LOG || flags == SWM_S_DOM0_NET ||
	    flags == SWM_S_NET_UPLINK || flags == SWM_S_NET_DNS ||
	    flags == SWM_S_NET_NTP || flags == SWM_S_POINTS ||
	    flags == SWM_S_DEV_VM || flags == SWM_S_BYOL_PEERS)) {
		ALLOCSTR(emsg, "this option takes no selector");
		return (1);
	}

	switch (flags) {
	case SWM_S_ALLOW_HOTPLUG:
		allow_hotplug = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_GURU_GRAB:
		guru_grab = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_BOOT_LOG:
		boot_log = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_DHCP:
		ALLOCSTR(emsg, "dhcp is gone: write dom0_net = dhcp");
		return (1);
	case SWM_S_SESSION_CLIPBOARD:
		ALLOCSTR(emsg, "session_clipboard is gone: the clipboard never "
		    "leaves its session");
		return (1);
	case SWM_S_DOM0_NET:
		if ((n = dom0_net_parse(value)) == -1) {
			ALLOCSTR(emsg, "invalid dom0_net: %s (none or dhcp)",
			    value);
			return (1);
		}
		dom0_net = n;
		break;
	case SWM_S_NET_UPLINK:
	case SWM_S_NET_DNS:
	case SWM_S_NET_NTP:
		break;	/* the monitor's, read before the fork (privsep.h) */
	case SWM_S_DEV_VM:
	case SWM_S_POINTS:
	case SWM_S_RESCUE:
		break;	/* the monitor's, read by PID 1 before the fork */
	case SWM_S_BYOL_PEERS:
		break;	/* the monitor's, read off PID 1 before the fork */
	case SWM_S_BAR_ACTION:
		free(bar_argv[0]);
		bar_argv[0] = expand_tilde(value);
		break;
	case SWM_S_BAR_ACTION_EXPAND:
		bar_action_expand = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_BAR_AT_BOTTOM:
		bar_at_bottom = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_BAR_BORDER_WIDTH:
		bar_border_width = conf_atoi(value, 0);
		if (bar_border_width < 0)
			bar_border_width = 0;
		break;
	case SWM_S_BAR_ENABLED:
		bar_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_BAR_ENABLED_WS:
		ws_id = conf_atoi(selector, 0) - 1;
		if (ws_id < 0 || ws_id >= workspace_limit) {
			ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
			return (1);
		}
		if (ctx) {
			for (i = 0; i < ctx->num_screens; i++) {
				ws = get_workspace(ctx->screens[i], ws_id);
				if (ws)
					ws->bar_enabled = (conf_atoi(value, 0) != 0);
			}
		}
		break;
	case SWM_S_BAR_FONT:
		free(bar_fonts);
		if ((bar_fonts = strdup(value)) == NULL)
			err(1, "setconfvalue: bar_font strdup");
		break;
	case SWM_S_BAR_FONT_PUA:
		free(bar_fontname_pua);
		if ((bar_fontname_pua = strdup(value)) == NULL)
			err(1, "setconfvalue: bar_font_pua strdup");
		break;
	case SWM_S_BAR_FORMAT:
		free(bar_format);
		if ((bar_format = strdup(value)) == NULL)
			err(1, "setconfvalue: bar_format strdup");
		break;
	case SWM_S_BAR_JUSTIFY:
		if (conf_word_value(CONF_WORDS(conf_bar_justify), value, &bar_justify, emsg))
			return (1);
		break;
	case SWM_S_BAR_PADDING_HORIZONTAL:
		bar_padding_horizontal = conf_atoi(value, 0);
		if (bar_padding_horizontal < 0)
			bar_padding_horizontal = 0;
		break;
	case SWM_S_BAR_PADDING_VERTICAL:
		bar_padding_vertical = conf_atoi(value, 0);
		if (bar_padding_vertical < 0)
			bar_padding_vertical = 0;
		break;
	case SWM_S_BAR_WORKSPACE_LIMIT:
		bar_workspace_limit = conf_atoi(value, 0);
		if (bar_workspace_limit > SWM_WS_MAX)
			bar_workspace_limit = SWM_WS_MAX;
		else if (bar_workspace_limit < 0)
			bar_workspace_limit = 0;
		break;
	case SWM_S_BORDER_WIDTH:
		border_width = conf_atoi(value, 0);
		if (border_width < 0)
			border_width = 0;
		break;
	case SWM_S_BOUNDARY_WIDTH:
		boundary_width = conf_atoi(value, 0);
		if (boundary_width < 0)
			boundary_width = 0;
		break;
	case SWM_S_CENTER_ADAPTIVE:
		center_adaptive = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CENTER_AUTOBALANCE:
		center_autobalance = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CENTER_NOAUTOSTACK:
		center_noautostack = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CENTER_NOWRAP:
		center_nowrap = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CLICK_TO_RAISE:
		click_to_raise = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WAYLAND_CLIPBOARD_SYNC:
		wayland_clipboard_sync = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CLOCK_ENABLED:
		clock_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CLOCK_FORMAT:
#ifndef SWM_DENY_CLOCK_FORMAT
		free(clock_format);
		if ((clock_format = strdup(value)) == NULL)
			err(1, "setconfvalue: clock_format strdup");
#endif
		break;
	case SWM_S_CYCLE_EMPTY:
		cycle_empty = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_CYCLE_VISIBLE:
		cycle_visible = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_DIALOG_RATIO: {
		char	*ep;
		double	d;

		d = strtod(value, &ep);
		if (ep == value || d <= .3 || d > 1.0)
			dialog_ratio = .6;
		else
			dialog_ratio = d;
		break;
	}
	case SWM_S_DISABLE_BORDER:
		disable_border_always = (strcmp(value, "always") == 0);
		disable_border = (conf_atoi(value, 0) != 0) || disable_border_always;
		break;
	case SWM_S_DISABLE_PADDING:
		disable_padding_always = (strcmp(value, "always") == 0);
		disable_padding = (conf_atoi(value, 0) != 0) || disable_padding_always;
		break;
	case SWM_S_FOCUS_CLOSE:
		if (conf_word_value(CONF_WORDS(conf_focus_close), value, &focus_close, emsg))
			return (1);
		break;
	case SWM_S_FOCUS_CLOSE_WRAP:
		focus_close_wrap = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_FOCUS_DEFAULT:
		if (conf_word_value(CONF_WORDS(conf_focus_default), value, &focus_default, emsg))
			return (1);
		break;
	case SWM_S_FULLSCREEN_HIDE_OTHER:
		fullscreen_hide_other = conf_atoi(value, 0);
		break;
	case SWM_S_FULLSCREEN_UNFOCUS:
		if (conf_word_value(CONF_WORDS(conf_fullscreen_unfocus), value, &fullscreen_unfocus, emsg))
			return (1);
		break;
	case SWM_S_ICONIC_ENABLED:
		iconic_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_LAYOUT_ORDER:
		if (setlayoutorder(value, emsg)) {
			layout_order_reset();
			return (1);
		}
		break;
	case SWM_S_MAX_LAYOUT_MAXIMIZE:
		max_layout_maximize = conf_atoi(value, 0);
		break;
	case SWM_S_MAXIMIZE_HIDE_BAR:
		maximize_hide_bar = conf_atoi(value, 0);
		break;
	case SWM_S_MAXIMIZE_HIDE_OTHER:
		maximize_hide_other = conf_atoi(value, 0);
		break;
	case SWM_S_MAXIMIZED_UNFOCUS:
		if (conf_word_value(CONF_WORDS(conf_maximized_unfocus), value, &maximized_unfocus, emsg))
			return (1);
		break;
	case SWM_S_MOVE_STEP:
		move_step = conf_atoi(value, 0);
		if (move_step < 1)
			move_step = 1;
		break;
	case SWM_S_REGION_PADDING:
		region_padding = conf_atoi(value, 0);
		if (region_padding < 0)
			region_padding = 0;
		break;
	case SWM_S_RESIZE_STEP:
		resize_step = conf_atoi(value, 0);
		if (resize_step < 1)
			resize_step = 1;
		break;
	case SWM_S_SHARE_DIR:
		/*
		 * The one shared dir.  ~ is expanded; the monitor opens
		 * and validates it (owner, mode, setgid) at launch.
		 */
		free(share_dir);
		share_dir = expand_tilde(value);
		break;
	case SWM_S_SHARE_GID:
		/*
		 * The sharers' group.  The floor and the real-group
		 * check are enforced in session_config_validate; here
		 * only a number is required.
		 */
		share_gid = (gid_t)conf_atoi(value, 0);
		if (share_gid == 0) {
			ALLOCSTR(emsg, "share_gid: not a group number: %s",
			    value);
			return (1);
		}
		break;
	case SWM_S_SNAP_RANGE:
		snap_range = conf_atoi(value, 0);
		if (snap_range < 0)
			snap_range = 0;
		break;
	case SWM_S_SPAWN_ORDER:
		if (conf_word_value(CONF_WORDS(conf_spawn_position), value, &spawn_position, emsg))
			return (1);
		break;
	case SWM_S_SPAWN_TERM:
		if (setconfspawn(asop, "term", value, 0, emsg))
			return (1);
		if (setconfspawn(asop, "spawn_term", value, 0, emsg))
			return (1);
		break;
	case SWM_S_STACK_ENABLED:
		stack_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_TERM_WIDTH:
		term_width = conf_atoi(value, 0);
		if (term_width < 0)
			term_width = 0;
		break;
	case SWM_S_TILE_GAP:
		tile_gap = conf_atoi(value, 0);
		break;
	case SWM_S_UNICONIFY_ORDER:
		if (conf_word_value(CONF_WORDS(conf_uniconify_order), value, &uniconify_order, emsg))
			return (1);
		break;
	case SWM_S_URGENT_COLLAPSE:
		urgent_collapse = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_URGENT_ENABLED:
		urgent_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_VERBOSE_LAYOUT:
		verbose_layout = (conf_atoi(value, 0) != 0);
		for (i = 0; i < SWM_STACK_COUNT; i++) {
			if (verbose_layout)
				layouts[i].l_string = fancy_stacker;
			else
				layouts[i].l_string = plain_stacker;
		}
		break;
	case SWM_S_WARP_FOCUS:
		warp_focus = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WARP_POINTER:
		warp_pointer = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_NATURAL_SCROLL:
		natural_scroll = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WAYLAND_CURSOR_SIZE:
		wayland_cursor_size = conf_atoi(value, 24);
		if (wayland_cursor_size < 1)
			wayland_cursor_size = 24;
		break;
	case SWM_S_WAYLAND_OUTPUT_HEIGHT:
		wayland_output_height = conf_atoi(value, 0);
		if (wayland_output_height < 0)
			wayland_output_height = 0;
		break;
	case SWM_S_WAYLAND_OUTPUT_WIDTH:
		wayland_output_width = conf_atoi(value, 0);
		if (wayland_output_width < 0)
			wayland_output_width = 0;
		break;
	case SWM_S_WAYLAND_SCALE: {
		char	*ep;
		float	f;

		errno = 0;
		f = strtof(value, &ep);
		if (ep == value || *ep != '\0' || errno == ERANGE ||
		    isnan(f) || f < 0 || f > 10.0f)
			wayland_scale = 0;	/* use native */
		else
			wayland_scale = f;
		break;
	}
	case SWM_S_WINDOW_CLASS_ENABLED:
		window_class_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WINDOW_INSTANCE_ENABLED:
		window_instance_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WINDOW_NAME_ENABLED:
		window_name_enabled = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WORKSPACE_AUTOROTATE:
		workspace_autorotate = (conf_atoi(value, 0) != 0);
		/* Backend calls rotatews() per-region after config reload. */
		break;
	case SWM_S_WORKSPACE_CLAMP:
		workspace_clamp = (conf_atoi(value, 0) != 0);
		break;
	case SWM_S_WORKSPACE_LIMIT:
		workspace_limit = conf_atoi(value, 0);
		if (workspace_limit > SWM_WS_MAX)
			workspace_limit = SWM_WS_MAX;
		else if (workspace_limit < 1)
			workspace_limit = 1;
		if (ctx)
			for (i = 0; i < ctx->num_screens; i++)
				update_workspaces(ctx->screens[i]);
		break;
	case SWM_S_WORKSPACE_INDICATOR:
		if (parse_workspace_indicator(value, &workspace_indicator,
		    emsg))
			return (1);
		break;
	case SWM_S_WORKSPACE_NAME:
		if (swm_started())
			return (0);

		n = 0;
		if (sscanf(value, "ws[%d]:%n", &ws_id, &n) != 1 || n == 0 ||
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
		if (ctx) {
			for (i = 0; i < ctx->num_screens; i++) {
				ws = get_workspace(ctx->screens[i], ws_id);
				if (ws) {
					free(ws->name);
					ws->name = strdup(value);
					if (ws->name == NULL)
						err(1, "setconfvalue: "
						    "name strdup");
				}
				if (ws)
					update_workspaces(ctx->screens[i]);
			}
		}
		break;
	case SWM_S_FOCUS_MARK_NONE:
		free(focus_mark_none);
		focus_mark_none = unescape_value(value);
		break;
	case SWM_S_FOCUS_MARK_NORMAL:
		free(focus_mark_normal);
		focus_mark_normal = unescape_value(value);
		break;
	case SWM_S_FOCUS_MARK_FLOATING:
		free(focus_mark_floating);
		focus_mark_floating = unescape_value(value);
		break;
	case SWM_S_FOCUS_MARK_FREE:
		free(focus_mark_free);
		focus_mark_free = unescape_value(value);
		break;
	case SWM_S_FOCUS_MARK_MAXIMIZED:
		free(focus_mark_maximized);
		focus_mark_maximized = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_CURRENT:
		free(workspace_mark_current);
		workspace_mark_current = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_CURRENT_SUFFIX:
		free(workspace_mark_current_suffix);
		workspace_mark_current_suffix = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_URGENT:
		free(workspace_mark_urgent);
		workspace_mark_urgent = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_URGENT_SUFFIX:
		free(workspace_mark_urgent_suffix);
		workspace_mark_urgent_suffix = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_ACTIVE:
		free(workspace_mark_active);
		workspace_mark_active = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_ACTIVE_SUFFIX:
		free(workspace_mark_active_suffix);
		workspace_mark_active_suffix = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_EMPTY:
		free(workspace_mark_empty);
		workspace_mark_empty = unescape_value(value);
		break;
	case SWM_S_WORKSPACE_MARK_EMPTY_SUFFIX:
		free(workspace_mark_empty_suffix);
		workspace_mark_empty_suffix = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_FLOATING:
		free(stack_mark_floating);
		stack_mark_floating = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_MAX:
		free(stack_mark_max);
		stack_mark_max = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_VERTICAL:
		free(stack_mark_vertical);
		stack_mark_vertical = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_VERTICAL_FLIP:
		free(stack_mark_vertical_flip);
		stack_mark_vertical_flip = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_VERTICAL_CENTER:
		free(stack_mark_vertical_center);
		stack_mark_vertical_center = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_VERTICAL_CENTER_FLIP:
		free(stack_mark_vertical_center_flip);
		stack_mark_vertical_center_flip = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_HORIZONTAL:
		free(stack_mark_horizontal);
		stack_mark_horizontal = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_HORIZONTAL_FLIP:
		free(stack_mark_horizontal_flip);
		stack_mark_horizontal_flip = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_HORIZONTAL_CENTER:
		free(stack_mark_horizontal_center);
		stack_mark_horizontal_center = unescape_value(value);
		break;
	case SWM_S_STACK_MARK_HORIZONTAL_CENTER_FLIP:
		free(stack_mark_horizontal_center_flip);
		stack_mark_horizontal_center_flip = unescape_value(value);
		break;
	default:
		ALLOCSTR(emsg, "invalid option");
		return (1);
	}
	return (0);
}

int
setconfmodkey(uint8_t asop, const char *selector, const char *value, int flags,
    char **emsg)
{
	/* Suppress warning. */
	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (strncasecmp(value, "Mod1", strlen("Mod1")) == 0)
		update_modkey(SWM_MOD_1);
	else if (strncasecmp(value, "Mod2", strlen("Mod2")) == 0)
		update_modkey(SWM_MOD_2);
	else if (strncasecmp(value, "Mod3", strlen("Mod3")) == 0)
		update_modkey(SWM_MOD_3);
	else if (strncasecmp(value, "Mod4", strlen("Mod4")) == 0)
		update_modkey(SWM_MOD_4);
	else if (strncasecmp(value, "Mod5", strlen("Mod5")) == 0)
		update_modkey(SWM_MOD_5);
	else if (strncasecmp(value, "Control", strlen("Control")) == 0)
		update_modkey(SWM_MOD_CONTROL);
	else {
		ALLOCSTR(emsg, "invalid value: %s", value);
		return (1);
	}
	return (0);
}

int
setconffocusmode(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	unsigned int		 ftypes, fmode;

	/* Suppress warning. */
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (selector && strlen(selector)) {
		ftypes = 0;
		if (parse_focus_types(selector, &ftypes, emsg))
			return (1);
	} else
		ftypes = SWM_FOCUS_TYPE_ALL;

	if (strcmp(value, "default") == 0)
		fmode = SWM_FOCUS_MODE_DEFAULT;
	else if (strcmp(value, "follow") == 0 ||
	    strcmp(value, "follow_cursor") == 0)
		fmode = SWM_FOCUS_MODE_FOLLOW;
	else if (strcmp(value, "manual") == 0)
		fmode = SWM_FOCUS_MODE_MANUAL;
	else {
		ALLOCSTR(emsg, "invalid focus mode value: %s", value);
		return (1);
	}

	focus_mode = (focus_mode & ~ftypes) | (fmode & ftypes);
	DNPRINTF(SWM_D_MISC, "focus_mode = %d\n", focus_mode);

	return (0);
}

int
setconfspawn(uint8_t asop, const char *selector, const char *value, int flags,
    char **emsg)
{
	char		*name, *args, *str;

	/* Suppress warning. */
	(void)flags;

	if (selector == NULL || strlen(selector) == 0) {
		ALLOCSTR(emsg, "missing selector");
		return (1);
	}

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((str = strdup(selector)) == NULL)
		err(1, "setconfspawn: strdup");

	name = str;
	unescape_selector(name);

	args = expand_tilde(value);

	DNPRINTF(SWM_D_SPAWN, "[%s] flags:%#x [%s]\n", name, spawn_flags,
	    args);

	setspawn(name, args, spawn_flags);
	free(str);
	free(args);

	DNPRINTF(SWM_D_SPAWN, "done\n");
	return (0);
}

int
setconfspawnflags(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct spawn_prog	*sp = NULL;
	unsigned int		 sflags;
	regex_t			 regex_name;
	int			 count;

	/* Suppress warning. */
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC | SWM_ASOP_ADD | SWM_ASOP_SUBTRACT,
	    emsg))
		return (1);

	/* If no selector, set default spawn flags. */
	if (selector == NULL || strlen(selector) == 0) {
		if (parse_spawn_flags(value, &sflags, emsg))
			return (1);

		switch (asop) {
		case SWM_ASOP_ADD:
			spawn_flags |= sflags;
			break;
		case SWM_ASOP_SUBTRACT:
			spawn_flags &= ~sflags;
			break;
		case SWM_ASOP_BASIC:
		default:
			spawn_flags = sflags;
			break;
		}

		DNPRINTF(SWM_D_KEY, "set spawn_flags: %#x\n", spawn_flags);
		return (0);
	}

	/* Otherwise, search for spawn entries and set their spawn flags. */
	if (regcompopt(&regex_name, selector)) {
		ALLOCSTR(emsg, "invalid regex: %s", selector);
		return (1);
	}

	if (parse_spawn_flags(value, &sflags, emsg))
		return (1);

	count = 0;
	TAILQ_FOREACH(sp, &spawns, entry) {
		if (regexec(&regex_name, sp->name, 0, NULL, 0) == 0) {
			switch (asop) {
			case SWM_ASOP_ADD:
				sp->flags |= sflags;
				break;
			case SWM_ASOP_SUBTRACT:
				sp->flags &= ~sflags;
				break;
			case SWM_ASOP_BASIC:
			default:
				sp->flags = sflags;
				break;
			}

			DNPRINTF(SWM_D_KEY, "set %s flags: %#x\n", sp->name,
			    sp->flags);
			count++;
		}
	}
	regfree(&regex_name);

	if (count == 0) {
		ALLOCSTR(emsg, "program entry not found: %s", selector);
		return (1);
	}

	return (0);
}

/*
 * setconfenv: wayland_setenv, a KEY=VALUE for every program swm-wl starts.
 *
 * This abomination exists solely because Wayland's scaling model is broken
 * by design.  X11 solved HiDPI scaling decades ago: set Xft.dpi in
 * .Xdefaults, toolkits scale their fonts, the window manager draws borders
 * and gaps in physical pixels.  A 1px border is 1px.  Simple, correct, done.
 *
 * The Wayland protocol provides no mechanism to scale selectively.  Output
 * scaling is applied to the entire compositor buffer — every surface, every
 * border, every pixel.  There is no per-element opt-out.  At fractional
 * scales (e.g. 1.5x), a 1px border becomes 2px because fractional pixels
 * do not exist in a discrete framebuffer.  This is not a bug in the
 * compositor; it is a fundamental limitation of the protocol.  The authors
 * designed a scaling system that cannot express "scale application content
 * but not window manager geometry" — a requirement so obvious that X11
 * handled it as a side effect of not being terrible.
 *
 * The wp_fractional_scale_v1 protocol does not help: it tells clients what
 * scale to render at, but the compositor still composites everything at
 * the output scale.  The compositor cannot render its own decorations at
 * a different scale than client surfaces.  This means pixel-precise tiling
 * window managers are fundamentally incompatible with Wayland output
 * scaling unless you enjoy your 1px borders being 2px.
 *
 * The only workaround is to run the output at scale 1 — giving the
 * compositor full control of every physical pixel — and then beg each
 * toolkit to scale itself via environment variables.  GTK needs
 * GDK_DPI_SCALE.  Qt needs QT_SCALE_FACTOR.  Electron needs
 * --force-device-scale-factor.  Firefox has its own about:config knob.
 * Every toolkit reinvents the same wheel that X11's Xft.dpi turned once
 * for everyone.
 *
 * The compositor's own environment is never touched: the lines are kept
 * here, and each spawned child puts them in its own environment after the
 * fork (spawn_env_apply, from swm-wl's spawn_export_display), as it does
 * the display sockets; a session with no isolation gets them after its
 * session_env (wl_session.c).  swm-x11 starts nothing with them.  A
 * reload takes the file's lines anew (setup_defaults empties the list).
 *
 * Twenty years of X11 DPI handling replaced by per-toolkit env var hacks
 * in a config file.  Progress.
 *
 * Config syntax:  wayland_setenv = GDK_DPI_SCALE=1.5
 */
static int
setconfenv(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	const char	*eq;
	char		**ne;

	/* Suppress warnings. */
	(void)asop;
	(void)selector;
	(void)flags;

	if (value == NULL || *value == '\0') {
		ALLOCSTR(emsg, "setenv: missing value");
		return (1);
	}
	eq = strchr(value, '=');
	if (eq == NULL || eq == value) {
		ALLOCSTR(emsg, "setenv: expected KEY=VALUE, got: %s", value);
		return (1);
	}
	if ((ne = reallocarray(spawn_env, (size_t)nspawn_env + 1,
	    sizeof(*spawn_env))) == NULL)
		err(1, "setconfenv: reallocarray");
	spawn_env = ne;
	if ((spawn_env[nspawn_env] = strdup(value)) == NULL)
		err(1, "setconfenv: strdup");
	nspawn_env++;

	DNPRINTF(SWM_D_CONF, "setenv: %s\n", value);
	return (0);
}

/*
 * spawn_env_apply: wayland_setenv's lines into this process's environment.
 * Only a spawned child calls it, after the fork, before the exec.
 */
void
spawn_env_apply(void)
{
	int	i;

	for (i = 0; i < nspawn_env; i++)
		if (putenv(spawn_env[i]) != 0)
			warn("wayland_setenv: %s", spawn_env[i]);
}

/* --- cancel_key, keyboard_mapping, layout, autorun ----------------------- */

static int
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

/* A file of bind lines alone; the defaults are back when it does not load. */
static int
setkeymapping(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	char	*keymapping_file;

	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((keymapping_file = expand_tilde(value)) == NULL)
		err(1, "setkeymapping: expand_tilde");

	clear_keybindings();
	if (conf_load(keymapping_file)) {
		ALLOCSTR(emsg, "failed to load '%s'", keymapping_file);
		free(keymapping_file);
		clear_keybindings();
		setup_keybindings();
		return (1);
	}

	free(keymapping_file);
	return (0);
}

/* ws[N]:mg:ma:si:ar:layout, workspace N of every screen; once, at the start. */
static int
setlayout(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_workspace	*ws;
	int			ws_id, i, x, mg, ma, si, ar, n;
	int			st = SWM_V_STACK;
	bool			c = false, f = false;

	(void)selector;
	(void)flags;

	if (swm_started())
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

	for (i = 0; ctx != NULL && i < ctx->num_screens; i++) {
		ws = get_workspace(ctx->screens[i], ws_id);
		if (ws == NULL)
			continue;

		ws->cur_layout = &layouts[st];
		ws->always_raise = (ar != 0);

		if (ws->cur_layout->l_config == NULL ||
		    st == SWM_MAX_STACK)
			continue;

		ws->cur_layout->l_config(ws, SWM_ARG_ID_STACKINIT);

		for (x = 0; x < abs(mg); x++) {
			ws->cur_layout->l_config(ws, mg >= 0 ?
			    SWM_ARG_ID_MASTERGROW : SWM_ARG_ID_MASTERSHRINK);
		}
		for (x = 0; x < abs(ma); x++) {
			ws->cur_layout->l_config(ws, ma >= 0 ?
			    SWM_ARG_ID_MASTERADD : SWM_ARG_ID_MASTERDEL);
		}
		for (x = 0; x < abs(si); x++) {
			ws->cur_layout->l_config(ws, si >= 0 ?
			    SWM_ARG_ID_STACKINC : SWM_ARG_ID_STACKDEC);
		}
		if (f)
			ws->cur_layout->l_config(ws, SWM_ARG_ID_FLIPLAYOUT);
		if (c)
			ws->cur_layout->l_config(ws, SWM_ARG_ID_CENTERLAYOUT);
	}

	return (0);
}

struct autorun {
	TAILQ_ENTRY(autorun)	entry;
	char			*cmdline;
	int			ws;
};
static TAILQ_HEAD(, autorun)	autoruns = TAILQ_HEAD_INITIALIZER(autoruns);

/*
 * ws[N]:command, kept for autorun_run: at the parse swm-wl has no
 * display for a child to reach.  A reload or a restart runs nothing.
 */
static int
setautorun(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct autorun	*a;
	int		 ws_id, n;

	(void)selector;
	(void)flags;

	if (swm_started())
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

	if ((a = calloc(1, sizeof(*a))) == NULL ||
	    (a->cmdline = expand_tilde(value)) == NULL)
		err(1, "setautorun");
	a->ws = ws_id;
	TAILQ_INSERT_TAIL(&autoruns, a, entry);

	return (0);
}

/* Each autorun's command as argv to spawn(ws, argv), then forgotten. */
void
autorun_run(void (*spawn)(int, char **))
{
	struct autorun	*a, *next;
	char		**argv, *ap, *sp;
	int		 argc;

	TAILQ_FOREACH_SAFE(a, &autoruns, entry, next) {
		TAILQ_REMOVE(&autoruns, a, entry);
		argv = NULL;
		argc = 0;
		sp = a->cmdline;
		while ((ap = strsep(&sp, " \t")) != NULL) {
			if (*ap == '\0')
				continue;
			if ((argv = realloc(argv, (argc + 2) *
			    sizeof(*argv))) == NULL)
				err(1, "autorun_run: realloc");
			argv[argc++] = ap;
			argv[argc] = NULL;
		}
		if (argc > 0)
			spawn(a->ws, argv);
		free(argv);
		free(a->cmdline);
		free(a);
	}
}

/* --- Dispatch table ------------------------------------------------------ */

struct config_option configopt[] = {
	{ "allow_hotplug",			setconfvalue,		SWM_S_ALLOW_HOTPLUG },
	{ "guru_grab",				setconfvalue,		SWM_S_GURU_GRAB },
	{ "boot_log",				setconfvalue,		SWM_S_BOOT_LOG },
	{ "dhcp",				setconfvalue,		SWM_S_DHCP },	/* gone */
	{ "dom0_net",				setconfvalue,		SWM_S_DOM0_NET },
	{ "net_uplink",				setconfvalue,		SWM_S_NET_UPLINK },
	{ "net_dns",				setconfvalue,		SWM_S_NET_DNS },
	{ "net_ntp",				setconfvalue,		SWM_S_NET_NTP },
	{ "dev_vm",				setconfvalue,		SWM_S_DEV_VM },
	{ "points",				setconfvalue,		SWM_S_POINTS },
	{ "rescue",				setconfvalue,		SWM_S_RESCUE },
	{ "byol_peers",				setconfvalue,		SWM_S_BYOL_PEERS },
	{ "autorun",				setautorun,		0 },
	{ "bar_action",				setconfvalue,		SWM_S_BAR_ACTION },
	{ "bar_action_expand",			setconfvalue,		SWM_S_BAR_ACTION_EXPAND },
	{ "bar_at_bottom",			setconfvalue,		SWM_S_BAR_AT_BOTTOM },
	{ "bar_border",				setconfcolor,		SWM_S_COLOR_BAR_BORDER },
	{ "bar_border_unfocus",			setconfcolor,		SWM_S_COLOR_BAR_BORDER_UNFOCUS },
	{ "bar_border_free",			setconfcolor,		SWM_S_COLOR_BAR_BORDER_FREE },
	{ "bar_border_width",			setconfvalue,		SWM_S_BAR_BORDER_WIDTH },
	{ "bar_color",				setconfcolorlist,	SWM_S_COLOR_BAR },
	{ "bar_color_unfocus",			setconfcolorlist,	SWM_S_COLOR_BAR_UNFOCUS },
	{ "bar_color_free",			setconfcolorlist,	SWM_S_COLOR_BAR_FREE },
	{ "bar_color_selected",			setconfcolor,		SWM_S_COLOR_BAR_SELECTED },
	{ "bar_delay",				NULL,			0 },
	{ "bar_enabled",			setconfvalue,		SWM_S_BAR_ENABLED },
	{ "bar_enabled_ws",			setconfvalue,		SWM_S_BAR_ENABLED_WS },
	{ "bar_font",				setconfvalue,		SWM_S_BAR_FONT },
	{ "bar_font_color",			setconfcolorlist,	SWM_S_COLOR_BAR_FONT },
	{ "bar_font_color_unfocus",		setconfcolorlist,	SWM_S_COLOR_BAR_FONT_UNFOCUS },
	{ "bar_font_color_free",		setconfcolorlist,	SWM_S_COLOR_BAR_FONT_FREE },
	{ "bar_font_color_selected",		setconfcolor,		SWM_S_COLOR_BAR_FONT_SELECTED },
	{ "bar_font_pua",			setconfvalue,		SWM_S_BAR_FONT_PUA },
	{ "bar_format",				setconfvalue,		SWM_S_BAR_FORMAT },
	{ "bar_justify",			setconfvalue,		SWM_S_BAR_JUSTIFY },
	{ "bar_padding_horizontal",		setconfvalue,		SWM_S_BAR_PADDING_HORIZONTAL },
	{ "bar_padding_vertical",		setconfvalue,		SWM_S_BAR_PADDING_VERTICAL },
	{ "bar_workspace_limit",		setconfvalue,		SWM_S_BAR_WORKSPACE_LIMIT },
	{ "bind",				setconfbinding,		0 },
	{ "border_width",			setconfvalue,		SWM_S_BORDER_WIDTH },
	{ "boundary_width",			setconfvalue,		SWM_S_BOUNDARY_WIDTH },
	{ "cancelkey",				setconfcancelkey,	0 },
	{ "center_adaptive",			setconfvalue,		SWM_S_CENTER_ADAPTIVE },
	{ "center_autobalance",			setconfvalue,		SWM_S_CENTER_AUTOBALANCE },
	{ "center_noautostack",			setconfvalue,		SWM_S_CENTER_NOAUTOSTACK },
	{ "center_nowrap",			setconfvalue,		SWM_S_CENTER_NOWRAP },
	{ "click_to_raise",			setconfvalue,		SWM_S_CLICK_TO_RAISE },
	{ "wayland_clipboard_sync",			setconfvalue,		SWM_S_WAYLAND_CLIPBOARD_SYNC },
	{ "clock_enabled",			setconfvalue,		SWM_S_CLOCK_ENABLED },
	{ "clock_format",			setconfvalue,		SWM_S_CLOCK_FORMAT },
	{ "color_focus",			setconfcolor,		SWM_S_COLOR_FOCUS },
	{ "color_focus_free",			setconfcolor,		SWM_S_COLOR_FOCUS_FREE },
	{ "color_focus_maximized",		setconfcolor,		SWM_S_COLOR_FOCUS_MAXIMIZED },
	{ "color_focus_maximized_free",		setconfcolor,		SWM_S_COLOR_FOCUS_MAXIMIZED_FREE },
	{ "color_unfocus",			setconfcolor,		SWM_S_COLOR_UNFOCUS },
	{ "color_unfocus_free",			setconfcolor,		SWM_S_COLOR_UNFOCUS_FREE },
	{ "color_unfocus_maximized",		setconfcolor,		SWM_S_COLOR_UNFOCUS_MAXIMIZED },
	{ "color_unfocus_maximized_free",	setconfcolor,		SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE },
	{ "color_urgent",			setconfcolor,		SWM_S_COLOR_URGENT },
	{ "color_urgent_free",			setconfcolor,		SWM_S_COLOR_URGENT_FREE },
	{ "color_urgent_maximized",		setconfcolor,		SWM_S_COLOR_URGENT_MAXIMIZED },
	{ "color_urgent_maximized_free",	setconfcolor,		SWM_S_COLOR_URGENT_MAXIMIZED_FREE },
	{ "cycle_empty",			setconfvalue,		SWM_S_CYCLE_EMPTY },
	{ "cycle_visible",			setconfvalue,		SWM_S_CYCLE_VISIBLE },
	{ "dialog_ratio",			setconfvalue,		SWM_S_DIALOG_RATIO },
	{ "disable_border",			setconfvalue,		SWM_S_DISABLE_BORDER },
	{ "disable_padding",			setconfvalue,		SWM_S_DISABLE_PADDING },
	{ "focus_close",			setconfvalue,		SWM_S_FOCUS_CLOSE },
	{ "focus_close_wrap",			setconfvalue,		SWM_S_FOCUS_CLOSE_WRAP },
	{ "focus_default",			setconfvalue,		SWM_S_FOCUS_DEFAULT },
	{ "focus_mode",				setconffocusmode,	0 },
	{ "fullscreen_hide_other",		setconfvalue,		SWM_S_FULLSCREEN_HIDE_OTHER },
	{ "fullscreen_unfocus",			setconfvalue,		SWM_S_FULLSCREEN_UNFOCUS },
	{ "iconic_enabled",			setconfvalue,		SWM_S_ICONIC_ENABLED },
	{ "java_workaround",			NULL,			0 },
	{ "keyboard_mapping",			setkeymapping,		0 },
	{ "layout",				setlayout,		0 },
	{ "layout_order",			setconfvalue,		SWM_S_LAYOUT_ORDER },
	{ "max_layout_maximize",		setconfvalue,		SWM_S_MAX_LAYOUT_MAXIMIZE },
	{ "maximize_hide_bar",			setconfvalue,		SWM_S_MAXIMIZE_HIDE_BAR },
	{ "maximize_hide_other",		setconfvalue,		SWM_S_MAXIMIZE_HIDE_OTHER },
	{ "maximized_unfocus",			setconfvalue,		SWM_S_MAXIMIZED_UNFOCUS },
	{ "modkey",				setconfmodkey,		0 },
	{ "move_step",				setconfvalue,		SWM_S_MOVE_STEP },
	{ "natural_scroll",			setconfvalue,		SWM_S_NATURAL_SCROLL },
	{ "program",				setconfspawn,		0 },
	{ "quirk",				setconfquirk,		0 },
	{ "region",				setconfregion,		0 },
	{ "region_padding",			setconfvalue,		SWM_S_REGION_PADDING },
	{ "resize_step",			setconfvalue,		SWM_S_RESIZE_STEP },
	{ "screenshot_app",			NULL,			0 },
	{ "screenshot_enabled",			NULL,			0 },
	{ "session_class",			setconfsession,		SWM_S_SESSION_CLASS },
	{ "session_clipboard",			setconfvalue,		SWM_S_SESSION_CLIPBOARD },	/* gone */
	{ "session_color",			setconfsession,		SWM_S_SESSION_COLOR },
	{ "session_cpu_max",			setconfsession,		SWM_S_SESSION_CPU_MAX },
	{ "session_cpu_weight",			setconfsession,		SWM_S_SESSION_CPU_WEIGHT },
	{ "session_daemon",			setconfsession,		SWM_S_SESSION_DAEMON },
	{ "session_default",			setconfsessiondefault,	0 },
	{ "session_disk",			setconfsession,		SWM_S_SESSION_DISK },
	{ "session_env",			setconfsession,		SWM_S_SESSION_ENV },
	{ "session_gpu",			setconfsession,		SWM_S_SESSION_GPU },
	{ "session_image",			setconfsession,		SWM_S_SESSION_IMAGE },
	{ "session_home",			setconfsession,		SWM_S_SESSION_HOME },
	{ "session_initrd",			setconfsession,		SWM_S_SESSION_INITRD },
	{ "session_isolation",			setconfsession,		SWM_S_SESSION_ISOLATION },
	{ "session_jobs",			setconfsession,		SWM_S_SESSION_JOBS },
	{ "session_timeout",			setconfsession,		SWM_S_SESSION_TIMEOUT },
	{ "session_kernel",			setconfsession,		SWM_S_SESSION_KERNEL },
	{ "session_mem_high",			setconfsession,		SWM_S_SESSION_MEM_HIGH },
	{ "session_mem_max",			setconfsession,		SWM_S_SESSION_MEM_MAX },
	{ "session_mount",			setconfsession,		SWM_S_SESSION_MOUNT },
	{ "session_net",			setconfsession,		SWM_S_SESSION_NET },
	{ "session_pids_max",			setconfsession,		SWM_S_SESSION_PIDS_MAX },
	{ "session_ram",			setconfsession,		SWM_S_SESSION_RAM },
	{ "session_vcpus",			setconfsession,		SWM_S_SESSION_VCPUS },
	{ "session_resume",			setconfsession,		SWM_S_SESSION_RESUME },
	{ "session_rootfs",			setconfsession,		SWM_S_SESSION_ROOTFS },
	{ "session_share",			setconfsession,		SWM_S_SESSION_SHARE },
	{ "session_program",			setconfsession,		SWM_S_SESSION_PROGRAM },
	{ "session_disposable",			setconfsession,		SWM_S_SESSION_DISPOSABLE },
	{ "session_swap_max",			setconfsession,		SWM_S_SESSION_SWAP_MAX },
	{ "session_uid",			setconfsession,		SWM_S_SESSION_UID },
	{ "share_dir",				setconfvalue,		SWM_S_SHARE_DIR },
	{ "share_gid",				setconfvalue,		SWM_S_SHARE_GID },
	{ "snap_range",				setconfvalue,		SWM_S_SNAP_RANGE },
	{ "spawn_flags",			setconfspawnflags,	0 },
	{ "spawn_position",			setconfvalue,		SWM_S_SPAWN_ORDER },
	{ "spawn_term",				setconfvalue,		SWM_S_SPAWN_TERM },
	{ "stack_enabled",			setconfvalue,		SWM_S_STACK_ENABLED },
	{ "term_width",				setconfvalue,		SWM_S_TERM_WIDTH },
	{ "tile_gap",				setconfvalue,		SWM_S_TILE_GAP },
	{ "title_class_enabled",		setconfvalue,		SWM_S_WINDOW_CLASS_ENABLED },
	{ "title_name_enabled",			setconfvalue,		SWM_S_WINDOW_INSTANCE_ENABLED },
	{ "uniconify_order",			setconfvalue,		SWM_S_UNICONIFY_ORDER },
	{ "urgent_collapse",			setconfvalue,		SWM_S_URGENT_COLLAPSE },
	{ "urgent_enabled",			setconfvalue,		SWM_S_URGENT_ENABLED },
	{ "verbose_layout",			setconfvalue,		SWM_S_VERBOSE_LAYOUT },
	{ "viewer",				setconfviewer,		0 },
	{ "warp_focus",				setconfvalue,		SWM_S_WARP_FOCUS },
	{ "warp_pointer",			setconfvalue,		SWM_S_WARP_POINTER },
	{ "wayland_cursor_size",		setconfvalue,		SWM_S_WAYLAND_CURSOR_SIZE },
	{ "wayland_output_height",		setconfvalue,		SWM_S_WAYLAND_OUTPUT_HEIGHT },
	{ "wayland_output_width",		setconfvalue,		SWM_S_WAYLAND_OUTPUT_WIDTH },
	{ "wayland_scale",			setconfvalue,		SWM_S_WAYLAND_SCALE },
	{ "wayland_setenv",			setconfenv,		0 },
	{ "window_class_enabled",		setconfvalue,		SWM_S_WINDOW_CLASS_ENABLED },
	{ "window_instance_enabled",		setconfvalue,		SWM_S_WINDOW_INSTANCE_ENABLED },
	{ "window_name_enabled",		setconfvalue,		SWM_S_WINDOW_NAME_ENABLED },
	{ "workspace_autorotate",		setconfvalue,		SWM_S_WORKSPACE_AUTOROTATE },
	{ "workspace_clamp",			setconfvalue,		SWM_S_WORKSPACE_CLAMP },
	{ "workspace_limit",			setconfvalue,		SWM_S_WORKSPACE_LIMIT },
	{ "workspace_indicator",		setconfvalue,		SWM_S_WORKSPACE_INDICATOR },
	{ "name",				setconfvalue,		SWM_S_WORKSPACE_NAME },
	{ "focus_mark_none",			setconfvalue,		SWM_S_FOCUS_MARK_NONE },
	{ "focus_mark_normal",			setconfvalue,		SWM_S_FOCUS_MARK_NORMAL },
	{ "focus_mark_floating",		setconfvalue,		SWM_S_FOCUS_MARK_FLOATING },
	{ "focus_mark_free",			setconfvalue,		SWM_S_FOCUS_MARK_FREE },
	{ "focus_mark_maximized",		setconfvalue,		SWM_S_FOCUS_MARK_MAXIMIZED },
	{ "workspace_mark_current",		setconfvalue,		SWM_S_WORKSPACE_MARK_CURRENT },
	{ "workspace_mark_current_suffix",	setconfvalue,		SWM_S_WORKSPACE_MARK_CURRENT_SUFFIX },
	{ "workspace_mark_urgent",		setconfvalue,		SWM_S_WORKSPACE_MARK_URGENT },
	{ "workspace_mark_urgent_suffix",	setconfvalue,		SWM_S_WORKSPACE_MARK_URGENT_SUFFIX },
	{ "workspace_mark_active",		setconfvalue,		SWM_S_WORKSPACE_MARK_ACTIVE },
	{ "workspace_mark_active_suffix",	setconfvalue,		SWM_S_WORKSPACE_MARK_ACTIVE_SUFFIX },
	{ "workspace_mark_empty",		setconfvalue,		SWM_S_WORKSPACE_MARK_EMPTY },
	{ "workspace_mark_empty_suffix",	setconfvalue,		SWM_S_WORKSPACE_MARK_EMPTY_SUFFIX },
	{ "workspace_session",			setconfwssession,	0 },
	{ "stack_mark_floating",		setconfvalue,		SWM_S_STACK_MARK_FLOATING },
	{ "stack_mark_max",			setconfvalue,		SWM_S_STACK_MARK_MAX },
	{ "stack_mark_vertical",		setconfvalue,		SWM_S_STACK_MARK_VERTICAL },
	{ "stack_mark_vertical_flip",		setconfvalue,		SWM_S_STACK_MARK_VERTICAL_FLIP },
	{ "stack_mark_vertical_center",		setconfvalue,		SWM_S_STACK_MARK_VERTICAL_CENTER },
	{ "stack_mark_vertical_center_flip",	setconfvalue,		SWM_S_STACK_MARK_VERTICAL_CENTER_FLIP },
	{ "stack_mark_horizontal",		setconfvalue,		SWM_S_STACK_MARK_HORIZONTAL },
	{ "stack_mark_horizontal_flip",		setconfvalue,		SWM_S_STACK_MARK_HORIZONTAL_FLIP },
	{ "stack_mark_horizontal_center",	setconfvalue,		SWM_S_STACK_MARK_HORIZONTAL_CENTER },
	{ "stack_mark_horizontal_center_flip",	setconfvalue,		SWM_S_STACK_MARK_HORIZONTAL_CENTER_FLIP },
};

const int configopt_count = LENGTH(configopt);

/* --- conf_load / scan_config --------------------------------------------- */

/*
 * conf_load: parse a configuration file, a line read as spectrwm read it
 * (conf_lex, fparseln).
 */
int
conf_load(const char *filename)
{
	FILE		*config;

	DNPRINTF(SWM_D_CONF, "file: %s\n", filename);

	/*
	 * 1 for a file that could not be opened, -1 for one that opened
	 * and did not parse.  They are different facts and are kept
	 * apart for callers that need them apart; a backend, which only
	 * ever passes a path it was given or found, has no use for the
	 * difference and refuses to start on either.  A configuration
	 * that is simply absent never reaches here.
	 */
	if ((config = fopen(filename, "r")) == NULL) {
		warnx("conf_load: fopen: %s", filename);
		return (1);
	}
	return (conf_load_fp(config, filename));
}

/*
 * Find an option by name, case-insensitive.
 * Returns its index or -1.
 */
static int
conf_find(const char *name)
{
	int	i;

	for (i = 0; i < configopt_count; i++) {
		if (strcasecmp(configopt[i].name, name) == 0)
			return (i);
	}
	return (-1);
}

/*
 * The name half of the schema, called by conf_lex the moment the name is
 * read -- before the selector or operator.  An unknown name reports
 * "unknown option: NAME" and stops the line ahead of any grammar error.
 */
static int
conf_known(const char *name, void *arg, char **emsg)
{
	(void)arg;

	if (conf_find(name) == -1) {
		if (asprintf(emsg, "unknown option: %s", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	return (0);
}

/*
 * Key name takes value, with the selector and the operator as a config
 * line has them: the one way a key is set, for the parser and for a
 * backend setting one on its own (swm-web, from the browser).  0, or -1
 * with emsg saying what was wrong, as the parser has always said it.
 */
int
conf_set(const char *name, const char *selector, uint8_t asop,
    const char *value, char **emsg)
{
	char	*ferr = NULL;
	int	 i;

	if ((i = conf_find(name)) == -1) {
		if (asprintf(emsg, "unknown option: %s", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	if (configopt[i].func == NULL)
		return (0);
	if (configopt[i].func(asop, selector, value, configopt[i].flags,
	    &ferr)) {
		if (asprintf(emsg, "%s: %s", configopt[i].name,
		    ferr ? ferr : "error") == -1)
			*emsg = NULL;
		free(ferr);
		return (-1);
	}
	return (0);
}

/* The apply half of the schema: a parsed line's meaning. */
static int
conf_apply(const char *name, const char *selector, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	(void)arg;

	return (conf_set(name, selector, op == CONF_ASOP_ADD ? SWM_ASOP_ADD :
	    op == CONF_ASOP_SUBTRACT ? SWM_ASOP_SUBTRACT : SWM_ASOP_BASIC,
	    value, emsg));
}

/*
 * The parse itself, on a file the caller opened; it is closed here
 * either way.  A reload tears the running configuration down before
 * it re-reads, so the caller has to know the file is readable before
 * it starts, and opening it first is the only way to know that
 * without racing the answer against another process.  The grammar
 * lives in conf_lex; conf_apply gives each line its meaning.
 */
int
conf_load_fp(FILE *config, const char *filename)
{
	return (conf_lex(config, filename, conf_known, conf_apply, NULL));
}

/*
 * scan_config: search for config file in standard locations.
 *
 * Returns allocated string with path, or NULL if not found.
 */
char *
scan_config(void)
{
	struct stat	 sb;
	char		*home, *conf;
	struct passwd	*pw;

	home = getenv("HOME");
	if (home == NULL) {
		pw = getpwuid(getuid());
		if (pw)
			home = pw->pw_dir;
	}

	if (home) {
		if (asprintf(&conf, "%s/.scrotwmos.conf", home) == -1)
			err(1, "scan_config: asprintf");
		if (stat(conf, &sb) == 0)
			return (conf);
		free(conf);
	}

	if (stat("/etc/scrotwmos.conf", &sb) == 0)
		return (strdup("/etc/scrotwmos.conf"));

	return (NULL);
}
