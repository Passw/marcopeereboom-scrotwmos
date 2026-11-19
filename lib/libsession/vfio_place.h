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
 * vfio_place -- where the VMM puts the functions it is given whole (-A,
 * doc/design-vm-vfio.md): each device a slot on the guest's bus 0, from
 * VFIO_SLOT in -A's order, each function at its host function number
 * less its device's lowest in -A: the guest finds a slot's functions
 * through its function 0 alone, so a Wi-Fi card at 00:14.3, given alone,
 * is the guest's 00:02.0.
 * The VMM places them by it, and the monitor names a function in its VM
 * by it (F5's NICs), so the two cannot disagree.
 */

#ifndef _VFIO_PLACE_H_
#define _VFIO_PLACE_H_

#include <stdint.h>

#define VFIO_FN_MAX	8	/* -A's functions, at most */
/* The guest's first slot: 00:00 is the host bridge's, 00:01 the test build's. */
#define VFIO_SLOT	2
#define VFIO_ADDR_LEN	sizeof("0000:00:00.0")

struct vfio_place {
	char		addr[VFIO_ADDR_LEN];	/* the host's */
	uint16_t	seg;
	uint8_t		bus;
	uint8_t		devfn;
	uint8_t		slot;			/* the guest's */
	uint8_t		fn;			/* the guest's */
};

/*
 * -A's list, each exactly 0000:bb:dd.f in lower-case hex (the kernel
 * matches the name it is given against its own, so no other spelling of
 * a function is one), at most VFIO_FN_MAX, none twice, into p, *n of
 * them: a function takes the slot of the first one named before it on
 * the same host device, or the next; its function, its host one less the
 * lowest of its device's.  NULL, or why the list is refused.
 */
const char	*vfio_place(const char *list, struct vfio_place *p, int *n);

/* p's function in the guest, on bus 0: its slot << 3 | its function. */
#define VFIO_PLACE_AT(p)	((uint32_t)(p)->slot << 3 | (p)->fn)
/* Whether at is one VFIO_PLACE_AT gives: a slot of -A's, any function. */
#define VFIO_PLACE_OK(at)	((at) >= (uint32_t)VFIO_SLOT << 3 && \
				 (at) < (uint32_t)(VFIO_SLOT + VFIO_FN_MAX) << 3)

#endif
