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
 * test_vdrm -- libvdrm, the native-context backend's link to the host,
 * given no device file in the static Mesa build
 * (doc/design-vm-guest-gpu.md): it makes no device and touches no
 * vtest socket.  Static in the musl root beside the agent
 * (bin/scrotwmd/Makefile), linked with the Mesa archive the agent and
 * swm-wl take libvdrm from.
 *
 *	test_vdrm
 *
 * Run where /tmp is its own (test_build.sh: a user and mount namespace
 * with a tmpfs there), it listens at vtest's socket, asks libvdrm for an
 * i915 context's device with no file, and says
 *
 *	TEST_VDRM device none, socket untouched
 *
 * or what it saw instead.  Upstream's libvdrm connects there, sends its
 * first request and waits for the answer for ever: the caller's timeout
 * ends that.
 */

#include <sys/socket.h>
#include <sys/un.h>

#include <err.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VTEST_SOCKET	"/tmp/.virgl_test"	/* Mesa's vtest_protocol.h */
#define VDRM_I915	3			/* VIRTGPU_DRM_CONTEXT_I915 */

/* Mesa's src/virtio/vdrm/vdrm.h: the device is opaque here. */
struct vdrm_device;
struct vdrm_device	*vdrm_device_connect(int, uint32_t);

int
main(void)
{
	struct sockaddr_un	 un;
	struct vdrm_device	*dev;
	int			 s, c;

	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
	    0)) == -1)
		err(1, "socket");
	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	(void)snprintf(un.sun_path, sizeof(un.sun_path), "%s", VTEST_SOCKET);
	if (bind(s, (struct sockaddr *)&un, sizeof(un)) != 0 ||
	    listen(s, 1) != 0)
		err(1, "%s", VTEST_SOCKET);

	dev = vdrm_device_connect(-1, VDRM_I915);
	c = accept(s, NULL, NULL);
	printf("TEST_VDRM device %s, socket %s\n", dev == NULL ? "none" :
	    "made", c == -1 && errno == EAGAIN ? "untouched" : "connected");
	return (dev == NULL && c == -1 ? 0 : 1);
}
