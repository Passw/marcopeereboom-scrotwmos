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
 * The secret crosses the bus encrypted (Part 1, 19 and 21).  Each of seal
 * and unseal starts a session salted to the SRK: an ephemeral P-256 key
 * from the caller's rng, ECDH with the SRK's public point, KDFe to the
 * salt, KDFa to the session key.  Create's inSensitive is encrypted in it
 * (decrypt), Unseal's outData (encrypt), by XOR with a KDFa mask: no AES.
 * Every command in such a session carries its HMAC and every response's
 * HMAC is checked, so a response put on the bus by another is refused.
 * The SRK's name is pinned in the sealed file: an SRK put on the bus in
 * its place, whose private half the attacker holds, is refused.  The
 * first seal trusts the SRK it is given.
 */
#include "lib/libtpm/tpm2.h"
#include "lib/libtpm/VENDOR/uECC.h"
#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"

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
#define ALG_XOR			0x000a
#define ALG_KEYEDHASH		0x0008
#define ALG_SHA256		0x000b
#define ALG_NULL		0x0010
#define ALG_ECC			0x0023
#define ALG_CFB			0x0043
#define ECC_NIST_P256		0x0003
#define SE_HMAC			0x00
#define SE_POLICY		0x01

/* TPMA_SESSION */
#define SA_DECRYPT		0x20	/* the command's first parameter */
#define SA_ENCRYPT		0x40	/* the response's first parameter */

#define P256_LEN		TPM2_ECC_LEN
#define NONCE_LEN		TPM2_DIGEST_LEN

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

/* The SRK, loaded: its handle, its public point, its name. */
struct srk {
	uint32_t	h;
	uint8_t		x[P256_LEN], y[P256_LEN];
	uint8_t		name[TPM2_NAME_LEN];
};

/*
 * A salted session: its handle, its key, the nonces of its last exchange
 * (the caller's, the TPM's).
 */
struct sess {
	uint32_t	h;
	uint8_t		key[TPM2_DIGEST_LEN];
	uint8_t		caller[NONCE_LEN];
	uint8_t		tpm[NONCE_LEN];
	uint16_t	tpmlen;
};

struct hmac {
	struct sha256_ctx	in, out;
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

/* a and b the same, in time that does not depend on where they differ. */
static int
ct_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t	d = 0;
	size_t	i;

	for (i = 0; i < n; i++)
		d |= a[i] ^ b[i];
	return (d == 0);
}

static void
be32(uint8_t b[4], uint32_t v)
{
	b[0] = (uint8_t)(v >> 24);
	b[1] = (uint8_t)(v >> 16);
	b[2] = (uint8_t)(v >> 8);
	b[3] = (uint8_t)v;
}

static void
hmac_init(struct hmac *h, const uint8_t *key, size_t klen)
{
	uint8_t	k[64], pad[64];
	size_t	i;

	memset(k, 0, sizeof(k));
	if (klen > sizeof(k))
		sha256(key, klen, k);
	else if (klen > 0)
		memcpy(k, key, klen);
	for (i = 0; i < sizeof(pad); i++)
		pad[i] = k[i] ^ 0x36;
	sha256_init(&h->in);
	sha256_update(&h->in, pad, sizeof(pad));
	for (i = 0; i < sizeof(pad); i++)
		pad[i] = k[i] ^ 0x5c;
	sha256_init(&h->out);
	sha256_update(&h->out, pad, sizeof(pad));
	explicit_bzero(k, sizeof(k));
	explicit_bzero(pad, sizeof(pad));
}

static void
hmac_update(struct hmac *h, const void *d, size_t n)
{
	if (n > 0)
		sha256_update(&h->in, d, n);
}

static void
hmac_final(struct hmac *h, uint8_t out[TPM2_DIGEST_LEN])
{
	uint8_t	d[TPM2_DIGEST_LEN];

	sha256_final(&h->in, d);
	sha256_update(&h->out, d, sizeof(d));
	sha256_final(&h->out, out);
	explicit_bzero(d, sizeof(d));
	explicit_bzero(h, sizeof(*h));
}

