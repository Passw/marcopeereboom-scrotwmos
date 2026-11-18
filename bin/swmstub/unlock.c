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
 * The unlock both boot stubs share: the prompt and its tries, the sealed
 * blobs off the ESP, and the initrd that carries a secret to the kernel.
 *
 * The handoff is the Linux initrd protocol: LoadFile2 on a handle whose
 * device path is the LINUX_EFI_INITRD_MEDIA vendor node.  The kernel's EFI
 * stub calls it twice, for the size (NULL buffer) and then to fill its own
 * pages.  The fill is the last use: the secret is wiped the moment it is
 * copied, and a later call finds nothing.  Not an EFI variable: after
 * ExitBootServices a volatile variable is read-only, so the OS could not
 * delete it, and it held the secret until reset.
 *
 * The kernel fails its own boot if the LoadFile2 it finds does not answer
 * the size query (drivers/firmware/efi/libstub/efi-stub-helper.c,
 * efi_load_initrd_dev_path and efi_load_initrd; x86-stub.c efi_stub_entry).
 * So a second taker that got the archive first stops the boot, and a
 * foreign provider on the device path would feed the kernel its own
 * initrd.  The stub is therefore the only provider (initrd.c), and it
 * installs the protocol just before StartImage: the window between the
 * install and the kernel's call holds nothing of the stub's but
 * StartImage itself.
 *
 * The kernel reads an uncompressed archive after a compressed one only on
 * a 4-byte boundary, and skips zeros (init/initramfs.c, unpack_to_rootfs):
 * the prefix (dracut's initramfs is any length) is padded so.
 *
 * The state is static: the firmware keeps the protocol pointers until the
 * kernel calls ExitBootServices.  unlock_halt wipes it on every path that
 * halts, so a failed boot leaves no secret behind.
 */
#include "unlock.h"

/* A failed unlock: the tries in a boot, and the wait after one, doubled. */
#define DENY_TRIES	3
#define DENY_US_FIRST	1000000		/* 1 s */
/* What LOGIN CODE reads: six digits, a space or two between. */
#define CODE_MAX	16

static struct {
	EFI_LOAD_FILE2_PROTOCOL	 lf2;	/* the kernel calls it as This */
	EFI_BOOT_SERVICES	*bs;
	int			 live;
	uint8_t			*pre;	/* the prefix, pool */
	UINTN			 pre_len;
	uint8_t			*sec;	/* the caller's, wiped */
	UINTN			 sec_cap;
	UINTN			 sec_len;
} handoff;

static void
handoff_wipe(void)
{
	if (handoff.sec != NULL)
		explicit_bzero(handoff.sec, handoff.sec_cap);
	handoff.sec_len = 0;
	handoff.live = 0;
	if (handoff.pre != NULL)
		handoff.bs->FreePool(handoff.pre);
	handoff.pre = NULL;
	handoff.pre_len = 0;
}

void
handoff_init(EFI_BOOT_SERVICES *bs, uint8_t *sec, UINTN cap)
{
	handoff.bs = bs;
	handoff.sec = sec;
	handoff.sec_cap = cap;
}

void
handoff_prefix(void *pool, UINTN len)
{
	handoff.pre = pool;
	handoff.pre_len = len;
}

void
unlock_halt(void)
{
	handoff_wipe();
	stack_wipe();
	con_halt();
}

/*
 * The lockout after DENY_TRIES failures: halt with the interrupts off.
 * The firmware's keyboard drivers poll on the timer: with it stopped they
 * collect no more keys and act on no Ctrl-Alt-Del, which would be a warm
 * reset and three more tries.  The power button still works.  Keys read
 * before stay in the drivers' ring buffers, which nothing zeroes.  A
 * reset before the third failure is not stopped: about two guesses per
 * warm reset.
 */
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
	UINTN	pad = (4 - handoff.pre_len % 4) % 4;
	UINTN	need = handoff.pre_len + pad + handoff.sec_len;

	(void)fp;
	if (this != &handoff.lf2 || size == NULL)
		return (EFI_INVALID_PARAMETER);
	if (boot_policy)			/* not in LoadFile2 */
		return (EFI_UNSUPPORTED);
	if (!handoff.live)
		return (EFI_NOT_FOUND);		/* taken, or wiped */
	if (buf == NULL || *size < need) {
		*size = need;
		return (EFI_BUFFER_TOO_SMALL);
	}
	if (handoff.pre_len > 0)
		memcpy(buf, handoff.pre, handoff.pre_len);
	memset((uint8_t *)buf + handoff.pre_len, 0, pad);
	memcpy((uint8_t *)buf + handoff.pre_len + pad, handoff.sec,
	    handoff.sec_len);
	*size = need;
	handoff_wipe();			/* the kernel holds the only copy */
	return (EFI_SUCCESS);
}

