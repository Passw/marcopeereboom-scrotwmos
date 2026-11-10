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
 * The signed, measured EFI stub that will prompt username + password,
 * unwrap keys.wrap, derive a per-world boot blob's filename and key,
 * authenticate-and-decrypt it, and chainload it -- with no filesystem
 * code of its own (it reads files off the ESP FAT through the firmware).
 *
 * The credential prompt: username (echoed) and password
 * (no echo, the OpenBSD getpass idiom), read off the firmware console.
 * Pre-ExitBootServices there is no mlock, no dumpable flag, no process
 * teardown to lean on, so the whole secret discipline reduces to one
 * rule: the password lives in a single buffer and is wiped the instant
 * we are done with it.  The crypto that consumes it lands in a later
 * slice; here we prove capture and the wipe.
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
#include "efi.h"
#include "lib/libkeys/keys.h"

#define USER_MAX	(KEYS_WORLD_USER_MAX + 1)	/* typed bytes + NUL */
#define PASS_MAX	(KEYS_WORLD_PASS_MAX + 1)	/* typed bytes + NUL */

#define CHAR_CR		((CHAR16)0x000d)	/* Enter */
#define CHAR_BS		((CHAR16)0x0008)	/* Backspace */
#define CHAR_DEL	((CHAR16)0x007f)	/* Delete (some terminals) */

/* The firmware entry point; no C caller, so declare it to satisfy
 * -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

#define POLL_US		10000	/* key poll interval */
#define BLINK_POLLS	50	/* polls per cursor phase: 500 ms */

/* A failed unlock: the tries in a boot, and the wait after one, doubled. */
#define DENY_TRIES	3
#define DENY_US_FIRST	1000000		/* 1 s */
#define DRAIN_MAX	256		/* keys thrown away at most, per drain */

/*
 * Read one line from the console into buf (NUL-terminated, at most
 * cap-1 bytes).  Enter ends the line; Backspace erases; keys with no
 * character (arrows, function keys) are ignored.  With echo, each
 * character is shown; without it (a password), nothing is -- and qemu
 * does not echo serial input either, so a no-echo line never reaches
 * the log.  Returns the byte length.
 *
 * While no key is waiting the firmware's cursor blinks: it is turned off
 * and on every BLINK_POLLS polls.  A key shows it solid again.
 */
static UINTN
read_line(EFI_SYSTEM_TABLE *st, char *buf, UINTN cap, int echo)
{
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL	*co = st->ConOut;
	EFI_INPUT_KEY			 key;
	EFI_STATUS			 s;
	UINTN				 len = 0, polls = 0;
	UINT8				 on = 1;

	(void)co->EnableCursor(co, on);
	for (;;) {
		s = st->ConIn->ReadKeyStroke(st->ConIn, &key);
		if (s == EFI_NOT_READY) {
			(void)st->BootServices->Stall(POLL_US);
			if (++polls == BLINK_POLLS) {
				polls = 0;
				on = !on;
				(void)co->EnableCursor(co, on);
			}
			continue;
		}
		if (s != EFI_SUCCESS)
			continue;
		polls = 0;
		if (!on) {
			on = 1;
			(void)co->EnableCursor(co, on);
		}
		if (key.UnicodeChar == CHAR_CR)
			break;
		if (key.UnicodeChar == CHAR_BS || key.UnicodeChar == CHAR_DEL) {
			if (len > 0) {
				len--;
				if (echo)
					puts16(st, u"\b \b");
			}
			continue;
		}
		if (key.UnicodeChar == 0)
			continue;		/* scancode-only key */
		/*
		 * Printable ASCII only (see the file header): reject control
		 * characters and anything above 0x7e rather than mask a UTF-16
		 * unit down to a wrong byte.  CR/BS/DEL were handled above.
		 */
		if (!keys_typeable(key.UnicodeChar))
			continue;
		if (len + 1 < cap) {
			buf[len++] = (char)key.UnicodeChar;
			if (echo)
				putc16(st, key.UnicodeChar);
		}
		/* buffer full: drop extra characters silently */
	}
	buf[len] = '\0';
	puts16(st, u"\r\n");
	/*
	 * key held one input character at a time; at loop exit it is CR, not
	 * secret -- but wipe it so the single-buffer story stays provable and
	 * survives a future change to the exit condition.
	 */
	explicit_bzero(&key, sizeof(key));
	return len;
}

