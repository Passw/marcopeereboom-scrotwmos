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
 * test_virtio_fs — the virtio-mmio shared-filesystem transport, without
 * KVM.  The test plays the Linux driver as test_vblk does: a split
 * virtqueue in guarded "guest" RAM, the register block driven through
 * viofs_mmio() with 32-bit accesses, the config tag read byte-wise the
 * way the driver reads it, and the server rooted on a real temp
 * directory.
 *
 * The FUSE server itself is proven exhaustively by test_vfs_fuse; here
 * the subject is the transport: that a request gathered from the
 * device-readable descriptors reaches the server and its reply is
 * scattered back across the device-writable ones, that a FORGET with no
 * reply buffer is consumed and answered nothing, that the two queues
 * both drain, that the config tag reads as "share", and that a hostile
 * ring halts the guest and a stop is honoured between chains.
 */

#define _GNU_SOURCE

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/fuse_srv.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/fuse.h>

#define RAM_SIZE	(16ULL << 20)
#define QNUM		VFS_QUEUE_MAX
#define WATCHDOG_S	60
#define NOT_SERVED	0xffffffffU

/* Guest layout: two rings, then the request and reply buffers. */
#define Q1_DESC		0x10000ULL	/* request queue (index 1) */
#define Q1_AVAIL	0x10800ULL
#define Q1_USED		0x10c00ULL
#define Q0_DESC		0x14000ULL	/* hiprio queue (index 0) */
#define Q0_AVAIL	0x14800ULL
#define Q0_USED		0x14c00ULL
#define REQ_BUF		0x20000ULL	/* device-readable: the request */
#define REP_BUF		0x30000ULL	/* device-writable: the reply */
#define BIG_BUF		0x200000ULL	/* room for an over-max request */
#define VFS_BUF_MAX	((1U << 20) + 4096)	/* must match virtio_fs.c */

#define STATUS_LIVE	(VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | \
			    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK)
#define WEDGED		(reg_read(R_STATUS) & VIRTIO_S_NEEDS_RESET)
#define INH		((uint32_t)sizeof(struct fuse_in_header))
#define OUTH		((uint32_t)sizeof(struct fuse_out_header))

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
static int		rootfd = -1;
static uint16_t		avail_idx[2];	/* per queue */
static uint16_t		next_used[2];
static int		stopping;
static uint64_t		uniq = 1;

int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	__atomic_store_n(&vmm_halt, why, __ATOMIC_RELEASE);
}

int
vm_stopping(void)
{
	return (stopping);
}

static int	line;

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
	if (il->irq != VFS_IRQ)
		errx(1, "unexpected irq %u", il->irq);
	line = (int)il->level;
	return (0);
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* --- register block ----------------------------------------------------- */

static uint32_t
reg_read_len(uint64_t off, uint32_t len)
{
	uint8_t		data[8];
	uint32_t	v;

	memset(data, 0x5a, sizeof(data));
	if (viofs_mmio(&vm, VFS_MMIO_BASE + off, len, data, 0) != 1)
		errx(1, "read 0x%llx not ours", (unsigned long long)off);
	v = 0;
	memcpy(&v, data, len);
	return (v);
}

static uint32_t
reg_read(uint64_t off)
{
	return (reg_read_len(off, 4));
}

static void
reg_write(uint64_t off, uint32_t v)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (viofs_mmio(&vm, VFS_MMIO_BASE + off, 4, data, 1) != 1)
		errx(1, "write 0x%llx not ours", (unsigned long long)off);
}

static void
reg_write_len(uint64_t off, uint32_t v, uint32_t len)
{
	uint8_t	data[8];

	memset(data, 0, sizeof(data));
	memcpy(data, &v, sizeof(v));
	if (viofs_mmio(&vm, VFS_MMIO_BASE + off, len, data, 1) != 1)
		errx(1, "write 0x%llx not ours", (unsigned long long)off);
}

