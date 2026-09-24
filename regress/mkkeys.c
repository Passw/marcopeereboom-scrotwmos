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
 * mkkeys: write a keys.wrap container with one username+password slot,
 * for the swmstub boot test.  It uses the same libkeys the stub does, so
 * a container this writes is exactly what the freestanding stub reads and
 * unwraps -- the round-trip is the point.  (This is a test fixture, not
 * the installer; the real installer will lay keys.wrap for a fleet.)
 *
 * TEST-ONLY: the password is taken on argv, so it is visible in ps /
 * /proc/<pid>/cmdline while this runs.  Acceptable for a throwaway fixture;
 * the real installer must NOT inherit this -- it reads the password from a
 * no-echo prompt or an fd, never argv or the environment.
 *
 * usage: mkkeys <outfile> <username> <password> [payload]
 *
 * With [payload], mkkeys also derives this world's boot-blob filename from
 * the master and the username (keys_blob_name -- exactly what the stub
 * does) and seals the signed payload there, in the same directory as
 * <outfile>, with the world's sealed disk-key blob beside it.
 *
 * Every username that gets a boot blob also gets its world config blob
 * (KEYS_BLOB_CONFIG): the dom0.conf, fstab and hostname the stub lays over
 * the image's defaults.  They come from SWM_CONFDIR: <user>.conf,
 * <user>.fstab and <user>.hostname.  The stub halts without one, so a
 * payload without SWM_CONFDIR is refused.
 *
 * The multi-world form (-m, see main) also takes an A/B world: one
 * master, two usernames, a boot blob per username, one disk blob.  A world
 * given SWM_HOME_OUT<n> also gets a random home-image key of its own, sealed
 * under its master (a home blob).
 */

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libkeys/keys.h"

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
 * Its public half matches swmstub's default SWMSTUB_RELEASE_PK, so the stub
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
 * Sign <payload> with the release key, then encrypt the signed image into a
 * boot-blob envelope (keys_image_sign -> keys_blob_seal -- exactly what the
 * stub opens and verifies) and write it to <dir-of-outfile>/<blobname>.
 */
static void
write_blob(const char *dir, const char *blobname,
    const uint8_t master[KEYS_MASTER_LEN], const char *payload)
{
	char		 path[4096];
	FILE		*out;
	uint8_t		*pt, *sig, *env;
	size_t		 ptlen, siglen, envcap, envlen;
	int		 len;

	if (dir != NULL && dir[0] != '\0')
		len = snprintf(path, sizeof(path), "%s/%s", dir, blobname);
	else
		len = snprintf(path, sizeof(path), "%s", blobname);
	if (len < 0 || (size_t)len >= sizeof(path))
		errx(1, "blob path too long");

	pt = slurp(payload, &ptlen);
	if ((sig = malloc(ptlen + KEYS_SIG_LEN)) == NULL)
		err(1, "malloc");
	siglen = keys_image_sign(release_sk, pt, ptlen, sig,
	    ptlen + KEYS_SIG_LEN);
	if (siglen == 0)
		errx(1, "keys_image_sign");
	/*
	 * TEST-ONLY negative control: corrupt the signature so the blob still
	 * decrypts (valid AEAD) but fails the stub's Ed25519 release check --
	 * proving that gate is live end to end, not just in unit tests.
	 */
	if (getenv("MKKEYS_BADSIG") != NULL) {
		sig[0] ^= 0x01;
		printf("mkkeys: MKKEYS_BADSIG -- corrupting the release signature\n");
	}

	envcap = siglen + KEYS_BLOB_OVERHEAD;
	if ((env = malloc(envcap)) == NULL)
		err(1, "malloc");
	envlen = keys_blob_seal(master, blobname, sig, siglen, env, envcap);
	if (envlen == 0)
		errx(1, "keys_blob_seal");
	/*
	 * TEST-ONLY negative control: corrupt a ciphertext byte so the blob
	 * fails the AEAD tag at open -- the boot-time counterpart of the unit
	 * tamper tests, distinct from MKKEYS_BADSIG (which passes the AEAD and
	 * fails the Ed25519 check).
	 */
	if (getenv("MKKEYS_BADCT") != NULL) {
		env[KEYS_BLOB_HDR_LEN] ^= 0x01;
		printf("mkkeys: MKKEYS_BADCT -- corrupting a ciphertext byte\n");
	}

	if ((out = fopen(path, "wb")) == NULL)
		err(1, "%s", path);
	if (fwrite(env, 1, envlen, out) != envlen)
		err(1, "%s: write", path);
	if (fclose(out) != 0)
		err(1, "%s: close", path);
	free(pt);
	free(sig);
	free(env);
	printf("mkkeys: boot blob -> %s (%zu bytes; %zu image + sig, sealed)\n",
	    path, envlen, ptlen);
}

