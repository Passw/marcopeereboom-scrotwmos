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

#ifndef _SESSION_H_
#define _SESSION_H_

/*
 * session — namespace-based session isolation (Linux only).
 *
 * Launches a process inside a mount/PID/UTS/net namespace with a
 * rootfs.  Two exec modes:
 *
 *   Bus mode (default): execs daemon_path with "-f <bus_fd>",
 *   minimal envp.  Used for scrotwmd.
 *
 *   Custom mode (argv != NULL): execs daemon_path with the
 *   caller's argv/envp.  Used for Wayland clients (foot, etc.).
 *   The bus socketpair is still created for lifetime management.
 *
 * The caller must have CAP_SYS_ADMIN or be running as root.
 */

#include <sys/types.h>
#include <stddef.h>
#include <signal.h>	/* sig_atomic_t */
#include <stdint.h>
#include <string.h>	/* strlen */

#include "lib/libsession/session_uid.h"	/* SESSION_SHARE_PEERS_MAX */
#include "lib/libcompat/rw.h"	/* read_exact, write_exact */

/*
 * Where a session's network comes from, the monitor's to pick.  0 is
 * invalid (catches uninitialized).  The compositor asks only none or
 * nat, from its reach (session_reach_net); the monitor turns nat into
 * a path (net_trunk_nat_path).
 */
#define SESSION_NET_NONE	1	/* new net namespace, 127.0.0.1 alone */
#define SESSION_NET_HOST	2	/* host network, rescue's alone */
#define SESSION_NET_NAT		3	/* routed, isolated + NAT'd: a VM's tap,
					 * a byol container's veth */
#define SESSION_NET_SWITCH	4	/* switch port; net VM routes (VM) */
#define SESSION_NET_TRUNK	5	/* the net VM's trunk (-T): the monitor's
					 * own, never a config's */

/*
 * The trunk's session name: outside the name grammar, so no compositor
 * CREATE or DESTROY names it and no session shares its cgroup.
 */
#define NET_TRUNK_NAME		"net.trunk"
/*
 * A NIC measure's scratch VM's: outside the grammar as the trunk's, and
 * not the trunk's, so the trunk runs beside it, its cgroup apart.
 */
#define NET_NICM_NAME		"net.nicm"
/*
 * ttvm's: its name, outside the wire's grammar as the trunk's, its RAM,
 * its VMM's own over it, and its weight: a copy waits on the worlds.
 */
#define TTVM_NAME		"tt.vm"
#define TTVM_RAM		(512ULL << 20)
#define TTVM_VMM_MEM		(64ULL << 20)
#define TTVM_CPU_WEIGHT	50
/*
 * The device VM's: its name, outside the wire's grammar as the trunk's, its
 * RAM (the kernel, its USB stack and the classes it carries, pinned whole by
 * VFIO), and its VMM's own over it.
 */
#define DEVVM_NAME		"dev.vm"
#define DEVVM_RAM		(384ULL << 20)
#define DEVVM_VMM_MEM		(64ULL << 20)
/*
 * A disk VM's: its name, DISKVM_NAME and its slot ("disk.vm0" to
 * "disk.vm15"), refused to any session; its RAM (the kernel, the
 * initramfs and the disk's file system's cache), and its VMM's own over
 * it, the relay's two buffers in it.
 */
#define DISKVM_NAME		"disk.vm"
#define DISKVM_NAME_MAX		(sizeof(DISKVM_NAME) + 2)
#define DISKVM_RAM		(256ULL << 20)
#define DISKVM_VMM_MEM		(96ULL << 20)
/*
 * The gfx VM's: its VMM's name, outside the wire's grammar as the
 * trunk's; and its slots' vmm-gfx, "gfxvm-slot1" to "gfxvm-slot4", inside
 * it, as vmm-gfx's -n takes only a session's name, and refused to any
 * session (session_config_validate).  Each a cgroup of the role's own
 * parent.
 */
#define GFXVM_NAME		"gfx.vm"
#define GFXVM_SLOT_NAME		"gfxvm-slot"
/*
 * The screen VM's: its VMM's name, outside the wire's grammar as the
 * trunk's; and its vmm-gfx's, inside it, as vmm-gfx's -n takes only a
 * session's name, and refused to any session (session_config_validate).
 * Each a cgroup of its kind's root, as a VM's and its vmm-gfx's are.
 */
#define SCREEN_NAME		"screen.vm"
#define SCREEN_GFX_NAME		"screen-gfx"

/*
 * A VM's NIC modes, the monitor giving the VMM its -n (or the trunk's
 * -T) fd: the config word of each, for a message -- "trunk" is no config
 * word, the monitor's alone; NULL for any other mode.
 */
static inline const char *
session_net_nic_name(int net)
{
	switch (net) {
	case SESSION_NET_NAT:
		return ("nat");
	case SESSION_NET_SWITCH:
		return ("switch");
	case SESSION_NET_TRUNK:
		return ("trunk");
	default:
		return (NULL);
	}
}

/* Whether net is a VM NIC mode: one list, the names above. */
static inline int
session_net_vm_nic(int net)
{
	return (session_net_nic_name(net) != NULL);
}

/*
 * What a session reaches: session_net's word, the compositor's to send.  The
 * LAN is 10/8, 172.16/12, 192.168/16, 169.254/16 and the uplink's own subnet.
 * 0 is invalid.
 */
#define SESSION_REACH_NONE	1	/* no network */
#define SESSION_REACH_GUEST	2	/* the internet, not the LAN */
#define SESSION_REACH_LAN	3	/* the LAN, not the internet */
#define SESSION_REACH_FULL	4	/* both */

/* A reach's config word, for a message; NULL for no reach. */
static inline const char *
session_reach_name(int reach)
{
	switch (reach) {
	case SESSION_REACH_NONE:
		return ("none");
	case SESSION_REACH_GUEST:
		return ("guest");
	case SESSION_REACH_LAN:
		return ("lan");
	case SESSION_REACH_FULL:
		return ("full");
	default:
		return (NULL);
	}
}

/*
 * A disposable's reach: its own, cut to its starter's, which hands it
 * data (no more network than the data's source).  The internet alone
 * (guest) and the LAN alone (lan) share nothing: either cut by the
 * other is none.  Any value not a reach is none.
 */
static inline int
session_reach_cap(int own, int starter)
{
	if (own < SESSION_REACH_NONE || own > SESSION_REACH_FULL ||
	    starter < SESSION_REACH_NONE || starter > SESSION_REACH_FULL)
		return (SESSION_REACH_NONE);
	if (starter == SESSION_REACH_FULL || own == starter)
		return (own);
	if (own == SESSION_REACH_FULL)
		return (starter);
	return (SESSION_REACH_NONE);
}

/* The net a reach asks of the monitor: none, or nat; -1 for no reach. */
static inline int
session_reach_net(int reach)
{
	if (reach == SESSION_REACH_NONE)
		return (SESSION_NET_NONE);
	if (reach == SESSION_REACH_GUEST || reach == SESSION_REACH_LAN ||
	    reach == SESSION_REACH_FULL)
		return (SESSION_NET_NAT);
	return (-1);
}

/* Seccomp-BPF syscall filter policy.  0 = no filtering. */
#define SESSION_SECCOMP_NONE	0	/* no seccomp filter */
#define SESSION_SECCOMP_BASIC	1	/* role-based allowlists */

/*
 * What the session runs.  A daemon and a container both get the
 * namespace jail (unshare, pivot_root, PID 1 reaper); a container is
 * the isolated one, so the monitor requires it a session_uid, where a
 * plain daemon may run without one.  A VM is one host process whose
 * isolation IS the VM: no namespaces, no reaper — identity, cgroup, fd
 * hygiene, parent-death signal, exec swm-vmm -f <fd>.  The kind is what
 * lets the monitor tell an isolated session from a bare one, so it
 * crosses the wire; every non-VM branch treats a container as a daemon.
 */
#define SESSION_KIND_DAEMON	0
#define SESSION_KIND_VM		1
#define SESSION_KIND_CONTAINER	2
/*
 * A VM's vmm-gfx: the monitor's alone, never a config's or the
 * wire's.  A VM's jail -- its namespaces, no PID 1 -- with the
 * display GPU's render node and a sysfs subset in its empty root
 * (setup_gfx_root), its own uid below the floor, an empty
 * environment, and its cgroup under SESSION_CGROUP_GFX_ROOT.
 */
