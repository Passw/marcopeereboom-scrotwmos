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
 * test_monitor_keys -- the monitor's held-master module.  We drive the
 * ingest/derive/verify core with a hand-built handoff blob, confirm it fails
 * closed before ingest, then the handoff file read (monitor_keys_load): good
 * and missing; wrong size, bad payload and open mode (refused, destroyed);
 * wrong owner, hard link, symlink and non-regular files (refused, left
 * alone).  The qemu boot tests prove the kernel side: the stub's initrd
 * unpacked to KEYS_HANDOFF_PATH.
 *
 * The world's share: its blob in the store opens under the held master to
 * its key and label; no master, no blob or one that says none is none;
 * one sealed under another master, not of the one length, or naming a
 * label the store would not take, or bad args, refused.  As root, in a
 * mount namespace and a root of the test's own (a store at
 * SESSION_IMAGE_ROOT, /dev bound, /run a tmpfs), the monitor's boot step
 * (monitor_share_open) maps a share image from its blob and mounts it
 * xfs, nosuid and nodev, at SESSION_SHARE_ROOT; the close takes it down;
 * a world whose blob says none gets nothing mounted.
 */

#define _GNU_SOURCE	/* unshare, ST_NODEV */

#include "lib/libsession/monitor_keys.h"
#include "lib/libsession/world_mark.h"
#include "tally.h"

/* The words' FNV-1a (test_mark): a word moved changes every mark. */
#define WORDS_FNV	0x08be272au
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/privsep.h"
#include "lib/libsession/session.h"
#include "lib/libkeys/keys.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <sys/wait.h>

#include <sched.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
eq(const uint8_t *a, const uint8_t *b, size_t n)
{
	return (memcmp(a, b, n) == 0);
}

/* Write len bytes of buf to path, mode mode (after umask 0). */
static int
put(const char *path, const uint8_t *buf, size_t len, mode_t mode)
{
	int	fd, ok;

	(void)unlink(path);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode)) < 0)
		return (0);
	ok = write(fd, buf, len) == (ssize_t)len;
	return (close(fd) == 0 && ok);
}

static int
gone(const char *path)
{
	struct stat	sb;

	return (lstat(path, &sb) != 0 && errno == ENOENT);
}

/* The file still holds len bytes equal to buf. */
static int
holds(const char *path, const uint8_t *buf, size_t len)
{
	uint8_t	in[KEYS_HANDOFF_LEN + 64];
	ssize_t	n;
	int	fd;

	if (len > sizeof(in) || (fd = open(path, O_RDONLY)) < 0)
		return (0);
	n = read(fd, in, sizeof(in));
	(void)close(fd);
	return (n == (ssize_t)len && eq(in, buf, len));
}

/*
 * monitor_keys_load: the file the kernel unpacked from the stub's initrd.
 * The monitor trusts only a file of its own uid (geteuid(): root in the
 * monitor, the test's uid here).  The files are written 0600: an owner that
 * is not root cannot open a 0400 file read-write, and the monitor (root)
 * can.  A zeroed-then-unlinked file is watched through an fd opened before
 * the load: the data it reads is the inode's.  Every case shares one temp
 * dir, which fx_done empties and removes whatever the cases left.
 */
struct fx {
	char		 dir[40];
	char		 path[64];
	char		 other[64];
	const uint8_t	*blob;
	uint8_t		 zero[KEYS_HANDOFF_LEN];
};

static int
fx_init(struct fx *f, const uint8_t *blob)
{
	memset(f, 0, sizeof(*f));
	(void)snprintf(f->dir, sizeof(f->dir),
	    "/tmp/test_monitor_keys.XXXXXX");
	if (mkdtemp(f->dir) == NULL)
		return (0);
	(void)snprintf(f->path, sizeof(f->path), "%s/swm-handoff", f->dir);
	(void)snprintf(f->other, sizeof(f->other), "%s/other", f->dir);
	f->blob = blob;
	return (1);
}

static void
fx_done(struct fx *f)
{
	(void)unlink(f->path);
	(void)rmdir(f->path);
	(void)unlink(f->other);
	(void)rmdir(f->dir);
}

/* Refused: the load fails and no master is held. */
static int
refused(const char *path)
{
	return (monitor_keys_load(path) == -1 && monitor_keys_have() == 0);
}

/* Missing, then good: ingested, the file zeroed (seen via fd), then gone. */
static void
load_good(struct fx *f)
{
	uint8_t	in[KEYS_HANDOFF_LEN];
	int	fd;

	monitor_keys_clear();
	tally_check(refused(f->path), "missing file: no handoff, no master");

	tally_check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0600),
	    "write good file");
	fd = open(f->path, O_RDONLY);
	tally_check(monitor_keys_load(f->path) == 0 && monitor_keys_have() == 1,
	    "good file: master held");
	tally_check(fd >= 0 && pread(fd, in, sizeof(in),
	    0) == (ssize_t)sizeof(in) &&
	    eq(in, f->zero, sizeof(in)),
	    "good file: data overwritten with zeros");
	if (fd >= 0)
		(void)close(fd);
	tally_check(gone(f->path), "good file: unlinked");
	tally_check(monitor_keys_screen_verify("hunter2") == 0,
	    "good file: the held hash is the handoff's");
	monitor_keys_clear();
	explicit_bzero(in, sizeof(in));
}

