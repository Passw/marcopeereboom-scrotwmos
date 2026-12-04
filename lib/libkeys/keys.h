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

#ifndef LIBKEYS_KEYS_H
#define LIBKEYS_KEYS_H

#include <stddef.h>
#include <stdint.h>

/*
 * keys.wrap -- the boot-crypto key hierarchy.  The password KDF is
 * OpenBSD's bcrypt_pbkdf; the AEAD, hash and signatures are NaCl.
 *
 * A container is a bag of independent keyslots.  Each slot wraps a
 * 32-byte master under a credential (username + password) via
 * bcrypt_pbkdf -> a key-encrypting key -> XSalsa20-Poly1305 (the NaCl
 * secretbox construction) authenticated encryption of the master.  Any
 * slot whose credential matches unwraps the master it holds.  Because
 * different slots may wrap different
 * masters, one container can carry several worlds at once: the credential
 * you type selects which master comes back.
 *
 * The username is the world-selector.  There is no menu and no
 * enumeration: the operator types a username and password from memory,
 * and which username they type silently picks the world and slot --
 * "marco" slot A and "marcob" slot B of one A/B world (one master, two boot
 * images), "rescue" the rescue world, "decoy" a decoy.  bcrypt_pbkdf binds the username into the key, so the match is
 * the credential; nothing in the prompt or the format names the worlds.
 *
 * Deniability here is PLAUSIBLE, not cryptographic.  Every credential
 * world is the SAME slot type -- a rescue or duress world is just another
 * username+password world, indistinguishable in the format -- so an
 * examiner can count the live slots but cannot tell which world is which,
 * and none is marked fake.  This is deliberately NOT VeraCrypt-grade
 * hiding (which would also hide the count, and need constant-work
 * unlock); true hidden deniability, if wanted, belongs at the data
 * layer.  Which boot image a world loads is not in this container either:
 * the stub derives the boot-blob filename from the master and the typed
 * username (a hash), so no cleartext map links a slot to an image.
 *
 * The container is bound to the blob it unlocks by a public id: the id is
 * associated data in every slot's AEAD, so a slot lifted into a container
 * with a different id -- a swapped or renamed keys.wrap -- fails to
 * unwrap.  The canonical on-disk filename is a hash of that id, so the
 * pairing is checkable before a credential is even tried.
 *
 * A password change re-wraps the master (keys_rewrap) -- the master, and
 * therefore the data it protects, is never re-encrypted.  This is the
 * OpenBSD/LUKS key hierarchy.  Every heap/stack buffer holding key
 * material -- the KEK, the master, the XSalsa20 keystream and its Poly1305
 * one-time key -- is wiped (explicit_bzero) as soon as it is done with
 * (see aead.c).  The one residual is that the vendored NaCl primitives
 * keep intermediate values in their own locals they do not clear -- in
 * particular crypto_stream_salsa20_xor's 64-byte block buffer x[64], which
 * holds a full keystream block (poly key plus data-encrypting bytes).
 * Those are register/stack-resident, and clearing them would mean editing
 * the byte-identical vendored source; a stack-scrub shim at the stub
 * boundary is the place to address it if ever wanted.
 *
 * The container METADATA (version, nslots, id, and each slot's
 * type/rounds/salt/nonce) is not itself authenticated: the AEAD stops a
 * forged master, but an attacker who can write the file can still strip a
 * slot or roll back to an older copy.  Nothing catches that: the box
 * keeps no counter off the disk, and byol's TPM boot writes no TPM NV,
 * so it keeps none either.  The TOTP mark after the slots is the one part
 * under a MAC (keys_totp_mark), the disk key's.
 */

#define KEYS_MASTER_LEN		32
#define KEYS_SALT_LEN		16
#define KEYS_NONCE_LEN		24	/* XSalsa20 nonce (NaCl secretbox) */
#define KEYS_TAG_LEN		16	/* Poly1305 tag */
#define KEYS_KEK_LEN		32
#define KEYS_ID_LEN		32	/* public container id (AEAD aad)	*/
#define KEYS_HASH_LEN		64	/* keys_hash, SHA-512		*/
#define KEYS_MAX_SLOTS		8
#define KEYS_DEFAULT_ROUNDS	16	/* bcrypt_pbkdf rounds			*/
#define KEYS_MIN_ROUNDS		8	/* floor; refuse weaker			*/
#define KEYS_MAX_ROUNDS		64	/* ceiling; refuse a from-disk DoS	*/
#define KEYS_LAYOUT_NAME_MAX	15	/* a keyboard layout's name		*/

#define KEYS_VERSION		3	/* 3: NaCl AEAD + 24-byte XSalsa20 nonce */
#define KEYS_MAGIC		"SWMKEYS"	/* 8 bytes incl. NUL */

/*
 * Slot kinds.  Every credential world is one type (PASSWORD): a rescue or
 * decoy world is just a username+password world, so slots are uniform and
 * reveal nothing.  TPM stays distinct only because it is a different
 * unlock path (auto, not a typed credential), not a different kind of
 * world: the master under a random key the TPM seals to the boot's PCRs,
 * no bcrypt, rounds 0.  Value 2 was RECOVERY, now folded into PASSWORD
 * and left reserved so an old container carrying it is refused.
 *
 * 4 and 5 are byol's TPM-and-password mode's (D): TPM_PASSWORD wraps the
 * master under (user, password) mixed with the key the TPM gives back, so
 * neither opens it alone; RECOVERY_CODE under (KEYS_RECOVERY_USER, the
 * recovery phrase's words), for a TPM that no longer gives the key,
 * opened by swmtool recover alone: the stub's prompt refuses it.  A stub
 * from before D reads and keeps both, and never opens them.
 */
enum keys_slot_type {
	KEYS_SLOT_UNUSED	= 0,
	KEYS_SLOT_PASSWORD	= 1,	/* a username+password world	*/
	KEYS_SLOT_TPM		= 3,	/* the TPM's sealed key		*/
	KEYS_SLOT_TPM_PASSWORD	= 4,	/* the TPM and a password	*/
	KEYS_SLOT_RECOVERY_CODE	= 5	/* D's recovery phrase	*/
};

struct keys_slot {
	uint8_t		type;
	uint32_t	rounds;
	uint8_t		salt[KEYS_SALT_LEN];
	uint8_t		nonce[KEYS_NONCE_LEN];
	uint8_t		wrapped[KEYS_MASTER_LEN];
	uint8_t		tag[KEYS_TAG_LEN];
};

/*
 * The TOTP mark (keys.h, "The TOTP codes"): whether dom0's codes are on,
 * and the digest of KEYS_TOTP_ESP_FILE when they are, under a MAC from
 * the disk key (keys_totp_mark).  Every keys.wrap has one, off when the
 * codes are; present: keys_totp_mark or keys_deserialize set it, and
 * keys_serialize writes no container without.
 */
#define KEYS_TOTP_MARK_MAC_LEN	32
struct keys_totp_mark {
	uint8_t		present;
	uint8_t		on;
	uint8_t		seal[KEYS_HASH_LEN];	/* zero when off */
	uint8_t		mac[KEYS_TOTP_MARK_MAC_LEN];
};

struct keys_wrap {
	uint32_t		version;
	uint32_t		nslots;
	uint8_t			id[KEYS_ID_LEN];	/* blob-binding id */
	struct keys_slot	slot[KEYS_MAX_SLOTS];
	struct keys_totp_mark	totp;
	/*
	 * The layout its credentials are typed in, the stub reading the
	 * firmware's keys in it (keys_layout.h): clear, read before any
	 * unwrap.  "": US, written so (a US install's, a wrap from before).
	 */
	char			layout[KEYS_LAYOUT_NAME_MAX + 1];
};

/*
 * On-disk serialized size of a container: the slots (KEYS_WRAP_BASE_LEN,
 * all a place's header holds), then the TOTP mark: its magic, on, the
 * seal's digest, the MAC (KEYS_WRAP_MARKED_LEN); then, with a layout,
 * its magic and its name, NUL-padded.  A wrap with no layout is written
 * without it, as before, so a stub from before reads every wrap a box
 * from before has.
 */
#define KEYS_WRAP_BASE_LEN \
	(8 + 4 + 4 + KEYS_ID_LEN + KEYS_MAX_SLOTS * (1 + 4 + KEYS_SALT_LEN + \
	 KEYS_NONCE_LEN + KEYS_MASTER_LEN + KEYS_TAG_LEN))
#define KEYS_TOTP_MARK_MAGIC	"SWMTOTP"	/* 8 bytes incl. NUL */
#define KEYS_WRAP_MARK_LEN	(8 + 1 + KEYS_HASH_LEN + KEYS_TOTP_MARK_MAC_LEN)
#define KEYS_WRAP_MARKED_LEN	(KEYS_WRAP_BASE_LEN + KEYS_WRAP_MARK_LEN)
#define KEYS_LAYOUT_MAGIC	"SWMKBD"	/* 8 bytes incl. NUL, padded */
#define KEYS_WRAP_LAYOUT_LEN	(8 + KEYS_LAYOUT_NAME_MAX + 1)
#define KEYS_WRAP_WIRE_LEN	(KEYS_WRAP_MARKED_LEN + KEYS_WRAP_LAYOUT_LEN)

/* Fill buf with len cryptographically random bytes.  0 ok, -1 fail. */
int	keys_random(void *buf, size_t len);

/*
 * Zero the stack a computation on a secret just ran on: the frames below
 * the caller's, freed, still hold its words (keys.c; lib/libtpm's ECDH
 * calls it too).
 */
void	keys_stack_wipe(void);

/*
 * SHA-512 of n bytes, NaCl's crypto_hash: the image's digest, the key
 * number, the firmware's.  OpenBSD's words (lib/libsignify/sha512.c),
 * two and a half times TweetNaCl's bytes; the stub hashes the whole
 * dom0 image with it at every boot.
 */
void	keys_hash(uint8_t out[KEYS_HASH_LEN], const void *m, size_t n);

/* Zero a container to an empty, versioned state (id all-zero: unbound). */
void	keys_init(struct keys_wrap *kw);

/*
 * Set the container's blob-binding id (copied).  Bind it before adding
 * slots: the id is associated data in every slot's AEAD, so slots added
 * under one id will not unwrap under another.  idlen must be KEYS_ID_LEN.
 * Returns 0, or -1 on a bad length.
 */
int	keys_set_id(struct keys_wrap *kw, const uint8_t *id, size_t idlen);

/* Generate a fresh random master.  0 ok, -1 fail. */
int	keys_gen_master(uint8_t master[KEYS_MASTER_LEN]);

/*
 * Add a slot that wraps master under (user, pass).  rounds 0 uses the
 * default; a non-zero rounds is clamped to [KEYS_MIN_ROUNDS,
 * KEYS_MAX_ROUNDS].  Returns the new slot index, or -1 (a type not
 * KEYS_SLOT_PASSWORD or KEYS_SLOT_RECOVERY_CODE / no free slot / RNG /
 * crypto failure / a recovery slot's pass not a phrase).  user may be ""
 * but not NULL.  A recovery slot's pass is a phrase's words, kept as
 * keys_phrase_words writes them.
 */
int	keys_slot_add(struct keys_wrap *kw, enum keys_slot_type type,
	    const uint8_t master[KEYS_MASTER_LEN], const char *user,
	    const char *pass, uint32_t rounds);

/*
 * Try every password and recovery slot against (user, pass), the pass of
 * KEYS_RECOVERY_USER a phrase read as keys_phrase_canon reads it; on the
 * first whose authentication tag verifies, write that slot's master to
 * master_out and return the slot index.  master_out is zeroed on entry,
 * so a failed unwrap (return -1: wrong credential, wrong container id, or
 * tamper) leaves it all-zero, never a stale secret -- a caller that
 * ignores the return does not act on another world's master.
 * Constant-work across slots is not promised (plausible, not hidden,
 * deniability); the AEAD tag is the authentication.
 */
int	keys_unwrap(const struct keys_wrap *kw, const char *user,
	    const char *pass, uint8_t master_out[KEYS_MASTER_LEN]);

/*
 * The TPM slot opened by the key the TPM gave back: its index, master_out
 * the master; or -1, master_out zero.  Password slots are not tried.
 */
int	keys_unwrap_tpm(const struct keys_wrap *kw,
	    const uint8_t kek[KEYS_KEK_LEN], uint8_t master_out[KEYS_MASTER_LEN]);

/*
 * The TPM-and-password slots tried against (user, pass) mixed with kek,
 * the key the TPM gave back, as keys_unwrap tries the password slots.
 * Its index, master_out the master; or -1, master_out zero.
 */
int	keys_unwrap_tpm_password(const struct keys_wrap *kw,
	    const uint8_t kek[KEYS_KEK_LEN], const char *user, const char *pass,
	    uint8_t master_out[KEYS_MASTER_LEN]);

