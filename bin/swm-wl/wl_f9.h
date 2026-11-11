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
 * wl_f9.h -- F9's device table (doc/design-panels.md, "The order", 4):
 * one row a PCI function, bridges counted, from gpu_scan and GPU_STATUS;
 * the scrolled lines it shares with the ME's note above it, its
 * selection and its lines; a row's detail, Enter's: all F9 says of
 * that device, its GPU lines too; with no compositor in them
 * (regress/test_f9_table.c).  wl_panel.c reads the box and draws.
 */

#ifndef SWM_WL_F9_H
#define SWM_WL_F9_H

#include "lib/libsession/gpu.h"		/* struct gpu_fn */
#include "lib/libsession/helper.h"	/* struct helper_gpu_status */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define F9_DEVS		96
#define F9_GIVEN	12	/* given to's column, as F2's session */

struct f9_dev {
	char		addr[16];
	uint16_t	vendor, device;
	unsigned int	cls;
	int		group;			/* -1: none */
	bool		shared;			/* its group has another row */
	bool		wifi;			/* F5's Wi-Fi card */
	char		drv[24];		/* "" none */
	char		given[HELPER_GPU_USER];	/* "dom0", a VM, "" none */
	char		state[32];
	int		rom;		/* its record in roms, -1 */
	bool		absent;		/* a record's row: no card */
};

struct f9_bridge {
	char		addr[16];
	int		group;
};

struct f9_table {
	struct f9_dev	d[F9_DEVS];
	int		n, more;	/* rows; functions past F9_DEVS */
	int		bridges;	/* counted, no rows */
	struct f9_bridge br[F9_DEVS];	/* for a group's detail */
	int		nbr;
};

/*
 * Where F9's scrolled lines are: the note's first line shown, the
 * table's first row shown, the row selected.
 */
struct f9_view {
	int		top, btop, sel;
};

/*
 * A row's detail (Enter): its lines, a label of F9_DLABEL cells and its
 * text each, wrapped to the panel, scrolled from top.
 */
#define F9_DLINES	64
#define F9_DCOLS	256
#define F9_DLABEL	10
#define F9_WRAP_INDENT	2	/* a line's first cell */
#define F9_WRAP_MIN	8	/* the columns a line has at least */
#define F9_WRAP_MAX	16	/* a line's wrapped lines; ~ past them */
#define F9_DHANG	(F9_WRAP_INDENT + F9_DLABEL + 1)	/* its text */
#define F9_DMORE	16	/* room for ", and NN more" */

struct f9_detail {
	char		addr[16];	/* the row open; "" the table */
	uint16_t	vendor, device;
	bool		absent;		/* a record's row */
	char		l[F9_DLINES][F9_DCOLS];
	int		n;
	int		top;		/* first screen line shown */
	bool		waits;		/* its ROM waits: Enter asks */
	bool		ask;		/* asked: y approves */
	uint16_t	ask_vendor, ask_device;	/* the card asked */
};

#define F9_UP		1
#define F9_DOWN		2
#define F9_PGUP		3
#define F9_PGDN		4
#define F9_ENTER	5
#define F9_YES		6	/* y */
#define F9_OTHER	7	/* any other key */

/* What a key on a row's detail asks of the panel (f9_detail_press). */
#define F9_DK_NONE	0
#define F9_DK_DRAW	1	/* drawn again */
#define F9_DK_REFUSED	2	/* a program's key: approves nothing */
#define F9_DK_APPROVE	3	/* y: sample, then f9_detail_confirm */
#define F9_DK_NO	4	/* asked, not y: not approved */

/*
 * The table of gpu_scan's nfn functions by address, and any of GPU_STATUS
 * gs (NULL: not read) the scan missed, each its state from gs: a network
 * function's dev_net_state words, a GPU's gpu_hand_label, the others' by
 * driver.  Its group's share and who has it from every function.  Each
 * row its record in GPU_ROMS roms (NULL: not read); a record of a card
 * not in the box a row last, kind "record", state "not in box".  Past
 * F9_DEVS counted.
 */
