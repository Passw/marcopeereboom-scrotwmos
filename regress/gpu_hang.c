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
 * gpu_hang -- hang blame's guest program (doc/design-gpu-blame.md, "The
 * measure").  Dynamic, against the root's glibc, so it draws with
 * the Mesa the root's loader finds: native context's in a VM, the box's
 * own in a container.  EGL surfaceless, GLES 3.0, a robust context that
 * loses itself on a reset.
 *
 *	gpu_hang hang		one draw whose shader loops for ever; then
 *				its own reset waited for, at most 10 s
 *	gpu_hang abandon	the same draw, flushed, and exit at once
 *	gpu_hang probe secs	small frames, each finished; each stall
 *				over 50 ms said, and the reset status
 *
 * hang says, one line each: "gpu_hang: renderer <string>", "gpu_hang:
 * reset <guilty|innocent|unknown|none> after <ms> ms", and exits 0 when
 * its context was reset, 1 when no reset came in 10 s, 2 on an error.
 * A new process each run gives a new context, so i915's bans of a
 * context do not stop the next hang.
 */

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#ifndef GL_GUILTY_CONTEXT_RESET
#define GL_GUILTY_CONTEXT_RESET		0x8253
#define GL_INNOCENT_CONTEXT_RESET	0x8254
#define GL_UNKNOWN_CONTEXT_RESET	0x8255
#endif

#define HANG_WAIT_MS	10000	/* its own reset, at most */
#define PROBE_STALL_MS	50	/* a probe frame this long is said */
#define SIZE		1024	/* the hang's target, square */

static GLenum	(*reset_status)(void);

static double
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6);
}

static const char *
reset_name(GLenum r)
{
	switch (r) {
	case GL_NO_ERROR:
		return ("none");
	case GL_GUILTY_CONTEXT_RESET:
		return ("guilty");
	case GL_INNOCENT_CONTEXT_RESET:
		return ("innocent");
	case GL_UNKNOWN_CONTEXT_RESET:
		return ("unknown");
	}
	return ("other");
}

static GLenum
reset_now(void)
{
	return (reset_status != NULL ? reset_status() : GL_NO_ERROR);
}

static void
program(const char *fs)
{
	static const char	*vs = "#version 300 es\n"
	    "in vec2 p; void main() { gl_Position = vec4(p, 0., 1.); }";
	GLuint			 v, f, p;
	GLint			 ok;
	char			 log[512];

	v = glCreateShader(GL_VERTEX_SHADER);
	glShaderSource(v, 1, &vs, NULL);
	glCompileShader(v);
	f = glCreateShader(GL_FRAGMENT_SHADER);
	glShaderSource(f, 1, &fs, NULL);
	glCompileShader(f);
	glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(f, sizeof(log), NULL, log);
		errx(2, "the shader: %s", log);
	}
	p = glCreateProgram();
	glAttachShader(p, v);
	glAttachShader(p, f);
	glBindAttribLocation(p, 0, "p");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok)
		errx(2, "the program does not link");
	glUseProgram(p);
}

/* A robust GLES 3.0 context, current, on the surfaceless platform. */
static void
context(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC	 gpd;
	EGLDisplay			 dpy;
	EGLContext			 ctx;
	EGLConfig			 cfg;
	EGLint				 n;
	static const EGLint		 cattr[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE
	};
	static const EGLint		 xattr[] = {
		EGL_CONTEXT_MAJOR_VERSION, 3,
		EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY,
		EGL_LOSE_CONTEXT_ON_RESET,
		EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE,
		EGL_NONE
	};

	gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    eglGetProcAddress("eglGetPlatformDisplayEXT");
	if (gpd == NULL)
		errx(2, "no eglGetPlatformDisplayEXT");
	dpy = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL))
		errx(2, "no EGL display");
	if (!eglBindAPI(EGL_OPENGL_ES_API))
		errx(2, "no GLES");
	if (!eglChooseConfig(dpy, cattr, &cfg, 1, &n) || n < 1)
		cfg = EGL_NO_CONFIG_KHR;
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
	if (ctx == EGL_NO_CONTEXT)
		errx(2, "no robust GLES 3.0 context");
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		errx(2, "the context cannot be made current");
	reset_status = (GLenum (*)(void))
	    eglGetProcAddress("glGetGraphicsResetStatusEXT");
}