/* The monitor's own file, but not a handoff: refused, destroyed. */
static void
load_destroyed(struct fx *f)
{
	uint8_t	big[KEYS_HANDOFF_LEN + 1], in[KEYS_HANDOFF_LEN];

	tally_check(put(f->path, f->blob, KEYS_HANDOFF_LEN - 1, 0600),
	    "write short file");
	tally_check(refused(f->path) && gone(f->path),
	    "short file: refused, destroyed");

	memset(big, 0x41, sizeof(big));
	memcpy(big, f->blob, KEYS_HANDOFF_LEN);
	tally_check(put(f->path, big, sizeof(big), 0600), "write long file");
	tally_check(refused(f->path) && gone(f->path),
	    "long file: refused, destroyed");

	memcpy(in, f->blob, sizeof(in));
	in[0] ^= 0xff;
	tally_check(put(f->path, in, sizeof(in), 0600), "write bad-magic file");
	tally_check(refused(f->path) && gone(f->path),
	    "bad magic: refused, destroyed");

	tally_check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0644),
	    "write 0644 file");
	tally_check(refused(f->path) && gone(f->path),
	    "group/other-readable: refused, destroyed");
	explicit_bzero(big, sizeof(big));
	explicit_bzero(in, sizeof(in));
}

/*
 * Not a file the monitor solely owns: refused, left alone.  Another
 * owner's file needs root to make (chown); unprivileged, that case is a
 * skip, and check-root runs it under FAIL_ON_SKIP.
 */
static void
load_left_alone(struct fx *f)
{
	if (geteuid() != 0)
		tally_skip_note(2, "wrong owner (needs root to chown)");
	else {
		tally_check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0600) &&
		    chown(f->path, 1, 1) == 0, "write a file of uid 1");
		tally_check(refused(f->path) &&
		    holds(f->path, f->blob, KEYS_HANDOFF_LEN),
		    "wrong owner: refused, untouched");
		(void)unlink(f->path);
	}

	tally_check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0600) &&
	    link(f->path, f->other) == 0, "write hard-linked file");
	tally_check(refused(f->path) && holds(f->path, f->blob,
	    KEYS_HANDOFF_LEN) &&
	    holds(f->other, f->blob, KEYS_HANDOFF_LEN),
	    "hard link: refused, both names untouched");
	(void)unlink(f->path);
	(void)unlink(f->other);

	tally_check(put(f->other, f->blob, KEYS_HANDOFF_LEN, 0400) &&
	    symlink(f->other, f->path) == 0, "write symlink to a good file");
	tally_check(refused(f->path) && !gone(f->path) &&
	    holds(f->other, f->blob, KEYS_HANDOFF_LEN),
	    "symlink: refused, never followed, target untouched");
	(void)unlink(f->path);
	(void)unlink(f->other);

	tally_check(mkdir(f->path, 0700) == 0, "make a directory at the name");
	tally_check(refused(f->path) && !gone(f->path),
	    "directory: refused, untouched");
	(void)rmdir(f->path);

	/* Linux opens a FIFO O_RDWR without blocking, O_NONBLOCK or not:
	 * this proves the refusal, not the flag. */
	tally_check(mkfifo(f->path, 0600) == 0, "make a fifo at the name");
	tally_check(refused(f->path) && !gone(f->path),
	    "fifo: refused, untouched");
	(void)unlink(f->path);
}

/*
 * The world's mark (world_mark.h): none with no master; from the master
 * by its own label, the same each time, another's from another master;
 * its 256 words lowercase, short and each once, in an order that never
 * moves (their FNV-1a, joined by spaces); its eight colors opaque, apart,
 * none the lock's green; its tag packed and unpacked whole.
 */
static void
test_mark(const uint8_t blob[KEYS_HANDOFF_LEN])
{
	uint8_t			 other[KEYS_HANDOFF_LEN], master[KEYS_MASTER_LEN];
	uint8_t			 screen[KEYS_SCREEN_HASH_LEN];
	uint8_t			 disk[KEYS_DISK_KEY_LEN], key[KEYS_DATA_KEY_LEN];
	struct world_mark	 m, m2, u, want;
	uint32_t		 h = 2166136261u;
	const char		*w, *p;
	int			 i, j, ok;

	tally_check(monitor_keys_mark(&m) == -1, "mark: none with no master");
	tally_check(monitor_keys_ingest(blob, KEYS_HANDOFF_LEN) == 0 &&
	    monitor_keys_mark(&m) == 0 && monitor_keys_mark(&m2) == 0 &&
	    memcmp(&m, &m2, sizeof(m)) == 0, "mark: the same each time");
	memset(master, 0x33, sizeof(master));
	tally_check(keys_data_key(master, MONITOR_KEYS_MARK_ID, key) == 0,
	    "mark key");
	world_mark_from(key, &want);
	tally_check(memcmp(&m, &want, sizeof(m)) == 0 && m.colour == key[2] % 8,
	    "mark: the master's, by its own label");
	monitor_keys_clear();

	memset(master, 0x44, sizeof(master));
	memset(disk, 0x5a, sizeof(disk));
	tally_check(keys_screen_hash(master, "hunter2", screen) == 0 &&
	    keys_handoff_build(master, screen, disk, NULL, other) == 0 &&
	    monitor_keys_ingest(other, sizeof(other)) == 0 &&
	    monitor_keys_mark(&m2) == 0 && memcmp(&m, &m2, sizeof(m)) != 0,
	    "mark: another world's is another");
	monitor_keys_clear();
	explicit_bzero(other, sizeof(other));
	explicit_bzero(key, sizeof(key));

	ok = 1;
	for (i = 0; i < WORLD_MARK_WORDS; i++) {
		w = world_mark_word((uint8_t)i);
		if (strlen(w) < 3 || strlen(w) > WORLD_MARK_WORD_MAX)
			ok = 0;
		for (p = w; *p != '\0'; p++)
			if (*p < 'a' || *p > 'z')
				ok = 0;
		for (j = 0; j < i; j++)
			if (strcmp(w, world_mark_word((uint8_t)j)) == 0)
				ok = 0;
		for (p = w; *p != '\0'; p++)
			h = (h ^ (uint8_t)*p) * 16777619u;
		h = (h ^ ' ') * 16777619u;
	}
	tally_check(ok,
	    "mark: 256 words, lowercase, 3 to 7 letters, each once");
	tally_check(h == WORDS_FNV, "mark: the words never move");

	ok = 1;
	for (i = 0; i < WORLD_MARK_COLOURS; i++) {
		if (world_mark_argb((uint8_t)i) >> 24 != 0xff ||
		    world_mark_argb((uint8_t)i) == 0xff33ff33u)
			ok = 0;
		for (j = 0; j < i; j++)
			if (world_mark_argb((uint8_t)i) ==
			    world_mark_argb((uint8_t)j))
				ok = 0;
	}
	tally_check(ok,
	    "mark: eight opaque colors, apart, none the lock's green");

	m.word[0] = 0xff;
	m.word[1] = 0x01;
	m.colour = 7;
	tally_check(world_mark_pack(&m) == 0x0701ff &&
	    world_mark_unpack(world_mark_pack(&m), &u) == 0 &&
	    memcmp(&m, &u, sizeof(m)) == 0, "mark: packed and unpacked whole");
	tally_check(world_mark_unpack(0x080000, &u) == -1 &&
	    world_mark_unpack(1ULL << 63, &u) == -1,
	    "mark: no color past eight unpacks");
}

