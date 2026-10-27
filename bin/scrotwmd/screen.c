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
 * swm-screen -- the screen (doc/design-gfx-all-vm.md, decisions
 * 3 and 4): it composites every session's frame for dom0.  scrotwmd's
 * screen role, a link of its own with no input code in it: no Wayland
 * socket, no seat, no keyboard, no decoder of KEY, POINTER or
 * SURFACE_CONFIGURE.  It reads the scene on its bus (minor 9) and draws
 * each output's frame with GLES2 (screen_draw.h) into a swapchain of its
 * own, at the output's mode size, on the modifiers dom0 offers; each
 * frame buffer goes to dom0 once (BUF_ADD, under a serial never used
 * again), then by serial each frame (BUF_FRAME), locked until dom0's
 * BUF_RELEASE of it.  A new epoch of an output takes its buffers back
 * (BUF_REMOVE).
 *
 * It opens no device: it draws through the one render node file it is
 * given, its GBM device, EGL display and frame buffers all on that file
 * (decision 11 names it).  wlroots' own EGL and allocator would each
 * open the node again by its path.
 *
 * usage: swm-screen	(fd 3: its bus to dom0, fd 4: a render node file)
 * Exit: 0 dom0's SHUTDOWN; 1 the bus; 2 a message it does not take;
 * 3 no GLES2 on the node; 4 the GPU lost; 5 as PID 1, no bus or node.
 *
 * As PID 1 of the screen VM it has neither yet: it mounts
 * devtmpfs, sysfs and proc, opens its bus, the VM's lowest console port
 * (lib/libbus/bus_port.h), and its virtio-gpu's render node, the one the
 * VM has, puts them at 3 and 4, and powers the VM off at its exit.
 */

#include "bin/scrotwmd/screen_draw.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libbus/bus_port.h"

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <virtgpu_drm.h>
#include <xf86drm.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/util/log.h>

#define SCREEN_BUS	3
#define SCREEN_NODE	4

/*
 * Implicit sync off for what the screen only reads, as in dom0 before
 * (bin/swm-wl/main.c): the static Mesa's iris gives a buffer imported
 * and only read EXEC_OBJECT_ASYNC, so a frame does not wait on a
 * session's GPU work.  dom0 names a source's frame only once its poll
 * says the writer is done.
 */
const char	 swm_iris_read_async = 1;

/* An output: its epoch, its swapchain, the serials dom0 has. */
struct scr_out {
	struct bus_screen_output so;	/* epoch 0: none */
	struct wlr_swapchain	*sc;	/* NULL: no frames */
	struct {
		struct wlr_buffer	*b;
		uint64_t		 serial;
		int			 held;	/* framed, locked till its release */
	} s[WLR_SWAPCHAIN_CAP];
	int			 whole;	/* the next BUF_FRAME is whole */
	int			 owed;	/* a SCENE taken and not drawn */
	struct scr_frame	 f;
};

static struct bus_conn		 bus;
static struct gbm_device	*gbm;
static struct wlr_allocator	 alloc;
static struct scr		 scr;
static struct scr_out		 outs[BUS_SCENE_OUTPUTS];
static uint64_t			 serial;	/* the last one used */
/*
 * Its node is virtio-gpu's, the screen VM's: a frame goes by resource id,
 * a VM's form of BUF_ADD.  Else a host's node, as test_screen runs it: its
 * dma-buf beside it, a container's form.
 */
static int			 in_vm;

/* A frame buffer, made on the node's GBM device. */
struct scr_bo {
	struct wlr_buffer		 base;
	struct gbm_bo			*bo;
	struct wlr_dmabuf_attributes	 a;
};

static void
scr_bo_destroy(struct wlr_buffer *wb)
{
	struct scr_bo	*b = wl_container_of(wb, b, base);

	wlr_buffer_finish(wb);
	wlr_dmabuf_attributes_finish(&b->a);
	gbm_bo_destroy(b->bo);
	free(b);
}

