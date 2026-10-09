/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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
 * RandR (multi-monitor) support for the X11 backend, plus the screen
 * setup/extension-detection that builds the screens[] array those
 * functions operate on.
 *
 * Extracted from spectrwm.c:
 *
 * - get_screen_count()         number of X screens (xcb_setup_roots_length)
 * - get_screen()               xcb_screen_t for a given screen index
 * - find_screen()               swm_screen owning a given root window
 * - get_randr_rotation_label()  RandR rotation -> human string (debug only)
 * - new_region()                create/reuse a region from geometry
 * - scan_randr()                enumerate CRTCs, create/reuse regions
 * - screenchange()              handle XCB_RANDR_SCREEN_CHANGE_NOTIFY
 * - setup_extensions()          detect RandR/XInput2 support + versions
 * - setup_screens()             allocate screens[], create root regions
 *
 * find_screen() was not in the original read list for this extraction but
 * is implemented here too: it is a small, single-purpose "which swm_screen
 * owns this root window" lookup that screenchange() cannot work without,
 * and no other backend file's extraction manifest claims it.
 */

#include "x11.h"

/*
 * --- Pending externs --------------------------------------------------
 *
 * Used below but implemented in backend/library files not yet extracted
 * from spectrwm.c.  Declared here (matching the extern-per-file-that-
 * needs-it convention already used by bar_fmt.c/config.c/workspace.c for
 * the config globals) so this file is a valid, self-contained translation
 * unit.  Drop each line once its owning file lands the real prototype in
 * x11.h.
 */

/* libswm/swm.c config globals. */
extern int		 workspace_limit;
extern bool		 workspace_autorotate;

/* libswm/layout.c: layouts[] table (see workspace.c for the same pattern). */
extern struct swm_layout layouts[];

/* Cursor table, as main.c's cursors_load() sets it up. */
enum {
	XC_FLEUR,
	XC_BOTTOM_LEFT_CORNER,
	XC_BOTTOM_RIGHT_CORNER,
	XC_BOTTOM_SIDE,
	XC_LEFT_PTR,
	XC_LEFT_SIDE,
	XC_RIGHT_SIDE,
	XC_SIZING,
	XC_TOP_LEFT_CORNER,
	XC_TOP_RIGHT_CORNER,
	XC_TOP_SIDE,
	XC_MAX
};
struct cursors {
	char		*name;		/* Name used by Xcursor. */
	uint8_t		cf_char;	/* cursorfont index. */
	xcb_cursor_t	cid;
};
extern struct cursors	cursors[];

/* setscreencolor, freecolortype: now prototyped in x11.h (x11_conf.c). */

/* --- Screen enumeration ---------------------------------------------- */

/*
 * get_setup: return xcb_get_setup() after checking for connection errors.
 *
 * Extracted from spectrwm.c ~line 2238.  Every path that touches the
 * setup structure (get_screen_count, get_screen, enable_wm) should go
 * through here so a broken connection is caught early and diagnosed.
 */
static const struct xcb_setup_t *
get_setup(void)
{
	int	 errcode = xcb_connection_has_error(conn);
#ifdef XCB_CONN_ERROR
	/* libxcb >= 1.8 */
	const char	*s;
	switch (errcode) {
	case XCB_CONN_ERROR:
		s = "Socket, pipe or other stream error.";
		break;
	case XCB_CONN_CLOSED_EXT_NOTSUPPORTED:
		s = "Extension not supported.";
		break;
	case XCB_CONN_CLOSED_MEM_INSUFFICIENT:
		s = "Insufficient memory.";
		break;
	case XCB_CONN_CLOSED_REQ_LEN_EXCEED:
		s = "Request length exceeded.";
		break;
	case XCB_CONN_CLOSED_PARSE_ERR:
		s = "Error parsing display string.";
		break;
#ifdef XCB_CONN_CLOSED_INVALID_SCREEN
	/* libxcb >= 1.9 */
	case XCB_CONN_CLOSED_INVALID_SCREEN:
		s = "Invalid screen.";
		break;
#ifdef XCB_CONN_CLOSED_FDPASSING_FAILED
	/* libxcb >= 1.9.2 */
	case XCB_CONN_CLOSED_FDPASSING_FAILED:
		s = "Failed to pass file descriptor.";
		break;
#endif
#endif
	default:
		s = "Unknown error.";
	}
	if (errcode)
		errx(errcode, "X CONNECTION ERROR: %s", s);
#else
	if (errcode)
		errx(errcode, "X CONNECTION ERROR");
#endif
	return (xcb_get_setup(conn));
}

