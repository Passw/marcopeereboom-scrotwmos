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
 * handoff_drive -- the outer VM's /init for test_handoff_boot.sh (make
 * check-handoff; doc/design-gpu-handoff.md, "Tests", the probe legs).
 * Never shipped.  As PID 1 it holds the GPUs as the dom0's PID 1 does
 * (device_gpu_hold), runs the gate (device_gpu_gate), then the monitor's
 * hand-off cycle (lib/libsession/mon_scrub.c) on each held GPU the test
 * build's rows allow, with the real sysfs, /dev, children and VMM, until
 * no GPU is left to take.  The record lives on a raw disk, /dev/vda,
 * across L1's boots: read into /tmp/gpu at boot; written, sealed with a
 * test master, by this test init alone, after a probe that found none.
 * No path of the monitor takes "no recorded ROM" as approved.  Its lines:
 *
 *	handoffinit: leg <name>
 *	handoffinit: record <none|read|written> ...
 *	handoffinit: gpu <addr> hand <n> why <n> check <n> words <...>
 *	handoffinit: done
 *
 * beside the monitor's own "gpu:" lines.  Static.
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/mon_scrub.h"
#include "lib/libsession/privsep.h"
#include "lib/libcompat/strl.h"

#define HD_DISK		"/dev/vda"	/* the record's, across boots */
#define HD_SLOT		512		/* a blob's: the record's, the note's */
#define HD_REC_AT	0
#define HD_NOTE_AT	HD_SLOT
#define HD_DIR		"/tmp/gpu"
#define HD_MAGIC	"SWMGPUR1"
#define HD_RUN_S	900		/* the cycles, at most */

/* The test world's master: the suite's, never a real world's. */
static uint8_t		master[KEYS_MASTER_LEN];
static int		dirfd = -1;

static void
off(void)
{
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static int
put(const char *path, const char *s)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = write(fd, s, strlen(s));
	(void)close(fd);
	return (n == (ssize_t)strlen(s) ? 0 : -1);
}

static void
hd_say(const char *line)
{
	fprintf(stderr, "%s\n", line);
}

static void
hd_alert(uint32_t code, size_t g)
{
	printf("handoffinit: alert #%08X gpu %zu\n", code, g);
	fflush(stdout);
}

static int
hd_rom(const struct gpu_rom_id *id, struct gpu_rom_rec *rec,
    struct gpu_rom_note *note, int *has_note)
{
	int	rc;

	if ((rc = gpu_rom_note_read(dirfd, master, id, note)) == -1)
		return (-1);
	*has_note = rc == 0;
	return (gpu_rom_rec_read(dirfd, master, id, rec));
}

static int	slot_out(off_t, const char *, const uint8_t *, size_t);

/*
 * The note, sealed and written into the test world's directory, and onto
 * the disk for the next boot's first probe.
 */
static void
hd_note(const struct gpu_rom_note *note)
{
	uint8_t	blob[KEYS_BLOB_OVERHEAD + GPU_ROM_NOTE_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 1];
	size_t	n;
	int	fd, ok;

	if ((n = gpu_rom_note_seal(master, note, name, blob,
	    sizeof(blob))) == 0 || (fd = openat(dirfd, name, O_WRONLY |
	    O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0) {
		printf("handoffinit: note FAIL\n");
		return;
	}
	ok = write(fd, blob, n) == (ssize_t)n;
	(void)close(fd);
	ok = ok && slot_out(HD_NOTE_AT, name, blob, n) == 0;
	printf("handoffinit: note %s %s%s\n", ok ? "written" : "FAIL",
	    note->session, note->changed ? " changed" : "");
}

static void
hd_note_drop(const struct gpu_rom_id *id)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (gpu_rom_note_name(master, id, name) == 0 &&
	    unlinkat(dirfd, name, 0) == 0 &&
	    slot_out(HD_NOTE_AT, NULL, NULL, 0) == 0)
		printf("handoffinit: note removed\n");
	else
		printf("handoffinit: note FAIL not removed\n");
}

/* F9's evict (the ops' record_drop): the record gone, file and slot. */
static int
hd_record_drop(const struct gpu_rom_id *id)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];

	if (gpu_rom_rec_name(master, id, name) != 0)
		return (-1);
	if (unlinkat(dirfd, name, 0) != 0)
		return (errno == ENOENT ? 1 : -1);
	if (slot_out(HD_REC_AT, NULL, NULL, 0) != 0) {
		printf("handoffinit: record FAIL not cleared on the disk\n");
		return (-1);
	}
	printf("handoffinit: record removed\n");
	return (0);
}