/* One config byte, read the width the driver reads the tag at. */
static uint8_t
cfg_byte(uint64_t i)
{
	uint8_t	data[8];

	memset(data, 0x5a, sizeof(data));
	if (viofs_mmio(&vm, VFS_MMIO_BASE + R_CONFIG + i, 1, data, 0) != 1)
		errx(1, "config read not ours");
	return (data[0]);
}

/* --- guest memory ------------------------------------------------------- */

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
desc_set(uint64_t base, uint16_t i, uint64_t addr, uint32_t len,
    uint16_t flags, uint16_t next)
{
	struct vring_desc	d;

	d.addr = addr;
	d.len = len;
	d.flags = flags;
	d.next = next;
	memcpy(gpa(base + VRING_DESC_SIZE(i)), &d, sizeof(d));
}

static uint64_t	q_desc[2]  = { Q0_DESC, Q1_DESC };
static uint64_t	q_avail[2] = { Q0_AVAIL, Q1_AVAIL };
static uint64_t	q_used[2]  = { Q0_USED, Q1_USED };

static void
avail_push(int q, uint16_t head)
{
	st16(q_avail[q] + VRING_AVAIL_RING(avail_idx[q] % QNUM), head);
	avail_idx[q]++;
	st16(q_avail[q] + VRING_AVAIL_IDX, avail_idx[q]);
}

static uint16_t
used_idx(int q)
{
	return (ld16(q_used[q] + VRING_USED_IDX));
}

static uint32_t
used_len(int q, uint16_t i)
{
	return (ld32(q_used[q] + VRING_USED_ELEM(i % QNUM) +
	    offsetof(struct vring_used_elem, len)));
}

/* --- the driver's setup ------------------------------------------------- */

static uint32_t
queue_setup(uint32_t sel, uint32_t num)
{
	reg_write(R_QUEUE_SEL, sel);
	reg_write(R_QUEUE_NUM, num);
	reg_write(R_QUEUE_DESC_LO, (uint32_t)q_desc[sel]);
	reg_write(R_QUEUE_DESC_HI, 0);
	reg_write(R_QUEUE_DRV_LO, (uint32_t)q_avail[sel]);
	reg_write(R_QUEUE_DRV_HI, 0);
	reg_write(R_QUEUE_DEV_LO, (uint32_t)q_used[sel]);
	reg_write(R_QUEUE_DEV_HI, 0);
	reg_write(R_QUEUE_READY, 1);
	return (reg_read(R_QUEUE_READY));
}

static uint32_t
dev_feat(uint32_t sel)
{
	reg_write(R_DEV_FEAT_SEL, sel);
	return (reg_read(R_DEV_FEAT));
}

