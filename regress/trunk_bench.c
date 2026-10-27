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
 * trunk_bench -- the gfx VM's trunk under KVM (doc/design-gfx-vm.md,
 * decisions 19 and 21): the monitor of a gfx VM whose /init is
 * trunk_echo, and the clients of its ports.
 *
 *	trunk_bench -v vmm -k blob -K sha256 -i cpio -I sha256 bench
 *	trunk_bench -v vmm -k blob -K sha256 -i cpio -I sha256 [-y fake] \
 *	    clients cmd1 cmd2
 *	trunk_bench -v vmm -k blob -K sha256 -i cpio -I sha256 -g cmd \
 *	    venus cmd1 cmd2
 *	trunk_bench -v vmm -k blob -K sha256 [-i cpio -I sha256] [-y fake] \
 *	    boot runs
 *	trunk_bench -v vmm -k blob -K sha256 -i cpio -I sha256 -g cmd fuzz
 *	trunk_bench -v vmm -M vmm-gfx -N node venus cmd1 cmd2
 *	trunk_bench -v vmm -M vmm-gfx -N node run cmd1 [... cmd4]
 *
 * It starts swm-vmm -W as the monitor will: the control socket on fd 3,
 * each port a pair whose gfx VM end takes no descriptor and whose client
 * end does, the gfx VM end's send buffer GFXVM_PORT_SNDBUF (forced, as
 * root; else the most a user may ask), each port given by ADD.  The
 * VMM's console goes to our stdout.
 *
 * bench measures the trunk and holds it to decision 21's bars:
 *
 *	fence idle         one FENCE round trip, port 1 alone, against the
 *	                   same answer code (trunk_answer.h) on a socket
 *	                   pair: the added p99 at most 250 us
 *	fence flood        the same, ports 2 to 4 flooding SUBMIT pieces
 *	                   of 32 KiB: at most 500 us
 *	fence small        the same, ports 2 to 4 flooding RES_UNREF, the
 *	                   smallest message: at most 500 us
 *	up                 one port's SUBMIT pieces: at least 1 GB/s
 *	records            one port's FENCEs, 100 to 200 in flight: at least
 *	                   100000 a second
 *	fair               four ports flooding: each within 10% of an
 *	                   equal share
 *
 * each latency leg ROUNDS round trips a run, RUNS runs; said per run
 * (p50, p99, max) and as the median of the runs' p99 with their spread.
 * Each bar's line ends PASS or FAIL; the exit is 0 when every one passed.
 *
 * clients runs each cmd under sh with its port's client end on fd 9 (a
 * client swm-vmm, -G path -R 9), the two at once, and then, beside them
 * on ports 3 and 4: a client that sends what vmm-gfx sends has its port
 * closed and no other; a client that hangs up closes its own alone.
 * Each check is said PASS or FAIL.  With -y, as boot's, below.
 *
 * boot starts the blob as it is, the gfx VM's image, runs times:
 * boot to ready is the VMM's start to its first client's END, a port
 * closed, held to decision 8's 5 s at p99; the first start also ends a
 * second slot's client and a deleted slot's next one.  With -y, the gfx
 * VM has its four slots' GPU devices (-Y): each slot's dom0
 * vmm-gfx is fake, vgfx_fake -G nctx, its frame channel and end pipe
 * ours; each fake must take its HELLO and end clean as its VMM does.
 * With -g instead, each slot's real vmm-gfx: sh -c cmd sh slotN, its
 * socket on 3 and its frame channel on 4, e.g. a vmm-gfx -G
 * nctx -S in a root of the render node alone.
 *
 * fuzz starts the blob with an initramfs whose /init is not the agent
 * (regress/gfxvm_fuzz.c), with -g's real slots, and waits for the
 * VM to end by itself, as that /init powers it off: no ADD, no client.
 * Its exit said, and each slot's vmm-gfx held to end clean.
 *
 * -M starts the gfx VM as the monitor does, as root (start_mon): venus
 * runs check-vm's leg 10 and the compositor's EXPORTs; run, the
 * measure's (doc/design-gfx-vm.md), one to four client commands
 * at once, each with its port on fd 9, nothing judged but the slots'
 * ends and the cgroups'.
 */

#define _GNU_SOURCE	/* SO_SNDBUFFORCE */

#include "vmm/vgpu_trunk.h"
#include "vmm/vgpu_frame.h"
#include "regress/trunk_answer.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/mon_gfxvm.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/session.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS		10000		/* round trips a run */
#define RUNS		5
#define WAIT_MS		30000		/* the gfx VM's boot, at most */
#define FLOOD_MS	3000		/* the fair leg's flood */
#define UP_BYTES	(2ULL << 30)	/* the up leg's pieces */
#define RECORDS		200000		/* the records leg's FENCEs */
#define WINDOW		200		/* FENCEs in flight: under 256 */
#define BAR_IDLE_NS	250000ULL
#define BAR_FLOOD_NS	500000ULL
#define BAR_UP		1000000000ULL	/* bytes a second */
#define BAR_RECORDS	100000ULL	/* a second */
#define BAR_FAIR	10		/* % off an equal share */
#define CLIENT_FD	9
#define BOOT_RUNS	50		/* boot's starts, at most */
#define BOOT_WAIT_MS	30000		/* a start to ready, at most */
#define BAR_BOOT_MS	5000		/* decision 8 */
#define ALIVE_MS	200		/* a powered-off VM's VMM exits within it */

static int		ctl = -1;		/* the monitor's end of -W */
static int		port[GFXVM_SLOTS + 1];	/* client ends, by slot */
static int		comp[GFXVM_SLOTS + 1];	/* -M: compositors' ends */
static pid_t		vmm = -1;
static const char	*yfake;		/* -y: the slots' fake vmm-gfx */
static const char	*ycmd;		/* -g: a real one's command, sh's */
static const char	*mpath;		/* -M: the slots' vmm-gfx */
static const char	*mnode;		/* -N: their render node */
static pid_t		yfk[GFXVM_SLOTS];
static int		yours[2 * GFXVM_SLOTS];	/* frame channels, end pipes */
#define Y_FD		10		/* -Y's descriptors, from */
#define Y_HIGH		100		/* ours, kept clear of them */
static int		failed;
static volatile int	flood_stop;
static uint64_t		flood_bytes[GFXVM_SLOTS + 1];

