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
 * fuzz_vgfx_frame -- libFuzzer harness for vmm-gfx's frame channel
 * (bin/vmm-gfx/gfx.c, vmm/vgpu_frame.h; doc/design-vm-frames.md):
 * vgf_check, and the compositor's bytes to the server's export, between
 * the VMM's creates and unrefs of the blobs they name, on the fake
 * virglrenderer and vkr of regress/vgfx_virgl.c.  fuzz_vgfx_wire fuzzes
 * the wire; this, the other socket.  No seccomp list goes in here
 * (gfx_seccomp_install is this file's, and does nothing): test_vgfx
 * proves the list.
 *
 * An input is a byte of flags, then a run of records:
 *
 *	u8	flags	bit 0: the Venus path, on the fake vkr; bit 1: the
 *			blobs' descriptors dma-bufs (native context: the
 *			export's kind; Venus: vkr's), else memfds; bit 2:
 *			Venus's of the opaque kind; bit 3: native context's
 *			export fails; bit 4: its fault-in fails (a memfd
 *			sealed against writes)
 *	u8	op	op % 4: 0 a BLOB_CREATE, 1 a RES_UNREF, 2 an EXPORT,
 *			each of the id 1 + the next byte % 16 (a create
 *			SHAREABLE when the byte after is odd); 3 raw bytes
 *			to the channel, the next byte their length, cut to
 *			VGF_READ as a read would cut them
 *
 * The harness keeps what each id is, as the VMM would: a create only of
 * an id not live, an unref only of a live one, so the wire never ends the
 * server.  Whatever comes: no ASan or UBSan report; vgf_check says what
 * the header's rule says; a message vgf_check takes as an EXPORT is
 * answered by one EXPORT_REPLY of its sequence number and res, with the
 * code the blob's state gives (UNKNOWN, KIND, FAILED or OK) and one
 * descriptor exactly when OK; anything else closes the channel, after
 * which nothing more is answered on it, and a device FENCE on the wire is
 * still signaled.  Every descriptor sent is closed: the input ends with
 * as many open as it began.  Anything else is a bug, and BUG says what
 * before abort(), on a copy of stderr that -close_fd_mask=2, which
 * quiets the server's lines, leaves open.
 */

#include "bin/vmm-gfx/gfx.h"
#include "regress/vgfx_virgl.h"
#include "vmm/vgpu_frame.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <virglrenderer.h>

#define F_VENUS		0x01
#define F_DMABUF	0x02
#define F_OPAQUE	0x04
#define F_EXPORT_ERR	0x08
#define F_FAULT_ERR	0x10
#define IDS		16
#define H0		256
#define BLOB_SIZE	8192

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_vgfx_frame: %s\n", (s));		\
	abort();							\
} while (0)

int	LLVMFuzzerInitialize(int *, char ***);
int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

/* What each id is: 0 never live or gone, 1 live, 2 live SHAREABLE. */
static uint8_t	state[IDS + 1];
static int	memfd = -1, sealed = -1;
static uint64_t	wseq;
static int	errfd = STDERR_FILENO;	/* stderr, kept open */
static const char *forcebug;	/* SWM_FUZZ_BUG: BUG on each input */

int
gfx_seccomp_install(uint32_t capset, int screen)
{
	(void)capset;
	(void)screen;
	return (0);
}

/* The descriptors this process holds. */
static int
nfds(void)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if ((d = opendir("/proc/self/fd")) == NULL)
		BUG("no /proc/self/fd");
	while ((de = readdir(d)) != NULL)
		n += de->d_name[0] != '.';
	(void)closedir(d);
	return (n);
}

/*
 * The next message on fd, without waiting: its length, -1 none; its
 * descriptors closed and counted in *nfd.
 */
static ssize_t
take(int fd, uint8_t *buf, size_t size, int *nfd)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	ssize_t		 n;
	size_t		 i, k;
	int		 got;

	iov.iov_base = buf;
	iov.iov_len = size;
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	*nfd = 0;
	if ((n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC)) < 0)
		return (-1);
	if (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC))
		BUG("a message cut, or its descriptors");
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp)) {
		if (cp->cmsg_level != SOL_SOCKET ||
		    cp->cmsg_type != SCM_RIGHTS)
			BUG("a control message not SCM_RIGHTS");
		k = (cp->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (i = 0; i < k; i++) {
			memcpy(&got, CMSG_DATA(cp) + i * sizeof(int),
			    sizeof(int));
			(void)close(got);
		}
		*nfd += (int)k;
	}
	return (n);
}

