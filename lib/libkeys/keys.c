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
 * key; XSalsa20-Poly1305 (see aead.c) unwraps the master under it, with
 * the container id as associated data so a slot cannot be moved to a
 * container with a different id.  A slot holds only the salt, nonce,
 * rounds, and the authenticated ciphertext -- never the master or the KEK.
 * All key material is wiped the moment it is done with, on every path.
 */

#include "lib/libkeys/keys.h"
#include "lib/libkeys/keys_internal.h"
#include "lib/libkeys/aead.h"
#include "lib/libkeys/secretbox.h"
#include "lib/libcompat/le.h"
#include "lib/libkeys/VENDOR/tweetnacl.h"	/* crypto_sign_open (Ed25519) */

#include <sys/types.h>		/* sha2.h's u_int types */
#include "sha2.h"		/* OpenBSD's SHA-512: keys_hash */

#include <string.h>


/* Distinct labels domain-separate the master-derived values. */
/*
 * Master-derived-value domain labels.  Each master-keyed hash is
 * SHA-512(master || LABEL || le64(len) || data): the le64 frames the data, but
 * the label is NOT length-framed, so domain separation rests on these labels
 * being mutually NON-PREFIX (no label a prefix of another).  That holds today
 * (they diverge within the first few bytes; "swm-screen-salt", "swm-data-key"
 * and "swm-disk-blob-name" share only "swm-" or "swm-d", none a prefix of
 * another; "swm-config-blob-name", "swm-home-blob-name" and
 * "swm-share-blob-name" diverge after "swm-" or "swm-s").  KEEP IT SO:
 * never add a label that is a prefix of an existing one -- a prefix would
 * let attacker-controlled data reconstruct the longer label's input stream
 * and cross domains.
 * (screen_salt_label and disk_name_label frame only the master, no attacker
 * data, so they are doubly safe, but the rule stands for the user-, id- and
 * filename-framed labels: blob_name, data_key, blob_key.)
 */
static const char blob_name_label[] = "swmstub-blob-name";
static const char disk_name_label[] = "swm-disk-blob-name";
static const char home_name_label[] = "swm-home-blob-name";
static const char config_name_label[] = "swm-config-blob-name";
static const char share_name_label[] = "swm-share-blob-name";
static const char fw_name_label[] = "swm-fw-blob-name";
static const char gpu_name_label[] = "swm-gpu-blob-name";
static const char gpu_note_label[] = "swm-gpu-note-name";
static const char nic_name_label[] = "swm-nic-blob-name";
static const char hotplug_name_label[] = "swm-hotplug-name";
static const char kernels_name_label[] = "swm-kernel-blob-name";
static const char point_name_label[] = "swm-point-name";
static const char place_name_label[] = "swm-place-blob-name";
static const char copy_name_label[] = "swm-copy-name";
static const char anchor_name_label[] = "swm-anchor-name";
static const char fw_master_label[] = "swm-firmware-master";
static const char member_master_label[] = "swm-member-master";
static const char totp_mark_label[] = "swm-totp-mark";
static const char phrase_label[] = "swm-phrase-key";
static const char phrase_mark_label[] = "swm-phrase-mark";
static const char world_home_label[] = "swm-world-home";
static const char world_phrase_label[] = "swm-world-phrase";
/* keys_blob_name sizes its buffer by the longest name label. */
#define NAME_LABEL_MAX	sizeof(config_name_label)
_Static_assert(sizeof(blob_name_label) <= NAME_LABEL_MAX &&
    sizeof(disk_name_label) <= NAME_LABEL_MAX &&
    sizeof(home_name_label) <= NAME_LABEL_MAX &&
    sizeof(share_name_label) <= NAME_LABEL_MAX &&
    sizeof(fw_name_label) <= NAME_LABEL_MAX &&
    sizeof(gpu_name_label) <= NAME_LABEL_MAX &&
    sizeof(gpu_note_label) <= NAME_LABEL_MAX &&
    sizeof(nic_name_label) <= NAME_LABEL_MAX &&
    sizeof(hotplug_name_label) <= NAME_LABEL_MAX &&
    sizeof(kernels_name_label) <= NAME_LABEL_MAX &&
    sizeof(point_name_label) <= NAME_LABEL_MAX &&
    sizeof(place_name_label) <= NAME_LABEL_MAX &&
    sizeof(copy_name_label) <= NAME_LABEL_MAX &&
    sizeof(anchor_name_label) <= NAME_LABEL_MAX &&
    sizeof(phrase_label) <= NAME_LABEL_MAX,
    "every name label fits keys_blob_name's buffer");
static const char blob_key_label[] = "swmstub-blob-key";
static const char data_key_label[] = "swm-data-key";
static const char tt_master_label[] = "swm-tt-master";
static const char tt_dir_label[] = "swm-tt-dir";
static const char hotplug_key_label[] = "swm-hotplug-key";
#define KEYS_DERIVE_LABEL_MAX	16	/* the longest label above, NUL out */
static const char screen_salt_label[] = "swm-screen-salt";
static const char tpm_pw_label[] = "swm-tpm-password";

#define KEYS_CRED_MAX	1024	/* username + NUL + password, bounded */

/*
 * A big-endian number of n bytes (n <= 8): the boot-blob envelope's one
 * wire length and the image header's fields (see keys.h).
 */
static uint64_t
load_be(const uint8_t *in, size_t n)
{
	uint64_t	v = 0;
	size_t		i;

	for (i = 0; i < n; i++)
		v = (v << 8) | in[i];
	return (v);
}

