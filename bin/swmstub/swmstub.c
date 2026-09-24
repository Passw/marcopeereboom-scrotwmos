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

/*
 * The release signing public key (Ed25519).  The boot image is signed
 * offline with the matching secret; the stub trusts only this key, and the
 * key rides inside this stub -- which Secure Boot verifies -- so trusting it
 * follows from trusting the stub.
 *
 * There is DELIBERATELY no default.  A stub that verifies against an unnamed
 * key is a signing backdoor: whoever holds that key's secret can boot
 * anything.  So the key must be named at build time (SWMSTUB_RELEASE_PK) --
 * the build wires it (RELEASE_KEY, see the Makefile), and a build that names
 * none does not compile.  The dev/regress build passes the RFC 8032 test key
 * (its secret is public) AND SWMSTUB_RELEASE_PK_IS_TEST, so such a stub says
 * so on every boot and cannot be mistaken for a real one.
 */
#ifndef SWMSTUB_RELEASE_PK
#error "SWMSTUB_RELEASE_PK undefined: the build must name the release public key (RELEASE_KEY=test for dev/regress, a real key for a release).  No default -- an unnamed key is a signing backdoor."
#endif
#ifdef SWMSTUB_RELEASE_PK_IS_TEST
/* A note, not a warning: -Werror would reject #warning and break the test
 * build this is meant to succeed-but-complain on.  The default build cannot
 * reach here at all -- only the test path defines the test key. */
#pragma message "swmstub: building with the TEST release key -- dev/regress ONLY, never ship"
#endif
static const uint8_t release_pk[KEYS_SIGN_PK_LEN] = SWMSTUB_RELEASE_PK;

/* The firmware entry point; no C caller, so declare it to satisfy
 * -Wmissing-prototypes. */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static void
puts16(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
	st->ConOut->OutputString(st->ConOut, (CHAR16 *)s);
}

static void
putc16(EFI_SYSTEM_TABLE *st, CHAR16 c)
{
	CHAR16	s[2];

	s[0] = c;
	s[1] = 0;
	st->ConOut->OutputString(st->ConOut, s);
}

/*
 * The console look: green phosphor on black with a blinking cursor, the
 * same machine as the compositor's lock screen (bin/swm-wl/wl_lock.c).
 * ConOut reaches the screen and, on OVMF, the serial line too.  All of
 * this is cosmetic: a firmware that does not support a call carries on
 * without it, so no status is checked.
 */
#define TTY_ART_US	4000	/* teletype delay per banner character */
#define TTY_TEXT_US	20000	/* teletype delay per text character */
#define POLL_US		10000	/* key poll interval */
#define BLINK_POLLS	50	/* polls per cursor phase: 500 ms */

static const CHAR16 *const banner[] = {
	u"          ####   ####  ####    ###   #####  #   #  #   #   ###"
	    u"    ####",
	u"         #      #      #   #  #   #    #    #   #  ## ##  #   #"
	    u"  #",
	u"          ###   #      ####   #   #    #    # # #  # # #  #   #"
	    u"   ###",
	u"             #  #      #  #   #   #    #    ## ##  #   #  #   #"
	    u"      #",
	u"         ####    ####  #   #   ###     #    #   #  #   #   ###"
	    u"   ####",
};

/* Print s one character at a time, like a teletype; spaces are free. */
static void
teletype(EFI_SYSTEM_TABLE *st, const CHAR16 *s, UINTN us)
{
	for (; *s != 0; s++) {
		putc16(st, *s);
		if (*s != u' ')
			(void)st->BootServices->Stall(us);
	}
}

/*
 * Wipe the screen (the firmware logo with it) to green on black, then
 * type the banner.  With READY. the effect takes about 1.2 seconds.
 */
