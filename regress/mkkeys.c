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
 * mkkeys: the test fixture's ESP.  It signs each boot payload with the TEST
 * release key and hands the worlds to the installer's provisioner
 * (installer/provision.c provision), so a fixture ESP is laid by exactly
 * the code the installer runs: keys.wrap, and per slot the sealed boot
 * image and world config, per world the sealed disk and home keys.  Then,
 * TEST ONLY, it reads back what a harness needs the way the stub does --
 * each world's master unwrapped from keys.wrap with its credential, the
 * disk and home keys opened from their blobs -- to print what it wrote,
 * dump the keys a harness asks for, and apply the negative controls.  So
 * every dump is also a round trip.
 *
 * TEST-ONLY: the legacy form takes the password on argv, so it is visible
 * in ps while this runs.  The -m form takes passwords from the
 * environment.  The installer never does either: it asks.
 *
 * usage: mkkeys <dir>/keys.wrap <username> <password> <payload>
 *        mkkeys -m <dir>/keys.wrap <dir> <users1> <payloads1> [...]
 *        mkkeys -r <dir> <payload>   <dir>/dom0.signed, the release key
 *        mkkeys -b <dir> <payload>   <dir>/swmstub.signed, the release key,
 *                                    no handoff: the stub, not an image it runs
 *        mkkeys -i <dir> <payload>   <dir>/installer.signed, the installer key
 *        mkkeys -t <dir> <username>  keys.wrap's TOTP mark against <dir>/totp
 *        mkkeys -c <dir>/keys.wrap   its TOTP mark cut off: slots alone, as
 *                                   one written before the mark
 *                                    as the stub checks it after the unlock
 *                                    (keys_totp_mark_check), SWM_WPASS1 the
 *                                    password: "totp: on", "off", "refused"
 *
 * SWM_IMAGE_VERSION and SWM_IMAGE_DATE are the signed header's version
 * and date: required for -r and -i; the keys.wrap forms take them too,
 * default 1 and 0.  Each is digits only, within its field, or mkkeys stops
 * (exit 2).
 *
 * <users> is one username, or "a,b" for an A/B world (one master, slot A
 * and slot B); <payloads> gives one payload per username the same way.
 * The password of username <n> (counted across all worlds, 1-based) is
 * SWM_WPASS<n>.  Each username's world config is read from SWM_CONFDIR:
 * <user>.conf, <user>.fstab, <user>.hostname (its one line, less the
 * newline).
 *
 * SWM_TOTP_SEAL names a file laid as the install's TOTP seal (prov_install
 * totp), keys.wrap's mark on.
 *
 * SWM_LAYOUT names the layout keys.wrap names, the stub reading the
 * credentials in it (keys_layout.h); unset, US.
 *
 * TEST-ONLY dumps, each 0600 and announced: SWM_DISK_OUT the disk key,
 * SWM_MASTER_OUT<n> username <n>'s world master (a harness formats images
 * with it), SWM_HOME_OUT<w> world <w>'s home key -- set, it gives world
 * <w> a home.  Negative controls, applied to the blobs after the install:
 * MKKEYS_BADSIG (the boot image resealed with a flipped signature bit),
 * MKKEYS_BADCT (a flipped boot-blob ciphertext byte), MKKEYS_BADCONFIG (the
 * config resealed with a byte past its fields), MKKEYS_BADPAIR (the config
 * resealed naming another boot image's header), MKKEYS_OTHERKEY (the boot
 * image, or -r's or -i's file, re-signed by a fresh key: a good signature
 * by a key no loader trusts), MKKEYS_INSTALLERKEY (the boot image re-signed
 * by the installer key: an installer kernel where a dom0 kernel belongs),
 * SWM_IMAGE_ARCH, SWM_IMAGE_HANDOFF (the header's architecture or handoff
 * forged, the image re-signed by its own key -- the boot image after the
 * install, its config resealed naming that header so the loader refuses
 * it for the header alone; -r's or -i's file as it is signed -- for the
 * loaders' refusals; each forged image is checked to verify and to say
 * what was forged).
 */

#include "installer/provision.h"

#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Read a whole file into a malloc'd buffer; caller frees. */
static uint8_t *
slurp(const char *path, size_t *len_out)
{
	FILE	*f;
	uint8_t	*buf;
	long	 sz;

	if ((f = fopen(path, "rb")) == NULL)
		err(1, "%s", path);
	if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
	    fseek(f, 0, SEEK_SET) != 0)
		err(1, "%s: seek", path);
	if ((buf = malloc(sz == 0 ? 1 : (size_t)sz)) == NULL)
		err(1, "malloc");
	if (fread(buf, 1, (size_t)sz, f) != (size_t)sz)
		err(1, "%s: read", path);
	(void)fclose(f);
	*len_out = (size_t)sz;
	return (buf);
}

/*
 * TEST release signing key: RFC 8032 test 1, seed(32) || public key(32).
 * Its public half is the test release key (lib/libkeys/release.mk
 * TEST_RELEASE_PK), which the stub and swmtool pin.  TEST ONLY -- the
 * secret is public; a real release holds its secret offline.
 */
static const uint8_t release_sk[KEYS_SIGN_SK_LEN] = {
	/* seed */
	0x9d,0x61,0xb1,0x9d,0xef,0xfd,0x5a,0x60,
	0xba,0x84,0x4a,0xf4,0x92,0xec,0x2c,0xc4,
	0x44,0x49,0xc5,0x69,0x7b,0x32,0x69,0x19,
	0x70,0x3b,0xac,0x03,0x1c,0xae,0x7f,0x60,
	/* public key */
	0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,
	0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,
	0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,
	0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a
};

