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
/* Shared memory regions (spec 4.2.2): a length of ~0 means none. */
#define R_SHM_SEL	0x0ac
#define R_SHM_LEN_LO	0x0b0
#define R_SHM_LEN_HI	0x0b4
#define R_SHM_BASE_LO	0x0b8
#define R_SHM_BASE_HI	0x0bc
#define R_CONFIG_GEN	0x0fc
#define R_CONFIG	0x100	/* device config space starts here */

#define VMMIO_MAGIC	0x74726976
#define VMMIO_VERSION	2
#define VMMIO_ID_NET	1	/* virtio-net (network) */
#define VMMIO_ID_BLOCK	2
#define VMMIO_ID_CONSOLE	3
#define VMMIO_ID_BALLOON	5	/* virtio-balloon (memory balloon) */
#define VMMIO_ID_GPU	16	/* virtio-gpu: 2D, or 3D through vmm-gfx */
#define VMMIO_ID_FS	26	/* virtio-fs (shared filesystem) */

#define VF_INDIRECT_DESC	(1U << 28)	/* a chain in a table, word 0 */
#define VF_VERSION_1	(1U << 0)	/* feature bit 32, high word */
#define VMMIO_FEAT_WORDS	2	/* 64 feature bits, two selectors */

#define VIRTIO_S_ACKNOWLEDGE	1
#define VIRTIO_S_DRIVER		2
#define VIRTIO_S_DRIVER_OK	4
#define VIRTIO_S_FEATURES_OK	8
#define VIRTIO_S_NEEDS_RESET	0x40
#define INT_VRING		0x1	/* used-buffer notification */
#define INT_CONFIG		0x2	/* the device's config changed */
#define AVAIL_F_NO_INTERRUPT	1	/* driver: skip the used irq */
#define USED_F_NO_NOTIFY	1	/* device: skip the kick */

/* Split virtqueue descriptor (spec 2.7.5). */
struct vring_desc {
	uint64_t	addr;
	uint32_t	len;
	uint16_t	flags;
	uint16_t	next;
};
#define DESC_F_NEXT	1
#define DESC_F_WRITE	2
#define DESC_F_INDIRECT	4	/* a table: the disk's head alone (vq_chain) */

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
#define VCON_CTL_CONSOLE_PORT	4	/* host: make it the console, hvc */
#define VCON_CTL_PORT_OPEN	6	/* both: (dis)connected */
#define VCON_CTL_BAD_ID		(~0U)

/*
 * virtio-blk device class (spec 5.2): the features we offer, the
 * config fields the driver reads for them, and the request the
 * driver posts — a 16-byte header, the data, one status byte.
 */
#define VBLK_F_SIZE_MAX		(1U << 1)	/* config size_max holds */
#define VBLK_F_SEG_MAX		(1U << 2)	/* config seg_max holds */
#define VBLK_F_RO		(1U << 5)	/* the disk is read-only */
#define VBLK_F_BLK_SIZE		(1U << 6)	/* config blk_size holds */
#define VBLK_F_FLUSH		(1U << 9)	/* T_FLUSH is served */
#define VBLK_CFG_CAPACITY	0	/* u64 sectors, from R_CONFIG */
#define VBLK_CFG_SIZE_MAX	8	/* u32 bytes per data buffer */
#define VBLK_CFG_SEG_MAX	12	/* u32 data buffers per request */
#define VBLK_CFG_BLK_SIZE	20	/* u32 the logical block's bytes */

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
 * virtio-gpu device class (spec 5.7).  Two queues, control 0 and
 * cursor 1.  The config space is events_read, events_clear,
 * num_scanouts, num_capsets, each a u32.  Every request starts with
 * vgpu_ctrl_hdr; every response is a header, and a few carry more.
 * Little-endian, packed as the spec lays them (no padding the compiler
 * could add: every field is naturally aligned).
 */
#define VGPU_CFG_EVENTS_READ	0
#define VGPU_CFG_EVENTS_CLEAR	4
#define VGPU_CFG_NUM_SCANOUTS	8
#define VGPU_CFG_NUM_CAPSETS	12
#define VGPU_CONTROL_VQ		0
#define VGPU_CURSOR_VQ		1

#define VGPU_F_VIRGL		(1U << 0)
#define VGPU_F_EDID		(1U << 1)
#define VGPU_F_RESOURCE_UUID	(1U << 2)
#define VGPU_F_RESOURCE_BLOB	(1U << 3)
#define VGPU_F_CONTEXT_INIT	(1U << 4)

