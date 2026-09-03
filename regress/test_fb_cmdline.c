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
 * The guest's command-line parser.
 *
 * This is the one input the agent gets that did not come from us, so
 * the cases here are mostly refusals.  Each of them is a mistake the
 * parser made at some point and would make again if the check that
 * caught it were removed.
 */

#include "kernel/fb_cmdline.h"

#include <stdio.h>
#include <string.h>

static int	tests, failures;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		failures++;
		printf("  FAIL: %s\n", what);
	}
}

int
main(void)
{
	static const struct {
		const char	*line;
		const char	*why;
	} bad[] = {
	    { NULL,				"a NULL line" },
	    { "",				"an empty line" },
	    { "console=ttyS0",			"a line without the token" },
	    { "notswm_fb=16K@0x1000",		"the token as a suffix of another" },
	    { "init=/bin/shswm_fb=16K@0x1000",	"the token glued to a value" },
	    { "swm_fb=",			"the token with nothing after it" },
	    { "swm_fb=0K@0x1000",		"a zero-sized window" },
	    { "swm_fb=16@0x1000",		"a size missing its unit" },
	    { "swm_fb=16K0x1000",		"a size missing the separator" },
	    { "swm_fb=16K@1000",		"an address missing its base" },
	    { "swm_fb=16K@0x0",			"an address of zero" },
	    { "swm_fb=16K@0x1001",		"an unaligned address" },
	    { "swm_fb=abcK@0x1000",		"a non-numeric size" },
	    { "swm_fb=16K@0xzzzz",		"a non-numeric address" },
	    { "swm_fb=99999999K@0x1000",	"a window larger than we allow" },
	    { "swm_fb=18014398509481984K@0x1000",
	      "a size chosen to overflow the multiply" },
	    { "swm_fb=16K@0x1000junk",		"trailing junk on the token" },
	};
	uint64_t	base, size;
	size_t		i;
	int		ok = 1;

	printf("--- test_fb_cmdline ---\n");

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		base = size = 0;
		if (fb_cmdline_parse(bad[i].line, &base, &size) == 0) {
			printf("    accepted: %s (%s)\n",
			    bad[i].line == NULL ? "(null)" : bad[i].line,
			    bad[i].why);
			ok = 0;
		}
	}
	check(ok, "every malformed command line is refused");

	/* The shapes that must work, including the real one. */
	base = size = 0;
	check(fb_cmdline_parse("swm_fb=16384K@0xe0000000", &base, &size) == 0 &&
	    base == 0xe0000000ULL && size == 16384ULL * 1024,
	    "the line the VMM actually writes is accepted");

	base = size = 0;
	check(fb_cmdline_parse(
	    "console=ttyS0 virtio_mmio.device=4K@0xd0000000:5 "
	    "swm_fb=16384K@0xe0000000", &base, &size) == 0 &&
	    base == 0xe0000000ULL,
	    "it is found among the other parameters");

	base = size = 0;
	check(fb_cmdline_parse("swm_fb=4K@0x1000 console=ttyS0",
	    &base, &size) == 0 && size == 4096,
	    "a parameter that is not last still parses");

	base = size = 0;
	check(fb_cmdline_parse(
	    "console=ttyS0 virtio_mmio.device=4K@0xd0000000:5 "
	    "virtio_mmio.device=4K@0xd0001000:6 swm_fb=16384K@0xe0000000",
	    &base, &size) == 0 && base == 0xe0000000ULL,
	    "the line with a disk on it is accepted");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
