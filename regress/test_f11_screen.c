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
 * test_f11_screen -- F11's screen (bin/swm-wl/wl_f11.c;
 * doc/design-timemachine.md, "The screen"), drawn in every state:
 *
 *   width    every line fits the body, F11_WIDTH columns, the keys
 *            line too
 *   words    no name of the code's on the screen: store, anchor,
 *            reflink, record, world, the install's default
 *   rows     the fields and the list's header keep their lines in every
 *            state, each a label and one value, no ( or ,: Points 3,
 *            Points count 4, Last point 5, Free space 6, Backup 8, the
 *            header F11_HEADER
 *   keys     every key the keys line names does something; a key it
 *            does not name does nothing (Enter and Delete on the points,
 *            p with a place, d with no point)
 *   cursor   o asks and the box names it; on: y turns them on, any
 *            other key keeps them off; off and d (with the count) ask
 *            the screen's password, Enter with one does it, with none
 *            keeps them
 *   back     Esc goes back a level: from a question, from the disks;
 *            on the top level it closes
 *   gate     a refused keyboard asks nothing and acts on nothing
 *   list     the position at the header's end, the list scrolled to the
 *            cursor, Home and End
 *   pass     the password box: one * a character, Backspace, Enter makes
 *   point    m mounts the point under the cursor, no question, u
 *            unmounts it, each named only where it works; any number
 *            mounted, each row says so; the mount's end the answer once;
 *            a VM's disk and a refused keyboard mount nothing
 *   now      n takes a point, d then o deletes the old ones, each named
 *            only where it works; the end said once: the time taken, no
 *            change since the newest, how many deleted or nothing
 *   dr       the Disaster recovery row: "-" until the sessions are read,
 *            N/A while any image or the share has no copy or the
 *            phrase was never shown, else the oldest latest copy's
 *            time; Enter on it the page, a row an image (stopped ones
 *            too), the share, the phrase; Esc back to the row
 *   details  Enter shows a point's Taken, Holds, Size and Mounted,
 *            nothing asked; m and u there too; it follows its point as
 *            newer ones come, and a point gone goes back to the list
 *   browse   b on a point mounts it when it is not, then its top
 *            directory: line 1 the point and the path, a row a name, its
 *            kind, size and modify time; Enter in, Backspace up, a page
 *            at a time; Esc back where b was, the point still mounted;
 *            unmounted elsewhere, back, said; a refused mount, a VM's
 *            disk and a refused keyboard browse nothing
 *   session  line 1 names the focused workspace's session; a workspace
 *            with none says so, and nothing else is drawn
 */

#include "bin/swm-wl/wl_f11.h"
#include "lib/libsession/mon_place.h"	/* PLACE_* */
#include "lib/libsession/mon_points.h"
#include "regress/tally.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOW	((time_t)1793188800)	/* 2026-10-28 12:00 UTC */
#define RAW	256			/* PANEL_RAW */

static struct f11	f;
static bool		allow = true;

static bool
gate(struct f11 *g, uint32_t mode, void *arg)
{
	(void)g;
	(void)mode;
	(void)arg;
	return (allow);
}

static enum f11_do
press(xkb_keysym_t sym)
{
	return (f11_press(&f, sym, NULL, 0, gate, NULL));
}

/* d, then o: the old points deleted now, as c did; NONE when d asks nothing. */
static enum f11_do
old(void)
{
	if (press(XKB_KEY_d) != F11_DRAW || f.ask != F11_ASK_DELETE)
		return (F11_NONE);
	return (press(XKB_KEY_o));
}

static enum f11_do
type(const char *c)
{
	return (f11_press(&f, XKB_KEY_NoSymbol, c, strlen(c), gate, NULL));
}

/* The popup's answer, as the panel's f11_pop_answer gives it to F11. */
static enum f11_do	pop_did;

static void
pop_answer(enum panel_answer a, const char *utf8, size_t len,
    enum key_trust trust, void *arg)
{
	(void)trust;
	(void)arg;
	pop_did = f11_pop_answered(&f, a, utf8, len, gate, NULL);
}

/*
 * A key on F11's popup as the panel sends it (panel_popup_key, the F
 * screens'): what F11 left to do; F11_NONE with no popup up.
 */
static enum f11_do
pkey(xkb_keysym_t sym, const char *utf8)
{
	struct panel_popup	p;

	pop_did = F11_NONE;
	if (!f11_popup(&f, &p))
		return (F11_NONE);
	p.answer = pop_answer;
	panel_popup_key(&p, sym, utf8, utf8 != NULL ? strlen(utf8) : 0,
	    KEY_KEPT);
	return (pop_did);
}

/*
 * Line idx as the panel draws F11: line 0 the F screens' keys line
 * (wl_fscreen.h), the popup's while one is up, from its first key.
 */
static void
line(int idx, char *raw, size_t len)
{
	const struct panel_keys	*k;
	struct panel_popup	 p;
	int			 st, first = 0;

	if (idx != 0) {
		f11_line(&f, NOW, idx, raw, len);
		return;
	}
	k = f11_keys_now(&f, &st);
	if (f11_popup(&f, &p))
		panel_popup_keys(raw, len, &p, F11_WIDTH);
	else
		(void)panel_keys_line(raw, len, k, st, F11_WIDTH, &first);
}

/* The popup up, as the panel draws it: its box. false: none. */
static bool
popup(struct panel_box *b)
{
	struct panel_popup	p;

	if (!f11_popup(&f, &p))
		return (false);
	panel_popup_box(b, &p, F11_WIDTH, F11_LINES);
	return (true);
}

/* Session marco: on, n points an hour apart, a USB place or none, disks. */
static void
world(bool on, uint32_t n, bool place, uint32_t ndisks)
{
	uint32_t	i;

	memset(&f, 0, sizeof(f));
	(void)snprintf(f.session, sizeof(f.session), "marco");
	f11_reset(&f);	/* opened: then its first sample */
	f.ok = true;
	f.st.home = 1;
	f.st.on = on;
	f.st.room = POINTS_ROOM_OK;
	f.st.store_size = 200ULL << 30;
	f.st.store_free = 41ULL << 30;
	f.st.home_bytes = 18ULL << 30;
	f.st.anchor_bytes = 2ULL << 30;
	f.st.nfree = 3;
	f.st.frees[0] = 42ULL << 30;
	f.st.frees[2] = 41ULL << 30;
	f.st.keep_week = 32;
	f.st.last = POINTS_TAKEN + 1;
	f.st.npoints = n;
	for (i = 0; i < n; i++)
		f.st.hours[i] = NOW - 3600 - (int64_t)i * 3600;
	if (place) {
		f.st.place.kind = KEYS_PLACE_USB;
		f.st.place.state = HELPER_PLACE_DONE;
		(void)snprintf(f.st.place.last, sizeof(f.st.place.last),
		    "20261028T10Z");
		f.st.place.free = 120ULL << 30;
	}
	f.st.ndisks = ndisks;
	for (i = 0; i < ndisks; i++) {
		f.st.disks[i].dev = 0x810 + i;
		f.st.disks[i].bytes = 500ULL << 30;
		(void)snprintf(f.st.disks[i].name, sizeof(f.st.disks[i].name),
		    "sd%c1", 'b' + i);
	}
	f11_sampled(&f);
}

static const char *const	banned[] = { "store", "anchor", "reflink",
				    "record", "world", "install's default",
				    "src", "thinned", "copy", "copies", NULL };

/* The fields the top level draws in every state: a label, one value. */
static const struct {
	int		 idx;
	const char	*label;
} fields[] = {
	{ F11_FIELD, "  Points          " },
	{ F11_FIELD + 1, "  Points count    " },
	{ F11_FIELD + 2, "  Last point      " },
	{ F11_FIELD + 3, "  Free space      " },
	{ F11_FIELD + 5, "  Backup          " },
};

/*
 * A question's popup: up, its box no wider than the body, every line
 * of it without a banned word or a (; where it goes and how it looks
 * are the F screens' (test_fscreen).  False and why on a miss.
 */
static bool
box_ok(const char *name, char *why, size_t len)
{
	struct panel_box	b;
	int			i, w;

	if (!popup(&b))
		return (snprintf(why, len, "%s: no popup", name), false);
	if (b.w > F11_WIDTH)
		return (snprintf(why, len, "%s: the popup is %d wide", name,
		    b.w), false);
	for (i = 0; i < b.n; i++) {
		if (strchr(b.line[i], '(') != NULL)
			return (snprintf(why, len, "%s: popup line %d has a (: "
			    "%s", name, i, b.line[i]), false);
		for (w = 0; banned[w] != NULL; w++)
			if (strstr(b.line[i], banned[w]) != NULL)
				return (snprintf(why, len, "%s: popup line %d "
				    "says \"%s\": %s", name, i, banned[w],
				    b.line[i]), false);
	}
	return (true);
}

/* The whole screen's checks, in state name: false and why on a miss. */
static bool
screen(const char *name, char *why, size_t len)
{
	char	raw[RAW];
	int	i, b;

	for (i = 0; i < F11_LINES; i++) {
		line(i, raw, sizeof(raw));
		if (strlen(raw) > F11_WIDTH) {
			(void)snprintf(why, len, "%s: line %d is %zu wide: %s",
			    name, i, strlen(raw), raw);
			return (false);
		}
		/* No screen text has parentheses. */
		if (strchr(raw, '(') != NULL)
			return (snprintf(why, len, "%s: line %d has a (: %s",
			    name, i, raw), false);
		for (b = 0; banned[b] != NULL; b++)
			if (strstr(raw, banned[b]) != NULL) {
				(void)snprintf(why, len, "%s: line %d says "
				    "\"%s\": %s", name, i, banned[b], raw);
				return (false);
			}
	}
	/* A question: its box over the middle, the fields under it. */
	if (f.ask != 0)
		return (box_ok(name, why, len));
	/* The disaster recovery page, the help: no fields, their own lines. */
	if (f.level == F11_DRPAGE)
		return (true);
	/* The browse: a table too, its header on the same line. */
	if (f.level == F11_BROWSE) {
		line(F11_DR, raw, sizeof(raw));
		return (strncmp(raw, "  Name", 6) == 0 ? true :
		    (snprintf(why, len, "%s: line %d: %s", name, F11_DR,
		    raw), false));
	}
	for (i = 0; i < (int)(sizeof(fields) / sizeof(fields[0])) &&
	    f.level != F11_POINT; i++) {
		line(fields[i].idx, raw, sizeof(raw));
		if (strncmp(raw, fields[i].label, PANEL_STATUS_COL) != 0)
			return (snprintf(why, len, "%s: line %d: %s", name,
			    fields[i].idx, raw), false);
	}
	/*
	 * Every field drawn: a status line's label, one value at
	 * PANEL_STATUS_COL, no comma; no ( on any line (the check above).
	 */
	for (i = F11_FIELD; i <= F11_FIELD_END; i++) {
		line(i, raw, sizeof(raw));
		if (raw[0] != '\0' && (strlen(raw) <= PANEL_STATUS_COL ||
		    raw[2] == ' ' || raw[PANEL_STATUS_COL - 1] != ' ' ||
		    raw[PANEL_STATUS_COL] == ' ' || strchr(raw, ',') != NULL))
			return (snprintf(why, len, "%s: field %d: %s", name, i,
			    raw), false);
	}
	line(F11_HEADER, raw, sizeof(raw));
	if (f.level == F11_POINT ? raw[0] != '\0' : strncmp(raw, f.level ==
	    F11_PLACE ? "  USB disk" : "  When", 6) != 0)
		return (snprintf(why, len, "%s: line %d: %s", name, F11_HEADER,
		    raw), false);
	return (true);
}

/*
 * The keys that work now: on the keys line, or past its width, as
 * Right scrolls it (wl_fscreen.h): the line at any width, all.
 */
static bool
keys_say(const char *s)
{
	const struct panel_keys	*k;
	struct panel_popup	 p;
	char			 raw[RAW], all[1024];
	int			 st, first = 0;

	line(0, raw, sizeof(raw));
	k = f11_keys_now(&f, &st);
	if (f11_popup(&f, &p))
		panel_popup_keys(all, sizeof(all), &p, F11_WIDTH);
	else
		(void)panel_keys_line(all, sizeof(all), k, st, 1000, &first);
	return (strstr(raw, s) != NULL || strstr(all, s) != NULL);
}

static bool
any_line(const char *s)
{
	struct panel_box	b;
	char			raw[RAW];
	int			i;

	for (i = 1; i < F11_LINES; i++) {
		line(i, raw, sizeof(raw));
		if (strstr(raw, s) != NULL)
			return (true);
	}
	/* A popup up: its box's lines too. */
	if (popup(&b))
		for (i = 0; i < b.n; i++)
			if (strstr(b.line[i], s) != NULL)
				return (true);
	return (false);
}

int
main(void)
{
	char		why[512], raw[RAW];
	bool		ok;
	enum f11_do	d;
	int		i;

	/* So the clock's words are the same on every box. */
	(void)setenv("TZ", "UTC", 1);
	tzset();
	tally_plan(28);

	/* width, words, rows: every state drawn. */
	why[0] = '\0';
	world(true, 40, true, 0);
	ok = screen("on, 40 points, a place", why, sizeof(why));
	world(false, 40, true, 0);
	ok = ok && screen("off, 40 kept", why, sizeof(why));
	world(true, 0, false, 2);
	ok = ok && screen("on, none yet, no place", why, sizeof(why));
	world(false, 0, false, 0);
	ok = ok && screen("off, none", why, sizeof(why));
	world(true, 40, true, 0);
	f.st.room = POINTS_ROOM_LOW;
	f.st.place.flags = HELPER_PLACE_F_NOREFLINK;
	f.st.last = POINTS_NOREFLINK + 1;
	ok = ok && screen("low, no shared blocks", why, sizeof(why));
	line(F11_FIELD, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Points          not possible on this disk") ==
	    0;
	f.st.last = POINTS_TAKEN + 1;
	line(F11_FIELD, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Points          paused under 5% free") == 0;
	f.st.room = POINTS_ROOM_FULL;
	ok = ok && screen("full", why, sizeof(why));
	line(F11_FIELD + 4, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Home size       18.0 GiB") == 0;
	line(F11_FIELD, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Points          all deleted under 1% free") ==
	    0;
	f.st.vm = 1;
	line(F11_FIELD + 4, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Disk size       18.0 GiB") == 0;
	world(false, 0, false, 0);
	line(F11_FIELD + 2, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Last point      none") == 0;
	world(false, 40, true, 0);
	(void)press(XKB_KEY_o);
	ok = ok && screen("asking on", why, sizeof(why));
	world(true, 40, true, 0);
	(void)press(XKB_KEY_o);
	ok = ok && screen("asking off", why, sizeof(why));
	world(true, 40, true, 0);
	(void)press(XKB_KEY_d);
	ok = ok && screen("asking delete", why, sizeof(why));
	world(true, 3, false, 2);
	(void)press(XKB_KEY_p);
	ok = ok && screen("the disks", why, sizeof(why));
	(void)press(XKB_KEY_Return);
	(void)type("x");
	ok = ok && screen("the password", why, sizeof(why));
	world(true, 3, false, 0);
	(void)press(XKB_KEY_p);
	ok = ok && screen("no disk", why, sizeof(why));
	world(true, 3, false, 0);
	f.st.make = HELPER_TM_MAKE_REFUSED;
	(void)snprintf(f.st.make_why, sizeof(f.st.make_why), "this is the "
	    "boot disk");
	ok = ok && screen("not made", why, sizeof(why));
	/* A refused make is the disks' answer, never the top's. */
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	f.level = F11_PLACE;
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Not set: this is the boot disk") == 0;
	/* Every place state drawn whole, each its one value. */
	for (i = 0; i < PLACE_CODES; i++) {
		world(true, 40, true, 0);
		f.st.place.code = (uint32_t)i;
		ok = ok && screen("a place's code", why, sizeof(why));
	}
	tally_check(ok, "width, words, rows: every line fits %d columns, no "
	    "name of the code's, the fields and the header on their lines in "
	    "every state%s%s", F11_WIDTH, ok ? "" : ": ", why);

	/* keys: what the keys line names works, what it does not, does not. */
	world(true, 40, true, 0);
	ok = keys_say("Up/Down select") && keys_say("o stop points") &&
	    keys_say("d delete points") && !keys_say("p set backup") &&
	    keys_say("Esc close");
	ok = ok && press(XKB_KEY_Down) == F11_DRAW && f.sel == 1;
	ok = ok && press(XKB_KEY_Delete) == F11_NONE &&
	    press(XKB_KEY_p) == F11_NONE && f.ask == 0 && f.level == F11_TOP;
	world(true, 0, false, 1);
	/* No point: the Disaster recovery row alone, under the cursor. */
	ok = ok && keys_say("o stop points") && !keys_say("d delete") &&
	    keys_say("Enter open") && !keys_say("m mount") &&
	    keys_say("p set backup") && f.sel == F11_SEL_DR &&
	    press(XKB_KEY_d) == F11_NONE && press(XKB_KEY_Down) == F11_DRAW &&
	    f.sel == F11_SEL_DR && press(XKB_KEY_Return) == F11_DRAW &&
	    f.level == F11_DRPAGE && f11_back(&f) && f.level == F11_TOP;
	world(false, 0, false, 0);
	ok = ok && keys_say("o start points");
	tally_check(ok, "keys: the keys line names only what works; Delete "
	    "and p on the points do nothing, d with no point nothing, Enter "
	    "the Disaster recovery row's page");

	/*
	 * cursor: o asks and names it; off and d (with the count) ask the
	 * password, Enter with it does it, with none keeps them; on: y.
	 */
	world(true, 40, true, 0);
	ok = press(XKB_KEY_o) == F11_DRAW && f.ask == HELPER_TM_OFF &&
	    any_line("Stop hourly points?") && any_line("Password: _") &&
	    any_line("Backup: stops") &&
	    any_line("Old points: deleted as they age") &&
	    !any_line("No new points") && !any_line("stay") &&
	    keys_say("Enter stop points    Esc cancel");
	ok = ok && press(XKB_KEY_Return) == F11_DRAW && f.ask == 0 &&
	    !any_line("Stop hourly points?");
	(void)press(XKB_KEY_o);
	ok = ok && type("n") == F11_DRAW && any_line("Password: *_") &&
	    press(XKB_KEY_Return) == F11_SET && f.ask == 0 &&
	    strcmp(f.pw.pass, "n") == 0;
	f11_answer(&f, HELPER_TM_OFF, 0, "");
	ok = ok && f.pw.len == 0 && f.pw.pass[0] == '\0';
	ok = ok && press(XKB_KEY_d) == F11_DRAW && f.ask == F11_ASK_DELETE &&
	    any_line("Delete points?") &&
	    any_line("All points: 40, with password") &&
	    any_line("Old points: ") && !any_line("CAUTION") &&
	    !any_line("backup place stay") &&
	    keys_say("o old points") && press(XKB_KEY_a) == F11_DRAW &&
	    f.ask == HELPER_TM_DELETE &&
	    f.count == 40 && any_line("Delete all 40 points?") &&
	    !any_line("CAUTION") && !any_line("stay") &&
	    keys_say("Enter delete");
	ok = ok && press(XKB_KEY_y) == F11_NONE && f.ask == HELPER_TM_DELETE;
	(void)type("p");
	(void)type("w");
	ok = ok && press(XKB_KEY_Return) == F11_SET && f.ask == 0 &&
	    strcmp(f.pw.pass, "pw") == 0;
	f11_answer(&f, HELPER_TM_DELETE, 0, "");
	ok = ok && f.ask == 0 && f.pw.len == 0 &&
	    any_line("The 40 points are being deleted");
	world(false, 0, false, 0);
	ok = ok && press(XKB_KEY_o) == F11_DRAW && f.ask == HELPER_TM_ON &&
	    any_line("Start hourly points?") &&
	    any_line("Saves: home, to this disk") &&
	    any_line("Space: up to 31.0 GiB") &&
	    any_line("Free space: down 1.0 GiB in 2 h") &&
	    any_line("CAUTION: below 1% free disk, all points are deleted") &&
	    !any_line("Every hour") && !any_line("Keep 1%") &&
	    keys_say("y start points");
	tally_check(ok, "cursor: o asks in a box; off and d ask the password, "
	    "d with the count, Enter with one does it, with none keeps them, "
	    "the answer wipes it and names the count; on: y");

	/* back: Esc a level at a time. */
	world(true, 3, false, 2);
	(void)press(XKB_KEY_o);
	ok = f11_back(&f) && f.ask == 0;
	(void)press(XKB_KEY_p);
	ok = ok && f.level == F11_PLACE && keys_say("Esc back");
	line(1, raw, sizeof(raw));
	ok = ok && strstr(raw, "> set backup place") != NULL;
	(void)press(XKB_KEY_Return);
	ok = ok && f.ask == HELPER_TM_PLACE && f11_back(&f) && f.ask == 0 &&
	    f.level == F11_PLACE;
	ok = ok && f11_back(&f) && f.level == F11_TOP && !f11_back(&f);
	tally_check(ok, "back: Esc leaves a question, then the disks, and only "
	    "on the top level closes");

	/* gate: a refused keyboard asks nothing, acts on nothing. */
	world(true, 40, true, 0);
	allow = false;
	ok = press(XKB_KEY_o) == F11_DRAW && f.ask == 0;
	allow = true;
	(void)press(XKB_KEY_d);
	allow = false;
	ok = ok && press(XKB_KEY_y) == F11_DRAW && f.ask == 0;
	allow = true;
	tally_check(ok, "gate: a refused keyboard's o asks nothing, its y "
	    "deletes nothing");

	/* place: each state one value, in the user's words. */
	world(true, 40, true, 0);
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = strcmp(raw, "  Backup          USB disk") == 0;
	line(F11_FIELD + 6, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup state    ok") == 0;
	line(F11_FIELD + 7, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Last backup     Wed 28 Oct 10:00") == 0;
	line(F11_FIELD_END, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup free     120.0 GiB") == 0;
	f.st.place.state = HELPER_PLACE_ABSENT;
	line(F11_FIELD_END, raw, sizeof(raw));
	ok = ok && raw[0] == '\0' &&
	    strcmp(panel_place_state(&f.st.place), "not tried yet") == 0;
	f.st.place.state = HELPER_PLACE_RUNNING;
	ok = ok && strcmp(panel_place_state(&f.st.place), "backing up") == 0;
	f.st.place.state = HELPER_PLACE_DONE;
	f.st.place.code = PLACE_ABSENT;
	ok = ok && strcmp(panel_place_state(&f.st.place), "not plugged in") ==
	    0;
	f.st.place.kind = KEYS_PLACE_NFS;
	ok = ok && strcmp(panel_place_state(&f.st.place), "not reachable") ==
	    0 && strcmp(panel_place_kind(&f.st.place), "NFS share") == 0;
	f.st.place.code = PLACE_FULL;
	f.st.place.flags = HELPER_PLACE_F_OLDHDR;
	ok = ok && strcmp(panel_place_state(&f.st.place), "full") == 0;
	f.st.place.code = PLACE_COPIED;
	ok = ok && strcmp(panel_place_state(&f.st.place), "old password") == 0;
	f.st.place.flags = HELPER_PLACE_F_NONET;
	ok = ok && strcmp(panel_place_state(&f.st.place), "no network") == 0;
	f.st.place.flags = HELPER_PLACE_F_LATE;
	ok = ok && strcmp(panel_place_state(&f.st.place), "timing out") == 0;
	f.st.place.flags = HELPER_PLACE_F_NOREFLINK;
	ok = ok && strcmp(panel_place_state(&f.st.place),
	    "daily full backups") == 0;
	f.st.place.flags = 0;
	f.st.place.code = PLACE_DAMAGED;
	ok = ok && strcmp(panel_place_state(&f.st.place), "damaged") == 0;
	f.st.place.code = PLACE_FAILED;
	ok = ok && strcmp(panel_place_state(&f.st.place), "failed") == 0;
	f.st.place.kind = 9;
	ok = ok && strcmp(panel_place_kind(&f.st.place), "unknown") == 0;
	world(true, 40, false, 0);
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup          not enabled") == 0 &&
	    strcmp(panel_place_state(&f.st.place), "") == 0;
	for (i = F11_FIELD + 6; i <= F11_FIELD_END; i++) {
		line(i, raw, sizeof(raw));
		ok = ok && raw[0] == '\0';
	}
	/* The address: the place as it was set up. */
	world(true, 40, true, 0);
	(void)snprintf(f.st.place.addr, sizeof(f.st.place.addr),
	    "usb:6e1c2a4b-8f0d-4a51-9c3e-2b7d1f0a9e44/backups/marco");
	(void)snprintf(f.st.place.dev, sizeof(f.st.place.dev), "sdb");
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup          USB disk "
	    "6e1c2a4b-8f0d-4a51-9c3e-2b7d1f0a9e44 sdb") == 0 &&
	    screen("a disk's address", why, sizeof(why));
	f.st.place.dev[0] = '\0';
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup          USB disk "
	    "6e1c2a4b-8f0d-4a51-9c3e-2b7d1f0a9e44") == 0;
	f.st.place.kind = KEYS_PLACE_NFS;
	(void)snprintf(f.st.place.addr, sizeof(f.st.place.addr),
	    "nfs:192.168.1.10:/srv/backup/user");
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup          "
	    "nfs://192.168.1.10/srv/backup/user") == 0 &&
	    screen("an NFS address", why, sizeof(why));
	f.st.place.kind = KEYS_PLACE_SMB;
	(void)snprintf(f.st.place.addr, sizeof(f.st.place.addr),
	    "smb://192.168.1.10/backup/user");
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup          "
	    "smb://192.168.1.10/backup/user") == 0;
	/* Too long for the line: cut at the body's edge, said so. */
	memset(f.st.place.addr + 6, 'x', sizeof(f.st.place.addr) - 7);
	f.st.place.addr[sizeof(f.st.place.addr) - 1] = '\0';
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && screen("a long address", why, sizeof(why)) &&
	    strlen(raw) == F11_WIDTH &&
	    strncmp(raw + PANEL_STATUS_COL, "smb://xxx", 9) == 0 &&
	    strcmp(raw + F11_WIDTH - 3, "...") == 0;
	/* An address of no shape known, or none: the kind. */
	f.st.place.kind = KEYS_PLACE_USB;
	(void)snprintf(f.st.place.addr, sizeof(f.st.place.addr), "usb:/x");
	line(F11_FIELD + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Backup          USB disk") == 0;
	tally_check(ok, "place: Backup its address (a disk's UUID and device, "
	    "nfs://, smb://) or not enabled; its state one value, the "
	    "most pressing first; Last backup, Backup free with one%s%s",
	    ok ? "" : ": ", why);

	/* answer: the line's words when nothing was answered, and a make's. */
	world(true, 40, true, 0);
	f.st.last = POINTS_FAILED + 1;
	line(F11_ANSWER, raw, sizeof(raw));
	ok = strcmp(raw, "  The last point failed. The next hour tries "
	    "again.") == 0;
	f.st.open = HELPER_TM_OPEN_RUNNING;
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Mounting the point.") == 0;
	f.st.make = HELPER_TM_MAKE_RUNNING;
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Setting the backup place.") == 0;
	/* A make done: once, as the answer, then the line is the state's. */
	world(true, 3, false, 2);
	(void)press(XKB_KEY_p);
	f.st.place.kind = KEYS_PLACE_USB;
	f.st.place.state = HELPER_PLACE_ABSENT;
	f.st.make = HELPER_TM_MAKE_DONE;
	(void)snprintf(f.st.make_why, sizeof(f.st.make_why), "Made.");
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && f.level == F11_TOP && strcmp(raw, "  Made.") == 0;
	(void)press(XKB_KEY_Down);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	tally_check(ok, "answer: a failed point, a mount, a make under way; a "
	    "make's end said once, gone at the next key");

	/* list: position, scroll, Home and End. */
	world(true, 40, true, 0);
	line(F11_HEADER, raw, sizeof(raw));
	ok = strstr(raw, "1-13 of 40") != NULL;
	ok = ok && press(XKB_KEY_End) == F11_DRAW && f.sel == 39 &&
	    f.top == 40 - F11_ROWS;
	line(F11_HEADER, raw, sizeof(raw));
	ok = ok && strstr(raw, "28-40 of 40") != NULL;
	ok = ok && f11_sel_line(&f) == F11_LIST + F11_ROWS - 1;
	/* Home: the Disaster recovery row, over the first point. */
	ok = ok && press(XKB_KEY_Home) == F11_DRAW && f.sel == F11_SEL_DR &&
	    f.top == 0 && press(XKB_KEY_Down) == F11_DRAW && f.sel == 0;
	line(F11_LIST, raw, sizeof(raw));
	ok = ok && f11_sel_line(&f) == F11_LIST &&
	    strstr(raw, "Wed 28 Oct 11:00") != NULL &&
	    strstr(raw, "1 h ago") != NULL && strchr(raw, 'Z') == NULL;
	ok = ok && press(XKB_KEY_Next) == F11_DRAW && f.sel == F11_ROWS;
	tally_check(ok, "list: the position at the header's end, End and Home "
	    "move the cursor and the list with it, a row names its hour%s%s",
	    ok ? "" : ": ", ok ? "" : raw);

	/* the empty list says what fills it. */
	world(true, 0, false, 0);
	ok = any_line("No points yet: the first is taken at the next hour.");
	world(false, 0, false, 0);
	ok = ok && any_line("Points are stopped.");
	f.ok = false;
	ok = ok && any_line("Cannot read the points: the monitor did not "
	    "answer.") && keys_say("Esc close");
	tally_check(ok, "empty: an empty list and a silent monitor each say "
	    "what to do next");

	/* pass: one * a character, Backspace, Enter makes it. */
	world(true, 3, false, 2);
	(void)press(XKB_KEY_p);
	(void)press(XKB_KEY_Down);
	(void)press(XKB_KEY_Return);
	ok = f.ask == HELPER_TM_PLACE && f.dev == 0x811 &&
	    any_line("Set sdc1 as the backup place?") &&
	    !any_line("Nothing on it");
	(void)type("p");
	(void)type("\xc3\xa9");
	(void)type("w");
	ok = ok && any_line("Password: ***_") && f.pw.len == 4;
	(void)f11_press(&f, XKB_KEY_BackSpace, NULL, 0, gate, NULL);
	ok = ok && any_line("Password: **_") && f.pw.len == 3;
	d = press(XKB_KEY_Return);
	ok = ok && d == F11_MAKE && strcmp(f.pw.pass, "p\xc3\xa9") == 0;
	f11_answer(&f, HELPER_TM_PLACE, 1, "the password is wrong");
	ok = ok && f.pw.len == 0 && f.pw.pass[0] == '\0' &&
	    any_line("Refused: the password is wrong");
	tally_check(ok, "pass: the box shows a * for each character, Backspace "
	    "takes one, Enter makes the place, the answer wipes it");

	/* The place made: the disks are done, back to the points. */
	world(true, 3, false, 2);
	(void)press(XKB_KEY_p);
	f.st.place.kind = KEYS_PLACE_USB;
	f.st.place.state = HELPER_PLACE_DONE;
	f11_sampled(&f);
	tally_check(f.level == F11_TOP && !keys_say("p set backup"), "made: once "
	    "the place is there, F11 is back on the points and p is gone");

	/* point: m mounts, u unmounts, as many as asked; the rows say so. */
	world(true, 40, true, 0);
	ok = keys_say("Enter open") && keys_say("m mount") &&
	    !keys_say("u unmount") && press(XKB_KEY_u) == F11_NONE;
	ok = ok && press(XKB_KEY_Down) == F11_DRAW &&
	    press(XKB_KEY_m) == F11_MOUNT && f.mount == HELPER_TM_OPEN &&
	    f.hour == (time_t)f.st.hours[1] && f.ask == 0 &&
	    keys_say("Enter open") && f.level == F11_TOP;
	/* Asked, not answered: no second m or u meanwhile. */
	ok = ok && !keys_say("m mount") && press(XKB_KEY_m) == F11_NONE;
	f11_answer(&f, HELPER_TM_OPEN, 0, "");
	f.st.open = HELPER_TM_OPEN_RUNNING;
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Mounting the point.") == 0 &&
	    !keys_say("m mount") && !keys_say("u unmount") &&
	    press(XKB_KEY_m) == F11_NONE;
	f.st.open = HELPER_TM_OPEN_DONE;
	f.st.mounted[1] = 1;
	(void)snprintf(f.st.open_why, sizeof(f.st.open_why), "Mounted at "
	    "/points/20261028T10Z");
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Mounted at /points/20261028T10Z") == 0;
	line(F11_LIST + 1, raw, sizeof(raw));
	ok = ok && strstr(raw, "mounted") != NULL;
	line(F11_LIST, raw, sizeof(raw));
	ok = ok && strstr(raw, "mounted") == NULL;
	ok = ok && keys_say("u unmount") && !keys_say("m mount") &&
	    press(XKB_KEY_m) == F11_NONE;
	/* A point mounted: d's a says not now, u first; o still works. */
	ok = ok && keys_say("d delete points") && press(XKB_KEY_d) == F11_DRAW &&
	    any_line("All points: unmount first") &&
	    !keys_say("a all points") && press(XKB_KEY_a) == F11_DRAW &&
	    f.ask == 0;
	/* No limit: every point mounted, every row says so. */
	for (i = 0; i < 40; i++)
		f.st.mounted[i] = 1;
	for (i = 0; i < F11_ROWS; i++) {
		line(F11_LIST + i, raw, sizeof(raw));
		ok = ok && strstr(raw, "mounted") != NULL;
	}
	ok = ok && screen("every point mounted", why, sizeof(why));
	for (i = 0; i < 40; i++)
		f.st.mounted[i] = i == 1;
	ok = ok && press(XKB_KEY_u) == F11_MOUNT &&
	    f.mount == HELPER_TM_CLOSE && f.hour == (time_t)f.st.hours[1];
	f11_answer(&f, HELPER_TM_CLOSE, 0, "");
	f.st.open = HELPER_TM_OPEN_RUNNING;
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Unmounting the point.") == 0;
	/* Another answer meanwhile leaves the unmount's end to come. */
	f11_answer(&f, HELPER_TM_OFF, 1, "busy");
	ok = ok && f.mounting == HELPER_TM_CLOSE;
	/* Refused: the answer once, gone at the next key. */
	f.st.open = HELPER_TM_OPEN_REFUSED;
	(void)snprintf(f.st.open_why, sizeof(f.st.open_why), "that point is "
	    "not mounted");
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Not unmounted: that point is not mounted") ==
	    0 && screen("an unmount refused", why, sizeof(why));
	(void)press(XKB_KEY_Down);
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	/* A VM's disk is never mounted in dom0; nor by a refused keyboard. */
	world(true, 40, true, 0);
	f.st.vm = 1;
	ok = ok && !keys_say("m mount") && press(XKB_KEY_m) == F11_NONE &&
	    keys_say("Enter open") && press(XKB_KEY_Return) == F11_DRAW &&
	    any_line("  Holds           VM disk") &&
	    any_line("  Mounted         not possible for VM disk");
	world(true, 40, true, 0);
	allow = false;
	ok = ok && press(XKB_KEY_m) == F11_DRAW && f.mount == 0;
	allow = true;
	/* F11 opened again: nothing of a mount before it. */
	f.mount = f.mounting = HELPER_TM_OPEN;
	f11_reset(&f);
	ok = ok && f.mount == 0 && f.mounting == 0;
	tally_check(ok, "point: m mounts the point under the cursor, no "
	    "question, u unmounts it, each named only where it works; any "
	    "number mounted, each row says so; the end the answer once; a "
	    "VM's disk and a refused keyboard mount nothing%s%s",
	    ok ? "" : ": ", why);

	/* now: n and c, their ends. */
	world(true, 40, true, 0);
	ok = keys_say("n take point") && keys_say("d delete points") &&
	    press(XKB_KEY_n) == F11_NOW && f.now == HELPER_TM_TAKE &&
	    !keys_say("n take point") && !keys_say("d delete points") &&
	    !keys_say("m mount") && old() == F11_NONE;
	f11_answer(&f, HELPER_TM_TAKE, 0, "");
	f.st.now = HELPER_TM_MAKE_RUNNING;
	f.st.now_mode = HELPER_TM_TAKE;
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Taking a point.") == 0 &&
	    !keys_say("n take point");
	f.st.now = HELPER_TM_MAKE_DONE;
	f.st.now_code = POINTS_TAKEN + 1;
	f.st.now_time = NOW + 37 * 60;
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Point taken 12:37") == 0 &&
	    keys_say("n take point") && screen("a point taken", why,
	    sizeof(why));
	(void)press(XKB_KEY_Down);
	f11_sampled(&f);
	line(F11_ANSWER, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	ok = ok && press(XKB_KEY_n) == F11_NOW;
	f11_answer(&f, HELPER_TM_TAKE, 0, "");
	f.st.now_code = POINTS_UNCHANGED + 1;
	f.st.now_time = NOW - 3600;
	f11_sampled(&f);
	ok = ok && any_line("No change since 11:00");
	/* d, o: the count, one, or none; refused, the monitor's why. */
	ok = ok && old() == F11_NOW &&
	    f.now == HELPER_TM_CONSOLIDATE;
	f11_answer(&f, HELPER_TM_CONSOLIDATE, 0, "");
	f.st.now_mode = HELPER_TM_CONSOLIDATE;
	f.st.now_code = POINTS_THINNED + 1;
	f.st.now_count = 12;
	f11_sampled(&f);
	ok = ok && any_line("12 points deleted");
	ok = ok && old() == F11_NOW;
	f11_answer(&f, HELPER_TM_CONSOLIDATE, 0, "");
	f.st.now_count = 1;
	f11_sampled(&f);
	ok = ok && any_line("1 point deleted");
	ok = ok && old() == F11_NOW;
	f11_answer(&f, HELPER_TM_CONSOLIDATE, 0, "");
	f.st.now_count = 0;
	f11_sampled(&f);
	ok = ok && any_line("Nothing to delete");
	/* Its child killed or failed: said so, no count. */
	ok = ok && old() == F11_NOW;
	f11_answer(&f, HELPER_TM_CONSOLIDATE, 0, "");
	f.st.now_count = 12;
	f.st.now_code = POINTS_FAILED + 1;
	f11_sampled(&f);
	ok = ok && any_line("The thinning failed") &&
	    !any_line("12 points deleted");
	f.st.now_code = 0;
	/* n's ends that took no point. */
	f.st.now_mode = HELPER_TM_TAKE;
	ok = ok && press(XKB_KEY_n) == F11_NOW;
	f11_answer(&f, HELPER_TM_TAKE, 0, "");
	f.st.now_code = POINTS_FAILED + 1;
	f11_sampled(&f);
	ok = ok && any_line("The point failed");
	ok = ok && press(XKB_KEY_n) == F11_NOW;
	f11_answer(&f, HELPER_TM_TAKE, 0, "");
	f.st.now_code = POINTS_NOREFLINK + 1;
	f11_sampled(&f);
	ok = ok && any_line("Points are not possible on this disk");
	/* Busy: no s to the share meanwhile, its end not lost. */
	f.st.share_there = 1;
	ok = ok && press(XKB_KEY_n) == F11_NOW &&
	    !keys_say("s show share") &&
	    press(XKB_KEY_s) == F11_NONE && !f.share;
	f11_answer(&f, HELPER_TM_TAKE, 0, "");
	f11_sampled(&f);
	f.st.now_mode = HELPER_TM_CONSOLIDATE;
	ok = ok && old() == F11_NOW;
	f11_answer(&f, HELPER_TM_CONSOLIDATE, 1, "the clock is not trusted: "
	    "nothing deleted");
	ok = ok && any_line("Refused: the clock is not trusted: nothing "
	    "deleted") && f.nowing == 0 && keys_say("d delete points");
	/* Not named, nothing: points off, no points, the share, details. */
	world(false, 40, true, 0);
	ok = ok && !keys_say("n take") && press(XKB_KEY_n) == F11_NONE &&
	    keys_say("d delete points");
	world(true, 0, true, 0);
	ok = ok && keys_say("n take point") && !keys_say("d delete points") &&
	    old() == F11_NONE;
	world(true, 40, true, 0);
	f.st.last = POINTS_NOREFLINK + 1;
	ok = ok && !keys_say("n take") && press(XKB_KEY_n) == F11_NONE;
	world(true, 40, true, 0);
	(void)press(XKB_KEY_Return);
	ok = ok && !keys_say("n take") && press(XKB_KEY_n) == F11_NONE &&
	    old() == F11_NONE;
	world(true, 40, true, 0);
	f.st.share_there = 1;
	(void)press(XKB_KEY_s);
	f.ok = true;
	f11_sampled(&f);
	ok = ok && !keys_say("n take") && !keys_say("d delete points") &&
	    press(XKB_KEY_n) == F11_NONE && old() == F11_NONE;
	world(true, 40, true, 0);
	allow = false;
	ok = ok && press(XKB_KEY_n) == F11_DRAW && f.now == 0;
	allow = true;
	tally_check(ok, "now: n takes a point and d, o deletes the old ones, no "
	    "password, named only where they work; their ends said once: "
	    "the time, no change since, the count or nothing; a refusal "
	    "its why%s%s", ok ? "" : ": ", why);

	/* dr: the row, its time or N/A; its page. */
	world(true, 40, true, 0);
	line(F11_DR, raw, sizeof(raw));
	ok = strcmp(raw, "> Disaster recovery -") == 0;
	f11_disks(&f, &f.ds, false);
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strcmp(raw, "> Disaster recovery not read") == 0;
	f.ds_bad = false;
	f.ds_ok = true;
	f.ds.n = 3;
	f.ds.nimg = 4;
	(void)snprintf(f.ds.s[0].name, sizeof(f.ds.s[0].name), "marco");
	f.ds.s[0].kind = HELPER_DISK_CONTAINER;
	f.ds.s[0].nimg = 2;
	f.ds.s[0].place.kind = KEYS_PLACE_USB;
	f.ds.s[0].place.state = HELPER_PLACE_DONE;
	(void)snprintf(f.ds.s[0].img[0].last, 16, "20261028T10Z");
	(void)snprintf(f.ds.s[0].img[1].last, 16, "20261028T11Z");
	(void)snprintf(f.ds.s[1].name, sizeof(f.ds.s[1].name), "build");
	f.ds.s[1].kind = HELPER_DISK_VM;
	f.ds.s[1].nimg = 1;
	f.ds.s[1].stopped = 1;
	f.ds.s[1].place.kind = KEYS_PLACE_NFS;
	f.ds.s[1].place.state = HELPER_PLACE_ABSENT;
	(void)snprintf(f.ds.s[1].img[0].last, 16, "20261027T22Z");
	(void)snprintf(f.ds.s[2].name, sizeof(f.ds.s[2].name), "web");
	f.ds.s[2].kind = HELPER_DISK_DAEMON;
	/* The phrase never shown: N/A. */
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strcmp(raw, "> Disaster recovery N/A") == 0;
	f.ds.phrase = NOW - 30 * 86400;
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strcmp(raw, "> Disaster recovery Tue 27 Oct 22:00") == 0;
	/* The share, never copied: N/A; copied, counted. */
	f.ds.share = 1;
	f.ds.share_place.kind = KEYS_PLACE_USB;
	f.ds.share_place.state = HELPER_PLACE_ABSENT;
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strstr(raw, "N/A") != NULL;
	(void)snprintf(f.ds.share_place.last, 16, "20261027T20Z");
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strcmp(raw, "> Disaster recovery Tue 27 Oct 20:00") == 0;
	/* Home: the row under the cursor; Enter its page. */
	ok = ok && press(XKB_KEY_Home) == F11_DRAW &&
	    f11_sel_line(&f) == F11_DR &&
	    keys_say("Enter open") &&
	    press(XKB_KEY_Return) == F11_DRAW && f.level == F11_DRPAGE &&
	    screen("disaster recovery", why, sizeof(why)) &&
	    keys_say("Esc back") && !keys_say("n take") &&
	    press(XKB_KEY_n) == F11_NONE && press(XKB_KEY_o) == F11_NONE;
	line(1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session marco > disaster recovery") == 0;
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strncmp(raw, "  Session     Image   Backup place   "
	    "Last backup        State", 61) == 0;
	line(F11_DR + 1, raw, sizeof(raw));
	ok = ok && f11_sel_line(&f) == F11_DR + 1 &&
	    strcmp(raw, "  marco       root    USB disk       "
	    "Wed 28 Oct 10:00   ok") == 0;
	line(F11_DR + 2, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  marco       home    USB disk       "
	    "Wed 28 Oct 11:00   ok") == 0;
	line(F11_DR + 3, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  build       disk    NFS share      "
	    "Tue 27 Oct 22:00   stopped") == 0;
	line(F11_DR + 4, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  share       share   USB disk       "
	    "Tue 27 Oct 20:00   not tried yet") == 0;
	line(F11_DR + 5, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  phrase      -       -              "
	    "Mon 28 Sep 12:00   shown") == 0;
	line(F11_DR + 6, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	/* An image with no place: said so, the row N/A. */
	f.ds.s[1].place.kind = 0;
	f.ds.s[1].img[0].last[0] = '\0';
	line(F11_DR + 3, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  build       disk    -              -    "
	    "              not enabled") == 0;
	/* The page is DISK_STATUS's: the points' state lost, it stays. */
	f.ok = false;
	line(F11_DR + 1, raw, sizeof(raw));
	ok = ok && strstr(raw, "marco") != NULL && keys_say("Esc back") &&
	    press(XKB_KEY_Down) == F11_DRAW && f.sel == 1;
	f11_sampled(&f);
	ok = ok && f.sel == 1;
	f.ok = true;
	/* DISK_STATUS not answered: said, no rows. */
	f11_disks(&f, &f.ds, false);
	line(F11_DR + 1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Cannot read the sessions: the monitor did "
	    "not answer.") == 0;
	f.ds_ok = true;
	f.ds_bad = false;
	ok = ok && f11_back(&f) && f.level == F11_TOP && f.sel == F11_SEL_DR;
	line(F11_DR, raw, sizeof(raw));
	ok = ok && strstr(raw, "N/A") != NULL;
	/* Many sessions: the page scrolls, every row reached. */
	f.ds.n = HELPER_DISK_SESSIONS;
	f.ds.nimg = 0;
	for (i = 0; i < HELPER_DISK_SESSIONS; i++) {
		(void)snprintf(f.ds.s[i].name, sizeof(f.ds.s[i].name),
		    "s%02d", i);
		f.ds.s[i].kind = HELPER_DISK_CONTAINER;
		f.ds.s[i].nimg = 2;
		f.ds.nimg += 2;
	}
	(void)press(XKB_KEY_Return);
	ok = ok && press(XKB_KEY_Next) == F11_DRAW && f.sel == F11_DR_ROWS &&
	    press(XKB_KEY_Prior) == F11_DRAW && f.sel == 0 &&
	    press(XKB_KEY_End) == F11_DRAW &&
	    f.sel == 2 * HELPER_DISK_SESSIONS + (int)f.ds.share &&
	    (line(F11_LINES - 1, raw, sizeof(raw)), strstr(raw, "phrase") !=
	    NULL && f11_sel_line(&f) == F11_LINES - 1) &&
	    screen("dr scrolled", why, sizeof(why));
	/* Fewer rows come: the cursor kept on the last. */
	{
		struct helper_disk_status	*few;

		if ((few = calloc(1, sizeof(*few))) != NULL) {
			few->n = 1;
			few->nimg = 1;
			few->s[0].kind = HELPER_DISK_VM;
			few->s[0].nimg = 1;
			f11_disks(&f, few, true);
			free(few);
		}
		ok = ok && few != NULL && f.sel == 1 && f.top == 0;
	}
	/* A container with a root alone: its row the root's. */
	f11_back(&f);
	f.ds.n = 1;
	f.ds.nimg = 1;
	(void)snprintf(f.ds.s[0].name, sizeof(f.ds.s[0].name), "s00");
	f.ds.s[0].kind = HELPER_DISK_CONTAINER;
	f.ds.s[0].nimg = 1;
	(void)press(XKB_KEY_Return);
	line(F11_DR + 1, raw, sizeof(raw));
	ok = ok && strncmp(raw, "  s00         root", 18) == 0 &&
	    f11_sel_line(&f) == F11_DR + 1;
	/* The points not read: the cursor stays where it was. */
	world(true, 40, true, 0);
	(void)press(XKB_KEY_Down);
	f.ok = false;
	f11_sampled(&f);
	ok = ok && f.sel == 1;
	f.ok = true;
	/* The share's view has no row; its state awaited, said so. */
	f.share = true;
	line(F11_DR, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	f.ok = false;
	f.reading = true;
	f11_disks(&f, &f.ds, true);
	ok = ok && any_line("Reading the points.");
	tally_check(ok, "dr: the row says - until read, N/A with no phrase or "
	    "an image or the share with no copy, else the oldest copy's "
	    "time; its page an image a row, stopped ones too, the share, the "
	    "phrase; it scrolls; Esc back to the row%s%s", ok ? "" : ": ",
	    ok ? why : raw);

	/* details: Enter, Taken, Holds, Size, Mounted; m and u; it follows. */
	world(true, 40, true, 0);
	f.st.bytes[2] = (18ULL << 30) + (103ULL << 20);
	(void)press(XKB_KEY_Down);
	(void)press(XKB_KEY_Down);
	ok = press(XKB_KEY_Return) == F11_DRAW && f.level == F11_POINT &&
	    f.hour == (time_t)f.st.hours[2] && screen("details", why,
	    sizeof(why));
	line(1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session marco > Wed 28 Oct 09:00") == 0;
	line(F11_FIELD, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Taken           Wed 28 Oct 09:00") == 0;
	line(F11_FIELD + 1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Holds           home") == 0;
	line(F11_FIELD + 2, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Size            18.1 GiB") == 0;
	line(F11_FIELD + 3, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Mounted         no") == 0;
	line(F11_LIST, raw, sizeof(raw));
	ok = ok && raw[0] == '\0' && keys_say("m mount") &&
	    keys_say("Esc back") && !keys_say("Up/Down") &&
	    !keys_say("d delete") && press(XKB_KEY_d) == F11_NONE &&
	    press(XKB_KEY_Return) == F11_NONE;
	ok = ok && press(XKB_KEY_m) == F11_MOUNT &&
	    f.hour == (time_t)f.st.hours[2];
	f11_answer(&f, HELPER_TM_OPEN, 0, "");
	f.st.open = HELPER_TM_OPEN_DONE;
	f.st.mounted[2] = 1;
	f11_sampled(&f);
	line(F11_FIELD + 3, raw, sizeof(raw));
	ok = ok && strcmp(raw, "  Mounted         /points/20261028T09Z") == 0 &&
	    keys_say("u unmount");
	/* A newer point comes: the details stay on theirs. */
	memmove(&f.st.hours[1], &f.st.hours[0], 39 * sizeof(f.st.hours[0]));
	memmove(&f.st.bytes[1], &f.st.bytes[0], 39 * sizeof(f.st.bytes[0]));
	memmove(&f.st.mounted[1], &f.st.mounted[0], 39);
	f.st.hours[0] = NOW;
	f.st.mounted[0] = 0;
	f11_sampled(&f);
	line(F11_FIELD, raw, sizeof(raw));
	ok = ok && f.level == F11_POINT &&
	    strcmp(raw, "  Taken           Wed 28 Oct 09:00") == 0 &&
	    keys_say("u unmount");
	/* Thinned: back to the list, said. */
	f.st.hours[3] = f.st.hours[4];
	f11_sampled(&f);
	ok = ok && f.level == F11_TOP && any_line("That point is gone.");
	/* Esc: the list on that point, wherever it went meanwhile. */
	world(true, 40, true, 0);
	for (i = 0; i < 5; i++)
		(void)press(XKB_KEY_Down);
	(void)press(XKB_KEY_Return);
	memmove(&f.st.hours[1], &f.st.hours[0], 39 * sizeof(f.st.hours[0]));
	f.st.hours[0] = NOW;
	f11_sampled(&f);
	ok = ok && f.level == F11_POINT && f11_back(&f) && f.sel == 6;
	/* Esc: back to the list, then F11 closes. */
	ok = ok && press(XKB_KEY_Return) == F11_DRAW && f.level == F11_POINT &&
	    f11_back(&f) && f.level == F11_TOP && !f11_back(&f);
	/* The share's point: its path beneath /points/share. */
	world(true, 3, false, 0);
	f.st.share_there = 1;
	(void)press(XKB_KEY_s);
	f.ok = true;
	f11_sampled(&f);
	f.st.mounted[0] = 1;
	ok = ok && press(XKB_KEY_Return) == F11_DRAW &&
	    any_line("  Holds           share") &&
	    any_line("  Mounted         /points/share/20261028T11Z");
	line(1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session marco > share > Wed 28 Oct 11:00") == 0;
	tally_check(ok, "details: Enter shows a point's Taken, Holds, Size "
	    "and Mounted, nothing asked; m and u there; it follows its point "
	    "as newer ones come; a point gone is said, back to the list; Esc "
	    "back%s%s", ok ? "" : ": ", why);

	/*
	 * help: the keys line starts Esc close and has h help; what does not
	 * fit is past its width, for Right; h's page, the F screens' (made
	 * from F11's key table), names what each key does and F11's notes.
	 */
	world(true, 40, false, 0);
	f.st.share_there = 1;
	f.st.mounted[3] = 1;
	(void)press(XKB_KEY_Down);
	line(0, raw, sizeof(raw));
	ok = strlen(raw) <= F11_WIDTH && strncmp(raw, "Esc close", 9) == 0 &&
	    strlen(raw) > 6 && strcmp(raw + strlen(raw) - 6, "h help") == 0 && keys_say("o stop points") &&
	    keys_say("p set backup") && keys_say("d delete points") &&
	    strstr(raw, "d delete points") == NULL;
	{
		static const char *const says[] = {
		    "open the point or the Disaster",
		    "mount the point read-only",
		    "mount the point and browse", "set a USB disk",
		    "stop hourly points", "show the points of the share",
		    "delete the old points", "take a point now",
		    "A point holds your home as it was" };
		const struct panel_keys	*k;
		char			 r2[RAW];
		size_t			 j;
		int			 st, h, n, seen, b;

		k = f11_keys_now(&f, &st);
		n = panel_help_line(r2, sizeof(r2), k, st, F11_WIDTH, 0);
		for (j = 0; j < sizeof(says) / sizeof(says[0]); j++) {
			for (seen = 0, h = 0; h < n && !seen; h++) {
				(void)panel_help_line(r2, sizeof(r2), k, st,
				    F11_WIDTH, h);
				for (b = 0; banned[b] != NULL; b++)
					if (strstr(r2, banned[b]) != NULL) {
						(void)snprintf(why, sizeof(why),
						    "help says \"%s\": %s",
						    banned[b], r2);
						ok = false;
					}
				seen = strstr(r2, says[j]) != NULL;
			}
			if (!seen)
				(void)snprintf(why, sizeof(why), "help: no "
				    "\"%s\"", says[j]);
			ok = ok && seen;
		}
	}
	/* h is the panel's: F11 takes no h, its level as it was. */
	ok = ok && press(XKB_KEY_h) == F11_NONE && f.level == F11_TOP;
	tally_check(ok, "help: the keys line starts Esc close, has h help, "
	    "the rest past its width; the help page, made from F11's keys, "
	    "says what each does%s%s", ok ? "" : ": ", why);

	/*
	 * popup: keys through the F screens' popup (panel_popup_key) to F11
	 * (f11_pop_answered): d o the old points, d a the password box,
	 * typed and Enter sent with the count, Esc wiping it; on's y, any
	 * other key keeping it off; a refused keyboard acting on nothing.
	 */
	world(true, 40, true, 0);
	ok = press(XKB_KEY_d) == F11_DRAW && f.ask == F11_ASK_DELETE &&
	    pkey(XKB_KEY_o, "o") == F11_NOW && f.now == HELPER_TM_CONSOLIDATE &&
	    f.ask == 0;
	f11_answer(&f, HELPER_TM_CONSOLIDATE, 0, "");
	world(true, 40, true, 0);	/* the delete's end not waited for */
	ok = ok && press(XKB_KEY_d) == F11_DRAW &&
	    pkey(XKB_KEY_a, "a") == F11_DRAW && f.ask == HELPER_TM_DELETE &&
	    pkey(XKB_KEY_NoSymbol, "p") == F11_DRAW &&
	    pkey(XKB_KEY_NoSymbol, "w") == F11_DRAW &&
	    any_line("Password: **_") && pkey(XKB_KEY_Return, NULL) ==
	    F11_SET && f.count == 40 && strcmp(f.pw.pass, "pw") == 0 &&
	    (f11_sent(&f), f.pw.len == 0 && f.pw.pass[0] == '\0');
	f11_answer(&f, HELPER_TM_DELETE, 0, "");
	world(true, 40, true, 0);
	ok = ok && press(XKB_KEY_d) == F11_DRAW &&
	    pkey(XKB_KEY_a, "a") == F11_DRAW &&
	    pkey(XKB_KEY_NoSymbol, "x") == F11_DRAW && f.pw.len == 1 &&
	    pkey(XKB_KEY_Escape, NULL) == F11_DRAW && f.ask == 0 &&
	    f.pw.len == 0 && f.pw.pass[0] == '\0';
	/* No old points: no o to pick, and o deletes nothing. */
	world(true, 3, true, 0);
	for (i = 0; i < 3; i++)	/* within the day, by the clock d counts by */
		f.st.hours[i] = time(NULL) / 3600 * 3600 - (time_t)i * 3600;
	ok = ok && press(XKB_KEY_d) == F11_DRAW && f.ask == F11_ASK_DELETE &&
	    !any_line("Old points") && !keys_say("o old points") &&
	    keys_say("a all points") && press(XKB_KEY_o) == F11_DRAW &&
	    f.now == 0 && f.ask == 0;
	world(true, 40, true, 0);
	/* A key that is no pick: d's question kept nothing, asked again. */
	ok = ok && press(XKB_KEY_d) == F11_DRAW &&
	    pkey(XKB_KEY_x, "x") == F11_DRAW && f.ask == 0;
	world(false, 0, false, 0);
	ok = ok && press(XKB_KEY_o) == F11_DRAW && f.ask == HELPER_TM_ON &&
	    pkey(XKB_KEY_x, "x") == F11_DRAW && f.ask == 0;
	ok = ok && press(XKB_KEY_o) == F11_DRAW &&
	    pkey(XKB_KEY_y, "y") == F11_SET && f.ask == HELPER_TM_ON;
	f11_answer(&f, HELPER_TM_ON, 0, "");
	/* A refused keyboard: d asks nothing, a pick acts on nothing. */
	world(true, 40, true, 0);
	allow = false;
	ok = ok && press(XKB_KEY_d) == F11_DRAW && f.ask == 0;
	allow = true;
	(void)press(XKB_KEY_d);
	allow = false;
	ok = ok && pkey(XKB_KEY_o, "o") == F11_DRAW && f.now == 0;
	allow = true;
	tally_check(ok, "popup: keys through the F screens' popup to F11: d o "
	    "deletes the old points, none without them, d a asks the "
	    "password, Enter sends it with the count and the send wipes it, "
	    "Esc wipes it; on's y, any other key keeps it "
	    "off; a refused keyboard asks and acts on nothing%s%s",
	    ok ? "" : ": ", why);

	/*
	 * browse: b on a point not mounted mounts it, then its top
	 * directory; in and up, a page at a time; Esc back where b was.
	 */
	world(true, 40, true, 0);
	ok = keys_say("b browse") && press(XKB_KEY_b) == F11_MOUNT &&
	    f.mount == HELPER_TM_OPEN && f.hour == (time_t)f.st.hours[0] &&
	    f.browse_hour == f.hour && f.level == F11_TOP;
	/* A state from before the mount was asked: no browse yet, kept. */
	f11_sampled(&f);
	ok = ok && f.level == F11_TOP && f.browse_hour == f.hour;
	f11_answer(&f, HELPER_TM_OPEN, 0, "");
	f.st.open = HELPER_TM_OPEN_RUNNING;
	f11_sampled(&f);
	ok = ok && f.level == F11_TOP && !keys_say("b browse");
	f.st.open = HELPER_TM_OPEN_DONE;
	f.st.mounted[0] = 1;
	f11_sampled(&f);
	ok = ok && f.level == F11_BROWSE && f.path[0] == '\0' &&
	    f11_wants_list(&f) && any_line("Reading the directory.");
	/* Being read: still wanted, asked again the next tick. */
	f11_listed(&f, 1, "");
	ok = ok && f11_wants_list(&f) && f.rows_state == F11_ROWS_NEED;
	memset(&f.rows, 0, sizeof(f.rows));
	f.rows.count = 40;
	f.rows.n = HELPER_TM_ROWS;
	for (i = 0; i < HELPER_TM_ROWS; i++) {
		(void)snprintf(f.rows.row[i].name, sizeof(f.rows.row[i].name),
		    i < 2 ? "dir%d" : "file%02d.txt", i);
		f.rows.row[i].kind = i < 2 ? HELPER_TM_KIND_DIR :
		    HELPER_TM_KIND_FILE;
		f.rows.row[i].size = 4198;
		f.rows.row[i].mtime = NOW - 86400;
	}
	f11_listed(&f, 0, "");
	ok = ok && !f11_wants_list(&f) && screen("browse", why, sizeof(why));
	line(1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session marco > Wed 28 Oct 11:00 > ") == 0;
	line(F11_DR + 1, raw, sizeof(raw));
	ok = ok && raw[0] == '>' && strstr(raw, "dir0 ") != NULL &&
	    strstr(raw, "directory") != NULL;
	line(F11_DR + 3, raw, sizeof(raw));
	ok = ok && strstr(raw, "file02.txt") != NULL &&
	    strstr(raw, "4.0 KiB") != NULL && strstr(raw, "Tue 27 Oct") != NULL;
	ok = ok && keys_say("Enter open") && !keys_say("Backspace") &&
	    !keys_say("o st") && !keys_say("b browse");
	ok = ok && press(XKB_KEY_Return) == F11_DRAW &&
	    strcmp(f.path, "dir0") == 0 && f.sel == 0 && f11_wants_list(&f);
	f11_listed(&f, 0, "");
	line(1, raw, sizeof(raw));
	ok = ok && strstr(raw, "> dir0/") != NULL && keys_say("Backspace up");
	ok = ok && press(XKB_KEY_Return) == F11_DRAW &&
	    strcmp(f.path, "dir0/dir0") == 0;
	f11_listed(&f, 0, "");
	ok = ok && press(XKB_KEY_BackSpace) == F11_DRAW &&
	    strcmp(f.path, "dir0") == 0;
	f11_listed(&f, 0, "");
	ok = ok && press(XKB_KEY_BackSpace) == F11_DRAW && f.path[0] == '\0';
	f11_listed(&f, 0, "");
	/* Past the page: the next one asked for. */
	ok = ok && press(XKB_KEY_End) == F11_DRAW && f.sel == 39 &&
	    f.top == 39 - F11_DR_ROWS + 1 && f11_wants_list(&f);
	f11_listed(&f, 0, "");
	ok = ok && f.rows_off == f.top && press(XKB_KEY_d) == F11_NONE &&
	    press(XKB_KEY_o) == F11_NONE && press(XKB_KEY_m) == F11_NONE;
	/* Back up from the last page: the first asked for again. */
	ok = ok && press(XKB_KEY_Home) == F11_DRAW && f.top == 0 &&
	    f11_wants_list(&f);
	f11_listed(&f, 0, "");
	ok = ok && f.rows_off == 0 && press(XKB_KEY_End) == F11_DRAW;
	f11_listed(&f, -1, "no such directory in the point");
	ok = ok && any_line("Cannot read it: no such directory in the point");
	/* Esc: the list on that point, the point still mounted. */
	ok = ok && f11_back(&f) && f.level == F11_TOP && f.sel == 0 &&
	    f.st.mounted[0] && keys_say("u unmount") && keys_say("b browse");
	/* b on a point mounted: its browse at once, nothing asked. */
	ok = ok && press(XKB_KEY_b) == F11_DRAW && f.level == F11_BROWSE &&
	    f11_wants_list(&f);
	/* Unmounted elsewhere: back where b was, said. */
	f.st.mounted[0] = 0;
	f11_sampled(&f);
	ok = ok && f.level == F11_TOP && !f11_wants_list(&f) &&
	    any_line("That point is no longer mounted.");
	/* From the details: b there, Esc back to them. */
	world(true, 40, true, 0);
	f.st.mounted[2] = 1;
	(void)press(XKB_KEY_Down);
	(void)press(XKB_KEY_Down);
	ok = ok && press(XKB_KEY_Return) == F11_DRAW && f.level == F11_POINT &&
	    keys_say("b browse") && press(XKB_KEY_b) == F11_DRAW &&
	    f.level == F11_BROWSE && f.hour == (time_t)f.st.hours[2] &&
	    f11_back(&f) && f.level == F11_POINT;
	/* The mount refused: no browse, the refusal said. */
	world(true, 40, true, 0);
	ok = ok && press(XKB_KEY_b) == F11_MOUNT;
	f11_answer(&f, HELPER_TM_OPEN, -1, "busy");
	ok = ok && f.browse_hour == 0 && f.level == F11_TOP;
	ok = ok && press(XKB_KEY_b) == F11_MOUNT;
	f11_answer(&f, HELPER_TM_OPEN, 0, "");
	f.st.open = HELPER_TM_OPEN_REFUSED;
	(void)snprintf(f.st.open_why, sizeof(f.st.open_why), "the point "
	    "does not map");
	f11_sampled(&f);
	ok = ok && f.level == F11_TOP && f.browse_hour == 0 &&
	    any_line("Not mounted: the point does not map");
	/* Another point's details meanwhile: the mount stays, no browse. */
	world(true, 40, true, 0);
	ok = ok && press(XKB_KEY_b) == F11_MOUNT;
	f11_answer(&f, HELPER_TM_OPEN, 0, "");
	(void)press(XKB_KEY_Down);
	ok = ok && press(XKB_KEY_Return) == F11_DRAW && f.level == F11_POINT;
	f.st.open = HELPER_TM_OPEN_DONE;
	f.st.mounted[0] = 1;
	f11_sampled(&f);
	ok = ok && f.level == F11_POINT && f.hour == (time_t)f.st.hours[1] &&
	    f.browse_hour == 0;
	/* A VM's disk, or a refused keyboard: no b. */
	world(true, 40, true, 0);
	f.st.vm = 1;
	ok = ok && !keys_say("b browse") && press(XKB_KEY_b) == F11_NONE;
	world(true, 40, true, 0);
	allow = false;
	ok = ok && press(XKB_KEY_b) == F11_DRAW && f.mount == 0 &&
	    f.browse_hour == 0;
	allow = true;
	tally_check(ok, "browse: b mounts the point, then its top directory; "
	    "its rows and line 1; Enter in, Backspace up, a page past the "
	    "first asked for and the first again from the last; Esc back "
	    "where b was, the point still mounted; b on a mounted point at "
	    "once; unmounted elsewhere, back, said; a refused mount, a VM's "
	    "disk and a refused keyboard browse nothing%s%s",
	    ok ? "" : ": ", why);

	/* share: s shows the world's share's points, a view of its own. */
	world(true, 3, false, 0);
	ok = !keys_say("s show share") &&
	    press(XKB_KEY_s) == F11_NONE;
	f.st.share_there = 1;
	ok = ok && keys_say("s show share") &&
	    press(XKB_KEY_s) == F11_SAMPLE &&
	    f.share && !f.ok && any_line("Reading the points.") &&
	    press(XKB_KEY_m) == F11_NONE;
	/* The share's state here: its view. */
	f.ok = true;
	f11_sampled(&f);
	line(1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session marco > share") == 0 &&
	    keys_say("s show home") && !keys_say("o st") &&
	    !keys_say("p set backup") && !keys_say("d delete") &&
	    press(XKB_KEY_o) == F11_NONE && press(XKB_KEY_d) == F11_NONE &&
	    press(XKB_KEY_p) == F11_NONE;
	ok = ok && screen("share", why, sizeof(why)) &&
	    any_line("  Backup          not enabled") &&
	    any_line("The share is backed up with a session's backup place.");
	line(F11_FIELD + 4, raw, sizeof(raw));
	ok = ok && strncmp(raw, "  Share size      ", PANEL_STATUS_COL) == 0;
	ok = ok && keys_say("Enter open") && keys_say("m mount") &&
	    press(XKB_KEY_m) == F11_MOUNT && f.mount == HELPER_TM_OPEN &&
	    f.hour == (time_t)f.st.hours[0] && press(XKB_KEY_s) == F11_NONE;
	f11_answer(&f, HELPER_TM_OPEN, 0, "");
	f.st.open = HELPER_TM_OPEN_DONE;
	f11_sampled(&f);
	ok = ok && press(XKB_KEY_s) == F11_SAMPLE && !f.share;
	f.share = true;
	f11_reset(&f);
	ok = ok && !f.share && !f.ok &&
	    press(XKB_KEY_n) == F11_NONE && press(XKB_KEY_d) == F11_NONE;
	tally_check(ok, "share: s is offered with a share and shows its "
	    "points, its own view: no switch, delete or place, not enabled "
	    "and why, Share size; m mounts; s again is the home%s%s",
	    ok ? "" : ": ", why);

	/* session: line 1 names it; none, said, and nothing else. */
	world(true, 3, true, 0);
	line(1, raw, sizeof(raw));
	ok = strcmp(raw, "Session marco") == 0;
	f.session[0] = '\0';
	line(1, raw, sizeof(raw));
	ok = ok && strcmp(raw, "Session -") == 0;
	line(3, raw, sizeof(raw));
	ok = ok && strstr(raw, "No session on this workspace") != NULL;
	line(4, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	line(5, raw, sizeof(raw));
	ok = ok && raw[0] == '\0';
	tally_check(ok, "session: line 1 names the session; a workspace with "
	    "none says so, and nothing else is drawn");
	/*
	 * F5's network top, F6's columns: the header; a row of rates as F6
	 * says them; one not known, each column "-"; every row within the
	 * graph's column.
	 */
	{
		struct net_rate	rt = { 1258, 80, 900, 120, 0, 2 };
		struct net_rate	none = { NET_RATE_NONE, NET_RATE_NONE,
				    NET_RATE_NONE, NET_RATE_NONE,
				    NET_RATE_NONE, 0 };
		char		head[RAW], up[RAW], s1[RAW], s2[RAW];

		panel_net_head(head, sizeof(head));
		panel_net_row(up, sizeof(up), "0000:59:00.0", "uplink", &rt);
		rt.drops = 3;
		rt.rx_kib = 2 * 1024 * 1024;
		panel_net_row(s1, sizeof(s1), "work", "session", &rt);
		panel_net_row(s2, sizeof(s2), "web-but-much-longer", "session",
		    &none);
		printf("    %s\n    %s\n    %s\n    %s\n", head, up, s1, s2);
		tally_check(strcmp(head, "  port         role           rx/s  "
		    "      tx/s  rx pkt/s  tx pkt/s    drops  last minute") ==
		    0 && strcmp(up, "  0000:59:00.0 uplink    1.2 MiB/s    80 "
		    "KiB/s       900       120        0") == 0 &&
		    strcmp(s1, "  work         session   2.0 GiB/s    80 KiB/s "
		    "      900       120        3") == 0 &&
		    strcmp(s2, "  web-but-much session           -           - "
		    "        -         -        -") == 0,
		    "net top: the header, a row's role and rates, F6's words; "
		    "one not known, \"-\"; a long name cut");
		tally_check(strlen(head) - strlen("last minute") + 3 <=
		    PANEL_NET_GRAPH_COL && strlen(up) + 3 + 2 <=
		    PANEL_NET_GRAPH_COL, "net top: words end before the graph");
	}
	/*
	 * F5's layout with 4 NICs and 33 ports: on a small panel (36
	 * rows, its body's last line 29), ten Wi-Fi networks (lines 11 to
	 * 20) and the typed line (22): the top no line of theirs, its header
	 * at 24, five rows a page, no "and N more": scrolled, every row
	 * reached once and in order, top held to the last full page; a full
	 * Wi-Fi list leaves it no line; a tall panel, every row at top 0.
	 */
	{
		const int	typed = 11 + 10 + 1, first = typed + 2;
		int		k, row, kind, top, nhead = 0, seen[37];
		bool		lay = true;

		memset(seen, 0, sizeof(seen));
		for (k = 0; k <= 29; k++) {
			kind = panel_net_at(k, first, 29, 37, 0, &row);
			if (k <= typed && kind != PANEL_NET_NONE)
				lay = false;
			nhead += kind == PANEL_NET_HEAD;
			if (kind == PANEL_NET_ROW && (k != first + 1 + row))
				lay = false;
		}
		for (top = 0; top < 40; top += 5)
			for (k = first + 1; k <= 29; k++)
				if (panel_net_at(k, first, 29, 37, top, &row) ==
				    PANEL_NET_ROW && row >= 0 && row < 37 &&
				    panel_net_top(first, 29, 37, top) ==
				    (top < 32 ? top : 32))
					seen[row]++;
		for (k = 0; k < 37; k++)
			lay = lay && seen[k] >= 1;
		lay = lay && nhead == 1 &&
		    panel_net_top(first, 29, 37, 99) == 32 &&
		    panel_net_top(first, 29, 37, -3) == 0 &&
		    panel_net_at(29, first, 29, 37, 32, &row) ==
		    PANEL_NET_ROW && row == 36 &&
		    panel_net_at(30, first, 29, 37, 0, &row) == PANEL_NET_NONE;
		for (k = 0; k <= 29; k++)
			if (panel_net_at(k, 11 + 65 + 1 + 2, 29, 37, 0, &row) !=
			    PANEL_NET_NONE)
				lay = false;
		memset(seen, 0, sizeof(seen));
		for (k = first; k <= 70; k++)
			if (panel_net_at(k, first, 70, 37, 9, &row) ==
			    PANEL_NET_ROW)
				seen[row]++;
		for (k = 0; k < 37; k++)
			lay = lay && seen[k] == 1;
		tally_check(lay, "net top: below the Wi-Fi and its typed line, "
		    "never on them; a page of the body, scrolled to every row, "
		    "no \"and N more\"; all rows on a tall panel");
		tally_check(panel_net_at(first, first, first, 34, 0, &row) ==
		    PANEL_NET_NONE && panel_net_at(first + 1, first,
		    first + 1, 1, 0, &row) == PANEL_NET_ROW && row == 0,
		    "net top: no room for a row, no header; one row, one line");
	}
	/*
	 * A row a NIC, its role: two wired and a radio, by the place each
	 * lease is on.  Either wired one carries: the second wired the
	 * uplink, the radio standby; the radio the uplink, the first wired
	 * standby; a place not known, none; before a lease, the NIC the
	 * monitor names.
	 */
	{
		struct helper_net_card	nic[HELPER_NET_NICS];
		uint32_t		at[HELPER_NET_NICS] = { 2 << 3, 3 << 3,
					    4 << 3 };
		struct bus_net_uplink	u;

		memset(nic, 0, sizeof(nic));
		memset(&u, 0, sizeof(u));
		(void)snprintf(nic[0].name, sizeof(nic[0].name),
		    "0000:59:00.0");
		nic[0].cls = 0x020000;
		(void)snprintf(nic[1].name, sizeof(nic[1].name),
		    "0000:5a:00.0");
		nic[1].cls = 0x020000;
		(void)snprintf(nic[2].name, sizeof(nic[2].name),
		    "0000:00:14.3");
		nic[2].cls = 0x028000;
		u.state = BUS_NET_UPLINK_LEASE;
		u.kind = BUS_NET_UPLINK_WIRED;
		u.at = 3 << 3;
		u.sb_kind = BUS_NET_UPLINK_WIFI;
		u.sb_at = 4 << 3;
		tally_check(panel_nic_role(nic, at, 3, 0, &u, "") ==
		    PANEL_NIC_NONE && panel_nic_role(nic, at, 3, 1, &u, "") ==
		    PANEL_NIC_UPLINK && panel_nic_role(nic, at, 3, 2, &u, "") ==
		    PANEL_NIC_STANDBY && panel_nic_role(nic, at, 3, 3, &u,
		    "") == PANEL_NIC_NONE,
		    "nic: 2 wired and a radio, each its row: none, uplink (the "
		    "second wired carries), standby");
		u.kind = BUS_NET_UPLINK_WIFI;
		u.at = 4 << 3;
		u.sb_kind = BUS_NET_UPLINK_WIRED;
		u.sb_at = 2 << 3;
		tally_check(panel_nic_role(nic, at, 3, 0, &u, "") ==
		    PANEL_NIC_STANDBY && panel_nic_role(nic, at, 3, 1, &u,
		    "") == PANEL_NIC_NONE && panel_nic_role(nic, at, 3, 2, &u,
		    "") == PANEL_NIC_UPLINK,
		    "nic: the radio the uplink, the first wired standby");
		u.at = 0;
		u.sb_at = 0;
		tally_check(panel_nic_role(nic, at, 3, 0, &u, "") ==
		    PANEL_NIC_NONE && panel_nic_role(nic, at, 3, 2, &u, "") ==
		    PANEL_NIC_NONE, "nic: a lease on a place not known: none");
		u.state = 1;
		tally_check(panel_nic_role(nic, at, 3, 0, &u, "0000:59:00.0") ==
		    PANEL_NIC_UPLINK && panel_nic_role(nic, at, 3, 1, &u,
		    "0000:59:00.0") == PANEL_NIC_NONE &&
		    panel_nic_role(nic, at, 3, 2, &u, "0000:59:00.0") ==
		    PANEL_NIC_NONE && strcmp(panel_nic_role_name(
		    PANEL_NIC_STANDBY), "standby") == 0 &&
		    strcmp(panel_nic_role_name(PANEL_NIC_NONE), "none") == 0,
		    "nic: no lease yet: the monitor's uplink NIC alone");
	}
	return (tally_done());
}