#define SESSION_KIND_GFX	3

/*
 * Session class (the tier).  Default is an ordinary session; a template
 * updates a shared disk image under the monitor's one-writer lock and a
 * crash-dirty marker.  Crosses the wire so the monitor, the authority,
 * decides.  A disposable is started on demand and used once; its uid is
 * the monitor's (SESSION_DISP_UID).  The other tiers (pet, native) are
 * not built yet.
 */
#define SESSION_CLASS_NONE	0
#define SESSION_CLASS_TEMPLATE	1
#define SESSION_CLASS_DISPOSABLE	2

/*
 * What a VM takes a held GPU for (session_gpu): none, its desktop, or
 * that and computing (uvm and its nodes).
 */
#define SESSION_GPU_NONE	0
#define SESSION_GPU_GRAPHICS	1
#define SESSION_GPU_COMPUTE	2

/* Mount flags.  0 is invalid (catches uninitialized). */
#define SESSION_MOUNT_RW	1
#define SESSION_MOUNT_RO	2

/* Limits. */
#define SESSION_NAME_MAX	64
#define SESSION_PATH_MAX	1024
#define SESSION_MOUNTS_MAX	32
#define SESSION_ENV_MAX		32
/* A container's SHELL when its config sets none (child_build_envp). */
#define SESSION_DEFAULT_SHELL	"/bin/bash"
/*
 * A container's LANG when its config sets none (child_build_envp).
 * C.UTF-8 is the one UTF-8 locale every rootfs has with nothing
 * generated (glibc builds it in, musl has no other), and the one a VM
 * volume gets when nothing asks for another (make volume).
 */
#define SESSION_DEFAULT_LANG	"C.UTF-8"
/* A child's envp: the caller's entries, PATH, XDG, SHELL, LANG, HOME, NULL. */
#define SESSION_ENVP_MAX	(SESSION_ENV_MAX + 6)
#define SESSION_HASH_MAX	65	/* sha256: 64 hex digits and a NUL */

/*
 * The one session-name rule: 1 to SESSION_NAME_MAX - 1 bytes of
 * [A-Za-z0-9_-].  The root monitor enforces it on every request
 * (privsep.c), because a name is a cgroup directory.  No '.', '/',
 * control or high byte, so no traversal and no dotfile.  (An image is
 * keyed by its own label, session_image_label_valid below, not by this
 * name.)  1 if valid.
 */
static inline int
session_name_valid(const char *name)
{
	size_t	n;
	char	c;

	if (name == NULL)
		return (0);
	for (n = 0; (c = name[n]) != '\0'; n++) {
		if (n >= SESSION_NAME_MAX - 1)
			return (0);
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '_' || c == '-'))
			return (0);
	}
	return (n > 0);
}
/*
 * The one root-only directory encrypted session images live under.  The
 * monitor opens an image with openat2 RESOLVE_BENEATH under this dir, so a
 * compromised compositor cannot name an arbitrary root-owned file and turn the
 * VM-disk/dm-crypt path into an arbitrary-file read primitive.  CONTRACT for
 * the swmdata unlock/installer: mount the per-appliance image store here (it is
 * on the FDE swmdata pool).  Fail-closed: if this dir is absent, image
 * sessions are refused.  It is SESSION_IMAGE_STORE in the swmdata disk, which
 * a world mounts at SESSION_SWMDATA_ROOT (the one place its fstab may mount a
 * disk besides /srv, dom0_fstab); the installer makes the store there
 * (installer/provision.c).
 */
#define SESSION_SWMDATA_ROOT	"/swmdata"
/*
 * Its name, one for each the installer gives (installer/provision.c): the
 * GPT name of its partition, the label of its LUKS2 header and of its XFS.
 */
#define SESSION_SWMDATA_LABEL	"swmdata"
/*
 * Where a rescue session sees dom0's tree, read-only (setup_rescue): its
 * swm-vmm and the signed blobs, which swmtool's place commands boot the
 * ttvm from.
 */
#define SESSION_TREE_ROOT	"/scrotwmos"
#define SESSION_IMAGE_STORE	"images"
#define SESSION_IMAGE_ROOT	SESSION_SWMDATA_ROOT "/" SESSION_IMAGE_STORE
/*
 * byol's store: its swmdata at SESSION_SWMDATA_ROOT, the root an image in
 * its SESSION_IMAGE_STORE, mapped as SESSION_STORE_ROOTDEV
 * (installer/install.h plan_store_script, libtt's byol host,
 * swm-exchange).
 */
#define SESSION_STORE_ROOT_IMG	"root.img"
/*
 * A rollback: tt back stages
 * a point as SESSION_STORE_ROOT_NEXT, marked SESSION_STORE_BACK_XATTR; at the
 * next boot swm-exchange swaps it with the root, the old root named
 * SESSION_STORE_ROOT_PREV, which tt back undo stages back.
 */
#define SESSION_STORE_ROOT_NEXT	"root.next.img"
#define SESSION_STORE_ROOT_PREV	"root.prev.img"
#define SESSION_STORE_BACK_XATTR	"user.swm.back"
#define SESSION_STORE_NAME	"swmstore"
#define SESSION_STORE_ROOT_SUFFIX	"-root"
#define SESSION_STORE_ROOTDEV	"/dev/mapper/" SESSION_STORE_NAME \
				    SESSION_STORE_ROOT_SUFFIX
/* The root's session's name in libtt and on a place: ttd's, the restore's. */
#define SESSION_STORE_SESSION	"root"
/*
 * The hand-off's records and notes in the swmdata disk, root's, 0700: each
 * sealed under a world's master (gpu_rom.h).  The monitor makes it if it
 * is not there; the install writes its NICs' records in it.
 */
#define SESSION_GPU_DIR		"gpu"
#define SESSION_HOTPLUG_DIR	"hotplug"	/* hot-plug disks' records */
/*
 * A container's root: SESSION_ROOTS_ROOT "/" and a label, root's store.  The
 * compositor names a root and the launcher, root until its drop, pivots into
 * it and runs its bus: so only root may put a tree there, and only root may
 * change what the launcher resolves in it.  /srv: the appliance's roots are
 * there, and dom0_fstab lets a root disk mount at /srv/<name>.
 */
#define SESSION_ROOTS_ROOT	"/srv"
/*
 * Where the monitor mounts the world's share, an image in the store under
 * the key its share blob there seals (KEYS_BLOB_SHARE), at boot: a sharing
 * world's share_dir.
 */
#define SESSION_SHARE_ROOT	"/share"
/*
 * The one real host group share_gid may name: a group made for the share
 * alone (byol's install makes it, its login user in it, so the host
 * session reads the agents' files in /share).  Any other real group is
 * refused.
 */
#define SESSION_SHARE_HOST_GROUP	"swmshare"
/*
 * The comment on a session's own host account: an install makes it, by
 * the session's name, at its uid, its group the same (byol).  The mark
 * session_uid_ok takes a real account by: a name alone could be any
 * directory's user.
 */
#define SESSION_ACCOUNT_GECOS		"scrotwmos session"
/*
 * Inside a container world's root image with a home: a tmpfs of root's
 * the launcher mounts, read-only, where the monitor mounts each point
 * F11's m asks for at /points/<hour>, the share's at /points/share/<hour>.
 * Its inodes: itself, share/, and a directory for every point of the
 * home's and of the share's (POINTS_MAX each).
 */
#define SESSION_POINTS_ROOT	"/points"
#define SESSION_POINTS_INODES	1026
/*
 * /points, a tmpfs mounted read-only in this namespace (a session's, at
 * its setup; byol's box's, by ttd).  0 (none when the root has no
 * /points), or -1.
 */
int	session_points_mount(void);
/*
 * Inside a world's root image: the agent (bus mode's daemon, which the
 * installer's fill puts there), and the resolver file a container binds
 * read-only from the dom0's (the dom0's DHCP client writes it).  A rescue
 * session is pinned to both (session_rescue_ok).
 */
#define SESSION_AGENT_PATH	"/opt/scrotwmd/scrotwmd"
#define SESSION_RESOLV_PATH	"/etc/resolv.conf"
/*
 * An image's label: its path under SESSION_IMAGE_ROOT, the id the monitor
 * keys it by (keys_data_key(master, label)).  The one rule, for the monitor
 * that opens an image and the installer that makes it: 1 to
 * SESSION_IMAGE_LABEL_MAX bytes of [A-Za-z0-9._-] and '/', relative, each
 * '/'-separated part non-empty and neither "." nor "..", so
 * SESSION_IMAGE_ROOT "/" label is one canonical path.  1 if valid.
 */
