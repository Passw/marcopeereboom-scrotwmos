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
 * wl_session — bus session integration for the Wayland compositor.
 *
 * Manages remote sessions launched via driver vtable.  Receives
 * surface lifecycle messages (CREATE/DAMAGE/RESIZE/DESTROY) over
 * the bus and composites them as wl_win entries in the scene graph.
 * Forwards keyboard and pointer input back to the session.
 */

#include "wl.h"

#include "bus/bus_conn.h"
#include "bus/bus_msg.h"
#include "session/driver.h"

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_buffer.h>

/* --- constants ----------------------------------------------------------- */

#define BUS_BYTES_PER_PIXEL		4	/* ARGB8888 */
#define BUS_SESSION_NAME_MAX		64
#define BUS_MAX_SURFACES_PER_SESSION	256
#define BUS_MAX_SESSIONS		32
#define BUS_DESTROY_TIMEOUT_MS		5000	/* SIGTERM → SIGKILL grace */

/* --- bus pixel buffer ---------------------------------------------------- */

/*
 * Custom wlr_buffer that wraps a pointer into the shared memory region.
 * The compositor's scene graph reads pixels via begin_data_ptr_access.
 */
struct bus_pixel_buffer {
	struct wlr_buffer	base;
	void			*data;		/* into SHM mmap */
	size_t			stride;
	uint32_t		format;		/* DRM_FORMAT_* */
};

static void
bus_pbuf_destroy(struct wlr_buffer *buffer)
{
	struct bus_pixel_buffer	*pb;

	pb = wl_container_of(buffer, pb, base);
	free(pb);
}

static bool
bus_pbuf_begin_data_ptr_access(struct wlr_buffer *buffer, uint32_t flags,
    void **data, uint32_t *format, size_t *stride)
{
	struct bus_pixel_buffer	*pb;

	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE)
		return (false);

	pb = wl_container_of(buffer, pb, base);
	*data = pb->data;
	*format = pb->format;
	*stride = pb->stride;
	return (true);
}

static void
bus_pbuf_end_data_ptr_access(struct wlr_buffer *buffer)
{
	(void)buffer;
}

static const struct wlr_buffer_impl bus_pbuf_impl = {
	.destroy = bus_pbuf_destroy,
	.begin_data_ptr_access = bus_pbuf_begin_data_ptr_access,
	.end_data_ptr_access = bus_pbuf_end_data_ptr_access,
};

static struct bus_pixel_buffer *
bus_pbuf_create(void *data, uint32_t width, uint32_t height, uint32_t format)
{
	struct bus_pixel_buffer	*pb;

	pb = calloc(1, sizeof(*pb));
	if (pb == NULL)
		return (NULL);

	pb->data = data;
	pb->stride = (size_t)width * BUS_BYTES_PER_PIXEL;
	pb->format = format;
	wlr_buffer_init(&pb->base, &bus_pbuf_impl, (int)width, (int)height);
	return (pb);
}

/* --- bus session state --------------------------------------------------- */

struct bus_session {
	char			 name[BUS_SESSION_NAME_MAX];
	struct bus_conn		 conn;
	struct wl_event_source	*bus_source;

	/* Shared memory region from SHM_CREATE. */
	void			*shm_base;
	size_t			 shm_size;

	/* Driver info. */
	const struct session_driver *driver;
	struct session_config	 cfg;
	pid_t			 pid;

	int			 bus_fd;
	int			 shm_fd;
	uint32_t		 surface_count;

	struct wl_list		 link;		/* in bus_sessions */
};

static struct wl_list		 bus_sessions;
static struct wl_display	*session_dpy;
static uint32_t			 session_count;

/* --- surface lookup ------------------------------------------------------ */

/*
 * Find the wl_win for a bus surface by session + surface_id.
 */
static struct wl_win *
bus_surface_find(struct bus_session *bs, uint64_t surface_id)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww;

	TAILQ_FOREACH(w, &s->managed, manage_entry) {
		ww = WL_WIN(w);
		if (ww->bus_session == bs &&
		    ww->bus_surface_id == surface_id)
			return (ww);
	}
	return (NULL);
}

bool
wl_win_is_bus(struct wl_win *ww)
{
	return (ww != NULL && ww->bus_session != NULL);
}