void	f9_table_fill(struct f9_table *, const struct gpu_fn *, size_t,
	    const struct helper_gpu_status *, const struct helper_gpu_roms *);
/*
 * Of rows scrolled lines, under a part of part lines, the table's:
 * all it needs when the part leaves room, else the half at least.
 */
int	f9_table_lines(const struct f9_table *, int, int);
/* v within the table and the lines: the selection in view. */
void	f9_view_fix(struct f9_view *, const struct f9_table *, int, int);
/* An F9_* key on v; 1 when it moved. */
int	f9_view_key(struct f9_view *, const struct f9_table *, int, int,
	    int);
/*
 * Scrolled line i: the part's line, its index returned, or -1 and
 * the table's line in raw ("" none).
 */
int	f9_view_line(const struct f9_view *, const struct f9_table *, int,
	    int, int, char *, size_t);
/* Whether lines are past the view, above and below. */
void	f9_view_more(const struct f9_view *, const struct f9_table *, int,
	    int, bool *, bool *);

/* A path set in words: "native context, gfx VM (Venus)", "no path". */
void	f9_paths(char *, size_t, uint8_t);
/*
 * The header's gpus line of GPU_STATUS gs (NULL: not read): the paths a
 * VM can get, or why none; the GPUs past its answer counted.
 */
void	f9_gpus_line(const struct helper_gpu_status *, char *, size_t);
/*
 * Line k of s wrapped at w columns, at spaces (a word longer than w is
 * cut), the first indented two, the rest hang; "" past its last line.
 * At most F9_WRAP_MAX lines, the last ending in ~ when text is left.
 */
void	f9_wrap(const char *, int, int, int, char *, size_t);
/* The lines s takes wrapped at w, as f9_wrap wraps it; F9_WRAP_MAX. */
int	f9_wrap_n(const char *, int, int);

/* Opens t's row sel in d, scrolled to its top; -1 for no row. */
int	f9_detail_open(struct f9_detail *, const struct f9_table *, int);
/*
 * d's lines for its row in t: what it is, its group's functions, who has
 * it; a network function's state, any's in GPU_STATUS gs its role, ATS,
 * row, paths, gate and cycle (F9's GPU part's, moved), its record in
 * roms (NULL: not read); the display GPU's preempt (the panel's, "" none)
 * and gs's hangs.  answer: the last approval's of this row, or NULL.
 * "<addr> gone" for a row no longer in t.
 */
void	f9_detail_fill(struct f9_detail *, const struct f9_table *,
	    const struct helper_gpu_status *, const struct helper_gpu_roms *,
	    const char *, const char *);
/* d's lines wrapped at the body's w columns. */
int	f9_detail_lines(const struct f9_detail *, int);
/* d's screen line i of rows at w columns, its foot's keys at -1. */
void	f9_detail_line(const struct f9_detail *, int, int, int, char *,
	    size_t);
/* An F9_* key on d, rows lines at w columns; 1 when it moved. */
int	f9_detail_key(struct f9_detail *, int, int, int);
/*
 * An F9_* key on d, rows lines at w columns; real: a real keyboard's on
 * an F9 a real keyboard opened and drew.  Enter on a row whose ROM waits
 * asks, a real keyboard's alone; asked, y approves and any other key
 * does not, the question gone either way.  An F9_DK_*.
 */
int	f9_detail_press(struct f9_detail *, int, bool, int, int);
/*
 * After F9_DK_APPROVE and a sample of now: whether d's row still waits,
 * the card asked about at its address.  Only then does F9 approve it.
 */
bool	f9_detail_confirm(const struct f9_detail *);
/* Whether d's lines are past its view, above and below. */
void	f9_detail_more(const struct f9_detail *, int, int, bool *, bool *);

#endif
