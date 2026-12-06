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
 * scrotwmd — headless wlroots compositor (session daemon).
 *
 * Runs inside a session container (or standalone for testing).
 * Provides a Wayland server for apps to connect to, captures
 * their surface pixels, and ships them to the host compositor
 * over the bus protocol.
 *
 * Input events (keyboard, pointer) arrive from the host compositor
 * via the bus and are injected into the local wlr_seat.
 *
 * Usage: scrotwmd [-f fd] [-s socket_path]
 *
 *   -f fd           Pre-connected bus fd (from session driver).
 *   -s socket_path  Listen for bus connection on unix socket.
 *
 * The Wayland server socket is created automatically; its name
 * is exported as WAYLAND_DISPLAY.
 */

#include "bin/scrotwmd/chromium_flags.h"
#include "bin/scrotwmd/spawn_cmd.h"
#include "bin/scrotwmd/frame_copy.h"
#include "bin/scrotwmd/frame_give.h"
#include "bin/scrotwmd/bufs.h"
#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/stop_budget.h"
#include "bin/scrotwmd/guest_frame.h"
#include "bin/scrotwmd/guest_gpu.h"
#include "bin/scrotwmd/guest_kms.h"
#include "bin/swm-wl/wl_clip.h"
#include "bin/swm-wl/wl_close.h"
#include "bin/swm-wl/wl_menu.h"
#include "bin/swm-wl/wl_log.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_ctl.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/seccomp_app.h"
#include "lib/libsession/stop_order.h"

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/rw.h"
#include "lib/libcompat/strl.h"
#include "lib/libcompat/closefrom.h"	/* closefrom() shim on musl / glibc < 2.34 */
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <linux/magic.h>	/* TMPFS_MAGIC */
#include <linux/sync_file.h>

#include <drm_fourcc.h>
#include <xf86drm.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
/* After gles2.h's gl2.h: GLES 3.0's calls, loaded through EGL. */
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <wlr/render/pixman.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

/* --- constants ----------------------------------------------------------- */

#define DEFAULT_WIDTH		1920
#define DEFAULT_HEIGHT		1080

/* --- per-surface state --------------------------------------------------- */

enum swd_surface_type {
	SWD_SURFACE_XDG,
	SWD_SURFACE_LAYER,
};

struct swd_surface {
	uint64_t		 surface_id;
	uint32_t		 width;
	uint32_t		 height;
	int			 mapped;

	/*
	 * Spawn workspace hint from the activation token (0 = none,
	 * else workspace idx + 1).  Forwarded in SURFACE_CREATE.
	 */
	uint64_t		 ws_hint;

	/*
	 * State requests that arrived before map (mpv --fs at
	 * startup).  Flushed right after SURFACE_CREATE.
	 */
	int			 pending_fullscreen;	/* -1 none, 0/1 */
	int			 pending_maximize;

	/*
	 * Last size configure sent to the client: dimensions, the
	 * xdg configure serial, and the compliance-check state.  The
	 * commit that acks cfg_serial is compared against cfg_w/cfg_h
	 * and the configure is re-sent once on mismatch.
	 */
	uint32_t		 cfg_w;
	uint32_t		 cfg_h;
	uint32_t		 cfg_serial;
	int			 cfg_pending;
	int			 cfg_retried;

	enum swd_surface_type	 type;
	union {
		struct wlr_xdg_toplevel		*toplevel;
		struct wlr_layer_surface_v1	*layer_surface;
	};
	struct wlr_scene_tree	*scene_tree;

	/* Decoration object — set_mode deferred until initialized. */
	struct wlr_xdg_toplevel_decoration_v1	*decoration;

	struct wl_listener	 map;
	struct wl_listener	 unmap;
	struct wl_listener	 commit;
	struct wl_listener	 destroy;
	struct wl_listener	 set_title;
	struct wl_listener	 set_app_id;
	struct wl_listener	 request_fullscreen;
	struct wl_listener	 request_maximize;
	struct wl_listener	 request_minimize;

	struct wl_list		 link;		/* in surfaces list */
};

/* --- globals ------------------------------------------------------------- */

static struct wl_display		*wl_dpy;
static struct wlr_backend		*wl_backend;
static struct wlr_renderer		*wl_renderer;
static struct wlr_allocator		*wl_allocator;
static struct wlr_compositor		*wl_compositor;
static struct wlr_scene			*scene;
static struct wlr_scene_tree		*surface_tree;
/*
 * The window the host's pointer was last over, NULL for none: a LEAVE
 * of another window leaves the pointer where it is, a hidden one never
 * keeps it.
 */
static struct swd_surface		*ptr_ss;
static struct wlr_scene_output_layout	*scene_layout;
static struct wlr_output_layout		*output_layout;
static struct wlr_xdg_shell		*xdg_shell;
static struct wlr_layer_shell_v1	*layer_shell;
static struct wlr_seat			*seat;
/* PRIMARY and CLIPBOARD one: the compositor's CLIP_SYNC, 1 until it says. */
static int				 clip_sync = 1;
static struct wlr_output		*headless_output;
static struct wlr_scene_output		*scene_output;

/* Frames as dma-bufs (dbuf_frame): the epoch, its swapchain, serials. */
_Static_assert(GFR_FRAMES >= BUFS_SLOTS, "a waiting frame for every buffer");
static struct {
	struct bus_buf_formats	 bf;	/* the last BUF_FORMATS; epoch 0: none */
	struct wlr_swapchain	*sc;	/* NULL: frames copied */
	struct bufs		 bufs;	/* the buffers dom0 has */
	uint64_t		 serial;	/* the last one used */
	int			 whole;	/* the next frame is whole */
	int			 owed;	/* a frame found no free buffer */
	int			 said;
	int			 capture;	/* the last frame a capture's */
	struct gfr_queue	 wait;	/* a guest's, on their fences */
	struct wl_event_source	*wait_src;	/* the oldest one's */
} dbs;
static void	bus_handle_buf_formats(struct bus_msg *);
static void	bus_handle_buf_release(struct bus_msg *);
static void	bus_handle_buf_give(struct bus_msg *);
/*
 * At minor 7 dom0 gives the buffers (frame_give.h), and the swapchain is
 * made on gv_alloc, which wraps them.
 */
static struct fgv		 gv;
static struct wlr_allocator	 gv_alloc;
static const struct wlr_allocator_interface gv_alloc_impl;
/* Copy mode's reads out dropped, the next whole (frame_copy.h). */
static void	fcopy_drop(int);

/*
 * Bus keyboard — created via wlr_keyboard_init() (no headless
 * input device in wlroots-0.20).  Set on the seat so clients
 * receive a keymap.  Key injection goes directly through
 * wlr_seat_keyboard_notify_key().
 */
static struct wlr_keyboard		 bus_keyboard;
static const struct wlr_keyboard_impl	 bus_keyboard_impl = {
	.name = "bus-keyboard",
};

static struct bus_conn			 bus;
static int				 bus_fd = -1;
static struct wl_event_loop		*event_loop;
static struct wl_event_source		*bus_source;

/* Shared memory region. */
static void				*shm_base;
/* A guest's GPU device, its frames' buffers (guest_kms.h); -1: the window. */
static int				 guest_card = -1;
static int				 shm_memfd = -1;
static uint64_t				 shm_size;

static uint64_t				 next_surface_id = 1;
static struct wl_list			 surfaces;
static int				 mapped_count;

/* Wayland socket name — set at startup, used by spawn handler. */
static const char			*wayland_socket_name;

/*
 * The session's X server.  scrotwmd does not implement an X window
 * manager; xwayland-satellite is one that presents X11 windows to us as
 * ordinary wayland toplevels, so X11 apps (chromium, which defaults to
 * X11) just work.  Started at bring-up like the host starts Xwayland,
 * and its DISPLAY handed to each spawned child (spawn_build_envp) the
 * same way -- never inherited, so a foreign DISPLAY cannot leak in.
 * Empty display means none is running and X11 apps fail closed.
 */
static pid_t				 xwl_pid = -1;
static char				 xwl_display[16];

/*
 * Spawned child tracking.
 *
 * Each spawned app gets a pipe for stdout+stderr capture.  The read
 * end is added to the event loop; incoming data is logged line-by-line
 * with the command name so app output (errors, warnings, crash info)
 * is visible in scrotwmd's log.
 *
 * A job (SPAWN_JOB, scrotwmctl(1)) is the compositor's instead: its
 * words come in SPAWN_ARGs and it runs when the last one is here; its
 * stdout and stderr, each its own pipe, go back on the bus (SPAWN_OUT),
 * never to the log; its stdin comes from it (SPAWN_IN), each byte
 * written answered (SPAWN_IN_TAKEN); and once its leader is reaped and
 * its pipes are closed, SPAWN_EXIT, after the last of its output.  Its
 * pipes are read only while the compositor gives it credit (what it
 * took, SPAWN_OUT_TAKEN) and the bus has room (spawn_job_room): without
 * either the job's pipes fill and the job waits, so neither this loop
 * nor the compositor's waits on it, and nothing is lost.  A job past
 * SPAWN_TRACK_MAX is refused, never run with its output lost.
 */
#define SPAWN_TRACK_MAX		64
#define SPAWN_LOG_BUFSZ		4096
#define SPAWN_JOB_BURST		8		/* chunks a wakeup */
#define SPAWN_JOB_RESUME_MS	10		/* a paused job tried again */

struct spawn_track {
	pid_t			 pid;
	pid_t			 pgid;		/* child setsid group; kept
						 * after leader reap for
						 * shutdown cleanup, cleared
						 * once the group empties */
	int			 fd;		/* read end of pipe */
	struct wl_event_source	*source;
	char			 cmd[128];	/* truncated command for log */
	char			 buf[SPAWN_LOG_BUFSZ];
	size_t			 buflen;

	/*
	 * A job's: its id, not 0; its words while they come (NULL once it
	 * runs); its end; its stderr; the output it may send; its stdin.
	 */
	uint64_t		 id;
	char			*words;
	size_t			 words_len, words_want;
	uint64_t		 argc;
	int			 status;	/* its leader's, once reaped */
	int			 reaped;
	int			 done;		/* a SPAWN's: SPAWN_DONE sent */
	int			 paused;	/* the bus had no room */
	int			 stops;		/* SPAWN_STOPs taken */
	int			 err_fd;	/* stderr's, -1: closed */
	struct wl_event_source	*err_source;
	uint64_t		 credit;	/* output not yet taken: room */
	int			 in_fd;		/* write end, -1: closed */
	struct wl_event_source	*in_source;	/* while it has no room */
	uint8_t			*in;		/* at most BUS_SPAWN_WINDOW */
	size_t			 in_len;
	int			 in_end;	/* SPAWN_IN n 0 came */

	/*
	 * A job of its own (SPAWN_OWN): what it is, 0 none.  FILE_IN's
	 * directory and name, its stdin's file name.partial till its end;
	 * CLIP_IN's text, gathered; bad, a write that failed.
	 */
	uint64_t		 own;
	int			 own_dfd;
	char			 own_name[BUS_OWN_NAME_MAX];
	uint8_t			*clip;
	size_t			 clip_len;
	int			 own_bad;
};

/* Each slot its own allocation: a source's data stays its slot's. */
static struct spawn_track	*spawn_table[SPAWN_TRACK_MAX];
static int			 spawn_count;
static int			 stopping;	/* the stop runs */
static struct wl_event_source	*spawn_resume;	/* a paused job's timer */

/* Listeners declared at file scope (wl_signal_add needs stable addresses). */
static struct wl_listener		 new_toplevel_listener;
static struct wl_listener		 new_popup_listener;
static struct wl_listener		 new_layer_surface_listener;
static struct wl_listener		 new_output_listener;
static struct wl_listener		 output_frame_listener;
static struct wl_listener		 output_destroy_listener;
static struct wl_listener		 new_xdg_decoration_listener;
static struct wl_listener		 activation_request_listener;

static struct wlr_xdg_activation_v1	*activation;

/* --- utility ------------------------------------------------------------- */

static uint32_t
now_msec(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
}

/* --- SHM management ------------------------------------------------------ */

/*
 * The init role.  As a VM guest's PID 1 this program mounts, switches
 * root and forks (guest.c); the child comes back into main() with the
 * wire and the pixel window already in hand and is the compositor from
 * there on — no memfd of its own, no SHM_CREATE (the VMM announced the
 * window before the guest existed), the bus a byte stream libbus
 * speaks as it does a socket.
 */
static int	guest;

static int
shm_setup(void)
{
	shm_size = BUS_SHM_REGION_SIZE;
	shm_memfd = memfd_create("scrotwmd-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (shm_memfd < 0)
		return (-1);

	if (ftruncate(shm_memfd, (off_t)shm_size) != 0) {
		close(shm_memfd);
		shm_memfd = -1;
		return (-1);
	}

	shm_base = mmap(NULL, (size_t)shm_size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, shm_memfd, 0);
	if (shm_base == MAP_FAILED) {
		close(shm_memfd);
		shm_memfd = -1;
		shm_base = NULL;
		return (-1);
	}

	return (0);
}

static void
shm_cleanup(void)
{
	if (shm_base != NULL && shm_base != MAP_FAILED)
		munmap(shm_base, (size_t)shm_size);
	shm_base = NULL;

	if (shm_memfd >= 0)
		close(shm_memfd);
	shm_memfd = -1;
}

/*
 * Send SHM_CREATE over bus with the memfd via SCM_RIGHTS.
 * Called once during setup, before switching to nonblocking.
 */
static int
send_shm_create(void)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHM_CREATE;
	msg.hdr.len = sizeof(msg.u.shm_create);
	msg.u.shm_create.shm_id = 1;
	msg.u.shm_create.size = shm_size;

	return (bus_conn_send_fd(&bus, &msg, shm_memfd));
}

/* --- bus message sending ------------------------------------------------- */

/*
 * The last spawn's workspace, until a toplevel takes it.  A window that
 * brings no activation token (an X11 app, through xwayland-satellite)
 * has only this to say where it was launched; the toplevel that does
 * bring one ended that spawn.
 */
static uint64_t		spawn_ws_left;

static int
send_surface_create(struct swd_surface *ss)
{
	struct bus_msg	msg;

	if (ss->type == SWD_SURFACE_XDG && ss->toplevel->parent == NULL) {
		if (ss->ws_hint == 0)
			ss->ws_hint = spawn_ws_left;
		spawn_ws_left = 0;
	}
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = ss->surface_id;
	msg.u.surface_create.width = ss->width;
	msg.u.surface_create.height = ss->height;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;
	msg.u.surface_create.ws_hint = ss->ws_hint;

	/*
	 * Transient parent: dialogs float on the compositor side, so
	 * it needs the relationship (spectrwm's WM_TRANSIENT_FOR).
	 */
	if (ss->type == SWD_SURFACE_XDG && ss->toplevel->parent != NULL) {
		struct swd_surface	*ps;

		wl_list_for_each(ps, &surfaces, link) {
			if (ps->type == SWD_SURFACE_XDG &&
			    ps->toplevel == ss->toplevel->parent) {
				msg.u.surface_create.parent_id =
				    ps->surface_id;
				break;
			}
		}
	}

	/*
	 * A layer surface goes up with the layer it committed: this
	 * runs from map, so current is settled.  The host places it by
	 * that and nothing else.
	 *
	 * Whether it takes the keyboard is the client's answer too, and
	 * the protocol has a word for it.  NONE means never, and a
	 * wallpaper means it — so the host is told, rather than left to
	 * assume every surface here wants the seat.  An xdg toplevel
	 * has no such refusal to make: it always takes input.
	 */
	if (ss->type == SWD_SURFACE_LAYER) {
		msg.u.surface_create.flags |=
		    BUS_CREATE_LAYER_SET(ss->layer_surface->current.layer);
		msg.u.surface_create.flags |= BUS_CREATE_KBD_SET(
		    ss->layer_surface->current.keyboard_interactive);
	} else {
		msg.u.surface_create.flags |=
		    BUS_CREATE_KBD_SET(BUS_CREATE_KBD_EXCLUSIVE);
	}

	wlr_log(WLR_DEBUG, "bus tx SURFACE_CREATE id=%llu %ux%u flags=0x%llx",
	    (unsigned long long)ss->surface_id,
	    ss->width, ss->height,
	    (unsigned long long)msg.u.surface_create.flags);

	return (bus_conn_send(&bus, &msg));
}

static struct wlr_surface *swd_get_wlr_surface(struct swd_surface *);

/*
 * A client activated a surface with a token.  Tokens minted by
 * bus_handle_spawn carry the target workspace in token->data; pin it
 * on the surface so SURFACE_CREATE forwards it.  The compositor
 * decides placement — this is transport, not policy.
 */
static void
activation_request_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	struct swd_surface	*ss;
	uint64_t		 hint;

	(void)listener;

	if (ev->token == NULL || ev->token->data == NULL)
		return;
	hint = (uint64_t)(uintptr_t)ev->token->data;

	wl_list_for_each(ss, &surfaces, link) {
		if (swd_get_wlr_surface(ss) == ev->surface) {
			if (ss->mapped)
				wlr_log(WLR_INFO, "activation after map "
				    "for surface %llu — ws hint ignored",
				    (unsigned long long)ss->surface_id);
			else {
				ss->ws_hint = hint;
				wlr_log(WLR_INFO,
				    "surface %llu spawn ws hint %llu",
				    (unsigned long long)ss->surface_id,
				    (unsigned long long)hint);
			}
			return;
		}
	}
	wlr_log(WLR_INFO, "activation token for unknown surface");
}

/*
 * Mint an activation token carrying the spawn's target workspace and
 * write its exportable name into buf (empty on failure).  The child
 * exports it as XDG_ACTIVATION_TOKEN; toolkits hand it back via
 * xdg_activation.activate at startup.
 */
static void
spawn_ws_token_mint(uint64_t ws, char *buf, size_t len)
{
	struct wlr_xdg_activation_token_v1	*token;
	const char				*name;

	buf[0] = '\0';
	if (activation == NULL || ws == 0)
		return;

	token = wlr_xdg_activation_token_v1_create(activation);
	if (token == NULL)
		return;

	token->data = (void *)(uintptr_t)ws;
	name = wlr_xdg_activation_token_v1_get_name(token);
	if (name == NULL || strlen(name) >= len) {
		wlr_log(WLR_ERROR, "spawn ws token mint failed");
		wlr_xdg_activation_token_v1_destroy(token);
		return;
	}
	snprintf(buf, len, "%s", name);
	wlr_log(WLR_INFO, "spawn ws token minted for ws %llu",
	    (unsigned long long)ws);
}

/*
 * Forward a client state request (F11 fullscreen, maximize,
 * minimize) to the compositor.  Transport only — the compositor
 * decides whether to honor it, and its answer comes back as
 * BUS_STATE_* flags in the next SURFACE_CONFIGURE.
 */
static int
send_surface_request(struct swd_surface *ss, uint64_t request,
    uint64_t value)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_REQUEST;
	msg.hdr.len = sizeof(msg.u.surface_request);
	msg.u.surface_request.surface_id = ss->surface_id;
	msg.u.surface_request.request = request;
	msg.u.surface_request.value = value;

	wlr_log(WLR_INFO, "bus tx SURFACE_REQUEST id=%llu req=%llu val=%llu",
	    (unsigned long long)ss->surface_id,
	    (unsigned long long)request, (unsigned long long)value);

	return (bus_conn_send(&bus, &msg));
}

/*
 * A menu here opened or closed (wl_menu.h): dom0 says a press outside
 * this session's windows only to a session that said one is open
 * (BUS_MINOR_MENU).
 */
static void
menu_changed(int open)
{
	struct bus_msg	msg;

	if (!bus.handshake_done || bus.peer_minor < BUS_MINOR_MENU)
		return;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_MENU;
	msg.hdr.len = sizeof(msg.u.menu);
	msg.u.menu.open = open ? 1 : 0;
	wlr_log(WLR_INFO, "bus tx MENU open=%d", open ? 1 : 0);
	if (bus_conn_send(&bus, &msg) != 0)
		wlr_log(WLR_ERROR, "bus tx MENU failed");
}

static void
toplevel_handle_request_fullscreen(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;
	int			 want;

	(void)data;
	ss = wl_container_of(listener, ss, request_fullscreen);
	want = ss->toplevel->requested.fullscreen ? 1 : 0;

	if (ss->mapped)
		(void)send_surface_request(ss, BUS_REQ_FULLSCREEN,
		    (uint64_t)want);
	else
		ss->pending_fullscreen = want;
}

static void
toplevel_handle_request_maximize(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;
	int			 want;

	(void)data;
	ss = wl_container_of(listener, ss, request_maximize);
	want = ss->toplevel->requested.maximized ? 1 : 0;

	if (ss->mapped)
		(void)send_surface_request(ss, BUS_REQ_MAXIMIZE,
		    (uint64_t)want);
	else
		ss->pending_maximize = want;
}

static void
toplevel_handle_request_minimize(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	(void)data;
	ss = wl_container_of(listener, ss, request_minimize);

	/* Minimize before map makes no sense — forward mapped only. */
	if (ss->mapped)
		(void)send_surface_request(ss, BUS_REQ_MINIMIZE, 1);
}

/*
 * Send the surface's current title and app_id.  Called on map and on
 * every set_title/set_app_id — the compositor needs both for the bar,
 * window search, and quirk matching.
 */
static int
send_surface_meta(struct swd_surface *ss)
{
	struct bus_msg	 msg;
	const char	*title, *app_id;

	if (ss->type != SWD_SURFACE_XDG || ss->toplevel == NULL)
		return (0);

	title = ss->toplevel->title;
	app_id = ss->toplevel->app_id;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_META;
	msg.hdr.len = sizeof(msg.u.surface_meta);
	msg.u.surface_meta.surface_id = ss->surface_id;
	if (title != NULL)
		snprintf(msg.u.surface_meta.title,
		    sizeof(msg.u.surface_meta.title), "%s", title);
	if (app_id != NULL)
		snprintf(msg.u.surface_meta.app_id,
		    sizeof(msg.u.surface_meta.app_id), "%s", app_id);

	wlr_log(WLR_DEBUG, "bus tx SURFACE_META id=%llu title='%s' app='%s'",
	    (unsigned long long)ss->surface_id,
	    msg.u.surface_meta.title, msg.u.surface_meta.app_id);

	return (bus_conn_send(&bus, &msg));
}

static int
send_frame_damage(uint32_t width, uint32_t height, uint32_t stride,
    uint64_t off)
{
	static int	first = 1;
	struct bus_msg	msg;
	int		rv;

	/*
	 * On the GPU device the frame reaches the window by its flush.  The
	 * guest's driver queues the transfer and the flush with no fence and
	 * waits for no answer; they are done when DIRTYFB returns only
	 * because the VMM serves the queue on the vcpu that notified, under
	 * its lock (vmm/virtio_gpu.c).  A VMM serving it on another thread
	 * would let FRAME_DAMAGE outrun the copy.
	 */
	if (guest_card >= 0 && gkms_flush(guest_card) != 0)
		return (-1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_FRAME_DAMAGE;
	msg.hdr.len = sizeof(msg.u.frame_damage);
	msg.u.frame_damage.buf_offset = off;
	msg.u.frame_damage.width = width;
	msg.u.frame_damage.height = height;
	msg.u.frame_damage.stride = stride;

	wlr_log(WLR_DEBUG, "bus tx FRAME_DAMAGE %ux%u stride=%u",
	    width, height, stride);

	rv = bus_conn_send(&bus, &msg);

	/*
	 * A black session with no log trail cost days once.  Log the
	 * first frame (proof the readback path works) and every send
	 * failure.
	 */
	if (first && rv == 0) {
		first = 0;
		wlr_log(WLR_INFO, "first frame sent %ux%u stride=%u",
		    width, height, stride);
	}
	if (rv != 0)
		wlr_log(WLR_ERROR, "FRAME_DAMAGE send failed");

	return (rv);
}

static int
send_surface_destroy(struct swd_surface *ss)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DESTROY;
	msg.hdr.len = sizeof(msg.u.surface_destroy);
	msg.u.surface_destroy.surface_id = ss->surface_id;

	wlr_log(WLR_DEBUG, "bus tx SURFACE_DESTROY id=%llu",
	    (unsigned long long)ss->surface_id);

	return (bus_conn_send(&bus, &msg));
}

/* --- surface helpers ----------------------------------------------------- */

static struct wlr_surface *
swd_get_wlr_surface(struct swd_surface *ss)
{
	switch (ss->type) {
	case SWD_SURFACE_XDG:
		if (ss->toplevel != NULL && ss->toplevel->base != NULL)
			return (ss->toplevel->base->surface);
		break;
	case SWD_SURFACE_LAYER:
		if (ss->layer_surface != NULL)
			return (ss->layer_surface->surface);
		break;
	}
	return (NULL);
}

static struct swd_surface *
surface_find(uint64_t surface_id)
{
	struct swd_surface	*ss;

	wl_list_for_each(ss, &surfaces, link) {
		if (ss->surface_id == surface_id)
			return (ss);
	}
	return (NULL);
}

static int
has_mapped_surfaces(void)
{
	return (mapped_count > 0);
}

/* --- xdg toplevel lifecycle ---------------------------------------------- */

/*
 * Watch for the commit that acks the last bus configure.  Log the
 * committed size against the configured size and, when they differ,
 * re-send the configure up to SWD_CFG_RETRY_MAX times.
 *
 * GTK clients that receive a resize while still realizing the window
 * (gvim, Firefox during startup) ack it but keep their initial size
 * until another configure arrives — which in a tiling session may be
 * never.  Each retry is gated on the previous configure being acked,
 * so the loop is bounded: a client that deliberately commits smaller
 * (CSD geometry deltas) gets a few repeats and its answer stands.
 */
#define SWD_CFG_RETRY_MAX	3

static void
surface_check_configure(struct swd_surface *ss)
{
	uint32_t	cw, ch;

	if (!ss->cfg_pending || !ss->mapped || ss->type != SWD_SURFACE_XDG)
		return;

	/* Wait for the commit that acks our configure serial. */
	if (ss->toplevel->base->current.configure_serial < ss->cfg_serial)
		return;

	cw = (uint32_t)ss->toplevel->base->current.geometry.width;
	ch = (uint32_t)ss->toplevel->base->current.geometry.height;
	if (cw == 0)
		return;

	ss->cfg_pending = 0;
	wlr_log(WLR_INFO, "surface %llu committed %ux%u (configured %ux%u)",
	    (unsigned long long)ss->surface_id, cw, ch, ss->cfg_w, ss->cfg_h);

	if (cw == ss->cfg_w && ch == ss->cfg_h)
		return;

	if (ss->cfg_retried < SWD_CFG_RETRY_MAX &&
	    ss->toplevel->base->initialized) {
		ss->cfg_retried++;
		wlr_log(WLR_INFO,
		    "surface %llu resending configure %ux%u (try %d)",
		    (unsigned long long)ss->surface_id,
		    ss->cfg_w, ss->cfg_h, ss->cfg_retried);
		ss->cfg_serial = wlr_xdg_toplevel_set_size(ss->toplevel,
		    (int32_t)ss->cfg_w, (int32_t)ss->cfg_h);
		ss->cfg_pending = 1;
	} else if (ss->cfg_retried >= SWD_CFG_RETRY_MAX) {
		wlr_log(WLR_INFO, "surface %llu keeps %ux%u "
		    "(configured %ux%u) — client's choice stands",
		    (unsigned long long)ss->surface_id,
		    cw, ch, ss->cfg_w, ss->cfg_h);
	}
}

