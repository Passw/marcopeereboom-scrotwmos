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
 *   (1) an invalid session name is refused before anything is created,
 *   (2) a provisioned world's keys.wrap is 0600 and unwraps with the
 *       credential, and a wrong password does not,
 *   (3) each image opens with keys_data_key(master, its name) and holds an
 *       xfs (the "XFSB" superblock magic),
 *   (4) one session's key does NOT open another session's image,
 *   (5) the images are 0600 and no key-file is left in /tmp,
 *   (6) fail closed: a failure (an existing keys.wrap, a duplicate name)
 *       leaves no image and no keys.wrap behind.
 * Needs root + cryptsetup + mkfs.xfs + dm-crypt, so `make check` SKIPs and
 * `make check-root` runs it under FAIL_ON_SKIP=1.
 */

#include "installer/install.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/dmcrypt.h"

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

#define T_USER		"marco"
#define T_PASS		"banana"

static char	dir[] = "/var/tmp/provision-test.XXXXXX";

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

/* Count the provision key-files (/tmp/.swmkey*) currently present. */
static int
count_keyfiles(void)
{
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if ((d = opendir("/tmp")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, ".swmkey", 7) == 0)
			n++;
	(void)closedir(d);
	return (n);
}

/* Read the keys.wrap at path and unwrap it; 0 and master filled, or -1. */
static int
unwrap_file(const char *path, const char *user, const char *pass,
    uint8_t master[KEYS_MASTER_LEN])
{
	struct keys_wrap	kw;
	uint8_t			buf[KEYS_WRAP_WIRE_LEN];
	ssize_t			n;
	int			fd, rc = -1;

	memset(master, 0, KEYS_MASTER_LEN);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	n = read(fd, buf, sizeof(buf));
	(void)close(fd);
	if (n != (ssize_t)sizeof(buf))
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
 * whether the plaintext begins with an xfs superblock.  1 xfs, 0 not xfs,
 * -1 the mapping itself failed.
 */
static int
open_is_xfs(const char *img, const uint8_t master[KEYS_MASTER_LEN],
    const char *keyname)
{
	struct dmcrypt	dc;
	uint8_t		vkey[KEYS_DATA_KEY_LEN];
	char		node[256], sb[4];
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
		if (read(nfd, sb, sizeof(sb)) == (ssize_t)sizeof(sb))
			rc = memcmp(sb, "XFSB", 4) == 0 ? 1 : 0;
		(void)close(nfd);
	}
	(void)dmcrypt_close(&dc);
	return (rc);
}

int
main(void)
{
	const char *const	 two[] = { "work", "mail" };
	const char *const	 bad[] = { "work", "../escape" };
	const char *const	 dup[] = { "dup", "dup" };
	uint8_t			 master[KEYS_MASTER_LEN];
	char			 wrap[256], work[256], mail[256], p[256];
	char			 faild[64], dupd[64];
	const char		*strict;
	int			 keyfiles_before;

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
	keyfiles_before = count_keyfiles();

	TEST("an invalid session name is refused, nothing created");
	if (provision_world(wrap, T_USER, T_PASS, dir, bad, 2,
	    IMG_BYTES) != 0 && !exists(wrap) && !exists(work))
		PASS();
	else
		FAILM("bad name accepted or left state behind");

	TEST("provision world {work, mail}");
	if (provision_world(wrap, T_USER, T_PASS, dir, two, 2,
	    IMG_BYTES) != 0) {
		FAILM("provision_world failed");
		goto cleanup;
	}
	PASS();

	TEST("keys.wrap and both images are 0600");
	if (mode_is(wrap, 0600) && mode_is(work, 0600) && mode_is(mail, 0600))
		PASS();
	else
		FAILM("wrong mode on a provisioned file");

	TEST("no key-file is left in /tmp");
	if (count_keyfiles() == keyfiles_before)
		PASS();
	else
		FAILM("a /tmp/.swmkey* key-file survived");

	TEST("a wrong password does not unwrap keys.wrap");
	if (unwrap_file(wrap, T_USER, "not-banana", master) != 0)
		PASS();
	else
		FAILM("wrong password unwrapped the world");

	TEST("the credential unwraps keys.wrap to the world master");
	if (unwrap_file(wrap, T_USER, T_PASS, master) != 0) {
		FAILM("unwrap failed");
		goto cleanup;
	}
	PASS();

	TEST("work opens with keys_data_key(master, work): xfs");
	if (open_is_xfs(work, master, "work") == 1)
		PASS();
	else
		FAILM("work image did not decrypt to xfs");

	TEST("mail opens with keys_data_key(master, mail): xfs");
	if (open_is_xfs(mail, master, "mail") == 1)
		PASS();
	else
		FAILM("mail image did not decrypt to xfs");

	TEST("the mail key does NOT open the work image");
	if (open_is_xfs(work, master, "mail") == 0)
		PASS();
	else
		FAILM("cross-session key decrypted the image");
	explicit_bzero(master, sizeof(master));

	TEST("an existing keys.wrap fails closed, no image left");
	(void)snprintf(faild, sizeof(faild), "%s/f", dir);
	(void)snprintf(p, sizeof(p), "%s/work", faild);
	if (mkdir(faild, 0700) == 0 &&
	    provision_world(wrap, T_USER, T_PASS, faild, two, 2,
	    IMG_BYTES) != 0 && !exists(p) && mode_is(wrap, 0600))
		PASS();
	else
		FAILM("clobbered keys.wrap or stranded an image");

	TEST("a duplicate session name fails closed, nothing left");
	(void)snprintf(dupd, sizeof(dupd), "%s/d", dir);
	(void)snprintf(p, sizeof(p), "%s/dup", dupd);
	(void)snprintf(wrap, sizeof(wrap), "%s/keys.wrap", dupd);
	if (mkdir(dupd, 0700) == 0 &&
	    provision_world(wrap, T_USER, T_PASS, dupd, dup, 2,
	    IMG_BYTES) != 0 && !exists(p) && !exists(wrap))
		PASS();
	else
		FAILM("duplicate name left an image or keys.wrap");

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
