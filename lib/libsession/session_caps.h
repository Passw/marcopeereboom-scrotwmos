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

#ifndef _SESSION_CAPS_H_
#define _SESSION_CAPS_H_

#include <stdint.h>

/*
 * Dropping capabilities around an identity change, in the two halves
 * the order demands.  Both the host's session launcher and the guest's
 * PID 1 do exactly this, so both call these: one implementation, one
 * order, one set of comments that can be checked against the kernel.
 *
 * Phase 1 runs while the process is still root: NO_NEW_PRIVS, the
 * ambient set, then the bounding set — PR_CAPBSET_DROP needs
 * CAP_SETPCAP in the effective set, and setuid takes that away, so
 * after the identity change every drop returns EPERM and the set
 * stays whole.  Taking a capability out of the bounding set leaves
 * the effective set alone, so the setgroups/setgid/setuid between the
 * phases still has CAP_SETUID and CAP_SETGID.
 *
 * Phase 2 runs after it: setuid from root clears the permitted,
 * effective and ambient sets, but NOT the inheritable one, so the
 * explicit capset is what actually empties that fourth set.
 *
 * The bounding-set loop runs to 63, the width of the two capability
 * words, not to CAP_LAST_CAP: that is what the headers this was
 * compiled against knew, and a kernel newer than them would keep
 * everything above it.  A kernel that knows fewer answers EINVAL past
 * its own last one, which is not a failure; anything else is a drop
 * that did not happen, and the caller must not go on as though it had.
 *
 * keep is a mask of capabilities (1ULL << CAP_x) both leave: phase 1
 * keeps them in the bounding set, phase 2 sets permitted and effective
 * to them alone and inheritable to none.  An identity change passes 0.
 * A process that stays root and must keep one -- swm-ntp, its
 * SWM_NTP_CAPS -- runs both, back to back, with those kept: the
 * bounding set alone does not take a capability the process holds.
 *
 * Both return 0, or -1 with errno set.
 */
int	session_caps_drop_phase1(uint64_t keep);
int	session_caps_drop_phase2(uint64_t keep);

/*
 * A process that is not root keeps a capability through an exec only in
 * its ambient set, which takes one that is both permitted and
 * inheritable.  In place of phase 2, with PR_SET_KEEPCAPS set before
 * the identity change, so permitted still holds keep: phase 2's sets
 * with inheritable set to keep too, then each kept one raised in the
 * ambient set.  The screen's
 * vmm-gfx and its CAP_SYS_NICE (doc/design-gfx-all-vm.md, decision 11).
 * 0, or -1 with errno set.
 */
int	session_caps_ambient(uint64_t keep);

struct seccomp_rule;
/*
 * A process confined to its rules: every capability dropped, both
 * phases, then the filter, which kills on anything else.  0, or -1.
 */
int	session_caps_confine(const struct seccomp_rule *rules, int nrules);

/*
 * Every id to uid and gid, no supplementary groups: a child that is to
 * be that user and nothing else, its capabilities as they fall.  0, or
 * -1 with errno.
 */
int	session_caps_setid(uid_t uid, gid_t gid);

/*
 * The process becomes uid:gid with these supplementary groups and no
 * capability but keep's, which it holds through the setuid and into
 * its exec (session_caps_ambient): the bounding set first, which takes
 * CAP_SETPCAP, then the identity, which takes CAP_SETUID and
 * CAP_SETGID, then the sets.  0; -1 for a capability step that failed,
 * -2 for the identity's, errno set.
 */
int	session_caps_become(uid_t uid, gid_t gid, const gid_t *groups,
	    size_t ngroups, uint64_t keep);

#endif
