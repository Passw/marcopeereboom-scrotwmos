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
 * dom0 data unlock (layer 2).  The compositor's own lock screen unwraps the
 * world's keys.wrap with the typed password to recover the 32-byte world
 * master (dom0_unlock_master), which is then held mlock'd for the session's
 * life.  Per-session image keys are derived from it on demand
 * (dom0_session_key = keys_data_key(master, session-name)).
 *
 * The stub deliberately hands the OS no key material, so this re-derivation --
 * driven by the same password the user types at the lock screen -- is the ONLY
 * way the running compositor obtains the master (the rule:
 * "the data unlock IS our lock screen").
 */

/*
 * Unwrap the master from a serialized keys.wrap blob (kw/kwlen) with
 * (user, pass), and hold it.  Returns the matched slot index (>=0) on success,
 * -1 on any failure (no master retained).  pass is the caller's; wipe it.
 */
int	dom0_unlock_master(const uint8_t *kw, size_t kwlen,
	    const char *user, const char *pass);

/* True once a master is held (the world is data-unlocked). */
int	dom0_master_have(void);

/*
 * Derive the layer-2 key for session `id` (the session name) into out.
 * outlen must be KEYS_DATA_KEY_LEN (== SESSION_DATA_KEY_LEN, the wire field's
 * size).  Returns 0 on success, -1 if no master is held, outlen is wrong, or
 * id is invalid.  The caller wipes out after use.
 */
int	dom0_session_key(const char *id, uint8_t *out, size_t outlen);

/* Wipe the held master (e.g. on relock or shutdown). */
void	dom0_master_clear(void);

#endif /* _SWM_WL_DOM0_UNLOCK_H_ */