static uint64_t
now_ns(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

static void
verdict(int ok, const char *line)
{
	printf("trunk_bench: %s: %s\n", line, ok ? "PASS" : "FAIL");
	fflush(stdout);
	if (!ok)
		failed = 1;
}

/* A descriptor moved to Y_HIGH or above, close-on-exec. */
static int
high(int fd)
{
	int	h;

	if ((h = fcntl(fd, F_DUPFD_CLOEXEC, Y_HIGH)) == -1)
		err(1, "F_DUPFD");
	(void)close(fd);
	return (h);
}

/*
 * The slots' fakes (-y): slot n's socket pair, the fake on its end as
 * fd 3; the VMM's end into vm[3n], its frame channel's into vm[3n + 1]
 * and its end pipe's write end into vm[3n + 2], ours kept.
 */
static void
fakes(int *vm)
{
	char	name[16];
	int	n, rs[2], fs[2], ep[2], off = 0;

	for (n = 0; n < GFXVM_SLOTS; n++) {
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
		    rs) != 0 || socketpair(AF_UNIX, SOCK_SEQPACKET |
		    SOCK_CLOEXEC, 0, fs) != 0 || pipe2(ep, O_CLOEXEC) != 0)
			err(1, "socketpair");
		(void)snprintf(name, sizeof(name), "slot%d", n + 1);
		/*
		 * A real slot vmm-gfx (-g) takes the socket as 3 and
		 * the frame channel as 4, each end taking no descriptor, as
		 * the monitor gives them; the fake, the socket alone.
		 */
		if (ycmd != NULL && (setsockopt(rs[1], SOL_SOCKET,
		    SO_PASSRIGHTS, &off, sizeof(off)) != 0 ||
		    setsockopt(fs[1], SOL_SOCKET, SO_PASSRIGHTS, &off,
		    sizeof(off)) != 0))
			err(1, "SO_PASSRIGHTS");
		fflush(stdout);
		if ((yfk[n] = fork()) == -1)
			err(1, "fork");
		if (yfk[n] == 0) {
			if (dup2(rs[1], 3) == -1 ||
			    (ycmd != NULL && dup2(fs[1], 4) == -1))
				_exit(126);
			if (ycmd != NULL)
				execl("/bin/sh", "sh", "-c", ycmd, "sh", name,
				    (char *)NULL);
			else
				execl(yfake, "vgfx_fake", "-G", "nctx", "-R",
				    "3", "-S", "-n", name, (char *)NULL);
			_exit(127);
		}
		(void)close(rs[1]);
		vm[3 * n] = high(rs[0]);
		vm[3 * n + 1] = high(fs[0]);
		vm[3 * n + 2] = high(ep[1]);
		if (ycmd != NULL) {
			(void)close(fs[1]);
			yours[2 * n] = -1;
		} else
			yours[2 * n] = high(fs[1]);
		yours[2 * n + 1] = high(ep[0]);
	}
}

/* The slots' fakes' exits, each 0: HELLO taken, ended clean. */
static int
fakes_end(void)
{
	int	n, st, ok = 1;

	for (n = 0; n < GFXVM_SLOTS; n++) {
		if (waitpid(yfk[n], &st, 0) != yfk[n] || !WIFEXITED(st) ||
		    WEXITSTATUS(st) != 0)
			ok = 0;
		if (yours[2 * n] != -1)
			(void)close(yours[2 * n]);
		(void)close(yours[2 * n + 1]);
	}
	return (ok);
}

/* The gfx VM's VMM, -W on fd 3, the blob on 4, the cpio on 5. */
static void
start(const char *vpath, const char *blob, const char *ksum,
    const char *cpio, const char *isum)
{
	char	yarg[GFXVM_SLOTS][32];
	const char	*av[32];
	int	sv[2], b, c = -1, ym[3 * GFXVM_SLOTS], n, a;

	if (yfake != NULL || ycmd != NULL)
		fakes(ym);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if ((b = open(blob, O_RDONLY | O_CLOEXEC)) == -1)
		err(1, "%s", blob);
	if (cpio != NULL && (c = open(cpio, O_RDONLY | O_CLOEXEC)) == -1)
		err(1, "%s", cpio);
	fflush(stdout);
	if ((vmm = fork()) == -1)
		err(1, "fork");
	if (vmm == 0) {
		if (dup2(sv[1], 3) == -1 || dup2(b, 4) == -1 ||
		    (c != -1 && dup2(c, 5) == -1))
			_exit(126);
		a = 0;
		av[a++] = "swm-vmm";
		av[a++] = "-W";
		av[a++] = "3";
		av[a++] = "-k";
		av[a++] = "4";
		av[a++] = "-B";
		av[a++] = "-K";
		av[a++] = ksum;
		if (c != -1) {
			av[a++] = "-i";
			av[a++] = "5";
			av[a++] = "-I";
			av[a++] = isum;
		}
		for (n = 0; (yfake != NULL || ycmd != NULL) &&
		    n < GFXVM_SLOTS; n++) {
			if (dup2(ym[3 * n], Y_FD + 3 * n) == -1 ||
			    dup2(ym[3 * n + 1], Y_FD + 3 * n + 1) == -1 ||
			    dup2(ym[3 * n + 2], Y_FD + 3 * n + 2) == -1)
				_exit(126);
			(void)snprintf(yarg[n], sizeof(yarg[n]),
			    "%d:%d:%d:%d", n + 1, Y_FD + 3 * n,
			    Y_FD + 3 * n + 1, Y_FD + 3 * n + 2);
			av[a++] = "-Y";
			av[a++] = yarg[n];
		}
		av[a++] = "-c";
		av[a++] = "2";
		av[a++] = "-t";
		av[a++] = "600";
		av[a] = NULL;
		execv(vpath, (char *const *)av);
		_exit(127);
	}
	for (n = 0; (yfake != NULL || ycmd != NULL) &&
	    n < 3 * GFXVM_SLOTS; n++)
		(void)close(ym[n]);
	(void)close(sv[1]);
	(void)close(b);
	if (c != -1)
		(void)close(c);
	ctl = sv[0];
}

/*
 * Whether the gfx VM's VMM still runs: a port closed by an END, not by
 * a VM that ended.  Its status kept for stop when it did not.
 */
static int	vmm_st, vmm_reaped;

static int
alive(void)
{
	(void)poll(NULL, 0, ALIVE_MS);	/* a VM that ended has, by now */
	if (vmm_reaped)
		return (0);
	if (waitpid(vmm, &vmm_st, WNOHANG) == vmm)
		vmm_reaped = 1;
	return (!vmm_reaped);
}

/* The gfx VM's VMM gone: -W closed, its exit reaped and said. */
static int
stop(void)
{
	(void)close(ctl);
	if (!vmm_reaped && waitpid(vmm, &vmm_st, 0) != vmm)
		err(1, "waitpid");
	vmm_reaped = 0;
	return (WIFEXITED(vmm_st) ? WEXITSTATUS(vmm_st) :
	    128 + WTERMSIG(vmm_st));
}

