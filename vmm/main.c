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
 * swm-vmm — direct kernel loader for guest sessions.
 *
 * Verifies the signed index chain BEFORE any byte of the blob is
 * mapped; an unverified blob never boots.  -k, below, is the one
 * exception: a kernel file trusted as the host is.  The guest's console,
 * hvc0 on the virtio console's second port for the tree's blob and the
 * UART for any other kernel (-B, below), goes to stdout.  -t bounds
 * the guest's wall time (the smoke image powers off itself; a wedged
 * guest must not wedge the harness); TERM and INT end it the same
 * clean way.  -f <fd> is the bus, the launcher's
 * end of a socketpair, the same convention every session daemon is
 * launched with: it is wired to the virtio console's first port, and
 * the peer's hang-up ends the guest.
 *
 * Exit 0: the guest stopped clean — a signal, the peer gone, or the
 * guest powering itself off through ACPI.  1: the VMM failed, or a host
 * peer broke its protocol (-T: a control record the trunk and the
 * monitor disagree on, VMM_HALT_BROKEN).  2: the guest lied to a
 * device and was halted as hostile.  3: the guest
 * crashed (a triple fault, or an instruction the emulator cannot
 * handle).  4: the guest asked to reboot, through the reset register
 * the tables name; what it gets is the launcher's decision.  The
 * verdict is the guest's worst deed, not its last: a
 * hostile halt is never lowered, every exit path consults it, and it
 * is asked once more after the device threads are joined.
 *
 * -b is a disk: an open, read-write regular file, presented to the
 * guest as virtio-blk.  The launcher opened it; we never see a path.
 * -p makes the guest ttvm: headless, its bus vmm/backup_wire.h's records
 * and no pixel window, standalone its flavor "ttvm"; it needs -f and takes
 * no -G, -T, -W, -X, -s, -V, -C, -A or -u.  -r is a disk open
 * read-only, its own device that offers VIRTIO_BLK_F_RO and refuses every
 * write: with -p a second disk, the point ttvm copies from; without, the
 * only disk, a disposable's root (no -b or -H).
 *
 * -T makes the net device the trunk, the net VM's: <fd> is the control
 * socket the monitor sends the switch's ports on (virtio_net.c,
 * net_switch.h).  It takes no -n or -N, as it is the net device; no -s,
 * as its filter has no share (seccomp_vmm.c); a bus (-f) only one that
 * takes no descriptor (SO_PASSRIGHTS off), and no framebuffer on it, as
 * the net VM is headless; and no socket for stdio: its filter lets sendmsg
 * through, which can carry a descriptor the filter cannot see.
 * -L, only with -T, tells the net VM it takes dev.vm's link among its
 * wired ones (swm_devvm=1): the monitor's word, while the owner's
 * consent to dev.vm's uplink stands.
 *
 * -W makes the guest the gfx VM: <fd> is the control socket the monitor
 * sends each client's port on, and the console gets a third port, the
 * trunk, that carries the ports' messages (virtio_console.c, vgfx_trunk.c,
 * vgpu_trunk.h).  It takes no -G, -R or -E, no -T, -n, -N, -s, -g or -S,
 * no -V, -C or -A, and no -b, and no -u: the gfx VM holds nothing it has
 * no use for.  Its flavor, standalone, is "gfxvm" (kernel/gfxvm.fragment),
 * and the guest is told its role, swm_gfx=trunk.  A bus (-f) only one that
 * takes no descriptor, no framebuffer on it, and no socket for stdio, as
 * the net VM's; its timer slack is 1 ns, so its vcpus' sleeps, vkr's ring
 * waits inside the gfx VM, end on time.
 * -Q makes the console's port 2 a session VM's quiesce: <fd> the monitor's
 * SOCK_SEQPACKET, relayed to the guest's PID 1 and back
 * (virtio_console.c).  It needs a disk (-b), the one PID 1 freezes, and
 * takes no -p, -T or -W: the ttvm, the net VM and the gfx VM have no point
 * to take.
 * -H is a session VM's hot-plug slot: <fd> the
 * monitor's SOCK_SEQPACKET that gives and empties it (virtio_blk.c,
 * vmm/hot_wire.h), the one socket but -R that takes a descriptor.  It
 * needs -Q: the guest's PID 1 lets a disk go before an empty.
 * -x makes the guest a disk VM: <fd> is /dev/fuse, its bus in place of
 * -f, a request read whole and a reply written whole
 * (virtio_console.c), its hang-up the mount gone.  The guest is told its
 * role, swm_disk=fuse, and serves its one disk, the hot-plug one, as
 * -u's user.  It needs -u, -Q and -H, and takes nothing else: no -f,
 * -b, -r, -p, -T, -W or -O, no screen, network, share or device.
 * -Y n:rfd:ffd:efd, once for each slot n, 1 to VGPU_DEVS, or not at
 * all, only with -W, gives slot n's GPU device: the socket to its dom0
 * vmm-gfx, its frame channel and its end pipe.
 *
 * -k boots the kernel open on a descriptor as it is — the host's own
 * vmlinuz, trusted as the host is, with -i the initramfs that carries
 * our agent and the host's modules — in place of the verified blob.
 * A launcher that opened and hashed those files itself says what it
 * expects with -K and -I, 64 hex digits each, and a file that reads
 * otherwise boots nothing: the refusal the blob gets against its
 * signed index.  Once a file has passed every check the loader says
 * its length and sha256 on stderr; with the exit code, that is the
 * record of what booted.  Either way the guest finds its devices
 * through the ACPI tables we write.
 *
 * -B says the kernel on -k is the tree's signed blob, resolved and
 * verified from the signed index by the launcher that opened it
 * (session_blob_open), not a config's own kernel: a fact the launcher
 * knows and the descriptor does not carry.  The console follows the
 * kernel's provenance and nothing else: hvc0 for the tree's blob,
 * whether we resolved it or the launcher did, ttyS0 for any other
 * kernel (build_cmdline).
 *
 * -G gives the guest a GPU device on the path the monitor named: none
 * (2D, flushed into the pixel window), nctx or venus (3D, sent to
 * vmm-gfx).  -R is the 3D paths' socket to vmm-gfx, a SOCK_SEQPACKET,
 * the one socket of the VMM's that takes a descriptor: on a 3D path
 * every other socket it holds is made to take none.  -E, a 3D path's
 * too, is the end pipe's write end, closed when the device ends, so the
 * monitor learns it; none takes neither (virtio_gpu.c).
 *
 * -C, -V and -A give the guest whole devices (vfio.c): -C the VFIO
 * container and -V a device's group, once a group, at most 4, each opened
 * by root, read-write, and -A the devices' functions, 0000:bb:dd.f, a list
 * of 1 to 8, each device on a slot of its own.  They go together, on a
 * plain VM or the trunk: no 3D GPU path (a VM with a whole GPU has no
 * host-visible region).  Such a VM has no balloon: its RAM is pinned for
 * the devices.  A -C or -V that is no VFIO file ends it with 1, as any bad
 * argument does; a device the VMM cannot set up ends it with a code of its
 * own, 5 to 8 (vmm_exit.h); a device error and the host's request for the
 * device end a running guest with 9 and 10.
 */

#include "vmm/vmm.h"
#include "vmm/acpi.h"
#include "vmm/bzimage.h"
#include "vmm/pci.h"
#include "vmm/vgpu_trunk.h"	/* GFXVM_CPU_MAX_PCT */
#include "lib/libdigest/sha256.h"

#include "lib/libbus/bus_msg.h"
#include "lib/libsession/session_uid.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/net_rec.h"
#include "lib/libsession/session.h"
#include "lib/libsession/net_switch.h"	/* net_sock_rights */

/*
 * The VMM's built-in default is the fallback when the launcher passes no
 * -m; the launcher validates a VM against SESSION_VM_RAM_DEFAULT.  A VM
 * with no session_ram must get the same RAM either way, so the two
 * defaults are one number, bound here where both headers are in scope.
 */
