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
 * wl_screen.c -- dom0's link to the screen VM (doc/design-gfx-all-vm.md,
 * "The screen VM" and decision 4).  Its three ends come from the monitor,
 * each a SCREEN record of one start's gen: its bus, its vmm-gfx's frame
 * channel, its import channel; then the bus's handshake, minor 9 at
 * least.  An end of a new start replaces the old ones whole; a hang-up,
 * or anything the screen may not send, closes all three.
 *
 * Once up, each output has an epoch (SCREEN_OUTPUT: its mode, scale,
 * transform and the modifiers dom0 shows), and each of its frames is a
 * SCENE of the desktop tree (wl_scene.c), sent only when something
 * changed and only when the screen has framed the one before: one
 * SCENE in flight an output, so the BUF_FRAME that comes is that
 * SCENE's.  A buffer node's source is imported into the screen's
 * vmm-gfx first (wl_import.c), by an id given once in that screen's
 * life, and named by SRC_ADD once held: a session's dma-buf as it is, a
 * buffer of pixels (the bar, a session in copy mode) copied by the CPU
 * into a dumb buffer of dom0's, which it only writes.  While an item's
 * IMPORT is out, no SCENE goes for its output: the screen keeps its
 * last frame, never one without the item, and the reply frames it; an
 * item whose IMPORT was refused is left out.  An IMPORT unanswered in
 * SCREEN_IMPORT_MS ends the screen, as an EXPORT does.  Every send is
 * queued (bus_conn_queue): dom0 never waits on the screen.
 *
 * What the screen draws is shown as a session's frames are (decision
 * 10): each output's composited frames are an fbuf_sess of their own
 * (wl_fbuf.c), its epoch the output's; a BUF_ADD by resource id is
 * EXPORTed by the screen's vmm-gfx (wl_fchan.c), and either way passes
 * fbuf_check; a BUF_FRAME is polled, and shown when its writer is done.
 * Shown here is latched: dom0 commits it itself, with a point of a
 * timeline of its own signaled from the CPU as its wait, no fence taken
 * from the buffer, at once when no flip is pending, else at the
 * output's next frame; before the first frame of each modifier in an
 * epoch, the commit is tested.  A modifier that fails is left out of a
 * new epoch; when LINEAR fails too, the screen has ended for that
 * output, and the scene draws it.  While dom0's frame is up on an
 * output (the lock, a band, a panel there: dom0_frame_up), the scene
 * draws it and no SCENE is sent for it; the last composited frame is
 * committed again after.
 *
 * Before any modeset of an output the screen's frame is on, dom0's
 * frame goes first (decision 7): on a modeset i915 waits for the old
 * buffer's write fences.  screen_hold_modeset holds the modeset while
 * the scene draws the output and its flip lands.  An epoch whose mode,
 * scale or transform changed drops the frames of the one before, and
 * the scene draws the output till the new epoch's first frame; none in
 * SCREEN_FIRST_MS and the screen has ended for that output.
 *
 * A session's given buffer that covers an output whole, alone, drawn as
 * it is (decision 17): dom0 commits it itself, with the same test and
 * wait as a composited frame, and sends no SCENE for that output while
 * it does; the display's lock keeps its release till the flip past it.
 *
 * The sessions whose sources the last SCENEs held are told the monitor
 * when they change (SCREEN_SCENE): at each end of the screen it counts
 * them, and names one at its third end in a row (decision 12).  A
 * modifier the plane refuses is never tried that way again on the
 * output; the screen draws it.
 *
 * dom0 draws with pixman alone (decision 19), which draws no GPU buffer:
 * a session sends its frames as dma-bufs only while the screen draws
 * them.  From the screen's first frame its outputs' modifiers are the
 * sessions' offer (screen_modifiers, decision 20); at its end, or its
 * end for one output, every session is told to copy again
 * (session_bus_offer_changed), and the scene draws their pixels.
 */

#include "wl_screen.h"
#include "wl_fbuf.h"
#include "wl_dmabuf.h"
#include "wl_fchan.h"
#include "wl_log.h"
#include "wl_import.h"
#include "wl_scene.h"

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/addon.h>
#include <wlr/util/box.h>

#include "lib/libbus/bus_conn.h"
#include "lib/libsession/helper.h"	/* HELPER_SCENE_NAMES */
#include "lib/libsession/privsep.h"
#include "lib/libsession/session.h"	/* session_now_ms */

/* A source's state: its IMPORT out; held and named; gone while out. */
#define SRC_OUT		1
#define SRC_HELD	2
#define SRC_GONE	3
#define SRC_REFUSED	4

struct screen_src {
	struct wlr_addon	 addon;	/* a dma-buf's, on its wlr_buffer */
	int			 addon_on;
	struct wl_list		 link;	/* screen.srcs */
	uint32_t		 id;
	int			 state;
	struct bus_src_add	 sa;	/* sent at IMPORT_REPLY OK */
	/* A buffer of pixels, its node's own: its dumb copy. */
	int			 px;
	uint32_t		 handle;
	uint8_t			*map;
	size_t			 size;
};

/* A buffer node: what changed in it since the last SCENE that named it. */
struct screen_node {
	struct wlr_addon	 addon;
	struct wl_list		 link;	/* screen.nodes */
	struct wlr_buffer	*last;	/* the buffer the last SCENE drew */
	pixman_region32_t	 damage;
	int			 whole;
	struct screen_src	*px;	/* a buffer of pixels' source */
};

struct screen_out;

/* One of the screen's composited frames: its dma-buf, as dom0 holds it. */
struct scr_fb {
	struct wl_dmabuf		 d;	/* first: its destroy frees */
	struct screen_out		*so;	/* NULL: freed by its fbuf */
};

/* An output's frames: the epoch's view and the last SCENE sent. */
struct screen_out {
	struct wlr_output	*o;	/* NULL: free */
	struct wl_listener	 destroy;
	uint64_t		 epoch, seq;
	struct scene_view	 v;
	int			 sent;		/* a SCENE in this epoch */
	int			 inflight;	/* its BUF_FRAME owed */
	int			 over_said;
	size_t			 n;
	struct bus_scene_item	 item[BUS_SCENE_ITEMS_MAX];
	/* Its last SCENE's nodes: compared, never followed, as they go. */
	const void		*who[BUS_SCENE_ITEMS_MAX];
	/* The sessions whose sources that SCENE held, named as it went. */
	char			 names[HELPER_SCENE_NAMES][SESSION_NAME_MAX];
	size_t			 nnames;
	/* Its composited frames, as a session's (wl_fbuf.c). */
	struct fbuf_sess	 fs;
	struct fbuf_epoch	 ep;
	struct scr_fb		*latched;	/* shown, not yet committed */
	struct scr_fb		*shown;		/* the last committed */
	uint64_t		 bad[BUS_BUF_MODIFIERS];	/* tests failed */
	size_t			 nbad;
	uint64_t		 tested[BUS_BUF_MODIFIERS];	/* this epoch */
	size_t			 ntested;
	int			 ended;		/* LINEAR failed too */
	int			 on;		/* the display shows its frame */
	struct wl_event_source	*first;		/* SCREEN_FIRST_MS */
	/* A modeset held: dom0's frame first, its commit's number. */
	int			 hold, drew;
	uint32_t		 drew_seq;
	/* A given buffer dom0 commits itself (decision 17); its refusals. */
	struct wlr_buffer	*direct, *direct_on;
	uint64_t		 dbad[BUS_BUF_MODIFIERS];
	size_t			 ndbad;
};

