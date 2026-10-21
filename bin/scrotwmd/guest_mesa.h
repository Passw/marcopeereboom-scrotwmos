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

#ifndef _GUEST_MESA_H_
#define _GUEST_MESA_H_

/*
 * The guest's native-context Mesa for the root's programs, the overlay
 * (doc/design-vm-guest-gpu.md): a signed archive the VMM gives
 * a VM on native context beside its kernel, which the kernel unpacks
 * into the initramfs as GMESA_DIR.  PID 1 holds that directory across
 * the root switch, and binds its files over the root's own Mesa before
 * any program of the root runs.  Everything is by descriptor, so a test
 * runs it on fake roots.  No wlroots here.
 */

/* The overlay's directory in the initramfs, and in it: */
#define GMESA_DIR	"nctx-mesa"
#define GMESA_NEEDED	"needed"	/* the sonames it needs of the root */
#define GMESA_LIB	"lib"		/* its libraries */

/* Where the directory is put, and where the root's Mesa files are. */
#define GMESA_RUN	"run/swm/mesa"
#define GMESA_ROOTLIB	"usr/lib"

/* The longest needed list it reads, and the longest line it says. */
#define GMESA_NEEDED_MAX	4096
#define GMESA_LINE		160

/*
 * Before the root switch: the overlay's directory in oldroot, the
 * initramfs's root, cloned and held when the device of the first render
 * node in dri (or -1) offers native context alone.  -1 when there is no
 * overlay, said nothing; or when the device is another path's, the
 * overlay ignored, said, and left for the delete.
 */
int	gmesa_take(int oldroot, int dri);

/*
 * The initramfs, deleted through oldroot, all but keep, a path from its
 * root (or NULL): the overlay's directory when mesa holds it, or
 * GFW_DIR, and the directories above it, when the firmware is held: a
 * clone shares the files, and the delete would empty it.
 */
void	initramfs_delete(int oldroot, const char *keep);

/*
 * After /run is mounted, before any program of the root runs: the
 * overlay mesa placed on GMESA_RUN under root, and each of its five
 * files bound over the root's own, all read-only, nosuid and nodev,
 * when each soname of its list is a file under the root's usr/lib, and
 * each of the five there a file, by no link.  Lookups only: no file of
 * the root's is read.  Takes mesa.  0 bound, -1 not, said either way.
 */
int	gmesa_bind(int mesa, int root);

/*
 * NVIDIA's GSP firmware for a VM with a whole GPU
 * (doc/design-vfio-copyout.md): a second signed archive the VMM gives in
 * place of the overlay, unpacked into the initramfs as GFW_DIR/nvidia/.
 * The kernel finds it there until the switch; the driver may ask again
 * later, after a recovery, and the loader then looks in the root.  So
 * PID 1 holds the directory across the switch and binds it over the
 * root's own, before the initramfs is deleted.
 */
#define GFW_DIR		"lib/firmware"

/*
 * Before the root switch: GFW_DIR in oldroot cloned and held when its
 * nvidia/ is a directory, by no link.  -1 when there is none, said
 * nothing; or when it is not a directory or not cloned, said.
 */
int	gfw_take(int oldroot);

/*
 * After the switch, before the initramfs is deleted and before any
 * program of the root runs: fw bound over the root's own GFW_DIR, looked
 * up in the root (its links followed there, never out of it or onto
 * another mount), read-only, nosuid, nodev and noexec.  Takes fw.  0
 * bound, -1 not, said either way.
 */
int	gfw_bind(int fw, int root);

#endif /* _GUEST_MESA_H_ */