static int
type_known(uint8_t t)
{
	return (t == KEYS_SLOT_UNUSED || t == KEYS_SLOT_PASSWORD ||
	    t == KEYS_SLOT_TPM || t == KEYS_SLOT_TPM_PASSWORD ||
	    t == KEYS_SLOT_RECOVERY_CODE);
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
 * the write path (keys_admin.c) via keys_internal.h.  With tpm, the key
 * the TPM gave back, the KEK is SHA-512(tpm_pw_label || bcrypt's key ||
 * tpm), cut to KEYS_KEK_LEN: neither the password nor the TPM alone.
 */
int
keys_slot_kek(const char *user, const char *pass, const uint8_t *salt,
    uint32_t rounds, const uint8_t *tpm, uint8_t kek[KEYS_KEK_LEN])
{
	uint8_t	cred[KEYS_CRED_MAX];
	uint8_t	mix[sizeof(tpm_pw_label) - 1 + 2 * KEYS_KEK_LEN];
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	credlen, l = sizeof(tpm_pw_label) - 1;
	int	rv;

	if (cred_build(user, pass, cred, &credlen) != 0)
		return (-1);
	rv = bcrypt_pbkdf((const char *)cred, credlen, salt, KEYS_SALT_LEN,
	    kek, KEYS_KEK_LEN, rounds);
	explicit_bzero(cred, sizeof(cred));
	if (rv != 0)
		return (-1);
	if (tpm == NULL)
		return (0);
	memcpy(mix, tpm_pw_label, l);
	memcpy(mix + l, kek, KEYS_KEK_LEN);
	memcpy(mix + l + KEYS_KEK_LEN, tpm, KEYS_KEK_LEN);
	keys_secret_hash(dg, mix, sizeof(mix));
	memcpy(kek, dg, KEYS_KEK_LEN);
	explicit_bzero(mix, sizeof(mix));
	explicit_bzero(dg, sizeof(dg));
	return (0);
}

/*
 * Zero the stack a hash ran on: keys_hash, or the phrase's SHA-256
 * (keys_phrase.c).  The block function leaves the message schedule and
 * its working words in its locals: for a message with a secret in it
 * (a master, a disk key) that is a copy of it, and the monitor hashes
 * the master all its life, so the copy would stay.  Called right after,
 * from the same frame, its array lies on the hash's freed frames
 * (bin/swmstub/rt.c stack_wipe, for bcrypt).
 * What links this must bind at load (-Wl,-z,now): a lazy binding's
 * first call of explicit_bzero runs the resolver below this frame, and
 * it saves the vector registers there, the master in them from memcpy,
 * where no wipe reaches.
 */
#define HASH_WIPE_SPAN	4096

void __attribute__((noinline))
keys_stack_wipe(void)
{
	uint8_t	buf[HASH_WIPE_SPAN];

	explicit_bzero(buf, sizeof(buf));
}

/* SHA-512 of a message with a secret in it: keys_hash, then the wipe. */
void __attribute__((noinline))
keys_secret_hash(uint8_t dg[KEYS_HASH_LEN], const uint8_t *m, size_t n)
{
	keys_hash(dg, m, n);
	keys_stack_wipe();
}

void
keys_hash(uint8_t out[KEYS_HASH_LEN], const void *m, size_t n)
{
	SHA2_CTX	c;

	SHA512Init(&c);
	SHA512Update(&c, m, n);
	SHA512Final(out, &c);
}

/*
 * SHA-512(master || label), or with a user SHA-512(master || label ||
 * le64(ulen) || user), into dg.  The le64 frames the user as in
 * keys_blob_key.  0, or -1 when the user is longer than
 * KEYS_WORLD_USER_MAX.
 */
static int
name_hash(const uint8_t master[KEYS_MASTER_LEN], const char *label,
    const char *user, uint8_t dg[KEYS_HASH_LEN])
{
	uint8_t	buf[KEYS_MASTER_LEN + NAME_LABEL_MAX + 8 +
		    KEYS_WORLD_USER_MAX];
	size_t	llen = strlen(label), ulen = 0, n = 0;

	if (user != NULL && (ulen = strlen(user)) > KEYS_WORLD_USER_MAX)
		return (-1);
	memcpy(buf + n, master, KEYS_MASTER_LEN);
	n += KEYS_MASTER_LEN;
	memcpy(buf + n, label, llen);
	n += llen;
	if (user != NULL) {
		le_put64(buf + n, (uint64_t)ulen);
		n += 8;
		memcpy(buf + n, user, ulen);
		n += ulen;
	}
	keys_secret_hash(dg, buf, n);
	explicit_bzero(buf, sizeof(buf));	/* held the master */
	return (0);
}

/* The first len / 2 bytes of dg in hex, NUL-terminated, into out. */
static void
name_hex(const uint8_t *dg, size_t len, char *out)
{
	static const char	hex[] = "0123456789abcdef";
	size_t			i;

	for (i = 0; i < len / 2; i++) {
		out[2 * i] = hex[dg[i] >> 4];
		out[2 * i + 1] = hex[dg[i] & 0x0f];
	}
	out[len] = '\0';
}

int
keys_blob_name(const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, char out[KEYS_BLOB_NAME_LEN + 1])
{
	uint8_t			dg[KEYS_HASH_LEN];
	const char		*label;

	out[0] = '\0';
	/*
	 * disk: name = SHA-512(master || label)[:8] -- one per master, so
	 * both slots of an A/B world share it.  boot: name = SHA-512(master ||
	 * label || le64(ulen) || user)[:8] -- the typed username picks the
	 * slot's image.  config: the same, under its own label -- each
	 * slot has its own config.  gpu and its note: the same, the GPU's
	 * identity as the user, so a record names one GPU in one world; a
	 * NIC's measurement the same, under its own label.  The le64
	 * frames the user as in keys_blob_key.
	 * The master is a uniform secret, so a hash suffices.
	 */
	if (kind == KEYS_BLOB_DISK || kind == KEYS_BLOB_HOME ||
	    kind == KEYS_BLOB_SHARE || kind == KEYS_BLOB_FIRMWARE ||
	    kind == KEYS_BLOB_KERNELS || kind == KEYS_BLOB_PLACE) {
		if (kind == KEYS_BLOB_DISK)
			label = disk_name_label;
		else if (kind == KEYS_BLOB_HOME)
			label = home_name_label;
		else if (kind == KEYS_BLOB_SHARE)
			label = share_name_label;
		else if (kind == KEYS_BLOB_KERNELS)
			label = kernels_name_label;
		else if (kind == KEYS_BLOB_PLACE)
			label = place_name_label;
		else
			label = fw_name_label;
		if (user != NULL)
			return (-1);
	} else if (kind == KEYS_BLOB_BOOT || kind == KEYS_BLOB_CONFIG ||
	    kind == KEYS_BLOB_GPU || kind == KEYS_BLOB_GPU_NOTE ||
	    kind == KEYS_BLOB_NIC || kind == KEYS_BLOB_HOTPLUG) {
		label = kind == KEYS_BLOB_BOOT ? blob_name_label :
		    kind == KEYS_BLOB_CONFIG ? config_name_label :
		    kind == KEYS_BLOB_GPU ? gpu_name_label :
		    kind == KEYS_BLOB_NIC ? nic_name_label :
		    kind == KEYS_BLOB_HOTPLUG ? hotplug_name_label :
		    gpu_note_label;
		if (user == NULL)
			return (-1);
	} else {
		return (-1);
	}
	if (name_hash(master, label, user, dg) != 0)
		return (-1);
	name_hex(dg, KEYS_BLOB_NAME_LEN, out);
	explicit_bzero(dg, sizeof(dg));		/* derived from the master */
	return (0);
}

int
keys_point_name(const uint8_t master[KEYS_MASTER_LEN], const char *label,
    const char *hour, char out[KEYS_POINT_NAME_LEN + 1])
{
	char	user[KEYS_WORLD_USER_MAX + 1];
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	llen, hlen, i;
	int	rv;

	out[0] = '\0';
	/*
	 * name = SHA-512(master || label || le64(ulen) || "<label> <hour>")
	 * [:16]: an image's length, so a point's name looks like one.  The
	 * space cannot be in a label (session_image_label_valid), so no two
	 * label and hour pairs make one user.
	 */
	if (label == NULL || hour == NULL || (llen = strlen(label)) == 0 ||
	    (hlen = strlen(hour)) == 0 || llen + 1 + hlen > KEYS_WORLD_USER_MAX)
		return (-1);
	for (i = 0; i < llen; i++)
		if (label[i] == ' ')
			return (-1);
	memcpy(user, label, llen);
	user[llen] = ' ';
	memcpy(user + llen + 1, hour, hlen + 1);
	rv = name_hash(master, point_name_label, user, dg);
	explicit_bzero(user, sizeof(user));
	if (rv != 0)
		return (-1);
	name_hex(dg, KEYS_POINT_NAME_LEN, out);
	explicit_bzero(dg, sizeof(dg));		/* derived from the master */
	return (0);
}

int
keys_anchor_name(const uint8_t master[KEYS_MASTER_LEN], const char *label,
    char out[KEYS_POINT_NAME_LEN + 1])
{
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	i, llen;

	/* name = SHA-512(master || label || le64(llen) || label)[:16]. */
	out[0] = '\0';
	if (label == NULL || (llen = strlen(label)) == 0 ||
	    llen > KEYS_WORLD_USER_MAX)
		return (-1);
	for (i = 0; i < llen; i++)
		if (label[i] == ' ')
			return (-1);
	if (name_hash(master, anchor_name_label, label, dg) != 0)
		return (-1);
	name_hex(dg, KEYS_POINT_NAME_LEN, out);
	explicit_bzero(dg, sizeof(dg));		/* derived from the master */
	return (0);
}

int
keys_copy_name(const uint8_t names[KEYS_MASTER_LEN], const char *hour,
    char out[KEYS_COPY_NAME_LEN + 1])
{
	uint8_t	dg[KEYS_HASH_LEN];

	/* name = SHA-512(names || label || le64(hlen) || hour)[:16]. */
	out[0] = '\0';
	if (hour == NULL || hour[0] == '\0' ||
	    name_hash(names, copy_name_label, hour, dg) != 0)
		return (-1);
	name_hex(dg, KEYS_COPY_NAME_LEN, out);
	explicit_bzero(dg, sizeof(dg));		/* derived from the key */
	return (0);
}

/*
 * The longest name a blob is sealed for: a blob's, or a copy's manifest
 * (keys_copy_name), the longer.
 */
#define BLOB_KEY_NAME_MAX	KEYS_COPY_NAME_LEN
_Static_assert(BLOB_KEY_NAME_MAX >= KEYS_BLOB_NAME_LEN,
    "a blob's name does not fit its key's hash");

int
keys_blob_key(const uint8_t master[KEYS_MASTER_LEN], const char *filename,
    const uint8_t *salt, size_t saltlen, uint8_t key_out[KEYS_KEK_LEN])
{
	uint8_t	buf[KEYS_MASTER_LEN + sizeof(blob_key_label) + 8 +
		    BLOB_KEY_NAME_MAX + KEYS_SALT_LEN];
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	llen = sizeof(blob_key_label) - 1;
	size_t	flen = strlen(filename);
	size_t	n = 0;

	/*
	 * key = SHA-512(master || label || le64(flen) || filename || salt).
	 * The le64 length frames the variable-length filename so no two
	 * distinct (filename, salt) pairs can share a hash input by shifting
	 * the boundary between them.  Each field is bounded by sizeof(buf)
	 * first, so the sum below cannot overflow size_t.
	 */
	if (flen > sizeof(buf) || saltlen > sizeof(buf) ||
	    KEYS_MASTER_LEN + llen + 8 + flen + saltlen > sizeof(buf))
		return (-1);
	memcpy(buf + n, master, KEYS_MASTER_LEN);
	n += KEYS_MASTER_LEN;
	memcpy(buf + n, blob_key_label, llen);
	n += llen;
	le_put64(buf + n, (uint64_t)flen);
	n += 8;
	memcpy(buf + n, filename, flen);
	n += flen;
	memcpy(buf + n, salt, saltlen);
	n += saltlen;
	keys_secret_hash(dg, buf, n);
	memcpy(key_out, dg, KEYS_KEK_LEN);
	explicit_bzero(buf, sizeof(buf));	/* held the master */
	explicit_bzero(dg, sizeof(dg));		/* held the derived key */
	return (0);
}

/*
 * SHA-512(master || label || le64(idlen) || id), the first outlen bytes:
 * keys_data_key's, keys_tt_master's and keys_tt_dir's, each under its own
 * label.
 */
static int
keys_derive(const uint8_t master[KEYS_MASTER_LEN], const char *label,
    size_t llen, const char *id, uint8_t *key_out, size_t outlen)
{
	uint8_t	buf[KEYS_MASTER_LEN + KEYS_DERIVE_LABEL_MAX + 8 +
		    KEYS_DATA_ID_MAX];
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	idlen;
	size_t	n = 0;

	/*
	 * key = SHA-512(master || label || le64(idlen) || id).  A data key is
	 * the FULL 64-byte digest, so it is strong enough as a raw aes-256-xts
	 * key (plain dm-crypt) or a LUKS key-file (see keys.h).  Mirrors
	 * keys_blob_key's framing (the le64 length pins the boundary so no two
	 * ids can share an input) but has no salt: this key is stable for the
	 * image's life and is high-entropy key material, not a password.  The
	 * labels differ from blob_name/blob_key's and from each other, so no
	 * two master-derived values alias.  A NULL/empty id is a caller bug (a
	 * session with no name) and refused, not turned into a valid key.
	 */
	if (id == NULL)
		return (-1);
	idlen = strlen(id);
	/*
	 * idlen is bounded here to a small constant, so the sum below cannot wrap
	 * and (unlike keys_blob_key, where flen/saltlen are bounded only by the
	 * buffer) the second clause is defensive parity only -- kept so a future
	 * change to KEYS_DATA_ID_MAX vs the buffer cannot silently overrun.
	 */
	if (idlen == 0 || idlen > KEYS_DATA_ID_MAX ||
	    llen > KEYS_DERIVE_LABEL_MAX || outlen > sizeof(dg) ||
	    KEYS_MASTER_LEN + llen + 8 + idlen > sizeof(buf))
		return (-1);
	memcpy(buf + n, master, KEYS_MASTER_LEN);
	n += KEYS_MASTER_LEN;
	memcpy(buf + n, label, llen);
	n += llen;
	le_put64(buf + n, (uint64_t)idlen);
	n += 8;
	memcpy(buf + n, id, idlen);
	n += idlen;
	keys_secret_hash(dg, buf, n);
	memcpy(key_out, dg, outlen);
	explicit_bzero(buf, sizeof(buf));	/* held the master */
	explicit_bzero(dg, sizeof(dg));		/* held the derived key */
	return (0);
}

int
keys_data_key(const uint8_t master[KEYS_MASTER_LEN], const char *id,
    uint8_t key_out[KEYS_DATA_KEY_LEN])
{
	return (keys_derive(master, data_key_label, sizeof(data_key_label) - 1,
	    id, key_out, KEYS_DATA_KEY_LEN));
}

int
keys_hotplug_key(const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t id[KEYS_HOTPLUG_ID_LEN], uint8_t key[KEYS_DATA_KEY_LEN])
{
	char	hex[2 * KEYS_HOTPLUG_ID_LEN + 1];

	name_hex(id, 2 * KEYS_HOTPLUG_ID_LEN, hex);
	return (keys_derive(master, hotplug_key_label,
	    sizeof(hotplug_key_label) - 1, hex, key, KEYS_DATA_KEY_LEN));
}

int
keys_hotplug_name(const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t id[KEYS_HOTPLUG_ID_LEN], char out[KEYS_BLOB_NAME_LEN + 1])
{
	char	hex[2 * KEYS_HOTPLUG_ID_LEN + 1];

	name_hex(id, 2 * KEYS_HOTPLUG_ID_LEN, hex);
	return (keys_blob_name(master, KEYS_BLOB_HOTPLUG, hex, out));
}

int
keys_tt_master(const uint8_t master[KEYS_MASTER_LEN], const char *dir,
    uint8_t out[KEYS_MASTER_LEN])
{
	return (keys_derive(master, tt_master_label, sizeof(tt_master_label) -
	    1, dir, out, KEYS_MASTER_LEN));
}

void
keys_phrase_key(const uint8_t master[KEYS_MASTER_LEN],
    uint8_t key[KEYS_PHRASE_KEY_LEN])
{
	uint8_t	dg[KEYS_HASH_LEN];

	/* SHA-512(master || label): one key a master, no id. */
	(void)name_hash(master, phrase_label, NULL, dg);
	memcpy(key, dg, KEYS_PHRASE_KEY_LEN);
	explicit_bzero(dg, sizeof(dg));
}

void
keys_phrase_mark(const uint8_t master[KEYS_MASTER_LEN],
    const struct keys_wrap *kw, uint8_t mark[KEYS_PHRASE_MARK_LEN])
{
	uint8_t		buf[KEYS_MASTER_LEN + sizeof(phrase_mark_label) - 1 +
			    KEYS_MAX_SLOTS * KEYS_SALT_LEN];
	uint8_t		dg[KEYS_HASH_LEN];
	size_t		n = 0;
	unsigned int	i;

	/* SHA-512(master || label || each D slot's salt). */
	memcpy(buf, master, KEYS_MASTER_LEN);
	n += KEYS_MASTER_LEN;
	memcpy(buf + n, phrase_mark_label, sizeof(phrase_mark_label) - 1);
	n += sizeof(phrase_mark_label) - 1;
	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++)
		if (kw->slot[i].type == KEYS_SLOT_TPM_PASSWORD) {
			memcpy(buf + n, kw->slot[i].salt, KEYS_SALT_LEN);
			n += KEYS_SALT_LEN;
		}
	keys_secret_hash(dg, buf, n);
	memcpy(mark, dg, KEYS_PHRASE_MARK_LEN);
	explicit_bzero(buf, sizeof(buf));	/* held the master */
	explicit_bzero(dg, sizeof(dg));
}

