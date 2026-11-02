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

#ifndef SWM_BUCKET_H
#define SWM_BUCKET_H

#include <stdint.h>

/*
 * A token bucket: tokens topped up at rate a second to burst, for the
 * time since *stamp, in ns, which the refill moves; debt is the most a
 * charge can take it below 0.  bucket_wait: the ns from now until a
 * bucket at or below 0 has a token again, never 0.  The switch's ports
 * and the gfx VM's trunk count bytes in theirs, the monitor's logs
 * bytes of lines, the compositor's frame checks BUF_ADDs.
 */
#define BUCKET_NS	1000000000ULL

/*
 * Top a bucket up for the time since its stamp.  The stamp moves only by
 * the time the tokens added took, so the fraction of a token left over
 * carries to the next refill: how often the caller asks does not change
 * the rate.
 */
static inline void
bucket_refill(int64_t *tokens, uint64_t *stamp, uint64_t rate,
    uint64_t burst, uint64_t debt, uint64_t now)
{
	uint64_t	dt, add;

	if (now <= *stamp)
		return;		/* a clock that did not move on */
	dt = now - *stamp;
	/*
	 * Past the time a full refill from the deepest debt takes, the
	 * bucket is full; the clamp also keeps rate * dt inside 64 bits
	 * (burst + debt bytes of ns is under 2^63).
	 */
	if (dt > (burst + debt) * BUCKET_NS / rate) {
		*tokens = (int64_t)burst;
		*stamp = now;
		return;
	}
	add = rate * dt / BUCKET_NS;
	*tokens += (int64_t)add;
	if (*tokens >= (int64_t)burst) {
		*tokens = (int64_t)burst;
		*stamp = now;		/* a full bucket banks no time */
		return;
	}
	*stamp += (add * BUCKET_NS + rate - 1) / rate;
}

/*
 * One token is back need ns after the stamp; a refill leaves less than a
 * token's time since it, so the wait is never 0.
 */
static inline uint64_t
bucket_wait(int64_t tokens, uint64_t stamp, uint64_t rate, uint64_t now)
{
	uint64_t	need;

	need = ((uint64_t)(1 - tokens) * BUCKET_NS + rate - 1) / rate;
	return (need - (now > stamp ? now - stamp : 0));
}

#endif /* SWM_BUCKET_H */
