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
 * crashed (a triple fault, or an instruction the emulator cannot
 * handle).  4: the guest asked to reboot, through the reset register
 * the tables name; what it gets is the launcher's decision.  The
 * verdict is the guest's worst deed, not its last: a
 * hostile halt is never lowered, every exit path consults it, and it
 * is asked once more after the device threads are joined.
 *
 * -b is a disk: an open, read-write regular file, presented to the
 * guest as virtio-blk.  The launcher opened it; we never see a path.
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
 * usage: swm-vmm [-d blobdir] [-F flavor]
 *                [-k fd [-K sha256] [-i fd [-I sha256]]]
 *                [-t seconds] [-f fd] [-b fd] [-s fd] [-m bytes]
 *                [-u name:uid:gid]
 */

#include "vmm/vmm.h"
#include "vmm/acpi.h"
#include "vmm/bzimage.h"
#include "lib/libdigest/sha256.h"

#include "lib/libbus/bus_msg.h"
#include "lib/libsession/session_uid.h"
#include "kernel/fb_cmdline.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <ctype.h>
#include <err.h>
#include <sys/stat.h>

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

/*
 * The index, read once into memory.  The verifier checks the
 * signature over exactly these bytes, fed to it on its stdin, and
 * the entry is then parsed from the same bytes, so what was verified
 * is what is parsed, whatever happens to the file afterwards.  An
 * index is a few lines; a file larger than INDEX_MAX is not one.
 */
#define INDEX_MAX	65536

static size_t
read_index(const char *path, char *buf, size_t len)
{
	ssize_t	n;
	size_t	got;
	int	fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		err(VMM_EXIT_FAILURE, "open %s", path);
	for (got = 0; got < len - 1; got += (size_t)n) {
		n = read(fd, buf + got, len - 1 - got);
		if (n < 0)
			err(VMM_EXIT_FAILURE, "read %s", path);
		if (n == 0)
			break;
	}
	(void)close(fd);
	if (got >= len - 1)
		errx(VMM_EXIT_FAILURE, "%s: larger than an index", path);
	buf[got] = '\0';
	return (got);
}

/*
 * The signature check, by the tree's verifier script: the tree's
 * pubkey, signify over the index, and the index's digest of the blob
 * by path, the operator's check.  The index it checks arrives on its
 * stdin, from the buffer we hold.  /bin/sh by path: the VMM execs
 * nothing PATH finds.
 */
