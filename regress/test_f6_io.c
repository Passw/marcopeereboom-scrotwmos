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
 *            labels only, every line within F6's width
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

int
main(void)
{
	struct f6_img	 im;
	time_t		 t = 0;
	char		 raw[RAW];
	long long	 rd = F2_NONE, wr = F2_NONE;
	int		 kib[2];
	bool		 ok;

	tally_plan(6);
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
	f6_img_head(raw, sizeof(raw));
	tally_detail("%s", raw);
	ok = ok && strstr(raw, "read/s") != NULL &&
	    strstr(raw, "write/s") != NULL &&
	    strstr(raw, "    read    written  backed up") != NULL &&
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
	f6_img_line(raw, sizeof(raw), &im, t + 3 * 3600 + 5);
	tally_detail("%s", raw);
	ok = ok && strlen(raw) <= WIDTH && strcmp(raw, "  live         "
	    "container home     3.5 GiB   2.0 MiB/s    12 KiB/s    2.5 GiB"
	    "  700.0 MiB  3 h ago") == 0;
	/* The widest the column says, within the panel. */
	f6_img_line(raw, sizeof(raw), &im, t + 9999LL * 86400);
	ok = ok && strlen(raw) <= WIDTH;
	im.last[0] = '\0';
	f6_img_line(raw, sizeof(raw), &im, t);
	ok = ok && strcmp(raw + strlen(raw) - 7, "  never") == 0;
	im.placed = 0;
	f6_img_line(raw, sizeof(raw), &im, t);
	ok = ok && strcmp(raw + strlen(raw) - 13, "  NOT enabled") == 0;
	im.which = F6_IMG_NONE;
	im.mib = im.rd = im.wr = F2_NONE;
	im.kib[0] = im.kib[1] = F2_NONE;
	im.kind = HELPER_DISK_DAEMON;
	f6_img_line(raw, sizeof(raw), &im, t);
	tally_detail("%s", raw);
	ok = ok && strlen(raw) <= WIDTH && strcmp(raw + strlen(raw) - 24,
	    "         -          -  -") == 0;
	tally_check(ok, "row: read and written past the rates, then the newest "
	    "backup's age, never or NOT enabled, within %d columns", WIDTH);

	ok = strstr(raw, " the ") == NULL && strstr(raw, " a ") == NULL;
	f6_img_head(raw, sizeof(raw));
	ok = ok && strstr(raw, " the ") == NULL && strstr(raw, " a ") == NULL;
	tally_check(ok, "words: labels only");
	tally_check(strcmp(panel_gib(raw, sizeof(raw), 512), "512 MiB") == 0 &&
	    strcmp(panel_gib(raw, sizeof(raw), 1023), "1023 MiB") == 0 &&
	    strcmp(panel_gib(raw, sizeof(raw), 1536), "1.5 GiB") == 0 &&
	    strcmp(panel_gib(raw, sizeof(raw), -1), "-") == 0,
	    "sizes: MiB under 1 GiB, never 0.0 GiB");

	(void)unlink(path);
	(void)rmdir(dir);
	return (tally_done());
}
