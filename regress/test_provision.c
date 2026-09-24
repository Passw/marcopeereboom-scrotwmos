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
 * decoy, a rescue with a home) is provisioned with no images, then
 *   - every bad input is refused before anything is made: the release
 *     key, the worlds and slots, each credential rule (empty, too long,
 *     non-ASCII, a control byte, DEL), a username twice, a boot image
 *     that is missing, too short, too large for the stub or not signed by
 *     the release key, a config the stub would refuse, the images (too
 *     many, no store, no such world, a home the world lacks, a label the
 *     monitor would not key by, one label twice), the ESP (missing, a
 *     link, holding a keys.wrap or a link of that name);
 *   - a failure to lock the keys' pages (RLIMIT_MEMLOCK 0) makes nothing;
 *   - the ESP holds exactly keys.wrap and the blobs, all 0600;
 *   - each credential unwraps keys.wrap, the A/B slots to one master, the
 *     worlds to their own; a wrong password does not;
 *   - each slot's boot blob holds its signed image, the signature good;
 *     each config blob parses to its slot's hostname;
 *   - every world's disk blob holds one non-zero disk key (D1); the homes
 *     hold two different keys, the decoy has none;
 *   - the edges are accepted: eight slots as four A/B worlds, eight worlds
 *     with homes (the most blobs), the longest username and password, an
 *     empty username.
 * As root, with a memory /tmp: an install with images, then
 *   - the store is refused when missing, a link or not root's alone;
 *   - each root opens the dom0 way with keys_data_key(master, its label),
 *     each home with the key its home blob holds: xfs, 4096-byte sector,
 *     XAGF one sector in; another image's key does not open it; a label of
 *     SESSION_IMAGE_LABEL_MAX is taken;
 *   - images are 0600, no key-file or mapping is left;
 *   - a failure while making the images (mkfs.xfs refusing a small one,
 *     or an image that is there already) removes every blob and image the
 *     call made, leaves the one that was there untouched, and writes no
 *     keys.wrap.
 * `make check` runs the first part and SKIPs the second; `make check-root`
 * runs both under FAIL_ON_SKIP=1.
 */

#include "installer/provision.h"
#include "lib/libsession/dmcrypt.h"
#include "lib/libsession/session.h"

#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>

#include <linux/magic.h>

#include <err.h>
#include <dirent.h>
#include <grp.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	tests_run, tests_passed, tests_skipped;

#define TEST(name)	do { printf("  %-60s ", name); tests_run++; } while (0)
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

/* The stick's slots: world, user, password, hostname. */
#define NSLOT	4
static const struct {
	size_t		 world;
	const char	*user;
	const char	*pass;
	const char	*host;
} slots[NSLOT] = {
	{ 0, "marco", "banana", "ab-a" },
	{ 0, "marcob", "cherry", "ab-b" },
	{ 1, "decoy", "decoy42", "decoy" },
	{ 2, "rescue", "rescue7", "rescue" },
};
#define NWORLD	3
static const int	world_home[NWORLD] = { 1, 0, 1 };

static char		 dir[] = "/var/tmp/provision-test.XXXXXX";
static int		 keyfiles_before;
static uint8_t		 pk[KEYS_SIGN_PK_LEN], sk[KEYS_SIGN_SK_LEN];
static uint8_t		*signed_img[NSLOT];
static size_t		 signed_len[NSLOT];
/* A slot image bigger than the rest: its blob is the one write that fails. */
static uint8_t		*signed_big;
static size_t		 signed_biglen;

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

/* The provision key-files (/tmp/.swmkey*), which count_prefix skips; -1. */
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

/* The key-files are exactly the ones at start. */
static int
keyfiles_unchanged(void)
{
	return (keyfiles_before >= 0 && count_keyfiles() == keyfiles_before);
}

