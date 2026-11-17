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

#include "lib/libsession/seccomp.h"

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/syscall.h>

#include <errno.h>

#include <stddef.h>
#include <unistd.h>

/* Guards for older kernel headers. */
#ifndef SECCOMP_SET_MODE_FILTER
#define SECCOMP_SET_MODE_FILTER		1
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC
#define SECCOMP_FILTER_FLAG_TSYNC	(1UL << 0)
#endif

/*
 * Where the filter reads: the syscall number, the arch, and the six
 * arguments, each 64 bits that BPF loads as two 32-bit words.  Both
 * targets are little-endian, so the low word comes first.
 */
#define DATA_NR		offsetof(struct seccomp_data, nr)
#define DATA_ARCH	offsetof(struct seccomp_data, arch)
#define DATA_ARGS	offsetof(struct seccomp_data, args)
#define ARG_LO(i)	(DATA_ARGS + 8 * (i))
#define ARG_HI(i)	(DATA_ARGS + 8 * (i) + 4)
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "seccomp: the argument words assume little-endian"
#endif

/* Compile-time arch selection for the BPF arch check. */
#if defined(__x86_64__)
#define SECCOMP_AUDIT_ARCH	AUDIT_ARCH_X86_64
#define SECCOMP_X32_CHECK	1	/* reject x32 ABI via bit 30 */
#elif defined(__aarch64__)
#define SECCOMP_AUDIT_ARCH	AUDIT_ARCH_AARCH64
#define SECCOMP_X32_CHECK	0	/* no x32 ABI on aarch64 */
#else
#error "seccomp: unsupported architecture"
#endif

/* x32 ABI syscall bit (x86_64 only). */
#define X32_SYSCALL_BIT		0x40000000

/*
 * The program's size: the preamble (arch check, load nr, the x32
 * guard on x86_64), then one clause per rule — a reload of nr when
 * the clause before read an argument, the compare, and an allow; an
 * argument clause compares the number, the argument's high word and
 * its low word, and a second argument's two words after them — then
 * the deny.  Well under BPF_MAXINSNS.
 */
#define PREAMBLE_MAX	6
#define CLAUSE_MAX	11
#define PROG_MAX	(PREAMBLE_MAX + SECCOMP_MAX_RULES * CLAUSE_MAX + 1)

#define STMT(code, k)		((struct sock_filter)BPF_STMT((code), (k)))
#define JUMP(code, k, jt, jf)	\
	((struct sock_filter)BPF_JUMP((code), (k), (jt), (jf)))
#define LD_W(off)		STMT(BPF_LD | BPF_W | BPF_ABS, (off))
#define JEQ(k, jt, jf)		JUMP(BPF_JMP | BPF_JEQ | BPF_K, (k), (jt), (jf))
#define RET(k)			STMT(BPF_RET | BPF_K, (k))

/*
 * The words of an argument a rule compares: both, but ioctl's request
 * the low word alone, and a deny rule's every argument the low word
 * alone.  The kernel's ioctl takes the request as an unsigned int, and
 * musl's ioctl(int, int) sign-extends it, so every _IOR and _IOWR
 * request (its top bit set) reaches the filter with a high word of ones
 * from musl and of zeros from glibc.  A deny rule's argument is an int
 * the kernel reads (socket's family and protocol, setsockopt's level
 * and name): a caller's high word would pass a two-word compare and
 * reach what the rule denies.  An allow rule keeps both: a high word
 * only narrows what it lets through.
 */
static int
arg_words(int nr, int arg, int deny)
{
	return (deny || (nr == SYS_ioctl && arg == 1) ? 1 : 2);
}

/*
 * An argument's compare in a clause, a word at a time: each mismatch
 * jumps past the clause's end, *left instructions after the clause's
 * number compare.  The next free slot.
 */
static int
arg_clause(struct sock_filter *filter, int off, int *left, int nr, int arg,
    uint64_t value, int deny)
{
	if (arg_words(nr, arg, deny) == 2) {
		filter[off++] = LD_W(ARG_HI(arg));
		*left -= 2;
		filter[off++] = JEQ((uint32_t)(value >> 32), 0,
		    (uint8_t)*left);
	}
	filter[off++] = LD_W(ARG_LO(arg));
	*left -= 2;
	filter[off++] = JEQ((uint32_t)value, 0, (uint8_t)*left);
	return (off);
}

/* The off instructions of filter installed on every thread: 0, or -1. */
static int
filter_install(struct sock_filter *filter, int off)
{
	struct sock_fprog	prog;
	long			rv;

	prog.len = (unsigned short)off;
	prog.filter = filter;
	/*
	 * seccomp(2) with TSYNC, not prctl: a filter attaches to the
	 * calling thread alone, and the VMM installs its own with the
	 * console's io thread already running — the thread that reads
	 * the peer.  TSYNC gives every thread of the process the filter
	 * and no_new_privs; a thread that cannot take it is returned as
	 * its tid, so anything but zero is a failure.
	 */
	rv = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
	    SECCOMP_FILTER_FLAG_TSYNC, &prog);
	if (rv != 0) {
		/*
		 * A positive return is the tid TSYNC could not sync;
		 * syscall(2) sets errno only on -1, so set one the
		 * caller's warn() can print instead of a stale value.
		 */
		if (rv > 0)
			errno = EAGAIN;
		return (-1);
	}
	return (0);
}

