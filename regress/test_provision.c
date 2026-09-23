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
 * Dataplane test for installer/provision.c -- the install-time world
 * provisioning.  It runs the real thing (cryptsetup + mkfs.xfs, forked by
 * provision_world) and then opens the result EXACTLY as the dom0 does: the
 * credential unwraps keys.wrap to the world master, keys_data_key(master,
 * name) is the volume key, and dmcrypt_open (the monitor's ioctl-only path,
 * no cryptsetup) maps the LUKS2 data area.  It proves:
 *   (1) a bad session name, credential or image dir is refused before
 *       anything is created,
 *   (2) a provisioned world's keys.wrap is 0600 and unwraps with the
 *       credential, and a wrong password or username does not,
 *   (3) each image opens with keys_data_key(master, its name) and holds an
 *       xfs whose 4096-byte sector matches the mapping: the "XFSB"
 *       superblock, sb_sectsize 4096, and the "XAGF" header one sector in
 *       (bytes past the first 512 decrypt only if the XTS sector size is
 *       the one dmcrypt.c maps with),
 *   (4) one session's key does NOT open another session's image,
 *   (5) the images are 0600 and no key-file is left in /tmp,
 *   (6) fail closed: a failure (an existing keys.wrap, a duplicate name, a
 *       mkfs.xfs refusal) leaves no image, no keys.wrap, no mapping and no
 *       key-file behind, and never touches an existing keys.wrap.
 * Needs root + cryptsetup + mkfs.xfs + dm-crypt, so `make check` SKIPs and
 * `make check-root` runs it under FAIL_ON_SKIP=1.
 */

#include "installer/install.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/session.h"

#include <sys/stat.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	tests_run, tests_passed, tests_skipped;

#define TEST(name)	do { printf("  %-56s ", name); tests_run++; } while (0)
#define PASS()		do { tests_passed++; printf("PASS\n"); } while (0)
#define FAILM(m)	do { printf("FAIL: %s\n", (m)); } while (0)
#define SKIPM(m)	do { tests_skipped++; tests_run--; \
			    printf("SKIP: %s\n", (m)); } while (0)

/* xfs refuses a filesystem under 300 MiB; the LUKS2 header takes 16 more. */
#define IMG_BYTES	(320ULL * 1024 * 1024)
/* Room for the LUKS2 header and a 4 MiB data area xfs will not take. */
#define SMALL_BYTES	(20ULL * 1024 * 1024)

/* The xfs superblock: magic at 0, sb_sectsize (be16) at 102. */
#define XFS_SB_SECTSIZE_OFF	102
#define XFS_SECTSIZE_WANT	4096	/* = the dm-crypt sector_size */

#define T_USER		"marco"
#define T_PASS		"banana"

static char	dir[] = "/var/tmp/provision-test.XXXXXX";
static int	keyfiles_before;

static int
exists(const char *path)
{
	struct stat	sb;

	return (lstat(path, &sb) == 0);
}

static int
mode_is(const char *path, mode_t want)
{
	struct stat	sb;

	return (lstat(path, &sb) == 0 && (sb.st_mode & 07777) == want);
}

/* Count the entries in dirpath whose name starts with prefix; -1 on error. */
static int
count_prefix(const char *dirpath, const char *prefix)
{
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if ((d = opendir(dirpath)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, prefix, strlen(prefix)) == 0)
			n++;
	(void)closedir(d);
	return (n);
}

/* The provision key-files (/tmp/.swmkey*) are exactly the ones at start. */
static int
keyfiles_unchanged(void)
{
	int	n = count_prefix("/tmp", ".swmkey");

	return (n >= 0 && keyfiles_before >= 0 && n == keyfiles_before);
}

/* No provision mapping (/dev/mapper/swmimg-*) is left. */
static int
no_mappers(void)
{
	return (count_prefix("/dev/mapper", "swmimg-") == 0);
}

