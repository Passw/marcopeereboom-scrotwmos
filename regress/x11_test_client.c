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
 * x11_test_client: minimal XCB client for swm-x11 e2e tests — the X11
 * twin of wl_test_client.  Maps a solid-color window; with -C it also
 * maps a 160x120 transient dialog (WM_TRANSIENT_FOR) once the main
 * window is up, the way an application file chooser is.  With -I it
 * takes commands on stdin: or_map maps an override-redirect window (a
 * tooltip, a menu) and says OR_MAPPED; or_unmap unmaps it and says
 * OR_UNMAPPED.
 *
 * With -e it runs a script of commands, semicolon-separated, once the
 * main window is mapped, as wl_testapp does: focus waits for the main
 * window's focus; copy TEXT and pcopy TEXT own CLIPBOARD and PRIMARY
 * holding TEXT (OK copy, OK pcopy; CLIP_LOST, PRIM_LOST when another
 * takes it); paste and ppaste wait up to 3 s for an owner with text, read
 * as UTF8_STRING (PASTE text, PPASTE text, or none); wait MS sleeps that
 * long, a copy a while after the focus, as a user's.  A command that
 * waits holds the rest.
 *
 * Usage: x11_test_client [-C] [-S] [-G] [-L] [-I] [-c RRGGBB] [-t title]
 *                        [-d ms] [-e cmds]
 */

#include <err.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xcb/xcb.h>
#include "tally.h"

static xcb_connection_t	*conn;
static xcb_screen_t	*screen;
static xcb_window_t	 main_win;
static xcb_window_t	 dlg_win;
static xcb_window_t	 or_win;
static bool		 commands;	/* -I */
static bool		 dialog_mode;
static bool		 dialog_mapped;
static bool		 steal_focus;
static bool		 globally_active;
static bool		 late_transient;
static xcb_atom_t	 a_protocols;
static xcb_atom_t	 a_take_focus;
static xcb_atom_t	 a_delete;	/* -D: WM_DELETE_WINDOW taken */
static uint32_t		 fill_color = 0x003366;
static const char	*win_title = "x11_test";
static int		 duration_ms = 2000;
static int		 strut_top;	/* -U: the main window's top strut */
static int		 wait_ms;	/* -W: a slow start, before any window */

/* -e: the script, where it stopped, and what holds it. */
#define SEL_TEXT_MAX	256
#define PASTE_MS	3000
static char		*script, *script_next;
static bool		 mapped, focused;
static enum { HOLD_NONE, HOLD_FOCUS, HOLD_OWNER, HOLD_NOTIFY } hold;
static xcb_atom_t	 a_clipboard, a_utf8, a_targets, a_xsel;
static xcb_atom_t	 paste_sel;
static long		 paste_deadline;
static char		 clip_text[SEL_TEXT_MAX], prim_text[SEL_TEXT_MAX];

static const char *
win_name(xcb_window_t w)
{
	if (w == main_win)
		return ("main");
	if (w == dlg_win)
		return ("dialog");
	return ("other");
}

static xcb_atom_t
intern(const char *name)
{
	xcb_intern_atom_reply_t	*r;
	xcb_atom_t		 a;

	r = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0,
	    (uint16_t)strlen(name), name), NULL);
	a = r != NULL ? r->atom : XCB_ATOM_NONE;
	free(r);
	return (a);
}

static xcb_window_t
create_win(int w, int h, const char *title, xcb_window_t transient_for)
{
	xcb_window_t	win;
	uint32_t	values[2];

	win = xcb_generate_id(conn);
	values[0] = fill_color;
	values[1] = XCB_EVENT_MASK_STRUCTURE_NOTIFY |
	    XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_FOCUS_CHANGE |
	    XCB_EVENT_MASK_KEY_PRESS;
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root,
	    0, 0, (uint16_t)w, (uint16_t)h, 0,
	    XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
	    XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
	    XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
	    (uint32_t)strlen(title), title);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
	    XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
	    sizeof("x11test\0x11test"), "x11test\0x11test");

	if (transient_for != XCB_WINDOW_NONE)
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
		    XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1,
		    &transient_for);
	else if (strut_top > 0) {
		/* The screen's top strut_top rows, its whole width. */
		uint32_t	part[12] = { 0, 0, (uint32_t)strut_top, 0,
				    0, 0, 0, 0, 0,
				    (uint32_t)screen->width_in_pixels - 1, 0, 0 };

		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
		    intern("_NET_WM_STRUT_PARTIAL"), XCB_ATOM_CARDINAL, 32,
		    12, part);
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
		    intern("_NET_WM_STRUT"), XCB_ATOM_CARDINAL, 32, 4, part);
	}

	if (globally_active) {
		/*
		 * Firefox-style Globally Active input model: input
		 * hint False + WM_TAKE_FOCUS.  The WM never sets
		 * focus on us directly — it sends WM_TAKE_FOCUS and
		 * we call SetInputFocus ourselves with the message's
		 * timestamp (ICCCM 4.1.7).
		 */
		uint32_t	hints[9] = { 1, 0, 0, 0, 0, 0, 0, 0, 0 };

		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
		    XCB_ATOM_WM_HINTS, XCB_ATOM_WM_HINTS, 32, 9, hints);
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
		    a_protocols, XCB_ATOM_ATOM, 32, 1, &a_take_focus);
	}
	if (a_delete != XCB_ATOM_NONE)
		xcb_change_property(conn, XCB_PROP_MODE_APPEND, win,
		    a_protocols, XCB_ATOM_ATOM, 32, 1, &a_delete);

	xcb_map_window(conn, win);
	return (win);
}

