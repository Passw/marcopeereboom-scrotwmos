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
 * vmm-gfx's pieces (doc/design-vmm-gfx.md): the server of the wire
 * (gfx.c), the render node (gfx_node.c) and the seccomp list
 * (seccomp_gfx.c).  regress/test_vgfx links gfx.c against fakes of
 * virglrenderer and of the node.
 */

#ifndef _VMM_GFX_GFX_H_
#define _VMM_GFX_GFX_H_

#include <stddef.h>
#include <stdint.h>

/*
 * The server, on the socket fd for the path of capset (VGPU_CAPSET_DRM),
 * name in each log line: the probe, virglrenderer and the seccomp list at
 * HELLO, then every message in the order sent, until the VMM hangs up (0)
 * or breaks the protocol (1).
 */
int	gfx_serve(int fd, uint32_t capset, const char *name);
/*
 * The same in steps, for a fuzzer: gfx_start, each message as read to
 * gfx_msg (-1 when it ends the server), gfx_wake after each to send the
 * fences signaled, gfx_stop to destroy what is left.
 */
int	gfx_start(int fd, uint32_t capset, const char *name);
int	gfx_msg(const uint8_t *buf, size_t n);
int	gfx_wake(void);
void	gfx_stop(void);
void	gfx_log(const char *, ...) __attribute__((format(printf, 1, 2)));

/*
 * The render node: the one /dev/dri/renderD* in vmm-gfx's root, found
 * once (0, or -1 said); a new open of it for each DRM file (-1 errno);
 * whether its GPU has memory of its own, LMEM (1, 0, -1 the query failed).
 */
int	gfx_node_find(void);
int	gfx_node_open(void);
int	gfx_node_lmem(int fd);

/* The path's seccomp list, with TSYNC: 0 or -1 said. */
int	gfx_seccomp_install(uint32_t capset);

#endif
