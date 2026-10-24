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

/* dom0's end of the screen's import channel: see wl_import.h. */

#include "wl_import.h"

#include <sys/socket.h>
#include <sys/types.h>

#include <errno.h>
#include <string.h>
#include <unistd.h>

void
imp_init(struct imp *im, int fd)
{
	memset(im, 0, sizeof(*im));
	im->fd = fd;
}

int
imp_import(struct imp *im, uint32_t id, int buf)
{
	struct vgf_import	 m;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*c;
	union {
		struct cmsghdr	 h;
		char		 b[CMSG_SPACE(sizeof(int))];
	}			 cm;
	off_t			 size;

	if (im->fd < 0 || im->n == VGF_IMPORTS_MAX || id == 0 ||
	    id > VGF_IMPORT_ID_MAX)
		return (-1);
	/* The size vmm-gfx checks by its own lseek. */
	if ((size = lseek(buf, 0, SEEK_END)) <= 0)
		return (-1);
	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_IMPORT;
	m.hdr.len = sizeof(m);
	m.hdr.seq = im->seq + 1;
	m.id = id;
	m.size = (uint64_t)size;
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	iov.iov_base = &m;
	iov.iov_len = sizeof(m);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	c = CMSG_FIRSTHDR(&mh);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &buf, sizeof(int));
	/* A seqpacket send is whole or not at all; vmm-gfx reads one. */
	if (sendmsg(im->fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(m))
		return (-1);
	im->seq++;
	im->out[(im->head + im->n) % VGF_IMPORTS_MAX] = id;
	im->out_seq[(im->head + im->n) % VGF_IMPORTS_MAX] = im->seq;
	im->n++;
	return (0);
}

int
imp_drop(struct imp *im, uint32_t id)
{
	struct vgf_drop	m;

	if (im->fd < 0)
		return (-1);
	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_DROP;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++im->seq;
	m.id = id;
	if (send(im->fd, &m, sizeof(m), MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(m))
		return (-1);
	return (0);
}

int
imp_reply(struct imp *im, uint32_t *id, uint32_t *code, const char **why)
{
	struct vgf_import_reply	 rp;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*c;
	uint8_t			 buf[VGF_READ];
	union {
		struct cmsghdr	 h;
		char		 b[CMSG_SPACE(sizeof(int))];
	}			 cm;
	int			 fd, nfd = 0;
	ssize_t			 n;

	*why = NULL;
	if (im->fd < 0)
		return (IMP_NONE);
	memset(&mh, 0, sizeof(mh));
	memset(&cm, 0, sizeof(cm));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	n = recvmsg(im->fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
	    errno == EINTR))
		return (IMP_NONE);
	/* vmm-gfx sends this end no descriptor: one is closed, and broke. */
	for (c = n < 0 ? NULL : CMSG_FIRSTHDR(&mh); c != NULL;
	    c = CMSG_NXTHDR(&mh, c))
		if (c->cmsg_level == SOL_SOCKET &&
		    c->cmsg_type == SCM_RIGHTS) {
			memcpy(&fd, CMSG_DATA(c), sizeof(int));
			(void)close(fd);
			nfd++;
		}
	if (n <= 0)
		return (IMP_ENDED);
	if (nfd > 0 || (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
		*why = "a reply with a descriptor, or cut short";
		return (IMP_BROKE);
	}
	if (vgf_check(buf, (size_t)n) != VGF_IMPORT_REPLY) {
		*why = "a reply not an IMPORT_REPLY of its length";
		return (IMP_BROKE);
	}
	memcpy(&rp, buf, sizeof(rp));
	if (im->n == 0 || rp.id != im->out[im->head] ||
	    rp.hdr.seq != im->out_seq[im->head]) {
		*why = "a reply to no IMPORT out";
		return (IMP_BROKE);
	}
	if (rp.code != VGF_OK && rp.code != VGF_INUSE &&
	    rp.code != VGF_FULL) {
		*why = "a reply of no IMPORT code";
		return (IMP_BROKE);
	}
	im->head = (im->head + 1) % VGF_IMPORTS_MAX;
	im->n--;
	*id = rp.id;
	*code = rp.code;
	return (IMP_REPLY);
}

void
imp_close(struct imp *im)
{
	if (im->fd >= 0)
		(void)close(im->fd);
	imp_init(im, -1);
}
