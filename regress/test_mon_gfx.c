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
 * test_mon_gfx -- the monitor's book for a VM's vmm-gfx
 * (lib/libsession/mon_gfx.c) with no monitor: the launch is a fake that
 * records each config and forks a child keeping only what that config
 * keeps across its exec (session_bus_fds), as child_exec does; the reap
 * is this test's own waitpid, its pids fed to the book as the monitor's
 * loop feeds them.  The start order, vmm-gfx then the VMM; vmm-gfx's
 * descriptors its socket end and its frame channel's end (-F) alone, the
 * end pipe's write end the VMM's alone, the frame channel's other end the
 * monitor's for the CREATE answer, never the VMM's; that answer's sender
 * (monitor_create_answer, lib/libsession/privsep.c) giving the bus's end
 * and then that one, and keeping neither, sent or not; a frame channel
 * that cannot be made, one line and the VM on its path; the end pipe's
 * every event one kill, the pipe closed unread; ALERT_GPU_LOST once when
 * vmm-gfx ends while its VM runs, never for a VM's own end, whichever is
 * reaped first; a stopped vmm-gfx killed; the slot and its name held
 * until vmm-gfx is reaped; its cgroup removed once, at the later of its
 * reap and its VMM's; a launch that fails the next path down, with the
 * alert.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "lib/libsession/alert.h"
#include "lib/libsession/mon_gfx.h"
#include "tally.h"
#include "lib/libsession/net_switch.h"	/* net_sock_ok */
#include "lib/libsession/privsep.h"	/* monitor_create_answer */
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "regress/fail_on.h"
#include "vmm/vmm.h"			/* VGPU_HV_SIZE */

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS	83
#endif


/* The monitor's clock at a reap, and once its judge's wait is past. */
#define T0	100000ULL
#define LATER	(T0 + MON_GFX_JUDGE_MS)

/* What the fake launch saw of each config, in the order launched. */
struct launched {
	int	kind;
	pid_t	pid;
	int	nkeep;
	int	keep[SESSION_KEEP_MAX];
	ino_t	ino[SESSION_KEEP_MAX];	/* each kept file's */
	int	rights;		/* its -R end takes descriptors */
	int	frame;		/* it has a frame channel's end */
	int	frights;	/* that end takes descriptors */
	ino_t	fino;		/* that end's */
	int	fdup;		/* a copy of that end, the test's; -1 */
	int	dash_f;		/* its argv has -F, that end */
	int	end_pipe;	/* -E is a pipe's write end */
	int	irights;	/* its -I end takes descriptors; -2 none */
	char	gpu[16];
	char	node[32];	/* its root's one render node */
	int	minor;
};
static struct launched	seen[8];
static int		nseen;
static int		fail_kind = -1;	/* a launch of this kind fails */

static const struct mon_gfx_gpu	gpu = {
	"/x/vmm-gfx", "/dev/dri/renderD128", 128, "/sys"
};

/*
 * A VMM's child: on SIGUSR1 it closes -E, as a VMM whose device ended
 * does; on SIGUSR2 it writes one byte into it, as one a guest took over
 * could.  Else it waits.
 */
static int	child_end = -1;

static void
child_sig(int sig)
{
	char	b = 'x';

	if (sig == SIGUSR1)
		(void)close(child_end);
	else
		(void)write(child_end, &b, 1);
}

/* session_launch as the monitor calls it, faked: the fork, the keep. */
static pid_t
fake_launch(struct session_config *cfg)
{
	struct launched	*l = &seen[nseen++];
	struct stat	 st;
	char		*argv[SESSION_ARGV_MAX];
	char		 buf[SESSION_ARGBUF_MAX], num[16];
	socklen_t	 len = sizeof(int);
	pid_t		 pid;
	int		 fd, i, kept, rdy[2];
	char		 b;

	memset(l, 0, sizeof(*l));
	l->kind = cfg->kind;
	(void)snprintf(l->gpu, sizeof(l->gpu), "%s",
	    cfg->vm_gpu != NULL ? cfg->vm_gpu : "");
	(void)snprintf(l->node, sizeof(l->node), "%s",
	    cfg->gfx_node != NULL ? cfg->gfx_node : "");
	l->minor = cfg->gfx_minor;
	if (cfg->kind == fail_kind)
		return (l->pid = -1);
	l->nkeep = session_bus_fds(cfg, l->keep);
	for (i = 0; i < l->nkeep; i++)
		l->ino[i] = fstat(l->keep[i], &st) == 0 ? st.st_ino : 0;
	if (cfg->gfx_fd > 0 && getsockopt(cfg->gfx_fd, SOL_SOCKET,
	    SO_PASSRIGHTS, &l->rights, &len) != 0)
		l->rights = -1;
	l->fdup = -1;
	if (cfg->gfx_frame > 0) {
		l->frame = 1;
		len = sizeof(int);
		if (getsockopt(cfg->gfx_frame, SOL_SOCKET, SO_PASSRIGHTS,
		    &l->frights, &len) != 0)
			l->frights = -1;
		l->fino = fstat(cfg->gfx_frame, &st) == 0 ? st.st_ino : 0;
		l->fdup = fcntl(cfg->gfx_frame, F_DUPFD_CLOEXEC, 3);
		(void)snprintf(num, sizeof(num), "%d", cfg->gfx_frame);
		if (session_bus_argv(cfg, argv, buf, sizeof(buf)) == 0)
			for (i = 0; argv[i] != NULL && argv[i + 1] != NULL;
			    i++)
				l->dash_f |= strcmp(argv[i], "-F") == 0 &&
				    strcmp(argv[i + 1], num) == 0;
	}
	l->irights = cfg->gfx_import > 0 ? net_sock_rights(cfg->gfx_import) :
	    -2;
	l->end_pipe = cfg->gfx_end > 0 && fstat(cfg->gfx_end, &st) == 0 &&
	    S_ISFIFO(st.st_mode) &&
	    (fcntl(cfg->gfx_end, F_GETFL) & O_ACCMODE) == O_WRONLY;
	/* Its handlers are this process's, set before any start (main). */
	child_end = cfg->gfx_end;
	/* Its sweep done before the launch returns, as an exec's is. */
	if (pipe2(rdy, O_CLOEXEC) != 0)
		return (l->pid = -1);
	if ((pid = fork()) == 0) {
		/* child_exec's sweep: stdio and the keep set alone. */
		for (fd = 3; fd < 1024; fd++) {
			for (i = 0, kept = fd == rdy[1]; i < l->nkeep; i++)
				kept |= l->keep[i] == fd;
			if (!kept)
				(void)close(fd);
		}
		(void)close(rdy[1]);
		for (;;)
			(void)pause();
	}
	(void)close(rdy[1]);
	while (pid > 0 && read(rdy[0], &b, 1) == -1 && errno == EINTR)
		;
	(void)close(rdy[0]);
	return (l->pid = pid);
}