static uint32_t
negotiate(uint32_t feat_lo, uint32_t feat_hi)
{
	int	q;

	reg_write(R_STATUS, 0);
	memset(gpa(Q0_DESC), 0, 0x8000);
	for (q = 0; q < 2; q++) {
		avail_idx[q] = 0;
		next_used[q] = 0;
	}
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

static void
driver_up(void)
{
	(void)negotiate(dev_feat(0), dev_feat(1));
	(void)queue_setup(0, QNUM);
	(void)queue_setup(1, QNUM);
	reg_write(R_STATUS, STATUS_LIVE);
}

/* --- FUSE requests over the ring ---------------------------------------- */

/* Build a request at REQ_BUF; return its total length. */
static uint32_t
mkfuse(uint32_t op, uint64_t nodeid, const void *body, uint32_t blen)
{
	struct fuse_in_header	h;

	memset(&h, 0, sizeof(h));
	h.len = INH + blen;
	h.opcode = op;
	h.unique = uniq++;
	h.nodeid = nodeid;
	memcpy(gpa(REQ_BUF), &h, sizeof(h));
	if (blen > 0)
		memcpy(gpa(REQ_BUF + INH), body, blen);
	return (INH + blen);
}

/*
 * Post a one-in, one-out chain on the request queue: the request at
 * REQ_BUF (rlen bytes, device-readable) and REP_BUF (repcap bytes,
 * device-writable).  Returns the used length, or NOT_SERVED.
 */
static uint32_t
submit(uint32_t rlen, uint32_t repcap)
{
	uint16_t	want = (uint16_t)(next_used[1] + 1);

	memset(gpa(REP_BUF), 0, repcap);
	desc_set(Q1_DESC, 0, REQ_BUF, rlen, DESC_F_NEXT, 1);
	desc_set(Q1_DESC, 1, REP_BUF, repcap, DESC_F_WRITE, 0);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	if (used_idx(1) != want)
		return (NOT_SERVED);
	next_used[1] = want;
	return (used_len(1, (uint16_t)(want - 1)));
}

/* The FUSE error the reply at REP_BUF carries (0 = success). */
static int32_t
rep_error(void)
{
	struct fuse_out_header	oh;

	memcpy(&oh, gpa(REP_BUF), sizeof(oh));
	return (oh.error);
}

static void *
rep_body(void)
{
	return (gpa(REP_BUF + OUTH));
}

/* INIT the session so later ops are honoured. */
static void
fuse_init(void)
{
	struct fuse_init_in	in;
	uint32_t		rlen, ul;

	memset(&in, 0, sizeof(in));
	in.major = 7;
	in.minor = FUSE_KERNEL_MINOR_VERSION;
	in.max_readahead = 131072;
	rlen = mkfuse(FUSE_INIT, 0, &in, sizeof(in));
	ul = submit(rlen, OUTH + (uint32_t)sizeof(struct fuse_init_out));
	if (ul == NOT_SERVED || rep_error() != 0)
		errx(1, "FUSE INIT failed over the ring");
}

/* LOOKUP/CREATE a name under a parent, returning nodeid (0 on error). */
static uint64_t
do_create(uint64_t parent, const char *name, uint64_t *fh)
{
	uint8_t			buf[128];
	struct fuse_create_in	*ci = (void *)buf;
	struct fuse_entry_out	*eo;
	struct fuse_open_out	*oo;
	uint32_t		 rlen, ul;

	memset(ci, 0, sizeof(*ci));
	ci->flags = O_RDWR;
	ci->mode = 0644;
	memcpy(buf + sizeof(*ci), name, strlen(name) + 1);
	rlen = mkfuse(FUSE_CREATE, parent, buf,
	    (uint32_t)(sizeof(*ci) + strlen(name) + 1));
	ul = submit(rlen, OUTH + (uint32_t)(sizeof(*eo) + sizeof(*oo)));
	if (ul == NOT_SERVED || rep_error() != 0)
		return (0);
	eo = rep_body();
	oo = (void *)((uint8_t *)rep_body() + sizeof(*eo));
	if (fh != NULL)
		*fh = oo->fh;
	return (eo->nodeid);
}

/* --- the cases ---------------------------------------------------------- */

static void
test_fd(void)
{
	int	fd, sv[2];

	fd = open("/dev/null", O_RDONLY);
	CHECK(fd >= 0 && viofs_check_fd(fd) == -1,
	    "fd: a character device is refused");
	close(fd);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
		CHECK(viofs_check_fd(sv[0]) == -1, "fd: a socket is refused");
		close(sv[0]);
		close(sv[1]);
	}
	CHECK(viofs_check_fd(-1) == -1, "fd: -1 is refused");
	CHECK(viofs_check_fd(rootfd) == 0, "fd: a directory is accepted");
}

