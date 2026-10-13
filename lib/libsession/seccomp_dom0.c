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
 * The dom0 compositor's filter.  It runs Mesa and the GPU driver on input
 * from every session, so it keeps what Mesa needs (DRM ioctls, mmap of
 * DRM fds, memfd_create, clone for threads, sched_setaffinity) and loses
 * what an attacker in it would want: any exec; tracing or reading other
 * processes; BPF, userfaultfd and perf; the keyrings; kexec; mounts in
 * either API; namespaces (unshare, setns, and clone with a namespace
 * flag; clone3 hides its flags behind a pointer, so it goes whole, and
 * musl never calls it); io_uring.  The monitor makes the mounts and the
 * namespaces, never this process.
 */

#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_dom0.h"

#include <linux/sched.h>		/* CLONE_NEW*, without _GNU_SOURCE */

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

int
seccomp_dom0_compositor(uint32_t deny)
{
	return (seccomp_install_deny_masked(dom0_deny,
	    (int)(sizeof(dom0_deny) / sizeof(dom0_deny[0])), dom0_masks,
	    (int)(sizeof(dom0_masks) / sizeof(dom0_masks[0])), deny));
}