/* An override-redirect window: the WM never manages it, as a tooltip. */
static xcb_window_t
create_or(void)
{
	xcb_window_t	win;
	uint32_t	values[3];

	win = xcb_generate_id(conn);
	values[0] = fill_color;
	values[1] = 1;
	values[2] = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root,
	    20, 20, 100, 60, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
	    screen->root_visual, XCB_CW_BACK_PIXEL |
	    XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
	xcb_map_window(conn, win);
	return (win);
}

/* One command line from stdin, when one is there: -I. */
static void
read_command(void)
{
	static char	line[64];
	static size_t	len;
	ssize_t		n;
	char		c;

	while ((n = read(STDIN_FILENO, &c, 1)) == 1) {
		if (c != '\n') {
			if (len < sizeof(line) - 1)
				line[len++] = c;
			continue;
		}
		line[len] = '\0';
		len = 0;
		if (strcmp(line, "or_map") == 0 && or_win == XCB_WINDOW_NONE)
			or_win = create_or();
		else if (strcmp(line, "or_unmap") == 0 &&
		    or_win != XCB_WINDOW_NONE)
			xcb_unmap_window(conn, or_win);
		else {
			printf("ERR %s\n", line);
			fflush(stdout);
		}
		xcb_flush(conn);
		return;
	}
	if (n == 0)
		commands = false;	/* EOF: no more */
	else if (n < 0) {
		warn("x11_test_client: read commands");
		commands = false;
	}
}

static void
say(const char *s1, const char *s2)
{
	printf("%s%s%s\n", s1, s2 != NULL ? " " : "", s2 != NULL ? s2 : "");
	fflush(stdout);
}

/* copy, pcopy: own the selection, holding text. */
static void
own(xcb_atom_t sel, const char *text)
{
	(void)snprintf(sel == XCB_ATOM_PRIMARY ? prim_text : clip_text,
	    SEL_TEXT_MAX, "%s", text);
	xcb_set_selection_owner(conn, main_win, sel, XCB_CURRENT_TIME);
	xcb_flush(conn);
	say(sel == XCB_ATOM_PRIMARY ? "OK pcopy" : "OK copy", NULL);
}

/* Another asked for what we own: TARGETS, or the text, or nothing. */
static void
answer(xcb_selection_request_event_t *rq)
{
	xcb_selection_notify_event_t	 sn;
	xcb_atom_t			 targets[3];
	const char			*text;

	text = rq->selection == XCB_ATOM_PRIMARY ? prim_text : clip_text;
	memset(&sn, 0, sizeof(sn));
	sn.response_type = XCB_SELECTION_NOTIFY;
	sn.time = rq->time;
	sn.requestor = rq->requestor;
	sn.selection = rq->selection;
	sn.target = rq->target;
	sn.property = rq->property != XCB_ATOM_NONE ? rq->property :
	    rq->target;
	if (rq->target == a_targets) {
		targets[0] = a_targets;
		targets[1] = a_utf8;
		targets[2] = XCB_ATOM_STRING;
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, rq->requestor,
		    sn.property, XCB_ATOM_ATOM, 32, 3, targets);
	} else if (rq->target == a_utf8 || rq->target == XCB_ATOM_STRING)
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, rq->requestor,
		    sn.property, rq->target, 8, (uint32_t)strlen(text), text);
	else
		sn.property = XCB_ATOM_NONE;
	xcb_send_event(conn, 0, rq->requestor, XCB_EVENT_MASK_NO_EVENT,
	    (const char *)&sn);
	xcb_flush(conn);
}

