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
 * test_place_tool -- swmtool place list and place open, for real (make
 * check-backup-vm; doc/design-timemachine-place.md, "Reading back"): a
 * place on an XFS image, its header and one copy of a real home image
 * (the LUKS magic, then XFS under the home key at the LUKS data offset,
 * a file in it) written as the copy child will write one, through the
 * backup VM; then swmtool, with the place and the password alone, in a
 * mount namespace of its own with /mnt its own:
 *
 *   list     the copy's hour listed
 *   open     the copy restored into the store, checked chunk by chunk,
 *            mapped and mounted read-only at /mnt/marco/place, the
 *            home's file there and the mount refusing a write, the
 *            store naming nothing
 *   close    the mount and the mapping gone, and the restored copy
 *   damaged  one byte of the copy changed on the place: refused, the
 *            chunk named, nothing left in the store or /mnt
 *   refused  a wrong password; an hour with no copy
 *   beside   the copy beside an open's /mnt/marco; a second refused
 *   uuid     a disk of two file systems: refused, then by --uuid
 *   tap      --tap of no tap refused, none made; an SMB password with a
 *            comma refused, said why
 *
 * Beside them: the VMM's identity (BACKUP_UID alone); --tree a TEST
 * build's, never the environment's; and a fake VM that beats forever,
 * which place list outlasts only to its job's end (PLACE_TOOL_SLOW=0
 * passes that one over: it takes minutes).
 *
 * Then the same copy on an NFS and an SMB target (regress/netplace.h's
 * server on this test's own network; make -C regress netplace-vm), and
 * swmtool through tap1: list, open, close; the SMB share's account with a
 * wrong password refused.
 *
 * Root, KVM, device-mapper and mkfs.xfs, or SKIP.  In a scratch directory
 * beside this binary.  As root it runs under e2e_watch: past WATCHDOG_S
 * it is killed, its device-mapper resumed and removed, its mounts and
 * loops swept; "-s" sweeps a run left so.
 *
 * usage: test_place_tool tree (its swm-vmm and backup blob; swmtool-test
 * beside this binary)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libkeys/keys.h"
#include "lib/libsession/backup_vm.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/mon_points.h"
#include "tally.h"
#include "lib/libsession/mon_tm.h"	/* TM_PLACE_BASE_MS */
#include "lib/libsession/session.h"	/* SESSION_TREE_ROOT */
#include "lib/libsession/session_uid.h"	/* BACKUP_UID */
#include "regress/e2e.h"
#include "regress/netplace.h"
#include "regress/place_fixture.h"
#include "regress/tally.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/if_tun.h>
#include <net/if.h>

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <sched.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Past it the supervisor kills the run and sweeps its rig (e2e.h). */
#define WATCHDOG_S	1800

#define MIB		(1024 * 1024)
#define HOME_SIZE	(320LL * MIB)
#define PLACE_SIZE	(1024LL * MIB)
#define HOUR		"20261025T09Z"
/* swmtool-test's: the VM booted from this tree, its console kept. */
#define PLACE_T		"--tree", tree, "--vmlog", vmlog

static const char	*tree;
static char	dir[PATH_MAX], place[2 * PATH_MAX], home[2 * PATH_MAX];
static char	store[2 * PATH_MAX], pf[2 * PATH_MAX], badpf[2 * PATH_MAX];
static char	vmlog[2 * PATH_MAX], mnt[2 * PATH_MAX], out[2 * PATH_MAX];
static char	swmtool[2 * PATH_MAX], acctf[2 * PATH_MAX];
static char	badacctf[2 * PATH_MAX];
static uint8_t	homekey[KEYS_HOME_KEY_LEN];
static int	jailed;		/* the copy's VMM: vmm_jailed's */
static char	place_uuid[BACKUP_UUID_TEXT];	/* the place's XFS */
static char	two[2 * PATH_MAX];	/* a disk with it and an ext4 */
static long long big_at = -1;	/* 4 MiB into big, in the home's XFS */

static int
run(const char *const argv[], const char *log)
{
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if ((fd = open(log != NULL ? log : "/dev/null", O_WRONLY |
		    O_CREAT | O_TRUNC, 0644)) >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execvp(argv[0], (char *const *)(uintptr_t)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* 1 when the file at path holds want. */
static int
logged(const char *path, const char *want)
{
	char	b[8192];
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		return (0);
	n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	b[n > 0 ? n : 0] = '\0';
	return (strstr(b, want) != NULL);
}

static int
put(const char *path, const char *text, mode_t mode)
{
	int	fd, ok;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode)) < 0)
		return (-1);
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	return (close(fd) == 0 && ok ? 0 : -1);
}

/* An XFS image of size at path holding the directory "backups". */
static int
make_place(void)
{
	char	proto[3 * PATH_MAX];
	int	fd, ok;

	(void)snprintf(proto, sizeof(proto), "%s/proto", dir);
	ok = put(proto, "/\n0 0\nd--755 0 0\nbackups d--755 0 0\n$\n$\n",
	    0644) == 0 && (fd = open(place, O_CREAT | O_TRUNC | O_RDWR,
	    0600)) >= 0 && ftruncate(fd, PLACE_SIZE) == 0 && close(fd) == 0 &&
	    run((const char *[]){ "mkfs.xfs", "-q", "-f", "-m", "reflink=1",
	    "-p", proto, place, NULL }, NULL) == 0;
	(void)unlink(proto);
	return (ok ? 0 : -1);
}

/*
 * A home image as the store has one: the LUKS magic at 0, XFS under the
 * home key past the LUKS data offset, its file "hello" saying text, in
 * the file system's log alone (shut down hard, not replayed).
 */
/*
 * hm/big: 8 MiB of B, fsynced; where its fifth MiB is in the file system
 * into big_at (FIEMAP), so a damaged chunk can be put in a file's data
 * alone, the file system's own blocks left whole.  0, or -1.
 */
static int
big_put(const char *hm)
{
	struct {
		struct fiemap		fm;
		struct fiemap_extent	fe[16];
	}		 x;
	static char	 b[1 << 20];
	char		 f[4 * PATH_MAX];
	uint32_t	 e;
	int		 fd, i, ok;

	memset(b, 'B', sizeof(b));
	(void)snprintf(f, sizeof(f), "%s/big", hm);
	if ((fd = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
		return (-1);
	for (ok = 1, i = 0; i < 8 && ok; i++)
		ok = write(fd, b, sizeof(b)) == (ssize_t)sizeof(b);
	ok = ok && fsync(fd) == 0;
	(void)close(fd);
	memset(&x, 0, sizeof(x));
	x.fm.fm_length = FIEMAP_MAX_OFFSET;
	x.fm.fm_flags = FIEMAP_FLAG_SYNC;
	x.fm.fm_extent_count = 16;
	if (!ok || (fd = open(f, O_RDONLY)) < 0)
		return (-1);
	ok = ioctl(fd, FS_IOC_FIEMAP, &x.fm) == 0;
	(void)close(fd);
	for (e = 0; ok && e < x.fm.fm_mapped_extents; e++)
		if (x.fe[e].fe_logical <= (4 << 20) && (4 << 20) <
		    x.fe[e].fe_logical + x.fe[e].fe_length)
			big_at = (long long)(x.fe[e].fe_physical + (4 << 20) -
			    x.fe[e].fe_logical);
	return (big_at < 0 ? -1 : 0);
}

static int
make_home(const char *text)
{
	struct dmcrypt	dc;
	char		node[64], hm[3 * PATH_MAX], f[4 * PATH_MAX];
	int		fd, ok = 0;

	(void)snprintf(node, sizeof(node), "/dev/ttpl-home-%d", (int)getpid());
	(void)snprintf(hm, sizeof(hm), "%s/hm", dir);
	if ((fd = open(home, O_CREAT | O_TRUNC | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, HOME_SIZE) != 0 ||
	    pwrite(fd, "LUKS\xba\xbe", 6, 0) != 6 || fsync(fd) != 0 ||
	    dmcrypt_open(fd, homekey, sizeof(homekey),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, &dc) != 0)
		return (-1);
	(void)snprintf(f, sizeof(f), "%s/hello", hm);
	if (run((const char *[]){ "mkfs.xfs", "-q", "-f", node, NULL },
	    NULL) == 0 && (mkdir(hm, 0700) == 0 || errno == EEXIST) &&
	    mount(node, hm, "xfs", 0, NULL) == 0) {
		/*
		 * Shut down hard, its log forced, not replayed:
		 * the file is in the log alone, as after a crash; restore
		 * must replay it, never read the copy norecovery.
		 */
		int	hf;

		/* Its data fsynced: on the disk, its inode in the log. */
		ok = (hf = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0 &&
		    write(hf, text, strlen(text)) == (ssize_t)strlen(text) &&
		    fsync(hf) == 0;
		if (hf >= 0)
			ok = close(hf) == 0 && ok;
		ok = ok && big_put(hm) == 0;
		ok = ok && run((const char *[]){ "xfs_io", "-x", "-c",
		    "shutdown -f", hm, NULL }, NULL) == 0;
		ok = umount(hm) == 0 && ok;
	}
	(void)dmcrypt_close(&dc);
	(void)rmdir(hm);
	(void)unlink(node);
	return (ok ? 0 : -1);
}

/*
 * 1 when the VMM pid runs as the monitor runs the backup VM's: uid and
 * gid BACKUP_UID (real, effective, saved, file system), no group, no new
 * privileges.
 */
static int
vmm_jailed(pid_t pid)
{
	char	 p[64], line[256], want[64];
	FILE	*fp;
	int	 n = 0;

	(void)snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
	if ((fp = fopen(p, "r")) == NULL)
		return (0);
	(void)snprintf(want, sizeof(want), "\t%u\t%u\t%u\t%u\n", BACKUP_UID,
	    BACKUP_UID, BACKUP_UID, BACKUP_UID);
	while (fgets(line, sizeof(line), fp) != NULL)
		if (((strncmp(line, "Uid:", 4) == 0 ||
		    strncmp(line, "Gid:", 4) == 0) &&
		    strcmp(line + 4, want) == 0) ||
		    (strncmp(line, "Groups:", 7) == 0 &&
		    line[7 + strspn(line + 7, " \t\n")] == '\0') ||
		    strcmp(line, "NoNewPrivs:\t1\n") == 0)
			n++;
	(void)fclose(fp);
	return (n == 4);
}

/*
 * The home image copied to the place as the copy child copies a point:
 * a whole copy, its runs from points_ranges, its manifest one hash a
 * chunk the runs touch (zeros for one they do not), sealed under the
 * place's manifest key for the copy's name; after the header, under pw.
 * The place: the USB image, or the NFS or SMB target (kind) on tap1.
 */
static int
copy_home(int kind)
{
	static uint8_t		 hdr[KEYS_PLACE_HDR_LEN];
	struct backup_vm	 vm;
	struct backup_reply	 r;
	struct backup_copy	 c;
	struct keys_place	 p;
	struct runs		 ru;
	struct timespec		 ts;
	uint64_t		 w;
	uint8_t			*sealed = NULL;
	char			 uuid[BACKUP_UUID_TEXT], err[256];
	char			 name[KEYS_COPY_NAME_LEN + 1];
	char			 part[BACKUP_PART_LEN];
	size_t			 slen;
	int			 hfd, pfd = -1, nfd = -1, lfd, st, rc = -1;

	if (keys_place_new(&p, homekey, "homelabel") != 0 ||
	    keys_place_header(&p, "pw", hdr, sizeof(hdr)) != sizeof(hdr) ||
	    keys_copy_name(p.names, HOUR, name) != 0 ||
	    (hfd = open(home, O_RDONLY | O_CLOEXEC)) < 0) {
		printf("    the keys\n");
		return (-1);
	}
	if (place_manifest_of(hfd, HOME_SIZE, HOUR, name, p.manifest, &ru,
	    &sealed, &slen) != 0)
		goto out;
	err[0] = '\0';
	if ((kind == KEYS_PLACE_USB ? (pfd = open(place, O_RDWR |
	    O_CLOEXEC)) : (nfd = netplace_tap(NETPLACE_TAP1))) < 0 ||
	    (lfd = open(vmlog, O_WRONLY | O_CREAT | O_APPEND, 0600)) < 0 ||
	    backup_vm_start_tree_net(&vm, tree, pfd, hfd, lfd, nfd,
	    nfd >= 0 ? NETPLACE_IP1 : NULL, err, sizeof(err)) != 0) {
		printf("    %s\n", err);
		goto out;
	}
	if (pfd >= 0)
		(void)close(pfd);
	if (nfd >= 0)
		(void)close(nfd);
	(void)close(lfd);
	/* Its end as the monitor sets a copy's: every job has one. */
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	vm.by_ms = tm_place_by((uint64_t)ts.tv_sec * 1000 +
	    (uint64_t)ts.tv_nsec / 1000000, HOME_SIZE);
	memset(&c, 0, sizeof(c));
	(void)snprintf(c.name, sizeof(c.name), "%s", name);
	c.size = HOME_SIZE;
	c.nranges = (uint32_t)ru.n;
	c.manlen = (uint32_t)slen;
	/* marco's session's directory, as place init makes it. */
	st = kind == KEYS_PLACE_USB ? backup_vm_mount_usb_flags(&vm,
	    BACKUP_MOUNT_MAKE, "", "backups/marco", &r, uuid) :
	    backup_vm_mount_net_flags(&vm, BACKUP_MOUNT_MAKE, kind ==
	    KEYS_PLACE_NFS ? BACKUP_NFS : BACKUP_SMB, kind == KEYS_PLACE_NFS ?
	    NETPLACE_NFS + 4 : NETPLACE_SMB + 4, "marco", NETPLACE_SMB_USER,
	    NETPLACE_SMB_PASS, &r);
	/* Its VMM running now: the identity it runs as. */
	jailed = st == BACKUP_OK && vmm_jailed(vm.pid);
	if (st == BACKUP_OK && kind == KEYS_PLACE_USB)
		(void)snprintf(place_uuid, sizeof(place_uuid), "%s", uuid);
	if (st != BACKUP_OK)
		printf("    the place's mount: %d\n", st);
	else if (backup_vm_put(&vm, "h1", hdr, sizeof(hdr)) != BACKUP_OK ||
	    backup_vm_put(&vm, "h0", hdr, sizeof(hdr)) != BACKUP_OK)
		printf("    the header\n");
	else if ((st = backup_vm_copy(&vm, &c, ru.r, sealed, part, &w)) !=
	    BACKUP_OK)
		printf("    the copy: %d\n", st);
	else if ((st = backup_vm_publish(&vm, name, part)) != BACKUP_OK)
		printf("    its publish: %d\n", st);
	else if (backup_vm_done(&vm) != 0)
		printf("    the VM's end\n");
	else
		rc = 0;
	if (rc != 0)
		backup_vm_kill(&vm);
out:
	(void)close(hfd);
	free(sealed);
	explicit_bzero(&p, sizeof(p));
	return (rc);
}

/*
 * A disk of two file systems, as an owner may make the place's later: a
 * GPT, an ext4 in its first partition, the place's XFS, its copy in it,
 * in its second.  0, or -1.
 */
#define TWO_P1		2048		/* sectors */
#define TWO_P1_LEN	32768
#define TWO_P2		(TWO_P1 + TWO_P1_LEN)
static int
make_two(void)
{
	char	p1[3 * PATH_MAX], cmd[12 * PATH_MAX];
	int	fd, ok;

	(void)snprintf(p1, sizeof(p1), "%s/p1.img", dir);
	(void)snprintf(cmd, sizeof(cmd), "printf 'label: gpt\\nstart=%d, "
	    "size=%d\\nstart=%d, size=%lld\\n' | sfdisk -q %s && "
	    "dd if=%s of=%s bs=512 seek=%d conv=notrunc,sparse status=none && "
	    "dd if=%s of=%s bs=512 seek=%d conv=notrunc,sparse status=none",
	    TWO_P1, TWO_P1_LEN, TWO_P2, (long long)(PLACE_SIZE / 512), two,
	    p1, two, TWO_P1, place, two, TWO_P2);
	ok = (fd = open(two, O_CREAT | O_TRUNC | O_RDWR, 0600)) >= 0 &&
	    ftruncate(fd, (TWO_P2 + 2048) * 512LL + PLACE_SIZE) == 0 &&
	    close(fd) == 0 && run((const char *[]){ "mkfs.ext4", "-q", "-F",
	    p1, "16M", NULL }, NULL) == 0 && run((const char *[]){ "sh", "-c",
	    cmd, NULL }, NULL) == 0;
	(void)unlink(p1);
	return (ok ? 0 : -1);
}

/*
 * sh's cmd on the place, mounted here: marco's session's directory is
 * "$0"/backups/marco.
 */
static int
place_sh(const char *cmd)
{
	char	pm[3 * PATH_MAX];
	int	ok;

	(void)snprintf(pm, sizeof(pm), "%s/pm", dir);
	if ((mkdir(pm, 0700) != 0 && errno != EEXIST) ||
	    run((const char *[]){ "mount", "-o", "loop", place, pm, NULL },
	    NULL) != 0)
		return (-1);
	ok = run((const char *[]){ "sh", "-c", cmd, pm, NULL }, NULL) == 0;
	ok = run((const char *[]){ "umount", pm, NULL }, NULL) == 0 && ok;
	(void)rmdir(pm);
	return (ok ? 0 : -1);
}

/*
 * One byte of the copy, in its data, changed on the place: the copy the
 * one file of 32 hex digits in backups/marco.
 */
static int
spoil(long long at)
{
	char	cmd[PATH_MAX];

	(void)snprintf(cmd, sizeof(cmd), "b=\"$0\"/backups/marco && "
	    "f=$(ls \"$b\" | grep -E '^[0-9a-f]{32}$') && printf X | "
	    "dd of=\"$b/$f\" bs=1 seek=%lld conv=notrunc status=none",
	    (long long)(DMCRYPT_LUKS2_OFFSET_SECTORS * 512LL + at));
	return (place_sh(cmd));
}

/*
 * Beside the copy, as a read-only place keeps them with no sweep: an
 * orphan's data (ORPHAN, no manifest), and a copy whose manifest does not
 * open (JUNK).
 */
#define ORPHAN		"0123456789abcdef0123456789abcdef"
#define JUNK		"fedcba9876543210fedcba9876543210"
static int
orphans(void)
{
	return (place_sh("b=\"$0\"/backups/marco && printf data > "
	    "\"$b\"/" ORPHAN " && printf data > \"$b\"/" JUNK
	    " && printf junk > \"$b\"/" JUNK
	    ".m"));
}

/*
 * This binary as a fake swm-vmm (argv[0] .../swm-vmm, a fake tree's): a
 * VM that beats PROGRESS on its bus (7) each second and never answers,
 * until the bus is gone.
 */
static int
fake_vmm(void)
{
	struct backup_hdr	h;

	for (;;) {
		/* A PROGRESS is its header alone (backup_wire.h). */
		backup_hdr_set(&h, BACKUP_PROGRESS, 0);
		if (send(7, &h, sizeof(h), MSG_NOSIGNAL) != sizeof(h))
			return (0);
		(void)poll(NULL, 0, 1000);
	}
}

/* The slow leg's bound: the job's end, then the message's 120 s, and some. */
#define SLOW_S		((time_t)(TM_PLACE_BASE_MS / 1000 + 120 + 60))

/*
 * A VM that beats forever, booted from a fake tree (this binary its
 * swm-vmm; the real tree's signed blob): place list ends of itself, said
 * "took too long", after the job's end and before SLOW_S; killed at
 * SLOW_S, it failed.  Its child's pid; slow_end's 0, or -1.
 */
static pid_t
slow_start(const char *self, time_t *t0)
{
	char	f[3 * PATH_MAX], p[4 * PATH_MAX], sout[3 * PATH_MAX];
	pid_t	pid;

	(void)snprintf(f, sizeof(f), "%s/fake", dir);
	(void)snprintf(sout, sizeof(sout), "%s.slow", out);
	(void)snprintf(p, sizeof(p), "%s/bin", f);
	if (mkdir(f, 0755) != 0 || mkdir(p, 0755) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/bin/swm-vmm", f);
	if (symlink(self, p) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/kernel", f);
	(void)snprintf(sout, sizeof(sout), "%s/kernel", tree);
	if (symlink(sout, p) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/build", f);
	(void)snprintf(sout, sizeof(sout), "%s/build", tree);
	if (symlink(sout, p) != 0)
		return (-1);
	(void)snprintf(sout, sizeof(sout), "%s.slow", out);
	*t0 = time(NULL);
	/* swmtool itself the child, so a kill at SLOW_S ends its bus. */
	if ((pid = fork()) == 0) {
		int	fd;

		if ((fd = open(sout, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0 ||
		    dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
			_exit(127);
		execv(swmtool, (char *const *)(uintptr_t)(const char *[]){
		    swmtool, "place", "list", "--tree", f, "--vmlog", vmlog,
		    "--passwords", pf, place, "backups", "marco", NULL });
		_exit(127);
	}
	return (pid);
}

/* The fake tree gone. */
static void
fake_rm(void)
{
	static const char *const	name[] = { "bin/swm-vmm", "kernel",
	    "build" };
	char				p[4 * PATH_MAX];
	size_t				i;

	for (i = 0; i < sizeof(name) / sizeof(name[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/fake/%s", dir, name[i]);
		(void)unlink(p);
	}
	(void)snprintf(p, sizeof(p), "%s/fake/bin", dir);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/fake", dir);
	(void)rmdir(p);
}

static int
slow_end(pid_t pid, time_t t0)
{
	char	sout[3 * PATH_MAX];
	time_t	t;
	int	st = -1;

	(void)snprintf(sout, sizeof(sout), "%s.slow", out);
	while (waitpid(pid, &st, WNOHANG) == 0) {
		if (time(NULL) - t0 > SLOW_S) {
			printf("    place list: still beating after %lld s\n",
			    (long long)SLOW_S);
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &st, 0);
			return (-1);
		}
		(void)poll(NULL, 0, 1000);
	}
	t = time(NULL) - t0;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 1 ||
	    !logged(sout, "took too long") ||
	    t < (time_t)(TM_PLACE_BASE_MS / 1000)) {
		printf("    place list: %d after %lld s\n", WIFEXITED(st) ?
		    WEXITSTATUS(st) : -1, (long long)t);
		return (-1);
	}
	(void)unlink(sout);
	return (0);
}

/*
 * A tap of name made and kept (TUNSETPERSIST), up, bridged to nothing:
 * one a user made in rescue (up 1), or taken away again (up 0).  0, or -1.
 */
static int
tap_keep(const char *name, int up)
{
	struct ifreq	ifr;
	int		fd, s, ok;

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
	if ((fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	ok = ioctl(fd, TUNSETIFF, &ifr) == 0 &&
	    ioctl(fd, TUNSETPERSIST, up) == 0;
	(void)close(fd);
	if (!ok || !up)
		return (ok ? 0 : -1);
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
		return (-1);
	ok = ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags |= IFF_UP,
	    ioctl(s, SIOCSIFFLAGS, &ifr) == 0);
	(void)close(s);
	return (ok ? 0 : -1);
}

/* An NFS target on tap, the VM's ip= on it: place list's av. */
#define TAP_IP		"100.126.0.2::100.126.0.1:255.255.255.252:::off"

/*
 * --tap: a name with no tap refused before any VM, and no tap made of it;
 * --ip outside the VMs' client block refused; an SMB account's password
 * with a comma refused, said why.  0, or -1.
 */
static int
tap_legs(void)
{
	char	tap[IFNAMSIZ], bad[IFNAMSIZ], sys[64], acct[3 * PATH_MAX];
	int	ok;

	(void)snprintf(tap, sizeof(tap), "ttpl%d", (int)getpid() % 100000);
	(void)snprintf(bad, sizeof(bad), "ttno%d", (int)getpid() % 100000);
	(void)snprintf(sys, sizeof(sys), "/sys/class/net/%s", bad);
	(void)snprintf(acct, sizeof(acct), "%s/comma", dir);
	ok = run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--passwords", pf, "--tap", bad, "--ip", TAP_IP,
	    "nfs:100.126.0.1:/x", "p", "marco", NULL }, out) == 1 &&
	    logged(out, "no such tap") && access(sys, F_OK) != 0;
	if (!ok)
		printf("    --tap %s: not refused, or made\n", bad);
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--passwords", pf, "--tap", bad, "--ip",
	    "192.168.1.50::192.168.1.1:255.255.255.0:::off",
	    "nfs:100.126.0.1:/x", "p", "marco", NULL }, out) != 1 ||
	    !logged(out, "100.64.0.0/10")) {
		printf("    --ip outside the client block: not refused\n");
		ok = 0;
	}
	if (put(acct, "u pass,word\n", 0600) != 0 || tap_keep(tap, 1) != 0)
		return (-1);
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--passwords", pf, "--tap", tap, "--ip", TAP_IP, "--account", acct,
	    "smb://u@100.126.0.1/share", "p", "marco", NULL }, out) != 1 ||
	    !logged(out, "has a comma")) {
		printf("    a comma in the share's password: not said\n");
		ok = 0;
	}
	(void)tap_keep(tap, 0);
	(void)unlink(acct);
	return (ok ? 0 : -1);
}

/*
 * 1 when the store dir names nothing: a restored copy, open or not,
 * holds no name there.
 */
static int
store_empty(const char *d)
{
	return (run((const char *[]){ "sh", "-c", "ls -A \"$0\" | grep -q .",
	    d, NULL }, NULL) != 0);
}

/*
 * The test's knobs are options, never the environment: swmtool-nokey
 * refuses --tree as a bad command line (2); SWM_TREE naming this tree
 * leaves swmtool-test on rescue's /scrotwmos.  0, or -1.
 */
static int
knobs(void)
{
	char	nokey[2 * PATH_MAX];
	int	rc;

	(void)snprintf(nokey, sizeof(nokey), "%.*s-nokey",
	    (int)(strlen(swmtool) - strlen("-test")), swmtool);
	if (run((const char *[]){ nokey, "place", "list", PLACE_T,
	    "--passwords", pf, place, "backups", "marco", NULL }, out) != 2)
		return (-1);
	if (setenv("SWM_TREE", tree, 1) != 0)
		return (-1);
	rc = run((const char *[]){ swmtool, "place", "list", "--passwords", pf,
	    place, "backups", "marco", NULL }, out);
	(void)unsetenv("SWM_TREE");
	return (rc == 1 && logged(out, "no swm-vmm in " SESSION_TREE_ROOT) ?
	    0 : -1);
}

/*
 * swmtool's legs in a mount namespace of their own, /mnt a tmpfs of its
 * own (as rescue has it): the failed legs' bits.
 */
static int
legs(void)
{
	struct stat	 sb;
	char		 oout[3 * PATH_MAX];
	int		 bad = 0, fd;

	if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC |
	    MS_PRIVATE, NULL) != 0 || mount("tmpfs", "/mnt", "tmpfs",
	    MS_NOSUID, "mode=0755") != 0)
		return (0xff);
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--passwords", pf, place, "backups", "marco", NULL }, out) != 0 ||
	    !logged(out, HOUR))
		bad |= 1 << 0;
	(void)snprintf(oout, sizeof(oout), "%s.open", out);
	if (run((const char *[]){ swmtool, "place", "open", PLACE_T,
	    "--passwords", pf, "--store", store, HOUR, place, "backups",
	    "marco", NULL }, oout) != 0 ||
	    !logged("/mnt/marco/place/hello", "the home at nine") ||
	    (fd = open("/mnt/marco/place/x", O_WRONLY | O_CREAT, 0644)) >= 0 ||
	    errno != EROFS || !store_empty(store))
		bad |= 1 << 1;
	if (run((const char *[]){ swmtool, "close", "marco", NULL }, out) !=
	    0 || stat("/mnt/marco", &sb) == 0 || !store_empty(store))
		bad |= 1 << 2;
	/*
	 * Beside an open of the world (its /mnt/marco there, a root's mount
	 * point in it): the copy at /mnt/marco/place; a second place open
	 * refused, the first kept; close takes both.
	 */
	if (mkdir("/mnt/marco", 0700) != 0 || mkdir("/mnt/marco/root",
	    0755) != 0 || run((const char *[]){ swmtool, "place", "open",
	    PLACE_T, "--passwords", pf, "--store", store, HOUR, place,
	    "backups", "marco", NULL }, out) != 0 ||
	    !logged("/mnt/marco/place/hello", "the home at nine") ||
	    run((const char *[]){ swmtool, "place", "open", PLACE_T,
	    "--passwords", pf, "--store", store, HOUR, place, "backups",
	    "marco", NULL }, out) != 1 || !logged(out, "open already") ||
	    !logged("/mnt/marco/place/hello", "the home at nine") ||
	    run((const char *[]){ swmtool, "close", "marco", NULL }, out) !=
	    0 || stat("/mnt/marco", &sb) == 0 || !store_empty(store))
		bad |= 1 << 6;
	/*
	 * Two file systems on the disk: refused, --uuid named; the place's
	 * found by its UUID, as the running world finds it.
	 */
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--passwords", pf, two, "backups", "marco", NULL }, out) != 1 ||
	    !logged(out, "--uuid") || run((const char *[]){ swmtool, "place",
	    "list", PLACE_T, "--uuid", place_uuid, "--passwords", pf, two,
	    "backups", "marco", NULL }, out) != 0 || !logged(out, HOUR))
		bad |= 1 << 7;
	/* --check before any damage: the copy checked whole. */
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--check", "--passwords", pf, place, "backups", "marco", NULL },
	    out) != 0 || !logged(out, HOUR) || !logged(out, "checked") ||
	    logged(out, "damaged"))
		bad |= 1 << 8;
	/* A byte in big's data changed on the place. */
	if (big_at < 0 || spoil(big_at) != 0 || run((const char *[]){ swmtool,
	    "place", "open", PLACE_T, "--passwords", pf, "--store", store,
	    HOUR, place, "backups", "marco", NULL }, out) != 1 ||
	    !logged(out, "damaged: its chunk") ||
	    stat("/mnt/marco", &sb) == 0 || !store_empty(store))
		bad |= 1 << 3;
	/*
	 * --check: the hour damaged; --damaged-ok: open, its bad chunk a
	 * hole, big named, hello whole; close takes it.
	 */
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--check", "--passwords", pf, place, "backups", "marco", NULL },
	    out) != 0 || !logged(out, "damaged: 1 chunks"))
		bad |= 1 << 8;
	if (run((const char *[]){ swmtool, "place", "open", PLACE_T,
	    "--damaged-ok", "--passwords", pf, "--store", store, HOUR, place,
	    "backups", "marco", NULL }, out) != 0 ||
	    !logged(out, "1 chunks damaged") ||
	    !logged(out, "damaged: /mnt/marco/place/big") ||
	    logged(out, "damaged: /mnt/marco/place/hello") ||
	    !logged("/mnt/marco/place/hello", "the home at nine") ||
	    run((const char *[]){ swmtool, "close", "marco", NULL }, out) !=
	    0 || stat("/mnt/marco", &sb) == 0 || !store_empty(store))
		bad |= 1 << 9;
	if (run((const char *[]){ swmtool, "place", "list", PLACE_T,
	    "--passwords", badpf, place, "backups", "marco", NULL }, out) !=
	    1 || !logged(out, "does not open with this password") ||
	    run((const char *[]){ swmtool, "place", "open", PLACE_T,
	    "--passwords", pf, "--store", store, "20261025T10Z", place,
	    "backups", "marco", NULL }, out) != 1 ||
	    !logged(out, "no copy of") || stat("/mnt/marco", &sb) == 0)
		bad |= 1 << 4;
	/* A store with no room for the copy: refused, nothing written. */
	{
		char	small[3 * PATH_MAX];

		(void)snprintf(small, sizeof(small), "%s/small", dir);
		if (mkdir(small, 0700) != 0 || mount("tmpfs", small, "tmpfs",
		    0, "size=4m") != 0 ||
		    run((const char *[]){ swmtool, "place", "open", PLACE_T,
		    "--passwords", pf, "--store", small, HOUR, place,
		    "backups", "marco", NULL }, out) != 1 ||
		    !logged(out, "the store has no room") ||
		    stat("/mnt/marco", &sb) == 0 || !store_empty(small))
			bad |= 1 << 5;
		(void)umount(small);
		(void)rmdir(small);
	}
	/* An orphan is no copy: never listed; a junk manifest, damaged. */
	if (orphans() != 0 || run((const char *[]){ swmtool, "place", "list",
	    PLACE_T, "--passwords", pf, place, "backups", "marco", NULL },
	    out) != 0 || !logged(out, HOUR) || logged(out, ORPHAN) ||
	    !logged(out, JUNK "  damaged"))
		bad |= 1 << 0;
	return (bad);
}