/* The descriptors open in this process above stdio. */
static int
open_fds(void)
{
	int	fd, n = 0;

	for (fd = 3; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) != -1)
			n++;
	return (n);
}

/* A VM's config on path, as the monitor has it before the launch. */
static void
vm_config(struct session_config *vm, const char *path)
{
	memset(vm, 0, sizeof(*vm));
	vm->name = "vm1";
	vm->rootfs = "/";
	vm->daemon_path = "/x/swm-vmm";
	vm->kind = SESSION_KIND_VM;
	vm->net = SESSION_NET_NONE;
	vm->session_uid = vm->run_uid = vm->run_gid = 500100;
	vm->vm_gpu = path;
	vm->bus_fd = -1;
}

/*
 * A VM and its vmm-gfx started; g's book, the VMM's pid.  A start that
 * fails ends the test here: a pid of -1 given to kill(2) would signal
 * every process of the user.
 */
static pid_t
start(struct mon_gfx *g, struct session_config *vm)
{
	uint32_t	alert;
	pid_t		pid;

	nseen = 0;
	mon_gfx_init(g);
	vm_config(vm, "nctx");
	pid = mon_gfx_launch(g, vm, 3, &gpu, fake_launch, &alert);
	if (alert != 0 || pid <= 0 || g->pid <= 0)
		errx(1, "start: the VM and its vmm-gfx did not launch "
		    "(pid %d, vmm-gfx %d, alert %#x)", (int)pid, (int)g->pid,
		    (unsigned)alert);
	return (pid);
}

/*
 * The CREATE answer as the compositor reads it off fd: the answer into
 * *resp, the descriptors that came with it into fds (room for three, one
 * more than a VM's), close-on-exec; their count, or -1.
 */
static int
answer_read(int fd, struct helper_resp *resp, int *fds)
{
	struct iovec	 iov = { resp, sizeof(*resp) };
	struct msghdr	 mh;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(3 * sizeof(int))];
	} cbuf;
	int		 n = 0;

	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cbuf.buf;
	mh.msg_controllen = sizeof(cbuf.buf);
	if (recvmsg(fd, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(*resp) ||
	    (mh.msg_flags & MSG_CTRUNC))
		return (-1);
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp))
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS) {
			n = (int)((cp->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			memcpy(fds, CMSG_DATA(cp), (size_t)n * sizeof(int));
		}
	return (n);
}

/* The inode of fd's file, 0 for none. */
static ino_t
ino_of(int fd)
{
	struct stat	st;

	return (fd >= 0 && fstat(fd, &st) == 0 ? st.st_ino : 0);
}

/* Whether fd shows an event within ms. */
static int
event(int fd, int ms)
{
	struct pollfd	p = { fd, POLLIN, 0 };

	return (fd >= 0 && poll(&p, 1, ms) == 1 && p.revents != 0);
}

/* waitpid of pid, its status. */
static int
reap(pid_t pid)
{
	int	st = -1;

	while (waitpid(pid, &st, 0) == -1 && errno == EINTR)
		;
	return (st);
}

static void
test_start(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	struct stat		st;
	pid_t			vpid;
	struct helper_resp	resp;
	ino_t			cino = 0, bino = 0;
	int			before, ok, i, n = 0, sent = -1;
	int			ctl[2], bus[2], fds[3];
	char			b = 'f';

	fprintf(stderr, "--- the start ---\n");
	before = open_fds();
	vpid = start(&g, &vm);
	tally_check(vpid > 0 && nseen == 2 &&
	    seen[0].kind == SESSION_KIND_GFX &&
	    seen[1].kind == SESSION_KIND_VM && seen[1].pid == vpid &&
	    g.pid == seen[0].pid, "start: vmm-gfx first, then the VMM");
	tally_check(seen[0].nkeep == 2 && seen[0].rights == 0 &&
	    seen[0].frame && seen[0].frights == 0 && seen[0].dash_f &&
	    seen[0].fino != seen[0].ino[0] &&
	    strcmp(seen[0].gpu, "nctx") == 0,
	    "start: vmm-gfx keeps its socket end and its frame channel's end, "
	    "-F, neither taking a descriptor, on the VM's path");
	tally_check(strcmp(seen[0].node, gpu.node) == 0 &&
	    seen[0].minor == gpu.minor,
	    "start: vmm-gfx's config names the render node it was given");
	/* The frame channel's end 0: the compositor's, for the answer. */
	if (vm.gfx_frame > 0 && fstat(vm.gfx_frame, &st) == 0)
		cino = st.st_ino;
	tally_check(vm.gfx_frame > 0 && net_sock_ok(vm.gfx_frame, 1) &&
	    fcntl(vm.gfx_frame, F_GETFD) == FD_CLOEXEC &&
	    write(vm.gfx_frame, &b, 1) == 1 && seen[0].fdup >= 0 &&
	    recv(seen[0].fdup, &b, 1, MSG_DONTWAIT) == 1 && b == 'f',
	    "start: the frame channel's end 0 in the VM's config, taking "
	    "descriptors, close-on-exec; its peer vmm-gfx's -F");
	/* Not vmm-gfx's ends: no file the VMM keeps is either channel. */
	ok = seen[1].nkeep == 2 && seen[1].rights == 1 && seen[1].end_pipe &&
	    !seen[1].frame && seen[0].ino[0] != 0 && cino != 0;
	for (i = 0; ok && i < seen[1].nkeep; i++)
		ok = seen[1].ino[i] != 0 && seen[1].ino[i] != seen[0].ino[0] &&
		    seen[1].ino[i] != seen[0].fino && seen[1].ino[i] != cino;
	tally_check(ok,
	    "start: the VMM keeps its own end, taking descriptors, and "
	    "the end pipe's write end; not vmm-gfx's, no end of the frame "
	    "channel");
	(void)close(seen[0].fdup);
	tally_check(open_fds() == before + 2 && g.end >= 0 &&
	    fcntl(g.end, F_GETFD) == FD_CLOEXEC && vm.gfx_fd == 0 &&
	    vm.gfx_end == 0,
	    "start: the monitor keeps the pipe's read end, close-on-exec, and "
	    "the frame channel's end 0 for the answer; no other socket end, "
	    "no write end");
	/*
	 * handle_create's answer on a stream pair, as the helper wire is,
	 * the bus's end a pipe's, as session_launch would have set it.
	 */
	ok = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ctl) == 0 &&
	    pipe2(bus, O_CLOEXEC) == 0;
	if (ok) {
		bino = ino_of(bus[0]);
		(void)close(bus[1]);
		vm.bus_fd = bus[0];
		sent = monitor_create_answer(ctl[0], vpid, &vm);
		n = answer_read(ctl[1], &resp, fds);
	}
	tally_check(ok && sent == 0 && n == 2 &&
	    resp.magic == HELPER_MAGIC_RESP &&
	    resp.status == 0 && resp.pid == vpid && ino_of(fds[0]) == bino &&
	    ino_of(fds[1]) == cino && net_sock_ok(fds[1], 1) &&
	    vm.bus_fd == -1 && vm.gfx_frame == 0,
	    "start: the CREATE answer carries the bus's end, then the frame "
	    "channel's end 0, taking descriptors");
	for (i = 0; i < n; i++)
		(void)close(fds[i]);
	if (ok) {
		(void)close(ctl[0]);
		(void)close(ctl[1]);
	}
	tally_check(open_fds() == before + 1, "start: once sent, the monitor "
	    "keeps the pipe's read end alone: no bus end, no frame channel's");
	tally_check(!event(g.end, 0),
	    "start: the end pipe quiet while both run");
	tally_check(mon_gfx_busy(&g), "start: the slot is held");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
	mon_gfx_kill(&g);
	(void)mon_gfx_reaped(&g, g.pid == -1 ? 0 : seen[0].pid, T0);
	(void)reap(seen[0].pid);
}