/* paste, ppaste: once the selection has an owner, ask it. */
static void
paste_ask(void)
{
	xcb_get_selection_owner_reply_t	*r;
	xcb_window_t			 owner;

	r = xcb_get_selection_owner_reply(conn,
	    xcb_get_selection_owner(conn, paste_sel), NULL);
	owner = r != NULL ? r->owner : XCB_WINDOW_NONE;
	free(r);
	if (owner == XCB_WINDOW_NONE) {
		if (now_ms() < paste_deadline)
			return;			/* still HOLD_OWNER */
		say(paste_sel == XCB_ATOM_PRIMARY ? "PPASTE" : "PASTE",
		    "none");
		hold = HOLD_NONE;
		return;
	}
	xcb_convert_selection(conn, main_win, paste_sel, a_utf8, a_xsel,
	    XCB_CURRENT_TIME);
	xcb_flush(conn);
	hold = HOLD_NOTIFY;
}

/*
 * The owner answered: what it put in our property.  Nothing, before the
 * deadline, is asked again: a bridge (xwayland-satellite) that took the
 * selection on our focus may answer the first ask before its source is
 * in, as no hand pastes that fast.
 */
static void
paste_read(xcb_selection_notify_event_t *sn)
{
	xcb_get_property_reply_t	*p;
	char				 buf[SEL_TEXT_MAX];
	int				 n;
	const char			*tag;

	tag = sn->selection == XCB_ATOM_PRIMARY ? "PPASTE" : "PASTE";
	p = sn->property == XCB_ATOM_NONE ? NULL : xcb_get_property_reply(conn,
	    xcb_get_property(conn, 1, main_win, sn->property,
	    XCB_GET_PROPERTY_TYPE_ANY, 0, SEL_TEXT_MAX / 4), NULL);
	n = p != NULL ? xcb_get_property_value_length(p) : 0;
	if (n <= 0 && now_ms() < paste_deadline) {
		free(p);
		hold = HOLD_OWNER;	/* the main loop asks again */
		return;
	}
	hold = HOLD_NONE;
	if (n <= 0) {
		say(tag, "none");
	} else {
		if (n > (int)sizeof(buf) - 1)
			n = (int)sizeof(buf) - 1;
		memcpy(buf, xcb_get_property_value(p), (size_t)n);
		buf[n] = '\0';
		say(tag, buf);
	}
	free(p);
}

/* -e: the next commands, until one holds. */
static void
run_script(void)
{
	char	*cmd, *arg;

	while (hold == HOLD_NONE && (cmd = script_next) != NULL) {
		script_next = strchr(cmd, ';');
		if (script_next != NULL)
			*script_next++ = '\0';
		while (*cmd == ' ')
			cmd++;
		if ((arg = strchr(cmd, ' ')) != NULL)
			*arg++ = '\0';
		if (strcmp(cmd, "focus") == 0) {
			if (focused)
				say("OK focus", NULL);
			else
				hold = HOLD_FOCUS;
		} else if (strcmp(cmd, "wait") == 0 && arg != NULL) {
			/* As a user: a copy comes a while after the focus. */
			usleep((useconds_t)strtoul(arg, NULL, 10) * 1000);
		} else if (strcmp(cmd, "copy") == 0 && arg != NULL)
			own(a_clipboard, arg);
		else if (strcmp(cmd, "pcopy") == 0 && arg != NULL)
			own(XCB_ATOM_PRIMARY, arg);
		else if (strcmp(cmd, "paste") == 0 ||
		    strcmp(cmd, "ppaste") == 0) {
			paste_sel = cmd[0] == 'p' && cmd[1] == 'p' ?
			    XCB_ATOM_PRIMARY : a_clipboard;
			paste_deadline = now_ms() + PASTE_MS;
			hold = HOLD_OWNER;
			paste_ask();
		} else if (*cmd != '\0')
			say("ERR", cmd);
	}
}

