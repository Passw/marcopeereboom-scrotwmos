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
 * hot_wire -- the monitor's records to a session VM's hot-plug slot
 * (swm-vmm -H), one a
 * SOCK_SEQPACKET message, each answered with HOT_DONE.  HOT_GIVE carries
 * one descriptor, the disk, open read-write and O_DSYNC: the slot takes
 * it when empty, and the guest sees its size change.  HOT_EMPTY: the
 * requests in flight end, the disk is synced and closed, and the guest
 * sees a disk of no size; an empty slot answers 0.  rc: 0, or an
 * errno.  The peer's hang-up empties the slot.  Each answer echoes
 * its ask's nonce, so a late one is never taken for the next.
 */

#ifndef VMM_HOT_WIRE_H
#define VMM_HOT_WIRE_H

#include <stdint.h>

#define HOT_GIVE	1
#define HOT_EMPTY	2
#define HOT_DONE	3

struct hot_msg {
	uint32_t	op;
	uint32_t	rc;
	uint64_t	nonce;		/* the ask's; its answer echoes it */
};

/* What GET_ID answers on the slot: the guest finds it by this. */
#define HOT_SLOT_ID	"swm-hotplug"

#endif /* VMM_HOT_WIRE_H */