static void
test_load_file(const uint8_t blob[KEYS_HANDOFF_LEN])
{
	struct fx	f;

	printf("--- handoff file ---\n");
	(void)umask(0);
	if (!fx_init(&f, blob)) {
		tally_check(0, "mkdtemp");
		return;
	}
	load_good(&f);
	load_destroyed(&f);
	load_left_alone(&f);
	fx_done(&f);
}

/* The share image's label, and its key, in the tests below. */
#define SHARE_LABEL	"0123456789abcdef0123456789abcdef"
#define SHARE_BYTES	(400ULL << 20)	/* a LUKS2 header and a small xfs */

/*
 * key || label, NUL-padded to KEYS_SHARE_BLOB_LEN (less short bytes),
 * sealed under master as the world's share blob in dir; the name is
 * master's own unless under names it (another master's blob at this
 * one's name).  1 written.
 */
static int
share_put_len(const char *dir, const uint8_t *master, const uint8_t *under,
    const uint8_t *key, const char *label, size_t short_)
{
	uint8_t	pt[KEYS_SHARE_BLOB_LEN];
	uint8_t	env[sizeof(pt) + KEYS_BLOB_OVERHEAD];
	char	name[KEYS_BLOB_NAME_LEN + 1], path[256];
	size_t	len;

	if (keys_blob_name(master, KEYS_BLOB_SHARE, NULL, name) != 0)
		return (0);
	memset(pt, 0, sizeof(pt));
	memcpy(pt, key, KEYS_SHARE_KEY_LEN);
	memcpy(pt + KEYS_SHARE_KEY_LEN, label, strlen(label));
	len = keys_blob_seal(under != NULL ? under : master, name, pt,
	    sizeof(pt) - short_, env, sizeof(env));
	(void)snprintf(path, sizeof(path), "%s/%s", dir, name);
	return (len > 0 && put(path, env, len, 0600));
}

static int
share_put(const char *dir, const uint8_t *master, const uint8_t *under,
    const uint8_t *key, const char *label)
{
	return (share_put_len(dir, master, under, key, label, 0));
}

/* Remove master's share blob from dir. */
static void
share_rm(const char *dir, const uint8_t *master)
{
	char	name[KEYS_BLOB_NAME_LEN + 1], path[256];

	if (keys_blob_name(master, KEYS_BLOB_SHARE, NULL, name) == 0 &&
	    snprintf(path, sizeof(path), "%s/%s", dir, name) > 0)
		(void)unlink(path);
}

/* monitor_keys_share: the world's share blob in the store, opened. */
static void
test_share_blob(const uint8_t blob[KEYS_HANDOFF_LEN],
    const uint8_t master[KEYS_MASTER_LEN])
{
	uint8_t	key[KEYS_SHARE_KEY_LEN], got[KEYS_SHARE_KEY_LEN];
	uint8_t	other[KEYS_MASTER_LEN], zero[KEYS_MASTER_LEN];
	char	dir[] = "/tmp/test_monitor_keys.share.XXXXXX";
	char	label[SESSION_IMAGE_LABEL_MAX + 1];
	int	fd;

	printf("--- the share blob ---\n");
	memset(key, 0x7c, sizeof(key));
	memset(other, 0x44, sizeof(other));
	memset(zero, 0, sizeof(zero));
	if (mkdtemp(dir) == NULL || (fd = open(dir, O_RDONLY |
	    O_DIRECTORY)) < 0) {
		tally_check(0, "the store");
		return;
	}
	/* A cleared master is zeros: a blob under zeros opens nothing. */
	monitor_keys_clear();
	tally_check(share_put(dir, master, NULL, key, SHARE_LABEL) &&
	    share_put(dir, zero, NULL, key, SHARE_LABEL) &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == 1, "share: no master, no share");
	share_rm(dir, zero);
	tally_check(monitor_keys_ingest(blob, KEYS_HANDOFF_LEN) == 0 &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == 0 && eq(got, key, sizeof(key)) &&
	    strcmp(label, SHARE_LABEL) == 0,
	    "share: the blob opens to its key and label");
	tally_check(monitor_keys_share(fd, got, sizeof(got) - 1, label,
	    sizeof(label)) == -1 && monitor_keys_share(fd, got, sizeof(got),
	    label, SESSION_IMAGE_LABEL_MAX) == -1, "share: bad args refused");
	tally_check(share_put(dir, master, other, key, SHARE_LABEL) &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == -1,
	    "share: a blob sealed under another master does not open");
	tally_check(share_put_len(dir, master, NULL, key, SHARE_LABEL, 1) &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == -1, "share: a blob not of the one length");
	memset(got, 0, sizeof(got));
	tally_check(share_put(dir, master, NULL, got, "") &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == 1, "share: a blob that says none is none");
	tally_check(share_put(dir, master, NULL, key, "a/b") &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == -1 && share_put(dir, master, NULL, key, "..") &&
	    monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == -1, "share: a label the store would not take");
	share_rm(dir, master);
	tally_check(monitor_keys_share(fd, got, sizeof(got), label,
	    sizeof(label)) == 1, "share: a world with no blob has none");
	monitor_keys_clear();
	explicit_bzero(got, sizeof(got));
	(void)close(fd);
	(void)rmdir(dir);
}