static void
toplevel_handle_commit(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	(void)data;
	ss = wl_container_of(listener, ss, commit);

	surface_check_configure(ss);

	/*
	 * Initial commit: send configure with 0x0 so the client picks
	 * its own size.  Scene graph handles compositing on frame.
	 */
	if (ss->type == SWD_SURFACE_XDG &&
	    ss->toplevel->base->initial_commit &&
	    ss->toplevel->base->initialized) {
		wlr_xdg_toplevel_set_size(ss->toplevel, 0, 0);
		/* Apply deferred decoration mode. */
		if (ss->decoration != NULL)
			wlr_xdg_toplevel_decoration_v1_set_mode(
			    ss->decoration,
			    WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void
toplevel_handle_map(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;
	struct wlr_surface	*surface;

	ss = wl_container_of(listener, ss, map);
	surface = swd_get_wlr_surface(ss);
	if (surface == NULL)
		return;

	/*
	 * Use XDG window geometry if available — this is the window
	 * rectangle excluding CSD shadows/borders per the xdg_shell
	 * spec.  Fall back to buffer dimensions for non-XDG surfaces
	 * or clients that don't set window geometry.
	 */
	if (ss->type == SWD_SURFACE_XDG &&
	    ss->toplevel->base->current.geometry.width > 0 &&
	    ss->toplevel->base->current.geometry.height > 0) {
		ss->width = (uint32_t)
		    ss->toplevel->base->current.geometry.width;
		ss->height = (uint32_t)
		    ss->toplevel->base->current.geometry.height;
	} else {
		ss->width = (uint32_t)surface->current.buffer_width;
		ss->height = (uint32_t)surface->current.buffer_height;
	}

	if (ss->width == 0 || ss->height == 0) {
		ss->width = ss->width ? ss->width : DEFAULT_WIDTH;
		ss->height = ss->height ? ss->height : DEFAULT_HEIGHT;
	}

	/* Reject absurd dimensions from malicious clients. */
	if (ss->width > BUS_SURFACE_MAX_DIM ||
	    ss->height > BUS_SURFACE_MAX_DIM) {
		wlr_log(WLR_ERROR, "surface %llu dimensions %ux%u exceed max",
		    (unsigned long long)ss->surface_id,
		    ss->width, ss->height);
		return;
	}

	ss->mapped = 1;
	mapped_count++;

	/* Kick-start frame cycle if this is the first mapped surface. */
	if (mapped_count == 1 && headless_output != NULL)
		wlr_output_schedule_frame(headless_output);

	/* Create scene tree node for compositing + frame-done callbacks. */
	if (ss->type == SWD_SURFACE_XDG)
		ss->scene_tree = wlr_scene_xdg_surface_create(
		    surface_tree, ss->toplevel->base);
	else
		ss->scene_tree = wlr_scene_subsurface_tree_create(
		    surface_tree, surface);
	if (ss->scene_tree != NULL)
		ss->scene_tree->node.data = ss;

	wlr_log(WLR_INFO, "surface %llu mapped %ux%u",
	    (unsigned long long)ss->surface_id, ss->width, ss->height);

	if (send_surface_create(ss) != 0) {
		wlr_log(WLR_ERROR, "bus send create failed for surface %llu",
		    (unsigned long long)ss->surface_id);
		return;
	}

	/* Initial title/app_id — clients usually set them before map. */
	(void)send_surface_meta(ss);

	/* Flush state requests that arrived before map (mpv --fs). */
	if (ss->pending_fullscreen >= 0) {
		(void)send_surface_request(ss, BUS_REQ_FULLSCREEN,
		    (uint64_t)ss->pending_fullscreen);
		ss->pending_fullscreen = -1;
	}
	if (ss->pending_maximize >= 0) {
		(void)send_surface_request(ss, BUS_REQ_MAXIMIZE,
		    (uint64_t)ss->pending_maximize);
		ss->pending_maximize = -1;
	}

	/*
	 * The seat in here follows the host's ENTER and LEAVE and
	 * nothing else.  This used to hand an exclusive layer surface
	 * the keyboard on map, which is the host's decision to make:
	 * the interactivity now travels with SURFACE_CREATE and the
	 * host answers with an ENTER when it agrees.  Taking it locally
	 * meant a guest surface the host had refused -- on a workspace
	 * no region shows, say -- still held this seat, so every key
	 * the host went on forwarding for the surface the user could
	 * see was delivered to the one they could not.  It also skipped
	 * the xkb state reset that bus_handle_enter does, leaving
	 * modifiers latched from the surface before it.
	 */
}

static void
toplevel_handle_unmap(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	ss = wl_container_of(listener, ss, unmap);
	ss->mapped = 0;
	mapped_count--;

	/* Do not leave the pointer pointing at a surface that is going away. */
	if (ptr_ss == ss)
		ptr_ss = NULL;

	if (ss->scene_tree != NULL) {
		wlr_scene_node_destroy(&ss->scene_tree->node);
		ss->scene_tree = NULL;
	}

	wlr_log(WLR_INFO, "surface %llu unmapped",
	    (unsigned long long)ss->surface_id);

	if (send_surface_destroy(ss) != 0)
		wlr_log(WLR_ERROR, "bus send destroy failed for surface %llu",
		    (unsigned long long)ss->surface_id);
}

static void
toplevel_handle_destroy(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	ss = wl_container_of(listener, ss, destroy);

	if (ss->mapped) {
		ss->mapped = 0;
		mapped_count--;
		if (send_surface_destroy(ss) != 0)
			wlr_log(WLR_ERROR, "bus send destroy failed for "
			    "surface %llu",
			    (unsigned long long)ss->surface_id);
	}

	wl_list_remove(&ss->map.link);
	wl_list_remove(&ss->unmap.link);
	wl_list_remove(&ss->commit.link);
	wl_list_remove(&ss->destroy.link);
	wl_list_remove(&ss->set_title.link);
	wl_list_remove(&ss->set_app_id.link);
	wl_list_remove(&ss->request_fullscreen.link);
	wl_list_remove(&ss->request_maximize.link);
	wl_list_remove(&ss->request_minimize.link);
	wl_list_remove(&ss->link);

	if (ss->scene_tree != NULL)
		wlr_scene_node_destroy(&ss->scene_tree->node);

	wlr_log(WLR_INFO, "surface %llu destroyed",
	    (unsigned long long)ss->surface_id);

	free(ss);
}

static void
toplevel_handle_set_title(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	(void)data;
	ss = wl_container_of(listener, ss, set_title);
	if (ss->mapped)
		(void)send_surface_meta(ss);
}

static void
toplevel_handle_set_app_id(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	(void)data;
	ss = wl_container_of(listener, ss, set_app_id);
	if (ss->mapped)
		(void)send_surface_meta(ss);
}

static void
new_xdg_decoration_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel_decoration_v1	*d = data;
	struct swd_surface			*ss;

	(void)listener;

	/*
	 * Stash the decoration object.  set_mode() calls
	 * wlr_xdg_surface_schedule_configure() which asserts
	 * initialized.  The surface is not initialized until the
	 * first client commit — defer set_mode to the commit handler.
	 */
	ss = d->toplevel->base->data;
	if (ss != NULL)
		ss->decoration = d;
}

static void
new_toplevel_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel	*toplevel = data;
	struct swd_surface	*ss;

	ss = calloc(1, sizeof(*ss));
	if (ss == NULL) {
		wlr_log(WLR_ERROR, "calloc swd_surface failed");
		return;
	}

	ss->surface_id = next_surface_id++;
	if (next_surface_id == 0)
		next_surface_id = 1;	/* 0 is invalid per protocol */
	ss->type = SWD_SURFACE_XDG;
	ss->toplevel = toplevel;
	toplevel->base->data = ss;

	ss->map.notify = toplevel_handle_map;
	wl_signal_add(&toplevel->base->surface->events.map, &ss->map);

	ss->unmap.notify = toplevel_handle_unmap;
	wl_signal_add(&toplevel->base->surface->events.unmap, &ss->unmap);

	ss->commit.notify = toplevel_handle_commit;
	wl_signal_add(&toplevel->base->surface->events.commit, &ss->commit);

	ss->destroy.notify = toplevel_handle_destroy;
	wl_signal_add(&toplevel->events.destroy, &ss->destroy);

	ss->set_title.notify = toplevel_handle_set_title;
	wl_signal_add(&toplevel->events.set_title, &ss->set_title);

	ss->set_app_id.notify = toplevel_handle_set_app_id;
	wl_signal_add(&toplevel->events.set_app_id, &ss->set_app_id);

	ss->pending_fullscreen = -1;
	ss->pending_maximize = -1;
	ss->request_fullscreen.notify = toplevel_handle_request_fullscreen;
	wl_signal_add(&toplevel->events.request_fullscreen,
	    &ss->request_fullscreen);
	ss->request_maximize.notify = toplevel_handle_request_maximize;
	wl_signal_add(&toplevel->events.request_maximize,
	    &ss->request_maximize);
	ss->request_minimize.notify = toplevel_handle_request_minimize;
	wl_signal_add(&toplevel->events.request_minimize,
	    &ss->request_minimize);

	wl_list_insert(&surfaces, &ss->link);

	wlr_log(WLR_INFO, "new toplevel, assigned surface id %llu",
	    (unsigned long long)ss->surface_id);
}

/*
 * A menu: its own scene tree under its parent's, so it is drawn in the
 * frame the host reads back and the pointer's hit test finds it.  A
 * toplevel's base->data is its swd_surface, a popup's its tree.
 */
struct swd_popup {
	struct wlr_xdg_popup	*popup;
	struct wl_listener	 commit;
	struct wl_listener	 tree_gone;
	struct wl_listener	 destroy;
};

/*
 * On the initial commit the popup has its configure, or it never maps
 * (wlroots sends none of its own), placed inside its toplevel's window:
 * the host shows that window's region alone.
 */
static void
popup_handle_commit(struct wl_listener *listener, void *data)
{
	struct swd_popup	*sp;
	struct wlr_xdg_surface	*top;
	struct wlr_box		 box;

	(void)data;
	sp = wl_container_of(listener, sp, commit);
	if (!sp->popup->base->initial_commit)
		return;

	top = sp->popup->base;
	while (top != NULL && top->role == WLR_XDG_SURFACE_ROLE_POPUP)
		top = top->popup->parent != NULL ?
		    wlr_xdg_surface_try_from_wlr_surface(top->popup->parent) :
		    NULL;
	if (top != NULL) {
		box = top->current.geometry;	/* surface-local */
		if (box.width > 0 && box.height > 0) {
			wlr_xdg_popup_unconstrain_from_box(sp->popup, &box);
			return;
		}
	}
	wlr_xdg_surface_schedule_configure(sp->popup->base);
}

/* Its tree went with its parent's: no child menu finds it any more. */
static void
popup_handle_tree_gone(struct wl_listener *listener, void *data)
{
	struct swd_popup	*sp;

	(void)data;
	sp = wl_container_of(listener, sp, tree_gone);
	sp->popup->base->data = NULL;
	wl_list_remove(&sp->tree_gone.link);
	wl_list_init(&sp->tree_gone.link);
}

static void
popup_handle_destroy(struct wl_listener *listener, void *data)
{
	struct swd_popup	*sp;

	(void)data;
	sp = wl_container_of(listener, sp, destroy);
	wl_list_remove(&sp->commit.link);
	wl_list_remove(&sp->tree_gone.link);
	wl_list_remove(&sp->destroy.link);
	free(sp);
}

static void
new_popup_handler(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_popup	*popup = data;
	struct wlr_xdg_surface	*parent;
	struct wlr_scene_tree	*parent_tree, *tree;
	struct swd_surface	*ss;
	struct swd_popup	*sp;

	(void)listener;
	parent = popup->parent != NULL ?
	    wlr_xdg_surface_try_from_wlr_surface(popup->parent) : NULL;
	if (parent == NULL || parent->data == NULL)
		return;
	if (parent->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
		ss = parent->data;
		parent_tree = ss->scene_tree;
	} else
		parent_tree = parent->data;
	if (parent_tree == NULL)
		return;

	if ((sp = calloc(1, sizeof(*sp))) == NULL) {
		wlr_log(WLR_ERROR, "popup: calloc failed");
		return;
	}
	if ((tree = wlr_scene_xdg_surface_create(parent_tree,
	    popup->base)) == NULL) {
		free(sp);
		return;
	}
	popup->base->data = tree;
	sp->popup = popup;
	sp->commit.notify = popup_handle_commit;
	wl_signal_add(&popup->base->surface->events.commit, &sp->commit);
	sp->tree_gone.notify = popup_handle_tree_gone;
	wl_signal_add(&tree->node.events.destroy, &sp->tree_gone);
	sp->destroy.notify = popup_handle_destroy;
	wl_signal_add(&popup->events.destroy, &sp->destroy);
}

/* --- layer shell lifecycle ----------------------------------------------- */

/*
 * Layer shell commit handler.  On initial commit, configure the surface
 * to fill the headless output width.  Scene graph handles compositing.
 */
static void
layer_handle_commit(struct wl_listener *listener, void *data)
{
	struct swd_surface		*ss;
	struct wlr_layer_surface_v1	*ls;

	(void)data;
	ss = wl_container_of(listener, ss, commit);
	ls = ss->layer_surface;

	if (!ls->initial_commit)
		return;

	/*
	 * Configure: full output width, client-requested height.
	 * If height is 0, the client fills both dimensions.
	 */
	{
		uint32_t	w, h;

		w = (headless_output != NULL) ?
		    (uint32_t)headless_output->width : DEFAULT_WIDTH;
		h = ls->pending.desired_height;
		if (h == 0)
			h = (headless_output != NULL) ?
			    (uint32_t)headless_output->height : DEFAULT_HEIGHT;

		wlr_layer_surface_v1_configure(ls, w, h);
	}
}

static void
layer_handle_destroy(struct wl_listener *listener, void *data)
{
	struct swd_surface	*ss;

	(void)data;
	ss = wl_container_of(listener, ss, destroy);

	if (ss->mapped) {
		ss->mapped = 0;
		mapped_count--;
		if (send_surface_destroy(ss) != 0)
			wlr_log(WLR_ERROR, "bus send destroy failed for "
			    "layer surface %llu",
			    (unsigned long long)ss->surface_id);
	}

	wl_list_remove(&ss->map.link);
	wl_list_remove(&ss->unmap.link);
	wl_list_remove(&ss->commit.link);
	wl_list_remove(&ss->destroy.link);
	wl_list_remove(&ss->link);

	if (ss->scene_tree != NULL)
		wlr_scene_node_destroy(&ss->scene_tree->node);

	wlr_log(WLR_INFO, "layer surface %llu destroyed",
	    (unsigned long long)ss->surface_id);

	free(ss);
}

static void
new_layer_surface_handler(struct wl_listener *listener, void *data)
{
	struct wlr_layer_surface_v1	*ls = data;
	struct swd_surface		*ss;

	(void)listener;

	/* Assign the headless output if the client didn't specify one. */
	if (ls->output == NULL)
		ls->output = headless_output;

	ss = calloc(1, sizeof(*ss));
	if (ss == NULL) {
		wlr_log(WLR_ERROR, "calloc layer swd_surface failed");
		wlr_layer_surface_v1_destroy(ls);
		return;
	}

	ss->surface_id = next_surface_id++;
	if (next_surface_id == 0)
		next_surface_id = 1;
	ss->type = SWD_SURFACE_LAYER;
	ss->layer_surface = ls;

	ss->map.notify = toplevel_handle_map;
	wl_signal_add(&ls->surface->events.map, &ss->map);

	ss->unmap.notify = toplevel_handle_unmap;
	wl_signal_add(&ls->surface->events.unmap, &ss->unmap);

	ss->commit.notify = layer_handle_commit;
	wl_signal_add(&ls->surface->events.commit, &ss->commit);

	ss->destroy.notify = layer_handle_destroy;
	wl_signal_add(&ls->events.destroy, &ss->destroy);

	wl_list_insert(&surfaces, &ss->link);

	wlr_log(WLR_INFO, "new layer surface, assigned surface id %llu "
	    "(layer=%d kb_interactive=%d)",
	    (unsigned long long)ss->surface_id,
	    ls->pending.layer,
	    ls->pending.keyboard_interactive);
}

/* --- bus input handling --------------------------------------------------- */

static void
bus_handle_key(struct bus_msg *msg)
{
	static int	said;

	/*
	 * Once, the first time: the host forwards keycodes and no
	 * keymap, so what a client makes of them is the guest's own
	 * business and cannot be asserted from outside — but that a
	 * keycode arrived at all can be, and without this line nothing
	 * proves the input path reaches the guest.
	 */
	if (!said) {
		said = 1;
		wlr_log(WLR_INFO, "first key from the host: keycode %u",
		    (unsigned)msg->u.key.keycode);
	}

	struct wlr_keyboard_modifiers	 mods;
	uint32_t			 keycode, state;

	keycode = (uint32_t)msg->u.key.keycode;
	state = (msg->u.key.state == BUS_KEY_PRESSED) ?
	    WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;

	/* No keymap, no key: nothing could interpret it. */
	if (bus_keyboard.xkb_state == NULL)
		return;

	/*
	 * Update the xkb state machine so modifier keys (Ctrl, Shift,
	 * Alt) are tracked.  Without this, clients see raw keycodes
	 * without modifiers applied.
	 */
	xkb_state_update_key(bus_keyboard.xkb_state,
	    keycode + 8,	/* evdev → xkb offset */
	    state == WL_KEYBOARD_KEY_STATE_PRESSED ?
	    XKB_KEY_DOWN : XKB_KEY_UP);

	mods.depressed = xkb_state_serialize_mods(bus_keyboard.xkb_state,
	    XKB_STATE_MODS_DEPRESSED);
	mods.latched = xkb_state_serialize_mods(bus_keyboard.xkb_state,
	    XKB_STATE_MODS_LATCHED);
	mods.locked = xkb_state_serialize_mods(bus_keyboard.xkb_state,
	    XKB_STATE_MODS_LOCKED);
	mods.group = xkb_state_serialize_layout(bus_keyboard.xkb_state,
	    XKB_STATE_LAYOUT_EFFECTIVE);

	wlr_seat_keyboard_notify_modifiers(seat, &mods);
	wlr_seat_keyboard_notify_key(seat, now_msec(), keycode, state);
}

/* The pointer off this session's windows: no surface has it. */
static void
pointer_drop(void)
{
	ptr_ss = NULL;
	if (wl_menu_held())
		return;		/* the press's surface keeps it */
	wlr_seat_pointer_notify_clear_focus(seat);
	wlr_seat_pointer_notify_frame(seat);
}

/*
 * The host's pointer on none of this session's windows; with press, a
 * press there: an open menu closes (wl_menu_press), as it does on a
 * press over another program here.
 */
static void
pointer_outside(int press)
{
	if (press)
		wl_menu_press(NULL);
	pointer_drop();
}

/*
 * Deliver a host pointer position to the client under it, at correct
 * surface-local coordinates.
 *
 * The host sends coordinates relative to the window it tiled: the xdg
 * WINDOW GEOMETRY, whose top-left is where the surface's scene tree
 * sits (wlr_scene_xdg_surface_create puts the node at the geometry
 * origin, not the buffer origin).  wlr_seat_pointer_notify_motion,
 * though, wants SURFACE-local coordinates -- the buffer's own frame --
 * and the two differ by the geometry offset a CSD client (firefox,
 * GTK) leaves for its shadow.  Handing the geometry-local pair straight
 * to notify_motion put every click that offset too high; on firefox,
 * about a title-bar's worth.
 *
 * So map the geometry-local point back into the scene and hit-test it,
 * exactly as the host's own compositor does with a real pointer: the
 * node's layout position plus the incoming offset is the scene point,
 * wlr_scene_node_at finds the surface there (subsurface included) and
 * returns the coordinates in that surface's own frame, which is what
 * the seat wants.  One path for every guest surface, CSD or not.
 *
 * The window is the one the host's pointer is over, named in the
 * message, not the one the host's ENTER gave the keys: the host sends
 * a motion onto another window before that window's ENTER, so the
 * motion was mapped onto the window left, and the window under the
 * pointer had no enter until the next motion.  Surface 0 is none of
 * this session's windows: the host's pointer is off them all, a press
 * with it a press outside them (bus_msg.h).
 */
/*
 * The surface a held press went to (Wayland's implicit grab): the
 * drag's motion and the release go to it, wherever the host's pointer
 * is; NULL with no button held, or with its surface gone.  The host
 * sends the drag and the release to the press's window (swm-wl
 * press_to); here, within it, the press's surface keeps them, not the
 * one under the pointer.
 */
static struct wlr_scene_node	*press_node;
static struct wl_listener	 press_node_gone;

static void
press_node_clear(void)
{
	if (press_node == NULL)
		return;
	wl_list_remove(&press_node_gone.link);
	press_node = NULL;
}

static void
press_node_destroyed(struct wl_listener *l, void *data)
{
	(void)l;
	(void)data;
	press_node_clear();
}

static void
press_node_set(struct wlr_scene_node *node)
{
	press_node_clear();
	press_node = node;
	press_node_gone.notify = press_node_destroyed;
	wl_signal_add(&node->events.destroy, &press_node_gone);
}

/* A held press's drag or release, to its surface: 1 if it went. */
static int
press_drag(double px, double py, int has_button, uint32_t button,
    uint32_t state)
{
	int	lx, ly;

	if (press_node == NULL || wl_menu_held() == 0 ||
	    !wlr_scene_node_coords(press_node, &lx, &ly))
		return (0);
	wlr_seat_pointer_notify_motion(seat, now_msec(), px - lx, py - ly);
	if (has_button)
		wlr_seat_pointer_notify_button(seat, now_msec(), button, state);
	wlr_seat_pointer_notify_frame(seat);
	return (1);
}

static void
pointer_deliver(uint64_t surface_id, double gx, double gy, int has_button,
    uint32_t button, uint32_t state)
{
	struct swd_surface		*ss;
	struct wlr_scene_node		*node;
	struct wlr_scene_buffer		*sbuf;
	struct wlr_scene_surface	*ssurf;
	int				 nx, ny;
	double				 sx, sy;

	if (surface_id == 0) {
		/* Once a menu at most (swm-wl bus_session_press_outside). */
		if (has_button && state == WL_POINTER_BUTTON_STATE_PRESSED)
			wlr_log(WLR_INFO, "bus rx a press outside, button %u",
			    button);
		pointer_outside(has_button &&
		    state == WL_POINTER_BUTTON_STATE_PRESSED);
		return;
	}
	ss = surface_find(surface_id);
	if (ss == NULL || !ss->mapped || ss->scene_tree == NULL)
		return;
	if (!wlr_scene_node_coords(&ss->scene_tree->node, &nx, &ny))
		return;
	ptr_ss = ss;

	if (press_drag((double)nx + gx, (double)ny + gy, has_button, button,
	    state))
		return;
	node = wlr_scene_node_at(&scene->tree.node,
	    (double)nx + gx, (double)ny + gy, &sx, &sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
		wlr_seat_pointer_notify_clear_focus(seat);
		wlr_seat_pointer_notify_frame(seat);
		return;
	}
	sbuf = wlr_scene_buffer_from_node(node);
	ssurf = wlr_scene_surface_try_from_buffer(sbuf);
	if (ssurf == NULL) {
		wlr_seat_pointer_notify_clear_focus(seat);
		wlr_seat_pointer_notify_frame(seat);
		return;
	}

	/* The enter is idempotent; past an open menu's grab (wl_menu.h). */
	wl_menu_pointer_enter(ssurf->surface, sx, sy);
	wlr_seat_pointer_notify_motion(seat, now_msec(), sx, sy);
	if (has_button && state == WL_POINTER_BUTTON_STATE_PRESSED) {
		wl_menu_press(ssurf->surface);
		if (wl_menu_held() == 0)
			press_node_set(node);	/* the first button down */
	}
	if (has_button)
		wlr_seat_pointer_notify_button(seat, now_msec(), button, state);
	wlr_seat_pointer_notify_frame(seat);
}

static void
bus_handle_pointer(struct bus_msg *msg)
{
	uint32_t	button, state;

	button = (uint32_t)msg->u.pointer.button;

	if (button == 0) {
		pointer_deliver(msg->u.pointer.surface_id,
		    (double)msg->u.pointer.x,
		    (double)msg->u.pointer.y, 0, 0, 0);
	} else {
		state = (msg->u.pointer.state == BUS_BTN_PRESSED) ?
		    WL_POINTER_BUTTON_STATE_PRESSED :
		    WL_POINTER_BUTTON_STATE_RELEASED;
		pointer_deliver(msg->u.pointer.surface_id,
		    (double)msg->u.pointer.x,
		    (double)msg->u.pointer.y, 1, button, state);
		/*
		 * Counted once delivered, wherever it went: a press goes
		 * to the surface the pointer is on, a release where the
		 * held press's way says.  Surface 0's press is the host's
		 * elsewhere, none held here.
		 */
		if (msg->u.pointer.surface_id != 0)
			wl_menu_button(
			    state == WL_POINTER_BUTTON_STATE_PRESSED);
		if (wl_menu_held() == 0)
			press_node_clear();
	}
}

static void
bus_handle_enter(struct bus_msg *msg)
{
	struct swd_surface		*ss;
	struct wlr_surface		*surface;
	struct wlr_keyboard_modifiers	 mods;
	struct xkb_state		*fresh;

	ss = surface_find(msg->u.enter_leave.surface_id);
	if (ss == NULL || !ss->mapped)
		return;

	surface = swd_get_wlr_surface(ss);
	if (surface == NULL)
		return;

	/*
	 * Reset the XKB state machine.  The compositor tracks
	 * which keys are pressed/released and forwards them over
	 * the bus, but a focus change can race with key events:
	 * a key-down might reach us just before a surface destroy,
	 * and the corresponding key-up goes to the compositor's
	 * local seat instead.  That leaves our xkb_state with a
	 * permanently stuck modifier.  Fresh state on every ENTER
	 * guarantees no stale keys bleed across focus changes.
	 */
	fresh = bus_keyboard.keymap != NULL ?
	    xkb_state_new(bus_keyboard.keymap) : NULL;
	if (fresh != NULL) {
		xkb_state_unref(bus_keyboard.xkb_state);
		bus_keyboard.xkb_state = fresh;
	}

	/*
	 * Keyboard focus: the host's to give, so set past any grab.  An
	 * open menu's grab ignores an enter (xdg_keyboard_grab_enter), so
	 * the keys stayed with the menu's window after the host focused
	 * another; the grab still forwards them to the focused surface
	 * (xdg_keyboard_grab_key).  The menu stays open, and has the keys
	 * again when its window is entered again.
	 */
	memset(&mods, 0, sizeof(mods));
	wlr_seat_keyboard_enter(seat, surface, NULL, 0, &mods);
}

static void
bus_handle_leave(struct bus_msg *msg)
{
	wlr_seat_keyboard_clear_focus(seat);	/* past any grab, as an enter */
	/*
	 * The pointer leaves with the keys only from the window it is on:
	 * the host sends the motion onto the next window before this
	 * window's LEAVE.
	 */
	if (ptr_ss == NULL ||
	    ptr_ss != surface_find(msg->u.enter_leave.surface_id))
		return;
	pointer_drop();
}

static void
bus_handle_scroll(struct bus_msg *msg)
{
	double	delta;
	int64_t	d;

	d = (int64_t)msg->u.scroll.delta;
	delta = (double)d / 256.0;

	wlr_seat_pointer_notify_axis(seat, now_msec(),
	    (enum wl_pointer_axis)msg->u.scroll.orientation,
	    delta,
	    (int32_t)(int64_t)msg->u.scroll.delta_discrete,
	    (enum wl_pointer_axis_source)msg->u.scroll.source,
	    WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
	wlr_seat_pointer_notify_frame(seat);
}

/*
 * Set the headless output to exactly ow x oh.  The primary caller is
 * OUTPUT_SIZE from the compositor (the real screen size, sent at
 * launch and on output changes); headless_output_grow() routes here
 * for surface configures that exceed the current output as a
 * fallback.
 *
 * Clamps to what fits in the SHM region: the frame readback path
 * copies stride*height bytes, and an output larger than SHM would
 * silently stop frames with no recovery path.
 *
 * Returns 0 when the output was resized (possibly height-clamped to
 * SHM capacity) or already had exactly this size, -1 when no usable
 * output size fits or the commit failed.
 */
static int
headless_output_set(int ow, int oh)
{
	struct wlr_output_state	 ostate;
	uint64_t		 frame_bytes;

	if (headless_output == NULL)
		return (-1);
	if (headless_output->width == ow && headless_output->height == oh)
		return (0);

	/* Reject if the resulting frame would exceed SHM. */
	frame_bytes = (uint64_t)ow * (uint64_t)oh * 4;
	if (frame_bytes > shm_size) {
		wlr_log(WLR_ERROR, "resize %dx%d exceeds shm region "
		    "(%llu bytes), clamping",
		    ow, oh, (unsigned long long)shm_size);
		/* Clamp to the largest output that fits. */
		oh = (int)(shm_size / ((uint64_t)ow * 4));
		if (oh < 1) {
			wlr_log(WLR_ERROR,
			    "cannot fit any output in shm region");
			return (-1);
		}
	}

	wlr_output_state_init(&ostate);
	wlr_output_state_set_custom_mode(&ostate, ow, oh, 60000);
	if (!wlr_output_commit_state(headless_output, &ostate)) {
		wlr_log(WLR_ERROR, "headless output resize failed");
		wlr_output_state_finish(&ostate);
		return (-1);
	}
	wlr_output_state_finish(&ostate);
	wlr_log(WLR_INFO, "headless output resized to %dx%d", ow, oh);

	return (0);
}

static int
headless_output_grow(int need_w, int need_h)
{
	int	ow, oh;

	/* In dma-buf mode the output is the epoch's size: dom0 clips. */
	if (dbs.sc != NULL)
		return (0);
	if (headless_output == NULL ||
	    (headless_output->width >= need_w &&
	     headless_output->height >= need_h))
		return (0);

	ow = need_w > headless_output->width ?
	    need_w : headless_output->width;
	oh = need_h > headless_output->height ?
	    need_h : headless_output->height;

	return (headless_output_set(ow, oh));
}

/*
 * OUTPUT_SIZE: the compositor's real screen size.  Resize the
 * headless output to exactly that so clients see the true screen
 * from the moment they bind wl_output — Firefox and friends cache
 * screen metrics at connect time and lay out for whatever they
 * first saw.  headless_output_set() clamps to the SHM region.
 */
static void
bus_handle_output_size(struct bus_msg *msg)
{
	int	w, h;

	if (bus_msg_validate_output_size(&msg->u.output_size) != 0) {
		wlr_log(WLR_ERROR, "OUTPUT_SIZE: invalid payload");
		return;
	}

	/*
	 * In dma-buf mode only BUF_FORMATS resizes, and carries the size:
	 * a frame on the old swapchain would trip wlroots' size assert.
	 */
	if (dbs.sc != NULL)
		return;
	/* The reads out are of the old size: dropped, the next whole. */
	fcopy_drop(0);
	w = (int)msg->u.output_size.width;
	h = (int)msg->u.output_size.height;

	/* The mode commit damages the whole output, which schedules a frame. */
	(void)headless_output_set(w, h);
}

static void
bus_handle_configure(struct bus_msg *msg)
{
	struct swd_surface	*ss;
	uint32_t		 w, h;

	ss = surface_find(msg->u.surface_configure.surface_id);
	if (ss == NULL || !ss->mapped)
		return;

	/*
	 * Said before it is acted on, and before the early return the
	 * hidden case takes: a configure that hides a surface is a
	 * configure this compositor obeyed, and one it obeyed without
	 * saying so was a thing the host did to a guest that the guest
	 * left no record of.
	 */
	wlr_log(WLR_INFO, "surface %llu configure %d,%d %ux%u states=0x%llx",
	    (unsigned long long)ss->surface_id,
	    (int)msg->u.surface_configure.x,
	    (int)msg->u.surface_configure.y,
	    (uint32_t)msg->u.surface_configure.width,
	    (uint32_t)msg->u.surface_configure.height,
	    (unsigned long long)msg->u.surface_configure.states);

	/*
	 * Hidden surfaces are on an invisible workspace.  Hide
	 * the scene node so the composited frame excludes them.
	 */
	if (msg->u.surface_configure.states & BUS_STATE_HIDDEN) {
		if (ss->scene_tree != NULL)
			wlr_scene_node_set_enabled(
			    &ss->scene_tree->node, false);
		/*
		 * A hidden window never keeps the pointer: the LEAVE of a
		 * workspace switch names the window with the keys, which
		 * need not be the one the pointer was on.
		 */
		if (ptr_ss == ss)
			pointer_drop();
		return;
	}

	w = (uint32_t)msg->u.surface_configure.width;
	h = (uint32_t)msg->u.surface_configure.height;

	if (w == 0 || h == 0 || w > BUS_SURFACE_MAX_DIM ||
	    h > BUS_SURFACE_MAX_DIM)
		return;

	/* Re-show in case it was previously hidden. */
	if (ss->scene_tree != NULL)
		wlr_scene_node_set_enabled(&ss->scene_tree->node, true);

	/*
	 * Grow the headless output to fit the surface at its tiled
	 * position, before configuring the client at that size.
	 */
	if (headless_output_grow(
	    (int)msg->u.surface_configure.x + (int)w,
	    (int)msg->u.surface_configure.y + (int)h) != 0)
		return;

	if (ss->type == SWD_SURFACE_LAYER) {
		wlr_layer_surface_v1_configure(ss->layer_surface, w, h);
		/*
		 * Placed like every other surface, and for the same
		 * reason: the host reads this frame back at the
		 * coordinates it sent, so a node left at the output
		 * origin while the host looks at the region origin
		 * hands it whatever else was drawn there.  A region
		 * anywhere but (0,0) is where that shows.
		 */
		if (ss->scene_tree != NULL)
			wlr_scene_node_set_position(&ss->scene_tree->node,
			    (int)msg->u.surface_configure.x,
			    (int)msg->u.surface_configure.y);
		return;
	}

	/*
	 * These calls tail-call wlr_xdg_surface_schedule_configure()
	 * which asserts that the surface is initialized.  A configure
	 * can arrive between initial_commit and map — guard against it.
	 */
	if (!ss->toplevel->base->initialized)
		return;

	/*
	 * Apply state flags before size.  CSD clients (GTK, Qt) use
	 * the fullscreen/maximized state to decide whether to draw
	 * window decorations.  Without these, fullscreened CSD apps
	 * keep their title bar and clip the content area.
	 */
	wlr_xdg_toplevel_set_fullscreen(ss->toplevel,
	    (msg->u.surface_configure.states & BUS_STATE_FULLSCREEN) != 0);
	wlr_xdg_toplevel_set_maximized(ss->toplevel,
	    (msg->u.surface_configure.states & BUS_STATE_MAXIMIZED) != 0);
	/*
	 * Tiled: tell the client the size is imposed on every edge, the
	 * same set_tiled the host gives a native tiled toplevel.  Without
	 * it a client that treats an untiled configure as a hint (Firefox)
	 * keeps its preferred size and leaves dead space in the tile.
	 */
	wlr_xdg_toplevel_set_tiled(ss->toplevel,
	    (msg->u.surface_configure.states & BUS_STATE_TILED) ?
	    (WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT) :
	    0);
	wlr_xdg_toplevel_set_activated(ss->toplevel,
	    (msg->u.surface_configure.states & BUS_STATE_ACTIVATED) != 0);

	/* Arm the compliance check on this configure's serial. */
	ss->cfg_w = w;
	ss->cfg_h = h;
	ss->cfg_serial = wlr_xdg_toplevel_set_size(ss->toplevel,
	    (int32_t)w, (int32_t)h);
	ss->cfg_pending = 1;
	ss->cfg_retried = 0;

	/* Position the surface in the scene graph for compositing. */
	if (ss->scene_tree != NULL)
		wlr_scene_node_set_position(&ss->scene_tree->node,
		    (int)msg->u.surface_configure.x,
		    (int)msg->u.surface_configure.y);
}

/*
 * Find a spawn_track slot for a given PID.
 * Returns NULL if not tracked (normal for children we didn't pipe).
 */
static struct spawn_track *
spawn_track_find(pid_t pid)
{
	int	i;

	for (i = 0; i < spawn_count; i++) {
		if (spawn_table[i]->pid == pid)
			return (spawn_table[i]);
	}
	return (NULL);
}

/*
 * A new slot, its job id (0 none), nothing open: the one place a slot
 * is made.  Not in the table yet.  NULL, no memory.
 */
static struct spawn_track *
spawn_track_new(uint64_t id)
{
	struct spawn_track	*st;

	if ((st = calloc(1, sizeof(*st))) == NULL)
		return (NULL);
	st->id = id;
	st->fd = st->err_fd = st->in_fd = st->own_dfd = -1;
	st->credit = BUS_SPAWN_WINDOW;
	return (st);
}

/* A job's slot by its id; NULL, none. */
static struct spawn_track *
spawn_job_find(uint64_t id)
{
	int	i;

	for (i = 0; i < spawn_count; i++)
		if (spawn_table[i]->id == id)
			return (spawn_table[i]);
	return (NULL);
}

/* A job's stdin closed, what it held for it dropped: how much. */
static size_t
spawn_job_in_close(struct spawn_track *st)
{
	size_t	dropped = st->in_len;

	if (st->in_source != NULL) {
		wl_event_source_remove(st->in_source);
		st->in_source = NULL;
	}
	if (st->in_fd >= 0) {
		close(st->in_fd);
		st->in_fd = -1;
	}
	free(st->in);
	st->in = NULL;
	st->in_len = 0;
	return (dropped);
}

/*
 * A SPAWN's end, to the compositor: its leader's wait status, or
 * BUS_SPAWN_NOT_RUN.  Only to a compositor that takes it
 * (BUS_MINOR_SPAWN_DONE).
 */
static void
spawn_done(int status)
{
	struct bus_msg	msg;

	if (bus.peer_minor < BUS_MINOR_SPAWN_DONE)
		return;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_DONE;
	msg.hdr.len = sizeof(msg.u.spawn_done);
	msg.u.spawn_done.status = (uint64_t)status & 0xffff;
	if (bus_conn_send(&bus, &msg) != 0)
		wlr_log(WLR_ERROR, "spawn: SPAWN_DONE not sent");
}

/*
 * A spawn's output pipe closed, what is left in it read and logged; a
 * job's is sent.  At its HANGUP (all writers -- including grandchildren
 * -- have exited) and at its removal.
 */
static void
spawn_out_close(struct spawn_track *st)
{
	char			*p, *nl;

	/* Drain any remaining data before closing; a job's is sent. */
	if (st->id == 0) {
		for (;;) {
			ssize_t	n;

			n = read(st->fd, st->buf + st->buflen,
			    sizeof(st->buf) - st->buflen - 1);
			if (n <= 0)
				break;
			st->buflen += n;
		}
	}

	/* Flush remaining lines. */
	if (st->buflen > 0) {
		st->buf[st->buflen] = '\0';
		p = st->buf;
		while ((nl = strchr(p, '\n')) != NULL) {
			*nl = '\0';
			wlr_log(WLR_INFO, "[%s:%d] %s", st->cmd,
			    (int)st->pid, p);
			p = nl + 1;
		}
		/* Partial last line (no trailing newline). */
		if (*p != '\0')
			wlr_log(WLR_INFO, "[%s:%d] %s", st->cmd,
			    (int)st->pid, p);
	}

	st->buflen = 0;
	if (st->source != NULL)
		wl_event_source_remove(st->source);
	st->source = NULL;
	if (st->fd >= 0)
		close(st->fd);
	st->fd = -1;
}

/*
 * Remove a spawn_track entry: a SPAWN's once it is over and its pipe
 * closed (spawn_ended), a job's once it has ended (spawn_job_ended).
 */
static void
spawn_track_remove(struct spawn_track *st)
{
	int	i;

	spawn_out_close(st);
	if (st->err_source != NULL)
		wl_event_source_remove(st->err_source);
	if (st->err_fd >= 0)
		close(st->err_fd);
	(void)spawn_job_in_close(st);
	free(st->words);
	wl_clip_wipe(st->clip, st->clip_len);
	if (st->own_dfd >= 0)
		close(st->own_dfd);

	/* The last slot into this one's place. */
	for (i = 0; i < spawn_count && spawn_table[i] != st; i++)
		;
	if (i < spawn_count)
		spawn_table[i] = spawn_table[--spawn_count];
	free(st);
}

/*
 * A SPAWN is over once its leader is reaped and nothing of it runs on:
 * its process group is empty (the reaper's sweep), or what is left in
 * it holds none of its output (the pipe's HANGUP) -- a helper that
 * forked off, its output let go, does not keep it; a fork that writes
 * on does.  SPAWN_DONE then, its leader's status; the track goes once
 * its pipe is closed too.
 */
static void
spawn_ended(struct spawn_track *st)
{
	if (st->id != 0 || !st->reaped || (st->pgid != -1 && st->fd >= 0))
		return;
	if (!st->done) {
		wlr_log(WLR_INFO, "spawn: %s over, status 0x%x", st->cmd,
		    (unsigned)st->status);
		spawn_done(st->status);
		st->done = 1;
	}
	if (st->fd < 0)
		spawn_track_remove(st);
}

/*
 * Event loop callback: spawned app wrote to stdout/stderr.
 * Buffer data and log complete lines.
 */
static int
spawn_output_handler(int fd, uint32_t mask, void *data)
{
	struct spawn_track	*st = data;
	ssize_t			 n;
	char			*p, *nl;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		/*
		 * All writers closed the pipe.  Drain remaining data and
		 * close it; the track stays till the program is over.
		 */
		spawn_out_close(st);
		spawn_ended(st);
		return (0);
	}

	n = read(fd, st->buf + st->buflen,
	    sizeof(st->buf) - st->buflen - 1);
	if (n <= 0)
		return (0);

	st->buflen += n;
	st->buf[st->buflen] = '\0';

	/* Log complete lines. */
	p = st->buf;
	while ((nl = strchr(p, '\n')) != NULL) {
		*nl = '\0';
		wlr_log(WLR_INFO, "[%s:%d] %s", st->cmd, (int)st->pid, p);
		p = nl + 1;
	}

	/* Shift leftover partial line to front of buffer. */
	if (p != st->buf) {
		st->buflen = strlen(p);
		memmove(st->buf, p, st->buflen);
	}

	/* If buffer full with no newlines, flush and reset. */
	if (st->buflen >= sizeof(st->buf) - 2) {
		st->buf[st->buflen] = '\0';
		wlr_log(WLR_INFO, "[%s:%d] %s", st->cmd, (int)st->pid,
		    st->buf);
		st->buflen = 0;
	}

	return (0);
}

/*
 * A job's end, to the compositor: its status, or REFUSED when it never
 * ran.  Only to a compositor that gives ids (BUS_MINOR_SPAWN_JOB).
 */
static void
spawn_job_exit(uint64_t id, int status, uint64_t flags)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_EXIT;
	msg.hdr.len = sizeof(msg.u.spawn_exit);
	msg.u.spawn_exit.id = id;
	msg.u.spawn_exit.status = (uint64_t)status & 0xffff;
	msg.u.spawn_exit.flags = flags;
	if (bus_conn_send(&bus, &msg) != 0)
		wlr_log(WLR_ERROR, "spawn: job %llu: SPAWN_EXIT not sent",
		    (unsigned long long)id);
}

