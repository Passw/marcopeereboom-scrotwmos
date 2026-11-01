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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* setresuid */
#endif
#include <sys/syscall.h>

#include <errno.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/seccomp.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include "lib/libsession/seccomp.h"
#include "lib/libsession/session_caps.h"

/*
 * The bounding set is two u32 words wide.  See the header for why the
 * loop ends here and not at CAP_LAST_CAP.
 */
#define CAPS_BOUND_LAST	63

int
session_caps_drop_phase1(uint64_t keep)
{
	int	cap;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		return (-1);

	(void)prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);

	for (cap = 0; cap <= CAPS_BOUND_LAST; cap++)
		if ((keep & 1ULL << cap) == 0 &&
		    prctl(PR_CAPBSET_DROP, (unsigned long)cap, 0, 0, 0) != 0 &&
		    errno != EINVAL)
			return (-1);

	return (0);
}

/* This process's sets: keep permitted and effective, and inheritable. */
static int
caps_set(uint64_t keep, int inherit)
{
	struct __user_cap_header_struct	hdr;
	struct __user_cap_data_struct	data[2];

	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	data[0].permitted = data[0].effective = (uint32_t)keep;
	data[1].permitted = data[1].effective = (uint32_t)(keep >> 32);
	if (inherit) {
		data[0].inheritable = data[0].permitted;
		data[1].inheritable = data[1].permitted;
	}
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	hdr.pid = 0;	/* this process */
	return (syscall(SYS_capset, &hdr, data) != 0 ? -1 : 0);
}

int
session_caps_drop_phase2(uint64_t keep)
{
	return (caps_set(keep, 0));
}

int
session_caps_ambient(uint64_t keep)
{
	int	cap;

	if (caps_set(keep, 1) != 0)
		return (-1);
	for (cap = 0; cap <= CAPS_BOUND_LAST; cap++)
		if ((keep & 1ULL << cap) != 0 && prctl(PR_CAP_AMBIENT,
		    PR_CAP_AMBIENT_RAISE, (unsigned long)cap, 0, 0) != 0)
			return (-1);
	return (0);
}

int
session_caps_confine(const struct seccomp_rule *rules, int nrules)
{
	if (session_caps_drop_phase1(0) != 0 ||
	    session_caps_drop_phase2(0) != 0)
		return (-1);
	return (seccomp_install_rules(rules, nrules, SECCOMP_RET_KILL_PROCESS));
}

int
session_caps_setid(uid_t uid, gid_t gid)
{
	return (setgroups(0, NULL) != 0 || setresgid(gid, gid, gid) != 0 ||
	    setresuid(uid, uid, uid) != 0 ? -1 : 0);
}

int
session_caps_become(uid_t uid, gid_t gid, const gid_t *groups,
    size_t ngroups, uint64_t keep)
{
	if (session_caps_drop_phase1(keep) != 0 ||
	    (keep != 0 && prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0))
		return (-1);
	if (setgroups(ngroups, groups) != 0 || setgid(gid) != 0 ||
	    setuid(uid) != 0)
		return (-2);
	return ((keep != 0 ? session_caps_ambient(keep) :
	    session_caps_drop_phase2(0)) != 0 ? -1 : 0);
}