#define SESSION_IMAGE_LABEL_MAX	128	/* KEYS_DATA_ID_MAX: the key's id */
static inline int
session_image_label_part(const char *p, size_t len)
{
	return (len > 0 && !(len == 1 && p[0] == '.') &&
	    !(len == 2 && p[0] == '.' && p[1] == '.'));
}
/* Each '/'-separated part of the relative path p: none empty, "." or "..". */
static inline int
session_path_parts_ok(const char *p)
{
	size_t	n, part = 0;

	for (n = 0; p[n] != '\0'; n++) {
		if (p[n] != '/')
			continue;
		if (!session_image_label_part(p + part, n - part))
			return (0);
		part = n + 1;
	}
	return (session_image_label_part(p + part, n - part));
}
static inline int
session_image_label_valid(const char *label)
{
	const char	*p;

	if (label == NULL || strlen(label) > SESSION_IMAGE_LABEL_MAX)
		return (0);
	for (p = label; *p != '\0'; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		    (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' ||
		    *p == '-' || *p == '/'))
			return (0);
	return (session_path_parts_ok(label));
}
/*
 * An image's path, as a session names it (session_image, session_home):
 * SESSION_IMAGE_ROOT "/" and a label by the rule above.  Checked by
 * session_config_validate, which the monitor runs on every request.
 */
static inline int
session_image_path_valid(const char *path)
{
	size_t	rl = sizeof(SESSION_IMAGE_ROOT) - 1;

	return (path != NULL && strncmp(path, SESSION_IMAGE_ROOT "/", rl + 1) ==
	    0 && session_image_label_valid(path + rl + 1));
}
/*
 * A root's path, as a session names it (session_rootfs): store "/" and a
 * label of one part by the image label's charset, no '/'.  1 if valid.
 */
static inline int
session_store_path_valid(const char *store, const char *path)
{
	size_t	rl = strlen(store);

	return (path != NULL && strncmp(path, store, rl) == 0 &&
	    path[rl] == '/' && strchr(path + rl + 1, '/') == NULL &&
	    session_image_label_valid(path + rl + 1));
}
/*
 * Every image in the store opened as dirfd given the store's one time,
 * access and modify, and the store its own the same: one time for all.  The
 * one time is the oldest modify time of the store and its files (a .part
 * passed by), as points_oldest reads it at boot: a write just now, an
 * update's or a rescue's, moved the store's own to now, and the points before
 * it would leave every lister.  Regular files, and time travel's directory
 * (POINTS_STORE_DIR), each session's directory in it and their files;
 * no other directory, never through a link.  0, or -1 when any was not
 * stamped.
 */
int	session_store_stamp(int dirfd);
/*
 * The most a kernel or initramfs may be.  Its own cap, no longer tied
 * to the guest's RAM: RAM is now per-session (session_ram) and can be
 * gigabytes, but a kernel or initramfs the launcher must read and hash
 * before the guest exists has no honest reason to be even this large.
 * Held before the launcher reads a byte, so a compositor cannot have it
 * hash a file the size of a disk.
 */
#define SESSION_VM_FILE_MAX	(512ULL << 20)
/*
 * A container's hard RLIMIT_NOFILE at most this (a rescue session's as
 * it is): the appliance's own limit, so a container's file table, kernel
 * memory, stays small, not the kernel's nr_open (a million slots).
 */
#define SESSION_CONTAINER_NOFILE	4096
/*
 * The guest RAM a VM gets when session_ram names none: the VMM's own
 * default.  MUST equal vmm/vmm.h VMM_RAM_SIZE -- the launcher validates
 * against this, the VMM applies that, and they must agree.  A
 * _Static_assert in vmm/main.c, where both headers are in scope, fails
 * the build if they ever drift.
 */
#define SESSION_VM_RAM_DEFAULT	(3ULL << 30)
/* The most VFIO groups a VM is given: vmm.h VFIO_GROUP_MAX. */
#define SESSION_VFIO_GROUPS	4
/*
 * A VM's vcpus: at most the guest kernel's NR_CPUS (swm-vmm's
 * VMM_NVCPU_MAX); with session_vcpus unset, the smallest of
 * SESSION_VCPUS_DEFAULT_MAX, the host's online CPUs and the cpu quota
 * (session_vm_vcpus) -- a browser's WebGL scales with them, and vcpus
 * past the quota only get throttled.
 */
#define SESSION_VCPUS_MAX		64
#define SESSION_VCPUS_DEFAULT_MAX	8
/* The bus-mode argv (session_bus_argv): its pointers and its numbers. */
#define SESSION_ARGV_MAX	44
#define SESSION_ARGBUF_MAX	240
/*
 * Descriptors the exec'd program keeps: the bus, VM files, share, NIC,
 * /dev/kvm, a 3D path's socket to vmm-gfx and its end pipe, whole
 * devices' container and groups, a vmm-gfx's frame channel end (-F),
 * and a VMM's own binary (child_exec).  -F is kept for SESSION_KIND_GFX
 * alone, which has no VM files, share or network; the container and
 * groups for a plain VM's GPU or the trunk's NICs, -W and -Y for the
 * gfx VM alone.  The bound is the gfx VM's:
 * its kernel, /dev/kvm, -W, three for each of four slots, and its
 * binary, sixteen; a plain VM keeps fewer, its quiesce and hot-plug
 * slot (-Q -H) with them, and its binary.
 */
#define SESSION_KEEP_MAX	16

/* Cgroup v2 hierarchy. */
#define SESSION_CGROUP_V2_ROOT	"/sys/fs/cgroup"
#define SESSION_CGROUP_ROOT	SESSION_CGROUP_V2_ROOT "/scrotwm"
/*
 * A VM's vmm-gfx's, beside the sessions', so its limits are its own; its
 * memory.max the host's memory less dom0's floor (session_dom0_floor).
 */
#define SESSION_CGROUP_GFX_NAME	"scrotwm-gfx"
#define SESSION_CGROUP_GFX_ROOT	SESSION_CGROUP_V2_ROOT "/" SESSION_CGROUP_GFX_NAME
/*
 * dom0's own: the monitor and what it starts but the VMs and vmm-gfx,
 * which each go to their own.  Its memory.min SESSION_DOM0_MEM_MIN: twice
 * dom0's measured peak, about 197 MiB at a 4K output under eight Chromium
 * tabs in a VM, rounded up to 64 MiB.
 */
#define SESSION_CGROUP_DOM0_NAME	"scrotwm-dom0"
#define SESSION_DOM0_MEM_MIN	(448ULL << 20)
/*
 * The gfx VM's role: its VMM's and its slots' vmm-gfx's, under one parent
 * that lives from the monitor's start to its end, so pages a client
 * still maps after a gfx VM's end stay counted.
 */
#define SESSION_CGROUP_GFXVM_ROOT	SESSION_CGROUP_V2_ROOT "/scrotwm-gfxvm"
#define SESSION_CPU_WEIGHT_MAX	10000
#define SESSION_CPU_MAX_PCT	10000	/* cpu.max ceiling: 100 CPUs */

/*
 * Child exit codes.  These are returned by the namespaced child
 * process before execve when setup fails.  The parent sees them
 * via WEXITSTATUS.
 */
#define SESSION_EXIT_UNSHARE	110	/* unshare(2) failed */
#define SESSION_EXIT_FORK	111	/* double-fork failed */
#define SESSION_EXIT_CHDIR	112	/* chdir("/") in relay failed */
#define SESSION_EXIT_ROOTFS	113	/* rootfs/mount setup failed */
#define SESSION_EXIT_CAPS	114	/* capability drop failed */
#define SESSION_EXIT_FDSETUP	115	/* fd string formatting failed */
#define SESSION_EXIT_SETID	116	/* setuid/setgid failed */
#define SESSION_EXIT_REAPER	117	/* reaper fork failed */
#define SESSION_EXIT_CGROUP	118	/* cgroup setup failed */
#define SESSION_EXIT_SECCOMP	119	/* seccomp filter install failed */
#define SESSION_EXIT_NET	120	/* the network's bring-up failed */
#define SESSION_EXIT_PDEATH	121	/* parent-death signal refused */
#define SESSION_EXIT_RLIMIT	122	/* a resource limit refused */
#define SESSION_EXIT_EXEC	127	/* execve(2) failed */