/*
 * Throw away the keys waiting in the console's input: until it says none
 * are left, not at the first error a non-EDK2 firmware may return, and at
 * most DRAIN_MAX, so a stuck key or an injector cannot hold the stub here.
 */
static void
drain(EFI_SYSTEM_TABLE *st)
{
	EFI_INPUT_KEY	key;
	UINTN		i;

	for (i = 0; i < DRAIN_MAX; i++)
		if (st->ConIn->ReadKeyStroke(st->ConIn, &key) == EFI_NOT_READY)
			break;
	explicit_bzero(&key, sizeof(key));
}

/*
 * The Design A boot handoff: master + screen hash + the swmdata disk key +
 * the world's home key (when it has one), as a one-file cpio the kernel
 * unpacks into its rootfs (keys.h KEYS_HANDOFF_FILE), where the dom0
 * monitor reads it once and destroys it.  This is the deliberate, ratified exception to the stub's "inherit
 * no secret" rule.
 *
 * The channel is the Linux initrd protocol: LoadFile2 on a handle whose
 * device path is the LINUX_EFI_INITRD_MEDIA vendor node.  The kernel's EFI
 * stub calls it twice, for the size (NULL buffer) and then to fill its own
 * pages.  The fill is the last use: the archive is wiped the moment it is
 * copied, and a later call finds nothing.  Not an EFI variable: after
 * ExitBootServices a volatile variable is read-only, so dom0 could not
 * delete it, and it held the master until reset.
 *
 * The kernel fails its own boot if the LoadFile2 it finds does not answer
 * the size query (drivers/firmware/efi/libstub/efi-stub-helper.c,
 * efi_load_initrd_dev_path and efi_load_initrd; x86-stub.c efi_stub_entry).
 * So a second taker that got the archive first stops the boot, and a
 * foreign provider on the device path would feed dom0 its own initrd.  The
 * stub is therefore the only provider (handoff_offer), and it installs the
 * protocol just before StartImage: the window between the install and the
 * kernel's call holds nothing of the stub's but StartImage itself.
 *
 * The context lives in static storage: the firmware keeps the protocol
 * pointers until the kernel calls ExitBootServices.  handoff_wipe runs on
 * every path that halts, so a failed boot leaves no archive behind.
 *
 * The buffer is two archives back to back: the world's config
 * (config_build: its dom0.conf, fstab and hostname, over the image's
 * defaults, and the partition the stub came from) and then the handoff.
 * The kernel unpacks them in turn.  The machine's firmware, when the ESP
 * holds it (firmware_build), goes first, from a pool buffer of its own:
 * the early microcode loader looks at the start of the initrd.
 */
static struct {
	EFI_LOAD_FILE2_PROTOCOL	lf2;	/* the kernel calls it as This */
	int			live;
	size_t			len;	/* the bytes of buf in use */
	uint8_t			buf[KEYS_CONFIG_CPIO_MAX +
				    KEYS_KEYMAP_CPIO_MAX +
				    KEYS_HANDOFF_CPIO_LEN];
	EFI_BOOT_SERVICES	*bs;	/* fw's pool */
	uint8_t			*fw;	/* the firmware archive, or NULL */
	size_t			fw_len;
	int			fw_want;	/* the config names firmware */
	uint8_t			fw_dg[KEYS_CONFIG_FW_LEN];	/* its digest */
} handoff;

static void
handoff_wipe(void)
{
	explicit_bzero(handoff.buf, sizeof(handoff.buf));
	handoff.len = 0;
	handoff.live = 0;
	if (handoff.fw != NULL)
		handoff.bs->FreePool(handoff.fw);
	handoff.fw = NULL;
	handoff.fw_len = 0;
	handoff.fw_want = 0;
	explicit_bzero(handoff.fw_dg, sizeof(handoff.fw_dg));
}

/* Halt for good.  No handoff outlives a boot that went nowhere. */
static void __attribute__((noreturn))
halt(void)
{
	handoff_wipe();
	con_halt();
}

/*
 * The lockout after DENY_TRIES failures: halt with the interrupts off.
 * The firmware's keyboard drivers poll on the timer: with it stopped they
 * collect no more keys and act on no Ctrl-Alt-Del, which would be a warm
 * reset and three more tries.  The power button still works.  Keys read
 * before stay in the drivers' ring buffers, which nothing zeroes.  A
 * reset before the third failure is not stopped: about two guesses per
 * warm reset (see doc/open-questions.html).
 */
