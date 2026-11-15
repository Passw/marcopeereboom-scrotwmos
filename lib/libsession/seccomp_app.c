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

#include "lib/libsession/seccomp.h"
#include "lib/libsession/seccomp_app.h"

#include <linux/seccomp.h>
#include <sys/syscall.h>

#include <err.h>
#include <errno.h>

/* Guard for older kernel headers. */
#ifndef SECCOMP_RET_ERRNO
#define SECCOMP_RET_ERRNO	0x00050000U
#endif

/* SYS_fchmodat2's fallback number lives in seccomp.h, shared. */

/*
 * App allowlist: full Wayland + GPU + browser syscall set.
 * Notably absent: mount, ptrace, io_uring_*, bpf, perf_event_open,
 * kexec_load, add_key, keyctl, personality, pivot_root,
 * settimeofday, reboot.  Blocked calls return EPERM so
 * applications that probe for newer syscalls fall back gracefully.
 *
 * Accepted risks (documented, not bugs):
 *   clone/clone3/unshare/setns: allow CLONE_NEWUSER and the nested
 *     namespaces a browser layers on top of it (chromium's zygote,
 *     firefox's content sandbox).  A browser tests userns support by
 *     probing unshare(CLONE_NEWPID|CLONE_NEWUSER) at startup and
 *     turns its sandbox OFF when the probe returns EPERM, so blocking
 *     unshare while allowing the clone form -- the same nested userns
 *     by a different door -- left the browsers running UNSANDBOXED.
 *     A nested userns grants caps only inside itself, over resources
 *     the process already owns; it cannot leave the outer
 *     pid/mount/net/ipc/cgroup namespaces.  setns only enters a
 *     namespace the caller has an fd and permission for -- its own.
 *     What those caps do reach is the kernel's code for its own
 *     namespaces, in the one kernel under it, dom0's for a container
 *     and the VM's for a vm: CAP_NET_ADMIN over a net namespace of
 *     its own reaches nf_tables.  Every kernel built here takes
 *     nfnetlink only from the init user namespace's CAP_NET_ADMIN
 *     (kernel/patches/0018), and dom0's has no xtables or xfrm
 *     netlink (kernel/host.fragment).  The cap drop and NO_NEW_PRIVS
 *     act on the outer namespace alone: in its own, the app still
 *     holds every cap, and the rest of the kernel's namespace code
 *     stays open to it -- tc's qdiscs, classifiers, actions and
 *     ematches over rtnetlink above all.  This is the line
 *     Docker/Flatpak/bwrap draw for the same programs.
 *   ioctl: blanket allow — argument filtering impractical given
 *     DRM/tty/socket diversity.  Render nodes limit DRM surface.
 *   prctl: blanket allow — dangerous ops require capabilities
 *     that are already dropped.
 *
 * On the host this filter also sits under the VMM's own (vmm/
 * seccomp_vmm.c), which the monitor installs on a VM child before
 * exec.  Filters intersect and the harsher action wins: a syscall the
 * VMM needs that is missing here would be answered by this filter's
 * EPERM before the VMM's could allow it — the swallow the VMM's filter
 * exists to avoid — so this list must stay a SUPERSET of vmm_rules.
 * (A stray syscall's KILL is never lowered; KILL outranks all.)
 *
 * In the guest the same one filter, inherited across fork and execve,
 * covers the compositor (bin/scrotwmd) and every client it spawns
 * (foot, firefox, wmenu): the compositor's own use — epoll/eventfd/
 * signalfd for wl_event_loop, socket recvmsg/sendmsg for the wire and
 * Wayland clients, mmap/memfd_create for pixman and wl_shm buffers,
 * openat/read for xkb keymaps and clients' fonts, fork/execve/wait4
 * for spawn, clock/futex/getrandom — is a strict subset of what its
 * clients need, so this superset covers it.
 */
