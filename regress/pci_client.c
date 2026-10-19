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
 * pci_client -- the guest's half of test_vm_pci.sh, run as /init in the
 * guest (doc/design-vm-pci.md).  It reads what the guest's kernel
 * made of the VM's PCI bus, from the /sys and /proc it mounts, and says
 * it on the console:
 *
 *	pci_client: function 0000:00:01.0 1af4:1044 driver virtio-pci
 *	pci_client: 0000:00:01.0 BAR 0 0x... BAR 2 0x...
 *	pci_client: 0000:00:01.0 2 PCI-MSIX vectors
 *
 * after a line for each virtio device, "pci_client: virtio virtioN
 * device 0x0005", a line a function on the bus, or "pci_client: bus 0
 * empty"; its BARs as the kernel has them; the MSI-X vectors
 * /proc/interrupts names for it.  Then, with an entropy device bound to
 * virtio-pci, it reads 1 MiB from /dev/hwrng and says the count of the
 * queue's vector before and after:
 *
 *	pci_client: hwrng virtio_rng.0 1048576 bytes, vector A to B
 *
 * with an AHCI disk bound to ahci (a device passed through, check-vfio's
 * INTx leg), 1 MiB of /dev/sda past the page cache, its cksum(1) CRC, and
 * the count of its INTx line, GSI 16, before and after:
 *
 *	pci_client: sda 1048576 bytes cksum C, line 16 A to B
 *
 * and, with a disk, after those route commits, a read of /dev/vda past
 * the page cache and the count of the disk's IO-APIC line before and
 * after:
 *
 *	pci_client: vda 4096 bytes, line 6 A to B
 *
 * Then "pci_client: done", and it powers the guest off; as PID 1 it may
 * not exit.  A step that fails says "pci_client: FAIL <step>" and powers
 * off the same way.  Static and alone in its initramfs.
 */

#define _GNU_SOURCE	/* O_DIRECT */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PC_DEVICES	"/sys/bus/pci/devices"
#define PC_RNG		"/sys/class/misc/hw_random/rng_current"
#define PC_RNG_BYTES	(1024 * 1024)
#define PC_DISK_LINE	" 6-fasteoi"	/* the disk's IO-APIC pin, VBLK_IRQ */
#define PC_WAIT_MS	5000
#define PC_POLL_MS	10
#define PC_BLOCK	4096
#define PC_SATA_BYTES	(1024 * 1024)
#define PC_SATA_CHUNK	(64 * 1024)
#define PC_SATA_LINE	" 16-fasteoi"	/* the first INTx line, a GSI */

/*
 * Off, once the console has sent what it holds: the tty drains it after
 * the write returns, and the kernel's last line would cut it.
 */
static void
off(void)
{
	fflush(stdout);
	(void)tcdrain(STDOUT_FILENO);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static void
fail(const char *step)
{
	printf("pci_client: FAIL %s: %s\n", step, strerror(errno));
	off();
}

/* devtmpfs, sysfs, proc, the console as stdout, and its alone. */
static void
setup(void)
{
	int	fd;

	(void)mkdir("/dev", 0755);
	(void)mkdir("/sys", 0755);
	(void)mkdir("/proc", 0755);
	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) != 0 &&
	    errno != EBUSY)
		fail("mount devtmpfs");
	if ((fd = open("/dev/console", O_WRONLY)) >= 0) {
		(void)dup2(fd, STDOUT_FILENO);
		if (fd != STDOUT_FILENO)
			(void)close(fd);
	}
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0)
		fail("mount sysfs");
	if (mount("proc", "/proc", "proc", 0, NULL) != 0)
		fail("mount proc");
	/* The kernel's later lines off the console, out of the client's. */
	if ((fd = open("/proc/sys/kernel/printk", O_WRONLY)) >= 0) {
		(void)write(fd, "1", 1);
		(void)close(fd);
	}
}

/* The first line of a file, its newline cut; "" when there is none. */
static void
line(const char *path, char *buf, size_t n)
{
	FILE	*f;

	buf[0] = '\0';
	if ((f = fopen(path, "r")) == NULL)
		return;
	if (fgets(buf, (int)n, f) == NULL)
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	(void)fclose(f);
}

/*
 * The interrupts /proc/interrupts says of each line whose text holds
 * what and what2: their count, summed over the CPUs; the lines found in
 * *nlines.
 */
/* What each function on the bus is bound to: an entropy device, a disk. */
static int	bound_rng, bound_ahci;