static void __attribute__((noreturn))
lockout(EFI_SYSTEM_TABLE *st)
{
	handoff_wipe();
	drain(st);
	for (;;)
		__asm__ volatile ("cli; hlt");
}

static EFI_STATUS EFIAPI
handoff_load_file(EFI_LOAD_FILE2_PROTOCOL *this, EFI_DEVICE_PATH_PROTOCOL *fp,
    UINT8 boot_policy, UINTN *size, VOID *buf)
{
	(void)fp;
	if (this != &handoff.lf2 || size == NULL)
		return (EFI_INVALID_PARAMETER);
	if (boot_policy)			/* not in LoadFile2 */
		return (EFI_UNSUPPORTED);
	if (!handoff.live)
		return (EFI_NOT_FOUND);		/* consumed or wiped */
	if (buf == NULL || *size < handoff.fw_len + handoff.len) {
		*size = handoff.fw_len + handoff.len;
		return (EFI_BUFFER_TOO_SMALL);
	}
	if (handoff.fw_len > 0)
		memcpy(buf, handoff.fw, handoff.fw_len);
	memcpy((uint8_t *)buf + handoff.fw_len, handoff.buf, handoff.len);
	*size = handoff.fw_len + handoff.len;
	handoff_wipe();			/* the kernel holds the only copy */
	return (EFI_SUCCESS);
}

/*
 * A sealed blob off the ESP, the one reader: its name derived from the
 * master (kind, and the username for a per-slot kind), widened to the
 * UTF-16 esp_read takes, the file read -- at most cap bytes of plaintext
 * plus the envelope -- and opened in place with the per-blob key.  0 with
 * the plaintext at *pt, *len, inside *blob; -1 when the blob is not there;
 * -2 when it does not open (wrong master, or tamper).  Either way a *blob
 * that is not NULL is the caller's to blob_free.
 */
static int
blob_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN], int kind, const char *user,
    size_t cap, void **blob, UINTN *blob_len, uint8_t **pt, size_t *len)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];
	CHAR16	name16[KEYS_BLOB_NAME_LEN + 1];
	UINTN	k;

	*blob = NULL;
	*blob_len = 0;
	if (keys_blob_name(master, kind, user, name) != 0)
		return (-1);
	for (k = 0; k < KEYS_BLOB_NAME_LEN; k++)
		name16[k] = (CHAR16)(unsigned char)name[k];
	name16[KEYS_BLOB_NAME_LEN] = 0;
	if (esp_read(image, st, name16, cap + KEYS_BLOB_OVERHEAD, blob,
	    blob_len) != EFI_SUCCESS) {
		*blob = NULL;
		return (-1);
	}
	if (keys_blob_open(master, name, *blob, *blob_len, pt, len) != 0)
		return (-2);
	return (0);
}

/* Wipe and free what blob_read read: it may hold a plaintext secret. */
static void
blob_free(EFI_SYSTEM_TABLE *st, void *blob, UINTN blob_len)
{
	if (blob == NULL)
		return;
	explicit_bzero(blob, blob_len);
	st->BootServices->FreePool(blob);
}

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

	if (blob_read(image, st, master, KEYS_BLOB_CONFIG, user,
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
 * does not load (swm-wl); passwords are typed as US, so no other unlock.
 */
static void
keymap_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	void	*km;
	UINTN	 len;
	size_t	 n;

	if (esp_read(image, st, u"" KEYS_KEYMAP_ESP, KEYS_KEYMAP_MAX, &km,
	    &len) != EFI_SUCCESS)
		return;
	n = keys_keymap_cpio(km, len, handoff.buf + handoff.len,
	    sizeof(handoff.buf) - handoff.len);
	handoff.len += n;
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
	int		 rc;

	if (!handoff.fw_want)
		return;
	keys_firmware_master(disk_key, handoff.fw_dg, fwm);
	rc = blob_read(image, st, fwm, KEYS_BLOB_FIRMWARE, NULL,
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
			handoff.bs = st->BootServices;
			handoff.fw = out;
			handoff.fw_len = need;
		} else
			st->BootServices->FreePool(out);
	}
	if (handoff.fw == NULL)
		puts16(st, u"** FIRMWARE FAILED -- BOOTING WITHOUT **\r\n");
	blob_free(st, blob, blob_len);
}

