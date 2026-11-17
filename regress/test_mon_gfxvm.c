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
 * test_mon_gfxvm -- the monitor's book for the gfx VM
 * (lib/libsession/mon_gfxvm.c; doc/design-gfx-vm.md, "The monitor: start,
 * clients, end") and the tree's gfx VM row (lib/libsession/gpu.c), with no
 * monitor: its VMM and its slots' vmm-gfx are children of this test that
 * wait to be killed, the control socket a pair whose other end the test
 * reads as the gfx VM's VMM would.
 *
 *   the tree: the gfx VM after native context and before Venus, only
 *     with its row allowed and a slot; with no slot the next path and
 *     GPU_FELL_GFXVM; a held GPU with an allowed VFIO row whole to its
 *     VM; the code's gfx VM rows "none", so no gfx VM starts
 *   the configs: the VMM's -- its name, uid, image flavor, RAM, vCPUs,
 *     limits, -W and the four -Y, no -u, no bus, the role's cgroup --
 *     and each slot's vmm-gfx's -- -G nctx -S, its uid, GFXVM_SLOT_IDLE
 *     --; the role's rules refuse what is not its own
 *   the book: the start with the monitor, not at a client; ADD and its
 *     record; a fifth client none; a slot held until its DEL is taken,
 *     a DEL that waits for room and one that fails; each slot's
 *     memory.max at ADD; a take, that slot out and its vmm-gfx killed,
 *     the others on; every slot out, the end; the restart's wait
 *     doubling, capped, reset only after a run with no slot out
 *   the port: its ends' rights, its send buffer GFXVM_PORT_SNDBUF as
 *     root, refused whole when not
 */

#define _GNU_SOURCE

#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/mon_gfxvm.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "vmm/vgpu_trunk.h"
#include "vmm/vmm.h"
#include "tally.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* A child that waits to be killed: a stand-in VMM or slot vmm-gfx. */
static pid_t
waiter(void)
{
	pid_t	pid;

	if ((pid = fork()) == -1) {
		perror("fork");
		exit(1);
	}
	if (pid == 0) {
		for (;;)
			(void)pause();
	}
	return (pid);
}

/* pid's wait status. */
static int
reap(pid_t pid)
{
	int	st = 0;

	(void)waitpid(pid, &st, 0);
	return (st);
}

/* One control record off the VMM's end, and how many descriptors. */
static int
ctl_read(int fd, struct vgt_ctl *rec, int *nfd)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*c;
	ssize_t		 n;
	int		 fds[4], i;

	iov.iov_base = rec;
	iov.iov_len = sizeof(*rec);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	*nfd = 0;
	if ((n = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC)) !=
	    (ssize_t)sizeof(*rec))
		return (-1);
	for (c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
			*nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			memcpy(fds, CMSG_DATA(c), (size_t)*nfd * sizeof(int));
			for (i = 0; i < *nfd; i++)
				(void)close(fds[i]);
		}
	return (0);
}

/* A box of the display GPU alone, its gfx VM row r (NULL: the code's). */
static void
box_of(struct dev_box *b, struct gpu_fn *fn, uint16_t device,
    const struct gpu_row *nctx, const struct gpu_row *venus,
    const struct gpu_row *gfxvm)
{
	memset(b, 0, sizeof(*b));
	memset(fn, 0, sizeof(*fn));
	(void)snprintf(fn->addr, sizeof(fn->addr), "0000:00:02.0");
	fn->vendor = PCI_VENDOR_INTEL;
	fn->device = device;
	fn->cls = 0x030000;
	fn->cls_ok = 1;
	fn->boot = 1;
	(void)snprintf(fn->drv, sizeof(fn->drv), "i915");
	b->fn = fn;
	b->n = 1;
	b->disp = 0;
	b->box = GPU_BOX_READ;
	b->ng = 1;
	b->g[0].fi = 0;
	dev_box_rows(b);
	if (nctx != NULL || venus != NULL || gfxvm != NULL) {
		b->g[0].row[gpu_path_slot(GPU_NCTX)] = nctx;
		b->g[0].row[gpu_path_slot(GPU_VENUS)] = venus;
		b->g[0].row[gpu_path_slot(GPU_GFXVM)] = gfxvm;
	}
}

