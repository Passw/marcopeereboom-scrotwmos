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

#ifndef _MON_HANG_H_
#define _MON_HANG_H_

/*
 * mon_hang -- GPU hang blame's parser and join (doc/design-gpu-blame.md,
 * "Where the records come from", "The forms", "One hang from several
 * records", "From a pid to an owner"): a /dev/kmsg record's bytes, the
 * display GPU's address and driver in, a hang record or none out; hang
 * records joined into hangs; a pid into its owner.  The parse and the
 * join are pure code: no I/O, no clock, no global state; the owner map
 * reads <proc>/<pid> only.  The monitor reads the records and holds the
 * join's state and the grace table.
 */

#include "lib/libsession/session.h"	/* SESSION_NAME_MAX */

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

/* A pid in a record: 1 to PID_MAX_LIMIT (include/linux/threads.h). */
#define MON_HANG_PID_MAX	4194304U

/*
 * The join window on the records' kernel time, in microseconds: 1 s
 * until the measure gives twice its largest N-to-H gap, rounded up to a
 * whole second, when that is more ("One hang from several records").
 */
#define MON_HANG_JOIN_US	1000000ULL

/* The most records that wait in the join ("Bounds"). */
#define MON_HANG_WAIT_MAX	8

/* The most hangs one call of the join gives: each waiting one, and one. */
#define MON_HANG_EV_MAX		(MON_HANG_WAIT_MAX + 1)

/* What a record is ("The forms"). */
enum mon_hang_kind {
	MON_HANG_NONE = 0,	/* not a hang record: skipped, no line */
	MON_HANG_H,		/* the error state's line; pid 0: none */
	MON_HANG_N,		/* the guilty notice of a live process */
	MON_HANG_N0,		/* the guilty notice of a process gone */
	MON_HANG_F,		/* a full reset */
	MON_HANG_W,		/* a wedge */
	MON_HANG_BAD		/* the display GPU's i915, not understood */
};

/* A hang record. */
struct mon_hang_rec {
	enum mon_hang_kind	kind;
	uint32_t		pid;	/* 0: the record names none */
	uint64_t		usec;	/* the kernel's time of the record */
};

/*
 * Whether a record as /dev/kmsg gives it can be the kernel's: its header
 * starts with a digit from 0 to 7 and then ',', a pri of facility 0.
 * Every other record is a user's, skipped before any parse.
 */
int	mon_hang_kernel(const char *buf, size_t len);

/*
 * The record's kind, also in r->kind, and r filled.  A hang record only
 * when the record is the kernel's (facility 0), its dictionary is
 * exactly "SUBSYSTEM=pci" and "DEVICE=+pci:<addr>", its text starts
 * "<drv> <addr>: [drm] " with drv "i915", and the rest is one of the
 * forms, whole.  Such a record that starts "GPU HANG:", or ends
 * " context reset due to GPU hang", and does not parse is
 * MON_HANG_BAD.  The comm is never kept.
 */
enum mon_hang_kind	mon_hang_parse(const char *buf, size_t len,
			    const char *addr, const char *drv,
			    struct mon_hang_rec *r);

/* A record that waits in the join. */
struct mon_hang_wait {
	uint64_t	usec;
	uint32_t	pid;		/* 0: none, its hang not yet counted */
	uint8_t		notice;		/* 1: N or N0; 0: H */
	uint8_t		kind;		/* enum mon_hang_kind */
};

/* The join's state, which the monitor holds: zeroed to start. */
struct mon_hang_join {
	struct mon_hang_wait	w[MON_HANG_WAIT_MAX];
	size_t			n;
};

/* What the join gives. */
enum mon_hang_what {
	MON_HANG_HANG = 1,	/* one hang */
	MON_HANG_WEDGE		/* the GPU is wedged */
};

/* One hang, or the wedge. */
struct mon_hang_ev {
	enum mon_hang_what	what;
	enum mon_hang_kind	kind;	/* the hang's first record's */
	uint32_t		pid;	/* its owner's pid; 0: no one */
	uint64_t		usec;	/* when: its first record's time */
};

