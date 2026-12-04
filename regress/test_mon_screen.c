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
 * test_mon_screen -- the monitor's book for the screen VM
 * (lib/libsession/mon_screen.c), with no monitor.  Its vmm-gfx's launch is
 * mon_gfx.c's, tested in test_mon_gfx.
 *
 *   the configs: the VMM's -- its name, uid, signed image, RAM, vCPUs,
 *     memory.max, -G nctx, a bus, no user, no network, share or disk --
 *     and its vmm-gfx's -- SCREEN_GFX_UID, its name, -F and -I --; the
 *     role's rules refuse what is not its own, and its names, uids and
 *     an import channel without it
 *   the book: due only when on, after the last vmm-gfx's reap; the
 *     restart's wait doubling, capped and said once, reset after a run
 *     of SCREEN_STABLE_MS, not after a take; its vmm-gfx's end ends it
 *   the named: a session's sources in the last SCENE at three ends in a
 *     row, named once; an end without them starts it over
 *   why it cannot start: a test's init, quiet; no display GPU on i915 with a
 *     render node, the gate, the trip, each its band, the GPU first
 *   the ends: its bus, frame channel and import channel to the
 *     compositor, three SCREEN records of the start's gen in order, each
 *     with its descriptor, all closed here; a channel gone, -1 and all
 *     closed still; each start a new gen
 */

#define _GNU_SOURCE

#include "lib/libsession/mon_screen.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"
#include "tally.h"

#include <sys/wait.h>

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* argv as one string, each word after a space. */
static void
joined(char *const *av, char *all, size_t len)
{
	int	i;

	all[0] = '\0';
	for (i = 0; av[i] != NULL; i++) {
		(void)strlcat(all, " ", len);
		(void)strlcat(all, av[i], len);
	}
}