void
tpm2_kdfa(const uint8_t *key, size_t klen, const char *label,
    const uint8_t *u, size_t ulen, const uint8_t *v, size_t vlen, uint8_t *out,
    size_t n)
{
	struct hmac	h;
	uint8_t		ctr[4], bits[4], d[TPM2_DIGEST_LEN];
	uint32_t	i;
	size_t		take;

	be32(bits, (uint32_t)(n * 8));
	for (i = 1; n > 0; i++) {
		be32(ctr, i);
		hmac_init(&h, key, klen);
		hmac_update(&h, ctr, sizeof(ctr));
		hmac_update(&h, label, strlen(label) + 1);
		hmac_update(&h, u, ulen);
		hmac_update(&h, v, vlen);
		hmac_update(&h, bits, sizeof(bits));
		hmac_final(&h, d);
		take = n < sizeof(d) ? n : sizeof(d);
		memcpy(out, d, take);
		out += take;
		n -= take;
	}
	explicit_bzero(d, sizeof(d));
}

void
tpm2_kdfe(const uint8_t z[TPM2_ECC_LEN], const char *label,
    const uint8_t u[TPM2_ECC_LEN], const uint8_t v[TPM2_ECC_LEN],
    uint8_t out[TPM2_DIGEST_LEN])
{
	struct sha256_ctx	c;
	uint8_t			ctr[4];

	be32(ctr, 1);
	sha256_init(&c);
	sha256_update(&c, ctr, sizeof(ctr));
	sha256_update(&c, z, P256_LEN);
	sha256_update(&c, label, strlen(label) + 1);
	sha256_update(&c, u, P256_LEN);
	sha256_update(&c, v, P256_LEN);
	sha256_final(&c, out);
	explicit_bzero(&c, sizeof(c));
}

/* An object's name: SHA-256's algorithm, then the digest of its public. */
static void
obj_name(const uint8_t *pub, size_t len, uint8_t name[TPM2_NAME_LEN])
{
	name[0] = (uint8_t)(ALG_SHA256 >> 8);
	name[1] = (uint8_t)ALG_SHA256;
	sha256(pub, len, name + 2);
}

/*
 * A parameter's bytes, n of them, XORed in place with the session's mask:
 * KDFa(key, "XOR", newer, older), newer the nonce of the side that sends.
 */
