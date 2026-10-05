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
 * test_swap_part -- the appliance's swap, no root: page 0 as mkswap's
 * version 1 makes it (its fields at their offsets, the magic last), one
 * too small or too large refused; and the swap
 * partition found beside swmdata in a sysfs of our own: the "swap" named
 * partition of swmdata's disk, not another disk's, not an unnamed one,
 * not the disk itself, two refused.
 */

#include <sys/stat.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/swap_part.h"

static int	failures, tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

static uint32_t
le32(const uint8_t *p)
{
	return ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	    (uint32_t)p[3] << 24);
}

static void
test_header(void)
{
	static const uint8_t	uuid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
	    11, 12, 13, 14, 15, 16 };
	uint8_t			page[4096];

	memset(page, 0xa5, sizeof(page));
	CHECK(swap_hdr_make(page, sizeof(page), 512ULL << 20, uuid) == 0 &&
	    le32(page + 1024) == 1 &&
	    le32(page + 1028) == (512U << 20) / 4096 - 1 &&
	    le32(page + 1032) == 0 && memcmp(page + 1036, uuid, 16) == 0 &&
	    memcmp(page + 1052, "swmswap", 8) == 0 &&
	    memcmp(page + 4096 - 10, "SWAPSPACE2", 10) == 0 &&
	    page[0] == 0 && page[1023] == 0 && page[4096 - 11] == 0,
	    "header: version 1, last page, no bad, uuid, name, magic last");
	CHECK(swap_hdr_make(page, sizeof(page), 9 * 4096, uuid) == -1 &&
	    swap_hdr_make(page, sizeof(page), 10 * 4096, uuid) == 0 &&
	    le32(page + 1028) == 9,
	    "header: under ten pages refused, ten taken");
	CHECK(swap_hdr_make(page, sizeof(page), ((uint64_t)UINT32_MAX + 2) *
	    4096, uuid) == -1 && swap_hdr_make(page, 512, 1 << 20, uuid) == -1,
	    "header: a last page past 32 bits, a page too small: refused");
}

/* dir/<rel>, its parents made. */
static void
mk(const char *dir, const char *rel)
{
	char	p[1024], *s;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, rel);
	for (s = p + strlen(dir) + 1; (s = strchr(s, '/')) != NULL; s++) {
		*s = '\0';
		(void)mkdir(p, 0755);
		*s = '/';
	}
	(void)mkdir(p, 0755);
}

/* dir/<rel> holding text. */
static void
put(const char *dir, const char *rel, const char *text)
{
	char	p[1024];
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, rel);
	if ((f = fopen(p, "w")) != NULL) {
		(void)fputs(text, f);
		(void)fclose(f);
	}
}

/* A partition of disk under devices/, its class/block link. */
static void
part(const char *dir, const char *disk, const char *name, const char *pn)
{
	char	rel[256], to[256], link[1024];

	(void)snprintf(rel, sizeof(rel), "devices/%s/%s", disk, name);
	mk(dir, rel);
	if (pn != NULL) {
		(void)snprintf(rel, sizeof(rel), "devices/%s/%s/partition",
		    disk, name);
		put(dir, rel, "2\n");
		(void)snprintf(rel, sizeof(rel), "devices/%s/%s/uevent", disk,
		    name);
		(void)snprintf(to, sizeof(to), "MAJOR=259\nDEVNAME=%s\n%s",
		    name, pn);
		put(dir, rel, to);
	}
	(void)snprintf(to, sizeof(to), "../../devices/%s/%s", disk, name);
	(void)snprintf(link, sizeof(link), "%s/class/block/%s", dir, name);
	(void)symlink(to, link);
}

static void
test_find(void)
{
	char	dir[] = "/tmp/swappart.XXXXXX", sys[256], out[64], cmd[300];

	if (mkdtemp(dir) == NULL) {
		CHECK(0, "a directory of our own");
		return;
	}
	(void)snprintf(sys, sizeof(sys), "%s/class/block", dir);
	mk(dir, "class/block");
	/* nvme0n1: ESP, swap, swmdata; sda, another disk, its own swap. */
	part(dir, "nvme0n1", "nvme0n1", NULL);
	part(dir, "nvme0n1", "nvme0n1p1", "PARTNAME=EFI System\n");
	part(dir, "nvme0n1", "nvme0n1p2", "PARTNAME=swap\n");
	part(dir, "nvme0n1", "nvme0n1p3", "PARTN=3\nPARTNAME=swmdata\n");
	part(dir, "sda", "sda1", "PARTNAME=swap\n");
	CHECK(swap_part_find(sys, "/dev/nvme0n1p3", out, sizeof(out)) == 0 &&
	    strcmp(out, "/dev/nvme0n1p2") == 0,
	    "find: swmdata's disk's swap, not another disk's");
	CHECK(swap_part_find(sys, "/dev/sda1", out, sizeof(out)) == -1,
	    "find: a disk whose one swap is the part itself: none");
	CHECK(swap_part_find(sys, "/dev/nvme0n1p3", out, 8) == -1,
	    "find: a path past its buffer refused");
	CHECK(swap_part_find(sys, "/dev/nosuch", out, sizeof(out)) == -1 &&
	    swap_part_find(sys, "/dev/", out, sizeof(out)) == -1,
	    "find: no such partition, no name: none");
	/* A second partition named swap on the disk: none taken. */
	part(dir, "nvme0n1", "nvme0n1p4", "PARTNAME=swap\n");
	CHECK(swap_part_find(sys, "/dev/nvme0n1p3", out, sizeof(out)) == -1,
	    "find: two named swap: none taken");
	/* PARTNAME=swapx, and swap not on a line of its own: not swap. */
	put(dir, "devices/nvme0n1/nvme0n1p4/uevent", "PARTNAME=swapx\n");
	CHECK(swap_part_find(sys, "/dev/nvme0n1p3", out, sizeof(out)) == 0 &&
	    strcmp(out, "/dev/nvme0n1p2") == 0,
	    "find: a name that starts with swap is not it");
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	(void)system(cmd);
}

int
main(void)
{
	test_header();
	test_find();
	fprintf(stderr, "test_swap_part: %d/%d passed\n", tests - failures,
	    tests);
	return (failures != 0);
}