const char	*session_exit_str(int code);
/* swm-vmm's own ends, for a VM session's record; NULL if not one. */
const char	*vmm_exit_str(int code);
/*
 * A session's exit code named, as the monitor and the compositor both
 * log it; vm is 1 for a VM session, 0 for a container.  A VM has two code
 * spaces and needs both: its VMM's own ends first, then, when the launch
 * died before the VMM ran, the launcher's, which say the isolation itself
 * was never set up.  A container's, the launcher's -- which its daemon
 * can exit with itself, so a container's 110 to 127 is its word, not
 * proof.  NULL if neither names it.
 */
const char	*session_end_str(int vm, int code);

struct session_mount {
	const char	*src;		/* host path (caller expands ~) */
	const char	*dst;		/* path inside container */
	int		 flags;		/* SESSION_MOUNT_RO or SESSION_MOUNT_RW */
};

struct session_config {
	const char		*name;		/* "work", "banking", etc. */
	const char		*rootfs;	/* path to rootfs directory */
	/*
	 * A per-world ENCRYPTED session image.  When set, the root monitor
	 * opens it as a dm-crypt device (lib/libsession/dmcrypt.c,
	 * ioctl-only) and the container mounts / the VM boots from the resulting
	 * block device -- instead of a plaintext rootfs directory.  The key is
	 * NOT here and NEVER crosses the wire: the monitor supplies the per-world
	 * key from libkeys (keys_data_key), so this struct carries only the path.
	 *
	 * CONSUMER CONTRACTS (enforced by the monitor-open path; a bare path here
	 * is validated absolute/no-'..' in helper_validate, then confined and
	 * mapped by the monitor):
	 *   - image != NULL => rootfs is IGNORED for the backing store, and an
	 *     image-open failure is FATAL: the session must NOT fall back to
	 *     mounting the plaintext rootfs (fail closed).  A config with both a
	 *     real rootfs and an image is a validate-time error.
	 *   - The path is compositor-chosen and untrusted: resolve it under a
	 *     fixed root-only image directory (openat2 RESOLVE_BENEATH |
	 *     RESOLVE_NO_SYMLINKS, or per-component O_NOFOLLOW under a pinned
	 *     dirfd), fstat S_ISREG, and require root ownership -- O_NOFOLLOW on
	 *     the final component alone is not enough.  Pair the path with the
	 *     world's own key by verified session identity, never blindly.
	 *   - The MONITOR owns the mapping: it must hold the live struct dmcrypt
	 *     handle and dmcrypt_close it UNCONDITIONALLY on session exit (a
	 *     crashed world must not strand a live decrypt a decoy/rescue boot
	 *     could read).  session_cleanup(name) cannot do this by name alone;
	 *     the handle is monitor state.
	 *   - One writer per image: take a per-inode lock (mirror
	 *     session_template_lock) so two sessions cannot map one backing file.
	 */
	const char		*image;		/* encrypted session image path */
	/*
	 * The `image` key is NOT here and NEVER crosses the wire: the root
	 * monitor holds the world master (monitor_keys.c, read from the boot
	 * handoff) and derives keys_data_key(master, label) itself at image-open,
	 * the label being the image's path in the store (the session name, for
	 * an image named after its session).
	 * The compositor only names the image; no session key touches the
	 * unprivileged process or the privsep socket.
	 */
	/*
	 * The dm-crypt block node the monitor mknod'd for `image`.  NOT a
	 * wire field: the monitor fills it after it opens the mapping, and the
	 * launch path (container mount / VM disk) reads it from the fork-copied
	 * cfg.  Empty when there is no image.
	 */
	char			 image_node[SESSION_PATH_MAX];
	/*
	 * The world's home image: a second encrypted image, mounted
	 * read-write at the session's HOME inside the read-only root.  A
	 * container on an image only.  Its key is not the root's: 64 random
	 * bytes sealed on the ESP under each world that may open it (the A/B
	 * world and rescue), handed to the monitor in the boot handoff.
	 * home_node is its mapper node, filled like image_node.
	 */
	const char		*home;		/* the home image path */
	char			 home_node[SESSION_PATH_MAX];
	const char		*socket_path;	/* unused in custom mode */
	const char		*daemon_path;	/* binary to exec (inside rootfs) */
	/*
	 * A VM's files.  The paths are the config's and cross the
	 * privsep wire; the launcher opens them (session_vm_files_open)
	 * as the identity the session will run as, hashes the two it
	 * will not write, and hands the VMM the descriptors with the
	 * digests it expects.  A descriptor of 0 is none: a guest file
	 * is never stdio.
	 */
	const char		*kernel_path;
	const char		*initrd_path;	/* rides on kernel_path */
	const char		*disk_path;
	int			 kernel_fd;
	int			 initrd_fd;
	int			 disk_fd;
	int			 kvm_fd;	/* /dev/kvm, handed over (-M) */
	/*
	 * The GPU device's path (-G), the monitor's; NULL: the launcher's
	 * choice (the none driver gives "none"); "": no device.
	 */
	const char		*vm_gpu;
	/*
	 * A 3D path's, the monitor's: the socket between a VM and its
	 * vmm-gfx, a VM's end or vmm-gfx's own (-R); a VM's end pipe, its
	 * write end (-E).  0 none.
	 */
	int			 gfx_fd;
	int			 gfx_end;
	/*
	 * A 3D path's frame channel, the monitor's pair: vmm-gfx's end
	 * (-F), taking no descriptor; or, in a VM's config once its VMM is
	 * launched, the compositor's end, which the CREATE answer carries
	 * after the bus.  0 none.
	 */
	int			 gfx_frame;
	/*
	 * Whole devices: the VFIO container, the devices' groups, 0 past
	 * the last, opened by root, and their functions,
	 * "0000:bb:dd.f[,...]" (-C, -V, -A), all or none: a plain VM's GPU,
	 * one group, or the net VM's NICs.  0 and NULL none.  No config
	 * file, command line or bus message sets them: the monitor, after
	 * the gate.
	 */
	int			 vfio_container;
	int			 vfio_group[SESSION_VFIO_GROUPS];
	const char		*vfio_fns;
	/*
	 * The device VM: the monitor's own, as ttvm is,
	 * session_devvm_config's; no file, command line or bus message sets
	 * it.
	 */
	int			 devvm;
	/*
	 * A disk VM: the monitor's own, session_diskvm_config's: fuse_fd
	 * the /dev/fuse of a container's mount (-x), and the container's
	 * user it serves the disk as (-u).  No file, command line or bus
	 * message sets them.
	 */
	int			 diskvm;
	int			 fuse_fd;
	const char		*disk_user;
	uid_t			 disk_uid;
	/*
	 * ttvm: the monitor's own VM, made by session_backup_config alone:
	 * the signed "ttvm" image, -p, the place's disk (-b; 0 for a
	 * network place) and the point (-r; 0 for a scrub), both opened by
	 * the monitor and still its own after the launch, and the idle I/O
	 * class.  No config file, command line or bus message sets them.
	 */
	int			 backup;
	int			 backup_place;
	int			 backup_point;
	/*
	 * The gfx VM's role, the monitor's alone (mon_gfxvm.c): 1 for its
	 * VMM and for each slot's vmm-gfx, whose cgroups are under
	 * SESSION_CGROUP_GFXVM_ROOT.  Its VMM's control socket (-W), and
	 * slot n's device (-Y n:r:f:e): the socket to slot n's vmm-gfx,
	 * its frame channel and its end pipe's write end.  A slot's
	 * vmm-gfx takes -S.  No config file, command line or bus message
	 * sets them.  0 none.
	 */
	int			 gfxvm;
	int			 gfxvm_ctl;
	int			 gfxvm_y[GFXVM_GFX_UIDS][3];
	/*
	 * A session VM's quiesce socket (-Q), the VMM's end; the monitor
	 * keeps the other.  0 none.
	 */
	int			 qz_fd;
	/*
	 * Its hot-plug slot's socket (-H), the VMM's end; the monitor
	 * keeps the other.  0 none.
	 */
	int			 hot_fd;
	/*
	 * The session's start held for its home's point of the hour: a
	 * container waits with its home mounted, before its PID 1 runs
	 * anything, a VM before its VMM, for one byte or the end on it.  The
	 * monitor's alone: it keeps the other end (libtt's gate).  0 none.
	 */
	int			 point_gate;
	/*
	 * The screen VM's role, the monitor's alone (mon_screen.c): 1 for
	 * its VMM and for its vmm-gfx, which keeps one capability through
	 * its exec, CAP_SYS_NICE.  Its vmm-gfx's import channel's end (-I),
	 * taking descriptors.  No config file, command line or bus message
	 * sets them.  0 none.
	 */
	int			 screen;
	int			 gfx_import;
	/*
	 * A vmm-gfx's root: the display GPU's render node, its path and its
	 * minor, bound at /dev/dri/renderD<minor>; the sysfs its subset is
	 * copied from (sys_gfx_subset).  /dev/dri/renderD<minor> and /sys,
	 * or a test's fakes.
	 */
	const char		*gfx_node;
	int			 gfx_minor;
	const char		*gfx_sys;
	char			 kernel_hash[SESSION_HASH_MAX];
	char			 initrd_hash[SESSION_HASH_MAX];
	int			 gpu;		/* bind-mount render nodes? */
	int			 net;		/* SESSION_NET_* */
	int			 reach;		/* SESSION_REACH_*: a nat,
						 * switch or host path's */
	int			 net_fd;	/* VM NIC: tap, client end, or
						 * the trunk's control end */
	int			 net_port;	/* switch: the switch end;
						 * trunk: the monitor's end */
	uint32_t		 net_tag;	/* switch: the port's tag */
	int			 net_gw_dns;	/* nat: the dom0's lease, or
						 * byol's host resolver, sends
						 * the gateway's 53 on (dns0) */
	int			 net_peer;	/* nat: byol_peers, a client
						 * reaches the others */
	uint32_t		 net_dns;	/* trunk: its clients' resolver
						 * (-D), host order; 0 none */
	uint32_t		 net_ntp[4];	/* trunk: its time servers (-P),
						 * host order; NET_DHCP_NTP_MAX
						 */
	int			 net_ntp_n;	/* how many; 0 none */
	int			 net_devvm;	/* trunk: dev.vm's link among its
						 * wired ones (-L) */
	char			 net_ip[80];	/* a VM NIC: kernel ip= value */
	int			 seccomp;	/* SESSION_SECCOMP_* */
	int			 kind;		/* SESSION_KIND_* */
	int			 sclass;	/* SESSION_CLASS_* */
	int			 resume;	/* clear a crash-dirty template */
	int			 gpu_use;	/* SESSION_GPU_* */
	/*
	 * A rescue world's session (privsep.h privsep_rescue).  NOT a wire
	 * field: the monitor sets it, never the compositor.  The launcher
	 * keeps root and every capability, installs no seccomp, and binds
	 * the host's /dev and /swmdata in, read-write.
	 */
	int			 rescue;
	struct session_mount	 mounts[SESSION_MOUNTS_MAX];
	int			 nmounts;
	int			 bus_fd;	/* set by session_launch */
	/*
	 * The monitor's: the write end of the pipe the launch's standard
	 * error becomes (lib/libsession/mon_log.h), so no session writes
	 * the kernel's log itself.  0 none: the launcher's own is kept.
	 */
	int			 log_fd;

