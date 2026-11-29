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
 * QueueNotify returns; there is nothing to wait for.  The interrupt
 * line goes to fd -1 and vanishes; the interrupt decision is observed
 * through InterruptStatus.
 *
 * Positive cases are the driver's real requests, in the framings the
 * spec allows.  The negative cases are the point of the file: a
 * request that is well-formed but wrong gets IOERR and touches
 * nothing, a type we do not serve gets UNSUPP, a chain that cannot be
 * answered halts the guest as hostile and nothing else, and the file
 * descriptor contract refuses every descriptor that is not a plain
 * read-write regular file of sectors.  The whole run sits under a
 * watchdog.
 */

#define _GNU_SOURCE	/* F_OFD_SETLK */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/hot_wire.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(16ULL << 20)	/* room for an oversize buffer */
#define QNUM		VBLK_QUEUE_MAX
#define WATCHDOG_S	60
#define FILE_SECTORS	256ULL		/* the disk: 128 KiB of pattern */
#define NOT_SERVED	0xffffffffU
#define ID_LEN		20		/* GET_ID's answer, as the spec sizes it */

/* Guest layout: the rings in one page, buffers above. */
#define Q_DESC		0x10000ULL
#define Q_AVAIL		0x10800ULL
#define Q_USED		0x10c00ULL
/*
 * Indirect tables: a chain the pool cases post at head h has its own, three
 * entries, at CH_TABLE(h) when tables are on; TABLE_BUF holds one a case
 * builds whole, up to the queue's size of entries.
 */
#define CH_TABLE(h)	(0x12000ULL + (uint64_t)((h) / 3) * 0x40)
#define TABLE_BUF	0x14000ULL
#define HDR_BUF		0x20000ULL
#define STATUS_BUF	0x20100ULL
#define DATA_BUF	0x30000ULL	/* up to the top of RAM */

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)
#define HDR_LEN		((uint32_t)sizeof(struct virtio_blk_req))


static struct vm	vm;
static int		disk = -1;	/* the backing file, read-write */
static uint16_t		avail_idx;
static uint16_t		next_used;
static int		halts;		/* vm_halt() calls */
static int		stopping;	/* what vm_stopping() answers */
/* chain_set's chains: 0 direct, 1 each in a table, 2 every other one. */
static int		tables;
static atomic_int	pwrites;	/* pwritev calls: what reached the file */

/* The VMM core's side, without KVM: record, count, answer. */
int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	__atomic_store_n(&vmm_halt, why, __ATOMIC_RELEASE);
	halts++;
}

int
vm_stopping(void)
{
	return (stopping);
}

/*
 * The interrupt line and the sync, interposed: the device's calls
 * land here instead of in libc, so the test sees the level the line
 * was last set to and counts the fdatasync(2)s the device made —
 * neither of which a status byte shows.
 */
static int	line;		/* the line, as the device last set it */
static int	line_sets;	/* KVM_IRQ_LINE calls */
static int	syncs;		/* fdatasync(2) calls */
static int	sync_fail;	/* the next fdatasync fails, once, EIO */
static atomic_int	sync_hold;	/* fdatasync waits while set */
/* The device's window: the disk's, or the read-only disk's. */
static uint64_t	dev_base = VBLK_MMIO_BASE;

int
ioctl(int fd, unsigned long req, ...)
{
	struct kvm_irq_level	*il;
	va_list			 ap;

	if (fd != -1 || req != KVM_IRQ_LINE)
		errx(1, "unexpected ioctl 0x%lx on fd %d", req, fd);
	va_start(ap, req);
	il = va_arg(ap, struct kvm_irq_level *);
	va_end(ap);
	if (il->irq != (dev_base == VBLK_MMIO_BASE ? VBLK_IRQ :
	    dev_base == VBHP_MMIO_BASE ? VBHP_IRQ : VBRO_IRQ))
		errx(1, "unexpected irq %u", il->irq);
	line = (int)il->level;
	line_sets++;
	return (0);
}

int
fdatasync(int fd)
{
	if (fd < 0)
		errx(1, "fdatasync on a closed fd");
	syncs++;
	while (atomic_load(&sync_hold))
		(void)usleep(1000);
	if (sync_fail) {
		sync_fail = 0;
		errno = EIO;
		return (-1);
	}
	return (0);
}

/*
 * The write, interposed: a write whose offset the test holds waits in
 * pwritev until it is let go, so the test chooses the order the
 * device's threads finish in, and sees what it answered meanwhile.
 * The bytes go through pwrite, one buffer at a time.
 */
#define HELD_MAX	16
/* A held write takes a worker; the cases below need one free beside it. */
_Static_assert(VBLK_THREADS >= 2, "the pool test wants two workers");
static pthread_mutex_t	hold_mtx = PTHREAD_MUTEX_INITIALIZER;
static off_t		held[HELD_MAX];	/* the offsets of writes that wait */
static int		nheld;
static atomic_int	inside;		/* writes waiting in pwritev now */

static int
is_held(off_t off)
{
	int	i, yes = 0;

	(void)pthread_mutex_lock(&hold_mtx);
	for (i = 0; i < nheld; i++)
		if (held[i] == off)
			yes = 1;
	(void)pthread_mutex_unlock(&hold_mtx);
	return (yes);
}

static void
hold(uint64_t sector)
{
	(void)pthread_mutex_lock(&hold_mtx);
	if (nheld == HELD_MAX)
		errx(1, "too many held writes");
	held[nheld++] = (off_t)(sector * VBLK_SECTOR);
	(void)pthread_mutex_unlock(&hold_mtx);
}

static void
let_go(uint64_t sector)
{
	off_t	off = (off_t)(sector * VBLK_SECTOR);
	int	i;

	(void)pthread_mutex_lock(&hold_mtx);
	for (i = 0; i < nheld; i++)
		if (held[i] == off) {
			held[i] = held[--nheld];
			break;
		}
	(void)pthread_mutex_unlock(&hold_mtx);
}

ssize_t
pwritev(int fd, const struct iovec *iov, int n, off_t off)
{
	ssize_t	rv, total = 0;
	off_t	at = off;
	int	i;

	atomic_fetch_add(&pwrites, 1);
	if (is_held(off)) {
		atomic_fetch_add(&inside, 1);
		while (is_held(off))
			(void)usleep(1000);
		atomic_fetch_sub(&inside, 1);
	}
	for (i = 0; i < n; i++) {
		rv = pwrite(fd, iov[i].iov_base, iov[i].iov_len, at);
		if (rv < 0)
			return (-1);
		total += rv;
		at += rv;
		if ((size_t)rv != iov[i].iov_len)
			break;
	}
	return (total);
}

/* Until n writes wait inside pwritev, or the used index is at want. */
static void
wait_inside(int n)
{
	while (atomic_load(&inside) < n)
		(void)usleep(1000);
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
reg_read_len(uint64_t off, uint32_t len)
{
	uint8_t		data[8];
	uint32_t	v;

	memset(data, 0x5a, sizeof(data));
	if (vblk_mmio(&vm, dev_base + off, len, data, 0) != 1)
		errx(1, "read 0x%llx not ours", (unsigned long long)off);
	v = 0;
	memcpy(&v, data, len);	/* only the bytes the access covered */
	return (v);
}

static uint32_t
reg_read(uint64_t off)
{
	return (reg_read_len(off, 4));
}

static void
reg_write_len(uint64_t off, uint32_t v, uint32_t len)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (vblk_mmio(&vm, dev_base + off, len, data, 1) != 1)
		errx(1, "write 0x%llx not ours", (unsigned long long)off);
	/* The disk's io thread serves what the notify kicked. */
	if (off == R_QUEUE_NOTIFY)
		vblk_settle();
}

static void
reg_write(uint64_t off, uint32_t v)
{
	reg_write_len(off, v, 4);
}

/* --- guest memory, as the driver lays it out ---------------------------- */

#include "guest_mem.h"

