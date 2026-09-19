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
 * keys.wrap: the READ path -- parse a container and unlock a master.
 *
 * This TU holds only what unlocking needs: deserialize, unwrap, and the
 * shared key-derivation helper keys_slot_kek (declared in keys_internal.h,
 * also used by the write path).  The provisioning half -- create, add
 * slots, rewrap, serialize, and its getentropy dependency -- lives in
 * keys_admin.c, so the boot stub, which only unlocks, links this file and
 * never carries the write code in its signed image.
 *
 * bcrypt_pbkdf (OpenBSD) turns a username+password into a key-encrypting
 * key; ChaCha20-Poly1305 (see aead.c) unwraps the master under it, with
 * the container id as associated data so a slot cannot be moved to a
 * container with a different id.  A slot holds only the salt, nonce,
 * rounds, and the authenticated ciphertext -- never the master or the KEK.
 * All key material is wiped the moment it is done with, on every path.
 */

#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_internal.h"
#include "lib/libkeys/aead.h"

#include <string.h>

/* bcrypt_pbkdf has no upstream header in this vendoring; declare it. */
int	bcrypt_pbkdf(const char *, size_t, const uint8_t *, size_t,
	    uint8_t *, size_t, unsigned int);

#define KEYS_CRED_MAX	1024	/* username + NUL + password, bounded */

static uint32_t
load_le32(const uint8_t in[4])
{
	return ((uint32_t)in[0] | ((uint32_t)in[1] << 8) |
	    ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24));
}

static int
type_known(uint8_t t)
{
	return (t == KEYS_SLOT_UNUSED || t == KEYS_SLOT_PASSWORD ||
	    t == KEYS_SLOT_TPM);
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

/*
 * Derive the key-encrypting key for one slot's salt/rounds.  Shared with
 * the write path (keys_admin.c) via keys_internal.h.
 */
int
keys_slot_kek(const char *user, const char *pass, const uint8_t *salt,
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
		if (keys_slot_kek(user, pass, s->salt, s->rounds, kek) != 0) {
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
