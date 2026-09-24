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
 * provision -- M7 appliance provisioning, install-time: the one provisioner.
 *
 * ONE call, provision, lays a whole install, and ONE process holds every
 * key it makes: the swmdata disk key (D1, shared by every world), a master
 * per world, and a home key per world that has a home, in locked memory.
 * It writes every blob the stub opens to the ESP -- per slot the sealed,
 * release-signed boot image and the sealed world config, per world the
 * sealed disk key and, with a home, home key -- then formats each image in
 * the store under a key it holds (a root keyed keys_data_key(master,
 * label), the label the monitor keys it by; a home under its home key),
 * and last writes keys.wrap, each slot wrapping its world's master under
 * its (username, password).  So the credential the operator types at boot
 * and every volume key the dom0 uses descend from keys made here, and
 * none is written to disk in the clear.  The installer calls it; so does
 * mkkeys, the test fixture, which reads back what it needs the way the
 * stub does.
 *
 * The per-image on-disk recipe is the one the daemonless dom0 opens
 * ioctl-only (lib/libsession/dmcrypt.c): LUKS2, aes-xts-plain64, a 512-bit
 * (64-byte) volume key, the data area at DMCRYPT_LUKS2_OFFSET_SECTORS (32768
 * 512-byte sectors = 16 MiB), and a 4096-byte encryption sector (dmcrypt.c
 * hardcodes sector_size:4096, so we pin it here rather than trust a
 * device-dependent cryptsetup default).  cryptsetup and mkfs.xfs are forked
 * -- install-time tools, exactly as plan.c forks them to format the root --
 * through run_cmd, with a fixed PATH and environment.  The volume key is
 * handed to cryptsetup through a temp key-file on the memory /tmp, shredded
 * right after luksFormat reads it; the throwaway keyslot passphrase goes on
 * a pipe.
 *
 * Fail closed: every input is checked before a key is made or a file
 * written, and no file is ever clobbered (O_EXCL, never through a link).
 * keys.wrap is written last, so an ESP with a keys.wrap is a whole
 * install; any failure removes every blob and image the call made.
 * SIGINT/SIGTERM/SIGHUP are held off for the call, so an interrupt lands
 * only after that cleanup.  Linux only: the memory-/tmp check reads statfs
 * magic numbers.
 */

#include "installer/install.h"
#include "installer/provision.h"
#include "lib/libsession/session.h"	/* session_image_label_valid */

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>

#include <linux/magic.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* The data area offset, in 512-byte sectors: DMCRYPT_LUKS2_OFFSET_SECTORS. */
#define PROVISION_LUKS_OFFSET	"32768"
/* The encryption sector size: dmcrypt.c hardcodes sector_size:4096. */
#define PROVISION_LUKS_SECTOR	"4096"
/* The volume key, in bits: all of keys_data_key. */
#define PROVISION_LUKS_KEY_BITS	"512"
_Static_assert(KEYS_DATA_KEY_LEN * 8 == 512, "LUKS2 key size is the data key");
/*
 * Keyslot 0 KDF iterations.  The slot's passphrase is random and thrown
 * away (format_image), so its KDF strength buys nothing: take the least
 * work cryptsetup accepts.
 */
#define PROVISION_SLOT_ITERS	"1000"
/* Random bytes in that throwaway keyslot passphrase (hex-encoded). */
#define PROVISION_SLOTPASS_LEN	32
/* The dm name "swmimg-<pid>-<idx>" and its /dev/mapper path. */
#define PROVISION_MAPNAME_MAX	64
/* Bytes of zeros shred_tmpfile writes at a time. */
#define PROVISION_SHRED_CHUNK	64


/* The blobs an install writes: two per slot, two per world. */
#define PROVISION_ESP_FILES_MAX	\
	(2 * KEYS_MAX_SLOTS + 2 * PROV_WORLDS_MAX)

_Static_assert(KEYS_HOME_KEY_LEN == KEYS_DATA_KEY_LEN,
    "a home key is a LUKS2 volume key, like a data key");
_Static_assert(SESSION_IMAGE_LABEL_MAX == KEYS_DATA_ID_MAX,
    "an image label is a keys_data_key id");