static struct {
	uint64_t		 gen;
	int			 fd[3];	/* bus, frame, import; -1 */
	struct bus_conn		 conn;
	struct wl_event_source	*source;
	struct wl_event_source	*isource, *itimer;
	struct imp		 imp;
	int			 pro;	/* the VMM's prologue taken */
	int			 up;	/* the handshake done */
	int			 drew;	/* a frame of its taken */
	int			 draws;	/* the sessions were told it draws */
	uint64_t		 epoch;	/* the last given, across outputs */
	uint32_t		 next_id;	/* the last id given */
	int			 ids_said;
	struct wl_list		 srcs, nodes;
	struct screen_out	 out[BUS_SCENE_OUTPUTS];
	/* Its frames: the EXPORT, its rate, dom0's timeline. */
	struct fchan		 fc;
	struct wl_event_source	*fsource, *ftimer, *rel_idle;
	struct fbuf_bucket	 bucket;
	struct wlr_drm_syncobj_timeline *tl;
	uint64_t		 point;
	/* The sessions the monitor was last told the SCENEs held. */
	char			 told[HELPER_SCENE_NAMES][SESSION_NAME_MAX];
	size_t			 ntold;
} screen = { .fd = { -1, -1, -1 }, .conn = { .fd = -1, .recv_fd = -1 },
    .imp = { .fd = -1 }, .fc = { .fd = -1 } };

/* An epoch's first frame comes within this, or the screen ended there. */
#define SCREEN_FIRST_MS		1000

/* vmm-gfx answers an IMPORT within this, or the screen has ended. */
#define SCREEN_IMPORT_MS	1000

static int	screen_owner;	/* the addons' owner */

static void	draws_check(void);

static void	src_free(struct screen_src *);

static void
lists_init(void)
{
	if (screen.srcs.next == NULL) {
		wl_list_init(&screen.srcs);
		wl_list_init(&screen.nodes);
	}
}

/* --- Dumb buffers: dom0's copies of buffers of pixels ------------------ */

static void
dumb_free(struct screen_src *s)
{
	struct drm_mode_destroy_dumb	dd;
	int				fd = wlr_backend_get_drm_fd(backend);

	if (s->map != NULL)
		(void)munmap(s->map, s->size);
	if (s->handle != 0 && fd >= 0) {
		memset(&dd, 0, sizeof(dd));
		dd.handle = s->handle;
		(void)drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
	}
	s->map = NULL;
	s->handle = 0;
}

/*
 * A dumb buffer of w by h for s, mapped for writing, and its dma-buf:
 * the descriptor, or -1.
 */
static int
dumb_new(struct screen_src *s, int w, int h)
{
	struct drm_mode_create_dumb	cd;
	struct drm_mode_map_dumb	md;
	int				fd = wlr_backend_get_drm_fd(backend);
	int				buf = -1;
	void				*m;

	if (fd < 0)
		return (-1);
	memset(&cd, 0, sizeof(cd));
	cd.width = (uint32_t)w;
	cd.height = (uint32_t)h;
	cd.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0)
		return (-1);
	s->handle = cd.handle;
	s->size = (size_t)cd.size;
	s->sa.stride[0] = cd.pitch;
	memset(&md, 0, sizeof(md));
	md.handle = cd.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0 ||
	    (m = mmap(NULL, s->size, PROT_WRITE, MAP_SHARED, fd,
	    (off_t)md.offset)) == MAP_FAILED) {
		dumb_free(s);
		return (-1);
	}
	s->map = m;
	if (drmPrimeHandleToFD(fd, cd.handle, DRM_CLOEXEC, &buf) != 0) {
		dumb_free(s);
		return (-1);
	}
	return (buf);
}

/* The damage of b, a buffer of pixels, into s's dumb copy. */
static void
dumb_copy(struct screen_src *s, struct wlr_buffer *b,
    const pixman_region32_t *d)
{
	pixman_box32_t	*r;
	void		*data;
	uint32_t	 fmt;
	size_t		 stride;
	int		 i, n, y;

	if (!wlr_buffer_begin_data_ptr_access(b,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride))
		return;
	r = pixman_region32_rectangles((pixman_region32_t *)d, &n);
	for (i = 0; i < n; i++)
		for (y = r[i].y1; y < r[i].y2; y++)
			memcpy(s->map + (size_t)y * s->sa.stride[0] +
			    (size_t)r[i].x1 * 4,
			    (uint8_t *)data + (size_t)y * stride +
			    (size_t)r[i].x1 * 4,
			    (size_t)(r[i].x2 - r[i].x1) * 4);
	wlr_buffer_end_data_ptr_access(b);
}

/* --- Sources ------------------------------------------------------------ */

/*
 * A source whose buffer is gone: its SRC_DROP and DROP when held; when
 * its IMPORT is out, the DROP at the reply, as vmm-gfx then holds it.
 */
static void
src_release(struct screen_src *s)
{
	struct bus_msg		 m;

	if (s->addon_on) {
		wlr_addon_finish(&s->addon);
		s->addon_on = 0;
	}
	if (s->state == SRC_OUT) {
		/* Its DROP waits for the reply: vmm-gfx holds it then. */
		s->state = SRC_GONE;
		return;
	}
	if (s->state == SRC_HELD) {
		memset(&m, 0, sizeof(m));
		m.hdr.type = BUS_MSG_SRC_DROP;
		m.hdr.len = sizeof(m.u.src_drop);
		m.u.src_drop.id = s->id;
		(void)bus_conn_queue(&screen.conn, &m, -1);
		(void)imp_drop(&screen.imp, s->id);
	}
	src_free(s);
}

static void
src_addon_destroy(struct wlr_addon *a)
{
	struct screen_src	*s = wl_container_of(a, s, addon);

	src_release(s);
}

static const struct wlr_addon_interface src_addon_impl = {
	.name = "swm_screen_src",
	.destroy = src_addon_destroy,
};

static void
src_free(struct screen_src *s)
{
	wl_list_remove(&s->link);
	dumb_free(s);
	free(s);
}

/*
 * A new source, its IMPORT out with buf, a dma-buf the caller keeps:
 * the source, or NULL when it cannot be (no id left, or the channel
 * gone).
 */
static struct screen_src *
src_new(const struct bus_src_add *sa, int buf, int px)
{
	struct screen_src	*s;

	if (screen.next_id == VGF_IMPORT_ID_MAX) {
		if (!screen.ids_said++)
			warnx("screen: every import id of this start is "
			    "given: no new source");
		return (NULL);
	}
	if ((s = calloc(1, sizeof(*s))) == NULL)
		return (NULL);
	s->sa = *sa;
	s->px = px;
	if (imp_import(&screen.imp, screen.next_id + 1, buf) != 0) {
		free(s);
		return (NULL);
	}
	s->id = ++screen.next_id;
	s->sa.id = s->id;
	s->sa.kind = BUS_SRC_IMPORT;
	s->sa.size = (uint64_t)lseek(buf, 0, SEEK_END);
	s->state = SRC_OUT;
	wl_list_insert(&screen.srcs, &s->link);
	if (screen.imp.n == 1 && screen.itimer != NULL)
		wl_event_source_timer_update(screen.itimer, SCREEN_IMPORT_MS);
	return (s);
}

/* A session's dma-buf: its source, made at its first frame. */
static struct screen_src *
src_dmabuf(struct wlr_buffer *b)
{
	struct wlr_dmabuf_attributes	 a;
	struct wlr_addon		*ad;
	struct screen_src		*s;
	struct bus_src_add		 sa;
	int				 i;

	if ((ad = wlr_addon_find(&b->addons, &screen_owner,
	    &src_addon_impl)) != NULL)
		return (wl_container_of(ad, s, addon));
	if (!wlr_buffer_get_dmabuf(b, &a) || a.n_planes < 1 ||
	    a.n_planes > BUS_BUF_PLANES ||
	    (a.format != DRM_FORMAT_XRGB8888 &&
	    a.format != DRM_FORMAT_ARGB8888))
		return (NULL);
	memset(&sa, 0, sizeof(sa));
	sa.width = (uint64_t)a.width;
	sa.height = (uint64_t)a.height;
	sa.format = a.format == DRM_FORMAT_ARGB8888 ? BUS_BUF_ARGB8888 :
	    BUS_BUF_XRGB8888;
	sa.modifier = a.modifier;
	sa.planes = (uint64_t)a.n_planes;
	/* Every plane is in the first plane's object (fbuf_check). */
	for (i = 0; i < a.n_planes; i++) {
		sa.offset[i] = a.offset[i];
		sa.stride[i] = a.stride[i];
	}
	if ((s = src_new(&sa, a.fd[0], 0)) == NULL)
		return (NULL);
	wlr_addon_init(&s->addon, &b->addons, &screen_owner, &src_addon_impl);
	s->addon_on = 1;
	return (s);
}