static int
sess_xor(const struct sess *s, const uint8_t *newer, size_t nlen,
    const uint8_t *older, size_t olen, uint8_t *b, size_t n)
{
	uint8_t	mask[TPM2_SECRET_MAX + 4];
	size_t	i;

	if (n > sizeof(mask))
		return (-1);
	tpm2_kdfa(s->key, sizeof(s->key), "XOR", newer, nlen, older, olen, mask,
	    n);
	for (i = 0; i < n; i++)
		b[i] ^= mask[i];
	explicit_bzero(mask, sizeof(mask));
	return (0);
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
	t->cc = (uint32_t)t->cmd[6] << 24 | (uint32_t)t->cmd[7] << 16 |
	    (uint32_t)t->cmd[8] << 8 | t->cmd[9];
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
tpm2_init(struct tpm2 *t, tpm2_xfer xfer, void *arg, tpm2_rng rng)
{
	memset(t, 0, sizeof(*t));
	t->xfer = xfer;
	t->arg = arg;
	t->rng = rng;
}

static void
flush(struct tpm2 *t, uint32_t h)
{
	struct wbuf	w;
	struct rbuf	r;
	uint32_t	rc = t->rc, cc = t->cc;

	cmd_begin(t, &w, ST_NO_SESSIONS, CC_FLUSH_CONTEXT);
	put32(&w, h);
	(void)run(t, &w, &r, 0);
	t->rc = rc;			/* the caller's failure, not this */
	t->cc = cc;
}

/*
 * The storage key, from its template: its handle, its point and its name
 * into k, the name computed here from the public it gave.  0, or -1.
 */
static int
srk(struct tpm2 *t, struct srk *k)
{
	struct wbuf	 w;
	struct rbuf	 r, a;
	const uint8_t	*pub, *x, *y;
	size_t		 at;
	uint16_t	 publen;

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
	k->h = rsp_handle(t);

	/* Its TPMT_PUBLIC: the point at its end, after the template's. */
	publen = get2b(&r, &pub);
	a.p = pub;
	a.len = publen;
	a.off = 0;
	a.err = r.err;
	if (get16(&a) != ALG_ECC || get16(&a) != ALG_SHA256)
		a.err = 1;
	(void)get32(&a);			/* attributes */
	(void)get2b(&a, &x);			/* authPolicy */
	(void)get(&a, 2 + 2 + 2 + 2);		/* symmetric, scheme */
	if (get16(&a) != ECC_NIST_P256 || get16(&a) != ALG_NULL ||
	    get2b(&a, &x) != P256_LEN || get2b(&a, &y) != P256_LEN ||
	    a.err || a.off != a.len) {
		flush(t, k->h);
		return (-1);
	}
	memcpy(k->x, x, P256_LEN);
	memcpy(k->y, y, P256_LEN);
	obj_name(pub, publen, k->name);
	return (0);
}

/* micro-ecc's rng, the caller's: one seal or unseal at a time. */
static tpm2_rng	ecc_rng_fn;

static int
ecc_rng(uint8_t *b, unsigned n)
{
	return (ecc_rng_fn != NULL && ecc_rng_fn(b, n) == 0);
}

/*
 * A session of type salted to the SRK k (Part 1, 11.4.10.3): an ephemeral
 * key, the salt KDFe(ECDH, "SECRET", its x, k's x), the key KDFa(salt,
 * "ATH", nonceTPM, nonceCaller).  Unbound; parameter encryption by XOR,
 * SHA-256.  0 with s, or -1.
 */
static int
sess_start(struct tpm2 *t, const struct srk *k, uint8_t type,
    struct sess *s)
{
	struct wbuf	 w;
	struct rbuf	 r;
	const uint8_t	*n;
	uint8_t		 d[P256_LEN], q[2 * P256_LEN], kq[2 * P256_LEN];
	uint8_t		 z[P256_LEN], salt[TPM2_DIGEST_LEN];
	int		 rv = -1;

	memset(s, 0, sizeof(*s));
	memcpy(kq, k->x, P256_LEN);
	memcpy(kq + P256_LEN, k->y, P256_LEN);
	ecc_rng_fn = t->rng;
	uECC_set_rng(ecc_rng);
	if (t->rng == NULL || t->rng(s->caller, sizeof(s->caller)) != 0 ||
	    !uECC_valid_public_key(kq, uECC_secp256r1()) ||
	    uECC_make_key(q, d, uECC_secp256r1()) != 1 ||
	    uECC_shared_secret(kq, d, z, uECC_secp256r1()) != 1)
		goto out;
	tpm2_kdfe(z, "SECRET", q, k->x, salt);

	cmd_begin(t, &w, ST_NO_SESSIONS, CC_START_AUTH_SESSION);
	put32(&w, k->h);		/* tpmKey: the salt's */
	put32(&w, RH_NULL);		/* bind: none */
	put2b(&w, s->caller, sizeof(s->caller));
	put16(&w, 2 + P256_LEN + 2 + P256_LEN);	/* encryptedSalt: */
	put2b(&w, q, P256_LEN);			/*  the ephemeral point */
	put2b(&w, q + P256_LEN, P256_LEN);
	put8(&w, type);
	put16(&w, ALG_XOR);		/* symmetric: XOR, SHA-256 */
	put16(&w, ALG_SHA256);
	put16(&w, ALG_SHA256);		/* authHash */
	if (run(t, &w, &r, 1) != 0)
		goto out;
	s->h = rsp_handle(t);
	s->tpmlen = get2b(&r, &n);
	if (r.err || s->tpmlen == 0 || s->tpmlen > sizeof(s->tpm)) {
		flush(t, s->h);
		goto out;
	}
	memcpy(s->tpm, n, s->tpmlen);
	tpm2_kdfa(salt, sizeof(salt), "ATH", s->tpm, s->tpmlen, s->caller,
	    sizeof(s->caller), s->key, sizeof(s->key));
	rv = 0;
out:
	explicit_bzero(d, sizeof(d));
	explicit_bzero(z, sizeof(z));
	explicit_bzero(salt, sizeof(salt));
	keys_stack_wipe();		/* micro-ecc's frames: d, the point */
	if (rv != 0)
		explicit_bzero(s, sizeof(*s));
	return (rv);
}

/*
 * The session's part of a command's authorization: a new nonceCaller,
 * attrs, and HMAC(key, cpHash || nonceCaller || nonceTPM || attrs), cpHash
 * H(cc || the handle's name || the parameters, as sent).  The session
 * ends with the command.  0, or -1.
 */
static int
put_sess(struct tpm2 *t, struct wbuf *w, struct sess *s, uint8_t attrs,
    uint32_t cc, const uint8_t name[TPM2_NAME_LEN], const uint8_t *prm,
    size_t plen)
{
	struct sha256_ctx	c;
	struct hmac		h;
	uint8_t			cb[4], cp[TPM2_DIGEST_LEN], mac[TPM2_DIGEST_LEN];

	be32(cb, cc);
	sha256_init(&c);
	sha256_update(&c, cb, sizeof(cb));
	sha256_update(&c, name, TPM2_NAME_LEN);
	if (plen > 0)
		sha256_update(&c, prm, plen);
	sha256_final(&c, cp);
	hmac_init(&h, s->key, sizeof(s->key));
	hmac_update(&h, cp, sizeof(cp));
	hmac_update(&h, s->caller, sizeof(s->caller));
	hmac_update(&h, s->tpm, s->tpmlen);
	hmac_update(&h, &attrs, 1);
	hmac_final(&h, mac);
	put32(w, s->h);
	put2b(w, s->caller, sizeof(s->caller));
	put8(w, attrs);
	put2b(w, mac, sizeof(mac));
	return (w->err ? -1 : 0);
}

/*
 * After run(): the response's authorization, skip password sessions
 * first, then s's, checked: HMAC(key, rpHash || nonceTPM || nonceCaller ||
 * attrs), rpHash H(0 || cc || the parameters, as they came).  s->tpm the
 * response's nonceTPM.  0, or -1 (t->rc 0: not the TPM's).
 */
static int
rsp_sess(struct tpm2 *t, const struct rbuf *r, int skip, struct sess *s,
    uint32_t cc)
{
	struct sha256_ctx	 c;
	struct hmac		 h;
	struct rbuf		 a;
	const uint8_t		*n, *mac, *at;
	uint8_t			 cb[4], rp[TPM2_DIGEST_LEN], want[TPM2_DIGEST_LEN];
	uint8_t			 attrs;
	uint16_t		 nlen, mlen;
	size_t			 start = r->off;
	int			 i, rv;

	/* The parameters: from r's place to r's end; the auth area after. */
	a.p = t->rsp;
	a.len = (size_t)t->rsp[2] << 24 | (size_t)t->rsp[3] << 16 |
	    (size_t)t->rsp[4] << 8 | t->rsp[5];
	a.off = r->len;
	a.err = r->err || a.len > sizeof(t->rsp);
	for (i = 0; i < skip; i++) {
		(void)get2b(&a, &n);
		(void)get8(&a);
		(void)get2b(&a, &mac);
	}
	nlen = get2b(&a, &n);
	at = get(&a, 1);
	mlen = get2b(&a, &mac);
	if (a.err || a.off != a.len || nlen == 0 || nlen > sizeof(s->tpm) ||
	    mlen != TPM2_DIGEST_LEN) {
		t->rc = 0;
		return (-1);
	}
	attrs = *at;
	be32(cb, 0);
	sha256_init(&c);
	sha256_update(&c, cb, sizeof(cb));
	be32(cb, cc);
	sha256_update(&c, cb, sizeof(cb));
	sha256_update(&c, t->rsp + start, r->len - start);
	sha256_final(&c, rp);
	hmac_init(&h, s->key, sizeof(s->key));
	hmac_update(&h, rp, sizeof(rp));
	hmac_update(&h, n, nlen);
	hmac_update(&h, s->caller, sizeof(s->caller));
	hmac_update(&h, &attrs, 1);
	hmac_final(&h, want);
	rv = ct_eq(want, mac, sizeof(want)) ? 0 : -1;
	memcpy(s->tpm, n, nlen);
	s->tpmlen = nlen;
	if (rv != 0)
		t->rc = 0;
	return (rv);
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
	struct wbuf	 w, p;
	struct rbuf	 r;
	struct srk	 k;
	struct sess	 es;
	uint8_t		 policy[TPM2_DIGEST_LEN], prm[TPM2_BUF_MAX / 2];
	const uint8_t	*priv, *pub;
	size_t		 at;
	uint16_t	 privlen, publen;
	int		 rv = -1;

	memset(s, 0, sizeof(*s));
	t->rc = 0;
	if (len == 0 || len > TPM2_SECRET_MAX || mask == 0 ||
	    mask >= 1U << TPM2_PCRS)
		return (-1);
	tpm2_policy_pcr(mask, vals, policy);
	if (srk(t, &k) != 0)
		return (-1);
	if (sess_start(t, &k, SE_HMAC, &es) != 0) {
		flush(t, k.h);
		return (-1);
	}

	/*
	 * The parameters first: inSensitive's contents, the secret, are
	 * encrypted in the session (decrypt), then they are hashed for its
	 * HMAC, as sent.
	 */
	p.p = prm;
	p.len = 0;
	p.cap = sizeof(prm);
	p.err = 0;
	put16(&p, (uint16_t)(2 + 2 + len));	/* TPM2B_SENSITIVE_CREATE: */
	put16(&p, 0);				/*  userAuth */
	put2b(&p, secret, len);			/*  data */
	at = p.len;
	put16(&p, 0);			/* TPM2B_PUBLIC, sized below */
	put16(&p, ALG_KEYEDHASH);
	put16(&p, ALG_SHA256);
	put32(&p, SEAL_ATTRS);
	put2b(&p, policy, sizeof(policy));
	put16(&p, ALG_NULL);		/* scheme */
	put16(&p, 0);			/* unique */
	patch16(&p, at, (uint16_t)(p.len - at - 2));
	put16(&p, 0);			/* outsideInfo */
	put32(&p, 0);			/* creationPCR: none */
	if (p.err || t->rng(es.caller, sizeof(es.caller)) != 0 ||
	    sess_xor(&es, es.caller, sizeof(es.caller), es.tpm, es.tpmlen,
	    prm + 2, 2 + 2 + len) != 0)
		goto out;

	/* The SRK's empty password, then the session: two sessions. */
	cmd_begin(t, &w, ST_SESSIONS, CC_CREATE);
	put32(&w, k.h);
	put32(&w, (4 + 2 + 1 + 2) + (4 + 2 + NONCE_LEN + 1 + 2 +
	    TPM2_DIGEST_LEN));
	put32(&w, RS_PW);
	put16(&w, 0);
	put8(&w, 0);
	put16(&w, 0);
	if (put_sess(t, &w, &es, SA_DECRYPT, CC_CREATE, k.name, prm,
	    p.len) != 0)
		goto out;
	put(&w, prm, p.len);
	if (run(t, &w, &r, 0) != 0 || rsp_sess(t, &r, 1, &es,
	    CC_CREATE) != 0)
		goto out;
	privlen = get2b(&r, &priv);
	publen = get2b(&r, &pub);
	if (!r.err && privlen > 0 && privlen <= sizeof(s->priv) &&
	    publen > 0 && publen <= sizeof(s->pub)) {
		s->mask = mask;
		s->pinned = 1;
		memcpy(s->srk, k.name, sizeof(s->srk));
		s->privlen = privlen;
		s->publen = publen;
		memcpy(s->priv, priv, privlen);
		memcpy(s->pub, pub, publen);
		rv = 0;
	}
out:
	/* A command that failed before the TPM ran it keeps the session. */
	if (rv != 0)
		flush(t, es.h);
	explicit_bzero(prm, sizeof(prm));
	explicit_bzero(&es, sizeof(es));
	wipe(t);
	flush(t, k.h);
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

/* A policy session salted to k, PolicyPCR run in it. */
static int
policy_session(struct tpm2 *t, const struct srk *k, uint32_t mask,
    struct sess *s)
{
	struct wbuf	w;
	struct rbuf	r;

	if (sess_start(t, k, SE_POLICY, s) != 0)
		return (-1);
	cmd_begin(t, &w, ST_NO_SESSIONS, CC_POLICY_PCR);
	put32(&w, s->h);
	put16(&w, 0);			/* pcrDigest: the TPM's own */
	put_pcrs(&w, mask);
	if (run(t, &w, &r, 0) != 0) {
		flush(t, s->h);
		explicit_bzero(s, sizeof(*s));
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
	struct srk	 k;
	struct sess	 ps;
	uint8_t		 name[TPM2_NAME_LEN];
	const uint8_t	*d;
	uint32_t	 item;
	uint16_t	 n;
	int		 rv = -1, ran = 0;

	explicit_bzero(out, cap);
	*len = 0;
	t->rc = 0;
	t->cc = 0;
	if (s->publen == 0 || s->publen > sizeof(s->pub) ||
	    s->privlen == 0 || s->privlen > sizeof(s->priv))
		return (-1);
	if (srk(t, &k) != 0)
		return (-1);
	if ((s->pinned && !ct_eq(k.name, s->srk, sizeof(k.name))) ||
	    load(t, k.h, s, &item) != 0) {
		flush(t, k.h);
		return (-1);
	}
	if (policy_session(t, &k, s->mask, &ps) != 0) {
		flush(t, k.h);
		flush(t, item);
		return (-1);
	}
	flush(t, k.h);

	/* outData comes back encrypted (encrypt); the session ends. */
	obj_name(s->pub, s->publen, name);
	cmd_begin(t, &w, ST_SESSIONS, CC_UNSEAL);
	put32(&w, item);
	put32(&w, 4 + 2 + NONCE_LEN + 1 + 2 + TPM2_DIGEST_LEN);
	if (t->rng(ps.caller, sizeof(ps.caller)) == 0 &&
	    put_sess(t, &w, &ps, SA_ENCRYPT, CC_UNSEAL, name, NULL, 0) == 0 &&
	    (ran = run(t, &w, &r, 0) == 0) && rsp_sess(t, &r, 0, &ps,
	    CC_UNSEAL) == 0) {
		n = get2b(&r, &d);
		if (!r.err && n > 0 && n <= cap) {
			memcpy(out, d, n);
			if (sess_xor(&ps, ps.tpm, ps.tpmlen, ps.caller,
			    sizeof(ps.caller), out, n) == 0) {
				*len = n;
				rv = 0;
			} else
				explicit_bzero(out, cap);
		}
	}
	if (!ran)
		flush(t, ps.h);		/* a failed command keeps it */
	explicit_bzero(&ps, sizeof(ps));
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
	if (!s->pinned || s->publen == 0 || s->publen > sizeof(s->pub) ||
	    s->privlen == 0 || s->privlen > sizeof(s->priv))
		return (-1);
	put8(&w, TPM2_SEALED_VERSION);
	put32(&w, s->mask);
	put(&w, s->srk, sizeof(s->srk));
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
	const uint8_t	*pub, *priv, *name;
	uint8_t		 v;

	memset(s, 0, sizeof(*s));
	v = get8(&r);
	s->mask = get32(&r);
	if (v == TPM2_SEALED_VERSION && (name = get(&r, sizeof(s->srk))) !=
	    NULL) {
		memcpy(s->srk, name, sizeof(s->srk));
		s->pinned = 1;
	} else if (v != 1)
		r.err = 1;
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
