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
 * dom0 data unlock -- the compositor half of the handoff.  The world master
 * (32 bytes) is the one long-lived secret the running compositor holds: the
 * stub travels it (plus a screen-unlock hash) through a root-only boot handoff,
 * early root dom0 ingests it here, and per-session image keys are derived from
 * it on demand.  The master and the screen hash live in mlock'd static buffers
 * so they never page to swap, and are wiped on relock/shutdown (and by the
 * monitor after the fork).
 */

#include "bin/swm-wl/dom0_unlock.h"

#include "lib/libkeys/keys.h"

#include <sys/mman.h>

#include <err.h>
#include <string.h>

static uint8_t	dom0_master[KEYS_MASTER_LEN];
static uint8_t	dom0_screen[KEYS_SCREEN_HASH_LEN];
static int	dom0_master_present;
static int	dom0_master_pinned;	/* mlock succeeded (best-effort) */

int
dom0_handoff_ingest(const uint8_t *buf, size_t len)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];

	if (keys_handoff_parse(buf, len, master, screen) != 0)
		return (-1);

	/*
	 * Pin the secret pages before they hold the secret, so they can never
	 * reach swap, and exclude them from core dumps (mlock does nothing about
	 * a crash dump; the compositor is a large wlroots process).  mlock does
	 * NOT survive fork(2), so this MUST run in the process that KEEPS the
	 * master -- the compositor, after the privsep fork (see the header
	 * contract) -- not in the monitor that wipes its copy.  The dom0 has no
	 * swap today, so an mlock failure is not fatal; keep trying and warn so
	 * the no-swap assumption is observable (this file also builds into
	 * bare-wl modes that may have swap).
	 */
	if (!dom0_master_pinned) {
		if (mlock(dom0_master, sizeof(dom0_master)) == 0 &&
		    mlock(dom0_screen, sizeof(dom0_screen)) == 0)
			dom0_master_pinned = 1;
		else
			warn("dom0 unlock: mlock secrets (may page to swap)");
#ifdef MADV_DONTDUMP
		(void)madvise(dom0_master, sizeof(dom0_master), MADV_DONTDUMP);
		(void)madvise(dom0_screen, sizeof(dom0_screen), MADV_DONTDUMP);
#endif
	}

	memcpy(dom0_master, master, sizeof(dom0_master));
	memcpy(dom0_screen, screen, sizeof(dom0_screen));
	dom0_master_present = 1;
	explicit_bzero(master, sizeof(master));
	explicit_bzero(screen, sizeof(screen));
	return (0);
}

int
dom0_master_have(void)
{
	return (dom0_master_present);
}

int
dom0_session_key(const char *id, uint8_t *out, size_t outlen)
{
	if (!dom0_master_present || out == NULL ||
	    outlen != KEYS_DATA_KEY_LEN)
		return (-1);
	return (keys_data_key(dom0_master, id, out));
}

int
dom0_screen_verify(const char *pass)
{
	if (!dom0_master_present)
		return (-1);
	return (keys_screen_verify(dom0_master, pass, dom0_screen));
}

void
dom0_master_clear(void)
{
	explicit_bzero(dom0_master, sizeof(dom0_master));
	explicit_bzero(dom0_screen, sizeof(dom0_screen));
	dom0_master_present = 0;
}