/* A buffer of pixels w by h, of fmt: a dumb copy's source. */
static struct screen_src *
src_pixels(int w, int h, uint32_t fmt)
{
	struct screen_src	 tmp, *s;
	struct bus_src_add	 sa;
	int			 buf;

	if (fmt != DRM_FORMAT_XRGB8888 && fmt != DRM_FORMAT_ARGB8888)
		return (NULL);
	memset(&tmp, 0, sizeof(tmp));
	if ((buf = dumb_new(&tmp, w, h)) < 0)
		return (NULL);
	memset(&sa, 0, sizeof(sa));
	sa.width = (uint64_t)w;
	sa.height = (uint64_t)h;
	sa.format = fmt == DRM_FORMAT_ARGB8888 ? BUS_BUF_ARGB8888 :
	    BUS_BUF_XRGB8888;
	sa.planes = 1;
	sa.stride[0] = tmp.sa.stride[0];
	if ((s = src_new(&sa, buf, 1)) == NULL) {
		(void)close(buf);
		dumb_free(&tmp);
		return (NULL);
	}
	(void)close(buf);	/* vmm-gfx holds its own */
	s->handle = tmp.handle;
	s->map = tmp.map;
	s->size = tmp.size;
	return (s);
}

/* --- Nodes -------------------------------------------------------------- */

static void
node_free(struct screen_node *n)
{
	wl_list_remove(&n->link);
	pixman_region32_fini(&n->damage);
	free(n);
}

static void
node_addon_destroy(struct wlr_addon *a)
{
	struct screen_node	*n = wl_container_of(a, n, addon);

	wlr_addon_finish(&n->addon);
	if (n->px != NULL)
		src_release(n->px);
	node_free(n);
}

static const struct wlr_addon_interface node_addon_impl = {
	.name = "swm_screen_node",
	.destroy = node_addon_destroy,
};

static struct screen_node *
node_get(struct wlr_scene_buffer *sb, int make)
{
	struct wlr_addon	*ad;
	struct screen_node	*n;

	if ((ad = wlr_addon_find(&sb->node.addons, &screen_owner,
	    &node_addon_impl)) != NULL)
		return (wl_container_of(ad, n, addon));
	if (!make || (n = calloc(1, sizeof(*n))) == NULL)
		return (NULL);
	pixman_region32_init(&n->damage);
	n->whole = 1;
	wlr_addon_init(&n->addon, &sb->node.addons, &screen_owner,
	    &node_addon_impl);
	wl_list_insert(&screen.nodes, &n->link);
	return (n);
}

void
screen_damage(struct wlr_scene_buffer *sb, const pixman_region32_t *d)
{
	struct screen_node	*n;

	if (!screen.up || (n = node_get(sb, 0)) == NULL)
		return;
	if (d == NULL)
		n->whole = 1;
	else
		pixman_region32_union(&n->damage, &n->damage, d);
}

void
screen_redrawn(struct wlr_scene_buffer *sb, struct wlr_buffer *b)
{
	wlr_scene_buffer_set_buffer(sb, b);
	screen_damage(sb, NULL);
}

/*
 * scene_items' source of a buffer node: its id, once held; the damage
 * since the last SCENE, in the buffer.  A buffer of pixels is copied
 * into its source here, its damage only, the whole when it is new.  A
 * source whose IMPORT is out sets *arg: no SCENE goes.
 */
static uint32_t
node_src(struct wlr_scene_buffer *sb, pixman_region32_t *damage, void *arg)
{
	struct screen_node	*n;
	struct screen_src	*s;
	struct wlr_buffer	*b = sb->buffer;
	struct wlr_dmabuf_attributes a;
	void			*data;
	uint32_t		 fmt;
	size_t			 stride;
	int			 whole;

	if ((n = node_get(sb, 1)) == NULL)
		return (0);
	whole = n->whole || (n->last != b &&
	    !pixman_region32_not_empty(&n->damage));
	if (whole)
		pixman_region32_union_rect(damage, damage, 0, 0,
		    (unsigned)b->width, (unsigned)b->height);
	else
		pixman_region32_intersect_rect(damage, &n->damage, 0, 0,
		    (unsigned)b->width, (unsigned)b->height);
	if (wlr_buffer_get_dmabuf(b, &a))
		s = src_dmabuf(b);
	else if (wlr_buffer_begin_data_ptr_access(b,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride)) {
		wlr_buffer_end_data_ptr_access(b);
		s = n->px;
		if (s != NULL && (s->sa.width != (uint64_t)b->width ||
		    s->sa.height != (uint64_t)b->height ||
		    s->sa.format != (fmt == DRM_FORMAT_ARGB8888 ?
		    BUS_BUF_ARGB8888 : BUS_BUF_XRGB8888))) {
			src_release(s);
			n->px = s = NULL;
		}
		if (s == NULL &&
		    (s = n->px = src_pixels(b->width, b->height, fmt)) !=
		    NULL)
			pixman_region32_union_rect(damage, damage, 0, 0,
			    (unsigned)b->width, (unsigned)b->height);
		if (s != NULL)
			dumb_copy(s, b, damage);
	} else
		s = NULL;
	n->last = b;
	n->whole = 0;
	pixman_region32_clear(&n->damage);
	if (s == NULL || s->state != SRC_HELD) {
		if (s != NULL && s->state == SRC_OUT)
			*(int *)arg = 1;
		pixman_region32_clear(damage);
		return (0);
	}
	return (s->id);
}

/* --- The composited frames --------------------------------------------- */

static void	screen_releases(void);
static int	send_msg(struct bus_msg *);

static const struct wlr_buffer_impl scr_fb_impl = {
	.destroy = wl_dmabuf_destroy,
	.get_dmabuf = wl_dmabuf_get_dmabuf,
};

static void
releases_idle(void *data)
{
	(void)data;
	screen.rel_idle = NULL;
	screen_releases();
}

/*
 * The buffer's last lock went: the display's flip past it.  It may run
 * inside the DRM backend's flip handler: it schedules one idle send.
 */
static void
scr_fb_released(struct wl_listener *l, void *data)
{
	(void)l;
	(void)data;
	if (screen.rel_idle == NULL && screen.up)
		screen.rel_idle = wl_event_loop_add_idle(
		    wl_display_get_event_loop(wl_dpy), releases_idle, NULL);
}

/* fd is taken: the buffer's, or closed. */
static struct scr_fb *
scr_fb_new(struct screen_out *so, int fd, const struct bus_buf_add *ba)
{
	struct scr_fb	*fb;

	if ((fb = wl_dmabuf_new(sizeof(*fb), fd, ba, DRM_FORMAT_XRGB8888,
	    &scr_fb_impl, scr_fb_released)) != NULL)
		fb->so = so;
	return (fb);
}

static void	out_flip(struct screen_out *, int);

static int
scr_fb_readable(int fd, uint32_t mask, void *data)
{
	struct scr_fb	*fb = data;

	(void)fd;
	(void)mask;
	if (fb->so != NULL)
		fbuf_ready(&fb->so->fs, fb);
	screen_releases();
	return (0);
}

static void
scr_fb_watch(void *h)
{
	struct scr_fb	*fb = h;

	if (wl_dmabuf_watch(&fb->d, wl_display_get_event_loop(wl_dpy),
	    scr_fb_readable, fb) != 0)
		warnx("screen: a frame cannot be waited on; not shown");
}

static void
scr_fb_unwatch(void *h)
{
	struct scr_fb	*fb = h;

	wl_dmabuf_unwatch(&fb->d);
}