static void
test_config(void)
{
	struct session_config	cfg, vm, gcfg;
	struct mon_gfx_gpu	gpu = { "/bin/true", "/dev/dri/renderD128",
				    128, "/sys" };
	char			err[256], buf[SESSION_ARGBUF_MAX];
	char			*av[SESSION_ARGV_MAX], all[1024];
	int			keep[SESSION_KEEP_MAX], n;

	fprintf(stderr, "--- the configs ---\n");
	tally_check(mon_screen_config(&cfg, "/bin/true", err,
	    sizeof(err)) == 0 &&
	    strcmp(cfg.name, SCREEN_NAME) == 0 && cfg.screen &&
	    cfg.session_uid == SCREEN_UID && cfg.run_uid == SCREEN_UID &&
	    cfg.run_gid == SCREEN_UID && cfg.kind == SESSION_KIND_VM &&
	    cfg.vm_ram == SCREEN_VM_RAM && cfg.vm_vcpus == SCREEN_VM_VCPUS &&
	    cfg.cg_mem_max == SCREEN_VM_RAM + SCREEN_VMM_MEM &&
	    strcmp(cfg.vm_gpu, "nctx") == 0 && cfg.net == SESSION_NET_NONE &&
	    cfg.kernel_path == NULL && cfg.disk_path == NULL &&
	    cfg.image == NULL && !cfg.share &&
	    strcmp(session_cfg_cgroup_root(&cfg), SESSION_CGROUP_ROOT) == 0,
	    "config: the VMM: its name, uid, RAM, vCPUs, memory.max, native "
	    "context, no network, disk or share");
	cfg.gfx_fd = 5;
	cfg.gfx_end = 6;
	cfg.bus_fd = 4;
	tally_check(session_bus_argv(&cfg, av, buf, sizeof(buf)) == 0,
	    "config: its argv");
	joined(av, all, sizeof(all));
	tally_check(strstr(all, " -f 4") != NULL &&
	    strstr(all, " -G nctx -R 5 -E 6") != NULL &&
	    strstr(all, " -m 536870912") != NULL &&
	    strstr(all, " -c 2") != NULL && strstr(all, " -u ") == NULL &&
	    strstr(all, " -n ") == NULL && strstr(all, " -T ") == NULL &&
	    strstr(all, " -W ") == NULL, "config: its bus, -G nctx with its "
	    "socket and end pipe, its RAM and vCPUs; no user, no network, no "
	    "gfx VM");
	n = session_bus_fds(&cfg, keep);
	tally_check(n == 3 && keep[0] == 4 && keep[1] == 5 && keep[2] == 6,
	    "config: it keeps its bus, -R and -E, no more");
	cfg.gfx_import = 9;
	tally_check(session_bus_fds(&cfg, keep) == 3,
	    "config: the compositor's import end, kept in its config after "
	    "the launch, is never the VMM's");

	(void)mon_screen_config(&cfg, "/bin/true", err, sizeof(err));
	cfg.vm_gpu = "venus";
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: the screen on Venus: refused");
	(void)mon_screen_config(&cfg, "/bin/true", err, sizeof(err));
	cfg.net = SESSION_NET_NAT;
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: the screen with a network: refused");
	(void)mon_screen_config(&cfg, "/bin/true", err, sizeof(err));
	cfg.disk_path = "/x.img";
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: the screen with a disk: refused");
	(void)mon_screen_config(&cfg, "/bin/true", err, sizeof(err));
	cfg.screen = 0;
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: its name and uid without the role: refused");
	(void)mon_screen_config(&cfg, "/bin/true", err, sizeof(err));
	cfg.session_uid = cfg.run_uid = cfg.run_gid = SCREEN_GFX_UID;
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: the VMM with its vmm-gfx's uid: refused");
	(void)mon_screen_config(&cfg, "/bin/true", err, sizeof(err));
	cfg.gfxvm = 1;
	tally_check(session_config_validate(&cfg, err, sizeof(err)) == -1,
	    "config: the screen and the gfx VM's role at once: refused");

	/* Its vmm-gfx, in dom0. */
	(void)mon_screen_config(&vm, "/bin/true", err, sizeof(err));
	vm.gfx_import = 9;
	tally_check(mon_gfx_config(&gcfg, &vm, 0, &gpu, 5, 6, err,
	    sizeof(err)) == 0 && strcmp(gcfg.name, SCREEN_GFX_NAME) == 0 &&
	    gcfg.screen && gcfg.session_uid == SCREEN_GFX_UID &&
	    gcfg.run_uid == SCREEN_GFX_UID && gcfg.kind == SESSION_KIND_GFX &&
	    strcmp(gcfg.vm_gpu, "nctx") == 0 && gcfg.gfx_import == 9 &&
	    gcfg.cg_pids_max == GFX_PIDS_MAX &&
	    strcmp(session_cfg_cgroup_root(&gcfg),
	    SESSION_CGROUP_GFX_ROOT) == 0 &&
	    session_name_valid(SCREEN_GFX_NAME),
	    "config: its vmm-gfx: its name and uid, native context, its "
	    "import channel's end, the vmm-gfx cgroups, a name -n takes");
	tally_check(session_bus_argv(&gcfg, av, buf, sizeof(buf)) == 0,
	    "config: its vmm-gfx's argv");
	joined(av, all, sizeof(all));
	tally_check(strcmp(all,
	    " /bin/true -G nctx -R 5 -F 6 -I 9 -n screen-gfx") ==
	    0, "config: -G nctx, its socket, frame channel and import "
	    "channel");
	n = session_bus_fds(&gcfg, keep);
	tally_check(n == 3 && keep[0] == 5 && keep[1] == 6 && keep[2] == 9,
	    "config: its vmm-gfx keeps -R, -F and -I");
	tally_check(mon_gfx_config(&gcfg, &vm, 0, &gpu, 5, 0, err,
	    sizeof(err)) == -1, "config: its vmm-gfx with no frame channel: "
	    "refused");
	vm.gfx_import = 2;
	tally_check(mon_gfx_config(&gcfg, &vm, 0, &gpu, 5, 6, err,
	    sizeof(err)) == -1, "config: -I on stdio: refused");
	vm.gfx_import = 6;
	tally_check(mon_gfx_config(&gcfg, &vm, 0, &gpu, 5, 6, err,
	    sizeof(err)) == -1, "config: -I the frame channel's: refused");
	vm.gfx_import = 0;
	tally_check(mon_gfx_config(&gcfg, &vm, 0, &gpu, 5, 6, err,
	    sizeof(err)) == -1, "config: its vmm-gfx with no import channel: "
	    "refused");
	vm.gfx_import = 9;
	vm.vm_gpu = "venus";
	tally_check(mon_gfx_config(&gcfg, &vm, 0, &gpu, 5, 6, err,
	    sizeof(err)) == -1, "config: its vmm-gfx on Venus: refused");

	/* A VM's vmm-gfx: no -I, no screen's name or uid. */
	memset(&vm, 0, sizeof(vm));
	vm.name = "w1";
	vm.kind = SESSION_KIND_VM;
	vm.vm_gpu = "nctx";
	tally_check(mon_gfx_config(&gcfg, &vm, 3, &gpu, 5, 6, err,
	    sizeof(err)) == 0 && gcfg.gfx_import == 0 && !gcfg.screen,
	    "config: a VM's vmm-gfx has no import channel");
	gcfg.gfx_import = 9;
	tally_check(session_config_validate(&gcfg, err, sizeof(err)) == -1,
	    "config: a VM's vmm-gfx with -I: refused");
	(void)mon_gfx_config(&gcfg, &vm, 3, &gpu, 5, 6, err, sizeof(err));
	gcfg.name = SCREEN_GFX_NAME;
	tally_check(session_config_validate(&gcfg, err, sizeof(err)) == -1,
	    "config: a VM's vmm-gfx named the screen's: refused");
	(void)mon_gfx_config(&gcfg, &vm, 3, &gpu, 5, 6, err, sizeof(err));
	gcfg.session_uid = gcfg.run_uid = gcfg.run_gid = SCREEN_GFX_UID;
	tally_check(session_config_validate(&gcfg, err, sizeof(err)) == -1,
	    "config: a VM's vmm-gfx with the screen's uid: refused");
	tally_check(SCREEN_UID < SESSION_UID_FLOOR &&
	    SCREEN_GFX_UID != SCREEN_UID &&
	    SCREEN_UID != GFXVM_VMM_UID &&
	    SCREEN_UID != NET_TRUNK_UID,
	    "config: the screen's uids below the floor, each its own");
}

