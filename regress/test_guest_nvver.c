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
 * test_guest_nvver -- PID 1's part of NVIDIA's stack (guest_nv.c,
 * doc/design-vfio-copyout.md) on fakes in a temporary directory:
 * a proc with the driver's version, devices and GPUs; roots with and
 * without NVIDIA's libraries and the firmware.  The compositor taken
 * only as a regular file; the version found, the library of another
 * version, the library behind a link, the firmware missing, no driver:
 * each with its one line; the device files from the major in devices,
 * one for each GPU beside the control and modeset nodes; and, as root,
 * those made as character devices, 0600, the user's, one already there
 * kept, another device refused.  The compositor's libraries: this test
 * loads, and its copy that needs a library no root has does not, with
 * its one line.  nouveau: a root without NVIDIA's libraries and with
 * NVK; the GPU moved to it in a fake sysfs, the order of the writes, one
 * already there left alone, a card that does not take it said, another
 * vendor's device not touched.
 */

#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/guest_nv.h"
#include "lib/libcompat/strl.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VER	"595.112.07"

static char	said[4096], top[64];

void
guest_say(const char *s)
{
	(void)strlcat(said, s, sizeof(said));
}

static int
lines(void)
{
	const char	*p;
	int		 n = 0;

	for (p = said; *p != '\0'; p++)
		if (*p == '\n')
			n++;
	return (n);
}

/* A file under top, its directories made, holding text. */
static void
put(const char *rel, const char *text)
{
	char	path[256], *s;
	FILE	*f;

	(void)snprintf(path, sizeof(path), "%s/%s", top, rel);
	for (s = path + strlen(top) + 1; (s = strchr(s, '/')) != NULL; s++) {
		*s = '\0';
		(void)mkdir(path, 0755);
		*s = '/';
	}
	if ((f = fopen(path, "w")) == NULL) {
		printf("  FAIL: %s: %s\n", path, strerror(errno));
		exit(1);
	}
	(void)fputs(text, f);
	(void)fclose(f);
}

static void
mk(const char *rel)
{
	char	path[256];

	(void)snprintf(path, sizeof(path), "%s/%s", top, rel);
	(void)mkdir(path, 0755);
}

