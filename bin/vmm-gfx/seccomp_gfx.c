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
 * There are two lists, one a path, each the calls both share (gfx_rules)
 * and its own: -G picks it.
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
 * request, on either path; regress/test_vgfx refuses each.
 *
 * The filter cannot see a path: open reaches what the root holds, the
 * render node alone (and the sysfs subset, which virglrenderer's probe
 * of the device reads before the list).  On native context it is held to
 * the flags of gfx_node_open.
 *
 * Venus's list.  anv runs in vmm-gfx: each guest instance scans the
 * devices again, so the subset is read under the list too, and its own
 * i915 requests, DRM syncobjs and dma-buf sync files are answered.  Never
 * the same five as native context's.
 */

#include "bin/vmm-gfx/gfx.h"
#include "lib/libsession/seccomp.h"
#include "vmm/virtio_mmio.h"		/* VGPU_CAPSET_* */

#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <drm/virtgpu_drm.h>
#include <linux/dma-buf.h>
#include <linux/seccomp.h>
#include <linux/sync_file.h>

#include <errno.h>
#include <fcntl.h>
#include <sched.h>			/* CLONE_*, SCHED_BATCH */
#include <string.h>
#include <unistd.h>			/* SEEK_* */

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

#ifdef GFXVM
/*
 * RESOURCE_CREATE_BLOB as Mesa sends it: its own copy of the uapi
 * (include/drm-uapi/virtgpu_drm.h in Mesa 26.2.3) has blob_hints and a
 * pad at the end, 8 bytes past the root's linux-headers, and the size is
 * in the request's number.  anv's vdrm sends this one; the kernel takes
 * either (drm_ioctl copies what the user's size and its own share).
 */
struct gfx_create_blob_mesa {
	struct drm_virtgpu_resource_create_blob	b;
	uint32_t				blob_hints;
	uint32_t				pad2;
};
_Static_assert(sizeof(struct gfx_create_blob_mesa) == 56,
    "Mesa's RESOURCE_CREATE_BLOB is 56 bytes");
#define GFX_VIRTGPU_CREATE_BLOB	DRM_IOWR(DRM_COMMAND_BASE +		\
				    DRM_VIRTGPU_RESOURCE_CREATE_BLOB,	\
				    struct gfx_create_blob_mesa)
#endif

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
	 * descriptor sent; the frame channel the same, EXPORT_REPLY's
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
	 * read at its end (i915_resource.c, i915_renderer_attach_resource);
	 * an EXPORT's dma-buf, its size read the same before its fault-in.
	 */
	SECCOMP_ALLOW_ARG(SYS_lseek, 2, SEEK_END),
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
};

#ifndef GFXVM
/* Native context's: the backend's i915 requests, for the guest. */
static const struct seccomp_rule nctx_rules[] = {
	/* Each guest program's DRM file: the render node, opened again. */
#ifdef SYS_open
	SECCOMP_ALLOW_ARG(SYS_open, 1, GFX_OPEN),
	SECCOMP_ALLOW_ARG(SYS_open, 1, GFX_OPEN | O_LARGEFILE),
#endif
	SECCOMP_ALLOW_ARG(SYS_openat, 2, GFX_OPEN),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, GFX_OPEN | O_LARGEFILE),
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
#endif

/*
 * Venus's: anv's, as vkr drives it for the guest.  Its census: the real
 * vmm-gfx on Venus under regress/test_vgfx_hw (vkr's contexts, a ring
 * and its thread, the blob imported, an instance, a device and a compute
 * pipeline made through vkr) and anv in a process of its own under
 * this list there (an instance, a device and its queue, memory mapped
 * and exported, a submit and its fence), each in a root as the
 * monitor's (a uid not 0, no /proc), traced with strace on Intel Rocket
 * Lake; then each line read at its caller in anv.  What a guest's own
 * Vulkan work adds beyond that is anv's synchronization, listed from
 * the source (Mesa's vk_drm_syncobj.c, anv's i915 backend).
 */