/* Descriptor i of the table at tbl: the ring's, or an indirect one. */
static void
tdesc_set(uint64_t tbl, uint16_t i, uint64_t addr, uint32_t len,
    uint16_t flags, uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(gpa(tbl + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static void
desc_set(uint16_t i, uint64_t addr, uint32_t len, uint16_t flags,
    uint16_t next)
{
	tdesc_set(Q_DESC, i, addr, len, flags, next);
}

static void
avail_push(uint16_t head)
{
	st16(Q_AVAIL + VRING_AVAIL_RING(avail_idx % QNUM), head);
	avail_idx++;
	st16(Q_AVAIL + VRING_AVAIL_IDX, avail_idx);
}

static void
avail_flags(uint16_t flags)
{
	st16(Q_AVAIL + VRING_AVAIL_FLAGS, flags);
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

static void
hdr_set(uint64_t at, uint32_t type, uint64_t sector)
{
	struct virtio_blk_req	hdr;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = type;
	hdr.sector = sector;
	memcpy(gpa(at), &hdr, sizeof(hdr));
}

/*
 * Post the chain at descriptor 0 and kick.  Returns the used length
 * the device reported, or NOT_SERVED when it answered nothing.
 */
static uint32_t
post(void)
{
	uint32_t	id, len;
	uint16_t	want = (uint16_t)(next_used + 1);

	avail_push(0);
	reg_write(R_QUEUE_NOTIFY, 0);
	if (used_idx() != want)
		return (NOT_SERVED);
	used_elem(next_used, &id, &len);
	next_used = want;
	if (id != 0)
		errx(1, "used element names chain %u, posted 0", id);
	return (len);
}

/*
 * One request the way Linux frames it: header at HDR_BUF, nd data
 * descriptors of dlen bytes each starting at DATA_BUF, status at
 * STATUS_BUF.  dflags is what the data descriptors carry
 * (DESC_F_WRITE for device-writable).  Returns the status byte the
 * device wrote, or 0xff when it answered nothing.
 */
static uint8_t
submit(uint32_t type, uint64_t sector, uint32_t nd, uint32_t dlen,
    uint16_t dflags, uint32_t *used_len)
{
	uint32_t	i;

	hdr_set(HDR_BUF, type, sector);
	*gpa(STATUS_BUF) = 0xff;
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	for (i = 0; i < nd; i++)
		desc_set((uint16_t)(1 + i), DATA_BUF + (uint64_t)i * dlen, dlen,
		    (uint16_t)(dflags | DESC_F_NEXT), (uint16_t)(2 + i));
	desc_set((uint16_t)(1 + nd), STATUS_BUF, 1, DESC_F_WRITE, 0);
	*used_len = post();
	if (*used_len == NOT_SERVED) {
		*used_len = 0;
		return (0xff);
	}
	return (*gpa(STATUS_BUF));
}

/*
 * The same request in a table at TABLE_BUF, the way Linux posts it once
 * the feature is taken: the header entry 0, the data entries 1 to nd,
 * the status last; the ring's descriptor 0 points at the table with
 * hflags (DESC_F_INDIRECT, and what else a case adds).
 */
static uint8_t
tsubmit(uint32_t type, uint64_t sector, uint32_t nd, uint32_t dlen,
    uint16_t dflags, uint16_t hflags, uint32_t *used_len)
{
	uint32_t	i;

	hdr_set(HDR_BUF, type, sector);
	*gpa(STATUS_BUF) = 0xff;
	tdesc_set(TABLE_BUF, 0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	for (i = 0; i < nd; i++)
		tdesc_set(TABLE_BUF, (uint16_t)(1 + i), DATA_BUF +
		    (uint64_t)i * dlen, dlen, (uint16_t)(dflags | DESC_F_NEXT),
		    (uint16_t)(2 + i));
	tdesc_set(TABLE_BUF, (uint16_t)(1 + nd), STATUS_BUF, 1, DESC_F_WRITE,
	    0);
	desc_set(0, TABLE_BUF, (nd + 2) * (uint32_t)sizeof(struct vring_desc),
	    hflags, 0);
	*used_len = post();
	if (*used_len == NOT_SERVED) {
		*used_len = 0;
		return (0xff);
	}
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

static off_t
file_size(void)
{
	struct stat	st;

	if (fstat(disk, &st) != 0)
		err(1, "fstat disk");
	return (st.st_size);
}

/* A named scratch file of the given size, for the fd contract. */
static int
scratch(char *path, off_t size)
{
	int	fd;

	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	if (ftruncate(fd, size) != 0)
		err(1, "ftruncate");
	return (fd);
}

/* --- the cases ----------------------------------------------------------- */

static void
test_fd(void)
{
	struct flock	fl;
	/*
	 * In the working directory, not /tmp: O_DIRECT needs a real
	 * filesystem, and /tmp may be a tmpfs.  On one this case fails
	 * loudly rather than passing for the wrong reason.
	 */
	char		path[] = "vblk-fd-XXXXXX";
	int		fd, other, sv[2];

	fd = open("/dev/null", O_RDWR);
	tally_check(fd >= 0 && vblk_check_fd(fd, 0) == -1,
	    "fd: a character device is refused");
	close(fd);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		err(1, "socketpair");
	tally_check(vblk_check_fd(sv[0], 0) == -1, "fd: a socket is refused");
	close(sv[0]);
	close(sv[1]);
	tally_check(vblk_check_fd(-1, 0) == -1, "fd: -1 is refused");

	fd = scratch(path, VBLK_SECTOR);
	other = open(path, O_RDONLY);
	tally_check(other >= 0 && vblk_check_fd(other, 0) == -1,
	    "fd: a read-only regular file is refused");
	close(other);
	other = open(path, O_WRONLY);
	tally_check(other >= 0 && vblk_check_fd(other, 0) == -1,
	    "fd: a write-only regular file is refused");
	close(other);
	other = open(path, O_RDWR | O_APPEND);
	tally_check(other >= 0 && vblk_check_fd(other, 0) == -1,
	    "fd: O_APPEND is refused, the kernel would ignore every offset");
	close(other);
	other = open(path, O_PATH);
	tally_check(other >= 0 && vblk_check_fd(other, 0) == -1,
	    "fd: O_PATH is refused, it is not open");
	close(other);
	other = open(path, O_RDWR | O_DIRECT);
	tally_check(other >= 0 && vblk_check_fd(other, 0) == -1,
	    "fd: O_DIRECT is refused, every unaligned buffer would fail");
	close(other);
	tally_check(vblk_check_fd(fd, 0) == 0,
	    "fd: the same file read-write is accepted");
	if (ftruncate(fd, 1000) != 0)
		err(1, "ftruncate");
	tally_check(vblk_check_fd(fd, 0) == -1,
	    "fd: a file of partial sectors is refused");
	if (ftruncate(fd, 0) != 0)
		err(1, "ftruncate");
	tally_check(vblk_check_fd(fd, 0) == -1, "fd: an empty file is refused");

	/* The lease: another VMM's lock on the same file refuses us. */
	if (ftruncate(fd, VBLK_SECTOR) != 0)
		err(1, "ftruncate");
	other = open(path, O_RDWR);
	if (other < 0)
		err(1, "open");
	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl(other, F_OFD_SETLK, &fl) != 0)
		err(1, "F_OFD_SETLK");
	tally_check(vblk_start(&vm, fd, 0, 0) == -1,
	    "lease: a file another description holds locked is refused");
	close(other);
	tally_check(vblk_start(&vm, fd, 0, 0) == 0,
	    "lease: the same file is taken once the other lock is gone");
	other = open(path, O_RDWR);
	tally_check(other >= 0 && fcntl(other, F_OFD_SETLK, &fl) == -1,
	    "lease: while taken, another description cannot lock it");
	close(other);
	vblk_stop();
	unlink(path);
	tally_check(vblk_check_fd(disk, 0) == 0, "fd: the disk is accepted");
}

static void
test_probe(void)
{
	uint32_t	st;

	st = negotiate(dev_feat(0), dev_feat(1));
	tally_check((st & VIRTIO_S_FEATURES_OK) != 0,
	    "probe: FEATURES_OK for exactly what was offered");
	/* No FLUSH offered: the disk is write-through, it has no cache. */
	tally_check(dev_feat(0) == (VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX |
	    VF_INDIRECT_DESC) && dev_feat(1) == VF_VERSION_1,
	    "probe: the offer is the four bits, indirect tables, no FLUSH: "
	    "write-through");
	st = negotiate(dev_feat(0) & ~VBLK_F_SEG_MAX, dev_feat(1));
	tally_check((st & VIRTIO_S_FEATURES_OK) == 0,
	    "probe: a driver that drops SEG_MAX is refused FEATURES_OK");
	st = negotiate(dev_feat(0) & ~VF_INDIRECT_DESC, dev_feat(1));
	tally_check((st & VIRTIO_S_FEATURES_OK) != 0,
	    "probe: a driver that declines indirect tables is served: an "
	    "offer, never a must");
	st = negotiate(dev_feat(0), dev_feat(1));
	tally_check(reg_read(R_DEVICE_ID) == VMMIO_ID_BLOCK &&
	    reg_read(R_MAGIC) == VMMIO_MAGIC && reg_read(R_VERSION) == 2,
	    "probe: block device, virtio-mmio v2");
	tally_check(reg_read(R_CONFIG + VBLK_CFG_CAPACITY) == FILE_SECTORS &&
	    reg_read(R_CONFIG + VBLK_CFG_CAPACITY + 4) == 0,
	    "probe: capacity is the file's sectors");
	tally_check(reg_read(R_CONFIG + VBLK_CFG_SIZE_MAX) == VBLK_SIZE_MAX &&
	    reg_read(R_CONFIG + VBLK_CFG_SEG_MAX) == VBLK_SEG_MAX,
	    "probe: the limits the features promise");
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == QNUM, "probe: queue depth");
	reg_write(R_QUEUE_SEL, 1);
	tally_check(reg_read(R_QUEUE_NUM_MAX) == 0 &&
	    reg_read(R_QUEUE_READY) == 0,
	    "probe: a queue that does not exist has no depth and no ready");
	tally_check(reg_read_len(R_MAGIC, 2) == 0 && reg_read_len(R_MAGIC,
	    1) == 0,
	    "probe: a register read that is not 32 bits reads zero");
	tally_check(queue_setup(QNUM, Q_DESC, Q_AVAIL, Q_USED) == 1,
	    "probe: the queue comes ready at the sane layout");
	reg_write(R_STATUS, STATUS_LIVE);
	reg_write_len(R_STATUS, 0, 1);
	tally_check(reg_read(R_STATUS) == STATUS_LIVE,
	    "probe: a status write that is not 32 bits writes nowhere");
	{
		uint8_t	data[8];

		tally_check(vblk_mmio(&vm, VBLK_MMIO_BASE + VBLK_MMIO_SIZE, 4,
		    data,
		    0) == 0 && vblk_mmio(&vm, VBLK_MMIO_BASE - 4, 4, data, 0) == 0,
		    "probe: an address just past the window is not ours");
	}
	reg_write(R_QUEUE_NOTIFY, 1);
	tally_check(used_idx() == 0 && !WEDGED,
	    "probe: a notify for a queue that does not exist does nothing");
	reg_write(R_STATUS, 0);
	reg_write(R_QUEUE_SEL, 0);
	tally_check(reg_read(R_STATUS) == 0 && reg_read(R_QUEUE_READY) == 0,
	    "probe: reset forgets the status and the queue");
	tally_check((negotiate(0, 0) & VIRTIO_S_FEATURES_OK) == 0,
	    "probe: and the features, until negotiated again");
	driver_up();

	/* NEEDS_RESET is the device's bit: the driver cannot set it... */
	reg_write(R_STATUS, STATUS_LIVE | VIRTIO_S_NEEDS_RESET);
	tally_check(reg_read(R_STATUS) == STATUS_LIVE,
	    "probe: the driver cannot set NEEDS_RESET on itself");
	/* ...and so cannot mute the halt a lying layout earns. */
	(void)negotiate(dev_feat(0), dev_feat(1));
	reg_write(R_STATUS, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK | VIRTIO_S_NEEDS_RESET);
	tally_check(queue_setup(3, Q_DESC, Q_AVAIL, Q_USED) == 0 && WEDGED &&
	    vmm_halt == VMM_HALT_HOSTILE,
	    "probe: a lying layout still halts the guest");
	driver_up();
}

static void
test_io(void)
{
	uint32_t	len;
	int		sets;
	uint8_t		st;

	/* What the launcher wrote and did not sync, the first FLUSH does. */
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && syncs == 1,
	    "FLUSH: the first one syncs what was there before us");
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && syncs == 1,
	    "FLUSH: the next one, with nothing written, syncs nothing");
	reg_write(R_INT_ACK, INT_VRING);

	memset(gpa(DATA_BUF), 0xaa, 4 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 2, 1, 2 * VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 2 * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 2) && data_is(VBLK_SECTOR, VBLK_SECTOR, 3),
	    "IN: two sectors arrive, used length counts data and status");
	tally_check(reg_read(R_INT_STATUS) == INT_VRING && line == 1,
	    "IN: the interrupt is owed and the line is raised");
	st = submit(VIRTIO_BLK_T_IN, 2, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK && line == 1,
	    "IN: a second completion before the acknowledge keeps it raised");
	reg_write(R_INT_ACK, INT_VRING);
	tally_check(reg_read(R_INT_STATUS) == 0 && line == 0,
	    "IN: the acknowledge clears the status and drops the line");

	avail_flags(AVAIL_F_NO_INTERRUPT);
	sets = line_sets;
	st = submit(VIRTIO_BLK_T_IN, 2, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK && reg_read(R_INT_STATUS) == 0 &&
	    line_sets == sets,
	    "IN: a driver that asked for no interrupt gets none, line untouched");
	avail_flags(0);

	memset(gpa(DATA_BUF), 0xaa, 4 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 4, 4, VBLK_SECTOR / 2, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 2 * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 4) && data_is(VBLK_SECTOR, VBLK_SECTOR, 5),
	    "IN: a request split over four descriptors");

	memset(gpa(DATA_BUF), 0x5c, 2 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, 10, 1, 2 * VBLK_SECTOR, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 1 && file_is(10, 0x5c) &&
	    file_is(11, 0x5c) && file_is(9, 9) && file_is(12, 12),
	    "OUT: two sectors land in the file, neighbors untouched");

	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 1 && syncs == 2,
	    "FLUSH: after a write, it syncs");
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 1 && syncs == 2,
	    "FLUSH: with nothing new to sync, it does not");

	/* The longest request the driver may post: every segment used. */
	memset(gpa(DATA_BUF), 0xaa, VBLK_SEG_MAX * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 100, VBLK_SEG_MAX, VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK &&
	    len == VBLK_SEG_MAX * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 100) &&
	    data_is((VBLK_SEG_MAX - 1) * VBLK_SECTOR, VBLK_SECTOR,
	    (uint8_t)(100 + VBLK_SEG_MAX - 1)),
	    "IN: a request that fills the whole ring is served whole");

	/* An empty descriptor in the middle of a chain carries nothing. */
	memset(gpa(DATA_BUF), 0xaa, 2 * VBLK_SECTOR);
	hdr_set(HDR_BUF, VIRTIO_BLK_T_IN, 30);
	*gpa(STATUS_BUF) = 0xff;
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 2);
	desc_set(2, DATA_BUF + VBLK_SECTOR, 0, DESC_F_WRITE | DESC_F_NEXT, 3);
	desc_set(3, DATA_BUF + VBLK_SECTOR, VBLK_SECTOR,
	    DESC_F_WRITE | DESC_F_NEXT, 4);
	desc_set(4, STATUS_BUF, 1, DESC_F_WRITE, 0);
	len = post();
	tally_check(*gpa(STATUS_BUF) == VIRTIO_BLK_S_OK &&
	    len == 2 * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 30) && data_is(VBLK_SECTOR, VBLK_SECTOR, 31),
	    "IN: an empty descriptor mid-chain is skipped");

	memset(gpa(DATA_BUF), 0xaa, 32);
	st = submit(VIRTIO_BLK_T_GET_ID, 0, 1, 20, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 21 &&
	    memcmp(gpa(DATA_BUF), "swm-vblk\0\0\0\0\0\0\0\0\0\0\0\0", 20) == 0,
	    "GET_ID: the serial, NUL-padded to the buffer");

	st = submit(99, 0, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_UNSUPP && len == 1,
	    "unknown type: UNSUPP, nothing else");
}