/*
 * TEST installer signing key: RFC 8032 test 2, seed(32) || public key(32).
 * Its public half is the test installer key (TEST_INSTALLER_PK), which
 * swminstall pins -- one key per purpose.  TEST ONLY -- the secret is
 * public.
 */
static const uint8_t installer_sk[KEYS_SIGN_SK_LEN] = {
	/* seed */
	0x4c,0xcd,0x08,0x9b,0x28,0xff,0x96,0xda,
	0x9d,0xb6,0xc3,0x46,0xec,0x11,0x4e,0x0f,
	0x5b,0x8a,0x31,0x9f,0x35,0xab,0xa6,0x24,
	0xda,0x8c,0xf6,0xed,0x4f,0xb8,0xa6,0xfb,
	/* public key */
	0x3d,0x40,0x17,0xc3,0xe8,0x43,0x89,0x5a,
	0x92,0xb7,0x0a,0xa7,0x4d,0x1b,0x7e,0xbc,
	0x9c,0x98,0x2c,0xcf,0x2e,0xc4,0x96,0x8c,
	0xc0,0xcd,0x55,0xf1,0x2a,0xf4,0x66,0x0c
};

/* Does [sig || header || image] verify under pk? */
static int
verifies(const uint8_t *pk, const uint8_t *signed_img, size_t len)
{
	struct keys_image_hdr	h;

	return (keys_image_verify(pk, signed_img, len, &h) == 0);
}

/*
 * A number from the environment, or def when unset; set and not a whole
 * number up to max, the run stops.
 */
static unsigned long long
env_num(const char *name, unsigned long long def, unsigned long long max)
{
	const char		*v;
	char			*end;
	unsigned long long	 n;

	if ((v = getenv(name)) == NULL)
		return (def);
	/* Digits only: strtoull would take a sign and leading space. */
	if (*v < '0' || *v > '9')
		errx(2, "%s: not a number up to %llu", name, max);
	errno = 0;
	n = strtoull(v, &end, 10);
	if (*end != '\0' || errno != 0 || n > max)
		errx(2, "%s: not a number up to %llu", name, max);
	return (n);
}

/*
 * The version from the environment: a whole number, the header's u32 as
 * it is, or a.b.c as release/VERSION writes it, packed (keys.h); def when
 * unset.  Anything else stops the run.
 */
static uint32_t
env_version(const char *name, uint32_t def)
{
	const char	*v;
	uint32_t	 n;

	if ((v = getenv(name)) == NULL || strchr(v, '.') == NULL)
		return ((uint32_t)env_num(name, def, UINT32_MAX));
	if (keys_image_version(v, &n) != 0)
		errx(2, "%s: not a number up to %u, nor a.b.c", name,
		    UINT32_MAX);
	return (n);
}

/*
 * The header's say for a payload signed with handoff: the version and
 * date from SWM_IMAGE_VERSION and SWM_IMAGE_DATE (required when need,
 * else 1 and 0), this build's architecture, that handoff.
 */
static void
meta_of(struct keys_image_hdr *m, unsigned int handoff, int need)
{
	memset(m, 0, sizeof(*m));
	if (need && (getenv("SWM_IMAGE_VERSION") == NULL ||
	    getenv("SWM_IMAGE_DATE") == NULL))
		errx(2, "SWM_IMAGE_VERSION and SWM_IMAGE_DATE must be set");
	m->version = env_version("SWM_IMAGE_VERSION", 1);
	m->date = env_num("SWM_IMAGE_DATE", 0, UINT64_MAX);
	m->arch = KEYS_IMAGE_ARCH;
	m->handoff = (uint16_t)handoff;
}

/*
 * TEST ONLY: SWM_IMAGE_ARCH and SWM_IMAGE_HANDOFF forge the header's
 * architecture and handoff, for the loaders' refusals.  1 if either is
 * set (m then carries it), else 0.
 */
static int
forge_of(struct keys_image_hdr *m)
{
	int	forged = 0;

	if (getenv("SWM_IMAGE_ARCH") != NULL) {
		m->arch = (uint16_t)env_num("SWM_IMAGE_ARCH", 0, UINT16_MAX);
		forged = 1;
	}
	if (getenv("SWM_IMAGE_HANDOFF") != NULL) {
		m->handoff = (uint16_t)env_num("SWM_IMAGE_HANDOFF", 0,
		    UINT16_MAX);
		forged = 1;
	}
	return (forged);
}

/*
 * Negative control: a signed image re-signed in place by with, or with
 * NULL by a fresh key.  Its header says what it said -- or, given over,
 * over's architecture and handoff -- with the new key's number and a new
 * nonce.  The signer's public half goes to pk, for the control's own
 * check.  After the provisioner, which would refuse it.
 */
static void
resign(uint8_t *signed_img, size_t len, const uint8_t *with,
    uint8_t pk[KEYS_SIGN_PK_LEN], const struct keys_image_hdr *over)
{
	struct keys_image_hdr	h;
	uint8_t			sk[KEYS_SIGN_SK_LEN], *out;

	if (len < KEYS_IMAGE_PREFIX_LEN || keys_image_hdr_decode(signed_img +
	    KEYS_SIG_LEN, &h) != 0)
		errx(1, "resign: not a signed image");
	if (over != NULL) {
		h.arch = over->arch;
		h.handoff = over->handoff;
	}
	if ((out = malloc(len)) == NULL)
		err(1, "resign");
	if (with != NULL) {
		memcpy(sk, with, sizeof(sk));
		memcpy(pk, with + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN,
		    KEYS_SIGN_PK_LEN);
	} else if (keys_sign_keypair(pk, sk) != 0)
		errx(1, "resign: keypair");
	if (keys_image_sign(sk, &h, signed_img + KEYS_IMAGE_PREFIX_LEN,
	    len - KEYS_IMAGE_PREFIX_LEN, out, len) != len)
		errx(1, "resign: sign");
	explicit_bzero(sk, sizeof(sk));
	memcpy(signed_img, out, len);
	free(out);
}