/*
 * Seal a 64-byte volume key under this world's master into its blob,
 * <dir>/<keys_blob_name(master, kind)> -- exactly what the stub opens for
 * the boot handoff: the shared swmdata disk key (KEYS_BLOB_DISK), or a
 * home image's key (KEYS_BLOB_HOME).  No release signature: a volume key
 * is per-install data, not a release artefact.
 */
static void
write_key_blob(const char *dir, const uint8_t master[KEYS_MASTER_LEN],
    int kind, const uint8_t key[KEYS_DISK_KEY_LEN])
{
	const char	*what = kind == KEYS_BLOB_DISK ? "disk" : "home";
	char		 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	uint8_t		 env[KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD];
	size_t		 envlen;
	int		 fd, len;

	if (keys_blob_name(master, kind, NULL, name) != 0)
		errx(1, "keys_blob_name (%s)", what);
	if (dir != NULL && dir[0] != '\0')
		len = snprintf(path, sizeof(path), "%s/%s", dir, name);
	else
		len = snprintf(path, sizeof(path), "%s", name);
	if (len < 0 || (size_t)len >= sizeof(path))
		errx(1, "%s blob path too long", what);
	envlen = keys_blob_seal(master, name, key, KEYS_DISK_KEY_LEN, env,
	    sizeof(env));
	if (envlen == 0)
		errx(1, "keys_blob_seal (%s key)", what);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, env, envlen) != (ssize_t)envlen)
		err(1, "%s", path);
	(void)close(fd);
	explicit_bzero(env, sizeof(env));
	printf("mkkeys: %s blob -> %s (%zu bytes, sealed)\n", what, path,
	    envlen);
}

/*
 * Seal <user>'s world config from SWM_CONFDIR into its blob,
 * <dir>/<keys_blob_name(master, KEYS_BLOB_CONFIG, user)> -- exactly what
 * the stub opens and lays over the image.  keys_config_build checks each
 * field, so a config the stub would refuse is refused here.  The hostname
 * file's one line loses its newline.
 */
