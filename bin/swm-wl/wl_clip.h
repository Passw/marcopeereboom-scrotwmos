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
 * wl_clip -- a seat's clipboard, the same in the dom0's compositor
 * (swm-wl) and in each session's (scrotwmd): a client's request to set
 * the selection or the primary selection is approved, unless refuse()
 * says no (swm-wl's lock), and with *sync nonzero the two are one, a
 * PRIMARY copied is the CLIPBOARD and the reverse.  A seat is one
 * session's: nothing here crosses to another.
 */

#ifndef _WL_CLIP_H_
#define _WL_CLIP_H_

#include <stdbool.h>

struct wl_display;
struct wlr_seat;

/* Listen on seat.  refuse may be NULL; sync is read at each change. */
void	wl_clip_init(struct wl_display *, struct wlr_seat *,
	    bool (*refuse)(void), const int *sync);
void	wl_clip_fini(void);

#endif /* _WL_CLIP_H_ */