int
get_screen_count(void)
{
	return (xcb_setup_roots_length(get_setup()));
}

xcb_screen_t *
get_screen(int screen)
{
	const xcb_setup_t	*r;
	xcb_screen_iterator_t	iter;

	r = get_setup();
	iter = xcb_setup_roots_iterator(r);
	for (; iter.rem; --screen, xcb_screen_next(&iter))
		if (screen == 0)
			return (iter.data);

	return (NULL);
}

struct swm_screen *
find_screen(xcb_window_t id)
{
	int	i;

	if (id == XCB_WINDOW_NONE)
		return (NULL);

	for (i = 0; i < num_screens; i++)
		if (screens[i].root == id)
			return (&screens[i].base);

	return (NULL);
}

/* --- Region lifecycle -------------------------------------------------- */

static const char *
get_randr_rotation_label(int rot)
{
	const char *label;

	switch (rot) {
	case XCB_RANDR_ROTATION_ROTATE_0:
		label = "normal";
		break;
	case XCB_RANDR_ROTATION_ROTATE_90:
		label = "left";
		break;
	case XCB_RANDR_ROTATION_ROTATE_180:
		label = "inverted";
		break;
	case XCB_RANDR_ROTATION_ROTATE_270:
		label = "right";
		break;
	default:
		label = "invalid";
	}

	return (label);
}

void
new_region(struct swm_screen *s, int16_t x, int16_t y, uint16_t w, uint16_t h,
    uint16_t rot)
{
	struct swm_region	*r = NULL, *n;
	struct swm_workspace	*ws = NULL;
	int			i;
	uint32_t		wa[1];

	DNPRINTF(SWM_D_MISC, "screen[%d]:%dx%d+%d+%d,%s\n", s->idx, w, h, x, y,
	    get_randr_rotation_label(rot));

	/* remove any conflicting regions */
	n = TAILQ_FIRST(&s->rl);
	while (n) {
		r = n;
		n = TAILQ_NEXT(r, entry);
		if (X(r) < x + (int32_t)w &&
		    X(r) + (int32_t)WIDTH(r) > x &&
		    Y(r) < y + (int32_t)h &&
		    Y(r) + (int32_t)HEIGHT(r) > y) {
			if (r->ws->r != NULL)
				r->ws->old_r = r->ws->r;
			r->ws->r = NULL;
			free_stackable(X11_REGION(r)->st);
			X11_REGION(r)->st = NULL;
			bar_cleanup(r);
			xcb_destroy_window(conn, X11_REGION(r)->id);
			X11_REGION(r)->id = XCB_WINDOW_NONE;
			TAILQ_REMOVE(&s->rl, r, entry);
			TAILQ_INSERT_TAIL(&s->orl, r, entry);
		}
	}

	/* search old regions for one to reuse */

	/* size + location match */
	TAILQ_FOREACH(r, &s->orl, entry)
		if (X(r) == x && Y(r) == y && HEIGHT(r) == h && WIDTH(r) == w)
			break;

	/* size match (same axis) */
	if (r == NULL)
		TAILQ_FOREACH(r, &s->orl, entry)
			if ((r->g.r & SWM_ROTATION_VERT) ==
			    (rot & SWM_ROTATION_VERT) &&
			    HEIGHT(r) == h && WIDTH(r) == w)
				break;

	/* size match (different axis) */
	if (r == NULL)
		TAILQ_FOREACH(r, &s->orl, entry)
			if ((r->g.r & SWM_ROTATION_VERT) !=
			    (rot & SWM_ROTATION_VERT) &&
			    HEIGHT(r) == w && WIDTH(r) == h)
				break;

	if (r != NULL) {
		TAILQ_REMOVE(&s->orl, r, entry);
		/* try to use old region's workspace */
		if (r->ws->r == NULL)
			ws = r->ws;
	} else if ((r = calloc(1, sizeof(*X11_REGION(r)))) == NULL)
		err(1, "new_region: r calloc");

	if ((X11_REGION(r)->st = calloc(1, sizeof(*X11_REGION(r)->st))) ==
	    NULL)
		err(1, "new_region: st calloc");

	/* if we don't have a workspace already, find one */
	if (ws == NULL) {
		for (i = 0; i < workspace_limit; i++) {
			ws = get_workspace(s, i);
			if (ws && ws->r == NULL)
				break;
		}
	}

	if (ws == NULL)
		errx(1, "new_region: no free workspaces");

	X11_REGION(r)->st->type = STACKABLE_REGION;
	X11_REGION(r)->st->region = r;
	X11_REGION(r)->st->layer = SWM_LAYER_REGION;
	X11_REGION(r)->st->s = s;
	X(r) = x;
	Y(r) = y;
	WIDTH(r) = w;
	HEIGHT(r) = h;
	ROTATION(r) = rot;
	r->g_usable = r->g;
	r->has_bar = false;
	r->s = s;
	r->ws = ws;
	r->ws_prior = NULL;
	ws->r = r;
	outputs++;
	TAILQ_INSERT_TAIL(&s->rl, r, entry);

	if (workspace_autorotate)
		rotatews(ws, rot);

	/* Invisible region window to detect pointer events on empty regions. */
	X11_REGION(r)->id = xcb_generate_id(conn);
	wa[0] = XCB_EVENT_MASK_BUTTON_PRESS |
	    XCB_EVENT_MASK_BUTTON_RELEASE |
	    XCB_EVENT_MASK_ENTER_WINDOW |
	    XCB_EVENT_MASK_LEAVE_WINDOW |
	    XCB_EVENT_MASK_POINTER_MOTION |
	    XCB_EVENT_MASK_POINTER_MOTION_HINT;

	/* Depth of InputOnly always 0; visual must be CopyFromParent. */
	xcb_create_window(conn, 0, X11_REGION(r)->id, X11_SCREEN(r->s)->root,
	    X(r), Y(r), WIDTH(r), HEIGHT(r), 0, XCB_WINDOW_CLASS_INPUT_ONLY,
	    XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, wa);

	/* Make sure region input is at the bottom. */
	wa[0] = XCB_STACK_MODE_BELOW;
	xcb_configure_window(conn, X11_REGION(r)->id,
	    XCB_CONFIG_WINDOW_STACK_MODE, wa);

	xcb_map_window(conn, X11_REGION(r)->id);
}

