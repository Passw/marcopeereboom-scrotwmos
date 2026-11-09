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
 *	\EFI\scrotwmos\keys.wrap	the slots
 *	\EFI\scrotwmos\<name>		the disk key, sealed (keys_blob_name)
 *	\EFI\scrotwmos\cmdline		the kernel's command line
 *	\EFI\scrotwmos\kernels		a version a line, the newest first
 *	\EFI\scrotwmos\<ver>\vmlinuz	each kernel, and its
 *	\EFI\scrotwmos\<ver>\initrd	initramfs
 *
 * Unlike swmstub, nothing here is signed: the kernel, the initrd and the
 * command line are the ESP's as they are, as on byol before this stub.
 * The key goes to whatever kernel the ESP holds.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

#define USER_MAX	(KEYS_WORLD_USER_MAX + 1)	/* typed bytes + NUL */
#define PASS_MAX	(KEYS_WORLD_PASS_MAX + 1)	/* typed bytes + NUL */

/* A failed unlock: the tries in a boot, and the wait after one, doubled. */
#define DENY_TRIES	3
#define DENY_US_FIRST	1000000		/* 1 s */

#define DIR		u"\\EFI\\scrotwmos\\"
#define TEXT_MAX	4096			/* cmdline, kernels */
#define KERNEL_MAX	(256U << 20)		/* vmlinuz */
#define INITRD_MAX	(512U << 20)		/* dracut's initramfs */
#define KERNELS_MAX	16			/* listed */
#define VER_MAX		63			/* a version's bytes */
#define PATH_MAX16	(sizeof(DIR) / 2 + VER_MAX + 16)

EFI_STATUS EFIAPI efi_main(EFI_HANDLE, EFI_SYSTEM_TABLE *);

/*
 * The initrd the kernel's EFI stub takes through LoadFile2 (initrd.c):
 * dracut's, zeros to a 4-byte boundary, then the key's archive.  The
 * kernel reads an uncompressed archive after a compressed one only on a
 * 4-byte boundary, and skips the zeros (init/initramfs.c,
 * unpack_to_rootfs); dracut's is any length.  The key lives here alone,
 * wiped the moment the kernel has its copy, and on every halt.
 */
static struct {
	EFI_LOAD_FILE2_PROTOCOL	 lf2;
	EFI_BOOT_SERVICES	*bs;
	int			 live;
	uint8_t			*rd;		/* dracut's, pool */
	UINTN			 rd_len;
	uint8_t			 key[KEYS_ROOTKEY_CPIO_LEN];
} handoff;

static void
handoff_wipe(void)
{
	explicit_bzero(handoff.key, sizeof(handoff.key));
	if (handoff.rd != NULL)
		handoff.bs->FreePool(handoff.rd);
	handoff.rd = NULL;
	handoff.rd_len = 0;
	handoff.live = 0;
}

static void __attribute__((noreturn))
halt(void)
{
	handoff_wipe();
	stack_wipe();
	con_halt();
}

/* The lockout: halt with the interrupts off (swmstub.c, lockout). */
static void __attribute__((noreturn))
lockout(EFI_SYSTEM_TABLE *st)
{
	handoff_wipe();
	con_drain(st);
	for (;;)
		__asm__ volatile ("cli; hlt");
}

static EFI_STATUS EFIAPI
handoff_load_file(EFI_LOAD_FILE2_PROTOCOL *this, EFI_DEVICE_PATH_PROTOCOL *fp,
    UINT8 boot_policy, UINTN *size, VOID *buf)
{
	UINTN	pad = (4 - handoff.rd_len % 4) % 4;
	UINTN	need = handoff.rd_len + pad + sizeof(handoff.key);

	(void)fp;
	if (this != &handoff.lf2 || size == NULL)
		return (EFI_INVALID_PARAMETER);
	if (boot_policy)
		return (EFI_UNSUPPORTED);
	if (!handoff.live)
		return (EFI_NOT_FOUND);		/* taken, or wiped */
	if (buf == NULL || *size < need) {
		*size = need;
		return (EFI_BUFFER_TOO_SMALL);
	}
	memcpy(buf, handoff.rd, handoff.rd_len);
	memset((uint8_t *)buf + handoff.rd_len, 0, pad);
	memcpy((uint8_t *)buf + handoff.rd_len + pad, handoff.key,
	    sizeof(handoff.key));
	*size = need;
	handoff_wipe();			/* the kernel holds the only copy */
	return (EFI_SUCCESS);
}

