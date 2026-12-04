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
 * test_f6_io -- F6's sessions' images (bin/swm-wl/wl_f6.c) on fake
 * /sys/dev/block/M:m/stat files:
 *
 *   stat     fields 3 and 7 are the sectors read and written; a short
 *            or missing file is not known
 *   rate     sectors since the last read, over the ms between, in KiB a
 *            second; none on the first read, a count gone back, dt 0
 *   bytes    sectors as KiB, MiB, GiB, TiB, one decimal past KiB
 *   row      the header and an image's row: read and written at the end,
 *            labels only, every line within F6's width; no backup
 *            column while no image has backups on
 *   cut      a long name cut with PANEL_CUT, its row's columns in place
 *   nav      the list's groups, all 8 mounts; PgUp/PgDn, Up/Down and the
 *            selection shown; Enter only on a disk shown; a disk gone
 *   use      a disk's use from a fake DISK_STATUS: system, new, blank,
 *            adding while its add runs; the graph's column past the row
 *   add      the add's line: running, done with the disk's size, refused
 *            and why; an end from before F6 opened not shown; an add
 *            asked running until its answer, refused there with why
 *   ask      a on a new disk the erase box, the password Enter's, its
 *            seq the row's; on any other why; the password wiped
 */

#include "bin/swm-wl/wl_f11.h"		/* panel_gib */
#include "bin/swm-wl/wl_f6.h"
#include "lib/libsession/mon_points.h"	/* points_hour_parse */
#include "regress/tally.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WIDTH	106	/* PANEL_COLS less the frame */
#define RAW	256

static char	dir[] = "/var/tmp/test_f6_io.XXXXXX";
static char	path[sizeof(dir) + 8];

static void
stat_file(const char *line)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL) {
		perror(path);
		exit(1);
	}
	(void)fputs(line, f);
	(void)fclose(f);
}

static bool
bytes_is(long long sectors, const char *want)
{
	char		 buf[32];
	const char	*got = f6_bytes(buf, sizeof(buf), sectors);

	if (strcmp(got, want) == 0)
		return (true);
	tally_detail("%lld sectors: \"%s\", want \"%s\"", sectors, got, want);
	return (false);
}

/* The columns raw takes drawn: each PANEL_CUT one. */
static int
cols(const char *raw)
{
	const char	*p;
	int		 n = (int)strlen(raw);

	for (p = raw; (p = strstr(p, PANEL_CUT)) != NULL; p++)
		n -= (int)sizeof(PANEL_CUT) - 2;
	return (n);
}

/* Long names cut with the mark, the columns after them in place. */
static void
test_cut(void)
{
	struct f6_mount	m = { "nvme0n1p2", "/swmdata", "ext4", 1024, 512,
			    512 };
	char		a[RAW], b[RAW];
	bool		ok;

	f6_disk_line(a, sizeof(a), "sda", 1024, 0, 0, false, "new");
	f6_disk_line(b, sizeof(b), "nvme10n1longname", 1024, 0, 0, false,
	    "adding");
	ok = cols(a) == cols(b) && strstr(b, "nvme10n1l" PANEL_CUT " ") !=
	    NULL;
	f6_mount_line(a, sizeof(a), &m);
	(void)snprintf(m.on, sizeof(m.on), "/a/mount/path/far/too/long/here");
	(void)snprintf(m.part, sizeof(m.part), "mmcblk0p12345");
	f6_mount_line(b, sizeof(b), &m);
	tally_detail("%s", b);
	ok = ok && cols(a) == cols(b) &&
	    strstr(b, "mmcblk0p1" PANEL_CUT " /a/mount/path/far/t" PANEL_CUT
	    " ext4") != NULL;
	f6_part_line(a, sizeof(a), "sda1", 1024, NULL);
	f6_part_line(b, sizeof(b), "nvme10n1p12345", 1024, NULL);
	ok = ok && cols(a) == cols(b) && strstr(b, "nvme10n1p12" PANEL_CUT) !=
	    NULL;
	tally_check(ok, "names cut with the mark, the columns after them in "
	    "place");
}

