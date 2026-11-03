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
 * gpu-probe -- the compute proof of a VM with a whole NVIDIA GPU
 * (doc/design-gpu-compute.md, decision 4): CUDA's driver API, opened at
 * run time from the root's libcuda (no toolkit, no header), adds two
 * vectors of PROBE_N floats on the GPU with a kernel written in PTX
 * here, and checks every sum.  One line on stdout, the proof or the
 * step that failed with CUDA's own error code; exit 0 or 1.  Built for
 * glibc in the glibc root, as the archive's compositor is, and carried
 * in the gpu-fw archive; PID 1 runs it as the session's user, once,
 * in a compute session.
 */

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROBE_N		(1 << 20)
#define PROBE_BLOCK	256

/* CUDA's driver API, the few entries used, by their versioned names. */
typedef int		CUresult;
typedef int		CUdevice;
typedef void		*CUcontext;
typedef void		*CUmodule;
typedef void		*CUfunction;
typedef unsigned long long CUdeviceptr;

static CUresult	(*p_cuInit)(unsigned int);
static CUresult	(*p_cuDriverGetVersion)(int *);
static CUresult	(*p_cuDeviceGetCount)(int *);
static CUresult	(*p_cuDeviceGet)(CUdevice *, int);
static CUresult	(*p_cuDeviceGetName)(char *, int, CUdevice);
static CUresult	(*p_cuCtxCreate)(CUcontext *, unsigned int, CUdevice);
static CUresult	(*p_cuCtxDestroy)(CUcontext);
static CUresult	(*p_cuModuleLoadData)(CUmodule *, const void *);
static CUresult	(*p_cuModuleGetFunction)(CUfunction *, CUmodule, const char *);
static CUresult	(*p_cuMemAlloc)(CUdeviceptr *, size_t);
static CUresult	(*p_cuMemFree)(CUdeviceptr);
static CUresult	(*p_cuMemcpyHtoD)(CUdeviceptr, const void *, size_t);
static CUresult	(*p_cuMemcpyDtoH)(void *, CUdeviceptr, size_t);
static CUresult	(*p_cuLaunchKernel)(CUfunction, unsigned int, unsigned int,
		    unsigned int, unsigned int, unsigned int, unsigned int,
		    unsigned int, void *, void **, void **);
static CUresult	(*p_cuCtxSynchronize)(void);

/* The kernel: c[i] = a[i] + b[i] for i < n, one thread an element. */
static const char ptx[] =
    ".version 7.0\n"
    ".target sm_52\n"
    ".address_size 64\n"
    ".visible .entry add(.param .u64 a, .param .u64 b, .param .u64 c,\n"
    "    .param .u32 n)\n"
    "{\n"
    "	.reg .pred %p;\n"
    "	.reg .b32 %r<6>;\n"
    "	.reg .f32 %f<4>;\n"
    "	.reg .b64 %rd<10>;\n"
    "	ld.param.u64 %rd1, [a];\n"
    "	ld.param.u64 %rd2, [b];\n"
    "	ld.param.u64 %rd3, [c];\n"
    "	ld.param.u32 %r1, [n];\n"
    "	mov.u32 %r2, %ctaid.x;\n"
    "	mov.u32 %r3, %ntid.x;\n"
    "	mov.u32 %r4, %tid.x;\n"
    "	mad.lo.s32 %r5, %r2, %r3, %r4;\n"
    "	setp.ge.u32 %p, %r5, %r1;\n"
    "	@%p bra DONE;\n"
    "	cvta.to.global.u64 %rd4, %rd1;\n"
    "	cvta.to.global.u64 %rd5, %rd2;\n"
    "	cvta.to.global.u64 %rd6, %rd3;\n"
    "	mul.wide.u32 %rd7, %r5, 4;\n"
    "	add.s64 %rd8, %rd4, %rd7;\n"
    "	ld.global.f32 %f1, [%rd8];\n"
    "	add.s64 %rd9, %rd5, %rd7;\n"
    "	ld.global.f32 %f2, [%rd9];\n"
    "	add.f32 %f3, %f1, %f2;\n"
    "	add.s64 %rd8, %rd6, %rd7;\n"
    "	st.global.f32 [%rd8], %f3;\n"
    "DONE:\n"
    "	ret;\n"
    "}\n";

static int
fail(const char *step, CUresult r)
{
	printf("cuda: %s failed: %d\n", step, r);
	return (1);
}

static void *
sym(void *lib, const char *name)
{
	void	*s;

	if ((s = dlsym(lib, name)) == NULL) {
		printf("cuda: libcuda has no %s\n", name);
		exit(1);
	}
	return (s);
}