static void
welcome(EFI_SYSTEM_TABLE *st)
{
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL	*co = st->ConOut;
	UINTN				 i;

	/* ClearScreen fills with the current background: color first. */
	(void)co->SetAttribute(co, EFI_LIGHTGREEN | EFI_BACKGROUND_BLACK);
	(void)co->ClearScreen(co);
	(void)co->EnableCursor(co, 1);

	puts16(st, u"\r\n\r\n");
	for (i = 0; i < sizeof(banner) / sizeof(banner[0]); i++) {
		teletype(st, banner[i], TTY_ART_US);
		puts16(st, u"\r\n");
	}
	puts16(st, u"\r\n\r\n");
	teletype(st, u"                      * * *  WELCOME TO THE MACHINE"
	    u"  * * *\r\n\r\n\r\n", TTY_TEXT_US);
#ifdef SWMSTUB_RELEASE_PK_IS_TEST
	puts16(st, u"                  ** TEST RELEASE KEY -- NOT FOR "
	    u"PRODUCTION **\r\n\r\n");
#endif
}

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
		if (key.UnicodeChar < 0x20 || key.UnicodeChar > 0x7e)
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
 * defaults) and then the handoff.  The kernel unpacks them in turn.
 */
static struct {
	EFI_LOAD_FILE2_PROTOCOL	lf2;	/* the kernel calls it as This */
	int			live;
	size_t			len;	/* the bytes of buf in use */
	uint8_t			buf[KEYS_CONFIG_CPIO_MAX +
				    KEYS_HANDOFF_CPIO_LEN];
} handoff;

static const EFI_INITRD_DEVICE_PATH	initrd_dp = {
	{ { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP,
	    { sizeof(VENDOR_DEVICE_PATH), 0 } },
	    LINUX_EFI_INITRD_MEDIA_GUID },
	{ END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
	    { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

static EFI_GUID	dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static EFI_GUID	lf2_guid = EFI_LOAD_FILE2_PROTOCOL_GUID;

static void
handoff_wipe(void)
{
	explicit_bzero(handoff.buf, sizeof(handoff.buf));
	handoff.len = 0;
	handoff.live = 0;
}

/* Halt for good.  No handoff outlives a boot that went nowhere. */
static void __attribute__((noreturn))
halt(void)
{
	handoff_wipe();
	for (;;)
		__asm__ volatile ("hlt");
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
	if (buf == NULL || *size < handoff.len) {
		*size = handoff.len;
		return (EFI_BUFFER_TOO_SMALL);
	}
	memcpy(buf, handoff.buf, handoff.len);
	*size = handoff.len;
	handoff_wipe();			/* the kernel holds the only copy */
	return (EFI_SUCCESS);
}

/*
 * The world's home key, sealed like the disk key when the world has a home
 * image (the A/B world, and rescue's copy of it).  A world with none (a
 * decoy VM, its home inside its image) has no home blob.  Any failure is
 * silent, the same as no blob: the screen must not say that this world
 * has a home, and dom0 refuses the session that needs one and logs it.
 * On success *blob is the opened blob (the key is in it, at *key) for the
 * caller to wipe and free; otherwise *blob and *key are NULL.
 */
static void
home_open(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN], void **blob, UINTN *blob_len,
    uint8_t **key)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];
	CHAR16	name16[KEYS_BLOB_NAME_LEN + 1];
	size_t	len;
	UINTN	k;

	*blob = NULL;
	*blob_len = 0;
	*key = NULL;
	if (keys_blob_name(master, KEYS_BLOB_HOME, NULL, name) != 0)
		return;
	for (k = 0; k < KEYS_BLOB_NAME_LEN; k++)
		name16[k] = (CHAR16)(unsigned char)name[k];
	name16[KEYS_BLOB_NAME_LEN] = 0;
	if (esp_read(image, st, name16, KEYS_HOME_KEY_LEN + KEYS_BLOB_OVERHEAD,
	    blob, blob_len) != EFI_SUCCESS)
		return;
	if (keys_blob_open(master, name, *blob, *blob_len, key, &len) != 0 ||
	    len != KEYS_HOME_KEY_LEN)
		*key = NULL;
}

/*
 * The world's config: its sealed blob, named from the master and the
 * username (each slot has its own), opened, checked field by field
 * (keys_config_parse), and laid as the first archive -- three fixed files,
 * never a stored archive.  Every world has one; with none, or one that
 * does not open or parse, the ESP was tampered with or the install is
 * broken, and the image's defaults are no world's settings: -1, and the
 * caller halts.
 */
