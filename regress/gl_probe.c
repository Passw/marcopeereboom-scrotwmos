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
 * gl_probe -- what a guest's own program draws with
 * (doc/design-vm-guest-gpu.md).  Dynamic, against the guest root's
 * glibc, so it loads the Mesa the root's loader finds: the overlay's on
 * native context, the root's own elsewhere.  It makes a GLES2 context on
 * an EGL window of the session's Wayland display and prints
 * "GL_RENDERER: <string>".  With -v it first opens VA-API on the render
 * node (libva, loaded with dlopen, so a root without it still probes)
 * and says its vendor, as a browser does before it draws: the renderer
 * must be the same after it.  0 when a renderer is printed, 1 when not.
 *
 * usage: gl_probe [-v] [render-node]
 */

#include <dlfcn.h>
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

static struct wl_compositor	*comp;

static void
global(void *data, struct wl_registry *reg, uint32_t name,
    const char *iface, uint32_t version)
{
	(void)data;
	(void)version;
	if (strcmp(iface, wl_compositor_interface.name) == 0)
		comp = wl_registry_bind(reg, name, &wl_compositor_interface, 1);
}

static void
global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener	reg_listener = {
	global, global_remove
};

/*
 * VA-API on node, its vendor said; the libraries stay loaded, as a
 * browser's do, so what they bring is in the process the probe draws in.
 */
static void
va_probe(const char *node)
{
	void		*va, *drm, *dpy;
	void		*(*get)(int);
	int		 (*init)(void *, int *, int *);
	const char	*(*vendor)(void *);
	int		 fd, maj, min;

	if ((va = dlopen("libva.so.2", RTLD_NOW | RTLD_GLOBAL)) == NULL ||
	    (drm = dlopen("libva-drm.so.2", RTLD_NOW | RTLD_GLOBAL)) == NULL) {
		printf("VA-API: none (%s)\n", dlerror());
		return;
	}
	get = (void *(*)(int))dlsym(drm, "vaGetDisplayDRM");
	init = (int (*)(void *, int *, int *))dlsym(va, "vaInitialize");
	vendor = (const char *(*)(void *))dlsym(va, "vaQueryVendorString");
	if (get == NULL || init == NULL || vendor == NULL) {
		printf("VA-API: no entry points\n");
		return;
	}
	if ((fd = open(node, O_RDWR | O_CLOEXEC)) < 0) {
		printf("VA-API: %s: cannot open\n", node);
		return;
	}
	if ((dpy = get(fd)) == NULL || init(dpy, &maj, &min) != 0) {
		printf("VA-API: no display on %s\n", node);
		return;
	}
	printf("VA-API: %d.%d %s\n", maj, min, vendor(dpy));
}

int
main(int argc, char *argv[])
{
	static const EGLint	 cattr[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_NONE
	};
	static const EGLint	 xattr[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE
	};
	struct wl_display	*wd;
	struct wl_registry	*reg;
	struct wl_surface	*surf;
	struct wl_egl_window	*win;
	EGLDisplay		 ed;
	EGLConfig		 cfg;
	EGLContext		 ctx;
	EGLSurface		 es;
	EGLint			 n;
	const char		*node = "/dev/dri/renderD128", *r;
	int			 c, va = 0;

	while ((c = getopt(argc, argv, "v")) != -1) {
		if (c != 'v')
			errx(1, "usage: gl_probe [-v] [render-node]");
		va = 1;
	}
	if (optind < argc)
		node = argv[optind];
	if (va)
		va_probe(node);
	if ((wd = wl_display_connect(NULL)) == NULL)
		errx(1, "no Wayland display");
	reg = wl_display_get_registry(wd);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	if (wl_display_roundtrip(wd) < 0 || comp == NULL)
		errx(1, "no wl_compositor");
	surf = wl_compositor_create_surface(comp);
	if ((win = wl_egl_window_create(surf, 64, 64)) == NULL)
		errx(1, "no EGL window");
	ed = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wd, NULL);
	if (ed == EGL_NO_DISPLAY || !eglInitialize(ed, NULL, NULL))
		errx(1, "no EGL display");
	if (!eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(ed, cattr, &cfg, 1, &n) || n < 1)
		errx(1, "no GLES2 config");
	if ((ctx = eglCreateContext(ed, cfg, EGL_NO_CONTEXT, xattr)) ==
	    EGL_NO_CONTEXT)
		errx(1, "no GLES2 context");
	es = eglCreateWindowSurface(ed, cfg, (EGLNativeWindowType)win, NULL);
	if (es == EGL_NO_SURFACE || !eglMakeCurrent(ed, es, es, ctx))
		errx(1, "no current context");
	if ((r = (const char *)glGetString(GL_RENDERER)) == NULL)
		errx(1, "no GL_RENDERER");
	printf("GL_RENDERER: %s\n", r);
	(void)fflush(stdout);
	(void)eglMakeCurrent(ed, EGL_NO_SURFACE, EGL_NO_SURFACE,
	    EGL_NO_CONTEXT);
	(void)eglDestroySurface(ed, es);
	(void)eglDestroyContext(ed, ctx);
	(void)eglTerminate(ed);
	wl_egl_window_destroy(win);
	wl_surface_destroy(surf);
	wl_display_disconnect(wd);
	return (0);
}
