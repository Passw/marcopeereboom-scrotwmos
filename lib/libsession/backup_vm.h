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

#ifndef _BACKUP_VM_H_
#define _BACKUP_VM_H_

/*
 * backup_vm -- dom0's end of the backup VM's bus (vmm/backup_wire.h;
 * doc/design-timemachine-place.md, "The backup VM"): its commands, each
 * one record out and one REPLY back, every byte of a reply held to what
 * the command allows; and, for rescue and the tests, the VM started by
 * swm-vmm in its backup VM mode (-p), standalone, from the tree's signed
 * index.  The monitor launches its own as it launches any VM and drives
 * it with the same calls.
 *
 * Each call returns a BACKUP_* code, or -1 when the VM sent no reply or
 * one out of shape: the caller kills it then.
 */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "vmm/backup_wire.h"

/*
 * ms holds each message whole, out or back (a PROGRESS is one, so each
 * restarts it); by_ms is the job's end on CLOCK_MONOTONIC:
 * past it every call fails, and late says so; a job with none (0) is
 * refused before a word to the VM.
 */
struct backup_vm {
	pid_t	pid;		/* -1 when not ours to reap */
	int	bus;		/* dom0's end */
	int	ms;		/* a message's limit */
	char	*buf;		/* a reply's payload, BACKUP_PAYLOAD_MAX */
	uint64_t by_ms;		/* the job's end; 0 refused */
	int	late;		/* by_ms passed */
	uint32_t beats;		/* PROGRESS heard: test_mon_place's suspend leg */
};

/*
 * swm-vmm as the backup VM from the tree at root: its swm-vmm (bin/, or
 * a build's build/vmm/) booting the backup blob its signed index names
 * (kernel_blob.h), held to its digest (-k -B -K, as the monitor launches
 * a VM): place_fd its place disk (-1 none: a network place), point_fd
 * its point (-1 none), log its console's file (-1 dom0's stderr); its
 * stdin /dev/null.  The fds are the caller's, still open after: swm-vmm's
 * lease on a disk is its open file's, so it lasts until the caller
 * closes it too.  0, or -1 with why in err.
 */
int	backup_vm_start_tree(struct backup_vm *vm, const char *root,
	    int place_fd, int point_fd, int log, char *err, size_t errlen);
/*
 * The same with a NIC for an NFS or SMB target: net_fd its tap (the
 * caller's, open after), netip the kernel's ip= value ("<client>::<gw>:
 * <mask>:::off"): the VM's network as the caller gives it.
 */
int	backup_vm_start_tree_net(struct backup_vm *vm, const char *root,
	    int place_fd, int point_fd, int log, int net_fd, const char *netip,
	    char *err, size_t errlen);
/* DONE, then the VM gone of itself within the reply's limit.  0, or -1. */
int	backup_vm_done(struct backup_vm *vm);
/* The VM killed and reaped, its bus closed. */
void	backup_vm_kill(struct backup_vm *vm);
/* The bus of a VM the caller launched: for the monitor's. */
int	backup_vm_attach(struct backup_vm *vm, int bus);
/*
 * byol's place agent (ttd-place, case
 * 9) on the box, where dom0 boots its backup VM: prog exec'd with disk
 * ("-" none) its argument, point_fd at fd 3 (-1 none), its end of a
 * socketpair's bus at fd 4, nothing else of the caller's, its signals the
 * default.  Its pid and *bus, or -1.  ttd's, for libtt's jobs.
 */
pid_t	backup_agent_spawn(const char *prog, const char *disk, int point_fd,
	    int *bus);
/*
 * backup_agent_spawn on the place disk disk_fd's whole disk (its name,
 * backup_disk_name; -1 none, "-"), point_fd its point: its pid and
 * *bus, or -1 (errno).  ttd's, for libtt's jobs, and backup_agent_start's.
 */
pid_t	backup_agent_on(const char *prog, int disk_fd, int point_fd,
	    int *bus);
/*
 * backup_agent_spawn's agent on the place disk disk_fd (-1 a network
 * place's), as backup_vm_start's VM: vm attached to its bus, vm->pid its.
 * The caller closes disk_fd before a MOUNT: the agent mounts the disk.
 * 0, or -1 said in err.  swmtool's, for byol's restore.
 */
int	backup_agent_start(struct backup_vm *vm, const char *prog,
	    int disk_fd, char *err, size_t errlen);
/* The whole disk fd is, its name under /sys/block, into out.  0, or -1. */
int	backup_disk_name(int fd, char *out, size_t len);

/*
 * One command: p1 and p2 its payload; the reply's fixed part into *r,
 * at most max bytes after it into vm->buf, their count *extra.
 */
int	backup_vm_cmd(struct backup_vm *vm, uint16_t type, const void *p1,
	    size_t l1, const void *p2, size_t l2, struct backup_reply *r,
	    size_t *extra, uint32_t max);

/*
 * MOUNT a USB place: uuid "" for the one file system on the disk, whose
 * UUID then lands in uuid_out (BACKUP_UUID_TEXT).  r's flags the probe's.
 * A copy's mount: the probe, the lock, the sweep.
 */
int	backup_vm_mount_usb(struct backup_vm *vm, const char *uuid,
	    const char *path, struct backup_reply *r, char *uuid_out);
/*
 * MOUNT an NFS target ("<IP>:/<export>[/<dir>]") or an SMB one
 * ("//<IP>/<share>[/<dir>]", user and pass its account's).
 */
int	backup_vm_mount_net(struct backup_vm *vm, unsigned kind,
	    const char *addr, const char *user, const char *pass,
	    struct backup_reply *r);
/*
 * The same with MOUNT's flags: BACKUP_MOUNT_RO reads the place only (no
 * probe, lock or sweep, the file system read-only; r's flags 0), so a
 * full, capped or read-only place lists and restores, and PUT, UNLINK,
 * COPY and PUBLISH answer BAD; BACKUP_MOUNT_MAKE (place init's) makes
 * the path's directories that are not there.  A network place's path is
 * beneath its address, as a disk's is beneath its file system.
 */
int	backup_vm_mount_usb_flags(struct backup_vm *vm, unsigned flags,
	    const char *uuid, const char *path, struct backup_reply *r,
	    char *uuid_out);
int	backup_vm_mount_net_flags(struct backup_vm *vm, unsigned flags,
	    unsigned kind, const char *addr, const char *path,
	    const char *user, const char *pass, struct backup_reply *r);
/* GET name into out, at most max bytes, *len its length. */
int	backup_vm_get(struct backup_vm *vm, const char *name, void *out,
	    size_t max, size_t *len);
int	backup_vm_put(struct backup_vm *vm, const char *name, const void *p,
	    size_t len);
int	backup_vm_unlink(struct backup_vm *vm, const char *name);
/* LIST: the names into vm->buf, each NUL-ended, *len in all. */
int	backup_vm_list(struct backup_vm *vm, size_t *len);
/* READ len bytes of name at off, nothing cached, into out; *got. */
int	backup_vm_read(struct backup_vm *vm, const char *name, uint64_t off,
	    uint32_t len, void *out, uint32_t *got);
/*
 * COPY: c and its runs and manifest (c->nranges, c->manlen), written as
 * .part files, part their suffix; *written the bytes.
 */
int	backup_vm_copy(struct backup_vm *vm, const struct backup_copy *c,
	    const struct backup_range *r, const void *man,
	    char part[BACKUP_PART_LEN], uint64_t *written);
int	backup_vm_publish(struct backup_vm *vm, const char *name,
	    const char *part);

#endif /* _BACKUP_VM_H_ */