/*
 * Build the handoff, after the config.  The disk key (D1: the same in
 * every world) is sealed per world on the ESP under a master-derived name,
 * so open this world's copy first; no disk blob means no handoff (the
 * world has no data to unlock).  Then the home key, if any.  Every
 * failure warns and returns with no handoff laid (the config alone is
 * served); the caller boots on, and dom0 then keeps its data shut.  Every
 * other secret buffer is wiped before return.  handoff_offer serves the
 * archive later.
 */
static void
handoff_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t screen_hash[KEYS_SCREEN_HASH_LEN])
{
	void		*dblob, *hblob;
	UINTN		 dblob_len, hblob_len;
	uint8_t		*disk_key, *home_key;
	size_t		 disk_len, home_len = 0;
	int		 rc;

	rc = blob_read(image, st, master, KEYS_BLOB_DISK, NULL,
	    KEYS_DISK_KEY_LEN, &dblob, &dblob_len, &disk_key, &disk_len);
	if (rc == -1) {
		puts16(st, u"** NO DISK KEY -- NO DATA UNLOCK **\r\n");
		return;
	}
	/*
	 * The world's home key, when it has a home (the A/B world, rescue);
	 * a decoy VM has none.  Its absence or failure is silent, the same
	 * as none: the screen must not say that this world has a home, and
	 * dom0 refuses the session that needs one and logs it.
	 */
	if (blob_read(image, st, master, KEYS_BLOB_HOME, NULL,
	    KEYS_HOME_KEY_LEN, &hblob, &hblob_len, &home_key, &home_len) != 0 ||
	    home_len != KEYS_HOME_KEY_LEN)
		home_key = NULL;
	if (rc == 0 && disk_len == KEYS_DISK_KEY_LEN)
		firmware_build(image, st, disk_key);
	if (rc != 0 || disk_len != KEYS_DISK_KEY_LEN)
		puts16(st, u"** DISK KEY FAILED -- NO DATA UNLOCK **\r\n");
	else if (keys_handoff_cpio(master, screen_hash, disk_key, home_key,
	    handoff.buf + handoff.len) != 0)
		puts16(st, u"** HANDOFF FAILED -- NO DATA UNLOCK **\r\n");
	else
		handoff.len += KEYS_HANDOFF_CPIO_LEN;
	blob_free(st, dblob, dblob_len);
	blob_free(st, hblob, hblob_len);
}

/*
 * The stub is the only initrd provider (initrd.c): a provider already
 * there halts, with or without an archive to serve; so does any failure to
 * put ours down: the kernel would boot with no initrd, so with no world
 * config, and no world boots on the image's defaults.  Called just before
 * StartImage, on the one path that reaches it: the archive is live.
 */