void
scan_randr(struct swm_screen *s)
{
#ifdef XCB_RANDR_GET_SCREEN_RESOURCES_CURRENT /* RandR 1.3 */
	int						i, j;
	int						ncrtc = 0, nmodes = 0;
	xcb_randr_get_screen_resources_current_reply_t	*srr;
	xcb_randr_get_crtc_info_reply_t			*cir = NULL;
	xcb_randr_crtc_t				*crtc;
	xcb_randr_mode_info_t				*mode;
	int						minrate, currate;
#endif
	struct swm_region				*r;
	xcb_screen_t					*screen;

	if (s == NULL)
		return;

	DNPRINTF(SWM_D_MISC, "screen: %d\n", s->idx);

	if ((screen = get_screen(s->idx)) == NULL)
		errx(1, "ERROR: unable to get screen %d.", s->idx);

	/* Cleanup references. */
	clear_stack(s);

	/* remove any old regions */
	while ((r = TAILQ_FIRST(&s->rl)) != NULL) {
		r->ws->old_r = r->ws->r = NULL;
		free_stackable(X11_REGION(r)->st);
		X11_REGION(r)->st = NULL;
		bar_cleanup(r);
		xcb_destroy_window(conn, X11_REGION(r)->id);
		X11_REGION(r)->id = XCB_WINDOW_NONE;
		TAILQ_REMOVE(&s->rl, r, entry);
		TAILQ_INSERT_TAIL(&s->orl, r, entry);
	}
	outputs = 0;

	/* Update root region geometry. */
	s->r->g.w = screen->width_in_pixels;
	s->r->g.h = screen->height_in_pixels;

#ifdef XCB_RANDR_GET_SCREEN_RESOURCES_CURRENT
	/* Try to automatically detect regions based on RandR CRTC info. */
	if (randr_scan) {
		srr = xcb_randr_get_screen_resources_current_reply(conn,
		    xcb_randr_get_screen_resources_current(conn,
		    X11_SCREEN(s)->root), NULL);
		if (srr == NULL) {
			new_region(s, 0, 0, screen->width_in_pixels,
			    screen->height_in_pixels, SWM_ROTATION_DEFAULT);
			goto out;
		} else {
			ncrtc = srr->num_crtcs;
			nmodes = srr->num_modes;
		}

		minrate = -1;
		mode = xcb_randr_get_screen_resources_current_modes(srr);
		crtc = xcb_randr_get_screen_resources_current_crtcs(srr);
		for (i = 0; i < ncrtc; i++) {
			currate = SWM_RATE_DEFAULT;
			cir = xcb_randr_get_crtc_info_reply(conn,
			    xcb_randr_get_crtc_info(conn, crtc[i],
			    XCB_CURRENT_TIME), NULL);
			if (cir == NULL)
				continue;
			if (cir->num_outputs == 0) {
				free(cir);
				continue;
			}

			if (cir->mode == 0) {
				new_region(s, 0, 0, screen->width_in_pixels,
				    screen->height_in_pixels,
				    SWM_ROTATION_DEFAULT);
			} else {
				new_region(s, cir->x, cir->y, cir->width,
				    cir->height, cir->rotation & 0xf);

				/* Determine the crtc refresh rate. */
				for (j = 0; j < nmodes; j++) {
					if (mode[j].id == cir->mode) {
						if (mode[j].htotal &&
						    mode[j].vtotal)
							currate =
							    mode[j].dot_clock /
							    (mode[j].htotal *
							    mode[j].vtotal);
						break;
					}
				}

				if (minrate == -1 || currate < minrate)
					minrate = currate;
			}
			free(cir);
		}
		free(srr);

		X11_SCREEN(s)->rate = (minrate > 0) ? minrate :
		    SWM_RATE_DEFAULT;
		DNPRINTF(SWM_D_MISC, "Screen %d update rate: %d\n", s->idx,
		    X11_SCREEN(s)->rate);
	}
#endif /* XCB_RANDR_GET_SCREEN_RESOURCES_CURRENT */

	/* If detection failed, create a single region that spans the screen. */
	if (TAILQ_EMPTY(&s->rl))
		new_region(s, 0, 0, screen->width_in_pixels,
		    screen->height_in_pixels, SWM_ROTATION_DEFAULT);

#ifdef XCB_RANDR_GET_SCREEN_RESOURCES_CURRENT
out:
#endif
	/* Cleanup references to unused regions. */
	TAILQ_FOREACH(r, &s->orl, entry)
		kill_refs_region(r);

	DNPRINTF(SWM_D_MISC, "done.\n");
}