	/*
	 * Custom exec mode.  If argv is non-NULL, exec daemon_path
	 * with these argv/envp instead of the default "-f <bus_fd>".
	 * argv[0] should be the program name.  PATH is always
	 * prepended to envp.
	 */
	const char		*const *argv;	/* NULL = bus mode */
	const char		*envp[SESSION_ENV_MAX];
	int			 nenvp;

	/*
	 * Identity change.  If run_uid is non-zero, clear the
	 * supplementary group list, then setgid/setuid to
	 * run_gid/run_uid after rootfs setup but before exec.
	 * run_gid must also be non-zero when run_uid is set.
	 *
	 * Combined with a two-phase cap drop: bounding set first
	 * (while CAP_SETPCAP is held), then identity change (while
	 * CAP_SETUID/CAP_SETGID are held), then zero all remaining
	 * sets.  After setuid from root to non-root, the kernel
	 * auto-clears effective and permitted but NOT inheritable;
	 * the explicit capset zeroes all three.
	 *
	 * The process ends up at the target uid/gid with an empty
	 * supplementary group list and zero capabilities in every
	 * set.
	 *
	 * Callers must ensure fds 0/1/2 are safe before calling
	 * session_launch(); the library does not redirect stdio.
	 */
	uid_t			 run_uid;	/* 0 = run as root */
	gid_t			 run_gid;	/* required when run_uid != 0 */

	/*
	 * The session's own uid (session_uid): the identity its userland
	 * runs as.  A container runs as it on the host now (run_uid ==
	 * session_uid); a vm's guest runs as it inside, and the vm's
	 * host-side VMM runs as it too, in a jail of its own (child_setup).
	 * The monitor derives run_uid from it (session_runs_as_own_uid).
	 * 0 = unset.
	 */
	uid_t			 session_uid;

	/*
	 * The share: one opt-in shared directory, bound at /share.  The
	 * monitor opens share_dir O_PATH, validates it (owner, mode,
	 * setgid), and records the fd in share_fd; the container binds the
	 * share by path but refuses unless the bound inode is that fd's,
	 * so a rename cannot substitute another dir.  share_gid is the
	 * sharers' group, added to the session's supplementary groups so
	 * the setgid dir lets two session_uids share.  share_peers names
	 * the sessions in the share, "name:uid,...", so each sees the
	 * others' files by name: the monitor's, from the sealed config's
	 * pins (session_share_peers), never the compositor's.
	 */
	int			 share;		/* opt-in: bind /share */
	const char		*share_dir;	/* host path; monitor opens it */
	gid_t			 share_gid;	/* the sharers' group */
	int			 share_fd;	/* monitor-opened dirfd; 0 none */
	char			 share_peers[SESSION_SHARE_PEERS_MAX];

	/* Guest RAM in bytes for a VM; 0 = the VMM's compile-time default. */
	uint64_t		 vm_ram;
	/* A VM's vcpus, 1..SESSION_VCPUS_MAX; 0 = session_vm_vcpus' choice. */
	int			 vm_vcpus;

	/*
	 * Cgroup resource limits (cgroup v2).  Applied from the parent
	 * side before the child enters namespaces.  Zero means no limit
	 * (uses the controller's default).
	 */
	uint64_t		 cg_mem_max;	/* memory.max bytes */
	uint64_t		 cg_mem_high;	/* memory.high bytes */
	uint64_t		 cg_swap_max;	/* memory.swap.max bytes */
	uint32_t		 cg_pids_max;	/* pids.max count */
	uint32_t		 cg_cpu_weight;	/* cpu.weight 1-10000 */
	uint32_t		 cg_cpu_max;	/* cpu.max, percent of one
						 * CPU (100 = one core);
						 * 0 = no ceiling */
	int			 cg_io_idle;	/* io.prio.class idle */
};

/*
 * Validate a session config.  Returns 0 if valid, -1 on error
 * with a message written to errbuf (if non-NULL).
 */
int	session_config_validate(const struct session_config *cfg,
	    char *errbuf, size_t errlen);

/*
 * The monitor's session_uid authority, in one place so the test can
 * reach it -- a config file cannot, because the compositor refuses a
 * bad uid before the monitor is asked.  Refuses: a container or vm
 * with none; any value below the floor or at/above (uid_t)-1; a real
 * user's or group's number, but the session's own: one named name (the
 * session's, or NULL for none); a uid a live session already holds.
 * taken[] names the uids of the ntaken sessions already up.  Returns 0
 * to admit, -1 to refuse with a message in errbuf (if non-NULL).
 */
int	session_uid_ok(uid_t uid, const char *name, int kind,
	    const uid_t *taken, size_t ntaken, char *errbuf, size_t errlen);

/*
 * Does this session run as its own session_uid?  True for a container
 * or a vm with a session_uid; false for a plain daemon, which runs as
 * the compositor.  The monitor derives run_uid from this.
 */
int	session_runs_as_own_uid(int kind, uid_t session_uid);

