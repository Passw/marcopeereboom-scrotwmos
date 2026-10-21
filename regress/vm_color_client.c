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
 * vm_color_client -- the guest's client in test_vm_gpu.sh's legs 11 and
 * 12 (doc/design-vm-guest-gpu.md).  A Wayland client that fills a
 * toplevel with one known color, 0x336699, from a shared-memory buffer,
 * and draws it again at each frame callback for as long as the
 * compositor sends them: each time, the compositor builds a frame on its
 * renderer, so the guest's GPU is in use for as long as it draws.  The
 * leg's initramfs puts it at /bin/sh, the program the agent's spawn
 * runs (bin/scrotwmd/main.c, bus_handle_spawn): a SPAWN of any command
 * starts it, and its arguments are not read.  It says on stdout, which
 * the agent logs, at each size it is configured to,
 *
 *	vm_color_client: drawing WxH
 *
 * and ends when the compositor closes it, hangs up or errs.  It speaks
 * the wire itself, with no libwayland: it is static, and the guest has
 * no library to load.
 *
 * With -i as its first argument (M4, doc/design-vfio-copyout.md,
 * "The measure"; installed in the guest root by regress/Makefile's
 * measure-volume), it writes every pixel of its buffer with the CPU
 * before each commit, and times the frame callbacks: every
 * IVAL_EVERY of them it says the intervals between them,
 *
 *	vm_color_client: 600 callbacks, interval p50 A ms p99 B ms max C ms
 */

#define _GNU_SOURCE	/* memfd_create(2) */

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <err.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define COLOR		0x00336699U	/* test_vm_gpu.sh's COLOR */
#define SHM_XRGB8888	1		/* wl_shm's format code */
#define DEF_W		256		/* a configure of 0x0: ours */
#define DEF_H		256
#define MSG_MAX		4096		/* libwayland's own bound */
#define IVAL_EVERY	600		/* -i: callbacks a line */

/*
 * The objects: the display, the registry, the sync; then each new one
 * the next id, as the server takes a new id only in order, and never
 * one again.
 */
#define ID_DISPLAY	1
#define ID_REGISTRY	2
#define ID_SYNC		3
#define ID_FIRST_FREE	4	/* the rest, as each is made */

static int	 wfd = -1;
static uint8_t	 obuf[MSG_MAX];
static size_t	 olen;
static uint32_t	 next_id = ID_FIRST_FREE;
static uint32_t	 compositor, shm, wm_base;	/* the globals bound */
static uint32_t	 surface, xdg_surface, toplevel;

static int	 synced;
static uint32_t	 conf_w, conf_h;	/* the toplevel's, to come */
static uint32_t	 buf_id, buf_w, buf_h;	/* the buffer drawn */
static uint32_t	 frame_id;		/* the callback waited on */
static int	 configured;
static int	 ival;			/* -i */
static uint32_t	*pix;			/* -i: the buffer, mapped */
static uint32_t	 ivs[IVAL_EVERY], nivs;
static uint64_t	 last_us;

/* What is queued, sent; with fd beside it when fd >= 0. */
static void
flush_out(int fd)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(sizeof(int))];
	} cm;
	ssize_t		 n;

	if (olen == 0)
		return;
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = obuf;
	iov.iov_len = olen;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&cm, 0, sizeof(cm));
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		cp = CMSG_FIRSTHDR(&mh);
		cp->cmsg_level = SOL_SOCKET;
		cp->cmsg_type = SCM_RIGHTS;
		cp->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cp), &fd, sizeof(int));
	}
	do {
		n = sendmsg(wfd, &mh, MSG_NOSIGNAL);
	} while (n == -1 && errno == EINTR);
	if (n != (ssize_t)olen)
		errx(1, "vm_color_client: the compositor hung up");
	olen = 0;
}

static void
put32(uint32_t v)
{
	memcpy(obuf + olen, &v, sizeof(v));
	olen += sizeof(v);
}

/* A request's header; req_end puts its size in. */
static size_t
req_begin(uint32_t obj, uint32_t op)
{
	size_t	at;

	if (olen > sizeof(obuf) - 256)
		flush_out(-1);
	at = olen;
	put32(obj);
	put32(op);
	return (at);
}

static void
req_end(size_t at)
{
	uint32_t	w;

	memcpy(&w, obuf + at + 4, sizeof(w));
	w |= (uint32_t)(olen - at) << 16;
	memcpy(obuf + at + 4, &w, sizeof(w));
}

/* A string: its length with the NUL, then its bytes, padded to 4. */
static void
put_str(const char *s)
{
	size_t	n = strlen(s) + 1;

	put32((uint32_t)n);
	memset(obuf + olen, 0, (n + 3) & ~(size_t)3);
	memcpy(obuf + olen, s, n);
	olen += (n + 3) & ~(size_t)3;
}

