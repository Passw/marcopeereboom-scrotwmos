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
 * libkeys internal (not public API): the symbols shared between the
 * read TU (keys.c: deserialize + unwrap) and the write TU (keys_admin.c:
 * create + rewrap + serialize).  The split lets the boot stub link only
 * the read TU -- it never provisions -- so the create/rewrap/serialize
 * code and its getentropy dependency stay out of the signed image.
 */
#ifndef LIBKEYS_KEYS_INTERNAL_H
#define LIBKEYS_KEYS_INTERNAL_H

#include "lib/libkeys/keys.h"

/* bcrypt_pbkdf has no upstream header in this vendoring; declare it. */
int	bcrypt_pbkdf(const char *, size_t, const uint8_t *, size_t,
	    uint8_t *, size_t, unsigned int);

/*
 * Derive the key-encrypting key for one slot's salt/rounds; tpm, when not
 * NULL, the TPM's key mixed in (KEYS_SLOT_TPM_PASSWORD).
 */
int	keys_slot_kek(const char *user, const char *pass, const uint8_t *salt,
	    uint32_t rounds, const uint8_t *tpm, uint8_t kek[KEYS_KEK_LEN]);

/*
 * A container's slots alone, KEYS_WRAP_BASE_LEN bytes, no TOTP mark: a
 * place's header holds one (keys_place.c).  keys_wrap_get: 0, or -1 on a
 * bad magic, version or slot.
 */
void	keys_wrap_put(const struct keys_wrap *kw,
	    uint8_t buf[KEYS_WRAP_BASE_LEN]);
int	keys_wrap_get(struct keys_wrap *kw,
	    const uint8_t buf[KEYS_WRAP_BASE_LEN]);

/* SHA-512 of a message with a secret in it: keys_hash, then its stack wiped. */
void	keys_secret_hash(uint8_t dg[KEYS_HASH_LEN], const uint8_t *m, size_t n);

/*
 * A string field: s NUL-padded to len (keys_put_str), and back, its NUL
 * inside len (keys_get_str).  0, or -1.
 */
int	keys_put_str(uint8_t *p, size_t len, const char *s);
int	keys_get_str(const uint8_t *p, size_t len, char *out);

/* The key a disk of swmdata's tag is sealed under (keys_disk.c). */
void	keys_member_master(const uint8_t disk[KEYS_DISK_KEY_LEN],
	    uint8_t out[KEYS_MASTER_LEN]);

/*
 * The keys a world file's master is sealed under (keys_place.c): the home
 * key's, and the recovery phrase's.
 */
void	keys_world_home_key(const uint8_t home[KEYS_HOME_KEY_LEN],
	    uint8_t key[KEYS_MASTER_LEN]);
void	keys_world_phrase_key(const uint8_t phrase[KEYS_PHRASE_KEY_LEN],
	    uint8_t key[KEYS_MASTER_LEN]);

#endif /* LIBKEYS_KEYS_INTERNAL_H */
