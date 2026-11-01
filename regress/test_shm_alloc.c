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
 * Unit tests for scrotwmd SHM bump allocator with compaction.
 *
 * The allocator in scrotwmd/main.c is tightly coupled to wlroots types,
 * so this test reimplements the core algorithm (bump + compact) in
 * isolation and verifies the invariants that matter:
 *
 *  - Bump allocation returns sequential offsets.
 *  - Allocation fails when region is full.
 *  - Compaction reclaims space from freed/resized entries.
 *  - Compaction preserves pixel data (memmove, not memcpy).
 *  - After compaction, new allocations succeed.
 *  - Compaction with overlapping source/dest is safe.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include "tally.h"


/* --- Reimplemented allocator (mirrors scrotwmd/main.c logic) ------------- */

#define	TEST_REGION_SIZE	(1024ULL)	/* small for testing */
#define	MAX_SURFACES		16

struct test_surface {
	uint64_t	offset;
	uint64_t	len;
	int		mapped;
	int		id;
};

static uint8_t			region[TEST_REGION_SIZE];
static uint64_t			alloc_off;
static struct test_surface	surfaces[MAX_SURFACES];
static int			nsurfaces;

static void
test_reset(void)
{
	memset(region, 0, sizeof(region));
	memset(surfaces, 0, sizeof(surfaces));
	alloc_off = 0;
	nsurfaces = 0;
}

static void
shm_compact(void)
{
	uint64_t	new_off;
	int		i;

	new_off = 0;
	for (i = 0; i < nsurfaces; i++) {
		if (!surfaces[i].mapped || surfaces[i].len == 0)
			continue;

		if (new_off != surfaces[i].offset) {
			memmove(region + new_off,
			    region + surfaces[i].offset,
			    (size_t)surfaces[i].len);
			surfaces[i].offset = new_off;
		}
		new_off += surfaces[i].len;
	}
	alloc_off = new_off;
}

static uint64_t
shm_alloc(uint64_t len)
{
	uint64_t	off;

	if (len == 0)
		return (UINT64_MAX);

	if (alloc_off > TEST_REGION_SIZE)
		return (UINT64_MAX);

	/* Fast path. */
	if (len <= TEST_REGION_SIZE - alloc_off)
		goto alloc;

	/* Slow path: compact and retry. */
	shm_compact();
	if (len > TEST_REGION_SIZE - alloc_off)
		return (UINT64_MAX);

alloc:
	off = alloc_off;
	alloc_off += len;
	return (off);
}

static struct test_surface *
add_surface(int id, uint64_t len)
{
	struct test_surface	*s;
	uint64_t		 off;

	if (nsurfaces >= MAX_SURFACES)
		return (NULL);

	off = shm_alloc(len);
	if (off == UINT64_MAX)
		return (NULL);

	s = &surfaces[nsurfaces++];
	s->id = id;
	s->offset = off;
	s->len = len;
	s->mapped = 1;
	return (s);
}

/* --- Tests --------------------------------------------------------------- */

static void
test_bump_basic(void)
{
	uint64_t	a, b, c;

	printf("\n-- bump allocator basics --\n");
	test_reset();

	a = shm_alloc(100);
	tally_check(a == 0, "first alloc at offset 0");

	b = shm_alloc(200);
	tally_check(b == 100, "second alloc at offset 100");

	c = shm_alloc(50);
	tally_check(c == 300, "third alloc at offset 300");

	tally_check(alloc_off == 350, "bump pointer at 350");
}

static void
test_bump_exhaustion(void)
{
	struct test_surface	*s;
	uint64_t		 b;

	printf("\n-- bump exhaustion --\n");
	test_reset();

	/* Use add_surface so the allocation is tracked as mapped. */
	s = add_surface(1, TEST_REGION_SIZE);
	tally_check(s != NULL, "alloc entire region succeeds");
	tally_check(alloc_off == TEST_REGION_SIZE, "bump at region end");

	/* Compact can't help — the mapped surface fills the region. */
	b = shm_alloc(1);
	tally_check(b == UINT64_MAX, "alloc 1 more byte fails");
}

static void
test_bump_zero(void)
{
	uint64_t	a;

	printf("\n-- zero-length alloc --\n");
	test_reset();

	a = shm_alloc(0);
	tally_check(a == UINT64_MAX, "zero-length alloc returns UINT64_MAX");
	tally_check(alloc_off == 0, "bump pointer unchanged");
}

