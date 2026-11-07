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


#ifndef _GUEST_NV_H_
#define _GUEST_NV_H_

#include <sys/types.h>

/*
 * The compositor on NVIDIA's stack, for a VM with a whole NVIDIA GPU
 * (step 21, doc/design-vfio-copyout.md, decision 1): NVIDIA's
 * user libraries are glibc's, which the static agent cannot load, so
 * the archive the VMM gives (gpu-fw, beside the firmware) carries the
 * compositor built a second time, dynamic, for glibc.  PID 1 holds it
 * across the root switch, checks that the root's NVIDIA libraries and
 * the firmware are the kernel driver's version, makes the driver's
 * device files for the session's user, and execs it as the compositor;
 * else the agent itself, which finds no driver it knows and draws with
 * pixman.  Everything is by descriptor, so a test runs it on fakes.
 */

/* The compositor's file in the initramfs, and the compute proof's. */
#define GNV_COMPOSITOR	"gpu-compositor/scrotwmd"
#define GNV_PROBE	"gpu-compositor/gpu-probe"

/* What PID 1 reads of the driver, under /proc. */
#define GNV_VERSION	"driver/nvidia/version"
#define GNV_GPUS	"driver/nvidia/gpus"
#define GNV_DEVICES	"devices"

/* Where the root's libraries and the firmware are looked for. */
#define GNV_EGL		"usr/lib/libEGL_nvidia.so."
#define GNV_FIRMWARE	"lib/firmware/nvidia/"
#define GNV_NVK		"usr/share/vulkan/icd.d/nouveau_icd.x86_64.json"
#define GNV_PCI		"bus/pci/devices"

/* The longest version, the most GPUs, and the longest line said. */
#define GNV_VERSION_MAX	32
#define GNV_GPUS_MAX	8
#define GNV_LINE	192

/*
 * The driver's character devices: the control, modeset, each GPU's;
 * for computing, uvm's two (nvidia-uvm, nvidia-uvm-tools), their major
 * uvm's own.
 */
#define GNV_CTL_MINOR		255
#define GNV_MODESET_MINOR	254
#define GNV_UVM_MINOR		0
#define GNV_UVM_TOOLS_MINOR	1
#define GNV_NODES_MAX		(4 + GNV_GPUS_MAX)

struct gnv_node {
	char		name[24];	/* under /dev: nvidia-uvm-tools the longest */
	unsigned int	major;
	unsigned int	minor;
};

/*
 * Before the root switch: GNV_COMPOSITOR in oldroot opened, by no link,
 * when it is a regular file.  -1 when there is none, said nothing; or
 * when it is not a regular file, said.
 */
int	gnv_take(int oldroot);

/*
 * The same for GNV_PROBE, the compute proof (doc/design-gpu-compute.md,
 * decision 4), taken in a compute session alone.
 */
int	gnv_probe_take(int oldroot);

/*
 * The kernel driver's version, read from proc's GNV_VERSION into ver;
 * then the root's GNV_EGL<version>, a regular file looked up under the
 * root by no link at all.  0 when they agree, the version in ver; -1
 * with one line said: the root has not NVIDIA's stack, and the GPU is
 * nouveau's.
 */
int	gnv_libs(int proc, int root, char *ver, size_t len);

/*
 * gnv_libs, then the root's GNV_FIRMWARE<version>, a directory looked
 * up under the root (the firmware PID 1 bound there).  0, or -1 with
 * one line said.
 */
int	gnv_check(int proc, int root, char *ver, size_t len);

/*
 * The NVIDIA libraries the compositor, pid under proc, has mapped
 * (/proc/<pid>/maps), each said once with its size under root: what a
 * warm of them would read, measured, not guessed.  The count, or -1
 * said.
 */
int	gnv_maps(int proc, int root, pid_t pid);

/* The root's NVK, Mesa's Vulkan on nouveau: 0, or -1 with one line said. */
int	gnv_nvk(int root);

/*
 * Every NVIDIA display device under sys moved to nouveau: override,
 * unbind, probe.  The probe asks for the firmware, so this comes when
 * the root is the root and no bind hides its /lib/firmware.  0 when
 * nouveau holds each; -1 with one line said.
 */
int	gnv_nouveau(int sys);

/*
 * The compositor gnv, run by the root's own loader to list its
 * libraries and not to start: 0 when the loader finds every one; -1,
 * the first missing said in one line.  A compositor that cannot load
 * ends with 127 and the VM reboots, so this comes before the fork.
 */
int	gnv_loads(int gnv);

/*
 * The driver's device files, from proc: the major of the character
 * device "nvidia" in GNV_DEVICES, and one node for each GPU under
 * GNV_GPUS, minor 0 up, beside the control and modeset nodes; with
 * compute, uvm's two after them, the major of "nvidia-uvm", or, with no
 * such device (the module not in), one line said and none.  The count
 * into nodes, or -1 with one line said.
 */
int	gnv_devices(int proc, struct gnv_node *nodes, size_t max, int compute);

/* How many of n nodes are uvm's. */
int	gnv_uvm_nodes(const struct gnv_node *nodes, int n);

/*
 * Each of the n nodes made under dev, a character device of its major
 * and minor, 0600, the user's: one already there is kept when it is
 * that device, and given to the user.  0, or -1 with one line said.
 */
int	gnv_nodes(int dev, const struct gnv_node *nodes, int n, uid_t uid,
	    gid_t gid);

#endif /* _GUEST_NV_H_ */