static const int seccomp_app[] = {
	/* Memory management. */
	SYS_brk, SYS_mmap, SYS_munmap, SYS_mprotect, SYS_mremap,
	SYS_madvise, SYS_mlock, SYS_mlock2, SYS_munlock,
	SYS_memfd_create, SYS_msync, SYS_mincore,
	/*
	 * Memory protection keys.  Chromium's allocator (PartitionAlloc's
	 * pkey pool) and V8 tag pages with an MPK -- pkey_alloc +
	 * pkey_mprotect, released with pkey_free.  Blocked, a renderer
	 * aborts on a release CHECK the instant its sandbox is up, with no
	 * message: the silent tab crash both a container and a VM session
	 * hit.  mincore (above) is chromium's MemoryInfra residency probe.
	 */
#ifdef SYS_pkey_alloc
	SYS_pkey_alloc, SYS_pkey_mprotect, SYS_pkey_free,
#endif

	/* File I/O. */
	SYS_read, SYS_write, SYS_readv, SYS_writev,
	SYS_pread64, SYS_pwrite64, SYS_lseek, SYS_sendfile,
	/*
	 * Vectored positional I/O: what the VMM's disk does (vmm/
	 * virtio_blk.c, preadv/pwritev per request) and what any
	 * program may do; the app filter refused it with EPERM until
	 * a privsep VM's first disk request found it missing.
	 */
	SYS_preadv, SYS_pwritev, SYS_preadv2, SYS_pwritev2,

	/* File operations. */
	SYS_openat, SYS_openat2, SYS_close, SYS_fstat, SYS_newfstatat,
	SYS_statx, SYS_fcntl, SYS_dup, SYS_dup3,
	SYS_getdents64, SYS_readlinkat, SYS_statfs, SYS_fstatfs,
	SYS_ftruncate, SYS_fallocate, SYS_faccessat, SYS_faccessat2,
	SYS_unlinkat, SYS_mkdirat, SYS_renameat2, SYS_renameat,
	SYS_fchmod, SYS_fchmodat, SYS_fchownat, SYS_flock, SYS_getcwd,
#ifdef SYS_fchmodat2
	SYS_fchmodat2,		/* the VMM's FUSE share uses it on 6.6+ */
#endif
	/*
	 * chroot: a browser's namespace sandbox drops its renderer into an
	 * empty chroot (chromium's ChrootToSafeEmptyDir, firefox's content
	 * sandbox -- "Sandbox: chroot: EPERM" is firefox refusing to start
	 * without it).  chroot(2) needs CAP_SYS_CHROOT, which the process
	 * holds only inside the nested user namespace it just made, over
	 * its own mount namespace; it cannot chroot the host or the
	 * container's own root.
	 */
	SYS_chroot,
	SYS_chdir, SYS_fchdir, SYS_utimensat, SYS_fadvise64,
	SYS_close_range, SYS_copy_file_range, SYS_splice,
	SYS_inotify_init1, SYS_inotify_add_watch, SYS_inotify_rm_watch,

	/* Sockets.  accept exists beside accept4 on BOTH arches and
	 * glibc's accept() uses it directly — netprobe proved it. */
	SYS_socket, SYS_connect, SYS_bind, SYS_listen, SYS_accept4,
	SYS_accept, SYS_sendmsg, SYS_recvmsg, SYS_sendto, SYS_recvfrom,
	SYS_sendmmsg, SYS_recvmmsg,
	SYS_getsockname, SYS_getpeername,
	SYS_getsockopt, SYS_setsockopt, SYS_shutdown, SYS_socketpair,

	/* Event polling. */
	SYS_ppoll, SYS_epoll_create1, SYS_epoll_ctl,
	SYS_epoll_pwait, SYS_pselect6,

	/* Signals.  sigsuspend is how shells wait for job control;
	 * a terminal whose shell cannot wait is a dead terminal. */
	SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn,
	SYS_sigaltstack, SYS_kill, SYS_tgkill,
	SYS_pidfd_open,		/* the stop's SIGHUP to an X11 Chromium */
	SYS_pidfd_send_signal,	/* (wl_close.c): kill(2)'s, by a pidfd */
	SYS_tkill,		/* musl's pthread_kill and raise; the VMM's
				 * kick on a musl dom0 */
	SYS_rt_sigsuspend, SYS_rt_sigtimedwait, SYS_rt_sigpending,
	SYS_rt_tgsigqueueinfo,	/* chromium requeues a signal to a thread
				 * in its own group from its crash handler */
	SYS_signalfd4,		/* wl_event_loop_add_signal — every
				 * wayland daemon dies at startup
				 * without it */

	/* Process management. */
	SYS_clone, SYS_clone3, SYS_execve, SYS_wait4, SYS_waitid,
	SYS_execveat,		/* execve by descriptor: no more power; the
				 * launcher execs a VMM so, its root empty */
	/*
	 * Namespace calls for a browser's own sandbox layered inside the
	 * container: unshare(CLONE_NEWUSER|CLONE_NEWPID|...) is the probe
	 * chromium/firefox run at startup, and setns re-enters the
	 * namespaces the zygote created.  A nested userns grants caps only
	 * within itself; it cannot escape the outer namespaces.  What the
	 * kernel gives those caps, and what closes it, is in the block
	 * comment above.
	 */
	SYS_unshare, SYS_setns,
	SYS_exit, SYS_exit_group,
	SYS_getpid, SYS_getppid, SYS_gettid,
	SYS_getuid, SYS_getgid, SYS_geteuid, SYS_getegid,
	SYS_set_tid_address, SYS_set_robust_list,
	SYS_sched_getaffinity, SYS_sched_setaffinity, SYS_sched_yield,
	/*
	 * The scheduler family pthread scheduling rests on.  A browser's
	 * thread pool calls pthread_getschedparam (sched_getparam +
	 * sched_getscheduler) and pthread_setschedparam (sched_setscheduler
	 * / sched_setparam, bounds-checked with sched_get_priority_min/max);
	 * without them each call returns EPERM and the renderer spins
	 * logging "pthread_getschedparam failed" until its threads are
	 * useless.  These only reorder the process's OWN threads within the
	 * cpu the cgroup already caps; they cannot touch another session.
	 * getattr/setattr are the newer combined form glibc may use.
	 */
	SYS_sched_getparam, SYS_sched_getscheduler,
	SYS_sched_setscheduler, SYS_sched_setparam,
	SYS_sched_get_priority_min, SYS_sched_get_priority_max,
	SYS_sched_getattr, SYS_sched_setattr,
	SYS_setsid, SYS_setpgid, SYS_getpgid,

	/* Time.  The POSIX timer family is how vim (E1286, seen) and
	 * every glib main loop arm timeouts; setitimer is the classic
	 * form the same programs fall back to. */
	SYS_clock_gettime, SYS_clock_getres, SYS_clock_nanosleep,
	SYS_nanosleep, SYS_gettimeofday,
	SYS_timer_create, SYS_timer_settime, SYS_timer_gettime,
	SYS_timer_getoverrun, SYS_timer_delete,
	SYS_setitimer, SYS_getitimer,

	/* Durability and links — editors fsync, sqlite (browsers)
	 * fsyncs constantly, profile locks are symlinks. */
	SYS_fsync, SYS_fdatasync, SYS_syncfs, SYS_sync_file_range,
	SYS_symlinkat, SYS_linkat,

	/*
	 * Identity syscalls.  With every capability dropped and
	 * NO_NEW_PRIVS set, the kernel lets these only shed within the
	 * session uid — they cannot escalate — and browsers' sandbox
	 * helpers (chromium's zygote) die at startup without them.
	 * Docker's default profile draws the same line.
	 */
	SYS_capget, SYS_capset,
	SYS_setuid, SYS_setgid, SYS_setreuid, SYS_setregid,
	SYS_setresuid, SYS_setresgid, SYS_setgroups,
	SYS_setfsuid, SYS_setfsgid,

	/* Read-only identity and metadata queries.  getgroups is the
	 * one loksh dies without — a terminal whose shell is loksh
	 * comes up black. */
	SYS_getresuid, SYS_getresgid, SYS_getgroups,
	SYS_getxattr, SYS_lgetxattr, SYS_fgetxattr,
	SYS_listxattr, SYS_llistxattr, SYS_flistxattr,
	SYS_membarrier,

	/* IPC primitives. */
	SYS_pipe2, SYS_eventfd2,
	SYS_timerfd_create, SYS_timerfd_settime, SYS_timerfd_gettime,
	/*
	 * System V shared memory.  Xwayland and chromium's Viz compositor
	 * move pixmaps through MIT-SHM, which is SysV shm: shmget to make a
	 * segment, shmat/shmdt to map and unmap it, shmctl to mark it
	 * removed.  Blocked, an X11 client's shared-memory image path fails
	 * and the renderer that drew into it aborts -- a silent tab crash.
	 */
	SYS_shmget, SYS_shmat, SYS_shmdt, SYS_shmctl,

	/* Miscellaneous. */
	SYS_ioctl, SYS_prctl, SYS_futex, SYS_getrandom,
	SYS_uname, SYS_sysinfo, SYS_umask,
	SYS_getrlimit, SYS_prlimit64, SYS_getrusage,
	SYS_setpriority, SYS_getpriority,
	SYS_rseq, SYS_restart_syscall,
	SYS_seccomp,		/* browsers use seccomp(2) with TSYNC */
	/*
	 * Landlock.  Recent chromium adds a Landlock filesystem sandbox on
	 * top of the namespace one, building a ruleset (create), populating
	 * it (add_rule) and applying it to itself (restrict_self).  Guarded:
	 * the numbers are new (5.13+) and absent from older headers.
	 */
#ifdef SYS_landlock_create_ruleset
	SYS_landlock_create_ruleset, SYS_landlock_add_rule,
	SYS_landlock_restrict_self,
#endif

	/*
	 * Legacy aliases that exist only on some architectures —
	 * x86_64 glibc still emits these where aarch64 glibc has only
	 * the modern form.  arch_prctl is the hard one: the dynamic
	 * linker sets up TLS with it, so without it every exec'd
	 * binary on x86_64 dies before main().
	 */
#ifdef SYS_arch_prctl
	SYS_arch_prctl,
#endif
#ifdef SYS_open
	SYS_open,
#endif
#ifdef SYS_access
	SYS_access,
#endif
#ifdef SYS_stat
	SYS_stat,
#endif
#ifdef SYS_lstat
	SYS_lstat,
#endif
#ifdef SYS_readlink
	SYS_readlink,
#endif
#ifdef SYS_mkdir
	SYS_mkdir,
#endif
#ifdef SYS_unlink
	SYS_unlink,
#endif
#ifdef SYS_rename
	SYS_rename,
#endif
#ifdef SYS_chmod
	SYS_chmod,
#endif
#ifdef SYS_creat
	SYS_creat,		/* chromium creates some files with creat(2) */
#endif
#ifdef SYS_fchown
	SYS_fchown,		/* Xwayland fchowns its listening sockets */
#endif
#ifdef SYS_dup2
	SYS_dup2,
#endif
#ifdef SYS_pipe
	SYS_pipe,
#endif
#ifdef SYS_poll
	SYS_poll,
#endif
#ifdef SYS_select
	SYS_select,
#endif
#ifdef SYS_epoll_wait
	SYS_epoll_wait,
#endif
#ifdef SYS_epoll_create
	SYS_epoll_create,
#endif
#ifdef SYS_signalfd
	SYS_signalfd,
#endif
#ifdef SYS_eventfd
	SYS_eventfd,
#endif
#ifdef SYS_inotify_init
	SYS_inotify_init,
#endif
#ifdef SYS_getdents
	SYS_getdents,
#endif
#ifdef SYS_getpgrp
	SYS_getpgrp,
#endif
#ifdef SYS_alarm
	SYS_alarm,
#endif
#ifdef SYS_symlink
	SYS_symlink,
#endif
#ifdef SYS_link
	SYS_link,
#endif
#ifdef SYS_time
	SYS_time,
#endif
#ifdef SYS_vfork
	/*
	 * Raw vfork exists on x86_64 and Void's toolchain emits it
	 * (signify's chain under the VMM: "Cannot fork", EPERM from
	 * this filter, one strace line to find it).  A vfork child
	 * shares nothing an allowed clone+execve doesn't.
	 */
	SYS_vfork,
#endif
#ifdef SYS_fork
	/*
	 * musl's fork is the raw fork call where the arch has one (x86_64),
	 * glibc's a clone: the guest agent, static on musl, spawns with it
	 * ("spawn: fork: Operation not permitted").  A fork child shares
	 * nothing an allowed clone does not.
	 */
	SYS_fork,
#endif
};