void
keys_world_home_key(const uint8_t home[KEYS_HOME_KEY_LEN],
    uint8_t key[KEYS_MASTER_LEN])
{
	uint8_t	buf[sizeof(world_home_label) - 1 + KEYS_HOME_KEY_LEN];
	uint8_t	dg[KEYS_HASH_LEN];

	/* SHA-512(label || home key): the home key is 64 bytes, not a master. */
	memcpy(buf, world_home_label, sizeof(world_home_label) - 1);
	memcpy(buf + sizeof(world_home_label) - 1, home, KEYS_HOME_KEY_LEN);
	keys_secret_hash(dg, buf, sizeof(buf));
	memcpy(key, dg, KEYS_MASTER_LEN);
	explicit_bzero(buf, sizeof(buf));
	explicit_bzero(dg, sizeof(dg));
}

void
keys_world_phrase_key(const uint8_t phrase[KEYS_PHRASE_KEY_LEN],
    uint8_t key[KEYS_MASTER_LEN])
{
	uint8_t	buf[sizeof(world_phrase_label) - 1 +
		    KEYS_PHRASE_KEY_LEN];
	uint8_t	dg[KEYS_HASH_LEN];

	/* SHA-512(label || phrase's key): 16 bytes, a master's 32 from it. */
	memcpy(buf, world_phrase_label, sizeof(world_phrase_label) - 1);
	memcpy(buf + sizeof(world_phrase_label) - 1, phrase,
	    KEYS_PHRASE_KEY_LEN);
	keys_secret_hash(dg, buf, sizeof(buf));
	memcpy(key, dg, KEYS_MASTER_LEN);
	explicit_bzero(buf, sizeof(buf));
	explicit_bzero(dg, sizeof(dg));
}

int
keys_tt_dir(const uint8_t master[KEYS_MASTER_LEN], const char *session,
    char out[KEYS_TT_DIR_LEN + 1])
{
	uint8_t	dg[KEYS_TT_DIR_LEN / 2];
	size_t	i;
	int	rv;

	out[0] = '\0';
	/* The stub links this file: its libc has no strchr. */
	for (i = 0; session != NULL && session[i] != '\0'; i++)
		if (session[i] == '/')
			return (-1);
	rv = keys_derive(master, tt_dir_label, sizeof(tt_dir_label) - 1,
	    session, dg, sizeof(dg));
	if (rv == 0)
		name_hex(dg, KEYS_TT_DIR_LEN, out);
	explicit_bzero(dg, sizeof(dg));		/* derived from the master */
	return (rv);
}

int
keys_screen_hash(const uint8_t master[KEYS_MASTER_LEN], const char *pass,
    uint8_t out[KEYS_SCREEN_HASH_LEN])
{
	uint8_t	sbuf[KEYS_MASTER_LEN + sizeof(screen_salt_label)];
	uint8_t	dg[KEYS_HASH_LEN];
	uint8_t	salt[KEYS_SALT_LEN];
	size_t	llen = sizeof(screen_salt_label) - 1;
	size_t	plen;
	int	rv;

	/*
	 * The screen-unlock verifier: a salted bcrypt password hash, the
	 * same slow KDF as the slot KEK.  The salt is derived
	 * deterministically from the master under a distinct label
	 * (SHA-512(master || "swm-screen-salt")[:KEYS_SALT_LEN]) -- so no RNG is
	 * needed (the stub has none), no salt travels (dom0 re-derives it from
	 * the master it holds), and the salt is unique per world and shared with
	 * no other domain.  bcrypt makes it slow, so the human password stays
	 * hard to crack even if both this hash and the master were to leak.
	 */
	if (pass == NULL)
		return (-1);
	plen = strlen(pass);
	if (plen == 0 || plen > KEYS_SCREEN_PASS_MAX)
		return (-1);
	memcpy(sbuf, master, KEYS_MASTER_LEN);
	memcpy(sbuf + KEYS_MASTER_LEN, screen_salt_label, llen);
	keys_secret_hash(dg, sbuf, KEYS_MASTER_LEN + llen);
	memcpy(salt, dg, KEYS_SALT_LEN);
	rv = bcrypt_pbkdf(pass, plen, salt, KEYS_SALT_LEN, out,
	    KEYS_SCREEN_HASH_LEN, KEYS_DEFAULT_ROUNDS);
	explicit_bzero(sbuf, sizeof(sbuf));	/* held the master */
	explicit_bzero(dg, sizeof(dg));
	explicit_bzero(salt, sizeof(salt));
	return (rv == 0 ? 0 : -1);
}