/* Shown: latched, the newest ready frame, committed when it can be. */
static void
scr_fb_show(void *h, const struct bus_buf_rect *r, size_t n)
{
	struct scr_fb	*fb = h;

	(void)r;
	(void)n;
	if (fb->so == NULL)
		return;
	fb->so->latched = fb;
	out_flip(fb->so, 0);
}

static void
scr_fb_freed(void *h)
{
	struct scr_fb	*fb = h;
	struct screen_out *so = fb->so;

	if (so != NULL) {
		if (so->latched == fb)
			so->latched = NULL;
		if (so->shown == fb)
			so->shown = NULL;
	}
	fb->so = NULL;
	wlr_buffer_drop(&fb->d.base);
}

/* Held by anything (wl_dmabuf_busy): the display's plane till its flip. */
static const struct fbuf_ops scr_fb_ops = {
	.lock = wl_dmabuf_lock,
	.unlock = wl_dmabuf_unlock,
	.watch = scr_fb_watch,
	.unwatch = scr_fb_unwatch,
	.show = scr_fb_show,
	.freed = scr_fb_freed,
	.busy = wl_dmabuf_busy,
};

/* The releases owed on every output, one BUF_RELEASE each. */
static void
screen_releases(void)
{
	struct bus_msg	m;
	size_t		i;

	for (i = 0; screen.up && i < BUS_SCENE_OUTPUTS; i++) {
		if (screen.out[i].o == NULL ||
		    fbuf_owed_ready(&screen.out[i].fs) == 0)
			continue;
		(void)fbuf_release_msg(&screen.out[i].fs, &m);
		if (send_msg(&m) != 0) {
			screen_close("a release could not be queued");
			return;
		}
	}
}

static int
mod_in(const uint64_t *set, size_t n, uint64_t m)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (set[i] == m)
			return (1);
	return (0);
}

/*
 * A modifier the output would not take, by its test or its commit: left
 * out of a new epoch, sent at the output's next frame; LINEAR too, and
 * the screen has ended for the output, which the scene draws.
 */
static void
mod_failed(struct screen_out *so, uint64_t mod)
{
	if (so->nbad < BUS_BUF_MODIFIERS && !mod_in(so->bad, so->nbad, mod))
		so->bad[so->nbad++] = mod;
	if (mod == DRM_FORMAT_MOD_LINEAR) {
		warnx("screen: output %s takes no frame of the screen's, "
		    "LINEAR neither: the scene draws it", so->o->name);
		so->ended = 1;
		draws_check();
	} else
		warnx("screen: output %s refused modifier %#llx: a new epoch "
		    "without it", so->o->name, (unsigned long long)mod);
	so->v.width = 0;
	wlr_output_schedule_frame(so->o);
}

/*
 * fb committed on so's output: the buffer, and the next point of dom0's
 * own timeline signaled from the CPU as its wait, so no fence of the
 * buffer's is taken (decision 10).  Before its modifier's first frame
 * in the epoch, the commit is tested.  A test or a commit that fails is
 * the modifier's (mod_failed).  0 committed; -1 not.
 */
static int
out_commit(struct screen_out *so, struct wlr_buffer *b, int given)
{
	struct wlr_dmabuf_attributes	 a;
	struct wlr_output_state	 st;
	struct wlr_output	*o = so->o;
	uint64_t		 mod;
	int			 fd, ok;

	if (!wlr_buffer_get_dmabuf(b, &a))
		return (-1);
	mod = a.modifier;
	wlr_output_state_init(&st);
	wlr_output_state_set_buffer(&st, b);
	if (o->backend->features.timeline) {
		fd = wlr_backend_get_drm_fd(backend);
		if (screen.tl == NULL && fd >= 0)
			screen.tl = wlr_drm_syncobj_timeline_create(fd);
		if (screen.tl != NULL &&
		    wlr_drm_syncobj_timeline_signal(screen.tl, screen.point + 1)) {
			screen.point++;
			wlr_output_state_set_wait_timeline(&st, screen.tl,
			    screen.point);
		}
	}
	if (!mod_in(so->tested, so->ntested, mod)) {
		if (!wlr_output_test_state(o, &st)) {
			wlr_output_state_finish(&st);
			goto failed;
		}
		if (so->ntested < BUS_BUF_MODIFIERS)
			so->tested[so->ntested++] = mod;
	}
	ok = wlr_output_commit_state(o, &st);
	wlr_output_state_finish(&st);
	if (ok)
		return (0);
failed:
	/* A given buffer's modifier refused: the screen draws it then. */
	if (given) {
		if (so->ndbad < BUS_BUF_MODIFIERS)
			so->dbad[so->ndbad++] = mod;
		warnx("screen: output %s refused a session's buffer of "
		    "modifier %#llx: the screen draws it", o->name,
		    (unsigned long long)mod);
		so->direct = NULL;
		wlr_output_schedule_frame(o);
	} else
		mod_failed(so, mod);
	return (-1);
}

/*
 * The latched frame on the output, when it can be: the screen up, its
 * frames not ended, dom0's frame not up there, no flip pending.  again:
 * the scene drew the output since, so the shown one goes again.
 */
/* The output committed with nothing new on it: its cursor plane, moved. */
static void
out_commit_bare(struct screen_out *so)
{
	struct wlr_output_state	st;

	wlr_output_state_init(&st);
	if (!wlr_output_commit_state(so->o, &st))
		warnx("screen: output %s: a commit of the cursor alone "
		    "failed", so->o->name);
	wlr_output_state_finish(&st);
}

static void
out_flip(struct screen_out *so, int again)
{
	struct scr_fb	*fb;

	if (!screen.up || so->ended || so->o->frame_pending || so->hold ||
	    dom0_frame_up(so->o))
		return;
	/* A given buffer of the session's, while it covers the output. */
	if (so->direct != NULL) {
		if ((so->direct != so->direct_on || again) &&
		    out_commit(so, so->direct, 1) == 0) {
			so->direct_on = so->direct;
			so->on = 1;
			wl_event_source_timer_update(so->first, 0);
		}
		return;
	}
	/* The given buffer stays on till the screen's next frame. */
	fb = so->latched != NULL ? so->latched : again ? so->shown : NULL;
	/*
	 * No new frame, but the output wants one: the cursor moved, and
	 * its plane moves only at a commit.  One with no buffer keeps the
	 * screen's frame on and moves it; else the pointer would move
	 * only when the screen drew.
	 */
	if (fb == NULL) {
		if (so->o->needs_frame)
			out_commit_bare(so);
		return;
	}
	if (out_commit(so, &fb->d.base, 0) != 0) {
		/* Not shown, not tried again: the last flip stays. */
		if (so->latched == fb)
			so->latched = NULL;
		return;
	}
	so->shown = fb;
	so->latched = NULL;
	so->direct_on = NULL;
	so->on = 1;
	wl_event_source_timer_update(so->first, 0);
}

static struct screen_out *
out_find(struct wlr_output *o)
{
	size_t	i;

	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o == o)
			return (&screen.out[i]);
	return (NULL);
}

bool
screen_shows(struct wlr_output *o)
{
	struct screen_out	*so;

	return (screen.up && (so = out_find(o)) != NULL && !so->ended &&
	    !so->hold && (so->latched != NULL || so->shown != NULL ||
	    so->direct != NULL) && !dom0_frame_up(o));
}

void
screen_flip(struct wlr_output *o, bool again)
{
	struct screen_out	*so;

	if ((so = out_find(o)) != NULL)
		out_flip(so, again);
}

void
screen_scene_drew(struct wlr_output *o)
{
	struct screen_out	*so;

	if ((so = out_find(o)) == NULL)
		return;
	so->on = 0;
	if (so->hold) {
		so->drew = 1;
		so->drew_seq = o->commit_seq;
	}
}

