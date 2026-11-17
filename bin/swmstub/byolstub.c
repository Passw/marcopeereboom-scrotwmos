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
 * byolstub: byol's boot, the appliance stub's prompt in amber.
 *
 * At \EFI\BOOT\BOOTX64.EFI, so the disk boots in any box.  It types the
 * banner, asks USERNAME and PASSWORD, and unwraps keys.wrap's master with
 * them, as swmstub does: the same tries, waits and lockout.  keys.wrap
 * has two slots of one master: the login user's name and "rescue", each
 * with the disk's passphrase.  The user's boots the newest kernel;
 * rescue lists the kernels and boots the one picked, for a kernel that
 * does not boot.
 *
 * The master opens the disk key (KEYS_BLOB_DISK), a LUKS keyslot of the
 * root's.  The kernel the stub starts is a plain EFI-stub kernel off the
 * ESP, its command line from the ESP's cmdline, and its initrd dracut's
 * with the key after it (keys_rootkey_cpio): dracut opens the root with
 * the key (rd.luks.key=/swm-root.key:/), and asks the passphrase when it
 * does not open.  The typed password never leaves the stub.
 *
 * The ESP, which byol's kernel hook keeps (installer/plan.c):
 *	KEYS_BYOL_DIR/keys.wrap		the slots
 *	KEYS_BYOL_DIR/<name>		the disk key, sealed (keys_blob_name)
 *	KEYS_BYOL_DIR/cmdline		the kernel's command line
 *	KEYS_BYOL_DIR/kernels		a version a line, the newest first
 *	KEYS_BYOL_DIR/<ver>/vmlinuz	each kernel, and its
 *	KEYS_BYOL_DIR/<ver>/initrd	initramfs
 *
 * Unlike swmstub, nothing here is signed: the kernel, the initrd and the
 * command line are the ESP's as they are, as on byol before this stub.
 * The key goes to whatever kernel the ESP holds.
 */
#include "unlock.h"
#include "lib/libtpm/tpm2.h"

#define KERNEL_MAX	(256U << 20)		/* vmlinuz */
#define INITRD_MAX	(512U << 20)		/* dracut's initramfs */
#define KERNELS_MAX	16			/* listed */
#define VER_MAX		63			/* a version's bytes */
#define TEXT_MAX	4096			/* cmdline, kernels */
#define PATH_MAX16	(sizeof(KEYS_BYOL_DIR) + VER_MAX + 16)

EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

/* The key's archive, after dracut's initrd (unlock.c, the handoff). */
static uint8_t	rootkey[KEYS_ROOTKEY_CPIO_LEN];

/*
 * /KEYS_BYOL_DIR/ a b into out, UTF-16, each '/' a '\\'.  -1, out "",
 * when it does not fit.
 */
static int
path16(CHAR16 *out, UINTN cap, const char *a, const char *b)
{
	const char	*part[] = { "/" KEYS_BYOL_DIR "/", a, b };
	const char	*c;
	UINTN		 i, n = 0;

	out[0] = 0;
	for (i = 0; i < sizeof(part) / sizeof(part[0]); i++)
		for (c = part[i]; c != NULL && *c != '\0'; c++) {
			if (n + 1 >= cap) {
				out[0] = 0;
				return (-1);
			}
			out[n++] = *c == '/' ? u'\\' :
			    (CHAR16)(unsigned char)*c;
		}
	out[n] = 0;
	return (0);
}

/* A version: 1 to VER_MAX of [A-Za-z0-9._+-], never "." or "..". */
static int
ver_ok(const char *v, UINTN len)
{
	UINTN	i;

	if (len == 0 || len > VER_MAX || v[0] == '.')
		return (0);
	for (i = 0; i < len; i++) {
		char	c = v[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
		    c == '+' || c == '-'))
			return (0);
	}
	return (1);
}

/*
 * The kernels file: a version a line, the newest first.  A line that is
 * not a version is skipped; at most KERNELS_MAX.  Returns how many.
 */
static UINTN
kernels_parse(char *t, UINTN len, char vers[KERNELS_MAX][VER_MAX + 1])
{
	UINTN	n = 0, i = 0, start, l;

	while (i < len && n < KERNELS_MAX) {
		start = i;
		while (i < len && t[i] != '\n')
			i++;
		l = i - start;
		if (l > 0 && t[start + l - 1] == '\r')
			l--;
		if (ver_ok(t + start, l)) {
			memcpy(vers[n], t + start, l);
			vers[n][l] = '\0';
			n++;
		}
		i++;
	}
	return (n);
}