_Static_assert(VMM_RAM_SIZE == SESSION_VM_RAM_DEFAULT,
    "vmm.h VMM_RAM_SIZE and session.h SESSION_VM_RAM_DEFAULT must match");
/* The gfx VM's clients' cpu.max is the monitor's bound. */
_Static_assert(GFXVM_CPU_MAX_PCT == SESSION_CPU_MAX_PCT,
    "vgpu_trunk.h GFXVM_CPU_MAX_PCT and session.h SESSION_CPU_MAX_PCT "
    "must match");
_Static_assert(GFXVM_SLOT_HV == VGPU_HV_SIZE,
    "vgpu_trunk.h GFXVM_SLOT_HV and vmm.h VGPU_HV_SIZE must match");
_Static_assert(GFXVM_SLOTS == VGPU_DEVS,
    "vgpu_trunk.h GFXVM_SLOTS and vmm.h VGPU_DEVS must match");
_Static_assert(GFXVM_SLOT_ACPI_UID(1) == 6,
    "acpi.c names slot 1's GPU device VR06, _UID 6");
#include "kernel/fb_cmdline.h"

#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <arpa/inet.h>

#include <ctype.h>
#include <err.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <linux/major.h>		/* MISC_MAJOR */

/* /dev/kvm's minor: the kernel's miscdevice.h, which is not uapi. */
#define KVM_MINOR	232

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile sig_atomic_t vmm_stop;

static void
stop_handler(int sig)
{
	vmm_stop = sig;
	vm_kick();	/* close the check-then-KVM_RUN window */
}

/* Bounded decimal or die; option arguments deserve no benefit of doubt. */
static int
parse_num(const char *s, int min, const char *what)
{
	char	*end;
	long	 v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < min ||
	    v > INT_MAX)
		errx(VMM_EXIT_FAILURE, "-%s %s: not a number in [%d, %d]",
		    what, s, min, INT_MAX);
	return ((int)v);
}

/*
 * -Y n:rfd:ffd:efd: slot n's GPU device, 1 to VGPU_DEVS, its three
 * descriptors into rfd, ffd and efd at n - 1; each slot once.
 */
static void
parse_slotdev(const char *s, int *rfd, int *ffd, int *efd)
{
	char	 b[64], *f[4], *p;
	int	 i, n;

	if (strlcpy(b, s, sizeof(b)) >= sizeof(b))
		errx(VMM_EXIT_FAILURE, "-Y %s: not n:rfd:ffd:efd", s);
	for (i = 0, p = b; i < 4; i++) {
		f[i] = p;
		if ((p = strchr(p, ':')) != NULL)
			*p++ = '\0';
		if ((p == NULL) != (i == 3) || *f[i] == '\0')
			errx(VMM_EXIT_FAILURE, "-Y %s: not n:rfd:ffd:efd", s);
	}
	n = parse_num(f[0], 1, "Y");
	if (n > VGPU_DEVS)
		errx(VMM_EXIT_FAILURE, "-Y %s: slot %d of %d", s, n,
		    VGPU_DEVS);
	if (rfd[n - 1] >= 0)
		errx(VMM_EXIT_FAILURE, "-Y %s: slot %d twice", s, n);
	rfd[n - 1] = parse_num(f[1], 0, "Y");
	ffd[n - 1] = parse_num(f[2], 0, "Y");
	efd[n - 1] = parse_num(f[3], 0, "Y");
}

/* A byte count for -m: plain decimal, no unit (the launcher expands K/M/G). */
static uint64_t
parse_bytes(const char *s, const char *what)
{
	char		*end;
	uint64_t	 v;

	/* Digits only: strtoull negates a leading '-' to a huge value. */
	if (!isdigit((unsigned char)s[0]))
		errx(VMM_EXIT_FAILURE, "-%s %s: not a byte count", what, s);
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0')
		errx(VMM_EXIT_FAILURE, "-%s %s: not a byte count", what, s);
	return (v);
}

/* Sixty-four hex digits or die: a digest option is a promise, not a hint. */
static const char *
parse_hex(const char *s, const char *what)
{
	if (strlen(s) != SHA256_HEX - 1 ||
	    strspn(s, "0123456789abcdef") != SHA256_HEX - 1)
		errx(VMM_EXIT_FAILURE, "-%s: not a sha256 in 64 hex digits",
		    what);
	return (s);
}

static void
repo_root(char *buf, size_t len)
{
	ssize_t	n;
	char	*p;
	int	 i;

	n = readlink("/proc/self/exe", buf, len - 1);
	if (n <= 0)
		errx(VMM_EXIT_FAILURE, "cannot resolve own path");
	buf[n] = '\0';
	/* build/vmm/swm-vmm -> repo root. */
	for (i = 0; i < 3; i++) {
		p = strrchr(buf, '/');
		if (p == NULL)
			errx(VMM_EXIT_FAILURE, "unexpected binary location");
		*p = '\0';
	}
}

struct fdopt {
	int		 fd;
	const char	*opt;
	struct stat	 st;
};

/*
 * One descriptor option: above stdio — 0..2 are the guest's console
 * and our log — open, opened as the option needs it (mode: O_RDONLY,
 * O_RDWR, or -1 for either), and close-on-exec so it never reaches the
 * verifier's shell.  What the file is stays the device's or the
 * loader's judgement; this judges only that the number names a file at
 * all, before the VMM's own descriptors could reuse it.
 */
static void
fd_option(struct fdopt *o, int fd, const char *opt, int mode)
{
	int	fl;

	o->fd = fd;
	o->opt = opt;
	if (fd < 3)
		errx(VMM_EXIT_FAILURE, "-%s %d: stdio is not an option", opt,
		    fd);
	if (fstat(fd, &o->st) != 0)
		err(VMM_EXIT_FAILURE, "-%s %d", opt, fd);
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)
		err(VMM_EXIT_FAILURE, "-%s %d", opt, fd);
	if (mode != -1 && (fl & O_ACCMODE) != mode)
		errx(VMM_EXIT_FAILURE, "-%s %d: not %s", opt, fd,
		    mode == O_RDONLY ? "read-only" : mode == O_WRONLY ?
		    "write-only" : "read-write");
}

/*
 * A trunk's stdio, the net VM's (-T) or the gfx VM's (-W), opt the
 * option: an escaped guest could sendmsg a descriptor to a socket there
 * -- a journald stream takes them -- so none may be one.
 */
static void
stdio_no_socket(const char *opt)
{
	struct stat	st;
	int		fd;

	for (fd = 0; fd < 3; fd++)
		if (fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode))
			errx(VMM_EXIT_FAILURE,
			    "-%s: fd %d is a socket; the trunk's stdio is not",
			    opt, fd);
}

/*
 * A client's planned address, the first field of -N's ip= value
 * ("client::gateway:mask:::off"), host order; 0 with no -N.  Its MAC is
 * made from it (vnet_mac_plan).  Every plan, a nat guest's or a switch
 * client's, is inside the client block (net_tap_plan), so an address
 * outside it is refused: no MAC it would make is the trunk's.
 */
static uint32_t
netip_addr(const char *ipcfg)
{
	struct in_addr	in;
	char		buf[INET_ADDRSTRLEN];
	size_t		n;

	if (ipcfg == NULL)
		return (0);
	n = strcspn(ipcfg, ":");
	if (n == 0 || n >= sizeof(buf))
		errx(VMM_EXIT_FAILURE, "-N %s: no address first", ipcfg);
	memcpy(buf, ipcfg, n);
	buf[n] = '\0';
	if (inet_pton(AF_INET, buf, &in) != 1 ||
	    ntohl(in.s_addr) >> (32 - BUS_NET_BLOCK_BITS) !=
	    BUS_NET_BLOCK >> (32 - BUS_NET_BLOCK_BITS))
		errx(VMM_EXIT_FAILURE, "-N %s: no client address first",
		    ipcfg);
	return (ntohl(in.s_addr));
}