/*
 * The CREATE answer that cannot be sent, the compositor's end gone:
 * handle_create kills the session then, and the monitor keeps no end.
 */
static void
test_answer_lost(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	pid_t			vpid;
	int			before, ok, sent = 0;
	int			ctl[2], bus[2];

	fprintf(stderr, "--- the answer lost ---\n");
	before = open_fds();
	vpid = start(&g, &vm);
	/* The fake launch's copy of end 1, not the monitor's. */
	if (seen[0].fdup >= 0)
		(void)close(seen[0].fdup);
	ok = vpid > 0 && vm.gfx_frame > 0 &&
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ctl) == 0 &&
	    pipe2(bus, O_CLOEXEC) == 0;
	if (ok) {
		(void)close(ctl[1]);
		(void)close(bus[1]);
		vm.bus_fd = bus[0];
		/* SIGPIPE ignored, as the monitor's loop has it. */
		sent = monitor_create_answer(ctl[0], vpid, &vm);
		(void)close(ctl[0]);
	}
	tally_check(ok && sent == -1 && vm.bus_fd == -1 && vm.gfx_frame == 0 &&
	    open_fds() == before + 1,
	    "answer lost: not sent; the bus's end and the frame channel's "
	    "end 0 closed all the same, the pipe's read end alone");
	if (vpid <= 0)
		return;
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
	mon_gfx_kill(&g);
	(void)mon_gfx_reaped(&g, g.pid == -1 ? 0 : seen[0].pid, T0);
	(void)reap(seen[0].pid);
}

static void
test_gfx_ends(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	pid_t			vpid, gpid;

	fprintf(stderr, "--- vmm-gfx ends, its VM runs ---\n");
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(gpid, SIGSEGV);
	(void)reap(gpid);
	tally_check(mon_gfx_reaped(&g, gpid, T0) && !mon_gfx_busy(&g) &&
	    mon_gfx_holds(&g, 1) && !mon_gfx_holds(&g, 0),
	    "gfx ends: reaped, the slot held by its VM alone");
	tally_check(!mon_gfx_cgroup_ends(&g, 1),
	    "gfx ends: its cgroup kept while "
	    "its VMM runs: the blobs the VMM maps stay charged to it");
	tally_check(mon_gfx_judge(&g, 1, T0) == 0 &&
	    mon_gfx_judge(&g, 1, T0 + MON_GFX_JUDGE_MS - 1) == 0,
	    "gfx ends: no alert while its VMM may still be ending");
	tally_check(mon_gfx_judge(&g, 1, LATER) == ALERT_GPU_LOST,
	    "gfx ends: the VMM still active MON_GFX_JUDGE_MS on: "
	    "ALERT_GPU_LOST");
	/* The VMM's device ends on the hang-up, and closes -E. */
	(void)kill(vpid, SIGUSR1);
	tally_check(event(g.end, 5000), "gfx ends: the VMM's end of the pipe "
	    "wakes the monitor");
	mon_gfx_end_event(&g);
	tally_check(g.end == -1 && mon_gfx_judge(&g, 1, LATER + 1) == 0 &&
	    !mon_gfx_reaped(&g, gpid, LATER),
	    "gfx ends: the alert once for the VM, nothing to kill");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
	tally_check(mon_gfx_cgroup_ends(&g, 0) && !mon_gfx_cgroup_ends(&g, 0),
	    "gfx ends: its cgroup goes at the VMM's reap, said once");
}

