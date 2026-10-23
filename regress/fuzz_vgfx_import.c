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
 * fuzz_vgfx_import -- libFuzzer harness for the screen's vmm-gfx's
 * import channel (bin/vmm-gfx/gfx.c, vmm/vgpu_frame.h;
 * doc/design-gfx-all-vm.md, decision 5): swm-wl's IMPORT and
 * DROP, and raw bytes with descriptors beside them, between the guest's
 * blobs of the import half, their unrefs and the compositor's EXPORT of
 * them, on the fake virglrenderer of regress/vgfx_virgl.c, which takes an
 * import as virglrenderer.patch's get_blob does.  No seccomp list goes in
 * here (gfx_seccomp_install is this file's, and does nothing): test_vgfx
 * proves the list.
 *
 * An input is a run of records:
 *
 *	u8	op	op % 6, each of the id 1 + the next byte % IDS:
 *			0 an IMPORT of a dma-buf of BLOB_SIZE, a udmabuf
 *			(a memfd where there is no /dev/udmabuf); 1 a DROP;
 *			2 the guest's blob of the id's half, as resource
 *			RES + id; 3 the guest's RES_UNREF of it; 4 an
 *			EXPORT of it; 5 raw bytes to the import channel,
 *			the next byte their length, cut to VGF_READ as a
 *			read would cut them, with the byte after % 3
 *			memfds beside them
 *
 * The harness keeps what each id is, as swm-wl and the guest would: an
 * unref only of a resource created, so the wire never ends the server.
 * Whatever comes: no ASan or UBSan report; an IMPORT of a dma-buf is OK
 * when the id is not held, else INUSE; a memfd's IMPORT closes the
 * channel; a DROP of an id not held closes it; a blob of the half is made
 * exactly when the id is held and not taken before; an EXPORT of one is
 * KIND, of one gone UNKNOWN; raw bytes are a DROP of a held id with
 * nothing beside them, or close the channel; once closed, nothing more is
 * answered on it, and a device FENCE on the wire is still signaled.
 * Every descriptor is closed: the input ends with as many open as it
 * began.  Anything else is a bug, and BUG says what before abort(), on a
 * copy of stderr that -close_fd_mask=2 leaves open.
 */

#include "bin/vmm-gfx/gfx.h"
#include "regress/vgfx_virgl.h"
#include "vmm/vgpu_frame.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/ioctl.h>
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

#include <linux/udmabuf.h>

#include <virglrenderer.h>

#define IDS		8
#define H0		256
#define RES		100
#define BLOB_SIZE	8192

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_vgfx_import: %s\n", (s));		\
	abort();							\
} while (0)

int	LLVMFuzzerInitialize(int *, char ***);
int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

/* An id: held, taken by a blob; its resource: 0 none, 1 live, 2 gone. */
static uint8_t	held[IDS + 1], taken[IDS + 1], res[IDS + 1];
static int	dmabuf = -1, memfd = -1;
static uint64_t	wseq, iseq;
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

/* A dma-buf of BLOB_SIZE, a udmabuf; the memfd where there is none. */
static int
dmabuf_make(void)
{
	struct udmabuf_create	uc;
	int			mfd, ufd, dfd = -1;

	if ((mfd = memfd_create("fuzz-u", MFD_CLOEXEC | MFD_ALLOW_SEALING)) ==
	    -1 || ftruncate(mfd, BLOB_SIZE) != 0 ||
	    fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0)
		BUG("no memfd for the udmabuf");
	if ((ufd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC)) != -1) {
		memset(&uc, 0, sizeof(uc));
		uc.memfd = (uint32_t)mfd;
		uc.size = BLOB_SIZE;
		uc.flags = UDMABUF_FLAGS_CLOEXEC;
		dfd = ioctl(ufd, UDMABUF_CREATE, &uc);
		(void)close(ufd);
	}
	(void)close(mfd);
	return (dfd);
}