/* --- SHM handling -------------------------------------------------------- */

/*
 * Invalidate all live pixel buffers belonging to a session.
 * Must be called before unmapping SHM so the scene graph does
 * not dereference dangling pointers into the old region.
 */
static void
bus_session_invalidate_buffers(struct bus_session *bs)
{
	struct swm_win	*w;
	struct wl_win	*ww;

	TAILQ_FOREACH(w, &wscr.base.managed, manage_entry) {
		ww = WL_WIN(w);

		if (ww->bus_session != bs)
			continue;
		if (ww->bus_buffer != NULL) {
			wlr_buffer_drop(ww->bus_buffer);
			ww->bus_buffer = NULL;
		}
		if (ww->bus_scene_buf != NULL)
			wlr_scene_buffer_set_buffer(ww->bus_scene_buf, NULL);
	}
}

static int
handle_shm_create(struct bus_session *bs, struct bus_msg *msg, int fd)
{
	struct stat	st;

	if (bus_msg_validate_shm_create(&msg->u.shm_create) != 0) {
		warnx("session %s: invalid SHM_CREATE", bs->name);
		if (fd >= 0)
			close(fd);
		return (-1);
	}

	if (fd < 0) {
		warnx("session %s: SHM_CREATE without memfd", bs->name);
		return (-1);
	}

	if (msg->u.shm_create.size > SIZE_MAX) {
		warnx("session %s: SHM size exceeds address space", bs->name);
		close(fd);
		return (-1);
	}

	/* Verify fd size matches declared size. */
	if (fstat(fd, &st) != 0) {
		warn("session %s: fstat SHM fd", bs->name);
		close(fd);
		return (-1);
	}
	if ((uint64_t)st.st_size < msg->u.shm_create.size) {
		warnx("session %s: SHM fd size %lld < declared %llu",
		    bs->name, (long long)st.st_size,
		    (unsigned long long)msg->u.shm_create.size);
		close(fd);
		return (-1);
	}

	/* Seal against shrink so the guest cannot SIGBUS us. */
	if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
		warn("session %s: F_SEAL_SHRINK failed", bs->name);
		close(fd);
		return (-1);
	}

	/* Invalidate live pixel buffers before unmapping old region. */
	bus_session_invalidate_buffers(bs);

	/* Unmap previous region if any. */
	if (bs->shm_base != NULL && bs->shm_base != MAP_FAILED)
		munmap(bs->shm_base, bs->shm_size);
	if (bs->shm_fd >= 0)
		close(bs->shm_fd);

	bs->shm_size = (size_t)msg->u.shm_create.size;
	bs->shm_fd = fd;

	bs->shm_base = mmap(NULL, bs->shm_size, PROT_READ, MAP_SHARED,
	    bs->shm_fd, 0);
	if (bs->shm_base == MAP_FAILED) {
		warn("session %s: mmap SHM failed", bs->name);
		bs->shm_base = NULL;
		close(bs->shm_fd);
		bs->shm_fd = -1;
		return (-1);
	}

	warnx("session %s: SHM region mapped (%zu bytes)",
	    bs->name, bs->shm_size);
	return (0);
}

/* --- surface lifecycle --------------------------------------------------- */

/*
 * Insert a new bus window into workspace, managed, and focus lists.
 */
static void
bus_surface_insert(struct swm_screen *s, struct swm_workspace *ws,
    struct wl_win *ww)
{
	struct swm_win	*fw;

	TAILQ_INSERT_TAIL(&ws->winlist, &ww->w, entry);
	TAILQ_INSERT_TAIL(&s->managed, &ww->w, manage_entry);
	s->managed_count++;

	if (s->focus != NULL) {
		fw = TAILQ_FIRST(&s->fl);
		if (fw != NULL)
			TAILQ_INSERT_AFTER(&s->fl, fw, &ww->w, focus_entry);
		else
			TAILQ_INSERT_HEAD(&s->fl, &ww->w, focus_entry);
		fw = TAILQ_FIRST(&s->priority);
		if (fw != NULL)
			TAILQ_INSERT_AFTER(&s->priority, fw, &ww->w,
			    priority_entry);
		else
			TAILQ_INSERT_HEAD(&s->priority, &ww->w,
			    priority_entry);
	} else {
		TAILQ_INSERT_HEAD(&s->fl, &ww->w, focus_entry);
		TAILQ_INSERT_HEAD(&s->priority, &ww->w, priority_entry);
	}
}