/*
 * The trunks' buses, the net VM's (-T) and the gfx VM's (-W), take no
 * descriptor: the monitor made both ends with
 * SO_PASSRIGHTS off, so nothing sent can queue a descriptor in the
 * process that holds every port, or the GPU.  A bus that would -- or a
 * kernel that cannot say, before 6.16 -- is refused.
 */
static void
bus_takes_no_rights(int fd)
{
	if (net_sock_rights(fd) != 0)
		errx(VMM_EXIT_FAILURE,
		    "the bus -f %d takes descriptors; the trunks' take none",
		    fd);
}

/*
 * On a 3D GPU path -R is the one socket of the VMM's that takes a
 * descriptor.  The monitor made the bus's end here and a switch port's
 * take none (session_bus_pair, net_switch_pair): checked, as the trunk's
 * bus is.  The stdio is the launcher's and may be a journald stream, which
 * takes them: made to take none on its own end, the end the kernel asks.
 * A descriptor that is no AF_UNIX socket has nothing to take; a kernel
 * before 6.16, which cannot say, refused -R's own check already.
 */
static void
sockets_take_none(int bus, int net)
{
	int	fd;

	for (fd = 0; fd <= 2; fd++)
		if (net_sock_take_none(fd) != 0)
			errx(VMM_EXIT_FAILURE, "fd %d takes descriptors; on a "
			    "3D path only -R does", fd);
	if (bus >= 0 && net_sock_rights(bus) != 0)
		errx(VMM_EXIT_FAILURE, "the bus -f %d takes descriptors; on a "
		    "3D path only -R does", bus);
	if (net >= 0 && net_sock_rights(net) == 1)
		errx(VMM_EXIT_FAILURE, "-n %d takes descriptors; on a 3D path "
		    "only -R does", net);
}

/*
 * No two options name the same file: a guest handed its disk as its
 * next initramfs would author its own PID 1 across boots.
 */
static void
fd_distinct(const struct fdopt *o, int n)
{
	int	i, j;

	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++)
			if (o[i].st.st_dev == o[j].st.st_dev &&
			    o[i].st.st_ino == o[j].st.st_ino)
				errx(VMM_EXIT_FAILURE,
				    "-%s %d and -%s %d name the same file",
				    o[i].opt, o[i].fd, o[j].opt, o[j].fd);
}

/*
 * Hand the pixel window to the compositor.
 *
 * This is the VMM speaking on its own behalf, not relaying for the
 * guest, and it happens before the guest exists.  That ordering is
 * the design, not an accident: the descriptor is ours, the guest
 * never needs it — a physical address is all it was told — and the
 * wire afterwards belongs entirely to the guest.  Announcing first
 * means the VMM never has to inspect guest traffic to find a safe
 * moment, which would make a byte relay into a parser.
 *
 * Sent while the socket is still blocking, before vcon_start() takes
 * it over: one message, complete, with nothing else in flight.
 */
static int
fb_announce(int bus, struct vm *vm)
{
	struct bus_hdr		hdr;
	struct bus_shm_create	body;
	uint8_t			msg[sizeof(hdr) + sizeof(body)];
	ssize_t			n;

	/*
	 * Not through libbus: seq is left at zero and means nothing
	 * here.  This message is
	 * read by the compositor with a bare recvmsg before it builds
	 * a bus connection, precisely so the VMM and the guest never
	 * share a sequence space: the bus validates seq strictly, and
	 * a message from us in the guest's stream would desync the
	 * guest's very first reply.
	 */
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = BUS_MSG_SHM_CREATE;
	hdr.len = sizeof(body);

	memset(&body, 0, sizeof(body));
	body.shm_id = VMM_FB_SHM_ID;
	body.size = vm->fb_size;
	memcpy(msg, &hdr, sizeof(hdr));
	memcpy(msg + sizeof(hdr), &body, sizeof(body));

	/*
	 * A descriptor is a capability, so send one that carries only
	 * the right the compositor needs.  It reads pixels and never
	 * writes them; the memfd is sealed against future writes once
	 * our own mapping, the one the guest draws through, exists
	 * (vm_fb), so this descriptor can neither be mapped writable nor
	 * written by whoever holds it, and no second descriptor has to
	 * be minted by name.
	 */
	do {
		n = net_fds_send(bus, msg, sizeof(msg), &vm->fb_fd, 1, 0);
	} while (n == -1 && errno == EINTR);
	if (n != (ssize_t)sizeof(msg)) {
		warnx("could not hand the pixel window to the compositor");
		return (-1);
	}
	return (0);
}

/*
 * The guest's command line.  The devices are not on it: the kernel
 * finds them through the ACPI tables, which a distro kernel can read
 * and a virtio_mmio.device= token it cannot.
 */
/*
 * The guest's user, as the launcher was given it: name:uid:gid, held
 * to exactly the grammar the guest's own parser accepts, so nothing is
 * forwarded that the guest will refuse at boot with the VMM's fd
 * table already open.  The parser ends its token at a space, as it
 * must on a command line; here the whole argument must be the token,
 * and what goes on the guest's line is written back from the parsed
 * fields, never the argument itself.
 */
struct guest_user {
	char		name[SESSION_USER_MAX + 1];
	uint32_t	uid, gid;
};

static void
parse_user(const char *s, const char *what, struct guest_user *u)
{
	char	line[sizeof("swm_user=") + SESSION_USER_MAX + 32];

	if (strpbrk(s, " \t\r\n") != NULL ||
	    snprintf(line, sizeof(line), "swm_user=%s", s) >=
	    (int)sizeof(line) ||
	    user_cmdline_parse(line, u->name, sizeof(u->name), &u->uid,
	    &u->gid) != 0)
		errx(VMM_EXIT_FAILURE, "-%s: not name:uid:gid with uid/gid "
		    "at or above the session floor", what);
}

