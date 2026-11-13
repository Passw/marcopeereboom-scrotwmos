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
 * wl_f2.h -- F2's engine opened (wl_panel.c): Enter on an engine's row.
 * Its busy, wait and sema, the GPU's frequency and rc6, then each process
 * with a client of the engine's class, the busiest first, from two
 * GPU_TOP samples, with no compositor in them (regress/test_f2_engine.c).
 * wl_panel.c samples, scrolls and draws the busy's graph on F2E_GRAPH.
 */

#ifndef SWM_WL_F2_H
#define SWM_WL_F2_H

#include "lib/libsession/helper.h"	/* struct helper_gpu_top */

#include <stddef.h>

#define F2E_GRAPH	2	/* the busy's graph's line */
#define F2E_ROW0	6	/* the first process's line */
#define F2E_LINES	(F2E_ROW0 + HELPER_GPU_PROCS)

/* Tenths of a percent, "12.3", or "-" when not known (GPU_TOP_NONE). */
const char	*f2_tenths(char *buf, size_t len, int v);
/*
 * The processes of now with a client of class k, busiest first, their
 * indexes into row; their count.
 */
int		 f2e_rows(const struct helper_gpu_top *now, int k,
		    int row[HELPER_GPU_PROCS]);
/*
 * Line idx of engine's detail into raw ("" none): the processes from
 * line F2E_ROW0, from the top'th.
 */
void		 f2e_line(char *raw, size_t len, int idx, const char *engine,
		    const struct helper_gpu_top *was,
		    const struct helper_gpu_top *now, int top);

#endif
