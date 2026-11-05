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
 * vm_d0 -- the stand-in for dom0 in the measure
 * (doc/design-vfio-copyout.md, "The measure", decision 11), linked into
 * vm_wire_test's hold mode as vm_d0.  It does what swm-wl does with a
 * VM's window on a display GPU with no LLC (an Intel Meteor Lake):
 * at each of its own 60 Hz output frames, when a FRAME_DAMAGE came since
 * the last, the whole frame uploaded into a texture from the window and
 * drawn, and glFinish; the time of that is its ms a frame, set against
 * the bench's d0 (doc/gpu.md).  It neither paces the guest nor answers a
 * frame.
 *
 * The test page (regress/vm_d0.html) draws its frame counter in a strip
 * at its top and one at its bottom (vm_d0_strip.c reads them).  At each
 * upload the stand-in reads the top strip just before it and the bottom
 * just after, so a frame the guest wrote while the upload read is seen as
 * torn; an output frame with no upload shows the last one again, and is
 * not counted.  The record holds each upload's two counters and time; a
 * "count" line says, for the uploads whose top counter is c0 to c1, the
 * distinct counters shown a second over the page's span, the torn ones,
 * the timer periods missed, and the uploads' time:
 *
 *	WIRE D0 COUNT name shown N fps F, uploads U, torn K, unread R,
 *	    missed M, upload mean A ms p99 P ms
 */

#include "vm_d0.h"

#include <sys/timerfd.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define D0_PERIOD_NS	16666667	/* 60 Hz */
static uint64_t		 missed;	/* timer periods since the last upload */
static int		 tfd = -1, damaged;
static int		 row_top = -1, row_bot = -1;
static GLuint		 tex, rtex, fbo;
static uint64_t		 tw, th;		/* the textures' size */

static uint64_t
d0_now_us(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

/* The render node of the host's Intel GPU (i915 or xe), opened. */
static int
intel_node(char *name, size_t len)
{
	DIR		*d;
	struct dirent	*de;
	char		 path[PATH_MAX], link[PATH_MAX], *drv;
	ssize_t		 n;
	int		 fd = -1;

	if ((d = opendir("/sys/class/drm")) == NULL)
		err(1, "d0: /sys/class/drm");
	while (fd < 0 && (de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "renderD", 7) != 0)
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/class/drm/%s/device/driver", de->d_name);
		if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
			continue;
		link[n] = '\0';
		drv = strrchr(link, '/');
		drv = drv == NULL ? link : drv + 1;
		if (strcmp(drv, "i915") != 0 && strcmp(drv, "xe") != 0)
			continue;
		(void)snprintf(path, sizeof(path), "/dev/dri/%s", de->d_name);
		if ((fd = open(path, O_RDWR | O_CLOEXEC)) >= 0 &&
		    snprintf(name, len, "%s (%s)", de->d_name, drv) >= (int)len)
			warnx("d0: %s: its name cut to %zu bytes", de->d_name,
			    len - 1);
	}
	(void)closedir(d);
	if (fd < 0)
		errx(1, "d0: no Intel render node");
	return (fd);
}

static GLuint
shader(GLenum type, const char *src)
{
	GLuint	s;
	GLint	ok;

	s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok)
		errx(1, "d0: a shader did not compile");
	return (s);
}