static void
write_config_blob(const char *dir, const uint8_t master[KEYS_MASTER_LEN],
    const char *user)
{
	struct keys_config	 c;
	const char		*cdir = getenv("SWM_CONFDIR");
	char			 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	uint8_t			*f[3], *pt, *env;
	size_t			 fl[3], ptlen, envlen;
	static const char *const ext[3] = { "conf", "fstab", "hostname" };
	int			 fd, i, len;

	if (getenv("MKKEYS_NOCONFIG") != NULL) {
		printf("mkkeys: MKKEYS_NOCONFIG -- no config blob for '%s'\n",
		    user);
		return;
	}
	if (cdir == NULL || cdir[0] == '\0')
		errx(2, "SWM_CONFDIR must name the world configs (the stub "
		    "halts without one)");
	for (i = 0; i < 3; i++) {
		len = snprintf(path, sizeof(path), "%s/%s.%s", cdir, user,
		    ext[i]);
		if (len < 0 || (size_t)len >= sizeof(path))
			errx(1, "config path too long");
		f[i] = slurp(path, &fl[i]);
	}
	if (fl[2] > 0 && f[2][fl[2] - 1] == '\n')
		fl[2]--;
	c.conf = f[0];
	c.conflen = fl[0];
	c.fstab = f[1];
	c.fstablen = fl[1];
	c.host = f[2];
	c.hostlen = fl[2];
	/* One byte over, for MKKEYS_BADCONFIG below. */
	if ((pt = malloc(KEYS_CONFIG_MAX + 1)) == NULL ||
	    (env = malloc(KEYS_CONFIG_MAX + 1 + KEYS_BLOB_OVERHEAD)) == NULL)
		err(1, "malloc");
	if ((ptlen = keys_config_build(&c, pt, KEYS_CONFIG_MAX)) == 0)
		errx(1, "%s/%s: a config the stub would refuse", cdir, user);
	/*
	 * TEST-ONLY negative control: one byte past the three fields, so the
	 * blob opens (valid AEAD) but does not parse -- the stub's
	 * keys_config_parse gate, end to end.
	 */
	if (getenv("MKKEYS_BADCONFIG") != NULL) {
		pt[ptlen++] = 0;
		printf("mkkeys: MKKEYS_BADCONFIG -- a byte past the fields\n");
	}
	if (keys_blob_name(master, KEYS_BLOB_CONFIG, user, name) != 0)
		errx(1, "keys_blob_name (config, %s)", user);
	if (dir != NULL && dir[0] != '\0')
		len = snprintf(path, sizeof(path), "%s/%s", dir, name);
	else
		len = snprintf(path, sizeof(path), "%s", name);
	if (len < 0 || (size_t)len >= sizeof(path))
		errx(1, "config blob path too long");
	envlen = keys_blob_seal(master, name, pt, ptlen, env,
	    KEYS_CONFIG_MAX + 1 + KEYS_BLOB_OVERHEAD);
	if (envlen == 0)
		errx(1, "keys_blob_seal (config)");
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, env, envlen) != (ssize_t)envlen)
		err(1, "%s", path);
	(void)close(fd);
	for (i = 0; i < 3; i++)
		free(f[i]);
	free(pt);
	free(env);
	printf("mkkeys: config blob for '%s' -> %s (%zu bytes, sealed)\n",
	    user, path, envlen);
}

/* Directory part of a path, into buf (empty string if none). */
static void
dir_of(const char *path, char *buf, size_t buflen)
{
	const char	*slash = strrchr(path, '/');

	if (slash == NULL)
		buf[0] = '\0';
	else if ((size_t)(slash - path) >= buflen)
		errx(1, "path too long");
	else {
		memcpy(buf, path, (size_t)(slash - path));
		buf[slash - path] = '\0';
	}
}

/*
 * One world: nslot usernames on one master -- 1 for a plain world, 2 for an
 * A/B world (slot A, slot B).  Each slot has its own credential and, in
 * the -m form, its own payload and SWM_MASTER_OUT<n> path.
 */
#define WORLD_SLOTS_MAX	2
struct world {
	int		 nslot;
	char		*user[WORLD_SLOTS_MAX];
	char		*payload[WORLD_SLOTS_MAX];	/* NULL: no blobs */
	char		*pass[WORLD_SLOTS_MAX];
	const char	*masterout[WORLD_SLOTS_MAX];	/* NULL: no dump */
};

/*
 * Add one world to the keystore: a fresh master, a password slot per
 * username wrapping it, and -- with payloads -- a sealed boot blob per
 * username plus ONE sealed copy of the shared disk key, in blobdir.  The
 * boot names come from the master and the username, so each slot unwraps
 * to its own image; the disk name comes from the master alone, so the
 * slots share it.  Each world gets its OWN master, so a credential unwraps
 * only its world's blobs; every world's disk blob seals the SAME disk key
 */