/*
 * Install a filter.  Every clause returns match when its rule matches
 * and falls through when it does not, and no jump reaches past its
 * own clause, so the program grows with the list without a jump
 * ever exceeding what BPF's byte offsets hold.  Everything else gets
 * other; a wrong arch or the x32 ABI is killed outright.  An
 * allowlist matches with ALLOW and denies the rest; a denylist the
 * other way round.
 */
static int
install(const struct seccomp_rule *rules, int nrules, uint32_t match,
    uint32_t other)
{
	struct sock_filter	filter[PROG_MAX];
	int			i, off, left, acc_nr;
	int			deny = match != SECCOMP_RET_ALLOW;

	if (nrules <= 0 || nrules > SECCOMP_MAX_RULES)
		return (-1);
	for (i = 0; i < nrules; i++)
		if (rules[i].arg < SECCOMP_ARG_ANY || rules[i].arg > 5 ||
		    (rules[i].arg2 != 0 && (rules[i].arg == SECCOMP_ARG_ANY ||
		    rules[i].arg2 <= rules[i].arg || rules[i].arg2 > 5)))
			return (-1);

	off = 0;
	filter[off++] = LD_W(DATA_ARCH);
	filter[off++] = JEQ(SECCOMP_AUDIT_ARCH, 1, 0);
	filter[off++] = RET(SECCOMP_RET_KILL_PROCESS);
	filter[off++] = LD_W(DATA_NR);
#if SECCOMP_X32_CHECK
	filter[off++] = JUMP(BPF_JMP | BPF_JGE | BPF_K, X32_SYSCALL_BIT, 0, 1);
	filter[off++] = RET(SECCOMP_RET_KILL_PROCESS);
#endif

	acc_nr = 1;
	for (i = 0; i < nrules; i++) {
		const struct seccomp_rule	*r = &rules[i];

		if (!acc_nr) {
			filter[off++] = LD_W(DATA_NR);
			acc_nr = 1;
		}
		if (r->arg == SECCOMP_ARG_ANY) {
			filter[off++] = JEQ((uint32_t)r->nr, 0, 1);
			filter[off++] = RET(match);
			continue;
		}
		/*
		 * The number, then each argument a word at a time, high word
		 * first; a mismatch at any step skips the rest of the clause.
		 * An argument read leaves the accumulator without the number.
		 */
		left = 2 * arg_words(r->nr, r->arg, deny) + (r->arg2 != 0 ?
		    2 * arg_words(r->nr, r->arg2, deny) : 0) + 1;
		filter[off++] = JEQ((uint32_t)r->nr, 0, (uint8_t)left);
		off = arg_clause(filter, off, &left, r->nr, r->arg, r->value,
		    deny);
		if (r->arg2 != 0)
			off = arg_clause(filter, off, &left, r->nr, r->arg2,
			    r->value2, deny);
		filter[off++] = RET(match);
		acc_nr = 0;
	}
	filter[off++] = RET(other);

	return (filter_install(filter, off));
}

/*
 * The deny list, then each mask rule: its syscall's argument tested a word
 * at a time with JSET, any bit set denied, none allowed.  The accumulator
 * holds the number until a clause matches it, and a matched clause always
 * returns, so the next clause's compare still sees the number.
 */
#define JSET(k, jt, jf)	JUMP(BPF_JMP | BPF_JSET | BPF_K, (k), (jt), (jf))
#define MASK_CLAUSE	8
/*
 * The ioctl clause: the number; the request's type, any other passed;
 * then the request's key, each request allowed, a match jumping to the
 * clause's allow; the deny; the allow.  Its length past the list.
 */
#define IOCTL_CLAUSE	9

