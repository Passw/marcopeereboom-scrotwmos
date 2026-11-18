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
 * wl_f1.h -- F1 help's words (wl_panel.c draws them): the index, a row a
 * section, each a drill-down; a section opened, its page, its name on
 * top; the text sections' lines; its keys.  wl_panel.c builds the keys
 * and tutorial pages from the live bindings and About from the system;
 * no compositor here (regress/test_fscreen.c renders it as text).
 */

#ifndef SWM_WL_F1_H
#define SWM_WL_F1_H

#include "bin/swm-wl/wl_fscreen.h"

#include <stdbool.h>
#include <stddef.h>

/* The sections, in the index's order. */
#define F1_KEYS_SEC	0	/* built: every binding */
#define F1_TILING	1
#define F1_LAYOUTS	2
#define F1_STATES	3
#define F1_TUTOR_SEC	4	/* built: the steps, their keys */
#define F1_PANELS	5
#define F1_WORLDS	6
#define F1_ALERTS	7
#define F1_POWER	8
#define F1_ABOUT	9	/* built: the system's */
#define F1_SECTIONS	10

/* Section i's name, as its index row and its page's header have it. */
const char	*f1_name(int i);
/* Section i's index row: PANEL_DRILL, its name, what it holds. */
void		 f1_index_row(char *raw, size_t len, int i);
/* Section i's page header: its name in capitals. */
void		 f1_head(char *raw, size_t len, int i);
/* Text section i's line k, NULL past its end or for a built section. */
const char	*f1_text(int i, int k);
/* Text section i's lines, 0 for a built one. */
int		 f1_text_n(int i);
/* An About line: label, then value, in one column. */
void		 f1_about_row(char *raw, size_t len, const char *label,
		    const char *value);
/*
 * What F1 shows: the index, or the selected section's page open; the
 * first index row and the first page line shown; the body's lines, and
 * the open page's, its line k from text.  wl_panel.c keeps one, rows, n
 * and text set as it draws.
 */
struct f1_view {
	bool		  page;	/* sel's page open, not the index */
	int		  sel;	/* the section selected, or open */
	int		  itop;	/* the index's first row shown */
	int		  top;	/* the page's first line shown */
	int		  rows;	/* the body's lines */
	int		  n;	/* the open page's lines */
	const char	*(*text)(int k);	/* its line k, 0 <= k < n */
};

/*
 * v's body line idx, from 1, into raw: an index row; on a page, its
 * header on line 1 and its text from line 3.
 */
void		 f1_line(char *raw, size_t len, int idx,
		    const struct f1_view *v);
/* v's selected index row as f1_line numbers it, -1 on a page. */
int		 f1_sel_line(const struct f1_view *v);
/* F1's keys in v, and *state, its PANEL_*. */
const struct panel_keys	*f1_keys(const struct f1_view *v, int *state);
/*
 * d rows on the index, the selection kept in sight, or d lines on a page;
 * held at the ends.
 */
void		 f1_move(struct f1_view *v, int d);
/* A page's step for PgUp/PgDn, the index's or a page's. */
int		 f1_page_step(const struct f1_view *v);
/* The index's rows hidden above and below. */
void		 f1_index_more(const struct f1_view *v, bool *above,
		    bool *below);
/* A page that scrolls: "lines a-b of n" into raw, 0; else -1. */
int		 f1_foot(char *raw, size_t len, const struct f1_view *v);

#endif