/* F9's list (GPU_ROMS's reader): the records, each its GPU, one line. */
static void
hd_roms(void)
{
	struct gpu_rom_rec	r[4];
	size_t			n, more, i;

	if (gpu_rom_rec_list(dirfd, master, r, 4, &n, &more) != 0) {
		printf("handoffinit: roms FAIL\n");
		return;
	}
	printf("handoffinit: roms %zu", n + more);
	for (i = 0; i < n; i++)
		printf(" %s %04x:%04x", r[i].id.addr, r[i].id.vendor,
		    r[i].id.device);
	printf("\n");
}

static int	hd_record(const struct gpu_rom_rec *);

/* The drive is F9's hand: the password it types, the screen's. */
static int
hd_screen_check(const char *pass, int *throttled)
{
	(void)pass;
	*throttled = 0;
	return (1);
}

static const struct mon_scrub_ops	hd_ops = {
	.alert = hd_alert,
	.say = hd_say,
	.rom_read = hd_rom,
	.note = hd_note,
	.note_drop = hd_note_drop,
	.record = hd_record,
	.record_drop = hd_record_drop,
	.screen_check = hd_screen_check,
};

/*
 * The guest legs (doc/design-gpu-handoff.md, "Tests"): the ready
 * GPU named for a guest, its gate read again, the tree, the give; a
 * guest VMM launched on its descriptors with the tree's guest-std,
 * here an image whose /init idles (l2_idle.c); killed after HD_GUEST_S;
 * its end to the hold, the GPU held as used for the rest of the boot.  On "busy" the init
 * keeps a copy of the group, so the hold finds a descriptor alive.
 * The GPU's index, or -1; *keep the copy, or -1.
 */
#define HD_GUEST_S	20
#define HD_GUEST_RAM	(128ULL << 20)
static int
guest(struct mon_scrub *s, struct dev_box *box, int busy, int role,
    int *keep)
{
	struct session_config	 cfg;
	struct gpu_pick		 pick;
	struct gpu_vm		 vm;
	static char		 fns[MON_SCRUB_FNS * MON_SCRUB_ADDR];
	char			 err[256];
	uint32_t		 alert;
	time_t			 t0;
	pid_t			 pid, r;
	int			 g, c, gr, st = 0, why, check;

	*keep = -1;
	if ((g = gpu_name(box, role)) < 0) {
		printf("handoffinit: guest FAIL nothing ready\n");
		return (-1);
	}
	if (role == GPU_ROLE_NET)
		printf("handoffinit: nic named %s; guest %d\n",
		    box->fn[box->g[g].fi].addr, gpu_name(box, GPU_ROLE_GUEST));
	else
		printf("handoffinit: guest named %s; net %d gfx %d\n",
		    box->fn[box->g[g].fi].addr, gpu_name(box, GPU_ROLE_NET),
		    gpu_name(box, GPU_ROLE_GFX));
	gpu_gate("/sys", box, (size_t)g, GPU_EXPECT_VFIO);
	printf("handoffinit: guest gate fails 0x%03x\n", box->g[g].fails);
	vm.gpu = box->fn[box->g[g].fi].addr;
	vm.nctx = vm.gfxvm = 0;
	gpu_tree(box, &vm, &box->g[g].hand_at, &pick);
	if (pick.path != GPU_VFIO || mon_scrub_give(s, box, (size_t)g,
	    "work", (uint64_t)time(NULL), &c, &gr, fns, sizeof(fns)) != 0) {
		printf("handoffinit: guest FAIL not given (path %#x fell "
		    "%#x)\n", pick.path, pick.fell);
		return (-1);
	}
	printf("handoffinit: %s given %s\n", role == GPU_ROLE_NET ? "nic" :
	    "guest", fns);
	if (busy && (*keep = dup(gr)) < 0)
		printf("handoffinit: guest FAIL no copy kept\n");
	/* A guest VM's config, a guest's identity (session_uid's rule). */
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "work";
	cfg.rootfs = "/";
	cfg.daemon_path = "/tree/bin/swm-vmm";
	cfg.kind = SESSION_KIND_VM;
	cfg.net = SESSION_NET_NONE;
	cfg.seccomp = SESSION_SECCOMP_BASIC;
	cfg.session_uid = cfg.run_uid = cfg.run_gid = 500100;
	cfg.vm_ram = HD_GUEST_RAM;
	cfg.vm_vcpus = 1;
	cfg.cg_mem_max = 2 * HD_GUEST_RAM;
	cfg.bus_fd = -1;
	cfg.vfio_container = c;
	cfg.vfio_group[0] = gr;
	cfg.vfio_fns = fns;
	if (session_vm_files_open(&cfg, err, sizeof(err)) != 0) {
		printf("handoffinit: guest FAIL files: %s\n", err);
		(void)close(c);
		(void)close(gr);
		goto end;
	}
	pid = session_launch(&cfg);
	session_vm_files_close(&cfg);
	if (pid < 0) {
		printf("handoffinit: guest FAIL launch\n");
		goto end;
	}
	printf("handoffinit: guest launched %d\n", (int)pid);
	fflush(stdout);
	t0 = time(NULL);
	while ((r = waitpid(pid, &st, WNOHANG)) == 0 &&
	    time(NULL) - t0 < HD_GUEST_S)
		(void)usleep(200000);
	if (r == 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &st, 0);
	}
	(void)session_cleanup("work");
	printf("handoffinit: guest ended %s %d\n", WIFSIGNALED(st) ?
	    "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) :
	    WEXITSTATUS(st));