int
d0_open(void)
{
	static const GLfloat	 quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	static const EGLint	 ca[] = { EGL_CONTEXT_CLIENT_VERSION, 2,
				    EGL_NONE };
	const char		*vs = "attribute vec2 p; varying vec2 uv;"
				    "void main() { uv = p * 0.5 + 0.5;"
				    " gl_Position = vec4(p, 0.0, 1.0); }";
	const char		*fs = "precision mediump float;"
				    " varying vec2 uv; uniform sampler2D t;"
				    "void main() {"
				    " gl_FragColor = texture2D(t, uv); }";
	PFNEGLGETPLATFORMDISPLAYEXTPROC	gpd;
	struct itimerspec	 its;
	EGLDisplay		 dpy;
	EGLContext		 ctx;
	struct gbm_device	*gbm;
	char			 node[64];
	GLuint			 prog;
	EGLint			 major, minor;
	int			 fd;

	fd = intel_node(node, sizeof(node));
	if ((gbm = gbm_create_device(fd)) == NULL)
		errx(1, "d0: gbm_create_device");
	gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    eglGetProcAddress("eglGetPlatformDisplayEXT");
	if (gpd == NULL ||
	    (dpy = gpd(EGL_PLATFORM_GBM_KHR, gbm, NULL)) == EGL_NO_DISPLAY ||
	    !eglInitialize(dpy, &major, &minor) ||
	    !eglBindAPI(EGL_OPENGL_ES_API) ||
	    (ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT,
	    ca)) == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		errx(1, "d0: no GLES2 context on %s (0x%x)", node,
		    eglGetError());
	if (strstr((const char *)glGetString(GL_EXTENSIONS),
	    "GL_EXT_texture_format_BGRA8888") == NULL ||
	    strstr((const char *)glGetString(GL_EXTENSIONS),
	    "GL_EXT_unpack_subimage") == NULL)
		errx(1, "d0: %s has no BGRA textures or unpack row length",
		    node);
	prog = glCreateProgram();
	glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(prog, 0, "p");
	glLinkProgram(prog);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glGenTextures(1, &tex);
	glGenTextures(1, &rtex);
	glGenFramebuffers(1, &fbo);

	if ((tfd = timerfd_create(CLOCK_MONOTONIC,
	    TFD_CLOEXEC | TFD_NONBLOCK)) == -1)
		err(1, "d0: timerfd_create");
	memset(&its, 0, sizeof(its));
	its.it_value.tv_nsec = D0_PERIOD_NS;
	its.it_interval.tv_nsec = D0_PERIOD_NS;
	if (timerfd_settime(tfd, 0, &its, NULL) != 0)
		err(1, "d0: timerfd_settime");
	printf("WIRE D0 GL %s on %s, 60 Hz\n", glGetString(GL_RENDERER),
	    node);
	(void)fflush(stdout);
	return (tfd);
}

void
d0_frame(void)
{
	damaged = 1;
}

/* The texture the window uploads into and the one it draws to, w x h. */
static void
d0_size(uint64_t w, uint64_t h)
{
	if (w == tw && h == th)
		return;
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, (GLsizei)w, (GLsizei)h, 0,
	    GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL);
	glBindTexture(GL_TEXTURE_2D, rtex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0,
	    GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_TEXTURE_2D, rtex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
	    GL_FRAMEBUFFER_COMPLETE)
		errx(1, "d0: the output texture is not a framebuffer");
	glViewport(0, 0, (GLsizei)w, (GLsizei)h);
	tw = w;
	th = h;
}

void
d0_tick(const uint8_t *win, size_t winlen, uint64_t w, uint64_t h,
    uint64_t stride)
{
	struct d0_rec	r;
	uint64_t	n, t0;

	if (read(tfd, &n, sizeof(n)) != sizeof(n))
		return;		/* not yet: EAGAIN */
	missed += n - 1;
	if (!damaged)
		return;		/* the last upload stays shown */
	damaged = 0;
	if (win == NULL || w == 0 || h == 0 || w > INT32_MAX / 4 ||
	    h > INT32_MAX || stride < w * 4 || stride % 4 != 0 ||
	    h > winlen / stride)
		return;
	r.top = d0_strip(win, w, h, stride, 1, &row_top);
	t0 = d0_now_us();
	d0_size(w, h);
	glBindTexture(GL_TEXTURE_2D, tex);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, (GLint)(stride / 4));
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h,
	    GL_BGRA_EXT, GL_UNSIGNED_BYTE, win);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
	r.bot = d0_strip(win, w, h, stride, 0, &row_bot);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glFinish();
	r.up_us = (uint32_t)(d0_now_us() - t0);
	r.missed = (uint32_t)missed;
	missed = 0;
	if (d0_rec_add(&r) != 0)
		errx(1, "d0: the record is full (%u uploads)", D0_REC_MAX);
}

int
d0_line(const char *line)
{
	struct d0_sum	s;
	char		name[64];
	long		c0, c1, span;

	if (strcmp(line, "mark") == 0) {
		d0_rec_reset();
		row_top = row_bot = -1;
		printf("WIRE D0 MARK\n");
		(void)fflush(stdout);
		return (1);
	}
	if (strncmp(line, "count ", 6) != 0)
		return (0);
	if (sscanf(line + 6, "%63s %ld %ld %ld", name, &c0, &c1, &span) != 4 ||
	    c0 < 0 || c1 < c0 || span <= 0)
		errx(1, "d0: not count name c0 c1 span_ms: %s", line);
	if (d0_rec_sum(c0, c1, span, &s) != 0)
		err(1, "d0: count");
	printf("WIRE D0 COUNT %s shown %zu fps %.1f, uploads %zu, torn %zu, "
	    "unread %zu, missed %zu, upload mean %.2f ms p99 %.2f ms\n", name,
	    s.shown, s.fps, s.uploads, s.torn, s.unread, s.missed, s.up_mean,
	    s.up_p99);
	(void)fflush(stdout);
	return (1);
}