static uint64_t
interrupts(const char *what, const char *what2, int *nlines)
{
	FILE		*f;
	char		 buf[1024], *p, *e;
	uint64_t	 sum = 0, v;

	*nlines = 0;
	if ((f = fopen("/proc/interrupts", "r")) == NULL)
		return (0);
	while (fgets(buf, sizeof(buf), f) != NULL) {
		if (strstr(buf, what) == NULL || strstr(buf, what2) == NULL)
			continue;
		(*nlines)++;
		p = strchr(buf, ':');
		if (p == NULL)
			continue;
		for (p++;; p = e) {
			v = strtoull(p, &e, 10);
			if (e == p)
				break;
			sum += v;
		}
	}
	(void)fclose(f);
	return (sum);
}

/* Each function on the bus: its ids, its driver, its BARs, its vectors. */
static int
functions(void)
{
	DIR		*d;
	struct dirent	*de;
	char		 path[512], buf[256], drv[256], vendor[16], dev[16];
	char		 msix[sizeof(de->d_name) + 16];
	unsigned long long	b0 = 0, b2 = 0, e0 = 0, e2 = 0;
	FILE		*f;
	ssize_t		 r;
	int		 n = 0, i, nv;

	if ((d = opendir(PC_DEVICES)) == NULL)
		fail("open " PC_DEVICES);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		n++;
		(void)snprintf(path, sizeof(path), PC_DEVICES "/%s/vendor",
		    de->d_name);
		line(path, vendor, sizeof(vendor));
		(void)snprintf(path, sizeof(path), PC_DEVICES "/%s/device",
		    de->d_name);
		line(path, dev, sizeof(dev));
		(void)snprintf(path, sizeof(path), PC_DEVICES "/%s/driver",
		    de->d_name);
		r = readlink(path, buf, sizeof(buf) - 1);
		buf[r < 0 ? 0 : r] = '\0';
		(void)snprintf(drv, sizeof(drv), "%s",
		    strrchr(buf, '/') != NULL ? strrchr(buf, '/') + 1 : "none");
		if (strcmp(drv, "virtio-pci") == 0)
			bound_rng = 1;
		if (strcmp(drv, "ahci") == 0)
			bound_ahci = 1;
		printf("pci_client: function %s %s:%s driver %s\n", de->d_name,
		    vendor + (strncmp(vendor, "0x", 2) == 0 ? 2 : 0),
		    dev + (strncmp(dev, "0x", 2) == 0 ? 2 : 0), drv);

		(void)snprintf(path, sizeof(path), PC_DEVICES "/%s/resource",
		    de->d_name);
		if ((f = fopen(path, "r")) != NULL) {
			for (i = 0; i < 3 && fgets(buf, sizeof(buf), f) !=
			    NULL; i++) {
				if (i == 0)
					(void)sscanf(buf, "%llx %llx", &b0,
					    &e0);
				if (i == 2)
					(void)sscanf(buf, "%llx %llx", &b2,
					    &e2);
			}
			(void)fclose(f);
		}
		printf("pci_client: %s BAR 0 0x%llx-0x%llx BAR 2 "
		    "0x%llx-0x%llx\n", de->d_name, b0, e0, b2, e2);
		(void)snprintf(msix, sizeof(msix), "PCI-MSIX-%s", de->d_name);
		(void)interrupts(msix, "-edge", &nv);
		printf("pci_client: %s %d PCI-MSIX vectors\n", de->d_name, nv);
	}
	(void)closedir(d);
	if (n == 0)
		printf("pci_client: bus 0 empty\n");
	fflush(stdout);
	return (n);
}

/*
 * Each virtio device the guest's kernel found, on the bus or on
 * virtio-mmio, by its device id: 5 is the balloon, which a VM with a
 * whole GPU has not (test_vfio_boot.sh).
 */
static void
virtio(void)
{
	DIR		*d;
	struct dirent	*de;
	char		 path[512], id[16];

	if ((d = opendir("/sys/bus/virtio/devices")) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/virtio/devices/%s/device", de->d_name);
		line(path, id, sizeof(id));
		printf("pci_client: virtio %s device %s\n", de->d_name, id);
	}
	(void)closedir(d);
	fflush(stdout);
}