static int
dir(const char *rel)
{
	char	path[256];

	(void)snprintf(path, sizeof(path), "%s/%s", top, rel);
	return (open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
}

static void
take(void)
{
	char	p[256];
	int	old, fd;

	mk("old");
	old = dir("old");
	said[0] = '\0';
	tally_check(gnv_take(old) == -1 && said[0] == '\0',
	    "take: no compositor: none, nothing said");
	mk("old/gpu-compositor");
	mk("old/gpu-compositor/scrotwmd");
	said[0] = '\0';
	tally_check(gnv_take(old) == -1 && lines() == 1,
	    "take: a directory in its place: none, one line");
	(void)snprintf(p, sizeof(p), "%s/old/gpu-compositor/scrotwmd", top);
	(void)rmdir(p);
	put("old/gpu-compositor/scrotwmd", "ELF");
	said[0] = '\0';
	fd = gnv_take(old);
	tally_check(fd >= 0 && said[0] == '\0', "take: the compositor held");
	if (fd >= 0)
		(void)close(fd);
	said[0] = '\0';
	tally_check(gnv_probe_take(old) == -1 && said[0] == '\0',
	    "take: no compute proof: none, nothing said");
	(void)snprintf(p, sizeof(p), "%s/old/gpu-compositor/gpu-probe", top);
	(void)symlink("scrotwmd", p);
	said[0] = '\0';
	tally_check(gnv_probe_take(old) == -1 && lines() == 1,
	    "take: a link in the proof's place: none, one line");
	(void)unlink(p);
	put("old/gpu-compositor/gpu-probe", "ELF");
	said[0] = '\0';
	fd = gnv_probe_take(old);
	tally_check(fd >= 0 && said[0] == '\0', "take: the compute proof held");
	if (fd >= 0)
		(void)close(fd);
	(void)close(old);
}

static void
versions(void)
{
	char	ver[GNV_VERSION_MAX], p[256], q[256];
	int	proc, root;

	put("proc/driver/nvidia/version", "NVRM version: NVIDIA UNIX Open "
	    "Kernel Module for x86_64  " VER "  Release Build  (swm@scrotwmos)"
	    "  Thu Jan  1 00:00:00 UTC 1970\nGCC version:  gcc version "
	    "14.2.1 20250405 (GCC)\n");
	put("root/usr/lib/libEGL_nvidia.so." VER, "ELF");
	mk("root/lib");
	mk("root/lib/firmware");
	mk("root/lib/firmware/nvidia");
	mk("root/lib/firmware/nvidia/" VER);
	proc = dir("proc");
	root = dir("root");
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == 0 &&
	    strcmp(ver, VER) == 0 && said[0] == '\0',
	    "check: the driver, the libraries and the firmware one version");

	(void)snprintf(p, sizeof(p), "%s/root/lib/firmware/nvidia/" VER, top);
	(void)rmdir(p);
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1 &&
	    strstr(said, "no firmware of the driver's version") != NULL,
	    "check: the firmware missing: refused, one line");
	mk("root/lib/firmware/nvidia/" VER);

	(void)snprintf(p, sizeof(p), "%s/root/usr/lib/libEGL_nvidia.so." VER,
	    top);
	(void)unlink(p);
	put("root/usr/lib/libEGL_nvidia.so.580.1.1", "ELF");
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1 &&
	    strstr(said, "not the driver's") != NULL,
	    "check: the libraries of another version: refused, one line");

	/* The library a link: looked up by no link, refused. */
	(void)symlink("libEGL_nvidia.so.580.1.1", p);
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1 &&
	    strstr(said, "not the driver's") != NULL,
	    "check: the library behind a link: refused, one line");
	(void)unlink(p);
	put("root/usr/lib/libEGL_nvidia.so." VER, "ELF");

	/* usr a link to elsewhere in the root: by no link at all. */
	(void)snprintf(p, sizeof(p), "%s/root/usr", top);
	(void)snprintf(q, sizeof(q), "%s/root/realusr", top);
	(void)rename(p, q);
	(void)symlink("realusr", p);
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1,
	    "check: a link on the library's path: refused, one line");
	(void)unlink(p);
	(void)rename(q, p);

	(void)snprintf(p, sizeof(p), "%s/proc/driver/nvidia/version", top);
	(void)unlink(p);
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1 &&
	    strstr(said, "no NVIDIA driver") != NULL,
	    "check: no driver: refused, one line");
	put("proc/driver/nvidia/version", "NVRM version:\r\v\f 1.2.3x\r\n");
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1,
	    "check: odd whitespace and no version: refused, no loop");
	put("proc/driver/nvidia/version", "NVRM version: no number here\n");
	said[0] = '\0';
	tally_check(gnv_check(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1 &&
	    strstr(said, "version unreadable") != NULL,
	    "check: a version line with no version: refused, one line");
	(void)close(proc);
	(void)close(root);
}

