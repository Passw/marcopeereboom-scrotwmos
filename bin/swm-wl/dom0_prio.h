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

#ifndef _DOM0_PRIO_H_
#define _DOM0_PRIO_H_

/*
 * dom0_prio -- what priority dom0's GPU contexts got
 * from the kernel.  The static Mesa's iris
 * (bin/swm-wl/mesa.patch) calls swm_iris_priority for each kernel
 * context it makes: on i915 with the priority it read back, on xe with
 * the create's that succeeded.  Only swm-wl defines it.  The counts are
 * cleared before the renderer is built, and the line said after.  No
 * clock, no I/O, no allocation.
 */

#include <stddef.h>

/* iris's levels (enum iris_context_priority in Mesa 26.2.3). */
#define DOM0_PRIO_MEDIUM	0
#define DOM0_PRIO_LOW		1
#define DOM0_PRIO_HIGH		2

/* Mesa's call: what a context asked, what it got, a refusal's errno. */
void		 swm_iris_priority(int asked, int got, int err);

/* Before a renderer build: no context counted. */
void		 dom0_prio_clear(void);

/*
 * After it: the line into buf, "dom0: GPU priority high" or "... normal
 * (why)", and buf; NULL when no context was counted (pixman).
 */
const char	*dom0_prio_line(char *buf, size_t len);

#endif /* _DOM0_PRIO_H_ */