static void
add_world(struct keys_wrap *kw, const char *blobdir, const struct world *w,
    const uint8_t disk_key[KEYS_DISK_KEY_LEN], const uint8_t *home_key)
{
	uint8_t	master[KEYS_MASTER_LEN];
	char	blobname[KEYS_BLOB_NAME_LEN + 1];
	int	i;

	if (keys_gen_master(master) != 0)
		errx(1, "keys_gen_master");
	for (i = 0; i < w->nslot; i++) {
		if (keys_slot_add(kw, KEYS_SLOT_PASSWORD, master, w->user[i],
		    w->pass[i], 0) < 0)
			errx(1, "keys_slot_add(%s)", w->user[i]);
		if (keys_blob_name(master, KEYS_BLOB_BOOT, w->user[i],
		    blobname) != 0)
			errx(1, "keys_blob_name(%s)", w->user[i]);
		if (w->payload[i] != NULL) {
			write_blob(blobdir, blobname, master, w->payload[i]);
			write_config_blob(blobdir, master, w->user[i]);
		}
		/*
		 * TEST/PROVISIONING ONLY: dump the world's raw master to a
		 * file so a qemu-demo harness can format the world's LUKS2
		 * session image with the SAME master (keys_data_key(master,
		 * name)) that keys.wrap wraps.  The slots of an A/B world
		 * dump the same master.  The real installer holds the master
		 * in one process and never writes it; this exists only so the
		 * offline demo can share it.  Gated on an explicit env path,
		 * 0600, and loudly announced.
		 */
		if (w->masterout[i] != NULL) {
			int	fd = open(w->masterout[i],
			    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);

			if (fd < 0 || write(fd, master, sizeof(master)) !=
			    (ssize_t)sizeof(master))
				err(1, "mkkeys: dump master to %s",
				    w->masterout[i]);
			(void)close(fd);
			warnx("WROTE RAW MASTER for '%s' to %s (TEST ONLY)",
			    w->user[i], w->masterout[i]);
		}
		printf("mkkeys: '%s' -> world '%s' slot %c, blob %s\n",
		    w->user[i], w->user[0], 'A' + i, blobname);
	}
	if (w->payload[0] != NULL)
		write_key_blob(blobdir, master, KEYS_BLOB_DISK, disk_key);
	if (w->payload[0] != NULL && home_key != NULL)
		write_key_blob(blobdir, master, KEYS_BLOB_HOME, home_key);
	explicit_bzero(master, sizeof(master));
}

/*
 * Split a -m world spec into w: users "a" or "a,b" and payloads "pa" or
 * "pa,pb", one payload per username.  The strings are strdup'd; the caller
 * frees w->user[0] and w->payload[0] (the two copies).  A username may not
 * repeat inside one world, or its second boot blob would overwrite the
 * first.
 */
static void
world_split(struct world *w, const char *users, const char *payloads)
{
	char	*u, *p, *us, *ps;
	int	 i, j;

	memset(w, 0, sizeof(*w));
	if ((us = strdup(users)) == NULL || (ps = strdup(payloads)) == NULL)
		err(1, "strdup");
	u = us;
	p = ps;
	for (i = 0; u != NULL || p != NULL; i++) {
		if (u == NULL || p == NULL)
			errx(2, "world '%s': one payload per username", users);
		if (i == WORLD_SLOTS_MAX)
			errx(2, "world '%s': at most %d usernames (A/B)",
			    users, WORLD_SLOTS_MAX);
		w->user[i] = strsep(&u, ",");
		w->payload[i] = strsep(&p, ",");
		if (w->user[i][0] == '\0' || w->payload[i][0] == '\0')
			errx(2, "world '%s': empty username or payload", users);
		for (j = 0; j < i; j++)
			if (strcmp(w->user[j], w->user[i]) == 0)
				errx(2, "world '%s': username '%s' repeats",
				    users, w->user[i]);
	}
	w->nslot = i;
}

