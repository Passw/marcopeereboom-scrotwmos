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
 * Drive a qemu/OVMF guest's serial console: watch what the guest prints
 * and type a reply when a prompt appears, then succeed when a final
 * marker shows up.  One small C expect-alike for the whole tree (C, not
 * python: the regress tree is C + POSIX sh, no interpreter dep).
 *
 * Two callers today:
 *   - the encrypted-boot test types a username then a password at
 *     byol's stub (--img the disk, one rule per prompt), and a --nogo
 *     on dracut's "Enter passphrase for", which must never come;
 *   - the swmstub test types a username then a password at the stub's
 *     console prompts (--esp the ESP, one rule per prompt).
 *
 * A "rule" is --expect PAT followed by a reply (--send LITERAL or
 * --send-env VAR for a secret, kept off argv).  Each rule fires on every
 * fresh occurrence of its pattern, up to --max-answers total, and the
 * reply is written with a trailing carriage return -- the EFI console
 * takes CR (not NL) as Enter, and the kernel tty maps CR->NL.  Success is
 * --done MARKER appearing
 * (exit 0).  An optional --nogo MARKER (repeatable) is a negative test's
 * expected failure line: seeing one exits 3 at once, so a negative leg
 * need not wait out the timeout -- positive and negative tests stay fast
 * enough to run every time.  A timeout with neither marker exits 1.
 * Each --want PAT must show in the log by the end of the run (the marker,
 * its steps, or a power-off; one not shown when the steps are done is
 * waited for, WANT_SECS for them all): one missing turns a reached marker
 * into exit 4.
 *
 * --layout L (or SWM_LAYOUT L): every reply and every key typed is what a
 * user of layout L types for it, as US names the keys (keys_layout.h):
 * the boot stub and the guest's keyboard read it back in L.
 *
 * A settle delay separates a matched prompt from the reply: a reader
 * (dracut, the EFI console) may print the prompt and only then switch
 * the tty to raw/no-echo, and typing into that window races the switch.
 *
 * usage: qemu_console --ovmf F --vars F (--img F | --esp DIR)
 *                     [--expect PAT (--send V | --send-env VAR)]...
 *                     [--layout L, before the replies and keys]
 *                     --done MARKER [--nogo MARKER]... [--want PAT]...
 *                     [--timeout N] [--settle N] [--mem N] [--no-kvm]
 *                     [--max-answers N] [--viommu] [--rtc BASE]
 *                     [--usb-disk | --nvme-disk] [--ro] [--target IMG]
 *                     [--nvme-extra IMG]
 *                     [--fw-cfg SPEC]... [--smp N] [--off]
 *                     [--place IMG [--place-out]]
 *                     [--net] [--dead-net] [--http-dir DIR]
 *                     [--lan] [--tap IFNAME] [--no-nic]
 *                     [--nic MODEL] [--s3] [--vga-std] [--gpu2]
 *                     [--hostdev ADDR] [--aw-bits N] [--tpm SOCK]
 *                     [--key CHORD | --keyshot F | --type-env VAR |
 *                      --type-file F | --move | --memdump F | --wait N |
 *                      --until LINE | --until-next LINE |
 *                      --sleep-wake N | --powerdown |
 *                      --powershot F | --plug | --unplug | --cut |
 *                      --cable-out | --cable-in | --usb-plug | --usb-move |
 *                      --usb-net | --usb-net-out]...
 *
 * --rtc BASE: the guest's clock starts at BASE (qemu's -rtc base=, UTC,
 * "2026-10-24T20:00:00"): the CMOS clock set there, and no kvmclock, whose
 * wall clock is the host's and would win; the kernel then reads the CMOS
 * clock at boot.  So boots of one disk can each start hours after the
 * last (the time travel leg).
 *
 * --usb-disk: the --img disk is a USB stick (usb-storage on its own xHCI
 * controller), not virtio, as the appliance's stick is on metal: the
 * kernel finds it only after USB enumeration and usb-storage's settle
 * delay, where a virtio disk is there at once.
 *
 * --ro: the --img disk read-only (and with --usb-disk a removable stick):
 * the install media, which boots the install and is never written.
 * --target IMG: a blank NVMe disk beside it, serial swmtarget, not booted:
 * the disk an install lays down.  --fw-cfg SPEC: qemu's -fw_cfg SPEC
 * (name=opt/...,file=F), at most two: the test install's plan and
 * passwords.  --smp N: N CPUs.  --off: past the marker the guest powers
 * itself off; qemu must end on its own, exit 0, within OFF_SECS, or exit 4.
 *
 * --place IMG: a USB disk beside the boot disk, removable, on an xHCI
 * controller of its own: a backup place,
 * there from the boot, so the box authorizes it in its boot window.
 * --place-out: its controller there, the disk not in until a --plug.
 * --place-slow, a step: the place's disk's writes throttled from there on
 * to 4 KB/s (qemu's own throttling, set over QMP), so a copy to it, an
 * hour's changed extents, tens of KiB, runs longer than a pull takes,
 * which the guest sees some six seconds after it is asked, or a cut
 * to land inside it.  A step, not the drive's from its start: the place's
 * mount replays a log a boot before left dirty (a job cut at its
 * power-down), at full speed.
 *
 * --plug, --unplug: the place's disk put in (QMP device_add) or pulled
 * (device_del) as a hand does on metal, the kernel told by a hot-plug.
 * --cut: the power cut (QMP quit): qemu gone at once, nothing flushed
 * or told, as a cord pulled.
 * --usb-plug: a USB mouse put on --usb-hcd's xHCI (QMP device_add), a
 * step.  A mouse, not a keyboard: qemu gives send-key to the keyboard
 * added last, so --key after a plugged keyboard would reach it, not the
 * console's.  --usb-move: a motion (QMP input-send-event, no device),
 * which reaches that mouse once its guest's driver reads it (qemu
 * activates a USB pointer at its first poll).  --usb-net: a USB network
 * adapter (qemu's usb-net, CDC) put there, on a user network of its own
 * with its own DHCP, apart from --net's; --usb-net-out: that adapter
 * pulled (QMP device_del).
 *
 * --cable-out, --cable-in: the --net NIC's link down or up (QMP set_link
 * on its netdev), as a cable pulled from it or put back.
 *
 * --nvme-disk: the --img disk is an NVMe disk, as the installer lays the
 * appliance down on metal (disk = /dev/nvme0n1), not virtio.
 *
 * --nvme-extra IMG: a second NVMe disk beside --target's, serial swmextra:
 * one swmtool may join to swmdata.  The kernel probes NVMe disks at once,
 * so their names swap from boot to boot; udev's by-id links, by serial,
 * do not.
 *
 * --net: a virtio NIC on qemu's user network, whose DHCP server hands out
 * 10.0.2.15/24, router 10.0.2.2, name server 10.0.2.3.  A TCP connection to
 * 10.0.2.100:80 gets one HTTP answer, "swm-net-ok": a session proves it
 * reached the network without the host's.
 *
 * --lan: --net addressed as a typical home LAN: 192.168.1.0/24, router
 * 192.168.1.1, name server 192.168.1.3, the lease from 192.168.1.145, the
 * domain localdomain; the HTTP answer at 192.168.1.100:80.
 *
 * --dead-net: the NIC on a hub port with nothing else on it: a link,
 * and no DHCP server, router or anything else behind it.
 *
 * --http-dir DIR: --net, and 10.0.2.100:80 answers a GET with the file
 * in DIR named as the path's last part, or 404 (qemu_console --serve
 * DIR, run for each connection): a mirror of the test's own.
 *
 * --no-nic: no NIC at all (qemu's -nic none), whatever --net, --nic or
 * --tap say, not even qemu's default one on its user network, which a box
 * takes as an uplink.
 *
 * --tap IFNAME: the NIC on the tap IFNAME instead, which the caller made
 * in its own network namespace (regress/netplace.c's bridge): the test's
 * own network, its own DHCP, no qemu user network.
 *
 * --nic MODEL: the --net NIC is MODEL, a NIC metal has (e1000e, igb, e1000,
 * rtl8139), not virtio: its own driver, offloads and link timing.
 *
 * --viommu: an Intel vIOMMU (VT-d) with interrupt remapping, so the dom0's
 * own IOMMU policy can be seen at work.  The virtio disks and GPU then
 * negotiate VIRTIO_F_ACCESS_PLATFORM (iommu_platform=on): the guest maps
 * their DMA through the IOMMU as it does a real device's.  Interrupt
 * remapping needs the IOAPIC in qemu, so KVM runs kernel-irqchip=split.
 *
 * --vga-std: qemu's std VGA is the only display, no virtio-gpu: the dom0
 * has no driver for it, so it draws on the framebuffer OVMF left, through
 * simpledrm, as on a machine whose GPU it does not drive.
 *
 * --gpu2: a second GPU, a bochs-display behind a pcie-root-port of its own
 * (hot-plug off): the dom0 holds it at boot, as it holds every GPU but
 * the display's, and F9 shows it with its row.  The console's GPU is then
 * virtio-vga, not virtio-gpu: OVMF puts its framebuffer in a BAR, and the
 * dom0 takes the framebuffer's device as the display GPU (gpu_display),
 * so on virtio-gpu, whose framebuffer is in RAM, it would take the
 * bochs-display's and hold the console's GPU instead.
 *
 * --hostdev ADDR: the host's PCI function ADDR, on vfio-pci already (the
 * caller binds it and gives it back), behind a root port of its own at slot
 * 0x12, its hot-plug off, its ROM BAR off: a real card the dom0 holds and
 * gates as metal's.  With --viommu, the vIOMMU caches its entries
 * (caching-mode=on), which qemu requires of a host device behind it, and
 * --aw-bits N makes its address width N, no wider than the host IOMMU's,
 * or qemu refuses the device (39 on a Rocket Lake desktop).
 *
 * --tpm SOCK: a TPM 2.0 on the CRB interface, qemu's emulator device fed
 * by the swtpm listening on the unix socket SOCK (swtpm socket --tpm2
 * --ctrl type=unixio,path=SOCK): byol's TPM boot, end to end.
 *
 * --s3: the q35 chipset offers ACPI S3 (ICH9-LPC.disable_s3=0), so the
 * guest's "mem" sleep is a real suspend to RAM and qemu's status turns
 * "suspended".
 *
 * After the marker, the --key/--keyshot/--type-env/--type-file/--move/
 * --memdump/--wait/--until/--sleep-wake steps run in argv order (a chord, a
 * screendump, an env var or a file's first line typed then Enter, the
 * mouse moved a little (relative, the PS/2 mouse's events), a dump of all
 * guest RAM, a wait, a wait of at most 120 s (or --within N's, before
 * it) for a line on the serial --
 * --until-next for one that comes after the step begins, not one the log
 * holds -- or a sleep and a wake), then --shot.  The serial keeps draining into the
 * log meanwhile, so a caller can grep the dumped log for what the session
 * printed in reply (e.g. a lock verdict).
 * A qemu that exits meanwhile (a powerdown, or a reset: qemu runs
 * -no-reboot) is said on stderr, as one that exits before the marker is: a
 * caller can prove the guest stayed up.
 *
 * --sleep-wake N: the panel's power keys put the session to sleep (Mod+F10,
 * then s, Sleep), qemu's status must turn "suspended" in
 * SLEEP_POLL_SECS, N s later QMP system_wakeup wakes the guest, and the
 * status must turn "running" in SLEEP_POLL_SECS.  It needs --s3.  A status
 * that does not turn ends the steps: exit 5.
 *
 * --powershot F: --powerdown, and the end as it draws: a screendump every
 * END_LOOK_MS from the press, F.1, F.2, ..., until qemu is gone or for
 * END_SECS.  When the end draws is the dom0's: a dom0 busy at the press
 * takes the button late, and the serial says its end late, behind what it
 * printed before; the caller finds the frame it wants among them.
 *
 * --memdump F: QMP dump-guest-memory (paging off) to F, an ELF core of every
 * byte of guest RAM, for a test to scan for secrets.  qemu stops the guest
 * for the dump, writes F mode 0600, and resumes it.  F holds whatever the
 * guest held: the caller deletes it after the scan.
 */

#define _GNU_SOURCE
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libcompat/rw.h"
#include "lib/libkeys/keys_layout.h"

/* --layout's: what is sent and typed, as its user types it; NULL, US. */
static const struct keys_layout	*layout;

/* The US key a user of layout types for c; c as it is when not printable. */
static int
as_layout(int c)
{
	int	u;

	if (layout == NULL || c < 0x20 || c > 0x7e)
		return (c);
	for (u = 0x20; u <= 0x7e; u++)
		if (keys_layout_char(layout, u) == c)
			return (u);
	return (-1);
}

/*
 * A rule's reply to fd, each byte as layout's user types it, then Enter;
 * one no key types, nothing.  The bytes may be a secret: wiped.  0, or -1.
 */
static int
send_reply(int fd, const char *reply)
{
	char	buf[512];
	size_t	n, i;
	int	c, rc;

	if ((n = strlen(reply)) >= sizeof(buf) - 1)
		return (-1);
	for (i = 0; i < n; i++) {
		if ((c = as_layout((unsigned char)reply[i])) < 0) {
			explicit_bzero(buf, sizeof(buf));
			warnx("a reply's byte no key of the layout types");
			return (-1);
		}
		buf[i] = (char)c;
	}
	buf[n++] = '\r';
	rc = write_exact(fd, buf, n, NULL);
	explicit_bzero(buf, sizeof(buf));
	return (rc);
}

#define READ_CHUNK	4096
#define END_LOOK_MS	250	/* --powershot: a frame of the end this often */
#define END_SECS	10	/* --powershot: frames for at most this long */
#define WANT_SECS	30	/* the --want lines not yet shown, past the steps */
#define OFF_SECS	120	/* --off: the guest's own power-off, past them */
/* 27 fixed (kvm+qmp) + 6 usb + 4 usb disk (or 2 nvme disk) + 12 viommu +
 * 6 net + 2 s3 + 4 gpu2 + 4 hostdev + 6 tpm + 2*8 --disk + 6 place +
 * 2 smp + 4 target + 4 nvme extra + 2*2 fw_cfg + NULL */
#define QARGV_MAX	108
#define MAX_RULES	8
#define MAX_WANTS	8
#define MAX_NOGOS	4
#define MAX_STEPS	128
#define MAX_FWCFG	2

/* A post-marker step: --key CHORD, --keyshot PATH, --type-env VAR,
 * --type-file PATH, --move, --memdump PATH, --wait SECONDS, --sleep-wake
 * SECONDS, or --powerdown. */
enum step_kind { STEP_KEY, STEP_SHOT, STEP_TYPE, STEP_TYPE_FILE, STEP_MOVE,
    STEP_DUMP, STEP_POWER, STEP_WAIT, STEP_UNTIL, STEP_SLEEP, STEP_PLUG,
    STEP_UNPLUG, STEP_CUT, STEP_LINK, STEP_SLOW, STEP_USB, STEP_USB_MOVE,
    STEP_USB_NET, STEP_USB_NET_OUT };
struct step {
	enum step_kind	 kind;
	const char	*arg;
	int		 secs;		/* STEP_WAIT, STEP_UNTIL, STEP_SLEEP */
	int		 next;		/* STEP_UNTIL: a line past the step's
					 * start, not one the log holds */
};

struct rule {
	const char	*pat;	/* prompt substring to wait for */
	const char	*val;	/* literal reply, or NULL if from env */
	const char	*env;	/* env var holding the reply, or NULL */
	size_t		 from;	/* log bytes scanned so far, this rule */
};

/* Parse a strictly-positive integer argument, or die. */
static int
parse_pos(const char *s, const char *name)
{
	char	*end;
	long	 v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v <= 0 || v > 100000)
		errx(2, "%s: bad value '%s'", name, s);
	return ((int)v);
}

