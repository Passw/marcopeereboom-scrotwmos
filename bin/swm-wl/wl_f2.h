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

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libsession/helper.h"	/* struct helper_gpu_top */

#include <stdbool.h>
#include <stddef.h>

#define F2E_GRAPH	2	/* the busy's graph's line */
#define F2E_ROW0	6	/* the first process's line */
#define F2E_LINES	(F2E_ROW0 + HELPER_GPU_PROCS)

/* A session's row of F2's list: its columns' words. */
struct f2_cols {
	const char	*name, *kind, *uid, *state, *cpu, *gpu, *mem, *tasks;
	const char	*up;
};

/* The list's header, its graph's title past the words. */
void		 f2_head(char *raw, size_t len);
/* A session's row, PANEL_DRILL first: Enter opens it. */
void		 f2_row(char *raw, size_t len, const struct f2_cols *c);
/*
 * A GPU row, under the sessions' columns: mark first, name and busy;
 * head, the engines' header, its graph's title past the words.
 */
void		 f2_gpu_row(char *raw, size_t len, char mark, const char *name,
		    const char *busy, bool head);

/* A session opened, its words: f2d_line's. */
struct f2d {
	const char	*kind, *uid, *tasks, *mem, *swap, *ram;
	bool		 up, vm;
	int		 nproc;		/* its processes read */
};

/*
 * Line idx of session name opened, d NULL when it is gone: its line, its
 * graph's title, its memory or its processes' header; from line 5 the
 * processes, f2d_proc's.
 */
void		 f2d_line(char *raw, size_t len, int idx, const struct f2d *d,
		    const char *name);
/* A process's row of a session opened. */
void		 f2d_proc(char *raw, size_t len, const char *pid,
		    const char *cpu, const char *mem, const char *comm,
		    const char *age);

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

/*
 * F2's own keys (wl_fscreen.h): on the sessions and engines; on a session
 * or an engine opened, none but the common ones.
 */
extern const struct panel_keys	f2_keys_list, f2_keys_session, f2_keys_engine;
#define F2_S_ENDS	PANEL_S_OWN(0)	/* the selection runs: d ends it */

/* d on a session's row: the popup, its words in its own buffers. */
struct f2_end {
	char			name[64];	/* SWM_SESSION_NAME_MAX */
	char			ask[96];
	char			cost[96];
	char			frees[64];
	struct panel_popup	p;
};

/*
 * e's words for ending session name, now tasks tasks and mib MiB (a
 * line each, left out at 0 or -1: not known); its answer the caller's.
 */
void		 f2_end_confirm(struct f2_end *e, const char *name,
		    long long tasks, long long mib);

#endif
