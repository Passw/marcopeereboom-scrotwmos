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

#ifndef _LIBSESSION_MONITOR_KEYS_H_
#define _LIBSESSION_MONITOR_KEYS_H_

#include <stddef.h>
#include <stdint.h>

/*
 * Monitor-held world master (M7 Design A).  The world master is the one
 * long-lived secret, and it lives ONLY in the root privsep MONITOR -- the TCB
 * that opens the dm-crypt images and never drops privilege.  The compositor
 * never holds it: the monitor derives each session's layer-2 key itself at
 * image-open, so no key crosses the privsep wire, and the monitor answers
 * screen-unlock checks on the compositor's behalf.
 *
 * The master is read from the stub's boot handoff AFTER the privsep fork (so the
 * compositor child never inherits it), held mlock'd + MADV_DONTDUMP, and wiped
 * on monitor exit.
 */

/*
 * Read + ingest the boot handoff from its EFI variable (monitor, root, called
 * once post-fork), then DELETE the variable so the master does not linger in
 * variable storage.  Returns 0 if a master is now held, -1 if the handoff was
 * absent/malformed/attributes-wrong (no master held -- encrypted sessions then
 * fail closed).  A missing handoff is not fatal to boot.
 */
int	monitor_keys_load(void);

/* Ingest a raw KEYS_HANDOFF_LEN handoff blob directly (the read path's core;
 * also the unit-test entry).  Caller owns + wipes buf.  0 held, -1 malformed. */
int	monitor_keys_ingest(const uint8_t *buf, size_t len);

/* True once the monitor holds a master (the box is data-unlocked). */
int	monitor_keys_have(void);

/*
 * Derive session `id`'s layer-2 image key into out (KEYS_DATA_KEY_LEN bytes).
 * 0 on success, -1 if no master is held / bad args.  Caller wipes out.
 */
int	monitor_keys_session_key(const char *id, uint8_t *out, size_t outlen);

/*
 * Verify a lock-screen password against the held screen hash.  0 iff it matches
 * (constant-time), -1 otherwise (including no master held).
 */
int	monitor_keys_screen_verify(const char *pass);

/*
 * Hand out the swmdata (layer-1) disk key ONCE: copy it into out
 * (KEYS_DISK_KEY_LEN bytes) and wipe the held copy, so the disk key is
 * resident only until the monitor has opened swmdata at boot.  0 on success,
 * -1 if none is held (no handoff, or already taken) / bad args.  Caller
 * wipes out at last use.
 */
int	monitor_keys_take_disk_key(uint8_t *out, size_t outlen);

/* Wipe every held secret (monitor exit / relock). */
void	monitor_keys_clear(void);

#endif /* _LIBSESSION_MONITOR_KEYS_H_ */
