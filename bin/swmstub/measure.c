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
 * The loaders' measurements (KEYS_TPM_PCR): the firmware's
 * EFI_TCG2_PROTOCOL hashes what a loader starts into the PCR and logs it,
 * before the loader starts it.  No TPM, or a firmware without the
 * protocol: nothing is measured.  The unseal is tpm.c's, byol's alone.
 */
#include "efi.h"
#include "lib/libkeys/keys.h"

/* The cap's bytes: any, so long as no boot's measurement is them. */
static const char	cap[] = "scrotwmos: the TPM's key was taken";

EFI_TCG2_PROTOCOL *
tpm_tcg2(EFI_BOOT_SERVICES *bs)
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

	if ((p = tpm_tcg2(bs)) == (EFI_TCG2_PROTOCOL *)0 || n > 64)
		return (-1);
	ev.e.Size = (UINT32)(sizeof(EFI_TCG2_EVENT) + n);
	ev.e.Header.HeaderSize = sizeof(EFI_TCG2_EVENT_HEADER);
	ev.e.Header.HeaderVersion = EFI_TCG2_EVENT_HEADER_VERSION;
	ev.e.Header.PCRIndex = KEYS_TPM_PCR;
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
