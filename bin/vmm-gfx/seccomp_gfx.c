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
 * vmm-gfx's seccomp list (doc/design-vmm-gfx.md, "vmm-gfx's seccomp
 * list"), installed with TSYNC at HELLO, after virglrenderer's start and
 * the probe and before CAPSET: a CAPSET at the VMM proves the list is
 * in, on every thread vmm-gfx has.  What comes after HELLO is what the
 * guest steers: a context's DRM file, its commands, its blobs and their
 * fences, and the VMM's messages.
 *
 * The list is a census's, as the VMM's is (vmm/seccomp_vmm.c): a build
 * with -DSWM_GFX_CENSUS (make VMM_GFX_CENSUS=1) installs it with
 * SECCOMP_RET_LOG, every test runs under it, and the kernel's audit log
 * names each call missing.  The shipped binary kills the whole process on
 * a refused call: a virglrenderer thread killed alone would leave fences
 * that never signal.
 *
 * Native context's list.  It holds no Vulkan driver's calls: native
 * context runs no Mesa on the host.  ioctl answers the i915 requests the
 * backend passes for the guest (virglrenderer's i915_ccmd.c, its list of
 * simple ioctls and its GEM, context and execbuffer handlers, the
 * memory-region query among them), and the DRM file's own (client name,
 * GEM close, PRIME).  Never, whatever a census finds: i915's perf open
 * (the OA counters are a side channel on the whole GPU), GEM open and
 * flink (global buffer names), set master, and every mode-setting
 * request; regress/test_vgfx refuses each.
 *
 * The filter cannot see a path: open reaches what the root holds, the
 * render node alone (and, read before the list, the sysfs subset
 * virglrenderer's probe of the device reads).  It is held to the flags of
 * gfx_node_open.
 */

#include "bin/vmm-gfx/gfx.h"
#include "lib/libsession/seccomp.h"
#include "vmm/virtio_mmio.h"		/* VGPU_CAPSET_DRM */

#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <linux/seccomp.h>

#include <errno.h>
#include <fcntl.h>
#include <sched.h>			/* CLONE_*, with _GNU_SOURCE */
#include <string.h>
#include <unistd.h>			/* SEEK_END */

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS	0x80000000U
#endif

/*
 * An ioctl request as the kernel sees it from musl, whose ioctl takes
 * the request as an int: one with its top bit set (every _IOR and _IOWR)
 * reaches the syscall sign-extended.
 */
#define GFX_IOC(r)	((uint64_t)(int64_t)(int32_t)(uint32_t)(r))
#define GFX_IOCTL(r)	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, GFX_IOC(r))

/*
 * musl's pthread_create, and C11's thrd_create over it, which
 * virglrenderer's fence threads use: a thread, nothing more.
 */
#define GFX_THREAD	(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | \
			 CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS |	\
			 CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID |	\
			 CLONE_DETACHED)

/* The render node's open: gfx_node_open's flags (musl adds LARGEFILE). */
#define GFX_OPEN	(O_RDWR | O_CLOEXEC | O_NOCTTY)

static const struct seccomp_rule gfx_rules[] = {
	/*
	 * The wire: the socket read, each answer written, MAP_REPLY's
	 * descriptor sent; the wake pipe, read and written; the log
	 * (musl's stdio writes with writev).
	 */
	SECCOMP_ALLOW(SYS_read),
	SECCOMP_ALLOW(SYS_write),
	SECCOMP_ALLOW(SYS_writev),
	SECCOMP_ALLOW_ARG(SYS_sendmsg, 2, 0),
#ifdef SYS_poll
	SECCOMP_ALLOW(SYS_poll),	/* the main loop, a fence thread's */
#endif
	SECCOMP_ALLOW(SYS_ppoll),
	SECCOMP_ALLOW(SYS_close),
	/*
	 * Memory: the heap (musl's malloc maps and unmaps, and moves a
	 * large block with mremap), a thread's stack and its guard, a
	 * blob mapped to be faulted in (MADV_POPULATE_WRITE).  Never an
	 * executable page: mmap and mprotect are held to the prot words
	 * those take.
	 */
	SECCOMP_ALLOW(SYS_brk),
	SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_NONE),
	SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_READ),
	SECCOMP_ALLOW_ARG(SYS_mmap, 2, PROT_READ | PROT_WRITE),
	SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_NONE),
	SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_READ),
	SECCOMP_ALLOW_ARG(SYS_mprotect, 2, PROT_READ | PROT_WRITE),
	SECCOMP_ALLOW(SYS_munmap),
	SECCOMP_ALLOW(SYS_mremap),	/* musl's realloc of a large block */
	SECCOMP_ALLOW(SYS_madvise),
	/*
	 * Native context's shared page: a sealed memfd
	 * (drm_context_get_shmem_blob), sized, sealed, its descriptor
	 * duplicated for MAP (fcntl F_DUPFD_CLOEXEC).
	 */
	SECCOMP_ALLOW(SYS_memfd_create),
	SECCOMP_ALLOW(SYS_ftruncate),
	SECCOMP_ALLOW(SYS_fcntl),
	/*
	 * A blob of another context attached: its dma-buf imported, its size
	 * read at its end (i915_resource.c, i915_renderer_attach_resource).
	 */
	SECCOMP_ALLOW_ARG(SYS_lseek, 2, SEEK_END),
	/* Each guest program's DRM file: the render node, opened again. */