int
seccomp_install_deny_masked(const int *denylist, int ndeny,
    const struct seccomp_mask *masks, int nmasks,
    const struct seccomp_ioctls *io, uint32_t deny)
{
	struct sock_filter	filter[PREAMBLE_MAX + SECCOMP_MAX_RULES * 2 +
				    SECCOMP_MAX_RULES * MASK_CLAUSE +
				    SECCOMP_IOCTLS_MAX + IOCTL_CLAUSE + 1];
	int			i, off;

	if (ndeny < 0 || nmasks < 0 || ndeny + nmasks == 0 ||
	    ndeny > SECCOMP_MAX_RULES || nmasks > SECCOMP_MAX_RULES)
		return (-1);
	for (i = 0; i < nmasks; i++)
		if (masks[i].arg < 0 || masks[i].arg > 5 || masks[i].mask == 0)
			return (-1);
	if (io != NULL && (io->nallow <= 0 || io->nallow >
	    SECCOMP_IOCTLS_MAX || io->type > 0xff))
		return (-1);

	off = 0;
	filter[off++] = LD_W(DATA_ARCH);
	filter[off++] = JEQ(SECCOMP_AUDIT_ARCH, 1, 0);
	filter[off++] = RET(SECCOMP_RET_KILL_PROCESS);
	filter[off++] = LD_W(DATA_NR);
#if SECCOMP_X32_CHECK
	filter[off++] = JUMP(BPF_JMP | BPF_JGE | BPF_K, X32_SYSCALL_BIT, 0, 1);
	filter[off++] = RET(SECCOMP_RET_KILL_PROCESS);
#endif
	for (i = 0; i < ndeny; i++) {
		filter[off++] = JEQ((uint32_t)denylist[i], 0, 1);
		filter[off++] = RET(deny);
	}
	for (i = 0; i < nmasks; i++) {
		const struct seccomp_mask	*m = &masks[i];

		filter[off++] = JEQ((uint32_t)m->nr, 0, MASK_CLAUSE - 1);
		filter[off++] = LD_W(ARG_LO(m->arg));
		filter[off++] = JSET((uint32_t)m->mask, 0, 1);
		filter[off++] = RET(deny);
		filter[off++] = LD_W(ARG_HI(m->arg));
		filter[off++] = JSET((uint32_t)(m->mask >> 32), 0, 1);
		filter[off++] = RET(deny);
		filter[off++] = RET(SECCOMP_RET_ALLOW);
	}
	if (io != NULL) {
		filter[off++] = JEQ(SYS_ioctl, 0,
		    (uint8_t)(io->nallow + IOCTL_CLAUSE - 1));
		filter[off++] = LD_W(ARG_LO(1));
		filter[off++] = STMT(BPF_ALU | BPF_AND | BPF_K, 0xff00);
		filter[off++] = JEQ(io->type << 8, 1, 0);
		filter[off++] = RET(SECCOMP_RET_ALLOW);
		filter[off++] = LD_W(ARG_LO(1));
		filter[off++] = STMT(BPF_ALU | BPF_AND | BPF_K,
		    SECCOMP_IOC_KEY);
		for (i = 0; i < io->nallow; i++)
			filter[off++] = JEQ(io->allow[i] & SECCOMP_IOC_KEY,
			    (uint8_t)(io->nallow - i), 0);
		filter[off++] = RET(io->deny);
		filter[off++] = RET(SECCOMP_RET_ALLOW);
	}
	filter[off++] = RET(SECCOMP_RET_ALLOW);

	return (filter_install(filter, off));
}

int
seccomp_install_rules(const struct seccomp_rule *rules, int nrules,
    uint32_t deny)
{
	return (install(rules, nrules, SECCOMP_RET_ALLOW, deny));
}

/* A plain list of syscall numbers: every rule matches any argument. */
static int
install_list(const int *list, int nrules, uint32_t match, uint32_t other)
{
	struct seccomp_rule	rules[SECCOMP_MAX_RULES];
	int			i;

	if (nrules <= 0 || nrules > SECCOMP_MAX_RULES)
		return (-1);
	for (i = 0; i < nrules; i++) {
		rules[i].nr = list[i];
		rules[i].arg = SECCOMP_ARG_ANY;
		rules[i].value = 0;
		rules[i].arg2 = 0;
		rules[i].value2 = 0;
	}
	return (install(rules, nrules, match, other));
}

int
seccomp_install(const int *allowlist, int nrules, uint32_t deny)
{
	return (install_list(allowlist, nrules, SECCOMP_RET_ALLOW, deny));
}

int
seccomp_install_deny(const int *denylist, int nrules, uint32_t deny)
{
	return (install_list(denylist, nrules, deny, SECCOMP_RET_ALLOW));
}

int
seccomp_install_deny_rules(const struct seccomp_rule *rules, int nrules,
    uint32_t deny)
{
	return (install(rules, nrules, deny, SECCOMP_RET_ALLOW));
}

int
seccomp_install_past(int last, uint32_t deny)
{
	struct sock_filter	filter[PREAMBLE_MAX + 3];
	int			off = 0;

	if (last <= 0)
		return (-1);
	filter[off++] = LD_W(DATA_ARCH);
	filter[off++] = JEQ(SECCOMP_AUDIT_ARCH, 1, 0);
	filter[off++] = RET(SECCOMP_RET_KILL_PROCESS);
	filter[off++] = LD_W(DATA_NR);
#if SECCOMP_X32_CHECK
	filter[off++] = JUMP(BPF_JMP | BPF_JGE | BPF_K, X32_SYSCALL_BIT, 0, 1);
	filter[off++] = RET(SECCOMP_RET_KILL_PROCESS);
#endif
	filter[off++] = JUMP(BPF_JMP | BPF_JGT | BPF_K, (uint32_t)last, 0, 1);
	filter[off++] = RET(deny);
	filter[off++] = RET(SECCOMP_RET_ALLOW);
	return (filter_install(filter, off));
}