/*
 * Add the TPM slot: master under kek (random, the caller's, the key the
 * TPM seals).  Its index, or -1: there is one already, the table is full,
 * the container has no id, or no randomness.
 */
int	keys_slot_add_tpm(struct keys_wrap *kw,
	    const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t kek[KEYS_KEK_LEN]);

/*
 * Add a TPM-and-password slot: master under (user, pass) mixed with kek,
 * rounds as keys_slot_add's.  Its index, or -1: the table full, the
 * container with no id, no randomness.
 */
int	keys_slot_add_tpm_password(struct keys_wrap *kw,
	    const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t kek[KEYS_KEK_LEN], const char *user, const char *pass,
	    uint32_t rounds);

/*
 * Remove slot, the slots after it moved down one (keys_slot_add takes the
 * next index), the last wiped.  Returns 0, or -1 on a bad index.
 */
int	keys_slot_del(struct keys_wrap *kw, unsigned int slot);

/*
 * Re-wrap slot with the same master under a new credential (a password
 * change): the master is unchanged, so no data is re-encrypted.  Atomic --
 * the existing slot is preserved and only replaced once the new wrap
 * succeeds, so a failed change never destroys a working keyslot.  Returns
 * 0, or -1 on a bad index, a slot not a password's, RNG / crypto
 * failure.  keys_rewrap_tpm_password rewraps a TPM-and-password slot,
 * kek the key the TPM gave back.
 */
int	keys_rewrap(struct keys_wrap *kw, unsigned int slot,
	    const uint8_t master[KEYS_MASTER_LEN], const char *user,
	    const char *pass, uint32_t rounds);
int	keys_rewrap_tpm_password(struct keys_wrap *kw, unsigned int slot,
	    const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t kek[KEYS_KEK_LEN], const char *user, const char *pass,
	    uint32_t rounds);

/*
 * Serialize kw to buf (little-endian, fixed layout).  Returns the number
 * of bytes written: KEYS_WRAP_WIRE_LEN with a layout, KEYS_WRAP_MARKED_LEN
 * without; 0 if buflen is too small or kw has no TOTP mark
 * (keys_totp_mark).
 */
size_t	keys_serialize(const struct keys_wrap *kw, uint8_t *buf,
	    size_t buflen);

/*
 * What keys_deserialize's -2 is, said by swmtool and the stubs alike: a
 * file the length of slots alone, from before the mark or cut short.
 */
#define KEYS_WRAP_OLDER	\
	"keys.wrap: no TOTP mark: older install, or cut; reinstall"

/*
 * Parse a serialized container, KEYS_WRAP_WIRE_LEN bytes with its layout
 * or KEYS_WRAP_MARKED_LEN without (layout ""), its TOTP mark with it (the
 * MAC not checked: keys_totp_mark_check).  0 ok; -2 slots alone,
 * KEYS_WRAP_BASE_LEN bytes that parse (KEYS_WRAP_OLDER: not read); -1 any
 * other bad magic, version, size, mark or layout.
 */
int	keys_deserialize(struct keys_wrap *kw, const uint8_t *buf,
	    size_t buflen);

/*
 * A world's boot blob: its filename and its per-blob AEAD key are both
 * derived from that world's master, so the stub and the installer agree on
 * them with no cleartext map on disk.  Both are SHA-512 over the master
 * and a distinct fixed label (the master is a uniform 32-byte secret, so a
 * hash suffices; the filename is public yet reveals nothing of the master,
 * and the two labels domain-separate the name from the key).
 *
 * A world has two kinds of blob, each named under its own label:
 *   KEYS_BLOB_BOOT  a sealed boot image (UKI), one per username.  An A/B
 *                   world has two usernames on one master (marco -> slot A,
 *                   marcob -> slot B); the username is hashed into the name,
 *                   so each slot finds its own image, and the per-blob key
 *                   (which binds the name) differs too.
 *   KEYS_BLOB_DISK  the sealed swmdata (layer-1) FDE volume key,
 *                   KEYS_DISK_KEY_LEN bytes, one per master (A and B share
 *                   it).  The disk key is the SAME in every world (any
 *                   world opens the disk); each world seals its own copy
 *                   under its own master.
 *   KEYS_BLOB_HOME  the sealed key of a world's home image,
 *                   KEYS_HOME_KEY_LEN bytes, one per master.  Random, made
 *                   at provisioning, not derived, and sealed under that
 *                   world's master only: rescue has a home of its own
 *                   (it reaches the A/B home only when prompted for the
 *                   A/B credential), and a decoy (a VM, its home inside
 *                   its image) has none.
 *   KEYS_BLOB_CONFIG a world's config, one per username (like BOOT: the A
 *                   and B slots each have their own): its dom0.conf,
 *                   dom0.fstab and hostname, which one prebuilt image holds
 *                   only as defaults.  The stub opens it and serves it
 *                   beside the handoff (keys_config_cpio).
 *   KEYS_BLOB_SHARE  a world's share, one per master, every world's:
 *                   KEYS_SHARE_BLOB_LEN bytes, the share image's key
 *                   (KEYS_SHARE_KEY_LEN, random, made at provisioning)
 *                   then its label (its name in the store) padded with
 *                   NULs -- or all zeros, "none", for a world that does
 *                   not share (the decoy never does), so the store shows
 *                   one blob of one size per world.  It lives in the
 *                   image store on swmdata, not the ESP: the monitor,
 *                   which holds the master, opens it.
 *   KEYS_BLOB_FIRMWARE the machine's firmware, one on the ESP for every
 *                   world: named and keyed not by a master but by
 *                   keys_firmware_master, from the disk key every world
 *                   opens.  The stub opens it and serves the archive
 *                   keys_firmware_cpio makes of it first in the initrd.
 *   KEYS_BLOB_GPU   a held GPU's record, one per GPU and master: its ROM's
 *                   source, length, watched length and digest, as the
 *                   world approved it.  It lives in /swmdata/gpu,
 *                   which the monitor reads.
 *   KEYS_BLOB_GPU_NOTE the note beside it: which guest was last given
 *                   that GPU, until a probe after it matches the record.
 *   KEYS_BLOB_NIC   a network card measured on its box and approved
 *                   there, one per card and
 *                   master, beside the GPU records in /swmdata/gpu.
 *   KEYS_BLOB_KERNELS not a blob: the name of the world's kernel store,
 *                   one image per master in the image store on swmdata,
 *                   under keys_data_key(master, that name): the VM
 *                   kernels the world's VMs boot, their signed index
 *                   with them.
 *   KEYS_BLOB_PLACE  the world's record: KEYS_PLACE_REC_LEN bytes
 *                   (keys_place_rec_build) in the store, one a world,
 *                   written at install: its settings (F12), and of parts
 *                   1 and 2 its place, moved into a session's directory;
 *                   a session's record is sealed
 *                   under keys_tt_master.
 *   KEYS_BLOB_HOTPLUG a hot-plug disk's record,
 *                   one per disk and master, the disk's id in hex as the
 *                   user: its count, in /swmdata/hotplug.
 *   KEYS_BLOB_UPLINK the owner's consent to dev.vm's uplink, one per
 *                   master: the USB network adapter it names, in
 *                   /swmdata/gpu beside the approvals.
 * Distinct labels make the names of one world unlinkable on the ESP.
 */
#define KEYS_BLOB_NAME_LEN	16	/* hex chars (first 8 digest bytes) */
#define KEYS_BLOB_BOOT		0
#define KEYS_BLOB_DISK		1
#define KEYS_BLOB_HOME		2
#define KEYS_BLOB_CONFIG	3
#define KEYS_BLOB_SHARE		4
#define KEYS_BLOB_FIRMWARE	5
#define KEYS_BLOB_GPU		7
#define KEYS_BLOB_GPU_NOTE	8
#define KEYS_BLOB_KERNELS	9
#define KEYS_BLOB_PLACE		10
#define KEYS_BLOB_NIC		11
#define KEYS_BLOB_HOTPLUG	12
#define KEYS_BLOB_UPLINK	13
#define KEYS_DISK_KEY_LEN	64	/* raw aes-256-xts volume key */
#define KEYS_HOME_KEY_LEN	64	/* raw aes-256-xts volume key */
#define KEYS_SHARE_KEY_LEN	64	/* raw aes-256-xts volume key */
/* A share blob's plaintext: the key, the label NUL-padded to an id's max. */
#define KEYS_SHARE_BLOB_LEN	(KEYS_SHARE_KEY_LEN + KEYS_DATA_ID_MAX)
/* The tools seal and open both keys through one buffer size. */
_Static_assert(KEYS_HOME_KEY_LEN == KEYS_DISK_KEY_LEN,
    "the disk and home keys are one size");

/*
 * Derive a blob filename of the given kind into out (KEYS_BLOB_NAME_LEN hex
 * chars plus a NUL).  user is the typed username for KEYS_BLOB_BOOT and
 * KEYS_BLOB_CONFIG, and the device's identity for KEYS_BLOB_GPU,
 * KEYS_BLOB_GPU_NOTE and KEYS_BLOB_NIC ("0000:01:00.0 10de:28b8
 * 1458:4108": its address, its ids and its subsystem's), a hot-plug
 * disk's id in hex for KEYS_BLOB_HOTPLUG, no longer than
 * KEYS_WORLD_USER_MAX; it is framed by its length in the hash, as a
 * username is.  It must be NULL for KEYS_BLOB_DISK, KEYS_BLOB_HOME,
 * KEYS_BLOB_SHARE, KEYS_BLOB_KERNELS and KEYS_BLOB_FIRMWARE (whose
 * "master" is keys_firmware_master's).
 * 0 on success; -1 on a bad kind or user, with out set to "".
 */
int	keys_blob_name(const uint8_t master[KEYS_MASTER_LEN], int kind,
	    const char *user, char out[KEYS_BLOB_NAME_LEN + 1]);

/*
 * The name of a home's point into out: KEYS_POINT_NAME_LEN hex chars, an
 * image name's length, plus a NUL.  label is the home image's (no space
 * in it), hour the point's ("YYYYMMDDTHHZ"); the two, joined by a space,
 * are framed by their length under a label of the points' own, so a
 * point's name is no other blob's.  The world recreates it; to anyone
 * else it is random.  0, or -1 on a missing part or a label and hour
 * longer than KEYS_WORLD_USER_MAX, with out set to "".
 */
#define KEYS_POINT_NAME_LEN	32	/* hex: the first 16 digest bytes */
int	keys_point_name(const uint8_t master[KEYS_MASTER_LEN],
	    const char *label, const char *hour,
	    char out[KEYS_POINT_NAME_LEN + 1]);

/*
 * The name of a home's anchor, the clone of the point last copied to its
 * place, into out:
 * a point's length, so in the store it is one more point to anyone
 * without the master, under a label of its own.  label is the home
 * image's.  0, or -1 as keys_point_name.
 */
int	keys_anchor_name(const uint8_t master[KEYS_MASTER_LEN],
	    const char *label, char out[KEYS_POINT_NAME_LEN + 1]);

/*
 * The name of a copy at a backup place into out: KEYS_COPY_NAME_LEN hex
 * chars plus a NUL, from the place's names key and the copy's hour
 * ("YYYYMMDDTHHZ"), under a label of its own.  0, or -1 on no hour or
 * one longer than KEYS_WORLD_USER_MAX, with out set to "".
 */
#define KEYS_COPY_NAME_LEN	32	/* hex: the first 16 digest bytes */
int	keys_copy_name(const uint8_t names[KEYS_MASTER_LEN], const char *hour,
	    char out[KEYS_COPY_NAME_LEN + 1]);

/* Derive the per-blob AEAD key from the master, the blob filename, and its
 * per-write salt.  0 on success, -1 if the inputs do not fit. */
int	keys_blob_key(const uint8_t master[KEYS_MASTER_LEN],
	    const char *filename, const uint8_t *salt, size_t saltlen,
	    uint8_t key_out[KEYS_KEK_LEN]);

/*
 * Derive a world's per-image data key from the master and a stable image id
 * (e.g. a session name).  This is the layer-2 key for a session's dm-crypt
 * image on the FDE swmdata disk: unlocking the disk (layer 1) exposes the
 * ciphertext, but only the world that derives this key can open its images, so
 * a decoy that unlocked the disk still cannot read another world's sessions.
 *
 * Output is the FULL SHA-512 digest -- KEYS_DATA_KEY_LEN (64) bytes -- so it is
 * strong enough to serve either consumer without silently degrading: a raw
 * aes-256-xts key (needs 64 bytes) for plain dm-crypt (no on-disk header to
 * leak -- the deniability-friendly path), OR a cryptsetup --key-file for a
 * LUKS2 image.  It is NOT a password: it is high-entropy key material, so no
 * salt here and no KDF is required on top (a LUKS consumer still gets LUKS's
 * own volume-key indirection for free).  The plain-vs-LUKS choice is the
 * consumer's; this only guarantees enough key material for both.
 *
 * SHA-512 over the master and a label distinct from the blob-name/blob-key
 * labels, so the three master-derived values never collide.  `id` must be a
 * NUL-terminated string with no embedded NULs ("a\0b" and "a" would key alike);
 * it must be non-empty and no longer than KEYS_DATA_ID_MAX.  0 on success, -1
 * on a NULL/empty/over-long id.
 */
