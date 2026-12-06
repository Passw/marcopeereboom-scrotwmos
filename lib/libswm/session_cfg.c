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
 * session_cfg — config handlers for session and workspace-session mapping.
 *
 * session_lookup/session_find_or_create manage the per-screen session
 * list.  setconfwssession maps workspaces to sessions.  The main
 * setconfsession handler lives in the backend (swm-wl's stubs.c):
 * swm-x11 ignores the session_* keys, and keeps workspace_session and
 * session_default as names it routes nothing through.
 */

#include "lib/libswm/swm_internal.h"

#include <err.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>


/* --- viewer lines ------------------------------------------------------- */

/* No daemon holds a viewer line: a reload's parse sets them again. */
static void
viewers_clear(struct swm_screen *s)
{
	int	i;

	for (i = 0; i < s->nviewers; i++) {
		free(s->viewers[i].type);
		free(s->viewers[i].shape);
	}
	s->nviewers = 0;
}

/*
 * viewer[type] = shape: type a MIME type, its major type and a star
 * after the slash, or a star alone; one line for each type.  Which
 * sessions start the shape is theirs to say (session_disposable): a file
 * of a session that does not list it opens nowhere.
 */
int
setconfviewer(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_screen	*s;
	const char		*c;
	int			 i, j;

	(void)flags;
	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);
	if (selector == NULL || selector[0] == '\0' ||
	    strlen(selector) >= SWM_VIEWER_TYPE_MAX) {
		ALLOCSTR(emsg, "viewer needs a [type] of under %d bytes",
		    SWM_VIEWER_TYPE_MAX);
		return (1);
	}
	for (c = selector; *c != '\0'; c++)
		if (*c <= ' ' || *c > '~') {
			ALLOCSTR(emsg, "viewer[%s]: a type has no space or "
			    "control byte", selector);
			return (1);
		}
	if (strcmp(selector, "*") != 0 && ((c = strchr(selector, '/')) ==
	    NULL || c == selector || c[1] == '\0' ||
	    (strchr(c + 1, '*') != NULL && strcmp(c + 1, "*") != 0) ||
	    memchr(selector, '*', (size_t)(c - selector)) != NULL)) {
		ALLOCSTR(emsg, "viewer[%s]: a type is major/minor, major/* "
		    "or *", selector);
		return (1);
	}
	if (value == NULL || value[0] == '\0' ||
	    strlen(value) >= SWM_SESSION_NAME_MAX) {
		ALLOCSTR(emsg, "viewer[%s] needs a shape", selector);
		return (1);
	}
	if (ctx == NULL)
		return (0);
	for (i = 0; i < ctx->num_screens; i++) {
		s = ctx->screens[i];
		for (j = 0; j < s->nviewers; j++)
			if (strcasecmp(s->viewers[j].type, selector) == 0)
				break;
		if (j < s->nviewers) {
			ALLOCSTR(emsg, "viewer[%s] given twice", selector);
			return (1);
		}
		if (s->nviewers >= SWM_VIEWERS_MAX) {
			ALLOCSTR(emsg, "too many viewer lines (max %d)",
			    SWM_VIEWERS_MAX);
			return (1);
		}
		if ((s->viewers[j].type = strdup(selector)) == NULL ||
		    (s->viewers[j].shape = strdup(value)) == NULL)
			err(1, "setconfviewer: strdup");
		s->nviewers++;
	}
	return (0);
}

/*
 * The shape a file of type opens in: its own line, else its major
 * type's line, else the star's; NULL with none.  type is the session's claim,
 * matched and never read further.
 */
const char *
viewer_pick(struct swm_screen *s, const char *type)
{
	const char	*slash = strchr(type, '/');
	int		 i, best = -1, rank = 0, r;

	for (i = 0; i < s->nviewers; i++) {
		const char	*vt = s->viewers[i].type;
		size_t		 n = strlen(vt);

		if (strcasecmp(vt, type) == 0)
			r = 3;
		else if (slash != NULL && n == (size_t)(slash - type) + 2 &&
		    strncasecmp(vt, type, (size_t)(slash - type) + 1) == 0 &&
		    vt[n - 1] == '*')
			r = 2;
		else if (strcmp(vt, "*") == 0)
			r = 1;
		else
			continue;
		if (r > rank) {
			rank = r;
			best = i;
		}
	}
	return (best < 0 ? NULL : s->viewers[best].shape);
}