static char	*logbuf;
static size_t	 loglen, logcap;

static void
log_append(const char *buf, size_t n)
{
	if (loglen + n + 1 > logcap) {
		size_t	 ncap = logcap ? logcap * 2 : 65536;
		char	*np;

		while (ncap < loglen + n + 1)
			ncap *= 2;
		if ((np = realloc(logbuf, ncap)) == NULL)
			err(1, "realloc");
		logbuf = np;
		logcap = ncap;
	}
	memcpy(logbuf + loglen, buf, n);
	loglen += n;
	logbuf[loglen] = '\0';
}

static const char *
arg_after(int argc, char **argv, int *i, const char *name)
{
	if (*i + 1 >= argc)
		errx(2, "%s needs a value", name);
	return (argv[++(*i)]);
}

/* Add a qemu argv entry, or die if the vector is full. */
static void
qadd(char **qargv, int *qn, char *s)
{
	if (*qn >= QARGV_MAX - 1)
		errx(2, "qemu argv overflow");
	qargv[(*qn)++] = s;
}

/*
 * Grab the guest framebuffer over QMP into a PPM at `file`.  Connects the
 * unix monitor at `sock`, negotiates, and issues screendump.  Best-effort:
 * returns 0 on success, -1 otherwise (the caller only warns).
 */
static int
qmp_screendump(const char *sock, const char *file)
{
	struct sockaddr_un	sa;
	char			cmd[PATH_MAX + 64], buf[512];
	int			fd, i;

	if (strlen(sock) >= sizeof(sa.sun_path))
		return (-1);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	(void)snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock);
	fd = -1;
	for (i = 0; i < 50; i++) {			/* wait for the socket */
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0)
			return (-1);
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
			break;
		/* a failed connect leaves a connection-mode fd unusable;
		 * close and retry on a fresh socket, not the same one */
		(void)close(fd);
		fd = -1;
		{ struct timespec ts = { 0, 100000000 }; (void)nanosleep(&ts, NULL); }
	}
	if (fd < 0)
		return (-1);
	(void)read(fd, buf, sizeof(buf));		/* the QMP greeting */
	{
		static const char cap[] = "{\"execute\":\"qmp_capabilities\"}\n";
		(void)write(fd, cap, sizeof(cap) - 1);
	}
	(void)read(fd, buf, sizeof(buf));
	if (snprintf(cmd, sizeof(cmd),
	    "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"%s\"}}\n",
	    file) >= (int)sizeof(cmd)) { (void)close(fd); return (-1); }
	if (write(fd, cmd, strlen(cmd)) < 0) { (void)close(fd); return (-1); }
	(void)read(fd, buf, sizeof(buf));		/* let the write flush */
	(void)close(fd);
	return (0);
}

/*
 * Send one QMP command (a complete JSON line), wait up to QMP_REPLY_SECS
 * for its reply, and log it.  Events (a dump stops and resumes the guest:
 * STOP, RESUME, DUMP_COMPLETED) may come first, so read until a whole
 * "return" line or an "error".  Used to send keys, to hot-add a USB
 * keyboard (the post-boot BadUSB insertion the appliance must reject), to
 * press the ACPI power button, to dump guest RAM, and to ask and wake a
 * sleeping guest.  The reply (events first) goes in reply when it is not
 * NULL.  Returns 0 on a "return", -1 otherwise.
 */
#define QMP_REPLY_SECS	600	/* a dump of GiBs of RAM takes a while */
static int
qmp_command(const char *sock, const char *cmd, const char *what, char *reply,
    size_t replysz)
{
	struct sockaddr_un	sa;
	char			buf[4096], *ret;
	size_t			have = 0;
	time_t			end;
	int			fd, i, rv = -1;

	if (reply != NULL && replysz > 0)
		reply[0] = '\0';
	if (strlen(sock) >= sizeof(sa.sun_path))
		return (-1);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	(void)snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock);
	fd = -1;
	for (i = 0; i < 50; i++) {
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0)
			return (-1);
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
			break;
		(void)close(fd);
		fd = -1;
		{ struct timespec ts = { 0, 100000000 }; (void)nanosleep(&ts, NULL); }
	}
	if (fd < 0)
		return (-1);
	(void)read(fd, buf, sizeof(buf));		/* greeting */
	{
		static const char cap[] = "{\"execute\":\"qmp_capabilities\"}\n";
		(void)write(fd, cap, sizeof(cap) - 1);
	}
	(void)read(fd, buf, sizeof(buf));
	if (write(fd, cmd, strlen(cmd)) < 0) { (void)close(fd); return (-1); }
	end = time(NULL) + QMP_REPLY_SECS;
	while (time(NULL) < end) {
		fd_set		rfds;
		struct timeval	tv = { 1, 0 };
		ssize_t		rn;

		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0)
			continue;
		if (have == sizeof(buf) - 1)
			have = 0;		/* only the reply matters */
		if ((rn = read(fd, buf + have, sizeof(buf) - 1 - have)) <= 0)
			break;
		have += (size_t)rn;
		buf[have] = '\0';
		if ((ret = strstr(buf, "\"return\"")) != NULL &&
		    strchr(ret, '\n') != NULL) {
			rv = 0;
			break;
		}
		if (strstr(buf, "\"error\"") != NULL)
			break;
	}
	buf[have] = '\0';
	fprintf(stderr, "qemu_console: %s resp: %s%s", what, buf,
	    rv == 0 ? "" : " (no return)\n");
	if (reply != NULL && replysz > 0)
		(void)snprintf(reply, replysz, "%s", buf);
	(void)close(fd);
	return (rv);
}

/*
 * Send one key chord (space-separated qcodes, e.g. "meta_l shift ret") over
 * QMP send-key -- to drive a keybind into the running session (spawn an app in
 * the container).  0 when qemu took it; -1 on its "error" (a qcode it does
 * not know is one), which the caller says.
 */
