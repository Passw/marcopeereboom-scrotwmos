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
 * vgpu_trunk -- the gfx VM's trunk (doc/design-gfx-vm.md, "The gfx VM's
 * VMM: ports and the trunk"), one header for the gfx VM's VMM, its
 * agent, the monitor and the tests, beside vmm/vgpu_wire.h and in its
 * form.
 *
 * The gfx VM serves up to GFXVM_SLOTS client VMs.  Each client's VMM
 * has the wire of vmm/vgpu_wire.h, as with vmm-gfx in dom0; its other
 * end, the port, is the gfx VM's VMM's.  The VMM relays each port's
 * messages over one byte stream into the gfx VM, the trunk, port 2 of
 * its virtio-console (/dev/vport0p2), as records:
 *
 *	tag word (u32) | length (u32) | one message of that length
 *
 * The tag word's top 2 bits are the message's channel: the wire, the
 * frame channel, or the trunk's own messages (decision 13); its low 30
 * bits the tag.  The VMM gives each ADD a new tag, the slot's
 * generation times GFXVM_SLOTS plus the slot less 1, so a tag's slot is
 * one modulo and no tag comes twice in a gfx VM's life (decision 22).
 * Each message keeps its own vgw_hdr, exactly as its sender wrote it.
 *
 * The VMM checks every record from the gfx VM.  A header it cannot
 * trust -- a length of 0 or past VGT_MSG_MAX -- ends the whole trunk at
 * once: the stream's next record no longer has a known start.  A record
 * well framed but bad in content closes its port alone, and is a strike:
 * the GFXVM_STRIKES'th ends the trunk.  A record of a tag the slot no
 * longer has (an older one), or of a port closed before its DEL, is an
 * honest race and dropped, no strike.  One of a tag never given is bad
 * content.
 *
 * The trunk's own messages take vgw_hdr's shape, in a type space of
 * their own.  ADD and DEL are the VMM's, to the agent: ADD before any
 * record of its tag, DEL after the VMM closed the port (decision 14).
 * END is the agent's: that tag's vmm-gfx ended, and the VMM closes the
 * port.  MAP_REPLY and EXPORT_REPLY of a kind name a client's memory;
 * this code knows no kind, so each is bad content.
 *
 * The control socket, -W: the monitor's records to the VMM, one a
 * SEQPACKET message, as the net VM's trunk's (lib/libsession/
 * net_switch.h).  ADD names the slot and the client's guest RAM, with
 * its cpu.max (decision 28), with the port's descriptor, and the
 * client's frame channel end or none;
 * DEL names the slot.  There is no reply: an ADD the VMM refuses is
 * known from its log.  The two ends ship in one release, so the record
 * has no version.
 *
 * Little-endian, uint32_t and uint64_t only, every field naturally
 * aligned; the sizes are asserted below.
 */

#ifndef _VGPU_TRUNK_H_
#define _VGPU_TRUNK_H_

#include "vmm/vgpu_wire.h"

#include <sys/types.h>
#include <sys/uio.h>

#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The clients of the gfx VM: four 8 GiB host-visible regions fit. */
#define GFXVM_SLOTS		4

/* The tag word: the channel above, the tag below. */
#define VGT_CHAN_SHIFT		30
#define VGT_TAG_MASK		((1U << VGT_CHAN_SHIFT) - 1)
#define VGT_CHAN_WIRE		0U	/* a vgpu_wire.h message */
#define VGT_CHAN_FRAME		1U	/* a vgpu_frame.h message */
#define VGT_CHAN_TRUNK		2U	/* a trunk message, below */
#define VGT_CHAN_BAD		3U	/* none: bad content */
#define VGT_WORD(chan, tag)	((uint32_t)(chan) << VGT_CHAN_SHIFT | (tag))

_Static_assert(GFXVM_SLOTS <= VGT_TAG_MASK,
    "the slots do not fit the tag word");

/* A record's message, at most: the longest the wire carries. */
#define VGT_MSG_MAX		(VGW_READ_GFX - 1)

struct vgt_hdr {
	uint32_t	word;		/* channel and tag */
	uint32_t	len;		/* the message's, 1 to VGT_MSG_MAX */
};

#define VGT_REC_MAX		(sizeof(struct vgt_hdr) + VGT_MSG_MAX)

/* The trunk's messages. */
#define VGT_ADD			1	/* VMM: a client in the slot */
#define VGT_DEL			2	/* VMM: the client is gone */
#define VGT_END			3	/* agent: the tag's vmm-gfx ended */
#define VGT_MAP_REPLY		4	/* agent: a MAP's memory, by kind */
#define VGT_EXPORT_REPLY	5	/* agent: an EXPORT's buffer, by kind */