/*
 * Every secret the call holds, in one place, so one mlock covers them all
 * and one wipe clears them all.  Page-granular mlock/munlock do not nest,
 * so the struct gets pages of its own (mmap): unlocking it can never
 * unlock a page some other secret shares.  With the keys it holds what
 * the call has made -- the blobs by name under espfd, the images by label
 * under storefd -- so a failure removes all of it.
 */
struct prov_keys {
	struct keys_wrap	kw;		/* wrapped masters + salts */
	uint8_t			disk[KEYS_DISK_KEY_LEN];
	uint8_t			master[PROV_WORLDS_MAX][KEYS_MASTER_LEN];
	uint8_t			home[PROV_WORLDS_MAX][KEYS_HOME_KEY_LEN];
	uint8_t			vkey[KEYS_DATA_KEY_LEN];
	uint8_t			slot_raw[PROVISION_SLOTPASS_LEN];
	char			slot_hex[PROVISION_SLOTPASS_LEN * 2 + 1];
	uint8_t			wrapbuf[KEYS_WRAP_WIRE_LEN];
	char			blob[PROVISION_ESP_FILES_MAX]
				    [KEYS_BLOB_NAME_LEN + 1];
	size_t			nblob;
	const char		*img[PROVISION_IMAGES_MAX];
	size_t			nimg;
	int			espfd;
	int			storefd;
};

/* The forked tools' whole environment: the fixed PATH, nothing inherited. */
static char		prov_env_path[] = "PATH=" INSTALL_EXEC_PATH;
static char *const	prov_envp[] = { prov_env_path, NULL };

/* Write the whole buffer to fd, retrying short and interrupted writes. */
static int
write_all(int fd, const void *buf, size_t len)
{
	const uint8_t	*p = buf;
	size_t		 off = 0;

	while (off < len) {
		ssize_t	w = write(fd, p + off, len - off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		off += (size_t)w;
	}
	return (0);
}

/*
 * Run one tool through the installer's executor (installer/execute.c):
 * argv (no shell, so nothing to quote), fed input on stdin when non-NULL,
 * in the fixed environment.  0 on a clean exit(0), -1 otherwise.
 */
static int
run(const char *desc, const char *const argv[], char *input)
{
	struct step	s;

	memset(&s, 0, sizeof(s));
	s.kind = STEP_CMD;
	s.desc = (char *)desc;
	s.argv = (char **)argv;
	s.input = input;
	if (run_cmd(&s, prov_envp) != 0) {
		warnx("%s failed", desc);
		return (-1);
	}
	return (0);
}

/* Hex-encode n bytes into out (out must hold n*2 + 1). */
static void
hex_encode(const uint8_t *in, size_t n, char *out)
{
	static const char	hexd[] = "0123456789abcdef";
	size_t			i;

	for (i = 0; i < n; i++) {
		out[i * 2] = hexd[in[i] >> 4];
		out[i * 2 + 1] = hexd[in[i] & 0x0f];
	}
	out[n * 2] = '\0';
}

/* Overwrite the temp key-file's len bytes, unlink it, and free the path. */
static void
shred_tmpfile(char *path, size_t len)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
		uint8_t	z[PROVISION_SHRED_CHUNK];
		size_t	off = 0;

		memset(z, 0, sizeof(z));
		while (off < len) {
			size_t	chunk = len - off < sizeof(z) ?
			    len - off : sizeof(z);

			if (write_all(fd, z, chunk) != 0)
				break;
			off += chunk;
		}
		(void)fsync(fd);
		(void)close(fd);
	}
	(void)unlink(path);
	free(path);
}

/*
 * Write len secret bytes to a fresh 0600 temp file under /tmp (a tmpfs in
 * the install/rescue environment, so the key material never lands on the
 * target disk) and return its malloc'd path; NULL on failure.  The caller
 * shreds and unlinks it with shred_tmpfile right after the one command
 * that reads it.  A fixed /tmp is used rather than $TMPDIR so an inherited
 * environment cannot redirect key material to an attacker's path; it is a
 * memory filesystem (tmp_ok, checked before the install starts).
 */
