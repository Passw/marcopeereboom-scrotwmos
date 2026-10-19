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
 *	pci_client: 0000:00:01.0 pin A
 *	pci_client: 0000:00:01.0 BAR 0 0x... BAR 2 0x...
 *	pci_client: 0000:00:01.0 2 PCI-MSIX vectors
 *
 * after a line for each virtio device, "pci_client: virtio virtioN
 * device 0x0005", a line a function on the bus, or "pci_client: bus 0
 * empty"; its Interrupt Pin; its BARs as the kernel has them; the MSI-X
 * vectors /proc/interrupts names for it.  Then, with an entropy device
 * bound to virtio-pci, it reads 1 MiB from /dev/hwrng and says the count
 * of the queue's vector before and after:
 *
 *	pci_client: hwrng virtio_rng.0 1048576 bytes, vector A to B
 *
 * with a disk passed through (check-vfio's legs) bound to its driver, an
 * AHCI disk to ahci, an NVMe disk to nvme, an SD card's host to
 * sdhci-pci, 1 MiB of each past the page cache, its cksum(1) CRC, and
 * the count of its driver's interrupts before and after, with the first
 * line's IRQ, chip and type and the number of lines:
 *
 *	pci_client: sda 1048576 bytes cksum C, irq 24 PCI-MSI-0000:00:02.0
 *	    0-edge A to B, 1 lines
 *
 * or, with /storm in its initramfs, the storm of check-vfio's storm leg
 * instead (storm, below);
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

#include <linux/pci_regs.h>

#include <sys/mman.h>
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
/*
 * The storm: the AHCI disk's function, an IOVA nothing is mapped at (L2's
 * RAM ends below it), how long, the FIS area in the command list's page;
 * AHCI's registers (Serial ATA AHCI 1.3.1, 3.1 and 3.3).
 */
#define PC_STORM	"/storm"	/* in the initramfs: this run is one */
#define PC_STORM_FN	"0000:00:02.0"
#define PC_STORM_IOVA	0x40000000U
#define PC_STORM_S	10
#define PC_STORM_FIS	0x400
#define AHCI_GHC	0x04
#define AHCI_GHC_AE	0x80000000U
#define PX_CLB		0x100	/* port 0's */
#define PX_CLBU		0x104
#define PX_FB		0x108
#define PX_FBU		0x10c
#define PX_IS		0x110
#define PX_CMD		0x118
#define PX_SERR		0x130
#define PX_CI		0x138
#define PX_CMD_ST	0x0001U
#define PX_CMD_FRE	0x0010U
#define PX_CMD_FR	0x4000U
#define PX_CMD_CR	0x8000U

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

/* What each function on the bus is bound to: an entropy device, disks. */
static int	bound_rng, bound_ahci, bound_nvme, bound_sdhci;

/*
 * The interrupts /proc/interrupts says of each line whose text holds
 * what and what2: their count, summed over the CPUs; the lines found in
 * *nlines.
 */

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

/*
 * A function's Interrupt Pin as the guest's kernel read it from config
 * space, which the bus gives a slot's functions one each:
 *
 *	pci_client: 0000:00:02.0 pin A
 */
static void
pin(const char *bdf)
{
	char	path[512];
	uint8_t	cfg[PCI_INTERRUPT_PIN + 1];
	int	fd;

	(void)snprintf(path, sizeof(path), PC_DEVICES "/%s/config", bdf);
	if ((fd = open(path, O_RDONLY)) < 0)
		return;
	if (read(fd, cfg, sizeof(cfg)) == (ssize_t)sizeof(cfg))
		printf("pci_client: %s pin %c\n", bdf, cfg[PCI_INTERRUPT_PIN] ==
		    0 || cfg[PCI_INTERRUPT_PIN] > 4 ? '-' :
		    'A' + cfg[PCI_INTERRUPT_PIN] - 1);
	(void)close(fd);
}

/*
 * The interrupts /proc/interrupts says of each line whose action names
 * what (its last field): their count, summed over the CPUs; the lines
 * found in *nlines, the first one's IRQ in *irq and its chip and type,
 * as "PCI-MSI-0000:00:02.0 0-edge", in chip.
 */
static uint64_t
irqs_of(const char *what, int *irq, char *chip, size_t len, int *nlines)
{
	FILE		*f;
	char		 buf[1024], *p, *e, *c;
	uint64_t	 sum = 0, n;
	size_t		 k;
	int		 i;

	*nlines = 0;
	*irq = -1;
	chip[0] = '\0';
	if ((f = fopen("/proc/interrupts", "r")) == NULL)
		return (0);
	while (fgets(buf, sizeof(buf), f) != NULL) {
		buf[strcspn(buf, "\n")] = '\0';
		i = (int)strtol(buf, &p, 10);
		if (p == buf || *p != ':' || strstr(p, what) == NULL)
			continue;
		for (p++, n = 0;; p = e) {
			n += strtoull(p, &e, 10);
			if (e == p)
				break;
		}
		if (*nlines == 0) {
			*irq = i;
			while (*p == ' ')
				p++;
			c = p;
			for (k = 0; k < 2 && *p != '\0'; k++) {
				p += strcspn(p, " ");
				p += strspn(p, " ");
			}
			for (k = 0; c < p && k < len - 1; c++)
				if (*c != ' ' || (k > 0 && chip[k - 1] != ' '))
					chip[k++] = *c;
			while (k > 0 && chip[k - 1] == ' ')
				k--;
			chip[k] = '\0';
		}
		(*nlines)++;
		sum += n;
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
		if (strcmp(drv, "nvme") == 0)
			bound_nvme = 1;
		if (strcmp(drv, "sdhci-pci") == 0)
			bound_sdhci = 1;
		printf("pci_client: function %s %s:%s driver %s\n", de->d_name,
		    vendor + (strncmp(vendor, "0x", 2) == 0 ? 2 : 0),
		    dev + (strncmp(dev, "0x", 2) == 0 ? 2 : 0), drv);
		pin(de->d_name);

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
 * PC_SATA_BYTES of a disk past the page cache, which the device writes
 * into guest RAM by DMA, their cksum(1) CRC, and the interrupts of the
 * lines /proc/interrupts names for its driver, what, before and after:
 * the first line's IRQ and chip, and how many there are.
 *
 *	pci_client: sda 1048576 bytes cksum C, irq 24 PCI-MSI-0000:00:02.0
 *	    0-edge A to B, 1 lines
 */
static void
blk(const char *path, const char *what)
{
	char		 chip[128];
	void		*buf;
	uint64_t	 a, b, n;
	uint32_t	 crc = 0;
	size_t		 got = 0, k;
	ssize_t		 r;
	int		 fd, nl, irq;

	if ((fd = wait_open(path, O_RDONLY | O_DIRECT)) < 0)
		fail(path);
	if (posix_memalign(&buf, PC_BLOCK, PC_SATA_CHUNK) != 0)
		fail("posix_memalign");
	a = irqs_of(what, &irq, chip, sizeof(chip), &nl);
	while (got < PC_SATA_BYTES) {
		r = pread(fd, buf, PC_SATA_CHUNK, (off_t)got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			fail(path);
		for (k = 0; k < (size_t)r; k++)
			crc = crc_byte(crc, ((uint8_t *)buf)[k]);
		got += (size_t)r;
	}
	b = irqs_of(what, &irq, chip, sizeof(chip), &nl);
	(void)close(fd);
	free(buf);
	for (n = got; n != 0; n >>= 8)
		crc = crc_byte(crc, (uint8_t)n);
	printf("pci_client: %s %zu bytes cksum %u, irq %d %s %llu to %llu, "
	    "%d lines\n", strrchr(path, '/') + 1, got, ~crc, irq, chip,
	    (unsigned long long)a, (unsigned long long)b, nl);
	fflush(stdout);
}

/* A virtual address's physical one, from the page map; 0 when unknown. */
static uint64_t
phys(const void *p)
{
	uint64_t	e = 0;
	long		pg = sysconf(_SC_PAGESIZE);
	int		fd;

	if ((fd = open("/proc/self/pagemap", O_RDONLY)) < 0)
		return (0);
	if (pread(fd, &e, sizeof(e), (off_t)((uintptr_t)p / (uintptr_t)pg *
	    sizeof(e))) != (ssize_t)sizeof(e))
		e = 0;
	(void)close(fd);
	if (!(e & 1ULL << 63) || (e & ((1ULL << 55) - 1)) == 0)
		return (0);
	return ((e & ((1ULL << 55) - 1)) * (uint64_t)pg);
}

static uint32_t
rd32(volatile uint8_t *r, uint32_t off)
{
	return (*(volatile uint32_t *)(r + off));
}

static void
wr32(volatile uint8_t *r, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(r + off) = v;
}

/*
 * The storm (check-vfio's storm leg; doc/design-vm-vfio.md, Risk 13):
 * the AHCI disk at 00:02.0 taken from its driver and driven from here,
 * through its registers in BAR 5.  Port 0's command list is a page of
 * guest RAM whose first command points its table at PC_STORM_IOVA,
 * which L1 never mapped for the device, and the command is issued again
 * and again for PC_STORM_S seconds: each issue is a DMA the IOMMU
 * refuses, a fault for L1's kernel.
 *
 *	pci_client: storm N commands, the table at 0x40000000
 */
static void
storm(void)
{
	struct timespec	 t0, t;
	volatile uint8_t *abar;
	uint8_t		*page;
	uint64_t	 pa, n = 0;
	uint16_t	 cmd;
	int		 fd, i;

	if ((fd = open("/sys/bus/pci/drivers/ahci/unbind", O_WRONLY)) >= 0) {
		(void)write(fd, PC_STORM_FN, strlen(PC_STORM_FN));
		(void)close(fd);
	}
	if ((fd = open(PC_DEVICES "/" PC_STORM_FN "/enable", O_WRONLY)) < 0 ||
	    write(fd, "1", 1) != 1)
		fail("storm: enable");
	(void)close(fd);
	if ((fd = open(PC_DEVICES "/" PC_STORM_FN "/config", O_RDWR)) < 0 ||
	    pread(fd, &cmd, sizeof(cmd), PCI_COMMAND) != sizeof(cmd))
		fail("storm: config");
	cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
	if (pwrite(fd, &cmd, sizeof(cmd), PCI_COMMAND) != sizeof(cmd))
		fail("storm: command");
	(void)close(fd);
	if ((fd = open(PC_DEVICES "/" PC_STORM_FN "/resource5", O_RDWR)) < 0 ||
	    (abar = mmap(NULL, PC_BLOCK, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0)) == MAP_FAILED)
		fail("storm: BAR 5");
	(void)close(fd);
	if (posix_memalign((void **)&page, PC_BLOCK, PC_BLOCK) != 0 ||
	    mlock(page, PC_BLOCK) != 0)
		fail("storm: page");
	memset(page, 0, PC_BLOCK);
	if ((pa = phys(page)) == 0)
		fail("storm: the page's address");
	/* Command 0: a 5-dword FIS, no data, its table where nothing is. */
	page[0] = 5;
	wr32(page, 8, PC_STORM_IOVA);

	wr32(abar, AHCI_GHC, rd32(abar, AHCI_GHC) | AHCI_GHC_AE);
	wr32(abar, PX_CMD, rd32(abar, PX_CMD) & ~(PX_CMD_ST | PX_CMD_FRE));
	for (i = 0; i < 500 && (rd32(abar, PX_CMD) & (PX_CMD_CR |
	    PX_CMD_FR)); i++)
		(void)usleep(1000);
	wr32(abar, PX_SERR, 0xffffffff);
	wr32(abar, PX_IS, 0xffffffff);
	wr32(abar, PX_CLB, (uint32_t)pa);
	wr32(abar, PX_CLBU, (uint32_t)(pa >> 32));
	wr32(abar, PX_FB, (uint32_t)(pa + PC_STORM_FIS));
	wr32(abar, PX_FBU, (uint32_t)((pa + PC_STORM_FIS) >> 32));
	wr32(abar, PX_CMD, rd32(abar, PX_CMD) | PX_CMD_FRE);
	wr32(abar, PX_CMD, rd32(abar, PX_CMD) | PX_CMD_ST);
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	for (t = t0; t.tv_sec - t0.tv_sec < PC_STORM_S;) {
		wr32(abar, PX_CI, 1);
		if ((++n & 1023) == 0)
			(void)clock_gettime(CLOCK_MONOTONIC, &t);
	}
	wr32(abar, PX_CMD, rd32(abar, PX_CMD) & ~PX_CMD_ST);
	printf("pci_client: storm %llu commands, the table at 0x%x\n",
	    (unsigned long long)n, PC_STORM_IOVA);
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
	if (access(PC_STORM, F_OK) == 0)
		storm();
	else {
		if (bound_ahci)
			blk("/dev/sda", "ahci");
		if (bound_nvme)
			blk("/dev/nvme0n1", "nvme0q");
		if (bound_sdhci)
			blk("/dev/mmcblk0", "mmc0");
	}
	disk();
	printf("pci_client: done\n");
	off();
	return (0);
}
