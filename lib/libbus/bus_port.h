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

#ifndef _BUS_PORT_H_
#define _BUS_PORT_H_

/*
 * A guest's end of its bus: the lowest-numbered virtio console port under
 * dir (/dev).  Its name encodes the virtio device index and the port
 * number, and both vary by machine -- 0p0 under swm-vmm, 1p1 under
 * qemu-aarch64's virt, port 0 being reserved for consoles there -- so it
 * is scanned for, never guessed.  Under swm-vmm the console, hvc0, is a
 * port too, 0p1, added after the bus, so the bus is the lowest port, not
 * the first a directory lists.  The port shows a moment after the device
 * probes: the scan is tried tries times, pace_ms apart.  Each of the
 * agent, swm-scrub and swm-screen opens its bus this way.  The port open,
 * O_RDWR and close-on-exec, or -1.
 */
#define BUS_PORT_TRIES		50
#define BUS_PORT_PACE_MS	100
int	bus_port_open(const char *dir, int tries, int pace_ms);

/*
 * The open told the host the guest listens; its side of the handshake
 * comes when it connects, and until then the port reads EOF (a hang-up).
 * Waited for at most tries times, pace_ms apart: the handshake after
 * copes either way.
 */
void	bus_port_wait(int fd, int tries, int pace_ms);

#endif /* _BUS_PORT_H_ */
