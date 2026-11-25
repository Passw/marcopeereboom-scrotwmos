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
 * swmstub: the scrotwmos M6 appliance boot stub.
 *
 * The EFI stub that prompts username + password, unwraps keys.wrap,
 * derives a per-world boot blob's filename and key, authenticates and
 * decrypts it, and chainloads it -- with no filesystem code of its own
 * (it reads files off the ESP FAT through the firmware).
 * See swmstub(8).
 *
 * The credential prompt reads username (echoed) and password (no echo,
 * the OpenBSD getpass idiom) off the firmware console.
 * Pre-ExitBootServices there is no mlock, no dumpable flag, no process
 * teardown to lean on, so the whole secret discipline reduces to one
 * rule: the password lives in a single buffer and is wiped the instant
 * we are done with it.
 *
 * One residual we cannot close and do not pretend to: the firmware's own
 * console input implementation buffered every keystroke in its memory,
 * which the stub cannot reach or wipe before ExitBootServices.  That is
 * an accepted boundary of a pre-boot credential prompt, not a leak this
 * code can fix.
 *
 * Credentials are ASCII.  The stub and the installer must derive the
 * same key bytes from the same typed password; non-ASCII input invites a
 * Unicode-normalization mismatch (one glyph, two byte strings, no
 * unlock), so the console accepts only printable ASCII and ignores the
 * rest.
 */
#include "unlock.h"
#include "lib/libtpm/tpm2.h"

/* The firmware entry point; no C caller, so declare it to satisfy
 * -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

/*
 * The Design A boot handoff: master + screen hash + the swmdata disk key +
 * the world's home key (when it has one), as a one-file cpio the kernel
 * unpacks into its rootfs (keys.h KEYS_HANDOFF_FILE), where the dom0
 * monitor reads it once and destroys it.  This is the deliberate, ratified exception to the stub's "inherit
 * no secret" rule.
 *
 * The channel is the Linux initrd protocol, served by unlock.c
 * (handoff_offer): the kernel takes it as its initrd, and it is wiped
 * the moment it is copied, and on every halt.
 *
 * The buffer is two archives back to back: the world's config
 * (config_build: its dom0.conf, fstab and hostname, over the image's
 * defaults, and the partition the stub came from) and then the handoff.
 * The kernel unpacks them in turn.  The machine's firmware, when the ESP
 * holds it (firmware_build), goes first, from a pool buffer of its own:
 * the early microcode loader looks at the start of the initrd.
 */
static struct {
	size_t			len;	/* the bytes of buf in use */
	uint8_t			buf[KEYS_CONFIG_CPIO_MAX +
				    KEYS_KEYMAP_CPIO_MAX +
				    KEYS_HANDOFF_CPIO_LEN];
	int			fw_want;	/* the config names firmware */
	uint8_t			fw_dg[KEYS_CONFIG_FW_LEN];	/* its digest */
} handoff;

/*
 * The world's config: its sealed blob, named from the master and the
 * username (each slot has its own), opened, checked field by field
 * (keys_config_parse), and laid as the first archive -- three fixed files,
 * never a stored archive.  Its boot field, the digest of the header of the
 * boot image it belongs to, goes to boot, for the caller to hold that
 * image to.  Every world has one; with none, or one that does not open or
 * parse, the ESP was tampered with or the install is broken, and the
 * image's defaults are no world's settings: -1, and the caller halts.
 * The ESP's partition GUID rides with it (esp_part, keys.h
 * KEYS_CONFIG_PART_FILE): the dom0 takes swmdata from the disk the stub
 * came from, not from another install's disk beside it.  With none to
 * give, none is laid, and nothing is said: the dom0 says where it
 * looked.
 */
static int
config_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN], const char *user,
    uint8_t boot[KEYS_CONFIG_BOOT_LEN])
{
	struct keys_config	 c;
	UINT8			 part[KEYS_GPT_GUID_LEN];
	void			*blob;
	UINTN			 blob_len;
	uint8_t			*pt;
	size_t			 len;

	if (blob_read(image, st, u"", master, KEYS_BLOB_CONFIG, user,
	    KEYS_CONFIG_MAX, &blob, &blob_len, &pt, &len) == 0 &&
	    keys_config_parse(pt, len, &c) == 0) {
		handoff.len = keys_config_cpio(&c, esp_part(image, st,
		    part) == 0 ? part : NULL, handoff.buf,
		    KEYS_CONFIG_CPIO_MAX);
		memcpy(boot, c.f[KEYS_CONFIG_BOOT], KEYS_CONFIG_BOOT_LEN);
		if ((handoff.fw_want = c.len[KEYS_CONFIG_FW] != 0))
			memcpy(handoff.fw_dg, c.f[KEYS_CONFIG_FW],
			    KEYS_CONFIG_FW_LEN);
	}
	blob_free(st, blob, blob_len);
	return (handoff.len > 0 ? 0 : -1);
}

