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
 * vmm-gfx -- one VM's GPU commands on the display GPU
 * (doc/design-vmm-gfx.md): the peer of swm-vmm's GPU device on a 3D
 * path, one process a VM, in a jail of its own.
 *
 *	vmm-gfx -G nctx|venus -R fd [-F fd [-S | -I fd]] -n name
 *
 * -G is the one path, the word the VMM gets; -R the socket to the VMM,
 * a connected SOCK_SEQPACKET end that takes no descriptor; -F the frame
 * channel to the compositor (vmm/vgpu_frame.h), an end of the same kind
 * on another socket, without which the wire is served alone; -S makes
 * it a gfx VM slot's (doc/design-gfx-vm.md, decision 40), whose frame
 * channel goes to the gfx VM's VMM and takes MAPX, never EXPORT; -I
 * makes it the screen's (doc/design-gfx-all-vm.md, decisions 5 and 11),
 * with the import channel from swm-wl, an end of the same kind on a
 * third socket that alone takes descriptors; -n the session's name, for
 * the log lines alone.  There is no other option:
 * every bound is a constant or the VM's own (decision 6).  The gfx VM's
 * build (GFXVM; doc/design-gfx-vm.md, decision 47) runs one client's
 * Venus on its slot's device, -G venus alone, with no -F, -S or -I.  The server
 * is gfx.c; it ends when the VMM hangs up, 0, or breaks the protocol, 1.
 *
 * anv is found without a Vulkan loader: vkr asks for
 * vkGetInstanceProcAddr by name (its src/venus/vkr_library.h, built
 * without vulkan-dload), and that is anv's own vk_icdGetInstanceProcAddr;
 * gfx.c's Venus probe calls it too.
 *
 * anv's own i915 contexts, VMs and DRM files, which a guest's Venus makes
 * and dom0's i915 charges to no cgroup, are held to a bound on dom0's
 * Venus path alone: intel_gem_count_on (mesa.patch) turns the count on
 * there, before any Vulkan call (doc/design-vmm-gfx.md, "Bounds").  The
 * gfx VM's anv runs on that VM's own kernel, and native context makes no
 * Vulkan call.
 */

#include "bin/vmm-gfx/gfx.h"
#include "lib/libsession/net_switch.h"	/* net_sock_ok */
#include "lib/libsession/session.h"	/* session_name_valid */
#include "vmm/virtio_mmio.h"		/* VGPU_CAPSET_* */

#include <sys/prctl.h>
#include <sys/socket.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vulkan/vulkan_core.h>
#include <vulkan/vk_icd.h>

#define USAGE	"usage: vmm-gfx -G nctx|venus -R fd [-F fd [-S | -I fd]] -n name"

void	intel_gem_count_on(void);

PFN_vkVoidFunction
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return (vk_icdGetInstanceProcAddr(instance, name));
}

/* -opt's descriptor, past the three standard ones; else it exits. */
static int
fd_arg(int opt, const char *arg)
{
	char	*end;
	long	 v;

	errno = 0;
	v = strtol(arg, &end, 10);
	if (errno != 0 || end == arg || *end != '\0' || v < 3 || v > INT_MAX)
		errx(1, "-%c %s: not a descriptor; %s", opt, arg, USAGE);
	return ((int)v);
}

