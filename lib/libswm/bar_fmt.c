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
 * Bar format engine — builds the status bar text from format strings.
 * Pure string formatting — no I/O, no platform calls.
 *
 * The bar_draw()/bar_print_layout()/bar_parse_markup() rendering functions
 * that turn the formatted string into pixels remain in the backend.
 */

#include "lib/libswm/swm_internal.h"

#include <strings.h>	/* strlcat, strlcpy */

/* these are config/runtime globals; will become ctx->cfg.* */
extern bool		bar_action_expand;
extern char		*bar_format;
extern char		bar_ext[];
extern char		bar_vertext[];
extern int		bar_justify;
extern int		bar_padding_horizontal;
extern bool		stack_enabled;
extern bool		iconic_enabled;
extern bool		clock_enabled;
extern char		*clock_format;
extern bool		urgent_enabled;
extern bool		urgent_collapse;
extern bool		window_class_enabled;
extern bool		window_instance_enabled;
extern bool		window_name_enabled;
extern int		workspace_limit;
extern int		bar_workspace_limit;
extern uint32_t		workspace_indicator;
extern char		*focus_mark_none;
extern char		*focus_mark_normal;
extern char		*focus_mark_floating;
extern char		*focus_mark_free;
extern char		*focus_mark_maximized;
extern char		*workspace_mark_current;
extern char		*workspace_mark_current_suffix;
extern char		*workspace_mark_urgent;
extern char		*workspace_mark_urgent_suffix;
extern char		*workspace_mark_active;
extern char		*workspace_mark_active_suffix;
extern char		*workspace_mark_empty;
extern char		*workspace_mark_empty_suffix;

/* --- Region index -------------------------------------------------------- */

int
get_region_index(struct swm_region *r)
{
	struct swm_region	*rr;
	int			 ridx;

	if (r == NULL)
		return (-1);

	if (rg_root(r))
		return (0);

	/* Dynamic regions begin at 1. */
	ridx = 1;
	TAILQ_FOREACH(rr, &r->s->rl, entry) {
		if (rr == r)
			break;
		ridx++;
	}

	if (rr == NULL)
		return (-1);

	return (ridx);
}

/* --- Version toggle ------------------------------------------------------ */

/*
 * bar_version_toggle: flip the version display in the bar.
 *
 * Matches spectrwm's version() action: bar_vertext starts empty,
 * M-S-v fills it with name/version/build, M-S-v again clears it.
 * The backend calls this, then redraws.
 */
static bool	bar_version;

void
bar_version_toggle(const char *name, const char *version, const char *build)
{
	bar_version = !bar_version;
	if (bar_version)
		snprintf(bar_vertext, SWM_BAR_MAX,
		    "%s Version: %s Build: %s", name, version, build);
	else
		strlcpy(bar_vertext, "", SWM_BAR_MAX);
}

/* --- String helpers ------------------------------------------------------ */

static void
bar_strlcat_esc(char *dst, const char *src, size_t sz, size_t *n)
{
	/* Find end of destination string */
	while (*dst != '\0' && sz != 0) {
		dst++;
		sz--;
	}

	/* Concat string and escape every '+' */
	while (*src != '\0' && sz > 1) {
		if ((*src == '+') && (sz > 2)) {
			*dst++ = '+';
			(*n)++;
			sz--;
		}
		*dst++ = *src++;
		sz--;
	}
	*dst = '\0';
}

static void
bar_replace_pad(char *tmp, size_t *limit, size_t sz)
{
	/* special case; no limit given, pad one space, instead */
	if (*limit == sz - 1)
		*limit = 1;
	snprintf(tmp, sz, "%*s", (int)*limit, " ");
}

/* --- Window content functions -------------------------------------------- */

static void
bar_window_class(char *s, size_t sz, struct swm_win *win, size_t *n)
{
	if (win && win->class_name)
		bar_strlcat_esc(s, win->class_name, sz, n);
}