int
main(int argc, char **argv)
{
	xcb_generic_event_t	*ev;
	long			 deadline;
	bool			 want_delete = false;
	int			 ch, screen_num;

	while ((ch = getopt(argc, argv, "CDSGLIU:W:c:t:d:e:")) != -1) {
		switch (ch) {
		case 'C':
			dialog_mode = true;
			break;
		case 'S':
			steal_focus = true;
			break;
		case 'G':
			globally_active = true;
			break;
		case 'D':
			want_delete = true;
			break;
		case 'L':
			late_transient = true;
			break;
		case 'I':
			commands = true;
			break;
		case 'c':
			fill_color = (uint32_t)strtoul(optarg, NULL, 16) &
			    0xffffff;
			break;
		case 't':
			win_title = optarg;
			break;
		case 'd':
			duration_ms = atoi(optarg);
			break;
		case 'U':
			strut_top = atoi(optarg);
			break;
		case 'W':
			wait_ms = atoi(optarg);
			break;
		case 'e':
			if ((script = strdup(optarg)) == NULL)
				err(1, "strdup");
			script_next = script;
			break;
		default:
			fprintf(stderr, "usage: x11_test_client [-C] [-D] [-S] [-G] [-L]"
			    " [-I] [-U rows] [-W ms] [-c RRGGBB] [-t title]"
			    " [-d ms] [-e cmds]\n");
			return (1);
		}
	}

	conn = xcb_connect(NULL, &screen_num);
	if (conn == NULL || xcb_connection_has_error(conn)) {
		fprintf(stderr, "cannot connect to X display\n");
		return (1);
	}
	screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;

	{
		xcb_intern_atom_reply_t	*r;

		r = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0,
		    sizeof("WM_PROTOCOLS") - 1, "WM_PROTOCOLS"), NULL);
		a_protocols = r ? r->atom : XCB_ATOM_NONE;
		free(r);
		r = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0,
		    sizeof("WM_TAKE_FOCUS") - 1, "WM_TAKE_FOCUS"), NULL);
		a_take_focus = r ? r->atom : XCB_ATOM_NONE;
		free(r);
	}
	if (want_delete)
		a_delete = intern("WM_DELETE_WINDOW");
	a_clipboard = intern("CLIPBOARD");
	a_utf8 = intern("UTF8_STRING");
	a_targets = intern("TARGETS");
	a_xsel = intern("SWM_XSEL");

	/* A program slow to its first window, as a browser is. */
	if (wait_ms > 0)
		usleep((useconds_t)wait_ms * 1000);
	main_win = create_win(640, 480, win_title, XCB_WINDOW_NONE);
	xcb_flush(conn);

	deadline = now_ms() + duration_ms;
	while (now_ms() < deadline) {
		while ((ev = xcb_poll_for_event(conn)) != NULL) {
			switch (ev->response_type & 0x7f) {
			case XCB_MAP_NOTIFY: {
				xcb_map_notify_event_t *mn =
				    (xcb_map_notify_event_t *)ev;

				if (mn->window == or_win &&
				    or_win != XCB_WINDOW_NONE) {
					printf("OR_MAPPED\n");
					fflush(stdout);
				} else if (mn->window == main_win) {
					printf("MAPPED\n");
					mapped = true;
					fflush(stdout);
					if (dialog_mode && !dialog_mapped) {
						dialog_mapped = true;
						dlg_win = create_win(160, 120,
						    "dialog", late_transient ?
						    XCB_WINDOW_NONE : main_win);
						xcb_flush(conn);
					}
				} else if (dialog_mode &&
				    mn->window == dlg_win) {
					printf("DIALOG_MAPPED\n");
					fflush(stdout);
					if (globally_active) {
						/*
						 * GTK focuses its own
						 * dialog when it maps;
						 * the WM's trust model
						 * for Globally Active
						 * families depends on
						 * it.
						 */
						xcb_set_input_focus(conn,
						    XCB_INPUT_FOCUS_PARENT,
						    dlg_win,
						    XCB_CURRENT_TIME);
						xcb_flush(conn);
						printf("SELF_FOCUS dialog\n");
						fflush(stdout);
					}
					if (late_transient) {
						/*
						 * GTK sometimes sets the
						 * transient hint only after
						 * mapping the dialog.
						 */
						xcb_change_property(conn,
						    XCB_PROP_MODE_REPLACE,
						    dlg_win,
						    XCB_ATOM_WM_TRANSIENT_FOR,
						    XCB_ATOM_WINDOW, 32, 1,
						    &main_win);
						xcb_flush(conn);
						printf("LATE_TRANSIENT\n");
						fflush(stdout);
					}
					if (steal_focus) {
						/*
						 * Firefox/GTK-style focus
						 * juggling: the client sets
						 * input focus onto the MAIN
						 * window right after its
						 * dialog maps.
						 */
						xcb_set_input_focus(conn,
						    XCB_INPUT_FOCUS_PARENT,
						    main_win,
						    XCB_CURRENT_TIME);
						xcb_flush(conn);
						printf("STOLE_FOCUS main\n");
						fflush(stdout);
					}
				}
				break;
			}
			case XCB_FOCUS_IN: {
				xcb_focus_in_event_t *fe =
				    (xcb_focus_in_event_t *)ev;

				printf("FOCUS_IN %s\n", win_name(fe->event));
				fflush(stdout);
				if (fe->event == main_win) {
					focused = true;
					if (hold == HOLD_FOCUS) {
						hold = HOLD_NONE;
						say("OK focus", NULL);
					}
				}
				break;
			}
			case XCB_FOCUS_OUT: {
				xcb_focus_out_event_t *fe =
				    (xcb_focus_out_event_t *)ev;

				printf("FOCUS_OUT %s\n", win_name(fe->event));
				fflush(stdout);
				if (fe->event == main_win)
					focused = false;
				break;
			}
			case XCB_KEY_PRESS: {
				xcb_key_press_event_t *ke =
				    (xcb_key_press_event_t *)ev;

				printf("KEY %s code=%u\n",
				    win_name(ke->event), ke->detail);
				fflush(stdout);
				break;
			}
			case XCB_CLIENT_MESSAGE: {
				xcb_client_message_event_t *cm =
				    (xcb_client_message_event_t *)ev;

				if (cm->type == a_protocols &&
				    a_delete != XCB_ATOM_NONE &&
				    cm->data.data32[0] == a_delete) {
					/* The WM's close: out, as an app. */
					printf("CLOSED\n");
					fflush(stdout);
					deadline = 0;
				} else if (cm->type == a_protocols &&
				    cm->data.data32[0] == a_take_focus) {
					printf("TAKE_FOCUS %s time=%u\n",
					    win_name(cm->window),
					    cm->data.data32[1]);
					fflush(stdout);
					xcb_set_input_focus(conn,
					    XCB_INPUT_FOCUS_PARENT,
					    cm->window,
					    cm->data.data32[1]);
					xcb_flush(conn);
				}
				break;
			}
			case XCB_UNMAP_NOTIFY: {
				xcb_unmap_notify_event_t *un =
				    (xcb_unmap_notify_event_t *)ev;

				if (un->window == or_win &&
				    or_win != XCB_WINDOW_NONE) {
					printf("OR_UNMAPPED\n");
					fflush(stdout);
				}
				break;
			}
			case XCB_SELECTION_REQUEST:
				answer((xcb_selection_request_event_t *)ev);
				break;
			case XCB_SELECTION_CLEAR:
				say(((xcb_selection_clear_event_t *)ev)->selection ==
				    XCB_ATOM_PRIMARY ? "PRIM_LOST" : "CLIP_LOST", NULL);
				break;
			case XCB_SELECTION_NOTIFY:
				if (hold == HOLD_NOTIFY)
					paste_read((xcb_selection_notify_event_t *)ev);
				break;
			case 0: {
				/* An X error: say which, or or_map just never
				 * says OR_MAPPED. */
				xcb_generic_error_t *xe =
				    (xcb_generic_error_t *)ev;

				printf("ERR x11 error %u on request %u "
				    "resource 0x%x\n", xe->error_code,
				    xe->major_code, xe->resource_id);
				fflush(stdout);
				break;
			}
			default:
				break;
			}
			free(ev);
		}
		if (xcb_connection_has_error(conn))
			break;
		if (hold == HOLD_OWNER)
			paste_ask();
		else if (hold == HOLD_NOTIFY && now_ms() >= paste_deadline) {
			/* An owner that never answers: none, not a wait
			 * for ever. */
			say(paste_sel == XCB_ATOM_PRIMARY ? "PPASTE" : "PASTE",
			    "none");
			hold = HOLD_NONE;
		}
		if (mapped && script_next != NULL)
			run_script();
		{
			struct pollfd	pfd[2];
			long		left;
			int		timeout, nfds;

			pfd[0].fd = xcb_get_file_descriptor(conn);
			pfd[0].events = POLLIN;
			pfd[0].revents = 0;
			pfd[1].fd = STDIN_FILENO;
			pfd[1].events = POLLIN;
			pfd[1].revents = 0;
			nfds = commands ? 2 : 1;
			left = deadline - now_ms();
			timeout = (left > 200) ? 200 : (int)left;
			if (timeout > 0)
				(void)poll(pfd, (nfds_t)nfds, timeout);
			if (commands && (pfd[1].revents & (POLLIN | POLLHUP)))
				read_command();
		}
	}

	printf("DONE\n");
	xcb_disconnect(conn);
	return (0);
}
