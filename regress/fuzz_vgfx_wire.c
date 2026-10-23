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
 * fuzz_vgfx_wire -- libFuzzer harness for vmm-gfx's reader
 * (bin/vmm-gfx/gfx.c, doc/design-vmm-gfx.md): the bytes the VMM
 * sends, past HELLO, to the server, on the fake virglrenderer of
 * regress/vgfx_virgl.c.  fuzz_vgfx fuzzes the VMM's reader of vmm-gfx;
 * this, the other way.  No seccomp list goes in here (gfx_seccomp_install
 * is this file's, and does nothing): test_vgfx proves the list.
 *
 * An input is a byte of flags, then a run of records, each one message:
 *
 *	u8	flags	bit 0: every third CTX_CREATE refused (EINVAL),
 *			bit 1: every third BLOB_CREATE refused (-ENOMEM),
 *			bit 2: no fence made (signaled at once),
 *			bit 3: a blob's descriptor an opaque handle, not a
 *			memfd, bit 4: no cache type, bit 5: SUBMIT refused,
 *			bit 6: the Venus path, on the fake vkr, its blobs
 *			memfds it makes (bit 1 refuses a third of them, bit
 *			3 makes a third unsealable)
 *	u16	len	the message's length, little-endian, cut to the
 *			read buffer as a read would cut it
 *	len bytes	the message, as the VMM wrote it
 *
 * Whatever comes: no ASan or UBSan report; every CTX_CREATE and
 * BLOB_CREATE the server takes is answered by one REPLY of its sequence
 * number, with a code a REPLY may give; every MAP by one MAP_REPLY, a
 * descriptor beside it exactly when it is OK, and then the size the MAP
 * named, which is the one kept; no other message carries a descriptor;
 * a FENCE_SIGNALED names a fence sent on its timeline, and every FENCE
 * taken is signaled at once (the fake signals as it makes).  A message
 * the server refuses ends the input, as it ends vmm-gfx.  Anything else
 * is a bug, and BUG says what before abort(), on a copy of stderr
 * that -close_fd_mask=2, which quiets the server's lines, leaves open.
 */

#include "bin/vmm-gfx/gfx.h"
#include "regress/vgfx_virgl.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <virglrenderer.h>

#define F_CTX_ERR	0x01
#define F_BLOB_ERR	0x02
#define F_FENCE_ERR	0x04
#define F_OPAQUE	0x08
#define F_NO_CACHE	0x10
#define F_SUBMIT_ERR	0x20
#define F_VENUS		0x40
#define REC_HDR		2
#define MEMFD_SIZE	(1 << 20)

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_vgfx_wire: %s\n", (s));		\
	abort();							\
} while (0)

/* What was asked of each timeline, by (slot, ring); its handle with it. */
struct tl {
	uint32_t	handle;
	uint64_t	sent;		/* the highest FENCE */
	uint64_t	signaled;	/* the highest FENCE_SIGNALED */
};

int	LLVMFuzzerInitialize(int *, char ***);
int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

static struct tl	tls[VGW_CTX_MAX + 1][VGW_RINGS];
static int		memfd = -1;
static int		errfd = STDERR_FILENO;	/* stderr, kept open */
static const char	*forcebug;	/* SWM_FUZZ_BUG: BUG on each input */

int
gfx_seccomp_install(uint32_t capset, int screen)
{
	(void)capset;
	(void)screen;
	return (0);
}

static struct tl *
tl_of(uint32_t ctx, uint32_t ring)
{
	struct tl	*t;

	if (ctx == 0 && ring == VGW_RING_DEVICE)
		t = &tls[VGW_CTX_MAX][0];
	else if (ring < VGW_RINGS)
		t = &tls[ctx % VGW_CTX_MAX][ring];
	else
		return (NULL);
	if (t->handle != ctx) {
		memset(t, 0, sizeof(*t));
		t->handle = ctx;
	}
	return (t);
}

/*
 * Every message the server sent since the last drain, checked: how many
 * REPLYs and MAP_REPLYs of sequence number seq came.
 */
static void
drain(int fd, uint64_t seq, int *replies, int *maps, uint64_t *mapsize)
{
	uint8_t		 buf[VGW_READ_SETUP];
	struct vgw_hdr	 h;
	struct vgw_reply r;
	struct vgw_fence f;
	struct vgw_map_reply mr;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	struct tl	*t;
	ssize_t		 n;
	int		 nfd, got;

	for (;;) {
		iov.iov_base = buf;
		iov.iov_len = sizeof(buf);
		memset(&mh, 0, sizeof(mh));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		if ((n = recvmsg(fd, &mh, MSG_DONTWAIT |
		    MSG_CMSG_CLOEXEC)) <= 0)
			return;
		got = -1;
		nfd = 0;
		for (cp = CMSG_FIRSTHDR(&mh); cp != NULL;
		    cp = CMSG_NXTHDR(&mh, cp)) {
			if (cp->cmsg_type != SCM_RIGHTS)
				BUG("a control message not SCM_RIGHTS");
			nfd += (int)((cp->cmsg_len - CMSG_LEN(0)) /
			    sizeof(int));
			memcpy(&got, CMSG_DATA(cp), sizeof(int));
		}
		if (vgw_check(buf, (size_t)n) == 0)
			BUG("a message not its type's length");
		memcpy(&h, buf, sizeof(h));
		switch (h.type) {
		case VGW_CAPSET:
			if (nfd != 0)
				BUG("a descriptor with CAPSET");
			break;
		case VGW_REPLY:
			memcpy(&r, buf, sizeof(r));
			if (nfd != 0 || r.hdr.seq != seq ||
			    (r.code != VGPU_RESP_OK_NODATA &&
			    r.code != VGPU_RESP_ERR_UNSPEC &&
			    r.code != VGPU_RESP_ERR_OUT_OF_MEMORY &&
			    r.code != VGPU_RESP_ERR_INVALID_PARAMETER))
				BUG("a REPLY not of the message, or a code "
				    "it may not give");
			(*replies)++;
			break;
		case VGW_MAP_REPLY:
			memcpy(&mr, buf, sizeof(mr));
			if (mr.hdr.seq != seq ||
			    nfd != (mr.code == VGPU_RESP_OK_NODATA) ||
			    (nfd == 1 && (mr.size != *mapsize ||
			    mr.cache < VGW_CACHE_CACHED ||
			    mr.cache > VGW_CACHE_WC)))
				BUG("a MAP_REPLY not of the MAP, or its "
				    "descriptor, size or cache wrong");
			(*maps)++;
			break;
		case VGW_FENCE_SIGNALED:
			memcpy(&f, buf, sizeof(f));
			if (nfd != 0 || (t = tl_of(f.ctx, f.ring)) == NULL ||
			    f.fence > t->sent)
				BUG("a FENCE_SIGNALED of a fence never sent");
			if (f.fence > t->signaled)
				t->signaled = f.fence;
			break;
		default:
			BUG("a message vmm-gfx does not send");
		}
		if (got >= 0)
			(void)close(got);
	}
}

/*
 * libFuzzer's -close_fd_mask=2 puts /dev/null over stderr once this
 * returns, to quiet the server's lines; BUG's go to a copy made first.
 */
int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
	(void)argc;
	(void)argv;
	if ((errfd = dup(STDERR_FILENO)) == -1)
		err(1, "dup");
	forcebug = getenv("SWM_FUZZ_BUG");
	return (0);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static uint8_t	 buf[VGW_READ_GFX];
	struct vgw_hello h;
	struct vgw_hdr	 mh;
	struct vgw_fence f;
	struct vgw_map	 m;
	struct tl	*t;
	uint64_t	 mapsize = 0;
	uint32_t	 type, capset, nctx = 0, nblob = 0;
	size_t		 off = 1, len, n;
	uint8_t		 flags;
	int		 sv[2], replies, maps, rv;

	if (forcebug != NULL)
		BUG(forcebug);

	if (size < 1)
		return (0);
	flags = data[0];
	capset = (flags & F_VENUS) ? VGPU_CAPSET_VENUS : VGPU_CAPSET_DRM;
	if (memfd == -1 && ((memfd = memfd_create("fuzz", MFD_CLOEXEC |
	    MFD_ALLOW_SEALING)) == -1 || ftruncate(memfd, MEMFD_SIZE) != 0 ||
	    fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0))
		BUG("no memfd");
	memset(vfake, 0, sizeof(*vfake));
	vfake->export_fd = memfd;
	vfake->fd_type = (flags & F_OPAQUE) ?
	    VIRGL_RENDERER_BLOB_FD_TYPE_OPAQUE :
	    VIRGL_RENDERER_BLOB_FD_TYPE_SHM;
	vfake->map_info = (flags & F_NO_CACHE) ? 0 :
	    VIRGL_RENDERER_MAP_CACHE_CACHED;
	vfake->fence_err = (flags & F_FENCE_ERR) ? -EINVAL : 0;
	vfake->submit_err = (flags & F_SUBMIT_ERR) ? EINVAL : 0;
	memset(tls, 0, sizeof(tls));
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    gfx_start(sv[1], -1, capset, "fz") != 0)
		BUG("no pair, or no start");
	memset(&h, 0, sizeof(h));
	h.hdr.type = VGW_HELLO;
	h.hdr.len = sizeof(h);
	h.version = VGW_VERSION;
	h.capset = capset;
	replies = maps = 0;
	if (gfx_msg((const uint8_t *)&h, sizeof(h)) != 0)
		BUG("HELLO refused");
	drain(sv[0], 0, &replies, &maps, &mapsize);

	while (off + REC_HDR <= size) {
		len = (size_t)data[off] | (size_t)data[off + 1] << 8;
		off += REC_HDR;
		if (len > size - off)
			len = size - off;
		n = len < sizeof(buf) ? len : sizeof(buf);
		memcpy(buf, data + off, n);
		off += len;
		type = vgw_check(buf, n);
		memcpy(&mh, buf, n < sizeof(mh) ? n : sizeof(mh));
		if (type == VGW_CTX_CREATE && (flags & F_CTX_ERR) &&
		    ++nctx % 3 == 0)
			vfake->ctx_err = EINVAL;
		if (type == VGW_BLOB_CREATE) {
			nblob++;
			if ((flags & F_BLOB_ERR) && nblob % 3 == 0)
				vfake->blob_err = -ENOMEM;
			if ((flags & F_OPAQUE) && nblob % 3 == 1)
				vfake->vk_unsealable = 1;
		}
		if (type == VGW_MAP) {
			memcpy(&m, buf, sizeof(m));
			mapsize = m.size;
		}
		if (type == VGW_FENCE) {
			memcpy(&f, buf, sizeof(f));
			if ((t = tl_of(f.ctx, f.ring)) != NULL &&
			    f.fence > t->sent)
				t->sent = f.fence;
		}
		replies = maps = 0;
		rv = gfx_msg(buf, n);
		if (rv == 0 && gfx_wake() != 0)
			BUG("the fences could not be sent");
		drain(sv[0], mh.seq, &replies, &maps, &mapsize);
		if (rv != 0)
			break;
		if ((type == VGW_CTX_CREATE || type == VGW_BLOB_CREATE) !=
		    (replies == 1) || replies > 1 || (type == VGW_MAP) !=
		    (maps == 1) || maps > 1)
			BUG("a create or MAP not answered once");
		if (type == VGW_FENCE && (t = tl_of(f.ctx, f.ring)) != NULL &&
		    t->signaled < t->sent)
			BUG("a FENCE taken and not signaled");
		vfake->ctx_err = 0;
		vfake->blob_err = 0;
	}
	gfx_stop();
	(void)close(sv[0]);
	(void)close(sv[1]);
	return (0);
}