/* Run argv, its output to /dev/null; 1 if it exits 0. */
static int
run(const char *const argv[])
{
	pid_t	pid;
	int	st, null;

	if ((pid = fork()) == 0) {
		null = open("/dev/null", O_WRONLY);
		(void)dup2(null, 1);
		(void)dup2(null, 2);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

/*
 * In root/: the store with the share image (a LUKS2 magic, then an xfs in
 * its data area, under key) and the world's blob; /dev bound, /run a
 * tmpfs.  In the caller's namespace, which must be its own.  1 made.
 */
static int
share_root(const char *root, const uint8_t *master, const uint8_t *key)
{
	static const uint8_t	 magic[6] = { 'L', 'U', 'K', 'S', 0xba, 0xbe };
	struct dmcrypt		 dc;
	char			 p[512], store[256], node[256];
	const char		*mkfs[] = { "mkfs.xfs", "-q", "-f", node,
				    NULL };
	int			 fd, ok;

	(void)snprintf(store, sizeof(store), "%s" SESSION_IMAGE_ROOT, root);
	(void)snprintf(p, sizeof(p), "%s" SESSION_SWMDATA_ROOT, root);
	if (mkdir(p, 0755) != 0 || mkdir(store, 0755) != 0)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/dev", root);
	if (mkdir(p, 0755) != 0 || mount("/dev", p, NULL, MS_BIND | MS_REC,
	    NULL) != 0)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/run", root);
	/* Not nodev: the mapper nodes are made on it, as on the dom0's. */
	if (mkdir(p, 0755) != 0 || mount("tmpfs", p, "tmpfs", MS_NOSUID,
	    "mode=0755") != 0)
		return (0);
	(void)snprintf(node, sizeof(node), "%s/run/mkfs.node", root);
	(void)snprintf(p, sizeof(p), "%s/%s", store, SHARE_LABEL);
	if ((fd = open(p, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0)
		return (0);
	if (write(fd, magic, sizeof(magic)) != (ssize_t)sizeof(magic) ||
	    ftruncate(fd, (off_t)SHARE_BYTES) != 0) {
		(void)close(fd);
		return (0);
	}
	/* dmcrypt_open owns fd. */
	if (dmcrypt_open(fd, key, KEYS_SHARE_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, &dc) != 0)
		return (0);
	ok = run(mkfs);
	(void)dmcrypt_close(&dc);
	return (ok && share_put(store, master, NULL, key, SHARE_LABEL));
}

/* Is path a mount of its own: not its parent's device. */
static int
mounted(const char *path)
{
	struct stat	a, b;

	return (stat(path, &a) == 0 && stat("/", &b) == 0 &&
	    a.st_dev != b.st_dev);
}

/*
 * The child's legs, in root (a chroot of its own namespace): the share
 * from the world's blob, then the world with a blob that says none.
 * Its failures.
 */
static int
share_legs(const char *root, const uint8_t blob[KEYS_HANDOFF_LEN],
    const uint8_t master[KEYS_MASTER_LEN])
{
	static const char	node[] = "/run/scrotwmos/img/.share";
	uint8_t			none[KEYS_SHARE_KEY_LEN];
	struct statfs		sf;
	struct statvfs		sv;

	if (chroot(root) != 0 || chdir("/") != 0) {
		tally_check(0, "share: chroot");
		return (tally_failed());
	}
	tally_check(monitor_keys_ingest(blob, KEYS_HANDOFF_LEN) == 0 &&
	    monitor_share_open() == 0,
	    "share: the monitor maps and mounts the world's share");
	tally_check(mounted(SESSION_SHARE_ROOT) && statfs(SESSION_SHARE_ROOT,
	    &sf) == 0 && sf.f_type == 0x58465342 &&
	    statvfs(SESSION_SHARE_ROOT, &sv) == 0 &&
	    (sv.f_flag & (ST_NOSUID | ST_NODEV)) == (ST_NOSUID | ST_NODEV),
	    "%s", "share: xfs at " SESSION_SHARE_ROOT ", nosuid and nodev");
	monitor_share_close();
	tally_check(!mounted(SESSION_SHARE_ROOT) && access(node, F_OK) != 0,
	    "share: the close unmounts it and takes its mapping down");
	memset(none, 0, sizeof(none));
	tally_check(share_put(SESSION_IMAGE_ROOT, master, NULL, none, "") &&
	    monitor_share_open() == 1 && !mounted(SESSION_SHARE_ROOT) &&
	    access(node, F_OK) != 0,
	    "share: a world whose blob says none: nothing mapped or mounted");
	share_rm(SESSION_IMAGE_ROOT, master);
	(void)unlink(SESSION_IMAGE_ROOT "/" SHARE_LABEL);
	monitor_share_close();
	monitor_keys_clear();
	return (tally_failed());
}

/*
 * As root: the monitor's boot step on a store of the test's own, in a
 * child with its own mount namespace, so nothing it mounts reaches the
 * host; the mappings it makes are closed before it exits.
 */
static void
test_share_mount(const uint8_t blob[KEYS_HANDOFF_LEN],
    const uint8_t master[KEYS_MASTER_LEN])
{
	uint8_t	key[KEYS_SHARE_KEY_LEN];
	char	root[] = "/var/tmp/test_monitor_share.XXXXXX", p[256];
	pid_t	pid;
	int	st;

	printf("--- the share, mounted ---\n");
	if (geteuid() != 0) {
		tally_skip_note(2,
		    "the share mounted (needs root: dm-crypt, mounts)");
		return;
	}
	memset(key, 0x5d, sizeof(key));
	if (mkdtemp(root) == NULL) {
		tally_check(0, "share: mkdtemp");
		return;
	}
	fflush(stdout);
	if ((pid = fork()) == 0) {
		if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL,
		    MS_REC | MS_PRIVATE, NULL) != 0 ||
		    !share_root(root, master, key)) {
			tally_check(0, "share: a root of the test's own");
			fflush(stdout);
			_exit(1);
		}
		st = share_legs(root, blob, master) != 0;
		fflush(stdout);
		_exit(st);
	}
	tally_check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "share: the legs in their own namespace");
	/* Its mounts went with it; what it left on disk goes here. */
	(void)snprintf(p, sizeof(p), "%s" SESSION_IMAGE_ROOT "/" SHARE_LABEL,
	    root);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s" SESSION_IMAGE_ROOT, root);
	share_rm(p, master);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s" SESSION_SWMDATA_ROOT, root);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s" SESSION_SHARE_ROOT, root);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/dev", root);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/run", root);
	(void)rmdir(p);
	tally_check(rmdir(root) == 0, "share: nothing of it is left");
}