/* A job whose leader is reaped and whose pipes are closed is over. */
static void
spawn_job_ended(struct spawn_track *st)
{
	if (!st->reaped || st->fd >= 0 || st->err_fd >= 0)
		return;
	wlr_log(WLR_INFO, "spawn: job %llu over, status 0x%x",
	    (unsigned long long)st->id, (unsigned)st->status);
	spawn_job_exit(st->id, st->status, 0);
	spawn_track_remove(st);
}

/*
 * Whether the bus takes a chunk now without waiting: writable (a
 * socket's buffer at most a quarter full, a guest port's ring with
 * room).  bus_conn_send waits for room up to a second; this keeps a
 * chatty job from making it.
 */
static int
spawn_job_room(void)
{
	struct pollfd	pfd;

	pfd.fd = bus_conn_fd(&bus);
	pfd.events = POLLOUT;
	pfd.revents = 0;
	return (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLOUT));
}

/* n bytes of job id's stdin taken, to the compositor: its window's room. */
static void
spawn_job_taken(uint64_t id, size_t n)
{
	struct bus_msg	msg;

	if (n == 0)
		return;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_IN_TAKEN;
	msg.hdr.len = sizeof(msg.u.spawn_in_taken);
	msg.u.spawn_in_taken.id = id;
	msg.u.spawn_in_taken.n = n;
	if (bus_conn_send(&bus, &msg) != 0)
		wlr_log(WLR_ERROR, "spawn: job %llu: SPAWN_IN_TAKEN not sent",
		    (unsigned long long)id);
}

static int	spawn_job_output(int, uint32_t, void *);
static int	spawn_job_resume(void *);
static void	spawn_job_pause(struct spawn_track *);
static int	spawn_job_in_ready(int, uint32_t, void *);
static void	own_end(struct spawn_track *, int);
static void	own_file_end(struct spawn_track *);
static void	own_clip_in(struct spawn_track *,
		    const struct bus_spawn_data *);

/*
 * The job's pipes watched, or not.  Off, their sources are gone, not
 * masked, since a hang-up is reported to a mask of none.  On, each pipe
 * still open is watched while the job has credit; with none it waits for
 * SPAWN_OUT_TAKEN.  A pipe that cannot be watched now (no fd for the
 * loop's copy) pauses the job, tried again: unwatched and not paused, it
 * would never end.
 */
static void
spawn_job_watch(struct spawn_track *st, int on)
{
	struct wl_event_source	**src[2] = { &st->source, &st->err_source };
	int			  fd[2] = { st->fd, st->err_fd }, i;

	if (st->credit == 0)
		on = 0;
	/* A file, which no loop polls: read at each pass of the timer. */
	if (st->own == BUS_OWN_FILE_OUT) {
		if (on && st->fd >= 0)
			spawn_job_pause(st);
		return;
	}
	for (i = 0; i < 2; i++) {
		if ((!on || fd[i] < 0) && *src[i] != NULL) {
			wl_event_source_remove(*src[i]);
			*src[i] = NULL;
		}
		if (!on || fd[i] < 0 || *src[i] != NULL)
			continue;
		if ((*src[i] = wl_event_loop_add_fd(event_loop, fd[i],
		    WL_EVENT_READABLE, spawn_job_output, st)) == NULL) {
			wlr_log(WLR_ERROR, "spawn: job %llu: its pipe not "
			    "watched; tried again", (unsigned long long)st->id);
			spawn_job_pause(st);
			return;
		}
	}
}

/* The job unwatched while the bus has no room; the timer tries it again. */
static void
spawn_job_pause(struct spawn_track *st)
{
	spawn_job_watch(st, 0);
	st->paused = 1;
	if (spawn_resume != NULL)
		(void)wl_event_source_timer_update(spawn_resume,
		    SPAWN_JOB_RESUME_MS);
}

/*
 * Paused jobs, tried again: each watched, which reads it if the bus has
 * room.
 */
static int
spawn_job_resume(void *data)
{
	struct spawn_track	*st;
	int			 i;

	(void)data;
	for (i = 0; i < spawn_count; i++) {
		if (!(st = spawn_table[i])->paused)
			continue;
		st->paused = 0;
		if (st->own != BUS_OWN_FILE_OUT) {
			spawn_job_watch(st, 1);
			continue;
		}
		/*
		 * A file's next chunks, as far as credit and room go; at its
		 * end it is gone, its place another's, which is seen next.
		 */
		spawn_job_output(st->fd, WL_EVENT_READABLE, st);
		if (i >= spawn_count || spawn_table[i] != st) {
			i--;
			continue;
		}
		if (!st->paused)
			spawn_job_watch(st, 1);
	}
	return (0);
}

/* The job's pipe fd at its end: closed; the job ends if reaped. */
static void
spawn_job_pipe_end(struct spawn_track *st, int fd)
{
	struct wl_event_source	**src;
	int			 *pfd;

	if (fd == st->fd) {
		src = &st->source;
		pfd = &st->fd;
	} else {
		src = &st->err_source;
		pfd = &st->err_fd;
	}
	if (*src != NULL) {
		wl_event_source_remove(*src);
		*src = NULL;
	}
	if (*pfd >= 0) {
		close(*pfd);
		*pfd = -1;
	}
	spawn_job_ended(st);
}

/*
 * A job's stdout or stderr, up to SPAWN_JOB_BURST chunks, each a
 * SPAWN_OUT, while it has credit and the bus has room; without, it waits
 * (spawn_job_watch, spawn_job_pause).  The pipe at EOF -- every writer
 * gone -- is closed; the job ends when both are and its leader is reaped.
 */
static int
spawn_job_output(int fd, uint32_t mask, void *data)
{
	struct spawn_track	*st = data;
	struct bus_msg		 msg;
	ssize_t			 n;
	size_t			 want;
	int			 k;

	(void)mask;
	for (k = 0; k < SPAWN_JOB_BURST; k++) {
		if (st->credit == 0) {
			spawn_job_watch(st, 0);
			return (0);
		}
		if (!spawn_job_room()) {
			spawn_job_pause(st);
			return (0);
		}
		want = st->credit < BUS_SPAWN_CHUNK ? (size_t)st->credit :
		    BUS_SPAWN_CHUNK;
		memset(&msg, 0, sizeof(msg));
		n = read(fd, msg.u.spawn_out.data, want);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return (0);
		/* A job of its own that could not read failed, not ended. */
		if (n < 0 && st->own != 0)
			st->status = 1 << 8;
		if (n <= 0)
			break;
		msg.hdr.type = BUS_MSG_SPAWN_OUT;
		msg.hdr.len = sizeof(msg.u.spawn_out);
		msg.u.spawn_out.id = st->id;
		msg.u.spawn_out.fd = fd == st->fd ? STDOUT_FILENO :
		    STDERR_FILENO;
		msg.u.spawn_out.n = (uint64_t)n;
		if (bus_conn_send(&bus, &msg) != 0) {
			wlr_log(WLR_ERROR, "spawn: job %llu: SPAWN_OUT not "
			    "sent", (unsigned long long)st->id);
			if (st->own != 0)
				st->status = 1 << 8;
			break;
		}
		st->credit -= (uint64_t)n;
	}
	if (k == SPAWN_JOB_BURST)
		return (0);
	/* EOF, or an error: no more of this pipe. */
	spawn_job_pipe_end(st, fd);
	return (0);
}

/*
 * What the job's stdin holds, written while its pipe has room; when it
 * has none, WRITABLE waits for it.  What is written, or dropped by a
 * job that closed its stdin, is taken (SPAWN_IN_TAKEN).  All written and
 * SPAWN_IN's end come, the pipe is closed: the job reads EOF.
 */
static void
spawn_job_in_write(struct spawn_track *st)
{
	ssize_t	n;
	size_t	took = 0;

	while (st->in_fd >= 0 && st->in_len > 0) {
		n = write(st->in_fd, st->in, st->in_len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN) {
			if (st->in_source == NULL &&
			    (st->in_source = wl_event_loop_add_fd(event_loop,
			    st->in_fd, WL_EVENT_WRITABLE, spawn_job_in_ready,
			    st)) == NULL)
				took += spawn_job_in_close(st);
			spawn_job_taken(st->id, took);
			return;
		}
		if (n <= 0) {
			st->own_bad = 1;
			took += spawn_job_in_close(st);
			break;
		}
		memmove(st->in, st->in + n, st->in_len - (size_t)n);
		st->in_len -= (size_t)n;
		took += (size_t)n;
	}
	if (st->in_source != NULL) {
		wl_event_source_remove(st->in_source);
		st->in_source = NULL;
	}
	if (st->in_end && st->in_fd >= 0)
		(void)spawn_job_in_close(st);
	spawn_job_taken(st->id, took);
	if (st->own == BUS_OWN_FILE_IN && st->in_fd < 0)
		own_file_end(st);
}

static int
spawn_job_in_ready(int fd, uint32_t mask, void *data)
{
	struct spawn_track	*st = data;

	(void)fd;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
		spawn_job_taken(st->id, spawn_job_in_close(st));
	else
		spawn_job_in_write(st);
	return (0);
}

/*
 * SPAWN_IN: n bytes of a job's stdin, or its end.  Held while the job's
 * words still come, and written once it runs.  A job that closed its
 * stdin drops them, taken; one gone takes none.  More than
 * BUS_SPAWN_WINDOW held is a compositor past its window: the job's stdin
 * closed, said.
 */
static void
bus_handle_spawn_in(struct bus_msg *msg)
{
	const struct bus_spawn_data	*d = &msg->u.spawn_in;
	struct spawn_track		*st;
	uint8_t				*in;

	if (bus_msg_validate_spawn_in(d) != 0) {
		wlr_log(WLR_ERROR, "SPAWN_IN: invalid payload");
		return;
	}
	if ((st = spawn_job_find(d->id)) == NULL || st->in_end)
		return;
	if (st->own == BUS_OWN_CLIP_IN) {
		own_clip_in(st, d);
		return;
	}
	if (d->n == 0)
		st->in_end = 1;
	else if (st->words == NULL && st->in_fd < 0) {
		spawn_job_taken(st->id, d->n);
		return;
	} else if (st->in_len + d->n > BUS_SPAWN_WINDOW ||
	    (in = realloc(st->in, st->in_len + d->n)) == NULL) {
		wlr_log(WLR_ERROR, "spawn: job %llu: past %d bytes of stdin "
		    "held; its stdin closed", (unsigned long long)st->id,
		    BUS_SPAWN_WINDOW);
		(void)spawn_job_in_close(st);
		st->in_end = 1;
		return;
	} else {
		memcpy(in + st->in_len, d->data, d->n);
		st->in = in;
		st->in_len += d->n;
	}
	if (st->words == NULL)
		spawn_job_in_write(st);
}

/* SPAWN_OUT_TAKEN: the compositor passed n bytes on; the job may send. */
static void
bus_handle_spawn_out_taken(struct bus_msg *msg)
{
	const struct bus_spawn_taken	*t = &msg->u.spawn_out_taken;
	struct spawn_track		*st;

	if (bus_msg_validate_spawn_taken(t) != 0) {
		wlr_log(WLR_ERROR, "SPAWN_OUT_TAKEN: invalid payload");
		return;
	}
	if ((st = spawn_job_find(t->id)) == NULL || st->words != NULL)
		return;
	if (st->credit + t->n > BUS_SPAWN_WINDOW) {
		wlr_log(WLR_ERROR, "spawn: job %llu: more taken than sent",
		    (unsigned long long)st->id);
		st->credit = BUS_SPAWN_WINDOW;
	} else
		st->credit += t->n;
	if (!st->paused)
		spawn_job_watch(st, 1);
}

/* --- a file opened in a disposable (bus_msg.h OPEN, FILE_IN) ----------- */

/*
 * The session's side.  Its MIME handler is this program, -o, placed in
 * the runtime directory with a desktop file and a mimeapps.list that
 * names it for every type (open_place); the session's programs find them
 * first, through XDG_DATA_DIRS and XDG_CONFIG_DIRS (spawn_build_envp),
 * and nothing is written into the session's root.  The handler passes
 * the file and its type, as the session's own MIME data says, on
 * OPEN_SOCK; the bytes go to the compositor in OPEN_DATAs, never more
 * than BUS_SPAWN_WINDOW out, and the handler is told the end.  A type no
 * viewer line names it opens with the session's own handler, the one it
 * had before.  One at a time.  The disposable's side: FILE_IN's bytes go
 * to BUS_OPEN_PATH, once, and the program the compositor then runs
 * opens it; one that cannot be written ends the open (FILE_FAILED).
 */
#define OPEN_SOCK	"scrotwm-open"
#define OPEN_PLACE	"scrotwm"		/* in the runtime directory */
#define OPEN_DESKTOP	"scrotwm-open.desktop"
#define OPEN_DATA_DIRS	"/usr/local/share:/usr/share"	/* the spec's */
#define OPEN_CONF_DIRS	"/etc/xdg"
/* The fallback's mark: the pid of the handler that ran gio. */
#define OPEN_FROM	"SCROTWM_OPEN_FROM"
/* The handler's answer: opened, not, or no viewer: its own handler's. */
#define OPEN_ANS_OPENED	0
#define OPEN_ANS_NOT	1
#define OPEN_ANS_LOCAL	2

static void	spawn_tracked(uint64_t, char *const [], const char *, int);

struct open_out {
	int		 cfd;		/* the handler */
	int		 fd;		/* its file */
	uint64_t	 id;
	uint64_t	 len, sent, out;
	int		 end_sent;
};
static struct open_out		*opening;
static int			 asking_fd = -1;
static struct wl_event_source	*asking_src;
static uint64_t			 open_next_id = 1;
static int			 file_fd = -1, file_done;
/* The last file asked, which the real keyboard may open here (OPEN_HERE). */
static uint64_t			 last_id;
static char			 last_path[PATH_MAX];
/* The children's XDG_DATA_DIRS and XDG_CONFIG_DIRS, the handler's first. */
static char			 open_env[2][2 * PATH_MAX];
static int			 open_placed;

/*
 * The session's own data or config dirs: var's, each entry under the
 * handler's place in the runtime directory taken out, def when none is
 * left.  So the handler's fallback, and open_here, never find it.
 */
static const char *
open_own(const char *var, const char *def)
{
	static char	 own[2][2 * PATH_MAX];
	const char	*v = getenv(var), *rt = getenv("XDG_RUNTIME_DIR"), *e;
	char		 mine[PATH_MAX], *o = own[var[4] == 'C'];
	size_t		 n, ml = 0, ol = 0;

	o[0] = '\0';
	if (rt != NULL)
		ml = (size_t)snprintf(mine, sizeof(mine), "%s/%s/", rt,
		    OPEN_PLACE);
	for (; v != NULL && *v != '\0'; v += n + (e != NULL)) {
		e = strchr(v, ':');
		n = e != NULL ? (size_t)(e - v) : strlen(v);
		if (n == 0 || (rt != NULL && ml < sizeof(mine) && n >= ml - 1 &&
		    strncmp(v, mine, ml - 1) == 0 &&
		    (v[ml - 1] == '/' || n == ml - 1)))
			continue;
		if (ol + n + 2 > sizeof(own[0]))
			break;
		if (ol > 0)
			o[ol++] = ':';
		memcpy(o + ol, v, n);
		o[ol += n] = '\0';
	}
	return (ol > 0 ? o : def);
}

/* name in dfd, mode, made new or emptied, len bytes of data: 0, or -1. */
static int
open_put(int dfd, const char *name, mode_t mode, const void *data,
    size_t len)
{
	int	fd, rv;

	if ((fd = openat(dfd, name, O_WRONLY | O_CREAT | O_TRUNC |
	    O_NOFOLLOW | O_CLOEXEC, mode)) < 0)
		return (-1);
	rv = write_exact(fd, data, len, NULL);
	if (close(fd) != 0)
		rv = -1;
	return (rv);
}

/* name in dfd, a directory of ours, 0700, made or found so: its fd. */
static int
open_dir(int dfd, const char *name)
{
	struct stat	st;
	int		fd;

	if (mkdirat(dfd, name, 0700) != 0 && errno != EEXIST)
		return (-1);
	if ((fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 07777) != 0700) {
		close(fd);
		errno = EPERM;
		return (-1);
	}
	return (fd);
}

/*
 * The types the session's user names in a mimeapps.list of their own,
 * which come before the handler's: each told the compositor once
 * (OPEN_OWN), which says the ones a viewer line names.  Read at the
 * start and at each ask, as the user may write one any time.  Parsed
 * here, in the session, never in dom0.
 */
#define OPEN_OWN_MAX	64
static char	open_own_told[OPEN_OWN_MAX][BUS_OPEN_TYPE_MAX];
static int	open_own_n;

static void
open_own_lists(void)
{
	const char	*home = getenv("HOME"), *ch, *dh, *dt;
	char		 path[PATH_MAX], line[512], *eq;
	struct bus_msg	 msg;
	FILE		*f;
	size_t		 i, n;
	int		 in;

	if (bus.peer_minor < BUS_MINOR_OPEN || home == NULL)
		return;
	for (i = 0; i < 3; i++) {
		ch = getenv("XDG_CONFIG_HOME");
		dh = getenv("XDG_DATA_HOME");
		dt = getenv("XDG_CURRENT_DESKTOP");
		if (i == 0)
			n = ch != NULL && ch[0] == '/' ? (size_t)snprintf(path,
			    sizeof(path), "%s/mimeapps.list", ch) :
			    (size_t)snprintf(path, sizeof(path),
			    "%s/.config/mimeapps.list", home);
		else if (i == 1)
			n = dh != NULL && dh[0] == '/' ? (size_t)snprintf(path,
			    sizeof(path), "%s/applications/mimeapps.list", dh) :
			    (size_t)snprintf(path, sizeof(path),
			    "%s/.local/share/applications/mimeapps.list", home);
		else if (dt != NULL && dt[0] != '\0' &&
		    strcspn(dt, ":/") > 0)
			n = (size_t)snprintf(path, sizeof(path),
			    "%s/%.*s-mimeapps.list", ch != NULL && ch[0] == '/' ?
			    ch : home, (int)strcspn(dt, ":/"), dt);
		else
			continue;
		if (n >= sizeof(path) || (f = fopen(path, "re")) == NULL)
			continue;
		in = 0;
		while (fgets(line, sizeof(line), f) != NULL) {
			line[strcspn(line, "\r\n")] = '\0';
			if (line[0] == '[') {
				in = strcmp(line, "[Default Applications]") == 0;
				continue;
			}
			if (!in || (eq = strchr(line, '=')) == NULL)
				continue;
			*eq = '\0';
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_OPEN_OWN;
			msg.hdr.len = sizeof(msg.u.open_own);
			(void)strlcpy(msg.u.open_own.type, line,
			    sizeof(msg.u.open_own.type));
			if (bus_msg_validate_open_own(&msg.u.open_own) != 0)
				continue;
			for (n = 0; n < (size_t)open_own_n; n++)
				if (strcmp(open_own_told[n], line) == 0)
					break;
			if (n < (size_t)open_own_n || open_own_n == OPEN_OWN_MAX)
				continue;
			(void)strlcpy(open_own_told[open_own_n++], line,
			    sizeof(open_own_told[0]));
			(void)bus_conn_send(&bus, &msg);
		}
		(void)fclose(f);
	}
}

/*
 * The handler placed, when the runtime directory is a tmpfs: this
 * program, its desktop file, a mimeapps.list naming it for every type
 * the session's MIME data knows, and the children's directories.  The
 * place must be a directory of this uid's alone, 0700; a link, another
 * owner's, or a mode wider is refused, said.
 */