static void
test_book(void)
{
	struct mon_screen	s;
	uint64_t		now = 1000000, w;
	pid_t			gfx;
	int			i;

	fprintf(stderr, "--- the book ---\n");
	mon_screen_init(&s);
	tally_check(mon_screen_due_ms(&s, 0, now) == MON_SCREEN_NOT_DUE &&
	    mon_screen_due_ms(&s, 1, now) == 0 && !mon_screen_running(&s),
	    "book: due at once when on, never when off");
	mon_screen_started(&s, 4242, now);
	tally_check(mon_screen_running(&s) &&
	    mon_screen_due_ms(&s, 1, now) == MON_SCREEN_NOT_DUE,
	    "book: running, not due again");
	tally_check(mon_screen_reaped(&s, 4243, now) == 0 &&
	    mon_screen_running(&s),
	    "book: another pid is not its");
	tally_check(mon_screen_reaped(&s, 4242, now + 10) == 1 &&
	    !mon_screen_running(&s) &&
	    mon_screen_due_ms(&s, 1, now + 10) == SCREEN_RETRY_MS,
	    "book: an end waits SCREEN_RETRY_MS");
	for (i = 0, w = SCREEN_RETRY_MS; i < 8; i++) {
		now += 100000;
		mon_screen_started(&s, 4242, now);
		(void)mon_screen_reaped(&s, 4242, now + 10);
		w = w * 2 > SCREEN_BACKOFF_MS ? SCREEN_BACKOFF_MS : w * 2;
		if (mon_screen_due_ms(&s, 1, now + 10) != w)
			break;
	}
	tally_check(i == 8 && w == SCREEN_BACKOFF_MS,
	    "book: each end in a row doubles the wait, up to "
	    "SCREEN_BACKOFF_MS");
	tally_check(mon_screen_capped(&s) == 1 && mon_screen_capped(&s) == 0,
	    "book: the longest wait said once");
	now += 100000;
	mon_screen_started(&s, 4242, now);
	(void)mon_screen_reaped(&s, 4242, now + SCREEN_STABLE_MS);
	tally_check(mon_screen_due_ms(&s, 1, now + SCREEN_STABLE_MS) ==
	    SCREEN_RETRY_MS && mon_screen_capped(&s) == 0,
	    "book: a run of SCREEN_STABLE_MS resets the wait");

	/* A take is an end that resets nothing. */
	mon_screen_init(&s);
	s.rs.fails = 3;
	if ((gfx = fork()) == -1)
		err(1, "fork");
	if (gfx == 0) {
		for (;;)
			(void)pause();
	}
	mon_screen_started(&s, gfx, now);
	mon_screen_take(&s);
	tally_check(s.killed && !mon_screen_running(&s) &&
	    waitpid(gfx, &i, 0) == gfx && WIFSIGNALED(i) &&
	    WTERMSIG(i) == SIGKILL, "book: a take kills its VMM");
	(void)mon_screen_reaped(&s, gfx, now + 2 * SCREEN_STABLE_MS);
	tally_check(mon_screen_due_ms(&s, 1, now + 2 * SCREEN_STABLE_MS) ==
	    8 * SCREEN_RETRY_MS, "book: a take's end after a long run "
	    "resets nothing; the wait doubles on");

	/* Its vmm-gfx's end is the screen's. */
	mon_screen_init(&s);
	if ((gfx = fork()) == -1)
		err(1, "fork");
	if (gfx == 0) {
		for (;;)
			(void)pause();
	}
	s.gfx.pid = gfx;
	mon_screen_started(&s, getpid() + 1000000, now);
	if ((s.pid = fork()) == -1)
		err(1, "fork");
	if (s.pid == 0) {
		for (;;)
			(void)pause();
	}
	(void)kill(gfx, SIGKILL);
	(void)waitpid(gfx, NULL, 0);
	tally_check(mon_screen_gfx_reaped(&s, gfx, now) == 1 && s.killed &&
	    waitpid(s.pid, &i, 0) == s.pid && WIFSIGNALED(i),
	    "book: its vmm-gfx's end kills its VMM");
	tally_check(mon_screen_gfx_reaped(&s, gfx + 1, now) == 0,
	    "book: another pid is not its vmm-gfx");
	tally_check(mon_screen_reaped(&s, s.pid, now) == 1 &&
	    mon_screen_due_ms(&s, 1, now) == SCREEN_RETRY_MS,
	    "book: then its VMM's reap, and the wait");
	s.gfx.gone = 0;
	s.gfx.pid = 77;
	tally_check(mon_screen_due_ms(&s, 1, now + SCREEN_BACKOFF_MS) ==
	    MON_SCREEN_NOT_DUE, "book: not due while the last vmm-gfx is "
	    "still to reap");
}

