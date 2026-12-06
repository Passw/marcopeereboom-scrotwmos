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
 * test_travel -- time travel on the installed box, end to end, through
 * its home's points and a USB backup place: ten boots of a copy of a
 * disk the install proof laid down, each an hour after the last by the
 * guest's clock (qemu_console --rtc: no kvmclock, the CMOS clock set) and
 * none on a network, so no NTP steps it back.  Each boot of the first
 * world takes a point of its hour as the home mounts (its log live, the
 * freeze a clean one), before the session writes; then MOD+Shift+F6 adds
 * that hour to ~/travel.log.  The place,
 * a USB disk with an XFS, is made the world's on the host first as rescue
 * makes one (swmtool place init, its ttvm booted from this tree).
 *
 *   travel    boots 0-3, the place in from power-on: each point holds
 *             travel.log as its boot left it, its power-down point (the
 *             hours pressed, its own last, in order); each copied to the
 *             place ("monitor: place: copied") before the press, as the
 *             boot found it, and read back off it, the password alone
 *             (swmtool place open);
 *             boot 0's whole copy scrubbed, boots 1-3 (and 12) in its day
 *             not, each a delta on a clean base, not read back first
 *   hotplug   boot 4 with the place out; then plugged (QMP device_add)
 *             past the boot's window, taken as the install's answer says
 *             (allow_hotplug=1), copied, read back
 *   pulled    boot 5: the disk pulled (QMP device_del) while the job
 *             runs, once the copy is being written: "the place's disk was
 *             pulled", no copy of that hour;
 *             boot 6 with it in: a delta copy (the unclean record's base
 *             read whole first, never "whole"), read back, and every copy
 *             before it still reads back
 *   powercut  boot 7: the power cut (QMP quit) while the job runs,
 *             before its MOD+Shift+F6, so hour 7 has no copy; boot 8: the
 *             home mounted, its log replayed (the point waits
 *             for the mount), so a point of it, the same files as hour
 *             7's, copied then (its power-down point after the press),
 *             a delta, its base read back first (the cut left the
 *             record unclean), every copy before it still reads back
 *   decoy     boot 9, the decoy world, the place in: no ttvm, and
 *             the place's bytes the same after as before
 *   f11 off   after the read back, boot 10: F11 (MOD+F11), o, the
 *             screen's password: points off, set in F11; boot 11: still
 *             off, read from the record, no point taken; F11's d, the
 *             password: every point goes
 *   f11 on    boot 11 again: F11's o, y: on; boot 12: on from the
 *             record, a point taken, and its copy whole, the anchor gone
 *             with the points
 *   f11 mount boot 12 again: F11's m mounts its point in the session
 *             at /points/<hour>, MOD+Shift+F5 copies its travel.log
 *             into the home, u unmounts it: the copy is the home's
 *             travel.log before that boot's press; then s, the share's
 *             point of the hour mounted at /points/share/<hour> and
 *             unmounted, and the share's copy at ab's place, in its
 *             directory share/: rescue's place open --share opens it
 *             with the place's password, place restore --share puts
 *             it back, and boot 14 mounts the share
 *   f11 place boot 13, rescue, a blank XFS disk in, no place in its
 *             record: F11's p, the disk, Enter, the password: the place
 *             made, the hour's point copied to it whole, and read back
 *             off it with rescue's password alone
 *   f7        allow_hotplug dropped from the first world's sealed config
 *             (an install's default); boot 14 with the place out, plugged
 *             past the boot's window: no ttvm until F7's r (scan)
 *             and Enter (accept); then copied, read back, the press boot
 *             12 made in it
 *   quiesce   boot 27 a minute before its hour, the place out: the hour
 *             passes with vm1's guest up, and vm1's point of it is taken
 *             with the guest's root frozen ("clean: the guest quiesced")
 *   root      boot 28 with the place in: ab's root copied after its home
 *             and the share's, beside ab's in its directory root, and
 *             place list --root lists it
 *   esp       a copy of the disk, its ESP's head zeroed, made again
 *             from its twin by swmtool esp restore (no password), and
 *             booted (30)
 *   devvm     dev_vm added to the first world's sealed config; boot 31
 *             with an xHCI with nothing on it (--usb-hcd) and the place
 *             in: the empty one held, gated and given whole to dev.vm,
 *             its agent's root hub authorizing none; a USB mouse plugged
 *             into it said on its bus, not authorized until F7's scan
 *             and accept, then its motion into the compositor as a
 *             program's; the place's stays the dom0's; dev_vm removed
 *             again after
 *   devnet    boot 32, dev_vm still on: a USB network adapter
 *             (--usb-net) plugged into dev.vm's xHCI, let in by F7 as
 *             a network adapter (no HID interface of it), its frames
 *             redirected to its port; F9's consent under the password,
 *             the monitor's gate open, the lease still on the
 *             PCI NIC; F5's v: dev.vm's link first, the lease on it; v
 *             again: on the NIC; the NIC's cable out, the lease on
 *             dev.vm's link; the adapter pulled, the gate shut; the
 *             cable in, the lease on the NIC
 *   hotdisk   boot 33, a blank USB disk plugged past the boot's window:
 *             F6 (MOD+F6), the disk, a (no how: it cannot be more space),
 *             the password: "made a hot-plug disk"; g, 1: "given to vm1,
 *             mounted there", vm1's MOD+Shift+F2 sees it XFS at
 *             /run/disk, its top the session's user's, and adds a line;
 *             F6's e: "safe to remove"; g again and the probe again: the
 *             line still there; the disk pulled while vm1 has it: "pulled
 *             while vm1 had it" and alert #01030001.  ab's MOD+Shift+F2
 *             copies the probe through /share into its home, read back
 *   foreign   boot 34, a USB disk with a GPT the host made, a FAT on its
 *             first partition, a file on it: g, 1: "given to vm1 as it
 *             is, mounted there", vm1 reads the file at /run/disk/1 and
 *             adds a line, the top its user's; e: "safe to remove"; the
 *             dom0 kernel asked the boot disk's table alone: its line
 *             for the boot disk, none for the USB disk's partition
 *   container boot 35, a blank USB disk made ours by F6 and the password,
 *             g, 4: the container ab's disk VM started, "given to ab,
 *             mounted there"; ab's MOD+Shift+F2 sees /run/disk as FUSE,
 *             its top ab's user's, and adds a line; e: "safe to remove"
 *   nfs       the rig's network (regress/netplace.c): the
 *             NFS server on its bridge, the box's uplink on tap1 leased
 *             by dhcp_serve (no time server: the clock stays the test's),
 *             the place NFS_ADDR, an address past the LAN this network
 *             forwards to the server (the net VM refuses 100.64.0.0/10,
 *             and the world reaches the internet, not the LAN).  Rescue
 *             makes it the world's (--tap tap2); boot 15 presses; boots
 *             16-18 each copied through the net VM, 17 and 18 deltas,
 *             each read back by rescue, its point's travel.log
 *   nonet     boot 19 with no uplink: "no network for ttvm",
 *             never "not there", no ttvm
 *   smb       the same rig and a disk of its own, the place SMB_ADDR,
 *             the share's account on rescue's line.  Boot 20 presses;
 *             21 copies whole through the net VM; 22, the same day, has
 *             today's copy (Samba here cannot reflink, so one whole copy
 *             a day); 23, the next day, copies whole again.  Rescue
 *             reads 21's and 23's back, its point's travel.log, and
 *             finds no copy of 22's
 *   newbox    a second install (TRAVEL_NEWBOX), the same world under keys
 *             of its own: rescue takes the NFS place's copy of 18 as its
 *             home (swmtool place restore).  24, on that disk: the home
 *             opens under the place's key, its first point is the copy,
 *             and copies go on to the place.  Rescue reads that one back,
 *             and the SMB place is refused: the world has a place
 *   sameback  the nfs disk takes its own place's copy of 18 back, older
 *             than its home.  25: the first point is that copy, copies go
 *             on, and the disk's points are still there, 19's as it was
 *   dr        (swmtool.8, "A dead box, a
 *             new box") the nfs disk the dead box, copies of the second
 *             install made before newbox boots it the new one.  Its
 *             phrase written down off the dead box (place phrase, on a
 *             terminal).  One copy made the world's by the phrase and its
 *             copies listed by it; the other by the password, the phrase's
 *             first words shown and taken, each image with a copy
 *             restored at its newest (ab's home and, copied at 25, its
 *             root), each with none said (box's and the VMs': no place),
 *             and booted (29): its home the copy, the sessions whose
 *             images are empty refused, saying so, a copy taken to the
 *             place and read back; newbox's install, booted, refused
 *
 * Every boot is checked by its exit, its log's wanted lines and its
 * forbidden ones; a leg not reached is a failure (tally's fixed plan),
 * never a pass.  The reads back are done here, in a mount namespace of
 * this run's own with /mnt its own: the disk's ESP and swmdata opened
 * read-only the stub's way (keys_open_disk, cryptsetup), the points and
 * the home under the home key, read-only, their logs not replayed.
 *
 * Root (losetup, cryptsetup, mounts) and KVM.  The disk is the caller's
 * copy, written by the boots; the scratch is in /var/tmp.
 *
 * usage: test_travel IMG OUTDIR
 *   env: SWM_WPASS1  the first world's (marco's) password
 *        SWM_WPASS2  its slot B's (marcob), the dr leg's
 *        SWM_WPASS3  the decoy's
 *        SWM_WPASS4  rescue's
 *        OVMF, OVMF_VARS  the firmware and its vars template
 *        TRAVEL_NEWBOX  the second install's disk, written by the leg
 *        TRAVEL_ONLY=nfs  the nfs, nonet, smb, newbox, sameback and dr
 *                         legs alone
 *        TRAVEL_ONLY=hotdisk  the hotdisk and foreign legs alone
 *        TRAVEL_ONLY=devvm  the devvm and devnet legs alone, a part of local
 *        TRAVEL_ONLY=local  every leg but those, the three parts apart
 *                         run at once on copies of one disk
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/libkeys/keys.h"	/* KEYS_PHRASE_WORDS */
#include "lib/libsession/session.h"	/* TTVM_NAME */
#include "regress/e2e.h"
#include "regress/netplace.h"
#include "regress/tally.h"

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PLAN		25
#define NFS_PLAN	6		/* TRAVEL_ONLY=nfs: its checks */
#define HOT_PLAN	4		/* TRAVEL_ONLY=hotdisk: its checks */
#define DEVVM_PLAN	2		/* TRAVEL_ONLY=devvm: its checks */
#define BOOTS		36
#define QZ_BOOT		27		/* the quiesce's: an hour passes in it */
#define ROOT_BOOT	28		/* the root's copy to the place */
#define DR_BOOT		29		/* dr: the dead box's world, restored */
#define ESP_BOOT	30		/* esp: a dead ESP made again */
#define DEVVM_BOOT	31		/* devvm: dev.vm given an empty xHCI */
/* The devvm leg's line, as an install that answered dev_vm = yes writes it. */
#define DEVVM_LINE	"dev_vm\t\t\t= 1\n"
/* qemu's usb-mouse in dev.vm, as the compositor says it (wl_devvm.c). */
#define DEVVM_MOUSE	"0627:0001 class 00, not authorized"
/* F7's accept of it in the monitor, then dev.vm's agent authorizing it. */
#define DEVVM_ACCEPT	"monitor: device dev.vm 1-1: accept: yes"
#define DEVVM_AUTH	"dev: 1-1 0627:0001 authorized"
/* Its motion, through dev.vm's bus into the compositor (wl_session.c). */
#define DEVVM_INPUT	"dev.vm: its first input, a program's"
#define HOT_BOOT	33		/* hotdisk: a blank disk made ours, given */
#define FAT_BOOT	34		/* foreign: a FAT given as it is */
#define CT_BOOT		35		/* container: a disk given through a VM */
#define DEVNET_BOOT	32		/* devnet: dev.vm's adapter the uplink */
/* qemu's usb-net in dev.vm, as the compositor says it, then let in. */
#define DEVNET_ADAPTER	"0525:a4a2 class 02, not authorized"
#define DEVNET_AUTH	"dev: 1-1 0525:a4a2 authorized, a network adapter: " \
			    "its HID interfaces not"
/* dev.vm's agent: its frames to its port (guest.c's dev_link). */
#define DEVNET_REDIRECT	"the adapter, its frames through the port"
/* F9's consent, the monitor's gate, then the net VM's lease on it. */
#define DEVNET_CONSENT	"dev.vm: the uplink's consent given in F9"
#define DEVNET_GATE	"dev.vm: its uplink 0525:a4a2 on the switch"
#define DEVNET_LEASE	"trunk: uplink: lease on wired NIC 00:00.0"
/* The PCI NIC's lease, the proof machine's 00:02.0. */
#define DEVNET_NIC	"trunk: uplink: lease on wired NIC 00:02.0"
/*
 * F5's v: dev.vm's link first, as PID 1 takes it; then last, the uplink
 * back on the PCI NIC.  A key's step reads the serial until the screen
 * is still, its reply with it, so each is a line said once.
 */
#define DEVNET_FIRST	"dev.vm's link first"
#define DEVNET_BACK	"net: uplink: wired (eth1)"
/* The adapter pulled: no device let in, the gate shut. */
#define DEVNET_OFF	"dev.vm: its uplink off the switch: not the one " \
			    "device let in"
/*
 * Down presses on F9's table to 00:1d.0 on the proof machine: its three
 * ROM records, then the NVMe, the stick's xHCI and the GPU before it.
 */
#define DEVNET_F9_DOWNS	6
#define SMB_BOOT	20		/* the smb leg's first */
#define SMB_END		24		/* past its last */
#define BOOT_S		900	/* a boot's deadline: qemu_console's own is 300 */
#define CMD_S		600	/* a host tool's: a restore reads the copy */
#define PLACE_SIZE	(4LL * 1024 * 1024 * 1024)
#define HOT_SIZE	(1LL * 1024 * 1024 * 1024)
#define WORLD		"marco"
#define SESSION		"ab"	/* marco's own session: its place's directory */
#define DECOY		"decoy"
#define RESCUE		"rescue"
/*
 * The session's spawn of MOD+Shift+F6's program (the hour added to
 * travel.log) and MOD+Shift+F5's (the mounted point's travel.log copied
 * to opened.probe), as its compositor logs the spawn: a press taken.
 */
#define F6_SPAWNED	"'date -u +%Y%m%dT%HZ >> \"$HOME/travel.log\"'"
#define F5_SPAWNED	"'cat /points/*T??Z/travel.log > "

static const char	*img, *outdir, *pass1, *pass2, *pass3, *pass4, *ovmf;
static const char	*ovmf_vars, *bplace;	/* bplace: the boot's place */
static char		 w[PATH_MAX], place[PATH_MAX + 32], pwf[PATH_MAX + 32];
static char		 place2[PATH_MAX + 32], pwf4[PATH_MAX + 32];
static char		 pwnew[PATH_MAX + 32];	/* place world's slot B line */
static char		 driver[PATH_MAX + 32], keys_open[PATH_MAX + 32];
static char		 swmtool[PATH_MAX + 32], tree[PATH_MAX];
static char		 hours[BOOTS][16];
static char		 nfsimg[PATH_MAX + 32];	/* nfs's disk: no place */
static char		 smbimg[PATH_MAX + 32];	/* smb's disk: no place */
static time_t		 t0;
static int		 nokvm;
static int		 only_nfs;	/* TRAVEL_ONLY=nfs */
static int		 only_local;	/* TRAVEL_ONLY=local */
static int		 only_hot;	/* TRAVEL_ONLY=hotdisk */
static int		 only_devvm;	/* TRAVEL_ONLY=devvm */

/* What a boot leaves: its log's path and whether it ran clean. */
struct boot {
	char	log[PATH_MAX + 32];
	int	ok;
	char	why[256];
};
static struct boot	 boots[BOOTS];

/* The points read back: an hour and its travel.log ("none": none). */
struct point {
	char	 hour[16];
	char	*text;
};
static struct point	 pts[64];
static int		 npts;
static int		 anchor_there;	/* read_back: an anchor there */
/* A VM session's disk's points read back: their hours alone. */
#define VM_SESSION	"vm1"
static char		 vmpts[64][16];
static int		 nvmpts;
static char		*home_text;
static char		 home_img[PATH_MAX + 128];	/* the world's home */

static void
say(struct boot *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void
say(struct boot *b, const char *fmt, ...)
{
	va_list	ap;

	if (b->why[0] != '\0')
		return;		/* the first reason is the one */
	va_start(ap, fmt);
	(void)vsnprintf(b->why, sizeof(b->why), fmt, ap);
	va_end(ap);
	b->ok = 0;
}

/* path's bytes, NUL-ended, in a buffer the caller frees; NULL none. */
static char *
slurp(const char *path)
{
	struct stat	 sb;
	char		*b;
	ssize_t		 n;
	int		 fd;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (NULL);
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    (b = malloc((size_t)sb.st_size + 1)) == NULL) {
		(void)close(fd);
		return (NULL);
	}
	n = read(fd, b, (size_t)sb.st_size);
	(void)close(fd);
	if (n != sb.st_size) {
		free(b);
		return (NULL);
	}
	b[n] = '\0';
	return (b);
}

static int
has(const char *path, const char *s)
{
	char	*b;
	int	 r;

	if ((b = slurp(path)) == NULL)
		return (0);
	r = strstr(b, s) != NULL;
	free(b);
	return (r);
}

/* The file's owner the operator's, so the caller reads it. */
static void
give(const char *path)
{
	const char	*u = getenv("SUDO_UID"), *g = getenv("SUDO_GID");

	if (u != NULL && g != NULL)
		(void)chown(path, (uid_t)atoi(u), (gid_t)atoi(g));
}

/* name on PATH (e2e_spawn execs a path), into out: 0, or -1. */
static int
on_path(const char *name, char *out, size_t len)
{
	const char	*p = getenv("PATH"), *e;
	size_t		 n;

	if (strchr(name, '/') != NULL) {
		(void)snprintf(out, len, "%s", name);
		return (0);
	}
	if (p == NULL)
		p = "/usr/sbin:/usr/bin:/sbin:/bin";
	for (; *p != '\0'; p = *e != '\0' ? e + 1 : e) {
		e = p + strcspn(p, ":");
		n = (size_t)(e - p);
		if ((size_t)snprintf(out, len, "%.*s/%s", (int)n, p, name) <
		    len && access(out, X_OK) == 0)
			return (0);
	}
	return (-1);
}

/*
 * argv run, its stdout and stderr into out (truncated; NULL none), PATH
 * and the extra env lines its environment, within secs.  With tty its
 * stdin and stdout are a pty's slave, a person at a terminal; typed
 * (NULL none) is its input, typed before it asks (so never at an
 * echo-off prompt, which flushes it), on the pty or else a pipe.  Its
 * exit status, E2E_TTY_LATE past the deadline or killed, -1 not started.
 */
static int
cmd_typed(const char *const *argv, const char *const *env, const char *out,
    int secs, const char *typed, int tty)
{
	struct e2e_tty	 t;
	char		 path[512], *envp[16], exe[PATH_MAX];
	const char	*av[160];
	int		 fd = -1, st, n = 0;

	for (st = 0; argv[st] != NULL &&
	    st < (int)(sizeof(av) / sizeof(av[0])) - 1; st++)
		av[st] = argv[st];
	av[st] = NULL;
	if (on_path(argv[0], exe, sizeof(exe)) != 0)
		return (-1);
	av[0] = exe;

	(void)snprintf(path, sizeof(path), "PATH=%s", getenv("PATH") != NULL ?
	    getenv("PATH") : "/usr/sbin:/usr/bin:/sbin:/bin");
	envp[n++] = path;
	for (; env != NULL && *env != NULL && n < 15; env++)
		envp[n++] = (char *)(uintptr_t)*env;
	envp[n] = NULL;
	if (out != NULL && (fd = open(out, O_WRONLY | O_CREAT | O_TRUNC |
	    O_CLOEXEC, 0600)) < 0)
		return (-1);
	memset(&t, 0, sizeof(t));
	t.argv = (char *const *)(uintptr_t)av;
	t.envp = envp;
	t.tty = tty ? E2E_TTY_IN | E2E_TTY_OUT : 0;
	t.first = typed;
	t.ms = secs * 1000;
	t.outfd = fd;
	st = e2e_tty_run(&t);
	if (fd >= 0) {
		(void)close(fd);
		give(out);
	}
	return (st);
}

/* cmd_typed's, nothing typed. */
static int
cmd(const char *const *argv, const char *const *env, const char *out,
    int secs)
{
	return (cmd_typed(argv, env, out, secs, NULL, 0));
}

/* A command's first line of output into buf: 0, or -1. */
static int
line_of(const char *const *argv, char *buf, size_t len)
{
	char	o[PATH_MAX + 32], *b;

	(void)snprintf(o, sizeof(o), "%s/line.out", w);
	if (cmd(argv, NULL, o, CMD_S) != 0 || (b = slurp(o)) == NULL)
		return (-1);
	b[strcspn(b, "\n")] = '\0';
	(void)snprintf(buf, len, "%s", b);
	free(b);
	return (buf[0] != '\0' ? 0 : -1);
}

/* A loop device on file, its partitions scanned: into dev.  0, -1. */
static int
attach(const char *file, int ro, char *dev, size_t len)
{
	return (line_of(ro ? (const char *[]){ "losetup", "-f", "--show",
	    "-P", "-r", file, NULL } : (const char *[]){ "losetup", "-f",
	    "--show", "-P", file, NULL }, dev, len));
}

static void
detach(const char *dev)
{
	(void)cmd((const char *[]){ "losetup", "-d", dev, NULL }, NULL, NULL,
	    CMD_S);
}

/*
 * The partition of loop dev named name (GPT), read off the device
 * (blkid -p), waited for: into out.  0, or -1.
 */
static int
part_named(const char *dev, const char *name, char *out, size_t len)
{
	char	p[PATH_MAX], got[64];
	int	i, n;

	for (n = 0; n < 50; n++) {
		for (i = 1; i <= 8; i++) {
			(void)snprintf(p, sizeof(p), "%sp%d", dev, i);
			if (access(p, F_OK) != 0)
				continue;
			if (line_of((const char *[]){ "blkid", "-p", "-o",
			    "value", "-s", "PART_ENTRY_NAME", p, NULL }, got,
			    sizeof(got)) == 0 && strcmp(got, name) == 0) {
				(void)strlcpy(out, p, len);
				return (0);
			}
		}
		e2e_sleep(100);
	}
	return (-1);
}

/* dst a copy of the disk src, its blocks shared where it can: 0, or -1. */
static int
disk_copy(const char *src, const char *dst)
{
	return (cmd((const char *[]){ "cp", "--reflink=auto",
	    "--sparse=always", src, dst, NULL }, NULL, NULL, CMD_S) != 0 ?
	    -1 : 0);
}

/*
 * The disk opened as the stub opens it: its loop, the ESP at w/esp
 * (read-only), the disk key (and the home key) off it with the world's
 * password, swmdata mapped and mounted at w/sd, read-only unless rw.
 */
struct disk {
	char	loop[64], esp[80], sd[80], map[64];
	int	esp_on, map_on, sd_on;
};

static void
disk_close(struct disk *d)
{
	char	p[PATH_MAX + 32];

	(void)snprintf(p, sizeof(p), "%s/sd", w);
	if (d->sd_on)
		(void)umount(p);
	if (d->map_on)
		(void)cmd((const char *[]){ "cryptsetup", "close", d->map,
		    NULL }, NULL, NULL, CMD_S);
	(void)snprintf(p, sizeof(p), "%s/esp", w);
	if (d->esp_on)
		(void)umount(p);
	if (d->loop[0] != '\0')
		detach(d->loop);
	(void)snprintf(p, sizeof(p), "%s/disk.key", w);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/home.key", w);
	(void)unlink(p);
	memset(d, 0, sizeof(*d));
}

static int
disk_open(struct disk *d, int rw, int home, const char *out)
{
	char	esp[PATH_MAX + 32], sd[PATH_MAX + 32], key[PATH_MAX + 32];
	char	hkey[PATH_MAX + 32], dm[128], penv[160];

	memset(d, 0, sizeof(*d));
	(void)snprintf(esp, sizeof(esp), "%s/esp", w);
	(void)snprintf(sd, sizeof(sd), "%s/sd", w);
	(void)snprintf(key, sizeof(key), "%s/disk.key", w);
	(void)snprintf(hkey, sizeof(hkey), "%s/home.key", w);
	(void)snprintf(d->map, sizeof(d->map), "swm-travel-%d", (int)getpid());
	(void)snprintf(penv, sizeof(penv), "SWM_WPASS=%s", pass1);
	if (attach(img, !rw, d->loop, sizeof(d->loop)) != 0 ||
	    part_named(d->loop, "swmdata", d->sd, sizeof(d->sd)) != 0) {
		printf("    the disk: no loop, or no swmdata on it\n");
		disk_close(d);
		return (-1);
	}
	(void)snprintf(d->esp, sizeof(d->esp), "%sp1", d->loop);
	if (mount(d->esp, esp, "vfat", MS_RDONLY | MS_NODEV | MS_NOSUID |
	    MS_NOEXEC, NULL) != 0) {
		printf("    the ESP %s: %s\n", d->esp, strerror(errno));
		goto fail;
	}
	d->esp_on = 1;
	if (cmd((const char *[]){ keys_open, esp, WORLD, key, home ? hkey :
	    NULL, NULL }, (const char *[]){ penv, NULL }, out, CMD_S) != 0) {
		printf("    keys_open_disk failed (see %s)\n", out);
		goto fail;
	}
	if (rw) {
		/* swmtool mounts the ESP itself. */
		(void)umount(esp);
		d->esp_on = 0;
	}
	if (cmd(rw ? (const char *[]){ "cryptsetup", "open", "--type",
	    "luks2", "--volume-key-file", key, d->sd, d->map, NULL } :
	    (const char *[]){ "cryptsetup", "open", "--readonly", "--type",
	    "luks2", "--volume-key-file", key, d->sd, d->map, NULL }, NULL,
	    out, CMD_S) != 0) {
		printf("    cryptsetup open %s failed (see %s)\n", d->sd, out);
		goto fail;
	}
	d->map_on = 1;
	(void)unlink(key);
	(void)snprintf(dm, sizeof(dm), "/dev/mapper/%s", d->map);
	if (mount(dm, sd, "xfs", (rw ? 0 : MS_RDONLY) | MS_NODEV | MS_NOSUID |
	    MS_NOEXEC | MS_NOSYMFOLLOW, rw ? "nouuid" : "norecovery,nouuid") != 0) {
		printf("    swmdata's mount: %s\n", strerror(errno));
		goto fail;
	}
	d->sd_on = 1;
	explicit_bzero(penv, sizeof(penv));
	return (0);
fail:
	explicit_bzero(penv, sizeof(penv));
	disk_close(d);
	return (-1);
}

/* A sparse file of size bytes at path, nothing in it, as a new disk: 0, -1. */
static int
blank_disk(const char *path, off_t size)
{
	int	fd, rc;

	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0644)) < 0)
		return (-1);
	rc = ftruncate(fd, size);
	if (close(fd) != 0)
		rc = -1;
	return (rc == 0 ? 0 : -1);
}