/* --- session lookup / create -------------------------------------------- */

struct swm_session *
session_lookup(struct swm_screen *s, const char *name)
{
	struct swm_session	*ss;

	if (name == NULL)
		return (NULL);

	TAILQ_FOREACH(ss, &s->sessions, entry) {
		if (strcasecmp(ss->name, name) == 0)
			return (ss);
	}
	return (NULL);
}

struct swm_session *
session_find_or_create(struct swm_screen *s, const char *name, char **emsg)
{
	struct swm_session	*ss;

	if (name == NULL || name[0] == '\0') {
		ALLOCSTR(emsg, "missing session name");
		return (NULL);
	}

	if (strlen(name) >= SWM_SESSION_NAME_MAX) {
		ALLOCSTR(emsg, "session name too long: %s", name);
		return (NULL);
	}

	ss = session_lookup(s, name);
	if (ss != NULL)
		return (ss);

	ss = calloc(1, sizeof(*ss));
	if (ss == NULL)
		err(1, "session_find_or_create: calloc");

	strlcpy(ss->name, name, sizeof(ss->name));
	ss->isolation = SWM_SESSION_NONE;
	ss->net = SWM_SESSION_NET_NONE;
	/*
	 * "host" is reserved: a workspace or the default that names it
	 * spawns on the host, with no daemon and no isolation.  Marked
	 * here so every path that resolves the name -- workspace_session
	 * and session_default alike -- sees the same host.
	 */
	if (strcasecmp(name, SWM_SESSION_HOST_NAME) == 0)
		ss->host = 1;

	TAILQ_INSERT_TAIL(&s->sessions, ss, entry);
	return (ss);
}

/* --- workspace-session mapping ------------------------------------------ */

/*
 * workspace_session[N] = session_name
 *
 * Maps workspace N to the named session.  Windows on workspaces with
 * different sessions cannot be moved between them.
 */
int
setconfwssession(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_workspace	*ws;
	struct swm_session	*ss;
	char			*ep;
	long			 val;
	int			 i, ws_id;

	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (selector == NULL || selector[0] == '\0') {
		ALLOCSTR(emsg, "workspace_session requires [N] selector");
		return (1);
	}

	errno = 0;
	val = strtol(selector, &ep, 10);
	if (selector == ep || *ep != '\0' || errno == ERANGE ||
	    val < 1 || val > workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %s", selector);
		return (1);
	}
	ws_id = (int)val - 1;

	if (value == NULL || value[0] == '\0') {
		ALLOCSTR(emsg, "missing session name");
		return (1);
	}

	if (ctx == NULL)
		return (0);

	for (i = 0; i < ctx->num_screens; i++) {
		ss = session_find_or_create(ctx->screens[i], value, emsg);
		if (ss == NULL)
			return (1);
		ws = get_workspace(ctx->screens[i], ws_id);
		if (ws != NULL)
			ws->session = ss;
	}

	return (0);
}

/*
 * session_default = session_name
 *
 * The session a workspace with no workspace_session routes its spawns
 * through -- host, a container, or a vm.  With none set, an unnamed
 * workspace spawns nothing: the routing refuses rather than guess.  The
 * name resolves like workspace_session's, "host" included.
 */
int
setconfsessiondefault(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_session	*ss;
	int			 i;

	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (selector != NULL && selector[0] != '\0') {
		ALLOCSTR(emsg, "session_default takes no [selector]");
		return (1);
	}

	if (value == NULL || value[0] == '\0') {
		ALLOCSTR(emsg, "missing session name");
		return (1);
	}

	if (ctx == NULL)
		return (0);

	for (i = 0; i < ctx->num_screens; i++) {
		ss = session_find_or_create(ctx->screens[i], value, emsg);
		if (ss == NULL)
			return (1);
		ctx->screens[i]->session_default = ss;
	}

	return (0);
}

/*
 * The session a spawn on this workspace routes through: the workspace's
 * own if it names one, otherwise the screen's session_default (host, a
 * container, or a vm).  NULL means neither is set -- the caller must
 * refuse the spawn, never guess.  Whether the result forks on the host
 * is the caller's read of ss->host; this only resolves which session.
 */
