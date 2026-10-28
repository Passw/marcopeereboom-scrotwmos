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
 * virtio_gpu -- the VM's GPU device (doc/design-vm-gpu.md): one device
 * whatever path the monitor named (-G), offering only that path.
 *
 * The no-GPU path ("none", 2D).  The guest's kernel makes resources,
 * images in its own RAM described by a scatter list, sets one on the
 * scanout and flushes what changed.  The flush copies the flushed
 * rectangle, row by row, from guest RAM into the pixel window dom0
 * already reads.  Nothing else leaves the VMM: no resource has a host
 * copy, and no command reaches another process.  It offers VERSION_1
 * alone: no 3D, no EDID, no blobs, no capset.  Every 3D command is
 * refused, counted, and its first said once.
 *
 * The 3D paths ("nctx", native context, and "venus").  They offer VIRGL,
 * RESOURCE_BLOB and CONTEXT_INIT, no scanout, one capset -- DRM or VENUS,
 * the one vmm-gfx gave at setup and the only one a context may name --
 * and the host-visible region's registers.  The VMM checks every command
 * it can and sends the rest to vmm-gfx on a SOCK_SEQPACKET socket (-R),
 * as the messages of vgpu_wire.h: ids only it made live, a context named
 * by its own handle and never the guest's id, host blobs only (vmm-gfx
 * never gets guest RAM, decision 5), and SUBMIT_3D's bytes from its own
 * copy.  It never sends a descriptor: the socket is written with write(2)
 * alone.  A fenced command is held until vmm-gfx signals its fence;
 * CTX_CREATE and BLOB_CREATE until vmm-gfx replies, and a context or blob
 * vmm-gfx refused is forgotten.  A guest that accepts a feature not
 * offered never gets FEATURES_OK.
 *
 * Mapped host blobs (doc/design-vmm-gfx.md, "MAP_BLOB").  RESOURCE_MAP_BLOB
 * of a range no other mapping of the guest's overlaps sends MAP and holds
 * the chain; vmm-gfx answers MAP_REPLY with one descriptor, the only one
 * that ever crosses the socket, and only that way: -R is the one socket
 * of the VMM that takes descriptors.  After setup the io thread reads it
 * with recvmsg alone, room for one descriptor; the setup's CAPSET is
 * read with read(2), which drops any descriptor.
 * The descriptor must be a dma-buf, or a memfd sealed against shrinking
 * and growing, at least the blob's size; it is mapped MAP_FIXED_NOREPLACE
 * into the host-visible region's address space, which is kept free for
 * it between two PROT_NONE guard pages, made a memslot, and closed.  The
 * VMM never touches the mapped memory: the guest does, through KVM.
 * UNMAP_BLOB, the blob's RESOURCE_UNREF, a reset and the device's stop
 * delete the memslot and unmap it; the device's end does not (gfx_end).
 *
 * A vmm-gfx that fails at setup -- hangs up, gives no CAPSET in time, or
 * one the VMM refuses -- costs the guest its GPU, not its boot (decision
 * 11): the device serves the no-GPU path instead, and -R and -E are
 * closed before the guest runs.  -E is the end pipe's write end, which
 * the device closes as it ends, so the monitor learns of it.
 *
 * Served as the disk is: on the vcpu that wrote QueueNotify, under the
 * device's mutex.  The ring is the guest's and hostile: each chain's
 * command is copied out once into this file's own buffer, and only the
 * copy is checked and used.  The no-GPU path answers in ring order
 * (vq_used); a 3D path takes each chain (vq_take) and answers it with
 * vq_put, at once, or when a held chain's fence or reply comes.  A
 * descriptor outside guest RAM, or a scatter entry outside it, is a lie:
 * the guest halts (vq_wedge).  A command that breaks a bound is the
 * guest's error: it is answered with an error and changes nothing.
 *
 * On the 3D paths an io thread, made before the filter as the console's
 * is, owns the socket's reading: it reads REPLY and FENCE_SIGNALED,
 * answers the chains they free, sends what a full socket left in the
 * send buffer and then takes the chains a full buffer left on the ring,
 * and ends the device when a chain is held 10 seconds.  No vcpu waits on
 * vmm-gfx.  A vmm-gfx that breaks the protocol, hangs up or stops
 * answering ends the device, not the VM (decision 7): NEEDS_RESET, every
 * held chain answered ERR_UNSPEC, the socket closed, one line said.  The
 * guest's kernel never resets the device, so an ended device still takes
 * every chain and answers it ERR_UNSPEC at once, its fence echoed: no
 * guest thread waits for ever on a ring nobody reads.
 */

#define _GNU_SOURCE	/* pipe2(2), F_GET_SEALS, MAP_FIXED_NOREPLACE */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"
#include "vmm/pci.h"		/* VGPU_N_SLOT */
#include "vmm/vgpu_wire.h"
#include "vmm/vgpu_trunk.h"	/* vgt_ops */
#include "lib/libsession/net_switch.h"	/* net_sock_ok */

#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VGPU_VENDOR	0x006d7773	/* "swm" */
#define VGPU_NQUEUES	2		/* control 0, cursor 1 */
/*
 * A chain's descriptors at most: the ring.  ATTACH_BACKING's 16384
 * entries are 256 KiB, and a 1 MiB SUBMIT_3D 256 pages, one descriptor a
 * page when the guest's kernel vmallocs them.
 */
#define VGPU_NSEGS	VGPU_QUEUE_MAX
#define VF_WORDS	2

/* The paths. */
#define VGPU_PATH_NONE	0
#define VGPU_PATH_NCTX	1
#define VGPU_PATH_VENUS	2

/* Bounds (doc/design-vm-gpu.md, "Bounds"). */
#define VGPU_RES_MAX		64		/* 2D resources a VM */
#define VGPU_DIM_MAX		8192
#define VGPU_RES_BYTES_MAX	(64ULL << 20)
#define VGPU_ENT_RES_MAX	16384		/* scatter entries a resource */
#define VGPU_ENT_VM_MAX		65536		/* scatter entries a VM */
#define VGPU_CTX_MAX		VGW_CTX_MAX	/* contexts a VM */
#define VGPU_RINGS		VGW_RINGS	/* rings a context */
#define VGPU_BLOB_MAX		VGW_BLOBS_MAX	/* 3D resources a VM */
#define VGPU_BLOB_HASH		(2 * VGPU_BLOB_MAX)
#define VGPU_BLOB_PAGE		4096ULL
#ifndef VGPU_HOLD_MS
#define VGPU_HOLD_MS		10000		/* a held chain, at most */
#endif
#define VGPU_SETUP_MS		5000		/* vmm-gfx's CAPSET, at most */
/* The largest command: SUBMIT_3D's 1 MiB, past ATTACH_BACKING's entries. */
#define VGPU_CMD_MAX	(sizeof(struct vgpu_cmd_submit) + VGW_SUBMIT_MAX)
/* The longest response: GET_CAPSET's, the header and the capset. */
#define VGPU_RESP_MAX		(sizeof(struct vgpu_ctrl_hdr) + VGW_CAPSET_MAX)
/*
 * One chain's messages at most: SUBMIT_3D's largest, in pieces, and its
 * FENCE.  A chain is taken only when this much of the send buffer is
 * free.
 */
#define VGPU_CHAIN_SEND		(VGW_SUBMIT_MAX / VGW_PIECE_MAX *	\
				 sizeof(struct vgw_submit) + VGW_SUBMIT_MAX + \
				 sizeof(struct vgw_fence))
/* The send buffer: two of them, 2 MiB of SUBMIT_3D and their headers. */
#define VGPU_SEND_MAX		(2 * VGPU_CHAIN_SEND)
/*
 * Venus's use_guest_vram (Mesa's venus_hw.h, struct
 * virgl_renderer_capset_venus), a uint32_t: the guest would make its
 * blobs in a heap of its own memory for vmm-gfx to reach.  The guest's
 * kernel copies a capset shorter than the struct into Mesa's zeroed one,
 * so any byte of the field the capset holds turns it on.
 */
#define VENUS_USE_GUEST_VRAM	156
#define VENUS_USE_GUEST_VRAM_END (VENUS_USE_GUEST_VRAM + sizeof(uint32_t))

_Static_assert(VGPU_CMD_MAX >= sizeof(struct vgpu_resource_attach_backing) +
    sizeof(struct vgpu_mem_entry) * VGPU_ENT_RES_MAX,
    "the command buffer cannot hold an attach of every entry");
_Static_assert(VGPU_QUEUE_MAX <= VQ_TAKE_MAX,
    "the control queue is larger than vq_take holds");
_Static_assert(VQ_TAKE_MAX == VGW_HOLD_MAX,
    "vmm-gfx bounds its tombstones by the chains the VMM holds");
_Static_assert((VGPU_BLOB_HASH & (VGPU_BLOB_HASH - 1)) == 0,
    "the blob hash is not a power of two");

/* The scanout's mode as GET_DISPLAY_INFO tells it; the guest sets its own. */
#define VGPU_DISPLAY_W	1920
#define VGPU_DISPLAY_H	1080

struct vgpu_ent {
	uint64_t	addr;
	uint32_t	len;
};

struct vgpu_res {
	uint32_t	 id;		/* 0: free slot */
	uint32_t	 format;
	uint32_t	 width, height;
	struct vgpu_ent	*ent;		/* NULL: no backing */
	uint32_t	 nent;
	uint64_t	 bytes;		/* the entries' sum */
};

/* A timeline's fence ids: the last accepted, sent in a FENCE, signaled. */
struct vgpu_tl {
	uint64_t	accepted;
	uint64_t	sent;
	uint64_t	signaled;
};

/*
 * A context: live, or dying -- destroyed, or refused by vmm-gfx -- while
 * a chain is still held on one of its rings, whose fence vmm-gfx still
 * signals.  The guest's kernel frees an id as it destroys the context
 * and gives it to the next file opened, so a dying context and a live one
 * may share an id.  The wire names a context by its handle instead, the
 * VMM's: its slot and a generation, never 0, never two at once.
 */
#define VGPU_CTX_FREE	0
#define VGPU_CTX_LIVE	1
#define VGPU_CTX_DYING	2

struct vgpu_ctx {
	uint32_t	id;		/* the guest's */
	uint32_t	handle;		/* the wire's */
	int		state;
	uint64_t	born;		/* its device's count of things made */
	struct vgpu_tl	ring[VGPU_RINGS];
};

/* A host blob: the memory is vmm-gfx's; the VMM keeps its id. */
struct vgpu_blob {
	uint32_t	id;
	uint32_t	flags;
	uint64_t	size;
	uint64_t	born;		/* its device's count of things made */
	uint64_t	cborn;		/* its context's born */
	uint64_t	att[VGPU_CTX_MAX / 64];	/* a bit a context slot */
	uint32_t	map;		/* its mapping's index + 1; 0 none */
	int		made;		/* vmm-gfx's REPLY to its BLOB_CREATE
					 * came OK: vmm-gfx has it */
};

/*
 * A mapping of a blob into the host-visible region: waiting for its
 * MAP_REPLY, or live, mapped at the region's base plus off and a memslot
 * of its own.  Its range is the guest's from the MAP on, so no other MAP
 * overlaps one that waits.  res 0: the guest unref'd the blob while its
 * MAP_REPLY was still coming.
 */
#define VGPU_MAP_FREE	0
#define VGPU_MAP_WAIT	1
#define VGPU_MAP_LIVE	2

struct vgpu_map {
	int		state;
	uint32_t	res;
	uint64_t	off;
	uint64_t	size;
	uint32_t	cache;		/* live: its MAP_REPLY's cache type */
};

/*
 * A held chain, by its head: its response is in the guest's buffers but
 * its header, and MAP_BLOB's map info after it, whose pieces are kept,
 * to be written at the answer.
 */
#define VGPU_HOLD_KEEP	sizeof(struct vgpu_resp_map_info)
struct vgpu_piece {
	uint8_t		*p;
	uint32_t	 len;
};

struct vgpu_hold {
	int			 on;
	uint32_t		 type;	/* the response's */
	uint32_t		 rlen;
	uint32_t		 flags;	/* the fence flag echoed, or 0 */
	uint64_t		 fence;
	struct vgpu_tl		*tl;	/* NULL: not fenced */
	int			 slot;	/* tl's context; -1 the device's */
	uint64_t		 wait;	/* the REPLY's sequence; 0 none */
	uint32_t		 made;	/* the command the REPLY is for; 0 */
	uint32_t		 obj;	/* a handle, a blob id, a map's index */
	uint32_t		 info;	/* MAP_BLOB's map info */
	uint64_t		 since;	/* taken, ms */
	uint32_t		 npc;
	struct vgpu_piece	 pc[VGPU_HOLD_KEEP];
};

struct vgpu_dev {
	pthread_mutex_t	 mtx;
	int		 n;		/* the instance: 0 a client's */
	int		 slot;		/* a gfx VM slot's: no scanout, no 2D */
	struct vm	*vm;
	uint64_t	 made;		/* contexts and blobs made, ever: born */
	int		 enabled;
	int		 path;		/* VGPU_PATH_* */
	uint32_t	 status;
	uint32_t	 dev_feat_sel;
	uint32_t	 drv_feat_sel;
	uint32_t	 drv_feat[VF_WORDS];
	uint32_t	 queue_sel;
	uint32_t	 shm_sel;
	uint32_t	 isr;
	struct vq	 q[VGPU_NQUEUES];

	struct vgpu_res	 res[VGPU_RES_MAX];
	uint32_t	 nent;		/* scatter entries held, a VM */
	uint32_t	 scanout;	/* its resource id; 0: off */
	struct vgpu_rect sr;		/* the scanout's rectangle */

	uint32_t	 said;		/* VGPU_SAID_*: refusals said once */
	uint64_t	 refused;