int
keys_screen_verify(const uint8_t master[KEYS_MASTER_LEN], const char *pass,
    const uint8_t hash[KEYS_SCREEN_HASH_LEN])
{
	uint8_t	got[KEYS_SCREEN_HASH_LEN];
	int	rv;

	if (keys_screen_hash(master, pass, got) != 0)
		return (-1);
	/* crypto_verify_32: constant-time, 0 == equal. */
	rv = crypto_verify_32(got, hash);
	explicit_bzero(got, sizeof(got));
	return (rv);
}

int
keys_handoff_build(const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t screen_hash[KEYS_SCREEN_HASH_LEN],
    const uint8_t disk_key[KEYS_DISK_KEY_LEN],
    const uint8_t *home_key, uint8_t buf[KEYS_HANDOFF_LEN])
{
	uint8_t	*p;

	if (master == NULL || screen_hash == NULL || disk_key == NULL ||
	    buf == NULL)
		return (-1);
	le_put32(buf, KEYS_HANDOFF_MAGIC);
	le_put32(buf + 4, KEYS_HANDOFF_VERSION);
	le_put32(buf + KEYS_HANDOFF_OFF_FLAGS,
	    home_key != NULL ? KEYS_HANDOFF_HOME : 0);
	p = buf + KEYS_HANDOFF_OFF_MASTER;
	memcpy(p, master, KEYS_MASTER_LEN);
	p += KEYS_MASTER_LEN;
	memcpy(p, screen_hash, KEYS_SCREEN_HASH_LEN);
	p += KEYS_SCREEN_HASH_LEN;
	memcpy(p, disk_key, KEYS_DISK_KEY_LEN);
	p += KEYS_DISK_KEY_LEN;
	if (home_key != NULL)
		memcpy(p, home_key, KEYS_HOME_KEY_LEN);
	else
		memset(p, 0, KEYS_HOME_KEY_LEN);
	return (0);
}

/* One newc header field: v as 8 upper-case hex digits. */
static uint8_t *
cpio_hex8(uint8_t *p, uint32_t v)
{
	static const char	hex[] = "0123456789ABCDEF";
	int			i;

	for (i = 7; i >= 0; i--) {
		p[i] = (uint8_t)hex[v & 0xf];
		v >>= 4;
	}
	return (p + 8);
}

/*
 * One newc entry header plus its NUL-terminated name, zero-padded to 4.
 * Fields: ino, mode, uid, gid, nlink, mtime, filesize, devmajor, devminor,
 * rdevmajor, rdevminor, namesize, check.  Returns the end of the padding.
 */
static uint8_t *
cpio_entry(uint8_t *start, uint32_t ino, uint32_t mode, uint32_t filesize,
    const char *name, size_t namesize)
{
	size_t	 len = KEYS_CPIO_HDR_LEN + namesize;
	uint8_t	*p;

	memset(start, 0, KEYS_CPIO_ALIGN(len));
	memcpy(start, "070701", 6);
	p = cpio_hex8(start + 6, ino);
	p = cpio_hex8(p, mode);
	p = cpio_hex8(p, 0);		/* uid */
	p = cpio_hex8(p, 0);		/* gid */
	p = cpio_hex8(p, 1);		/* nlink: 1, never a hard link */
	p = cpio_hex8(p, 0);		/* mtime */
	p = cpio_hex8(p, filesize);
	p = cpio_hex8(p, 0);		/* devmajor */
	p = cpio_hex8(p, 0);		/* devminor */
	p = cpio_hex8(p, 0);		/* rdevmajor */
	p = cpio_hex8(p, 0);		/* rdevminor */
	p = cpio_hex8(p, (uint32_t)namesize);
	p = cpio_hex8(p, 0);		/* check: none in 070701 */
	memcpy(p, name, namesize);
	return (start + KEYS_CPIO_ALIGN(len));
}

/* Zero the pad after len bytes of file data at p; the next entry. */
static uint8_t *
cpio_pad(uint8_t *p, size_t len)
{
	memset(p + len, 0, KEYS_CPIO_ALIGN(len) - len);
	return (p + KEYS_CPIO_ALIGN(len));
}

int
keys_handoff_cpio(const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t screen_hash[KEYS_SCREEN_HASH_LEN],
    const uint8_t disk_key[KEYS_DISK_KEY_LEN],
    const uint8_t *home_key, uint8_t out[KEYS_HANDOFF_CPIO_LEN])
{
	uint8_t	*p;

	/*
	 * The handoff as an initrd: one regular file, 0400 root, then
	 * the trailer.  The payload is built in place, so the master exists
	 * only in out.  The kernel unpacks it into the rootfs root.
	 */
	if (master == NULL || screen_hash == NULL || disk_key == NULL ||
	    out == NULL)
		return (-1);
	p = cpio_entry(out, 1, 0100400, KEYS_HANDOFF_LEN, KEYS_HANDOFF_FILE,
	    sizeof(KEYS_HANDOFF_FILE));
	if (keys_handoff_build(master, screen_hash, disk_key, home_key,
	    p) != 0) {
		explicit_bzero(out, KEYS_HANDOFF_CPIO_LEN);
		return (-1);
	}
	p = cpio_pad(p, KEYS_HANDOFF_LEN);
	(void)cpio_entry(p, 0, 0, 0, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER));
	return (0);
}

int
keys_rootkey_cpio(const uint8_t disk_key[KEYS_DISK_KEY_LEN],
    uint8_t out[KEYS_ROOTKEY_CPIO_LEN])
{
	uint8_t	*p;

	if (disk_key == NULL || out == NULL)
		return (-1);
	p = cpio_entry(out, 1, 0100400, KEYS_DISK_KEY_LEN, KEYS_ROOTKEY_FILE,
	    sizeof(KEYS_ROOTKEY_FILE));
	memcpy(p, disk_key, KEYS_DISK_KEY_LEN);
	p = cpio_pad(p, KEYS_DISK_KEY_LEN);
	(void)cpio_entry(p, 0, 0, 0, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER));
	return (0);
}

/*
 * A hostname: '.'-separated labels, each 1 or more of [A-Za-z0-9-],
 * starting and ending alnum -- no empty label, no leading or trailing '-'
 * or '.'.
 */
