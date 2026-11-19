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
 * wl_f4.c -- F4's words: the guru's alerts listed and one opened.  The
 * band's words for the same things: "continued", "Recoverable Alert",
 * "Software Failure", "Session" or "Output".
 */

#include "bin/swm-wl/wl_f4.h"
#include "lib/libsession/alert.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/*
 * The list's columns: mark, status, then count and session where an alert
 * in the list fills them (f4_cols), then what happened.
 */
#define F4_NAME		16	/* the session column's widest */
#define F4_COL		(SESSION_NAME_MAX + 16)	/* a column's words */
#define F4_NUM		16	/* a count's */
#define F4_OBJ		32	/* alert_object's */
#define F4_SESSION	"session"	/* its header; its narrowest */
#define F4_SYSTEM	"system"	/* no session's: the dom0's or host's */

/* s into buf, w columns: panel_cut's when longer, else padded. */
static const char *
col(char *buf, size_t len, const char *s, int w)
{
	size_t	n;
	int	cols;

	(void)snprintf(buf, len, "%s", s);
	panel_cut(buf, len, w);
	n = strlen(buf);
	cols = (int)n;
	if (n >= sizeof(PANEL_CUT) - 1 && strcmp(buf + n -
	    (sizeof(PANEL_CUT) - 1), PANEL_CUT) == 0)
		cols -= (int)sizeof(PANEL_CUT) - 2;	/* one column */
	for (; cols < w && n + 1 < len; cols++)
		buf[n++] = ' ';
	buf[n] = '\0';
	return (buf);
}

/* What happened: the table's words. */
static const char *
what(const struct guru_alert *a)
{
	const struct alert_words	*w;

	w = alert_words(a->code);
	return (w != NULL ? w->what : "unknown code");
}

/* What to do: byol's words on a byol. */
static const char *
todo(const struct guru_alert *a, bool byol)
{
	const char	*s;

	s = byol ? alert_byol_todo(a->code) : NULL;
	if (s == NULL && alert_words(a->code) != NULL)
		s = alert_words(a->code)->todo;
	return (s != NULL ? s : "read the log");
}

/* Its name names an output, not a session: the band's word. */
static bool
output(const struct guru_alert *a)
{
	return (strcmp(alert_name_kind(a->code), "Output") == 0);
}

/* a's session cell: its name, an output's marked, else F4_SYSTEM. */
static void
cell(char *buf, size_t len, const struct guru_alert *a)
{
	if (a->name[0] == '\0')
		(void)snprintf(buf, len, "%s", F4_SYSTEM);
	else
		(void)snprintf(buf, len, "%s%s", output(a) ? "output " : "",
		    a->name);
}

void
f4_cols(struct f4_cols *c, f4_list_fn list)
{
	struct guru_alert	a;
	char			nm[F4_COL];
	bool			w;
	int			i, n;

	c->count = false;
	c->name = 0;
	for (i = 0; list(i, &a, &w); i++) {
		if (a.count > 1)
			c->count = true;
		if (a.name[0] == '\0')
			continue;
		cell(nm, sizeof(nm), &a);
		n = (int)strlen(nm);
		if (n > c->name)
			c->name = n;
	}
	if (c->name > 0 && c->name < (int)strlen(F4_SESSION))
		c->name = (int)strlen(F4_SESSION);
	if (c->name > F4_NAME)
		c->name = F4_NAME;
}

/* The row's columns into raw: those c shows, what happened last. */
static void
fill(char *raw, size_t len, char mark, const char *status, const char *n,
    const char *nm, const char *what, const struct f4_cols *c)
{
	char	b[F4_COL];
	size_t	at;

	(void)snprintf(raw, len, "%c %-10s", mark, status);
	at = strlen(raw);
	if (c->count && at < len)
		(void)snprintf(raw + at, len - at, " %5s", n);
	at = strlen(raw);
	if (c->name > 0 && at < len)
		(void)snprintf(raw + at, len - at, "  %s",
		    col(b, sizeof(b), nm, c->name));
	at = strlen(raw);
	if (at < len)
		(void)snprintf(raw + at, len - at, "  %s", what);
}

void
f4_head(char *raw, size_t len, const struct f4_cols *c)
{
	fill(raw, len, ' ', "status", "count", F4_SESSION, "what happened", c);
}