static uint32_t
bus_format_to_drm(uint64_t bus_fmt)
{
	switch (bus_fmt) {
	case BUS_FMT_XRGB8888:
		return (DRM_FORMAT_XRGB8888);
	case BUS_FMT_ARGB8888:
	default:
		return (DRM_FORMAT_ARGB8888);
	}
}

void
send_surface_configure(struct bus_session *bs, struct wl_win *ww)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = ww->bus_surface_id;
	msg.u.surface_configure.width = (uint64_t)ww->w.g.w;
	msg.u.surface_configure.height = (uint64_t)ww->w.g.h;

	if (bus_conn_send(&bs->conn, &msg) != 0)
		warnx("session %s: send configure failed for surface %llu",
		    bs->name,
		    (unsigned long long)ww->bus_surface_id);
}

static void
handle_surface_create(struct bus_session *bs, struct bus_msg *msg)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_workspace	*ws;
	struct wl_win		*ww;
	uint64_t		 w64, h64;

	if (bus_msg_validate_surface_create(&msg->u.surface_create) != 0) {
		warnx("session %s: invalid SURFACE_CREATE", bs->name);
		return;
	}

	if (bs->surface_count >= BUS_MAX_SURFACES_PER_SESSION) {
		warnx("session %s: surface limit reached (%u)",
		    bs->name, BUS_MAX_SURFACES_PER_SESSION);
		return;
	}

	if (bus_surface_find(bs, msg->u.surface_create.surface_id) != NULL) {
		warnx("session %s: duplicate surface %llu",
		    bs->name,
		    (unsigned long long)msg->u.surface_create.surface_id);
		return;
	}

	if (s->r == NULL || s->r->ws == NULL) {
		warnx("session %s: no active output for surface", bs->name);
		return;
	}
	ws = s->r->ws;

	/* Validate dimensions before truncating to uint32_t/int. */
	w64 = msg->u.surface_create.width;
	h64 = msg->u.surface_create.height;
	if (w64 > BUS_SURFACE_MAX_DIM || h64 > BUS_SURFACE_MAX_DIM ||
	    w64 > INT_MAX || h64 > INT_MAX) {
		warnx("session %s: surface dimensions out of range",
		    bs->name);
		return;
	}

	ww = calloc(1, sizeof(*ww));
	if (ww == NULL) {
		warn("calloc wl_win for bus surface");
		return;
	}

	/* Bus surface identification. */
	ww->bus_session = bs;
	ww->bus_surface_id = msg->u.surface_create.surface_id;
	ww->bus_fb_w = (uint32_t)w64;
	ww->bus_fb_h = (uint32_t)h64;
	ww->bus_format = bus_format_to_drm(msg->u.surface_create.format);

	/* Window properties. */
	ww->w.handle = ++next_handle;
	ww->w.ws = ws;
	ww->w.s = s;
	ww->w.mapped = true;
	ww->w.type = SWM_WT_NORMAL;
	ww->w.accepts_focus = true;
	ww->w.can_delete = true;
	ww->w.main = &ww->w;

	/* Initial geometry from bus message. */
	ww->w.g.x = 0;
	ww->w.g.y = 0;
	ww->w.g.w = (int)ww->bus_fb_w;
	ww->w.g.h = (int)ww->bus_fb_h;
	ww->w.g_float = ww->w.g;
	ww->w.g_floatref_root = true;

	/* Name from session (strdup failure is tolerable — NULL is safe). */
	if (asprintf(&ww->w.class_name, "bus/%s", bs->name) < 0)
		ww->w.class_name = NULL;
	if (ww->w.class_name != NULL) {
		ww->w.instance_name = strdup(ww->w.class_name);
		ww->w.win_name = strdup(ww->w.class_name);
	}

	/* Scene tree for positioning and borders. */
	ww->scene_tree = wlr_scene_tree_create(tile_tree);
	if (ww->scene_tree == NULL) {
		warnx("session %s: wlr_scene_tree_create failed", bs->name);
		free(ww->w.class_name);
		free(ww->w.instance_name);
		free(ww->w.win_name);
		free(ww);
		return;
	}
	ww->scene_tree->node.data = ww;

	/* Scene buffer for pixel data (initially empty). */
	ww->bus_scene_buf = wlr_scene_buffer_create(ww->scene_tree, NULL);
	if (ww->bus_scene_buf == NULL) {
		warnx("session %s: wlr_scene_buffer_create failed", bs->name);
		wlr_scene_node_destroy(&ww->scene_tree->node);
		free(ww->w.class_name);
		free(ww->w.instance_name);
		free(ww->w.win_name);
		free(ww);
		return;
	}

	apply_win_quirks(&ww->w);
	bus_surface_insert(s, ws, ww);
	bs->surface_count++;
	border_create(ww);

	warnx("session %s: surface %llu created (%ux%u)",
	    bs->name,
	    (unsigned long long)ww->bus_surface_id,
	    ww->bus_fb_w, ww->bus_fb_h);

	do_stack();

	/* Tell scrotwmd the tiled size so it can configure the client. */
	send_surface_configure(bs, ww);

	if (!session_locked())
		focus_view(ww);
}