static int
host_ok(const uint8_t *s, size_t len)
{
	size_t	i, start = 0;
	int	alnum;

	if (len == 0)
		return (0);
	for (i = 0; i <= len; i++) {
		if (i == len || s[i] == '.') {
			if (i == start || s[start] == '-' || s[i - 1] == '-')
				return (0);
			start = i + 1;
			continue;
		}
		alnum = (s[i] >= 'a' && s[i] <= 'z') ||
		    (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9');
		if (!alnum && s[i] != '-')
			return (0);
	}
	return (1);
}

/*
 * Each file within its cap; conf not empty, text with no NUL; the host;
 * the boot digest exactly its length, binary.
 */
static int
config_ok(const struct keys_config *c)
{
	static const size_t	max[KEYS_CONFIG_NFILES] = {
		KEYS_CONFIG_CONF_MAX, KEYS_CONFIG_FSTAB_MAX,
		KEYS_CONFIG_HOST_MAX };
	size_t			j;
	int			i;

	if (c == NULL || c->len[KEYS_CONFIG_CONF] == 0 ||
	    c->len[KEYS_CONFIG_BOOT] != KEYS_CONFIG_BOOT_LEN ||
	    c->f[KEYS_CONFIG_BOOT] == NULL ||
	    (c->len[KEYS_CONFIG_FW] != 0 &&
	    (c->len[KEYS_CONFIG_FW] != KEYS_CONFIG_FW_LEN ||
	    c->f[KEYS_CONFIG_FW] == NULL)))
		return (0);
	for (i = 0; i < KEYS_CONFIG_NFILES; i++) {
		if (c->len[i] > max[i] || (c->len[i] > 0 && c->f[i] == NULL))
			return (0);
		for (j = 0; j < c->len[i]; j++)
			if (c->f[i][j] == '\0')
				return (0);
	}
	return (host_ok(c->f[KEYS_CONFIG_HOST], c->len[KEYS_CONFIG_HOST]));
}

size_t
keys_config_build(const struct keys_config *c, uint8_t *out, size_t outcap)
{
	size_t	need = 0, n = 0;
	int	i, nf;

	if (!config_ok(c) || out == NULL)
		return (0);
	/* The firmware's frame only when it is there (KEYS_CONFIG_FW). */
	nf = c->len[KEYS_CONFIG_FW] > 0 ? KEYS_CONFIG_NFIELDS : KEYS_CONFIG_FW;
	for (i = 0; i < nf; i++)
		need += 4 + c->len[i];
	if (outcap < need)
		return (0);
	for (i = 0; i < nf; i++) {
		le_put32(out + n, (uint32_t)c->len[i]);
		n += 4;
		if (c->len[i] > 0)
			memcpy(out + n, c->f[i], c->len[i]);
		n += c->len[i];
	}
	return (n);
}

int
keys_config_parse(const uint8_t *pt, size_t len, struct keys_config *c)
{
	size_t	n = 0, l;
	int	i;

	if (c == NULL)
		return (-1);
	memset(c, 0, sizeof(*c));
	if (pt == NULL)
		return (-1);
	for (i = 0; i < KEYS_CONFIG_NFIELDS; i++) {
		/* A config with no firmware ends after the boot digest. */
		if (i == KEYS_CONFIG_FW && n == len)
			break;
		if (len - n < 4)
			goto bad;
		l = le_get32(pt + n);
		n += 4;
		if (l > len - n || (i == KEYS_CONFIG_FW && l == 0))
			goto bad;
		c->f[i] = pt + n;
		c->len[i] = l;
		n += l;
	}
	if (n != len || !config_ok(c))
		goto bad;
	return (0);
bad:
	memset(c, 0, sizeof(*c));
	return (-1);
}

/*
 * The GUID at g as text, the kernel's way (%pUl): its first three fields
 * little-endian, the last two in byte order, lower-case hex, then "\n".
 */
static void
guid_text(const uint8_t g[KEYS_GPT_GUID_LEN],
    uint8_t out[KEYS_CONFIG_PART_LEN])
{
	static const char	 hex[] = "0123456789abcdef";
	static const uint8_t	 order[KEYS_GPT_GUID_LEN] = { 3, 2, 1, 0,
				    5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
	size_t			 i, n = 0;

	for (i = 0; i < KEYS_GPT_GUID_LEN; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10)
			out[n++] = '-';
		out[n++] = (uint8_t)hex[g[order[i]] >> 4];
		out[n++] = (uint8_t)hex[g[order[i]] & 0xf];
	}
	out[n] = '\n';
}

size_t
keys_config_cpio(const struct keys_config *c, const uint8_t *part,
    uint8_t *out, size_t outcap)
{
	static const char *const	 dirs[2] = { KEYS_CONFIG_ETC_DIR,
					    KEYS_CONFIG_CONF_DIR };
	static const char *const	 names[KEYS_CONFIG_NFILES] = {
					    KEYS_CONFIG_CONF_FILE,
					    KEYS_CONFIG_FSTAB_FILE,
					    KEYS_CONFIG_HOST_FILE };
	size_t				 need = 0;
	uint8_t				*p = out;
	int				 i;

	if (!config_ok(c) || out == NULL)
		return (0);
	for (i = 0; i < 2; i++)
		need += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + strlen(dirs[i]) + 1);
	for (i = 0; i < KEYS_CONFIG_NFILES; i++)
		need += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + strlen(names[i]) +
		    1) + KEYS_CPIO_ALIGN(c->len[i]);
	if (part != NULL)
		need += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN +
		    sizeof(KEYS_CONFIG_PART_FILE)) +
		    KEYS_CPIO_ALIGN((size_t)KEYS_CONFIG_PART_LEN);
	need += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CPIO_TRAILER));
	if (outcap < need)
		return (0);
	/*
	 * The two directories, root, 0755; then the three files, regular,
	 * root-owned, 0644 -- not the boot digest.  Then the boot partition,
	 * the stub's own, when it gave one.  Never a stored archive.
	 */
	for (i = 0; i < 2; i++)
		p = cpio_entry(p, (uint32_t)(2 + i), 040755, 0, dirs[i],
		    strlen(dirs[i]) + 1);
	for (i = 0; i < KEYS_CONFIG_NFILES; i++) {
		p = cpio_entry(p, (uint32_t)(4 + i), 0100644,
		    (uint32_t)c->len[i], names[i], strlen(names[i]) + 1);
		if (c->len[i] > 0)
			memcpy(p, c->f[i], c->len[i]);
		p = cpio_pad(p, c->len[i]);
	}
	if (part != NULL) {
		p = cpio_entry(p, 4 + KEYS_CONFIG_NFILES, 0100644,
		    KEYS_CONFIG_PART_LEN, KEYS_CONFIG_PART_FILE,
		    sizeof(KEYS_CONFIG_PART_FILE));
		guid_text(part, p);
		p = cpio_pad(p, KEYS_CONFIG_PART_LEN);
	}
	p = cpio_entry(p, 0, 0, 0, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER));
	return ((size_t)(p - out));
}

/*
 * A key every world reaches, from the disk key: SHA-512(disk key || label
 * || extra), its first KEYS_MASTER_LEN bytes.  The label is its use's own,
 * so no two collide.
 */
#define DISK_LABEL_MAX	32
_Static_assert(sizeof(fw_master_label) <= DISK_LABEL_MAX &&
    sizeof(member_master_label) <= DISK_LABEL_MAX, "a disk label too long");

static void
disk_master(const uint8_t disk[KEYS_DISK_KEY_LEN], const char *label,
    const uint8_t *extra, size_t extralen, uint8_t out[KEYS_MASTER_LEN])
{
	uint8_t	buf[KEYS_DISK_KEY_LEN + DISK_LABEL_MAX + KEYS_HASH_LEN];
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	n = 0, ll = strlen(label);

	memcpy(buf, disk, KEYS_DISK_KEY_LEN);
	n += KEYS_DISK_KEY_LEN;
	memcpy(buf + n, label, ll);
	n += ll;
	if (extralen > 0)
		memcpy(buf + n, extra, extralen);
	n += extralen;
	keys_secret_hash(dg, buf, n);
	memcpy(out, dg, KEYS_MASTER_LEN);
	explicit_bzero(buf, sizeof(buf));	/* held the disk key */
	explicit_bzero(dg, sizeof(dg));
}

_Static_assert(KEYS_CONFIG_FW_LEN <= KEYS_HASH_LEN,
    "a firmware digest too long");

void
keys_firmware_master(const uint8_t disk[KEYS_DISK_KEY_LEN],
    const uint8_t fw[KEYS_CONFIG_FW_LEN], uint8_t out[KEYS_MASTER_LEN])
{
	disk_master(disk, fw_master_label, fw, KEYS_CONFIG_FW_LEN, out);
}

void
keys_member_master(const uint8_t disk[KEYS_DISK_KEY_LEN],
    uint8_t out[KEYS_MASTER_LEN])
{
	disk_master(disk, member_master_label, NULL, 0, out);
}

/*
 * The TOTP mark's MAC: SHA-512(disk key || label || id || on || seal)'s
 * first KEYS_TOTP_MARK_MAC_LEN bytes.  The message is one length always,
 * so the prefix key is a MAC (no extension); the disk key is a uniform
 * secret.
 */
static void
totp_mark_mac(const struct keys_wrap *kw,
    const uint8_t disk[KEYS_DISK_KEY_LEN], uint8_t mac[KEYS_TOTP_MARK_MAC_LEN])
{
	uint8_t	buf[KEYS_DISK_KEY_LEN + sizeof(totp_mark_label) +
		    KEYS_ID_LEN + 1 + KEYS_HASH_LEN];
	uint8_t	dg[KEYS_HASH_LEN];
	size_t	n = 0;

	memcpy(buf, disk, KEYS_DISK_KEY_LEN);
	n += KEYS_DISK_KEY_LEN;
	memcpy(buf + n, totp_mark_label, sizeof(totp_mark_label) - 1);
	n += sizeof(totp_mark_label) - 1;
	memcpy(buf + n, kw->id, KEYS_ID_LEN);
	n += KEYS_ID_LEN;
	buf[n++] = kw->totp.on;
	memcpy(buf + n, kw->totp.seal, KEYS_HASH_LEN);
	n += KEYS_HASH_LEN;
	keys_secret_hash(dg, buf, n);
	memcpy(mac, dg, KEYS_TOTP_MARK_MAC_LEN);
	explicit_bzero(buf, sizeof(buf));	/* held the disk key */
	explicit_bzero(dg, sizeof(dg));
}

void
keys_totp_mark(struct keys_wrap *kw, const uint8_t disk[KEYS_DISK_KEY_LEN],
    int on, const uint8_t *seal)
{
	kw->totp.present = 1;
	kw->totp.on = on != 0 && seal != NULL;
	if (kw->totp.on)
		memcpy(kw->totp.seal, seal, KEYS_HASH_LEN);
	else
		memset(kw->totp.seal, 0, KEYS_HASH_LEN);
	totp_mark_mac(kw, disk, kw->totp.mac);
}

int
keys_totp_mark_check(const struct keys_wrap *kw,
    const uint8_t disk[KEYS_DISK_KEY_LEN], const uint8_t *seal)
{
	uint8_t	mac[KEYS_TOTP_MARK_MAC_LEN];
	int	bad;

	totp_mark_mac(kw, disk, mac);
	/* crypto_verify_32: constant-time, 0 == equal. */
	bad = crypto_verify_32(mac, kw->totp.mac) != 0;
	explicit_bzero(mac, sizeof(mac));
	if (bad)
		return (-1);
	if (!kw->totp.on)
		return (seal == NULL ? 0 : -1);
	/* The seal's digest is public: a file on the ESP. */
	if (seal == NULL || memcmp(seal, kw->totp.seal, KEYS_HASH_LEN) != 0)
		return (-1);
	return (1);
}