static bool
scr_bo_dmabuf(struct wlr_buffer *wb, struct wlr_dmabuf_attributes *a)
{
	struct scr_bo	*b = wl_container_of(wb, b, base);

	*a = b->a;
	return (true);
}

static const struct wlr_buffer_impl scr_bo_impl = {
	.destroy = scr_bo_destroy,
	.get_dmabuf = scr_bo_dmabuf,
};

/* One of fmt's modifiers, for rendering and scanout; NULL, none. */
static struct wlr_buffer *
scr_alloc_create(struct wlr_allocator *a, int w, int h,
    const struct wlr_drm_format *fmt)
{
	struct scr_bo	*b;
	int		 n, p;

	(void)a;
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return (NULL);
	b->bo = gbm_bo_create_with_modifiers2(gbm, (uint32_t)w, (uint32_t)h,
	    fmt->format, fmt->modifiers, (unsigned)fmt->len,
	    GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT);
	if (b->bo == NULL) {
		free(b);
		return (NULL);
	}
	n = gbm_bo_get_plane_count(b->bo);
	b->a.width = w;
	b->a.height = h;
	b->a.format = fmt->format;
	b->a.modifier = gbm_bo_get_modifier(b->bo);
	for (p = 0; n >= 1 && n <= BUS_BUF_PLANES && p < n; p++) {
		if ((b->a.fd[p] = gbm_bo_get_fd_for_plane(b->bo, p)) < 0)
			break;
		b->a.offset[p] = gbm_bo_get_offset(b->bo, p);
		b->a.stride[p] = gbm_bo_get_stride_for_plane(b->bo, p);
		b->a.n_planes = p + 1;
	}
	if (n < 1 || b->a.n_planes != n) {
		wlr_dmabuf_attributes_finish(&b->a);
		gbm_bo_destroy(b->bo);
		free(b);
		return (NULL);
	}
	wlr_buffer_init(&b->base, &scr_bo_impl, w, h);
	return (&b->base);
}

static void
scr_alloc_destroy(struct wlr_allocator *a)
{
	(void)a;
}

static const struct wlr_allocator_interface scr_alloc_impl = {
	.create_buffer = scr_alloc_create,
	.destroy = scr_alloc_destroy,
};

/* Whether ext is a word of list. */
static int
scr_has_ext(const char *list, const char *ext)
{
	const char	*p = list;
	size_t		 n = strlen(ext);

	while (p != NULL && (p = strstr(p, ext)) != NULL) {
		if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
			return (1);
		p += n;
	}
	return (0);
}

/*
 * GLES2 on the node's GBM device, its context as wlroots makes its own
 * (render/egl.c, egl_init): high priority and a lost context told, where
 * offered.  NULL, none.
 */
static struct wlr_renderer *
scr_gles2(void)
{
	struct wlr_egl	*egl;
	EGLDisplay	 dpy;
	EGLContext	 ctx;
	EGLint		 attr[7];
	const char	*ext;
	int		 i = 0;

	dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) ||
	    !eglBindAPI(EGL_OPENGL_ES_API))
		return (NULL);
	ext = eglQueryString(dpy, EGL_EXTENSIONS);
	attr[i++] = EGL_CONTEXT_CLIENT_VERSION;
	attr[i++] = 2;
	if (scr_has_ext(ext, "EGL_IMG_context_priority")) {
		attr[i++] = EGL_CONTEXT_PRIORITY_LEVEL_IMG;
		attr[i++] = EGL_CONTEXT_PRIORITY_HIGH_IMG;
	}
	if (scr_has_ext(ext, "EGL_EXT_create_context_robustness")) {
		attr[i++] = EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT;
		attr[i++] = EGL_LOSE_CONTEXT_ON_RESET_EXT;
	}
	attr[i] = EGL_NONE;
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attr);
	if (ctx == EGL_NO_CONTEXT ||
	    (egl = wlr_egl_create_with_context(dpy, ctx)) == NULL)
		return (NULL);
	return (wlr_gles2_renderer_create(egl));
}