static void
open_place(void)
{
	struct statfs	 sf;
	const char	*rt = getenv("XDG_RUNTIME_DIR"), *d, *e;
	char		 dir[PATH_MAX / 2], line[256];
	char		*buf = NULL, *nb;
	size_t		 len = 0, n;
	FILE		*f = NULL, *t;
	int		 rfd = -1, dfd = -1, sfd = -1, afd = -1, cfd = -1;
	int		 in, fd;
	ssize_t		 r = 0;

	if (rt == NULL || rt[0] != '/' || strlen(rt) + sizeof(OPEN_PLACE) >=
	    sizeof(dir) || statfs(rt, &sf) != 0 || sf.f_type != TMPFS_MAGIC) {
		wlr_log(WLR_INFO, "open: no tmpfs runtime directory; no "
		    "MIME handler placed");
		goto told;
	}
	(void)snprintf(dir, sizeof(dir), "%s/%s", rt, OPEN_PLACE);
	if ((rfd = open(rt, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    (dfd = open_dir(rfd, OPEN_PLACE)) < 0 ||
	    (sfd = open_dir(dfd, "share")) < 0 ||
	    (afd = open_dir(sfd, "applications")) < 0 ||
	    (cfd = open_dir(dfd, "config")) < 0)
		goto fail;
	/* This program, so the handler has a path in every session. */
	if ((in = open("/proc/self/exe", O_RDONLY | O_CLOEXEC)) < 0)
		goto fail;
	for (;;) {
		if ((nb = realloc(buf, len + 65536)) == NULL) {
			r = -1;
			break;
		}
		buf = nb;
		if ((r = read(in, buf + len, 65536)) <= 0)
			break;
		len += (size_t)r;
	}
	close(in);
	if (r < 0 || open_put(dfd, "scrotwmd", 0700, buf, len) != 0)
		goto fail;
	n = (size_t)snprintf(buf, 65536, "[Desktop Entry]\nType=Application\n"
	    "Name=Open in a disposable\nNoDisplay=true\n"
	    "Exec=%s/scrotwmd -o %%f\n", dir);
	if (open_put(afd, OPEN_DESKTOP, 0600, buf, n) != 0)
		goto fail;
	/* Every type the session's MIME data knows: each data dir's types. */
	if ((fd = openat(cfd, "mimeapps.list", O_WRONLY | O_CREAT | O_TRUNC |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0 ||
	    (f = fdopen(fd, "w")) == NULL)
		goto fail;
	(void)fputs("[Default Applications]\n", f);
	for (d = open_own("XDG_DATA_DIRS", OPEN_DATA_DIRS); *d != '\0';
	    d += n + (e != NULL)) {
		e = strchr(d, ':');
		n = e != NULL ? (size_t)(e - d) : strlen(d);
		(void)snprintf(line, sizeof(line), "%.*s/mime/types", (int)n,
		    d);
		if ((t = fopen(line, "re")) == NULL)
			continue;
		while (fgets(line, sizeof(line), t) != NULL) {
			line[strcspn(line, "\n")] = '\0';
			if (line[0] != '\0' && strchr(line, '/') != NULL)
				(void)fprintf(f, "%s=" OPEN_DESKTOP "\n", line);
		}
		(void)fclose(t);
	}
	if (fclose(f) != 0) {
		f = NULL;
		goto fail;
	}
	f = NULL;
	(void)snprintf(open_env[0], sizeof(open_env[0]),
	    "XDG_DATA_DIRS=%s/share:%s", dir, open_own("XDG_DATA_DIRS",
	    OPEN_DATA_DIRS));
	(void)snprintf(open_env[1], sizeof(open_env[1]),
	    "XDG_CONFIG_DIRS=%s/config:%s", dir, open_own("XDG_CONFIG_DIRS",
	    OPEN_CONF_DIRS));
	open_placed = 1;
	wlr_log(WLR_INFO, "open: the MIME handler in %s", dir);
	goto done;
fail:
	wlr_log(WLR_ERROR, "open: %s: %s; no MIME handler placed", dir,
	    strerror(errno));
done:
	if (f != NULL)
		(void)fclose(f);
	free(buf);
	if (cfd >= 0)
		close(cfd);
	if (afd >= 0)
		close(afd);
	if (sfd >= 0)
		close(sfd);
	if (dfd >= 0)
		close(dfd);
	if (rfd >= 0)
		close(rfd);
told:
	open_own_lists();
}

/*
 * The type of file as the session's MIME data says (gio info), into
 * type; application/octet-stream when it says none.
 */
static void
open_type(const char *file, char *type, size_t len)
{
	char	 line[512], *v;
	FILE	*f;
	int	 pfd[2];
	pid_t	 pid;

	(void)strlcpy(type, "application/octet-stream", len);
	if (pipe2(pfd, O_CLOEXEC) != 0 || (pid = fork()) < 0)
		return;
	if (pid == 0) {
		if (dup2(pfd[1], STDOUT_FILENO) < 0)
			_exit(127);
		(void)setenv("XDG_DATA_DIRS", open_own("XDG_DATA_DIRS",
		    OPEN_DATA_DIRS), 1);
		execlp("gio", "gio", "info", "-a", "standard::content-type",
		    "--", file, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	if ((f = fdopen(pfd[0], "r")) != NULL) {
		while (fgets(line, sizeof(line), f) != NULL)
			if ((v = strstr(line, "standard::content-type: ")) !=
			    NULL) {
				v += strlen("standard::content-type: ");
				v[strcspn(v, "\n")] = '\0';
				if (v[0] != '\0')
					(void)strlcpy(type, v, len);
			}
		(void)fclose(f);
	} else
		close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
}

/*
 * scrotwmd -o: file opened in a disposable by the session's scrotwmd; 0
 * when it opened there or here, 1 when not.  A type no viewer line names
 * opens with the session's own handler (gio open, the directories it
 * had before this one's).
 */
static int __attribute__((__noreturn__))
open_ask(const char *file)
{
	struct iovec	 iov;
	char		 path[PATH_MAX], sock[BUS_CTL_PATH_MAX];
	char		 msg[BUS_OPEN_TYPE_MAX + PATH_MAX];
	size_t		 tl;
	const char	*from = getenv(OPEN_FROM);
	char		 me[32];
	uint8_t		 b = OPEN_ANS_NOT;
	int		 fd, sfd;

	/* Run by its own fallback: never round again. */
	if (from != NULL && strtoll(from, NULL, 10) == (long long)getppid())
		errx(1, "open: %s: the session's own handler is this one",
		    file);
	if (realpath(file, path) == NULL || (fd = open(path, O_RDONLY |
	    O_CLOEXEC)) < 0)
		err(1, "open: %s", file);
	open_type(path, msg, BUS_OPEN_TYPE_MAX);
	tl = strlen(msg) + 1;
	memcpy(msg + tl, path, strlen(path) + 1);
	if (bus_ctl_path_of(OPEN_SOCK, sock, sizeof(sock)) != 0 ||
	    (sfd = bus_ctl_connect(sock)) < 0)
		err(1, "open: no session to ask");
	iov.iov_base = msg;
	iov.iov_len = tl + strlen(path) + 1;
	if (bus_send_rights(sfd, &iov, 1, fd, 0) != (ssize_t)iov.iov_len)
		err(1, "open: %s", sock);
	if (read(sfd, &b, 1) != 1)
		b = OPEN_ANS_NOT;
	if (b == OPEN_ANS_OPENED)
		exit(0);
	if (b != OPEN_ANS_LOCAL)
		errx(1, "open: %s: not opened", file);
	(void)setenv("XDG_DATA_DIRS", open_own("XDG_DATA_DIRS",
	    OPEN_DATA_DIRS), 1);
	(void)setenv("XDG_CONFIG_DIRS", open_own("XDG_CONFIG_DIRS",
	    OPEN_CONF_DIRS), 1);
	(void)snprintf(me, sizeof(me), "%lld", (long long)getpid());
	(void)setenv(OPEN_FROM, me, 1);
	execlp("gio", "gio", "open", "--", path, (char *)NULL);
	err(1, "open: gio");
}

/* The handler told: an OPEN_ANS_*; then it is let go. */
static void
open_out_end(uint8_t ans)
{
	if (opening == NULL)
		return;
	(void)write(opening->cfd, &ans, 1);
	close(opening->cfd);
	close(opening->fd);
	free(opening);
	opening = NULL;
}

/* What the window has room for goes, then the end. */
static void
open_out_pump(void)
{
	struct bus_msg	msg;
	ssize_t		n;
	size_t		want;

	while (opening != NULL && !opening->end_sent &&
	    opening->out + BUS_SPAWN_CHUNK <= BUS_SPAWN_WINDOW) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_OPEN_DATA;
		msg.hdr.len = sizeof(msg.u.open_data);
		msg.u.open_data.id = opening->id;
		want = opening->len - opening->sent;
		if (want > BUS_SPAWN_CHUNK)
			want = BUS_SPAWN_CHUNK;
		n = 0;
		/* A file cut short ends early: the compositor refuses it. */
		if (want > 0 && (n = pread(opening->fd, msg.u.open_data.data,
		    want, (off_t)opening->sent)) <= 0)
			n = 0;
		msg.u.open_data.n = (uint64_t)n;
		if (bus_conn_send(&bus, &msg) != 0) {
			open_out_end(OPEN_ANS_NOT);
			return;
		}
		opening->sent += (uint64_t)n;
		opening->out += (uint64_t)n;
		if (n == 0)
			opening->end_sent = 1;
	}
}

/*
 * The handler's ask, when it comes: its type and path, NUL-terminated
 * each, and its file beside them.  Read as the loop finds it readable,
 * never waited for.
 */
static int
open_read(int cfd, uint32_t mask, void *data)
{
	struct bus_msg	 msg;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct stat	 sb;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	}		 cbuf;
	char		 ask[BUS_OPEN_TYPE_MAX + PATH_MAX + 1];
	const char	*why = NULL, *path;
	ssize_t		 n;
	size_t		 tl;
	int		 fd;
	uint8_t		 no = OPEN_ANS_NOT;

	(void)data;
	memset(ask, 0, sizeof(ask));
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = ask;
	iov.iov_len = sizeof(ask) - 1;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cbuf.buf;
	mh.msg_controllen = sizeof(cbuf.buf);
	n = recvmsg(cfd, &mh, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EINTR) &&
	    !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
		return (0);
	fd = n > 0 ? bus_cmsg_take(&mh) : -1;
	/* Off the loop now: answered once, below or at OPEN_DONE. */
	wl_event_source_remove(asking_src);
	asking_src = NULL;
	asking_fd = -1;
	tl = strnlen(ask, BUS_OPEN_TYPE_MAX);
	path = ask + tl + 1;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OPEN;
	msg.hdr.len = sizeof(msg.u.open);
	msg.u.open.id = open_next_id;
	if (n <= 0 || fd < 0 || tl == BUS_OPEN_TYPE_MAX ||
	    (size_t)n < tl + 2 || path[0] != '/')
		why = "no file";
	else if (bus.peer_minor < BUS_MINOR_OPEN)
		why = "the compositor opens none";
	else if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode))
		why = "not a file";
	else {
		memcpy(msg.u.open.type, ask, tl);
		msg.u.open.len = (uint64_t)sb.st_size;
		if (bus_msg_validate_open(&msg.u.open) != 0)
			why = "a bad type, or a file past 1 GiB";
		else if ((opening = calloc(1, sizeof(*opening))) == NULL)
			why = "no memory";
	}
	if (why != NULL) {
		wlr_log(WLR_ERROR, "open: refused: %s", why);
		(void)write(cfd, &no, 1);
		if (fd >= 0)
			close(fd);
		close(cfd);
		return (0);
	}
	open_own_lists();
	opening->cfd = cfd;
	opening->fd = fd;
	opening->id = open_next_id++;
	opening->len = msg.u.open.len;
	last_id = opening->id;
	(void)strlcpy(last_path, path, sizeof(last_path));
	wlr_log(WLR_INFO, "open: type %s, %llu bytes", msg.u.open.type,
	    (unsigned long long)opening->len);
	if (bus_conn_send(&bus, &msg) != 0) {
		open_out_end(OPEN_ANS_NOT);
		return (0);
	}
	open_out_pump();
	return (0);
}

/* A handler connects: watched for its ask; one at a time, else refused. */
static int
open_accept(int lfd, uint32_t mask, void *data)
{
	uint8_t	no = OPEN_ANS_NOT;
	int	cfd;

	(void)mask;
	(void)data;
	while ((cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK |
	    SOCK_CLOEXEC)) >= 0) {
		if (opening != NULL || asking_fd >= 0 ||
		    (asking_src = wl_event_loop_add_fd(event_loop, cfd,
		    WL_EVENT_READABLE, open_read, NULL)) == NULL) {
			wlr_log(WLR_ERROR, "open: refused: one at a time");
			(void)write(cfd, &no, 1);
			close(cfd);
			continue;
		}
		asking_fd = cfd;
	}
	return (0);
}

/* The socket handlers ask on; none when it cannot be made, said. */
static void
open_listen(void)
{
	char	path[BUS_CTL_PATH_MAX];
	int	fd;

	if (bus_ctl_path_of(OPEN_SOCK, path, sizeof(path)) != 0 ||
	    (fd = bus_ctl_listen(path)) < 0) {
		wlr_log(WLR_ERROR, "open: no %s socket: %s", OPEN_SOCK,
		    strerror(errno));
		return;
	}
	if (wl_event_loop_add_fd(event_loop, fd, WL_EVENT_READABLE,
	    open_accept, NULL) == NULL)
		wlr_log(WLR_ERROR, "open: %s not watched", path);
}

static void
bus_handle_open_taken(struct bus_msg *msg)
{
	const struct bus_spawn_taken	*t = &msg->u.open_taken;

	if (bus_msg_validate_spawn_taken(t) != 0 || opening == NULL ||
	    t->id != opening->id || t->n > opening->out) {
		wlr_log(WLR_ERROR, "OPEN_TAKEN: invalid payload");
		return;
	}
	opening->out -= t->n;
	open_out_pump();
}

static void
bus_handle_open_done(struct bus_msg *msg)
{
	const struct bus_spawn_exit	*e = &msg->u.open_done;

	if (bus_msg_validate_open_done(e) != 0 || opening == NULL ||
	    e->id != opening->id) {
		wlr_log(WLR_ERROR, "OPEN_DONE: invalid payload");
		return;
	}
	wlr_log(WLR_INFO, "open: %s", e->flags & BUS_OPEN_NO_VIEWER ?
	    "no viewer, opened here" : e->flags != 0 ? "refused" : "opened");
	open_out_end(e->flags & BUS_OPEN_NO_VIEWER ? OPEN_ANS_LOCAL :
	    e->flags != 0 ? OPEN_ANS_NOT : OPEN_ANS_OPENED);
}

/*
 * OPEN_HERE, the real keyboard's through the compositor: the last file
 * asked opens with the session's own handler after all, as a spawn.
 */
static void
bus_handle_open_here(struct bus_msg *msg)
{
	char	 dd[2 * PATH_MAX + 16], cd[2 * PATH_MAX + 16];
	char	*argv[] = { (char *)"/bin/sh", (char *)"-c",
		    (char *)"exec \"$@\"", (char *)"sh", (char *)"env", dd, cd,
		    (char *)"gio", (char *)"open", (char *)"--", last_path,
		    NULL };

	if (bus_msg_validate_spawn_id(&msg->u.open_here) != 0 ||
	    msg->u.open_here.id != last_id || last_path[0] == '\0') {
		wlr_log(WLR_ERROR, "OPEN_HERE: no such file");
		return;
	}
	(void)snprintf(dd, sizeof(dd), "XDG_DATA_DIRS=%s",
	    open_own("XDG_DATA_DIRS", OPEN_DATA_DIRS));
	(void)snprintf(cd, sizeof(cd), "XDG_CONFIG_DIRS=%s",
	    open_own("XDG_CONFIG_DIRS", OPEN_CONF_DIRS));
	wlr_log(WLR_INFO, "open: %s here, as the keyboard asked", last_path);
	spawn_tracked(0, argv, "open here", 0);
}

/*
 * FILE_IN: the bytes to BUS_OPEN_PATH, a file of ours made new, each
 * chunk answered once written; n 0 closes it.  One file a disposable;
 * one that cannot be made or written ends it, said (FILE_FAILED).
 */
static void
bus_handle_file_in(struct bus_msg *msg)
{
	const struct bus_spawn_data	*d = &msg->u.file_in;
	struct bus_msg			 ans;

	if (bus_msg_validate_spawn_in(d) != 0 || file_done) {
		wlr_log(WLR_ERROR, "FILE_IN: invalid payload, or a second");
		return;
	}
	memset(&ans, 0, sizeof(ans));
	if (file_fd < 0 && ((mkdir(BUS_OPEN_DIR, 0700) != 0 &&
	    errno != EEXIST) || (file_fd = open(BUS_OPEN_PATH, O_WRONLY |
	    O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0))
		goto fail;
	if (d->n == 0) {
		file_done = 1;
		if (close(file_fd) != 0) {
			file_fd = -1;
			goto fail;
		}
		file_fd = -1;
		return;
	}
	if (write_exact(file_fd, d->data, (size_t)d->n, NULL) != 0)
		goto fail;
	ans.hdr.type = BUS_MSG_FILE_TAKEN;
	ans.hdr.len = sizeof(ans.u.file_taken);
	ans.u.file_taken.id = d->id;
	ans.u.file_taken.n = d->n;
	if (bus_conn_send(&bus, &ans) != 0)
		wlr_log(WLR_ERROR, "FILE_IN: FILE_TAKEN not sent");
	return;
fail:
	wlr_log(WLR_ERROR, "FILE_IN: %s: %s", BUS_OPEN_PATH, strerror(errno));
	if (file_fd >= 0)
		close(file_fd);
	file_fd = -1;
	file_done = 1;
	ans.hdr.type = BUS_MSG_FILE_FAILED;
	ans.hdr.len = sizeof(ans.u.file_failed);
	ans.u.file_failed.id = d->id;
	if (bus_conn_send(&bus, &ans) != 0)
		wlr_log(WLR_ERROR, "FILE_IN: FILE_FAILED not sent");
}

/*
 * SPAWN_STOP: the job's group signalled, TERM, then KILL.  A job whose
 * words still come never runs: refused.
 */
static void
bus_handle_spawn_stop(struct bus_msg *msg)
{
	struct spawn_track	*st;
	int			 sig;

	if (bus_msg_validate_spawn_id(&msg->u.spawn_stop) != 0) {
		wlr_log(WLR_ERROR, "SPAWN_STOP: invalid payload");
		return;
	}
	if ((st = spawn_job_find(msg->u.spawn_stop.id)) == NULL)
		return;
	wlr_log(WLR_INFO, "spawn: job %llu stopped",
	    (unsigned long long)st->id);
	if (st->own != 0) {
		own_end(st, 1);
		return;
	}
	if (st->words != NULL) {
		spawn_job_exit(st->id, 0, BUS_SPAWN_REFUSED);
		spawn_track_remove(st);
		return;
	}
	sig = st->stops++ == 0 ? SIGTERM : SIGKILL;
	/*
	 * A child not yet past its setsid has no group: the signal waits
	 * on it, blocked as ours are (the loop's signalfd), until it is.
	 */
	if (st->pgid > 0 && (kill(-st->pgid, sig) == 0 ||
	    (errno == ESRCH && st->pid > 0 && kill(st->pid, sig) == 0)))
		return;
	/*
	 * Its group empty and its leader reaped: what holds its pipes left
	 * the group (a setsid of its own), and no signal reaches it.  The
	 * job ends here, its pipes let go.
	 */
	if (st->reaped) {
		spawn_job_watch(st, 0);
		if (st->err_fd >= 0) {
			close(st->err_fd);
			st->err_fd = -1;
		}
		spawn_job_pipe_end(st, st->fd);
	}
}

/*
 * Build an envp array for spawned children.
 *
 * Security: use an allowlist — only safe variables from scrotwmd's
 * environ are copied.  Loader injection vectors (LD_PRELOAD,
 * LD_LIBRARY_PATH, LD_AUDIT, etc.) are blocked.  The user controls
 * additional variables via session_env[] in the config, which arrive
 * through cfg->envp[] and are already in scrotwmd's environ.
 *
 * Forced overrides:
 *   WAYLAND_DISPLAY  — the socket name only scrotwmd knows
 *   XDG_RUNTIME_DIR  — /tmp inside the container
 */
#define SPAWN_ENV_MAX	64

/* The renderer's device's path (ggpu_path), which a child's Mesa needs. */
static int			 renderer_path;

/*
 * Allowlist of environment variable prefixes that are safe to pass
 * into a contained process.  Anything not on this list is dropped.
 *
 * SECURITY: use exact name= matches, not bare prefixes.  A prefix
 * like "GTK_" would admit GTK_MODULES= which loads arbitrary .so
 * files — functionally equivalent to LD_PRELOAD.  Same for
 * QT_PLUGIN_PATH=, GDK_PIXBUF_MODULE_FILE=, MESA_LOADER_DRIVER_OVERRIDE=,
 * LIBGL_DRIVERS_PATH=, etc.
 */
static const char *env_allowlist[] = {
	"PATH=",
	"HOME=",
	"USER=",
	"SHELL=",
	"LANG=",
	"LANGUAGE=",
	"LC_",		/* LC_ALL, LC_CTYPE, etc. */
	"TERM=",
	/*
	 * DISPLAY is not inherited here.  Like the host compositor, this
	 * one hands each child the address of its OWN X server (see
	 * spawn_build_envp / xwl_display), so a stale or foreign DISPLAY
	 * cannot leak in from the environment.
	 */
	"DBUS_SESSION_BUS_ADDRESS=",
	/* The monitor's mappings' tag, for rescue's swmtool (dmcrypt_tag). */
	"SWM_DM_TAG=",
	/* GPU debug/override (safe — control output, not loading). */
	"MESA_DEBUG=",
	"MESA_NO_ERROR=",
	"MESA_GL_VERSION_OVERRIDE=",
	"MESA_GLSL_VERSION_OVERRIDE=",
	"LIBGL_ALWAYS_SOFTWARE=",
	"LIBGL_ALWAYS_INDIRECT=",
	/* Toolkit — specific safe variables only (not GTK_MODULES etc.). */
	"GDK_BACKEND=",
	"GDK_SCALE=",
	"GDK_DPI_SCALE=",
	"QT_QPA_PLATFORM=",
	"QT_SCALE_FACTOR=",
	"QT_SCREEN_SCALE_FACTORS=",
	"QT_AUTO_SCREEN_SCALE_FACTOR=",
	"GTK_THEME=",
	"GTK_IM_MODULE=",
	"NO_AT_BRIDGE=",
	NULL,
};

static int
env_allowed(const char *var)
{
	const char	**p;

	for (p = env_allowlist; *p != NULL; p++) {
		if (strncmp(var, *p, strlen(*p)) == 0)
			return (1);
	}
	return (0);
}

/*
 * The root's Chromium flags (chromium_flags.h), as "CHROME_FLAGS=..." in
 * buf: a session's programs take no environment from the host in a VM,
 * and a container's names only what its config says, so the root says
 * it.  0 for none: no file, or one off its shape, said once.
 */
static int
chromium_flags(char *buf, size_t len)
{
	static int	said;
	char		line[CHROMIUM_FLAGS_MAX + 2];
	FILE		*f;
	size_t		n;
	int		ok;

	if ((f = fopen(CHROMIUM_FLAGS_FILE, "re")) == NULL)
		return (0);
	ok = fgets(line, sizeof(line), f) != NULL;
	(void)fclose(f);
	if (!ok)
		return (0);
	n = strcspn(line, "\n");
	ok = line[n] == '\n';
	line[n] = '\0';
	if (!ok || !chromium_flags_ok(line)) {
		if (!said++)
			wlr_log(WLR_ERROR, "%s: not one line of --flags: "
			    "Chromium takes none", CHROMIUM_FLAGS_FILE);
		return (0);
	}
	return ((size_t)snprintf(buf, len, "CHROME_FLAGS=%s", line) < len);
}

static int
spawn_build_envp(char **out, int max, const char *token)
{
	extern char		**environ;
	static char		 tokenv[192];
	char			 wlbuf[PATH_MAX];
	struct passwd		*pw;
	int			 ei, i;
	int			 have_home, have_user;

	ei = 0;
	have_home = have_user = 0;

	/*
	 * WAYLAND_DISPLAY: always set from auto-detected socket.
	 * This is the one thing only scrotwmd knows.
	 */
	snprintf(wlbuf, sizeof(wlbuf), "WAYLAND_DISPLAY=%s",
	    wayland_socket_name);
	out[ei] = strdup(wlbuf);
	if (out[ei] == NULL) {
		out[0] = NULL;
		return (0);
	}
	ei++;

	/*
	 * DISPLAY: the session's own X server, when one is running.  Set
	 * here, never inherited (it is not on the env allowlist), so a
	 * child reaches this session's Xwayland and only this one.
	 */
	if (xwl_display[0] != '\0' && ei < max - 4) {
		char	dbuf[sizeof("DISPLAY=") + sizeof(xwl_display)];

		snprintf(dbuf, sizeof(dbuf), "DISPLAY=%s", xwl_display);
		out[ei] = strdup(dbuf);
		if (out[ei] != NULL)
			ei++;
	}

	/*
	 * On Venus alone, zink: a child's own Mesa takes the kernel's
	 * driver's name, virtio_gpu, and tries virgl, which a Venus device
	 * does not offer, then llvmpipe; it never reaches zink by itself.
	 * Set here, never inherited (the allowlist refuses it), as the
	 * agent's own Mesa is told (ggpu_path's swm_loader_driver).
	 */
	if (renderer_path == GGPU_VENUS && ei < max - 4) {
		out[ei] = strdup("MESA_LOADER_DRIVER_OVERRIDE=zink");
		if (out[ei] != NULL)
			ei++;
	}

	/*
	 * Copy allowlisted variables from scrotwmd's environ.
	 * Skip WAYLAND_DISPLAY and XDG_RUNTIME_DIR (we override them).
	 */
	if (environ != NULL) {
		for (i = 0; environ[i] != NULL && ei < max - 4; i++) {
			if (strncmp(environ[i], "WAYLAND_DISPLAY=", 16) == 0)
				continue;
			if (strncmp(environ[i], "XDG_RUNTIME_DIR=", 17) == 0)
				continue;
			/* The handler's directories first (open_place). */
			if (open_placed &&
			    (strncmp(environ[i], "XDG_DATA_DIRS=", 14) == 0 ||
			    strncmp(environ[i], "XDG_CONFIG_DIRS=", 16) == 0))
				continue;
			if (!env_allowed(environ[i]))
				continue;
			if (strncmp(environ[i], "HOME=", 5) == 0)
				have_home = 1;
			if (strncmp(environ[i], "USER=", 5) == 0)
				have_user = 1;
			out[ei++] = environ[i];
		}
	}

	for (i = 0; open_placed && i < 2 && ei < max - 4; i++)
		out[ei++] = open_env[i];

	/* The root's Chromium flags, as CHROME_FLAGS (chromium_flags). */
	{
		char	cbuf[sizeof("CHROME_FLAGS=") + CHROMIUM_FLAGS_MAX];

		if (ei < max - 4 && chromium_flags(cbuf, sizeof(cbuf)) &&
		    (out[ei] = strdup(cbuf)) != NULL)
			ei++;
	}

	/*
	 * XDG_RUNTIME_DIR: use scrotwmd's own value so spawned
	 * processes can find the Wayland socket.  The container
	 * launcher sets this to /tmp; fall back to /tmp if unset.
	 */
	{
		const char	*xrd;
		char		 xrdbuf[PATH_MAX];

		xrd = getenv("XDG_RUNTIME_DIR");
		if (xrd != NULL) {
			snprintf(xrdbuf, sizeof(xrdbuf),
			    "XDG_RUNTIME_DIR=%s", xrd);
			out[ei] = strdup(xrdbuf);
			if (out[ei] != NULL)
				ei++;
		} else {
			out[ei++] = (char *)"XDG_RUNTIME_DIR=/tmp";
		}
	}

	/*
	 * HOME and USER: add from getpwuid if not in environ.
	 * The user can override via session_env in the config.  Never
	 * in a guest: its identity came from PID 1, on the exec, and
	 * a passwd lookup there would read the volume's passwd — the
	 * one file the guest must never take its identity from — and
	 * load its NSS into the process that holds the wire.
	 */
	if (!guest && (!have_home || !have_user)) {
		pw = getpwuid(getuid());
		if (pw != NULL) {
			if (!have_home && pw->pw_dir != NULL) {
				char	buf[256];
				char	*s;
				snprintf(buf, sizeof(buf),
				    "HOME=%s", pw->pw_dir);
				s = strdup(buf);
				if (s != NULL)
					out[ei++] = s;
			}
			if (!have_user && pw->pw_name != NULL) {
				char	buf[128];
				char	*s;
				snprintf(buf, sizeof(buf),
				    "USER=%s", pw->pw_name);
				s = strdup(buf);
				if (s != NULL)
					out[ei++] = s;
			}
		}
	}

	/*
	 * Spawn-workspace activation token, minted by the parent.
	 * Static buffer: this runs post-fork in the child, whose
	 * address space is a copy — no reentrancy.
	 */
	if (token != NULL && token[0] != '\0' && ei < max - 1) {
		snprintf(tokenv, sizeof(tokenv),
		    "XDG_ACTIVATION_TOKEN=%s", token);
		out[ei++] = tokenv;
	}

	out[ei] = NULL;
	return (ei);
}

/*
 * A child, on workspace ws (0: none): argv run by /bin/sh, in a session
 * and group of its own, its signals unblocked, its stdin in_fd (-1:
 * ours), its stdout and stderr out_fd and err_fd (-1: /dev/null, never
 * ours, which in a guest is the serial console the suites read as a
 * witness and in a container the launcher's log), the environment
 * spawn_build_envp makes, in its HOME as a login would (one that is not
 * there, in /, where the agent is).  Its pid, or -1.
 *
 * /bin/sh is hard-coded: SHELL from environ may point to a binary that
 * doesn't exist in the container rootfs, or to a path an attacker
 * controls via session_env.  The compositor controls which program to
 * run via spawn_custom config.
 */
static pid_t
spawn_child(uint64_t ws, char *const argv[], int in_fd, int out_fd,
    int err_fd)
{
	char		 tokbuf[128];
	char		*envp[SPAWN_ENV_MAX];
	sigset_t	 set;
	pid_t		 pid;
	int		 i, nullfd = -1;

	/* Mint the spawn-workspace token in the parent (compositor
	 * side owns the token object; the child only exports it). */
	spawn_ws_token_mint(ws, tokbuf, sizeof(tokbuf));
	spawn_ws_left = ws;

	if ((pid = fork()) != 0) {
		if (pid < 0)
			wlr_log(WLR_ERROR, "spawn: fork: %s", strerror(errno));
		return (pid);
	}

	(void)setsid();
	sigemptyset(&set);
	(void)sigprocmask(SIG_SETMASK, &set, NULL);

	if (in_fd >= 0 && dup2(in_fd, STDIN_FILENO) != STDIN_FILENO)
		_exit(1);
	if ((out_fd < 0 || err_fd < 0) &&
	    (nullfd = open("/dev/null", O_WRONLY | O_CLOEXEC)) < 0)
		_exit(1);
	if (out_fd < 0)
		out_fd = nullfd;
	if (err_fd < 0)
		err_fd = nullfd;
	/* The child expects blocking I/O. */
	(void)fcntl(out_fd, F_SETFL, fcntl(out_fd, F_GETFL) & ~O_NONBLOCK);
	(void)fcntl(err_fd, F_SETFL, fcntl(err_fd, F_GETFL) & ~O_NONBLOCK);
	if (dup2(out_fd, STDOUT_FILENO) != STDOUT_FILENO ||
	    dup2(err_fd, STDERR_FILENO) != STDERR_FILENO)
		_exit(1);
	closefrom(STDERR_FILENO + 1);

	if (signal(SIGPIPE, SIG_DFL) == SIG_ERR)
		_exit(1);

	spawn_build_envp(envp, SPAWN_ENV_MAX, tokbuf);
	for (i = 0; envp[i] != NULL; i++)
		if (strncmp(envp[i], "HOME=", 5) == 0) {
			if (chdir(envp[i] + 5) != 0)
				(void)chdir("/");
			break;
		}

	execve("/bin/sh", argv, envp);
	_exit(127);
}

/*
 * SPAWN: the keyboard's program, its stdout and stderr logged, and its
 * end said (spawn_ended).  One that cannot be run so -- tracked, its
 * output read -- is refused, never run unwatched, and said over at once
 * (BUS_SPAWN_NOT_RUN).
 */
static void
bus_handle_spawn(struct bus_msg *msg)
{
	const char	*cmd = NULL;
	char		 run[BUS_SPAWN_CMD_MAX + sizeof("exec ")];
	char		*argv[4];

	if (bus_msg_validate_spawn(&msg->u.spawn) == 0)
		cmd = (const char *)msg->u.spawn.cmd;
	if (cmd == NULL || spawn_cmd_exec(cmd, run, sizeof(run)) < 0) {
		wlr_log(WLR_ERROR, "spawn: %s: refused: %s",
		    cmd != NULL ? cmd : "-", cmd == NULL ? "command empty or "
		    "not NUL-terminated" : "no command");
		spawn_done(BUS_SPAWN_NOT_RUN);
		return;
	}
	argv[0] = (char *)"/bin/sh";
	argv[1] = (char *)"-c";
	argv[2] = run;
	argv[3] = NULL;
	spawn_tracked(msg->u.spawn.ws, argv, cmd, 1);
}

/*
 * argv, a /bin/sh's (spawn_child), run on workspace ws with its output
 * logged under label, tracked as the keyboard's spawns are.  A SPAWN's
 * (spawn, 1) is answered SPAWN_DONE, refused or at its end; one of this
 * program's own (OPEN_HERE) is not.
 */
static void
spawn_tracked(uint64_t ws, char *const argv[], const char *label, int spawn)
{
	struct spawn_track	*st = NULL;
	const char		*why = NULL;
	pid_t			 pid = -1;
	int			 logpipe[2] = { -1, -1 };

	if (stopping)
		/* The stop has its groups: one started now would outlive it. */
		why = "stopping";
	else if (spawn_count >= SPAWN_TRACK_MAX)
		why = "the tracking table is full";
	else if ((st = spawn_track_new(0)) == NULL)
		why = "no memory";
	else if (pipe2(logpipe, O_NONBLOCK | O_CLOEXEC) != 0)
		why = "no pipe";
	else if ((st->source = wl_event_loop_add_fd(event_loop, logpipe[0],
	    WL_EVENT_READABLE, spawn_output_handler, st)) == NULL)
		why = "its output not watched";
	else {
		wlr_log(WLR_INFO, "spawn: %s", label);
		if ((pid = spawn_child(ws, argv, -1, logpipe[1],
		    logpipe[1])) < 0)
			why = "no fork";
	}
	if (logpipe[1] >= 0)
		close(logpipe[1]);
	if (why != NULL) {
		wlr_log(WLR_ERROR, "spawn: %s: refused: %s", label, why);
		if (st != NULL && st->source != NULL)
			wl_event_source_remove(st->source);
		if (logpipe[0] >= 0)
			close(logpipe[0]);
		free(st);
		if (spawn)
			spawn_done(BUS_SPAWN_NOT_RUN);
		return;
	}
	wlr_log(WLR_INFO, "spawn: child pid %d: %s", (int)pid, label);
	st->pid = pid;
	st->pgid = pid;	/* child setsid()s: pgid == pid */
	st->fd = logpipe[0];
	st->err_fd = -1;
	st->in_fd = -1;
	st->done = !spawn;
	/* Truncate command for log labels (intentional). */
	strlcpy(st->cmd, label, sizeof(st->cmd));
	spawn_table[spawn_count++] = st;
}

/* *fd closed, if open, and -1. */
static void
spawn_close(int *fd)
{
	if (*fd >= 0)
		close(*fd);
	*fd = -1;
}

/* A job refused: said, the compositor told, its slot let go. */
static void
spawn_job_refuse(struct spawn_track *st, const char *why)
{
	wlr_log(WLR_ERROR, "spawn: job %llu refused: %s",
	    (unsigned long long)st->id, why);
	spawn_job_exit(st->id, 0, BUS_SPAWN_REFUSED);
	spawn_track_remove(st);
}

/*
 * The job's words all here: it runs, each word as given, by /bin/sh -c
 * 'exec "$@"', which finds the program on its PATH; its stdout, stderr
 * and stdin each a pipe.  The stdin it held is written.
 */
static void
spawn_job_run(struct spawn_track *st)
{
	char		**argv;
	char		 *w;
	uint64_t	  i;
	pid_t		  pid;
	int		  out[2] = { -1, -1 }, err[2] = { -1, -1 };
	int		  in[2] = { -1, -1 };

	if (bus_spawn_words(st->words, st->words_len, st->argc) != 0) {
		spawn_job_refuse(st, "its words are not its argc's");
		return;
	}
	if ((argv = calloc(st->argc + 5, sizeof(*argv))) == NULL) {
		spawn_job_refuse(st, "no memory");
		return;
	}
	argv[0] = (char *)"/bin/sh";
	argv[1] = (char *)"-c";
	argv[2] = (char *)"exec \"$@\"";
	argv[3] = (char *)"sh";
	for (i = 0, w = st->words; i < st->argc; i++, w += strlen(w) + 1)
		argv[4 + i] = w;
	if (pipe2(out, O_NONBLOCK | O_CLOEXEC) != 0 ||
	    pipe2(err, O_NONBLOCK | O_CLOEXEC) != 0 ||
	    pipe2(in, O_CLOEXEC) != 0 ||
	    fcntl(in[1], F_SETFL, O_NONBLOCK) != 0) {
		wlr_log(WLR_ERROR, "spawn: pipe: %s", strerror(errno));
		pid = -1;
	} else
		pid = spawn_child(0, argv, in[0], out[1], err[1]);
	/* The child's ends; and ours too when it did not start. */
	spawn_close(&out[1]);
	spawn_close(&err[1]);
	spawn_close(&in[0]);
	if (pid < 0) {
		spawn_close(&out[0]);
		spawn_close(&err[0]);
		spawn_close(&in[1]);
		free(argv);
		spawn_job_refuse(st, "it did not start");
		return;
	}
	wlr_log(WLR_INFO, "spawn: job %llu, pid %d: %s, %llu words, %zu "
	    "bytes", (unsigned long long)st->id, (int)pid, st->words,
	    (unsigned long long)st->argc, st->words_len);
	strlcpy(st->cmd, st->words, sizeof(st->cmd));
	free(argv);
	free(st->words);
	st->words = NULL;
	st->pid = pid;
	st->pgid = pid;	/* child setsid()s: pgid == pid */
	st->fd = out[0];
	st->err_fd = err[0];
	st->in_fd = in[1];
	spawn_job_watch(st, 1);
	spawn_job_in_write(st);
}

/*
 * SPAWN_JOB: a slot for job id, its words to come in SPAWN_ARGs.  A job
 * that cannot be tracked, while the stop runs, or of an id that runs
 * already, is refused at once.
 */
static void
bus_handle_spawn_job(struct bus_msg *msg)
{
	const struct bus_spawn_job	*sj = &msg->u.spawn_job;
	struct spawn_track		*st;
	const char			*why = NULL;

	if (bus_msg_validate_spawn_job(sj) != 0) {
		wlr_log(WLR_ERROR, "SPAWN_JOB: invalid payload");
		if (sj->id != 0)
			spawn_job_exit(sj->id, 0, BUS_SPAWN_REFUSED);
		return;
	}
	if (stopping)
		why = "stopping";
	else if (spawn_count >= SPAWN_TRACK_MAX)
		why = "the tracking table is full";
	else if (spawn_job_find(sj->id) != NULL)
		why = "its id runs already";
	else if ((st = spawn_track_new(sj->id)) == NULL ||
	    (st->words = malloc(sj->len)) == NULL) {
		free(st);
		why = "no memory";
	}
	if (why != NULL) {
		wlr_log(WLR_ERROR, "spawn: job %llu refused: %s",
		    (unsigned long long)sj->id, why);
		spawn_job_exit(sj->id, 0, BUS_SPAWN_REFUSED);
		return;
	}
	st->argc = sj->argc;
	st->words_want = sj->len;
	spawn_table[spawn_count++] = st;
}

/* SPAWN_ARG: n bytes of a job's words; the last runs it. */
static void
bus_handle_spawn_arg(struct bus_msg *msg)
{
	const struct bus_spawn_data	*d = &msg->u.spawn_arg;
	struct spawn_track		*st;

	if (bus_msg_validate_spawn_arg(d) != 0) {
		wlr_log(WLR_ERROR, "SPAWN_ARG: invalid payload");
		return;
	}
	/* A job refused, or one that runs: nothing more of its words. */
	if ((st = spawn_job_find(d->id)) == NULL || st->words == NULL)
		return;
	if (st->words_len + d->n > st->words_want) {
		spawn_job_refuse(st, "more words than its SPAWN_JOB said");
		return;
	}
	memcpy(st->words + st->words_len, d->data, d->n);
	st->words_len += d->n;
	if (st->words_len == st->words_want)
		spawn_job_run(st);
}

/* --- a job of its own (bus_msg.h SPAWN_OWN) ----------------------------- */

/*
 * The real keyboard's save and copy out of a disposable into its owner
 * (scrotwmos.conf(5), save_out, copy_out).  The disposable's job sends
 * the newest file in BUS_OPEN_DIR, read here as the job's credit and the
 * bus allow, or the CLIPBOARD's text, as its stdout.  The owner's job
 * takes the bytes as its stdin: to name.partial in BUS_OWN_DIR, named
 * once whole and never over a file, or the CLIPBOARD (wl_clip.h, which
 * serves and wipes it as any copy).  Each is a job's, so the compositor's
 * window paces it and SPAWN_STOP ends it.  None has a stderr.
 */

/* The job over: status 0 done, 1 not; a FILE_IN's partial removed. */
static void
own_end(struct spawn_track *st, int bad)
{
	char	part[BUS_OWN_NAME_MAX + sizeof(".partial")];

	if (st->own == BUS_OWN_FILE_IN && st->own_dfd >= 0 && bad &&
	    st->own_name[0] != '\0') {
		(void)snprintf(part, sizeof(part), "%s.partial", st->own_name);
		(void)unlinkat(st->own_dfd, part, 0);
	}
	wlr_log(bad ? WLR_ERROR : WLR_INFO, "spawn: own job %llu %s",
	    (unsigned long long)st->id, bad ? "failed" : "done");
	spawn_job_exit(st->id, bad ? 1 << 8 : 0, 0);
	spawn_track_remove(st);
}

/* FILE_IN's stdin all written, or closed: named, or removed. */
static void
own_file_end(struct spawn_track *st)
{
	char	part[BUS_OWN_NAME_MAX + sizeof(".partial")];
	int	bad = st->own_bad || !st->in_end;

	(void)snprintf(part, sizeof(part), "%s.partial", st->own_name);
	if (!bad && renameat2(st->own_dfd, part, st->own_dfd, st->own_name,
	    RENAME_NOREPLACE) != 0) {
		wlr_log(WLR_ERROR, "spawn: own job %llu: %s: %s",
		    (unsigned long long)st->id, st->own_name, strerror(errno));
		bad = 1;
	}
	own_end(st, bad);
}

/*
 * CLIP_IN's stdin: gathered, taken; at its end, the CLIPBOARD.  Grown by
 * a copy, the old wiped: it may be a password.
 */
static void
own_clip_in(struct spawn_track *st, const struct bus_spawn_data *d)
{
	uint8_t	*clip;

	if (d->n > 0) {
		if (st->clip_len + d->n > BUS_OWN_CLIP_MAX ||
		    (clip = malloc(st->clip_len + d->n)) == NULL) {
			own_end(st, 1);
			return;
		}
		if (st->clip != NULL)
			memcpy(clip, st->clip, st->clip_len);
		memcpy(clip + st->clip_len, d->data, d->n);
		wl_clip_wipe(st->clip, st->clip_len);
		st->clip = clip;
		st->clip_len += d->n;
		spawn_job_taken(st->id, d->n);
		return;
	}
	if (st->clip_len == 0) {
		own_end(st, 1);
		return;
	}
	wl_clip_text_in((char *)st->clip, st->clip_len);
	st->clip = NULL;
	st->clip_len = 0;
	own_end(st, 0);
}

/*
 * The newest regular file in BUS_OPEN_DIR, open to read: each opened
 * first, no link followed and never waiting on a fifo, then known by its
 * descriptor; -1 none.
 */
static int
own_newest(void)
{
	struct dirent	*e;
	struct stat	 sb;
	struct timespec	 best = { 0, 0 };
	DIR		*d;
	int		 dfd, fd, keep = -1;

	if ((dfd = open(BUS_OPEN_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		return (-1);
	if ((d = fdopendir(dfd)) == NULL) {
		close(dfd);
		return (-1);
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || (fd = openat(dirfd(d), e->d_name,
		    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
			continue;
		if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || (keep >= 0 &&
		    (sb.st_mtim.tv_sec < best.tv_sec ||
		    (sb.st_mtim.tv_sec == best.tv_sec &&
		    sb.st_mtim.tv_nsec <= best.tv_nsec)))) {
			close(fd);
			continue;
		}
		if (keep >= 0)
			close(keep);
		keep = fd;
		best = sb.st_mtim;
	}
	closedir(d);
	return (keep);
}

/* FILE_IN: name.partial made new in BUS_OWN_DIR, its stdin; 0 or -1. */
static int
own_file_in(struct spawn_track *st, const char *name)
{
	const char	*home = getenv("HOME");
	char		 part[BUS_OWN_NAME_MAX + sizeof(".partial")];
	struct stat	 sb;
	int		 hfd, fd;

	if (home == NULL || home[0] != '/' ||
	    (hfd = open(home, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	if (mkdirat(hfd, BUS_OWN_DIR, 0700) != 0 && errno != EEXIST) {
		close(hfd);
		return (-1);
	}
	st->own_dfd = openat(hfd, BUS_OWN_DIR, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC);
	close(hfd);
	if (st->own_dfd < 0 || fstatat(st->own_dfd, name, &sb,
	    AT_SYMLINK_NOFOLLOW) == 0)
		return (-1);
	(void)snprintf(part, sizeof(part), "%s.partial", name);
	if ((fd = openat(st->own_dfd, part, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600)) < 0)
		return (-1);
	/* Made here: only now is a partial of this name ours to remove. */
	(void)strlcpy(st->own_name, name, sizeof(st->own_name));
	st->in_fd = fd;
	return (0);
}

/*
 * SPAWN_OWN: job id, the session's own.  Refused as SPAWN_JOB refuses;
 * one with nothing to do (no file, no text) or that cannot start ends
 * with status 1.
 */
static void
bus_handle_spawn_own(struct bus_msg *msg)
{
	const struct bus_spawn_own	*o = &msg->u.spawn_own;
	struct spawn_track		*st;
	const char			*why = NULL;
	int				 p[2], rv = 0;

	if (bus_msg_validate_spawn_own(o) != 0) {
		wlr_log(WLR_ERROR, "SPAWN_OWN: invalid payload");
		if (o->id != 0)
			spawn_job_exit(o->id, 0, BUS_SPAWN_REFUSED);
		return;
	}
	if (stopping)
		why = "stopping";
	else if (spawn_count >= SPAWN_TRACK_MAX)
		why = "the tracking table is full";
	else if (spawn_job_find(o->id) != NULL)
		why = "its id runs already";
	else if ((st = spawn_track_new(o->id)) == NULL)
		why = "no memory";
	if (why != NULL) {
		wlr_log(WLR_ERROR, "spawn: own job %llu refused: %s",
		    (unsigned long long)o->id, why);
		spawn_job_exit(o->id, 0, BUS_SPAWN_REFUSED);
		return;
	}
	spawn_table[spawn_count++] = st;
	st->own = o->what;
	st->reaped = 1;		/* no program */
	switch (o->what) {
	case BUS_OWN_FILE_OUT:
		(void)strlcpy(st->cmd, "save out", sizeof(st->cmd));
		rv = (st->fd = own_newest()) < 0 ? -1 : 0;
		break;
	case BUS_OWN_CLIP_OUT:
		(void)strlcpy(st->cmd, "copy out", sizeof(st->cmd));
		if (pipe2(p, O_NONBLOCK | O_CLOEXEC) != 0)
			rv = -1;
		else if (wl_clip_text_out(p[1]) != 0) {
			close(p[0]);
			rv = -1;
		} else
			st->fd = p[0];
		break;
	case BUS_OWN_FILE_IN:
		(void)strlcpy(st->cmd, "save in", sizeof(st->cmd));
		rv = own_file_in(st, o->name);
		break;
	case BUS_OWN_CLIP_IN:
		(void)strlcpy(st->cmd, "copy in", sizeof(st->cmd));
		break;
	}
	if (rv != 0) {
		own_end(st, 1);
		return;
	}
	wlr_log(WLR_INFO, "spawn: own job %llu: %s",
	    (unsigned long long)st->id, st->cmd);
	spawn_job_watch(st, 1);
}

static void
bus_handle_close(struct bus_msg *msg)
{
	struct swd_surface	*ss;
	uint64_t		 id;

	id = msg->u.surface_close.surface_id;
	ss = surface_find(id);
	if (ss == NULL) {
		wlr_log(WLR_INFO, "SURFACE_CLOSE: unknown surface %llu",
		    (unsigned long long)id);
		return;
	}

	if (!ss->mapped) {
		wlr_log(WLR_INFO, "SURFACE_CLOSE: surface %llu not mapped",
		    (unsigned long long)id);
		return;
	}

	wlr_log(WLR_INFO, "SURFACE_CLOSE: closing surface %llu",
	    (unsigned long long)id);

	if (ss->type == SWD_SURFACE_LAYER)
		/* Sends zwlr_layer_surface_v1.closed to client. */
		wlr_layer_surface_v1_destroy(ss->layer_surface);
	else if (ss->toplevel != NULL)
		wlr_xdg_toplevel_send_close(ss->toplevel);
}

static void
bus_handle_shutdown(void)
{
	wlr_log(WLR_INFO, "bus shutdown received");
	if (guest)
		guest_say("shutdown\n");
	wl_display_terminate(wl_dpy);
}

/*
 * KEYMAP: the compositor's active xkb keymap, delivered in-band as the
 * message payload (no descriptor).  Apply it to the bus keyboard so
 * forwarded keycodes resolve to the keysyms the host produced — the
 * built-in default only matches when the host also runs it.
 */
static void
bus_handle_keymap(void)
{
	struct xkb_context	*ctx;
	struct xkb_keymap	*keymap;
	char			*str;
	size_t			 size;

	str = bus_conn_take_keymap(&bus, &size);
	if (str == NULL || size == 0) {
		wlr_log(WLR_ERROR, "KEYMAP: no keymap bytes");
		free(str);
		return;
	}

	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	keymap = (ctx != NULL) ? xkb_keymap_new_from_buffer(ctx, str,
	    strnlen(str, size), XKB_KEYMAP_FORMAT_TEXT_V1,
	    XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
	free(str);
	if (keymap == NULL) {
		wlr_log(WLR_ERROR, "KEYMAP: compile failed");
		if (ctx != NULL)
			xkb_context_unref(ctx);
		return;
	}

	if (!wlr_keyboard_set_keymap(&bus_keyboard, keymap))
		wlr_log(WLR_ERROR, "KEYMAP: wlr_keyboard_set_keymap failed");
	else
		wlr_log(WLR_INFO,
		    "keymap updated from compositor (%zu bytes)", size);
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);
}

static void
bus_handle_msg(struct bus_msg *msg)
{
	switch (msg->hdr.type) {
	case BUS_MSG_PING:
		{
			struct bus_msg	reply;

			memset(&reply, 0, sizeof(reply));
			reply.hdr.type = BUS_MSG_PONG;
			reply.hdr.len = 0;
			if (bus_conn_send(&bus, &reply) != 0)
				wlr_log(WLR_ERROR, "bus send PONG failed");
		}
		break;
	case BUS_MSG_KEY:
		bus_handle_key(msg);
		break;
	case BUS_MSG_POINTER:
		bus_handle_pointer(msg);
		break;
	case BUS_MSG_ENTER:
		bus_handle_enter(msg);
		break;
	case BUS_MSG_LEAVE:
		bus_handle_leave(msg);
		break;
	case BUS_MSG_SCROLL:
		bus_handle_scroll(msg);
		break;
	case BUS_MSG_SURFACE_CONFIGURE:
		bus_handle_configure(msg);
		break;
	case BUS_MSG_OUTPUT_SIZE:
		bus_handle_output_size(msg);
		break;
	case BUS_MSG_BUF_FORMATS:
		bus_handle_buf_formats(msg);
		break;
	case BUS_MSG_BUF_RELEASE:
		bus_handle_buf_release(msg);
		break;
	case BUS_MSG_BUF_GIVE:
		bus_handle_buf_give(msg);
		break;
	case BUS_MSG_KEYMAP:
		bus_handle_keymap();
		break;
	case BUS_MSG_CLIP_SYNC:
		if (bus_msg_validate_clip_sync(&msg->u.clip_sync) != 0) {
			wlr_log(WLR_ERROR, "CLIP_SYNC: invalid payload");
			break;
		}
		clip_sync = (int)msg->u.clip_sync.on;
		wlr_log(WLR_INFO, "clipboard: primary and clipboard %s",
		    clip_sync ? "one" : "apart");
		break;
	case BUS_MSG_SURFACE_CLOSE:
		bus_handle_close(msg);
		break;
	case BUS_MSG_SPAWN:
		bus_handle_spawn(msg);
		break;
	case BUS_MSG_SPAWN_JOB:
		bus_handle_spawn_job(msg);
		break;
	case BUS_MSG_SPAWN_ARG:
		bus_handle_spawn_arg(msg);
		break;
	case BUS_MSG_SPAWN_OWN:
		bus_handle_spawn_own(msg);
		break;
	case BUS_MSG_SPAWN_IN:
		bus_handle_spawn_in(msg);
		break;
	case BUS_MSG_SPAWN_OUT_TAKEN:
		bus_handle_spawn_out_taken(msg);
		break;
	case BUS_MSG_SPAWN_STOP:
		bus_handle_spawn_stop(msg);
		break;
	case BUS_MSG_OPEN_TAKEN:
		bus_handle_open_taken(msg);
		break;
	case BUS_MSG_OPEN_DONE:
		bus_handle_open_done(msg);
		break;
	case BUS_MSG_FILE_IN:
		bus_handle_file_in(msg);
		break;
	case BUS_MSG_OPEN_HERE:
		bus_handle_open_here(msg);
		break;
	case BUS_MSG_SHUTDOWN:
		bus_handle_shutdown();
		break;
	case BUS_MSG_NET_PORT_ADD:
	case BUS_MSG_NET_PORT_DEL:
		/*
		 * The net VM's alone (bus_msg.h): a session's agent that
		 * gets one ends the connection, refused by name.
		 */
		wlr_log(WLR_ERROR, "bus: %s is the net VM's, shutting down",
		    bus_msg_type_name(msg->hdr.type));
		wl_display_terminate(wl_dpy);
		break;
	default:
		wlr_log(WLR_DEBUG, "bus: unhandled message type 0x%04x",
		    (unsigned)msg->hdr.type);
		break;
	}
}

/*
 * Called by wl_event_loop when the bus fd is readable.
 * Drives the nonblocking receive state machine.
 */
static int
bus_readable(int fd, uint32_t mask, void *data)
{
	struct bus_msg	msg;
	int		rv;

	/*
	 * The bus gone: its source removed too, as the stop runs the loop
	 * on (stop_order) and a hung-up fd would be ready at each turn.
	 */
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		wlr_log(WLR_ERROR, "bus fd hangup/error");
		wl_display_terminate(wl_dpy);
		wl_event_source_remove(bus_source);
		bus_source = NULL;
		return (0);
	}

	for (;;) {
		rv = bus_conn_recv_nb(&bus, &msg);
		if (rv == 0) {
			bus_handle_msg(&msg);
			continue;
		}
		if (rv == 1)
			break;	/* incomplete, wait for more data */

		/* rv == -1: error or EOF. */
		wlr_log(WLR_ERROR, "bus recv error, shutting down");
		wl_display_terminate(wl_dpy);
		wl_event_source_remove(bus_source);
		bus_source = NULL;
		break;
	}

	return (0);
}

/* --- the renderer -------------------------------------------------------- */

/*
 * The renderer and its allocator, built together: GLES2 through Mesa
 * on the session's render node, else pixman.  There is one node:
 * dom0 gives every other GPU no driver.  Each choice is one line,
 * its reason fixed text and the open's errno by name.  A GPU lost
 * (renderer->events.lost) rebuilds the pair from an idle callback, in
 * dom0's order.  After SWD_RENDERER_LOSSES losses no frame is built
 * again: pixman cannot draw the dma-bufs the clients still commit,
 * and linux-dmabuf cannot be withdrawn.
 */
#define SWD_RENDERER_LOSSES	3
#define SWD_LINUX_DMABUF_VERSION 4	/* as dom0's (bin/swm-wl/main.c) */

static int			 renderer_is_gles2;
static uint64_t		 renderer_rdev;	/* its render node, st_rdev */
static int			 renderer_node = -1;	/* a guest's, gfr_res */
static struct gfr_dev		 renderer_fences;	/* a guest's */
static PFNEGLCREATESYNCKHRPROC	 egl_create_sync;
static PFNEGLDESTROYSYNCKHRPROC	 egl_destroy_sync;
static PFNEGLDUPNATIVEFENCEFDANDROIDPROC egl_dup_fence;
static int			 renderer_losses;
static int			 renderer_stopped;
static struct wl_listener	 renderer_lost;
static struct wl_event_source	*renderer_rebuild;
static char			 renderer_why[64];

/*
 * Copy mode (GLES2): the frame built at a frame event, locked so the
 * swapchain cannot render into it, read into the region at the next.
 */
static struct wlr_buffer	*copy_pending;

static void	swd_renderer_lost(struct wl_listener *, void *);
static void	dbuf_drop(void);
static int	dbuf_start(void);
static void	dbuf_watch(void);
static const char *dbuf_why(void);

static const char *
swd_errno_name(int e)
{
	static char	buf[16];

	switch (e) {
	case EACCES:	return ("EACCES");
	case EPERM:	return ("EPERM");
	case ENOENT:	return ("ENOENT");
	case ENXIO:	return ("ENXIO");
	case ENODEV:	return ("ENODEV");
	case EBUSY:	return ("EBUSY");
	case EMFILE:	return ("EMFILE");
	case ENOMEM:	return ("ENOMEM");
	default:
		(void)snprintf(buf, sizeof(buf), "errno %d", e);
		return (buf);
	}
}

/* GLES2 and its allocator, or the reason there are none. */
static const char *
swd_renderer_gles2(void)
{
	struct wlr_renderer	*r;
	struct wlr_allocator	*a;
	struct stat		 st;
	char			 node[32], line[GGPU_LINE];
	int			 fd, i, e;

	e = ENOENT;
	for (i = GGPU_RENDER_MIN; i < GGPU_RENDER_MAX; i++) {
		(void)snprintf(node, sizeof(node), "/dev/dri/" GGPU_RENDER "%d",
		    i);
		if (stat(node, &st) == 0 && S_ISCHR(st.st_mode))
			break;
		if (errno != ENOENT)
			e = errno;
	}
	if (i == GGPU_RENDER_MAX) {
		if (e == ENOENT)
			return ("no render node");
		(void)snprintf(renderer_why, sizeof(renderer_why),
		    "render node: %s", swd_errno_name(e));
		return (renderer_why);
	}
	renderer_rdev = (uint64_t)st.st_rdev;
	if ((fd = open(node, O_RDWR | O_CLOEXEC)) == -1) {
		(void)snprintf(renderer_why, sizeof(renderer_why),
		    "render node: %s", swd_errno_name(errno));
		return (renderer_why);
	}
	/*
	 * A VM's device says its path (guest_gpu.h), and GLES2 is built
	 * for that path only: with no 3D, none is tried.  A real GPU says
	 * nothing.
	 */
	renderer_path = ggpu_path(fd, line, sizeof(line));
	if (line[0] != '\0')
		wlr_log(WLR_INFO, "%s", line);
	if (renderer_path == GGPU_NO3D) {
		(void)close(fd);
		return ("no 3D on the device");
	}
	/* EGL finds the device by the fd and opens its own. */
	r = wlr_gles2_renderer_create_with_drm_fd(fd);
	if (r == NULL) {
		(void)close(fd);
		return ("no GLES2 on the render node");
	}
	a = wlr_allocator_autocreate(wl_backend, r);
	if (a == NULL) {
		(void)close(fd);
		wlr_renderer_destroy(r);
		return ("no buffers for GLES2");
	}
	/*
	 * A guest keeps this file of the node for itself: a buffer's
	 * resource id is read through a handle imported into it and
	 * closed, which no other user of the node may share
	 * (xf86drm.h, drmPrimeFDToHandle).
	 */
	if (guest)
		renderer_node = fd;
	else
		(void)close(fd);
	wl_renderer = r;
	wl_allocator = a;
	return (NULL);
}

/* name is one of the space-separated words of exts. */
static int
egl_has(const char *exts, const char *name)
{
	const char	*p = exts;
	size_t		 n = strlen(name);

	while ((p = strstr(p, name)) != NULL) {
		if ((p == exts || p[-1] == ' ') &&
		    (p[n] == ' ' || p[n] == '\0'))
			return (1);
		p += n;
	}
	return (0);
}

/*
 * What a guest's frame can wait on (guest_frame.h): an EGL native fence
 * when the renderer makes them; else, on native context, its dma-buf.
 * Native context is told by the device's capset, not by EGL, whose
 * driver is virtio_gpu on either path (ggpu_path).
 */
static void
swd_renderer_fences(void)
{
	EGLDisplay	 dpy;
	const char	*exts;

	memset(&renderer_fences, 0, sizeof(renderer_fences));
	dpy = wlr_egl_get_display(wlr_gles2_renderer_get_egl(wl_renderer));
	if ((exts = eglQueryString(dpy, EGL_EXTENSIONS)) == NULL)
		exts = "";
	if (egl_has(exts, "EGL_ANDROID_native_fence_sync")) {
		egl_create_sync = (PFNEGLCREATESYNCKHRPROC)
		    eglGetProcAddress("eglCreateSyncKHR");
		egl_destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)
		    eglGetProcAddress("eglDestroySyncKHR");
		egl_dup_fence = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)
		    eglGetProcAddress("eglDupNativeFenceFDANDROID");
		renderer_fences.native = egl_create_sync != NULL &&
		    egl_destroy_sync != NULL && egl_dup_fence != NULL;
	}
	renderer_fences.nctx = renderer_path == GGPU_NCTX;
	wlr_log(WLR_INFO, "a frame waits on %s (%s)",
	    renderer_fences.native ? "its native fence" :
	    renderer_fences.nctx ? "its dma-buf" : "nothing",
	    renderer_fences.nctx ? "native context" : "not native context");
}

/*
 * The renderer's context priority, as EGL reads it back: wlroots asks
 * for high whenever EGL offers EGL_IMG_context_priority, and says only a
 * failure, at a level the log keeps, so it is read back here.
 */
static void
swd_renderer_priority(void)
{
	struct wlr_egl	*egl = wlr_gles2_renderer_get_egl(wl_renderer);
	EGLint		 p = 0;

	if (!eglQueryContext(wlr_egl_get_display(egl),
	    wlr_egl_get_context(egl), EGL_CONTEXT_PRIORITY_LEVEL_IMG, &p)) {
		wlr_log(WLR_INFO, "renderer: context priority not offered");
		return;
	}
	wlr_log(WLR_INFO, "renderer: context priority %s",
	    p == EGL_CONTEXT_PRIORITY_HIGH_IMG ? "high" :
	    p == EGL_CONTEXT_PRIORITY_MEDIUM_IMG ? "medium" :
	    p == EGL_CONTEXT_PRIORITY_LOW_IMG ? "low" : "unknown");
}

/* GLES2 came up: say so, and watch for its loss. */
static void
swd_renderer_hook(void)
{
	drmVersionPtr	 v;

	/* No GL context is current here: ask the kernel, not GL. */
	v = drmGetVersion(wlr_renderer_get_drm_fd(wl_renderer));
	wlr_log(WLR_INFO, "renderer gles2 (%s)",
	    v != NULL && v->name != NULL ? v->name : "unknown driver");
	if (v != NULL)
		drmFreeVersion(v);
	renderer_is_gles2 = 1;
	renderer_lost.notify = swd_renderer_lost;
	wl_signal_add(&wl_renderer->events.lost, &renderer_lost);
	/* A guest's frames and every copy-mode read wait on these. */
	swd_renderer_fences();
	swd_renderer_priority();
}

/* Build the pair into wl_renderer and wl_allocator, at start. */
static void
swd_renderer_pair(void)
{
	const char	*why;

	if ((why = swd_renderer_gles2()) == NULL) {
		swd_renderer_hook();
		return;
	}
	renderer_is_gles2 = 0;
	wl_renderer = wlr_pixman_renderer_create();
	if (wl_renderer == NULL)
		errx(1, "wlr_pixman_renderer_create failed");
	wl_allocator = wlr_allocator_autocreate(wl_backend, wl_renderer);
	if (wl_allocator == NULL)
		errx(1, "wlr_allocator_autocreate failed for pixman");
	wlr_log(WLR_INFO, "renderer pixman (%s)", why);
}

/* A frame built on the old renderer is not read on the new one. */
static void
copy_drop(void)
{
	if (copy_pending != NULL) {
		wlr_buffer_unlock(copy_pending);
		copy_pending = NULL;
	}
	fcopy_drop(1);
}

/* Before the renderer is destroyed: wlroots asserts no listener is left. */
static void
swd_renderer_unhook(void)
{
	if (renderer_rebuild != NULL) {
		wl_event_source_remove(renderer_rebuild);
		renderer_rebuild = NULL;
	}
	if (renderer_is_gles2) {
		wl_list_remove(&renderer_lost.link);
		renderer_is_gles2 = 0;
	}
	copy_drop();
	dbuf_drop();
	if (renderer_node >= 0) {
		(void)close(renderer_node);
		renderer_node = -1;
	}
}

/*
 * No more frames: the session shows its last one.  The old pair stays,
 * unhooked: it is not used again.
 */
static void
swd_renderer_stop(const char *why)
{
	swd_renderer_unhook();
	renderer_stopped = 1;
	wlr_log(WLR_ERROR, "renderer: %s, no more frames", why);
}

/*
 * After a loss, GLES2 again, never pixman: pixman cannot draw the
 * dma-bufs the clients commit, and linux-dmabuf cannot be withdrawn.
 * The new pair to the compositor and the output, and a new scene
 * output: one takes the renderer's sync timelines when it is made.
 * Then the old pair goes.  The clients' buffers were imported on the
 * old renderer, and the scene draws nothing for them until their next
 * buffer (types/buffer/client.c): every mapped toplevel and layer
 * surface is sent a configure, and a client that draws again shows.
 */
static void
swd_renderer_rebuild(void *data)
{
	struct wlr_renderer		*old_r;
	struct wlr_allocator		*old_a;
	struct wlr_output_layout_output	*lo;
	struct wlr_layer_surface_v1	*ls;
	struct swd_surface		*ss;
	const char			*why;

	(void)data;
	renderer_rebuild = NULL;
	if (renderer_losses >= SWD_RENDERER_LOSSES) {
		swd_renderer_stop("the GPU was lost too often");
		return;
	}
	old_r = wl_renderer;
	old_a = wl_allocator;
	swd_renderer_unhook();
	if ((why = swd_renderer_gles2()) != NULL) {
		swd_renderer_stop(why);
		return;
	}
	swd_renderer_hook();
	wlr_compositor_set_renderer(wl_compositor, wl_renderer);
	if (headless_output != NULL) {
		if (!wlr_output_init_render(headless_output, wl_allocator,
		    wl_renderer))
			errx(1, "renderer: the output takes no buffers");
		if (scene_output != NULL)
			wlr_scene_output_destroy(scene_output);
		lo = wlr_output_layout_get(output_layout, headless_output);
		scene_output = wlr_scene_output_create(scene, headless_output);
		if (lo == NULL || scene_output == NULL)
			errx(1, "renderer: no scene output for the new one");
		wlr_scene_output_layout_add_output(scene_layout, lo,
		    scene_output);
		wlr_output_schedule_frame(headless_output);
	}
	wlr_allocator_destroy(old_a);
	wlr_renderer_destroy(old_r);

	wl_list_for_each(ss, &surfaces, link) {
		if (!ss->mapped)
			continue;
		if (ss->type == SWD_SURFACE_XDG && ss->toplevel != NULL &&
		    ss->toplevel->base->initialized)
			wlr_xdg_surface_schedule_configure(ss->toplevel->base);
		else if (ss->type == SWD_SURFACE_LAYER &&
		    (ls = ss->layer_surface) != NULL && ls->initialized)
			wlr_layer_surface_v1_configure(ls,
			    ls->current.actual_width,
			    ls->current.actual_height);
	}
	/* The new allocator's swapchain, the same epoch, new serials. */
	if (dbs.bf.epoch != 0 && dbuf_why() == NULL)
		(void)dbuf_start();
}

static void
swd_renderer_lost(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	if (renderer_rebuild != NULL)
		return;			/* one rebuild for each loss */
	renderer_losses++;
	wlr_log(WLR_ERROR, "renderer: the GPU was lost (%d of %d)",
	    renderer_losses, SWD_RENDERER_LOSSES);
	renderer_rebuild = wl_event_loop_add_idle(event_loop,
	    swd_renderer_rebuild, NULL);
	if (renderer_rebuild == NULL)
		errx(1, "renderer: cannot schedule the rebuild");
}

/* --- frames as dma-bufs ------------------------------------------------- */

/*
 * dma-buf mode: dom0 offered modifiers in BUF_FORMATS for its own render
 * node, and this session draws with GLES2 on that node.  Frames are
 * built into a swapchain of its own, of the epoch's size, on dom0's
 * modifiers; each buffer goes to dom0 once (BUF_ADD, its fd beside it)
 * under a serial never used again, then by serial each frame (BUF_FRAME,
 * with the frame's damage).  A buffer in a BUF_FRAME is locked until
 * dom0's BUF_RELEASE of its serial, so the swapchain never renders into
 * one dom0 may still show.  Anything else -- pixman, n 0, another render
 * node, a GPU stopped -- copies (frame_copy, frame_readback).
 *
 * A guest on a 3D path: its bus carries no fd, so BUF_ADD names the
 * buffer's resource id, and dom0 asks the VM's vmm-gfx for it;
 * BUF_FORMATS's rdev 0 is dom0's GPU through the device.  The bus can
 * outrun the GPU work, so each frame waits for its own fence before it
 * is named (dbuf_wait), its buffer locked meanwhile, and a buffer's
 * BUF_ADD goes with its first frame, after a fence past its create.
 *
 * A dom0 of minor 7 makes the buffers: at each BUF_FORMATS the session
 * answers BUF_PICK, the one modifier its own allocator takes of dom0's,
 * or none and it copies; dom0 gives the epoch's buffers (BUF_GIVE), and
 * the swapchain is made on gv_alloc, which wraps them.  No BUF_ADD, no
 * BUF_REMOVE: the serials are dom0's.  A guest stays as above: its bus
 * carries no fd.
 */

/* dom0 gives the buffers: minor 7, and not a guest. */
static int
dbuf_given(void)
{
	return (!guest && bus.peer_minor >= BUS_MINOR_GPU_GIVE);
}

/* A buffer dom0 gave, wrapped: its fd a copy of the store's. */
struct gv_buffer {
	struct wlr_buffer		 base;
	struct wlr_dmabuf_attributes	 a;	/* every plane on fd[0] */
	uint64_t			 serial;
};

static void
gv_buffer_destroy(struct wlr_buffer *wb)
{
	struct gv_buffer	*b = wl_container_of(wb, b, base);

	wlr_buffer_finish(wb);
	fgv_unwrapped(&gv, b->serial);
	(void)close(b->a.fd[0]);
	free(b);
}

static bool
gv_buffer_get_dmabuf(struct wlr_buffer *wb, struct wlr_dmabuf_attributes *a)
{
	struct gv_buffer	*b = wl_container_of(wb, b, base);

	*a = b->a;
	return (true);
}

static const struct wlr_buffer_impl gv_buffer_impl = {
	.destroy = gv_buffer_destroy,
	.get_dmabuf = gv_buffer_get_dmabuf,
};

/*
 * The swapchain's next buffer: one dom0 gave this epoch, of the size and
 * the modifier picked, not wrapped now and not held by dom0; NULL, none
 * yet (fgv_next).
 */
static struct wlr_buffer *
gv_alloc_create(struct wlr_allocator *alloc, int w, int h,
    const struct wlr_drm_format *fmt)
{
	struct fgv_buf		*g;
	struct gv_buffer	*b;
	int			 fd, p;

	(void)alloc;
	if (fmt->format != DRM_FORMAT_XRGB8888 || fmt->len != 1 ||
	    (g = fgv_next(&gv, w, h, fmt->modifiers[0])) == NULL)
		return (NULL);
	if ((b = calloc(1, sizeof(*b))) == NULL ||
	    (fd = fcntl(g->fd, F_DUPFD_CLOEXEC, 0)) < 0) {
		free(b);
		fgv_unwrapped(&gv, g->ba.serial);
		return (NULL);
	}
	wlr_buffer_init(&b->base, &gv_buffer_impl, w, h);
	b->serial = g->ba.serial;
	b->a.width = w;
	b->a.height = h;
	b->a.format = DRM_FORMAT_XRGB8888;
	b->a.modifier = g->ba.modifier;
	b->a.n_planes = (int)g->ba.planes;
	for (p = 0; p < b->a.n_planes; p++) {
		b->a.offset[p] = (uint32_t)g->ba.offset[p];
		b->a.stride[p] = (uint32_t)g->ba.stride[p];
		b->a.fd[p] = fd;
	}
	return (&b->base);
}

/* Static, made once in main and never destroyed. */
static void
gv_alloc_destroy(struct wlr_allocator *alloc)
{
	(void)alloc;
}

static const struct wlr_allocator_interface gv_alloc_impl = {
	.create_buffer = gv_alloc_create,
	.destroy = gv_alloc_destroy,
};
/* The buffers dom0 holds, and a guest's frames that wait to be sent. */
static int
dbuf_held(void)
{
	return ((int)dbs.wait.n + bufs_held(&dbs.bufs));
}

/* Why this BUF_FORMATS leaves the session copying; NULL: it need not. */
static const char *
dbuf_why(void)
{
	if (renderer_stopped)
		return ("its GPU was stopped");
	if (!renderer_is_gles2)
		return ("pixman");
	if (dbs.bf.n == 0)
		return ("dom0 offers no modifier");
	if (guest)
		return (gfr_why(&renderer_fences, dbs.bf.rdev));
	if (dbs.bf.rdev != renderer_rdev)
		return ("dom0's render node is not this one");
	/* After a renderer loss: the epoch's answer stands. */
	if (dbuf_given() && gv.answered && !gv.picked)
		return ("it picked none this epoch");
	return (NULL);
}

static void
dbuf_unlock(void *b)
{
	wlr_buffer_unlock(b);
}

/*
 * The swapchain goes: each buffer dom0 has is removed (BUF_REMOVE; a
 * release that comes after names a serial no longer held, and is
 * dropped), and the locks held for dom0 are let go.  The serials are
 * never used again.  A guest's frames still waiting are never sent.
 */
static void
dbuf_drop(void)
{
	if (dbs.wait_src != NULL) {
		wl_event_source_remove(dbs.wait_src);
		dbs.wait_src = NULL;
	}
	gfr_clear(&dbs.wait, dbuf_unlock);
	/*
	 * A buffer dom0 gave is its own, never removed: what it holds
	 * stays held in gv till its release.
	 */
	bufs_drop(&dbs.bufs, dbuf_given() ? NULL : &bus);
	if (dbs.sc != NULL) {
		wlr_swapchain_destroy(dbs.sc);
		dbs.sc = NULL;
	}
	dbs.owed = 0;
}

/*
 * The modifier of fmt's this session's allocator takes at w by h, as
 * dom0's bus_buf_probe asks its own: of a buffer never rendered, so
 * with no pages.  0, or -1.
 */
static int
dbuf_probe(int w, int h, const struct wlr_drm_format *fmt, uint64_t *mod)
{
	struct wlr_dmabuf_attributes	 a;
	struct wlr_buffer		*b;
	int				 ok;

	if ((b = wlr_allocator_create_buffer(wl_allocator, w, h, fmt)) ==
	    NULL)
		return (-1);
	if ((ok = wlr_buffer_get_dmabuf(b, &a)))
		*mod = a.modifier;
	wlr_buffer_drop(b);
	return (ok ? 0 : -1);
}

/*
 * A swapchain for the last BUF_FORMATS, in one call with no frame
 * between: the output takes the epoch's size exactly (no clamp to the
 * region: no frame goes through it), the swapchain is made on dom0's
 * modifiers, and a whole frame is owed.  0, or -1: it copies.
 */
static int
dbuf_start(void)
{
	struct wlr_output_state	 ostate;
	struct wlr_drm_format	 fmt;
	uint64_t		 mods[BUS_BUF_MODIFIERS];
	int			 w = (int)dbs.bf.width, h = (int)dbs.bf.height;

	wlr_output_state_init(&ostate);
	wlr_output_state_set_custom_mode(&ostate, w, h, 60000);
	if (!wlr_output_commit_state(headless_output, &ostate)) {
		wlr_output_state_finish(&ostate);
		wlr_log(WLR_ERROR, "frames copied (the output takes no %dx%d)",
		    w, h);
		return (-1);
	}
	wlr_output_state_finish(&ostate);
	/*
	 * The output's own buffers draw nothing in this mode (the mode
	 * commit made one): freed, as wlroots frees them for a disabled
	 * output; the copy path makes them again.  Nothing locks them:
	 * the copy pending was dropped first.
	 */
	wlr_swapchain_destroy(headless_output->swapchain);
	headless_output->swapchain = NULL;
	/*
	 * dom0 gives: the one modifier of its this session's allocator
	 * takes, picked once an epoch, and the swapchain on it alone.
	 */
	if (dbuf_given()) {
		memcpy(mods, dbs.bf.modifier, sizeof(mods));
		memset(&fmt, 0, sizeof(fmt));
		fmt.format = DRM_FORMAT_XRGB8888;
		fmt.len = fmt.capacity = (size_t)dbs.bf.n;
		fmt.modifiers = mods;
		if (!gv.answered &&
		    dbuf_probe(w, h, &fmt, &gv.modifier) != 0) {
			wlr_log(WLR_ERROR, "frames copied (no buffer of this "
			    "GPU's on dom0's modifiers)");
			return (-1);
		}
		dbs.sc = bufs_swapchain(&gv_alloc, w, h, &gv.modifier, 1);
	} else
		dbs.sc = bufs_swapchain(wl_allocator, w, h, dbs.bf.modifier,
		    (size_t)dbs.bf.n);
	if (dbs.sc == NULL) {
		wlr_log(WLR_ERROR, "frames copied (no swapchain on dom0's "
		    "modifiers)");
		return (-1);
	}
	dbs.whole = 1;
	wlr_output_update_needs_frame(headless_output);
	return (0);
}

/*
 * To a dom0 that gives, the epoch's one BUF_PICK: in dma-buf mode the
 * modifier picked, n 1; else n 0, and the session copies.  The answer
 * stands for the epoch, past a renderer loss (dbuf_why).
 */
static void
dbuf_pick(void)
{
	struct bus_msg	msg;

	if (!dbuf_given())
		return;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_PICK;
	msg.hdr.len = sizeof(msg.u.buf_pick);
	msg.u.buf_pick.epoch = gv.bf.epoch;
	if (dbs.sc != NULL) {
		msg.u.buf_pick.n = 1;
		msg.u.buf_pick.modifier = gv.modifier;
	}
	gv.answered = 1;
	gv.picked = dbs.sc != NULL;
	(void)bufs_send(&bus, &msg, -1);
}

/*
 * BUF_FORMATS: a new epoch.  Whatever the mode, the old swapchain goes;
 * then dma-buf mode on a new one, or copy at the epoch's size, as
 * OUTPUT_SIZE sets it.  The mode said when it changes.
 */
static void
bus_handle_buf_formats(struct bus_msg *msg)
{
	const char	*why;
	int		 was = dbs.sc != NULL;

	if (bus_msg_validate_buf_formats(&msg->u.buf_formats) != 0) {
		wlr_log(WLR_ERROR, "BUF_FORMATS: invalid payload");
		return;
	}
	/* dom0's buffers of the old epoch go as their wraps do. */
	fgv_epoch(&gv, &msg->u.buf_formats);
	if (headless_output == NULL) {
		dbuf_pick();
		return;
	}
	/* A copy built before is of the old epoch: never sent after. */
	copy_drop();
	dbuf_drop();
	dbs.bf = msg->u.buf_formats;
	if ((why = dbuf_why()) == NULL && dbuf_start() == 0) {
		dbuf_pick();
		if (!was)
			wlr_log(WLR_INFO, "frames as dma-bufs, %llu modifiers "
			    "at %llux%llu", (unsigned long long)dbs.bf.n,
			    (unsigned long long)dbs.bf.width,
			    (unsigned long long)dbs.bf.height);
		return;
	}
	dbuf_pick();
	if (why != NULL && (was || !dbs.said)) {
		dbs.said = 1;
		wlr_log(WLR_INFO, "frames copied (%s)", why);
	}
	(void)headless_output_set((int)dbs.bf.width, (int)dbs.bf.height);
	/* The copy path's buffers are the output's: a whole frame. */
	wlr_output_update_needs_frame(headless_output);
}

/* BUF_RELEASE: dom0 no longer shows these; a frame owed is built. */
static void
bus_handle_buf_release(struct bus_msg *msg)
{
	uint64_t	i;

	if (bus_msg_validate_buf_release(&msg->u.buf_release) != 0) {
		wlr_log(WLR_ERROR, "BUF_RELEASE: invalid payload");
		return;
	}
	for (i = 0; i < msg->u.buf_release.n; i++) {
		fgv_released(&gv, msg->u.buf_release.serial[i]);
		(void)bufs_release(&dbs.bufs, msg->u.buf_release.serial[i]);
	}
	if (dbs.owed) {
		dbs.owed = 0;
		wlr_output_schedule_frame(headless_output);
	}
}

/*
 * BUF_GIVE: a buffer dom0 made for the epoch, its fd beside it, kept in
 * gv (fgv_take); a frame owed is built.  One of an epoch gone is late,
 * not wrong.  Anything else is dom0's bug, and stops here.
 */
static void
bus_handle_buf_give(struct bus_msg *msg)
{
	const char	*why;
	int		 fd = bus_conn_take_fd(&bus);

	if (!dbuf_given() || msg->u.buf_give.epoch != gv.bf.epoch) {
		if (fd >= 0)
			(void)close(fd);
		wlr_log(dbuf_given() ? WLR_DEBUG : WLR_ERROR, "BUF_GIVE: %s",
		    dbuf_given() ? "of an epoch gone" : "from a dom0 that "
		    "does not give");
		return;
	}
	if ((why = fgv_take(&gv, &msg->u.buf_give, fd)) != NULL) {
		wlr_log(WLR_ERROR, "BUF_GIVE: %s", why);
		return;
	}
	if (dbs.owed) {
		dbs.owed = 0;
		wlr_output_schedule_frame(headless_output);
	}
}

/*
 * The buffer's serial, BUF_ADD sent the first time it is framed; 0.  A
 * guest's names its resource id, with no fd beside it.
 */
static uint64_t
dbuf_serial(struct wlr_buffer *b)
{
	struct wlr_dmabuf_attributes	 a;
	struct gv_buffer		*gb;
	struct bus_msg			 msg;
	uint64_t			 serial;
	uint32_t			 res = 0;

	if ((serial = bufs_serial(&dbs.bufs, b)) != 0)
		return (serial);
	/* dom0 gave it: its serial is dom0's, and dom0 has it. */
	if (dbuf_given()) {
		if (b->impl != &gv_buffer_impl) {
			wlr_log(WLR_ERROR, "a frame buffer dom0 did not give");
			return (0);
		}
		gb = wl_container_of(b, gb, base);
		if (bufs_add(&dbs.bufs, b, gb->serial) != 0) {
			wlr_log(WLR_ERROR, "a frame buffer past the slots");
			return (0);
		}
		return (gb->serial);
	}
	if (!bufs_room(&dbs.bufs) || !wlr_buffer_get_dmabuf(b, &a) ||
	    a.n_planes < 1 || a.n_planes > BUS_BUF_PLANES) {
		wlr_log(WLR_ERROR, "a frame buffer has no dma-buf to send");
		return (0);
	}
	/* The device names no buffer of it: every frame would fail so. */
	if (guest && gfr_res(renderer_node, a.fd[0], &res) != 0) {
		wlr_log(WLR_ERROR, "frames copied (no resource id for a frame "
		    "buffer)");
		dbuf_drop();
		wlr_output_update_needs_frame(headless_output);
		return (0);
	}
	bufs_add_msg(&msg, dbs.bf.epoch, dbs.serial + 1, b, &a, res);
	/* Not sent: dom0 never has it, so it is never framed or held. */
	if (bufs_send(&bus, &msg, guest ? -1 : a.fd[0]) != 0)
		return (0);
	(void)bufs_add(&dbs.bufs, b, ++dbs.serial);
	return (dbs.serial);
}

/*
 * BUF_FRAME of b with damage bf, its buffer added first; n 0 while a
 * whole frame is owed.  The buffer is locked until its release.  A frame
 * not sent leaves the next one owed whole: dom0 missed its damage.
 */
static void
dbuf_send_frame(struct wlr_buffer *b, const struct bus_buf_frame *bf)
{
	struct bus_msg	msg;
	uint64_t	serial;

	if ((serial = dbuf_serial(b)) == 0) {
		dbs.whole = 1;
		return;
	}
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_FRAME;
	msg.hdr.len = sizeof(msg.u.buf_frame);
	if (!dbs.whole)
		msg.u.buf_frame = *bf;
	msg.u.buf_frame.serial = serial;
	/* Not sent: no release comes, so it is not held. */
	if (bufs_send(&bus, &msg, -1) != 0) {
		dbs.whole = 1;
		return;
	}
	bufs_hold(&dbs.bufs, b);
	fgv_framed(&gv, serial);
	dbs.whole = 0;
}

/*
 * The oldest frames' fences signaled: each sent, in the order built.  A
 * frame not sent is not held: its buffer is free again, and a frame owed
 * is built, as at a release, for none comes for it.
 */
static int
dbuf_waited(int fd, uint32_t mask, void *data)
{
	struct gfr_frame	f;
	int			n = dbuf_held();

	(void)fd;
	(void)mask;
	(void)data;
	wl_event_source_remove(dbs.wait_src);
	dbs.wait_src = NULL;
	while (gfr_ready(&dbs.wait, &f) == 1) {
		dbuf_send_frame(f.b, &f.bf);
		wlr_buffer_unlock(f.b);		/* the wait's lock */
	}
	if (dbs.owed && dbuf_held() < n) {
		dbs.owed = 0;
		wlr_output_schedule_frame(headless_output);
	}
	dbuf_watch();
	return (0);
}

/* The oldest waiting frame's fence watched, never waited on. */
static void
dbuf_watch(void)
{
	int	fd;

	if (dbs.wait_src != NULL || (fd = gfr_head(&dbs.wait)) < 0)
		return;
	/* The loop takes a copy of fd; the queue closes its own. */
	dbs.wait_src = wl_event_loop_add_fd(event_loop, fd,
	    WL_EVENT_READABLE, dbuf_waited, NULL);
	if (dbs.wait_src == NULL)
		errx(1, "frames: cannot watch a frame's fence");
}

/*
 * The fence of the frame just built, a sync file: an EGL native fence
 * of the GL work sent so far, the frame's among it.  -1: none.  The
 * context is the renderer's, made current here and the one before put
 * back, as wlroots does around its own GL work.
 */
static int
dbuf_fence(void)
{
	static const EGLint	 attr[] = {
		EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
		EGL_NO_NATIVE_FENCE_FD_ANDROID,
		EGL_NONE,
	};
	struct wlr_egl		*egl;
	EGLDisplay		 dpy, old_dpy;
	EGLContext		 old_ctx;
	EGLSurface		 old_draw, old_read;
	EGLSyncKHR		 s;
	int			 fd = -1;

	if (!renderer_fences.native)
		return (-1);
	egl = wlr_gles2_renderer_get_egl(wl_renderer);
	dpy = wlr_egl_get_display(egl);
	old_dpy = eglGetCurrentDisplay();
	old_ctx = eglGetCurrentContext();
	old_draw = eglGetCurrentSurface(EGL_DRAW);
	old_read = eglGetCurrentSurface(EGL_READ);
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
	    wlr_egl_get_context(egl)))
		return (-1);
	s = egl_create_sync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, attr);
	if (s != EGL_NO_SYNC_KHR) {
		fd = egl_dup_fence(dpy, s);
		(void)egl_destroy_sync(dpy, s);
	}
	if (old_dpy == EGL_NO_DISPLAY)
		(void)eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
		    EGL_NO_CONTEXT);
	else
		(void)eglMakeCurrent(old_dpy, old_draw, old_read, old_ctx);
	return (fd < 0 ? -1 : fd);
}

/*
 * A guest's frame: it waits for its fence, its buffer locked, behind
 * every frame built before it.  With no fence to wait on, the frames are
 * copied from now on.
 */
static void
dbuf_wait(struct wlr_buffer *b, const struct bus_buf_frame *bf)
{
	struct wlr_dmabuf_attributes	 a;
	struct gfr_frame		 f;

	f.fd = -1;
	if (wlr_buffer_get_dmabuf(b, &a))
		f.fd = gfr_wait_fd(&renderer_fences, dbuf_fence(), a.fd[0]);
	if (f.fd < 0) {
		wlr_log(WLR_ERROR, "frames copied (no fence for a frame)");
		dbuf_drop();
		wlr_output_update_needs_frame(headless_output);
		return;
	}
	f.b = wlr_buffer_lock(b);
	f.bf = *bf;
	/* Each waiting buffer is locked: the swapchain has no more. */
	if (gfr_push(&dbs.wait, &f) != 0)
		errx(1, "frames: more waiting than the swapchain's buffers");
	dbuf_watch();
}

/*
 * A frame built into the swapchain: BUF_FRAME of its buffer with the
 * frame's damage, the change since the frame before
 * (wlr_scene_output_build_state); n 0, the whole frame, when owed; more
 * than 16 rects, their extents; none, no BUF_FRAME.  A guest's waits for
 * its fence first.
 */
static void
dbuf_frame(struct wlr_output_state *state)
{
	struct bus_buf_frame	 bf;
	pixman_region32_t	 dmg;

	pixman_region32_init(&dmg);
	if (!dbs.whole && (state->committed & WLR_OUTPUT_STATE_DAMAGE))
		pixman_region32_intersect_rect(&dmg, &state->damage, 0, 0,
		    state->buffer->width, state->buffer->height);
	if (!dbs.whole && !pixman_region32_not_empty(&dmg)) {
		pixman_region32_fini(&dmg);
		return;
	}
	bufs_damage(&bf, &dmg, dbs.whole);
	pixman_region32_fini(&dmg);
	if (guest)
		dbuf_wait(state->buffer, &bf);
	else
		dbuf_send_frame(state->buffer, &bf);
}

/*
 * Where a w x h frame at stride w * 4 is written: the shm region (a
 * guest's window), or a guest's GPU device buffer of that size.  NULL:
 * nowhere, said by gkms_buffer.
 */
static void *
frame_target(uint32_t w, uint32_t h)
{
	if (guest_card < 0)
		return (shm_base);
	return (gkms_buffer(guest_card, w, h));
}

/*
 * Copy mode's read that never waits (frame_copy.h): the GL glue.  Every
 * GLES 3.0 entry point is the renderer's EGL's (eglGetProcAddress), so
 * neither the host's link nor the agent's static one changes.  Each
 * touch ends with the pack buffer 0, the read framebuffer 0 and the old
 * context current: wlroots resets no pack buffer, and one left bound
 * would turn screencopy's read into a write into a PBO.
 */
static struct {
	const GLubyte	*(*GetString)(GLenum);
	void		 (*BindFramebuffer)(GLenum, GLuint);
	void		 (*BindBuffer)(GLenum, GLuint);
	void		 (*GenBuffers)(GLsizei, GLuint *);
	void		 (*DeleteBuffers)(GLsizei, const GLuint *);
	void		 (*BufferData)(GLenum, GLsizeiptr, const void *,
			    GLenum);
	void		 (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum,
			    GLenum, void *);
	GLsync		 (*FenceSync)(GLenum, GLbitfield);
	GLenum		 (*ClientWaitSync)(GLsync, GLbitfield, GLuint64);
	void		 (*DeleteSync)(GLsync);
	void		 (*Flush)(void);
	void		*(*MapBufferRange)(GLenum, GLintptr, GLsizeiptr,
			    GLbitfield);
	GLboolean	 (*UnmapBuffer)(GLenum);
	GLenum		 (*GetGraphicsResetStatus)(void);	/* or NULL */
} gl;

static struct frame_copy	 fcopy;
static int			 fcopy_mode;	/* 0 not asked, 1 no wait, -1 */
static int			 fcopy_said;	/* the first read's line */
static struct wlr_buffer	*fcopy_buffer;	/* the frame fc_issue reads */
static GLuint			 fcopy_pbo[FC_SLOTS];
static uint64_t			 fcopy_pbo_size[FC_SLOTS];
static struct wl_event_source	*fcopy_watch_src;
static int			 fcopy_watch_fd = -1;
static uint64_t		 fcopy_watch_at;	/* its slot's issue */
static struct wl_event_source	*fcopy_timer;

/*
 * The context before ours, put back by fcopy_leave; none before is left
 * at the renderer's, current: NVIDIA's release of a context waits for
 * its work, the read too.
 */
struct fcopy_ctx {
	EGLDisplay	dpy;
	EGLContext	ctx;
	EGLSurface	draw, read;
};

/* The renderer's context made current, the old one kept.  0, or -1. */
static int
fcopy_enter(struct fcopy_ctx *c)
{
	struct wlr_egl	*egl = wlr_gles2_renderer_get_egl(wl_renderer);

	c->dpy = eglGetCurrentDisplay();
	c->ctx = eglGetCurrentContext();
	c->draw = eglGetCurrentSurface(EGL_DRAW);
	c->read = eglGetCurrentSurface(EGL_READ);
	return (eglMakeCurrent(wlr_egl_get_display(egl), EGL_NO_SURFACE,
	    EGL_NO_SURFACE, wlr_egl_get_context(egl)) ? 0 : -1);
}

static void
fcopy_leave(const struct fcopy_ctx *c)
{
	if (gl.BindBuffer != NULL)
		gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	if (gl.BindFramebuffer != NULL)
		gl.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	if (c->dpy != EGL_NO_DISPLAY)
		(void)eglMakeCurrent(c->dpy, c->draw, c->read, c->ctx);
}

/*
 * Whether this renderer reads without waiting: GLES 3.0 or later, BGRA
 * reads, and every entry point.  Asked once a renderer, with its context
 * current.  Else the waiting read stays, said once with why.
 */
static int
fcopy_ask(void)
{
	struct fcopy_ctx	 c;
	const char		*ver, *ext, *why = NULL;

	if (fcopy_mode != 0)
		return (fcopy_mode);
#define GLP(n)	(gl.n = (void *)eglGetProcAddress("gl" #n))
	GLP(GetString);
	GLP(BindFramebuffer);
	GLP(BindBuffer);
	GLP(GenBuffers);
	GLP(DeleteBuffers);
	GLP(BufferData);
	GLP(ReadPixels);
	GLP(FenceSync);
	GLP(ClientWaitSync);
	GLP(DeleteSync);
	GLP(Flush);
	GLP(MapBufferRange);
	GLP(UnmapBuffer);
#undef GLP
	gl.GetGraphicsResetStatus = (GLenum (*)(void))
	    eglGetProcAddress("glGetGraphicsResetStatusKHR");
	if (gl.GetString == NULL || gl.BindFramebuffer == NULL ||
	    gl.BindBuffer == NULL || gl.GenBuffers == NULL ||
	    gl.DeleteBuffers == NULL || gl.BufferData == NULL ||
	    gl.ReadPixels == NULL || gl.FenceSync == NULL ||
	    gl.ClientWaitSync == NULL || gl.DeleteSync == NULL ||
	    gl.Flush == NULL || gl.MapBufferRange == NULL ||
	    gl.UnmapBuffer == NULL)
		why = "no GLES 3.0 entry points";
	else if (fcopy_enter(&c) != 0)
		why = "no context";
	else {
		ver = (const char *)gl.GetString(GL_VERSION);
		ext = (const char *)gl.GetString(GL_EXTENSIONS);
		if (ver == NULL || strncmp(ver, "OpenGL ES ", 10) != 0 ||
		    ver[10] < '3' || ver[10] > '9')
			why = "GLES below 3.0";
		else if (ext == NULL || !egl_has(ext,
		    "GL_EXT_read_format_bgra"))
			why = "no GL_EXT_read_format_bgra";
		fcopy_leave(&c);
	}
	if (why != NULL) {
		wlr_log(WLR_ERROR, "frames copied, with a wait (%s)", why);
		fcopy_mode = -1;
	} else
		fcopy_mode = 1;
	return (fcopy_mode);
}

static struct fcopy_ctx	fcopy_held;	/* between begin and end, map and
					 * unmap */

static int
fcopy_begin(void *arg, int slot, uint32_t w, uint32_t h)
{
	uint64_t	size = (uint64_t)w * FC_BPP * h;

	(void)arg;
	if (fcopy_enter(&fcopy_held) != 0)
		return (-1);
	if (fcopy_pbo[slot] == 0)
		gl.GenBuffers(1, &fcopy_pbo[slot]);
	gl.BindBuffer(GL_PIXEL_PACK_BUFFER, fcopy_pbo[slot]);
	if (fcopy_pbo_size[slot] != size) {
		gl.BufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)size, NULL,
		    GL_STREAM_READ);
		fcopy_pbo_size[slot] = size;
	}
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER,
	    wlr_gles2_renderer_get_buffer_fbo(wl_renderer, fcopy_buffer));
	return (0);
}