static void
devices(void)
{
	struct gnv_node	nodes[GNV_NODES_MAX];
	struct stat	st;
	char		p[256];
	int		proc, n, dev;

	put("proc/devices", "Character devices:\n  1 mem\n195 nvidia-modeset\n"
	    "195 nvidia\n195 nvidiactl\n235 nvidia-nvlink\n\nBlock devices:\n"
	    "  7 nvidia\n");
	mk("proc/driver/nvidia/gpus");
	proc = dir("proc");
	said[0] = '\0';
	tally_check(gnv_devices(proc, nodes, GNV_NODES_MAX, 0) == -1 &&
	    lines() == 1,
	    "devices: no GPU listed: refused, one line");
	mk("proc/driver/nvidia/gpus/0000:00:02.0");
	said[0] = '\0';
	n = gnv_devices(proc, nodes, GNV_NODES_MAX, 0);
	tally_check(n == 3 && strcmp(nodes[0].name, "nvidiactl") == 0 &&
	    nodes[0].major == 195 && nodes[0].minor == 255 &&
	    strcmp(nodes[1].name, "nvidia-modeset") == 0 &&
	    nodes[1].minor == 254 && strcmp(nodes[2].name, "nvidia0") == 0 &&
	    nodes[2].major == 195 && nodes[2].minor == 0 && said[0] == '\0',
	    "devices: the control, modeset and one GPU's, major 195");
	said[0] = '\0';
	tally_check(gnv_devices(proc, nodes, GNV_NODES_MAX, 1) == 3 &&
	    lines() == 1 && strstr(said, "no uvm device files") != NULL &&
	    gnv_uvm_nodes(nodes, 3) == 0,
	    "devices: compute with no nvidia-uvm device: the three, one line");
	put("proc/devices", "Character devices:\n  1 mem\n195 nvidia-modeset\n"
	    "195 nvidia\n195 nvidiactl\n235 nvidia-nvlink\n510 nvidia-uvm\n"
	    "\nBlock devices:\n  7 nvidia\n");
	said[0] = '\0';
	n = gnv_devices(proc, nodes, GNV_NODES_MAX, 1);
	tally_check(n == 5 && strcmp(nodes[3].name, "nvidia-uvm") == 0 &&
	    nodes[3].major == 510 && nodes[3].minor == 0 &&
	    strcmp(nodes[4].name, "nvidia-uvm-tools") == 0 &&
	    nodes[4].major == 510 && nodes[4].minor == 1 &&
	    gnv_uvm_nodes(nodes, n) == 2 && said[0] == '\0',
	    "devices: compute: uvm's two after them, major 510, minors 0 and 1");
	n = gnv_devices(proc, nodes, GNV_NODES_MAX, 0);
	put("proc/devices", "Character devices:\n  1 mem\n\nBlock devices:\n"
	    "195 nvidia\n");
	said[0] = '\0';
	tally_check(gnv_devices(proc, nodes, GNV_NODES_MAX, 0) == -1 &&
	    lines() == 1,
	    "devices: nvidia only a block device's name: refused, one line");
	(void)close(proc);

	if (geteuid() != 0) {
		tally_skip_note(3, "the nodes made: mknod needs root");
		return;
	}
	mk("dev");
	dev = dir("dev");
	said[0] = '\0';
	tally_check(gnv_nodes(dev, nodes, n, 1000, 1000) == 0 &&
	    gnv_nodes(dev, nodes, n, 1000, 1000) == 0,
	    "nodes: made, and kept when made again");
	(void)snprintf(p, sizeof(p), "%s/dev/nvidia0", top);
	tally_check(stat(p, &st) == 0 && S_ISCHR(st.st_mode) &&
	    st.st_rdev == makedev(195, 0) && (st.st_mode & 07777) == 0600 &&
	    st.st_uid == 1000 && st.st_gid == 1000,
	    "nodes: nvidia0 is 195,0, 0600, the user's");
	(void)unlink(p);
	(void)mknod(p, S_IFCHR | 0666, makedev(1, 3));
	said[0] = '\0';
	tally_check(gnv_nodes(dev, nodes, n, 1000, 1000) == -1 && lines() == 1,
	    "nodes: another device in the name's place: refused, one line");
	(void)close(dev);
}

/* rel's text under top, or "" . */
static const char *
got(const char *rel)
{
	static char	b[64];
	char		path[256];
	ssize_t		n;
	int		fd;

	b[0] = '\0';
	(void)snprintf(path, sizeof(path), "%s/%s", top, rel);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
		return (b);
	n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	b[n > 0 ? n : 0] = '\0';
	return (b);
}

