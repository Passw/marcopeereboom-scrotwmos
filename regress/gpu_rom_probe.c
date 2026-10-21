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
 * gpu_rom_probe -- M0 of the GPU hand-off (doc/design-gpu-handoff.md,
 * "The measure"): the probe's steps 3 to 11 ("The probe: the ROM and the
 * attach") on a GPU function already on vfio-pci, as root on the host,
 * each step timed.  The members of its group; the attach, the domain
 * left empty, allow_unsafe_interrupts read again; the device and its
 * reset flag; the hot-reset probe; ATS Control; where the ROM comes from
 * (resource's seventh line); the ROM through VFIO's region with Memory
 * Space Enable set, in preads of 256 bytes, into SHA-256, and walked as
 * the kernel walks it (drivers/pci/rom.c, pci_get_rom_size) for the
 * length the digest covers; the detach.  For M0's record: every image
 * the ROM holds, past the kernel's last-image flag; the same ROM through
 * the sysfs rom file; config 0x50; the Device Status error bits of the
 * GPU and its root port.  -s sets config 0x50's bit 0 through VFIO for
 * the ROM read and puts it back; -r reads the sysfs rom file too, after
 * the detach.  One "name value" line each; the exit is 0 when the ROM
 * read whole, 1 on "no ROM image" or "ROM unreadable", 2 on a fault of
 * the probe.
 */

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <linux/vfio.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libdigest/sha256.h"

#define ROM_MAX		(16U << 20)	/* the design's GPU_ROM_MAX */
#define CHUNK		256		/* a pread, so a SIGKILL lands */
#define CFG_CMD		0x04
#define CMD_MSE		0x0002
#define CFG_SHADOW	0x50		/* NVIDIA's ROM shadow word */

static char	sysdir[PATH_MAX];

static long
usec(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000);
}

/* The file path into buf, its newline gone: 0, or -1. */
static int
file_read(const char *path, char *buf, size_t len)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = read(fd, buf, len - 1);
	(void)close(fd);
	if (n < 0)
		return (-1);
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return (0);
}

/* A sysfs file of dev into buf, its newline gone: 0, or -1. */
static int
sys_read(const char *dev, const char *name, char *buf, size_t len)
{
	char	path[PATH_MAX];

	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/%s", dev,
	    name);
	return (file_read(path, buf, len));
}

/* n bytes of dev's config space at off, through sysfs. */
static int
cfg_rd(const char *dev, unsigned int off, void *v, size_t n)
{
	char	path[PATH_MAX];
	int	fd, ok;

	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config",
	    dev);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	ok = pread(fd, v, n, off) == (ssize_t)n;
	(void)close(fd);
	return (ok ? 0 : -1);
}

/* The offset of dev's capability id (standard list), or 0. */
static unsigned int
cap_find(const char *dev, uint8_t id)
{
	uint8_t		p = 0, c[2];
	int		i;

	if (cfg_rd(dev, 0x34, &p, 1) != 0)
		return (0);
	for (i = 0; p != 0 && i < 48; i++) {
		if (cfg_rd(dev, p & 0xfc, c, 2) != 0)
			return (0);
		if (c[0] == id)
			return (p & 0xfc);
		p = c[1];
	}
	return (0);
}

/* The offset of dev's extended capability id, or 0. */
static unsigned int
ecap_find(const char *dev, uint16_t id)
{
	uint32_t	h;
	unsigned int	p = 0x100;
	int		i;

	for (i = 0; p >= 0x100 && i < 64; i++) {
		if (cfg_rd(dev, p, &h, 4) != 0 || h == 0 || h == ~0U)
			return (0);
		if ((h & 0xffff) == id)
			return (p);
		p = h >> 20;
	}
	return (0);
}

/* Device Status (PCIe capability + 0x0a), its four error bits. */
static void
dev_status(const char *what, const char *dev)
{
	unsigned int	cap = cap_find(dev, 0x10);
	uint16_t	st = 0;

	if (cap == 0 || cfg_rd(dev, cap + 0x0a, &st, 2) != 0)
		printf("%s_devsta unread\n", what);
	else
		printf("%s_devsta 0x%04x errors 0x%x\n", what, st, st & 0xf);
}

