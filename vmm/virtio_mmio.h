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
 * virtio-mmio (spec 4.2.2) and split virtqueue (spec 2.7) constants,
 * shared by the device model and the test that plays its driver.
 * Only what we use.
 */

#ifndef _VIRTIO_MMIO_H_
#define _VIRTIO_MMIO_H_

#include <stddef.h>
#include <stdint.h>

/* Register block, 32-bit accesses only. */
#define R_MAGIC		0x000	/* "virt" */
#define R_VERSION	0x004	/* 2 */
#define R_DEVICE_ID	0x008	/* 3 = console */
#define R_VENDOR_ID	0x00c
#define R_DEV_FEAT	0x010
#define R_DEV_FEAT_SEL	0x014
#define R_DRV_FEAT	0x020
#define R_DRV_FEAT_SEL	0x024
#define R_QUEUE_SEL	0x030
#define R_QUEUE_NUM_MAX	0x034
#define R_QUEUE_NUM	0x038
#define R_QUEUE_READY	0x044
#define R_QUEUE_NOTIFY	0x050
#define R_INT_STATUS	0x060
#define R_INT_ACK	0x064
#define R_STATUS	0x070
#define R_QUEUE_DESC_LO	0x080
#define R_QUEUE_DESC_HI	0x084
#define R_QUEUE_DRV_LO	0x090
#define R_QUEUE_DRV_HI	0x094
#define R_QUEUE_DEV_LO	0x0a0
#define R_QUEUE_DEV_HI	0x0a4
#define R_CONFIG_GEN	0x0fc
#define R_CONFIG	0x100	/* device config space starts here */

#define VMMIO_MAGIC	0x74726976
#define VMMIO_VERSION	2
#define VMMIO_ID_NET	1	/* virtio-net (network) */
#define VMMIO_ID_BLOCK	2
#define VMMIO_ID_CONSOLE	3
#define VMMIO_ID_BALLOON	5	/* virtio-balloon (memory balloon) */
#define VMMIO_ID_FS	26	/* virtio-fs (shared filesystem) */

#define VF_VERSION_1	(1U << 0)	/* feature bit 32, high word */

#define VIRTIO_S_ACKNOWLEDGE	1
#define VIRTIO_S_DRIVER		2
#define VIRTIO_S_DRIVER_OK	4
#define VIRTIO_S_FEATURES_OK	8
#define VIRTIO_S_NEEDS_RESET	0x40
#define INT_VRING		0x1	/* used-buffer notification */
#define INT_CONFIG		0x2	/* the device's config changed */
#define AVAIL_F_NO_INTERRUPT	1	/* driver: skip the used irq */

/* Split virtqueue descriptor (spec 2.7.5). */
struct vring_desc {
	uint64_t	addr;
	uint32_t	len;
	uint16_t	flags;
	uint16_t	next;
};
#define DESC_F_NEXT	1
#define DESC_F_WRITE	2
#define DESC_F_INDIRECT	4	/* never offered; a descriptor that lies */

/* Used ring element (spec 2.7.8). */
struct vring_used_elem {
	uint32_t	id;
	uint32_t	len;
};

/*
 * virtio-console device class (spec 5.3), MULTIPORT: the feature bit,
 * the config field the driver reads, and the control-queue protocol.
 */
#define VCON_F_MULTIPORT	(1U << 1)	/* feature bit 1, low word */
#define VCON_CFG_MAX_PORTS	4	/* u32 max_nr_ports, from R_CONFIG */

struct vcon_ctl {
	uint32_t	id;		/* port number */
	uint16_t	event;
	uint16_t	value;
};
#define VCON_CTL_DEVICE_READY	0	/* guest: driver is up */
#define VCON_CTL_PORT_ADD	1	/* host: the port exists */
#define VCON_CTL_PORT_READY	3	/* guest: port set up */
#define VCON_CTL_CONSOLE_PORT	4	/* host: make it a console (unused) */
#define VCON_CTL_PORT_OPEN	6	/* both: (dis)connected */
#define VCON_CTL_BAD_ID		(~0U)

/*
 * virtio-blk device class (spec 5.2): the features we offer, the
 * config fields the driver reads for them, and the request the
 * driver posts — a 16-byte header, the data, one status byte.
 */
#define VBLK_F_SIZE_MAX		(1U << 1)	/* config size_max holds */
#define VBLK_F_SEG_MAX		(1U << 2)	/* config seg_max holds */
#define VBLK_F_FLUSH		(1U << 9)	/* T_FLUSH is served */
#define VBLK_CFG_CAPACITY	0	/* u64 sectors, from R_CONFIG */
#define VBLK_CFG_SIZE_MAX	8	/* u32 bytes per data buffer */
#define VBLK_CFG_SEG_MAX	12	/* u32 data buffers per request */