static void
test_tree(void)
{
	static const struct gpu_row	on = { .state = GPU_ALLOWED,
					    .gpu = "test", .why = "test" };
	static const struct gpu_row	off = { .state = GPU_UNMEASURED,
					    .gpu = "test", .why = "test" };
	struct dev_box			b;
	struct gpu_fn			fn;
	struct gpu_vm			vm = { NULL, 0, 0 };
	struct gpu_pick			p;
	const struct gpu_row		*r;

	fprintf(stderr, "--- the tree ---\n");
	/* The code's table: Tiger, Rocket and Meteor Lake's gfx VM rows. */
	box_of(&b, &fn, 0x9a49, NULL, NULL, NULL);
	r = b.g[0].row[gpu_path_slot(GPU_GFXVM)];
	tally_check(r != NULL && r->state == GPU_ALLOWED &&
	    gpu_gfxvm_allowed(&b),
	    "tree: Tiger Lake's gfx VM row is allowed: the gfx VM starts");
	box_of(&b, &fn, 0x7d55, NULL, NULL, NULL);
	r = b.g[0].row[gpu_path_slot(GPU_GFXVM)];
	tally_check(r != NULL && r->state == GPU_ALLOWED &&
	    gpu_gfxvm_allowed(&b),
	    "tree: Meteor Lake's gfx VM row is allowed: the gfx VM starts");
	box_of(&b, &fn, 0x4c8a, NULL, NULL, NULL);
	r = b.g[0].row[gpu_path_slot(GPU_GFXVM)];
	tally_check(r != NULL && r->state == GPU_ALLOWED &&
	    strcmp(gpu_path_words((size_t)gpu_path_slot(GPU_GFXVM)),
	    "gfx VM (Venus)") == 0 && gpu_gfxvm_allowed(&b),
	    "tree: Rocket Lake's gfx VM row is allowed: the gfx VM starts");
	vm.gfxvm = 1;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_GFXVM && p.fell == 0,
	    "tree: Rocket Lake, a slot: the gfx VM");

	/*
	 * A row of none, by a row of the test's: none, no fall said, even
	 * with a Venus row allowed: dom0 serves no Venus.
	 */
	box_of(&b, &fn, 0x4c8a, &on, &on, &off);
	tally_check(!gpu_gfxvm_allowed(&b), "tree: a row of none: no gfx VM "
	    "starts");
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && p.fell == 0,
	    "tree: a row of none gives nothing: none, no Venus in dom0");

	/* Its row allowed, by a row of the test's. */
	box_of(&b, &fn, 0x4c8a, &on, &on, &on);
	tally_check(gpu_gfxvm_allowed(&b), "tree: an allowed row: the gfx VM "
	    "starts");
	vm.nctx = 1;
	vm.gfxvm = 1;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NCTX,
	    "tree: native context first, the gfx VM "
	    "no matter");
	vm.nctx = 0;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_GFXVM && p.row == &on && p.fell == 0,
	    "tree: no native context, a slot: the gfx VM");
	vm.gfxvm = 0;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && p.fell == GPU_FELL_GFXVM,
	    "tree: no slot (a fifth client, a gfx VM not ready): none, the "
	    "fall said");
	box_of(&b, &fn, 0x4c8a, &on, &off, &on);
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && p.fell == GPU_FELL_GFXVM,
	    "tree: no slot, no Venus: none, the fall said");
	box_of(&b, &fn, 0x4c8a, &on, &on, &off);
	vm.gfxvm = 1;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && p.fell == 0,
	    "tree: the gfx VM's row off: none, no Venus in dom0");
	b.box = GPU_BOX_NOT_PID1;
	box_of(&b, &fn, 0x4c8a, &on, &on, &on);
	b.box = GPU_BOX_NOT_PID1;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && !gpu_gfxvm_allowed(&b),
	    "tree: a box not read: nothing, no gfx VM");
	b.box = GPU_BOX_READ;
	b.disp = -1;
	tally_check(!gpu_gfxvm_allowed(&b), "tree: no display GPU: no gfx VM");
	/* A held GPU named for a VM: whole, never through the gfx VM. */
	b.disp = 0;
	vm.gpu = "0000:01:00.0";
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_GFXVM && p.fell == GPU_FELL_ABSENT,
	    "tree: a named GPU not there: its fall kept, the display's path");
	/* byol's: native context on the display GPU, no gfx VM, none whole. */
	box_of(&b, &fn, 0x4c8a, &on, &on, &on);
	b.box = GPU_BOX_SHARED;
	vm.gpu = NULL;
	vm.gfxvm = 0;
	vm.nctx = 1;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NCTX && !gpu_gfxvm_allowed(&b),
	    "tree: byol's shared box: native context, no gfx VM");
	/* No native context (a kernel of its own): none, and no fall said. */
	vm.nctx = 0;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && p.fell == 0,
	    "tree: byol's shared box, no native context: none, no gfx VM "
	    "fall said");
	/* A slot asked for there all the same: still no gfx VM path. */
	vm.gfxvm = 1;
	gpu_tree(&b, &vm, NULL, &p);
	tally_check(p.path == GPU_NONE && p.fell == 0 && p.row == NULL,
	    "tree: byol's shared box, a gfx VM slot asked: none, no fall");
}