/*
 * A forged control's own check: it verifies under pk (so a loader's
 * refusal is the forged field's, not the signature's) and its header
 * says m's version, date, architecture and handoff.  Otherwise stop.
 */
static void
check_forged(const char *what, const uint8_t *pk, const uint8_t *signed_img,
    size_t len, const struct keys_image_hdr *m)
{
	struct keys_image_hdr	h;

	if (keys_image_verify(pk, signed_img, len, &h) != 0)
		errx(1, "%s: the forged image does not verify", what);
	if (h.version != m->version || h.date != m->date ||
	    h.arch != m->arch || h.handoff != m->handoff)
		errx(1, "%s: the header does not say what was signed", what);
}

/* The payload at path, signed by sk as m says: [sig || header || image]. */
static uint8_t *
sign_payload(const char *path, size_t *len, const uint8_t *sk,
    const struct keys_image_hdr *m)
{
	uint8_t	*pt, *sig;
	size_t	 ptlen, siglen;

	pt = slurp(path, &ptlen);
	if ((sig = malloc(ptlen + KEYS_IMAGE_PREFIX_LEN)) == NULL)
		err(1, "malloc");
	if ((siglen = keys_image_sign(sk, m, pt, ptlen, sig,
	    ptlen + KEYS_IMAGE_PREFIX_LEN)) == 0)
		errx(1, "keys_image_sign");
	free(pt);
	*len = siglen;
	return (sig);
}

/* What mkkeys owns for one slot; the provisioner's views point into it. */
struct owned {
	uint8_t	*img;		/* the signed payload */
	char	*pass;		/* a copy from SWM_WPASS<n>: mkkeys' own */
	char	*given;		/* provision's copy, which it wipes */
	uint8_t	*cfg[3];	/* dom0.conf, fstab, hostname */
};

/* The world config of user, from SWM_CONFDIR, into o, viewed by c. */
static void
read_config(const char *user, struct keys_config *c, struct owned *o)
{
	static const char *const	 ext[3] = {
		"conf", "fstab", "hostname"
	};
	const char			*cdir = getenv("SWM_CONFDIR");
	size_t				 fl[3];
	char				 path[4096];
	int				 i, len;

	if (cdir == NULL || cdir[0] == '\0')
		errx(2, "SWM_CONFDIR must name the world configs (the stub "
		    "halts without one)");
	for (i = 0; i < 3; i++) {
		len = snprintf(path, sizeof(path), "%s/%s.%s", cdir, user,
		    ext[i]);
		if (len < 0 || (size_t)len >= sizeof(path))
			errx(1, "config path too long");
		o->cfg[i] = slurp(path, &fl[i]);
	}
	if (fl[2] > 0 && o->cfg[2][fl[2] - 1] == '\n')
		fl[2]--;
	for (i = 0; i < KEYS_CONFIG_NFILES; i++) {
		c->f[i] = o->cfg[i];
		c->len[i] = fl[i];
	}
}

/*
 * A TEST-ONLY dump, announced: a regular file, never through a link, 0600
 * whatever it was before.  A/B slots dump one master to one path, so an
 * existing file is rewritten.
 */
static void
dump(const char *path, const uint8_t *buf, size_t len, const char *what)
{
	struct stat	sb;
	int		fd;

	/* O_NONBLOCK: a FIFO at the path fails the S_ISREG check, not hangs. */
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK,
	    0600);
	if (fd < 0 || fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    fchmod(fd, 0600) != 0 || write(fd, buf, len) != (ssize_t)len)
		err(1, "mkkeys: dump %s to %s", what, path);
	(void)close(fd);
	warnx("WROTE RAW %s to %s (TEST ONLY)", what, path);
}

/* <dir>/<name> into path. */
static void
blob_path(const char *dir, const char *name, char *path, size_t cap)
{
	int	len = snprintf(path, cap, "%s/%s", dir, name);

	if (len < 0 || (size_t)len >= cap)
		errx(1, "blob path too long");
}

static off_t
file_size(const char *path)
{
	struct stat	sb;

	if (stat(path, &sb) != 0)
		err(1, "%s", path);
	return (sb.st_size);
}

/*
 * The blob of kind (for user) under master, opened the stub's way; the
 * plaintext is copied to a malloc'd *pt.  *path is its file.  Exits if it
 * does not open: the install is broken.
 */
static void
open_blob(const char *dir, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, char *path, size_t pathcap, uint8_t **pt, size_t *len)
{
	char	 name[KEYS_BLOB_NAME_LEN + 1];
	uint8_t	*blob, *in;
	size_t	 blen;

	if (keys_blob_name(master, kind, user, name) != 0)
		errx(1, "keys_blob_name");
	blob_path(dir, name, path, pathcap);
	blob = slurp(path, &blen);
	if (keys_blob_open(master, name, blob, blen, &in, len) != 0)
		errx(1, "%s: does not open", path);
	if ((*pt = malloc(*len == 0 ? 1 : *len)) == NULL)
		err(1, "malloc");
	memcpy(*pt, in, *len);
	explicit_bzero(blob, blen);
	free(blob);
}

