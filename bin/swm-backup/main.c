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
 * main.c -- swm-backup as PID 1 of the backup VM
 * (doc/design-timemachine-place.md, "The backup VM"): devtmpfs and sysfs
 * mounted, the bus opened, dom0's commands (vmm/backup_wire.h) served
 * one at a time (libtt's serve.c), the power off at DONE or when the
 * bus is gone.  Here: the VM's disks, its agent_host (lib/libtt/agent.h;
 * the mount is libtt's agent.c).  The bus is the lowest-numbered virtio
 * console port (lib/libbus/bus_port.h).
 *
 * The disks are swm-vmm's: the place's (-b) read-write, a USB disk; the
 * point (-r) read-only, told apart by sysfs's ro.  The place mounts at
 * PLACE_MNT; NFS and SMB places through the VM's NIC.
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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libbus/bus_port.h"

#include "lib/libtt/agent.h"
#include "lib/libtt/place.h"
#include "lib/libtt/serve.h"

#define PACE_MS		100
#define DISK_TRIES	50
#define PLACE_MNT	"/place"


/* sysfs's one-line file, its first byte, or -1. */
static int
sys_byte(const char *path)
{
	char	c;
	int	fd, n;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = (int)read(fd, &c, 1);
	(void)close(fd);
	return (n == 1 ? c : -1);
}

/*
 * A virtio disk vdX: its name into out, the read-only one when ro, tried
 * tries times PACE_MS apart.
 */
static int
disk_find(int ro, int tries, char *out, size_t len)
{
	struct dirent	*de;
	char		 p[PATH_MAX];
	DIR		*d;
	int		 t, found = 0;

	for (t = 0; !found && t < tries; t++) {
		if (t > 0)
			(void)poll(NULL, 0, PACE_MS);
		if ((d = opendir("/sys/block")) == NULL)
			continue;
		while (!found && (de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, "vd", 2) != 0)
				continue;
			(void)snprintf(p, sizeof(p), "/sys/block/%s/ro",
			    de->d_name);
			if (sys_byte(p) == (ro ? '1' : '0') &&
			    snprintf(out, len, "%s", de->d_name) < (int)len)
				found = 1;
		}
		(void)closedir(d);
	}
	return (found ? 0 : -1);
}

/* The place's disk: the read-write virtio one swm-vmm gives the VM. */
static int
vm_disk(char *out, size_t len)
{
	return (disk_find(0, DISK_TRIES, out, len));
}

/*
 * The point, when the VM has one: a copy's source.  The disks probed
 * before /init ran, so one look: none is a VM for init, list, restore or
 * the scrub, which booted none.
 */
static unsigned
vm_point(int *src)
{
	char	disk[32], dev[PATH_MAX];

	*src = -1;
	if (disk_find(1, 1, disk, sizeof(disk)) != 0)
		return (BACKUP_OK);
	if (snprintf(dev, sizeof(dev), "/dev/%s", disk) >= (int)sizeof(dev) ||
	    (*src = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (BACKUP_IO);
	return (BACKUP_OK);
}

static const struct agent_host vm_host = {
	.mnt = PLACE_MNT,
	.disk = vm_disk,
	.point = vm_point,
};

int
main(void)
{
	int	port;

	/*
	 * devtmpfs, for the port's and the disks' nodes, and sysfs, for
	 * which disk is which.  With either mount failed there is no port
	 * or no disk: said on the console, then the power off, which dom0
	 * reads as no reply.
	 */
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		warn("devtmpfs");
	else if ((mkdir("/sys", 0555) != 0 && errno != EEXIST) ||
	    mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		warn("sysfs");
	else if ((port = bus_port_open("/dev", BUS_PORT_TRIES,
	    BUS_PORT_PACE_MS)) >= 0) {
		serve(port, &vm_host);
		(void)fsync(port);
	}
	sync();
	agent_unmount(&vm_host);
	(void)reboot(RB_POWER_OFF);
	for (;;)
		(void)poll(NULL, 0, -1);
}