#define VGPU_CMD_GET_DISPLAY_INFO		0x0100
#define VGPU_CMD_RESOURCE_CREATE_2D		0x0101
#define VGPU_CMD_RESOURCE_UNREF			0x0102
#define VGPU_CMD_SET_SCANOUT			0x0103
#define VGPU_CMD_RESOURCE_FLUSH			0x0104
#define VGPU_CMD_TRANSFER_TO_HOST_2D		0x0105
#define VGPU_CMD_RESOURCE_ATTACH_BACKING	0x0106
#define VGPU_CMD_RESOURCE_DETACH_BACKING	0x0107
#define VGPU_CMD_GET_CAPSET_INFO		0x0108
#define VGPU_CMD_GET_CAPSET			0x0109
#define VGPU_CMD_GET_EDID			0x010a
#define VGPU_CMD_RESOURCE_ASSIGN_UUID		0x010b
#define VGPU_CMD_RESOURCE_CREATE_BLOB		0x010c
#define VGPU_CMD_SET_SCANOUT_BLOB		0x010d
#define VGPU_CMD_CTX_CREATE			0x0200
#define VGPU_CMD_CTX_DESTROY			0x0201
#define VGPU_CMD_CTX_ATTACH_RESOURCE		0x0202
#define VGPU_CMD_CTX_DETACH_RESOURCE		0x0203
#define VGPU_CMD_RESOURCE_CREATE_3D		0x0204
#define VGPU_CMD_TRANSFER_TO_HOST_3D		0x0205
#define VGPU_CMD_TRANSFER_FROM_HOST_3D		0x0206
#define VGPU_CMD_SUBMIT_3D			0x0207
#define VGPU_CMD_RESOURCE_MAP_BLOB		0x0208
#define VGPU_CMD_RESOURCE_UNMAP_BLOB		0x0209
#define VGPU_CMD_UPDATE_CURSOR			0x0300
#define VGPU_CMD_MOVE_CURSOR			0x0301

#define VGPU_RESP_OK_NODATA			0x1100
#define VGPU_RESP_OK_DISPLAY_INFO		0x1101
#define VGPU_RESP_OK_CAPSET_INFO		0x1102
#define VGPU_RESP_OK_CAPSET			0x1103
#define VGPU_RESP_OK_MAP_INFO			0x1106
#define VGPU_RESP_ERR_UNSPEC			0x1200
#define VGPU_RESP_ERR_OUT_OF_MEMORY		0x1201
#define VGPU_RESP_ERR_INVALID_SCANOUT_ID	0x1202
#define VGPU_RESP_ERR_INVALID_RESOURCE_ID	0x1203
#define VGPU_RESP_ERR_INVALID_CONTEXT_ID	0x1204
#define VGPU_RESP_ERR_INVALID_PARAMETER		0x1205

#define VGPU_FLAG_FENCE		(1U << 0)
#define VGPU_FLAG_INFO_RING_IDX	(1U << 1)

/* virtio-gpu's names for XRGB8888 and ARGB8888, as a little-endian guest's. */
#define VGPU_FORMAT_B8G8R8A8	1
#define VGPU_FORMAT_B8G8R8X8	2

#define VGPU_MAX_SCANOUTS	16

/* The capsets a 3D path names; CTX_CREATE's context_init is the id. */
#define VGPU_CAPSET_VENUS	4
#define VGPU_CAPSET_DRM		6

/*
 * A blob's memory: HOST3D is the host's alone; GUEST and HOST3D_GUEST
 * are guest pages, GUEST_VRAM (virglrenderer's, 4) a guest heap.
 */
#define VGPU_BLOB_MEM_GUEST		1
#define VGPU_BLOB_MEM_HOST3D		2
#define VGPU_BLOB_MEM_HOST3D_GUEST	3
#define VGPU_BLOB_MEM_GUEST_VRAM	4
#define VGPU_BLOB_FLAG_MAPPABLE		(1U << 0)
#define VGPU_BLOB_FLAG_SHAREABLE	(1U << 1)
#define VGPU_BLOB_FLAG_CROSS_DEVICE	(1U << 2)

/* The shared memory region the 3D paths declare: host-visible, id 1. */
#define VGPU_SHM_HOST_VISIBLE	1

struct vgpu_ctrl_hdr {
	uint32_t	type;
	uint32_t	flags;
	uint64_t	fence_id;
	uint32_t	ctx_id;
	uint8_t		ring_idx;
	uint8_t		padding[3];
};

struct vgpu_rect {
	uint32_t	x, y, width, height;
};