/* No session with backups on: no backup column, no "NOT enabled". */
static void
test_backup(void)
{
	struct f6_img	im;
	char		raw[RAW];
	bool		ok;

	f6_img_head(raw, sizeof(raw), false);
	ok = strstr(raw, "backup") == NULL &&
	    strcmp(raw + strlen(raw) - 7, "written") == 0;
	memset(&im, 0, sizeof(im));
	(void)snprintf(im.session, sizeof(im.session), "work");
	im.kind = HELPER_DISK_VM;
	im.which = F6_IMG_ROOT;
	im.mib = im.rd = im.wr = F2_NONE;
	im.kib[0] = im.kib[1] = F2_NONE;
	f6_img_line(raw, sizeof(raw), &im, 0, false);
	ok = ok && strstr(raw, "NOT enabled") == NULL &&
	    raw[strlen(raw) - 1] == '-';
	tally_check(ok, "backups off for every image: no backup column");
}

/*
 * The list's layout and its selection: a backup line, 2 disks, all 8
 * mounts, 3 images, a body of 5 rows.
 */
static void
test_nav(void)
{
	struct f6_have	h = { true, 2, 0, 8, 0, true, 3, 0, false };
	struct f6_have	none = { false, 0, 0, 8, 0, true, 3, 0, false };
	struct f6_at	a, b;
	struct f6_nav	v;
	bool		ok;

	f6_layout(&a, &h);
	tally_check(a.place == 1 && a.disks == 3 && a.mounts == 7 &&
	    a.images - a.mounts - 2 == 8 && a.n == 21,
	    "layout: backup, disks, all 8 mounts, images, a blank between");

	memset(&v, 0, sizeof(v));
	f6_nav_move(&v, 1, 2, &a, 5);
	f6_nav_view(&v, 2, &a, 5);
	ok = v.sel == 1 && v.top == 0 && f6_nav_line(&v, &a, 2) == 5 &&
	    f6_nav_shown(&v, 2, &a, 5);
	f6_nav_page(&v, 1, &a, 5);
	f6_nav_view(&v, 2, &a, 5);
	ok = ok && v.top == 5 && !f6_nav_shown(&v, 2, &a, 5);
	f6_nav_page(&v, 1, &a, 5);
	f6_nav_page(&v, 1, &a, 5);
	ok = ok && v.top == 15;
	tally_check(ok, "PgDn scrolls a body, to the last line; the "
	    "selection scrolled off is not shown: Enter opens nothing");

	f6_nav_move(&v, 1, 2, &a, 5);
	f6_nav_view(&v, 2, &a, 5);
	ok = v.sel == 1 && v.top == 4 && f6_nav_shown(&v, 2, &a, 5) &&
	    !v.follow;
	f6_nav_move(&v, -1, 2, &a, 5);
	f6_nav_view(&v, 2, &a, 5);
	ok = ok && v.sel == 0 && v.top == 0 && f6_nav_shown(&v, 2, &a, 5);
	tally_check(ok, "Up and Down bring the selection back; the first "
	    "disk, the list's top");

	v.sel = 1;
	f6_nav_disks(&v, 1);
	ok = v.sel == 0;
	f6_nav_disks(&v, 0);
	f6_layout(&b, &none);
	ok = ok && v.sel == 0 && f6_nav_line(&v, &b, 0) == -1 &&
	    !f6_nav_shown(&v, 0, &b, 5);
	v.top = 0;
	f6_nav_move(&v, 1, 0, &b, 5);
	ok = ok && v.top == 1 && v.sel == 0 && !v.follow;
	tally_check(ok, "a disk gone: the selection on one there is; no "
	    "disk: none shown, Up and Down scroll");
}

/* A fake DISK_STATUS: nvme0n1 the system's, sdb new, sdc on USB. */
static struct helper_disk_status	ds;

static void
ds_dev(const char *name, uint32_t use, const char *why, uint64_t seq)
{
	struct helper_disk_dev	*d = &ds.devs[ds.ndevs++];

	(void)snprintf(d->name, sizeof(d->name), "%s", name);
	(void)snprintf(d->why, sizeof(d->why), "%s", why);
	d->use = use;
	d->seq = seq;
}

/* Its use word from its row of the fake DISK_STATUS. */
#define USE(name)	f6_use(f6_dev_of(&ds, (name)), &a, (name))