static void
puts8(EFI_SYSTEM_TABLE *st, const char *s)
{
	for (; *s != '\0'; s++)
		putc16(st, (CHAR16)(unsigned char)*s);
}

/*
 * Rescue: the kernels listed, the newest first, and the one to boot
 * asked for by its number; Enter is 1, the newest.  Returns its index.
 */
static UINTN
pick(EFI_SYSTEM_TABLE *st, char vers[KERNELS_MAX][VER_MAX + 1], UINTN n)
{
	char	line[8];
	UINTN	i, len, v;

	teletype(st, u"RESCUE KERNELS:\r\n\r\n", TTY_TEXT_US);
	for (i = 0; i < n; i++) {
		puts16(st, u"  ");
		if (i + 1 >= 10)
			putc16(st, (CHAR16)(u'0' + (i + 1) / 10));
		else
			putc16(st, u' ');
		putc16(st, (CHAR16)(u'0' + (i + 1) % 10));
		puts16(st, u"  ");
		puts8(st, vers[i]);
		puts16(st, u"\r\n");
	}
	for (;;) {
		puts16(st, u"\r\nBOOT [1]: ");
		len = con_read_line(st, line, sizeof(line), 1);
		if (len == 0)
			return (0);
		v = 0;
		for (i = 0; i < len; i++) {
			if (line[i] < '0' || line[i] > '9') {
				v = 0;
				break;
			}
			v = v * 10 + (UINTN)(line[i] - '0');
		}
		if (v >= 1 && v <= n)
			return (v - 1);
		puts16(st, u"?ILLEGAL QUANTITY  ERROR\r\n");
	}
}

/* Read path16's a b into a pool buffer, or halt with what was missing. */
static void
must_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const char *a,
    const char *b, UINTN max, void **buf, UINTN *len)
{
	CHAR16	path[PATH_MAX16];

	if (path16(path, PATH_MAX16, a, b) != 0 ||
	    esp_read(image, st, path, max, buf, len) != EFI_SUCCESS) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- ");
		puts16(st, path[0] != 0 ? path : u"a path too long");
		puts16(st, u"\r\n");
		unlock_halt();
	}
}

/*
 * The notes the TPM boot shows over the prompt; the prompt repeats them.
 * D's, the TPM and the password, has no password to fall back on, and
 * the loader never asks the recovery phrase (a fake loader could ask it
 * the same way): it halts, and swmtool recover on the install stick
 * takes the phrase.
 */
static const CHAR16	first_boot[] =
    u"NOTE: TPM seal missing. Login required to reseal TPM.";
static const CHAR16	tpm_uncapped[] =
    u"?TPM ERROR: PCR 8 cap failed";
static const CHAR16	tpm_refused[] =
    u"?TPM ERROR: disk not opened";
static const CHAR16	tpm_changed[] =
    u"?TPM ERROR: disk not opened\r\n"
    u"WARNING: no install or update since last boot: power off; "
    u"tampering suspected";
static const CHAR16	d_changed[] =
    u"?TPM ERROR: boot changed since last seal: tampering suspected; "
    u"power off\r\n";
static const CHAR16	d_refused[] =
    u"?TPM ERROR: TPM gave no key: " KEYS_BYOL_RECOVER_NOTE u"\r\n";

/* The note for tpm_try's rc; none when it unsealed. */
static const CHAR16 *
tpm_note(int rc)
{
	if (rc == 0)
		return ((const CHAR16 *)0);
	if (rc == 1)
		return (first_boot);
	if (rc == -2)
		return (tpm_changed);
	return (tpm_refused);
}

/*
 * An install's D before its first seal: KEYS_BYOL_PHRASE_FILE holds
 * keys_phrase_mark of the master and kw, which only the master's holder
 * makes, and which D's slots made again (recover) change.  A file
 * planted, or kept from before, shows nothing.
 */