static void
test_vmm_ends(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	pid_t			vpid, gpid;
	int			st;

	fprintf(stderr, "--- the VM ends ---\n");
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(vpid, SIGKILL);
	tally_check(event(g.end, 5000), "vmm ends: its pipe hangs up");
	mon_gfx_end_event(&g);
	(void)reap(vpid);			/* the VMM's, first */
	st = reap(gpid);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL &&
	    mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 0, T0) == 0 &&
	    !mon_gfx_holds(&g, 0), "vmm ends: vmm-gfx killed, no alert, the "
	    "slot free once both are reaped");

	/*
	 * The VMM reaped, the pipe unseen, or a DESTROY: vmm-gfx killed and
	 * not yet reaped.  Its slot, and its name, which its cgroup is
	 * under, are held: a new VM of that name would share the group,
	 * and this vmm-gfx's reap would remove it.
	 */
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
	mon_gfx_kill(&g);
	tally_check(mon_gfx_busy(&g) && mon_gfx_holds(&g, 0) &&
	    !mon_gfx_cgroup_ends(&g, 0),
	    "vmm ends: the slot, its name and its cgroup held until vmm-gfx is "
	    "reaped");
	st = reap(gpid);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL &&
	    mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 0, T0) == 0 &&
	    g.end == -1 && !mon_gfx_holds(&g, 0), "vmm ends: killed with it, "
	    "no alert, the pipe closed, the name free");
	tally_check(mon_gfx_cgroup_ends(&g, 0), "vmm ends: its cgroup goes at "
	    "vmm-gfx's reap, the later one");

	/*
	 * A VM's clean end: its VMM closes -R and -E, then lingers while its
	 * exit tears down the guest.  vmm-gfx, killed for the pipe's event,
	 * is reaped first, in a pass before the VMM's.
	 */
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(vpid, SIGUSR1);
	tally_check(event(g.end, 5000), "vmm ends: -E closed on its way out");
	mon_gfx_end_event(&g);
	(void)reap(gpid);
	tally_check(mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 1,
	    T0) == 0 &&
	    mon_gfx_judge(&g, 1, T0 + 100) == 0,
	    "vmm ends: vmm-gfx reaped first, its VMM still active: no alert "
	    "yet");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
	tally_check(mon_gfx_judge(&g, 0, T0 + 200) == 0 &&
	    mon_gfx_judge(&g, 1, LATER) == 0,
	    "vmm ends: its VMM reaped in a later pass: no alert, ever");

	/* vmm-gfx's own exit on -R's hang-up, before the monitor's kill. */
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(gpid, SIGTERM);
	(void)reap(gpid);
	tally_check(mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 1,
	    T0) == 0,
	    "vmm ends: vmm-gfx ended unkilled, its VMM still active: no alert "
	    "yet");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
	mon_gfx_kill(&g);
	tally_check(mon_gfx_judge(&g, 0, T0 + 1) == 0 &&
	    mon_gfx_judge(&g, 1, LATER) == 0,
	    "vmm ends: its VMM reaped next: no alert");

	/* The monitor's own kill, the VM alive: no loss of its own. */
	vpid = start(&g, &vm);
	gpid = g.pid;
	mon_gfx_kill(&g);
	(void)reap(gpid);
	tally_check(mon_gfx_reaped(&g, gpid, T0) &&
	    mon_gfx_judge(&g, 1, LATER) == 0,
	    "vmm ends: the monitor's own kill raises nothing");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);

	/*
	 * Hang blame's take: vmm-gfx
	 * killed while its VM runs on, its end pipe closed unread, the VM
	 * still active long after: ALERT_GPU_TAKEN is the one band, never
	 * ALERT_GPU_LOST beside it.
	 */
	vpid = start(&g, &vm);
	gpid = g.pid;
	mon_gfx_kill(&g);
	tally_check(g.end == -1 && g.killed && mon_gfx_busy(&g),
	    "take: vmm-gfx killed, its end pipe closed unread, held to its "
	    "reap");
	(void)reap(gpid);
	tally_check(mon_gfx_reaped(&g, gpid, T0) &&
	    mon_gfx_judge(&g, 1, T0) == 0 &&
	    mon_gfx_judge(&g, 1, LATER) == 0 &&
	    mon_gfx_judge(&g, 1, LATER + MON_GFX_JUDGE_MS) == 0,
	    "take: its VM runs on, no ALERT_GPU_LOST at any judge");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
}