/*
 * The stub is the only initrd provider (initrd.c): a provider already
 * there halts; so does any failure to put ours down.  Called just before
 * StartImage, on the one path that reaches it.
 */
void
handoff_offer(EFI_SYSTEM_TABLE *st, UINTN len)
{
	handoff.sec_len = len;
	handoff.live = 1;
	handoff.lf2.LoadFile = handoff_load_file;
	if (initrd_foreign(handoff.bs) ||
	    initrd_offer(handoff.bs, &handoff.lf2) != 0) {
		puts16(st, u"?LOAD  ERROR -- boot image failed\r\n");
		unlock_halt();
	}
}

int
unlock(EFI_SYSTEM_TABLE *st, const struct con_look *look, const CHAR16 *warn,
    const struct keys_wrap *kw, char user[UNLOCK_USER_MAX],
    uint8_t master[KEYS_MASTER_LEN], const uint8_t *tpm,
    struct unlock_codes *codes,
    void (*live)(const uint8_t *, const char *, void *), void *arg)
{
	char	pass[UNLOCK_PASS_MAX], code[CODE_MAX];
	UINTN	deny_us = DENY_US_FIRST, tries = 0;
	int	rc;

	if (codes != NULL)
		codes->show(st, codes->loader);
	teletype(st, u"READY.\r\n", TTY_TEXT_US);
	for (;;) {
		/*
		 * The prompt echoes what it reads: keys typed before it (in
		 * the banner, or the wait after a failure -- often the
		 * password again) are thrown away, or they would show.
		 */
		con_drain(st);
		/*
		 * The login code first: no username or password is asked
		 * without the phone.  It is checked as it is typed, and
		 * again after the password, so a prompt left open does not
		 * take password tries once the code is stale.  A wrong one
		 * is a try spent; that no username is asked then says the
		 * code was wrong.  Return alone: a fresh loader code, no try
		 * spent.
		 */
		rc = -1;
		if (codes != NULL) {
			puts16(st, u"LOGIN CODE: ");
			(void)con_read_line(st, code, sizeof(code), 1);
			if (code[0] == '\0') {
				explicit_bzero(code, sizeof(code));
				codes->show(st, codes->loader);
				continue;
			}
		}
		if (codes == NULL || codes->ok(st, codes->login, code)) {
			puts16(st, u"USERNAME: ");
			(void)con_read_line(st, user, UNLOCK_USER_MAX, 1);
			puts16(st, u"PASSWORD: ");
			(void)con_read_line(st, pass, sizeof(pass), 0);

			/*
			 * The password goes straight into keys_unwrap -- no
			 * copy (keys_unwrap wipes the KEK it derives) -- and
			 * is wiped the instant it is done with, whether it
			 * opened or not.  The username selects the slot, so a
			 * wrong username and a wrong password are the same
			 * "unlock failed", by design.
			 */
			if (tpm != NULL)
				rc = keys_unwrap_tpm_password(kw, tpm, user,
				    pass, master);
			if (rc < 0)
				rc = keys_unwrap(kw, user, pass, master);
			/*
			 * The recovery slot is swmtool recover's, never the
			 * loader's: a loader that took the phrase teaches the
			 * user to type it to a fake one.
			 */
			if (rc >= 0 && (kw->slot[rc].type ==
			    KEYS_SLOT_RECOVERY_CODE || (codes != NULL &&
			    !codes->ok(st, codes->login, code)))) {
				explicit_bzero(master, KEYS_MASTER_LEN);
				rc = -1;
			}
		}
		explicit_bzero(code, sizeof(code));
		if (rc >= 0 && live != NULL)
			live(master, pass, arg);
		explicit_bzero(pass, sizeof(pass));
		if (rc >= 0)
			return (rc);
		puts16(st, u"?ACCESS DENIED -- unlock failed\r\n");
		/*
		 * master is all-zero here (keys_unwrap zeroes it on failure),
		 * but wiped anyway, so the invariant is structural.  The
		 * username names a slot: it goes too, so the next try starts
		 * from nothing of this one.  All of it before the wait.
		 */
		explicit_bzero(master, KEYS_MASTER_LEN);
		explicit_bzero(user, UNLOCK_USER_MAX);
		stack_wipe();
		/*
		 * DENY_TRIES in a boot, then the lockout: guessing at the
		 * keyboard costs a power cycle per few tries.  keys.wrap can
		 * be attacked offline at any rate; the password is the
		 * barrier.  The screen and codes are wiped first: the screen
		 * keeps no username, and the lockout never returns.
		 */
		if (++tries == DENY_TRIES) {
			if (codes != NULL)
				explicit_bzero(codes, sizeof(*codes));
			(void)st->ConOut->ClearScreen(st->ConOut);
			puts16(st,
			    u"?TOO MANY TRIES -- power off to retry\r\n");
			lockout(st);
		}
		/* Ask again after the wait; the screen keeps no username. */
		(void)st->BootServices->Stall(deny_us);
		deny_us *= 2;
		welcome(st, look, warn);
		if (codes != NULL)
			codes->show(st, codes->loader);
		teletype(st, u"TRY AGAIN.\r\n", TTY_TEXT_US);
	}
}