static void
bar_window_instance(char *s, size_t sz, struct swm_win *win, size_t *n)
{
	if (win && win->instance_name)
		bar_strlcat_esc(s, win->instance_name, sz, n);
}

static void
bar_window_class_instance(char *s, size_t sz, struct swm_win *win, size_t *n)
{
	if (win) {
		bar_window_class(s, sz, win, n);
		strlcat(s, ":", sz);
		bar_window_instance(s, sz, win, n);
	}
}

/*
 * In spectrwm, bar_window_name() calls get_win_name(win->id) which
 * issues xcb_get_property.  In libswm, the backend pre-fills
 * win->win_name, so this is a pure read.
 */
static void
bar_window_name(char *s, size_t sz, struct swm_win *win, size_t *n)
{
	if (win && win->mapped && win->win_name)
		bar_strlcat_esc(s, win->win_name, sz, n);
}

void
bar_window_state(char *s, size_t sz, struct swm_win *win)
{
	if (win) {
		if (MAXIMIZED(win))
			strlcpy(s, focus_mark_maximized, sz);
		else if (win_free(win))
			strlcpy(s, focus_mark_free, sz);
		else if (win_floating(win) && !FULLSCREEN(win))
			strlcpy(s, focus_mark_floating, sz);
		else
			strlcpy(s, focus_mark_normal, sz);
	} else
		strlcpy(s, focus_mark_none, sz);
}

/* --- Workspace content functions ----------------------------------------- */

static void
bar_workspace_name(char *s, size_t sz, struct swm_workspace *ws, size_t *n)
{
	if (ws && ws->name)
		bar_strlcat_esc(s, ws->name, sz, n);
}

void
bar_workspace_indicator(char *s, size_t sz, struct swm_region *r)
{
	struct swm_win		*w;
	struct swm_workspace	*ws;
	int			 count = 0, i;
	char			 tmp[SWM_BAR_MAX], *mark, *suffix, *name;
	bool			 current, active, urgent, collapse;

	if (r == NULL)
		return;

	ws = RB_MIN(swm_workspace_tree, &r->s->workspaces);
	for (i = 0; i < workspace_limit; i++) {
		if (bar_workspace_limit > 0 && i >= bar_workspace_limit)
			break;

		while (ws && ws->idx < i)
			ws = RB_NEXT(swm_workspace_tree,
			    &r->s->workspaces, ws);

		urgent = false;

		if (ws && ws->idx == i) {
			current = (ws == r->ws);
			active = (TAILQ_FIRST(&ws->winlist) != NULL);
			name = ws->name;

			/* Get urgency status if needed. */
			if (workspace_indicator & SWM_WSI_LISTURGENT ||
			    workspace_indicator & SWM_WSI_MARKURGENT)
				TAILQ_FOREACH(w, &ws->winlist, entry)
					if ((urgent = win_urgent(w)))
						break;
		} else {
			current = false;
			active = false;
			name = NULL;
		}

		collapse = !(workspace_indicator & SWM_WSI_MARKCURRENT ||
		    workspace_indicator & SWM_WSI_MARKURGENT);

		if (!(current && workspace_indicator & SWM_WSI_HIDECURRENT) &&
		    ((current && workspace_indicator & SWM_WSI_LISTCURRENT) ||
		    (active && workspace_indicator & SWM_WSI_LISTACTIVE) ||
		    (!active && workspace_indicator & SWM_WSI_LISTEMPTY) ||
		    (urgent && workspace_indicator & SWM_WSI_LISTURGENT) ||
		    (name && workspace_indicator & SWM_WSI_LISTNAMED))) {
			if (count > 0)
				strlcat(s, " ", sz);

			if (current &&
			    workspace_indicator & SWM_WSI_MARKCURRENT) {
				mark = workspace_mark_current;
				suffix = workspace_mark_current_suffix;
			} else if (urgent &&
			    workspace_indicator & SWM_WSI_MARKURGENT) {
				mark = workspace_mark_urgent;
				suffix = workspace_mark_urgent_suffix;
			} else if (active &&
			    workspace_indicator & SWM_WSI_MARKACTIVE) {
				mark = workspace_mark_active;
				suffix = workspace_mark_active_suffix;
			} else if (!active &&
			    workspace_indicator & SWM_WSI_MARKEMPTY) {
				mark = workspace_mark_empty;
				suffix = workspace_mark_empty_suffix;
			} else if (!collapse) {
				mark = (char *)" ";  /* not modified */
				suffix = NULL;
			} else {
				mark = NULL;
				suffix = NULL;
			}

			if (mark)
				strlcat(s, mark, sz);

			*tmp = '\0';
			if (name && workspace_indicator & SWM_WSI_PRINTNAMES) {
				if (workspace_indicator & SWM_WSI_NOINDEXES)
					snprintf(tmp, sizeof tmp, "%s", name);
				else
					snprintf(tmp, sizeof tmp, "%d:%s",
					    i + 1, name);
			} else if (workspace_indicator & SWM_WSI_NOINDEXES)
				snprintf(tmp, sizeof tmp, "%s", " ");
			else
				snprintf(tmp, sizeof tmp, "%d", i + 1);
			strlcat(s, tmp, sz);
			if (suffix)
				strlcat(s, suffix, sz);
			count++;
		}
	}
}

