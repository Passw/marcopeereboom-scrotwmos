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
 * A spawn's command (bin/scrotwmd/spawn_cmd.c): a simple one, as swm-wl
 * sends each, exec'd by /bin/sh -c so the program leads its group; a
 * compound one as it came.
 */

#include "bin/scrotwmd/spawn_cmd.h"
#include "tally.h"

#include <string.h>

int
main(void)
{
	static const struct {
		const char	*cmd;
		int		 ex;
		const char	*what;
	} t[] = {
		{ "'chromium' 'https://a.b/c?d=e&f'", 1, "swm-wl's, quoted" },
		{ "'it'\\''s'", 0, "swm-wl's, a quote in a word" },
		{ "chromium", 1, "one word" },
		{ "foot -e top", 1, "words" },
		{ "touch /tmp/x >/dev/null", 1, "a redirection" },
		{ "T='/tmp/x'; touch \"$T\"", 0, "a list" },
		{ "a && b", 0, "an and" },
		{ "a | b", 0, "a pipe" },
		{ "a &", 0, "in the background" },
		{ "(a)", 0, "a subshell" },
		{ "a $(b)", 0, "a substitution" },
		{ "a `b`", 0, "a backquote" },
		{ "a\nb", 0, "two lines" },
		{ "a \\; b", 0, "a backslash" },
		{ "a \"b;c\"", 0, "a double quote" },
		{ "'a", 0, "a quote not closed" },
		{ "! a", 0, "a negation" },
		{ "{ a; }", 0, "a group" },
		{ "exec a", 0, "exec already" },
		{ "executor", 1, "a word that begins exec" },
		{ "X=1 a", 0, "an assignment" },
		{ "a X=1", 1, "an argument with =" },
	};
	char	 buf[64];
	size_t	 i;
	int	 ex;

	tally_plan(sizeof(t) / sizeof(t[0]) + 1);
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		ex = spawn_cmd_exec(t[i].cmd, buf, sizeof(buf));
		tally_check(ex == t[i].ex && strcmp(buf + (ex ? 5 : 0),
		    t[i].cmd) == 0 && (!ex || strncmp(buf, "exec ", 5) == 0),
		    "%s: %s", t[i].what, ex ? "exec'd" : "as it came");
	}
	tally_check(spawn_cmd_exec("chromium", buf, 8) == -1,
	    "longer than the buffer: refused");
	return (tally_done());
}
