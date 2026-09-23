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
 * provision -- encrypted-session-image provisioning, install-time.
 *
 * The whole point is ONE process holding ONE world master: it writes
 * keys.wrap wrapping that master under (username, password), and derives
 * keys_data_key(master, session) to LUKS2-format that session's image --
 * so the credential the operator types at boot and the volume key the dom0
 * derives at launch descend from the same master, with no master ever
 * written to disk in the clear.  Every secret this file holds lives in one
 * struct prov_secrets on its own mlock'd pages, wiped before return.
 *
 * The per-image on-disk recipe is the one the daemonless dom0 opens
 * ioctl-only (lib/libsession/dmcrypt.c): LUKS2, aes-xts-plain64, a 512-bit
 * (64-byte) volume key = keys_data_key, the data area at
 * DMCRYPT_LUKS2_OFFSET_SECTORS (32768 512-byte sectors = 16 MiB), and a
 * 4096-byte encryption sector (dmcrypt.c hardcodes sector_size:4096, so we
 * pin it here rather than trust a device-dependent cryptsetup default).
 * cryptsetup and mkfs.xfs are forked -- install-time tools, exactly as
 * plan.c forks them to format the root -- through run_cmd, with a fixed
 * PATH and environment.  The volume key is derived in this process and
 * handed to cryptsetup through a temp key-file that is shredded right after
 * luksFormat reads it; the throwaway keyslot passphrase goes on a pipe.
 *
 * Fail closed: names, credential and image dir are checked before any disk
 * is touched, an existing image or keys.wrap is never clobbered (O_EXCL),
 * and any failure removes every image and the keys.wrap this call created,
 * so no half-provisioned world is ever left behind.  SIGINT/SIGTERM/SIGHUP
 * are held off for the duration, so an interrupt lands only after cleanup.
 */

#include "installer/install.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/session.h"	/* session_name_valid */

#include <sys/mman.h>
#include <sys/stat.h>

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

/*
 * Every secret provision_world holds, in one place, so one mlock covers
 * them all and one wipe clears them all.  Page-granular mlock/munlock do
 * not nest, so the struct gets pages of its own (mmap): unlocking it can
 * never unlock a page some other secret shares.
 */
struct prov_secrets {
	struct keys_wrap	kw;		/* wrapped master + salts */
	uint8_t			master[KEYS_MASTER_LEN];
	uint8_t			vkey[KEYS_DATA_KEY_LEN];
	uint8_t			slot_raw[PROVISION_SLOTPASS_LEN];
	char			slot_hex[PROVISION_SLOTPASS_LEN * 2 + 1];
	uint8_t			wrapbuf[KEYS_WRAP_WIRE_LEN];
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
 * environment cannot redirect key material to an attacker's path.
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

/* fsync the directory holding path, so a new entry in it is durable. */
static int
fsync_parent(const char *path)
{
	char	*dir, *slash;
	int	 rc;

	if ((dir = strdup(path)) == NULL) {
		warn("strdup");
		return (-1);
	}
	if ((slash = strrchr(dir, '/')) == NULL)
		rc = fsync_path(".");
	else {
		slash[slash == dir ? 1 : 0] = '\0';	/* keep a lone "/" */
		rc = fsync_path(dir);
	}
	free(dir);
	return (rc);
}

/* Write buf to a new file at path (O_EXCL: never clobber).  0, or -1. */
static int
write_new_file(const char *path, const uint8_t *buf, size_t len, mode_t mode)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    mode)) < 0) {
		warn("create %s", path);
		return (-1);
	}
	if (write_all(fd, buf, len) != 0) {
		warn("write %s", path);
		(void)close(fd);
		(void)unlink(path);
		return (-1);
	}
	if (fsync(fd) != 0) {
		warn("fsync %s", path);
		(void)close(fd);
		(void)unlink(path);
		return (-1);
	}
	if (close(fd) != 0) {
		warn("close %s", path);
		(void)unlink(path);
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
		if ((unsigned char)s[n] < 0x20 || (unsigned char)s[n] > 0x7e)
			return (0);
	}
	return (n > 0 || empty_ok);
}

/*
 * The image dir is where root creates the images and where cryptsetup and
 * mkfs.xfs then reopen them by name, so nobody but root may add, remove or
 * swap an entry in it: a real directory (not a symlink), root-owned, and
 * not group- or other-writable.  0, or -1.
 */
static int
image_dir_ok(const char *dir)
{
	struct stat	sb;

	if (lstat(dir, &sb) != 0) {
		warn("image dir %s", dir);
		return (-1);
	}
	if (!S_ISDIR(sb.st_mode)) {
		warnx("image dir %s: not a directory", dir);
		return (-1);
	}
	if (sb.st_uid != 0) {
		warnx("image dir %s: not owned by root", dir);
		return (-1);
	}
	if ((sb.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
		warnx("image dir %s: group or other writable", dir);
		return (-1);
	}
	return (0);
}

/* Create a fresh sparse image file of `bytes` (O_EXCL, 0600).  0, or -1. */
static int
alloc_image(const char *path, uint64_t bytes)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) < 0) {
		warn("create image %s", path);
		return (-1);
	}
	if (ftruncate(fd, (off_t)bytes) != 0) {
		warn("ftruncate %s", path);
		(void)close(fd);
		(void)unlink(path);
		return (-1);
	}
	if (close(fd) != 0) {
		warn("close %s", path);
		(void)unlink(path);
		return (-1);
	}
	return (0);
}