/* The node at path, once its driver has made it; -1 if it never does. */
static int
wait_open(const char *path, int flags)
{
	struct timespec	ts = { 0, PC_POLL_MS * 1000 * 1000 };
	int		fd, i;

	for (i = 0; i < PC_WAIT_MS / PC_POLL_MS; i++) {
		if ((fd = open(path, flags)) >= 0)
			return (fd);
		(void)nanosleep(&ts, NULL);
	}
	return (-1);
}

/* 1 MiB from /dev/hwrng, and the queue's vector before and after. */
static void
hwrng(void)
{
	static char	buf[PC_BLOCK];
	char		cur[64];
	uint64_t	a, b;
	ssize_t		r;
	size_t		got = 0;
	int		fd, nv;

	if ((fd = wait_open("/dev/hwrng", O_RDONLY)) < 0)
		fail("open /dev/hwrng");
	line(PC_RNG, cur, sizeof(cur));
	a = interrupts("PCI-MSIX-", "-input", &nv);
	while (got < PC_RNG_BYTES) {
		r = read(fd, buf, sizeof(buf));
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			fail("read /dev/hwrng");
		got += (size_t)r;
	}
	(void)close(fd);
	b = interrupts("PCI-MSIX-", "-input", &nv);
	printf("pci_client: hwrng %s %zu bytes, vector %llu to %llu\n", cur,
	    got, (unsigned long long)a, (unsigned long long)b);
	fflush(stdout);
}

/* A block of /dev/vda past the page cache, and the disk's line. */
static void
disk(void)
{
	void		*buf;
	uint64_t	 a, b;
	ssize_t		 r;
	int		 fd, nl;

	if ((fd = open("/dev/vda", O_RDONLY | O_DIRECT)) < 0) {
		printf("pci_client: no disk\n");
		return;
	}
	if (posix_memalign(&buf, PC_BLOCK, PC_BLOCK) != 0)
		fail("posix_memalign");
	a = interrupts("IO-APIC", PC_DISK_LINE, &nl);
	if ((r = pread(fd, buf, PC_BLOCK, 0)) != PC_BLOCK)
		fail("read /dev/vda");
	b = interrupts("IO-APIC", PC_DISK_LINE, &nl);
	(void)close(fd);
	free(buf);
	printf("pci_client: vda %zd bytes, line 6 %llu to %llu\n", r,
	    (unsigned long long)a, (unsigned long long)b);
	fflush(stdout);
}

/*
 * POSIX cksum's CRC, one byte on: the polynomial 0x04c11db7, the high bit
 * first, as cksum(1) computes it.
 */
static uint32_t
crc_byte(uint32_t crc, uint8_t b)
{
	int	i;

	crc ^= (uint32_t)b << 24;
	for (i = 0; i < 8; i++)
		crc = crc & 0x80000000U ? crc << 1 ^ 0x04c11db7U : crc << 1;
	return (crc);
}

/*
 * PC_SATA_BYTES of the AHCI disk past the page cache, which the device
 * writes into guest RAM by DMA, their cksum(1) CRC, and the disk's INTx
 * line, its first GSI, before and after.
 */
static void
sata(void)
{
	void		*buf;
	uint64_t	 a, b, n;
	uint32_t	 crc = 0;
	size_t		 got = 0, k;
	ssize_t		 r;
	int		 fd, nl;

	if ((fd = wait_open("/dev/sda", O_RDONLY | O_DIRECT)) < 0)
		fail("open /dev/sda");
	if (posix_memalign(&buf, PC_BLOCK, PC_SATA_CHUNK) != 0)
		fail("posix_memalign");
	a = interrupts(PC_SATA_LINE, "ahci", &nl);
	while (got < PC_SATA_BYTES) {
		r = pread(fd, buf, PC_SATA_CHUNK, (off_t)got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			fail("read /dev/sda");
		for (k = 0; k < (size_t)r; k++)
			crc = crc_byte(crc, ((uint8_t *)buf)[k]);
		got += (size_t)r;
	}
	b = interrupts(PC_SATA_LINE, "ahci", &nl);
	(void)close(fd);
	free(buf);
	for (n = got; n != 0; n >>= 8)
		crc = crc_byte(crc, (uint8_t)n);
	printf("pci_client: sda %zu bytes cksum %u, line 16 %llu to %llu\n",
	    got, ~crc, (unsigned long long)a, (unsigned long long)b);
	fflush(stdout);
}

int
main(void)
{
	setup();
	virtio();
	(void)functions();
	if (bound_rng)
		hwrng();
	if (bound_ahci)
		sata();
	disk();
	printf("pci_client: done\n");
	off();
	return (0);
}
