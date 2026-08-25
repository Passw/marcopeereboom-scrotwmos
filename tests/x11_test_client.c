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
 * window is up, the way an application file chooser is.
 *
 * Usage: x11_test_client [-C] [-c RRGGBB] [-t title] [-d ms]
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xcb/xcb.h>

static xcb_connection_t	*conn;
static xcb_screen_t	*screen;
static xcb_window_t	 main_win;
static xcb_window_t	 dlg_win;
static bool		 dialog_mode;
static bool		 dialog_mapped;
static uint32_t		 fill_color = 0x003366;
static const char	*win_title = "x11_test";
static int		 duration_ms = 2000;

static long
now_ms(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static xcb_window_t
create_win(int w, int h, const char *title, xcb_window_t transient_for)
{
	xcb_window_t	win;
	uint32_t	values[2];

	win = xcb_generate_id(conn);
	values[0] = fill_color;
	values[1] = XCB_EVENT_MASK_STRUCTURE_NOTIFY |
	    XCB_EVENT_MASK_EXPOSURE;
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root,
	    0, 0, (uint16_t)w, (uint16_t)h, 0,
	    XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
	    XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
	    XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
	    (uint32_t)strlen(title), title);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
	    XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
	    sizeof("x11test\0x11test") - 1, "x11test\0x11test");

	if (transient_for != XCB_WINDOW_NONE)
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win,
		    XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1,
		    &transient_for);

	xcb_map_window(conn, win);
	return (win);
}

int
main(int argc, char **argv)
{
	xcb_generic_event_t	*ev;
	long			 deadline;
	int			 ch, screen_num;

	while ((ch = getopt(argc, argv, "Cc:t:d:")) != -1) {
		switch (ch) {
		case 'C':
			dialog_mode = true;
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
		default:
			fprintf(stderr, "usage: x11_test_client [-C]"
			    " [-c RRGGBB] [-t title] [-d ms]\n");
			return (1);
		}
	}

	conn = xcb_connect(NULL, &screen_num);
	if (conn == NULL || xcb_connection_has_error(conn)) {
		fprintf(stderr, "cannot connect to X display\n");
		return (1);
	}
	screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;

	main_win = create_win(640, 480, win_title, XCB_WINDOW_NONE);
	xcb_flush(conn);

	deadline = now_ms() + duration_ms;
	while (now_ms() < deadline) {
		while ((ev = xcb_poll_for_event(conn)) != NULL) {
			switch (ev->response_type & 0x7f) {
			case XCB_MAP_NOTIFY: {
				xcb_map_notify_event_t *mn =
				    (xcb_map_notify_event_t *)ev;

				if (mn->window == main_win) {
					printf("MAPPED\n");
					fflush(stdout);
					if (dialog_mode && !dialog_mapped) {
						dialog_mapped = true;
						dlg_win = create_win(160, 120,
						    "dialog", main_win);
						xcb_flush(conn);
					}
				} else if (dialog_mode &&
				    mn->window == dlg_win) {
					printf("DIALOG_MAPPED\n");
					fflush(stdout);
				}
				break;
			}
			default:
				break;
			}
			free(ev);
		}
		if (xcb_connection_has_error(conn))
			break;
		usleep(20000);
	}

	printf("DONE\n");
	xcb_disconnect(conn);
	return (0);
}
