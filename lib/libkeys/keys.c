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
 * keys.wrap: the container operations.  bcrypt_pbkdf (OpenBSD) turns a
 * username+password into a key-encrypting key; ChaCha20-Poly1305 wraps
 * the master under it, with the container id as associated data so a slot
 * cannot be moved to a container with a different id.  A slot holds only
 * the salt, nonce, rounds, and the authenticated ciphertext -- never the
 * master or the KEK.  All key material is wiped the moment it is done
 * with, on every path.
 */

#include "lib/libkeys/keys.h"
#include "lib/libkeys/aead.h"

#include <string.h>
#include <unistd.h>	/* getentropy */

/* bcrypt_pbkdf has no upstream header in this vendoring; declare it. */
int	bcrypt_pbkdf(const char *, size_t, const uint8_t *, size_t,
	    uint8_t *, size_t, unsigned int);

#define KEYS_CRED_MAX	1024	/* username + NUL + password, bounded */

static void
store_le32(uint8_t out[4], uint32_t v)
{
	out[0] = (uint8_t)v;
	out[1] = (uint8_t)(v >> 8);
	out[2] = (uint8_t)(v >> 16);
	out[3] = (uint8_t)(v >> 24);
}

static uint32_t
load_le32(const uint8_t in[4])
{
	return ((uint32_t)in[0] | ((uint32_t)in[1] << 8) |
	    ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24));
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