static void
test_named(void)
{
	struct mon_screen	s;
	struct mon_slots	a, ab, none, got;
	int			last = MONITOR_MAX_SESSIONS - 1;

	fprintf(stderr, "--- the named ---\n");
	memset(&a, 0, sizeof(a));
	memset(&none, 0, sizeof(none));
	mon_slots_set(&a, 3);
	ab = a;
	mon_slots_set(&ab, 7);
	mon_slots_set(&ab, last);
	mon_screen_init(&s);
	mon_screen_ended(&s, &ab, &got);
	tally_check(memcmp(&got, &none, sizeof(got)) == 0,
	    "named: one end with its sources up: no one yet");
	mon_screen_ended(&s, &ab, &got);
	tally_check(memcmp(&got, &none, sizeof(got)) == 0,
	    "named: two: no one yet");
	mon_screen_ended(&s, &ab, &got);
	tally_check(memcmp(&got, &ab, sizeof(got)) == 0,
	    "named: the third in a row names each, the last slot too");
	mon_screen_ended(&s, &a, &got);
	mon_screen_ended(&s, &a, &got);
	tally_check(memcmp(&got, &none, sizeof(got)) == 0,
	    "named: not again before three more");
	mon_screen_ended(&s, &a, &got);
	tally_check(memcmp(&got, &a, sizeof(got)) == 0,
	    "named: named again after three more");
	mon_screen_ended(&s, &ab, &got);
	mon_screen_ended(&s, &ab, &got);
	mon_screen_ended(&s, &none, &got);
	mon_screen_ended(&s, &ab, &got);
	tally_check(memcmp(&got, &none, sizeof(got)) == 0,
	    "named: an end without its sources starts its count over");
	mon_screen_ended(&s, &a, &got);
	mon_screen_forget(&s, 3);
	mon_screen_ended(&s, &a, &got);
	tally_check(memcmp(&got, &none, sizeof(got)) == 0,
	    "named: a session's end forgets its count");
	mon_screen_ended(&s, &none, &got);
	mon_screen_ended(&s, &ab, &got);
	mon_screen_ended(&s, &ab, &got);
	mon_screen_forget(&s, -1);
	mon_screen_forget(&s, MONITOR_MAX_SESSIONS);
	mon_screen_ended(&s, &ab, &got);
	tally_check(memcmp(&got, &ab, sizeof(got)) == 0,
	    "named: out of range forgets nothing");
}

