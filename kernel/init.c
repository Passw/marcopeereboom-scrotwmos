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
 * guest-std init: the agent, PID 1 under our blob or the host's
 * kernel.
 *
 * Says hello on the serial console; inserts the modules the
 * initramfs brought, if any (modules_load); makes /dev/vda the root
 * when the VMM attached a disk, and bumps the boot count it holds
 * (root_switch); maps the pixel window named on the command line
 * (fb_open); then serves the bus
 * wire on the first vport it finds — HELLO/HELLO_ACK, PING/PONG,
 * OUTPUT_SIZE, SHUTDOWN, the same bus_msg wire the compositor
 * speaks, framed by hand because bus_conn's receive path wants a
 * socket.  The open(2) itself tells the host we are listening; no
 * tty, so no raw-mode dance.  SHUTDOWN, or the host hanging up, ends
 * the wire and the guest powers off, through ACPI, which ends the
 * VMM.  No port: power off after the rest.
 */

#include "kernel/count.h"
#include "kernel/fb_cmdline.h"
#include "kernel/modules.h"
#include "kernel/osrelease.h"

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#include <linux/module.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VPORT_TRIES	50	/* x 100ms */


static void
say(const char *s)
{
	(void)write(STDOUT_FILENO, s, strlen(s));
}

/*
 * The pixel window.  The VMM put a shared region in our physical
 * address space and told us where on the command line; the host maps
 * the same pages, so what we write here is what it composites.  We
 * never see the descriptor and do not need it — an address is the
 * whole of our side of the arrangement.
 */
static uint8_t	*fb;
static uint64_t	 fb_size;

/* One surface, so a constant rather than a counter nobody advances. */
#define FB_SURFACE_ID	1ULL


/*
 * Read the command line and hand it to the parser, which lives apart
 * so a test can feed it hostile strings without booting a guest.
 */
static int
fb_parse(uint64_t *base, uint64_t *size)
{
	char	buf[1024];
	ssize_t	n;
	int	fd;

	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0)
		return (-1);
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return (-1);
	buf[n] = '\0';

	return (fb_cmdline_parse(buf, base, size));
}

/*
 * Map it.  STRICT_DEVMEM lets /dev/mem reach reserved regions and
 * not RAM, which is exactly the distinction the VMM drew in e820 —
 * so this succeeds for the window and would fail for guest memory.
 */
static void
fb_open(void)
{
	uint64_t	base, size;
	void		*p;
	int		fd;

	if (fb_parse(&base, &size) != 0)
		return;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		say("guest-std no /dev/mem\n");
		return;
	}
	p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, (off_t)base);
	(void)close(fd);
	if (p == MAP_FAILED) {
		say("guest-std pixel window unmapped\n");
		return;
	}
	fb = p;
	fb_size = size;
	say("guest-std pixel window ready\n");
}


/*
 * The wire port: the first vport the guest has.  Its name encodes the
 * virtio device index and the port number, and both vary by machine —
 * 0p0 under swm-vmm, 1p1 under qemu-aarch64's virt, port 0 being
 * reserved for consoles there — so scan, never guess.
 */
static int
open_wire(void)
{
	char		 path[280];
	DIR		*d;
	struct dirent	*e;
	int		 fd, n;

	fd = -1;
	d = opendir("/dev");
	if (d == NULL)
		return (-1);
	while (fd < 0 && (e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, "vport", 5) != 0)
			continue;
		n = snprintf(path, sizeof(path), "/dev/%s", e->d_name);
		if (n < 0 || n >= (int)sizeof(path))
			continue;
		fd = open(path, O_RDWR);
	}
	(void)closedir(d);
	return (fd);
}