/* Take a world's password from the environment (SWM_WPASS<n>, 1-based), so it
 * is never on argv/ps; copy it out and unset it so it does not linger in the
 * child environment the tool might exec. */
static char *
world_pass(int n)
{
	char	 var[32];
	char	*v, *copy;

	(void)snprintf(var, sizeof(var), "SWM_WPASS%d", n);
	if ((v = getenv(var)) == NULL || v[0] == '\0')
		errx(2, "%s must be set (the world %d password)", var, n);
	if ((copy = strdup(v)) == NULL)
		err(1, "strdup");
	explicit_bzero(v, strlen(v));	/* scrub the env copy */
	(void)unsetenv(var);
	return (copy);
}

/*
 * The install's one swmdata disk key (shared by every world).  TEST ONLY:
 * with SWM_DISK_OUT set, dump it 0600 so a qemu harness can luksFormat the
 * swmdata disk with the same volume key the stub will hand to dom0 -- the
 * real installer formats swmdata in the process that holds the key.
 */
static void
gen_disk_key(uint8_t disk_key[KEYS_DISK_KEY_LEN])
{
	const char	*out = getenv("SWM_DISK_OUT");
	int		 fd;

	if (keys_random(disk_key, KEYS_DISK_KEY_LEN) != 0)
		errx(1, "keys_random (disk key)");
	if (out == NULL)
		return;
	fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, disk_key, KEYS_DISK_KEY_LEN) !=
	    (ssize_t)KEYS_DISK_KEY_LEN)
		err(1, "mkkeys: dump disk key to %s", out);
	(void)close(fd);
	warnx("mkkeys: WROTE RAW DISK KEY to %s (TEST ONLY)", out);
}

/*
 * The volume keys this run holds, static so the exit hook wipes them on every
 * way out, err() and errx() included.
 */
static uint8_t	disk_key[KEYS_DISK_KEY_LEN];
static uint8_t	home_key[KEYS_HOME_KEY_LEN];

static void
wipe_keys(void)
{
	explicit_bzero(disk_key, sizeof(disk_key));
	explicit_bzero(home_key, sizeof(home_key));
}

/*
 * World nth's home-image key, when SWM_HOME_OUT<nth> names a path for it:
 * random, like the disk key, one per world, sealed under that world's master
 * only (a rescue world has a home of its own, and opens the A/B home only
 * when prompted for the A/B credential).  Dumped 0600 to that path for the
 * image's luksFormat (TEST ONLY).  Returns the key, or NULL when world nth
 * has no home.
 */
static const uint8_t *
world_home_key(int nth)
{
	char		 var[32];
	const char	*out;
	int		 fd;

	(void)snprintf(var, sizeof(var), "SWM_HOME_OUT%d", nth);
	if ((out = getenv(var)) == NULL || out[0] == '\0')
		return (NULL);
	if (keys_random(home_key, KEYS_HOME_KEY_LEN) != 0)
		errx(1, "keys_random (home key)");
	fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, home_key, KEYS_HOME_KEY_LEN) !=
	    (ssize_t)KEYS_HOME_KEY_LEN)
		err(1, "mkkeys: dump home key to %s", out);
	(void)close(fd);
	warnx("mkkeys: WROTE RAW HOME KEY for world %d to %s (TEST ONLY)",
	    nth, out);
	return (home_key);
}

static void
serialize_out(struct keys_wrap *kw, const char *outfile)
{
	FILE	*f;
	uint8_t	 buf[KEYS_WRAP_WIRE_LEN];
	size_t	 n;

	n = keys_serialize(kw, buf, sizeof(buf));
	if (n == 0)
		errx(1, "keys_serialize");
	if ((f = fopen(outfile, "wb")) == NULL)
		err(1, "%s", outfile);
	if (fwrite(buf, 1, n, f) != n)
		err(1, "%s: write", outfile);
	if (fclose(f) != 0)
		err(1, "%s: close", outfile);
}

