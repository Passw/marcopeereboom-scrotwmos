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
 * The VMM's own seccomp filter, installed once its setup is done —
 * the files read, the devices attached, the io thread running, the
 * deadline armed — and before the guest runs.  From then on the VMM
 * needs exactly what serving a guest takes: KVM_RUN and the
 * interrupt line, the register dumps of a crash, the socket and pipe
 * the console rides, the disk's positional I/O and its flush, the
 * serial and log writes, the thread's futexes and the kick, and its
 * own exit — and the share's file operations, or the trunk's switch.
 * Nothing after setup forks, execs or makes a socket, and so none of
 * that is allowed.
 *
 * What this holds, said plainly, for a client VMM: a guest that
 * escapes into the VMM process cannot exec, fork, make a socket, map
 * memory or pass a descriptor, and ioctl answers only the four KVM
 * requests, on any descriptor -- but on a 3D GPU path its device serves
 * (gfx_rules), where it takes a descriptor on -R alone, maps a
 * descriptor it holds read-write where nothing is mapped, and makes a
 * memslot of it; and with a hot-plug slot (-H) it takes a descriptor on
 * that socket too (HOT_RULE).  It can open by name: the share's calls
 * (share_rules) take any path, and the filter cannot see one, so it
 * reaches every path the session's user reaches.  The trunk (-T, the
 * net VM's) runs without the share's calls, so it opens nothing by
 * name, and with the switch's (trunk_rules): ioctl answers FIONREAD
 * too, and sendmsg passes a descriptor on any socket it holds that
 * takes one — not a port (the client end takes none), not the
 * control socket (shut for writing), not the bus (the compositor's end
 * takes none, and main refuses a bus whose own end would), not its
 * stdio (main refuses a socket there); a socket
 * the launcher leaked above stdio is the launcher's to close.  The gfx VM's
 * (-W) runs without the share's calls too, with the trunk's (gfxvm_rules):
 * recvmsg takes a descriptor on -W alone, and no call sets a socket option,
 * so every port stays an end that takes none.  What holds beside it: the VMM
 * runs as the session's own uid, which owns no other process, in mount, IPC,
 * UTS and cgroup namespaces of its own and its netns, its root an empty
 * read-only tmpfs with only its own subset=pid /proc
 * (lib/libsession/session.c, setup_vmm_root).  It opens no host file by name:
 * the share's opens stay beneath the share's detached clone, whose
 * ".." stops at its own root.  What it does not hold: an escaped guest
 * can speak on the descriptors the VMM holds -- its disk, the bus
 * socket into the compositor's parser, /dev/kvm, and on the trunk
 * every session's port.  With the jail this filter is a wall, not a
 * fence: it is the VMM's whole syscall surface.  Installed with
 * TSYNC: the console's io thread already runs, and a filter that
 * reached the vcpu thread alone would leave the thread that reads
 * the peer outside it.
 *
 * A VM with a whole GPU (-V, vfio.c) has closed the VFIO container and
 * group before the filter: no request on any descriptor it holds maps,
 * unmaps or hot-resets.  Its madvise is held to MADV_DONTNEED
 * (vfio_rules), so its pinned RAM is never removed under the device;
 * ioctl answers the memslot's request, for the device's BARs.
 *
 * The list is from a census: a build with -DSWM_VMM_CENSUS (make vmm
 * VMM_CENSUS=1) installs the filter with SECCOMP_RET_LOG as its deny
 * action, every suite runs under it, and the kernel's audit log
 * names what was missing.  Each line says who needs it.  The shipped
 * binary has no such switch: a refused call kills the process, loud
 * and final, since with a strict list it is either a hole in the
 * list or a stranger probing, and neither deserves an errno to work
 * with.
 */

#define _GNU_SOURCE	/* MAP_FIXED_NOREPLACE, F_GET_SEALS */

#include "vmm/vmm.h"
#include "lib/libsession/net_switch.h"	/* SO_PASSRIGHTS */
#include "lib/libsession/seccomp.h"