/* path's bytes, made anew. */
static int
put_file(const char *path, const void *p, size_t len)
{
	int	fd, ok;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0644)) < 0)
		return (0);
	ok = write(fd, p, len) == (ssize_t)len;
	return (close(fd) == 0 && ok);
}

/*
 * The world's file as the monitor seals it (monitor_keys_world_seal):
 * a session's place record, the world's settings and Wi-Fi networks
 * from the world's record in the store, the dom0's config read whole
 * off its root; opened by the place header's home key to the master and
 * all of them.  A dom0.conf too long, or no hostname, or no master held:
 * none sealed.
 */
static void
test_world_seal(const uint8_t blob[KEYS_HANDOFF_LEN],
    const uint8_t master[KEYS_MASTER_LEN])
{
	static struct keys_place_rec	w, r;
	static struct keys_world_state	s;
	static uint8_t			out[KEYS_WORLD_LEN];
	static uint8_t			body[KEYS_WORLD_BODY_LEN];
	static char			big[KEYS_CONFIG_CONF_MAX + 1];
	static uint8_t			rb[KEYS_PLACE_REC_LEN];
	uint8_t				hk[KEYS_HOME_KEY_LEN];
	uint8_t				got[KEYS_MASTER_LEN];
	struct keys_place		q;
	char				store[] = "/tmp/tmk.ws.XXXXXX";
	char				root[] = "/tmp/tmk.wr.XXXXXX";
	char				p[PATH_MAX];
	char				name[KEYS_BLOB_NAME_LEN + 1];
	uint64_t			gen;
	size_t				n;
	int				sfd = -1, rfd = -1, ok;

	printf("--- the world's file ---\n");
	memset(hk, 0x6b, sizeof(hk));
	ok = mkdtemp(store) != NULL && mkdtemp(root) != NULL &&
	    (sfd = open(store, O_RDONLY | O_DIRECTORY)) >= 0 &&
	    (rfd = open(root, O_RDONLY | O_DIRECTORY)) >= 0 &&
	    mkdirat(rfd, "etc", 0755) == 0 &&
	    mkdirat(rfd, "etc/scrotwmos", 0755) == 0;
	(void)snprintf(p, sizeof(p), "%s/" KEYS_CONFIG_CONF_FILE, root);
	ok = ok && put_file(p, "points = on\n", 12);
	(void)snprintf(p, sizeof(p), "%s/" KEYS_CONFIG_HOST_FILE, root);
	ok = ok && put_file(p, "alpha\n", 6) &&
	    monitor_keys_ingest(blob, KEYS_HANDOFF_LEN) == 0;
	/* The world's record: its settings, its Wi-Fi network, the phrase's. */
	memset(&w, 0, sizeof(w));
	w.settings.speed = 3;
	w.phrase = 1792900000;
	memcpy(w.wifi[0].ssid, "home", 4);
	w.wifi[0].ssid_len = 4;
	(void)strlcpy(w.wifi[0].pass, "wifipass", sizeof(w.wifi[0].pass));
	/* A session's: its place, none of the world's networks. */
	memset(&r, 0, sizeof(r));
	r.kind = KEYS_PLACE_USB;
	(void)strlcpy(r.addr, "usb:1234/marco", sizeof(r.addr));
	ok = ok && monitor_keys_place_write(sfd, &w) == 0 &&
	    keys_place_new(&r.place, hk, "home-marco") == 0 &&
	    keys_place_header(&r.place, "pw", r.hdr, sizeof(r.hdr)) ==
	    KEYS_PLACE_HDR_LEN;
	/* As the store gives it back: a record keeps no home key. */
	ok = ok && keys_place_rec_build(&r, rb) == 0 &&
	    keys_place_rec_parse(rb, sizeof(rb), &r) == 0;
	tally_check(ok && r.place.home[0] == 0 && monitor_keys_world_seal(rfd,
	    sfd, &r, r.place.home, 7, out, sizeof(out)) == 0, "world: a "
	    "record from the store keeps no home key: none sealed under zeros");
	tally_check(ok && monitor_keys_world_seal(rfd, sfd, &r, hk, 7, out,
	    sizeof(out)) == KEYS_WORLD_LEN &&
	    keys_place_open(r.hdr, sizeof(r.hdr), "pw", NULL, &q) == 0 &&
	    keys_world_open(out, sizeof(out), q.home, NULL, got, &gen, body,
	    sizeof(body), &n) == 0 &&
	    eq(got, master, KEYS_MASTER_LEN) && gen == 7 &&
	    keys_world_state_parse(body, n, &s) == 0 &&
	    strcmp(s.rec.addr, "usb:1234/marco") == 0 &&
	    s.rec.settings.speed == 3 && s.rec.wifi[0].ssid_len == 4 &&
	    strcmp(s.rec.wifi[0].pass, "wifipass") == 0 &&
	    s.rec.phrase == 1792900000 && s.conflen == 12 &&
	    memcmp(s.conf, "points = on\n", 12) == 0 && s.hostlen == 5 &&
	    memcmp(s.host, "alpha", 5) == 0, "world: sealed under the held "
	    "master, opened as a new box opens it, the password, the header, "
	    "its home key: the session's place, the world's settings, Wi-Fi "
	    "and the phrase's time, the dom0's config, the "
	    "hostname's newline left");
	memset(big, 'x', sizeof(big));
	(void)snprintf(p, sizeof(p), "%s/" KEYS_CONFIG_CONF_FILE, root);
	tally_check(put_file(p, big, sizeof(big)) &&
	    monitor_keys_world_seal(rfd, sfd, &r, hk, 7, out, sizeof(out)) == 0,
	    "world: a dom0.conf too long, none sealed");
	(void)put_file(p, "points = on\n", 12);
	(void)snprintf(p, sizeof(p), "%s/" KEYS_CONFIG_HOST_FILE, root);
	tally_check(unlink(p) == 0 && monitor_keys_world_seal(rfd, sfd, &r,
	    hk, 7, out, sizeof(out)) == 0, "world: no hostname, none sealed");
	(void)put_file(p, "alpha", 5);
	monitor_keys_clear();
	tally_check(monitor_keys_world_seal(rfd, sfd, &r, hk, 7, out,
	    sizeof(out)) == 0, "world: no master held, none sealed");
	explicit_bzero(&s, sizeof(s));
	explicit_bzero(&w, sizeof(w));
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(&q, sizeof(q));
	if (keys_blob_name(master, KEYS_BLOB_PLACE, NULL, name) == 0)
		(void)unlinkat(sfd, name, 0);
	(void)unlinkat(rfd, KEYS_CONFIG_CONF_FILE, 0);
	(void)unlinkat(rfd, KEYS_CONFIG_HOST_FILE, 0);
	(void)unlinkat(rfd, "etc/scrotwmos", AT_REMOVEDIR);
	(void)unlinkat(rfd, "etc", AT_REMOVEDIR);
	if (sfd >= 0)
		(void)close(sfd);
	if (rfd >= 0)
		(void)close(rfd);
	(void)rmdir(store);
	(void)rmdir(root);
}

