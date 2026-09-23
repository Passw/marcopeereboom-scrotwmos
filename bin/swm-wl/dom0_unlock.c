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
 * dom0 data unlock -- the compositor half of layer 2.  The world master
 * (32 bytes) is the one long-lived secret the running compositor holds: the
 * lock screen unwraps keys.wrap into it, and per-session image keys are
 * derived from it on demand.  It lives in a single mlock'd static buffer so
 * it never pages to swap, and is wiped on relock/shutdown.
 */

#include "bin/swm-wl/dom0_unlock.h"

#include "lib/libkeys/keys.h"

#include <sys/mman.h>

#include <err.h>
#include <string.h>

static uint8_t	dom0_master[KEYS_MASTER_LEN];
static int	dom0_master_present;
static int	dom0_master_pinned;	/* mlock succeeded (best-effort) */

int
dom0_unlock_master(const uint8_t *kw, size_t kwlen, const char *user,
    const char *pass)
{
	struct keys_wrap	w;
	uint8_t			master[KEYS_MASTER_LEN];
	int			slot;

	if (kw == NULL || user == NULL || pass == NULL)
		return (-1);
	if (keys_deserialize(&w, kw, kwlen) != 0) {
		explicit_bzero(&w, sizeof(w));
		return (-1);
	}
	slot = keys_unwrap(&w, user, pass, master);
	explicit_bzero(&w, sizeof(w));
	if (slot < 0) {
		explicit_bzero(master, sizeof(master));
		return (-1);
	}

	/*
	 * Pin the master's page before it holds the secret, so it can never
	 * reach swap.  The dom0 has no swap today, so a failure is not fatal --
	 * but keep trying until it takes, and warn if it does not so the
	 * no-swap assumption is observable (this file also builds into bare-wl
	 * modes that may have swap).
	 */
	if (!dom0_master_pinned) {
		if (mlock(dom0_master, sizeof(dom0_master)) == 0)
			dom0_master_pinned = 1;
		else
			warn("dom0 unlock: mlock master (may page to swap)");
	}

	memcpy(dom0_master, master, sizeof(dom0_master));
	dom0_master_present = 1;
	explicit_bzero(master, sizeof(master));
	return (slot);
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

void
dom0_master_clear(void)
{
	explicit_bzero(dom0_master, sizeof(dom0_master));
	dom0_master_present = 0;
}