int
main(int argc, char **argv)
{
	const char	*name = NULL, *path = NULL;
	uint64_t	 cookie[3];
	socklen_t	 len;
	uint32_t	 capset;
	int		 ch, fd = -1, ffd = -1, ifd = -1, slot = 0;

	while ((ch = getopt(argc, argv, "F:G:I:R:Sn:")) != -1) {
		switch (ch) {
		case 'F':
			ffd = fd_arg(ch, optarg);
			break;
		case 'G':
			path = optarg;
			break;
		case 'I':
			ifd = fd_arg(ch, optarg);
			break;
		case 'R':
			fd = fd_arg(ch, optarg);
			break;
		case 'S':
			slot = 1;
			break;
		case 'n':
			name = optarg;
			break;
		default:
			errx(1, USAGE);
		}
	}
	if (path == NULL || fd == -1 || name == NULL || optind != argc)
		errx(1, USAGE);
#ifdef GFXVM
	if (strcmp(path, "venus") != 0 || ffd != -1 || slot || ifd != -1)
		errx(1, "the gfx VM's vmm-gfx takes -G venus, and no -F, -S "
		    "or -I");
#endif
	if (slot && ffd == -1)
		errx(1, "-S needs -F: a slot's MAPX comes on its frame "
		    "channel");
	/*
	 * -I: the screen's vmm-gfx (doc/design-gfx-all-vm.md, decision 5),
	 * native context, its composited frames on -F, never a slot's.
	 */
	if (ifd != -1 && (ffd == -1 || slot || strcmp(path, "nctx") != 0))
		errx(1, "-I needs -G nctx and -F, and no -S");
	if (!session_name_valid(name))
		errx(1, "-n: not a session's name; %s", USAGE);
	/* The two 3D paths, by the word the VMM gets for each. */
	if (strcmp(path, "nctx") == 0)
		capset = VGPU_CAPSET_DRM;
	else if (strcmp(path, "venus") == 0)
		capset = VGPU_CAPSET_VENUS;
	else
		errx(1, "-G %s: not a 3D path; %s", path, USAGE);
#ifndef GFXVM
	if (capset == VGPU_CAPSET_VENUS)
		intel_gem_count_on();
#endif
	/* Its end takes no descriptor: none can come from the VMM. */
	if (!net_sock_ok(fd, 0))
		errx(1, "-R %d: not a connected SOCK_SEQPACKET end that takes "
		    "no descriptor", fd);
	/* Nor from the compositor: a descriptor goes one way, to it. */
	if (ffd != -1 && !net_sock_ok(ffd, 0))
		errx(1, "-F %d: not a connected SOCK_SEQPACKET end that takes "
		    "no descriptor", ffd);
	/* The import channel's end alone takes them, from swm-wl. */
	if (ifd != -1 && !net_sock_ok(ifd, 1))
		errx(1, "-I %d: not a connected SOCK_SEQPACKET end that takes "
		    "descriptors", ifd);
	/*
	 * Two sockets, not two numbers: on a copy of -R an EXPORT_REPLY
	 * would hand the VMM the guest's buffer.  The cookie names the
	 * socket, 64 bits the kernel never reuses (net_switch_port_add).  A
	 * cookie not read refuses too.
	 */
	len = sizeof(cookie[0]);
	if (ffd != -1 && (getsockopt(fd, SOL_SOCKET, SO_COOKIE, &cookie[0],
	    &len) != 0 || getsockopt(ffd, SOL_SOCKET, SO_COOKIE, &cookie[1],
	    &len) != 0 || cookie[0] == cookie[1]))
		errx(1, "-F %d: the socket of -R %d", ffd, fd);
	if (ifd != -1 && (getsockopt(ifd, SOL_SOCKET, SO_COOKIE, &cookie[2],
	    &len) != 0 || cookie[2] == cookie[0] || cookie[2] == cookie[1]))
		errx(1, "-I %d: the socket of -R %d or -F %d", ifd, fd, ffd);
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
		err(1, "PR_SET_DUMPABLE");
	/*
	 * A timer slack of 1 ns, here before the filter and before any
	 * thread, so every thread virglrenderer starts inherits it.
	 * Venus's ring threads poll the guest's ring with short sleeps
	 * (vkr_ring_relax in src/venus/vkr_ring.c: 10 us, doubled as the
	 * ring stays empty); Linux's default 50 us of slack makes each one
	 * late, the package sleeps deeper between them and the GPU clocks
	 * lower.  QEMU sets the same 1 ns for itself and its render server
	 * (init_clocks in util/qemu-timer.c).
	 */
	if (prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0) != 0)
		err(1, "PR_SET_TIMERSLACK");
#ifndef GFXVM
	gfx_set_slot(slot);
	gfx_set_screen(ifd);
#endif
	return (gfx_serve(fd, ffd, capset, name));
}