end:
	why = mon_scrub_end_why(st, &check, &alert);
	mon_scrub_end(box, (size_t)g, why, check, alert);
	return (g);
}

/* The blob in the disk's slot at off, if any, into the directory. */
static void
slot_in(off_t off, const char *what)
{
	uint8_t		buf[HD_SLOT];
	char		name[KEYS_BLOB_NAME_LEN + 1];
	uint32_t	len;
	int		fd, out;

	if ((fd = open(HD_DISK, O_RDONLY | O_CLOEXEC)) < 0 ||
	    pread(fd, buf, sizeof(buf), off) != (ssize_t)sizeof(buf)) {
		printf("handoffinit: %s none (no disk)\n", what);
		if (fd >= 0)
			(void)close(fd);
		return;
	}
	(void)close(fd);
	memcpy(&len, buf + 8, sizeof(len));
	if (memcmp(buf, HD_MAGIC, 8) != 0 || len > sizeof(buf) - 32) {
		printf("handoffinit: %s none\n", what);
		return;
	}
	memcpy(name, buf + 12, KEYS_BLOB_NAME_LEN);
	name[KEYS_BLOB_NAME_LEN] = '\0';
	if (strspn(name, "0123456789abcdef") != KEYS_BLOB_NAME_LEN) {
		printf("handoffinit: %s FAIL: a name not a blob's\n", what);
		return;
	}
	if ((out = openat(dirfd, name, O_WRONLY | O_CREAT | O_TRUNC |
	    O_CLOEXEC, 0600)) < 0 || write(out, buf + 32, len) !=
	    (ssize_t)len) {
		printf("handoffinit: %s FAIL: %s\n", what, strerror(errno));
		if (out >= 0)
			(void)close(out);
		return;
	}
	(void)close(out);
	printf("handoffinit: %s read %s\n", what, name);
}

/*
 * The blob named name, len bytes, into the disk's slot at off, synced;
 * with no name the slot emptied.  0, or -1.
 */