void
bar_urgent(struct swm_screen *s, char *str, size_t sz)
{
	struct swm_workspace	*ws;
	struct swm_win		*win;
	int			 i;
	bool			 urgent;
	char			 b[13];

	ws = RB_MIN(swm_workspace_tree, &s->workspaces);
	for (i = 0; i < workspace_limit; i++) {
		if (bar_workspace_limit > 0 && i >= bar_workspace_limit)
			break;

		while (ws && ws->idx < i)
			ws = RB_NEXT(swm_workspace_tree, &s->workspaces, ws);

		urgent = false;
		if (ws && ws->idx == i) {
			TAILQ_FOREACH(win, &ws->winlist, entry)
				if (win_urgent(win)) {
					urgent = true;
					break;
				}
		}

		if (urgent) {
			snprintf(b, sizeof b, "%d ", i + 1);
			strlcat(str, b, sz);
		} else if (!urgent_collapse)
			strlcat(str, "- ", sz);
	}
	if (urgent_collapse && str[0])
		str[strlen(str) - 1] = '\0';
}

/* --- Format engine ------------------------------------------------------- */

/*
 * Build default format string from config booleans when bar_format is NULL.
 */
void
bar_fmt(const char *fmtexp, char *fmtnew, struct swm_region *r, size_t sz)
{
	struct swm_win		*w;

	/* if format provided, just copy the buffers */
	if (bar_format != NULL) {
		strlcpy(fmtnew, fmtexp, sz);
		return;
	}

	/* reset the output buffer */
	*fmtnew = '\0';

	strlcat(fmtnew, "+N:+I ", sz);
	if (stack_enabled)
		strlcat(fmtnew, "+S", sz);
	strlcat(fmtnew, " ", sz);

	/* only show the workspace name if there's actually one */
	if (r != NULL && r->ws != NULL && r->ws->name != NULL)
		strlcat(fmtnew, "<+D>", sz);

	/* If enabled, only show the iconic count if there are iconic wins. */
	if (iconic_enabled && r != NULL && r->ws != NULL)
		TAILQ_FOREACH(w, &r->ws->winlist, entry)
			if (HIDDEN(w)) {
				strlcat(fmtnew, "{+M}", sz);
				break;
			}

	strlcat(fmtnew, "+3<", sz);

	if (clock_enabled) {
		strlcat(fmtnew, fmtexp, sz);
		strlcat(fmtnew, "+4<", sz);
	}

	/* bar_urgent already adds the space before the last asterisk */
	if (urgent_enabled)
		strlcat(fmtnew, (urgent_collapse ? "*+U*+4<" : "* +U*+4<"),
		    sz);

	if (window_class_enabled) {
		strlcat(fmtnew, "+C", sz);
		if (!window_instance_enabled)
			strlcat(fmtnew, "+4<", sz);
	}

	/* checks needed by the colon and floating strlcat(3) calls below */
	if (r != NULL && r->ws != NULL && r->ws->focus != NULL) {
		if (window_instance_enabled) {
			if (window_class_enabled)
				strlcat(fmtnew, ":", sz);
			strlcat(fmtnew, "+T+4<", sz);
		}
		if (window_name_enabled) {
			if (ABOVE(r->ws->focus) || MAXIMIZED(r->ws->focus))
				strlcat(fmtnew, "+F ", sz);
			strlcat(fmtnew, "+64W ", sz);
		}
	}

	/* finally add the action script output and the version */
	strlcat(fmtnew, "+4<+A+4<+V", sz);
}

