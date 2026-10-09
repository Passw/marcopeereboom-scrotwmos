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
 * test_conflex — the config-idiom lexer, on its own.  That this file
 * links against conflex.c and nothing else is itself the point: the
 * grammar carries no schema, so no compositor comes with it.  It hands
 * conf_lex each shape the grammar allows — a bare option, a [selector],
 * the three operators, continued lines, trimmed values — and each shape
 * it forbids — no name, no '=', an unclosed selector — and checks that
 * the callback is handed exactly what was written, that a callback that
 * refuses a line stops the parse there, and that a refusal is the whole
 * of what stops it.  The run sits under a watchdog.
 *
 * The negative cases make conf_lex print its own diagnostics to stderr;
 * that noise during the run is expected, not a failure.
 */

#include "lib/libswm/conflex.h"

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

/* --- what the callback records ------------------------------------------- */

#define MAXREC 16

static struct rec {
	char		*name;
	char		*sel;		/* NULL when the line has no selector */
	enum conf_asop	 op;
	char		*val;
} recs[MAXREC];
static int nrec;

/* When set, the callback refuses any line whose name matches. */
static const char *reject_name;

static char *
xstrdup(const char *s)
{
	char	*p = strdup(s);

	if (p == NULL)
		err(1, "strdup");
	return (p);
}

static void
free_recs(void)
{
	int	i;

	for (i = 0; i < nrec; i++) {
		free(recs[i].name);
		free(recs[i].sel);
		free(recs[i].val);
	}
	nrec = 0;
}

static int	known_calls;	/* how many times known was consulted */

/*
 * known: consulted the moment the name is read.  Rejects reject_name --
 * so a rejection here proves the name check runs before the grammar
 * checks, the ordering the split had to preserve.
 */