static void
test_use(void)
{
	struct f6_add	a;
	char		raw[RAW];
	bool		ok;

	memset(&ds, 0, sizeof(ds));
	ds_dev("nvme0n1", HELPER_DEV_SYSTEM, "", 1);
	ds_dev("sdb", HELPER_DEV_NEW, "", 7);
	ds_dev("sdc", HELPER_DEV_NOT, "a USB disk: a pulled cable would stop "
	    "this machine", 9);
	f6_add_open(&a);
	ok = strcmp(USE("nvme0n1"), "system") == 0 &&
	    strcmp(USE("sdb"), "new") == 0 && strcmp(USE("sdc"), "no") == 0 &&
	    strcmp(USE("sdz"), "") == 0;
	f6_add_sent(&a, "sdb", HELPER_ADD_SPACE);
	ok = ok && strcmp(USE("sdb"), "adding") == 0;
	f6_disk_head(raw, sizeof(raw));
	tally_detail("%s", raw);
	/*
	 * 74 columns of words: wl_panel.c's F6_GRAPH_COL 79, col 3, 74, 2;
	 * the header's "last minute" over the graph.
	 */
	ok = ok && strstr(raw, "removable  use             last minute") !=
	    NULL && strstr(raw, "last minute") - raw == 76;
	f6_disk_line(raw, sizeof(raw), "sdb", 953869, 0, 0, false, "adding");
	tally_detail("%s", raw);
	ok = ok && cols(raw) == 74 && strcmp(raw + strlen(raw) - 16,
	    "  adding        ") == 0;
	tally_check(ok, "use: system, new, no for one that may not be, blank "
	    "for one not listed, adding while its add runs; the graph past "
	    "it");
}

static void
test_add(void)
{
	struct helper_disk_add_state	st;
	struct f6_have			h = { true, 2, 0, 8, 0, true, 3, 0,
					    true };
	struct f6_at			at;
	struct f6_add			a;
	char				raw[RAW];
	bool				ok;

	memset(&st, 0, sizeof(st));
	st.state = HELPER_ADD_DONE;
	(void)snprintf(st.name, sizeof(st.name), "sdb");
	f6_add_open(&a);
	f6_add_status(&a, &st);
	ok = a.st.state == HELPER_ADD_NONE;
	st.state = HELPER_ADD_RUNNING;
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	ok = ok && strcmp(raw, "  Adding sdb...") == 0;
	st.state = HELPER_ADD_DONE;
	st.sectors = 953869ULL * 2048;
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	tally_detail("%s", raw);
	ok = ok && strcmp(raw, "  sdb added: this machine has 931.5 GiB "
	    "more.") == 0;
	(void)snprintf(st.why, sizeof(st.why), "its space comes at the next "
	    "start");
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	tally_detail("%s", raw);
	ok = ok && strcmp(raw, "  sdb added; its space comes at the next "
	    "start.") == 0;
	st.why[0] = '\0';
	f6_layout(&at, &h);
	ok = ok && at.add == 1 && at.place == 3 && at.disks == 5 &&
	    at.n == 23;
	tally_check(ok, "add: the list's first line, a blank under it; an "
	    "end from before F6 opened not shown; a running one shown, then "
	    "its end with the space it added, or when its space comes");

	/* Asked again: the monitor's old end is not this add's. */
	f6_add_sent(&a, "sdd", HELPER_ADD_SPACE);
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	ok = strcmp(raw, "  Adding sdd...") == 0;
	f6_add_answer(&a, -1, "the password is wrong");
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	ok = ok && strcmp(raw, "  sdd not added: the password is wrong.") ==
	    0;
	f6_add_sent(&a, "sdd", HELPER_ADD_SPACE);
	f6_add_answer(&a, 0, NULL);
	st.state = HELPER_ADD_REFUSED;
	(void)snprintf(st.name, sizeof(st.name), "sdd");
	(void)snprintf(st.why, sizeof(st.why), "sdd is in use");
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	ok = ok && strcmp(raw, "  sdd not added: sdd is in use.") == 0;
	f6_add_open(&a);
	f6_add_status(&a, &st);
	ok = ok && a.st.state == HELPER_ADD_NONE;
	tally_check(ok, "add asked: running until answered, refused there "
	    "with why, the monitor's end after; F6 opened again: gone");
}

/* a on name, of the fake DISK_STATUS, 931.5 GiB, a WD's model. */
#define ASK(name)	f6_ask_add(&q, f6_dev_of(&ds, (name)), &a, (name), \
			    953869, "WDC WD10EZEX", false)

