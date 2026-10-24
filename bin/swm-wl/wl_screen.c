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
 * into a dumb buffer of dom0's, which it only writes.  An item whose
 * source is not held yet is left out of the SCENE.  Every send is
 * queued (bus_conn_queue): dom0 never waits on the screen.
 *
 * What the screen draws is not shown yet: each BUF_FRAME is released at
 * once.
 */

#include "wl_screen.h"
#include "wl_import.h"
#include "wl_scene.h"

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/addon.h>
#include <wlr/util/box.h>

#include "lib/libbus/bus_conn.h"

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
	const void		*who[BUS_SCENE_ITEMS_MAX];
	uint64_t		 serial[BUS_BUF_LIVE];	/* its BUF_ADDs */
};

static struct {
	uint64_t		 gen;
	int			 fd[3];	/* bus, frame, import; -1 */
	struct bus_conn		 conn;
	struct wl_event_source	*source;
	struct wl_event_source	*isource;
	struct imp		 imp;
	int			 up;	/* the handshake done */
	uint64_t		 epoch;	/* the last given, across outputs */
	uint32_t		 next_id;	/* the last id given */
	int			 ids_said;
	struct wl_list		 srcs, nodes;
	struct screen_out	 out[BUS_SCENE_OUTPUTS];
} screen = { .fd = { -1, -1, -1 }, .conn = { .fd = -1, .recv_fd = -1 },
    .imp = { .fd = -1 } };

static int	screen_owner;	/* the addons' owner */

static void	src_free(struct screen_src *);

static void
lists_init(void)
{
	if (screen.srcs.next == NULL) {
		wl_list_init(&screen.srcs);
		wl_list_init(&screen.nodes);
	}
}

static const char *
gone_why(uint32_t mask)
{
	return ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) ?
	    "bus hangup/error" : "bus recv error");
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

/*
 * scene_items' source of a buffer node: its id, once held; the damage
 * since the last SCENE, in the buffer.  A buffer of pixels is copied
 * into its source here, its damage only, the whole when it is new.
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

	(void)arg;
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
		pixman_region32_clear(damage);
		return (0);
	}
	return (s->id);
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
	memset(so, 0, sizeof(*so));
}

/*
 * The modifiers dom0 shows the composited frame with (decision 9): the
 * primary plane's for XRGB8888, those the layout function knows, no
 * CCS.  Their count.
 */
static uint64_t
out_modifiers(struct wlr_output *o, uint64_t *mod)
{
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
	m.u.screen_output.n = out_modifiers(o, m.u.screen_output.modifier);
	if (bus_msg_validate_screen_output(&m.u.screen_output) != 0 ||
	    send_msg(&m) != 0)
		return (NULL);
	so->epoch = screen.epoch;
	so->v = v;
	so->sent = 0;
	so->inflight = 0;
	so->n = 0;
	memset(so->serial, 0, sizeof(so->serial));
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

void
screen_frame(struct wlr_output *o)
{
	static struct bus_scene_item	 it[BUS_SCENE_ITEMS_MAX];
	static const void		*who[BUS_SCENE_ITEMS_MAX];
	struct bus_buf_rect		 d[BUS_SCENE_DAMAGE];
	struct screen_out		*so;
	pixman_region32_t		 sd;
	size_t				 n;
	int				 over, nd;

	if (!screen.up || (so = out_get(o)) == NULL || so->inflight)
		return;
	pixman_region32_init(&sd);
	n = scene_items(desktop_tree, &so->v, node_src, NULL, it, who,
	    BUS_SCENE_ITEMS_MAX, &over, &sd);
	if (over && !so->over_said++)
		warnx("screen: output %s: more than %d items; the topmost "
		    "left out", o->name, BUS_SCENE_ITEMS_MAX);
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
	so->n = n;
	so->sent = 1;
	so->inflight = 1;
}

/* --- The screen's messages ---------------------------------------------- */

static struct screen_out *
out_of_serial(uint64_t serial, size_t *slot)
{
	size_t	i, k;

	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		for (k = 0; screen.out[i].o != NULL && k < BUS_BUF_LIVE; k++)
			if (screen.out[i].serial[k] == serial) {
				*slot = k;
				return (&screen.out[i]);
			}
	return (NULL);
}

/*
 * One of the screen's messages: BUF_ADD of an epoch given, BUF_FRAME of
 * a buffer added with a SCENE in flight, BUF_REMOVE of one added.  The
 * frame is released at once.  -1, a message the screen
 * may not send: it is closed.
 */
static int
screen_msg(struct bus_msg *m, int fd)
{
	struct screen_out	*so = NULL;
	struct bus_msg		 r;
	size_t			 i, k;

	if (fd >= 0)
		(void)close(fd);
	switch (m->hdr.type) {
	case BUS_MSG_PONG:
		return (0);
	case BUS_MSG_BUF_ADD:
		if (bus_msg_validate_buf_add(&m->u.buf_add) != 0)
			return (-1);
		for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
			if (screen.out[i].o != NULL &&
			    screen.out[i].epoch == m->u.buf_add.epoch)
				so = &screen.out[i];
		/* An epoch left: the buffer is not of this one. */
		if (so == NULL)
			return (m->u.buf_add.epoch <= screen.epoch ? 0 : -1);
		if (out_of_serial(m->u.buf_add.serial, &k) != NULL)
			return (-1);
		for (k = 0; k < BUS_BUF_LIVE && so->serial[k] != 0; k++)
			;
		if (k == BUS_BUF_LIVE)
			return (-1);
		so->serial[k] = m->u.buf_add.serial;
		return (0);
	case BUS_MSG_BUF_FRAME:
		if ((so = out_of_serial(m->u.buf_frame.serial, &k)) == NULL)
			return (0);	/* of an epoch left */
		if (bus_msg_validate_buf_frame(&m->u.buf_frame,
		    (uint64_t)so->v.width, (uint64_t)so->v.height) != 0 ||
		    !so->inflight)
			return (-1);
		so->inflight = 0;
		memset(&r, 0, sizeof(r));
		r.hdr.type = BUS_MSG_BUF_RELEASE;
		r.hdr.len = sizeof(r.u.buf_release);
		r.u.buf_release.n = 1;
		r.u.buf_release.serial[0] = m->u.buf_frame.serial;
		if (send_msg(&r) != 0)
			return (-1);
		/* What changed while it was in flight goes now. */
		wlr_output_schedule_frame(so->o);
		return (0);
	case BUS_MSG_BUF_REMOVE:
		if ((so = out_of_serial(m->u.buf_remove.serial, &k)) != NULL)
			so->serial[k] = 0;
		return (0);
	default:
		return (-1);
	}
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
	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (screen.out[i].o != NULL)
			out_destroy(&screen.out[i].destroy, NULL);
	screen.next_id = 0;
	screen.ids_said = 0;
	screen.up = 0;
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
	while ((rv = bus_conn_recv_nb(&screen.conn, &msg)) == 0) {
		if (screen.up) {
			if (screen_msg(&msg,
			    bus_conn_take_fd(&screen.conn)) != 0) {
				screen_close("it sent what it may not");
				return (0);
			}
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
	if (screen.source == NULL || screen.isource == NULL)
		screen_close("its bus could not be watched");
}
