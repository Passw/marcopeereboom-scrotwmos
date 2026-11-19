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
 * wl_f4.h -- F4's words (wl_panel.c draws them): the guru's alerts, those
 * waiting and the lost line, then those continued this boot.  A row each,
 * PANEL_DRILL first: Enter opens it.  Under the rows, the selected one's
 * what to do.  Opened, the alert in full: what happened, what to do, its
 * session, status, count, where its log is, then its code taken apart.
 * No compositor in them (regress/test_fscreen.c renders them).
 */

#ifndef SWM_WL_F4_H
#define SWM_WL_F4_H

#include "bin/swm-wl/guru_set.h"	/* struct guru_alert */
#include "bin/swm-wl/wl_fscreen.h"

#include <stdbool.h>
#include <stddef.h>

#define F4_RAW		256
#define F4_DLINES	15	/* an alert opened: its lines */

/* An alert opened: its lines. */
struct f4_text {
	int	n;
	char	line[F4_DLINES][F4_RAW];
};

/* The alerts as guru_list gives them: alert i into *a; 0 past the last. */
typedef int	(*f4_list_fn)(int i, struct guru_alert *a, bool *waiting);

/*
 * The list's columns past status, by what its alerts fill: count when one
 * came more than once, session as wide as the widest name when one has a
 * name.  A row with no name shows "system" there.
 */
struct f4_cols {
	bool	count;
	int	name;	/* the session column's width; 0 none */
};

/* The columns the alerts in list fill, into *c. */
void	f4_cols(struct f4_cols *c, f4_list_fn list);
/* The list's header: c's columns. */
void	f4_head(char *raw, size_t len, const struct f4_cols *c);
/*
 * An alert's row: status, c's columns, what happened, a GPU's alert its
 * GPU first, so two GPUs' alerts of one code differ.
 */
void	f4_row(char *raw, size_t len, const struct guru_alert *a,
	    bool waiting, const struct f4_cols *c);
/* No alert this boot: the body's one line. */
void	f4_none(char *raw, size_t len);
/*
 * Under the rows: what to do about a, byol's words on a byol, its words
 * under c's what happened.
 */
void	f4_todo(char *raw, size_t len, const struct guru_alert *a, bool byol,
	    const struct f4_cols *c);
/* a opened, into t. */
void	f4_detail(struct f4_text *t, const struct guru_alert *a, bool waiting,
	    bool byol);

/* *a and *waiting as list has them now; its place, or -1 gone. */
int	f4_find(struct guru_alert *a, bool *waiting, f4_list_fn list);
/*
 * The selection's place now: *pick's when picked and list has it,
 * however the rows moved; else sel, held to the rows.
 */
int	f4_place(struct guru_alert *pick, bool picked, int sel,
	    f4_list_fn list);

/* F4's own keys (wl_fscreen.h): on the list; opened, none of its own. */
extern const struct panel_keys	f4_keys_list, f4_keys_open;

#endif