/* A target of side size, and a quad over it. */
static void
target(int size)
{
	static const float	quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	GLuint			fb, rb, vb;

	glGenFramebuffers(1, &fb);
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, size, size);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_RENDERBUFFER, rb);
	glViewport(0, 0, size, size);
	glGenBuffers(1, &vb);
	glBindBuffer(GL_ARRAY_BUFFER, vb);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
}

/*
 * The endless draw: its exit hangs on a uniform the compiler cannot see
 * (s is 1.0), so it can neither remove nor bound the loop.
 */
static void
endless(void)
{
	GLuint	p;
	GLint	cur;

	program("#version 300 es\nprecision highp float;\n"
	    "uniform float s; out vec4 c;\n"
	    "void main() { float a = gl_FragCoord.x;\n"
	    "for (;;) { a = a * s + 1.0; if (a == -1.0) break; }\n"
	    "c = vec4(a); }");
	glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
	p = (GLuint)cur;
	glUniform1f(glGetUniformLocation(p, "s"), 1.0f);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glFlush();
}

static int
hang(void)
{
	GLenum	r = GL_NO_ERROR;
	double	t0;

	t0 = now_ms();
	endless();
	while (now_ms() - t0 < HANG_WAIT_MS) {
		if ((r = reset_now()) != GL_NO_ERROR)
			break;
		{
			struct timespec	ts = { 0, 10 * 1000 * 1000 };

			(void)nanosleep(&ts, NULL);
		}
	}
	printf("gpu_hang: reset %s after %.0f ms\n", reset_name(r),
	    now_ms() - t0);
	return (r != GL_NO_ERROR ? 0 : 1);
}

static int
probe(int secs)
{
	double	t, t0, start, worst = 0;
	long	frames = 0, stalls = 0;

	program("#version 300 es\nprecision mediump float; out vec4 c;\n"
	    "void main() { c = vec4(gl_FragCoord.xy / 256., .5, 1.); }");
	start = t = now_ms();
	while (now_ms() - start < secs * 1e3) {
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glFinish();
		t0 = t;
		t = now_ms();
		frames++;
		if (t - t0 > worst)
			worst = t - t0;
		if (t - t0 > PROBE_STALL_MS) {
			stalls++;
			printf("gpu_hang: probe stall %.0f ms at %.1f s, reset "
			    "%s\n", t - t0, (t - start) / 1e3,
			    reset_name(reset_now()));
		}
	}
	printf("gpu_hang: probe frames %ld stalls %ld worst %.0f ms, reset "
	    "%s\n", frames, stalls, worst, reset_name(reset_now()));
	return (0);
}

int
main(int argc, char *argv[])
{
	if (argc < 2 || (strcmp(argv[1], "hang") != 0 &&
	    strcmp(argv[1], "abandon") != 0 && strcmp(argv[1], "probe") != 0))
		errx(2, "usage: gpu_hang hang | abandon | probe secs");
	setvbuf(stdout, NULL, _IOLBF, 0);
	context();
	target(strcmp(argv[1], "probe") == 0 ? 256 : SIZE);
	printf("gpu_hang: renderer %s\n",
	    (const char *)glGetString(GL_RENDERER));
	if (strcmp(argv[1], "probe") == 0)
		return (probe(argc > 2 ? atoi(argv[2]) : 60));
	if (strcmp(argv[1], "abandon") == 0) {
		endless();
		return (0);
	}
	return (hang());
}