bool
screen_hold_modeset(struct wlr_output *o)
{
	struct screen_out	*so;

	if ((so = out_find(o)) == NULL)
		return (false);
	if (!so->hold) {
		if (!so->on)
			return (false);
		/* The scene draws the output now, whole; then the modeset. */
		so->hold = 1;
		so->drew = 0;
		warnx("screen: output %s: dom0's frame first, then the modeset",
		    o->name);
		wlr_output_schedule_frame(o);
		return (true);
	}
	if (!so->drew || o->frame_pending ||
	    (int32_t)(o->commit_seq - so->drew_seq) < 0)
		return (true);
	so->hold = 0;
	so->drew = 0;
	return (false);
}

/* --- Outputs and SCENE -------------------------------------------------- */

static int
send_msg(struct bus_msg *m)
{
	if (bus_conn_queue(&screen.conn, m, -1) == -1)
		return (-1);
	if (bus_conn_queued(&screen.conn) > 0)
		wl_event_source_fd_update(screen.source,
		    WL_EVENT_READABLE | WL_EVENT_WRITABLE);
	return (0);
}

static void
out_destroy(struct wl_listener *l, void *data)
{
	struct screen_out	*so = wl_container_of(l, so, destroy);

	(void)data;
	wl_list_remove(&so->destroy.link);
	if (so->first != NULL)
		wl_event_source_remove(so->first);
	if (so->fs.ops != NULL)
		fbuf_gone(&so->fs);
	memset(so, 0, sizeof(*so));
	/* An output gone by itself, not by the close: one ended goes too. */
	if (data != NULL)
		draws_check();
}

/*
 * The modifiers dom0 shows the composited frame with (decision 9): the
 * primary plane's for XRGB8888, those the layout function knows, no
 * CCS, none whose test failed on the output.  Their count.
 */
static uint64_t
out_modifiers(struct screen_out *so, uint64_t *mod)
{
	struct wlr_output		*o = so->o;
	static const uint64_t	 known[] = { DRM_FORMAT_MOD_LINEAR,
	    I915_FORMAT_MOD_X_TILED, I915_FORMAT_MOD_Y_TILED,
	    I915_FORMAT_MOD_4_TILED };
	const struct wlr_drm_format_set	*set;
	const struct wlr_drm_format	*f;
	uint64_t			 n = 0;
	size_t				 i, k;

	if ((set = wlr_output_get_primary_formats(o,
	    WLR_BUFFER_CAP_DMABUF)) == NULL ||
	    (f = wlr_drm_format_set_get(set, DRM_FORMAT_XRGB8888)) == NULL)
		return (0);
	for (k = 0; k < sizeof(known) / sizeof(known[0]); k++)
		for (i = 0; i < f->len && n < BUS_BUF_MODIFIERS; i++)
			if (f->modifiers[i] == known[k]) {
				if (!mod_in(so->bad, so->nbad, known[k]))
					mod[n++] = known[k];
				break;
			}
	return (n);
}

/* dom0's render node, by its device number; 0 when none. */
static uint64_t
render_rdev(void)
{
	struct stat	 st;
	char		*name;
	int		 fd = wlr_backend_get_drm_fd(backend);
	uint64_t	 rdev = 0;

	if (fd < 0 || (name = drmGetRenderDeviceNameFromFd(fd)) == NULL)
		return (0);
	if (stat(name, &st) == 0)
		rdev = (uint64_t)st.st_rdev;
	free(name);
	return (rdev);
}

/* An epoch's first frame did not come: the screen ended for the output. */
static int
out_first_late(void *data)
{
	struct screen_out	*so = data;

	if (so->o == NULL || so->on || so->ended)
		return (0);
	warnx("screen: output %s: no frame in %d ms of its epoch: the scene "
	    "draws it", so->o->name, SCREEN_FIRST_MS);
	so->ended = 1;
	draws_check();
	wlr_output_schedule_frame(so->o);
	return (0);
}

/* o's slot, a new epoch sent when its view changed: NULL, none. */
static struct screen_out *
out_get(struct wlr_output *o)
{
	struct screen_out	*so = NULL;
	struct scene_view	 v;
	struct wlr_box		 box;
	struct bus_msg		 m;
	size_t			 i;

	wlr_output_layout_get_box(output_layout, o, &box);
	if (wlr_box_empty(&box) || o->width <= 0 || o->height <= 0)
		return (NULL);
	v.lx = box.x;
	v.ly = box.y;
	v.width = o->width;
	v.height = o->height;
	v.scale = o->scale;
	v.transform = o->transform;
	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o == o)
			so = &screen.out[i];
	for (i = 0; so == NULL && i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o == NULL) {
			so = &screen.out[i];
			so->o = o;
			so->destroy.notify = out_destroy;
			wl_signal_add(&o->events.destroy, &so->destroy);
			fbuf_init(&so->fs, &scr_fb_ops, 0);
			so->first = wl_event_loop_add_timer(
			    wl_display_get_event_loop(wl_dpy), out_first_late,
			    so);
		}
	if (so == NULL)
		return (NULL);
	/* A move in the layout is the same epoch; its items move. */
	if (so->epoch != 0 && so->v.width == v.width &&
	    so->v.height == v.height && so->v.scale == v.scale &&
	    so->v.transform == v.transform) {
		so->v = v;
		return (so);
	}
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SCREEN_OUTPUT;
	m.hdr.len = sizeof(m.u.screen_output);
	m.u.screen_output.output = (uint64_t)(so - screen.out) + 1;
	m.u.screen_output.epoch = ++screen.epoch;
	m.u.screen_output.width = (uint64_t)v.width;
	m.u.screen_output.height = (uint64_t)v.height;
	m.u.screen_output.transform = (uint64_t)v.transform;
	m.u.screen_output.scale = (uint64_t)(v.scale * 1000.0f + 0.5f);
	m.u.screen_output.rdev = render_rdev();
	m.u.screen_output.format = BUS_BUF_XRGB8888;
	m.u.screen_output.n = out_modifiers(so, m.u.screen_output.modifier);
	/* What fbuf_check holds each frame to: the mode, a layout each. */
	memset(&so->ep, 0, sizeof(so->ep));
	so->ep.epoch = screen.epoch;
	so->ep.width = (uint64_t)v.width;
	so->ep.height = (uint64_t)v.height;
	for (i = 0; i < m.u.screen_output.n; i++)
		if (fbuf_layout_of(so->ep.width, so->ep.height,
		    m.u.screen_output.modifier[i], &so->ep.l[so->ep.n]) == 0)
			so->ep.n++;
	if (bus_msg_validate_screen_output(&m.u.screen_output) != 0 ||
	    send_msg(&m) != 0)
		return (NULL);
	so->epoch = screen.epoch;
	so->v = v;
	so->sent = 0;
	so->inflight = 0;
	so->n = 0;
	so->ntested = 0;
	/* The last epoch's frames are not this mode's: the scene draws. */
	so->shown = so->latched = NULL;
	fbuf_epoch(&so->fs, so->epoch, so->ep.n);
	if (so->first != NULL && !so->ended)
		wl_event_source_timer_update(so->first, SCREEN_FIRST_MS);
	warnx("screen: output %s, epoch %llu, %dx%d, %llu modifiers",
	    o->name, (unsigned long long)so->epoch, v.width, v.height,
	    (unsigned long long)m.u.screen_output.n);
	return (so);
}

/* Items first to first + n - 1 of a frame, then its SCENE. */
static int
send_scene(struct screen_out *so, const struct bus_scene_item *it, size_t n,
    const struct bus_buf_rect *d, int nd)
{
	struct bus_msg	m;
	size_t		i, k;
	uint64_t	out = (uint64_t)(so - screen.out) + 1;

	so->seq++;
	for (i = 0; i < n; i += k) {
		k = n - i < BUS_SCENE_CHUNK ? n - i : BUS_SCENE_CHUNK;
		memset(&m, 0, sizeof(m));
		m.hdr.type = BUS_MSG_SCENE_ITEMS;
		m.hdr.len = sizeof(m.u.scene_items);
		m.u.scene_items.output = out;
		m.u.scene_items.seq = so->seq;
		m.u.scene_items.first = i;
		m.u.scene_items.n = k;
		memcpy(m.u.scene_items.item, &it[i], k * sizeof(it[0]));
		if (send_msg(&m) != 0)
			return (-1);
	}
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SCENE;
	m.hdr.len = sizeof(m.u.scene);
	m.u.scene.output = out;
	m.u.scene.seq = so->seq;
	m.u.scene.items = n;
	m.u.scene.n = (uint64_t)nd;
	memcpy(m.u.scene.damage, d, (size_t)nd * sizeof(d[0]));
	return (send_msg(&m));
}