/* The framings the spec allows and Linux does not use. */
static void
test_framing(void)
{
	uint32_t	len;

	/* The header split over two descriptors. */
	memset(gpa(DATA_BUF), 0xaa, VBLK_SECTOR);
	hdr_set(HDR_BUF, VIRTIO_BLK_T_IN, 7);
	*gpa(STATUS_BUF) = 0xff;
	desc_set(0, HDR_BUF, 8, DESC_F_NEXT, 1);
	desc_set(1, HDR_BUF + 8, 8, DESC_F_NEXT, 2);
	desc_set(2, DATA_BUF, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 3);
	desc_set(3, STATUS_BUF, 1, DESC_F_WRITE, 0);
	len = post();
	tally_check(*gpa(STATUS_BUF) == VIRTIO_BLK_S_OK &&
	    len == VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 7), "framing: a header split in two");

	/* Header and data in one readable descriptor: a write. */
	hdr_set(DATA_BUF, VIRTIO_BLK_T_OUT, 40);
	memset(gpa(DATA_BUF + HDR_LEN), 0x77, VBLK_SECTOR);
	*gpa(STATUS_BUF) = 0xff;
	desc_set(0, DATA_BUF, HDR_LEN + VBLK_SECTOR, DESC_F_NEXT, 1);
	desc_set(1, STATUS_BUF, 1, DESC_F_WRITE, 0);
	len = post();
	tally_check(*gpa(STATUS_BUF) == VIRTIO_BLK_S_OK && len == 1 &&
	    file_is(40, 0x77) && file_is(41, 41),
	    "framing: header and data in one descriptor");

	/* Data and status in one writable descriptor: a read. */
	memset(gpa(DATA_BUF), 0xaa, VBLK_SECTOR + 1);
	hdr_set(HDR_BUF, VIRTIO_BLK_T_IN, 8);
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, VBLK_SECTOR + 1, DESC_F_WRITE, 0);
	len = post();
	tally_check(*gpa(DATA_BUF + VBLK_SECTOR) == VIRTIO_BLK_S_OK &&
	    len == VBLK_SECTOR + 1 && data_is(0, VBLK_SECTOR, 8),
	    "framing: data and status in one descriptor");
}

static void
test_wrong(void)
{
	off_t		size = file_size();
	uint32_t	len;
	uint8_t		st;

	memset(gpa(DATA_BUF), 0xaa, 2 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, FILE_SECTORS - 1, 1, 2 * VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && len == 1 &&
	    data_is(0, 2 * VBLK_SECTOR, 0xaa),
	    "wrong: a read past the end is IOERR and fills nothing");
	st = submit(VIRTIO_BLK_T_IN, 1ULL << 62, 1, VBLK_SECTOR, DESC_F_WRITE,
	    &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && data_is(0, VBLK_SECTOR, 0xaa),
	    "wrong: a sector far past capacity is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, 100, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && data_is(0, 100, 0xaa),
	    "wrong: a length that is not whole sectors is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, 0, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR, "wrong: an empty read is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, VBLK_SIZE_MAX + VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && data_is(0, VBLK_SECTOR, 0xaa),
	    "wrong: a buffer larger than size_max is IOERR");
	st = submit(VIRTIO_BLK_T_IN, 0, 1, VBLK_SECTOR, 0, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && data_is(0, VBLK_SECTOR, 0xaa),
	    "wrong: a read into a device-readable buffer is IOERR");
	memset(gpa(DATA_BUF), 0x11, VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, 20, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && file_is(20, 20),
	    "wrong: a write from a device-writable buffer is IOERR, file untouched");
	memset(gpa(DATA_BUF), 0x11, 2 * VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, FILE_SECTORS - 1, 1, 2 * VBLK_SECTOR, 0,
	    &len);
	tally_check(st == VIRTIO_BLK_S_IOERR &&
	    file_is(FILE_SECTORS - 1, (uint8_t)(FILE_SECTORS - 1)) &&
	    file_size() == size,
	    "wrong: a write past the end is IOERR, last sector and size untouched");
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 1, VBLK_SECTOR, 0, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR,
	    "wrong: FLUSH with data is IOERR");
	st = submit(VIRTIO_BLK_T_FLUSH, 7, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR,
	    "wrong: FLUSH naming a sector is IOERR");
	memset(gpa(DATA_BUF), 0xaa, 20);
	st = submit(VIRTIO_BLK_T_GET_ID, 0, 1, 20, 0, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && data_is(0, 20, 0xaa),
	    "wrong: GET_ID into a device-readable buffer is IOERR, untouched");

	/* The file shrank under the device: a short read is IOERR. */
	if (ftruncate(disk, (off_t)(8 * VBLK_SECTOR)) != 0)
		err(1, "ftruncate");
	memset(gpa(DATA_BUF), 0xaa, VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 100, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR && len == 1,
	    "wrong: a read the file cannot fill whole is IOERR");
	if (ftruncate(disk, size) != 0)
		err(1, "ftruncate");
	fill_file();

	tally_check(!WEDGED && vmm_halt == 0,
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
	uint32_t	len;

	driver_up();
	hdr_set(HDR_BUF, VIRTIO_BLK_T_IN, 1);
	desc_set(0, HDR_BUF, HDR_LEN + 1, 0, 0);
	tally_check(hostile("one descriptor"),
	    "hostile: one descriptor cannot be both header and status");

	driver_up();
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_WRITE | DESC_F_NEXT, 1);
	desc_set(1, STATUS_BUF, 1, DESC_F_WRITE, 0);
	tally_check(hostile("writable header"),
	    "hostile: a header the device may write is no header");

	driver_up();
	desc_set(0, HDR_BUF, 8, DESC_F_NEXT, 1);
	desc_set(1, STATUS_BUF, 1, DESC_F_WRITE, 0);
	tally_check(hostile("short header"),
	    "hostile: fewer than sixteen readable bytes in front");

	driver_up();
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, VBLK_SECTOR, DESC_F_NEXT, 2);
	desc_set(2, STATUS_BUF, 1, 0, 0);
	tally_check(hostile("readable status"),
	    "hostile: a status byte the device may not write");

	driver_up();
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, RAM_SIZE - 100, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 2);
	desc_set(2, STATUS_BUF, 1, DESC_F_WRITE, 0);
	tally_check(hostile("outside RAM"),
	    "hostile: a buffer past the end of RAM");

	driver_up();
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 0);
	tally_check(hostile("loop"), "hostile: a chain that loops");

	driver_up();
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, QNUM + 5);
	tally_check(hostile("bad next"), "hostile: a next index past the ring");

	driver_up();
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, DATA_BUF, 16, DESC_F_INDIRECT | DESC_F_NEXT, 2);
	desc_set(2, STATUS_BUF, 1, DESC_F_WRITE, 0);
	tally_check(hostile("indirect"),
	    "hostile: an indirect descriptor past the head of a chain");

	driver_up();
	vmm_halt = 0;
	st16(Q_AVAIL + VRING_AVAIL_IDX, (uint16_t)(avail_idx + QNUM + 1));
	reg_write(R_QUEUE_NOTIFY, 0);
	tally_check(WEDGED && vmm_halt == VMM_HALT_HOSTILE && used_idx() == 0,
	    "hostile: an avail index further ahead than the ring is long");

	/* Wedged stays wedged: nothing served, until the driver resets. */
	st16(Q_AVAIL + VRING_AVAIL_IDX, (uint16_t)(avail_idx + 1));
	reg_write(R_QUEUE_NOTIFY, 0);
	tally_check(WEDGED && used_idx() == 0,
	    "hostile: a wedged device serves nothing more");
	driver_up();
	tally_check(!WEDGED && submit(VIRTIO_BLK_T_IN, 1, 1, VBLK_SECTOR,
	    DESC_F_WRITE, &len) == VIRTIO_BLK_S_OK && data_is(0, VBLK_SECTOR, 1),
	    "hostile: only reset clears it, and the disk is still there");
}

