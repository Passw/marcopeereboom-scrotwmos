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
 * test_count — the guest's boot count file, handed every wrong shape
 * a guest that owns its disk could leave at the path: a fifo that
 * would block PID 1 for ever, a link that would read or clobber
 * another file, a directory, text that is not a number.  Each is
 * worth 0 on read and a refusal on write, and none of it blocks.
 * The whole run sits under a watchdog.
 */

#include "kernel/count.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	20

static int	failures;
static int	tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond) {
		printf("  PASS: %s\n", what);
	} else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

static void
put(const char *path, const char *text)
{
	FILE	*f;

	f = fopen(path, "w");
	if (f == NULL)
		err(1, "fopen %s", path);
	if (fputs(text, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);
}

static int
holds(const char *path, const char *text)
{
	char	buf[64];
	FILE	*f;
	size_t	n;

	f = fopen(path, "r");
	if (f == NULL)
		return (0);
	n = fread(buf, 1, sizeof(buf) - 1, f);
	(void)fclose(f);
	buf[n] = '\0';
	return (strcmp(buf, text) == 0);
}

int
main(void)
{
	static const struct {
		const char	*text;
		unsigned long	 want;
		const char	*what;
	} texts[] = {
		{ "7\n", 7, "seven and a newline is seven" },
		{ "7", 7, "seven alone is seven" },
		{ "0\n", 0, "zero is zero" },
		{ "-1\n", 0, "a negative number is nothing" },
		{ "12x\n", 0, "trailing junk is nothing" },
		{ "7\n8\n", 0, "a second line is nothing" },
		{ " 7\n", 0, "a leading space is nothing" },
		{ "+7\n", 0, "a sign is nothing" },
		{ "0x10\n", 0, "hex is nothing" },
		{ "", 0, "an empty file is nothing" },
		{ "\n", 0, "a bare newline is nothing" },
		{ "99999999999999999999999999\n", 0,
		    "a number that overflows is nothing" },
		{ "18446744073709551615\n", ULONG_MAX,
		    "the largest count is itself" },
	};
	char	dir[] = "/tmp/count-XXXXXX";
	char	path[PATH_MAX], other[PATH_MAX];
	size_t	i;

	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);
	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	snprintf(path, sizeof(path), "%s/swm-boot", dir);
	snprintf(other, sizeof(other), "%s/other", dir);

	printf("--- test_count ---\n");
	check(count_read(path) == 0, "a missing file is nothing");
	for (i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
		put(path, texts[i].text);
		check(count_read(path) == texts[i].want, texts[i].what);
	}
	unlink(path);

	/* The shapes a hostile disk can put at the path. */
	if (mkfifo(path, 0644) != 0)
		err(1, "mkfifo");
	check(count_read(path) == 0, "a fifo is nothing, and does not block");
	check(count_write(path, 1) == -1, "a fifo is not written");
	unlink(path);

	put(other, "7\n");
	if (symlink(other, path) != 0)
		err(1, "symlink");
	check(count_read(path) == 0, "a link to a file is nothing");
	check(count_write(path, 9) == -1 && holds(other, "7\n"),
	    "a link is not followed on write, its target untouched");
	unlink(path);

	if (mkdir(path, 0755) != 0)
		err(1, "mkdir");
	check(count_read(path) == 0, "a directory is nothing");
	check(count_write(path, 1) == -1, "a directory is not written");
	rmdir(path);

	/* The round trip the guest makes on every boot. */
	check(count_write(path, 41) == 0 && holds(path, "41\n"),
	    "a count is written as its number and a newline");
	check(count_read(path) == 41, "and read back");
	check(count_write(path, count_read(path) + 1) == 0 &&
	    count_read(path) == 42, "and bumped");
	unlink(path);
	unlink(other);
	rmdir(dir);

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
