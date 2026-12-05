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
#include "bin/swm-wl/wl_answer.h"
#include "bin/swm-wl/wl_devvm.h"
#include "wl_dmabuf.h"
#include "wl_fbuf.h"
#include "wl_fchan.h"
#include "wl_log.h"

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/driver.h"
#include "lib/libsession/mon_async.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_relay.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/session_uid.h"
#include "lib/libsession/privsep.h"
#include "lib/libsession/world_mark.h"
#include "lib/libsession/session.h"	/* session_now_ms */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <drm_fourcc.h>
#include <i915_drm.h>
#include <xf86drm.h>
#include <sys/ioctl.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>

/* --- constants ----------------------------------------------------------- */

#define BUS_BYTES_PER_PIXEL		4	/* ARGB8888 */
#define BUS_SESSION_NAME_MAX		64
/* How long a disposable may have no window before it ends. */
#define BUS_DISP_REAP_MS		1000
/*
 * The same before its first window: a program that forks and lets go of
 * its output (SPAWN_DONE) maps its window later, a VM's slower.
 */
#define BUS_DISP_FIRST_MS		10000
/* A shape's name, room left for "-N" in a guest's user (SESSION_USER_MAX). */
#define BUS_DISP_NAME_MAX		20
#define BUS_MAX_SURFACES_PER_SESSION	256
#define BUS_MAX_SESSIONS		MONITOR_MAX_SESSIONS
#define BUS_DESTROY_TIMEOUT_MS		19000	/* own end, then TERM → KILL */
#define BUS_HURRY_TIMEOUT_MS		1000	/* its own end past, or never told */
#define BUS_SPAWN_OWED			8	/* spawns held for a start */
/*
 * How many messages one session may have served in a single wakeup
 * before the loop hands the thread back.  Large enough that a frame
 * and its damage never wait for the next turn, small enough that a
 * session sending without pause cannot hold the compositor.
 */
#define BUS_SESSION_BURST		64

/* --- bus pixel buffer ---------------------------------------------------- */

/*
 * Custom wlr_buffer that wraps a pointer into the shared memory region.
 * pixman reads its pixels via begin_data_ptr_access; the screen VM gets
 * a copy of them (wl_screen.c).
 */
struct bus_pixel_buffer {
	struct wlr_buffer	base;
	void			*data;		/* into SHM mmap */
	size_t			stride;
	uint32_t		format;		/* DRM_FORMAT_* */
	uint32_t		gen;		/* the region's */
};