#define NSECCOMP_APP	(int)(sizeof(seccomp_app) / sizeof(seccomp_app[0]))

_Static_assert(sizeof(seccomp_app) / sizeof(seccomp_app[0])
    <= SECCOMP_MAX_RULES, "seccomp_app exceeds SECCOMP_MAX_RULES");

#ifndef SECCOMP_RET_LOG
#define SECCOMP_RET_LOG		0x7ffc0000U
#endif

/*
 * The action a syscall outside the allowlist gets.  Strict by default:
 * EPERM, the errno a probing program expects (a browser turns its
 * sandbox off, not crashes, when a probe returns EPERM).
 *
 * Build with -DSECCOMP_APP_DEBUG_LOG -DSWM_TEST_BUILD and it becomes
 * SECCOMP_RET_LOG instead: every non-allowlisted syscall is ALLOWED
 * through and recorded in the audit log (dmesg with no auditd; enable
 * with `sysctl -w kernel.seccomp.actions_logged=log`).  That is how this
 * allowlist is grown -- a new app that dies under the filter runs under
 * a debug build, and its audit lines name the syscalls to add here.  It
 * is a diagnostic, not a shipping mode: LOG allows everything, so the
 * filter enforces nothing.  It found pkey_alloc/pkey_mprotect (the
 * silent browser-tab crash); it will be needed again.
 */
#if defined(SECCOMP_APP_DEBUG_LOG) && !defined(SWM_TEST_BUILD)
#error "SECCOMP_APP_DEBUG_LOG enforces nothing: a test build's alone"
#endif
#ifdef SECCOMP_APP_DEBUG_LOG
#pragma message "seccomp_app: denials logged, not refused -- never ship"
#define SECCOMP_APP_DEFAULT	SECCOMP_RET_LOG
#else
#define SECCOMP_APP_DEFAULT	(SECCOMP_RET_ERRNO | EPERM)
#endif

int
seccomp_app_install(void)
{
#ifdef SECCOMP_APP_DEBUG_LOG
	warnx("%s", SECCOMP_CENSUS_SAY);
#endif
	return (seccomp_install(seccomp_app, NSECCOMP_APP,
	    SECCOMP_APP_DEFAULT));
}
