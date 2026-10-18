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

#ifndef _VMM_EXIT_H_
#define _VMM_EXIT_H_

/*
 * swm-vmm's exit codes.  The host reads these to tell one end of a
 * guest from another — a guest that lied to a device, one that
 * crashed, one that asked to reboot — so they live here, in a header
 * with no KVM in it, and the host's record and the VMM agree by
 * construction rather than by two people typing the same numbers.
 */
#define VMM_EXIT_CLEAN		0
#define VMM_EXIT_FAILURE	1
#define VMM_EXIT_HOSTILE	2
#define VMM_EXIT_CRASH		3	/* triple fault or emulation error */
#define VMM_EXIT_REBOOT		4	/* the FADT's reset register written */
/*
 * A passed-through GPU (-V, vfio.c): one code a cause, so the monitor
 * branches on the number and never on the line (doc/design-vm-vfio.md,
 * "The exit codes").  6, 7 and 8 are the gate's checks 3, 5 and 8
 * refused at attach; 5 is any other setup failure of the GPU's.  9 and
 * 10 end a guest that ran: a device error, and the host asking for the
 * device back.  A -C or -V that is no VFIO file is a bad argument, 1.
 */
#define VMM_EXIT_GPU		5	/* the GPU's setup failed */
#define VMM_EXIT_GPU_IR		6	/* no interrupt remapping */
#define VMM_EXIT_GPU_RESET	7	/* no reset worked */
#define VMM_EXIT_GPU_ATS	8	/* ATS on after the attach */
#define VMM_EXIT_GPU_ERROR	9	/* the error eventfd fired */
#define VMM_EXIT_GPU_TAKEN	10	/* the request eventfd fired */

#endif
