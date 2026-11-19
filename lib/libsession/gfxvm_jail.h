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

#ifndef _GFXVM_JAIL_H_
#define _GFXVM_JAIL_H_

/*
 * gfxvm_jail -- a vmm-gfx's jail in the gfx VM, made by its PID 1
 * (doc/design-gfx-vm.md, decisions 26 and 27): one a slot, its cgroup
 * written before its child joins, the child in namespaces of its own on
 * an empty root, the slot's uid, no capability, vmm-gfx run by the
 * descriptor opened before the pivot.  PID 1 runs it as root; the agent,
 * caged, only asks (gfxvm_agent.h).  Its steps against dom0's
 * (lib/libsession/session.c, a vmm-gfx's launch):
 *
 *	step			dom0's			the gfx VM's
 *	cgroup			memory.max, pids.max,	the same, and
 *				cpu.max			memory.oom.group 1
 *	namespaces		mount, IPC, UTS, cgroup, the same, and PID
 *				net
 *	root			the render node and	a tmpfs, pivot_root, the
 *				a sysfs subset		slot's node and a sysfs
 *							subset
 *	uid			SESSION_GFX_UID(slot)	GFXVM_UID(slot)
 *	groups			the render node's	none: the node is the
 *							slot uid's, 0600
 *	capabilities		none			none
 *	NO_NEW_PRIVS		yes			yes
 *	parent-death signal	SIGKILL			SIGKILL
 *	RLIMIT_CORE		0			0
 *	RLIMIT_NOFILE		GFX_NOFILE		GFX_NOFILE
 *	environment		none			none
 *	descriptors		its own, stdio kept	its socket; stdin and
 *							stdout /dev/null,
 *							stderr a pipe PID 1
 *							relays
 *	exec			by descriptor		by descriptor
 *	seccomp			vmm-gfx's own		vmm-gfx's own
 *
 * The PID namespace is the gfx VM's addition (decision 26): a slot's
 * uid already keeps its signals from another slot's vmm-gfx, and in a
 * namespace of its own it names no process but its own.  The child that
 * unshares it
 * stays, waiting, as the namespace's PID 1's parent, so the parent-death
 * signal holds; PID 1 kills it, and the cgroup holds the rest.
 */

#include <sys/types.h>

#include <stdint.h>

#include "lib/libsession/session_uid.h"
#include "vmm/vgpu_trunk.h"

/* The slots' uids, dom0's vmm-gfx uids' first: none root, none a user's. */
#define GFXVM_UID_BASE		SESSION_GFX_UID_BASE
#define GFXVM_UID(slot)		(GFXVM_UID_BASE + (unsigned)(slot))

_Static_assert(GFXVM_UID_BASE > 0 &&
    GFXVM_UID_BASE + GFXVM_SLOTS < SESSION_UID_FLOOR,
    "a slot's uid would be root's or a user's");

/* The gfx VM's cgroup of the jails, and how long a slot's end may take. */
#define GFXVM_CG_ROOT		"/sys/fs/cgroup/gfx"
#define GFXVM_KILL_MS		5000

/* The jail's child steps: a code a failed one exits with, distinct. */
#define GFXVM_JAIL_EXIT_CGROUP	121
#define GFXVM_JAIL_EXIT_NS	122
#define GFXVM_JAIL_EXIT_ROOT	123
#define GFXVM_JAIL_EXIT_ID	124
#define GFXVM_JAIL_EXIT_EXEC	125

/*
 * PID 1's cgroup of the jails, under the cgroup2 mount at its parent:
 * the memory, pids and cpu controllers on for the slots, the parent's
 * subtree_control written only when it lacks one.  0 or -1.
 */
int	gfxvm_jail_init(const char *root);

/*
 * A jail for slot, its cgroup made new under root: memory.max ram and
 * the slot's host-visible region, pids.max, cpu.max cpu percent of one
 * CPU or max for 0, read back, memory.oom.group 1; then the child, which
 * keeps fd as its 3, log as its stderr (-1: /dev/null, as stdin and
 * stdout are), and nothing else, and execs exe (a descriptor, as
 * from O_PATH) with argv and no environment, in a root empty but for
 * render node minor and its sysfs subset (-1: none, as a test's fake
 * vmm-gfx has).  The child's pid, the child in the cgroup already, so
 * a stop or a kill at once takes it; or -1 with nothing left running
 * and the cgroup gone.
 */
pid_t	gfxvm_jail_start(const char *root, int slot, uint64_t ram,
	    uint32_t cpu, int exe, int fd, int log, char *const argv[],
	    int minor);

/*
 * The slot's jail killed (cgroup.kill), not waited for: the agent's DEL
 * and each end of a vmm-gfx.  0, or -1 when the kill would not go.  A
 * slot with no cgroup is 0.
 */
int	gfxvm_jail_kill(const char *root, int slot);

/*
 * A killed slot's cgroup removed once it has emptied: PID 1's tick, for
 * the slots it killed alone (a new slot's is empty until its child
 * joins).  1 when the slot has none left, else 0.
 */
int	gfxvm_jail_reap(const char *root, int slot);

/*
 * The slot's jail ended: its cgroup killed (cgroup.kill), waited empty
 * for GFXVM_KILL_MS at most, and removed.  0, or -1 when it did not
 * empty in time, or would not go.  A slot with no cgroup is 0.
 */
int	gfxvm_jail_stop(const char *root, int slot);

#endif