/* Reseal len bytes of pt as the blob of kind (for user): a control. */
static void
reseal(const char *dir, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, const uint8_t *pt, size_t len)
{
	char	 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	uint8_t	*env;
	size_t	 cap = len + KEYS_BLOB_OVERHEAD, n;
	int	 fd;

	if (keys_blob_name(master, kind, user, name) != 0)
		errx(1, "keys_blob_name");
	blob_path(dir, name, path, sizeof(path));
	if ((env = malloc(cap)) == NULL)
		err(1, "malloc");
	if ((n = keys_blob_seal(master, name, pt, len, env, cap)) == 0)
		errx(1, "keys_blob_seal");
	if ((fd = open(path, O_WRONLY | O_TRUNC | O_NOFOLLOW)) < 0 ||
	    write(fd, env, n) != (ssize_t)n || close(fd) != 0)
		err(1, "%s", path);
	free(env);
}

/*
 * MKKEYS_FIRMWARE: the machine's firmware, handed to provision, which
 * seals it and names it in every config: one file, lib/firmware/
 * swm-test.fw, "swm-fw-ok\n", which the stub test's payload looks for.
 * "bad" (fw_bad) and "stale" (fw_stale) start from it and go past
 * provision after it: provision seals only firmware that checks.
 */
static uint8_t	fw_pt[128];
static size_t	fw_len;

/* The firmware master of fw_pt's blob: the one the configs name. */
static void
fw_master(const uint8_t *disk, uint8_t fwm[KEYS_MASTER_LEN])
{
	uint8_t	dg[KEYS_CONFIG_FW_LEN];

	keys_firmware_digest(fw_pt, fw_len, dg);
	keys_firmware_master(disk, dg, fwm);
}

static size_t
fw_plain(void)
{
	static const uint8_t	data[] = "swm-fw-ok\n";
	size_t			len = 0, last = 0;

	if (keys_firmware_rec(fw_pt, sizeof(fw_pt), &len, &last,
	    "lib/firmware/swm-test.fw", data, sizeof(data) - 1) != 0)
		errx(1, "firmware plaintext");
	return (len);
}

/* Seal len bytes of pt as the blob fw_pt's digest names. */
static void
fw_seal(const char *dir, const uint8_t *disk, const uint8_t *pt, size_t len)
{
	char	name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	uint8_t	fwm[KEYS_MASTER_LEN], env[sizeof(fw_pt) + KEYS_BLOB_OVERHEAD];
	size_t	n;
	int	fd;

	fw_master(disk, fwm);
	if (keys_blob_name(fwm, KEYS_BLOB_FIRMWARE, NULL, name) != 0 ||
	    (n = keys_blob_seal(fwm, name, pt, len, env, sizeof(env))) == 0)
		errx(1, "firmware blob");
	explicit_bzero(fwm, sizeof(fwm));
	blob_path(dir, name, path, sizeof(path));
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
	    0600)) < 0 || write(fd, env, n) != (ssize_t)n || close(fd) != 0)
		err(1, "%s", path);
}

/*
 * "stale": another plaintext sealed over the blob provision wrote, under
 * the configs' name, so the blob the configs name does not hold their
 * digest.
 */
static void
fw_stale(const char *dir, const uint8_t *disk)
{
	static const uint8_t	data[] = "swm-fw-no\n";
	uint8_t			pt[sizeof(fw_pt)];
	size_t			len = 0, last = 0;

	if (keys_firmware_rec(pt, sizeof(pt), &len, &last,
	    "lib/firmware/swm-test.fw", data, sizeof(data) - 1) != 0)
		errx(1, "firmware plaintext");
	fw_seal(dir, disk, pt, len);
}

/*
 * "bad": one record whose name the stub's check refuses (lib/firmware/..),
 * hand-made past keys_firmware_rec, sealed beside the blob provision
 * wrote under its own digest; then each of pw's configs (under master)
 * is resealed naming that digest, so the blob opens, is the digest's,
 * and only the check refuses it.
 */
static void
fw_bad(const char *dir, const uint8_t *disk,
    const uint8_t master[KEYS_MASTER_LEN], const struct prov_world *pw)
{
	static const uint8_t	bad[] = { 'S', 'W', 'M', 'F', 'W', '0', '0',
	    '1', 15, 0, 'l', 'i', 'b', '/', 'f', 'i', 'r', 'm', 'w', 'a', 'r',
	    'e', '/', '.', '.', 1, 0, 0, 0, 'x' };
	struct keys_config	c;
	char			path[4096];
	uint8_t			*pt;
	size_t			i, len;

	memcpy(fw_pt, bad, sizeof(bad));
	fw_len = sizeof(bad);
	fw_seal(dir, disk, fw_pt, fw_len);
	for (i = 0; i < pw->nslot; i++) {
		open_blob(dir, master, KEYS_BLOB_CONFIG, pw->slot[i].user,
		    path, sizeof(path), &pt, &len);
		/* The firmware digest is the config's last field. */
		if (keys_config_parse(pt, len, &c) != 0 ||
		    c.len[KEYS_CONFIG_FW] != KEYS_CONFIG_FW_LEN)
			errx(1, "%s: names no firmware", path);
		keys_firmware_digest(fw_pt, fw_len,
		    pt + len - KEYS_CONFIG_FW_LEN);
		reseal(dir, master, KEYS_BLOB_CONFIG, pw->slot[i].user, pt,
		    len);
		free(pt);
	}
}

/*
 * A control's own check, after its reseal: the boot blob still opens (the
 * reseal is sound, so a loader's refusal is the signature's), no longer
 * verifies under the release key, and, given its signer's public key,
 * verifies under that.  Otherwise the control proves nothing: stop.
 */
