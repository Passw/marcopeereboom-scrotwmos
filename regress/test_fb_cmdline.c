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
	    { "swm_fb=65537K@0x1000",		"a window one KiB past the region" },
	    { "swm_fb=18014398509481984K@0x1000",
	      "a size chosen to overflow the multiply" },
	    { "swm_fb=16K@0x1000junk",		"trailing junk on the token" },
	    { "swm_fb=16K@0x-1000",		"a signed address" },
	    { "swm_fb=16K@0x+1000",		"an address with a plus" },
	    { "swm_fb=16K@0x 1000",		"an address behind a space" },
	    { "swm_fb=-16K@0x1000",		"a signed size" },
	    { "swm_fb=+16K@0x1000",		"a size with a plus" },
	    { "swm_fb= 16K@0x1000",		"a size behind a space" },
	};
	static const struct {
		const char	*line;
		const char	*why;
	} bad_user[] = {
	    { NULL,				"a NULL line" },
	    { "",				"an empty line" },
	    { "swm_user=",			"the token with nothing after it" },
	    { "swm_user=vm1",			"a name with no ids" },
	    { "swm_user=vm1:824231",		"a name with one id" },
	    { "swm_user=vm1:0:1000",		"a uid of zero" },
	    { "swm_user=vm1:824231:0",	"a gid of zero" },
	    { "swm_user=vm1:-1:1000",		"a negative uid" },
	    { "swm_user=vm1:+1000:1000",	"a signed uid" },
	    { "swm_user=vm1: 1000:1000",	"a uid after a space" },
	    { "swm_user=vm1:4294967295:1000",	"the no-user uid" },
	    { "swm_user=vm1:99999999999:1000",	"a uid past 32 bits" },
	    { "swm_user=vm1:1000:1000",		"a uid the volume's passwd could know" },
	    { "swm_user=vm1:524287:524288",	"a uid one below the folds" },
	    { "swm_user=vm1:524288:1048576",	"a gid one past the folds" },
	    { "swm_user=vm1:824231:824231x",	"trailing junk on the gid" },
	    { "swm_user=vm1:824231:824231:1",	"a fourth field" },
	    { "swm_user=:1000:1000",		"an empty name" },
	    { "swm_user=a/b:1000:1000",		"a slash in the name" },
	    { "swm_user=..:1000:1000",		"a traversal as the name" },
	    { "swm_user=.x:1000:1000",		"a hidden name" },
	    { "swm_user=-x:1000:1000",		"a name that is an option" },
	    { "swm_user=a b:1000:1000",		"a space in the name" },
	    { "swm_user=abcdefghijklmnopqrstuvwxyz0123456:1000:1000",
	      "a name of 33 bytes" },
	    { "notswm_user=vm1:1000:1000",	"the token as a suffix of another" },
	    { "init=/bin/shswm_user=vm1:1000:1000",
	      "the token glued to a value" },
	};
	char		user[SESSION_USER_MAX + 1];
	uint64_t	base, size;
	uint32_t	uid, gid;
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
	check(fb_cmdline_parse("swm_fb=65536K@0xe0000000", &base, &size) == 0 &&
	    base == 0xe0000000ULL && size == 65536ULL * 1024 &&
	    size == BUS_SHM_REGION_SIZE,
	    "the token alone is accepted, at exactly the region's size");

	base = size = 0;
	check(fb_cmdline_parse("console=ttyS0 panic=-1 swm_fb=65536K@0xe0000000",
	    &base, &size) == 0 && base == 0xe0000000ULL,
	    "the whole line the VMM writes today");

	base = size = 0;
	check(fb_cmdline_parse("swm_fb=4K@0x1000 console=ttyS0",
	    &base, &size) == 0 && size == 4096,
	    "a parameter that is not last still parses");

	/* The user token: the launcher's fold of the session's name. */
	ok = 1;
	for (i = 0; i < sizeof(bad_user) / sizeof(bad_user[0]); i++) {
		uid = gid = 0;
		if (user_cmdline_parse(bad_user[i].line, user, sizeof(user),
		    &uid, &gid) == 0) {
			printf("    accepted: %s (%s)\n",
			    bad_user[i].line == NULL ? "(null)" :
			    bad_user[i].line, bad_user[i].why);
			ok = 0;
		}
	}
	check(ok, "every malformed user token is refused");

	uid = gid = 0;
	check(user_cmdline_parse("swm_user=vm1:824231:824231", user, sizeof(user),
	    &uid, &gid) == 0 && strcmp(user, "vm1") == 0 &&
	    uid == 824231 && gid == 824231,
	    "the user token alone is accepted");

	uid = gid = 0;
	check(user_cmdline_parse("swm_user=a.b_c-9:524288:1048575 console=ttyS0",
	    user, sizeof(user), &uid, &gid) == 0 &&
	    strcmp(user, "a.b_c-9") == 0 && uid == SESSION_UID_BASE &&
	    gid == SESSION_UID_BASE + SESSION_UID_RANGE - 1,
	    "every allowed character, the folds' first and last id");

	/* The guest's real input: /proc/cmdline ends in a newline. */
	base = size = 0;
	uid = gid = 0;
	check(fb_cmdline_parse("console=ttyS0 swm_fb=65536K@0xe0000000\n",
	    &base, &size) == 0 && base == 0xe0000000ULL &&
	    user_cmdline_parse("console=ttyS0 swm_user=vm1:824231:824231\n",
	    user, sizeof(user), &uid, &gid) == 0 && uid == 824231,
	    "a token last on the line, before the newline /proc/cmdline ends in");

	uid = gid = 0;
	check(user_cmdline_parse("swm_user=vm1:824231:824231", user, 4, &uid, &gid) ==
	    -1, "a name buffer too small for any name is refused");

	base = size = 0;
	uid = gid = 0;
	check(fb_cmdline_parse("console=ttyS0 panic=-1 "
	    "swm_fb=65536K@0xe0000000 swm_user=vm1:824231:824231",
	    &base, &size) == 0 && base == 0xe0000000ULL &&
	    user_cmdline_parse("console=ttyS0 panic=-1 "
	    "swm_fb=65536K@0xe0000000 swm_user=vm1:824231:824231",
	    user, sizeof(user), &uid, &gid) == 0 && uid == 824231,
	    "the whole line the VMM writes, both tokens");

	base = size = 0;
	check(fb_cmdline_parse(
	    "console=ttyS0 virtio_mmio.device=4K@0xd0000000:5 "
	    "virtio_mmio.device=4K@0xd0001000:6 swm_fb=65536K@0xe0000000",
	    &base, &size) == 0 && base == 0xe0000000ULL,
	    "it is found among other parameters");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
