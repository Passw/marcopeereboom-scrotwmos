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
 * wl_f8.h -- F8 machine's words (wl_panel.c samples and draws them), with
 * no compositor in them (regress/test_fscreen.c renders them as text).
 *
 * The head, fixed: the cpu, its use, its threads, its temperature; the
 * memory and the swap; the battery and its power use, when there is one;
 * the uptime.  Under it, scrolled: a row each hwmon, PANEL_DRILL first,
 * Enter opens it on a reading a line; a blank; a row each firmware.  Every
 * value here was read before: the sensors and the firmware by the monitor,
 * asked and never waited on (privsep_async_*).
 */

#ifndef SWM_WL_F8_H
#define SWM_WL_F8_H

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libsession/helper.h"	/* struct helper_sensor_status */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define F8_NONE		(-1)	/* a value not read */

/*
 * The head's lines that have a graph or a bar beside their words, from
 * F8_GRAPH_COL; the words of those keep to F8_GRAPH_COL - 4 columns.
 */
#define F8_L_USE	2	/* the cpu's use, a graph */
#define F8_L_THREADS	3	/* a bar a thread */
#define F8_L_TEMP	4	/* the cpu's temperature, a graph */
#define F8_L_MEM	6	/* the memory used, a bar */
#define F8_GRAPH_COL	50

/* What the head says, as sampled. */
struct f8_head {
	const char			*model;	/* "" not read */
	long				 cpus;
	int				 use;	/* tenths of a %, F8_NONE */
	int				 temp;	/* tenths of a C, F8_NONE */
	long long			 mem, avail;	/* MiB, F8_NONE */
	long long			 swap, swap_free;	/* MiB */
	long long			 up;	/* seconds, F8_NONE */
	const struct helper_power	*bat;	/* NULL: not read */
};

/* The head's lines, from 1, the last of them blank. */
int		 f8_head_lines(const struct f8_head *);
/* Head line idx (1..) into raw. */
void		 f8_head_line(char *raw, size_t len, const struct f8_head *,
		    int idx);

/* The sensors' rows: a row each hwmon, first its readings' first. */
struct f8_sensors {
	const struct helper_sensor_status	*ss;	/* NULL: not read */
	uint32_t				 first[HELPER_SENSORS];
	uint32_t				 n;
};

/* s's rows from ss, NULL when the monitor did not answer. */
void		 f8_sensors_rows(struct f8_sensors *s,
		    const struct helper_sensor_status *ss);
/* The rows Enter opens: a hwmon's each, none when not read. */
uint32_t	 f8_drills(const struct f8_sensors *);
/*
 * The list under the head: the sensors' rows, a blank, the firmware's
 * (fw NULL: not read).  Its lines; line idx (0..) into raw.
 */
int		 f8_list_lines(const struct f8_sensors *,
		    const struct helper_fw_status *fw);
void		 f8_list_line(char *raw, size_t len, const struct f8_sensors *,
		    const struct helper_fw_status *fw, int idx);

/*
 * Sensor row r opened: its name, its driver, a blank, then a reading a
 * line.  Its lines; line idx (0..) into raw.
 */
int		 f8_sensor_lines(const struct f8_sensors *, uint32_t r);
void		 f8_sensor_line(char *raw, size_t len,
		    const struct f8_sensors *, uint32_t r, int idx);
/* The lines of a sensor opened that never scroll: name, driver, blank. */
#define F8_SENSOR_HEAD	3

/*
 * Where F8 is: the selection, a sensor's row; the list's lines scrolled
 * past; a sensor opened, by its hwmon and name (rows move on each pass);
 * its readings scrolled past.
 */
struct f8_view {
	uint32_t	sel;
	int		top;
	bool		opened;
	uint32_t	open_hwmon;
	char		open_name[HELPER_SENSOR_NAME];
	int		dtop;
};

/* What a view is over: its rows, the firmware, the head's and body's lines. */
struct f8_over {
	const struct f8_sensors		*s;
	const struct helper_fw_status	*fw;	/* NULL: not read */
	int				 head;	/* f8_head_lines */
	int				 body;	/* the body's rows */
};

/* What a key did to a view. */
enum f8_did {
	F8_DID_NOTHING,
	F8_DID_MOVE,	/* the selection or a scroll */
	F8_DID_OPEN,	/* a sensor opened */
};

/* v on the list's first row, nothing opened. */
void		 f8_view_reset(struct f8_view *v);
/* The sensor opened's row now, its rows' count when it is gone. */
uint32_t	 f8_view_row(const struct f8_view *, const struct f8_over *);
/* The lines the body shows under what never scrolls; at least one. */
int		 f8_view_shown(const struct f8_view *, const struct f8_over *);
/* The lines that scroll: the list's, or the sensor opened's readings. */
int		 f8_view_scrolled(const struct f8_view *,
		    const struct f8_over *);
/* The lines that never scroll: the head, or a sensor opened's. */
int		 f8_view_hold(const struct f8_view *, const struct f8_over *);
/* The lines scrolled past. */
int		 f8_view_skip(const struct f8_view *);
/* F8's lines: its keys, then the head and the list, or a sensor's. */
int		 f8_view_lines(const struct f8_view *, const struct f8_over *);
/* Whether the selection's row is shown: Enter opens only what is seen. */
bool		 f8_view_sel_shown(const struct f8_view *,
		    const struct f8_over *);
/* The selected row's line, as F8's lines number them; -1 none shown. */
int		 f8_view_sel_line(const struct f8_view *,
		    const struct f8_over *);
/* The scrolls never past the last line; the selection on a row shown. */
void		 f8_view_clamp(struct f8_view *, const struct f8_over *);
/* F8's own keys and *state now (wl_fscreen.h). */
const struct panel_keys *f8_view_keys(const struct f8_view *,
		    const struct f8_over *, int *state);
/*
 * A key on v: Up and Down select a sensor's row, past the first or the
 * last they scroll the list; PgUp and PgDn scroll it a page; Enter opens
 * the row selected, one shown.  A sensor opened: Up, Down, PgUp and PgDn
 * scroll its readings.  Esc is the caller's.
 */
enum f8_did	 f8_view_key(struct f8_view *, const struct f8_over *,
		    xkb_keysym_t sym);

/* Whether a hwmon driver's name is a cpu's: coretemp, k10temp... */
bool		 f8_cpu_hwmon(const char *);

/* F8's own keys (wl_fscreen.h): on the list; on a sensor opened, none. */
extern const struct panel_keys	f8_keys_list, f8_keys_open;

#endif