/* A firmware name: one of the microcode files, or under lib/firmware/. */
static int
fw_name_ok(const uint8_t *n, size_t len)
{
	size_t	dl = sizeof(KEYS_FIRMWARE_DIR) - 1, i, c = 0;

	if (len == sizeof(KEYS_FIRMWARE_UCODE_INTEL) - 1 &&
	    memcmp(n, KEYS_FIRMWARE_UCODE_INTEL, len) == 0)
		return (1);
	if (len == sizeof(KEYS_FIRMWARE_UCODE_AMD) - 1 &&
	    memcmp(n, KEYS_FIRMWARE_UCODE_AMD, len) == 0)
		return (1);
	if (len <= dl || len > KEYS_FIRMWARE_NAME_MAX ||
	    memcmp(n, KEYS_FIRMWARE_DIR, dl) != 0)
		return (0);
	/* Components after the directory: [A-Za-z0-9._+-]+, not . or .. */
	for (i = dl; i <= len; i++) {
		if (i == len || n[i] == '/') {
			if (c == 0 || (c == 1 && n[i - 1] == '.') ||
			    (c == 2 && n[i - 1] == '.' && n[i - 2] == '.'))
				return (0);
			c = 0;
			continue;
		}
		if (!((n[i] >= 'a' && n[i] <= 'z') ||
		    (n[i] >= 'A' && n[i] <= 'Z') ||
		    (n[i] >= '0' && n[i] <= '9') || n[i] == '.' ||
		    n[i] == '_' || n[i] == '+' || n[i] == '-'))
			return (0);
		c++;
	}
	return (1);
}

/*
 * a before b: memcmp over the shorter, then the shorter first -- and a
 * not b's directory: a file a then a/x would make the archive lay a
 * directory over the file.
 */
static int
fw_before(const uint8_t *a, size_t al, const uint8_t *b, size_t bl)
{
	int	r = memcmp(a, b, al < bl ? al : bl);

	if (r == 0 && al < bl && b[al] == '/')
		return (0);
	return (r < 0 || (r == 0 && al < bl));
}

int
keys_firmware_rec(uint8_t *out, size_t cap, size_t *len, const char *name,
    const uint8_t *data, uint32_t dlen)
{
	size_t		 nl = strlen(name), at = *len, pl, pn, dl;
	const uint8_t	*p;

	if (cap > KEYS_FIRMWARE_MAX)
		cap = KEYS_FIRMWARE_MAX;
	if (!fw_name_ok((const uint8_t *)name, nl) ||
	    cap < KEYS_FIRMWARE_MAGIC_LEN || at > cap ||
	    (at > 0 && at < KEYS_FIRMWARE_MAGIC_LEN) ||
	    cap - at < 2 + nl + 4 || cap - at - 2 - nl - 4 < dlen)
		return (-1);
	if (at == 0) {
		memcpy(out, KEYS_FIRMWARE_MAGIC, KEYS_FIRMWARE_MAGIC_LEN);
		at = KEYS_FIRMWARE_MAGIC_LEN;
		if (cap - at < 2 + nl + 4 || cap - at - 2 - nl - 4 < dlen)
			return (-1);
	} else {
		/* The last record's name: walk from the magic. */
		p = out + KEYS_FIRMWARE_MAGIC_LEN;
		pl = pn = 0;
		while ((size_t)(p - out) < at) {
			if (at - (size_t)(p - out) < 2)
				return (-1);
			pl = (size_t)p[0] | (size_t)p[1] << 8;
			pn = (size_t)(p - out) + 2;
			if (at - pn < pl + 4)
				return (-1);
			p += 2 + pl;
			dl = (size_t)p[0] | (size_t)p[1] << 8 |
			    (size_t)p[2] << 16 | (size_t)p[3] << 24;
			if (at - (size_t)(p - out) - 4 < dl)
				return (-1);
			p += 4 + dl;
		}
		if (pn == 0 ||
		    !fw_before(out + pn, pl, (const uint8_t *)name, nl))
			return (-1);
	}
	out[at] = (uint8_t)nl;
	out[at + 1] = (uint8_t)(nl >> 8);
	memcpy(out + at + 2, name, nl);
	at += 2 + nl;
	out[at] = (uint8_t)dlen;
	out[at + 1] = (uint8_t)(dlen >> 8);
	out[at + 2] = (uint8_t)(dlen >> 16);
	out[at + 3] = (uint8_t)(dlen >> 24);
	if (dlen > 0)
		memcpy(out + at + 4, data, dlen);
	*len = at + 4 + dlen;
	return (0);
}

size_t
keys_keymap_cpio(const uint8_t *km, size_t len, const char *layout,
    uint8_t *out, size_t outcap)
{
	size_t	 need, ll = 0;
	uint8_t	*p = out;

	while (layout != NULL && ll < KEYS_LAYOUT_NAME_MAX &&
	    layout[ll] != '\0')
		ll++;
	if (len > KEYS_KEYMAP_MAX || (len == 0 && ll == 0))
		return (0);
	need =
	    KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_ETC_DIR)) +
	    KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_CONF_DIR)) +
	    (len == 0 ? 0 : KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN +
	    sizeof(KEYS_KEYMAP_FILE)) + KEYS_CPIO_ALIGN(len)) +
	    (ll == 0 ? 0 : KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN +
	    sizeof(KEYS_LAYOUT_FILE)) + KEYS_CPIO_ALIGN(ll + 1)) +
	    KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CPIO_TRAILER));
	if (out == NULL)
		return (need);
	if (outcap < need)
		return (0);
	p = cpio_entry(p, 2, 040755, 0, KEYS_CONFIG_ETC_DIR,
	    sizeof(KEYS_CONFIG_ETC_DIR));
	p = cpio_entry(p, 3, 040755, 0, KEYS_CONFIG_CONF_DIR,
	    sizeof(KEYS_CONFIG_CONF_DIR));
	if (len > 0) {
		p = cpio_entry(p, 4, 0100644, (uint32_t)len, KEYS_KEYMAP_FILE,
		    sizeof(KEYS_KEYMAP_FILE));
		memcpy(p, km, len);
		p = cpio_pad(p, len);
	}
	if (ll > 0) {
		p = cpio_entry(p, 5, 0100644, (uint32_t)(ll + 1),
		    KEYS_LAYOUT_FILE, sizeof(KEYS_LAYOUT_FILE));
		memcpy(p, layout, ll);
		p[ll] = '\n';
		p = cpio_pad(p, ll + 1);
	}
	(void)cpio_entry(p, 0, 0, 0, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER));
	return (need);
}

size_t
keys_firmware_cpio(const uint8_t *pt, size_t len, uint8_t *out,
    size_t outcap)
{
	char		 nm[KEYS_FIRMWARE_NAME_MAX + 1];
	const uint8_t	*prev = NULL, *n, *d;
	size_t		 at, nl, dl, pl = 0, need = 0, i;
	uint32_t	 ino = 2;
	uint8_t		*p = out;
	int		 lay;

	if (len < KEYS_FIRMWARE_MAGIC_LEN || len > KEYS_FIRMWARE_MAX ||
	    memcmp(pt, KEYS_FIRMWARE_MAGIC, KEYS_FIRMWARE_MAGIC_LEN) != 0)
		return (0);
	/* Two passes: the first checks and counts, the second lays. */
	for (lay = 0; lay < 2; lay++) {
		if (lay == 1) {
			need += KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN +
			    sizeof(KEYS_CPIO_TRAILER));
			if (need > KEYS_FIRMWARE_CPIO_MAX)
				return (0);
			if (out == NULL)
				return (need);
			if (outcap < need)
				return (0);
			prev = NULL;
			pl = 0;
		}
		for (at = KEYS_FIRMWARE_MAGIC_LEN; at < len; ) {
			if (len - at < 2)
				return (0);
			nl = (size_t)pt[at] | (size_t)pt[at + 1] << 8;
			n = pt + at + 2;
			if (len - at - 2 < nl + 4)
				return (0);
			d = n + nl;
			dl = (size_t)d[0] | (size_t)d[1] << 8 |
			    (size_t)d[2] << 16 | (size_t)d[3] << 24;
			d += 4;
			if (len - at - 2 - nl - 4 < dl || !fw_name_ok(n, nl) ||
			    (prev != NULL && !fw_before(prev, pl, n, nl)))
				return (0);
			memcpy(nm, n, nl);
			nm[nl] = '\0';
			/* Each directory above it the last file was not in. */
			for (i = 1; i < nl; i++) {
				if (nm[i] != '/' || (prev != NULL && pl > i &&
				    prev[i] == '/' && memcmp(prev, nm, i) == 0))
					continue;
				nm[i] = '\0';
				if (lay == 0 && (need += KEYS_CPIO_ALIGN(
				    KEYS_CPIO_HDR_LEN + i + 1)) >
				    KEYS_FIRMWARE_CPIO_MAX)
					return (0);
				if (lay == 1)
					p = cpio_entry(p, ino++, 040755, 0, nm,
					    i + 1);
				nm[i] = '/';
			}
			/* Each add checked: no length wraps, none runs away. */
			if (lay == 0 && (need += KEYS_CPIO_ALIGN(
			    KEYS_CPIO_HDR_LEN + nl + 1) + KEYS_CPIO_ALIGN(dl)) >
			    KEYS_FIRMWARE_CPIO_MAX)
				return (0);
			if (lay == 1) {
				p = cpio_entry(p, ino++, 0100644, (uint32_t)dl,
				    nm, nl + 1);
				if (dl > 0)
					memcpy(p, d, dl);
				p = cpio_pad(p, dl);
			}
			prev = n;
			pl = nl;
			at += 2 + nl + 4 + dl;
		}
	}
	p = cpio_entry(p, 0, 0, 0, KEYS_CPIO_TRAILER,
	    sizeof(KEYS_CPIO_TRAILER));
	return ((size_t)(p - out));
}

