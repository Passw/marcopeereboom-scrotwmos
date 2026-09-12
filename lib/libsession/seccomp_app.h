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
 * The one syscall allowlist for a graphical userland — the full
 * Wayland + GPU + browser set — and the single point that installs
 * it.  Two callers arm the same list: the host's launcher on a VM's
 * userland (lib/libsession/session.c), and, inside the VM, the
 * guest's own compositor (bin/scrotwmd) once it has finished setting
 * up and before it serves the first client.  The two must be the same
 * list: in the guest one filter, inherited across fork and execve,
 * covers the compositor and every client it spawns (foot, firefox,
 * wmenu), so the compositor's own census is dominated by the census
 * of what it spawns — exactly what this list already is.
 *
 * Requires NO_NEW_PRIVS, set by the caller before it calls.
 */

#ifndef _SESSION_SECCOMP_APP_H_
#define _SESSION_SECCOMP_APP_H_

/*
 * Install the app allowlist on the calling process (every thread, via
 * TSYNC).  Denies with SECCOMP_RET_ERRNO(EPERM), not kill: browsers
 * probe for newer syscalls (clone3, io_uring_setup, ...) and expect a
 * graceful failure, and the guest's spawned clients run under this
 * same filter.  Returns 0 on success, -1 with errno set on failure.
 */
int	seccomp_app_install(void);

#endif