/*
 * Decision 17: the frame's one item a session's given buffer (the
 * allow list, bus_buffer_given) that covers the output whole as it is:
 * not cropped, scaled, turned or blended, a modifier the output has not
 * refused it.  The buffer, or NULL.
 */
static struct wlr_buffer *
out_direct(struct screen_out *so, const struct bus_scene_item *it,
    const void **who, size_t n)
{
	struct wlr_dmabuf_attributes	 a;
	struct wlr_buffer		*b;

	if (n != 1 || it[0].kind != BUS_ITEM_SRC || it[0].x != 0 ||
	    it[0].y != 0 || it[0].w != (uint64_t)so->v.width ||
	    it[0].h != (uint64_t)so->v.height || it[0].sx != 0 ||
	    it[0].sy != 0 || it[0].sw != it[0].w || it[0].sh != it[0].h ||
	    it[0].transform != WL_OUTPUT_TRANSFORM_NORMAL ||
	    it[0].alpha != 65535)
		return (NULL);
	b = ((const struct wlr_scene_buffer *)who[0])->buffer;
	if (b == NULL || b->width != so->v.width ||
	    b->height != so->v.height || bus_buffer_given(b) == NULL ||
	    !wlr_buffer_get_dmabuf(b, &a) ||
	    mod_in(so->dbad, so->ndbad, a.modifier))
		return (NULL);
	return (b);
}

static int
name_in(char (*set)[SESSION_NAME_MAX], size_t n, const char *name)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (strcmp(set[i], name) == 0)
			return (1);
	return (0);
}

/*
 * The sessions whose sources so's SCENE holds, named from its nodes
 * while they live: as it goes out.  Another output's nodes may be gone
 * by its next SCENE, so only these names are kept.
 */
static void
out_names(struct screen_out *so, const struct bus_scene_item *it,
    const void **who, size_t n)
{
	const char	*nm;
	size_t		 k;

	so->nnames = 0;
	for (k = 0; k < n; k++) {
		if (it[k].kind != BUS_ITEM_SRC ||
		    (nm = screen_node_session((struct wlr_scene_buffer *)
		    who[k])) == NULL ||
		    name_in(so->names, so->nnames, nm) ||
		    so->nnames == HELPER_SCENE_NAMES)
			continue;
		(void)strlcpy(so->names[so->nnames++], nm,
		    sizeof(so->names[0]));
	}
}

/* SCREEN_SCENE asked, and asked again while one was out. */
static char	scene_asked[HELPER_SCENE_NAMES][SESSION_NAME_MAX];
static size_t	scene_nasked;
static bool	scene_again;
static void	scene_told(void);

/* SCREEN_SCENE's answer: the set it was told kept; a change meanwhile told. */
static void
scene_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	if (rc == 0) {
		memcpy(screen.told, scene_asked, sizeof(scene_asked));
		screen.ntold = scene_nasked;
	}
	if (scene_again) {
		scene_again = false;
		scene_told();
	}
}

/*
 * The sessions whose sources the outputs' last SCENEs held: told the
 * monitor when they are not those it was told last (SCREEN_SCENE), never
 * waited on (scene_done); one out, told again once it is in.
 */
static void
scene_told(void)
{
	char		 set[HELPER_SCENE_NAMES][SESSION_NAME_MAX];
	const char	*names[HELPER_SCENE_NAMES], *nm;
	size_t		 i, k, n = 0;
	int		 same;

	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		for (k = 0; screen.out[i].o != NULL && screen.out[i].sent &&
		    k < screen.out[i].nnames; k++) {
			nm = screen.out[i].names[k];
			if (name_in(set, n, nm) || n == HELPER_SCENE_NAMES)
				continue;
			(void)strlcpy(set[n++], nm, sizeof(set[0]));
		}
	same = n == screen.ntold;
	for (i = 0; same && i < n; i++)
		same = name_in(screen.told, screen.ntold, set[i]);
	if (same)
		return;
	for (i = 0; i < n; i++)
		names[i] = set[i];
	if (privsep_async_pending(scene_done)) {
		scene_again = true;
		return;
	}
	memcpy(scene_asked, set, sizeof(set));
	scene_nasked = n;
	(void)privsep_async_screen_scene(names, n, scene_done, NULL);
}

void
screen_frame(struct wlr_output *o)
{
	static struct bus_scene_item	 it[BUS_SCENE_ITEMS_MAX];
	static const void		*who[BUS_SCENE_ITEMS_MAX];
	struct bus_buf_rect		 d[BUS_SCENE_DAMAGE];
	struct screen_out		*so;
	struct screen_node		*sn;
	pixman_region32_t		 sd;
	size_t				 n;
	int				 over, nd, out = 0;

	/* None while dom0's frame is up there (I6), nor once it ended. */
	if (!screen.up || dom0_frame_up(o) || (so = out_get(o)) == NULL ||
	    so->inflight || so->ended)
		return;
	pixman_region32_init(&sd);
	n = scene_items(desktop_tree, &so->v, node_src, &out, it, who,
	    BUS_SCENE_ITEMS_MAX, &over, &sd);
	/*
	 * An item's IMPORT out: the screen keeps its last frame.  The walk
	 * took the nodes' damage; the SCENE at the reply draws them whole.
	 */
	if (out) {
		pixman_region32_fini(&sd);
		wl_list_for_each(sn, &screen.nodes, link)
			sn->whole = 1;
		return;
	}
	if (over && !so->over_said++)
		warnx("screen: output %s: more than %d items; the topmost "
		    "left out", o->name, BUS_SCENE_ITEMS_MAX);
	/* A given buffer covers the output alone: dom0 commits it. */
	if ((so->direct = out_direct(so, it, who, n)) != NULL) {
		pixman_region32_fini(&sd);
		return;
	}
	nd = scene_damage(so->sent ? so->item : NULL, so->who, so->n, it, who,
	    n, &sd, &so->v, d);
	pixman_region32_fini(&sd);
	if (nd < 0)
		return;
	if (send_scene(so, it, n, d, nd) != 0) {
		screen_close("a SCENE could not be queued");
		return;
	}
	memcpy(so->item, it, n * sizeof(it[0]));
	memcpy(so->who, who, n * sizeof(who[0]));
	out_names(so, it, who, n);
	so->n = n;
	so->sent = 1;
	so->inflight = 1;
	scene_told();
}

/* --- What the sessions are offered ------------------------------------ */

bool
screen_draws(void)
{
	size_t	i;

	if (!screen.up || !screen.drew)
		return (false);
	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o != NULL && screen.out[i].ended)
			return (false);
	return (true);
}

size_t
screen_modifiers(uint64_t *mod, size_t max)
{
	size_t	i, k, n = 0;

	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		for (k = 0; screen.out[i].o != NULL && screen.out[i].epoch != 0 &&
		    k < screen.out[i].ep.n && n < max; k++)
			if (!mod_in(mod, n, screen.out[i].ep.l[k].modifier))
				mod[n++] = screen.out[i].ep.l[k].modifier;
	return (n);
}

/*
 * The sessions told when screen_draws changes (decisions 12 and 19):
 * every session's offer made again, modifiers from the screen's first
 * frame on, none -- copy mode -- once it ends, or ends for an output.
 */
