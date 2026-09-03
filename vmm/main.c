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
 * exception: a kernel file trusted as the host is.  Serial console goes to
 * stdout.  -t bounds the guest's wall time (the smoke image powers
 * off itself; a wedged guest must not wedge the harness); TERM and
 * INT end it the same clean way.  -f <fd> is the bus, the launcher's
 * end of a socketpair, the same convention every session daemon is
 * launched with: it is wired to the guest's virtio console, and the
 * peer's hang-up ends the guest.
 *
 * Exit 0: the guest stopped clean — a signal, the peer gone, or the
 * guest powering itself off through ACPI.  1: the VMM failed.  2: the
 * guest lied to a device and was halted as hostile.  3: the guest
 * crashed (a triple fault).
 *
 * -b is a disk: an open, read-write regular file, presented to the
 * guest as virtio-blk.  The launcher opened it; we never see a path.
 *
 * -k boots a kernel file as it is — the host's own vmlinuz, trusted
 * as the host is, with -i the initramfs that carries our agent and
 * the host's modules — in place of the verified blob.  Either way
 * the guest finds its devices through the ACPI tables we write.
 *
 * usage: swm-vmm [-d blobdir] [-F flavor] [-k bzImage [-i initrd]]
 *                [-t seconds] [-f fd] [-b fd]
 */

#include "vmm/vmm.h"
#include "vmm/acpi.h"
#include "vmm/bzimage.h"

#include "lib/libbus/bus_msg.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <err.h>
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
		errx(1, "-%s %s: not a number in [%d, %d]", what, s, min,
		    INT_MAX);
	return ((int)v);
}

static void
repo_root(char *buf, size_t len)
{
	ssize_t	n;
	char	*p;
	int	 i;

	n = readlink("/proc/self/exe", buf, len - 1);
	if (n <= 0)
		errx(1, "cannot resolve own path");
	buf[n] = '\0';
	/* build/vmm/swm-vmm -> repo root. */
	for (i = 0; i < 3; i++) {
		p = strrchr(buf, '/');
		if (p == NULL)
			errx(1, "unexpected binary location");
		*p = '\0';
	}
}