static void
test_ask(void)
{
	struct panel_popup	p;
	struct f6_ask		q;
	struct f6_add		a;
	bool			ok;

	memset(&q, 0, sizeof(q));
	f6_add_open(&a);
	ASK("sdb");
	ok = q.ask == F6_ASK_ADD && q.seq == 7 && f6_popup(&q, &p) &&
	    strcmp(p.ask, "Erase sdb and add its space to this machine?") ==
	    0 && strcmp(p.body[0], "Size: 931.5 GiB") == 0 &&
	    strcmp(p.body[1], "Model: WDC WD10EZEX") == 0 &&
	    strcmp(p.body[2], "If sdb ever breaks, all on this machine is "
	    "lost; backups bring it back.") == 0 &&
	    strcmp(p.body[3], "It can never be taken out again.") == 0 &&
	    strcmp(p.body[4], "Type your password to erase it.") == 0 &&
	    p.body[5] == NULL && strcmp(p.caution, "all on sdb is erased.") ==
	    0 && strcmp(p.key, "Enter") == 0 &&
	    strcmp(p.label, "erase and add") == 0 && p.field != NULL;
	ok = ok && f6_pop_answered(&q, PANEL_YES, NULL, 0) == F6_DRAW &&
	    q.ask == 0;
	f6_ask_add(&q, f6_dev_of(&ds, "sdb"), &a, "sdb", 953869, "", false);
	ok = ok && f6_popup(&q, &p) && strcmp(p.body[1], "If sdb ever "
	    "breaks, all on this machine is lost; backups bring it back.") ==
	    0;
	f6_ask_end(&q);
	ASK("sdb");
	ok = ok && f6_pop_answered(&q, PANEL_TYPED, "y", 1) == F6_DRAW &&
	    f6_pop_answered(&q, PANEL_TYPED, "k", 1) == F6_DRAW &&
	    f6_popup(&q, &p) && strcmp(p.field, "Password: **_") == 0 &&
	    f6_pop_answered(&q, PANEL_YES, NULL, 0) == F6_ADD &&
	    strcmp(q.pw.pass, "yk") == 0;
	f6_ask_end(&q);
	ok = ok && q.ask == 0 && q.pw.len == 0 && q.pw.pass[0] == '\0' &&
	    !f6_popup(&q, &p);
	tally_check(ok, "a on a new disk: erase box with its size and model, "
	    "its seq the row's; no model, no line; Enter with none closes, "
	    "y is the password's, Enter sends; ended, the password wiped");

	ASK("sdc");
	ok = q.ask == F6_ASK_NOT && f6_popup(&q, &p) && strcmp(p.ask,
	    "sdc cannot be added.") == 0 && strcmp(p.body[0], "A USB disk: a "
	    "pulled cable would stop this machine.") == 0 &&
	    p.body[1] == NULL && p.key == NULL && p.field == NULL;
	ok = ok && f6_pop_answered(&q, PANEL_CANCEL, NULL, 0) == F6_DRAW &&
	    q.ask == 0;
	ASK("nvme0n1");
	ok = ok && f6_popup(&q, &p) && strcmp(p.ask, "nvme0n1 cannot be "
	    "added.") == 0 && strcmp(p.body[0], "It is already part of this "
	    "machine.") == 0;
	f6_ask_add(&q, NULL, &a, "sdz", 1024, "", false);
	ok = ok && f6_popup(&q, &p) && strcmp(p.body[0], "Its use is not "
	    "known yet.") == 0;
	f6_add_sent(&a, "sdb", HELPER_ADD_SPACE);
	ASK("sdb");
	ok = ok && q.ask == F6_ASK_NOT && strcmp(q.pop[F6_POP_BODY],
	    "Wait until sdb is added.") == 0;
	tally_check(ok, "a on a disk that may not be added: the disk, then "
	    "its why, Esc's alone; the system's own; not yet known; an add "
	    "running: wait");
}

/*
 * Hot-plug: the use words of a disk this world's,
 * one a session has, one safe to remove, and one only to plug in and out
 * (new); a on a disk for either asks how, Enter the one a removable disk
 * is for, p the hot-plug erase; g the VM sessions, a container not
 * possible, a VM's number the give; the list's line for each.
 */