static void
scr_lost(struct wl_listener *l, void *data)
{
	(void)l;
	(void)data;
	errx(4, "the GPU was lost");
}

static struct wl_listener	 scr_lost_l = { .notify = scr_lost };

static int
scr_send(const struct bus_msg *m, int fd)
{
	if (bus_conn_send_fd(&bus, m, fd) != 0) {
		wlr_log(WLR_ERROR, "screen: a send failed");
		return (-1);
	}
	return (0);
}

/*
 * The output's buffers go: each dom0 has is removed (BUF_REMOVE; a
 * release that comes after names a serial no longer held), the locks
 * held for dom0 let go, and its frame forgotten.
 */
static void
scr_out_drop(struct scr_out *o)
{
	struct bus_msg	m;
	size_t		i;

	for (i = 0; i < WLR_SWAPCHAIN_CAP; i++) {
		if (o->s[i].b == NULL)
			continue;
		memset(&m, 0, sizeof(m));
		m.hdr.type = BUS_MSG_BUF_REMOVE;
		m.hdr.len = sizeof(m.u.buf_remove);
		m.u.buf_remove.serial = o->s[i].serial;
		(void)scr_send(&m, -1);
		if (o->s[i].held)
			wlr_buffer_unlock(o->s[i].b);
		memset(&o->s[i], 0, sizeof(o->s[i]));
	}
	if (o->sc != NULL) {
		wlr_swapchain_destroy(o->sc);
		o->sc = NULL;
	}
	if (o->so.epoch != 0)
		scr_frame_fini(&o->f);
	o->owed = 0;
}

/*
 * A frame buffer's virtio-gpu resource, which dom0 asks the screen's
 * vmm-gfx to EXPORT: its GBM object's own handle, Mesa's on
 * this file, asked and never closed.  0 when it has none.
 */
static uint32_t
scr_res(struct wlr_buffer *wb)
{
	struct scr_bo				*b;
	struct drm_virtgpu_resource_info	 ri;

	if (wb->impl != &scr_bo_impl)
		return (0);
	b = wl_container_of(wb, b, base);
	memset(&ri, 0, sizeof(ri));
	ri.bo_handle = gbm_bo_get_handle(b->bo).u32;
	if (drmIoctl(SCREEN_NODE, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &ri) != 0)
		return (0);
	return (ri.res_handle);
}

/*
 * Each import's GEM handle on this file, by its source's id: open while
 * the source lives.  Closing the last handle of an object in a file
 * detaches its resource from the file's context, and the host's native
 * context frees an import's object then and can never make it again
 * (virglrenderer's i915_renderer_attach_resource): so the renderer's own
 * import of the dma-buf must find this handle, not make a new one.
 */
static struct {
	uint32_t	id, handle, res;
} scr_imp[SCR_SRC_MAX];

/*
 * An import's dma-buf in this VM (doc/design-gfx-all-vm.md, decision 5):
 * a blob of blob id id | 1 << 31, size its size, neither MAPPABLE nor
 * SHAREABLE, on this file's context, which the screen's vmm-gfx fills
 * from its table of imports, once; its GEM object exported here, its
 * handle kept in scr_imp until its source goes (scr_import_end).  The
 * dma-buf, or -1.
 */
static int
scr_import(const struct bus_src_add *sa)
{
	struct drm_virtgpu_resource_create_blob	cb;
	size_t					i;
	int					fd = -1;

	for (i = 0; i < SCR_SRC_MAX && scr_imp[i].id != 0; i++)
		;
	if (i == SCR_SRC_MAX)
		return (-1);
	memset(&cb, 0, sizeof(cb));
	cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	cb.size = sa->size;
	cb.blob_id = sa->id | BUS_SRC_IMPORT_MAX;
	if (drmIoctl(SCREEN_NODE, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB,
	    &cb) != 0)
		return (-1);
	if (drmPrimeHandleToFD(SCREEN_NODE, cb.bo_handle, DRM_CLOEXEC,
	    &fd) != 0) {
		(void)drmCloseBufferHandle(SCREEN_NODE, cb.bo_handle);
		return (-1);
	}
	scr_imp[i].id = (uint32_t)sa->id;
	scr_imp[i].handle = cb.bo_handle;
	scr_imp[i].res = cb.res_handle;
	return (fd);
}