#include <linux/fs.h>
#include <linux/kvm.h>
#include <linux/seccomp.h>
#include <linux/vfio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <err.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>


/* SYS_fchmodat2's fallback number lives in seccomp.h, shared. */

/*
 * Every syscall here must also be in lib/libsession's seccomp_app: a
 * monitor-launched VM runs under that filter too (installed before
 * exec), filters intersect and the harsher action wins, so a needed
 * syscall missing from seccomp_app would be answered by its EPERM
 * before this filter's ALLOW — the swallow this filter exists to
 * avoid.  (A stray syscall's KILL here is never lowered by the app
 * filter's ALLOW; KILL outranks all.)
 */
static const struct seccomp_rule vmm_rules[] = {
	/* The vcpu thread: the guest runs, and its interrupt line. */
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_RUN),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_IRQ_LINE),
	/* A crashed guest: the registers of the dump (kvm.c). */
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_GET_REGS),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_GET_SREGS),
	/* The console: its socket, the io thread's wake pipe, the serial. */
	SECCOMP_ALLOW(SYS_read),
	SECCOMP_ALLOW(SYS_write),
	/* The net device reads a frame straight into the guest's chain. */
	SECCOMP_ALLOW(SYS_readv),
	/*
	 * The log: musl's stdio writes every line with writev, so a warnx
	 * after setup is a writev on stderr; and the net device writes a
	 * frame from the guest's chain.  Like write, it reaches only a
	 * descriptor the VMM already holds.
	 */
	SECCOMP_ALLOW(SYS_writev),
	/*
	 * send(2) is sendto on the wire, with no address: the VMM sends to
	 * no one it does not already hold.
	 */
	SECCOMP_ALLOW_ARG(SYS_sendto, 4, 0),
#ifdef SYS_poll
	SECCOMP_ALLOW(SYS_poll),
#endif
	SECCOMP_ALLOW(SYS_ppoll),		/* poll(2) on aarch64 */
	/*
	 * Positional I/O: the disk's per request, fdatasync on FLUSH, and a
	 * whole device's BARs and config space (vfio.c), the share's WRITE.
	 * musl's pwritev and pwrite are pwritev2 with RWF_NOAPPEND, which
	 * only says to write at the offset given even on an O_APPEND file --
	 * what they mean.  The flags word is held to exactly that or none;
	 * every other flag (sync, nowait, append, atomic) is refused.  A file
	 * with no write_iter (VFIO's device) answers EOPNOTSUPP, and musl
	 * then reads its flags (fcntl F_GETFL, the descriptor's own, nothing
	 * set) before the plain pwritev.
	 */
	SECCOMP_ALLOW(SYS_preadv),
	SECCOMP_ALLOW(SYS_pwritev),
	SECCOMP_ALLOW_ARG(SYS_pwritev2, 5, 0),
	SECCOMP_ALLOW_ARG(SYS_pwritev2, 5, RWF_NOAPPEND),
	SECCOMP_ALLOW_ARG(SYS_fcntl, 1, F_GETFL),
	SECCOMP_ALLOW(SYS_fdatasync),
	/*
	 * fstat of a descriptor already open: fdopendir (OPENDIR) checks
	 * it is a directory with fstat, and glibc 2.41 and musl both make
	 * that the fstat syscall, not newfstatat.  It names no path.
	 */
	SECCOMP_ALLOW(SYS_fstat),
	SECCOMP_ALLOW(SYS_brk),		/* the heap: the share's tables, musl */
	/*
	 * The heap's footer check value (vmm/brk_malloc.c): dlmalloc
	 * seeds it at its first allocation, which may come after this
	 * filter.  The entropy device on the PCI bus (virtio_rng.c) reads
	 * it for the guest.  getrandom names no path and no descriptor.
	 */
	SECCOMP_ALLOW(SYS_getrandom),
	/*
	 * Threads and signals: the mutex, the kick and the deadline.
	 * pthread_kill is tgkill of getpid, and raise in a signal handler
	 * asks gettid; both showed in the census at every kicked end.
	 * musl's pthread_kill and raise are tkill instead: the same signal
	 * to one thread, without the group check tgkill adds, which an
	 * escaped guest could pass anyway, so it reaches no more.
	 */
	SECCOMP_ALLOW(SYS_futex),
	SECCOMP_ALLOW(SYS_tgkill),
	SECCOMP_ALLOW(SYS_tkill),
	SECCOMP_ALLOW(SYS_getpid),
	SECCOMP_ALLOW(SYS_gettid),
	/*
	 * glibc's per-thread lifecycle, seen once the census reached the
	 * VMM under the monitor (the driver-none leg had already run its
	 * threads' setup before the filter): restartable sequences and
	 * the robust-futex list, each registering a thread's own memory,
	 * nothing outside the process.
	 */