static void
build_cmdline(char *buf, size_t len, int fb, int share, unsigned share_gid,
    const char *peers, const struct guest_user *user, const char *ipcfg,
    int trunk, int devlink, int gfx, int dev, int dsk, uint32_t dns,
    const uint32_t *ntp, int nntp, int hvc, int compute)
{
	struct in_addr	in;
	char		a[INET_ADDRSTRLEN];
	char		dnsarg[sizeof(" " NET_DNS_KEY) + INET_ADDRSTRLEN];
	char		ntparg[sizeof(" " NET_NTP_KEY) + NET_NTP_MAX *
			    INET_ADDRSTRLEN];
	char		fbarg[64];
	char		usrarg[sizeof(" swm_user=") + SESSION_USER_MAX + 32];
	char		sharearg[sizeof(" swm_share=") + 16 +
			    sizeof(" swm_share_peers=") +
			    SESSION_SHARE_PEERS_MAX];
	char		iparg[80];
	int		n, i;

	/*
	 * The pixel window is the one thing that stays on the command
	 * line.  The agent is PID 1, under our blob or the host's
	 * kernel, and reads /proc/cmdline before it needs any device: an
	 * address and a length are all it needs — no device to probe,
	 * nothing to negotiate, and no config space for either side to
	 * get wrong.
	 */
	fbarg[0] = '\0';
	if (fb && snprintf(fbarg, sizeof(fbarg), " swm_fb=%lluK@0x%llx",
	    (unsigned long long)(BUS_SHM_REGION_SIZE >> 10),
	    (unsigned long long)VMM_FB_BASE) >= (int)sizeof(fbarg))
		errx(VMM_EXIT_FAILURE, "fb cmdline too long");

	/*
	 * reboot=acpi: a Linux guest reboots through the FADT's reset
	 * register only when told to.  Left to itself, a kernel built
	 * with EFI support takes a hardware-reduced FADT as a sign of
	 * EFI firmware and goes to the EFI runtime, which is not there,
	 * then to the BIOS reset vector, which is zeroes here — a spin
	 * until the deadline, or a triple fault, never our register.
	 * The token makes the register the way, and a reboot exit 4.
	 *
	 * panic=-1: a kernel that panics restarts at once instead of
	 * looping until the -t deadline reads as a clean stop; once its
	 * reboot subsystem is up the restart is the register, exit 4,
	 * the same distinct end a deliberate reboot gets; a panic before
	 * that ends at the deadline or a triple fault instead.  The
	 * reset-register-to-exit-4 contract itself is proven by the
	 * skeleton leg in test_kernel, and a Linux guest's by the window
	 * test, whose compositor is made to die.
	 */
	/*
	 * The user the guest's userland runs as, the session_uid the
	 * launcher was given; a guest that hears none runs its userland
	 * as nobody, never root.
	 */
	usrarg[0] = '\0';
	if (user != NULL && snprintf(usrarg, sizeof(usrarg),
	    " swm_user=%s:%u:%u", user->name, (unsigned)user->uid,
	    (unsigned)user->gid) >= (int)sizeof(usrarg))
		errx(VMM_EXIT_FAILURE, "user cmdline too long");
	/*
	 * The share, when the machine has one: swm_share=<gid> names the
	 * shared group the guest adds to the user, so the setgid share
	 * directory is writable.  The guest mounts the virtio-fs tag only
	 * where it is told the device exists, so a VM without a share
	 * attempts no mount and a real mount failure is loud rather than
	 * mistaken for "no share".  swm_share_peers=, the share's sessions
	 * (-S), so the guest names their files.
	 */
	sharearg[0] = '\0';
	if (share >= 0 && snprintf(sharearg, sizeof(sharearg),
	    " swm_share=%u%s%s", share_gid, peers != NULL ?
	    " swm_share_peers=" : "", peers != NULL ? peers : "") >=
	    (int)sizeof(sharearg))
		errx(VMM_EXIT_FAILURE, "share cmdline too long");
	/*
	 * A nat or switch guest's static network, pre-formatted by the
	 * launcher as the kernel's ip= value (client::gw:netmask:::off).
	 * The kernel's IP autoconfig brings eth0 up at boot -- no guest
	 * userland needed.
	 */
	iparg[0] = '\0';
	if (ipcfg != NULL && ipcfg[0] != '\0' &&
	    snprintf(iparg, sizeof(iparg), " ip=%s", ipcfg) >=
	    (int)sizeof(iparg))
		errx(VMM_EXIT_FAILURE, "ip cmdline too long");
	/*
	 * The clients' resolver the operator named (-D), printed from
	 * the parsed address, never the string it came as.
	 */
	dnsarg[0] = '\0';
	if (dns != 0) {
		in.s_addr = htonl(dns);
		if (inet_ntop(AF_INET, &in, a, sizeof(a)) == NULL ||
		    snprintf(dnsarg, sizeof(dnsarg), " " NET_DNS_KEY "%s", a) >=
		    (int)sizeof(dnsarg))
			errx(VMM_EXIT_FAILURE, "dns cmdline too long");
	}
	/*
	 * The net VM's time servers the operator named (-P), printed
	 * the same way, from the parsed addresses.
	 */
	ntparg[0] = '\0';
	for (i = 0; i < nntp; i++) {
		in.s_addr = htonl(ntp[i]);
		n = (int)strlen(ntparg);
		if (inet_ntop(AF_INET, &in, a, sizeof(a)) == NULL ||
		    snprintf(ntparg + n, sizeof(ntparg) - (size_t)n, "%s%s",
		    i == 0 ? " " NET_NTP_KEY : ",", a) >=
		    (int)(sizeof(ntparg) - (size_t)n))
			errx(VMM_EXIT_FAILURE, "ntp cmdline too long");
	}
	/*
	 * The tree's signed blob (hvc) has its console on hvc0, the
	 * virtio console's second port (virtio_console.c): sixteen bytes
	 * a notify exit, where the UART's console takes two port exits a
	 * byte.  Lines printed before its driver probes are printed once
	 * it is up, and it is up before /init runs (kernel/patches/0006:
	 * the probe waits for the console port, so /init has hvc0 as its
	 * stdout); a panic before then prints nothing, and panic=-1
	 * still ends the VM, even with another vcpu inside the driver's
	 * send (kernel/patches/0004).  Any other kernel, a config's own,
	 * keeps ttyS0: its driver may be a module, with no console until
	 * our agent inserts it, and lack kernel/patches/0003, so the
	 * lines before would be lost; on the UART it boots as it always
	 * has.  The choice is the kernel's provenance alone, never a
	 * file's name or the options that carried it.  The UART and the
	 * device stay either way.
	 *
	 * The trunk's guest is told its role, and only -T tells it (the
	 * agent sets up one VLAN a port, kernel/fb_cmdline.c); it has no
	 * userland to debug, so its boot prints only warnings and worse
	 * (quiet; its dmesg keeps the rest).  Its clock is
	 * kvm-clock: ptp_kvm's cross-timestamp, dom0's clock beside
	 * its own, is had on no other, and an invariant TSC makes the
	 * guest pick tsc.  Its rootfs, a tmpfs the kernel caps at half of
	 * RAM, holds the whole of its 128 MiB: the initramfs unpacked into it
	 * is 40 MiB against a cap of ~44, and nothing writes there after; an
	 * agent that outgrows RAM should fail as out of memory, not at an
	 * arbitrary half.
	 *
	 * The gfx VM is told its role the same way, and only -W tells it;
	 * none of the words above but the console's goes beside it.  The
	 * disk VM is told its role by -x alone, its user's word beside it.
	 * swm_gpu=compute (-U, with the whole GPU): the guest inserts
	 * nvidia-uvm and makes its nodes.
	 */
	n = snprintf(buf, len,
	    "console=%s panic=-1 reboot=acpi%s%s%s%s%s%s%s%s%s%s%s%s",
	    hvc ? "hvc0" : "ttyS0", fbarg, usrarg, sharearg, iparg, trunk ?
	    " quiet clocksource=kvm-clock initramfs_options=size=100% "
	    NET_ROLE_KEY NET_ROLE_TRUNK_WORD :
	    "", gfx ? " " GFX_ROLE_KEY GFX_ROLE_TRUNK_WORD : "",
	    dev ? " " DEV_ROLE_KEY DEV_ROLE_USB_WORD : "",
	    dsk ? " " DISK_ROLE_KEY DISK_ROLE_FUSE_WORD : "", dnsarg,
	    ntparg, devlink ? " " NET_DEVVM_KEY NET_DEVVM_WORD : "",
	    compute ? " swm_gpu=compute" : "");
	if (n < 0 || n >= (int)len)
		errx(VMM_EXIT_FAILURE, "cmdline too long");
}