static void
bus_pbuf_destroy(struct wlr_buffer *buffer)
{
	struct bus_pixel_buffer	*pb;

	pb = wl_container_of(buffer, pb, base);
	wlr_buffer_finish(buffer);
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
bus_pbuf_create(void *data, uint32_t width, uint32_t height, uint32_t format,
    size_t stride)
{
	struct bus_pixel_buffer	*pb;

	pb = calloc(1, sizeof(*pb));
	if (pb == NULL)
		return (NULL);

	pb->data = data;
	pb->stride = stride > 0 ? stride : (size_t)width * BUS_BYTES_PER_PIXEL;
	pb->format = format;
	wlr_buffer_init(&pb->base, &bus_pbuf_impl, (int)width, (int)height);
	return (pb);
}

/* --- bus session state --------------------------------------------------- */

static void		 bus_session_idle(struct bus_session *, int);
static bool		 ws_runs_session(struct swm_workspace *,
			    struct bus_session *);
static bool		 bus_session_home(struct bus_session *, const char *);
static struct swm_workspace *ws_running_session(struct swm_screen *,
		    struct bus_session *);

struct bus_session {
	char			 name[BUS_SESSION_NAME_MAX];
	/*
	 * A disposable's: the session that started it, its windows' home
	 * (empty for a job's, scrotwmctl(1), which has no window); and
	 * why it is to end, once its job asks (session_bus_dispose_end).
	 */
	char			 owner[BUS_SESSION_NAME_MAX];
	const char		*end_why;
	bool			 prog_over;	/* its SPAWN_DONE came */
	bool			 mapped;	/* it had a window */
	struct wl_event_source	*timeout_timer;	/* its session_timeout */
	/*
	 * Its CREATE out to the monitor (session_bus_launch): on bus_creating,
	 * not bus_sessions, till the answer (bus_session_created); dropped,
	 * ended meanwhile, so the answer's session is destroyed.
	 */
	struct ans_start	 start;		/* creating, dropped */
	bool			 boot;		/* the boot's start */
	bool			 vm;		/* a VM: its window first */
	struct privsep_create_answer	 created;
	struct wl_list		 clink;		/* bus_creating */
	struct bus_conn		 conn;
	struct wl_event_source	*bus_source;

	/* Shared memory region from SHM_CREATE. */
	void			*shm_base;
	size_t			 shm_size;

	/* First FRAME_DAMAGE seen (diagnostic for black sessions). */
	bool			 saw_frame;

	/* MENU said a menu of it is open (minor 14); a bad one said. */
	bool			 menu_open;
	bool			 said_menu_bad;

	/* Last xkb keymap shipped to the session (identity only). */
	struct xkb_keymap	*sent_keymap;

	/* Driver info. */
	const struct session_driver *driver;
	struct session_config	 cfg;
	pid_t			 pid;

	int			 bus_fd;
	int			 shm_fd;
	uint32_t		 shm_gen;	/* bumped a region */
	bool			 said_reuse;
	uint32_t		 surface_count;
	struct wl_event_source	*reap_timer;	/* a disposable, windowless */

	/* Frames as dma-bufs: the last BUF_FORMATS, the buffers dom0 holds. */
	struct fbuf_epoch	 buf_ep;	/* epoch 0: none sent */
	uint64_t		 buf_rdev;	/* the render node it named */
	struct fbuf_sess	 fbuf;
	struct fbuf_bucket	 buf_rate;
	int			 buf_refused;	/* never reset */
	/* Minor 7: dom0 makes them. */
	uint64_t		 buf_picked;	/* the epoch its BUF_PICK named */
	uint64_t		 buf_pick;	/* the modifier picked */
	int			 gives_owed;	/* buffers still to give */
	bool			 buf_nomem;	/* one could not be made */
	struct wl_event_source	*buf_late;	/* a frame not ready */
	struct wl_event_source	*releases_idle;	/* a buffer let go */
	struct wl_event_source	*drop_idle;	/* bus_session_drop */
	const char		*drop_why;

	/*
	 * A VM's frame channel to its vmm-gfx: while an EXPORT is
	 * out, none of its bus is read.
	 */
	struct fchan		 fchan;		/* fd -1: none */
	struct wl_event_source	*fchan_source;
	struct wl_event_source	*fchan_timer;	/* FCHAN_EXPORT_MS */
	bool			 gfx_ended;	/* hung up: the shown kept */

	/*
	 * The start (session_bus_launch): up once its HELLO_ACK has come,
	 * which a guest sends when it has booted.  Until then nothing is
	 * sent and a spawn aimed at it waits here; a VM's pixel window
	 * comes first (fb_owed), ahead of any bus message.
	 */
	bool			 ready;
	bool			 fb_owed;
	struct wl_event_source	*hello_timer;	/* BUS_HANDSHAKE_TIMEOUT_S */
	struct ans_owed		 owed;		/* spawns held till it is up */

	/* The outbound queue (bus_session_out). */
	uint32_t		 bus_mask;	/* bus_source's events */
	bool			 keymap_owed;
	bool			 formats_owed;	/* BUF_FORMATS had no room */
	bool			 epoch_owed;	/* a new one, the same offer */
	bool			 said_dropped;

	struct wl_list		 link;		/* in bus_sessions */
};

static struct wl_list		 bus_sessions;
static struct wl_list		 bus_creating;	/* CREATEs out */
static bool			 bus_launch_boot;	/* the boot's launches */
static struct wl_display	*session_dpy;
static uint32_t			 session_count;
static uint32_t			 session_creating;	/* CREATEs out */
/* What a destroy gives a session to end itself (session_bus_hurry). */
static int			 destroy_ms = BUS_DESTROY_TIMEOUT_MS;

static void	bus_session_send_buf_formats(struct bus_session *);
static void	bus_session_releases(struct bus_session *);
static void	bus_session_gives(struct bus_session *);
static int	bus_session_hello(struct bus_session *, uint32_t);

/* --- what dom0 sends a session -------------------------------------------- */

/*
 * Every message to a session goes through its connection's outbound
 * queue (bus_conn_queue): dom0's loop never waits on a session.  While
 * bytes wait, the session's source also watches WRITABLE, and its
 * writable event sends them; a message past the queue's 64 KiB is
 * dropped whole, said once; BUF_FORMATS, BUF_RELEASE and BUF_GIVE are
 * never dropped, they wait for room (BUF_GIVE's fd too).  A keymap cannot queue (its text is out of line):
 * one that comes while bytes wait is sent when they are gone, with the
 * old blocking send, which waits up to 1 s for the socket; a key queued
 * meanwhile reaches the session before it.  While a VM's EXPORT is out
 * its bus is not read: READABLE leaves the mask, a hang-up and an error
 * stay.
 */
static void
bus_session_watch_out(struct bus_session *bs)
{
	uint32_t	mask = WL_EVENT_HANGUP | WL_EVENT_ERROR;

	if (!bs->fchan.out)
		mask |= WL_EVENT_READABLE;
	if (bus_conn_queued(&bs->conn) > 0 || bs->keymap_owed ||
	    bs->formats_owed || fbuf_owed_ready(&bs->fbuf) > 0 ||
	    bs->gives_owed > 0 || (bs->ready && (ctl_session_owed(bs) ||
	    open_session_owed(bs))))
		mask |= WL_EVENT_WRITABLE;
	if (bs->bus_source == NULL || mask == bs->bus_mask)
		return;
	wl_event_source_fd_update(bs->bus_source, mask);
	bs->bus_mask = mask;
}

static int
bus_session_out(struct bus_session *bs, const struct bus_msg *msg, int fd)
{
	int	rv;

	/*
	 * Nothing is owed to a session that has not said hello: it gets
	 * the screen, the buffers and the keymap at its handshake
	 * (bus_session_ready), and a spawn waits there.
	 */
	if (!bs->ready)
		return (0);
	rv = bus_conn_queue(&bs->conn, msg, fd);
	if (rv == 1 && !bs->said_dropped) {
		bs->said_dropped = true;
		warnx("session %s: it does not read its bus; a %s dropped",
		    bs->name, bus_msg_type_name(msg->hdr.type));
	}
	bus_session_watch_out(bs);
	return (rv == 0 ? 0 : -1);
}

/*
 * The session's bus is writable: what waits, then a keymap, an epoch,
 * the buffers owed, releases.
 */
static int
bus_session_drain(struct bus_session *bs)
{
	if (bus_conn_flush(&bs->conn) == -1)
		return (-1);
	if (bus_conn_queued(&bs->conn) == 0 && bs->keymap_owed) {
		bs->keymap_owed = false;
		bus_session_send_keymap(bs, wlr_seat_get_keyboard(seat));
	}
	if (bs->formats_owed)
		bus_session_send_buf_formats(bs);
	bus_session_gives(bs);
	bus_session_releases(bs);
	ctl_session_drain(bs);
	open_session_drain(bs);
	bus_session_watch_out(bs);
	return (0);
}

/*
 * A job's message to its session (wl_ctl.c), never dropped: queued when
 * the queue has room past half of it, the rest left for what the screen
 * and the keys send; else 1, and the session's writable event asks for it
 * again (ctl_session_drain).  0 queued, 1 no room yet (or the session
 * still starting), -1 an error, or a session of a minor before
 * BUS_MINOR_SPAWN_JOB, which takes no job.
 */
int
bus_session_job_send(struct bus_session *bs, const struct bus_msg *msg)
{
	size_t	len = sizeof(msg->hdr) + (size_t)msg->hdr.len;

	if (!bs->ready)
		return (1);
	if (bs->conn.peer_minor < BUS_MINOR_SPAWN_JOB) {
		warnx("session %s: minor %llu takes no job; refused",
		    bs->name, (unsigned long long)bs->conn.peer_minor);
		return (-1);
	}
	if (bus_conn_queued(&bs->conn) + len > BUS_OUT_MAX / 2) {
		bus_session_watch_out(bs);
		return (1);
	}
	return (bus_session_out(bs, msg, -1));
}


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

bool
wl_win_is_disposable(struct wl_win *ww)
{
	return (wl_win_is_bus(ww) &&
	    ww->bus_session->cfg.sclass == SESSION_CLASS_DISPOSABLE);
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

	/* Invalidate per-surface buffers. */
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

	/*
	 * The region must be shrink-sealed so a session cannot pull it
	 * out from under us and turn our reads into SIGBUS.  What
	 * matters is that the seal is there, not that we applied it: a
	 * VM's window arrives already sealed and read-only, and
	 * F_ADD_SEALS refuses a descriptor it cannot write.  Ask first,
	 * and only seal what is not sealed already.
	 */
	{
		int	seals;

		seals = fcntl(fd, F_GET_SEALS);
		if (seals == -1) {
			warn("session %s: F_GET_SEALS failed", bs->name);
			close(fd);
			return (-1);
		}
		if (!(seals & F_SEAL_SHRINK) &&
		    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
			warn("session %s: F_SEAL_SHRINK failed", bs->name);
			close(fd);
			return (-1);
		}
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
	bs->shm_gen++;

	return (0);
}

/*
 * Take a VM's opening SHM_CREATE off the socket before any bus
 * connection exists, and feed it through the ordinary mapping path
 * so a guest's window and a container's are validated by one piece
 * of code.
 *
 * A throwaway connection does the reading: bus_conn_recv_fd owns the
 * framing, the descriptor extraction and the close-on-failure, and a
 * fresh conn accepts any first sequence number.  Discarding it
 * afterwards is what keeps the VMM out of the guest's sequence space
 * — the real connection starts fresh on the guest's own first reply.
 */
static int
bus_session_take_fb(struct bus_session *bs)
{
	struct bus_conn	pro;
	struct bus_msg	msg;
	int		fd, rv;

	bus_conn_init(&pro, bs->bus_fd, BUS_ROLE_COMPOSITOR);
	if ((rv = bus_conn_recv_fd(&pro, &msg, &fd)) != 0)
		return (rv);
	if (msg.hdr.type != BUS_MSG_SHM_CREATE) {
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	return (handle_shm_create(bs, &msg, fd));
}

/* --- surface lifecycle --------------------------------------------------- */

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

/*
 * What of its buffer a session's window shows, 1:1 from where its node
 * sits: never past the window's box, whatever size the session sent or
 * the box became since its buffer came.  So no session draws over a
 * border or a window not its own.  Wholly past it: nothing shown.
 */
static void
bus_win_crop(struct wl_win *ww)
{
	struct wlr_scene_buffer	*sb = ww->bus_scene_buf;
	struct wlr_fbox		 src;
	int			 x, y, w, h;

	if (sb == NULL || sb->buffer == NULL)
		return;
	src = sb->src_box;
	if (wlr_fbox_empty(&src)) {
		src.x = src.y = 0;
		src.width = sb->buffer->width;
		src.height = sb->buffer->height;
	}
	x = sb->node.x;
	y = sb->node.y;
	w = (int)src.width;
	h = (int)src.height;
	if (!swm_frame_clip(&x, &y, &w, &h, ww->w.g.w, ww->w.g.h)) {
		wlr_scene_node_set_enabled(&sb->node, false);
		return;
	}
	wlr_scene_node_set_enabled(&sb->node, true);
	if (w == (int)src.width && h == (int)src.height)
		return;
	src.width = w;
	src.height = h;
	wlr_scene_buffer_set_source_box(sb, &src);
	wlr_scene_buffer_set_dest_size(sb, w, h);
}

/* The window's box is sent; what it shows follows the box (above). */
void
send_surface_configure(struct bus_session *bs, struct wl_win *ww)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = ww->bus_surface_id;
	msg.u.surface_configure.x = (uint64_t)ww->w.g.x;
	msg.u.surface_configure.y = (uint64_t)ww->w.g.y;
	msg.u.surface_configure.width = (uint64_t)ww->w.g.w;
	msg.u.surface_configure.height = (uint64_t)ww->w.g.h;
	if (FULLSCREEN(&ww->w))
		msg.u.surface_configure.states |= BUS_STATE_FULLSCREEN;
	if (MAXIMIZED(&ww->w))
		msg.u.surface_configure.states |= BUS_STATE_MAXIMIZED;
	/*
	 * Tiled unless floating, the same test the native path uses to
	 * call wlr_xdg_toplevel_set_tiled (main.c).  A client that only
	 * honours a configure's size when a state says the size is
	 * imposed -- Firefox is one -- keeps its own preferred size
	 * otherwise, and lands smaller than its tile with dead space
	 * around it.  foot honours any size, which is why it did not show
	 * this.  Not while fullscreen: that state owns the sizing, the
	 * way the native path leaves a fullscreen window out of its
	 * set_tiled block.
	 */
	if (!win_floating(&ww->w) && !FULLSCREEN(&ww->w))
		msg.u.surface_configure.states |= BUS_STATE_TILED;
	if (ww->w.s->focus == &ww->w)
		msg.u.surface_configure.states |= BUS_STATE_ACTIVATED;
	/* Scene tree disabled → surface on invisible workspace. */
	if (ww->scene_tree != NULL && !ww->scene_tree->node.enabled)
		msg.u.surface_configure.states |= BUS_STATE_HIDDEN;

	if (bus_session_out(bs, &msg, -1) != 0)
		warnx("session %s: send configure failed for surface %llu",
		    bs->name,
		    (unsigned long long)ww->bus_surface_id);
	bus_win_crop(ww);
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

	/*
	 * No layer surface may render above the lock screen, nor a
	 * disposable's at all: it could cover its windows' mark.
	 */
	if ((msg->u.surface_create.flags & BUS_CREATE_LAYER) &&
	    (session_locked() || bs->cfg.sclass == SESSION_CLASS_DISPOSABLE)) {
		warnx("session %s: rejecting layer surface %s", bs->name,
		    session_locked() ? "during lock" : "of a disposable");
		return;
	}

	if (bus_surface_find(bs, msg->u.surface_create.surface_id) != NULL) {
		warnx("session %s: duplicate surface %llu",
		    bs->name,
		    (unsigned long long)msg->u.surface_create.surface_id);
		return;
	}

	if (s->r_focus == NULL || s->r_focus->ws == NULL) {
		warnx("session %s: no active output for surface", bs->name);
		return;
	}
	/*
	 * Where the surface lands.  A spawn's workspace hint first:
	 * scrotwmd resolved the activation token that traveled with the
	 * SPAWN into a workspace index, container-controlled input, so
	 * a surface may only land on a workspace its own session owns or
	 * on an unassigned one, never inside another session's.  Without
	 * a hint, a session the config bound to workspaces lands on its
	 * own — the focused one if it is the session's, else its first —
	 * never on whichever unassigned workspace happens to be focused:
	 * a VM's window belongs on the VM's workspace, not on the host's
	 * because the host's was up when the guest drew.  Only a session
	 * with no workspace of its own falls through to the focused one,
	 * then to any that accepts it.
	 */
	ws = NULL;
	{
		struct swm_region	*pr;
		struct swm_workspace	*cand;
		uint64_t		 hint;
		int			 wi;

		/*
		 * The hint is a spawn's: scrotwmd sets it from the
		 * activation token that traveled with a SPAWN, and only
		 * before the surface maps.  A layer surface has no
		 * spawn behind it — a client inside the guest opens one
		 * when it likes — so a hint on one is the guest naming
		 * a workspace rather than reporting where it was sent.
		 * It goes where the session's windows go.
		 */
		hint = (msg->u.surface_create.flags & BUS_CREATE_LAYER) ?
		    0 : msg->u.surface_create.ws_hint;
		if (hint > 0 && hint <= (uint64_t)workspace_limit) {
			cand = get_workspace(s, (int)hint - 1);
			if (ws_accepts_session(cand, bs))
				ws = cand;
			else
				warnx("session %s: ws hint %d rejected "
				    "(foreign workspace)", bs->name,
				    (int)hint);
		}
		if (ws == NULL)
			ws = ws_running_session(s, bs);
		if (ws == NULL) {
			pr = s->r_focus;
			if (pr != NULL && ws_accepts_session(pr->ws, bs))
				ws = pr->ws;
		}
		for (wi = 0; ws == NULL && wi < workspace_limit; wi++) {
			cand = get_workspace(s, wi);
			if (ws_accepts_session(cand, bs))
				ws = cand;
		}
	}
	if (ws == NULL) {
		warnx("session %s: no workspace accepts this surface",
		    bs->name);
		return;
	}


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
	ww->bus_flags = msg->u.surface_create.flags;

	/* Window properties. */
	ww->w.handle = ++next_handle;
	ww->w.s = s;
	ww->w.mapped = true;
	ww->w.main = &ww->w;

	ww->w.g.x = 0;
	ww->w.g.y = 0;
	ww->w.g.w = (int)ww->bus_fb_w;
	ww->w.g.h = (int)ww->bus_fb_h;

	/* Name from session (strdup failure is tolerable — NULL is safe). */
	if (asprintf(&ww->w.class_name, "bus/%s", bs->name) < 0)
		ww->w.class_name = NULL;
	if (ww->w.class_name != NULL) {
		ww->w.instance_name = strdup(ww->w.class_name);
		ww->w.win_name = strdup(ww->w.class_name);
	}

	/*
	 * A layer surface is a dock, and a dock is a window: on a
	 * workspace, in the winlist, in the focus list, like every other
	 * one.  The layouts skip it because it does not tile,
	 * load_float_geom follows it to a new region, and it is
	 * unbordered because libswm makes a dock unbordered.  None of
	 * that is written here, and none of it is written twice.
	 *
	 * Which dock it is comes from the layer its client asked for,
	 * and that one value settles both halves together: the scene
	 * tree it is parented into, the very tree a native layer surface
	 * of that layer gets (wl_layer.c), and the stacking state
	 * win_layer() reads back off the window.  They agree because
	 * they are one decision — BACKGROUND is a desktop below
	 * everything, BOTTOM sits under the tiled windows, and TOP and
	 * OVERLAY are above the bar where a menu has to be.
	 */
	ww->w.ws = ws;
	/*
	 * The client's own answer, off the wire.  This is the field
	 * X11 fills from ICCCM WM_HINTS.input and XWayland from its
	 * input model; a bus surface is no different, and asserting
	 * "yes" here handed a guest's wallpaper the user's keyboard
	 * the moment it mapped.
	 */
	ww->w.accepts_focus =
	    BUS_CREATE_KBD_OF(ww->bus_flags) != BUS_CREATE_KBD_NONE;
	ww->w.can_delete = true;
	if (ww->bus_flags & BUS_CREATE_LAYER) {
		unsigned int	layer;

		layer = BUS_CREATE_LAYER_OF(ww->bus_flags);

		switch (layer) {
		case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
			ww->w.type = SWM_WT_DESKTOP;
			break;
		case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
			ww->w.type = SWM_WT_DOCK;
			ww->w.ewmh_flags |= SWM_F_BELOW;
			break;
		default:
			ww->w.type = SWM_WT_DOCK;
			break;
		}
		/*
		 * The region's width, the client's height, at the
		 * region's origin — recorded as the float geometry so
		 * the common reflow carries it to whatever region shows
		 * the workspace next.
		 */
		if (ws->r != NULL) {
			ww->w.g.x = ws->r->g.x;
			ww->w.g.y = ws->r->g.y;
			ww->w.g.w = ws->r->g.w;
		}
		ww->w.g_float = ww->w.g;
		ww->w.g_floatref = (ws->r != NULL) ? ws->r->g : ww->w.g;
		ww->w.g_floatref_root = false;

		ww->scene_tree = wlr_scene_tree_create(layer_trees[layer]);
	} else {
		ww->w.type = SWM_WT_NORMAL;
		ww->w.g_float = ww->w.g;
		ww->w.g_floatref_root = true;

		ww->scene_tree = wlr_scene_tree_create(tile_tree);
	}
	if (ww->scene_tree == NULL) {
		warnx("session %s: wlr_scene_tree_create failed", bs->name);
		free(ww->w.class_name);
		free(ww->w.instance_name);
		free(ww->w.win_name);
		free(ww);
		return;
	}
	ww->scene_tree->node.data = ww;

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

	win_apply_quirks(&ww->w);
	ww->w.main = &ww->w;

	/*
	 * Transient parent: link to the parent bus window so the engine
	 * floats the dialog (win_transient) at its natural size, exactly
	 * like native toplevels.  Never for a layer surface: its layer
	 * decided its tree, and win_layer() gives a transient its main's
	 * layer, so a parent named here would move a dock out from under
	 * both and leave it wherever the main went.  The guest's daemon
	 * sends none; a peer that is not it does not get to.
	 */
	if (msg->u.surface_create.parent_id != 0 &&
	    !(ww->bus_flags & BUS_CREATE_LAYER)) {
		struct wl_win	*pw;

		pw = bus_surface_find(bs, msg->u.surface_create.parent_id);
		if (pw != NULL) {
			ww->w.parent = &pw->w;
			ww->w.main = pw->w.main != NULL ? pw->w.main : &pw->w;
		}
	}

	win_insert(&ww->w);
	bs->surface_count++;
	bs->mapped = true;
	/* libswm draws no border on a dock; asking for one is harmless. */
	border_create(ww);
	/*
	 * A workspace on no region is not on screen.  do_stack() lays out
	 * only the workspaces regions show, so a surface left enabled
	 * here would be drawn over whatever workspace is current until
	 * its own has been shown and left.  Hide it, as a window moved to
	 * an unseen workspace is hidden.  A layer surface is hidden by
	 * the same line for the same reason: its session is not on
	 * screen.
	 */
	if (ws->r == NULL)
		wlr_scene_node_set_enabled(&ww->scene_tree->node, false);

	warnx("session %s: surface %llu created (%s%ux%u) on ws %d%s",
	    bs->name, (unsigned long long)ww->bus_surface_id,
	    (ww->bus_flags & BUS_CREATE_LAYER) ? "layer " : "",
	    ww->bus_fb_w, ww->bus_fb_h, ws->idx + 1,
	    ws->r == NULL ? ", not on screen" : "");

	do_stack();
	send_surface_configure(bs, ww);

	/*
	 * Only EXCLUSIVE takes the seat by appearing, which is what the
	 * native layer path grants and nothing more: ON_DEMAND waits to
	 * be clicked, and focus_view refuses NONE outright.  A guest
	 * panel must not steal the keyboard where the identical native
	 * one would not.
	 */
	if (BUS_CREATE_KBD_OF(ww->bus_flags) == BUS_CREATE_KBD_EXCLUSIVE &&
	    win_focus_on_map(&ww->w))
		focus_view(ww);

	/* SWM_Q_ICONIFY: minimize on map. */
	if (ww->w.quirks & SWM_Q_ICONIFY)
		request_win_state(ww, WIN_REQ_MINIMIZE, true);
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
	    fb_w, fb_h, ww->bus_format, 0);
	if (pb == NULL)
		return;

	if (ww->bus_buffer != NULL)
		wlr_buffer_drop(ww->bus_buffer);
	ww->bus_buffer = &pb->base;

	/* Set damage region and update scene buffer, cut to the box. */
	pixman_region32_init_rect(&damage, (int)dx, (int)dy, dw, dh);
	wlr_scene_buffer_set_source_box(ww->bus_scene_buf, NULL);
	wlr_scene_buffer_set_dest_size(ww->bus_scene_buf, 0, 0);
	wlr_scene_node_set_position(&ww->bus_scene_buf->node, 0, 0);
	wlr_scene_buffer_set_buffer_with_damage(ww->bus_scene_buf,
	    &pb->base, &damage);
	bus_win_crop(ww);
	screen_damage(ww->bus_scene_buf, &damage);
	pixman_region32_fini(&damage);

	wlr_log(WLR_DEBUG, "bus rx SURFACE_DAMAGE session=%s id=%llu "
	    "rect=%ux%u+%u+%u shm_off=%llu fb=%ux%u",
	    bs->name,
	    (unsigned long long)msg->u.surface_damage.surface_id,
	    dw, dh, dx, dy,
	    (unsigned long long)buf_offset,
	    fb_w, fb_h);
}

/*
 * Whether the display GPU shares the CPU's last-level cache (LLC): one
 * without (MTL and after) reads memory, not the CPU's cache.  Asked
 * once; -1 not asked.
 */
static int	gpu_coherent = -1;

/*
 * The kernel this tree builds keeps EXEC_OBJECT_ASYNC on a part with no
 * LLC, the flush done on the CPU (kernel/patches/0002): there a
 * session's dma-buf cannot turn dom0's read into a wait on the
 * session's GPU work.  dom0 runs only on that kernel, so this is known
 * at build time.  Where BUF_FORMATS is built, a part with no LLC is
 * offered modifiers only when this is 1 (regress/test_kernel_patches.sh
 * holds it to the patch).
 */
#define BUS_ASYNC_NO_LLC	1

/*
 * dom0's own file of the display GPU's render node, opened once: for the
 * buffers it makes sessions (fbuf_make) and its reads of the GPU.  dom0
 * draws with pixman, which holds no DRM file.  -1, none.
 */
static int
bus_render_fd(void)
{
	static int	 fd = -2;
	char		*name;
	int		 card;

	if (fd != -2)
		return (fd);
	fd = -1;
	if ((card = wlr_backend_get_drm_fd(backend)) < 0 ||
	    (name = drmGetRenderDeviceNameFromFd(card)) == NULL)
		return (-1);
	if ((fd = open(name, O_RDWR | O_CLOEXEC)) < 0)
		warn("dom0: %s, dom0's render node file", name);
	free(name);
	return (fd);
}

static int
bus_gpu_coherent(void)
{
	drm_i915_getparam_t	 gp;
	drmVersionPtr		 v;
	int			 fd, llc = 0;

	if (gpu_coherent != -1)
		return (gpu_coherent);
	fd = bus_render_fd();
	if (fd >= 0 && (v = drmGetVersion(fd)) != NULL) {
		if (v->name != NULL && strcmp(v->name, "i915") == 0) {
			memset(&gp, 0, sizeof(gp));
			gp.param = I915_PARAM_HAS_LLC;
			gp.value = &llc;
			if (drmIoctl(fd, DRM_IOCTL_I915_GETPARAM, &gp) != 0)
				llc = 0;
		}
		drmFreeVersion(v);
	}
	gpu_coherent = llc == 1;
	return (gpu_coherent);
}

/* --- a session's frames as dma-bufs -------------------------------------- */

/*
 * A session's frame buffer, taken at BUF_ADD: the session's own GPU
 * memory, every plane in the one fd, which dom0 owns and the destroy
 * closes.  It has no data pointer, so pixman never draws it: dom0
 * offers modifiers only while the screen VM draws the desktop.  The
 * scene may hold it past its session: its destroy touches nothing of
 * the session's.
 */
struct bus_frame_buffer {
	struct wl_dmabuf		 d;	/* first: its destroy frees */
	struct bus_session		*bs;	/* till the state table frees it */
	bool				 given;	/* dom0 made it: it may take a plane */
};

/* Refusals in a session's life, then BUF_FORMATS n 0 and an alert. */
#define BUS_BUF_REFUSALS	3
/* A pending frame not ready by then is said, once. */
#define BUS_BUF_LATE_MS		1000
/* A bus handler's answer: its burst ends there, the session goes on. */
#define BUS_MSG_PAUSE		1

static void	bus_fchan_close(struct bus_session *);
static void	bus_fchan_end(struct bus_session *);
static void	bus_fchan_paused(struct bus_session *);

static const struct wlr_buffer_impl bus_fb_impl = {
	.destroy = wl_dmabuf_destroy,
	.get_dmabuf = wl_dmabuf_get_dmabuf,
};

/*
 * The owed releases, from the loop: a buffer's last lock went (the
 * display's flip past it, or the scene's draw), and its serial may be
 * released now.
 */
static void
bus_fb_releases_idle(void *data)
{
	struct bus_session	*bs = data;

	bs->releases_idle = NULL;
	bus_session_releases(bs);
}

/*
 * The buffer's last lock went.  It may run inside the state table's
 * loops or the DRM backend's flip handler: it changes nothing and sends
 * nothing, it schedules one idle send.
 */
static void
bus_fb_released(struct wl_listener *listener, void *data)
{
	struct bus_frame_buffer	*fb = wl_container_of(listener, fb, d.release);
	struct bus_session	*bs = fb->bs;

	(void)data;
	if (bs->releases_idle == NULL)
		bs->releases_idle = wl_event_loop_add_idle(
		    wl_display_get_event_loop(session_dpy),
		    bus_fb_releases_idle, bs);
}

/* fd is taken: the buffer's, or closed. */
static struct bus_frame_buffer *
bus_fb_create(struct bus_session *bs, int fd, const struct bus_buf_add *ba)
{
	struct bus_frame_buffer	*fb;

	if ((fb = wl_dmabuf_new(sizeof(*fb), fd, ba, (uint32_t)ba->format,
	    &bus_fb_impl, bus_fb_released)) != NULL)
		fb->bs = bs;
	return (fb);
}

/* The pending buffer's dma-buf is readable: its writer is done. */
static int
bus_fb_readable(int fd, uint32_t mask, void *data)
{
	struct bus_frame_buffer	*fb = data;
	struct bus_session	*bs = fb->bs;

	(void)fd;
	(void)mask;
	fbuf_ready(&bs->fbuf, fb);
	bus_session_releases(bs);
	return (0);
}

static int
bus_fb_late(void *data)
{
	struct bus_session	*bs = data;

	warnx("session %s: a frame not ready after %d ms; the last one stays",
	    bs->name, BUS_BUF_LATE_MS);
	return (0);
}

static void
bus_fb_watch(void *h)
{
	struct bus_frame_buffer	*fb = h;
	struct bus_session	*bs = fb->bs;
	struct wl_event_loop	*loop;

	loop = wl_display_get_event_loop(session_dpy);
	if (wl_dmabuf_watch(&fb->d, loop, bus_fb_readable, fb) != 0)
		warnx("session %s: a frame cannot be waited on; not shown",
		    bs->name);
	if (bs->buf_late == NULL)
		bs->buf_late = wl_event_loop_add_timer(loop, bus_fb_late, bs);
	if (bs->buf_late != NULL)
		wl_event_source_timer_update(bs->buf_late, BUS_BUF_LATE_MS);
}

static void
bus_fb_unwatch(void *h)
{
	struct bus_frame_buffer	*fb = h;

	wl_dmabuf_unwatch(&fb->d);
	if (fb->bs->buf_late != NULL)
		wl_event_source_timer_update(fb->bs->buf_late, 0);
}

/*
 * The frame on the session's windows: each window's part of it, cut by
 * a source box (never scaled) as the copy path cuts it, with the damage
 * in frame coordinates (n 0: whole), its node at the clipped origin.  A
 * window wholly outside the frame shows nothing: the serial it showed may
 * be released and drawn into.
 */
static void
bus_fb_show(void *h, const struct bus_buf_rect *r, size_t n)
{
	struct bus_frame_buffer	*fb = h;
	struct swm_win		*w;
	struct wl_win		*ww;
	struct wlr_fbox		 box;
	pixman_region32_t	 dmg;
	size_t			 i;
	int			 gx, gy, gw, gh;

	pixman_region32_init(&dmg);
	for (i = 0; i < n; i++)
		pixman_region32_union_rect(&dmg, &dmg, (int)r[i].x,
		    (int)r[i].y, (unsigned)r[i].w, (unsigned)r[i].h);
	TAILQ_FOREACH(w, &wscr.base.managed, manage_entry) {
		ww = WL_WIN(w);
		if (ww->bus_session != fb->bs || ww->bus_scene_buf == NULL)
			continue;
		gx = ww->w.g.x;
		gy = ww->w.g.y;
		gw = ww->w.g.w;
		gh = ww->w.g.h;
		if (!swm_frame_clip(&gx, &gy, &gw, &gh, fb->d.base.width,
		    fb->d.base.height)) {
			/* Its last buffer's serial may be released: none. */
			wlr_scene_buffer_set_buffer(ww->bus_scene_buf, NULL);
			continue;
		}
		wlr_scene_node_set_position(&ww->bus_scene_buf->node,
		    gx - ww->w.g.x, gy - ww->w.g.y);
		if (ww->bus_buffer != NULL) {
			wlr_buffer_drop(ww->bus_buffer);
			ww->bus_buffer = NULL;
		}
		box.x = gx;
		box.y = gy;
		box.width = gw;
		box.height = gh;
		wlr_scene_buffer_set_source_box(ww->bus_scene_buf, &box);
		wlr_scene_buffer_set_dest_size(ww->bus_scene_buf, gw, gh);
		wlr_scene_buffer_set_buffer_with_damage(ww->bus_scene_buf,
		    &fb->d.base, n > 0 ? &dmg : NULL);
		bus_win_crop(ww);
		screen_damage(ww->bus_scene_buf, n > 0 ? &dmg : NULL);
	}
	pixman_region32_fini(&dmg);
}

static void
bus_fb_freed(void *h)
{
	struct bus_frame_buffer	*fb = h;

	/* Owed nothing now: a plane that still holds it never reaches bs. */
	wl_list_remove(&fb->d.release.link);
	wl_list_init(&fb->d.release.link);
	fb->bs = NULL;
	wlr_buffer_drop(&fb->d.base);
}

/*
 * Scanout's allow list: a buffer dom0 made and gave a session it still
 * holds, and nothing else.
 */
const struct bus_session *
bus_buffer_given(struct wlr_buffer *b)
{
	struct bus_frame_buffer	*fb;

	if (b == NULL || b->impl != &bus_fb_impl)
		return (NULL);
	fb = wl_container_of(b, fb, d.base);
	return (fb->given ? fb->bs : NULL);
}

/*
 * Held by anything (wl_dmabuf_busy): the scene, its texture, the
 * display's plane.
 */
static const struct fbuf_ops bus_fb_ops = {
	.lock = wl_dmabuf_lock,
	.unlock = wl_dmabuf_unlock,
	.watch = bus_fb_watch,
	.unwatch = bus_fb_unwatch,
	.show = bus_fb_show,
	.freed = bus_fb_freed,
	.busy = wl_dmabuf_busy,
};

/*
 * What dom0 offers a session of minor 6 at a size: while the screen VM
 * draws the desktop, the modifiers of its outputs that dom0's own layout
 * knows (fbuf_layout_of), each with that layout (check 5), or none and
 * why.  Made once a size and screen, for every session.  Only i915: xe and
 * amdgpu name every dma-buf "drm" (check 2), and dom0 makes its given
 * buffers with i915's own call.  Only the uncompressed modifiers.
 */
static struct {
	int			 valid;
	uint64_t		 width, height;
	uint64_t		 rdev;		/* the render node; 0: none */
	struct fbuf_epoch	 ep;		/* its n and layouts */
} buf_offer;

static const char *
bus_buf_offer_make(void)
{
	uint64_t		 mod[BUS_BUF_MODIFIERS];
	drmVersionPtr		 v;
	struct stat		 st;
	char			*node;
	size_t			 i, n;
	int			 fd, i915;

	/* dom0's pixman draws no GPU buffer: the screen VM draws them. */
	if (!screen_draws())
		return ("no screen VM draws the desktop");
	if ((fd = bus_render_fd()) < 0)
		return ("no render node");
	if ((node = drmGetRenderDeviceNameFromFd(fd)) != NULL) {
		if (stat(node, &st) == 0)
			buf_offer.rdev = (uint64_t)st.st_rdev;
		free(node);
	}
	if (buf_offer.rdev == 0)
		return ("no render node");
	if ((v = drmGetVersion(fd)) == NULL)
		return ("no driver");
	i915 = v->name != NULL && strcmp(v->name, "i915") == 0;
	drmFreeVersion(v);
	if (!i915)
		return ("not i915: its dma-bufs do not name their exporter");
	if (!bus_gpu_coherent() && !BUS_ASYNC_NO_LLC)
		return ("no LLC, and no kernel to keep its reads async");
	/* The screen's outputs' modifiers, dom0's layouts. */
	n = screen_modifiers(mod, BUS_BUF_MODIFIERS);
	for (i = 0; i < n && buf_offer.ep.n < BUS_BUF_MODIFIERS; i++)
		if (fbuf_layout_of(buf_offer.width, buf_offer.height, mod[i],
		    &buf_offer.ep.l[buf_offer.ep.n]) == 0)
			buf_offer.ep.n++;
	if (buf_offer.ep.n == 0)
		return ("no modifier dom0 both makes and the screen shows");
	return (NULL);
}

static void
bus_buf_offer(uint64_t w, uint64_t h)
{
	const char	*why;

	if (buf_offer.valid && buf_offer.width == w && buf_offer.height == h)
		return;
	memset(&buf_offer, 0, sizeof(buf_offer));
	buf_offer.valid = 1;
	buf_offer.width = w;
	buf_offer.height = h;
	if ((why = bus_buf_offer_make()) != NULL) {
		buf_offer.ep.n = 0;
		warnx("dom0: sessions copy their frames (%s)", why);
	} else
		warnx("dom0: sessions may send frames as dma-bufs, "
		    "%llu modifiers at %llux%llu",
		    (unsigned long long)buf_offer.ep.n,
		    (unsigned long long)w, (unsigned long long)h);
}

/* The extent covering every region, the size a session's frame is. */
static int
bus_screen_extent(uint64_t *wp, uint64_t *hp)
{
	struct swm_region	*r;
	int			 w = 0, h = 0;

	TAILQ_FOREACH(r, &wscr.base.rl, entry) {
		if (X(r) + (int)WIDTH(r) > w)
			w = X(r) + (int)WIDTH(r);
		if (Y(r) + (int)HEIGHT(r) > h)
			h = Y(r) + (int)HEIGHT(r);
	}
	if (w <= 0 || h <= 0)
		return (-1);
	*wp = (uint64_t)w;
	*hp = (uint64_t)h;
	return (0);
}

/*
 * One more refusal: a line naming the check (why NULL: said already), and
 * at the third the session copies for good (BUF_FORMATS n 0), a VM's
 * frame channel is closed, and an alert is raised.  A malformed BUF_ADD
 * and one from the wrong source are refused at any epoch; past those,
 * only a BUF_ADD of the current epoch is.
 */
static void
bus_buf_refuse(struct bus_session *bs, const char *why)
{
	if (why != NULL)
		warnx("session %s: a buffer refused: %s", bs->name, why);
	if (++bs->buf_refused != BUS_BUF_REFUSALS)
		return;
	warnx("session %s: %d buffers refused; its frames are copied from "
	    "now on", bs->name, BUS_BUF_REFUSALS);
	bus_fchan_close(bs);
	guru_raise(ALERT_BUF_REFUSED, ALERT_OBJ_NONE, bs->name, 1);
	guru_refresh();
	bus_session_send_buf_formats(bs);
}

/*
 * Checks 1 to 5 on fd, ba's descriptor, its source the bus or a VM's
 * frame channel, each a refusal; then held.  fd is taken.  Check 6, the
 * import, is the screen VM's vmm-gfx's: dom0's pixman imports no GPU
 * buffer, and one the screen's vmm-gfx refuses stays out of its SCENE
 * (wl_screen.c).
 */
static void
bus_buf_take(struct bus_session *bs, const struct bus_buf_add *ba, int fd)
{
	struct bus_frame_buffer		*fb;
	const char			*why;

	if (fbuf_check(fd, ba, &bs->buf_ep, "i915", "/proc/self/fdinfo",
	    &why) != 0) {
		if (fd >= 0)
			close(fd);
		bus_buf_refuse(bs, why);
		return;
	}
	if ((fb = bus_fb_create(bs, fd, ba)) == NULL) {
		warnx("session %s: a buffer closed: no memory", bs->name);
		return;
	}
	if (fbuf_add(&bs->fbuf, ba->serial, ba->width, ba->height, fb) != 0)
		wlr_buffer_drop(&fb->d.base);
}

/* --- buffers dom0 makes (minor 7) ---------------------------------------- */

/*
 * dom0 makes a container session's buffers at minor 7 and gives them
 * (BUF_GIVE); a VM's stays at minor 6's rules whatever its hello says:
 * its bus carries no fd.
 */
static int
bus_buf_gives(struct bus_session *bs)
{
	return (!bus_session_is_vm(bs) &&
	    bs->conn.peer_minor >= BUS_MINOR_GPU_GIVE);
}

/*
 * The given buffers a session may keep live: dom0's fdinfo count of
 * each (fbuf_live), FBUF_GIVEN a session, BUS_GIVEN_ALL across dom0.
 * An epoch that would pass a session's demotes it, as three refusals
 * do: n 0 from now on, and the alert.  One that would pass dom0's
 * demotes the session that holds the most, this one on a tie; when
 * that is another, this epoch goes ahead, and the other's buffers go
 * as it lets them go.  0: bs may be given an epoch's buffers.
 */
#define BUS_GIVEN_ALL	64
static int
bus_buf_capped(struct bus_session *bs)
{
	struct bus_session	*o, *most = bs;
	size_t			 live, all = 0, n, mostn;

	live = mostn = fbuf_live(&bs->fbuf, "/proc/self/fdinfo");
	if (live + BUS_BUF_LIVE > FBUF_GIVEN) {
		bs->buf_refused = BUS_BUF_REFUSALS - 1;
		bus_buf_refuse(bs, "it keeps the buffers dom0 gave it");
		return (-1);
	}
	wl_list_for_each(o, &bus_sessions, link) {
		n = o == bs ? live : fbuf_live(&o->fbuf, "/proc/self/fdinfo");
		all += n;
		if (n > mostn) {
			most = o;
			mostn = n;
		}
	}
	if (all + BUS_BUF_LIVE <= BUS_GIVEN_ALL)
		return (0);
	most->buf_refused = BUS_BUF_REFUSALS - 1;
	bus_buf_refuse(most, "it holds the most of dom0's given buffers");
	return (most == bs ? -1 : 0);
}

/*
 * One buffer of the epoch at the size and the modifier picked, made by
 * dom0 itself in that modifier's layout (fbuf_make: a new GEM object on
 * dom0's render node file, exported as it is made), held as a serial
 * above every one before (fbuf_admit, fbuf_add), its fd kept to count
 * (fbuf_give) and given (BUF_GIVE).  0, or -1: none made.
 */
static int
bus_buf_give_one(struct bus_session *bs)
{
	const struct fbuf_layout	*l = NULL;
	struct bus_frame_buffer		*fb;
	struct bus_msg			 msg;
	struct bus_buf_add		*ba = &msg.u.buf_give;
	uint64_t			 i;
	int				 fd, keep;

	for (i = 0; i < bs->buf_ep.n && i < BUS_BUF_MODIFIERS && l == NULL;
	    i++)
		if (bs->buf_ep.l[i].modifier == bs->buf_pick)
			l = &bs->buf_ep.l[i];
	if (l == NULL ||
	    (fd = fbuf_make(bus_render_fd(), l)) < 0)
		return (-1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_GIVE;
	msg.hdr.len = sizeof(*ba);
	ba->epoch = bs->buf_ep.epoch;
	ba->serial = bs->fbuf.last + 1;
	ba->width = bs->buf_ep.width;
	ba->height = bs->buf_ep.height;
	ba->format = BUS_BUF_XRGB8888;
	ba->modifier = l->modifier;
	ba->planes = l->planes;
	for (i = 0; i < l->planes && i < BUS_BUF_PLANES; i++) {
		ba->offset[i] = l->offset[i];
		ba->stride[i] = l->stride[i];
	}
	if ((keep = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) {
		close(fd);
		return (-1);
	}
	if (fbuf_admit(&bs->fbuf, ba->serial) != 0) {
		close(fd);
		close(keep);
		return (-1);
	}
	/* fd is the buffer's, or closed. */
	if ((fb = bus_fb_create(bs, fd, ba)) == NULL) {
		close(keep);
		return (-1);
	}
	fb->given = true;
	if (fbuf_add(&bs->fbuf, ba->serial, ba->width, ba->height, fb) != 0) {
		wlr_buffer_drop(&fb->d.base);
		close(keep);
		return (-1);
	}
	if (fbuf_give(&bs->fbuf, ba->serial, keep) != 0)
		close(keep);
	(void)bus_session_out(bs, &msg, fb->d.fd);
	return (0);
}

/*
 * The buffers owed of the epoch, each when the queue has room for it
 * and its fd: else they wait for the queue to drain, as BUF_FORMATS
 * does.  One dom0 cannot make: the epoch's buffers stop, and a new
 * epoch with no modifiers follows, the alert raised; the next epoch
 * offers them again.
 */
static void
bus_session_gives(struct bus_session *bs)
{
	while (bs->gives_owed > 0) {
		if (!bus_conn_room(&bs->conn, sizeof(struct bus_buf_add)) ||
		    bs->conn.out_nfd == BUS_OUT_FDS) {
			bus_session_watch_out(bs);
			return;
		}
		if (bus_buf_give_one(bs) != 0) {
			warnx("session %s: dom0 could not make its buffers; "
			    "its frames are copied this epoch", bs->name);
			guru_raise(ALERT_BUF_NOMEM, ALERT_OBJ_NONE, bs->name,
			    1);
			guru_refresh();
			bs->gives_owed = 0;
			bs->buf_nomem = true;
			bs->epoch_owed = true;
			bus_session_send_buf_formats(bs);
			return;
		}
		bs->gives_owed--;
	}
	bus_session_watch_out(bs);
}

/*
 * BUF_PICK: the session's one answer to the epoch.  One of an old epoch
 * was in flight: dropped.  A malformed one, one of an epoch dom0 did
 * not send, a second, or a modifier not offered is a refusal.  n 0:
 * the session copies, nothing made; else the epoch's buffers are owed.
 */
static void
handle_buf_pick(struct bus_session *bs, struct bus_msg *msg)
{
	const struct bus_buf_pick	*bp = &msg->u.buf_pick;
	uint64_t			 i;

	if (!bus_buf_gives(bs) || bus_msg_validate_buf_pick(bp) != 0) {
		bus_buf_refuse(bs, "a malformed BUF_PICK");
		return;
	}
	if (bp->epoch < bs->buf_ep.epoch)
		return;
	if (bp->epoch > bs->buf_ep.epoch || bs->buf_picked == bp->epoch) {
		bus_buf_refuse(bs, bp->epoch > bs->buf_ep.epoch ?
		    "an epoch dom0 did not send" : "a second BUF_PICK");
		return;
	}
	bs->buf_picked = bp->epoch;
	if (bp->n == 0)
		return;
	for (i = 0; i < bs->buf_ep.n && i < BUS_BUF_MODIFIERS; i++)
		if (bs->buf_ep.l[i].modifier == bp->modifier)
			break;
	if (i == bs->buf_ep.n || i == BUS_BUF_MODIFIERS) {
		bus_buf_refuse(bs, "a modifier dom0 did not offer");
		return;
	}
	bs->buf_pick = bp->modifier;
	bs->gives_owed = BUS_BUF_LIVE;
	warnx("session %s: renders into dom0's buffers, modifier %#llx at "
	    "%llux%llu", bs->name, (unsigned long long)bp->modifier,
	    (unsigned long long)bs->buf_ep.width,
	    (unsigned long long)bs->buf_ep.height);
	bus_session_gives(bs);
}

/*
 * BUF_ADD, its fd taken here.  Its source first: a container's comes with
 * its descriptor and res 0; a VM's names a resource, with no descriptor
 * (a VM's bus carries the VMM's alone), and dom0 asks its vmm-gfx for it.
 * An old epoch's was in flight: closed, no refusal; so is any of a VM
 * whose vmm-gfx ended, its n 0 maybe owed.  Then check 0, which
 * closes and does not count, and checks 1 to 6, each a refusal.  A VM's
 * EXPORT pauses its bus (BUS_MSG_PAUSE) until the reply or the timer.
 */
static int
handle_buf_add(struct bus_session *bs, struct bus_msg *msg, int fd)
{
	const struct bus_buf_add	*ba = &msg->u.buf_add;
	int				 vm = bus_session_is_vm(bs);

	if (bus_msg_validate_buf_add(ba) != 0) {
		if (fd >= 0)
			close(fd);
		bus_buf_refuse(bs, "a malformed BUF_ADD");
		return (0);
	}
	if (vm ? ba->res == 0 || fd >= 0 : ba->res != 0) {
		if (fd >= 0)
			close(fd);
		bus_buf_refuse(bs, "a buffer's source not its session's");
		return (0);
	}
	/* dom0 makes this session's buffers: it has none to add. */
	if (bus_buf_gives(bs)) {
		if (fd >= 0)
			close(fd);
		bus_buf_refuse(bs, "a BUF_ADD from a session dom0 gives to");
		return (0);
	}
	if (ba->epoch < bs->buf_ep.epoch || (vm && bs->gfx_ended)) {
		if (fd >= 0)
			close(fd);
		return (0);
	}
	/* A VM whose channel the refusals closed is copied, n 0 maybe owed. */
	if (ba->epoch > bs->buf_ep.epoch || bs->buf_ep.n == 0 ||
	    (vm && bs->fchan.fd < 0)) {
		if (fd >= 0)
			close(fd);
		bus_buf_refuse(bs, ba->epoch > bs->buf_ep.epoch ?
		    "an epoch dom0 did not send" : "its frames are copied");
		return (0);
	}
	/* Check 0: closed, not counted. */
	if (fbuf_admit(&bs->fbuf, ba->serial) != 0 ||
	    !fbuf_rate(&bs->buf_rate, session_now_ms())) {
		if (fd >= 0)
			close(fd);
		warnx("session %s: a buffer closed: an old serial, past %d "
		    "live, or past %d a second", bs->name, BUS_BUF_LIVE,
		    FBUF_RATE);
		return (0);
	}
	if (!vm) {
		bus_buf_take(bs, ba, fd);
		return (0);
	}
	if (fchan_export(&bs->fchan, ba) != 0) {
		bus_fchan_end(bs);
		return (0);
	}
	bus_fchan_paused(bs);
	return (BUS_MSG_PAUSE);
}

/* --- a VM's frames, by resource, from its vmm-gfx ------------------------ */

/*
 * The pause follows bs->fchan.out: the bus's mask, and the export's
 * timer, made with the channel's source at the launch.  Called at the
 * send and when out may have cleared, never while it stays set: the
 * timer is armed once, so nothing read meanwhile moves the second.
 */
static void
bus_fchan_paused(struct bus_session *bs)
{
	if (bs->fchan_timer != NULL)
		wl_event_source_timer_update(bs->fchan_timer,
		    bs->fchan.out ? FCHAN_EXPORT_MS : 0);
	bus_session_watch_out(bs);
}

/*
 * The channel is done with: the export's timer, the channel's source,
 * then the channel, closed with any reply in it, an EXPORT out dropped
 * and the bus read again.  No callback of the channel's comes after.
 */
static void
bus_fchan_close(struct bus_session *bs)
{
	if (bs->fchan_timer != NULL) {
		wl_event_source_remove(bs->fchan_timer);
		bs->fchan_timer = NULL;
	}
	if (bs->fchan_source != NULL) {
		wl_event_source_remove(bs->fchan_source);
		bs->fchan_source = NULL;
	}
	fchan_close(&bs->fchan);
	bus_session_watch_out(bs);
}

/*
 * vmm-gfx's end, the channel's hang-up: the VM's frames come by the
 * pixel window, if at all (n 0), and its shown buffer stays, its last
 * good frame: the GPU writes it no more, but the guest's CPU still can,
 * which changes only its own picture.  No refusal: the monitor's
 * ALERT_GPU_LOST says what happened.
 */
static void
bus_fchan_end(struct bus_session *bs)
{
	warnx("session %s: vmm-gfx ended; its frames are copied", bs->name);
	bus_fchan_close(bs);
	bs->gfx_ended = true;
	bus_session_send_buf_formats(bs);
}

/*
 * No reply in FCHAN_EXPORT_MS: the export and its BUF_ADD dropped, one
 * refusal, and a new epoch with the same offer, so the guest adds its
 * buffers again and sends no frame of a serial dom0 never held.
 */
static int
bus_fchan_timeout(void *data)
{
	struct bus_session	*bs = data;

	if (!bs->fchan.out)
		return (0);
	warnx("session %s: vmm-gfx did not answer", bs->name);
	fchan_timeout(&bs->fchan);
	bus_fchan_paused(bs);
	bus_buf_refuse(bs, NULL);
	if (bs->fchan.fd >= 0) {
		bs->epoch_owed = true;
		bus_session_send_buf_formats(bs);
	}
	return (0);
}

/* One reply a wakeup; a hang-up or an error is vmm-gfx's end. */
static int
bus_fchan_readable(int fd, uint32_t mask, void *data)
{
	struct bus_session	*bs = data;
	struct bus_buf_add	 ba;
	const char		*why;
	int			 bfd;

	(void)fd;
	switch (fchan_reply(&bs->fchan, bs->buf_ep.epoch, &bfd, &ba, &why)) {
	case FCHAN_BUF:
		bus_fchan_paused(bs);
		bus_buf_take(bs, &ba, bfd);
		break;
	case FCHAN_REFUSED:
		bus_fchan_paused(bs);
		bus_buf_refuse(bs, why);
		break;
	case FCHAN_FAILED:
		/* The host's fault: no refusal; a new epoch, as a timeout. */
		warnx("session %s: vmm-gfx could not export a buffer",
		    bs->name);
		bus_fchan_paused(bs);
		bs->epoch_owed = true;
		bus_session_send_buf_formats(bs);
		break;
	case FCHAN_BROKE:
		/* Broken, or a guest's: the three refusals at once. */
		warnx("session %s: its frame channel broke: %s", bs->name,
		    why);
		bs->buf_refused = BUS_BUF_REFUSALS - 1;
		bus_buf_refuse(bs, NULL);
		return (0);
	case FCHAN_ENDED:
		bus_fchan_end(bs);
		return (0);
	default:
		/* An old epoch's reply clears out; a late one, nothing. */
		if (!bs->fchan.out)
			bus_fchan_paused(bs);
		break;
	}
	/* Level-triggered: it would wake the loop on every turn. */
	if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) && bs->fchan.fd >= 0)
		bus_fchan_end(bs);
	return (0);
}

/*
 * BUF_FRAME: a serial dom0 does not hold, of an old epoch, or with
 * damage outside this epoch's frame (it was in flight) is dropped.
 * Shown at once when its writer is done, else when its dma-buf polls
 * readable.
 */
static void
handle_buf_frame(struct bus_session *bs, struct bus_msg *msg)
{
	const struct bus_buf_frame	*fr = &msg->u.buf_frame;
	struct bus_frame_buffer		*fb;

	if (bus_msg_validate_buf_frame(fr, bs->buf_ep.width,
	    bs->buf_ep.height) != 0 ||
	    (fb = fbuf_get(&bs->fbuf, fr->serial)) == NULL)
		return;
	(void)fbuf_frame(&bs->fbuf, fr->serial, fr->damage, (size_t)fr->n,
	    wl_dmabuf_done(&fb->d));
	bus_session_releases(bs);
}

static void
handle_buf_remove(struct bus_session *bs, struct bus_msg *msg)
{
	if (bus_msg_validate_buf_remove(&msg->u.buf_remove) == 0)
		(void)fbuf_remove(&bs->fbuf, msg->u.buf_remove.serial);
}


static void
handle_frame_damage(struct bus_session *bs, struct bus_msg *msg)
{
	struct swm_screen	*s = &wscr.base;
	struct swm_win		*w;
	struct wl_win		*ww;
	uint32_t		 fw, fh;
	uint64_t		 stride;
	uint8_t			*frame;

	if (bs->shm_base == NULL) {
		warnx("session %s: FRAME_DAMAGE before SHM_CREATE", bs->name);
		return;
	}
	/*
	 * Window rects index rows by the stride, inside the frame the
	 * session named, which must lie in its region.
	 */
	if (bus_msg_validate_frame_damage(&msg->u.frame_damage,
	    (uint64_t)bs->shm_size) != 0)
		return;
	fw = (uint32_t)msg->u.frame_damage.width;
	fh = (uint32_t)msg->u.frame_damage.height;
	stride = msg->u.frame_damage.stride;
	frame = (uint8_t *)bs->shm_base + msg->u.frame_damage.buf_offset;

	/*
	 * In dma-buf mode a session may still copy (its own GPU lost, or
	 * none): its copied frame replaces the buffers dom0 showed.  So does
	 * a VM's after its vmm-gfx ended, which left its shown buffer kept.
	 */
	if (bs->buf_ep.n > 0 || bs->gfx_ended) {
		fbuf_copied(&bs->fbuf);
		bus_session_releases(bs);
	}

	/* One INFO line per session: proof the frame path is alive. */
	if (!bs->saw_frame) {
		bs->saw_frame = true;
		warnx("session %s: first frame %ux%u stride=%llu",
		    bs->name, fw, fh, (unsigned long long)stride);
	}

	/*
	 * Distribute the composited frame across per-surface scene
	 * buffers.  Each bus window gets a pixel buffer pointing
	 * directly into the frame SHM at its tiled position.  The
	 * buffer width is the window width; the stride is the frame
	 * stride so rows are read at the correct offset.  Format is
	 * XRGB8888: the composited output is opaque — ignore alpha so
	 * the renderer always treats pixels as fully opaque.
	 *
	 * This avoids wlr_scene_buffer_set_source_box(), which requires
	 * matching dest_size and has renderer-specific UV mapping.
	 */
	TAILQ_FOREACH(w, &s->managed, manage_entry) {
		struct bus_pixel_buffer	*wpb;
		uint8_t			*win_data;
		size_t			 off;
		int			 gx, gy, gw, gh;

		ww = WL_WIN(w);
		if (ww->bus_session != bs || ww->bus_scene_buf == NULL)
			continue;

		gx = ww->w.g.x;
		gy = ww->w.g.y;
		gw = ww->w.g.w;
		gh = ww->w.g.h;

		/*
		 * The window's tiled rect can fall partly or wholly
		 * outside this frame when the layout, output, or bar
		 * changed and the guest has not repainted at the new
		 * size yet (a workspace switch, a different-sized output,
		 * a balloon resize).  Clip to the overlap and show that,
		 * rather than skip the whole window: skipping keeps a
		 * stale/NULL buffer, and an idle guest sends no further
		 * frame, so the window stays black.  A clip shows the
		 * part that fits now; the next full frame replaces it.
		 * No overlap at all -> keep the last buffer, if it is a copy.
		 */
		if (!swm_frame_clip(&gx, &gy, &gw, &gh, (int)fw, (int)fh)) {
			wlr_log(WLR_DEBUG, "session %s: surface fully outside "
			    "frame %ux%u; keeping last buffer",
			    bs->name, fw, fh);
			/* Not a released dma-buf: the session draws in it. */
			if (ww->bus_buffer == NULL)
				wlr_scene_buffer_set_buffer(ww->bus_scene_buf,
				    NULL);
			continue;
		}

		/* A dma-buf frame cut its buffer with these; a copy does not. */
		wlr_scene_buffer_set_source_box(ww->bus_scene_buf, NULL);
		wlr_scene_buffer_set_dest_size(ww->bus_scene_buf, 0, 0);
		wlr_scene_node_set_position(&ww->bus_scene_buf->node,
		    gx - ww->w.g.x, gy - ww->w.g.y);

		off = (size_t)gy * (size_t)stride + (size_t)gx * 4;
		win_data = frame + off;

		/*
		 * One buffer a window: the last one again while the window
		 * sits where it did, in the same region at the same stride.
		 * Setting it again marks the window damaged; the screen's
		 * copy is told too, or it keeps the frame before.
		 */
		if (ww->bus_buffer != NULL) {
			wpb = wl_container_of(ww->bus_buffer, wpb, base);
			if (wpb->data == win_data && wpb->gen == bs->shm_gen &&
			    wpb->format == DRM_FORMAT_XRGB8888 &&
			    wpb->stride == (size_t)stride &&
			    wpb->base.width == gw && wpb->base.height == gh) {
				if (!bs->said_reuse) {
					bs->said_reuse = true;
					warnx("session %s: a window's buffer "
					    "reused", bs->name);
				}
				bus_win_crop(ww);
				screen_redrawn(ww->bus_scene_buf, &wpb->base);
				continue;
			}
		}

		wpb = bus_pbuf_create(win_data, (uint32_t)gw, (uint32_t)gh,
		    DRM_FORMAT_XRGB8888, (size_t)stride);
		if (wpb == NULL) {
			wlr_scene_buffer_set_buffer(ww->bus_scene_buf, NULL);
			if (ww->bus_buffer != NULL) {
				wlr_buffer_drop(ww->bus_buffer);
				ww->bus_buffer = NULL;
			}
			continue;
		}
		wpb->gen = bs->shm_gen;

		wlr_scene_buffer_set_buffer(ww->bus_scene_buf, &wpb->base);
		/*
		 * Keep ours until the next frame replaces it, as the damage
		 * path does: the scene lets go of a buffer once it is a
		 * texture, and the screen copies a window's pixels from
		 * the buffer (wl_screen.c).
		 */
		if (ww->bus_buffer != NULL)
			wlr_buffer_drop(ww->bus_buffer);
		ww->bus_buffer = &wpb->base;
		bus_win_crop(ww);
	}
}

/*
 * Title/app_id update from the session.  Store the names on the
 * shared swm_win and let the engine re-match quirks — the same path
 * native toplevels take on set_title/set_app_id.
 */
static void
handle_surface_meta(struct bus_session *bs, struct bus_msg *msg)
{
	struct wl_win	*ww;
	const char	*title, *app_id;

	if (bus_msg_validate_surface_meta(&msg->u.surface_meta) != 0) {
		warnx("session %s: invalid SURFACE_META", bs->name);
		return;
	}

	ww = bus_surface_find(bs, msg->u.surface_meta.surface_id);
	if (ww == NULL)
		return;

	title = msg->u.surface_meta.title;
	app_id = msg->u.surface_meta.app_id;

	free(ww->w.win_name);
	ww->w.win_name = NULL;
	if (title[0] != '\0') {
		ww->w.win_name = strdup(title);
		if (ww->w.win_name == NULL)
			err(1, "strdup win_name");
	}

	free(ww->w.class_name);
	ww->w.class_name = NULL;
	free(ww->w.instance_name);
	ww->w.instance_name = NULL;
	if (app_id[0] != '\0') {
		ww->w.class_name = strdup(app_id);
		if (ww->w.class_name == NULL)
			err(1, "strdup class_name");
		ww->w.instance_name = strdup(app_id);
		if (ww->w.instance_name == NULL)
			err(1, "strdup instance_name");
	}

	win_apply_quirks(&ww->w);
	ftl_update_title(ww);
	ftl_update_app_id(ww);
	bar_update();
}

/*
 * A session client asked its compositor for a state change; apply it
 * through the same path foreign-toplevel requests take.  spectrwm
 * honors _NET_WM_STATE requests the same way.
 */
static void
handle_surface_request(struct bus_session *bs, struct bus_msg *msg)
{
	struct wl_win	*ww;

	if (bus_msg_validate_surface_request(&msg->u.surface_request) != 0) {
		warnx("session %s: invalid SURFACE_REQUEST", bs->name);
		return;
	}

	ww = bus_surface_find(bs, msg->u.surface_request.surface_id);
	if (ww == NULL)
		return;

	switch (msg->u.surface_request.request) {
	case BUS_REQ_FULLSCREEN:
		request_win_state(ww, WIN_REQ_FULLSCREEN,
		    msg->u.surface_request.value != 0);
		break;
	case BUS_REQ_MAXIMIZE:
		request_win_state(ww, WIN_REQ_MAXIMIZE,
		    msg->u.surface_request.value != 0);
		break;
	case BUS_REQ_MINIMIZE:
		request_win_state(ww, WIN_REQ_MINIMIZE,
		    msg->u.surface_request.value != 0);
		break;
	}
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

	wlr_log(WLR_DEBUG, "bus rx SURFACE_RESIZE session=%s id=%llu "
	    "%ux%u -> %llux%llu",
	    bs->name,
	    (unsigned long long)msg->u.surface_resize.surface_id,
	    ww->bus_fb_w, ww->bus_fb_h,
	    (unsigned long long)w64, (unsigned long long)h64);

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
	struct wl_win	*ww;

	ww = bus_surface_find(bs, msg->u.surface_destroy.surface_id);
	if (ww == NULL)
		return;
	bus_surface_teardown(ww);
}

/*
 * Take one bus surface down.  Reached from the wire through
 * handle_surface_destroy, and directly by anything on this side that
 * already holds the window — the kill binding, a session going away.
 * Splitting the lookup from the work is what lets those callers avoid
 * fabricating a message to reach code they own: a wire handler's job
 * is to decide whether an untrusted message names something real, and
 * routing internal control flow back through it is how that stops
 * being true.
 */
void
bus_surface_teardown(struct wl_win *ww)
{
	struct swm_screen	*s = &wscr.base;
	struct bus_session	*bs;
	struct swm_win		*next;
	int			 i;

	if (ww == NULL || ww->bus_session == NULL)
		return;
	bs = ww->bus_session;

	warnx("session %s: surface %llu destroyed",
	    bs->name,
	    (unsigned long long)ww->bus_surface_id);

	ww->w.mapped = false;
	if (grab_win == ww)
		end_interactive();
	press_win_gone(ww);

	/* Destroy scene nodes. */
	if (ww->bus_buffer != NULL) {
		wlr_buffer_drop(ww->bus_buffer);
		ww->bus_buffer = NULL;
	}
	if (ww->scene_tree != NULL) {
		for (i = 0; i < 4; i++)
			ww->border[i] = NULL;
		ww->mark = NULL;
		wlr_scene_node_destroy(&ww->scene_tree->node);
		ww->scene_tree = NULL;
		ww->bus_scene_buf = NULL;	/* destroyed with tree */
	}

	/* Focus next window if this was focused. */
	if (s->focus == &ww->w) {
		next = get_focus_other(&ww->w);
		/*
		 * The window is about to be freed, so the seat must
		 * leave it whether or not the next one can take it.
		 */
		if (next == NULL || !focus_view(WL_WIN(next))) {
			if (ww->w.ws != NULL) {
				ww->w.ws->focus = NULL;
				ww->w.ws->focus_raise = NULL;
			}
			unfocus_current();
		}
	}
	kill_refs(&ww->w);
	win_remove(&ww->w);
	bs->surface_count--;
	/*
	 * A disposable is used once: its last window gone, it ends once its
	 * program is over too, unless a window comes within BUS_DISP_REAP_MS
	 * (a splash, then the main one).  Not while it ends already: no
	 * source.
	 */
	if (bs->surface_count == 0 && bs->bus_source != NULL)
		bus_session_idle(bs, BUS_DISP_REAP_MS);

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
	case BUS_MSG_FRAME_DAMAGE:
		handle_frame_damage(bs, msg);
		break;
	case BUS_MSG_BUF_FRAME:
		handle_buf_frame(bs, msg);
		break;
	case BUS_MSG_BUF_REMOVE:
		handle_buf_remove(bs, msg);
		break;
	case BUS_MSG_BUF_PICK:
		handle_buf_pick(bs, msg);
		break;
	case BUS_MSG_SURFACE_META:
		handle_surface_meta(bs, msg);
		break;
	case BUS_MSG_SURFACE_REQUEST:
		handle_surface_request(bs, msg);
		break;
	case BUS_MSG_MENU:
		/* Said once a session, however many it sends. */
		if (bus_msg_validate_menu(&msg->u.menu) != 0) {
			if (!bs->said_menu_bad)
				warnx("session %s: invalid MENU", bs->name);
			bs->said_menu_bad = true;
			break;
		}
		if (bs->conn.peer_minor < BUS_MINOR_MENU) {
			if (!bs->said_menu_bad)
				warnx("session %s: MENU below bus minor %d, "
				    "refused", bs->name, BUS_MINOR_MENU);
			bs->said_menu_bad = true;
			break;
		}
		bs->menu_open = msg->u.menu.open != 0;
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

		bus_surface_teardown(ww);
	}
}