static void
test_hot(void)
{
	struct helper_disk_add_state	 st;
	struct panel_popup		 p;
	struct f6_ask			 q;
	struct f6_add			 a;
	struct helper_disk_dev		*d;
	char				 raw[RAW];
	bool				 ok;

	memset(&ds, 0, sizeof(ds));
	ds_dev("nvme0n1", HELPER_DEV_SYSTEM, "", 1);
	ds_dev("sdb", HELPER_DEV_NEW, "", 7);
	ds_dev("sdc", HELPER_DEV_NOT, "a USB disk: a pulled cable would stop "
	    "this machine", 9);
	ds_dev("sdd", HELPER_DEV_NOT, "in use", 11);
	ds_dev("sde", HELPER_DEV_NOT, "a USB disk", 12);
	ds_dev("sdf", HELPER_DEV_NOT, "a USB disk", 13);
	ds.devs[1].hot = ds.devs[2].hot = HELPER_HOT_OTHER;
	ds.devs[3].hot = HELPER_HOT_GIVEN;
	(void)snprintf(ds.devs[3].who, sizeof(ds.devs[3].who), "work");
	ds.devs[4].hot = HELPER_HOT_YOURS;
	ds.devs[5].hot = HELPER_HOT_SAFE;
	ds.n = 2;
	(void)snprintf(ds.s[0].name, sizeof(ds.s[0].name), "mail");
	ds.s[0].kind = HELPER_DISK_CONTAINER;
	(void)snprintf(ds.s[1].name, sizeof(ds.s[1].name), "work");
	ds.s[1].kind = HELPER_DISK_VM;
	f6_add_open(&a);
	ok = strcmp(USE("sdc"), "new") == 0 && strcmp(USE("sdd"), "work") ==
	    0 && strcmp(USE("sde"), "yours") == 0 &&
	    strcmp(USE("sdf"), "safe to remove") == 0;
	ds.devs[0].hot = HELPER_HOT_BACKUPS;
	ok = ok && strcmp(USE("nvme0n1"), "backups") == 0;
	ds.devs[0].hot = HELPER_HOT_NO;
	tally_check(ok, "hot: a disk only to plug in and out new, one a "
	    "session has its name, this world's yours, one ejected safe, a "
	    "place's backups");

	memset(&q, 0, sizeof(q));
	d = &ds.devs[1];
	f6_ask_add(&q, d, &a, "sdb", 953869, "WDC WD10EZEX", false);
	ok = q.ask == F6_ASK_HOW && f6_popup(&q, &p) &&
	    strcmp(p.ask, "Add sdb how?") == 0 &&
	    strcmp(p.label, "more space") == 0 &&
	    strcmp(p.pick[0].key, "s") == 0 && strcmp(p.pick[1].key, "p") == 0;
	ok = ok && f6_pop_answered(&q, PANEL_YES, NULL, 0) == F6_DRAW &&
	    q.ask == F6_ASK_ADD;
	f6_ask_add(&q, d, &a, "sdb", 953869, "", true);
	ok = ok && f6_popup(&q, &p) && strcmp(p.label, "plug in and out") ==
	    0 && f6_pop_answered(&q, PANEL_PICK, "s", 1) == F6_DRAW &&
	    q.ask == F6_ASK_ADD;
	f6_ask_add(&q, f6_dev_of(&ds, "sdc"), &a, "sdc", 29491, "", true);
	ok = ok && q.ask == F6_ASK_HOT && f6_popup(&q, &p) &&
	    strcmp(p.ask, "Erase sdc to plug it in and out?") == 0 &&
	    strcmp(p.body[1], "Only this machine opens it; it is never backed "
	    "up.") == 0 && strcmp(p.caution, "all on sdc is erased.") == 0 &&
	    strcmp(p.label, "erase") == 0 &&
	    f6_pop_answered(&q, PANEL_TYPED, "k", 1) == F6_DRAW &&
	    f6_pop_answered(&q, PANEL_YES, NULL, 0) == F6_ADD;
	f6_ask_end(&q);
	f6_ask_add(&q, f6_dev_of(&ds, "sde"), &a, "sde", 29491, "", true);
	ok = ok && q.ask == F6_ASK_NOT;
	tally_check(ok, "hot: a on a disk for either asks how, Enter the one "
	    "it is for, s more space; on one only to plug in and out its "
	    "erase; on one ready, why not");

	f6_ask_give(&q, f6_dev_of(&ds, "sde"), &ds, "sde");
	ok = q.ask == F6_ASK_GIVE && q.nwho == 2 && f6_popup(&q, &p) &&
	    strcmp(p.ask, "Give sde to which session?") == 0 &&
	    strncmp(p.body[0], "1 work", 6) == 0 &&
	    strstr(p.body[0], "VM") != NULL &&
	    strncmp(p.body[1], "2 mail", 6) == 0 &&
	    strstr(p.body[1], "container") != NULL &&
	    p.body[2] == NULL && strcmp(p.pick[0].key, "1") == 0 &&
	    strcmp(p.pick[1].key, "2") == 0 && p.pick[2].key == NULL &&
	    p.key == NULL &&
	    f6_pop_answered(&q, PANEL_PICK, "1", 1) == F6_GIVE &&
	    strcmp(q.give, "work") == 0;
	f6_ask_give(&q, f6_dev_of(&ds, "sde"), &ds, "sde");
	ok = ok && f6_pop_answered(&q, PANEL_PICK, "2", 1) == F6_GIVE &&
	    strcmp(q.give, "mail") == 0;
	f6_ask_give(&q, f6_dev_of(&ds, "sdd"), &ds, "sdd");
	ok = ok && q.ask == F6_ASK_NOT && strcmp(q.pop[F6_POP_ASK],
	    "sdd cannot be given.") == 0;
	ds.s[0].stopped = ds.s[1].stopped = 1;
	f6_ask_give(&q, f6_dev_of(&ds, "sde"), &ds, "sde");
	ok = ok && q.ask == F6_ASK_NOT && strcmp(q.pop[F6_POP_BODY],
	    "No session runs to take it.") == 0;
	ds.s[0].stopped = ds.s[1].stopped = 0;
	tally_check(ok, "hot: g lists the running VMs, then the containers, "
	    "a number gives; one a session has, or none running: why not");

	memset(&st, 0, sizeof(st));
	st.state = HELPER_ADD_RUNNING;
	st.kind = HELPER_ADD_HOT;
	(void)snprintf(st.name, sizeof(st.name), "sdc");
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	ok = strcmp(raw, "  Preparing sdc...") == 0 &&
	    strcmp(USE("sdc"), "preparing") == 0;
	st.state = HELPER_ADD_DONE;
	f6_add_status(&a, &st);
	f6_add_line(raw, sizeof(raw), &a);
	ok = ok && strcmp(raw, "  sdc is ready to plug in and out.") == 0;
	f6_said(&a, "sdc given to work.");
	f6_add_line(raw, sizeof(raw), &a);
	ok = ok && strcmp(raw, "  sdc given to work.") == 0;
	tally_check(ok, "hot: the list's line: preparing, ready, then a "
	    "give's words");
}