#define KEYS_DATA_ID_MAX	128	/* longest image id (session name) */
#define KEYS_DATA_KEY_LEN	64	/* full SHA-512: raw aes-256-xts or LUKS */
int	keys_data_key(const uint8_t master[KEYS_MASTER_LEN], const char *id,
	    uint8_t key_out[KEYS_DATA_KEY_LEN]);

/*
 * A session's time travel master: its record is sealed under it, so a
 * record moved into another session's directory, or another world's,
 * does not open.  dir is the session's directory name in the store's
 * tt/, non-empty, at most KEYS_DATA_ID_MAX; the label is its own, so
 * it never aliases a data key of the same name.  0, or -1.
 */
int	keys_tt_master(const uint8_t master[KEYS_MASTER_LEN], const char *dir,
	    uint8_t out[KEYS_MASTER_LEN]);

/*
 * A session's directory name in the store's tt/: KEYS_TT_DIR_LEN hex
 * chars plus a NUL, from the world's master and the session's name,
 * under a label of its own.  Every world holds the disk key, the decoy
 * too, and sees the store's names: this one names no session and no
 * world to anyone without the master, and no two worlds share it.  0, or
 * -1 on an empty, NULL or over-long name, or one with a '/', with out
 * set to "".
 */
#define KEYS_TT_DIR_LEN		32	/* hex: the first 16 digest bytes */
int	keys_tt_dir(const uint8_t master[KEYS_MASTER_LEN],
	    const char *session, char out[KEYS_TT_DIR_LEN + 1]);

/*
 * Screen-unlock verifier.  keys_screen_hash computes a 32-byte SALTED BCRYPT
 * password hash the compositor stores so its lock screen can check a
 * re-typed password WITHOUT keys.wrap and WITHOUT an ESP mount.  The salt is
 * derived deterministically from the master under a distinct label (no RNG
 * -- the stub has none -- and no salt travels; dom0 re-derives it), so it is
 * unique per world and shared with no other domain.  bcrypt keeps it slow,
 * so the human password stays hard to crack even if the hash and master both
 * leak.  The stub computes it once with the master it unwrapped and travels it;
 * dom0 re-derives on each unlock and compares.  keys_screen_verify returns 0
 * iff the password matches (constant-time), -1 otherwise.  pass is
 * NUL-terminated, non-empty, no longer than KEYS_SCREEN_PASS_MAX.
 */
#define KEYS_SCREEN_HASH_LEN	32	/* bcrypt_pbkdf output; crypto_verify_32 */
#define KEYS_SCREEN_PASS_MAX	256

/*
 * The longest world credential the boot stub can type: its console
 * buffers hold this many printable-ASCII bytes plus a NUL
 * (bin/swmstub/swmstub.c read_line).  The installer refuses a credential
 * the stub cannot type (installer/provision.c), so no world is ever
 * provisioned that cannot boot.  The stub hashes the same password for
 * the lock screen, so the screen cap must hold every world password.
 */
#define KEYS_WORLD_USER_MAX	63
#define KEYS_WORLD_PASS_MAX	128
/* A character the stub's console takes: printable ASCII, nothing else. */
static inline int
keys_typeable(int c)
{
	return (c >= 0x20 && c <= 0x7e);
}
/* s: min to max bytes, each one the stub's console takes.  1 or 0. */
static inline int
keys_pass_typeable(const char *s, size_t min, size_t max)
{
	size_t	n;

	for (n = 0; s[n] != '\0'; n++)
		if (n >= max || !keys_typeable((unsigned char)s[n]))
			return (0);
	return (n >= min);
}
_Static_assert(KEYS_SCREEN_PASS_MAX >= KEYS_WORLD_PASS_MAX,
    "the lock screen must accept every world password");

int	keys_screen_hash(const uint8_t master[KEYS_MASTER_LEN], const char *pass,
	    uint8_t out[KEYS_SCREEN_HASH_LEN]);
int	keys_screen_verify(const uint8_t master[KEYS_MASTER_LEN], const char *pass,
	    const uint8_t hash[KEYS_SCREEN_HASH_LEN]);

/*
 * The stub->dom0 boot handoff: the stub travels the world master, the screen
 * hash, the disk key and the world's home key through a root-only channel
 * (an appended initrd, see KEYS_HANDOFF_FILE below), read once by the root
 * dom0 monitor and then wiped.  Explicit little-endian byte layout, not a
 * struct cast:
 *   magic(4) || version(4) || flags(4) || master(32) || screen_hash(32) ||
 *   disk_key(64) || home_key(64); KEYS_HANDOFF_LEN.
 * disk_key is the shared swmdata (layer-1) FDE volume key, which the stub
 * opened from this world's disk blob.  home_key is the key of the home
 * image the world opens, from its home blob, when it has one: flags says so
 * (KEYS_HANDOFF_HOME), and without it the field is zero: a clear flag
 * over a field that is not all zero is refused, never ignored.
 * The layout is fixed, so the handoff's length does not say which kind of
 * world booted.  keys_handoff_parse zeroes every output on any failure; the
 * caller owns the source buffer and must explicit_bzero it (it is secret)
 * after parsing.
 */
#define KEYS_HANDOFF_MAGIC	0x424d5753U	/* "SWMB" little-endian */
#define KEYS_HANDOFF_VERSION	3U	/* v3: + flags and the home key */
#define KEYS_HANDOFF_HOME	0x1U	/* flags: home_key is a key */
#define KEYS_HANDOFF_OFF_FLAGS	8
#define KEYS_HANDOFF_OFF_MASTER	(KEYS_HANDOFF_OFF_FLAGS + 4)
#define KEYS_HANDOFF_OFF_SCREEN	(KEYS_HANDOFF_OFF_MASTER + KEYS_MASTER_LEN)
#define KEYS_HANDOFF_OFF_DISK	(KEYS_HANDOFF_OFF_SCREEN + KEYS_SCREEN_HASH_LEN)
#define KEYS_HANDOFF_OFF_HOME	(KEYS_HANDOFF_OFF_DISK + KEYS_DISK_KEY_LEN)
#define KEYS_HANDOFF_LEN	(KEYS_HANDOFF_OFF_HOME + KEYS_HOME_KEY_LEN)
/* home_key NULL: the world has no home image. */
int	keys_handoff_build(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t screen_hash[KEYS_SCREEN_HASH_LEN],
	    const uint8_t disk_key[KEYS_DISK_KEY_LEN],
	    const uint8_t *home_key, uint8_t buf[KEYS_HANDOFF_LEN]);
/* *have_home says whether home_key_out holds a key (else it is zeroed). */
int	keys_handoff_parse(const uint8_t *buf, size_t len,
	    uint8_t master_out[KEYS_MASTER_LEN],
	    uint8_t screen_hash_out[KEYS_SCREEN_HASH_LEN],
	    uint8_t disk_key_out[KEYS_DISK_KEY_LEN],
	    uint8_t home_key_out[KEYS_HOME_KEY_LEN], int *have_home);

/*
 * The handoff CHANNEL: an appended initrd.  The stub serves a one-file newc
 * cpio to the kernel's EFI stub through the Linux initrd protocol
 * (LoadFile2 on the LINUX_EFI_INITRD_MEDIA vendor device path).  The kernel
 * unpacks it into the rootfs after its built-in initramfs, so the payload
 * appears as /KEYS_HANDOFF_FILE: a regular file, mode 0400, uid 0, gid 0,
 * exactly KEYS_HANDOFF_LEN bytes.  The root monitor reads it, overwrites it
 * with zeros and unlinks it.
 *
 * Not an EFI variable: after ExitBootServices a volatile variable is
 * read-only, so dom0 could not delete it and the master stayed in firmware
 * memory until reset.  The file sits in the rootfs root, not under /run,
 * /tmp, /dev, /proc or /sys, which PID 1 mounts over.
 *
 * keys_handoff_cpio lays the whole archive into out: the file entry, the
 * payload (keys_handoff_build, written in place, no other copy), and the
 * trailer, each padded to 4 bytes.  Freestanding: the stub links it.  0 on
 * success; -1 on a NULL argument (out untouched) or a failed payload
 * build (out zeroed).  out holds the master: the caller wipes it at last
 * use.
 */
#define KEYS_HANDOFF_FILE	"swm-handoff"
#define KEYS_HANDOFF_PATH	"/" KEYS_HANDOFF_FILE
#define KEYS_CPIO_HDR_LEN	110	/* "070701" + 13 fields of 8 hex */
#define KEYS_CPIO_ALIGN(n)	(((n) + 3) & ~(size_t)3)
#define KEYS_CPIO_TRAILER	"TRAILER!!!"
#define KEYS_HANDOFF_CPIO_LEN \
	(KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_HANDOFF_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_HANDOFF_LEN) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CPIO_TRAILER)))
int	keys_handoff_cpio(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t screen_hash[KEYS_SCREEN_HASH_LEN],
	    const uint8_t disk_key[KEYS_DISK_KEY_LEN],
	    const uint8_t *home_key, uint8_t out[KEYS_HANDOFF_CPIO_LEN]);

/*
 * byol's boot: the root's LUKS key as an initrd laid after dracut's, one
 * regular file, 0400 root, at the rootfs root, then the trailer.  dracut
 * opens the root with it by rd.luks.key=KEYS_ROOTKEY_PATH:/ ("/": the
 * initrd itself), and asks the passphrase when it does not open.  The key
 * is the disk key (KEYS_BLOB_DISK), a LUKS keyslot of the root's.  It
 * lives in the rootfs only until switch_root empties it.  Freestanding: the
 * byol stub links it.  0, or -1 on a NULL argument (out untouched).  out
 * holds the key: the caller wipes it at last use.
 */
/* byol's slot for the kernels. */
#define KEYS_RESCUE_USER	"rescue"
#define KEYS_RECOVERY_USER	"recovery"	/* D: swmtool recover's slot */
#define KEYS_BYOL_DIR		"EFI/scrotwmos"	/* byol's stub's, on the ESP */
#define KEYS_ROOTKEY_FILE	"swm-root.key"
#define KEYS_ROOTKEY_PATH	"/" KEYS_ROOTKEY_FILE
#define KEYS_ROOTKEY_CPIO_LEN \
	(KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_ROOTKEY_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_DISK_KEY_LEN) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CPIO_TRAILER)))
int	keys_rootkey_cpio(const uint8_t disk_key[KEYS_DISK_KEY_LEN],
	    uint8_t out[KEYS_ROOTKEY_CPIO_LEN]);

/*
 * The PCR both loaders measure into, before the image they start.  The
 * appliance's loader measures the digest of the boot image's signed
 * header (keys_image_hdr_digest) alone: the kernel, its initramfs and its
 * command line are in the image, and the config, the username and
 * keys.wrap are each a world's, so they would name the world booted.
 */
#define KEYS_TPM_PCR		8

/*
 * byol's TPM boot.  The stub hashes the kernel, the initrd (dracut's,
 * before the key's archive) and the command line (its file's bytes,
 * without the line ends after them), in that order, into PCR
 * KEYS_TPM_PCR, from zero; each kernel's sealed KEK,
 * KEYS_BYOL_DIR/<ver>/KEYS_BYOL_TPM_FILE, opens only with those and PCR 4
 * (the stub) and 7 (Secure Boot) as they were.  A boot the TPM opened
 * starts its session locked: the stub adds KEYS_BYOL_TPM_ARG to the
 * kernel's command line, after it measured it.  A boot the TPM and the
 * password opened (D) gets KEYS_BYOL_TPMPW_ARG: unlocked, and its seal
 * holds, so the seal service seals nothing.
 */
#define KEYS_BYOL_TPM_FILE	"tpm"
/*
 * An install's D before its first seal: the stub shows the phrase once,
 * when the file holds keys_phrase_mark of the master and keys.wrap.
 */
#define KEYS_BYOL_PHRASE_FILE	"phrase"
/*
 * byol D's halt when the TPM gives no key, in the stub's words; recover
 * looks for it in a root's tree's stub: a stub without it asks the
 * phrase (from before swmtool recover).
 */
#define KEYS_BYOL_RECOVER_NOTE	"recover from install stick"
#define KEYS_BYOL_TPM_PCRS	((1U << 4) | (1U << 7) | \
				    (1U << KEYS_TPM_PCR))
