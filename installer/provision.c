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
 * written to disk in the clear.  The master lives only in this process's
 * mlock'd memory and is explicit_bzero'd before return.
 *
 * The per-image on-disk recipe is the one the daemonless dom0 opens
 * ioctl-only (lib/libsession/dmcrypt.c): LUKS2, aes-xts-plain64, a 512-bit
 * (64-byte) volume key = keys_data_key, the data area at
 * DMCRYPT_LUKS2_OFFSET_SECTORS (32768 512-byte sectors = 16 MiB), and a
 * 4096-byte encryption sector (dmcrypt.c hardcodes sector_size:4096, so we
 * pin it here rather than trust a device-dependent cryptsetup default).
 * cryptsetup and mkfs.xfs are forked -- install-time tools, exactly as
 * plan.c forks them to format the root -- but the volume key is derived in
 * this process and handed to cryptsetup through a temp key-file that is
 * shredded and unlinked the instant it is consumed.
 *
 * Fail closed: a name is validated before any disk is touched, an existing
 * image or keys.wrap is never clobbered (O_EXCL), and any failure removes
 * every image and the keys.wrap this call created, so no half-provisioned
 * world is ever left behind.
 */

#include "installer/install.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The only PATH the root-run cryptsetup/mkfs.xfs steps resolve tools from. */
#define PROVISION_EXEC_PATH	"/usr/sbin:/usr/bin:/sbin:/bin"

/* The data area offset, in 512-byte sectors: DMCRYPT_LUKS2_OFFSET_SECTORS. */
#define PROVISION_LUKS_OFFSET	"32768"
/* The encryption sector size: dmcrypt.c hardcodes sector_size:4096. */
#define PROVISION_LUKS_SECTOR	"4096"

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
 * Fork/exec argv (no shell, so nothing to quote), stdin from /dev/null so a
 * tool can never block on a prompt, stdout/stderr inherited so the operator
 * sees progress.  Returns 0 only on a clean exit(0), -1 otherwise.
 */
