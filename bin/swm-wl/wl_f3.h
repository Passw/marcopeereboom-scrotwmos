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
 * wl_f3.h -- F3 log's words (wl_panel.c samples and draws it): its own
 * keys, and the line count on the body's bottom border, with no
 * compositor in them (regress/test_fscreen.c renders them).
 */

#ifndef SWM_WL_F3_H
#define SWM_WL_F3_H

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libsession/helper.h"	/* HELPER_LOG_BOOTS */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* F3's state, its keys' when (PANEL_S_OWN). */
#define F3_S_VIEW	PANEL_S_OWN(0)	/* no word typed: / acts */
#define F3_S_OLDER	PANEL_S_OWN(1)	/* a boot before is left: b acts */
#define F3_S_PAST	PANEL_S_OWN(2)	/* a boot before shown: l acts */
#define F3_S_LOG	PANEL_S_OWN(3)	/* the monitor replied: / and b act */

/* The filter's prompt, on the body's last row while a word is typed. */
#define F3_PROMPT	"filter"
/* The body's one line with no reply from the monitor. */
#define F3_NO_REPLY	"  log    no reply from monitor"

extern const struct panel_keys	f3_keys;

/*
 * F3's state, its PANEL_*: typing, a word typed; ok, the monitor
 * replied, total lines for rows on the body; boot, boots before this one.
 */
int	f3_state_of(bool typing, bool ok, uint32_t total, uint32_t rows,
	    uint32_t boot);

/*
 * The bottom border's status into raw: boot boots older, the filter's
 * match ("" none), lines first on of total; n of them shown, 0 none.
 */
void	f3_foot(char *raw, size_t len, uint32_t boot, uint32_t first,
	    uint32_t n, uint32_t total, const char *match);

#endif
