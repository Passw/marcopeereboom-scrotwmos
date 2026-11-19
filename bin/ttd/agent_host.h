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

#ifndef TTD_AGENT_HOST_H
#define TTD_AGENT_HOST_H

#include <sys/types.h>

#include <stdint.h>

/* byol's place agent as libtt's tt_host vm_* (agent_host.c). */
int	ttd_vm_net(void *, uint32_t kind, int reach, int *busy, int *wait);
pid_t	ttd_vm_start(void *, int dfd, int pfd, int reach, int *bus);
void	ttd_vm_reaped(void *, int child);
void	ttd_vm_end(void *);

#endif /* TTD_AGENT_HOST_H */