static void
test_end_pipe(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	pid_t			vpid, gpid;
	int			st, copy, n = 0, cp[2];

	fprintf(stderr, "--- the end pipe ---\n");
	/* The VMM's device ended: -E closed, the VMM lives on. */
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(vpid, SIGUSR1);
	tally_check(event(g.end, 5000),
	    "end pipe: its hang-up wakes the monitor");
	mon_gfx_end_event(&g);
	st = reap(gpid);
	tally_check(g.end == -1 && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL &&
	    mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 1, LATER) ==
	    ALERT_GPU_LOST && mon_gfx_judge(&g, 1, LATER) == 0,
	    "end pipe: hang-up with the VMM alive: vmm-gfx killed, the alert "
	    "once");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);

	/* A byte written: one wake, one kill, the pipe closed unread. */
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(vpid, SIGUSR2);
	tally_check(event(g.end, 5000), "end pipe: a byte wakes the monitor");
	copy = fcntl(g.end, F_DUPFD_CLOEXEC, 3);
	mon_gfx_end_event(&g);
	mon_gfx_end_event(&g);			/* a second: nothing */
	tally_check(copy >= 0 && ioctl(copy, FIONREAD, &n) == 0 && n == 1 &&
	    g.end == -1, "end pipe: the byte never read, the pipe closed: no "
	    "second wake");
	(void)close(copy);
	st = reap(gpid);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL &&
	    mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 1, LATER) ==
	    ALERT_GPU_LOST, "end pipe: one kill, and the alert");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);

	/* A stopped vmm-gfx: the VMM's wait ends its device; killed. */
	vpid = start(&g, &vm);
	gpid = g.pid;
	(void)kill(gpid, SIGSTOP);
	(void)kill(vpid, SIGUSR1);
	tally_check(event(g.end, 5000), "end pipe: a stopped vmm-gfx's device "
	    "ended");
	mon_gfx_end_event(&g);
	st = reap(gpid);
	tally_check(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL &&
	    mon_gfx_reaped(&g, gpid, T0) && mon_gfx_judge(&g, 1, LATER) ==
	    ALERT_GPU_LOST, "end pipe: a SIGSTOPped vmm-gfx killed, the alert "
	    "raised");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);

	/*
	 * A client of the gfx VM: no vmm-gfx, its end pipe alone.  Its
	 * device's end judged as a vmm-gfx's reap: the alert once, while its
	 * VMM runs on, never at its own end; a second event nothing.
	 */
	tally_check(pipe2(cp, O_CLOEXEC) == 0, "client: its end pipe");
	mon_gfx_client(&g, cp[0]);
	tally_check(g.pid == -1 && g.end == cp[0] && !mon_gfx_busy(&g) &&
	    !mon_gfx_holds(&g, 0), "client: no vmm-gfx, its end pipe kept");
	(void)close(cp[1]);
	mon_gfx_client_end(&g, T0);
	mon_gfx_client_end(&g, T0 + 100);	/* closed: nothing */
	tally_check(g.end == -1 && mon_gfx_judge(&g, 1, T0 + 1) == 0 &&
	    mon_gfx_judge(&g, 1, LATER) == ALERT_GPU_LOST &&
	    mon_gfx_judge(&g, 1, LATER) == 0, "client: its device's end, the "
	    "alert once after the judge's wait");
	tally_check(pipe2(cp, O_CLOEXEC) == 0, "client: a second end pipe");
	mon_gfx_client(&g, cp[0]);
	(void)close(cp[1]);
	mon_gfx_client_end(&g, T0);
	tally_check(mon_gfx_judge(&g, 0, LATER) == 0 && mon_gfx_judge(&g, 1,
	    LATER) == 0, "client: its VMM ended first: no alert");
	/* Its slot taken by the monitor: its device's end is no loss. */
	tally_check(pipe2(cp, O_CLOEXEC) == 0, "client: a third end pipe");
	mon_gfx_client(&g, cp[0]);
	g.killed = 1;
	(void)close(cp[1]);
	mon_gfx_client_end(&g, T0);
	tally_check(mon_gfx_judge(&g, 1, LATER) == 0, "client: its slot taken: "
	    "the take's alert alone");
}

static void
test_fails(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	struct mon_gfx_gpu	none = gpu;
	uint32_t		alert;
	pid_t			vpid;
	int			before;

	fprintf(stderr, "--- a start that fails ---\n");
	before = open_fds();
	fail_kind = SESSION_KIND_GFX;
	nseen = 0;
	mon_gfx_init(&g);
	vm_config(&vm, "nctx");
	vpid = mon_gfx_launch(&g, &vm, 3, &gpu, fake_launch, &alert);
	fail_kind = -1;
	tally_check(vpid > 0 && nseen == 2 && seen[1].kind == SESSION_KIND_VM &&
	    strcmp(seen[1].gpu, "none") == 0 && seen[1].nkeep == 0 &&
	    alert == ALERT_GPU_LOST && !mon_gfx_busy(&g) && g.end == -1 &&
	    open_fds() == before, "fails: a vmm-gfx that cannot launch: the "
	    "VM -G none, no -R or -E, ALERT_GPU_LOST, nothing open");
	tally_check(mon_gfx_judge(&g, 1, LATER) == 0 && !mon_gfx_cgroup_ends(&g,
	    0),
	    "fails: and no second alert, no cgroup to remove");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);

	/*
	 * Venus: dom0's vmm-gfx serves native context alone, so a VM on
	 * Venus that is no client of the gfx VM gets none of it: -G none,
	 * the alert.
	 */
	nseen = 0;
	mon_gfx_init(&g);
	vm_config(&vm, "venus");
	vpid = mon_gfx_launch(&g, &vm, 3, &gpu, fake_launch, &alert);
	tally_check(vpid > 0 && nseen == 1 && strcmp(seen[0].gpu,
	    "none") == 0 &&
	    alert == ALERT_GPU_LOST, "Venus: no vmm-gfx in dom0 for it, the VM "
	    "-G none, the alert");
	if (vpid > 0) {
		(void)kill(vpid, SIGKILL);
		(void)reap(vpid);
	}

	/* No vmm-gfx found, or no render node: the same. */
	none.daemon = NULL;
	nseen = 0;
	mon_gfx_init(&g);
	vm_config(&vm, "nctx");
	vpid = mon_gfx_launch(&g, &vm, 3, &none, fake_launch, &alert);
	tally_check(vpid > 0 && nseen == 1 && strcmp(seen[0].gpu,
	    "none") == 0 &&
	    alert == ALERT_GPU_LOST, "fails: no vmm-gfx found: the VM -G "
	    "none, the alert");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);

	/* The VMM cannot start: its vmm-gfx killed, reaped before the slot. */
	fail_kind = SESSION_KIND_VM;
	nseen = 0;
	mon_gfx_init(&g);
	vm_config(&vm, "nctx");
	vpid = mon_gfx_launch(&g, &vm, 3, &gpu, fake_launch, &alert);
	fail_kind = -1;
	if (seen[0].fdup >= 0)
		(void)close(seen[0].fdup);
	tally_check(vpid == -1 && alert == 0 && mon_gfx_busy(&g) &&
	    g.end == -1 &&
	    vm.gfx_frame == 0 && open_fds() == before, "fails: a VMM that "
	    "cannot launch: vmm-gfx killed, nothing open, no frame channel, "
	    "the slot held");
	(void)reap(seen[0].pid);
	tally_check(mon_gfx_reaped(&g, seen[0].pid, T0) &&
	    mon_gfx_judge(&g, 0, T0) == 0 &&
	    !mon_gfx_busy(&g), "fails: reaped, no alert, the slot free");

	/* Another path: the VMM alone, no vmm-gfx. */
	nseen = 0;
	mon_gfx_init(&g);
	vm_config(&vm, "none");
	vpid = mon_gfx_launch(&g, &vm, 3, &gpu, fake_launch, &alert);
	tally_check(vpid > 0 && nseen == 1 && seen[0].kind == SESSION_KIND_VM &&
	    alert == 0 && !mon_gfx_busy(&g), "fails: -G none starts no "
	    "vmm-gfx");
	(void)kill(vpid, SIGKILL);
	(void)reap(vpid);
}