static void
test_probe(void)
{
	uint32_t	st;
	uint8_t		tag[VFS_CFG_TAG_LEN + 1];
	uint32_t	nq;
	int		i;

	st = negotiate(dev_feat(0), dev_feat(1));
	CHECK((st & VIRTIO_S_FEATURES_OK) != 0,
	    "probe: FEATURES_OK for exactly what was offered");
	CHECK(dev_feat(0) == 0 && dev_feat(1) == VF_VERSION_1,
	    "probe: the offer is VERSION_1 alone");
	st = negotiate(0, 0);
	CHECK((st & VIRTIO_S_FEATURES_OK) == 0,
	    "probe: a driver that drops VERSION_1 is refused FEATURES_OK");
	(void)negotiate(dev_feat(0), dev_feat(1));
	CHECK(reg_read(R_DEVICE_ID) == VMMIO_ID_FS &&
	    reg_read(R_MAGIC) == VMMIO_MAGIC && reg_read(R_VERSION) == 2,
	    "probe: an fs device (id 26), virtio-mmio v2");

	/* The tag, read one byte at a time as the driver reads it. */
	for (i = 0; i < VFS_CFG_TAG_LEN; i++)
		tag[i] = cfg_byte((uint64_t)i);
	tag[VFS_CFG_TAG_LEN] = '\0';
	CHECK(strcmp((char *)tag, "share") == 0,
	    "probe: the config tag reads \"share\", NUL-padded");
	nq = reg_read(R_CONFIG + VFS_CFG_NUM_QUEUES);
	CHECK(nq == 1, "probe: one request queue is advertised");

	reg_write(R_QUEUE_SEL, 0);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == QNUM, "probe: hiprio queue depth");
	reg_write(R_QUEUE_SEL, 1);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == QNUM, "probe: request queue depth");
	reg_write(R_QUEUE_SEL, 2);
	CHECK(reg_read(R_QUEUE_NUM_MAX) == 0,
	    "probe: a third queue does not exist");
	{
		uint8_t	data[8];

		CHECK(viofs_mmio(&vm, VFS_MMIO_BASE + VFS_MMIO_SIZE, 4, data,
		    0) == 0 && viofs_mmio(&vm, VFS_MMIO_BASE - 4, 4, data,
		    0) == 0, "probe: an address outside the window is not ours");
	}
	driver_up();
}

static void
test_roundtrip(void)
{
	struct fuse_init_out	*io;
	struct fuse_attr_out	*ao;
	struct fuse_write_in	*wi;
	uint8_t			 buf[128];
	uint64_t		 nid, fh = 0;
	uint32_t		 rlen, ul;

	driver_up();

	/* INIT: the reply is a fuse_init_out with our version. */
	{
		struct fuse_init_in	in;

		memset(&in, 0, sizeof(in));
		in.major = 7;
		in.minor = FUSE_KERNEL_MINOR_VERSION;
		rlen = mkfuse(FUSE_INIT, 0, &in, sizeof(in));
		ul = submit(rlen, OUTH + (uint32_t)sizeof(*io));
		io = rep_body();
		CHECK(ul == OUTH + sizeof(*io) && rep_error() == 0 &&
		    io->major == FUSE_KERNEL_VERSION && line == 1,
		    "round-trip: INIT negotiates and the used irq is raised");
	}
	reg_write(R_INT_ACK, INT_VRING);

	/* GETATTR of the root: it is a directory. */
	rlen = mkfuse(FUSE_GETATTR, 1, NULL, 0);
	ul = submit(rlen, OUTH + (uint32_t)sizeof(*ao));
	ao = rep_body();
	CHECK(ul == OUTH + sizeof(*ao) && rep_error() == 0 &&
	    S_ISDIR(ao->attr.mode),
	    "round-trip: GETATTR of the root is a directory");

	/* CREATE a file, WRITE to it, READ it back through the ring. */
	nid = do_create(1, "f", &fh);
	CHECK(nid != 0 && fh != 0, "round-trip: CREATE makes a file");

	wi = (void *)buf;
	memset(wi, 0, sizeof(*wi));
	wi->fh = fh;
	wi->size = 2;
	memcpy(buf + sizeof(*wi), "hi", 2);
	rlen = mkfuse(FUSE_WRITE, nid, buf, (uint32_t)(sizeof(*wi) + 2));
	ul = submit(rlen, OUTH + (uint32_t)sizeof(struct fuse_write_out));
	CHECK(ul != NOT_SERVED && rep_error() == 0 &&
	    ((struct fuse_write_out *)rep_body())->size == 2,
	    "round-trip: WRITE stores two bytes");
	{
		struct fuse_read_in	ri;

		memset(&ri, 0, sizeof(ri));
		ri.fh = fh;
		ri.size = 2;
		rlen = mkfuse(FUSE_READ, nid, &ri, sizeof(ri));
		ul = submit(rlen, OUTH + 2);
		CHECK(ul == OUTH + 2 && rep_error() == 0 &&
		    memcmp(rep_body(), "hi", 2) == 0,
		    "round-trip: READ returns what WRITE stored");
	}
}