void
screenchange(xcb_randr_screen_change_notify_event_t *e)
{
	struct swm_screen		*s;
	struct swm_region		*r;
	struct swm_workspace		*ws;

	DNPRINTF(SWM_D_EVENT, "root: %#x\n", e->root);

	/* silly event doesn't include the screen index */
	s = find_screen(e->root);
	if (s == NULL)
		errx(1, "screenchange: screen not found.");

	/* brute force for now, just re-enumerate the regions */
	scan_randr(s);

	if (swm_debug & SWM_D_EVENT)
		print_win_geom(e->root);

	/* add bars to all regions */
	TAILQ_FOREACH(r, &s->rl, entry)
		bar_setup(r);

	/* Stack all regions. */
	refresh_stack(s);
	update_stacking(s);
	refresh_strut(s);
	update_layout(s);
	update_mapping(s);

	/* Focus region. */
	if (s->r_focus) {
		/* Update bar colors for existing focus. */
		r = s->r_focus;
		s->r_focus = NULL;
		set_region(r);
	} else {
		/* Focus on the first region. */
		r = TAILQ_FIRST(&s->rl);
		if (r)
			focus_region(r);
	}

	/* Unmap workspaces that are no longer visible. */
	RB_FOREACH(ws, swm_workspace_tree, &s->workspaces)
		if (ws->r == NULL)
			unmap_workspace(ws);

	ewmh_update_desktops(s);
	update_bars(s);

	flush();
	DNPRINTF(SWM_D_EVENT, "done.\n");
}

/* --- Extension / screen setup ------------------------------------------- */