/* A launch that records and starts nothing: its pid is no process's. */
static pid_t
record_launch(struct session_config *cfg)
{
	struct launched	*l = &seen[nseen++];

	memset(l, 0, sizeof(*l));
	l->kind = cfg->kind;
	l->frame = cfg->gfx_frame > 0;
	(void)snprintf(l->gpu, sizeof(l->gpu), "%s",
	    cfg->vm_gpu != NULL ? cfg->vm_gpu : "");
	return (l->pid = 1 << 30);
}

/*
 * In a child whose call nr fails EMFILE (a full descriptor table): the
 * VM -G none, the alert, nothing open.  The child's exit, 0 or 1.
 */
static int
pair_fails(int nr)
{
	struct session_config	vm;
	struct mon_gfx		g;
	uint32_t		alert;
	pid_t			pid;
	int			st = -1, before;

	if ((pid = fork()) == 0) {
		before = open_fds();
		if (fail_call(nr, EMFILE) != 0)
			_exit(2);
		nseen = 0;
		mon_gfx_init(&g);
		vm_config(&vm, "nctx");
		/* exit, not _exit: a coverage build writes its counts. */
		exit(mon_gfx_launch(&g, &vm, 3, &gpu, record_launch,
		    &alert) == 1 << 30 && nseen == 1 &&
		    strcmp(seen[0].gpu, "none") == 0 &&
		    alert == ALERT_GPU_LOST && open_fds() == before ? 0 : 1);
	}
	(void)waitpid(pid, &st, 0);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/*
 * In a child whose descriptor table has room for the wire's pair, the end
 * pipe and one more, so that the frame channel's pair fails EMFILE:
 * vmm-gfx without -F, the VM on its path, no alert, nothing open but the
 * pipe's read end, and one line that says it.  The child's exit, 0 or 1.
 */
static int
frame_fails(void)
{
	struct session_config	vm;
	struct mon_gfx		g;
	struct rlimit		rl;
	uint32_t		alert;
	pid_t			pid, vpid;
	char			path[] = "/tmp/gfxlog.XXXXXX", log[4096];
	const char		*p;
	ssize_t			n;
	int			st = -1, fd, top = STDERR_FILENO, before, lines;

	if ((pid = fork()) == 0) {
		/* Its stderr a file of its own, read back below. */
		if ((fd = mkstemp(path)) == -1 ||
		    dup2(fd, STDERR_FILENO) == -1)
			_exit(2);
		(void)unlink(path);
		(void)close(fd);
		/* Every descriptor up to the highest open one taken. */
		for (fd = 3; fd < 1024; fd++)
			if (fcntl(fd, F_GETFD) != -1)
				top = fd;
		while ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) != -1 &&
		    fd < top)
			;
		if (fd == -1 || getrlimit(RLIMIT_NOFILE, &rl) != 0)
			_exit(2);
		(void)close(fd);
		before = open_fds();
		/* Two pairs and a pipe need six; five are free. */
		rl.rlim_cur = (rlim_t)top + 1 + 5;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
			_exit(2);
		nseen = 0;
		mon_gfx_init(&g);
		vm_config(&vm, "nctx");
		vpid = mon_gfx_launch(&g, &vm, 3, &gpu, record_launch, &alert);
		n = pread(STDERR_FILENO, log, sizeof(log) - 1, 0);
		log[n > 0 ? n : 0] = '\0';
		for (lines = 0, p = log; (p = strstr(p, "its frame channel")) !=
		    NULL; p++)
			lines++;
		/* exit, not _exit: a coverage build writes its counts. */
		exit(vpid == 1 << 30 && nseen == 2 && !seen[0].frame &&
		    seen[1].kind == SESSION_KIND_VM &&
		    strcmp(seen[1].gpu, "nctx") == 0 && alert == 0 &&
		    vm.gfx_frame == 0 && g.end >= 0 &&
		    open_fds() == before + 1 && lines == 1 &&
		    strstr(log, "no GPU given") == NULL ? 0 : 1);
	}
	(void)waitpid(pid, &st, 0);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/* This process in a user namespace of its own, its uid and gid mapped. */
static int
own_ns(void)
{
	char	map[64];
	int	fd, n, bad = 0;
	uid_t	uid = getuid();
	gid_t	gid = getgid();

	if (unshare(CLONE_NEWUSER) != 0)
		return (-1);
	if ((fd = open("/proc/self/setgroups", O_WRONLY)) != -1) {
		bad |= write(fd, "deny", 4) != 4;
		(void)close(fd);
	}
	n = snprintf(map, sizeof(map), "%u %u 1\n", (unsigned)uid,
	    (unsigned)uid);
	if ((fd = open("/proc/self/uid_map", O_WRONLY)) == -1)
		return (-1);
	bad |= write(fd, map, (size_t)n) != n;
	(void)close(fd);
	n = snprintf(map, sizeof(map), "%u %u 1\n", (unsigned)gid,
	    (unsigned)gid);
	if ((fd = open("/proc/self/gid_map", O_WRONLY)) == -1)
		return (-1);
	bad |= write(fd, map, (size_t)n) != n;
	(void)close(fd);
	return (bad ? -1 : 0);
}