	/* The 3D paths: vmm-gfx, and what the VMM keeps of the guest's. */
	int		 fd;		/* -R; -1 none, or closed */
	int		 efd;		/* -E, the end pipe; -1 none, closed */
	int		 vm_fd;		/* the memslots' */
	int		 wake[2];	/* vcpu -> io thread: look again */
	pthread_t	 thread;
	int		 io;		/* the io thread runs */
	int		 stop;
	int		 dead;		/* the device ended (decision 7) */
	uint64_t	 seq;		/* the last message's */
	uint32_t	 cap_id;
	uint32_t	 cap_ver;
	uint32_t	 cap_size;
	uint8_t		 cap[VGW_CAPSET_MAX];
	struct vgpu_tl	 dtl;		/* the device's one timeline */
	struct vgpu_ctx	 ctx[VGPU_CTX_MAX];
	uint32_t	 ctx_gen;	/* the last handle's generation */
	struct vgpu_hold hold[VQ_TAKE_MAX];
	uint32_t	 nhold;
	uint32_t	 nblob;
	struct vgpu_blob blob[VGPU_BLOB_MAX];
	uint32_t	 bidx[VGPU_BLOB_HASH];	/* blob index + 1; 0 empty */
	uint8_t		*hv;		/* the region's address space; NULL */
	struct vgpu_map	 map[VGPU_MAPS_MAX];
	size_t		 shead, stail;	/* the send buffer's unsent bytes */
	uint8_t		 sbuf[VGPU_SEND_MAX];

	struct vq_seg	 segs[VGPU_NSEGS];
	/* The command, copied out of the guest's chain. */
	uint8_t		 cmd[VGPU_CMD_MAX] __attribute__((aligned(8)));
};

/*
 * The instances, zeroed, so in .bss: an initializer would put their 32
 * MB into the binary.  Their numbers and descriptors are set at the
 * first start or stop (vgs_init), on the main thread; until then none is
 * enabled, so no MMIO exit reaches one.
 */
static struct vgpu_dev	vgs[VGPU_DEVS];
static int		vgs_set;

#define VG_IRQ(vg)	VGPU_N_IRQ((vg)->n)
#define VG_HV(vg)	VGPU_N_HV((vg)->n)
#define VG_SLOT(vg, i)	(VGPU_N_SLOT((vg)->n) + (i))

#define VGPU_SAID_3D		0x01
#define VGPU_SAID_CMD		0x02
#define VGPU_SAID_FEAT		0x04
#define VGPU_SAID_2D		0x08
#define VGPU_SAID_CAPSET	0x10
#define VGPU_SAID_BLOBMEM	0x20
#define VGPU_SAID_FENCE		0x40
#define VGPU_SAID_CTXCAP	0x100
#define VGPU_SAID_FENCECTX	0x200

/* A refusal: counted; the first of each kind said, one line. */
static void
refuse(struct vgpu_dev *vg, uint32_t kind, const char *what)
{
	vg->refused++;
	if (vg->said & kind)
		return;
	vg->said |= kind;
	warnx("vgpu: refused %s", what);
}

static void
raise_irq(struct vgpu_dev *vg, struct vm *vm)
{
	vg->isr |= INT_VRING;
	vq_irq(vm, VG_IRQ(vg), 1);
}

static void
wedge(struct vgpu_dev *vg, struct vm *vm, const char *what)
{
	vq_wedge(vm, &vg->status, "virtio-gpu", what);
}

/* Tell the io thread to recompute what it waits for. */
static void
io_wake(struct vgpu_dev *vg)
{
	uint8_t	b = 0;

	if (vg->wake[1] != -1)
		(void)write(vg->wake[1], &b, sizeof(b));
}

static uint64_t
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/* The features a path offers, the low word; VERSION_1 is the high. */
static uint32_t
feat_lo(struct vgpu_dev *vg)
{
	if (vg->path == VGPU_PATH_NONE)
		return (0);
	return (VGPU_F_VIRGL | VGPU_F_RESOURCE_BLOB | VGPU_F_CONTEXT_INIT);
}

static struct vgpu_res *
res_find(struct vgpu_dev *vg, uint32_t id)
{
	size_t	i;

	if (id == 0)
		return (NULL);
	for (i = 0; i < VGPU_RES_MAX; i++)
		if (vg->res[i].id == id)
			return (&vg->res[i]);
	return (NULL);
}

static void
res_detach(struct vgpu_dev *vg, struct vgpu_res *r)
{
	vg->nent -= r->nent;
	free(r->ent);
	r->ent = NULL;
	r->nent = 0;
	r->bytes = 0;
}

static void
res_free(struct vgpu_dev *vg, struct vgpu_res *r)
{
	if (vg->scanout == r->id)
		vg->scanout = 0;
	res_detach(vg, r);
	memset(r, 0, sizeof(*r));
}

/* A live context's slot by the guest's id; -1 none. */
static int
ctx_find(struct vgpu_dev *vg, uint32_t id)
{
	int	i;

	if (id == 0)
		return (-1);
	for (i = 0; i < VGPU_CTX_MAX; i++)
		if (vg->ctx[i].id == id && vg->ctx[i].state == VGPU_CTX_LIVE)
			return (i);
	return (-1);
}

/* A context's slot, live or dying, by its handle; -1 none. */
static int
ctx_of_handle(struct vgpu_dev *vg, uint32_t handle)
{
	int	s = (int)(handle % VGPU_CTX_MAX);

	if (handle == 0 || vg->ctx[s].state == VGPU_CTX_FREE ||
	    vg->ctx[s].handle != handle)
		return (-1);
	return (s);
}

/* A live context dies: its attachments go; its slot when ctx_reap says. */
static void
ctx_kill(struct vgpu_dev *vg, int slot)
{
	uint32_t	i;

	for (i = 0; i < vg->nblob; i++)
		vg->blob[i].att[slot / 64] &= ~(1ULL << (slot % 64));
	vg->ctx[slot].state = VGPU_CTX_DYING;
}

/* A dying context goes once no chain is held on its rings. */
static void
ctx_reap(struct vgpu_dev *vg, int slot)
{
	int	i;

	if (slot < 0 || vg->ctx[slot].state != VGPU_CTX_DYING)
		return;
	for (i = 0; i < VQ_TAKE_MAX; i++)
		if (vg->hold[i].on && vg->hold[i].slot == slot)
			return;
	memset(&vg->ctx[slot], 0, sizeof(vg->ctx[slot]));
}

/*
 * The blobs: a dense table and an open-addressed index over it by id,
 * linear probing; 65536 of them is too many to walk on every command.
 */
static uint32_t
blob_hash(uint32_t id)
{
	return (vgw_bidx_home(id, VGPU_BLOB_HASH - 1));
}

/* id's blob, and its slot in the index in *at; NULL none. */
static struct vgpu_blob *
blob_find(struct vgpu_dev *vg, uint32_t id, uint32_t *at)
{
	uint32_t	i, b;

	if (id == 0 || vg->path == VGPU_PATH_NONE)
		return (NULL);
	for (i = blob_hash(id); (b = vg->bidx[i]) != 0;
	    i = (i + 1) & (VGPU_BLOB_HASH - 1))
		if (vg->blob[b - 1].id == id) {
			if (at != NULL)
				*at = i;
			return (&vg->blob[b - 1]);
		}
	return (NULL);
}

/* A new blob of id, not live, in a table not full. */
static struct vgpu_blob *
blob_add(struct vgpu_dev *vg, uint32_t id)
{
	struct vgpu_blob	*b = &vg->blob[vg->nblob];
	uint32_t		 i;

	for (i = blob_hash(id); vg->bidx[i] != 0;
	    i = (i + 1) & (VGPU_BLOB_HASH - 1))
		;
	vg->bidx[i] = ++vg->nblob;
	memset(b, 0, sizeof(*b));
	b->id = id;
	return (b);
}

/*
 * The blob at index slot at goes: the last blob moves into its place in
 * the table, and the index closes the gap behind it (no tombstones).
 */
static void
blob_del(struct vgpu_dev *vg, uint32_t at)
{
	uint32_t	k = vg->bidx[at] - 1, i, j, h, last;

	for (i = at, j = at;;) {
		j = (j + 1) & (VGPU_BLOB_HASH - 1);
		if (vg->bidx[j] == 0)
			break;
		h = blob_hash(vg->blob[vg->bidx[j] - 1].id);
		if (vgw_bidx_fills(i, j, h)) {
			vg->bidx[i] = vg->bidx[j];
			i = j;
		}
	}
	vg->bidx[i] = 0;
	last = --vg->nblob;
	if (k != last) {
		vg->blob[k] = vg->blob[last];
		(void)blob_find(vg, vg->blob[k].id, &i);
		vg->bidx[i] = k + 1;
	}
}

/*
 * Mapping i goes: a live one's memslot deleted first, so the guest no
 * longer reaches it, then its range unmapped and free address space
 * again; its blob unmapped.  A memslot KVM will not delete is said: the
 * range is unmapped all the same, and a guest access to it then fails
 * KVM_RUN (Risk 5).
 */
static void
map_drop(struct vgpu_dev *vg, uint32_t i)
{
	struct kvm_userspace_memory_region	 r;
	struct vgpu_map				*m = &vg->map[i];
	struct vgpu_blob			*b;

	if (m->state == VGPU_MAP_LIVE) {
		memset(&r, 0, sizeof(r));
		r.slot = VG_SLOT(vg, i);
		r.guest_phys_addr = VG_HV(vg) + m->off;
		r.userspace_addr = (uintptr_t)(vg->hv + m->off);
		if (ioctl(vg->vm_fd, KVM_SET_USER_MEMORY_REGION, &r) != 0)
			warn("vgpu: memslot %u not deleted",
			    VG_SLOT(vg, i));
		(void)munmap(vg->hv + m->off, m->size);
	}
	if (m->res != 0 && (b = blob_find(vg, m->res, NULL)) != NULL)
		b->map = 0;
	memset(m, 0, sizeof(*m));
}

/*
 * A blob that goes leaves its mapping: a live one is dropped, one whose
 * MAP_REPLY is still coming is left no blob, and maps nothing.
 */
static void
blob_unmap(struct vgpu_dev *vg, struct vgpu_blob *b)
{
	if (b->map == 0)
		return;
	if (vg->map[b->map - 1].state == VGPU_MAP_LIVE)
		map_drop(vg, b->map - 1);
	else
		vg->map[b->map - 1].res = 0;
	b->map = 0;
}

/* Every mapping goes: a reset, the device's stop. */
static void
maps_drop(struct vgpu_dev *vg)
{
	uint32_t	i;

	for (i = 0; i < VGPU_MAPS_MAX; i++)
		if (vg->map[i].state != VGPU_MAP_FREE)
			map_drop(vg, i);
}

/*
 * Device reset: every resource and the scanout go with what the driver
 * negotiated.  On a 3D path, contexts and blobs vmm-gfx holds would
 * outlive the guest's memory of them, and the next driver's ids would
 * meet them there: a reset with any of them live ends the device.  Every
 * mapping goes with them.  An ended device's NEEDS_RESET is not in
 * vg->status, which keeps only the ring's lie (vq_wedge): mmio_read adds
 * it, and it outlives a reset.
 */
static void
vgpu_reset(struct vgpu_dev *vg)
{
	size_t	i;

	for (i = 0; i < VGPU_RES_MAX; i++)
		if (vg->res[i].id != 0)
			res_free(vg, &vg->res[i]);
	if (vg->path != VGPU_PATH_NONE) {
		for (i = 0; i < VGPU_CTX_MAX && vg->ctx[i].state ==
		    VGPU_CTX_FREE; i++)
			;
		if ((i < VGPU_CTX_MAX || vg->nblob != 0 || vg->nhold != 0) &&
		    !vg->dead) {
			warnx("vgpu: reset with GPU state live; "
			    "the device ends");
			vg->dead = 1;
			io_wake(vg);
		}
		maps_drop(vg);
		memset(vg->hold, 0, sizeof(vg->hold));
		vg->nhold = 0;
		memset(&vg->dtl, 0, sizeof(vg->dtl));
	}
	memset(vg->q, 0, sizeof(vg->q));
	memset(vg->drv_feat, 0, sizeof(vg->drv_feat));
	vg->scanout = 0;
	vg->status = 0;
	vg->isr = 0;
	vg->dev_feat_sel = 0;
	vg->drv_feat_sel = 0;
	vg->queue_sel = 0;
	vg->shm_sel = 0;
}

/* A rectangle not empty and inside w x h, in 64 bits. */
static int
rect_in(const struct vgpu_rect *r, uint32_t w, uint32_t h)
{
	return (r->width != 0 && r->height != 0 &&
	    (uint64_t)r->x + r->width <= w && (uint64_t)r->y + r->height <= h);
}

/*
 * len bytes from offset off of r's backing into dst, entry by entry,
 * never past an entry's end.  0, or -1 past the backing (the caller
 * checked it is not).
 */
static int
res_read(struct vm *vm, const struct vgpu_res *r, uint64_t off, uint8_t *dst,
    uint64_t len)
{
	const uint8_t	*p;
	uint64_t	 n;
	uint32_t	 i;

	for (i = 0; i < r->nent && len > 0; i++) {
		if (off >= r->ent[i].len) {
			off -= r->ent[i].len;
			continue;
		}
		n = r->ent[i].len - off;
		if (n > len)
			n = len;
		if ((p = vm_gpa(vm, r->ent[i].addr + off, n)) == NULL)
			return (-1);
		memcpy(dst, p, (size_t)n);
		dst += n;
		len -= n;
		off = 0;
	}
	return (len == 0 ? 0 : -1);
}

/* GET_DISPLAY_INFO: one scanout, enabled. */
static uint32_t
cmd_display_info(uint8_t *resp, uint32_t *rlen)
{
	struct vgpu_resp_display_info	d;

	memset(&d, 0, sizeof(d));
	d.pmodes[0].r.width = VGPU_DISPLAY_W;
	d.pmodes[0].r.height = VGPU_DISPLAY_H;
	d.pmodes[0].enabled = 1;
	memcpy(resp, &d, sizeof(d));
	*rlen = sizeof(d);
	return (VGPU_RESP_OK_DISPLAY_INFO);
}

