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
 * The few TPM 2.0 commands that seal a secret to PCR values and give it
 * back (doc/design-byol-tpm.md).  One source, two readers, as
 * lib/libdigest: byolstub sends the commands through
 * EFI_TCG2_PROTOCOL.SubmitCommand, swmtool through /dev/tpmrm0.  So it is
 * freestanding: no allocation, no stdio, memcpy, memset and
 * explicit_bzero alone.
 *
 * Nothing here writes the TPM's NV memory: the storage key is made again
 * each time (CreatePrimary is deterministic) and flushed after, and the
 * sealed object lives outside the TPM, in struct tpm2_sealed.
 *
 * Every PCR is SHA-256's bank.  A PCR set is a mask, bit n PCR n.
 */
#ifndef LIBTPM_TPM2_H
#define LIBTPM_TPM2_H

#include <stddef.h>
#include <stdint.h>

#define TPM2_DIGEST_LEN		32		/* SHA-256 */
#define TPM2_PCRS		24
#define TPM2_BUF_MAX		4096		/* a command, a response */
#define TPM2_SECRET_MAX		128		/* a sealed secret */
#define TPM2_PUB_MAX		256		/* a sealed object's public */
#define TPM2_PRIV_MAX		512		/* and its private */

/*
 * A sealed object's file: a version, the PCR mask its policy is over,
 * its public and private.  The mask is there so a later version can seal
 * to other PCRs and the stub still read this one; a mask changed on the
 * disk only makes the unseal fail, the policy is in the object.
 */
#define TPM2_SEALED_VERSION	1

/*
 * A response code that is TPM_RC_POLICY_FAIL, any session's: a policy
 * not met, as an unseal whose PCRs are not the sealed values gives.
 */
#define TPM2_RC_POLICY_FAIL(rc)	(((rc) & 0x080) != 0 && ((rc) & 0x03f) == 0x01d)
#define TPM2_SEALED_MAX		(1 + 4 + 2 + TPM2_PUB_MAX + 2 + TPM2_PRIV_MAX)

/*
 * The transport: the command's bytes in, the response's out (at most
 * *rlen, set to its length).  0, or -1 when nothing came back.
 */
typedef int	(*tpm2_xfer)(void *arg, const uint8_t *cmd, size_t clen,
		    uint8_t *rsp, size_t *rlen);

struct tpm2 {
	tpm2_xfer	 xfer;
	void		*arg;
	uint32_t	 rc;		/* the last response code; 0 */
	uint8_t		 cmd[TPM2_BUF_MAX];
	uint8_t		 rsp[TPM2_BUF_MAX];
};

/* A sealed object, as TPM2_Create gives it and TPM2_Load takes it. */
struct tpm2_sealed {
	uint32_t	mask;		/* the PCRs its policy is over */
	uint16_t	publen;
	uint16_t	privlen;
	uint8_t		pub[TPM2_PUB_MAX];
	uint8_t		priv[TPM2_PRIV_MAX];
};

void	tpm2_init(struct tpm2 *, tpm2_xfer, void *arg);

/*
 * Seal secret (1 to TPM2_SECRET_MAX bytes) under the storage key, given
 * back only in a policy session whose PCRs in mask hold vals[n] (vals
 * indexed by PCR).  0, or -1 (t->rc says the TPM's code, 0 when it was
 * ours).
 */
int	tpm2_seal(struct tpm2 *, uint32_t mask,
	    const uint8_t vals[TPM2_PCRS][TPM2_DIGEST_LEN],
	    const uint8_t *secret, size_t len, struct tpm2_sealed *);

/*
 * Unseal it, its PCRs as they are now: the secret in out (cap bytes at
 * most), its length in *len.  0, or -1 with out wiped.  Every handle it
 * made is flushed, on every path.
 */
int	tpm2_unseal(struct tpm2 *, const struct tpm2_sealed *, uint8_t *out,
	    size_t cap, size_t *len);

/* The PCRs in mask, now, into vals[n].  0, or -1. */
int	tpm2_pcr_read(struct tpm2 *, uint32_t mask,
	    uint8_t vals[TPM2_PCRS][TPM2_DIGEST_LEN]);

/* pcr extended by digest, in place, as the TPM does. */
void	tpm2_extend(uint8_t pcr[TPM2_DIGEST_LEN],
	    const uint8_t digest[TPM2_DIGEST_LEN]);

/* The policy digest of PolicyPCR over mask holding vals. */
void	tpm2_policy_pcr(uint32_t mask,
	    const uint8_t vals[TPM2_PCRS][TPM2_DIGEST_LEN],
	    uint8_t out[TPM2_DIGEST_LEN]);

/* The sealed object's file, and back; decode refuses what is not one. */
int	tpm2_sealed_encode(const struct tpm2_sealed *, uint8_t *buf,
	    size_t cap, size_t *len);
int	tpm2_sealed_decode(struct tpm2_sealed *, const uint8_t *buf,
	    size_t len);

#endif /* LIBTPM_TPM2_H */