#ifdef SYS_rseq
	SECCOMP_ALLOW(SYS_rseq),
#endif
	SECCOMP_ALLOW(SYS_set_robust_list),
	SECCOMP_ALLOW(SYS_rt_sigreturn),
	SECCOMP_ALLOW(SYS_rt_sigprocmask),
	SECCOMP_ALLOW(SYS_restart_syscall),
	SECCOMP_ALLOW(SYS_clock_gettime),	/* where the vDSO falls back */
	/*
	 * Leaving: the thread's stack, the descriptors, the process.  The
	 * stack's madvise is a tail's: any advice (balloon_rules), or
	 * MADV_DONTNEED alone (vfio_rules).
	 */
	SECCOMP_ALLOW(SYS_munmap),
	SECCOMP_ALLOW(SYS_close),
	SECCOMP_ALLOW(SYS_exit),
	SECCOMP_ALLOW(SYS_exit_group),
};

/*
 * The share's tail: every client VMM's filter carries it, a share or
 * none, as it always has; the trunk's (-T, which takes no -s) does not,
 * so the process that holds every port opens nothing by name.
 */
static const struct seccomp_rule share_rules[] = {
	/*
	 * The confined FUSE server (fuse_srv.c) serving the guest's file
	 * operations.  Every path it names is one component through
	 * openat2(RESOLVE_BENEATH) beneath the share dirfd; the filter does
	 * not hold that (it cannot see a path), so these reach every path
	 * the session's uid reaches.  The table growth and fdopendir
	 * allocate, so brk is in the base set (mmap is not: malloc is
	 * pinned to the heap in viofs_start on glibc, and on musl the heap
	 * is brk-only by build, vmm/brk_malloc.h).
	 */
	SECCOMP_ALLOW(SYS_openat2),		/* the confined component open */
	SECCOMP_ALLOW(SYS_openat),		/* the dir reopen, /proc/self/fd */
	SECCOMP_ALLOW(SYS_newfstatat),		/* attr, and the type gate */
	SECCOMP_ALLOW(SYS_mkdirat),
	SECCOMP_ALLOW(SYS_unlinkat),
	SECCOMP_ALLOW(SYS_renameat2),
	SECCOMP_ALLOW(SYS_fchownat),
	SECCOMP_ALLOW(SYS_fchmodat),	/* the /proc/self/fd fallback, < 6.6 */
	SECCOMP_ALLOW(SYS_fchmod),	/* if that glibc fchmods the fd instead */
#ifdef SYS_fchmodat2
	SECCOMP_ALLOW(SYS_fchmodat2),		/* what glibc uses on 6.6+ */
#endif
	SECCOMP_ALLOW(SYS_getdents64),		/* readdir */
	SECCOMP_ALLOW(SYS_lseek),		/* seekdir/rewinddir */
	SECCOMP_ALLOW(SYS_pread64),		/* READ */
	SECCOMP_ALLOW(SYS_pwrite64),		/* WRITE */
	SECCOMP_ALLOW(SYS_ftruncate),		/* SETATTR size */
	SECCOMP_ALLOW(SYS_fsync),		/* FSYNC (fdatasync above) */
	SECCOMP_ALLOW(SYS_utimensat),		/* SETATTR times */
	SECCOMP_ALLOW(SYS_flock),		/* SETLK with FUSE_LK_FLOCK */
	SECCOMP_ALLOW(SYS_fcntl),		/* the OFD byte-range locks */
	SECCOMP_ALLOW(SYS_fstatfs),		/* STATFS */
};

