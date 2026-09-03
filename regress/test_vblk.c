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
 * test_vblk — the virtio-mmio block device model, without KVM.
 *
 * The test plays the Linux driver, as test_vcon does for the console:
 * a split virtqueue laid out in "guest" RAM between two PROT_NONE
 * guard pages, the register block driven through vblk_mmio() with the
 * driver's 32-bit accesses, and a backing file of known content.  The
 * device is synchronous, so every answer is in the used ring when
 * QueueNotify returns; there is nothing to wait for.
 *
 * Positive cases are the driver's real requests.  The negative cases
 * are the point of the file: a request that is well-formed but wrong
 * gets IOERR and touches nothing, a type we do not serve gets UNSUPP,
 * and a chain that cannot be answered halts the guest as hostile and
 * nothing else.  The whole run sits under a watchdog.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(16ULL << 20)	/* room for one oversize request */
#define QNUM		VBLK_QUEUE_MAX
#define WATCHDOG_S	60
#define FILE_SECTORS	256ULL		/* the disk: 128 KiB of pattern */

/* Guest layout: the rings in one page, buffers above. */
#define Q_DESC		0x10000ULL
#define Q_AVAIL		0x10800ULL
#define Q_USED		0x10c00ULL
#define HDR_BUF		0x20000ULL
#define STATUS_BUF	0x20100ULL
#define DATA_BUF	0x30000ULL	/* up to the top of RAM */

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

static struct vm	vm;
static int		disk = -1;	/* the backing file, read-write */
static uint16_t		avail_idx;
static uint16_t		next_used;
static int		halts;		/* vm_halt() calls */

/* The VMM core's side of vm_halt(), without KVM: record and count. */
int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	vmm_halt = why;
	halts++;
}

/* A guard-page hit or the watchdog: die the normal way, loudly. */
static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* --- register block, as the driver touches it --------------------------- */

static uint32_t
reg_read(uint64_t off)
{
	uint8_t		data[8];
	uint32_t	v;

	memset(data, 0, sizeof(data));
	if (vblk_mmio(&vm, VBLK_MMIO_BASE + off, 4, data, 0) != 1)
		errx(1, "read 0x%llx not ours", (unsigned long long)off);
	memcpy(&v, data, sizeof(v));
	return (v);
}

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (vblk_mmio(&vm, VBLK_MMIO_BASE + off, 4, data, 1) != 1)
		errx(1, "write 0x%llx not ours", (unsigned long long)off);
}

/* --- guest memory, as the driver lays it out ---------------------------- */

static uint8_t *
gpa(uint64_t addr)
{
	return (vm.ram + addr);
}

static void
st16(uint64_t addr, uint16_t v)
{
	__atomic_store_n((uint16_t *)gpa(addr), v, __ATOMIC_RELEASE);
}

