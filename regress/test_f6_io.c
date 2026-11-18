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

	f6_disk_line(a, sizeof(a), "sda", 1024, 0, 0, false);
	f6_disk_line(b, sizeof(b), "nvme10n1longname", 1024, 0, 0, false);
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
	struct f6_have	h = { true, 2, 0, 8, 0, true, 3, 0 };
	struct f6_have	none = { false, 0, 0, 8, 0, true, 3, 0 };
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

int
main(void)
{
	struct f6_img	 im;
	time_t		 t = 0;
	char		 raw[RAW];
	long long	 rd = F2_NONE, wr = F2_NONE;
	int		 kib[2];
	bool		 ok;

	tally_plan(12);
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
	(void)unlink(path);
	(void)rmdir(dir);
	return (tally_done());
}