/*
 * The layout chosen at install (doc/design-settings.md, decision 3): the
 * ESP's KEYS_KEYMAP_ESP, a compiled keymap, laid unread as
 * KEYS_KEYMAP_FILE after the world's config, over the image's own keymap
 * at that name.  Install always writes it; no file (an install from
 * before), or one out of bounds: nothing laid, the image's.  It is
 * never parsed here: a changed one is another layout, or US where it
 * does not load (swm-wl).  The prompt reads its keys in the layout
 * keys.wrap names (con_layout), laid beside it (KEYS_LAYOUT_FILE): the
 * dom0 reads its passwords as this prompt read them.
 */
static void
keymap_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const char *layout)
{
	void	*km = NULL;
	UINTN	 len = 0;
	size_t	 n;

	/* No keymap: the layout laid alone, the dom0 still told. */
	if (esp_read(image, st, u"" KEYS_KEYMAP_ESP, KEYS_KEYMAP_MAX, &km,
	    &len) != EFI_SUCCESS) {
		km = NULL;
		len = 0;
	}
	n = keys_keymap_cpio(km, len, layout, handoff.buf + handoff.len,
	    sizeof(handoff.buf) - handoff.len);
	handoff.len += n;
	if (km != NULL)
		st->BootServices->FreePool(km);
}

/*
 * The machine's firmware (KEYS_BLOB_FIRMWARE): the blob this world's
 * config names, named and keyed from the disk key and that digest
 * (keys_firmware_master), so a refresh's new blob leaves it be.  Checked
 * and laid as an archive by keys_firmware_cpio, never passed through -- only
 * when this world's config names it by its digest (KEYS_CONFIG_FW), which
 * the world's own master sealed: every world holds the disk key, so the
 * digest is what keeps one world from planting firmware for another, or
 * a hand on the ESP from removing or rolling it back.  A config that
 * names none: none read, silent.  One named that is not there, does not
 * open, is not the digest's or does not check: boots on without it, said
 * -- the box still runs, only without the devices that need it.
 */
static void
firmware_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t disk_key[KEYS_DISK_KEY_LEN])
{
	uint8_t		 fwm[KEYS_MASTER_LEN], dg[KEYS_CONFIG_FW_LEN];
	void		*blob, *out;
	UINTN		 blob_len;
	uint8_t		*pt;
	size_t		 len, need = 0;
	int		 rc, laid = 0;

	if (!handoff.fw_want)
		return;
	keys_firmware_master(disk_key, handoff.fw_dg, fwm);
	rc = blob_read(image, st, u"", fwm, KEYS_BLOB_FIRMWARE, NULL,
	    KEYS_FIRMWARE_MAX, &blob, &blob_len, &pt, &len);
	explicit_bzero(fwm, sizeof(fwm));
	if (rc == 0) {
		keys_firmware_digest(pt, len, dg);
		if (memcmp(dg, handoff.fw_dg, sizeof(dg)) != 0)
			rc = -2;
	}
	if (rc == 0 && (need = keys_firmware_cpio(pt, len, NULL, 0)) > 0 &&
	    st->BootServices->AllocatePool(EfiLoaderData, need, &out) ==
	    EFI_SUCCESS) {
		if (keys_firmware_cpio(pt, len, out, need) == need) {
			handoff_prefix(out, need);
			laid = 1;
		} else
			st->BootServices->FreePool(out);
	}
	if (!laid)
		puts16(st, u"** FIRMWARE FAILED -- BOOTING WITHOUT **\r\n");
	blob_free(st, blob, blob_len);
}