/*
 * Indirect tables: a read, a write and a FLUSH each through a table, the
 * bytes and the status against the file; the head's own WRITE flag ignored,
 * as the spec says; the largest table, the queue's size of entries, taken.
 */
static void
test_indirect(void)
{
	uint32_t	len, i;
	int		s0, ok;
	uint8_t		st;

	driver_up();
	memset(gpa(DATA_BUF), 0xaa, 2 * VBLK_SECTOR);
	st = tsubmit(VIRTIO_BLK_T_IN, 2, 2, VBLK_SECTOR, DESC_F_WRITE,
	    DESC_F_INDIRECT, &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 2 * VBLK_SECTOR + 1 &&
	    data_is(0, VBLK_SECTOR, 2) && data_is(VBLK_SECTOR, VBLK_SECTOR, 3),
	    "indirect: a read through a table, two sectors, the used length "
	    "theirs and the status's");

	memset(gpa(DATA_BUF), 0x33, VBLK_SECTOR);
	st = tsubmit(VIRTIO_BLK_T_OUT, 33, 1, VBLK_SECTOR, 0, DESC_F_INDIRECT,
	    &len);
	tally_check(st == VIRTIO_BLK_S_OK && len == 1 && file_is(33, 0x33),
	    "indirect: a write through a table is on the file as it answers");

	s0 = syncs;
	st = tsubmit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, DESC_F_INDIRECT, &len);
	tally_check(st == VIRTIO_BLK_S_OK && syncs == s0 + 1,
	    "indirect: a FLUSH through a table syncs the write before it");

	memset(gpa(DATA_BUF), 0x34, VBLK_SECTOR);
	st = tsubmit(VIRTIO_BLK_T_OUT, 34, 1, VBLK_SECTOR, 0,
	    DESC_F_INDIRECT | DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_OK && file_is(34, 0x34),
	    "indirect: the WRITE flag of the descriptor that points at the "
	    "table is ignored");

	/* VBLK_SEG_MAX data entries and the two: the queue's size. */
	memset(gpa(DATA_BUF), 0xaa, (size_t)VBLK_SEG_MAX * VBLK_SECTOR);
	st = tsubmit(VIRTIO_BLK_T_IN, 0, VBLK_SEG_MAX, VBLK_SECTOR,
	    DESC_F_WRITE, DESC_F_INDIRECT, &len);
	ok = st == VIRTIO_BLK_S_OK &&
	    len == (uint32_t)VBLK_SEG_MAX * VBLK_SECTOR + 1;
	for (i = 0; ok && i < VBLK_SEG_MAX; i++)
		if (!data_is((uint64_t)i * VBLK_SECTOR, VBLK_SECTOR,
		    i == 33 ? 0x33 : i == 34 ? 0x34 : (uint8_t)i))
			ok = 0;
	tally_check(ok && VBLK_SEG_MAX + 2 == QNUM,
	    "indirect: a table of the queue's size of entries is taken whole");
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
	tally_check(!WEDGED && vmm_halt == 0,
	    "indirect: none of it wedged the device or halted the guest");
}

/*
 * The write a refused table would have made: sector 45, every byte 0xc5,
 * in a table of three at TABLE_BUF, the ring's descriptor 0 pointing at
 * it.  A case changes one thing, then the device must wedge, halt the
 * guest as hostile, answer nothing, and leave the file as it was: no
 * pwritev at all, sector 45 still its pattern.
 */
static void
indirect_write(void)
{
	driver_up();
	hdr_set(HDR_BUF, VIRTIO_BLK_T_OUT, 45);
	memset(gpa(DATA_BUF), 0xc5, VBLK_SECTOR);
	*gpa(STATUS_BUF) = 0xff;
	tdesc_set(TABLE_BUF, 0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	tdesc_set(TABLE_BUF, 1, DATA_BUF, VBLK_SECTOR, DESC_F_NEXT, 2);
	tdesc_set(TABLE_BUF, 2, STATUS_BUF, 1, DESC_F_WRITE, 0);
	desc_set(0, TABLE_BUF, 3 * (uint32_t)sizeof(struct vring_desc),
	    DESC_F_INDIRECT, 0);
}

static int
refused(const char *name)
{
	int	p0 = atomic_load(&pwrites);

	return (hostile(name) && atomic_load(&pwrites) == p0 &&
	    file_is(45, 45) && *gpa(STATUS_BUF) == 0xff);
}

/*
 * Every refusal of the walk, each its own case and each one halt
 * (INDIRECT_REFUSALS), and on both sides of each bound: the queue's
 * size of entries is taken (test_indirect) and one more refused; a next
 * of the last entry is taken and of the table's length refused.  Then
 * a driver that declines the feature after one that took it: the reset
 * forgot it, a table is refused, a direct chain served.
 */
#define INDIRECT_REFUSALS	10

static void
test_indirect_hostile(void)
{
	uint32_t	len, sz = (uint32_t)sizeof(struct vring_desc);
	uint8_t		st;

	indirect_write();
	desc_set(0, TABLE_BUF, 3 * sz, DESC_F_INDIRECT | DESC_F_NEXT, 1);
	tally_check(refused("indirect and next"),
	    "indirect refused: a head with INDIRECT and NEXT both");

	indirect_write();
	desc_set(0, TABLE_BUF, 0, DESC_F_INDIRECT, 0);
	tally_check(refused("len 0"), "indirect refused: a table of len 0");

	indirect_write();
	desc_set(0, TABLE_BUF, 3 * sz - 1, DESC_F_INDIRECT, 0);
	tally_check(refused("len not whole entries"),
	    "indirect refused: a len that is not whole entries");

	indirect_write();
	desc_set(0, TABLE_BUF, (QNUM + 1) * sz, DESC_F_INDIRECT, 0);
	tally_check(refused("one entry past the queue"),
	    "indirect refused: one entry more than the queue's size");

	indirect_write();
	desc_set(0, RAM_SIZE - 2 * sz, 3 * sz, DESC_F_INDIRECT, 0);
	tally_check(refused("table past RAM"),
	    "indirect refused: a table that runs past the end of guest RAM");

	indirect_write();
	tdesc_set(TABLE_BUF, 1, TABLE_BUF, 3 * sz,
	    DESC_F_INDIRECT | DESC_F_NEXT, 2);
	tally_check(refused("nested table"),
	    "indirect refused: an entry that is a table again");

	indirect_write();
	tdesc_set(TABLE_BUF, 1, DATA_BUF, VBLK_SECTOR, DESC_F_NEXT, 3);
	tally_check(refused("next past the table"),
	    "indirect refused: a next of the table's length");

	indirect_write();
	tdesc_set(TABLE_BUF, 1, DATA_BUF, VBLK_SECTOR, DESC_F_NEXT, 1);
	tally_check(refused("a cycle in the table"),
	    "indirect refused: a cycle in the table, stopped by the cap");

	indirect_write();
	desc_set(0, TABLE_BUF, sz, DESC_F_INDIRECT, 0);
	tally_check(refused("one entry"),
	    "indirect refused: a table of one entry, no header and status");

	/* A driver that declines it, after one that took it. */
	indirect_write();
	(void)negotiate(dev_feat(0) & ~VF_INDIRECT_DESC, dev_feat(1));
	(void)queue_setup(QNUM, Q_DESC, Q_AVAIL, Q_USED);
	reg_write(R_STATUS, STATUS_LIVE);
	desc_set(0, TABLE_BUF, 3 * sz, DESC_F_INDIRECT, 0);
	tally_check(refused("declined"),
	    "indirect refused: a table to a driver that declined the feature, "
	    "after a reset from one that took it");
	(void)negotiate(dev_feat(0) & ~VF_INDIRECT_DESC, dev_feat(1));
	(void)queue_setup(QNUM, Q_DESC, Q_AVAIL, Q_USED);
	reg_write(R_STATUS, STATUS_LIVE);
	memset(gpa(DATA_BUF), 0x46, VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, 46, 1, VBLK_SECTOR, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && file_is(46, 0x46) && !WEDGED,
	    "indirect declined: a direct chain is served as before");
	driver_up();
}

/*
 * A buffer that is the used ring itself: the device writes sector
 * data over the guest's ring, then its used element over that.  The
 * guest corrupts only its own ring; nothing here may fault or wedge.
 */
static void
test_alias(void)
{
	uint32_t	len;

	driver_up();
	hdr_set(HDR_BUF, VIRTIO_BLK_T_IN, 3);
	*gpa(STATUS_BUF) = 0xff;
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, Q_USED, VBLK_SECTOR, DESC_F_WRITE | DESC_F_NEXT, 2);
	desc_set(2, STATUS_BUF, 1, DESC_F_WRITE, 0);
	len = post();
	tally_check(len == VBLK_SECTOR + 1 &&
	    *gpa(STATUS_BUF) == VIRTIO_BLK_S_OK &&
	    !WEDGED,
	    "alias: a read into the used ring corrupts only the guest's ring");
	driver_up();
}