struct vgpu_resp_display_info {
	struct vgpu_ctrl_hdr	hdr;
	struct {
		struct vgpu_rect	r;
		uint32_t		enabled;
		uint32_t		flags;
	} pmodes[VGPU_MAX_SCANOUTS];
};

struct vgpu_resource_create_2d {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		format;
	uint32_t		width;
	uint32_t		height;
};

struct vgpu_resource_unref {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		padding;
};

struct vgpu_set_scanout {
	struct vgpu_ctrl_hdr	hdr;
	struct vgpu_rect	r;
	uint32_t		scanout_id;
	uint32_t		resource_id;
};

struct vgpu_resource_flush {
	struct vgpu_ctrl_hdr	hdr;
	struct vgpu_rect	r;
	uint32_t		resource_id;
	uint32_t		padding;
};

struct vgpu_transfer_to_host_2d {
	struct vgpu_ctrl_hdr	hdr;
	struct vgpu_rect	r;
	uint64_t		offset;
	uint32_t		resource_id;
	uint32_t		padding;
};

struct vgpu_resource_attach_backing {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		nr_entries;
};

struct vgpu_mem_entry {
	uint64_t	addr;
	uint32_t	length;
	uint32_t	padding;
};

struct vgpu_resource_detach_backing {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		padding;
};

struct vgpu_get_capset_info {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		capset_index;
	uint32_t		padding;
};

struct vgpu_resp_capset_info {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		capset_id;
	uint32_t		capset_max_version;
	uint32_t		capset_max_size;
	uint32_t		padding;
};

struct vgpu_get_capset {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		capset_id;
	uint32_t		capset_version;
};

struct vgpu_ctx_create {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		nlen;
	uint32_t		context_init;
	char			debug_name[64];
};

/* CTX_ATTACH_RESOURCE and CTX_DETACH_RESOURCE. */
struct vgpu_ctx_resource {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		padding;
};

struct vgpu_cmd_submit {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		size;
	uint32_t		padding;
};

struct vgpu_resource_create_blob {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		blob_mem;
	uint32_t		blob_flags;
	uint32_t		nr_entries;
	uint64_t		blob_id;
	uint64_t		size;
};

struct vgpu_resource_map_blob {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		padding;
	uint64_t		offset;
};

struct vgpu_resource_unmap_blob {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		resource_id;
	uint32_t		padding;
};

/* RESOURCE_MAP_BLOB's answer: the cache type the guest maps with. */
struct vgpu_resp_map_info {
	struct vgpu_ctrl_hdr	hdr;
	uint32_t		map_info;
	uint32_t		padding;
};

_Static_assert(sizeof(struct vgpu_get_capset_info) == 32 &&
    sizeof(struct vgpu_resp_capset_info) == 40 &&
    sizeof(struct vgpu_get_capset) == 32 &&
    sizeof(struct vgpu_ctx_create) == 96 &&
    sizeof(struct vgpu_ctx_resource) == 32 &&
    sizeof(struct vgpu_cmd_submit) == 32 &&
    sizeof(struct vgpu_resource_create_blob) == 56 &&
    sizeof(struct vgpu_resource_map_blob) == 40 &&
    sizeof(struct vgpu_resource_unmap_blob) == 32 &&
    sizeof(struct vgpu_resp_map_info) == 32,
    "a virtio-gpu 3D struct is not the spec's size");

_Static_assert(sizeof(struct vgpu_ctrl_hdr) == 24 &&
    sizeof(struct vgpu_resource_create_2d) == 40 &&
    sizeof(struct vgpu_resource_unref) == 32 &&
    sizeof(struct vgpu_set_scanout) == 48 &&
    sizeof(struct vgpu_resource_flush) == 48 &&
    sizeof(struct vgpu_transfer_to_host_2d) == 56 &&
    sizeof(struct vgpu_resource_attach_backing) == 32 &&
    sizeof(struct vgpu_mem_entry) == 16 &&
    sizeof(struct vgpu_resource_detach_backing) == 32 &&
    sizeof(struct vgpu_resp_display_info) == 24 + 24 * VGPU_MAX_SCANOUTS,
    "a virtio-gpu struct is not the spec's size");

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
#define VNET_HDR_NUM_BUFFERS	10		/* u16 num_buffers, the hdr's */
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
#define VRING_USED_FLAGS	0
#define VRING_USED_IDX		2
#define VRING_USED_ELEM(i)	(4 + 8 * (uint64_t)(i))
#define VRING_USED_SIZE(n)	(6 + 8 * (uint64_t)(n))
#define VRING_DESC_ALIGN	16
#define VRING_AVAIL_ALIGN	2
#define VRING_USED_ALIGN	4

#endif