static void
handoff_offer(EFI_SYSTEM_TABLE *st)
{
	EFI_BOOT_SERVICES	*bs = st->BootServices;

	handoff.lf2.LoadFile = handoff_load_file;
	if (initrd_foreign(bs) || initrd_offer(bs, &handoff.lf2) != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		halt();
	}
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	void		*keys;
	struct keys_wrap kw;
	UINTN		 keys_len;
	UINTN		 deny_us, tries;
	EFI_STATUS	 s;
	int		 rc;
	uint8_t		 master[KEYS_MASTER_LEN];
	uint8_t		 screen_hash[KEYS_SCREEN_HASH_LEN];
	int		 hashed;
	char		 user[USER_MAX];
	char		 pass[PASS_MAX];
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

	rt_init(st->BootServices);	/* the firmware-pool heap libkeys uses */
	/*
	 * The firmware arms a 5-minute watchdog before it starts a boot option
	 * (UEFI 2.x, 3.1.2): at the prompt it would reset the box, and a halt
	 * would become a reset and the next boot option.  Off.
	 */
	(void)st->BootServices->SetWatchdogTimer(0, 0, 0, (CHAR16 *)0);

	welcome(st);	/* the TEST key warning rides in here */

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
		halt();
	}

	/* Parse the container into kw, then release the raw buffer. */
	if (keys_deserialize(&kw, keys, keys_len) != 0) {
		st->BootServices->FreePool(keys);
		puts16(st, u"?BAD DATA  ERROR -- keys.wrap is corrupt\r\n");
		halt();
	}
	st->BootServices->FreePool(keys);

	teletype(st, u"READY.\r\n", TTY_TEXT_US);
	deny_us = DENY_US_FIRST;
	tries = 0;
	for (;;) {
		/*
		 * The prompt echoes what it reads: keys typed before it (in
		 * the banner, or the wait after a failure -- often the
		 * password again) are thrown away, or they would show.
		 */
		drain(st);
		puts16(st, u"USERNAME: ");
		(void)read_line(st, user, sizeof(user), 1);
		puts16(st, u"PASSWORD: ");
		(void)read_line(st, pass, sizeof(pass), 0);

		/*
		 * Unwrap the master with the typed credential.  The password
		 * goes straight into keys_unwrap -- no intermediate copy
		 * (keys_unwrap wipes the KEK it derives) -- and is wiped the
		 * instant unwrap returns, whether it succeeded or not.
		 * keys_unwrap returns the slot index on success or -1; the
		 * username selects the world, so a wrong username and a wrong
		 * password are the same "unlock failed", by design.
		 */
		rc = keys_unwrap(&kw, user, pass, master);

		/*
		 * Design A boot handoff: on a successful unwrap -- the one
		 * point where the master and the typed password are both live
		 * -- compute the screen-unlock hash, a salted bcrypt of the
		 * password (the salt derives from the master, so no RNG and no
		 * salt travels).  It must happen here, before pass is wiped.
		 * handoff_build then builds the handoff archive (master, hash,
		 * the swmdata disk key and the home key); handoff_offer serves
		 * it to the kernel as its initrd just before StartImage.  A
		 * failure to BUILD it is non-fatal: the box still boots, only
		 * without a data-unlock capability for the OS.  Serving it can
		 * halt: see handoff_offer.  The later stack_wipe() still scrubs
		 * the stack copies before LoadImage.
		 */
		hashed = rc >= 0 &&
		    keys_screen_hash(master, pass, screen_hash) == 0;
		explicit_bzero(pass, sizeof(pass));
		if (rc >= 0)
			break;
		puts16(st, u"?ACCESS DENIED -- unlock failed\r\n");
		/*
		 * master is provably all-zero here (keys_unwrap zeroes it on
		 * failure), but wipe it unconditionally so the invariant is
		 * structural, not a property of code two libraries away.  The
		 * username names a world: it goes too, so the next try starts
		 * from nothing of this one.  All of it before the wait, not
		 * after.
		 */
		explicit_bzero(master, sizeof(master));
		explicit_bzero(user, sizeof(user));
		stack_wipe();
		/*
		 * DENY_TRIES in a boot, then the lockout: guessing at the
		 * keyboard costs a power cycle per few tries.  keys.wrap can
		 * be attacked offline at any rate; the password is the
		 * barrier.  The screen is wiped first: it keeps no username.
		 */
		if (++tries == DENY_TRIES) {
			(void)st->ConOut->ClearScreen(st->ConOut);
			puts16(st, u"?TOO MANY TRIES -- power off to retry\r\n");
			lockout(st);
		}
		/*
		 * Ask again after a wait, doubled at each failure.  The
		 * screen is then wiped, so it does not keep the usernames
		 * tried.
		 */
		(void)st->BootServices->Stall(deny_us);
		deny_us *= 2;
		welcome(st);
		teletype(st, u"TRY AGAIN.\r\n", TTY_TEXT_US);
	}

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
		explicit_bzero(screen_hash, sizeof(screen_hash));
		stack_wipe();
		halt();
	}
	keymap_build(image, st);
	if (hashed)
		handoff_build(image, st, master, screen_hash);
	else
		puts16(st, u"** SCREEN HASH FAILED -- NO DATA UNLOCK **\r\n");
	explicit_bzero(screen_hash, sizeof(screen_hash));
	handoff.live = 1;	/* the config, and the handoff if built */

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
	rc = blob_read(image, st, master, KEYS_BLOB_BOOT, user,
	    KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD, &blob, &blob_len,
	    &signed_pt, &signed_len);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(user, sizeof(user));	/* names the world: last use */
	if (rc == -1) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- "
		    u"cannot read boot image\r\n");
		stack_wipe();
		halt();
	}
	if (rc != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		stack_wipe();
		halt();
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
		halt();
	}
	image_pt = signed_pt + KEYS_IMAGE_PREFIX_LEN;
	image_len = (size_t)ihdr.image_len;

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
		halt();
	}
	st->BootServices->FreePool(blob);	/* LoadImage copied the image */
	handoff_offer(st);
	s = st->BootServices->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	puts16(st, u"?BREAK  ERROR -- boot image returned\r\n");
	(void)s;
	halt();
}