/*
 * A disk past four billion sectors: the high word of the capacity
 * is real, and a sector above 2^32 reaches the right bytes.  Sparse,
 * so it costs nothing but needs a real filesystem: the working
 * directory, not /tmp.
 */
static void
test_big(void)
{
	char		path[] = "vblk-big-XXXXXX";
	uint32_t	len;
	uint8_t		st;
	int		fd;

	fd = scratch(path, (off_t)((1ULL << 32) + 1) * VBLK_SECTOR);
	unlink(path);
	tally_check(vblk_start(&vm, fd, 0, 0) == 0,
	    "big: a two-tebibyte disk is taken");
	driver_up();
	tally_check(reg_read(R_CONFIG + VBLK_CFG_CAPACITY) == 1 &&
	    reg_read(R_CONFIG + VBLK_CFG_CAPACITY + 4) == 1,
	    "big: the capacity's high word is real");
	memset(gpa(DATA_BUF), 0xaa, VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_IN, 1ULL << 32, 1, VBLK_SECTOR, DESC_F_WRITE,
	    &len);
	tally_check(st == VIRTIO_BLK_S_OK && data_is(0, VBLK_SECTOR, 0),
	    "big: the last sector, above 2^32, reads as its bytes");
	st = submit(VIRTIO_BLK_T_IN, (1ULL << 32) + 1, 1, VBLK_SECTOR,
	    DESC_F_WRITE, &len);
	tally_check(st == VIRTIO_BLK_S_IOERR,
	    "big: one sector past it is IOERR");
	vblk_stop();
}

/* A stop that arrived is honoured before the next chain, not after. */
static void
test_stop(void)
{
	uint32_t	len;
	uint8_t		st;

	stopping = 1;
	st = submit(VIRTIO_BLK_T_IN, 1, 1, VBLK_SECTOR, DESC_F_WRITE, &len);
	tally_check(st == 0xff && !WEDGED && vmm_halt == 0,
	    "stop: a stopping VMM serves no chain and wedges nothing");
	stopping = 0;
	memset(gpa(DATA_BUF), 0xaa, VBLK_SECTOR);
	reg_write(R_QUEUE_NOTIFY, 0);
	tally_check(used_idx() == (uint16_t)(next_used + 1) &&
	    *gpa(STATUS_BUF) == VIRTIO_BLK_S_OK && data_is(0, VBLK_SECTOR, 1),
	    "stop: the chain it left is served by the next notify");
	next_used++;
}


/*
 * Two vcpus at once: a FLUSH each, again and again.  Each vcpu reposts
 * a chain of its own, descriptor 0's or descriptor 2's, only after its
 * notify settled: a driver never has one head in the ring twice, and
 * the device, which takes chains out of order, halts a ring that does.
 */
static atomic_int	two_vcpus_heads;

static void
two_vcpus_post(void)
{
	static __thread int	head = -1;

	if (head < 0)
		head = 2 * atomic_fetch_add(&two_vcpus_heads, 1);
	avail_push((uint16_t)head);
}

static void
two_vcpus_notify(void)
{
	reg_write(R_QUEUE_NOTIFY, 0);
}

static uint16_t
two_vcpus_used(void)
{
	return (used_idx());
}

#include "two_vcpus.h"

/* Two seconds on, the held fdatasync let go. */
static atomic_int	released;

static void *
release_later(void *arg)
{
	(void)arg;
	(void)sleep(2);
	atomic_store(&released, 1);
	atomic_store(&sync_hold, 0);
	return (NULL);
}

/*
 * A host flush that takes long (a slow place's): the vcpu's QueueNotify
 * exit and its register reads come back while it runs, so a guest with
 * one vcpu still runs; the answer comes when it ends.  On the vcpu, the
 * notify returned only after the flush.
 */
static void
test_flush_async(void)
{
	pthread_t	t;
	uint32_t	len, isr;
	uint8_t		data[8];
	uint16_t	want;
	int		back_early, st;

	memset(gpa(DATA_BUF), 0x3c, VBLK_SECTOR);
	st = submit(VIRTIO_BLK_T_OUT, 30, 1, VBLK_SECTOR, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK,
	    "async: a write first, so a flush syncs");
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
	hdr_set(HDR_BUF, VIRTIO_BLK_T_FLUSH, 0);
	*gpa(STATUS_BUF) = 0xff;
	desc_set(0, HDR_BUF, HDR_LEN, DESC_F_NEXT, 1);
	desc_set(1, STATUS_BUF, 1, DESC_F_WRITE, 0);
	want = (uint16_t)(next_used + 1);
	avail_push(0);
	atomic_store(&sync_hold, 1);
	atomic_store(&released, 0);
	if (pthread_create(&t, NULL, release_later, NULL) != 0)
		errx(1, "pthread_create");
	/* The notify straight: reg_write would wait for the answer. */
	memset(data, 0, sizeof(data));
	(void)vblk_mmio(&vm, dev_base + R_QUEUE_NOTIFY, 4, data, 1);
	isr = reg_read(R_INT_STATUS);
	back_early = !atomic_load(&released);
	tally_check(back_early && isr == 0,
	    "async: the notify and a register read "
	    "back while the flush is held, nothing answered yet");
	(void)pthread_join(t, NULL);
	vblk_settle();
	tally_check(used_idx() == want && *gpa(STATUS_BUF) == VIRTIO_BLK_S_OK,
	    "async: the flush answered OK once it ends");
	next_used = want;
	(void)reg_read(R_INT_STATUS);
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
}

static void
test_two_vcpus(void)
{
	uint32_t	len;

	tally_check(submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0,
	    &len) == VIRTIO_BLK_S_OK,
	    "two vcpus: a flush, the chain they post");
	/* The second vcpu's chain, the same flush at descriptors 2 and 3. */
	hdr_set(HDR_BUF + 0x40, VIRTIO_BLK_T_FLUSH, 0);
	desc_set(2, HDR_BUF + 0x40, HDR_LEN, DESC_F_NEXT, 3);
	desc_set(3, STATUS_BUF + 1, 1, DESC_F_WRITE, 0);
	tally_check(two_vcpus(),
	    "two vcpus at the device at once, every chain served");
	next_used = used_idx();
}

/* --- the pool: requests in flight at once, answered out of order ------- */

/* The notify alone: reg_write would settle, and a held write never does. */
static void
notify_now(void)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	(void)vblk_mmio(&vm, dev_base + R_QUEUE_NOTIFY, 4, data, 1);
}

/* Until the used index is at want; the watchdog bounds it. */
static void
wait_used(uint16_t want)
{
	while (used_idx() != want)
		(void)usleep(1000);
}

/*
 * A chain of three descriptors at head h: the header at HDR_BUF + 16 h / 3,
 * one data buffer of a sector at DATA_BUF + 512 h / 3, the status byte
 * at STATUS_BUF + h / 3.  Heads are multiples of three.
 */
#define CH_HDR(h)	(HDR_BUF + (uint64_t)((h) / 3) * HDR_LEN)
#define CH_DATA(h)	(DATA_BUF + (uint64_t)((h) / 3) * VBLK_SECTOR)
#define CH_STATUS(h)	(STATUS_BUF + (uint64_t)((h) / 3))

/*
 * With tables on (1, or 2 for every other chain), the same three entries
 * are the chain's table at CH_TABLE(h), and the ring's descriptor h
 * points at it: one ring slot, as Linux posts it.
 */
static void
chain_set(uint16_t h, uint32_t type, uint64_t sector)
{
	uint64_t	tbl = Q_DESC;
	uint16_t	e = h, df;

	if (tables == 1 || (tables == 2 && (h / 3) % 2 == 0)) {
		tbl = CH_TABLE(h);
		e = 0;
		desc_set(h, tbl, 3 * (uint32_t)sizeof(struct vring_desc),
		    DESC_F_INDIRECT, 0);
	}
	df = (uint16_t)((type == VIRTIO_BLK_T_IN ? DESC_F_WRITE : 0) |
	    DESC_F_NEXT);
	hdr_set(CH_HDR(h), type, sector);
	*gpa(CH_STATUS(h)) = 0xff;
	tdesc_set(tbl, e, CH_HDR(h), HDR_LEN, DESC_F_NEXT, (uint16_t)(e + 1));
	tdesc_set(tbl, (uint16_t)(e + 1), CH_DATA(h), VBLK_SECTOR, df,
	    (uint16_t)(e + 2));
	tdesc_set(tbl, (uint16_t)(e + 2), CH_STATUS(h), 1, DESC_F_WRITE, 0);
}

/* The chain's single data sector is every byte b. */
static int
chain_data_is(uint16_t h, uint8_t b)
{
	return (data_is((uint64_t)(h / 3) * VBLK_SECTOR, VBLK_SECTOR, b));
}

/*
 * The writers' cap: VBLK_WRITERS writes held, one worker is kept free;
 * a write posted after them stays QUEUED, and a read posted after that
 * is answered by the free worker.  Let go, the writes land.
 */