/* Read a whole small file into buf; its length, or -1. */
static ssize_t
slurp(const char *path, uint8_t *buf, size_t cap)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = read(fd, buf, cap);
	(void)close(fd);
	return (n);
}

/* Read the keys.wrap at path and unwrap it; 0 and master filled, or -1. */
static int
unwrap_file(const char *path, const char *user, const char *pass,
    uint8_t master[KEYS_MASTER_LEN])
{
	struct keys_wrap	kw;
	uint8_t			buf[KEYS_WRAP_WIRE_LEN];
	int			rc = -1;

	memset(master, 0, KEYS_MASTER_LEN);
	if (slurp(path, buf, sizeof(buf)) != (ssize_t)sizeof(buf))
		goto out;
	if (keys_deserialize(&kw, buf, sizeof(buf)) != 0)
		goto out;
	if (keys_unwrap(&kw, user, pass, master) < 0)
		goto out;
	rc = 0;
out:
	explicit_bzero(&kw, sizeof(kw));
	explicit_bzero(buf, sizeof(buf));
	return (rc);
}

/*
 * Open img the dom0 way with keys_data_key(master, keyname) and report
 * whether the plaintext is the xfs provision laid: the "XFSB" magic, an
 * sb_sectsize of XFS_SECTSIZE_WANT, and the AG free-space header "XAGF" at
 * that byte offset.  The magic alone is not enough: XTS encrypts the first
 * 512 bytes of sector 0 the same at a 512- and a 4096-byte sector size, so
 * only bytes past 512 prove the sector size matches.  1 xfs, 0 not, -1 the
 * mapping itself failed.
 */
static int
open_is_xfs(const char *img, const uint8_t master[KEYS_MASTER_LEN],
    const char *keyname)
{
	struct dmcrypt	dc;
	uint8_t		vkey[KEYS_DATA_KEY_LEN];
	uint8_t		sb[512], agf[4];
	char		node[256];
	unsigned int	sectsize;
	int		fd, nfd, rc = -1;

	(void)snprintf(node, sizeof(node), "%s/node", dir);
	if (keys_data_key(master, keyname, vkey) != 0)
		return (-1);
	fd = open(img, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		explicit_bzero(vkey, sizeof(vkey));
		return (-1);
	}
	if (dmcrypt_open(fd, vkey, sizeof(vkey), DMCRYPT_LUKS2_OFFSET_SECTORS,
	    node, &dc) != 0) {
		explicit_bzero(vkey, sizeof(vkey));
		return (-1);
	}
	explicit_bzero(vkey, sizeof(vkey));
	if ((nfd = open(dc.node, O_RDONLY | O_CLOEXEC)) >= 0) {
		rc = 0;
		if (pread(nfd, sb, sizeof(sb), 0) == (ssize_t)sizeof(sb) &&
		    memcmp(sb, "XFSB", 4) == 0) {
			sectsize = (unsigned int)sb[XFS_SB_SECTSIZE_OFF] << 8 |
			    sb[XFS_SB_SECTSIZE_OFF + 1];
			if (sectsize != XFS_SECTSIZE_WANT)
				fprintf(stderr, "    %s: sb_sectsize %u, "
				    "want %d\n", img, sectsize,
				    XFS_SECTSIZE_WANT);
			else if (pread(nfd, agf, sizeof(agf),
			    (off_t)sectsize) == (ssize_t)sizeof(agf) &&
			    memcmp(agf, "XAGF", 4) == 0)
				rc = 1;
			else
				fprintf(stderr, "    %s: no XAGF at byte %u\n",
				    img, sectsize);
		}
		(void)close(nfd);
	}
	(void)dmcrypt_close(&dc);
	return (rc);
}

/*
 * A call that must be refused before anything is made: it fails, it leaves
 * no keys.wrap and no image under d, and no key-file.
 */