/* The screen VM's config, as mon_screen_config makes it. */
static void
screen_config(struct session_config *vm)
{
	vm_config(vm, "nctx");
	vm->name = SCREEN_NAME;
	vm->session_uid = vm->run_uid = vm->run_gid = SCREEN_UID;
	vm->screen = 1;
}

/*
 * In a child whose descriptor table has free slots alone: the screen's
 * launch fails before any launch, with ALERT_GPU_LOST, nothing open.  Five
 * leave no frame channel's pair, six no import channel's.  The child's
 * exit, 0 or 1.
 */
static int
screen_fd_fails(int free_slots)
{
	struct session_config	vm;
	struct mon_gfx		g;
	struct rlimit		rl;
	uint32_t		alert;
	pid_t			pid;
	int			st = -1, fd, top = STDERR_FILENO, before;

	if ((pid = fork()) == 0) {
		if ((fd = open("/dev/null", O_WRONLY)) == -1 ||
		    dup2(fd, STDERR_FILENO) == -1)
			_exit(2);
		(void)close(fd);
		for (fd = 3; fd < 1024; fd++)
			if (fcntl(fd, F_GETFD) != -1)
				top = fd;
		while ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) != -1 &&
		    fd < top)
			;
		if (fd == -1 || getrlimit(RLIMIT_NOFILE, &rl) != 0)
			_exit(2);
		(void)close(fd);
		before = open_fds();
		rl.rlim_cur = (rlim_t)top + 1 + (rlim_t)free_slots;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
			_exit(2);
		nseen = 0;
		mon_gfx_init(&g);
		screen_config(&vm);
		/* exit, not _exit: a coverage build writes its counts. */
		exit(mon_gfx_launch(&g, &vm, 0, &gpu, record_launch,
		    &alert) == -1 && nseen == 0 && alert == ALERT_GPU_LOST &&
		    vm.gfx_import == 0 && vm.gfx_frame == 0 &&
		    open_fds() == before ? 0 : 1);
	}
	(void)waitpid(pid, &st, 0);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/*
 * The screen VM's vmm-gfx:
 * its uid and name, its import channel, vmm-gfx's end taking descriptors
 * and the compositor's none; no screen on -G none.
 */
static void
test_screen(void)
{
	struct session_config	vm, g;
	struct mon_gfx		b;
	char			err[256];
	uint32_t		alert;
	pid_t			pid;
	int			before;

	fprintf(stderr, "--- the screen ---\n");
	screen_config(&vm);
	vm.gfx_import = 9;
	tally_check(mon_gfx_config(&g, &vm, 0, &gpu, 7, 8, err,
	    sizeof(err)) == 0 &&
	    g.session_uid == SCREEN_GFX_UID && g.screen &&
	    g.gfx_import == 9 && strcmp(g.name, SCREEN_GFX_NAME) == 0,
	    "screen: its vmm-gfx's uid, name and -I, of no slot");

	before = open_fds();
	nseen = 0;
	mon_gfx_init(&b);
	screen_config(&vm);
	pid = mon_gfx_launch(&b, &vm, 0, &gpu, fake_launch, &alert);
	tally_check(pid > 0 && alert == 0 && nseen == 2 &&
	    seen[0].kind == SESSION_KIND_GFX && seen[0].irights == 1 &&
	    seen[1].kind == SESSION_KIND_VM && seen[1].irights == -2 &&
	    strcmp(seen[1].gpu, "nctx") == 0,
	    "screen: vmm-gfx first, its -I taking descriptors; the VMM with "
	    "none");
	tally_check(vm.gfx_import > 2 && net_sock_ok(vm.gfx_import, 0) &&
	    vm.gfx_frame > 2 && open_fds() == before + 3 + (seen[0].fdup >= 0),
	    "screen: the compositor's import end, taking none, and its frame "
	    "channel's end, kept with the end pipe");
	(void)close(vm.gfx_import);
	(void)close(vm.gfx_frame);
	if (seen[0].fdup >= 0)
		(void)close(seen[0].fdup);
	(void)kill(pid, SIGKILL);
	(void)reap(pid);
	mon_gfx_kill(&b);
	(void)reap(b.pid);

	/* Its vmm-gfx cannot launch: no screen, never -G none. */
	before = open_fds();
	nseen = 0;
	fail_kind = SESSION_KIND_GFX;
	mon_gfx_init(&b);
	screen_config(&vm);
	tally_check(mon_gfx_launch(&b, &vm, 0, &gpu, fake_launch,
	    &alert) == -1 &&
	    nseen == 1 && alert == ALERT_GPU_LOST &&
	    strcmp(vm.vm_gpu, "nctx") == 0 && vm.gfx_import == 0 &&
	    open_fds() == before, "screen: no vmm-gfx, no screen, nothing "
	    "open");
	/* Its VMM cannot launch: its vmm-gfx killed, nothing open. */
	nseen = 0;
	fail_kind = SESSION_KIND_VM;
	mon_gfx_init(&b);
	screen_config(&vm);
	tally_check(mon_gfx_launch(&b, &vm, 0, &gpu, fake_launch,
	    &alert) == -1 &&
	    nseen == 2 && b.killed && vm.gfx_import == 0 &&
	    vm.gfx_frame == 0, "screen: no VMM: its vmm-gfx killed");
	fail_kind = -1;
	(void)reap(b.pid);
	mon_gfx_kill(&b);
	if (seen[0].fdup >= 0)
		(void)close(seen[0].fdup);
	tally_check(open_fds() == before, "screen: and nothing open");
	tally_check(screen_fd_fails(5) == 0 && screen_fd_fails(6) == 0,
	    "screen: no frame channel's pair, or no import channel's: not "
	    "started");
}