/*
 * Why it cannot start: a test's init, quiet; no display GPU on
 * i915, or none with a render node; the gate, its reason said; the
 * trip, the trip's own band; else it can.  The GPU is asked first.
 */
static void
test_off(void)
{
	struct gpu_fn	fn[1];
	struct dev_box	box;
	struct gpu_row	row;
	char		why[256];

	fprintf(stderr, "--- why it cannot start ---\n");
	memset(fn, 0, sizeof(fn));
	memset(&box, 0, sizeof(box));
	memset(&row, 0, sizeof(row));
	(void)strlcpy(fn[0].drv, "i915", sizeof(fn[0].drv));
	row.paths = GPU_NCTX;
	row.state = GPU_ALLOWED;
	box.fn = fn;
	box.n = 1;
	box.disp = 0;
	box.ng = 1;
	box.g[0].fi = 0;
	box.g[0].row[gpu_path_slot(GPU_NCTX)] = &row;
	box.box = GPU_BOX_READ;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) == 0,
	    "off: i915 with its render node, the gate, no trip: it starts");
	box.box = GPU_BOX_NOT_PID1;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    MON_SCREEN_OFF_DEV && strstr(why, "test's init") != NULL,
	    "off: a test's init: no start, no band");
	box.box = GPU_BOX_SHARED;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    MON_SCREEN_OFF_DEV && strstr(why, "byol") != NULL,
	    "off: byol's shared GPUs: no start, no band");
	box.nohold = 1;
	box.box = GPU_BOX_NO_DISPLAY;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    MON_SCREEN_OFF_DEV && strstr(why, "byol") != NULL,
	    "off: byol, no display GPU: no start, no band");
	box.box = GPU_BOX_SCAN_FAILED;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    MON_SCREEN_OFF_DEV && strstr(why, "byol") != NULL,
	    "off: byol, the PCI devices unreadable: no start, no band");
	box.nohold = 0;
	box.box = GPU_BOX_NO_DISPLAY;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU, "off: no display GPU: its band");
	box.box = GPU_BOX_READ;
	box.disp = -1;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU, "off: none found as the display: its band");
	box.disp = 0;
	(void)strlcpy(fn[0].drv, "amdgpu", sizeof(fn[0].drv));
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU && strstr(why, "i915") != NULL,
	    "off: a display GPU on another driver: its band, i915 named");
	(void)strlcpy(fn[0].drv, "i915", sizeof(fn[0].drv));
	tally_check(mon_screen_off(&box, 0, 1, "", 0, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU, "off: i915 with no render node: its band");
	row.state = GPU_UNMEASURED;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU, "off: i915 whose row does not allow native "
	    "context (not generation 12): its band");
	box.g[0].row[gpu_path_slot(GPU_NCTX)] = NULL;
	tally_check(mon_screen_off(&box, 1, 1, "", 0, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU, "off: i915 with no native-context row: "
	    "its band");
	row.state = GPU_ALLOWED;
	box.g[0].row[gpu_path_slot(GPU_NCTX)] = &row;
	tally_check(mon_screen_off(&box, 0, 0, "x", 1, why, sizeof(why)) ==
	    ALERT_SCREEN_OFF_GPU, "off: the GPU named before the gate and "
	    "the trip");
	tally_check(mon_screen_off(&box, 1, 0, "i915's hang check is off", 1,
	    why,
	    sizeof(why)) == ALERT_SCREEN_OFF_GATE &&
	    strstr(why, "i915's hang check is off") != NULL,
	    "off: the gate fails: its band, the gate's reason in the line");
	tally_check(mon_screen_off(&box, 1, 1, "", 1, why, sizeof(why)) ==
	    ALERT_GPU_HANGS_OFF && strstr(why, "until reboot") != NULL,
	    "off: the trip: the trip's band, said until reboot");
}