/* No provision mapping (/dev/mapper/swmimg-*) is left. */
static int
no_mappers(void)
{
	return (count_prefix("/dev/mapper", "swmimg-") <= 0);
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

/* None of SIGINT, SIGTERM, SIGHUP blocked, SIGPIPE at its default. */
static int
signals_default(void)
{
	struct sigaction	sa;
	sigset_t		set;

	return (sigprocmask(SIG_BLOCK, NULL, &set) == 0 &&
	    sigismember(&set, SIGINT) == 0 && sigismember(&set, SIGTERM) == 0 &&
	    sigismember(&set, SIGHUP) == 0 && sigaction(SIGPIPE, NULL, &sa) == 0 &&
	    sa.sa_handler == SIG_DFL);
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
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, &dc) != 0)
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
		s->pass = slots[i].pass;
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
	return (in);
}

/*
 * provision(in) run with stderr caught: -1, the reason on stderr names
 * want, nothing new in dir (count files, as before), and the signals as
 * they were.  1 if all of that holds.
 */
static int
refused_for(const struct prov_install *in, const char *dirpath, int count,
    const char *want)
{
	char	 errf[] = "/tmp/provision-err.XXXXXX", buf[4096];
	ssize_t	 n;
	int	 fd, saved, rc;

	if ((fd = mkstemp(errf)) < 0)
		return (0);
	(void)fflush(stderr);
	saved = dup(STDERR_FILENO);
	(void)dup2(fd, STDERR_FILENO);
	rc = provision(in);
	(void)fflush(stderr);
	(void)dup2(saved, STDERR_FILENO);
	(void)close(saved);
	n = pread(fd, buf, sizeof(buf) - 1, 0);
	(void)close(fd);
	(void)unlink(errf);
	buf[n < 0 ? 0 : n] = '\0';
	if (strstr(buf, want) == NULL)
		fprintf(stderr, "    want '%s', got: %s", want, buf);
	return (rc == -1 && strstr(buf, want) != NULL &&
	    (dirpath == NULL || count_prefix(dirpath, "") == count) &&
	    signals_default());
}

/*
 * A store at dir/<name>/swmdata/images, the image root's shape: its path in
 * out, the leaf given mode and owner.
 */
static void
store_at(const char *name, char *out, size_t cap, mode_t mode, uid_t uid)
{
	char	p[1100];

	(void)snprintf(p, sizeof(p), "%s/%s", dir, name);
	(void)mkdir(p, 0700);
	(void)snprintf(p, sizeof(p), "%s/%s/swmdata", dir, name);
	(void)mkdir(p, 0700);
	(void)snprintf(out, cap, "%s/%s%s", dir, name, SESSION_IMAGE_ROOT);
	if (mkdir(out, 0700) != 0 || chmod(out, mode) != 0 ||
	    chown(out, uid, uid) != 0)
		err(1, "store %s", out);
}