/* Row y of the read is row y of the buffer, no flip, as wlroots reads. */
static void
fcopy_read(void *arg, int slot, uint32_t w, const struct fc_band *b)
{
	(void)arg;
	(void)slot;
	gl.ReadPixels(0, (GLint)b->y, (GLsizei)w, (GLsizei)b->h, GL_BGRA_EXT,
	    GL_UNSIGNED_BYTE,
	    (void *)(uintptr_t)((uint64_t)b->y * w * FC_BPP));
}

/*
 * An EGL native fence, a sync file, of the work sent so far, the
 * context the renderer's and current, as dbuf_fence makes one.  -1:
 * none.
 */
static int
fcopy_native(void)
{
	struct wlr_egl		*egl;
	EGLDisplay		 dpy;
	EGLSyncKHR		 s;
	static const EGLint	 attr[] = {
		EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
		EGL_NO_NATIVE_FENCE_FD_ANDROID,
		EGL_NONE,
	};
	int			 fd = -1;

	if (!renderer_fences.native)
		return (-1);
	egl = wlr_gles2_renderer_get_egl(wl_renderer);
	dpy = wlr_egl_get_display(egl);
	s = egl_create_sync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, attr);
	if (s != EGL_NO_SYNC_KHR) {
		fd = egl_dup_fence(dpy, s);
		(void)egl_destroy_sync(dpy, s);
	}
	return (fd < 0 ? -1 : fd);
}