/*
 * -M: the gfx VM started as the monitor starts it (lib/libsession/
 * mon_gfxvm.c, doc/design-gfx-vm.md): the book, the role's parent
 * cgroup, each slot's vmm-gfx (mpath, -G nctx -S on mnode) and the VMM
 * from the monitor's configs through the launcher, the VMM booting the
 * tree's signed gfxvm image; each port by mon_gfxvm_port and its ADD by
 * mon_gfxvm_add, each DEL by mon_gfxvm_release and mon_gfxvm_dels.  As
 * root.  Before the start no slot is free, so a client then falls to
 * the next path, as the tree says.
 */
static struct mon_gfxvm	book;
static int		max_ok = 1;	/* each slot's memory.max read back */

/* Slot slot's memory.max, read back, is bytes. */
static int
max_is(int slot, uint64_t bytes)
{
	char		 path[128];
	FILE		*f;
	unsigned long long v = 0;
	int		 ok;

	(void)snprintf(path, sizeof(path), SESSION_CGROUP_GFXVM_ROOT
	    "/%s/memory.max", mon_gfxvm_slot_name(slot));
	if ((f = fopen(path, "r")) == NULL)
		return (0);
	ok = fscanf(f, "%llu", &v) == 1 && v == bytes;
	(void)fclose(f);
	return (ok);
}

/* pid's cgroup, its one line's path, holds want. */
static int
cgroup_is(pid_t pid, const char *want)
{
	char	path[64], line[256];
	FILE	*f;
	int	ok = 0;

	(void)snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)pid);
	if ((f = fopen(path, "r")) == NULL)
		return (0);
	if (fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		ok = strcmp(line, want) == 0;
	}
	(void)fclose(f);
	return (ok);
}

static void
start_mon(const char *vpath)
{
	struct session_config	cfg;
	struct mon_gfx_gpu	gpu;
	struct gpu_box		b;
	struct gpu_fn		fn;
	struct gpu_row		on;
	struct gpu_vm		vm;
	struct gpu_pick		p;
	const char		*path;
	char			errbuf[256], line[GPU_VMM_LINE_MAX], want[96];
	int			y[GFXVM_SLOTS][3], rs[2], fs[2], ep[2], sv[2];
	int			n, k, ok;

	mon_gfxvm_init(&book);
	/* Before the start, a client on a box whose gfx VM row is on. */
	memset(&b, 0, sizeof(b));
	memset(&fn, 0, sizeof(fn));
	memset(&on, 0, sizeof(on));
	on.state = GPU_ALLOWED;
	b.fn = &fn;
	b.n = b.ng = 1;
	b.box = GPU_BOX_READ;
	b.g[0].row[gpu_path_slot(GPU_VENUS)] = &on;
	b.g[0].row[gpu_path_slot(GPU_GFXVM)] = &on;
	memset(&vm, 0, sizeof(vm));
	vm.gfxvm = mon_gfxvm_free(&book) != 0;
	gpu_tree(&b, &vm, NULL, &p);
	verdict(!vm.gfxvm && p.path == GPU_NONE && p.fell == GPU_FELL_GFXVM &&
	    gpu_vmm_path(&p, "client", 1, &path, line, sizeof(line)) ==
	    ALERT_GPU_NOT_GIVEN && strcmp(path, "none") == 0, "-M: before "
	    "the gfx VM is ready, a client gets no GPU (no Venus in dom0), "
	    "said");
	if (session_gfxvm_parent(mon_gfxvm_parent_max()) != 0)
		err(1, "the role's parent cgroup");
	gpu.daemon = mpath;
	gpu.node = mnode;
	gpu.sys = "/sys";
	if (sscanf(mnode, "/dev/dri/renderD%d", &gpu.minor) != 1)
		errx(2, "-N %s: no render node", mnode);
	for (n = 0; n < GFXVM_SLOTS; n++) {
		if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, rs) != 0 ||
		    net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_1, fs) != 0 ||
		    pipe2(ep, O_CLOEXEC) != 0)
			err(1, "slot %d's pairs", n + 1);
		if (mon_gfxvm_slot_config(&cfg, n + 1, &gpu, rs[1], fs[1],
		    errbuf, sizeof(errbuf)) != 0)
			errx(1, "slot %d: %s", n + 1, errbuf);
		fflush(stdout);
		if ((yfk[n] = session_launch(&cfg)) < 0)
			errx(1, "slot %d's vmm-gfx: the launch failed", n + 1);
		book.s[n].gfx.pid = yfk[n];
		book.s[n].gfx.cg = 1;
		(void)close(rs[1]);
		(void)close(fs[1]);
		y[n][0] = rs[0];
		y[n][1] = fs[0];
		y[n][2] = ep[1];
		yours[2 * n] = -1;
		yours[2 * n + 1] = ep[0];
	}
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv) != 0)
		err(1, "-W");
	if (mon_gfxvm_config(&cfg, vpath, sv[1], y, errbuf,
	    sizeof(errbuf)) != 0 || session_vm_files_open(&cfg, errbuf,
	    sizeof(errbuf)) != 0)
		errx(1, "the gfx VM: %s", errbuf);
	fflush(stdout);
	if ((vmm = session_launch(&cfg)) < 0)
		errx(1, "the gfx VM: the launch failed");
	session_vm_files_close(&cfg);
	(void)close(sv[1]);
	for (n = 0; n < GFXVM_SLOTS; n++)
		for (k = 0; k < 3; k++)
			(void)close(y[n][k]);
	mon_gfxvm_started(&book, vmm, sv[0], now_ns() / 1000000);
	ctl = sv[0];
	ok = cgroup_is(vmm, "0::/scrotwm-gfxvm/" GFXVM_NAME);
	for (n = 0; n < GFXVM_SLOTS; n++) {
		(void)snprintf(want, sizeof(want), "0::/scrotwm-gfxvm/%s",
		    mon_gfxvm_slot_name(n + 1));
		ok = ok && cgroup_is(yfk[n], want);
	}
	verdict(ok && mon_gfxvm_ready(&book) && mon_gfxvm_free(&book) == 1,
	    "-M: the gfx VM's VMM and its four slots' vmm-gfx launched from "
	    "the monitor's configs, each in the role's parent cgroup");
}

/* -M's end: the role's cgroups gone, its parent too. */
static void
stop_mon(void)
{
	int	n, ok;

	ok = session_gfxvm_cleanup(GFXVM_NAME) == 0;
	for (n = 1; n <= GFXVM_SLOTS; n++)
		ok = session_gfxvm_cleanup(mon_gfxvm_slot_name(n)) == 0 && ok;
	ok = rmdir(SESSION_CGROUP_GFXVM_ROOT) == 0 && ok;
	verdict(max_ok, "-M: each slot's memory.max its client's RAM and "
	    "region at its ADD, the share of no client after its DEL");
	verdict(ok, "-M: the role's cgroups removed at its end");
}