/*
 * The session is over: crash, kill, its own exit, or a bus stream that
 * can no longer be trusted.  All of them land here — a half-closed fd
 * never raises HANGUP and a desynced peer never reads sense again, so
 * on a level-triggered loop anything short of full teardown refires
 * every dispatch, forever, at 100%% CPU.  Disarm the source, drop the
 * surfaces, destroy once the dispatch unwinds.  The compositor and
 * every other session carry on: isolation is per session; a dead one
 * protects nothing and endangers nothing.
 */
static int
bus_session_gone(struct bus_session *bs, const char *why)
{
	struct bus_session	*d;

	warnx("session %s: %s, session gone", bs->name, why);
	/* Its disposables are its own: they end with it. */
	wl_list_for_each(d, &bus_sessions, link)
		if (strcmp(d->owner, bs->name) == 0 && d->bus_source != NULL)
			(void)bus_session_gone(d, "its session ended");
	if (bs->bus_source != NULL) {
		wl_event_source_remove(bs->bus_source);
		bs->bus_source = NULL;
	}
	if (bs->hello_timer != NULL) {
		wl_event_source_remove(bs->hello_timer);
		bs->hello_timer = NULL;
	}
	/* The export's timer, the channel's source, the channel: no reply. */
	bus_fchan_close(bs);
	bus_session_destroy_surfaces(bs);
	if (wl_event_loop_add_idle(wl_display_get_event_loop(session_dpy),
	    bus_session_destroy_idle, bs) == NULL) {
		/*
		 * No idle means no deferred destroy would ever run and
		 * the dead session would leak.  The source is already
		 * removed — destroying here, inside the callback, is
		 * legal, and nothing touches bs after this returns.
		 */
		bus_session_destroy(bs);
	}
	return (0);
}

