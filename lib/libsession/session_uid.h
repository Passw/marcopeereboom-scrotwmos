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

#ifndef _SESSION_UID_H_
#define _SESSION_UID_H_

#include <sys/types.h>

/*
 * The identity a session's userland runs as — inside its VM today,
 * and on the host once the monitor hands out per-session uids: a
 * fold of the session's name, so one name is one number wherever it
 * is asked for, with no passwd to agree on and no state to lose.
 *
 * FNV-1a over the name, folded into a range above every conventional
 * uid — system users, human users, the ws pool a rootfs carries at
 * 65000, nobody — and never zero by construction.  Two names that
 * fold alike are refused where sessions are launched, and a rename
 * ends the collision.  The fold is a promise: the files a guest
 * owns on its volume keep their owner across every boot, which is
 * what the pinned vector in test_session holds.
 *
 * Shared by the launcher (the uid it records and hands the VMM), the
 * VMM (which validates what it forwards) and the guest (which reads
 * it off its command line), all from this one file: no two grammars.
 */
#define SESSION_UID_BASE	0x80000U	/* 524288 .. */
#define SESSION_UID_RANGE	0x80000U	/* .. 1048575 */

/*
 * A session name that can also be a user name and a home directory:
 * one path component of [A-Za-z0-9._-], 1..SESSION_USER_MAX bytes,
 * not starting with '-' (an option to anything) or '.' (hidden, or
 * a traversal).
 */
#define SESSION_USER_MAX	32

uid_t	session_uid(const char *name);
int	session_user_ok(const char *name);

#endif /* _SESSION_UID_H_ */
