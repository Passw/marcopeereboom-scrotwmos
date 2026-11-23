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
 * keys.wrap: the WRITE path -- create a container and provision slots.
 *
 * The provisioning half of libkeys: generate a master, bind an id, add
 * and re-wrap password slots, serialize.  It needs entropy (getentropy),
 * so it is kept out of the boot stub -- the stub only unlocks and links
 * keys.c (the read path) alone.  The installer and the update/rescue image
 * link the whole library and use this file; the shared key derivation
 * (keys_slot_kek) lives in keys.c and is reached through keys_internal.h.
 */

#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_internal.h"
#include "lib/libkeys/aead.h"
#include "lib/libkeys/secretbox.h"
#include "lib/libcompat/le.h"
#include "lib/libkeys/VENDOR/tweetnacl.h"	/* crypto_sign (Ed25519) */
#include "lib/libsignify/file.h"

#include <errno.h>
#include <stdio.h>	/* snprintf */
#include <stdlib.h>	/* abort, malloc, free */
#include <string.h>
#include <unistd.h>	/* getentropy */

/* TweetNaCl's entropy hook; we supply it (see the definition below). */
void	randombytes(unsigned char *, unsigned long long);

/*
 * v as a big-endian number of n bytes (n <= 8): the boot-blob envelope's
 * one wire length and the image header's fields (see keys.h).
 */
