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
 * The stub's random bytes, for the TPM salt's ephemeral key (lib/libtpm):
 * never the TPM's, whose answer crosses the bus the salt protects.  The
 * CPU's RDSEED, else RDRAND, and the firmware's EFI_RNG_PROTOCOL, each
 * when there, and the TSC, hashed into a seed: one of the first two at
 * least, or no bytes, and the TPM boot asks the password.  The bytes:
 * SHA-256(seed || block number), block by block.
 */
#include "efi.h"
#include "lib/libdigest/sha256.h"

#define RNG_POOL	64	/* bytes asked of each source */
#define RNG_TRIES	128	/* a busy RDSEED or RDRAND, asked again */

static const char	label[] = "swmstub rng";
static EFI_BOOT_SERVICES *rng_bs;

void
rng_init(EFI_BOOT_SERVICES *bs)
{
	rng_bs = bs;
}

static void
cpuid(UINT32 leaf, UINT32 r[4])
{
	__asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]),
	    "=d"(r[3]) : "a"(leaf), "c"(0));
}

/*
 * 8 bytes of RDSEED (seed) or RDRAND: 0, or -1 when it stays busy.  A word
 * of all ones is no word: a known failure of some CPUs (AMD's RDRAND after
 * a resume) gives it with the carry set, every time.
 */
static int
cpu_word(int seed, UINT64 *v)
{
	UINT8	ok;
	int	i;

	for (i = 0; i < RNG_TRIES; i++) {
		if (seed)
			__asm__ volatile ("rdseed %0; setc %1" : "=r"(*v),
			    "=qm"(ok));
		else
			__asm__ volatile ("rdrand %0; setc %1" : "=r"(*v),
			    "=qm"(ok));
		if (ok && *v != ~(UINT64)0)
			return (0);
	}
	return (-1);
}

/* n bytes (a multiple of 8) of the CPU's: 0, or -1 with none. */
static int
cpu_bytes(UINT8 *b, UINTN n)
{
	UINT32	r[4];
	UINT64	v;
	UINTN	i;
	int	seed;

	seed = 0;
	cpuid(0, r);
	if (r[0] >= 7) {
		cpuid(7, r);
		seed = (r[1] & (1U << 18)) != 0;	/* RDSEED */
	}
	cpuid(1, r);			/* ecx bit 30: RDRAND */
	if (!seed && (r[2] & (1U << 30)) == 0)
		return (-1);
	for (i = 0; i < n; i += sizeof(v)) {
		if (cpu_word(seed, &v) != 0) {
			explicit_bzero(b, n);
			return (-1);
		}
		memcpy(b + i, &v, sizeof(v));
	}
	explicit_bzero(&v, sizeof(v));
	return (0);
}

/* n bytes of the firmware's EFI_RNG_PROTOCOL, its default algorithm. */
static int
fw_bytes(UINT8 *b, UINTN n)
{
	static EFI_GUID		 guid = EFI_RNG_PROTOCOL_GUID;
	EFI_RNG_PROTOCOL	*p;

	if (rng_bs == (EFI_BOOT_SERVICES *)0 || rng_bs->LocateProtocol(&guid,
	    (VOID *)0, (VOID **)&p) != EFI_SUCCESS ||
	    p->GetRNG(p, (EFI_GUID *)0, n, b) != EFI_SUCCESS) {
		explicit_bzero(b, n);
		return (-1);
	}
	return (0);
}

int
rng_buf(VOID *out, UINTN n)
{
	UINT8			*buf = out;
	struct sha256_ctx	c;
	UINT8			cpu[RNG_POOL], fw[RNG_POOL], seed[SHA256_LEN];
	UINT8			blk[SHA256_LEN], num[4];
	UINT32			lo, hi, i;
	UINTN			take;
	int			have = 0;

	if (cpu_bytes(cpu, sizeof(cpu)) == 0)
		have |= 1;
	if (fw_bytes(fw, sizeof(fw)) == 0)
		have |= 2;
	if (have == 0)
		return (-1);
	__asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
	sha256_init(&c);
	sha256_update(&c, label, sizeof(label));
	sha256_update(&c, cpu, sizeof(cpu));
	sha256_update(&c, fw, sizeof(fw));
	sha256_update(&c, &lo, sizeof(lo));
	sha256_update(&c, &hi, sizeof(hi));
	sha256_final(&c, seed);
	for (i = 0; n > 0; i++) {
		num[0] = (UINT8)(i >> 24);
		num[1] = (UINT8)(i >> 16);
		num[2] = (UINT8)(i >> 8);
		num[3] = (UINT8)i;
		sha256_init(&c);
		sha256_update(&c, seed, sizeof(seed));
		sha256_update(&c, num, sizeof(num));
		sha256_final(&c, blk);
		take = n < sizeof(blk) ? n : sizeof(blk);
		memcpy(buf, blk, take);
		buf += take;
		n -= take;
	}
	explicit_bzero(cpu, sizeof(cpu));
	explicit_bzero(fw, sizeof(fw));
	explicit_bzero(seed, sizeof(seed));
	explicit_bzero(blk, sizeof(blk));
	explicit_bzero(&c, sizeof(c));
	return (0);
}
