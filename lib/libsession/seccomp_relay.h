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

#ifndef SECCOMP_RELAY_H
#define SECCOMP_RELAY_H

/*
 * The filters of a container's relay and of its PID 1 reaper, each
 * killing the process on a call outside it.  Both wait, reap and
 * forward signals; the reaper also stops what is left of its namespace
 * (lib/libsession/stop_order.h), its children first, found in /proc.
 * The calling thread must have no_new_privs.  0, or -1.
 */
int	seccomp_relay_install(void);
int	seccomp_reaper_install(void);

#endif /* SECCOMP_RELAY_H */