static int
type_known(uint8_t t)
{
	return (t == KEYS_SLOT_UNUSED || t == KEYS_SLOT_PASSWORD ||
	    t == KEYS_SLOT_TPM);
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
 * Form the credential input to bcrypt_pbkdf as username || NUL ||
 * password, so the username is bound into the derived key -- a second
 * known factor, and the world-selector.  Length-checked field by field so
 * the arithmetic cannot overflow.
 */
static int
cred_build(const char *user, const char *pass, uint8_t *cred, size_t *credlen)
{
	size_t	ulen = strlen(user);
	size_t	plen = strlen(pass);

	if (ulen >= KEYS_CRED_MAX || plen >= KEYS_CRED_MAX ||
	    ulen + 1 > KEYS_CRED_MAX - plen)
		return (-1);
	memcpy(cred, user, ulen);
	cred[ulen] = '\0';
	memcpy(cred + ulen + 1, pass, plen);
	*credlen = ulen + 1 + plen;
	return (0);
}

/* Derive the key-encrypting key for one slot's salt/rounds. */
static int
slot_kek(const char *user, const char *pass, const uint8_t *salt,
    uint32_t rounds, uint8_t kek[KEYS_KEK_LEN])
{
	uint8_t	cred[KEYS_CRED_MAX];
	size_t	credlen;
	int	rv;

	if (cred_build(user, pass, cred, &credlen) != 0)
		return (-1);
	rv = bcrypt_pbkdf((const char *)cred, credlen, salt, KEYS_SALT_LEN,
	    kek, KEYS_KEK_LEN, rounds);
	explicit_bzero(cred, sizeof(cred));
	return (rv == 0 ? 0 : -1);
}

/*
 * Wrap master into slot s under (user, pass), binding id as the AEAD's
 * associated data.  s must be zeroed by the caller.  The KEK is wiped on
 * every path.
 */
static int
slot_wrap(struct keys_slot *s, enum keys_slot_type type,
    const uint8_t id[KEYS_ID_LEN], const uint8_t master[KEYS_MASTER_LEN],
    const char *user, const char *pass, uint32_t rounds)
{
	uint8_t	kek[KEYS_KEK_LEN];
	int	rv = -1;

	rounds = clamp_rounds(rounds);
	if (keys_random(s->salt, KEYS_SALT_LEN) != 0)
		return (-1);
	if (keys_random(s->nonce, KEYS_NONCE_LEN) != 0)
		return (-1);
	if (slot_kek(user, pass, s->salt, rounds, kek) != 0) {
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
	unsigned int		 idx;

	/*
	 * Refuse to add a slot to an unbound (all-zero id) container: the id
	 * is the blob binding, and a zero id would make that binding a silent
	 * no-op.  keys_set_id must run first.
	 */
	if (user == NULL || pass == NULL || kw->nslots >= KEYS_MAX_SLOTS ||
	    id_is_zero(kw->id))
		return (-1);
	idx = kw->nslots;
	s = &kw->slot[idx];
	memset(s, 0, sizeof(*s));
	if (slot_wrap(s, type, kw->id, master, user, pass, rounds) != 0) {
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	kw->nslots++;
	return ((int)idx);
}

int
keys_unwrap(const struct keys_wrap *kw, const char *user, const char *pass,
    uint8_t master_out[KEYS_MASTER_LEN])
{
	unsigned int	i;
	int		found = -1;

	/*
	 * Zero the output first: a failed unwrap must leave no stale secret,
	 * so a caller that ignores the return never acts on another world's
	 * master.
	 */
	explicit_bzero(master_out, KEYS_MASTER_LEN);

	if (user == NULL || pass == NULL)
		return (-1);
	/*
	 * Try every live slot, and -- deliberately -- do NOT stop at the
	 * first match.  The username is not stored anywhere, so a wrong or
	 * nonexistent username already runs the same per-slot bcrypt work as a
	 * valid one; early-exiting on a match would additionally leak, through
	 * boot time, which slot (which world) unlocked, or that none did.  So
	 * the dominant cost -- one bcrypt_pbkdf per slot -- is spent for every
	 * slot regardless of the credential, and the matched index is returned
	 * only after the loop.  aead_open releases no plaintext on a failed
	 * tag, so a later non-matching slot never clobbers a found master, and
	 * the first match wins.  (Residuals, plausible not hidden: the time
	 * still scales with the live-slot count -- already visible on disk --
	 * and a matching slot does one extra 32-byte ChaCha, negligible beside
	 * bcrypt.)
	 */
	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++) {
		const struct keys_slot	*s = &kw->slot[i];
		uint8_t			 kek[KEYS_KEK_LEN];
		uint8_t			 scratch[KEYS_MASTER_LEN];
		int			 ok;

		if (s->type == KEYS_SLOT_UNUSED)
			continue;
		if (slot_kek(user, pass, s->salt, s->rounds, kek) != 0) {
			explicit_bzero(kek, sizeof(kek));
			continue;
		}
		/*
		 * Open into scratch, not master_out: were two slots to wrap the
		 * same credential, letting a later match write master_out
		 * directly would return the first index but the last match's
		 * master.  So the first match -- index AND master -- wins, and a
		 * later slot cannot overwrite it.
		 */
		ok = aead_open(kek, s->nonce, kw->id, KEYS_ID_LEN, s->wrapped,
		    KEYS_MASTER_LEN, s->tag, scratch);
		explicit_bzero(kek, sizeof(kek));
		if (ok == 0 && found < 0) {
			found = (int)i;
			memcpy(master_out, scratch, KEYS_MASTER_LEN);
		}
		explicit_bzero(scratch, sizeof(scratch));
	}
	return (found);
}

int
keys_rewrap(struct keys_wrap *kw, unsigned int slot,
    const uint8_t master[KEYS_MASTER_LEN], const char *user,
    const char *pass, uint32_t rounds)
{
	struct keys_slot	scratch;
	struct keys_slot	*s;
	enum keys_slot_type	 type;

	if (user == NULL || pass == NULL || slot >= kw->nslots ||
	    slot >= KEYS_MAX_SLOTS)
		return (-1);
	s = &kw->slot[slot];
	if (s->type == KEYS_SLOT_UNUSED)
		return (-1);
	type = (enum keys_slot_type)s->type;

	/*
	 * Wrap into scratch first; commit over the live slot only once the
	 * new wrap has succeeded, so a failed password change never destroys
	 * the working keyslot.
	 */
	memset(&scratch, 0, sizeof(scratch));
	if (slot_wrap(&scratch, type, kw->id, master, user, pass, rounds)
	    != 0) {
		explicit_bzero(&scratch, sizeof(scratch));
		return (-1);
	}
	*s = scratch;
	explicit_bzero(&scratch, sizeof(scratch));
	return (0);
}

size_t
keys_serialize(const struct keys_wrap *kw, uint8_t *buf, size_t buflen)
{
	uint8_t		*p = buf;
	unsigned int	 i;

	if (buflen < KEYS_WRAP_WIRE_LEN)
		return (0);
	memcpy(p, KEYS_MAGIC, 8);
	p += 8;
	store_le32(p, kw->version);
	p += 4;
	store_le32(p, kw->nslots);
	p += 4;
	memcpy(p, kw->id, KEYS_ID_LEN);
	p += KEYS_ID_LEN;
	for (i = 0; i < KEYS_MAX_SLOTS; i++) {
		const struct keys_slot	*s = &kw->slot[i];

		*p++ = s->type;
		store_le32(p, s->rounds);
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
	return ((size_t)(p - buf));
}

int
keys_deserialize(struct keys_wrap *kw, const uint8_t *buf, size_t buflen)
{
	const uint8_t	*p = buf;
	unsigned int	 i;

	if (buflen < KEYS_WRAP_WIRE_LEN)
		return (-1);
	if (memcmp(p, KEYS_MAGIC, 8) != 0)
		return (-1);
	p += 8;
	memset(kw, 0, sizeof(*kw));
	kw->version = load_le32(p);
	p += 4;
	if (kw->version != KEYS_VERSION)
		return (-1);
	kw->nslots = load_le32(p);
	p += 4;
	if (kw->nslots > KEYS_MAX_SLOTS)
		return (-1);
	memcpy(kw->id, p, KEYS_ID_LEN);
	p += KEYS_ID_LEN;
	for (i = 0; i < KEYS_MAX_SLOTS; i++) {
		struct keys_slot	*s = &kw->slot[i];

		s->type = *p++;
		s->rounds = load_le32(p);
		p += 4;
		memcpy(s->salt, p, KEYS_SALT_LEN);
		p += KEYS_SALT_LEN;
		memcpy(s->nonce, p, KEYS_NONCE_LEN);
		p += KEYS_NONCE_LEN;
		memcpy(s->wrapped, p, KEYS_MASTER_LEN);
		p += KEYS_MASTER_LEN;
		memcpy(s->tag, p, KEYS_TAG_LEN);
		p += KEYS_TAG_LEN;
		/*
		 * Reject a malformed slot: an unknown type, or -- for a live
		 * slot -- a rounds outside the sane band (a from-disk
		 * 0xFFFFFFFF would otherwise hang bcrypt_pbkdf at unlock).
		 */
		if (!type_known(s->type))
			return (-1);
		if (s->type != KEYS_SLOT_UNUSED &&
		    (s->rounds < KEYS_MIN_ROUNDS || s->rounds > KEYS_MAX_ROUNDS))
			return (-1);
	}
	return (0);
}