static void
handle_surface_damage(struct bus_session *bs, struct bus_msg *msg)
{
	struct wl_win		*ww;
	struct bus_pixel_buffer	*pb;
	pixman_region32_t	 damage;
	uint64_t		 buf_offset, needed, stride;
	uint32_t		 fb_w, fb_h;
	uint32_t		 dx, dy, dw, dh;

	ww = bus_surface_find(bs, msg->u.surface_damage.surface_id);
	if (ww == NULL)
		return;

	if (bs->shm_base == NULL) {
		warnx("session %s: DAMAGE before SHM_CREATE", bs->name);
		return;
	}

	fb_w = ww->bus_fb_w;
	fb_h = ww->bus_fb_h;
	if (fb_w == 0 || fb_h == 0)
		return;

	/*
	 * Validate that the SHM region contains enough data for the
	 * full framebuffer.  The guest's buf_len is untrusted — use
	 * stride * height computed from the session's reported dimensions.
	 */
	buf_offset = msg->u.surface_damage.buf_offset;
	stride = (uint64_t)fb_w * BUS_BYTES_PER_PIXEL;
	needed = stride * fb_h;
	if (bus_msg_validate_buf_range(buf_offset, needed,
	    (uint64_t)bs->shm_size) != 0) {
		warnx("session %s: DAMAGE buf range invalid "
		    "(off=%llu need=%llu size=%zu)",
		    bs->name,
		    (unsigned long long)buf_offset,
		    (unsigned long long)needed,
		    bs->shm_size);
		return;
	}

	/* Validate damage rect fits within framebuffer. */
	dx = (uint32_t)msg->u.surface_damage.x;
	dy = (uint32_t)msg->u.surface_damage.y;
	dw = (uint32_t)msg->u.surface_damage.w;
	dh = (uint32_t)msg->u.surface_damage.h;
	if (msg->u.surface_damage.x > fb_w ||
	    msg->u.surface_damage.y > fb_h ||
	    msg->u.surface_damage.w > fb_w ||
	    msg->u.surface_damage.h > fb_h ||
	    dx + dw > fb_w || dy + dh > fb_h) {
		warnx("session %s: DAMAGE rect out of bounds", bs->name);
		return;
	}

	/*
	 * Create or update the pixel buffer.  Each DAMAGE creates a
	 * new buffer object pointing into the SHM region.  The old
	 * buffer is dropped (wlr_buffer ref-counting handles cleanup).
	 */
	pb = bus_pbuf_create((uint8_t *)bs->shm_base + buf_offset,
	    fb_w, fb_h, ww->bus_format);
	if (pb == NULL)
		return;

	if (ww->bus_buffer != NULL)
		wlr_buffer_drop(ww->bus_buffer);
	ww->bus_buffer = &pb->base;

	/* Set damage region and update scene buffer. */
	pixman_region32_init_rect(&damage, (int)dx, (int)dy, dw, dh);
	wlr_scene_buffer_set_buffer_with_damage(ww->bus_scene_buf,
	    &pb->base, &damage);
	pixman_region32_fini(&damage);
}