/*
 * The trunk's tail (-T): the switch's calls (lib/libsession/net_switch.h
 * lists them), a client VMM never makes.  recvmsg and sendmsg are held
 * to the flags the switch passes: a port's frame, and the control
 * record with its fd close-on-exec.  getsockopt is held by optname,
 * the one argument a rule can pin -- port_add's socket test -- and
 * ioctl to FIONREAD, the switch's look at an empty read.  sendmsg
 * reaches every socket the trunk holds; the header says which of them
 * take a descriptor (none, when the launcher leaks no socket).
 * A container's port is its tap: read and written with readv and writev,
 * proved by fstat, all in the base set; no tun ioctl is answered (TUNSET*,
 * TUNGET*, SIOCSIF*), so the trunk can change nothing of a tap -- its
 * owner, its persistence, its filter, its MAC.
 */
static const struct seccomp_rule trunk_rules[] = {
	SECCOMP_ALLOW_ARG(SYS_recvmsg, 2, MSG_DONTWAIT),
	SECCOMP_ALLOW_ARG(SYS_recvmsg, 2, MSG_DONTWAIT | MSG_CMSG_CLOEXEC),
	SECCOMP_ALLOW_ARG(SYS_sendmsg, 2, MSG_DONTWAIT),
	SECCOMP_ALLOW_ARG(SYS_getsockopt, 2, SO_TYPE),
	SECCOMP_ALLOW_ARG(SYS_getsockopt, 2, SO_PASSRIGHTS),
	SECCOMP_ALLOW_ARG(SYS_getsockopt, 2, SO_COOKIE),
	SECCOMP_ALLOW(SYS_getpeername),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, FIONREAD),
};

/*
 * The gfx VM's tail (-W): the trunk's calls (vmm/vgfx_trunk.c lists them),
 * and not the share's, so the process that holds every client's port opens
 * nothing by name.  recvmsg is held to MSG_DONTWAIT | MSG_CMSG_CLOEXEC, on
 * any socket: a port's message, which a port's end brings no descriptor
 * with (SO_PASSRIGHTS off, checked at ADD), and -W's record, whose
 * descriptors so come close-on-exec, read with the same flags.  A rule
 * cannot keep -W's number out of the first use, so it is not held to it.
 * getsockopt is held by optname to ADD's checks; setsockopt is on no list,
 * so no socket option changes after the filter: no end that takes none is
 * made to take one.  A record goes to a port with send, sendto with no
 * address, in the base set; a MAP_REPLY with its dma-buf with sendmsg,
 * held to MSG_DONTWAIT | MSG_NOSIGNAL, and that dma-buf checked first with
 * fstatfs.  sendmsg can pass any descriptor the VMM holds to any port: an
 * escaped VMM could give one client another's port, but it speaks to every
 * client already.  -W's record is read with the switch's record read,
 * whose look at an empty read is ioctl FIONREAD, as the trunk's
 * (net_switch.c); the monitor's end closed reads empty.  The slots'
 * devices' calls are the GPU's tail, below.
 */
static const struct seccomp_rule gfxvm_rules[] = {
	SECCOMP_ALLOW_ARG(SYS_sendmsg, 2, MSG_DONTWAIT | MSG_NOSIGNAL),
	SECCOMP_ALLOW(SYS_fstatfs),
	SECCOMP_ALLOW_ARG(SYS_recvmsg, 2, MSG_DONTWAIT | MSG_CMSG_CLOEXEC),
	SECCOMP_ALLOW_ARG(SYS_getsockopt, 2, SO_TYPE),
	SECCOMP_ALLOW_ARG(SYS_getsockopt, 2, SO_PASSRIGHTS),
	SECCOMP_ALLOW_ARG(SYS_getsockopt, 2, SO_COOKIE),
	SECCOMP_ALLOW(SYS_getpeername),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, FIONREAD),
};