/*
 * The monitor's rescue authority, in one place so the test can reach it.
 * rescue is the rescue world's session name (privsep.h privsep_rescue),
 * "" or NULL for none: then cfg->rescue is cleared and 0 returned.  Given
 * one, only a container of that name is admitted, pinned to its agent in
 * bus mode on its own image (the resolver bind alone),
 * and it is given its power: cfg->rescue, run as root, no seccomp, the
 * host's network.  Any other session, or that one in any other shape, is
 * refused: -1, with a message in errbuf (if non-NULL).
 */
int	session_rescue_ok(struct session_config *cfg, const char *rescue,
	    char *errbuf, size_t errlen);

/*
 * The sealed config's pin on each session it names: its session_image,
 * session_home, session_uid, session_share ("", 0: none),
 * session_class (its SESSION_CLASS_*, none's when none) and
 * session_isolation (its SESSION_KIND_*, the daemon's when none; what
 * DISK_STATUS says of it stopped), read by PID 1
 * before the fork (privsep_pins, conf_early_each: session_pin_line; a line
 * not taken marks them bad).  Armed, session_pin_ok takes a launch only as
 * its pin names it -- in the share only if its pin is, and never if not --
 * and bad none: -1, said in errbuf (if non-NULL).  A disposable's start,
 * shape-N (session_bus_dispose), is held to its shape's pin: a vm of the
 * disposable class with no uid, the monitor's slot giving it one.
 */
#define SESSION_PINS_MAX	256	/* MONITOR_MAX_SESSIONS */
struct session_pins {
	int		 armed;
	int		 bad;
	size_t		 n;
	struct {
		char	 name[SESSION_NAME_MAX];
		char	 image[SESSION_PATH_MAX];
		char	 home[SESSION_PATH_MAX];
		uid_t	 uid;
		int	 share;
		int	 kind;		/* SESSION_KIND_* */
		int	 sclass;	/* SESSION_CLASS_* */
	}		 pin[SESSION_PINS_MAX];
};
int	session_pin_line(const char *key, const char *sel, const char *val,
	    void *arg);
int	session_pin_ok(const struct session_config *cfg,
	    const struct session_pins *p, char *errbuf, size_t errlen);
/*
 * cfg->share_peers from the pins: every session pinned in the share,
 * "name:uid" each, a comma between; "" when cfg is not in the share or the
 * pins are not armed.  -1, said in errbuf (if non-NULL): a list
 * session_peers_ok does not take -- a name no user name, a uid below the
 * floor or none -- or more than fit.
 */
int	session_share_peers(struct session_config *cfg,
	    const struct session_pins *p, char *errbuf, size_t errlen);

/*
 * Build a child's environment (PATH + XDG_RUNTIME_DIR, deduped, then
 * the caller's).  Exposed for the unit test; full_envp must hold
 * SESSION_ENVP_MAX entries.
 */
void	child_build_envp(const struct session_config *cfg, char **full_envp,
	    char *pathenv, char *xdgenv);

/*
 * Open a VM's files from the paths the config names.  The paths are
 * checked first, the way session_config_validate checks them — only
 * a VM names them, an initramfs rides on a kernel, absolute, bounded,
 * printable — so a launcher that never validates (driver none) makes
 * the same refusals.  The opens are made as the identity the session
 * will run as when run_uid is set and the caller is root, so a
 * privileged launcher never opens for a session what the session
 * could not open for itself; they never wait (a fifo is refused, not
 * blocked on) and refuse anything but a regular file.  The kernel
 * and initramfs are opened read-only, refused above
 * SESSION_VM_FILE_MAX, read through and hashed, and each is said on
 * stderr with its length and digest: the launcher's record of what
 * it let boot.  The disk is opened read-write, named, never hashed.
 * The descriptors are close-on-exec until the child keeps them.
 * Returns 0, or -1 with errbuf filled and nothing left open.  A
 * config naming no files opens none.
 */
int	session_disk_mode(const struct session_config *cfg);
int	session_disk_ro(const struct session_config *cfg);
/*
 * A nat client's index in the address block (net_tap_plan): its uid, or
 * a disposable's, whose uid is past the block, its slot's.
 */
uint32_t	session_nat_index(uid_t uid);
/*
 * The flavor of the tree's signed kernel a VM with no session_kernel
 * boots: the monitor's VMs their own, a disposable its own, else
 * guest-std.
 */
const char	*session_flavor(const struct session_config *cfg);
int	session_vm_files_open(struct session_config *cfg, char *errbuf,
	    size_t errlen);
void	session_vm_files_close(struct session_config *cfg);
/*
 * The native-context overlay for a VM that boots the tree's signed
 * guest-std (no kernel_path, no initramfs of its own): root's verified
 * index (kernel_blob_resolve) names it on its nctx-mesa line, and the
 * file is opened by the launcher, held to NCTX_MESA_MAX and read through
 * against the line's digest.  1 with it in initrd_fd and initrd_hash,
 * for the launch to give the VMM as -i and -I on native context; 0 when
 * the VM may not have it, with why in line (empty for a VM that is not
 * the blob's, which has nothing to say), nothing left open.
 */
int	session_nctx_open(const char *root, struct session_config *cfg,
	    char *line, size_t len);
/*
 * The GSP firmware for a VM with a whole GPU (vfio_group) that boots the
 * tree's signed guest-std, as session_nctx_open's overlay: the gpu-fw
 * line, held to GPU_FW_MAX and read through against its digest.  1 with
 * it in initrd_fd and initrd_hash, for the launch to give as -i and -I;
 * 0 with why in line (empty for a VM with no whole GPU, or not the
 * blob's), nothing left open.  A VM never gets both archives.
 */
int	session_gpufw_open(const char *root, struct session_config *cfg,
	    const char *fw,
	    char *line, size_t len);

/*
 * ttvm's config, fixed in
 * code as the trunk's: TTVM_NAME, a VM, uid and gid TTVM_UID,
 * TTVM_RAM, one vCPU, memory.max TTVM_RAM + TTVM_VMM_MEM,
 * cpu.weight TTVM_CPU_WEIGHT, the idle I/O class, no share, the
 * "ttvm" blob and -p, place its place's disk (0 none) and point its
 * point (0 none), and a bus that takes no descriptor either way.  reach
 * 0: no network (a USB place); else, an NFS or SMB place's, a port on
 * the net VM's switch, tag NET_TAG_BACKUP, of that reach (the booted
 * world's); session_net_open makes it.  0, or -1 with errbuf: the uid is
 * a real user's or group's.
 */
int	session_backup_config(struct session_config *cfg, const char *daemon,
	    int place, int point, int reach, char *errbuf, size_t errlen);

/*
 * The device VM's config, fixed in code as the trunk's: DEVVM_NAME, a VM,
 * uid and gid DEVVM_UID, DEVVM_RAM, memory.max DEVVM_RAM + DEVVM_VMM_MEM,
 * the "devvm" blob and -O, no share, no disk; with uplink its port on the
 * switch, NET_TAG_UPLINK, and no network else; its groups (-C, -V, -A)
 * the caller's, given before the launch, and a bus that takes no
 * descriptor either way.  0, or -1 with errbuf: the uid is a real user's
 * or group's.
 */
int	session_devvm_config(struct session_config *cfg, const char *daemon,
	    int uplink, char *errbuf, size_t errlen);
/*
 * A disk VM's config, fixed in code as the device VM's: name (cap
 * DISKVM_NAME_MAX) DISKVM_NAME and slot, a VM, uid and gid
 * DISKVM_UID(slot), DISKVM_RAM, memory.max DISKVM_RAM + DISKVM_VMM_MEM,
 * the "guest-std" blob, no network, share, disk or bus; fuse_fd its -x,
 * and user and uid its -u, the container's.  Its quiesce and hot-plug
 * sockets are the caller's.  0, or -1 with errbuf: the uid is a real
 * user's or group's.
 */
int	session_diskvm_config(struct session_config *cfg, char *name,
	    const char *daemon, unsigned slot, int fuse_fd, const char *user,
	    uid_t uid, char *errbuf, size_t errlen);

/*
 * Bring up a VM's NIC as the monitor, before the launch fork, on the
 * guest's /30 (net_tap_plan).  nat: a routed tap in the host netns, IP
 * forwarding, and the masquerade + isolation ruleset; needs CAP_NET_ADMIN.
 * switch: a port pair (net_switch_pair); the switch end lands in
 * cfg->net_port, for the monitor to hold.  Either way the VMM's end lands
 * in cfg->net_fd, inherited by the VMM (passed as -n), and the ip= value
 * in cfg->net_ip.  A container's nat: the same /30, NAT and rules on a
 * veth (net_veth_open), no fd, its peer moved by the launcher; the
 * monitor deletes it at the end (net_veth_close).  A no-op unless the
 * config is a VM with a NIC mode (session_net_vm_nic) or a container on
 * nat or the switch.  0 on success (or nothing to do), -1 with errbuf
 * filled and nothing left open.
 */