/*
 * A hang record into the join, in the order read: the hangs it makes,
 * at most MON_HANG_EV_MAX into ev, their count returned.  First every
 * waiting record past the window at r's time (mon_hang_expire).  An H
 * and an N of one pid within the window are one hang, counted at the
 * first; a record with no pid joins the oldest waiting record of the
 * other kind within the window, any pid's; each record joins at most
 * one.  A record with a pid that joins nothing is a hang at once; one
 * with no pid waits, a hang of no one at the window's end.  An F is a
 * hang of no one at once, a W the wedge, a BAD a hang of no one at once.
 * A record past MON_HANG_WAIT_MAX waiting puts out the oldest, counted
 * as it stands.  MON_HANG_NONE gives nothing.
 */
size_t	mon_hang_join(struct mon_hang_join *j, const struct mon_hang_rec *r,
	    struct mon_hang_ev ev[MON_HANG_EV_MAX]);

/*
 * The waiting records past the window at now, the kernel's time: each
 * with no pid that joined nothing a hang of no one, into ev (at most
 * MON_HANG_WAIT_MAX), their count returned; the rest dropped.
 */
size_t	mon_hang_expire(struct mon_hang_join *j, uint64_t now,
	    struct mon_hang_ev ev[MON_HANG_WAIT_MAX]);

/*
 * The grace table ("From a pid to an owner"): the last
 * MON_HANG_GRACE_MAX vmm-gfx pids the monitor reaped, each its VM's for
 * MON_HANG_GRACE_MS of the monitor's clock, used only for a pid not in
 * /proc.  It covers the records that come after the reap.
 */
#define MON_HANG_GRACE_MAX	64
#define MON_HANG_GRACE_MS	10000

struct mon_hang_reaped {
	uint32_t	pid;		/* 0: an empty entry */
	uint64_t	ms;		/* the reap, the monitor's clock */
	char		name[SESSION_NAME_MAX];	/* its VM */
};

/* Zeroed to start; the oldest entry goes at the 65th reap. */
struct mon_hang_grace {
	struct mon_hang_reaped	r[MON_HANG_GRACE_MAX];
	size_t			next;
};

/* A vmm-gfx of the VM name reaped at ms, the monitor's clock. */
void	mon_hang_grace_add(struct mon_hang_grace *g, uint32_t pid,
	    const char *name, uint64_t ms);

/* One session as the owner map sees it: a slot of the monitor's. */
struct mon_hang_sess {
	const char	*name;		/* NULL: an empty slot */
	int		 vm;		/* 1: a VM; 0: a container */
	int		 live;		/* it runs */
	uint32_t	 gfx;		/* its vmm-gfx not reaped; 0: none */
	/*
	 * A client of the gfx VM: its slot, 1 to GFXVM_GFX_UIDS, and gfx
	 * that slot's vmm-gfx in dom0 (doc/design-gfx-vm.md, decision 9);
	 * 0 none.
	 */
	int		 gfxvm;
};

/* Whose a hang is. */
enum mon_hang_who {
	MON_HANG_NOONE = 0,
	MON_HANG_VM,
	MON_HANG_CONTAINER,
	MON_HANG_DOM0,
	MON_HANG_SCREEN		/* the screen VM's vmm-gfx */
};

struct mon_hang_owner {
	enum mon_hang_who	who;
	int			slot;	/* the session's; -1 none or grace */
	int			grace;	/* named through the grace table */
	/* The VM's or the container's name. */
	char			name[SESSION_NAME_MAX];
};

/*
 * The owner of pid at once, as the record is read (decision 3): a
 * vmm-gfx of s the monitor has not reaped, that VM; else the one line of
 * <proc>/<pid>/cgroup: "0::/scrotwm-gfx/<name>" that VM when its
 * vmm-gfx is live and <proc>/<pid>/status's Tgid: is its pid,
 * "0::/scrotwm-gfxvm/gfxvm-slot<n>" the client in that slot the same way,
 * "0::/scrotwm/<name>" or a path below it that container when it is
 * live and a container, "0::/" dom0, all else no one; else, with no
 * <proc>/<pid> at all, a vmm-gfx reaped within MON_HANG_GRACE_MS of now
 * its VM; else no one.  pid 0 is no one.  Never the comm, never a uid.
 * At most two reads, each bounded.  The screen VM's vmm-gfx, screen (0:
 * none; doc/design-gfx-all-vm.md, "Hangs"), is MON_HANG_SCREEN the same
 * three ways: its pid, "0::/scrotwm-gfx/screen-gfx" with its Tgid:, and
 * the grace table's SCREEN_NAME.
 */