/* A device of the fake sysfs, on driver drv ("" for none). */
static void
pcidev(const char *addr, const char *vendor, const char *class,
    const char *drv)
{
	char	rel[128], to[128], path[256];

	(void)snprintf(rel, sizeof(rel), "s/bus/pci/devices/%s/vendor", addr);
	put(rel, vendor);
	(void)snprintf(rel, sizeof(rel), "s/bus/pci/devices/%s/class", addr);
	put(rel, class);
	(void)snprintf(rel, sizeof(rel), "s/bus/pci/devices/%s/driver_override",
	    addr);
	put(rel, "");
	(void)snprintf(path, sizeof(path), "%s/s/bus/pci/devices/%s/driver",
	    top, addr);
	(void)unlink(path);
	(void)snprintf(to, sizeof(to), "../../../drivers/%s", drv);
	if (drv[0] != '\0' && symlink(to, path) != 0)
		printf("  FAIL: symlink %s\n", path);
}

static void
nouveau(void)
{
	char	ver[GNV_VERSION_MAX];
	int	proc, root, sys;

	printf("nouveau\n");
	put("proc2/" GNV_VERSION, "NVRM version: NVIDIA UNIX Open Kernel "
	    "Module for x86_64  " VER "  Release Build\n");
	mk("root2");
	proc = dir("proc2");
	root = dir("root2");
	said[0] = '\0';
	tally_check(gnv_libs(proc, root, ver, sizeof(ver)) == -1 &&
	    lines() == 1,
	    "a root without NVIDIA's libraries has not the stack");
	said[0] = '\0';
	tally_check(gnv_nvk(root) == -1 && lines() == 1 &&
	    strstr(said, GNV_NVK) != NULL, "no NVK: said");
	put("root2/" GNV_NVK, "{}");
	said[0] = '\0';
	tally_check(gnv_nvk(root) == 0 && said[0] == '\0', "NVK found");

	put("s/bus/pci/drivers/nvidia/unbind", "");
	put("s/bus/pci/drivers_probe", "");
	pcidev("0000:00:01.0", "0x8086", "0x030000", "");
	pcidev("0000:00:02.0", "0x10de", "0x030200", "nouveau");
	sys = dir("s");
	said[0] = '\0';
	tally_check(gnv_nouveau(sys) == 0 && said[0] == '\0' &&
	    got("s/bus/pci/drivers_probe")[0] == '\0' &&
	    got("s/bus/pci/devices/0000:00:01.0/driver_override")[0] == '\0',
	    "on nouveau already: nothing written, another vendor's untouched");

	pcidev("0000:00:02.0", "0x10de", "0x030200", "nvidia");
	said[0] = '\0';
	tally_check(gnv_nouveau(sys) == -1 && lines() == 1 &&
	    strstr(said, "0000:00:02.0") != NULL,
	    "a GPU that stays on nvidia: said");
	tally_check(strcmp(
	    got("s/bus/pci/devices/0000:00:02.0/driver_override"),
	    "nouveau") == 0, "its override is nouveau");
	tally_check(strcmp(got("s/bus/pci/drivers/nvidia/unbind"),
	    "0000:00:02.0") ==
	    0, "it was unbound from nvidia");
	tally_check(strcmp(got("s/bus/pci/drivers_probe"), "0000:00:02.0") == 0,
	    "and probed");

	pcidev("0000:00:02.0", "0x1002", "0x030000", "amdgpu");
	said[0] = '\0';
	tally_check(gnv_nouveau(sys) == -1 && lines() == 1,
	    "no NVIDIA GPU: said");
	(void)close(sys);
	(void)close(proc);
	(void)close(root);
}

/* This test's bytes in a file of top's, with library's name changed. */
/*
 * The compositor's NVIDIA libraries out of its maps, each once, sized
 * under the root given, never the host's: eglcore 3 KiB in it,
 * libEGL_nvidia not there.
 */