/* A request split over two readable descriptors, reply over two writable. */
static void
test_framing(void)
{
	struct fuse_attr_out	*ao;
	uint32_t		 rlen, want;
	uint16_t		 w;

	driver_up();
	fuse_init();

	rlen = mkfuse(FUSE_GETATTR, 1, NULL, 0);
	want = (uint16_t)(next_used[1] + 1);
	memset(gpa(REP_BUF), 0, 256);
	/* request: header split 20 + rest; reply: OUTH split, then body. */
	desc_set(Q1_DESC, 0, REQ_BUF, 20, DESC_F_NEXT, 1);
	desc_set(Q1_DESC, 1, REQ_BUF + 20, rlen - 20, DESC_F_NEXT, 2);
	desc_set(Q1_DESC, 2, REP_BUF, OUTH, DESC_F_WRITE | DESC_F_NEXT, 3);
	desc_set(Q1_DESC, 3, REP_BUF + OUTH,
	    (uint32_t)sizeof(struct fuse_attr_out), DESC_F_WRITE, 0);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	w = used_idx(1);
	ao = rep_body();
	CHECK(w == want && rep_error() == 0 && S_ISDIR(ao->attr.mode),
	    "framing: a request and reply split across descriptors");
	next_used[1] = want;
}

/* FORGET rides the hiprio queue, carries no reply, and is consumed. */
static void
test_forget(void)
{
	struct fuse_forget_in	fg;
	struct fuse_in_header	h;
	uint16_t		want;
	uint64_t		nid;

	driver_up();
	fuse_init();

	/* Make a nodeid to forget (CREATE interns it). */
	nid = do_create(1, "g", NULL);
	CHECK(nid != 0, "forget: a nodeid to forget");

	memset(&h, 0, sizeof(h));
	h.len = INH + (uint32_t)sizeof(fg);
	h.opcode = FUSE_FORGET;
	h.unique = uniq++;
	h.nodeid = nid;
	memcpy(gpa(REQ_BUF), &h, sizeof(h));
	memset(&fg, 0, sizeof(fg));
	fg.nlookup = 1000;
	memcpy(gpa(REQ_BUF + INH), &fg, sizeof(fg));

	/* One readable descriptor only: no reply buffer. */
	want = (uint16_t)(next_used[0] + 1);
	desc_set(Q0_DESC, 0, REQ_BUF, INH + (uint32_t)sizeof(fg), 0, 0);
	avail_push(0, 0);
	reg_write(R_QUEUE_NOTIFY, 0);
	CHECK(used_idx(0) == want && used_len(0, (uint16_t)(want - 1)) == 0 &&
	    !WEDGED,
	    "forget: consumed on the hiprio queue with a zero-length reply");
	next_used[0] = want;
}

static void
test_hostile(void)
{
	uint16_t	before;

	driver_up();
	fuse_init();

	/* A next index past the ring: the chain cannot be walked. */
	before = used_idx(1);
	vmm_halt = 0;
	desc_set(Q1_DESC, 0, REQ_BUF, INH, DESC_F_NEXT, QNUM + 5);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	CHECK(WEDGED && vmm_halt == VMM_HALT_HOSTILE && used_idx(1) == before,
	    "hostile: a next index past the ring halts the guest");

	/* A wedged device serves nothing until reset. */
	driver_up();
	fuse_init();
	before = used_idx(1);
	vmm_halt = 0;
	desc_set(Q1_DESC, 0, RAM_SIZE - 8, INH, 0, 0);	/* buffer past RAM */
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	CHECK(WEDGED && vmm_halt == VMM_HALT_HOSTILE && used_idx(1) == before,
	    "hostile: a buffer past the end of RAM halts the guest");
}