struct virtio_blk_req {
	uint32_t	type;
	uint32_t	reserved;
	uint64_t	sector;
};
#define VIRTIO_BLK_T_IN		0
#define VIRTIO_BLK_T_OUT	1
#define VIRTIO_BLK_T_FLUSH	4
#define VIRTIO_BLK_T_GET_ID	8
#define VIRTIO_BLK_S_OK		0
#define VIRTIO_BLK_S_IOERR	1
#define VIRTIO_BLK_S_UNSUPP	2

/*
 * virtio-balloon device class (spec 5.5): we offer only free page
 * reporting -- the guest hands back pages it is not using and the host
 * discards them, with no host-driven inflate/deflate (that is the
 * forced cap we deliberately do not want).  With only PAGE_REPORTING
 * negotiated the Linux driver still creates the inflate and deflate
 * queues, so there are three: inflate 0, deflate 1, reporting 2; only
 * the reporting queue ever carries work, since num_pages is zero.  The
 * config space is num_pages then actual, each a u32; the driver reads
 * num_pages (the balloon target, always 0 here) and writes actual.
 */
#define VBAL_F_PAGE_REPORTING	(1U << 5)	/* feature bit 5, low word */
#define VBAL_CFG_NUM_PAGES	0	/* u32 target, from R_CONFIG */
#define VBAL_CFG_ACTUAL		4	/* u32 the driver writes back */

/*
 * virtio-fs device class (spec 5.11): the config space is the mount
 * tag, a fixed 36-byte UTF-8 field NUL-padded, then the request-queue
 * count.  The device offers no feature bits of its own; only the
 * VERSION_1 high-word bit.  Queue 0 is hiprio (FORGET/INTERRUPT), the
 * rest are request queues; we model exactly one request queue.
 */
#define VFS_CFG_TAG		0	/* char tag[36], from R_CONFIG */
#define VFS_CFG_TAG_LEN		36
#define VFS_CFG_NUM_QUEUES	36	/* u32 num_request_queues */

/*
 * virtio-net device class (spec 5.1): queue 0 is receive, queue 1 is
 * transmit.  We offer one feature of our own, MAC (the config mac[6] is
 * valid; the uplink a second, STATUS, below), plus the VERSION_1
 * high-word bit -- no checksum offload, no GSO, no control queue, no
 * mergeable rx buffers.  Under VERSION_1 every packet on both queues is
 * prefixed by a 12-byte virtio_net_hdr; with no offloads its only live
 * field is num_buffers, which is 1.
 */
#define VNET_F_MAC		(1U << 5)	/* config mac[6] is valid */
#define VNET_RXQ		0		/* receiveq, host to guest */
#define VNET_TXQ		1		/* transmitq, guest to host */
#define VNET_NQUEUES		2
#define VNET_HDR_LEN		12		/* virtio_net_hdr, VERSION_1 */
#define VNET_HDR_NUM_BUFFERS	10		/* u16 num_buffers, in the hdr */
#define VNET_CFG_MAC		0		/* u8 mac[6], from R_CONFIG */
#define VNET_CFG_MAC_LEN	6
/*
 * The uplink alone offers STATUS: the config's u16 status after
 * mac[6], its one live bit LINK_UP -- the uplink's carrier, which the
 * monitor sends; a change raises a config interrupt.
 */
#define VNET_F_STATUS		(1U << 16)	/* config status is valid */
#define VNET_CFG_STATUS		6		/* u16 status, little-endian */
#define VNET_S_LINK_UP		1

/*
 * Split ring layout (spec 2.7.6, 2.7.8) as byte offsets from each
 * ring's base, defined once so device and test agree to the byte.
 * The *_SIZE forms include the trailing used_event / avail_event.
 */
#define VRING_DESC_SIZE(n)	((n) * sizeof(struct vring_desc))
#define VRING_AVAIL_FLAGS	0
#define VRING_AVAIL_IDX		2
#define VRING_AVAIL_RING(i)	(4 + 2 * (uint64_t)(i))
#define VRING_AVAIL_SIZE(n)	(6 + 2 * (uint64_t)(n))
#define VRING_USED_IDX		2
#define VRING_USED_ELEM(i)	(4 + 8 * (uint64_t)(i))
#define VRING_USED_SIZE(n)	(6 + 8 * (uint64_t)(n))
#define VRING_DESC_ALIGN	16
#define VRING_AVAIL_ALIGN	2
#define VRING_USED_ALIGN	4

#endif