static void
draws_check(void)
{
	bool	d = screen_draws();

	if (d == (screen.draws != 0))
		return;
	screen.draws = d;
	warnx("screen: %s", d ? "it draws the desktop: the sessions may "
	    "send their frames as dma-bufs" : "it draws no more: the "
	    "sessions copy their frames");
	session_bus_offer_changed();
}

/* --- The screen's messages ---------------------------------------------- */

static struct screen_out *
out_of_epoch(uint64_t epoch)
{
	size_t	i;

	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o != NULL && screen.out[i].epoch == epoch)
			return (&screen.out[i]);
	return (NULL);
}

static struct screen_out *
out_of_serial(uint64_t serial)
{
	size_t	i;

	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o != NULL &&
		    fbuf_get(&screen.out[i].fs, serial) != NULL)
			return (&screen.out[i]);
	return (NULL);
}

/*
 * ba's dma-buf fd, from the bus or the EXPORT: fbuf_check's checks
 * against so's epoch, then held.  A frame that fails is the screen's
 * end (decision 12): -1.  fd is taken.
 */
static int
frame_take(struct screen_out *so, const struct bus_buf_add *ba, int fd)
{
	struct scr_fb	*fb;
	const char	*why;

	if (fbuf_check(fd, ba, &so->ep, "i915", "/proc/self/fdinfo",
	    &why) != 0) {
		if (fd >= 0)
			(void)close(fd);
		warnx("screen: output %s: a frame refused: %s", so->o->name,
		    why);
		return (-1);
	}
	if ((fb = scr_fb_new(so, fd, ba)) == NULL)
		return (0);
	if (fbuf_add(&so->fs, ba->serial, ba->width, ba->height, fb) != 0)
		wlr_buffer_drop(&fb->d.base);
	/* Its first frame: the sessions' modifiers follow it. */
	screen.drew = 1;
	draws_check();
	return (0);
}

/* The bus read again, after an EXPORT's reply or its timeout. */
static void
bus_resume(void)
{
	if (screen.ftimer != NULL)
		wl_event_source_timer_update(screen.ftimer, 0);
	if (screen.source != NULL)
		wl_event_source_fd_update(screen.source, WL_EVENT_READABLE |
		    (bus_conn_queued(&screen.conn) > 0 ? WL_EVENT_WRITABLE :
		    0));
}

/*
 * One of the screen's messages: BUF_ADD of an epoch given, its rate and
 * its serial checked, its buffer beside it or, in the VM, by resource id
 * from its vmm-gfx (EXPORT, the bus not read meanwhile: 1); BUF_FRAME of
 * a buffer held, with its output's SCENE in flight; BUF_REMOVE.  -1, a
 * message the screen may not send: it is closed.
 */
static int
screen_msg(struct bus_msg *m, int fd)
{
	struct screen_out	*so;
	struct scr_fb		*fb;

	switch (m->hdr.type) {
	case BUS_MSG_PONG:
		break;
	case BUS_MSG_BUF_ADD:
		if (bus_msg_validate_buf_add(&m->u.buf_add) != 0)
			goto bad;
		/* An epoch left: the buffer is not of this one. */
		if ((so = out_of_epoch(m->u.buf_add.epoch)) == NULL) {
			if (m->u.buf_add.epoch > screen.epoch)
				goto bad;
			break;
		}
		if (!fbuf_rate(&screen.bucket, session_now_ms()) ||
		    fbuf_admit(&so->fs, m->u.buf_add.serial) != 0)
			goto bad;
		if (fd >= 0)
			return (frame_take(so, &m->u.buf_add, fd));
		if (m->u.buf_add.res == 0 ||
		    fchan_export(&screen.fc, &m->u.buf_add) != 0)
			return (-1);
		wl_event_source_fd_update(screen.source, 0);
		wl_event_source_timer_update(screen.ftimer, FCHAN_EXPORT_MS);
		return (1);
	case BUS_MSG_BUF_FRAME:
		if ((so = out_of_serial(m->u.buf_frame.serial)) == NULL)
			break;		/* of an epoch left */
		if (bus_msg_validate_buf_frame(&m->u.buf_frame,
		    (uint64_t)so->v.width, (uint64_t)so->v.height) != 0 ||
		    !so->inflight)
			goto bad;
		so->inflight = 0;
		fb = fbuf_get(&so->fs, m->u.buf_frame.serial);
		(void)fbuf_frame(&so->fs, m->u.buf_frame.serial,
		    m->u.buf_frame.damage, (size_t)m->u.buf_frame.n,
		    wl_dmabuf_done(&fb->d));
		screen_releases();
		/* What changed while it was in flight goes now. */
		wlr_output_schedule_frame(so->o);
		break;
	case BUS_MSG_BUF_REMOVE:
		if (bus_msg_validate_buf_remove(&m->u.buf_remove) != 0)
			goto bad;
		if ((so = out_of_serial(m->u.buf_remove.serial)) != NULL)
			(void)fbuf_remove(&so->fs, m->u.buf_remove.serial);
		break;
	default:
		goto bad;
	}
	if (fd >= 0)
		(void)close(fd);
	return (0);
bad:
	if (fd >= 0)
		(void)close(fd);
	return (-1);
}

static int	screen_readable(int, uint32_t, void *);

/* vmm-gfx's reply to the EXPORT out: its frame taken; the bus read on. */
static int
frame_readable(int fd, uint32_t mask, void *data)
{
	struct bus_buf_add	 ba;
	struct screen_out	*so;
	const char		*why;
	int			 bfd, rv;

	(void)fd;
	(void)mask;
	(void)data;
	so = out_of_epoch(screen.fc.ba.epoch);
	rv = fchan_reply(&screen.fc, so != NULL ? so->epoch : 0, &bfd, &ba,
	    &why);
	switch (rv) {
	case FCHAN_NONE:
		if (screen.fc.out)
			return (0);
		break;
	case FCHAN_BUF:
		if (so == NULL || frame_take(so, &ba, bfd) != 0) {
			screen_close("a frame of its vmm-gfx refused");
			return (0);
		}
		break;
	case FCHAN_FAILED:
		warnx("screen: its vmm-gfx did not export a frame");
		break;
	default:
		screen_close(why != NULL ? why : "its frame channel ended");
		return (0);
	}
	bus_resume();
	return (screen_readable(screen.conn.fd, WL_EVENT_READABLE, NULL));
}

/* An EXPORT unanswered: the screen's end, as a refusal is. */
static int
frame_timeout(void *data)
{
	(void)data;
	fchan_timeout(&screen.fc);
	screen_close("its vmm-gfx did not answer an EXPORT");
	return (0);
}

void
screen_close(const char *why)
{
	struct screen_src	*s, *ts;
	struct screen_node	*n, *tn;
	size_t			 i;
	int			 k;

	lists_init();
	if (why != NULL && screen.fd[0] != -1)
		warnx("screen: %s; its ends closed", why);
	if (screen.source != NULL)
		wl_event_source_remove(screen.source);
	screen.source = NULL;
	if (screen.isource != NULL)
		wl_event_source_remove(screen.isource);
	screen.isource = NULL;
	if (screen.fsource != NULL)
		wl_event_source_remove(screen.fsource);
	screen.fsource = NULL;
	if (screen.ftimer != NULL)
		wl_event_source_remove(screen.ftimer);
	screen.ftimer = NULL;
	if (screen.itimer != NULL)
		wl_event_source_remove(screen.itimer);
	screen.itimer = NULL;
	if (screen.rel_idle != NULL)
		wl_event_source_remove(screen.rel_idle);
	screen.rel_idle = NULL;
	/* The frame end is the fchan's to close. */
	if (screen.fc.fd != -1) {
		fchan_close(&screen.fc);
		screen.fd[1] = -1;
	}
	if (screen.conn.fd != -1)
		bus_conn_close(&screen.conn);
	screen.conn.fd = -1;
	/* The import end is the imp's to close; the rest ours. */
	if (screen.imp.fd != -1) {
		imp_close(&screen.imp);
		screen.fd[2] = -1;
	}
	for (k = 0; k < 3; k++) {
		if (screen.fd[k] != -1)
			(void)close(screen.fd[k]);
		screen.fd[k] = -1;
	}
	/* Its sources and frames go with it; ids start over with the next. */
	wl_list_for_each_safe(s, ts, &screen.srcs, link) {
		if (s->addon_on)
			wlr_addon_finish(&s->addon);
		src_free(s);
	}
	wl_list_for_each_safe(n, tn, &screen.nodes, link) {
		wlr_addon_finish(&n->addon);
		node_free(n);
	}
	/*
	 * Its last frame stays on each output till the scene draws it
	 * there, whole, at the output's next frame (decision 12).
	 */
	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o != NULL) {
			wlr_output_schedule_frame(screen.out[i].o);
			out_destroy(&screen.out[i].destroy, NULL);
		}
	screen.next_id = 0;
	screen.ids_said = 0;
	screen.ntold = 0;
	memset(&screen.bucket, 0, sizeof(screen.bucket));
	screen.pro = 0;
	screen.up = 0;
	screen.drew = 0;
	/* Every session in copy mode till the next screen's first frame. */
	draws_check();
}