static void
test_stop(void)
{
	struct fuse_attr_out	*ao;
	uint32_t		 rlen, ul;

	driver_up();
	fuse_init();

	stopping = 1;
	rlen = mkfuse(FUSE_GETATTR, 1, NULL, 0);
	ul = submit(rlen, OUTH + (uint32_t)sizeof(struct fuse_attr_out));
	CHECK(ul == NOT_SERVED && !WEDGED && vmm_halt == 0,
	    "stop: a stopping VMM serves no chain and wedges nothing");
	stopping = 0;
	reg_write(R_QUEUE_NOTIFY, 1);
	ao = rep_body();
	CHECK(used_idx(1) == (uint16_t)(next_used[1] + 1) &&
	    rep_error() == 0 && S_ISDIR(ao->attr.mode),
	    "stop: the chain it left is served by the next notify");
	next_used[1]++;
}

/* Sub-word register accesses are dropped; config reads past the image are 0. */
static void
test_reg_widths(void)
{
	driver_up();
	CHECK(reg_read_len(R_MAGIC, 2) == 0 && reg_read_len(R_MAGIC, 1) == 0,
	    "widths: a register read that is not 32 bits reads zero");
	reg_write_len(R_STATUS, 0, 1);		/* would reset, if honoured */
	CHECK(reg_read(R_STATUS) == STATUS_LIVE,
	    "widths: a status write that is not 32 bits writes nowhere");
	CHECK(cfg_byte(VFS_CFG_TAG_LEN + 4) == 0 && cfg_byte(100) == 0,
	    "widths: a config read past the image reads zero");
}

/* A queue index the device does not have is a no-op notify. */
static void
test_badqueue(void)
{
	driver_up();
	fuse_init();
	reg_write(R_QUEUE_NOTIFY, 2);		/* only 0 and 1 exist */
	CHECK(used_idx(1) == next_used[1] && !WEDGED,
	    "queue: a notify for a queue that does not exist does nothing");
}

/*
 * A readable chain larger than the server will accept is dropped: the
 * chain is returned with a zero-length used element and no reply.  And a
 * reply buffer too small even for the header is the same — the server
 * cannot frame it, so the transport returns the chain empty.
 */
static void
test_oversize(void)
{
	uint16_t	want;

	driver_up();
	fuse_init();

	/*
	 * A valid GETATTR header, then a readable pad that carries the
	 * total just past VFS_BUF_MAX.  With the gather bound the chain is
	 * dropped (used 0); without it, the request would be served and a
	 * reply returned — so a zero-length used element is the guard, not
	 * an artifact of a malformed header.
	 */
	{
		struct fuse_in_header	bh;
		uint32_t		total = VFS_BUF_MAX + 8;

		memset(&bh, 0, sizeof(bh));
		bh.len = total;
		bh.opcode = FUSE_GETATTR;
		bh.unique = uniq++;
		bh.nodeid = 1;
		memcpy(gpa(REQ_BUF), &bh, sizeof(bh));
		want = (uint16_t)(next_used[1] + 1);
		desc_set(Q1_DESC, 0, REQ_BUF, INH, DESC_F_NEXT, 1);
		desc_set(Q1_DESC, 1, BIG_BUF, total - INH, DESC_F_NEXT, 2);
		desc_set(Q1_DESC, 2, REP_BUF, 256, DESC_F_WRITE, 0);
		avail_push(1, 0);
		reg_write(R_QUEUE_NOTIFY, 1);
		CHECK(used_idx(1) == want &&
		    used_len(1, (uint16_t)(want - 1)) == 0 && !WEDGED,
		    "oversize: an over-max request is dropped, not served");
		next_used[1] = want;
	}

	/* A GETATTR whose reply buffer cannot hold even the header. */
	want = (uint16_t)(next_used[1] + 1);
	(void)mkfuse(FUSE_GETATTR, 1, NULL, 0);
	desc_set(Q1_DESC, 0, REQ_BUF, INH, DESC_F_NEXT, 1);
	desc_set(Q1_DESC, 1, REP_BUF, 8, DESC_F_WRITE, 0);	/* < OUTH */
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	CHECK(used_idx(1) == want &&
	    used_len(1, (uint16_t)(want - 1)) == 0 && !WEDGED,
	    "oversize: a reply buffer too small for the header returns empty");
	next_used[1] = want;
}

