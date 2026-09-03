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
 * test_modules — the agent's module-list parser, on every shape of
 * list: with and without a final newline, blank lines, an empty list,
 * one-character lines, and more lines than the agent will honour.
 * mkguestrd writes every line with a newline, which is why the bug
 * this proves against (the last byte of an unterminated last line
 * dropped) never showed in a boot.
 */

#include "kernel/modules.h"

#include <stdio.h>
#include <string.h>

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

/* Parse a copy of s; the caller reads path[] and the counts. */
static int
parse(const char *s, char *buf, size_t len, char **path, int max, int *over)
{
	snprintf(buf, len, "%s", s);
	return (modules_parse(buf, path, max, over));
}

int
main(void)
{
	char	buf[4096], long_list[4096];
	char	*path[MODULES_MAX + 1];
	int	n, over, i;

	fprintf(stderr, "--- test_modules ---\n");

	n = parse("a/b.ko\nc/d.ko\n", buf, sizeof(buf), path, MODULES_MAX,
	    &over);
	CHECK(n == 2 && over == 0 && strcmp(path[0], "a/b.ko") == 0 &&
	    strcmp(path[1], "c/d.ko") == 0,
	    "two lines with a final newline: two whole paths");

	n = parse("a/b.ko\nc/d.ko", buf, sizeof(buf), path, MODULES_MAX,
	    &over);
	CHECK(n == 2 && over == 0 && strcmp(path[0], "a/b.ko") == 0 &&
	    strcmp(path[1], "c/d.ko") == 0,
	    "no final newline: the last path keeps its last byte");

	n = parse("virtio.ko", buf, sizeof(buf), path, MODULES_MAX, &over);
	CHECK(n == 1 && strcmp(path[0], "virtio.ko") == 0,
	    "one line, no newline: whole");

	n = parse("virtio.ko\n", buf, sizeof(buf), path, MODULES_MAX, &over);
	CHECK(n == 1 && strcmp(path[0], "virtio.ko") == 0,
	    "one line with a newline: whole");

	n = parse("x", buf, sizeof(buf), path, MODULES_MAX, &over);
	CHECK(n == 1 && strcmp(path[0], "x") == 0,
	    "a one-character last line is not lost");

	n = parse("", buf, sizeof(buf), path, MODULES_MAX, &over);
	CHECK(n == 0 && over == 0, "an empty list is empty");

	n = parse("\n\n\n", buf, sizeof(buf), path, MODULES_MAX, &over);
	CHECK(n == 0 && over == 0, "only newlines is empty");

	n = parse("\na.ko\n\n\nb.ko\n\n", buf, sizeof(buf), path, MODULES_MAX,
	    &over);
	CHECK(n == 2 && strcmp(path[0], "a.ko") == 0 &&
	    strcmp(path[1], "b.ko") == 0,
	    "blank lines between and around entries are skipped");

	n = parse("a.ko\nb.ko\nc.ko\n", buf, sizeof(buf), path, 2, &over);
	CHECK(n == 2 && over == 1 && strcmp(path[1], "b.ko") == 0,
	    "more lines than the agent honours: the first max, and the "
	    "overflow counted");

	long_list[0] = '\0';
	for (i = 0; i < MODULES_MAX + 3; i++) {
		char	one[32];

		snprintf(one, sizeof(one), "m%d.ko\n", i);
		strcat(long_list, one);
	}
	n = parse(long_list, buf, sizeof(buf), path, MODULES_MAX, &over);
	CHECK(n == MODULES_MAX && over == 3 &&
	    strcmp(path[MODULES_MAX - 1], "m31.ko") == 0,
	    "MODULES_MAX + 3 lines: MODULES_MAX paths, three over");

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