static void
maps(void)
{
	char	big[3 * 1024 + 1];
	int	proc, root, n;

	memset(big, 'x', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	put("mapsroot/usr/lib/libnvidia-eglcore.so." VER, big);
	root = dir("mapsroot");
	put("maps/123/maps",
	    "7f00-7f10 r--p 00000000 fd:00 1 /usr/lib/libc.so.6\n"
	    "7f10-7f20 r-xp 00001000 fd:00 1 /usr/lib/libc.so.6\n"
	    "7f20-7f30 r--p 00000000 fd:00 2 /usr/lib/libEGL_nvidia.so." VER "\n"
	    "7f30-7f40 r-xp 00010000 fd:00 2 /usr/lib/libEGL_nvidia.so." VER "\n"
	    "7f40-7f50 rw-p 00000000 00:00 0 \n"
	    "7f50-7f60 r--p 00000000 fd:00 3 /usr/lib/libnvidia-eglcore.so." VER "\n"
	    "7f60-7f70 rw-p 00000000 00:00 0 [heap]\n");
	proc = dir("maps");
	said[0] = '\0';
	n = gnv_maps(proc, root, 123);
	tally_check(n == 2 && lines() == 2 &&
	    strstr(said, "gpu: the compositor maps /usr/lib/libEGL_nvidia.so."
	    VER ", -1 KiB\n") != NULL &&
	    strstr(said, "gpu: the compositor maps /usr/lib/libnvidia-eglcore"
	    ".so." VER ", 3 KiB\n") != NULL,
	    "maps: the two NVIDIA libraries said once each, sized in the root "
	    "given, libc not (%d)", n);
	said[0] = '\0';
	n = gnv_maps(proc, root, 124);
	tally_check(n == -1 && lines() == 1 &&
	    strstr(said, "the compositor's maps unread") != NULL,
	    "maps: no such pid: -1, said (%d)", n);
	(void)close(proc);
	(void)close(root);
}

static int
copy_needing(const char *name)
{
	static char	 b[8 * 1024 * 1024];
	char		 path[128], *at;
	const char	 lib[] = "libc.so.6";
	ssize_t		 n;
	int		 fd;

	if ((fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	n = read(fd, b, sizeof(b));
	(void)close(fd);
	if (n <= 0 || n == (ssize_t)sizeof(b) ||
	    (at = memmem(b, (size_t)n, lib, sizeof(lib))) == NULL)
		return (-1);
	memcpy(at, name, sizeof(lib));
	(void)snprintf(path, sizeof(path), "%s/compositor", top);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755)) == -1)
		return (-1);
	if (write(fd, b, (size_t)n) != n) {
		(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	return (open(path, O_RDONLY | O_CLOEXEC));
}

static void
loads(void)
{
	int	fd;

	printf("the compositor's libraries\n");
	fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
	said[0] = '\0';
	tally_check(gnv_loads(fd) == 0 && said[0] == '\0',
	    "a compositor whose libraries are there loads, nothing said");
	(void)close(fd);
	fd = copy_needing("libq.so.6");
	tally_check(fd >= 0, "a copy that needs a library no root has");
	said[0] = '\0';
	tally_check(gnv_loads(fd) == -1 && lines() == 1 &&
	    strstr(said, "libq.so.6") != NULL,
	    "one that needs a missing library does not, and names it");
	(void)close(fd);
}

int
main(void)
{
	char	cmd[128];

	tally_plan(36);
	printf("=== test_guest_nvver ===\n");
	(void)snprintf(top, sizeof(top), "%s/swmnv.XXXXXX",
	    getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
	if (mkdtemp(top) == NULL) {
		printf("  FAIL: no temporary directory\n");
		return (1);
	}
	take();
	versions();
	devices();
	loads();
	maps();
	nouveau();
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", top);
	(void)system(cmd);
	return (tally_done());
}