void
keys_firmware_digest(const uint8_t *pt, size_t len,
    uint8_t out[KEYS_CONFIG_FW_LEN])
{
	keys_hash(out, pt, len);
}

int
keys_handoff_parse(const uint8_t *buf, size_t len,
    uint8_t master_out[KEYS_MASTER_LEN],
    uint8_t screen_hash_out[KEYS_SCREEN_HASH_LEN],
    uint8_t disk_key_out[KEYS_DISK_KEY_LEN],
    uint8_t home_key_out[KEYS_HOME_KEY_LEN], int *have_home)
{
	const uint8_t	*p;
	uint32_t	 flags;

	/*
	 * Parse the stub->dom0 boot handoff.  Explicit byte layout, not a
	 * struct cast: magic(4 LE) || version(4 LE) || flags(4 LE) ||
	 * master(32) || screen_hash(32) || disk_key(64) || home_key(64) ==
	 * KEYS_HANDOFF_LEN.  The caller owns buf and wipes it after this
	 * returns (it is the secret firmware region).  Every output is zeroed
	 * on any failure so a partial parse never yields half a key; a flag
	 * this version does not know is a failure too.
	 */
	if (master_out != NULL)
		explicit_bzero(master_out, KEYS_MASTER_LEN);
	if (screen_hash_out != NULL)
		explicit_bzero(screen_hash_out, KEYS_SCREEN_HASH_LEN);
	if (disk_key_out != NULL)
		explicit_bzero(disk_key_out, KEYS_DISK_KEY_LEN);
	if (home_key_out != NULL)
		explicit_bzero(home_key_out, KEYS_HOME_KEY_LEN);
	if (have_home != NULL)
		*have_home = 0;
	if (buf == NULL || master_out == NULL || screen_hash_out == NULL ||
	    disk_key_out == NULL || home_key_out == NULL || have_home == NULL)
		return (-1);
	if (len != KEYS_HANDOFF_LEN)
		return (-1);
	flags = le_get32(buf + KEYS_HANDOFF_OFF_FLAGS);
	if (le_get32(buf) != KEYS_HANDOFF_MAGIC ||
	    le_get32(buf + 4) != KEYS_HANDOFF_VERSION ||
	    (flags & ~KEYS_HANDOFF_HOME) != 0)
		return (-1);
	/* No home: the field must be zero, or a key rode in unflagged. */
	if ((flags & KEYS_HANDOFF_HOME) == 0) {
		uint8_t	any = 0;
		size_t	i;

		for (i = 0; i < KEYS_HOME_KEY_LEN; i++)
			any |= buf[KEYS_HANDOFF_OFF_HOME + i];
		if (any != 0)
			return (-1);
	}
	p = buf + KEYS_HANDOFF_OFF_MASTER;
	memcpy(master_out, p, KEYS_MASTER_LEN);
	p += KEYS_MASTER_LEN;
	memcpy(screen_hash_out, p, KEYS_SCREEN_HASH_LEN);
	p += KEYS_SCREEN_HASH_LEN;
	memcpy(disk_key_out, p, KEYS_DISK_KEY_LEN);
	p += KEYS_DISK_KEY_LEN;
	if (flags & KEYS_HANDOFF_HOME) {
		memcpy(home_key_out, p, KEYS_HOME_KEY_LEN);
		*have_home = 1;
	}
	return (0);
}

int
keys_blob_open(const uint8_t master[KEYS_MASTER_LEN], const char *filename,
    uint8_t *blob, size_t bloblen, uint8_t **pt_out, size_t *ptlen_out)
{
	uint8_t		 key[KEYS_KEK_LEN];
	uint8_t		 nonce[KEYS_NONCE_LEN];
	const uint8_t	*salt;
	uint8_t		*c;
	uint64_t	 ptlen;
	int		 rv;

	/* ZEROBYTES(32)/BOXZEROBYTES(16): the NaCl secretbox padding. */
	const size_t	 zb = crypto_secretbox_ZEROBYTES;
	const size_t	 bzb = crypto_secretbox_BOXZEROBYTES;

	*pt_out = NULL;
	*ptlen_out = 0;

	if (bloblen < KEYS_BLOB_OVERHEAD)
		return (-1);
	if (blob[0] != KEYS_BLOB_VERSION)
		return (-1);
	salt = blob + 1;
	/*
	 * Copy the nonce out: the NaCl prefix built below (blob + HDR - 32)
	 * overlaps the nonce's header bytes, so zeroing that prefix would
	 * destroy the nonce before crypto_secretbox_open reads it.  (salt is
	 * consumed by keys_blob_key before the overwrite, so it needs no copy.)
	 */
	memcpy(nonce, blob + 1 + KEYS_SALT_LEN, KEYS_NONCE_LEN);
	ptlen = load_be(blob + 1 + KEYS_SALT_LEN + KEYS_NONCE_LEN, 8);
	/*
	 * Exact-size check: the envelope is header + ptlen + tag, nothing more.
	 * This also bounds ptlen (<= bloblen), so the in-place moves below stay
	 * inside the buffer.
	 */
	if (ptlen > bloblen || bloblen - KEYS_BLOB_OVERHEAD != ptlen)
		return (-1);
	if (keys_blob_key(master, filename, salt, KEYS_SALT_LEN, key) != 0)
		return (-1);

	/*
	 * Open in place with no second buffer.  keys_secretbox_open wants
	 * c = [16 ignored][16 tag][ciphertext] and writes the plaintext at
	 * m+32.  We want that plaintext to land where the ciphertext already is
	 * (blob + KEYS_BLOB_HDR_LEN), so we place the 32-byte NaCl prefix in the
	 * header bytes immediately before it -- already parsed, free to reuse --
	 * and move the tag (currently after the ciphertext) into the prefix's
	 * tag slot.  KEYS_BLOB_HDR_LEN (49) >= 32, so the prefix fits; the tag's
	 * source (after the ciphertext) never overlaps its destination.
	 */
	c = blob + KEYS_BLOB_HDR_LEN - zb;
	memcpy(c + bzb, blob + KEYS_BLOB_HDR_LEN + ptlen, KEYS_TAG_LEN);
	memset(c, 0, bzb);
	rv = keys_secretbox_open(c, c, zb + ptlen, nonce, key);
	explicit_bzero(key, sizeof(key));
	if (rv != 0)
		return (-1);
	*pt_out = blob + KEYS_BLOB_HDR_LEN;	/* == c + zb */
	*ptlen_out = (size_t)ptlen;
	return (0);
}

/* The layout in keys.h ends at the image's digest, a SHA-512. */
_Static_assert(56 + KEYS_IMAGE_SHA_LEN == KEYS_IMAGE_HDR_LEN &&
    24 + KEYS_IMAGE_NONCE_LEN == 40 && 40 + KEYS_IMAGE_KEYNUM_LEN == 48,
    "the image header's layout");
_Static_assert(KEYS_IMAGE_SHA_LEN == KEYS_HASH_LEN &&
    KEYS_CONFIG_BOOT_LEN == KEYS_IMAGE_SHA_LEN,
    "the image's digest is crypto_hash's, and the config's boot field");

int
keys_image_hdr_decode(const uint8_t in[KEYS_IMAGE_HDR_LEN],
    struct keys_image_hdr *h)
{
	memset(h, 0, sizeof(*h));
	if (memcmp(in, KEYS_IMAGE_MAGIC, KEYS_IMAGE_MAGIC_LEN) != 0 ||
	    load_be(in + 4, 2) != KEYS_IMAGE_FORMAT || load_be(in + 10, 2) != 0)
		return (-1);
	h->format = (uint16_t)load_be(in + 4, 2);
	h->arch = (uint16_t)load_be(in + 6, 2);
	h->handoff = (uint16_t)load_be(in + 8, 2);
	h->version = (uint32_t)load_be(in + 12, 4);
	h->date = load_be(in + 16, 8);
	memcpy(h->nonce, in + 24, KEYS_IMAGE_NONCE_LEN);
	memcpy(h->keynum, in + 40, KEYS_IMAGE_KEYNUM_LEN);
	h->image_len = load_be(in + 48, 8);
	memcpy(h->image_sha512, in + 56, KEYS_IMAGE_SHA_LEN);
	return (0);
}

void
keys_image_keynum(const uint8_t pk[KEYS_SIGN_PK_LEN],
    uint8_t out[KEYS_IMAGE_KEYNUM_LEN])
{
	uint8_t	dg[KEYS_HASH_LEN];

	keys_hash(dg, pk, KEYS_SIGN_PK_LEN);
	memcpy(out, dg, KEYS_IMAGE_KEYNUM_LEN);
}

int
keys_image_hdr_digest(const uint8_t *signed_img, size_t len,
    uint8_t out[KEYS_IMAGE_SHA_LEN])
{
	if (signed_img == NULL || len < KEYS_IMAGE_PREFIX_LEN)
		return (-1);
	keys_hash(out, signed_img + KEYS_SIG_LEN, KEYS_IMAGE_HDR_LEN);
	return (0);
}