static int
run(const char *desc, const char *const argv[])
{
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0) {
		warn("fork");
		return (-1);
	}
	if (pid == 0) {
		int	nul = open("/dev/null", O_RDONLY);

		if (nul >= 0) {
			(void)dup2(nul, STDIN_FILENO);
			(void)close(nul);
		}
		execvp(argv[0], (char *const *)argv);
		warn("exec %s", argv[0]);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			warn("waitpid %s", argv[0]);
			return (-1);
		}
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return (0);
	if (WIFEXITED(status))
		warnx("%s: %s exited %d", desc, argv[0], WEXITSTATUS(status));
	else if (WIFSIGNALED(status))
		warnx("%s: %s killed by signal %d", desc, argv[0],
		    WTERMSIG(status));
	return (-1);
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

	if ((fd = open(path, O_WRONLY)) >= 0) {
		uint8_t	z[64];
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
 * shreds and unlinks it with shred_tmpfile the instant it is consumed.  A
 * fixed /tmp is used rather than $TMPDIR so an inherited environment cannot
 * redirect key material to an attacker's path.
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

/* Write buf to a new file at path (O_EXCL: never clobber).  0, or -1. */
static int
write_new_file(const char *path, const uint8_t *buf, size_t len, mode_t mode)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode)) < 0) {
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
 * A session name is compositor-facing and becomes both a filename under the
 * image dir and a keys_data_key id, so it must be a safe, bounded basename:
 * non-empty, no longer than SESSION_NAME_MAX, only [A-Za-z0-9._-], and never
 * "." or ".." (no path traversal, no dotfile surprises).  1 if valid.
 */
static int
valid_session_name(const char *name)
{
	size_t	i, n;

	if (name == NULL)
		return (0);
	n = strlen(name);
	if (n == 0 || n > SESSION_NAME_MAX)
		return (0);
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return (0);
	for (i = 0; i < n; i++) {
		int	c = (unsigned char)name[i];

		if (!isalnum(c) && c != '_' && c != '-' && c != '.')
			return (0);
	}
	return (1);
}

/* Create a fresh sparse image file of `bytes` (O_EXCL, 0600).  0, or -1. */
static int
alloc_image(const char *path, uint64_t bytes)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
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
 * then lay an (empty) xfs inside it.  The 64-byte keys_data_key is the LUKS2
 * VOLUME KEY (the actual data-encrypting key the dom0 re-derives); a random
 * throwaway passphrase fills keyslot 0 only so cryptsetup can open the image
 * here to run mkfs -- the dom0 never uses that slot (it opens with the volume
 * key directly), and the passphrase is discarded, so its KDF strength is
 * irrelevant.  Both key-files are shredded before return.  The filesystem is
 * left EMPTY; population (a minimal rootfs) is a later, separate concern.
 */
static int
format_image(const char *img, const uint8_t vkey[KEYS_DATA_KEY_LEN],
    unsigned int idx)
{
	char	 mapname[64], mapperpath[96];
	char	*vkeyfile = NULL, *passfile = NULL;
	uint8_t	 pass_raw[32];
	char	 pass_hex[sizeof(pass_raw) * 2 + 1];
	int	 rc = -1, opened = 0;

	if (mlock(pass_hex, sizeof(pass_hex)) != 0)
		warn("mlock keyslot passphrase");

	(void)snprintf(mapname, sizeof(mapname), "swmimg-%ld-%u",
	    (long)getpid(), idx);
	(void)snprintf(mapperpath, sizeof(mapperpath), "/dev/mapper/%s",
	    mapname);

	if ((vkeyfile = write_secret_tmpfile(vkey, KEYS_DATA_KEY_LEN)) == NULL)
		goto out;

	if (keys_random(pass_raw, sizeof(pass_raw)) != 0) {
		warnx("keys_random (keyslot passphrase)");
		goto out;
	}
	hex_encode(pass_raw, sizeof(pass_raw), pass_hex);
	explicit_bzero(pass_raw, sizeof(pass_raw));
	if ((passfile = write_secret_tmpfile((const uint8_t *)pass_hex,
	    strlen(pass_hex))) == NULL)
		goto out;

	{
		const char *const av[] = {
		    "cryptsetup", "luksFormat", "--type", "luks2",
		    "--cipher", "aes-xts-plain64", "--key-size", "512",
		    "--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000",
		    "--sector-size", PROVISION_LUKS_SECTOR,
		    "--volume-key-file", vkeyfile,
		    "--offset", PROVISION_LUKS_OFFSET,
		    "--batch-mode", img, "--key-file", passfile, NULL };

		if (run("luksFormat session image", av) != 0)
			goto out;
	}
	{
		const char *const av[] = {
		    "cryptsetup", "open", "--type", "luks2",
		    "--key-file", passfile, img, mapname, NULL };

		if (run("open session image", av) != 0)
			goto out;
	}
	opened = 1;
	{
		const char *const av[] = {
		    "mkfs.xfs", "-q", "-f", mapperpath, NULL };

		if (run("mkfs.xfs on session image", av) != 0)
			goto out;
	}
	rc = 0;
out:
	if (opened) {
		const char *const av[] = {
		    "cryptsetup", "close", mapname, NULL };

		(void)run("close session image", av);	/* best effort */
	}
	explicit_bzero(pass_hex, sizeof(pass_hex));
	(void)munlock(pass_hex, sizeof(pass_hex));
	if (vkeyfile != NULL)
		shred_tmpfile(vkeyfile, KEYS_DATA_KEY_LEN);
	if (passfile != NULL)
		shred_tmpfile(passfile, sizeof(pass_hex) - 1);
	return (rc);
}

int
provision_world(const char *wrap_path, const char *user, const char *pass,
    const char *image_dir, const char *const *sessions, size_t nsessions,
    uint64_t image_bytes)
{
	struct keys_wrap	 kw;
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 id[KEYS_ID_LEN];
	uint8_t			 vkey[KEYS_DATA_KEY_LEN];
	uint8_t			 wrapbuf[KEYS_WRAP_WIRE_LEN];
	char			**made = NULL;
	size_t			 nmade = 0, i, wlen;
	int			 rc = -1, wrap_written = 0;

	memset(&kw, 0, sizeof(kw));
	memset(master, 0, sizeof(master));
	memset(vkey, 0, sizeof(vkey));
	/* The master and its derivatives never page to swap. */
	if (mlock(master, sizeof(master)) != 0 ||
	    mlock(vkey, sizeof(vkey)) != 0 ||
	    mlock(&kw, sizeof(kw)) != 0)
		warn("mlock world master");

	if (wrap_path == NULL || user == NULL || pass == NULL ||
	    image_dir == NULL || (nsessions > 0 && sessions == NULL)) {
		warnx("provision_world: missing argument");
		return (-1);
	}
	if (image_bytes == 0)
		image_bytes = PROVISION_IMAGE_DEFAULT_BYTES;

	/* Resolve the forked tools from a fixed PATH, not a hostile one. */
	if (setenv("PATH", PROVISION_EXEC_PATH, 1) != 0)
		warn("setenv PATH");

	/* Validate every name before touching a disk (fail closed early). */
	for (i = 0; i < nsessions; i++)
		if (!valid_session_name(sessions[i])) {
			warnx("provision_world: invalid session name '%s'",
			    sessions[i] != NULL ? sessions[i] : "(null)");
			return (-1);
		}

	/*
	 * The one master: generate it, wrap it under (user, pass) into an
	 * in-memory keys.wrap, and serialize that.  Nothing hits disk yet, so
	 * a failure here leaves no partial state.
	 */
	if (keys_gen_master(master) != 0) {
		warnx("keys_gen_master");
		goto out;
	}
	keys_init(&kw);
	if (keys_random(id, sizeof(id)) != 0) {
		warnx("keys_random (container id)");
		goto out;
	}
	if (keys_set_id(&kw, id, sizeof(id)) != 0) {
		warnx("keys_set_id");
		goto out;
	}
	if (keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, user, pass, 0) < 0) {
		warnx("keys_slot_add");
		goto out;
	}
	if ((wlen = keys_serialize(&kw, wrapbuf, sizeof(wrapbuf))) == 0) {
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
			if (keys_data_key(master, sessions[i], vkey) != 0) {
				warnx("keys_data_key(%s)", sessions[i]);
				goto out;
			}
			if (format_image(img, vkey, (unsigned int)i) != 0)
				goto out;
			explicit_bzero(vkey, sizeof(vkey));
		}
	}

	/*
	 * keys.wrap last: a valid world is the credential store plus every
	 * image present.  O_EXCL so a re-run never clobbers an existing one.
	 */
	if (write_new_file(wrap_path, wrapbuf, wlen, 0600) != 0)
		goto out;
	wrap_written = 1;

	rc = 0;
out:
	/* Fail closed: leave nothing half-provisioned. */
	if (rc != 0) {
		for (i = 0; i < nmade; i++)
			(void)unlink(made[i]);
		if (wrap_written)
			(void)unlink(wrap_path);
	}
	for (i = 0; i < nmade; i++)
		free(made[i]);
	free(made);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(vkey, sizeof(vkey));
	explicit_bzero(wrapbuf, sizeof(wrapbuf));
	explicit_bzero(id, sizeof(id));
	explicit_bzero(&kw, sizeof(kw));	/* wrapped master + salts */
	(void)munlock(master, sizeof(master));
	(void)munlock(vkey, sizeof(vkey));
	(void)munlock(&kw, sizeof(kw));
	return (rc);
}