/*
 * Expand strftime sequences in the format string.
 */
void
bar_fmt_expand(char *fmtexp, size_t sz)
{
	char			*fmt = NULL;
	size_t			 len;
	struct tm		 tm;
	time_t			 tmt;

	/* start by grabbing the current time and date */
	time(&tmt);
	localtime_r(&tmt, &tm);

	/* figure out what to expand */
	if (bar_format != NULL)
		fmt = bar_format;
	else if (bar_format == NULL && clock_enabled)
		fmt = clock_format;
	/* if nothing to expand bail out */
	if (fmt == NULL) {
		*fmtexp = '\0';
		return;
	}

	/* copy as-is, just in case the format shouldn't be expanded below */
	strlcpy(fmtexp, fmt, sz);
	/* finally pass the string through strftime(3) */
#ifndef SWM_DENY_CLOCK_FORMAT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
	if ((len = strftime(fmtexp, sz, fmt, &tm)) == 0)
		warnx("format too long");
#pragma GCC diagnostic pop
	fmtexp[len] = '\0';
#endif
}

/* --- Format sequence dispatch -------------------------------------------- */

/*
 * Replace a single +X format sequence starting at *fmt.
 * Returns pointer to the next character after the consumed sequence.
 */
static char *
bar_replace_seq(char *fmt, char *fmtrep, struct swm_region *r, size_t *offrep,
    size_t sz)
{
	struct swm_win		*w, *cfw;
	char			*ptr, *cur = fmt;
	char			 tmp[SWM_BAR_MAX];
	int			 size, num;
	size_t			 len, limit;
	int			 pre_padding = 0;
	int			 post_padding = 0;
	int			 padding_len = 0;

	/* Reset replace buffer. */
	memset(tmp, 0, sizeof tmp);

	cur++;
	/* determine if pre-padding is requested */
	if (*cur == '_') {
		pre_padding = 1;
		cur++;
	}

	/* get number, if any */
	size = 0;
	if (sscanf(cur, "%d%n", &num, &size) == 1 && num > 0 &&
	    (size_t)num < sizeof tmp)
		limit = num;
	else
		limit = sizeof tmp - 1;

	cur += size;

	/* determine if post padding is requested */
	if (*cur == '_') {
		post_padding = 1;
		cur++;
	}

	if (r->s->focus && win_free(r->s->focus) && r->s->r_focus == r)
		cfw = r->s->focus;
	else
		cfw = r->ws->focus;

	/* character sequence */
	switch (*cur) {
	case '+':
		strlcpy(tmp, "++", sizeof tmp);
		limit++;
		break;
	case '<':
		bar_replace_pad(tmp, &limit, sizeof tmp);
		break;
	case 'A':
		if (bar_action_expand)
			snprintf(tmp, sizeof tmp, "%s", bar_ext);
		else
			bar_strlcat_esc(tmp, bar_ext, sizeof tmp, &limit);
		break;
	case 'C':
		bar_window_class(tmp, sizeof tmp, cfw, &limit);
		break;
	case 'D':
		bar_workspace_name(tmp, sizeof tmp, r->ws, &limit);
		break;
	case 'F':
		bar_window_state(tmp, sizeof tmp, cfw);
		break;
	case 'I':
		snprintf(tmp, sizeof tmp, "%d", r->ws->idx + 1);
		break;
	case 'L':
		bar_workspace_indicator(tmp, sizeof tmp, r);
		break;
	case 'M':
		num = 0;
		TAILQ_FOREACH(w, &r->ws->winlist, entry)
			if (HIDDEN(w))
				++num;
		snprintf(tmp, sizeof tmp, "%d", num);
		break;
	case 'N':
		snprintf(tmp, sizeof tmp, "%d", r->s->idx + 1);
		break;
	case 'P':
		bar_window_class_instance(tmp, sizeof tmp, cfw, &limit);
		break;
	case 'R':
		snprintf(tmp, sizeof tmp, "%d", get_region_index(r));
		break;
	case 'S':
		snprintf(tmp, sizeof tmp, "%s", r->ws->stacker);
		break;
	case 'T':
		bar_window_instance(tmp, sizeof tmp, cfw, &limit);
		break;
	case 'U':
		bar_urgent(r->s, tmp, sizeof tmp);
		break;
	case 'V':
		snprintf(tmp, sizeof tmp, "%s", bar_vertext);
		break;
	case 'w':
		num = 0;
		TAILQ_FOREACH(w, &r->ws->winlist, entry)
			++num;
		snprintf(tmp, sizeof tmp, "%d", num);
		break;
	case 'W':
		bar_window_name(tmp, sizeof tmp, cfw, &limit);
		break;
	default:
		/* Unknown character sequence or EOL; copy as-is. */
		strlcpy(tmp, fmt, cur - fmt + 2);
		break;
	}

	len = strlen(tmp);

	/* calculate the padding lengths */
	padding_len = limit - len;
	if (padding_len > 0) {
		limit = len;

		if (pre_padding)
			pre_padding = padding_len / (pre_padding +
			    post_padding);
		if (post_padding)
			post_padding = padding_len - pre_padding;
	} else {
		pre_padding = 0;
		post_padding = 0;
	}

	/* do pre padding */
	while (pre_padding-- > 0) {
		if (*offrep >= sz - 1)
			break;
		fmtrep[(*offrep)++] = ' ';
	}

	ptr = tmp;
	while (limit-- > 0) {
		if (*offrep >= sz - 1)
			break;
		fmtrep[(*offrep)++] = *ptr++;
	}

	/* do post padding */
	while (post_padding-- > 0) {
		if (*offrep >= sz - 1)
			break;
		fmtrep[(*offrep)++] = ' ';
	}

	if (*cur != '\0')
		cur++;

	return (cur);
}