/*
 * A disposable's timer.  Ended by its job (session_bus_dispose_end): a
 * start still out is dropped, destroyed at its answer, else it is gone.
 * Else, a windowed one whose program is over, with no window since the
 * timer was set: gone, whichever of the two came last.  One whose
 * program runs on with no window runs till its owner ends, or its
 * session_timeout.
 */
static int
bus_session_reap(void *data)
{
	struct bus_session	*bs = data;

	if (bs->end_why != NULL) {
		if (bus_session_starting(bs->name) == bs)
			ans_start_drop(&bs->start);
		else if (bs->bus_source != NULL)
			(void)bus_session_gone(bs, bs->end_why);
	} else if (bs->owner[0] != '\0' && bs->surface_count == 0 &&
	    bs->prog_over && bs->bus_source != NULL)
		(void)bus_session_gone(bs, "its program ended and its last "
		    "window closed");
	return (0);
}

/*
 * A windowed disposable's idle wait: its reap timer ms on, to end it if
 * it is idle then (bus_session_reap).  Never while an end is under way
 * (end_why): the end's time is the end's, and nothing the guest does
 * moves it.  Any other session: nothing.
 */
static void
bus_session_idle(struct bus_session *bs, int ms)
{
	if (bs->owner[0] != '\0' && bs->reap_timer != NULL &&
	    bs->end_why == NULL)
		(void)wl_event_source_timer_update(bs->reap_timer, ms);
}

/*
 * A SPAWN's program over (SPAWN_DONE): a windowed disposable's, its
 * idle wait, so it ends with no window left; one that never had a
 * window, BUS_DISP_FIRST_MS on.  Any other session's, said.  -1 for a
 * bad one: the session ends.
 */
static int
bus_session_spawn_done(struct bus_session *bs, const struct bus_spawn_done *d)
{
	if (bus_msg_validate_spawn_done(d) != 0) {
		warnx("session %s: a bad SPAWN_DONE", bs->name);
		return (-1);
	}
	wlr_log(WLR_INFO, "session %s: a program ended, status 0x%llx",
	    bs->name, (unsigned long long)d->status);
	bs->prog_over = true;
	bus_session_idle(bs, bs->mapped ? BUS_DISP_REAP_MS :
	    BUS_DISP_FIRST_MS);
	return (0);
}

/*
 * End disposable bs, for why: from its timer, never inside a caller
 * that may be its own bus reader.  One ending already keeps its first
 * why, and ends now.  A session that is not a disposable is left as it
 * is.
 */
void
session_bus_dispose_end(struct bus_session *bs, const char *why)
{
	if (bs->cfg.sclass != SESSION_CLASS_DISPOSABLE)
		return;
	if (bs->end_why == NULL)
		bs->end_why = why;
	(void)wl_event_source_timer_update(bs->reap_timer, 1);
}

/*
 * A disposable's session_timeout: its jobs stopped (ctl_session_timeout,
 * TERM, KILL) and it ends once they are, or at the stop's end at the
 * latest; with no job, it ends now.  An end already under way stands.
 */
static int
bus_session_timeout(void *data)
{
	struct bus_session	*bs = data;
	int			 ms;

	warnx("session %s: its session_timeout ran out", bs->name);
	if (bs->end_why != NULL)
		return (0);
	bs->end_why = "its session_timeout ran out";
	ms = ctl_session_timeout(bs);
	(void)wl_event_source_timer_update(bs->reap_timer, ms > 0 ? ms : 1);
	return (0);
}

/* A disposable's timers let go. */
static void
bus_session_timers_free(struct bus_session *bs)
{
	if (bs->reap_timer != NULL) {
		wl_event_source_remove(bs->reap_timer);
		bs->reap_timer = NULL;
	}
	if (bs->timeout_timer != NULL) {
		wl_event_source_remove(bs->timeout_timer);
		bs->timeout_timer = NULL;
	}
}

/*
 * The bus reader, the sessions' and the trunk's: up to BUS_SESSION_BURST
 * messages from c, each to handle.  Bounded, because a peer is on the
 * other end of it.  A guest's cost per message is one write of a header;
 * ours is the work the message asks for, a frame's pixel copy included,
 * so a guest that never stops sending wins this race by a wide margin and
 * the loop never returns -- and this is the compositor's only thread, so
 * every other session's input and drawing stop with it.  The event
 * source is level-triggered, so what is left re-fires and every peer
 * gets a turn; a cap costs nothing but the fairness it buys.
 *
 * The fd is nonblocking and a stream owes us a frame in as many pieces
 * as it likes; a VM's frame routinely lands as header, then payload.
 * Only bus_conn_recv_nb accumulates across wakeups.  A blocking-style
 * reader here read the EAGAIN between the pieces as an error and killed
 * the session -- deterministically, once the host was busy.
 *
 * handle answers 0 to go on, BUS_MSG_PAUSE to end the burst after its
 * message (a VM's EXPORT is out: its bus is not read until the reply),
 * and -1 to end the peer.
 *
 * 1 when the peer would block, 0 at the cap or a pause, -1 when it is
 * gone, its stream is broken, or handle refused a message: the caller
 * ends it.
 */
static int
bus_burst(struct bus_conn *c, int (*handle)(void *, struct bus_msg *),
    void *arg)
{
	struct bus_msg	msg;
	int		rv, i;

	for (i = 0; i < BUS_SESSION_BURST; i++) {
		if ((rv = bus_conn_recv_nb(c, &msg)) == 1)
			return (1);
		if (rv != 0 || (rv = handle(arg, &msg)) < 0)
			return (-1);
		if (rv == BUS_MSG_PAUSE)
			return (0);
	}
	return (0);
}

/*
 * One message from a session.  recv_nb captures an SCM_RIGHTS fd, so
 * SHM_CREATE and BUF_ADD need nothing special: take it, and close it on
 * any other message.  NET_PORT_DROPPED and NET_TIME are the net VM's alone,
 * DEV_USB and DEV_GONE dev.vm's (bus_msg_vm_only): a session that sends
 * one loses its bus.
 */
static int
bus_session_msg(void *arg, struct bus_msg *msg)
{
	struct bus_session	*bs = arg;
	int			 shm_fd, vm;

	shm_fd = bus_conn_take_fd(&bs->conn);
	if (msg->hdr.type == BUS_MSG_BUF_ADD)
		return (handle_buf_add(bs, msg, shm_fd));
	if (msg->hdr.type == BUS_MSG_SHM_CREATE) {
		/* One region a session (scrotwmd sends one, a VM's comes
		 * from its VMM). */
		if (bs->shm_base != NULL) {
			warnx("session %s: a second region, refused", bs->name);
			if (shm_fd >= 0)
				close(shm_fd);
			return (-1);
		}
		handle_shm_create(bs, msg, shm_fd);
		return (0);
	}
	if (shm_fd >= 0)
		close(shm_fd);
	if (msg->hdr.type == BUS_MSG_SPAWN_DONE)
		return (bus_session_spawn_done(bs, &msg->u.spawn_done));
	/* A job's output, stdin taken and end, the control socket's. */
	if (msg->hdr.type == BUS_MSG_SPAWN_OUT ||
	    msg->hdr.type == BUS_MSG_SPAWN_IN_TAKEN ||
	    msg->hdr.type == BUS_MSG_SPAWN_EXIT)
		return (ctl_session_msg(bs, msg));
	/* A file it opens in a disposable, or a disposable took (wl_open.c). */
	if (msg->hdr.type == BUS_MSG_OPEN ||
	    msg->hdr.type == BUS_MSG_OPEN_DATA ||
	    msg->hdr.type == BUS_MSG_FILE_TAKEN ||
	    msg->hdr.type == BUS_MSG_FILE_FAILED ||
	    msg->hdr.type == BUS_MSG_OPEN_OWN)
		return (open_session_msg(bs, msg));
	if ((vm = bus_msg_vm_only(msg->hdr.type)) != 0) {
		warnx("session %s: sent %s, %s alone", bs->name,
		    bus_msg_type_name(msg->hdr.type), vm == BUS_VM_NET ?
		    "the net VM's" : "dev.vm's");
		return (-1);
	}
	bus_session_handle_msg(bs, msg);
	return (0);
}

/*
 * Called by wl_event_loop when the bus fd is readable.
 */
static int
bus_session_readable(int fd, uint32_t mask, void *data)
{
	struct bus_session	*bs = data;
	int			 rv;

	(void)fd;
	if (!bs->ready)
		return (bus_session_hello(bs, mask));
	if ((mask & WL_EVENT_WRITABLE) && bus_session_drain(bs) != 0)
		return (bus_session_gone(bs, "its bus broke"));
	/*
	 * A VM's EXPORT is out: what dom0 sends goes on, nothing is read.
	 * A hang-up or an error now ends it at once: both are
	 * level-triggered, and would wake the loop on every turn.
	 */
	if (bs->fchan.out) {
		if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
			return (bus_session_gone(bs, gone_why(mask)));
		return (0);
	}
	rv = bus_burst(&bs->conn, bus_session_msg, bs);
	/*
	 * The reader gives EOF and a broken stream the same answer, but
	 * they are not the same fault and the mask says which: a peer that
	 * is gone raises a hangup or an error, and a peer still connected
	 * and writing bytes that cannot parse raises neither.  Both end the
	 * session; each says so as itself, because "it went away" and "it
	 * lost the stream" send whoever reads the log looking in different
	 * places.  And a peer gone with nothing left to read: a hangup or
	 * an error is level-triggered, so returning would only be woken
	 * again to learn the same thing.
	 */
	if (rv == -1 ||
	    (rv == 1 && (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))))
		return (bus_session_gone(bs, gone_why(mask)));
	return (0);
}

/* --- the net VM's bus ---------------------------------------------------- */

/*
 * The net VM's trunk is not a session: no surface, no workspace, no
 * framebuffer, not on bus_sessions, so no lookup by name and no walk
 * over the sessions -- a broadcast, a reap, the cleanup's destroy, the
 * count -- ever reaches it.  It has its own connection and event source;
 * the monitor hands its bus over the sync channel (mon_sync.h), and the
 * rules for what crosses are net_relay's (net_relay.h), apart so a table
 * can test them.  Its reader is the sessions' (bus_burst).
 */
static struct {
	struct bus_conn		 conn;
	int			 fd;		/* -1: none */
	struct wl_event_source	*source;
	struct net_relay	 relay;
} trunk = { .fd = -1, .conn = { .fd = -1, .recv_fd = -1 } };

const struct net_relay *
trunk_relay(void)
{
	return (&trunk.relay);
}

static struct wl_event_source	*mon_sync_source;

/* A record for the monitor; one it cannot take yet is lost.  A lost
 * READY or DROPPED the monitor's deadline turns into a restart; a lost
 * LOST, the trunk's halt on its bus's hang-up (trunk_close). */
static void
mon_sync_tell(const struct mon_sync_rec *r)
{
	if (net_rec_send(privsep_sync_fd, r, sizeof(*r), -1) != 0)
		warnx("sync channel: a record for the monitor lost: %s",
		    strerror(errno));
}

/* Close the trunk's bus; the VMM halts on the hang-up.  LOST tells the
 * monitor, which kills the trunk all the same. */
static void
trunk_close(const char *why)
{
	struct mon_sync_rec	r;

	if (trunk.fd == -1)
		return;
	if (why != NULL) {
		warnx("trunk: %s; its bus closed", why);
		net_relay_lost(&trunk.relay, &r);
		mon_sync_tell(&r);
	}
	if (trunk.source != NULL)
		wl_event_source_remove(trunk.source);
	trunk.source = NULL;
	bus_conn_close(&trunk.conn);
	(void)close(trunk.fd);
	trunk.fd = -1;
}

/*
 * A new scan from the net VM, or F5's change on the last: the monitor
 * asked its one choice (privsep_wifi, CHOOSE), and that JOIN sent to the
 * net VM when it is another than the last sent (trunk_wifi_sent), NONE
 * too, or a network while the link is off.  With F5's radio off, NONE
 * with RADIO_OFF instead, till the link says DOWN.  A join that failed
 * is the supplicant's to try again, at its own pace.  F5's pick, a saved
 * network Enter named, this boot's, goes with each CHOOSE
 * (trunk_wifi_pick).  The key never stays here: the request and the
 * message are wiped.  0, or -1 when the send fails.
 */
static bool			trunk_wifi_sent;
static struct bus_wifi_net	trunk_wifi_last;	/* its SSID alone */
static bool			trunk_wifi_off;		/* F5's W */
/* F5's pick, its SSID alone. */
static struct bus_wifi_net	trunk_wifi_want;

static struct helper_wifi	trunk_wifi_b;	/* CHOOSE, and its reply */
static struct ans_wifi		trunk_wifi_ans;	/* CHOOSE out, on which scan */
static int	trunk_wifi_send(struct helper_wifi *);
static int	trunk_wifi(void);

/*
 * CHOOSE's answer, judged on the state now, not the state it was asked
 * in: the radio turned off since, F5 saving or forgetting a network
 * since (asked again), a newer scan, or the net VM gone -- the answer is
 * dropped and the choice made again on what is now (trunk_wifi).  Else
 * the choice sent on (trunk_wifi_send); none, nothing to join.
 */
static void
trunk_wifi_done(int rc, const char *err, void *arg)
{
	static struct helper_wifi	b;

	(void)err;
	(void)arg;
	b = trunk_wifi_b;
	explicit_bzero(&trunk_wifi_b, sizeof(trunk_wifi_b));
	if (rc != 0)
		/* No world's record: none to join, the radio on all the same. */
		explicit_bzero(&b.join, sizeof(b.join));
	switch (ans_wifi_answer(&trunk_wifi_ans, trunk.relay.ready,
	    trunk_wifi_off, &trunk.relay.wifi_scan)) {
	case ANS_WIFI_SEND:
		if (trunk_wifi_send(&b) != 0)
			trunk_close("the Wi-Fi choice not sent");
		break;
	case ANS_WIFI_AGAIN:
		if (trunk_wifi() != 0)
			trunk_close("the Wi-Fi choice not sent");
		break;
	case ANS_WIFI_DROP:
		break;
	}
	explicit_bzero(&b, sizeof(b));
}

static int
trunk_wifi(void)
{
	static struct helper_wifi	b;

	if (!trunk_wifi_off) {
		/* The world's choice on this scan, never waited on. */
		if (!ans_wifi_ask(&trunk_wifi_ans, &trunk.relay.wifi_scan))
			return (0);	/* one out: asked again on its answer */
		memset(&trunk_wifi_b, 0, sizeof(trunk_wifi_b));
		trunk_wifi_b.mode = HELPER_WIFI_CHOOSE;
		trunk_wifi_b.scan = trunk.relay.wifi_scan;
		memcpy(trunk_wifi_b.net.ssid, trunk_wifi_want.ssid,
		    trunk_wifi_want.ssid_len);
		trunk_wifi_b.net.ssid_len = trunk_wifi_want.ssid_len;
		privsep_async_wifi(&trunk_wifi_b, trunk_wifi_done, NULL);
		return (0);
	}
	memset(&b, 0, sizeof(b));
	b.mode = HELPER_WIFI_CHOOSE;
	b.join.flags = BUS_WIFI_RADIO_OFF;
	return (trunk_wifi_send(&b));
}

/* The choice in b sent to the net VM, when it is another than the last. */
static int
trunk_wifi_send(struct helper_wifi *bp)
{
	static struct bus_msg		out;
	struct helper_wifi		b = *bp;
	uint64_t			st = trunk.relay.wifi_link.state;
	int				rv = 0;

	if (trunk_wifi_off ? !trunk_wifi_sent || st != BUS_WIFI_LINK_DOWN :
	    !trunk_wifi_sent || trunk_wifi_last.ssid_len != b.join.ssid_len ||
	    memcmp(trunk_wifi_last.ssid, b.join.ssid, b.join.ssid_len) != 0 ||
	    (b.join.kind != BUS_WIFI_JOIN_NONE &&
	    (st == BUS_WIFI_LINK_OFF || st == 0))) {
		memset(&out, 0, sizeof(out));
		out.hdr.type = BUS_MSG_NET_WIFI_JOIN;
		out.hdr.len = sizeof(out.u.net_wifi_join);
		out.u.net_wifi_join = b.join;
		memset(&trunk_wifi_last, 0, sizeof(trunk_wifi_last));
		memcpy(trunk_wifi_last.ssid, b.join.ssid, b.join.ssid_len);
		trunk_wifi_last.ssid_len = (uint8_t)b.join.ssid_len;
		trunk_wifi_sent = true;
		rv = bus_conn_send(&trunk.conn, &out);
		explicit_bzero(&out, sizeof(out));
	}
	explicit_bzero(&b, sizeof(b));
	return (rv);
}

/*
 * F5 saved or forgot a network: the choice on the last scan, F5's list,
 * sent now whatever it is, not at the next scan, which comes a scan
 * interval later.  Only past the handshake, as the relay sends nothing
 * before it (net_relay_from_mon).
 */
void
trunk_wifi_again(void)
{
	trunk_wifi_sent = false;
	if (trunk.relay.ready && trunk_wifi() != 0)
		trunk_close("the Wi-Fi choice not sent");
}

/*
 * F5's Enter on a saved network: n's SSID the monitor's pick from now, this
 * boot, and the choice sent now (trunk_wifi_again).
 */
void
trunk_wifi_pick(const struct bus_wifi_net *n)
{
	memset(&trunk_wifi_want, 0, sizeof(trunk_wifi_want));
	memcpy(trunk_wifi_want.ssid, n->ssid, n->ssid_len);
	trunk_wifi_want.ssid_len = n->ssid_len;
	trunk_wifi_again();
}

/*
 * F5's W: the radio off, NONE with RADIO_OFF sent now and again at a
 * scan of a net VM that has it on (a new one); or on again, the choice
 * sent now.  For this boot alone.
 */
bool
trunk_wifi_toggle(void)
{
	trunk_wifi_off = !trunk_wifi_off;
	trunk_wifi_again();
	return (trunk_wifi_off);
}

bool
trunk_wifi_asked_off(void)
{
	return (trunk_wifi_off);
}

static int	devvm_link_send(void);

/*
 * F5's uplink mode and dev.vm's place, the world's settings', to the
 * net VM: at its handshake and each time the settings are saved; none to
 * a net VM below BUS_MINOR_NET_MODE.  0, or -1 when the send fails.
 */
static int
trunk_mode(void)
{
	struct keys_settings	s;
	struct bus_msg		out;

	if (!trunk.relay.ready || trunk.conn.peer_minor < BUS_MINOR_NET_MODE)
		return (0);
	settings_now(&s);
	memset(&out, 0, sizeof(out));
	out.hdr.type = BUS_MSG_NET_UPLINK_MODE;
	out.hdr.len = sizeof(out.u.net_uplink_mode);
	out.u.net_uplink_mode.mode = (uint64_t)(s.uplink - 1);
	out.u.net_uplink_mode.devvm = s.devvm == KEYS_SET_ON;
	return (bus_conn_send(&trunk.conn, &out));
}

void
trunk_mode_again(void)
{
	if (trunk_mode() != 0)
		trunk_close("the uplink mode not sent");
}

/*
 * The uplink's lease said at each change of its link: its kind and the
 * NIC it is on, its place in the net VM (NET_UPLINK's at), or none.
 */