static int
phrase_marked(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const uint8_t master[KEYS_MASTER_LEN], const struct keys_wrap *kw)
{
	CHAR16	path[PATH_MAX16];
	uint8_t	mark[KEYS_PHRASE_MARK_LEN];
	void	*buf;
	UINTN	 len;
	int	 ok;

	if (path16(path, PATH_MAX16, KEYS_BYOL_PHRASE_FILE, NULL) != 0 ||
	    esp_read(image, st, path, KEYS_PHRASE_MARK_LEN, &buf, &len) !=
	    EFI_SUCCESS)
		return (0);
	keys_phrase_mark(master, kw, mark);
	ok = len == KEYS_PHRASE_MARK_LEN &&
	    memcmp(buf, mark, KEYS_PHRASE_MARK_LEN) == 0;
	st->BootServices->FreePool(buf);
	explicit_bzero(mark, sizeof(mark));
	return (ok);
}

/*
 * phrase_marked's boot: the recovery phrase, from the master, shown
 * until a key is pressed.  After the seal the password alone opens
 * nothing, and the phrase, typed to swmtool recover on the install
 * stick, is the way in without the TPM.
 */
static void
phrase_show(EFI_SYSTEM_TABLE *st, const uint8_t master[KEYS_MASTER_LEN])
{
	uint8_t	key[KEYS_PHRASE_KEY_LEN];
	char	w[KEYS_PHRASE_MAX], line[2], *p;
	UINTN	i, n;

	keys_phrase_key(master, key);
	keys_phrase_words(key, w);
	explicit_bzero(key, sizeof(key));
	(void)st->ConOut->ClearScreen(st->ConOut);
	teletype(st, u"RECOVERY PHRASE:\r\n\r\n", TTY_TEXT_US);
	for (i = 1, p = w; *p != '\0'; i++) {
		puts16(st, u"  ");
		putc16(st, i >= 10 ? (CHAR16)(u'0' + i / 10) : u' ');
		putc16(st, (CHAR16)(u'0' + i % 10));
		putc16(st, u' ');
		/* Each word in a column of the longest's width, 8. */
		for (n = 0; *p != '\0' && *p != ' '; p++, n++)
			putc16(st, (CHAR16)*p);
		if (*p == ' ')
			p++;
		if (i % 4 == 0)
			puts16(st, u"\r\n");
		else
			for (; n < 10; n++)
				putc16(st, u' ');
	}
	puts16(st, u"\r\nNOTE: write it down. TPM refuses: swmtool "
	    u"recover on install stick.\r\n"
	    u"PRESS RETURN ");
	(void)con_read_line(st, line, sizeof(line), 0);
	explicit_bzero(w, sizeof(w));
	stack_wipe();
}

/* Free kernel k's vmlinuz and initrd, if read. */
static void
kernel_free(EFI_BOOT_SERVICES *bs, void **kern, void **rd)
{
	if (*kern != NULL)
		bs->FreePool(*kern);
	if (*rd != NULL)
		bs->FreePool(*rd);
	*kern = *rd = NULL;
}

/* keys.wrap has a slot of type. */
static int
has_slot(const struct keys_wrap *kw, uint8_t type)
{
	unsigned int	i;

	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++)
		if (kw->slot[i].type == type)
			return (1);
	return (0);
}

/*
 * The TPM's try: ver's sealed secret unsealed, the KEK and, after it, the
 * loader's and the login's TOTP secrets when they are on (keys.h, "The
 * TOTP codes").  0 with kek, and *has_totp 1 with both in codes; 1 when
 * ver has no sealed file (the first boot); -2 when the PCRs are not the
 * sealed values (the boot changed); -1 when it did not unseal otherwise.
 */
static int
tpm_try(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const char *ver,
    uint8_t kek[KEYS_KEK_LEN], struct unlock_codes *codes, int *has_totp)
{
	CHAR16	path[PATH_MAX16];
	uint8_t	sec[KEYS_TOTP_SEALED_LEN];
	void	*buf;
	UINTN	len, got;
	int	u;

	*has_totp = 0;
	if (path16(path, PATH_MAX16, ver, "/" KEYS_BYOL_TPM_FILE) != 0)
		return (-1);
	if (esp_read(image, st, path, TPM2_SEALED_MAX, &buf, &len) !=
	    EFI_SUCCESS)
		return (1);
	u = tpm_unseal(st->BootServices, buf, len, sec, sizeof(sec), &got);
	st->BootServices->FreePool(buf);
	if (u == 0 && got != KEYS_KEK_LEN && got != sizeof(sec))
		u = -1;
	if (u == 0) {
		memcpy(kek, sec, KEYS_KEK_LEN);
		if (got == sizeof(sec)) {
			memcpy(codes->loader, sec + KEYS_KEK_LEN,
			    KEYS_TOTP_LEN);
			memcpy(codes->login, sec + KEYS_KEK_LEN + KEYS_TOTP_LEN,
			    KEYS_TOTP_LEN);
			*has_totp = 1;
		}
	}
	explicit_bzero(sec, sizeof(sec));
	stack_wipe();
	return (u == 0 ? 0 : u == -2 ? -2 : -1);
}

