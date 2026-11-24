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
 * installer/provision.c, the one provisioner, run for real and read back
 * the way the stub and the dom0 read it.  Every refusal is asserted by
 * its reason (stderr), with nothing made and the signals as they were.
 *
 * Without root: a stick-shaped install (A/B marco+marcob with a home, a
 * decoy, a rescue with a home) is provisioned with no swmdata, then
 *   - every bad input is refused before anything is made: the release
 *     key, the worlds and slots, each credential rule (empty, too long,
 *     non-ASCII, a control byte, DEL; one character is taken;
 *     provision_pass_ok, the installer's ask-again, the same password
 *     rule), a username twice, a boot image that is missing, too short,
 *     too large for the stub or not signed by the release key, one signed
 *     for another architecture or handoff version, a config
 *     the stub would refuse, the images (too many, no swmdata, no such
 *     world, a home the world lacks, a label the monitor would not key
 *     by, one label twice, a size under the floor or not whole 4096-byte
 *     sectors, a fill of no words, of "" or of too many), the swmdata (a
 *     link, relative, missing, a directory), the ESP (missing, a link,
 *     holding a keys.wrap or a link of that name);
 *   - a failure to lock the keys' pages (RLIMIT_MEMLOCK 0) makes nothing;
 *   - the ESP holds exactly keys.wrap and the blobs, all 0600;
 *   - each credential unwraps keys.wrap, the A/B slots to one master, the
 *     worlds to their own; a wrong password does not;
 *   - each slot's boot blob holds its signed image, the signature good;
 *     each config blob parses to its slot's hostname and names the digest
 *     of its boot image's header;
 *   - every world's disk blob holds one non-zero disk key (D1); the homes
 *     hold two different keys, the decoy has none;
 *   - the edges are accepted: eight slots as four A/B worlds, eight worlds
 *     with homes (the most blobs), the longest username and password, an
 *     empty username, a password of exactly 8, a fill of the most words;
 *   - a backup with no backup disk or home image is refused; a world's
 *     backup place laid as F11's p makes one (provision_place_make,
 *     _put): h1 and h0 in the session's directory, slot A's password
 *     opening them to the home's key and label, the session's record in
 *     the store's tt/ naming usb:<uuid>/<session>, its header and screen
 *     hash, the install's time; laid twice, refused, the headers kept.
 * As root: swmdata and images, then
 *   - with /tmp on a disk, an install leaves it empty and no key open (a
 *     key reaches cryptsetup only in a locked memfd);
 *   - each failure -- no room for swmdata's data area, no room for its
 *     xfs, a mapping of its name provision did not open (left alone), a
 *     fill that fails, one that leaves a mount, one that leaves a process
 *     (gone once the process is), a keys.wrap planted before the commit, a
 *     block device in use, an image whose time cannot be set -- is refused
 *     for its reason, removes every blob, and leaves no key, mapping or
 *     mount;
 *   - the install on a block device (a loop, as the installer's partition)
 *     leaves no key, mapping or mount; swmdata is LUKS2 and xfs
 *     labelled swmdata, only the disk key opens it, its store is root's
 *     0755 and holds the five images 0600, none labelled;
 *   - each root opens the dom0 way with keys_data_key(master, its label),
 *     each home with the key its home blob holds: xfs, 4096-byte sector,
 *     XAGF one sector in; another image's key does not open it; a label of
 *     SESSION_IMAGE_LABEL_MAX is taken;
 *   - each image filled is counted on stdout first, one line, never named,
 *     before its fill says anything (each fill here says it ran);
 *   - each fill laid what it wrote and only that: a mark, a home the
 *     session uid's 0700, its words in order with the mount last, the
 *     mounts it saw (swmdata noexec,nosuid,nodev; the image nosuid,nodev)
 *     and a program run from the image; an unfilled image is empty;
 *   - a swmdata with no images is formatted, its store made and empty;
 *   - no loop device is left on the test's files.
 * `make check` runs the first part and SKIPs the second; `make check-root`
 * runs both under FAIL_ON_SKIP=1.
 */

#include "installer/provision.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/mon_place.h"	/* place_rec_load, PLACE_REC */
#include "lib/libsession/mon_points.h"	/* POINTS_STORE_DIR */
#include "lib/libsession/session.h"
#include "kernels_fixture.h"
#include "tally.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>

#include <linux/filter.h>
#include <linux/fs.h>		/* FICLONE */
#include <linux/loop.h>
#include <linux/magic.h>
#include <linux/seccomp.h>

#include <err.h>
#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char	*tcase;		/* the case under test */

#define TEST(name)	(tcase = (name))
#define PASS()		tally_pass("%s", tcase)
#define FAILM(m)	tally_fail("%s: %s", tcase, (m))
#define SKIPM(m)	tally_skip_note(1, "%s: %s", tcase, (m))

/* xfs refuses a filesystem under 300 MiB; the LUKS2 header takes 16 more. */
#define IMG_BYTES	(320ULL * 1024 * 1024)
/* Room for the LUKS2 header and a 4 MiB data area xfs will not take. */
#define SMALL_BYTES	(20ULL * 1024 * 1024)
/* swmdata: xfs's 300 MiB floor, and room for the thin images and headers. */
#define SWMDATA_BYTES	(2ULL * 1024 * 1024 * 1024)
/* The install time every test install gives (whole, even seconds). */
#define TEST_STAMP	1790000000
/* The session uid a home's fill hands the home to. */
/* Polling the kernel's deferred removals: up to 10 s, 10 ms apart. */
#define POLL_TRIES	1000
#define POLL_USEC	10000
#define HOME_UID	500001U
#define HOME_UID_STR	"500001"

/*
 * The fills.  Each is given its image's mount path as its last word: $0
 * to a one-word sh -c script.  nofill and emptyfill are refused.  The
 * fills of the install with images say they ran (FILL_RAN) on stdout.
 */
#define FILL_RAN	"fill ran: "
static const char *const nofill[] = { NULL };
static const char *const emptyfill[] = { "", NULL };
static const char *const falsefill[] = { "false", NULL };
static const char *const markfill[] = { "sh", "-c",
    "echo filled > \"$0\"/mark && echo '" FILL_RAN "mark'", NULL };
/* A home's: the session uid's, 0700. */
static const char *const homefill[] = { "sh", "-c",
    "chown " HOME_UID_STR ":" HOME_UID_STR " \"$0\" && chmod 0700 \"$0\" "
    "&& echo '" FILL_RAN "home'", NULL };
/* Leaves a mount in the image: its unmount is busy. */
static const char *const mountfill[] = { "sh", "-c",
    "mkdir \"$0\"/sub && mount -t tmpfs none \"$0\"/sub", NULL };
/* Unmounts its own image: provision finds no mount there, and is done. */
static const char *const umountfill[] = { "umount", NULL };
/* Unmounts it and removes the mount point: the unmount itself fails. */
static const char *const rmmntfill[] = { "sh", "-c",
    "umount \"$0\" && rmdir \"$0\"", NULL };
/*
 * Leaves a process in the image, blocked on the FIFO it is given as $0
 * (its [3]) until the test writes to it.
 */
static const char *lingerfill[] = { "sh", "-c",
    "cd \"$1\" && { read x < \"$0\" & }", NULL, NULL };
/*
 * Removes image $0 from swmdata's store, which it finds in its mounts: the
 * store's one time cannot be set on it, after every fill has run.
 */
static const char *unstampfill[] = { "sh", "-c",
    "for m in $(awk '$5 ~ \"^/tmp/.swmmnt\" { print $5 }' "
    "/proc/self/mountinfo); do rm -f \"$m/images/$0\"; done", NULL, NULL };
/* Signals provision (its parent) with SIGQUIT while it holds signals. */
static const char *const quitfill[] = { "sh", "-c", "kill -QUIT $PPID",
    NULL };
/*
 * The mounts it sees, and a program run from the image: the image is not
 * noexec.
 */
static const char *const flagsfill[] = { "sh", "-c",
    "grep ' /tmp/.swmmnt' /proc/self/mountinfo > \"$0\"/mounts && "
    "cp /bin/sh \"$0\"/x && \"$0\"/x -c 'echo ran > \"$0\"/ran' \"$0\" && "
    "echo '" FILL_RAN "flags'", NULL };
/*
 * PROVISION_FILL_ARGS_MAX words: sh -c, the script and w3..w31, so the
 * mount is $29.  It writes its words down, one a line.
 */
static const char *const argvfill[PROVISION_FILL_ARGS_MAX + 1] = {
    "sh", "-c", "printf '%s\\n' \"$0\" \"$@\" > \"${29}\"/argv && "
    "echo '" FILL_RAN "argv'",
    "w3", "w4", "w5", "w6", "w7", "w8", "w9", "w10", "w11", "w12", "w13",
    "w14", "w15", "w16", "w17", "w18", "w19", "w20", "w21", "w22", "w23",
    "w24", "w25", "w26", "w27", "w28", "w29", "w30", "w31", NULL };
/* Plants a keys.wrap in the ESP it is given as $0 (its [3]). */
static const char *wrapfill[] = { "sh", "-c", "touch \"$0\"/keys.wrap",
    NULL, NULL };
/*
 * A world's kernel store: swmtool-test, built with the TEST kernel key,
 * lays the kernels at its [3] (kernels_fixture).
 */
static const char *kernfill[] = { SWMTOOL_TEST, "fill", "kernels", NULL,
    NULL };


/* The xfs superblock: magic at 0, sb_sectsize (be16) at 102. */
#define XFS_SB_SECTSIZE_OFF	102
/* The dm-crypt sector. */
#define XFS_SECTSIZE_WANT	PROVISION_SECTOR_BYTES

/* The stick's slots: world, user, password, hostname. */
#define NSLOT	4
static const struct {
	size_t		 world;
	const char	*user;
	const char	*pass;
	const char	*host;
} slots[NSLOT] = {
	{ 0, "marco", "banana12", "ab-a" },
	{ 0, "marcob", "cherry12", "ab-b" },
	{ 1, "decoy", "decoy123", "decoy" },
	{ 2, "rescue", "rescue12", "rescue" },
};
#define NWORLD	3
static const int	world_home[NWORLD] = { 1, 0, 1 };

static char		 dir[] = "/var/tmp/provision-test.XXXXXX";
static int		 mounts_before, swm_mounts_before;
static int		 dump_want;
static uint8_t		 pk[KEYS_SIGN_PK_LEN], sk[KEYS_SIGN_SK_LEN];
static uint8_t		*signed_img[NSLOT];
static size_t		 signed_len[NSLOT];
/* A slot image bigger than the rest: its blob is the one write that fails. */
static uint8_t		*signed_big;
static size_t		 signed_biglen;
/* Signed right, for another architecture, and for another handoff. */
static uint8_t		*signed_arch, *signed_hand;
static size_t		 signed_archlen, signed_handlen;

static int
mode_is(const char *path, mode_t want)
{
	struct stat	sb;

	return (lstat(path, &sb) == 0 && (sb.st_mode & 07777) == want);
}

/* Entries in dirpath whose name starts with prefix ("" all); -1 on error. */
static int
count_prefix(const char *dirpath, const char *prefix)
{
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if ((d = opendir(dirpath)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.' &&
		    strncmp(de->d_name, prefix, strlen(prefix)) == 0)
			n++;
	(void)closedir(d);
	return (n);
}

/* Every entry of dirpath has mode want. */
static int
all_mode(const char *dirpath, mode_t want)
{
	DIR		*d;
	struct dirent	*de;
	char		 p[512];
	int		 ok = 1;

	if ((d = opendir(dirpath)) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", dirpath, de->d_name);
		if (!mode_is(p, want))
			ok = 0;
	}
	(void)closedir(d);
	return (ok);
}

/*
 * provision's own files in /tmp, which count_prefix skips: its mount
 * points (".swmmnt").  -1 on error.
 */
static int
count_tmp(const char *prefix)
{
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if ((d = opendir("/tmp")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, prefix, strlen(prefix)) == 0)
			n++;
	(void)closedir(d);
	return (n);
}

/*
 * No key is left: provision holds a volume key only in a memfd
 * ("swmkey"), so none may still be open in this process once it returns.
 */
static int
keys_gone(void)
{
	char		 path[300], link[128];
	struct dirent	*de;
	DIR		*d;
	ssize_t		 n;
	int		 gone = 1;

	if ((d = opendir("/proc/self/fd")) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		(void)snprintf(path, sizeof(path), "/proc/self/fd/%s",
		    de->d_name);
		if ((n = readlink(path, link, sizeof(link) - 1)) > 0) {
			link[n] = '\0';
			if (strncmp(link, "/memfd:swmkey", 13) == 0)
				gone = 0;
		}
	}
	(void)closedir(d);
	return (gone);
}

/*
 * The dm devices whose name starts with prefix (exact: is prefix), going
 * by the kernel (/sys/block/dm-N/dm/name), not by device nodes; -1 on
 * error.
 */
static int
dm_count(const char *prefix, int exact)
{
	char		 p[512], name[128];
	FILE		*f;
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if ((d = opendir("/sys/block")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "dm-", 3) != 0)
			continue;
		(void)snprintf(p, sizeof(p), "/sys/block/%s/dm/name",
		    de->d_name);
		if ((f = fopen(p, "r")) == NULL)
			continue;
		if (fgets(name, sizeof(name), f) != NULL) {
			name[strcspn(name, "\n")] = '\0';
			if (exact ? strcmp(name, prefix) == 0 :
			    strncmp(name, prefix, strlen(prefix)) == 0)
				n++;
		}
		(void)fclose(f);
	}
	(void)closedir(d);
	return (n);
}

/* Mounts at /tmp/.swmmnt* in the mount table; -1 on error. */
static int
count_swm_mounts(void)
{
	FILE	*f;
	char	*line = NULL;
	size_t	 cap = 0;
	int	 n = 0;

	if ((f = fopen("/proc/self/mountinfo", "r")) == NULL)
		return (-1);
	while (getline(&line, &cap, f) > 0)
		if (strstr(line, " /tmp/.swmmnt") != NULL)
			n++;
	free(line);
	(void)fclose(f);
	return (n);
}

/*
 * Nothing provision maps or mounts is left: no dm device named
 * swmdata-<pid> or swmimg-<pid>-* (the names provision gives, running as
 * pid), and no more .swmmnt mounts or directories than at the start.
 */
static int
nothing_left_of(pid_t pid)
{
	char	pre[64];

	(void)snprintf(pre, sizeof(pre), "swmimg-%ld-", (long)pid);
	if (dm_count(pre, 0) != 0)
		return (0);
	(void)snprintf(pre, sizeof(pre), "swmdata-%ld", (long)pid);
	return (dm_count(pre, 1) == 0 &&
	    count_swm_mounts() == swm_mounts_before &&
	    count_tmp(".swmmnt") == mounts_before);
}

/* nothing_left_of this process: provision ran in it. */
static int
nothing_left(void)
{
	return (nothing_left_of(getpid()));
}

/*
 * udevadm settle: each uevent udevd has queued, handled.  udevd's probe
 * of a loop device just bound holds it open; a LOOP_CLR_FD then (ours,
 * or a mount's autoclear) only marks it, and the kernel unbinds it at
 * the probe's last close.  A box with no udevadm has no udevd and no
 * probe.  0, or -1: settle failed or timed out.
 */
static int
settle(void)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) < 0)
		return (-1);
	if (pid == 0) {
		execlp("udevadm", "udevadm", "settle", "--timeout=30",
		    (char *)NULL);
		_exit(errno == ENOENT ? 0 : 127);
	}
	if (waitpid(pid, &st, 0) != pid)
		return (-1);
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * No loop device is backed by a file under dir or a provision mount,
 * once udevd's probes have closed them (settle).
 */