static int
readn(int fd, void *buf, size_t n)
{
	uint8_t		*p = buf;
	ssize_t		 nr;

	while (n > 0) {
		nr = read(fd, p, n);
		if (nr < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (nr == 0)
			return (-1);
		p += nr;
		n -= (size_t)nr;
	}
	return (0);
}

static int
writen(int fd, const void *buf, size_t n)
{
	const uint8_t	*p = buf;
	ssize_t		 nw;

	while (n > 0) {
		nw = write(fd, p, n);
		if (nw < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (nw == 0)	/* a target that takes nothing, for ever */
			return (-1);
		p += nw;
		n -= (size_t)nw;
	}
	return (0);
}

static int
send_msg(int fd, struct bus_msg *msg, uint64_t *seq)
{
	msg->hdr.seq = (*seq)++;
	if (writen(fd, &msg->hdr, sizeof(msg->hdr)) != 0)
		return (-1);
	if (msg->hdr.len > 0 &&
	    writen(fd, &msg->u, (size_t)msg->hdr.len) != 0)
		return (-1);
	return (0);
}

/*
 * Fill the window and tell the host about it.
 *
 * The color is a constant the e2e can look for: a guest that draws
 * nothing and a guest that draws the wrong thing must not look alike
 * from the outside, and "some pixels arrived" is not an assertion.
 *
 * Geometry comes from the host: OUTPUT_SIZE for the first frame,
 * then every SURFACE_CONFIGURE that changes the size — the tile the
 * host put the window in — is a repaint at that size, announced with
 * a resize and the damage, the way a container's windows follow their
 * tiles.  The host decides how big the window is; we decide nothing
 * except what goes in the buffer.
 */
static uint64_t	fb_w, fb_h;	/* what the surface is now */

/* Fill w x h with the color; -1 when the window cannot hold it. */
static int
fb_paint(uint64_t w, uint64_t h, uint64_t *px)
{
	uint64_t	i;

	if (fb == NULL || w == 0 || h == 0)
		return (-1);
	/*
	 * Refuse rather than truncate.  A surface we announce as WxH
	 * and only partly wrote is a host reading uninitialised pages
	 * and calling them pixels.
	 */
	if (w > UINT64_MAX / 4 || h > UINT64_MAX / (w * 4))
		return (-1);
	*px = w * h * 4;
	if (*px > fb_size)
		return (-1);
	for (i = 0; i < *px; i += 4) {
		fb[i + 0] = 0x40;	/* B */
		fb[i + 1] = 0x80;	/* G */
		fb[i + 2] = 0xc0;	/* R */
		fb[i + 3] = 0xff;	/* X */
	}
	return (0);
}

/* The surface changed: the host reads w x h from the window now. */
static int
fb_damage(int fd, uint64_t *seq, uint64_t w, uint64_t h, uint64_t px)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DAMAGE;
	msg.hdr.len = sizeof(msg.u.surface_damage);
	msg.u.surface_damage.surface_id = FB_SURFACE_ID;
	msg.u.surface_damage.w = w;
	msg.u.surface_damage.h = h;
	msg.u.surface_damage.buf_len = px;
	return (send_msg(fd, &msg, seq));
}

/* The first frame: paint, announce the surface, and its damage. */
static int
fb_draw(int fd, uint64_t *seq, uint64_t w, uint64_t h)
{
	struct bus_msg	msg;
	uint64_t	px;

	if (fb_paint(w, h, &px) != 0)
		return (-1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = FB_SURFACE_ID;
	msg.u.surface_create.width = w;
	msg.u.surface_create.height = h;
	msg.u.surface_create.format = BUS_FMT_XRGB8888;
	if (send_msg(fd, &msg, seq) != 0 || fb_damage(fd, seq, w, h, px) != 0)
		return (-1);
	fb_w = w;
	fb_h = h;
	say("guest-std drew a surface\n");
	return (0);
}

/*
 * The host moved the window into a tile of another size: repaint at
 * that size, tell the host the surface is that size now, and where
 * the new pixels are.  A size the window cannot hold is ignored, and
 * the host keeps the surface it has.
 */
static int
fb_resize(int fd, uint64_t *seq, uint64_t w, uint64_t h)
{
	struct bus_msg	msg;
	char		line[64];
	uint64_t	px;

	if (fb_paint(w, h, &px) != 0)
		return (-1);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_RESIZE;
	msg.hdr.len = sizeof(msg.u.surface_resize);
	msg.u.surface_resize.surface_id = FB_SURFACE_ID;
	msg.u.surface_resize.width = w;
	msg.u.surface_resize.height = h;
	if (send_msg(fd, &msg, seq) != 0 || fb_damage(fd, seq, w, h, px) != 0)
		return (-1);
	fb_w = w;
	fb_h = h;
	(void)snprintf(line, sizeof(line), "guest-std resized to %llux%llu\n",
	    (unsigned long long)w, (unsigned long long)h);
	say(line);
	return (0);
}

/*
 * Serve the wire until SHUTDOWN or the host hangs up.  Framing only;
 * message structs and validation come from libbus so the protocol
 * cannot fork between host and guest.
 */
static void
serve(int fd)
{
	struct bus_msg	msg;
	uint64_t	seq = 0;
	int		hs = 0, drawn = 0;

	for (;;) {
		memset(&msg, 0, sizeof(msg));
		if (readn(fd, &msg.hdr, sizeof(msg.hdr)) != 0)
			return;
		if (bus_msg_validate(&msg.hdr, BUS_MAX_PAYLOAD) != 0)
			return;
		if (msg.hdr.len > 0 &&
		    readn(fd, &msg.u, (size_t)msg.hdr.len) != 0)
			return;

		switch (msg.hdr.type) {
		case BUS_MSG_HELLO:
			if (msg.u.hello.endian != BUS_ENDIAN_MAGIC ||
			    msg.u.hello.version_major != BUS_VERSION_MAJOR)
				return;
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_HELLO_ACK;
			msg.hdr.len = sizeof(msg.u.hello_ack);
			msg.u.hello_ack.endian = BUS_ENDIAN_MAGIC;
			msg.u.hello_ack.version_major = BUS_VERSION_MAJOR;
			msg.u.hello_ack.version_minor = BUS_VERSION_MINOR;
			msg.u.hello_ack.status = 0;
			if (send_msg(fd, &msg, &seq) != 0)
				return;
			if (!hs) {
				hs = 1;
				say("guest-std wire ok\n");
			}
			break;
		case BUS_MSG_PING:
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_PONG;
			msg.hdr.len = 0;
			if (send_msg(fd, &msg, &seq) != 0)
				return;
			break;
		case BUS_MSG_OUTPUT_SIZE:
			/*
			 * The first size we are given is the one the
			 * first frame is drawn at; the tile the host then
			 * puts the window in arrives as a configure.
			 */
			if (drawn)
				break;
			if (fb_draw(fd, &seq, msg.u.output_size.width,
			    msg.u.output_size.height) == 0)
				drawn = 1;
			break;
		case BUS_MSG_SURFACE_CONFIGURE:
			/*
			 * Our surface, in a tile of another size: follow
			 * it.  The same size again — a focus change, a
			 * state — is nothing to repaint.
			 */
			if (!drawn ||
			    msg.u.surface_configure.surface_id != FB_SURFACE_ID)
				break;
			if (msg.u.surface_configure.width == fb_w &&
			    msg.u.surface_configure.height == fb_h)
				break;
			(void)fb_resize(fd, &seq, msg.u.surface_configure.width,
			    msg.u.surface_configure.height);
			break;
		case BUS_MSG_SHUTDOWN:
			say("guest-std shutdown\n");
			return;
		default:
			break;
		}
	}
}

#define DISK_DEV	"/dev/vda"
#define DISK_MNT	"/mnt"
#define DISK_COUNT	"/swm-boot"	/* on the root, once the disk is it */
#define ROOT_OSRELEASE	"/etc/os-release"
#define DISK_TRIES	50	/* x 100ms */

#define MODULES_LIST	"/modules.list"
#define MODULES_KERNEL	"/modules.kernel"
#define MODULES_BUF	4096
#define MODULE_PASSES	4

static void
say_err(const char *what, int e)
{
	char	buf[96];

	(void)snprintf(buf, sizeof(buf), "%s errno=%d\n", what, e);
	say(buf);
}

/*
 * A small whole file into buf as a string, its final newline dropped;
 * empty when it is not there.
 */
static void
read_line(const char *file, char *buf, size_t len)
{
	ssize_t	nr;
	int	fd;

	buf[0] = '\0';
	fd = open(file, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	nr = read(fd, buf, len - 1);
	(void)close(fd);
	if (nr < 0)
		nr = 0;
	buf[nr] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
}

/*
 * The modules the initramfs brought, when it brought any: a host
 * kernel is modular, and our devices are files under /lib/modules
 * until they are inserted.  The list is in load order, but a module
 * refused for a symbol it needs is tried again once the rest are in,
 * so the order need only be roughly right.  The archive was built for
 * one kernel version and says which; a different kernel running is
 * said before the first insert, since every one will fail on its
 * version magic.  Our own blob has every driver built in and no list,
 * and nothing happens.
 */
static void
modules_load(void)
{
	static char	buf[MODULES_BUF];
	struct utsname	u;
	char		*path[MODULES_MAX], magic[4], kver[80], line[200];
	ssize_t		 nr;
	int		 err[MODULES_MAX];
	int		 fd, n, i, pass, pending, loaded, e, flags, over;

	fd = open(MODULES_LIST, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	nr = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (nr < 0)
		nr = 0;
	buf[nr] = '\0';
	if (nr == (ssize_t)sizeof(buf) - 1)
		say("guest-std modules list longer than its buffer\n");

	memset(&u, 0, sizeof(u));
	(void)uname(&u);
	read_line(MODULES_KERNEL, kver, sizeof(kver));
	if (strcmp(kver, u.release) != 0) {
		(void)snprintf(line, sizeof(line),
		    "guest-std kernel skew: initramfs for %s, running %s\n",
		    kver, u.release);
		say(line);
	}

	/* A list that exists is always answered, even an empty one. */
	memset(err, 0, sizeof(err));
	n = modules_parse(buf, path, MODULES_MAX, &over);
	if (over > 0) {
		(void)snprintf(line, sizeof(line),
		    "guest-std modules list has %d more than I insert\n", over);
		say(line);
	}

	loaded = 0;
	for (pass = 0; pass < MODULE_PASSES; pass++) {
		pending = 0;
		for (i = 0; i < n; i++) {
			if (path[i] == NULL)
				continue;
			fd = open(path[i], O_RDONLY | O_CLOEXEC);
			if (fd < 0) {
				say_err(path[i], errno);
				path[i] = NULL;
				continue;
			}
			/*
			 * A plain ELF is inserted as it is, and mkguestrd
			 * packs nothing else; anything else is handed to
			 * the kernel to unpack, if it speaks the format.
			 */
			e = 0;
			flags = MODULE_INIT_COMPRESSED_FILE;
			if (read(fd, magic, sizeof(magic)) ==
			    (ssize_t)sizeof(magic) &&
			    memcmp(magic, "\177ELF", sizeof(magic)) == 0)
				flags = 0;
			if (syscall(SYS_finit_module, fd, "", flags) != 0 &&
			    errno != EEXIST)
				e = errno;
			(void)close(fd);
			if (e == 0) {
				path[i] = NULL;
				loaded++;
			} else {
				err[i] = e;	/* the last reason, said */
				pending++;
			}
		}
		if (pending == 0)
			break;
	}
	for (i = 0; i < n; i++)
		if (path[i] != NULL)
			say_err(path[i], err[i]);
	(void)snprintf(line, sizeof(line),
	    "guest-std modules %d loaded for %s\n", loaded, u.release);
	say(line);
}

/*
 * The root: the disk the VMM attached, when it did.  Mounted — nodev,
 * nosuid, noexec: it carries data and no
 * program the agent runs — then made the root the way switch_root
 * does it: /dev and /proc moved onto it, the mount moved onto /, a
 * chroot into it.  The agent stays PID 1; its pages and descriptors
 * survive; the initramfs stays in memory, unreachable.
 * Then the boot count the root holds (count.c: a file
 * the guest owns, believed only when it is a plain file holding a
 * number) is read, written back one higher and said — the proof that
 * what one boot wrote the next boot reads — and the userland's name,
 * when the root carries an os-release.  No disk, or a disk that will
 * not mount, is said and served on from the initramfs.  A namespace
 * half-switched — one move done, the next refused — is not served
 * on: -1, and main powers off.
 */
static int
root_switch(void)
{
	char		buf[OSRELEASE_ID_MAX + 32], id[OSRELEASE_ID_MAX + 1];
	struct stat	st;
	unsigned long	n;
	int		i;

	for (i = 0; i < DISK_TRIES; i++) {
		if (access(DISK_DEV, F_OK) == 0)
			break;
		(void)poll(NULL, 0, 100);
	}
	if (i == DISK_TRIES) {
		say("guest-std no disk\n");
		return (0);
	}
	(void)mkdir(DISK_MNT, 0755);
	if (mount(DISK_DEV, DISK_MNT, "xfs", MS_NODEV | MS_NOSUID | MS_NOEXEC,
	    NULL) != 0) {
		say_err("guest-std disk mount failed", errno);
		return (0);
	}
	/*
	 * Where the moves land, on the volume; already there is fine,
	 * as long as it is a directory: a link there would send the
	 * moves where the disk's author pointed, and PID 1 places its
	 * devtmpfs where it chooses.
	 */
	if ((mkdir(DISK_MNT "/dev", 0755) != 0 && errno != EEXIST) ||
	    (mkdir(DISK_MNT "/proc", 0555) != 0 && errno != EEXIST) ||
	    lstat(DISK_MNT "/dev", &st) != 0 || !S_ISDIR(st.st_mode) ||
	    lstat(DISK_MNT "/proc", &st) != 0 || !S_ISDIR(st.st_mode)) {
		say_err("guest-std root: no /dev or /proc directory on the disk",
		    errno);
		(void)umount(DISK_MNT);
		return (0);
	}
	/* Nothing has moved yet: refused here, the initramfs serves on. */
	if (mount("/dev", DISK_MNT "/dev", NULL, MS_MOVE, NULL) != 0) {
		say_err("guest-std root: /dev would not move", errno);
		(void)umount(DISK_MNT);
		return (0);
	}
	/* From here a refusal leaves a namespace nobody should serve on. */
	if (mount("/proc", DISK_MNT "/proc", NULL, MS_MOVE, NULL) != 0) {
		say_err("guest-std root: /proc would not move", errno);
		return (-1);
	}
	if (chdir(DISK_MNT) != 0 ||
	    mount(".", "/", NULL, MS_MOVE, NULL) != 0 ||
	    chroot(".") != 0 || chdir("/") != 0) {
		say_err("guest-std root: the switch failed", errno);
		return (-1);
	}
	say("guest-std root on " DISK_DEV "\n");

	n = count_read(DISK_COUNT) + 1;
	if (count_write(DISK_COUNT, n) != 0) {
		say_err("guest-std disk write failed", errno);
	} else {
		(void)snprintf(buf, sizeof(buf), "guest-std disk boot %lu\n", n);
		say(buf);
	}
	if (osrelease_id(ROOT_OSRELEASE, id, sizeof(id)) == 0) {
		(void)snprintf(buf, sizeof(buf), "guest-std userland %s\n", id);
		say(buf);
	}
	return (0);
}

/*
 * The end: what is written is written, the root is left clean, then
 * the host's ACPI sleep.  A root that is the disk cannot be unmounted
 * by the process living on it, so it is remounted read-only, which
 * quiesces the filesystem and closes its log: the next boot mounts
 * it clean instead of recovering it.  On the initramfs it is a no-op.
 */
static void __attribute__((__noreturn__))
power_off(void)
{
	sync();
	if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_NODEV |
	    MS_NOSUID | MS_NOEXEC, NULL) != 0)
		say_err("guest-std root remount read-only failed", errno);
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

int
main(void)
{
	int	fd, i;

	say("guest-std hello\n");

	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	/*
	 * Needs devtmpfs for /dev/vda and /dev/mem, procfs for the
	 * cmdline; modules first, since under a host kernel /dev/vda
	 * exists only once they are in.  The root switch moves both
	 * along; the window and the wire are opened on the moved ones.
	 * A namespace half-switched is not served on.
	 */
	(void)mount("proc", "/proc", "proc", 0, NULL);
	modules_load();
	if (root_switch() != 0)
		power_off();
	fb_open();

	fd = -1;
	for (i = 0; i < VPORT_TRIES; i++) {
		fd = open_wire();
		if (fd >= 0)
			break;
		(void)poll(NULL, 0, 100);
	}
	if (fd < 0) {
		/* Say what the guest actually has; grep-able evidence. */
		DIR		*d;
		struct dirent	*e;

		say("guest-std no wire port; /dev has:");
		d = opendir("/dev");
		if (d != NULL) {
			while ((e = readdir(d)) != NULL) {
				if (strncmp(e->d_name, "vport", 5) == 0 ||
				    strncmp(e->d_name, "hvc", 3) == 0 ||
				    strncmp(e->d_name, "virtio", 6) == 0) {
					say(" ");
					say(e->d_name);
				}
			}
			(void)closedir(d);
		}
		say("\n");
	}
	if (fd >= 0) {
		struct pollfd	pfd;

		/*
		 * Our open(2) told the host we are listening; wait for
		 * its side of the handshake — the port reads EOF until
		 * the host says it is connected.  Bounded: serve() then
		 * copes either way.
		 */
		for (i = 0; i < VPORT_TRIES; i++) {
			pfd.fd = fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			if (poll(&pfd, 1, 100) >= 0 &&
			    (pfd.revents & POLLHUP) == 0)
				break;
		}
		say("guest-std wire ready\n");
		serve(fd);
	}
	power_off();
}
