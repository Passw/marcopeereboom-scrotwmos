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
 * swmtool preboot: the keys of byol's boot stub (bin/swmstub/byolstub.c).
 *
 *	swmtool preboot make <esp> <user> <luks-device> <layout>
 *	swmtool preboot passwd [--esp <dir>] [--luks <dev>] <user>
 *
 * The disk's passphrase on stdin, its first line.  A new master; the
 * disk key, the root image's volume key, read from the root's mapping
 * over the store <luks-device> holds (root_map_of; swmtool store make
 * made it: doc/design-byol-timetravel.md, decision 6), added to the
 * LUKS device as a keyslot (by
 * cryptsetup, the key in a locked memfd, never in a file); then on the
 * ESP, in <esp>/KEYS_BYOL_DIR: keys.wrap, two slots of the master, (user,
 * passphrase) and (rescue, passphrase), and the disk key sealed under
 * the master (KEYS_BLOB_DISK); keys.wrap names <layout>, which the stub
 * reads the passphrase in.  The keyslot first: a failed one leaves the
 * ESP as it was.  The passphrase's own keyslot stays: dracut asks
 * for it when the stub's key does not open the root.
 *
 * passwd changes byol's one password, on the box, as root: the login's
 * (chpasswd: the screen lock and the login take it), the root's LUKS
 * passphrase (dracut's question) and both slots of keys.wrap (the boot's;
 * the master is the same, nothing is encrypted again).  It asks the
 * password now and the new one twice (or reads three lines).  The ESP is
 * /boot/efi, the LUKS device the one /etc/kernel/cmdline's rd.luks.uuid
 * names.  The login first, then the disk, keys.wrap last: until keys.wrap
 * changes the password now still opens it, so a run stopped anywhere is
 * finished by running it again with the same answers -- the login set
 * again, the disk that already takes the new password left as it is.
 * With the TPM and the password (D) the slots are D's, rewrapped with
 * the KEK on the root, and the disk has no password keyslot: the login,
 * then keys.wrap.
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "install.h"
#include "provision.h"
#include "lib/libcompat/timingsafe.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/dmcrypt.h"	/* dmcrypt_key_read */

static const struct usage_line	preboot_use[] = {
	{ "make", "make <esp> <user> <luks-device> <layout>" },
	{ "passwd", "passwd [--esp <dir>] [--luks <dev>] <user>" },
	{ "tpm", "tpm on | off | password [off] | phrase | seal | pending | "
	    "ready [--esp <dir>] [--root <dir>] [--luks <dev>]" },
};

/* sub's usage line, or every sub's (usage_of). */
static void
preboot_usage(const char *sub)
{
	usage_of("preboot", sub, preboot_use, sizeof(preboot_use) /
	    sizeof(preboot_use[0]));
}

/*
 * The passphrase: stdin's first line, without its newline, one the boot
 * reads in the layout kbd (NULL: US).
 */
static int
read_pass(char pass[KEYS_WORLD_PASS_MAX + 2], const char *kbd)
{
	const char	*why;
	size_t		 n;

	if (fgets(pass, KEYS_WORLD_PASS_MAX + 2, stdin) == NULL) {
		warnx("preboot: no passphrase on stdin");
		return (-1);
	}
	n = strcspn(pass, "\n");
	if (pass[n] != '\n' && !feof(stdin)) {
		warnx("preboot: passphrase is longer than %d bytes",
		    KEYS_WORLD_PASS_MAX);
		return (-1);
	}
	pass[n] = '\0';
	if ((why = provision_pass_bad(pass, kbd)) != NULL) {
		/* The stub types it: keys.wrap must open. */
		warnx("preboot: passphrase: %s", why);
		return (-1);
	}
	return (0);
}

/*
 * The root's mapping over the store dev holds (swmtool store make): the
 * name of dev's one dm holder, the store's mapping, and
 * SESSION_STORE_ROOT_SUFFIX, into out.  0, or -1 said.
 */
