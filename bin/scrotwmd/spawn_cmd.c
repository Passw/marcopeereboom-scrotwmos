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

#include "bin/scrotwmd/spawn_cmd.h"

#include <stdio.h>
#include <string.h>

static int
spawn_cmd_simple(const char *cmd)
{
	const char	*p = cmd, *w;
	int		 first = 1;

	while (*p == ' ' || *p == '\t')
		p++;
	w = p;
	if (*p == '!' || *p == '{' || (strncmp(p, "exec", 4) == 0 &&
	    (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')))
		return (0);
	for (; *p != '\0'; p++) {
		if (*p == '\'') {
			if ((p = strchr(p + 1, '\'')) == NULL)
				return (0);
			continue;
		}
		if (strchr(";&|()`\\\"\n", *p) != NULL)
			return (0);
		if (*p == ' ' || *p == '\t')
			first = 0;
		else if (*p == '=' && first && p > w)
			return (0);
	}
	return (1);
}

int
spawn_cmd_exec(const char *cmd, char *buf, size_t len)
{
	int	ex = spawn_cmd_simple(cmd), n;

	n = snprintf(buf, len, "%s%s", ex ? "exec " : "", cmd);
	if (n < 0 || (size_t)n >= len)
		return (-1);
	return (ex);
}