int
keys_image_verify(const uint8_t pubkey[KEYS_SIGN_PK_LEN],
    const uint8_t *signed_img, size_t signed_len, struct keys_image_hdr *h)
{
	uint8_t			 sm[KEYS_SIG_LEN + KEYS_HASH_LEN];
	uint8_t			 m[KEYS_SIG_LEN + KEYS_HASH_LEN];
	uint8_t			 num[KEYS_IMAGE_KEYNUM_LEN];
	uint8_t			 dg[KEYS_HASH_LEN];
	const uint8_t		*hdr;
	unsigned long long	 mlen = 0;

	/*
	 * No secret is involved: the public key, the header and the image are
	 * not key material.  The header decodes and names this key and the
	 * image's exact length before a signature is checked; no pointer is
	 * formed into it before its length is known.
	 */
	if (signed_len < KEYS_IMAGE_PREFIX_LEN)
		goto bad;
	hdr = signed_img + KEYS_SIG_LEN;
	if (keys_image_hdr_decode(hdr, h) != 0)
		goto bad;
	keys_image_keynum(pubkey, num);
	if (memcmp(num, h->keynum, sizeof(num)) != 0 ||
	    h->image_len != signed_len - KEYS_IMAGE_PREFIX_LEN)
		goto bad;
	/*
	 * The signature is over the header's SHA-512: [sig || digest] opened
	 * whole, as NaCl's attached form, into a scratch of its own (m must
	 * not alias sm).
	 */
	memcpy(sm, signed_img, KEYS_SIG_LEN);
	(void)keys_image_hdr_digest(signed_img, signed_len, sm + KEYS_SIG_LEN);
	if (crypto_sign_open(m, &mlen, sm, sizeof(sm), pubkey) != 0 ||
	    mlen != KEYS_HASH_LEN)
		goto bad;
	/* Then the image, in place, against the digest the header carries. */
	keys_hash(dg, signed_img + KEYS_IMAGE_PREFIX_LEN, (size_t)h->image_len);
	if (memcmp(dg, h->image_sha512, sizeof(dg)) != 0)
		goto bad;
	return (0);
bad:
	memset(h, 0, sizeof(*h));
	return (-1);
}

int
keys_image_accept(const uint8_t pubkey[KEYS_SIGN_PK_LEN],
    const uint8_t *signed_img, size_t signed_len, uint32_t handoff,
    struct keys_image_hdr *h)
{
	if (keys_image_verify(pubkey, signed_img, signed_len, h) != 0)
		return (-1);
	if (h->arch != KEYS_IMAGE_ARCH || h->handoff != handoff) {
		memset(h, 0, sizeof(*h));
		return (-2);
	}
	return (0);
}

/*
 * The slots of a typed credential: without tpm, the password's and the
 * recovery phrase's; with it, the TPM-and-password's, each KEK mixed with
 * tpm (keys_slot_kek).
 */
static int
cred_slot(uint8_t type, const uint8_t *tpm)
{
	if (tpm != NULL)
		return (type == KEYS_SLOT_TPM_PASSWORD);
	return (type == KEYS_SLOT_PASSWORD || type == KEYS_SLOT_RECOVERY_CODE);
}

static int
unwrap_cred(const struct keys_wrap *kw, const char *user, const char *pass,
    const uint8_t *tpm, uint8_t master_out[KEYS_MASTER_LEN])
{
	char		words[KEYS_PHRASE_MAX];
	unsigned int	i;
	int		found = -1, bad;

	/*
	 * Zero the output first: a failed unwrap must leave no stale secret,
	 * so a caller that ignores the return never acts on another world's
	 * master.
	 */
	explicit_bzero(master_out, KEYS_MASTER_LEN);

	if (user == NULL || pass == NULL)
		return (-1);
	/* The recovery slot's password is the phrase as its words are kept. */
	if (strcmp(user, KEYS_RECOVERY_USER) == 0 &&
	    keys_phrase_canon(pass, words, &bad) == 0)
		pass = words;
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
	 * and a matching slot does one extra 32-byte XSalsa20, negligible
	 * beside bcrypt.)
	 */
	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++) {
		const struct keys_slot	*s = &kw->slot[i];
		uint8_t			 kek[KEYS_KEK_LEN];
		uint8_t			 scratch[KEYS_MASTER_LEN];
		int			 ok;

		if (!cred_slot(s->type, tpm))
			continue;
		if (keys_slot_kek(user, pass, s->salt, s->rounds, tpm, kek) !=
		    0) {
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
	explicit_bzero(words, sizeof(words));
	return (found);
}

int
keys_unwrap(const struct keys_wrap *kw, const char *user, const char *pass,
    uint8_t master_out[KEYS_MASTER_LEN])
{
	return (unwrap_cred(kw, user, pass, NULL, master_out));
}

int
keys_unwrap_tpm_password(const struct keys_wrap *kw,
    const uint8_t kek[KEYS_KEK_LEN], const char *user, const char *pass,
    uint8_t master_out[KEYS_MASTER_LEN])
{
	return (unwrap_cred(kw, user, pass, kek, master_out));
}

int
keys_unwrap_tpm(const struct keys_wrap *kw, const uint8_t kek[KEYS_KEK_LEN],
    uint8_t master_out[KEYS_MASTER_LEN])
{
	unsigned int	i;

	explicit_bzero(master_out, KEYS_MASTER_LEN);
	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++) {
		const struct keys_slot	*s = &kw->slot[i];

		if (s->type != KEYS_SLOT_TPM)
			continue;
		if (aead_open(kek, s->nonce, kw->id, KEYS_ID_LEN, s->wrapped,
		    KEYS_MASTER_LEN, s->tag, master_out) == 0)
			return ((int)i);
		explicit_bzero(master_out, KEYS_MASTER_LEN);
	}
	return (-1);
}

int
keys_deserialize(struct keys_wrap *kw, const uint8_t *buf, size_t buflen)
{
	const uint8_t	*p = buf + KEYS_WRAP_BASE_LEN, *l;
	size_t		 i;

	if (buflen == KEYS_WRAP_BASE_LEN && keys_wrap_get(kw, buf) == 0) {
		explicit_bzero(kw, sizeof(*kw));
		return (-2);
	}
	if ((buflen != KEYS_WRAP_MARKED_LEN && buflen != KEYS_WRAP_WIRE_LEN) ||
	    keys_wrap_get(kw, buf) != 0)
		return (-1);
	/*
	 * The layout, when there: its magic, then a name of a-z, NUL-padded;
	 * none, "" (US).
	 */
	if (buflen == KEYS_WRAP_WIRE_LEN) {
		l = buf + KEYS_WRAP_MARKED_LEN;
		if (memcmp(l, KEYS_LAYOUT_MAGIC "\0", 8) != 0 || l[8] == 0) {
			explicit_bzero(kw, sizeof(*kw));
			return (-1);
		}
		for (i = 0; i < KEYS_LAYOUT_NAME_MAX && l[8 + i] != 0; i++)
			if (l[8 + i] < 'a' || l[8 + i] > 'z') {
				explicit_bzero(kw, sizeof(*kw));
				return (-1);
			}
		for (; i <= KEYS_LAYOUT_NAME_MAX; i++)
			if (l[8 + i] != 0) {
				explicit_bzero(kw, sizeof(*kw));
				return (-1);
			}
		memcpy(kw->layout, l + 8, KEYS_LAYOUT_NAME_MAX + 1);
	}
	/* The TOTP mark: a container without one is refused. */
	if (memcmp(p, KEYS_TOTP_MARK_MAGIC, 8) != 0 || p[8] > 1) {
		explicit_bzero(kw, sizeof(*kw));
		return (-1);
	}
	p += 8;
	kw->totp.present = 1;
	kw->totp.on = *p++;
	memcpy(kw->totp.seal, p, KEYS_HASH_LEN);
	p += KEYS_HASH_LEN;
	memcpy(kw->totp.mac, p, KEYS_TOTP_MARK_MAC_LEN);
	return (0);
}

int
keys_wrap_get(struct keys_wrap *kw, const uint8_t buf[KEYS_WRAP_BASE_LEN])
{
	const uint8_t	*p = buf;
	unsigned int	 i;

	if (memcmp(p, KEYS_MAGIC, 8) != 0)
		return (-1);
	p += 8;
	memset(kw, 0, sizeof(*kw));
	kw->version = le_get32(p);
	p += 4;
	if (kw->version != KEYS_VERSION)
		return (-1);
	kw->nslots = le_get32(p);
	p += 4;
	if (kw->nslots > KEYS_MAX_SLOTS)
		return (-1);
	memcpy(kw->id, p, KEYS_ID_LEN);
	p += KEYS_ID_LEN;
	for (i = 0; i < KEYS_MAX_SLOTS; i++) {
		struct keys_slot	*s = &kw->slot[i];

		s->type = *p++;
		s->rounds = le_get32(p);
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
		 * Reject a malformed slot: an unknown type, or -- for a slot
		 * opened by a typed credential -- a rounds outside the sane
		 * band (a from-disk 0xFFFFFFFF would otherwise hang
		 * bcrypt_pbkdf at unlock); a TPM slot runs no bcrypt, its
		 * rounds 0.
		 */
		if (!type_known(s->type))
			return (-1);
		if (s->type != KEYS_SLOT_TPM && s->type != KEYS_SLOT_UNUSED &&
		    (s->rounds < KEYS_MIN_ROUNDS || s->rounds > KEYS_MAX_ROUNDS))
			return (-1);
		if (s->type == KEYS_SLOT_TPM && s->rounds != 0)
			return (-1);
	}
	return (0);
}