/*
 * Source id gone, its texture first: the renderer's release closed the
 * import's handle if it imported it; else it is still this import's, the
 * same resource behind it, and closed here.
 */
static void
scr_import_end(uint32_t id)
{
	struct drm_virtgpu_resource_info	ri;
	size_t					i;

	for (i = 0; i < SCR_SRC_MAX && scr_imp[i].id != id; i++)
		;
	if (id == 0 || i == SCR_SRC_MAX)
		return;
	memset(&ri, 0, sizeof(ri));
	ri.bo_handle = scr_imp[i].handle;
	if (drmIoctl(SCREEN_NODE, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &ri) == 0 &&
	    ri.res_handle == scr_imp[i].res)
		(void)drmCloseBufferHandle(SCREEN_NODE, scr_imp[i].handle);
	memset(&scr_imp[i], 0, sizeof(scr_imp[i]));
}

/*
 * SRC_ADD: an import made a dma-buf here, then taken as dma-buf's are;
 * an import with a descriptor beside it refused.
 */
static const char *
scr_src(const struct bus_src_add *sa, int fd)
{
	struct bus_src_add	d;
	const char		*why;

	if (sa->kind != BUS_SRC_IMPORT)
		return (scr_src_add(&scr, sa, fd));
	if (fd >= 0) {
		(void)close(fd);
		return ("a descriptor beside an import");
	}
	if (bus_msg_validate_src_add(sa) != 0)
		return ("invalid");
	if (!in_vm || (fd = scr_import(sa)) < 0)
		return ("its import is not this VM's");
	d = *sa;
	d.kind = BUS_SRC_DMABUF;
	d.size = 0;
	if ((why = scr_src_add(&scr, &d, fd)) != NULL)
		scr_import_end((uint32_t)sa->id);
	return (why);
}

/*
 * The buffer's serial, BUF_ADD sent the first time it is framed: in the
 * VM by its resource id and no descriptor, as a dma-buf does not cross
 * it; else its dma-buf beside it; 0.
 */
static uint64_t
scr_serial(struct scr_out *o, struct wlr_buffer *b)
{
	struct wlr_dmabuf_attributes	 a;
	struct bus_msg			 m;
	size_t				 i, slot = WLR_SWAPCHAIN_CAP;
	uint32_t			 res;
	int				 p;

	for (i = 0; i < WLR_SWAPCHAIN_CAP; i++) {
		if (o->s[i].b == b)
			return (o->s[i].serial);
		if (o->s[i].b == NULL && slot == WLR_SWAPCHAIN_CAP)
			slot = i;
	}
	res = 0;
	if (slot == WLR_SWAPCHAIN_CAP || !wlr_buffer_get_dmabuf(b, &a) ||
	    (in_vm && (res = scr_res(b)) == 0))
		return (0);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_ADD;
	m.hdr.len = sizeof(m.u.buf_add);
	m.u.buf_add.epoch = o->so.epoch;
	m.u.buf_add.serial = serial + 1;
	m.u.buf_add.width = (uint64_t)b->width;
	m.u.buf_add.height = (uint64_t)b->height;
	m.u.buf_add.format = BUS_BUF_XRGB8888;
	m.u.buf_add.modifier = a.modifier;
	m.u.buf_add.planes = (uint64_t)a.n_planes;
	/* Every plane is in the first plane's object (Intel's GBM). */
	for (p = 0; p < a.n_planes; p++) {
		m.u.buf_add.offset[p] = a.offset[p];
		m.u.buf_add.stride[p] = a.stride[p];
	}
	m.u.buf_add.res = res;
	if (bus_msg_validate_buf_add(&m.u.buf_add) != 0 ||
	    scr_send(&m, in_vm ? -1 : a.fd[0]) != 0)
		return (0);
	o->s[slot].b = b;
	o->s[slot].serial = ++serial;
	return (serial);
}