static void
check_control(const char *dir, const uint8_t master[KEYS_MASTER_LEN],
    const char *user, const uint8_t *signer_pk)
{
	char	 path[4096];
	uint8_t	*pt;
	size_t	 len;

	open_blob(dir, master, KEYS_BLOB_BOOT, user, path, sizeof(path), &pt,
	    &len);
	if (verifies(release_sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN, pt, len))
		errx(1, "%s: the control still verifies under the release key",
		    path);
	if (signer_pk != NULL && !verifies(signer_pk, pt, len))
		errx(1, "%s: the control does not verify under its signer",
		    path);
	free(pt);
}

/* A world's master, unwrapped from keys.wrap with a slot's credential. */
static void
unwrap_master(const char *dir, const char *user, const char *pass,
    uint8_t master[KEYS_MASTER_LEN])
{
	struct keys_wrap	 kw;
	char			 path[4096];
	uint8_t			*buf;
	size_t			 len;

	blob_path(dir, PROVISION_WRAP_NAME, path, sizeof(path));
	buf = slurp(path, &len);
	if (keys_deserialize(&kw, buf, len) != 0 ||
	    keys_unwrap(&kw, user, pass, master) < 0)
		errx(1, "%s: does not unwrap for '%s'", path, user);
	explicit_bzero(&kw, sizeof(kw));
	free(buf);
}

/*
 * After the install: name what the provisioner wrote, as the tests read
 * it, and apply the negative controls to the slot's blobs.  master is its
 * world's, read back.
 */
static void
report_slot(const char *dir, const uint8_t master[KEYS_MASTER_LEN],
    const struct prov_slot *s, const char *world, size_t slot)
{
	struct keys_image_hdr	 f;
	char			 path[4096];
	uint8_t			*pt, pk[KEYS_SIGN_PK_LEN];
	uint8_t			 fdg[KEYS_IMAGE_SHA_LEN];
	size_t			 len;
	int			 fd, forged = 0;

	open_blob(dir, master, KEYS_BLOB_BOOT, s->user, path, sizeof(path),
	    &pt, &len);
	printf("mkkeys: boot blob -> %s (%lld bytes; %zu image + sig and "
	    "header, sealed)\n", path, (long long)file_size(path),
	    len - KEYS_IMAGE_PREFIX_LEN);
	printf("mkkeys: '%s' -> world '%s' slot %c\n", s->user, world,
	    (int)('A' + slot));
	/* Negative control: it opens, the Ed25519 check fails. */
	if (getenv("MKKEYS_BADSIG") != NULL) {
		pt[0] ^= 0x01;
		reseal(dir, master, KEYS_BLOB_BOOT, s->user, pt, len);
		check_control(dir, master, s->user, NULL);
		printf("mkkeys: MKKEYS_BADSIG -- corrupting the release "
		    "signature\n");
	}
	if (getenv("MKKEYS_OTHERKEY") != NULL) {
		resign(pt, len, NULL, pk, NULL);
		reseal(dir, master, KEYS_BLOB_BOOT, s->user, pt, len);
		check_control(dir, master, s->user, pk);
		printf("mkkeys: MKKEYS_OTHERKEY -- signed by a key not built "
		    "in\n");
	}
	if (getenv("MKKEYS_INSTALLERKEY") != NULL) {
		resign(pt, len, installer_sk, pk, NULL);
		reseal(dir, master, KEYS_BLOB_BOOT, s->user, pt, len);
		check_control(dir, master, s->user, pk);
		printf("mkkeys: MKKEYS_INSTALLERKEY -- signed by the installer "
		    "key\n");
	}
	/*
	 * Negative control: the header forged (SWM_IMAGE_ARCH,
	 * SWM_IMAGE_HANDOFF), re-signed by the release key after the
	 * provisioner, which refuses it: the signature is good, and (below)
	 * its config is resealed naming the forged header, so the stub's
	 * refusal is the field's, not the signature's or the pair's.
	 */
	if (keys_image_hdr_decode(pt + KEYS_SIG_LEN, &f) == 0 &&
	    forge_of(&f)) {
		resign(pt, len, release_sk, pk, &f);
		reseal(dir, master, KEYS_BLOB_BOOT, s->user, pt, len);
		check_forged(path, pk, pt, len, &f);
		if (keys_image_hdr_digest(pt, len, fdg) != 0)
			errx(1, "%s: no header digest", path);
		forged = 1;
		printf("mkkeys: SWM_IMAGE_ARCH/HANDOFF -- the header forged, "
		    "arch %u handoff %u\n", f.arch, f.handoff);
	}
	free(pt);
	/* Negative control: the boot blob fails the AEAD at open. */
	if (getenv("MKKEYS_BADCT") != NULL) {
		uint8_t	b;

		if ((fd = open(path, O_RDWR)) < 0 ||
		    pread(fd, &b, 1, KEYS_BLOB_HDR_LEN) != 1)
			err(1, "%s", path);
		b ^= 0x01;
		if (pwrite(fd, &b, 1, KEYS_BLOB_HDR_LEN) != 1 || close(fd) != 0)
			err(1, "%s", path);
		printf("mkkeys: MKKEYS_BADCT -- corrupting a ciphertext "
		    "byte\n");
	}

	open_blob(dir, master, KEYS_BLOB_CONFIG, s->user, path, sizeof(path),
	    &pt, &len);
	{
		struct keys_config	c;
		uint8_t			dg[KEYS_IMAGE_SHA_LEN];
		size_t			i;

		/*
		 * It opens under this slot's master, parses, and names this
		 * slot's boot image: the digest of its header.
		 */
		if (keys_config_parse(pt, len, &c) != 0)
			errx(1, "%s: does not parse", path);
		if (keys_image_hdr_digest(s->image, s->imagelen, dg) != 0 ||
		    memcmp(c.f[KEYS_CONFIG_BOOT], dg, sizeof(dg)) != 0)
			errx(1, "%s: does not name its boot image", path);
		/* What the stub measures: test_stub.sh's PCR 8. */
		printf("mkkeys: '%s' boot header digest ", s->user);
		for (i = 0; i < sizeof(dg); i++)
			printf("%02x", dg[i]);
		printf("\n");
	}
	/* The forged header's pair: the boot field is the config's last. */
	if (forged) {
		memcpy(pt + len - sizeof(fdg), fdg, sizeof(fdg));
		reseal(dir, master, KEYS_BLOB_CONFIG, s->user, pt, len);
	}
	/*
	 * Negative control: the config resealed naming another boot image --
	 * a byte of its boot digest flipped: it opens and parses, and the
	 * stub must refuse the pair.
	 */
	if (getenv("MKKEYS_BADPAIR") != NULL) {
		pt[len - 1] ^= 0x01;
		reseal(dir, master, KEYS_BLOB_CONFIG, s->user, pt, len);
		pt[len - 1] ^= 0x01;
		printf("mkkeys: MKKEYS_BADPAIR -- the config names another "
		    "boot image\n");
	}
	/*
	 * Negative control: the config resealed with one byte past its
	 * fields -- it opens (valid AEAD) but does not parse.
	 */
	if (getenv("MKKEYS_BADCONFIG") != NULL) {
		uint8_t	*bad;

		if ((bad = malloc(len + 1)) == NULL)
			err(1, "malloc");
		memcpy(bad, pt, len);
		bad[len] = 0;
		reseal(dir, master, KEYS_BLOB_CONFIG, s->user, bad, len + 1);
		free(bad);
		printf("mkkeys: MKKEYS_BADCONFIG -- a byte past the fields\n");
	}
	free(pt);
	printf("mkkeys: config blob for '%s' -> %s (%lld bytes, sealed)\n",
	    s->user, path, (long long)file_size(path));
}