/* The next message on fd, without waiting: its length, -1 none. */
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
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp)) {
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

/* The wire's messages since the last: the REPLY's code, if any. */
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

/* n bytes on the import channel with k copies of fd beside them. */
static void
isend(int sock, const void *buf, size_t n, int fd, int k)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(2 * sizeof(int))];
	} cm;
	int		 fds[2] = { fd, fd };

	iov.iov_base = (void *)(uintptr_t)buf;
	iov.iov_len = n;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (k > 0) {
		mh.msg_control = cm.b;
		mh.msg_controllen = CMSG_SPACE((size_t)k * sizeof(int));
		cp = CMSG_FIRSTHDR(&mh);
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN((size_t)k * sizeof(int));
		memcpy(CMSG_DATA(cp), fds, (size_t)k * sizeof(int));
	}
	if (sendmsg(sock, &mh, MSG_NOSIGNAL) != (ssize_t)n)
		BUG("a send to the import channel failed");
}

/* The server's answer to one message on the channel, if any. */
static int
iread(int sock, uint8_t *out, size_t size, int open, ssize_t *got)
{
	int	nfd;

	*got = -1;
	if (gfx_import() != 0)
		open = 0;
	if ((*got = take(sock, out, size, &nfd)) >= 0 && nfd != 0)
		BUG("a descriptor from the import channel's end");
	return (open);
}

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
	struct vgw_hello		 h;
	struct vgw_ctx_create		 c;
	struct vgw_blob_create		 b;
	struct vgw_res_unref		 u;
	struct vgw_fence		 f;
	struct vgf_import		 im;
	struct vgf_import_reply		 ir;
	struct vgf_drop			 dr;
	struct vgf_export		 e;
	struct vgf_export_reply		 er;
	uint8_t				 buf[VGF_READ], out[VGF_READ];
	uint32_t			 id, want, takes;
	size_t				 off = 0, len, n;
	ssize_t				 got;
	uint8_t				 op;
	int				 sv[2], fv[2], iv[2], open = 1, base;
	int				 k, nfd;

	if (forcebug != NULL)
		BUG(forcebug);
	if (memfd == -1 && ((memfd = memfd_create("fuzz", MFD_CLOEXEC)) ==
	    -1 || ftruncate(memfd, BLOB_SIZE) != 0))
		BUG("no memfd");
	if (dmabuf == -1 && (dmabuf = dmabuf_make()) == -1)
		dmabuf = memfd;
	base = nfds();
	memset(vfake, 0, sizeof(*vfake));
	vfake->export_fd = -1;
	memset(held, 0, sizeof(held));
	memset(taken, 0, sizeof(taken));
	memset(res, 0, sizeof(res));
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fv) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, iv) != 0)
		BUG("no pairs");
	gfx_set_screen(iv[1]);
	if (gfx_start(sv[1], fv[1], VGPU_CAPSET_DRM, "fz") != 0)
		BUG("no start");
	gfx_set_screen(-1);
	wseq = iseq = 0;
	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = VGPU_CAPSET_DRM;
	wire(&h, VGW_HELLO, sizeof(h));
	memset(&c, 0, sizeof(c));
	c.ctx = H0;
	c.capset = VGPU_CAPSET_DRM;
	wire(&c, VGW_CTX_CREATE, sizeof(c));
	if (wire_drain(sv[0]) != VGPU_RESP_OK_NODATA)
		BUG("the context refused");

	while (off < size) {
		op = data[off++] % 6;
		id = 1 + (off < size ? data[off++] : 0) % IDS;
		switch (op) {
		case 0:
			if (!open)
				continue;
			memset(&im, 0, sizeof(im));
			im.hdr.type = VGF_IMPORT;
			im.hdr.len = sizeof(im);
			im.hdr.seq = ++iseq;
			im.id = id;
			im.size = BLOB_SIZE;
			isend(iv[0], &im, sizeof(im), dmabuf, 1);
			open = iread(iv[0], out, sizeof(out), open, &got);
			if (dmabuf == memfd) {
				if (open || got != 0)
					BUG("a memfd's IMPORT not refused");
				continue;
			}
			if (!open || got != (ssize_t)sizeof(ir) ||
			    vgf_check(out, (size_t)got) != VGF_IMPORT_REPLY)
				BUG("an IMPORT not answered");
			memcpy(&ir, out, sizeof(ir));
			want = held[id] ? VGF_INUSE : VGF_OK;
			if (ir.hdr.seq != iseq || ir.id != id ||
			    ir.code != want)
				BUG("an IMPORT_REPLY not the model's");
			if (want == VGF_OK) {
				held[id] = 1;
				taken[id] = 0;
			}
			break;
		case 1:
			if (!open)
				continue;
			memset(&dr, 0, sizeof(dr));
			dr.hdr.type = VGF_DROP;
			dr.hdr.len = sizeof(dr);
			dr.hdr.seq = ++iseq;
			dr.id = id;
			isend(iv[0], &dr, sizeof(dr), -1, 0);
			open = iread(iv[0], out, sizeof(out), open, &got);
			if (got > 0)
				BUG("a DROP answered");
			if (open != held[id])
				BUG("a DROP's close not the model's");
			if (held[id] && taken[id] && res[id] == 1)
				res[id] = 2;
			held[id] = 0;
			break;
		case 2:
			if (res[id] == 1)
				continue;
			memset(&b, 0, sizeof(b));
			b.ctx = H0;
			b.res = RES + id;
			b.blob_id = VGF_IMPORT_BLOB | id;
			b.size = BLOB_SIZE;
			takes = vfake->takes;
			wire(&b, VGW_BLOB_CREATE, sizeof(b));
			want = held[id] && !taken[id] ? VGPU_RESP_OK_NODATA :
			    VGPU_RESP_ERR_UNSPEC;
			if (wire_drain(sv[0]) != want)
				BUG("a blob of the half not the model's");
			if (held[id] && !taken[id]) {
				if (vfake->takes != takes + 1)
					BUG("an import not taken once");
				taken[id] = 1;
			} else if (vfake->takes != takes)
				BUG("a take of an id not held or taken");
			res[id] = want == VGPU_RESP_OK_NODATA ? 1 : 2;
			break;
		case 3:
			if (res[id] == 0)
				continue;
			memset(&u, 0, sizeof(u));
			u.res = RES + id;
			wire(&u, VGW_RES_UNREF, sizeof(u));
			(void)wire_drain(sv[0]);
			res[id] = 0;
			break;
		case 4:
			memset(&e, 0, sizeof(e));
			e.hdr.type = VGF_EXPORT;
			e.hdr.len = sizeof(e);
			e.hdr.seq = 1;
			e.res = RES + id;
			if (gfx_frame((uint8_t *)&e, sizeof(e)) != 0 ||
			    (got = take(fv[0], out, sizeof(out), &nfd)) !=
			    (ssize_t)sizeof(er) || nfd != 0)
				BUG("an EXPORT not answered, or with a "
				    "descriptor");
			memcpy(&er, out, sizeof(er));
			if (er.code != (res[id] == 1 ? VGF_KIND : VGF_UNKNOWN))
				BUG("an EXPORT of an import not refused");
			break;
		case 5:
			len = off < size ? data[off++] : 0;
			k = off < size ? data[off++] % 3 : 0;
			if (len > size - off)
				len = size - off;
			if (!open) {
				off += len;
				continue;
			}
			n = len < sizeof(buf) ? len : sizeof(buf);
			memset(buf, 0, sizeof(buf));
			memcpy(buf, data + off, n);
			off += len;
			if (len == 0) {
				/* A zero-length packet is a hang-up's read. */
				continue;
			}
			isend(iv[0], data + off - len, len, memfd, k);
			memcpy(&dr, buf, n < sizeof(dr) ? n : sizeof(dr));
			want = n == sizeof(dr) && vgf_check(buf, n) ==
			    VGF_DROP && len == n && k == 0 && dr.pad == 0 &&
			    dr.id >= 1 && dr.id <= IDS && held[dr.id];
			open = iread(iv[0], out, sizeof(out), open, &got);
			if (got > 0)
				BUG("raw bytes answered");
			if (open != (int)want)
				BUG("raw bytes kept the channel, or closed it, "
				    "against the rule");
			if (want) {
				if (taken[dr.id] && res[dr.id] == 1)
					res[dr.id] = 2;
				held[dr.id] = 0;
			}
			break;
		}
		/* The wire answers on whatever the channel did. */
		memset(&f, 0, sizeof(f));
		f.ring = VGW_RING_DEVICE;
		f.fence = wseq + 1;
		wire(&f, VGW_FENCE, sizeof(f));
		(void)wire_drain(sv[0]);
	}
	gfx_stop();
	(void)close(sv[0]);
	(void)close(sv[1]);
	(void)close(fv[0]);
	(void)close(iv[0]);
	if (nfds() != base)
		BUG("a descriptor left open");
	return (0);
}