#define KEYS_BYOL_TPM_ARG	"swm.tpm=1"
#define KEYS_BYOL_TPMPW_ARG	"swm.tpm=2"	/* D: TPM and password */

/*
 * A world's config (KEYS_BLOB_CONFIG): its dom0.conf, dom0.fstab and
 * hostname, and the boot image it belongs to.  The blob's plaintext is four
 * fields, each le32(len) || bytes, in that order, and nothing after them.
 * conf and fstab are text: no NUL, and conf is not empty (every world names
 * its session_default); the hostname is 1 to KEYS_CONFIG_HOST_MAX bytes of
 * '.'-separated labels, each [A-Za-z0-9-] starting and ending alnum.  The
 * boot field is exactly KEYS_CONFIG_BOOT_LEN bytes, binary: the SHA-512 of
 * the encoded header of the slot's boot image (keys_image_hdr_digest), so
 * the stub refuses a config and a boot image that are not one pair -- a
 * torn update, or a blob put back from another.  keys_config_build writes the
 * plaintext (0 when a field does not pass, or outcap is short);
 * keys_config_parse checks it and points c at the fields inside pt (-1 on any
 * deviation).
 *
 * keys_config_cpio lays the archive the stub serves before the handoff: the
 * two directories the files live in (root, 0755, so the archive does not
 * rest on the image to have made them), then the first KEYS_CONFIG_NFILES
 * fields as regular files, root-owned, 0644, at fixed names (the boot
 * field is the stub's, never served) -- the stub never passes a stored
 * archive through -- then the boot partition when part is given
 * (KEYS_CONFIG_PART_FILE, below), then the trailer.  The kernel chowns
 * and chmods a directory entry even when it exists, so the archive, not
 * the image, sets /etc and /etc/scrotwmos to root 0755 at every boot:
 * keep the image in step.  Both
 * must be real directories in the image (a symlink would be replaced by an
 * empty directory).  The kernel
 * unpacks it after the image's own initramfs, so the world's files replace
 * the image's defaults.  Returns the archive's length, 0 on a bad field
 * or a short outcap.  Freestanding: the stub links all three.
 */
#define KEYS_CONFIG_CONF_MAX	16384
#define KEYS_CONFIG_FSTAB_MAX	4096
#define KEYS_CONFIG_HOST_MAX	63
#define KEYS_CONFIG_BOOT_LEN	64	/* KEYS_IMAGE_SHA_LEN: a SHA-512 */
#define KEYS_CONFIG_FW_LEN	64	/* keys_firmware_digest: a SHA-512 */
#define KEYS_CONFIG_MAX		(5 * 4 + KEYS_CONFIG_CONF_MAX + \
				 KEYS_CONFIG_FSTAB_MAX + KEYS_CONFIG_HOST_MAX + \
				 KEYS_CONFIG_BOOT_LEN + KEYS_CONFIG_FW_LEN)
#define KEYS_CONFIG_CONF_FILE	"etc/scrotwmos/dom0.conf"
#define KEYS_CONFIG_FSTAB_FILE	"etc/scrotwmos/dom0.fstab"
#define KEYS_CONFIG_HOST_FILE	"etc/hostname"
#define KEYS_CONFIG_ETC_DIR	"etc"
#define KEYS_CONFIG_CONF_DIR	"etc/scrotwmos"
/*
 * The boot partition: the one file of the archive that is not the
 * world's.  The GPT partition GUID of the ESP the stub was loaded from
 * (part: KEYS_GPT_GUID_LEN bytes, as its LoadedImage's device path holds
 * it in the hard-drive node), as text the way the kernel's uevent spells
 * PARTUUID=, and a newline.  The dom0 takes swmdata from that disk
 * (dom0_fstab.c).  The stub alone knows which disk it booted from, and
 * the initrd is served by the stub alone (initrd_foreign), so nothing
 * the stub does not trust names it.  With no GPT GUID to give (the ESP
 * on an MBR disk, a firmware that names no partition), part is NULL and
 * the file is not laid: the dom0 then looks for swmdata on every disk.
 */
#define KEYS_CONFIG_PART_FILE	"etc/scrotwmos/boot-partuuid"
#define KEYS_GPT_GUID_LEN	16
#define KEYS_CONFIG_PART_LEN	37	/* 8-4-4-4-12 hex, "\n" */
/*
 * The GUID at g as text, the kernel's way (%pUl): its first three fields
 * little-endian, the last two in byte order, lower-case hex, then "\n";
 * no NUL.  The stub's boot partition, and the dom0's GPT read of it.
 */
static inline void
keys_guid_text(const uint8_t g[KEYS_GPT_GUID_LEN],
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

#define KEYS_CONFIG_CPIO_MAX \
	(KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_ETC_DIR)) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_CONF_DIR)) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_CONF_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_CONFIG_CONF_MAX) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_FSTAB_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_CONFIG_FSTAB_MAX) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_HOST_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_CONFIG_HOST_MAX) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_PART_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_CONFIG_PART_LEN) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CPIO_TRAILER)))
/*
 * The fields, in order: conf, fstab, hostname -- the files, the first
 * KEYS_CONFIG_NFILES -- then the boot image's header digest, then the
 * machine's firmware's digest (keys_firmware_digest), the one firmware
 * blob this world takes: sealed under the world's own master, so another
 * world, which holds the disk key the blob is sealed under, cannot plant
 * firmware for it.  The firmware field is the one that may be left out
 * (len 0): a config written before it, or an install with no firmware --
 * then the stub serves none.  keys_config_build writes its frame only
 * when it is there.
 */
enum { KEYS_CONFIG_CONF, KEYS_CONFIG_FSTAB, KEYS_CONFIG_HOST,
    KEYS_CONFIG_BOOT, KEYS_CONFIG_FW, KEYS_CONFIG_NFIELDS };
#define KEYS_CONFIG_NFILES	KEYS_CONFIG_BOOT
struct keys_config {
	const uint8_t	*f[KEYS_CONFIG_NFIELDS];
	size_t		 len[KEYS_CONFIG_NFIELDS];
};
size_t	keys_config_build(const struct keys_config *c, uint8_t *out,
	    size_t outcap);
int	keys_config_parse(const uint8_t *pt, size_t len, struct keys_config *c);
size_t	keys_config_cpio(const struct keys_config *c, const uint8_t *part,
	    uint8_t *out, size_t outcap);

/*
 * The machine's firmware (KEYS_BLOB_FIRMWARE), picked per machine at
 * install or by swmtool firmware refresh.  keys_firmware_master derives
 * the 32 bytes a blob is named and sealed under from the disk key and the
 * blob's own digest: SHA-512(disk key || label || digest).  So every world
 * reaches the blob its config names, no master names it, and a refresh
 * writes a new blob beside the old: a world not resealed keeps its own.
 *
 * Its plaintext: KEYS_FIRMWARE_MAGIC, then records, each le16 name length,
 * the name (no NUL), le32 data length, the data; names strictly
 * increasing (memcmp, then length), each "lib/firmware/" and components
 * of [A-Za-z0-9._+-] (not "." or ".."), or one of the two early
 * microcode files, and no file's name the directory of the next.
 * keys_firmware_rec appends one record at out + *len, the magic first
 * when *len is 0, and sets *last to where the record starts; the caller
 * keeps both, 0 at first (0, or -1: a bad name, out of order, no room,
 * past KEYS_FIRMWARE_MAX, a *len no record ends at, or a *last that
 * starts no record ending at *len).  The order is checked against the
 * record at *last alone, so *last is trusted to be the one it left: a
 * wrong one that still parses can give a plaintext out of order, which
 * keys_firmware_cpio refuses.
 * keys_firmware_digest is SHA-512 of the plaintext, which each world's
 * config holds (KEYS_CONFIG_FW).
 *
 * keys_firmware_cpio checks the whole plaintext and lays the archive the
 * stub serves first in the initrd: for each file the directories above
 * it not laid yet (root, 0755), the file (root, 0644), then the trailer --
 * never a stored archive, so nothing but firmware lands in the rootfs (the
 * kernel unpacks it over the image's initramfs).  Never longer than
 * KEYS_FIRMWARE_CPIO_MAX: a plaintext of many deep names would make an
 * archive past it, refused.  out NULL: the length it needs.  Returns the archive's length, 0 on any deviation or a short
 * outcap.  Freestanding: the stub links it.
 */
/*
 * The plaintext's bound: the stub reads the blob off a plain ESP before
 * any tag is checked, so a bound keeps the record and cpio arithmetic
 * (32-bit sizes) safe and refuses early.  Not derived from a real set:
 * the x86_64 kernel's built-in drivers name ~11 MB in all; a host GPU
 * (amdgpu, nouveau's GSP at 63.6 MB) would need far more.
 */
#define KEYS_FIRMWARE_MAX	(256U * 1024 * 1024)
/* The archive's bound: the plaintext's and an eighth for the headers. */
#define KEYS_FIRMWARE_CPIO_MAX	(KEYS_FIRMWARE_MAX + KEYS_FIRMWARE_MAX / 8)
#define KEYS_FIRMWARE_MAGIC	"SWMFW001"
#define KEYS_FIRMWARE_MAGIC_LEN	8
#define KEYS_FIRMWARE_NAME_MAX	200
#define KEYS_FIRMWARE_DIR	"lib/firmware/"
/* Under it, a network card's firmware again: the net VM's, alone. */
#define KEYS_FIRMWARE_NETVM	"netvm/"
#define KEYS_FIRMWARE_UCODE_INTEL "kernel/x86/microcode/GenuineIntel.bin"
#define KEYS_FIRMWARE_UCODE_AMD	"kernel/x86/microcode/AuthenticAMD.bin"
void	keys_firmware_master(const uint8_t disk[KEYS_DISK_KEY_LEN],
	    const uint8_t fw[KEYS_CONFIG_FW_LEN],
	    uint8_t out[KEYS_MASTER_LEN]);
int	keys_firmware_rec(uint8_t *out, size_t cap, size_t *len,
	    size_t *last, const char *name, const uint8_t *data,
	    uint32_t dlen);
/*
 * The layout chosen at install: one well-known file on the ESP,
 * KEYS_KEYMAP_ESP, a compiled keymap the stub serves unread as
 * KEYS_KEYMAP_FILE, over the image's own keymap at that name.  Install
 * always writes it, US too; with none (an install from before), the
 * image's.  Bounded, never parsed: a changed one that loads is another
 * layout, one that does not is US (swm-wl).  Passwords are read in the
 * layout keys.wrap names (KEYS_LAYOUT_FILE).
 */
#define KEYS_KEYMAP_ESP		"keymap.xkb"
#define KEYS_KEYMAP_FILE	"etc/scrotwmos/keymap.xkb"
#define KEYS_KEYMAP_MAX		(256U << 10)
/*
 * The layout keys.wrap names, a line, beside the keymap: the dom0 reads
 * its passwords in the keymap's layout when it is there, as the stub
 * read them, and as US when not (a wrap from before).
 */
#define KEYS_LAYOUT_FILE	"etc/scrotwmos/password-layout"
#define KEYS_KEYMAP_CPIO_MAX \
	(KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_ETC_DIR)) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CONFIG_CONF_DIR)) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_KEYMAP_FILE)) + \
	 KEYS_CPIO_ALIGN((size_t)KEYS_KEYMAP_MAX) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_LAYOUT_FILE)) + \
	 KEYS_CPIO_ALIGN(KEYS_LAYOUT_NAME_MAX + 1) + \
	 KEYS_CPIO_ALIGN(KEYS_CPIO_HDR_LEN + sizeof(KEYS_CPIO_TRAILER)))
/*
 * The keymap km (0 to KEYS_KEYMAP_MAX bytes) as one newc archive: its
 * two directories and KEYS_KEYMAP_FILE, 0644, and with a layout (not
 * "") KEYS_LAYOUT_FILE, its name and a newline; no keymap, the layout
 * alone.  Its length; with out NULL the length it needs; 0 for a keymap
 * out of bounds, neither keymap nor layout, or outcap short.
 */
size_t	keys_keymap_cpio(const uint8_t *km, size_t len, const char *layout,
	    uint8_t *out, size_t outcap);
size_t	keys_firmware_cpio(const uint8_t *pt, size_t len, uint8_t *out,
	    size_t outcap);
void	keys_firmware_digest(const uint8_t *pt, size_t len,
	    uint8_t out[KEYS_CONFIG_FW_LEN]);