static void
test_config(void)
{
	struct session_config	cfg, gcfg;
	struct mon_gfx_gpu	gpu = { "/bin/true", "/dev/dri/renderD128",
				    128, "/sys" };
	char			err[256], buf[SESSION_ARGBUF_MAX];
	char			*av[SESSION_ARGV_MAX], all[1024];
	int			y[GFXVM_SLOTS][3], keep[SESSION_KEEP_MAX];
	int			i, k, n;
	uint64_t		m;

	fprintf(stderr, "--- the configs ---\n");
	for (i = 0; i < GFXVM_SLOTS; i++)
		for (k = 0; k < 3; k++)
			y[i][k] = 10 + 3 * i + k;
	tally_check(mon_gfxvm_config(&cfg, "/bin/true", 7, y, err,
	    sizeof(err)) == 0 && strcmp(cfg.name, GFXVM_NAME) == 0 &&
	    cfg.session_uid == GFXVM_VMM_UID && cfg.run_uid == GFXVM_VMM_UID &&
	    cfg.kind == SESSION_KIND_VM && cfg.vm_ram == GFXVM_RAM &&
	    cfg.vm_vcpus == GFXVM_VCPUS && cfg.cg_mem_max == GFXVM_RAM +
	    GFXVM_VMM_MEM && cfg.cg_cpu_max == GFXVM_CPU_MAX && cfg.gfxvm &&
	    cfg.gfxvm_ctl == 7 && cfg.net == SESSION_NET_NONE &&
	    strcmp(session_cfg_cgroup_root(&cfg),
	    SESSION_CGROUP_GFXVM_ROOT) == 0, "config: the gfx VM's VMM: its "
	    "name, uid, RAM, vCPUs, limits and the role's cgroup");
	tally_check(session_bus_argv(&cfg, av, buf, sizeof(buf)) == 0,
	    "config: its argv");
	all[0] = '\0';
	for (i = 0; av[i] != NULL; i++) {
		(void)strlcat(all, " ", sizeof(all));
		(void)strlcat(all, av[i], sizeof(all));
	}
	tally_check(strstr(all, " -W 7") != NULL &&
	    strstr(all, " -Y 1:10:11:12 -Y 2:13:14:15 -Y 3:16:17:18 "
	    "-Y 4:19:20:21") != NULL && strstr(all, " -u ") == NULL &&
	    strstr(all, " -G ") == NULL && strstr(all, " -f ") == NULL &&
	    strstr(all, " -m 3221225472") != NULL &&
	    strstr(all, " -c 4") != NULL, "config: -W and the four -Y, its "
	    "RAM and vCPUs; no user, no GPU device, no bus");
	n = session_bus_fds(&cfg, keep);
	tally_check(n == 1 + 3 * GFXVM_SLOTS && keep[0] == 7 &&
	    keep[n - 1] == 21,
	    "config: it keeps -W and the twelve -Y descriptors");
	tally_check(mon_gfxvm_config(&cfg, "/bin/true", 7, NULL, err,
	    sizeof(err)) == 0, "config: no slots' devices, as a test's");
	y[1][0] = 0;
	tally_check(mon_gfxvm_config(&cfg, "/bin/true", 7, y, err,
	    sizeof(err)) == -1, "config: a slot's device without its socket: "
	    "refused");
	y[1][0] = 13;
	y[2][1] = 2;
	tally_check(mon_gfxvm_config(&cfg, "/bin/true", 7, y, err,
	    sizeof(err)) == -1, "config: a slot's descriptor on stdio: "
	    "refused");
	y[2][1] = 17;
	for (k = 0; k < 3; k++)
		y[3][k] = 0;
	tally_check(mon_gfxvm_config(&cfg, "/bin/true", 7, y, err,
	    sizeof(err)) == -1, "config: three slots' devices of four: "
	    "refused");
	tally_check(mon_gfxvm_config(&cfg, "/bin/true", 2, NULL, err,
	    sizeof(err)) == -1, "config: -W on stdio: refused");
	(void)mon_gfxvm_config(&cfg, "/bin/true", 7, NULL, err, sizeof(err));
	cfg.vm_gpu = "venus";
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: the gfx VM's VMM with a GPU device: refused");
	(void)mon_gfxvm_config(&cfg, "/bin/true", 7, NULL, err, sizeof(err));
	cfg.gfxvm = 0;
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: its name, uid and -W without the role: refused");

	/* Each slot's vmm-gfx in dom0. */
	for (i = 1, k = 1; i <= GFXVM_SLOTS; i++) {
		if (mon_gfxvm_slot_config(&gcfg, i, &gpu, 5, 6, err,
		    sizeof(err)) != 0 ||
		    strcmp(gcfg.name, mon_gfxvm_slot_name(i)) != 0 ||
		    gcfg.session_uid != GFXVM_GFX_UID(i) ||
		    gcfg.kind != SESSION_KIND_GFX ||
		    strcmp(gcfg.vm_gpu, "nctx") != 0 ||
		    gcfg.cg_mem_max != GFXVM_SLOT_IDLE ||
		    gcfg.cg_pids_max != GFX_PIDS_MAX ||
		    strcmp(session_cfg_cgroup_root(&gcfg),
		    SESSION_CGROUP_GFXVM_ROOT) != 0)
			k = 0;
	}
	tally_check(k && GFXVM_GFX_UID(1) == GFXVM_GFX_UID_BASE &&
	    GFXVM_GFX_UID(GFXVM_SLOTS) < SESSION_GFX_UID_BASE &&
	    strcmp(mon_gfxvm_slot_name(4), "gfxvm-slot4") == 0 &&
	    session_name_valid(mon_gfxvm_slot_name(1)),
	    "config: each slot's vmm-gfx: its name, its own uid, native "
	    "context, GFXVM_SLOT_IDLE, the role's cgroup, a name vmm-gfx's -n "
	    "takes");
	(void)mon_gfxvm_slot_config(&gcfg, 2, &gpu, 5, 6, err, sizeof(err));
	tally_check(session_bus_argv(&gcfg, av, buf, sizeof(buf)) == 0,
	    "config: a slot's vmm-gfx's argv");
	all[0] = '\0';
	for (i = 0; av[i] != NULL; i++) {
		(void)strlcat(all, " ", sizeof(all));
		(void)strlcat(all, av[i], sizeof(all));
	}
	tally_check(strcmp(all,
	    " /bin/true -G nctx -R 5 -F 6 -S -n gfxvm-slot2") ==
	    0, "config: -G nctx, its socket and frame channel, -S");
	tally_check(mon_gfxvm_slot_config(&gcfg, 0, &gpu, 5, 6, err,
	    sizeof(err)) == -1 && mon_gfxvm_slot_config(&gcfg,
	    GFXVM_SLOTS + 1, &gpu, 5, 6, err, sizeof(err)) == -1 &&
	    mon_gfxvm_slot_name(0) == NULL, "config: no slot 0 or 5");
	(void)mon_gfxvm_slot_config(&gcfg, 2, &gpu, 5, 6, err, sizeof(err));
	gcfg.session_uid = gcfg.run_uid = gcfg.run_gid = GFXVM_GFX_UID(3);
	tally_check(session_config_validate(&gcfg, err, sizeof(err)) == -1,
	    "config: a slot's vmm-gfx with another slot's uid: refused");
	(void)mon_gfxvm_slot_config(&gcfg, 2, &gpu, 5, 6, err, sizeof(err));
	gcfg.vm_gpu = "venus";
	tally_check(session_config_validate(&gcfg, err, sizeof(err)) == -1,
	    "config: a slot's vmm-gfx on Venus: refused");
	(void)mon_gfxvm_slot_config(&gcfg, 2, &gpu, 5, 6, err, sizeof(err));
	gcfg.gfxvm = 0;
	tally_check(session_config_validate(&gcfg, err, sizeof(err)) == -1,
	    "config: a slot's name and uid without the role: refused");

	/* The bounds. */
	tally_check(mon_gfx_mem(3ULL << 30, &m) == 0 && m == (3ULL << 30) +
	    VGPU_HV_SIZE && mon_gfx_mem(0, &m) == 0 &&
	    m == SESSION_VM_RAM_DEFAULT + VGPU_HV_SIZE &&
	    mon_gfx_mem(UINT64_MAX, &m) == -1,
	    "bounds: a slot's memory.max its client's RAM and the region; "
	    "an overflow refused");
	tally_check(mon_gfxvm_parent_max() == GFXVM_RAM + GFXVM_VMM_MEM +
	    GFXVM_SLOTS * (VCON_MMIO_BASE + 2 * VGPU_HV_SIZE),
	    "bounds: the role's parent: its RAM, four slots at their most, "
	    "and the maps kept past a run");
}