static int
slot_out(off_t off, const char *name, const uint8_t *blob, size_t len)
{
	uint8_t		buf[HD_SLOT];
	uint32_t	l = (uint32_t)len;
	int		fd, ok;

	memset(buf, 0, sizeof(buf));
	if (name != NULL) {
		if (len > sizeof(buf) - 32)
			return (-1);
		memcpy(buf, HD_MAGIC, 8);
		memcpy(buf + 8, &l, sizeof(l));
		memcpy(buf + 12, name, KEYS_BLOB_NAME_LEN);
		memcpy(buf + 32, blob, len);
	}
	if ((fd = open(HD_DISK, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	ok = pwrite(fd, buf, sizeof(buf), off) == (ssize_t)sizeof(buf) &&
	    fsync(fd) == 0;
	(void)close(fd);
	return (ok ? 0 : -1);
}

/*
 * F9's record (the ops' record): sealed under the test world's master,
 * into the directory, where this boot's probes read it, and onto the
 * disk for the next boot's.  0, or -1.
 */
static int
hd_record(const struct gpu_rom_rec *rec)
{
	uint8_t		buf[512];
	char		name[KEYS_BLOB_NAME_LEN + 1];
	size_t		len;
	int		out;

	memset(buf, 0, sizeof(buf));
	if ((len = gpu_rom_rec_seal(master, rec, name, buf + 32,
	    sizeof(buf) - 32)) == 0) {
		printf("handoffinit: record FAIL: not sealed\n");
		return (-1);
	}
	if ((out = openat(dirfd, name, O_WRONLY | O_CREAT | O_TRUNC |
	    O_CLOEXEC, 0600)) < 0 || write(out, buf + 32, len) !=
	    (ssize_t)len) {
		printf("handoffinit: record FAIL: %s\n", strerror(errno));
		if (out >= 0)
			(void)close(out);
		return (-1);
	}
	(void)close(out);
	if (slot_out(HD_REC_AT, name, buf + 32, len) != 0) {
		printf("handoffinit: record FAIL: %s\n", strerror(errno));
		return (-1);
	}
	printf("handoffinit: record written %s src %s len %llu watched %llu "
	    "sha %02x%02x%02x%02x%02x%02x%02x%02x\n", name,
	    gpu_rom_src_words(rec->src), (unsigned long long)rec->len,
	    (unsigned long long)rec->watched, rec->sha[0], rec->sha[1],
	    rec->sha[2], rec->sha[3], rec->sha[4], rec->sha[5], rec->sha[6],
	    rec->sha[7]);
	return (0);
}

int
main(void)
{
	struct mon_scrub	 s;
	struct dev_box		*box;
	struct pollfd		 pfd;
	const struct dev_one	*o;
	char			 leg[32], w[160];
	time_t			 t0;
	pid_t			 pid;
	size_t			 g;
	int			 fd, st, wait_ms = 0, wrote = 0, gave = 0;
	int			 keep = -1, nicleg, evicted = 0;

	(void)mkdir("/dev", 0755);
	(void)mkdir("/sys", 0755);
	(void)mkdir("/proc", 0755);
	(void)mkdir("/tmp", 01777);
	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	if ((fd = open("/dev/console", O_RDWR)) >= 0) {
		(void)dup2(fd, STDOUT_FILENO);
		(void)dup2(fd, STDERR_FILENO);
		if (fd > STDERR_FILENO)
			(void)close(fd);
	}
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
	    mount("proc", "/proc", "proc", 0, NULL) != 0 ||
	    mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL) != 0) {
		printf("handoffinit: FAIL mount: %s\n", strerror(errno));
		off();
	}
	(void)put("/sys/fs/cgroup/cgroup.subtree_control",
	    "+cpu +memory +pids");
	(void)put("/proc/sys/kernel/printk", "1");
	leg[0] = '\0';
	if ((fd = open("/leg", O_RDONLY)) >= 0) {
		ssize_t	n = read(fd, leg, sizeof(leg) - 1);

		leg[n > 0 ? n : 0] = '\0';
		(void)close(fd);
	}
	leg[strcspn(leg, "\n")] = '\0';
	/* A NIC's legs: qemu's e1000e, or the host's own NIC passed in. */
	nicleg = strcmp(leg, "nic") == 0 || strcmp(leg, "hostnic") == 0;
	printf("handoffinit: leg %s\n", leg);
	memset(master, 0x7e, sizeof(master));
	(void)mkdir(HD_DIR, 0700);
	if ((dirfd = open(HD_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		printf("handoffinit: FAIL %s: %s\n", HD_DIR, strerror(errno));
	else {
		slot_in(HD_REC_AT, "record");
		slot_in(HD_NOTE_AT, "note");
	}

	printf("handoffinit: held %d\n", device_gpu_hold("/sys",
	    "/proc/iomem", "/proc/cmdline"));
	fflush(stdout);
	device_gpu_gate("/sys");
	/*
	 * The monitor's own box, which only PID 1's loop changes: this init
	 * is that loop here, so it drives the cycle on it as the loop does.
	 */
	box = (struct dev_box *)device_box();
	/* The gate's alerts at boot, as the monitor's loop raises them. */
	for (g = 0; box->box == GPU_BOX_READ && g < box->ng; g++)
		if ((int)box->g[g].fi != box->disp &&
		    box->fn[box->g[g].fi].held &&
		    gpu_gate_alert(box, g) != 0)
			printf("handoffinit: boot alert #%08X gpu %s\n",
			    gpu_gate_alert(box, g), box->fn[box->g[g].fi].addr);
	if (strcmp(leg, "unsafe") == 0)
		printf("handoffinit: allow_unsafe_interrupts Y %s\n",
		    put("/sys/module/vfio_iommu_type1/parameters/"
		    "allow_unsafe_interrupts", "Y") == 0 ? "written" :
		    "NOT written");
	fflush(stdout);

	mon_scrub_init(&s, &hd_ops, "/sys", "/dev");
	t0 = time(NULL);
	for (;;) {
		wait_ms = mon_scrub_tick(&s, box, 0);
		/*
		 * The first boot: the GPU held for no record, approved as
		 * F9 approves it (mon_scrub_approve); the cycle goes on.
		 */
		for (g = 0; !wrote && (strcmp(leg, "first") == 0 || nicleg) &&
		    s.phase == MON_SCRUB_IDLE && g < box->ng; g++)
			if (box->g[g].hand == GPU_HAND_HELD &&
			    box->g[g].hand_why == GPU_HELD_NO_RECORD) {
				printf("handoffinit: approve %s: %u\n",
				    box->fn[box->g[g].fi].addr,
				    (unsigned)mon_scrub_approve(&s, box,
				    box->fn[box->g[g].fi].addr,
				    (uint16_t)box->fn[box->g[g].fi].vendor,
				    (uint16_t)box->fn[box->g[g].fi].device,
				    "typed", (uint64_t)time(NULL)));
				wrote = 1;
			}
		/*
		 * The evict leg: the record listed, then F9's Delete and y
		 * on the ready GPU (mon_scrub_revoke); the cycle goes on to
		 * its hold.
		 */
		for (g = 0; !evicted && strcmp(leg, "evict") == 0 &&
		    s.phase == MON_SCRUB_IDLE && g < box->ng; g++)
			if (box->g[g].hand == GPU_HAND_READY) {
				hd_roms();
				printf("handoffinit: evict %s: %u\n",
				    box->fn[box->g[g].fi].addr,
				    (unsigned)mon_scrub_revoke(&s, box,
				    &box->g[g].rom.id));
				evicted = 1;
			}
		/* The guest legs: a guest takes the ready GPU, once. */
		if (s.phase == MON_SCRUB_IDLE && mon_scrub_pick(box) < 0 &&
		    !gave && (strcmp(leg, "guest") == 0 ||
		    strcmp(leg, "busy") == 0 || nicleg)) {
			gave = 1;
			(void)guest(&s, box, strcmp(leg, "busy") == 0,
			    nicleg ? GPU_ROLE_NET : GPU_ROLE_GUEST, &keep);
			continue;
		}
		if (s.phase == MON_SCRUB_IDLE && mon_scrub_pick(box) < 0)
			break;
		if (time(NULL) - t0 > HD_RUN_S) {
			printf("handoffinit: FAIL the cycles past %d s\n",
			    HD_RUN_S);
			break;
		}
		pfd.fd = mon_scrub_ch(&s);
		pfd.events = POLLIN;
		pfd.revents = 0;
		(void)poll(&pfd, 1, wait_ms < 100 ? wait_ms : 100);
		while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
			(void)mon_scrub_reaped(&s, pid, st);
		(void)mon_scrub_step(&s, pfd.fd >= 0 && pfd.revents != 0);
	}
	for (g = 0; g < box->ng; g++) {
		o = &box->g[g];
		if ((int)o->fi == box->disp || !box->fn[o->fi].held)
			continue;
		gpu_hand_line(o, w, sizeof(w));
		printf("handoffinit: gpu %s hand %u why %u check %u first %u "
		    "fails 0x%03x proven 0x%03x refused 0x%03x words %s\n",
		    box->fn[o->fi].addr, o->hand, o->hand_why, o->hand_check,
		    o->first, o->fails, o->hand_at.proven,
		    o->hand_at.refused, w);
	}
	if (evicted)
		hd_roms();
	if (keep >= 0)
		(void)close(keep);
	printf("handoffinit: done\n");
	off();
	return (0);
}
