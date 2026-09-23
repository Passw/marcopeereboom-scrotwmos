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

#ifndef _SWM_WL_DOM0_UNLOCK_H_
#define _SWM_WL_DOM0_UNLOCK_H_

#include <stddef.h>
#include <stdint.h>

/*
 * dom0 data unlock.  The stub already unwrapped the world master
 * at boot and travels it -- with a salted, master-keyed screen-unlock hash --
 * through a root-only memory handoff.  Early
 * dom0, still root before the privsep fork, reads that handoff and calls
 * dom0_handoff_ingest: the 32-byte master is held mlock'd for the session's
 * life and the screen hash is kept for the lock screen.  dom0 never touches
 * keys.wrap or the ESP again.
 *
 *   - Per-session image keys derive from the master on demand
 *     (dom0_session_key = keys_data_key(master, session-name)).
 *   - The compositor-native lock screen verifies a re-typed password against
 *     the stored hash (dom0_screen_verify), no blob, no mount.
 *   - The monitor wipes its inherited copy after the fork (dom0_master_clear);
 *     the compositor keeps it.
 */

/*
 * Ingest the raw stub->dom0 handoff blob (KEYS_HANDOFF_LEN bytes): validate it,
 * hold the master mlock'd (and MADV_DONTDUMP), and store the screen hash.
 * Returns 0 on success, -1 on a malformed/short blob (nothing retained).
 *
 * CALLER CONTRACT (mlock does NOT survive fork(2), so where this runs matters):
 *   - Root reads the firmware handoff region PRE-fork and passes the raw bytes
 *     in `buf`; the caller owns `buf` and must explicit_bzero it (and delete/
 *     erase the firmware source -- for an EFI volatile variable a bzero of the
 *     local copy is NOT enough, the variable itself must be deleted).
 *   - Call dom0_handoff_ingest in the process that KEEPS the master -- the
 *     compositor, AFTER the privsep fork -- and while it can still mlock
 *     (before dropping privileges, or with RLIMIT_MEMLOCK raised).  The monitor
 *     must NOT ingest; it wipes its inherited copy of `buf` and calls
 *     dom0_master_clear() so no root process holds the master.
 *   - The master-holding process should also disable core dumps
 *     (prctl(PR_SET_DUMPABLE,0) + RLIMIT_CORE 0); MADV_DONTDUMP here covers the
 *     two buffers but not the rest of the address space.
 */
int	dom0_handoff_ingest(const uint8_t *buf, size_t len);

/* True once a master is held (the world is data-unlocked). */
int	dom0_master_have(void);

/*
 * Derive the layer-2 key for session `id` (the session name) into out.
 * outlen must be KEYS_DATA_KEY_LEN.  Returns 0 on success, -1 if no master is
 * held, outlen is wrong, or id is invalid.  The caller wipes out after use.
 */
int	dom0_session_key(const char *id, uint8_t *out, size_t outlen);

/*
 * Verify a re-typed lock-screen password against the stored screen hash.
 * Returns 0 iff it matches (constant-time), -1 otherwise (including no master
 * or no hash held).
 */
int	dom0_screen_verify(const char *pass);

/* Wipe the held master + screen hash (monitor post-fork, relock, shutdown). */
void	dom0_master_clear(void);

#endif /* _SWM_WL_DOM0_UNLOCK_H_ */
