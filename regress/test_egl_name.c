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
 * test_egl_name -- EGL's driver name (EGL_DRIVER_NAME_EXT) answered with
 * no screen made for it (mesa.patch).  wlroots asks for it at each EGL
 * display, only to log it (render/egl.c); Mesa made a whole screen of
 * the device to answer, and on virtio-gpu a screen is a context of the
 * host's: the screen VM's vmm-gfx, which serves one context, refused it
 * at each boot.  Static beside the agent (bin/scrotwmd/Makefile),
 * linked with the Mesa swm-screen links, its ioctl wrapped to count
 * the driver's own calls.
 *
 *	test_egl_name
 *
 * On this box's first render node on i915 or xe (the agent's Mesa is
 * iris alone) with an EGL device, it asks the
 * driver's name, counting the driver's ioctls while it does: none may
 * be made; then the renderer's name, which needs the screen: some must
 * be, or the count proves nothing.  It says
 *
 *	TEST_EGL_NAME <driver> ok
 *
 * or "TEST_EGL_NAME skip: <why>" (no such render node) and
 * exits 0, or what it saw instead and exits 1.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef EGL_DRIVER_NAME_EXT
#define EGL_DRIVER_NAME_EXT	0x335E
#endif
#ifndef EGL_RENDERER_EXT
#define EGL_RENDERER_EXT	0x335F
#endif

/*
 * DRM's ioctls are type 'd'; a driver's own start at DRM_COMMAND_BASE.
 * A request's number is its low byte, its type the next (the kernel's
 * asm-generic/ioctl.h, which musl does not wrap).
 */
#define DRM_TYPE	'd'
#define DRM_CMD_BASE	0x40
#define IOC_NR(r)	((r) & 0xff)
#define IOC_TYPE(r)	(((r) >> 8) & 0xff)

int	__real_ioctl(int, unsigned long, ...);
int	__wrap_ioctl(int, unsigned long, ...);

static int	counting, driver_calls;

int
__wrap_ioctl(int fd, unsigned long req, ...)
{
	va_list	 ap;
	void	*arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (counting && IOC_TYPE(req) == DRM_TYPE &&
	    IOC_NR(req) >= DRM_CMD_BASE)
		driver_calls++;
	return (__real_ioctl(fd, req, arg));
}

/*
 * Whether node, a render node's path, is on a driver this Mesa has: the
 * agent's is iris alone, for i915 and xe (mk/agent.mk).
 */
static int
ours(const char *node)
{
	char	path[PATH_MAX], drv[PATH_MAX], n[PATH_MAX];
	ssize_t	len;

	(void)snprintf(n, sizeof(n), "%s", node);
	(void)snprintf(path, sizeof(path), "/sys/class/drm/%s/device/driver",
	    basename(n));
	if ((len = readlink(path, drv, sizeof(drv) - 1)) <= 0)
		return (0);
	drv[len] = '\0';
	return (strcmp(basename(drv), "i915") == 0 ||
	    strcmp(basename(drv), "xe") == 0);
}

int
main(void)
{
	PFNEGLQUERYDEVICESEXTPROC	 devices;
	PFNEGLQUERYDEVICESTRINGEXTPROC	 string;
	EGLDeviceEXT			 dev[8], d = EGL_NO_DEVICE_EXT;
	EGLint				 n, i;
	const char			*node, *exts, *name, *renderer;
	int				 name_calls;

	devices = (PFNEGLQUERYDEVICESEXTPROC)
	    eglGetProcAddress("eglQueryDevicesEXT");
	string = (PFNEGLQUERYDEVICESTRINGEXTPROC)
	    eglGetProcAddress("eglQueryDeviceStringEXT");
	if (devices == NULL || string == NULL ||
	    !devices(sizeof(dev) / sizeof(dev[0]), dev, &n)) {
		printf("TEST_EGL_NAME skip: no EGL device query\n");
		return (0);
	}
	for (i = 0; i < n && d == EGL_NO_DEVICE_EXT; i++) {
		exts = string(dev[i], EGL_EXTENSIONS);
		node = string(dev[i], EGL_DRM_RENDER_NODE_FILE_EXT);
		if (exts != NULL && node != NULL && node[0] != '\0' &&
		    ours(node) &&
		    strstr(exts, "EGL_EXT_device_persistent_id") != NULL)
			d = dev[i];
	}
	if (d == EGL_NO_DEVICE_EXT) {
		printf("TEST_EGL_NAME skip: no render node on i915 or xe with "
		    "an EGL device\n");
		return (0);
	}
	counting = 1;
	name = string(d, EGL_DRIVER_NAME_EXT);
	name_calls = driver_calls;
	driver_calls = 0;
	renderer = string(d, EGL_RENDERER_EXT);
	counting = 0;
	if (name == NULL || name[0] == '\0') {
		printf("TEST_EGL_NAME no driver name\n");
		return (1);
	}
	if (name_calls != 0) {
		printf("TEST_EGL_NAME %s: its name made a screen, %d driver "
		    "ioctls\n", name, name_calls);
		return (1);
	}
	if (renderer == NULL || driver_calls == 0) {
		printf("TEST_EGL_NAME the renderer's name made no screen: "
		    "the count proves nothing\n");
		return (1);
	}
	/* The name asked first is kept when the screen's info comes. */
	if (strcmp(string(d, EGL_DRIVER_NAME_EXT), name) != 0) {
		printf("TEST_EGL_NAME the driver's name changed\n");
		return (1);
	}
	printf("TEST_EGL_NAME %s ok\n", name);
	return (0);
}