/*
 * The place: an XFS image with a directory backups, made the world's
 * by swmtool place init on the disk's store (its ESP the disk's, its
 * store and ESP mounts the hooks'), its ttvm this tree's.
 */
static int
place_init(void)
{
	static const char	 proto[] = "/\n0 0\nd--755 0 0\n"
				    "backups d--755 0 0\n$\n$\n";
	struct disk		 d;
	char			 pr[PATH_MAX + 32], out[PATH_MAX + 32];
	char			 pl[64], st[PATH_MAX + 64], efi[PATH_MAX + 64];
	char			 vl[PATH_MAX + 64];
	int			 fd, rc = -1;

	(void)snprintf(pr, sizeof(pr), "%s/place.proto", w);
	(void)snprintf(out, sizeof(out), "%s/place-init.out", outdir);
	(void)snprintf(st, sizeof(st), "SWM_STORE=%s/sd/images", w);
	(void)snprintf(efi, sizeof(efi), "SWM_EFI=%s/efi", w);
	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	if ((fd = open(pr, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0 ||
	    write(fd, proto, sizeof(proto) - 1) != sizeof(proto) - 1 ||
	    close(fd) != 0 ||
	    blank_disk(place, PLACE_SIZE) != 0 ||
	    cmd((const char *[]){ "mkfs.xfs", "-q", "-f", "-m", "reflink=1",
	    "-p", pr, place, NULL }, NULL, out, CMD_S) != 0) {
		printf("    the place's file system (see %s)\n", out);
		return (-1);
	}
	if (disk_open(&d, 1, 0, out) != 0)
		return (-1);
	if (attach(place, 0, pl, sizeof(pl)) == 0) {
		rc = cmd((const char *[]){ swmtool, "place", "init",
		    "--tree", tree, "--vmlog", vl, "--passwords", pwf, "--esp",
		    d.esp, WORLD, pl, "backups", NULL }, (const char *[]){ st,
		    efi, NULL }, out, CMD_S) == 0 && has(out,
		    "place: made at usb:") ? 0 : -1;
		detach(pl);
	}
	disk_close(&d);
	return (rc);
}

/*
 * nfs: the rig's network, dhcp_serve on its bridge, the place's address
 * forwarded to the server.  The process enters the rig's network
 * namespace (netplace_up): the last legs' alone.  0; 1 no server image
 * (make -C regress netplace-vm); -1 failed.
 */
#define NFS_ADDR	"nfs:198.51.100.2:/"
#define NFS_PATH	"n"		/* the export's NFS directory */
#define SMB_ADDR	"smb://" NETPLACE_SMB_USER "@198.51.100.2/place"
#define SMB_PATH	"s"		/* the share's directory */
static struct netplace	np;
static pid_t		dhcp_pid = -1;

static int
nfs_rig(void)
{
	char			 out[PATH_MAX + 32];
	char			 ds[PATH_MAX + 32], dl[PATH_MAX + 32], *sl;
	ssize_t			 n;
	int			 fd, k;

	(void)snprintf(out, sizeof(out), "%s/nfs-rig.out", outdir);
	/* dhcp_serve beside this binary, as the Makefile builds them. */
	if ((n = readlink("/proc/self/exe", ds, sizeof(ds) - 16)) <= 0)
		return (-1);
	ds[n] = '\0';
	if ((sl = strrchr(ds, '/')) == NULL)
		return (-1);
	(void)snprintf(sl + 1, (size_t)(ds + sizeof(ds) - sl - 1),
	    "dhcp_serve");
	(void)snprintf(dl, sizeof(dl), "%s/dhcp.log", outdir);
	if ((k = netplace_up(&np, w, tree)) != 0)
		return (k);
	/* The place's address to the server, its replies back through here. */
	if (cmd((const char *[]){ "ip", "addr", "add", "10.9.0.1/24", "dev",
	    "br0", NULL }, NULL, out, CMD_S) != 0 ||
	    (fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY |
	    O_CLOEXEC)) < 0 || write(fd, "1\n", 2) != 2 || close(fd) != 0 ||
	    cmd((const char *[]){ "iptables", "-t", "nat", "-A", "PREROUTING",
	    "-d", "198.51.100.2", "-j", "DNAT", "--to-destination",
	    NETPLACE_SRV, NULL }, NULL, out, CMD_S) != 0 ||
	    cmd((const char *[]){ "iptables", "-t", "nat", "-A", "POSTROUTING",
	    "-m", "conntrack", "--ctstate", "DNAT", "-j", "SNAT",
	    "--to-source", "100.127.250.1", NULL }, NULL, out, CMD_S) != 0)
		return (-1);
	if ((dhcp_pid = fork()) == 0) {
		if ((fd = open(dl, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execl(ds, ds, "br0", "nontp", "3600", "7200", (char *)NULL);
		_exit(127);
	}

	return (dhcp_pid > 0 ? 0 : -1);
}

static void
nfs_rig_down(void)
{
	int	st;

	if (dhcp_pid > 0) {
		(void)kill(dhcp_pid, SIGTERM);
		(void)waitpid(dhcp_pid, &st, 0);
		dhcp_pid = -1;
	}

	netplace_stop(&np, 0);
}

/* A network place, as rescue's line names it. */
struct netleg {
	const char	*name;		/* in the out files' names */
	const char	*addr, *path;
	int		 smb;		/* the share's account too */
};
static const struct netleg	nfs_leg_of = { "nfs", NFS_ADDR, NFS_PATH, 0 };
static const struct netleg	smb_leg_of = { "smb", SMB_ADDR, SMB_PATH, 1 };

/* --account's file, the share's account, root's: 0; -1. */
static int
acct_file(char *path, size_t len)
{
	int	fd;

	(void)snprintf(path, len, "%s/account", w);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0)
		return (-1);
	if (dprintf(fd, "%s %s\n", NETPLACE_SMB_USER, NETPLACE_SMB_PASS) < 0) {
		(void)close(fd);
		return (-1);
	}
	return (close(fd));
}

/*
 * A place_tool_net run's: SWM_FAULT, the options before the place, what
 * is typed (on a terminal with tty), and the out file it names.
 */
struct place_run {
	const char		*fault;
	const char *const	*opts;
	const char		*typed;
	int			 tty;
	char			 out[PATH_MAX + 32];
};

/*
 * The network place, rescue's way, its ttvm on tap2: verb init (made
 * the world's), restore (hour h's copy taken back) or world (the dead
 * box's world made this disk's), r the run's (NULL: none).  0 when it
 * did as want says ("!..." a refusal saying ...), else -1, its output
 * named.
 */
static int
place_tool_net(const struct netleg *l, const char *verb, const char *h,
    struct place_run *r, const char *want)
{
	static struct place_run	 none;
	static unsigned		 runs;
	struct disk		 d;
	char			 st[PATH_MAX + 64], efi[PATH_MAX + 64];
	char			 fault[64], vl[PATH_MAX + 64];
	char			 sw[PATH_MAX + 64];
	char			 ac[PATH_MAX + 32];
	const char		*av[32];
	size_t			 n = 0, k;
	int			 rc;

	if (r == NULL) {
		memset(&none, 0, sizeof(none));
		r = &none;
	}
	/* Each run its own: a later run of one verb and leg keeps this one. */
	(void)snprintf(r->out, sizeof(r->out), "%s/place-%s-%s%s.%u.out",
	    outdir, verb, l->name, r->fault != NULL ? "-fault" : "", ++runs);
	(void)snprintf(fault, sizeof(fault), "SWM_FAULT=%s", r->fault !=
	    NULL ? r->fault : "");
	(void)snprintf(st, sizeof(st), "SWM_STORE=%s/sd/images", w);
	(void)snprintf(sw, sizeof(sw), "SWM_SWMDATA=%s/sd", w);
	(void)snprintf(efi, sizeof(efi), "SWM_EFI=%s/efi", w);
	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	for (k = 0; r->opts != NULL && r->opts[k] != NULL; k++)
		;
	/* The fixed 15 (an SMB account's two), the options, four, a NULL. */
	if (15 + k + 4 + 1 > sizeof(av) / sizeof(av[0])) {
		printf("    place %s: %zu options, too many\n", verb, k);
		return (-1);
	}
	if (l->smb && acct_file(ac, sizeof(ac)) != 0)
		return (-1);
	if (disk_open(&d, 1, 0, r->out) != 0)
		return (-1);
	av[n++] = swmtool;
	av[n++] = "place";
	av[n++] = verb;
	av[n++] = "--tree";
	av[n++] = tree;
	av[n++] = "--vmlog";
	av[n++] = vl;
	av[n++] = "--passwords";
	av[n++] = pwf;
	av[n++] = "--esp";
	av[n++] = d.esp;
	av[n++] = "--tap";
	av[n++] = NETPLACE_TAP2;
	av[n++] = "--ip";
	av[n++] = NETPLACE_IP2;
	if (l->smb) {
		av[n++] = "--account";
		av[n++] = ac;
	}
	for (k = 0; r->opts != NULL && r->opts[k] != NULL; k++)
		av[n++] = r->opts[k];
	if (strcmp(verb, "init") == 0)
		av[n++] = WORLD;
	else if (strcmp(verb, "restore") == 0)
		av[n++] = h;
	av[n++] = l->addr;
	av[n++] = l->path;
	if (strcmp(verb, "init") != 0)
		av[n++] = WORLD;
	av[n] = NULL;
	rc = cmd_typed(av, (const char *[]){ st, sw, efi, fault, NULL }, r->out,
	    CMD_S, r->typed, r->tty);
	rc = want[0] == '!' ? (rc != 0 && has(r->out, want + 1) ? 0 : -1) :
	    rc == 0 && has(r->out, want) ? 0 : -1;
	if (rc != 0)
		printf("    place %s: see %s\n", verb, r->out);
	disk_close(&d);
	return (rc);
}

/* Hour h's copy off the network place, rescue's way (--tap tap2). */
static int
place_read_net(const struct netleg *l, const char *h, char **text)
{
	char		 out[PATH_MAX + 32], st[PATH_MAX + 32];
	char		 vl[PATH_MAX + 64], tl[PATH_MAX], ac[PATH_MAX + 32];
	const char	*av[28];
	int		 rc, n = 0;

	*text = NULL;
	(void)snprintf(out, sizeof(out), "%s/place-read-%s-%s.out", outdir,
	    l->name, h);
	(void)snprintf(st, sizeof(st), "%s/store", w);
	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	(void)snprintf(tl, sizeof(tl), "/mnt/%s/place/travel.log", WORLD);
	if (l->smb && acct_file(ac, sizeof(ac)) != 0)
		return (-1);
	av[n++] = swmtool;
	av[n++] = "place";
	av[n++] = "open";
	av[n++] = "--tree";
	av[n++] = tree;
	av[n++] = "--vmlog";
	av[n++] = vl;
	av[n++] = "--passwords";
	av[n++] = pwf;
	av[n++] = "--store";
	av[n++] = st;
	av[n++] = "--tap";
	av[n++] = NETPLACE_TAP2;
	av[n++] = "--ip";
	av[n++] = NETPLACE_IP2;
	if (l->smb) {
		av[n++] = "--account";
		av[n++] = ac;
	}
	av[n++] = "--session";
	av[n++] = SESSION;
	av[n++] = h;
	av[n++] = l->addr;
	av[n++] = l->path;
	av[n++] = WORLD;
	av[n] = NULL;
	rc = cmd(av, NULL, out, CMD_S);
	if (rc == 0) {
		if ((*text = slurp(tl)) == NULL)
			*text = strdup("none\n");
		(void)cmd((const char *[]){ swmtool, "close", WORLD, NULL },
		    NULL, NULL, CMD_S);
		return (*text != NULL ? 0 : -1);
	}
	return (has(out, "no copy of") ? 1 : -1);
}

/*
 * A disk with an XFS and nothing on it, at path: what F11 makes a place
 * of, as a user plugs one in.
 */
static int
place_blank(const char *path)
{
	char	out[PATH_MAX + 32];

	(void)snprintf(out, sizeof(out), "%s/place-blank.out", outdir);
	if (blank_disk(path, PLACE_SIZE) != 0 ||
	    cmd((const char *[]){ "mkfs.xfs", "-q", "-f", "-m", "reflink=1",
	    path, NULL }, NULL, out, CMD_S) != 0) {
		printf("    the blank place's file system (see %s)\n", out);
		return (-1);
	}
	return (0);
}

/*
 * A point's or the home's file name, the image under the home key, mapped
 * as swm-travel-<role>-<pid>: the travel and travel-net legs of one proof
 * run at once, each its own.
 */
static char *
file_of(const char *image, const char *role, const char *name)
{
	char	hkey[PATH_MAX + 32], pt[PATH_MAX + 32], f[PATH_MAX + 64];
	char	map[64], dm[128], *t;

	(void)snprintf(hkey, sizeof(hkey), "%s/home.key", w);
	(void)snprintf(pt, sizeof(pt), "%s/pt", w);
	(void)snprintf(map, sizeof(map), "swm-travel-%s-%d", role,
	    (int)getpid());
	(void)snprintf(dm, sizeof(dm), "/dev/mapper/%s", map);
	if (cmd((const char *[]){ "cryptsetup", "open", "--readonly",
	    "--type", "luks2", "--volume-key-file", hkey, image, map, NULL },
	    NULL, NULL, CMD_S) != 0)
		return (NULL);
	t = NULL;
	if (mount(dm, pt, "xfs", MS_RDONLY | MS_NODEV | MS_NOSUID |
	    MS_NOEXEC | MS_NOSYMFOLLOW, "norecovery,nouuid") == 0) {
		(void)snprintf(f, sizeof(f), "%s/%s", pt, name);
		if ((t = slurp(f)) == NULL)
			t = strdup("none\n");
		(void)umount(pt);
	}
	(void)cmd((const char *[]){ "cryptsetup", "close", map, NULL }, NULL,
	    NULL, CMD_S);
	return (t);
}

static char *
travel_of(const char *image, const char *role)
{
	return (file_of(image, role, "travel.log"));
}

/*
 * The home's opened.probe and travel.log, the disk opened read-only for
 * them: the point F11 mounted held the home's travel.log as it was before
 * boot 12's press, its last line.  NULL, or why not.
 */
static const char *
opened_why(void)
{
	static char	 why[160];
	struct disk	 d;
	char		 out[PATH_MAX + 32], *p, *h;
	size_t		 n, k;

	(void)snprintf(out, sizeof(out), "%s/opened.out", outdir);
	if (home_img[0] == '\0' || disk_open(&d, 0, 1, out) != 0)
		return ("the disk does not open");
	p = file_of(home_img, "home", "opened.probe");
	h = travel_of(home_img, "home");
	disk_close(&d);
	why[0] = '\0';
	/* The home's last line is boot 12's hour: what came before it. */
	n = h != NULL ? strlen(h) : 0;
	k = n >= 13 ? n - 13 : 0;
	if (p == NULL || h == NULL || strcmp(p, "none\n") == 0)
		(void)snprintf(why, sizeof(why), "no opened.probe in the home");
	else if (n < 13 || strncmp(h + k, hours[12], 12) != 0 ||
	    (k > 0 && h[k - 1] != '\n'))
		(void)snprintf(why, sizeof(why), "the home's last hour is not "
		    "boot 12's");
	else if (strlen(p) != k || strncmp(p, h, k) != 0)
		(void)snprintf(why, sizeof(why), "the mounted point's "
		    "travel.log is not the home's before the press: %.80s", p);
	free(p);
	free(h);
	return (why[0] != '\0' ? why : NULL);
}

/* 1: a session's directory beneath imgs/tt holds an anchor. */
static int
anchor_in(const char *imgs)
{
	struct dirent	*de;
	struct stat	 sb;
	DIR		*d;
	char		 p[2 * PATH_MAX + NAME_MAX + 16];
	int		 there = 0;

	(void)snprintf(p, sizeof(p), "%s/tt", imgs);
	if ((d = opendir(p)) == NULL)
		return (0);
	while (!there && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(p, sizeof(p), "%s/tt/%s/anchor", imgs,
		    de->d_name);
		there = stat(p, &sb) == 0;
	}
	(void)closedir(d);
	return (there);
}

/*
 * The disk read back: the world's home (its config names it), its
 * session's points (keys_open_disk -p), each's travel.log and the
 * home's.  0, -1.
 */
static int
read_back(void)
{
	struct disk	 d;
	char		 out[PATH_MAX + 32], conf[PATH_MAX + 32];
	char		 esp[PATH_MAX + 32], imgs[PATH_MAX + 32];
	char		 list[PATH_MAX + 32], im[PATH_MAX + 128], penv[160];
	char		 hm[64], dflt[64], key[128], *c, *l, *e, *n;
	int		 rc = -1;

	(void)snprintf(out, sizeof(out), "%s/read.out", outdir);
	(void)snprintf(conf, sizeof(conf), "%s/dom0.conf", w);
	(void)snprintf(esp, sizeof(esp), "%s/esp", w);
	(void)snprintf(imgs, sizeof(imgs), "%s/sd/images", w);
	(void)snprintf(list, sizeof(list), "%s/points.list", outdir);
	(void)snprintf(penv, sizeof(penv), "SWM_WPASS=%s", pass1);
	if (disk_open(&d, 0, 1, out) != 0)
		return (-1);
	hm[0] = dflt[0] = '\0';
	if (cmd((const char *[]){ keys_open, "-c", esp, WORLD, conf, NULL },
	    (const char *[]){ penv, NULL }, out, CMD_S) != 0 ||
	    (c = slurp(conf)) == NULL)
		goto out;
	/* The world's own session's home: session_default's. */
	for (l = c; l != NULL && *l != '\0'; l = e != NULL ? e + 1 : NULL) {
		e = strchr(l, '\n');
		if (e != NULL)
			*e = '\0';
		if (sscanf(l, "session_default = %63[a-z0-9]", dflt) == 1)
			continue;
	}
	free(c);
	if (dflt[0] == '\0' || (c = slurp(conf)) == NULL)
		goto out;
	(void)snprintf(key, sizeof(key), "session_home[%s]", dflt);
	for (l = c; l != NULL && *l != '\0'; l = e != NULL ? e + 1 : NULL) {
		e = strchr(l, '\n');
		if (e != NULL)
			*e = '\0';
		if (strncmp(l, key, strlen(key)) == 0 &&
		    (n = strstr(l, "/swmdata/images/")) != NULL &&
		    strlen(n + 16) == 32 && strspn(n + 16,
		    "0123456789abcdef") == 32)
			(void)snprintf(hm, sizeof(hm), "%s", n + 16);
	}
	free(c);
	(void)unlink(conf);
	if (hm[0] == '\0' || cmd((const char *[]){ keys_open, "-p", esp,
	    WORLD, imgs, dflt, NULL }, (const char *[]){ penv, NULL }, list,
	    CMD_S) != 0 || (c = slurp(list)) == NULL)
		goto out;
	for (l = c; l != NULL && *l != '\0' && npts < (int)(sizeof(pts) /
	    sizeof(pts[0])); l = e != NULL ? e + 1 : NULL) {
		e = strchr(l, '\n');
		if (e != NULL)
			*e = '\0';
		/* "<hour> tt/<dir>/<hour>": the point in its session's. */
		if (strlen(l) != 12 + 1 + 2 + 1 + 32 + 1 + 12 || l[12] != ' ')
			continue;
		(void)snprintf(pts[npts].hour, sizeof(pts[npts].hour), "%.12s",
		    l);
		(void)snprintf(im, sizeof(im), "%s/%s", imgs, l + 13);
		if ((pts[npts].text = travel_of(im, "pt")) == NULL)
			pts[npts].text = strdup("(does not open)\n");
		npts++;
	}
	free(c);
	/*
	 * vm1's disk's points: in its session's directory, its hours; none
	 * when it never ran (the dr leg's, its disk empty).
	 */
	nvmpts = 0;
	c = cmd((const char *[]){ keys_open, "-p", esp, WORLD, imgs,
	    VM_SESSION, NULL }, (const char *[]){ penv, NULL }, list,
	    CMD_S) == 0 ? slurp(list) : NULL;
	for (l = c; l != NULL && *l != '\0' && nvmpts < (int)(sizeof(vmpts) /
	    sizeof(vmpts[0])); l = e != NULL ? e + 1 : NULL) {
		e = strchr(l, '\n');
		if (e != NULL)
			*e = '\0';
		if (strlen(l) == 12 + 1 + 2 + 1 + 32 + 1 + 12 && l[12] == ' ')
			(void)snprintf(vmpts[nvmpts++], sizeof(vmpts[0]),
			    "%.12s", l);
	}
	free(c);
	anchor_there = anchor_in(imgs);
	(void)snprintf(im, sizeof(im), "%s/%s", imgs, hm);
	(void)snprintf(home_img, sizeof(home_img), "%s", im);
	if ((home_text = travel_of(im, "home")) != NULL)
		rc = 0;
out:
	explicit_bzero(penv, sizeof(penv));
	disk_close(&d);
	return (rc);
}

/* Hour h's point's travel.log, or NULL: no point of it. */
static const char *
point_text(const char *h)
{
	int	i;

	for (i = 0; i < npts; i++)
		if (strcmp(pts[i].hour, h) == 0)
			return (pts[i].text);
	return (NULL);
}

/*
 * Hour h's copy off the place image at path, user's session sess's (its
 * directory beneath path), with the password alone (pw, swmtool place
 * open, at /mnt/USER/place, then close): its
 * travel.log into *text ("none": none).  0 read, 1 no copy of h ("no
 * copy of"), -1 failed.
 */
static int
place_read_at(const char *image, const char *path, const char *user,
    const char *sess, const char *pw, const char *h, int share, char **text)
{
	char	pl[64], out[PATH_MAX + 32], st[PATH_MAX + 32];
	char	vl[PATH_MAX + 64], tl[PATH_MAX];
	int	rc;

	*text = NULL;
	(void)snprintf(out, sizeof(out), "%s/place-read-%s.out", outdir, h);
	(void)snprintf(st, sizeof(st), "%s/store", w);
	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	(void)snprintf(tl, sizeof(tl), "/mnt/%s/place/travel.log", user);
	if (attach(image, 0, pl, sizeof(pl)) != 0)
		return (-1);
	rc = cmd(share ? (const char *[]){ swmtool, "place", "open", "--tree",
	    tree, "--vmlog", vl, "--passwords", pw, "--store", st, "--session",
	    sess, "--share", h, pl, path, user, NULL } : (const char *[]){
	    swmtool, "place", "open", "--tree", tree, "--vmlog", vl,
	    "--passwords", pw, "--store", st, "--session", sess, h, pl, path,
	    user, NULL }, NULL, out, CMD_S);
	if (rc == 0) {
		if ((*text = slurp(tl)) == NULL)
			*text = strdup("none\n");
		(void)cmd((const char *[]){ swmtool, "close", user, NULL },
		    NULL, NULL, CMD_S);
		rc = *text != NULL ? 0 : -1;
	} else
		rc = has(out, "no copy of") ? 1 : -1;
	detach(pl);
	return (rc);
}

/*
 * place list --root of ab on the world's USB place: its output holds
 * hour h.  0, or -1.
 */
static int
root_listed(const char *h)
{
	char	pl[64], out[PATH_MAX + 32], vl[PATH_MAX + 64];
	int	rc;

	(void)snprintf(out, sizeof(out), "%s/root-list.out", outdir);
	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	if (attach(place, 0, pl, sizeof(pl)) != 0)
		return (-1);
	rc = cmd((const char *[]){ swmtool, "place", "list", "--tree", tree,
	    "--vmlog", vl, "--passwords", pwf, "--session", SESSION, "--root",
	    pl, "backups", WORLD, NULL }, NULL, out, CMD_S);
	detach(pl);
	return (rc == 0 && has(out, h) ? 0 : -1);
}

/*
 * The share's copy of hour h put back on the box's disk, from the world's
 * USB place, rescue's way (place restore --share): 0 adopted, or -1.
 */
static int
place_share_restore(const char *h)
{
	struct disk	 d;
	char		 pl[64], out[PATH_MAX + 32], st[PATH_MAX + 64];
	char		 efi[PATH_MAX + 64], vl[PATH_MAX + 64];
	int		 rc;

	(void)snprintf(out, sizeof(out), "%s/place-restore-share.out",
	    outdir);
	(void)snprintf(st, sizeof(st), "SWM_STORE=%s/sd/images", w);
	(void)snprintf(efi, sizeof(efi), "SWM_EFI=%s/efi", w);
	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	if (attach(place, 0, pl, sizeof(pl)) != 0)
		return (-1);
	if (disk_open(&d, 1, 0, out) != 0) {
		detach(pl);
		return (-1);
	}
	rc = cmd((const char *[]){ swmtool, "place", "restore", "--tree",
	    tree, "--vmlog", vl, "--passwords", pwf, "--esp", d.esp,
	    "--session", SESSION, "--share", h, pl, "backups", WORLD, NULL },
	    (const char *[]){ st, efi, NULL }, out, CMD_S);
	rc = rc == 0 && has(out, "place: adopted") ? 0 : -1;
	disk_close(&d);
	detach(pl);
	return (rc);
}

/* Hour h's copy off the world's place. */
static int
place_read(const char *h, char **text)
{
	return (place_read_at(place, "backups", WORLD, SESSION, pwf, h, 0,
	    text));
}

/*
 * Boot k's hour.  The smb leg's are days past the others, whatever hour
 * this runs: its press on a day of its own, its next two on the day
 * after, its last on the next, as its one copy a day needs.
 */
static time_t
hour_of(int k)
{
	static const int	day[] = { 0, 1, 1, 2, 3, 4, 3 },
				 hr[] = { 1, 1, 2, 1, 1, 1, 0 };
	time_t			d = (t0 / 86400 + 2) * 86400;

	/* A minute before its hour as booted (boot's + 300): past every
	 * local boot's. */
	if (k == QZ_BOOT)
		return (t0 + 30 * 3600 - 360);
	if (k == ROOT_BOOT)
		return (t0 + 31 * 3600);
	if (k == ESP_BOOT)
		return (t0 + 32 * 3600);
	if (k >= DEVVM_BOOT)
		return (t0 + (time_t)(33 + k - DEVVM_BOOT) * 3600);
	/* An hour past sameback's (25), the last on the NFS place. */
	if (k == DR_BOOT)
		return (hour_of(SMB_BOOT + 5) + 3600);
	if (k < SMB_BOOT)
		return (t0 + (time_t)k * 3600);
	return (d + (time_t)day[k - SMB_BOOT] * 86400 +
	    (time_t)hr[k - SMB_BOOT] * 3600);
}

/*
 * 1 when a line of log t holds s.  The world's share's place lines
 * ("monitor: place (share): ...") are the share's job, not the home's:
 * one is matched only by an s naming the share.
 */
static int
log_has(const char *t, const char *s)
{
	const char	*l, *e;
	size_t		 n;

	if (strstr(s, "(share)") != NULL)
		return (strstr(t, s) != NULL);
	for (l = t; *l != '\0'; l = *e != '\0' ? e + 1 : e) {
		e = strchrnul(l, '\n');
		n = (size_t)(e - l);
		if (memmem(l, n, "place (share)", 13) == NULL &&
		    memmem(l, n, s, strlen(s)) != NULL)
			return (1);
	}
	return (0);
}

/*
 * Boot k of user (pass), to done, the place in (out: its controller
 * alone), the extra options and steps after; its log boots[k].log.
 * want: lines the log must hold; never: lines it must not.
 */
static void
boot(int k, const char *user, const char *pass, const char *done,
    int place_out, const char *const *extra, const char *const *want,
    const char *const *never)
{
	struct boot	*b = &boots[k];
	const char	*av[160];
	char		 vars[PATH_MAX + 32], rtc[32], penv[160], *t;
	time_t		 h = hour_of(k) + 300;
	struct tm	 tm;
	int		 n = 0, rc, fd, vfd;
	ssize_t		 r;
	char		 buf[65536];

	(void)snprintf(b->log, sizeof(b->log), "%s/boot-%d.log", outdir, k);
	b->ok = 1;
	b->why[0] = '\0';
	if (e2e_stop_flag) {
		say(b, "the run was stopped (signal %d)", (int)e2e_stop_flag);
		return;
	}
	(void)snprintf(vars, sizeof(vars), "%s/vars.fd", w);
	if ((fd = open(ovmf_vars, O_RDONLY | O_CLOEXEC)) < 0 ||
	    (vfd = open(vars, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) < 0) {
		say(b, "no OVMF vars");
		if (fd >= 0)
			(void)close(fd);
		return;
	}
	while ((r = read(fd, buf, sizeof(buf))) > 0)
		if (write(vfd, buf, (size_t)r) != r)
			break;
	(void)close(fd);
	if (close(vfd) != 0 || r != 0) {
		say(b, "the OVMF vars not copied");
		return;
	}
	(void)gmtime_r(&h, &tm);
	(void)strftime(rtc, sizeof(rtc), "%Y-%m-%dT%H:%M:%S", &tm);
	av[n++] = driver;
	av[n++] = "--img";
	av[n++] = img;
	av[n++] = "--nvme-disk";
	av[n++] = "--place";
	av[n++] = bplace;
	if (place_out)
		av[n++] = "--place-out";
	av[n++] = "--ovmf";
	av[n++] = ovmf;
	av[n++] = "--vars";
	av[n++] = vars;
	/*
	 * The install proof's machine: its vIOMMU, and its NIC, qemu's
	 * e1000e, which a --tap leg's net VM is given whole (the install
	 * recorded it).
	 */
	if (!nokvm)
		av[n++] = "--viommu";
	av[n++] = "--nic";
	av[n++] = "e1000e";
	if (nokvm)
		av[n++] = "--no-kvm";
	av[n++] = "--mem";
	av[n++] = "6144";
	av[n++] = "--rtc";
	av[n++] = rtc;
	av[n++] = "--expect";
	av[n++] = "username: ";
	av[n++] = "--send";
	av[n++] = user;
	av[n++] = "--expect";
	av[n++] = "password: ";
	av[n++] = "--send-env";
	av[n++] = "SWM_TEST_PASS";
	av[n++] = "--done";
	av[n++] = done;
	av[n++] = "--nogo";
	av[n++] = "session ab: launch failed";
	av[n++] = "--timeout";
	av[n++] = "300";
	/*
	 * QEMU's display GPU has no native context: each boot raises the
	 * screen VM's band, which has the keys; Esc continues it, or the
	 * session never sees a press (verify-appliance-usb.sh's the same).
	 * The band comes after the last session VM: the Esc waits for its
	 * line, or it can be pressed before the band is up.  A boot that
	 * slows the place does it first, before the band: a copy's delta is
	 * the extents the hour changed, a few seconds' writes, and the slow
	 * must be on before them; a pull that follows it, too, or the copy
	 * ends before it.
	 */
	if (*extra != NULL && strcmp(*extra, "--place-slow") == 0) {
		av[n++] = *extra++;
		if (*extra != NULL && strcmp(*extra, "--unplug") == 0)
			av[n++] = *extra++;
	}
	av[n++] = "--until";
	av[n++] = "no screen VM this boot";
	av[n++] = "--key";
	av[n++] = "esc";
	for (; *extra != NULL &&
	    n < (int)(sizeof(av) / sizeof(av[0])) - 2; extra++)
		av[n++] = *extra;
	av[n] = NULL;
	(void)snprintf(penv, sizeof(penv), "SWM_TEST_PASS=%s", pass);
	printf("  boot %d: %s at %s\n", k, user, hours[k]);
	fflush(stdout);
	rc = cmd(av, (const char *[]){ penv, NULL }, b->log, BOOT_S);
	explicit_bzero(penv, sizeof(penv));
	if ((t = slurp(b->log)) == NULL) {
		say(b, "no log (exit %d)", rc);
		return;
	}
	if (rc != 0)
		say(b, "qemu_console exit %d", rc);
	if (strstr(t, "not seen in") != NULL)
		say(b, "a step's line never came (--until)");
	for (; want != NULL && *want != NULL; want++)
		if (!log_has(t, *want))
			say(b, "never \"%s\"", *want);
	for (; never != NULL && *never != NULL; never++)
		if (log_has(t, *never))
			say(b, "\"%s\"", *never);
	free(t);
	if (!b->ok)
		printf("    boot %d: %s (see %s)\n", k, b->why, b->log);
}

/*
 * The travel.log of the home as boot k found it: the hours pressed
 * before its own, in order, a line each.  Its copy at the place, taken
 * after the boot's point and before its press, holds that.
 */
static void
want_text(int k, const int *pressed, char *out, size_t len)
{
	size_t	o = 0;
	int	i;

	out[0] = '\0';
	for (i = 0; i < k && o < len; i++)
		if (pressed[i])
			o += (size_t)snprintf(out + o, len - o, "%s\n",
			    hours[i]);
}

/*
 * boot k's point holds the home as the boot left it: its power-down point,
 * its own press in it.  A boot cut
 * (boot 7) has none and pressed nothing.  Why not, or "".
 */
static void
point_why(int k, const int *pressed, char *why, size_t len)
{
	const char	*t;
	char		 wt[BOOTS * 16];

	if ((t = point_text(hours[k])) == NULL) {
		(void)snprintf(why, len, "no point of %s", hours[k]);
		return;
	}
	want_text(k + 1, pressed, wt, sizeof(wt));
	if (strcmp(t, wt) != 0)
		(void)snprintf(why, len, "the point of %s is not the home as "
		    "its boot left it: no power-down point", hours[k]);
}

/*
 * Point text t is the place's copy c, the home as boot k found it, then
 * boot k's press when pressed: the power-down point replaced the one the
 * copy was taken of.  A text "none\n" is no travel.log, an empty one.
 * 1 so, 0 not.
 */
static int
point_after_copy(const char *t, const char *c, int k, int pressed)
{
	size_t	n;

	if (strcmp(c, "none\n") == 0)
		c = "";
	if (strcmp(t, "none\n") == 0)
		t = "";
	n = strlen(c);
	if (strncmp(t, c, n) != 0)
		return (0);
	t += n;
	if (!pressed)
		return (t[0] == '\0');
	n = strlen(hours[k]);
	if (strncmp(t, hours[k], n) != 0)
		return (0);
	return (strcmp(t + n, "\n") == 0);
}

/*
 * hour k's copy off the place is its point as taken, before the press
 * (point_after_copy).  Why not, or "".
 */
static void
copy_why(int k, const int *pressed, char *why, size_t len)
{
	const char	*t;
	char		*c;
	int		 rc;

	if ((t = point_text(hours[k])) == NULL) {
		(void)snprintf(why, len, "no point of %s to hold its copy to",
		    hours[k]);
		return;
	}
	if ((rc = place_read(hours[k], &c)) != 0) {
		(void)snprintf(why, len, "no copy of %s at the place (%s)",
		    hours[k], rc > 0 ? "none" : "the open failed");
		return;
	}
	if (!point_after_copy(t, c, k, pressed[k]))
		(void)snprintf(why, len, "the place's copy of %s is not its "
		    "point before the press", hours[k]);
	free(c);
}

/* hour k has no copy at the place.  Why not, or "". */
static void
nocopy_why(int k, char *why, size_t len)
{
	char	*c;

	if (place_read(hours[k], &c) != 1)
		(void)snprintf(why, len, "a copy of %s, the hour cut short, "
		    "at the place", hours[k]);
	free(c);
}

/* The place image's SHA-256, by sha256sum, into out. */
static int
place_sum(char *out, size_t len)
{
	return (line_of((const char *[]){ "sha256sum", place, NULL }, out,
	    len));
}

/*
 * The first world's config changed: its dom0.conf out of the sealed
 * config (keys_open_disk -c), the line drop dropped (NULL: none; one
 * not there fails), add added at its end (NULL: none), sealed back (-C)
 * on the disk's ESP, the tools' lines in <outdir>/<tag>.out.  f7's
 * allow_hotplug off, as an install that answered no writes it; the
 * devvm leg's dev_vm on and off again.  0, or -1.
 */
static int
conf_edit(const char *drop, const char *add, const char *tag)
{
	char			 out[PATH_MAX + 32], conf[PATH_MAX + 32];
	char			 esp[PATH_MAX + 32], loop[64], part[80];
	char			 penv[160], *c = NULL, *l;
	size_t			 n;
	int			 fd, on = 0, rc = -1;

	(void)snprintf(out, sizeof(out), "%s/%s.out", outdir, tag);
	(void)snprintf(conf, sizeof(conf), "%s/dom0.conf", w);
	(void)snprintf(esp, sizeof(esp), "%s/esp", w);
	(void)snprintf(penv, sizeof(penv), "SWM_WPASS=%s", pass1);
	loop[0] = '\0';
	if (attach(img, 0, loop, sizeof(loop)) != 0) {
		loop[0] = '\0';
		goto out;
	}
	/* The partitions there first (disk_open's wait), then the ESP. */
	if (part_named(loop, "swmdata", part, sizeof(part)) != 0)
		goto out;
	(void)snprintf(part, sizeof(part), "%sp1", loop);
	if (mount(part, esp, "vfat", MS_NODEV | MS_NOSUID | MS_NOEXEC,
	    NULL) != 0)
		goto out;
	on = 1;
	if (cmd((const char *[]){ keys_open, "-c", esp, WORLD, conf, NULL },
	    (const char *[]){ penv, NULL }, out, CMD_S) != 0 ||
	    (c = slurp(conf)) == NULL ||
	    (drop != NULL && (l = strstr(c, drop)) == NULL))
		goto out;
	if (drop != NULL)
		memmove(l, l + strlen(drop), strlen(l + strlen(drop)) + 1);
	(void)unlink(conf);
	n = strlen(c);
	if ((fd = open(conf, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) < 0)
		goto out;
	if (write(fd, c, n) != (ssize_t)n || (add != NULL &&
	    write(fd, add, strlen(add)) != (ssize_t)strlen(add))) {
		(void)close(fd);
		goto out;
	}
	if (close(fd) == 0 && cmd((const char *[]){ keys_open, "-C", esp,
	    WORLD, conf, NULL }, (const char *[]){ penv, NULL }, out,
	    CMD_S) == 0)
		rc = 0;
out:
	free(c);
	(void)unlink(conf);
	if (on && umount(esp) != 0)
		rc = -1;
	if (loop[0] != '\0')
		detach(loop);
	explicit_bzero(penv, sizeof(penv));
	return (rc);
}

/*
 * f7's order and copy: no ttvm before F7's accept (the place waited),
 * and hour 14's copy off the place holds boot 12's press.  Why not, or "".
 */
static void
f7_why(char *why, size_t len)
{
	char	*t, *a, *v, *c = NULL;

	if ((t = slurp(boots[14].log)) == NULL) {
		(void)snprintf(why, len, "no log of boot 14");
		return;
	}
	a = strstr(t, ": accept: yes");
	v = strstr(t, "session " TTVM_NAME ": kernel");
	if (a == NULL || v == NULL || v < a)
		(void)snprintf(why, len, "a ttvm before F7's accept: the "
		    "place was let in without it");
	free(t);
	if (why[0] != '\0')
		return;
	if (place_read(hours[14], &c) != 0)
		(void)snprintf(why, len, "no copy of %s at the place",
		    hours[14]);
	else if (strstr(c, hours[12]) == NULL)
		(void)snprintf(why, len, "copy of %s does not hold boot "
		    "12's press", hours[14]);
	free(c);
}

/*
 * devvm's order: dev.vm authorized the mouse only after F7's accept
 * (allow_hotplug off: nothing binds before it).  Why not, or "".
 */
static void
devvm_why(char *why, size_t len)
{
	char	*t, *a, *v;

	if ((t = slurp(boots[DEVVM_BOOT].log)) == NULL) {
		(void)snprintf(why, len, "no log of boot %d", DEVVM_BOOT);
		return;
	}
	a = strstr(t, DEVVM_ACCEPT);
	v = strstr(t, DEVVM_AUTH);
	if (a == NULL || v == NULL || v < a)
		(void)snprintf(why, len, "dev.vm authorized the mouse "
		    "before F7's accept");
	free(t);
}

/*
 * devnet, boot DEVNET_BOOT, dev_vm on: qemu's usb-net
 * plugged into dev.vm's xHCI, said on its bus not authorized, let in by
 * F7's scan and accept (r, a, y); dev.vm's agent redirects its frames to
 * its port.  F9 (MOD+F9), down to 00:1d.0 (DEVNET_F9_DOWNS on the proof
 * machine's table), Enter on it, Enter on its uplink, the world's
 * password: the consent recorded; the monitor ends the trunk, the next
 * takes dev.vm's link, the gate adds the port, the uplink stays on the
 * PCI NIC.  F5 (MOD+F5), v: dev.vm's link first, the lease on it; v
 * again: last, the uplink on the NIC.  The NIC's cable out: the lease on
 * dev.vm's link.  The adapter pulled: the gate shuts, its port off the
 * switch; the NIC's cable in: the lease on the NIC.  F9's and F5's
 * screens kept: devnet-f9*.ppm, devnet-f5.ppm.
 * XXX dev.vm ending while its port is on the switch: the box's kernel
 * has no PCIe hot-plug, so qemu cannot take its xHCI away.
 */
static void
devnet_boot(void)
{
	static char	 shot[4][PATH_MAX + 32];
	const char	*av[96];
	int		 i, n = 0;

	for (i = 0; i < 3; i++)
		(void)snprintf(shot[i], sizeof(shot[i]), "%s/devnet-f9-%d.ppm",
		    outdir, i);
	(void)snprintf(shot[3], sizeof(shot[3]), "%s/devnet-f5.ppm", outdir);
	av[n++] = "--usb-hcd";
	av[n++] = "--until";
	av[n++] = "dev: on the bus";
	av[n++] = "--usb-net";
	av[n++] = "--until";
	av[n++] = DEVNET_ADAPTER;
	av[n++] = "--key";
	av[n++] = "meta_l f7";
	av[n++] = "--wait";
	av[n++] = "3";
	av[n++] = "--key";
	av[n++] = "r";
	av[n++] = "--wait";
	av[n++] = "3";
	av[n++] = "--key";
	av[n++] = "a";
	av[n++] = "--wait";
	av[n++] = "2";
	av[n++] = "--key";
	av[n++] = "y";
	av[n++] = "--until";
	av[n++] = DEVNET_AUTH;
	av[n++] = "--key";
	av[n++] = "esc";
	av[n++] = "--until";
	av[n++] = DEVNET_REDIRECT;
	av[n++] = "--key";
	av[n++] = "meta_l f9";
	av[n++] = "--wait";
	av[n++] = "3";
	av[n++] = "--keyshot";
	av[n++] = shot[0];
	for (i = 0; i < DEVNET_F9_DOWNS; i++) {
		av[n++] = "--key";
		av[n++] = "down";
	}
	av[n++] = "--key";
	av[n++] = "ret";
	av[n++] = "--wait";
	av[n++] = "2";
	av[n++] = "--keyshot";
	av[n++] = shot[1];
	av[n++] = "--key";
	av[n++] = "ret";
	av[n++] = "--wait";
	av[n++] = "2";
	av[n++] = "--keyshot";
	av[n++] = shot[2];
	av[n++] = "--type-env";
	av[n++] = "SWM_TEST_PASS";
	av[n++] = "--until";
	av[n++] = DEVNET_CONSENT;
	av[n++] = "--until";
	av[n++] = DEVNET_GATE;
	av[n++] = "--until-next";
	av[n++] = DEVNET_NIC;
	av[n++] = "--key";
	av[n++] = "meta_l f5";
	av[n++] = "--wait";
	av[n++] = "3";
	av[n++] = "--keyshot";
	av[n++] = shot[3];
	av[n++] = "--key";
	av[n++] = "v";
	av[n++] = "--until";
	av[n++] = DEVNET_FIRST;
	av[n++] = "--until";
	av[n++] = DEVNET_LEASE;
	av[n++] = "--key";
	av[n++] = "v";
	av[n++] = "--until";
	av[n++] = DEVNET_BACK;
	av[n++] = "--key";
	av[n++] = "esc";
	av[n++] = "--cable-out";
	av[n++] = "--until-next";
	av[n++] = DEVNET_LEASE;
	av[n++] = "--usb-net-out";
	av[n++] = "--until";
	av[n++] = DEVNET_OFF;
	av[n++] = "--cable-in";
	av[n++] = "--until-next";
	av[n++] = DEVNET_NIC;
	av[n++] = "--powerdown";
	av[n] = NULL;
	boot(DEVNET_BOOT, WORLD, pass1, "session ab: launched", 0, av,
	    (const char *[]){ "dev.vm: started", DEVNET_ADAPTER, DEVNET_AUTH,
	    DEVNET_REDIRECT, DEVNET_CONSENT, DEVNET_GATE, DEVNET_NIC,
	    "net: dev.vm: its link up", DEVNET_FIRST, DEVNET_BACK,
	    "qemu_console: the cable out", DEVNET_LEASE,
	    "qemu_console: the USB network adapter pulled", DEVNET_OFF,
	    "qemu_console: the cable in", NULL },
	    (const char *[]){ "MAC refused", "a link refused",
	    "dev.vm: no uplink port", "uplink: refused",
	    "sent what is not dev.vm's", NULL });
}

/* Why boot b failed, or "": a boot never run failed too. */
static const char *
boot_why(int b)
{
	if (boots[b].ok)
		return ("");
	return (boots[b].why[0] != '\0' ? boots[b].why : "the boot did not "
	    "run");
}

/*
 * The smb leg's boots and reads: *why empty when each did as it should.
 * No reflink on the share: a whole copy a day.
 */
static void
smb_why(char *why, size_t len)
{
	static const char *const never[] = { "no network for ttvm",
	    "not there", "the copy child died", NULL };
	/* Each boot's steps end at the job's end it expects, not its start. */
	const char *const	*steps = (const char *[]){ "--tap",
	    NETPLACE_TAP1, "--until", "session vm3: launched", "--key",
	    "meta_l shift f6", "--until", F6_SPAWNED, "--until",
	    "monitor: place: copied", "--powerdown", NULL };
	const char *const	*steps_there = (const char *[]){ "--tap",
	    NETPLACE_TAP1, "--until", "session vm3: launched", "--key",
	    "meta_l shift f6", "--until", F6_SPAWNED, "--until",
	    "today's copy is there (no reflink)", "--powerdown", NULL };
	const char	*t;
	char		*c;
	int		 k, r;

	why[0] = '\0';
	/* 20: a press, so 21 has a point; its own copy whatever. */
	boot(SMB_BOOT, WORLD, pass1, "session ab: launched", 0,
	    (const char *[]){ "--tap", NETPLACE_TAP1, "--until",
	    "session vm3: launched", "--key", "meta_l shift f6", "--until",
	    F6_SPAWNED, "--powerdown", NULL }, NULL, never);
	boot(21, WORLD, pass1, "session ab: launched", 0, steps,
	    (const char *[]){ "monitor: points: a point taken",
	    "monitor: place: copied", "copied, whole", NULL }, never);
	boot(22, WORLD, pass1, "session ab: launched", 0, steps_there,
	    (const char *[]){ "monitor: points: a point taken",
	    "today's copy is there (no reflink)", NULL }, never);
	boot(23, WORLD, pass1, "session ab: launched", 0, steps,
	    (const char *[]){ "monitor: points: a point taken",
	    "monitor: place: copied", "copied, whole", NULL }, never);
	for (k = SMB_BOOT; k < SMB_END && why[0] == '\0'; k++)
		(void)snprintf(why, len, "%s", boot_why(k));
	npts = 0;
	if (why[0] == '\0' && read_back() != 0)
		(void)snprintf(why, len, "the disk read back (see read.out)");
	for (k = 21; k < SMB_END && why[0] == '\0'; k++) {
		c = NULL;
		r = place_read_net(&smb_leg_of, hours[k], &c);
		if (k == 22) {
			if (r != 1)
				(void)snprintf(why, len, "a second copy on "
				    "the day of %s", hours[k]);
		} else if ((t = point_text(hours[k])) == NULL)
			(void)snprintf(why, len, "no point of %s", hours[k]);
		else if (r != 0)
			(void)snprintf(why, len, "the SMB copy of %s: %s",
			    hours[k], r > 0 ? "none" : "the open failed");
		else if (!point_after_copy(t, c, k, 1))
			(void)snprintf(why, len, "the SMB copy of %s is not "
			    "its point before the press", hours[k]);
		free(c);
	}
}

/* copy_boot_why's pre when every session launches. */
static const char *const up_all[] = { "--until", "session vm3: launched",
    NULL };

/*
 * Boot k on the network place, its home restored from the copy whose
 * text is was: pre its steps once every session is up or refused (and
 * each refused one's band dismissed, or the press is the band's); want
 * its wanted lines, the press made, a copy taken, and with root ab's
 * root's copy after (the dr leg restores it).
 * Then the disk read back (npts its points): the NFS copy of k's hour is
 * the copy restored, and its point that with the press after (the
 * power-down point).  *why empty when so.
 */
static void
copy_boot_why(int k, const char *const *pre, int root,
    const char *const *want, const char *was, char *why, size_t len)
{
	static const char *const	press[] = { "--key", "meta_l shift f6",
	    "--until", F6_SPAWNED, "--until", "monitor: place: copied", NULL };
	static const char *const	ab_root[] = { "--until",
	    "monitor: place (root): the copy is being written", "--within",
	    "600", "--until", "monitor: place (ab, root): copied", NULL };
	const char *const	*part[] = { pre, press, root ? ab_root : NULL };
	const char		*t, *steps[32] = { "--tap", NETPLACE_TAP1 };
	char			*c = NULL;
	int			 r, n = 2;
	size_t			 p;

	for (p = 0; p < sizeof(part) / sizeof(part[0]); p++)
		for (; part[p] != NULL && *part[p] != NULL; part[p]++) {
			if (n == 30) {
				(void)snprintf(why, len, "boot %d: too many "
				    "steps", k);
				return;
			}
			steps[n++] = *part[p];
		}
	steps[n++] = "--powerdown";
	steps[n] = NULL;
	boot(k, WORLD, pass1, "session ab: launched", 0, steps, want,
	    (const char *[]){ "no network for ttvm", "not there",
	    "the copy child died", NULL });
	(void)snprintf(why, len, "%s", boot_why(k));
	npts = 0;
	if (why[0] == '\0' && read_back() != 0)
		(void)snprintf(why, len, "the disk read back (see read.out)");
	if (why[0] != '\0')
		return;
	if ((t = point_text(hours[k])) == NULL)
		(void)snprintf(why, len, "no point of %s", hours[k]);
	else if (!point_after_copy(t, was, k, 1))
		(void)snprintf(why, len, "the point is not the copy restored, "
		    "then the press");
	else if ((r = place_read_net(&nfs_leg_of, hours[k], &c)) != 0)
		(void)snprintf(why, len, "the NFS copy of %s: %s", hours[k],
		    r > 0 ? "none" : "the open failed");
	else if (strcmp(c, was) != 0)
		(void)snprintf(why, len, "the NFS copy of %s is not its point "
		    "before the press", hours[k]);
	free(c);
}

/*
 * The newbox leg: *why empty when it did as it should.  hours[18], the
 * NFS leg's last, a delta: the copy's text read off the place first.
 */
static void
newbox_why(char *why, size_t len)
{
	static const char *const remake[] = { "--remake-homes", NULL };
	struct place_run	 pr;
	const char		*box = getenv("TRAVEL_NEWBOX");
	char			*was = NULL;

	why[0] = '\0';
	memset(&pr, 0, sizeof(pr));
	if (box == NULL || access(box, W_OK) != 0) {
		(void)snprintf(why, len, "no second install (TRAVEL_NEWBOX)");
		return;
	}
	if (place_read_net(&nfs_leg_of, hours[18], &was) != 0) {
		(void)snprintf(why, len, "the NFS copy of %s does not read",
		    hours[18]);
		return;
	}
	img = box;
	/* The box's own point first: of its home under its own key. */
	boot(26, WORLD, pass1, "session ab: launched", 0,
	    (const char *[]){ "--until", "monitor: points: a point taken",
	    "--wait", "2", "--powerdown", NULL },
	    (const char *[]){ "monitor: points: a point taken", NULL },
	    (const char *[]){ "the point child died", NULL });
	(void)snprintf(why, len, "%s", boot_why(26));
	npts = 0;
	if (why[0] == '\0' && (read_back() != 0 || npts != 1))
		(void)snprintf(why, len, "the box's own point (see read.out)");
	if (why[0] != '\0')
		goto out;
	/*
	 * The box's session box, a container with a home of its own under
	 * the box's key and no copy on the place: the restore is refused
	 * and names it; with --remake-homes its home is made anew under the
	 * place's key.  The restore stopped between its points and its key:
	 * redone whole, the box's own point gone, none left that opens
	 * under no key.
	 */
	if (place_tool_net(&nfs_leg_of, "restore", hours[18], NULL,
	    "!session box: no copy of home on place") != 0) {
		(void)snprintf(why, len, "the restore not refused for box's "
		    "home");
		goto out;
	}
	pr.fault = "restore-mid";
	pr.opts = remake;
	if (place_tool_net(&nfs_leg_of, "restore", hours[18], &pr,
	    "!stopped between points and key") != 0) {
		(void)snprintf(why, len, "the restore did not stop at the "
		    "hook");
		goto out;
	}
	pr.fault = NULL;
	if (place_tool_net(&nfs_leg_of, "restore", hours[18], &pr,
	    "session box: home made anew under new key") != 0) {
		(void)snprintf(why, len, "the restore");
		goto out;
	}
	npts = 0;
	if (read_back() != 0 || npts != 0) {
		(void)snprintf(why, len, "the box's own point kept past the "
		    "restore: %d point%s (see read.out)", npts, npts == 1 ? "" :
		    "s");
		goto out;
	}
	copy_boot_why(24, up_all, 0, (const char *[]){
	    "monitor: points: a point taken", "session box: launched",
	    "monitor: place: copied", NULL }, was, why, len);
	if (why[0] != '\0')
		goto out;
	if (npts != 1)
		(void)snprintf(why, len, "%d points, not the copy's alone",
		    npts);
	else if (place_tool_net(&smb_leg_of, "restore", hours[21], NULL,
	    "!session has place") != 0)
		(void)snprintf(why, len, "another place not refused");
out:
	free(was);
}

/*
 * The sameback leg: *why empty when it did as it should.  The nfs disk,
 * its own place, the copy of hours[18] (newbox's boot thinned the hours
 * before it); 19's text from a read of this disk's points, newer than the
 * copy, to find it unchanged after.
 */
static void
sameback_why(char *why, size_t len)
{
	const char	*t;
	char		*was = NULL, *old = NULL;

	why[0] = '\0';
	img = nfsimg;
	npts = 0;
	if (read_back() != 0 || (t = point_text(hours[19])) == NULL ||
	    (old = strdup(t)) == NULL) {
		(void)snprintf(why, len, "19's point before (see read.out)");
		return;
	}
	if (place_read_net(&nfs_leg_of, hours[18], &was) != 0) {
		(void)snprintf(why, len, "the NFS copy of %s does not read",
		    hours[18]);
		goto out;
	}
	if (strcmp(was, old) == 0) {
		(void)snprintf(why, len, "the copy is no older than the home");
		goto out;
	}
	if (!anchor_there) {
		(void)snprintf(why, len, "the rig: no anchor before the "
		    "restore");
		goto out;
	}
	if (place_tool_net(&nfs_leg_of, "restore", hours[18], NULL,
	    "adopted, copies kept") != 0) {
		(void)snprintf(why, len, "the restore");
		goto out;
	}
	/* The home is not the one the anchor was cloned from: it goes. */
	npts = 0;
	if (read_back() != 0 || (t = point_text(hours[19])) == NULL ||
	    strcmp(t, old) != 0) {
		(void)snprintf(why, len, "19's point lost in the restore (see "
		    "read.out)");
		goto out;
	}
	if (anchor_there) {
		(void)snprintf(why, len, "the anchor kept past the restore");
		goto out;
	}
	copy_boot_why(25, up_all, 1, (const char *[]){
	    "monitor: points: a point taken", "monitor: place: copied",
	    "monitor: place (ab, root): copied", NULL }, was, why, len);
	if (why[0] == '\0' && ((t = point_text(hours[19])) == NULL ||
	    strcmp(t, old) != 0))
		(void)snprintf(why, len, "19's point lost or changed");
out:
	free(was);
	free(old);
}

/*
 * The dr leg's disks: drimg and drpimg, copies of the second install
 * (TRAVEL_NEWBOX) before newbox's first boot; "" when not made.
 */
static char	drimg[PATH_MAX + 32], drpimg[PATH_MAX + 32];

static void
dr_copies(void)
{
	const char	*box = getenv("TRAVEL_NEWBOX");

	(void)snprintf(drimg, sizeof(drimg), "%s/dr.img", w);
	(void)snprintf(drpimg, sizeof(drpimg), "%s/drp.img", w);
	if (box == NULL || disk_copy(box, drimg) != 0 ||
	    disk_copy(box, drpimg) != 0)
		drimg[0] = drpimg[0] = '\0';
}

/*
 * place list of session s's copies on the NFS place (its root's with
 * root), rescue's way, into out: by the password, or with phrase by the
 * recovery phrase typed.  Its exit status.
 */
static int
place_list_net(const char *s, int root, const char *phrase, const char *out)
{
	char		 vl[PATH_MAX + 64];
	const char	*av[24];
	int		 n = 0;

	(void)snprintf(vl, sizeof(vl), "%s/vm.log", w);
	av[n++] = swmtool;
	av[n++] = "place";
	av[n++] = "list";
	av[n++] = "--tree";
	av[n++] = tree;
	av[n++] = "--vmlog";
	av[n++] = vl;
	if (phrase != NULL)
		av[n++] = "--phrase";
	else {
		av[n++] = "--passwords";
		av[n++] = pwf;
	}
	av[n++] = "--tap";
	av[n++] = NETPLACE_TAP2;
	av[n++] = "--ip";
	av[n++] = NETPLACE_IP2;
	av[n++] = "--session";
	av[n++] = s;
	if (root)
		av[n++] = "--root";
	av[n++] = NFS_ADDR;
	av[n++] = NFS_PATH;
	av[n++] = WORLD;
	av[n] = NULL;
	return (cmd_typed(av, NULL, out, CMD_S, phrase, 0));
}

/* Is s an hour as the place names one, 20261113T15Z? */
static int
is_hour(const char *s)
{
	int	i;

	for (i = 0; i < 12; i++)
		if (i == 8 ? s[i] != 'T' : i == 11 ? s[i] != 'Z' :
		    s[i] < '0' || s[i] > '9')
			return (0);
	return (1);
}

/*
 * The newest hour of session s's copies on the NFS place (its root's
 * with root), by the password, into h; the list in out.  0, or -1 none.
 */
static int
dr_newest(const char *s, int root, char h[16], char *out, size_t olen)
{
	char	*t, *p;
	int	 rc = -1;

	(void)snprintf(out, olen, "%s/place-list-dr-%s%s.out", outdir, s,
	    root ? "-root" : "");
	h[0] = '\0';
	if (place_list_net(s, root, NULL, out) != 0 ||
	    (t = slurp(out)) == NULL)
		return (-1);
	for (p = t; *p != '\0'; p++)
		if (is_hour(p) && strncmp(p, h, 12) > 0) {
			memcpy(h, p, 12);
			h[12] = '\0';
			rc = 0;
		}
	free(t);
	return (rc);
}

/*
 * The recovery phrase off the dead box (nfsimg), as its owner writes it
 * down: place phrase on a terminal, its KEYS_PHRASE_WORDS numbered
 * words ("%3d %-9s"), into ph, space-separated, a newline last.  0, or
 * -1.
 */
static int
dr_phrase(char *ph, size_t len)
{
	struct disk	 d;
	char		 out[PATH_MAX + 32], efi[PATH_MAX + 64], *t, *p, *e;
	char		 st[PATH_MAX + 64];
	size_t		 o = 0;
	int		 k = 0, rc;

	(void)snprintf(out, sizeof(out), "%s/place-phrase-dr.out", outdir);
	(void)snprintf(st, sizeof(st), "SWM_STORE=%s/sd/images", w);
	(void)snprintf(efi, sizeof(efi), "SWM_EFI=%s/efi", w);
	img = nfsimg;
	if (disk_open(&d, 1, 0, out) != 0)
		return (-1);
	rc = cmd_typed((const char *[]){ swmtool, "place", "phrase",
	    "--passwords", pwf, "--esp", d.esp, WORLD, NULL },
	    (const char *[]){ st, efi, NULL }, out, CMD_S, NULL, 1);
	disk_close(&d);
	if (rc != 0 || (t = slurp(out)) == NULL)
		return (-1);
	/* Each number in turn, then its word. */
	for (p = t; k < KEYS_PHRASE_WORDS &&
	    (p = strpbrk(p, "0123456789")) != NULL; p = e) {
		if (strtol(p, &e, 10) != k + 1 || *e != ' ') {
			e = p + strspn(p, "0123456789");
			continue;
		}
		p = e + strspn(e, " ");
		e = p + strspn(p, "abcdefghijklmnopqrstuvwxyz");
		if (e == p || o + (size_t)(e - p) + 2 > len)
			break;
		memcpy(ph + o, p, (size_t)(e - p));
		o += (size_t)(e - p);
		ph[o++] = ++k < KEYS_PHRASE_WORDS ? ' ' : '\n';
	}
	ph[o] = '\0';
	explicit_bzero(t, strlen(t));
	free(t);
	return (k == KEYS_PHRASE_WORDS ? 0 : -1);
}

/* Does out show the first four of ph's words, numbered, as said? */
static int
dr_said(const char *out, const char *ph)
{
	char		 want[32];
	const char	*p = ph;
	size_t		 n;
	int		 i;

	for (i = 1; i <= 4; i++, p += n + 1) {
		n = strcspn(p, " \n");
		(void)snprintf(want, sizeof(want), "%3d %.*s ", i, (int)n, p);
		if (!has(out, want))
			return (0);
	}
	return (1);
}

/*
 * The dr leg: *why empty when it did as it should (the header's "dr").
 * The place's newest copy of the world's home is sameback's (25), the
 * one the restored world boots on, and ab's root's beside it.  Each
 * image place world says has a copy is restored from its newest one;
 * box's and the VMs' have none (no place of their own): said so, each
 * an empty file, and refused at the boot.
 */
static void
dr_why(char *why, size_t len)
{
	static const struct netleg	drp = { "drp", NFS_ADDR, NFS_PATH, 0 };
	static const struct netleg	dr = { "dr", NFS_ADDR, NFS_PATH, 0 };
	struct place_run		pr;
	const char			*newer[] = { "--new", pwnew, NULL };
	const char			*byphrase[] = { "--phrase", "--new",
					    pwnew, NULL };
	const char			*opts[] = { "--session", NULL, NULL,
					    NULL };
	char				ph[256], hr[16], sess[64];
	char				out[PATH_MAX + 32], *t = NULL;
	char				*was = NULL, *l, *e;
	const char *const		*nc;
	int				root;

	why[0] = '\0';
	if (drimg[0] == '\0' || pass2 == NULL) {
		(void)snprintf(why, len, "no copies of a second install "
		    "(TRAVEL_NEWBOX), or no slot B password (SWM_WPASS2)");
		return;
	}
	if (dr_newest(SESSION, 0, hr, out, sizeof(out)) != 0 ||
	    strcmp(hr, hours[25]) != 0) {
		(void)snprintf(why, len, "the place's newest copy is not "
		    "sameback's %s (see place-list-dr-%s.out)", hours[25],
		    SESSION);
		return;
	}
	if (place_read_net(&nfs_leg_of, hr, &was) != 0) {
		(void)snprintf(why, len, "the NFS copy of %s does not read",
		    hr);
		return;
	}
	if (dr_phrase(ph, sizeof(ph)) != 0) {
		(void)snprintf(why, len, "the phrase off the dead box (see "
		    "place-phrase-dr.out)");
		goto out;
	}
	/* By the phrase: the world's, its copies listed by it. */
	img = drpimg;
	memset(&pr, 0, sizeof(pr));
	pr.opts = byphrase;
	pr.typed = ph;
	if (place_tool_net(&drp, "world", NULL, &pr, "world this box's "
	    "again") != 0) {
		(void)snprintf(why, len, "place world --phrase");
		goto out;
	}
	(void)snprintf(out, sizeof(out), "%s/place-list-drp.out", outdir);
	if (place_list_net(SESSION, 0, ph, out) != 0 || !has(out, hr)) {
		(void)snprintf(why, len, "place list --phrase (see "
		    "place-list-drp.out)");
		goto out;
	}
	/*
	 * By the password, on a terminal: its first words shown; "no"
	 * refused with nothing written, then "yes".
	 */
	img = drimg;
	memset(&pr, 0, sizeof(pr));
	pr.opts = newer;
	pr.typed = "no\n";
	pr.tty = 1;
	if (place_tool_net(&dr, "world", NULL, &pr, "!not world's "
	    "phrase: refused, nothing written") != 0 || !dr_said(pr.out, ph)) {
		printf("    place world: see %s\n", pr.out);
		(void)snprintf(why, len, "place world by the password, no");
		goto out;
	}
	pr.typed = "yes\n";
	if (place_tool_net(&dr, "world", NULL, &pr, "world this box's "
	    "again") != 0 || !dr_said(pr.out, ph) ||
	    (t = slurp(pr.out)) == NULL) {
		printf("    place world: see %s\n", pr.out);
		(void)snprintf(why, len, "place world by the password");
		goto out;
	}
	/* ab's root among those with a copy; the others' said with none. */
	for (nc = (const char *const[]){ "  --session ab --root",
	    "session box: no copy of root on place: swmtool update-root",
	    "session box: no copy of home on place: it starts empty",
	    "session vm1: no copy of disk", "session vm2: no copy of disk",
	    "session vm3: no copy of disk", NULL }; *nc != NULL;
	    nc++)
		if (strstr(t, *nc) == NULL) {
			printf("    place world: see %s\n", pr.out);
			(void)snprintf(why, len, "place world did not say "
			    "\"%s\"", *nc);
			goto out;
		}
	/* Each image it said with a copy, from its newest. */
	for (l = t; why[0] == '\0' &&
	    (l = strstr(l, "  --session ")) != NULL; l = e) {
		l += strlen("  --session ");
		e = l + strcspn(l, " \t\r\n");
		(void)snprintf(sess, sizeof(sess), "%.*s", (int)(e - l), l);
		root = strncmp(e, " --root", 7) == 0;
		opts[1] = sess;
		opts[2] = root ? "--root" : NULL;
		memset(&pr, 0, sizeof(pr));
		pr.opts = opts;
		if (dr_newest(sess, root, hr, out, sizeof(out)) != 0)
			(void)snprintf(why, len, "%s's %s: no copy on the "
			    "place (see place-list-dr-%s%s.out)", sess, root ?
			    "root" : "image", sess, root ? "-root" : "");
		else if (place_tool_net(&dr, "restore", hr, &pr,
		    "adopted, copies kept") != 0)
			(void)snprintf(why, len, "%s's %s at %s not restored",
			    sess, root ? "root" : "image", hr);
	}
	if (why[0] != '\0')
		goto out;
	/*
	 * Booted: the copy its home, its root restored; each session with an
	 * empty image refused, saying why; this box's approvals kept, so
	 * its network, and copies go on.  Its bands, each holding the keys
	 * till Esc: four refused sessions and the screen's; boot's Esc took
	 * the first.
	 */
	copy_boot_why(DR_BOOT, (const char *[]){ "--until",
	    "session vm1: launch failed", "--until", "session vm2: launch "
	    "failed", "--until", "session vm3: launch failed", "--until",
	    "session box: launch failed", "--wait", "2", "--key", "esc",
	    "--key", "esc", "--key", "esc", "--key", "esc", "--wait", "2",
	    NULL }, 0,
	    (const char *[]){ "monitor: points: a point taken",
	    "monitor: place: copied", "empty: no copy of it was restored",
	    "session box: launch failed", "session vm1: launch failed",
	    "session vm2: launch failed", NULL }, was, why, len);
	if (why[0] != '\0')
		goto out;
	if (npts != 1) {
		(void)snprintf(why, len, "%d points, not the copy's alone",
		    npts);
		goto out;
	}
	/* newbox's install, booted: refused. */
	img = getenv("TRAVEL_NEWBOX");
	memset(&pr, 0, sizeof(pr));
	pr.opts = byphrase;
	pr.typed = ph;
	if (place_tool_net(&dr, "world", NULL, &pr, "!world installed "
	    "has run") != 0)
		(void)snprintf(why, len, "a booted install not refused");
out:
	explicit_bzero(ph, sizeof(ph));
	free(t);
	free(was);
}

/*
 * The esp leg: *why empty when it did as it should.  A copy of the disk:
 * swmdata given as the ESP refused, nothing written; its ESP's first 8
 * MiB zeroed, swmtool esp restore --esp on it (the twin found beside
 * it), then booted (ESP_BOOT): the stub opens the world off it.
 */
static void
esp_why(char *why, size_t len)
{
	static uint8_t	 zero[1 << 20];
	const char	*was = img;
	char		 copy[PATH_MAX + 32], loop[64], esp[80], sd[80];
	char		 out[PATH_MAX + 32];
	int		 fd, i, ok;

	why[0] = '\0';
	(void)snprintf(copy, sizeof(copy), "%s/esp.img", w);
	if (disk_copy(img, copy) != 0 || attach(copy, 0, loop,
	    sizeof(loop)) != 0) {
		(void)snprintf(why, len, "no copy of the disk, or no loop");
		return;
	}
	(void)snprintf(esp, sizeof(esp), "%sp1", loop);
	(void)snprintf(out, sizeof(out), "%s/esp-restore-sd.out", outdir);
	if (part_named(loop, "swmdata", sd, sizeof(sd)) != 0 ||
	    cmd((const char *[]){ swmtool, "esp", "restore", "--esp", sd,
	    NULL }, NULL, out, CMD_S) == 0 || !has(out, "is not "
	    "appliance's ESP")) {
		(void)snprintf(why, len, "swmdata as the ESP not refused (see "
		    "esp-restore-sd.out)");
		detach(loop);
		return;
	}
	(void)snprintf(out, sizeof(out), "%s/esp-restore.out", outdir);
	ok = (fd = open(esp, O_WRONLY | O_CLOEXEC)) >= 0;
	for (i = 0; ok && i < 8; i++)
		ok = write(fd, zero, sizeof(zero)) == (ssize_t)sizeof(zero);
	if (fd >= 0 && (fsync(fd) != 0 || close(fd) != 0))
		ok = 0;
	if (!ok)
		(void)snprintf(why, len, "the ESP not zeroed");
	else if (cmd((const char *[]){ swmtool, "esp", "restore", "--esp",
	    esp, NULL }, NULL, out, CMD_S) != 0 || !has(out, "esp restore: "
	    "ESP as it was at ") || !has(out, "esp restore: done"))
		(void)snprintf(why, len, "esp restore (see esp-restore.out)");
	detach(loop);
	if (why[0] != '\0')
		return;
	img = copy;
	boot(ESP_BOOT, WORLD, pass1, "session ab: launched", 0,
	    (const char *[]){ "--powerdown", NULL }, (const char *[]){
	    "session ab: launched", NULL }, (const char *[]){ "launch failed",
	    NULL });
	(void)snprintf(why, len, "%s", boot_why(ESP_BOOT));
	img = was;
	(void)unlink(copy);
}

/*
 * A run of MOD+Shift+F2 in a session as the probe wrote it: its uid
 * ("== <uid>"), /run/disk's file system, or its first partition's at
 * /run/disk/1 (its line in /proc/mounts; none: not mounted, as in ab,
 * whose run copies the probe home), the lines of its hot.log ("hot" the
 * probe's, "fat" the host's), and its top's owner.
 */
struct hot_run {
	char	uid[16];
	char	fs[16];
	char	owner[16];
	int	hot;
	int	fat;
};

/* r into *out when it is run n (*k so far) that saw /run/disk: 1, 0. */
static int
hot_took(const struct hot_run *r, int n, int *k, struct hot_run *out)
{
	int	seen;

	if (r->uid[0] == '\0' || r->fs[0] == '\0')
		return (0);
	seen = (*k)++;
	if (n >= 0 && seen != n)
		return (0);
	*out = *r;
	return (1);
}

/* Run n of t that saw /run/disk mounted, the last when n is -1: 0, -1. */
static int
hot_run(const char *t, int n, struct hot_run *out)
{
	struct hot_run	 r;
	const char	*l, *e;
	char		 line[256], a[16], m[16], p[16];
	int		 k = 0, found = -1;

	memset(&r, 0, sizeof(r));
	for (l = t; *l != '\0'; l = *e != '\0' ? e + 1 : e) {
		e = strchrnul(l, '\n');
		(void)snprintf(line, sizeof(line), "%.*s", (int)(e - l), l);
		if (strncmp(line, "== ", 3) == 0) {
			if (hot_took(&r, n, &k, out))
				found = 0;
			memset(&r, 0, sizeof(r));
			(void)sscanf(line, "== %15s", r.uid);
		} else if (sscanf(line, "%*s %15s %15s", p, m) == 2 &&
		    (strcmp(p, "/run/disk") == 0 ||
		    strcmp(p, "/run/disk/1") == 0))
			(void)snprintf(r.fs, sizeof(r.fs), "%s", m);
		else if (strcmp(line, "hot") == 0)
			r.hot++;
		else if (strcmp(line, "fat") == 0)
			r.fat++;
		else if (sscanf(line, "%15[0-9] %15[0-7]", a, m) == 2)
			(void)snprintf(r.owner, sizeof(r.owner), "%s", a);
	}
	if (hot_took(&r, n, &k, out))
		found = 0;
	return (found);
}

/*
 * ab's hot.probe after boot b, off its home as read-boot-log.sh reads
 * it, its log replayed: the boot's last writes may be only there.  The
 * script's output in bootlog-<b>.  NULL when the disk does not open.
 */
static char *
hot_probe(int b)
{
	char	dir[PATH_MAX + 32], out[PATH_MAX + 32], f[PATH_MAX + 48];
	char	sh[PATH_MAX + 64], penv[160], uenv[64], *t;
	int	rc;

	(void)snprintf(dir, sizeof(dir), "%s/bootlog-%d", outdir, b);
	(void)snprintf(out, sizeof(out), "%s/bootlog-%d.out", outdir, b);
	(void)snprintf(sh, sizeof(sh), "%s/scripts/appliance/read-boot-log.sh",
	    tree);
	(void)snprintf(penv, sizeof(penv), "SWM_WPASS=%s", pass1);
	/* Its copies the caller's, as the script gives them. */
	(void)snprintf(uenv, sizeof(uenv), "SUDO_USER=%s",
	    getenv("SUDO_USER") != NULL ? getenv("SUDO_USER") : "root");
	rc = cmd((const char *[]){ "sh", sh, img, WORLD, dir, NULL },
	    (const char *[]){ penv, "READ_HOME=1", uenv, NULL }, out, CMD_S);
	explicit_bzero(penv, sizeof(penv));
	if (rc != 0)
		return (NULL);
	(void)snprintf(f, sizeof(f), "%s/hot.probe", dir);
	return ((t = slurp(f)) != NULL ? t : strdup("none\n"));
}

/*
 * Why run n of the probe t did not see /run/disk as fs, its top its
 * user's, its hot.log hot of the probe's lines and fat of the host's.
 */
static void
hot_run_why(const char *t, int n, const char *fs, int hot, int fat,
    char *why, size_t len)
{
	struct hot_run	r;

	if (hot_run(t, n, &r) != 0)
		(void)snprintf(why, len, "vm1's probe %d never saw /run/disk "
		    "mounted: %.120s", n, t);
	else if (strcmp(r.fs, fs) != 0)
		(void)snprintf(why, len, "/run/disk is %s, not %s", r.fs, fs);
	else if (strcmp(r.owner, r.uid) != 0 || strcmp(r.uid, "0") == 0)
		(void)snprintf(why, len, "its top is uid %s's, not the "
		    "session's (%s)", r.owner[0] != '\0' ? r.owner : "?",
		    r.uid);
	else if (r.hot != hot || r.fat != fat)
		(void)snprintf(why, len, "its hot.log holds %d of the probe's "
		    "lines and %d of the host's, not %d and %d", r.hot, r.fat,
		    hot, fat);
}

/* The probe's runs, after the boot b: why its run n is not as it should be. */
static void
hot_why(int b, int n, const char *fs, int hot, int fat, char *why,
    size_t len)
{
	char	*t;

	(void)snprintf(why, len, "%s", boot_why(b));
	if (why[0] != '\0')
		return;
	if ((t = hot_probe(b)) == NULL) {
		(void)snprintf(why, len, "the disk does not open (see "
		    "bootlog-%d.out)", b);
		return;
	}
	hot_run_why(t, n, fs, hot, fat, why, len);
	if (why[0] == '\0' && n == 1)
		hot_run_why(t, 0, fs, hot - 1, fat, why, len);
	free(t);
}

/*
 * A GPT the host made on path, a FAT on its first partition (the host's
 * kernel reads the table, the loop's partition scan), its hot.log "fat":
 * NULL, or why not.
 */
static const char *
fat_made(const char *path)
{
	char	out[PATH_MAX + 32], pt[PATH_MAX + 32], f[PATH_MAX + 48];
	char	dev[64], part[64];
	int	fd, ok;

	(void)snprintf(out, sizeof(out), "%s/fat.out", outdir);
	(void)snprintf(pt, sizeof(pt), "%s/pt", w);
	(void)snprintf(f, sizeof(f), "%s/hot.log", pt);
	if (blank_disk(path, HOT_SIZE) != 0 ||
	    cmd_typed((const char *[]){ "sfdisk", "-q", path, NULL }, NULL, out,
	    CMD_S, "label: gpt\ntype=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, "
	    "name=hotfat\n", 0) != 0)
		return ("no partition table made (see fat.out)");
	if (attach(path, 0, dev, sizeof(dev)) != 0)
		return ("the disk not attached");
	if (part_named(dev, "hotfat", part, sizeof(part)) != 0 ||
	    cmd((const char *[]){ "mkfs.vfat", "-n", "HOTFAT", part, NULL },
	    NULL, out, CMD_S) != 0) {
		detach(dev);
		return ("no FAT made on its partition (see fat.out)");
	}
	if (mount(part, pt, "vfat", MS_NODEV | MS_NOSUID | MS_NOEXEC,
	    NULL) != 0) {
		detach(dev);
		return ("the FAT not mounted");
	}
	ok = (fd = open(f, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0644)) >= 0 && write(fd, "fat\n", 4) == 4;
	if (fd >= 0 && close(fd) != 0)
		ok = 0;
	if (umount(pt) != 0)
		ok = 0;
	detach(dev);
	return (ok ? NULL : "no file on the FAT");
}

/*
 * Why boot b's log says the dom0 kernel read a table other than the boot
 * disk's, or "": PID 1 asked the boot disk's, the kernel listed its
 * partitions, and none of the USB disk's, whose first partition the host
 * made.
 */
static void
parts_why(int b, char *why, size_t len)
{
	char	*t;

	(void)snprintf(why, len, "%s", boot_why(b));
	if (why[0] != '\0')
		return;
	if ((t = slurp(boots[b].log)) == NULL)
		(void)snprintf(why, len, "no log");
	else if (!log_has(t, "the boot disk /dev/nvme0n1: its partitions "
	    "asked"))
		(void)snprintf(why, len, "never \"the boot disk /dev/nvme0n1: "
		    "its partitions asked\"");
	else if (!log_has(t, " nvme0n1: p1 p2"))
		(void)snprintf(why, len, "no kernel line lists nvme0n1's "
		    "partitions");
	else if (log_has(t, " sda: sda1"))
		(void)snprintf(why, len, "the dom0 kernel made sda1");
	free(t);
}

/*
 * The hot-plug legs, each disk the
 * boot's USB one, out until plugged past the boot's window; F6's keys
 * select it, the list's last.  vm1's probe, and ab's, which copies it
 * home through /share.
 */
static void
hot_legs(void)
{
	const char	*was = bplace, *e;
	char		 hot[PATH_MAX + 32], fat[PATH_MAX + 32];
	char		 shot[4][PATH_MAX + 32], why[512];
	size_t		 i;

	(void)snprintf(hot, sizeof(hot), "%s/hot.img", w);
	(void)snprintf(fat, sizeof(fat), "%s/fat.img", w);
	for (i = 0; i < sizeof(shot) / sizeof(shot[0]); i++)
		(void)snprintf(shot[i], sizeof(shot[i]), "%s/hot-%zu.ppm",
		    outdir, i);
	bplace = hot;
	if (blank_disk(hot, HOT_SIZE) != 0)
		(void)snprintf(why, sizeof(why), "no blank disk");
	else {
		boot(HOT_BOOT, WORLD, pass1, "session ab: launched", 1,
		    (const char *[]){ "--until", "session vm3: launched",
		    "--wait", "10", "--plug", "--wait", "10", "--key",
		    "meta_l f6", "--wait", "3", "--key", "down", "--wait", "2",
		    "--keyshot", shot[0], "--key", "a", "--wait", "2",
		    "--keyshot", shot[1], "--type-env", "SWM_TEST_PASS",
		    "--within", "60", "--until", "made a hot-plug disk",
		    "--wait", "3", "--key", "g", "--wait", "2", "--key", "1",
		    "--within", "120", "--until", "given to vm1, mounted there",
		    "--key", "esc", "--key", "meta_l 2", "--wait", "3",
		    "--key", "meta_l shift f2", "--wait", "8", "--key",
		    "meta_l f6", "--wait", "3", "--key", "down", "--wait", "2",
		    "--keyshot", shot[2], "--key", "e", "--within", "60",
		    "--until", "safe to remove",
		    "--key", "g", "--wait", "2", "--key", "1", "--wait", "10",
		    "--key", "esc", "--key", "meta_l 2", "--wait", "3",
		    "--key", "meta_l shift f2", "--wait", "8", "--key",
		    "meta_l 1", "--wait", "3", "--key", "meta_l shift f2",
		    "--wait", "8", "--unplug", "--within", "60", "--until",
		    "pulled while vm1 had it", "--within", "60", "--until",
		    "alert #01030001", "--powerdown", NULL }, (const char *[]){
		    "panel 6: asking to add sda",
		    "monitor: disk sda: made a hot-plug disk",
		    "panel 6: disk sda: giving to vm1",
		    "monitor: disk sda: given to vm1, mounted there",
		    "monitor: disk sda: safe to remove",
		    "monitor: disk sda: pulled while vm1 had it",
		    "alert #01030001.FFFFFFFF vm1: hot-plug disk pulled", NULL },
		    (const char *[]){ "launch failed", "sda not prepared",
		    "sda not given", "sda not ejected", "vm1 as it is",
		    "not mounted there", "no word from it",
		    "vm1, no answer", NULL });
		hot_why(HOT_BOOT, 1, "xfs", 2, 0, why, sizeof(why));
	}
	tally_check(why[0] == '\0', "hotdisk: a blank USB disk plugged in "
	    "made a hot-plug disk by F6 and the password, given to vm1, "
	    "mounted at /run/disk as XFS, its top vm1's user's, written; "
	    "ejected safe to remove, given again, the line still there; "
	    "pulled while given, said and alerted%s%s",
	    why[0] != '\0' ? ": " : "", why);

	/*
	 * foreign: a GPT the host made, a FAT on its first partition, a file
	 * on it, given as it is.
	 */
	bplace = fat;
	if ((e = fat_made(fat)) != NULL)
		(void)snprintf(why, sizeof(why), "%s", e);
	else {
		boot(FAT_BOOT, WORLD, pass1, "session ab: launched", 1,
		    (const char *[]){ "--until", "session vm3: launched",
		    "--wait", "10", "--plug", "--wait", "10", "--key",
		    "meta_l f6", "--wait", "3", "--key", "down", "--wait", "2",
		    "--key", "g", "--wait", "2", "--key", "1", "--within",
		    "120", "--until", "given to vm1 as it is, mounted there",
		    "--key", "esc", "--key", "meta_l 2", "--wait", "3",
		    "--key", "meta_l shift f2", "--wait", "8", "--key",
		    "meta_l f6", "--wait", "3", "--key", "down", "--wait", "2",
		    "--keyshot", shot[3], "--key", "e", "--within", "60",
		    "--until", "safe to remove", "--key", "esc", "--key",
		    "meta_l 1", "--wait", "3", "--key", "meta_l shift f2",
		    "--wait", "8",
		    "--powerdown", NULL }, (const char *[]){
		    "monitor: disk sda: given to vm1 as it is, mounted there",
		    "monitor: disk sda: safe to remove", NULL },
		    (const char *[]){ "launch failed", "sda not given",
		    "sda not ejected", "made a hot-plug disk",
		    "not mounted there", "no word from it", "vm1, no answer",
		    "pulled while", NULL });
		hot_why(FAT_BOOT, -1, "vfat", 1, 1, why, sizeof(why));
	}
	tally_check(why[0] == '\0', "foreign: a FAT the host made on its GPT's "
	    "first partition, given to vm1 as it is, mounted at /run/disk/1, "
	    "its file read and written, its top vm1's user's; ejected safe to "
	    "remove%s%s", why[0] != '\0' ? ": " : "", why);
	if (e == NULL)
		parts_why(FAT_BOOT, why, sizeof(why));
	tally_check(why[0] == '\0', "foreign: the dom0 kernel read the boot "
	    "disk's table alone, as PID 1 asked: its partitions listed, the "
	    "USB disk's none%s%s", why[0] != '\0' ? ": " : "", why);

	/* container: a blank disk made ours, given to ab through a disk VM. */
	bplace = hot;
	if (blank_disk(hot, HOT_SIZE) != 0)
		(void)snprintf(why, sizeof(why), "no blank disk");
	else {
		boot(CT_BOOT, WORLD, pass1, "session ab: launched", 1,
		    (const char *[]){ "--until", "session vm3: launched",
		    "--wait", "10", "--plug", "--wait", "10", "--key",
		    "meta_l f6", "--wait", "3", "--key", "down", "--wait", "2",
		    "--key", "a", "--wait", "2", "--type-env", "SWM_TEST_PASS",
		    "--within", "60", "--until", "made a hot-plug disk",
		    "--wait", "3", "--key", "g", "--wait", "2", "--key", "4",
		    "--within", "120", "--until", "given to ab, mounted there",
		    "--key", "esc", "--key", "meta_l 1", "--wait", "3",
		    "--key", "meta_l shift f2", "--wait", "8", "--key",
		    "meta_l f6", "--wait", "3", "--key", "down", "--wait", "2",
		    "--key", "e", "--within", "60", "--until",
		    "safe to remove", "--key", "esc", "--powerdown", NULL },
		    (const char *[]){
		    "panel 6: disk sda: giving to ab",
		    "monitor: disk.vm0 for ab started",
		    "monitor: disk sda: given to ab, mounted there",
		    "monitor: disk sda: safe to remove", NULL },
		    (const char *[]){ "launch failed", "sda not prepared",
		    "sda not given", "sda not ejected", "not mounted there",
		    "no word from it", "ab, no answer",
		    "its disk VM did not start",
		    "its /run/disk could not be made", NULL });
		hot_why(CT_BOOT, -1, "fuse", 1, 0, why, sizeof(why));
	}
	tally_check(why[0] == '\0', "container: a blank USB disk made ours, "
	    "given to the container ab through a disk VM, at /run/disk over "
	    "FUSE, its top ab's user's, written; ejected safe to remove%s%s",
	    why[0] != '\0' ? ": " : "", why);
	bplace = was;
	(void)unlink(hot);
	(void)unlink(fat);
}

int
main(int argc, char *argv[])
{
	/* MOD+Shift+F6 adds the hour to ~/travel.log; boot 7's power cut is
	 * before it, boot 9 is the decoy's. */
	static const int	 pressed[BOOTS] = { 1, 1, 1, 1, 1, 1, 1, 0, 1,
				    0, 0, 0, 1 };
	struct tm		 tm;
	char			 why[512], s0[160], s1[160];
	char			 vlog[PATH_MAX + 32];
	const char		*e;
	char			*lt;
	int			 i, k, fd, prior = 0, plan;

	/*
	 * TRAVEL_ONLY=nfs: the network legs alone, on the disk as given;
	 * =local: the others.  The network legs copy the disk before the
	 * others boot it, so the two halves are the whole apart.
	 */
	only_nfs = getenv("TRAVEL_ONLY") != NULL &&
	    strcmp(getenv("TRAVEL_ONLY"), "nfs") == 0;
	only_local = getenv("TRAVEL_ONLY") != NULL &&
	    strcmp(getenv("TRAVEL_ONLY"), "local") == 0;
	only_hot = getenv("TRAVEL_ONLY") != NULL &&
	    strcmp(getenv("TRAVEL_ONLY"), "hotdisk") == 0;
	only_devvm = getenv("TRAVEL_ONLY") != NULL &&
	    strcmp(getenv("TRAVEL_ONLY"), "devvm") == 0;
	plan = only_nfs ? NFS_PLAN : only_local ? PLAN - NFS_PLAN - HOT_PLAN :
	    only_hot ? HOT_PLAN : only_devvm ? DEVVM_PLAN : PLAN;
	tally_plan(plan);
	e2e_signals();
	if (argc != 3) {
		fprintf(stderr, "usage: test_travel IMG OUTDIR\n");
		return (2);
	}
	img = argv[1];
	outdir = argv[2];
	printf("time travel on the installed box, through its points and a "
	    "USB place:\n");
	pass1 = getenv("SWM_WPASS1");
	pass2 = getenv("SWM_WPASS2");
	pass3 = getenv("SWM_WPASS3");
	pass4 = getenv("SWM_WPASS4");
	ovmf = (e = getenv("OVMF")) != NULL ? e :
	    "/usr/share/qemu/edk2-x86_64-code.fd";
	ovmf_vars = (e = getenv("OVMF_VARS")) != NULL ? e :
	    "/usr/share/qemu/edk2-i386-vars.fd";
	if (realpath(REGRESS_DIR "/..", tree) == NULL)
		tally_skip("no tree at %s/..", REGRESS_DIR);
	(void)snprintf(driver, sizeof(driver), "%s/build/regress/qemu_console",
	    tree);
	(void)snprintf(keys_open, sizeof(keys_open),
	    "%s/build/regress/keys_open_disk", tree);
	/*
	 * swmtool as rescue has it: the TEST release key (--tree and
	 * --vmlog) and the release's kernel key (the kernels it lays).
	 */
	(void)snprintf(swmtool, sizeof(swmtool),
	    "%s/build/regress/swmtool-proof", tree);
	if (geteuid() != 0 || pass1 == NULL || pass3 == NULL ||
	    pass4 == NULL || access(img, R_OK | W_OK) != 0 ||
	    access(driver, X_OK) != 0 || access(keys_open, X_OK) != 0 ||
	    access(swmtool, X_OK) != 0 ||
	    access(ovmf, R_OK) != 0 || access(ovmf_vars, R_OK) != 0)
		tally_skip("needs root, SWM_WPASS1, 3 and 4, the disk, OVMF, "
		    "qemu_console, keys_open_disk and swmtool");
	nokvm = access("/dev/kvm", R_OK | W_OK) != 0;
	/* The mounts this run makes are its own, /mnt too. */
	if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC |
	    MS_PRIVATE, NULL) != 0 || mount("tmpfs", "/mnt", "tmpfs",
	    MS_NOSUID, "mode=0755") != 0) {
		tally_fail("a mount namespace of this run's own: %s",
		    strerror(errno));
		return (tally_done());
	}
	(void)snprintf(w, sizeof(w), "/var/tmp/swm-travel.XXXXXX");
	if (mkdtemp(w) == NULL) {
		tally_fail("no scratch in /var/tmp: %s", strerror(errno));
		return (tally_done());
	}
	(void)snprintf(place, sizeof(place), "%s/place.img", w);
	(void)snprintf(place2, sizeof(place2), "%s/place2.img", w);
	bplace = place;
	(void)snprintf(pwf, sizeof(pwf), "%s/pw", w);
	(void)snprintf(pwf4, sizeof(pwf4), "%s/pw4", w);
	(void)snprintf(pwnew, sizeof(pwnew), "%s/pwnew", w);
	(void)snprintf(vlog, sizeof(vlog), "%s/esp", w);
	(void)mkdir(vlog, 0700);
	(void)snprintf(vlog, sizeof(vlog), "%s/sd", w);
	(void)mkdir(vlog, 0700);
	(void)snprintf(vlog, sizeof(vlog), "%s/pt", w);
	(void)mkdir(vlog, 0700);
	(void)snprintf(vlog, sizeof(vlog), "%s/efi", w);
	(void)mkdir(vlog, 0700);
	(void)snprintf(vlog, sizeof(vlog), "%s/store", w);
	(void)mkdir(vlog, 0700);
	/* swmtool takes a passwords file of root's, 0600, the user's line. */
	if ((fd = open(pwf, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0 ||
	    dprintf(fd, "%s %s\n", WORLD, pass1) < 0 || close(fd) != 0 ||
	    (fd = open(pwf4, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0 ||
	    dprintf(fd, "%s %s\n", RESCUE, pass4) < 0 || close(fd) != 0 ||
	    (pass2 != NULL && ((fd = open(pwnew, O_WRONLY | O_CREAT | O_EXCL,
	    0600)) < 0 || dprintf(fd, "%sb %s\n", WORLD, pass2) < 0 ||
	    close(fd) != 0))) {
		tally_fail("the passwords file");
		return (tally_done());
	}
	/* Two hours past now: the copy's points and floor are now's. */
	t0 = (time(NULL) / 3600 + 2) * 3600;
	for (k = 0; k < BOOTS; k++) {
		time_t	h = hour_of(k);

		(void)gmtime_r(&h, &tm);
		(void)strftime(hours[k], sizeof(hours[k]), "%Y%m%dT%HZ", &tm);
	}

	if (only_hot)
		goto hot_leg;
	/*
	 * TRAVEL_ONLY=devvm: dev.vm's legs alone, a blank disk as the place,
	 * allow_hotplug off as the f7 leg leaves it in a whole run.
	 */
	if (only_devvm) {
		if (blank_disk(place, PLACE_SIZE) != 0 ||
		    conf_edit("allow_hotplug\t\t= 1\n", NULL, "hotplug-off") != 0) {
			for (k = 0; k < plan; k++)
				tally_fail("not reached: no place disk, or "
				    "allow_hotplug not dropped");
			goto done;
		}
		goto devvm_leg;
	}
	/*
	 * nfs's own disk, a copy before the USB place: rescue makes a place
	 * only for a world with none, as a user who starts with NFS has.
	 */
	(void)snprintf(nfsimg, sizeof(nfsimg), "%s/nfs.img", w);
	if (disk_copy(img, nfsimg) != 0)
		nfsimg[0] = '\0';
	(void)snprintf(smbimg, sizeof(smbimg), "%s/smb.img", w);
	if (disk_copy(img, smbimg) != 0)
		smbimg[0] = '\0';
	/* The boots' USB disk, blank: no USB place made in this mode. */
	if (only_nfs) {
		if (blank_disk(place, PLACE_SIZE) != 0)
			nfsimg[0] = '\0';
		goto nfs_leg;
	}
	if (place_init() != 0) {
		tally_fail("the place made the world's (see %s/place-init.out)",
		    outdir);
		for (k = 1; k < plan; k++)
			tally_fail("not reached: no place");
		goto done;
	}

	/*
	 * travel: boots 0-3, each copied to the place.  Boot 0's whole
	 * copy is scrubbed; boots 1-3, within its day, are not, and each
	 * builds on a clean base, never read back first.
	 */
	for (k = 0; k < 4; k++)
		boot(k, WORLD, pass1, "session ab: launched", 0,
		    k == 0 ? (const char *[]){ "--until",
		    "session vm3: launched", "--key", "meta_l shift f6",
		    "--until", F6_SPAWNED, "--until",
		    "monitor: place: scrubbed",
		    "--powerdown", NULL } :
		    (const char *[]){ "--until", "session vm3: launched",
		    "--key", "meta_l shift f6", "--until", F6_SPAWNED,
		    "--until", "monitor: place: copied", "--powerdown", NULL },
		    k == 0 ? (const char *[]){
		    "monitor: points: a point taken",
		    "monitor: place: copied, whole",
		    "monitor: place: a scrub is due",
		    "monitor: place: scrubbed", NULL } : (const char *[]){
		    "monitor: points: a point taken",
		    "monitor: place: copied", NULL },
		    k == 0 ? (const char *[]){
		    "monitor: points: this hour's is there",
		    "the copy child died", "no copy to scrub", NULL } :
		    (const char *[]){
		    "monitor: points: this hour's is there",
		    "the copy child died", "a scrub is due",
		    "its base read back whole first", "copied, whole",
		    NULL });
	/*
	 * hotplug: out at the boot, then in, after the boot's window.  The
	 * install proof's box takes a device then (allow_hotplug=1, its
	 * answer); F7's scan is the way in on a box that does not (f7).
	 */
	boot(4, WORLD, pass1, "session ab: launched", 1, (const char *[]){
	    "--until", "session vm3: launched", "--key", "meta_l shift f6",
	    "--wait", "10", "--plug", "--until", "monitor: place: copied",
	    "--powerdown", NULL }, (const char *[]){
	    "monitor: points: a point taken",
	    "runtime hotplug allowed (allow_hotplug=1)",
	    "qemu_console: the place plugged", "monitor: place: copied",
	    NULL }, (const char *[]){ "monitor: points: this hour's is there",
	    "the copy child died", "copied, whole",
	    "its base read back whole first", NULL });
	/*
	 * pulled: as the copy begins; the next boot's copy a delta.  The
	 * place slowed and pulled at the copy's first line: a session starts
	 * after its home's point, so the hour's delta holds only what the
	 * boot before wrote, a few writes; slowed before the first of them,
	 * the copy outlasts the pull, which the guest sees seconds after.
	 */
	boot(5, WORLD, pass1, "monitor: place: a copy begins", 0,
	    (const char *[]){ "--place-slow", "--unplug", "--until",
	    "the place's disk was pulled", "--until",
	    "session vm3: launched", "--key", "meta_l shift f6", "--until",
	    F6_SPAWNED, "--powerdown", NULL }, (const char *[]){
	    "monitor: points: a point taken", "qemu_console: the place pulled",
	    "the place's disk was pulled", NULL },
	    (const char *[]){ "monitor: place: copied", NULL });
	boot(6, WORLD, pass1, "session ab: launched", 0, (const char *[]){
	    "--until", "session vm3: launched", "--key", "meta_l shift f6",
	    "--until", F6_SPAWNED, "--until", "monitor: place: copied",
	    "--powerdown",
	    NULL }, (const char *[]){ "monitor: points: a point taken",
	    "monitor: place: copied, its base read back whole first",
	    NULL }, (const char *[]){ "monitor: place: copied, whole",
	    "the copy child died", NULL });
	/*
	 * powercut: as the copy begins; the next boot the same.  Past its
	 * point, a write to the home (MOD+Shift+F5's opened.probe, never
	 * travel.log) and XFS's log flush (30 s) before the cut, so the log
	 * it leaves dirty is the home's whatever the box's load: the next
	 * boot's mount replays it, and its point is taken.  The copy cannot
	 * end first: the place is slowed at the copy's first line, before
	 * its first write (boot()), to the 4 KB/s at which the hour's
	 * changed extents take longer than the wait to the cut.
	 */
	boot(7, WORLD, pass1, "monitor: place: a copy begins", 0,
	    (const char *[]){ "--place-slow", "--until",
	    "session vm3: launched", "--key", "meta_l shift f5", "--until",
	    F5_SPAWNED, "--wait",
	    "35", "--cut", NULL },
	    (const char *[]){ "monitor: points: a point taken",
	    "qemu_console: the power cut", NULL }, (const char *[]){
	    "monitor: place: copied", NULL });
	/* qemu_console after a cut: qemu gone under it, its exit no reason. */
	if (!boots[7].ok && strncmp(boots[7].why, "qemu_console exit", 17) ==
	    0 && has(boots[7].log, "qemu_console: the power cut")) {
		boots[7].ok = 1;
		boots[7].why[0] = '\0';
	}
	boot(8, WORLD, pass1, "session ab: launched", 0, (const char *[]){
	    "--until", "session vm3: launched", "--key", "meta_l shift f6",
	    "--until", F6_SPAWNED, "--until", "monitor: place: copied",
	    "--powerdown",
	    NULL }, (const char *[]){ "monitor: points: a point taken",
	    "monitor: place: copied, its base read back whole first",
	    NULL }, (const char *[]){ "monitor: points: unchanged: no point",
	    "monitor: place: copied, whole", "the copy child died", NULL });
	/* decoy: the place in, no ttvm, its bytes the same. */
	s0[0] = s1[0] = '\0';
	if (place_sum(s0, sizeof(s0)) != 0)
		say(&boots[9], "the place's sum before");
	else {
		boot(9, DECOY, pass3, "session decoy: handshake ok", 0,
		    (const char *[]){ "--wait", "30", "--powerdown", NULL },
		    NULL, (const char *[]){ "session " TTVM_NAME,
		    "monitor: place:", NULL });
		if (place_sum(s1, sizeof(s1)) != 0 || strcmp(s0, s1) != 0)
			say(&boots[9], "the place's bytes changed under the "
			    "decoy");
	}

	if (read_back() != 0) {
		tally_fail("the disk read back (see %s/read.out)", outdir);
		for (k = 1; k < plan; k++)
			tally_fail("not reached: the disk not read back");
		goto done;
	}

	/* travel */
	why[0] = '\0';
	for (k = 0; k < 4 && why[0] == '\0'; k++)
		(void)snprintf(why, sizeof(why), "%s", boot_why(k));
	for (k = 0; k < 4 && why[0] == '\0'; k++)
		point_why(k, pressed, why, sizeof(why));
	for (k = 0; k < 4 && why[0] == '\0'; k++)
		copy_why(k, pressed, why, sizeof(why));
	for (k = 0; k < 4 && why[0] == '\0'; k++) {
		for (i = 0; i < nvmpts && strcmp(vmpts[i], hours[k]) != 0; i++)
			;
		if (i == nvmpts)
			(void)snprintf(why, sizeof(why), "the VM session "
			    VM_SESSION "'s disk has no point of %s", hours[k]);
		/* Its guest's PID 1 said hello on the quiesce's port. */
		if (why[0] == '\0' && (lt = slurp(boots[k].log)) != NULL) {
			if (!log_has(lt, "monitor: points: " VM_SESSION ": its "
			    "guest quiesces before each point"))
				(void)snprintf(why, sizeof(why), "boot %d: the "
				    "VM session " VM_SESSION "'s guest never "
				    "said hello on its quiesce port", k);
			free(lt);
		}
	}
	tally_check(why[0] == '\0', "travel: four boots an hour apart, each "
	    "point the home as its boot left it (its power-down point), "
	    "each copied to the USB place before the press and read back "
	    "off it, the password alone the same, scrubbed once in its day, "
	    "each delta on a clean base; a VM session's disk a point each "
	    "hour too, its guest's quiesce there%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/* hotplug */
	(void)snprintf(why, sizeof(why), "%s", boot_why(4));
	if (why[0] == '\0')
		point_why(4, pressed, why, sizeof(why));
	if (why[0] == '\0')
		copy_why(4, pressed, why, sizeof(why));
	tally_check(why[0] == '\0', "hotplug: the place out at the boot, "
	    "plugged past its window, copied, read back the same%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/* pulled */
	(void)snprintf(why, sizeof(why), "%s", boot_why(5));
	if (why[0] == '\0')
		(void)snprintf(why, sizeof(why), "%s", boot_why(6));
	for (k = 5; k <= 6 && why[0] == '\0'; k++)
		point_why(k, pressed, why, sizeof(why));
	if (why[0] == '\0')
		nocopy_why(5, why, sizeof(why));
	for (k = 0; k <= 6 && why[0] == '\0'; k++)
		if (k != 5)
			copy_why(k, pressed, why, sizeof(why));
	tally_check(why[0] == '\0', "pulled: the disk pulled while the job "
	    "ran, no copy of that hour; the next boot's a delta off the "
	    "unclean record's base, and every copy before reads back%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/* powercut */
	(void)snprintf(why, sizeof(why), "%s", boot_why(7));
	if (why[0] == '\0')
		(void)snprintf(why, sizeof(why), "%s", boot_why(8));
	if (why[0] == '\0')
		point_why(7, pressed, why, sizeof(why));
	/* The replay changed the home's log, not its files. */
	if (why[0] == '\0') {
		char	*c = NULL;

		/* Hour 8's copy: its point as taken, before the press. */
		if (point_text(hours[7]) == NULL || place_read(hours[8],
		    &c) != 0 || strcmp(c, point_text(hours[7])) != 0)
			(void)snprintf(why, sizeof(why), "no copy of %s "
			    "holding %s's files (its log replayed)", hours[8],
			    hours[7]);
		free(c);
	}
	for (k = 0; k <= 8 && why[0] == '\0'; k++)
		if (k == 7)
			nocopy_why(k, why, sizeof(why));
		else if (k != 5)
			copy_why(k, pressed, why, sizeof(why));
	if (why[0] == '\0') {
		want_text(10, pressed, s0, sizeof(s0));	/* read after 9 */
		if (home_text == NULL || strcmp(home_text, s0) != 0)
			(void)snprintf(why, sizeof(why), "the home does not "
			    "hold the hours pressed");
	}
	tally_check(why[0] == '\0', "powercut: the power cut while the job "
	    "ran, no copy of that hour; the next boot's point the home its "
	    "log replayed, copied a delta, and every copy before reads back, "
	    "the home every hour pressed%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/* decoy */
	(void)snprintf(why, sizeof(why), "%s", boot_why(9));
	tally_check(why[0] == '\0', "decoy: booted with the place in, no "
	    "ttvm, the place's bytes the same%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/* f11 off: F11 turns points off; a boot keeps it; d. */
	/*
	 * After the boot's point and its home's copy: TM_SET is refused
	 * while one of the home's runs (the share's job is not the home's).
	 */
	boot(10, WORLD, pass1, "session ab: launched", 0, (const char *[]){
	    "--until", "session vm3: launched", "--until",
	    "monitor: place: copied", "--key", "meta_l f11",
	    "--key", "o", "--wait", "2",
	    "--type-env", "SWM_TEST_PASS",
	    "--until", "monitor: points: off, set in F11", "--key", "esc",
	    "--powerdown", NULL }, (const char *[]){
	    "panel 11: open", "panel 11: asking",
	    "monitor: points: off, set in F11", NULL }, (const char *[]){
	    "F11 refused", "the copy child died", NULL });
	boot(11, WORLD, pass1, "session ab: launched", 0, (const char *[]){
	    "--until", "session vm3: launched", "--wait", "10", "--key",
	    "meta_l f11", "--key", "d", "--key", "a",
	    "--wait", "2", "--type-env", "SWM_TEST_PASS",
	    "--until", "deleted in F11: every point goes",
	    "--until", "monitor: points: points thinned", "--key", "o",
	    "--key", "y",
	    "--until", "monitor: points: on, set in F11", "--key", "esc",
	    "--powerdown", NULL }, (const char *[]){
	    "monitor: points: off, set in F11",
	    "deleted in F11: every point goes",
	    "monitor: points: on, set in F11", NULL }, (const char *[]){
	    "monitor: points: a point taken (ab)", "F11 refused", NULL });
	/*
	 * f11 mount: the hour's point mounted in the session by b, its top
	 * directory paged in F11 once the mount is done, read, unmounted;
	 * then s, the share's point of the hour by m, mounted, unmounted.
	 * Enter shows a point's details first, asking nothing.
	 */
	boot(12, WORLD, pass1, "session ab: launched", 0, (const char *[]){
	    "--until", "session vm3: launched", "--key", "meta_l shift f6",
	    "--until", F6_SPAWNED, "--until", "monitor: place: copied",
	    "--key", "meta_l f11", "--key", "ret", "--key", "b",
	    "--until", "monitor: points: a point mounted in its session",
	    "--until", "panel 11: a page of the point",
	    "--key", "esc",
	    "--key", "esc", "--key", "esc",
	    "--key", "meta_l shift f5",
	    "--until", F5_SPAWNED, "--key", "meta_l f11", "--wait", "3",
	    "--key", "u",
	    "--until", "monitor: points: a point unmounted",
	    "--key", "s", "--wait", "3", "--key", "m", "--until",
	    "monitor: points: a point of the share mounted in its session",
	    "--wait", "3", "--key", "u",
	    "--until", "monitor: points: a point of the share unmounted",
	    "--key", "esc", "--powerdown", NULL }, (const char *[]){
	    "monitor: points: on, set in F11",
	    "monitor: points: a point taken (ab)",
	    "monitor: points: a point taken (share)",
	    "monitor: place: copied, whole",
	    "monitor: points: a point mounted in its session",
	    "panel 11: a page of the point",
	    "monitor: points: a point unmounted",
	    "monitor: points: a point of the share mounted in its session",
	    "monitor: points: a point of the share unmounted",
	    "monitor: place (share): copied", NULL },
	    (const char *[]){
	    "the copy child died", "a scrub is due",
	    "its base read back whole first", "F11 refused",
	    "panel 11: the point's directory", NULL });
	(void)snprintf(why, sizeof(why), "%s", boot_why(10));
	if (why[0] == '\0')
		(void)snprintf(why, sizeof(why), "%s", boot_why(11));
	tally_check(why[0] == '\0', "f11 off: F11 turned points off, a boot "
	    "kept it from the record and took none, F11's d took every "
	    "point%s%s", why[0] != '\0' ? ": " : "", why);
	(void)snprintf(why, sizeof(why), "%s", boot_why(12));
	tally_check(why[0] == '\0', "f11 on: F11 turned points on, the next "
	    "boot took a point and copied it whole, the anchor gone with the "
	    "points%s%s", why[0] != '\0' ? ": " : "", why);
	{
		const char	*ow = why[0] == '\0' ? opened_why() : why;
		char		*st = NULL;

		/* The share's copy of the hour: rescue, the password alone. */
		if (ow == NULL && place_read_at(place, "backups", WORLD,
		    SESSION, pwf, hours[12], 1, &st) != 0)
			ow = "the share's copy of the hour does not open with "
			    "the place's password (see place-read-*.out)";
		free(st);
		/* And put back in place of the share: boot 14 mounts it. */
		if (ow == NULL && place_share_restore(hours[12]) != 0)
			ow = "the share's copy not restored (see "
			    "place-restore-share.out)";
		tally_check(ow == NULL, "f11 mount: F11's b mounted the "
		    "hour's point at /points/<hour> in the session and paged "
		    "it, it read as the home before the press, u unmounted it; "
		    "the share's point mounted by m and unmounted, its copy in "
		    "ab's place opened by rescue with the place's password and "
		    "restored%s%s",
		    ow != NULL ? ": " : "",
		    ow != NULL ? ow : "");
	}
	/* f11 place: rescue's F11 makes a blank disk its place. */
	if (place_blank(place2) != 0)
		say(&boots[13], "the blank place's file system");
	else {
		bplace = place2;
		boot(13, RESCUE, pass4, "session rescue: launched", 0,
		    (const char *[]){ "--wait", "10", "--key", "meta_l f11",
		    "--key", "p", "--wait", "2", "--key",
		    "ret", "--wait", "2", "--type-env", "SWM_TEST_PASS",
		    "--until", "monitor: place: F11: the place is made",
		    "--until", "monitor: place: copied", "--key", "esc",
		    "--powerdown", NULL }, (const char *[]){
		    "panel 11: asking for a place",
		    "monitor: place: F11: the place is made",
		    "monitor: place: copied, whole", NULL }, (const char *[]){
		    "F11 refused", "the copy child died", "panel 11: asking\r",
		    NULL });
		bplace = place;
	}
	(void)snprintf(why, sizeof(why), "%s", boot_why(13));
	if (why[0] == '\0') {
		char	*c = NULL;

		if ((k = place_read_at(place2, "", RESCUE, RESCUE, pwf4,
		    hours[13], 0, &c)) != 0)
			(void)snprintf(why, sizeof(why), "%s", k > 0 ?
			    "no copy of the hour at the made place" :
			    "the made place does not read back");
		free(c);
	}
	tally_check(why[0] == '\0', "f11 place: rescue's F11 made a blank "
	    "disk its place, the hour's point copied whole and read back off "
	    "it, the password alone%s%s", why[0] != '\0' ? ": " : "", why);
	/* f7: a box that takes no device after its boot, as installed. */
	if (conf_edit("allow_hotplug\t\t= 1\n", NULL, "hotplug-off") != 0)
		say(&boots[14], "allow_hotplug not dropped from the config "
		    "(see %s/hotplug-off.out)", outdir);
	else
		boot(14, WORLD, pass1, "session ab: launched", 1,
		    (const char *[]){ "--until", "session vm3: launched",
		    "--wait", "10", "--plug", "--wait", "20", "--key",
		    "meta_l f7", "--wait", "3", "--key", "r", "--wait", "3",
		    "--key", "a", "--wait", "2", "--key", "y",
		    "--until", "monitor: place: copied",
		    "--key", "esc", "--powerdown", NULL },
		    (const char *[]){ "monitor: points: a point taken",
		    "qemu_console: the place plugged", "panel 7: scanning",
		    ": accept: yes", "monitor: place: copied",
		    "monitor: share on", NULL },
		    (const char *[]){ "runtime hotplug allowed",
		    "the copy child died", "a scrub is due", "copied, whole",
		    "its base read back whole first",
		    "monitor refused", NULL });
	(void)snprintf(why, sizeof(why), "%s", boot_why(14));
	if (why[0] == '\0')
		f7_why(why, sizeof(why));
	tally_check(why[0] == '\0', "f7: allow_hotplug off, the place "
	    "plugged past the boot's window waited for F7, its scan and "
	    "accept let it in, the hour copied and read back%s%s",
	    why[0] != '\0' ? ": " : "", why);

	/*
	 * quiesce: a boot a minute before its hour, the place out.  The
	 * hour passes with vm1's guest up: its point then is taken
	 * quiesced, its PID 1 freezing its root for the clone and
	 * thawing it after.
	 */
	boot(QZ_BOOT, WORLD, pass1, "session ab: launched", 1,
	    (const char *[]){ "--until", "session vm3: launched", "--until",
	    "a point taken (vm1), clean: the guest quiesced", "--powerdown",
	    NULL }, (const char *[]){
	    "monitor: points: vm1: its guest quiesces before each point",
	    "monitor: points: a point taken (vm1), clean: the guest quiesced",
	    NULL }, (const char *[]){ "(vm1), crash-consistent",
	    "launch failed", NULL });
	(void)snprintf(why, sizeof(why), "%s", boot_why(QZ_BOOT));
	tally_check(why[0] == '\0', "quiesce: an hour passed with vm1's guest "
	    "up: its point taken frozen, clean, the guest thawed after%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/*
	 * root: a boot with the place in, the copies of ab's home and
	 * the share first, then ab's root's, beside ab's in its
	 * directory root; place list --root lists it.
	 */
	boot(ROOT_BOOT, WORLD, pass1, "session ab: launched", 0,
	    /*
	     * The root's job after the home's and the share's, each its
	     * wait: the root's first copy is whole, a release's size,
	     * minutes over the emulated USB.
	     */
	    (const char *[]){ "--until", "session vm3: launched", "--until",
	    "monitor: place (root): the copy is being written", "--within",
	    "600", "--until", "monitor: place (ab, root): copied",
	    "--powerdown", NULL },
	    (const char *[]){ "monitor: place (ab, root): copied", NULL },
	    (const char *[]){ "launch failed", NULL });
	(void)snprintf(why, sizeof(why), "%s", boot_why(ROOT_BOOT));
	if (why[0] == '\0' && root_listed(hours[ROOT_BOOT]) != 0)
		(void)snprintf(why, sizeof(why), "place list --root lists no "
		    "copy of %s (see root-list.out)", hours[ROOT_BOOT]);
	tally_check(why[0] == '\0', "root: ab's root copied to the place "
	    "beside its home, after it, and listed there by rescue%s%s",
	    why[0] != '\0' ? ": " : "", why);

	/*
	 * esp: a copy of the disk, its ESP's head zeroed (a dead FAT, the
	 * store whole), made again from its twin in rescue's way (swmtool
	 * esp restore, no password), and booted.
	 */
	esp_why(why, sizeof(why));
	tally_check(why[0] == '\0', "esp: a dead ESP made again from its twin, "
	    "no password asked, and the world boots off it; swmdata named "
	    "as the ESP refused%s%s", why[0] != '\0' ? ": " : "", why);

devvm_leg:
	/*
	 * devvm: dev_vm on in the first world's config, a boot with an xHCI
	 * with nothing on it (qemu_console --usb-hcd, 00:1d.0, its record
	 * the install's): at the boot window's close it is held, gated,
	 * readied and given whole to dev.vm, whose agent reads its root hub
	 * as authorizing none; the NVMe disk's and the place's controllers
	 * stay the dom0's.  On its bus, a USB mouse plugged into it
	 * (--usb-plug; a mouse, as qemu gives the console's keys to the
	 * keyboard plugged last) comes to the compositor as a device not
	 * authorized: allow_hotplug is off, and nothing binds before F7.
	 * F7's scan and accept (r, a, y) stamp it in the monitor, and dev.vm
	 * authorizes it; its motion (--usb-move) comes into the compositor
	 * as a program's.  At the power off, dev.vm stopped and its
	 * controller back to the hold.  The line out again after.
	 */
	if (conf_edit(NULL, DEVVM_LINE, "devvm-on") != 0)
		say(&boots[DEVVM_BOOT], "dev_vm not added to the config (see "
		    "%s/devvm-on.out)", outdir);
	else {
		boot(DEVVM_BOOT, WORLD, pass1, "session ab: launched", 0,
		    (const char *[]){ "--usb-hcd", "--until", "dev.vm: started",
		    "--until", "dev: on the bus", "--usb-plug", "--until",
		    DEVVM_MOUSE, "--key", "meta_l f7", "--wait", "3", "--key",
		    "r", "--wait", "3", "--key", "a", "--wait", "2", "--key",
		    "y", "--until", DEVVM_AUTH, "--key", "esc", "--wait", "3",
		    "--usb-move", "--until", DEVVM_INPUT, "--powerdown", NULL },
		    (const char *[]){
		    "dev.vm: 0000:00:1d.0 held, its IOMMU group whole",
		    "dev.vm: 0000:00:1d.0 given whole", "dev.vm: started",
		    "dev: 2 root hub(s), 0 device(s), authorization off",
		    "dev: on the bus", DEVVM_MOUSE, "panel 7: scanning",
		    DEVVM_ACCEPT, DEVVM_AUTH, DEVVM_INPUT,
		    "0627:0001 class 00, authorized",
		    "a USB device on it at boot: the dom0's",
		    "dev.vm: stopped", "dev.vm: 0000:00:1d.0 back: the hold next",
		    NULL }, (const char *[]){ "dev.vm: the launch failed",
		    "dev.vm: no controller given", "launch failed",
		    "sent what is not dev.vm's", "could not be handed its bus",
		    "monitor refused", "not the device to authorize", NULL });
		devnet_boot();
		if (conf_edit(DEVVM_LINE, NULL, "devvm-off") != 0)
			say(&boots[DEVVM_BOOT], "dev_vm not dropped from the "
			    "config (see %s/devvm-off.out)", outdir);
	}
	(void)snprintf(why, sizeof(why), "%s", boot_why(DEVVM_BOOT));
	if (why[0] == '\0')
		devvm_why(why, sizeof(why));
	tally_check(why[0] == '\0', "devvm: an empty xHCI held at the boot "
	    "window's close, given whole to dev.vm, its root hub authorizing "
	    "none; a mouse plugged into it said on its bus, not authorized "
	    "until F7 accepted it, then its motion a program's%s%s",
	    why[0] != '\0' ? ": " : "", why);
	tally_check(boot_why(DEVNET_BOOT)[0] == '\0', "devnet: a USB network "
	    "adapter in dev.vm let in by F7 as one, its frames to its port; "
	    "F9's consent under the password; the gate open; F5's v puts its "
	    "link first and last, the lease follows; the PCI NIC's cable out, "
	    "and the net VM's lease on dev.vm's link; the adapter pulled, "
	    "the gate shut, the cable in, the lease on the NIC%s%s",
	    boot_why(DEVNET_BOOT)[0] != '\0' ? ": " : "",
	    boot_why(DEVNET_BOOT));

	if (only_local || only_devvm)
		goto done;
hot_leg:
	hot_legs();
	if (only_hot)
		goto done;

	/* nfs: the place over the network, through the net VM. */
nfs_leg:
	why[0] = '\0';
	if (nfsimg[0] == '\0')
		(void)snprintf(why, sizeof(why), "no copy of the disk for it");
	else if ((img = nfsimg, k = nfs_rig()) != 0)
		(void)snprintf(why, sizeof(why), "the rig: %s", k > 0 ?
		    "no NFS server image (make -C regress netplace-vm)" :
		    "not up (see nfs-rig.out)");
	else if (place_tool_net(&nfs_leg_of, "init", NULL, NULL,
	    "place: made at nfs:") != 0)
		(void)snprintf(why, sizeof(why), "the NFS place not made the "
		    "world's");
	else {
		/* 15: a press, so 16 has a point; its own copy whatever. */
		boot(15, WORLD, pass1, "session ab: launched", 0,
		    (const char *[]){ "--tap", NETPLACE_TAP1, "--until",
		    "session vm3: launched", "--key", "meta_l shift f6",
		    "--until", F6_SPAWNED, "--powerdown", NULL }, NULL,
		    (const char *[]){ "no network for ttvm",
		    "not there", NULL });
		for (k = 16; k < 19; k++)
			boot(k, WORLD, pass1, "session ab: launched", 0,
			    (const char *[]){ "--tap", NETPLACE_TAP1, "--until",
			    "session vm3: launched", "--key", "meta_l shift f6",
			    "--until", F6_SPAWNED, "--until",
			    "monitor: place: copied",
			    "--powerdown", NULL }, (const char *[]){
			    "monitor: points: a point taken",
			    "monitor: place: copied", NULL }, k == 16 ?
			    (const char *[]){ "no network for ttvm",
			    "not there", "the copy child died", NULL } :
			    (const char *[]){ "no network for ttvm",
			    "not there", "the copy child died", "copied, whole",
			    "its base read back whole first", NULL });
		for (k = 15; k < 19 && why[0] == '\0'; k++)
			(void)snprintf(why, sizeof(why), "%s", boot_why(k));
		/* What the rig saw: its NAT's counts, the taps' packets. */
		if (why[0] != '\0') {
			char	dg[PATH_MAX + 32];

			(void)snprintf(dg, sizeof(dg), "%s/nfs-nat.out", outdir);
			(void)cmd((const char *[]){ "iptables", "-t", "nat", "-L",
			    "-v", "-n", NULL }, NULL, dg, CMD_S);
			(void)snprintf(dg, sizeof(dg), "%s/nfs-links.out",
			    outdir);
			(void)cmd((const char *[]){ "ip", "-s", "link", NULL },
			    NULL, dg, CMD_S);
		}
		npts = 0;
		if (why[0] == '\0' && read_back() != 0)
			(void)snprintf(why, sizeof(why), "the disk read back "
			    "(see read.out)");
		for (k = 16; k < 19 && why[0] == '\0'; k++) {
			const char	*t = point_text(hours[k]);
			char		*c = NULL;
			int		 r;

			if (t == NULL)
				(void)snprintf(why, sizeof(why), "no point of "
				    "%s", hours[k]);
			else if ((r = place_read_net(&nfs_leg_of, hours[k], &c)) != 0)
				(void)snprintf(why, sizeof(why), "the NFS copy "
				    "of %s: %s", hours[k], r > 0 ? "none" :
				    "the open failed");
			else if (!point_after_copy(t, c, k, 1))
				(void)snprintf(why, sizeof(why), "the NFS copy "
				    "of %s is not its point before the press",
				    hours[k]);
			free(c);
		}
	}
	tally_check(why[0] == '\0', "nfs: the place over NFS through the net "
	    "VM: three boots each copied, the last two deltas, each read back "
	    "by rescue, its point's travel.log%s%s", why[0] != '\0' ? ": " :
	    "", why);
	/* nonet: no uplink, so no path for ttvm. */
	if (dhcp_pid > 0)
		/*
		 * No NIC raises the uplink's band beside the screen VM's:
		 * boot's Esc continues one, a second Esc the other, or the
		 * band keeps the press.
		 */
		boot(19, WORLD, pass1, "session ab: launched", 0,
		    (const char *[]){ "--no-nic", "--until",
		    "session vm3: launched", "--key", "esc",
		    "--key", "meta_l shift f6", "--until", F6_SPAWNED,
		    "--until", "no network for ttvm", "--powerdown",
		    NULL },
		    (const char *[]){ "monitor: points: a point taken",
		    "monitor: place: no network for ttvm", NULL },
		    (const char *[]){ "not there", "session " TTVM_NAME ":",
		    "monitor: place: copied", NULL });
	else
		say(&boots[19], "not reached: the rig not up");
	(void)snprintf(why, sizeof(why), "%s", boot_why(19));
	tally_check(why[0] == '\0', "nonet: an NFS place and no uplink: no "
	    "network for ttvm, never absent, no VM%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/* smb: the place over SMB through the net VM, the same rig. */
	if (smbimg[0] == '\0')
		(void)snprintf(why, sizeof(why), "no copy of the disk for it");
	else if (dhcp_pid <= 0)
		(void)snprintf(why, sizeof(why), "not reached: the rig not up");
	else if ((img = smbimg, place_tool_net(&smb_leg_of, "init", NULL, NULL,
	    "place: made at smb:")) != 0)
		(void)snprintf(why, sizeof(why), "the SMB place not made the "
		    "world's");
	else
		smb_why(why, sizeof(why));
	tally_check(why[0] == '\0', "smb: the place over SMB through the net "
	    "VM: a whole copy, none more that day, a whole copy the next, "
	    "each read back by rescue, its point's travel.log%s%s",
	    why[0] != '\0' ? ": " : "", why);
	/*
	 * dr's disks: copies of the second install before newbox boots it,
	 * never booted.
	 */
	dr_copies();
	/* newbox: the dead box's home back, on a box of its own keys. */
	if (dhcp_pid <= 0)
		(void)snprintf(why, sizeof(why), "not reached: the rig not up");
	else
		newbox_why(why, sizeof(why));
	prior = why[0] == '\0';
	tally_check(why[0] == '\0', "newbox: the place's copy taken as the "
	    "home of a second install, refused while its other session's home "
	    "has no copy, made anew with --remake-homes, a restore stopped "
	    "between its points and its key redone whole: it opens under the "
	    "place's key, the box's own point gone, its first point is the "
	    "copy, the other session launches, copies go on, another place "
	    "refused%s%s", why[0] != '\0' ? ": " : "", why);
	/* sameback: a box's own home back, off its own place. */
	if (dhcp_pid <= 0)
		(void)snprintf(why, sizeof(why), "not reached: the rig not up");
	else
		sameback_why(why, sizeof(why));
	prior = prior && why[0] == '\0';
	tally_check(why[0] == '\0', "sameback: the world's own place's copy "
	    "taken back: its anchor gone, its points stay, its first point is "
	    "the copy, copies go on%s%s", why[0] != '\0' ? ": " : "", why);
	/* dr: the dead box's world back whole on a new install. */
	if (dhcp_pid <= 0)
		(void)snprintf(why, sizeof(why), "not reached: the rig not up");
	else if (!prior)
		(void)snprintf(why, sizeof(why), "not reached: newbox or "
		    "sameback failed, whose disk and copy it takes");
	else
		dr_why(why, sizeof(why));
	tally_check(why[0] == '\0', "dr: the dead box's world on a new "
	    "install, never booted: its phrase written down; made the world's "
	    "by the phrase, its copies listed by it; by the password, the "
	    "phrase's words shown and taken; each image with a copy restored, "
	    "each with none named; booted: its home the copy, the sessions "
	    "with empty images refused, copies go on; "
	    "a booted install refused%s%s", why[0] != '\0' ? ": " : "", why);
	nfs_rig_down();
done:
	(void)unlink(pwf);
	(void)unlink(pwf4);
	(void)unlink(pwnew);
	(void)snprintf(vlog, sizeof(vlog), "%s/vm.log", w);
	(void)snprintf(why, sizeof(why), "%s/vm.log", outdir);
	if (rename(vlog, why) == 0)
		give(why);
	if (tally_done() == 0) {
		(void)cmd((const char *[]){ "rm", "-rf", "--one-file-system",
		    w, NULL }, NULL, NULL, CMD_S);
		return (0);
	}
	printf("  (the scratch kept: %s)\n", w);
	return (1);
}
