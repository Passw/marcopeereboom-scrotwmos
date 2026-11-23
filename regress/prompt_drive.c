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
 * prompt_drive -- test_prompts' swmtool prompt, one asked as swmtool asks
 * it (plan_gen.c): prompt_drive line|secret|phrase dfl|ign|held.  SIGINT
 * as the run has it: dfl, its default; ign, ignored (the stick's update);
 * held, provision_hold's (a world's keys open).  Prints "got: <n> bytes"
 * and exits 0; "none" and 3 when the prompt gave nothing.  prompt_drive
 * say dfl writes a phrase as swmtool shows one (tty_write): 0, or 1 when
 * there is no terminal.
 */

#include "installer/install.h"
#include "installer/provision.h"

#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What say shows, test_prompts' to look for. */
#define PHRASE_SAID	"echo kilo lima mike\n"

int
main(int argc, char *argv[])
{
	struct prov_sig	 sig;
	char		*s;
	int		 held;

	if (argc != 3)
		errx(2, "usage: prompt_drive line|secret|phrase|say "
		    "dfl|ign|held");
	if (strcmp(argv[1], "say") == 0)
		return (tty_write(PHRASE_SAID, sizeof(PHRASE_SAID) - 1) != 0);
	held = strcmp(argv[2], "held") == 0;
	if (strcmp(argv[2], "ign") == 0)
		(void)signal(SIGINT, SIG_IGN);
	else if (held && provision_hold(&sig) != 0)
		return (1);
	if (strcmp(argv[1], "line") == 0)
		s = ask_line("Line?", NULL);
	else if (strcmp(argv[1], "secret") == 0)
		s = ask_secret("Password? (will not echo)");
	else if (strcmp(argv[1], "phrase") == 0)
		s = ask_shown("Recovery phrase?");
	else
		errx(2, "%s: not line, secret or phrase", argv[1]);
	if (held)
		provision_release(&sig);
	if (s == NULL) {
		printf("none\n");
		return (3);
	}
	printf("got: %zu bytes\n", strlen(s));
	explicit_bzero(s, strlen(s));
	free(s);
	return (0);
}