static int
refused_clean(const char *d, const char *user, const char *pass,
    const char *const *names, size_t n)
{
	char	wrap[256], img[256];
	size_t	i;

	(void)snprintf(wrap, sizeof(wrap), "%s/keys.wrap", d);
	if (provision_world(wrap, user, pass, d, names, n, IMG_BYTES) == 0)
		return (0);
	if (exists(wrap) || !keyfiles_unchanged())
		return (0);
	for (i = 0; i < n; i++) {
		if (names[i] == NULL || names[i][0] == '\0' ||
		    strchr(names[i], '/') != NULL ||
		    strcmp(names[i], ".") == 0 || strcmp(names[i], "..") == 0)
			continue;	/* no such file could be made */
		(void)snprintf(img, sizeof(img), "%s/%s", d, names[i]);
		if (exists(img))
			return (0);
	}
	return (1);
}

int
main(void)
{
	static const struct {
		const char	*desc;
		const char	*name;
	} badnames[] = {
		{ "'.'", "." },
		{ "'..'", ".." },
		{ "empty", "" },
		{ "of 64 chars", NULL },	/* long64, filled below */
		{ "'a.b'", "a.b" },
		{ "'../x'", "../x" },
		{ "'a/b'", "a/b" },
	};
	char			 long64[SESSION_NAME_MAX + 1];
	char			 long63[SESSION_NAME_MAX];
	char			 longpass[KEYS_WORLD_PASS_MAX + 2];
	const char		*three[3];
	const char *const	 dup[] = { "dup", "dup" };
	const char *const	 small[] = { "small" };
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 before[KEYS_WRAP_WIRE_LEN + 1];
	uint8_t			 after[KEYS_WRAP_WIRE_LEN + 1];
	char			 wrap[256], work[256], mail[256], lng[256];
	char			 p[256], q[256], sub[64], title[80];
	const char		*strict;
	ssize_t			 nbefore, nafter;
	size_t			 i;

	printf("provision (install-time world provisioning):\n");
	if (geteuid() != 0) {
		TEST("provision a world and open it the dom0 way");
		SKIPM("needs root (cryptsetup + loop + dm-crypt)");
		goto done;
	}
	if (access("/usr/sbin/cryptsetup", X_OK) != 0 &&
	    access("/usr/bin/cryptsetup", X_OK) != 0 &&
	    access("/sbin/cryptsetup", X_OK) != 0) {
		TEST("provision a world and open it the dom0 way");
		SKIPM("no cryptsetup on this box");
		goto done;
	}
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	(void)snprintf(wrap, sizeof(wrap), "%s/keys.wrap", dir);
	(void)snprintf(work, sizeof(work), "%s/work", dir);
	(void)snprintf(mail, sizeof(mail), "%s/mail", dir);

	memset(long64, 'a', SESSION_NAME_MAX);
	long64[SESSION_NAME_MAX] = '\0';
	memset(long63, 'b', SESSION_NAME_MAX - 1);
	long63[SESSION_NAME_MAX - 1] = '\0';
	(void)snprintf(lng, sizeof(lng), "%s/%s", dir, long63);

	TEST("the /tmp key-file count can be read");
	if ((keyfiles_before = count_prefix("/tmp", ".swmkey")) >= 0)
		PASS();
	else {
		FAILM("cannot read /tmp");
		goto cleanup;
	}

	/* (1) Every bad name is refused, alone and after a good one. */
	for (i = 0; i < sizeof(badnames) / sizeof(badnames[0]); i++) {
		const char	*names[2];

		names[0] = "ok";
		names[1] = badnames[i].name != NULL ? badnames[i].name :
		    long64;
		(void)snprintf(title, sizeof(title),
		    "bad name %s refused, nothing created", badnames[i].desc);
		TEST(title);
		if (refused_clean(dir, T_USER, T_PASS, names, 2) &&
		    refused_clean(dir, T_USER, T_PASS, names + 1, 1))
			PASS();
		else
			FAILM("bad name accepted or left state behind");
	}

	TEST("an empty password is refused, nothing created");
	if (refused_clean(dir, T_USER, "", NULL, 0))
		PASS();
	else
		FAILM("empty password accepted");

	memset(longpass, 'p', KEYS_WORLD_PASS_MAX + 1);
	longpass[KEYS_WORLD_PASS_MAX + 1] = '\0';
	TEST("a password longer than the stub can type is refused");
	if (refused_clean(dir, T_USER, longpass, NULL, 0))
		PASS();
	else
		FAILM("overlong password accepted");

	TEST("a password the stub cannot type (non-ASCII) is refused");
	if (refused_clean(dir, T_USER, "caf\xc3\xa9", NULL, 0))
		PASS();
	else
		FAILM("non-ASCII password accepted");

	TEST("a group-writable image dir is refused");
	(void)snprintf(sub, sizeof(sub), "%s/gw", dir);
	if (mkdir(sub, 0700) == 0 && chmod(sub, 0770) == 0 &&
	    refused_clean(sub, T_USER, T_PASS, small, 1))
		PASS();
	else
		FAILM("group-writable image dir accepted");

	TEST("a symlinked image dir is refused");
	(void)snprintf(sub, sizeof(sub), "%s/ln", dir);
	if (symlink(dir, sub) == 0) {
		(void)snprintf(p, sizeof(p), "%s/small", dir);
		(void)snprintf(q, sizeof(q), "%s/keys.wrap", sub);
		if (provision_world(q, T_USER, T_PASS, sub, small, 1,
		    IMG_BYTES) != 0 && !exists(p) && !exists(wrap) &&
		    keyfiles_unchanged())
			PASS();
		else
			FAILM("symlinked image dir accepted");
	} else
		FAILM("symlink");

	/* The stub's longest password works: a world with no images. */
	(void)snprintf(sub, sizeof(sub), "%s/lp", dir);
	(void)snprintf(q, sizeof(q), "%s/keys.wrap", sub);
	longpass[KEYS_WORLD_PASS_MAX] = '\0';
	TEST("a KEYS_WORLD_PASS_MAX password provisions and unwraps");
	if (mkdir(sub, 0700) == 0 &&
	    provision_world(q, T_USER, longpass, sub, NULL, 0, 0) == 0 &&
	    unwrap_file(q, T_USER, longpass, master) == 0)
		PASS();
	else
		FAILM("longest typeable password did not round-trip");
	explicit_bzero(master, sizeof(master));

	three[0] = "work";
	three[1] = "mail";
	three[2] = long63;
	TEST("provision world {work, mail, <63-char name>}");
	if (provision_world(wrap, T_USER, T_PASS, dir, three, 3,
	    IMG_BYTES) != 0) {
		FAILM("provision_world failed");
		goto cleanup;
	}
	PASS();

	TEST("keys.wrap and every image are 0600");
	if (mode_is(wrap, 0600) && mode_is(work, 0600) &&
	    mode_is(mail, 0600) && mode_is(lng, 0600))
		PASS();
	else
		FAILM("wrong mode on a provisioned file");

	TEST("no key-file is left in /tmp, no mapping left");
	if (keyfiles_unchanged() && no_mappers())
		PASS();
	else
		FAILM("a /tmp/.swmkey* key-file or a mapping survived");

	TEST("a wrong password does not unwrap keys.wrap");
	if (unwrap_file(wrap, T_USER, "not-banana", master) != 0)
		PASS();
	else
		FAILM("wrong password unwrapped the world");

	TEST("a wrong username does not unwrap keys.wrap");
	if (unwrap_file(wrap, "not-marco", T_PASS, master) != 0)
		PASS();
	else
		FAILM("wrong username unwrapped the world");

	TEST("the credential unwraps keys.wrap to the world master");
	if (unwrap_file(wrap, T_USER, T_PASS, master) != 0) {
		FAILM("unwrap failed");
		goto cleanup;
	}
	PASS();

	TEST("work opens with its key: xfs, 4096 sector, XAGF");
	if (open_is_xfs(work, master, "work") == 1)
		PASS();
	else
		FAILM("work image did not decrypt to the 4096-sector xfs");

	TEST("mail opens with its key: xfs, 4096 sector, XAGF");
	if (open_is_xfs(mail, master, "mail") == 1)
		PASS();
	else
		FAILM("mail image did not decrypt to the 4096-sector xfs");

	TEST("the 63-char name opens with its key: xfs");
	if (open_is_xfs(lng, master, long63) == 1)
		PASS();
	else
		FAILM("63-char image did not decrypt to xfs");

	TEST("the mail key does NOT open the work image");
	if (open_is_xfs(work, master, "mail") == 0)
		PASS();
	else
		FAILM("cross-session key decrypted the image");
	explicit_bzero(master, sizeof(master));

	/* (6) An existing keys.wrap: refused, and left byte-identical. */
	TEST("an existing keys.wrap fails closed, left untouched");
	(void)snprintf(sub, sizeof(sub), "%s/f", dir);
	(void)snprintf(p, sizeof(p), "%s/work", sub);
	(void)snprintf(q, sizeof(q), "%s/mail", sub);
	nbefore = slurp(wrap, before, sizeof(before));
	if (mkdir(sub, 0700) == 0 &&
	    provision_world(wrap, T_USER, T_PASS, sub, three, 2,
	    IMG_BYTES) != 0 && !exists(p) && !exists(q) &&
	    mode_is(wrap, 0600) &&
	    (nafter = slurp(wrap, after, sizeof(after))) == nbefore &&
	    nbefore == (ssize_t)KEYS_WRAP_WIRE_LEN &&
	    memcmp(before, after, (size_t)nbefore) == 0 &&
	    keyfiles_unchanged() && no_mappers())
		PASS();
	else
		FAILM("changed keys.wrap, stranded an image or a key-file");

	TEST("a duplicate session name fails closed, nothing left");
	(void)snprintf(sub, sizeof(sub), "%s/d", dir);
	(void)snprintf(p, sizeof(p), "%s/dup", sub);
	(void)snprintf(q, sizeof(q), "%s/keys.wrap", sub);
	if (mkdir(sub, 0700) == 0 &&
	    provision_world(q, T_USER, T_PASS, sub, dup, 2,
	    IMG_BYTES) != 0 && !exists(p) && !exists(q) &&
	    keyfiles_unchanged() && no_mappers())
		PASS();
	else
		FAILM("duplicate name left an image, keys.wrap or key-file");

	TEST("a mkfs.xfs refusal (20 MiB image) fails closed");
	(void)snprintf(sub, sizeof(sub), "%s/s", dir);
	(void)snprintf(p, sizeof(p), "%s/small", sub);
	(void)snprintf(q, sizeof(q), "%s/keys.wrap", sub);
	if (mkdir(sub, 0700) == 0 &&
	    provision_world(q, T_USER, T_PASS, sub, small, 1,
	    SMALL_BYTES) != 0 && !exists(p) && !exists(q) &&
	    keyfiles_unchanged() && no_mappers())
		PASS();
	else
		FAILM("format failure left an image, keys.wrap, mapping or "
		    "key-file");

cleanup:
	explicit_bzero(master, sizeof(master));
	(void)snprintf(p, sizeof(p), "rm -rf '%s'", dir);
	(void)system(p);
done:
	printf("\n%d tests, %d passed, %d skipped, %d failed\n",
	    tests_run, tests_passed, tests_skipped, tests_run - tests_passed);
	strict = getenv("FAIL_ON_SKIP");
	if (tests_skipped > 0 && strict != NULL && strcmp(strict, "1") == 0) {
		printf("FAIL_ON_SKIP: %d case(s) did not run\n", tests_skipped);
		return (1);
	}
	return (tests_passed == tests_run ? 0 : 1);
}