/*
 * swmtool place verb (list, or open of HOUR) on a network target, its
 * NIC tap1, an SMB share's account from account; into av.
 */
static const char *const *
net_argv(const char **av, const char *verb, int kind, const char *account,
    const char *where, const char *path)
{
	int	n = 0;

	av[n++] = swmtool;
	av[n++] = "place";
	av[n++] = verb;
	av[n++] = "--tree";
	av[n++] = tree;
	av[n++] = "--vmlog";
	av[n++] = vmlog;
	av[n++] = "--passwords";
	av[n++] = pf;
	if (strcmp(verb, "open") == 0) {
		av[n++] = "--store";
		av[n++] = store;
	}
	av[n++] = "--tap";
	av[n++] = NETPLACE_TAP1;
	av[n++] = "--ip";
	av[n++] = NETPLACE_IP1;
	if (kind == KEYS_PLACE_SMB) {
		av[n++] = "--account";
		av[n++] = account;
	}
	if (strcmp(verb, "open") == 0)
		av[n++] = HOUR;
	av[n++] = where;
	av[n++] = path;
	av[n++] = "marco";
	av[n] = NULL;
	return (av);
}

/* What swmtool said, indented, when a leg fails: its why is the clue. */
static void
said(const char *path)
{
	char	line[512];
	FILE	*f;

	if ((f = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL)
		printf("      | %s", line);
	(void)fclose(f);
}

/*
 * The same over a network target (kind), through tap1, in a mount
 * namespace of its own: list, open, close; SMB's with its account's
 * password from --account, and refused with a wrong one.
 */
static int
legs_net(int kind)
{
	struct stat	 sb;
	const char	*av[24], *where, *path;
	int		 bad = 0, fd;

	where = kind == KEYS_PLACE_NFS ? "nfs:" NETPLACE_SRV ":/" :
	    "smb://" NETPLACE_SMB_USER "@" NETPLACE_SRV "/place";
	path = kind == KEYS_PLACE_NFS ? "n" : "s";
	if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC |
	    MS_PRIVATE, NULL) != 0 || mount("tmpfs", "/mnt", "tmpfs",
	    MS_NOSUID, "mode=0755") != 0)
		return (0xff);
	if (run(net_argv(av, "list", kind, acctf, where, path), out) != 0 ||
	    !logged(out, HOUR)) {
		bad |= 1 << 0;
		said(out);
	}
	if (run(net_argv(av, "open", kind, acctf, where, path), out) != 0 ||
	    !logged("/mnt/marco/place/hello", "the home at nine") ||
	    (fd = open("/mnt/marco/place/x", O_WRONLY | O_CREAT, 0644)) >= 0 ||
	    errno != EROFS || !store_empty(store))
		bad |= 1 << 1;
	if (run((const char *[]){ swmtool, "close", "marco", NULL }, out) !=
	    0 || stat("/mnt/marco", &sb) == 0 || !store_empty(store))
		bad |= 1 << 2;
	if (kind == KEYS_PLACE_SMB && (run(net_argv(av, "list", kind,
	    badacctf, where, path), out) != 1 || logged(out, HOUR)))
		bad |= 1 << 3;
	return (bad);
}

