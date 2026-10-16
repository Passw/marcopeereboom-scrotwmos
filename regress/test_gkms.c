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
 * test_gkms -- a VM's frames on its GPU device (bin/scrotwmd/guest_kms.c,
 * doc/design-vm-gpu.md), on a fake libdrm: the scanout found; a
 * buffer the frame's size, its pitch the stride, a framebuffer, mapped,
 * shown in a mode of that size; the same size, no ioctl; a resize, the
 * new buffer shown before the old one goes; a refused mode, the old
 * buffer kept; a size that failed, not tried again; sizes outside the
 * driver's, refused with no ioctl; a pitch that is not the stride,
 * refused and freed; the flush of the whole frame; one console line a
 * run of refusals.  A memfd stands in for the card, so the map is real.
 */

#define _GNU_SOURCE	/* memfd_create */

#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/guest_kms.h"

#include <sys/mman.h>

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#define CRTC		31
#define CONN_OFF	40
#define CONN_ON		41
#define SLOT		(64UL << 20)	/* each buffer's room in the memfd */

static int	tests_run, tests_passed;

#define CHECK(cond, name) do {						\
	tests_run++;							\
	if (cond) {							\
		tests_passed++;						\
		printf("  ok: %s\n", (name));				\
	} else {							\
		printf("  FAIL: %s\n", (name));				\
		printf("    calls:%s\n", calls);			\
	}								\
} while (0)

/* The fake's state and what it was asked, in order. */
static char		calls[2048];
static int		connected, fail_setcrtc, fail_dirty, pitch_pad;
static uint32_t		next_handle, last_fb_w, last_fb_h;
static uint32_t		crtc_fb, crtc_conn, mode_w, mode_h, mode_type;
static drmModeClip	dirty_clip;
static int		said;

static void
call(const char *fmt, ...)
{
	va_list	ap;
	size_t	n = strlen(calls);

	if (n + 1 >= sizeof(calls))
		return;
	calls[n++] = ' ';
	va_start(ap, fmt);
	(void)vsnprintf(calls + n, sizeof(calls) - n, fmt, ap);
	va_end(ap);
}

void
guest_say(const char *s)
{
	(void)s;
	said++;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	struct drm_mode_create_dumb	*cd = arg;
	struct drm_mode_map_dumb	*md = arg;
	struct drm_mode_destroy_dumb	*dd = arg;

	(void)fd;
	switch (request) {
	case DRM_IOCTL_MODE_CREATE_DUMB:
		cd->handle = ++next_handle;
		cd->pitch = cd->width * (cd->bpp / 8) + pitch_pad;
		cd->size = (uint64_t)cd->pitch * cd->height;
		call("create%u:%ux%u", cd->handle, cd->width, cd->height);
		return (0);
	case DRM_IOCTL_MODE_MAP_DUMB:
		md->offset = (uint64_t)(md->handle - 1) * SLOT;
		call("map%u", md->handle);
		return (0);
	case DRM_IOCTL_MODE_DESTROY_DUMB:
		call("destroy%u", dd->handle);
		return (0);
	}
	errno = EINVAL;
	return (-1);
}

drmModeResPtr
drmModeGetResources(int fd)
{
	static uint32_t	crtcs[] = { CRTC }, conns[] = { CONN_OFF, CONN_ON };
	drmModeResPtr	r;

	(void)fd;
	if ((r = calloc(1, sizeof(*r))) == NULL)
		return (NULL);
	r->count_crtcs = 1;
	r->crtcs = crtcs;
	r->count_connectors = 2;
	r->connectors = conns;
	return (r);
}

void
drmModeFreeResources(drmModeResPtr p)
{
	free(p);
}

drmModeConnectorPtr
drmModeGetConnector(int fd, uint32_t id)
{
	drmModeConnectorPtr	c;

	(void)fd;
	if ((c = calloc(1, sizeof(*c))) == NULL)
		return (NULL);
	c->connector_id = id;
	c->connection = id == CONN_ON && connected ? DRM_MODE_CONNECTED :
	    DRM_MODE_DISCONNECTED;
	return (c);
}

void
drmModeFreeConnector(drmModeConnectorPtr p)
{
	free(p);
}

int
drmModeAddFB(int fd, uint32_t w, uint32_t h, uint8_t depth, uint8_t bpp,
    uint32_t pitch, uint32_t handle, uint32_t *id)
{
	(void)fd;
	if (depth != 24 || bpp != 32 || pitch != w * 4) {
		errno = EINVAL;
		return (-1);
	}
	*id = 100 + handle;
	last_fb_w = w;
	last_fb_h = h;
	call("addfb%u", *id);
	return (0);
}

int
drmModeRmFB(int fd, uint32_t id)
{
	(void)fd;
	call("rmfb%u", id);
	return (0);
}

int
drmModeSetCrtc(int fd, uint32_t crtc, uint32_t fb, uint32_t x, uint32_t y,
    uint32_t *conns, int n, drmModeModeInfoPtr m)
{
	(void)fd;
	call("setcrtc%u", fb);
	if (fail_setcrtc) {
		errno = EINVAL;
		return (-1);
	}
	if (crtc != CRTC || x != 0 || y != 0 || n != 1 || conns == NULL ||
	    m == NULL) {
		errno = EINVAL;
		return (-1);
	}
	crtc_fb = fb;
	crtc_conn = conns[0];
	mode_w = m->hdisplay;
	mode_h = m->vdisplay;
	mode_type = m->type;
	return (0);
}