static void
test_compact_basic(void)
{
	struct test_surface	*s1, *s2;

	printf("\n-- compact basic --\n");
	test_reset();

	/* Allocate two surfaces. */
	s1 = add_surface(1, 200);
	tally_check(s1 != NULL, "surface 1 allocated");
	s2 = add_surface(2, 200);
	tally_check(s2 != NULL, "surface 2 allocated");

	tally_check(alloc_off == 400, "bump at 400 after two allocs");

	/* Unmap surface 1 (simulate destroy). */
	s1->mapped = 0;

	/* Compact should reclaim s1's space. */
	shm_compact();
	tally_check(alloc_off == 200, "bump at 200 after compact");
	tally_check(s2->offset == 0, "surface 2 moved to offset 0");
}

static void
test_compact_preserves_data(void)
{
	struct test_surface	*s1, *s2, *s3;

	printf("\n-- compact preserves pixel data --\n");
	test_reset();

	s1 = add_surface(1, 100);
	s2 = add_surface(2, 100);
	s3 = add_surface(3, 100);

	/* Fill with recognizable patterns. */
	memset(region + s1->offset, 0xAA, 100);
	memset(region + s2->offset, 0xBB, 100);
	memset(region + s3->offset, 0xCC, 100);

	/* Kill the middle surface. */
	s2->mapped = 0;

	shm_compact();

	tally_check(alloc_off == 200, "compacted to 200 bytes");
	tally_check(s1->offset == 0, "s1 still at 0");
	tally_check(s3->offset == 100, "s3 moved to 100");

	/* Verify data integrity. */
	tally_check(region[0] == 0xAA, "s1 data intact (byte 0)");
	tally_check(region[99] == 0xAA, "s1 data intact (byte 99)");
	tally_check(region[100] == 0xCC, "s3 data intact (byte 0)");
	tally_check(region[199] == 0xCC, "s3 data intact (byte 99)");
}

static void
test_compact_enables_alloc(void)
{
	struct test_surface	*s1;
	uint64_t		 off;

	printf("\n-- compact enables new allocation --\n");
	test_reset();

	/* Fill almost all the region. */
	s1 = add_surface(1, 400);
	(void)add_surface(2, 400);
	(void)add_surface(3, 200);
	tally_check(alloc_off == 1000, "region nearly full at 1000");

	/* Can't fit 100 more. */
	off = shm_alloc(100);
	/*
	 * This should succeed because shm_alloc compacts internally:
	 * all three surfaces are still mapped, so compact does nothing,
	 * and 24 bytes remain.  100 > 24, so it fails.
	 */
	tally_check(off == UINT64_MAX,
	    "100 bytes with all mapped fails (24 free)");

	/* Unmap s1 (400 bytes freed). */
	s1->mapped = 0;

	/* Now alloc 100 — compact should reclaim s1's space. */
	off = shm_alloc(100);
	tally_check(off != UINT64_MAX,
	    "100 bytes after unmap+compact succeeds");
	tally_check(alloc_off == 700, "bump at 700 (600 live + 100 new)");
}

static void
test_compact_resize_pattern(void)
{
	struct test_surface	*s;
	uint64_t		 off;

	printf("\n-- compact handles resize pattern --\n");
	test_reset();

	/*
	 * Simulate the real failure: surface resizes repeatedly,
	 * each time abandoning old allocation.
	 */
	s = add_surface(1, 100);
	tally_check(s != NULL, "initial 100-byte alloc");
	memset(region + s->offset, 0x11, 100);

	/* "Resize" to 200: allocate new, abandon old by updating offset. */
	off = shm_alloc(200);
	tally_check(off != UINT64_MAX, "resize to 200");
	memcpy(region + off, region + s->offset, 100);  /* copy old pixels */
	memset(region + off + 100, 0x22, 100);  /* new pixels */
	s->offset = off;
	s->len = 200;

	/* "Resize" to 300. */
	off = shm_alloc(300);
	tally_check(off != UINT64_MAX, "resize to 300");
	memcpy(region + off, region + s->offset, 200);
	memset(region + off + 200, 0x33, 100);
	s->offset = off;
	s->len = 300;

	/* Now bump is at 100+200+300=600.  Resize to 500 — only 424 free. */
	off = shm_alloc(500);
	/*
	 * shm_alloc will try compact first.  Only s (300 bytes at offset 300)
	 * is mapped.  Compact moves it to offset 0, leaving 724 free.
	 * 500 <= 724, so it succeeds.
	 */
	tally_check(off != UINT64_MAX, "resize to 500 after compact succeeds");

	/* Verify the old data survived compaction. */
	tally_check(region[0] == 0x11, "original pixels survived compact");
	tally_check(region[100] == 0x22, "resize 1 pixels survived compact");
	tally_check(region[200] == 0x33, "resize 2 pixels survived compact");
}

