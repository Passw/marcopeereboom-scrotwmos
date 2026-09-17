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
 * test_answer — the install answer-file parser.  A complete file parses
 * to the struct it describes and defaults the one optional key; every
 * way a file can be wrong — a missing required key, a cleartext
 * password, an unknown or duplicate key, a selector or an operator the
 * flat grammar does not allow — is refused.  Links answer.c and
 * conflex.c and nothing else; the run sits under a watchdog.
 *
 * The negative cases make the parser print diagnostics to stderr; that
 * noise during the run is expected, not a failure.
 */

#include "installer/install.h"

#include <err.h>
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
	if (cond)
		printf("  PASS: %s\n", what);
	else {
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

/* Write body to a temp file, parse it, return the rv; caller frees ans. */
static int
parse(const char *body, struct install_answer *ans)
{
	char	 path[] = "/tmp/answer.XXXXXX";
	int	 fd, rv;
	FILE	*f;

	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	f = fdopen(fd, "w");
	if (f == NULL)
		err(1, "fdopen");
	if (fputs(body, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);
	rv = answer_parse(path, ans);
	unlink(path);
	return (rv);
}

static int
streq(const char *a, const char *b)
{
	return (a != NULL && b != NULL && strcmp(a, b) == 0);
}

static const char *good =
	"# a fleet answer\n"
	"keyboard = us\n"
	"disk = largest-nvme\n"
	"hostname = echo\n"
	"user = marco\n"
	"password_hash = $6$abc$def\n"
	"timezone = UTC\n";

int
main(void)
{
	struct install_answer	ans;
	struct sigaction	sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	/* A complete file parses, field for field. */
	check(parse(good, &ans) == 0 &&
	    streq(ans.keyboard, "us") &&
	    streq(ans.disk, "largest-nvme") &&
	    streq(ans.hostname, "echo") &&
	    streq(ans.user, "marco") &&
	    streq(ans.password_hash, "$6$abc$def") &&
	    streq(ans.timezone, "UTC"),
	    "a complete answer parses field for field");
	/* The one optional key defaults to the public mirror. */
	check(streq(ans.repo, INSTALL_REPO_DEFAULT),
	    "an unset repo defaults to the public mirror");
	answer_free(&ans);

	/* An explicit repo is kept, not overridden by the default. */
	check(parse(
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\n"
	    "user = u\npassword_hash = x\ntimezone = UTC\n"
	    "repo = /mnt/mirror/current\n", &ans) == 0 &&
	    streq(ans.repo, "/mnt/mirror/current"),
	    "an explicit repo is kept");
	answer_free(&ans);

	/* Every field freed and zeroed after a free. */
	check(ans.keyboard == NULL && ans.repo == NULL,
	    "answer_free zeroes the struct");

	/* A missing required key is refused. */
	check(parse(
	    "keyboard = us\ndisk = largest-nvme\n"
	    "user = u\npassword_hash = x\ntimezone = UTC\n", &ans) == -1,
	    "a missing required key (hostname) is refused");
	answer_free(&ans);

	/* A cleartext password is refused by name. */
	check(parse(
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\n"
	    "user = u\npassword = hunter2\ntimezone = UTC\n", &ans) == -1,
	    "a cleartext password key is refused");
	answer_free(&ans);

	/* An unknown key is refused. */
	check(parse(
	    "keyboard = us\ndisk = largest-nvme\nhostname = h\nuser = u\n"
	    "password_hash = x\ntimezone = UTC\nnonsense = 1\n", &ans) == -1,
	    "an unknown key is refused");
	answer_free(&ans);

	/* A duplicate key is refused. */
	check(parse(
	    "keyboard = us\nkeyboard = de\ndisk = largest-nvme\n"
	    "hostname = h\nuser = u\npassword_hash = x\ntimezone = UTC\n",
	    &ans) == -1,
	    "a duplicate key is refused");
	answer_free(&ans);

	/* The flat grammar allows no selector. */
	check(parse(
	    "keyboard = us\ndisk[nvme] = largest\nhostname = h\nuser = u\n"
	    "password_hash = x\ntimezone = UTC\n", &ans) == -1,
	    "a [selector] is refused");
	answer_free(&ans);

	/* The flat grammar allows only '='. */
	check(parse(
	    "keyboard = us\ndisk += largest\nhostname = h\nuser = u\n"
	    "password_hash = x\ntimezone = UTC\n", &ans) == -1,
	    "a += operator is refused");
	answer_free(&ans);

	/* A file that cannot be opened is a failure, not a crash. */
	check(answer_parse("/nonexistent/answer/file", &ans) == -1,
	    "an absent answer file is a failure");
	answer_free(&ans);

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