/*
 * Replace all +X format sequences in a format string.
 */
void
bar_replace(char *fmt, char *fmtrep, struct swm_region *r, size_t sz)
{
	size_t		 off;
	char		*s;

	off = 0;
	while (*fmt != '\0') {
		if (*fmt != '+') {
			/* skip ordinary characters */
			if (off >= sz - 1)
				break;
			fmtrep[off++] = *fmt++;
			continue;
		}

		/* Find the first character after the padding */
		s = fmt + 1;
		while ((*s == '_') || ((*s >= '0') && (*s <= '9')))
			s++;

		if ((bar_action_expand) && (*s == 'A')) {
			/* skip this character sequence */
			fmt = s + 1;
			continue;
		}

		/* character sequence found; replace it */
		fmt = bar_replace_seq(fmt, fmtrep, r, &off, sz);
		if (off >= sz - 1)
			break;
	}

	fmtrep[off] = '\0';
}

/*
 * Like bar_replace(), but only expands the +A (bar_action) sequence,
 * leaving every other sequence untouched for a later bar_replace() pass.
 * Used when bar_action_expand is set, so that the external script's raw
 * output (which may itself contain '+' sequences) isn't reinterpreted.
 */
void
bar_replace_action(char *fmt, char *fmtact, struct swm_region *r, size_t sz)
{
	size_t		 off;
	char		*s;

	off = 0;
	while (*fmt != '\0') {
		if (*fmt != '+') {
			/* skip ordinary characters */
			if (off >= sz - 1)
				break;
			fmtact[off++] = *fmt++;
			continue;
		}

		/* Find the first character after the padding */
		s = fmt + 1;
		while ((*s == '_') || ((*s >= '0') && (*s <= '9')))
			s++;

		if (*s == 'A') {
			/* Replace the action script character sequence */
			fmt = bar_replace_seq(fmt, fmtact, r, &off, sz);
			if (off >= sz - 1)
				break;
		} else {
			/* Copy '+' and the next character */
			if (off >= sz - 1)
				break;
			fmtact[off++] = *fmt++;
			if (*fmt != '\0') {
				if (off >= sz - 1)
					break;
				fmtact[off++] = *fmt++;
			}
		}
	}

	fmtact[off] = '\0';
}