static void
test_config(void)
{
	struct session_config	vm, g;
	struct mon_gfx_gpu	bad = gpu;
	struct mon_gfx		b;
	char			err[256], path[] = "/tmp/gfxpw.XXXXXX";
	uint32_t		alert;
	pid_t			pid;
	int			fd, st = -1;

	fprintf(stderr, "--- the config ---\n");
	vm_config(&vm, "nctx");
	vm.vm_ram = 2ULL << 30;
	vm.cg_cpu_max = 150;
	vm.cg_cpu_weight = 200;
	tally_check(mon_gfx_config(&g, &vm, 31, &gpu, 7, 0, err,
	    sizeof(err)) == 0 &&
	    g.session_uid == SESSION_GFX_UID(31) &&
	    g.cg_mem_max == (2ULL << 30) + VGPU_HV_SIZE &&
	    g.cg_pids_max == GFX_PIDS_MAX &&
	    g.cg_cpu_max == 150 && g.cg_cpu_weight == 200,
	    "config: slot 31's uid, the VM's RAM and the GPU's region, "
	    "GFX_PIDS_MAX tasks, the VM's CPU");
	vm.vm_ram = UINT64_MAX - VGPU_HV_SIZE + 1;
	tally_check(mon_gfx_config(&g, &vm, 31, &gpu, 7, 0, err,
	    sizeof(err)) == -1 &&
	    strstr(err, "overflow memory.max") != NULL,
	    "config: guest RAM whose sum with the region overflows: refused");
	vm.vm_ram = 2ULL << 30;
	tally_check(mon_gfx_config(&g, &vm, SESSION_GFX_LOW, &gpu, 7, 0, err,
	    sizeof(err)) == 0 && g.session_uid == SESSION_GFX_UID(SESSION_GFX_LOW)
	    && SESSION_GFX_UID_HI(g.session_uid) &&
	    mon_gfx_config(&g, &vm, SESSION_GFX_UIDS - 1, &gpu, 7, 0, err,
	    sizeof(err)) == 0 && g.session_uid == SESSION_DISP_UID_BASE - 1,
	    "config: slots past the low 32 take the top's uids, up to the "
	    "disposables'");
	tally_check(mon_gfx_config(&g, &vm, SESSION_GFX_UIDS, &gpu, 7, 0, err,
	    sizeof(err)) == -1 &&
	    mon_gfx_config(&g, &vm, -1, &gpu, 7, 0, err, sizeof(err)) == -1 &&
	    strstr(err, "no vmm-gfx uid") != NULL,
	    "config: no slot past the last");

	/* A config the validator refuses: the next path down. */
	bad.node = "dev/dri/renderD128";
	nseen = 0;
	mon_gfx_init(&b);
	vm_config(&vm, "nctx");
	tally_check(mon_gfx_launch(&b, &vm, 3, &bad, record_launch, &alert) ==
	    1 << 30 && nseen == 1 && alert == ALERT_GPU_LOST &&
	    strcmp(seen[0].gpu, "none") == 0, "config: refused: the VM -G "
	    "none, the alert");
	bad = gpu;
	bad.minor = -1;
	nseen = 0;
	vm_config(&vm, "nctx");
	tally_check(mon_gfx_launch(&b, &vm, 3, &bad, record_launch, &alert) ==
	    1 << 30 && nseen == 1 && alert == ALERT_GPU_LOST,
	    "config: no render node: the VM -G none, the alert");
	tally_check(pair_fails(SYS_socketpair) == 0 &&
	    pair_fails(SYS_pipe2) == 0,
	    "config: no socket pair, or no end pipe: the same, nothing open");
	tally_check(frame_fails() == 0,
	    "config: no frame channel's pair: vmm-gfx "
	    "without -F, the VM on its path, one line, no alert");
	tally_check(!mon_gfx_reaped(&b, 0, T0) && !mon_gfx_reaped(&b, -1, T0),
	    "config: no pid is vmm-gfx's");

	/* A slot's uid a passwd line names: refused. */
	if ((fd = mkstemp(path)) == -1 ||
	    dprintf(fd, "root:x:0:0::/root:/bin/sh\nsquat:x:%u:%u::/:/bin/sh\n",
	    (unsigned)SESSION_GFX_UID(5), (unsigned)SESSION_GFX_UID(5)) < 0)
		exit(1);
	(void)close(fd);
	vm_config(&vm, "nctx");
	if ((pid = fork()) == 0) {
		if (geteuid() != 0 && own_ns() != 0)
			_exit(3);
		if (unshare(CLONE_NEWNS) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount(path, "/etc/passwd", NULL, MS_BIND, NULL) != 0)
			_exit(2);
		/* exit, not _exit: a coverage build writes its counts. */
		exit(mon_gfx_config(&g, &vm, 5, &gpu, 7, 0, err,
		    sizeof(err)) == -1 && strstr(err, "real user") != NULL &&
		    mon_gfx_config(&g, &vm, 6, &gpu, 7, 0, err,
		    sizeof(err)) == 0 ? 0 : 1);
	}
	(void)waitpid(pid, &st, 0);
	(void)unlink(path);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 3)
		tally_skip_note(1, "no user namespace; a slot's uid in "
		    "passwd not run");
	else
		tally_check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
		    "config: a slot's uid in passwd: refused, the next taken");
}

int
main(void)
{
	tally_plan(70);
	fprintf(stderr, "=== mon_gfx ===\n");
	(void)signal(SIGUSR1, child_sig);
	(void)signal(SIGUSR2, child_sig);
	/* As the monitor's loop: an answer to a gone compositor is -1. */
	(void)signal(SIGPIPE, SIG_IGN);
	tally_check(mon_gfx_path("nctx") && mon_gfx_path("venus") &&
	    !mon_gfx_path("none") && !mon_gfx_path("") &&
	    !mon_gfx_path(NULL), "path: nctx and venus are vmm-gfx's");
	test_start();
	test_answer_lost();
	test_gfx_ends();
	test_vmm_ends();
	test_end_pipe();
	test_fails();
	test_config();
	test_screen();
	return (tally_done());
}
