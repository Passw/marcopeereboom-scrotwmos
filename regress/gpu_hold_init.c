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
 * monitor does, prints them again, runs the gate (device_gpu_gate) and
 * prints each held GPU's result, its bridges, its group's members and
 * its power state before and after the gate; then powers off.
 */

#include <sys/mount.h>
#include <sys/reboot.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lib/libsession/gpu.h"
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

/* GPU g's runtime power state into buf. */
static void
runtime(const struct gpu_box *b, size_t g, char *buf, size_t len)
{
	char	p[512];

	(void)snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/power/"
	    "runtime_status", b->fn[b->g[g].fi].addr);
	cat1(p, buf, len);
}

/* Each held GPU: its gate, its row and path, bridges and group. */
static void
gates(const struct gpu_box *b, char rt[][32])
{
	const struct gpu_one	*o;
	const struct gpu_row	*r;
	struct gpu_pick		 pk;
	struct gpu_vm		 vm;
	struct dirent		*d;
	DIR			*dir;
	char			 p[512], now[32];
	size_t			 g, i;

	for (g = 0; g < b->ng; g++) {
		o = &b->g[g];
		if ((int)o->fi == b->disp || !b->fn[o->fi].held)
			continue;
		r = o->row[gpu_path_slot(GPU_VFIO)];
		vm.gpu = b->fn[o->fi].addr;
		vm.nctx = 0;
		vm.gfxvm = 0;
		gpu_tree(b, &vm, NULL, &pk);
		runtime(b, g, now, sizeof(now));
		printf("gpuhold: gpu %s row %s path %s first %u fails 0x%03x "
		    "unproven 0x%03x runtime %s %s\n", vm.gpu,
		    r != NULL ? gpu_state_words(r->state) : "-",
		    pk.path == GPU_VFIO ? "vfio" : pk.path == GPU_NONE ?
		    "none" : "shared", o->first, o->fails, o->unproven,
		    rt[g], now);
		for (i = 0; i < o->facts.nbr; i++)
			printf("gpuhold: gpu %s bridge %s cfg 0x%02x\n", vm.gpu,
			    o->facts.br[i].addr, o->facts.br[i].cfg);
		(void)snprintf(p, sizeof(p),
		    "/sys/kernel/iommu_groups/%d/devices", b->fn[o->fi].group);
		if ((dir = opendir(p)) == NULL)
			continue;
		while ((d = readdir(dir)) != NULL)
			if (d->d_name[0] != '.')
				printf("gpuhold: gpu %s group %d %s\n", vm.gpu,
				    b->fn[o->fi].group, d->d_name);
		(void)closedir(dir);
	}
	(void)fflush(stdout);
}

int
main(void)
{
	const struct gpu_box	*b;
	char			 rt[GPU_MAX][32];
	size_t			 g;

	(void)mount("proc", "/proc", "proc", 0, NULL);
	(void)mount("sysfs", "/sys", "sysfs", 0, NULL);
	show("before");
	printf("gpuhold: held %d\n", device_gpu_hold("/sys", "/proc/iomem",
	    "/proc/cmdline"));
	(void)fflush(stdout);
	show("after");
	b = device_gpu_box();
	for (g = 0; g < b->ng && g < GPU_MAX; g++)
		runtime(b, g, rt[g], sizeof(rt[g]));
	device_gpu_gate("/sys");
	gates(b, rt);
	sync();
	(void)reboot(RB_POWER_OFF);
	return (0);
}