/*
 * The output's last good SCENE drawn, when one is owed and a buffer is
 * free, and sent: BUF_FRAME with what changed since the frame before,
 * more than BUS_BUF_DAMAGE rects as their extents, the whole after a
 * frame not sent.  A buffer the swapchain cannot make with none held
 * ends the output's frames this epoch: dom0 sees none come.
 */
static void
scr_out_draw(struct scr_out *o)
{
	struct bus_msg		 m;
	struct wlr_buffer	*b;
	pixman_region32_t	 chg;
	pixman_box32_t		*r;
	const char		*why;
	uint64_t		 sn;
	size_t			 i;
	int			 n, held = 0;

	if (!o->owed || o->sc == NULL)
		return;
	if ((b = wlr_swapchain_acquire(o->sc)) == NULL) {
		for (i = 0; i < WLR_SWAPCHAIN_CAP; i++)
			held += o->s[i].held;
		if (held == 0) {
			wlr_log(WLR_ERROR, "screen: output %llu: no buffer on "
			    "the modifiers offered",
			    (unsigned long long)o->so.output);
			scr_out_drop(o);
			scr_frame_init(&o->f, o->so.width, o->so.height);
		}
		return;
	}
	o->owed = 0;
	pixman_region32_init(&chg);
	if ((why = scr_draw(&scr, &o->f, b, &chg)) != NULL) {
		wlr_log(WLR_ERROR, "screen: output %llu: SCENE %llu not "
		    "drawn: %s", (unsigned long long)o->so.output,
		    (unsigned long long)o->f.seq, why);
		goto out;
	}
	if ((sn = scr_serial(o, b)) == 0) {
		o->whole = 1;
		goto out;
	}
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_BUF_FRAME;
	m.hdr.len = sizeof(m.u.buf_frame);
	m.u.buf_frame.serial = sn;
	r = pixman_region32_rectangles(&chg, &n);
	if (n > BUS_BUF_DAMAGE) {
		r = pixman_region32_extents(&chg);
		n = 1;
	}
	for (i = 0; !o->whole && i < (size_t)n; i++) {
		m.u.buf_frame.damage[i].x = (uint64_t)r[i].x1;
		m.u.buf_frame.damage[i].y = (uint64_t)r[i].y1;
		m.u.buf_frame.damage[i].w = (uint64_t)(r[i].x2 - r[i].x1);
		m.u.buf_frame.damage[i].h = (uint64_t)(r[i].y2 - r[i].y1);
	}
	m.u.buf_frame.n = o->whole ? 0 : (uint64_t)n;
	if (scr_send(&m, -1) != 0) {
		o->whole = 1;
		goto out;
	}
	/* The acquire's lock is held for dom0 till its release. */
	for (i = 0; b != NULL && i < WLR_SWAPCHAIN_CAP; i++)
		if (o->s[i].b == b && !o->s[i].held) {
			o->s[i].held = 1;
			b = NULL;
		}
	o->whole = 0;
out:
	if (b != NULL)
		wlr_buffer_unlock(b);
	pixman_region32_fini(&chg);
}

static struct scr_out *
scr_out(uint64_t output)
{
	if (output < 1 || output > BUS_SCENE_OUTPUTS ||
	    outs[output - 1].so.epoch == 0)
		return (NULL);
	return (&outs[output - 1]);
}

/*
 * SCREEN_OUTPUT: an output's new epoch.  Its old buffers go, its frame
 * starts empty, and a swapchain on the modifiers offered is made; none
 * offered, it draws no frame.
 */