/*
 * The boot-blob envelope: a world's whole encrypted boot image on the ESP.
 * Length-prefixed, big-endian, deliberately minimal -- every field but the
 * ciphertext is fixed-size, so one length (ptlen) is all that is on the
 * wire:
 *
 *   [ver:1][salt:KEYS_SALT_LEN][nonce:KEYS_NONCE_LEN][ptlen:8 big-endian]
 *   [ ciphertext : ptlen ][ tag : KEYS_TAG_LEN ]
 *
 * The AEAD is the NaCl secretbox (XSalsa20-Poly1305) over the whole image,
 * run in constant memory.  The per-blob key is keys_blob_key(master,
 * filename, salt), so the master, the filename, and the salt all bind into
 * the key: a blob renamed, moved to another world, or whose
 * salt/nonce/ptlen/ciphertext is tampered derives a different key or fails
 * the Poly1305 tag and will not open.  Only ver sits outside the
 * authentication; a wrong ver is refused before any crypto.
 */
#define KEYS_BLOB_VERSION	1
#define KEYS_BLOB_HDR_LEN	(1 + KEYS_SALT_LEN + KEYS_NONCE_LEN + 8)
#define KEYS_BLOB_OVERHEAD	(KEYS_BLOB_HDR_LEN + KEYS_TAG_LEN)
/* The largest boot blob the stub reads: the signed image, sealed. */
#define KEYS_BOOT_BLOB_MAX	(512UL << 20)

/*
 * Seal plaintext into a boot-blob envelope (write path).  Generates a fresh
 * salt and nonce, derives the per-blob key from master+filename+salt, and
 * writes the envelope to out (outcap must be >= ptlen + KEYS_BLOB_OVERHEAD).
 * Returns the envelope length, or 0 on failure.
 */
size_t	keys_blob_seal(const uint8_t master[KEYS_MASTER_LEN],
	    const char *filename, const uint8_t *pt, size_t ptlen,
	    uint8_t *out, size_t outcap);

/*
 * Open a boot-blob envelope IN PLACE (read path -- the stub links this).
 * Parses the header, derives the key, and secretbox-opens the ciphertext
 * inside the blob buffer.  On success *pt_out points at the decrypted image
 * within blob and *ptlen_out is its length; the blob buffer must outlive
 * that use.  Returns 0, or -1 on a bad version, a size mismatch, or a
 * failed tag (wrong world/master, or tamper).  blob is rewritten in place
 * regardless of the result -- treat it as consumed.
 */
int	keys_blob_open(const uint8_t master[KEYS_MASTER_LEN],
	    const char *filename, uint8_t *blob, size_t bloblen,
	    uint8_t **pt_out, size_t *ptlen_out);

/*
 * Release signature over the boot image (Ed25519, NaCl crypto_sign).  The
 * AEAD binds the image to whoever holds the master; this binds it to the
 * offline RELEASE key, so even a master holder cannot make the stub run an
 * image the release did not sign.  The signature lives INSIDE the encrypted
 * blob (so it is opaque without the master): the blob plaintext is
 * keys_image_sign's output, which keys_blob_seal then encrypts.  The stub
 * trusts one baked-in public key.
 *
 * A signed image is [sig(64) || header(KEYS_IMAGE_HDR_LEN) || image].  The
 * header (struct keys_image_hdr, encoded one way, every field big-endian)
 * says what the release is: its version and date, a nonce, the signing
 * key's number, the architecture and handoff version it is for, and the
 * image's length and SHA-512.  The signature is over the SHA-512 of the
 * encoded header and lies outside it; the image is held to the digest in
 * the header.
 *
 * Layout (offset: field):
 *   0 magic "SWMR"      4 format u16      6 arch u16     8 handoff u16
 *  10 reserved u16 (0) 12 version u32    16 date u64 (UTC seconds)
 *  24 nonce[16]        40 keynum[8]      48 image_len u64
 *  56 image_sha512[64] 120 end
 */
#define KEYS_SIGN_PK_LEN	32
#define KEYS_SIGN_SK_LEN	64	/* seed(32) || public key(32) */
#define KEYS_SIG_LEN		64
#define KEYS_IMAGE_MAGIC	"SWMR"
#define KEYS_IMAGE_MAGIC_LEN	(sizeof(KEYS_IMAGE_MAGIC) - 1)
#define KEYS_IMAGE_FORMAT	1U
#define KEYS_IMAGE_HDR_LEN	120
#define KEYS_IMAGE_NONCE_LEN	16
#define KEYS_IMAGE_KEYNUM_LEN	8
#define KEYS_IMAGE_SHA_LEN	64
/* The whole of what precedes the image in a signed image. */
#define KEYS_IMAGE_PREFIX_LEN	(KEYS_SIG_LEN + KEYS_IMAGE_HDR_LEN)
/* Architectures, and this build's. */
#define KEYS_IMAGE_ARCH_X86_64	1U
#define KEYS_IMAGE_ARCH_AARCH64	2U
#if defined(__x86_64__)
#define KEYS_IMAGE_ARCH		KEYS_IMAGE_ARCH_X86_64
#elif defined(__aarch64__)
#define KEYS_IMAGE_ARCH		KEYS_IMAGE_ARCH_AARCH64
#else
#error "libkeys: no KEYS_IMAGE_ARCH for this architecture"
#endif
/*
 * The version as release/VERSION writes it, a.b.c, is the header's u32
 * packed (a << 16) | (b << 8) | c, b and c each up to 255: 0.0.1 is 1, and
 * a later release is a larger number.
 */
#define KEYS_IMAGE_VERSION_FMT	"%u.%u.%u"
#define KEYS_IMAGE_VERSION_ARGS(v)					\
	(unsigned int)((v) >> 16), (unsigned int)(((v) >> 8) & 0xff),	\
	(unsigned int)((v) & 0xff)
/*
 * keys_image_version reads s as the header's version: a whole number up
 * to UINT32_MAX, the u32 as it is, or a.b.c, packed (a up to 65535).
 * Digits only, no sign or space.  0, or -1 if s is neither.
 */
int	keys_image_version(const char *s, uint32_t *v);
/*
 * The handoff version of an image that takes none: a loader's, never one
 * the stub runs (swmstub.signed, installer.signed).  The release key's two
 * artifacts are told apart by it (keys_image_accept), so it is never the
 * stub's handoff version.
 */
#define KEYS_IMAGE_NO_HANDOFF	0U
_Static_assert(KEYS_IMAGE_NO_HANDOFF != KEYS_HANDOFF_VERSION,
    "a loader's image and a boot image are told apart by their handoff");

struct keys_image_hdr {
	uint16_t	format;
	uint16_t	arch;
	uint16_t	handoff;
	uint32_t	version;
	uint64_t	date;
	uint8_t		nonce[KEYS_IMAGE_NONCE_LEN];
	uint8_t		keynum[KEYS_IMAGE_KEYNUM_LEN];
	uint64_t	image_len;
	uint8_t		image_sha512[KEYS_IMAGE_SHA_LEN];
};

/*
 * The header, encoded (magic and a zero reserved field added) and decoded.
 * The decoder refuses a wrong magic, an unknown format or a reserved field
 * that is not zero: 0, or -1 with h zeroed.  The encoder is write path
 * (keys_admin.c, never in the signed stub); the decoder is read path.
 */
void	keys_image_hdr_encode(const struct keys_image_hdr *h,
	    uint8_t out[KEYS_IMAGE_HDR_LEN]);
int	keys_image_hdr_decode(const uint8_t in[KEYS_IMAGE_HDR_LEN],
	    struct keys_image_hdr *h);

/* A public key's number: the first KEYS_IMAGE_KEYNUM_LEN of its SHA-512. */
void	keys_image_keynum(const uint8_t pk[KEYS_SIGN_PK_LEN],
	    uint8_t out[KEYS_IMAGE_KEYNUM_LEN]);

/*
 * The SHA-512 of a signed image's encoded header -- what the signature is
 * over, and what the slot's config names (KEYS_CONFIG_BOOT).  -1 if len is
 * shorter than KEYS_IMAGE_PREFIX_LEN.  Read path: the stub links this.
 */
int	keys_image_hdr_digest(const uint8_t *signed_img, size_t len,
	    uint8_t out[KEYS_IMAGE_SHA_LEN]);

/*
 * Generate an Ed25519 signing keypair (real entropy via getentropy).  The
 * signing keys the appliance uses are made with this: the RELEASE key (signs
 * dom0 kernels; stashed offline) and the INSTALLER key (signs installer
 * kernels).  The ENDORSED CONFIG key, once designed to sign dom0.conf, is
 * retired: a world's dom0.conf is its sealed config blob, covered by the
 * world master only ("sealed, not signed"), and its private half in rescue
 * was dropped.
 *
 * KEY-SEPARATION INVARIANT (the whole trust model rests on it): the roles
 * are kept apart by the keys, one key per purpose (the signify way) -- the
 * release key signs the boot chain, the installer key installer kernels
 * and NOTHING else, and no two are EVER equal; each verifier pins exactly
 * one public key and rejects the others' signatures.  The boot chain is
 * two artifacts under the release key, told apart by the handoff its
 * header carries, which every verifier holds through keys_image_accept:
 * KEYS_HANDOFF_VERSION for a dom0 kernel the stub runs (dom0.signed),
 * KEYS_IMAGE_NO_HANDOFF for the stub itself (swmstub.signed), which it
 * must never run.  A loader never picks a key by the header.  Any other
 * new artifact type gets a key of its own -- otherwise one artifact could be
 * replayed where another is expected.
 *
 * sk is seed(32)||pk(32); the seed IS the private key.  keys_sign_keypair
 * cannot wipe sk (it is the caller's output buffer), so the CALLER must
 * explicit_bzero(sk) at last use and keep it off argv/env/logs and out of any
 * plaintext-on-disk path (the release key is stashed offline).
 * Write/provisioning path only; never linked into the
 * signed stub.  (tweetnacl's crypto_sign_keypair leaves its own expanded
 * scalar on its stack unwiped -- vendored byte-for-byte, accepted on the
 * provisioning host.)  0 on success, -1 on failure.
 */
int	keys_sign_keypair(uint8_t pk[KEYS_SIGN_PK_LEN],
	    uint8_t sk[KEYS_SIGN_SK_LEN]);

/*
 * A signify key (signify -G) as libkeys signs and verifies with it; the
 * release and installer keys are signify keys, made and kept as the
 * kernel key is.  keys_signify_seckey reads the secret key at path: its
 * passphrase applied (bcrypt_pbkdf, as signify does), its checksum held,
 * so a wrong passphrase or a damaged file is refused.  pass is NULL for a
 * key made without one (signify -n).  sk is seed || public key, as signify
 * keeps it; the caller wipes it.  keys_signify_pubkey reads the public key
 * at path.  Each returns 0, -1 (err says why, the key zeroed), and the
 * secret key -2 when it has a passphrase and pass is NULL, or none and
 * pass is not.  Write path.
 */
int	keys_signify_seckey(const char *path, const char *pass,
	    uint8_t sk[KEYS_SIGN_SK_LEN], char *err, size_t errlen);
int	keys_signify_pubkey(const char *path, uint8_t pk[KEYS_SIGN_PK_LEN],
	    char *err, size_t errlen);

/*
 * Sign image under sk into out, [sig || header || image]; out_cap must be
 * >= imglen + KEYS_IMAGE_PREFIX_LEN.  meta gives the version, date, arch
 * and handoff; the format, a fresh nonce, the key's number and the image's
 * length and SHA-512 are filled here.  image must not overlap out.  Returns
 * the signed length, or 0 on failure.  Write path (never in the signed
 * stub).
 */
size_t	keys_image_sign(const uint8_t sk[KEYS_SIGN_SK_LEN],
	    const struct keys_image_hdr *meta, const uint8_t *image,
	    size_t imglen, uint8_t *out, size_t out_cap);

/*
 * Verify a signed image (the decrypted blob plaintext) under pubkey: its
 * header decodes, names pubkey's number and the image's exact length, the
 * signature over the header's SHA-512 is good, and the image's SHA-512 is
 * the header's.  Then h is the header and the image is signed_img +
 * KEYS_IMAGE_PREFIX_LEN, h->image_len bytes: checked in place, not copied.
 * The signature alone: what an image is, its architecture and handoff, is
 * keys_image_accept's; a forged control's own check calls this.  Returns
 * 0, or -1 (h zeroed).  Read path -- the stub links this.
 */
int	keys_image_verify(const uint8_t pubkey[KEYS_SIGN_PK_LEN],
	    const uint8_t *signed_img, size_t signed_len,
	    struct keys_image_hdr *h);
/*
 * keys_image_verify, then the image is one handoff names, for this
 * architecture: KEYS_HANDOFF_VERSION a boot image, KEYS_IMAGE_NO_HANDOFF a
 * loader's (the stub, the installer).  Every loader and installer holds an
 * image with this, never with keys_image_verify alone.  0; -1 when the
 * signature does not verify, -2 when it is another architecture's or
 * handoff's (h zeroed for either).  Read path -- the stub links this.
 */