int
blob_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const CHAR16 *dir,
    const uint8_t master[KEYS_MASTER_LEN], int kind, const char *user,
    size_t cap, void **blob, UINTN *blob_len, uint8_t **pt, size_t *len)
{
	char	name[KEYS_BLOB_NAME_LEN + 1];
	CHAR16	path[UNLOCK_DIR_MAX + KEYS_BLOB_NAME_LEN + 1];
	UINTN	n, k;

	*blob = NULL;
	*blob_len = 0;
	for (n = 0; dir[n] != 0; n++) {
		if (n + KEYS_BLOB_NAME_LEN + 1 >=
		    sizeof(path) / sizeof(path[0]))
			return (-1);
		path[n] = dir[n];
	}
	if (keys_blob_name(master, kind, user, name) != 0)
		return (-1);
	for (k = 0; k < KEYS_BLOB_NAME_LEN; k++)
		path[n + k] = (CHAR16)(unsigned char)name[k];
	path[n + KEYS_BLOB_NAME_LEN] = 0;
	if (esp_read(image, st, path, cap + KEYS_BLOB_OVERHEAD, blob,
	    blob_len) != EFI_SUCCESS) {
		*blob = NULL;
		return (-1);
	}
	if (keys_blob_open(master, name, *blob, *blob_len, pt, len) != 0)
		return (-2);
	return (0);
}

/* Wipe and free what blob_read read: it may hold a plaintext secret. */
void
blob_free(EFI_SYSTEM_TABLE *st, void *blob, UINTN blob_len)
{
	if (blob == NULL)
		return;
	explicit_bzero(blob, blob_len);
	st->BootServices->FreePool(blob);
}