static const char *
scr_screen_output(const struct bus_screen_output *so)
{
	struct wlr_drm_format	 fmt;
	struct scr_out		*o;
	uint64_t		 mods[BUS_BUF_MODIFIERS];
	size_t			 i;

	if (bus_msg_validate_screen_output(so) != 0)
		return ("invalid");
	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		if (outs[i].so.epoch == so->epoch)
			return ("an epoch already used");
	o = &outs[so->output - 1];
	scr_out_drop(o);
	o->so = *so;
	o->whole = 1;
	scr_frame_init(&o->f, so->width, so->height);
	if (so->n == 0)
		return (NULL);
	memcpy(mods, so->modifier, sizeof(mods));
	memset(&fmt, 0, sizeof(fmt));
	fmt.format = DRM_FORMAT_XRGB8888;
	fmt.len = fmt.capacity = (size_t)so->n;
	fmt.modifiers = mods;
	if ((o->sc = wlr_swapchain_create(&alloc, (int)so->width,
	    (int)so->height, &fmt)) == NULL)
		return ("no swapchain");
	return (NULL);
}

/* BUF_RELEASE: dom0 no longer shows these; frames owed are drawn. */
static const char *
scr_release(const struct bus_buf_release *rl)
{
	uint64_t	k;
	size_t		i, j;

	if (bus_msg_validate_buf_release(rl) != 0)
		return ("invalid");
	for (k = 0; k < rl->n; k++)
		for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
			for (j = 0; j < WLR_SWAPCHAIN_CAP; j++)
				if (outs[i].s[j].held &&
				    outs[i].s[j].serial == rl->serial[k]) {
					outs[i].s[j].held = 0;
					wlr_buffer_unlock(outs[i].s[j].b);
				}
	for (i = 0; i < BUS_SCENE_OUTPUTS; i++)
		scr_out_draw(&outs[i]);
	return (NULL);
}

static void
scr_msg(struct bus_msg *m, int fd)
{
	struct scr_out	*o;
	struct bus_msg	 r;
	const char	*why = NULL;

	switch (m->hdr.type) {
	case BUS_MSG_PING:
		memset(&r, 0, sizeof(r));
		r.hdr.type = BUS_MSG_PONG;
		(void)scr_send(&r, -1);
		break;
	case BUS_MSG_SHUTDOWN:
		exit(0);
	case BUS_MSG_SCREEN_OUTPUT:
		why = scr_screen_output(&m->u.screen_output);
		break;
	case BUS_MSG_SRC_ADD:
		why = scr_src(&m->u.src_add, fd);
		fd = -1;
		break;
	case BUS_MSG_SRC_DROP:
		why = scr_src_drop(&scr, &m->u.src_drop);
		if (why == NULL)
			scr_import_end((uint32_t)m->u.src_drop.id);
		break;
	case BUS_MSG_SCENE_ITEMS:
		if ((o = scr_out(m->u.scene_items.output)) == NULL)
			why = "an output not offered";
		else
			why = scr_items(&o->f, &m->u.scene_items);
		break;
	case BUS_MSG_SCENE:
		if ((o = scr_out(m->u.scene.output)) == NULL)
			why = "an output not offered";
		else if ((why = scr_scene(&scr, &o->f, &m->u.scene)) ==
		    NULL) {
			o->owed = 1;
			scr_out_draw(o);
		}
		break;
	case BUS_MSG_BUF_RELEASE:
		why = scr_release(&m->u.buf_release);
		break;
	default:
		errx(2, "a message the screen does not take: 0x%llx",
		    (unsigned long long)m->hdr.type);
	}
	if (fd >= 0)
		(void)close(fd);
	if (why != NULL)
		wlr_log(WLR_ERROR, "screen: message 0x%llx refused: %s",
		    (unsigned long long)m->hdr.type, why);
}

/* PID 1's end, any exit: the VM powered off, which its VMM reads. */
static void
scr_power_off(void)
{
	sync();
	(void)reboot(RB_POWER_OFF);
}

