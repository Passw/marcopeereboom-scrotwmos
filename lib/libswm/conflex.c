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
#include "lib/libcompat/fparseln.h"

#include <ctype.h>	/* isspace */
#include <err.h>	/* warn, warnx */
#include <errno.h>
#include <stdlib.h>	/* free */
#include <string.h>	/* strspn, strcspn, explicit_bzero */

/* The grammar's word separators: space, tab, newline. */
#define CONFLEX_WS	" \t\n"

int
conf_lex(FILE *fp, const char *filename, conf_lex_known known,
    conf_lex_apply apply, void *arg)
{
	char		*line, *cp, *optsub, *optval, *emsg, *name;
	size_t		 linelen, lineno = 0;
	int		 wordlen;
	enum conf_asop	 asop;

	/*
	 * No stdio buffer: one would hold the file's lines, which may name
	 * a user, and fclose frees it unwiped (fparseln wipes its own).
	 */
	if (setvbuf(fp, NULL, _IONBF, 0) != 0) {
		warn("%s", filename);
		fclose(fp);
		return (-1);
	}

	/*
	 * A line is read as spectrwm read it (fparseln(3), libcompat): a
	 * '#' starts a comment wherever it is, a '\' at the end continues
	 * the line, and "\#" is a '#' that is part of the value.
	 */
	for (;;) {
		/* NULL is the end, or (errno set) a read error or no memory. */
		errno = 0;
		if ((line = fparseln(fp, &linelen, &lineno, NULL,
		    FPARSELN_UNESCCOMM | FPARSELN_UNESCCONT)) == NULL)
			break;

		/* Skip blank lines. */
		cp = line;
		cp += strspn(cp, CONFLEX_WS);
		if (*cp == '\0') {
			explicit_bzero(line, linelen);
			free(line);
			continue;
		}

		/* Get option name (stop at '[' for selector). */
		wordlen = strcspn(cp, CONFLEX_WS "=+-[");
		if (wordlen == 0) {
			warnx("%s: line %zu: syntax error", filename, lineno);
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
			warnx("%s: line %zu: %s", filename, lineno,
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
				warnx("%s: line %zu: unterminated selector",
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
			warnx("%s: line %zu: expected '='", filename, lineno);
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
			warnx("%s: line %zu: %s", filename, lineno,
			    emsg ? emsg : "error");
			free(emsg);
			free(name);
			goto bad;
		}
		free(name);
		explicit_bzero(line, linelen);
		free(line);
	}

	if (errno != 0 || ferror(fp)) {
		warn("%s: line %zu", filename, lineno);
		fclose(fp);
		return (-1);
	}
	fclose(fp);
	return (0);
bad:
	/*
	 * The first bad line ends the parse.  A configuration is not a
	 * program being compiled, so there is no value in gathering the
	 * rest of the errors: the operator fixes the line the message
	 * names and runs it again.
	 */
	explicit_bzero(line, linelen);
	free(line);
	fclose(fp);
	return (-1);
}