/*
 * The reply scattered across two non-adjacent writable descriptors: the
 * clamp to each segment's length must place the tail in the second, not
 * spill it past the first.
 */
static void
test_scatter(void)
{
	struct fuse_attr_out	*ao;
	uint32_t		 rlen;
	uint16_t		 want;

	driver_up();
	fuse_init();

	rlen = mkfuse(FUSE_GETATTR, 1, NULL, 0);
	want = (uint16_t)(next_used[1] + 1);
	memset(gpa(REP_BUF), 0, 0x2000);
	desc_set(Q1_DESC, 0, REQ_BUF, rlen, DESC_F_NEXT, 1);
	/* header in the first seg; the attr in a second, non-adjacent seg. */
	desc_set(Q1_DESC, 1, REP_BUF, OUTH, DESC_F_WRITE | DESC_F_NEXT, 2);
	desc_set(Q1_DESC, 2, REP_BUF + 0x1000,
	    (uint32_t)sizeof(struct fuse_attr_out), DESC_F_WRITE, 0);
	avail_push(1, 0);
	reg_write(R_QUEUE_NOTIFY, 1);
	ao = (void *)gpa(REP_BUF + 0x1000);
	CHECK(used_idx(1) == want &&
	    ((struct fuse_out_header *)gpa(REP_BUF))->error == 0 &&
	    S_ISDIR(ao->attr.mode),
	    "scatter: the reply tail lands in the second descriptor, not spilled");
	next_used[1] = want;
}


/* Two vcpus at once: a GETATTR of the root, request queue 1's chain. */
static void
two_vcpus_post(void)
{
	avail_push(1, 0);
}

static void
two_vcpus_notify(void)
{
	reg_write(R_QUEUE_NOTIFY, 1);
}

static uint16_t
two_vcpus_used(void)
{
	return (used_idx(1));
}

#include "two_vcpus.h"

static void
test_two_vcpus(void)
{
	uint32_t	rlen;

	rlen = mkfuse(FUSE_GETATTR, 1, NULL, 0);
	desc_set(Q1_DESC, 0, REQ_BUF, rlen, DESC_F_NEXT, 1);
	desc_set(Q1_DESC, 1, REP_BUF, 256, DESC_F_WRITE, 0);
	CHECK(two_vcpus(),
	    "two vcpus at the device at once, every chain served");
	next_used[1] = used_idx(1);
}

int
main(void)
{
	char	tmpl[] = "/tmp/viofs-XXXXXX";
	char	*dir;
	long	pg = sysconf(_SC_PAGESIZE);
	uint8_t	*map;

	signal(SIGSEGV, fatal_handler);
	signal(SIGBUS, fatal_handler);
	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);

	map = mmap(NULL, RAM_SIZE + 2 * (size_t)pg, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		err(1, "mmap ram");
	if (mprotect(map + pg, RAM_SIZE, PROT_READ | PROT_WRITE) != 0)
		err(1, "mprotect ram");
	memset(&vm, 0, sizeof(vm));
	vm.ram = map + pg;
	vm.ram_size = RAM_SIZE;
	vm.vm_fd = -1;

	dir = mkdtemp(tmpl);
	if (dir == NULL)
		err(1, "mkdtemp");
	rootfd = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (rootfd < 0)
		err(1, "open root");

	fprintf(stderr, "--- test_virtio_fs ---\n");
	test_fd();
	CHECK(viofs_start(&vm, rootfd, 0) == 0, "start: the device takes the dir");
	test_probe();
	test_roundtrip();
	test_two_vcpus();
	test_framing();
	test_scatter();
	test_forget();
	test_reg_widths();
	test_badqueue();
	test_oversize();
	test_hostile();
	test_stop();
	viofs_stop();

	(void)unlinkat(AT_FDCWD, dir, AT_REMOVEDIR);
	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