/*
 * A hot-plug disk: its tag sealed and opened under
 * the held world, none with no world; its record written and read, its
 * count kept; no record is 1; a record of one id read for another opens
 * nothing; the crypt's key the world's own.
 */
static void
test_hot(const uint8_t blob[KEYS_HANDOFF_LEN],
    const uint8_t master[KEYS_MASTER_LEN])
{
	struct keys_hotplug	h, back;
	uint8_t			tag[KEYS_MEMBER_TAG_LEN];
	uint8_t			k1[KEYS_DATA_KEY_LEN], k2[KEYS_DATA_KEY_LEN];
	uint8_t			other[KEYS_HOTPLUG_ID_LEN];
	char			dir[] = "/tmp/tmk.hot.XXXXXX";
	char			name[KEYS_BLOB_NAME_LEN + 1];
	char			from[PATH_MAX], to[PATH_MAX];
	uint64_t		gen = 9;
	int			dfd = -1, made = 7;

	printf("--- hot-plug disks ---\n");
	memset(&h, 0, sizeof(h));
	memset(h.id, 0x42, sizeof(h.id));
	h.gen = 3;
	tally_check(monitor_keys_hot_seal(&h, tag) == -1 &&
	    monitor_keys_hot_rec(-1, h.id, &gen, &made) == 1 && gen == 0 &&
	    made == 1, "hot: no world, no tag, no record (made: none due)");
	tally_check(monitor_keys_ingest(blob, KEYS_HANDOFF_LEN) == 0 &&
	    monitor_keys_hot_seal(&h, tag) == 0 &&
	    monitor_keys_hot_open(tag, &back) == 0 && back.gen == 3 &&
	    memcmp(back.id, h.id, sizeof(h.id)) == 0 &&
	    keys_hotplug_open(master, tag, &back) == 0,
	    "hot: the tag sealed and opened under the held world");
	tally_check(mkdtemp(dir) != NULL && (dfd = open(dir, O_RDONLY |
	    O_DIRECTORY)) >= 0 && monitor_keys_hot_rec(dfd, h.id, &gen,
	    &made) == 1 && monitor_keys_hot_put(dfd, &h, 0) == 0 &&
	    monitor_keys_hot_rec(dfd, h.id, &gen, &made) == 0 && gen == 3 &&
	    made == 0 && monitor_keys_hot_put(dfd, &h, 1) == 0 &&
	    monitor_keys_hot_rec(dfd, h.id, &gen, &made) == 0 && made == 1,
	    "hot: no record is 1; one written reads its count and made back");
	/* The record moved to another id's name opens as no record of it. */
	memset(other, 0x43, sizeof(other));
	(void)keys_hotplug_name(master, h.id, name);
	(void)snprintf(from, sizeof(from), "%s/%s", dir, name);
	(void)keys_hotplug_name(master, other, name);
	(void)snprintf(to, sizeof(to), "%s/%s", dir, name);
	tally_check(rename(from, to) == 0 &&
	    monitor_keys_hot_rec(dfd, other, &gen, &made) == -1,
	    "hot: one disk's record under another's name opens nothing");
	tally_check(monitor_keys_hot_key(h.id, k1) == 0 &&
	    keys_hotplug_key(master, h.id, k2) == 0 &&
	    memcmp(k1, k2, sizeof(k1)) == 0, "hot: the crypt's key the world's");
	(void)unlink(to);
	if (dfd >= 0)
		(void)close(dfd);
	(void)rmdir(dir);
	monitor_keys_clear();
	explicit_bzero(k1, sizeof(k1));
	explicit_bzero(k2, sizeof(k2));
}