static void
handle_surface_resize(struct bus_session *bs, struct bus_msg *msg)
{
	struct wl_win	*ww;
	uint64_t	 w64, h64;

	ww = bus_surface_find(bs, msg->u.surface_resize.surface_id);
	if (ww == NULL)
		return;

	/* Validate on uint64_t before truncation. */
	w64 = msg->u.surface_resize.width;
	h64 = msg->u.surface_resize.height;
	if (w64 == 0 || h64 == 0 ||
	    w64 > BUS_SURFACE_MAX_DIM || h64 > BUS_SURFACE_MAX_DIM)
		return;

	ww->bus_fb_w = (uint32_t)w64;
	ww->bus_fb_h = (uint32_t)h64;
	ww->w.g.w = (int)ww->bus_fb_w;
	ww->w.g.h = (int)ww->bus_fb_h;

	/* Drop old buffer — next DAMAGE will create a correctly-sized one. */
	if (ww->bus_buffer != NULL) {
		wlr_buffer_drop(ww->bus_buffer);
		ww->bus_buffer = NULL;
		wlr_scene_buffer_set_buffer(ww->bus_scene_buf, NULL);
	}

	do_stack();
}

static void
handle_surface_destroy(struct bus_session *bs, struct bus_msg *msg)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*next;
	struct wl_win		*ww;
	int			 i;

	ww = bus_surface_find(bs, msg->u.surface_destroy.surface_id);
	if (ww == NULL)
		return;

	warnx("session %s: surface %llu destroyed",
	    bs->name,
	    (unsigned long long)ww->bus_surface_id);

	ww->w.mapped = false;
	kill_refs(&ww->w);

	if (grab_win == ww)
		end_interactive();

	/* Remove from iconified list if present. */
	if (HIDDEN(&ww->w)) {
		TAILQ_REMOVE(&s->iconified, &ww->w, iconify_entry);
		ww->w.ewmh_flags &= ~SWM_F_HIDDEN;
	}

	/* Destroy scene nodes. */
	if (ww->bus_buffer != NULL) {
		wlr_buffer_drop(ww->bus_buffer);
		ww->bus_buffer = NULL;
	}
	if (ww->scene_tree != NULL) {
		for (i = 0; i < 4; i++)
			ww->border[i] = NULL;
		wlr_scene_node_destroy(&ww->scene_tree->node);
		ww->scene_tree = NULL;
		ww->bus_scene_buf = NULL;	/* destroyed with tree */
	}

	/* Focus next window if this was focused. */
	if (s->focus == &ww->w) {
		next = get_focus_other(&ww->w);
		if (next != NULL) {
			focus_view(WL_WIN(next));
		} else {
			s->focus = NULL;
			if (ww->w.ws != NULL) {
				ww->w.ws->focus = NULL;
				ww->w.ws->focus_raise = NULL;
			}
			deactivate_constraint();
			deactivate_kb_shortcuts_inhibitor();
			wlr_seat_keyboard_notify_clear_focus(seat);
		}
	}

	if (ww->w.ws != NULL)
		TAILQ_REMOVE(&ww->w.ws->winlist, &ww->w, entry);
	TAILQ_REMOVE(&s->fl, &ww->w, focus_entry);
	TAILQ_REMOVE(&s->priority, &ww->w, priority_entry);
	TAILQ_REMOVE(&s->managed, &ww->w, manage_entry);
	s->managed_count--;
	bs->surface_count--;

	free(ww->w.win_name);
	free(ww->w.class_name);
	free(ww->w.instance_name);
	free(ww);

	do_stack();
}

/* --- bus message dispatch ------------------------------------------------ */

static void
bus_session_handle_msg(struct bus_session *bs, struct bus_msg *msg)
{
	switch (msg->hdr.type) {
	case BUS_MSG_SURFACE_CREATE:
		handle_surface_create(bs, msg);
		break;
	case BUS_MSG_SURFACE_DAMAGE:
		handle_surface_damage(bs, msg);
		break;
	case BUS_MSG_SURFACE_RESIZE:
		handle_surface_resize(bs, msg);
		break;
	case BUS_MSG_SURFACE_DESTROY:
		handle_surface_destroy(bs, msg);
		break;
	case BUS_MSG_PONG:
		/* Ignore PONG. */
		break;
	default:
		warnx("session %s: unhandled message type 0x%04x",
		    bs->name, (unsigned)msg->hdr.type);
		break;
	}
}

