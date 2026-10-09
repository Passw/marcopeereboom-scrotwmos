/*	$OpenBSD: fparseln.c,v 1.9 2025/11/13 17:42:40 jca Exp $	*/
/*	$NetBSD: fparseln.c,v 1.7 1999/07/02 15:49:12 simonb Exp $	*/

/*
 * Copyright (c) 1997 Christos Zoulas.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * OpenBSD's lib/libutil/fparseln.c, rev 1.9, for the libcs that lack it
 * (glibc and musl have no fparseln and no fgetln).  spectrwm read its
 * configuration with it; libswm's lexer does again.  Local changes, each
 * marked LOCAL below: the header included is libcompat's, not <util.h>;
 * a line is read a byte at a time into a buffer of the call's own, as
 * fgetln(3) is not there; a read error is NULL, not a partial line; and
 * every byte of a line is wiped before its buffer is freed or grown, and
 * behind the line once it is unescaped, for a line may name a user
 * (conflex.c).  Nothing else is changed.
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "lib/libcompat/fparseln.h"	/* LOCAL: not "util.h" */

static int isescaped(const char *, const char *, int);

/* isescaped():
 *	Return true if the character in *p that belongs to a string
 *	that starts in *sp, is escaped by the escape character esc.
 */
static int
isescaped(const char *sp, const char *p, int esc)
{
	const char     *cp;
	size_t		ne;

	/* No escape character */
	if (esc == '\0')
		return 1;

	/* Count the number of escape characters that precede ours */
	for (ne = 0, cp = p; --cp >= sp && *cp == esc; ne++)
		continue;

	/* Return true if odd number of escape characters */
	return (ne & 1) != 0;
}

/*
 * LOCAL: buf, of size bytes, grown to n bytes: its first len bytes
 * copied, then all of it wiped, where realloc(3) would leave the old copy
 * in the heap.  NULL (errno set), with buf wiped and freed, if there is
 * no memory.
 */
static char *
grow(char *buf, size_t len, size_t size, size_t n)
{
	char	*nb;

	if ((nb = malloc(n)) == NULL) {
		if (buf != NULL)
			explicit_bzero(buf, size);
		free(buf);
		return NULL;
	}
	if (buf != NULL) {
		memcpy(nb, buf, len);
		explicit_bzero(buf, size);
		free(buf);
	}
	return nb;
}

/*
 * LOCAL: rd and buf wiped and freed: a read error, or no memory.
 */
static char *
fail(char *rd, size_t rdsize, char *buf, size_t len)
{
	if (rd != NULL)
		explicit_bzero(rd, rdsize);
	free(rd);
	if (buf != NULL)
		explicit_bzero(buf, len + 1);
	free(buf);
	return NULL;
}

/* fparseln():
 *	Read a line from a file parsing continuations ending in \
 *	and eliminating trailing newlines, or comments starting with
 *	the comment char.
 */
char *
fparseln(FILE *fp, size_t *size, size_t *lineno, const char str[3],
    int flags)
{
	static const char dstr[3] = { '\\', '\\', '#' };
	char	*buf = NULL, *ptr, *cp, esc, con, com;
	char	*rd = NULL;		/* LOCAL: a line as read */
	size_t	s, len = 0, rdsize = 0;
	int	cnt = 1, ch;

	if (str == NULL)
		str = dstr;

	esc = str[0];
	con = str[1];
	com = str[2];

	while (cnt) {
		cnt = 0;

		if (lineno)
			(*lineno)++;

		/*
		 * LOCAL: a line read a byte at a time into rd, grown by
		 * grow(), not by fgetln(3) (not in glibc or musl) nor by
		 * getline(3), whose own growth leaves copies unwiped.  A read
		 * error is NULL, the partial line wiped, not a line.
		 */
		s = 0;
		while ((ch = getc(fp)) != EOF) {
			if (s + 1 > rdsize) {
				if ((rd = grow(rd, s, rdsize,
				    rdsize == 0 ? 128 : rdsize * 2)) == NULL)
					return fail(NULL, 0, buf, len);
				rdsize = rdsize == 0 ? 128 : rdsize * 2;
			}
			rd[s++] = (char)ch;
			if (ch == '\n')
				break;
		}
		if (ferror(fp))
			return fail(rd, rdsize, buf, len);
		if (s == 0)
			break;
		ptr = rd;

		if (s && com) {		/* Check and eliminate comments */
			for (cp = ptr; cp < ptr + s; cp++)
				if (*cp == com && !isescaped(ptr, cp, esc)) {
					s = cp - ptr;
					cnt = s == 0 && buf == NULL;
					break;
				}
		}

		if (s) {		/* Check and eliminate newlines */
			cp = &ptr[s - 1];

			if (*cp == '\n')
				s--;	/* forget newline */
		}

		if (s && con) {		/* Check and eliminate continuations */
			cp = &ptr[s - 1];

			if (*cp == con && !isescaped(ptr, cp, esc)) {
				s--;	/* forget escape */
				cnt = 1;
			}
		}

		if (s == 0 && buf != NULL)
			continue;

		/* LOCAL: grow(), which wipes, not realloc(3). */
		if ((cp = grow(buf, len, buf == NULL ? 0 : len + 1,
		    len + s + 1)) == NULL)
			return fail(rd, rdsize, NULL, 0);
		buf = cp;

		(void) memcpy(buf + len, ptr, s);
		len += s;
		buf[len] = '\0';
	}

	/* LOCAL: the read buffer wiped and freed. */
	if (rd != NULL)
		explicit_bzero(rd, rdsize);
	free(rd);

	if ((flags & FPARSELN_UNESCALL) != 0 && esc && buf != NULL &&
	    strchr(buf, esc) != NULL) {
		ptr = cp = buf;
		while (cp[0] != '\0') {
			int skipesc;

			while (cp[0] != '\0' && cp[0] != esc)
				*ptr++ = *cp++;
			if (cp[0] == '\0' || cp[1] == '\0')
				break;

			skipesc = 0;
			if (cp[1] == com)
				skipesc += (flags & FPARSELN_UNESCCOMM);
			if (cp[1] == con)
				skipesc += (flags & FPARSELN_UNESCCONT);
			if (cp[1] == esc)
				skipesc += (flags & FPARSELN_UNESCESC);
			if (cp[1] != com && cp[1] != con && cp[1] != esc)
				skipesc = (flags & FPARSELN_UNESCREST);

			if (skipesc)
				cp++;
			else
				*ptr++ = *cp++;
			*ptr++ = *cp++;
		}
		*ptr = '\0';
		/* LOCAL: the bytes the unescape moved down, wiped. */
		explicit_bzero(ptr, len - (size_t)(ptr - buf));
		len = strlen(buf);
	}

	if (size)
		*size = len;
	return buf;
}

#ifdef TEST

int main(int, char **);

int
main(argc, argv)
	int argc;
	char **argv;
{
	char   *ptr;
	size_t	size, line;

	line = 0;
	while ((ptr = fparseln(stdin, &size, &line, NULL,
	    FPARSELN_UNESCALL)) != NULL)
		printf("line %d (%d) |%s|\n", line, size, ptr);
	return 0;
}

/*

# This is a test
line 1
line 2 \
line 3 # Comment
line 4 \# Not comment \\\\

# And a comment \
line 5 \\\
line 6

*/

#endif /* TEST */