static int
root_map_of(const char *dev, char *out, size_t cap)
{
	struct dirent	*de;
	struct stat	 st;
	char		 p[PATH_MAX], name[DMCRYPT_NAME_MAX];
	DIR		*d;
	int		 fd, n = 0;
	ssize_t		 r = -1;

	if (stat(dev, &st) != 0 || !S_ISBLK(st.st_mode) ||
	    (size_t)snprintf(p, sizeof(p), "/sys/dev/block/%u:%u/holders",
	    major(st.st_rdev), minor(st.st_rdev)) >= sizeof(p) ||
	    (d = opendir(p)) == NULL) {
		warn("preboot: %s's holder", dev);
		return (-1);
	}
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, "dm-", 3) == 0 && n++ == 0 &&
		    (size_t)snprintf(p, sizeof(p), "/sys/block/%s/dm/name",
		    de->d_name) < sizeof(p) && (fd = open(p, O_RDONLY |
		    O_CLOEXEC)) >= 0) {
			r = read(fd, name, sizeof(name) - 1);
			(void)close(fd);
		}
	(void)closedir(d);
	if (n != 1 || r <= 0) {
		warnx("preboot: %s: not one store mapping over it", dev);
		return (-1);
	}
	name[r] = '\0';
	name[strcspn(name, "\n")] = '\0';
	if ((size_t)snprintf(out, cap, "%s" SESSION_STORE_ROOT_SUFFIX, name) >=
	    cap)
		return (-1);
	return (0);
}

int
preboot_byol_dir(const char *esp, int mk)
{
	char	path[PATH_MAX];
	int	fd;

	errno = ENAMETOOLONG;	/* a truncated path's, else the call's */
	if ((size_t)snprintf(path, sizeof(path), "%s/EFI", esp) >=
	    sizeof(path) || (mk && mkdir(path, 0700) != 0 &&
	    errno != EEXIST) ||
	    (size_t)snprintf(path, sizeof(path), "%s/" KEYS_BYOL_DIR, esp) >=
	    sizeof(path) || (mk && mkdir(path, 0700) != 0 && errno != EEXIST) ||
	    (fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) == -1) {
		if (errno == ENOENT)
			warnx("preboot: %s: no byol ESP; byol only", esp);
		else
			warn("preboot: %s", path);
		return (-1);
	}
	return (fd);
}