/*
 * The hot-plug slot's socket (-H; virtio_blk.c, hot_ctl): recvmsg takes
 * the disk the monitor gives on that socket alone, its number put in at
 * install, its thread's flags.  The disk is then checked as -b's is,
 * by fstat, fcntl and lseek, the share's tail's; its lease is the
 * share's fcntl.  The slot is a session VM's, never the trunk's or the
 * gfx VM's (main.c: -H needs -Q).
 */
#define HOT_RULE	SECCOMP_ALLOW_ARG2(SYS_recvmsg, 0, 0, 2, \
			    MSG_CMSG_CLOEXEC)

/*
 * The GPU's tail: a client VMM whose device serves a 3D path when the
 * filter goes in, and no other, maps the host blobs vmm-gfx sends it.  In
 * a client's VMM recvmsg is held to -R's number and the io thread's flags,
 * both: no other socket's descriptor is ever taken but the hot-plug
 * slot's (HOT_RULE), and every other socket of the VMM takes none
 * (main.c).  In the gfx VM's, gfxvm_rules already
 * let recvmsg through on any socket with those flags, and the -R rules add
 * nothing there.  mmap is held to read-write, shared, MAP_FIXED_NOREPLACE,
 * both: never executable, never anonymous, never over a mapping the VMM
 * has.  The address, the descriptor and the offset are not held: an
 * escaped VMM can map any descriptor it holds wherever nothing is mapped;
 * the VMM itself maps only into the region.  ioctl answers the memslot's
 * request too.  The descriptor's check (virtio_gpu.c, map_fd_ok) takes
 * fstatfs, and fcntl held to F_GET_SEALS for a memfd's seals: a VMM with a
 * share had both from the share's tail, the gfx VM's has none.  munmap,
 * the unmap, is in the base set.  -R's number goes into the copy at
 * install; the gfx VM's devices' other -R numbers each get the recvmsg
 * rule again.
 */
#define GFX_RECVMSG	0	/* gfx_rules' entry with -R's number */
static const struct seccomp_rule gfx_rules[] = {
	SECCOMP_ALLOW_ARG2(SYS_recvmsg, 0, 0, 2,
	    MSG_DONTWAIT | MSG_CMSG_CLOEXEC),
	SECCOMP_ALLOW_ARG2(SYS_mmap, 2, PROT_READ | PROT_WRITE, 3,
	    MAP_SHARED | MAP_FIXED_NOREPLACE),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_SET_USER_MEMORY_REGION),
	SECCOMP_ALLOW(SYS_fstatfs),
	SECCOMP_ALLOW_ARG(SYS_fcntl, 1, F_GET_SEALS),
};

/*
 * The PCI bus's tail: a VM with a function that has MSI-X, and no other,
 * sends KVM its route table when a vector becomes deliverable with a
 * changed entry (pci.c, commit).  The table reaches the VMM's own guest
 * alone: any interrupt to its own vcpus, nothing outside its VM.  The
 * eventfds and irqfds are made before the filter.
 */
static const struct seccomp_rule msix_rules[] = {
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_SET_GSI_ROUTING),
};

/*
 * A VM with no GPU passed through: madvise with any advice.  The
 * balloon (virtio_balloon.c) gives reported pages back with
 * MADV_REMOVE, and a thread's exit drops its stack with MADV_DONTNEED.
 */
static const struct seccomp_rule balloon_rules[] = {
	SECCOMP_ALLOW(SYS_madvise),
};