/*
 * Take a password from the environment (SWM_WPASS<n>, 1-based), so it is
 * never on argv; copy it out and unset it so it does not linger.
 */
static char *
world_pass(int n)
{
	char	 var[32];
	char	*v, *copy;

	(void)snprintf(var, sizeof(var), "SWM_WPASS%d", n);
	if ((v = getenv(var)) == NULL || v[0] == '\0')
		errx(2, "%s must be set (the password of username %d)", var,
		    n);
	if ((copy = strdup(v)) == NULL)
		err(1, "strdup");
	explicit_bzero(v, strlen(v));	/* scrub the env copy */
	(void)unsetenv(var);
	return (copy);
}

/* -t: the stub's check of the TOTP mark, its answer printed. */
static void
totp_mark_said(const char *dir, const char *user)
{
	static const char *const said[] = { "refused", "off", "on" };
	struct keys_wrap	 kw;
	char			 path[4096], *pass;
	uint8_t			 master[KEYS_MASTER_LEN], dg[KEYS_HASH_LEN];
	uint8_t			*disk, *buf, *seal = NULL;
	size_t			 len;

	pass = world_pass(1);
	unwrap_master(dir, user, pass, master);
	open_blob(dir, master, KEYS_BLOB_DISK, NULL, path, sizeof(path),
	    &disk, &len);
	if (len != KEYS_DISK_KEY_LEN)
		errx(1, "%s: not a disk key", path);
	blob_path(dir, KEYS_TOTP_ESP_FILE, path, sizeof(path));
	if (access(path, F_OK) == 0) {
		buf = slurp(path, &len);
		keys_hash(dg, buf, len);
		free(buf);
		seal = dg;
	}
	blob_path(dir, PROVISION_WRAP_NAME, path, sizeof(path));
	buf = slurp(path, &len);
	if (keys_deserialize(&kw, buf, len) != 0)
		errx(1, "%s: does not parse", path);
	printf("totp: %s\n", said[keys_totp_mark_check(&kw, disk, seal) + 1]);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(disk, KEYS_DISK_KEY_LEN);
	explicit_bzero(pass, strlen(pass));
	free(disk);
	free(buf);
	free(pass);
}

/* The directory of path, which must be <dir>/keys.wrap. */
static void
esp_of(const char *path, char *dir, size_t cap)
{
	const char	*slash = strrchr(path, '/');

	if (strcmp(slash == NULL ? path : slash + 1,
	    PROVISION_WRAP_NAME) != 0)
		errx(2, "%s: the provisioner writes %s", path,
		    PROVISION_WRAP_NAME);
	if (slash == NULL)
		(void)snprintf(dir, cap, ".");
	else if ((size_t)(slash - path) >= cap)
		errx(1, "path too long");
	else {
		memcpy(dir, path, (size_t)(slash - path));
		dir[slash - path] = '\0';
	}
}

/*
 * One slot: its user, password, signed payload and config.  provision
 * wipes the password it is given once keys.wrap is built, so it gets a copy
 * of its own; mkkeys keeps pass for the read-back.
 */
static void
fill_slot(struct prov_slot *s, struct owned *o, const char *user,
    const char *payload, char *pass)
{
	struct keys_image_hdr	m;

	s->user = user;
	o->pass = pass;
	if ((o->given = strdup(pass)) == NULL)
		err(1, "strdup");
	s->pass = o->given;
	/* Never forged here: the provisioner would refuse it (report_slot). */
	meta_of(&m, KEYS_HANDOFF_VERSION, 0);
	o->img = sign_payload(payload, &s->imagelen, release_sk, &m);
	s->image = o->img;
	read_config(user, &s->config, o);
}