int	keys_image_accept(const uint8_t pubkey[KEYS_SIGN_PK_LEN],
	    const uint8_t *signed_img, size_t signed_len, uint32_t handoff,
	    struct keys_image_hdr *h);

/*
 * A backup place (keys_place.c): its own secret, the place master, and
 * two keys made with it, the manifest key (seals each copy's manifest)
 * and the names key (keys_copy_name), none derived from the world's
 * master, so the place outlives the box.  The generation goes up at
 * each password change (keys_place_rekey: a new place master; the
 * manifest and names keys never change, so no manifest is written at a
 * change).  Generations rank headers only.
 *
 * The header, a file on the place, KEYS_PLACE_HDR_LEN bytes:
 *   0 magic "SWMPLACE"  8 version u32  12 zero u32
 *  16 a container (KEYS_WRAP_BASE_LEN): one slot, the username empty (A
 *     and B share a place), KEYS_PLACE_ROUNDS, over the place master
 *  then a blob sealed under the place master: the manifest key, the
 *     names key, the generation, the home key, the home's label
 * keys_place_open takes the password (rescue), refusing a container of
 * another slot count or rounds before any bcrypt_pbkdf, or the place
 * master (the monitor, from the record).
 */
#define KEYS_PLACE_MAGIC	"SWMPLACE"
#define KEYS_PLACE_VERSION	1
#define KEYS_PLACE_KEY_LEN	32
#define KEYS_PLACE_ROUNDS	64
#define KEYS_PLACE_HDR_LEN	1138
struct keys_place {
	uint8_t		master[KEYS_PLACE_KEY_LEN];
	uint8_t		manifest[KEYS_PLACE_KEY_LEN];
	uint8_t		names[KEYS_PLACE_KEY_LEN];
	uint64_t	gen;
	uint8_t		home[KEYS_HOME_KEY_LEN];
	char		label[KEYS_DATA_ID_MAX + 1];
};
/* A new place for the home: random keys, generation 1.  0, or -1. */
int	keys_place_new(struct keys_place *p,
	    const uint8_t home[KEYS_HOME_KEY_LEN], const char *label);
/* A password change: a new place master, gen + 1. */
int	keys_place_rekey(struct keys_place *p);
/*
 * A password change that also revokes the old one's manifests: a new
 * place master, manifest key and names key, gen + 1.
 * The copies made before are kept by their pins (keys_pins).
 */
int	keys_place_rotate(struct keys_place *p);
/* The header under pass into out; its length, or 0. */
size_t	keys_place_header(const struct keys_place *p, const char *pass,
	    uint8_t *out, size_t cap);
/*
 * A header beside hdr, with no password: hdr's container, the same
 * password over the same master, and p's sealed part under p's master,
 * which must be the one hdr's container holds (the record's).  So the
 * world's share's copies, in a directory of a session's place, open with
 * that place's password.  Its length, or 0 (hdr not opening under p's
 * master).
 */
size_t	keys_place_header_beside(const uint8_t *hdr,
	    const struct keys_place *p, uint8_t *out, size_t cap);
/* A header opened by pass, or with pass NULL by master.  0, or -1. */
int	keys_place_open(const uint8_t *hdr, size_t len, const char *pass,
	    const uint8_t master[KEYS_PLACE_KEY_LEN], struct keys_place *p);
/*
 * A header checked with no password, as the monitor holds the place (the
 * record's p): its container one slot at the place's rounds, its sealed
 * part opening under p's master to p's generation, manifest and names
 * keys.  The slot itself opens only with the password.  0, or -1.
 */
int	keys_place_verify(const uint8_t *hdr, size_t len,
	    const struct keys_place *p);
/* 1 when a header's bytes are all zeros: none. */
int	keys_place_hdr_none(const uint8_t h[KEYS_PLACE_HDR_LEN]);

/*
 * The recovery phrase (keys_phrase.c): a 16-byte key derived from the
 * world's master, so the box keeps nothing for it and can show it again,
 * written as 12 words of the BIP-39 English list
 * (VENDOR/bip39-english.txt): its 128 bits and a 4-bit checksum, the
 * first four bits of the key's SHA-256, 11 bits a word, the first bit
 * first: BIP-39's words and checksum, not its seed.  A word is read
 * whole or by its first four letters or more, in any case, words apart
 * by any white space.  The words as keys_phrase_words writes them are
 * byol D's recovery: KEYS_RECOVERY_USER's password.
 */
#define KEYS_PHRASE_KEY_LEN	16
#define KEYS_PHRASE_WORDS	12
#define KEYS_PHRASE_MAX		(KEYS_PHRASE_WORDS * 9)	/* 8 letters, a gap */
/* The phrase's key from the master. */
void	keys_phrase_key(const uint8_t master[KEYS_MASTER_LEN],
	    uint8_t key[KEYS_PHRASE_KEY_LEN]);
/* The key as words, one space apart, NUL ended, into out. */
void	keys_phrase_words(const uint8_t key[KEYS_PHRASE_KEY_LEN],
	    char out[KEYS_PHRASE_MAX]);
/*
 * The words typed back to the key.  0; -1 for a word not on the list or
 * not 12 words, with the first bad word's number (1 to 12, or 13 for
 * one too many, 0 for too few) in *bad; -2 for a checksum that does not
 * match: a word wrong but on the list.  key zeroed on a failure.
 */
int	keys_phrase_parse(const char *s, uint8_t key[KEYS_PHRASE_KEY_LEN],
	    int *bad);
/* The words typed, as keys_phrase_words writes them: parse's return. */
int	keys_phrase_canon(const char *s, char out[KEYS_PHRASE_MAX],
	    int *bad);
/*
 * byol's phrase marker (KEYS_BYOL_PHRASE_FILE): the first
 * KEYS_PHRASE_MARK_LEN bytes of SHA-512(master || label || each D slot's
 * salt, in order).  Only the master's holder makes it, and D's slots made
 * again (recover, totp) change it: a marker kept from before shows
 * nothing.
 */
#define KEYS_PHRASE_MARK_LEN	32
void	keys_phrase_mark(const uint8_t master[KEYS_MASTER_LEN],
	    const struct keys_wrap *kw, uint8_t mark[KEYS_PHRASE_MARK_LEN]);

/*
 * The TOTP codes (keys_totp.c), byol's D, when on: two KEYS_TOTP_LEN
 * secrets, each enrolled on a phone, sealed after the KEK in each
 * kernel's sealed file (KEYS_TOTP_SEALED_LEN), so one unseal gives all.
 * The loader's: the stub shows its code before the prompt, and a fake
 * stub cannot, so no code or a wrong one says type nothing: power off.
 * The login's: typed first, before the username and the password, and
 * checked again after the password, so no password is tried without the
 * phone; the screen never shows it; swmtool recover takes none.
 * dom0's, when on: the same two, the box's (KEYS_TOTP_BOX_LEN), sealed
 * alone in KEYS_TOTP_ESP_FILE to the loader's PCRs with KEYS_TPM_PCR
 * empty, before the prompt (KEYS_TOTP_BOX_PCRS); every world asks the
 * same codes, the decoy too.  The TPM's seal is the one copy: a loader
 * that changes takes new secrets.  keys.wrap's mark says whether they are
 * on, and the seal's digest, under a MAC from the disk key, so a seal
 * taken off the ESP is seen after the unlock (keys_totp_mark_check).
 * RFC 6238: HMAC-SHA-1, KEYS_TOTP_STEP seconds, 6 digits.
 * keys_totp_time: seconds since 1970 of a UTC date and time.
 * keys_totp_b32: a secret as a phone takes it, KEYS_TOTP_B32_LEN
 * letters.  keys_totp_b32_decode: those letters back to the secret; -1
 * when not exactly KEYS_TOTP_B32_LEN base32 letters.
 */
#define KEYS_TOTP_LEN		20
#define KEYS_TOTP_STEP		30
#define KEYS_TOTP_B32_LEN	32	/* 160 bits, 5 a letter */
/* Sealed: the KEK, then the loader's secret, then the login's. */
#define KEYS_TOTP_SEALED_LEN	(KEYS_KEK_LEN + 2 * KEYS_TOTP_LEN)
/* dom0's: the loader's secret, then the login's. */
#define KEYS_TOTP_BOX_LEN	(2 * KEYS_TOTP_LEN)
#define KEYS_TOTP_ESP_FILE	"totp"
#define KEYS_TOTP_BOX_PCRS	KEYS_BYOL_TPM_PCRS
uint32_t	keys_totp(const uint8_t secret[KEYS_TOTP_LEN],
		    uint64_t unixtime);
uint64_t	keys_totp_time(unsigned int year, unsigned int mon,
		    unsigned int day, unsigned int hour, unsigned int min,
		    unsigned int sec);
size_t		keys_totp_b32(const uint8_t secret[KEYS_TOTP_LEN],
		    char out[KEYS_TOTP_B32_LEN + 1]);
int		keys_totp_b32_decode(const char *in,
		    uint8_t secret[KEYS_TOTP_LEN]);
/*
 * A code typed: six digits, spaces between them as a phone shows them,
 * the step of unixtime or one either side of it.  1 when it is this
 * secret's, else 0.
 */
int		keys_totp_check(const uint8_t secret[KEYS_TOTP_LEN],
		    const char *typed, uint64_t unixtime);
/*
 * dom0's mark in kw: keys_totp_mark sets it, on with seal the digest
 * (keys_hash) of KEYS_TOTP_ESP_FILE, off with seal NULL; its MAC under a
 * key from the disk key (a label of its own, as keys_firmware_master)
 * over kw's id, on and the digest.  One world's credential writes it: the
 * disk key is the box's.  keys_totp_mark_check, the stub's after the
 * unlock, seal the digest of KEYS_TOTP_ESP_FILE or NULL when there is
 * none: 1 on and the seal the one marked, 0 off with no seal, -1 a MAC
 * that fails, on with the seal gone or another, or off with a seal.
 * byol's keys.wrap has one too, off, under its own disk key; nothing
 * checks it there.
 */
void		keys_totp_mark(struct keys_wrap *kw,
		    const uint8_t disk[KEYS_DISK_KEY_LEN], int on,
		    const uint8_t *seal);
int		keys_totp_mark_check(const struct keys_wrap *kw,
		    const uint8_t disk[KEYS_DISK_KEY_LEN],
		    const uint8_t *seal);

/*
 * A world's file (keys_place.c): one in each place directory beside h0
 * and h1, KEYS_WORLD_LEN bytes whatever it holds.  It brings the
 * world's master to a new box:
 *   0 magic "SWMWORLD"  8 version u32  12 zero u32  16 id, 12 random
 *     bytes made at each seal
 *  28 the master sealed under the home key (the place's header gives it
 *     to the password)
 *     the master sealed under the phrase's key
 *     the body sealed under the master: its generation u64, its length
 *     u32, then that many bytes, the rest zeros to KEYS_WORLD_BODY_LEN
 * Each part is sealed under a name with the id in it, so parts of two
 * seals do not open as one file.  The generation is the writer's, the
 * monitor's job's time, so of two files the newer is told.  The home key
 * and the master never rotate, so a password change leaves the file as
 * it is.
 */
#define KEYS_WORLD_MAGIC	"SWMWORLD"
#define KEYS_WORLD_MAGIC_LEN	(sizeof(KEYS_WORLD_MAGIC) - 1)
#define KEYS_WORLD_VERSION	1
#define KEYS_WORLD_ID_LEN	12
#define KEYS_WORLD_HEAD_LEN	(8 + 4 + 4 + KEYS_WORLD_ID_LEN)
#define KEYS_WORLD_BODY_HDR	(8 + 4)	/* generation, length */
#define KEYS_WORLD_BODY_LEN	(64 * 1024)
#define KEYS_WORLD_PT_LEN	(KEYS_WORLD_BODY_HDR + KEYS_WORLD_BODY_LEN)
#define KEYS_WORLD_LEN		(KEYS_WORLD_HEAD_LEN + \
				    2 * (KEYS_MASTER_LEN + KEYS_BLOB_OVERHEAD) + \
				    KEYS_WORLD_BODY_HDR + KEYS_WORLD_BODY_LEN + \
				    KEYS_BLOB_OVERHEAD)
/*
 * The file of master, home and gen into out, its body the bodylen bytes
 * at pt + KEYS_WORLD_BODY_HDR, the rest of pt zeros: pt is the caller's
 * (KEYS_WORLD_PT_LEN bytes), so the plaintext stays where it keeps it,
 * and its head is written here.  Its length, or 0 (home all zeros too).
 */
size_t	keys_world_seal(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t home[KEYS_HOME_KEY_LEN], uint64_t gen,
	    uint8_t pt[KEYS_WORLD_PT_LEN], size_t bodylen, uint8_t *out,
	    size_t cap);