static void
test_compact_all_unmapped(void)
{
	printf("\n-- compact with all unmapped --\n");
	test_reset();

	add_surface(1, 300);
	add_surface(2, 300);
	add_surface(3, 300);
	tally_check(alloc_off == 900, "900 bytes used");

	/* Unmap all. */
	surfaces[0].mapped = 0;
	surfaces[1].mapped = 0;
	surfaces[2].mapped = 0;

	shm_compact();
	tally_check(alloc_off == 0, "everything reclaimed");
}

static void
test_compact_empty(void)
{
	printf("\n-- compact with no surfaces --\n");
	test_reset();

	shm_compact();
	tally_check(alloc_off == 0, "compact on empty is no-op");
}

static void
test_compact_no_gaps(void)
{
	struct test_surface	*s1, *s2;

	printf("\n-- compact with no gaps (all contiguous) --\n");
	test_reset();

	s1 = add_surface(1, 200);
	s2 = add_surface(2, 200);

	shm_compact();
	tally_check(alloc_off == 400, "no change when contiguous");
	tally_check(s1->offset == 0, "s1 unchanged");
	tally_check(s2->offset == 200, "s2 unchanged");
}

static void
test_compact_adjacent_overlap(void)
{
	struct test_surface	*s1, *s2, *s3;

	printf("\n-- compact with adjacent surfaces (memmove safety) --\n");
	test_reset();

	/*
	 * s1 at 0, s2 at 100, s3 at 200.
	 * Unmap s1.  s2 must move from 100 to 0, s3 from 200 to 100.
	 * s2's source [100,200) overlaps s3's dest [100,200) — must
	 * use memmove, not memcpy.
	 */
	s1 = add_surface(1, 100);
	s2 = add_surface(2, 100);
	s3 = add_surface(3, 100);

	memset(region + s1->offset, 0xAA, 100);
	memset(region + s2->offset, 0xBB, 100);
	memset(region + s3->offset, 0xCC, 100);

	s1->mapped = 0;
	shm_compact();

	tally_check(s2->offset == 0, "s2 at 0");
	tally_check(s3->offset == 100, "s3 at 100");
	tally_check(region[0] == 0xBB, "s2 data correct after overlap move");
	tally_check(region[50] == 0xBB, "s2 data correct mid-range");
	tally_check(region[100] == 0xCC, "s3 data correct after overlap move");
	tally_check(region[150] == 0xCC, "s3 data correct mid-range");
}

static void
test_genuinely_full(void)
{
	uint64_t	off;

	printf("\n-- genuinely full (compact can't help) --\n");
	test_reset();

	/* Fill with one mapped surface. */
	add_surface(1, TEST_REGION_SIZE);
	tally_check(alloc_off == TEST_REGION_SIZE, "region completely full");

	/* Try to alloc 1 byte — compact runs but can't free anything. */
	off = shm_alloc(1);
	tally_check(off == UINT64_MAX, "alloc fails when truly full");
}

/* --- spawn tracking ------------------------------------------------------ */

/*
 * Spawn tracking is simpler — just a linear array with find/remove.
 * Reimplement the core logic here.
 */

#define	TRACK_MAX	8

struct track_entry {
	int	pid;
	int	fd;
	char	cmd[64];
};

static struct track_entry	track[TRACK_MAX];
static int			track_count;

static struct track_entry *
track_find(int pid)
{
	int	i;

	for (i = 0; i < track_count; i++) {
		if (track[i].pid == pid)
			return (&track[i]);
	}
	return (NULL);
}

static void
track_remove(int pid)
{
	struct track_entry	*t;
	int			 last;

	t = track_find(pid);
	if (t == NULL)
		return;

	last = track_count - 1;
	if (t != &track[last])
		*t = track[last];
	track_count--;
}

static void
track_add(int pid, const char *cmd)
{
	struct track_entry	*t;

	if (track_count >= TRACK_MAX)
		return;
	t = &track[track_count++];
	t->pid = pid;
	t->fd = -1;
	strlcpy(t->cmd, cmd, sizeof(t->cmd));
}