/*
 * TEST ONLY: a signed image in a release directory, <dir>/<name> ([sig ||
 * header || payload]), new (O_EXCL), signed with sk: dom0.signed with the
 * TEST release key (the RELEASE_KEY=test stub and swmtool pin it),
 * installer.signed with the TEST installer key (swminstall pins it).  A
 * header forged here (forge_of) is checked to verify under sk and say what
 * was forged.  A real release is signed offline.
 */
static void
release(const char *dir, const char *payload, const char *name,
    const uint8_t *sk, unsigned int handoff)
{
	struct keys_image_hdr	 m;
	uint8_t			*sig, pk[KEYS_SIGN_PK_LEN];
	size_t			 len;
	char			 path[4096];
	int			 fd;

	meta_of(&m, handoff, 1);
	(void)forge_of(&m);
	sig = sign_payload(payload, &len, sk, &m);
	check_forged(name, sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN, sig, len,
	    &m);
	if (getenv("MKKEYS_OTHERKEY") != NULL) {
		resign(sig, len, NULL, pk, NULL);
		/* The control's own check: a good signature, not sk's. */
		if (verifies(sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN, sig,
		    len))
			errx(1, "%s: the control still verifies under its key",
			    name);
		if (!verifies(pk, sig, len))
			errx(1, "%s: the control does not verify under its "
			    "signer", name);
		warnx("MKKEYS_OTHERKEY -- %s signed by a key not built in",
		    name);
	}
	blob_path(dir, name, path, sizeof(path));
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
	    0644)) < 0 || write(fd, sig, len) != (ssize_t)len || close(fd) != 0)
		err(1, "%s", path);
	free(sig);
	warnx("TEST release in %s: %s", dir, name);
}