/*
 * LUKS2-format an already-allocated image so the dom0 can open it ioctl-only,
 * then lay an (empty) xfs inside it.  sec->vkey, the 64-byte keys_data_key,
 * is the LUKS2 VOLUME KEY (the actual data-encrypting key the dom0
 * re-derives).  A random throwaway passphrase fills keyslot 0 only so
 * cryptsetup can open the image here to run mkfs -- the dom0 never uses that
 * slot (it opens with the volume key directly), and the passphrase is
 * discarded, so its KDF strength is irrelevant.  The passphrase goes to
 * cryptsetup on a pipe (--key-file -); the volume key goes through a temp
 * key-file shredded as soon as luksFormat returns.  The filesystem is left
 * EMPTY; population (a minimal rootfs) is a later, separate concern.
 */
static int
format_image(const char *img, struct prov_secrets *sec, unsigned int idx)
{
	char	 mapname[PROVISION_MAPNAME_MAX];
	char	 mapperpath[sizeof("/dev/mapper/") + PROVISION_MAPNAME_MAX];
	char	*vkeyfile = NULL;
	int	 rc = -1, opened = 0;

	(void)snprintf(mapname, sizeof(mapname), "swmimg-%ld-%u",
	    (long)getpid(), idx);
	(void)snprintf(mapperpath, sizeof(mapperpath), "/dev/mapper/%s",
	    mapname);

	if (keys_random(sec->slot_raw, sizeof(sec->slot_raw)) != 0) {
		warnx("keys_random (keyslot passphrase)");
		goto out;
	}
	hex_encode(sec->slot_raw, sizeof(sec->slot_raw), sec->slot_hex);
	explicit_bzero(sec->slot_raw, sizeof(sec->slot_raw));

	if ((vkeyfile = write_secret_tmpfile(sec->vkey,
	    sizeof(sec->vkey))) == NULL)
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

		fmt = run("luksFormat session image", av, sec->slot_hex);
		/* The volume key's only reader is done: shred it now. */
		shred_tmpfile(vkeyfile, sizeof(sec->vkey));
		vkeyfile = NULL;
		if (fmt != 0)
			goto out;
	}
	{
		const char *const av[] = {
		    "cryptsetup", "open", "--type", "luks2",
		    "--key-file", "-", img, mapname, NULL };

		if (run("open session image", av, sec->slot_hex) != 0)
			goto out;
	}
	opened = 1;
	/* The passphrase's last use was the open. */
	explicit_bzero(sec->slot_hex, sizeof(sec->slot_hex));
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
	explicit_bzero(sec->slot_raw, sizeof(sec->slot_raw));
	explicit_bzero(sec->slot_hex, sizeof(sec->slot_hex));
	if (vkeyfile != NULL)
		shred_tmpfile(vkeyfile, sizeof(sec->vkey));
	return (rc);
}

int
provision_world(const char *wrap_path, const char *user, const char *pass,
    const char *image_dir, const char *const *sessions, size_t nsessions,
    uint64_t image_bytes)
{
	struct prov_secrets	*sec = NULL;
	struct sigaction	 ign, opipe;
	sigset_t		 block, omask;
	uint8_t			 id[KEYS_ID_LEN];
	char			**made = NULL;
	size_t			 nmade = 0, i, wlen;
	int			 rc = -1;

	if (wrap_path == NULL || user == NULL || pass == NULL ||
	    image_dir == NULL || (nsessions > 0 && sessions == NULL)) {
		warnx("provision_world: missing argument");
		return (-1);
	}
	if (image_bytes == 0)
		image_bytes = PROVISION_IMAGE_DEFAULT_BYTES;

	/*
	 * Validate every name before touching a disk (fail closed early),
	 * by the one rule the monitor opens images by.  Name the index, not
	 * the name: it is untrusted and could carry terminal escapes.
	 */
	for (i = 0; i < nsessions; i++)
		if (!session_name_valid(sessions[i])) {
			warnx("provision_world: session name %zu is invalid "
			    "(1-%d chars of [A-Za-z0-9_-])", i,
			    SESSION_NAME_MAX - 1);
			return (-1);
		}
	/* A world the stub cannot type is a world that cannot boot. */
	if (!stub_typeable(user, KEYS_WORLD_USER_MAX, 1)) {
		warnx("provision_world: username must be at most %d "
		    "printable ASCII chars", KEYS_WORLD_USER_MAX);
		return (-1);
	}
	if (!stub_typeable(pass, KEYS_WORLD_PASS_MAX, 0)) {
		warnx("provision_world: password must be 1-%d printable "
		    "ASCII chars", KEYS_WORLD_PASS_MAX);
		return (-1);
	}
	if (image_dir_ok(image_dir) != 0)
		return (-1);

	/*
	 * Hold off the interrupts until every return path below has cleaned
	 * up: a signal mid-run would strand a key-file, a mapping or a half
	 * world.  A pending one lands when the old mask comes back.  SIGPIPE
	 * is ignored so a tool that exits before reading its passphrase
	 * fails the step (EPIPE) instead of killing us before cleanup.
	 */
	(void)sigemptyset(&block);
	(void)sigaddset(&block, SIGINT);
	(void)sigaddset(&block, SIGTERM);
	(void)sigaddset(&block, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &block, &omask) != 0) {
		warn("sigprocmask");
		return (-1);
	}
	memset(&ign, 0, sizeof(ign));
	ign.sa_handler = SIG_IGN;
	(void)sigemptyset(&ign.sa_mask);
	if (sigaction(SIGPIPE, &ign, &opipe) != 0) {
		warn("sigaction SIGPIPE");
		(void)sigprocmask(SIG_SETMASK, &omask, NULL);
		return (-1);
	}
	explicit_bzero(id, sizeof(id));

	/*
	 * The secrets' own pages, pinned before a secret exists.  An unpinned
	 * master could page to swap on the target, so failing to pin is
	 * fatal: no master is generated.
	 */
	sec = mmap(NULL, sizeof(*sec), PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sec == MAP_FAILED) {
		warn("mmap provision secrets");
		sec = NULL;
		goto out;
	}
	if (mlock(sec, sizeof(*sec)) != 0) {
		warn("mlock provision secrets");
		(void)munmap(sec, sizeof(*sec));
		sec = NULL;
		goto out;
	}