/* Zero to four words of arguments, each a uint, an int or an id. */
static void
req(uint32_t obj, uint32_t op, int nw, uint32_t a, uint32_t b, uint32_t c,
    uint32_t d)
{
	const uint32_t	w[4] = { a, b, c, d };
	size_t		at;
	int		i;

	at = req_begin(obj, op);
	for (i = 0; i < nw; i++)
		put32(w[i]);
	req_end(at);
}

static void
global_bind(uint32_t name, const char *iface, uint32_t version, uint32_t id)
{
	size_t	at;

	at = req_begin(ID_REGISTRY, 0);		/* wl_registry.bind */
	put32(name);
	put_str(iface);
	put32(version);
	put32(id);
	req_end(at);
}

/*
 * A buffer of w x h in COLOR: a memfd, a pool of it (the descriptor
 * beside the request), the buffer, the pool and our mapping gone again.
 */
static uint32_t
buffer_make(uint32_t w, uint32_t h)
{
	uint32_t	*px, pool, id, i;
	size_t		 size = (size_t)w * h * 4, at;
	int		 fd;

	if ((fd = memfd_create("vm_color_client", MFD_CLOEXEC)) == -1 ||
	    ftruncate(fd, (off_t)size) != 0)
		err(1, "vm_color_client: memfd");
	px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (px == MAP_FAILED)
		err(1, "vm_color_client: mmap");
	for (i = 0; i < w * h; i++)
		px[i] = COLOR;
	if (ival) {
		if (pix != NULL)
			(void)munmap(pix, (size_t)buf_w * buf_h * 4);
		pix = px;	/* kept: each frame writes it */
	} else
		(void)munmap(px, size);
	/* create_pool: its fd argument rides beside the bytes, not in them. */
	flush_out(-1);
	pool = next_id++;
	req(shm, 0, 2, pool, (uint32_t)size, 0, 0);
	flush_out(fd);
	(void)close(fd);
	id = next_id++;
	at = req_begin(pool, 0);			/* create_buffer */
	put32(id);
	put32(0);
	put32(w);
	put32(h);
	put32(w * 4);
	put32(SHM_XRGB8888);
	req_end(at);
	req(pool, 1, 0, 0, 0, 0, 0);			/* pool destroy */
	return (id);
}

/*
 * The buffer, at the configured size, attached, damaged and committed;
 * with -i, every pixel of it written first.
 */
static void
draw(void)
{
	static uint32_t	shade;
	uint32_t	w, h, old = 0, c, i;

	w = conf_w != 0 ? conf_w : DEF_W;
	h = conf_h != 0 ? conf_h : DEF_H;
	if (buf_id == 0 || w != buf_w || h != buf_h) {
		old = buf_id;
		buf_id = buffer_make(w, h);
		buf_w = w;
		buf_h = h;
		printf("vm_color_client: drawing %ux%u\n", w, h);
		(void)fflush(stdout);
	}
	if (ival) {
		c = COLOR ^ (++shade & 0x3f);
		for (i = 0; i < w * h; i++)
			pix[i] = c;
	}
	req(surface, 1, 3, buf_id, 0, 0, 0);		/* attach */
	req(surface, 2, 4, 0, 0, w, h);		/* damage */
	frame_id = next_id++;
	req(surface, 3, 1, frame_id, 0, 0, 0);	/* frame */
	req(surface, 6, 0, 0, 0, 0, 0);		/* commit */
	if (old != 0)
		req(old, 0, 0, 0, 0, 0, 0);		/* buffer destroy */
	flush_out(-1);
}

/* -i: the time since the last frame callback kept; at IVAL_EVERY, said. */
static void
interval(void)
{
	struct timespec	ts;
	uint32_t	v[IVAL_EVERY], t, i, j;
	uint64_t	now;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
	if (last_us != 0)
		ivs[nivs++] = (uint32_t)(now - last_us);
	last_us = now;
	if (nivs < IVAL_EVERY)
		return;
	/* An insertion sort: 600 numbers once every 10 seconds. */
	for (i = 0; i < IVAL_EVERY; i++) {
		t = ivs[i];
		for (j = i; j > 0 && v[j - 1] > t; j--)
			v[j] = v[j - 1];
		v[j] = t;
	}
	printf("vm_color_client: %u callbacks, interval p50 %.1f ms p99 %.1f "
	    "ms max %.1f ms\n", IVAL_EVERY, v[IVAL_EVERY / 2] / 1000.0,
	    v[IVAL_EVERY * 99 / 100 - 1] / 1000.0, v[IVAL_EVERY - 1] / 1000.0);
	(void)fflush(stdout);
	nivs = 0;
}

/* An event's string argument at *p, n bytes left: 0 when it does not fit. */
static const char *
get_str(const uint8_t **p, size_t *n)
{
	uint32_t	len;
	const char	*s;

	if (*n < 4)
		return (NULL);
	memcpy(&len, *p, 4);
	if (len == 0 || ((size_t)len + 3) / 4 * 4 > *n - 4)
		return (NULL);
	s = (const char *)*p + 4;
	if (s[len - 1] != '\0')
		return (NULL);
	*p += 4 + ((size_t)len + 3) / 4 * 4;
	*n -= 4 + ((size_t)len + 3) / 4 * 4;
	return (s);
}

