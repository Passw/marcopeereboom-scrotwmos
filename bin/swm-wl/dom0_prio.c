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

#include "dom0_prio.h"

#include <errno.h>
#include <stdio.h>

/* Contexts that got what they asked, and those that got less. */
static unsigned int	prio_got, prio_less;
/* Whether a context asked high, and the last refusal's errno (0: none). */
static int		prio_high, prio_err;

/* A level's rank: low below medium below high. */
static int
prio_rank(int level)
{
	switch (level) {
	case DOM0_PRIO_LOW:
		return (0);
	case DOM0_PRIO_HIGH:
		return (2);
	default:
		return (1);
	}
}

void
swm_iris_priority(int asked, int got, int err)
{
	if (asked == DOM0_PRIO_HIGH)
		prio_high = 1;
	if (prio_rank(got) >= prio_rank(asked)) {
		prio_got++;
		return;
	}
	prio_less++;
	if (err != 0)
		prio_err = err;
}

void
dom0_prio_clear(void)
{
	prio_got = prio_less = 0;
	prio_high = prio_err = 0;
}

/* A refusal's errno in a word: the two i915 gives, else its number. */
static const char *
prio_errno(int err, char *buf, size_t len)
{
	switch (err) {
	case EPERM:
		return ("EPERM");
	case ENODEV:
		return ("ENODEV");
	case EINVAL:
		return ("EINVAL");
	default:
		(void)snprintf(buf, len, "errno %d", err);
		return (buf);
	}
}

const char *
dom0_prio_line(char *buf, size_t len)
{
	char	num[24];

	if (prio_got == 0 && prio_less == 0)
		return (NULL);
	if (prio_less == 0 && prio_high)
		(void)snprintf(buf, len, "dom0: GPU priority high");
	else if (prio_less == 0)
		(void)snprintf(buf, len, "dom0: GPU priority normal (high "
		    "not asked)");
	else if (prio_err != 0)
		(void)snprintf(buf, len, "dom0: GPU priority normal (the "
		    "kernel refused high: %s)", prio_errno(prio_err, num,
		    sizeof(num)));
	else
		(void)snprintf(buf, len, "dom0: GPU priority normal (the "
		    "kernel offers normal)");
	return (buf);
}