/* DIR + name (ASCII) into out, UTF-16.  -1 when it does not fit. */
static int
path16(CHAR16 *out, UINTN cap, const char *a, const char *b)
{
	const CHAR16	*d = DIR;
	UINTN		 n = 0;

	for (; *d != 0; d++)
		if (n + 1 < cap)
			out[n++] = *d;
	for (; a != NULL && *a != '\0' && n + 1 < cap; a++)
		out[n++] = (CHAR16)(unsigned char)*a;
	for (; b != NULL && *b != '\0' && n + 1 < cap; b++)
		out[n++] = (CHAR16)(unsigned char)*b;
	if ((a != NULL && *a != '\0') || (b != NULL && *b != '\0') ||
	    n + 1 >= cap)
		return (-1);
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
 * asked for by its number; Enter is the newest.  Returns its index.
 */
static UINTN
pick(EFI_SYSTEM_TABLE *st, char vers[KERNELS_MAX][VER_MAX + 1], UINTN n)
{
	char	line[8];
	UINTN	i, len, v;

	teletype(st, u"RESCUE.  THE KERNELS, THE NEWEST FIRST:\r\n\r\n",
	    TTY_TEXT_US);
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
		puts16(st, u"\r\nBOOT WHICH? (ENTER: 1) ");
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

/* Read DIR + a + b into a pool buffer, or halt with what was missing. */
static void
must_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const char *a,
    const char *b, UINTN max, void **buf, UINTN *len)
{
	CHAR16	path[PATH_MAX16];

	if (path16(path, PATH_MAX16, a, b) != 0 ||
	    esp_read(image, st, path, max, buf, len) != EFI_SUCCESS) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- ");
		puts16(st, path);
		puts16(st, u"\r\n");
		halt();
	}
}