/*
 * A gfx VM started: its VMM and each slot's vmm-gfx a waiter, forked
 * before the control socket, so none holds the VMM's end.
 */
static void
book_start(struct mon_gfxvm *v, int *peer, uint64_t now)
{
	pid_t	vmm;
	int	sv[2], i;

	for (i = 0; i < GFXVM_SLOTS; i++) {
		mon_gfx_init(&v->s[i].gfx);
		v->s[i].gfx.pid = waiter();
		v->s[i].gfx.cg = 1;
	}
	vmm = waiter();
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		perror("socketpair");
		exit(1);
	}
	mon_gfxvm_started(v, vmm, sv[0], now);
	*peer = sv[1];
}

/* Each slot's vmm-gfx and the VMM killed and reaped, fed to the book. */
static void
book_end(struct mon_gfxvm *v, int peer, uint64_t now)
{
	pid_t	pid;
	int	i;

	mon_gfxvm_kill(v);
	for (i = 0; i < GFXVM_SLOTS; i++)
		if ((pid = v->s[i].gfx.pid) > 0) {
			(void)reap(pid);
			(void)mon_gfxvm_slot_reaped(v, pid, now);
		}
	pid = v->pid;
	(void)reap(pid);
	(void)mon_gfxvm_reaped(v, pid, now);
	(void)close(peer);
}

