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
 * guest_kms -- a VM's frames on its GPU device (guest_kms.h).
 *
 * One dumb buffer, the frame's size, made again when the size changes:
 * the VMM copies a flush into the window at y * (width * 4) + x * 4
 * (vmm/virtio_gpu.c, RESOURCE_FLUSH), so the buffer's pitch must be the
 * frame's stride, which the device's driver makes it (width * 4 for 32
 * bits a pixel) and which is checked.  The mode is the frame's size:
 * the driver takes any mode it did not offer as preferred, and dom0
 * reads the window at the size FRAME_DAMAGE names, not the mode's.
 */

#include "bin/scrotwmd/guest_kms.h"

#include <sys/mman.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "bin/scrotwmd/guest.h"

#define GK_BPP		32	/* XRGB8888: bits a pixel */
#define GK_DEPTH	24	/* of which color */
#define GK_HZ		60
/* The driver's own bounds (virtgpu_display.c XRES_MIN .. XRES_MAX). */
#define GK_DIM_MIN	32
#define GK_DIM_MAX	8192

struct gk_buf {
	uint32_t	 w, h;
	uint32_t	 handle, fb;
	void		*map;
	size_t		 size;
};

static struct {
	uint32_t	 crtc, conn;	/* 0 until found */
	struct gk_buf	 cur;		/* shown; map NULL: none */
	uint32_t	 bad_w, bad_h;	/* the size that last failed */
	int		 said;
} gk;

/*
 * A refusal on the console, the first of a run of them: a frame that
 * flushes ends the run.
 */
static void
gk_say(const char *what)
{
	char	line[160];

	if (gk.said)
		return;
	gk.said = 1;
	(void)snprintf(line, sizeof(line), "GPU device: %s: %s\n", what,
	    strerror(errno));
	guest_say(line);
}

int
gkms_probe(int card)
{
	drmModeRes		*res;
	drmModeConnector	*c;
	int			 i;

	if (gk.crtc != 0)
		return (0);
	if ((res = drmModeGetResources(card)) == NULL)
		return (-1);
	for (i = 0; i < res->count_connectors && gk.conn == 0; i++) {
		if ((c = drmModeGetConnector(card, res->connectors[i])) ==
		    NULL)
			continue;
		if (c->connection == DRM_MODE_CONNECTED)
			gk.conn = c->connector_id;
		drmModeFreeConnector(c);
	}
	if (res->count_crtcs > 0 && gk.conn != 0)
		gk.crtc = res->crtcs[0];
	drmModeFreeResources(res);
	if (gk.crtc == 0) {
		gk.conn = 0;
		errno = ENODEV;
		return (-1);
	}
	return (0);
}

static void
gk_free(int card, struct gk_buf *b)
{
	struct drm_mode_destroy_dumb	dd;

	if (b->map != NULL)
		(void)munmap(b->map, b->size);
	if (b->fb != 0)
		(void)drmModeRmFB(card, b->fb);
	if (b->handle != 0) {
		memset(&dd, 0, sizeof(dd));
		dd.handle = b->handle;
		(void)drmIoctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
	}
	memset(b, 0, sizeof(*b));
}

/* A mode of exactly w x h at GK_HZ, blanking of one pixel and one line. */
static void
gk_mode(drmModeModeInfo *m, uint32_t w, uint32_t h)
{
	memset(m, 0, sizeof(*m));
	m->hdisplay = w;
	m->hsync_start = w + 1;
	m->hsync_end = w + 2;
	m->htotal = w + 3;
	m->vdisplay = h;
	m->vsync_start = h + 1;
	m->vsync_end = h + 2;
	m->vtotal = h + 3;
	m->vrefresh = GK_HZ;
	m->clock = ((uint32_t)m->htotal * m->vtotal * GK_HZ + 999) / 1000;
	m->type = DRM_MODE_TYPE_USERDEF;
	(void)snprintf(m->name, sizeof(m->name), "%ux%u", w, h);
}

/* A w x h buffer in b, mapped, with its frame buffer: 0, or -1 said. */
static int
gk_make(int card, struct gk_buf *b, uint32_t w, uint32_t h)
{
	struct drm_mode_create_dumb	cd;
	struct drm_mode_map_dumb	md;
	void				*p;

	memset(b, 0, sizeof(*b));
	memset(&cd, 0, sizeof(cd));
	cd.width = w;
	cd.height = h;
	cd.bpp = GK_BPP;
	if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0) {
		gk_say("CREATE_DUMB");
		return (-1);
	}
	b->handle = cd.handle;
	if (cd.pitch != w * (GK_BPP / 8)) {
		errno = EINVAL;
		gk_say("dumb buffer pitch is not the frame's stride");
		return (-1);
	}
	if (drmModeAddFB(card, w, h, GK_DEPTH, GK_BPP, cd.pitch, cd.handle,
	    &b->fb) != 0) {
		gk_say("ADDFB");
		return (-1);
	}
	memset(&md, 0, sizeof(md));
	md.handle = cd.handle;
	if (drmIoctl(card, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0 ||
	    (p = mmap(NULL, (size_t)cd.size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, card, (off_t)md.offset)) == MAP_FAILED) {
		gk_say("MAP_DUMB");
		return (-1);
	}
	b->map = p;
	b->size = (size_t)cd.size;
	b->w = w;
	b->h = h;
	return (0);
}

/*
 * The new buffer is made and shown before the old one goes, so a resize
 * never blanks the scanout and a failed one leaves the old frame shown.
 * A size that failed is not tried again until the size changes.
 */
void *
gkms_buffer(int card, uint32_t w, uint32_t h)
{
	struct gk_buf	nb;
	drmModeModeInfo	mode;

	if (gk.cur.map != NULL && gk.cur.w == w && gk.cur.h == h)
		return (gk.cur.map);
	if (w == gk.bad_w && h == gk.bad_h)
		return (NULL);
	gk.bad_w = w;
	gk.bad_h = h;
	if (w < GK_DIM_MIN || h < GK_DIM_MIN || w > GK_DIM_MAX ||
	    h > GK_DIM_MAX) {
		errno = EINVAL;
		gk_say("frame size outside the device's");
		return (NULL);
	}
	if (gkms_probe(card) != 0) {
		gk_say("no scanout");
		return (NULL);
	}
	if (gk_make(card, &nb, w, h) != 0) {
		gk_free(card, &nb);
		return (NULL);
	}
	gk_mode(&mode, w, h);
	if (drmModeSetCrtc(card, gk.crtc, nb.fb, 0, 0, &gk.conn, 1,
	    &mode) != 0) {
		gk_say("SETCRTC");
		gk_free(card, &nb);
		return (NULL);
	}
	gk_free(card, &gk.cur);
	gk.cur = nb;
	gk.bad_w = gk.bad_h = 0;
	return (gk.cur.map);
}

int
gkms_flush(int card)
{
	drmModeClip	clip;

	if (gk.cur.map == NULL) {
		errno = ENOENT;
		return (-1);
	}
	clip.x1 = clip.y1 = 0;
	clip.x2 = gk.cur.w;
	clip.y2 = gk.cur.h;
	if (drmModeDirtyFB(card, gk.cur.fb, &clip, 1) != 0) {
		gk_say("DIRTYFB");
		return (-1);
	}
	gk.said = 0;
	return (0);
}