static int
config_build(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN], const char *user)
{
	struct keys_config	 c;
	char			 name[KEYS_BLOB_NAME_LEN + 1];
	CHAR16			 name16[KEYS_BLOB_NAME_LEN + 1];
	void			*blob;
	UINTN			 blob_len, k;
	uint8_t			*pt;
	size_t			 len;

	if (keys_blob_name(master, KEYS_BLOB_CONFIG, user, name) != 0)
		return (-1);
	for (k = 0; k < KEYS_BLOB_NAME_LEN; k++)
		name16[k] = (CHAR16)(unsigned char)name[k];
	name16[KEYS_BLOB_NAME_LEN] = 0;
	if (esp_read(image, st, name16, KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD,
	    &blob, &blob_len) != EFI_SUCCESS)
		return (-1);
	if (keys_blob_open(master, name, blob, blob_len, &pt, &len) == 0 &&
	    keys_config_parse(pt, len, &c) == 0)
		handoff.len = keys_config_cpio(&c, handoff.buf,
		    KEYS_CONFIG_CPIO_MAX);
	explicit_bzero(blob, blob_len);
	st->BootServices->FreePool(blob);
	return (handoff.len > 0 ? 0 : -1);
}

/*
 * Build the handoff, after the config.  The disk key (D1: the same in
 * every world) is sealed per world on the ESP under a master-derived name,
 * so open this world's copy first; no disk blob means no handoff (the
 * world has no data to unlock).  Then the home key (home_open).  Every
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
	char		 dname[KEYS_BLOB_NAME_LEN + 1];
	CHAR16		 dname16[KEYS_BLOB_NAME_LEN + 1];
	void		*dblob, *hblob;
	UINTN		 dblob_len, hblob_len, k;
	uint8_t		*disk_key, *home_key;
	size_t		 disk_len;
	EFI_STATUS	 s;
	int		 rc;

	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, dname) != 0) {
		puts16(st, u"swmstub: WARNING -- no disk key; "
		    u"no data unlock\r\n");
		return;
	}
	for (k = 0; k < KEYS_BLOB_NAME_LEN; k++)
		dname16[k] = (CHAR16)(unsigned char)dname[k];
	dname16[KEYS_BLOB_NAME_LEN] = 0;
	s = esp_read(image, st, dname16, KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD,
	    &dblob, &dblob_len);
	if (s != EFI_SUCCESS) {
		puts16(st, u"** NO DISK KEY -- NO DATA UNLOCK **\r\n");
		return;
	}
	home_open(image, st, master, &hblob, &hblob_len, &home_key);
	/* Opened in place: from here dblob holds the plaintext disk key. */
	rc = keys_blob_open(master, dname, dblob, dblob_len, &disk_key,
	    &disk_len);
	if (rc != 0 || disk_len != KEYS_DISK_KEY_LEN)
		puts16(st, u"** DISK KEY FAILED -- NO DATA UNLOCK **\r\n");
	else if (keys_handoff_cpio(master, screen_hash, disk_key, home_key,
	    handoff.buf + handoff.len) != 0)
		puts16(st, u"** HANDOFF FAILED -- NO DATA UNLOCK **\r\n");
	else
		handoff.len += KEYS_HANDOFF_CPIO_LEN;
	explicit_bzero(dblob, dblob_len);
	st->BootServices->FreePool(dblob);
	if (hblob != NULL) {
		explicit_bzero(hblob, hblob_len);
		st->BootServices->FreePool(hblob);
	}
}

/*
 * The stub is the only initrd provider.  The kernel's EFI stub asks
 * LocateDevicePath for LoadFile2 on the initrd device path and loads
 * whatever handle it gets.  A provider already there (firmware, a driver,
 * a loader before us) would feed dom0 an initrd of its own, or take the
 * handoff: halt, with or without an archive to serve.  Then install the
 * device path and LoadFile2 on a new handle with
 * InstallMultipleProtocolInterfaces, which refuses a device path already
 * on a handle, and check that the lookup the kernel makes finds ours.  A
 * duplicate or a lookup that finds another handle halts too.  So does any
 * other install failure, and an archive not live: the kernel would boot
 * with no initrd, so with no world config, and no world boots on the
 * image's defaults.  Called just before StartImage.
 */