/*
 * The file opened by the home key, or with home NULL by the phrase's
 * key: the master into master, the generation into *gen, the body into
 * body (cap at least KEYS_WORLD_BODY_LEN), its length into *bodylen.
 * 0, or -1 (master, generation and the body's cap bytes zeroed); -2
 * when it is a world's file of another version than KEYS_WORLD_VERSION,
 * which another release reads.
 */
int	keys_world_open(const uint8_t *in, size_t len,
	    const uint8_t home[KEYS_HOME_KEY_LEN],
	    const uint8_t phrase[KEYS_PHRASE_KEY_LEN],
	    uint8_t master[KEYS_MASTER_LEN], uint64_t *gen, uint8_t *body,
	    size_t cap, size_t *bodylen);

/*
 * The place record (KEYS_BLOB_PLACE): the place's kind and address, an SMB
 * user and password, the place's keys and generation, and the screen hash
 * its header was last wrapped under.  KEYS_PLACE_PENDING: a password
 * change under way: place.master and gen the new ones, old the master
 * before, so a header of either opens and a redo has every key.  hdr: the
 * place's current header, the bytes h0 and h1 hold, so each job holds them
 * to it and writes again any it lost, both too, with no password; pending,
 * the new one, made at the change under the new password (the place may
 * not be there then), written as h1 then h0 at the place's next job, and
 * kept once the change is done.  It is sealed under the password at
 * KEYS_PLACE_ROUNDS and under the place master, both of which the record
 * holds a better key to (the screen hash at fewer rounds, the master
 * itself): it adds nothing to what the record opens.  Zeros only in a
 * record made before it was kept: the next unlock's re-wrap fills it.
 * Build refuses one the record's place does not verify.
 * KEYS_PLACE_UNCLEAN:
 * a copy ended uncleanly (the disk pulled, the VM killed, the power cut),
 * so the next copy scrubs its base before it builds on it.
 * KEYS_PLACE_TM_SET: F11 set the points' switch, on with KEYS_PLACE_TM_ON;
 * neither, dom0.conf's `points' decides; TM_ON alone is no record.  A
 * world with no place keeps them too: kind NONE, the version and the
 * flags, the rest zeros but the settings and the networks.  The settings:
 * F12's, the world's, KEYS_SETTINGS_LEN bytes at the end of version 2, a
 * place or none; each field 0 for not set (the dom0's default), the
 * block's unused bytes zeros.  The block's room holds one more of the
 * world's, never sent to the compositor: phrase, the wall clock's seconds
 * the recovery phrase was last shown (swmtool place phrase), 0 never; so
 * the record keeps its one size.  A release before it reads a block
 * holding the time as the default settings: a write there keeps the
 * defaults and loses the time.  The anchor: the copy the home's anchor was
 * last copied as, its hour and sequence, the SHA-512 of its sealed
 * manifest as the place holds it, and the anchor's inode, birth time
 * and size in the store; copy "" before the first.  Scrubbed: the wall
 * clock's seconds at the newest copy's last scrub, 0 before the first,
 * so the scrub runs once a day across boots.  KEYS_PLACE_REC_LEN bytes,
 * all zeros for none with no switch, no setting, no phrase's time and
 * no network set.  Parse: 0 (kind NONE for none, its TM flags, settings,
 * phrase's time and networks kept), or -1 with r zeroed.
 * KEYS_PLACE_REC_VERSION 4: the Wi-Fi networks after the
 * version 3 record; a version 3 record, KEYS_PLACE_REC_V3_LEN bytes,
 * reads with none.  Version 3: a password change's era before it,
 * pending: the old manifest and names keys (old_manifest, old_names), so
 * the place's next job pins the copies they open (keys_pins) with no key
 * that opens a header; zeros when none.  A version 2 record,
 * KEYS_PLACE_REC_V2_LEN bytes, reads with none.  Version 2: the
 * settings; a version 1 record, KEYS_PLACE_REC_V1_LEN bytes, reads with
 * the defaults.  Settings that do not read are the defaults too, the
 * rest of the record kept.
 */
#define KEYS_PLACE_REC_VERSION	4
#define KEYS_SETTINGS_LEN	512	/* every later setting's room too */
#define KEYS_SET_OFF		1
#define KEYS_SET_ON		2
#define KEYS_SET_FLAT		1	/* the pointer's profile */
#define KEYS_SET_ADAPTIVE	2
#define KEYS_SET_SPEED_MAX	21	/* speed (n - 11) / 10: -1.0 to 1.0 */
#define KEYS_SET_RATE_MAX	100	/* keys a second */
#define KEYS_SET_DELAY_MIN	100	/* ms */
#define KEYS_SET_DELAY_MAX	2000
#define KEYS_SET_CURSOR_MIN	16	/* px */
#define KEYS_SET_CURSOR_MAX	48	/* the cursor plane's 64 px, its tag */
/* The net VM's uplink, F5's mode: not set is WIRED (BUS_NET_MODE_*). */
#define KEYS_SET_UPLINK_WIRED	1
#define KEYS_SET_UPLINK_WIFI	2
#define KEYS_SET_UPLINK_WIRED_ONLY 3
#define KEYS_SET_UPLINK_WIFI_ONLY 4
#define KEYS_SET_UPLINK_BOTH	5
#define KEYS_SET_UPLINK_MAX	KEYS_SET_UPLINK_BOTH
struct keys_settings {
	uint8_t		speed;		/* 1 to KEYS_SET_SPEED_MAX */
	uint8_t		profile;	/* KEYS_SET_FLAT, _ADAPTIVE */
	uint8_t		natural;	/* KEYS_SET_OFF, _ON: scrolling */
	uint8_t		tap;		/* tap to click */
	uint8_t		left;		/* left-handed */
	uint8_t		rate;		/* 1 to KEYS_SET_RATE_MAX */
	uint16_t	delay;		/* KEYS_SET_DELAY_MIN to _MAX */
	uint16_t	cursor;		/* KEYS_SET_CURSOR_MIN to _MAX */
	uint8_t		uplink;		/* KEYS_SET_UPLINK_*: F5's mode */
	uint8_t		devvm;		/* KEYS_SET_ON: dev.vm's link first */
};
int	keys_settings_ok(const struct keys_settings *s);
#define KEYS_PLACE_NONE		0
#define KEYS_PLACE_USB		1
#define KEYS_PLACE_NFS		2
#define KEYS_PLACE_SMB		3
/* byol's: a directory the user mounted, "dir:/<path>" (no VM). */
#define KEYS_PLACE_DIR		4
#define KEYS_PLACE_ADDR_MAX	256
#define KEYS_PLACE_USER_MAX	64
#define KEYS_PLACE_PASS_MAX	128
#define KEYS_PLACE_PASS_MIN	1
#define KEYS_PLACE_PENDING	0x1
#define KEYS_PLACE_UNCLEAN	0x2	/* a copy ended uncleanly: scrub first */
#define KEYS_PLACE_TM_SET	0x4	/* F11 set the points' switch */
#define KEYS_PLACE_TM_ON	0x8	/* and set it on */
#define KEYS_PLACE_TM		(KEYS_PLACE_TM_SET | KEYS_PLACE_TM_ON)
#define KEYS_PLACE_FLAGS	(KEYS_PLACE_PENDING | KEYS_PLACE_UNCLEAN | \
				    KEYS_PLACE_TM)
#define KEYS_PLACE_MAN_HASH_LEN	64	/* SHA-512 */
#define KEYS_PLACE_ANCHOR_LEN	(KEYS_COPY_NAME_LEN + 16 + 8 + \
				    KEYS_PLACE_MAN_HASH_LEN + 8 + 8 + 8 + 8)
/*
 * The world's Wi-Fi networks: KEYS_WIFI_SLOTS fixed slots of
 * KEYS_WIFI_SLOT_LEN bytes, a slot all zeros empty.  Each its SSID (1 to
 * KEYS_WIFI_SSID_MAX bytes, any bytes, as the air carries it),
 * KEYS_WIFI_HIDDEN for a network that is asked for by name (a directed probe,
 * never otherwise), KEYS_WIFI_SAE for one saved as WPA3 alone, and its
 * passphrase, kept, not a PMK: 8 to KEYS_WIFI_PASS_MAX printable ASCII, the
 * SAE password, or to KEYS_WIFI_PSK_MAX the WPA2 passphrase.  Only an SAE
 * slot's password leaves the monitor; a WPA2 slot's goes as its PMK, bound to
 * its SSID.  Fixed and padded, so the record's length says nothing of how
 * many.
 */
#define KEYS_WIFI_SLOTS		16
#define KEYS_WIFI_SLOT_LEN	128
#define KEYS_WIFI_SSID_MAX	32
#define KEYS_WIFI_PASS_MIN	8
#define KEYS_WIFI_PASS_MAX	(KEYS_WIFI_SLOT_LEN - 3 - KEYS_WIFI_SSID_MAX)
#define KEYS_WIFI_HIDDEN	0x1
#define KEYS_WIFI_SAE		0x2
#define KEYS_WIFI_PSK_MAX	63	/* IEEE 802.11i: a passphrase */
#define KEYS_WIFI_LEN		(KEYS_WIFI_SLOTS * KEYS_WIFI_SLOT_LEN)
struct keys_wifi {
	uint8_t		ssid[KEYS_WIFI_SSID_MAX];
	uint8_t		ssid_len;	/* 0: the slot is empty */
	uint8_t		flags;		/* KEYS_WIFI_HIDDEN, KEYS_WIFI_SAE */
	char		pass[KEYS_WIFI_PASS_MAX + 1];
};
/*
 * WPA2's PMK for w, its SSID and passphrase: PBKDF2-HMAC-SHA1, 4096
 * rounds, 32 bytes (IEEE 802.11i, H.4), OpenBSD's pkcs5_pbkdf2.  0, or -1
 * for a slot that is no network.  The caller wipes out.
 */
#define KEYS_WIFI_PMK_LEN	32
int	keys_wifi_pmk(const struct keys_wifi *w,
	    uint8_t out[KEYS_WIFI_PMK_LEN]);
#define KEYS_PLACE_REC_V2_LEN	(16 + KEYS_PLACE_ADDR_MAX + \
				    KEYS_PLACE_USER_MAX + KEYS_PLACE_PASS_MAX + \
				    4 * KEYS_PLACE_KEY_LEN + 8 + \
				    KEYS_SCREEN_HASH_LEN + 8 + \
				    KEYS_PLACE_ANCHOR_LEN + \
				    KEYS_PLACE_HDR_LEN + KEYS_SETTINGS_LEN)
#define KEYS_PLACE_REC_V1_LEN	(KEYS_PLACE_REC_V2_LEN - KEYS_SETTINGS_LEN)
/* Version 3: the era before a rotation, pending. */
#define KEYS_PLACE_REC_V3_LEN	(KEYS_PLACE_REC_V2_LEN + 2 * KEYS_PLACE_KEY_LEN)
/* Version 4: the Wi-Fi networks after it. */
#define KEYS_PLACE_REC_LEN	(KEYS_PLACE_REC_V3_LEN + KEYS_WIFI_LEN)
struct keys_place_anchor {
	char		copy[KEYS_COPY_NAME_LEN + 1];	/* "": none yet */
	char		hour[16];
	uint64_t	seq;
	uint8_t		man[KEYS_PLACE_MAN_HASH_LEN];
	uint64_t	ino;
	uint64_t	size;
	int64_t		btime;		/* its birth, s */
	uint32_t	btime_ns;
};
struct keys_place_rec {
	uint32_t		kind;
	uint32_t		flags;
	uint8_t			old[KEYS_PLACE_KEY_LEN];	/* pending */
	/* Pending, a rotation's: the era before (keys_pins); zeros none. */
	uint8_t			old_manifest[KEYS_PLACE_KEY_LEN];
	uint8_t			old_names[KEYS_PLACE_KEY_LEN];
	char			addr[KEYS_PLACE_ADDR_MAX];
	char			user[KEYS_PLACE_USER_MAX];
	char			pass[KEYS_PLACE_PASS_MAX];
	struct keys_place	place;	/* master, manifest, names, gen */
	uint8_t			screen[KEYS_SCREEN_HASH_LEN];
	int64_t			scrubbed;	/* s, 0: none yet */
	struct keys_place_anchor anchor;
	uint8_t			hdr[KEYS_PLACE_HDR_LEN];	/* current */
	struct keys_settings	settings;
	struct keys_wifi	wifi[KEYS_WIFI_SLOTS];
	int64_t			phrase;	/* s it was last shown, 0 never */
};
int	keys_place_rec_build(const struct keys_place_rec *r, uint8_t *out);
int	keys_place_rec_parse(const uint8_t *in, size_t len,
	    struct keys_place_rec *r);