/* --- Bar sections ---------------------------------------------------------
 *
 * bsect/numsect/maxsect are private to this file (static); the backend
 * reaches the current section array via bar_get_sections().  Kept
 * distinct from any placeholder globals a backend may still carry for
 * the pre-extraction stub (e.g. main.c's `bsect`), since those have
 * external linkage and must not collide with these.
 */
static struct bar_section	*bsect = NULL;
static int			 maxsect = 0;
static int			 numsect = 0;

/*
 * Split a formatted bar string on "+|" section markers into bsect[].
 * Each section may carry a weight and justification/fit-to-text modifier,
 * e.g. "+|2L" (weight 2, left justified) or "+|T" (fit to text width).
 */
void
bar_split_format(char *format)
{
	char	*src, *dst;
	int	 i = 0;

	/* Count the number of sections in format */
	numsect = 1;
	src = format;
	while (*src != '\0') {
		if ((*src == '+') && (*(src + 1) == '+'))
			src++;
		else if ((*src == '+') && (*(src + 1) == '|')) {
			if (src != format)
				numsect++;
			src++;
		}
		src++;
	}

	/* Allocate the data structures for the bar sections */
	if (numsect > maxsect) {
		free(bsect);
		bsect = calloc(numsect, sizeof(struct bar_section));
		if (bsect == NULL)
			err(1, "bar_split_format: calloc");
		maxsect = numsect;
	}

	/* Defaults for first section */
	bsect[0].weight = 1;
	bsect[0].justify = bar_justify;

	/* split format into sections */
	src = format;
	dst = bsect[0].fmtsplit;
	while (*src != '\0') {
		if ((*src == '+') && (*(src + 1) == '+')) {
			*dst++ = *src++;
			*dst++ = *src++;
		} else if ((*src == '+') && (*(src + 1) == '|')) {
			if (src != format)
				i++;
			if (i == numsect)
				break;

			*dst = '\0';
			dst = bsect[i].fmtsplit;
			src += 2;

			/* Set weight and justification */
			bsect[i].weight = (int)strtol(src, NULL, 10);
			if (bsect[i].weight == 0)
				bsect[i].weight = 1;

			while ((*src >= '0') && (*src <= '9'))
				src++;

			bsect[i].fit_to_text = false;
			if (*src == 'T') {
				bsect[i].fit_to_text = true;
				src++;
			} else if (*src == 'L') {
				bsect[i].justify = SWM_BAR_JUSTIFY_LEFT;
				src++;
			} else if (*src == 'C') {
				bsect[i].justify = SWM_BAR_JUSTIFY_CENTER;
				src++;
			} else if (*src == 'R') {
				bsect[i].justify = SWM_BAR_JUSTIFY_RIGHT;
				src++;
			} else
				bsect[i].justify = bar_justify;
		} else
			*dst++ = *src++;
	}
	while (*src != '\0')
		*dst++ = *src++;

	*dst = '\0';
}

/*
 * Return the section array produced by the most recent bar_split_format(),
 * along with its element count in *n.
 */
struct bar_section *
bar_get_sections(int *n)
{
	*n = numsect;
	return (bsect);
}