static int
suite(int argc, char **argv)
{
	static const char *const	what[] = {
		"list: the copy's hour, from the place and the password alone; "
		"an orphan's data never listed, a manifest that does not open "
		"damaged",
		"open: restored, checked, the home's file at /mnt/marco/place, "
		"read-only, its file in the store unlinked",
		"close: unmounted, unmapped, the restored copy gone",
		"damaged: a byte changed on the place, refused, the chunk "
		"named, nothing left",
		"refused: a wrong password; an hour with no copy",
		"room: a store with no room for the copy, refused, nothing "
		"written",
		"beside: the copy at /mnt/marco/place beside an open; again "
		"refused; close takes both; the store names nothing",
		"uuid: a disk of two file systems: --uuid names the place's",
		"check: list --check, whole: checked; a byte changed: the hour "
		"damaged, its chunks counted",
		"damaged-ok: open --damaged-ok: the bad chunk a hole, the file "
		"in it named and no other, the rest read; close takes it",
	};
	static const char *const	net[] = {
		"list: the copy's hour, off the network target",
		"open: restored off it, checked, the home's file at "
		"/mnt/marco/place, read-only",
		"close: unmounted, unmapped, the restored copy gone",
		"refused: the share's account with a wrong password",
	};
	struct netplace	 np = { .pid = -1 };
	int		 kind, k;
	char		 self[PATH_MAX], exe[PATH_MAX], oout[3 * PATH_MAX];
	char		*bin;
	const char	*strict;
	pid_t		 pid, slow;
	time_t		 t0 = 0;
	ssize_t		 n;
	size_t		 i;
	int		 st;

	if (strcmp(basename(argv[0]), "swm-vmm") == 0)
		return (fake_vmm());
	printf("swmtool place list and open, for real:\n");
	tally_unplanned();
	if (argc != 2) {
		fprintf(stderr, "usage: test_place_tool tree\n");
		return (1);
	}
	tree = argv[1];
	if (geteuid() != 0 || access("/dev/kvm", R_OK | W_OK) != 0 ||
	    access("/dev/mapper/control", F_OK) != 0 ||
	    run((const char *[]){ "mkfs.xfs", "-V", NULL }, NULL) != 0)
		tally_skip("needs root, /dev/kvm, device-mapper and mkfs.xfs");
	(void)snprintf(self, sizeof(self), "%s", argv[0]);
	bin = dirname(self);
	/* swmtool built with the TEST key, beside this test: its --tree. */
	(void)snprintf(swmtool, sizeof(swmtool), "%s/swmtool-test", bin);
	(void)snprintf(dir, sizeof(dir), "%s/place-tool.XXXXXX", bin);
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	e2e_state_rig(dir);
	(void)snprintf(place, sizeof(place), "%s/place.img", dir);
	(void)snprintf(home, sizeof(home), "%s/home.img", dir);
	(void)snprintf(store, sizeof(store), "%s/store", dir);
	(void)snprintf(pf, sizeof(pf), "%s/pw", dir);
	(void)snprintf(badpf, sizeof(badpf), "%s/badpw", dir);
	(void)snprintf(vmlog, sizeof(vmlog), "%s/vm.log", dir);
	(void)snprintf(mnt, sizeof(mnt), "%s/mnt", dir);
	(void)snprintf(out, sizeof(out), "%s/out", dir);
	(void)snprintf(acctf, sizeof(acctf), "%s/acctf", dir);
	(void)snprintf(badacctf, sizeof(badacctf), "%s/badacctf", dir);
	(void)snprintf(two, sizeof(two), "%s/two.img", dir);
	memset(homekey, 0x6b, sizeof(homekey));
	if (mkdir(store, 0700) != 0 ||
	    put(pf, "marco pw\n", 0600) != 0 ||
	    put(badpf, "marco nope\n", 0600) != 0 ||
	    put(acctf, NETPLACE_SMB_USER " " NETPLACE_SMB_PASS "\n", 0600) !=
	    0 || put(badacctf, NETPLACE_SMB_USER " nope\n", 0600) != 0 ||
	    make_place() != 0 ||
	    make_home("the home at nine\n") != 0) {
		tally_check(0, "rig: the place, the home image, the passwords");
		goto clean;
	}
	tally_check(copy_home(KEYS_PLACE_USB) == 0,
	    "rig: the home copied to the place, its "
	    "header, its manifest");
	if (tally_failed() > 0)
		goto clean;
	tally_check(jailed, "the VMM: BACKUP_UID, no group, no new privileges");
	tally_check(make_two() == 0,
	    "rig: a disk of two file systems, the place's "
	    "XFS the second");
	tally_check(knobs() == 0,
	    "--tree and --vmlog: a TEST build's alone; the "
	    "environment names no tree");
	/*
	 * The slow leg runs beside the others, its job's end minutes off;
	 * PLACE_TOOL_SLOW=0 passes it over.
	 */
	slow = 0;
	if ((strict = getenv("PLACE_TOOL_SLOW")) != NULL &&
	    strcmp(strict, "0") == 0) {
		tally_skip_note(1, "slow: PLACE_TOOL_SLOW=0");
	} else if ((n = readlink("/proc/self/exe", exe, sizeof(exe) - 1)) <=
	    0 || (exe[n] = '\0', slow = slow_start(exe, &t0)) < 0) {
		tally_check(0, "slow: the fake tree, its VM beating forever");
		goto clean;
	}
	if ((pid = fork()) == 0)
		_exit(legs());
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		st = 0xff << 8;
	for (i = 0; i < sizeof(what) / sizeof(what[0]); i++)
		tally_check((WEXITSTATUS(st) & (1 << i)) == 0, "%s", what[i]);
	tally_check(tap_legs() == 0,
	    "tap: one not there refused, none made; an "
	    "--ip outside 100.64/10 refused; a comma in the password said");
	/* The network targets: the server VM made once (netplace-vm). */
	if ((k = netplace_up(&np, dir, tree)) > 0) {
		tally_skip_note(9, "no NFS and Samba server VM (make -C "
		    "regress netplace-vm)");
	} else if (k < 0)
		tally_check(0, "net: the test's network and its server up");
	for (kind = KEYS_PLACE_NFS; k == 0 && kind <= KEYS_PLACE_SMB;
	    kind++) {
		char	w[160];
		const char *t = kind == KEYS_PLACE_NFS ? "nfs" : "smb";

		(void)snprintf(w, sizeof(w), "%s: rig: the home copied to the "
		    "target, its header, its manifest", t);
		tally_check(copy_home(kind) == 0, "%s", w);
		if (tally_failed() > 0)
			break;
		if ((pid = fork()) == 0)
			_exit(legs_net(kind));
		if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
			st = 0xff << 8;
		for (i = 0; i < sizeof(net) / sizeof(net[0]) - (kind ==
		    KEYS_PLACE_NFS); i++) {
			(void)snprintf(w, sizeof(w), "%s: %s", t, net[i]);
			tally_check((WEXITSTATUS(st) & (1 << i)) == 0, "%s", w);
		}
	}
	netplace_stop(&np, 0);
	if (slow > 0)
		tally_check(slow_end(slow, t0) == 0,
		    "slow: a VM that beats forever: "
		    "place list ends at its job's end, said");
	if (tally_failed() > 0)
		printf("  (swmtool's last output: %s; the VMs' log: %s)\n", out,
		    vmlog);
clean:
	if (tally_failed() == 0) {
		(void)unlink(place);
		(void)unlink(two);
		(void)unlink(home);
		(void)unlink(pf);
		(void)unlink(badpf);
		(void)unlink(acctf);
		(void)unlink(badacctf);
		(void)unlink(np.img);
		(void)unlink(np.log);
		(void)unlink(np.exp);
		(void)unlink(vmlog);
		(void)unlink(out);
		(void)snprintf(oout, sizeof(oout), "%s.open", out);
		(void)unlink(oout);
		(void)rmdir(store);
		fake_rm();
		(void)rmdir(dir);
	}
	return (tally_done());
}

int
main(int argc, char **argv)
{
	return (e2e_watch("test_place_tool", WATCHDOG_S, suite, argc, argv));
}