static void
trunk_uplink_said(const struct bus_net_uplink *u)
{
	static struct bus_net_uplink	said;

	if (said.state == u->state && said.kind == u->kind &&
	    said.at == u->at)
		return;
	said = *u;
	if (u->state != BUS_NET_UPLINK_LEASE)
		warnx("trunk: uplink: no lease");
	else
		warnx("trunk: uplink: lease on %s NIC 00:%02x.%u",
		    u->kind == BUS_NET_UPLINK_WIFI ? "Wi-Fi" : "wired",
		    (unsigned int)u->at >> 3, (unsigned int)u->at & 7);
}

/* One message from the trunk, by net_relay's rules. */
static int
trunk_msg(void *arg, struct bus_msg *msg)
{
	struct mon_sync_rec	r;
	struct timespec		ts;
	int			rv;

	(void)arg;
	(void)clock_gettime(CLOCK_BOOTTIME, &ts);	/* the monitor's */
	rv = net_relay_from_trunk(&trunk.relay, &trunk.conn, msg,
	    (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000, &r);
	if (rv == -1)
		return (-1);
	if (msg->hdr.type == BUS_MSG_NET_WIFI_SCAN && trunk_wifi() != 0)
		return (-1);
	if (msg->hdr.type == BUS_MSG_NET_STATS)
		panel_net_sampled();
	if (msg->hdr.type == BUS_MSG_NET_UPLINK)
		trunk_uplink_said(&trunk.relay.uplink);
	/* A new net VM told F5's radio off at its handshake, not its scan. */
	if (rv == 1 && r.op == MON_SYNC_READY && trunk_wifi_off &&
	    trunk.conn.peer_minor >= BUS_MINOR_NET_WIFI && trunk_wifi() != 0)
		return (-1);
	/* And its uplink mode: a new one starts at wired first. */
	if (rv == 1 && r.op == MON_SYNC_READY && trunk_mode() != 0)
		return (-1);
	/* And dev.vm's adapter, as dev.vm last said it. */
	if (rv == 1 && r.op == MON_SYNC_READY && devvm_link_send() != 0)
		return (-1);
	if (rv == 1 && r.op == MON_SYNC_TIME && trunk.relay.drops > 0) {
		warnx("trunk: %llu NET_TIME records dropped, sooner than "
		    "32 s", (unsigned long long)trunk.relay.drops);
		trunk.relay.drops = 0;
	}
	if (rv == 1)
		mon_sync_tell(&r);
	return (0);
}

static int
trunk_readable(int fd, uint32_t mask, void *data)
{
	int	rv;

	(void)fd;
	(void)data;
	rv = bus_burst(&trunk.conn, trunk_msg, NULL);
	if (rv == -1)
		trunk_close("sent what the relay does not take, or went");
	else if (rv == 1 && (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
		trunk_close(gone_why(mask));
	return (0);
}

/*
 * A VM's bus from the monitor, fd, set up on c: a stream socket whose
 * end takes no descriptor (net_relay_bus_valid), its HELLO sent without
 * a wait -- the ACK comes through readable -- and watched, *src.  The
 * connection is set up first, so its close is always of what it holds.
 * NULL, or why not: the caller closes it.
 */
static const char *
vm_bus_open(struct bus_conn *c, int fd, wl_event_loop_fd_func_t readable,
    struct wl_event_source **src)
{
	bus_conn_init(c, fd, BUS_ROLE_COMPOSITOR);
	if (!net_relay_bus_valid(fd))
		return ("its bus is not a stream socket that refuses "
		    "descriptors");
	if (bus_conn_set_nonblock(c) != 0 || bus_conn_hello_send(c) != 0)
		return ("its handshake could not start");
	*src = wl_event_loop_add_fd(wl_display_get_event_loop(session_dpy),
	    fd, WL_EVENT_READABLE, readable, NULL);
	return (*src == NULL ? "its bus could not be watched" : NULL);
}

/*
 * The monitor's TRUNK: a new trunk's bus, of its generation.  It must be
 * a stream socket whose end takes no descriptor (net_relay_bus_valid), or
 * it is closed and LOST said.  Then the handshake's HELLO, without a
 * wait: the ACK comes through the reader (net_relay_from_trunk); its
 * bus set up by vm_bus_open.
 *
 * What goes to the trunk is bounded by the plan: a HELLO, then at most an
 * ADD and a DEL a port in flight, as a tag's next ADD waits for its
 * DROPPED -- under 4 KB, far inside the socket's buffer -- so
 * bus_conn_send's short wait for room never comes.  A JOIN goes at a scan
 * or at an F5 change: a net VM that stops reading holds F5's key for that
 * wait, then its bus is closed (trunk_wifi_again).
 * A record type that could send more must bound itself again.
 */
static void
trunk_open(uint64_t gen, int fd)
{
	const char	*why;

	trunk_close(NULL);
	net_relay_trunk(&trunk.relay, gen);
	trunk.fd = fd;
	if ((why = vm_bus_open(&trunk.conn, fd, trunk_readable,
	    &trunk.source)) != NULL)
		trunk_close(why);
}

/* --- dev.vm's bus -------------------------------------------------------- */

/*
 * dev.vm is not a session either, as the trunk is not: its own
 * connection and source, its bus handed once a boot over the sync
 * channel (MON_SYNC_DEVVM).  Its devices' last states are devvm_usbs,
 * F7's (wl_devvm.h); its bus closed, they are gone, as dev.vm is: the
 * VMM halts on the hang-up, and the monitor says its devices are gone
 * until power off.
 */
/* The lines a bus says of its devices; past them, one line and no more. */
#define DEVVM_SAID	64

static struct {
	struct bus_conn		 conn;
	int			 fd;		/* -1: none */
	struct wl_event_source	*source;
	bool			 ready;		/* its HELLO_ACK taken */
	/*
	 * Its input, a program's (input_program_add): made at its ready,
	 * finished at its bus's close; its motion summed till a frame's end.
	 */
	struct wlr_keyboard	 kb;
	struct wlr_pointer	 ptr;
	struct devvm_motion	 mo;
	bool			 heard;		/* its first input said */
	uint32_t		 mask;		/* its source's */
	int			 said;		/* lines said of it */
	struct devvm_usbs	 usbs;
	/* Its adapter as it last said (DEV_LINK), zeros for none. */
	struct bus_dev_link	 link;
	/*
	 * Its uplink, the monitor's (DEVVM_UPLINK): the devices let in and
	 * the adapter's speed as last told it, told_n SIZE_MAX to tell
	 * again, as when it did not answer; and from its last answer, the
	 * consent's adapter's ids, "" for none, and whether the port is on
	 * the switch (devvm_uplink_heard).
	 */
	size_t			 told_n;
	struct bus_dev_usb	 told;
	uint32_t		 told_mbps;
	char			 up_vendor[BUS_DEV_ATTR];
	char			 up_product[BUS_DEV_ATTR];
	bool			 up_open;
} devvm = { .fd = -1, .conn = { .fd = -1, .recv_fd = -1 },
    .told_n = SIZE_MAX };

/*
 * What goes of dev.vm's own making, its adapter's state to the net VM
 * and its devices to the monitor, goes at most one a DEVVM_PACE_MS: a
 * dev.vm that churns costs a message each, not a flood.  devvm_paced:
 * true when one may go now, counted; false when its timer, made once,
 * is set for when it may (due then sends the state as it is).
 */
#define DEVVM_PACE_MS	500
struct devvm_pace {
	struct wl_event_source	*timer;
	uint32_t		 ms;		/* the last one's */
	bool			 sent;
};

/*
 * dev.vm's input into wlroots as a device's: its keyboard's keys
 * (wlr_keyboard_notify_key, which keeps its modifiers), its pointer's
 * buttons, motion, wheels and frames on its signals, the time of each
 * now's, CLOCK_MONOTONIC's ms, as libinput's.
 */
static const struct wlr_keyboard_impl	devvm_kb_impl = { .name = "dev.vm" };
static const struct wlr_pointer_impl	devvm_ptr_impl = { .name = "dev.vm" };

static uint32_t
devvm_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
}

static void
devvm_key(void *arg, uint32_t code, bool down)
{
	struct wlr_keyboard_key_event	ev = { .time_msec = devvm_ms(),
	    .keycode = code, .update_state = true, .state = down ?
	    WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED };

	(void)arg;
	wlr_keyboard_notify_key(&devvm.kb, &ev);
}

static void
devvm_button(void *arg, uint32_t code, bool down)
{
	struct wlr_pointer_button_event	ev = { .pointer = &devvm.ptr,
	    .time_msec = devvm_ms(), .button = code, .state = down ?
	    WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED };

	(void)arg;
	wlr_pointer_notify_button(&devvm.ptr, &ev);
}

static void
devvm_motion(void *arg, int32_t dx, int32_t dy)
{
	struct wlr_pointer_motion_event	ev = { .pointer = &devvm.ptr,
	    .time_msec = devvm_ms(), .delta_x = dx, .delta_y = dy,
	    .unaccel_dx = dx, .unaccel_dy = dy };

	(void)arg;
	wl_signal_emit_mutable(&devvm.ptr.events.motion, &ev);
}

/* A wheel's detents: up is negative on Wayland, 15 a detent, 120ths. */
static void
devvm_axis(void *arg, bool horizontal, int32_t v)
{
	struct wlr_pointer_axis_event	ev = { .pointer = &devvm.ptr,
	    .time_msec = devvm_ms(), .source = WL_POINTER_AXIS_SOURCE_WHEEL,
	    .orientation = horizontal ? WL_POINTER_AXIS_HORIZONTAL_SCROLL :
	    WL_POINTER_AXIS_VERTICAL_SCROLL,
	    .relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
	    .delta = horizontal ? 15.0 * v : -15.0 * v,
	    .delta_discrete = horizontal ? 120 * v : -120 * v };

	(void)arg;
	wl_signal_emit_mutable(&devvm.ptr.events.axis, &ev);
}

static void
devvm_frame(void *arg)
{
	(void)arg;
	wl_signal_emit_mutable(&devvm.ptr.events.frame, &devvm.ptr);
}

static const struct devvm_input_ops	devvm_input_ops = {
	devvm_key, devvm_button, devvm_motion, devvm_axis, devvm_frame
};

static bool
devvm_paced(struct devvm_pace *p, wl_event_loop_timer_func_t due)
{
	uint32_t	since;

	since = devvm_ms() - p->ms;
	if (p->sent && since < DEVVM_PACE_MS) {
		if (p->timer == NULL)
			p->timer = wl_event_loop_add_timer(
			    wl_display_get_event_loop(session_dpy), due, NULL);
		if (p->timer != NULL && wl_event_source_timer_update(p->timer,
		    (int)(DEVVM_PACE_MS - since)) == 0)
			return (false);
	}
	p->ms = devvm_ms();
	p->sent = true;
	return (true);
}

static void	devvm_report(void);
static void	devvm_link_tell(void);

static void
devvm_close(const char *why)
{
	if (devvm.fd == -1)
		return;
	warnx("dev.vm: %s; its bus closed, its %zu device(s) gone", why,
	    devvm.usbs.n);
	if (devvm.source != NULL)
		wl_event_source_remove(devvm.source);
	devvm.source = NULL;
	bus_conn_close(&devvm.conn);
	(void)close(devvm.fd);
	devvm.fd = -1;
	/* The finishes release what is held, still a program's. */
	if (devvm.ready) {
		wlr_keyboard_finish(&devvm.kb);
		wlr_pointer_finish(&devvm.ptr);
		input_program_gone();
	}
	devvm.ready = devvm.heard = false;
	devvm.said = 0;
	devvm.usbs.n = 0;
	memset(&devvm.link, 0, sizeof(devvm.link));
	devvm_link_tell();
	devvm_report();
}

/*
 * The compositor never waits on dev.vm: what goes to it is queued
 * (bus_conn_queue), its bus watched for room while bytes wait.  An AUTH
 * the queue drops leaves its device unauthorized, said.  0, or -1 when
 * the bus failed.  m NULL: what waits, sent.
 */
static int
devvm_send(const struct bus_msg *m)
{
	uint32_t	mask = WL_EVENT_READABLE;
	int		rv;

	if (m != NULL && (rv = bus_conn_queue(&devvm.conn, m, -1)) != 0) {
		if (rv == -1)
			return (-1);
		warnx("dev.vm: it does not read its bus; an AUTH of %s "
		    "dropped", m->u.dev_auth.port);
	}
	if ((rv = bus_conn_flush(&devvm.conn)) == -1)
		return (-1);
	if (rv == 1)
		mask |= WL_EVENT_WRITABLE;
	if (mask != devvm.mask) {
		wl_event_source_fd_update(devvm.source, mask);
		devvm.mask = mask;
	}
	return (0);
}

const struct devvm_usbs *
devvm_devices(void)
{
	return (&devvm.usbs);
}

int
devvm_set(const struct bus_dev_usb *u, int on)
{
	const struct bus_dev_usb	*d;
	struct bus_msg			 out;

	if (devvm.fd == -1 || (d = devvm_same(&devvm.usbs, u)) == NULL)
		return (-1);
	/*
	 * On: the monitor told first, its AUTH when it answers
	 * (devvm_auth_due), so its gate is shut before dev.vm binds it.
	 * Off: at once; dev.vm saying it out tells the monitor.
	 */
	devvm_grant(&devvm.usbs, d, on != 0);
	if (on) {
		devvm.told_n = SIZE_MAX;
		devvm_report();
		return (0);
	}
	devvm_auth(d, 0, &out);
	if (devvm_send(&out) != 0) {
		devvm_close("its bus failed");
		return (-1);
	}
	return (0);
}

/*
 * While devices wait (allow_hotplug=0), the monitor asked of each that
 * came, once and one at a time, whether its stamp is kept (DEVICE
 * CHECK): a yes, while it is still that device, its AUTH on.  The monitor
 * says yes only inside a scan's window, so a kept device waits for F7's
 * scan, as the dom0's do.  One CHECK out at most: dev.vm cannot fill the
 * helper's queue F7's acts share.
 */
static struct bus_dev_usb	devvm_asked;	/* the CHECK out's record */
static void	devvm_check_done(int, const char *, void *);

static void
devvm_check(void)
{
	size_t	i;

	if (devvm.fd == -1 || allow_hotplug ||
	    privsep_async_pending(devvm_check_done))
		return;
	for (i = 0; i < devvm.usbs.n; i++)
		if (!devvm.usbs.asked[i] && !devvm.usbs.d[i].authorized) {
			devvm.usbs.asked[i] = true;
			devvm_asked = devvm.usbs.d[i];
			privsep_async_device("", &devvm_asked,
			    HELPER_DEVICE_CHECK, 0, devvm_check_done, NULL);
			return;
		}
}

static void
devvm_check_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	if (rc == 0 && devvm_set(&devvm_asked, 1) == 0)
		warnx("dev.vm: usb %s %s:%s stamped: let in",
		    devvm_asked.port, devvm_asked.attr[BUS_DEV_VENDOR],
		    devvm_asked.attr[BUS_DEV_PRODUCT]);
	devvm_check();
}

/*
 * The monitor told which of dev.vm's devices are let in and its adapter's
 * speed (DEVVM_UPLINK LET_IN), its uplink's gate and its port's rate,
 * each time that changes and after each grant: one out at most, paced,
 * the last state sent once it answers.  Not answered, it is told again,
 * and dev.vm's input is dropped till then.  An answer, its or another's,
 * that puts the port on the switch where the devices say it should not
 * be (the port held till the net VM drops it): it is told again till it
 * is off.
 */
static struct helper_devvm_uplink	devvm_up;	/* the LET_IN out's */
static struct devvm_pace		devvm_report_pace;
static void	devvm_report_done(int, const char *, void *);
static void	devvm_uplink_heard(const struct helper_devvm_uplink *);

/*
 * Whether the monitor was told n and one, the devices let in: their count
 * and the one's stamp (devvm_stamp_same), not whether dev.vm authorized it.
 */
static bool
devvm_told(size_t n, const struct bus_dev_usb *one)
{
	return (n == devvm.told_n && devvm_stamp_same(one, &devvm.told));
}

/*
 * Whether the one device let in has the consent's adapter's ids: the
 * port may be on the switch.
 */
static bool
devvm_adapter_alone(void)
{
	struct bus_dev_usb	one;

	return (devvm_let_in(&devvm.usbs, &one) == 1 &&
	    devvm.up_vendor[0] != '\0' &&
	    strcmp(one.attr[BUS_DEV_VENDOR], devvm.up_vendor) == 0 &&
	    strcmp(one.attr[BUS_DEV_PRODUCT], devvm.up_product) == 0);
}

/*
 * The monitor answered for the devices as they are: each one granted and
 * not yet authorized its AUTH on, once an answer.
 */
static void
devvm_auth_due(void)
{
	struct bus_msg	out;
	size_t		i;

	for (i = 0; i < devvm.usbs.n && devvm.fd != -1; i++) {
		if (!devvm.usbs.granted[i] || devvm.usbs.d[i].authorized)
			continue;
		devvm_auth(&devvm.usbs.d[i], 1, &out);
		if (devvm_send(&out) != 0)
			devvm_close("its bus failed");
	}
}

static int
devvm_report_due(void *data)
{
	(void)data;
	devvm_report();
	return (0);
}

static void
devvm_report(void)
{
	struct bus_dev_usb	one;
	size_t			n;

	n = devvm_let_in(&devvm.usbs, &one);
	if (privsep_async_pending(devvm_report_done) ||
	    (devvm_told(n, &one) && devvm.link.mbps == devvm.told_mbps) ||
	    !devvm_paced(&devvm_report_pace, devvm_report_due))
		return;
	devvm.told_n = n;
	devvm.told = one;
	devvm.told_mbps = devvm.link.mbps;
	memset(&devvm_up, 0, sizeof(devvm_up));
	devvm_up.mode = HELPER_UPLINK_LET_IN;
	devvm_up.n = (uint32_t)(n > UINT32_MAX ? UINT32_MAX : n);
	devvm_up.dev = one;
	devvm_up.mbps = devvm.told_mbps;
	privsep_async_devvm_uplink(&devvm_up, NULL, devvm_report_done, NULL);
}

static void
devvm_report_done(int rc, const char *err, void *arg)
{
	struct helper_devvm_uplink	b;
	struct bus_dev_usb		one;
	bool				now;

	(void)arg;
	if (rc != 0) {
		warnx("dev.vm: its devices not told the monitor: %s; its "
		    "input dropped", err);
		devvm.told_n = SIZE_MAX;
		devvm_report();
		return;
	}
	/*
	 * The answer heard first, from a copy: a report may reuse devvm_up.
	 * The AUTHs then, for the devices it answered for, while the port
	 * is off the switch or its adapter is the one let in.
	 */
	b = devvm_up;
	now = devvm_told(devvm_let_in(&devvm.usbs, &one), &one);
	devvm_uplink_heard(&b);
	if (now && (!devvm.up_open || devvm_adapter_alone()))
		devvm_auth_due();
}

/* The monitor's answer: what it says of the uplink kept, and acted on. */
static void
devvm_uplink_heard(const struct helper_devvm_uplink *b)
{
	(void)strlcpy(devvm.up_vendor, b->consent ?
	    b->dev.attr[BUS_DEV_VENDOR] : "", sizeof(devvm.up_vendor));
	(void)strlcpy(devvm.up_product, b->consent ?
	    b->dev.attr[BUS_DEV_PRODUCT] : "", sizeof(devvm.up_product));
	devvm.up_open = b->open != 0;
	if (devvm.up_open && !devvm_adapter_alone())
		devvm.told_n = SIZE_MAX;
	devvm_report();
}

bool
devvm_uplink_consented(void)
{
	return (devvm.up_vendor[0] != '\0');
}

/*
 * The monitor asked of dev.vm's uplink (DEVVM_UPLINK GET), F5's and
 * F9's, one out at most; its answer kept (devvm_uplink_word), heard as
 * any (devvm_uplink_heard).  None: none kept, and what was heard last
 * stands.
 */
static struct helper_devvm_uplink	devvm_get;
static bool				devvm_get_ok;

static void
devvm_get_done(int rc, const char *err, void *arg)
{
	(void)err;
	(void)arg;
	devvm_get_ok = rc == 0;
	if (devvm_get_ok)
		devvm_uplink_heard(&devvm_get);
}

void
devvm_uplink_ask(void)
{
	if (privsep_async_pending(devvm_get_done))
		return;
	memset(&devvm_get, 0, sizeof(devvm_get));
	devvm_get.mode = HELPER_UPLINK_GET;
	privsep_async_devvm_uplink(&devvm_get, NULL, devvm_get_done, NULL);
}

const struct helper_devvm_uplink *
devvm_uplink_word(void)
{
	return (devvm_get_ok ? &devvm_get : NULL);
}

/*
 * F9's CONSENT or REVOKE (DEVVM_UPLINK) of dev, CONSENT's password pass:
 * its answer heard as any, then done's.  While it is out, the monitor may
 * open the gate before the answer says so: dev.vm's input is dropped.
 */
static struct helper_devvm_uplink	devvm_act;
static privsep_done_fn			devvm_act_said;

static void
devvm_act_done(int rc, const char *err, void *arg)
{
	if (rc == 0)
		devvm_uplink_heard(&devvm_act);
	devvm_act_said(rc, err, arg);
}

void
devvm_uplink_act(uint32_t mode, const struct bus_dev_usb *dev,
    const char *pass, privsep_done_fn done)
{
	memset(&devvm_act, 0, sizeof(devvm_act));
	devvm_act.mode = mode;
	devvm_act.dev = *dev;
	devvm_act_said = done;
	privsep_async_devvm_uplink(&devvm_act, pass, devvm_act_done, NULL);
}

/*
 * Whether dev.vm's input is dropped: none let in; the monitor not told
 * what is, or not answered, or a word to it out that may move the gate;
 * its port on the switch as it last said; or the one let in has the
 * consent's adapter's ids, so its port may be on the switch since.
 */
static bool
devvm_mute(void)
{
	struct bus_dev_usb	one;
	size_t			n;

	n = devvm_let_in(&devvm.usbs, &one);
	return (n == 0 || !devvm_told(n, &one) ||
	    privsep_async_pending(devvm_report_done) ||
	    privsep_async_pending(devvm_act_done) || devvm.up_open ||
	    devvm_adapter_alone());
}

/*
 * dev.vm's adapter (DEV_LINK) to the net VM (NET_DEVVM_LINK): its last
 * state, paced.  To a new net VM at its READY; zeros when dev.vm's bus
 * ends.  None to a net VM below BUS_MINOR_DEV_LINK.  devvm_link_send:
 * 0, or -1 when the send fails.
 */
static struct devvm_pace	devvm_link_pace;

static int
devvm_link_send(void)
{
	struct bus_msg	out;

	if (!trunk.relay.ready || trunk.conn.peer_minor < BUS_MINOR_DEV_LINK)
		return (0);
	memset(&out, 0, sizeof(out));
	out.hdr.type = BUS_MSG_NET_DEVVM_LINK;
	out.hdr.len = sizeof(out.u.dev_link);
	out.u.dev_link = devvm.link;
	return (bus_conn_send(&trunk.conn, &out));
}

static int
devvm_link_due(void *data)
{
	(void)data;
	devvm_link_tell();
	return (0);
}

static void
devvm_link_tell(void)
{
	if (devvm_paced(&devvm_link_pace, devvm_link_due) &&
	    devvm_link_send() != 0)
		trunk_close("dev.vm's link not sent");
}

/*
 * One message from dev.vm: its HELLO_ACK first, at BUS_MINOR_DEV or
 * more, then its devices' (devvm_take).  Anything else ends its bus.
 * With allow_hotplug=1 a device that comes is let in, as the dom0's
 * are: granted at its arrival (devvm_set); with 0 the monitor asked if
 * it is kept (devvm_check).  What changed is said,
 * DEVVM_SAID lines a bus: a dev.vm that churns does not fill the log.
 */
static int
devvm_msg(void *arg, struct bus_msg *msg)
{
	char		line[96];
	int		rv;

	(void)arg;
	if (!devvm.ready) {
		if (msg->hdr.type != BUS_MSG_HELLO_ACK ||
		    bus_conn_hello_take(&devvm.conn, msg) != 0 ||
		    devvm.conn.peer_minor < BUS_MINOR_DEV)
			return (-1);
		devvm.ready = true;
		wlr_keyboard_init(&devvm.kb, &devvm_kb_impl, "dev.vm");
		wlr_pointer_init(&devvm.ptr, &devvm_ptr_impl, "dev.vm");
		memset(&devvm.mo, 0, sizeof(devvm.mo));
		input_program_add(&devvm.kb, &devvm.ptr);
		return (0);
	}
	/*
	 * Its input only while a device of it is authorized, one F7 or a
	 * kept stamp let in (or allow_hotplug=1): with none, it has no
	 * input device the dom0 let bind, whatever it says.  Never while
	 * its one device is the uplink's adapter (devvm_mute).
	 */
	if (msg->hdr.type == BUS_MSG_DEV_INPUT) {
		if (devvm_mute())
			return (bus_msg_validate_dev_input(
			    &msg->u.dev_input) == 0 ? 0 : -1);
		if (!devvm.heard)
			warnx("dev.vm: its first input, a program's");
		devvm.heard = true;
		return (devvm_input(msg, &devvm.mo, &devvm_input_ops, NULL));
	}
	/* Its adapter: kept, to the net VM, its speed to the monitor. */
	if (msg->hdr.type == BUS_MSG_DEV_LINK) {
		if (bus_msg_validate_dev_link(&msg->u.dev_link) != 0)
			return (-1);
		devvm.link = msg->u.dev_link;
		devvm_link_tell();
		devvm_report();
		return (0);
	}
	if ((rv = devvm_take(&devvm.usbs, msg, line, sizeof(line))) < 0)
		return (-1);
	if (line[0] != '\0' && devvm.said <= DEVVM_SAID) {
		if (devvm.said++ < DEVVM_SAID)
			warnx("dev.vm: %s", line);
		else
			warnx("dev.vm: %d lines of its devices said; no "
			    "more", DEVVM_SAID);
	}
	if (rv == 2 && allow_hotplug && !msg->u.dev_usb.authorized &&
	    devvm_set(&msg->u.dev_usb, 1) != 0)
		return (-1);
	if (rv == 2)
		devvm_check();
	if (rv > 0)
		devvm_report();
	return (0);
}

static int
devvm_readable(int fd, uint32_t mask, void *data)
{
	int	rv;

	(void)fd;
	(void)data;
	if ((mask & WL_EVENT_WRITABLE) != 0 && devvm_send(NULL) != 0) {
		devvm_close("its bus failed");
		return (0);
	}
	rv = bus_burst(&devvm.conn, devvm_msg, NULL);
	if (rv == -1)
		devvm_close("sent what is not dev.vm's, or went");
	else if (rv == 1 && (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
		devvm_close(gone_why(mask));
	return (0);
}

/* The monitor's DEVVM: dev.vm's bus, its HELLO sent as the trunk's is. */
static void
devvm_open(int fd)
{
	const char	*why;

	devvm_close("given another bus");
	devvm.fd = fd;
	devvm.mask = WL_EVENT_READABLE;
	if ((why = vm_bus_open(&devvm.conn, fd, devvm_readable,
	    &devvm.source)) != NULL)
		devvm_close(why);
}

/*
 * The sync channel: at most MON_SYNC_BURST records a wakeup, as the
 * monitor reads it.  A dead end is raised to the guru first, whatever
 * the trunk's generation, and drawn once for the burst.  TRUNK opens the
 * trunk's bus; ADD and DEL go on it as NET_PORT_ADD and NET_PORT_DEL,
 * composing nothing; a record not the monitor's to send is dropped, its
 * descriptor closed.  A failed read but EAGAIN and EPROTO is the channel
 * ended, as the monitor takes its own: said, with why, and our end
 * closed, so a monitor still alive reads its EOF and closes its end
 * (monitor_chan_drain); a monitor gone ends the compositor by the helper
 * wire's watchdog.
 */
static int
mon_sync_readable(int fd, uint32_t mask, void *data)
{
	struct mon_sync_rec	 r;
	struct bus_msg		 out;
	int			 i, pfd, refused = 0, dead = 0;

	(void)mask;
	(void)data;
	for (i = 0; i < MON_SYNC_BURST; i++) {
		if (net_rec_recv(fd, &r, sizeof(r), &pfd) != 0) {
			if (errno == EPROTO) {
				refused++;
				continue;
			}
			if (errno != EAGAIN) {
				warn("sync channel: ended");
				wl_event_source_remove(mon_sync_source);
				mon_sync_source = NULL;
				(void)close(privsep_sync_fd);
				privsep_sync_fd = -1;
			}
			break;
		}
		if (!mon_sync_comp_valid(&r, pfd)) {
			refused++;
			if (pfd != -1)
				(void)close(pfd);
			continue;
		}
		if (r.op == MON_SYNC_DEADEND) {
			guru_raise((uint32_t)r.tag, ALERT_OBJ_NONE, NULL, 1);
			dead = 1;
			continue;
		}
		if (r.op == MON_SYNC_MARK) {
			struct world_mark	m;

			(void)world_mark_unpack(r.tag, &m);	/* valid */
			dom0_lock_mark(&m);
			continue;
		}
		if (r.op == MON_SYNC_TRUNK) {
			trunk_open(r.gen, pfd);
			continue;
		}
		if (r.op == MON_SYNC_DEVVM) {
			devvm_open(pfd);
			continue;
		}
		if (r.op == MON_SYNC_SCREEN) {
			screen_end(r.gen, r.tag, pfd);
			continue;
		}
		if (trunk.fd != -1 &&
		    net_relay_from_mon(&trunk.relay, &r, &out) == 1 &&
		    bus_conn_send(&trunk.conn, &out) != 0)
			trunk_close("a port could not be sent");
	}
	if (refused > 0)
		warnx("sync channel: %d records refused", refused);
	if (dead)
		guru_refresh();
	return (0);
}

static struct wl_event_source	*mon_async_source;
static struct mon_async		 mon_async_end = { .fd = -1 };

/*
 * The async channel (mon_async.h): at most a burst a wakeup, each alert
 * taken raised to the guru (wl_guru.c), which says it, and drawn once
 * for the burst.  The read refuses, and says, what it does not take; the
 * monitor's end gone, it closes ours, and the source goes: nothing else rides
 * on it.
 */
static int
mon_async_readable(int fd, uint32_t mask, void *data)
{
	struct mon_async_rec	out[MON_ASYNC_BURST];
	struct timespec		now;
	size_t			n, i;
	int			ended;

	(void)fd;
	(void)mask;
	(void)data;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	n = mon_async_read(&mon_async_end, out, MON_ASYNC_BURST,
	    (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000,
	    &ended);
	for (i = 0; i < n; i++)
		guru_raise(out[i].code, out[i].object,
		    strcmp(out[i].name, MON_ASYNC_NAME_NONE) == 0 ? NULL :
		    out[i].name, out[i].count);
	if (n > 0)
		guru_refresh();
	if (ended) {
		wl_event_source_remove(mon_async_source);
		mon_async_source = NULL;
	}
	return (0);
}

/* --- input forwarding ---------------------------------------------------- */

/*
 * Ship the active xkb keymap to the session when it changed.  The text
 * travels in-band as the KEYMAP message payload (wayland-style: size
 * includes the NUL), not as a descriptor, so a VM guest whose bus is a
 * plain byte stream gets it too.  The session applies it to its
 * virtual keyboard so forwarded keycodes resolve to the same keysyms
 * the host would produce — without this, a virtual keyboard's
 * synthetic map or a non-us layout delivers wrong keys to session
 * clients.  wlroots caches the text in kb->keymap_string, so nothing
 * is allocated or freed here.
 */
void
bus_session_send_keymap(struct bus_session *bs, struct wlr_keyboard *kb)
{
	if (bs == NULL || kb == NULL || kb->keymap == NULL)
		return;
	if (kb->keymap == bs->sent_keymap)
		return;
	if (kb->keymap_string == NULL || kb->keymap_size == 0 ||
	    kb->keymap_size > BUS_KEYMAP_MAX)
		return;

	/* Not past what waits in the queue: sent when it drains. */
	if (bus_conn_queued(&bs->conn) > 0) {
		bs->keymap_owed = true;
		bus_session_watch_out(bs);
		return;
	}
	if (bus_conn_send_keymap(&bs->conn, kb->keymap_string,
	    kb->keymap_size) != 0) {
		warnx("session %s: send_keymap failed", bs->name);
		return;
	}
	/*
	 * Hold a ref for the identity compare above: without it a
	 * freed keymap's address can be recycled for a different map
	 * and the compare would silently skip the resend.
	 */
	if (bs->sent_keymap != NULL)
		xkb_keymap_unref(bs->sent_keymap);
	bs->sent_keymap = xkb_keymap_ref(kb->keymap);
}

/*
 * The session the user gave the last press or key, NULL for none or
 * the host's: only it can hear of a press outside its menu.
 */
static struct bus_session	*input_bs;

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
	if (state == WL_KEYBOARD_KEY_STATE_PRESSED)
		input_bs = bs;

	wlr_log(WLR_DEBUG, "bus tx KEY session=%s surface=%llu "
	    "keycode=%u state=%s mods=0x%x",
	    bs->name, (unsigned long long)surface_id, keycode,
	    (state == WL_KEYBOARD_KEY_STATE_PRESSED) ? "press" : "release",
	    mods);

	rv = bus_session_out(bs, &msg, -1);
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
	if (button != 0 && surface_id != 0 &&
	    state == WL_POINTER_BUTTON_STATE_PRESSED)
		input_bs = bs;

	wlr_log(WLR_DEBUG, "bus tx POINTER session=%s surface=%llu "
	    "pos=%.1f,%.1f btn=%u state=%s",
	    bs->name, (unsigned long long)surface_id, x, y, button,
	    (state == WL_POINTER_BUTTON_STATE_PRESSED) ? "press" : "release");

	rv = bus_session_out(bs, &msg, -1);
	if (rv != 0)
		warnx("session %s: send_pointer failed", bs->name);
	return (rv);
}

/*
 * A press on a window of target, NULL for none of a session's.  The
 * session the user gave the last press or key, if another and if it
 * said a menu open (MENU), hears a press on surface 0, none of its
 * windows, and closes the menu (bus_msg.h); once for each MENU open.
 * No other session hears of it: one that says a menu open with no
 * input of the user's learns nothing of presses elsewhere.  Only at
 * BUS_MINOR_MENU or more: below it, scrotwmd took any POINTER as one on
 * the window with the keys.  No button, place or time of the press
 * goes with it.
 */
void
bus_session_press_outside(struct bus_session *target)
{
	struct bus_session	*bs;

	bs = input_bs;
	input_bs = NULL;	/* the press is target's input now */
	if (bs == NULL || bs == target || !bs->menu_open ||
	    bs->conn.peer_minor < BUS_MINOR_MENU)
		return;
	bs->menu_open = false;
	if (bus_session_send_pointer(bs, 0, 0.0, 0.0, BTN_LEFT,
	    WL_POINTER_BUTTON_STATE_PRESSED) == 0)
		warnx("session %s: told of a press outside its menu",
		    bs->name);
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

	/*
	 * Said, not logged at DEBUG: this is the moment a session gains
	 * the seat, which is the one thing a session must not be able to
	 * take unasked.  A rule about it that nothing outside can observe
	 * is a rule nothing can hold.
	 */
	warnx("session %s: surface %llu has the seat", bs->name,
	    (unsigned long long)surface_id);

	rv = bus_session_out(bs, &msg, -1);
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

	/*
	 * Said for the same reason the enter is: the two are one fact,
	 * and a seat that can be seen arriving and not leaving is a seat
	 * nothing outside can hold anyone to.
	 */
	warnx("session %s: surface %llu gave up the seat", bs->name,
	    (unsigned long long)surface_id);

	rv = bus_session_out(bs, &msg, -1);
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

	wlr_log(WLR_DEBUG, "bus tx SCROLL session=%s surface=%llu "
	    "orient=%llu delta=%llu discrete=%llu",
	    bs->name, (unsigned long long)surface_id,
	    (unsigned long long)orientation,
	    (unsigned long long)delta,
	    (unsigned long long)delta_discrete);

	rv = bus_session_out(bs, &msg, -1);
	if (rv != 0)
		warnx("session %s: send_scroll failed", bs->name);
	return (rv);
}

int
bus_session_send_close(struct bus_session *bs, uint64_t surface_id)
{
	struct bus_msg	msg;
	int		rv;

	if (bs == NULL)
		return (-1);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CLOSE;
	msg.hdr.len = sizeof(msg.u.surface_close);
	msg.u.surface_close.surface_id = surface_id;

	wlr_log(WLR_INFO, "bus tx SURFACE_CLOSE session=%s surface=%llu",
	    bs->name, (unsigned long long)surface_id);

	rv = bus_session_out(bs, &msg, -1);
	if (rv != 0)
		warnx("session %s: send_close failed", bs->name);
	return (rv);
}

/* --- spawn routing ------------------------------------------------------- */

/*
 * A bus surface may only land on a workspace its own session owns.  A
 * workspace no workspace_session names belongs to session_default (which
 * the config must set), so its owner is ws_spawn_session's answer: the
 * one rule for where a spawn goes and where its surface may land.
 */
bool
ws_accepts_session(struct swm_workspace *ws, struct bus_session *bs)
{
	struct swm_session	*es;

	if (ws == NULL || (es = ws_spawn_session(ws)) == NULL)
		return (false);
	/*
	 * A native window (no bus session) belongs on the host: a
	 * workspace whose session is host.  Not "wherever no daemon
	 * runs" -- a vault whose daemon died, or a typo'd name, still owns
	 * its workspace, and a host window parked there would read as the
	 * vault's.
	 */
	if (bs == NULL)
		return (es->host != 0);
	return (bus_session_home(bs, es->name));
}

/*
 * Does this workspace run this session?  The config names a session
 * on a workspace — workspace_session[N] = name, or session_default for
 * every workspace it names no session for — so the workspace is what
 * holds the pointer, and more than one may hold the same one.  A
 * session is not "on" a workspace and does not have one.
 */
static bool
ws_runs_session(struct swm_workspace *ws, struct bus_session *bs)
{
	struct swm_session	*es;

	return (ws != NULL && (es = ws_spawn_session(ws)) != NULL &&
	    bus_session_home(bs, es->name));
}

/*
 * A workspace that runs this session, for a surface to land on: the
 * focused one if it runs the session, else the first that does and is
 * on screen, else the first that does.  The focus is the pointer's: a
 * program started on one monitor while the pointer went to the other
 * comes up where the session is shown, not on a workspace no monitor
 * shows.  NULL when no workspace names it.  One of possibly several —
 * which is what a surface needs, and not what anything asking where a
 * session lives should be built on, because that question has no
 * single answer.
 */
static struct swm_workspace *
ws_running_session(struct swm_screen *s, struct bus_session *bs)
{
	struct swm_region	*pr;
	struct swm_workspace	*cand, *first = NULL;
	int			 wi;

	pr = s->r_focus;
	if (pr != NULL && ws_runs_session(pr->ws, bs))
		return (pr->ws);
	for (wi = 0; wi < workspace_limit; wi++) {
		cand = get_workspace(s, wi);
		if (!ws_runs_session(cand, bs))
			continue;
		if (cand->r != NULL)
			return (cand);
		if (first == NULL)
			first = cand;
	}
	return (first);
}

/*
 * Is the configured session name bs's home: bs itself, or the session
 * that started it, for a disposable.
 */
static bool
bus_session_home(struct bus_session *bs, const char *name)
{
	if (bs->owner[0] != '\0')
		return (strcmp(bs->owner, name) == 0);
	return (bus_session_for_name(name) == bs);
}

/*
 * Bus session by session name, or NULL when no daemon runs under
 * that name.  Bus sessions are created from swm_session entries at
 * launch, so the names match by construction.
 */
struct bus_session *
bus_session_for_name(const char *name)
{
	struct bus_session	*bs;

	wl_list_for_each(bs, &bus_sessions, link)
		if (strcmp(bs->name, name) == 0)
			return (bs);
	return (NULL);
}

/*
 * End the named session, as its own hang-up would (bus_session_gone):
 * the dom0's F2 panel.  0, or -1 when no such session runs.
 */
int
session_bus_end(const char *name)
{
	struct bus_session	*bs;

	/* One already ending (its source gone, its destroy queued): not twice. */
	if ((bs = bus_session_for_name(name)) == NULL || bs->bus_source == NULL)
		return (-1);
	return (bus_session_gone(bs, "ended from the F2 panel"));
}

/*
 * Whether the screen VM draws the sessions' buffers changed (wl_screen.c,
 * screen_draws): every session is offered again, modifiers while it
 * does, n 0 -- copy mode, every buffer freed -- while it does not.
 * A VM whose vmm-gfx ended keeps its shown buffer only while the screen
 * draws it.
 */
void
session_bus_offer_changed(void)
{
	struct bus_session	*bs;

	buf_offer.valid = 0;
	wl_list_for_each(bs, &bus_sessions, link) {
		if (bs->gfx_ended)
			bs->epoch_owed = true;
		bus_session_send_buf_formats(bs);
	}
}

int
bus_session_is_vm(const struct bus_session *bs)
{
	return (bs->cfg.kind == SESSION_KIND_VM);
}

const char *
bus_session_name(const struct bus_session *bs)
{
	return (bs->name);
}

static void
bus_session_drop_idle(void *data)
{
	struct bus_session	*bs = data;

	bs->drop_idle = NULL;
	if (bs->bus_source != NULL)
		(void)bus_session_gone(bs, bs->drop_why);
}

void
bus_session_drop(struct bus_session *bs, const char *why)
{
	if (bs->drop_idle != NULL)
		return;
	bs->drop_why = why;
	bs->drop_idle = wl_event_loop_add_idle(
	    wl_display_get_event_loop(session_dpy), bus_session_drop_idle, bs);
	if (bs->drop_idle == NULL)
		warnx("session %s: not dropped: %s", bs->name, why);
}

const char *
bus_session_owner(const struct bus_session *bs)
{
	return (bs->owner[0] != '\0' ? bs->owner : NULL);
}

uint64_t
bus_session_minor(const struct bus_session *bs)
{
	return (bs->conn.peer_minor);
}

/* The session whose window a scene buffer is, by name; NULL, none. */
const char *
screen_node_session(struct wlr_scene_buffer *sb)
{
	struct wl_win	*ww;

	if (sb->node.parent == NULL ||
	    (ww = sb->node.parent->node.data) == NULL ||
	    ww->bus_scene_buf != sb || ww->bus_session == NULL)
		return (NULL);
	return (ww->bus_session->name);
}

int
bus_session_send_spawn(struct bus_session *bs, const char *cmd, int ws_idx)
{
	struct bus_msg	msg;
	size_t		len;
	int		rv;

	if (bs == NULL || cmd == NULL)
		return (-1);

	len = strlen(cmd) + 1;
	if (len > BUS_SPAWN_CMD_MAX) {
		warnx("session %s: spawn command too long (%zu > %d)",
		    bs->name, len, BUS_SPAWN_CMD_MAX);
		return (-1);
	}

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	if (ws_idx >= 0)
		msg.u.spawn.ws = (uint64_t)ws_idx + 1;
	memcpy(msg.u.spawn.cmd, cmd, len);

	wlr_log(WLR_INFO, "bus tx SPAWN session=%s cmd='%s'",
	    bs->name, cmd);

	/*
	 * A session still starting -- a guest booting -- takes it when it
	 * is up (bus_session_ready), in the order asked; the key was
	 * pressed, so the window is owed.  Past the room, said and refused.
	 */
	if (!bs->ready) {
		if (ans_owed_hold(&bs->owed, cmd, ws_idx) != 0) {
			warnx("session %s: starting, %u spawns waiting; one "
			    "more refused", bs->name, bs->owed.n);
			return (-1);
		}
		warnx("session %s: starting; the spawn waits for it",
		    bs->name);
		return (0);
	}

	rv = bus_session_out(bs, &msg, -1);
	if (rv != 0)
		warnx("session %s: send_spawn failed", bs->name);
	return (rv);
}

/*
 * BUF_FORMATS, a new epoch, when its answer changed: the screen's
 * extent, the render node, and the modifiers dom0 offers this session
 * (n 0: it copies); a new epoch with the same answer when one is owed
 * (a VM's EXPORT timed out).  To a session of minor 5 or more; modifiers
 * only to minor 6 (BUS_MINOR_GPU_FRAME), to a VM only while it has a
 * frame channel (its bus carries no fd: its vmm-gfx gives each buffer),
 * and never after three refusals.  A VM is told render node 0: the guest
 * has no node of dom0's, its device stands for dom0's GPU.  The
 * epoch's buffers go as the state table says (wl_fbuf.h): with n 0 all
 * of them, else all but the shown; a VM whose vmm-gfx ended keeps its
 * shown one too, while the screen VM draws it.  To a session dom0 gives
 * to (minor 7), no modifiers when it keeps too many of them
 * (bus_buf_capped) or the epoch before could not be made (buf_nomem);
 * the buffers owed of the old epoch are owed no more.
 */
static void
bus_session_send_buf_formats(struct bus_session *bs)
{
	struct bus_msg		 msg;
	struct fbuf_epoch	 ep;
	uint64_t		 w, h, i, rdev = 0;

	/* Owed again below if it still has no room. */
	bs->formats_owed = false;
	if (bs->conn.peer_minor < BUS_MINOR_GPU_BUF ||
	    bus_screen_extent(&w, &h) != 0)
		return;
	memset(&ep, 0, sizeof(ep));
	ep.width = w;
	ep.height = h;
	if (bs->conn.peer_minor >= BUS_MINOR_GPU_FRAME &&
	    (!bus_session_is_vm(bs) || bs->fchan.fd >= 0) &&
	    bs->buf_refused < BUS_BUF_REFUSALS && !bs->buf_nomem) {
		bus_buf_offer(w, h);
		rdev = bus_session_is_vm(bs) ? 0 : buf_offer.rdev;
		ep.n = buf_offer.ep.n;
		memcpy(ep.l, buf_offer.ep.l, sizeof(ep.l));
	}
	if (!bs->epoch_owed && bs->buf_ep.epoch != 0 &&
	    bs->buf_ep.width == w && bs->buf_ep.height == h &&
	    bs->buf_rdev == rdev && bs->buf_ep.n == ep.n &&
	    memcmp(bs->buf_ep.l, ep.l, sizeof(ep.l)) == 0)
		return;
	/* Demoted: the refusal sent the epoch with no modifiers. */
	if (ep.n > 0 && bus_buf_gives(bs) && bus_buf_capped(bs) != 0)
		return;
	/* Not dropped as the queue drops: sent when it has room. */
	if (!bus_conn_room(&bs->conn, sizeof(struct bus_buf_formats))) {
		bs->formats_owed = true;
		bus_session_watch_out(bs);
		return;
	}
	if ((bs->buf_ep.n > 0) != (ep.n > 0))
		warnx("session %s: its frames %s", bs->name, ep.n > 0 ?
		    "may come as dma-bufs" : "are copied");
	ep.epoch = bs->buf_ep.epoch + 1;
	bs->buf_ep = ep;
	bs->buf_rdev = rdev;
	bs->epoch_owed = false;
	bs->gives_owed = 0;
	bs->buf_nomem = false;
	fbuf_epoch(&bs->fbuf, ep.epoch, ep.n > 0 || (bs->gfx_ended &&
	    screen_draws()) ? 1 : 0);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_FORMATS;
	msg.hdr.len = sizeof(msg.u.buf_formats);
	msg.u.buf_formats.epoch = ep.epoch;
	msg.u.buf_formats.width = w;
	msg.u.buf_formats.height = h;
	msg.u.buf_formats.rdev = rdev;
	msg.u.buf_formats.format = BUS_BUF_XRGB8888;
	msg.u.buf_formats.n = ep.n;
	for (i = 0; i < ep.n; i++)
		msg.u.buf_formats.modifier[i] = ep.l[i].modifier;
	(void)bus_session_out(bs, &msg, -1);
}

/*
 * The releases owed, one BUF_RELEASE, when the queue has room for it:
 * else they wait in the owed set (at most four) for the queue to drain.
 * One whose buffer something still holds (a plane) waits for its
 * release event (bus_fb_released).
 */
static void
bus_session_releases(struct bus_session *bs)
{
	struct bus_msg	msg;

	if (fbuf_owed_ready(&bs->fbuf) == 0)
		return;
	if (!bus_conn_room(&bs->conn, sizeof(struct bus_buf_release))) {
		bus_session_watch_out(bs);
		return;
	}
	(void)fbuf_release_msg(&bs->fbuf, &msg);
	(void)bus_session_out(bs, &msg, -1);
}

/*
 * Tell one session the compositor's screen size — the extent covering
 * every region — so its headless output advertises the real screen
 * instead of a built-in default.  Clients cache wl_output metrics at
 * connect time (Firefox lays out for the first screen it sees), so
 * this must arrive before any client connects, and again whenever
 * outputs change.
 */
static void
bus_session_send_output_size(struct bus_session *bs)
{
	struct bus_msg		 msg;
	uint64_t		 w, h;

	if (bus_screen_extent(&w, &h) != 0)
		return;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
	msg.hdr.len = sizeof(msg.u.output_size);
	msg.u.output_size.width = w;
	msg.u.output_size.height = h;
	if (bus_session_out(bs, &msg, -1) != 0)
		warnx("session %s: send_output_size failed", bs->name);
}

/*
 * Broadcast the current screen size to every session; called from
 * the output-configuration paths in main.c.
 */
void
session_bus_output_size_changed(void)
{
	struct bus_session	*bs;

	wl_list_for_each(bs, &bus_sessions, link) {
		bus_session_send_output_size(bs);
		bus_session_send_buf_formats(bs);
	}
}

/*
 * Whether the session's PRIMARY and CLIPBOARD are one
 * (wayland_clipboard_sync): sent at launch and after a reload, to a
 * session whose bus has CLIP_SYNC.  An older one keeps its own, one.
 */
static void
bus_session_send_clip_sync(struct bus_session *bs)
{
	struct bus_msg	msg;

	if (bs->conn.peer_minor < BUS_MINOR_CLIP_SYNC)
		return;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CLIP_SYNC;
	msg.hdr.len = sizeof(msg.u.clip_sync);
	msg.u.clip_sync.on = wayland_clipboard_sync != 0;
	if (bus_session_out(bs, &msg, -1) != 0)
		warnx("session %s: send_clip_sync failed", bs->name);
}

void
session_bus_clip_sync_changed(void)
{
	struct bus_session	*bs;

	wl_list_for_each(bs, &bus_sessions, link)
		bus_session_send_clip_sync(bs);
}

/* --- session lifecycle --------------------------------------------------- */

/*
 * A session's end told its driver: in the loop the monitor's DESTROY is
 * never waited on (privsep_async_destroy, which may take its whole
 * grace); out of it, at the end, the driver's own, waited on.
 */
static void
bus_driver_destroy(const struct session_driver *drv, pid_t pid,
    const char *name, int ms)
{
	if (strcmp(drv->name, "privsep") == 0 && privsep_sync_refused) {
		privsep_async_destroy(name, ms);
		return;
	}
	if (drv->destroy(pid, name, ms) != 0)
		warnx("session %s: destroy failed", name);
}

static void
bus_session_send_shutdown(struct bus_session *bs)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_session_out(bs, &msg, -1);
}

static void
bus_session_destroy(struct bus_session *bs)
{
	warnx("session %s: destroying", bs->name);
	press_session_gone(bs);
	if (input_bs == bs)
		input_bs = NULL;

	/* Its jobs end lost: their output is all it sent.  A file too. */
	ctl_session_gone(bs);
	open_session_gone(bs);

	/* Destroy all surfaces belonging to this session. */
	bus_session_destroy_surfaces(bs);

	/* Remove bus fd from event loop. */
	if (bs->bus_source != NULL) {
		wl_event_source_remove(bs->bus_source);
		bs->bus_source = NULL;
	}
	if (bs->hello_timer != NULL) {
		wl_event_source_remove(bs->hello_timer);
		bs->hello_timer = NULL;
	}
	bus_session_timers_free(bs);

	bus_session_send_shutdown(bs);
	(void)bus_conn_flush(&bs->conn);	/* once, never waiting */

	/*
	 * Kill the session process.  pid -1 means the SIGCHLD sweep
	 * already reaped it; the driver still runs for the name-keyed
	 * cleanup (the cgroup), it just has nothing left to signal.  A
	 * session that never came up was told nothing and has nothing to
	 * save: no grace for its own end, which would not come.
	 */
	if (bs->driver != NULL)
		bus_driver_destroy(bs->driver, bs->pid, bs->name,
		    bs->ready ? destroy_ms : BUS_HURRY_TIMEOUT_MS);

	/* Its frame channel, then its buffers; the scene may keep one. */
	bus_fchan_close(bs);
	fbuf_gone(&bs->fbuf);
	if (bs->drop_idle != NULL) {
		wl_event_source_remove(bs->drop_idle);
		bs->drop_idle = NULL;
	}
	if (bs->releases_idle != NULL) {
		wl_event_source_remove(bs->releases_idle);
		bs->releases_idle = NULL;
	}
	if (bs->buf_late != NULL) {
		wl_event_source_remove(bs->buf_late);
		bs->buf_late = NULL;
	}
	if (bs->shm_base != NULL && bs->shm_base != MAP_FAILED)
		munmap(bs->shm_base, bs->shm_size);
	if (bs->shm_fd >= 0)
		close(bs->shm_fd);
	if (bs->bus_fd >= 0)
		close(bs->bus_fd);

	/* Whatever the connection captured and no handler took. */
	bus_conn_close(&bs->conn);

	if (bs->sent_keymap != NULL)
		xkb_keymap_unref(bs->sent_keymap);

	wl_list_remove(&bs->link);
	session_count--;
	free(bs);
}

/* A spawn held for a start, sent now it is up. */
static void
bus_session_owed_run(void *arg, const char *cmd, int ws)
{
	(void)bus_session_send_spawn(arg, cmd, ws);
}

/* The spawns held for a start that never came up: dropped, said; 1 some. */
static int
bus_session_owed_drop(struct bus_session *bs)
{
	unsigned	n = ans_owed_drop(&bs->owed);

	if (n > 0)
		warnx("session %s: %u spawn(s) waited for it; dropped",
		    bs->name, n);
	return (n > 0);
}

/*
 * A start that failed: the daemon gone, its stream not the bus, or the
 * deadline past.  Said with what it owed, raised, and the session torn
 * down as a dead one is (bus_session_gone): it has no surfaces yet, and
 * the destroy's TERM ends a guest still booting.
 */
static int
bus_session_start_failed(struct bus_session *bs, const char *why)
{
	bus_session_owed_drop(bs);
	guru_raise(ALERT_START_FAILED, ALERT_OBJ_NONE, bs->name, 1);
	guru_refresh();
	return (bus_session_gone(bs, why));
}

static int
bus_session_hello_timeout(void *data)
{
	struct bus_session	*bs = data;
	char			 why[64];

	(void)snprintf(why, sizeof(why), "no handshake in %d s",
	    BUS_HANDSHAKE_TIMEOUT_S);
	return (bus_session_start_failed(bs, why));
}

/*
 * The handshake came: the session is up.  The screen's size, the
 * buffers dom0 offers and the keymap go first, as before any SPAWN they
 * must, then the spawns that waited, in the order asked.
 */
static void
bus_session_ready(struct bus_session *bs)
{
	struct wl_event_loop	*event_loop;

	warnx("session %s: handshake ok (peer v%llu.%llu)", bs->name,
	    (unsigned long long)bs->conn.peer_major,
	    (unsigned long long)bs->conn.peer_minor);

	wl_event_source_remove(bs->hello_timer);
	bs->hello_timer = NULL;
	/*
	 * The frame channel's source and the export's timer, or no channel:
	 * a pause with no timer to end it would stop the bus for good.
	 */
	event_loop = wl_display_get_event_loop(session_dpy);
	if (bs->fchan.fd >= 0) {
		bs->fchan_source = wl_event_loop_add_fd(event_loop,
		    bs->fchan.fd, WL_EVENT_READABLE, bus_fchan_readable, bs);
		bs->fchan_timer = wl_event_loop_add_timer(event_loop,
		    bus_fchan_timeout, bs);
		if (bs->fchan_source == NULL || bs->fchan_timer == NULL) {
			warnx("session %s: its frame channel not watched; its "
			    "frames are copied", bs->name);
			bus_fchan_close(bs);
		}
	}
	bs->ready = true;
	/* A session below SPAWN_DONE says no program's end: its windows' do. */
	bs->prog_over = bs->conn.peer_minor < BUS_MINOR_SPAWN_DONE;

	/*
	 * Real screen size and current keymap, before any SPAWN can
	 * put a client on the session's display.
	 */
	bus_session_send_output_size(bs);
	bus_session_send_buf_formats(bs);
	bus_session_send_keymap(bs, wlr_seat_get_keyboard(seat));
	bus_session_send_clip_sync(bs);

	warnx("session %s: launched (pid %d, bus fd %d)",
	    bs->name, (int)bs->pid, bs->bus_fd);
	(void)ans_owed_take(&bs->owed, bus_session_owed_run, bs);
	/* The jobs that waited for it (wl_ctl.c), a file (wl_open.c). */
	ctl_session_drain(bs);
	open_session_drain(bs);
}

/*
 * A starting session's socket is readable, or gone: the bus reader's
 * first job, until the handshake.  A VM opens with a prologue: the VMM
 * hands over the pixel window before the guest exists, because the
 * descriptor is the VMM's and the guest only ever knew an address.  It
 * has to come off the socket with a bare recvmsg, ahead of any bus
 * connection -- the bus validates sequence numbers strictly, and a
 * message from the VMM inside the guest's stream would desync the
 * guest's first reply and fail the handshake.  The VMM sends it in one
 * sendmsg, so it is whole once the socket is readable.  The VMM refuses
 * to boot a guest without a window, so no prologue means a broken VMM,
 * and the start fails closed.  Then the HELLO_ACK, the guest's own first
 * word, gathered across wakeups as any message is: the session is up.
 */
static int
bus_session_hello(struct bus_session *bs, uint32_t mask)
{
	struct bus_msg	msg;
	int		rv;

	if (!(mask & WL_EVENT_READABLE))
		return (bus_session_start_failed(bs, gone_why(mask)));
	if (bs->fb_owed) {
		if ((rv = bus_session_take_fb(bs)) == -1)
			return (bus_session_start_failed(bs,
			    "no pixel window from the VMM"));
		if (rv == 0)
			bs->fb_owed = false;
		return (0);	/* the ACK wakes the loop again */
	}
	if ((rv = bus_conn_recv_nb(&bs->conn, &msg)) == 1 &&
	    !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
		return (0);
	if (rv != 0 || bus_conn_hello_take(&bs->conn, &msg) != 0)
		return (bus_session_start_failed(bs,
		    (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) ?
		    gone_why(mask) : "bus handshake failed"));
	bus_session_ready(bs);
	return (0);
}

/*
 * A session its driver started (bs->pid, cfg's bus end and frame
 * channel): its bus watched, HELLO sent, on bus_sessions.  0, or -1 with
 * what it opened closed, the session not yet ended (its caller's).
 */
static int
bus_session_up(struct bus_session *bs)
{
	struct wl_event_loop	*event_loop;

	/*
	 * A VM's frame channel to its vmm-gfx, in the CREATE answer of a
	 * VM on a 3D path alone (driver_privsep.c).
	 */
	if (bs->cfg.gfx_frame > 0) {
		fchan_init(&bs->fchan, bs->cfg.gfx_frame);
		bs->cfg.gfx_frame = 0;
	}

	bs->bus_fd = bs->driver->get_bus_fd(&bs->cfg);
	if (bs->bus_fd < 0) {
		warnx("session %s: get_bus_fd failed", bs->name);
		goto fail;
	}

	/*
	 * The ACK is not read here: a VM's comes when its guest has
	 * booted, and a wait parks the compositor.  The reader takes it
	 * when it comes (bus_session_hello); hello_timer is the deadline.
	 */
	bs->fb_owed = bs->vm;
	bus_conn_init(&bs->conn, bs->bus_fd, BUS_ROLE_COMPOSITOR);
	if (bus_conn_set_nonblock(&bs->conn) != 0) {
		warnx("session %s: set_nonblock failed", bs->name);
		goto fail;
	}
	if (bus_conn_hello_send(&bs->conn) != 0) {
		warnx("session %s: HELLO not sent", bs->name);
		goto fail;
	}

	event_loop = wl_display_get_event_loop(session_dpy);
	bs->bus_mask = WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR;
	bs->bus_source = wl_event_loop_add_fd(event_loop, bs->bus_fd,
	    bs->bus_mask, bus_session_readable, bs);
	bs->hello_timer = wl_event_loop_add_timer(event_loop,
	    bus_session_hello_timeout, bs);
	if (bs->bus_source == NULL || bs->hello_timer == NULL ||
	    wl_event_source_timer_update(bs->hello_timer,
	    BUS_HANDSHAKE_TIMEOUT_S * 1000) != 0) {
		warnx("session %s: its start not watched", bs->name);
		goto fail;
	}

	/*
	 * Append: iteration order is launch (config) order, so the
	 * first *configured* session is the default spawn target for
	 * workspaces without a session assignment.
	 */
	wl_list_insert(bus_sessions.prev, &bs->link);
	session_count++;
	warnx("session %s: starting (pid %d, bus fd %d)", bs->name,
	    (int)bs->pid, bs->bus_fd);
	return (0);

fail:
	if (bs->bus_source != NULL)
		wl_event_source_remove(bs->bus_source);
	bs->bus_source = NULL;
	if (bs->hello_timer != NULL)
		wl_event_source_remove(bs->hello_timer);
	bs->hello_timer = NULL;
	if (bs->bus_fd >= 0)
		close(bs->bus_fd);
	bs->bus_fd = -1;
	fchan_close(&bs->fchan);
	return (-1);
}

/*
 * A start that never came up, said: the boot's raises its alert, as
 * the boot did when the launch failed there and then.
 */
static void
bus_session_not_started(struct bus_session *bs)
{
	warnx("session %s: launch failed -- skipping; a spawn on its "
	    "workspace tries again", bs->name);
	guru_raise(ALERT_START_FAILED, ALERT_OBJ_NONE, bs->name, 1);
	guru_refresh();
}

/*
 * A session that never came up, let go: the jobs that waited for it end
 * first (ctl_session_gone), then its reap timer, a disposable's, goes,
 * then it is freed.
 */
static void
bus_session_free_unstarted(struct bus_session *bs)
{
	ctl_session_gone(bs);
	open_session_gone(bs);
	bus_session_timers_free(bs);
	free(bs);
}

/*
 * CREATE's answer (privsep_async_create), never waited on: the session
 * up (bus_session_up), or not started; one ended meanwhile (dropped)
 * destroyed at once.
 */
static void
bus_session_created(int rc, const char *err, void *arg)
{
	struct bus_session	*bs = arg;

	wl_list_remove(&bs->clink);
	if (rc == 0) {
		bs->pid = bs->created.pid;
		bs->cfg.bus_fd = bs->created.bus_fd;
		bs->cfg.gfx_frame = bs->created.frame_fd >= 0 ?
		    bs->created.frame_fd : 0;
	}
	session_creating--;
	switch (ans_start_answer(&bs->start, rc)) {
	case ANS_START_DESTROY:
		(void)close(bs->created.bus_fd);
		if (bs->created.frame_fd >= 0)
			(void)close(bs->created.frame_fd);
		bus_driver_destroy(bs->driver, bs->pid, bs->name,
		    BUS_HURRY_TIMEOUT_MS);
		/* FALLTHROUGH */
	case ANS_START_GONE:
		warnx("session %s: ended while it was created", bs->name);
		/* A spawn held for it never runs: said, raised. */
		if (bus_session_owed_drop(bs)) {
			guru_raise(ALERT_START_FAILED, ALERT_OBJ_NONE,
			    bs->name, 1);
			guru_refresh();
		}
		bus_session_free_unstarted(bs);
		return;
	case ANS_START_FAILED:
		warnx("session %s: create failed: %s", bs->name, err);
		(void)bus_session_owed_drop(bs);
		bus_session_not_started(bs);
		bus_session_free_unstarted(bs);
		return;
	case ANS_START_UP:
		break;
	}
	if (bus_session_up(bs) != 0) {
		bus_driver_destroy(bs->driver, bs->pid, bs->name,
		    BUS_DESTROY_TIMEOUT_MS);
		(void)bus_session_owed_drop(bs);
		bus_session_not_started(bs);
		bus_session_free_unstarted(bs);
	}
}

/* A session whose CREATE is out, by its name; NULL none. */
struct bus_session *
bus_session_starting(const char *name)
{
	struct bus_session	*bs;

	wl_list_for_each(bs, &bus_creating, clink)
		if (strcmp(bs->name, name) == 0)
			return (bs);
	return (NULL);
}

/*
 * A session_net's reach.  Translated explicitly: SWM_SESSION_NET_* and
 * SESSION_REACH_* agree numerically today, but so did the mount flags
 * until they didn't.  Unknown values fail closed.
 */
static int
bus_reach(int net)
{
	switch (net) {
	case SWM_SESSION_NET_GUEST:
		return (SESSION_REACH_GUEST);
	case SWM_SESSION_NET_LAN:
		return (SESSION_REACH_LAN);
	case SWM_SESSION_NET_FULL:
		return (SESSION_REACH_FULL);
	default:
		return (SESSION_REACH_NONE);
	}
}

/*
 * Launch ss under name: a configured session under its own, a
 * disposable under one of its own for each start, owned by the session
 * that asked (owner, else NULL).
 */
static int
session_bus_launch_as(struct swm_session *ss, const char *name,
    const char *owner)
{
	const struct session_driver	*drv;
	struct bus_session		*bs;
	const char			*driver_name;
	int				 i, j;

	if (name[0] == '\0') {
		warnx("session_bus_launch: empty name");
		return (-1);
	}
	/* One whose CREATE is out: starting already. */
	if (bus_session_starting(name) != NULL)
		return (0);

	if (!ans_start_room(session_count, session_creating,
	    BUS_MAX_SESSIONS)) {
		warnx("session %s: session limit reached (%u)",
		    name, BUS_MAX_SESSIONS);
		return (-1);
	}

	/*
	 * Driver selection: if isolation is "container" and the privsep
	 * monitor is running (started as root), use "privsep".  Otherwise
	 * use "container" (direct, requires root compositor) or "none".
	 *
	 * A VM session rides the same drivers — the kind field on the
	 * config picks WHAT gets launched, the driver picks WHO
	 * launches it.  Without the monitor the none driver execs the
	 * same "-f <fd>" line, unprivileged: the dev path, not a
	 * second recipe.  Never "container": namespaces around a VM
	 * add nothing but failure modes.
	 */
	if (ss->isolation == SWM_SESSION_CONTAINER) {
		if (privsep_monitor_fd >= 0)
			driver_name = "privsep";
		else
			driver_name = "container";
	} else if (ss->isolation == SWM_SESSION_VM) {
		if (privsep_monitor_fd >= 0)
			driver_name = "privsep";
		else
			driver_name = "none";
	} else {
		driver_name = "none";
	}
#ifdef SWM_DOM0
	/* The none driver execs the daemon in the dom0's own namespace. */
	if (swm_is_pid1 && strcmp(driver_name, "none") == 0) {
		warnx("session %s: a daemon with no isolation: "
		    DOM0_RUNS_NOTHING, name);
		return (-1);
	}
#endif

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
	if (owner != NULL)
		strlcpy(bs->owner, owner, sizeof(bs->owner));
	/*
	 * A disposable's reap timer, and its session_timeout's, armed
	 * now: the boot counts in it.
	 */
	if (ss->sclass == SWM_SESSION_CLASS_DISPOSABLE) {
		struct wl_event_loop	*loop;
		int			 ms;

		loop = wl_display_get_event_loop(session_dpy);
		ms = (int)ss->timeout * 1000;	/* INT_MAX / 1000 s at most */
		bs->reap_timer = wl_event_loop_add_timer(loop,
		    bus_session_reap, bs);
		if (ss->timeout > 0)
			bs->timeout_timer = wl_event_loop_add_timer(loop,
			    bus_session_timeout, bs);
		if (bs->reap_timer == NULL || (ss->timeout > 0 &&
		    (bs->timeout_timer == NULL || wl_event_source_timer_update(
		    bs->timeout_timer, ms) != 0))) {
			warnx("session %s: no timer", name);
			bus_session_free_unstarted(bs);
			return (-1);
		}
	}
	bs->driver = drv;
	bs->shm_fd = -1;
	bs->bus_fd = -1;
	fbuf_init(&bs->fbuf, &bus_fb_ops, 0);
	fchan_init(&bs->fchan, -1);

	/*
	 * Populate session_config from swm_session.  The string
	 * fields ALIAS the swm_session strings — valid because every
	 * bs->cfg use is launch-time; nothing may dereference these
	 * after launch (config reload frees/replaces the originals).
	 */
	memset(&bs->cfg, 0, sizeof(bs->cfg));
	bs->cfg.name = bs->name;
	/*
	 * A VM session has no rootfs — the guest brings its own — and
	 * a session with no isolation has none either, it runs on the
	 * host's.  The config contract demands one, so "/" stands in
	 * for both when the config names none: it is what they
	 * actually run on, and the validator already knows "/" is the
	 * root itself and does not probe it for a /bin.  Container
	 * sessions keep the hard requirement: a container without a
	 * rootfs is an error, not a default.
	 */
	if ((ss->isolation == SWM_SESSION_VM ||
	    ss->isolation == SWM_SESSION_NONE) && ss->rootfs == NULL)
		bs->cfg.rootfs = "/";
	else
		bs->cfg.rootfs = ss->rootfs;
	bs->cfg.image = ss->image;		/* encrypted image, if any */
	bs->cfg.home = ss->home;		/* its world's home image */
	/*
	 * The layer-2 key is NOT the compositor's business: the root monitor
	 * holds the world master and derives keys_data_key(master, label) itself
	 * when it opens the image, so no key crosses this wire.  The compositor
	 * only names the image.
	 */
	bs->cfg.daemon_path = ss->daemon_path;
	/* A VM's files, by path; the launcher opens them. */
	bs->cfg.kernel_path = ss->kernel;
	bs->cfg.initrd_path = ss->initrd;
	bs->cfg.disk_path = ss->disk;
	/*
	 * The class, translated explicitly like net and kind: a template
	 * updates its disk under the monitor's one-writer lock; resume
	 * clears a crash-dirty marker.  Unknown values fail closed.
	 */
	if (ss->sclass == SWM_SESSION_CLASS_TEMPLATE)
		bs->cfg.sclass = SESSION_CLASS_TEMPLATE;
	else if (ss->sclass == SWM_SESSION_CLASS_DISPOSABLE)
		bs->cfg.sclass = SESSION_CLASS_DISPOSABLE;
	else
		bs->cfg.sclass = SESSION_CLASS_NONE;
	bs->cfg.resume = ss->resume;
	bs->cfg.gpu_use = ss->gpu == SWM_SESSION_GPU_GRAPHICS ?
	    SESSION_GPU_GRAPHICS : ss->gpu == SWM_SESSION_GPU_COMPUTE ?
	    SESSION_GPU_COMPUTE : SESSION_GPU_NONE;
	/*
	 * A disposable's reach is cut to its starter's (session_reach_cap):
	 * its owner's as it runs, which a reload does not change, or, a
	 * job's with none, the host's, which is all.  An owner that does
	 * not run gets it none.  The monitor picks the path; the net asked
	 * is none or nat.
	 */
	bs->cfg.reach = bus_reach(ss->net);
	if (owner != NULL) {
		struct bus_session	*os = bus_session_for_name(owner);

		bs->cfg.reach = session_reach_cap(bs->cfg.reach,
		    os != NULL ? os->cfg.reach : SESSION_REACH_NONE);
	}
	bs->cfg.net = session_reach_net(bs->cfg.reach);
	/*
	 * The kind carries the isolation across the wire so the monitor,
	 * not just the compositor, can tell a container from a bare
	 * daemon and hold it to a session_uid.  A none-isolation session
	 * is the plain daemon.
	 */
	if (ss->isolation == SWM_SESSION_VM)
		bs->cfg.kind = SESSION_KIND_VM;
	else if (ss->isolation == SWM_SESSION_CONTAINER)
		bs->cfg.kind = SESSION_KIND_CONTAINER;
	else
		bs->cfg.kind = SESSION_KIND_DAEMON;
	bs->cfg.gpu = session_kind_gpu(bs->cfg.kind);
	bs->cfg.vm_ram = ss->vm_ram;
	bs->cfg.vm_vcpus = ss->vm_vcpus;
	bs->cfg.cg_mem_max = ss->cg_mem_max;
	bs->cfg.cg_mem_high = ss->cg_mem_high;
	bs->cfg.cg_swap_max = ss->cg_swap_max;
	bs->cfg.cg_pids_max = ss->cg_pids_max;
	bs->cfg.cg_cpu_weight = ss->cg_cpu_weight;
	bs->cfg.cg_cpu_max = ss->cg_cpu_max;
	/*
	 * The session's own uid.  The monitor is the authority: it decides
	 * run_uid (a container and a vm now run as this number, the flip)
	 * and validates it.  For a vm it is also the number the VMM forwards
	 * to the guest.
	 */
	bs->cfg.session_uid = ss->uid;

	/*
	 * The share: opt-in per session, one shared dir host-wide.  A
	 * container (bound at /share) or a vm (served over virtio-fs)
	 * carries it here, for a clear compositor-side message.  The
	 * monitor opens share_dir, validates it, and re-decides.  The dir
	 * and the sharers' group are globals, not per-session.
	 */
	{

		bs->cfg.share = ss->share &&
		    (ss->isolation == SWM_SESSION_CONTAINER ||
		    ss->isolation == SWM_SESSION_VM);
		bs->cfg.share_dir = bs->cfg.share ? share_dir : NULL;
		bs->cfg.share_gid = bs->cfg.share ? share_gid : 0;
	}

	/*
	 * Copy mounts, translating the flag constants.  SWM_MOUNT_*
	 * (libswm) and SESSION_MOUNT_* (session lib) have SWAPPED
	 * numeric values — copying raw inverts the mount policy:
	 * every "ro" mount silently becomes read-write and vice
	 * versa.  Unknown values fail closed to read-only.
	 */
	for (i = 0; i < ss->nmounts && i < SESSION_MOUNTS_MAX; i++) {
		bs->cfg.mounts[i].src = ss->mounts[i].src;
		bs->cfg.mounts[i].dst = ss->mounts[i].dst;
		bs->cfg.mounts[i].flags =
		    (ss->mounts[i].flags == SWM_MOUNT_RW) ?
		    SESSION_MOUNT_RW : SESSION_MOUNT_RO;
	}
	bs->cfg.nmounts = i;

	/* Copy environment variables. */
	for (i = 0; i < ss->nenvp && i < SESSION_ENV_MAX; i++)
		bs->cfg.envp[i] = ss->envp[i];
	/*
	 * A session with no isolation gets wayland_setenv's lines, after
	 * its own (the first match wins), as every program this compositor
	 * starts does: the none driver hands its daemon this process's
	 * environment, which the lines are kept out of.
	 */
	if (strcmp(driver_name, "none") == 0) {
		if (i + nspawn_env > SESSION_ENV_MAX) {
			warnx("session %s: session_env and wayland_setenv are "
			    "more than %d lines", name, SESSION_ENV_MAX);
			goto fail;
		}
		for (j = 0; j < nspawn_env; j++)
			bs->cfg.envp[i++] = spawn_env[j];
	}
	bs->cfg.nenvp = i;

	warnx("session %s: launching (driver=%s), reach %s", name, driver_name,
	    session_reach_name(bs->cfg.reach));
	bs->vm = ss->isolation == SWM_SESSION_VM;
	bs->boot = bus_launch_boot;

	/*
	 * The monitor's CREATE is never waited on: the session waits on
	 * bus_creating for its answer (bus_session_created).  0 is asked;
	 * a start that fails is said there.
	 */
	if (strcmp(driver_name, "privsep") == 0) {
		(void)ans_start_begin(&bs->start);
		session_creating++;
		wl_list_insert(bus_creating.prev, &bs->clink);
		privsep_async_create(&bs->cfg, &bs->created,
		    bus_session_created, bs);
		return (0);
	}

	bs->pid = drv->create(&bs->cfg);
	if (bs->pid <= 0) {
		warnx("session %s: create failed", name);
		goto fail;
	}
	if (bus_session_up(bs) == 0)
		return (0);
	bus_driver_destroy(drv, bs->pid, bs->name, BUS_DESTROY_TIMEOUT_MS);

fail:
	bus_session_free_unstarted(bs);
	return (-1);
}

int
session_bus_launch(struct swm_session *ss)
{
	return (session_bus_launch_as(ss, ss->name, NULL));
}

/*
 * Start shape for owner: a session of its own, named for the shape and
 * a count, its windows owner's (ws_accepts_session); owner NULL for a
 * job's (wl_ctl.c), which has no window and ends with its job
 * (session_bus_dispose_end).  The session, held until its start is
 * answered, or NULL.
 */
struct bus_session *
session_bus_dispose(struct swm_session *shape, struct swm_session *owner)
{
	static unsigned int	 count;
	struct bus_session	*bs;
	char			 name[BUS_SESSION_NAME_MAX];

	if (snprintf(name, sizeof(name), "%s-%u", shape->name, ++count) >=
	    (int)sizeof(name)) {
		warnx("disposable %s: name too long", shape->name);
		return (NULL);
	}
	if (session_bus_launch_as(shape, name,
	    owner != NULL ? owner->name : NULL) != 0)
		return (NULL);
	if ((bs = bus_session_for_name(name)) == NULL)
		bs = bus_session_starting(name);
	return (bs);
}

void
session_bus_init(struct wl_display *dpy)
{
	session_dpy = dpy;
	wl_list_init(&bus_sessions);
	wl_list_init(&bus_creating);
	/*
	 * The monitor's sync channel, under privsep (privsep.h): a
	 * compositor that cannot read it ends.  Unread, what rides it would
	 * be lost unseen.
	 */
	if (privsep_sync_fd >= 0) {
		mon_sync_source = wl_event_loop_add_fd(
		    wl_display_get_event_loop(dpy), privsep_sync_fd,
		    WL_EVENT_READABLE, mon_sync_readable, NULL);
		if (mon_sync_source == NULL)
			err(1, "sync channel: cannot watch it");
	}
	/*
	 * The async channel: nothing on it changes what the system does,
	 * so a compositor that cannot watch it goes on, and closes it: the
	 * monitor then counts every alert as lost and says so.
	 */
	if (privsep_async_fd >= 0) {
		mon_async_source = wl_event_loop_add_fd(
		    wl_display_get_event_loop(dpy), privsep_async_fd,
		    WL_EVENT_READABLE, mon_async_readable, NULL);
		if (mon_async_source == NULL) {
			warn("async channel: cannot watch it; alerts lost");
			(void)close(privsep_async_fd);
			privsep_async_fd = -1;
		} else {
			/* Ours alone from here: the read closes it. */
			mon_async_init(&mon_async_end, privsep_async_fd);
			privsep_async_fd = -1;
		}
	}
}

/*
 * The compositor's SIGCHLD sweep reaped a child.  If it was a
 * session's host pid, record the death so no later destroy path
 * signals a number the kernel may have already handed to a stranger,
 * and log why it died — this sweep is the only reaper that ever sees
 * the status, and the SESSION_EXIT_* strings are useless unseen.
 */
void
bus_session_pid_reaped(pid_t pid, int status)
{
	struct bus_session	*bs;

	if (session_dpy == NULL)
		return;
	wl_list_for_each(bs, &bus_sessions, link) {
		if (bs->pid != pid)
			continue;
		if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
			const char	*es;

			es = session_end_str(bs->cfg.kind == SESSION_KIND_VM,
			    WEXITSTATUS(status));
			warnx("session %s: pid %d exited %d%s%s",
			    bs->name, (int)pid, WEXITSTATUS(status),
			    es != NULL ? ": " : "",
			    es != NULL ? es : "");
		} else if (WIFSIGNALED(status)) {
			warnx("session %s: pid %d killed by signal %d",
			    bs->name, (int)pid, WTERMSIG(status));
		}
		bs->pid = -1;
		return;
	}
}

/*
 * A disposable runs what it is not trusted with on a core's other
 * thread, beside the sessions: with SMT on, the box's owner is told,
 * once, to turn it off in the firmware.  Nothing here changes it.
 */
static void
session_smt_note(void)
{
	static bool	said;
	char		c = '0';
	int		fd;

	if (said)
		return;
	said = true;
	if ((fd = open("/sys/devices/system/cpu/smt/active",
	    O_RDONLY | O_CLOEXEC)) < 0)
		return;
	if (read(fd, &c, 1) != 1)
		c = '0';
	(void)close(fd);
	if (c == '1')
		warnx("SMT on: a disposable shares cores with the sessions; "
		    "turn SMT off in the firmware (scrotwmos.conf(5))");
}

static void
session_check_shapes(struct swm_screen *s, struct swm_session *ss)
{
	struct swm_session	*sh;
	int			 k;

	/*
	 * A shape is a VM with a job and no uid of its own: the monitor
	 * gives each one its slot's.  No workspace names it; it runs only
	 * for a session that lists it.
	 */
	if (ss->sclass == SWM_SESSION_CLASS_DISPOSABLE) {
		session_smt_note();
		if (ss->isolation != SWM_SESSION_VM)
			config_fatal("session %s: a disposable is a vm",
			    ss->name);
		if (ss->uid != 0)
			config_fatal("session %s: a disposable takes its uid "
			    "from its slot, not session_uid", ss->name);
		if (ss->gpu == SWM_SESSION_GPU_COMPUTE)
			config_fatal("session %s: a disposable computes on no "
			    "GPU", ss->name);
		/* Its kernel is the tree's, with no FUSE (session.c). */
		if (ss->kernel != NULL)
			config_fatal("session %s: a disposable boots the "
			    "tree's disposable kernel, not session_kernel",
			    ss->name);
		if (ss->share)
			config_fatal("session %s: a disposable never sees its "
			    "owner's files: no session_share", ss->name);
		/* Its starts' names, shape-N, are its guest's user too. */
		if (strlen(ss->name) > BUS_DISP_NAME_MAX)
			config_fatal("session %s: a disposable's name is %d "
			    "bytes at most", ss->name, BUS_DISP_NAME_MAX);
		/* A job's (session_jobs) runs what scrotwmctl gives it. */
		if ((ss->program == NULL && !ss->jobs) ||
		    (ss->program != NULL && spawn_find(ss->program) == NULL))
			config_fatal("session %s: a disposable needs a "
			    "session_program that names a program, or "
			    "session_jobs", ss->name);
		if (s->session_default == ss)
			config_fatal("session %s: a disposable is no "
			    "session_default", ss->name);
		if (ss->nshapes != 0)
			config_fatal("session %s: a disposable starts no "
			    "disposable (session_disposable)", ss->name);
		for (k = 0; k < SWM_WS_MAX; k++) {
			struct swm_workspace	*ws = workspace_lookup(s, k);

			if (ws != NULL && ws->session == ss)
				config_fatal("session %s: a disposable is no "
				    "workspace_session", ss->name);
		}
	} else if (ss->program != NULL)
		config_fatal("session %s: session_program is a "
		    "disposable's", ss->name);
	else if (ss->timeout != 0)
		config_fatal("session %s: session_timeout is a "
		    "disposable's", ss->name);
	for (k = 0; k < ss->nshapes; k++) {
		sh = session_lookup(s, ss->shapes[k]);
		if (sh == NULL || !sh->defined ||
		    sh->sclass != SWM_SESSION_CLASS_DISPOSABLE)
			config_fatal("session %s: session_disposable %s is "
			    "not a disposable", ss->name, ss->shapes[k]);
		/* The key's start runs its program: a job's has none. */
		if (sh->program == NULL)
			config_fatal("session %s: session_disposable %s has no "
			    "session_program", ss->name, ss->shapes[k]);
	}
}

/*
 * An isolated session -- a container or a vm -- runs its userland as
 * the session_uid said in the config.  It needs one, and two of them
 * on the same one would be one identity in two sessions, and later one
 * owner on shared storage.  A config error, and fatal like the others
 * -- and checked here, from the config path, before the backend exists
 * and before the display socket is bound, so refusing one never takes
 * a started compositor down with it.
 */
void
session_bus_check_uids(void)
{
	struct swm_session	*ss, *os;
	int			 i, j;

	if (ctx == NULL)
		return;
	for (i = 0; i < ctx->num_screens; i++) {
		TAILQ_FOREACH(ss, &ctx->screens[i]->sessions, entry) {
			if (!ss->defined)
				continue;
			session_check_shapes(ctx->screens[i], ss);
			if (ss->host)
				continue;
			if (ss->sclass == SWM_SESSION_CLASS_DISPOSABLE)
				continue;
			if (ss->isolation != SWM_SESSION_CONTAINER &&
			    ss->isolation != SWM_SESSION_VM)
				continue;
			if (ss->uid == 0)
				config_fatal("session %s: session_uid is "
				    "required for an isolated session",
				    ss->name);
			for (j = 0; j < ctx->num_screens; j++)
				TAILQ_FOREACH(os, &ctx->screens[j]->sessions,
				    entry) {
					if (!os->defined || os->host ||
					    os->uid != ss->uid)
						continue;
					/*
					 * The same name is the same session
					 * across screens, not a pair; only a
					 * different name on the same uid is a
					 * collision, and the order names one.
					 * One uid for two sessions is one
					 * session reading the other's files.
					 */
					if (strcmp(os->name, ss->name) <= 0)
						continue;
					config_fatal("session %s and session "
					    "%s share session_uid %u; give "
					    "each its own", ss->name, os->name,
					    (unsigned)ss->uid);
				}
		}
	}
}

/*
 * session_default is REQUIRED: it owns every workspace the config names
 * no session for, so without it those workspaces belong to nobody -- a
 * live desktop where launches are refused and surfaces have nowhere to
 * land.  Terminate now with a config error rather than come up broken.
 * Run from main() before the display comes up, beside the other startup
 * config checks.
 */
void
session_bus_check_spawnable(void)
{
	int			 i;

	if (ctx == NULL)
		return;

	for (i = 0; i < ctx->num_screens; i++)
		if (ctx->screens[i]->session_default == NULL)
			config_fatal("config error: no session_default -- it "
			    "owns every workspace no workspace_session names.  "
			    "Add 'session_default = host' (or a session) to "
			    "the config.");
}

static void	session_bus_launch_each(void);

/*
 * Launch all configured sessions.  Called once after load_config().
 * Iterates the session list; sessions with a daemon_path get launched
 * via session_bus_launch().  Sessions without a daemon_path are config
 * stubs (workspace coloring, move restrictions) and are skipped.
 *
 * If a container session fails to launch, the compositor MUST exit.
 * Silent fallback to no isolation is a false sense of security —
 * the user thinks they are protected when they are not.
 */
void
session_bus_launch_configured(void)
{
	if (ctx == NULL)
		return;
	bus_launch_boot = true;
	session_bus_launch_each();
	bus_launch_boot = false;
}

/* Each configured session launched, the boot's (above). */
static void
session_bus_launch_each(void)
{
	struct swm_session	*ss;
	int			 i;

	/*
	 * The session_uid refusal is session_bus_check_uids, run from
	 * main() before the display socket exists.  Nothing re-parses
	 * the config between there and here, and a reload cannot reach
	 * this function, so a second copy of it here could never fire
	 * — and two copies of a refusal is how one of them stops being
	 * maintained.
	 */
	for (i = 0; i < ctx->num_screens; i++) {
		TAILQ_FOREACH(ss, &ctx->screens[i]->sessions, entry) {
			/*
			 * The reserved host session is a marker for the
			 * spawn router, not a session to launch: nothing
			 * defines it and nothing should.  It is the one
			 * undefined name that is not a typo.
			 */
			if (ss->host)
				continue;
			/*
			 * A session that exists only because
			 * workspace_session named it is a typo, not a
			 * session.  Fail at config time — at spawn
			 * time the stub would fail closed and say so, but
			 * the operator should hear it before that.
			 */
			if (!ss->defined)
				config_fatal("workspace_session or "
				    "session_default names undefined session "
				    "'%s'", ss->name);
			if ((ss->cg_mem_max != 0 || ss->cg_mem_high != 0 ||
			    ss->cg_swap_max != 0 || ss->cg_pids_max != 0 ||
			    ss->cg_cpu_weight != 0 ||
			    ss->cg_cpu_max != 0) &&
			    ss->isolation == SWM_SESSION_NONE)
				warnx("session %s: resource caps have no "
				    "effect without isolation", ss->name);
			if (ss->vm_ram != 0 && ss->isolation != SWM_SESSION_VM)
				warnx("session %s: session_ram has no effect on "
				    "a non-vm session", ss->name);
			if (ss->gpu != SWM_SESSION_GPU_NONE &&
			    ss->isolation != SWM_SESSION_VM) {
				warnx("session %s: session_gpu has no effect "
				    "on a non-vm session", ss->name);
				ss->gpu = SWM_SESSION_GPU_NONE;
			}
			if (ss->vm_vcpus != 0 &&
			    ss->isolation != SWM_SESSION_VM) {
				warnx("session %s: session_vcpus has no effect "
				    "on a non-vm session", ss->name);
				ss->vm_vcpus = 0;
			}
			/*
			 * vcpus past the quota only wait for it: the guest's
			 * lock holders get throttled.  Said, not refused.
			 */
			if (ss->vm_vcpus != 0 && ss->cg_cpu_max != 0 &&
			    (uint32_t)ss->vm_vcpus * 100 > ss->cg_cpu_max)
				warnx("session %s: %d vcpus on a quota of %u%% "
				    "of one CPU: throttled", ss->name,
				    ss->vm_vcpus, ss->cg_cpu_max);
			if (ss->daemon_path == NULL ||
			    ss->daemon_path[0] == '\0') {
				if (ss->isolation == SWM_SESSION_CONTAINER ||
				    ss->isolation == SWM_SESSION_VM)
					config_fatal("session %s: %s isolation "
					    "requires session_daemon",
					    ss->name,
					    ss->isolation == SWM_SESSION_VM ?
					    "vm" : "container");
				warnx("session %s: no daemon_path, skipping",
				    ss->name);
				continue;
			}

			/* A shape starts only on demand. */
			if (ss->sclass == SWM_SESSION_CLASS_DISPOSABLE)
				continue;
			/*
			 * An isolated session that fails to launch is
			 * skipped, not fatal.  It must never run on the
			 * host un-isolated -- but it does not: a
			 * workspace whose session has no running daemon
			 * fails closed in ws_spawn_session (the spawn is
			 * refused, never sent to the host).  So the safe
			 * response to one bad session is to leave its
			 * workspace empty and keep the dom0 and every
			 * other session up; killing the whole compositor
			 * takes the good sessions down with the bad one.
			 */
			/* What a later start again must match. */
			ss->booted = 1;
			ss->boot_isolation = ss->isolation;
			ss->boot_uid = ss->uid;
			if (session_bus_launch(ss) != 0) {
				warnx("session %s: launch failed — skipping; "
				    "a spawn on its workspace tries again",
				    ss->name);
				guru_raise(ALERT_START_FAILED, ALERT_OBJ_NONE,
				    ss->name, 1);
				guru_refresh();
				continue;
			}
		}
	}
}

/*
 * The end (power off, reboot): every session told to stop at once, the
 * loop still running, so they stop together and not one after another.
 * Each one gone closes its bus, and bus_session_gone destroys it; how
 * many are left, session_bus_left says.
 */
void
session_bus_stop_all(void)
{
	struct bus_session	*bs, *tmp;

	/* One whose CREATE is out: destroyed once its answer comes. */
	wl_list_for_each(bs, &bus_creating, clink)
		ans_start_drop(&bs->start);
	/* One still starting hears nothing; the end does not wait for it. */
	wl_list_for_each_safe(bs, tmp, &bus_sessions, link) {
		if (!bs->ready)
			(void)bus_session_gone(bs, "the end");
		else
			bus_session_send_shutdown(bs);
	}
}

int
session_bus_left(void)
{
	return ((int)ans_start_left(session_count, session_creating));
}

/* The sessions up or starting: F10's reboot and power off stop them all. */
int
session_bus_count(void)
{
	return ((int)(session_count + session_creating));
}

/*
 * The end waited as long as one session's destroy would: a session not
 * gone by then is not going by itself, and the teardown's destroy ends
 * it at once rather than waiting its whole time again.
 */
void
session_bus_hurry(void)
{
	destroy_ms = BUS_HURRY_TIMEOUT_MS;
}

void
session_bus_cleanup(void)
{
	struct bus_session	*bs, *tmp;

	/*
	 * Out of the loop: a CREATE still out answered now, waited on, its
	 * session destroyed (dropped); then every one up.
	 */
	wl_list_for_each(bs, &bus_creating, clink)
		ans_start_drop(&bs->start);
	privsep_async_drain();
	wl_list_for_each_safe(bs, tmp, &bus_sessions, link)
		bus_session_destroy(bs);
	trunk_close(NULL);
}