/*
 * bar_expand_format: Run the full format expansion pipeline.
 *
 * strftime → bar_fmt → bar_replace_action (if bar_action_expand) →
 * bar_split_format → bar_replace per section.
 *
 * After this call, bar_get_sections() returns sections with fmtrep[]
 * ready for text measurement and rendering.
 */
void
bar_expand_format(struct swm_region *r)
{
	struct bar_section	*bs;
	char			 fmtexp[SWM_BAR_MAX];
	char			 fmtnew[SWM_BAR_MAX];
	char			 fmtact[SWM_BAR_MAX * 2];
	int			 i, n;

	bar_fmt_expand(fmtexp, sizeof(fmtexp));
	bar_fmt(fmtexp, fmtnew, r, sizeof(fmtnew));

	if (bar_action_expand) {
		bar_replace_action(fmtnew, fmtact, r, sizeof(fmtact));
		bar_split_format(fmtact);
	} else
		bar_split_format(fmtnew);

	bs = bar_get_sections(&n);
	for (i = 0; i < n; i++)
		bar_replace(bs[i].fmtsplit, bs[i].fmtrep, r,
		    sizeof(bs[i].fmtrep));
}

/*
 * bar_layout_sections: Distribute available width among sections and
 * position them left-to-right.
 *
 * avail_width is the bar content area width (total bar width minus
 * borders).  Each section must already have text_width set by the
 * backend's font measurement pass.
 *
 * On return, each section's start, width, and text_start are set.
 */
void
bar_layout_sections(int avail_width)
{
	struct bar_section	*bs;
	int			 i, j, n, space, remain, weight, xpos;

	bs = bar_get_sections(&n);

	space = avail_width - 2 * bar_padding_horizontal;
	if (space < 0)
		space = 0;
	weight = 0;

	/* Fit-to-text sections claim their width first. */
	for (i = 0; i < n; i++) {
		if (bs[i].fit_to_text) {
			bs[i].width = bs[i].text_width + 2 * SWM_BAR_OFFSET;
			space -= bs[i].width;
		} else
			weight += bs[i].weight;
	}

	/* Distribute remaining space proportionally by weight. */
	if (space < 0)
		space = 0;
	remain = space;
	j = -1;
	for (i = 0; i < n; i++) {
		if (!bs[i].fit_to_text && weight > 0) {
			bs[i].width = bs[i].weight * space / weight;
			remain -= bs[i].width;
			j = i;
		}
	}
	/* Give rounding remainder to the last weighted section. */
	if (j != -1)
		bs[j].width += remain;

	/* Position sections and justify text within each. */
	xpos = bar_padding_horizontal;
	for (i = 0; i < n; i++) {
		bs[i].start = xpos;

		if (bs[i].fit_to_text) {
			bs[i].text_start = bs[i].start + SWM_BAR_OFFSET;
		} else {
			switch (bs[i].justify) {
			case SWM_BAR_JUSTIFY_RIGHT:
				bs[i].text_start = bs[i].start +
				    bs[i].width - bs[i].text_width -
				    SWM_BAR_OFFSET;
				break;
			case SWM_BAR_JUSTIFY_CENTER:
				bs[i].text_start = bs[i].start +
				    (bs[i].width - bs[i].text_width) / 2;
				break;
			case SWM_BAR_JUSTIFY_LEFT:
			default:
				bs[i].text_start = bs[i].start +
				    SWM_BAR_OFFSET;
				break;
			}
		}

		/* Don't overflow text to the left. */
		if (bs[i].text_start < bs[i].start + SWM_BAR_OFFSET)
			bs[i].text_start = bs[i].start + SWM_BAR_OFFSET;

		xpos += bs[i].width;
	}
}

/*
 * bar_focus_state: Determine which color set to use for the bar.
 */
enum bar_focus
bar_focus_state(struct swm_region *r)
{
	if (win_free(r->s->focus) && r->s->r_focus == r)
		return (BAR_FOCUS_FREE);
	if (ws_focused(r->ws))
		return (BAR_FOCUS_NORMAL);
	return (BAR_FOCUS_UNFOCUSED);
}