int
main(void)
{
	struct f6_img	 im;
	time_t		 t = 0;
	char		 raw[RAW];
	long long	 rd = F2_NONE, wr = F2_NONE;
	int		 kib[2];
	bool		 ok;

	tally_plan(21);
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	(void)snprintf(path, sizeof(path), "%s/stat", dir);

	/* A dm device's stat: 11 fields and more, 4.4 and later. */
	stat_file("     120        0     4096       30      250        0"
	    "     8192       90        0      100      120\n");
	f6_io(path, &rd, &wr, 0, kib);
	ok = rd == 4096 && wr == 8192 && kib[0] == F2_NONE &&
	    kib[1] == F2_NONE;
	stat_file("     1 0 2 0\n");
	f6_io(path, &rd, &wr, 1000, kib);
	ok = ok && rd == F2_NONE && wr == F2_NONE && kib[0] == F2_NONE;
	(void)unlink(path);
	rd = 1;
	f6_io(path, &rd, &wr, 1000, kib);
	ok = ok && rd == F2_NONE && wr == F2_NONE;
	tally_check(ok, "stat: fields 3 and 7 the sectors; short or missing "
	    "not known");

	rd = 4096;
	wr = 8192;
	stat_file("0 0 6144 0 0 0 4096 0 0 0 0\n");
	f6_io(path, &rd, &wr, 500, kib);
	ok = kib[0] == 2048 && kib[1] == F2_NONE && rd == 6144 && wr == 4096;
	f6_io(path, &rd, &wr, 0, kib);
	ok = ok && kib[0] == F2_NONE && kib[1] == F2_NONE;
	tally_check(ok, "rate: 2048 sectors in 500 ms 2048 KiB/s; a count gone "
	    "back or dt 0 none");

	ok = bytes_is(F2_NONE, "-") && bytes_is(0, "0 KiB") &&
	    bytes_is(1, "0 KiB") && bytes_is(2, "1 KiB") &&
	    bytes_is(2047, "1023 KiB") && bytes_is(2048, "1.0 MiB") &&
	    bytes_is(3072, "1.5 MiB") &&
	    bytes_is(2048LL * 1024 - 1, "1023.9 MiB") &&
	    bytes_is(2048LL * 1024, "1.0 GiB") &&
	    bytes_is(2048LL * 1024 * 1024 * 3 / 2, "1.5 TiB") &&
	    bytes_is(2048LL * 1024 * 1024 * 2048, "2048.0 TiB");
	tally_check(ok, "bytes: KiB, MiB, GiB, TiB, one decimal past KiB");

	ok = true;
	f6_img_head(raw, sizeof(raw), true);
	tally_detail("%s", raw);
	ok = ok && strstr(raw, "read/s") != NULL &&
	    strstr(raw, "write/s") != NULL &&
	    strstr(raw, "    read    written  backup") != NULL &&
	    strlen(raw) <= WIDTH;
	memset(&im, 0, sizeof(im));
	(void)snprintf(im.session, sizeof(im.session), "live");
	im.kind = HELPER_DISK_CONTAINER;
	im.which = F6_IMG_HOME;
	im.mib = 3 * 1024 + 512;
	im.kib[0] = 2048;
	im.kib[1] = 12;
	im.rd = 2048LL * 1024 * 5 / 2;		/* 2.5 GiB */
	im.wr = 2048LL * 700;			/* 700 MiB */
	(void)snprintf(im.last, sizeof(im.last), "20261114T12Z");
	im.placed = 1;
	ok = ok && points_hour_parse(im.last, &t) == 0;
	f6_img_line(raw, sizeof(raw), &im, t + 3 * 3600 + 5, true);
	tally_detail("%s", raw);
	ok = ok && strlen(raw) <= WIDTH && strcmp(raw, "  live         "
	    "container home     3.5 GiB   2.0 MiB/s    12 KiB/s    2.5 GiB"
	    "  700.0 MiB  3 h ago") == 0;
	/* The widest the column says, within the panel. */
	f6_img_line(raw, sizeof(raw), &im, t + 9999LL * 86400, true);
	ok = ok && strlen(raw) <= WIDTH;
	im.last[0] = '\0';
	f6_img_line(raw, sizeof(raw), &im, t, true);
	ok = ok && strcmp(raw + strlen(raw) - 7, "  never") == 0;
	im.placed = 0;
	f6_img_line(raw, sizeof(raw), &im, t, true);
	ok = ok && strcmp(raw + strlen(raw) - 13, "  NOT enabled") == 0;
	/* A VM's disk not read yet: "-", its image a root. */
	im.which = F6_IMG_ROOT;
	im.mib = im.rd = im.wr = F2_NONE;
	im.kib[0] = im.kib[1] = F2_NONE;
	im.kind = HELPER_DISK_VM;
	f6_img_line(raw, sizeof(raw), &im, t, true);
	tally_detail("%s", raw);
	ok = ok && strlen(raw) <= WIDTH && strncmp(raw, "  live         vm"
	    "        root ", 30) == 0 && strcmp(raw + strlen(raw) - 34,
	    "         -          -  NOT enabled") == 0;
	tally_check(ok, "row: read and written past the rates, then the newest "
	    "backup's age, never or NOT enabled, within %d columns", WIDTH);

	ok = strstr(raw, " the ") == NULL && strstr(raw, " a ") == NULL;
	f6_img_head(raw, sizeof(raw), true);
	ok = ok && strstr(raw, " the ") == NULL && strstr(raw, " a ") == NULL;
	tally_check(ok, "words: labels only");
	tally_check(strcmp(panel_gib(raw, sizeof(raw), 512), "512 MiB") == 0 &&
	    strcmp(panel_gib(raw, sizeof(raw), 1023), "1023 MiB") == 0 &&
	    strcmp(panel_gib(raw, sizeof(raw), 1536), "1.5 GiB") == 0 &&
	    strcmp(panel_gib(raw, sizeof(raw), -1), "-") == 0,
	    "sizes: MiB under 1 GiB, never 0.0 GiB");

	test_cut();
	test_backup();
	test_nav();
	test_use();
	test_add();
	test_ask();
	test_hot();
	(void)unlink(path);
	(void)rmdir(dir);
	return (tally_done());
}
