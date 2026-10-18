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
 *	vmm-gfx -G nctx|venus -R fd -n name
 *
 * -G is the one path, the word the VMM gets; -R the socket to the VMM,
 * a connected SOCK_SEQPACKET end that takes no descriptor; -n the
 * session's name, for the log lines alone.  There is no other option:
 * every bound is a constant or the VM's own (decision 6).  The server is
 * gfx.c; it ends when the VMM hangs up, 0, or breaks the protocol, 1.
 *
 * anv is found without a Vulkan loader: vkr asks for
 * vkGetInstanceProcAddr by name (its src/venus/vkr_library.h, built
 * without vulkan-dload), and that is anv's own vk_icdGetInstanceProcAddr;
 * gfx.c's Venus probe calls it too.
 */

#include "bin/vmm-gfx/gfx.h"
#include "lib/libsession/net_switch.h"	/* net_sock_ok */
#include "lib/libsession/session.h"	/* session_name_valid */
#include "vmm/virtio_mmio.h"		/* VGPU_CAPSET_* */

#include <sys/prctl.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vulkan/vulkan_core.h>
#include <vulkan/vk_icd.h>

#define USAGE	"usage: vmm-gfx -G nctx|venus -R fd -n name"

PFN_vkVoidFunction
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return (vk_icdGetInstanceProcAddr(instance, name));
}

int
main(int argc, char **argv)
{
	const char	*name = NULL, *path = NULL;
	char		*end;
	long		 v;
	uint32_t	 capset;
	int		 ch, fd = -1;

	while ((ch = getopt(argc, argv, "G:R:n:")) != -1) {
		switch (ch) {
		case 'G':
			path = optarg;
			break;
		case 'R':
			errno = 0;
			v = strtol(optarg, &end, 10);
			if (errno != 0 || end == optarg || *end != '\0' ||
			    v < 3 || v > INT_MAX)
				errx(1, "-R %s: not a descriptor; %s", optarg,
				    USAGE);
			fd = (int)v;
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
	if (!session_name_valid(name))
		errx(1, "-n: not a session's name; %s", USAGE);
	/* The two 3D paths, by the word the VMM gets for each. */
	if (strcmp(path, "nctx") == 0)
		capset = VGPU_CAPSET_DRM;
	else if (strcmp(path, "venus") == 0)
		capset = VGPU_CAPSET_VENUS;
	else
		errx(1, "-G %s: not a 3D path; %s", path, USAGE);
	/* Its end takes no descriptor: none can come from the VMM. */
	if (!net_sock_ok(fd, 0))
		errx(1, "-R %d: not a connected SOCK_SEQPACKET end that takes "
		    "no descriptor", fd);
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
	return (gfx_serve(fd, capset, name));
}
