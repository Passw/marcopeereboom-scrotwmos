/*
 * Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
 * Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
 * Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
 * Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
 * Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
 * Copyright (c) 2011 Jason L. Wright <jason@thought.net>
 * Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
 * Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
 * Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
 * Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
 * Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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

#include "lib/libswm/conflex.h"

#include <ctype.h>	/* isspace */
#include <err.h>	/* warnx */
#include <stdlib.h>	/* free, realloc */
#include <string.h>	/* strspn, strcspn, memcpy, explicit_bzero */

/* The grammar's word separators: space, tab, newline. */
#define CONFLEX_WS	" \t\n"

int
conf_lex(FILE *fp, const char *filename, conf_lex_known known,
    conf_lex_apply apply, void *arg)
{
	char		*line = NULL, *cp, *optsub, *optval, *emsg, *name;
	size_t		 linesize = 0;
	ssize_t		 linelen;
	int		 lineno = 0;
	int		 wordlen;
	enum conf_asop	 asop;

	while ((linelen = getline(&line, &linesize, fp)) != -1) {
		lineno++;

		/* Strip trailing newline. */
		if (linelen > 0 && line[linelen - 1] == '\n')
			line[--linelen] = '\0';

		/* Handle line continuation. */
		while (linelen > 0 && line[linelen - 1] == '\\') {
			char	*more = NULL;
			size_t	 moresize = 0;
			ssize_t	 morelen;

			line[--linelen] = '\0';
			morelen = getline(&more, &moresize, fp);
			if (morelen <= 0) {
				free(more);
				break;
			}
			lineno++;
			/* Append to line. */
			if ((size_t)(linelen + morelen + 1) > linesize) {
				linesize = linelen + morelen + 1;
				line = realloc(line, linesize);
				if (line == NULL)
					err(1, "conf_lex: realloc");
			}
			memcpy(line + linelen, more, morelen + 1);
			linelen += morelen;
			explicit_bzero(more, moresize);
			free(more);
			if (line[linelen - 1] == '\n')
				line[--linelen] = '\0';
		}

		/* Skip blank lines and comments. */
		cp = line;
		cp += strspn(cp, CONFLEX_WS);
		if (*cp == '\0' || *cp == '#')
			continue;

		/* Get option name (stop at '[' for selector). */
		wordlen = strcspn(cp, CONFLEX_WS "=+-[");
		if (wordlen == 0) {
			warnx("%s: line %d: syntax error", filename, lineno);
			goto bad;
		}
		/*
		 * Copy the name out (any length -- no cap, as the old parser
		 * had none) before the rest of the line is chopped: the byte
		 * after it may be an operator or '[' with no space.
		 */
		if ((name = strndup(cp, wordlen)) == NULL)
			err(1, "conf_lex: strndup");
		cp += wordlen;

		/*
		 * Resolve the name now, before the grammar is parsed, exactly
		 * where the old single-function parser looked it up.  An
		 * unknown name is reported as such and stops the line, ahead
		 * of any selector or operator complaint.
		 */
		emsg = NULL;
		if (known(name, arg, &emsg)) {
			warnx("%s: line %d: %s", filename, lineno,
			    emsg ? emsg : "error");
			free(emsg);
			free(name);
			goto bad;
		}
		cp += strspn(cp, CONFLEX_WS);

		/* Get [selector] if any. */
		optsub = NULL;
		if (*cp == '[') {
			char	*ce;
			int	 count = 1;

			for (ce = ++cp; *ce != '\0'; ++ce) {
				if (*ce == ']' && *(ce - 1) != '\\') {
					--count;
					break;
				}
			}
			if (count > 0) {
				warnx("%s: line %d: unterminated selector",
				    filename, lineno);
				free(name);
				goto bad;
			}
			*ce = '\0';
			optsub = cp;
			cp = ce + 1;
		}
		cp += strspn(cp, CONFLEX_WS);

		/* Parse assignment operator. */
		if (*cp == '+' && *(cp + 1) == '=') {
			asop = CONF_ASOP_ADD;
			cp += 2;
		} else if (*cp == '-' && *(cp + 1) == '=') {
			asop = CONF_ASOP_SUBTRACT;
			cp += 2;
		} else if (*cp == '=') {
			asop = CONF_ASOP_BASIC;
			cp++;
		} else {
			warnx("%s: line %d: expected '='", filename, lineno);
			free(name);
			goto bad;
		}

		/* Get option value, trim trailing whitespace. */
		cp += strspn(cp, CONFLEX_WS);
		optval = cp;
		if (*optval != '\0') {
			char *ce = optval + strlen(optval) - 1;
			while (ce > optval && isspace((unsigned char)*ce))
				--ce;
			*(ce + 1) = '\0';
		}

		/* Hand the fully parsed line to the caller for its meaning. */
		emsg = NULL;
		if (apply(name, optsub, asop, optval, arg, &emsg)) {
			warnx("%s: line %d: %s", filename, lineno,
			    emsg ? emsg : "error");
			free(emsg);
			free(name);
			goto bad;
		}
		free(name);
	}

	explicit_bzero(line, linesize);
	free(line);
	fclose(fp);
	return (0);
bad:
	/*
	 * The first bad line ends the parse.  A configuration is not a
	 * program being compiled, so there is no value in gathering the
	 * rest of the errors: the operator fixes the line the message
	 * names and runs it again.
	 */
	explicit_bzero(line, linesize);
	free(line);
	fclose(fp);
	return (-1);
}
