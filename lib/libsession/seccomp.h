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
 * Seccomp-BPF allowlists, built and installed here for every process
 * that gets one: a session's relay and reaper, the app, and the VMM,
 * which compiles this file into itself since it links nothing.  A
 * rule allows one syscall, either whatever its arguments, or only
 * when one argument equals a value — the shape ioctl needs, where
 * the request is the whole story — or only when two arguments each
 * equal theirs, as the VMM's mmap and recvmsg on a 3D path are held
 * (doc/design-vmm-gfx.md, decision 10).  Everything not allowed gets the
 * deny action.  One denylist, the other way round: the appliance's
 * compositor, which may do anything but exec.  Requires NO_NEW_PRIVS,
 * set by the caller.
 */

#ifndef _SESSION_SECCOMP_H_
#define _SESSION_SECCOMP_H_

#include <stdint.h>
#include <sys/syscall.h>

#include <linux/seccomp.h>

/* Older kernel headers lack it. */
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS	0x80000000U
#endif

/*
 * fchmodat2(2) is kernel 6.6; a build header may predate it while the
 * running kernel has it, and glibc's fchmodat(AT_EMPTY_PATH) uses it.
 * The number is shared on x86_64 and aarch64.  Defined once here, where
 * both the app filter (seccomp_app.c) and the VMM filter (seccomp_vmm.c)
 * see it, so the two agree and the superset rule holds.
 */
#if !defined(SYS_fchmodat2) && (defined(__x86_64__) || defined(__aarch64__))
#define SYS_fchmodat2	452	/* the shared number on both arches */
#endif

/*
 * The most rules a filter takes.  The program is bounded by it; the
 * jumps inside never reach past their own clause, so the bound is
 * ours to choose, not BPF's.
 */
#define SECCOMP_MAX_RULES	256

/*
 * What a census build says as it installs its filter, the deny action
 * SECCOMP_RET_LOG: the top Makefile's CENSUS_MARK reads a binary for it.
 */
#define SECCOMP_CENSUS_SAY \
    "seccomp: census build, denials are logged, not refused"

/*
 * A rule: the syscall, and which argument must equal which value; and a
 * second argument after the first, arg2, which must equal value2 too.
 * The second always comes after the first, so it is never 0, and 0 says
 * there is none: a rule written with two fields or three has none.  An
 * argument is matched whole, but ioctl's request on its low word alone,
 * as the kernel takes it (musl sign-extends it): one rule holds a request
 * from either libc.
 */
#define SECCOMP_ARG_ANY		(-1)
struct seccomp_rule {
	int		nr;
	int		arg;		/* 0..5, or SECCOMP_ARG_ANY */
	uint64_t	value;
	int		arg2;		/* arg + 1..5, or 0: none */
	uint64_t	value2;
};
#define SECCOMP_ALLOW(n)		{ (n), SECCOMP_ARG_ANY, 0, 0, 0 }
#define SECCOMP_ALLOW_ARG(n, a, v)	{ (n), (a), (v), 0, 0 }
#define SECCOMP_ALLOW_ARG2(n, a, v, b, w) { (n), (a), (v), (b), (w) }

/* A plain allowlist of syscall numbers. */
int	seccomp_install(const int *allowlist, int nrules, uint32_t deny);
/* A plain denylist: these get deny, everything else is allowed. */
int	seccomp_install_deny(const int *denylist, int nrules, uint32_t deny);
/* Rules, argument matches included, each a deny; everything else allowed. */
int	seccomp_install_deny_rules(const struct seccomp_rule *rules,
	    int nrules, uint32_t deny);
/* Rules, argument matches included. */
int	seccomp_install_rules(const struct seccomp_rule *rules, int nrules,
	    uint32_t deny);

/*
 * A deny list, plus syscalls denied when one argument has any bit of a
 * mask set (clone's namespace flags); everything else is allowed.
 */
struct seccomp_mask {
	int		nr;
	int		arg;		/* 0..5 */
	uint64_t	mask;
};
/*
 * And, with io not NULL, an allow list of the ioctl requests of one type
 * (the request's bits 8 to 15, _IOC_TYPE: 'd' for DRM's): a request of
 * that type not on it gets io->deny; an ioctl of any other type passes.
 * The request is the argument's low word, as the kernel's ioctl takes an
 * unsigned int (musl sign-extends it).  A request is matched by its
 * direction, type and number, not its size (SECCOMP_IOC_KEY): a library
 * built against other headers than the list's may name the same call
 * with another size of its struct, and DRM's dispatch reads the number
 * alone (drm_ioctl, drivers/gpu/drm/drm_ioctl.c).
 */
#define SECCOMP_IOC_KEY		0xc000ffffU
#define SECCOMP_IOCTLS_MAX	200
struct seccomp_ioctls {
	uint32_t	 type;
	const uint32_t	*allow;
	int		 nallow;
	uint32_t	 deny;
};
int	seccomp_install_deny_masked(const int *denylist, int ndeny,
	    const struct seccomp_mask *masks, int nmasks,
	    const struct seccomp_ioctls *io, uint32_t deny);

/*
 * Every syscall numbered past last gets deny: one a kernel newer than
 * the list has, which the list cannot name.  Everything else is allowed.
 */
int	seccomp_install_past(int last, uint32_t deny);

#endif