int
main(int argc, char *argv[])
{
	struct prov_world	 worlds[PROV_WORLDS_MAX];
	struct owned		 own[PROV_WORLDS_MAX][PROV_SLOTS_MAX];
	struct prov_install	 in;
	char			*names[PROV_WORLDS_MAX];
	uint8_t			 master[KEYS_MASTER_LEN], *key;
	char			 dir[4096], path[4096], var[32];
	char			*ps, *u, *p, *pass;
	const char		*out;
	size_t			 nworld = 0, w, i, len;
	int			 n = 0, a;

	memset(worlds, 0, sizeof(worlds));
	memset(own, 0, sizeof(own));
	memset(names, 0, sizeof(names));
	if (argc == 4 && strcmp(argv[1], "-r") == 0) {
		release(argv[2], argv[3], "dom0.signed", release_sk,
		    KEYS_HANDOFF_VERSION);
		return (0);
	}
	if (argc == 4 && strcmp(argv[1], "-b") == 0) {
		release(argv[2], argv[3], "swmstub.signed", release_sk,
		    KEYS_IMAGE_NO_HANDOFF);
		return (0);
	}
	if (argc == 4 && strcmp(argv[1], "-t") == 0) {
		totp_mark_said(argv[2], argv[3]);
		return (0);
	}
	if (argc == 3 && strcmp(argv[1], "-c") == 0) {
		struct stat	sb;

		if (stat(argv[2], &sb) != 0 ||
		    (sb.st_size != (off_t)KEYS_WRAP_MARKED_LEN &&
		    sb.st_size != (off_t)KEYS_WRAP_WIRE_LEN) ||
		    truncate(argv[2], (off_t)KEYS_WRAP_BASE_LEN) != 0)
			errx(1, "%s: not a keys.wrap to cut", argv[2]);
		return (0);
	}
	if (argc == 4 && strcmp(argv[1], "-i") == 0) {
		release(argv[2], argv[3], "installer.signed", installer_sk,
		    KEYS_IMAGE_NO_HANDOFF);
		return (0);
	}
	if (argc >= 6 && strcmp(argv[1], "-m") == 0 && argc % 2 == 0) {
		esp_of(argv[2], dir, sizeof(dir));
		if (strcmp(dir, argv[3]) != 0)
			errx(2, "keys.wrap goes in the blob dir %s", argv[3]);
		for (a = 4; a + 1 < argc; a += 2) {
			struct prov_world	*pw;

			if (nworld == PROV_WORLDS_MAX)
				errx(2, "at most %d worlds", PROV_WORLDS_MAX);
			pw = &worlds[nworld];
			/* The slots' usernames point into names[nworld]. */
			if ((names[nworld] = strdup(argv[a])) == NULL ||
			    (ps = strdup(argv[a + 1])) == NULL)
				err(1, "strdup");
			u = names[nworld];
			p = ps;
			while (u != NULL || p != NULL) {
				const char	*user, *payload;

				if (u == NULL || p == NULL)
					errx(2, "world '%s': one payload per "
					    "username", argv[a]);
				if (pw->nslot == PROV_SLOTS_MAX)
					errx(2, "world '%s': at most %d "
					    "usernames (A/B)", argv[a],
					    PROV_SLOTS_MAX);
				user = strsep(&u, ",");
				payload = strsep(&p, ",");
				if (user[0] == '\0')
					errx(2, "world '%s': an empty "
					    "username", argv[a]);
				fill_slot(&pw->slot[pw->nslot],
				    &own[nworld][pw->nslot], user, payload,
				    world_pass(++n));
				pw->nslot++;
			}
			free(ps);
			(void)snprintf(var, sizeof(var), "SWM_HOME_OUT%zu",
			    nworld + 1);
			out = getenv(var);
			pw->home = out != NULL && out[0] != '\0';
			nworld++;
		}
	} else if (argc == 5 && strcmp(argv[1], "-m") != 0) {
		esp_of(argv[1], dir, sizeof(dir));
		worlds[0].nslot = 1;
		if ((pass = strdup(argv[3])) == NULL)
			err(1, "strdup");
		fill_slot(&worlds[0].slot[0], &own[0][0], argv[2], argv[4],
		    pass);
		nworld = 1;
	} else
		errx(2, "usage: %s <dir>/keys.wrap <username> <password> "
		    "<payload>\n   or: %s -m <dir>/keys.wrap <dir> <users> "
		    "<payloads> ...\n   or: %s -r|-i <dir> <payload>", argv[0],
		    argv[0], argv[0]);

	/* The one provisioner, trusting the test release key. */
	memset(&in, 0, sizeof(in));
	in.release_pk = release_sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN;
	in.esp = dir;
	if (provision_now(&in.stamp) != 0)
		errx(1, "no install time");
	/* SWM_LAYOUT: the layout keys.wrap names (none: US). */
	in.kbd = getenv("SWM_LAYOUT");
	in.worlds = worlds;
	in.nworld = nworld;
	if ((out = getenv("MKKEYS_FIRMWARE")) != NULL) {
		in.fw = fw_pt;
		in.fw_len = fw_len = fw_plain();
	}
	/* The install's TOTP seal, as appliance_totp hands it on. */
	if ((out = getenv("SWM_TOTP_SEAL")) != NULL)
		in.totp = slurp(out, &in.totp_len);
	if (provision(&in) != 0)
		errx(1, "provision failed");

	/*
	 * TEST ONLY from here, read back the stub's way: each world's master
	 * from keys.wrap with a slot's credential, the disk and home keys
	 * from their blobs.  Then report, controls, dumps.
	 */
	n = 0;
	for (w = 0; w < nworld; w++) {
		unwrap_master(dir, worlds[w].slot[0].user, own[w][0].pass,
		    master);
		for (i = 0; i < worlds[w].nslot; i++) {
			uint8_t	slot[KEYS_MASTER_LEN];

			/* Each slot unwraps with its own credential, to A's. */
			unwrap_master(dir, worlds[w].slot[i].user,
			    own[w][i].pass, slot);
			if (memcmp(slot, master, sizeof(slot)) != 0)
				errx(1, "'%s' unwraps to another master",
				    worlds[w].slot[i].user);
			explicit_bzero(slot, sizeof(slot));
			report_slot(dir, master, &worlds[w].slot[i],
			    worlds[w].slot[0].user, i);
			(void)snprintf(var, sizeof(var), "SWM_MASTER_OUT%d",
			    ++n);
			if ((out = getenv(var)) != NULL && out[0] != '\0')
				dump(out, master, sizeof(master), "MASTER");
		}
		open_blob(dir, master, KEYS_BLOB_DISK, NULL, path,
		    sizeof(path), &key, &len);
		printf("mkkeys: disk blob -> %s (%lld bytes, sealed)\n", path,
		    (long long)file_size(path));
		if (w == 0 && (out = getenv("SWM_DISK_OUT")) != NULL &&
		    out[0] != '\0')
			dump(out, key, len, "DISK KEY");
		if (w == 0 && getenv("MKKEYS_FIRMWARE") != NULL &&
		    len == KEYS_DISK_KEY_LEN) {
			uint8_t	fwm[KEYS_MASTER_LEN];
			char	fwn[KEYS_BLOB_NAME_LEN + 1];

			if (strcmp(getenv("MKKEYS_FIRMWARE"), "stale") == 0)
				fw_stale(dir, key);
			else if (strcmp(getenv("MKKEYS_FIRMWARE"), "bad") == 0)
				fw_bad(dir, key, master, &worlds[w]);
			fw_master(key, fwm);
			if (keys_blob_name(fwm, KEYS_BLOB_FIRMWARE, NULL,
			    fwn) != 0)
				errx(1, "firmware blob name");
			explicit_bzero(fwm, sizeof(fwm));
			blob_path(dir, fwn, path, sizeof(path));
			printf("mkkeys: firmware blob -> %s (%lld bytes, "
			    "sealed)\n", path, (long long)file_size(path));
		}
		explicit_bzero(key, len);
		free(key);
		if (worlds[w].home) {
			open_blob(dir, master, KEYS_BLOB_HOME, NULL, path,
			    sizeof(path), &key, &len);
			printf("mkkeys: home blob -> %s (%lld bytes, sealed)\n",
			    path, (long long)file_size(path));
			(void)snprintf(var, sizeof(var), "SWM_HOME_OUT%zu",
			    w + 1);
			dump(getenv(var), key, len, "HOME KEY");
			explicit_bzero(key, len);
			free(key);
		}
		explicit_bzero(master, sizeof(master));
	}
	if (argc == 5)
		explicit_bzero(argv[3], strlen(argv[3]));

	for (w = 0; w < nworld; w++) {
		for (i = 0; i < worlds[w].nslot; i++) {
			struct owned	*o = &own[w][i];

			free(o->img);
			free(o->cfg[0]);
			free(o->cfg[1]);
			free(o->cfg[2]);
			if (o->pass != NULL) {
				explicit_bzero(o->pass, strlen(o->pass));
				free(o->pass);
			}
			if (o->given != NULL) {
				explicit_bzero(o->given, strlen(o->given));
				free(o->given);
			}
		}
		free(names[w]);
	}
	return (0);
}