static void
handoff_offer(EFI_SYSTEM_TABLE *st)
{
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_DEVICE_PATH_PROTOCOL	*dp;
	EFI_HANDLE			 h = (EFI_HANDLE)0, found;
	EFI_STATUS			 s;

	dp = (EFI_DEVICE_PATH_PROTOCOL *)&initrd_dp;
	if (bs->LocateDevicePath(&lf2_guid, &dp, &found) != EFI_NOT_FOUND) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		halt();
	}
	if (!handoff.live) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		halt();
	}
	handoff.lf2.LoadFile = handoff_load_file;
	s = bs->InstallMultipleProtocolInterfaces(&h, &dp_guid,
	    (VOID *)&initrd_dp, &lf2_guid, &handoff.lf2, (VOID *)0);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		halt();
	}
	dp = (EFI_DEVICE_PATH_PROTOCOL *)&initrd_dp;
	if (bs->LocateDevicePath(&lf2_guid, &dp, &found) != EFI_SUCCESS ||
	    found != h) {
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
	EFI_STATUS	 s;
	int		 rc;
	uint8_t		 master[KEYS_MASTER_LEN];
	uint8_t		 screen_hash[KEYS_SCREEN_HASH_LEN];
	int		 hashed;
	char		 user[USER_MAX];
	char		 pass[PASS_MAX];
	char		 bname[KEYS_BLOB_NAME_LEN + 1];
	CHAR16		 bname16[KEYS_BLOB_NAME_LEN + 1];
	void		*blob;
	UINTN		 blob_len;
	uint8_t		*signed_pt;	/* [sig || image], inside blob */
	size_t		 signed_len;
	uint8_t		*image_pt;	/* verified image, own buffer */
	size_t		 image_len;
	EFI_HANDLE	 child;
	UINTN		 k;

	rt_init(st->BootServices);	/* the firmware-pool heap libkeys uses */

	welcome(st);	/* the TEST release key warning rides in here */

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
	puts16(st, u"USERNAME: ");
	(void)read_line(st, user, sizeof(user), 1);
	puts16(st, u"PASSWORD: ");
	(void)read_line(st, pass, sizeof(pass), 0);

	/*
	 * Unwrap the master with the typed credential.  The password goes
	 * straight into keys_unwrap -- no intermediate copy (keys_unwrap wipes
	 * the KEK it derives) -- and is wiped the instant unwrap returns,
	 * whether it succeeded or not.  keys_unwrap returns the slot index on
	 * success or -1; the username selects the world, so a wrong username
	 * and a wrong password are the same "unlock failed", by design.
	 */
	rc = keys_unwrap(&kw, user, pass, master);

	/*
	 * Design A boot handoff: on a successful unwrap -- the one point
	 * where the master and the typed password are both live -- compute the
	 * screen-unlock hash, a salted bcrypt of the password (the salt derives
	 * from the master, so no RNG and no salt travels).  It must happen
	 * here, before pass is wiped.  handoff_build then builds the handoff
	 * archive (master, hash, the swmdata disk key and the home key);
	 * handoff_offer serves it to the kernel as its initrd just before
	 * StartImage.  A
	 * failure to BUILD it is non-fatal: the box still boots, only without
	 * a data-unlock capability for the OS.  Serving it can halt: see
	 * handoff_offer.  The later stack_wipe() still scrubs the stack
	 * copies before LoadImage.
	 */
	hashed = rc >= 0 && keys_screen_hash(master, pass, screen_hash) == 0;
	explicit_bzero(pass, sizeof(pass));
	/*
	 * The world's config first (config_build).  Without it no world
	 * boots: halt, with the text of any other failure after the unlock.
	 */
	if (rc >= 0 && config_build(image, st, master, user) != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		explicit_bzero(master, sizeof(master));
		explicit_bzero(screen_hash, sizeof(screen_hash));
		stack_wipe();
		halt();
	}
	if (rc >= 0) {
		if (hashed)
			handoff_build(image, st, master, screen_hash);
		else
			puts16(st, u"** SCREEN HASH FAILED -- "
			    u"NO DATA UNLOCK **\r\n");
		explicit_bzero(screen_hash, sizeof(screen_hash));
		handoff.live = 1;	/* the config, and the handoff if built */
	}

	if (rc < 0) {
		puts16(st, u"?ACCESS DENIED -- unlock failed\r\n");
		/*
		 * master is provably all-zero here (keys_unwrap zeroes it on
		 * failure), but wipe it unconditionally so the invariant is
		 * structural, not a property of code two libraries away.
		 */
		explicit_bzero(master, sizeof(master));
		stack_wipe();
		halt();
	}

	/*
	 * The master is live.  Say so without naming the world: the username
	 * is the world selector, and the screen (or a serial log) must not
	 * record which one was chosen.
	 */
	teletype(st, u"ACCESS GRANTED.\r\nLOADING\r\n", TTY_TEXT_US);

	/*
	 * Derive this slot's boot-blob filename from the master and the typed
	 * username (marco -> slot A, marcob -> slot B of one master) --
	 * there is no cleartext map on disk from a slot to its image; the
	 * filename is a hash, public yet revealing nothing of the master.  The
	 * filename is ASCII hex; widen it to the UTF-16 esp_read expects.  The
	 * master stays live -- keys_blob_open needs it again below to derive
	 * the per-blob decryption key.
	 */
	s = EFI_INVALID_PARAMETER;
	if (keys_blob_name(master, KEYS_BLOB_BOOT, user, bname) == 0) {
		for (k = 0; k < KEYS_BLOB_NAME_LEN; k++)
			bname16[k] = (CHAR16)(unsigned char)bname[k];
		bname16[KEYS_BLOB_NAME_LEN] = 0;

		/*
		 * Read the encrypted boot blob off the ESP (the whole image,
		 * up to ESP_BLOB_MAX).  The ciphertext is no secret in the
		 * clear, so no wipe is owed on the buffer.
		 */
		s = esp_read(image, st, bname16, ESP_BLOB_MAX, &blob,
		    &blob_len);
	}
	/*
	 * A failure is terminal -- but the crypto stack still holds bcrypt's
	 * residue and the master is still live, so wipe both before halting.
	 */
	if (s != EFI_SUCCESS) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- "
		    u"cannot read boot image\r\n");
		explicit_bzero(master, sizeof(master));
		stack_wipe();
		halt();
	}

	/*
	 * Decrypt and authenticate the blob in place with the per-blob key
	 * derived from the master (keys_blob_open -> keys_blob_key + NaCl
	 * secretbox).  This is the master's last use, so wipe it the instant it
	 * returns, on both paths.  A failed open (wrong world/master or tamper)
	 * is terminal and generic -- same "boot image failed" as a read error,
	 * so the console reveals nothing about which world was tried.
	 */
	rc = keys_blob_open(master, bname, blob, blob_len, &signed_pt,
	    &signed_len);
	explicit_bzero(master, sizeof(master));
	if (rc != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		stack_wipe();
		halt();
	}

	/*
	 * Verify the release signature over the decrypted image (Ed25519, the
	 * baked-in release_pk).  The decrypted plaintext is [sig || image]; NaCl
	 * crypto_sign_open needs a separate scratch buffer of the full signed
	 * length and writes the verified image there.  Only a genuine release
	 * (signed with the offline secret) passes -- the AEAD alone would let a
	 * master holder forge an image, this will not.  No secret is involved
	 * here (public key, non-key image); failure is the same generic
	 * "boot image failed".
	 */
	s = st->BootServices->AllocatePool(EfiLoaderData,
	    signed_len == 0 ? 1 : signed_len, (void **)&image_pt);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		stack_wipe();
		halt();
	}
	if (keys_image_verify(release_pk, signed_pt, signed_len, image_pt,
	    signed_len, &image_len) != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		stack_wipe();
		halt();
	}
	/* The signed blob buffer is spent; the verified image is in image_pt. */
	st->BootServices->FreePool(blob);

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
	handoff_offer(st);
	s = st->BootServices->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	puts16(st, u"?BREAK  ERROR -- boot image returned\r\n");
	(void)s;
	halt();
}