/*
 * dev.vm's uplink's consent: none with no world; one written reads back
 * whole; removed, none, and removed again, there was none; a file that
 * does not open is -1, read as no consent.
 */
static void
test_uplink(const uint8_t blob[KEYS_HANDOFF_LEN],
    const uint8_t master[KEYS_MASTER_LEN])
{
	struct monitor_uplink_rec	r, back;
	char				dir[] = "/tmp/tmk.uplink.XXXXXX";
	char				name[KEYS_BLOB_NAME_LEN + 1];
	char				path[PATH_MAX];
	int				dfd = -1, fd;

	printf("--- dev.vm's uplink ---\n");
	memset(&r, 0, sizeof(r));
	memset(r.id, 0x5a, sizeof(r.id));
	(void)strlcpy(r.vendor, "0bda", sizeof(r.vendor));
	(void)strlcpy(r.product, "8153", sizeof(r.product));
	tally_check(mkdtemp(dir) != NULL && (dfd = open(dir, O_RDONLY |
	    O_DIRECTORY)) >= 0 && monitor_keys_uplink(dfd, &back) == 1 &&
	    monitor_keys_uplink_put(dfd, &r) == -1 &&
	    monitor_keys_uplink_drop(dfd) == -1,
	    "uplink: no world, no consent, none written");
	tally_check(monitor_keys_ingest(blob, KEYS_HANDOFF_LEN) == 0 &&
	    monitor_keys_uplink(dfd, &back) == 1 &&
	    monitor_keys_uplink_put(dfd, &r) == 0 &&
	    monitor_keys_uplink(dfd, &back) == 0 &&
	    memcmp(&back, &r, sizeof(r)) == 0,
	    "uplink: none, then one written reads back whole");
	tally_check(monitor_keys_uplink_drop(dfd) == 0 &&
	    monitor_keys_uplink(dfd, &back) == 1 &&
	    monitor_keys_uplink_drop(dfd) == 1,
	    "uplink: removed, none, removed again: there was none");
	(void)keys_blob_name(master, KEYS_BLOB_UPLINK, NULL, name);
	(void)snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	tally_check(fd >= 0 && write(fd, "SWUL", 4) == 4 &&
	    close(fd) == 0 && monitor_keys_uplink(dfd, &back) == -1 &&
	    back.vendor[0] == '\0',
	    "uplink: a record that does not open is -1, no consent");
	(void)unlink(path);
	if (dfd >= 0)
		(void)close(dfd);
	(void)rmdir(dir);
	monitor_keys_clear();
}
int
main(void)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN], dgot[KEYS_DISK_KEY_LEN];
	uint8_t	home[KEYS_HOME_KEY_LEN], hgot[KEYS_HOME_KEY_LEN];
	uint8_t	zero[KEYS_DISK_KEY_LEN];
	uint8_t	blob[KEYS_HANDOFF_LEN], nohome[KEYS_HANDOFF_LEN];
	uint8_t	got[KEYS_DATA_KEY_LEN], want[KEYS_DATA_KEY_LEN];
	char	kname[KEYS_BLOB_NAME_LEN + 1], kwant[KEYS_BLOB_NAME_LEN + 1];

	tally_plan(95);
	printf("=== monitor_keys ===\n");

	memset(master, 0x33, sizeof(master));
	/* The screen hash the stub would travel: a real bcrypt over "hunter2". */
	tally_check(keys_screen_hash(master, "hunter2", screen) == 0,
	    "build screen hash");
	memset(disk, 0x5a, sizeof(disk));
	memset(home, 0x6b, sizeof(home));
	memset(zero, 0, sizeof(zero));
	tally_check(keys_handoff_build(master, screen, disk, home, blob) == 0,
	    "build handoff");
	tally_check(keys_handoff_build(master, screen, disk, NULL, nohome) == 0,
	    "build a handoff with no home key");

	/* Fail closed before ingest. */
	tally_check(monitor_keys_have() == 0, "no master before ingest");
	tally_check(monitor_keys_session_key("work", got, sizeof(got)) == -1,
	    "session_key fails with no master");
	tally_check(monitor_keys_screen_verify("hunter2") == -1,
	    "screen_verify fails with no master");
	tally_check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == -1,
	    "take_disk_key fails with no handoff");
	tally_check(monitor_keys_home_key(hgot, sizeof(hgot)) == -1,
	    "home_key fails with no handoff");

	/* Ingest the handoff. */
	tally_check(monitor_keys_ingest(blob, sizeof(blob)) == 0,
	    "ingest handoff");
	tally_check(monitor_keys_have() == 1, "master held after ingest");

	/* Derived session key equals keys_data_key(master, id). */
	tally_check(keys_data_key(master, "work", want) == 0,
	    "reference data_key");
	tally_check(monitor_keys_session_key("work", got, sizeof(got)) == 0 &&
	    eq(got, want, sizeof(got)), "session_key matches keys_data_key");
	/* Per-session separation. */
	tally_check(monitor_keys_session_key("browser", got,
	    sizeof(got)) == 0 &&
	    !eq(got, want, sizeof(got)), "session_key differs per session");
	/* Wrong outlen refused. */
	tally_check(monitor_keys_session_key("work", got,
	    sizeof(got) - 1) == -1,
	    "session_key refuses wrong outlen");

	/* The kernel store: its name and its key, as swmtool makes them. */
	tally_check(keys_blob_name(master, KEYS_BLOB_KERNELS, NULL,
	    kwant) == 0 &&
	    monitor_keys_kernels(kname, got, sizeof(got)) == 0 &&
	    strcmp(kname, kwant) == 0, "kernels: the name keys_blob_name's");
	tally_check(keys_data_key(master, kwant, want) == 0 && eq(got, want,
	    sizeof(got)), "kernels: the key keys_data_key of the name");
	tally_check(monitor_keys_kernels(kname, got, sizeof(got) - 1) == -1,
	    "kernels: a wrong keylen refused");

	/* Screen verify: right vs wrong password. */
	tally_check(monitor_keys_screen_verify("hunter2") == 0,
	    "screen_verify accepts the right password");
	tally_check(monitor_keys_screen_verify("hunter3") != 0,
	    "screen_verify rejects a wrong password");

	/* The disk key: handed out exactly once, then gone. */
	tally_check(monitor_keys_take_disk_key(dgot, sizeof(dgot) - 1) == -1,
	    "take_disk_key refuses wrong outlen (and keeps the key)");
	tally_check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == 0 &&
	    eq(dgot, disk, sizeof(dgot)), "take_disk_key returns the disk key");
	memset(dgot, 0, sizeof(dgot));
	tally_check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == -1 &&
	    eq(dgot, zero, sizeof(dgot)), "take_disk_key is one-shot");
	tally_check(monitor_keys_have() == 1,
	    "taking the disk key keeps the master");

	/* The home key: held for the boot, handed out as often as asked. */
	tally_check(monitor_keys_home_key(hgot, sizeof(hgot) - 1) == -1,
	    "home_key refuses wrong outlen");
	tally_check(monitor_keys_home_key(hgot, sizeof(hgot)) == 0 &&
	    eq(hgot, home, sizeof(hgot)), "home_key returns the home key");
	memset(hgot, 0, sizeof(hgot));
	tally_check(monitor_keys_home_key(hgot, sizeof(hgot)) == 0 &&
	    eq(hgot, home, sizeof(hgot)),
	    "home_key is not one-shot: a restarted session opens it again");
	explicit_bzero(hgot, sizeof(hgot));

	/*
	 * MADV_WIPEONFORK: a forked child (every session the monitor starts)
	 * must see no master at all -- not a zeroed one it would derive keys
	 * from.
	 */
	{
		struct keys_place_rec	*pr = monitor_keys_place_scratch();
		pid_t			 pid;
		int			 st;

		tally_check(pr != NULL,
		    "the place record's scratch, the master "
		    "held");
		if (pr != NULL)
			memset(pr->place.master, 0x5a,
			    sizeof(pr->place.master));
		fflush(stdout);
		if ((pid = fork()) == 0)
			_exit(pr != NULL && pr->place.master[0] == 0 &&
			    monitor_keys_have() == 0 &&
			    monitor_keys_session_key("work", got,
			    sizeof(got)) == -1 &&
			    monitor_keys_home_key(hgot, sizeof(hgot)) == -1 &&
			    monitor_keys_screen_verify("hunter2") == -1 ? 0 : 1);
		tally_check(pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0,
		    "a forked child holds no master (WIPEONFORK), nor the "
		    "place record a job forked from");
		tally_check(monitor_keys_have() == 1,
		    "the parent still holds the master after fork");
	}

	/* A malformed handoff is refused and leaves the current master intact. */
	tally_check(monitor_keys_ingest(blob, sizeof(blob) - 1) == -1,
	    "short handoff refused");
	tally_check(monitor_keys_have() == 1,
	    "held master survives a bad ingest");

	/* Clear wipes it; back to fail-closed. */
	monitor_keys_clear();
	tally_check(monitor_keys_have() == 0, "cleared");
	tally_check(monitor_keys_session_key("work", got, sizeof(got)) == -1,
	    "session_key fails after clear");
	tally_check(monitor_keys_kernels(kname, got, sizeof(got)) == 1,
	    "kernels: no world held, 1");
	tally_check(monitor_keys_home_key(hgot, sizeof(hgot)) == -1,
	    "home_key fails after clear");

	/* A world with no home image: the master, and no home key. */
	tally_check(monitor_keys_ingest(nohome, sizeof(nohome)) == 0 &&
	    monitor_keys_have() == 1, "ingest a handoff with no home key");
	tally_check(monitor_keys_home_key(hgot, sizeof(hgot)) == -1,
	    "home_key fails for a world with no home");
	monitor_keys_clear();
	explicit_bzero(nohome, sizeof(nohome));

	test_mark(blob);
	test_load_file(blob);
	test_share_blob(blob, master);
	test_share_mount(blob, master);
	test_world_seal(blob, master);
	test_hot(blob, master);
	test_uplink(blob, master);

	return (tally_done());
}