static void	bus_session_destroy(struct bus_session *);

/*
 * Deferred session destruction.  Scheduled via wl_event_loop_add_idle
 * so we don't remove the event source from within its own callback.
 */
static void
bus_session_destroy_idle(void *data)
{
	bus_session_destroy(data);
}

/*
 * Destroy all surfaces belonging to a session (e.g., on hangup).
 */
static void
bus_session_destroy_surfaces(struct bus_session *bs)
{
	struct swm_win	*w;
	struct wl_win	*ww;
	struct bus_msg	 fake;

	for (;;) {
		ww = NULL;
		TAILQ_FOREACH(w, &wscr.base.managed, manage_entry) {
			if (WL_WIN(w)->bus_session == bs) {
				ww = WL_WIN(w);
				break;
			}
		}
		if (ww == NULL)
			break;

		memset(&fake, 0, sizeof(fake));
		fake.hdr.type = BUS_MSG_SURFACE_DESTROY;
		fake.u.surface_destroy.surface_id = ww->bus_surface_id;
		handle_surface_destroy(bs, &fake);
	}
}

/*
 * Called by wl_event_loop when the bus fd is readable.
 */
static int
bus_session_readable(int fd, uint32_t mask, void *data)
{
	struct bus_session	*bs = data;
	struct bus_msg		 msg;
	int			 rv, shm_fd;

	(void)fd;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		warnx("session %s: bus hangup/error", bs->name);
		bus_session_destroy_surfaces(bs);
		wl_event_loop_add_idle(
		    wl_display_get_event_loop(session_dpy),
		    bus_session_destroy_idle, bs);
		return (0);
	}

	for (;;) {
		/*
		 * Check for SHM_CREATE which carries ancillary fd.
		 * The nonblocking recv doesn't handle SCM_RIGHTS,
		 * so peek at the state: if we're starting a fresh
		 * message, use recv_fd to check for ancillary data.
		 * Otherwise use recv_nb for in-progress messages.
		 */
		if (bs->conn.recv_off == 0) {
			shm_fd = -1;
			rv = bus_conn_recv_fd(&bs->conn, &msg, &shm_fd);
			if (rv == 1)
				break;	/* would block */
			if (rv != 0) {
				if (shm_fd >= 0)
					close(shm_fd);
				warnx("session %s: bus recv error",
				    bs->name);
				return (0);
			}
			if (msg.hdr.type == BUS_MSG_SHM_CREATE) {
				handle_shm_create(bs, &msg, shm_fd);
				continue;
			}
			if (shm_fd >= 0)
				close(shm_fd);
			bus_session_handle_msg(bs, &msg);
		} else {
			rv = bus_conn_recv_nb(&bs->conn, &msg);
			if (rv == 0) {
				bus_session_handle_msg(bs, &msg);
				continue;
			}
			if (rv == 1)
				break;
			warnx("session %s: bus recv_nb error", bs->name);
			return (0);
		}
	}

	return (0);
}

/* --- input forwarding ---------------------------------------------------- */

int
bus_session_send_key(struct bus_session *bs, uint64_t surface_id,
    uint32_t keycode, uint32_t state, uint32_t mods)
{
	struct bus_msg	msg;
	int		rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_KEY;
	msg.hdr.len = sizeof(msg.u.key);
	msg.u.key.surface_id = surface_id;
	msg.u.key.keycode = keycode;
	msg.u.key.state = (state == WL_KEYBOARD_KEY_STATE_PRESSED) ?
	    BUS_KEY_PRESSED : BUS_KEY_RELEASED;
	msg.u.key.mods = mods;

	rv = bus_conn_send(&bs->conn, &msg);
	if (rv != 0)
		warnx("session %s: send_key failed", bs->name);
	return (rv);
}

