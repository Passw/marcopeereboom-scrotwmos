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
 * The unlock both boot stubs share (unlock.c): the prompt and its tries,
 * the sealed blobs off the ESP, and the initrd that carries a secret to
 * the kernel.  swmstub and byolstub link it; swminstall unlocks nothing.
 */
#ifndef SWMSTUB_UNLOCK_H
#define SWMSTUB_UNLOCK_H

#include "efi.h"
#include "lib/libkeys/keys.h"

#define UNLOCK_USER_MAX	(KEYS_WORLD_USER_MAX + 1)	/* typed + NUL */
#define UNLOCK_PASS_MAX	(KEYS_WORLD_PASS_MAX + 1)	/* typed + NUL */
#define UNLOCK_DIR_MAX	64	/* blob_read's dir, UTF-16 units */

/* keys.wrap refused at boot: r, keys_deserialize's (-2: KEYS_WRAP_OLDER). */
#define WRAP_REFUSED(r)	((r) == -2 ?				\
	u"?BAD DATA  ERROR -- " KEYS_WRAP_OLDER "\r\n" :		\
	u"?BAD DATA  ERROR -- keys.wrap is corrupt\r\n")

/*
 * The initrd the kernel takes through LoadFile2: a prefix (a pool buffer,
 * not secret: the firmware's archive, or dracut's initramfs), zeros to a
 * 4-byte boundary, then the secret archives, in the caller's static
 * buffer sec.  handoff_init names sec and its cap; handoff_prefix gives
 * the prefix, freed with the rest; handoff_offer serves the first len
 * bytes of sec, just before StartImage, or halts.
 */
void	handoff_init(EFI_BOOT_SERVICES *, uint8_t *sec, UINTN cap);
void	handoff_prefix(void *pool, UINTN len);
void	handoff_offer(EFI_SYSTEM_TABLE *, UINTN len);
/* Halt for good, the handoff and the stack wiped. */
void	unlock_halt(void) __attribute__((noreturn));

/*
 * USERNAME and PASSWORD until keys.wrap opens: DENY_TRIES, a wait that
 * doubles, then the lockout.  tpm, when not NULL, the key the TPM gave
 * back: the TPM-and-password slots are tried with it first (byolstub's
 * D).  codes, when not NULL, byolstub's TOTP codes (keys.h, "The TOTP
 * codes"), the caller's, with both secrets: show draws the loader's code
 * before READY., after a failed try, and again on an empty LOGIN CODE,
 * which costs no try; ok checks the login code, asked first, before the
 * username and the password, and again after the password: a code it
 * refuses fails the try.  The lockout wipes codes; a recovery slot
 * (swmtool recover's) opens nothing.  On success the slot, user and
 * master; live, when not NULL, runs first with the master and the
 * password, the one moment both are there (swmstub's screen hash).
 */
struct unlock_codes {
	uint8_t	loader[KEYS_TOTP_LEN];	/* the secret of the code shown */
	uint8_t	login[KEYS_TOTP_LEN];	/* the secret of the code typed */
	void	(*show)(EFI_SYSTEM_TABLE *, const uint8_t *loader);
	int	(*ok)(EFI_SYSTEM_TABLE *, const uint8_t *login,
		    const char *typed);
};
/*
 * The codes' show and ok (totp.c), byol's and dom0's: totp_show draws
 * the loader's code, the phone's, or the stub is not this one; totp_ok,
 * 1 when typed is the login secret's code now (keys_totp_check).
 * Hidden: the stubs take their addresses, which -fPIC reaches by the GOT
 * else (rng_buf, efi.h).
 */
void	totp_show(EFI_SYSTEM_TABLE *, const uint8_t *loader)
	    __attribute__((visibility("hidden")));
int	totp_ok(EFI_SYSTEM_TABLE *, const uint8_t *login, const char *typed)
	    __attribute__((visibility("hidden")));
int	unlock(EFI_SYSTEM_TABLE *, const struct con_look *, const CHAR16 *warn,
	    const struct keys_wrap *, char user[UNLOCK_USER_MAX],
	    uint8_t master[KEYS_MASTER_LEN], const uint8_t *tpm,
	    struct unlock_codes *codes,
	    void (*live)(const uint8_t *, const char *, void *), void *arg);

/*
 * A sealed blob off the ESP: dir (UTF-16, "" for the root) and its name
 * derived from the master, kind and user; at most cap bytes of plaintext,
 * opened in place.  0 with the plaintext at *pt, *len; -1 when it is not
 * there; -2 when it does not open.  A *blob not NULL is the caller's to
 * blob_free.
 */
int	blob_read(EFI_HANDLE, EFI_SYSTEM_TABLE *, const CHAR16 *dir,
	    const uint8_t master[KEYS_MASTER_LEN], int kind, const char *user,
	    size_t cap, void **blob, UINTN *blob_len, uint8_t **pt,
	    size_t *len);
void	blob_free(EFI_SYSTEM_TABLE *, void *blob, UINTN blob_len);

#endif /* SWMSTUB_UNLOCK_H */