static void
store_be(uint8_t *out, uint64_t v, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		out[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
}

void
keys_image_hdr_encode(const struct keys_image_hdr *h,
    uint8_t out[KEYS_IMAGE_HDR_LEN])
{
	memcpy(out, KEYS_IMAGE_MAGIC, KEYS_IMAGE_MAGIC_LEN);
	store_be(out + 4, h->format, 2);
	store_be(out + 6, h->arch, 2);
	store_be(out + 8, h->handoff, 2);
	store_be(out + 10, 0, 2);
	store_be(out + 12, h->version, 4);
	store_be(out + 16, h->date, 8);
	memcpy(out + 24, h->nonce, KEYS_IMAGE_NONCE_LEN);
	memcpy(out + 40, h->keynum, KEYS_IMAGE_KEYNUM_LEN);
	store_be(out + 48, h->image_len, 8);
	memcpy(out + 56, h->image_sha512, KEYS_IMAGE_SHA_LEN);
}

/* A non-zero rounds is clamped into the sane band; 0 means "default". */
static uint32_t
clamp_rounds(uint32_t rounds)
{
	if (rounds == 0)
		rounds = KEYS_DEFAULT_ROUNDS;
	if (rounds < KEYS_MIN_ROUNDS)
		rounds = KEYS_MIN_ROUNDS;
	if (rounds > KEYS_MAX_ROUNDS)
		rounds = KEYS_MAX_ROUNDS;
	return (rounds);
}

/* True if the container id is the all-zero (unset) sentinel. */
static int
id_is_zero(const uint8_t id[KEYS_ID_LEN])
{
	uint8_t	acc = 0;
	int	i;

	for (i = 0; i < KEYS_ID_LEN; i++)
		acc |= id[i];
	return (acc == 0);
}

int
keys_random(void *buf, size_t len)
{
	uint8_t	*p = buf;

	while (len > 0) {
		size_t	n = len > 256 ? 256 : len;	/* getentropy cap */

		if (getentropy(p, n) != 0)
			return (-1);
		p += n;
		len -= n;
	}
	return (0);
}

/*
 * TweetNaCl's entropy hook.  We vendor tweetnacl.c byte-for-byte from DJB,
 * which leaves randombytes for the application to supply; this is the write
 * (provisioning) path, so it is the real one, backed by getentropy.  It is
 * referenced only by crypto_box_keypair / crypto_sign_keypair, which we do
 * not call (we generate the master and salts via keys_random above); it is
 * defined here so the symbol resolves and so any future key generation gets
 * real entropy.  A getentropy failure has no return channel, so we halt
 * rather than hand back predictable "random" bytes.  The stub's read path
 * links a halt-only version instead (bin/swmstub/rt.c) -- key creation, and
 * getentropy, are never in the signed image.
 */
void
randombytes(unsigned char *buf, unsigned long long len)
{
	if (keys_random(buf, (size_t)len) != 0)
		abort();
}

void
keys_init(struct keys_wrap *kw)
{
	memset(kw, 0, sizeof(*kw));
	kw->version = KEYS_VERSION;
	kw->nslots = 0;
}

int
keys_set_id(struct keys_wrap *kw, const uint8_t *id, size_t idlen)
{
	if (id == NULL || idlen != KEYS_ID_LEN)
		return (-1);
	memcpy(kw->id, id, KEYS_ID_LEN);
	return (0);
}

int
keys_gen_master(uint8_t master[KEYS_MASTER_LEN])
{
	return (keys_random(master, KEYS_MASTER_LEN));
}

/*
 * Wrap master into slot s under (user, pass), binding id as the AEAD's
 * associated data.  s must be zeroed by the caller.  The KEK is wiped on
 * every path.
 */
static int
slot_wrap(struct keys_slot *s, enum keys_slot_type type,
    const uint8_t id[KEYS_ID_LEN], const uint8_t master[KEYS_MASTER_LEN],
    const char *user, const char *pass, uint32_t rounds, const uint8_t *tpm)
{
	uint8_t	kek[KEYS_KEK_LEN];
	int	rv = -1;

	rounds = clamp_rounds(rounds);
	if (keys_random(s->salt, KEYS_SALT_LEN) != 0)
		return (-1);
	if (keys_random(s->nonce, KEYS_NONCE_LEN) != 0)
		return (-1);
	if (keys_slot_kek(user, pass, s->salt, rounds, tpm, kek) != 0) {
		explicit_bzero(kek, sizeof(kek));
		return (-1);
	}
	if (aead_seal(kek, s->nonce, id, KEYS_ID_LEN, master, KEYS_MASTER_LEN,
	    s->wrapped, s->tag) == 0) {
		s->type = (uint8_t)type;
		s->rounds = rounds;
		rv = 0;
	}
	explicit_bzero(kek, sizeof(kek));
	return (rv);
}

int
keys_slot_add(struct keys_wrap *kw, enum keys_slot_type type,
    const uint8_t master[KEYS_MASTER_LEN], const char *user,
    const char *pass, uint32_t rounds)
{
	struct keys_slot	*s;
	char			 words[KEYS_PHRASE_MAX];
	unsigned int		 idx;
	int			 bad, rv;

	/*
	 * Refuse to add a slot to an unbound (all-zero id) container: the id
	 * is the blob binding, and a zero id would make that binding a silent
	 * no-op.  keys_set_id must run first.
	 */
	if ((type != KEYS_SLOT_PASSWORD && type != KEYS_SLOT_RECOVERY_CODE) ||
	    user == NULL || pass == NULL || kw->nslots >= KEYS_MAX_SLOTS ||
	    id_is_zero(kw->id))
		return (-1);
	/* A recovery slot's password: the phrase, as keys_unwrap reads it. */
	if (type == KEYS_SLOT_RECOVERY_CODE) {
		if (keys_phrase_canon(pass, words, &bad) != 0)
			return (-1);
		pass = words;
	}
	idx = kw->nslots;
	s = &kw->slot[idx];
	memset(s, 0, sizeof(*s));
	rv = slot_wrap(s, type, kw->id, master, user, pass, rounds, NULL);
	explicit_bzero(words, sizeof(words));
	if (rv != 0) {
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	kw->nslots++;
	return ((int)idx);
}

int
keys_slot_add_tpm_password(struct keys_wrap *kw,
    const uint8_t master[KEYS_MASTER_LEN], const uint8_t kek[KEYS_KEK_LEN],
    const char *user, const char *pass, uint32_t rounds)
{
	struct keys_slot	*s;

	if (user == NULL || pass == NULL || kw->nslots >= KEYS_MAX_SLOTS ||
	    id_is_zero(kw->id))
		return (-1);
	s = &kw->slot[kw->nslots];
	memset(s, 0, sizeof(*s));
	if (slot_wrap(s, KEYS_SLOT_TPM_PASSWORD, kw->id, master, user, pass,
	    rounds, kek) != 0) {
		explicit_bzero(s, sizeof(*s));
		return (-1);
	}
	return ((int)kw->nslots++);
}

int
keys_slot_add_tpm(struct keys_wrap *kw, const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t kek[KEYS_KEK_LEN])
{
	struct keys_slot	*s;
	unsigned int		 i;

	if (kw->nslots >= KEYS_MAX_SLOTS || id_is_zero(kw->id))
		return (-1);
	for (i = 0; i < kw->nslots; i++)
		if (kw->slot[i].type == KEYS_SLOT_TPM)
			return (-1);
	s = &kw->slot[kw->nslots];
	memset(s, 0, sizeof(*s));
	if (keys_random(s->nonce, KEYS_NONCE_LEN) != 0 ||
	    aead_seal(kek, s->nonce, kw->id, KEYS_ID_LEN, master,
	    KEYS_MASTER_LEN, s->wrapped, s->tag) != 0) {
		explicit_bzero(s, sizeof(*s));
		return (-1);
	}
	s->type = KEYS_SLOT_TPM;
	return ((int)kw->nslots++);
}

int
keys_slot_del(struct keys_wrap *kw, unsigned int slot)
{
	if (slot >= kw->nslots || slot >= KEYS_MAX_SLOTS)
		return (-1);
	memmove(&kw->slot[slot], &kw->slot[slot + 1],
	    (kw->nslots - slot - 1) * sizeof(kw->slot[0]));
	kw->nslots--;
	explicit_bzero(&kw->slot[kw->nslots], sizeof(kw->slot[0]));
	return (0);
}

/*
 * Rewrap slot, of type, with the same master under (user, pass), tpm
 * mixed in when not NULL.  Atomic: the new wrap is made in scratch and
 * commits over the live slot only once it succeeded, so a failed change
 * never destroys a working keyslot.
 */
static int
rewrap(struct keys_wrap *kw, unsigned int slot, enum keys_slot_type type,
    const uint8_t master[KEYS_MASTER_LEN], const char *user,
    const char *pass, uint32_t rounds, const uint8_t *tpm)
{
	struct keys_slot	scratch;

	if (user == NULL || pass == NULL || slot >= kw->nslots ||
	    slot >= KEYS_MAX_SLOTS || kw->slot[slot].type != type)
		return (-1);
	memset(&scratch, 0, sizeof(scratch));
	if (slot_wrap(&scratch, type, kw->id, master, user, pass, rounds,
	    tpm) != 0) {
		explicit_bzero(&scratch, sizeof(scratch));
		return (-1);
	}
	kw->slot[slot] = scratch;
	explicit_bzero(&scratch, sizeof(scratch));
	return (0);
}

int
keys_rewrap(struct keys_wrap *kw, unsigned int slot,
    const uint8_t master[KEYS_MASTER_LEN], const char *user,
    const char *pass, uint32_t rounds)
{
	return (rewrap(kw, slot, KEYS_SLOT_PASSWORD, master, user, pass,
	    rounds, NULL));
}

int
keys_rewrap_tpm_password(struct keys_wrap *kw, unsigned int slot,
    const uint8_t master[KEYS_MASTER_LEN], const uint8_t kek[KEYS_KEK_LEN],
    const char *user, const char *pass, uint32_t rounds)
{
	return (rewrap(kw, slot, KEYS_SLOT_TPM_PASSWORD, master, user, pass,
	    rounds, kek));
}

size_t
keys_serialize(const struct keys_wrap *kw, uint8_t *buf, size_t buflen)
{
	uint8_t	*p = buf + KEYS_WRAP_BASE_LEN;
	size_t	 len = kw->layout[0] != '\0' ? KEYS_WRAP_WIRE_LEN :
	    KEYS_WRAP_MARKED_LEN;

	/* No mark: a writer that made none, refused, not written without. */
	if (buflen < len || !kw->totp.present ||
	    kw->layout[KEYS_LAYOUT_NAME_MAX] != '\0')
		return (0);
	keys_wrap_put(kw, buf);
	memcpy(p, KEYS_TOTP_MARK_MAGIC, 8);
	p += 8;
	*p++ = kw->totp.on;
	memcpy(p, kw->totp.seal, KEYS_HASH_LEN);
	p += KEYS_HASH_LEN;
	memcpy(p, kw->totp.mac, KEYS_TOTP_MARK_MAC_LEN);
	p += KEYS_TOTP_MARK_MAC_LEN;
	/* The layout, when there is one; none, the wrap as before. */
	if (len == KEYS_WRAP_WIRE_LEN) {
		memcpy(p, KEYS_LAYOUT_MAGIC "\0", 8);
		memset(p + 8, 0, KEYS_LAYOUT_NAME_MAX + 1);
		memcpy(p + 8, kw->layout, strlen(kw->layout));
	}
	return (len);
}

void
keys_wrap_put(const struct keys_wrap *kw, uint8_t buf[KEYS_WRAP_BASE_LEN])
{
	uint8_t		*p = buf;
	unsigned int	 i;

	memcpy(p, KEYS_MAGIC, 8);
	p += 8;
	le_put32(p, kw->version);
	p += 4;
	le_put32(p, kw->nslots);
	p += 4;
	memcpy(p, kw->id, KEYS_ID_LEN);
	p += KEYS_ID_LEN;
	for (i = 0; i < KEYS_MAX_SLOTS; i++) {
		const struct keys_slot	*s = &kw->slot[i];

		*p++ = s->type;
		le_put32(p, s->rounds);
		p += 4;
		memcpy(p, s->salt, KEYS_SALT_LEN);
		p += KEYS_SALT_LEN;
		memcpy(p, s->nonce, KEYS_NONCE_LEN);
		p += KEYS_NONCE_LEN;
		memcpy(p, s->wrapped, KEYS_MASTER_LEN);
		p += KEYS_MASTER_LEN;
		memcpy(p, s->tag, KEYS_TAG_LEN);
		p += KEYS_TAG_LEN;
	}
}

size_t
keys_blob_seal(const uint8_t master[KEYS_MASTER_LEN], const char *filename,
    const uint8_t *pt, size_t ptlen, uint8_t *out, size_t outcap)
{
	uint8_t		 key[KEYS_KEK_LEN];
	uint8_t		 salt[KEYS_SALT_LEN];
	uint8_t		 nonce[KEYS_NONCE_LEN];
	uint8_t		*work;			/* [ZEROBYTES | plaintext] */
	uint8_t		*p = out;
	size_t		 zb = crypto_secretbox_ZEROBYTES;
	size_t		 bzb = crypto_secretbox_BOXZEROBYTES;
	int		 ok = 0;

	if (ptlen > SIZE_MAX - KEYS_BLOB_OVERHEAD ||
	    outcap < ptlen + KEYS_BLOB_OVERHEAD)
		return (0);
	if (ptlen > SIZE_MAX - zb)
		return (0);
	if (keys_random(salt, sizeof(salt)) != 0 ||
	    keys_random(nonce, sizeof(nonce)) != 0)
		return (0);
	if (keys_blob_key(master, filename, salt, sizeof(salt), key) != 0)
		return (0);

	/*
	 * NaCl secretbox convention: seal m = [zb zero bytes || plaintext],
	 * which yields c = [bzb zero bytes | tag | ciphertext].  We build that
	 * in a scratch buffer (write path -- host RAM), then lay the envelope
	 * down as [ver|salt|nonce|be64 ptlen | ciphertext | tag].
	 */
	work = malloc(zb + ptlen);
	if (work == NULL) {
		explicit_bzero(key, sizeof(key));
		return (0);
	}
	memset(work, 0, zb);
	memcpy(work + zb, pt, ptlen);
	if (keys_secretbox(work, work, zb + ptlen, nonce, key) == 0) {
		*p++ = KEYS_BLOB_VERSION;
		memcpy(p, salt, sizeof(salt));
		p += sizeof(salt);
		memcpy(p, nonce, sizeof(nonce));
		p += sizeof(nonce);
		store_be(p, (uint64_t)ptlen, 8);
		p += 8;
		memcpy(p, work + zb, ptlen);		/* ciphertext */
		p += ptlen;
		memcpy(p, work + bzb, KEYS_TAG_LEN);	/* tag */
		p += KEYS_TAG_LEN;
		ok = 1;
	}
	explicit_bzero(key, sizeof(key));
	explicit_bzero(work, zb + ptlen);	/* held the plaintext copy */
	free(work);
	return (ok ? (size_t)(p - out) : 0);
}

int
keys_sign_keypair(uint8_t pk[KEYS_SIGN_PK_LEN], uint8_t sk[KEYS_SIGN_SK_LEN])
{
	/*
	 * crypto_sign_keypair draws its seed from randombytes(), which this TU
	 * backs with getentropy (see randombytes above) and which aborts rather
	 * than return weak "randomness".  Provisioning path only -- the release
	 * and installer keys are both made here, never in the signed stub.
	 */
	return (crypto_sign_keypair(pk, sk) == 0 ? 0 : -1);
}

size_t
keys_image_sign(const uint8_t sk[KEYS_SIGN_SK_LEN],
    const struct keys_image_hdr *meta, const uint8_t *image, size_t imglen,
    uint8_t *out, size_t out_cap)
{
	struct keys_image_hdr	h;
	uint8_t			dg[KEYS_IMAGE_SHA_LEN];
	uint8_t			sm[KEYS_SIG_LEN + KEYS_IMAGE_SHA_LEN];
	unsigned long long	smlen = 0;

	if (imglen > SIZE_MAX - KEYS_IMAGE_PREFIX_LEN ||
	    out_cap < imglen + KEYS_IMAGE_PREFIX_LEN)
		return (0);
	memset(&h, 0, sizeof(h));
	h.format = KEYS_IMAGE_FORMAT;
	h.arch = meta->arch;
	h.handoff = meta->handoff;
	h.version = meta->version;
	h.date = meta->date;
	if (keys_random(h.nonce, sizeof(h.nonce)) != 0)
		return (0);
	/* sk is seed || public key: the number is the public key's. */
	keys_image_keynum(sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN, h.keynum);
	h.image_len = imglen;
	keys_hash(h.image_sha512, image, imglen);
	keys_image_hdr_encode(&h, out + KEYS_SIG_LEN);
	memcpy(out + KEYS_IMAGE_PREFIX_LEN, image, imglen);
	/*
	 * The signature over the header's SHA-512, detached: crypto_sign
	 * writes [sig || digest], and the sig is what the image carries.
	 */
	(void)keys_image_hdr_digest(out, imglen + KEYS_IMAGE_PREFIX_LEN, dg);
	if (crypto_sign(sm, &smlen, dg, sizeof(dg), sk) != 0 ||
	    smlen != sizeof(sm))
		return (0);
	memcpy(out, sm, KEYS_SIG_LEN);
	return (imglen + KEYS_IMAGE_PREFIX_LEN);
}

/*
 * signify's key files (signify.c): a pubkey is pkalg "Ed", keynum[8] and
 * the key; a secret key is pkalg "Ed", kdfalg "BK", kdfrounds (big-endian,
 * 0 for none), salt[16], checksum[8] (the first bytes of the SHA-512 of the
 * secret key), keynum[8] and the secret key, XORed with bcrypt_pbkdf's
 * output when it has a passphrase.
 */
#define SIGNIFY_PUB_LEN		(2 + 8 + KEYS_SIGN_PK_LEN)
#define SIGNIFY_SALT_LEN	16
#define SIGNIFY_SUM_LEN		8
#define SIGNIFY_SEC_LEN		(2 + 2 + 4 + SIGNIFY_SALT_LEN + \
				    SIGNIFY_SUM_LEN + 8 + KEYS_SIGN_SK_LEN)
/* Room for any signify file's body, so a key of the other kind is named. */
#define SIGNIFY_BODY_MAX	256

/* As keys.h says: a whole number, or a.b.c packed. */
int
keys_image_version(const char *s, uint32_t *v)
{
	unsigned long long	 part[3];
	char			*end;
	int			 i, n;

	n = strchr(s, '.') == NULL ? 1 : 3;
	for (i = 0; i < n; i++) {
		/* Digits only: strtoull would take a sign and leading space. */
		if (*s < '0' || *s > '9')
			return (-1);
		errno = 0;
		part[i] = strtoull(s, &end, 10);
		if (errno != 0 || part[i] > (n == 1 ? 0xffffffffULL :
		    i == 0 ? 0xffffULL : 0xffULL) ||
		    *end != (i == n - 1 ? '\0' : '.'))
			return (-1);
		s = end + 1;
	}
	*v = n == 1 ? (uint32_t)part[0] :
	    (uint32_t)(part[0] << 16 | part[1] << 8 | part[2]);
	return (0);
}

int
keys_signify_pubkey(const char *path, uint8_t pk[KEYS_SIGN_PK_LEN],
    char *err, size_t errlen)
{
	uint8_t	buf[SIGNIFY_BODY_MAX];
	int	n;

	memset(pk, 0, KEYS_SIGN_PK_LEN);
	if ((n = signify_read(path, buf, sizeof(buf), err, errlen)) < 0)
		return (-1);
	if (n != SIGNIFY_PUB_LEN || memcmp(buf, "Ed", 2) != 0) {
		snprintf(err, errlen, "%s: not a signify public key", path);
		return (-1);
	}
	memcpy(pk, buf + 10, KEYS_SIGN_PK_LEN);
	return (0);
}

int
keys_signify_seckey(const char *path, const char *pass,
    uint8_t sk[KEYS_SIGN_SK_LEN], char *err, size_t errlen)
{
	uint8_t		buf[SIGNIFY_BODY_MAX], pad[KEYS_SIGN_SK_LEN];
	uint8_t		sum[crypto_hash_BYTES], d = 0;
	const uint8_t	*salt = buf + 8, *want = buf + 24;
	uint8_t		*key = buf + 40;
	uint32_t	rounds;
	size_t		i;
	int		n, rv = -1;

	memset(sk, 0, KEYS_SIGN_SK_LEN);
	if ((n = signify_read(path, buf, sizeof(buf), err, errlen)) < 0)
		goto out;
	if (n != SIGNIFY_SEC_LEN || memcmp(buf, "Ed", 2) != 0 ||
	    memcmp(buf + 2, "BK", 2) != 0) {
		snprintf(err, errlen, "%s: not a signify secret key", path);
		goto out;
	}
	rounds = (uint32_t)buf[4] << 24 | (uint32_t)buf[5] << 16 |
	    (uint32_t)buf[6] << 8 | buf[7];
	if ((rounds == 0) != (pass == NULL)) {
		snprintf(err, errlen, "%s: %s", path, rounds == 0 ?
		    "has no passphrase" : "has a passphrase");
		rv = -2;
		goto out;
	}
	/* As keys.wrap's slots are held: a hostile count would hang here. */
	if (rounds > KEYS_MAX_ROUNDS) {
		snprintf(err, errlen, "%s: %u bcrypt rounds, past %u", path,
		    rounds, KEYS_MAX_ROUNDS);
		goto out;
	}
	if (pass != NULL && *pass == '\0') {
		snprintf(err, errlen, "%s: an empty passphrase", path);
		goto out;
	}
	if (rounds != 0) {
		if (bcrypt_pbkdf(pass, strlen(pass), salt, SIGNIFY_SALT_LEN,
		    pad, sizeof(pad), rounds) != 0) {
			snprintf(err, errlen, "%s: bcrypt_pbkdf failed", path);
			goto out;
		}
		for (i = 0; i < KEYS_SIGN_SK_LEN; i++)
			key[i] ^= pad[i];
	}
	keys_hash(sum, key, KEYS_SIGN_SK_LEN);
	for (i = 0; i < SIGNIFY_SUM_LEN; i++)
		d |= sum[i] ^ want[i];
	if (d != 0) {
		snprintf(err, errlen, "%s: %s", path, rounds != 0 ?
		    "the wrong passphrase" : "a damaged key");
		goto out;
	}
	memcpy(sk, key, KEYS_SIGN_SK_LEN);
	rv = 0;
out:
	explicit_bzero(buf, sizeof(buf));
	explicit_bzero(pad, sizeof(pad));
	explicit_bzero(sum, sizeof(sum));
	return (rv);
}