/*
 * Build the handoff, after the config and the mark (disk_take): the
 * master, the screen hash, the disk key and the home key, if any.  A
 * failure warns and returns with no handoff laid (the config alone is
 * served); the caller boots on, and dom0 then keeps its data shut.
 * Every other secret buffer is wiped before return.  handoff_offer
 * serves the archive later.
 */
static void
handoff_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t screen_hash[KEYS_SCREEN_HASH_LEN],
    const uint8_t disk_key[KEYS_DISK_KEY_LEN])
{
	void		*hblob;
	UINTN		 hblob_len;
	uint8_t		*home_key;
	size_t		 home_len = 0;

	/*
	 * The world's home key, when it has a home (the A/B world, rescue);
	 * a decoy VM has none.  Its absence or failure is silent, the same
	 * as none: the screen must not say that this world has a home, and
	 * dom0 refuses the session that needs one and logs it.
	 */
	if (blob_read(image, st, u"", master, KEYS_BLOB_HOME, NULL,
	    KEYS_HOME_KEY_LEN, &hblob, &hblob_len, &home_key, &home_len) != 0 ||
	    home_len != KEYS_HOME_KEY_LEN)
		home_key = NULL;
	if (keys_handoff_cpio(master, screen_hash, disk_key, home_key,
	    handoff.buf + handoff.len) != 0)
		puts16(st, u"** HANDOFF FAILED -- NO DATA UNLOCK **\r\n");
	else
		handoff.len += KEYS_HANDOFF_CPIO_LEN;
	blob_free(st, hblob, hblob_len);
}

/*
 * The disk key (D1: the same in every world), sealed per world on the
 * ESP under a master-derived name, and with it keys.wrap's TOTP mark
 * checked against seal, the digest of the TOTP seal codes_take read
 * (NULL: none), on every boot: every world has a disk blob, so one that
 * does not open leaves the mark unchecked, and halts as a mark that
 * fails does.  On with the seal gone or another, off with a seal there,
 * or a MAC that fails: a seal taken off the ESP took the codes off the
 * prompt, one put on shows codes not the phone's.  The key in *blob, for
 * blob_free; NULL said, the caller's to halt.
 */
static uint8_t *
disk_take(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN], const struct keys_wrap *kw,
    const uint8_t *seal, void **blob, UINTN *blob_len)
{
	uint8_t	*disk_key;
	size_t	 disk_len;

	if (blob_read(image, st, u"", master, KEYS_BLOB_DISK, NULL,
	    KEYS_DISK_KEY_LEN, blob, blob_len, &disk_key, &disk_len) != 0 ||
	    disk_len != KEYS_DISK_KEY_LEN) {
		blob_free(st, *blob, *blob_len);
		puts16(st, u"totp: disk key failed; codes not checked; "
		    u"power off\r\n");
		return (NULL);
	}
	if (keys_totp_mark_check(kw, disk_key, seal) < 0) {
		blob_free(st, *blob, *blob_len);
		puts16(st, u"totp: codes gone; tampering suspected; "
		    u"power off\r\n");
		return (NULL);
	}
	return (disk_key);
}

/* The unlock's one moment with the password: the screen-unlock hash. */
struct screen {
	uint8_t	hash[KEYS_SCREEN_HASH_LEN];
	int	ok;
};

static void
screen_live(const uint8_t *master, const char *pass, void *arg)
{
	struct screen	*sc = arg;

	sc->ok = keys_screen_hash(master, pass, sc->hash) == 0;
}

/*
 * dom0's TOTP codes (keys.h, "The TOTP codes"), when on: the box's two
 * secrets, sealed in KEYS_TOTP_ESP_FILE to this loader with KEYS_TPM_PCR
 * empty, unsealed into codes before the prompt.  Then the cap, on every
 * boot with a TPM, a file or none, whatever the read or the TPM said, so
 * the booted image unseals no seal, one put back after either.  The
 * file's digest in seal, for keys.wrap's mark after the unlock
 * (disk_take).  No file: NULL, and the mark says whether one was taken
 * off.  A file not read, one the TPM does not open, or a cap that fails
 * halts: the prompt without the codes is the password alone, and a TPM
 * that gave none says its last command and response code.  The way back
 * is the install stick's swmtool unlock, then totp off.
 */
#define TOTP_BACK	u"; power off\r\nfrom the stick: swmtool unlock, " \
			    u"then totp off\r\n"