static int
preboot_make(const char *esp, const char *user, const char *dev,
    const char *layout)
{
	struct prov_sig	 sig;
	struct keys_wrap kw;
	struct secret	 dk = { -1, NULL, 0, "" }, pk = { -1, NULL, 0, "" };
	char		 pass[KEYS_WORLD_PASS_MAX + 2];
	char		 name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t		 master[KEYS_MASTER_LEN], disk[KEYS_DISK_KEY_LEN];
	char		 rootmap[DMCRYPT_NAME_MAX];
	uint8_t		 id[KEYS_ID_LEN];
	uint8_t		 wrap[KEYS_WRAP_WIRE_LEN];
	uint8_t		 blob[KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD];
	size_t		 wlen, blen;
	int		 dirfd = -1, rc = -1, added;

	if (strcmp(user, KEYS_RESCUE_USER) == 0 ||
	    !keys_pass_typeable(user, 1, KEYS_WORLD_USER_MAX)) {
		warnx("preboot: %s: not login name prompt can take",
		    user);
		return (-1);
	}
	if (answer_console(layout) == NULL) {
		warnx("preboot: %s: not a layout the boot reads", layout);
		return (-1);
	}
	if (provision_hold(&sig) != 0)
		return (-1);
	keys_init(&kw);
	if (strcmp(layout, "us") != 0)	/* US is none: the wire as before */
		(void)strlcpy(kw.layout, layout, sizeof(kw.layout));
	if (mlock(pass, sizeof(pass)) != 0 || mlock(master,
	    sizeof(master)) != 0 || mlock(disk, sizeof(disk)) != 0)
		warn("preboot: mlock");	/* on: the box may lack the limit */
	if (read_pass(pass, layout) != 0)
		goto out;
	if (keys_gen_master(master) != 0 ||
	    keys_random(id, sizeof(id)) != 0) {
		warnx("preboot: no randomness");
		goto out;
	}
	/* The disk key the root's image is under, made by store make. */
	if (root_map_of(dev, rootmap, sizeof(rootmap)) != 0 ||
	    dmcrypt_key_read(rootmap, disk, sizeof(disk)) != 0) {
		warnx("preboot: %s: its root's key not read", dev);
		goto out;
	}
	if (keys_set_id(&kw, id, sizeof(id)) != 0) {
		warnx("preboot: keys.wrap");
		goto out;
	}
	/* The TOTP mark every keys.wrap has, off: dom0's alone (keys.h). */
	keys_totp_mark(&kw, disk, 0, NULL);
	if (keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, user, pass,
	    0) < 0 ||
	    keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, KEYS_RESCUE_USER,
	    pass, 0) < 0 ||
	    (wlen = keys_serialize(&kw, wrap, sizeof(wrap))) == 0) {
		warnx("preboot: keys.wrap");
		goto out;
	}
	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) != 0 ||
	    (blen = keys_blob_seal(master, name, disk, sizeof(disk), blob,
	    sizeof(blob))) == 0) {
		warnx("preboot: disk key's blob");
		goto out;
	}

	/*
	 * The disk key as its keyslot, INSTALL_DISK_KEYSLOT, the
	 * passphrase opening it.  A random 64-byte key needs no slow KDF:
	 * pbkdf2 at its floor, so the boot opens the root at once.  First: a
	 * failed one leaves the ESP as it was.
	 */
	if (secret_open(&dk, disk, sizeof(disk)) != 0 ||
	    secret_open(&pk, (const uint8_t *)pass, strlen(pass)) != 0)
		goto out;
	added = preboot_slot_put(dev, INSTALL_DISK_KEYSLOT, &pk, &dk, 0);
	secret_close(&dk);
	secret_close(&pk);
	if (added != 0)
		goto out;

	if ((dirfd = preboot_byol_dir(esp, 1)) == -1 ||
	    provision_replace_at(dirfd, name, blob, blen, NULL) != 0 ||
	    provision_replace_at(dirfd, PROVISION_WRAP_NAME, wrap, wlen,
	    NULL) != 0)
		goto out;
	printf("preboot: keys.wrap (%s, %s) and disk key in %s/"
	    KEYS_BYOL_DIR "; disk key is keyslot of %s\n", user,
	    KEYS_RESCUE_USER, esp, dev);
	rc = 0;
out:
	secret_close(&dk);
	secret_close(&pk);
	if (dirfd != -1)
		close(dirfd);
	explicit_bzero(pass, sizeof(pass));
	explicit_bzero(master, sizeof(master));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(&kw, sizeof(kw));
	provision_release(&sig);
	return (rc);
}

int
preboot_luks_dev(char *dev, size_t cap)
{
	char	 u[64];
	FILE	*f;
	int	 rc;

	if ((f = fopen("/etc/kernel/cmdline", "r")) == NULL) {
		warn("preboot: /etc/kernel/cmdline");
		return (-1);
	}
	rc = plan_luks_uuid(f, u, sizeof(u));
	fclose(f);
	if (rc != 0) {
		warnx("preboot: /etc/kernel/cmdline names no rd.luks.uuid; "
		    "give --luks");
		return (-1);
	}
	if ((size_t)snprintf(dev, cap, "/dev/disk/by-uuid/%s", u) >= cap)
		return (-1);
	return (0);
}

void
secret_free(char *p)
{
	if (p != NULL) {
		explicit_bzero(p, strlen(p));
		free(p);
	}
}

/*
 * The login's password: chpasswd, "user:new" on its stdin (never argv),
 * hashed as the installer's (SHA512crypt at INSTALL_HASH_ROUNDS: it is
 * the disk's password too); under root, the root's own chpasswd in it
 * (chroot, as the install runs it): the stick has none.
 */
