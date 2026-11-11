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
 * the scrolled lines it shares with the GPU part above it, its selection
 * and its lines, with no compositor in them (regress/test_f9_table.c).
 * wl_panel.c reads the box, draws the GPU part and the lines.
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
};

struct f9_table {
	struct f9_dev	d[F9_DEVS];
	int		n, more;	/* rows; functions past F9_DEVS */
	int		bridges;	/* counted, no rows */
};

/*
 * Where F9's scrolled lines are: the GPU part's first line shown, the
 * table's first row shown, the row selected.
 */
struct f9_view {
	int		top, btop, sel;
};

#define F9_UP		1
#define F9_DOWN		2
#define F9_PGUP		3
#define F9_PGDN		4

/*
 * The table of gpu_scan's nfn functions by address, each its state from
 * GPU_STATUS gs (NULL: not read): a network function's dev_net_state
 * words, a GPU's gpu_hand_label, the others' by driver.  Its group's
 * share and who has it from every function; past F9_DEVS counted.
 */
void	f9_table_fill(struct f9_table *, const struct gpu_fn *, size_t,
	    const struct helper_gpu_status *);
/*
 * Of rows scrolled lines, under a GPU part of part lines, the table's:
 * all it needs when the part leaves room, else the half at least.
 */
int	f9_table_lines(const struct f9_table *, int, int);
/* v within the table and the lines: the selection in view. */
void	f9_view_fix(struct f9_view *, const struct f9_table *, int, int);
/* An F9_* key on v; 1 when it moved. */
int	f9_view_key(struct f9_view *, const struct f9_table *, int, int,
	    int);
/*
 * Scrolled line i: the GPU part's line, its index returned, or -1 and
 * the table's line in raw ("" none).
 */
int	f9_view_line(const struct f9_view *, const struct f9_table *, int,
	    int, int, char *, size_t);
/* Whether lines are past the view, above and below. */
void	f9_view_more(const struct f9_view *, const struct f9_table *, int,
	    int, bool *, bool *);

#endif