/*
 * A VM with a GPU passed through (-V, vfio.c): it has no balloon, and its
 * guest RAM is pinned for the device's DMA.  MADV_REMOVE would take a page
 * out of guest RAM while it stays pinned in the IOMMU: the guest's next
 * touch gets a new page, and the device writes where the guest no longer
 * reads.  So madvise is held to MADV_DONTNEED, a thread's exit's, which on
 * the shared memfd drops the VMM's page tables and never the page.  The
 * device's BARs are memslots while the bus decodes them (pci.c), made and
 * taken as the guest moves a BAR or turns its decode on and off: ioctl
 * answers the memslot's request too, for the VMM's own VM.  The device's
 * regions, its config space and the BAR pages that exit, are preadv and
 * pwritev on its descriptor, in the base set; so is the ppoll that reads a
 * masked vector's pending bit.
 *
 * The guest's interrupts (pci.c, vfio.c): an MSI or MSI-X vector masked or
 * unmasked takes its irqfd off or puts it back, and a change of mode takes
 * INTx's resample irqfd off or puts it back, so ioctl answers KVM_IRQFD,
 * for the VMM's own VM; the change of mode is VFIO's too,
 * VFIO_DEVICE_SET_IRQS.  No other VFIO request is VFIO_BASE + 10, and the
 * container and the group are closed before install (vfio_start), so the
 * device descriptors are the only VFIO ones left; the rule is still held
 * to each of them, its number written into the copy at install
 * (VFIO_RULE), so no descriptor the VMM did not keep is answered.  Past
 * the budget a vcpu sleeps until the debt is paid: clock_nanosleep, held
 * to the monotonic clock and an absolute time.
 */
#define VFIO_RULE	SECCOMP_ALLOW_ARG2(SYS_ioctl, 0, 0, 1, \
			    VFIO_DEVICE_SET_IRQS)
static const struct seccomp_rule vfio_rules[] = {
	SECCOMP_ALLOW_ARG(SYS_madvise, 2, MADV_DONTNEED),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_SET_USER_MEMORY_REGION),
	SECCOMP_ALLOW_ARG(SYS_ioctl, 1, KVM_IRQFD),
	SECCOMP_ALLOW_ARG2(SYS_clock_nanosleep, 0, CLOCK_MONOTONIC, 1,
	    TIMER_ABSTIME),
};

#define NVMM_RULES	(int)(sizeof(vmm_rules) / sizeof(vmm_rules[0]))
#define NSHARE_RULES	(int)(sizeof(share_rules) / sizeof(share_rules[0]))
#define NTRUNK_RULES	(int)(sizeof(trunk_rules) / sizeof(trunk_rules[0]))
#define NGFXVM_RULES	(int)(sizeof(gfxvm_rules) / sizeof(gfxvm_rules[0]))
#define NGFX_RULES	(int)(sizeof(gfx_rules) / sizeof(gfx_rules[0]))
#define NMSIX_RULES	(int)(sizeof(msix_rules) / sizeof(msix_rules[0]))
#define NBALLOON_RULES	(int)(sizeof(balloon_rules) / sizeof(balloon_rules[0]))
#define NVFIO_RULES	(int)(sizeof(vfio_rules) / sizeof(vfio_rules[0]))

_Static_assert(sizeof(vmm_rules) / sizeof(vmm_rules[0]) +
    sizeof(share_rules) / sizeof(share_rules[0]) +
    sizeof(trunk_rules) / sizeof(trunk_rules[0]) +
    sizeof(gfxvm_rules) / sizeof(gfxvm_rules[0]) +
    sizeof(gfx_rules) / sizeof(gfx_rules[0]) +
    sizeof(msix_rules) / sizeof(msix_rules[0]) +
    sizeof(balloon_rules) / sizeof(balloon_rules[0]) +
    sizeof(vfio_rules) / sizeof(vfio_rules[0]) + VFIO_FN_MAX +
    VGPU_DEVS - 1 <=
    SECCOMP_MAX_RULES,
    "the VMM's rules exceed SECCOMP_MAX_RULES");