/*
 * ADD: the slot, 1 to GFXVM_SLOTS; the client's cpu.max, percent of one
 * CPU, 0 for none (decision 28); the client's guest RAM.
 */
struct vgt_add {
	struct vgw_hdr	hdr;
	uint32_t	slot;
	uint32_t	cpu;
	uint64_t	ram;
};

/* DEL and END: the record's tag says whose. */
struct vgt_end {
	struct vgw_hdr	hdr;
};

/*
 * MAP_REPLY and EXPORT_REPLY begin with the kind of what they name;
 * each kind's fields follow.  None is known yet.
 */
struct vgt_kind {
	struct vgw_hdr	hdr;
	uint32_t	kind;
	uint32_t	pad;
};

/* The control socket's record, -W. */
#define VGT_CTL_ADD		1	/* wire end, frame end or none */
#define VGT_CTL_DEL		2	/* no descriptor */

struct vgt_ctl {
	uint32_t	op;
	uint32_t	slot;		/* 1 to GFXVM_SLOTS */
	uint64_t	ram;		/* ADD: the client's guest RAM, bytes */
	uint32_t	cpu;		/* ADD: its cpu.max, percent, 0 none */
	uint32_t	pad;
};

/* A client's cpu.max at most, as the monitor's: 100 CPUs. */
#define GFXVM_CPU_MAX_PCT	10000
/* A slot's host-visible region, as each client's (vmm/vmm.h VGPU_HV_SIZE). */
#define GFXVM_SLOT_HV		(8ULL << 30)

_Static_assert(sizeof(struct vgt_hdr) == 8 &&
    sizeof(struct vgt_add) == 32 &&
    sizeof(struct vgt_end) == 16 &&
    sizeof(struct vgt_kind) == 24 &&
    sizeof(struct vgt_ctl) == 24,
    "a vgpu_trunk record is not its documented length");

/*
 * A trunk message of n bytes as read: the read's length and the length
 * field agree, ADD, DEL and END are exactly their size, and a MAP_REPLY
 * or EXPORT_REPLY holds its kind.  Its type, or 0.
 */
static inline uint32_t
vgt_check(const uint8_t *buf, size_t n)
{
	struct vgw_hdr	h;

	if (n < sizeof(h))
		return (0);
	memcpy(&h, buf, sizeof(h));
	if (h.len != n)
		return (0);
	switch (h.type) {
	case VGT_ADD:
		return (n == sizeof(struct vgt_add) ? h.type : 0);
	case VGT_DEL:
	case VGT_END:
		return (n == sizeof(struct vgt_end) ? h.type : 0);
	case VGT_MAP_REPLY:
	case VGT_EXPORT_REPLY:
		return (n >= sizeof(struct vgt_kind) ? h.type : 0);
	default:
		return (0);
	}
}

/* The types a client's VMM sends: what a port, and so the agent, carries. */
static inline int
vgt_client_type(uint32_t type)
{
	switch (type) {
	case VGW_HELLO:
	case VGW_CTX_CREATE:
	case VGW_CTX_DESTROY:
	case VGW_CTX_RES:
	case VGW_BLOB_CREATE:
	case VGW_RES_UNREF:
	case VGW_SUBMIT:
	case VGW_FENCE:
	case VGW_MAP:
		return (1);
	default:
		return (0);
	}
}

/*
 * The bad-content records before the trunk ends, in a gfx VM's life
 * (doc/design-gfx-vm.md, "The trunk").
 */
#define GFXVM_STRIKES		3

/*
 * A port's byte bucket, port to trunk (decision 20): the trunk's own
 * saturated rate, so one client alone never waits on it, and a burst
 * of 16 ms of it.  Measured on an Intel Core Ultra 7 165H (Linux
 * 7.2.10 host, guest-std 7.2.9) with the bucket off,
 * regress/trunk_bench's fair leg (test_vm_trunk.sh): four ports
 * flooding SUBMIT pieces moved 2940 MB/s in all.  The measure sets it again
 * from M3's peak.
 */
#define GFXVM_PORT_RATE		2900000000ULL	/* bytes a second */
#define GFXVM_PORT_BURST	(GFXVM_PORT_RATE * 16 / 1000)
/* What a record costs its bucket at least, as the switch's frames. */
#define GFXVM_CHARGE_MIN	64

_Static_assert(GFXVM_PORT_BURST >= VGW_READ_GFX,
    "a port's burst does not hold the longest record");

/*
 * A port's send buffer, trunk to port, which the monitor sets on the
 * VMM's end (SO_SNDBUFFORCE): a client holds at most VGW_HOLD_MAX
 * chains, each answered by one message of at most a fence's size, and
 * one CAPSET; GFXVM_MSG_COST bytes for each, the kernel's own cost of a
 * queued message, above it.  So an honest client never fills its port,
 * however slow its thread; one that does broke the protocol, and the
 * VMM closes the port.
 */