static const struct seccomp_rule venus_rules[] = {
	/*
	 * Each vkr instance's device scan (libdrm's drmGetDevices2,
	 * vk_instance.c): /dev/dri and the sysfs subset read, their links
	 * and its directories; then the render node, an open of its own for
	 * each device.  The filter cannot see a path: the root holds the
	 * node and the subset alone.  musl's stdio rewinds what it read
	 * ahead with lseek(SEEK_CUR).  Mesa's process name and memory size
	 * (os_misc.c), and i915's perf_stream_paranoid (intel_perf.c, whose
	 * geteuid follows it), read /proc, which the root does not hold.
	 */
#ifdef SYS_open
	SECCOMP_ALLOW_ARG(SYS_open, 1, O_RDONLY),
	SECCOMP_ALLOW_ARG(SYS_open, 1, O_RDONLY | O_LARGEFILE),
	SECCOMP_ALLOW_ARG(SYS_open, 1, O_RDONLY | O_CLOEXEC | O_DIRECTORY),
	SECCOMP_ALLOW_ARG(SYS_open, 1, O_RDONLY | O_CLOEXEC | O_DIRECTORY |
	    O_LARGEFILE),
	SECCOMP_ALLOW_ARG(SYS_open, 1, O_RDWR | O_CLOEXEC),
	SECCOMP_ALLOW_ARG(SYS_open, 1, O_RDWR | O_CLOEXEC | O_LARGEFILE),
#endif
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDONLY),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDONLY | O_LARGEFILE),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDONLY | O_CLOEXEC | O_DIRECTORY),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDONLY | O_CLOEXEC | O_DIRECTORY |
	    O_LARGEFILE),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDWR | O_CLOEXEC),
	SECCOMP_ALLOW_ARG(SYS_openat, 2, O_RDWR | O_CLOEXEC | O_LARGEFILE),
	SECCOMP_ALLOW(SYS_getdents64),
#ifdef SYS_readlink
	SECCOMP_ALLOW(SYS_readlink),
#endif
	SECCOMP_ALLOW(SYS_readlinkat),
#ifdef SYS_stat
	SECCOMP_ALLOW(SYS_stat),
#endif
	SECCOMP_ALLOW(SYS_fstat),
	SECCOMP_ALLOW(SYS_newfstatat),
	SECCOMP_ALLOW_ARG(SYS_lseek, 2, SEEK_CUR),
	/*
	 * Threads: vkr's ring threads spin with sched_yield, then sleep
	 * (vkr_ring.c, vkr_ring_relax).  A ring's thread sets the nice
	 * value the guest names for it (VkRingPriorityInfoMESA,
	 * vkr_transport.c; vkr_ring.c, vkr_ring_thread): with no
	 * CAP_SYS_NICE and RLIMIT_NICE 0, as the kernel starts every
	 * process and the monitor leaves it, only a lower priority takes.
	 * anv's own queue threads lower theirs (u_queue.c: setpriority of
	 * their own tid, SCHED_BATCH by pthread_setschedparam).
	 */
	SECCOMP_ALLOW(SYS_sched_yield),
	SECCOMP_ALLOW(SYS_clock_nanosleep),
	SECCOMP_ALLOW(SYS_gettid),
	SECCOMP_ALLOW_ARG(SYS_setpriority, 0, PRIO_PROCESS),
	SECCOMP_ALLOW_ARG(SYS_sched_setscheduler, 1, SCHED_BATCH),
	/*
	 * Mesa's CPU caps, detected once in a process at the first
	 * util_get_cpu_caps: a guest's first shader compile, on a ring's
	 * thread (src/util/u_cpu_detect.c:795, _util_cpu_detect_once):
	 * sched_getaffinity of getpid's pid, then musl's sysconf of the CPU
	 * counts, sched_getaffinity of pid 0.  The filter compares with
	 * constants alone; vmm-gfx's own pid is one, added at the install
	 * (gfx_seccomp_install).  The Zen topology probe there, which sets
	 * the affinity, runs on an AMD CPU alone: vmm-gfx takes an Intel GPU
	 * without LMEM, in an Intel CPU.
	 */
	SECCOMP_ALLOW(SYS_getpid),
	SECCOMP_ALLOW_ARG(SYS_sched_getaffinity, 0, 0),

	/* The DRM file: its version and caps, its buffers closed, PRIME. */
	GFX_IOCTL(DRM_IOCTL_VERSION),
	GFX_IOCTL(DRM_IOCTL_GET_CAP),
	GFX_IOCTL(DRM_IOCTL_GEM_CLOSE),
	GFX_IOCTL(DRM_IOCTL_PRIME_HANDLE_TO_FD),
	GFX_IOCTL(DRM_IOCTL_PRIME_FD_TO_HANDLE),