void
setup_extensions(void)
{
	const xcb_query_extension_reply_t	*qep;
	xcb_randr_query_version_reply_t	*rqvr;
#ifdef SWM_XCB_HAS_XINPUT
	xcb_input_xi_query_version_reply_t	*xiqvr;
#endif

	randr_support = false;
	randr_scan = false;
	qep = xcb_get_extension_data(conn, &xcb_randr_id);
	if (qep != NULL && qep->present) {
		DNPRINTF(SWM_D_INIT, "XCB RandR version: %u.%u.\n",
		    XCB_RANDR_MAJOR_VERSION, XCB_RANDR_MINOR_VERSION);
		rqvr = xcb_randr_query_version_reply(conn,
		    xcb_randr_query_version(conn, XCB_RANDR_MAJOR_VERSION,
		    XCB_RANDR_MINOR_VERSION), NULL);
		if (rqvr) {
			DNPRINTF(SWM_D_INIT, "X server RandR version: %u.%u, "
			    "major_opcode: %u, first_event: %u\n",
			    rqvr->major_version, rqvr->minor_version,
			    qep->major_opcode, qep->first_event);
			if (rqvr->major_version >= 1) {
				randr_support = true;
				randr_eventbase = qep->first_event;

				if (rqvr->minor_version >= 3 ||
				    rqvr->major_version > 1)
					randr_scan = true;
			}
			free(rqvr);
		}
	}
	DNPRINTF(SWM_D_INIT, "randr_support: %s, randr_scan: %s\n",
	    YESNO(randr_support), YESNO(randr_scan));

#ifdef SWM_XCB_HAS_XINPUT
	xinput2_support = false;
	xinput2_raw = false;
	qep = xcb_get_extension_data(conn, &xcb_input_id);
	if (qep != NULL && qep->present) {
		DNPRINTF(SWM_D_INIT, "XCB XInput version: %u.%u.\n",
		    XCB_INPUT_MAJOR_VERSION, XCB_INPUT_MINOR_VERSION);
		xiqvr = xcb_input_xi_query_version_reply(conn,
		    xcb_input_xi_query_version(conn, XCB_INPUT_MAJOR_VERSION,
		    XCB_INPUT_MINOR_VERSION), NULL);
		if (xiqvr) {
			DNPRINTF(SWM_D_INIT, "X server XInput version: %u.%u, "
			    "major_opcode: %u\n", xiqvr->major_version,
			    xiqvr->minor_version, qep->major_opcode);
			if (xiqvr->major_version >= 2) {
				xinput2_support = true;
				xinput2_opcode = qep->major_opcode;
#ifdef XCB_INPUT_RAW_BUTTON_PRESS
				if (xiqvr->minor_version >= 1 ||
				    xiqvr->major_version > 2)
					xinput2_raw = true;
#endif
			}
			free(xiqvr);
		}
	}
#endif /* SWM_XCB_HAS_XINPUT */
	DNPRINTF(SWM_D_INIT, "xinput2_support: %s, xinput2_raw: %s\n",
	    YESNO(xinput2_support), YESNO(xinput2_raw));
}