static uint32_t
cmd_create_2d(struct vgpu_dev *vg, const uint8_t *c)
{
	struct vgpu_resource_create_2d	a0, *a = &a0;
	struct vgpu_res			*r = NULL;
	size_t				 i;

	memcpy(&a0, c, sizeof(a0));
	if (a->resource_id == 0 || res_find(vg, a->resource_id) != NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if ((a->format != VGPU_FORMAT_B8G8R8X8 &&
	    a->format != VGPU_FORMAT_B8G8R8A8) || a->width == 0 ||
	    a->height == 0 || a->width > VGPU_DIM_MAX ||
	    a->height > VGPU_DIM_MAX ||
	    (uint64_t)a->width * 4 * a->height > VGPU_RES_BYTES_MAX)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	for (i = 0; i < VGPU_RES_MAX && r == NULL; i++)
		if (vg->res[i].id == 0)
			r = &vg->res[i];
	if (r == NULL)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	r->id = a->resource_id;
	r->format = a->format;
	r->width = a->width;
	r->height = a->height;
	return (VGPU_RESP_OK_NODATA);
}

static uint32_t
cmd_unref(struct vgpu_dev *vg, const uint8_t *c)
{
	struct vgpu_resource_unref	a0, *a = &a0;
	struct vgpu_res			*r;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(vg, a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	res_free(vg, r);
	return (VGPU_RESP_OK_NODATA);
}

/*
 * ATTACH_BACKING: the entries, copied once with the command, kept in
 * this file's own table.  Each inside guest RAM, or the guest lied.
 */
static uint32_t
cmd_attach(struct vgpu_dev *vg, struct vm *vm, const uint8_t *c, uint32_t clen,
    int *hostile)
{
	struct vgpu_resource_attach_backing	a0, *a = &a0;
	struct vgpu_mem_entry			e;
	struct vgpu_res				*r;
	struct vgpu_ent				*t;
	uint64_t				 sum = 0, bytes;
	uint32_t				 i;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(vg, a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	/* At most an entry a page of the image, and 16384. */
	bytes = (uint64_t)r->width * 4 * r->height;
	if (r->ent != NULL || a->nr_entries == 0 ||
	    a->nr_entries > VGPU_ENT_RES_MAX ||
	    a->nr_entries > (bytes + 4095) / 4096 ||
	    clen != sizeof(*a) + (uint64_t)a->nr_entries * sizeof(e))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg->nent + a->nr_entries > VGPU_ENT_VM_MAX)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	for (i = 0; i < a->nr_entries; i++) {
		memcpy(&e, c + sizeof(*a) + (size_t)i * sizeof(e), sizeof(e));
		if (e.length == 0)
			return (VGPU_RESP_ERR_INVALID_PARAMETER);
		/* Outside guest RAM: the guest lied (decision 6). */
		if (vm_gpa(vm, e.addr, e.length) == NULL) {
			*hostile = 1;
			return (VGPU_RESP_ERR_INVALID_PARAMETER);
		}
		sum += e.length;
	}
	if (sum < bytes)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if ((t = calloc(a->nr_entries, sizeof(*t))) == NULL)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	for (i = 0; i < a->nr_entries; i++) {
		memcpy(&e, c + sizeof(*a) + (size_t)i * sizeof(e), sizeof(e));
		t[i].addr = e.addr;
		t[i].len = e.length;
	}
	r->ent = t;
	r->nent = a->nr_entries;
	r->bytes = sum;
	vg->nent += a->nr_entries;
	return (VGPU_RESP_OK_NODATA);
}

static uint32_t
cmd_detach(struct vgpu_dev *vg, const uint8_t *c)
{
	struct vgpu_resource_detach_backing	a0, *a = &a0;
	struct vgpu_res				*r;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(vg, a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (r->ent == NULL)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg->scanout == r->id)
		vg->scanout = 0;
	res_detach(vg, r);
	return (VGPU_RESP_OK_NODATA);
}

/* TRANSFER_TO_HOST_2D: checked; the copy is the flush's. */
static uint32_t
cmd_transfer(struct vgpu_dev *vg, const uint8_t *c)
{
	struct vgpu_transfer_to_host_2d	a0, *a = &a0;
	struct vgpu_res			*r;
	uint64_t			 stride, need;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(vg, a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (r->ent == NULL || !rect_in(&a->r, r->width, r->height))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	stride = (uint64_t)r->width * 4;
	need = (uint64_t)(a->r.height - 1) * stride + (uint64_t)a->r.width * 4;
	/* Neither sum wraps: offset first, then what is left of it. */
	if (a->offset > r->bytes || need > r->bytes - a->offset)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	return (VGPU_RESP_OK_NODATA);
}

static uint32_t
cmd_set_scanout(struct vgpu_dev *vg, struct vm *vm, const uint8_t *c)
{
	struct vgpu_set_scanout	 a0, *a = &a0;
	struct vgpu_res		*r;

	memcpy(&a0, c, sizeof(a0));
	if (a->scanout_id != 0)
		return (VGPU_RESP_ERR_INVALID_SCANOUT_ID);
	if (a->resource_id == 0) {
		vg->scanout = 0;
		return (VGPU_RESP_OK_NODATA);
	}
	if ((r = res_find(vg, a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (r->ent == NULL || !rect_in(&a->r, r->width, r->height) ||
	    (uint64_t)r->width * 4 * r->height > vm->fb_size)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	vg->scanout = r->id;
	vg->sr = a->r;
	return (VGPU_RESP_OK_NODATA);
}

/*
 * RESOURCE_FLUSH: of the resource on the scanout, the rectangle copied
 * row by row from guest RAM into the window, at y * stride + x * 4,
 * stride the resource's width * 4.  Another resource's flush copies
 * nothing.
 */
static uint32_t
cmd_flush(struct vgpu_dev *vg, struct vm *vm, const uint8_t *c, int *hostile)
{
	struct vgpu_resource_flush	a0, *a = &a0;
	struct vgpu_res			*r;
	uint64_t			 stride, off, y;

	memcpy(&a0, c, sizeof(a0));
	if ((r = res_find(vg, a->resource_id)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (!rect_in(&a->r, r->width, r->height))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg->scanout != r->id || r->ent == NULL)
		return (VGPU_RESP_OK_NODATA);
	stride = (uint64_t)r->width * 4;
	for (y = a->r.y; y < (uint64_t)a->r.y + a->r.height; y++) {
		off = y * stride + (uint64_t)a->r.x * 4;
		/* set_scanout bounded the whole resource to the window. */
		if (res_read(vm, r, off, vm->fb + off,
		    (uint64_t)a->r.width * 4) != 0) {
			*hostile = 1;
			return (VGPU_RESP_ERR_UNSPEC);
		}
	}
	return (VGPU_RESP_OK_NODATA);
}

/*
 * The bytes a command of type t is on this path, exactly, or at least
 * for those an entry or a stream follows; 0: not one this path takes.
 */
static uint32_t
cmd_size(struct vgpu_dev *vg, uint32_t t)
{
	if (vg->path != VGPU_PATH_NONE) {
		switch (t) {
		case VGPU_CMD_GET_CAPSET_INFO:
			return (sizeof(struct vgpu_get_capset_info));
		case VGPU_CMD_GET_CAPSET:
			return (sizeof(struct vgpu_get_capset));
		case VGPU_CMD_CTX_CREATE:
			return (sizeof(struct vgpu_ctx_create));
		case VGPU_CMD_CTX_DESTROY:
			return (sizeof(struct vgpu_ctrl_hdr));
		case VGPU_CMD_CTX_ATTACH_RESOURCE:
		case VGPU_CMD_CTX_DETACH_RESOURCE:
			return (sizeof(struct vgpu_ctx_resource));
		case VGPU_CMD_RESOURCE_CREATE_BLOB:
			return (sizeof(struct vgpu_resource_create_blob));
		case VGPU_CMD_SUBMIT_3D:
			return (sizeof(struct vgpu_cmd_submit));
		case VGPU_CMD_RESOURCE_UNREF:
			return (sizeof(struct vgpu_resource_unref));
		case VGPU_CMD_RESOURCE_MAP_BLOB:
			return (sizeof(struct vgpu_resource_map_blob));
		case VGPU_CMD_RESOURCE_UNMAP_BLOB:
			return (sizeof(struct vgpu_resource_unmap_blob));
		default:
			return (0);
		}
	}
	switch (t) {
	case VGPU_CMD_GET_DISPLAY_INFO:
		return (sizeof(struct vgpu_ctrl_hdr));
	case VGPU_CMD_RESOURCE_CREATE_2D:
		return (sizeof(struct vgpu_resource_create_2d));
	case VGPU_CMD_RESOURCE_UNREF:
		return (sizeof(struct vgpu_resource_unref));
	case VGPU_CMD_SET_SCANOUT:
		return (sizeof(struct vgpu_set_scanout));
	case VGPU_CMD_RESOURCE_FLUSH:
		return (sizeof(struct vgpu_resource_flush));
	case VGPU_CMD_TRANSFER_TO_HOST_2D:
		return (sizeof(struct vgpu_transfer_to_host_2d));
	case VGPU_CMD_RESOURCE_ATTACH_BACKING:
		return (sizeof(struct vgpu_resource_attach_backing));
	case VGPU_CMD_RESOURCE_DETACH_BACKING:
		return (sizeof(struct vgpu_resource_detach_backing));
	default:
		return (0);
	}
}

/*
 * One control command, already copied into vg->cmd (clen bytes): the
 * response type and its length into resp.  *hostile set when the guest
 * named memory not its own.
 */
static uint32_t
cmd_run(struct vgpu_dev *vg, struct vm *vm, uint32_t clen, uint8_t *resp,
    uint32_t *rlen, int *hostile)
{
	struct vgpu_ctrl_hdr	h0, *h = &h0;
	uint32_t		need;

	*rlen = sizeof(struct vgpu_ctrl_hdr);
	if (clen < sizeof(*h))
		return (VGPU_RESP_ERR_UNSPEC);
	memcpy(&h0, vg->cmd, sizeof(h0));
	if (h->type >= VGPU_CMD_CTX_CREATE &&
	    h->type < VGPU_CMD_UPDATE_CURSOR) {
		refuse(vg, VGPU_SAID_3D, "a 3D command on the no-GPU path");
		return (VGPU_RESP_ERR_UNSPEC);
	}
	if ((need = cmd_size(vg, h->type)) == 0) {
		refuse(vg, VGPU_SAID_CMD, "a command this path does not take");
		return (VGPU_RESP_ERR_UNSPEC);
	}
	/* Exactly the command; ATTACH_BACKING its entries after. */
	if (h->type == VGPU_CMD_RESOURCE_ATTACH_BACKING ? clen < need :
	    clen != need)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	switch (h->type) {
	case VGPU_CMD_GET_DISPLAY_INFO:
		return (cmd_display_info(resp, rlen));
	case VGPU_CMD_RESOURCE_CREATE_2D:
		return (cmd_create_2d(vg, vg->cmd));
	case VGPU_CMD_RESOURCE_UNREF:
		return (cmd_unref(vg, vg->cmd));
	case VGPU_CMD_SET_SCANOUT:
		return (cmd_set_scanout(vg, vm, vg->cmd));
	case VGPU_CMD_RESOURCE_FLUSH:
		return (cmd_flush(vg, vm, vg->cmd, hostile));
	case VGPU_CMD_TRANSFER_TO_HOST_2D:
		return (cmd_transfer(vg, vg->cmd));
	case VGPU_CMD_RESOURCE_ATTACH_BACKING:
		return (cmd_attach(vg, vm, vg->cmd, clen, hostile));
	default:
		return (cmd_detach(vg, vg->cmd));
	}
}

/*
 * A message onto the send buffer, its header filled in, then plen bytes
 * of payload after it: its sequence number.  The caller made room
 * (send_room) before it took the chain.
 */
static uint64_t
gfx_put(struct vgpu_dev *vg, uint32_t type, void *msg, uint32_t mlen,
    const uint8_t *payload, uint32_t plen)
{
	struct vgw_hdr	h;

	h.type = type;
	h.len = mlen + plen;
	h.seq = ++vg->seq;
	memcpy(msg, &h, sizeof(h));
	memcpy(vg->sbuf + vg->stail, msg, mlen);
	if (plen > 0)
		memcpy(vg->sbuf + vg->stail + mlen, payload, plen);
	vg->stail += h.len;
	return (h.seq);
}

/*
 * Room for one chain's messages, the unsent bytes moved down first if
 * that makes it.  0: the buffer is too full; the chain waits on the ring.
 */
static int
send_room(struct vgpu_dev *vg)
{
	if (VGPU_SEND_MAX - vg->stail >= VGPU_CHAIN_SEND)
		return (1);
	if (vg->shead > 0) {
		memmove(vg->sbuf, vg->sbuf + vg->shead, vg->stail - vg->shead);
		vg->stail -= vg->shead;
		vg->shead = 0;
	}
	return (VGPU_SEND_MAX - vg->stail >= VGPU_CHAIN_SEND);
}

static void	gfx_end(struct vgpu_dev *, struct vm *, const char *);

/*
 * The send buffer, in order, one message a write: SEQPACKET takes each
 * whole or not at all.  A full socket leaves the rest for the io thread,
 * on POLLOUT; nothing is sent around it.
 */
static void
gfx_flush(struct vgpu_dev *vg, struct vm *vm)
{
	struct vgw_hdr	h;
	ssize_t		n;

	while (!vg->dead && vg->shead < vg->stail) {
		memcpy(&h, vg->sbuf + vg->shead, sizeof(h));
		n = write(vg->fd, vg->sbuf + vg->shead, h.len);
		if (n == (ssize_t)h.len) {
			vg->shead += h.len;
			continue;
		}
		if (n == -1 && errno == EINTR)
			continue;
		if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		gfx_end(vg, vm, "a send failed");
		return;
	}
	if (vg->shead == vg->stail)
		vg->shead = vg->stail = 0;
}

/*
 * A held chain answered: its header, then vq_put.  1 when an interrupt
 * is owed.
 */
static int
hold_put(struct vgpu_dev *vg, struct vm *vm, uint16_t head)
{
	struct vgpu_hold		*h = &vg->hold[head];
	struct vgpu_resp_map_info	 rm;
	uint32_t			 i, k, put = 0, end;
	int				 rv;

	/* The header; the map info only on MAP_BLOB's answer. */
	memset(&rm, 0, sizeof(rm));
	rm.hdr.type = h->type;
	rm.hdr.flags = h->flags;
	rm.hdr.fence_id = h->fence;
	end = sizeof(rm.hdr);
	if (h->type == VGPU_RESP_OK_MAP_INFO) {
		rm.map_info = h->info;
		end = sizeof(rm);
	}
	for (i = 0; i < h->npc && put < end; i++) {
		k = h->pc[i].len < end - put ? h->pc[i].len : end - put;
		memcpy(h->pc[i].p, (uint8_t *)&rm + put, k);
		put += k;
	}
	h->on = 0;
	vg->nhold--;
	if ((rv = vq_put(vm, &vg->q[VGPU_CONTROL_VQ], head, h->rlen)) < 0) {
		wedge(vg, vm, "used ring");
		return (0);
	}
	return (rv);
}

/*
 * A timeline's held chains, in fence order, each once its fence has
 * signaled and its reply come; the first that is not ready stops the
 * rest, so no fence is answered before an earlier one of its timeline.
 */
static int
tl_answer(struct vgpu_dev *vg, struct vm *vm, struct vgpu_tl *tl)
{
	int	i, low, irq = 0;

	for (;;) {
		for (i = 0, low = -1; i < VQ_TAKE_MAX; i++)
			if (vg->hold[i].on && vg->hold[i].tl == tl &&
			    (low == -1 ||
			    vg->hold[i].fence < vg->hold[low].fence))
				low = i;
		if (low == -1 || vg->hold[low].fence > tl->signaled ||
		    vg->hold[low].wait != 0)
			break;
		irq |= hold_put(vg, vm, (uint16_t)low);
	}
	return (irq);
}

/*
 * vmm-gfx failed the device (decision 7): it ends, not the VM.
 * NEEDS_RESET, every held chain answered ERR_UNSPEC, nothing more sent,
 * the io thread told to close the socket and the end pipe, one line
 * said; each chain after is answered ERR_UNSPEC as it comes (chain_3d).
 * The mappings stay until a reset or the stop: the guest's programs
 * still write the blobs they mapped, and the VMM's mapping keeps each
 * buffer after vmm-gfx is gone.  A memslot deleted here would make the
 * next such write an MMIO exit, and KVM emulates no movq from an SSE
 * register: the guest's program would take #UD, and a read see ~0.
 * Mutex held.
 */
static void
gfx_end(struct vgpu_dev *vg, struct vm *vm, const char *what)
{
	int	i, irq = 0;

	if (vg->dead)
		return;
	vg->dead = 1;
	warnx("vgpu: vmm-gfx broke protocol: %s", what);
	for (i = 0; i < VQ_TAKE_MAX; i++)
		if (vg->hold[i].on) {
			vg->hold[i].type = VGPU_RESP_ERR_UNSPEC;
			vg->hold[i].rlen = sizeof(struct vgpu_ctrl_hdr);
			irq |= hold_put(vg, vm, (uint16_t)i);
		}
	vg->shead = vg->stail = 0;
	vg->isr |= INT_CONFIG;
	if (irq)
		vg->isr |= INT_VRING;
	vq_irq(vm, VG_IRQ(vg), 1);
	io_wake(vg);
}

/* The timeline of a fenced command; NULL when it names none live. */
static struct vgpu_tl *
tl_of(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h, int *slot)
{
	int	s;

	*slot = -1;
	if (!(h->flags & VGPU_FLAG_INFO_RING_IDX))
		return (&vg->dtl);
	if ((s = ctx_find(vg, h->ctx_id)) < 0 || h->ring_idx >= VGPU_RINGS)
		return (NULL);
	*slot = s;
	return (&vg->ctx[s].ring[h->ring_idx]);
}

/* GET_CAPSET_INFO: the one capset, at index 0. */
static uint32_t
cmd_capset_info(struct vgpu_dev *vg, const uint8_t *c, uint8_t *resp,
    uint32_t *rlen)
{
	struct vgpu_get_capset_info	a;
	struct vgpu_resp_capset_info	r;

	memcpy(&a, c, sizeof(a));
	if (a.capset_index != 0)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	memset(&r, 0, sizeof(r));
	r.capset_id = vg->cap_id;
	r.capset_max_version = vg->cap_ver;
	r.capset_max_size = vg->cap_size;
	memcpy(resp, &r, sizeof(r));
	*rlen = sizeof(r);
	return (VGPU_RESP_OK_CAPSET_INFO);
}

/* GET_CAPSET: the cached block, of that id, at a version up to its own. */
static uint32_t
cmd_capset(struct vgpu_dev *vg, const uint8_t *c, uint8_t *resp, uint32_t *rlen)
{
	struct vgpu_get_capset	a;

	memcpy(&a, c, sizeof(a));
	if (a.capset_id != vg->cap_id || a.capset_version > vg->cap_ver) {
		refuse(vg, VGPU_SAID_CAPSET, "a capset not the path's");
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	}
	memcpy(resp + sizeof(struct vgpu_ctrl_hdr), vg->cap, vg->cap_size);
	*rlen = sizeof(struct vgpu_ctrl_hdr) + vg->cap_size;
	return (VGPU_RESP_OK_CAPSET);
}

/*
 * CTX_CREATE: an id no live context has -- a dying one may (struct
 * vgpu_ctx) -- a name of at most 64 bytes, and the path's capset, else
 * nothing is sent; the chain waits for vmm-gfx's reply.  The new handle
 * into *obj.
 */
static uint32_t
cmd_ctx_create(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h,
    const uint8_t *c, uint64_t *wait, uint32_t *obj)
{
	struct vgpu_ctx_create	a;
	struct vgw_ctx_create	m;
	int			i;

	memcpy(&a, c, sizeof(a));
	if (h->ctx_id == 0 || ctx_find(vg, h->ctx_id) >= 0)
		return (VGPU_RESP_ERR_INVALID_CONTEXT_ID);
	if (a.context_init != vg->cap_id) {
		refuse(vg, VGPU_SAID_CTXCAP,
		    "a context of a capset not the path's");
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	}
	if (a.nlen > VGW_NAME_MAX)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	for (i = 0; i < VGPU_CTX_MAX && vg->ctx[i].state != VGPU_CTX_FREE; i++)
		;
	if (i == VGPU_CTX_MAX)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	/* Generations 1 to 2^24 - 1: the handle fits 32 bits, and is not 0. */
	vg->ctx_gen = vg->ctx_gen % (UINT32_MAX / VGPU_CTX_MAX) + 1;
	memset(&vg->ctx[i], 0, sizeof(vg->ctx[i]));
	vg->ctx[i].id = h->ctx_id;
	vg->ctx[i].handle = vg->ctx_gen * VGPU_CTX_MAX + (uint32_t)i;
	vg->ctx[i].state = VGPU_CTX_LIVE;
	vg->ctx[i].born = ++vg->made;
	memset(&m, 0, sizeof(m));
	m.ctx = vg->ctx[i].handle;
	m.capset = vg->cap_id;
	m.nlen = a.nlen;
	memcpy(m.name, a.debug_name, a.nlen);
	*wait = gfx_put(vg, VGW_CTX_CREATE, &m, sizeof(m), NULL, 0);
	*obj = vg->ctx[i].handle;
	return (VGPU_RESP_OK_NODATA);
}

/*
 * CTX_DESTROY: its attachments go; its slot once no chain is held on it,
 * this one too -- chain_3d reaps it, by the handle in *obj, when this
 * chain is answered or held.
 */
static uint32_t
cmd_ctx_destroy(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h,
    uint32_t *obj)
{
	struct vgw_ctx_destroy	m;
	int			s;

	if ((s = ctx_find(vg, h->ctx_id)) < 0)
		return (VGPU_RESP_ERR_INVALID_CONTEXT_ID);
	ctx_kill(vg, s);
	memset(&m, 0, sizeof(m));
	m.ctx = vg->ctx[s].handle;
	(void)gfx_put(vg, VGW_CTX_DESTROY, &m, sizeof(m), NULL, 0);
	*obj = vg->ctx[s].handle;
	return (VGPU_RESP_OK_NODATA);
}

/* CTX_ATTACH_RESOURCE, CTX_DETACH_RESOURCE: both live; each once. */
static uint32_t
cmd_ctx_res(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h,
    const uint8_t *c, int attach)
{
	struct vgpu_ctx_resource	 a;
	struct vgw_ctx_res		 m;
	struct vgpu_blob		*b;
	uint64_t			 bit;
	int				 s;

	memcpy(&a, c, sizeof(a));
	if ((s = ctx_find(vg, h->ctx_id)) < 0)
		return (VGPU_RESP_ERR_INVALID_CONTEXT_ID);
	if ((b = blob_find(vg, a.resource_id, NULL)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	bit = 1ULL << (s % 64);
	if (((b->att[s / 64] & bit) != 0) == attach)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	b->att[s / 64] ^= bit;
	memset(&m, 0, sizeof(m));
	m.ctx = vg->ctx[s].handle;
	m.res = a.resource_id;
	m.attach = attach;
	(void)gfx_put(vg, VGW_CTX_RES, &m, sizeof(m), NULL, 0);
	return (VGPU_RESP_OK_NODATA);
}

/*
 * RESOURCE_CREATE_BLOB: host memory only (decision 5).  A blob of guest
 * memory -- GUEST, HOST3D_GUEST, GUEST_VRAM, a type not known, or HOST3D
 * with scatter entries -- is refused, counted, said once, and nothing of
 * it is sent, not an entry read: vmm-gfx never gets guest RAM.  (A fenced
 * one is still held behind its FENCE, which carries ids alone: fences
 * signal in order.)  Then a live context, a new id, flags within MAPPABLE
 * and SHAREABLE, whole pages within the bound; the chain waits for the
 * reply, the blob's id in *obj.
 */
static uint32_t
cmd_blob(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h, const uint8_t *c,
    uint32_t clen, uint64_t *wait, uint32_t *obj)
{
	struct vgpu_resource_create_blob	a;
	struct vgw_blob_create			m;
	struct vgpu_blob			*b;
	int					s;

	memcpy(&a, c, sizeof(a));
	if (a.blob_mem != VGPU_BLOB_MEM_HOST3D || a.nr_entries != 0) {
		refuse(vg, VGPU_SAID_BLOBMEM, "a blob of guest memory");
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	}
	if (clen != sizeof(a))
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if ((s = ctx_find(vg, h->ctx_id)) < 0)
		return (VGPU_RESP_ERR_INVALID_CONTEXT_ID);
	if (a.resource_id == 0 || blob_find(vg, a.resource_id, NULL) != NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if ((a.blob_flags & ~(VGPU_BLOB_FLAG_MAPPABLE |
	    VGPU_BLOB_FLAG_SHAREABLE)) != 0 || a.size < VGPU_BLOB_PAGE ||
	    a.size > VGW_BLOB_MAX || a.size % VGPU_BLOB_PAGE != 0)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	if (vg->nblob == VGPU_BLOB_MAX)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	b = blob_add(vg, a.resource_id);
	b->flags = a.blob_flags;
	b->size = a.size;
	b->born = ++vg->made;
	b->cborn = vg->ctx[s].born;
	memset(&m, 0, sizeof(m));
	m.ctx = vg->ctx[s].handle;
	m.res = a.resource_id;
	m.blob_id = a.blob_id;
	m.size = a.size;
	m.flags = a.blob_flags;
	*wait = gfx_put(vg, VGW_BLOB_CREATE, &m, sizeof(m), NULL, 0);
	*obj = a.resource_id;
	return (VGPU_RESP_OK_NODATA);
}

/*
 * SUBMIT_3D: the bytes copied at the take, sent from that copy in
 * pieces, in order.  The guest's stream is the one thing here the VMM
 * cannot check; virglrenderer parses it, in vmm-gfx.
 */
static uint32_t
cmd_submit(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h, const uint8_t *c,
    uint32_t clen)
{
	struct vgpu_cmd_submit	a;
	struct vgw_submit	m;
	uint32_t		off, n;
	int			s;

	memcpy(&a, c, sizeof(a));
	if ((s = ctx_find(vg, h->ctx_id)) < 0)
		return (VGPU_RESP_ERR_INVALID_CONTEXT_ID);
	if (((h->flags & VGPU_FLAG_INFO_RING_IDX) &&
	    h->ring_idx >= VGPU_RINGS) || a.size == 0 ||
	    a.size > VGW_SUBMIT_MAX || clen != sizeof(a) + (uint64_t)a.size)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	for (off = 0; off < a.size; off += n) {
		n = a.size - off < VGW_PIECE_MAX ? a.size - off : VGW_PIECE_MAX;
		memset(&m, 0, sizeof(m));
		m.ctx = vg->ctx[s].handle;
		m.total = a.size;
		m.off = off;
		m.size = n;
		(void)gfx_put(vg, VGW_SUBMIT, &m, sizeof(m),
		    c + sizeof(a) + off, n);
	}
	return (VGPU_RESP_OK_NODATA);
}

/*
 * RESOURCE_UNREF of a blob.  One whose BLOB_CREATE still waits for its
 * REPLY leaves that REPLY nothing to undo: the id may be made again.
 * A mapped one is unmapped first; one whose MAP_REPLY is still coming
 * leaves that mapping no blob, and the MAP_REPLY maps nothing.
 */
static uint32_t
cmd_unref_blob(struct vgpu_dev *vg, const uint8_t *c)
{
	struct vgpu_resource_unref	a;
	struct vgw_res_unref		m;
	struct vgpu_blob		*b;
	uint32_t			at;
	int				i;

	memcpy(&a, c, sizeof(a));
	if ((b = blob_find(vg, a.resource_id, &at)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	blob_unmap(vg, b);
	blob_del(vg, at);
	for (i = 0; i < VQ_TAKE_MAX; i++)
		if (vg->hold[i].on &&
		    vg->hold[i].made == VGPU_CMD_RESOURCE_CREATE_BLOB &&
		    vg->hold[i].obj == a.resource_id)
			vg->hold[i].made = 0;
	memset(&m, 0, sizeof(m));
	m.res = a.resource_id;
	(void)gfx_put(vg, VGW_RES_UNREF, &m, sizeof(m), NULL, 0);
	return (VGPU_RESP_OK_NODATA);
}

/*
 * RESOURCE_MAP_BLOB: a live MAPPABLE blob not mapped, whole pages inside
 * the host-visible region, a range no mapping of the guest's overlaps --
 * one still waiting for its MAP_REPLY among them -- and room for the map
 * info; else nothing is sent.  Then MAP, the range the guest's from now
 * on; the chain waits for the MAP_REPLY, the mapping's index in *obj.
 */
static uint32_t
cmd_map(struct vgpu_dev *vg, const uint8_t *c, uint64_t room, uint64_t *wait,
    uint32_t *obj)
{
	struct vgpu_resource_map_blob	 a;
	struct vgw_map			 m;
	struct vgpu_blob		*b;
	uint32_t			 i, at = VGPU_MAPS_MAX;

	memcpy(&a, c, sizeof(a));
	if ((b = blob_find(vg, a.resource_id, NULL)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (!(b->flags & VGPU_BLOB_FLAG_MAPPABLE) || b->map != 0 ||
	    a.offset % VGPU_BLOB_PAGE != 0 || a.offset > VGPU_HV_SIZE ||
	    b->size > VGPU_HV_SIZE - a.offset)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	for (i = 0; i < VGPU_MAPS_MAX; i++) {
		if (vg->map[i].state == VGPU_MAP_FREE) {
			if (at == VGPU_MAPS_MAX)
				at = i;
			continue;
		}
		if (a.offset < vg->map[i].off + vg->map[i].size &&
		    vg->map[i].off < a.offset + b->size)
			return (VGPU_RESP_ERR_INVALID_PARAMETER);
	}
	if (room < sizeof(struct vgpu_resp_map_info) || vg->hv == NULL)
		return (VGPU_RESP_ERR_UNSPEC);
	if (at == VGPU_MAPS_MAX)
		return (VGPU_RESP_ERR_OUT_OF_MEMORY);
	vg->map[at].state = VGPU_MAP_WAIT;
	vg->map[at].res = a.resource_id;
	vg->map[at].off = a.offset;
	vg->map[at].size = b->size;
	b->map = at + 1;
	memset(&m, 0, sizeof(m));
	m.res = a.resource_id;
	m.size = b->size;
	*wait = gfx_put(vg, VGW_MAP, &m, sizeof(m), NULL, 0);
	*obj = at;
	return (VGPU_RESP_OK_NODATA);
}

/*
 * RESOURCE_UNMAP_BLOB: of a live mapping, its memslot deleted and its
 * range unmapped; nothing is sent, vmm-gfx kept nothing of it.  One
 * still waiting for its MAP_REPLY is the guest's error.
 */
static uint32_t
cmd_unmap(struct vgpu_dev *vg, const uint8_t *c)
{
	struct vgpu_resource_unmap_blob	 a;
	struct vgpu_blob		*b;

	memcpy(&a, c, sizeof(a));
	if ((b = blob_find(vg, a.resource_id, NULL)) == NULL)
		return (VGPU_RESP_ERR_INVALID_RESOURCE_ID);
	if (b->map == 0 || vg->map[b->map - 1].state != VGPU_MAP_LIVE)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	map_drop(vg, b->map - 1);
	return (VGPU_RESP_OK_NODATA);
}

/*
 * One control command of a 3D path, already copied into vg->cmd: the
 * response type and its length into resp; *wait the sequence number of
 * the REPLY or MAP_REPLY it waits for, when it sent CTX_CREATE,
 * BLOB_CREATE or MAP, and *obj what it made or destroyed: a context's
 * handle, a blob's id, or a mapping's index.  room is what the guest's
 * writable descriptors hold.
 */
static uint32_t
cmd_run3d(struct vgpu_dev *vg, const struct vgpu_ctrl_hdr *h, uint32_t clen,
    uint64_t room, uint8_t *resp, uint32_t *rlen, uint64_t *wait, uint32_t *obj)
{
	uint32_t	need;

	if (h->type >= VGPU_CMD_GET_DISPLAY_INFO &&
	    h->type <= VGPU_CMD_RESOURCE_DETACH_BACKING &&
	    h->type != VGPU_CMD_RESOURCE_UNREF) {
		refuse(vg, VGPU_SAID_2D, "a 2D command on a 3D path");
		return (VGPU_RESP_ERR_UNSPEC);
	}
	if ((need = cmd_size(vg, h->type)) == 0) {
		refuse(vg, VGPU_SAID_CMD, "a command this path does not take");
		return (VGPU_RESP_ERR_UNSPEC);
	}
	/* Exactly the command; CREATE_BLOB's entries, SUBMIT's bytes after. */
	if (h->type == VGPU_CMD_RESOURCE_CREATE_BLOB ||
	    h->type == VGPU_CMD_SUBMIT_3D ? clen < need : clen != need)
		return (VGPU_RESP_ERR_INVALID_PARAMETER);
	switch (h->type) {
	case VGPU_CMD_GET_CAPSET_INFO:
		return (cmd_capset_info(vg, vg->cmd, resp, rlen));
	case VGPU_CMD_GET_CAPSET:
		return (cmd_capset(vg, vg->cmd, resp, rlen));
	case VGPU_CMD_CTX_CREATE:
		return (cmd_ctx_create(vg, h, vg->cmd, wait, obj));
	case VGPU_CMD_CTX_DESTROY:
		return (cmd_ctx_destroy(vg, h, obj));
	case VGPU_CMD_CTX_ATTACH_RESOURCE:
	case VGPU_CMD_CTX_DETACH_RESOURCE:
		return (cmd_ctx_res(vg, h, vg->cmd,
		    h->type == VGPU_CMD_CTX_ATTACH_RESOURCE));
	case VGPU_CMD_RESOURCE_CREATE_BLOB:
		return (cmd_blob(vg, h, vg->cmd, clen, wait, obj));
	case VGPU_CMD_SUBMIT_3D:
		return (cmd_submit(vg, h, vg->cmd, clen));
	case VGPU_CMD_RESOURCE_UNREF:
		return (cmd_unref_blob(vg, vg->cmd));
	case VGPU_CMD_RESOURCE_MAP_BLOB:
		return (cmd_map(vg, vg->cmd, room, wait, obj));
	default:
		return (cmd_unmap(vg, vg->cmd));
	}
}

/*
 * A chain: its readable descriptors first, then its writable ones, as
 * the spec lays a request.  The readable bytes are copied into vg->cmd
 * (at most VGPU_CMD_MAX, more is the guest's error); the response goes
 * into the writable ones.  0, or -1 when the chain's shape lies.
 */
static int
chain_split(struct vgpu_dev *vg, uint32_t n, uint32_t *clen, uint32_t *wfirst,
    int *toolong)
{
	uint32_t	i, len = 0;

	*toolong = 0;
	for (i = 0; i < n && !vg->segs[i].write; i++) {
		if (vg->segs[i].len > VGPU_CMD_MAX - len) {
			*toolong = 1;
			len = VGPU_CMD_MAX;
			continue;
		}
		if (!*toolong && vg->segs[i].len > 0)
			memcpy(vg->cmd + len, vg->segs[i].p, vg->segs[i].len);
		len += vg->segs[i].len;
	}
	*wfirst = i;
	for (; i < n; i++)
		if (!vg->segs[i].write)
			return (-1);
	/* Too long: nothing of it is the request, not even its header. */
	*clen = *toolong ? 0 : len;
	return (0);
}

/* The bytes the writable descriptors hold. */
static uint64_t
wbytes(struct vgpu_dev *vg, uint32_t wfirst, uint32_t n)
{
	uint64_t	b = 0;
	uint32_t	i;

	for (i = wfirst; i < n; i++)
		b += vg->segs[i].len;
	return (b);
}

/* The response, header first, into the writable descriptors. */
static uint32_t
resp_put(struct vgpu_dev *vg, uint32_t wfirst, uint32_t n, const uint8_t *resp,
    uint32_t rlen)
{
	uint32_t	i, k, put = 0;

	for (i = wfirst; i < n && put < rlen; i++) {
		k = vg->segs[i].len < rlen - put ? vg->segs[i].len : rlen - put;
		if (k == 0)
			continue;
		memcpy(vg->segs[i].p, resp + put, k);
		put += k;
	}
	return (put);
}

/*
 * A chain answered now: the response with its header -- the request's
 * fence echoed when fence is set -- and vq_used on the no-GPU path,
 * which answers in ring order, vq_put on a 3D path, which took it.  1
 * when an interrupt is owed, -1 when the used ring lied.
 */
static int
answer(struct vgpu_dev *vg, struct vm *vm, struct vq *q, uint16_t head,
    uint32_t wfirst, uint32_t n, uint8_t *resp, uint32_t rlen, uint32_t type,
    int fence)
{
	struct vgpu_ctrl_hdr	req, rh;
	uint32_t		put;
	int			rv;

	memset(&rh, 0, sizeof(rh));
	rh.type = type;
	if (fence) {
		memcpy(&req, vg->cmd, sizeof(req));
		rh.flags = req.flags & VGPU_FLAG_FENCE;
		rh.fence_id = rh.flags ? req.fence_id : 0;
	}
	memcpy(resp, &rh, sizeof(rh));
	put = resp_put(vg, wfirst, n, resp, rlen);
	rv = vg->path == VGPU_PATH_NONE ? vq_used(vm, q, head, put) :
	    vq_put(vm, q, head, put);
	if (rv < 0)
		wedge(vg, vm, "used ring");
	return (rv);
}

/*
 * A 3D chain held: its response written now but its header and what may
 * follow it, MAP_BLOB's map info, whose pieces are kept for the answer --
 * in guest RAM, which cannot shrink.
 */
static void
hold(struct vgpu_dev *vg, uint16_t head, uint32_t wfirst, uint32_t n,
    const uint8_t *resp, uint32_t type, uint32_t rlen)
{
	struct vgpu_hold	*h = &vg->hold[head];
	uint32_t		 i, k, need = VGPU_HOLD_KEEP;

	(void)resp_put(vg, wfirst, n, resp, rlen);
	h->npc = 0;
	for (i = wfirst; i < n && need > 0; i++) {
		if ((k = vg->segs[i].len < need ? vg->segs[i].len : need) == 0)
			continue;
		h->pc[h->npc].p = vg->segs[i].p;
		h->pc[h->npc].len = k;
		h->npc++;
		need -= k;
	}
	h->on = 1;
	h->type = type;
	h->rlen = rlen;
	h->since = now_ms();
	/* The io thread's timer starts with the first held chain. */
	if (vg->nhold++ == 0)
		io_wake(vg);
}

/*
 * A 3D chain, copied.  An ended device answers it ERR_UNSPEC at once,
 * its fence echoed, and sends nothing.  Else a fenced command's timeline
 * and fence are checked first -- a ring of a context not live is answered
 * at once ERR_INVALID_CONTEXT_ID, the fence echoed: the guest's kernel
 * waits on it, and the VMM holds nothing on that file's fences for it to
 * pass; a ring past the last, or a fence not above its timeline's last,
 * is the guest's error, answered at once with the fence clear; and nothing
 * runs -- then the command.  A fenced command is held behind a FENCE on
 * its timeline, whoever answers it; CTX_CREATE and BLOB_CREATE for their
 * REPLY; any other is answered at once.  1 when an interrupt is owed, -1
 * when the used ring lied.
 */
static int
chain_3d(struct vgpu_dev *vg, struct vm *vm, struct vq *q, uint16_t head,
    uint32_t wfirst, uint32_t n, uint32_t clen, int toolong)
{
	struct vgpu_ctrl_hdr	 h;
	struct vgpu_hold	*hd = &vg->hold[head];
	struct vgpu_tl		*tl = NULL;
	struct vgw_fence	 m;
	uint8_t			 resp[VGPU_RESP_MAX];
	uint64_t		 wait = 0;
	uint32_t		 type, rlen = sizeof(h), obj = 0;
	int			 slot = -1, rv = 0;

	memset(resp, 0, sizeof(resp));
	if (toolong)
		return (answer(vg, vm, q, head, wfirst, n, resp, rlen,
		    VGPU_RESP_ERR_INVALID_PARAMETER, 0));
	if (clen < sizeof(h))
		return (answer(vg, vm, q, head, wfirst, n, resp, rlen,
		    VGPU_RESP_ERR_UNSPEC, 0));
	if (vg->dead)
		return (answer(vg, vm, q, head, wfirst, n, resp, rlen,
		    VGPU_RESP_ERR_UNSPEC, 1));
	memcpy(&h, vg->cmd, sizeof(h));
	if (h.flags & VGPU_FLAG_FENCE) {
		tl = tl_of(vg, &h, &slot);
		if (tl == NULL && h.ring_idx < VGPU_RINGS) {
			refuse(vg, VGPU_SAID_FENCECTX,
			    "a fence on a ring of a context not live");
			return (answer(vg, vm, q, head, wfirst, n, resp, rlen,
			    VGPU_RESP_ERR_INVALID_CONTEXT_ID, 1));
		}
		if (tl == NULL || h.fence_id <= tl->accepted) {
			refuse(vg, VGPU_SAID_FENCE, "a fence on a ring past "
			    "the last, or not above its timeline's last");
			return (answer(vg, vm, q, head, wfirst, n, resp, rlen,
			    VGPU_RESP_ERR_INVALID_PARAMETER, 0));
		}
	}
	type = cmd_run3d(vg, &h, clen, wbytes(vg, wfirst, n), resp, &rlen,
	    &wait, &obj);
	/* The whole response, or only an error header: never a part. */
	if (wbytes(vg, wfirst, n) < rlen) {
		type = VGPU_RESP_ERR_UNSPEC;
		rlen = sizeof(h);
	}
	if (tl == NULL && wait == 0) {
		rv = answer(vg, vm, q, head, wfirst, n, resp, rlen, type, 0);
		goto done;
	}
	hold(vg, head, wfirst, n, resp, type, rlen);
	hd->tl = tl;
	hd->slot = slot;
	hd->wait = wait;
	hd->made = wait != 0 ? h.type : 0;
	hd->obj = obj;
	hd->flags = 0;
	hd->fence = 0;
	if (tl != NULL) {
		hd->flags = VGPU_FLAG_FENCE;
		hd->fence = h.fence_id;
		tl->accepted = tl->sent = h.fence_id;
		memset(&m, 0, sizeof(m));
		m.ctx = slot < 0 ? 0 : vg->ctx[slot].handle;
		m.ring = slot < 0 ? VGW_RING_DEVICE : h.ring_idx;
		m.fence = h.fence_id;
		(void)gfx_put(vg, VGW_FENCE, &m, sizeof(m), NULL, 0);
	}
done:
	/* A destroyed context goes once no chain is held on it. */
	if (h.type == VGPU_CMD_CTX_DESTROY)
		ctx_reap(vg, ctx_of_handle(vg, obj));
	return (rv);
}

/*
 * A 2D chain, copied: served and answered at once, in ring order, the
 * request's fence echoed -- the work is done when it is answered.  1
 * when an interrupt is owed, -1 when the guest lied.
 */
static int
chain_2d(struct vgpu_dev *vg, struct vm *vm, struct vq *q, uint16_t head,
    uint32_t wfirst, uint32_t n, uint32_t clen, int toolong)
{
	uint8_t		resp[VGPU_RESP_MAX];
	uint32_t	rlen = sizeof(struct vgpu_ctrl_hdr), type;
	int		hostile = 0;

	memset(resp, 0, sizeof(resp));
	if (toolong)
		type = VGPU_RESP_ERR_INVALID_PARAMETER;
	else
		type = cmd_run(vg, vm, clen, resp, &rlen, &hostile);
	if (hostile) {
		wedge(vg, vm, "memory outside the guest's");
		return (-1);
	}
	/* The whole response, or only an error header: never a part. */
	if (wbytes(vg, wfirst, n) < rlen) {
		type = VGPU_RESP_ERR_UNSPEC;
		rlen = sizeof(struct vgpu_ctrl_hdr);
	}
	return (answer(vg, vm, q, head, wfirst, n, resp, rlen, type,
	    clen >= sizeof(struct vgpu_ctrl_hdr)));
}

/*
 * A queue, one ring's worth a pass.  The no-GPU path's control queue and
 * every cursor queue are answered at once, in ring order (vq_peek,
 * vq_used); the cursor queue's commands are dropped: dom0 draws the
 * pointer.  A 3D path's control chain is taken (vq_take) and answered
 * with vq_put, at once or when held, and only when its messages fit the
 * send buffer, else it waits on the ring, unread, until the socket
 * drains; what was put there is sent as the pass ends.
 *
 * A chain left on the ring for room needs a POLLOUT to come back for it,
 * and the io thread waits for one only while bytes are unsent.  vmm-gfx
 * reads as it pleases, so the socket may take every byte between the
 * pass's last flush and its end: then no POLLOUT is coming, and the pass
 * runs again at once, until the ring is empty or the socket full.
 */
static void
queue_drain(struct vgpu_dev *vg, struct vm *vm, int qi)
{
	struct vq	*q = &vg->q[qi];
	uint32_t	 k, n, clen, wfirst;
	uint16_t	 head;
	int		 rv, irq = 0, toolong, gfx, full;

	gfx = qi == VGPU_CONTROL_VQ && vg->path != VGPU_PATH_NONE;
again:
	full = 0;
	for (k = 0; k < q->num && vq_live(q, vg->status) && !vm_stopping();
	    k++) {
		/* No room: send what the socket takes first. */
		if (gfx && !send_room(vg)) {
			gfx_flush(vg, vm);
			if (!send_room(vg)) {
				full = 1;
				break;
			}
		}
		rv = gfx ? vq_take(vm, q, &head) : vq_peek(vm, q, &head);
		if (rv < 0)
			wedge(vg, vm, "avail ring");
		if (rv <= 0)
			break;
		if (vq_chain(vm, q, head, vg->segs, VGPU_NSEGS, &n) != 0 ||
		    chain_split(vg, n, &clen, &wfirst, &toolong) != 0) {
			wedge(vg, vm, "descriptor chain");
			break;
		}
		/*
		 * The cursor queue: the guest's kernel asks for no response
		 * (it posts no writable part), and dom0 draws the pointer, so
		 * each command is taken and done with.
		 */
		if (qi == VGPU_CURSOR_VQ) {
			if ((rv = vq_used(vm, q, head, 0)) < 0) {
				wedge(vg, vm, "used ring");
				break;
			}
			irq |= rv;
			continue;
		}
		/* A control command with no room for a response header lied. */
		if (wbytes(vg, wfirst, n) < sizeof(struct vgpu_ctrl_hdr)) {
			wedge(vg, vm, "no room for a response");
			break;
		}
		if (gfx)
			rv = chain_3d(vg, vm, q, head, wfirst, n, clen,
			    toolong);
		else
			rv = chain_2d(vg, vm, q, head, wfirst, n, clen,
			    toolong);
		if (rv < 0)
			break;
		irq |= rv;
	}
	if (gfx) {
		gfx_flush(vg, vm);
		if (full && send_room(vg))
			goto again;
		/* A full socket: the io thread waits for POLLOUT. */
		if (vg->shead < vg->stail)
			io_wake(vg);
	}
	if (irq)
		raise_irq(vg, vm);
}

/*
 * vmm-gfx refused the context or blob a held chain made: the VMM forgets
 * it too, so nothing more of it is sent and its slot is free again.  The
 * context dies, as destroyed (but nothing sent: vmm-gfx has none to
 * destroy); the blob goes.  Neither when the guest got there first: a
 * context it destroyed, dying or gone, its slot perhaps another's under a
 * new handle, or a blob it unref'd (cmd_unref_blob).
 */
static void
unmake(struct vgpu_dev *vg, const struct vgpu_hold *h)
{
	struct vgpu_blob	*b;
	uint32_t		 at;
	int			 s;

	if (h->made == VGPU_CMD_CTX_CREATE) {
		if ((s = ctx_of_handle(vg, h->obj)) >= 0 &&
		    vg->ctx[s].state == VGPU_CTX_LIVE) {
			ctx_kill(vg, s);
			ctx_reap(vg, s);
		}
	} else if (h->made == VGPU_CMD_RESOURCE_CREATE_BLOB &&
	    (b = blob_find(vg, h->obj, &at)) != NULL) {
		blob_unmap(vg, b);
		blob_del(vg, at);
	}
}

/*
 * A held chain's REPLY or MAP_REPLY has come and set its answer: it is
 * answered, at once or in its timeline's order.  1 when an interrupt is
 * owed.
 */
static int
hold_done(struct vgpu_dev *vg, struct vm *vm, int i)
{
	struct vgpu_tl	*tl;
	int		 irq;

	vg->hold[i].wait = 0;
	vg->hold[i].made = 0;
	if ((tl = vg->hold[i].tl) == NULL)
		irq = hold_put(vg, vm, (uint16_t)i);
	else
		irq = tl_answer(vg, vm, tl);
	ctx_reap(vg, vg->hold[i].slot);
	return (irq);
}

/*
 * A MAP_REPLY's descriptor: a dma-buf (its inode's size the buffer's), or
 * a memfd -- tmpfs, a regular file, which a device node on devtmpfs is
 * not -- sealed against shrinking and growing; at least size bytes.
 */
static int
map_fd_ok(int fd, uint64_t size)
{
	struct statfs	sfs;
	struct stat	st;
	int		seals;

	if (fstatfs(fd, &sfs) != 0 || fstat(fd, &st) != 0 ||
	    st.st_size < 0 || (uint64_t)st.st_size < size)
		return (0);
	if ((unsigned long)sfs.f_type == DMA_BUF_MAGIC)
		return (1);
	if ((unsigned long)sfs.f_type != TMPFS_MAGIC || !S_ISREG(st.st_mode) ||
	    (seals = fcntl(fd, F_GET_SEALS)) == -1)
		return (0);
	return ((seals & (F_SEAL_SHRINK | F_SEAL_GROW)) ==
	    (F_SEAL_SHRINK | F_SEAL_GROW));
}

/*
 * A MAP_REPLY to the chain held at i, fd its descriptor or -1, closed
 * here whatever comes.  OK: the descriptor, a cache type virtio-gpu
 * knows and the size kept at BLOB_CREATE; mapped into the region at the
 * mapping's offset, where nothing can be (MAP_FIXED_NOREPLACE), and made
 * its memslot; the guest told the cache type.  An error: the range is
 * free again, and the guest told the code.  A mapping whose blob the
 * guest unref'd meanwhile maps nothing, and is answered ERR_UNSPEC.  0,
 * or -1 when the reply broke the protocol.
 */
static int
map_reply(struct vgpu_dev *vg, struct vm *vm, int i,
    const struct vgw_map_reply *r, int fd, int *irq)
{
	struct kvm_userspace_memory_region	 kr;
	struct vgpu_map				*m;
	struct vgpu_hold			*h = &vg->hold[i];
	uint8_t					*p;
	uint32_t				 k = h->obj;

	m = &vg->map[k];
	if (r->code != VGPU_RESP_OK_NODATA) {
		map_drop(vg, k);
		h->type = r->code;
		h->rlen = sizeof(struct vgpu_ctrl_hdr);
		*irq = hold_done(vg, vm, i);
		return (0);
	}
	if (fd == -1 || r->cache < VGW_CACHE_CACHED ||
	    r->cache > VGW_CACHE_WC || r->size != m->size ||
	    !map_fd_ok(fd, m->size))
		goto fail;
	if (m->res == 0) {
		(void)close(fd);
		map_drop(vg, k);
		h->type = VGPU_RESP_ERR_UNSPEC;
		h->rlen = sizeof(struct vgpu_ctrl_hdr);
		*irq = hold_done(vg, vm, i);
		return (0);
	}
	p = mmap(vg->hv + m->off, m->size, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
	if (p == MAP_FAILED)
		goto fail;
	memset(&kr, 0, sizeof(kr));
	kr.slot = VG_SLOT(vg, k);
	kr.guest_phys_addr = VG_HV(vg) + m->off;
	kr.memory_size = m->size;
	kr.userspace_addr = (uintptr_t)p;
	if (ioctl(vg->vm_fd, KVM_SET_USER_MEMORY_REGION, &kr) != 0) {
		warn("vgpu: memslot %u", VG_SLOT(vg, k));
		(void)munmap(p, m->size);
		goto fail;
	}
	(void)close(fd);
	m->state = VGPU_MAP_LIVE;
	m->cache = r->cache;
	h->type = VGPU_RESP_OK_MAP_INFO;
	h->rlen = sizeof(struct vgpu_resp_map_info);
	h->info = r->cache;
	*irq = hold_done(vg, vm, i);
	return (0);
fail:
	if (fd != -1)
		(void)close(fd);
	return (-1);
}

/*
 * One message from vmm-gfx, n bytes as read, checked against its type's
 * length before any field, and fd the descriptor that came with it, or
 * -1: a REPLY to a chain held for it, with a code it may give, and when
 * that is not OK what it made undone; a MAP_REPLY to a MAP's chain, the
 * same, and only an OK one with one descriptor (map_reply); a
 * FENCE_SIGNALED on a timeline sent a FENCE, by its context's handle, not
 * above the highest sent there nor below the last signaled.  Anything
 * else ends the device, and the descriptor is closed.  Mutex held.
 */
static void
gfx_msg(struct vgpu_dev *vg, struct vm *vm, const uint8_t *buf, size_t n,
    int fd)
{
	struct vgw_reply	 r;
	struct vgw_map_reply	 mr;
	struct vgw_fence	 f;
	struct vgpu_blob	*b;
	struct vgpu_tl		*tl = NULL;
	const char		*what;
	uint32_t		 type;
	int			 i, slot = -1, irq = 0;

	if (n >= VGW_READ_VMM) {
		what = "a message too long";
		goto end;
	}
	type = vgw_check(buf, n);
	if (fd != -1 && type != VGW_MAP_REPLY) {
		what = "a descriptor with a message not a MAP_REPLY";
		goto end;
	}
	switch (type) {
	case VGW_REPLY:
	case VGW_MAP_REPLY:
		/* The two share their code's place: a reply's head. */
		memcpy(&r, buf, sizeof(r));
		for (i = 0; i < VQ_TAKE_MAX; i++)
			if (vg->hold[i].on && vg->hold[i].wait != 0 &&
			    vg->hold[i].wait == r.hdr.seq)
				break;
		if (i == VQ_TAKE_MAX) {
			what = "a reply to nothing asked";
			goto end;
		}
		if ((vg->hold[i].made == VGPU_CMD_RESOURCE_MAP_BLOB) !=
		    (type == VGW_MAP_REPLY)) {
			what = "a REPLY to a MAP, or a MAP_REPLY to a create";
			goto end;
		}
		if (r.code != VGPU_RESP_OK_NODATA &&
		    r.code != VGPU_RESP_ERR_UNSPEC &&
		    r.code != VGPU_RESP_ERR_OUT_OF_MEMORY &&
		    r.code != VGPU_RESP_ERR_INVALID_PARAMETER) {
			what = "a reply with a code it may not give";
			goto end;
		}
		if (type == VGW_MAP_REPLY) {
			memcpy(&mr, buf, sizeof(mr));
			if (fd != -1 && mr.code != VGPU_RESP_OK_NODATA) {
				what = "a descriptor with a MAP_REPLY not OK";
				goto end;
			}
			if (map_reply(vg, vm, i, &mr, fd, &irq) != 0) {
				fd = -1;	/* closed there */
				what = "a MAP_REPLY whose descriptor, cache "
				    "type or size the VMM does not map";
				goto end;
			}
			break;
		}
		vg->hold[i].type = r.code;
		if (r.code != VGPU_RESP_OK_NODATA)
			unmake(vg, &vg->hold[i]);
		else if (vg->hold[i].made == VGPU_CMD_RESOURCE_CREATE_BLOB &&
		    (b = blob_find(vg, vg->hold[i].obj, NULL)) != NULL)
			b->made = 1;
		irq = hold_done(vg, vm, i);
		break;
	case VGW_FENCE_SIGNALED:
		memcpy(&f, buf, sizeof(f));
		if (f.ctx == 0 && f.ring == VGW_RING_DEVICE)
			tl = &vg->dtl;
		else if ((slot = ctx_of_handle(vg, f.ctx)) >= 0 &&
		    f.ring < VGPU_RINGS)
			tl = &vg->ctx[slot].ring[f.ring];
		if (tl == NULL || tl->sent == 0) {
			what = "a fence on a timeline never sent one";
			goto end;
		}
		if (f.fence > tl->sent) {
			what = "a fence above the highest sent";
			goto end;
		}
		if (f.fence < tl->signaled) {
			what = "a fence below the last signaled";
			goto end;
		}
		tl->signaled = f.fence;
		irq = tl_answer(vg, vm, tl);
		ctx_reap(vg, slot);
		break;
	default:
		what = "a message not its type's length, or not one the VMM "
		    "takes";
		goto end;
	}
	if (irq)
		raise_irq(vg, vm);
	return;
end:
	if (fd != -1)
		(void)close(fd);
	gfx_end(vg, vm, what);
}

/* ms until the oldest held chain's 10 seconds; -1 when none is held. */
static int
hold_timeout(struct vgpu_dev *vg)
{
	uint64_t	oldest = 0, now;
	int		i;

	for (i = 0; i < VQ_TAKE_MAX; i++)
		if (vg->hold[i].on &&
		    (oldest == 0 || vg->hold[i].since < oldest))
			oldest = vg->hold[i].since;
	if (oldest == 0)
		return (-1);
	now = now_ms();
	if (now >= oldest + VGPU_HOLD_MS)
		return (0);
	return ((int)(oldest + VGPU_HOLD_MS - now));
}

/* Every descriptor an SCM_RIGHTS message carries, closed. */
static void
close_rights(const struct cmsghdr *cp)
{
	size_t	i;
	int	fd;

	for (i = 0; i < (cp->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
		memcpy(&fd, CMSG_DATA(cp) + i * sizeof(int), sizeof(int));
		(void)close(fd);
	}
}

/*
 * What poll said of the socket, mutex held: the rest of the send buffer
 * on POLLOUT, then the chains a full buffer left on the ring; every
 * message waiting, read whole and one at a time into a buffer one byte
 * longer than the longest taken, with room for one descriptor beside it
 * -- recvmsg, as the filter's tail allows it, on -R alone in a client's
 * VMM, on any socket in the gfx VM's (gfxvm_rules); a hang-up or
 * an error.  More than one descriptor, or control data of another kind,
 * ends the device, each descriptor that came closed.  The read is
 * non-blocking and under the mutex, so a message and its effect are one.
 */
static void
io_peer(struct vgpu_dev *vg, struct vm *vm, short revents)
{
	uint8_t		 buf[VGW_READ_VMM];
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	ssize_t		 n;
	int		 i, fd, bad;

	if (!vg->dead && (revents & POLLOUT)) {
		gfx_flush(vg, vm);
		queue_drain(vg, vm, VGPU_CONTROL_VQ);
	}
	if (vg->dead || !(revents & (POLLIN | POLLHUP | POLLERR)))
		return;
	for (i = 0; i < VQ_TAKE_MAX && !vg->dead; i++) {
		iov.iov_base = buf;
		iov.iov_len = sizeof(buf);
		memset(&mh, 0, sizeof(mh));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		n = recvmsg(vg->fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		fd = -1;
		bad = (mh.msg_flags & MSG_CTRUNC) != 0;
		for (cp = n >= 0 ? CMSG_FIRSTHDR(&mh) : NULL; cp != NULL;
		    cp = CMSG_NXTHDR(&mh, cp)) {
			if (cp->cmsg_level == SOL_SOCKET &&
			    cp->cmsg_type == SCM_RIGHTS &&
			    cp->cmsg_len == CMSG_LEN(sizeof(int)) && fd == -1) {
				memcpy(&fd, CMSG_DATA(cp), sizeof(int));
				continue;
			}
			if (cp->cmsg_level == SOL_SOCKET &&
			    cp->cmsg_type == SCM_RIGHTS)
				close_rights(cp);
			bad = 1;
		}
		if (bad) {
			close_fd(&fd);
			gfx_end(vg, vm, "more than one descriptor, or control "
			    "data of another kind");
			break;
		}
		if (n > 0) {
			gfx_msg(vg, vm, buf, (size_t)n, fd);
			continue;
		}
		close_fd(&fd);
		if (n == -1 && errno == EINTR)
			continue;
		if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		/* A peer gone with our messages unread resets the socket. */
		gfx_end(vg, vm, n == 0 || errno == ECONNRESET ? "hung up" :
		    "a read failed");
	}
}

/*
 * The io thread: the socket's reader, the send buffer's second writer,
 * and the held chains' timer, until the device ends or the VMM stops.
 * When the device has ended it closes the socket, which is its own to
 * close: no vcpu closes a descriptor another thread polls.
 */
static void *
io_thread(void *arg)
{
	struct vgpu_dev	*vg = arg;
	struct vm	*vm = vg->vm;
	struct pollfd	 pfd[2];
	uint8_t		 b[64];
	int		 tmo;

	pfd[0].fd = vg->wake[0];
	pfd[0].events = POLLIN;
	for (;;) {
		(void)pthread_mutex_lock(&vg->mtx);
		/* Ended: the socket, and the end pipe, which says so. */
		if (vg->dead) {
			close_fd(&vg->fd);
			close_fd(&vg->efd);
		}
		if (vg->stop || vg->dead) {
			(void)pthread_mutex_unlock(&vg->mtx);
			break;
		}
		pfd[1].fd = vg->fd;
		pfd[1].events = POLLIN;
		if (vg->shead < vg->stail)
			pfd[1].events |= POLLOUT;
		tmo = hold_timeout(vg);
		(void)pthread_mutex_unlock(&vg->mtx);

		pfd[0].revents = pfd[1].revents = 0;
		(void)poll(pfd, 2, tmo);
		if (pfd[0].revents & POLLIN)
			while (read(vg->wake[0], b, sizeof(b)) > 0)
				continue;
		(void)pthread_mutex_lock(&vg->mtx);
		io_peer(vg, vm, pfd[1].revents);
		if (!vg->dead && hold_timeout(vg) == 0)
			gfx_end(vg, vm, "a chain held 10 seconds");
		(void)pthread_mutex_unlock(&vg->mtx);
	}
	return (NULL);
}

/*
 * The setup exchange, before the filter and the guest: the socket a
 * connected SOCK_SEQPACKET that takes descriptors, the one end of the
 * VMM's that does (net_sock_ok, the check of the trunk's bus too), else
 * -1: the monitor gave a socket it never makes.  Then HELLO with the
 * path's capset, and vmm-gfx's CAPSET within 5 seconds, of that id and
 * its length; a Venus capset that holds any byte of use_guest_vram set
 * asks for guest VRAM, and is refused: vmm-gfx gets no guest RAM
 * (decision 5).  A vmm-gfx that fails here is 1: the device falls
 * through to the no-GPU path (decision 11); a gfx VM slot's is dead
 * (doc/design-gfx-vm.md, decision 33).  The CAPSET is read with
 * read(2), which drops any descriptor beside it.  The capset is cached:
 * no guest query waits on vmm-gfx.  In two halves, so the gfx VM's four
 * devices send their HELLOs first and wait for the CAPSETs together, to
 * one deadline end.
 */
static int
gfx_hello(struct vgpu_dev *vg, int fd, uint32_t capset)
{
	struct vgw_hello	hello;
	int			fl;

	if (!net_sock_ok(fd, 1)) {
		warnx("vgpu: -R %d is not a connected SOCK_SEQPACKET socket "
		    "that takes descriptors", fd);
		return (-1);
	}
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
	    fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		warn("vgpu: -R %d", fd);
		return (-1);
	}
	memset(&hello, 0, sizeof(hello));
	hello.hdr.type = VGW_HELLO;
	hello.hdr.len = sizeof(hello);
	hello.hdr.seq = ++vg->seq;
	hello.version = VGW_VERSION;
	hello.capset = capset;
	if (write(fd, &hello, sizeof(hello)) != (ssize_t)sizeof(hello)) {
		warn("vgpu: HELLO to vmm-gfx");
		return (1);
	}
	return (0);
}

static int
gfx_capset(struct vgpu_dev *vg, int fd, uint32_t capset, uint64_t end)
{
	struct vgw_capset	c;
	struct pollfd		pfd;
	uint8_t			buf[VGW_READ_SETUP];
	uint64_t		t;
	uint32_t		i;
	ssize_t			n;
	int			tmo;

	for (;;) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		t = now_ms();
		tmo = t >= end ? 0 : (int)(end - t);
		if (poll(&pfd, 1, tmo) == 0) {
			warnx("vgpu: vmm-gfx gave no capset in %d seconds",
			    VGPU_SETUP_MS / 1000);
			return (1);
		}
		n = read(fd, buf, sizeof(buf));
		if (n > 0)
			break;
		if (n == -1 && (errno == EINTR || errno == EAGAIN))
			continue;
		warnx("vgpu: vmm-gfx hung up at setup");
		return (1);
	}
	if (vgw_check(buf, (size_t)n) != VGW_CAPSET) {
		warnx("vgpu: vmm-gfx's first message is not a CAPSET of its "
		    "length");
		return (1);
	}
	memcpy(&c, buf, sizeof(c));
	if (c.id != capset) {
		warnx("vgpu: vmm-gfx gave capset %u, not %u", c.id, capset);
		return (1);
	}
	for (i = VENUS_USE_GUEST_VRAM; capset == VGPU_CAPSET_VENUS &&
	    i < c.size && i < VENUS_USE_GUEST_VRAM_END; i++)
		if (buf[sizeof(c) + i] != 0) {
			warnx("vgpu: vmm-gfx's Venus capset asks for guest "
			    "VRAM; vmm-gfx gets no guest RAM");
			return (1);
		}
	vg->cap_id = c.id;
	vg->cap_ver = c.version;
	vg->cap_size = c.size;
	memcpy(vg->cap, buf + sizeof(c), c.size);
	return (0);
}

/* FEATURES_OK only for exactly what was offered. */
static void
status_write(struct vgpu_dev *vg, uint32_t v)
{
	if (v == 0) {
		vgpu_reset(vg);
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (vg->drv_feat[0] != feat_lo(vg) ||
	    vg->drv_feat[1] != VF_VERSION_1)) {
		v &= ~VIRTIO_S_FEATURES_OK;
		refuse(vg, VGPU_SAID_FEAT, "features not offered");
	}
	vg->status = v | (vg->status & VIRTIO_S_NEEDS_RESET);
}

/*
 * Config space: events_read 0; one scanout and no capset on the no-GPU
 * path, none and one on a 3D path.
 */
static uint32_t
mmio_read(struct vgpu_dev *vg, uint64_t off)
{
	const struct vq	*q = vg->queue_sel < VGPU_NQUEUES ?
	    &vg->q[vg->queue_sel] : NULL;
	int		 hv;

	/* The host-visible region, on a 3D path only, is region 1. */
	hv = vg->path != VGPU_PATH_NONE && vg->shm_sel == VGPU_SHM_HOST_VISIBLE;
	switch (off) {
	case R_MAGIC:
		return (VMMIO_MAGIC);
	case R_VERSION:
		return (VMMIO_VERSION);
	case R_DEVICE_ID:
		return (VMMIO_ID_GPU);
	case R_VENDOR_ID:
		return (VGPU_VENDOR);
	case R_DEV_FEAT:
		if (vg->dev_feat_sel == 0)
			return (feat_lo(vg));
		return (vg->dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case R_QUEUE_NUM_MAX:
		return (q != NULL ? VGPU_QUEUE_MAX : 0);
	case R_QUEUE_READY:
		return (q != NULL ? q->ready : 0);
	case R_INT_STATUS:
		return (vg->isr);
	case R_STATUS:
		return (vg->status | (vg->dead ? VIRTIO_S_NEEDS_RESET : 0));
	case R_CONFIG + VGPU_CFG_NUM_SCANOUTS:
		return (vg->path == VGPU_PATH_NONE ? 1 : 0);
	case R_CONFIG + VGPU_CFG_NUM_CAPSETS:
		return (vg->path == VGPU_PATH_NONE ? 0 : 1);
	/*
	 * Any other region: ~0, as the spec says.  A length of 0 would be a
	 * region of no bytes at address 0, which the guest's driver fails
	 * to reserve, and it would not load.
	 */
	case R_SHM_LEN_LO:
		return (hv ? (uint32_t)VGPU_HV_SIZE : 0xffffffffU);
	case R_SHM_LEN_HI:
		return (hv ? (uint32_t)(VGPU_HV_SIZE >> 32) : 0xffffffffU);
	case R_SHM_BASE_LO:
		return (hv ? (uint32_t)VG_HV(vg) : 0xffffffffU);
	case R_SHM_BASE_HI:
		return (hv ? (uint32_t)(VG_HV(vg) >> 32) : 0xffffffffU);
	default:
		return (0);
	}
}

static void
mmio_write(struct vgpu_dev *vg, struct vm *vm, uint64_t off, uint32_t v)
{
	struct vq	*q = vg->queue_sel < VGPU_NQUEUES ?
	    &vg->q[vg->queue_sel] : NULL;

	switch (off) {
	case R_DEV_FEAT_SEL:
		vg->dev_feat_sel = v;
		break;
	case R_DRV_FEAT_SEL:
		vg->drv_feat_sel = v;
		break;
	case R_DRV_FEAT:
		if (vg->drv_feat_sel < VF_WORDS)
			vg->drv_feat[vg->drv_feat_sel] = v;
		break;
	case R_QUEUE_SEL:
		vg->queue_sel = v;
		break;
	case R_SHM_SEL:
		vg->shm_sel = v;
		break;
	case R_QUEUE_NOTIFY:
		if (v < VGPU_NQUEUES)
			queue_drain(vg, vm, (int)v);
		break;
	case R_INT_ACK:
		vg->isr &= ~v;
		if (vg->isr == 0)
			vq_irq(vm, VG_IRQ(vg), 0);
		break;
	case R_STATUS:
		status_write(vg, v);
		break;
	case R_QUEUE_NUM:
	case R_QUEUE_READY:
	case R_QUEUE_DESC_LO:
	case R_QUEUE_DESC_HI:
	case R_QUEUE_DRV_LO:
	case R_QUEUE_DRV_HI:
	case R_QUEUE_DEV_LO:
	case R_QUEUE_DEV_HI:
		if (q != NULL)
			vq_queue_write(vm, q, off, v, VGPU_QUEUE_MAX,
			    &vg->status, "virtio-gpu");
		break;
	default:
		/* events_clear: no event is ever set. */
		break;
	}
}

/* Each instance's number, lock and descriptors, -1 none; once. */
static void
vgs_init(void)
{
	struct vgpu_dev	*vg;
	int		 n;

	if (vgs_set)
		return;
	for (n = 0; n < VGPU_DEVS; n++) {
		vg = &vgs[n];
		vg->n = n;
		(void)pthread_mutex_init(&vg->mtx, NULL);
		vg->fd = vg->efd = vg->vm_fd = -1;
		vg->wake[0] = vg->wake[1] = -1;
	}
	vgs_set = 1;
}

/*
 * An MMIO exit: 1 inside an instance's window and handled, 0 not ours.
 * The windows are back to back (decision 36): the address names the
 * instance, and only its lock is taken.
 */
int
vgpu_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
    int is_write)
{
	struct vgpu_dev	*vg;
	uint64_t	 off;
	uint32_t	 v;

	if (addr < VGPU_MMIO_BASE || addr >= VGPU_N_MMIO(VGPU_DEVS))
		return (0);
	off = addr - VGPU_MMIO_BASE;
	vg = &vgs[off / VGPU_MMIO_SIZE];
	off %= VGPU_MMIO_SIZE;
	if (!vg->enabled)
		return (0);
	if (len > VMM_MMIO_DATA_MAX)
		return (1);
	(void)pthread_mutex_lock(&vg->mtx);
	if (is_write) {
		if (len == sizeof(v)) {
			memcpy(&v, data, sizeof(v));
			mmio_write(vg, vm, off, v);
		}
	} else {
		memset(data, 0, len);
		if (len == sizeof(v)) {
			v = mmio_read(vg, off);
			memcpy(data, &v, sizeof(v));
		}
	}
	(void)pthread_mutex_unlock(&vg->mtx);
	return (1);
}

/* An instance's state for path p, before its setup exchange. */
static void
dev_init(struct vgpu_dev *vg, struct vm *vm, int p)
{
	vg->vm = vm;
	vg->path = p;
	vg->dead = 0;
	vg->stop = 0;
	vg->seq = 0;
	vg->shead = vg->stail = 0;
	vg->said = 0;
	vg->refused = 0;
	vg->vm_fd = vm->vm_fd;
	if (p != VGPU_PATH_NONE) {
		memset(vg->ctx, 0, sizeof(vg->ctx));
		vg->ctx_gen = 0;
		memset(vg->bidx, 0, sizeof(vg->bidx));
		memset(vg->hold, 0, sizeof(vg->hold));
		memset(vg->map, 0, sizeof(vg->map));
		vg->nhold = 0;
		vg->nblob = 0;
	}
}

/*
 * An instance on a 3D path, its setup done: its wake pipe and io
 * thread.  0, or -1 with -R and -E still the caller's.
 */
static int
dev_io(struct vgpu_dev *vg)
{
	int	rv;

	if (pipe2(vg->wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		warn("vgpu: pipe");
		vg->wake[0] = vg->wake[1] = -1;
		vg->fd = vg->efd = -1;
		return (-1);
	}
	if ((rv = vm_io_thread(&vg->thread, io_thread, vg)) != 0) {
		warnx("vgpu: pthread_create: %s", strerror(rv));
		close_fd(&vg->wake[0]);
		close_fd(&vg->wake[1]);
		vg->fd = vg->efd = -1;
		return (-1);
	}
	vg->io = 1;
	return (0);
}

/*
 * The seccomp filter refuses mmap: a scatter table grown later must
 * come from the heap's brk arena, as the share pins it.
 */
static void
heap_brk(void)
{
	(void)mallopt(M_MMAP_MAX, 0);
	(void)mallopt(M_ARENA_MAX, 1);
}

/*
 * -G: the path the monitor named, and -R, fd, the socket to vmm-gfx,
 * which the 3D paths need and "none" takes none of, and -E, efd, the end
 * pipe's write end, which a 3D path may take (-1 none).  "none" needs the
 * window: the flush has nowhere else to go, and a 3D path that falls
 * through to it goes there too.  A 3D path's setup exchange and io
 * thread come here, before the filter; the stop and kick signals belong
 * to the vcpu thread, so they are blocked around the create.  0, the
 * device on its path or fallen through, -R and -E then closed; -1, with
 * fd and efd still the caller's.  A client's device is instance 0.
 */
int
vgpu_start(struct vm *vm, const char *path, int fd, int efd)
{
	struct vgpu_dev	*vg = &vgs[0];
	int		 p, rv;

	if (strcmp(path, "none") == 0)
		p = VGPU_PATH_NONE;
	else if (strcmp(path, "nctx") == 0)
		p = VGPU_PATH_NCTX;
	else if (strcmp(path, "venus") == 0)
		p = VGPU_PATH_VENUS;
	else {
		warnx("vgpu: path %s: not none, nctx or venus", path);
		return (-1);
	}
	if ((p == VGPU_PATH_NONE) != (fd < 0) ||
	    (p == VGPU_PATH_NONE && efd >= 0)) {
		warnx("vgpu: path %s: %s", path, fd < 0 && efd < 0 ?
		    "needs -R, the socket to vmm-gfx" : "takes no -R or -E");
		return (-1);
	}
	if (vm->fb == NULL || vm->fb == MAP_FAILED || vm->fb_size == 0) {
		warnx("vgpu: no pixel window to flush into");
		return (-1);
	}
	vgpu_stop();	/* and vgs_init */
	heap_brk();
	dev_init(vg, vm, p);
	if (p != VGPU_PATH_NONE) {
		if (gfx_hello(vg, fd, p == VGPU_PATH_NCTX ? VGPU_CAPSET_DRM :
		    VGPU_CAPSET_VENUS) < 0)
			return (-1);
		rv = gfx_capset(vg, fd, p == VGPU_PATH_NCTX ?
		    VGPU_CAPSET_DRM : VGPU_CAPSET_VENUS,
		    now_ms() + VGPU_SETUP_MS);
		if (rv > 0) {
			warnx("vgpu: vmm-gfx failed at setup; the GPU device "
			    "offers no GPU");
			(void)close(fd);
			if (efd >= 0)
				(void)close(efd);
			vg->path = p = VGPU_PATH_NONE;
		} else {
			vg->fd = fd;
			vg->efd = efd;
		}
	}
	vgpu_reset(vg);
	if (p != VGPU_PATH_NONE && dev_io(vg) != 0)
		return (-1);
	vg->enabled = 1;
	return (0);
}

/*
 * -Y: the gfx VM's slots' devices (doc/design-gfx-vm.md, decisions 33
 * and 35), instance n slot n + 1's, each on the native context path to
 * its dom0 vmm-gfx: rfd[n] its socket, efd[n] its end pipe; ffd[n], its
 * frame channel, checked here and then the trunk's (vcon_frames,
 * decision 41).  No scanout, no 2D, no pixel
 * window.  Every HELLO goes first, then the CAPSETs are waited for to
 * one deadline: four slow vmm-gfx cost 5 seconds, not 20.  A slot whose
 * vmm-gfx fails there is dead, its descriptors closed: its guest driver
 * finds NEEDS_RESET, and it never falls back to 2D.  0, every device on
 * its path or dead, the descriptors then the devices'; -1, a socket the
 * monitor never makes or no thread, said: the caller exits, the slots
 * before the one that failed holding theirs.
 */
int
vgpu_slots_start(struct vm *vm, const int *rfd, const int *ffd,
    const int *efd)
{
	struct vgpu_dev	*vg;
	uint64_t	 end;
	int		 n, rv[VGPU_DEVS];

	vgpu_stop();	/* and vgs_init */
	heap_brk();
	for (n = 0; n < VGPU_DEVS; n++) {
		vg = &vgs[n];
		dev_init(vg, vm, VGPU_PATH_NCTX);
		vg->slot = 1;
		if (!net_sock_ok(ffd[n], 1)) {
			warnx("vgpu: -Y %d: frame channel %d is not a "
			    "connected SOCK_SEQPACKET socket that takes "
			    "descriptors", n + 1, ffd[n]);
			return (-1);
		}
		if ((rv[n] = gfx_hello(vg, rfd[n], VGPU_CAPSET_DRM)) < 0)
			return (-1);
	}
	end = now_ms() + VGPU_SETUP_MS;
	for (n = 0; n < VGPU_DEVS; n++)
		if (rv[n] == 0)
			rv[n] = gfx_capset(&vgs[n], rfd[n], VGPU_CAPSET_DRM,
			    end);
	for (n = 0; n < VGPU_DEVS; n++) {
		vg = &vgs[n];
		vg->fd = rfd[n];
		vg->efd = efd[n];
		vgpu_reset(vg);
		if (rv[n] != 0) {
			warnx("vgpu: slot %d: vmm-gfx failed at setup; its "
			    "device is dead", n + 1);
			close_fd(&vg->fd);
			close_fd(&vg->efd);
			vg->dead = 1;
		} else if (dev_io(vg) != 0)
			return (-1);
		vg->enabled = 1;
	}
	return (0);
}

/*
 * The host-visible region's address space, for one instance, at *hvp:
 * 8 GiB that nothing maps, between two PROT_NONE guard pages, its base
 * VGPU_HV_ALIGN-aligned as VGPU_HV_BASE is, so a memslot of a mapping can
 * take large pages.  Made from one PROT_NONE mapping with room to align,
 * whose middle and slack are unmapped, so the guards are what is left.
 * 0, or -1 said.
 */
static int
hv_make(uint8_t **hvp)
{
	uint8_t		*p, *hv;
	size_t		 pg, len, lo, hi;

	pg = (size_t)sysconf(_SC_PAGESIZE);
	len = VGPU_HV_SIZE + 2 * pg + VGPU_HV_ALIGN;
	p = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS |
	    MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) {
		warn("vgpu: the host-visible region's address space");
		return (-1);
	}
	hv = (uint8_t *)(((uintptr_t)p + pg + VGPU_HV_ALIGN - 1) &
	    ~(uintptr_t)(VGPU_HV_ALIGN - 1));
	lo = (size_t)(hv - pg - p);
	hi = len - lo - VGPU_HV_SIZE - 2 * pg;
	if ((lo != 0 && munmap(p, lo) != 0) ||
	    munmap(hv, VGPU_HV_SIZE) != 0 || (hi != 0 &&
	    munmap(hv + VGPU_HV_SIZE + pg, hi) != 0)) {
		warn("vgpu: the host-visible region's address space");
		(void)munmap(p, len);
		return (-1);
	}
	*hvp = hv;
	return (0);
}

/*
 * Each served instance's region, last before the filter, once a process:
 * after the filter nothing else in the VMM maps memory, and the heap's
 * brk, which grows up until it meets a mapping, stops at a low guard.
 * Last, so no thread's stack lands in one.  Each served instance's -R
 * number into gfx[], for the filter's tail; an instance serves no 3D path
 * on the no-GPU path and when it has ended (decision 7).  How many, or -1
 * when an address space is not there to have, said.
 */
int
vgpu_region(int *gfx)
{
	struct vgpu_dev	*vg;
	int		 n, ng = 0, rv = 0;

	vgs_init();
	for (n = 0; n < VGPU_DEVS && rv == 0; n++) {
		vg = &vgs[n];
		(void)pthread_mutex_lock(&vg->mtx);
		if (vg->enabled && vg->path != VGPU_PATH_NONE && !vg->dead &&
		    vg->fd >= 0) {
			if (vg->hv == NULL && hv_make(&vg->hv) != 0)
				rv = -1;
			else
				gfx[ng++] = vg->fd;
		}
		(void)pthread_mutex_unlock(&vg->mtx);
	}
	return (rv != 0 ? -1 : ng);
}

/*
 * Every instance: the io thread stopped and joined, every mapping
 * dropped, the sockets and the end pipe closed, and how many commands
 * were refused said, one line each.
 */
void
vgpu_stop(void)
{
	struct vgpu_dev	*vg;
	int		 n;

	vgs_init();
	for (n = 0; n < VGPU_DEVS; n++) {
		vg = &vgs[n];
		(void)pthread_mutex_lock(&vg->mtx);
		if (vg->enabled && vg->refused != 0 && vg->slot)
			warnx("vgpu: slot %d: %llu refused in all", n + 1,
			    (unsigned long long)vg->refused);
		else if (vg->enabled && vg->refused != 0)
			warnx("vgpu: %llu refused in all",
			    (unsigned long long)vg->refused);
		vg->refused = 0;
		(void)pthread_mutex_unlock(&vg->mtx);
		if (vg->io) {
			(void)pthread_mutex_lock(&vg->mtx);
			vg->stop = 1;
			(void)pthread_mutex_unlock(&vg->mtx);
			io_wake(vg);
			(void)pthread_join(vg->thread, NULL);
			vg->io = 0;
		}
		if (vg->path != VGPU_PATH_NONE)
			maps_drop(vg);
		close_fd(&vg->fd);
		close_fd(&vg->efd);
		close_fd(&vg->wake[0]);
		close_fd(&vg->wake[1]);
		vg->enabled = 0;
		vg->slot = 0;
	}
}

/*
 * The trunk's look at the slots' devices (vmm/vgpu_trunk.h, vgt_ops;
 * doc/design-gfx-vm.md, decision 43), on the console's thread with the
 * trunk's lock held, each device's taken after it.  slot is 1 to
 * VGPU_DEVS, instance slot - 1.  A blob of the table is HOST3D: cmd_blob
 * refuses every other kind.  Both the blob and the context it was made
 * in must be made after the ADD's mark: a blob id names an object of its
 * context in vmm-gfx, so a new resource in a context older than the
 * client could name memory a client before it had.  A G may be larger
 * than the client's MAP: anv puts its compression data behind the memory
 * on Meteor Lake and later (alloc_aux_tt_mem), and the client maps only
 * its own size of it (doc/design-gfx-vm.md, decision 43).
 */
static uint64_t
slot_mark(uint32_t slot)
{
	struct vgpu_dev	*vg = &vgs[slot - 1];
	uint64_t	 made;

	(void)pthread_mutex_lock(&vg->mtx);
	made = vg->made;
	(void)pthread_mutex_unlock(&vg->mtx);
	return (made);
}

static int
slot_gem(uint32_t slot, uint32_t res, uint64_t size,
    uint64_t mark, uint32_t *cache)
{
	struct vgpu_dev		*vg = &vgs[slot - 1];
	struct vgpu_blob	*b;
	int			 rv = -1;

	*cache = 0;
	(void)pthread_mutex_lock(&vg->mtx);
	if (!vg->enabled || !vg->slot || vg->dead)
		rv = -2;
	else if ((b = blob_find(vg, res, NULL)) != NULL && b->born > mark &&
	    b->cborn > mark && b->size >= size &&
	    (b->flags & VGPU_BLOB_FLAG_MAPPABLE) != 0) {
		rv = b->made ? 0 : 1;
		if (b->map != 0 && vg->map[b->map - 1].state == VGPU_MAP_LIVE)
			*cache = vg->map[b->map - 1].cache;
	}
	(void)pthread_mutex_unlock(&vg->mtx);
	return (rv);
}

/* An EXPORT's G (decision 55): SHAREABLE, of any size. */
static int
slot_exp(uint32_t slot, uint32_t res, uint64_t mark)
{
	struct vgpu_dev		*vg = &vgs[slot - 1];
	struct vgpu_blob	*b;
	int			 rv = -1;

	(void)pthread_mutex_lock(&vg->mtx);
	if (!vg->enabled || !vg->slot || vg->dead)
		rv = -2;
	else if ((b = blob_find(vg, res, NULL)) != NULL && b->born > mark &&
	    b->cborn > mark && (b->flags & VGPU_BLOB_FLAG_SHAREABLE) != 0)
		rv = b->made ? 0 : 1;
	(void)pthread_mutex_unlock(&vg->mtx);
	return (rv);
}

static const struct vgt_ops	slot_ops = {
	.mark = slot_mark,
	.gem = slot_gem,
	.exp = slot_exp,
};

const struct vgt_ops *
vgpu_slot_ops(void)
{
	return (&slot_ops);
}