#define GFXVM_MSG_COST		1024
#define GFXVM_PORT_SNDBUF						\
	(VGW_HOLD_MAX * (sizeof(struct vgw_fence) + GFXVM_MSG_COST) +	\
	    sizeof(struct vgw_capset) + VGW_CAPSET_MAX + GFXVM_MSG_COST)

/*
 * The VMM's side, vmm/vgfx_trunk.c: the ports, their buckets, the
 * stream's parser.  Not thread-safe: the caller holds its own lock.
 * Time is the caller's CLOCK_MONOTONIC, nanoseconds.
 */
struct vgt_stats {
	uint64_t	up_msgs;	/* port to trunk */
	uint64_t	up_bytes;
	uint64_t	down_msgs;	/* trunk to port */
	uint64_t	down_bytes;
	uint64_t	dropped;	/* honest races: an older tag, closed */
};

struct vgt_port {
	int			fd;	/* -1: closed, or no client */
	int			live;	/* added, not deleted: tag is current */
	int			polled;
	uint32_t		tag;
	uint32_t		gen;	/* the slot's next generation */
	uint32_t		maps;	/* MAPs that wait for a MAP_REPLY */
	uint64_t		cookie;
	int64_t			tokens;
	uint64_t		stamp;
	struct vgt_stats	st;
};

/* A trunk message the VMM owes the agent: ADD or DEL. */
struct vgt_out {
	uint32_t	type;
	uint32_t	tag;
	uint32_t	slot;
	uint32_t	cpu;
	uint64_t	ram;
};

struct vgt_trunk {
	struct vgt_port	port[GFXVM_SLOTS];
	uint64_t	rate;
	uint64_t	burst;
	unsigned	next;		/* round robin */
	int		strikes;
	int		ended;		/* the trunk is over: the gfx VM ends */
	unsigned	closed;		/* ports closed: a poll may still hold one */
	/* At most a DEL and an ADD a slot: DEL cancels its own ADD. */
	struct vgt_out	out[2 * GFXVM_SLOTS];
	unsigned	nout;
	/* The gfx VM's stream: the record being read. */
	uint32_t	got;
	struct vgt_hdr	hdr;
	uint8_t		msg[VGT_MSG_MAX];
};

void	vgt_init(struct vgt_trunk *t, uint64_t rate, uint64_t burst);
void	vgt_close(struct vgt_trunk *t);
/*
 * One record from the monitor on ctl.  0 when it was taken, *slot the
 * slot it named; -1 with errno: EAGAIN none waiting; ENOTCONN the
 * monitor is gone; EPROTO a record of another shape (the two binaries
 * disagree); EINVAL a slot out of range, a RAM of 0, a cpu.max past
 * GFXVM_CPU_MAX_PCT, a descriptor not a connected SOCK_SEQPACKET that
 * takes none, two copies of one socket, or one already a port; EEXIST
 * a slot in use; ENOENT a DEL of a slot not in use; EOPNOTSUPP a frame
 * channel end (decision 15); EOVERFLOW the slot's tags
 * spent.  A refused ADD's descriptors closed.
 */
int	vgt_ctl(struct vgt_trunk *t, int ctl, uint64_t now, uint32_t *slot);
/* The monitor's: one record onto ctl, with up to two descriptors. */
int	vgt_ctl_send(int ctl, const struct vgt_ctl *rec, int wire, int frame);
/*
 * The ports to poll: each open port with tokens, when up_ready (the
 * trunk has room for VGT_REC_MAX), into pfd[GFXVM_SLOTS].  The poll's
 * timeout: -1, or the ms until the first starved port has a token.
 */
int	vgt_poll(struct vgt_trunk *t, struct pollfd *pfd, int up_ready,
	    uint64_t now);
/* Whether a trunk message waits for the gfx VM. */
int	vgt_pending(const struct vgt_trunk *t);
/*
 * One record into dst, which holds at least VGT_REC_MAX bytes: a trunk
 * message owed first, else the next port by round robin that poll
 * marked.  Its length; 0 when none; -1 with errno EINVAL for a dst too
 * small, EFAULT when the kernel could not write it.
 */
ssize_t	vgt_up(struct vgt_trunk *t, struct pollfd *pfd,
	    const struct iovec *dst, int dstcnt, uint64_t now);
/*
 * The gfx VM's bytes, as they come: each record whole is checked and
 * sent to its port, or dropped.  0, or -1 once the trunk is over.
 */
int	vgt_down(struct vgt_trunk *t, const uint8_t *p, size_t n);
/*
 * The gfx VM's driver reset its device: the stream starts again.  A
 * record it had begun is a header or a message that cannot be read
 * whole, and ends the trunk: -1 then, else 0.
 */
int	vgt_down_reset(struct vgt_trunk *t);

#endif