/*
 * fd on CLIENT_FD in a child, kept across its exec: dup2 of a
 * descriptor to itself is a no-op that keeps its close-on-exec.
 */
static int
client_fd(int fd)
{
	if (fd == CLIENT_FD)
		return (fcntl(fd, F_SETFD, 0) == -1 ? -1 : 0);
	return (dup2(fd, CLIENT_FD) == -1 ? -1 : 0);
}

/* A port in slot: the pair, the send buffer, ADD; the client's end. */
static int
add(uint32_t slot)
{
	struct vgt_ctl	rec;
	int		sv[2], sz = (int)GFXVM_PORT_SNDBUF;

	if (mpath != NULL) {
		uint64_t	m;
		int		fp[2];

		if (mon_gfxvm_slot_mem(1ULL << 30, &m) != 0 ||
		    mon_gfxvm_slot_max((int)slot, m) != 0 ||
		    !max_is((int)slot, m))
			max_ok = 0;
		if (mon_gfxvm_port(sv) != 0 || net_rights_pair(SOCK_SEQPACKET,
		    NET_RIGHTS_OFF_1, fp) != 0)
			err(1, "mon_gfxvm_port");
		if (mon_gfxvm_add(&book, (int)slot, (int)slot, sv[0], fp[1],
		    1ULL << 30, 0) != 0)
			err(1, "mon_gfxvm_add");
		(void)close(sv[0]);
		(void)close(fp[1]);
		comp[slot] = fp[0];
		return (sv[1]);
	}
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, sv) != 0)
		err(1, "net_rights_pair");
	if (setsockopt(sv[0], SOL_SOCKET, SO_SNDBUFFORCE, &sz,
	    sizeof(sz)) != 0)
		(void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_ADD;
	rec.slot = slot;
	rec.ram = 1ULL << 30;
	if (vgt_ctl_send(ctl, &rec, sv[0], -1) != 0)
		err(1, "ADD");
	(void)close(sv[0]);
	return (sv[1]);
}

static void
del(uint32_t slot)
{
	struct vgt_ctl	rec;

	if (mpath != NULL) {
		if (mon_gfxvm_release(&book, (int)slot) != (int)slot ||
		    mon_gfxvm_dels(&book) != 0 || mon_gfxvm_free(&book) == 0)
			errx(1, "DEL of slot %u: not taken", slot);
		if (mon_gfxvm_slot_max((int)slot, GFXVM_SLOT_IDLE) != 0 ||
		    !max_is((int)slot, GFXVM_SLOT_IDLE))
			max_ok = 0;
		return;
	}
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_DEL;
	rec.slot = slot;
	if (vgt_ctl_send(ctl, &rec, -1, -1) != 0)
		err(1, "DEL");
}

static void
fence_msg(struct vgw_fence *f, uint64_t n)
{
	memset(f, 0, sizeof(*f));
	f->hdr.type = VGW_FENCE;
	f->hdr.len = sizeof(*f);
	f->hdr.seq = n;
	f->ctx = 1;
	f->fence = n;
}

/* One message within ms into buf: its length, 0 at a hang-up, -1 none. */
static ssize_t
recv_ms(int fd, void *buf, size_t len, int ms)
{
	struct pollfd	p;
	ssize_t		n;

	/* One call when it is there: the bench's own cost kept small. */
	if ((n = recv(fd, buf, len, MSG_DONTWAIT)) >= 0 || errno != EAGAIN)
		return (n);
	p.fd = fd;
	p.events = POLLIN;
	p.revents = 0;
	if (poll(&p, 1, ms) != 1)
		return (-1);
	return (recv(fd, buf, len, 0));
}

/* A FENCE out on fd and its FENCE_SIGNALED back within ms. */
static int
fence_rt(int fd, uint64_t n, int ms)
{
	struct vgw_fence	f, g;

	fence_msg(&f, n);
	if (send(fd, &f, sizeof(f), 0) != sizeof(f))
		return (-1);
	if (recv_ms(fd, &g, sizeof(g), ms) != sizeof(g) ||
	    g.hdr.type != VGW_FENCE_SIGNALED || g.fence != n)
		return (-1);
	return (0);
}

static int	hello(int);

/*
 * A client's first exchange, as a client VMM's setup: HELLO of the Venus
 * capset, and its CAPSET back within ms.  0 or -1.
 */
static int
greet(int fd, int ms)
{
	uint8_t	buf[VGW_READ_SETUP];
	ssize_t	n;

	if (hello(fd) != 0 || (n = recv_ms(fd, buf, sizeof(buf), ms)) <= 0 ||
	    vgw_check(buf, (size_t)n) != VGW_CAPSET)
		return (-1);
	return (0);
}

/* The direct baseline: trunk_answer on the other end of a pair. */
static void *
direct(void *arg)
{
	uint8_t		m[VGT_MSG_MAX + 1], a[TRUNK_ANSWER_MAX];
	uint32_t	n;
	ssize_t		r;
	int		fd = *(int *)arg;

	while ((r = recv(fd, m, sizeof(m), 0)) > 0)
		if ((n = trunk_answer(m, (uint32_t)r, a)) > 0)
			(void)send(fd, a, n, 0);
	return (NULL);
}

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t	x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y);
}

struct lat {
	uint64_t	p50, p99, max;
};

/* ROUNDS round trips on fd: its p50, p99 and max. */
static struct lat
rounds(int fd)
{
	static uint64_t	t[ROUNDS];
	struct lat	l;
	uint64_t	t0;
	int		i;

	for (i = 0; i < ROUNDS; i++) {
		t0 = now_ns();
		if (fence_rt(fd, (uint64_t)i + 1, 5000) != 0)
			errx(1, "a round trip lost");
		t[i] = now_ns() - t0;
	}
	qsort(t, ROUNDS, sizeof(t[0]), cmp_u64);
	l.p50 = t[ROUNDS / 2];
	l.p99 = t[ROUNDS * 99 / 100];
	l.max = t[ROUNDS - 1];
	return (l);
}

/* A flooding client: its slot's messages until flood_stop. */
struct flood {
	int		slot;
	uint32_t	type;	/* VGW_SUBMIT or VGW_RES_UNREF */
	pthread_t	th;
};

