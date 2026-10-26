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
 * egl_release.so -- test_e2e's copy leg preloads it into scrotwmd: each
 * eglMakeCurrent that makes no context current, a release, adds a line
 * to the file SWM_EGL_RELEASES names.  NVIDIA's release waits for the
 * context's work, so the copy-out keeps the renderer's context current
 * (doc/design-vfio-copyout.md, "The measure"); the leg counts the lines.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <EGL/egl.h>

EGLBoolean	eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);

EGLBoolean
eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read,
    EGLContext ctx)
{
	static EGLBoolean	(*real)(EGLDisplay, EGLSurface, EGLSurface,
				    EGLContext);
	const char		*p;
	int			 fd;

	if (real == NULL &&
	    (real = (EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface,
	    EGLContext))dlsym(RTLD_NEXT, "eglMakeCurrent")) == NULL)
		return (EGL_FALSE);
	if (ctx == EGL_NO_CONTEXT && (p = getenv("SWM_EGL_RELEASES")) != NULL &&
	    (fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
	    0644)) >= 0) {
		(void)write(fd, "r\n", 2);
		(void)close(fd);
	}
	return (real(dpy, draw, read, ctx));
}