static char *
write_secret_tmpfile(const uint8_t *buf, size_t len)
{
	char	tmpl[] = "/tmp/.swmkeyXXXXXX";
	char	*path;
	int	fd;

	if ((fd = mkstemp(tmpl)) < 0) {
		warn("mkstemp");
		return (NULL);
	}
	/* Own the path before a secret byte lands: every failure shreds. */
	if ((path = strdup(tmpl)) == NULL) {
		warn("strdup");
		(void)close(fd);
		(void)unlink(tmpl);	/* still empty */
		return (NULL);
	}
	(void)fchmod(fd, 0600);	/* mkstemp is 0600 already; be explicit */
	if (write_all(fd, buf, len) != 0) {
		warn("write key-file");
		(void)close(fd);
		shred_tmpfile(path, len);
		return (NULL);
	}
	if (close(fd) != 0) {
		warn("close key-file");
		shred_tmpfile(path, len);
		return (NULL);
	}
	return (path);
}

/* fsync path itself (a file or a directory).  0, or -1. */
static int
fsync_path(const char *path)
{
	int	fd, rc = 0;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		warn("open %s", path);
		return (-1);
	}
	if (fsync(fd) != 0) {
		warn("fsync %s", path);
		rc = -1;
	}
	(void)close(fd);
	return (rc);
}

/*
 * Write buf to a new file name under dirfd, 0600 (O_EXCL, O_NOFOLLOW: never
 * clobber, never through a link), synced.  A failure removes it.  0, or -1.
 */