static int
qmp_sendkey(const char *sock, const char *chord)
{
	char		 cmd[1024], tok[256];
	const char	*p;
	int		 first = 1, adv;
	size_t		 off;

	off = (size_t)snprintf(cmd, sizeof(cmd),
	    "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[");
	p = chord;
	while (*p != '\0' && off < sizeof(cmd)) {
		adv = 0;
		if (sscanf(p, "%255s%n", tok, &adv) != 1 || adv == 0)
			break;
		p += adv;
		off += (size_t)snprintf(cmd + off, sizeof(cmd) - off,
		    "%s{\"type\":\"qcode\",\"data\":\"%s\"}",
		    first ? "" : ",", tok);
		first = 0;
	}
	if (off < sizeof(cmd))
		off += (size_t)snprintf(cmd + off, sizeof(cmd) - off, "]}}\n");
	if (off >= sizeof(cmd))
		return (-1);
	return (qmp_command(sock, cmd, "send-key", NULL, 0));
}

/*
 * Ask qemu its run state (query-status) and compare it with want, e.g.
 * "suspended" or "running".  1 on a match, else 0.  Read the value of
 * "status": every reply also has a "running" key.
 */
static int
qmp_status_is(const char *sock, const char *want)
{
	char	 reply[4096], *p;
	size_t	 n = strlen(want);

	if (qmp_command(sock, "{\"execute\":\"query-status\"}\n",
	    "query-status", reply, sizeof(reply)) != 0 ||
	    (p = strstr(reply, "\"status\"")) == NULL)
		return (0);
	p += strlen("\"status\"");
	while (*p == ' ' || *p == ':')
		p++;
	return (*p == '"' && strncmp(p + 1, want, n) == 0 && p[1 + n] == '"');
}

/* The qemu child's process group, so a signal to us tears the whole VM down
 * (the outer `timeout` sends SIGTERM to us, not to qemu -- without this qemu is
 * orphaned and runs on).  Set after fork; the child setpgid's itself. */
static volatile sig_atomic_t	g_qemu_pgid = -1;

static void
teardown_and_exit(int sig)
{
	if (g_qemu_pgid > 0)
		(void)kill(-g_qemu_pgid, SIGKILL);
	_exit(128 + sig);
}

/*
 * Read the guest's serial into the log for secs seconds, or until the log
 * holds until past its byte from (until NULL: the whole time).  The post-marker phase (steps,
 * hotplug, the settle before --shot) waits this way instead of sleeping,
 * so what the guest prints meanwhile lands in the dumped log.  1 when
 * qemu closed the serial (it exited), else 0.
 */
static int
drain_serial(int fd, int secs, const char *until, size_t from)
{
	struct timespec	now, end;

	if (clock_gettime(CLOCK_MONOTONIC, &end) != 0)
		return (0);
	end.tv_sec += secs;
	for (;;) {
		fd_set		rfds;
		struct timeval	tv = { 1, 0 };
		char		hb[READ_CHUNK];
		ssize_t		n;

		if (until != NULL && logbuf != NULL &&
		    strstr(logbuf + from, until) != NULL)
			break;
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
		    now.tv_sec > end.tv_sec || (now.tv_sec == end.tv_sec &&
		    now.tv_nsec >= end.tv_nsec))
			break;
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0 &&
		    FD_ISSET(fd, &rfds)) {
			n = read(fd, hb, sizeof(hb));
			if (n <= 0)
				return (1);
			log_append(hb, (size_t)n);
		}
	}
	return (0);
}

/* The monotonic clock in ms. */
static int64_t
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * The serial read into the log for ms milliseconds.  1 when qemu closed
 * it (it exited), else 0.
 */
static int
drain_ms(int fd, int ms)
{
	char		hb[READ_CHUNK];
	int64_t		end = mono_ms() + ms, now;
	fd_set		rfds;
	struct timeval	tv;
	ssize_t		n;

	while ((now = mono_ms()) < end) {
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		tv.tv_sec = 0;
		tv.tv_usec = (suseconds_t)(end - now) * 1000;
		if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0 &&
		    FD_ISSET(fd, &rfds)) {
			if ((n = read(fd, hb, sizeof(hb))) <= 0)
				return (1);
			log_append(hb, (size_t)n);
		}
	}
	return (0);
}

/* FNV-1a of the file f, 0 when it does not read. */
static uint64_t
file_hash(const char *f)
{
	uint64_t	h = 14695981039346656037ULL;
	char		buf[READ_CHUNK];
	ssize_t		n, i;
	int		fd;

	if ((fd = open(f, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		for (i = 0; i < n; i++)
			h = (h ^ (uint8_t)buf[i]) * 1099511628211ULL;
	(void)close(fd);
	return (n == 0 ? h : 0);
}

#define SETTLE_MS	3000	/* a step's reaction waited for at most */
#define STILL_MS	700	/* no serial byte and the same screen: still */
#define LOOK_MS		150	/* a look at the screen this often */

/*
 * A step's reaction: the serial read into the log until the guest is
 * still -- no serial byte, and the same screen (a screendump beside the
 * QMP socket every LOOK_MS), for STILL_MS -- or for SETTLE_MS, the fixed
 * wait every step had.  A screen back to the frame before its last is a
 * cursor's blink (gvim's), not a change: still between the two.  A reaction that says and draws nothing for
 * STILL_MS before it shows is the caller's to wait for, by --until.  How
 * long it took goes to stderr.  1 when qemu closed the serial (it
 * exited), else 0.
 */
static int
settle_step(const char *qmpsock, int fd)
{
	char		look[PATH_MAX], hb[READ_CHUNK];
	int64_t		t0 = mono_ms(), now, still = t0, next = t0;
	uint64_t	h = 0, was = 0, nh;
	fd_set		rfds;
	struct timeval	tv;
	ssize_t		n;
	int		closed = 0;

	if (snprintf(look, sizeof(look), "%s.look.ppm", qmpsock) >=
	    (int)sizeof(look))
		return (drain_serial(fd, SETTLE_MS / 1000, NULL, 0));
	while ((now = mono_ms()) - t0 < SETTLE_MS && now - still < STILL_MS) {
		if (now >= next) {
			nh = qmp_screendump(qmpsock, look) == 0 ?
			    file_hash(look) : 0;
			if (nh == 0 || (nh != h && nh != was))
				still = now;
			if (nh != h) {
				was = h;
				h = nh;
			}
			next = now + LOOK_MS;
		}
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		tv.tv_sec = 0;
		tv.tv_usec = (suseconds_t)(next > now ? next - now : 0) * 1000;
		if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0 &&
		    FD_ISSET(fd, &rfds)) {
			if ((n = read(fd, hb, sizeof(hb))) <= 0) {
				closed = 1;
				break;
			}
			log_append(hb, (size_t)n);
			still = mono_ms();
		}
	}
	(void)unlink(look);
	fprintf(stderr, "qemu_console: %s in %lld ms\n", closed ? "qemu gone" :
	    now - still >= STILL_MS ? "still" : "not still",
	    (long long)(mono_ms() - t0));
	return (closed);
}

/*
 * The chord that types c, in k: [a-z0-9] are their own qcode, [A-Z]
 * shift and theirs, and a space, '.', '-', '/', ';', ':', '_' and '&'
 * theirs -- enough for a command line, a URL, and a network's name and
 * passphrase.  NULL for any other.
 */
#define TYPE_KEY_LEN	sizeof("shift a")
static const char *
type_qcode(char c, char k[TYPE_KEY_LEN])
{
	if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
		k[0] = c;
		k[1] = '\0';
		return (k);
	}
	if (c >= 'A' && c <= 'Z') {
		(void)snprintf(k, TYPE_KEY_LEN, "shift %c", c - 'A' + 'a');
		return (k);
	}
	switch (c) {
	case ' ':	return ("spc");
	case '.':	return ("dot");
	case '-':	return ("minus");
	case '/':	return ("slash");
	case ';':	return ("semicolon");
	case ':':	return ("shift semicolon");
	case '_':	return ("shift minus");
	case '&':	return ("shift 7");
	case '>':	return ("shift dot");
	}
	return (NULL);
}

/*
 * The first line of the file path, a secret (--type-file), into buf, its
 * newline dropped: 0, or -1.  The caller wipes buf.
 */
static int
type_file_read(const char *path, char *buf, size_t len)
{
	ssize_t	n;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) == -1)
		return (-1);
	n = read(fd, buf, len - 1);
	(void)close(fd);
	if (n <= 0)
		return (-1);
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return (0);
}

/* Whether every character of v has its qcode (type_qcode). */
static int
typeable(const char *v)
{
	char	k[TYPE_KEY_LEN];

	for (; *v != '\0'; v++)
		if (type_qcode(*v, k) == NULL) {
			explicit_bzero(k, sizeof(k));
			return (0);
		}
	explicit_bzero(k, sizeof(k));
	return (1);
}

/*
 * What --type-env VAR will type must be set and typeable (type_qcode).
 * Checked while parsing argv, before qemu is forked: an errx after the
 * fork would orphan it.
 */
static void
check_type_env(const char *var)
{
	const char	*v;

	if ((v = getenv(var)) == NULL)
		errx(2, "%s not set", var);
	if (!typeable(v))
		errx(2, "--type-env %s: [a-zA-Z0-9] and \" .-/;:_&>\" only",
		    var);
}

/* What --type-file PATH will type, as check_type_env checks a variable. */
static void
check_type_file(const char *path)
{
	char	buf[256];
	int	ok;

	ok = type_file_read(path, buf, sizeof(buf)) == 0 && typeable(buf);
	explicit_bzero(buf, sizeof(buf));
	if (!ok)
		errx(2, "--type-file %s: unread, or not [a-zA-Z0-9] and "
		    "\" .-/;:_&>\" only", path);
}

/*
 * Ask query-status once a second, with the serial drained between asks,
 * until qemu's status is want, for at most SLEEP_POLL_SECS.  0 on want, -1
 * at the deadline or when qemu closed the serial (it exited).
 */
#define SLEEP_POLL_SECS	20
static int
await_status(const char *sock, const char *want, int serial_fd)
{
	time_t	end = time(NULL) + SLEEP_POLL_SECS;

	while (time(NULL) < end) {
		if (qmp_status_is(sock, want))
			return (0);
		if (drain_serial(serial_fd, 1, NULL, 0)) {
			fprintf(stderr, "qemu_console: --sleep-wake: qemu "
			    "exited before status \"%s\"\n", want);
			return (-1);
		}
	}
	fprintf(stderr, "qemu_console: --sleep-wake: status not \"%s\" in "
	    "%d s\n", want, SLEEP_POLL_SECS);
	return (-1);
}

/*
 * --sleep-wake: Mod+F10, then s (the panel's power key, Sleep), each
 * settled as a step is; the status must turn "suspended"; N s of
 * drain; system_wakeup; the status must turn "running".  No key goes to a
 * sleeping guest.  0 on a sleep and a wake, else -1 (said on stderr).
 */