#define TOTP_NOCODE	u"totp: TPM gave no code: command 0x"
#define TOTP_RC		u", rc 0x"
#define TOTP_HEX	u"00000000"
#define LEN16(s)	(sizeof(s) / sizeof(CHAR16) - 1)

/* v as TOTP_HEX's 8 hex digits at b. */
static void
hex16(CHAR16 *b, UINT32 v)
{
	int	i;

	for (i = 7; i >= 0; i--, v >>= 4)
		b[i] = u"0123456789abcdef"[v & 0xf];
}

static struct unlock_codes *
codes_take(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    struct unlock_codes *codes, uint8_t seal[KEYS_HASH_LEN])
{
	EFI_BOOT_SERVICES *bs = st->BootServices;
	uint8_t		 sec[KEYS_TOTP_BOX_LEN];
	void		*buf;
	UINTN		 len, got = 0;
	EFI_STATUS	 s;
	const CHAR16	*why;
	CHAR16		 nocode[] = TOTP_NOCODE TOTP_HEX TOTP_RC TOTP_HEX
			    TOTP_BACK;
	UINT32		 tw[2] = { 0, 0 };
	int		 u = -1, cap;

	s = esp_read(image, st, u"" KEYS_TOTP_ESP_FILE, TPM2_SEALED_MAX, &buf,
	    &len);
	if (s == EFI_SUCCESS) {
		keys_hash(seal, buf, len);
		u = tpm_unseal(bs, buf, len, sec, sizeof(sec), &got, tw);
		bs->FreePool(buf);
		if (u == 0 && got == sizeof(sec)) {
			memcpy(codes->loader, sec, KEYS_TOTP_LEN);
			memcpy(codes->login, sec + KEYS_TOTP_LEN,
			    KEYS_TOTP_LEN);
		}
		explicit_bzero(sec, sizeof(sec));
		stack_wipe();
	}
	cap = tpm_tcg2(bs) == (EFI_TCG2_PROTOCOL *)0 || tpm_cap(bs) == 0;
	if (s == EFI_NOT_FOUND && cap)
		return (NULL);
	if (s == EFI_NOT_FOUND)
		why = u"totp: PCR 8 cap failed; power off\r\n";
	else if (s != EFI_SUCCESS)
		why = u"totp: seal not read; tampering suspected" TOTP_BACK;
	else if (u == -2)
		why = u"totp: boot changed since seal; tampering "
		    u"suspected" TOTP_BACK;
	else if (u != 0 || got != sizeof(sec)) {
		hex16(nocode + LEN16(TOTP_NOCODE), tw[0]);
		hex16(nocode + LEN16(TOTP_NOCODE) + LEN16(TOTP_HEX) +
		    LEN16(TOTP_RC), tw[1]);
		why = nocode;
	} else if (!cap)
		why = u"totp: PCR 8 cap failed; power off\r\n";
	else
		return (codes);
	explicit_bzero(codes, sizeof(*codes));
	puts16(st, why);
	unlock_halt();
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	void		*keys;
	struct keys_wrap kw;
	UINTN		 keys_len;
	EFI_STATUS	 s;
	int		 rc, r;
	uint8_t		 master[KEYS_MASTER_LEN];
	struct screen	 sc;
	char		 user[UNLOCK_USER_MAX];
	void		*blob;
	UINTN		 blob_len;
	uint8_t		*signed_pt;	/* [sig || header || image], in blob */
	size_t		 signed_len;
	uint8_t		*image_pt;	/* the verified image, in blob */
	size_t		 image_len;
	uint8_t		 boot[KEYS_CONFIG_BOOT_LEN];	/* the config's pair */
	uint8_t		 hdg[KEYS_IMAGE_SHA_LEN];	/* the image's */
	struct keys_image_hdr ihdr;
	EFI_HANDLE	 child;
	struct unlock_codes codes = { .show = totp_show, .ok = totp_ok };
	struct unlock_codes *with;
	uint8_t		 seal[KEYS_HASH_LEN];		/* the TOTP seal's */
	void		*dblob;
	UINTN		 dblob_len;
	uint8_t		*disk_key;			/* in dblob */
	static const struct con_look look = CON_LOOK_APPLIANCE;

	rt_init(st->BootServices);	/* the firmware-pool heap libkeys uses */
	handoff_init(st->BootServices, handoff.buf, sizeof(handoff.buf));
	/*
	 * The firmware arms a 5-minute watchdog before it starts a boot option
	 * (UEFI 2.x, 3.1.2): at the prompt it would reset the box, and a halt
	 * would become a reset and the next boot option.  Off.
	 */
	(void)st->BootServices->SetWatchdogTimer(0, 0, 0, (CHAR16 *)0);

	welcome(st, &look, pinned_warning());	/* a TEST key's warning */

	/*
	 * Read the key container off the ESP through the firmware.  It holds
	 * only wrapped (ciphertext) key material -- not a secret in the clear
	 * -- so no wipe is owed here; the unwrapped master in the crypto slice
	 * will be.  Without it there is nothing to unlock, so a failure halts.
	 */
	s = esp_read(image, st, u"keys.wrap", ESP_KEYS_MAX, &keys, &keys_len);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- "
		    u"cannot read keys.wrap\r\n");
		unlock_halt();
	}

	/* Parse the container into kw, then release the raw buffer. */
	if ((r = keys_deserialize(&kw, keys, keys_len)) != 0) {
		st->BootServices->FreePool(keys);
		puts16(st, WRAP_REFUSED(r));
		unlock_halt();
	}
	st->BootServices->FreePool(keys);
	/* Its credentials read in the layout keys.wrap names. */
	con_layout(kw.layout);

	/*
	 * The unlock (unlock.c).  Design A boot handoff: at the one
	 * point where the master and the typed password are both live,
	 * screen_live computes the screen-unlock hash, a salted bcrypt of the
	 * password (the salt derives from the master, so no RNG and no salt
	 * travels).  handoff_build then builds the handoff archive (master,
	 * hash, the swmdata disk key and the home key); handoff_offer serves
	 * it to the kernel as its initrd just before StartImage.  A failure
	 * to BUILD it is non-fatal: the box still boots, only without a
	 * data-unlock capability for the OS.  The later stack_wipe() still
	 * scrubs the stack copies before LoadImage.
	 */
	sc.ok = 0;
	with = codes_take(image, st, &codes, seal);
	(void)unlock(st, &look, pinned_warning(), &kw, user, master, NULL, with,
	    screen_live, &sc);
	explicit_bzero(&codes, sizeof(codes));

	/*
	 * Unlocked.  The username typed is the world selector, and the
	 * screen must not keep it: wipe it now, before any line that follows
	 * (a halt's reason, a warning the boot goes on without) is printed.
	 */
	(void)st->ConOut->ClearScreen(st->ConOut);

	/*
	 * The world's config first (config_build).  Without it no world
	 * boots: halt, with the text of any other failure after the unlock.
	 */
	if (config_build(image, st, master, user, boot) != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		explicit_bzero(master, sizeof(master));
		explicit_bzero(user, sizeof(user));
		explicit_bzero(&sc, sizeof(sc));
		stack_wipe();
		unlock_halt();
	}
	keymap_build(image, st, kw.layout);
	if ((disk_key = disk_take(image, st, master, &kw, with != NULL ? seal :
	    NULL, &dblob, &dblob_len)) == NULL) {
		explicit_bzero(master, sizeof(master));
		explicit_bzero(user, sizeof(user));
		explicit_bzero(&sc, sizeof(sc));
		stack_wipe();
		unlock_halt();
	}
	firmware_build(image, st, disk_key);
	if (sc.ok)
		handoff_build(image, st, master, sc.hash, disk_key);
	else
		puts16(st, u"** SCREEN HASH FAILED -- NO DATA UNLOCK **\r\n");
	blob_free(st, dblob, dblob_len);
	explicit_bzero(&sc, sizeof(sc));

	/*
	 * The master is live.  Say so without naming the world: the username
	 * is the world selector, and the screen (or a serial log) must not
	 * record which one was chosen.
	 */
	teletype(st, u"ACCESS GRANTED.\r\nLOADING\r\n", TTY_TEXT_US);

	/*
	 * This slot's boot blob: its filename derived from the master and the
	 * typed username (D2: marco -> slot A, marcob -> slot B of one master)
	 * -- there is no cleartext map on disk from a slot to its image; the
	 * filename is a hash, public yet revealing nothing of the master.  It
	 * is read whole (up to KEYS_BOOT_BLOB_MAX) and decrypted and
	 * authenticated in place with the per-blob key derived from the master
	 * (keys_blob_open -> keys_blob_key + NaCl secretbox).  This is the
	 * master's last use, so it is wiped the instant blob_read returns, on
	 * every path.  A failed open (wrong world/master or tamper) is terminal
	 * and generic -- the same "boot image failed" -- so the console reveals
	 * nothing about which world was tried.
	 */
	rc = blob_read(image, st, u"", master, KEYS_BLOB_BOOT, user,
	    KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD, &blob, &blob_len,
	    &signed_pt, &signed_len);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(user, sizeof(user));	/* names the world: last use */
	if (rc == -1) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- "
		    u"cannot read boot image\r\n");
		stack_wipe();
		unlock_halt();
	}
	if (rc != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		stack_wipe();
		unlock_halt();
	}

	/*
	 * Verify the release signature over the decrypted image (Ed25519, the
	 * release key baked in, pinned_pk).  The decrypted plaintext is [sig ||
	 * header || image]: the signature is over the header, the header holds
	 * the image's digest, and the image is checked where it lies, in the
	 * blob.  The header must be for this architecture and this stub's
	 * handoff.  Only a genuine release (signed with the offline secret)
	 * passes -- the AEAD alone would let a master holder forge an image,
	 * this will not; nor does an installer kernel (the installer key's).
	 * And it must be the image the slot's config names: the config carries
	 * the digest of its header, so a config and a boot image that are not
	 * one pair -- a torn update, a blob put back from another -- do not
	 * boot together.  No secret is involved here (public key, non-key
	 * image); failure is the same generic "boot image failed", and nothing
	 * of the header is shown.
	 */
	if (keys_image_accept(pinned_pk, signed_pt, signed_len,
	    KEYS_HANDOFF_VERSION, &ihdr) != 0 ||
	    keys_image_hdr_digest(signed_pt, signed_len, hdg) != 0 ||
	    memcmp(hdg, boot, sizeof(hdg)) != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		stack_wipe();
		unlock_halt();
	}
	image_pt = signed_pt + KEYS_IMAGE_PREFIX_LEN;
	image_len = (size_t)ihdr.image_len;

	/*
	 * Measure the image into KEYS_TPM_PCR before it runs: its header's
	 * digest, which the signature is over and which names the image's
	 * own.  It is a release's: two worlds on one release measure the
	 * same, and a world not yet updated measures its older one.  No TPM:
	 * nothing is measured, and the boot goes on.
	 */
	(void)tpm_measure(st->BootServices, hdg, sizeof(hdg),
	    "scrotwmos boot image");

	/*
	 * SLICE 5 INVARIANT (the last secret-scrub before we hand off): the
	 * master is wiped (its last use, keys_blob_open, has returned), and
	 * stack_wipe() below scrubs the window the crypto ran on -- bcrypt's
	 * SHA512(password) residue and the SHA-512/secretbox locals keys.c
	 * could not clear -- so the memory the next stage inherits carries no
	 * key material but the one ratified exception, the handoff archive,
	 * which handoff_load_file wipes once the kernel has copied it.
	 * handoff_offer, after LoadImage, installs protocols only.
	 * NOTHING that touches or re-derives a secret may run after this
	 * stack_wipe(): the verify above handled only public data, and
	 * LoadImage/StartImage below operate only on the verified (non-key)
	 * boot image.
	 */
	stack_wipe();

	/*
	 * Chainload: hand the verified boot image to the firmware from memory
	 * (no device path needed -- SourceBuffer is the PE), offer the
	 * handoff, then transfer control.  The kernel's EFI stub pulls the
	 * handoff through LoadFile2 inside StartImage.  A successful
	 * StartImage does not return; if either call fails or the image
	 * returns, that is terminal and we halt (halt wipes a handoff the
	 * image did not take).
	 */
	s = st->BootServices->LoadImage((UINT8)0, image, (VOID *)0, image_pt,
	    image_len, &child);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- LoadImage failed\r\n");
		unlock_halt();
	}
	st->BootServices->FreePool(blob);	/* LoadImage copied the image */
	handoff_offer(st, handoff.len);
	s = st->BootServices->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	puts16(st, u"?BREAK  ERROR -- boot image returned\r\n");
	(void)s;
	unlock_halt();
}