void
f4_row(char *raw, size_t len, const struct guru_alert *a, bool waiting,
    const struct f4_cols *c)
{
	char	n[F4_NUM], nm[F4_COL], obj[F4_OBJ], w[F4_RAW];

	(void)snprintf(n, sizeof(n), "%" PRIu32, a->count);
	cell(nm, sizeof(nm), a);
	/* A GPU's alert names its GPU first: a cut takes the words, not it. */
	obj[0] = '\0';
	if (alert_obj_is_gpu(a->code))
		alert_object(obj, sizeof(obj), a->code, a->object);
	(void)snprintf(w, sizeof(w), "%s%s%s", obj, obj[0] != '\0' ? "  " : "",
	    what(a));
	fill(raw, len, PANEL_DRILL, waiting ? "waiting" : "continued", n, nm,
	    w, c);
}

void
f4_none(char *raw, size_t len)
{
	(void)snprintf(raw, len, "  alerts    none this boot");
}

void
f4_todo(char *raw, size_t len, const struct guru_alert *a, bool byol,
    const struct f4_cols *c)
{
	int	at;

	/* Its words under what happened: that column, c's. */
	fill(raw, len, ' ', "", "", "", "", c);
	at = (int)strlen(raw);
	(void)snprintf(raw, len, "%-*s%s", at, "  what to do", todo(a, byol));
}

/* The next line of t, printf's. */
static void
line(struct f4_text *t, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void
line(struct f4_text *t, const char *fmt, ...)
{
	va_list	ap;

	if (t->n >= F4_DLINES)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(t->line[t->n++], F4_RAW, fmt, ap);
	va_end(ap);
}

void
f4_detail(struct f4_text *t, const struct guru_alert *a, bool waiting,
    bool byol)
{
	uint32_t	sub, cls, err;
	char		id[ALERT_ID_LEN], obj[F4_OBJ];

	sub = ALERT_SUB(a->code);
	cls = ALERT_CLASS(a->code);
	err = a->code & 0xffff;
	alert_id(id, a->code, a->object);
	alert_object(obj, sizeof(obj), a->code, a->object);
	t->n = 0;
	line(t, "  ALERT  %s", id);
	line(t, "%s", "");
	line(t, "  what happened   %s", what(a));
	line(t, "  what to do      %s", todo(a, byol));
	if (a->name[0] != '\0')
		line(t, "  %-15s %s", output(a) ? "output" : "session",
		    a->name);
	line(t, "  status          %s", waiting ? "waiting" : "continued");
	if (a->count > 1)
		line(t, "  count           %" PRIu32, a->count);
	line(t, "  log             %s", byol ? ALERT_BYOL_LOG : "F3 log");
	line(t, "%s", "");
	line(t, "  %c  %" PRIX32 "  %02" PRIX32 "  %04" PRIX32 "   %08" PRIX32,
	    alert_dead(a->code) ? '8' : '0', sub, cls, err, a->object);
	line(t, "  |  |  |   |      `- %s", obj);
	line(t, "  |  |  |   `- error %04" PRIX32, err);
	line(t, "  |  |  `- class %02" PRIX32, cls);
	line(t, "  |  `- subsystem %" PRIX32 ": %s", sub,
	    alert_sub_name(a->code));
	line(t, "  `- %s", alert_dead(a->code) ? "8: Software Failure, red" :
	    "0: Recoverable Alert, amber");
}

int
f4_find(struct guru_alert *a, bool *waiting, f4_list_fn list)
{
	struct guru_alert	b;
	bool			w;
	int			i;

	for (i = 0; list(i, &b, &w); i++)
		if (guru_set_same(&b, a)) {
			*a = b;
			*waiting = w;
			return (i);
		}
	return (-1);
}

int
f4_place(struct guru_alert *pick, bool picked, int sel, f4_list_fn list)
{
	struct guru_alert	b;
	bool			w;
	int			i, n;

	if (picked) {
		i = f4_find(pick, &w, list);
		if (i >= 0)
			return (i);
	}
	for (n = 0; list(n, &b, &w); n++)
		;
	return (panel_step(sel, 0, n - 1));
}

static const struct panel_key	f4_list_key[] = {
	{ "Enter", "open", "open selected alert in full", PANEL_S_ROWS },
};

const struct panel_keys	f4_keys_list = { f4_list_key, 1, NULL, 0,
			    PANEL_S_ROWS | PANEL_S_SCROLLS };
const struct panel_keys	f4_keys_open = { NULL, 0, NULL, 0,
			    PANEL_S_BACK | PANEL_S_SCROLLS };