static int
sleep_wake(const char *sock, int secs, int serial_fd)
{
	static const char *const keys[] = { "meta_l f10", "s" };
	size_t	i;

	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		fprintf(stderr, "qemu_console: --sleep-wake: send-key %s\n",
		    keys[i]);
		if (qmp_sendkey(sock, keys[i]) != 0)
			fprintf(stderr, "qemu_console: send-key %s failed\n",
			    keys[i]);
		if (settle_step(sock, serial_fd)) {
			fprintf(stderr, "qemu_console: --sleep-wake: qemu "
			    "exited before the sleep\n");
			return (-1);
		}
	}
	if (await_status(sock, "suspended", serial_fd) != 0)
		return (-1);
	fprintf(stderr, "qemu_console: --sleep-wake: suspended, wake in %d s\n",
	    secs);
	if (drain_serial(serial_fd, secs, NULL, 0)) {
		fprintf(stderr, "qemu_console: --sleep-wake: qemu exited "
		    "while asleep\n");
		return (-1);
	}
	if (qmp_command(sock, "{\"execute\":\"system_wakeup\"}\n",
	    "system_wakeup", NULL, 0) != 0)
		fprintf(stderr, "qemu_console: system_wakeup failed\n");
	if (await_status(sock, "running", serial_fd) != 0)
		return (-1);
	fprintf(stderr, "qemu_console: --sleep-wake: running again\n");
	return (0);
}

/*
 * A USB device of driver (usb-kbd, usb-mouse, usb-net) put on --usb-hcd's
 * xHCI, xhci0, its id id, a NIC its netdev (NULL none) (QMP device_add):
 * 0, or -1.
 */
static int
usb_plug(const char *qmpsock, const char *driver, const char *id,
    const char *netdev)
{
	char	cmd[256], nd[64];

	nd[0] = '\0';
	if ((netdev != NULL && snprintf(nd, sizeof(nd), ",\"netdev\":\"%s\"",
	    netdev) >= (int)sizeof(nd)) ||
	    snprintf(cmd, sizeof(cmd), "{\"execute\":\"device_add\","
	    "\"arguments\":{\"driver\":\"%s\",\"id\":\"%s\"%s,"
	    "\"bus\":\"xhci0.0\"}}\n", driver, id, nd) >= (int)sizeof(cmd))
		return (-1);
	return (qmp_command(qmpsock, cmd, "device_add", NULL, 0));
}

/*
 * One post-marker step, then the session's reaction to it (settle_step).
 * --type-env types an env var's value (a secret kept off argv, like
 * --send-env), --type-file a file's first line (a secret kept off the
 * environment too, wiped once typed), then Enter, each char its qcode (type_qcode), and puts
 * "qemu_console: typed VAR" in the log.
 * 1 when qemu closed the serial meanwhile (drain_serial), else 0.  A
 * --sleep-wake without its sleep and wake sets *failed.
 */
static int
run_step(const char *qmpsock, const struct step *s, int serial_fd,
    int *failed)
{
	const char	*v, *c, *q;
	char		 k[TYPE_KEY_LEN], cmd[PATH_MAX + 128];
	char		 secret[256];
	size_t		 from;
	int64_t		 end;
	int		 i;

	switch (s->kind) {
	case STEP_KEY:
		if (qmp_sendkey(qmpsock, s->arg) != 0)
			fprintf(stderr, "qemu_console: send-key %s failed\n",
			    s->arg);
		break;
	case STEP_SHOT:
		if (qmp_screendump(qmpsock, s->arg) != 0)
			fprintf(stderr, "qemu_console: screendump to %s "
			    "failed\n", s->arg);
		break;
	case STEP_MOVE:
		if (qmp_command(qmpsock, "{\"execute\":\"input-send-event\","
		    "\"arguments\":{\"events\":[{\"type\":\"rel\",\"data\":"
		    "{\"axis\":\"x\",\"value\":20}},{\"type\":\"rel\","
		    "\"data\":{\"axis\":\"y\",\"value\":20}}]}}\n",
		    "input-send-event", NULL, 0) != 0)
			fprintf(stderr, "qemu_console: the mouse move "
			    "failed\n");
		break;
	case STEP_DUMP:
		if (snprintf(cmd, sizeof(cmd), "{\"execute\":"
		    "\"dump-guest-memory\",\"arguments\":{\"paging\":false,"
		    "\"protocol\":\"file:%s\"}}\n", s->arg) >=
		    (int)sizeof(cmd) ||
		    qmp_command(qmpsock, cmd, "dump-guest-memory", NULL,
		    0) != 0)
			fprintf(stderr, "qemu_console: memdump to %s "
			    "failed\n", s->arg);
		break;
	case STEP_POWER:
		/* The ACPI power button, as a finger on the key would press it. */
		(void)qmp_command(qmpsock,
		    "{\"execute\":\"system_powerdown\"}\n", "powerdown", NULL,
		    0);
		/*
		 * --powershot: the end's frames, until qemu is gone or
		 * END_SECS by the clock: a screendump on a loaded host takes
		 * as long as the wait between frames.
		 */
		end = mono_ms() + END_SECS * 1000;
		for (i = 1; s->arg != NULL && mono_ms() < end; i++) {
			if (snprintf(cmd, sizeof(cmd), "%s.%d", s->arg, i) >=
			    (int)sizeof(cmd) || qmp_screendump(qmpsock, cmd) != 0)
				break;
			if (drain_ms(serial_fd, END_LOOK_MS) != 0)
				return (1);
		}
		break;
	case STEP_TYPE:
	case STEP_TYPE_FILE:
		/* Set and typeable: checked at parse, before the fork. */
		if (s->kind == STEP_TYPE)
			v = getenv(s->arg);
		else
			v = type_file_read(s->arg, secret, sizeof(secret)) == 0 ?
			    secret : NULL;
		if (v == NULL)
			break;
		/* A failure is said without the key: it is part of a secret. */
		for (c = v; *c != '\0'; c++) {
			if (as_layout((unsigned char)*c) < 0 ||
			    (q = type_qcode((char)as_layout((unsigned char)*c),
			    k)) == NULL ||
			    qmp_sendkey(qmpsock, q) != 0)
				fprintf(stderr, "qemu_console: send-key of "
				    "%s failed\n", s->arg);
		}
		explicit_bzero(secret, sizeof(secret));
		explicit_bzero(k, sizeof(k));
		if (qmp_sendkey(qmpsock, "ret") != 0)
			fprintf(stderr, "qemu_console: send-key ret failed\n");
		/* In the log, so a caller can order what follows by it. */
		(void)snprintf(cmd, sizeof(cmd), "\nqemu_console: typed %s\n",
		    s->arg);
		log_append(cmd, strlen(cmd));
		break;
	case STEP_PLUG:
		if (qmp_command(qmpsock, "{\"execute\":\"device_add\","
		    "\"arguments\":{\"driver\":\"usb-storage\","
		    "\"id\":\"placedev\",\"bus\":\"xhciplace.0\","
		    "\"drive\":\"place\",\"removable\":true}}\n", "device_add",
		    NULL, 0) != 0)
			fprintf(stderr, "qemu_console: --plug failed\n");
		log_append("\nqemu_console: the place plugged\n",
		    sizeof("\nqemu_console: the place plugged\n") - 1);
		break;
	case STEP_USB_MOVE:
		if (qmp_command(qmpsock, "{\"execute\":\"input-send-event\","
		    "\"arguments\":{\"events\":["
		    "{\"type\":\"rel\",\"data\":{\"axis\":\"x\",\"value\":10}},"
		    "{\"type\":\"rel\",\"data\":{\"axis\":\"y\",\"value\":10}}"
		    "]}}\n", "input-send-event", NULL, 0) != 0)
			fprintf(stderr, "qemu_console: --usb-move failed\n");
		log_append("\nqemu_console: the USB mouse moved\n",
		    sizeof("\nqemu_console: the USB mouse moved\n") - 1);
		break;
	case STEP_USB:
		if (usb_plug(qmpsock, "usb-mouse", "hotmouse", NULL) != 0)
			fprintf(stderr, "qemu_console: --usb-plug failed\n");
		log_append("\nqemu_console: a USB mouse plugged\n",
		    sizeof("\nqemu_console: a USB mouse plugged\n") - 1);
		break;
	case STEP_USB_NET:
		if (usb_plug(qmpsock, "usb-net", "hotnet", "un0") != 0)
			fprintf(stderr, "qemu_console: --usb-net failed\n");
		log_append("\nqemu_console: a USB network adapter plugged\n",
		    sizeof("\nqemu_console: a USB network adapter plugged\n") -
		    1);
		break;
	case STEP_USB_NET_OUT:
		if (qmp_command(qmpsock, "{\"execute\":\"device_del\","
		    "\"arguments\":{\"id\":\"hotnet\"}}\n", "device_del",
		    NULL, 0) != 0)
			fprintf(stderr, "qemu_console: --usb-net-out failed\n");
		log_append("\nqemu_console: the USB network adapter pulled\n",
		    sizeof("\nqemu_console: the USB network adapter pulled\n") -
		    1);
		break;
	case STEP_SLOW:
		if (qmp_command(qmpsock, "{\"execute\":"
		    "\"block_set_io_throttle\",\"arguments\":{\"device\":"
		    "\"place\",\"bps\":0,\"bps_rd\":0,\"bps_wr\":4096,"
		    "\"iops\":0,\"iops_rd\":0,\"iops_wr\":0}}\n",
		    "block_set_io_throttle", NULL, 0) != 0)
			fprintf(stderr, "qemu_console: --place-slow failed\n");
		log_append("\nqemu_console: the place slowed\n",
		    sizeof("\nqemu_console: the place slowed\n") - 1);
		break;
	case STEP_UNPLUG:
		if (qmp_command(qmpsock, "{\"execute\":\"device_del\","
		    "\"arguments\":{\"id\":\"placedev\"}}\n", "device_del",
		    NULL, 0) != 0)
			fprintf(stderr, "qemu_console: --unplug failed\n");
		log_append("\nqemu_console: the place pulled\n",
		    sizeof("\nqemu_console: the place pulled\n") - 1);
		break;
	case STEP_LINK:
		(void)snprintf(cmd, sizeof(cmd), "{\"execute\":\"set_link\","
		    "\"arguments\":{\"name\":\"n0\",\"up\":%s}}\n", s->arg);
		if (qmp_command(qmpsock, cmd, "set_link", NULL, 0) != 0)
			fprintf(stderr, "qemu_console: set_link failed\n");
		(void)snprintf(cmd, sizeof(cmd), "\nqemu_console: the cable %s\n",
		    strcmp(s->arg, "true") == 0 ? "in" : "out");
		log_append(cmd, strlen(cmd));
		break;
	case STEP_CUT:
		log_append("\nqemu_console: the power cut\n",
		    sizeof("\nqemu_console: the power cut\n") - 1);
		(void)qmp_command(qmpsock, "{\"execute\":\"quit\"}\n", "quit",
		    NULL, 0);
		break;
	case STEP_SLEEP:
		if (sleep_wake(qmpsock, s->secs, serial_fd) != 0) {
			*failed = 1;
			return (0);
		}
		break;
	case STEP_WAIT:
	case STEP_UNTIL:
		break;
	}
	/*
	 * A powerdown drains until qemu exits (EOF), or at most 40 s, more
	 * than the dom0 gives its sessions to stop (19 s); a wait for as long
	 * as it says (a page loading, say).
	 */
	if (s->kind == STEP_POWER || s->kind == STEP_CUT)
		return (drain_serial(serial_fd, 40, NULL, 0));
	if (s->kind == STEP_WAIT)
		return (drain_serial(serial_fd, s->secs, NULL, 0));
	/*
	 * The place's disk slowed, put in or pulled: the next step at once,
	 * as a hand does; a pull after a slow lands inside the copy the slow
	 * stretched, not after it.
	 */
	if (s->kind == STEP_SLOW || s->kind == STEP_PLUG ||
	    s->kind == STEP_UNPLUG || s->kind == STEP_USB ||
	    s->kind == STEP_USB_MOVE || s->kind == STEP_USB_NET ||
	    s->kind == STEP_USB_NET_OUT)
		return (0);
	if (s->kind == STEP_UNTIL) {
		from = s->next ? loglen : 0;
		if (drain_serial(serial_fd, s->secs, s->arg, from))
			return (1);
		if (logbuf == NULL || strstr(logbuf + from, s->arg) == NULL)
			fprintf(stderr, "qemu_console: --until%s %s: not seen "
			    "in %d s\n", s->next ? "-next" : "", s->arg,
			    s->secs);
		return (0);
	}
	return (settle_step(qmpsock, serial_fd));
}