struct swm_session *
ws_spawn_session(struct swm_workspace *ws)
{
	if (ws == NULL)
		return (NULL);
	if (ws->session != NULL)
		return (ws->session);
	/* The workspace knows its screen; a caller cannot pair them wrong. */
	return (ws->s->session_default);
}

/*
 * Clip a window rect to the frame bounds, in place.  Returns 1 if a
 * non-empty overlap remains, 0 if the rect is wholly outside.  The
 * frame is a session's whole composited screen; a window's tiled rect
 * can fall partly (or wholly) outside it when the layout, output, or
 * bar changed and the guest has not yet repainted at the new size.
 * Showing the overlap beats skipping the window to black.
 */
int
swm_frame_clip(int *x, int *y, int *w, int *h, int fw, int fh)
{
	int	x0, y0, x1, y1;

	if (fw <= 0 || fh <= 0 || *w <= 0 || *h <= 0)
		return (0);

	x0 = *x < 0 ? 0 : *x;
	y0 = *y < 0 ? 0 : *y;
	x1 = *x + *w;
	y1 = *y + *h;
	if (x1 > fw)
		x1 = fw;
	if (y1 > fh)
		y1 = fh;
	if (x1 <= x0 || y1 <= y0)
		return (0);	/* no overlap */

	*x = x0;
	*y = y0;
	*w = x1 - x0;
	*h = y1 - y0;
	return (1);
}

/* --- init / cleanup ----------------------------------------------------- */

void
session_cfg_init(struct swm_screen *s)
{
	TAILQ_INIT(&s->sessions);
}

void
session_cfg_cleanup(struct swm_screen *s)
{
	struct swm_session	*ss;
	int			 i;

	while ((ss = TAILQ_FIRST(&s->sessions)) != NULL) {
		TAILQ_REMOVE(&s->sessions, ss, entry);
		free(ss->rootfs);
		free(ss->image);
		free(ss->home);
		free(ss->daemon_path);
		free(ss->kernel);
		free(ss->initrd);
		free(ss->disk);
		for (i = 0; i < ss->nmounts; i++) {
			free(ss->mounts[i].src);
			free(ss->mounts[i].dst);
		}
		for (i = 0; i < ss->nenvp; i++)
			free(ss->envp[i]);
		free(ss->program);
		for (i = 0; i < ss->nshapes; i++)
			free(ss->shapes[i]);
		free(ss);
	}
	/* The default pointed into the list just freed. */
	s->session_default = NULL;
	viewers_clear(s);
}

/*
 * Config reload: re-parsing appends to mounts/envp, so a reload
 * would duplicate them until the limits turn a valid config into a
 * parse error.  Zero the counts WITHOUT freeing — a launched session
 * daemon still references the strings — and clear workspace
 * assignments for the re-parse to restore.  Session topology changes
 * (daemons, isolation, caps) need a compositor restart; the launched
 * sessions keep their launch-time settings.
 */
void
session_cfg_reload_reset(struct swm_screen *s)
{
	struct swm_session	*ss;
	struct swm_workspace	*ws;
	int			 i;

	TAILQ_FOREACH(ss, &s->sessions, entry) {
		ss->nmounts = 0;
		ss->nenvp = 0;
		/* The re-parse restores them; a reload that drops one: none. */
		ss->jobs = 0;
		ss->timeout = 0;
		/* No daemon holds these: the re-parse sets them again. */
		for (i = 0; i < ss->nshapes; i++)
			free(ss->shapes[i]);
		ss->nshapes = 0;
		free(ss->program);
		ss->program = NULL;
	}
	/* The re-parse restores it; a reload that drops it clears it. */
	s->session_default = NULL;
	viewers_clear(s);
	/*
	 * workspace_lookup, not get_workspace: the getter creates
	 * workspaces on demand, and a reload would materialize all
	 * SWM_WS_MAX of them into the bar's listempty view.
	 */
	for (i = 0; i < SWM_WS_MAX; i++) {
		ws = workspace_lookup(s, i);
		if (ws != NULL)
			ws->session = NULL;
	}
}
