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

#ifndef _LIBTT_HOST_H_
#define _LIBTT_HOST_H_

#include "lib/libtt/tt.h"

/* The store's path, the test's; the host opens it for libtt. */
extern const char		*fh_store;
/* Added to the monotonic clock the host gives: a test's time passed. */
extern uint64_t			 fh_skew_ms;
/*
 * The backup VM's network the host says (TM_NET_NO by default: no job
 * starts); and each world's file sealed: how many, the last one's
 * generation and key.
 */
extern int			 fh_net;
extern int			 fh_net_busy;
extern int			 fh_worlds;
extern uint64_t			 fh_world_gen;
extern uint8_t			 fh_world_key[KEYS_HOME_KEY_LEN];
/* An image's own key, a VM's or a root's, when set (none by default). */
extern int			 fh_image_on;
extern uint8_t			 fh_image[KEYS_HOME_KEY_LEN];
/* The screen's password; a wrong one sets fh_wait, the backoff's wait. */
#define FH_PASS		"right"
extern int			 fh_wait;
/* The screen hash held, a fixed one, when set (none by default). */
extern int			 fh_screen_on;
extern const struct tt_host	 fh;

int	fh_dir(void *, const char *session, char *out);

#endif
