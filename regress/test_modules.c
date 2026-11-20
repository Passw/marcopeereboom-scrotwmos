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
 * make guestrd writes every line with a newline, which is why the bug
 * this proves against (the last byte of an unterminated last line
 * dropped) never showed in a boot.
 */

#include "kernel/modules.h"
#include "tally.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


/*
 * The seal on a fake proc: the knob written 1, a kernel with no knob
 * (no loader) ENOENT.
 */
static void
seal(void)
{
	char	top[64], path[128], got[8];
	ssize_t	n = -1;
	int	proc, fd, r, e;

	(void)snprintf(top, sizeof(top), "%s/swmmod.XXXXXX",
	    getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
	if (mkdtemp(top) == NULL ||
	    (proc = open(top, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		tally_check(0, "seal: a temporary proc");
		return;
	}
	errno = 0;
	r = modules_seal(proc);
	e = errno;
	tally_check(r == -1 && e == ENOENT,
	    "seal: no knob (no loader): -1, ENOENT (%d, %d)", r, e);
	(void)snprintf(path, sizeof(path), "%s/sys", top);
	(void)mkdir(path, 0755);
	(void)snprintf(path, sizeof(path), "%s/sys/kernel", top);
	(void)mkdir(path, 0755);
	(void)snprintf(path, sizeof(path), "%s/sys/kernel/modules_disabled",
	    top);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0) {
		(void)write(fd, "0\n", 2);
		(void)close(fd);
	}
	r = modules_seal(proc);
	if ((fd = open(path, O_RDONLY)) >= 0) {
		n = read(fd, got, sizeof(got));
		(void)close(fd);
	}
	tally_check(r == 0 && n == 2 && memcmp(got, "1\n", 2) == 0,
	    "seal: the knob written 1 (%d, %zd)", r, n);
	(void)close(proc);
	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/sys/kernel", top);
	(void)rmdir(path);
	(void)snprintf(path, sizeof(path), "%s/sys", top);
	(void)rmdir(path);
	(void)rmdir(top);
}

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

	tally_plan(12);
	fprintf(stderr, "--- test_modules ---\n");

	n = parse("a/b.ko\nc/d.ko\n", buf, sizeof(buf), path, MODULES_MAX,
	    &over);
	tally_check(n == 2 && over == 0 && strcmp(path[0], "a/b.ko") == 0 &&
	    strcmp(path[1], "c/d.ko") == 0,
	    "two lines with a final newline: two whole paths");

	n = parse("a/b.ko\nc/d.ko", buf, sizeof(buf), path, MODULES_MAX,
	    &over);
	tally_check(n == 2 && over == 0 && strcmp(path[0], "a/b.ko") == 0 &&
	    strcmp(path[1], "c/d.ko") == 0,
	    "no final newline: the last path keeps its last byte");

	n = parse("virtio.ko", buf, sizeof(buf), path, MODULES_MAX, &over);
	tally_check(n == 1 && strcmp(path[0], "virtio.ko") == 0,
	    "one line, no newline: whole");

	n = parse("virtio.ko\n", buf, sizeof(buf), path, MODULES_MAX, &over);
	tally_check(n == 1 && strcmp(path[0], "virtio.ko") == 0,
	    "one line with a newline: whole");

	n = parse("x", buf, sizeof(buf), path, MODULES_MAX, &over);
	tally_check(n == 1 && strcmp(path[0], "x") == 0,
	    "a one-character last line is not lost");

	n = parse("", buf, sizeof(buf), path, MODULES_MAX, &over);
	tally_check(n == 0 && over == 0, "an empty list is empty");

	n = parse("\n\n\n", buf, sizeof(buf), path, MODULES_MAX, &over);
	tally_check(n == 0 && over == 0, "only newlines is empty");

	n = parse("\na.ko\n\n\nb.ko\n\n", buf, sizeof(buf), path, MODULES_MAX,
	    &over);
	tally_check(n == 2 && strcmp(path[0], "a.ko") == 0 &&
	    strcmp(path[1], "b.ko") == 0,
	    "blank lines between and around entries are skipped");

	n = parse("a.ko\nb.ko\nc.ko\n", buf, sizeof(buf), path, 2, &over);
	tally_check(n == 2 && over == 1 && strcmp(path[1], "b.ko") == 0,
	    "more lines than the agent honours: the first max, and the "
	    "overflow counted");

	long_list[0] = '\0';
	for (i = 0; i < MODULES_MAX + 3; i++) {
		char	one[32];

		snprintf(one, sizeof(one), "m%d.ko\n", i);
		(void)strlcat(long_list, one, sizeof(long_list));
	}
	n = parse(long_list, buf, sizeof(buf), path, MODULES_MAX, &over);
	tally_check(n == MODULES_MAX && over == 3 &&
	    strcmp(path[MODULES_MAX - 1], "m31.ko") == 0,
	    "MODULES_MAX + 3 lines: MODULES_MAX paths, three over");

	seal();
	return (tally_done());
}