/* One event: obj's opcode op, its arguments at a, n bytes. */
static void
event(uint32_t obj, uint32_t op, const uint8_t *a, size_t n)
{
	const char	*iface;
	uint32_t	 w[3] = { 0, 0, 0 };

	memcpy(w, a, n < sizeof(w) ? n : sizeof(w));
	if (obj == ID_DISPLAY && op == 0)
		errx(1, "vm_color_client: wl_display error %u on object %u",
		    w[1], w[0]);
	if (obj == ID_REGISTRY && op == 0 && n >= 4) {
		a += 4;
		n -= 4;
		if ((iface = get_str(&a, &n)) == NULL || n < 4)
			errx(1, "vm_color_client: a global cut short");
		memcpy(&w[1], a, 4);
		if (strcmp(iface, "wl_compositor") == 0 && compositor == 0) {
			compositor = next_id++;
			global_bind(w[0], iface, w[1] < 4 ? w[1] : 4,
			    compositor);
		} else if (strcmp(iface, "wl_shm") == 0 && shm == 0) {
			shm = next_id++;
			global_bind(w[0], iface, 1, shm);
		} else if (strcmp(iface, "xdg_wm_base") == 0 &&
		    wm_base == 0) {
			wm_base = next_id++;
			global_bind(w[0], iface, 1, wm_base);
		}
	} else if (obj == ID_SYNC && op == 0)
		synced = 1;
	else if (obj == wm_base && op == 0)
		req(wm_base, 3, 1, w[0], 0, 0, 0);	/* pong */
	else if (obj == toplevel && op == 0) {
		conf_w = w[0];
		conf_h = w[1];
	} else if (obj == toplevel && op == 1)
		exit(0);				/* close */
	else if (obj == xdg_surface && op == 0) {
		req(xdg_surface, 4, 1, w[0], 0, 0, 0);	/* ack */
		configured = 1;
		draw();
	} else if (obj == frame_id && op == 0 && configured) {
		if (ival)
			interval();
		draw();
	}
}

/* What the socket has, read; each whole event in it handled. */
static void
events(void)
{
	static uint8_t	ibuf[2 * MSG_MAX];
	static size_t	ilen;
	uint32_t	obj, hw;
	size_t		at = 0, size;
	ssize_t		n;

	do {
		n = read(wfd, ibuf + ilen, sizeof(ibuf) - ilen);
	} while (n == -1 && errno == EINTR);
	if (n <= 0)
		exit(0);			/* the compositor is gone */
	ilen += (size_t)n;
	while (ilen - at >= 8) {
		memcpy(&obj, ibuf + at, 4);
		memcpy(&hw, ibuf + at + 4, 4);
		size = hw >> 16;
		if (size < 8 || size % 4 != 0 || size > MSG_MAX)
			errx(1, "vm_color_client: an event of %zu bytes",
			    size);
		if (ilen - at < size)
			break;
		event(obj, hw & 0xffff, ibuf + at + 8, size - 8);
		at += size;
	}
	memmove(ibuf, ibuf + at, ilen - at);
	ilen -= at;
	flush_out(-1);
}

int
main(int argc, char *argv[])
{
	struct sockaddr_un	 sun;
	const char		*dir, *name;
	size_t			 at;
	int			 r;

	ival = argc > 1 && strcmp(argv[1], "-i") == 0;
	if ((name = getenv("WAYLAND_DISPLAY")) == NULL)
		name = "wayland-0";
	dir = getenv("XDG_RUNTIME_DIR");
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (name[0] == '/')
		r = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", name);
	else
		r = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s",
		    dir != NULL ? dir : "", name);
	if (r < 0 || (size_t)r >= sizeof(sun.sun_path))
		errx(1, "vm_color_client: socket path too long");
	if ((wfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1 ||
	    connect(wfd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "vm_color_client: %s", sun.sun_path);

	req(ID_DISPLAY, 1, 1, ID_REGISTRY, 0, 0, 0);	/* get_registry */
	req(ID_DISPLAY, 0, 1, ID_SYNC, 0, 0, 0);	/* sync */
	flush_out(-1);
	while (!synced)
		events();
	if (compositor == 0 || shm == 0 || wm_base == 0)
		errx(1, "vm_color_client: no wl_compositor, wl_shm or "
		    "xdg_wm_base");

	surface = next_id++;
	xdg_surface = next_id++;
	toplevel = next_id++;
	req(compositor, 0, 1, surface, 0, 0, 0);	/* create_surface */
	/* get_xdg_surface, then get_toplevel */
	req(wm_base, 2, 2, xdg_surface, surface, 0, 0);
	req(xdg_surface, 1, 1, toplevel, 0, 0, 0);
	at = req_begin(toplevel, 2);			/* set_title */
	put_str("vm_color_client");
	req_end(at);
	req(surface, 6, 0, 0, 0, 0, 0);		/* commit */
	flush_out(-1);
	for (;;)
		events();
}