static void *
flood(void *arg)
{
	struct flood		*fl = arg;
	static __thread uint8_t	 piece[sizeof(struct vgw_submit) +
				    VGW_PIECE_MAX];
	struct vgw_submit	 s;
	struct vgw_res_unref	 u;
	size_t			 len;
	ssize_t			 w;

	memset(piece, 0, sizeof(piece));
	if (fl->type == VGW_SUBMIT) {
		memset(&s, 0, sizeof(s));
		s.hdr.type = VGW_SUBMIT;
		s.hdr.len = sizeof(piece);
		s.ctx = 1;
		s.total = VGW_PIECE_MAX;
		s.size = VGW_PIECE_MAX;
		memcpy(piece, &s, sizeof(s));
		len = sizeof(piece);
	} else {
		memset(&u, 0, sizeof(u));
		u.hdr.type = VGW_RES_UNREF;
		u.hdr.len = sizeof(u);
		u.res = 1;
		memcpy(piece, &u, sizeof(u));
		len = sizeof(u);
	}
	while (!flood_stop) {
		w = send(port[fl->slot], piece, len, MSG_DONTWAIT);
		if (w == (ssize_t)len)
			__atomic_add_fetch(&flood_bytes[fl->slot], len,
			    __ATOMIC_RELAXED);
		else if (w == -1 && errno == EAGAIN) {
			struct pollfd	p = { port[fl->slot], POLLOUT, 0 };

			(void)poll(&p, 1, 10);
		} else
			break;
	}
	return (NULL);
}

static void
floods(struct flood *fl, int from, int to, uint32_t type)
{
	int	i;

	flood_stop = 0;
	for (i = from; i <= to; i++) {
		fl[i].slot = i;
		fl[i].type = type;
		flood_bytes[i] = 0;
		if (pthread_create(&fl[i].th, NULL, flood, &fl[i]) != 0)
			errx(1, "pthread_create");
	}
}

/* The floods stopped, and every port drained: its FENCE answered. */
static void
floods_end(struct flood *fl, int from, int to)
{
	int	i;

	flood_stop = 1;
	for (i = from; i <= to; i++) {
		(void)pthread_join(fl[i].th, NULL);
		if (fence_rt(port[i], 1, 60000) != 0)
			errx(1, "slot %d did not drain", i);
	}
}

/* One latency leg: RUNS runs, trunk and direct alternating. */
static void
leg_fence(const char *name, int dfd, uint32_t flood_type, uint64_t bar)
{
	struct flood	fl[GFXVM_SLOTS + 1];
	struct lat	tr[RUNS], di[RUNS];
	uint64_t	tp99[RUNS], dp99[RUNS], added;
	char		line[256];
	int		r;

	for (r = 0; r < RUNS; r++) {
		if (flood_type != 0)
			floods(fl, 2, GFXVM_SLOTS, flood_type);
		tr[r] = rounds(port[1]);
		if (flood_type != 0)
			floods_end(fl, 2, GFXVM_SLOTS);
		di[r] = rounds(dfd);
		printf("trunk_bench: fence %s run %d: trunk p50 %llu p99 %llu "
		    "max %llu us, direct p50 %llu p99 %llu max %llu us\n",
		    name, r + 1,
		    (unsigned long long)tr[r].p50 / 1000,
		    (unsigned long long)tr[r].p99 / 1000,
		    (unsigned long long)tr[r].max / 1000,
		    (unsigned long long)di[r].p50 / 1000,
		    (unsigned long long)di[r].p99 / 1000,
		    (unsigned long long)di[r].max / 1000);
		tp99[r] = tr[r].p99;
		dp99[r] = di[r].p99;
	}
	qsort(tp99, RUNS, sizeof(tp99[0]), cmp_u64);
	qsort(dp99, RUNS, sizeof(dp99[0]), cmp_u64);
	added = tp99[RUNS / 2] > dp99[RUNS / 2] ?
	    tp99[RUNS / 2] - dp99[RUNS / 2] : 0;
	(void)snprintf(line, sizeof(line), "fence %s: p99 median trunk %llu "
	    "us (runs %llu to %llu), direct %llu us; added %llu us, bar %llu",
	    name, (unsigned long long)tp99[RUNS / 2] / 1000,
	    (unsigned long long)tp99[0] / 1000,
	    (unsigned long long)tp99[RUNS - 1] / 1000,
	    (unsigned long long)dp99[RUNS / 2] / 1000,
	    (unsigned long long)added / 1000, (unsigned long long)bar / 1000);
	verdict(added <= bar, line);
}

/* One port's SUBMIT pieces up, until its last FENCE comes back. */
static void
leg_up(void)
{
	struct flood	fl[GFXVM_SLOTS + 1];
	uint64_t	t0, dt, rate;
	char		line[160];

	t0 = now_ns();
	floods(fl, 1, 1, VGW_SUBMIT);
	while (__atomic_load_n(&flood_bytes[1], __ATOMIC_RELAXED) < UP_BYTES)
		(void)poll(NULL, 0, 5);
	floods_end(fl, 1, 1);
	dt = now_ns() - t0;
	rate = flood_bytes[1] * 1000000000ULL / dt;
	(void)snprintf(line, sizeof(line), "up: %llu MB in %llu ms, %llu "
	    "MB/s, bar %llu", (unsigned long long)flood_bytes[1] / 1000000,
	    (unsigned long long)dt / 1000000,
	    (unsigned long long)rate / 1000000,
	    (unsigned long long)BAR_UP / 1000000);
	verdict(rate >= BAR_UP, line);
}

/* One port's FENCEs, WINDOW / 2 to WINDOW in flight, each answered. */
static void
leg_records(void)
{
	struct vgw_fence	f, g;
	uint64_t		sent = 0, got = 0, t0, dt, rate;
	char			line[160];

	t0 = now_ns();
	while (got < RECORDS) {
		/* Topped up to WINDOW each time half of it is back. */
		if (sent - got <= WINDOW / 2)
			while (sent < RECORDS && sent - got < WINDOW) {
				fence_msg(&f, ++sent);
				if (send(port[1], &f, sizeof(f), 0) !=
				    sizeof(f))
					err(1, "send");
			}
		if (recv_ms(port[1], &g, sizeof(g), 5000) != sizeof(g) ||
		    g.fence != got + 1)
			errx(1, "the records leg lost an answer");
		got++;
	}
	dt = now_ns() - t0;
	rate = RECORDS * 1000000000ULL / dt;
	(void)snprintf(line, sizeof(line), "records: %d FENCEs answered in "
	    "%llu ms, %llu a second, bar %llu", RECORDS,
	    (unsigned long long)dt / 1000000, (unsigned long long)rate,
	    (unsigned long long)BAR_RECORDS);
	verdict(rate >= BAR_RECORDS, line);
}