void	mon_hang_owner(const char *proc, uint32_t pid,
	    const struct mon_hang_sess *s, size_t ns, uint32_t screen,
	    const struct mon_hang_grace *g, uint64_t now_ms,
	    struct mon_hang_owner *o);

/*
 * What a hang does ("What a hang does", "The take", "The trip"): on the
 * records' kernel time (decision 10), a hang's time its first record's.
 * A VM's third hang within MON_HANG_MINUTE_US, or its sixth within
 * MON_HANG_TEN_US, takes its GPU; dom0's and no one's third within
 * MON_HANG_MINUTE_US, or a wedge, trips every VM's shared path.
 */
#define MON_HANG_MINUTE_US	60000000ULL
#define MON_HANG_TEN_US		600000000ULL
#define MON_HANG_VM_KEEP	6	/* a VM's last hang times kept */
#define MON_HANG_NOONE_KEEP	3	/* dom0's and no one's */

/* What the monitor does for a hang, beside its line: bits. */
#define MON_HANG_DO_BAND	0x1	/* ALERT_GPU_HANG, the first */
#define MON_HANG_DO_TAKE	0x2	/* ALERT_GPU_TAKEN, vmm-gfx killed */
#define MON_HANG_DO_TRIP	0x4	/* ALERT_GPU_HANGS_OFF, every one */

/* A session's hangs, VM or container: zeroed at each launch. */
struct mon_hang_tally {
	uint64_t	t[MON_HANG_VM_KEEP];	/* oldest first */
	size_t		n;
	int		banded;			/* its ALERT_GPU_HANG raised */
	int		taken;			/* its GPU taken */
};

/* dom0's and no one's hangs, and the trip: zeroed at the monitor's start. */
struct mon_hang_trip {
	uint64_t	t[MON_HANG_NOONE_KEEP];
	size_t		n;
	int		tripped;		/* never cleared, once set */
};

/*
 * A VM's hang at usec: MON_HANG_DO_BAND at its first, MON_HANG_DO_TAKE
 * at the take, once; nothing after the take.  *minute: its hangs in the
 * last minute, this one with them.
 */
int	mon_hang_count_vm(struct mon_hang_tally *t, uint64_t usec,
	    unsigned *minute);
/* A container's hang: MON_HANG_DO_BAND at its first; never a take. */
int	mon_hang_count_container(struct mon_hang_tally *t, uint64_t usec,
	    unsigned *minute);
/* dom0's or no one's hang: MON_HANG_DO_TRIP at the trip, once. */
int	mon_hang_count_noone(struct mon_hang_trip *tr, uint64_t usec,
	    unsigned *minute);
/* A wedge: MON_HANG_DO_TRIP at once, unless tripped. */
int	mon_hang_count_wedge(struct mon_hang_trip *tr);

/*
 * The vmm-gfx ends the monitor made or saw, each on its clock: an H with
 * no pid that joins nothing within MON_HANG_END_MS after one is the
 * capture of a hang whose owner just ended, logged and not counted, at
 * most one for each end ("One hang from several records").
 */
#define MON_HANG_END_MS		10000

struct mon_hang_ends {
	uint64_t	ms[MON_HANG_GRACE_MAX];
	uint8_t		live[MON_HANG_GRACE_MAX];	/* not yet used */
	size_t		next;
};

void	mon_hang_end_add(struct mon_hang_ends *e, uint64_t ms);
/* 1, and that end used, when one within MON_HANG_END_MS of now waits. */
int	mon_hang_end_take(struct mon_hang_ends *e, uint64_t now_ms);

/*
 * The reader ("Where the records come from"): at most MON_HANG_PASS
 * records a pass from fd, one a read into MON_HANG_REC_MAX, each to fn.
 * EAGAIN ends the pass; EPIPE, records lost, adds one to *lost and reads
 * on from the oldest left; EINVAL skips one record; EINTR reads again.
 * rd is read(2) but for a test.  The records given, or -1 on any other
 * error or an end, when the monitor closes the reader.
 */
#define MON_HANG_PASS		256
#define MON_HANG_REC_MAX	8192

typedef ssize_t	(*mon_hang_read_fn)(int, void *, size_t);

ssize_t	mon_hang_drain(int fd, mon_hang_read_fn rd,
	    void (*fn)(const char *, size_t, void *), void *arg,
	    unsigned *lost);

#endif /* _MON_HANG_H_ */