int	session_net_open(struct session_config *cfg, char *errbuf,
	    size_t errlen);
void	session_net_close(struct session_config *cfg);

/*
 * A guest's static network as the kernel's ip= value into buf (len bytes):
 * client::gw:mask:::off, an empty device field letting the kernel's IP
 * autoconfig apply it to the guest's one NIC; with dns, :gw after it --
 * dns0, a switch client's resolver, its gateway, which the net VM sends
 * on.  0, or -1 when it does not fit.
 */
struct net_tap;
int	net_ip_format(const struct net_tap *nt, int dns, char *buf,
	    size_t len);

/*
 * The trusted tree root, walked up from the launcher binary at exepath
 * (the caller passes readlink("/proc/self/exe")): the first ancestor
 * whose kernel/TREE is a regular file, not group/world
 * writable, owned by root or by the binary's owner, in directories held
 * to the same rule up to / (session_tree_file_ok).  Never derived from
 * compositor input.  Exposed for the regression tests.  Returns 0 with
 * root filled and, unless ownerp is NULL, the binary's owner (the
 * operator, from the one stat the walk trusts) in *ownerp; or -1 with
 * errbuf filled.
 */
int	session_launcher_tree_root(const char *exepath, char *root,
	    size_t rootlen, uid_t *ownerp, char *errbuf, size_t errlen);

/*
 * The launcher's own tree: session_launcher_tree_root from
 * readlink("/proc/self/exe"), and in *owner (unless NULL) the owner of
 * the launcher binary, the operator.  0 or -1 with errbuf filled.
 */
int	session_launcher_tree(char *root, size_t rootlen, uid_t *owner,
	    char *errbuf, size_t errlen);

/*
 * Whether path is a file the operator's tree may be trusted with -- the
 * tree walk's marker, the trunk's VMM: a regular file, not a link, with
 * the mode bits in want (S_IXOTH for a binary another uid runs), that no
 * group or other can write, owned by root or by owner; and so is every
 * directory from its own up to /, but that a sticky one (/tmp) may be
 * writable, and that of want only S_IXOTH (search) applies to it.  path
 * is absolute.  1, or 0 with the file or directory that failed in bad
 * (unless NULL).
 */
int	session_tree_file_ok(const char *path, uid_t owner, mode_t want,
	    char *bad, size_t badlen);

/* Whether id names a real user or group here: "user", "group" or NULL. */
const char	*session_id_real(uid_t id);
/*
 * uid, one the monitor keeps for who (its VM, a vmm-gfx), names no real
 * user or group, which would give some other process that identity:
 * 0, or -1 with why in errbuf.
 */
int	session_uid_own(uid_t uid, const char *who, char *errbuf,
	    size_t errlen);
/*
 * The config of a VM the monitor runs as its own -- the net, gfx,
 * screen and ttvms --: name, the signed image daemon, the uid of
 * the monitor's it runs as (session_uid_own, who for its refusal), ram
 * with vmm_mem over it for its cgroup; no network, no bus.  0, or -1
 * with why in errbuf.  The caller adds what its VM has besides, and
 * validates.
 */
int	session_monitor_vm_config(struct session_config *cfg, const char *name,
	    const char *daemon, uid_t uid, const char *who, uint64_t ram,
	    uint64_t vmm_mem, char *errbuf, size_t errlen);

/* The clock: CLOCK_MONOTONIC, milliseconds (session_rw.c). */
uint64_t	session_now_ms(void);

/* SIGKILL to pid, once: *killed says it was sent, and it is not again. */
void	session_kill_once(pid_t pid, int *killed);

/*
 * One more end in a row: *fails grows (to SESSION_BACKOFF_FAILS_MAX, so
 * the shift stays inside 64 bits for a base below 2^33), and the next
 * wait is base doubled for each end after the first, at most max.  The
 * DHCP engine's and the trunk's restarts.
 */
#define SESSION_BACKOFF_FAILS_MAX	32
uint64_t	session_backoff(unsigned *fails, uint64_t base, uint64_t max);

/*
 * A child the monitor starts again when it ends: the trunk, the gfx VM,
 * the screen VM.  Each end waits session_backoff's wait; a run that
 * lived resets it; the wait at its cap is said once until then.
 */
struct session_restart {
	uint64_t	next_ms;	/* no start before */
	unsigned	fails;		/* ends in a row: the backoff */
	int		at_cap;		/* the last wait the longest */
	int		cap_said;	/* said once, until a reset */
};
/* One more end in a row at now: the next start base to max later. */
void	session_restart_end(struct session_restart *r, uint64_t now,
	    uint64_t base, uint64_t max);
/* A run that lived: the next end waits base again. */
void	session_restart_lived(struct session_restart *r);
/* The wait at its cap and not yet said: 1, once.  Else 0. */
int	session_restart_capped(struct session_restart *r);
/* Its wait from now: 0 when a start is due. */
uint64_t session_restart_due_ms(const struct session_restart *r,
	    uint64_t now);

/*
 * The session daemon at path, opened O_PATH|O_NOFOLLOW|O_CLOEXEC and
 * checked on that descriptor: a regular file with no setuid/setgid bit
 * (a symlink is refused by O_NOFOLLOW).  Returns the descriptor, or -1.
 * A VM's daemon runs from the host's tree, which no nosuid mount covers,
 * so a setuid-root daemon_path would regain root across the identity
 * flip; this is the gate.  A VM execs this very descriptor (execveat,
 * AT_EMPTY_PATH: its root holds no file to exec by name); a container
 * closes it and execs the path inside its nosuid root.  Exposed for
 * tests.
 */
int	session_exec_open(const char *path);

/*
 * Open and validate share_dir as the monitor (O_PATH, a directory,
 * setgid, group == share_gid, owned by root); record the fd in
 * cfg->share_fd.  Returns 0, or -1 with errbuf filled.
 */
int	session_share_open(struct session_config *cfg, char *errbuf,
	    size_t errlen);
void	session_share_close(struct session_config *cfg);
int	session_dbus_dir(uid_t uid, gid_t gid);
void	session_dbus_system_start(void);
/*
 * The share's sessions by name in this one (peers "name:uid,...", as
 * session_share_peers makes it): a passwd and group record for each but
 * self, as session_user_ensure's, and SESSION_SHARE_GROUP for gid, every
 * peer its member.  A list session_peers_ok does not take names none; a
 * peer with the group's name, or one the root has already, is named by
 * no record of its own.
 * Best-effort, as root, after session_user_ensure.
 */
void	session_share_names(const char *peers, gid_t gid, uid_t self);
void	session_user_ensure(uid_t uid, gid_t gid, const char *name,
	    const char *home, const char *shell);
/*
 * Where a session's home is: its HOME, when its environment names one,
 * else /home/<name>.  The home image mounts there, the read-only pass
 * leaves it writable, and the passwd record names it.  0, or -1 if it
 * does not fit out.
 */
int	session_home_path(const struct session_config *cfg, char *out,
	    size_t outlen);

/*
 * A template's one-writer lock, held by the monitor.  _lock reopens the
 * validated disk_fd (so the lock lands on the exact inode the VMM
 * writes, not a fresh path open), takes an exclusive flock on it and
 * marks it dirty; it refuses a second session updating that same image
 * and a crash-dirty image (unless cfg->resume).  On success *lock_fd
 * carries the flock for the session's life.  _unlock, at session end,
 * clears the mark on a clean exit and closes the fd.
 */
int	session_template_lock(const struct session_config *cfg, int *lock_fd,
	    char *errbuf, size_t errlen);
void	session_template_unlock(int lock_fd, int clean);

/*
 * Is the directory at `path` the same inode (st_dev + st_ino) as the
 * one `fd` pins?  The share bind uses it to refuse a directory a
 * rename swapped in after the monitor validated the fd.  Returns 1 if
 * same, 0 if different, -1 on error.
 */
int	session_same_inode(int fd, const char *path);