/*
 * --serve DIR: one HTTP request on stdin, its answer on stdout (qemu's
 * guestfwd runs this for each connection, on its socket): the file in
 * DIR named as the path's last part, or 404.
 */
static int
serve(const char *dir)
{
	char		 line[1024], path[PATH_MAX], data[65536];
	struct stat	 st;
	const char	*name;
	char		*sp, *end;
	ssize_t		 n;
	int		 fd = -1;

	if (fgets(line, sizeof(line), stdin) == NULL)
		return (1);
	if ((sp = strchr(line, ' ')) != NULL &&
	    (end = strchr(sp + 1, ' ')) != NULL) {
		*end = '\0';
		name = strrchr(sp + 1, '/');
		name = name != NULL ? name + 1 : sp + 1;
		if (*name != '\0' && *name != '.' &&
		    snprintf(path, sizeof(path), "%s/%s", dir, name) <
		    (int)sizeof(path))
			fd = open(path, O_RDONLY);
	}
	/* The headers, read to the blank line. */
	while (fgets(data, sizeof(data), stdin) != NULL &&
	    strcmp(data, "\r\n") != 0 && strcmp(data, "\n") != 0)
		;
	/* A regular file answers; anything else in DIR is not there. */
	if (fd == -1 || fstat(fd, &st) == -1 || !S_ISREG(st.st_mode)) {
		if (fd != -1)
			(void)close(fd);
		printf("HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n");
		return (0);
	}
	printf("HTTP/1.0 200 OK\r\nContent-Length: %lld\r\n\r\n",
	    (long long)st.st_size);
	(void)fflush(stdout);
	while ((n = read(fd, data, sizeof(data))) > 0)
		if (write_exact(STDOUT_FILENO, data, (size_t)n, NULL) != 0)
			break;
	(void)close(fd);
	return (n == 0 ? 0 : 1);
}