static void
test_pool_cap(void)
{
	uint32_t	id, len, i;
	uint16_t	first = next_used, h, w;

	for (i = 0; i < VBLK_WRITERS; i++) {
		h = (uint16_t)(3 * i);
		hold(50 + i);
		memset(gpa(CH_DATA(h)), 0x50 + (int)i, VBLK_SECTOR);
		chain_set(h, VIRTIO_BLK_T_OUT, 50 + i);
		avail_push(h);
	}
	notify_now();
	wait_inside(VBLK_WRITERS);
	w = (uint16_t)(3 * VBLK_WRITERS);
	memset(gpa(CH_DATA(w)), 0x5f, VBLK_SECTOR);
	chain_set(w, VIRTIO_BLK_T_OUT, 60);
	avail_push(w);
	chain_set((uint16_t)(w + 3), VIRTIO_BLK_T_IN, 61);
	avail_push((uint16_t)(w + 3));
	notify_now();
	wait_used((uint16_t)(first + 1));
	used_elem(first, &id, &len);
	tally_check(id == (uint32_t)(w + 3) &&
	    *gpa(CH_STATUS((uint16_t)(w + 3))) == VIRTIO_BLK_S_OK &&
	    chain_data_is((uint16_t)(w + 3), 61) && *gpa(CH_STATUS(w)) == 0xff,
	    "cap: the read behind a capped write is answered, the write waits "
	    "for a writer's place");
	for (i = 0; i < VBLK_WRITERS; i++)
		let_go(50 + i);
	vblk_settle();
	tally_check(used_idx() == (uint16_t)(first + 2 + VBLK_WRITERS) &&
	    *gpa(CH_STATUS(w)) == VIRTIO_BLK_S_OK && file_is(60, 0x5f) &&
	    file_is(50, 0x50) && file_is(50 + VBLK_WRITERS - 1,
	    (uint8_t)(0x50 + VBLK_WRITERS - 1)),
	    "cap: every write landed once let go");
	next_used = (uint16_t)(first + 2 + VBLK_WRITERS);
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
}

/*
 * A read posted behind a held write is answered before it: the pool
 * does not make a read wait for the writes in front of it in the ring.
 */
static void
test_pool_order(void)
{
	uint32_t	id, len;
	uint16_t	first = next_used;

	hold(50);
	memset(gpa(CH_DATA(0)), 0x5a, VBLK_SECTOR);
	chain_set(0, VIRTIO_BLK_T_OUT, 50);
	avail_push(0);
	notify_now();
	wait_inside(1);
	chain_set(3, VIRTIO_BLK_T_IN, 60);
	avail_push(3);
	notify_now();
	wait_used((uint16_t)(first + 1));
	used_elem(first, &id, &len);
	tally_check(id == 3 && len == VBLK_SECTOR + 1 &&
	    *gpa(CH_STATUS(3)) == VIRTIO_BLK_S_OK && chain_data_is(3, 60) &&
	    *gpa(CH_STATUS(0)) == 0xff,
	    "pool: the read behind a held write is answered first, right");
	let_go(50);
	vblk_settle();
	used_elem((uint16_t)(first + 1), &id, &len);
	tally_check(used_idx() == (uint16_t)(first + 2) && id == 0 &&
	    *gpa(CH_STATUS(0)) == VIRTIO_BLK_S_OK && file_is(50, 0x5a),
	    "pool: the write answered when let go, on the file");
	next_used = (uint16_t)(first + 2);
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
}

/*
 * A table rewritten after the walk: a write through a table is taken
 * and held in pwritev; the guest then points the table's data entry at
 * another buffer and its header at another sector.  What lands is what
 * the walk copied: the first buffer's bytes on the first sector, the
 * other sector untouched.
 */
static void
test_indirect_rewrite(void)
{
	uint16_t	first = next_used;
	int		was = tables;

	tables = 1;
	hold(48);
	memset(gpa(CH_DATA(0)), 0x48, VBLK_SECTOR);
	memset(gpa(CH_DATA(3)), 0x99, VBLK_SECTOR);
	chain_set(0, VIRTIO_BLK_T_OUT, 48);
	avail_push(0);
	notify_now();
	wait_inside(1);
	tdesc_set(CH_TABLE(0), 1, CH_DATA(3), VBLK_SECTOR, DESC_F_NEXT, 2);
	hdr_set(CH_HDR(0), VIRTIO_BLK_T_OUT, 49);
	let_go(48);
	vblk_settle();
	tally_check(used_idx() == (uint16_t)(first + 1) &&
	    *gpa(CH_STATUS(0)) == VIRTIO_BLK_S_OK && file_is(48, 0x48) &&
	    file_is(49, 49),
	    "indirect: a table rewritten after the walk changes nothing that "
	    "lands");
	next_used = (uint16_t)(first + 1);
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
	tables = was;
}

/*
 * A flush syncs the writes that had returned when it began, and no
 * more: write A returned; a flush beside a held write B syncs once and
 * answers OK; B, let go, is the next flush's, which syncs again; a
 * flush after that has nothing and does not.
 */
static void
test_flush_count(void)
{
	uint32_t	id, len;
	uint16_t	first;
	int		s0;
	uint8_t		st;

	st = submit(VIRTIO_BLK_T_OUT, 70, 1, VBLK_SECTOR, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK, "count: write A returned");
	s0 = syncs;
	first = next_used;
	hold(71);
	memset(gpa(CH_DATA(0)), 0x71, VBLK_SECTOR);
	chain_set(0, VIRTIO_BLK_T_OUT, 71);
	avail_push(0);
	notify_now();
	wait_inside(1);
	hdr_set(CH_HDR(3), VIRTIO_BLK_T_FLUSH, 0);
	*gpa(CH_STATUS(3)) = 0xff;
	desc_set(3, CH_HDR(3), HDR_LEN, DESC_F_NEXT, 4);
	desc_set(4, CH_STATUS(3), 1, DESC_F_WRITE, 0);
	avail_push(3);
	notify_now();
	wait_used((uint16_t)(first + 1));
	used_elem(first, &id, &len);
	tally_check(id == 3 && *gpa(CH_STATUS(3)) == VIRTIO_BLK_S_OK &&
	    syncs == s0 + 1 && *gpa(CH_STATUS(0)) == 0xff,
	    "count: the flush beside held B synced A and answered OK");
	let_go(71);
	vblk_settle();
	next_used = (uint16_t)(first + 2);
	tally_check(used_idx() == next_used &&
	    *gpa(CH_STATUS(0)) == VIRTIO_BLK_S_OK && file_is(71, 0x71),
	    "count: B returned after it");
	reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && syncs == s0 + 2,
	    "count: the next flush syncs B, a bit would have skipped it");
	st = submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &len);
	tally_check(st == VIRTIO_BLK_S_OK && syncs == s0 + 2,
	    "count: and the one after has nothing to sync");
}

/*
 * The model: a copy of the disk in memory, and chains posted the way
 * the guest posts them, many at once to disjoint sectors.  Each round,
 * six writes held and six reads, posted interleaved; the reads are
 * answered first (nothing holds them), then the writes are let go in a
 * shuffled order and must come back in it.  Every read's bytes are the
 * copy's, every write's are on the file when its status says so, no
 * sector is half old and half new, and the used order differs from the
 * posting order, or the round proved nothing.
 */
#define MODEL_ROUNDS	64
#define MODEL_READS	6
#define MODEL_WRITES	(VBLK_THREADS - 1)	/* one worker free for the reads */
#define MODEL_N		(MODEL_READS + MODEL_WRITES)
#define MODEL_LO	100ULL
#define MODEL_HI	200ULL

static uint32_t	model_seed = 2026;

static uint32_t
model_rand(void)
{
	model_seed = model_seed * 1103515245u + 12345u;
	return (model_seed >> 8);
}

static void
test_pool_model(void)
{
	static uint8_t	model[FILE_SECTORS];
	uint64_t	sector[MODEL_N], s;
	uint32_t	id, len, i, j, r, nw;
	uint16_t	first, wr[MODEL_WRITES], order[MODEL_WRITES], h;
	int		reads_right = 1, writes_right = 1, reordered = 1;
	int		waited = 1;
	uint8_t		b;

	/* The disk as the cases above left it: one byte a sector. */
	for (s = 0; s < FILE_SECTORS; s++) {
		if (pread(disk, &b, 1, (off_t)(s * VBLK_SECTOR)) != 1)
			err(1, "pread model");
		model[s] = b;
	}
	for (r = 0; r < MODEL_ROUNDS; r++) {
		first = next_used;
		/* Distinct sectors of [LO, HI). */
		for (i = 0; i < MODEL_N; i++) {
			do {
				sector[i] = MODEL_LO + model_rand() %
				    (MODEL_HI - MODEL_LO);
				for (j = 0; j < i && sector[j] != sector[i];
				    j++)
					;
			} while (j < i);
		}
		/* Posted interleaved, a write first: the writes held. */
		for (i = 0, nw = 0; i < MODEL_N; i++) {
			h = (uint16_t)(3 * i);
			if (i % 2 == 0 && nw < MODEL_WRITES) {
				b = (uint8_t)(r * 7 + i + 1);
				memset(gpa(CH_DATA(h)), b, VBLK_SECTOR);
				hold(sector[i]);
				chain_set(h, VIRTIO_BLK_T_OUT, sector[i]);
				wr[nw++] = (uint16_t)i;
			} else {
				memset(gpa(CH_DATA(h)), 0xee, VBLK_SECTOR);
				chain_set(h, VIRTIO_BLK_T_IN, sector[i]);
			}
			avail_push(h);
		}
		notify_now();
		wait_inside(MODEL_WRITES);
		/* The reads, answered while every write waits. */
		wait_used((uint16_t)(first + MODEL_READS));
		for (i = 0; i < MODEL_READS; i++) {
			used_elem((uint16_t)(first + i), &id, &len);
			if (id % 3 != 0 || len != VBLK_SECTOR + 1)
				reads_right = 0;
		}
		for (i = 0; i < MODEL_N; i++) {
			h = (uint16_t)(3 * i);
			for (j = 0; j < MODEL_WRITES && wr[j] != i; j++)
				;
			if (j < MODEL_WRITES) {
				if (*gpa(CH_STATUS(h)) != 0xff)
					waited = 0;
			} else if (*gpa(CH_STATUS(h)) != VIRTIO_BLK_S_OK ||
			    !chain_data_is(h, model[sector[i]]))
				reads_right = 0;
		}
		/* The writes let go in a shuffled order, back in it. */
		for (i = 0; i < MODEL_WRITES; i++)
			order[i] = wr[i];
		for (i = MODEL_WRITES - 1; i > 0; i--) {
			j = model_rand() % (i + 1);
			h = order[i];
			order[i] = order[j];
			order[j] = h;
		}
		for (i = 0; i < MODEL_WRITES; i++) {
			let_go(sector[order[i]]);
			wait_used((uint16_t)(first + MODEL_READS + i + 1));
			used_elem((uint16_t)(first + MODEL_READS + i), &id,
			    &len);
			h = (uint16_t)(3 * order[i]);
			if (id != h || len != 1 ||
			    *gpa(CH_STATUS(h)) != VIRTIO_BLK_S_OK ||
			    !file_is(sector[order[i]],
			    (uint8_t)(r * 7 + order[i] + 1)))
				writes_right = 0;
			model[sector[order[i]]] =
			    (uint8_t)(r * 7 + order[i] + 1);
		}
		/* Posted a write first; answered a read first: reordered. */
		used_elem(first, &id, &len);
		if (id == 0)
			reordered = 0;
		vblk_settle();
		next_used = (uint16_t)(first + MODEL_N);
		reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
	}
	tally_check(reads_right,
	    "model: every read's bytes the copy's, answered while writes wait");
	tally_check(writes_right && waited,
	    "model: every write on the file as it answers, in the order let go");
	tally_check(reordered,
	    "model: the used order is not the posting order, every round");
}