/* The wire's messages since the last, checked: the REPLY's code, if any. */
static uint32_t
wire_drain(int fd)
{
	uint8_t			buf[VGW_READ_SETUP];
	struct vgw_reply	r;
	ssize_t			n;
	uint32_t		code = 0;
	int			nfd;

	while ((n = take(fd, buf, sizeof(buf), &nfd)) >= 0) {
		if (nfd != 0 || vgw_check(buf, (size_t)n) == 0)
			BUG("a wire message with a descriptor, or not whole");
		memcpy(&r, buf, sizeof(r.hdr));
		if (r.hdr.type == VGW_REPLY) {
			memcpy(&r, buf, sizeof(r));
			code = r.code;
		}
	}
	return (code);
}

/* A wire message whole to the server; it must not end. */
static void
wire(void *m, uint32_t type, size_t len)
{
	struct vgw_hdr	*h = m;

	h->type = type;
	h->len = (uint32_t)len;
	h->seq = ++wseq;
	if (gfx_msg(m, len) != 0 || gfx_wake() != 0)
		BUG("the wire ended the server");
}

/*
 * What the reference rule says of n bytes: the type, or 0.  Each type's
 * length as the header documents it, written out here, not taken from it.
 */
static uint32_t
rule(const uint8_t *buf, size_t n)
{
	static const uint32_t	len[] = { 0, 24, 24, 32, 40, 24, 24, 32, 24,
				    24 };
	struct vgw_hdr		h;

	if (n < sizeof(h))
		return (0);
	memcpy(&h, buf, sizeof(h));
	if (h.type == 0 || h.type >= sizeof(len) / sizeof(len[0]) ||
	    h.len != n || n != len[h.type])
		return (0);
	return (h.type);
}

