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

#include "bin/scrotwmd/frame_give.h"

#include <string.h>
#include <unistd.h>

static struct fgv_buf *
fgv_find(struct fgv *g, uint64_t serial)
{
	size_t	i;

	for (i = 0; serial != 0 && i < FGV_BUFS; i++)
		if (g->b[i].ba.serial == serial)
			return (&g->b[i]);
	return (NULL);
}

void
fgv_init(struct fgv *g)
{
	size_t	i;

	memset(g, 0, sizeof(*g));
	for (i = 0; i < FGV_BUFS; i++)
		g->b[i].fd = -1;
}

void
fgv_epoch(struct fgv *g, const struct bus_buf_formats *bf)
{
	uint64_t	last = g->last;
	size_t		i;

	for (i = 0; i < FGV_BUFS; i++)
		if (g->b[i].fd >= 0)
			(void)close(g->b[i].fd);
	fgv_init(g);
	g->bf = *bf;
	g->last = last;
}

const char *
fgv_take(struct fgv *g, const struct bus_buf_add *ba, int fd)
{
	const char	*why = NULL;
	size_t		 i;

	for (i = 0; i < FGV_BUFS && g->b[i].ba.serial != 0; i++)
		continue;
	if (fd < 0)
		return ("no fd beside it");
	if (bus_msg_validate_buf_add(ba) != 0)
		why = "invalid payload";
	else if (ba->epoch != g->bf.epoch)
		why = "not this epoch";
	else if (!g->picked)
		why = "nothing picked";
	else if (ba->res != 0)
		why = "a resource id";
	else if (ba->width != g->bf.width || ba->height != g->bf.height ||
	    ba->modifier != g->modifier)
		why = "not the epoch's size and the modifier picked";
	else if (ba->serial <= g->last)
		why = "a serial not above the last";
	else if (i == FGV_BUFS)
		why = "more than four";
	if (why != NULL) {
		(void)close(fd);
		return (why);
	}
	g->b[i].ba = *ba;
	g->b[i].fd = fd;
	g->last = ba->serial;
	return (NULL);
}

struct fgv_buf *
fgv_next(struct fgv *g, int w, int h, uint64_t mod)
{
	size_t	i;

	if (!g->picked || mod != g->modifier || w < 0 || h < 0 ||
	    (uint64_t)w != g->bf.width || (uint64_t)h != g->bf.height)
		return (NULL);
	for (i = 0; i < FGV_BUFS; i++)
		if (g->b[i].fd >= 0 && !g->b[i].wrapped && !g->b[i].dom0) {
			g->b[i].wrapped = 1;
			return (&g->b[i]);
		}
	return (NULL);
}

void
fgv_unwrapped(struct fgv *g, uint64_t serial)
{
	struct fgv_buf	*b;

	if ((b = fgv_find(g, serial)) != NULL)
		b->wrapped = 0;
}

void
fgv_framed(struct fgv *g, uint64_t serial)
{
	struct fgv_buf	*b;

	if ((b = fgv_find(g, serial)) != NULL)
		b->dom0 = 1;
}

void
fgv_released(struct fgv *g, uint64_t serial)
{
	struct fgv_buf	*b;

	if ((b = fgv_find(g, serial)) != NULL)
		b->dom0 = 0;
}

int
fgv_waiting(const struct fgv *g)
{
	size_t	i;

	if (!g->picked)
		return (0);
	for (i = 0; i < FGV_BUFS; i++)
		if (g->b[i].fd < 0 || g->b[i].dom0)
			return (1);
	return (0);
}