void
setup_screens(void)
{
	struct swm_screen		*s;
	xcb_pixmap_t			pmap;
	xcb_depth_iterator_t		diter;
	xcb_visualtype_iterator_t	viter;
	xcb_void_cookie_t		cmc;
	xcb_generic_error_t		*error;
	XVisualInfo			vtmpl, *vlist;
	int				i, vcount;
	uint32_t			wa[3];
	xcb_screen_t			*screen;

	/*
	 * NOTE: unlike spectrwm.c's setup_screens() (which uses a local
	 * num_screens and never touches the global), this backend keeps
	 * num_screens as a maintained global (see x11.h) that other files
	 * (main.c's event loop, x11_conf.c's setconfregion(), find_screen()
	 * above) read directly.  This is the function that allocates
	 * screens[], so it is the natural place to set it.
	 */
	num_screens = get_screen_count();
	if ((screens = calloc(num_screens, sizeof(*screens))) == NULL)
		err(1, "setup_screens: calloc");

	/* map physical screens */
	for (i = 0; i < num_screens; i++) {
		DNPRINTF(SWM_D_INIT, "init screen: %d\n", i);
		s = &screens[i].base;
		s->idx = i;

		if ((screen = get_screen(i)) == NULL)
			errx(1, "ERROR: unable to get screen %d.", i);

		/* Create region for root. */
		if ((s->r = calloc(1, sizeof(*X11_REGION(s->r)))) == NULL)
			err(1, "setup_screens: calloc");

		TAILQ_INIT(&s->rl);
		TAILQ_INIT(&s->orl);
		RB_INIT(&s->workspaces);
		TAILQ_INIT(&s->priority);
		SLIST_INIT(&X11_SCREEN(s)->stack);
		SLIST_INIT(&X11_SCREEN(s)->struts);
		TAILQ_INIT(&s->fl);
		TAILQ_INIT(&s->iconified);
		TAILQ_INIT(&s->managed);
		session_cfg_init(s);

		X11_REGION(s->r)->id = XCB_WINDOW_NONE; /* Not needed for root region. */
		X(s->r) = 0;
		Y(s->r) = 0;
		WIDTH(s->r) = screen->width_in_pixels;
		HEIGHT(s->r) = screen->height_in_pixels;
		s->r->g_usable = s->r->g;
		s->r->s = s;
		s->r->ws = get_workspace(s, -1);
		s->r->ws->r = s->r;
		s->r->ws->cur_layout = &layouts[SWM_FLOATING_STACK];
		s->focus = NULL;
		s->r_focus = NULL;
		X11_SCREEN(s)->rate = SWM_RATE_DEFAULT;
		X11_SCREEN(s)->root = screen->root;
		X11_SCREEN(s)->active_window = screen->root;
		X11_SCREEN(s)->depth = screen->root_depth;
		X11_SCREEN(s)->visual = screen->root_visual;
		X11_SCREEN(s)->colormap = screen->default_colormap;
		X11_SCREEN(s)->xvisual = DefaultVisual(display, i);
		X11_SCREEN(s)->bar_xftfonts = NULL;
		s->managed_count = 0;

		DNPRINTF(SWM_D_INIT, "root_depth: %d, screen_depth: %d\n",
		    screen->root_depth, xcb_aux_get_depth(conn, screen));

		/* Use the maximum supported screen depth. */
		for (diter = xcb_screen_allowed_depths_iterator(screen);
		    diter.rem; xcb_depth_next(&diter)) {
			if (diter.data->depth > X11_SCREEN(s)->depth) {
				for (viter =
				    xcb_depth_visuals_iterator(diter.data);
				    viter.rem; xcb_visualtype_next(&viter)) {
					if (viter.data->_class !=
					    XCB_VISUAL_CLASS_TRUE_COLOR)
						continue;
					/* At depth 32, skip if no alpha. */
					if (diter.data->depth == 32 &&
					    (viter.data->red_mask |
					    viter.data->green_mask |
					    viter.data->blue_mask) ==
					    0xFFFFFFFF)
						continue;
					X11_SCREEN(s)->depth =
					    diter.data->depth;
					X11_SCREEN(s)->visual =
					    viter.data->visual_id;
					DNPRINTF(SWM_D_INIT, "Found TrueColor "
					    "visual %#x, depth: %d.\n",
					    X11_SCREEN(s)->visual,
					    X11_SCREEN(s)->depth);
					break;
				}
			}
		}

		/* Create a new colormap if not using the root visual */
		if (X11_SCREEN(s)->visual != screen->root_visual) {
			/* Find the corresponding Xlib visual struct for Xft. */
			vtmpl.visualid = X11_SCREEN(s)->visual;
			vlist = XGetVisualInfo(display, VisualIDMask, &vtmpl,
			    &vcount);
			if (vlist) {
				if (vcount > 0)
					X11_SCREEN(s)->xvisual =
					    vlist[0].visual;
				XFree(vlist);
			}

			DNPRINTF(SWM_D_INIT, "Creating new colormap.\n");
			X11_SCREEN(s)->colormap = xcb_generate_id(conn);
			cmc = xcb_create_colormap_checked(conn,
			    XCB_COLORMAP_ALLOC_NONE, X11_SCREEN(s)->colormap,
			    X11_SCREEN(s)->root, X11_SCREEN(s)->visual);
			if ((error = xcb_request_check(conn, cmc))) {
				DNPRINTF(SWM_D_MISC, "error:\n");
				event_error(error);
				free(error);
			}
		}

		DNPRINTF(SWM_D_INIT, "Using visual %#x, depth: %d.\n",
		    X11_SCREEN(s)->visual,
		    xcb_aux_get_depth_of_visual(screen, X11_SCREEN(s)->visual));

		/* Set default colors. */
		setup_colors(s);

		/* set default cursor */
		wa[0] = cursors[XC_LEFT_PTR].cid;
		xcb_change_window_attributes(conn, X11_SCREEN(s)->root,
		    XCB_CW_CURSOR, wa);

		/* Create graphics context. */

		/* xcb_create_gc determines root/depth from a drawable. */
		pmap = xcb_generate_id(conn);
		xcb_create_pixmap(conn, X11_SCREEN(s)->depth, pmap,
		    X11_SCREEN(s)->root, 10, 10);

		X11_SCREEN(s)->gc = xcb_generate_id(conn);
		wa[0] = wa[1] = screen->black_pixel;
		wa[2] = 0;
		xcb_create_gc(conn, X11_SCREEN(s)->gc, pmap,
		    XCB_GC_FOREGROUND | XCB_GC_BACKGROUND |
		    XCB_GC_GRAPHICS_EXPOSURES, wa);
		xcb_free_pixmap(conn, pmap);

		/* Create window for input fallback as well as EWMH support. */
		X11_SCREEN(s)->swmwin = xcb_generate_id(conn);
		wa[0] = 1;
		wa[1] = XCB_EVENT_MASK_PROPERTY_CHANGE;
		xcb_create_window(conn, XCB_COPY_FROM_PARENT,
		    X11_SCREEN(s)->swmwin, X11_SCREEN(s)->root, -1, -1, 1, 1,
		    0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
		    XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, wa);
		/* Keep any existing override-redirect windows on top. */
		wa[0] = XCB_STACK_MODE_BELOW;
		xcb_configure_window(conn, X11_SCREEN(s)->swmwin,
		    XCB_CONFIG_WINDOW_STACK_MODE, wa);
		xcb_map_window(conn, X11_SCREEN(s)->swmwin);

#if defined(SWM_XCB_HAS_XINPUT) && defined(XCB_INPUT_RAW_BUTTON_PRESS)
		setup_xinput2(s);
#endif

		scan_randr(s);
		if (randr_support)
			xcb_randr_select_input(conn, X11_SCREEN(s)->root,
			    XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
	}

	/*
	 * libswm reaches them through ctx: a workspace's name,
	 * session_default (which swm-x11 keeps as a name; it routes
	 * nothing through it).
	 */
	if ((ctx->screens = calloc(num_screens, sizeof(*ctx->screens))) ==
	    NULL)
		err(1, "setup_screens: calloc");
	for (i = 0; i < num_screens; i++)
		ctx->screens[i] = &screens[i].base;
	ctx->num_screens = num_screens;
}

/*
 * setup_colors: set default screen colors.
 * Extracted from spectrwm.c:6128.
 */
void
setup_colors(struct swm_screen *s)
{
	setscreencolor(s, "red", SWM_S_COLOR_FOCUS, 0);
	setscreencolor(s, "rgb:88/88/88", SWM_S_COLOR_UNFOCUS, 0);
	setscreencolor(s, "yellow", SWM_S_COLOR_FOCUS_FREE, 0);
	setscreencolor(s, "rgb:88/88/00", SWM_S_COLOR_UNFOCUS_FREE, 0);
	setscreencolor(s, "rgb:00/80/80", SWM_S_COLOR_BAR_BORDER, 0);
	setscreencolor(s, "rgb:80/80/00", SWM_S_COLOR_BAR_BORDER_FREE, 0);
	setscreencolor(s, "rgb:00/40/40", SWM_S_COLOR_BAR_BORDER_UNFOCUS, 0);
	setscreencolor(s, "black", SWM_S_COLOR_BAR, 0);
	setscreencolor(s, "rgb:40/40/00", SWM_S_COLOR_BAR_FREE, 0);
	setscreencolor(s, "rgb:a0/a0/a0", SWM_S_COLOR_BAR_FONT, 0);
	setscreencolor(s, "rgb:ff/ff/ff", SWM_S_COLOR_BAR_FONT_FREE, 0);
}

/*
 * print_win_geom: debug helper, dumps a window's XCB geometry via
 * xcb_get_geometry().  Takes a raw window id (root windows included, so
 * this cannot take a struct swm_win *) -- matches the call in
 * screenchange() above.  Extracted from spectrwm.c:16234.
 */
void
print_win_geom(xcb_window_t w)
{
	xcb_get_geometry_reply_t	*wa;

	wa = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, w), NULL);
	if (wa == NULL) {
		DNPRINTF(SWM_D_MISC, "win %#x not found\n", w);
		return;
	}

	DNPRINTF(SWM_D_MISC, "win %#x, root: %#x, depth: %u, (x,y) w x h: "
	    "(%d,%d) %d x %d, border: %d\n", w, wa->root, wa->depth, wa->x,
	    wa->y, wa->width, wa->height, wa->border_width);

	free(wa);
}
