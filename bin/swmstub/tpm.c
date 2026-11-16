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
 * byol's TPM boot, the stub's half (doc/design-byol-tpm.md): the
 * firmware's EFI_TCG2_PROTOCOL measures what the stub boots and carries
 * lib/libtpm's commands.  No TPM, or a firmware without the protocol:
 * nothing is measured and nothing unseals, and the stub asks the
 * password, as with no TPM slot.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"
#include "lib/libtpm/tpm2.h"

/* The cap's bytes: any, so long as no boot's measurement is them. */
static const char	cap[] = "scrotwmos: the TPM's key was taken";

/* The commands' buffers: 8 KiB, static, wiped after the unseal. */
static struct tpm2	t;

static EFI_TCG2_PROTOCOL *
tcg2(EFI_BOOT_SERVICES *bs)
{
	static EFI_GUID		 guid = EFI_TCG2_PROTOCOL_GUID;
	EFI_TCG2_PROTOCOL	*p;

	if (bs->LocateProtocol(&guid, (VOID *)0, (VOID **)&p) != EFI_SUCCESS)
		return ((EFI_TCG2_PROTOCOL *)0);
	return (p);
}

int
tpm_measure(EFI_BOOT_SERVICES *bs, const void *buf, UINTN len,
    const char *what)
{
	EFI_TCG2_PROTOCOL	*p;
	union {
		EFI_TCG2_EVENT	e;
		UINT8		b[sizeof(EFI_TCG2_EVENT) + 64];
	}			 ev;
	UINTN			 n = strlen(what);

	if ((p = tcg2(bs)) == (EFI_TCG2_PROTOCOL *)0 || n > 64)
		return (-1);
	ev.e.Size = (UINT32)(sizeof(EFI_TCG2_EVENT) + n);
	ev.e.Header.HeaderSize = sizeof(EFI_TCG2_EVENT_HEADER);
	ev.e.Header.HeaderVersion = EFI_TCG2_EVENT_HEADER_VERSION;
	ev.e.Header.PCRIndex = KEYS_BYOL_TPM_PCR;
	ev.e.Header.EventType = EV_IPL;
	memcpy(ev.e.Event, what, n);
	return (p->HashLogExtendEvent(p, 0, (UINT64)(UINTN)buf, len,
	    &ev.e) == EFI_SUCCESS ? 0 : -1);
}

int
tpm_cap(EFI_BOOT_SERVICES *bs)
{
	return (tpm_measure(bs, cap, sizeof(cap) - 1, "scrotwmos cap"));
}

/* lib/libtpm's transport: SubmitCommand, the response's size its own. */
static int
xfer(void *arg, const uint8_t *cmd, size_t clen, uint8_t *rsp,
    size_t *rlen)
{
	EFI_TCG2_PROTOCOL	*p = arg;
	size_t			 n;

	if (p->SubmitCommand(p, (UINT32)clen, (UINT8 *)(uintptr_t)cmd,
	    (UINT32)*rlen, rsp) != EFI_SUCCESS)
		return (-1);
	n = (size_t)rsp[2] << 24 | (size_t)rsp[3] << 16 |
	    (size_t)rsp[4] << 8 | rsp[5];
	if (n < 10 || n > *rlen)
		return (-1);
	*rlen = n;
	return (0);
}

int
tpm_unseal(EFI_BOOT_SERVICES *bs, const void *file, UINTN len, UINT8 *kek,
    UINTN kek_len)
{
	EFI_TCG2_PROTOCOL	*p;
	struct tpm2_sealed	 s;
	size_t			 got = 0;
	int			 rc = -1;

	explicit_bzero(kek, kek_len);
	if ((p = tcg2(bs)) == (EFI_TCG2_PROTOCOL *)0 ||
	    tpm2_sealed_decode(&s, file, len) != 0)
		return (-1);
	rng_init(bs);
	tpm2_init(&t, xfer, p, rng_buf);
	if (tpm2_unseal(&t, &s, kek, kek_len, &got) == 0 && got == kek_len)
		rc = 0;
	else {
		explicit_bzero(kek, kek_len);
		if (TPM2_RC_POLICY_FAIL(t.rc))
			rc = -2;
	}
	explicit_bzero(&t, sizeof(t));
	return (rc);
}
