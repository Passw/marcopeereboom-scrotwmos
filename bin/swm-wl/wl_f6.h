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
 * wl_f6.h -- F6's sessions' images (wl_panel.c): a block
 * device's stat read into counts and rates, a count as bytes, and an
 * image's row, with no compositor in them (regress/test_f6_io.c).
 */

#ifndef SWM_WL_F6_H
#define SWM_WL_F6_H

#include "lib/libsession/helper.h"	/* HELPER_DISK_* */
#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define F2_NONE		(-1)	/* a counter that could not be read */

#define F6_IMG_NONE	1	/* the session has no image */
#define F6_IMG_ROOT	2
#define F6_IMG_DISK	3	/* a VM's */
#define F6_IMG_HOME	4

/*
 * rd and wr are the image's dm device's counts, made with the session
 * and gone with it: its reads and writes since the session started.
 */
struct f6_img {
	char		session[SESSION_NAME_MAX];
	uint32_t	kind;		/* HELPER_DISK_* */
	int		which;		/* F6_IMG_* */
	uint64_t	dev;
	long long	mib;		/* its du; F2_NONE */
	long long	rd, wr;		/* sectors; F2_NONE */
	int		kib[2];		/* read, written a second; F2_NONE */
	char		last[16];	/* its newest copy's hour, "" none */
	int		placed;		/* its session has a backup place */
};

void		 f6_io(const char *, long long *, long long *, uint64_t,
		    int [2]);
const char	*f6_bytes(char *, size_t, long long);
void		 f6_img_head(char *, size_t);
void		 f6_img_line(char *, size_t, const struct f6_img *, time_t);

#endif
