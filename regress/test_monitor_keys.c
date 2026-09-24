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
 * test_monitor_keys -- the monitor's held-master module (M7 Design A).  We
 * drive the ingest/derive/verify core with a hand-built handoff blob, confirm
 * it fails closed before ingest, then the handoff file read
 * (monitor_keys_load): good and missing; wrong size, bad payload and open
 * mode (refused, destroyed); wrong owner, hard link, symlink and non-regular
 * files (refused, left alone).  The qemu boot tests prove the kernel side:
 * the stub's initrd unpacked to KEYS_HANDOFF_PATH.
 */

#include "lib/libsession/monitor_keys.h"
#include "lib/libkeys/keys.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	tests, passed, skipped;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond) {
		passed++;
		printf("  PASS: %s\n", what);
	} else {
		printf("  FAIL: %s\n", what);
	}
}

static void
skip(const char *what)
{
	skipped++;
	printf("  SKIP: %s\n", what);
}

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
	check(refused(f->path), "missing file: no handoff, no master");

	check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0600), "write good file");
	fd = open(f->path, O_RDONLY);
	check(monitor_keys_load(f->path) == 0 && monitor_keys_have() == 1,
	    "good file: master held");
	check(fd >= 0 && pread(fd, in, sizeof(in), 0) == (ssize_t)sizeof(in) &&
	    eq(in, f->zero, sizeof(in)),
	    "good file: data overwritten with zeros");
	if (fd >= 0)
		(void)close(fd);
	check(gone(f->path), "good file: unlinked");
	check(monitor_keys_screen_verify("hunter2") == 0,
	    "good file: the held hash is the handoff's");
	monitor_keys_clear();
	explicit_bzero(in, sizeof(in));
}

/* The monitor's own file, but not a handoff: refused, destroyed. */
static void
load_destroyed(struct fx *f)
{
	uint8_t	big[KEYS_HANDOFF_LEN + 1], in[KEYS_HANDOFF_LEN];

	check(put(f->path, f->blob, KEYS_HANDOFF_LEN - 1, 0600),
	    "write short file");
	check(refused(f->path) && gone(f->path),
	    "short file: refused, destroyed");

	memset(big, 0x41, sizeof(big));
	memcpy(big, f->blob, KEYS_HANDOFF_LEN);
	check(put(f->path, big, sizeof(big), 0600), "write long file");
	check(refused(f->path) && gone(f->path),
	    "long file: refused, destroyed");

	memcpy(in, f->blob, sizeof(in));
	in[0] ^= 0xff;
	check(put(f->path, in, sizeof(in), 0600), "write bad-magic file");
	check(refused(f->path) && gone(f->path),
	    "bad magic: refused, destroyed");

	check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0644), "write 0644 file");
	check(refused(f->path) && gone(f->path),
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
		skip("wrong owner (needs root to chown)");
	else {
		check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0600) &&
		    chown(f->path, 1, 1) == 0, "write a file of uid 1");
		check(refused(f->path) &&
		    holds(f->path, f->blob, KEYS_HANDOFF_LEN),
		    "wrong owner: refused, untouched");
		(void)unlink(f->path);
	}

	check(put(f->path, f->blob, KEYS_HANDOFF_LEN, 0600) &&
	    link(f->path, f->other) == 0, "write hard-linked file");
	check(refused(f->path) && holds(f->path, f->blob, KEYS_HANDOFF_LEN) &&
	    holds(f->other, f->blob, KEYS_HANDOFF_LEN),
	    "hard link: refused, both names untouched");
	(void)unlink(f->path);
	(void)unlink(f->other);

	check(put(f->other, f->blob, KEYS_HANDOFF_LEN, 0400) &&
	    symlink(f->other, f->path) == 0, "write symlink to a good file");
	check(refused(f->path) && !gone(f->path) &&
	    holds(f->other, f->blob, KEYS_HANDOFF_LEN),
	    "symlink: refused, never followed, target untouched");
	(void)unlink(f->path);
	(void)unlink(f->other);

	check(mkdir(f->path, 0700) == 0, "make a directory at the name");
	check(refused(f->path) && !gone(f->path),
	    "directory: refused, untouched");
	(void)rmdir(f->path);

	/* Linux opens a FIFO O_RDWR without blocking, O_NONBLOCK or not:
	 * this proves the refusal, not the flag. */
	check(mkfifo(f->path, 0600) == 0, "make a fifo at the name");
	check(refused(f->path) && !gone(f->path), "fifo: refused, untouched");
	(void)unlink(f->path);
}

