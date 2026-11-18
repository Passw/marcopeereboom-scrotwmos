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
 * wl_f1.c -- F1 help's words (wl_f1.h).
 */

#include "bin/swm-wl/wl_f1.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static const char *const	name[F1_SECTIONS] = {
	"keys", "tiling", "layouts", "window states", "tutorial", "panels",
	"worlds", "alerts", "power", "about"
};

static const char *const	what[F1_SECTIONS] = {
	"every key bound now",
	"where windows go",
	"vertical, horizontal, max, floating",
	"floating, below, maximized, fullscreen, free",
	"steps with the keys bound now",
	"what F1 to F12 show",
	"worlds, sessions, dom0",
	"amber, red, how to close",
	"sleep, lock, power off",
	"version, built, kernel, bios, microcode",
};

/*
 * The text sections, NULL-ended; keys, the tutorial and About are built.
 * A term and its words: the words from column 20, under each other.
 */
static const char *const	tiling[] = {
	"The window manager places every window for you. A new window takes",
	"its part of the region, and the other windows make room.",
	"",
	"Windows do not overlap unless you make a window float. There are no",
	"title bars to drag.",
	"",
	"Each monitor is a region, and each region shows one workspace. A",
	"workspace has two areas: the master area holds the main window, and",
	"the stack area holds the other windows. The layout sets the position",
	"of the two areas.",
	"",
	"Use the keyboard to move the focus, to swap windows, and to change",
	"the size of the master area.",
	"",
	"A program starts in the session of the workspace on the screen. A",
	"window cannot move to a workspace of another session.",
	NULL
};
static const char *const	layouts[] = {
	"vertical            The master area is on the left and the stack",
	"                    area is on the right. The windows in the stack",
	"                    area are in a column, from top to bottom.",
	"vertical flipped    The master area is on the right and the stack",
	"                    area is on the left.",
	"horizontal          The master area is on top and the stack area is",
	"                    below. The windows in the stack area are in a",
	"                    row, from left to right.",
	"horizontal flipped  The master area is below and the stack area is on",
	"                    top.",
	"max                 The focused window fills the region, except for",
	"                    the bar.",
	"floating            The window manager does not tile windows. You can",
	"                    move and resize each window.",
	NULL
};
static const char *const	states[] = {
	"Each state has a key that sets the state on and off. The keys page",
	"shows these keys.",
	"",
	"floating            The window is above the tiled windows. You can",
	"                    move and resize the window.",
	"below               The window floats, but below the other windows.",
	"maximized           The window fills the region, except for the bar.",
	"                    It stops when another window gets the focus.",
	"fullscreen          The window fills all of the region. It stays",
	"                    fullscreen when another window gets the focus.",
	"free                The window floats and belongs to no workspace and",
	"                    no region. It shows on all workspaces until you",
	"                    hide it.",
	NULL
};
/* A line a panel, its name as panel_name has it: test_panel_menu.sh. */
static const char *const	panels[] = {
	"F1   help      keys, panels, worlds, about",
	"F2   top       sessions, GPU engines, processes",
	"F3   log       log lines, this boot and earlier boots",
	"F4   alerts    alerts, each with its detail",
	"F5   network   uplink, net VM, sessions",
	"F6   disks     disks, mounts, session images",
	"F7   usb       USB devices, inputs, outputs",
	"F8   machine   CPU, temperature, memory, battery, sensors, firmware",
	"F9   iommu     IOMMU groups, shared devices, VM devices",
	"F10  power     lock, sleep, reboot, power off",
	"F11  backups   points, backup place",
	"F12  settings  pointer, keyboard",
	"",
	"Each panel: h lists its keys.",
	"Screen locked: only F10 opens.",
	NULL
};
static const char *const	worlds[] = {
	"A world has its own encrypted disks, its own key, and its own",
	"sessions. At boot, you open a world with its name and its password.",
	"",
	"A session is a sealed container or a virtual machine in a world.",
	"Programs run in sessions. F2 shows each session and its programs.",
	"",
	"The dom0 controls the machine. It draws the screen and these panels.",
	"It runs no programs of its own.",
	NULL
};
static const char *const	alerts[] = {
	"Amber               A Recoverable Alert. One part stopped; the other",
	"                    parts continue to operate.",
	"Red                 A Software Failure. A part that the dom0 needs",
	"                    stopped.",
	"",
	"An alert takes the keyboard until you close it. To close an alert,",
	"push Esc or click the alert. A red alert also closes with Enter.",
	"",
	"F4 lists each alert with its detail. F3 has the log.",
	"",
	"CAUTION: Do not type a password into an alert. An alert that asks for",
	"a password is not from the dom0.",
	NULL
};
static const char *const	power[] = {
	"Only the dom0 controls the power. Use F10 or the power button.",
	"",
	"Before the machine sleeps, the dom0 locks the screen. When the",
	"machine wakes, it shows the lock screen.",
	"",
	"A world cannot power off the machine.",
	"",
	"To stop a session:",
	"1. On F2, select the session.",
	"2. Push d.",
	"When you start a program in that session, the session starts again.",
	NULL
};
static const char *const *const	text[F1_SECTIONS] = {
	[F1_TILING] = tiling,
	[F1_LAYOUTS] = layouts,
	[F1_STATES] = states,
	[F1_PANELS] = panels,
	[F1_WORLDS] = worlds,
	[F1_ALERTS] = alerts,
	[F1_POWER] = power,
};

