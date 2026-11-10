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
 * TPM 2.0 commands, marshalled by hand (TPM 2.0 Library, Part 2 the
 * structures, Part 3 the commands).  Every integer is big-endian; a
 * TPM2B is a 16-bit size and that many bytes.
 *
 * The storage key (SRK) is an ECC P-256 restricted decryption key in the
 * owner hierarchy, made by CreatePrimary from a fixed template: the same
 * template on the same TPM gives the same key, so it needs no persistent
 * handle.  It and its parent take the empty password (the TPM_RS_PW
 * session); an owner hierarchy with a password set refuses, and the
 * caller asks for its own password instead.
 *
 * The sealed object is a keyedhash data object: no userWithAuth, so only
 * its policy opens it, and noDA, so a policy that does not match is no
 * dictionary attack and never locks the TPM out.  Its policy is one
 * PolicyPCR.
 *
 * No session is salted or bound: the secret crosses the bus to a discrete
 * TPM in clear (doc/design-byol-tpm.md, "Not closed").
 */
#include "lib/libtpm/tpm2.h"
#include "lib/libdigest/sha256.h"

#include <string.h>

#define ST_NO_SESSIONS		0x8001
#define ST_SESSIONS		0x8002

#define CC_CREATE_PRIMARY	0x00000131
#define CC_CREATE		0x00000153
#define CC_LOAD			0x00000157
#define CC_UNSEAL		0x0000015e
#define CC_FLUSH_CONTEXT	0x00000165
#define CC_START_AUTH_SESSION	0x00000176
#define CC_PCR_READ		0x0000017e
#define CC_POLICY_PCR		0x0000017f

#define RH_OWNER		0x40000001
#define RH_NULL			0x40000007
#define RS_PW			0x40000009

#define ALG_AES			0x0006
#define ALG_KEYEDHASH		0x0008
#define ALG_SHA256		0x000b
#define ALG_NULL		0x0010
#define ALG_ECC			0x0023
#define ALG_CFB			0x0043
#define ECC_NIST_P256		0x0003
#define SE_POLICY		0x01

/* TPMA_OBJECT */
#define OA_FIXED_TPM		(1U << 1)
#define OA_FIXED_PARENT		(1U << 4)
#define OA_SENSITIVE_ORIGIN	(1U << 5)
#define OA_USER_WITH_AUTH	(1U << 6)
#define OA_NO_DA		(1U << 10)
#define OA_RESTRICTED		(1U << 16)
#define OA_DECRYPT		(1U << 17)

#define SRK_ATTRS	(OA_FIXED_TPM | OA_FIXED_PARENT | OA_SENSITIVE_ORIGIN | \
			    OA_USER_WITH_AUTH | OA_NO_DA | OA_RESTRICTED | \
			    OA_DECRYPT)
#define SEAL_ATTRS	(OA_FIXED_TPM | OA_FIXED_PARENT | OA_NO_DA)

#define HDR_LEN		10		/* tag, size, code */
#define PCR_SELECT	3		/* bytes of a selection: 24 PCRs */

/* A buffer written front to back; err once anything did not fit. */
struct wbuf {
	uint8_t	*p;
	size_t	 len, cap;
	int	 err;
};

/* A buffer read front to back; err once anything was not there. */
struct rbuf {
	const uint8_t	*p;
	size_t		 len, off;
	int		 err;
};

static void
put(struct wbuf *w, const void *b, size_t n)
{
	if (w->err || n > w->cap - w->len) {
		w->err = 1;
		return;
	}
	if (n > 0)
		memcpy(w->p + w->len, b, n);
	w->len += n;
}

static void
put8(struct wbuf *w, uint8_t v)
{
	put(w, &v, 1);
}

static void
put16(struct wbuf *w, uint16_t v)
{
	uint8_t	b[2] = { (uint8_t)(v >> 8), (uint8_t)v };

	put(w, b, sizeof(b));
}

static void
put32(struct wbuf *w, uint32_t v)
{
	uint8_t	b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
		    (uint8_t)(v >> 8), (uint8_t)v };

	put(w, b, sizeof(b));
}

/* A TPM2B: its size, then its bytes. */
static void
put2b(struct wbuf *w, const void *b, size_t n)
{
	if (n > 0xffff) {
		w->err = 1;
		return;
	}
	put16(w, (uint16_t)n);
	put(w, b, n);
}