static void
test_track_find_empty(void)
{
	printf("\n-- spawn track: find in empty table --\n");
	track_count = 0;

	tally_check(track_find(42) == NULL, "find in empty returns NULL");
}

static void
test_track_find_present(void)
{
	struct track_entry	*t;

	printf("\n-- spawn track: find present entry --\n");
	track_count = 0;
	track_add(100, "foot");
	track_add(200, "chromium");
	track_add(300, "firefox");

	t = track_find(200);
	tally_check(t != NULL, "find 200 succeeds");
	tally_check(t->pid == 200, "correct pid");
	tally_check(strcmp(t->cmd, "chromium") == 0, "correct cmd");
}

static void
test_track_find_absent(void)
{
	printf("\n-- spawn track: find absent entry --\n");
	track_count = 0;
	track_add(100, "foot");

	tally_check(track_find(999) == NULL, "find absent returns NULL");
}

static void
test_track_remove_middle(void)
{
	printf("\n-- spawn track: remove middle entry --\n");
	track_count = 0;
	track_add(100, "foot");
	track_add(200, "chromium");
	track_add(300, "firefox");

	track_remove(200);
	tally_check(track_count == 2, "count decremented");
	tally_check(track_find(200) == NULL, "removed entry gone");
	tally_check(track_find(100) != NULL, "entry 100 still present");
	tally_check(track_find(300) != NULL, "entry 300 still present");
}

static void
test_track_remove_last(void)
{
	printf("\n-- spawn track: remove last entry --\n");
	track_count = 0;
	track_add(100, "foot");
	track_add(200, "chromium");

	track_remove(200);
	tally_check(track_count == 1, "count decremented");
	tally_check(track_find(200) == NULL, "removed entry gone");
	tally_check(track_find(100) != NULL, "entry 100 still present");
}

static void
test_track_remove_only(void)
{
	printf("\n-- spawn track: remove only entry --\n");
	track_count = 0;
	track_add(100, "foot");

	track_remove(100);
	tally_check(track_count == 0, "table empty");
	tally_check(track_find(100) == NULL, "removed entry gone");
}

static void
test_track_remove_absent(void)
{
	printf("\n-- spawn track: remove absent entry --\n");
	track_count = 0;
	track_add(100, "foot");

	track_remove(999);
	tally_check(track_count == 1, "count unchanged");
	tally_check(track_find(100) != NULL, "existing entry unaffected");
}

static void
test_track_full(void)
{
	int	i;

	printf("\n-- spawn track: table full --\n");
	track_count = 0;
	for (i = 0; i < TRACK_MAX; i++)
		track_add(i + 1, "app");

	tally_check(track_count == TRACK_MAX, "table full");

	/* Adding one more should be silently ignored. */
	track_add(999, "overflow");
	tally_check(track_count == TRACK_MAX, "count unchanged after overflow");
	tally_check(track_find(999) == NULL, "overflow entry not present");
}

/* --- line buffer --------------------------------------------------------- */

/*
 * The spawn output handler buffers data and logs complete lines.
 * This tests the line splitting algorithm in isolation.
 *
 * The real handler calls wlr_log for each line; we simulate it by
 * collecting lines into an array.
 */

#define	LINE_BUFSZ	256
#define	MAX_LINES	32

static char	linebuf[LINE_BUFSZ];
static size_t	linebuf_len;
static char	logged_lines[MAX_LINES][LINE_BUFSZ];
static int	logged_count;

static void
log_line(const char *prefix, const char *line)
{
	(void)prefix;
	if (logged_count < MAX_LINES)
		strlcpy(logged_lines[logged_count++], line, LINE_BUFSZ);
}

/*
 * Simulate what spawn_output_handler does: append data to buffer,
 * extract and log complete lines, shift remainder to front.
 */
static void
feed_data(const char *data, size_t len)
{
	char	*p, *nl;
	size_t	 avail;

	avail = sizeof(linebuf) - linebuf_len - 1;
	if (len > avail)
		len = avail;

	memcpy(linebuf + linebuf_len, data, len);
	linebuf_len += len;
	linebuf[linebuf_len] = '\0';

	/* Extract complete lines. */
	p = linebuf;
	while ((nl = strchr(p, '\n')) != NULL) {
		*nl = '\0';
		log_line("test", p);
		p = nl + 1;
	}

	/* Shift remainder. */
	if (p != linebuf) {
		linebuf_len = strlen(p);
		memmove(linebuf, p, linebuf_len);
	}

	/* Buffer full with no newlines — flush. */
	if (linebuf_len >= sizeof(linebuf) - 2) {
		linebuf[linebuf_len] = '\0';
		log_line("test", linebuf);
		linebuf_len = 0;
	}
}