const char *
f1_name(int i)
{
	return (i >= 0 && i < F1_SECTIONS ? name[i] : "");
}

void
f1_index_row(char *raw, size_t len, int i)
{
	if (i < 0 || i >= F1_SECTIONS) {
		raw[0] = '\0';
		return;
	}
	(void)snprintf(raw, len, "%c %-15s %s", PANEL_DRILL, name[i], what[i]);
}

void
f1_head(char *raw, size_t len, int i)
{
	size_t	k;

	(void)snprintf(raw, len, "%s", f1_name(i));
	for (k = 0; raw[k] != '\0'; k++)
		raw[k] = (char)toupper((unsigned char)raw[k]);
}

const char *
f1_text(int i, int k)
{
	if (i < 0 || i >= F1_SECTIONS || text[i] == NULL || k < 0 ||
	    k >= f1_text_n(i))
		return (NULL);
	return (text[i][k]);
}

int
f1_text_n(int i)
{
	int	k;

	if (i < 0 || i >= F1_SECTIONS || text[i] == NULL)
		return (0);
	for (k = 0; text[i][k] != NULL; k++)
		;
	return (k);
}

void
f1_about_row(char *raw, size_t len, const char *label, const char *value)
{
	(void)snprintf(raw, len, "%-11s %s", label, value);
}

static const struct panel_key	f1_index_key[] = {
	{ "Enter", "open", "open selected section", PANEL_S_ROWS },
};

/* F1's own keys: on the index; on a page, none but the common ones. */
static const struct panel_keys	f1_keys_index = { f1_index_key, 1, NULL, 0,
				    PANEL_S_ROWS | PANEL_S_SCROLLS };
static const struct panel_keys	f1_keys_page = { NULL, 0, NULL, 0,
				    PANEL_S_BACK | PANEL_S_SCROLLS };

/* A page's text lines shown: under its header and a blank line. */
static int
page_rows(const struct f1_view *v)
{
	return (v->rows > 2 ? v->rows - 2 : 0);
}

void
f1_line(char *raw, size_t len, int idx, const struct f1_view *v)
{
	int	k;

	raw[0] = '\0';
	if (!v->page) {
		if (idx >= 1 && idx <= v->rows)
			f1_index_row(raw, len, v->itop + idx - 1);
		return;
	}
	k = v->top + idx - 3;
	if (idx == 1)
		f1_head(raw, len, v->sel);
	else if (idx >= 3 && idx - 3 < page_rows(v) && k < v->n)
		(void)snprintf(raw, len, "%s", v->text(k));
}

int
f1_sel_line(const struct f1_view *v)
{
	return (v->page ? -1 : 1 + v->sel - v->itop);
}

const struct panel_keys *
f1_keys(const struct f1_view *v, int *state)
{
	if (!v->page) {
		*state = PANEL_S_ROWS | (F1_SECTIONS > v->rows ?
		    PANEL_S_SCROLLS : 0);
		return (&f1_keys_index);
	}
	*state = PANEL_S_BACK | (v->n > page_rows(v) ? PANEL_S_SCROLLS : 0);
	return (&f1_keys_page);
}

void
f1_move(struct f1_view *v, int d)
{
	if (v->page) {
		v->top = panel_step(v->top, d, v->n - page_rows(v));
		return;
	}
	v->sel = panel_step(v->sel, d, F1_SECTIONS - 1);
	if (v->sel < v->itop)
		v->itop = v->sel;
	else if (v->rows > 0 && v->sel >= v->itop + v->rows)
		v->itop = v->sel - v->rows + 1;
}

int
f1_page_step(const struct f1_view *v)
{
	int	r = v->page ? page_rows(v) : v->rows;

	return (r > 1 ? r - 1 : 1);
}

void
f1_index_more(const struct f1_view *v, bool *above, bool *below)
{
	*above = v->itop > 0;
	*below = v->itop + v->rows < F1_SECTIONS;
}

int
f1_foot(char *raw, size_t len, const struct f1_view *v)
{
	int	shown = v->n - v->top;

	if (!v->page || v->n <= page_rows(v))
		return (-1);
	if (shown > page_rows(v))
		shown = page_rows(v);
	(void)snprintf(raw, len, "lines %d-%d of %d", v->top + 1,
	    v->top + shown, v->n);
	return (0);
}