/*
 * Install.  NO_NEW_PRIVS first: a launcher without a monitor set
 * none, and a filter needs it.  Everything not listed kills the
 * process: a hole in the list shows as a SIGSYS in the launcher's
 * log with the number in the audit log, never as an I/O error the
 * code swallows.
 */
int
vmm_seccomp_install(int trunk, int gctl, int hot, const int *gfx, int ngfx,
    int msix, const int *vfio, int nvfio)
{
	struct seccomp_rule	rules[NVMM_RULES + NSHARE_RULES + NTRUNK_RULES +
				    NGFXVM_RULES + NGFX_RULES + NMSIX_RULES +
				    NBALLOON_RULES + NVFIO_RULES + VFIO_FN_MAX +
				    VGPU_DEVS - 1 + 1];
	const struct seccomp_rule set_irqs = VFIO_RULE;
	const struct seccomp_rule hot_recv = HOT_RULE;
	uint32_t		deny = SECCOMP_RET_KILL_PROCESS;
	int			n = NVMM_RULES, i;

#if defined(SWM_VMM_CENSUS) && !defined(SWM_TEST_BUILD)
#error "SWM_VMM_CENSUS logs what the list refuses: a test build's alone"
#endif
#ifdef SWM_VMM_CENSUS
#pragma message "swm-vmm: seccomp census, denials logged -- never ship"
	/* The census build: log instead of deny.  Never shipped. */
	warnx("%s", SECCOMP_CENSUS_SAY);
	deny = SECCOMP_RET_LOG;
#endif
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		warn("PR_SET_NO_NEW_PRIVS");
		return (-1);
	}
	memcpy(rules, vmm_rules, sizeof(vmm_rules));
	if (trunk) {
		memcpy(rules + n, trunk_rules, sizeof(trunk_rules));
		n += NTRUNK_RULES;
	} else if (gctl >= 0) {
		memcpy(rules + n, gfxvm_rules, sizeof(gfxvm_rules));
		n += NGFXVM_RULES;
	} else {
		memcpy(rules + n, share_rules, sizeof(share_rules));
		n += NSHARE_RULES;
	}
	if (ngfx < 0 || ngfx > VGPU_DEVS) {
		warnx("seccomp: %d GPU sockets", ngfx);
		return (-1);
	}
	if (ngfx > 0) {
		memcpy(rules + n, gfx_rules, sizeof(gfx_rules));
		rules[n + GFX_RECVMSG].value = (uint64_t)gfx[0];
		n += NGFX_RULES;
		for (i = 1; i < ngfx; i++) {
			rules[n] = gfx_rules[GFX_RECVMSG];
			rules[n++].value = (uint64_t)gfx[i];
		}
	}
	if (hot >= 0) {
		rules[n] = hot_recv;
		rules[n++].value = (uint64_t)hot;
	}
	if (msix) {
		/*
		 * Said, so a run's log shows its filter has the route rule
		 * (test_vm_pci.sh reads it).
		 */
		warnx("seccomp: KVM_SET_GSI_ROUTING allowed, for MSI-X");
		memcpy(rules + n, msix_rules, sizeof(msix_rules));
		n += NMSIX_RULES;
	}
	if (nvfio < 0 || nvfio > VFIO_FN_MAX) {
		warnx("seccomp: %d device descriptors", nvfio);
		return (-1);
	}
	if (nvfio != 0) {
		memcpy(rules + n, vfio_rules, sizeof(vfio_rules));
		n += NVFIO_RULES;
		for (i = 0; i < nvfio; i++) {
			rules[n] = set_irqs;
			rules[n++].value = (uint64_t)vfio[i];
		}
	} else {
		memcpy(rules + n, balloon_rules, sizeof(balloon_rules));
		n += NBALLOON_RULES;
	}
	if (seccomp_install_rules(rules, n, deny) != 0) {
		warn("seccomp filter");
		return (-1);
	}
	return (0);
}
