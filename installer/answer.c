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
 * The answer-file parser.  It rides lib/libswm's conf_lex for the
 * grammar and owns only the schema: which keys exist, that each is set
 * once, that a cleartext password is refused, and that nothing required
 * is missing.  The lexer never brings the compositor with it, so this
 * tool stays small.
 */

#include "installer/install.h"
#include "lib/libswm/conflex.h"

#include <err.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The schema: a key name and the offset of the char* field it fills.
 * A table, not a chain, so adding a key is one line.
 */
struct field {
	const char	*name;
	size_t		 off;
	int		 required;
};

static const struct field fields[] = {
	{ "keyboard",		offsetof(struct install_answer, keyboard),	1 },
	{ "disk",		offsetof(struct install_answer, disk),		1 },
	{ "hostname",		offsetof(struct install_answer, hostname),	1 },
	{ "user",		offsetof(struct install_answer, user),		1 },
	{ "password_hash",	offsetof(struct install_answer, password_hash),	1 },
	{ "timezone",		offsetof(struct install_answer, timezone),	1 },
	{ "repo",		offsetof(struct install_answer, repo),		0 },
};

#define NFIELDS	(sizeof(fields) / sizeof(fields[0]))

static char **
field_slot(struct install_answer *ans, const struct field *f)
{
	return ((char **)(void *)((char *)ans + f->off));
}

static int
answer_cb(const char *name, const char *selector, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	struct install_answer	*ans = arg;
	char			**slot;
	size_t			  i;

	/* The answer grammar is flat: no selectors, only plain '='. */
	if (selector != NULL) {
		if (asprintf(emsg, "%s: no [selector] here", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	if (op != CONF_ASOP_BASIC) {
		if (asprintf(emsg, "%s: only '=' is allowed", name) == -1)
			*emsg = NULL;
		return (-1);
	}

	/*
	 * A cleartext password is refused by name.  The answer file is
	 * meant to be replayed across a fleet; a secret in the clear in
	 * it is a footgun, so the only password key is the hash.
	 */
	if (strcmp(name, "password") == 0) {
		if (asprintf(emsg, "plaintext password not allowed; hash it "
		    "into password_hash") == -1)
			*emsg = NULL;
		return (-1);
	}

	for (i = 0; i < NFIELDS; i++) {
		if (strcmp(fields[i].name, name) != 0)
			continue;
		slot = field_slot(ans, &fields[i]);
		if (*slot != NULL) {
			if (asprintf(emsg, "duplicate key: %s", name) == -1)
				*emsg = NULL;
			return (-1);
		}
		if ((*slot = strdup(value)) == NULL)
			err(1, "strdup");
		return (0);
	}

	if (asprintf(emsg, "unknown key: %s", name) == -1)
		*emsg = NULL;
	return (-1);
}

int
answer_parse(const char *path, struct install_answer *ans)
{
	FILE	*fp;
	size_t	 i;

	memset(ans, 0, sizeof(*ans));

	if ((fp = fopen(path, "r")) == NULL) {
		warn("open %s", path);
		return (-1);
	}
	/* conf_lex closes fp either way. */
	if (conf_lex(fp, path, answer_cb, ans) != 0) {
		answer_free(ans);
		return (-1);
	}

	/* Every required key must have been set. */
	for (i = 0; i < NFIELDS; i++) {
		if (fields[i].required &&
		    *field_slot(ans, &fields[i]) == NULL) {
			warnx("%s: missing required key: %s", path,
			    fields[i].name);
			answer_free(ans);
			return (-1);
		}
	}

	/* repo defaults to the public mirror when unset. */
	if (ans->repo == NULL &&
	    (ans->repo = strdup(INSTALL_REPO_DEFAULT)) == NULL)
		err(1, "strdup");

	return (0);
}

void
answer_free(struct install_answer *ans)
{
	free(ans->keyboard);
	free(ans->disk);
	free(ans->hostname);
	free(ans->user);
	free(ans->password_hash);
	free(ans->timezone);
	free(ans->repo);
	memset(ans, 0, sizeof(*ans));
}