/*
 * The images from off: each 0x55 0xAA, its PCIR at the word at 0x18,
 * its length in 512-byte units at PCIR + 0x10, its last-image flag at
 * PCIR + 0x15 bit 7, its code type at PCIR + 0x14.  kern is the
 * kernel's walk: it ends at the last-image flag and returns the length
 * it covers (rom.c, pci_get_rom_size); otherwise every image is said
 * until one does not begin with 0x55 0xAA.
 */
static size_t
walk(const uint8_t *rom, size_t size, int kern)
{
	size_t		at = 0, pcir, len;
	unsigned int	n = 0;
	int		last;

	while (at + 0x1a <= size && rom[at] == 0x55 && rom[at + 1] == 0xaa) {
		pcir = at + (size_t)(rom[at + 0x18] | rom[at + 0x19] << 8);
		if (pcir + 0x18 > size || memcmp(rom + pcir, "PCIR", 4) != 0)
			break;
		len = (size_t)(rom[pcir + 0x10] | rom[pcir + 0x11] << 8) *
		    512;
		last = (rom[pcir + 0x15] & 0x80) != 0;
		if (!kern)
			printf("image %u at 0x%zx length 0x%zx code_type 0x%02x"
			    " last %d\n", n, at, len, rom[pcir + 0x14], last);
		n++;
		if (len == 0)
			break;
		at += len;
		if (at >= size || (kern && last))
			break;
	}
	return (at < size ? at : size);
}

/* The sysfs rom file read whole, for the record only. */
static void
sysfs_rom(const char *dev)
{
	struct sha256_ctx	 c;
	uint8_t			 d[SHA256_LEN], buf[CHUNK];
	char			 path[PATH_MAX], hex[SHA256_HEX];
	ssize_t			 n;
	size_t			 tot = 0;
	int			 fd;

	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/rom", dev);
	if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0 ||
	    write(fd, "1", 1) != 1) {
		printf("sysfs_rom unreadable: %s\n", strerror(errno));
		if (fd >= 0)
			(void)close(fd);
		return;
	}
	sha256_init(&c);
	while ((n = pread(fd, buf, sizeof(buf), (off_t)tot)) > 0) {
		sha256_update(&c, buf, (size_t)n);
		tot += (size_t)n;
	}
	(void)pwrite(fd, "0", 1, 0);
	(void)close(fd);
	sha256_final(&c, d);
	sha256_tohex(d, hex);
	printf("sysfs_rom bytes %zu sha256 %s\n", tot, hex);
}