/* The RTC's time, read as UTC (efi.h, EFI_TIME): 0 with *now, or -1. */
static int
rtc_now(EFI_SYSTEM_TABLE *st, uint64_t *now)
{
	EFI_TIME	tm;

	if (st->RuntimeServices->GetTime(&tm, (VOID *)0) != EFI_SUCCESS)
		return (-1);
	*now = keys_totp_time(tm.Year, tm.Month, tm.Day, tm.Hour, tm.Minute,
	    tm.Second);
	return (0);
}

/*
 * unlock's codes->ok: the login code typed, the login secret's
 * (keys_totp_check).
 */
static int
login_ok(EFI_SYSTEM_TABLE *st, const uint8_t *login, const char *typed)
{
	uint64_t	now;

	return (rtc_now(st, &now) == 0 &&
	    keys_totp_check(login, typed, now));
}

/* Each mark in line, right to left, a decimal digit of v, the lowest first. */
static void
digits(CHAR16 *line, CHAR16 mark, uint32_t v)
{
	CHAR16	*p;

	for (p = line; *p != 0; p++)
		;
	while (p-- > line)
		if (*p == mark) {
			*p = (CHAR16)(u'0' + v % 10);
			v /= 10;
		}
}

/*
 * unlock's codes->show: the loader secret's code, the phone's, or the
 * stub is not this one.  The clock is the RTC's, read as UTC (efi.h,
 * EFI_TIME).  In line, c is a digit of the code, s of the seconds left.
 */