static int
verify_blob(const char *root, const char *flavor, const char *dir,
    const char *index, size_t len)
{
	char	script[PATH_MAX];
	ssize_t	n;
	size_t	sent;
	pid_t	pid;
	int	status, p[2];

	if (snprintf(script, sizeof(script),
	    "%s/scripts/kernel-verify.sh", root) >= (int)sizeof(script))
		errx(VMM_EXIT_FAILURE, "repo path too long");
	if (pipe(p) != 0)
		err(VMM_EXIT_FAILURE, "pipe");
	pid = fork();
	if (pid < 0)
		err(VMM_EXIT_FAILURE, "fork");
	if (pid == 0) {
		if (dup2(p[0], 0) < 0)
			_exit(127);
		(void)close(p[0]);
		(void)close(p[1]);
		execl("/bin/sh", "sh", script, flavor, dir, "-", (char *)NULL);
		_exit(127);
	}
	(void)close(p[0]);
	for (sent = 0; sent < len; sent += (size_t)n) {
		n = write(p[1], index + sent, len - sent);
		if (n < 0 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n <= 0)
			break;
	}
	(void)close(p[1]);
	if (waitpid(pid, &status, 0) < 0)
		err(VMM_EXIT_FAILURE, "waitpid");
	if (sent == len && WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return (0);
	return (-1);
}

/*
 * The flavor's entry, from the verified bytes: the blob's name, a
 * plain file name in the blob directory, and its digest, 64 hex
 * digits the loader holds the bytes it maps against.  Anything else
 * in the entry is malformed and refused.
 */
static int
index_blob(const char *index, const char *dir, const char *flavor,
    char *blob, size_t len, char *hash, size_t hlen)
{
	char		 f[64], v[64], h[128], b[256];
	const char	*line, *nl;

	for (line = index; *line != '\0'; line = nl) {
		nl = strchr(line, '\n');
		nl = nl != NULL ? nl + 1 : line + strlen(line);
		if (sscanf(line, "%63s %63s %127s %255s", f, v, h, b) != 4)
			continue;
		if (strcmp(f, flavor) != 0)
			continue;
		if (strlen(h) != SHA256_HEX - 1 ||
		    strspn(h, "0123456789abcdef") != SHA256_HEX - 1 ||
		    strchr(b, '/') != NULL)
			return (-1);
		if (snprintf(blob, len, "%s/%s", dir, b) >= (int)len ||
		    snprintf(hash, hlen, "%s", h) >= (int)hlen)
			return (-1);
		return (0);
	}
	return (-1);
}

/*
 * The blob: the repo's build dir or -d.  The index is read once into
 * memory: the verifier checks the signature over those bytes and the
 * entry is parsed from them, so what was verified is what is parsed.
 * The blob the entry names is opened by path, and the loader holds
 * the bytes it maps against the entry's digest, so a file swapped
 * after the signature check boots nothing.
 */
static void
find_blob(const char *root, const char *dopt, const char *flavor,
    char *blob, size_t len, char *hash, size_t hlen)
{
	static char	index[INDEX_MAX];
	char		dir[PATH_MAX], path[PATH_MAX];
	size_t		n;

	if (dopt != NULL) {
		if (snprintf(dir, sizeof(dir), "%s", dopt) >=
		    (int)sizeof(dir))
			errx(VMM_EXIT_FAILURE, "blobdir path too long");
	} else {
		if (snprintf(dir, sizeof(dir), "%s/build/kernel", root) >=
		    (int)sizeof(dir))
			errx(VMM_EXIT_FAILURE, "repo path too long");
	}
	if (snprintf(path, sizeof(path), "%s/index", dir) >=
	    (int)sizeof(path))
		errx(VMM_EXIT_FAILURE, "blobdir path too long");
	n = read_index(path, index, sizeof(index));
	if (verify_blob(root, flavor, dir, index, n) != 0)
		errx(VMM_EXIT_FAILURE,
		    "%s: verification FAILED, refusing to boot", flavor);
	if (index_blob(index, dir, flavor, blob, len, hash, hlen) != 0)
		errx(VMM_EXIT_FAILURE, "%s: not in the verified index, or its "
		    "entry is malformed", flavor);
}

struct fdopt {
	int		 fd;
	const char	*opt;
	struct stat	 st;
};

/*
 * One descriptor option: above stdio — 0..2 are the guest's console
 * and our log — open, read-only when the option only reads, and
 * close-on-exec so it never reaches the verifier's shell.  What the
 * file is stays the device's or the loader's judgement; this judges
 * only that the number names a file at all, before the VMM's own
 * descriptors could reuse it.
 */
static void
fd_option(struct fdopt *o, int fd, const char *opt, int ro)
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
	if (ro && (fl & O_ACCMODE) != O_RDONLY)
		errx(VMM_EXIT_FAILURE, "-%s %d: not read-only", opt, fd);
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
	struct msghdr		mh;
	struct cmsghdr		*cp;
	struct iovec		iov[2];
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_buf;
	ssize_t			n;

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
	 * A descriptor is a capability, so send one that carries only
	 * the right the compositor needs.  It reads pixels and never
	 * writes them; the memfd is sealed against future writes once
	 * our own mapping, the one the guest draws through, exists
	 * (vm_fb), so this descriptor can neither be mapped writable nor
	 * written by whoever holds it, and no second descriptor has to
	 * be minted by name.
	 */
	cp = CMSG_FIRSTHDR(&mh);
	cp->cmsg_level = SOL_SOCKET;
	cp->cmsg_type = SCM_RIGHTS;
	cp->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cp), &vm->fb_fd, sizeof(int));

	do {
		n = sendmsg(bus, &mh, 0);
	} while (n == -1 && errno == EINTR);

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
build_cmdline(char *buf, size_t len, int fb, int share,
    const struct guest_user *user)
{
	char		fbarg[64];
	char		usrarg[sizeof(" swm_user=") + SESSION_USER_MAX + 32];
	const char	*sharearg;
	int		n;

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
	 * The share, when the machine has one: the guest mounts the
	 * virtio-fs tag only where it is told the device exists, so a VM
	 * without a share attempts no mount and a real mount failure is
	 * loud rather than mistaken for "no share".
	 */
	sharearg = share >= 0 ? " swm_share=1" : "";
	n = snprintf(buf, len, "console=ttyS0 panic=-1 reboot=acpi%s%s%s",
	    fbarg, usrarg, sharearg);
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
	struct fdopt		 fds[5];
	char			 hash[SHA256_HEX];
	const char		*flavor = NULL, *dopt = NULL, *expect;
	struct guest_user	 guser, *user = NULL;
	const char		*kexp = NULL, *iexp = NULL;
	uint64_t		 ram = VMM_RAM_SIZE;
	unsigned		 devs;
	int			 ch, rv, tmo = 0, bus = -1, disk = -1, fb, nfd;
	int			 kernel = -1, initrd = -1, share = -1, as_is;

	/*
	 * One write(2) per log line; see bin/swm-wl/main.c for why.  Both
	 * streams are set up so stdio never lazily allocates a buffer
	 * after the seccomp filter is up — the allocation fstats and
	 * ioctls the descriptor, which the filter refuses.  Both get an
	 * explicit buffer here and neither touches the descriptor's
	 * buffering again once the guest runs.
	 *
	 * The guest's serial is line-buffered for the same reason
	 * stderr is, and it is not optional: a port write is one byte,
	 * so an unbuffered stdout is one write(2) per character, and
	 * when two VMMs share this descriptor — which they do whenever
	 * a compositor runs more than one VM session — their guests'
	 * lines interleave a byte at a time.  Anything reading that
	 * stream for a line then reads neither guest's.  A newline is
	 * the unit a reader wants, so it is the unit written.
	 */
	static char		logbuf[BUFSIZ], serialbuf[BUFSIZ];

	(void)setvbuf(stderr, logbuf, _IOLBF, sizeof(logbuf));
	(void)setvbuf(stdout, serialbuf, _IOLBF, sizeof(serialbuf));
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

	while ((ch = getopt(argc, argv, "b:d:F:f:I:i:K:k:m:s:t:u:")) != -1) {
		switch (ch) {
		case 'b':
			disk = parse_num(optarg, 0, "b");
			break;
		case 'm':
			ram = parse_bytes(optarg, "m");
			break;
		case 's':
			share = parse_num(optarg, 0, "s");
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
		case 't':
			tmo = parse_num(optarg, 0, "t");
			break;
		case 'u':
			parse_user(optarg, "u", &guser);
			user = &guser;
			break;
		default:
			errx(VMM_EXIT_FAILURE, "usage: swm-vmm [-d blobdir]"
			    " [-F flavor] [-k fd [-K sha256] [-i fd [-I sha256]]]"
			    " [-t seconds] [-f fd] [-b fd] [-s fd] [-m bytes]"
			    " [-u name:uid:gid]");
		}
	}
	/* One kernel: the verified blob, or a file taken as it is. */
	if (kernel >= 0 && (dopt != NULL || flavor != NULL))
		errx(VMM_EXIT_FAILURE,
		    "-k takes no -d or -F: the file is the kernel");
	if (initrd >= 0 && kernel < 0)
		errx(VMM_EXIT_FAILURE,
		    "-i needs -k: the blob carries its own initramfs");
	/* A digest is a promise about a file the launcher opened. */
	if (kexp != NULL && kernel < 0)
		errx(VMM_EXIT_FAILURE,
		    "-K needs -k: the blob's digest is the index's");
	if (iexp != NULL && initrd < 0)
		errx(VMM_EXIT_FAILURE,
		    "-I needs -i: there is no initramfs to hold it to");
	if (flavor == NULL)
		flavor = "guest-std";
	as_is = kernel >= 0;

	/* Every descriptor option, before anything is opened. */
	nfd = 0;
	if (bus >= 0)
		fd_option(&fds[nfd++], bus, "f", 0);
	if (disk >= 0)
		fd_option(&fds[nfd++], disk, "b", 0);
	if (kernel >= 0)
		fd_option(&fds[nfd++], kernel, "k", 1);
	if (initrd >= 0)
		fd_option(&fds[nfd++], initrd, "i", 1);
	if (share >= 0)
		fd_option(&fds[nfd++], share, "s", 0);
	fd_distinct(fds, nfd);

	/*
	 * The blob is the one guest file the VMM opens by name: found
	 * under the repo, whose path is resolved only here, or -d;
	 * verified; then opened once for the loader, which takes only
	 * descriptors and holds the bytes against the index's digest.
	 */
	expect = kexp;
	if (kernel < 0) {
		repo_root(root, sizeof(root));
		find_blob(root, dopt, flavor, blob, sizeof(blob), hash,
		    sizeof(hash));
		kernel = open(blob, O_RDONLY | O_CLOEXEC);
		if (kernel < 0)
			err(VMM_EXIT_FAILURE, "open %s", blob);
		expect = hash;
	}
	if (vm_create(&vm, ram) != 0)
		errx(VMM_EXIT_FAILURE, "vm setup failed");

	/* A disk that is not a disk is refused before the guest exists. */
	if (disk >= 0 && vblk_start(&vm, disk) != 0)
		errx(VMM_EXIT_FAILURE, "disk setup failed");

	/* A share that is not a directory is refused the same way. */
	if (share >= 0 && viofs_start(&vm, share) != 0)
		errx(VMM_EXIT_FAILURE, "share setup failed");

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
			errx(VMM_EXIT_FAILURE, "wire setup failed");
		if (vm_fb(&vm) != 0 || fb_announce(bus, &vm) != 0)
			errx(VMM_EXIT_FAILURE,
			    "pixel window: refusing to boot a blind guest");
		fb = 1;
	}
	build_cmdline(cmdline, sizeof(cmdline), fb, share, user);
	/* Part of the record: what the guest was told, on our stream. */
	warnx("cmdline: %s", cmdline);
	devs = 0;
	if (bus >= 0)
		devs |= ACPI_DEV_CONSOLE;
	if (disk >= 0)
		devs |= ACPI_DEV_DISK;
	if (share >= 0)
		devs |= ACPI_DEV_FS;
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
	if (bus >= 0 && vcon_start(&vm, bus) != 0)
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
	if (vmm_seccomp_install() != 0)
		errx(VMM_EXIT_FAILURE, "seccomp setup failed");
	rv = vm_run(&vm);
	vcon_stop();
	vblk_stop();
	viofs_stop();
	/* The device threads are joined: the verdict is complete. */
	if (rv >= 0)
		rv = vm_verdict(rv);
	return (rv < 0 ? VMM_EXIT_FAILURE : rv);
}
