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
 * wl_screen -- dom0's link to the screen VM (wl_screen.c).  It needs of
 * swm-wl only what is below, so test_wl_screen links it alone.
 */

#ifndef WL_SCREEN_H
#define WL_SCREEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pixman.h>

struct wl_display;
struct wlr_backend;
struct wlr_output;
struct wlr_output_layout;
struct wlr_scene_buffer;
struct wlr_scene_tree;

/* swm-wl's (main.c): the loop, the KMS device, the layout, the desktop. */
extern struct wl_display	*wl_dpy;
extern struct wlr_backend	*backend;
extern struct wlr_output_layout	*output_layout;
extern struct wlr_scene_tree	*desktop_tree;
/* dom0's frame is up on the output: the lock, a band, a panel there. */
bool	dom0_frame_up(struct wlr_output *);
/* A session's buffer dom0 gave it (the allow list); NULL, not one. */
struct bus_session;
struct wlr_buffer;
const struct bus_session *bus_buffer_given(struct wlr_buffer *);
/* The session whose window a scene buffer is, by name (wl_session.c). */
const char	*screen_node_session(struct wlr_scene_buffer *);
/* What dom0 offers every session changed: each is offered again. */
void	session_bus_offer_changed(void);

/* An end of start gen, from the monitor's SCREEN record (tag 1 to 3). */
void	screen_end(uint64_t gen, uint64_t tag, int fd);
/* The link closed, its sources and frames gone; why said, if not NULL. */
void	screen_close(const char *why);
/*
 * Whether the screen draws the sessions' buffers: up, a frame of its
 * taken, ended for no output.  dom0's renderer is pixman, so only then
 * may a session send dma-bufs; screen_modifiers gives the ones it may
 * use, the modifiers of the screen's outputs, at most max, their count.
 */
bool	screen_draws(void);
size_t	screen_modifiers(uint64_t *mod, size_t max);
/* An output's frame as a SCENE, when the screen is up and it changed. */
void	screen_frame(struct wlr_output *);
/* A buffer node's damage, as wlroots' scene is given it; NULL, whole. */
void	screen_damage(struct wlr_scene_buffer *, const pixman_region32_t *);
/* b, a node's buffer of pixels drawn anew in place: the scene told, whole. */
void	screen_redrawn(struct wlr_scene_buffer *, struct wlr_buffer *);
/*
 * The output shows the screen's composited frame: dom0 commits it, the
 * scene draws nothing there.  screen_flip commits the latched frame, at
 * the output's frame; again, after the scene drew the output, the last
 * one too.
 */
bool	screen_shows(struct wlr_output *);
void	screen_flip(struct wlr_output *, bool again);
/*
 * Before a modeset of the output (decision 7): true while it must wait,
 * the screen's frame on it till the scene's frame has flipped there;
 * screen_scene_drew says the scene committed the output.
 */
bool	screen_hold_modeset(struct wlr_output *);
void	screen_scene_drew(struct wlr_output *);

#endif