int
bus_session_send_pointer(struct bus_session *bs, uint64_t surface_id,
    double x, double y, uint32_t button, uint32_t state)
{
	struct bus_msg	msg;
	int		rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_POINTER;
	msg.hdr.len = sizeof(msg.u.pointer);
	msg.u.pointer.surface_id = surface_id;
	msg.u.pointer.x = (x < 0.0) ? 0 : (uint64_t)x;
	msg.u.pointer.y = (y < 0.0) ? 0 : (uint64_t)y;
	msg.u.pointer.button = button;
	msg.u.pointer.state = (state == WL_POINTER_BUTTON_STATE_PRESSED) ?
	    BUS_BTN_PRESSED : BUS_BTN_RELEASED;

	rv = bus_conn_send(&bs->conn, &msg);
	if (rv != 0)
		warnx("session %s: send_pointer failed", bs->name);
	return (rv);
}

int
bus_session_send_enter(struct bus_session *bs, uint64_t surface_id)
{
	struct bus_msg	msg;
	int		rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_ENTER;
	msg.hdr.len = sizeof(msg.u.enter_leave);
	msg.u.enter_leave.surface_id = surface_id;

	rv = bus_conn_send(&bs->conn, &msg);
	if (rv != 0)
		warnx("session %s: send_enter failed", bs->name);
	return (rv);
}

int
bus_session_send_leave(struct bus_session *bs, uint64_t surface_id)
{
	struct bus_msg	msg;
	int		rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_LEAVE;
	msg.hdr.len = sizeof(msg.u.enter_leave);
	msg.u.enter_leave.surface_id = surface_id;

	rv = bus_conn_send(&bs->conn, &msg);
	if (rv != 0)
		warnx("session %s: send_leave failed", bs->name);
	return (rv);
}

int
bus_session_send_scroll(struct bus_session *bs, uint64_t surface_id,
    uint64_t orientation, uint64_t source, uint64_t delta,
    uint64_t delta_discrete)
{
	struct bus_msg	msg;
	int		rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SCROLL;
	msg.hdr.len = sizeof(msg.u.scroll);
	msg.u.scroll.surface_id = surface_id;
	msg.u.scroll.orientation = orientation;
	msg.u.scroll.source = source;
	msg.u.scroll.delta = delta;
	msg.u.scroll.delta_discrete = delta_discrete;

	rv = bus_conn_send(&bs->conn, &msg);
	if (rv != 0)
		warnx("session %s: send_scroll failed", bs->name);
	return (rv);
}

/* --- session lifecycle --------------------------------------------------- */

static void
bus_session_send_shutdown(struct bus_session *bs)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bs->conn, &msg);
}

static void
bus_session_destroy(struct bus_session *bs)
{
	warnx("session %s: destroying", bs->name);

	/* Destroy all surfaces belonging to this session. */
	bus_session_destroy_surfaces(bs);

	/* Remove bus fd from event loop. */
	if (bs->bus_source != NULL) {
		wl_event_source_remove(bs->bus_source);
		bs->bus_source = NULL;
	}

	bus_session_send_shutdown(bs);

	if (bs->driver != NULL && bs->pid > 0) {
		if (bs->driver->destroy(bs->pid, bs->name, BUS_DESTROY_TIMEOUT_MS) != 0)
			warnx("session %s: destroy failed", bs->name);
	}

	/*
	 * All surfaces already destroyed above — their pixel buffers
	 * are gone, so no dangling pointers into the SHM region.
	 * Unmap SHM.
	 */
	if (bs->shm_base != NULL && bs->shm_base != MAP_FAILED)
		munmap(bs->shm_base, bs->shm_size);
	if (bs->shm_fd >= 0)
		close(bs->shm_fd);
	if (bs->bus_fd >= 0)
		close(bs->bus_fd);

	wl_list_remove(&bs->link);
	session_count--;
	free(bs);
}