int
drmModeDirtyFB(int fd, uint32_t id, drmModeClipPtr clips, uint32_t n)
{
	(void)fd;
	call("dirty%u", id);
	if (fail_dirty || n != 1) {
		errno = EIO;
		return (-1);
	}
	dirty_clip = clips[0];
	return (0);
}

int
main(void)
{
	uint8_t	*a, *b, *c;
	int	 card;

	printf("=== test_gkms ===\n");
	if ((card = memfd_create("card", MFD_CLOEXEC)) < 0 ||
	    ftruncate(card, (off_t)(16 * SLOT)) != 0) {
		perror("memfd");
		return (1);
	}

	CHECK(gkms_probe(card) == -1 && errno == ENODEV,
	    "no connected connector: no scanout, ENODEV");
	connected = 1;
	CHECK(gkms_probe(card) == 0, "a connected connector: the scanout");

	calls[0] = '\0';
	a = gkms_buffer(card, 640, 480);
	CHECK(a != NULL && strcmp(calls, " create1:640x480 addfb101 map1 "
	    "setcrtc101") == 0 && last_fb_w == 640 && last_fb_h == 480,
	    "640x480: a dumb buffer, its framebuffer, mapped, shown");
	CHECK(crtc_fb == 101 && crtc_conn == CONN_ON && mode_w == 640 &&
	    mode_h == 480 && mode_type == DRM_MODE_TYPE_USERDEF,
	    "shown on the crtc and the connected connector, a 640x480 mode");
	if (a != NULL)
		memset(a, 0x5a, (size_t)640 * 480 * 4);
	CHECK(a != NULL && a[640 * 480 * 4 - 1] == 0x5a,
	    "the whole frame is writable at stride 640 * 4");

	calls[0] = '\0';
	CHECK(gkms_buffer(card, 640, 480) == a && calls[0] == '\0',
	    "the same size: the same buffer, no ioctl");
	CHECK(gkms_flush(card) == 0 && strcmp(calls, " dirty101") == 0 &&
	    dirty_clip.x1 == 0 && dirty_clip.y1 == 0 &&
	    dirty_clip.x2 == 640 && dirty_clip.y2 == 480,
	    "the flush: the whole frame, one clip");

	calls[0] = '\0';
	b = gkms_buffer(card, 800, 600);
	CHECK(b != NULL && strcmp(calls, " create2:800x600 addfb102 map2 "
	    "setcrtc102 rmfb101 destroy1") == 0,
	    "a resize: the new buffer shown before the old one goes");

	calls[0] = '\0';
	fail_setcrtc = 1;
	said = 0;
	CHECK(gkms_buffer(card, 1024, 768) == NULL && strcmp(calls,
	    " create3:1024x768 addfb103 map3 setcrtc103 rmfb103 destroy3") ==
	    0 && said == 1, "a mode refused: the new buffer freed, said once");
	calls[0] = '\0';
	CHECK(gkms_buffer(card, 1024, 768) == NULL && calls[0] == '\0' &&
	    said == 1, "the size that failed: not tried again, nothing said");
	fail_setcrtc = 0;
	CHECK(gkms_buffer(card, 800, 600) == b && calls[0] == '\0',
	    "after the refusal: the old buffer still shown, no ioctl");
	CHECK(gkms_flush(card) == 0 && dirty_clip.x2 == 800 &&
	    dirty_clip.y2 == 600, "and flushed at its own size");

	calls[0] = '\0';
	CHECK(gkms_buffer(card, 16, 16) == NULL &&
	    gkms_buffer(card, 8193, 600) == NULL &&
	    gkms_buffer(card, 600, 8193) == NULL && calls[0] == '\0',
	    "sizes outside the driver's 32..8192: refused, no ioctl");

	pitch_pad = 64;
	calls[0] = '\0';
	CHECK(gkms_buffer(card, 1000, 500) == NULL &&
	    strcmp(calls, " create4:1000x500 destroy4") == 0,
	    "a pitch that is not the stride: refused, the buffer destroyed");
	pitch_pad = 0;

	CHECK(gkms_flush(card) == 0, "a flush after the refusal ends its run");
	fail_dirty = 1;
	said = 0;
	CHECK(gkms_flush(card) == -1 && gkms_flush(card) == -1 && said == 1,
	    "flushes refused: said once for the run");
	fail_dirty = 0;
	CHECK(gkms_flush(card) == 0, "a flush that goes ends the run");
	fail_dirty = 1;
	CHECK(gkms_flush(card) == -1 && said == 2,
	    "the next refusal is said again");
	fail_dirty = 0;

	calls[0] = '\0';
	c = gkms_buffer(card, 1920, 1080);
	CHECK(c != NULL && strcmp(calls, " create5:1920x1080 addfb105 map5 "
	    "setcrtc105 rmfb102 destroy2") == 0,
	    "a size after refusals: made and shown, the old one gone");

	printf("%d/%d passed\n", tests_passed, tests_run);
	return (tests_passed == tests_run ? 0 : 1);
}