int
main(int argc, char **argv)
{
	const char	*ovmf = NULL, *vars = NULL, *img = NULL, *esp = NULL;
	const char	*done = NULL, *shot = NULL;
	const char	*wants[MAX_WANTS], *nogos[MAX_NOGOS];
	const char	*extradisks[8];
	struct step	 steps[MAX_STEPS];
	char		 qmpsock[PATH_MAX], qmparg[PATH_MAX + 32];
	struct rule	 rules[MAX_RULES];
	char		*qargv[QARGV_MAX];
	static char	 code[512], varsarg[512], disk[512], memarg[32];
	static char	 nicarg[192], rtcarg[64];
	const char	*nic = "virtio-net-pci", *rtc = NULL;
	static char	 diskbuf[8][600], placebuf[600], targetbuf[600];
	static char	 extrabuf[600];
	static char	 smparg[16];
	const char	*place = NULL, *target = NULL, *extra = NULL;
	const char	*fwcfgs[MAX_FWCFG];
	int		 nfwcfgs = 0, ro = 0, smp = 0, off = 0;
	int		 nrules = 0, nwants = 0, nnogos = 0, timeout = 180;
	int		 settle = 1, mem = 0;
	int		 no_kvm = 0, max_answers = 8, nextra = 0, nsteps = 0;
	int		 usb_kbd = 0, usb_hcd = 0, hotplug = 0, viommu = 0;
	int		 place_out = 0, within = 0;
	int		 usb_disk = 0, nvme_disk = 0, net = 0, lan = 0;
	const char	*tapif = NULL, *httpdir = NULL, *netdev;
	int		 nonic = 0, dead_net = 0;
	char		 taparg[96];
	static char	 self[PATH_MAX], httparg[2 * PATH_MAX + 64];
	ssize_t		 selflen;
	int		 vga_std = 0, gpu2 = 0;
	const char	*hostdev = NULL, *awbits = NULL, *tpm = NULL;
	static char	 hostarg[64], iommuarg[64], tpmarg[PATH_MAX + 64];
	int		 inpipe[2], outpipe[2];
	int		 i, d, qn, answers = 0, rc = 1, child_exited = 0;
	int		 closed = 0, s3 = 0, failed = 0;
	const char	*l0;
	time_t		 wend;
	pid_t		 pid;
	time_t		 deadline;
	int		 status;

	if (argc == 3 && strcmp(argv[1], "--serve") == 0)
		return (serve(argv[2]));
	/* SWM_LAYOUT: --layout's, for every run a harness makes. */
	if ((l0 = getenv("SWM_LAYOUT")) != NULL && *l0 != '\0' &&
	    (layout = keys_layout_find(l0, strlen(l0))) == NULL)
		errx(2, "SWM_LAYOUT %s: no such layout", l0);
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--ovmf") == 0)
			ovmf = arg_after(argc, argv, &i, "--ovmf");
		else if (strcmp(argv[i], "--vars") == 0)
			vars = arg_after(argc, argv, &i, "--vars");
		else if (strcmp(argv[i], "--img") == 0)
			img = arg_after(argc, argv, &i, "--img");
		else if (strcmp(argv[i], "--esp") == 0)
			esp = arg_after(argc, argv, &i, "--esp");
		else if (strcmp(argv[i], "--disk") == 0) {
			if (nextra >= 8)
				errx(2, "too many --disk (max 8)");
			extradisks[nextra++] = arg_after(argc, argv, &i, "--disk");
		}
		else if (strcmp(argv[i], "--powerdown") == 0 ||
		    strcmp(argv[i], "--powershot") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = STEP_POWER;
			steps[nsteps].arg = strcmp(argv[i], "--powershot") ==
			    0 ? arg_after(argc, argv, &i, "--powershot") : NULL;
			nsteps++;
		}
		else if (strcmp(argv[i], "--until") == 0 ||
		    strcmp(argv[i], "--until-next") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = STEP_UNTIL;
			steps[nsteps].next = argv[i][7] == '-';
			steps[nsteps].arg = arg_after(argc, argv, &i, argv[i]);
			steps[nsteps++].secs = within > 0 ? within : 120;
			within = 0;
		}
		else if (strcmp(argv[i], "--within") == 0)
			within = parse_pos(arg_after(argc, argv, &i,
			    "--within"), "--within");
		else if (strcmp(argv[i], "--wait") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = STEP_WAIT;
			steps[nsteps].arg = NULL;
			steps[nsteps++].secs = parse_pos(arg_after(argc, argv,
			    &i, "--wait"), "--wait");
		}
		else if (strcmp(argv[i], "--sleep-wake") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = STEP_SLEEP;
			steps[nsteps].arg = NULL;
			steps[nsteps++].secs = parse_pos(arg_after(argc, argv,
			    &i, "--sleep-wake"), "--sleep-wake");
		}
		else if (strcmp(argv[i], "--move") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = STEP_MOVE;
			steps[nsteps++].arg = NULL;
		}
		else if (strcmp(argv[i], "--s3") == 0)
			s3 = 1;
		else if (strcmp(argv[i], "--layout") == 0) {
			const char	*l = arg_after(argc, argv, &i, "--layout");

			/* First: the steps after it are checked in it. */
			if ((layout = keys_layout_find(l, strlen(l))) == NULL)
				errx(2, "--layout %s: no such layout", l);
		}
		else if (strcmp(argv[i], "--key") == 0 ||
		    strcmp(argv[i], "--keyshot") == 0 ||
		    strcmp(argv[i], "--type-env") == 0 ||
		    strcmp(argv[i], "--type-file") == 0 ||
		    strcmp(argv[i], "--memdump") == 0) {
			const char	*opt = argv[i];

			if (nsteps >= MAX_STEPS)
				errx(2, "too many --key/--keyshot/--type-env/"
				    "--memdump (max %d)", MAX_STEPS);
			if (strcmp(opt, "--key") == 0)
				steps[nsteps].kind = STEP_KEY;
			else if (strcmp(opt, "--keyshot") == 0)
				steps[nsteps].kind = STEP_SHOT;
			else if (strcmp(opt, "--memdump") == 0)
				steps[nsteps].kind = STEP_DUMP;
			else if (strcmp(opt, "--type-file") == 0)
				steps[nsteps].kind = STEP_TYPE_FILE;
			else
				steps[nsteps].kind = STEP_TYPE;
			steps[nsteps].arg = arg_after(argc, argv, &i, opt);
			/*
			 * Check what --type-env will type now, before qemu is
			 * forked: an errx after the fork would orphan it.
			 */
			if (steps[nsteps].kind == STEP_TYPE)
				check_type_env(steps[nsteps].arg);
			else if (steps[nsteps].kind == STEP_TYPE_FILE)
				check_type_file(steps[nsteps].arg);
			nsteps++;
		}
		else if (strcmp(argv[i], "--usb-kbd") == 0)
			usb_kbd = 1;
		else if (strcmp(argv[i], "--vga-std") == 0)
			vga_std = 1;
		else if (strcmp(argv[i], "--gpu2") == 0)
			gpu2 = 1;
		else if (strcmp(argv[i], "--hostdev") == 0)
			hostdev = arg_after(argc, argv, &i, "--hostdev");
		else if (strcmp(argv[i], "--tpm") == 0)
			tpm = arg_after(argc, argv, &i, "--tpm");
		else if (strcmp(argv[i], "--aw-bits") == 0)
			awbits = arg_after(argc, argv, &i, "--aw-bits");
		else if (strcmp(argv[i], "--usb-disk") == 0)
			usb_disk = 1;
		else if (strcmp(argv[i], "--nvme-disk") == 0)
			nvme_disk = 1;
		else if (strcmp(argv[i], "--nvme-extra") == 0)
			extra = arg_after(argc, argv, &i, "--nvme-extra");
		else if (strcmp(argv[i], "--ro") == 0)
			ro = 1;
		else if (strcmp(argv[i], "--target") == 0)
			target = arg_after(argc, argv, &i, "--target");
		else if (strcmp(argv[i], "--fw-cfg") == 0) {
			if (nfwcfgs >= MAX_FWCFG)
				errx(2, "too many --fw-cfg");
			fwcfgs[nfwcfgs++] = arg_after(argc, argv, &i,
			    "--fw-cfg");
		} else if (strcmp(argv[i], "--smp") == 0)
			smp = parse_pos(arg_after(argc, argv, &i, "--smp"),
			    "--smp");
		else if (strcmp(argv[i], "--off") == 0)
			off = 1;
		else if (strcmp(argv[i], "--place") == 0)
			place = arg_after(argc, argv, &i, "--place");
		else if (strcmp(argv[i], "--place-out") == 0)
			place_out = 1;
		else if (strcmp(argv[i], "--plug") == 0 ||
		    strcmp(argv[i], "--unplug") == 0 ||
		    strcmp(argv[i], "--cut") == 0 ||
		    strcmp(argv[i], "--usb-plug") == 0 ||
		    strcmp(argv[i], "--usb-move") == 0 ||
		    strcmp(argv[i], "--usb-net") == 0 ||
		    strcmp(argv[i], "--usb-net-out") == 0 ||
		    strcmp(argv[i], "--place-slow") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = strcmp(argv[i], "--plug") == 0 ?
			    STEP_PLUG : strcmp(argv[i], "--unplug") == 0 ?
			    STEP_UNPLUG : strcmp(argv[i], "--cut") == 0 ?
			    STEP_CUT : strcmp(argv[i], "--usb-plug") == 0 ?
			    STEP_USB : strcmp(argv[i], "--usb-move") == 0 ?
			    STEP_USB_MOVE : strcmp(argv[i], "--usb-net") == 0 ?
			    STEP_USB_NET : strcmp(argv[i], "--usb-net-out") ==
			    0 ? STEP_USB_NET_OUT : STEP_SLOW;
			steps[nsteps++].arg = NULL;
		}
		else if (strcmp(argv[i], "--cable-out") == 0 ||
		    strcmp(argv[i], "--cable-in") == 0) {
			if (nsteps >= MAX_STEPS)
				errx(2, "too many steps (max %d)", MAX_STEPS);
			steps[nsteps].kind = STEP_LINK;
			steps[nsteps++].arg = argv[i][8] == 'i' ? "true" :
			    "false";
		}
		else if (strcmp(argv[i], "--net") == 0)
			net = 1;
		else if (strcmp(argv[i], "--lan") == 0)
			net = lan = 1;
		else if (strcmp(argv[i], "--no-nic") == 0)
			nonic = 1;
		else if (strcmp(argv[i], "--dead-net") == 0)
			net = dead_net = 1;
		else if (strcmp(argv[i], "--http-dir") == 0) {
			httpdir = arg_after(argc, argv, &i, "--http-dir");
			net = 1;
		}
		else if (strcmp(argv[i], "--tap") == 0) {
			tapif = arg_after(argc, argv, &i, "--tap");
			net = 1;
		}
		else if (strcmp(argv[i], "--nic") == 0) {
			nic = arg_after(argc, argv, &i, "--nic");
			net = 1;
		}
		else if (strcmp(argv[i], "--usb-hcd") == 0)
			usb_hcd = 1;	/* xHCI at boot, no device (for hotplug) */
		else if (strcmp(argv[i], "--hotplug-after-marker") == 0)
			hotplug = 1;	/* device_add usb-kbd once the marker hits */
		else if (strcmp(argv[i], "--done") == 0)
			done = arg_after(argc, argv, &i, "--done");
		else if (strcmp(argv[i], "--nogo") == 0) {
			if (nnogos >= MAX_NOGOS)
				errx(2, "too many --nogo (max %d)", MAX_NOGOS);
			nogos[nnogos++] = arg_after(argc, argv, &i, "--nogo");
		}
		else if (strcmp(argv[i], "--want") == 0) {
			if (nwants >= MAX_WANTS)
				errx(2, "too many --want (max %d)", MAX_WANTS);
			wants[nwants++] = arg_after(argc, argv, &i, "--want");
		}
		else if (strcmp(argv[i], "--shot") == 0)
			shot = arg_after(argc, argv, &i, "--shot");
		else if (strcmp(argv[i], "--expect") == 0) {
			if (nrules >= MAX_RULES)
				errx(2, "too many rules (max %d)", MAX_RULES);
			rules[nrules].pat = arg_after(argc, argv, &i,
			    "--expect");
			rules[nrules].val = NULL;
			rules[nrules].env = NULL;
			rules[nrules].from = 0;
			/* the reply must immediately follow */
			if (i + 1 < argc &&
			    strcmp(argv[i + 1], "--send") == 0) {
				i++;
				rules[nrules].val = arg_after(argc, argv, &i,
				    "--send");
			} else if (i + 1 < argc &&
			    strcmp(argv[i + 1], "--send-env") == 0) {
				const char	*var;

				i++;
				var = arg_after(argc, argv, &i, "--send-env");
				rules[nrules].env = var;
				if (getenv(var) == NULL)
					errx(2, "%s not set", var);
			} else
				errx(2, "--expect must be followed by --send "
				    "or --send-env");
			nrules++;
		} else if (strcmp(argv[i], "--timeout") == 0)
			timeout = parse_pos(arg_after(argc, argv, &i,
			    "--timeout"), "--timeout");
		else if (strcmp(argv[i], "--settle") == 0)
			settle = parse_pos(arg_after(argc, argv, &i,
			    "--settle"), "--settle");
		else if (strcmp(argv[i], "--mem") == 0)
			mem = parse_pos(arg_after(argc, argv, &i, "--mem"),
			    "--mem");
		else if (strcmp(argv[i], "--max-answers") == 0)
			max_answers = parse_pos(arg_after(argc, argv, &i,
			    "--max-answers"), "--max-answers");
		else if (strcmp(argv[i], "--no-kvm") == 0)
			no_kvm = 1;
		else if (strcmp(argv[i], "--viommu") == 0)
			viommu = 1;
		else if (strcmp(argv[i], "--rtc") == 0)
			rtc = arg_after(argc, argv, &i, "--rtc");
		else
			errx(2, "unknown argument: %s", argv[i]);
	}
	if (ovmf == NULL || vars == NULL || done == NULL)
		errx(2, "usage: qemu_console --ovmf F --vars F (--img F | "
		    "--esp DIR) [--expect PAT (--send V | --send-env VAR)]... "
		    "--done MARKER [--nogo MARKER]... [--want PAT]... "
		    "[--timeout N] [--settle N] "
		    "[--mem N] [--no-kvm] [--max-answers N] [--viommu] "
		    "[--rtc BASE] "
		    "[--usb-disk | --nvme-disk] [--ro] [--target IMG] "
		    "[--nvme-extra IMG] "
		    "[--fw-cfg SPEC]... [--smp N] [--off] "
		    "[--place IMG [--place-out]] "
		    "[--net] [--lan] [--tap IFNAME] [--no-nic] "
		    "[--nic MODEL] "
		    "[--s3] [--vga-std] [--gpu2] [--hostdev ADDR] [--aw-bits N] "
		    "[--tpm SOCK] "
		    "[--key CHORD | --keyshot F | "
		    "--type-env VAR | --type-file F | --move | --memdump F | --wait N | --until LINE | --sleep-wake N | "
		    "--powerdown | --plug | --unplug | --cut]...");
	if (strcmp(nic, "virtio-net-pci") != 0 && strcmp(nic, "e1000e") != 0 &&
	    strcmp(nic, "igb") != 0 && strcmp(nic, "e1000") != 0 &&
	    strcmp(nic, "rtl8139") != 0)
		errx(2, "--nic: virtio-net-pci, e1000e, igb, e1000 or rtl8139");
	if ((img == NULL) == (esp == NULL))
		errx(2, "exactly one of --img or --esp is required");
	if (usb_disk && nvme_disk)
		errx(2, "--usb-disk and --nvme-disk are exclusive");
	if (target != NULL && nvme_disk)
		errx(2, "--target and --nvme-disk are exclusive: one swmtarget");
	if (ro && img == NULL)
		errx(2, "--ro needs --img");
	for (i = 0; i < nsteps; i++)
		if (steps[i].kind == STEP_SLEEP && !s3)
			errx(2, "--sleep-wake needs --s3");
		else if ((steps[i].kind == STEP_PLUG ||
		    steps[i].kind == STEP_UNPLUG ||
		    steps[i].kind == STEP_SLOW) && place == NULL)
			errx(2, "--plug, --unplug and --place-slow need "
			    "--place");
		else if ((steps[i].kind == STEP_USB ||
		    steps[i].kind == STEP_USB_MOVE ||
		    steps[i].kind == STEP_USB_NET ||
		    steps[i].kind == STEP_USB_NET_OUT) && !usb_hcd)
			errx(2, "--usb-plug, --usb-move, --usb-net and "
			    "--usb-net-out need --usb-hcd");
	if (awbits != NULL && !viommu)
		errx(2, "--aw-bits needs --viommu");
	if (place_out && place == NULL)
		errx(2, "--place-out needs --place");
	if (mem == 0)
		mem = (img != NULL) ? 2048 : 256;

	/* Build the qemu argv (split pflash; serial on our pipe pair). */
	qn = 0;
	qadd(qargv, &qn, (char *)"qemu-system-x86_64");
	qadd(qargv, &qn, (char *)"-M");
	qadd(qargv, &qn, viommu && !no_kvm ?
	    (char *)"q35,kernel-irqchip=split" : (char *)"q35");
	if (!no_kvm) {
		qadd(qargv, &qn, (char *)"-enable-kvm");
		qadd(qargv, &qn, (char *)"-cpu");
		qadd(qargv, &qn, rtc != NULL ? (char *)"host,-kvmclock" :
		    (char *)"host");
	}
	if (rtc != NULL) {
		if (snprintf(rtcarg, sizeof(rtcarg), "base=%s", rtc) >=
		    (int)sizeof(rtcarg))
			errx(2, "--rtc too long");
		qadd(qargv, &qn, (char *)"-rtc");
		qadd(qargv, &qn, rtcarg);
	}
	if (s3) {
		qadd(qargv, &qn, (char *)"-global");
		qadd(qargv, &qn, (char *)"ICH9-LPC.disable_s3=0");
	}
	if (viommu) {
		/* Ahead of every other PCI device, so each is behind it. */
		qadd(qargv, &qn, (char *)"-device");
		if (snprintf(iommuarg, sizeof(iommuarg),
		    "intel-iommu,intremap=on%s%s%s", hostdev != NULL ?
		    ",caching-mode=on" : "", awbits != NULL ? ",aw-bits=" :
		    "", awbits != NULL ? awbits : "") >= (int)sizeof(iommuarg))
			errx(2, "--aw-bits too long");
		qadd(qargv, &qn, iommuarg);
		/*
		 * An if=virtio disk is transitional, and a legacy virtio
		 * device cannot offer ACCESS_PLATFORM: qemu refuses it.
		 */
		qadd(qargv, &qn, (char *)"-global");
		qadd(qargv, &qn, (char *)"virtio-blk-pci.disable-legacy=on");
		qadd(qargv, &qn, (char *)"-global");
		qadd(qargv, &qn, (char *)"virtio-blk-pci.iommu_platform=on");
		qadd(qargv, &qn, (char *)"-global");
		qadd(qargv, &qn, (char *)"virtio-gpu-pci.iommu_platform=on");
		qadd(qargv, &qn, (char *)"-global");
		qadd(qargv, &qn, (char *)"virtio-net-pci.disable-legacy=on");
		qadd(qargv, &qn, (char *)"-global");
		qadd(qargv, &qn, (char *)"virtio-net-pci.iommu_platform=on");
	}
	if (nonic) {
		qadd(qargv, &qn, (char *)"-nic");
		qadd(qargv, &qn, (char *)"none");
	}
	if (net && !nonic) {
		/* guestfwd's cmd runs per connection, on the socket. */
		if (tapif != NULL) {
			if (snprintf(taparg, sizeof(taparg), "tap,id=n0,"
			    "ifname=%s,script=no,downscript=no", tapif) >=
			    (int)sizeof(taparg))
				errx(2, "tap too long");
			netdev = taparg;
		} else if (dead_net)
			netdev = "hubport,id=n0,hubid=0";
		else if (httpdir != NULL) {
			/* qemu splits the netdev at commas: none in the paths. */
			if ((selflen = readlink("/proc/self/exe", self,
			    sizeof(self) - 1)) == -1)
				err(2, "readlink /proc/self/exe");
			self[selflen] = '\0';
			if (strchr(self, ',') != NULL ||
			    strchr(httpdir, ',') != NULL)
				errx(2, "--http-dir: a comma in %s or %s", self,
				    httpdir);
			if (snprintf(httparg, sizeof(httparg), "user,id=n0,"
			    "guestfwd=tcp:10.0.2.100:80-cmd:%s --serve %s",
			    self, httpdir) >= (int)sizeof(httparg))
				errx(2, "--http-dir too long");
			netdev = httparg;
		} else if (lan)
			netdev = "user,id=n0,net=192.168.1.0/24,"
			    "host=192.168.1.1,dns=192.168.1.3,dhcpstart=192.168.1.145,"
			    "domainname=localdomain,guestfwd=tcp:192.168.1.100:80-"
			    "cmd:printf 'HTTP/1.0 200 OK\\r\\n\\r\\nswm-net-ok\\n'";
		else
			netdev = "user,id=n0,guestfwd=tcp:10.0.2.100:80-"
			    "cmd:printf 'HTTP/1.0 200 OK\\r\\n\\r\\nswm-net-ok\\n'";
		qadd(qargv, &qn, (char *)"-netdev");
		qadd(qargv, &qn, (char *)netdev);
		/*
		 * As a NIC metal has: no option ROM, behind a root port of its
		 * own, at slot 0x10 (bus 1, 0000:01:00.0), as the install
		 * proof's, so the install's record of
		 * its "no ROM image" holds at every boot, and a bus reset its
		 * own (qemu's e1000e has no FLR), on a port whose link reports
		 * active (x-speed=5), which the hold's reset waits on.  On a
		 * tap: a MAC of its own, not qemu's default, which the other
		 * VMs on the caller's bridge have too (the bridge would send
		 * their frames here).
		 */
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"pcie-root-port,id=rpn,chassis=8,"
		    "x-speed=5,slot=8,hotplug=off,addr=0x10");
		if (snprintf(nicarg, sizeof(nicarg),
		    "%s,netdev=n0,rombar=0,bus=rpn,addr=0x0%s", nic,
		    tapif == NULL ? "" : ",mac=52:54:00:5a:4e:01") >=
		    (int)sizeof(nicarg))
			errx(2, "nic too long");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, nicarg);
	}
	if (snprintf(memarg, sizeof(memarg), "%d", mem) >= (int)sizeof(memarg))
		errx(2, "mem too long");
	qadd(qargv, &qn, (char *)"-m");
	qadd(qargv, &qn, memarg);
	if (smp > 0) {
		(void)snprintf(smparg, sizeof(smparg), "%d", smp);
		qadd(qargv, &qn, (char *)"-smp");
		qadd(qargv, &qn, smparg);
	}
	for (d = 0; d < nfwcfgs; d++) {
		qadd(qargv, &qn, (char *)"-fw_cfg");
		qadd(qargv, &qn, (char *)fwcfgs[d]);
	}
	qadd(qargv, &qn, (char *)"-drive");
	if (snprintf(code, sizeof(code),
	    "if=pflash,unit=0,format=raw,readonly=on,file=%s", ovmf) >=
	    (int)sizeof(code))
		errx(2, "ovmf path too long");
	qadd(qargv, &qn, code);
	qadd(qargv, &qn, (char *)"-drive");
	if (snprintf(varsarg, sizeof(varsarg),
	    "if=pflash,unit=1,format=raw,file=%s", vars) >=
	    (int)sizeof(varsarg))
		errx(2, "vars path too long");
	qadd(qargv, &qn, varsarg);
	qadd(qargv, &qn, (char *)"-drive");
	if (img != NULL) {
		if (snprintf(disk, sizeof(disk),
		    usb_disk || nvme_disk ?
		    "file=%s,format=raw,if=none,id=stick%s" :
		    "file=%s,format=raw,if=virtio%s", img,
		    ro ? ",readonly=on" : "") >= (int)sizeof(disk))
			errx(2, "img path too long");
	} else {
		if (snprintf(disk, sizeof(disk),
		    "file=fat:rw:%s,format=raw,if=virtio", esp) >=
		    (int)sizeof(disk))
			errx(2, "esp path too long");
	}
	qadd(qargv, &qn, disk);
	if (usb_disk && img != NULL) {
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"qemu-xhci,id=xhcistick");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, ro ? (char *)"usb-storage,bus=xhcistick.0,"
		    "drive=stick,removable=on,bootindex=0" :
		    (char *)"usb-storage,bus=xhcistick.0,drive=stick,bootindex=0");
	}
	if (target != NULL) {
		if (snprintf(targetbuf, sizeof(targetbuf),
		    "file=%s,format=raw,if=none,id=target", target) >=
		    (int)sizeof(targetbuf))
			errx(2, "target path too long");
		qadd(qargv, &qn, (char *)"-drive");
		qadd(qargv, &qn, targetbuf);
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"nvme,drive=target,serial=swmtarget");
	}
	if (nvme_disk && img != NULL) {
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn,
		    (char *)"nvme,drive=stick,serial=swmtarget,bootindex=0");
	}
	if (extra != NULL) {
		if (snprintf(extrabuf, sizeof(extrabuf),
		    "file=%s,format=raw,if=none,id=extra", extra) >=
		    (int)sizeof(extrabuf))
			errx(2, "--nvme-extra path too long");
		qadd(qargv, &qn, (char *)"-drive");
		qadd(qargv, &qn, extrabuf);
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"nvme,drive=extra,serial=swmextra");
	}
	if (place != NULL) {
		if (snprintf(placebuf, sizeof(placebuf),
		    "file=%s,format=raw,if=none,id=place", place) >=
		    (int)sizeof(placebuf))
			errx(2, "place path too long");
		qadd(qargv, &qn, (char *)"-drive");
		qadd(qargv, &qn, placebuf);
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"qemu-xhci,id=xhciplace");
		if (!place_out) {
			qadd(qargv, &qn, (char *)"-device");
			qadd(qargv, &qn, (char *)"usb-storage,bus=xhciplace.0,"
			    "drive=place,removable=on,id=placedev");
		}
	}
	/* Extra data disks (--disk): appended after the boot disk, so they
	 * enumerate vdb, vdc, ... in the given order -- a world's container
	 * rootfs and its swmdata, which the dom0's fstab mounts by device. */
	for (d = 0; d < nextra; d++) {
		if (snprintf(diskbuf[d], sizeof(diskbuf[d]),
		    "file=%s,format=raw,if=virtio", extradisks[d]) >=
		    (int)sizeof(diskbuf[d]))
			errx(2, "disk path too long");
		qadd(qargv, &qn, (char *)"-drive");
		qadd(qargv, &qn, diskbuf[d]);
	}
	/* virtio-gpu the ONLY display: without -vga none qemu also has the
	 * default std-VGA, OVMF draws its console there, and a screendump grabs
	 * that (frozen at the stub) instead of the compositor on virtio-gpu.
	 * --vga-std: the std-VGA alone, the compositor on simpledrm there. */
	qadd(qargv, &qn, (char *)"-vga");
	if (vga_std)
		qadd(qargv, &qn, (char *)"std");
	else {
		qadd(qargv, &qn, (char *)"none");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, gpu2 ? (char *)"virtio-vga" :
		    (char *)"virtio-gpu");
	}
	/*
	 * --gpu2: a second GPU, held at boot (pci-stub takes every display
	 * device): a bochs-display behind a pcie-root-port of its own, its
	 * hot-plug off, after the console's GPU (virtio-vga, above), so the
	 * screendump stays that one's.
	 */
	if (gpu2) {
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"pcie-root-port,id=rpg,chassis=9,"
		    "slot=9,hotplug=off,addr=0x11");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"bochs-display,bus=rpg,addr=0x0");
	}
	/* --hostdev: the host's card, behind a root port of its own. */
	if (hostdev != NULL) {
		if (snprintf(hostarg, sizeof(hostarg), "vfio-pci,host=%s,"
		    "rombar=0,bus=rpw,addr=0x0", hostdev) >= (int)sizeof(hostarg))
			errx(2, "--hostdev too long");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"pcie-root-port,id=rpw,chassis=10,"
		    "x-speed=5,slot=10,hotplug=off,addr=0x12");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, hostarg);
	}
	/* --tpm: swtpm's socket, qemu's emulator, the CRB interface. */
	if (tpm != NULL) {
		if (snprintf(tpmarg, sizeof(tpmarg), "socket,id=chrtpm,path=%s",
		    tpm) >= (int)sizeof(tpmarg))
			errx(2, "--tpm too long");
		qadd(qargv, &qn, (char *)"-chardev");
		qadd(qargv, &qn, tpmarg);
		qadd(qargv, &qn, (char *)"-tpmdev");
		qadd(qargv, &qn, (char *)"emulator,id=tpm0,chardev=chrtpm");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"tpm-crb,tpmdev=tpm0");
	}
	qadd(qargv, &qn, (char *)"-display");
	qadd(qargv, &qn, (char *)"none");
	qadd(qargv, &qn, (char *)"-serial");
	qadd(qargv, &qn, (char *)"stdio");
	qadd(qargv, &qn, (char *)"-monitor");
	qadd(qargv, &qn, (char *)"none");
	if (usb_kbd) {
		/* A USB HID keyboard on an xHCI controller, instead of the
		 * q35 default PS/2 keyboard -- exercises the USB_HID ->
		 * libudev-zero -> libinput path that real hardware uses. */
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"qemu-xhci");
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"usb-kbd");
	}
	if (usb_hcd) {
		/* An xHCI controller present at boot but NO device: the security
		 * test hot-adds a usb-kbd onto it AFTER the compositor is up
		 * (--hotplug-after-marker), to prove a post-boot USB insertion is
		 * NOT accepted (the BadUSB vector must be closed).  At 00:1d.0
		 * every run, so the install's record of it (gpu_rom_bare) holds
		 * at a later boot: the one dev.vm takes (test_travel's devvm). */
		qadd(qargv, &qn, (char *)"-device");
		qadd(qargv, &qn, (char *)"qemu-xhci,id=xhci0,addr=0x1d");
		/* --usb-net's adapter, its own user network, its DHCP. */
		for (i = 0; i < nsteps && steps[i].kind != STEP_USB_NET; i++)
			;
		if (i < nsteps) {
			qadd(qargv, &qn, (char *)"-netdev");
			qadd(qargv, &qn, (char *)"user,id=un0");
		}
	}
	if (shot != NULL || nsteps > 0 || hotplug) {
		/* A QMP socket so we can, once the marker is reached, screendump
		 * the framebuffer (--shot), drive keys (--key), or hot-add a USB
		 * device (--hotplug-after-marker).  Named off the shot path when
		 * there is one, else a private temp path. */
		int	r = shot != NULL ?
		    snprintf(qmpsock, sizeof(qmpsock), "%s.qmp", shot) :
		    snprintf(qmpsock, sizeof(qmpsock),
		    "/tmp/qemu_console.%ld.qmp", (long)getpid());

		if (r >= (int)sizeof(qmpsock))
			errx(2, "qmp path too long");
		if (snprintf(qmparg, sizeof(qmparg),
		    "unix:%s,server,nowait", qmpsock) >= (int)sizeof(qmparg))
			errx(2, "qmp path too long");
		qadd(qargv, &qn, (char *)"-qmp");
		qadd(qargv, &qn, qmparg);
	}
	qadd(qargv, &qn, (char *)"-no-reboot");
	qargv[qn] = NULL;

	if (pipe(inpipe) != 0 || pipe(outpipe) != 0)
		err(1, "pipe");
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (pid == 0) {
		int	nul = open("/dev/null", O_WRONLY);

		if (dup2(inpipe[0], STDIN_FILENO) < 0 ||
		    dup2(outpipe[1], STDOUT_FILENO) < 0)
			_exit(127);
		if (nul >= 0) {
			(void)dup2(nul, STDERR_FILENO);
			(void)close(nul);	/* don't leak it into qemu */
		}
		(void)close(inpipe[0]); (void)close(inpipe[1]);
		(void)close(outpipe[0]); (void)close(outpipe[1]);
		(void)setpgid(0, 0);	/* own group: killable as a unit */
		execvp(qargv[0], qargv);
		_exit(127);
	}
	(void)close(inpipe[0]);
	(void)close(outpipe[1]);
	(void)signal(SIGPIPE, SIG_IGN);
	/* Tear qemu down if WE are signalled (the outer `timeout`/a HUP sends to
	 * us, not to qemu): kill its process group so it never orphans. */
	g_qemu_pgid = pid;
	(void)signal(SIGINT, teardown_and_exit);
	(void)signal(SIGTERM, teardown_and_exit);
	(void)signal(SIGHUP, teardown_and_exit);

	deadline = time(NULL) + timeout;
	for (;;) {
		fd_set		rfds;
		struct timeval	tv = { 1, 0 };
		char		buf[READ_CHUNK];
		ssize_t		n;
		int		sel, r;

		if (time(NULL) >= deadline)
			break;
		FD_ZERO(&rfds);
		FD_SET(outpipe[0], &rfds);
		sel = select(outpipe[0] + 1, &rfds, NULL, NULL, &tv);
		if (sel < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (sel > 0 && FD_ISSET(outpipe[0], &rfds)) {
			n = read(outpipe[0], buf, sizeof(buf));
			if (n <= 0)
				break;
			log_append(buf, (size_t)n);
			if (strstr(logbuf, done) != NULL) {
				rc = 0;
				break;
			}
			/*
			 * A negative test's expected failure marker: bail at
			 * once (rc 3) instead of waiting out the timeout, so
			 * positive and negative legs are both fast enough to run
			 * every time.  Checked after done so a real success is
			 * never masked.
			 */
			for (r = 0; r < nnogos; r++)
				if (strstr(logbuf, nogos[r]) != NULL)
					rc = 3;
			if (rc == 3)
				break;
			/*
			 * Fire each rule on every fresh occurrence of its
			 * pattern, in log order, up to the global cap.  A rule
			 * whose pattern recurs (a wrong-key re-prompt)
			 * answers each time; a per-prompt
			 * rule (the stub's username/password) answers once.
			 * Rules scan independently, so keep patterns
			 * non-overlapping: if one were a substring of another,
			 * both would fire on the superset text.
			 */
			for (r = 0; r < nrules && answers < max_answers; r++) {
				char		*hit;
				const char	*reply;

				/*
				 * Case-insensitive: a prompt's case is the
				 * firmware's or the guest's, not the rule's.
				 */
				while (answers < max_answers &&
				    rules[r].from <= loglen &&
				    (hit = strcasestr(logbuf + rules[r].from,
				    rules[r].pat)) != NULL) {
					rules[r].from = (size_t)(hit - logbuf) +
					    strlen(rules[r].pat);
					/* settle: raw-mode race */
					{
						struct timespec ts =
						    { settle, 0 };
						(void)nanosleep(&ts, NULL);
					}
					reply = rules[r].val != NULL ?
					    rules[r].val : getenv(rules[r].env);
					if (reply == NULL)
						reply = "";
					if (send_reply(inpipe[1], reply) != 0)
						break;
					answers++;
				}
			}
		}
		if (waitpid(pid, &status, WNOHANG) == pid) {
			/*
			 * qemu exited; the marker was caught above if present.
			 * This branch does not drain the pipe, so a guest that
			 * exits exactly at its marker (still unread) could miss
			 * it -- but both callers run past the marker (the boot
			 * guest) or never exit (the stub halts), so success is
			 * caught on the read path.  A caller whose guest exits
			 * at its marker must drain here.
			 */
			pid = -1;
			child_exited = 1;
			if (logbuf != NULL && strstr(logbuf, done) != NULL)
				rc = 0;
			break;
		}
	}

	/* Marker reached: optionally drive key chords into the session (--key,
	 * e.g. spawn an app in the container), then grab the framebuffer (--shot).
	 * Best-effort -- neither ever fails the run; a --sleep-wake can. */
	if (rc == 0 && pid > 0 && (shot != NULL || nsteps > 0 || hotplug)) {
		/* the session comes up */
		closed = drain_serial(outpipe[0], 3, NULL, 0);
		for (i = 0; i < nsteps && !failed; i++)
			closed |= run_step(qmpsock, &steps[i], outpipe[0],
			    &failed);
		if (failed)
			rc = 5;		/* --sleep-wake: no sleep, or no wake */
		if (hotplug) {
			/*
			 * Post-boot USB insertion: wait out the appliance's
			 * boot debounce (MONITOR_BOOT_MS, 11 s), then
			 * hot-add a usb-kbd and drain serial ~6s.  A locked-down
			 * appliance must NOT enumerate it (allow_hotplug=0); the
			 * log dumped at exit is the verdict.
			 */
			const char	*ws = getenv("SWM_HP_WAIT");
			int		 gw = ws != NULL ? atoi(ws) : 14;

			if (gw > 0)	/* boot grace */
				closed |= drain_serial(outpipe[0], gw, NULL, 0);
			(void)usb_plug(qmpsock, "usb-kbd", "hotkbd", NULL);
			closed |= drain_serial(outpipe[0], 6, NULL, 0);
		}
		if (shot != NULL) {
			/* settle, then shot */
			closed |= drain_serial(outpipe[0], settle, NULL, 0);
			if (qmp_screendump(qmpsock, shot) != 0)
				fprintf(stderr,
				    "qemu_console: screendump to %s failed\n", shot);
		}
	}

	/*
	 * Each --want not yet shown, waited for: WANT_SECS for them all, past
	 * the steps.  A line the run must show, not a time to show it by.
	 */
	wend = time(NULL) + WANT_SECS;
	for (i = 0; rc == 0 && pid > 0 && !closed && i < nwants; i++)
		if (strstr(logbuf, wants[i]) == NULL && time(NULL) < wend)
			closed |= drain_serial(outpipe[0],
			    (int)(wend - time(NULL)), wants[i], 0);

	/* --off: past the marker the guest powers itself off: qemu ends. */
	if (off && rc == 0 && pid > 0 && !closed)
		closed = drain_serial(outpipe[0], OFF_SECS, NULL, 0);

	/* qemu closed the serial after the marker: it exited.  Reap it. */
	if (closed && pid > 0) {
		(void)waitpid(pid, &status, 0);
		pid = -1;
		child_exited = 1;
	}
	if (pid > 0) {
		(void)kill(pid, SIGTERM);
		for (i = 0; i < 50; i++) {
			if (waitpid(pid, &status, WNOHANG) == pid) {
				pid = -1;
				break;
			}
			{
				struct timespec ts = { 0, 100000000 };
				(void)nanosleep(&ts, NULL);
			}
		}
		if (pid > 0) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &status, 0);
		}
	}

	/* --off: a qemu that did not end by itself, or not cleanly: exit 4. */
	if (off && rc == 0 && (!child_exited || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0)) {
		fprintf(stderr, "qemu_console: the guest did not power off "
		    "cleanly in %d s\n", OFF_SECS);
		rc = 4;
	}

	/* A reached marker, but a wanted line never shown: exit 4. */
	for (i = 0; rc == 0 && i < nwants; i++)
		if (strstr(logbuf, wants[i]) == NULL) {
			fprintf(stderr, "qemu_console: never saw wanted "
			    "\"%s\"\n", wants[i]);
			rc = 4;
		}

	if (logbuf != NULL && loglen > 0)
		(void)fwrite(logbuf, 1, loglen, stdout);
	(void)fflush(stdout);
	fprintf(stderr, "\nqemu_console: %s (answered %d prompt(s))\n",
	    rc == 0 || rc == 4 || rc == 5 ? "reached marker" :
	    "did NOT reach marker",
	    answers);
	if (child_exited) {
		if (WIFEXITED(status))
			fprintf(stderr, "qemu_console: qemu exited %d%s\n",
			    WEXITSTATUS(status),
			    WEXITSTATUS(status) == 127 ? " (exec failed)" : "");
		else if (WIFSIGNALED(status))
			fprintf(stderr, "qemu_console: killed by signal %d\n",
			    WTERMSIG(status));
	}
	free(logbuf);
	return (rc);
}