static void
test_load_file(const uint8_t blob[KEYS_HANDOFF_LEN])
{
	struct fx	f;

	printf("--- handoff file ---\n");
	(void)umask(0);
	if (!fx_init(&f, blob)) {
		check(0, "mkdtemp");
		return;
	}
	load_good(&f);
	load_destroyed(&f);
	load_left_alone(&f);
	fx_done(&f);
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
	const char	*fos;

	printf("=== monitor_keys ===\n");

	memset(master, 0x33, sizeof(master));
	/* The screen hash the stub would travel: a real bcrypt over "hunter2". */
	check(keys_screen_hash(master, "hunter2", screen) == 0,
	    "build screen hash");
	memset(disk, 0x5a, sizeof(disk));
	memset(home, 0x6b, sizeof(home));
	memset(zero, 0, sizeof(zero));
	check(keys_handoff_build(master, screen, disk, home, blob) == 0,
	    "build handoff");
	check(keys_handoff_build(master, screen, disk, NULL, nohome) == 0,
	    "build a handoff with no home key");

	/* Fail closed before ingest. */
	check(monitor_keys_have() == 0, "no master before ingest");
	check(monitor_keys_session_key("work", got, sizeof(got)) == -1,
	    "session_key fails with no master");
	check(monitor_keys_screen_verify("hunter2") == -1,
	    "screen_verify fails with no master");
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == -1,
	    "take_disk_key fails with no handoff");
	check(monitor_keys_home_key(hgot, sizeof(hgot)) == -1,
	    "home_key fails with no handoff");

	/* Ingest the handoff. */
	check(monitor_keys_ingest(blob, sizeof(blob)) == 0, "ingest handoff");
	check(monitor_keys_have() == 1, "master held after ingest");

	/* Derived session key equals keys_data_key(master, id). */
	check(keys_data_key(master, "work", want) == 0, "reference data_key");
	check(monitor_keys_session_key("work", got, sizeof(got)) == 0 &&
	    eq(got, want, sizeof(got)), "session_key matches keys_data_key");
	/* Per-session separation. */
	check(monitor_keys_session_key("browser", got, sizeof(got)) == 0 &&
	    !eq(got, want, sizeof(got)), "session_key differs per session");
	/* Wrong outlen refused. */
	check(monitor_keys_session_key("work", got, sizeof(got) - 1) == -1,
	    "session_key refuses wrong outlen");

	/* Screen verify: right vs wrong password. */
	check(monitor_keys_screen_verify("hunter2") == 0,
	    "screen_verify accepts the right password");
	check(monitor_keys_screen_verify("hunter3") != 0,
	    "screen_verify rejects a wrong password");

	/* The disk key: handed out exactly once, then gone. */
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot) - 1) == -1,
	    "take_disk_key refuses wrong outlen (and keeps the key)");
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == 0 &&
	    eq(dgot, disk, sizeof(dgot)), "take_disk_key returns the disk key");
	memset(dgot, 0, sizeof(dgot));
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == -1 &&
	    eq(dgot, zero, sizeof(dgot)), "take_disk_key is one-shot");
	check(monitor_keys_have() == 1,
	    "taking the disk key keeps the master");

	/* The home key: held for the boot, handed out as often as asked. */
	check(monitor_keys_home_key(hgot, sizeof(hgot) - 1) == -1,
	    "home_key refuses wrong outlen");
	check(monitor_keys_home_key(hgot, sizeof(hgot)) == 0 &&
	    eq(hgot, home, sizeof(hgot)), "home_key returns the home key");
	memset(hgot, 0, sizeof(hgot));
	check(monitor_keys_home_key(hgot, sizeof(hgot)) == 0 &&
	    eq(hgot, home, sizeof(hgot)),
	    "home_key is not one-shot: a restarted session opens it again");
	explicit_bzero(hgot, sizeof(hgot));

	/*
	 * MADV_WIPEONFORK: a forked child (every session the monitor starts)
	 * must see no master at all -- not a zeroed one it would derive keys
	 * from.
	 */
	{
		pid_t	pid;
		int	st;

		fflush(stdout);
		if ((pid = fork()) == 0)
			_exit(monitor_keys_have() == 0 &&
			    monitor_keys_session_key("work", got,
			    sizeof(got)) == -1 &&
			    monitor_keys_home_key(hgot, sizeof(hgot)) == -1 &&
			    monitor_keys_screen_verify("hunter2") == -1 ? 0 : 1);
		check(pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0,
		    "a forked child holds no master (WIPEONFORK)");
		check(monitor_keys_have() == 1,
		    "the parent still holds the master after fork");
	}

	/* A malformed handoff is refused and leaves the current master intact. */
	check(monitor_keys_ingest(blob, sizeof(blob) - 1) == -1,
	    "short handoff refused");
	check(monitor_keys_have() == 1, "held master survives a bad ingest");

	/* Clear wipes it; back to fail-closed. */
	monitor_keys_clear();
	check(monitor_keys_have() == 0, "cleared");
	check(monitor_keys_session_key("work", got, sizeof(got)) == -1,
	    "session_key fails after clear");
	check(monitor_keys_home_key(hgot, sizeof(hgot)) == -1,
	    "home_key fails after clear");

	/* A world with no home image: the master, and no home key. */
	check(monitor_keys_ingest(nohome, sizeof(nohome)) == 0 &&
	    monitor_keys_have() == 1, "ingest a handoff with no home key");
	check(monitor_keys_home_key(hgot, sizeof(hgot)) == -1,
	    "home_key fails for a world with no home");
	monitor_keys_clear();
	explicit_bzero(nohome, sizeof(nohome));

	test_load_file(blob);

	printf("\n%d tests, %d passed, %d failed, %d skipped\n", tests,
	    passed, tests - passed, skipped);
	if (tests != passed)
		return (1);
	/* check-root runs this as root: there a skip is the failure. */
	fos = getenv("FAIL_ON_SKIP");
	if (skipped > 0 && fos != NULL && strcmp(fos, "1") == 0) {
		printf("FAIL_ON_SKIP: %d case(s) did not run\n", skipped);
		return (1);
	}
	return (0);
}