#ifdef GFXVM
	/*
	 * The gfx VM's (doc/design-gfx-vm.md, decision 49): anv on its
	 * slot's virtio-gpu node, Intel's native context (Mesa's vdrm,
	 * intel_virtio): no i915 request reaches this node, each goes
	 * through EXECBUFFER to dom0's slot vmm-gfx, which holds its own
	 * list.  CONTEXT_INIT's capset is behind a pointer: the slot device
	 * offers the native context's alone.  These are what Mesa's vdrm
	 * (src/virtio/vdrm/vdrm_virtgpu.c) makes for anv's device, its
	 * memory and its submits; a census on a gfx VM (two Venus clients,
	 * their contexts, rings and fenced commands) found
	 * no call past the list.  RESOURCE_INFO is vmm-gfx's own, at a MAP: G,
	 * the resource of a blob it imported from vkr's dma-buf (decision 52).
	 * A second census, its clients' maps and vkr's own device and memory
	 * through them, found one more: RESOURCE_CREATE_BLOB of Mesa's size
	 * (GFX_VIRTGPU_CREATE_BLOB), which no client of the first made.
	 */
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_GETPARAM),
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_GET_CAPS),
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_CONTEXT_INIT),
	GFX_IOCTL(GFX_VIRTGPU_CREATE_BLOB),
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_MAP),
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_EXECBUFFER),
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_WAIT),
	GFX_IOCTL(DRM_IOCTL_VIRTGPU_RESOURCE_INFO),
#else
	/* anv's i915 requests (i915/anv_*.c, intel_gem.c, the device info). */
	GFX_IOCTL(DRM_IOCTL_I915_GETPARAM),
	GFX_IOCTL(DRM_IOCTL_I915_QUERY),
	GFX_IOCTL(DRM_IOCTL_I915_REG_READ),
	GFX_IOCTL(DRM_IOCTL_I915_GET_RESET_STATS),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_GET_APERTURE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CREATE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CREATE_EXT),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_MMAP),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_MMAP_OFFSET),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_SET_CACHING),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_SET_TILING),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_GET_TILING),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_WAIT),
	/* The device info's probe of it, with a pointer of its own. */
	GFX_IOCTL(DRM_IOCTL_I915_GEM_USERPTR),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_CREATE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_VM_CREATE),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_VM_DESTROY),
	GFX_IOCTL(DRM_IOCTL_I915_GEM_EXECBUFFER2),
#endif
	/* Fences: DRM syncobjs, and a dma-buf's implicit ones as files. */
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_CREATE),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_DESTROY),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_WAIT),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_RESET),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_SIGNAL),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_QUERY),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_TRANSFER),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD),
	GFX_IOCTL(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE),
	GFX_IOCTL(DMA_BUF_IOCTL_EXPORT_SYNC_FILE),
	GFX_IOCTL(DMA_BUF_IOCTL_IMPORT_SYNC_FILE),
	GFX_IOCTL(SYNC_IOC_MERGE),
	GFX_IOCTL(SYNC_IOC_FILE_INFO),
};

#ifndef GFXVM
/*
 * The screen's vmm-gfx's refusals (doc/design-gfx-all-vm.md, decision
 * 11): it keeps CAP_SYS_NICE for its context's priority, and outside the
 * GPU drivers this kernel tests that capability only in these calls.
 * Each fails EPERM, not a kill: a second filter answers them, stacked on
 * the list, which lets them through to it (screen_rules), and the kernel
 * takes the stricter answer.  No nice below 0, no real-time policy, no
 * other process's priority, memory policy or pages; io_setup and
 * io_uring_setup, whose requests carry an I/O priority; pidfd_open.
 */
static const int screen_refused[] = {
	SYS_setpriority,
	SYS_sched_setscheduler,
	SYS_sched_setparam,
	SYS_sched_setattr,
	SYS_sched_setaffinity,
	SYS_ioprio_set,
	SYS_mbind,
	SYS_set_mempolicy,
#if defined(SYS_set_mempolicy_home_node)
	SYS_set_mempolicy_home_node,
#elif defined(__x86_64__)
	450,			/* x86_64's, before musl names it */
#else
#error "set_mempolicy_home_node's number"
#endif
	SYS_migrate_pages,
	SYS_move_pages,
	SYS_process_madvise,
	SYS_io_setup,
	SYS_io_uring_setup,
	SYS_pidfd_open,
};
#define NSCREEN_REFUSED	\
	(int)(sizeof(screen_refused) / sizeof(screen_refused[0]))