static void
usage(void)
{
	fprintf(stderr, "usage: gpu_rom_probe [-rs] dddd:bb:dd.f\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	struct vfio_group_status	 gs = { .argsz = sizeof(gs) };
	struct vfio_device_info		 di = { .argsz = sizeof(di) };
	struct vfio_region_info		 ri = { .argsz = sizeof(ri) };
	struct vfio_region_info		 ci = { .argsz = sizeof(ci) };
	struct vfio_pci_hot_reset_info	*hr;
	struct sha256_ctx		 c;
	char				 buf[PATH_MAX + 64], link[PATH_MAX];
	char				 hex[SHA256_HEX];
	char				 port[32];
	const char			*dev;
	uint8_t				*rom = NULL, d[SHA256_LEN];
	uint32_t			 shadow = 0, v;
	uint16_t			 cmd;
	unsigned int			 ats;
	unsigned long long		 rs, re, rf;
	size_t				 got = 0;
	ssize_t				 n;
	long				 t;
	int				 ch, sflag = 0, rflag = 0, grp, cfd, gfd, dfd;
	int				 i, rc;
	FILE				*f;
	DIR				*dir;
	struct dirent			*de;

	while ((ch = getopt(argc, argv, "rs")) != -1) {
		switch (ch) {
		case 'r':
			rflag = 1;
			break;
		case 's':
			sflag = 1;
			break;
		default:
			usage();
		}
	}
	if (argc - optind != 1)
		usage();
	dev = argv[optind];
	setvbuf(stdout, NULL, _IOLBF, 0);
	(void)snprintf(sysdir, sizeof(sysdir), "/sys/bus/pci/devices/%s",
	    dev);
	if ((n = readlink(sysdir, link, sizeof(link) - 1)) <= 0)
		err(2, "%s", sysdir);
	link[n] = '\0';
	*strrchr(link, '/') = '\0';
	(void)snprintf(port, sizeof(port), "%s", strrchr(link, '/') + 1);
	(void)snprintf(buf, sizeof(buf), "%s/iommu_group", sysdir);
	if ((n = readlink(buf, link, sizeof(link) - 1)) <= 0)
		err(2, "%s", buf);
	link[n] = '\0';
	grp = atoi(strrchr(link, '/') + 1);
	printf("dev %s port %s group %d\n", dev, port, grp);
	if (sys_read(dev, "driver_override", buf, sizeof(buf)) == 0)
		printf("driver_override %s\n", buf);
	dev_status("gpu", dev);
	dev_status("port", port);
	if (cfg_rd(dev, CFG_SHADOW, &shadow, 4) == 0)
		printf("cfg_0x50 0x%08x\n", shadow);

	/* 3. The members. */
	t = usec();
	(void)snprintf(buf, sizeof(buf), "/sys/kernel/iommu_groups/%d/devices",
	    grp);
	if ((dir = opendir(buf)) != NULL) {
		while ((de = readdir(dir)) != NULL)
			if (de->d_name[0] != '.')
				printf("member %s\n", de->d_name);
		(void)closedir(dir);
	}
	printf("t_members_us %ld\n", usec() - t);

	/* 4. The attach, no memory mapped. */
	t = usec();
	(void)snprintf(buf, sizeof(buf), "/dev/vfio/%d", grp);
	if ((cfd = open("/dev/vfio/vfio", O_RDWR | O_CLOEXEC)) < 0 ||
	    (gfd = open(buf, O_RDWR | O_CLOEXEC)) < 0)
		err(2, "/dev/vfio");
	if (ioctl(gfd, VFIO_GROUP_GET_STATUS, &gs) != 0 ||
	    (gs.flags & VFIO_GROUP_FLAGS_VIABLE) == 0)
		errx(2, "the group is not viable");
	if (ioctl(gfd, VFIO_GROUP_SET_CONTAINER, &cfd) != 0)
		err(2, "VFIO_GROUP_SET_CONTAINER");
	if (ioctl(cfd, VFIO_SET_IOMMU, VFIO_TYPE1v2_IOMMU) != 0) {
		printf("check3 refused: %s\n", strerror(errno));
		return (2);
	}
	if (file_read("/sys/module/vfio_iommu_type1/parameters/"
	    "allow_unsafe_interrupts", buf, sizeof(buf)) == 0)
		printf("allow_unsafe_interrupts %s\n", buf);
	printf("check3 proven\nt_attach_us %ld\n", usec() - t);

	/* 5. The device and its reset flag. */
	t = usec();
	if ((dfd = ioctl(gfd, VFIO_GROUP_GET_DEVICE_FD, dev)) < 0)
		err(2, "VFIO_GROUP_GET_DEVICE_FD");
	if (ioctl(dfd, VFIO_DEVICE_GET_INFO, &di) != 0)
		err(2, "VFIO_DEVICE_GET_INFO");
	printf("device_flags 0x%x reset %d regions %u\nt_open_us %ld\n",
	    di.flags, (di.flags & VFIO_DEVICE_FLAGS_RESET) != 0,
	    di.num_regions, usec() - t);

	/* 6. The hot-reset probe. */
	t = usec();
	hr = calloc(1, sizeof(*hr) + 8 * sizeof(hr->devices[0]));
	if (hr == NULL)
		err(2, "calloc");
	hr->argsz = sizeof(*hr) + 8 * sizeof(hr->devices[0]);
	if (ioctl(dfd, VFIO_DEVICE_GET_PCI_HOT_RESET_INFO, hr) != 0)
		printf("hot_reset none: %s\n", strerror(errno));
	else
		for (i = 0; i < (int)hr->count && i < 8; i++)
			printf("hot_reset reaches %04x:%02x:%02x.%x group %u\n",
			    hr->devices[i].segment, hr->devices[i].bus,
			    hr->devices[i].devfn >> 3,
			    hr->devices[i].devfn & 7, hr->devices[i].group_id);
	free(hr);
	printf("t_hot_reset_info_us %ld\n", usec() - t);

	/* 7. ATS Control, for the log. */
	if ((ats = ecap_find(dev, 0x000f)) == 0)
		printf("ats none\n");
	else if (cfg_rd(dev, ats + 6, &cmd, 2) == 0)
		printf("ats control 0x%04x enable %d\n", cmd, cmd >> 15);

	/* 8. Where the ROM comes from: resource's seventh line. */
	(void)snprintf(buf, sizeof(buf), "%s/resource", sysdir);
	if ((f = fopen(buf, "r")) == NULL)
		err(2, "%s", buf);
	for (i = 0; i < 7 && fgets(link, sizeof(link), f) != NULL; i++)
		;
	(void)fclose(f);
	rs = re = rf = 0;
	(void)sscanf(link, "%llx %llx %llx", &rs, &re, &rf);
	printf("rom_bar 0x%llx-0x%llx flags 0x%llx source %s\n", rs, re, rf,
	    rs != 0 ? "card" : "boot copy");

	/* 9. The ROM, with Memory Space Enable set through VFIO. */
	t = usec();
	ci.index = VFIO_PCI_CONFIG_REGION_INDEX;
	if (ioctl(dfd, VFIO_DEVICE_GET_REGION_INFO, &ci) != 0)
		err(2, "config region");
	if (pread(dfd, &cmd, 2, (off_t)(ci.offset + CFG_CMD)) != 2)
		err(2, "command");
	cmd |= CMD_MSE;
	if (pwrite(dfd, &cmd, 2, (off_t)(ci.offset + CFG_CMD)) != 2)
		err(2, "command");
	if (sflag) {
		v = shadow | 1;
		if (pwrite(dfd, &v, 4, (off_t)(ci.offset + CFG_SHADOW)) != 4)
			err(2, "cfg 0x50");
		(void)pread(dfd, &v, 4, (off_t)(ci.offset + CFG_SHADOW));
		printf("cfg_0x50_set 0x%08x\n", v);
	}
	ri.index = VFIO_PCI_ROM_REGION_INDEX;
	rc = 1;
	if (ioctl(dfd, VFIO_DEVICE_GET_REGION_INFO, &ri) != 0 ||
	    ri.size == 0 || (ri.flags & VFIO_REGION_INFO_FLAG_READ) == 0)
		printf("rom no ROM image (size %llu flags 0x%x)\n",
		    (unsigned long long)ri.size, ri.flags);
	else if (ri.size > ROM_MAX || (rom = malloc(ri.size)) == NULL)
		printf("rom unreadable: size %llu\n",
		    (unsigned long long)ri.size);
	else {
		sha256_init(&c);
		while (got < ri.size && (n = pread(dfd, rom + got, CHUNK,
		    (off_t)(ri.offset + got))) > 0) {
			sha256_update(&c, rom + got, (size_t)n);
			got += (size_t)n;
		}
		sha256_final(&c, d);
		sha256_tohex(d, hex);
		if (got != ri.size)
			printf("rom unreadable: %zu of %llu bytes\n", got,
			    (unsigned long long)ri.size);
		else {
			rc = 0;
			printf("rom size %llu flags 0x%x sha256 %s\n",
			    (unsigned long long)ri.size, ri.flags, hex);
			printf("rom head %02x %02x %02x %02x (%s)\n", rom[0],
			    rom[1], rom[2], rom[3], rom[0] == 0x55 &&
			    rom[1] == 0xaa ? "0x55 0xAA" : "not 0x55 0xAA");
			printf("rom watched %zu of %zu\n",
			    walk(rom, got, 1), got);
			(void)walk(rom, got, 0);
			for (n = (ssize_t)got; n > 0 && rom[n - 1] == 0xff;
			    n--)
				;
			printf("rom last_non_ff 0x%zx\n", (size_t)n);
		}
	}
	printf("t_rom_us %ld\n", usec() - t);
	if (sflag && pwrite(dfd, &shadow, 4,
	    (off_t)(ci.offset + CFG_SHADOW)) != 4)
		warn("cfg 0x50 back");

	/* 10. Detach: the device closed (its reset), the group unset. */
	t = usec();
	(void)close(dfd);
	if (ioctl(gfd, VFIO_GROUP_UNSET_CONTAINER) != 0)
		warn("VFIO_GROUP_UNSET_CONTAINER");
	(void)close(gfd);
	(void)close(cfd);
	printf("t_detach_us %ld\n", usec() - t);
	if (rflag)
		sysfs_rom(dev);
	dev_status("gpu_after", dev);
	free(rom);
	return (rc);
}