/* Four ports flooding at once: each port's share of what went up. */
static void
leg_fair(void)
{
	struct flood	fl[GFXVM_SLOTS + 1];
	uint64_t	b[GFXVM_SLOTS + 1], sum = 0, mean, off, worst = 0;
	char		line[256];
	int		i;

	floods(fl, 1, GFXVM_SLOTS, VGW_SUBMIT);
	(void)poll(NULL, 0, FLOOD_MS);
	for (i = 1; i <= GFXVM_SLOTS; i++)
		b[i] = __atomic_load_n(&flood_bytes[i], __ATOMIC_RELAXED);
	floods_end(fl, 1, GFXVM_SLOTS);
	for (i = 1; i <= GFXVM_SLOTS; i++)
		sum += b[i];
	mean = sum / GFXVM_SLOTS;
	for (i = 1; i <= GFXVM_SLOTS; i++) {
		off = b[i] > mean ? b[i] - mean : mean - b[i];
		if (off * 100 / mean > worst)
			worst = off * 100 / mean;
	}
	(void)snprintf(line, sizeof(line), "fair: four ports %llu %llu %llu "
	    "%llu MB in %d ms, %llu MB/s in all; worst %llu%% off an equal "
	    "share, bar %d", (unsigned long long)b[1] / 1000000,
	    (unsigned long long)b[2] / 1000000,
	    (unsigned long long)b[3] / 1000000,
	    (unsigned long long)b[4] / 1000000, FLOOD_MS,
	    (unsigned long long)(sum * 1000 / FLOOD_MS) / 1000000,
	    (unsigned long long)worst, BAR_FAIR);
	verdict(worst <= BAR_FAIR, line);
}