int
main(int argc, char *argv[])
{
	struct keys_wrap	 kw;
	struct world		 w;
	uint8_t			 id[KEYS_ID_LEN];
	char			 dbuf[4096];
	int			 i, j, nworld = 0;

	/*
	 * Multi-world:
	 *   mkkeys -m <keys.wrap> <blobdir> <users1> <payloads1> [...]
	 * <users> is one username, or "a,b" for an A/B world (D2: one master,
	 * slot A and slot B); <payloads> gives one payload per username, the
	 * same way.  The password for username <n> (counted across all worlds,
	 * 1-based) comes from env SWM_WPASS<n> (never argv), and its optional
	 * TEST-only master dump path from SWM_MASTER_OUT<n>.  Each world has its
	 * OWN master and seals each payload as a boot blob under blobdir -- so
	 * per-slot UKIs (distinct hostname/bar color) each boot only under their
	 * credential.  The stub boots whichever slot unlocks.  World <w>
	 * (by position, 1-based) has a home when SWM_HOME_OUT<w> names the
	 * TEST-only dump path of its home key.
	 */
	if (argc >= 2 && strcmp(argv[1], "-m") == 0) {
		int	n = 0;

		if (argc < 6 || ((argc - 4) % 2) != 0)
			errx(2, "usage: %s -m <keys.wrap> <blobdir> "
			    "<users1> <payloads1> [users2 payloads2 ...]  "
			    "(users: a or a,b; SWM_WPASS<n> = passwords)",
			    argv[0]);
		keys_init(&kw);
		if (keys_random(id, sizeof(id)) != 0)
			errx(1, "keys_random");
		if (keys_set_id(&kw, id, sizeof(id)) != 0)
			errx(1, "keys_set_id");
		if (atexit(wipe_keys) != 0)
			errx(1, "atexit");
		gen_disk_key(disk_key);
		for (i = 4; i + 1 < argc; i += 2) {
			world_split(&w, argv[i], argv[i + 1]);
			for (j = 0; j < w.nslot; j++) {
				char	 mvar[32];

				w.pass[j] = world_pass(++n);
				(void)snprintf(mvar, sizeof(mvar),
				    "SWM_MASTER_OUT%d", n);
				w.masterout[j] = getenv(mvar);
			}
			nworld++;
			add_world(&kw, argv[3], &w, disk_key,
			    world_home_key(nworld));
			explicit_bzero(home_key, sizeof(home_key));
			for (j = 0; j < w.nslot; j++) {
				explicit_bzero(w.pass[j], strlen(w.pass[j]));
				free(w.pass[j]);
			}
			free(w.user[0]);
			free(w.payload[0]);
		}
		wipe_keys();
		serialize_out(&kw, argv[2]);
		return (0);
	}

	/* Legacy single-world fixture: password on argv (TEST-ONLY). */
	if (argc != 4 && argc != 5)
		errx(2, "usage: %s <outfile> <username> <password> [payload]\n"
		    "   or: %s -m <keys.wrap> <blobdir> <users> <payloads> ...",
		    argv[0], argv[0]);

	keys_init(&kw);
	if (keys_random(id, sizeof(id)) != 0)
		errx(1, "keys_random");
	if (keys_set_id(&kw, id, sizeof(id)) != 0)
		errx(1, "keys_set_id");
	dir_of(argv[1], dbuf, sizeof(dbuf));
	gen_disk_key(disk_key);
	memset(&w, 0, sizeof(w));
	w.nslot = 1;
	w.user[0] = argv[2];
	w.pass[0] = argv[3];
	w.payload[0] = argc == 5 ? argv[4] : NULL;
	add_world(&kw, dbuf, &w, disk_key, NULL);
	explicit_bzero(disk_key, sizeof(disk_key));
	serialize_out(&kw, argv[1]);

	return (0);
}