int
preboot_login_passwd(const char *root, const char *user, const char *nw)
{
	const char *const box[] = { "chpasswd", "-c", "SHA512", "-s",
	    INSTALL_HASH_ROUNDS_S, NULL };
	const char *const in[] = { "chroot", root, "chpasswd", "-c",
	    "SHA512", "-s", INSTALL_HASH_ROUNDS_S, NULL };
	const char *const *av = root[0] != '\0' ? in : box;
	char		*line;
	size_t		 n;
	int		 rc;

	/* Zeroed: mlock reads its memory, and it holds no secret yet. */
	n = strlen(user) + strlen(nw) + 3;
	if ((line = calloc(1, n)) == NULL) {
		warn("preboot passwd");
		return (-1);
	}
	if (mlock(line, n) != 0)
		warn("preboot passwd: mlock");	/* on, as make */
	(void)snprintf(line, n, "%s:%s\n", user, nw);
	rc = run_tool("chpasswd", av, line);
	explicit_bzero(line, n);
	free(line);
	return (rc);
}

int
preboot_disk_takes(const char *dev, const char *slot, const struct secret *k)
{
	const char *const test[] = { "cryptsetup", "open",
	    "--test-passphrase", "--key-file", k->path, dev,
	    slot != NULL ? "--key-slot" : NULL, slot, NULL };

	return (run_tool_exit(test, NULL) == 0);
}

int
preboot_keyslots(const char *dev, int kind[PREBOOT_KEYSLOTS])
{
	const char *const dump[] = { "cryptsetup", "luksDump", dev, NULL };
	char	 out[64], line[256], *end;
	FILE	*f = NULL;
	long	 n;
	int	 fd, in = 0, at = -1, rc = -1;

	memset(kind, 0, PREBOOT_KEYSLOTS * sizeof(kind[0]));
	/* Its stdout into a memfd, read back from the start. */
	if ((fd = memfd_create("swmdump", MFD_CLOEXEC)) == -1) {
		warn("memfd_create");
		return (-1);
	}
	(void)snprintf(out, sizeof(out), "/proc/%ld/fd/%d", (long)getpid(),
	    fd);
	/* Not LUKS, or not read: luksDump fails, said. */
	if (run_tool_out("luksDump", dump, NULL, out) != 0)
		goto out;
	if ((f = fdopen(fd, "r")) == NULL) {
		warn("luksDump");
		goto out;
	}
	fd = -1;
	rewind(f);
	/* "Keyslots:", then "  <n>: luks2" and its tab-led lines. */
	while (fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (strcmp(line, "Keyslots:") == 0) {
			in = 1;
			continue;
		}
		if (!in)
			continue;
		if (line[0] == '\t') {
			if (at >= 0 && strncmp(line, "\tPBKDF:", 7) == 0 &&
			    strstr(line, "argon2") != NULL)
				kind[at] = 2;
			continue;
		}
		if (strncmp(line, "  ", 2) != 0)
			break;
		n = strtol(line + 2, &end, 10);
		if (end == line + 2 || strcmp(end, ": luks2") != 0 || n < 0 ||
		    n >= PREBOOT_KEYSLOTS)
			break;
		at = (int)n;
		kind[at] = 1;
	}
	rc = 0;
out:
	if (f != NULL)
		(void)fclose(f);
	if (fd != -1)
		(void)close(fd);
	return (rc);
}

int
preboot_slot_put(const char *dev, const char *slot, const struct secret *by,
    const struct secret *key, int password)
{
	const char *const kill[] = { "cryptsetup", "luksKillSlot",
	    "--batch-mode", "--key-file", by->path, dev, slot, NULL };
	const char *const pw[] = { "cryptsetup", "luksAddKey",
	    "--batch-mode", "--key-slot", slot, "--pbkdf", "argon2id",
	    "--iter-time", INSTALL_ROOT_ITER_MS, "--key-file", by->path, dev,
	    key->path, NULL };
	const char *const rnd[] = { "cryptsetup", "luksAddKey",
	    "--batch-mode", "--key-slot", slot, "--pbkdf", "pbkdf2",
	    "--pbkdf-force-iterations", PROVISION_SLOT_ITERS, "--key-file",
	    by->path, dev, key->path, NULL };
	int	kind[PREBOOT_KEYSLOTS];

	if (preboot_disk_takes(dev, slot, key))
		return (0);
	if (preboot_disk_takes(dev, slot, by)) {
		warnx("%s: keyslot %s holds adding key; nothing changed",
		    dev, slot);
		return (-1);
	}
	if (preboot_keyslots(dev, kind) != 0)
		return (-1);
	if (kind[atoi(slot)] != 0 && run_tool("other key out of keyslot",
	    kill, NULL) != 0)
		return (-1);
	return (run_tool(password ? "password keyslot" : "key keyslot",
	    password ? pw : rnd, NULL));
}