static void
bench(void)
{
	pthread_t	th;
	int		sv[2], i;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if (pthread_create(&th, NULL, direct, &sv[1]) != 0)
		errx(1, "pthread_create");
	for (i = 1; i <= GFXVM_SLOTS; i++)
		if (fence_rt(port[i], 1, i == 1 ? WAIT_MS : 5000) != 0)
			errx(1, "slot %d: no answer from the gfx VM", i);
	printf("trunk_bench: the gfx VM answers on four ports\n");
	leg_fence("idle", sv[0], 0, BAR_IDLE_NS);
	leg_fence("flood", sv[0], VGW_SUBMIT, BAR_FLOOD_NS);
	leg_fence("small", sv[0], VGW_RES_UNREF, BAR_FLOOD_NS);
	leg_up();
	leg_records();
	leg_fair();
	(void)shutdown(sv[0], SHUT_RDWR);
	(void)pthread_join(th, NULL);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* Whether fd was closed by the gfx VM's VMM: a hang-up, at once. */
static int
hung(int fd, int ms)
{
	struct pollfd	p;

	p.fd = fd;
	p.events = POLLIN;
	p.revents = 0;
	return (poll(&p, 1, ms) == 1 && (p.revents & POLLHUP) != 0);
}

static void
clients(char **cmd)
{
	struct vgw_reply	r;
	uint64_t		t0;
	char			line[160];
	pid_t			pid[2];
	int			i, st, ok;

	if (greet(port[3], WAIT_MS) != 0 || fence_rt(port[3], 1, 5000) != 0)
		errx(1, "no answer from the gfx VM");
	/* A slot's vmm-gfx made again: ADD to its CAPSET, the jail's start. */
	del(4);
	t0 = now_ns();
	port[4] = add(4);
	ok = greet(port[4], 5000) == 0;
	t0 = now_ns() - t0;
	(void)snprintf(line, sizeof(line), "clients: a slot's next client, "
	    "ADD to its CAPSET, in %llu ms, bar 5000",
	    (unsigned long long)t0 / 1000000);
	verdict(ok && t0 <= 5000000000ULL, line);
	for (i = 0; i < 2; i++) {
		fflush(stdout);
		if ((pid[i] = fork()) == -1)
			err(1, "fork");
		if (pid[i] == 0) {
			if (client_fd(port[i + 1]) != 0)
				_exit(126);
			execl("/bin/sh", "sh", "-c", cmd[i], (char *)NULL);
			_exit(127);
		}
		(void)close(port[i + 1]);
	}
	for (i = 0; i < 2; i++) {
		if (waitpid(pid[i], &st, 0) != pid[i])
			err(1, "waitpid");
		printf("trunk_bench: client %d exit %d\n", i + 1,
		    WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
	}

	/* A client's hang-up: its port alone. */
	(void)close(port[4]);
	port[4] = -1;
	ok = fence_rt(port[3], 2, 5000) == 0;
	verdict(ok, "clients: a client's hang-up closes its own port, the "
	    "next port still answers");
	/* A client that sends what vmm-gfx sends: its port alone. */
	memset(&r, 0, sizeof(r));
	r.hdr.type = VGW_REPLY;
	r.hdr.len = sizeof(r);
	ok = send(port[3], &r, sizeof(r), 0) == sizeof(r) &&
	    hung(port[3], 5000);
	del(1);
	port[1] = add(1);
	ok = ok && greet(port[1], 5000) == 0 &&
	    fence_rt(port[1], 3, 5000) == 0;
	verdict(ok, "clients: a client that sends a REPLY has its port "
	    "closed; slot 1, deleted, takes a new client, which is answered");
}

/*
 * venus: each cmd under sh with its port's client end on fd 9,
 * the two at once, slots 1 and 2, the gfx VM's own vmm-gfx serving them
 * on its slots' devices; nothing of the bench's own on the ports, whose
 * fakes' answers a real vmm-gfx would not give.  Each exit said.
 */
static void
venus(char **cmd)
{
	pid_t	pid[2];
	int	i, st;

	for (i = 0; i < 2; i++) {
		fflush(stdout);
		if ((pid[i] = fork()) == -1)
			err(1, "fork");
		if (pid[i] == 0) {
			if (client_fd(port[i + 1]) != 0)
				_exit(126);
			execl("/bin/sh", "sh", "-c", cmd[i], (char *)NULL);
			_exit(127);
		}
		(void)close(port[i + 1]);
	}
	for (i = 0; i < 2; i++) {
		if (waitpid(pid[i], &st, 0) != pid[i])
			err(1, "waitpid");
		printf("trunk_bench: client %d exit %d\n", i + 1,
		    WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
	}
}

/*
 * -M's compositor: EXPORTs on client 1's frame channel as dom0's
 * compositor sends them, one at a time, each answered within the
 * compositor's 1 s.  While client 1 runs, each resource id from 1 is
 * asked until one comes back OK: its frame blob (vgpu_client), the
 * others UNKNOWN or KIND.  That one then EXPORT_ROUNDS times, timed.
 * Each OK reply holds one dma-buf whose exporter is i915, dom0's
 * driver: the slot's GEM object, no frame copied.
 */
#define EXPORT_IDS	16
#define EXPORT_ROUNDS	200
#define EXPORT_WAIT_MS	1200		/* past the compositor's 1 s */
#define BAR_EXPORT_NS	100000000ULL	/* a tenth of BUS_EXPORT_MS */
static uint64_t		cseq;

/* fd's exporter, from fdinfo, is name. */
static int
exp_is(int fd, const char *name)
{
	char	path[64], line[128];
	FILE	*f;
	int	ok = 0;

	(void)snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	if ((f = fopen(path, "r")) == NULL)
		return (0);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, "exp_name:", 9) == 0) {
			line[strcspn(line, "\n")] = '\0';
			ok = strcmp(line + 9 + strspn(line + 9, " \t"),
			    name) == 0;
		}
	(void)fclose(f);
	return (ok);
}

/* One EXPORT of res on c: its code, 0 none; the dma-buf into *fd. */
static uint32_t
cexport(int c, uint32_t res, int *fd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	} cm;
	struct vgf_export	 x;
	struct vgf_export_reply	 r;
	struct cmsghdr		*cp;
	struct msghdr		 msg;
	struct iovec		 iov;
	struct pollfd		 p;

	*fd = -1;
	memset(&x, 0, sizeof(x));
	x.hdr.type = VGF_EXPORT;
	x.hdr.len = sizeof(x);
	x.hdr.seq = ++cseq;
	x.res = res;
	if (send(c, &x, sizeof(x), MSG_NOSIGNAL) != sizeof(x))
		return (0);
	p.fd = c;
	p.events = POLLIN;
	if (poll(&p, 1, EXPORT_WAIT_MS) != 1)
		return (0);
	iov.iov_base = &r;
	iov.iov_len = sizeof(r);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	if (recvmsg(c, &msg, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(r))
		return (0);
	if ((cp = CMSG_FIRSTHDR(&msg)) != NULL && cp->cmsg_type == SCM_RIGHTS)
		memcpy(fd, CMSG_DATA(cp), sizeof(int));
	if (vgf_check((uint8_t *)&r, sizeof(r)) != VGF_EXPORT_REPLY ||
	    r.hdr.seq != cseq || r.res != res || (r.code == VGF_OK) !=
	    (*fd != -1)) {
		if (*fd != -1)
			(void)close(*fd);
		*fd = -1;
		return (0);
	}
	return (r.code);
}

static void
venus_exports(char **cmd)
{
	static uint64_t	t[EXPORT_ROUNDS];
	char		line[160];
	pid_t		pid[2];
	uint64_t	t0;
	uint32_t	res = 0, r, code;
	int		i, st, fd, found = 0, all = 1, n = 0;

	for (i = 0; i < 2; i++) {
		fflush(stdout);
		if ((pid[i] = fork()) == -1)
			err(1, "fork");
		if (pid[i] == 0) {
			if (client_fd(port[i + 1]) != 0)
				_exit(126);
			execl("/bin/sh", "sh", "-c", cmd[i], (char *)NULL);
			_exit(127);
		}
		(void)close(port[i + 1]);
	}
	/* Its frame blob, while client 1 runs. */
	while (!found && waitpid(pid[0], &st, WNOHANG) == 0) {
		for (r = 1; r <= EXPORT_IDS && !found; r++) {
			code = cexport(comp[1], r, &fd);
			if (code == VGF_OK) {
				found = exp_is(fd, "i915");
				res = r;
				(void)close(fd);
			} else if (code == 0)
				break;	/* the channel is over */
		}
		(void)poll(NULL, 0, 20);
	}
	verdict(found, "-M: a client's SHAREABLE frame blob EXPORTed through "
	    "the gfx VM: one dma-buf of i915, the slot's own, no copy");
	for (i = 0; found && i < EXPORT_ROUNDS; i++) {
		t0 = now_ns();
		code = cexport(comp[1], res, &fd);
		t[n] = now_ns() - t0;
		if (code != VGF_OK || !exp_is(fd, "i915"))
			all = 0;
		else
			n++;
		if (fd != -1)
			(void)close(fd);
	}
	if (found) {
		qsort(t, (size_t)n, sizeof(t[0]), cmp_u64);
		(void)snprintf(line, sizeof(line), "-M: EXPORT relayed p50 %llu "
		    "us p99 %llu us max %llu us over %d, bar %llu ms",
		    n ? (unsigned long long)(t[n / 2] / 1000) : 0ULL,
		    n ? (unsigned long long)(t[n * 99 / 100] / 1000) : 0ULL,
		    n ? (unsigned long long)(t[n - 1] / 1000) : 0ULL, n,
		    (unsigned long long)(BAR_EXPORT_NS / 1000000));
		verdict(all && n == EXPORT_ROUNDS &&
		    t[n * 99 / 100] < BAR_EXPORT_NS, line);
	} else
		verdict(0, "-M: EXPORT relayed: no frame blob to time");
	for (i = 0; i < 2; i++) {
		if (i > 0 || found)
			if (waitpid(pid[i], &st, 0) != pid[i])
				err(1, "waitpid");
		printf("trunk_bench: client %d exit %d\n", i + 1,
		    WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
	}
}

/*
 * -M run (the measure, doc/design-gfx-vm.md): n client commands
 * at once, each under sh with its port's client end on fd 9, as the
 * monitor's clients would have theirs; their exits said.
 */
static void
run(char **cmd, int n)
{
	pid_t	pid[GFXVM_SLOTS];
	int	i, st;

	for (i = 0; i < n; i++) {
		fflush(stdout);
		if ((pid[i] = fork()) == -1)
			err(1, "fork");
		if (pid[i] == 0) {
			if (client_fd(port[i + 1]) != 0)
				_exit(126);
			execl("/bin/sh", "sh", "-c", cmd[i], (char *)NULL);
			_exit(127);
		}
		(void)close(port[i + 1]);
	}
	for (i = 0; i < n; i++) {
		if (waitpid(pid[i], &st, 0) != pid[i])
			err(1, "waitpid");
		printf("trunk_bench: client %d exit %d\n", i + 1,
		    WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
	}
}

/* A client's first message: a HELLO of the Venus capset. */
static int
hello(int fd)
{
	struct vgw_hello	h;

	memset(&h, 0, sizeof(h));
	h.hdr.type = VGW_HELLO;
	h.hdr.len = sizeof(h);
	h.hdr.seq = 1;
	h.version = VGW_VERSION;
	h.capset = 4;
	return (send(fd, &h, sizeof(h), 0) == sizeof(h) ? 0 : -1);
}

/*
 * The gfx VM's image booted runs times (doc/design-gfx-vm.md):
 * from the VMM's start to the END of slot 1's first client, its port
 * closed, is boot to ready (decision 8's 5 s); on the first boot, slot
 * 2's client too, and slot 1's next tag after a DEL.
 */
static void
boot(const char *vpath, const char *blob, const char *ksum, const char *cpio,
    const char *isum, int runs)
{
	uint64_t	t[BOOT_RUNS], t0;
	char		line[192];
	int		r, c, c2, ok = 1, more = 1, st, fk = 1;

	for (r = 0; r < runs; r++) {
		t0 = now_ns();
		start(vpath, blob, ksum, cpio, isum);
		c = add(1);
		if (hello(c) != 0 || !hung(c, BOOT_WAIT_MS)) {
			ok = 0;
			t[r] = UINT64_MAX;
		} else {
			t[r] = now_ns() - t0;
			ok = ok && alive();
		}
		(void)close(c);
		if (r == 0) {
			c = add(2);
			more = hello(c) == 0 && hung(c, 5000) &&
			    alive();
			(void)close(c);
			del(1);
			c2 = add(1);
			more = more && hello(c2) == 0 && hung(c2, 5000) &&
			    alive();
			(void)close(c2);
			del(2);
		}
		del(1);
		st = stop();
		if (yfake != NULL || ycmd != NULL)
			fk = fakes_end() && fk;
		printf("trunk_bench: boot run %d: ready in %llu ms, swm-vmm "
		    "exit %d\n", r + 1, t[r] == UINT64_MAX ? 0ULL :
		    (unsigned long long)(t[r] / 1000000), st);
		if (st != 0)
			ok = 0;
	}
	verdict(ok, "boot: each client's first record ended by the gfx "
	    "VM's END, its port closed; each VMM ends clean");
	verdict(more, "boot: a second slot, and a deleted slot's next tag, "
	    "the same");
	if (yfake != NULL || ycmd != NULL)
		verdict(fk, "boot: -Y, each slot's fake vmm-gfx took its HELLO "
		    "and ended clean with its VMM");
	qsort(t, (size_t)runs, sizeof(t[0]), cmp_u64);
	(void)snprintf(line, sizeof(line), "boot: ready p50 %llu ms p99 "
	    "%llu ms over %d starts, bar %d", (unsigned long long)
	    (t[runs / 2] / 1000000), (unsigned long long)
	    (t[runs * 99 / 100] / 1000000), runs, BAR_BOOT_MS);
	verdict(ok && t[runs * 99 / 100] <= BAR_BOOT_MS * 1000000ULL, line);
}

int
main(int argc, char **argv)
{
	const char	*vpath = NULL, *blob = NULL, *ksum = NULL;
	const char	*cpio = NULL, *isum = NULL;
	int		 ch, i, st;

	(void)signal(SIGPIPE, SIG_IGN);
	while ((ch = getopt(argc, argv, "g:I:i:K:k:M:N:v:y:")) != -1) {
		switch (ch) {
		case 'g':
			ycmd = optarg;
			break;
		case 'I':
			isum = optarg;
			break;
		case 'i':
			cpio = optarg;
			break;
		case 'K':
			ksum = optarg;
			break;
		case 'k':
			blob = optarg;
			break;
		case 'M':
			mpath = optarg;
			break;
		case 'N':
			mnode = optarg;
			break;
		case 'v':
			vpath = optarg;
			break;
		case 'y':
			yfake = optarg;
			break;
		default:
			errx(2, "usage");
		}
	}
	argc -= optind;
	argv += optind;
	if (vpath != NULL && blob != NULL && ksum != NULL &&
	    (cpio == NULL) == (isum == NULL) && argc == 2 &&
	    strcmp(argv[0], "boot") == 0) {
		ch = atoi(argv[1]);
		if (ch < 1 || ch > BOOT_RUNS)
			errx(2, "boot: 1 to %d runs", BOOT_RUNS);
		boot(vpath, blob, ksum, cpio, isum, ch);
		return (failed);
	}
	if (vpath != NULL && blob != NULL && ksum != NULL && cpio != NULL &&
	    isum != NULL && ycmd != NULL && argc == 1 &&
	    strcmp(argv[0], "fuzz") == 0) {
		start(vpath, blob, ksum, cpio, isum);
		if (waitpid(vmm, &st, 0) != vmm)
			err(1, "waitpid");
		(void)close(ctl);
		printf("trunk_bench: swm-vmm exit %d\n",
		    WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
		verdict(fakes_end(), "-Y: each slot's vmm-gfx ended clean "
		    "with its VMM");
		return (failed);
	}
	if (mpath != NULL && mnode != NULL && vpath != NULL && argc >= 2 &&
	    argc <= GFXVM_SLOTS + 1 && strcmp(argv[0], "run") == 0) {
		start_mon(vpath);
		for (i = 1; i < argc; i++)
			port[i] = add((uint32_t)i);
		run(argv + 1, argc - 1);
		for (i = 1; i < argc; i++)
			del((uint32_t)i);
		(void)poll(NULL, 0, 500);
		printf("trunk_bench: swm-vmm exit %d\n", stop());
		verdict(fakes_end(), "-M: each slot's vmm-gfx ended clean with "
		    "its VMM");
		stop_mon();
		return (failed);
	}
	if (mpath != NULL && mnode != NULL && vpath != NULL && argc == 3 &&
	    strcmp(argv[0], "venus") == 0) {
		start_mon(vpath);
		for (i = 1; i <= GFXVM_SLOTS; i++)
			port[i] = add((uint32_t)i);
		venus_exports(argv + 1);
		for (i = 1; i <= GFXVM_SLOTS; i++)
			del((uint32_t)i);
		(void)poll(NULL, 0, 500);
		printf("trunk_bench: swm-vmm exit %d\n", stop());
		verdict(fakes_end(), "-M: each slot's vmm-gfx ended clean with "
		    "its VMM");
		stop_mon();
		return (failed);
	}
	if (vpath == NULL || blob == NULL || ksum == NULL || cpio == NULL ||
	    isum == NULL || argc < 1 ||
	    (strcmp(argv[0], "bench") != 0 &&
	    ((strcmp(argv[0], "clients") != 0 &&
	    strcmp(argv[0], "venus") != 0) || argc != 3)))
		errx(2, "usage: trunk_bench -v vmm -k blob -K sha -i cpio "
		    "-I sha bench | clients|venus cmd1 cmd2 | -v vmm -k blob "
		    "-K sha boot runs");
	start(vpath, blob, ksum, cpio, isum);
	for (i = 1; i <= GFXVM_SLOTS; i++)
		port[i] = add((uint32_t)i);
	if (strcmp(argv[0], "bench") == 0)
		bench();
	else if (strcmp(argv[0], "venus") == 0)
		venus(argv + 1);
	else
		clients(argv + 1);	/* slots 1 and 2 the clients' */
	for (i = 1; i <= GFXVM_SLOTS; i++)
		del((uint32_t)i);
	(void)poll(NULL, 0, 500);	/* the DELs said on the console */
	(void)close(ctl);
	if (waitpid(vmm, &st, 0) != vmm)
		err(1, "waitpid");
	printf("trunk_bench: swm-vmm exit %d\n",
	    WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
	if (yfake != NULL || ycmd != NULL)
		verdict(fakes_end(), "-Y: each slot's vmm-gfx ended clean with "
		    "its VMM");
	return (failed);
}