/* An import answered: OK, its SRC_ADD; refused, its item stays out. */
static void
import_replied(uint32_t id, uint32_t code)
{
	struct screen_src	*s;
	struct wl_list		*l;
	struct bus_msg		 m;
	size_t			 i;

	for (l = screen.srcs.next; l != &screen.srcs; l = l->next) {
		s = wl_container_of(l, s, link);
		if (s->id != id)
			continue;
		if (code != VGF_OK) {
			warnx("screen: import %u refused (%u)", id, code);
			s->state = s->state == SRC_GONE ? SRC_GONE :
			    SRC_REFUSED;
			if (s->state == SRC_GONE)
				src_free(s);
			return;
		}
		if (s->state == SRC_GONE) {
			(void)imp_drop(&screen.imp, id);
			src_free(s);
			return;
		}
		memset(&m, 0, sizeof(m));
		m.hdr.type = BUS_MSG_SRC_ADD;
		m.hdr.len = sizeof(m.u.src_add);
		m.u.src_add = s->sa;
		if (bus_msg_validate_src_add(&m.u.src_add) != 0 ||
		    send_msg(&m) != 0) {
			screen_close("a source could not be named");
			return;
		}
		s->state = SRC_HELD;
		/* The item it holds back goes in the next frame. */
		for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
			if (screen.out[i].o != NULL)
				wlr_output_schedule_frame(screen.out[i].o);
		return;
	}
}

/* An IMPORT unanswered: the screen's end, as an EXPORT's is. */
static int
import_timeout(void *data)
{
	(void)data;
	screen_close("its vmm-gfx did not answer an IMPORT");
	return (0);
}

static int
import_readable(int fd, uint32_t mask, void *data)
{
	const char	*why;
	uint32_t	 id, code;
	int		 rv;

	(void)fd;
	(void)mask;
	(void)data;
	while ((rv = imp_reply(&screen.imp, &id, &code, &why)) == IMP_REPLY)
		import_replied(id, code);
	/* The oldest out answered: the next has its time from now. */
	if (screen.itimer != NULL)
		wl_event_source_timer_update(screen.itimer,
		    screen.imp.n > 0 ? SCREEN_IMPORT_MS : 0);
	if (rv == IMP_ENDED)
		screen_close("its import channel ended");
	else if (rv == IMP_BROKE)
		screen_close(why);
	return (0);
}

static int
screen_readable(int fd, uint32_t mask, void *data)
{
	struct bus_msg	msg;
	int		rv;

	(void)fd;
	(void)data;
	if ((mask & WL_EVENT_WRITABLE) &&
	    (rv = bus_conn_flush(&screen.conn)) != 1) {
		if (rv == -1) {
			screen_close("its bus could not be written");
			return (0);
		}
		wl_event_source_fd_update(screen.source, WL_EVENT_READABLE);
	}
	/*
	 * The VMM's prologue first, as a VM session's (wl_session.c,
	 * bus_session_take_fb): its pixel window, sent before the guest
	 * exists, on a connection of its own so the guest's sequence starts
	 * fresh.  The screen draws by its GPU: the window is dropped.
	 */
	if (!screen.pro && (mask & WL_EVENT_READABLE)) {
		struct bus_conn	pro;
		int		pfd;

		bus_conn_init(&pro, screen.conn.fd, BUS_ROLE_COMPOSITOR);
		rv = bus_conn_recv_fd(&pro, &msg, &pfd);
		if (pfd >= 0)
			(void)close(pfd);
		if (rv != 0 || msg.hdr.type != BUS_MSG_SHM_CREATE) {
			screen_close("no pixel window from its VMM");
			return (0);
		}
		screen.pro = 1;
	}
	while ((rv = bus_conn_recv_nb(&screen.conn, &msg)) == 0) {
		if (screen.up) {
			if ((rv = screen_msg(&msg,
			    bus_conn_take_fd(&screen.conn))) == -1) {
				screen_close("it sent what it may not");
				return (0);
			}
			if (rv == 1)	/* an EXPORT out: not read till it ends */
				return (0);
			continue;
		}
		if (bus_conn_hello_take(&screen.conn, &msg) != 0 ||
		    screen.conn.peer_minor < BUS_MINOR_SCENE) {
			screen_close("its handshake failed, or is older than "
			    "the scene's minor");
			return (0);
		}
		screen.up = 1;
		warnx("screen: up, gen %llu, bus minor %llu",
		    (unsigned long long)screen.gen,
		    (unsigned long long)screen.conn.peer_minor);
		/* Every output's first SCENE, whole. */
		{
			struct wlr_output_layout_output	*lo;

			wl_list_for_each(lo, &output_layout->outputs, link)
				wlr_output_schedule_frame(lo->output);
		}
	}
	if (rv == -1 || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
		screen_close(gone_why(mask));
	return (0);
}

void
screen_end(uint64_t gen, uint64_t tag, int fd)
{
	lists_init();
	if (gen != screen.gen) {
		screen_close(screen.fd[0] != -1 ? "a new start" : NULL);
		screen.gen = gen;
	}
	if (screen.fd[tag - 1] != -1) {
		(void)close(fd);
		screen_close("an end sent twice");
		return;
	}
	screen.fd[tag - 1] = fd;
	if (screen.fd[0] == -1 || screen.fd[1] == -1 || screen.fd[2] == -1)
		return;
	bus_conn_init(&screen.conn, screen.fd[0], BUS_ROLE_COMPOSITOR);
	imp_init(&screen.imp, screen.fd[2]);
	fchan_init(&screen.fc, screen.fd[1]);
	if (bus_conn_set_nonblock(&screen.conn) != 0 ||
	    bus_conn_hello_send(&screen.conn) != 0) {
		screen_close("its handshake could not start");
		return;
	}
	screen.source = wl_event_loop_add_fd(wl_display_get_event_loop(wl_dpy),
	    screen.conn.fd, WL_EVENT_READABLE, screen_readable, NULL);
	screen.isource = wl_event_loop_add_fd(
	    wl_display_get_event_loop(wl_dpy), screen.fd[2],
	    WL_EVENT_READABLE, import_readable, NULL);
	screen.fsource = wl_event_loop_add_fd(
	    wl_display_get_event_loop(wl_dpy), screen.fd[1],
	    WL_EVENT_READABLE, frame_readable, NULL);
	screen.ftimer = wl_event_loop_add_timer(
	    wl_display_get_event_loop(wl_dpy), frame_timeout, NULL);
	screen.itimer = wl_event_loop_add_timer(
	    wl_display_get_event_loop(wl_dpy), import_timeout, NULL);
	if (screen.source == NULL || screen.isource == NULL ||
	    screen.fsource == NULL || screen.ftimer == NULL ||
	    screen.itimer == NULL)
		screen_close("its bus could not be watched");
}