/*
 * A stop with a request in flight: the held write is answered before
 * the threads end, and a chain not yet taken stays in the ring,
 * unconsumed; nothing is both.
 */
/*
 * A reset with a request in flight: the vcpu's status write waits for
 * the held write to be answered before the ring changes under it; the
 * write is on the file, its status said, and the device comes back up.
 */
static atomic_int	reset_begun;

static void *
let_go_at_reset(void *arg)
{
	(void)arg;
	while (!atomic_load(&reset_begun))
		(void)usleep(1000);
	let_go(90);
	return (NULL);
}

static void
test_reset_inflight(void)
{
	pthread_t	t;

	hold(90);
	memset(gpa(CH_DATA(0)), 0x90, VBLK_SECTOR);
	chain_set(0, VIRTIO_BLK_T_OUT, 90);
	avail_push(0);
	notify_now();
	wait_inside(1);
	if (pthread_create(&t, NULL, let_go_at_reset, NULL) != 0)
		errx(1, "pthread_create");
	atomic_store(&reset_begun, 1);
	reg_write(R_STATUS, 0);
	(void)pthread_join(t, NULL);
	tally_check(*gpa(CH_STATUS(0)) == VIRTIO_BLK_S_OK && file_is(90, 0x90) &&
	    reg_read(R_STATUS) == 0,
	    "reset: the write in flight answered first, then the device reset");
	driver_up();
}

static atomic_int	stop_begun;

static void *
let_go_at_stop(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop_begun))
		(void)usleep(1000);
	let_go(80);
	return (NULL);
}

static void
test_stop_inflight(void)
{
	pthread_t	t;
	uint32_t	id, len;
	uint16_t	first = next_used;
	uint8_t		buf[VBLK_SECTOR];
	size_t		i;
	int		d, on_file = 1;

	/* The stop closes the disk's descriptor: the read-back on a dup. */
	if ((d = dup(disk)) < 0)
		err(1, "dup");
	hold(80);
	memset(gpa(CH_DATA(0)), 0x80, VBLK_SECTOR);
	chain_set(0, VIRTIO_BLK_T_OUT, 80);
	avail_push(0);
	notify_now();
	wait_inside(1);
	if (pthread_create(&t, NULL, let_go_at_stop, NULL) != 0)
		errx(1, "pthread_create");
	atomic_store(&stop_begun, 1);
	vblk_stop();
	(void)pthread_join(t, NULL);
	if (pread(d, buf, sizeof(buf), (off_t)(80 * VBLK_SECTOR)) !=
	    (ssize_t)sizeof(buf))
		err(1, "pread back");
	for (i = 0; i < sizeof(buf); i++)
		if (buf[i] != 0x80)
			on_file = 0;
	(void)close(d);
	used_elem(first, &id, &len);
	tally_check(used_idx() == (uint16_t)(first + 1) && id == 0 &&
	    *gpa(CH_STATUS(0)) == VIRTIO_BLK_S_OK && on_file,
	    "stop: the write in flight answered before the threads end");
	next_used = (uint16_t)(first + 1);
}

/*
 * The read-only disk (-r): its own window, VIRTIO_BLK_F_RO and no flush
 * offered, a read served, a write and a flush refused before the file,
 * and only a descriptor open read-only taken.
 */
static void
test_ro(void)
{
	char		path[] = "/tmp/vblk-ro-XXXXXX";
	uint8_t		data[4];
	uint32_t	ul;
	int		ro;

	/* The disk's own fd went with its vblk_stop: a new file, the same. */
	disk = scratch(path, (off_t)(FILE_SECTORS * VBLK_SECTOR));
	fill_file();
	ro = open(path, O_RDONLY);
	unlink(path);
	tally_check(ro >= 0 && vblk_check_fd(ro, 1) == 0 &&
	    vblk_check_fd(ro, 0) == -1 && vblk_check_fd(disk, 1) == -1,
	    "ro: only a read-only descriptor is a read-only disk");
	tally_check(vblk_start(&vm, ro, 1, 0) == 0, "ro: the device takes it");
	dev_base = VBRO_MMIO_BASE;
	tally_check((dev_feat(0) & VBLK_F_RO) != 0 &&
	    (dev_feat(0) & VBLK_F_FLUSH) == 0,
	    "ro: VIRTIO_BLK_F_RO offered, no flush");
	driver_up();
	tally_check(submit(VIRTIO_BLK_T_IN, 3, 1, VBLK_SECTOR, DESC_F_WRITE,
	    &ul) ==
	    VIRTIO_BLK_S_OK && data_is(0, VBLK_SECTOR, 3),
	    "ro: a read is served");
	memset(gpa(DATA_BUF), 0xee, VBLK_SECTOR);
	tally_check(submit(VIRTIO_BLK_T_OUT, 3, 1, VBLK_SECTOR, 0, &ul) ==
	    VIRTIO_BLK_S_IOERR && file_is(3, 3),
	    "ro: a write is IOERR and the file is as it was");
	tally_check(submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &ul) ==
	    VIRTIO_BLK_S_IOERR, "ro: a flush is IOERR");
	/* Indirect tables are the read-write disk's offer alone. */
	tally_check((dev_feat(0) & VF_INDIRECT_DESC) == 0 &&
	    tsubmit(VIRTIO_BLK_T_IN, 3, 1, VBLK_SECTOR, DESC_F_WRITE,
	    DESC_F_INDIRECT, &ul) == 0xff && WEDGED &&
	    vmm_halt == VMM_HALT_HOSTILE,
	    "ro: no indirect tables offered, and a table is a chain that lies");
	tally_check(vblk_mmio(&vm, VBLK_MMIO_BASE, 4, data, 0) == 0,
	    "ro: the disk's window is not served without -b");
	vblk_stop();
	close(disk);
	dev_base = VBLK_MMIO_BASE;
}

/*
 * ttvm's place disk (direct): the fd set O_DIRECT, the block
 * size offered, and data through the bounce buffer both ways, from
 * guest buffers at no alignment of their own.  The medium itself (a
 * write dropped under dom0's cache) is test_mon_place's lying leg.
 */
static void
test_direct(void)
{
	char		path[] = "/var/tmp/vblk-direct-XXXXXX";
	char		path2[] = "/var/tmp/vblk-plain-XXXXXX";
	uint32_t	ul, blk;
	int		fl;

	disk = scratch(path, (off_t)(FILE_SECTORS * VBLK_SECTOR));
	fill_file();
	(void)fsync(disk);
	unlink(path);
	tally_check(vblk_start(&vm, disk, 0, 1) == 0 && (fl = fcntl(disk,
	    F_GETFL)) != -1 && (fl & O_DIRECT) != 0,
	    "direct: the place disk taken, set O_DIRECT");
	blk = reg_read(R_CONFIG + VBLK_CFG_BLK_SIZE);
	tally_check((dev_feat(0) & VBLK_F_BLK_SIZE) != 0 && (blk == 512 ||
	    blk == 4096), "direct: the block size offered, 512 or 4096");
	driver_up();
	/* Two descriptors of half a block each: the bounce gathers them. */
	memset(gpa(DATA_BUF), 0x71, blk / 2);
	memset(gpa(DATA_BUF + blk / 2), 0x72, blk / 2);
	tally_check(submit(VIRTIO_BLK_T_OUT, 8, 2, blk / 2, 0, &ul) ==
	    VIRTIO_BLK_S_OK && submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &ul) ==
	    VIRTIO_BLK_S_OK, "direct: a write of one block and its flush");
	memset(gpa(DATA_BUF), 0, blk);
	tally_check(submit(VIRTIO_BLK_T_IN, 8, 2, blk / 2, DESC_F_WRITE, &ul) ==
	    VIRTIO_BLK_S_OK && data_is(0, blk / 2, 0x71) && data_is(blk / 2,
	    blk / 2, 0x72), "direct: read back, scattered to both");
	tally_check(blk == 512 || submit(VIRTIO_BLK_T_IN, 9, 1, VBLK_SECTOR,
	    DESC_F_WRITE, &ul) == VIRTIO_BLK_S_IOERR,
	    "direct: a request not whole blocks is IOERR, no syscall");
	/*
	 * A flush that failed is the disk's for good: the
	 * kernel reported the lost write once, and the next fdatasync of
	 * the fd says 0 over it.  Every later flush and write is IOERR.
	 */
	memset(gpa(DATA_BUF), 0x73, blk);
	sync_fail = 1;
	tally_check(submit(VIRTIO_BLK_T_OUT, 8, 1, blk, 0, &ul) ==
	    VIRTIO_BLK_S_OK && submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &ul) ==
	    VIRTIO_BLK_S_IOERR, "flush: a failed fdatasync is IOERR");
	tally_check(submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0, 0, &ul) ==
	    VIRTIO_BLK_S_IOERR && submit(VIRTIO_BLK_T_OUT, 8, 1, blk, 0,
	    &ul) == VIRTIO_BLK_S_IOERR, "flush: then every flush and write "
	    "IOERR, never an OK over the lost write");
	vblk_stop();
	close(disk);
	/* The next disk, not direct, is offered exactly its own bits. */
	disk = scratch(path2, (off_t)(FILE_SECTORS * VBLK_SECTOR));
	unlink(path2);
	tally_check(vblk_start(&vm, disk, 0, 0) == 0 &&
	    (dev_feat(0) & VBLK_F_BLK_SIZE) == 0 && (fcntl(disk, F_GETFL) &
	    O_DIRECT) == 0, "direct: a disk after it plain, no block size");
	vblk_stop();
	close(disk);
}