static int
write_new_at(int dirfd, const char *name, const uint8_t *buf, size_t len)
{
	int	fd;

	if ((fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0) {
		warn("create %s", name);
		return (-1);
	}
	if (write_all(fd, buf, len) != 0 || fsync(fd) != 0) {
		warn("write %s", name);
		(void)close(fd);
		(void)unlinkat(dirfd, name, 0);
		return (-1);
	}
	if (close(fd) != 0) {
		warn("close %s", name);
		(void)unlinkat(dirfd, name, 0);
		return (-1);
	}
	return (0);
}

/*
 * A world credential the boot stub can type: printable ASCII only (its
 * console reads nothing else, bin/swmstub read_line) and at most max bytes.
 * Empty only where empty_ok (the username: keys_slot_add takes "").
 */
static int
stub_typeable(const char *s, size_t max, int empty_ok)
{
	size_t	n;

	for (n = 0; s[n] != '\0'; n++) {
		if (n >= max)
			return (0);
		if (!keys_typeable((unsigned char)s[n]))
			return (0);
	}
	return (n > 0 || empty_ok);
}


/*
 * The key-files cryptsetup reads go to /tmp, so /tmp must be a memory
 * filesystem: a key written to a disk-backed /tmp could outlive a crash
 * inside the window.  (tmpfs can page to swap; the install environment
 * has none.)  Checked once, before the install starts.  1 if so.
 */
static int
tmp_ok(void)
{
	struct statfs	sfs;

	if (statfs("/tmp", &sfs) != 0 || (sfs.f_type != TMPFS_MAGIC &&
	    sfs.f_type != RAMFS_MAGIC)) {
		warnx("provision: /tmp is not a memory filesystem: no key "
		    "goes there");
		return (0);
	}
	return (1);
}

/* The store's path ends in SESSION_IMAGE_ROOT (the target's, or the root). */
static int
store_is_root(const char *store)
{
	size_t	sl = strlen(store), rl = strlen(SESSION_IMAGE_ROOT);

	return (sl >= rl && strcmp(store + sl - rl, SESSION_IMAGE_ROOT) == 0);
}

/*
 * The image store is where root creates the images and where cryptsetup
 * and mkfs.xfs then reopen them by name, so nobody but root may add,
 * remove or swap an entry in it: a real directory (never a link),
 * root-owned, and not group- or other-writable.  Opened once; the images
 * are made and removed under the fd.  The fd, or -1.
 */
static int
store_open(const char *store)
{
	struct stat	sb;
	int		fd;

	if ((fd = open(store, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("image store %s", store);
		return (-1);
	}
	if (fstat(fd, &sb) != 0 || sb.st_uid != 0 ||
	    (sb.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
		warnx("image store %s: not root's alone (root-owned, not "
		    "group or other writable)", store);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* A fresh sparse image of bytes, label under storefd (O_EXCL, 0600). */
static int
alloc_image(int storefd, const char *label, uint64_t bytes)
{
	int	fd;

	if ((fd = openat(storefd, label, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0600)) < 0) {
		warn("create image %s", label);
		return (-1);
	}
	if (ftruncate(fd, (off_t)bytes) != 0 || close(fd) != 0) {
		warn("size image %s", label);
		(void)close(fd);
		(void)unlinkat(storefd, label, 0);
		return (-1);
	}
	return (0);
}

/*
 * LUKS2-format an already-allocated image so the dom0 can open it ioctl-only,
 * then lay an (empty) xfs inside it.  k->vkey, the 64-byte key
 * make_image put there, is the LUKS2 VOLUME KEY (the actual
 * data-encrypting key the dom0 re-derives, or its home key).  A random
 * throwaway passphrase fills keyslot 0 only so cryptsetup can open the
 * image here to run mkfs -- the dom0 never uses that slot (it opens with
 * the volume key directly), and the passphrase is discarded, so its KDF
 * strength is irrelevant.  The passphrase goes to
 * cryptsetup on a pipe (--key-file -); the volume key goes through a temp
 * key-file shredded as soon as luksFormat returns.  The filesystem is left
 * EMPTY; population (a minimal rootfs) is a later, separate concern.
 */
static int
format_image(const char *img, struct prov_keys *k, unsigned int idx)
{
	char	 mapname[PROVISION_MAPNAME_MAX];
	char	 mapperpath[sizeof("/dev/mapper/") + PROVISION_MAPNAME_MAX];
	char	*vkeyfile = NULL;
	int	 rc = -1, opened = 0;

	(void)snprintf(mapname, sizeof(mapname), "swmimg-%ld-%u",
	    (long)getpid(), idx);
	(void)snprintf(mapperpath, sizeof(mapperpath), "/dev/mapper/%s",
	    mapname);

	if (keys_random(k->slot_raw, sizeof(k->slot_raw)) != 0) {
		warnx("keys_random (keyslot passphrase)");
		goto out;
	}
	hex_encode(k->slot_raw, sizeof(k->slot_raw), k->slot_hex);
	explicit_bzero(k->slot_raw, sizeof(k->slot_raw));

	if ((vkeyfile = write_secret_tmpfile(k->vkey,
	    sizeof(k->vkey))) == NULL)
		goto out;
	{
		const char *const av[] = {
		    "cryptsetup", "luksFormat", "--type", "luks2",
		    "--cipher", "aes-xts-plain64",
		    "--key-size", PROVISION_LUKS_KEY_BITS,
		    "--pbkdf", "pbkdf2",
		    "--pbkdf-force-iterations", PROVISION_SLOT_ITERS,
		    "--sector-size", PROVISION_LUKS_SECTOR,
		    "--volume-key-file", vkeyfile,
		    "--offset", PROVISION_LUKS_OFFSET,
		    "--batch-mode", "--key-file", "-", img, NULL };
		int	fmt;

		fmt = run("luksFormat session image", av, k->slot_hex);
		/* The volume key's only reader is done: shred it now. */
		shred_tmpfile(vkeyfile, sizeof(k->vkey));
		vkeyfile = NULL;
		if (fmt != 0)
			goto out;
	}
	{
		const char *const av[] = {
		    "cryptsetup", "open", "--type", "luks2",
		    "--key-file", "-", img, mapname, NULL };

		if (run("open session image", av, k->slot_hex) != 0)
			goto out;
	}
	opened = 1;
	/* The passphrase's last use was the open. */
	explicit_bzero(k->slot_hex, sizeof(k->slot_hex));
	{
		const char *const av[] = {
		    "mkfs.xfs", "-q", "-f", mapperpath, NULL };

		if (run("mkfs.xfs on session image", av, NULL) != 0)
			goto out;
	}
	rc = 0;
out:
	if (opened) {
		const char *const av[] = {
		    "cryptsetup", "close", mapname, NULL };

		/* A mapping left open is a failure, not a success. */
		if (run("close session image", av, NULL) != 0)
			rc = -1;
	}
	/* What mkfs wrote through the mapping must reach the image file. */
	if (rc == 0 && fsync_path(img) != 0)
		rc = -1;
	explicit_bzero(k->slot_raw, sizeof(k->slot_raw));
	explicit_bzero(k->slot_hex, sizeof(k->slot_hex));
	if (vkeyfile != NULL)
		shred_tmpfile(vkeyfile, sizeof(k->vkey));
	return (rc);
}

/*
 * Hold off SIGINT/SIGTERM/SIGHUP until every return path has cleaned up: a
 * signal mid-run would strand a key-file, a mapping or a half install.  A
 * pending one lands when prov_release restores the mask.  SIGPIPE is
 * ignored so a tool that exits before reading its passphrase fails the
 * step (EPIPE) instead of killing us before cleanup.  The tools themselves
 * run with the default signal state (execute.c).  0, or -1.
 */
struct prov_sig {
	sigset_t		omask;
	struct sigaction	opipe;
};

static int
prov_hold(struct prov_sig *s)
{
	struct sigaction	ign;
	sigset_t		block;

	(void)sigemptyset(&block);
	(void)sigaddset(&block, SIGINT);
	(void)sigaddset(&block, SIGTERM);
	(void)sigaddset(&block, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &block, &s->omask) != 0) {
		warn("sigprocmask");
		return (-1);
	}
	memset(&ign, 0, sizeof(ign));
	ign.sa_handler = SIG_IGN;
	(void)sigemptyset(&ign.sa_mask);
	if (sigaction(SIGPIPE, &ign, &s->opipe) != 0) {
		warn("sigaction SIGPIPE");
		(void)sigprocmask(SIG_SETMASK, &s->omask, NULL);
		return (-1);
	}
	return (0);
}

static void
prov_release(struct prov_sig *s)
{
	(void)sigaction(SIGPIPE, &s->opipe, NULL);
	(void)sigprocmask(SIG_SETMASK, &s->omask, NULL);
}

/*
 * The keys' own pages, pinned before a secret exists.  An unpinned master
 * could page to swap, so failing to pin is fatal: no key is made.
 */
static struct prov_keys *
keys_pages(void)
{
	struct prov_keys	*k;

	k = mmap(NULL, sizeof(*k), PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (k == MAP_FAILED) {
		warn("mmap provision keys");
		return (NULL);
	}
	if (mlock(k, sizeof(*k)) != 0) {
		warn("mlock provision keys");
		(void)munmap(k, sizeof(*k));
		return (NULL);
	}
#ifdef MADV_DONTDUMP
	(void)madvise(k, sizeof(*k), MADV_DONTDUMP);
#endif
	k->espfd = -1;
	k->storefd = -1;
	return (k);
}

/*
 * The end of a call: on failure remove every blob and image it made, then
 * close its directories and wipe and unpin the keys.
 */
static void
keys_done(struct prov_keys *k, int failed)
{
	size_t	i;

	if (k == NULL)
		return;
	if (failed) {
		for (i = 0; i < k->nblob; i++)
			(void)unlinkat(k->espfd, k->blob[i], 0);
		for (i = 0; i < k->nimg; i++)
			(void)unlinkat(k->storefd, k->img[i], 0);
		if (k->espfd >= 0)
			(void)fsync(k->espfd);
		if (k->storefd >= 0)
			(void)fsync(k->storefd);
	}
	if (k->espfd >= 0)
		(void)close(k->espfd);
	if (k->storefd >= 0)
		(void)close(k->storefd);
	explicit_bzero(k, sizeof(*k));
	(void)munlock(k, sizeof(*k));
	(void)munmap(k, sizeof(*k));
}

/*
 * One slot, checked before any key exists.  Name the world and slot by
 * index, never the username: it is untrusted and could carry escapes.  pt
 * is KEYS_CONFIG_MAX of scratch the config is built into, to check it.
 */
static int
slot_ok(const struct prov_slot *s, size_t w, size_t i,
    const uint8_t *release_pk, uint8_t *pt)
{
	uint8_t	*img;
	size_t	 len;
	int	 good;

	/* A world the stub cannot type is a world that cannot boot. */
	if (s->user == NULL || !stub_typeable(s->user, KEYS_WORLD_USER_MAX,
	    1)) {
		warnx("provision: world %zu slot %zu: the username must be at "
		    "most %d printable ASCII chars", w, i, KEYS_WORLD_USER_MAX);
		return (0);
	}
	if (s->pass == NULL || !stub_typeable(s->pass, KEYS_WORLD_PASS_MAX,
	    0)) {
		warnx("provision: world %zu slot %zu: the password must be "
		    "1-%d printable ASCII chars", w, i, KEYS_WORLD_PASS_MAX);
		return (0);
	}
	/*
	 * The boot image: one the stub reads (the blob within its cap) and
	 * one it runs -- release-signed under the key the stub trusts.
	 */
	if (s->image == NULL || s->imagelen <= KEYS_SIG_LEN ||
	    s->imagelen > KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD) {
		warnx("provision: world %zu slot %zu: no boot image, or one "
		    "too large for the stub", w, i);
		return (0);
	}
	if ((img = malloc(s->imagelen)) == NULL) {
		warn("malloc");
		return (0);
	}
	good = keys_image_verify(release_pk, s->image, s->imagelen, img,
	    s->imagelen, &len) == 0;
	free(img);
	if (!good) {
		warnx("provision: world %zu slot %zu: the boot image is not "
		    "signed by the release key", w, i);
		return (0);
	}
	/* The config the stub would refuse is refused here. */
	if (keys_config_build(&s->config, pt, KEYS_CONFIG_MAX) == 0) {
		warnx("provision: world %zu slot %zu: a config the stub would "
		    "refuse", w, i);
		return (0);
	}
	return (1);
}

/*
 * One image, checked before any key exists: of a world there is, with a
 * home key if it is the home, and a label the monitor keys by
 * (session_image_label_valid) at the top of the store -- no '/': the
 * provisioner makes no directories.  Name it by index: it is untrusted.
 */
static int
image_ok(const struct prov_install *in, size_t i)
{
	const struct prov_image	*im = &in->images[i];
	size_t			 j;

	if (im->world >= in->nworld) {
		warnx("provision: image %zu: no such world", i);
		return (0);
	}
	if (im->home && !in->worlds[im->world].home) {
		warnx("provision: image %zu: its world has no home", i);
		return (0);
	}
	if (!session_image_label_valid(im->label) ||
	    strchr(im->label, '/') != NULL) {
		warnx("provision: image %zu: its label is 1-%d bytes, no '/', "
		    "not \".\" or \"..\"", i, SESSION_IMAGE_LABEL_MAX);
		return (0);
	}
	for (j = 0; j < i; j++)
		if (strcmp(in->images[j].label, im->label) == 0) {
			warnx("provision: images %zu and %zu have one label",
			    j, i);
			return (0);
		}
	return (1);
}

/*
 * Every input, before a key is made or a file written.  pt is
 * KEYS_CONFIG_MAX of scratch.  1 if the install can be laid.
 */
static int
install_ok(const struct prov_install *in, uint8_t *pt)
{
	const char	*user[KEYS_MAX_SLOTS];
	size_t		 nslot = 0, w, i, j;

	if (in->release_pk == NULL || in->esp == NULL ||
	    in->worlds == NULL || in->nworld == 0 ||
	    in->nworld > PROV_WORLDS_MAX) {
		warnx("provision: a release key, an ESP and 1 to %d worlds",
		    PROV_WORLDS_MAX);
		return (0);
	}
	if (in->nimage > PROVISION_IMAGES_MAX ||
	    (in->nimage > 0 && (in->images == NULL || in->store == NULL))) {
		warnx("provision: at most %d images, with a store",
		    PROVISION_IMAGES_MAX);
		return (0);
	}
	/*
	 * The store is the image root the monitor keys by: SESSION_IMAGE_ROOT
	 * on the target, so its path ends in it.  Any other directory would
	 * key every root by a label the monitor never derives.
	 */
	if (in->nimage > 0 && !store_is_root(in->store)) {
		warnx("provision: the image store must be %s on the target",
		    SESSION_IMAGE_ROOT);
		return (0);
	}
	for (w = 0; w < in->nworld; w++) {
		if (in->worlds[w].nslot == 0 ||
		    in->worlds[w].nslot > PROV_SLOTS_MAX) {
			warnx("provision: world %zu: 1 or %d slots", w,
			    PROV_SLOTS_MAX);
			return (0);
		}
		for (i = 0; i < in->worlds[w].nslot; i++) {
			if (nslot == KEYS_MAX_SLOTS) {
				warnx("provision: at most %d slots in all",
				    KEYS_MAX_SLOTS);
				return (0);
			}
			if (!slot_ok(&in->worlds[w].slot[i], w, i,
			    in->release_pk, pt))
				return (0);
			user[nslot++] = in->worlds[w].slot[i].user;
		}
	}
	/* The username selects the world: one username, one slot. */
	for (i = 0; i < nslot; i++)
		for (j = i + 1; j < nslot; j++)
			if (strcmp(user[i], user[j]) == 0) {
				warnx("provision: slots %zu and %zu have one "
				    "username", i, j);
				return (0);
			}
	for (i = 0; i < in->nimage; i++)
		if (!image_ok(in, i))
			return (0);
	return (in->nimage == 0 || tmp_ok());
}

/*
 * Seal ptlen bytes of pt under master as the blob keys_blob_name(master,
 * kind, user) names, a new file under k->espfd, recorded so a failure
 * removes it.  0, or -1.
 */
static int
seal_blob(struct prov_keys *k, const uint8_t master[KEYS_MASTER_LEN],
    int kind, const char *user, const uint8_t *pt, size_t ptlen)
{
	char	*name = k->blob[k->nblob];
	uint8_t	*env;
	size_t	 cap = ptlen + KEYS_BLOB_OVERHEAD, envlen;
	int	 rc = -1;

	if (keys_blob_name(master, kind, user, name) != 0) {
		warnx("provision: keys_blob_name");
		return (-1);
	}
	if ((env = malloc(cap)) == NULL) {
		warn("malloc");
		return (-1);
	}
	if ((envlen = keys_blob_seal(master, name, pt, ptlen, env,
	    cap)) == 0)
		warnx("provision: keys_blob_seal");
	else if (write_new_at(k->espfd, name, env, envlen) == 0) {
		k->nblob++;
		rc = 0;
	}
	free(env);
	return (rc);
}

/*
 * One image: made under the store, recorded so a failure removes it, and
 * formatted under its key -- a root's derived from its label, a home's the
 * world's home key.  cryptsetup and mkfs.xfs take it by a path bound to
 * the open store, /proc/<pid>/fd/<storefd>/<label>: whatever becomes of
 * the store's name, they reach the directory this call checked and
 * opened.  0, or -1.
 */
static int
make_image(struct prov_keys *k, const struct prov_image *im)
{
	char	*path;
	int	 rc = -1;

	if (alloc_image(k->storefd, im->label, im->bytes != 0 ? im->bytes :
	    PROVISION_IMAGE_DEFAULT_BYTES) != 0)
		return (-1);
	k->img[k->nimg++] = im->label;
	if (asprintf(&path, "/proc/%ld/fd/%d/%s", (long)getpid(), k->storefd,
	    im->label) < 0) {
		warn("asprintf");
		return (-1);
	}
	if (im->home)
		memcpy(k->vkey, k->home[im->world], sizeof(k->vkey));
	else if (keys_data_key(k->master[im->world], im->label,
	    k->vkey) != 0) {
		warnx("keys_data_key (image %s)", im->label);
		goto out;
	}
	if (format_image(path, k, (unsigned int)k->nimg) == 0)
		rc = 0;
out:
	explicit_bzero(k->vkey, sizeof(k->vkey));
	free(path);
	return (rc);
}

int
provision(const struct prov_install *in)
{
	struct prov_keys	*k = NULL;
	struct prov_sig		 sig;
	const struct prov_world	*wo;
	const struct prov_slot	*s;
	struct stat		 sb;
	uint8_t			 id[KEYS_ID_LEN], *pt;
	size_t			 w, i, n, wlen;
	int			 rc = -1, espfd = -1, storefd = -1, there;

	if (in == NULL) {
		warnx("provision: no install");
		return (-1);
	}
	if ((pt = malloc(KEYS_CONFIG_MAX)) == NULL) {
		warn("malloc");
		return (-1);
	}
	explicit_bzero(id, sizeof(id));
	if (!install_ok(in, pt))
		goto early;

	/*
	 * The ESP, opened once and never through a link; every file goes in
	 * by name under it.  One that already holds a keys.wrap (or a link
	 * of that name) is some install's: refused before any work.  So is
	 * a store that is not root's alone.
	 */
	if ((espfd = open(in->esp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("ESP %s", in->esp);
		goto early;
	}
	if ((there = fstatat(espfd, PROVISION_WRAP_NAME, &sb,
	    AT_SYMLINK_NOFOLLOW)) == 0 || errno != ENOENT) {
		if (there == 0)
			warnx("ESP %s: %s is there already", in->esp,
			    PROVISION_WRAP_NAME);
		else
			warn("ESP %s: %s", in->esp, PROVISION_WRAP_NAME);
		goto early;
	}
	if (in->nimage > 0 && (storefd = store_open(in->store)) < 0)
		goto early;
	if (prov_hold(&sig) != 0)
		goto early;
	if ((k = keys_pages()) == NULL)
		goto out;
	k->espfd = espfd;
	k->storefd = storefd;
	espfd = storefd = -1;		/* k owns them now */

	/*
	 * The keys: the disk key, a master per world, a home key per world
	 * with a home.  Then one keys.wrap in memory: each slot wraps its
	 * world's master under its credential.
	 */
	if (keys_random(k->disk, sizeof(k->disk)) != 0) {
		warnx("keys_random (disk key)");
		goto out;
	}
	keys_init(&k->kw);
	if (keys_random(id, sizeof(id)) != 0 ||
	    keys_set_id(&k->kw, id, sizeof(id)) != 0) {
		warnx("keys.wrap id");
		goto out;
	}
	for (w = 0; w < in->nworld; w++) {
		wo = &in->worlds[w];
		if (keys_gen_master(k->master[w]) != 0) {
			warnx("keys_gen_master");
			goto out;
		}
		if (wo->home && keys_random(k->home[w],
		    sizeof(k->home[w])) != 0) {
			warnx("keys_random (home key)");
			goto out;
		}
		for (i = 0; i < wo->nslot; i++)
			if (keys_slot_add(&k->kw, KEYS_SLOT_PASSWORD,
			    k->master[w], wo->slot[i].user, wo->slot[i].pass,
			    0) < 0) {
				warnx("keys_slot_add (world %zu slot %zu)",
				    w, i);
				goto out;
			}
	}
	if ((wlen = keys_serialize(&k->kw, k->wrapbuf,
	    sizeof(k->wrapbuf))) == 0) {
		warnx("keys_serialize");
		goto out;
	}

	/*
	 * The blobs, each named from its world's master: per slot the boot
	 * image (already release-signed: the installer never holds that key)
	 * and the config; per world the disk key, and the home key if any.
	 */
	for (w = 0; w < in->nworld; w++) {
		wo = &in->worlds[w];
		for (i = 0; i < wo->nslot; i++) {
			s = &wo->slot[i];
			if (seal_blob(k, k->master[w], KEYS_BLOB_BOOT,
			    s->user, s->image, s->imagelen) != 0)
				goto out;
			n = keys_config_build(&s->config, pt, KEYS_CONFIG_MAX);
			if (seal_blob(k, k->master[w], KEYS_BLOB_CONFIG,
			    s->user, pt, n) != 0)
				goto out;
		}
		if (seal_blob(k, k->master[w], KEYS_BLOB_DISK, NULL, k->disk,
		    sizeof(k->disk)) != 0)
			goto out;
		if (wo->home && seal_blob(k, k->master[w], KEYS_BLOB_HOME,
		    NULL, k->home[w], sizeof(k->home[w])) != 0)
			goto out;
	}
	if (fsync(k->espfd) != 0) {
		warn("fsync %s", in->esp);
		goto out;
	}

	/* The images, each under its key; durable before keys.wrap. */
	for (i = 0; i < in->nimage; i++)
		if (make_image(k, &in->images[i]) != 0)
			goto out;
	if (k->storefd >= 0 && fsync(k->storefd) != 0) {
		warn("fsync %s", in->store);
		goto out;
	}

	/* keys.wrap last: an ESP with a keys.wrap is a whole install. */
	if (write_new_at(k->espfd, PROVISION_WRAP_NAME, k->wrapbuf,
	    wlen) != 0)
		goto out;
	if (fsync(k->espfd) != 0) {
		warn("fsync %s", in->esp);
		(void)unlinkat(k->espfd, PROVISION_WRAP_NAME, 0);
		goto out;
	}
	rc = 0;
out:
	keys_done(k, rc != 0);
	prov_release(&sig);
early:
	if (espfd >= 0)
		(void)close(espfd);
	if (storefd >= 0)
		(void)close(storefd);
	explicit_bzero(pt, KEYS_CONFIG_MAX);	/* it names the worlds */
	free(pt);
	explicit_bzero(id, sizeof(id));
	return (rc);
}