int
main(int argc, char **argv)
{
	struct sigaction	 sa;
	struct vm		 vm;
	char			 root[PATH_MAX], blob[PATH_MAX];
	char			 cmdline[CMDLINE_MAX];
	/* fbkiMRE, sn, TL or W, Q, H, C, -V's, and -Y's three a slot */
	struct fdopt		 fds[13 + VFIO_GROUP_MAX + 3 * VGPU_DEVS];
	char			 hash[SHA256_HEX];
	const char		*flavor = NULL, *dopt = NULL, *expect;
	struct guest_user	 guser, *user = NULL;
	const char		*kexp = NULL, *iexp = NULL;
	uint64_t		 ram = VMM_RAM_SIZE;
	unsigned		 devs;
	uint32_t		 share_gid = 0;
	const char		*peers = NULL;
	int			 ch, rv, tmo = 0, bus = -1, disk = -1;
	int			 rodisk = -1, fb, nfd;
	int			 kvm = -1, ncpu = 1;
	int			 kernel = -1, initrd = -1, share = -1, as_is;
	int			 signed_blob = 0; /* -B: -k is the tree's */
	int			 net = -1, ctl = -1;
	int			 wct = -1;	/* -W: the gfx VM's control */
	int			 qz = -1;	/* -Q: the quiesce's socket */
	int			 hot = -1;	/* -H: the hot-plug slot's */
	int			 fuse = -1;	/* -x: the disk VM's /dev/fuse */
	const char		*netip = NULL;
	const char		*gpath = NULL;	/* -G: the GPU device's path */
	int			 gfx = -1;	/* -R: its socket to vmm-gfx */
	int			 efd = -1;	/* -E: the end pipe */
	int			 g3d;		/* -G names a 3D path */
	int			 gs[VGPU_DEVS], ng;	/* -R's, 3D paths */
	/* -Y: the gfx VM's slots' devices, ny of them */
	int			 yrfd[VGPU_DEVS], yffd[VGPU_DEVS];
	int			 yefd[VGPU_DEVS], ny = 0;
	int			 i;
	int			 vfc = -1;	/* -C: the VFIO container */
	int			 vfg[VFIO_GROUP_MAX];	/* -V: the groups */
	int			 nvfg = 0;
	int			 compute = 0;	/* -U: and for computing */
	int			 devvm = 0;	/* -O: the device VM */
	int			 devlink = 0;	/* -L: dev.vm's link */
	int			 place = 0;	/* -p: ttvm */
	const char		*vfa = NULL;	/* -A: its functions */
	int			 vfd[VFIO_FN_MAX], nvfd = 0;
	const char		*why;
	struct in_addr		 dns = { 0 };
	uint32_t		 ntp[NET_NTP_MAX];
	int			 nntp = 0;
	const char		*np;

	/*
	 * One write(2) per log line; see bin/swm-wl/main.c for why.  stderr
	 * is set up so stdio never lazily allocates a buffer after the
	 * seccomp filter is up -- the allocation fstats and ioctls the
	 * descriptor, which the filter refuses.  It gets an explicit buffer
	 * here and its buffering is not touched again once the guest runs.
	 *
	 * The guest's serial is one write(2) per line for the same reason,
	 * and it is not optional: a port write is one byte, and when two
	 * VMMs share our stdout -- which they do whenever a compositor runs
	 * more than one VM session -- their guests' lines would interleave
	 * a byte at a time.  serial.c holds a line and writes it whole, on
	 * stdout's descriptor, with no stdio buffer (serial_start).
	 */
	static char		logbuf[BUFSIZ];

	/*
	 * No other process of our uid reads our memory or our descriptors
	 * (ptrace, /proc/<pid>/mem, pidfd_getfd), from the first instant:
	 * the exec left us dumpable, and the trunk holds every port.
	 */
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
		err(VMM_EXIT_FAILURE, "PR_SET_DUMPABLE");
	/*
	 * Exec'd by descriptor (the launcher's execveat), a kernel before
	 * 6.14 names us "N", the descriptor's number: say who we are.
	 */
	(void)prctl(PR_SET_NAME, "swm-vmm", 0, 0, 0);
	(void)setvbuf(stderr, logbuf, _IOLBF, sizeof(logbuf));
	serial_start();
	/*
	 * The guest's serial console rides our stdout, and the verifier
	 * reads the index from a pipe we write.  A reader that went away
	 * must not end the VMM by SIGPIPE, at a moment the guest or a
	 * child chooses, with none of the exit codes above; the write
	 * fails with EPIPE instead and is answered as a failure of its
	 * own.
	 */
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(VMM_EXIT_FAILURE, "signal");

	for (i = 0; i < VGPU_DEVS; i++)
		yrfd[i] = yffd[i] = yefd[i] = -1;
	while ((ch = getopt(argc, argv,
	    "A:Bb:C:c:D:d:E:F:f:G:g:H:I:i:K:k:LM:m:N:n:OP:pQ:R:r:S:s:T:t:"
	    "Uu:V:W:Y:x:"))
	    != -1) {
		switch (ch) {
		case 'A':
			if ((why = vfio_addrs(optarg)) != NULL)
				errx(VMM_EXIT_FAILURE, "-A %s: %s", optarg,
				    why);
			vfa = optarg;
			break;
		case 'C':
			vfc = parse_num(optarg, 0, "C");
			break;
		case 'V':
			if (nvfg == VFIO_GROUP_MAX)
				errx(VMM_EXIT_FAILURE, "-V: more than %d groups",
				    VFIO_GROUP_MAX);
			vfg[nvfg++] = parse_num(optarg, 0, "V");
			break;
		case 'U':
			compute = 1;
			break;
		case 'L':
			devlink = 1;
			break;
		case 'O':
			devvm = 1;
			break;
		case 'D':
			if (inet_pton(AF_INET, optarg, &dns) != 1 ||
			    dns.s_addr == 0)
				errx(VMM_EXIT_FAILURE, "-D %s: not an address",
				    optarg);
			break;
		case 'P':
			/*
			 * Read as the guest reads swm_ntp= (cmdline_quad, each
			 * part decimal), not by inet_pton as -D: the monitor
			 * sends only what inet_ntop wrote, and it is printed
			 * again from the parsed addresses.
			 */
			np = optarg;
			if ((nntp = net_ntp_quads(&np, ntp)) == -1 ||
			    *np != '\0')
				errx(VMM_EXIT_FAILURE, "-P %s: not 1 to %d "
				    "time servers", optarg, NET_NTP_MAX);
			break;
		case 'B':
			signed_blob = 1;
			break;
		case 'b':
			disk = parse_num(optarg, 0, "b");
			break;
		case 'p':
			place = 1;
			break;
		case 'r':
			rodisk = parse_num(optarg, 0, "r");
			break;
		case 'M':
			kvm = parse_num(optarg, 0, "M");
			break;
		case 'c':
			ncpu = parse_num(optarg, 1, "c");
			if (ncpu > VMM_NVCPU_MAX)
				errx(VMM_EXIT_FAILURE,
				    "-c %d: at most %d vcpus", ncpu,
				    VMM_NVCPU_MAX);
			break;
		case 'm':
			ram = parse_bytes(optarg, "m");
			break;
		case 'n':
			net = parse_num(optarg, 0, "n");
			break;
		case 'N':
			netip = optarg;		/* the kernel ip= value */
			break;
		case 's':
			share = parse_num(optarg, 0, "s");
			break;
		case 'G':
			gpath = optarg;
			break;
		case 'R':
			gfx = parse_num(optarg, 0, "R");
			break;
		case 'E':
			efd = parse_num(optarg, 0, "E");
			break;
		case 'g':
			share_gid = (uint32_t)parse_num(optarg, 0, "g");
			break;
		case 'S':
			/* The share's sessions, as the guest takes them. */
			if (!session_peers_ok(optarg))
				errx(VMM_EXIT_FAILURE, "-S %s: not the share's "
				    "sessions", optarg);
			peers = optarg;
			break;
		case 'd':
			dopt = optarg;
			break;
		case 'F':
			flavor = optarg;
			break;
		case 'f':
			bus = parse_num(optarg, 0, "f");
			break;
		case 'I':
			iexp = parse_hex(optarg, "I");
			break;
		case 'i':
			initrd = parse_num(optarg, 0, "i");
			break;
		case 'K':
			kexp = parse_hex(optarg, "K");
			break;
		case 'k':
			kernel = parse_num(optarg, 0, "k");
			break;
		case 'T':
			ctl = parse_num(optarg, 0, "T");
			break;
		case 'W':
			wct = parse_num(optarg, 0, "W");
			break;
		case 'Q':
			qz = parse_num(optarg, 0, "Q");
			break;
		case 'H':
			hot = parse_num(optarg, 0, "H");
			break;
		case 'x':
			fuse = parse_num(optarg, 0, "x");
			break;
		case 'Y':
			parse_slotdev(optarg, yrfd, yffd, yefd);
			ny++;
			break;
		case 't':
			tmo = parse_num(optarg, 0, "t");
			break;
		case 'u':
			parse_user(optarg, "u", &guser);
			user = &guser;
			break;
		default:
			errx(VMM_EXIT_FAILURE, "usage: swm-vmm [-d blobdir]"
			    " [-F flavor] [-k fd [-B] [-K sha256]"
			    " [-i fd [-I sha256]]]"
			    " [-t seconds] [-b fd | -r fd] [-p [-r fd]] [-M fd]"
			    " [-m bytes]"
			    " [-c vcpus] [-G path [-R fd [-E fd]]]"
			    " [-u name:uid:gid]"
			    " [-C fd -V fd [-V fd ...] -A addr[,addr...] [-U]]"
			    " [[-f fd] [-s fd -g gid [-S peers]] [-n fd [-N ip]]"
			    " [-Q fd [-H fd]] |"
			    " -x fd -u name:uid:gid -Q fd -H fd |"
			    " -T fd [-D resolver] [-P servers] [-L] |"
			    " -W fd [-Y n:fd:fd:fd ...] |"
			    " -O -C fd -V fd [-V fd ...] -A addr[,addr...]"
			    " [-f fd] [-n fd]]");
		}
	}
	/* One kernel: the verified blob, or a file taken as it is. */
	if (kernel >= 0 && (dopt != NULL || flavor != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-k takes no -d or -F: the file is the kernel");
	/* Without -k we resolve the blob ourselves: nothing to say. */
	if (signed_blob && kernel < 0)
		errx(VMM_EXIT_FAILURE,
		    "-B needs -k: it says what the -k file is");
	if (initrd >= 0 && kernel < 0)
		errx(VMM_EXIT_FAILURE,
		    "-i needs -k: an initramfs rides on a kernel");
	/* A digest is a promise about a file the launcher opened. */
	if (kexp != NULL && kernel < 0)
		errx(VMM_EXIT_FAILURE,
		    "-K needs -k: the blob's digest is the index's");
	if (iexp != NULL && initrd < 0)
		errx(VMM_EXIT_FAILURE,
		    "-I needs -i: there is no initramfs to hold it to");
	/* A share and its group go together: the guest joins the group. */
	if ((share >= 0) != (share_gid != 0))
		errx(VMM_EXIT_FAILURE,
		    "-s and -g go together: a share names the group to join");
	if (peers != NULL && share < 0)
		errx(VMM_EXIT_FAILURE,
		    "-S needs -s: no share, no sessions in it");
	/* Which path takes it is the device's to say (vgpu_start). */
	if (gfx >= 0 && gpath == NULL)
		errx(VMM_EXIT_FAILURE,
		    "-R needs -G: the socket is the GPU device's");
	if (efd >= 0 && gfx < 0)
		errx(VMM_EXIT_FAILURE,
		    "-E needs -R: the end pipe is a 3D path's");
	g3d = gpath != NULL && strcmp(gpath, "none") != 0;
	/*
	 * The trunk is the net device and has no share; its bus takes no
	 * descriptor, and its stdio is no socket, as its filter lets
	 * sendmsg through.
	 */
	if (ctl >= 0 && (net >= 0 || netip != NULL || share >= 0))
		errx(VMM_EXIT_FAILURE, "-T takes no -n, -N or -s");
	/* The net VM's clients' resolver and its time servers. */
	if (dns.s_addr != 0 && ctl < 0)
		errx(VMM_EXIT_FAILURE,
		    "-D needs -T: the resolver is the net VM's clients'");
	if (devlink && ctl < 0)
		errx(VMM_EXIT_FAILURE,
		    "-L needs -T: dev.vm's link is the net VM's");
	if (nntp > 0 && ctl < 0)
		errx(VMM_EXIT_FAILURE,
		    "-P needs -T: the time servers are the net VM's");
	/*
	 * Whole devices: the container, the groups and the functions
	 * together, on a plain VM or the trunk -- no host-visible region (no
	 * 3D path).
	 */
	if ((vfc >= 0 || nvfg > 0 || vfa != NULL) &&
	    (vfc < 0 || nvfg == 0 || vfa == NULL))
		errx(VMM_EXIT_FAILURE,
		    "-C, -V and -A go together: a container, a group, its "
		    "functions");
	if (compute && nvfg == 0)
		errx(VMM_EXIT_FAILURE, "-U needs the GPU: -C, -V and -A");
	/*
	 * No GPU device at all beside a whole GPU, -G none too: the guest
	 * copies its frames into the window itself, and a 3D path would
	 * want a host-visible region.
	 */
	if (nvfg > 0 && gpath != NULL)
		errx(VMM_EXIT_FAILURE,
		    "-V takes no -G: a VM with a whole GPU has no virtio-gpu "
		    "device");
	/*
	 * ttvm: a bus, the place's disk or network, and the point read-only;
	 * nothing of a screen, a share, a GPU or a user.  Without -p the
	 * read-only disk is a disposable's root, its only disk.
	 */
	if (rodisk >= 0 && !place && (disk >= 0 || hot >= 0))
		errx(VMM_EXIT_FAILURE,
		    "-r takes no -b or -H without -p: it is the root");
	if (place && bus < 0)
		errx(VMM_EXIT_FAILURE, "-p needs -f: ttvm's bus");
	if (place && (gpath != NULL || ctl >= 0 || wct >= 0 || share >= 0 ||
	    nvfg > 0 || vfc >= 0 || vfa != NULL || user != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-p takes no -G, -T, -W, -s, -V, -C, -A or -u: the backup "
		    "VM has no screen, share, GPU or user");
	if (qz >= 0 && (place || ctl >= 0 || wct >= 0 ||
	    (disk < 0 && fuse < 0)))
		errx(VMM_EXIT_FAILURE,
		    "-Q needs -b or -x and takes no -p, -T or -W: a session "
		    "VM's disk, or a disk VM's, alone is quiesced");
	if (hot >= 0 && qz < 0)
		errx(VMM_EXIT_FAILURE,
		    "-H needs -Q: a hot-plug disk is let go through PID 1");
	/*
	 * A disk VM's: its bus is /dev/fuse, its one disk the hot-plug one,
	 * served as its user's.  Nothing else.
	 */
	if (fuse >= 0 && (bus >= 0 || disk >= 0 || rodisk >= 0 || place ||
	    ctl >= 0 || wct >= 0 || devvm))
		errx(VMM_EXIT_FAILURE,
		    "-x takes no -f, -b, -r, -p, -T, -W or -O: the disk VM's "
		    "bus is /dev/fuse and its disk the hot-plug one");
	if (fuse >= 0 && (gpath != NULL || gfx >= 0 || efd >= 0 ||
	    compute || net >= 0 || netip != NULL || share >= 0 ||
	    share_gid != 0 || peers != NULL || nvfg > 0 || vfc >= 0 ||
	    vfa != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-x takes no -G, -R, -E, -U, -n, -N, -s, -g, -S, -V, -C or "
		    "-A: the disk VM has no screen, network, share or device");
	if (fuse >= 0 && (user == NULL || hot < 0))
		errx(VMM_EXIT_FAILURE,
		    "-x needs -u and -H: the disk's user, and the disk");
	/* The gfx VM's: one refusal a group, each with its line. */
	if (wct >= 0 && ctl >= 0)
		errx(VMM_EXIT_FAILURE,
		    "-W takes no -T: the gfx VM is not the net VM");
	if (wct >= 0 && (gpath != NULL || gfx >= 0 || efd >= 0))
		errx(VMM_EXIT_FAILURE,
		    "-W takes no -G, -R or -E: the gfx VM's GPU devices are "
		    "-Y's");
	if (wct >= 0 && (net >= 0 || netip != NULL ||
	    share >= 0 || share_gid != 0 || peers != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-W takes no -n, -N, -s, -g or -S: the gfx VM has no "
		    "network and no share");
	if (wct >= 0 && (vfc >= 0 || nvfg > 0 || vfa != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-W takes no -V, -C or -A: the gfx VM has no whole GPU");
	if (wct >= 0 && (disk >= 0 || rodisk >= 0))
		errx(VMM_EXIT_FAILURE,
		    "-W takes no -b or -r: the gfx VM's image is signed and "
		    "fixed");
	if (wct >= 0 && user != NULL)
		errx(VMM_EXIT_FAILURE,
		    "-W takes no -u: the gfx VM runs no user's programs");
	/* dev.vm's: its groups, a bus, no more. */
	if (devvm && (ctl >= 0 || wct >= 0 || place))
		errx(VMM_EXIT_FAILURE,
		    "-O takes no -T, -W or -p: the device VM is none of them");
	if (devvm && (gpath != NULL || gfx >= 0 || efd >= 0 || compute))
		errx(VMM_EXIT_FAILURE,
		    "-O takes no -G, -R, -E or -U: the device VM has no GPU");
	if (devvm && (netip != NULL || share >= 0 || share_gid != 0 ||
	    peers != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-O takes no -N, -s, -g or -S: the device VM's port has no "
		    "address, and it has no share");
	if (devvm && (disk >= 0 || user != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-O takes no -b or -u: the device VM's image is signed and "
		    "runs no user's programs");
	if (devvm && nvfg == 0)
		errx(VMM_EXIT_FAILURE,
		    "-O needs -V: the device VM's devices are its groups");
	if (ny > 0 && wct < 0)
		errx(VMM_EXIT_FAILURE,
		    "-Y needs -W: the slots' devices are the gfx VM's");
	if (ny > 0 && ny != VGPU_DEVS)
		errx(VMM_EXIT_FAILURE,
		    "-Y: %d slots of %d; every slot or none", ny, VGPU_DEVS);
	if (ctl >= 0 || wct >= 0)
		stdio_no_socket(ctl >= 0 ? "T" : "W");
	if ((ctl >= 0 || wct >= 0) && bus >= 0)
		bus_takes_no_rights(bus);
	/*
	 * vkr's ring waits run inside the gfx VM as guest timers: each
	 * ends on a vcpu thread's halt exit, which the slack would delay.
	 * Set before the first thread, which inherits it.
	 */
	if (wct >= 0 && prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0) != 0)
		err(VMM_EXIT_FAILURE, "PR_SET_TIMERSLACK");
	if (flavor == NULL)
		flavor = ctl >= 0 ? "netvm" : wct >= 0 ? "gfxvm" :
		    place ? "ttvm" : devvm ? "devvm" : "guest-std";
	as_is = kernel >= 0;

	/* Every descriptor option, before anything is opened. */
	nfd = 0;
	if (bus >= 0)
		fd_option(&fds[nfd++], bus, "f", -1);
	if (disk >= 0)
		fd_option(&fds[nfd++], disk, "b", -1);
	if (rodisk >= 0)
		fd_option(&fds[nfd++], rodisk, "r", O_RDONLY);
	if (kernel >= 0)
		fd_option(&fds[nfd++], kernel, "k", O_RDONLY);
	if (initrd >= 0)
		fd_option(&fds[nfd++], initrd, "i", O_RDONLY);
	if (share >= 0)
		fd_option(&fds[nfd++], share, "s", -1);
	if (net >= 0)
		fd_option(&fds[nfd++], net, "n", -1);
	if (ctl >= 0)
		fd_option(&fds[nfd++], ctl, "T", -1);
	if (hot >= 0)
		fd_option(&fds[nfd++], hot, "H", -1);
	if (fuse >= 0)
		fd_option(&fds[nfd++], fuse, "x", -1);
	if (wct >= 0)
		fd_option(&fds[nfd++], wct, "W", -1);
	if (gfx >= 0)
		fd_option(&fds[nfd++], gfx, "R", O_RDWR);
	/* What each is, vfio_start asks of it: the VMM has no /dev. */
	if (vfc >= 0)
		fd_option(&fds[nfd++], vfc, "C", O_RDWR);
	for (i = 0; i < nvfg; i++)
		fd_option(&fds[nfd++], vfg[i], "V", O_RDWR);
	/* The end pipe's write end: nothing but a pipe, the VMM's to close. */
	if (efd >= 0) {
		fd_option(&fds[nfd], efd, "E", O_WRONLY);
		if (!S_ISFIFO(fds[nfd].st.st_mode))
			errx(VMM_EXIT_FAILURE, "-E %d: not a pipe", efd);
		nfd++;
	}
	/* Each slot's: its socket, its frame channel, its end pipe. */
	for (i = 0; i < ny; i++) {
		fd_option(&fds[nfd++], yrfd[i], "Y", O_RDWR);
		fd_option(&fds[nfd++], yffd[i], "Y", O_RDWR);
		fd_option(&fds[nfd], yefd[i], "Y", O_WRONLY);
		if (!S_ISFIFO(fds[nfd].st.st_mode))
			errx(VMM_EXIT_FAILURE, "-Y %d: %d is not a pipe",
			    i + 1, yefd[i]);
		nfd++;
	}
	/*
	 * /dev/kvm, opened by the launcher: under the monitor the VMM's root
	 * has no /dev.  The kvm device and nothing else, read-write.
	 */
	if (kvm >= 0) {
		fd_option(&fds[nfd], kvm, "M", O_RDWR);
		if (!S_ISCHR(fds[nfd].st.st_mode) ||
		    major(fds[nfd].st.st_rdev) != MISC_MAJOR ||
		    minor(fds[nfd].st.st_rdev) != KVM_MINOR)
			errx(VMM_EXIT_FAILURE, "-M %d: not /dev/kvm", kvm);
		nfd++;
	}
	fd_distinct(fds, nfd);

	/*
	 * Standalone, the VMM resolves the blob by name: found under the
	 * repo, whose path is resolved only here, or -d; verified; then
	 * opened once, no larger than the guest's RAM, for the loader,
	 * which takes only descriptors and holds the bytes against the
	 * index's digest.  Launched by the monitor a VM never reaches this
	 * -- the launcher opens the blob and hands it in with -k/-K,
	 * because a VMM flipped to the session uid cannot reach the tree.
	 */
	expect = kexp;
	if (kernel < 0) {
		char	eb[256];
		off_t	n;

		repo_root(root, sizeof(root));
		kernel = kernel_blob_resolve(root, dopt, flavor, (off_t)ram,
		    blob, sizeof(blob), hash, sizeof(hash), &n, eb, sizeof(eb));
		if (kernel < 0)
			errx(VMM_EXIT_FAILURE, "%s", eb);
		expect = hash;
	}
	if (vm_create(&vm, ram, kvm, ncpu, g3d || ny > 0) != 0)
		errx(VMM_EXIT_FAILURE, "vm setup failed");

	/* A disk that is not a disk is refused before the guest exists. */
	/*
	 * ttvm's place disk (-p -b) is read and written O_DIRECT:
	 * dom0 caches none of the place, so the read-back before a publish
	 * and the scrub read the medium, never dom0's copy of what the guest
	 * wrote.
	 */
	if (disk >= 0 && vblk_start(&vm, disk, 0, place) != 0)
		errx(VMM_EXIT_FAILURE, "disk setup failed");
	if (rodisk >= 0 && vblk_start(&vm, rodisk, 1, 0) != 0)
		errx(VMM_EXIT_FAILURE, "read-only disk setup failed");
	if (hot >= 0 && vblk_hot_start(&vm, hot) != 0)
		errx(VMM_EXIT_FAILURE, "hot-plug slot setup failed");

	/* A share that is not a directory is refused the same way. */
	if (share >= 0 && viofs_start(&vm, share, share_gid) != 0)
		errx(VMM_EXIT_FAILURE, "share setup failed");

	/*
	 * The balloon is on unless a GPU is passed through: free page
	 * reporting needs no fd and no config, and lets a cooperative guest
	 * hand back RAM it is not using.  It costs nothing until the guest
	 * reports a page.  A VM with a GPU passed through has none: its RAM
	 * is pinned for the device's DMA, and a page given back under the
	 * pin would stay the device's while the guest's next touch got a new
	 * one.
	 */
	if (nvfg == 0 && vbal_start(&vm) != 0)
		errx(VMM_EXIT_FAILURE, "balloon setup failed");
#if defined(SWM_VMM_PCI_TEST) && !defined(SWM_TEST_BUILD)
#error "SWM_VMM_PCI_TEST puts a device on bus 0: a test build's alone"
#endif
#ifdef SWM_VMM_PCI_TEST
#pragma message "swm-vmm: the PCI test build's device -- never ship"
	/*
	 * The test build's one function on the PCI bus, the entropy device
	 * at 00:01.0 (make vmm VMM_PCI_TEST=1), first, as the bus takes its
	 * functions in slot order; the shipped VMM has no function of its
	 * own on bus 0, and its filter has no route rule (pci_msix).
	 */
	warnx("vmm: the PCI test build's entropy device at 00:01.0");
	if (vrng_start(&vm) != 0)
		errx(VMM_EXIT_FAILURE, "entropy device setup failed");
#endif
	/*
	 * The GPU, set up whole before the tables that will name it and
	 * before the guest exists, its functions on bus 0 at 00:02; the group
	 * and the container closed.
	 */
	if (nvfg > 0 && (rv = vfio_start(&vm, vfc, vfg, nvfg)) != 0)
		exit(rv);

	/*
	 * A tap the launcher opened and routed before it dropped
	 * privilege, or a switch port's client end: refused now if it is
	 * neither, before the guest exists.  Or the trunk's control
	 * socket.  Without one the guest has no network device at all.
	 */
	if (net >= 0 && vnet_start(&vm, net, 0, netip_addr(netip)) != 0)
		errx(VMM_EXIT_FAILURE, "net setup failed");
	if (ctl >= 0 && vnet_start(&vm, ctl, 1, 0) != 0)
		errx(VMM_EXIT_FAILURE, "net setup failed");

	/*
	 * The pixel window is only worth having when somebody is
	 * listening: without a bus there is nobody to hand the
	 * descriptor to, and a guest drawing into memory no one reads
	 * is just a slower way to warm the RAM.
	 */
	/*
	 * On a bus the window is not optional.  The compositor takes the
	 * prologue before it will talk to the guest, so a VMM that could
	 * not make one would stall the launch for the whole handshake
	 * budget and fail anyway.  Fail here, now, with the reason.
	 */
	/*
	 * The trunk's guest, the net VM, is headless: its bus carries the
	 * port plan and no window.  So is the gfx VM, ttvm (-r), whose
	 * bus carries vmm/backup_wire.h's records, and dev.vm (-O).
	 */
	fb = 0;
	if (bus >= 0) {
		/* The first byte on the bus is ours; check it first. */
		if (vcon_check_fd(bus, 0) != 0)
			errx(VMM_EXIT_FAILURE, "wire setup failed");
	}
	if (bus >= 0 && ctl < 0 && wct < 0 && !place && !devvm) {
		if (vm_fb(&vm) != 0 || fb_announce(bus, &vm) != 0)
			errx(VMM_EXIT_FAILURE,
			    "pixel window: refusing to boot a blind guest");
		fb = 1;
	}
	/*
	 * The GPU device, on the path the monitor named: its flushes go to
	 * the window, so a guest with none (the net VM) gets no GPU.  A 3D
	 * path's exchange with vmm-gfx is here too, before the guest exists.
	 */
	if (gpath != NULL && (!fb || vgpu_start(&vm, gpath, gfx, efd) != 0))
		errx(VMM_EXIT_FAILURE, "GPU device setup failed");
	/*
	 * The gfx VM's slots' devices, set up together, before the guest
	 * exists; a slot whose vmm-gfx fails is dead, the rest go on.
	 */
	if (ny > 0 && vgpu_slots_start(&vm, yrfd, yffd, yefd) != 0)
		errx(VMM_EXIT_FAILURE, "GPU device setup failed");
	build_cmdline(cmdline, sizeof(cmdline), fb, share, share_gid, peers,
	    user, netip, ctl >= 0, devlink, wct >= 0, devvm, fuse >= 0,
	    ntohl(dns.s_addr), ntp, nntp, !as_is || signed_blob, compute);
	/* Part of the record: what the guest was told, on our stream. */
	warnx("cmdline: %s", cmdline);
	devs = ACPI_DEV_CONSOLE;	/* hvc0; port 0 is the bus, if any */
	if (disk >= 0)
		devs |= ACPI_DEV_DISK;
	if (rodisk >= 0)
		devs |= ACPI_DEV_RODISK;
	if (hot >= 0)
		devs |= ACPI_DEV_HOTDISK;
	if (share >= 0)
		devs |= ACPI_DEV_FS;
	if (nvfg == 0)
		devs |= ACPI_DEV_BALLOON;	/* unless -V */
	devs |= ACPI_DEV_PCI;		/* bus 0, empty with no function */
	if (net >= 0 || ctl >= 0)
		devs |= ACPI_DEV_NET;
	if (gpath != NULL)
		devs |= ACPI_DEV_GPU;
	if (ny > 0)
		devs |= ACPI_DEV_GPU_SLOTS;
	if (arch_load_kernel(&vm, kernel, initrd, cmdline, devs, expect,
	    iexp) != 0)
		errx(VMM_EXIT_FAILURE, "kernel load failed");
	/* Loaded: nothing needs the files again, so nothing holds them. */
	(void)close(kernel);
	if (initrd >= 0)
		(void)close(initrd);
	if (arch_vcpu_init(&vm) != 0)
		errx(VMM_EXIT_FAILURE, "vcpu setup failed");

	/*
	 * TERM and INT end the guest cleanly; ALRM is the -t deadline.
	 * Installed before the wire exists, so nothing that needs
	 * cleaning up is ever created without its cleanup armed.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stop_handler;
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0 ||
	    sigaction(SIGALRM, &sa, NULL) != 0)
		err(VMM_EXIT_FAILURE, "sigaction");
	/* -Y's frame channels go to the trunk, with the slots' devices. */
	if (ny > 0)
		vcon_frames(yffd, vgpu_slot_ops());
	if (vcon_start(&vm, fuse >= 0 ? fuse : bus, wct, qz, fuse >= 0) != 0)
		errx(VMM_EXIT_FAILURE, "wire setup failed");
	if (tmo > 0)
		(void)alarm((unsigned)tmo);

	if (as_is)
		warnx("booting kernel fd %d%s (%s)", kernel,
		    initrd >= 0 ? " with an initrd" : "",
		    kexp != NULL ? "held to the launcher's digest" :
		    "as it is");
	else
		warnx("booting %s", blob);
	/*
	 * Setup is done and said; from here the VMM serves a guest and
	 * needs nothing more than that takes (seccomp_vmm.c).
	 */
	/*
	 * The vcpus after the first, each on its thread, before the filter
	 * that allows no clone; they wait for the guest's INIT/SIPI.  After
	 * the signal handlers and every device: a vcpu thread may take an
	 * exit the moment the guest starts it.
	 */
	if (vm_vcpus_start(&vm) != 0)
		errx(VMM_EXIT_FAILURE, "vcpu threads failed");
	/*
	 * A 3D path the device serves: the region's address space, last
	 * before the filter, and no socket but -R and -H that takes a
	 * descriptor.
	 * Then the filter, with the map's tail on that path alone, the
	 * route table's with a PCI function that has MSI or MSI-X, and a
	 * GPU's with its device descriptors.
	 */
	if ((ng = vgpu_region(gs)) < 0)
		errx(VMM_EXIT_FAILURE, "GPU device setup failed");
	if (ng > 0)
		sockets_take_none(bus, net);
	if (nvfg > 0)
		nvfd = vfio_fds(vfd, VFIO_FN_MAX);
	if (vmm_seccomp_install(ctl >= 0, wct, hot, gs, ng, pci_msix(), vfd,
	    nvfd) != 0)
		errx(VMM_EXIT_FAILURE, "seccomp setup failed");
	rv = vm_run(&vm);
	vcon_stop();
	vblk_stop();
	viofs_stop();
	vbal_stop();
	vgpu_stop();
	vnet_stop();
	pci_stop();
	vfio_stop();
	/*
	 * The device threads are joined: the verdict is complete.  A
	 * hostile one outranks a failure of ours too.
	 */
	rv = vm_verdict(rv);
	return (rv < 0 ? VMM_EXIT_FAILURE : rv);
}
