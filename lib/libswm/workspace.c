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
 * Workspace data model — RB tree, create/destroy, lookup.
 * Pure logic — no I/O, no platform calls.
 *
 * Action handlers (switchws, cyclews, etc.) that interleave data model
 * changes with backend side effects (map/unmap, EWMH property updates,
 * stacking, pointer warp) are not in this file.  They belong in the
 * glue layer (swm.c / backend) once the ops interface is complete.
 */

#include "lib/libswm/swm_internal.h"

/* --- RB tree ------------------------------------------------------------- */

int
workspace_cmp(struct swm_workspace *ws1, struct swm_workspace *ws2)
{
	if (ws1->idx < ws2->idx)
		return (-1);
	if (ws1->idx > ws2->idx)
		return (1);
	return (0);
}

RB_GENERATE(swm_workspace_tree, swm_workspace, entry, workspace_cmp);

/* --- Lookup -------------------------------------------------------------- */

struct swm_workspace *
workspace_lookup(struct swm_screen *s, int id)
{
	struct swm_workspace	ws;

	ws.idx = id;

	return (RB_FIND(swm_workspace_tree, &s->workspaces, &ws));
}

/* --- Create / destroy ---------------------------------------------------- */

/*
 * Allocate, initialize, and insert a new workspace with the given id.
 * Initializes layout state by calling l_config(ws, STACKINIT) on each
 * layout that has a config function.
 */
struct swm_workspace *
workspace_insert(struct swm_screen *s, int id)
{
	struct swm_workspace	*ws;

	int				i;

	if ((ws = calloc(1, sizeof(struct swm_workspace))) == NULL)
		err(1, "workspace_insert: calloc");

	ws->s = s;
	ws->idx = id;
	ws->name = NULL;
	ws->bar_enabled = true;
	ws->prev_layout = NULL;
	ws->focus = NULL;
	ws->focus_raise = NULL;
	ws->r = NULL;
	ws->old_r = NULL;
	ws->rotation = SWM_ROTATION_DEFAULT;
	TAILQ_INIT(&ws->winlist);

	ws->stacker_len = (stack_mark_maxlen > 1) ? stack_mark_maxlen : 64;
	ws->stacker = calloc(ws->stacker_len, sizeof(char));
	if (ws->stacker == NULL)
		err(1, "workspace_insert: stacker calloc");
	ws->stacker[0] = '\0';

	for (i = 0; i < SWM_STACK_COUNT; i++)
		if (layouts[i].l_config != NULL)
			layouts[i].l_config(ws, SWM_ARG_ID_STACKINIT);
	ws->cur_layout = &layouts[0];

	if (RB_INSERT(swm_workspace_tree, &s->workspaces, ws))
		/* An entry already exists. */
		errx(1, "workspace_insert: RB_INSERT");

	return (ws);
}

void
workspace_remove(struct swm_workspace *ws)
{
	RB_REMOVE(swm_workspace_tree, &ws->s->workspaces, ws);
	free(ws->name);
	free(ws->stacker);
	free(ws);
}

/* --- Get / create -------------------------------------------------------- */

/* Get an existing workspace, or create one if it doesn't exist. */
struct swm_workspace *
get_workspace(struct swm_screen *s, int id)
{
	struct swm_workspace	*ws;

	/* Hard limit. */
	if (id >= SWM_WS_MAX || id < -1)
		return (NULL);

	if ((ws = workspace_lookup(s, id)) == NULL)
		ws = workspace_insert(s, id);

	return (ws);
}

/*
 * The workspace a cycle from ws lands on, id one of SWM_ARG_ID_CYCLEWS_*:
 * up or down, around; an empty one is passed by unless cycle_empty or
 * the id takes all, one shown on a region unless cycle_visible.  *mv
 * whether the id moves the focused window along.  NULL: none but ws.
 */
struct swm_workspace *
ws_cycle(struct swm_screen *s, struct swm_workspace *ws, int id, bool *mv)
{
	struct swm_workspace	*nws = NULL;
	int			 i;
	bool			 allowempty = false;

	*mv = false;
	for (i = 0; i < workspace_limit; i++) {
		switch (id) {
		case SWM_ARG_ID_CYCLEWS_MOVE_UP:
			*mv = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_UP_ALL:
			allowempty = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_UP:
			nws = get_workspace(s, (ws->idx + i + 1) %
			    workspace_limit);
			break;
		case SWM_ARG_ID_CYCLEWS_MOVE_DOWN:
			*mv = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_DOWN_ALL:
			allowempty = true;
			/* FALLTHROUGH */
		case SWM_ARG_ID_CYCLEWS_DOWN:
			nws = get_workspace(s, (workspace_limit + ws->idx -
			    i - 1) % workspace_limit);
			break;
		default:
			return (NULL);
		}
		if (nws == NULL)
			return (NULL);
		if (!allowempty && !cycle_empty && TAILQ_EMPTY(&nws->winlist))
			continue;
		if (!cycle_visible && nws->r)
			continue;
		break;
	}
	return (nws != ws ? nws : NULL);
}
