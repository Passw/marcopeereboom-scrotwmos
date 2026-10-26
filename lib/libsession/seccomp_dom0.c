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
 * The dom0 compositor's filter.  It parses every session's bus, so it
 * loses what an attacker in it would want: any exec; tracing or reading
 * other processes; BPF, userfaultfd and perf; the keyrings; kexec; mounts
 * in either API; namespaces (unshare, setns, and clone with a namespace
 * flag; clone3 hides its flags behind a pointer, so it goes whole, and
 * musl never calls it); io_uring.  The monitor makes the mounts and the
 * namespaces, never this process.
 *
 * And its DRM call list (doc/design-gfx-all-vm.md, Rule 1): it draws with
 * the CPU alone, so of DRM's ioctls it keeps KMS, dumb buffers, PRIME,
 * timelines, a handle's close, the device's version and capabilities,
 * the master, and its leases (wlroots' allocator opens the card again
 * as an empty lease); of i915's, GEM_CREATE, for the buffers it gives
 * sessions (decision 16), and GETPARAM, which reads whether the GPU
 * shares the CPU's last-level cache (decision 20).  Any other DRM ioctl,
 * a GPU context's or a batch's among them, kills it: no code of its own
 * makes one.
 */

#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_dom0.h"

#include <linux/sched.h>		/* CLONE_NEW*, without _GNU_SOURCE */
#include <drm/drm.h>
#include <drm/i915_drm.h>

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS	0x80000000U
#endif

#ifndef CLONE_NEWTIME
#define CLONE_NEWTIME	0x00000080
#endif

static const int	dom0_deny[] = {
	SYS_execve, SYS_execveat,
	SYS_ptrace, SYS_process_vm_readv, SYS_process_vm_writev,
	SYS_bpf, SYS_userfaultfd, SYS_perf_event_open,
	SYS_keyctl, SYS_add_key, SYS_request_key,
	SYS_kexec_load, SYS_kexec_file_load,
	SYS_mount, SYS_umount2, SYS_pivot_root, SYS_chroot, SYS_fsopen,
	SYS_fsconfig,
	SYS_fsmount, SYS_fspick, SYS_move_mount, SYS_open_tree,
	SYS_mount_setattr,
	SYS_unshare, SYS_setns, SYS_clone3,
	SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register,
};

static const struct seccomp_mask	dom0_masks[] = {
	{ SYS_clone, 0, CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
	    CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWCGROUP |
	    CLONE_NEWTIME },
};

static const uint32_t	dom0_drm[] = {
	/* The device: its version, its capabilities, the master. */
	DRM_IOCTL_VERSION, DRM_IOCTL_GET_CAP, DRM_IOCTL_SET_CLIENT_CAP,
	DRM_IOCTL_SET_MASTER, DRM_IOCTL_DROP_MASTER, DRM_IOCTL_AUTH_MAGIC,
	/* KMS: the outputs, their planes, framebuffers, flips. */
	DRM_IOCTL_MODE_GETRESOURCES, DRM_IOCTL_MODE_GETCRTC,
	DRM_IOCTL_MODE_SETCRTC, DRM_IOCTL_MODE_CURSOR,
	DRM_IOCTL_MODE_CURSOR2, DRM_IOCTL_MODE_GETGAMMA,
	DRM_IOCTL_MODE_SETGAMMA, DRM_IOCTL_MODE_GETENCODER,
	DRM_IOCTL_MODE_GETCONNECTOR, DRM_IOCTL_MODE_GETPROPERTY,
	DRM_IOCTL_MODE_SETPROPERTY, DRM_IOCTL_MODE_GETPROPBLOB,
	DRM_IOCTL_MODE_CREATEPROPBLOB, DRM_IOCTL_MODE_DESTROYPROPBLOB,
	DRM_IOCTL_MODE_GETFB, DRM_IOCTL_MODE_GETFB2, DRM_IOCTL_MODE_ADDFB,
	DRM_IOCTL_MODE_ADDFB2, DRM_IOCTL_MODE_RMFB, DRM_IOCTL_MODE_CLOSEFB,
	DRM_IOCTL_MODE_DIRTYFB, DRM_IOCTL_MODE_PAGE_FLIP,
	DRM_IOCTL_MODE_GETPLANERESOURCES, DRM_IOCTL_MODE_GETPLANE,
	DRM_IOCTL_MODE_SETPLANE, DRM_IOCTL_MODE_OBJ_GETPROPERTIES,
	DRM_IOCTL_MODE_OBJ_SETPROPERTY, DRM_IOCTL_MODE_ATOMIC,
	/*
	 * The master's leases: wlroots' allocator opens the card again as
	 * an empty lease, which holds no KMS object (render/allocator,
	 * reopen_drm_node); the DRM backend reads its lessees at a scan.
	 */
	DRM_IOCTL_MODE_CREATE_LEASE, DRM_IOCTL_MODE_LIST_LESSEES,
	DRM_IOCTL_MODE_GET_LEASE,
	DRM_IOCTL_WAIT_VBLANK, DRM_IOCTL_CRTC_GET_SEQUENCE,
	DRM_IOCTL_CRTC_QUEUE_SEQUENCE,
	/* Dumb buffers: dom0's frame, the copies it gives the screen. */
	DRM_IOCTL_MODE_CREATE_DUMB, DRM_IOCTL_MODE_MAP_DUMB,
	DRM_IOCTL_MODE_DESTROY_DUMB,
	/* PRIME and a handle's close. */
	DRM_IOCTL_PRIME_HANDLE_TO_FD, DRM_IOCTL_PRIME_FD_TO_HANDLE,
	DRM_IOCTL_GEM_CLOSE,
	/* Timelines: a flip's wait point, signaled from the CPU. */
	DRM_IOCTL_SYNCOBJ_CREATE, DRM_IOCTL_SYNCOBJ_DESTROY,
	DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE,
	DRM_IOCTL_SYNCOBJ_WAIT, DRM_IOCTL_SYNCOBJ_RESET,
	DRM_IOCTL_SYNCOBJ_SIGNAL, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT,
	DRM_IOCTL_SYNCOBJ_QUERY, DRM_IOCTL_SYNCOBJ_TRANSFER,
	DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, DRM_IOCTL_SYNCOBJ_EVENTFD,
	/* i915's: a new object, no GPU work; the cache it shares. */
	DRM_IOCTL_I915_GEM_CREATE, DRM_IOCTL_I915_GETPARAM,
};

int
seccomp_dom0_compositor(uint32_t deny)
{
	struct seccomp_ioctls	io;

	io.type = DRM_IOCTL_BASE;
	io.allow = dom0_drm;
	io.nallow = (int)(sizeof(dom0_drm) / sizeof(dom0_drm[0]));
	io.deny = SECCOMP_RET_KILL_PROCESS;
	return (seccomp_install_deny_masked(dom0_deny,
	    (int)(sizeof(dom0_deny) / sizeof(dom0_deny[0])), dom0_masks,
	    (int)(sizeof(dom0_masks) / sizeof(dom0_masks[0])), &io, deny));
}