#ifdef MADV_DONTDUMP
	(void)madvise(sec, sizeof(*sec), MADV_DONTDUMP);
#endif

	/*
	 * The one master: generate it, wrap it under (user, pass) into an
	 * in-memory keys.wrap, and serialize that.  Nothing hits disk yet, so
	 * a failure here leaves no partial state.
	 */
	if (keys_gen_master(sec->master) != 0) {
		warnx("keys_gen_master");
		goto out;
	}
	keys_init(&sec->kw);
	if (keys_random(id, sizeof(id)) != 0) {
		warnx("keys_random (container id)");
		goto out;
	}
	if (keys_set_id(&sec->kw, id, sizeof(id)) != 0) {
		warnx("keys_set_id");
		goto out;
	}
	if (keys_slot_add(&sec->kw, KEYS_SLOT_PASSWORD, sec->master, user,
	    pass, 0) < 0) {
		warnx("keys_slot_add");
		goto out;
	}
	if ((wlen = keys_serialize(&sec->kw, sec->wrapbuf,
	    sizeof(sec->wrapbuf))) == 0) {
		warnx("keys_serialize");
		goto out;
	}

	/*
	 * Each session's image, keyed from the SAME master via
	 * keys_data_key(master, name).  Record every created path first so a
	 * later failure can unlink them all.
	 */
	if (nsessions > 0) {
		if ((made = calloc(nsessions, sizeof(*made))) == NULL) {
			warn("calloc");
			goto out;
		}
		for (i = 0; i < nsessions; i++) {
			char	*img;

			if (asprintf(&img, "%s/%s", image_dir,
			    sessions[i]) < 0) {
				warn("asprintf");
				goto out;
			}
			if (alloc_image(img, image_bytes) != 0) {
				free(img);
				goto out;
			}
			made[nmade++] = img;	/* now cleanup owns it */
			if (keys_data_key(sec->master, sessions[i],
			    sec->vkey) != 0) {
				warnx("keys_data_key (session %zu)", i);
				goto out;
			}
			if (format_image(img, sec, (unsigned int)i) != 0)
				goto out;
			explicit_bzero(sec->vkey, sizeof(sec->vkey));
		}
		/* The image entries are durable before keys.wrap exists. */
		if (fsync_path(image_dir) != 0)
			goto out;
	}

	/*
	 * keys.wrap last: a valid world is the credential store plus every
	 * image present.  O_EXCL so a re-run never clobbers an existing one.
	 */
	if (write_new_file(wrap_path, sec->wrapbuf, wlen, 0600) != 0)
		goto out;
	if (fsync_parent(wrap_path) != 0) {
		(void)unlink(wrap_path);	/* ours: O_EXCL made it */
		goto out;
	}

	rc = 0;
out:
	/* Fail closed: leave nothing half-provisioned. */
	if (rc != 0)
		for (i = 0; i < nmade; i++)
			(void)unlink(made[i]);
	for (i = 0; i < nmade; i++)
		free(made[i]);
	free(made);
	if (sec != NULL) {
		explicit_bzero(sec, sizeof(*sec));
		(void)munlock(sec, sizeof(*sec));
		(void)munmap(sec, sizeof(*sec));
	}
	explicit_bzero(id, sizeof(id));
	(void)sigaction(SIGPIPE, &opipe, NULL);
	(void)sigprocmask(SIG_SETMASK, &omask, NULL);
	return (rc);
}