/*
 * A container's root, pinned: path is store "/" <label>
 * (session_store_path_valid), or "/" (the tests' root: refused unless
 * session_allow_host_rootfs, in a SWM_HOST_ROOTFS build).  Walked from "/" a
 * part at a time, no link: "/", each part of store and the label root's with
 * no group or other write.  Then the label's mount and every mount below it:
 * a local filesystem (xfs, ext2/3/4, btrfs, tmpfs, erofs, squashfs), not
 * idmapped.  "/" is held to the owner rule alone.  *pin gets an O_PATH fd of
 * the root; 0, or -1 with errbuf filled (errbuf is required, as in
 * session_rootfs_ok).  session_launch calls it before its fork with
 * SESSION_ROOTS_ROOT; the store is an argument for the tests.
 */
int	session_rootfs_pin(const char *path, const char *store, int *pin,
	    char *errbuf, size_t errlen);
/* A container may root on "/": a dev build that allows it. */
int	session_host_rootfs_ok(void);

/*
 * The pinned root's tree, for cfg, a check only (nothing is made): the
 * fixed names (.old_root, proc, sys, tmp, run, dev, etc; share for a
 * share session) real directories, never links -- in "/" .old_root and
 * share may be absent, the launcher makes them there; etc root's, no
 * group or other write.  In a store root: a bin or usr/bin; etc/passwd
 * and group, when there, files root's with no group or other write,
 * never links (the passwd overlay reads them as root).  Each mount dst
 * not under /tmp or /run: present in the tree as a directory for a
 * directory src, else not one, no part a link, every directory above it
 * root's with no group or other write.  0, or -1 with errbuf filled.
 */
int	session_rootfs_ok(int pin, const struct session_config *cfg,
	    char *errbuf, size_t errlen);

/* A container may root on "/": a SWM_HOST_ROOTFS build, this set (tests). */
extern int	session_allow_host_rootfs;

/*
 * The descriptors the exec'd program inherits, into keep of
 * SESSION_KEEP_MAX: the bus, then a VM's open files, a 3D path's socket
 * and end pipe, and a vmm-gfx's frame channel end (-F), kept for
 * SESSION_KIND_GFX alone.  Returns the count.
 */
int	session_bus_fds(const struct session_config *cfg, int *keep);
/*
 * The vcpus a VM gets: vm_vcpus when the config named it, else the
 * smallest of SESSION_VCPUS_DEFAULT_MAX, online CPUs (online, as the
 * caller counts them) and the cpu quota rounded up to whole CPUs; never
 * under one.
 */
int	session_vm_vcpus(const struct session_config *cfg, long online);

/*
 * Whether a session of kind has the display GPU's render node and its
 * group: a container, always; nothing else.  The one rule, the
 * monitor's and the compositor's alike.  1 or 0.
 */
int	session_kind_gpu(int kind);

/*
 * The bus-mode argv: daemon_path -f <bus>, then for a VM each open
 * file on its descriptor, the kernel and initramfs each with the
 * digest the launcher expects, the signed blob said to be one (-B);
 * for a vmm-gfx, -G, -R and -n alone.
 * argv takes SESSION_ARGV_MAX pointers, the numbers among them into buf
 * of SESSION_ARGBUF_MAX bytes; both are the caller's.  Returns 0, or -1
 * when they do not fit.
 */
int	session_bus_argv(const struct session_config *cfg, char **argv,
	    char *buf, size_t len);

/*
 * A session's bus pair, SOCK_STREAM and close-on-exec: sv[0] the
 * compositor's end, sv[1] the daemon's.  The trunk's refuses descriptors
 * both ways (SO_PASSRIGHTS off, Linux 6.16).  0, or -1 with errno and
 * nothing open.  session_launch makes it; exposed for the tests.
 */
int	session_bus_pair(const struct session_config *cfg, int sv[2]);

/*
 * Launch a session.  Creates a socketpair for bus communication,
 * forks, enters namespaces, sets up the rootfs, and execs the
 * daemon with the bus fd.
 *
 * On success, returns the child PID and sets cfg->bus_fd to the
 * compositor's end of the socketpair.  Returns -1 on error.
 *
 * Requires CAP_SYS_ADMIN.
 */
pid_t	session_launch(struct session_config *cfg);

/*
 * Wait for a session to exit.  Returns the exit status (as from
 * waitpid), or -1 on error.
 */
int	session_wait(pid_t pid);

/*
 * Wait up to grace_ms for a session to end itself (told to by its
 * SHUTDOWN; 0 for one never told), then send SIGTERM, wait up to
 * timeout_ms for exit, then SIGKILL if still alive.  Returns 0 if
 * exited, -1 on error.
 * A session that already ended, or is no child of ours, is not
 * signalled.  *statusp, when not NULL, is the session's own end: the
 * wait status reaped before the SIGTERM, or after it by anything but
 * the signals sent; -1 when the end was ours or another reaper's.  A
 * caller that takes it names the end itself: the reaped pid's line is
 * logged only when statusp is NULL.
 */
int	session_kill(pid_t pid, int grace_ms, int timeout_ms, int *statusp);

/*
 * Clean up a session's cgroup directory.  Call after session_wait()
 * or session_kill().  Returns 0 on success, -1 on error.
 * Harmless if no cgroup was created (returns 0).
 */
int	session_cleanup(const char *name);
/*
 * The cgroup name under root (SESSION_CGROUP_ROOT, _GFX_ROOT,
 * _GFXVM_ROOT) again, for one that stayed: its tasks killed, one rmdir,
 * no wait and nothing said.  0 gone, or -1.
 */
int	session_cgroup_gone(const char *root, const char *name);
/*
 * Every session's, vmm-gfx's and gfx VM's cgroup a run before left -- a
 * monitor that died, byol's -- its tasks killed, removed, each said:
 * the monitor's, at its start, before any session.  Only when the
 * cgroups are its own: SESSION_CGROUP_ROOT's SESSION_CGROUP_OWNER names
 * no other monitor that runs; it names this one after.  One that stays
 * is given to stays, with the uid of a task in it (0 none read), to be
 * held till it goes.  The count found; -1 said.
 */
#define SESSION_CGROUP_OWNER	"trusted.scrotwm.monitor"
int	session_cgroups_left(void (*stays)(const char *, const char *,
	    uid_t));
/* The same for the vmm-gfx of the VM name, under SESSION_CGROUP_GFX_ROOT. */
int	session_gfx_cleanup(const char *name);
/* The cgroup root a session of kind is under: the sessions', or vmm-gfx's. */
const char	*session_cgroup_root(int kind);
/*
 * Whether the session name's cgroup, under SESSION_CGROUP_ROOT, counts an
 * out of memory kill (memory.events oom_kill): its memory.max in MiB, at
 * least 1; else 0, no cgroup too.
 */
uint32_t	session_cgroup_oom(const char *name);
/*
 * cfg's memory.max, bytes: its cg_mem_max, and for a monitor's VM (the
 * net VM, the screen VM, the gfx VM, the backup) the kernel and initrd
 * its VMM reads to boot it, whose page cache the cgroup is charged for,
 * from the descriptors it is given.  A limit summed from what it holds,
 * not a guess.
 */
uint64_t	session_mem_max(const struct session_config *cfg);
/* The root cfg's cgroup is under: the gfx VM role's, or its kind's. */
const char	*session_cfg_cgroup_root(const struct session_config *cfg);
/* The same for one of the gfx VM's, under SESSION_CGROUP_GFXVM_ROOT. */
int	session_gfxvm_cleanup(const char *name);
/*
 * The gfx VM role's parent cgroup, made when not there, its memory
 * controller on for its children, and its memory.max bytes.  0 or -1.
 */
int	session_gfxvm_parent(uint64_t bytes);
/* memory.max of the cgroup name under root, bytes.  0 or -1. */
int	session_cgroup_mem_max(const char *root, const char *name,
	    uint64_t bytes);
/*
 * dom0's floor, under the cgroup v2 root: its cgroup,
 * SESSION_CGROUP_DOM0_NAME, made with memory.min SESSION_DOM0_MEM_MIN and
 * pid moved into it, and SESSION_CGROUP_GFX_NAME made with memory.max
 * host, the host's memory in bytes, less that.  0, or -1 when host is not
 * above the floor or a step fails.
 */
int	session_dom0_floor(const char *root, uint64_t host, pid_t pid);

#endif /* _SESSION_H_ */