/* A fresh directory under dir, 0700; its path in out. */
static int
fresh(const char *name, char *out, size_t cap)
{
	(void)snprintf(out, cap, "%s/%s", dir, name);
	return (mkdir(out, 0700) == 0);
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
	uint8_t			 vkey[KEYS_DATA_KEY_LEN], wrongpk[KEYS_SIGN_PK_LEN];
	uint8_t			 wrongsk[KEYS_SIGN_SK_LEN];
	uint8_t			*buf = NULL, *img = NULL, *before, *after;
	struct keys_config	 cfg;
	struct stat		 sb1, sb2;
	char			 esp[1024], store[1024], p[1100], q[1100];
	char			 longu[KEYS_WORLD_USER_MAX + 2];
	char			 longpass[KEYS_WORLD_PASS_MAX + 2];
	char			 longl[SESSION_IMAGE_LABEL_MAX + 2];
	char			 unames[2 * PROV_WORLDS_MAX][8];
	const char		*strict;
	size_t			 i, j, n, imglen;
	ssize_t			 r;
	int			 ok, nesp;

	printf("provision (the one provisioner: ESP, images, commit):\n");
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	(void)chmod(dir, 0700);

	/* A release key of the test's own, and a signed image per slot. */
	TEST("sign an image per slot");
	ok = keys_sign_keypair(pk, sk) == 0 &&
	    keys_sign_keypair(wrongpk, wrongsk) == 0;
	for (i = 0; ok && i < NSLOT; i++) {
		uint8_t	raw[256];

		for (j = 0; j < sizeof(raw); j++)
			raw[j] = (uint8_t)(i * 31 + j);
		if ((signed_img[i] = malloc(sizeof(raw) + KEYS_SIG_LEN)) ==
		    NULL || (signed_len[i] = keys_image_sign(sk, raw,
		    sizeof(raw), signed_img[i], sizeof(raw) + KEYS_SIG_LEN)) ==
		    0)
			ok = 0;
	}
	if (ok) {
		uint8_t	*raw = calloc(1, 4096);

		if (raw == NULL || (signed_big = malloc(4096 + KEYS_SIG_LEN)) ==
		    NULL || (signed_biglen = keys_image_sign(sk, raw, 4096,
		    signed_big, 4096 + KEYS_SIG_LEN)) == 0)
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
	REFUSE("no release key is refused", "a release key, an ESP");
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
	w[1].slot[0].pass = "";
	REFUSE("an empty password is refused", "world 1 slot 0: the password");
	memset(longpass, 'p', KEYS_WORLD_PASS_MAX + 1);
	longpass[KEYS_WORLD_PASS_MAX + 1] = '\0';
	w[1].slot[0].pass = longpass;
	REFUSE("a password longer than the stub types is refused",
	    "world 1 slot 0: the password");
	w[1].slot[0].pass = "caf\xc3\xa9";
	REFUSE("a non-ASCII password is refused",
	    "world 1 slot 0: the password");
	w[1].slot[0].pass = "tab\there";
	REFUSE("a password with a control byte is refused",
	    "world 1 slot 0: the password");
	w[1].slot[0].pass = "del\x7f";
	REFUSE("a password with DEL is refused",
	    "world 1 slot 0: the password");
	stick(w);
	memset(longu, 'u', KEYS_WORLD_USER_MAX + 1);
	longu[KEYS_WORLD_USER_MAX + 1] = '\0';
	w[1].slot[0].user = longu;
	REFUSE("a username longer than the stub types is refused",
	    "world 1 slot 0: the username");
	w[1].slot[0].user = "d\x1b[m";
	REFUSE("a username with an escape is refused",
	    "world 1 slot 0: the username");
	w[1].slot[0].user = NULL;
	REFUSE("no username is refused", "world 1 slot 0: the username");
	stick(w);
	w[1].slot[0].pass = NULL;
	REFUSE("no password is refused", "world 1 slot 0: the password");

	/* The boot image: one the stub reads and runs. */
	stick(w);
	w[2].slot[0].image = NULL;
	REFUSE("a slot with no image is refused", "world 2 slot 0: no boot");
	stick(w);
	w[2].slot[0].imagelen = KEYS_SIG_LEN;
	REFUSE("an image with no room for a signature is refused",
	    "world 2 slot 0: no boot");
	stick(w);
	/* Only the length is looked at: it is refused before any read. */
	w[2].slot[0].imagelen = KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD + 1;
	REFUSE("an image too large for the stub is refused",
	    "world 2 slot 0: no boot");
	stick(w);
	in.release_pk = wrongpk;
	REFUSE("an image not signed by the release key is refused",
	    "not signed by the release key");
	in.release_pk = pk;
	stick(w);
	signed_img[3][3] ^= 0x01;
	REFUSE("an image whose signature is broken is refused",
	    "world 2 slot 0: the boot image is not signed");
	signed_img[3][3] ^= 0x01;

	/* The config the stub would refuse. */
	stick(w);
	w[2].slot[0].config.len[KEYS_CONFIG_CONF] = 0;
	REFUSE("an empty dom0.conf is refused", "a config the stub would");
	stick(w);
	w[2].slot[0].config.f[KEYS_CONFIG_HOST] = (const uint8_t *)"a/b";
	w[2].slot[0].config.len[KEYS_CONFIG_HOST] = 3;
	REFUSE("a bad hostname is refused", "a config the stub would");

	/* The images, checked with the rest, before any key. */
	stick(w);
	in = install_of(esp, w, NWORLD);
	memset(im, 0, sizeof(im));
	in.images = im;
	in.store = "/nonexistent" SESSION_IMAGE_ROOT;
	in.nimage = PROVISION_IMAGES_MAX + 1;
	REFUSE("more than PROVISION_IMAGES_MAX images is refused",
	    "at most 16 images");
	in.nimage = 1;
	in.store = NULL;
	im[0].label = "ab.a";
	REFUSE("images with no store are refused", "with a store");
	in.store = "/elsewhere/images";
	REFUSE("a store that is not the image root is refused",
	    "the image store must be /swmdata/images");
	in.store = "/nonexistent" SESSION_IMAGE_ROOT;
	im[0].world = NWORLD;
	REFUSE("an image of no world is refused", "image 0: no such world");
	im[0].world = 1;
	im[0].home = 1;
	REFUSE("a home for a world with none is refused",
	    "image 0: its world has no home");
	im[0].home = 0;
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
			if (!refused_for(&in, esp, 0, "image 0: its label"))
				ok = 0;
		}
		im[0].label = longl;
		if (!refused_for(&in, esp, 0, "image 0: its label"))
			ok = 0;
		if (ok)
			PASS();
		else
			FAILM("a bad label was taken");
	}
	im[0].label = "world/ab.a";
	REFUSE("a label with '/' is refused (the provisioner makes no "
	    "directory)", "image 0: its label");
	im[0].label = "ab.a";
	im[1] = im[0];
	in.nimage = 2;
	REFUSE("two images with one label are refused",
	    "images 0 and 1 have one label");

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
	if (unwrap(esp, "marco", "cherry", vkey) != 0 &&
	    unwrap(esp, "rescue", "banana", vkey) != 0)
		PASS();
	else
		FAILM("a wrong password unwrapped");

	TEST("each slot's boot blob holds its image, signature good");
	if ((buf = malloc(4096)) == NULL || (img = malloc(4096)) == NULL) {
		FAILM("malloc");
		goto cleanup;
	}
	ok = 1;
	for (i = 0; i < NSLOT; i++) {
		r = open_blob(esp, master[i], KEYS_BLOB_BOOT, slots[i].user,
		    buf, 4096);
		if (r != (ssize_t)signed_len[i] ||
		    memcmp(buf, signed_img[i], signed_len[i]) != 0 ||
		    keys_image_verify(pk, buf, (size_t)r, img, 4096,
		    &imglen) != 0 || imglen != 256)
			ok = 0;
	}
	if (ok)
		PASS();
	else
		FAILM("a boot blob is wrong");

	TEST("each slot's config blob parses to its hostname");
	ok = 1;
	for (i = 0; i < NSLOT; i++) {
		r = open_blob(esp, master[i], KEYS_BLOB_CONFIG,
		    slots[i].user, buf, 4096);
		if (r < 0 || keys_config_parse(buf, (size_t)r, &cfg) != 0 ||
		    cfg.len[KEYS_CONFIG_HOST] != strlen(slots[i].host) ||
		    memcmp(cfg.f[KEYS_CONFIG_HOST], slots[i].host,
		    cfg.len[KEYS_CONFIG_HOST]) != 0)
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
	    unwrap(q, unames[KEYS_MAX_SLOTS - 1], w[0].slot[1].pass,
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
	w[2].slot[0].pass = longpass;
	w[1].slot[0].user = "";
	in = install_of(q, w, NWORLD);
	if (fresh("long", q, sizeof(q)) && (in.esp = q, provision(&in)) == 0 &&
	    unwrap(q, longu, longpass, vkey) == 0 &&
	    unwrap(q, "", "decoy42", vkey) == 0)
		PASS();
	else
		FAILM("refused, or does not unwrap");

	/* ---- the images: root only, with a memory /tmp ---- */
	if (geteuid() != 0) {
		TEST("provision the images and open them the dom0 way");
		SKIPM("needs root (cryptsetup + loop + dm-crypt)");
		goto cleanup;
	}
	{
		struct statfs	sfs;

		if (statfs("/tmp", &sfs) != 0 || (sfs.f_type != TMPFS_MAGIC &&
		    sfs.f_type != RAMFS_MAGIC)) {
			TEST("provision the images and open them the dom0 way");
			SKIPM("/tmp is not a memory filesystem");
			goto cleanup;
		}
	}
	keyfiles_before = count_keyfiles();

	/* The install with images: A/B's two roots and home, the decoy's
	 * root, rescue's home; one root label as long as a label may be. */
	memset(longl, 'r', SESSION_IMAGE_LABEL_MAX);
	longl[SESSION_IMAGE_LABEL_MAX] = '\0';
	memset(im, 0, sizeof(im));
	im[0].world = 0; im[0].label = "ab.a"; im[0].bytes = IMG_BYTES;
	im[1].world = 0; im[1].label = longl; im[1].bytes = IMG_BYTES;
	im[2].world = 0; im[2].label = "ab.home"; im[2].home = 1;
	im[2].bytes = IMG_BYTES;
	im[3].world = 1; im[3].label = "decoy"; im[3].bytes = IMG_BYTES;
	im[4].world = 2; im[4].label = "rescue.home"; im[4].home = 1;
	im[4].bytes = IMG_BYTES;
	stick(w);

	TEST("the store is refused when missing, a link, or not root's alone");
	(void)fresh("esp-store", esp, sizeof(esp));
	in = install_of(esp, w, NWORLD);
	in.images = im;
	in.nimage = 5;
	in.store = "/nonexistent" SESSION_IMAGE_ROOT;
	ok = refused_for(&in, esp, 0, "image store /nonexistent");
	store_at("gw", store, sizeof(store), 0770, 0);
	in.store = store;
	ok = ok && refused_for(&in, esp, 0, "not root's alone");
	store_at("ow", store, sizeof(store), 0702, 0);
	ok = ok && refused_for(&in, esp, 0, "not root's alone");
	store_at("nr", store, sizeof(store), 0700, 65534);
	ok = ok && refused_for(&in, esp, 0, "not root's alone");
	store_at("real", store, sizeof(store), 0700, 0);
	(void)snprintf(q, sizeof(q), "%s/ln", dir);
	(void)snprintf(p, sizeof(p), "%s/ln/swmdata", dir);
	if (mkdir(q, 0700) != 0 || mkdir(p, 0700) != 0)
		ok = 0;
	(void)snprintf(q, sizeof(q), "%s/ln%s", dir, SESSION_IMAGE_ROOT);
	if (symlink(store, q) != 0)
		ok = 0;
	in.store = q;
	ok = ok && refused_for(&in, esp, 0, "image store ");
	if (ok && count_prefix(store, "") == 0)
		PASS();
	else
		FAILM("a bad store was taken");

	/* The key-files go only to a memory /tmp: a disk one is refused. */
	TEST("a /tmp that is not a memory filesystem is refused");
	{
		pid_t	pid;
		int	st;

		if ((pid = fork()) == 0) {
			in.store = store;
			_exit(unshare(CLONE_NEWNS) == 0 &&
			    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
			    mount(dir, "/tmp", NULL, MS_BIND, NULL) == 0 &&
			    refused_for(&in, esp, 0, "not a memory filesystem") ? 0 : 1);
		}
		if (pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
		    count_prefix(store, "") == 0)
			PASS();
		else
			FAILM("a disk /tmp was taken");
	}

	TEST("a failure making an image removes all the call made");
	in.store = store;
	im[5] = im[3];
	im[5].label = "small";
	im[5].bytes = SMALL_BYTES;	/* mkfs.xfs refuses it */
	in.nimage = 6;
	if (refused_for(&in, esp, 0, "mkfs.xfs") &&
	    count_prefix(store, "") == 0 && keyfiles_unchanged() &&
	    no_mappers())
		PASS();
	else
		FAILM("a blob, an image, a key-file or a mapping stayed");

	TEST("an image already there: refused, it untouched, nothing made");
	(void)snprintf(p, sizeof(p), "%s/decoy", store);
	{
		int	fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);

		if (fd >= 0) {
			(void)write(fd, "there", 5);
			(void)close(fd);
		}
	}
	in.nimage = 5;
	if (stat(p, &sb1) == 0 && refused_for(&in, esp, 0, "decoy") &&
	    stat(p, &sb2) == 0 && sb1.st_ino == sb2.st_ino &&
	    sb2.st_size == 5 && count_prefix(store, "") == 1 &&
	    keyfiles_unchanged() && no_mappers())
		PASS();
	else
		FAILM("the image was touched, or something stayed");
	(void)unlink(p);

	TEST("provision the install with its images");
	if (provision(&in) != 0 || !signals_default()) {
		FAILM("provision");
		goto cleanup;
	}
	PASS();

	TEST("keys.wrap and every image 0600; no key-file, no mapping");
	(void)snprintf(p, sizeof(p), "%s/%s", esp, PROVISION_WRAP_NAME);
	if (mode_is(p, 0600) && count_prefix(store, "") == 5 &&
	    all_mode(store, 0600) && keyfiles_unchanged() && no_mappers())
		PASS();
	else
		FAILM("mode, key-file or mapping");

	/* Read back the dom0 way: masters by unwrap, homes by their blobs. */
	for (i = 0; i < NSLOT; i++)
		if (unwrap(esp, slots[i].user, slots[i].pass, master[i]) != 0)
			memset(master[i], 0, KEYS_MASTER_LEN);
	TEST("each root opens with keys_data_key(master, its label)");
	ok = 1;
	for (i = 0; i < 5; i++) {
		if (im[i].home)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", store, im[i].label);
		if (keys_data_key(master[im[i].world == 0 ? 0 : im[i].world + 1],
		    im[i].label, vkey) != 0 || open_is_xfs(p, vkey) != 1)
			ok = 0;
	}
	if (ok)
		PASS();
	else
		FAILM("a root did not open to the 4096-sector xfs");

	TEST("each home opens with its home blob's key");
	(void)snprintf(p, sizeof(p), "%s/ab.home", store);
	(void)snprintf(q, sizeof(q), "%s/rescue.home", store);
	if (open_blob(esp, master[0], KEYS_BLOB_HOME, NULL, home[0],
	    sizeof(home[0])) == KEYS_HOME_KEY_LEN &&
	    open_blob(esp, master[3], KEYS_BLOB_HOME, NULL, home[2],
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

cleanup:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(home, sizeof(home));
	explicit_bzero(vkey, sizeof(vkey));
	free(buf);
	free(img);
	for (n = 0; n < NSLOT; n++)
		free(signed_img[n]);
	free(signed_big);
	(void)snprintf(p, sizeof(p), "rm -rf '%s'", dir);
	(void)system(p);
	printf("\n%d tests, %d passed, %d skipped, %d failed\n",
	    tests_run, tests_passed, tests_skipped, tests_run - tests_passed);
	strict = getenv("FAIL_ON_SKIP");
	if (tests_skipped > 0 && strict != NULL && strcmp(strict, "1") == 0) {
		printf("FAIL_ON_SKIP: %d case(s) did not run\n", tests_skipped);
		return (1);
	}
	return (tests_passed == tests_run ? 0 : 1);
}
