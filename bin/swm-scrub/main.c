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
 * console port, as the agent finds its own (bin/scrotwmd/guest.c,
 * open_wire): under swm-vmm port 0, before hvc0, the kernel's console,
 * which the VMM writes to its stdout.  It shows a moment after the
 * device probes, so the scan is tried PORT_TRIES times, PACE_MS apart.
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

#include "scrub.h"

#define PORT_TRIES	50
#define PACE_MS		100

static int
port_open(void)
{
	char		 buf[4096], path[300];
	struct dirent64	*e;
	unsigned int	 dev, port, bdev, bport;
	char		 tail;
	ssize_t		 n, i;
	int		 d, t, fd = -1;

	for (t = 0; fd < 0 && t < PORT_TRIES; t++) {
		if (t > 0)
			(void)poll(NULL, 0, PACE_MS);
		if ((d = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
			continue;
		path[0] = '\0';
		bdev = bport = UINT_MAX;
		while ((n = getdents64(d, buf, sizeof(buf))) > 0)
			for (i = 0; i < n; i += e->d_reclen) {
				e = (struct dirent64 *)(void *)(buf + i);
				if (sscanf(e->d_name, "vport%up%u%c", &dev,
				    &port, &tail) == 2 && (dev < bdev ||
				    (dev == bdev && port < bport)) &&
				    snprintf(path, sizeof(path), "/dev/%s",
				    e->d_name) < (int)sizeof(path)) {
					bdev = dev;
					bport = port;
				}
			}
		(void)close(d);
		if (path[0] != '\0')
			fd = open(path, O_RDWR | O_CLOEXEC);
	}
	return (fd);
}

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
	else if ((fd = port_open()) >= 0) {
		scrub_serve(fd, "", scrub_io_open, SCRUB_SEED_REST_MS);
		(void)fsync(fd);
	}
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		(void)poll(NULL, 0, -1);
}