/* The code an EXPORT of id must get, by what the harness kept. */
static uint32_t
expected(uint8_t flags, uint32_t id)
{
	if (id == 0 || id > IDS || state[id] == 0)
		return (VGF_UNKNOWN);
	if (state[id] != 2)
		return (VGF_KIND);
	if (flags & F_VENUS)
		return ((flags & F_OPAQUE) || !(flags & F_DMABUF) ? VGF_KIND :
		    VGF_OK);
	if (flags & F_EXPORT_ERR)
		return (VGF_FAILED);
	if (!(flags & F_DMABUF))
		return (VGF_KIND);
	return ((flags & F_FAULT_ERR) ? VGF_FAILED : VGF_OK);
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
	struct vgw_hello	 h;
	struct vgw_ctx_create	 c;
	struct vgw_blob_create	 b;
	struct vgw_res_unref	 u;
	struct vgw_fence	 f;
	struct vgf_export	 e;
	struct vgf_export_reply	 r;
	uint8_t			 buf[VGF_READ], out[VGF_READ];
	uint32_t		 capset, id, type, want;
	size_t			 off = 1, len, n;
	ssize_t			 got;
	uint8_t			 flags, op;
	int			 sv[2], fv[2], open = 1, base, nfd, rv;

	if (forcebug != NULL)
		BUG(forcebug);

	if (size < 1)
		return (0);
	flags = data[0];
	capset = (flags & F_VENUS) ? VGPU_CAPSET_VENUS : VGPU_CAPSET_DRM;
	if (memfd == -1 && ((memfd = memfd_create("fuzz", MFD_CLOEXEC)) ==
	    -1 || ftruncate(memfd, BLOB_SIZE) != 0))
		BUG("no memfd");
	if (sealed == -1 && ((sealed = memfd_create("fuzz-sealed",
	    MFD_CLOEXEC | MFD_ALLOW_SEALING)) == -1 ||
	    ftruncate(sealed, BLOB_SIZE) != 0 ||
	    fcntl(sealed, F_ADD_SEALS, F_SEAL_WRITE) != 0))
		BUG("no sealed memfd");
	base = nfds();
	memset(vfake, 0, sizeof(*vfake));
	memset(state, 0, sizeof(state));
	vfake->export_fd = (flags & F_EXPORT_ERR) ? -1 :
	    (flags & F_FAULT_ERR) ? sealed : memfd;
	vfake->fd_type = (flags & F_DMABUF) ?
	    VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF :
	    VIRGL_RENDERER_BLOB_FD_TYPE_SHM;
	vfake->map_info = VIRGL_RENDERER_MAP_CACHE_CACHED;
	vfake->vk_dmabuf = (flags & F_DMABUF) != 0;
	vfake->vk_opaque = (flags & F_OPAQUE) != 0;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fv) != 0 ||
	    gfx_start(sv[1], fv[1], capset, "fz") != 0)
		BUG("no pairs, or no start");
	wseq = 0;
	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = capset;
	wire(&h, VGW_HELLO, sizeof(h));
	memset(&c, 0, sizeof(c));
	c.ctx = H0;
	c.capset = capset;
	wire(&c, VGW_CTX_CREATE, sizeof(c));
	if (wire_drain(sv[0]) != VGPU_RESP_OK_NODATA)
		BUG("the context refused");

	while (off < size) {
		op = data[off++] % 4;
		if (op == 3) {
			len = off < size ? data[off++] : 0;
			if (len > size - off)
				len = size - off;
			n = len < sizeof(buf) ? len : sizeof(buf);
			memset(buf, 0, sizeof(buf));
			memcpy(buf, data + off, n);
			off += len;
		} else {
			id = 1 + (off < size ? data[off++] : 0) % IDS;
			n = 0;
		}
		if (op == 0) {
			if (state[id] != 0)
				continue;
			memset(&b, 0, sizeof(b));
			b.ctx = H0;
			b.res = id;
			b.size = BLOB_SIZE;
			b.flags = VGPU_BLOB_FLAG_MAPPABLE |
			    (off < size && (data[off++] & 1) ?
			    VGPU_BLOB_FLAG_SHAREABLE : 0);
			wire(&b, VGW_BLOB_CREATE, sizeof(b));
			if (wire_drain(sv[0]) == VGPU_RESP_OK_NODATA)
				state[id] = (b.flags &
				    VGPU_BLOB_FLAG_SHAREABLE) ? 2 : 1;
			continue;
		}
		if (op == 1) {
			if (state[id] == 0)
				continue;
			memset(&u, 0, sizeof(u));
			u.res = id;
			wire(&u, VGW_RES_UNREF, sizeof(u));
			state[id] = 0;
			continue;
		}
		if (op == 2) {
			memset(&e, 0, sizeof(e));
			e.hdr.type = VGF_EXPORT;
			e.hdr.len = sizeof(e);
			e.hdr.seq = off;
			e.res = id;
			memcpy(buf, &e, sizeof(e));
			n = sizeof(e);
		}
		type = vgf_check(buf, n);
		if (type != rule(buf, n))
			BUG("vgf_check is not the header's rule");
		rv = gfx_frame(buf, n);
		/* Closed, the channel reads its hang-up, nothing before. */
		if (!open) {
			if (rv != -1 || take(fv[0], out, sizeof(out), &nfd) !=
			    0)
				BUG("a closed channel answered");
			continue;
		}
		if (type != VGF_EXPORT) {
			if (rv != -1)
				BUG("a message not an EXPORT taken");
			if (take(fv[0], out, sizeof(out), &nfd) != 0 ||
			    nfd != 0)
				BUG("the channel not closed at its break");
			open = 0;
			continue;
		}
		memcpy(&e, buf, sizeof(e));
		want = expected(flags, e.res);
		got = take(fv[0], out, sizeof(out), &nfd);
		if (rv != 0 || got != (ssize_t)sizeof(r) ||
		    vgf_check(out, (size_t)got) != VGF_EXPORT_REPLY)
			BUG("an EXPORT not answered by one EXPORT_REPLY");
		memcpy(&r, out, sizeof(r));
		if (r.hdr.seq != e.hdr.seq || r.res != e.res ||
		    r.code != want || nfd != (r.code == VGF_OK))
			BUG("an EXPORT_REPLY not of its EXPORT, its code not "
			    "the blob's, or a descriptor not exactly with OK");
		if (take(fv[0], out, sizeof(out), &nfd) != -1)
			BUG("an EXPORT answered twice");
	}
	memset(&f, 0, sizeof(f));
	f.ring = VGW_RING_DEVICE;
	f.fence = 1;
	wire(&f, VGW_FENCE, sizeof(f));
	got = take(sv[0], out, sizeof(out), &nfd);
	if (got != (ssize_t)sizeof(f) || vgw_check(out, (size_t)got) !=
	    VGW_FENCE_SIGNALED)
		BUG("the wire not served on");
	gfx_stop();
	(void)close(sv[0]);
	(void)close(sv[1]);
	(void)close(fv[0]);
	if (nfds() != base)
		BUG("a descriptor left open");
	return (0);
}