static uint16_t
ld16(uint64_t addr)
{
	return (__atomic_load_n((uint16_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

static uint32_t
ld32(uint64_t addr)
{
	return (__atomic_load_n((uint32_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

static void
desc_set(uint16_t i, uint64_t addr, uint32_t len, uint16_t flags,
    uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(gpa(Q_DESC + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static void
avail_push(uint16_t head)
{
	st16(Q_AVAIL + VRING_AVAIL_RING(avail_idx % QNUM), head);
	avail_idx++;
	st16(Q_AVAIL + VRING_AVAIL_IDX, avail_idx);
}

static uint16_t
used_idx(void)
{
	return (ld16(Q_USED + VRING_USED_IDX));
}

static void
used_elem(uint16_t i, uint32_t *id, uint32_t *len)
{
	*id = ld32(Q_USED + VRING_USED_ELEM(i % QNUM) +
	    offsetof(struct vring_used_elem, id));
	*len = ld32(Q_USED + VRING_USED_ELEM(i % QNUM) +
	    offsetof(struct vring_used_elem, len));
}

/* --- the driver's setup sequence ----------------------------------------- */

static uint32_t
queue_setup(uint32_t num, uint64_t desc, uint64_t avail, uint64_t used)
{
	reg_write(R_QUEUE_SEL, 0);
	reg_write(R_QUEUE_NUM, num);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)desc);
	reg_write(R_QUEUE_DESC_HI, (uint32_t)(desc >> 32));
	reg_write(R_QUEUE_DRV_LO, (uint32_t)avail);
	reg_write(R_QUEUE_DRV_HI, (uint32_t)(avail >> 32));
	reg_write(R_QUEUE_DEV_LO, (uint32_t)used);
	reg_write(R_QUEUE_DEV_HI, (uint32_t)(used >> 32));
	reg_write(R_QUEUE_READY, 1);
	return (reg_read(R_QUEUE_READY));
}

/* Reset, then negotiate: the driver accepts the given feature words. */
static uint32_t
negotiate(uint32_t feat_lo, uint32_t feat_hi)
{
	reg_write(R_STATUS, 0);
	memset(gpa(Q_DESC), 0, 0x1000);
	avail_idx = 0;
	next_used = 0;
	vmm_halt = 0;
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	reg_write(R_DRV_FEAT_SEL, 1);
	reg_write(R_DRV_FEAT, feat_hi);
	reg_write(R_DRV_FEAT_SEL, 0);
	reg_write(R_DRV_FEAT, feat_lo);
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	return (reg_read(R_STATUS));
}

/* What the device offers, read the way the driver reads it. */
static uint32_t
dev_feat(uint32_t sel)
{
	reg_write(R_DEV_FEAT_SEL, sel);
	return (reg_read(R_DEV_FEAT));
}

/* The probe: accept everything offered, the queue at the sane layout. */
static void
driver_up(void)
{
	(void)negotiate(dev_feat(0), dev_feat(1));
	(void)queue_setup(QNUM, Q_DESC, Q_AVAIL, Q_USED);
	reg_write(R_STATUS, STATUS_LIVE);
}

/* --- requests, as the driver posts them --------------------------------- */

/*
 * One request: header at HDR_BUF, nd data descriptors of dlen bytes
 * each starting at DATA_BUF, status at STATUS_BUF.  dflags is what the
 * data descriptors carry (DESC_F_WRITE for device-writable).  Returns
 * the status byte the device wrote, or 0xff when it answered nothing.
 */
static uint8_t
submit(uint32_t type, uint64_t sector, uint32_t nd, uint32_t dlen,
    uint16_t dflags, uint32_t *used_len)
{
	struct virtio_blk_req	hdr;
	uint32_t		id, i;
	uint16_t		want = (uint16_t)(next_used + 1);

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = type;
	hdr.sector = sector;
	memcpy(gpa(HDR_BUF), &hdr, sizeof(hdr));
	*gpa(STATUS_BUF) = 0xff;

	desc_set(0, HDR_BUF, (uint32_t)sizeof(hdr), DESC_F_NEXT, 1);
	for (i = 0; i < nd; i++)
		desc_set((uint16_t)(1 + i), DATA_BUF + (uint64_t)i * dlen, dlen,
		    (uint16_t)(dflags | DESC_F_NEXT), (uint16_t)(2 + i));
	desc_set((uint16_t)(1 + nd), STATUS_BUF, 1, DESC_F_WRITE, 0);
	avail_push(0);
	reg_write(R_QUEUE_NOTIFY, 0);

	*used_len = 0;
	if (used_idx() != want)
		return (0xff);
	used_elem(next_used, &id, used_len);
	next_used = want;
	if (id != 0)
		errx(1, "used element names chain %u, posted 0", id);
	return (*gpa(STATUS_BUF));
}

/* The pattern sector s carries: every byte is s. */
static void
fill_file(void)
{
	uint8_t		buf[VBLK_SECTOR];
	uint64_t	s;

	for (s = 0; s < FILE_SECTORS; s++) {
		memset(buf, (int)(s & 0xff), sizeof(buf));
		if (pwrite(disk, buf, sizeof(buf), (off_t)(s * VBLK_SECTOR)) !=
		    (ssize_t)sizeof(buf))
			err(1, "pwrite pattern");
	}
}

static int
data_is(uint64_t off, uint32_t len, uint8_t byte)
{
	uint32_t	i;

	for (i = 0; i < len; i++)
		if (gpa(DATA_BUF + off)[i] != byte)
			return (0);
	return (1);
}

static int
file_is(uint64_t sector, uint8_t byte)
{
	uint8_t	buf[VBLK_SECTOR];
	size_t	i;

	if (pread(disk, buf, sizeof(buf), (off_t)(sector * VBLK_SECTOR)) !=
	    (ssize_t)sizeof(buf))
		err(1, "pread back");
	for (i = 0; i < sizeof(buf); i++)
		if (buf[i] != byte)
			return (0);
	return (1);
}

/* --- the cases ----------------------------------------------------------- */

static void
test_probe(void)
{
	uint32_t	st;

	st = negotiate(dev_feat(0), dev_feat(1));
	CHECK((st & VIRTIO_S_FEATURES_OK) != 0,
	    "probe: FEATURES_OK for exactly what was offered");
	CHECK(dev_feat(0) == (VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_FLUSH) &&
	    dev_feat(1) == VF_VERSION_1, "probe: the offer is the four bits");
	st = negotiate(dev_feat(0) & ~VBLK_F_FLUSH, dev_feat(1));
	CHECK((st & VIRTIO_S_FEATURES_OK) == 0,
	    "probe: a driver that drops FLUSH is refused FEATURES_OK");
	st = negotiate(dev_feat(0), dev_feat(1));
	CHECK(reg_read(R_DEVICE_ID) == VMMIO_ID_BLOCK &&
	    reg_read(R_MAGIC) == VMMIO_MAGIC && reg_read(R_VERSION) == 2,
	    "probe: block device, virtio-mmio v2");
	CHECK(reg_read(R_CONFIG + VBLK_CFG_CAPACITY) == FILE_SECTORS &&
	    reg_read(R_CONFIG + VBLK_CFG_CAPACITY + 4) == 0,
	    "probe: capacity is the file's sectors");
	CHECK(reg_read(R_CONFIG + VBLK_CFG_SIZE_MAX) == VBLK_SIZE_MAX &&
	    reg_read(R_CONFIG + VBLK_CFG_SEG_MAX) == VBLK_SEG_MAX,
	    "probe: the limits the features promise");
	reg_write(R_QUEUE_SEL, 0);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == QNUM, "probe: queue depth");
	CHECK(queue_setup(QNUM, Q_DESC, Q_AVAIL, Q_USED) == 1,
	    "probe: the queue comes ready at the sane layout");
	reg_write(R_STATUS, STATUS_LIVE);
}

static void
test_io(void)
{
	uint32_t	len;
	uint8_t		st;

	memset(gpa(DATA_BUF), 0xaa, 4 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 2, 1, 2 * VBLK_SECTOR, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_OK && len == 2 * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 2) && data_is(VBLK_SECTOR, VBLK_SECTOR, 3),
	    "IN: two sectors arrive, used length counts data and status");
	CHECK(reg_read(R_INT_STATUS) == INT_VRING, "IN: the interrupt is owed");
	reg_write(R_INT_ACK, INT_VRING);
	CHECK(reg_read(R_INT_STATUS) == 0, "IN: and acknowledged");

	memset(gpa(DATA_BUF), 0xaa, 4 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 4, 4, VBLK_SECTOR / 2, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_OK && len == 2 * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 4) && data_is(VBLK_SECTOR, VBLK_SECTOR, 5),
	    "IN: a request split over four descriptors");

	memset(gpa(DATA_BUF), 0x5c, 2 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, 10, 1, 2 * VBLK_SECTOR, 0, &len);
	CHECK(st == VIRTIO_BLK_S_OK && len == 1 && file_is(10, 0x5c) &&
	    file_is(11, 0x5c) && file_is(9, 9) && file_is(12, 12),
	    "OUT: two sectors land in the file, neighbours untouched");

	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	CHECK(st == VIRTIO_BLK_S_OK && len == 1, "FLUSH: answered");

	/* The longest request the driver may post: every segment used. */
	memset(gpa(DATA_BUF), 0xaa, VBLK_SEG_MAX * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 100, VBLK_SEG_MAX, VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_OK && len == VBLK_SEG_MAX * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 100) &&
	    data_is((VBLK_SEG_MAX - 1) * VBLK_SECTOR, VBLK_SECTOR,
	    (uint8_t)(100 + VBLK_SEG_MAX - 1)),
	    "IN: a request that fills the whole ring is served whole");

	memset(gpa(DATA_BUF), 0xaa, 32);
	st = submit(VIRTIO_BLK_T_GET_ID, 0, 1, 20, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_OK && len == 21 &&
	    memcmp(gpa(DATA_BUF), "swm-vblk\0\0\0\0\0\0\0\0\0\0\0\0", 20) == 0,
	    "GET_ID: the serial, NUL-padded to the buffer");

	st = submit(99, 0, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_UNSUPP && len == 1,
	    "unknown type: UNSUPP, nothing else");
}

static void
test_wrong(void)
{
	uint32_t	len;
	uint8_t		st;

	memset(gpa(DATA_BUF), 0xaa, 2 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, FILE_SECTORS - 1, 1, 2 * VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR && len == 1 &&
	    data_is(0, 2 * VBLK_SECTOR, 0xaa),
	    "wrong: a read past the end is IOERR and fills nothing");
	st = submit(VIRTIO_BLK_T_IN, 1ULL << 62, 1, VBLK_SECTOR, DESC_F_WRITE,
	    &len);
	CHECK(st == VIRTIO_BLK_S_IOERR && data_is(0, VBLK_SECTOR, 0xaa),
	    "wrong: a sector that would overflow the arithmetic is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, 100, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR && data_is(0, 100, 0xaa),
	    "wrong: a length that is not whole sectors is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, 0, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR, "wrong: an empty read is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, VBLK_REQ_MAX + VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR && data_is(0, VBLK_SECTOR, 0xaa),
	    "wrong: more than we ever offered to take is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, VBLK_SECTOR, 0, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR && data_is(0, VBLK_SECTOR, 0xaa),
	    "wrong: a read into a device-readable buffer is IOERR");
	memset(gpa(DATA_BUF), 0x11, VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, 20, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR && file_is(20, 20),
	    "wrong: a write from a device-writable buffer is IOERR, file untouched");
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 1, VBLK_SECTOR, 0, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR, "wrong: FLUSH with data is IOERR");
	st = submit(VIRTIO_BLK_T_FLUSH, 7, 0, 0, 0, &len);
	CHECK(st == VIRTIO_BLK_S_IOERR, "wrong: FLUSH naming a sector is IOERR");
	CHECK(!WEDGED && vmm_halt == 0,
	    "wrong: none of it wedged the device or halted the guest");
}

/* A chain of our own shape, posted raw; the device must not answer. */
static int
hostile(const char *name)
{
	uint16_t	before = used_idx();

	vmm_halt = 0;
	avail_push(0);
	reg_write(R_QUEUE_NOTIFY, 0);
	if (!(WEDGED && vmm_halt == VMM_HALT_HOSTILE && used_idx() == before)) {
		fprintf(stderr, "    %s: wedged=%d halt=%d used=%u/%u\n", name,
		    WEDGED != 0, vmm_halt, used_idx(), before);
		return (0);
	}
	return (1);
}

static void
test_hostile(void)
{
	struct virtio_blk_req	hdr;
	uint32_t		len;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VIRTIO_BLK_T_IN;
	hdr.sector = 1;

	driver_up();
	memcpy(gpa(HDR_BUF), &hdr, sizeof(hdr));
	desc_set(0, HDR_BUF, (uint32_t)sizeof(hdr), DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, VBLK_SECTOR, DESC_F_WRITE, 0);
	CHECK(hostile("no status"), "hostile: a chain with no status byte");

	driver_up();
	desc_set(0, HDR_BUF, 8, DESC_F_NEXT, 1);
	desc_set(1, STATUS_BUF, 1, DESC_F_WRITE, 0);
	CHECK(hostile("short header"), "hostile: a header that is not 16 bytes");

	driver_up();
	desc_set(0, HDR_BUF, (uint32_t)sizeof(hdr), DESC_F_NEXT, 1);
	desc_set(1, RAM_SIZE - 100, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 2);
	desc_set(2, STATUS_BUF, 1, DESC_F_WRITE, 0);
	CHECK(hostile("outside RAM"), "hostile: a buffer past the end of RAM");

	driver_up();
	desc_set(0, HDR_BUF, (uint32_t)sizeof(hdr), DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 0);
	CHECK(hostile("loop"), "hostile: a chain that loops");

	driver_up();
	desc_set(0, HDR_BUF, (uint32_t)sizeof(hdr), DESC_F_NEXT, QNUM + 5);
	CHECK(hostile("bad next"), "hostile: a next index past the ring");

	/* Wedged stays wedged: nothing served, until the driver resets. */
	st16(Q_AVAIL + VRING_AVAIL_IDX, (uint16_t)(avail_idx + 1));
	reg_write(R_QUEUE_NOTIFY, 0);
	CHECK(WEDGED && used_idx() == 0,
	    "hostile: a wedged device serves nothing more");
	driver_up();
	CHECK(!WEDGED && submit(VIRTIO_BLK_T_IN, 1, 1, VBLK_SECTOR,
	    DESC_F_WRITE, &len) == VIRTIO_BLK_S_OK && data_is(0, VBLK_SECTOR, 1),
	    "hostile: only reset clears it, and the disk is still there");
}

static void
test_fd(void)
{
	char	path[] = "/tmp/vblk-odd-XXXXXX";
	int	fd, ro;

	fd = open("/dev/null", O_RDWR);
	CHECK(fd >= 0 && vblk_check_fd(fd) == -1,
	    "fd: a character device is refused");
	close(fd);
	ro = open("/dev/null", O_RDONLY);
	CHECK(vblk_check_fd(-1) == -1 && ro >= 0 && vblk_check_fd(ro) == -1,
	    "fd: -1 and a read-only descriptor are refused");
	close(ro);
	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	unlink(path);
	if (ftruncate(fd, 1000) != 0)
		err(1, "ftruncate");
	CHECK(vblk_check_fd(fd) == -1, "fd: a file of partial sectors is refused");
	if (ftruncate(fd, 0) != 0)
		err(1, "ftruncate");
	CHECK(vblk_check_fd(fd) == -1, "fd: an empty file is refused");
	close(fd);
	CHECK(vblk_check_fd(disk) == 0, "fd: the disk is accepted");
}

int
main(void)
{
	char	path[] = "/tmp/vblk-disk-XXXXXX";
	long	pg = sysconf(_SC_PAGESIZE);
	uint8_t	*map;

	signal(SIGSEGV, fatal_handler);
	signal(SIGBUS, fatal_handler);
	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);

	/* Guest RAM between two guard pages. */
	map = mmap(NULL, RAM_SIZE + 2 * (size_t)pg, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		err(1, "mmap ram");
	if (mprotect(map + pg, RAM_SIZE, PROT_READ | PROT_WRITE) != 0)
		err(1, "mprotect ram");
	memset(&vm, 0, sizeof(vm));
	vm.ram = map + pg;
	vm.ram_size = RAM_SIZE;
	vm.vm_fd = -1;		/* the interrupt line goes nowhere */

	disk = mkstemp(path);
	if (disk < 0)
		err(1, "mkstemp");
	unlink(path);
	if (ftruncate(disk, (off_t)(FILE_SECTORS * VBLK_SECTOR)) != 0)
		err(1, "ftruncate");
	fill_file();

	fprintf(stderr, "--- test_vblk ---\n");
	test_fd();
	CHECK(vblk_start(&vm, disk) == 0, "start: the device takes the disk");
	test_probe();
	test_io();
	test_wrong();
	test_hostile();
	CHECK(halts == 5, "halt: one halt per hostile chain, five");
	vblk_stop();

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