static void
linebuf_reset(void)
{
	memset(linebuf, 0, sizeof(linebuf));
	linebuf_len = 0;
	memset(logged_lines, 0, sizeof(logged_lines));
	logged_count = 0;
}

static void
test_line_complete(void)
{
	printf("\n-- line buffer: complete line --\n");
	linebuf_reset();

	feed_data("hello world\n", 12);
	tally_check(logged_count == 1, "one line logged");
	tally_check(strcmp(logged_lines[0], "hello world") == 0,
	    "correct content");
	tally_check(linebuf_len == 0, "buffer empty after complete line");
}

static void
test_line_multiple(void)
{
	printf("\n-- line buffer: multiple lines at once --\n");
	linebuf_reset();

	feed_data("line1\nline2\nline3\n", 18);
	tally_check(logged_count == 3, "three lines logged");
	tally_check(strcmp(logged_lines[0], "line1") == 0, "line 1 correct");
	tally_check(strcmp(logged_lines[1], "line2") == 0, "line 2 correct");
	tally_check(strcmp(logged_lines[2], "line3") == 0, "line 3 correct");
}

static void
test_line_partial(void)
{
	printf("\n-- line buffer: partial line buffered --\n");
	linebuf_reset();

	feed_data("partial", 7);
	tally_check(logged_count == 0, "nothing logged yet");
	tally_check(linebuf_len == 7, "7 bytes buffered");

	feed_data(" data\n", 6);
	tally_check(logged_count == 1, "line completed");
	tally_check(strcmp(logged_lines[0], "partial data") == 0,
	    "assembled correctly");
	tally_check(linebuf_len == 0, "buffer drained");
}

static void
test_line_split_across_reads(void)
{
	printf("\n-- line buffer: line split across 3 reads --\n");
	linebuf_reset();

	feed_data("he", 2);
	tally_check(logged_count == 0, "nothing after 'he'");
	feed_data("ll", 2);
	tally_check(logged_count == 0, "nothing after 'hell'");
	feed_data("o\n", 2);
	tally_check(logged_count == 1, "line complete after newline");
	tally_check(strcmp(logged_lines[0], "hello") == 0,
	    "reassembled correctly");
}

static void
test_line_trailing_partial(void)
{
	printf("\n-- line buffer: complete + trailing partial --\n");
	linebuf_reset();

	feed_data("done\nleft", 9);
	tally_check(logged_count == 1, "one complete line");
	tally_check(strcmp(logged_lines[0], "done") == 0,
	    "complete line correct");
	tally_check(linebuf_len == 4, "4 bytes remaining");
	tally_check(memcmp(linebuf, "left", 4) == 0, "remainder is 'left'");
}

static void
test_line_empty_lines(void)
{
	printf("\n-- line buffer: empty lines --\n");
	linebuf_reset();

	feed_data("\n\ndata\n\n", 8);
	tally_check(logged_count == 4,
	    "four lines (two empty, one data, one empty)");
	tally_check(strcmp(logged_lines[0], "") == 0, "first empty");
	tally_check(strcmp(logged_lines[1], "") == 0, "second empty");
	tally_check(strcmp(logged_lines[2], "data") == 0, "data line");
	tally_check(strcmp(logged_lines[3], "") == 0, "trailing empty");
}

/* --- main ---------------------------------------------------------------- */

int
main(void)
{
	tally_unplanned();
	printf("--- test_shm_alloc ---\n");

	/* SHM allocator tests. */
	test_bump_basic();
	test_bump_exhaustion();
	test_bump_zero();
	test_compact_basic();
	test_compact_preserves_data();
	test_compact_enables_alloc();
	test_compact_resize_pattern();
	test_compact_all_unmapped();
	test_compact_empty();
	test_compact_no_gaps();
	test_compact_adjacent_overlap();
	test_genuinely_full();

	/* Spawn tracking tests. */
	test_track_find_empty();
	test_track_find_present();
	test_track_find_absent();
	test_track_remove_middle();
	test_track_remove_last();
	test_track_remove_only();
	test_track_remove_absent();
	test_track_full();

	/* Line buffer tests. */
	test_line_complete();
	test_line_multiple();
	test_line_partial();
	test_line_split_across_reads();
	test_line_trailing_partial();
	test_line_empty_lines();

	return (tally_done());
}