int
session_bus_launch(const char *name, const char *driver_name,
    const char *daemon_path)
{
	const struct session_driver	*drv;
	struct bus_session		*bs;
	struct wl_event_loop		*event_loop;

	if (session_count >= BUS_MAX_SESSIONS) {
		warnx("session %s: session limit reached (%u)",
		    name, BUS_MAX_SESSIONS);
		return (-1);
	}

	drv = session_driver_lookup(driver_name);
	if (drv == NULL) {
		warnx("session %s: unknown driver '%s'", name, driver_name);
		return (-1);
	}

	/* init() is idempotent; calling per-launch avoids tracking state. */
	if (drv->init() != 0) {
		warnx("session %s: driver init failed", name);
		return (-1);
	}

	bs = calloc(1, sizeof(*bs));
	if (bs == NULL) {
		warn("calloc bus_session");
		return (-1);
	}

	strlcpy(bs->name, name, sizeof(bs->name));
	bs->driver = drv;
	bs->shm_fd = -1;
	bs->bus_fd = -1;

	/* Configure and launch session. */
	memset(&bs->cfg, 0, sizeof(bs->cfg));
	bs->cfg.name = bs->name;
	bs->cfg.rootfs = "/";
	bs->cfg.daemon_path = daemon_path;
	bs->cfg.net = SESSION_NET_HOST;

	bs->pid = drv->create(&bs->cfg);
	if (bs->pid <= 0) {
		warnx("session %s: create failed", name);
		goto fail;
	}

	bs->bus_fd = drv->get_bus_fd(&bs->cfg);
	if (bs->bus_fd < 0) {
		warnx("session %s: get_bus_fd failed", name);
		goto fail;
	}

	/* Bus handshake (blocking), then switch to nonblocking. */
	bus_conn_init(&bs->conn, bs->bus_fd, BUS_ROLE_COMPOSITOR);
	if (bus_conn_handshake_client(&bs->conn) != 0) {
		warnx("session %s: bus handshake failed", name);
		goto fail;
	}

	warnx("session %s: handshake ok (peer v%llu.%llu)", name,
	    (unsigned long long)bs->conn.peer_major,
	    (unsigned long long)bs->conn.peer_minor);

	if (bus_conn_set_nonblock(&bs->conn) != 0) {
		warnx("session %s: set_nonblock failed", name);
		goto fail;
	}

	/* Add bus fd to compositor event loop. */
	event_loop = wl_display_get_event_loop(session_dpy);
	bs->bus_source = wl_event_loop_add_fd(event_loop, bs->bus_fd,
	    WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
	    bus_session_readable, bs);
	if (bs->bus_source == NULL) {
		warnx("session %s: wl_event_loop_add_fd failed", name);
		goto fail;
	}

	wl_list_insert(&bus_sessions, &bs->link);
	session_count++;

	warnx("session %s: launched (pid %d, bus fd %d)",
	    name, (int)bs->pid, bs->bus_fd);
	return (0);

fail:
	if (bs->bus_fd >= 0)
		close(bs->bus_fd);
	if (bs->pid > 0)
		drv->destroy(bs->pid, name, BUS_DESTROY_TIMEOUT_MS);
	free(bs);
	return (-1);
}

void
session_bus_init(struct wl_display *dpy)
{
	session_dpy = dpy;
	wl_list_init(&bus_sessions);
}

/*
 * Launch all configured sessions.  Called once after load_config().
 * Iterates the session list; sessions with a daemon_path get launched
 * via session_bus_launch().  Sessions without a daemon_path are config
 * stubs (workspace coloring, move restrictions) and are skipped.
 */
void
session_bus_launch_configured(void)
{
	extern struct swm_ctx	*ctx;
	struct swm_session	*ss;
	const char		*driver_name;
	int			 i;

	if (ctx == NULL)
		return;

	for (i = 0; i < ctx->num_screens; i++) {
		TAILQ_FOREACH(ss, &ctx->screens[i].sessions, entry) {
			if (ss->daemon_path == NULL ||
			    ss->daemon_path[0] == '\0') {
				warnx("session %s: no daemon_path, skipping",
				    ss->name);
				continue;
			}

			driver_name = (ss->isolation == SWM_SESSION_CONTAINER) ?
			    "container" : "none";

			warnx("session %s: launching (driver=%s daemon=%s)",
			    ss->name, driver_name, ss->daemon_path);

			if (session_bus_launch(ss->name, driver_name,
			    ss->daemon_path) != 0)
				warnx("session %s: launch failed", ss->name);
		}
	}
}

void
session_bus_cleanup(void)
{
	struct bus_session	*bs, *tmp;

	wl_list_for_each_safe(bs, tmp, &bus_sessions, link)
		bus_session_destroy(bs);
}