static void
test_book(void)
{
	struct mon_gfxvm	v;
	struct vgt_ctl		rec;
	int			peer, sv[2], i, n, ok, fill;
	pid_t			pid;
	uint64_t		t = 1000000;

	fprintf(stderr, "--- the book ---\n");
	mon_gfxvm_init(&v);
	tally_check(mon_gfxvm_due_ms(&v, 0, t) == MON_GFXVM_NOT_DUE &&
	    mon_gfxvm_due_ms(&v, 1, t) == 0 && !mon_gfxvm_ready(&v) &&
	    mon_gfxvm_free(&v) == 0 && mon_gfxvm_slot_of(&v, 0) == 0,
	    "book: due at the monitor's start when allowed, none when not, "
	    "no client yet");
	book_start(&v, &peer, t);
	tally_check(mon_gfxvm_ready(&v) && mon_gfxvm_due_ms(&v, 1, t) ==
	    MON_GFXVM_NOT_DUE && mon_gfxvm_free(&v) == 1,
	    "book: started, ready, slot 1 free");

	/* Four clients, each its ADD, its port's descriptor with it. */
	ok = 1;
	for (i = 0; i < GFXVM_SLOTS; i++) {
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
		    sv) != 0 || mon_gfxvm_add(&v, mon_gfxvm_free(&v), 10 + i,
		    sv[0], i == 1 ? sv[1] : -1, i == 0 ? 0 : 1ULL << 30, 800) !=
		    0 ||
		    ctl_read(peer, &rec, &n) != 0 || rec.op != VGT_CTL_ADD ||
		    rec.slot != (uint32_t)i + 1 || rec.cpu != 800 ||
		    rec.ram != (i == 0 ? SESSION_VM_RAM_DEFAULT : 1ULL << 30) ||
		    n != (i == 1 ? 2 : 1) || mon_gfxvm_slot_of(&v, 10 + i) !=
		    i + 1)
			ok = 0;
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
	tally_check(ok,
	    "book: four ADDs, each its slot, RAM, cpu.max, its port and "
	    "a frame channel end when it has one");
	tally_check(mon_gfxvm_free(&v) == 0, "book: a fifth client: no slot");
	tally_check(mon_gfxvm_add(&v, 2, 99, 0, -1, 0, 0) == -1 &&
	    errno == EINVAL &&
	    mon_gfxvm_add(&v, 0, 99, 0, -1, 0, 0) == -1 &&
	    mon_gfxvm_add(&v, GFXVM_SLOTS + 1, 99, 0, -1, 0, 0) == -1,
	    "book: an ADD into a slot in use or out of range: refused");

	/* A client's end: its DEL owed, the slot held until it is taken. */
	tally_check(mon_gfxvm_release(&v, 11) == 2 && mon_gfxvm_free(&v) == 0 &&
	    mon_gfxvm_slot_of(&v, 11) == 0 &&
	    mon_gfxvm_release(&v, 77) == 0, "book: a client reaped: its DEL "
	    "owed, its slot not yet free");
	tally_check(mon_gfxvm_dels(&v) == 0 && ctl_read(peer, &rec, &n) == 0 &&
	    rec.op == VGT_CTL_DEL && rec.slot == 2 && n == 0 &&
	    mon_gfxvm_free(&v) == 2 && mon_gfxvm_slot_of(&v, 11) == 0,
	    "book: the DEL taken: slot 2 free");
	/* A DEL with no room waits; one that fails ends the gfx VM. */
	fill = 4096;
	(void)setsockopt(v.ctl, SOL_SOCKET, SO_SNDBUF, &fill, sizeof(fill));
	memset(&rec, 0, sizeof(rec));
	rec.op = VGT_CTL_DEL;
	while (vgt_ctl_send(v.ctl, &rec, -1, -1) == 0)
		;
	tally_check(mon_gfxvm_release(&v, 12) == 3 && mon_gfxvm_dels(&v) == 0 &&
	    v.s[2].del && mon_gfxvm_free(&v) == 2,
	    "book: a DEL with no room owed still, its slot held");
	while (ctl_read(peer, &rec, &n) == 0)
		;
	tally_check(mon_gfxvm_dels(&v) == 0 && !v.s[2].del &&
	    mon_gfxvm_free(&v) == 2 && v.s[2].client == -1,
	    "book: room again: the DEL sent, slot 3 free");
	(void)mon_gfxvm_add(&v, 3, 12, -1, -1, 0, 0);
	(void)mon_gfxvm_release(&v, 12);
	(void)close(peer);
	tally_check(mon_gfxvm_dels(&v) == -1, "book: a DEL to a VMM gone: the "
	    "gfx VM is to end");
	(void)socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv);
	peer = sv[1];
	(void)close(v.ctl);
	v.ctl = sv[0];
	(void)mon_gfxvm_dels(&v);
	(void)ctl_read(peer, &rec, &n);

	/* A take: that slot out, its vmm-gfx killed, the others on. */
	pid = v.s[0].gfx.pid;
	mon_gfxvm_take(&v, 1);
	n = reap(pid);
	tally_check(WIFSIGNALED(n) && WTERMSIG(n) == SIGKILL && v.s[0].out &&
	    mon_gfxvm_slot_reaped(&v, pid, t) == 1 && v.s[0].out &&
	    !mon_gfxvm_end_due(&v) && mon_gfxvm_free(&v) == 2,
	    "book: a take: slot 1 out, its vmm-gfx killed, the others on");
	mon_gfxvm_take(&v, 0);
	mon_gfxvm_take(&v, GFXVM_SLOTS + 1);
	/* A slot's vmm-gfx that ends on its own: that slot out too. */
	pid = v.s[3].gfx.pid;
	(void)kill(pid, SIGTERM);
	(void)reap(pid);
	tally_check(mon_gfxvm_slot_reaped(&v, pid, t) == 4 && v.s[3].out &&
	    mon_gfxvm_slot_reaped(&v, 12345, t) == 0,
	    "book: a slot's vmm-gfx that ended: its slot out");
	/* Its clients gone and a slot out: the end. */
	for (i = 0; i < GFXVM_SLOTS; i++)
		(void)mon_gfxvm_release(&v, v.s[i].client);
	(void)mon_gfxvm_dels(&v);
	while (ctl_read(peer, &rec, &n) == 0)
		;
	tally_check(mon_gfxvm_end_due(&v),
	    "book: a slot out and no client: the "
	    "gfx VM is to end");
	book_end(&v, peer, t + GFXVM_STABLE_MS);
	tally_check(v.pid == -1 && v.ctl == -1 && !mon_gfxvm_ready(&v) &&
	    mon_gfxvm_due_ms(&v, 1, t + GFXVM_STABLE_MS) == GFXVM_RETRY_MS &&
	    v.rs.fails == 1, "book: an end after a take, though it lived a "
	    "minute: the wait, not reset");

	/* Every slot out, its clients live: the end too. */
	book_start(&v, &peer, t);
	for (i = 0; i < GFXVM_SLOTS; i++) {
		(void)mon_gfxvm_add(&v, i + 1, 20 + i, -1, -1, 0, 0);
		(void)ctl_read(peer, &rec, &n);
	}
	for (i = 1; i <= GFXVM_SLOTS; i++) {
		tally_check(i == 1 || !mon_gfxvm_end_due(&v),
		    "book: slots out, "
		    "one left: on");
		pid = v.s[i - 1].gfx.pid;
		mon_gfxvm_take(&v, i);
		(void)reap(pid);
		(void)mon_gfxvm_slot_reaped(&v, pid, t);
	}
	tally_check(mon_gfxvm_end_due(&v),
	    "book: every slot out: the gfx VM is "
	    "to end");
	/* Its end: every client's slot gone with it, no DEL owed. */
	(void)mon_gfxvm_release(&v, 21);
	book_end(&v, peer, t + 10);
	tally_check(mon_gfxvm_slot_of(&v, 20) == 0 && !v.s[1].del &&
	    mon_gfxvm_release(&v, 22) == 0 && mon_gfxvm_dels(&v) == 0,
	    "book: its end: every slot empty, no DEL owed");
	tally_check(mon_gfxvm_due_ms(&v, 1, t + 10) == 2 * GFXVM_RETRY_MS,
	    "book: the wait doubling");

	/*
	 * The gfx VM's own end: its slots' devices end, each slot's vmm-gfx
	 * killed for it and reaped while the VMM is not yet: no take.
	 */
	book_start(&v, &peer, t);
	for (i = 0; i < GFXVM_SLOTS; i++) {
		pid = v.s[i].gfx.pid;
		mon_gfx_end_event(&v.s[i].gfx);
		(void)reap(pid);
		(void)mon_gfxvm_slot_reaped(&v, pid, t);
	}
	tally_check(!v.took && mon_gfxvm_ready(&v), "book: slots' vmm-gfx "
	    "killed at their devices' end, the VMM still to reap: no take");
	book_end(&v, peer, t + GFXVM_STABLE_MS);
	tally_check(v.rs.fails == 1,
	    "book: a crash after a minute: the wait reset");

	/* A run of a minute with no slot out resets the wait. */
	book_start(&v, &peer, t);
	book_end(&v, peer, t + GFXVM_STABLE_MS);
	tally_check(v.rs.fails == 1 && mon_gfxvm_due_ms(&v, 1,
	    t + GFXVM_STABLE_MS) ==
	    GFXVM_RETRY_MS, "book: a minute's run, no slot out: the wait "
	    "reset");
	/* Ends in a row: the wait doubles to its longest, said once. */
	for (i = 0; i < 8; i++) {
		book_start(&v, &peer, t);
		book_end(&v, peer, t + 1);
	}
	tally_check(v.rs.next_ms == t + 1 + GFXVM_BACKOFF_MS &&
	    mon_gfxvm_capped(&v) &&
	    !mon_gfxvm_capped(&v), "book: the wait capped at 64 s, said once");
	mon_gfxvm_start_failed(&v, t);
	tally_check(v.rs.next_ms == t + GFXVM_BACKOFF_MS,
	    "book: a failed start "
	    "waits as an end does");
	/* A release with no gfx VM: the slot free at once. */
	v.s[0].client = 5;
	tally_check(mon_gfxvm_release(&v, 5) == 1 && v.s[0].client == -1 &&
	    !v.s[0].del, "book: a client with no gfx VM: its slot free at "
	    "once");
	tally_check(mon_gfxvm_reaped(&v, 0, t) == 0 && mon_gfxvm_reaped(&v,
	    4242,
	    t) == 0, "book: another pid is not the gfx VM's");
	/* A slot's vmm-gfx still to reap: no start yet. */
	mon_gfx_init(&v.s[2].gfx);
	v.s[2].gfx.pid = waiter();
	tally_check(mon_gfxvm_due_ms(&v, 1, t + GFXVM_BACKOFF_MS) ==
	    MON_GFXVM_NOT_DUE, "book: the last run's slots reaped before "
	    "the next start");
	pid = v.s[2].gfx.pid;
	mon_gfxvm_kill(&v);
	(void)reap(pid);
	(void)mon_gfxvm_slot_reaped(&v, pid, t);
	tally_check(mon_gfxvm_due_ms(&v, 1, t + GFXVM_BACKOFF_MS) == 0,
	    "book: then due");
}

static void
test_port(void)
{
	socklen_t	len;
	int		sv[2] = { -1, -1 }, sz = 0;

	fprintf(stderr, "--- the port ---\n");
	if (geteuid() != 0) {
		tally_check(mon_gfxvm_port(sv) == -1 && errno == EPERM &&
		    sv[0] == -1 && sv[1] == -1, "port: no forced send buffer "
		    "without the monitor's root: refused, nothing open");
		return;
	}
	len = sizeof(sz);
	tally_check(mon_gfxvm_port(sv) == 0 && getsockopt(sv[0], SOL_SOCKET,
	    SO_SNDBUF, &sz, &len) == 0 && sz >= (int)GFXVM_PORT_SNDBUF &&
	    net_sock_rights(sv[0]) == 0 && net_sock_rights(sv[1]) == 1,
	    "port: the gfx VM's end its send buffer, taking none; the "
	    "client's end taking one");
	(void)close(sv[0]);
	(void)close(sv[1]);
}

int
main(void)
{
	tally_plan(69);
	fprintf(stderr, "=== mon_gfxvm ===\n");
	(void)signal(SIGPIPE, SIG_IGN);
	test_tree();
	test_config();
	test_book();
	test_port();
	return (tally_done());
}