int
preboot_disk_key(int dirfd, const uint8_t *master, struct secret *k)
{
	char	 name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t	*b, *pt;
	size_t	 len, ptlen;
	int	 rc = -1;

	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) != 0 ||
	    (b = provision_read(dirfd, name, "disk key", 1,
	    KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD, &len)) == NULL)
		return (-1);
	if (keys_blob_open(master, name, b, len, &pt, &ptlen) == 0 &&
	    ptlen == KEYS_DISK_KEY_LEN)
		rc = secret_open(k, pt, ptlen);
	explicit_bzero(b, len);
	free(b);
	return (rc);
}

int
preboot_root_key(int dirfd, const char *secret, struct secret *k)
{
	struct keys_wrap	 kw;
	uint8_t			 master[KEYS_MASTER_LEN];
	char			 words[KEYS_PHRASE_MAX];
	int			 bad, rc = -1;

	explicit_bzero(words, sizeof(words));
	if (provision_wrap_read(dirfd, "root key", &kw) != 0)
		return (-1);
	/* The password's rescue slot, else the phrase's (D's, recover's). */
	if (keys_unwrap(&kw, KEYS_RESCUE_USER, secret, master) >= 0 ||
	    (keys_phrase_canon(secret, words, &bad) == 0 &&
	    keys_unwrap(&kw, KEYS_RECOVERY_USER, words, master) >= 0))
		rc = preboot_disk_key(dirfd, master, k);
	else
		warnx("root key: the password or phrase opens no slot");
	explicit_bzero(master, sizeof(master));
	explicit_bzero(words, sizeof(words));
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

int
preboot_root_key_stdin(const char *esp, struct secret *k)
{
	_Static_assert(KEYS_PHRASE_MAX <= KEYS_WORLD_PASS_MAX,
	    "the phrase fits");
	/* A password, or the phrase, which is shorter. */
	char	line[KEYS_WORLD_PASS_MAX + 2];
	int	dfd, rc = -1;

	explicit_bzero(line, sizeof(line));
	/* No stdio buffer keeps the secret (read_pass's rule). */
	(void)setvbuf(stdin, NULL, _IONBF, 0);
	if (mlock(line, sizeof(line)) != 0)
		warn("root key: mlock");	/* on: the box may lack it */
	if (fgets(line, sizeof(line), stdin) == NULL)
		warnx("root key: no password or phrase on stdin");
	else if (strchr(line, '\n') == NULL && !feof(stdin))
		warnx("root key: the password too long");
	else if ((dfd = preboot_byol_dir(esp, 0)) != -1) {
		line[strcspn(line, "\n")] = '\0';
		rc = preboot_root_key(dfd, line, k);
		(void)close(dfd);
	}
	explicit_bzero(line, sizeof(line));
	return (rc);
}

/* Slot i rewrapped under (user, pass): D's with tpm, else a password's. */
static int
rewrap(struct keys_wrap *kw, int i, const uint8_t *master, const uint8_t *tpm,
    const char *user, const char *pass)
{
	if (tpm != NULL)
		return (keys_rewrap_tpm_password(kw, (unsigned int)i, master,
		    tpm, user, pass, kw->slot[i].rounds));
	return (keys_rewrap(kw, (unsigned int)i, master, user, pass,
	    kw->slot[i].rounds));
}

int
preboot_login(const struct keys_wrap *kw, const uint8_t *tpm,
    const char *user, const char *pass, uint8_t *master, int idx[2])
{
	uint8_t	mr[KEYS_MASTER_LEN];
	int	rc = -1;

	if (tpm != NULL) {
		idx[0] = keys_unwrap_tpm_password(kw, tpm, user, pass,
		    master);
		idx[1] = keys_unwrap_tpm_password(kw, tpm, KEYS_RESCUE_USER,
		    pass, mr);
	} else {
		idx[0] = keys_unwrap(kw, user, pass, master);
		idx[1] = keys_unwrap(kw, KEYS_RESCUE_USER, pass, mr);
	}
	if (idx[0] >= 0 && idx[1] >= 0 && idx[0] != idx[1] &&
	    timingsafe_bcmp(master, mr, sizeof(mr)) == 0)
		rc = 0;
	else
		explicit_bzero(master, KEYS_MASTER_LEN);
	explicit_bzero(mr, sizeof(mr));
	return (rc);
}

static int
preboot_passwd(const char *esp, const char *luks, const char *user)
{
	struct prov_sig	 sig;
	struct keys_wrap kw;
	struct secret	 ok = { -1, NULL, 0, "" }, nk = { -1, NULL, 0, "" };
	struct secret	 dk = { -1, NULL, 0, "" };
	char		 dev[PATH_MAX];
	char		*old = NULL, *n1 = NULL, *n2 = NULL;
	const char	*why;
	uint8_t		 mu[KEYS_MASTER_LEN];
	uint8_t		 kek[KEYS_KEK_LEN], *tpm = NULL;
	uint8_t		 wrap[KEYS_WRAP_WIRE_LEN];
	size_t		 wlen;
	const char *const change[] = { "cryptsetup", "luksChangeKey",
	    "--batch-mode", "--pbkdf", "argon2id", "--iter-time",
	    INSTALL_ROOT_ITER_MS, "--key-file", ok.path, dev, nk.path, NULL };
	int		 idx[2], dirfd = -1, held = 0, on = 0, bydk = 0;
	int		 rc = -1;

	if (geteuid() != 0) {
		warnx("preboot passwd: as root (it writes login's "
		    "password, the ESP and the disk's keyslot)");
		return (-1);
	}
	keys_init(&kw);
	if (mlock(mu, sizeof(mu)) != 0)
		warn("preboot passwd: mlock");	/* on, as make */
	/* byol's ESP first: off a byol box, "byol only" before the rest. */
	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot passwd", &kw) != 0)
		goto out;
	if (luks != NULL) {
		if ((size_t)snprintf(dev, sizeof(dev), "%s", luks) >=
		    sizeof(dev))
			goto out;
	} else if (preboot_luks_dev(dev, sizeof(dev)) != 0)
		goto out;

	if (preboot_tpm_mode(dirfd) == PREBOOT_TPM_D) {
		if (preboot_tpm_kek(kek) != 0)
			goto out;
		tpm = kek;
	}
	if ((old = ask_secret("Current password? (will not echo)")) == NULL)
		goto out;
	if (preboot_login(&kw, tpm, user, old, mu, idx) != 0) {
		warnx("preboot passwd: that is not %s's password on this box",
		    user);
		goto out;
	}
	if ((n1 = ask_secret("New password? (will not echo)")) == NULL ||
	    (n2 = ask_secret("New password? (again)")) == NULL)
		goto out;
	if (strcmp(n1, n2) != 0) {
		warnx("preboot passwd: two differ; nothing changed");
		goto out;
	}
	if ((why = provision_pass_bad(n1, kw.layout)) != NULL) {
		warnx("preboot passwd: %s; nothing changed", why);
		goto out;
	}
	if (rewrap(&kw, idx[0], mu, tpm, user, n1) != 0 ||
	    rewrap(&kw, idx[1], mu, tpm, KEYS_RESCUE_USER, n1) != 0 ||
	    (wlen = keys_serialize(&kw, wrap, sizeof(wrap))) == 0) {
		warnx("preboot passwd: keys.wrap");
		goto out;
	}
	if (provision_hold(&sig) != 0)
		goto out;
	held = 1;
	/*
	 * The disk must open with the password now, or with the new one (an
	 * earlier run changed it and stopped): else nothing is changed, as
	 * a run again could not finish it.  Then the login's, the disk's
	 * and keys.wrap: when one fails, the boot still takes the password
	 * now, so running it again with the same answers finishes it.
	 */
	if (secret_open(&ok, (const uint8_t *)old, strlen(old)) != 0 ||
	    secret_open(&nk, (const uint8_t *)n1, strlen(n1)) != 0)
		goto out;
	if (tpm == NULL && !(on = preboot_disk_takes(dev, NULL, &ok)) &&
	    !preboot_disk_takes(dev, NULL, &nk) &&
	    !(bydk = preboot_disk_key(dirfd, mu, &dk) == 0 &&
	    preboot_disk_takes(dev, NULL, &dk))) {
		warnx("preboot passwd: %s opens with neither password now "
		    "nor new one; nothing changed", dev);
		goto out;
	}
	if (preboot_login_passwd("", user, n1) != 0) {
		warnx("preboot passwd: %s's login password did not change; "
		    "nothing changed", user);
		goto out;
	}
	if (tpm != NULL)
		;	/* D: the root has no password keyslot */
	else if (bydk) {
		/* A header back from its stripped copy: the password's slot. */
		if (preboot_slot_put(dev, INSTALL_ROOT_KEYSLOT, &dk, &nk,
		    1) != 0) {
			warnx("preboot passwd: login takes new password, "
			    "disk key alone: run swmtool preboot passwd "
			    "again, with same new password");
			goto out;
		}
		printf("preboot passwd: disk takes new password again "
		    "(header from copy with disk key alone)\n");
	} else if (!on)
		printf("preboot passwd: disk takes new password "
		    "already\n");
	else if (run_tool("luksChangeKey", change, NULL) != 0) {
		warnx("preboot passwd: login takes new password, "
		    "disk and boot old: run swmtool preboot passwd "
		    "again, with same new password");
		goto out;
	}
	if (provision_replace_at(dirfd, PROVISION_WRAP_NAME, wrap, wlen,
	    NULL) != 0) {
		warnx("preboot passwd: login and disk take new "
		    "password, boot old: run swmtool preboot passwd "
		    "again, with same new password");
		goto out;
	}
	printf("preboot passwd: login, %sboot (%s, %s) take new "
	    "password\n", tpm == NULL ? "disk and " : "", user,
	    KEYS_RESCUE_USER);
	rc = 0;
out:
	secret_close(&ok);
	secret_close(&nk);
	secret_close(&dk);
	if (dirfd != -1)
		close(dirfd);
	secret_free(old);
	secret_free(n1);
	secret_free(n2);
	explicit_bzero(mu, sizeof(mu));
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&kw, sizeof(kw));
	if (held)
		provision_release(&sig);
	return (rc);
}