static int
verify_blob(const char *root, const char *flavor, const char *dir)
{
	char	script[PATH_MAX];
	pid_t	pid;
	int	status;

	if (snprintf(script, sizeof(script),
	    "%s/scripts/kernel-verify.sh", root) >= (int)sizeof(script))
		errx(1, "repo path too long");
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		execlp("sh", "sh", script, flavor, dir, (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		err(1, "waitpid");
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return (0);
	return (-1);
}

static int
index_blob(const char *dir, const char *flavor, char *blob, size_t len)
{
	char	path[PATH_MAX], line[512], f[64], v[64], h[128], b[256];
	FILE	*fp;

	if (snprintf(path, sizeof(path), "%s/index", dir) >=
	    (int)sizeof(path))
		return (-1);
	fp = fopen(path, "r");
	if (fp == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (sscanf(line, "%63s %63s %127s %255s", f, v, h, b) != 4)
			continue;
		if (strcmp(f, flavor) == 0) {
			(void)fclose(fp);
			if (snprintf(blob, len, "%s/%s", dir, b) >=
			    (int)len)
				return (-1);
			return (0);
		}
	}
	(void)fclose(fp);
	return (-1);
}

/*
 * The blob: the repo's build dir or -d, and the chain must verify
 * before a byte of it is mapped.
 */
static void
find_blob(const char *root, const char *dopt, const char *flavor,
    char *blob, size_t len)
{
	char	dir[PATH_MAX];

	if (dopt != NULL) {
		if (snprintf(dir, sizeof(dir), "%s", dopt) >=
		    (int)sizeof(dir))
			errx(1, "blobdir path too long");
	} else {
		if (snprintf(dir, sizeof(dir), "%s/build/kernel", root) >=
		    (int)sizeof(dir))
			errx(1, "repo path too long");
	}
	if (verify_blob(root, flavor, dir) != 0)
		errx(1, "%s: verification FAILED, refusing to boot", flavor);
	if (index_blob(dir, flavor, blob, len) != 0)
		errx(1, "%s: not in index", flavor);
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
	struct msghdr		mh;
	struct cmsghdr		*cp;
	struct iovec		iov[2];
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	char			fdpath[32];
	ssize_t			n;
	int			rofd;

	/*
	 * Written out by hand rather than through libbus.  The VMM
	 * links nothing on purpose — it is the process sitting between
	 * a guest and everything else — and pulling in the bus to send
	 * one fixed message would trade that for a saving of twenty
	 * lines.
	 */
	/*
	 * seq is left at zero and means nothing here.  This message is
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

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &body;
	iov[1].iov_len = sizeof(body);

	memset(&mh, 0, sizeof(mh));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	mh.msg_iov = iov;
	mh.msg_iovlen = 2;
	mh.msg_control = cmsg_buf.buf;
	mh.msg_controllen = sizeof(cmsg_buf.buf);

	/*
	 * A descriptor is a capability, so send the smallest one that
	 * does the job.  The compositor reads pixels and never writes
	 * them, and our own descriptor is read-write because the guest
	 * needs it that way — handing that one over would let a
	 * compromised compositor write into memory the guest reads.
	 * Reopening through /proc/self/fd yields the same object with
	 * the lesser right.
	 *
	 * If the reopen fails there is no read-only descriptor to send
	 * and we do not fall back to the writable one: quietly handing
	 * over more authority than intended is worse than no pixels.
	 */
	(void)snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", vm->fb_fd);
	rofd = open(fdpath, O_RDONLY | O_CLOEXEC);
	if (rofd == -1) {
		warn("read-only view of the pixel window");
		return (-1);
	}

	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &rofd, sizeof(int));

	do {
		n = sendmsg(bus, &mh, 0);
	} while (n == -1 && errno == EINTR);
	(void)close(rofd);

	if (n != (ssize_t)(sizeof(hdr) + sizeof(body))) {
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
static void
build_cmdline(char *buf, size_t len, int fb)
{
	char	fbarg[64];
	int	n;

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
	    (unsigned long long)(VMM_FB_SIZE >> 10),
	    (unsigned long long)VMM_FB_BASE) >= (int)sizeof(fbarg))
		errx(1, "fb cmdline too long");

	n = snprintf(buf, len, "console=ttyS0%s", fbarg);
	if (n < 0 || n >= (int)len)
		errx(1, "cmdline too long");
}

int
main(int argc, char **argv)
{
	struct sigaction	 sa;
	struct vm		 vm;
	char			 root[PATH_MAX], blob[PATH_MAX];
	char			 cmdline[CMDLINE_MAX];
	const char		*flavor = NULL;
	const char		*dopt = NULL, *kpath = NULL, *initrd = NULL;
	unsigned		 devs;
	int			 ch, rv, tmo = 0, bus = -1, disk = -1, fb;

	/* One write(2) per log line; see bin/swm-wl/main.c for why. */
	(void)setvbuf(stderr, NULL, _IOLBF, 0);

	while ((ch = getopt(argc, argv, "b:d:F:f:i:k:t:")) != -1) {
		switch (ch) {
		case 'b':
			disk = parse_num(optarg, 0, "b");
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
		case 'i':
			initrd = optarg;
			break;
		case 'k':
			kpath = optarg;
			break;
		case 't':
			tmo = parse_num(optarg, 0, "t");
			break;
		default:
			errx(1, "usage: swm-vmm [-d blobdir] [-F flavor]"
			    " [-k bzImage [-i initrd]] [-t seconds] [-f fd]"
			    " [-b fd]");
		}
	}
	/* One kernel: the verified blob, or a file taken as it is. */
	if (kpath != NULL && (dopt != NULL || flavor != NULL))
		errx(1, "-k takes no -d or -F: the file is the kernel");
	if (initrd != NULL && kpath == NULL)
		errx(1, "-i needs -k: the blob carries its own initramfs");
	if (flavor == NULL)
		flavor = "guest-std";

	/*
	 * Neither fd may leak into the verifier's fork+exec below:
	 * close-on-exec now.  Validation stays the device's job — a bad
	 * fd number is a no-op here and is refused there.
	 */
	if (bus >= 0)
		(void)fcntl(bus, F_SETFD, FD_CLOEXEC);
	if (disk >= 0)
		(void)fcntl(disk, F_SETFD, FD_CLOEXEC);

	repo_root(root, sizeof(root));
	if (kpath != NULL) {
		if (snprintf(blob, sizeof(blob), "%s", kpath) >=
		    (int)sizeof(blob))
			errx(1, "kernel path too long");
	} else {
		find_blob(root, dopt, flavor, blob, sizeof(blob));
	}
	if (vm_create(&vm, VMM_RAM_SIZE) != 0)
		errx(1, "vm setup failed");

	/* A disk that is not a disk is refused before the guest exists. */
	if (disk >= 0 && vblk_start(&vm, disk) != 0)
		errx(1, "disk setup failed");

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
	fb = 0;
	if (bus >= 0) {
		/* The first byte on the bus is ours; check it first. */
		if (vcon_check_fd(bus) != 0)
			errx(1, "wire setup failed");
		if (vm_fb(&vm) != 0 || fb_announce(bus, &vm) != 0)
			errx(1, "pixel window: refusing to boot a blind guest");
		fb = 1;
	}
	build_cmdline(cmdline, sizeof(cmdline), fb);
	devs = 0;
	if (bus >= 0)
		devs |= ACPI_DEV_CONSOLE;
	if (disk >= 0)
		devs |= ACPI_DEV_DISK;
	if (arch_load_kernel(&vm, blob, initrd, cmdline, devs) != 0)
		errx(1, "kernel load failed");
	if (arch_vcpu_init(&vm) != 0)
		errx(1, "vcpu setup failed");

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
		err(1, "sigaction");
	/*
	 * The guest's serial console rides our stdout.  A launcher whose
	 * log reader went away must not let the guest's next byte end
	 * the VMM by SIGPIPE, at a moment the guest chooses, with none
	 * of the exit codes above; the write fails with EPIPE instead
	 * and the byte is lost, as on an unplugged line.
	 */
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "signal");
	if (bus >= 0 && vcon_start(&vm, bus) != 0)
		errx(1, "wire setup failed");
	if (tmo > 0)
		(void)alarm((unsigned)tmo);

	warnx("booting %s%s", blob, kpath != NULL ? " (as it is)" : "");
	rv = vm_run(&vm);
	vcon_stop();
	vblk_stop();
	return (rv < 0 ? 1 : rv);
}