/*
 * One record to the hot-plug slot's socket, fd with it when not -1
 * (and fd2 too, when not -1):
 * the slot's answer's rc, or -1 when none came.
 */
static int
hot_ask(int s, uint32_t op, int fd, int fd2)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(2 * sizeof(int))];
	}		 c;
	struct hot_msg	 m;
	int		 fds[2] = { fd, fd2 };
	size_t		 nfd = fd2 >= 0 ? 2 : 1;
	struct msghdr	 mh;
	struct cmsghdr	*cm;
	struct iovec	 iov;

	memset(&m, 0, sizeof(m));
	m.op = op;
	m.nonce = 0x5157ULL + op;
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = &m;
	iov.iov_len = sizeof(m);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&c, 0, sizeof(c));
		mh.msg_control = c.b;
		mh.msg_controllen = CMSG_SPACE(nfd * sizeof(int));
		cm = CMSG_FIRSTHDR(&mh);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(nfd * sizeof(int));
		memcpy(CMSG_DATA(cm), fds, nfd * sizeof(int));
	}
	if (sendmsg(s, &mh, 0) != (ssize_t)sizeof(m) ||
	    recv(s, &m, sizeof(m), 0) != (ssize_t)sizeof(m) ||
	    m.op != HOT_DONE || (m.rc != EPROTO && m.nonce != 0x5157ULL + op))
		return (-1);
	return ((int)m.rc);
}

static uint64_t
capacity(void)
{
	return ((uint64_t)reg_read(R_CONFIG + VBLK_CFG_CAPACITY) |
	    (uint64_t)reg_read(R_CONFIG + VBLK_CFG_CAPACITY + 4) << 32);
}

/* The config interrupt raised since the last look, and acked. */
static int
config_fired(void)
{
	int	on = (reg_read(R_INT_STATUS) & INT_CONFIG) != 0;

	reg_write(R_INT_ACK, INT_CONFIG);
	return (on);
}

/*
 * The hot-plug slot (-H): empty at the start, a disk of no size whose
 * GET_ID says HOT_SLOT_ID; a give takes the disk, the size and the
 * generation change and the config interrupt fires; a second give is
 * refused while it holds one; an empty syncs and lets go; a record of
 * no op, a give of two disks, of a read-only disk or of one not O_DSYNC
 * is refused; the monitor's
 * hang-up empties it.
 */
static void
test_hot(void)
{
	char		path[] = "/tmp/vblk-hot-XXXXXX";
	char		path2[] = "/tmp/vblk-hot2-XXXXXX";
	char		id[ID_LEN + 1];
	uint32_t	ul, gen;
	uint64_t	cap = 1;
	int		sv[2], ro, hd, i;

	disk = scratch(path, (off_t)(FILE_SECTORS * VBLK_SECTOR));
	fill_file();
	ro = open(path, O_RDONLY | O_DSYNC);
	hd = open(path, O_RDWR | O_DSYNC);
	unlink(path);
	if (ro < 0 || hd < 0 || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		err(1, "the slot's files");
	tally_check(vblk_hot_start(&vm, sv[1]) == 0, "hot: the slot starts");
	dev_base = VBHP_MMIO_BASE;
	driver_up();
	gen = reg_read(R_CONFIG_GEN);
	memset(gpa(DATA_BUF), 0, ID_LEN);
	tally_check(capacity() == 0 && submit(VIRTIO_BLK_T_GET_ID, 0, 1,
	    ID_LEN, DESC_F_WRITE, &ul) == VIRTIO_BLK_S_OK &&
	    memcpy(id, gpa(DATA_BUF), ID_LEN) != NULL &&
	    (id[ID_LEN] = '\0') == '\0' && strcmp(id, HOT_SLOT_ID) == 0,
	    "hot: empty, a disk of no size, its id the slot's");
	tally_check(submit(VIRTIO_BLK_T_IN, 0, 1, VBLK_SECTOR, DESC_F_WRITE,
	    &ul) == VIRTIO_BLK_S_IOERR && submit(VIRTIO_BLK_T_FLUSH, 0, 0, 0,
	    0, &ul) == VIRTIO_BLK_S_OK,
	    "hot: empty, a read is IOERR, a flush has nothing to sync");
	tally_check(hot_ask(sv[0], HOT_GIVE, ro, -1) == EINVAL &&
	    hot_ask(sv[0], HOT_GIVE, disk, -1) == EINVAL && capacity() == 0,
	    "hot: a read-only disk, or one not O_DSYNC, is refused");
	(void)config_fired();
	tally_check(hot_ask(sv[0], HOT_GIVE, hd, -1) == 0 &&
	    capacity() == FILE_SECTORS && reg_read(R_CONFIG_GEN) != gen &&
	    config_fired(), "hot: a give takes the disk: its size, a new "
	    "generation, the config interrupt");
	tally_check(submit(VIRTIO_BLK_T_IN, 3, 1, VBLK_SECTOR, DESC_F_WRITE,
	    &ul) == VIRTIO_BLK_S_OK && data_is(0, VBLK_SECTOR, 3),
	    "hot: the disk is read");
	tally_check(hot_ask(sv[0], HOT_GIVE, ro, -1) == EBUSY &&
	    capacity() == FILE_SECTORS, "hot: a second give is refused");
	memset(gpa(DATA_BUF), 0xee, VBLK_SECTOR);
	i = syncs;
	tally_check(submit(VIRTIO_BLK_T_OUT, 5, 1, VBLK_SECTOR, 0, &ul) ==
	    VIRTIO_BLK_S_OK && hot_ask(sv[0], HOT_EMPTY, -1, -1) == 0 &&
	    syncs == i + 1 && capacity() == 0 && config_fired() &&
	    file_is(5, 0xee), "hot: an empty syncs the write and lets go");
	tally_check(submit(VIRTIO_BLK_T_OUT, 5, 1, VBLK_SECTOR, 0, &ul) ==
	    VIRTIO_BLK_S_IOERR && hot_ask(sv[0], HOT_EMPTY, -1, -1) == 0 &&
	    hot_ask(sv[0], 9, -1, -1) == EPROTO && hot_ask(sv[0], HOT_EMPTY,
	    ro, -1) == EPROTO && hot_ask(sv[0], HOT_GIVE, hd, ro) == EPROTO &&
	    capacity() == 0, "hot: then a write is IOERR; an empty slot "
	    "empties; a record of no op, an empty with a disk, a give of two "
	    "refused");
	/* The device closed its copy: the monitor gives another disk. */
	close(disk);
	close(hd);
	disk = scratch(path2, (off_t)(FILE_SECTORS * VBLK_SECTOR));
	hd = open(path2, O_RDWR | O_DSYNC);
	unlink(path2);
	tally_check(hd >= 0 && hot_ask(sv[0], HOT_GIVE, hd, -1) == 0 &&
	    capacity() == FILE_SECTORS, "hot: a disk given again");
	(void)close(sv[0]);
	for (i = 0; i < 5000 && (cap = capacity()) != 0; i++)
		(void)usleep(1000);
	tally_check(cap == 0, "hot: the monitor's hang-up empties the slot");
	vblk_stop();
	close(ro);
	close(hd);
	close(disk);
	dev_base = VBLK_MMIO_BASE;
	disk = -1;
}


int
main(void)
{
	char	path[] = "/tmp/vblk-disk-XXXXXX";
	long	pg = sysconf(_SC_PAGESIZE);
	uint8_t	*map;
	int	d2;

	tally_plan(167);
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
	test_big();
	tally_check(vblk_start(&vm, disk, 0, 0) == 0,
	    "start: the device takes the disk");
	test_probe();
	test_io();
	test_two_vcpus();
	test_flush_async();
	test_framing();
	test_wrong();
	test_alias();
	test_hostile();
	test_stop();
	tally_check(halts == 10,
	    "halt: one halt per hostile chain or layout, ten");
	test_indirect();
	test_indirect_hostile();
	tally_check(halts == 10 + INDIRECT_REFUSALS,
	    "halt: one halt per refused table, and no more");
	test_pool_order();
	test_pool_cap();
	test_flush_count();
	test_pool_model();
	test_reset_inflight();
	/* The pool again, every chain in a table, then every other one. */
	fprintf(stderr, "--- the pool, every chain in a table ---\n");
	fill_file();	/* each pass from the pattern: the cases expect it */
	tables = 1;
	test_pool_order();
	test_pool_cap();
	test_flush_count();
	test_pool_model();
	test_indirect_rewrite();
	test_reset_inflight();
	fprintf(stderr, "--- the pool, tables and direct chains mixed ---\n");
	tables = 2;
	model_seed = 2027;
	test_pool_model();
	tables = 0;
	/* The stop with a write in flight, direct, then through a table. */
	if ((d2 = dup(disk)) < 0)
		err(1, "dup");
	test_stop_inflight();
	disk = d2;
	tally_check(vblk_start(&vm, disk, 0, 0) == 0,
	    "start: the device takes the disk again after the stop");
	driver_up();
	tables = 1;
	test_stop_inflight();
	tables = 0;
	disk = -1;
	test_ro();
	test_direct();
	test_hot();

	return (tally_done());
}
