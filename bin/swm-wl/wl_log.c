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


#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* program_invocation_short_name */
#endif

#include "wl_log.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <wayland-server-core.h>	/* WL_EVENT_HANGUP */

/* A line, its newline included; past this the text is cut. */
#define WL_LOG_LINE	1024

void
swm_log_to(int fd)
{
	(void)dup2(fd, STDOUT_FILENO);
	(void)dup2(fd, STDERR_FILENO);
	if (fd != STDOUT_FILENO && fd != STDERR_FILENO)
		(void)close(fd);
}

void
swm_wlr_log(enum wlr_log_importance importance, const char *fmt, va_list args)
{
	static const char *const names[] = {
		"SILENT", "ERROR", "INFO", "DEBUG"
	};
	char	line[WL_LOG_LINE], *p;
	int	n, m, saved = errno;

	/* The default sink applies the verbosity; ours must too. */
	if (importance > wlr_log_get_verbosity())
		return;
	if (importance < 0 || importance >= WLR_LOG_IMPORTANCE_LAST)
		importance = WLR_ERROR;
	n = snprintf(line, sizeof(line), "%s: [%s] ",
	    program_invocation_short_name, names[importance]);
	if (n < 0 || (size_t)n >= sizeof(line) - 1)
		n = 0;
	/* The text fills what is left; its NUL's place takes the newline. */
	m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, args);
	if (m < 0)
		m = 0;
	if ((size_t)(n + m) > sizeof(line) - 1)
		m = (int)(sizeof(line) - 1) - n;
	/* One line: a newline inside the text would make two. */
	for (p = line; p < line + n + m; p++)
		if (*p == '\n')
			*p = ' ';
	line[n + m] = '\n';
	(void)write(STDERR_FILENO, line, (size_t)(n + m + 1));
	errno = saved;
}

/*
 * Why a bus peer is gone, from the readiness mask, for the log.  A
 * peer that closed or broke raises a hangup or an error; a peer still
 * connected and sending bytes that cannot parse raises neither, and
 * that is a desync rather than a departure.
 */
const char *
gone_why(uint32_t mask)
{
	return ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) ?
	    "bus hangup/error" : "bus recv error");
}