static int
no_loops(void)
{
	char		 p[512], back[1024];
	FILE		*f;
	DIR		*d;
	struct dirent	*de;
	int		 left = 0;

	if (settle() != 0)
		return (0);
	if ((d = opendir("/sys/block")) == NULL)
		return (0);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "loop", 4) != 0)
			continue;
		(void)snprintf(p, sizeof(p), "/sys/block/%s/loop/backing_file",
		    de->d_name);
		if ((f = fopen(p, "r")) == NULL)
			continue;
		/* swmdata on a test file, or an image in a provision mount. */
		if (fgets(back, sizeof(back), f) != NULL &&
		    (strncmp(back, dir, strlen(dir)) == 0 ||
		    strncmp(back, "/tmp/.swmmnt", 12) == 0))
			left = 1;
		(void)fclose(f);
	}
	(void)closedir(d);
	return (!left);
}

/*
 * file on a free loop device, its path into dev: the block device the
 * installer hands provision.  The loop fd, held (not exclusively) until
 * loop_detach, or -1.
 */
static int
loop_attach(const char *file, char *dev, size_t cap)
{
	int	cfd, lfd = -1, ffd = -1, nr;

	if ((cfd = open("/dev/loop-control", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	nr = ioctl(cfd, LOOP_CTL_GET_FREE);
	(void)close(cfd);
	if (nr < 0)
		return (-1);
	(void)snprintf(dev, cap, "/dev/loop%d", nr);
	if ((lfd = open(dev, O_RDWR | O_CLOEXEC)) < 0 ||
	    (ffd = open(file, O_RDWR | O_CLOEXEC)) < 0 ||
	    ioctl(lfd, LOOP_SET_FD, ffd) != 0) {
		if (lfd >= 0)
			(void)close(lfd);
		if (ffd >= 0)
			(void)close(ffd);
		return (-1);
	}
	(void)close(ffd);
	return (lfd);
}

static void
loop_detach(int lfd)
{
	(void)fsync(lfd);
	(void)ioctl(lfd, LOOP_CLR_FD, 0);
	(void)close(lfd);
}

/*
 * From here on, mount(2) with exactly flags fails EPERM in this process
 * and its children: provision's own mounts of swmdata (noexec, nosuid,
 * nodev) or an image (nosuid, nodev), told apart by their flags, which
 * cryptsetup, mkfs.xfs and the fills never pass.  Root needs no
 * no_new_privs.  The flags are the low word of args[3] (little-endian).
 * 0, or -1.
 */
static int
deny_mount(unsigned int flags)
{
	struct sock_filter	f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		    offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_mount, 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		    offsetof(struct seccomp_data, args[3])),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, flags, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog	prog = { sizeof(f) / sizeof(f[0]), f };

	return (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog));
}

/*
 * Open img the dom0 way with key -- the mapping in dc, its node at
 * dir/<name>.node -- and mount its xfs at dir/<name>.mnt, into mnt.  0, or
 * -1 with nothing left.
 */
static int
dom0_mount(const char *img, const uint8_t key[KEYS_DATA_KEY_LEN],
    const char *name, struct dmcrypt *dc, char *mnt, size_t cap)
{
	char	node[512];
	int	fd;

	(void)snprintf(node, sizeof(node), "%s/%s.node", dir, name);
	(void)snprintf(mnt, cap, "%s/%s.mnt", dir, name);
	if ((mkdir(mnt, 0700) != 0 && errno != EEXIST) ||
	    (fd = open(img, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return (-1);
	if (dmcrypt_open(fd, key, KEYS_DATA_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, dc) != 0)
		return (-1);
	if (mount(dc->node, mnt, "xfs", 0, NULL) != 0) {
		(void)dmcrypt_close(dc);
		return (-1);
	}
	return (0);
}

static void
dom0_umount(const char *mnt, struct dmcrypt *dc)
{
	if (umount(mnt) != 0)
		perror("umount");
	(void)dmcrypt_close(dc);
}


/* A whole file into a malloc'd buffer; NULL if it cannot be read. */
static uint8_t *
slurp(const char *path, size_t *len)
{
	struct stat	 sb;
	uint8_t		*buf;
	int		 fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (NULL);
	if (fstat(fd, &sb) != 0 || (buf = malloc((size_t)sb.st_size +
	    1)) == NULL) {
		(void)close(fd);
		return (NULL);
	}
	if (read(fd, buf, (size_t)sb.st_size) != (ssize_t)sb.st_size) {
		free(buf);
		(void)close(fd);
		return (NULL);
	}
	(void)close(fd);
	*len = (size_t)sb.st_size;
	return (buf);
}

/* The file at path holds exactly want. */
static int
holds(const char *path, const char *want)
{
	uint8_t	*b;
	size_t	 n;
	int	 ok;

	if ((b = slurp(path, &n)) == NULL)
		return (0);
	ok = n == strlen(want) && memcmp(b, want, n) == 0;
	free(b);
	return (ok);
}

/* Unwrap <esp>/keys.wrap; 0 and master filled, or -1. */
static int
unwrap(const char *esp, const char *user, const char *pass,
    uint8_t master[KEYS_MASTER_LEN])
{
	struct keys_wrap	 kw;
	uint8_t			*buf;
	char			 p[512];
	size_t			 len;
	int			 rc = -1;

	memset(master, 0, KEYS_MASTER_LEN);
	(void)snprintf(p, sizeof(p), "%s/%s", esp, PROVISION_WRAP_NAME);
	if ((buf = slurp(p, &len)) == NULL)
		return (-1);
	if (keys_deserialize(&kw, buf, len) == 0 &&
	    keys_unwrap(&kw, user, pass, master) >= 0)
		rc = 0;
	explicit_bzero(&kw, sizeof(kw));
	free(buf);
	return (rc);
}

/*
 * Open the blob of kind (for user) under master, as the stub does; the
 * plaintext is copied to out (cap bytes), its length returned, -1 if the
 * blob is missing or does not open.
 */
static ssize_t
open_blob(const char *esp, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, uint8_t *out, size_t cap)
{
	char	 name[KEYS_BLOB_NAME_LEN + 1], p[512];
	uint8_t	*blob, *pt;
	size_t	 len, ptlen;
	ssize_t	 rc = -1;

	if (keys_blob_name(master, kind, user, name) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", esp, name);
	if ((blob = slurp(p, &len)) == NULL)
		return (-1);
	if (keys_blob_open(master, name, blob, len, &pt, &ptlen) == 0 &&
	    ptlen <= cap) {
		memcpy(out, pt, ptlen);
		rc = (ssize_t)ptlen;
	}
	explicit_bzero(blob, len);
	free(blob);
	return (rc);
}

/*
 * As provision found them: none of SIGINT, SIGTERM, SIGHUP, SIGQUIT
 * blocked, SIGPIPE at its default, the process as dumpable as it was
 * (dump_want: a drop to another uid makes it not).
 */
static int
signals_default(void)
{
	struct sigaction	sa;
	sigset_t		set;

	return (sigprocmask(SIG_BLOCK, NULL, &set) == 0 &&
	    sigismember(&set, SIGINT) == 0 &&
	    sigismember(&set, SIGTERM) == 0 &&
	    sigismember(&set, SIGHUP) == 0 &&
	    sigismember(&set, SIGQUIT) == 0 &&
	    sigaction(SIGPIPE, NULL, &sa) == 0 && sa.sa_handler == SIG_DFL &&
	    prctl(PR_GET_DUMPABLE) == dump_want);
}

/*
 * Open img the dom0 way with vkey and report whether the plaintext is the
 * xfs provision laid: the "XFSB" magic, an sb_sectsize of 4096, and the AG
 * free-space header "XAGF" at that byte offset (bytes past the first 512
 * decrypt only at the XTS sector size dmcrypt.c maps with).  1 xfs, 0 not,
 * -1 the mapping itself failed.
 */
static int
open_is_xfs(const char *img, const uint8_t vkey[KEYS_DATA_KEY_LEN])
{
	struct dmcrypt	dc;
	uint8_t		sb[512], agf[4];
	char		node[512];
	unsigned int	sectsize;
	int		fd, nfd, rc = -1;

	(void)snprintf(node, sizeof(node), "%s/node", dir);
	if ((fd = open(img, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return (-1);
	if (dmcrypt_open(fd, vkey, KEYS_DATA_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, &dc) != 0)
		return (-1);
	if ((nfd = open(dc.node, O_RDONLY | O_CLOEXEC)) >= 0) {
		rc = 0;
		if (pread(nfd, sb, sizeof(sb), 0) == (ssize_t)sizeof(sb) &&
		    memcmp(sb, "XFSB", 4) == 0) {
			sectsize = (unsigned int)sb[XFS_SB_SECTSIZE_OFF] << 8 |
			    sb[XFS_SB_SECTSIZE_OFF + 1];
			if (sectsize == XFS_SECTSIZE_WANT &&
			    pread(nfd, agf, sizeof(agf), (off_t)sectsize) ==
			    (ssize_t)sizeof(agf) && memcmp(agf, "XAGF", 4) == 0)
				rc = 1;
		}
		(void)close(nfd);
	}
	(void)dmcrypt_close(&dc);
	return (rc);
}

/*
 * A writable copy of password s: provision wipes each slot's password in
 * place once keys.wrap is built.  A ring, so a world's slots each get one.
 */
static char *
pw(const char *s)
{
	static char	ring[32][KEYS_WORLD_PASS_MAX + 2];
	static size_t	next;
	char		*b = ring[next++ % 32];

	(void)snprintf(b, sizeof(ring[0]), "%s", s);
	return (b);
}

/* The stick's worlds, each slot with its signed image and config. */
static void
stick(struct prov_world w[NWORLD])
{
	size_t	i;

	memset(w, 0, NWORLD * sizeof(*w));
	for (i = 0; i < NSLOT; i++) {
		struct prov_slot	*s = &w[slots[i].world].slot[
					    w[slots[i].world].nslot++];
		static const char	 conf[] = "session_default = host\n";

		s->user = slots[i].user;
		s->pass = pw(slots[i].pass);
		s->image = signed_img[i];
		s->imagelen = signed_len[i];
		s->config.f[KEYS_CONFIG_CONF] = (const uint8_t *)conf;
		s->config.len[KEYS_CONFIG_CONF] = sizeof(conf) - 1;
		s->config.f[KEYS_CONFIG_FSTAB] = (const uint8_t *)"";
		s->config.len[KEYS_CONFIG_FSTAB] = 0;
		s->config.f[KEYS_CONFIG_HOST] = (const uint8_t *)slots[i].host;
		s->config.len[KEYS_CONFIG_HOST] = strlen(slots[i].host);
	}
	for (i = 0; i < NWORLD; i++)
		w[i].home = world_home[i];
}

/* An install of the worlds w (n of them) to esp, with no images. */
static struct prov_install
install_of(const char *esp, const struct prov_world *w, size_t n)
{
	struct prov_install	in;

	memset(&in, 0, sizeof(in));
	in.release_pk = pk;
	in.esp = esp;
	in.worlds = w;
	in.nworld = n;
	in.stamp.tv_sec = TEST_STAMP;
	return (in);
}

/*
 * provision wipes each slot's password in place; a test that installs
 * more than once with the same worlds puts the stick's passwords back
 * first (a slot of another user is left as it is).
 */
static void
rearm(const struct prov_install *in)
{
	size_t	w, i, k;

	for (w = 0; w < in->nworld; w++)
		for (i = 0; i < in->worlds[w].nslot; i++)
			for (k = 0; k < NSLOT; k++)
				if (in->worlds[w].slot[i].pass != NULL &&
				    in->worlds[w].slot[i].user != NULL &&
				    strcmp(in->worlds[w].slot[i].user,
				    slots[k].user) == 0)
					(void)snprintf(
					    in->worlds[w].slot[i].pass,
					    KEYS_WORLD_PASS_MAX + 2, "%s",
					    slots[k].pass);
}


/*
 * What the last provision_out wrote to stdout: its progress lines, one
 * per image filled, and the fills' and the tools' own words.  Kept out of
 * the report.
 */
static char		 progress[16384];

/*
 * The whole of fd, from its start, into buf and a NUL: 0, or -1 said when
 * it is unreadable or more than buf holds -- never cut short.
 */
static int
caught_all(int fd, char *buf, size_t cap)
{
	struct stat	sb;
	ssize_t		n;

	buf[0] = '\0';
	if (fstat(fd, &sb) != 0 || sb.st_size < 0 ||
	    (size_t)sb.st_size >= cap ||
	    (n = pread(fd, buf, (size_t)sb.st_size, 0)) != sb.st_size) {
		fprintf(stderr, "    what was caught is unreadable, or over "
		    "%zu bytes\n", cap - 1);
		return (-1);
	}
	buf[n] = '\0';
	return (0);
}

/*
 * Run f(in) with the stream sfd (STDOUT_FILENO or STDERR_FILENO, flushing
 * fp) sent to a file, into buf (caught_all).  f's return; -2 when the
 * stream could not be sent there or caught whole.
 */
static int
caught_to(int (*f)(const struct prov_install *),
    const struct prov_install *in, int sfd, FILE *fp, char *buf, size_t cap)
{
	char	tmpf[] = "/tmp/provision-caught.XXXXXX";
	int	fd, saved, rc;

	buf[0] = '\0';
	if ((fd = mkstemp(tmpf)) < 0)
		return (-2);
	(void)unlink(tmpf);
	(void)fflush(fp);
	if ((saved = dup(sfd)) < 0 || dup2(fd, sfd) < 0) {
		warn("dup");
		if (saved >= 0)
			(void)close(saved);
		(void)close(fd);
		return (-2);
	}
	rc = f(in);
	(void)fflush(fp);
	if (dup2(saved, sfd) < 0)
		err(1, "dup2: the test's own stream back");
	(void)close(saved);
	if (caught_all(fd, buf, cap) != 0)
		rc = -2;
	(void)close(fd);
	return (rc);
}

/*
 * provision(in) as the install runs it, its steps on a screen
 * (step_begin), the steps' lines on stderr sent with stdout: one stream,
 * the order they were said in.
 */
static int
provision_steps(const struct prov_install *in)
{
	int	saved, rc;

	(void)fflush(stderr);
	if ((saved = dup(STDERR_FILENO)) < 0 ||
	    dup2(STDOUT_FILENO, STDERR_FILENO) < 0)
		err(1, "dup: stderr to stdout");
	step_begin();
	rc = provision(in);
	step_end(rc == 0);
	(void)fflush(stderr);
	if (dup2(saved, STDERR_FILENO) < 0)
		err(1, "dup2: the test's own stderr back");
	(void)close(saved);
	return (rc);
}

/* provision(in), its stdout and steps caught whole in progress. */
static int
provision_out(const struct prov_install *in)
{
	return (caught_to(provision_steps, in, STDOUT_FILENO, stdout,
	    progress, sizeof(progress)));
}

/*
 * The lines of progress that say an image is filled, or that its fill
 * ran, in order.
 */
static void
filling_of(char *out, size_t cap)
{
	const char	*l, *e;
	size_t		 len, off = 0;

	out[0] = '\0';
	for (l = progress; *l != '\0'; l = *e == '\n' ? e + 1 : e) {
		if ((e = strchr(l, '\n')) == NULL)
			e = l + strlen(l);
		len = (size_t)(e - l);
		if ((strncmp(l, "Installing image ", 17) != 0 &&
		    strncmp(l, FILL_RAN, strlen(FILL_RAN)) != 0 &&
		    strncmp(l, "done.", 5) != 0) ||
		    off + len + 2 > cap)
			continue;
		memcpy(out + off, l, len);
		off += len;
		out[off++] = '\n';
		out[off] = '\0';
	}
}

/*
 * provision(in) run, its words caught (provision_out): -1, the reason names
 * want, nothing new in dir (count files, as before), and the signals as
 * they were.  want is one or more '|'-separated phrases, each of which
 * they must hold; one led by '!' they must not.  1 if all of that holds.
 */
static int
refused_for(const struct prov_install *in, const char *dirpath, int count,
    const char *want)
{
	char		 tok[256];
	const char	*w, *e;
	size_t		 len;
	int		 rc, said = 1;

	/*
	 * Its words, stderr with stdout (provision_out); a stream not
	 * caught, or not whole, is -2: never a refusal.
	 */
	rc = provision_out(in);
	for (w = want; *w != '\0'; w = *e == '|' ? e + 1 : e) {
		e = strchr(w, '|');
		if (e == NULL)
			e = w + strlen(w);
		len = (size_t)(e - w) < sizeof(tok) ? (size_t)(e - w) :
		    sizeof(tok) - 1;
		memcpy(tok, w, len);
		tok[len] = '\0';
		if (tok[0] == '!' ? strstr(progress, tok + 1) != NULL :
		    strstr(progress, tok) == NULL)
			said = 0;
	}
	if (!said)
		fprintf(stderr, "    want '%s', got: %s", want, progress);
	return (rc == -1 && said &&
	    (dirpath == NULL || count_prefix(dirpath, "") == count) &&
	    signals_default());
}

/* provision(in), the stick's passwords put back first (rearm). */
static int
reprovision(const struct prov_install *in)
{
	rearm(in);
	return (provision_out(in));
}

/* refused_for, the stick's passwords put back first (rearm). */
static int
refused_again(const struct prov_install *in, const char *dirpath, int count,
    const char *want)
{
	rearm(in);
	return (refused_for(in, dirpath, count, want));
}

/* A fresh directory under dir, 0700; its path in out. */
static int
fresh(const char *name, char *out, size_t cap)
{
	(void)snprintf(out, cap, "%s/%s", dir, name);
	return (mkdir(out, 0700) == 0);
}

/* A fresh ESP under dir, one per call: its path in out, or NULL. */
static const char *
fresh_esp(char *out, size_t cap)
{
	static int	n;
	char		name[32];

	(void)snprintf(name, sizeof(name), "esp-%d", n++);
	return (fresh(name, out, cap) ? out : NULL);
}

/* Entries in dirpath but "." and "..", dot-names too; -1 on error. */
static int
count_all(const char *dirpath)
{
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if ((d = opendir(dirpath)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			n++;
	(void)closedir(d);
	return (n);
}

/* A backup disk's xfs UUID, as the install makes one. */
#define BK_UUID	"0b1d2e3f-4a5b-4c6d-8e7f-a0b1c2d3e4f5"

/* The whole of file path, exactly len bytes, into buf: 1, or 0. */
static int
read_len(const char *path, uint8_t *buf, size_t len)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, buf, len + 1);
	(void)close(fd);
	return (n == (ssize_t)len);
}

/* name made under dfd, len bytes of c. */
static int
file_of(int dfd, const char *name, int c, size_t len)
{
	uint8_t	b[KEYS_WRAP_WIRE_LEN];
	int	fd, ok;

	memset(b, c, sizeof(b));
	if ((fd = openat(dfd, name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) < 0)
		return (0);
	ok = write(fd, b, len) == (ssize_t)len;
	return (close(fd) == 0 && ok);
}

/* Every name l lists made, or (gone 0) checked gone; 1 when so. */
static int
names_are(int efd, int sfd, int gfd, const struct provision_names *l,
    int make)
{
	size_t	i;
	int	ok = 1;

	for (i = 0; i < l->nesp; i++)
		ok &= make ? file_of(efd, l->esp[i], 'e', 16) :
		    faccessat(efd, l->esp[i], F_OK, 0) != 0;
	for (i = 0; i < l->nstore; i++)
		ok &= make ? file_of(sfd, l->store[i], 's', 16) :
		    faccessat(sfd, l->store[i], F_OK, 0) != 0;
	for (i = 0; i < l->ngpu; i++)
		ok &= make ? file_of(gfd, l->gpu[i], 'g', 16) :
		    faccessat(gfd, l->gpu[i], F_OK, 0) != 0;
	return (ok);
}

/* name under dfd is len bytes of c, with ts's modify time; 1 when so. */
static int
file_is(int dfd, const char *name, int c, size_t len, time_t t)
{
	struct stat	sb;
	uint8_t		b[64];
	size_t		i;
	int		fd, ok;

	if ((fd = openat(dfd, name, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	ok = fstat(fd, &sb) == 0 && (size_t)sb.st_size == len &&
	    sb.st_mtime == t && len <= sizeof(b) &&
	    read(fd, b, len) == (ssize_t)len;
	for (i = 0; ok && i < len; i++)
		ok = b[i] == c;
	(void)close(fd);
	return (ok);
}

/*
 * The ESP's twin (doc/design-points-later.md, F): a tree copied whole
 * (provision_tree_copy), its files and a directory, one time, and what
 * the twin had and the ESP has not gone; a copy onto itself (the stamp)
 * removes nothing; a source that fails a read leaves the twin's own.
 */
static void
tree_copy(void)
{
	struct timespec	ts[2];
	char		sd[600], td[600];
	int		sfd = -1, tfd = -1, gfd = -1, fd = -1, ok;

	ts[0].tv_sec = ts[1].tv_sec = TEST_STAMP;
	ts[0].tv_nsec = ts[1].tv_nsec = 0;
	(void)snprintf(sd, sizeof(sd), "%s/tc-esp", dir);
	(void)snprintf(td, sizeof(td), "%s/tc-twin", dir);
	TEST("the ESP's twin: the tree copied whole, one time, the twin's "
	    "extras gone, a file where the ESP has a directory replaced");
	ok = mkdir(sd, 0700) == 0 && mkdir(td, 0700) == 0 &&
	    (sfd = open(sd, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    (tfd = open(td, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    file_of(sfd, "keys.wrap", 'w', 40) && mkdirat(sfd, "EFI", 0700) ==
	    0 && (gfd = openat(sfd, "EFI", O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) >= 0 && file_of(gfd, "boot", 'b', 20) &&
	    file_of(tfd, "old", 'o', 8) && mkdirat(tfd, "gone", 0700) == 0 &&
	    (fd = openat(tfd, "gone", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    file_of(fd, "x", 'x', 4) &&
	    file_of(tfd, "EFI", 'z', 3) &&
	    provision_tree_copy(sfd, tfd, ts) == 0 &&
	    file_is(tfd, "keys.wrap", 'w', 40, TEST_STAMP) &&
	    file_is(tfd, "EFI/boot", 'b', 20, TEST_STAMP) &&
	    faccessat(tfd, "old", F_OK, 0) != 0 &&
	    faccessat(tfd, "gone", F_OK, 0) != 0;
	if (fd >= 0)
		(void)close(fd);
	if (ok)
		PASS();
	else
		FAILM("a file not the ESP's, a time not one, or an extra kept");

	TEST("the ESP's twin: a copy onto itself (the stamp) removes nothing");
	ok = sfd >= 0 && provision_tree_copy(sfd, sfd, ts) == 0 &&
	    file_is(sfd, "keys.wrap", 'w', 40, TEST_STAMP) &&
	    file_is(sfd, "EFI/boot", 'b', 20, TEST_STAMP);
	if (ok)
		PASS();
	else
		FAILM("a file lost or changed");

	TEST("the ESP's twin: a source that fails a read leaves the twin's "
	    "own");
	ok = sfd >= 0 && tfd >= 0 && file_of(tfd, "old", 'o', 8) &&
	    (fd = openat(sfd, "huge", O_WRONLY | O_CREAT | O_CLOEXEC, 0600)) >=
	    0 && ftruncate(fd, (off_t)KEYS_BOOT_BLOB_MAX + 1) == 0 &&
	    close(fd) == 0 && provision_tree_copy(sfd, tfd, ts) != 0 &&
	    file_is(tfd, "old", 'o', 8, TEST_STAMP) == 0 &&
	    faccessat(tfd, "old", F_OK, 0) == 0;
	if (ok)
		PASS();
	else
		FAILM("the twin thinned by a copy that failed");
	if (sfd >= 0) {
		(void)unlinkat(sfd, "huge", 0);
		(void)unlinkat(sfd, "keys.wrap", 0);
		(void)close(sfd);
	}
	if (gfd >= 0) {
		(void)unlinkat(gfd, "boot", 0);
		(void)close(gfd);
	}
	if (tfd >= 0) {
		(void)unlinkat(tfd, "old", 0);
		(void)unlinkat(tfd, "keys.wrap", 0);
		(void)unlinkat(tfd, "EFI/boot", 0);
		(void)unlinkat(tfd, "EFI", AT_REMOVEDIR);
		(void)close(tfd);
	}
	(void)rmdir(sd);
	(void)rmdir(td);
}

/*
 * The journal a restore writes (provision_adding), named as a world's
 * blobs are (provision_world_names) under two masters: keys.wrap as it
 * was, what it made is reclaimed and what it leaves kept; keys.wrap
 * changed (the commit landed), what it made is kept and what it leaves
 * reclaimed, the install's GPU records with it.  The journal goes
 * either way.
 */
static void
adding_journal(void)
{
	static char			 mn[PROVISION_NAMES_MAX]
					    [KEYS_BLOB_NAME_LEN + 1];
	static char			 gn[PROVISION_NAMES_MAX]
					    [KEYS_BLOB_NAME_LEN + 1];
	static struct provision_names	 made, gone;
	static const char		*user[] = { "marco", "marcob" };
	static uint8_t			 next[KEYS_WRAP_WIRE_LEN];
	uint8_t				 mold[KEYS_MASTER_LEN];
	uint8_t				 mnew[KEYS_MASTER_LEN];
	static char			 gpu[2][KEYS_BLOB_NAME_LEN + 1];
	char				 ed[600], sd[600], gd[600];
	size_t				 nm = 0, ng = 0;
	int				 efd = -1, sfd = -1, gfd = -1, ok;

	memset(mold, 0x61, sizeof(mold));
	memset(next, 'n', sizeof(next));
	memset(mnew, 0x62, sizeof(mnew));
	(void)snprintf(ed, sizeof(ed), "%s/aj-esp", dir);
	(void)snprintf(sd, sizeof(sd), "%s/aj-store", dir);
	(void)snprintf(gd, sizeof(gd), "%s/aj-gpu", dir);
	memset(gpu, 'c', sizeof(gpu));
	gpu[1][0] = 'd';
	gpu[0][KEYS_BLOB_NAME_LEN] = gpu[1][KEYS_BLOB_NAME_LEN] = '\0';
	TEST("a restore's journal: keys.wrap as it was, what it made goes, "
	    "what it leaves stays");
	ok = mkdir(ed, 0700) == 0 && mkdir(sd, 0700) == 0 &&
	    mkdir(gd, 0700) == 0 &&
	    (efd = open(ed, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    (sfd = open(sd, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    (gfd = open(gd, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    provision_world_names(mold, user, 2, PROVISION_W_SHARE, mn, &nm,
	    &made) == 0 &&
	    provision_world_names(mnew, user, 2, PROVISION_W_SHARE |
	    PROVISION_W_KERNELS, gn, &ng, &gone) == 0 &&
	    (gone.gpu[gone.ngpu++] = gpu[0]) != NULL &&
	    (gone.gpu[gone.ngpu++] = gpu[1]) != NULL &&
	    made.nesp == 6 && made.nstore == 2 &&
	    file_of(efd, PROVISION_WRAP_NAME, 'w', KEYS_WRAP_WIRE_LEN) &&
	    names_are(efd, sfd, gfd, &gone, 1) &&
	    provision_adding(efd, sfd, &made, &gone, next,
	    sizeof(next)) == 0 &&
	    names_are(efd, sfd, gfd, &made, 1) &&
	    provision_reclaim(efd, sfd, gfd) == 1 &&
	    names_are(efd, sfd, gfd, &made, 0) &&
	    faccessat(efd, gone.esp[0], F_OK, 0) == 0 &&
	    faccessat(sfd, gone.store[gone.nstore - 1], F_OK, 0) == 0 &&
	    faccessat(gfd, gpu[1], F_OK, 0) == 0 &&
	    faccessat(sfd, PROVISION_ADDING, F_OK, 0) != 0;
	if (ok)
		PASS();
	else
		FAILM("a file made stays, one left goes, or the journal stays");

	TEST("a restore's journal: keys.wrap neither before nor after the "
	    "change, nothing removed, the journal kept");
	ok = efd >= 0 && sfd >= 0 &&
	    provision_adding(efd, sfd, &made, &gone, next,
	    sizeof(next)) == 0 &&
	    names_are(efd, sfd, gfd, &made, 1) &&
	    names_are(efd, sfd, gfd, &gone, 1) &&
	    file_of(efd, PROVISION_WRAP_NAME, 'x', KEYS_WRAP_WIRE_LEN) &&
	    provision_reclaim(efd, sfd, gfd) == -1 &&
	    faccessat(efd, made.esp[0], F_OK, 0) == 0 &&
	    faccessat(efd, gone.esp[0], F_OK, 0) == 0 &&
	    faccessat(sfd, PROVISION_ADDING, F_OK, 0) == 0;
	if (ok)
		PASS();
	else
		FAILM("a file removed, or the journal gone");

	TEST("a restore's journal: keys.wrap the one the change wrote, what "
	    "it made stays, what it leaves goes, its GPU records too");
	ok = efd >= 0 && sfd >= 0 &&
	    file_of(efd, PROVISION_WRAP_NAME, 'n', KEYS_WRAP_WIRE_LEN) &&
	    provision_reclaim(efd, sfd, gfd) == 1 &&
	    names_are(efd, sfd, gfd, &gone, 0) &&
	    faccessat(efd, made.esp[0], F_OK, 0) == 0 &&
	    faccessat(sfd, made.store[made.nstore - 1], F_OK, 0) == 0 &&
	    faccessat(sfd, PROVISION_ADDING, F_OK, 0) != 0;
	if (ok)
		PASS();
	else
		FAILM("a file made goes, one left stays, or the journal stays");
	if (efd >= 0 && sfd >= 0) {
		(void)names_are(efd, sfd, gfd, &made, 0);
		(void)names_are(efd, sfd, gfd, &gone, 0);
	}
	if (gfd >= 0) {
		(void)close(gfd);
		(void)rmdir(gd);
	}
	if (efd >= 0) {
		(void)unlinkat(efd, PROVISION_WRAP_NAME, 0);
		(void)close(efd);
	}
	if (sfd >= 0) {
		(void)unlinkat(sfd, PROVISION_ADDING, 0);
		(void)close(sfd);
	}
	(void)rmdir(ed);
	(void)rmdir(sd);
}

/*
 * A world's backup place as the install lays one (provision_place_make,
 * _put), with no root: the session's directory on the place holding h1
 * and h0, its header, which slot A's password opens to the home's key
 * and label; the session's record in the store's tt/, under its tt
 * master, naming the place by the disk's UUID and holding that header
 * and the password's screen hash, given the install's time; a second
 * lay-down onto the same place refused, its headers kept.
 */
static void
backup_place(void)
{
	static const char		 uuid[] = BK_UUID;
	static struct keys_place_rec	 r, q;
	struct keys_place		 p;
	struct timespec			 ts[2];
	struct stat			 sb;
	uint8_t				 master[KEYS_MASTER_LEN];
	uint8_t				 home[KEYS_HOME_KEY_LEN];
	uint8_t				 m[KEYS_MASTER_LEN];
	uint8_t				 h[2][KEYS_PLACE_HDR_LEN];
	uint8_t				 sh[KEYS_SCREEN_HASH_LEN];
	char				 store[600], place[600], path[800];
	char				 td[KEYS_TT_DIR_LEN + 1];
	int				 sfd = -1, pfd = -1, dfd = -1, ok;

	TEST("a backup place laid as F11's p makes one, its record in the "
	    "store");
	ts[0].tv_sec = ts[1].tv_sec = TEST_STAMP;
	ts[0].tv_nsec = ts[1].tv_nsec = 0;
	ok = keys_random(master, sizeof(master)) == 0 &&
	    keys_random(home, sizeof(home)) == 0 &&
	    fresh("bkstore", store, sizeof(store)) &&
	    fresh("bkplace", place, sizeof(place)) &&
	    (sfd = open(store, O_RDONLY | O_DIRECTORY)) >= 0 &&
	    (pfd = open(place, O_RDONLY | O_DIRECTORY)) >= 0 &&
	    provision_place_make(master, home, "homelabel", "ab", uuid,
	    "banana12", &r) == 0 &&
	    provision_place_put(sfd, pfd, master, "ab", &r, ts) == 0;
	(void)snprintf(path, sizeof(path), "%s/ab", place);
	ok = ok && mode_is(path, 0700) &&
	    (snprintf(path, sizeof(path), "%s/ab/h0", place),
	    read_len(path, h[0], sizeof(h[0]))) && mode_is(path, 0600) &&
	    (snprintf(path, sizeof(path), "%s/ab/h1", place),
	    read_len(path, h[1], sizeof(h[1]))) &&
	    memcmp(h[0], r.hdr, sizeof(r.hdr)) == 0 &&
	    memcmp(h[1], r.hdr, sizeof(r.hdr)) == 0 &&
	    count_all(place) == 1 &&
	    keys_place_open(h[0], sizeof(h[0]), "banana12", NULL, &p) == 0 &&
	    memcmp(p.home, home, sizeof(home)) == 0 &&
	    strcmp(p.label, "homelabel") == 0 && p.gen == 1 &&
	    keys_place_open(h[0], sizeof(h[0]), "cherry12", NULL, &p) != 0;
	/* The record, where the monitor's libtt finds the session's. */
	ok = ok && keys_tt_dir(master, "ab", td) == 0 &&
	    keys_tt_master(master, td, m) == 0 &&
	    (snprintf(path, sizeof(path), "%s/" POINTS_STORE_DIR "/%s",
	    store, td), (dfd = open(path, O_RDONLY | O_DIRECTORY)) >= 0) &&
	    place_rec_load(dfd, PLACE_REC, m, &q) == 0 &&
	    q.kind == KEYS_PLACE_USB &&
	    strcmp(q.addr, "usb:" BK_UUID "/ab") == 0 &&
	    memcmp(q.hdr, r.hdr, sizeof(r.hdr)) == 0 &&
	    memcmp(q.place.master, r.place.master, KEYS_PLACE_KEY_LEN) == 0 &&
	    q.flags == 0 && q.anchor.copy[0] == '\0' &&
	    keys_screen_hash(master, "banana12", sh) == 0 &&
	    memcmp(q.screen, sh, sizeof(sh)) == 0 &&
	    fstatat(dfd, PLACE_REC, &sb, AT_SYMLINK_NOFOLLOW) == 0 &&
	    sb.st_mtime == TEST_STAMP;
	/* Another world's master does not open it. */
	master[0] ^= 1;
	ok = ok && keys_tt_master(master, td, m) == 0 &&
	    place_rec_load(dfd, PLACE_REC, m, &q) < 0;
	master[0] ^= 1;
	if (ok)
		PASS();
	else
		FAILM("not laid, or not as a make lays it");

	TEST("a backup place laid twice is refused, its headers kept");
	(void)snprintf(path, sizeof(path), "%s/ab/h1", place);
	if (provision_place_make(master, home, "homelabel", "ab", uuid,
	    "banana12", &q) == 0 && provision_place_put(sfd, pfd, master,
	    "ab", &q, ts) != 0 && read_len(path, h[1], sizeof(h[1])) &&
	    memcmp(h[1], r.hdr, sizeof(r.hdr)) == 0)
		PASS();
	else
		FAILM("laid over the place");
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&q, sizeof(q));
	explicit_bzero(&p, sizeof(p));
	if (dfd >= 0)
		(void)close(dfd);
	if (sfd >= 0)
		(void)close(sfd);
	if (pfd >= 0)
		(void)close(pfd);
}

int
main(void)
{
	struct prov_world	 w[NWORLD], bad[PROV_WORLDS_MAX + 1];
	struct prov_install	 in;
	struct prov_image	 im[PROVISION_IMAGES_MAX + 1];
	uint8_t			 master[NSLOT][KEYS_MASTER_LEN];
	uint8_t			 disk[KEYS_DISK_KEY_LEN];
	uint8_t			 home[NWORLD][KEYS_HOME_KEY_LEN];
	uint8_t			 vkey[KEYS_DATA_KEY_LEN];
	uint8_t			 wrongpk[KEYS_SIGN_PK_LEN];
	uint8_t			 wrongsk[KEYS_SIGN_SK_LEN];
	uint8_t			*buf = NULL, *before, *after;
	struct keys_image_hdr	 meta, ih;
	struct keys_config	 cfg;
	char			 esp[1024], swm[1024], p[1100], q[1100];
	char			 longu[KEYS_WORLD_USER_MAX + 2];
	char			 longpass[KEYS_WORLD_PASS_MAX + 2];
	char			 longl[SESSION_IMAGE_LABEL_MAX + 2];
	char			 unames[2 * PROV_WORLDS_MAX][8];
	const char		*longfill[PROVISION_FILL_ARGS_MAX + 2];
	char			 loopdev[64];
	char			 name[64];
	int			 lfd;
	size_t			 i, j, n;
	ssize_t			 r;
	int			 ok, nesp, fd, swm_mounted = 0;
	struct dmcrypt		 dcs, dci;
	char			 smnt[512], imnt[512], store[600];
	char			 kdir[600], kbad[600], ksha[2][SHA256_HEX];

	/* Every assert planned: root runs the disk legs too. */
	tally_plan(geteuid() != 0 ? 85 : 121);
	/*
	 * The report unbuffered: a child the test forks, or provision_out
	 * flushing before it catches stdout, must not write it out again.
	 */
	(void)setvbuf(stdout, NULL, _IONBF, 0);
	printf("provision (the one provisioner: ESP, images, commit):\n");
	dump_want = prctl(PR_GET_DUMPABLE);
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	(void)chmod(dir, 0700);

	/* A release key of the test's own, and a signed image per slot. */
	TEST("sign an image per slot");
	ok = keys_sign_keypair(pk, sk) == 0 &&
	    keys_sign_keypair(wrongpk, wrongsk) == 0;
	memset(&meta, 0, sizeof(meta));
	meta.arch = KEYS_IMAGE_ARCH;
	meta.handoff = KEYS_HANDOFF_VERSION;
	meta.version = 1;
	for (i = 0; ok && i < NSLOT; i++) {
		uint8_t	raw[256];

		for (j = 0; j < sizeof(raw); j++)
			raw[j] = (uint8_t)(i * 31 + j);
		if ((signed_img[i] = malloc(sizeof(raw) +
		    KEYS_IMAGE_PREFIX_LEN)) == NULL ||
		    (signed_len[i] = keys_image_sign(sk, &meta, raw,
		    sizeof(raw), signed_img[i], sizeof(raw) +
		    KEYS_IMAGE_PREFIX_LEN)) == 0)
			ok = 0;
	}
	if (ok) {
		uint8_t			*raw = calloc(1, 4096);
		struct keys_image_hdr	 other = meta;
		const size_t		 cap = 4096 + KEYS_IMAGE_PREFIX_LEN;

		if (raw == NULL || (signed_big = malloc(cap)) == NULL ||
		    (signed_biglen = keys_image_sign(sk, &meta, raw, 4096,
		    signed_big, cap)) == 0)
			ok = 0;
		other.arch = KEYS_IMAGE_ARCH == KEYS_IMAGE_ARCH_X86_64 ?
		    KEYS_IMAGE_ARCH_AARCH64 : KEYS_IMAGE_ARCH_X86_64;
		if (ok && ((signed_arch = malloc(cap)) == NULL ||
		    (signed_archlen = keys_image_sign(sk, &other, raw, 4096,
		    signed_arch, cap)) == 0))
			ok = 0;
		other = meta;
		other.handoff = KEYS_HANDOFF_VERSION + 1;
		if (ok && ((signed_hand = malloc(cap)) == NULL ||
		    (signed_handlen = keys_image_sign(sk, &other, raw, 4096,
		    signed_hand, cap)) == 0))
			ok = 0;
		free(raw);
	}
	explicit_bzero(sk, sizeof(sk));
	explicit_bzero(wrongsk, sizeof(wrongsk));
	if (ok)
		PASS();
	else {
		FAILM("keys_image_sign");
		goto cleanup;
	}
	if (!fresh("esp", esp, sizeof(esp))) {
		perror("mkdir");
		goto cleanup;
	}
	/* A swmdata the checks take: a regular file (it is sized as root). */
	(void)snprintf(swm, sizeof(swm), "%s/swmdata.img", dir);
	if (close(open(swm, O_WRONLY | O_CREAT | O_EXCL, 0600)) != 0) {
		perror("swmdata.img");
		goto cleanup;
	}

	/* ---- refusals, each by its reason, before anything is made ---- */
#define REFUSE(title, why) do {						\
	TEST(title);							\
	if (refused_for(&in, esp, 0, (why)))				\
		PASS();							\
	else								\
		FAILM("accepted, for another reason, or left something"); \
} while (0)

	stick(w);
	in = install_of(esp, w, NWORLD);
	in.release_pk = NULL;
	REFUSE("no release key is refused", "release key, ESP");
	in = install_of(esp, w, 0);
	REFUSE("no world is refused", "1 to 8 worlds");
	memset(bad, 0, sizeof(bad));
	for (i = 0; i < PROV_WORLDS_MAX + 1; i++)
		bad[i] = w[2];
	in = install_of(esp, bad, PROV_WORLDS_MAX + 1);
	REFUSE("more than PROV_WORLDS_MAX worlds is refused", "1 to 8 worlds");
	stick(w);
	w[1].nslot = 0;
	in = install_of(esp, w, NWORLD);
	REFUSE("a world with no slot is refused", "world 1: 1 or 2 slots");
	stick(w);
	w[1].nslot = PROV_SLOTS_MAX + 1;
	REFUSE("a world with three slots is refused", "world 1: 1 or 2 slots");
	/* A backup is a home image's, on a backup disk: neither here. */
	stick(w);
	w[0].backup = "ab";
	in = install_of(esp, w, NWORLD);
	REFUSE("a backup with no backup disk or home image is refused",
	    "BACKUP DISK: world 0: no home image");
	stick(w);
	memset(bad, 0, sizeof(bad));
	stick(w);
	for (i = 0; i < PROV_WORLDS_MAX; i++) {
		bad[i] = w[0];
		(void)snprintf(unames[2 * i], sizeof(unames[0]), "u%zu", 2 * i);
		(void)snprintf(unames[2 * i + 1], sizeof(unames[0]), "u%zu",
		    2 * i + 1);
		bad[i].slot[0].user = unames[2 * i];
		bad[i].slot[1].user = unames[2 * i + 1];
	}
	in = install_of(esp, bad, KEYS_MAX_SLOTS / 2 + 1);
	REFUSE("more than KEYS_MAX_SLOTS slots in all is refused",
	    "at most 8 slots in all");
	stick(w);
	w[2].slot[0].user = "marco";
	in = install_of(esp, w, NWORLD);
	REFUSE("one username in two worlds is refused", "have one username");
	stick(w);
	w[0].slot[1].user = "marco";
	REFUSE("one username twice in a world is refused", "have one username");

	/* Each credential rule, the stub's: KEYS_TYPEABLE, and the lengths. */
	stick(w);
	w[1].slot[0].pass = pw("");
	REFUSE("an empty password is refused", "world 1 slot 0: password");
	memset(longpass, 'p', KEYS_WORLD_PASS_MAX + 1);
	longpass[KEYS_WORLD_PASS_MAX + 1] = '\0';
	w[1].slot[0].pass = pw(longpass);
	REFUSE("a password longer than the stub types is refused",
	    "world 1 slot 0: password");
	/* Each long enough that its bytes, not its length, are the reason. */
	w[1].slot[0].pass = pw("caf\xc3\xa9-cafe");
	REFUSE("a non-ASCII password is refused",
	    "world 1 slot 0: password");
	w[1].slot[0].pass = pw("tab\there-too");
	REFUSE("a password with a control byte is refused",
	    "world 1 slot 0: password");
	w[1].slot[0].pass = pw("del\x7f-delete");
	REFUSE("a password with DEL is refused",
	    "world 1 slot 0: password");
	/* The rule an installer asks again by is the one it refuses by. */
	TEST("provision_pass_bad is the password rule provision holds to");
	memset(longpass, 'p', KEYS_WORLD_PASS_MAX + 1);
	longpass[KEYS_WORLD_PASS_MAX + 1] = '\0';
	ok = provision_pass_bad(NULL, NULL) != NULL &&
	    provision_pass_bad("", NULL) != NULL &&
	    provision_pass_bad("s", NULL) == NULL &&
	    provision_pass_bad("seven77", NULL) == NULL &&
	    provision_pass_bad("caf\xc3\xa9-cafe", NULL) != NULL &&
	    provision_pass_bad("tab\there-too", NULL) != NULL &&
	    provision_pass_bad("del\x7f-delete", NULL) != NULL &&
	    provision_pass_bad(longpass, NULL) != NULL;
	longpass[KEYS_WORLD_PASS_MAX] = '\0';
	if (ok && provision_pass_bad(longpass, NULL) == NULL)
		PASS();
	else
		FAILM("it takes what provision refuses, or the reverse");
	/*
	 * The boot may not read AltGr: a character a layout types only with
	 * it is refused there, said so; US and an unknown layout take it.
	 */
	TEST("provision_pass_bad: AltGr's characters refused in the layout");
	if (provision_pass_bad("mail@home", "de") != NULL &&
	    strcmp(provision_pass_bad("mail@home", "de"),
	    "a character needs AltGr or a dead key") == 0 &&
	    provision_pass_bad("zy-Az_!", "de") == NULL &&
	    provision_pass_bad("mail@home", "us") == NULL &&
	    provision_pass_bad("mail@home", "gb") == NULL &&
	    provision_pass_bad("a{b}", "fr") != NULL &&
	    provision_pass_bad("mail@home", "xx") == NULL)
		PASS();
	else
		FAILM("an AltGr character taken, or a plain one refused");
	stick(w);
	memset(longu, 'u', KEYS_WORLD_USER_MAX + 1);
	longu[KEYS_WORLD_USER_MAX + 1] = '\0';
	w[1].slot[0].user = longu;
	REFUSE("a username longer than the stub types is refused",
	    "world 1 slot 0: username");
	w[1].slot[0].user = "d\x1b[m";
	REFUSE("a username with an escape is refused",
	    "world 1 slot 0: username");
	w[1].slot[0].user = NULL;
	REFUSE("no username is refused", "world 1 slot 0: username");
	stick(w);
	w[1].slot[0].pass = NULL;
	REFUSE("no password is refused", "world 1 slot 0: password");
	stick(w);
	/* The one time every file is given: whole, even seconds, or none. */
	in.stamp.tv_sec = 0;
	REFUSE("no install time is refused", "no install time");
	in.stamp.tv_sec = TEST_STAMP + 1;
	REFUSE("an odd install time is refused (FAT keeps two seconds)",
	    "no install time");
	in.stamp.tv_sec = TEST_STAMP;
	in.stamp.tv_nsec = 1;
	REFUSE("a part-second install time is refused", "no install time");
	in.stamp.tv_nsec = 0;

	/* The boot image: one the stub reads and runs. */
	stick(w);
	w[2].slot[0].image = NULL;
	REFUSE("a slot with no image is refused", "world 2 slot 0: boot image: none");
	stick(w);
	w[2].slot[0].imagelen = KEYS_IMAGE_PREFIX_LEN;
	REFUSE("an image with no room past its signature and header is refused",
	    "world 2 slot 0: boot image: none");
	stick(w);
	/* Only the length is looked at: it is refused before any read. */
	w[2].slot[0].imagelen = KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD + 1;
	REFUSE("an image too large for the stub is refused",
	    "world 2 slot 0: boot image: none");
	stick(w);
	in.release_pk = wrongpk;
	REFUSE("an image not signed by the release key is refused",
	    "not signed by release key");
	in.release_pk = pk;
	stick(w);
	/* Signed right, but not for this stub: it would refuse it. */
	w[2].slot[0].image = signed_arch;
	w[2].slot[0].imagelen = signed_archlen;
	REFUSE("an image signed for another architecture is refused",
	    "world 2 slot 0: boot image: other architecture");
	stick(w);
	w[2].slot[0].image = signed_hand;
	w[2].slot[0].imagelen = signed_handlen;
	REFUSE("an image signed for another handoff version is refused",
	    "world 2 slot 0: boot image: other architecture or handoff");
	stick(w);
	signed_img[3][3] ^= 0x01;
	REFUSE("an image whose signature is broken is refused",
	    "world 2 slot 0: boot image: not signed");
	signed_img[3][3] ^= 0x01;

	/* The config the stub would refuse. */
	stick(w);
	w[2].slot[0].config.len[KEYS_CONFIG_CONF] = 0;
	REFUSE("an empty dom0.conf is refused", "config stub would");
	stick(w);
	w[2].slot[0].config.f[KEYS_CONFIG_HOST] = (const uint8_t *)"a/b";
	w[2].slot[0].config.len[KEYS_CONFIG_HOST] = 3;
	REFUSE("a bad hostname is refused", "config stub would");

	/* The images, checked with the rest, before any key. */
	stick(w);
	in = install_of(esp, w, NWORLD);
	memset(im, 0, sizeof(im));
	in.images = im;
	in.swmdata = swm;
	in.nimage = PROVISION_IMAGES_MAX + 1;
	REFUSE("more than PROVISION_IMAGES_MAX images is refused",
	    "at most 84 images");
	in.nimage = 1;
	in.swmdata = NULL;
	im[0].label = "ab.a";
	REFUSE("images with no swmdata are refused", "in swmdata");
	TEST("a swmdata not a device or file, by an absolute path, is refused");
	{
		/* No image: swmdata alone (an image needs its stores). */
		in.nimage = 0;
		/* Relative, missing, a directory, a character device. */
		static const char *const bads[] = { "swmdata.img",
		    "/nonexistent-swmdata", "/tmp", "/dev/null" };
		size_t	b;
		int	cwd;

		/* From dir, "swmdata.img" is swm: refused as relative. */
		if ((cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
		    chdir(dir) != 0)
			err(1, "chdir");
		(void)snprintf(q, sizeof(q), "%s/swmlink", dir);
		if (symlink(swm, q) != 0)
			perror("symlink");
		in.swmdata = q;
		ok = refused_for(&in, esp, 0, "swmdata must be");
		for (b = 0; b < sizeof(bads) / sizeof(bads[0]); b++) {
			in.swmdata = bads[b];
			if (!refused_for(&in, esp, 0, "swmdata must be"))
				ok = 0;
		}
		if (fchdir(cwd) != 0)
			err(1, "fchdir");
		(void)close(cwd);
		/* A FIFO: O_RDWR opens one at once; its type refuses it. */
		(void)snprintf(q, sizeof(q), "%s/swm.fifo", dir);
		in.swmdata = q;
		if (mkfifo(q, 0600) != 0 ||
		    !refused_for(&in, esp, 0, "swmdata must be|!swmdata: "))
			ok = 0;
		if (ok)
			PASS();
		else
			FAILM("a bad swmdata was taken");
	}
	in.swmdata = swm;
	in.nimage = 1;
	im[0].world = NWORLD;
	REFUSE("an image of no world is refused", "image 0: no such world");
	im[0].world = 1;
	im[0].home = 1;
	REFUSE("a home for a world with none is refused",
	    "image 0: world has no home");
	im[0].home = 0;
	im[0].share = 1;
	REFUSE("a share of a world that does not share is refused",
	    "image 0: share of world that shares");
	w[1].share = 1;
	im[0].share = 0;
	REFUSE("a sharing world with no share image is refused",
	    "world 1: share is one image of that world");
	/* World 1's share is its own: world 0 holds none of it. */
	w[0].share = 1;
	im[0].share = 1;
	REFUSE("a share of another world is no world's own: refused",
	    "world 0: share is one image of that world");
	w[0].share = w[1].share = 0;
	im[0].share = 0;
	/*
	 * A kernel store: provision names it (no label), it is no home or
	 * share, and it is filled; with images, each world has one, its own.
	 */
	{
		struct prov_image	keep = im[0];

		im[0].kernels = 1;
		REFUSE("a kernel store with a label is refused",
		    "image 0: kernel store has no label");
		im[0].label = NULL;
		im[0].fill = NULL;
		REFUSE("a kernel store with no fill is refused",
		    "image 0: kernel store has no label");
		im[0].fill = markfill;
		im[0].world = 0;
		im[0].home = 1;
		REFUSE("a kernel store that is a home is refused",
		    "image 0: kernel store has no label");
		im[0].home = 0;
		REFUSE("images and a world with no kernel store are refused",
		    "world 1: kernel store is one image of that world");
		im[1] = im[0];
		in.nimage = 2;
		REFUSE("a world with two kernel stores is refused",
		    "world 0: kernel store is one image of that world");
		in.nimage = 1;
		im[0] = keep;
	}
	{
		static const char *const badl[] = { "", ".", "..", "../x",
		    "a/../b", "a b", "a\nb" };
		size_t	b;

		memset(longl, 'l', SESSION_IMAGE_LABEL_MAX + 1);
		longl[SESSION_IMAGE_LABEL_MAX + 1] = '\0';
		TEST("labels the monitor would not key by are refused");
		ok = 1;
		for (b = 0; b < sizeof(badl) / sizeof(badl[0]); b++) {
			im[0].label = badl[b];
			if (!refused_for(&in, esp, 0, "image 0: label"))
				ok = 0;
		}
		im[0].label = longl;
		if (!refused_for(&in, esp, 0, "image 0: label"))
			ok = 0;
		if (ok)
			PASS();
		else
			FAILM("a bad label was taken");
	}
	im[0].label = "world/ab.a";
	REFUSE("a label with '/' is refused (the provisioner makes no "
	    "directory)", "image 0: label");
	im[0].label = "ab.a";
	im[1] = im[0];
	in.nimage = 2;
	REFUSE("two images with one label are refused",
	    "images 0 and 1 have one label");
	in.nimage = 1;
	im[0].fill = nofill;
	REFUSE("a fill of no words is refused", "image 0: fill is command");
	im[0].fill = emptyfill;
	REFUSE("a fill whose command is \"\" is refused",
	    "image 0: fill is command");
	for (i = 0; i <= PROVISION_FILL_ARGS_MAX; i++)
		longfill[i] = "true";
	longfill[PROVISION_FILL_ARGS_MAX + 1] = NULL;
	im[0].fill = longfill;
	REFUSE("a fill of more than PROVISION_FILL_ARGS_MAX words is refused",
	    "image 0: fill is command");
	/* The most words pass the fill check: the next check refuses. */
	longfill[PROVISION_FILL_ARGS_MAX] = NULL;
	im[1] = im[0];
	in.nimage = 2;
	REFUSE("a fill of PROVISION_FILL_ARGS_MAX words passes its check",
	    "images 0 and 1 have one label|!fill is command");
	in.nimage = 1;
	im[0].fill = NULL;
	/* Exactly the floor passes its check: the next check refuses. */
	im[0].bytes = PROVISION_IMAGE_MIN_BYTES;
	im[1] = im[0];
	in.nimage = 2;
	REFUSE("an image of exactly PROVISION_IMAGE_MIN_BYTES passes its check",
	    "images 0 and 1 have one label|!size");
	in.nimage = 1;
	im[0].bytes = PROVISION_IMAGE_MIN_BYTES - 4096;
	REFUSE("an image under PROVISION_IMAGE_MIN_BYTES is refused",
	    "image 0: size");
	im[0].bytes = PROVISION_IMAGE_MIN_BYTES + 512;
	REFUSE("an image not a multiple of 4096 bytes is refused",
	    "image 0: size");
	im[0].bytes = 0;

	/* The ESP. */
	stick(w);
	in = install_of("/nonexistent-esp", w, NWORLD);
	REFUSE("a missing ESP is refused", "ESP /nonexistent-esp");
	(void)snprintf(q, sizeof(q), "%s/esplink", dir);
	if (symlink(esp, q) != 0)
		perror("symlink");
	in = install_of(q, w, NWORLD);
	REFUSE("an ESP that is a link is refused", "ESP ");
	(void)snprintf(p, sizeof(p), "%s/planted", dir);
	(void)snprintf(q, sizeof(q), "%s/planted/%s", dir,
	    PROVISION_WRAP_NAME);
	if (mkdir(p, 0700) != 0 || symlink("/nonexistent-target", q) != 0)
		perror("planted");
	in = install_of(p, w, NWORLD);
	TEST("a keys.wrap link planted in the ESP is refused");
	if (refused_for(&in, p, 1, "is there already"))
		PASS();
	else
		FAILM("accepted, or wrote beside the link");

	/*
	 * A write that fails partway -- the rescue slot's bigger boot blob
	 * past RLIMIT_FSIZE, after the smaller blobs of the worlds before it
	 * were written -- removes every blob the call made.
	 */
	TEST("a blob write that fails partway removes all the call made");
	{
		pid_t	pid;
		int	st;

		if ((pid = fork()) == 0) {
			struct rlimit	rl = { 1024, 1024 };

			(void)signal(SIGXFSZ, SIG_IGN);
			stick(w);
			w[2].slot[0].image = signed_big;
			w[2].slot[0].imagelen = signed_biglen;
			in = install_of(esp, w, NWORLD);
			_exit(setrlimit(RLIMIT_FSIZE, &rl) == 0 &&
			    refused_for(&in, esp, 0, "File too large") ? 0 : 1);
		}
		if (pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0)
			PASS();
		else
			FAILM("a blob stayed, or it failed for another reason");
	}

	/* The keys' pages cannot be locked: nothing is made. */
	/*
	 * In a child, with RLIMIT_MEMLOCK 0.  Root is not held by it, so a
	 * root run drops to nobody first, with an ESP of nobody's own.
	 */
	TEST("keys that cannot be locked in memory make nothing");
	{
		char	 mlesp[] = "/tmp/provmlock.XXXXXX";
		pid_t	 pid;
		int	 st, root = geteuid() == 0;

		if (mkdtemp(mlesp) == NULL ||
		    (root && chown(mlesp, 65534, 65534) != 0))
			err(1, "mkdtemp");
		if ((pid = fork()) == 0) {
			struct rlimit	rl = { 0, 0 };

			if (root && (setgroups(0, NULL) != 0 ||
			    setresgid(65534, 65534, 65534) != 0 ||
			    setresuid(65534, 65534, 65534) != 0))
				_exit(2);
			dump_want = prctl(PR_GET_DUMPABLE);
			stick(w);
			in = install_of(mlesp, w, NWORLD);
			_exit(setrlimit(RLIMIT_MEMLOCK, &rl) == 0 &&
			    refused_for(&in, mlesp, 0, "mlock provision keys") ?
			    0 : 1);
		}
		if (pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0)
			PASS();
		else
			FAILM("made something, or refused for another reason");
		(void)rmdir(mlesp);
	}
#undef REFUSE

	/* ---- the stick, provisioned and read back ---- */
	TEST("provision the stick's worlds; the signals are as they were");
	stick(w);
	in = install_of(esp, w, NWORLD);
	if (provision(&in) != 0 || !signals_default()) {
		FAILM("provision");
		goto cleanup;
	}
	PASS();

	/* Their last use was keys.wrap: each password is zeros now. */
	TEST("each password is wiped once keys.wrap is built");
	ok = 1;
	for (i = 0; i < NWORLD; i++)
		for (j = 0; j < w[i].nslot; j++)
			for (n = 0; n < strlen(slots[0].pass); n++)
				if (w[i].slot[j].pass[n] != '\0')
					ok = 0;
	if (ok)
		PASS();
	else
		FAILM("a password is still there");

	/* A refusal before any key is made leaves the caller's as they are. */
	TEST("a refusal before any key leaves the passwords");
	stick(w);
	in = install_of(esp, w, NWORLD);
	in.release_pk = wrongpk;
	ok = refused_for(&in, esp, count_prefix(esp, ""), "not signed") &&
	    strcmp(w[0].slot[0].pass, slots[0].pass) == 0 &&
	    strcmp(w[2].slot[0].pass, slots[3].pass) == 0;
	if (ok)
		PASS();
	else
		FAILM("wiped, or refused for another reason");
	stick(w);
	in = install_of(esp, w, NWORLD);

	/* keys.wrap + 4 boot + 4 config + 3 disk + 2 home. */
	TEST("the ESP holds keys.wrap and 13 blobs, all 0600");
	nesp = count_prefix(esp, "");
	if (nesp == 1 + NSLOT * 2 + NWORLD + 2 && all_mode(esp, 0600))
		PASS();
	else
		FAILM("wrong file count or mode");

	TEST("each credential unwraps; A/B share a master, worlds do not");
	ok = 1;
	for (i = 0; i < NSLOT; i++)
		if (unwrap(esp, slots[i].user, slots[i].pass,
		    master[i]) != 0)
			ok = 0;
	if (ok && memcmp(master[0], master[1], KEYS_MASTER_LEN) == 0 &&
	    memcmp(master[0], master[2], KEYS_MASTER_LEN) != 0 &&
	    memcmp(master[0], master[3], KEYS_MASTER_LEN) != 0 &&
	    memcmp(master[2], master[3], KEYS_MASTER_LEN) != 0)
		PASS();
	else
		FAILM("unwrap, or the masters are wrong");

	TEST("a wrong password does not unwrap");
	if (unwrap(esp, "marco", "cherry12", vkey) != 0 &&
	    unwrap(esp, "rescue", "banana12", vkey) != 0)
		PASS();
	else
		FAILM("a wrong password unwrapped");

	TEST("each slot's boot blob holds its image, signature good");
	if ((buf = malloc(4096)) == NULL) {
		FAILM("malloc");
		goto cleanup;
	}
	ok = 1;
	for (i = 0; i < NSLOT; i++) {
		r = open_blob(esp, master[i], KEYS_BLOB_BOOT, slots[i].user,
		    buf, 4096);
		if (r != (ssize_t)signed_len[i] ||
		    memcmp(buf, signed_img[i], signed_len[i]) != 0 ||
		    keys_image_verify(pk, buf, (size_t)r, &ih) != 0 ||
		    ih.image_len != 256)
			ok = 0;
	}
	if (ok)
		PASS();
	else
		FAILM("a boot blob is wrong");

	TEST("each slot's config blob: its hostname, its boot image's header");
	ok = 1;
	for (i = 0; i < NSLOT; i++) {
		uint8_t	dg[KEYS_IMAGE_SHA_LEN];

		r = open_blob(esp, master[i], KEYS_BLOB_CONFIG,
		    slots[i].user, buf, 4096);
		if (r < 0 || keys_config_parse(buf, (size_t)r, &cfg) != 0 ||
		    cfg.len[KEYS_CONFIG_HOST] != strlen(slots[i].host) ||
		    memcmp(cfg.f[KEYS_CONFIG_HOST], slots[i].host,
		    cfg.len[KEYS_CONFIG_HOST]) != 0 ||
		    keys_image_hdr_digest(signed_img[i], signed_len[i],
		    dg) != 0 ||
		    memcmp(cfg.f[KEYS_CONFIG_BOOT], dg, sizeof(dg)) != 0)
			ok = 0;
	}
	if (ok)
		PASS();
	else
		FAILM("a config blob is wrong");

	/* Slot 1 is A/B's slot B: its master is slot A's. */
	TEST("every world's disk blob holds one non-zero disk key (D1)");
	ok = open_blob(esp, master[0], KEYS_BLOB_DISK, NULL, disk,
	    sizeof(disk)) == KEYS_DISK_KEY_LEN;
	for (i = 2; ok && i < NSLOT; i++)
		if (open_blob(esp, master[i], KEYS_BLOB_DISK, NULL, vkey,
		    sizeof(vkey)) != KEYS_DISK_KEY_LEN ||
		    memcmp(vkey, disk, sizeof(disk)) != 0)
			ok = 0;
	for (i = 0, j = 0; i < sizeof(disk); i++)
		j |= disk[i];
	if (ok && j != 0)
		PASS();
	else
		FAILM("a disk blob is wrong, or the disk key is zero");

	TEST("A/B and rescue have their own home keys, the decoy none");
	if (open_blob(esp, master[0], KEYS_BLOB_HOME, NULL, home[0],
	    sizeof(home[0])) == KEYS_HOME_KEY_LEN &&
	    open_blob(esp, master[3], KEYS_BLOB_HOME, NULL, home[2],
	    sizeof(home[2])) == KEYS_HOME_KEY_LEN &&
	    memcmp(home[0], home[2], sizeof(home[0])) != 0 &&
	    open_blob(esp, master[2], KEYS_BLOB_HOME, NULL, vkey,
	    sizeof(vkey)) < 0)
		PASS();
	else
		FAILM("a home blob is wrong");

	TEST("an existing keys.wrap: refused, the ESP left as it was");
	(void)snprintf(p, sizeof(p), "%s/%s", esp, PROVISION_WRAP_NAME);
	before = slurp(p, &n);
	stick(w);
	in = install_of(esp, w, NWORLD);
	ok = refused_for(&in, esp, nesp, "is there already");
	after = slurp(p, &j);
	if (ok && before != NULL && after != NULL && n == j &&
	    memcmp(before, after, n) == 0)
		PASS();
	else
		FAILM("changed keys.wrap or left a blob");
	free(before);
	free(after);
	before = after = NULL;

	/* ---- the edges that are accepted ---- */
	TEST("KEYS_MAX_SLOTS slots, as A/B worlds, are accepted");
	memset(bad, 0, sizeof(bad));
	stick(w);
	for (i = 0; i < KEYS_MAX_SLOTS / 2; i++) {
		bad[i] = w[0];
		bad[i].slot[0].user = unames[2 * i];
		bad[i].slot[1].user = unames[2 * i + 1];
	}
	in = install_of(q, bad, KEYS_MAX_SLOTS / 2);
	if (fresh("ab4", q, sizeof(q)) && (in.esp = q, provision(&in)) == 0 &&
	    count_prefix(q, "") == 1 + KEYS_MAX_SLOTS * 2 +
	    (KEYS_MAX_SLOTS / 2) * 2 &&
	    unwrap(q, unames[KEYS_MAX_SLOTS - 1], slots[1].pass,
	    vkey) == 0)
		PASS();
	else
		FAILM("refused, or the ESP is wrong");

	TEST("PROV_WORLDS_MAX worlds with homes: the most blobs");
	memset(bad, 0, sizeof(bad));
	for (i = 0; i < PROV_WORLDS_MAX; i++) {
		bad[i] = w[2];
		bad[i].home = 1;
		bad[i].slot[0].user = unames[i];
	}
	in = install_of(q, bad, PROV_WORLDS_MAX);
	if (fresh("eight", q, sizeof(q)) && (in.esp = q, provision(&in)) == 0 &&
	    count_prefix(q, "") == 1 + PROV_WORLDS_MAX * 4)
		PASS();
	else
		FAILM("refused, or the ESP is wrong");

	TEST("the longest username and password, and an empty username");
	memset(longu, 'u', KEYS_WORLD_USER_MAX);
	longu[KEYS_WORLD_USER_MAX] = '\0';
	longpass[KEYS_WORLD_PASS_MAX] = '\0';
	stick(w);
	w[2].slot[0].user = longu;
	w[2].slot[0].pass = pw(longpass);
	w[1].slot[0].user = "";
	in = install_of(q, w, NWORLD);
	if (fresh("long", q, sizeof(q)) && (in.esp = q, provision(&in)) == 0 &&
	    unwrap(q, longu, longpass, vkey) == 0 &&
	    unwrap(q, "", "decoy123", vkey) == 0)
		PASS();
	else
		FAILM("refused, or does not unwrap");

	TEST("a password of exactly INSTALL_PASSPHRASE_MIN (1) is accepted");
	stick(w);
	w[1].slot[0].pass = pw("s");
	in = install_of(q, w, NWORLD);
	if (fresh("onepw", q, sizeof(q)) && (in.esp = q,
	    provision(&in)) == 0 && unwrap(q, "decoy", "s", vkey) == 0)
		PASS();
	else
		FAILM("refused, or does not unwrap");

	backup_place();
	tree_copy();
	adding_journal();

	/* ---- the images: root only ---- */
	if (geteuid() != 0) {
		TEST("provision the images and open them the dom0 way");
		SKIPM("needs root (cryptsetup + loop + dm-crypt)");
		goto cleanup;
	}
	mounts_before = count_tmp(".swmmnt");
	swm_mounts_before = count_swm_mounts();

	/*
	 * The install with images: A/B's two roots and home, the decoy's
	 * root, rescue's home; one root label as long as a label may be.
	 * The worlds interleave (A/B's images are 0, 2 and 4), so a key wiped
	 * before its world's last image would key that image wrong, and the
	 * read-back would see it.  Filled: A/B's root by a shell leaving a
	 * mark, the long root by a fill of the most words that writes its
	 * argv down, A/B's home handed to a session uid 0700 as a home's fill
	 * does, the decoy's root by a fill that records the mounts and runs a
	 * program from the image; rescue's home, exactly the smallest size,
	 * stays empty; the long root takes the default size.  swmdata is a
	 * sparse file big enough for xfs and the thin images.
	 */
	memset(longl, 'r', SESSION_IMAGE_LABEL_MAX);
	longl[SESSION_IMAGE_LABEL_MAX] = '\0';
	memset(im, 0, sizeof(im));
	im[0].world = 0; im[0].label = "ab.a"; im[0].bytes = IMG_BYTES;
	im[0].fill = markfill;
	im[1].world = 1; im[1].label = "decoy"; im[1].bytes = IMG_BYTES;
	im[1].fill = flagsfill;
	im[2].world = 0; im[2].label = "ab.home"; im[2].home = 1;
	im[2].bytes = IMG_BYTES; im[2].fill = homefill;
	im[3].world = 2; im[3].label = "rescue.home"; im[3].home = 1;
	im[3].bytes = PROVISION_IMAGE_MIN_BYTES;
	im[4].world = 0; im[4].label = longl; im[4].fill = argvfill;
	/* Each world's kernel store, after them, from the fixture kernels. */
	(void)snprintf(kdir, sizeof(kdir), "%s/kernels", dir);
	kernfill[3] = kdir;
	for (i = 5; i < 8; i++) {
		im[i].world = i - 5;
		im[i].kernels = 1;
		im[i].bytes = IMG_BYTES;
		im[i].fill = kernfill;
	}
	if (kernels_fixture(kdir, 2, 65536, 'a', ksha) != 0)
		goto cleanup;
	/* The image the failure legs add, as image 8. */
	im[8].world = 1; im[8].label = "extra"; im[8].bytes = IMG_BYTES;
	stick(w);
	if (truncate(swm, SWMDATA_BYTES) != 0) {
		perror("truncate swmdata");
		goto cleanup;
	}
	in = install_of(esp, w, NWORLD);
	in.images = im;
	in.nimage = 8;
	in.swmdata = swm;

	/*
	 * No key ever touches a filesystem (a locked memfd carries each to
	 * cryptsetup), so a /tmp on disk takes nothing: an install with it
	 * leaves it empty, and no key open.
	 */
	TEST("a disk /tmp: the install writes no key there, leaves nothing");
	{
		char	tmpdisk[600];
		pid_t	pid;
		int	st;

		(void)fresh("tmpdisk", tmpdisk, sizeof(tmpdisk));
		(void)fresh_esp(p, sizeof(p));
		if ((pid = fork()) == 0) {
			if (unshare(CLONE_NEWNS) != 0 ||
			    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE,
			    NULL) != 0 ||
			    mount(tmpdisk, "/tmp", NULL, MS_BIND, NULL) != 0)
				_exit(2);
			in.esp = p;
			in.nimage = 0;
			_exit(reprovision(&in) == 0 && keys_gone() &&
			    nothing_left() ? 0 : 1);
		}
		if (pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
		    count_all(tmpdisk) == 0)
			PASS();
		else
			FAILM("a key or a mount point was left on a disk /tmp");
		in.nimage = 8;
	}

	/* ---- each failure: blobs removed, nothing mapped or mounted ---- */
#define ROOTFAIL(title, why) do {					\
	TEST(title);							\
	in.esp = fresh_esp(p, sizeof(p));				\
	if (in.esp != NULL && refused_again(&in, p, 0, (why)) &&	\
	    keys_gone() && nothing_left())			\
		PASS();							\
	else								\
		FAILM("refused for another reason, or something stayed"); \
} while (0)

	(void)snprintf(q, sizeof(q), "%s/swm-tiny.img", dir);
	in.swmdata = q;
	if (close(open(q, O_WRONLY | O_CREAT | O_EXCL, 0600)) != 0 ||
	    truncate(q, 1024 * 1024) != 0)
		perror("swm-tiny.img");
	/* luksFormat writes the header; the open finds no data area. */
	ROOTFAIL("a swmdata with no room for its data area is refused",
	    "cryptsetup open failed|!image");
	(void)snprintf(q, sizeof(q), "%s/swm-small.img", dir);
	if (close(open(q, O_WRONLY | O_CREAT | O_EXCL, 0600)) != 0 ||
	    truncate(q, SMALL_BYTES) != 0)
		perror("swm-small.img");
	ROOTFAIL("a swmdata too small for xfs is refused, its mapping closed",
	    "mkfs.xfs failed|!image");
	in.swmdata = swm;

	/*
	 * A mapping of swmdata's name that is not provision's: the open is
	 * refused, and provision closes only what it opened, so it stays.
	 */
	TEST("a mapping provision did not open is left alone");
	(void)snprintf(q, sizeof(q), "dmsetup create swmdata-%ld --table "
	    "'0 8 zero'", (long)getpid());
	ok = system(q) == 0;
	in.esp = fresh_esp(p, sizeof(p));
	ok = ok && in.esp != NULL && refused_again(&in, p, 0,
	    "cryptsetup open failed|!image");
	(void)snprintf(q, sizeof(q), "dmsetup info swmdata-%ld >/dev/null",
	    (long)getpid());
	ok = ok && system(q) == 0;
	(void)snprintf(q, sizeof(q), "dmsetup remove swmdata-%ld",
	    (long)getpid());
	if (system(q) != 0)
		ok = 0;
	if (ok && keys_gone() && nothing_left())
		PASS();
	else
		FAILM("closed a mapping not its own, or refused for another "
		    "reason");

	in.nimage = 9;
	im[8].fill = falsefill;
	ROOTFAIL("a fill that fails is refused, naming its image",
	    "fill (image 8) failed|image 8 not made");
	/*
	 * A kernel store from a release that does not hold -- an index its
	 * signature does not hold, a blob not a zstd frame, a blob that
	 * unpacks to bytes not its name, blobs past the image's room -- is
	 * refused by its fill, before the extra image, and nothing stays.
	 */
	{
		static const char *const	kl[][2] = {
		    { "a kernel store, its index not signed so: refused",
		      "signature does not verify|fill (image 5) failed" },
		    { "a kernel store, a blob not a zstd frame: refused",
		      "not zstd frame|fill (image 5) failed" },
		    { "a kernel store, a blob not its digest: refused",
		      "digest not index's|fill (image 5) failed" },
		};
		char	cmd[2048];
		size_t	l;

		(void)snprintf(kbad, sizeof(kbad), "%s/kbad", dir);
		kernfill[3] = kbad;
		for (l = 0; l < sizeof(kl) / sizeof(kl[0]); l++) {
			n = (size_t)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && "
			    "cp -R '%s' '%s' && ", kbad, kdir, kbad);
			if (l == 0)
				(void)snprintf(cmd + n, sizeof(cmd) - n,
				    "echo 'kf9 1 x x' >> '%s/index'", kbad);
			else if (l == 1)
				(void)snprintf(cmd + n, sizeof(cmd) - n,
				    "echo garbage > '%s/%s.zst'", kbad,
				    ksha[1]);
			else
				(void)snprintf(cmd + n, sizeof(cmd) - n,
				    "cp '%s/%s.zst' '%s/%s.zst'", kbad, ksha[0],
				    kbad, ksha[1]);
			if (system(cmd) != 0)
				err(1, "%s", cmd);
			ROOTFAIL(kl[l][0], kl[l][1]);
		}
		/* Two blobs of 200 MiB: past a 320 MiB image's room. */
		if (kernels_fixture(kbad, 2, 200 << 20, 'z', NULL) != 0)
			err(1, "kernels_fixture");
		ROOTFAIL("a kernel store past its image's room: refused first",
		    "KiB free|fill (image 5) failed");
		kernfill[3] = kdir;
	}
	im[8].fill = mountfill;
	ROOTFAIL("a fill that leaves a mount in its image is refused",
	    "umount|image 8 not made|!fill (image 8) failed");
	/* The unmount fails (no such path); the mapping closes anyway. */
	im[8].fill = rmmntfill;
	ROOTFAIL("a fill that removes its own mount: its mapping still closed",
	    "umount|image 8 not made");
	/* Every image filled, then the one time cannot be set on image 0. */
	unstampfill[3] = im[0].label;
	im[8].fill = unstampfill;
	ROOTFAIL("an image whose time cannot be set is refused, by its number",
	    "stamp image 0|!not made");

	TEST("a fill that unmounts its own image is taken, nothing left");
	im[8].fill = umountfill;
	in.esp = fresh_esp(p, sizeof(p));
	if (in.esp != NULL && reprovision(&in) == 0 && keys_gone() &&
	    nothing_left())
		PASS();
	else
		FAILM("refused, or something stayed");

	/*
	 * A fill that leaves a process in its image: the unmount is busy, the
	 * mounts detach, the mappings close deferred.  While the process
	 * lives the image's mapping is still there (deferred, not leaked or
	 * torn from under it); once it exits (the test, its subreaper, lets it
	 * go and reaps it) the kernel removes everything.
	 */
	TEST("a fill that leaves a process: deferred, gone once it is");
	(void)snprintf(q, sizeof(q), "%s/linger.fifo", dir);
	(void)snprintf(name, sizeof(name), "swmimg-%ld-8", (long)getpid());
	lingerfill[3] = q;
	im[8].fill = lingerfill;
	in.esp = fresh_esp(p, sizeof(p));
	ok = mkfifo(q, 0600) == 0 && prctl(PR_SET_CHILD_SUBREAPER, 1) == 0 &&
	    in.esp != NULL && refused_again(&in, p, 0,
	    "umount|image 8 not made") && keys_gone() &&
	    dm_count(name, 1) == 1;
	if ((fd = open(q, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) >= 0) {
		(void)write(fd, "go\n", 3);
		(void)close(fd);
	}
	{
		pid_t	pid;
		int	st, tries;

		while ((pid = waitpid(-1, &st, 0)) > 0 || errno == EINTR)
			;
		(void)prctl(PR_SET_CHILD_SUBREAPER, 0);
		/* The kernel's deferred removals run after it: poll. */
		for (tries = 0; tries < POLL_TRIES && !nothing_left(); tries++)
			(void)usleep(POLL_USEC);
	}
	if (ok && nothing_left())
		PASS();
	else
		FAILM("the mapping was not deferred, or outlived the process");

	/*
	 * mount(2) failing, for swmdata and for an image, in a child whose
	 * seccomp filter denies just that mount: nothing is left.
	 */
	TEST("a mount that fails, swmdata's or an image's: nothing left");
	ok = 1;
	{
		static const struct {
			unsigned int	 flags;
			const char	*want;
		} legs[] = {
			{ MS_NOEXEC | MS_NOSUID | MS_NODEV,
			    "mount /dev/mapper/swmdata-|!image" },
			{ MS_NOSUID | MS_NODEV,
			    "mount /dev/mapper/swmimg-|image 0 not made" },
		};
		size_t	l;
		pid_t	pid;
		int	st;

		in.nimage = 8;
		for (l = 0; l < sizeof(legs) / sizeof(legs[0]); l++) {
			if ((in.esp = fresh_esp(p, sizeof(p))) == NULL)
				ok = 0;
			if ((pid = fork()) == 0)
				_exit(deny_mount(legs[l].flags) == 0 &&
				    refused_again(&in, p, 0, legs[l].want) &&
				    keys_gone() && nothing_left() ?
				    0 : 1);
			if (pid < 0 || waitpid(pid, &st, 0) != pid ||
			    !WIFEXITED(st) || WEXITSTATUS(st) != 0)
				ok = 0;
		}
		in.nimage = 9;
	}
	if (ok)
		PASS();
	else
		FAILM("refused for another reason, or something stayed");

	/*
	 * SIGQUIT while provision holds it: it lands only after the commit, so
	 * the install is whole and nothing is left, and then it kills.
	 */
	TEST("SIGQUIT is held until the install is whole");
	{
		char	wrap[sizeof(p) + sizeof(PROVISION_WRAP_NAME) + 1];
		pid_t	pid = -1;
		int	st;

		im[8].fill = quitfill;
		in.esp = fresh_esp(p, sizeof(p));
		if (in.esp != NULL && (pid = fork()) == 0) {
			struct rlimit	rl = { 0, 0 };

			(void)setrlimit(RLIMIT_CORE, &rl);
			(void)signal(SIGQUIT, SIG_DFL);
			_exit(reprovision(&in) == 0 ? 3 : 1);
		}
		(void)snprintf(wrap, sizeof(wrap), "%s/%s", p,
		    PROVISION_WRAP_NAME);
		ok = in.esp != NULL && pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFSIGNALED(st) && WTERMSIG(st) == SIGQUIT &&
		    access(wrap, F_OK) == 0 && nothing_left_of(pid);
	}
	if (ok)
		PASS();
	else
		FAILM("SIGQUIT landed early, or not at all, or left something");

	/*
	 * A failure after swmdata is closed: a keys.wrap planted by the last
	 * fill makes the commit fail; the blobs go, the planted file stays.
	 */
	TEST("a failure at the commit removes the blobs, keeps what was there");
	in.esp = fresh_esp(p, sizeof(p));
	wrapfill[3] = p;
	im[8].fill = wrapfill;
	if (in.esp != NULL && refused_again(&in, p, 1, "create keys.wrap") &&
	    keys_gone() && nothing_left())
		PASS();
	else
		FAILM("a blob stayed, or something is still open");
	in.nimage = 8;
#undef ROOTFAIL

	/* ---- swmdata as the installer hands it: a block device ---- */
	if ((lfd = loop_attach(swm, loopdev, sizeof(loopdev))) < 0) {
		TEST("provision the install on a block device");
		FAILM("no loop device");
		goto cleanup;
	}
	in.swmdata = loopdev;
	TEST("a block device in use is refused, nothing left");
	in.esp = fresh_esp(p, sizeof(p));
	fd = open(loopdev, O_RDONLY | O_EXCL | O_CLOEXEC);
	if (fd >= 0 && in.esp != NULL &&
	    refused_again(&in, p, 0, "luksFormat failed|!image") &&
	    keys_gone() && nothing_left())
		PASS();
	else
		FAILM("formatted a device in use, or something stayed");
	if (fd >= 0)
		(void)close(fd);

	TEST("provision the install with its images, on a block device");
	(void)fresh("esp-images", esp, sizeof(esp));
	in.esp = esp;
	ok = reprovision(&in) == 0 && signals_default();
	loop_detach(lfd);
	if (!ok) {
		FAILM("provision");
		goto cleanup;
	}
	PASS();

	/*
	 * One step before each fill, counted, never named (a name tied to its
	 * place in the list names its world), before the fill says a word;
	 * a fill that speaks ends the line, and the step is said again with
	 * its done.  Rescue's home has none.
	 */
	TEST("each image filled is counted first, never named, one step each");
	{
		char	got[2048], want[2048];

		filling_of(got, sizeof(got));
		(void)snprintf(want, sizeof(want),
		    "Installing image 1 of 8... \n" FILL_RAN "mark\n"
		    "Installing image 1 of 8... done.\n"
		    "Installing image 2 of 8... \n" FILL_RAN "flags\n"
		    "Installing image 2 of 8... done.\n"
		    "Installing image 3 of 8... \n" FILL_RAN "home\n"
		    "Installing image 3 of 8... done.\n"
		    "Installing image 5 of 8... \n" FILL_RAN "argv\n"
		    "Installing image 5 of 8... done.\n"
		    "Installing image 6 of 8... done.\n"
		    "Installing image 7 of 8... done.\n"
		    "Installing image 8 of 8... done.\n");
		if (strcmp(got, want) == 0)
			PASS();
		else {
			FAILM("the progress lines are wrong");
			fprintf(stderr, "    want:\n%s    got:\n%s", want, got);
		}
	}

	TEST("keys.wrap 0600; no key, no mapping, no mount left");
	(void)snprintf(p, sizeof(p), "%s/%s", esp, PROVISION_WRAP_NAME);
	if (mode_is(p, 0600) && keys_gone() && nothing_left())
		PASS();
	else
		FAILM("mode, key, mapping or mount");

	/* Read back the dom0 way: masters by unwrap, keys by their blobs. */
	for (i = 0; i < NSLOT; i++)
		if (unwrap(esp, slots[i].user, slots[i].pass, master[i]) != 0)
			memset(master[i], 0, KEYS_MASTER_LEN);
	if (buf == NULL && (buf = malloc(4096)) == NULL) {
		FAILM("malloc");
		goto cleanup;
	}
	TEST("swmdata is LUKS2 labelled swmdata; only the disk key opens it");
	ok = 0;
	if ((fd = open(swm, O_RDONLY | O_CLOEXEC)) >= 0) {
		/* LUKS2 binary header: magic, version 2, label at 24. */
		ok = pread(fd, buf, 512, 0) == 512 &&
		    memcmp(buf, "LUKS\xba\xbe\0\2", 8) == 0 &&
		    strcmp((char *)buf + 24, PROVISION_SWMDATA_LABEL) == 0;
		(void)close(fd);
	}
	if (ok && open_blob(esp, master[0], KEYS_BLOB_DISK, NULL, disk,
	    sizeof(disk)) == KEYS_DISK_KEY_LEN &&
	    open_blob(esp, master[0], KEYS_BLOB_HOME, NULL, home[0],
	    sizeof(home[0])) == KEYS_HOME_KEY_LEN &&
	    open_is_xfs(swm, home[0]) == 0)
		PASS();
	else
		FAILM("swmdata's header is wrong, or another key opened it");

	TEST("swmdata's xfs is labelled swmdata; its store root's, 0755");
	if (dom0_mount(swm, disk, "swmdata", &dcs, smnt, sizeof(smnt)) == 0) {
		struct stat	sb;

		swm_mounted = 1;
		(void)snprintf(store, sizeof(store), "%s/%s", smnt,
		    SESSION_IMAGE_STORE);
		/* The xfs label: sb_fname, 12 bytes at 108. */
		ok = lstat(store, &sb) == 0 && S_ISDIR(sb.st_mode) &&
		    sb.st_uid == 0 && (sb.st_mode & 07777) == 0755 &&
		    (fd = open(dcs.node, O_RDONLY | O_CLOEXEC)) >= 0;
		if (ok) {
			ok = pread(fd, buf, 512, 0) == 512 &&
			    strncmp((char *)buf + 108,
			    PROVISION_SWMDATA_LABEL, 12) == 0;
			(void)close(fd);
		}
	} else
		ok = 0;
	if (ok)
		PASS();
	else
		FAILM("swmdata's xfs, label or store is wrong");
	if (!swm_mounted)
		goto cleanup;

	/*
	 * A home's points are clones: the store's xfs has reflink on.  The
	 * store's times put back after, for the one time's leg below.
	 */
	TEST("swmdata's xfs takes a reflink clone");
	{
		struct timespec	ts[2];
		struct stat	sd;
		char		a[sizeof(store) + 16], c[sizeof(store) + 16];
		int		src, dst;

		ok = stat(store, &sd) == 0;
		(void)snprintf(a, sizeof(a), "%s/.reflink-a", store);
		(void)snprintf(c, sizeof(c), "%s/.reflink-b", store);
		src = open(a, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		dst = open(c, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		ok = ok && src >= 0 && dst >= 0 && write(src, "point", 5) ==
		    5 && ioctl(dst, FICLONE, src) == 0;
		if (src >= 0)
			(void)close(src);
		if (dst >= 0)
			(void)close(dst);
		(void)unlink(a);
		(void)unlink(c);
		ts[0] = sd.st_atim;
		ts[1] = sd.st_mtim;
		ok = utimensat(AT_FDCWD, store, ts, 0) == 0 && ok;
	}
	if (ok)
		PASS();
	else
		FAILM("no reflink: mkfs.xfs -m reflink=1 not given or taken");

	/* Before anything reads them: a read under relatime moves atime. */
	TEST("the eight images and the store carry the install's one time");
	ok = 1;
	{
		struct stat	st;

		ok = stat(store, &st) == 0 &&
		    st.st_mtim.tv_sec == TEST_STAMP &&
		    st.st_mtim.tv_nsec == 0 &&
		    st.st_atim.tv_sec == TEST_STAMP && st.st_atim.tv_nsec == 0;
	}
	for (i = 0; ok && i < 5; i++) {
		struct stat	st;

		(void)snprintf(p, sizeof(p), "%s/%s", store, im[i].label);
		ok = stat(p, &st) == 0 && st.st_mtim.tv_sec == TEST_STAMP &&
		    st.st_mtim.tv_nsec == 0 && st.st_atim.tv_sec == TEST_STAMP &&
		    st.st_atim.tv_nsec == 0;
	}
	/* The kernel stores, by the names their masters give them. */
	for (i = 0; ok && i < NWORLD; i++) {
		struct stat	st;
		char		kn[KEYS_BLOB_NAME_LEN + 1];

		ok = keys_blob_name(master[i == 0 ? 0 : i + 1],
		    KEYS_BLOB_KERNELS, NULL, kn) == 0;
		(void)snprintf(p, sizeof(p), "%s/%s", store, kn);
		ok = ok && stat(p, &st) == 0 &&
		    st.st_mtim.tv_sec == TEST_STAMP &&
		    st.st_mtim.tv_nsec == 0 &&
		    st.st_atim.tv_sec == TEST_STAMP && st.st_atim.tv_nsec == 0;
	}
	if (ok)
		PASS();
	else
		FAILM("an image's time is not the install's");

	/*
	 * And two blobs a world, the same shape: its share's and its backup
	 * place's record, each "none" here (KEYS_BLOB_SHARE, _PLACE).
	 */
	TEST("the store: eight images, two blobs a world, each 0600, no label");
	ok = count_all(store) == 8 + 2 * NWORLD && all_mode(store, 0600);
	for (i = 0; ok && i < 5; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", store, im[i].label);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
			ok = 0;
		else {
			/* The LUKS2 label field, 48 bytes at 24: all zero. */
			ok = pread(fd, buf, 512, 0) == 512 &&
			    memcmp(buf, "LUKS\xba\xbe", 6) == 0;
			for (j = 24; ok && j < 24 + 48; j++)
				if (buf[j] != 0)
					ok = 0;
			(void)close(fd);
		}
	}
	if (ok)
		PASS();
	else
		FAILM("wrong images or modes, or an image carries a label");

	TEST("each root opens with keys_data_key(master, its label)");
	ok = 1;
	for (i = 0; i < 5; i++) {
		if (im[i].home)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", store, im[i].label);
		j = im[i].world == 0 ? 0 : im[i].world + 1;
		if (keys_data_key(master[j], im[i].label, vkey) != 0 ||
		    open_is_xfs(p, vkey) != 1)
			ok = 0;
	}
	if (ok)
		PASS();
	else
		FAILM("a root did not open to the 4096-sector xfs");

	/*
	 * Each world's kernel store: at the name its master gives it, opened
	 * by keys_data_key of that name, the fixture's kernels laid whole --
	 * the index and its signature byte for byte, each blob its digest,
	 * nothing else, no kernel.new.
	 */
	TEST("each kernel store: its master's name and key, laid whole");
	ok = 1;
	for (i = 0; ok && i < NWORLD; i++) {
		char	kn[KEYS_BLOB_NAME_LEN + 1], hex[SHA256_HEX];
		uint8_t	*a, *b;
		size_t	 al, bl;

		j = i == 0 ? 0 : i + 1;
		ok = keys_blob_name(master[j], KEYS_BLOB_KERNELS, NULL,
		    kn) == 0 && keys_data_key(master[j], kn, vkey) == 0;
		(void)snprintf(p, sizeof(p), "%s/%s", store, kn);
		if (!ok || dom0_mount(p, vkey, "kern", &dci, imnt,
		    sizeof(imnt)) != 0) {
			ok = 0;
			break;
		}
		(void)snprintf(p, sizeof(p), "%s/kernel", imnt);
		ok = count_all(p) == 4 && count_all(imnt) == 1;
		for (n = 0; ok && n < 2; n++) {
			(void)snprintf(p, sizeof(p), "%s/kernel/%s", imnt,
			    n == 0 ? "index" : "index.sig");
			(void)snprintf(q, sizeof(q), "%s/%s", kdir,
			    n == 0 ? "index" : "index.sig");
			a = slurp(p, &al);
			b = slurp(q, &bl);
			ok = a != NULL && b != NULL && al == bl &&
			    memcmp(a, b, al) == 0;
			free(a);
			free(b);
		}
		for (n = 0; ok && n < 2; n++) {
			(void)snprintf(p, sizeof(p), "%s/kernel/%s", imnt,
			    ksha[n]);
			if ((a = slurp(p, &al)) == NULL) {
				ok = 0;
				break;
			}
			sha256_hex(a, al, hex);
			free(a);
			ok = strcmp(hex, ksha[n]) == 0;
		}
		dom0_umount(imnt, &dci);
	}
	if (ok)
		PASS();
	else
		FAILM("a kernel store is missing, keyed wrong, or not whole");

	TEST("each home opens with its home blob's key");
	(void)snprintf(p, sizeof(p), "%s/ab.home", store);
	(void)snprintf(q, sizeof(q), "%s/rescue.home", store);
	if (open_blob(esp, master[3], KEYS_BLOB_HOME, NULL, home[2],
	    sizeof(home[2])) == KEYS_HOME_KEY_LEN &&
	    open_is_xfs(p, home[0]) == 1 && open_is_xfs(q, home[2]) == 1)
		PASS();
	else
		FAILM("a home did not open");

	TEST("another image's key does not open an image");
	(void)snprintf(q, sizeof(q), "%s/ab.a", store);
	if (keys_data_key(master[0], longl, vkey) == 0 &&
	    open_is_xfs(q, vkey) == 0 && open_is_xfs(p, home[2]) == 0)
		PASS();
	else
		FAILM("a wrong key opened an image");

	TEST("a filled root holds its fill's mark, only it; no xfs label");
	if (keys_data_key(master[0], "ab.a", vkey) == 0 &&
	    dom0_mount(q, vkey, "root", &dci, imnt, sizeof(imnt)) == 0) {
		(void)snprintf(p, sizeof(p), "%s/mark", imnt);
		ok = holds(p, "filled\n") && count_all(imnt) == 1 &&
		    (fd = open(dci.node, O_RDONLY | O_CLOEXEC)) >= 0;
		if (ok) {
			ok = pread(fd, buf, 512, 0) == 512;
			for (j = 108; ok && j < 120; j++)
				if (buf[j] != 0)
					ok = 0;
			(void)close(fd);
		}
		dom0_umount(imnt, &dci);
	} else
		ok = 0;
	if (ok)
		PASS();
	else
		FAILM("the mark is missing, something else is there, or a "
		    "label");

	TEST("an unfilled image is an empty xfs");
	(void)snprintf(p, sizeof(p), "%s/rescue.home", store);
	if (dom0_mount(p, home[2], "empty", &dci, imnt, sizeof(imnt)) == 0) {
		ok = count_all(imnt) == 0;
		dom0_umount(imnt, &dci);
	} else
		ok = 0;
	if (ok)
		PASS();
	else
		FAILM("the unfilled image is not empty");

	TEST("a filled home is the session uid's, 0700");
	(void)snprintf(p, sizeof(p), "%s/ab.home", store);
	if (dom0_mount(p, home[0], "home", &dci, imnt, sizeof(imnt)) == 0) {
		struct stat	sb;

		ok = stat(imnt, &sb) == 0 && sb.st_uid == HOME_UID &&
		    sb.st_gid == HOME_UID && (sb.st_mode & 07777) == 0700;
		dom0_umount(imnt, &dci);
	} else
		ok = 0;
	if (ok)
		PASS();
	else
		FAILM("the home's owner or mode is wrong");

	TEST("a fill of the most words gets them in order, the mount last");
	(void)snprintf(p, sizeof(p), "%s/%s", store, longl);
	ok = 0;
	if (keys_data_key(master[0], longl, vkey) == 0 &&
	    dom0_mount(p, vkey, "argv", &dci, imnt, sizeof(imnt)) == 0) {
		uint8_t	*a;
		char	 want[512];
		size_t	 wl = 0;

		for (i = 3; i < PROVISION_FILL_ARGS_MAX; i++)
			wl += (size_t)snprintf(want + wl, sizeof(want) - wl,
			    "%s\n", argvfill[i]);
		(void)snprintf(p, sizeof(p), "%s/argv", imnt);
		if ((a = slurp(p, &n)) != NULL) {
			/* The mount, "/tmp/.swmmntXXXXXX" and a newline. */
			ok = n == wl + sizeof(PROVISION_MNT_TEMPLATE) &&
			    memcmp(a, want, wl) == 0 &&
			    memcmp(a + wl, "/tmp/.swmmnt", 12) == 0 &&
			    a[n - 1] == '\n';
			free(a);
		}
		dom0_umount(imnt, &dci);
	}
	if (ok)
		PASS();
	else
		FAILM("a word is missing or out of order, or the mount is "
		    "not last");

	TEST("swmdata mounts noexec,nosuid,nodev; an image nosuid,nodev, exec");
	(void)snprintf(p, sizeof(p), "%s/decoy", store);
	ok = 0;
	if (keys_data_key(master[2], "decoy", vkey) == 0 &&
	    dom0_mount(p, vkey, "flags", &dci, imnt, sizeof(imnt)) == 0) {
		FILE	*f;
		char	*line = NULL;
		size_t	 cap = 0;
		int	 nl = 0, swmok = 0, imgok = 0;

		(void)snprintf(p, sizeof(p), "%s/mounts", imnt);
		if ((f = fopen(p, "r")) != NULL) {
			while (getline(&line, &cap, f) > 0) {
				int	sd = strstr(line, "nosuid") != NULL &&
				    strstr(line, "nodev") != NULL;

				nl++;
				if (strstr(line, "noexec") != NULL)
					swmok = sd;
				else
					imgok = sd;
			}
			free(line);
			(void)fclose(f);
		}
		(void)snprintf(p, sizeof(p), "%s/ran", imnt);
		/* swmdata's and its own, beside any there before. */
		ok = nl == 2 + swm_mounts_before && swmok && imgok &&
		    holds(p, "ran\n");
		dom0_umount(imnt, &dci);
	}
	if (ok)
		PASS();
	else
		FAILM("the mount flags are wrong, or nothing ran from the "
		    "image");

	dom0_umount(smnt, &dcs);
	swm_mounted = 0;

	/* ---- a swmdata with no images: formatted, its store empty ---- */
	TEST("a swmdata with no images: its store holds two blobs a world only");
	(void)snprintf(q, sizeof(q), "%s/swm-empty.img", dir);
	stick(w);
	in = install_of(esp, w, NWORLD);
	in.swmdata = q;
	ok = close(open(q, O_WRONLY | O_CREAT | O_EXCL, 0600)) == 0 &&
	    truncate(q, SWMDATA_BYTES) == 0 &&
	    (in.esp = fresh_esp(p, sizeof(p))) != NULL &&
	    reprovision(&in) == 0 &&
	    unwrap(p, "marco", "banana12", master[0]) == 0 &&
	    open_blob(p, master[0], KEYS_BLOB_DISK, NULL, disk,
	    sizeof(disk)) == KEYS_DISK_KEY_LEN &&
	    dom0_mount(q, disk, "swmempty", &dcs, smnt, sizeof(smnt)) == 0;
	if (ok) {
		struct stat	sb;

		(void)snprintf(store, sizeof(store), "%s/%s", smnt,
		    SESSION_IMAGE_STORE);
		ok = lstat(store, &sb) == 0 && S_ISDIR(sb.st_mode) &&
		    (sb.st_mode & 07777) == 0755 &&
		    count_all(store) == 2 * NWORLD;
		dom0_umount(smnt, &dcs);
	}
	if (ok && nothing_left())
		PASS();
	else
		FAILM("refused, or the store is wrong");

	TEST("no loop device is left on the test's files");
	if (no_loops())
		PASS();
	else
		FAILM("a loop device is left");

cleanup:
	if (swm_mounted)
		dom0_umount(smnt, &dcs);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(home, sizeof(home));
	explicit_bzero(vkey, sizeof(vkey));
	free(buf);
	for (n = 0; n < NSLOT; n++)
		free(signed_img[n]);
	free(signed_big);
	free(signed_arch);
	free(signed_hand);
	(void)snprintf(p, sizeof(p), "rm -rf '%s'", dir);
	(void)system(p);
	return (tally_done());
}