/*
 * The read's fence: a sync file where EGL makes one, else a GL sync
 * object, which fc_issue flushes.  A test build (SWD_COPY_GL_SYNC)
 * takes the GL sync object always, so the e2e leg tests it on a GPU
 * with native fences.
 */
static int
fcopy_fence(void *arg, int *fd, void **sync)
{
	(void)arg;
	*sync = NULL;
#ifdef SWD_COPY_GL_SYNC
	*fd = -1;
	(void)fcopy_native;
#else
	if ((*fd = fcopy_native()) >= 0)
		return (0);
#endif
	*sync = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	return (*sync != NULL ? 0 : -1);
}

static void
fcopy_flush(void *arg)
{
	(void)arg;
	gl.Flush();
}

static void
fcopy_end(void *arg)
{
	(void)arg;
	fcopy_leave(&fcopy_held);
}

/*
 * No reset since the context began; asked with it current.  Mesa says a
 * reset to one ask alone (st_get_graphics_reset_status), and wlroots
 * asks too, as a render pass begins: when this read is the one told,
 * it tells the renderer's loss, or the pair is never rebuilt.
 */
static int
fcopy_no_reset(void)
{
	if (gl.GetGraphicsResetStatus == NULL ||
	    gl.GetGraphicsResetStatus() == GL_NO_ERROR)
		return (1);
	swd_renderer_lost(NULL, NULL);
	return (0);
}