static uint64_t
now_us(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

int
main(void)
{
	static float	a[PROBE_N], b[PROBE_N], c[PROBE_N];
	CUdeviceptr	da, db, dc;
	CUcontext	ctx;
	CUmodule	mod;
	CUfunction	fn;
	CUdevice	dev;
	CUresult	r;
	void		*lib, *args[4];
	char		name[128];
	unsigned int	n = PROBE_N;
	uint64_t	t0, t1;
	int		ver, count, i, bad = 0;

	(void)setvbuf(stdout, NULL, _IOLBF, 0);
	if ((lib = dlopen("libcuda.so.1", RTLD_NOW)) == NULL) {
		printf("cuda: no libcuda.so.1: %s\n", dlerror());
		return (1);
	}
	p_cuInit = sym(lib, "cuInit");
	p_cuDriverGetVersion = sym(lib, "cuDriverGetVersion");
	p_cuDeviceGetCount = sym(lib, "cuDeviceGetCount");
	p_cuDeviceGet = sym(lib, "cuDeviceGet");
	p_cuDeviceGetName = sym(lib, "cuDeviceGetName");
	p_cuCtxCreate = sym(lib, "cuCtxCreate_v2");
	p_cuCtxDestroy = sym(lib, "cuCtxDestroy_v2");
	p_cuModuleLoadData = sym(lib, "cuModuleLoadData");
	p_cuModuleGetFunction = sym(lib, "cuModuleGetFunction");
	p_cuMemAlloc = sym(lib, "cuMemAlloc_v2");
	p_cuMemFree = sym(lib, "cuMemFree_v2");
	p_cuMemcpyHtoD = sym(lib, "cuMemcpyHtoD_v2");
	p_cuMemcpyDtoH = sym(lib, "cuMemcpyDtoH_v2");
	p_cuLaunchKernel = sym(lib, "cuLaunchKernel");
	p_cuCtxSynchronize = sym(lib, "cuCtxSynchronize");

	t0 = now_us();
	if ((r = p_cuInit(0)) != 0)
		return (fail("cuInit", r));
	if ((r = p_cuDriverGetVersion(&ver)) != 0)
		return (fail("cuDriverGetVersion", r));
	if ((r = p_cuDeviceGetCount(&count)) != 0)
		return (fail("cuDeviceGetCount", r));
	if (count < 1) {
		printf("cuda %d.%d: no device\n", ver / 1000, ver % 1000 / 10);
		return (1);
	}
	if ((r = p_cuDeviceGet(&dev, 0)) != 0)
		return (fail("cuDeviceGet", r));
	if ((r = p_cuDeviceGetName(name, sizeof(name), dev)) != 0)
		return (fail("cuDeviceGetName", r));
	if ((r = p_cuCtxCreate(&ctx, 0, dev)) != 0)
		return (fail("cuCtxCreate", r));
	if ((r = p_cuModuleLoadData(&mod, ptx)) != 0)
		return (fail("cuModuleLoadData (the PTX)", r));
	if ((r = p_cuModuleGetFunction(&fn, mod, "add")) != 0)
		return (fail("cuModuleGetFunction", r));
	for (i = 0; i < PROBE_N; i++) {
		a[i] = (float)i;
		b[i] = (float)(PROBE_N - i);
	}
	if ((r = p_cuMemAlloc(&da, sizeof(a))) != 0 ||
	    (r = p_cuMemAlloc(&db, sizeof(b))) != 0 ||
	    (r = p_cuMemAlloc(&dc, sizeof(c))) != 0)
		return (fail("cuMemAlloc", r));
	if ((r = p_cuMemcpyHtoD(da, a, sizeof(a))) != 0 ||
	    (r = p_cuMemcpyHtoD(db, b, sizeof(b))) != 0)
		return (fail("cuMemcpyHtoD", r));
	args[0] = &da;
	args[1] = &db;
	args[2] = &dc;
	args[3] = &n;
	if ((r = p_cuLaunchKernel(fn, (PROBE_N + PROBE_BLOCK - 1) /
	    PROBE_BLOCK, 1, 1, PROBE_BLOCK, 1, 1, 0, NULL, args, NULL)) != 0)
		return (fail("cuLaunchKernel", r));
	if ((r = p_cuCtxSynchronize()) != 0)
		return (fail("cuCtxSynchronize", r));
	if ((r = p_cuMemcpyDtoH(c, dc, sizeof(c))) != 0)
		return (fail("cuMemcpyDtoH", r));
	t1 = now_us();
	for (i = 0; i < PROBE_N; i++)
		if (c[i] != (float)PROBE_N)
			bad++;
	(void)p_cuMemFree(da);
	(void)p_cuMemFree(db);
	(void)p_cuMemFree(dc);
	(void)p_cuCtxDestroy(ctx);
	if (bad != 0) {
		printf("cuda %d.%d: %s: %d of %d sums wrong\n", ver / 1000,
		    ver % 1000 / 10, name, bad, PROBE_N);
		return (1);
	}
	printf("cuda %d.%d: %s: %d floats added on the GPU, every sum right, "
	    "in %llu ms\n", ver / 1000, ver % 1000 / 10, name, PROBE_N,
	    (unsigned long long)((t1 - t0) / 1000));
	return (0);
}
