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
 * main.c -- swm-scrub as PID 1 of the scrub VM: devtmpfs and sysfs
 * mounted, the bus opened, the program (scrub.c) run over it, the power
 * off.  The bus is the VM's lowest-numbered virtio
 * console port, as the agent finds its own (lib/libbus/bus_port.h):
 * under swm-vmm port 0, before hvc0, the kernel's console, which the VMM
 * writes to its stdout.
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include "lib/libbus/bus_port.h"
#include "scrub.h"

int
main(void)
{
	int	fd;

	/*
	 * devtmpfs, for the port's node: the kernel mounts it on its own
	 * only over a root it mounted, never over an initramfs, ours.  With
	 * either mount failed there is no port or no device: said on the
	 * console, then the power off, which the host reads as no report.
	 */
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		warn("devtmpfs");
	else if ((mkdir("/sys", 0555) != 0 && errno != EEXIST) ||
	    mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		warn("sysfs");
	else if ((fd = bus_port_open("/dev", BUS_PORT_TRIES,
	    BUS_PORT_PACE_MS)) >= 0) {
		scrub_serve(fd, "", scrub_io_open, SCRUB_SEED_REST_MS);
		(void)fsync(fd);
	}
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		(void)poll(NULL, 0, -1);
}