int
cmd_preboot(int argc, char **argv)
{
	const char	*esp = PREBOOT_ESP, *luks = NULL;
	int		 i;

	/* No stdio buffer keeps the passphrase on stdin (read_pass). */
	(void)setvbuf(stdin, NULL, _IONBF, 0);
	if (argc == 6 && strcmp(argv[1], "make") == 0)
		return (preboot_make(argv[2], argv[3], argv[4], argv[5]) == 0 ?
		    0 : 1);
	if (argc >= 3 && strcmp(argv[1], "tpm") == 0) {
		const char	*root = NULL, *what = argv[2];
		int		 a = 3;

		if (argc > 3 && strcmp(argv[3], "off") == 0 &&
		    strcmp(what, "password") == 0) {
			what = "password off";
			a = 4;
		}
		for (i = a; i + 1 < argc; i += 2) {
			if (strcmp(argv[i], "--esp") == 0)
				esp = argv[i + 1];
			else if (strcmp(argv[i], "--root") == 0)
				root = argv[i + 1];
			else if (strcmp(argv[i], "--luks") == 0)
				luks = argv[i + 1];
			else
				break;
		}
		if (i == argc && (i = preboot_tpm(what, esp, root, luks)) !=
		    -2)
			return (i == 0 ? 0 : 1);
	}
	if (argc >= 3 && strcmp(argv[1], "passwd") == 0) {
		for (i = 2; i + 1 < argc; i += 2) {
			if (strcmp(argv[i], "--esp") == 0)
				esp = argv[i + 1];
			else if (strcmp(argv[i], "--luks") == 0)
				luks = argv[i + 1];
			else
				break;
		}
		if (i == argc - 1)
			return (preboot_passwd(esp, luks, argv[i]) == 0 ?
			    0 : 1);
	}
	preboot_usage(argc >= 2 ? argv[1] : NULL);
	return (2);
}