static int
fcopy_ready(void *arg, const struct fc_slot *s)
{
	struct sync_file_info	 info;
	struct pollfd		 p;
	struct fcopy_ctx	 c;
	GLenum			 r;
	int			 rv;

	(void)arg;
	if (s->fd >= 0) {
		p.fd = s->fd;
		p.events = POLLIN;
		p.revents = 0;
		if (poll(&p, 1, 0) <= 0)
			return (0);
		memset(&info, 0, sizeof(info));
		if (ioctl(s->fd, SYNC_IOC_FILE_INFO, &info) != 0 ||
		    info.status < 0)
			return (-1);	/* the fence ended in an error */
		if (fcopy_enter(&c) != 0)
			return (-1);
		rv = fcopy_no_reset() ? 1 : -1;
		fcopy_leave(&c);
		return (rv);
	}
	if (fcopy_enter(&c) != 0)
		return (-1);
	r = gl.ClientWaitSync((GLsync)s->sync, 0, 0);	/* never waits */
	rv = r == GL_TIMEOUT_EXPIRED ? 0 : r == GL_WAIT_FAILED ||
	    !fcopy_no_reset() ? -1 : 1;
	fcopy_leave(&c);
	return (rv);
}

static const void *
fcopy_map(void *arg, int slot, size_t off, size_t len)
{
	void	*p;

	(void)arg;
	if (fcopy_enter(&fcopy_held) != 0)
		return (NULL);
	gl.BindBuffer(GL_PIXEL_PACK_BUFFER, fcopy_pbo[slot]);
	p = gl.MapBufferRange(GL_PIXEL_PACK_BUFFER, (GLintptr)off,
	    (GLsizeiptr)len, GL_MAP_READ_BIT);
	if (p == NULL)
		fcopy_leave(&fcopy_held);
	return (p);
}

static void
fcopy_unmap(void *arg, int slot)
{
	(void)arg;
	(void)slot;
	(void)gl.UnmapBuffer(GL_PIXEL_PACK_BUFFER);
	fcopy_leave(&fcopy_held);
}

static void
fcopy_release(void *arg, struct fc_slot *s)
{
	struct fcopy_ctx	c;

	(void)arg;
	if (s->fd >= 0)
		(void)close(s->fd);
	if (s->sync != NULL && fcopy_enter(&c) == 0) {
		gl.DeleteSync((GLsync)s->sync);
		fcopy_leave(&c);
	}
	s->fd = -1;
	s->sync = NULL;
}

/* The window, or a GPU device buffer of one frame (frame_target). */
static void *
fcopy_target(void *arg, uint32_t w, uint32_t h, uint64_t *len)
{
	(void)arg;
	*len = guest_card < 0 ? (uint64_t)shm_size :
	    (uint64_t)w * h * FC_BPP;
	return (frame_target(w, h));
}

static void
fcopy_send(void *arg, uint32_t w, uint32_t h, uint64_t off)
{
	(void)arg;
	send_frame_damage(w, h, w * FC_BPP, off);
}

static void
fcopy_say(void *arg, const char *line)
{
	(void)arg;
	wlr_log(WLR_INFO, "%s", line);
}

static uint64_t
fcopy_now(void *arg)
{
	struct timespec	ts;

	(void)arg;
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

static const struct fc_ops	fcopy_ops = {
	fcopy_begin, fcopy_read, fcopy_fence, fcopy_flush, fcopy_end,
	fcopy_ready, fcopy_map, fcopy_unmap, fcopy_release, fcopy_target,
	fcopy_send, fcopy_say, fcopy_now
};

static void	fcopy_watch(void);

/* The oldest read's sync file readable, or the 2 ms timer: copy. */
static int
fcopy_woke(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)mask;
	(void)data;
	(void)fc_poll(&fcopy);
	fcopy_watch();
	return (0);
}

static int
fcopy_tick(void *data)
{
	(void)data;
	(void)fc_poll(&fcopy);
	fcopy_watch();
	return (0);
}

/*
 * The oldest read watched: its sync file in the event loop, else the
 * 2 ms timer armed while a GL sync object is out, and nothing while no
 * read is out.
 */
static void
fcopy_watch(void)
{
	uint64_t	at;
	int		fd = fc_watch_fd(&fcopy);

	/*
	 * The slot, not only its descriptor's number: a slot copied closes
	 * its sync file, and the next fence may take the same number; the
	 * loop's copy of the old one would stay readable and spin.
	 */
	at = fcopy.n > 0 ? fcopy.slot[fcopy.head].issued_us : 0;
	if ((fd != fcopy_watch_fd || at != fcopy_watch_at) &&
	    fcopy_watch_src != NULL) {
		wl_event_source_remove(fcopy_watch_src);
		fcopy_watch_src = NULL;
	}
	fcopy_watch_fd = fd;
	fcopy_watch_at = at;
	if (fd >= 0 && fcopy_watch_src == NULL &&
	    (fcopy_watch_src = wl_event_loop_add_fd(event_loop, fd,
	    WL_EVENT_READABLE, fcopy_woke, NULL)) == NULL)
		errx(1, "copy-out: cannot watch a read's fence");
	if (fcopy_timer == NULL && (fcopy_timer =
	    wl_event_loop_add_timer(event_loop, fcopy_tick, NULL)) == NULL)
		errx(1, "copy-out: no timer");
	(void)wl_event_source_timer_update(fcopy_timer,
	    fc_wants_timer(&fcopy) ? FC_POLL_MS : 0);
}

/*
 * Every read out dropped, its PBO freed with the renderer's context
 * current: a lost or rebuilt renderer, an OUTPUT_SIZE.  The next read is
 * whole.
 */
static void
fcopy_drop(int pbos)
{
	struct fcopy_ctx	c;
	int			i;

	if (fcopy.ops == NULL)
		return;
	fc_drop(&fcopy);
	fcopy_watch();
	if (!pbos)
		return;
	if (wl_renderer != NULL && renderer_is_gles2 &&
	    gl.DeleteBuffers != NULL && fcopy_enter(&c) == 0) {
		for (i = 0; i < FC_SLOTS; i++)
			if (fcopy_pbo[i] != 0)
				gl.DeleteBuffers(1, &fcopy_pbo[i]);
		fcopy_leave(&c);
	}
	memset(fcopy_pbo, 0, sizeof(fcopy_pbo));
	memset(fcopy_pbo_size, 0, sizeof(fcopy_pbo_size));
	fcopy_mode = 0;		/* asked again of the next renderer */
	fcopy_said = 0;
}

/*
 * A frame built in copy mode on GLES2: its damage kept, read or not;
 * the whole frame when the state carries none.
 */
static void
fcopy_damage(const struct wlr_output_state *state)
{
	struct fc_rect	 r[FC_BANDS + 1];
	pixman_box32_t	*b;
	int		 n, i;

	if (fcopy.ops == NULL)
		fc_init(&fcopy, &fcopy_ops, NULL);
	if (!(state->committed & WLR_OUTPUT_STATE_DAMAGE)) {
		fc_damage(&fcopy, NULL, 0, 1, (uint32_t)state->buffer->height);
		return;
	}
	b = pixman_region32_rectangles((pixman_region32_t *)&state->damage,
	    &n);
	if (n > FC_BANDS) {
		b = pixman_region32_extents(
		    (pixman_region32_t *)&state->damage);
		n = 1;
	}
	for (i = 0; i < n; i++) {
		r[i].x = b[i].x1;
		r[i].y = b[i].y1;
		r[i].w = b[i].x2 - b[i].x1;
		r[i].h = b[i].y2 - b[i].y1;
	}
	/* Damage the state says is none: nothing changed, nothing kept. */
	if (n > 0)
		fc_damage(&fcopy, r, (size_t)n, 0,
		    (uint32_t)state->buffer->height);
}

/*
 * A test build (SWD_COPY_NO_READ) issues no read and sends no frame: the
 * measure's rendering only.  The waiting read, where GLES 3.0 or BGRA
 * reads are missing, is not this path and still reads.
 */
#ifdef SWD_COPY_NO_READ
#define FCOPY_READS	0
#else
#define FCOPY_READS	1
#endif

/*
 * The frame just committed: its read issued, never waited on.  A
 * renderer's first read says which fence its reads wait on.
 */
static void
fcopy_issue(struct wlr_buffer *b)
{
	static int	said;

	if (!FCOPY_READS)
		return;
	/* Larger than the window: not read, its damage kept, said once. */
	if ((uint64_t)b->width * FC_BPP * (uint64_t)b->height > shm_size &&
	    !said) {
		said = 1;
		wlr_log(WLR_ERROR, "frame %dx%d exceeds the shm region (%llu "
		    "bytes): frames go nowhere", b->width, b->height,
		    (unsigned long long)shm_size);
	}
	fcopy_buffer = b;
	if (fc_issue(&fcopy, (uint32_t)b->width, (uint32_t)b->height,
	    fcopy_now(NULL), shm_size) == 0 && !fcopy_said) {
		fcopy_said = 1;
		wlr_log(WLR_INFO, "copy-out: frames read without a wait, "
		    "fence %s", fcopy.native ? "native" : "gl");
	}
	fcopy_buffer = NULL;
	fcopy_watch();
}

/*
 * Copy mode with a wait: read the frame built at the last frame event
 * into the region and send FRAME_DAMAGE.  wlr_texture_read_pixels on
 * GLES2 calls glFinish first (render/gles2/texture.c): it waits for all
 * GPU work sent so far, the frame this event built too, so its time is
 * in the read.  This adds one frame of latency.  Only where GLES 3.0 or
 * BGRA reads are missing (fcopy_ask).
 */
static void
frame_copy_wait(void)
{
	struct wlr_texture	*t;
	uint32_t		 w, h, stride;
	void			*dst;

	if (copy_pending == NULL)
		return;
	w = (uint32_t)copy_pending->width;
	h = (uint32_t)copy_pending->height;
	stride = w * 4;
	if ((uint64_t)stride * h > shm_size) {
		static int	said;

		if (!said)
			wlr_log(WLR_ERROR, "frame %ux%u exceeds the shm region "
			    "(%llu bytes): frames go nowhere", w, h,
			    (unsigned long long)shm_size);
		said = 1;
	} else if ((dst = frame_target(w, h)) == NULL) {
		/* gkms_buffer said why. */
	} else if ((t = wlr_texture_from_buffer(wl_renderer,
	    copy_pending)) == NULL) {
		wlr_log(WLR_ERROR, "copy: the frame is no texture: not sent");
	} else {
		struct wlr_texture_read_pixels_options	opts = {
			.data = dst,
			.format = DRM_FORMAT_XRGB8888,
			.stride = stride,
		};

		if (wlr_texture_read_pixels(t, &opts))
			send_frame_damage(w, h, stride, 0);
		else
			wlr_log(WLR_ERROR, "copy: the read failed: not sent");
		wlr_texture_destroy(t);
	}
	copy_drop();
}

/* --- output handling ----------------------------------------------------- */

/*
 * Read the composited output buffer and ship it to the compositor:
 * copy the pixels into the SHM region and send FRAME_DAMAGE.
 *
 * Direct scan-out is locked off on the output, so the scene always
 * renders into a full-resolution swapchain buffer — the buffer
 * dimensions match the output every frame.  A mismatch means the
 * lock is broken; drop the frame loudly rather than ship garbage.
 */
static void
frame_readback(struct wlr_output_state *state)
{
	void		*buf_data, *dst;
	uint32_t	 fmt, w, h, row;
	size_t		 stride, out_stride;

	if (!wlr_buffer_begin_data_ptr_access(state->buffer,
	    WLR_BUFFER_DATA_PTR_ACCESS_READ, &buf_data, &fmt, &stride)) {
		/*
		 * Never silent: an unreadable output buffer means no
		 * frame ever reaches the compositor — black session.
		 * Pixman output buffers always have a data pointer;
		 * a GPU renderer's do not.
		 */
		wlr_log(WLR_ERROR, "output buffer has no data pointer — "
		    "frame not sent (wrong renderer?)");
		return;
	}

	/*
	 * The compositor displays the SHM frame as 4-byte XRGB.  Any
	 * other output format would render with wrong colors — log
	 * once instead of silently shipping garbage.
	 */
	if (fmt != DRM_FORMAT_ARGB8888 && fmt != DRM_FORMAT_XRGB8888) {
		static int	warned;

		if (!warned) {
			warned = 1;
			wlr_log(WLR_ERROR,
			    "unexpected output format 0x%08x "
			    "(want AR24/XR24)", fmt);
		}
	}

	w = (uint32_t)headless_output->width;
	h = (uint32_t)headless_output->height;
	out_stride = (size_t)w * 4;

	if ((uint32_t)state->buffer->width != w ||
	    (uint32_t)state->buffer->height != h ||
	    stride < out_stride) {
		wlr_log(WLR_ERROR, "buffer %dx%d stride %zu does not match "
		    "output %ux%u — frame not sent (scan-out leak?)",
		    state->buffer->width, state->buffer->height, stride,
		    w, h);
	} else if (out_stride * h > shm_size) {
		static int	said;

		if (!said)
			wlr_log(WLR_ERROR, "frame %ux%u (%zu bytes) exceeds "
			    "shm region (%llu bytes): frames go nowhere",
			    w, h, out_stride * h, (unsigned long long)shm_size);
		said = 1;
	} else if ((dst = frame_target(w, h)) != NULL) {
		if (stride == out_stride) {
			memcpy(dst, buf_data, out_stride * h);
		} else {
			/* Padded renderer stride: copy row by row. */
			for (row = 0; row < h; row++) {
				memcpy((uint8_t *)dst + row * out_stride,
				    (const uint8_t *)buf_data + row * stride,
				    out_stride);
			}
		}
		send_frame_damage(w, h, (uint32_t)out_stride, 0);
	}

	wlr_buffer_end_data_ptr_access(state->buffer);
}

/*
 * A capture of the output in dma-buf mode: wlroots' screencopy and
 * output capture source copy the buffer the commit shows, and hold the
 * output's render lock while they wait (wlr_output_lock_attach_render).
 * A buffer of dbs.sc is dom0's too, and the screen can write it at any
 * time, so the frame a capture reads is built into the output's own
 * swapchain, which dom0 never has, and dom0's is built apart into
 * dbs.sc and sent, never committed.  Both whole: the two swapchains
 * share the scene output's one damage ring.  0, or -1: no buffer of
 * dom0's free, the frame owed.
 */
static int
dbuf_capture_frame(void)
{
	struct wlr_output_state			state;
	struct wlr_scene_output_state_options	opts;
	int					rc = 0;

	wlr_damage_ring_add_whole(&scene_output->damage_ring);
	wlr_output_state_init(&state);
	memset(&opts, 0, sizeof(opts));
	opts.swapchain = dbs.sc;
	if (!wlr_scene_output_build_state(scene_output, &state, &opts)) {
		dbs.owed = 1;
		rc = -1;
	} else if (has_mapped_surfaces() && state.buffer != NULL) {
		dbs.whole = 1;
		dbuf_frame(&state);
	}
	wlr_output_state_finish(&state);
	wlr_damage_ring_add_whole(&scene_output->damage_ring);
	return (rc);
}

static void
output_frame_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output_state	 state;
	struct wlr_buffer	*built = NULL;
	struct wlr_scene_output_state_options	opts;
	struct timespec		 now;
	int			 nowait = 0, capture;

	(void)listener;
	(void)data;

	/*
	 * Stopped: no frame callback either.  Nothing commits, so no timer
	 * paces the output, and a client drawing at every callback would
	 * spin with this process.
	 */
	if (renderer_stopped)
		return;

	/*
	 * A frame only when the scene has damage or the output asks for
	 * one, as wlr_scene_output_commit() decides: build_state() renders
	 * at every call (types/scene/wlr_scene.c), and an idle session
	 * would read and send its whole frame at every tick.
	 */
	if (wlr_scene_output_needs_frame(scene_output)) {
		/*
		 * Build the scene output state without committing.  This
		 * renders all surfaces into state.buffer via the scene
		 * graph — the same compositing that
		 * wlr_scene_output_commit() does internally.  A build that
		 * fails leaves needs_frame set: no frame callback then, or
		 * a client drawing at every callback would spin with it.
		 */
		capture = dbs.sc != NULL &&
		    headless_output->attach_render_locks > 0;
		if (capture != dbs.capture) {
			dbs.capture = capture;
			dbs.whole = 1;
		}
		if (capture)
			(void)dbuf_capture_frame();
		wlr_output_state_init(&state);
		memset(&opts, 0, sizeof(opts));
		/* NULL: the output's own, which a capture reads. */
		opts.swapchain = capture ? NULL : dbs.sc;
		if (!wlr_scene_output_build_state(scene_output, &state,
		    &opts)) {
			wlr_output_state_finish(&state);
			if (capture)
				return;
			/*
			 * In dma-buf mode: every buffer dom0's, built at a
			 * release, or one dom0 is still to give; none held,
			 * the swapchain cannot draw on dom0's modifiers (no
			 * memory, a modifier this GPU cannot render): copy
			 * from now on.
			 */
			if (dbs.sc != NULL && (dbuf_held() > 0 ||
			    (dbuf_given() && fgv_waiting(&gv))))
				dbs.owed = 1;
			else if (dbs.sc != NULL) {
				wlr_log(WLR_ERROR, "frames copied (no frame "
				    "builds on dom0's modifiers)");
				dbuf_drop();
				wlr_output_update_needs_frame(
				    headless_output);
			}
			return;
		}

		/*
		 * Ship the composited frame.  Only when there are mapped
		 * surfaces: blank frames waste bus bandwidth.  In dma-buf mode
		 * dom0 is told which buffer and what changed; else pixman's
		 * buffer has a data pointer and is copied now, and GLES2's
		 * has none, and is held until the next event reads it.
		 */
		/*
		 * Copy mode on GLES2: every frame built keeps its damage,
		 * read or not.
		 */
		nowait = dbs.sc == NULL && renderer_is_gles2 &&
		    state.buffer != NULL && fcopy_ask() == 1;
		if (nowait)
			fcopy_damage(&state);
		/* A capture's frame is never one of dom0's buffers. */
		if (capture && state.buffer != NULL &&
		    wlr_swapchain_has_buffer(dbs.sc, state.buffer))
			errx(1, "frames: a capture would read a buffer of "
			    "dom0's");
		/* A capture's frame: dom0's was sent apart. */
		if (has_mapped_surfaces() && state.buffer != NULL && !capture) {
			if (dbs.sc != NULL)
				dbuf_frame(&state);
			else if (renderer_is_gles2)
				built = wlr_buffer_lock(state.buffer);
			else
				frame_readback(&state);
		}

		/*
		 * Commit the rendered state to the headless output: it arms
		 * the next event a frame period from now
		 * (backend/headless/output.c).
		 */
		if (!wlr_output_commit_state(headless_output, &state)) {
			if (built != NULL) {
				/* Not shown: not read, not sent. */
				wlr_buffer_unlock(built);
				built = NULL;
			}
		} else if (nowait && built != NULL) {
			/*
			 * Shown: its read issued at once, after the
			 * commit, and never waited on.
			 */
			fcopy_issue(built);
			wlr_buffer_unlock(built);
			built = NULL;
		}
		wlr_output_state_finish(&state);
		/*
		 * A capture over: the output's own buffers go again, as
		 * at a dma-buf epoch's start (dbuf_start).
		 */
		if (!capture && dbs.sc != NULL &&
		    headless_output->swapchain != NULL) {
			wlr_swapchain_destroy(headless_output->swapchain);
			headless_output->swapchain = NULL;
		}
	}

	/*
	 * Copy mode with a wait: the frame built at the event before is
	 * read now, after the commit so its time does not lengthen the
	 * frame period, and whether or not a frame was built: the last
	 * frame of a burst is read at the event its commit armed.
	 */
	frame_copy_wait();
	if (built != NULL)
		copy_pending = built;
	/* The reads out whose fences signaled, polled at each event. */
	if (fcopy.ops != NULL && fcopy.n > 0) {
		(void)fc_poll(&fcopy);
		fcopy_watch();
	}

	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);

	/*
	 * No frame is scheduled here: wlroots schedules one on scene
	 * damage (types/scene/wlr_scene.c), on a mode commit, and on a
	 * commit that asks for a frame callback from an enabled node on
	 * the output (types/scene/surface.c).  A session whose windows
	 * are all hidden has no frame at all.  Scheduling here at every
	 * event set needs_frame each time and built and sent a whole
	 * frame 60 times a second.
	 */
}

static void
output_destroy_handler(struct wl_listener *listener, void *data)
{
	headless_output = NULL;
	scene_output = NULL;
	wlr_log(WLR_INFO, "headless output destroyed");
}