/* fs mounted on where, made first; 0 or -1, said. */
static int
scr_mount(const char *fs, const char *where)
{
	if ((mkdir(where, 0555) != 0 && errno != EEXIST) ||
	    mount(fs, where, fs, MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0) {
		warn("%s", where);
		return (-1);
	}
	return (0);
}

/*
 * The VM's one render node, its virtio-gpu's, which shows a moment after
 * the device probes: /dev/dri scanned BUS_PORT_TRIES times.  The node
 * open, or -1.
 */
static int
scr_node_open(void)
{
	struct dirent	*e;
	DIR		*d;
	char		 path[300];
	int		 t, fd = -1;

	for (t = 0; fd < 0 && t < BUS_PORT_TRIES; t++) {
		if (t > 0)
			(void)poll(NULL, 0, BUS_PORT_PACE_MS);
		if ((d = opendir("/dev/dri")) == NULL)
			continue;
		while (fd < 0 && (e = readdir(d)) != NULL)
			if (strncmp(e->d_name, "renderD", 7) == 0 &&
			    snprintf(path, sizeof(path), "/dev/dri/%s",
			    e->d_name) < (int)sizeof(path))
				fd = open(path, O_RDWR | O_CLOEXEC);
		(void)closedir(d);
	}
	return (fd);
}

/* fd moved to to, close-on-exec off as an inherited one's would be. */
static void
scr_fd_at(int fd, int to)
{
	if (fd != to && (dup2(fd, to) != to || close(fd) != 0))
		errx(5, "fd %d", to);
}

/*
 * As PID 1 (usage above): the mounts, the bus and the node at 3 and 4,
 * each first above them so neither lands on the other's place.
 */
static void
scr_pid1(void)
{
	int	b, n, t;

	if (atexit(scr_power_off) != 0)
		scr_power_off();
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		err(5, "devtmpfs");
	if (scr_mount("sysfs", "/sys") != 0 || scr_mount("proc", "/proc") != 0)
		exit(5);
	if ((b = bus_port_open("/dev", BUS_PORT_TRIES, BUS_PORT_PACE_MS)) < 0)
		errx(5, "no bus port");
	bus_port_wait(b, BUS_PORT_TRIES, BUS_PORT_PACE_MS);
	if ((n = scr_node_open()) < 0)
		errx(5, "no render node");
	if ((t = fcntl(b, F_DUPFD_CLOEXEC, SCREEN_NODE + 1)) < 0 ||
	    close(b) != 0)
		err(5, "fcntl");
	b = t;
	if ((t = fcntl(n, F_DUPFD_CLOEXEC, SCREEN_NODE + 1)) < 0 ||
	    close(n) != 0)
		err(5, "fcntl");
	n = t;
	scr_fd_at(b, SCREEN_BUS);
	scr_fd_at(n, SCREEN_NODE);
}

int
main(void)
{
	struct wlr_renderer	*r;
	struct bus_msg		 m;
	drmVersionPtr		 v;
	int			 fd;

	if (getpid() == 1)
		scr_pid1();
	wlr_log_init(WLR_ERROR, NULL);
	bus_conn_init(&bus, SCREEN_BUS, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&bus) != 0 ||
	    bus.peer_minor < BUS_MINOR_SCENE)
		errx(1, "the bus");
	if ((gbm = gbm_create_device(SCREEN_NODE)) == NULL ||
	    (r = scr_gles2()) == NULL)
		errx(3, "no GLES2 on the render node");
	if ((v = drmGetVersion(SCREEN_NODE)) != NULL) {
		in_vm = v->name != NULL && strcmp(v->name, "virtio_gpu") == 0;
		drmFreeVersion(v);
	}
	wl_signal_add(&r->events.lost, &scr_lost_l);
	wlr_allocator_init(&alloc, &scr_alloc_impl, WLR_BUFFER_CAP_DMABUF);
	scr_init(&scr, r);
	for (;;) {
		if (bus_conn_recv_fd(&bus, &m, &fd) != 0)
			errx(1, "the bus");
		scr_msg(&m, fd);
	}
}
