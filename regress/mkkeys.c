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
 *        mkkeys -r <dir> <payload> [<name>]
 *
 * <users> is one username, or "a,b" for an A/B world (D2: one master,
 * slot A and slot B); <payloads> gives one payload per username the same
 * way.  The password of username <n> (counted across all worlds, 1-based)
 * is SWM_WPASS<n>.  Each username's world config is read from SWM_CONFDIR:
 * <user>.conf, <user>.fstab, <user>.hostname (its one line, less the
 * newline).
 *
 * TEST-ONLY dumps, each 0600 and announced: SWM_DISK_OUT the disk key,
 * SWM_MASTER_OUT<n> username <n>'s world master (a harness formats images
 * with it), SWM_HOME_OUT<w> world <w>'s home key -- set, it gives world
 * <w> a home.  Negative controls, applied to the blobs after the install:
 * MKKEYS_BADSIG (the boot image resealed with a flipped signature bit),
 * MKKEYS_BADCT (a flipped boot-blob ciphertext byte), MKKEYS_BADCONFIG (the
 * config resealed with a byte past its fields), MKKEYS_OTHERKEY (the boot
 * image, or -r's file, re-signed by a fresh key: a good signature by a key
 * no loader trusts).
 */

#include "installer/provision.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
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
 * Its public half matches swmstub's test SWMSTUB_RELEASE_PK, so the stub
 * verifies what this signs.  TEST ONLY -- the secret is public; a real
 * release holds its secret offline.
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
 * Negative control: [sig || image] re-signed in place with a fresh key --
 * a good signature, by a key no loader trusts.  After the provisioner,
 * which refuses it.
 */
static void
other_key(uint8_t *signed_img, size_t len)
{
	uint8_t	pk[KEYS_SIGN_PK_LEN], sk[KEYS_SIGN_SK_LEN], *out;

	if (len < KEYS_SIG_LEN || (out = malloc(len)) == NULL)
		errx(1, "other_key");
	if (keys_sign_keypair(pk, sk) != 0 ||
	    keys_image_sign(sk, signed_img + KEYS_SIG_LEN, len - KEYS_SIG_LEN,
	    out, len) != len)
		errx(1, "other_key: sign");
	explicit_bzero(sk, sizeof(sk));
	memcpy(signed_img, out, KEYS_SIG_LEN);
	free(out);
}

/* The payload at path, release-signed: [sig || image].  Caller frees. */
static uint8_t *
sign_payload(const char *path, size_t *len)
{
	uint8_t	*pt, *sig;
	size_t	 ptlen, siglen;

	pt = slurp(path, &ptlen);
	if ((sig = malloc(ptlen + KEYS_SIG_LEN)) == NULL)
		err(1, "malloc");
	if ((siglen = keys_image_sign(release_sk, pt, ptlen, sig,
	    ptlen + KEYS_SIG_LEN)) == 0)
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
	static const char *const	 ext[3] = { "conf", "fstab", "hostname" };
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
	for (i = 0; i < KEYS_CONFIG_NFIELDS; i++) {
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
	char		 path[4096];
	uint8_t		*pt;
	size_t		 len;
	int		 fd;

	open_blob(dir, master, KEYS_BLOB_BOOT, s->user, path, sizeof(path),
	    &pt, &len);
	printf("mkkeys: boot blob -> %s (%lld bytes; %zu image + sig, "
	    "sealed)\n", path, (long long)file_size(path), len - KEYS_SIG_LEN);
	printf("mkkeys: '%s' -> world '%s' slot %c\n", s->user, world,
	    (int)('A' + slot));
	/* Negative control: it opens, the Ed25519 check fails. */
	if (getenv("MKKEYS_BADSIG") != NULL) {
		pt[0] ^= 0x01;
		reseal(dir, master, KEYS_BLOB_BOOT, s->user, pt, len);
		printf("mkkeys: MKKEYS_BADSIG -- corrupting the release "
		    "signature\n");
	}
	if (getenv("MKKEYS_OTHERKEY") != NULL) {
		other_key(pt, len);
		reseal(dir, master, KEYS_BLOB_BOOT, s->user, pt, len);
		printf("mkkeys: MKKEYS_OTHERKEY -- signed by a key not built "
		    "in\n");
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

		/* It opens under this slot's master, and parses. */
		if (keys_config_parse(pt, len, &c) != 0)
			errx(1, "%s: does not parse", path);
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
	s->user = user;
	o->pass = pass;
	if ((o->given = strdup(pass)) == NULL)
		err(1, "strdup");
	s->pass = o->given;
	o->img = sign_payload(payload, &s->imagelen);
	s->image = o->img;
	read_config(user, &s->config, o);
}

/*
 * TEST ONLY: a signed image in a release directory, <dir>/<name> ([sig ||
 * payload]; dom0.signed, or installer.signed for the media), new
 * (O_EXCL), signed with the TEST release key -- the key a RELEASE_KEY=test
 * stub, swminstall and swmtool are built with.  A real release is
 * signed offline.
 */
static void
release(const char *dir, const char *payload, const char *name)
{
	uint8_t	*sig;
	size_t	 len;
	char	 path[4096];
	int	 fd;

	sig = sign_payload(payload, &len);
	if (getenv("MKKEYS_OTHERKEY") != NULL) {
		other_key(sig, len);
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
	char			 dir[4096], path[4096], *ps, *u, *p, var[32], *pass;
	const char		*out;
	size_t			 nworld = 0, w, i, len;
	int			 n = 0, a;

	memset(worlds, 0, sizeof(worlds));
	memset(own, 0, sizeof(own));
	memset(names, 0, sizeof(names));
	if ((argc == 4 || argc == 5) && strcmp(argv[1], "-r") == 0) {
		release(argv[2], argv[3], argc == 5 ? argv[4] : "dom0.signed");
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
		    "<payloads> ...", argv[0], argv[0]);

	/* The one provisioner, trusting the test release key. */
	memset(&in, 0, sizeof(in));
	in.release_pk = release_sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN;
	in.esp = dir;
	in.worlds = worlds;
	in.nworld = nworld;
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