static void
new_output_handler(struct wl_listener *listener, void *data)
{
	struct wlr_output		*output = data;
	struct wlr_output_state		 state;
	struct wlr_output_layout_output	*lo;

	wlr_output_init_render(output, wl_allocator, wl_renderer);

	/*
	 * Every frame is read back into SHM — a permanent screen
	 * capture.  Lock out direct scan-out: with a single window the
	 * scene would otherwise hand us the client's own buffer at its
	 * position instead of a composited frame, and regions outside
	 * it (dead windows, background) would never be repainted.
	 */
	wlr_output_lock_attach_render(output, true);

	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	wlr_output_state_set_custom_mode(&state,
	    DEFAULT_WIDTH, DEFAULT_HEIGHT, 60000);
	/*
	 * GLES2: with alpha.  For XRGB8888 Mesa reads back as GL_RGB, which
	 * screencopy offers a client as BGR888, and grim refuses it
	 * ("Unsupported format").  The frame path reads XRGB8888 either way.
	 */
	if (renderer_is_gles2)
		wlr_output_state_set_render_format(&state,
		    DRM_FORMAT_ARGB8888);
	if (!wlr_output_commit_state(output, &state)) {
		wlr_log(WLR_ERROR, "wlr_output_commit_state failed");
		wlr_output_state_finish(&state);
		return;
	}
	wlr_output_state_finish(&state);

	headless_output = output;

	output_frame_listener.notify = output_frame_handler;
	wl_signal_add(&output->events.frame, &output_frame_listener);

	output_destroy_listener.notify = output_destroy_handler;
	wl_signal_add(&output->events.destroy, &output_destroy_listener);

	lo = wlr_output_layout_add_auto(output_layout, output);
	if (lo == NULL) {
		wlr_log(WLR_ERROR, "wlr_output_layout_add_auto failed");
		return;
	}

	scene_output = wlr_scene_output_create(scene, output);
	if (scene_output == NULL) {
		wlr_log(WLR_ERROR, "wlr_scene_output_create failed");
		return;
	}

	wlr_scene_output_layout_add_output(scene_layout, lo, scene_output);

	wlr_log(WLR_INFO, "headless output created %dx%d",
	    DEFAULT_WIDTH, DEFAULT_HEIGHT);
}

/* --- keyboard setup ------------------------------------------------------ */

/*
 * Initialize the bus keyboard — a backend-less wlr_keyboard created
 * via the wlr interfaces API.  Set it on the seat so clients receive
 * a keymap.  Key injection goes through wlr_seat_keyboard_notify_key().
 */
static int
setup_bus_keyboard(void)
{
	struct xkb_context	*xkb_ctx;
	struct xkb_keymap	*keymap;

	wlr_keyboard_init(&bus_keyboard, &bus_keyboard_impl, "bus-keyboard");

	xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (xkb_ctx == NULL) {
		wlr_log(WLR_ERROR, "xkb_context_new failed");
		return (-1);
	}
	/*
	 * No default keymap is not fatal: a guest booted from the
	 * initramfs alone has no xkb data, and must still answer the
	 * bus.  A keyboard with no keymap tells its clients so
	 * (WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) and keys are dropped
	 * until one exists — a container's arrives from the host over
	 * the bus; a VM's in-band keymap is still to come.
	 */
	keymap = xkb_keymap_new_from_names(xkb_ctx, NULL,
	    XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (keymap == NULL) {
		wlr_log(WLR_ERROR, "no default keymap: keys are dropped "
		    "until one arrives");
	} else {
		if (!wlr_keyboard_set_keymap(&bus_keyboard, keymap))
			wlr_log(WLR_ERROR, "the default keymap could not be "
			    "set: keys are dropped until one arrives");
		xkb_keymap_unref(keymap);
	}
	xkb_context_unref(xkb_ctx);

	wlr_keyboard_set_repeat_info(&bus_keyboard, 25, 600);
	wlr_seat_set_keyboard(seat, &bus_keyboard);
	wlr_seat_set_capabilities(seat,
	    WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);

	wlr_log(WLR_INFO, "bus keyboard initialized");
	return (0);
}


/* --- signal handling ----------------------------------------------------- */

static int
sigchld_handler(int signum, void *data)
{
	pid_t	pid;
	int	status;

	(void)signum;
	(void)data;

	/*
	 * Reap all finished children.  Log exit status so spawned app
	 * failures are visible in scrotwmd's stderr — without this,
	 * crashed browsers, terminals, etc. are silent zombies.
	 */
	for (;;) {
		struct spawn_track	*st;
		const char		*name;

		pid = waitpid(-1, &status, WNOHANG);
		if (pid <= 0)
			break;
		/* The satellite gone: the stop signals no reused pid. */
		if (pid == xwl_pid)
			xwl_pid = -1;

		st = spawn_track_find(pid);
		name = (st != NULL) ? st->cmd : "unknown";

		if (WIFEXITED(status)) {
			if (WEXITSTATUS(status) != 0)
				wlr_log(WLR_ERROR,
				    "child %d (%s) exited with status %d",
				    (int)pid, name, WEXITSTATUS(status));
			else
				wlr_log(WLR_INFO,
				    "child %d (%s) exited normally",
				    (int)pid, name);
		} else if (WIFSIGNALED(status)) {
			long	avail = -1, shmem = -1, swapf = -1;
			FILE	*mf;

			/*
			 * A child killed by SIGBUS (7) usually means a page of
			 * a memfd/tmpfs mapping could not be backed -- memory
			 * pressure with no swap.  Snapshot the guest's memory
			 * so the log tells pressure from a plain crash.
			 */
			mf = fopen("/proc/meminfo", "re");
			if (mf != NULL) {
				char	line[128];

				while (fgets(line, sizeof(line), mf) != NULL) {
					(void)sscanf(line,
					    "MemAvailable: %ld", &avail);
					(void)sscanf(line, "Shmem: %ld", &shmem);
					(void)sscanf(line,
					    "SwapFree: %ld", &swapf);
				}
				(void)fclose(mf);
			}
			wlr_log(WLR_ERROR,
			    "child %d (%s) killed by signal %d%s "
			    "(MemAvailable %ld kB, Shmem %ld kB, SwapFree %ld kB)",
			    (int)pid, name, WTERMSIG(status),
			    WCOREDUMP(status) ? " (core dumped)" : "",
			    avail, shmem, swapf);
		}

		/*
		 * Don't close the pipe here — grandchildren (e.g.,
		 * programs launched by wmenu-run) may still hold the
		 * write end.  Closing the read end would SIGPIPE them.
		 * Clear the PID so the slot won't match future children;
		 * pipe HANGUP handles the actual cleanup.  A job keeps
		 * its status, and ends once its pipe is closed too.
		 */
		if (st != NULL) {
			st->pid = -1;
			st->status = status;
			st->reaped = 1;
			if (st->id != 0)
				spawn_job_ended(st);
		}
	}

	/*
	 * Drop pgids whose group has no members left — a dead group
	 * id can be recycled by the kernel, and the shutdown sweep
	 * must never signal a recycled group.  A group emptied by
	 * grandchildren raises no SIGCHLD here and lingers until the
	 * next reap or shutdown — known, narrow window.
	 */
	{
		int	i;

		for (i = 0; i < spawn_count; i++)
			if (spawn_table[i]->pgid > 0 &&
			    kill(-spawn_table[i]->pgid, 0) != 0)
				spawn_table[i]->pgid = -1;
		/* Each SPAWN over by now; from the end, as one may go. */
		for (i = spawn_count - 1; i >= 0; i--)
			spawn_ended(spawn_table[i]);
	}
	return (0);
}

static int
sig_handler(int signum, void *data)
{
	wlr_log(WLR_INFO, "signal %d received, shutting down", signum);
	wl_display_terminate(wl_dpy);
	return (0);
}

/* --- bus socket setup ---------------------------------------------------- */

/*
 * Bind a unix listen socket.  If bind fails because the path exists,
 * probe with connect: if someone answers, they own it — die.  If
 * nobody answers (ECONNREFUSED), the socket is stale — reap and retry.
 */
static int
listen_unix(const char *path)
{
	struct sockaddr_un	sun;
	mode_t			old_umask;
	int			fd, probe;

	if (strlen(path) >= sizeof(sun.sun_path))
		errx(1, "socket path too long: %s", path);

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		err(1, "socket");

	old_umask = umask(0077);
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		if (errno != EADDRINUSE)
			err(1, "bind: %s", path);

		probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (probe < 0)
			err(1, "socket");
		if (connect(probe, (struct sockaddr *)&sun,
		    sizeof(sun)) == 0) {
			close(probe);
			errx(1, "already running on %s", path);
		}
		close(probe);

		warnx("reaping stale socket %s", path);
		(void)unlink(path);

		if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
			err(1, "bind: %s", path);
	}
	(void)umask(old_umask);

	if (listen(fd, 1) != 0)
		err(1, "listen");

	return (fd);
}

/* --- main ---------------------------------------------------------------- */

static void __attribute__((__noreturn__))
usage(void)
{
	fprintf(stderr, "usage: scrotwmd [-f fd | -s socket_path | -g]\n"
	    "       scrotwmd -o file\n");
	exit(1);
}

/* A test build names a stand-in (Makefile scrotwmd-xsat). */
#ifndef XWL_SATELLITE
#define XWL_SATELLITE	"/usr/bin/xwayland-satellite"
#endif
/* How often the stop looks for it gone, XWL_STOP_MS at most. */
#define XWL_STOP_STEP_MS	10

/*
 * Start the session's X server, if the image ships one.  Deterministic
 * display per session (from the session uid, avoiding the host's :0)
 * because a net=host session shares the host's abstract-socket
 * namespace and :0 is the host compositor's.  A rootfs without
 * xwayland-satellite runs wayland-only; X11 apps then fail closed.
 * Called after the seccomp filter is armed so the child inherits it.
 */
static void
xwl_start(void)
{
	char	disparg[16];
	int	n;
	pid_t	p;

	if (access(XWL_SATELLITE, X_OK) != 0)
		return;

	/* :0 is the host's; derive a per-session number that is not it. */
	n = (int)(getuid() % 1000);
	if (n == 0)
		n = 1;
	(void)snprintf(xwl_display, sizeof(xwl_display), ":%d", n);
	(void)snprintf(disparg, sizeof(disparg), ":%d", n);

	/* Xwayland needs this present to make its socket. */
	(void)mkdir("/tmp/.X11-unix", 01777);
	(void)chmod("/tmp/.X11-unix", 01777);

	p = fork();
	if (p < 0) {
		xwl_display[0] = '\0';
		return;
	}
	if (p == 0) {
		sigset_t	set;

		/*
		 * The loop's signals (SIGTERM among them) are blocked for its
		 * signalfd, and a mask outlives execve: cleared, as a spawn
		 * clears it, or the stop's SIGTERM is never seen.
		 */
		sigemptyset(&set);
		(void)sigprocmask(SIG_SETMASK, &set, NULL);
		/*
		 * It talks to us as a wayland client; hand it our socket and
		 * nothing that would send it to another compositor.  -ac: no
		 * X access control -- the server serves only this isolated
		 * session.
		 */
		setenv("WAYLAND_DISPLAY", wayland_socket_name, 1);
		unsetenv("DISPLAY");
		execl(XWL_SATELLITE, "xwayland-satellite", disparg, "-ac",
		    (char *)NULL);
		_exit(127);
	}
	xwl_pid = p;
	wlr_log(WLR_INFO, "xwayland-satellite started on %s (pid %d)",
	    xwl_display, (int)p);
}

/*
 * The session's stop (stop_budget.h): the windows' close 3 s, SIGHUP
 * 2 s, SIGTERM 4 s, SIGKILL 2 s; 11 s, the satellite's 1 s after it
 * (xwl_stop), the guest's sweep 5 s: 17 s, below dom0's 19 s.
 */
static const struct stop_plan	swd_stop_plan = {
	.close_ms = SWD_CLOSE_MS,
	.hup_ms = SWD_HUP_MS,
	.term_ms = SWD_TERM_MS,
	.kill_ms = SWD_KILL_MS,
};

/*
 * The stop's close (stop_order, wl_close.h): to each toplevel, X11's
 * too, each one of the satellite's, which passes the close on.  Whether
 * an X11 window that takes no WM_DELETE_WINDOW is killed for it is the
 * satellite's to say.  An X11 Chromium has SIGHUP first, and the
 * satellite's windows are asked once it is gone (wl_close.c).
 */
static int
stop_close(void *arg)
{
	int	n;

	(void)arg;
	if ((n = wl_close_toplevels(xdg_shell, xwl_pid)) > 0)
		wlr_log(WLR_INFO, "stop: %d windows asked to close", n);
	return (wl_close_left());
}

/*
 * The stop's turn of the loop (stop_order): what wl_display_run does, for
 * at most ms.  SIGCHLD reaps (sigchld_handler); the app logs drain.
 */
static void
stop_dispatch(void *arg, int ms)
{
	(void)arg;
	wl_display_flush_clients(wl_dpy);
	(void)wl_event_loop_dispatch(event_loop, ms);
}

static void
xwl_stop(void)
{
	const struct timespec	step = { 0, XWL_STOP_STEP_MS * 1000000L };
	int			i, st;

	if (xwl_pid <= 0)
		return;
	/*
	 * Gone before our display is: a satellite that outlives it panics
	 * on the flush that fails (EPIPE), its last words in the log.  The
	 * loop's reaper runs no more, so it is reaped here; a satellite
	 * that will not go is killed.
	 */
	(void)kill(xwl_pid, SIGTERM);
	for (i = 0; i < XWL_STOP_MS / XWL_STOP_STEP_MS; i++) {
		if (waitpid(xwl_pid, &st, WNOHANG) != 0)
			break;
		(void)nanosleep(&step, NULL);
	}
	if (i == XWL_STOP_MS / XWL_STOP_STEP_MS) {
		wlr_log(WLR_ERROR, "xwayland-satellite (pid %d) did not stop "
		    "in %d ms: killed", (int)xwl_pid, XWL_STOP_MS);
		(void)kill(xwl_pid, SIGKILL);
		/* Bounded too: one stuck in the kernel holds no shutdown. */
		for (i = 0; i < XWL_STOP_MS / XWL_STOP_STEP_MS &&
		    waitpid(xwl_pid, &st, WNOHANG) == 0; i++)
			(void)nanosleep(&step, NULL);
	}
	xwl_pid = -1;
}

int
main(int argc, char *argv[])
{
	const char		*sock_path = BUS_SOCK_PATH;
	const char		*wl_socket;
	char			*endptr;
	long			 lval;
	int			 ch, listen_fd, client_fd;
	int			 preconn_fd = -1;

	/*
	 * One write(2) per log line; see bin/swm-wl/main.c for why.  A
	 * buffer of its own: musl gives none for NULL and leaves stderr
	 * unbuffered, so a warnx line was three writes, three log lines.
	 */
	{
		static char	errbuf[BUFSIZ];

		(void)setvbuf(stderr, errbuf, _IOLBF, sizeof(errbuf));
	}

	/*
	 * The kernel runs the initramfs's /init as PID 1 with no
	 * arguments, and no launcher starts a daemon that way (a
	 * container's scrotwmd is the reaper's child, and every
	 * launcher passes -f): both halves are the discriminator, and
	 * the argument count is the cheap half to be wrong about —
	 * this path mounts, switches root onto a disk and deletes the
	 * tree it came from before getopt is ever reached.  It never
	 * returns: it execs this program again as the compositor, -g.
	 */
	if (getpid() == 1 && argc == 1)
		guest_init();
	/*
	 * The net VM's DHCP engine (net_dhcp.h) is this program exec'd
	 * again by PID 1 (net_watch), so its parent is 1: only then is argv
	 * looked at for it, and when argv names it, it runs and never
	 * returns.  Off root it fails closed at its first drop anyway.
	 */
	if (getppid() == 1)
		net_dhcp_engine_main(argc, argv);

	while ((ch = getopt(argc, argv, "f:go:s:")) != -1) {
		switch (ch) {
		case 'o':
			if (argc != optind)
				usage();
			open_ask(optarg);
		case 'g':
			guest = 1;
			break;
		case 'f':
			errno = 0;
			lval = strtol(optarg, &endptr, 10);
			if (*optarg == '\0' || *endptr != '\0')
				errx(1, "invalid fd: %s", optarg);
			if (errno == ERANGE || lval < 0 || lval > INT_MAX)
				errx(1, "fd out of range: %s", optarg);
			preconn_fd = (int)lval;
			break;
		case 's':
			sock_path = optarg;
			break;
		default:
			usage();
		}
	}

	wlr_log_init(WLR_INFO, swm_wlr_log);
	wl_list_init(&surfaces);

	/*
	 * The guest's compositor, exec'd by its PID 1 and still root:
	 * the window and the wire are opened and the privilege dropped
	 * before anything below runs.
	 */
	if (guest) {
		struct guest_wire	gw;

		guest_compositor(&gw);
		preconn_fd = gw.fd;
		shm_base = gw.fb;
		shm_size = (size_t)gw.fb_size;
		guest_card = gw.card;
	}

	/*
	 * Orphans of what the session runs come to us, as a guest's do
	 * (guest.c): a program that forked twice is ours still, and the
	 * stop finds it (wl_close.c close_ours).
	 */
	if (!guest && prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0)
		wlr_log(WLR_ERROR, "subreaper: %s", strerror(errno));

	/* Ignore SIGPIPE before any write(). */
	{
		struct sigaction	sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = SIG_IGN;
		(void)sigaction(SIGPIPE, &sa, NULL);
	}

	/*
	 * Get bus connection.
	 * Pre-connected mode: compositor passed a socketpair fd.
	 * Listen mode: bind a unix socket and accept one connection.
	 */
	if (preconn_fd >= 0) {
		bus_fd = preconn_fd;
		wlr_log(WLR_INFO, "using pre-connected bus fd %d", bus_fd);
	} else {
		listen_fd = listen_unix(sock_path);
		wlr_log(WLR_INFO, "waiting for bus connection on %s",
		    sock_path);

		client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (client_fd < 0)
			err(1, "accept");
		close(listen_fd);
		bus_fd = client_fd;
		wlr_log(WLR_INFO, "bus client connected");
	}

	/* Bus handshake (blocking). */
	bus_conn_init(&bus, bus_fd, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&bus) != 0)
		errx(1, "bus handshake failed");
	wlr_log(WLR_INFO, "bus handshake ok (peer v%llu.%llu)",
	    (unsigned long long)bus.peer_major,
	    (unsigned long long)bus.peer_minor);
	if (guest)
		guest_say("wire ok\n");

	/*
	 * Shared memory region: ours, announced, for a daemon; for a
	 * guest, the VMM's pixel window, mapped by the init role and
	 * announced by the VMM before the guest existed — nothing to
	 * make and nothing to send, and no descriptor could cross the
	 * wire anyway.
	 */
	if (!guest) {
		if (shm_setup() != 0)
			errx(1, "shm setup failed");
		if (send_shm_create() != 0)
			errx(1, "send SHM_CREATE failed");
		wlr_log(WLR_INFO, "shm region created (%llu bytes, memfd %d)",
		    (unsigned long long)shm_size, shm_memfd);
	} else if (guest_card >= 0) {
		wlr_log(WLR_INFO, "drawing into the GPU device's buffers, "
		    "flushed to the VMM's window (%llu bytes)",
		    (unsigned long long)shm_size);
	} else if (shm_base != NULL) {
		wlr_log(WLR_INFO, "drawing into the VMM's window (%llu bytes)",
		    (unsigned long long)shm_size);
	} else {
		wlr_log(WLR_ERROR, "no pixel window: frames go nowhere");
	}

	/* Switch bus to nonblocking for event loop integration. */
	if (bus_conn_set_nonblock(&bus) != 0)
		errx(1, "bus set_nonblock failed");

	/*
	 * wlroots compositor setup.
	 */
	wl_dpy = wl_display_create();
	if (wl_dpy == NULL)
		errx(1, "wl_display_create failed");

	event_loop = wl_display_get_event_loop(wl_dpy);

	/* Signal handling via event loop. */
	if (wl_event_loop_add_signal(event_loop, SIGINT,
	    sig_handler, NULL) == NULL)
		errx(1, "wl_event_loop_add_signal SIGINT failed");
	if (wl_event_loop_add_signal(event_loop, SIGTERM,
	    sig_handler, NULL) == NULL)
		errx(1, "wl_event_loop_add_signal SIGTERM failed");
	if (wl_event_loop_add_signal(event_loop, SIGCHLD,
	    sigchld_handler, NULL) == NULL)
		errx(1, "wl_event_loop_add_signal SIGCHLD failed");
	if ((spawn_resume = wl_event_loop_add_timer(event_loop,
	    spawn_job_resume, NULL)) == NULL)
		errx(1, "wl_event_loop_add_timer (spawn) failed");

	/* Headless backend (no DRM, no session). */
	wl_backend = wlr_headless_backend_create(event_loop);
	if (wl_backend == NULL)
		errx(1, "wlr_headless_backend_create failed");

	/*
	 * The renderer pair (swd_renderer_pair): GLES2 on the render node,
	 * else pixman.  wl_shm with a fixed format list, not the
	 * renderer's: it outlives a renderer a lost GPU replaces.
	 * linux-dmabuf only when GLES2 came up: its feedback is made once,
	 * from this renderer, and it holds its own fd
	 * (types/wlr_linux_dmabuf_v1.c); wlroots has no call to take it
	 * back.  Direct scanout is locked off (new_output_handler), so a
	 * client's buffer is only ever read here.
	 */
	swd_renderer_pair();
	/* The allocator of dom0's buffers: one for the life, as gv. */
	fgv_init(&gv);
	wlr_allocator_init(&gv_alloc, &gv_alloc_impl, WLR_BUFFER_CAP_DMABUF);
	{
		static const uint32_t	shm_formats[] = {
			DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
		};

		if (wlr_shm_create(wl_dpy, 1, shm_formats,
		    sizeof(shm_formats) / sizeof(shm_formats[0])) == NULL)
			errx(1, "wlr_shm_create failed");
	}
	if (renderer_is_gles2 && wlr_linux_dmabuf_v1_create_with_renderer(
	    wl_dpy, SWD_LINUX_DMABUF_VERSION, wl_renderer) == NULL)
		wlr_log(WLR_ERROR, "linux-dmabuf: not offered");

	/* Wayland globals. */
	wl_compositor = wlr_compositor_create(wl_dpy, 6, wl_renderer);
	if (wl_compositor == NULL)
		errx(1, "wlr_compositor_create failed");
	wlr_subcompositor_create(wl_dpy);
	wlr_data_device_manager_create(wl_dpy);
	/*
	 * wp_viewporter: a standard protocol the scene graph already
	 * honours.  xwayland-satellite -- the guest's X11 path -- requires
	 * it and aborts without it, and X11 apps (chromium) fall back to
	 * X11 and expect a server, so this is what lets that server exist.
	 */
	wlr_viewporter_create(wl_dpy);

	/* Scene graph — needed for frame-done callbacks. */
	scene = wlr_scene_create();
	surface_tree = wlr_scene_tree_create(&scene->tree);

	output_layout = wlr_output_layout_create(wl_dpy);
	scene_layout = wlr_scene_attach_output_layout(scene, output_layout);

	/*
	 * Screenshots: the dom0's MOD+s and MOD+Shift+s spawn grim here; it
	 * captures this daemon's own output -- the world's own pixels, never
	 * the dom0's or a neighbour's -- and needs xdg-output for -g's place.
	 */
	wlr_screencopy_manager_v1_create(wl_dpy);
	wlr_xdg_output_manager_v1_create(wl_dpy, output_layout);

	/* XDG shell. */
	xdg_shell = wlr_xdg_shell_create(wl_dpy, 6);

	new_toplevel_listener.notify = new_toplevel_handler;
	wl_signal_add(&xdg_shell->events.new_toplevel,
	    &new_toplevel_listener);

	new_popup_listener.notify = new_popup_handler;
	wl_signal_add(&xdg_shell->events.new_popup, &new_popup_listener);

	/* Layer shell (wmenu, notifications, overlays). */
	layer_shell = wlr_layer_shell_v1_create(wl_dpy, 4);
	if (layer_shell == NULL)
		errx(1, "wlr_layer_shell_v1_create failed");
	new_layer_surface_listener.notify = new_layer_surface_handler;
	wl_signal_add(&layer_shell->events.new_surface,
	    &new_layer_surface_listener);

	/* Tell clients to use SSD (no CSD borders/shadows). */
	{
		struct wlr_xdg_decoration_manager_v1	*xdg_deco;
		struct wlr_server_decoration_manager	*srv_deco;

		/* XDG decoration — standard protocol, GTK/Qt apps. */
		xdg_deco = wlr_xdg_decoration_manager_v1_create(wl_dpy);
		if (xdg_deco != NULL) {
			new_xdg_decoration_listener.notify =
			    new_xdg_decoration_handler;
			wl_signal_add(
			    &xdg_deco->events.new_toplevel_decoration,
			    &new_xdg_decoration_listener);
		}

		/* KDE server decoration — older protocol, Firefox. */
		srv_deco = wlr_server_decoration_manager_create(wl_dpy);
		if (srv_deco != NULL)
			wlr_server_decoration_manager_set_default_mode(
			    srv_deco,
			    WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
	}

	/*
	 * XDG activation: wmenu-run needs it to fork+exec, and spawn
	 * workspace placement rides on it — SPAWN mints a token whose
	 * data is the target workspace; the client hands it back and
	 * the activate handler pins the hint on the surface.
	 */
	activation = wlr_xdg_activation_v1_create(wl_dpy);
	if (activation != NULL) {
		activation_request_listener.notify =
		    activation_request_handler;
		wl_signal_add(&activation->events.request_activate,
		    &activation_request_listener);
	}

	/* Seat. */
	seat = wlr_seat_create(wl_dpy, "seat0");
	wl_menu_init(xdg_shell, seat, menu_changed);
	/* The clipboard, this session's alone: approved, and one with the
	 * primary selection while clip_sync says so.  Data control too:
	 * xwayland-satellite carries the X11 CLIPBOARD through it, and a
	 * client here reaches this session's selections and no other's. */
	if (wlr_primary_selection_v1_device_manager_create(wl_dpy) == NULL)
		errx(1, "wlr_primary_selection_v1_device_manager_create failed");
	if (wlr_ext_data_control_manager_v1_create(wl_dpy, 1) == NULL)
		errx(1, "wlr_ext_data_control_manager_v1_create failed");
	wl_clip_init(wl_dpy, seat, NULL, &clip_sync);

	/* Wire output listener. */
	new_output_listener.notify = new_output_handler;
	wl_signal_add(&wl_backend->events.new_output, &new_output_listener);

	/* Bus keyboard (no headless input devices in wlroots-0.20). */
	if (setup_bus_keyboard() != 0)
		errx(1, "setup_bus_keyboard failed");

	/* Start backend. */
	if (!wlr_backend_start(wl_backend))
		errx(1, "wlr_backend_start failed");

	/* Add bus fd to event loop. */
	bus_source = wl_event_loop_add_fd(event_loop, bus_fd,
	    WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
	    bus_readable, NULL);
	if (bus_source == NULL)
		errx(1, "wl_event_loop_add_fd failed");

	/* Create headless output (triggers new_output_handler). */
	wlr_headless_add_output(wl_backend, DEFAULT_WIDTH, DEFAULT_HEIGHT);

	/* Wayland server socket for local clients. */
	wl_socket = wl_display_add_socket_auto(wl_dpy);
	if (wl_socket == NULL)
		errx(1, "wl_display_add_socket_auto failed");
	wayland_socket_name = wl_socket;
	wlr_log(WLR_INFO, "wayland socket: %s", wayland_socket_name);

	/* Its programs' MIME handler, and where it asks (open_place). */
	open_place();
	open_listen();

	/*
	 * Last: the syscall filter, in the guest only.  It goes here
	 * because everything the compositor opens is now open — the
	 * framebuffer mapped and the wire connected (guest_compositor),
	 * the backend started, the headless output added, the keymap
	 * loaded (setup_bus_keyboard), the Wayland socket bound — and
	 * the event loop below has not yet dispatched the first client
	 * or bus message, the untrusted input this guards.  One filter,
	 * inherited across the fork+execve of every spawned client
	 * (foot, firefox, wmenu), so the list is the app superset in
	 * lib/libsession/seccomp_app.c.  NO_NEW_PRIVS is already set by
	 * the identity drop in guest_compositor(); the container's
	 * compositor is filtered by the host launcher, not here.
	 */
	if (guest && seccomp_app_install() != 0)
		err(1, "seccomp");

	/*
	 * The session's X server, after the filter so it inherits it.  It
	 * connects once the loop below starts dispatching.
	 */
	xwl_start();

	/*
	 * Enter event loop.  Wayland client events and bus messages
	 * are both dispatched through wl_display_run().
	 */
	wlr_log(WLR_INFO, "entering event loop");
	wl_display_run(wl_dpy);

	wlr_log(WLR_INFO, "shutting down");

	/*
	 * Stop the spawned app trees while the display and the loop are
	 * still up: each window's close, then SIGHUP, SIGTERM, SIGKILL in
	 * turn (stop_order.h), so a program closes with its display
	 * there, as on its own.  Each spawn setsid()s, so its group
	 * reaches shell wrappers and grandchildren, X11 programs among
	 * them: the satellite stays until they are gone.  The reaper
	 * clears pgids of groups that emptied, so the stop signals only
	 * groups that are still ours.
	 */
	{
		pid_t			pg[SPAWN_TRACK_MAX];
		struct stop_res		res;
		int			i;

		stopping = 1;
		for (i = 0; i < spawn_count; i++)
			pg[i] = spawn_table[i]->pgid;
		stop_order(pg, spawn_count, &swd_stop_plan, stop_close,
		    stop_dispatch, NULL, &res);
		wlr_log(WLR_INFO, "stop: %d closed, %d killed",
		    res.close + res.hup + res.term, res.killed);
	}

	xwl_stop();

	if (bus_source != NULL)
		wl_event_source_remove(bus_source);

	/*
	 * Remove all listeners before wl_display_destroy().
	 * wlroots asserts that listener lists are empty when
	 * globals are torn down.
	 */
	wl_list_remove(&new_toplevel_listener.link);
	wl_list_remove(&new_popup_listener.link);
	wl_list_remove(&new_layer_surface_listener.link);
	wl_list_remove(&new_xdg_decoration_listener.link);
	wl_list_remove(&new_output_listener.link);
	if (activation != NULL)
		wl_list_remove(&activation_request_listener.link);
	if (headless_output != NULL) {
		wl_list_remove(&output_frame_listener.link);
		wl_list_remove(&output_destroy_listener.link);
	}
	wl_clip_fini();

	wlr_keyboard_finish(&bus_keyboard);
	wl_display_destroy_clients(wl_dpy);
	wl_display_destroy(wl_dpy);

	shm_cleanup();

	bus_conn_close(&bus);
	if (bus_fd >= 0)
		close(bus_fd);

	/* Remove listen socket if we were in listen mode. */
	if (preconn_fd < 0)
		(void)unlink(sock_path);

	wlr_log(WLR_INFO, "exiting");
	return (0);
}