/*
 * The screen's vmm-gfx's more (-I, doc/design-gfx-all-vm.md, decision 5):
 * its import channel read with the descriptor beside it, and each
 * import's check, the dma-buf's filesystem; then screen_refused, let
 * through to the filter that refuses them.
 */
static const struct seccomp_rule screen_rules[] = {
	SECCOMP_ALLOW(SYS_recvmsg),
	SECCOMP_ALLOW(SYS_fstatfs),
};
#define NSCREEN_RULES	((int)(sizeof(screen_rules) /			\
			    sizeof(screen_rules[0])) + NSCREEN_REFUSED)
#else
#define NSCREEN_RULES	0
#endif

#define NGFX_RULES	(int)(sizeof(gfx_rules) / sizeof(gfx_rules[0]))
#ifdef GFXVM
#define NNCTX_RULES	0
#else
#define NNCTX_RULES	(int)(sizeof(nctx_rules) / sizeof(nctx_rules[0]))
#endif
#define NVENUS_RULES	(int)(sizeof(venus_rules) / sizeof(venus_rules[0]))
_Static_assert(sizeof(gfx_rules) / sizeof(gfx_rules[0]) +
    NNCTX_RULES + NSCREEN_RULES <= SECCOMP_MAX_RULES &&
    sizeof(gfx_rules) / sizeof(gfx_rules[0]) +
    sizeof(venus_rules) / sizeof(venus_rules[0]) + 1 <= SECCOMP_MAX_RULES,
    "vmm-gfx's rules exceed SECCOMP_MAX_RULES");

int
gfx_seccomp_install(uint32_t capset, int screen)
{
	struct seccomp_rule	rules[NGFX_RULES +
				    (NNCTX_RULES + NSCREEN_RULES >
				    NVENUS_RULES + 1 ? NNCTX_RULES +
				    NSCREEN_RULES : NVENUS_RULES + 1)];
	uint32_t		deny = SECCOMP_RET_KILL_PROCESS;
	int			n = NGFX_RULES;

#ifdef SWM_GFX_CENSUS
	/* The census build: log instead of deny.  Never shipped. */
	gfx_log("seccomp: census build, denials are logged, not refused");
	deny = SECCOMP_RET_LOG;
#endif
	memcpy(rules, gfx_rules, sizeof(gfx_rules));
#ifndef GFXVM
	if (capset == VGPU_CAPSET_DRM) {
		memcpy(rules + n, nctx_rules, sizeof(nctx_rules));
		n += NNCTX_RULES;
		if (screen) {
			int	i;

			memcpy(rules + n, screen_rules, sizeof(screen_rules));
			n += (int)(sizeof(screen_rules) /
			    sizeof(screen_rules[0]));
			for (i = 0; i < NSCREEN_REFUSED; i++)
				rules[n++] = (struct seccomp_rule)SECCOMP_ALLOW(
				    screen_refused[i]);
		}
	} else
#endif
	if (capset == VGPU_CAPSET_VENUS) {
		memcpy(rules + n, venus_rules, sizeof(venus_rules));
		n += NVENUS_RULES;
		/* sched_getaffinity of its own pid (venus_rules). */
		rules[n++] = (struct seccomp_rule)SECCOMP_ALLOW_ARG(
		    SYS_sched_getaffinity, 0, (uint64_t)getpid());
	} else {
		gfx_log("seccomp: no list for capset %u", capset);
		return (-1);
	}
	if (screen && capset != VGPU_CAPSET_DRM) {
		gfx_log("seccomp: the screen's list is native context's");
		return (-1);
	}
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		gfx_log("PR_SET_NO_NEW_PRIVS: %s", strerror(errno));
		return (-1);
	}
#ifndef GFXVM
	if (screen && seccomp_install_deny(screen_refused, NSCREEN_REFUSED,
	    SECCOMP_RET_ERRNO | EPERM) != 0) {
		gfx_log("seccomp refusals: %s", strerror(errno));
		return (-1);
	}
#endif
	if (seccomp_install_rules(rules, n, deny) != 0) {
		gfx_log("seccomp filter: %s", strerror(errno));
		return (-1);
	}
	return (0);
}
