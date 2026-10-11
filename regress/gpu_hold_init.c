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
 * gpu_hold_init -- the /init of check-gpu-hold's kernel (regress/
 * test_gpu_hold_boot.sh): the host kernel's config with this as its only
 * program.  It prints each PCI function's class, boot_vga, driver and
 * driver_override, runs device_gpu_hold (lib/libsession/privsep.c) as the
 * monitor does, prints them again, and powers off.
 */

#include <sys/mount.h>
#include <sys/reboot.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/privsep.h"

static void
cat1(const char *path, char *buf, size_t len)
{
	ssize_t	r = -1;
	int	fd;

	if ((fd = open(path, O_RDONLY)) != -1) {
		r = read(fd, buf, len - 1);
		(void)close(fd);
	}
	buf[r > 0 ? r : 0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
}

static void
show(const char *when)
{
	char		 p[512], cls[32], boot[8], drv[256], ov[64];
	const char	*slash;
	struct dirent	*d;
	DIR		*dir;
	ssize_t		 n;

	if ((dir = opendir("/sys/bus/pci/devices")) == NULL)
		return;
	while ((d = readdir(dir)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/class",
		    d->d_name);
		cat1(p, cls, sizeof(cls));
		(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/boot_vga",
		    d->d_name);
		cat1(p, boot, sizeof(boot));
		(void)snprintf(p, sizeof(p),
		    "/sys/bus/pci/devices/%s/driver_override", d->d_name);
		cat1(p, ov, sizeof(ov));
		if (strcmp(ov, "(null)") == 0)		/* none set */
			ov[0] = '\0';
		(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver",
		    d->d_name);
		n = readlink(p, drv, sizeof(drv) - 1);
		drv[n > 0 ? n : 0] = '\0';
		slash = strrchr(drv, '/');
		printf("gpuhold: %s %s class %s boot_vga %s driver %s "
		    "override %s\n", when, d->d_name, cls, boot[0] ? boot : "-",
		    n > 0 && slash != NULL ? slash + 1 : "none",
		    ov[0] ? ov : "-");
	}
	(void)closedir(dir);
	(void)fflush(stdout);
}

int
main(void)
{
	(void)mount("proc", "/proc", "proc", 0, NULL);
	(void)mount("sysfs", "/sys", "sysfs", 0, NULL);
	show("before");
	printf("gpuhold: held %d\n", device_gpu_hold("/sys", "/proc/iomem"));
	(void)fflush(stdout);
	show("after");
	sync();
	(void)reboot(RB_POWER_OFF);
	return (0);
}