/* Write v at off, a size put down before its contents were known. */
static void
patch16(struct wbuf *w, size_t off, uint16_t v)
{
	if (w->err || off + 2 > w->len)
		return;
	w->p[off] = (uint8_t)(v >> 8);
	w->p[off + 1] = (uint8_t)v;
}

static void
patch32(struct wbuf *w, size_t off, uint32_t v)
{
	if (w->err || off + 4 > w->len)
		return;
	w->p[off] = (uint8_t)(v >> 24);
	w->p[off + 1] = (uint8_t)(v >> 16);
	w->p[off + 2] = (uint8_t)(v >> 8);
	w->p[off + 3] = (uint8_t)v;
}

static const uint8_t *
get(struct rbuf *r, size_t n)
{
	const uint8_t	*b;

	if (r->err || n > r->len - r->off) {
		r->err = 1;
		return (NULL);
	}
	b = r->p + r->off;
	r->off += n;
	return (b);
}

static uint8_t
get8(struct rbuf *r)
{
	const uint8_t	*b = get(r, 1);

	return (b == NULL ? 0 : b[0]);
}

static uint16_t
get16(struct rbuf *r)
{
	const uint8_t	*b = get(r, 2);

	return (b == NULL ? 0 : (uint16_t)(b[0] << 8 | b[1]));
}

