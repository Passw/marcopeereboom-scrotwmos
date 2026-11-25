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
 * firmware's EFI_TCG2_PROTOCOL carries lib/libtpm's commands (measure.c
 * measures).  No TPM, or a firmware without the protocol: nothing
 * unseals, and the stub asks the password, as with no TPM slot.
 */
#include "efi.h"
#include "lib/libtpm/tpm2.h"

/* The commands' buffers: 8 KiB, static, wiped after the unseal. */
static struct tpm2	t;

/* The firmware's TPM, and the most its responses are (efi.h). */
struct tcg {
	EFI_TCG2_PROTOCOL	*p;
	UINT32			 max;
};

/*
 * The firmware's TPM into c, its MaxResponseSize the buffer's size
 * SubmitCommand is given (TPM2_BUF_MAX at most, and when GetCapability
 * says none).  0, or -1: no TPM.
 */
static int
tcg_open(EFI_BOOT_SERVICES *bs, struct tcg *c)
{
	EFI_TCG2_BOOT_SERVICE_CAPABILITY	cap;

	if ((c->p = tpm_tcg2(bs)) == (EFI_TCG2_PROTOCOL *)0)
		return (-1);
	memset(&cap, 0, sizeof(cap));
	cap.Size = sizeof(cap);
	c->max = TPM2_BUF_MAX;
	if (c->p->GetCapability(c->p, &cap) == EFI_SUCCESS &&
	    cap.MaxResponseSize != 0 && cap.MaxResponseSize < c->max)
		c->max = cap.MaxResponseSize;
	return (0);
}

/* lib/libtpm's transport: SubmitCommand, the response's size its own. */
static int
xfer(void *arg, const uint8_t *cmd, size_t clen, uint8_t *rsp,
    size_t *rlen)
{
	struct tcg	*c = arg;
	size_t		 n;

	if (*rlen > c->max)
		*rlen = c->max;
	if (c->p->SubmitCommand(c->p, (UINT32)clen, (UINT8 *)(uintptr_t)cmd,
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
tpm_unseal(EFI_BOOT_SERVICES *bs, const void *file, UINTN len, UINT8 *out,
    UINTN cap, UINTN *got, UINT32 why[2])
{
	struct tcg		 c;
	struct tpm2_sealed	 s;
	size_t			 n = 0;
	int			 rc = -1;

	explicit_bzero(out, cap);
	*got = 0;
	why[0] = why[1] = 0;
	if (tcg_open(bs, &c) != 0 || tpm2_sealed_decode(&s, file, len) != 0)
		return (-1);
	rng_init(bs);
	tpm2_init(&t, xfer, &c, rng_buf);
	if (tpm2_unseal(&t, &s, out, cap, &n) == 0) {
		*got = n;
		rc = 0;
	} else {
		explicit_bzero(out, cap);
		if (TPM2_RC_POLICY_FAIL(t.rc))
			rc = -2;
		why[0] = t.cc;
		why[1] = t.rc;
	}
	explicit_bzero(&t, sizeof(t));
	return (rc);
}

int
tpm_pcr_read(EFI_BOOT_SERVICES *bs, UINTN pcr, UINT8 *out)
{
	struct tcg		 c;
	uint8_t			 vals[TPM2_PCRS][TPM2_DIGEST_LEN];
	int			 rc = -1;

	if (pcr >= TPM2_PCRS || tcg_open(bs, &c) != 0)
		return (-1);
	rng_init(bs);
	tpm2_init(&t, xfer, &c, rng_buf);
	if (tpm2_pcr_read(&t, 1U << pcr, vals) == 0) {
		memcpy(out, vals[pcr], TPM2_DIGEST_LEN);
		rc = 0;
	}
	explicit_bzero(&t, sizeof(t));
	return (rc);
}