static void
totp_show(EFI_SYSTEM_TABLE *st, const uint8_t *loader)
{
	uint64_t	now;
	CHAR16		line[] = u"LOADER CODE ccc ccc  ssS\r\n";

	if (rtc_now(st, &now) != 0) {
		puts16(st, u"?TOTP ERROR -- no clock\r\n");
		return;
	}
	digits(line, u'c', keys_totp(loader, now));
	digits(line, u's', (uint32_t)(KEYS_TOTP_STEP - now % KEYS_TOTP_STEP));
	puts16(st, line);
	puts16(st, u"NOTE: if authenticator does not match boot has been "
	    u"tampered with.\r\n"
	    u"NOTE: hit enter to refresh loader code.\r\n\r\n");
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	static const struct con_look	 look = CON_LOOK_BYOL;
	static EFI_GUID			 li_guid =
					    EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_BOOT_SERVICES		*bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL	*li;
	EFI_INPUT_KEY			 key;
	struct keys_wrap		 kw;
	char				 user[UNLOCK_USER_MAX];
	char				 vers[KERNELS_MAX][VER_MAX + 1];
	CHAR16				 dir[PATH_MAX16];
	uint8_t				 master[KEYS_MASTER_LEN];
	uint8_t				 kek[KEYS_KEK_LEN];
	uint8_t				*disk;
	char				*cmd;
	const char			*targ;
	void				*buf, *kern = NULL, *rd = NULL;
	const CHAR16			*note = (const CHAR16 *)0;
	UINTN				 len, cmd_len, kern_len, rd_len, n;
	UINTN				 i, k, arg;
	CHAR16				*cmd16;
	size_t				 disk_len;
	EFI_HANDLE			 child;
	EFI_STATUS			 s;
	int				 rc = 0, rescue = 0, held;
	int				 by_tpm = 0;
	int				 d, pending, kek_ok = 0;
	int				 tpm_pw = 0;
	int				 has_totp = 0;
	struct unlock_codes		 codes = { .show = totp_show,
					    .ok = login_ok };

	rt_init(bs);
	handoff_init(bs, rootkey, sizeof(rootkey));
	/* The firmware's watchdog off: the prompt waits (swmstub.c). */
	(void)bs->SetWatchdogTimer(0, 0, 0, (CHAR16 *)0);
	/*
	 * A key pressed while the banner typed: the password, not the TPM.
	 * What the firmware left (its boot menu's Enter) thrown away first.
	 */
	con_drain(st);
	welcome(st, &look, (const CHAR16 *)0);
	held = st->ConIn->ReadKeyStroke(st->ConIn, &key) == EFI_SUCCESS;
	explicit_bzero(&key, sizeof(key));

	must_read(image, st, "keys.wrap", NULL, ESP_KEYS_MAX, &buf, &len);
	if (keys_deserialize(&kw, buf, len) != 0) {
		bs->FreePool(buf);
		puts16(st, u"?BAD DATA  ERROR -- keys.wrap is corrupt\r\n");
		unlock_halt();
	}
	bs->FreePool(buf);

	/* The kernels, the newest first, and the command line. */
	must_read(image, st, "kernels", NULL, TEXT_MAX, &buf, &len);
	n = kernels_parse(buf, len, vers);
	bs->FreePool(buf);
	if (n == 0) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- no kernel listed\r\n");
		unlock_halt();
	}
	must_read(image, st, "cmdline", NULL, TEXT_MAX, (void **)&cmd,
	    &cmd_len);
	while (cmd_len > 0 && (cmd[cmd_len - 1] == '\n' ||
	    cmd[cmd_len - 1] == '\r'))
		cmd_len--;

	/*
	 * With a TPM slot (B) or TPM-and-password slots (D): the newest
	 * kernel read and measured, the TPM asked, then the cap, whatever it
	 * answered, so the booted system cannot unseal.  B: the KEK alone
	 * opens the master; not when a key was held: rescue, or the
	 * password.  A cap that fails leaves PCR 8 as sealed: the master the
	 * TPM gave is wiped and the password asked, so no boot the TPM alone
	 * opened runs with the KEK still unsealable (a password boot's root
	 * holds the KEK already).  D: the KEK goes to the prompt, and the
	 * password with it opens the master; every D boot is a password
	 * boot, so a failed cap costs nothing; a D the TPM gives no KEK
	 * opens no slot: it halts, no prompt, the PCRs not the sealed
	 * values (rc -2) said as B's are.  An install's D its first
	 * seal has not finished keeps the password slots: B's notes, as the
	 * password opens it, and the recovery phrase shown after it.
	 */
	k = 0;
	d = has_slot(&kw, KEYS_SLOT_TPM_PASSWORD);
	pending = d && has_slot(&kw, KEYS_SLOT_PASSWORD);
	if (d || has_slot(&kw, KEYS_SLOT_TPM)) {
		must_read(image, st, vers[k], "/vmlinuz", KERNEL_MAX, &kern,
		    &kern_len);
		must_read(image, st, vers[k], "/initrd", INITRD_MAX, &rd,
		    &rd_len);
		(void)tpm_measure(bs, kern, kern_len, "scrotwmos kernel");
		(void)tpm_measure(bs, rd, rd_len, "scrotwmos initrd");
		(void)tpm_measure(bs, cmd, cmd_len, "scrotwmos cmdline");
		if (d || !held) {
			rc = tpm_try(image, st, vers[k], kek, &codes,
			    &has_totp);
			kek_ok = rc == 0;
			if (kek_ok && !d) {
				by_tpm = keys_unwrap_tpm(&kw, kek, master) >= 0;
				if (!by_tpm)
					rc = -1;
			}
			note = tpm_note(rc);
		}
		if (tpm_cap(bs) != 0 && by_tpm) {
			explicit_bzero(master, sizeof(master));
			by_tpm = 0;
			note = tpm_uncapped;
		}
		if (d && !pending && !kek_ok) {
			explicit_bzero(&kw, sizeof(kw));
			puts16(st, rc == -2 ? d_changed : d_refused);
			unlock_halt();
		}
	}

	if (!by_tpm) {
		if (note != (const CHAR16 *)0) {
			puts16(st, note);
			puts16(st, u"\r\n\r\n");
		}
		rc = unlock(st, &look, note, &kw, user, master,
		    d && kek_ok ? kek : NULL, d && has_totp ? &codes : NULL,
		    NULL, NULL);
		tpm_pw = kw.slot[rc].type == KEYS_SLOT_TPM_PASSWORD;
		rescue = strlen(user) == sizeof(KEYS_RESCUE_USER) - 1 &&
		    memcmp(user, KEYS_RESCUE_USER,
		    sizeof(KEYS_RESCUE_USER)) == 0;
		explicit_bzero(user, sizeof(user));
		if (d && kw.slot[rc].type == KEYS_SLOT_PASSWORD &&
		    phrase_marked(image, st, master, &kw))
			phrase_show(st, master);
	}
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&codes, sizeof(codes));
	explicit_bzero(&kw, sizeof(kw));
	(void)st->ConOut->ClearScreen(st->ConOut);

	/*
	 * The disk key: its blob named and opened with the master, laid as
	 * the key's archive; the master's last use.
	 */
	rc = -1;
	buf = NULL;
	len = 0;
	if (path16(dir, PATH_MAX16, NULL, NULL) == 0 &&
	    blob_read(image, st, dir, master, KEYS_BLOB_DISK, NULL,
	    KEYS_DISK_KEY_LEN, &buf, &len, &disk, &disk_len) == 0 &&
	    disk_len == KEYS_DISK_KEY_LEN)
		rc = keys_rootkey_cpio(disk, rootkey);
	blob_free(st, buf, len);
	explicit_bzero(master, sizeof(master));
	stack_wipe();
	if (rc != 0) {
		puts16(st, u"?LOAD  ERROR -- disk key failed\r\n");
		unlock_halt();
	}
	teletype(st, u"ACCESS GRANTED.\r\n", TTY_TEXT_US);

	/* The kernel: the newest, or rescue's pick. */
	if (rescue && (k = pick(st, vers, n)) != 0)
		kernel_free(bs, &kern, &rd);

	/*
	 * Its command line, a line of ASCII, as the kernel's UTF-16; after a
	 * TPM boot, KEYS_BYOL_TPM_ARG after it: the session starts locked;
	 * after D's, KEYS_BYOL_TPMPW_ARG: its seal held, none needed.
	 */
	targ = by_tpm ? KEYS_BYOL_TPM_ARG : tpm_pw ? KEYS_BYOL_TPMPW_ARG :
	    NULL;
	arg = targ != NULL ? strlen(targ) + 1 : 0;	/* ' ' and it */
	if (bs->AllocatePool(EfiLoaderData, (cmd_len + arg + 1) *
	    sizeof(CHAR16), (void **)&cmd16) != EFI_SUCCESS) {
		puts16(st, u"?OUT OF MEMORY  ERROR\r\n");
		unlock_halt();
	}
	for (i = 0; i < cmd_len; i++)
		cmd16[i] = (CHAR16)(unsigned char)cmd[i];
	if (arg > 0) {
		cmd16[i++] = u' ';
		for (len = 0; len < arg - 1; len++)
			cmd16[i++] = (CHAR16)targ[len];
	}
	cmd16[i] = 0;
	bs->FreePool(cmd);

	teletype(st, u"LOADING ", TTY_TEXT_US);
	puts8(st, vers[k]);
	puts16(st, u"\r\n");
	if (kern == NULL) {
		must_read(image, st, vers[k], "/vmlinuz", KERNEL_MAX, &kern,
		    &kern_len);
		must_read(image, st, vers[k], "/initrd", INITRD_MAX, &rd,
		    &rd_len);
	}
	handoff_prefix(rd, rd_len);

	/*
	 * Start it: the kernel from memory, its command line in its load
	 * options, the initrd offered just before StartImage.  A StartImage
	 * that returns, or any failure, halts, and the halt wipes the key.
	 */
	s = bs->LoadImage((UINT8)0, image, (VOID *)0, kern, kern_len, &child);
	bs->FreePool(kern);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- LoadImage failed\r\n");
		unlock_halt();
	}
	if (bs->HandleProtocol(child, &li_guid, (void **)&li) != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- no loaded image\r\n");
		unlock_halt();
	}
	li->LoadOptions = cmd16;
	li->LoadOptionsSize = (UINT32)((i + 1) * sizeof(CHAR16));
	handoff_offer(st, sizeof(rootkey));
	s = bs->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	puts16(st, u"?BREAK  ERROR -- the kernel returned\r\n");
	(void)s;
	unlock_halt();
}