static uint32_t
get32(struct rbuf *r)
{
	const uint8_t	*b = get(r, 4);

	return (b == NULL ? 0 : (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
	    (uint32_t)b[2] << 8 | b[3]);
}

/* A TPM2B: its bytes at *b, its size returned; 0 and err when short. */
static uint16_t
get2b(struct rbuf *r, const uint8_t **b)
{
	uint16_t	n = get16(r);

	*b = get(r, n);
	return (*b == NULL ? 0 : n);
}

/* The TPML_PCR_SELECTION of mask: one selection, SHA-256's bank. */
static void
put_pcrs(struct wbuf *w, uint32_t mask)
{
	put32(w, 1);
	put16(w, ALG_SHA256);
	put8(w, PCR_SELECT);
	put8(w, (uint8_t)mask);
	put8(w, (uint8_t)(mask >> 8));
	put8(w, (uint8_t)(mask >> 16));
}

/* A command's header, its size patched by run(). */
static void
cmd_begin(struct tpm2 *t, struct wbuf *w, uint16_t tag, uint32_t cc)
{
	w->p = t->cmd;
	w->len = 0;
	w->cap = sizeof(t->cmd);
	w->err = 0;
	put16(w, tag);
	put32(w, 0);
	put32(w, cc);
}

/*
 * The authorization area of one session with no nonce and no HMAC: the
 * empty password (RS_PW), or a policy session whose policy needs neither.
 */
static void
put_auth(struct wbuf *w, uint32_t session)
{
	put32(w, 4 + 2 + 1 + 2);
	put32(w, session);
	put16(w, 0);		/* nonce */
	put8(w, 0);		/* attributes: the session ends */
	put16(w, 0);		/* hmac, or the password */
}

/*
 * Send the command, take the response: 0 with r over its parameters (the
 * handles a caller reads first, then for ST_SESSIONS the parameter size
 * skipped), or -1 with t->rc the TPM's code (0 when the TPM gave none).
 */
static int
run(struct tpm2 *t, struct wbuf *w, struct rbuf *r, int handles)
{
	size_t		rlen = sizeof(t->rsp);
	uint16_t	tag;
	uint32_t	size;
	int		i;

	t->rc = 0;
	patch32(w, 2, (uint32_t)w->len);
	if (w->err)
		return (-1);
	if (t->xfer(t->arg, t->cmd, w->len, t->rsp, &rlen) != 0 ||
	    rlen > sizeof(t->rsp))
		return (-1);
	r->p = t->rsp;
	r->len = rlen;
	r->off = 0;
	r->err = 0;
	tag = get16(r);
	size = get32(r);
	t->rc = get32(r);
	if (r->err || size != rlen || (tag != ST_NO_SESSIONS &&
	    tag != ST_SESSIONS)) {
		t->rc = 0;
		return (-1);
	}
	if (t->rc != 0)
		return (-1);
	for (i = 0; i < handles; i++)
		(void)get32(r);
	if (tag == ST_SESSIONS) {
		size = get32(r);
		if (r->err || size > r->len - r->off)
			return (-1);
		r->len = r->off + size;		/* the auth area after */
	}
	return (r->err ? -1 : 0);
}

/* The handle the response's first handle is, after run(..., 0). */
static uint32_t
rsp_handle(struct tpm2 *t)
{
	return ((uint32_t)t->rsp[10] << 24 | (uint32_t)t->rsp[11] << 16 |
	    (uint32_t)t->rsp[12] << 8 | t->rsp[13]);
}

/* Wipe both buffers: a command or response may hold the secret. */
static void
wipe(struct tpm2 *t)
{
	explicit_bzero(t->cmd, sizeof(t->cmd));
	explicit_bzero(t->rsp, sizeof(t->rsp));
}

void
tpm2_init(struct tpm2 *t, tpm2_xfer xfer, void *arg)
{
	memset(t, 0, sizeof(*t));
	t->xfer = xfer;
	t->arg = arg;
}

static void
flush(struct tpm2 *t, uint32_t h)
{
	struct wbuf	w;
	struct rbuf	r;
	uint32_t	rc = t->rc;

	cmd_begin(t, &w, ST_NO_SESSIONS, CC_FLUSH_CONTEXT);
	put32(&w, h);
	(void)run(t, &w, &r, 0);
	t->rc = rc;			/* the caller's failure, not this */
}

/* The storage key, from its template.  0 with *h, or -1. */
static int
srk(struct tpm2 *t, uint32_t *h)
{
	struct wbuf	w;
	struct rbuf	r;
	size_t		at;

	cmd_begin(t, &w, ST_SESSIONS, CC_CREATE_PRIMARY);
	put32(&w, RH_OWNER);
	put_auth(&w, RS_PW);
	put16(&w, 4);			/* TPM2B_SENSITIVE_CREATE: */
	put16(&w, 0);			/*  userAuth */
	put16(&w, 0);			/*  data */
	at = w.len;
	put16(&w, 0);			/* TPM2B_PUBLIC, sized below */
	put16(&w, ALG_ECC);
	put16(&w, ALG_SHA256);
	put32(&w, SRK_ATTRS);
	put16(&w, 0);			/* authPolicy */
	put16(&w, ALG_AES);		/* symmetric: AES-128-CFB */
	put16(&w, 128);
	put16(&w, ALG_CFB);
	put16(&w, ALG_NULL);		/* scheme */
	put16(&w, ECC_NIST_P256);
	put16(&w, ALG_NULL);		/* kdf */
	put16(&w, 0);			/* unique: x */
	put16(&w, 0);			/*  y */
	patch16(&w, at, (uint16_t)(w.len - at - 2));
	put16(&w, 0);			/* outsideInfo */
	put32(&w, 0);			/* creationPCR: none */
	if (run(t, &w, &r, 1) != 0)
		return (-1);
	*h = rsp_handle(t);
	return (0);
}

void
tpm2_extend(uint8_t pcr[TPM2_DIGEST_LEN],
    const uint8_t digest[TPM2_DIGEST_LEN])
{
	struct sha256_ctx	c;

	sha256_init(&c);
	sha256_update(&c, pcr, TPM2_DIGEST_LEN);
	sha256_update(&c, digest, TPM2_DIGEST_LEN);
	sha256_final(&c, pcr);
}

/*
 * PolicyPCR's digest (Part 3, 23.7): H(old || TPM_CC_PolicyPCR || pcrs
 * || H(the PCRs' values, the lowest first)), from a zero policy.
 */
void
tpm2_policy_pcr(uint32_t mask, const uint8_t vals[TPM2_PCRS][TPM2_DIGEST_LEN],
    uint8_t out[TPM2_DIGEST_LEN])
{
	struct sha256_ctx	c;
	struct wbuf		w;
	uint8_t			sel[4 + 2 + 1 + PCR_SELECT];
	uint8_t			cc[4], pd[TPM2_DIGEST_LEN];
	int			i;

	sha256_init(&c);
	for (i = 0; i < TPM2_PCRS; i++)
		if (mask & (1U << i))
			sha256_update(&c, vals[i], TPM2_DIGEST_LEN);
	sha256_final(&c, pd);

	w.p = sel;
	w.len = 0;
	w.cap = sizeof(sel);
	w.err = 0;
	put_pcrs(&w, mask);
	w.p = cc;
	w.len = 0;
	w.cap = sizeof(cc);
	put32(&w, CC_POLICY_PCR);

	memset(out, 0, TPM2_DIGEST_LEN);
	sha256_init(&c);
	sha256_update(&c, out, TPM2_DIGEST_LEN);
	sha256_update(&c, cc, sizeof(cc));
	sha256_update(&c, sel, sizeof(sel));
	sha256_update(&c, pd, sizeof(pd));
	sha256_final(&c, out);
}

int
tpm2_seal(struct tpm2 *t, uint32_t mask,
    const uint8_t vals[TPM2_PCRS][TPM2_DIGEST_LEN], const uint8_t *secret,
    size_t len, struct tpm2_sealed *s)
{
	struct wbuf	 w;
	struct rbuf	 r;
	uint8_t		 policy[TPM2_DIGEST_LEN];
	const uint8_t	*priv, *pub;
	uint32_t	 parent;
	size_t		 at;
	uint16_t	 privlen, publen;
	int		 rv = -1;

	memset(s, 0, sizeof(*s));
	t->rc = 0;
	if (len == 0 || len > TPM2_SECRET_MAX || mask == 0 ||
	    mask >= 1U << TPM2_PCRS)
		return (-1);
	tpm2_policy_pcr(mask, vals, policy);
	if (srk(t, &parent) != 0)
		return (-1);

	cmd_begin(t, &w, ST_SESSIONS, CC_CREATE);
	put32(&w, parent);
	put_auth(&w, RS_PW);
	put16(&w, (uint16_t)(2 + 2 + len));	/* TPM2B_SENSITIVE_CREATE: */
	put16(&w, 0);				/*  userAuth */
	put2b(&w, secret, len);			/*  data */
	at = w.len;
	put16(&w, 0);			/* TPM2B_PUBLIC, sized below */
	put16(&w, ALG_KEYEDHASH);
	put16(&w, ALG_SHA256);
	put32(&w, SEAL_ATTRS);
	put2b(&w, policy, sizeof(policy));
	put16(&w, ALG_NULL);		/* scheme */
	put16(&w, 0);			/* unique */
	patch16(&w, at, (uint16_t)(w.len - at - 2));
	put16(&w, 0);			/* outsideInfo */
	put32(&w, 0);			/* creationPCR: none */
	if (run(t, &w, &r, 0) == 0) {
		privlen = get2b(&r, &priv);
		publen = get2b(&r, &pub);
		if (!r.err && privlen > 0 && privlen <= sizeof(s->priv) &&
		    publen > 0 && publen <= sizeof(s->pub)) {
			s->mask = mask;
			s->privlen = privlen;
			s->publen = publen;
			memcpy(s->priv, priv, privlen);
			memcpy(s->pub, pub, publen);
			rv = 0;
		}
	}
	wipe(t);
	flush(t, parent);
	return (rv);
}

/* The sealed object loaded under parent.  0 with *h, or -1. */
static int
load(struct tpm2 *t, uint32_t parent, const struct tpm2_sealed *s,
    uint32_t *h)
{
	struct wbuf	w;
	struct rbuf	r;

	cmd_begin(t, &w, ST_SESSIONS, CC_LOAD);
	put32(&w, parent);
	put_auth(&w, RS_PW);
	put2b(&w, s->priv, s->privlen);
	put2b(&w, s->pub, s->publen);
	if (run(t, &w, &r, 1) != 0)
		return (-1);
	*h = rsp_handle(t);
	return (0);
}

/* A policy session, unsalted and unbound, PolicyPCR run in it. */
static int
policy_session(struct tpm2 *t, uint32_t mask, uint32_t *h)
{
	static const uint8_t	nonce[16];	/* any: nothing is HMACed */
	struct wbuf		w;
	struct rbuf		r;

	cmd_begin(t, &w, ST_NO_SESSIONS, CC_START_AUTH_SESSION);
	put32(&w, RH_NULL);		/* tpmKey: no salt */
	put32(&w, RH_NULL);		/* bind: none */
	put2b(&w, nonce, sizeof(nonce));
	put16(&w, 0);			/* encryptedSalt */
	put8(&w, SE_POLICY);
	put16(&w, ALG_NULL);		/* symmetric: none */
	put16(&w, ALG_SHA256);
	if (run(t, &w, &r, 1) != 0)
		return (-1);
	*h = rsp_handle(t);

	cmd_begin(t, &w, ST_NO_SESSIONS, CC_POLICY_PCR);
	put32(&w, *h);
	put16(&w, 0);			/* pcrDigest: the TPM's own */
	put_pcrs(&w, mask);
	if (run(t, &w, &r, 0) != 0) {
		flush(t, *h);
		return (-1);
	}
	return (0);
}

int
tpm2_unseal(struct tpm2 *t, const struct tpm2_sealed *s, uint8_t *out,
    size_t cap, size_t *len)
{
	struct wbuf	 w;
	struct rbuf	 r;
	const uint8_t	*d;
	uint32_t	 parent, item, sess;
	uint16_t	 n;
	int		 rv = -1;

	explicit_bzero(out, cap);
	*len = 0;
	t->rc = 0;
	if (s->publen == 0 || s->publen > sizeof(s->pub) ||
	    s->privlen == 0 || s->privlen > sizeof(s->priv))
		return (-1);
	if (srk(t, &parent) != 0)
		return (-1);
	if (load(t, parent, s, &item) != 0) {
		flush(t, parent);
		return (-1);
	}
	flush(t, parent);
	if (policy_session(t, s->mask, &sess) != 0) {
		flush(t, item);
		return (-1);
	}

	/* The session ends with the command: attributes 0, put_auth. */
	cmd_begin(t, &w, ST_SESSIONS, CC_UNSEAL);
	put32(&w, item);
	put_auth(&w, sess);
	if (run(t, &w, &r, 0) == 0) {
		n = get2b(&r, &d);
		if (!r.err && n > 0 && n <= cap) {
			memcpy(out, d, n);
			*len = n;
			rv = 0;
		}
	} else
		flush(t, sess);		/* a failed command keeps it */
	wipe(t);
	flush(t, item);
	return (rv);
}

int
tpm2_pcr_read(struct tpm2 *t, uint32_t mask,
    uint8_t vals[TPM2_PCRS][TPM2_DIGEST_LEN])
{
	struct wbuf	 w;
	struct rbuf	 r;
	const uint8_t	*d, *sel;
	uint32_t	 left = mask, got, n, i;
	uint16_t	 dl;
	int		 pcr;

	t->rc = 0;
	if (mask == 0 || mask >= 1U << TPM2_PCRS)
		return (-1);
	/*
	 * The TPM gives at most 8 values a response, and says which in its
	 * own selection: ask again for those it left out.
	 */
	while (left != 0) {
		cmd_begin(t, &w, ST_NO_SESSIONS, CC_PCR_READ);
		put_pcrs(&w, left);
		if (run(t, &w, &r, 0) != 0)
			return (-1);
		(void)get32(&r);			/* update counter */
		if (get32(&r) != 1 || get16(&r) != ALG_SHA256 ||
		    get8(&r) != PCR_SELECT || (sel = get(&r, PCR_SELECT)) ==
		    NULL)
			return (-1);
		got = (uint32_t)sel[0] | (uint32_t)sel[1] << 8 |
		    (uint32_t)sel[2] << 16;
		if (got == 0 || (got & ~left) != 0)
			return (-1);
		n = get32(&r);
		for (pcr = 0, i = 0; pcr < TPM2_PCRS; pcr++) {
			if (!(got & (1U << pcr)))
				continue;
			dl = get2b(&r, &d);
			if (r.err || dl != TPM2_DIGEST_LEN || i++ >= n)
				return (-1);
			memcpy(vals[pcr], d, TPM2_DIGEST_LEN);
		}
		if (r.err || i != n)
			return (-1);
		left &= ~got;
	}
	return (0);
}

int
tpm2_sealed_encode(const struct tpm2_sealed *s, uint8_t *buf, size_t cap,
    size_t *len)
{
	struct wbuf	w = { buf, 0, cap, 0 };

	*len = 0;
	if (s->publen == 0 || s->publen > sizeof(s->pub) ||
	    s->privlen == 0 || s->privlen > sizeof(s->priv))
		return (-1);
	put8(&w, TPM2_SEALED_VERSION);
	put32(&w, s->mask);
	put2b(&w, s->pub, s->publen);
	put2b(&w, s->priv, s->privlen);
	if (w.err)
		return (-1);
	*len = w.len;
	return (0);
}

int
tpm2_sealed_decode(struct tpm2_sealed *s, const uint8_t *buf, size_t len)
{
	struct rbuf	 r = { buf, len, 0, 0 };
	const uint8_t	*pub, *priv;

	memset(s, 0, sizeof(*s));
	if (get8(&r) != TPM2_SEALED_VERSION)
		return (-1);
	s->mask = get32(&r);
	s->publen = get2b(&r, &pub);
	s->privlen = get2b(&r, &priv);
	if (r.err || r.off != len || s->mask == 0 ||
	    s->mask >= 1U << TPM2_PCRS || s->publen == 0 ||
	    s->publen > sizeof(s->pub) || s->privlen == 0 ||
	    s->privlen > sizeof(s->priv)) {
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	memcpy(s->pub, pub, s->publen);
	memcpy(s->priv, priv, s->privlen);
	return (0);
}