static int
known_cb(const char *name, void *arg, char **emsg)
{
	(void)arg;

	known_calls++;
	if (reject_name != NULL && strcmp(name, reject_name) == 0) {
		if (asprintf(emsg, "refused: %s", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	return (0);
}

static int
apply_cb(const char *name, const char *selector, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	struct rec	*r;

	(void)arg;
	(void)emsg;

	if (nrec >= MAXREC)
		errx(1, "too many records");
	r = &recs[nrec++];
	r->name = xstrdup(name);
	r->sel = selector != NULL ? xstrdup(selector) : NULL;
	r->op = op;
	r->val = xstrdup(value);
	return (0);
}

/* Write body to a temp file and lex it; conf_lex closes the FILE. */
static int
run(const char *body)
{
	char	 path[] = "/tmp/conflex.XXXXXX";
	int	 fd, rv;
	FILE	*f;

	free_recs();
	reject_name = NULL;
	known_calls = 0;

	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	f = fdopen(fd, "w");
	if (f == NULL)
		err(1, "fdopen");
	if (fputs(body, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);

	f = fopen(path, "r");
	if (f == NULL)
		err(1, "fopen %s", path);
	rv = conf_lex(f, path, known_cb, apply_cb, NULL);
	unlink(path);
	return (rv);
}

/*
 * Like run(), but captures stderr into buf so a test can prove which
 * message fired (the ordering proof needs the exact diagnostic).
 */
static int
run_capture(const char *body, char *buf, size_t bufsz)
{
	char	 path[] = "/tmp/conflexcap.XXXXXX";
	int	 fd, rv, saved;
	FILE	*f, *cap;
	long	 n;

	free_recs();
	known_calls = 0;

	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	f = fdopen(fd, "w");
	if (f == NULL || fputs(body, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);

	cap = tmpfile();
	if (cap == NULL)
		err(1, "tmpfile");
	fflush(stderr);
	saved = dup(STDERR_FILENO);
	if (saved < 0 || dup2(fileno(cap), STDERR_FILENO) < 0)
		err(1, "dup2");

	f = fopen(path, "r");
	if (f == NULL)
		err(1, "fopen %s", path);
	rv = conf_lex(f, path, known_cb, apply_cb, NULL);

	fflush(stderr);
	(void)dup2(saved, STDERR_FILENO);
	(void)close(saved);

	rewind(cap);
	n = (long)fread(buf, 1, bufsz - 1, cap);
	buf[n < 0 ? 0 : n] = '\0';
	(void)fclose(cap);
	unlink(path);
	return (rv);
}

/* A record matches name/selector/op/value exactly (selector NULL-aware). */
static int
rec_is(int i, const char *name, const char *sel, enum conf_asop op,
    const char *val)
{
	struct rec	*r;

	if (i >= nrec)
		return (0);
	r = &recs[i];
	if (strcmp(r->name, name) != 0 || r->op != op ||
	    strcmp(r->val, val) != 0)
		return (0);
	if (sel == NULL)
		return (r->sel == NULL);
	return (r->sel != NULL && strcmp(r->sel, sel) == 0);
}

int
main(void)
{
	struct sigaction	sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	/* A bare option. */
	check(run("bar = 1\n") == 0 && nrec == 1 &&
	    rec_is(0, "bar", NULL, CONF_ASOP_BASIC, "1"),
	    "a bare option is name, no selector, basic op, value");

	/* Blank lines and comments are not options. */
	check(run("\n# a comment\n\n   \nbar = 1\n") == 0 && nrec == 1 &&
	    rec_is(0, "bar", NULL, CONF_ASOP_BASIC, "1"),
	    "blank and comment lines carry no option");

	/* A selector is the text between the brackets. */
	check(run("program[term] = foot\n") == 0 && nrec == 1 &&
	    rec_is(0, "program", "term", CONF_ASOP_BASIC, "foot"),
	    "a [selector] is handed across, brackets stripped");

	/* The three operators. */
	check(run("k += v\n") == 0 && rec_is(0, "k", NULL, CONF_ASOP_ADD, "v"),
	    "+= is the add operator");
	check(run("k -= v\n") == 0 &&
	    rec_is(0, "k", NULL, CONF_ASOP_SUBTRACT, "v"),
	    "-= is the subtract operator");

	/* Whitespace around the value is trimmed on both ends. */
	check(run("k =    spaced   \n") == 0 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "spaced"),
	    "the value is trimmed of surrounding whitespace");

	/* No space is required around the operator or the selector. */
	check(run("k=v\n") == 0 && rec_is(0, "k", NULL, CONF_ASOP_BASIC, "v"),
	    "name and value need no space around '='");
	check(run("k[s]=v\n") == 0 && rec_is(0, "k", "s", CONF_ASOP_BASIC, "v"),
	    "name, selector and value need no spaces");

	/* A trailing backslash continues onto the next line. */
	check(run("k = foo\\\nbar\n") == 0 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "foobar"),
	    "a trailing backslash joins the next line");

	/* spectrwm's comments: a '#' anywhere, "\#" a '#' of the value. */
	check(run("k = v # a note\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "v"),
	    "a '#' after the value starts a comment");
	check(run("k = #2e8bc0\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, ""),
	    "a value that starts with '#' is a comment: empty");
	check(run("k = a\\#b\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "a#b"),
	    "\"\\#\" is a '#' of the value");
	check(run("k = foo\\\nbar # a note\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "foobar"),
	    "a comment ends a continued line");
	check(run("# a note \\\nk = v\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "v"),
	    "a '\\' inside a comment does not continue the line");
	check(run("k = a\\\\b\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, "a\\b"),
	    "\"\\\\\" is one '\\' of the value (spectrwm's)");
	check(run("k[a#b] = v\n") == -1 && nrec == 0,
	    "a '#' in a selector starts a comment: unterminated");
	{
		char	errbuf[256];

		check(run_capture("a = 1\n# c\nk = foo\\\nbar\nbad\n", errbuf,
		    sizeof(errbuf)) == -1 && strstr(errbuf, "line 5:") != NULL,
		    "an error names the file's line, comments and "
		    "continuations counted");
	}

	/* An escaped bracket does not close the selector. */
	check(run("k[a\\]b] = v\n") == 0 &&
	    rec_is(0, "k", "a\\]b", CONF_ASOP_BASIC, "v"),
	    "an escaped ']' stays inside the selector");

	/* Several options come back in order. */
	check(run("a = 1\nb = 2\nc = 3\n") == 0 && nrec == 3 &&
	    rec_is(0, "a", NULL, CONF_ASOP_BASIC, "1") &&
	    rec_is(1, "b", NULL, CONF_ASOP_BASIC, "2") &&
	    rec_is(2, "c", NULL, CONF_ASOP_BASIC, "3"),
	    "options are delivered in file order");

	/* --- the shapes the grammar forbids --- */

	check(run("= 1\n") == -1 && nrec == 0,
	    "a line with no name is a lex error");
	check(run("k v\n") == -1 && nrec == 0,
	    "a line with no '=' is a lex error");
	check(run("k[s = v\n") == -1 && nrec == 0,
	    "an unterminated selector is a lex error");

	/* An empty value is the empty string, not undefined behavior. */
	check(run("k =\n") == 0 && nrec == 1 &&
	    rec_is(0, "k", NULL, CONF_ASOP_BASIC, ""),
	    "an empty value is accepted as the empty string");

	/* A name longer than any option is delivered whole -- no cap. */
	{
		char	line[400], expect[360];

		memset(expect, 'x', 300);
		expect[300] = '\0';
		(void)snprintf(line, sizeof(line), "%s = v\n", expect);
		check(run(line) == 0 && nrec == 1 &&
		    rec_is(0, expect, NULL, CONF_ASOP_BASIC, "v"),
		    "a 300-char name is delivered whole (no length cap)");
	}

	/* --- the known callback's refusal, and that it runs first --- */
	{
		char	errbuf[256];
		int	rv;

		reject_name = "reject";
		rv = run_capture("accept = 1\nreject = 2\nnever = 3\n",
		    errbuf, sizeof(errbuf));
		check(rv == -1, "a known refusal fails the parse");
		check(nrec == 1 && rec_is(0, "accept", NULL, CONF_ASOP_BASIC,
		    "1"), "the line before the refusal took, the one after "
		    "never ran");
		check(strstr(errbuf, "refused: reject") != NULL,
		    "the refusal message is the one reported");

		/*
		 * The ordering the split had to preserve: a line that is BOTH
		 * an unknown name and grammatically malformed must report the
		 * name rejection, not the downstream grammar error.
		 */
		reject_name = "reject";
		rv = run_capture("reject value-without-equals\n",
		    errbuf, sizeof(errbuf));
		check(rv == -1 && strstr(errbuf, "refused: reject") != NULL &&
		    strstr(errbuf, "expected '='") == NULL,
		    "an unknown name is reported before the '=' grammar error");

		reject_name = "reject";
		rv = run_capture("reject[unterminated\n",
		    errbuf, sizeof(errbuf));
		check(rv == -1 && strstr(errbuf, "refused: reject") != NULL &&
		    strstr(errbuf, "unterminated selector") == NULL,
		    "an unknown name is reported before the selector error");
		reject_name = NULL;
	}

	free_recs();
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
