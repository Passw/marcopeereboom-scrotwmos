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

#ifndef _GUEST_KMS_H_
#define _GUEST_KMS_H_

/*
 * A VM's frames on its GPU device, the no-GPU path (doc/design-vm-gpu.md):
 * the guest's compositor copies each frame into a dumb buffer, a
 * plain CPU image of the frame's size that the guest kernel keeps in its
 * own pages, shows it on the device's one scanout, and flushes it; the
 * VMM copies what was flushed into the pixel window dom0 reads.  The
 * device is opened by the compositor while still root (guest_wire's
 * card); everything here needs only that descriptor.
 */

#include <stdint.h>

/*
 * The device's scanout found: its first crtc and first connected
 * connector.  0, or -1 with errno: the window is used instead.
 */
int	 gkms_probe(int card);
/*
 * The frame buffer for a w x h frame at stride w * 4: the one made
 * before when the size is the same, else a new one, shown on the
 * scanout in a mode of that size before the old one goes.  NULL when
 * the device refuses; a size that failed is not tried again until the
 * size changes.
 */
void	*gkms_buffer(int card, uint32_t w, uint32_t h);
/* The whole frame flushed to the window: 0, or -1. */
int	 gkms_flush(int card);

#endif /* _GUEST_KMS_H_ */
