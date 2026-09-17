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

#ifndef SWM_CONFLEX_H
#define SWM_CONFLEX_H

#include <stdio.h>

/*
 * The lexer for the scrotwmos config idiom: one option per line, an
 * optional [selector], one of the operators = += -=, then a value.  It
 * knows the grammar and nothing about what any option means -- a caller
 * hands it a callback that gives each parsed line meaning.  This lexer
 * is the whole of what the compositor's configuration and the
 * installer's answer file share; the schema is the caller's, not the
 * lexer's, so neither drags the other's world in.
 */

enum conf_asop {
	CONF_ASOP_BASIC,	/*  =  */
	CONF_ASOP_ADD,		/* +=  */
	CONF_ASOP_SUBTRACT	/* -=  */
};

/*
 * Called with the option name as soon as it is read, before the selector
 * and operator are parsed -- the point at which the old single-function
 * parser looked the name up.  Return 0 if the name is one the schema
 * knows (parsing continues), non-zero to stop the parse there; on a
 * non-zero return set *emsg to the reason (the lexer prints and frees
 * it).  Keeping this check here, ahead of the grammar checks, is what
 * makes an unknown name report "unknown option" rather than a downstream
 * syntax error -- byte-for-byte as before the lexer was split out.
 */
typedef int (*conf_lex_known)(const char *name, void *arg, char **emsg);

/*
 * Called once per option line after the whole line has parsed, only for
 * names the known callback accepted.  name and value are NUL-terminated
 * and whitespace-trimmed; selector is the text between [ and ] or NULL
 * when the line has none.  Return 0 to accept, non-zero to stop; set
 * *emsg on a non-zero return, or leave it NULL for a bare "error".
 */
typedef int (*conf_lex_apply)(const char *name, const char *selector,
    enum conf_asop op, const char *value, void *arg, char **emsg);

/*
 * Lex fp to end of file or the first error.  For each option line it
 * calls known(name) as soon as the name is read, then -- if accepted --
 * apply() once the line has fully parsed.  filename names the file in any
 * message.  fp is closed here either way.  Returns 0 on a clean parse,
 * -1 on the first lex error or the first non-zero callback.
 */
int	conf_lex(FILE *fp, const char *filename, conf_lex_known known,
	    conf_lex_apply apply, void *arg);

#endif /* SWM_CONFLEX_H */