EFI_STATUS EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
	static const struct con_look look = CON_LOOK_BYOL;
	static EFI_GUID	 li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_BOOT_SERVICES *bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL *li;
	struct keys_wrap kw;
	char		 user[USER_MAX];
	char		 pass[PASS_MAX];
	char		 name[KEYS_BLOB_NAME_LEN + 1];
	char		 vers[KERNELS_MAX][VER_MAX + 1];
	uint8_t		 master[KEYS_MASTER_LEN];
	uint8_t		*disk;
	void		*buf, *kern;
	UINTN		 len, kern_len, deny_us, tries, n, i, k;
	CHAR16		*cmd16;
	size_t		 disk_len;
	EFI_HANDLE	 child;
	EFI_STATUS	 s;
	int		 rc, rescue;

	rt_init(bs);
	handoff.bs = bs;
	/* The firmware's watchdog off: the prompt waits (swmstub.c). */
	(void)bs->SetWatchdogTimer(0, 0, 0, (CHAR16 *)0);
	welcome(st, &look, (const CHAR16 *)0);

	must_read(image, st, "keys.wrap", NULL, ESP_KEYS_MAX, &buf, &len);
	if (keys_deserialize(&kw, buf, len) != 0) {
		bs->FreePool(buf);
		puts16(st, u"?BAD DATA  ERROR -- keys.wrap is corrupt\r\n");
		halt();
	}
	bs->FreePool(buf);
	teletype(st, u"READY.\r\n", TTY_TEXT_US);

	deny_us = DENY_US_FIRST;
	tries = 0;
	for (;;) {
		con_drain(st);
		puts16(st, u"USERNAME: ");
		(void)con_read_line(st, user, sizeof(user), 1);
		puts16(st, u"PASSWORD: ");
		(void)con_read_line(st, pass, sizeof(pass), 0);
		rc = keys_unwrap(&kw, user, pass, master);
		explicit_bzero(pass, sizeof(pass));
		if (rc >= 0)
			break;
		puts16(st, u"?ACCESS DENIED -- unlock failed\r\n");
		explicit_bzero(master, sizeof(master));
		explicit_bzero(user, sizeof(user));
		stack_wipe();
		if (++tries == DENY_TRIES) {
			(void)st->ConOut->ClearScreen(st->ConOut);
			puts16(st, u"?TOO MANY TRIES -- power off to retry\r\n");
			lockout(st);
		}
		(void)bs->Stall(deny_us);
		deny_us *= 2;
		welcome(st, &look, (const CHAR16 *)0);
		teletype(st, u"TRY AGAIN.\r\n", TTY_TEXT_US);
	}
	rescue = strlen(user) == sizeof(KEYS_RESCUE_USER) - 1 &&
	    memcmp(user, KEYS_RESCUE_USER, sizeof(KEYS_RESCUE_USER)) == 0;
	explicit_bzero(user, sizeof(user));
	explicit_bzero(&kw, sizeof(kw));
	(void)st->ConOut->ClearScreen(st->ConOut);

	/*
	 * The disk key: its blob named and opened with the master, laid as
	 * the key's archive; the master's last use.
	 */
	rc = -1;
	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) == 0) {
		CHAR16	path[PATH_MAX16];

		buf = NULL;
		if (path16(path, PATH_MAX16, name, NULL) == 0 &&
		    esp_read(image, st, path, KEYS_DISK_KEY_LEN +
		    KEYS_BLOB_OVERHEAD, &buf, &len) == EFI_SUCCESS &&
		    keys_blob_open(master, name, buf, len, &disk,
		    &disk_len) == 0 && disk_len == KEYS_DISK_KEY_LEN)
			rc = keys_rootkey_cpio(disk, handoff.key);
		if (buf != NULL) {
			explicit_bzero(buf, len);
			bs->FreePool(buf);
		}
	}
	explicit_bzero(master, sizeof(master));
	explicit_bzero(name, sizeof(name));
	stack_wipe();
	if (rc != 0) {
		puts16(st, u"?LOAD  ERROR -- disk key failed\r\n");
		halt();
	}
	teletype(st, u"ACCESS GRANTED.\r\n", TTY_TEXT_US);

	/* The kernel: the newest, or rescue's pick. */
	must_read(image, st, "kernels", NULL, TEXT_MAX, &buf, &len);
	n = kernels_parse(buf, len, vers);
	bs->FreePool(buf);
	if (n == 0) {
		puts16(st, u"?FILE NOT FOUND  ERROR -- no kernel listed\r\n");
		halt();
	}
	k = rescue ? pick(st, vers, n) : 0;

	/* Its command line, a line of ASCII, as the kernel's UTF-16. */
	must_read(image, st, "cmdline", NULL, TEXT_MAX, &buf, &len);
	while (len > 0 && (((char *)buf)[len - 1] == '\n' ||
	    ((char *)buf)[len - 1] == '\r'))
		len--;
	if (bs->AllocatePool(EfiLoaderData, (len + 1) * sizeof(CHAR16),
	    (void **)&cmd16) != EFI_SUCCESS) {
		puts16(st, u"?OUT OF MEMORY  ERROR\r\n");
		halt();
	}
	for (i = 0; i < len; i++)
		cmd16[i] = (CHAR16)((unsigned char *)buf)[i];
	cmd16[len] = 0;
	bs->FreePool(buf);

	teletype(st, u"LOADING ", TTY_TEXT_US);
	puts8(st, vers[k]);
	puts16(st, u"\r\n");
	{
		char	sub[VER_MAX + 1 + 8];

		len = strlen(vers[k]);
		memcpy(sub, vers[k], len);
		memcpy(sub + len, "\\vmlinuz", 9);
		must_read(image, st, sub, NULL, KERNEL_MAX, &kern, &kern_len);
		memcpy(sub + len, "\\initrd", 8);
		must_read(image, st, sub, NULL, INITRD_MAX, &buf, &len);
		handoff.rd = buf;
		handoff.rd_len = len;
	}

	/*
	 * Start it: the kernel from memory, its command line in its load
	 * options, the initrd offered just before StartImage (swmstub.c,
	 * handoff_offer).  A StartImage that returns, or any failure, halts,
	 * and the halt wipes the key.
	 */
	s = bs->LoadImage((UINT8)0, image, (VOID *)0, kern, kern_len, &child);
	bs->FreePool(kern);
	if (s != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- LoadImage failed\r\n");
		halt();
	}
	if (bs->HandleProtocol(child, &li_guid, (void **)&li) != EFI_SUCCESS) {
		puts16(st, u"?LOAD  ERROR -- no loaded image\r\n");
		halt();
	}
	for (len = 0; cmd16[len] != 0; len++)
		;
	li->LoadOptions = cmd16;
	li->LoadOptionsSize = (UINT32)((len + 1) * sizeof(CHAR16));
	handoff.lf2.LoadFile = handoff_load_file;
	handoff.live = 1;
	if (initrd_foreign(bs) || initrd_offer(bs, &handoff.lf2) != 0) {
		puts16(st, u"?LOAD  ERROR -- initrd failed\r\n");
		halt();
	}
	s = bs->StartImage(child, (UINTN *)0, (CHAR16 **)0);
	puts16(st, u"?BREAK  ERROR -- the kernel returned\r\n");
	(void)s;
	halt();
}