#ifdef SYS_open
	SECCOMP_ALLOW_ARG(SYS_open, 1, GFX_OPEN),
	SECCOMP_ALLOW_ARG(SYS_open, 1, GFX_OPEN | O_LARGEFILE),
#endif
	SECCOMP_ALLOW_ARG(SYS_openat, 2, GFX_OPEN),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, GFX_OPEN | O_LARGEFILE),
	/*
	 * Threads: a timeline's fence thread, made at its ring's first
	 * execbuffer (i915_ccmd.c, drm_timeline_init), which names itself
	 * first (drm_fence.c thread_sync, u_thread_setname): musl's
	 * pthread_setname_np of its own thread is prctl(PR_SET_NAME).
	 */
	SECCOMP_ALLOW_ARG(SYS_clone, 0, GFX_THREAD),
	SECCOMP_ALLOW_ARG(SYS_prctl, 0, PR_SET_NAME),
	SECCOMP_ALLOW(SYS_futex),
	SECCOMP_ALLOW(SYS_set_robust_list),
	SECCOMP_ALLOW(SYS_rt_sigprocmask),
	SECCOMP_ALLOW(SYS_rt_sigreturn),
	SECCOMP_ALLOW(SYS_restart_syscall),
	SECCOMP_ALLOW(SYS_clock_gettime),	/* where the vDSO falls back */
	SECCOMP_ALLOW(SYS_exit),
	SECCOMP_ALLOW(SYS_exit_group),

	/* The DRM file: its name, its buffers closed, PRIME. */
	GFX_IOCTL(DRM_IOCTL_SET_CLIENT_NAME),
	GFX_IOCTL(DRM_IOCTL_GEM_CLOSE),
	GFX_IOCTL(DRM_IOCTL_PRIME_HANDLE_TO_FD),
	GFX_IOCTL(DRM_IOCTL_PRIME_FD_TO_HANDLE),
	/*
	 * A context's start, its default context made non-persistent
	 * (i915_ccmd_default_context); the guest's own SETPARAM, through
	 * i915_ccmd_ioctl_simple.
	 */
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM),
	/* The guest's QUERYPARAM (the probe's query comes before the list). */
	GFX_IOCTL(DRM_IOCTL_I915_QUERY),
	/* The guest's requests (i915_ccmd.c). */
	GFX_IOCTL(DRM_IOCTL_I915_GETPARAM),
	GFX_IOCTL(DRM_IOCTL_I915_REG_READ),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_GET_APERTURE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_SET_TILING),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_GET_TILING),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_SET_DOMAIN),
	GFX_IOCTL(DRM_IOCTL_I915_GET_RESET_STATS),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_VM_CREATE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_VM_DESTROY),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CREATE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CREATE_EXT),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_EXECBUFFER2_WR),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_BUSY),
};

#define NGFX_RULES	(int)(sizeof(gfx_rules) / sizeof(gfx_rules[0]))
_Static_assert(sizeof(gfx_rules) / sizeof(gfx_rules[0]) <=
    SECCOMP_MAX_RULES, "vmm-gfx's rules exceed SECCOMP_MAX_RULES");

int
gfx_seccomp_install(uint32_t capset)
{
	uint32_t	deny = SECCOMP_RET_KILL_PROCESS;

#ifdef SWM_GFX_CENSUS
	/* The census build: log instead of deny.  Never shipped. */
	gfx_log("seccomp: census build, denials are logged, not refused");
	deny = SECCOMP_RET_LOG;
#endif
	if (capset != VGPU_CAPSET_DRM) {
		gfx_log("seccomp: no list for capset %u", capset);
		return (-1);
	}
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		gfx_log("PR_SET_NO_NEW_PRIVS: %s", strerror(errno));
		return (-1);
	}
	if (seccomp_install_rules(gfx_rules, NGFX_RULES, deny) != 0) {
		gfx_log("seccomp filter: %s", strerror(errno));
		return (-1);
	}
	return (0);
}
