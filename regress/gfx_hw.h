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
 * gfx_hw -- the box's Intel display GPU, on i915, as the tests that drive
 * the real vmm-gfx on it find it and give vmm-gfx its root: test_vgfx_hw
 * and fuzz_vgfx_race, both built in the musl root beside vmm-gfx
 * (bin/vmm-gfx/Makefile).
 */

#ifndef _REGRESS_GFX_HW_H_
#define _REGRESS_GFX_HW_H_

#include <stddef.h>
#include <stdint.h>

/*
 * The render node whose driver is i915, into node, and its PCI device
 * id; 0, or -1 none.
 */
int	gfx_hw_find(char *node, size_t size, uint32_t *device_id);

/*
 * A user and mount namespace whose /dev/dri holds node alone, or, with
 * all, every render node of the host's; as root, a mount namespace
 * alone, as the gfx VM's kernel has no user namespaces.  In these as the
 * monitor's root for vmm-gfx is: its uid this user's own, mapped to
 * itself, with node alone the subset of sysfs the monitor gives it at
 * /sys (sys_gfx_subset), read-only, and no /proc (an empty tmpfs over
 * it) unless proc.  It is not that root: the host's other files stay in
 * view.  Nothing of it reaches the host's mounts.  0, or -1.
 */
int	gfx_hw_root(const char *node, int all, int proc);

#endif