static void
test_ends(void)
{
	struct mon_screen	s;
	struct mon_sync_rec	r;
	struct stat		st[3], got;
	int			ch[2], fd[3], i, rfd, ok = 1;
	uint64_t		gen;

	fprintf(stderr, "--- the ends ---\n");
	mon_screen_init(&s);
	mon_screen_started(&s, 4242, 1000);
	gen = s.gen;
	mon_screen_started(&s, 4243, 2000);
	tally_check(gen != 0 && s.gen == gen + 1, "ends: each start a new gen");
	if (mon_sync_pair(ch) != 0) {
		perror("mon_sync_pair");
		exit(1);
	}
	for (i = 0; i < 3; i++)
		if ((fd[i] = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0 ||
		    fstat(fd[i], &st[i]) != 0)
			exit(1);
	tally_check(mon_screen_ends(&s, ch[0], fd) == 0 && fd[0] == -1 &&
	    fd[1] == -1 && fd[2] == -1, "ends: sent, each closed here");
	for (i = 0; i < 3; i++) {
		rfd = -1;
		if (net_rec_recv(ch[1], &r, sizeof(r), &rfd) != 0 ||
		    r.op != MON_SYNC_SCREEN || r.gen != s.gen ||
		    r.tag != (uint64_t)MON_SYNC_SCREEN_BUS + (uint64_t)i ||
		    !mon_sync_comp_valid(&r, rfd) || fstat(rfd, &got) != 0 ||
		    got.st_ino != st[i].st_ino)
			ok = 0;
		if (rfd >= 0)
			(void)close(rfd);
	}
	tally_check(ok,
	    "ends: three SCREEN records, bus, frame, import, in order, "
	    "each with its descriptor, each one the compositor takes");
	for (i = 0; i < 3; i++)
		fd[i] = open("/dev/null", O_RDONLY | O_CLOEXEC);
	(void)close(ch[1]);
	tally_check(mon_screen_ends(&s, ch[0], fd) == -1 && fd[0] == -1 &&
	    fd[1] == -1 && fd[2] == -1, "ends: the compositor's end gone: "
	    "-1, each closed still");
	for (i = 0; i < 3; i++)
		fd[i] = open("/dev/null", O_RDONLY | O_CLOEXEC);
	tally_check(mon_screen_ends(&s, -1, fd) == -1 && fd[2] == -1,
	    "ends: no channel: -1, each closed");
	(void)close(ch[0]);
}

int
main(void)
{
	tally_plan(65);
	test_config();
	test_book();
	test_named();
	test_off();
	test_ends();
	return (tally_done());
}