/*
 * A world's file's body: what a new box takes back of the world, its
 * record and its config.
 *   0 version u32  4 the record, KEYS_PLACE_REC_LEN (keys_place_rec_build)
 *   then the config's length u32 and keys_config_build's frame of it:
 *   dom0.conf and the hostname; no fstab and no firmware, the box's;
 *   the boot digest zeros, the new box's images carrying their own
 * The record is the place's, less what is this box's or this moment's:
 * the screen hash, the anchor, the scrub's time, a password change's
 * old keys, and every flag but F11's.
 */
#define KEYS_WORLD_STATE_VERSION	1
#define KEYS_WORLD_STATE_MAX	(4 + KEYS_PLACE_REC_LEN + 4 + \
				    KEYS_CONFIG_MAX)
struct keys_world_state {
	struct keys_place_rec	rec;
	size_t			conflen, hostlen;
	uint8_t			conf[KEYS_CONFIG_CONF_MAX];
	uint8_t			host[KEYS_CONFIG_HOST_MAX];
};
/*
 * The body of s into out (cap KEYS_WORLD_STATE_MAX), s's record stripped
 * in place: s is the caller's, where it keeps secrets.  Its length, or 0
 * (a config keys_config_build refuses).
 */
size_t	keys_world_state_build(struct keys_world_state *s, uint8_t *out,
	    size_t cap);
/* A body back into s.  0, or -1 (s zeroed). */
int	keys_world_state_parse(const uint8_t *in, size_t len,
	    struct keys_world_state *s);

/*
 * A copy's manifest, sealed with keys_blob_seal under the manifest key
 * and named for its copy (so a copy renamed does not open): its hour,
 * sequence and size, its chunk's shift, the copy's data runs, and one
 * hash for each chunk a data run touches, in chunk order
 * (keys_chunk_hash, the first KEYS_CHUNK_HASH_LEN bytes of SHA-512; a
 * chunk's holes are zeros in it); a chunk all hole has none.
 * The chunk is 1 << shift bytes, the least of 1 MiB to 16 MiB that keeps
 * the image at KEYS_MANIFEST_CHUNKS_MAX chunks (keys_manifest_shift): an
 * image up to 16 TiB.  keys_manifest_len: its plaintext's length, or 0
 * past the limits.  Parse: 0 with the runs (off and len, le64 each) and
 * the touched chunks' hashes pointed into pt, or -1; keys_manifest_expand
 * lays those out one a chunk, zeros for a chunk all hole, for the
 * readers that index by chunk.
 */
#define KEYS_MANIFEST_MAGIC	"SWMMANI1"
#define KEYS_CHUNK		(1U << 20)	/* the least chunk */
#define KEYS_CHUNK_SHIFT_MIN	20
#define KEYS_CHUNK_SHIFT_MAX	24		/* a READ's most */
#define KEYS_CHUNK_HASH_LEN	32
#define KEYS_MANIFEST_RUNS_MAX	(1U << 20)
#define KEYS_MANIFEST_CHUNKS_MAX (1U << 20)
struct keys_manifest {
	char		hour[16];
	uint64_t	seq;
	uint64_t	size;
	uint32_t	nruns;
	uint32_t	shift;		/* the chunk's: 1 << shift bytes */
};
void	keys_chunk_hash(const void *buf, size_t len,
	    uint8_t out[KEYS_CHUNK_HASH_LEN]);
/*
 * A place's pins: the file "pins" on the place, sealed under the current
 * manifest key and named "pins", listing the copies made under an
 * earlier manifest key: each copy's name, the SHA-512 of its sealed
 * manifest as the place holds it, and the era whose key opens that
 * manifest; the eras' keys follow.  A manifest that opens under the
 * current key is a copy's; one that opens only under an era's key is a
 * copy's only when its name and hash are pinned, so the old password,
 * which gives an old manifest key, seals no manifest a restore takes.  A
 * password change makes the next pins from the copies there (the old
 * header still on the place opens under the record's old master, and
 * gives the old manifest key), before the new headers are written.  An
 * era keeps its names key too: a copy of an hour is found by its name.
 *   0 magic "SWMPINS1"  8 eras u32  12 pins u32
 *  16 eras x (manifest key, names key: KEYS_PLACE_KEY_LEN each)
 *  then pins x (name KEYS_COPY_NAME_LEN, sha KEYS_PLACE_MAN_HASH_LEN,
 *     era u32)
 */
#define KEYS_PINS_MAGIC		"SWMPINS1"
#define KEYS_PINS_NAME		"pins"
#define KEYS_PINS_ERAS		16
#define KEYS_PINS_MAX		1024
#define KEYS_PIN_LEN		(KEYS_COPY_NAME_LEN + \
				    KEYS_PLACE_MAN_HASH_LEN + 4)
#define KEYS_PINS_ERA_LEN	(2 * KEYS_PLACE_KEY_LEN)
#define KEYS_PINS_PT_MAX	(16 + KEYS_PINS_ERAS * KEYS_PINS_ERA_LEN + \
				    KEYS_PINS_MAX * KEYS_PIN_LEN)
struct keys_pins_era {
	uint8_t		manifest[KEYS_PLACE_KEY_LEN];
	uint8_t		names[KEYS_PLACE_KEY_LEN];
};
struct keys_pin {
	char		name[KEYS_COPY_NAME_LEN + 1];
	uint8_t		sha[KEYS_PLACE_MAN_HASH_LEN];
	uint32_t	era;
};
struct keys_pins {
	uint32_t		neras, npins;
	struct keys_pins_era	era[KEYS_PINS_ERAS];
	struct keys_pin		pin[KEYS_PINS_MAX];
};
/* p sealed under key into out: its length, or 0 (out of shape, no room). */
size_t	keys_pins_seal(const uint8_t key[KEYS_PLACE_KEY_LEN],
	    const struct keys_pins *p, uint8_t *out, size_t cap);
/* Pins opened under key, in (consumed): 0, or -1. */
int	keys_pins_open(const uint8_t key[KEYS_PLACE_KEY_LEN], uint8_t *in,
	    size_t len, struct keys_pins *p);
/* The era of the copy name whose sealed manifest hashes to sha: NULL. */
const struct keys_pins_era *keys_pins_key(const struct keys_pins *p,
	    const char *name, const uint8_t sha[KEYS_PLACE_MAN_HASH_LEN]);
/* An era's keys added (once); its index, or -1: no room. */
int	keys_pins_era(struct keys_pins *p,
	    const uint8_t manifest[KEYS_PLACE_KEY_LEN],
	    const uint8_t names[KEYS_PLACE_KEY_LEN]);
/* A copy pinned to era; 0, or -1: no room, or a name out of shape. */
int	keys_pins_add(struct keys_pins *p, const char *name,
	    const uint8_t sha[KEYS_PLACE_MAN_HASH_LEN], uint32_t era);

/* A sealed manifest's SHA-512, as the place holds it: the anchor's man. */
void	keys_place_man_hash(const void *sealed, size_t len,
	    uint8_t out[KEYS_PLACE_MAN_HASH_LEN]);
/* The chunk's shift for an image of size bytes, or 0: past 16 TiB. */
uint32_t	keys_manifest_shift(uint64_t size);
/* The chunks of size at shift, every one: an expanded table's count. */
uint64_t	keys_manifest_nchunks(uint64_t size, uint32_t shift);
/* The chunks runs (off, len pairs, host order) touch at shift. */
uint64_t	keys_manifest_touched(const uint64_t *runs, uint32_t nruns,
	    uint32_t shift);
size_t	keys_manifest_len(uint32_t nruns, uint64_t size, uint32_t shift,
	    uint64_t touched);
/* Built from runs (host order) and one hash a chunk (zeros, all hole). */
size_t	keys_manifest_build(const struct keys_manifest *m,
	    const uint64_t *runs, const uint8_t *chunks, uint8_t *out,
	    size_t cap);
int	keys_manifest_parse(const uint8_t *pt, size_t len,
	    struct keys_manifest *m, const uint8_t **runs,
	    const uint8_t **chunks);
/*
 * The parsed manifest's hashes, one a chunk, into dense
 * (keys_manifest_nchunks of them, KEYS_CHUNK_HASH_LEN each), zeros for a
 * chunk all hole.  0, or -1.
 */
int	keys_manifest_expand(const struct keys_manifest *m,
	    const uint8_t *runs, const uint8_t *chunks, uint8_t *dense);
/* Run i of a parsed manifest's runs (le64 off, then len): off and len. */
void	keys_manifest_run(const uint8_t *runs, uint32_t i, uint64_t *off,
	    uint64_t *len);
/*
 * The chunks a parsed manifest's runs touch, each once, in order: a run
 * that starts in the chunk the run before ended in shares it.  next: 1
 * with the chunk's index in the image (*c) and its hash's in the
 * manifest's table (*k), or 0 past the last.  Its fields are its own.
 */
struct keys_chunk_walk {
	const void	*runs;
	int		 host;		/* host-order uint64s: the build's */
	uint32_t	 nruns, shift, i;
	uint64_t	 c, b, k, last;
};
void	keys_chunk_walk_init(struct keys_chunk_walk *w, const uint8_t *runs,
	    uint32_t nruns, uint32_t shift);
int	keys_chunk_walk_next(struct keys_chunk_walk *w, uint64_t *c,
	    uint64_t *k);

/*
 * A disk of swmdata past its first (keys_disk.c):
 * its first KEYS_MEMBER_TAG_LEN bytes are its tag, sealed (secretbox)
 * under a key from keys_member_master, from the disk key alone, so every
 * world reads it and nothing but the box opens it.  Its plaintext: a
 * magic, the disk's place (index, 1 on: the swmdata partition is 0) and
 * the join's length (count), then for each disk of the join its sectors,
 * model and serial (NUL-padded): the missing one is named from another's
 * tag.  Nothing of the sector is in clear: it reads as random to whoever
 * does not hold the key.  keys_member_seal: 0, or -1 (a bad
 * index or count, a string too long).  keys_member_open: 0, or -1 (not
 * this box's, changed, or not a tag), *m wiped then.
 */
#define KEYS_MEMBER_TAG_LEN	4096
#define KEYS_MEMBERS_MAX	8
#define KEYS_MEMBER_MODEL_LEN	41
#define KEYS_MEMBER_SERIAL_LEN	21
struct keys_member {
	uint8_t		index, count;
	struct {
		uint64_t	sectors;
		char		model[KEYS_MEMBER_MODEL_LEN];
		char		serial[KEYS_MEMBER_SERIAL_LEN];
	} d[KEYS_MEMBERS_MAX];
};
int	keys_member_seal(const uint8_t disk[KEYS_DISK_KEY_LEN],
	    const struct keys_member *m, uint8_t tag[KEYS_MEMBER_TAG_LEN]);
int	keys_member_open(const uint8_t disk[KEYS_DISK_KEY_LEN],
	    const uint8_t tag[KEYS_MEMBER_TAG_LEN], struct keys_member *m);

/*
 * A hot-plug disk of this world's (keys_disk.c): its first
 * KEYS_MEMBER_TAG_LEN bytes are its tag, a disk tag's framing sealed
 * under a key from the world master, so no other world and no thief
 * tells it from random.  Its plaintext: a magic, the disk's id (random,
 * made once) and its count, which goes up at each give; the world's
 * record of the disk (KEYS_BLOB_HOTPLUG) holds the count, so an older
 * copy is told.  keys_hotplug_seal: 0, or -1.
 * keys_hotplug_open: 0, or -1 (not this world's, changed, or not a tag),
 * *h wiped then.  keys_hotplug_key: the key of the crypt past the tag,
 * the id's under a label of its own, so it is no image's data key.
 * keys_hotplug_name: its record's file name, KEYS_BLOB_HOTPLUG's of the
 * id in hex.  Each 0, or -1.
 */
#define KEYS_HOTPLUG_ID_LEN	16
struct keys_hotplug {
	uint8_t		id[KEYS_HOTPLUG_ID_LEN];
	uint64_t	gen;
};
int	keys_hotplug_seal(const uint8_t master[KEYS_MASTER_LEN],
	    const struct keys_hotplug *h, uint8_t tag[KEYS_MEMBER_TAG_LEN]);
int	keys_hotplug_open(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t tag[KEYS_MEMBER_TAG_LEN], struct keys_hotplug *h);
int	keys_hotplug_key(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t id[KEYS_HOTPLUG_ID_LEN],
	    uint8_t key[KEYS_DATA_KEY_LEN]);
int	keys_hotplug_name(const uint8_t master[KEYS_MASTER_LEN],
	    const uint8_t id[KEYS_HOTPLUG_ID_LEN],
	    char out[KEYS_BLOB_NAME_LEN + 1]);

#endif /* LIBKEYS_KEYS_H */
