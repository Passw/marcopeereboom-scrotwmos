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

#include <string.h>

#include "bin/swm-wl/guru_set.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/alert.h"

static uint32_t
sat_add(uint32_t a, uint32_t b)
{
	return (a > UINT32_MAX - b ? UINT32_MAX : a + b);
}

static void
fill(struct guru_alert *a, uint32_t code, uint32_t object, const char *name,
    uint32_t count)
{
	memset(a, 0, sizeof(*a));
	a->code = code;
	a->object = object;
	a->count = count;
	if (name != NULL)
		(void)strlcpy(a->name, name, sizeof(a->name));
}

/* The next serial: never 0, which no alert has. */
static uint32_t
serial(struct guru_set *s)
{
	s->serials++;
	if (s->serials == 0)
		s->serials = 1;
	return (s->serials);
}

/* count losses of code into the lost line; its object the most severe. */
static void
lose(struct guru_set *s, uint32_t code, uint32_t count)
{
	if (s->lost == 0)
		s->lost_serial = serial(s);
	if (s->lost == 0 || alert_rank(code) > alert_rank(s->worst))
		s->worst = code;
	s->lost = sat_add(s->lost, count);
}

/* The dead end waiting first, or -1. */
static int
first_dead(const struct guru_set *s)
{
	int	i;

	for (i = 0; i < s->n; i++)
		if (alert_dead(s->a[i].code))
			return (i);
	return (-1);
}

/* A new alert waits, with a serial of its own. */
static void
add(struct guru_set *s, uint32_t code, uint32_t object, const char *name,
    uint32_t count)
{
	struct guru_alert	*a;

	a = &s->a[s->n];
	s->n++;
	fill(a, code, object, name, count);
	a->serial = serial(s);
}

static void
drop(struct guru_set *s, int i)
{
	memmove(&s->a[i], &s->a[i + 1],
	    (size_t)(s->n - i - 1) * sizeof(s->a[0]));
	s->n--;
}

int
guru_set_raise(struct guru_set *s, uint32_t code, uint32_t object,
    const char *name, uint32_t count, struct guru_alert *gone)
{
	int	i, low;

	fill(gone, code, object, name, count);
	if (code == ALERT_LOST) {
		lose(s, object, count);
		return (GURU_SET_LOST);
	}
	/*
	 * The same end of the same session: a slot is reused, so a name that
	 * differs is another session's, never merged into this one.
	 */
	for (i = 0; i < s->n; i++) {
		if (s->a[i].code == code && s->a[i].object == object &&
		    strcmp(s->a[i].name, gone->name) == 0) {
			s->a[i].count = sat_add(s->a[i].count, count);
			return (GURU_SET_MERGED);
		}
	}
	if (s->n == GURU_SET_MAX) {
		/* The oldest of the lowest class; a dead end never. */
		low = -1;
		for (i = 0; i < s->n; i++)
			if (!alert_dead(s->a[i].code) && (low == -1 ||
			    alert_rank(s->a[i].code) <
			    alert_rank(s->a[low].code)))
				low = i;
		if (low == -1 ||
		    alert_rank(code) < alert_rank(s->a[low].code)) {
			lose(s, code, count);
			return (GURU_SET_LOST);
		}
		*gone = s->a[low];
		lose(s, gone->code, gone->count);
		drop(s, low);
		add(s, code, object, name, count);
		return (GURU_SET_EVICTED);
	}
	add(s, code, object, name, count);
	return (GURU_SET_RAISED);
}

int
guru_set_head(const struct guru_set *s, struct guru_alert *out)
{
	int	d;

	d = first_dead(s);
	if (d != -1)
		*out = s->a[d];
	else if (s->lost > 0) {
		fill(out, ALERT_LOST, s->worst, NULL, s->lost);
		out->serial = s->lost_serial;
	} else if (s->n > 0)
		*out = s->a[0];
	else
		return (0);
	return (1);
}

int
guru_set_dismiss(struct guru_set *s)
{
	int	d;

	d = first_dead(s);
	if (d != -1)
		drop(s, d);
	else if (s->lost > 0)
		s->lost = 0;
	else if (s->n > 0)
		drop(s, 0);
	else
		return (0);
	return (1);
}

int
guru_set_waiting(const struct guru_set *s)
{
	return (s->n + (s->lost > 0));
}

int
guru_set_same(const struct guru_alert *a, const struct guru_alert *b)
{
	return (a->serial == b->serial);
}
