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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tally.h"

static int	plan = -1;
static int	unplanned;
static int	passed;
static int	failed;
static int	skipped;

static int
fail_on_skip(void)
{
	const char	*s = getenv("FAIL_ON_SKIP");

	return (s != NULL && strcmp(s, "1") == 0);
}

static void	line(const char *, const char *, va_list)
	    __attribute__((format(printf, 2, 0)));

static void
line(const char *tag, const char *fmt, va_list ap)
{
	printf("%s", tag);
	vprintf(fmt, ap);
	printf("\n");
	fflush(stdout);
}

/*
 * A suite run from inside a desktop must not hand it on: spectrwm's
 * SWM_STARTED and its LD_PRELOAD change what a child under test does.
 */
void
tally_plan(int n)
{
	plan = n;
	unsetenv("SWM_STARTED");
	unsetenv("SWM_RESTART");
	unsetenv("LD_PRELOAD");
}

/* No plan yet: the counts and the skip rule, nothing reconciled. */
void
tally_unplanned(void)
{
	tally_plan(-1);
	unplanned = 1;
}

void
tally_pass(const char *fmt, ...)
{
	va_list	ap;

	passed++;
	va_start(ap, fmt);
	line("  PASS: ", fmt, ap);
	va_end(ap);
}

void
tally_fail(const char *fmt, ...)
{
	va_list	ap;

	failed++;
	va_start(ap, fmt);
	line("  FAIL: ", fmt, ap);
	va_end(ap);
}

/* Context under the assert just made; it counts nothing. */
void
tally_detail(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	line("    ", fmt, ap);
	va_end(ap);
}

/* The assert made either way: ok, returned so a caller adds detail. */
int
tally_check(int ok, const char *fmt, ...)
{
	va_list	ap;

	if (ok)
		passed++;
	else
		failed++;
	va_start(ap, fmt);
	line(ok ? "  PASS: " : "  FAIL: ", fmt, ap);
	va_end(ap);
	return (ok);
}

/* A skip that cannot say what it skipped is not announced coverage. */
void
tally_skip_note(int n, const char *fmt, ...)
{
	va_list	ap;

	if (n < 1) {
		printf("tally_skip_note: a skip of %d asserts\n", n);
		fflush(stdout);
		exit(1);
	}
	skipped += n;
	va_start(ap, fmt);
	line("  SKIP: ", fmt, ap);
	va_end(ap);
	printf("    (%d asserts)\n", n);
	fflush(stdout);
}

/* Nothing ran, so there is nothing to reconcile. */
void
tally_skip(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	line("SKIP: ", fmt, ap);
	va_end(ap);
	if (fail_on_skip()) {
		printf("FAIL_ON_SKIP: this suite did not run at all\n");
		fflush(stdout);
		exit(1);
	}
	exit(0);
}

/* The asserts failed so far. */
int
tally_failed(void)
{
	return (failed);
}

/* The exit status of the suite. */
int
tally_done(void)
{
	int	ran = passed + failed + skipped;

	if (unplanned)
		printf("\n--- %d/%d passed, %d failed, %d skipped (no plan "
		    "set) ---\n", passed, ran, failed, skipped);
	else
		printf("\n--- %d/%d passed, %d failed, %d skipped ---\n",
		    passed, plan, failed, skipped);
	if (!unplanned && ran != plan) {
		printf("FAIL: the plan is %d asserts and %d were reached\n",
		    plan, ran);
		fflush(stdout);
		return (1);
	}
	fflush(stdout);
	if (failed > 0)
		return (1);
	if (fail_on_skip() && skipped > 0) {
		printf("FAIL_ON_SKIP: %d asserts did not run; that is the "
		    "failure\n", skipped);
		fflush(stdout);
		return (1);
	}
	return (0);
}
