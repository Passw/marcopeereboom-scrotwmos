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
 * swmtool vm image build openbsd-8.0 -- an OpenBSD 8.0 base image by its
 * autoinstall, under UEFI (doc/design-byol-vms.md, "Build:
 * openbsd-8.0").
 *
 *   swmtool vm image build openbsd-8.0 [--dir DIR]
 *	SHA256.sig fetched and checked by OpenBSD 8.0's signify key, baked
 *	in; the files vmo_files names fetched, each checked against it.
 *	An ISO of cdbr, cdboot and bsd.rd (cdrtools' mkisofs), BIOS's and
 *	UEFI's (BOOTX64.EFI in a FAT12 image, qemu-img's vvfat): the
 *	console com0.  Then qemu: OVMF (its firmware JSON's) and a vars
 *	copy, a new sparse qcow2, user-mode net alone, the install's
 *	HTTP tree (install.conf, the disklabel template, the sets) served
 *	by guestfwd, the console a pipe.  The install's prompt found, one
 *	"a" answers it; the rest is autoinstall(8).  One prep boot over
 *	ssh, root's key the build's: the seed's script (/etc/rc.local's
 *	each boot; its grow /etc/rc.securelevel's), sshd keys alone,
 *	installurl the CDN; then root's key, this boot's host and IKE
 *	keys, its random seed and the build's resolver (resolvd's lines)
 *	taken out, a halt.
 *	vm_image_seal lays <dir>/openbsd-8.0.qcow2 with .sha256, .log
 *	(the console, both boots) and .yaml.
 */

#include "installer/step.h"
#include "installer/vm.h"
#include "lib/libcompat/rw.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <netinet/in.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VMO_QEMU	"qemu-system-x86_64"
#define VMO_PROMPT_S	300		/* the CD's boot to its prompt */
#define VMO_INSTALL_S	3600		/* the install's */
#define VMO_SSH_S	600		/* the prep boot to sshd */
#define VMO_PREP_S	1800		/* its work, rc's first boot */
#define VMO_HALT_S	120		/* its halt */
#define VMO_JSON_MAX	65536
#define VMO_EOF		"SWMSEED_EOF"	/* the prep's here-document */

/* The firmware's paths, the parent's read. */
struct vmo_fw {
	char	code[VMB_PATH];
	char	vars[VMB_PATH];
};

/* The prep boot's script, root's, by ssh: sh on its stdin. */
static const char	prep_wait[] =
	"set -e\n"
	"# rc's first boot done: rc.firsttime run and gone, KARL's relink\n"
	"i=0\n"
	"while [ -e /etc/rc.firsttime ] || [ -e /etc/rc.firsttime.run ] ||\n"
	"    pgrep -qf reorder_kernel; do\n"
	"\ti=$((i + 1))\n"
	"\t[ $i -lt 1200 ]\n"
	"\tsleep 1\n"
	"done\n"
	"mkdir -p /usr/local/libexec\n";

static const char	prep_tail[] =
	"chmod 0555 /usr/local/libexec/swmseed\n"
	"grep -q '^/usr/local/libexec/swmseed$' /etc/rc.local 2>/dev/null ||\n"
	"    echo /usr/local/libexec/swmseed >> /etc/rc.local\n"
	"grep -q '^/usr/local/libexec/swmseed grow$' /etc/rc.securelevel "
	    "2>/dev/null ||\n"
	"    echo '/usr/local/libexec/swmseed grow' >> /etc/rc.securelevel\n"
	"printf 'PasswordAuthentication no\\nKbdInteractiveAuthentication "
	    "no\\n' >> /etc/ssh/sshd_config\n"
	"printf '%s' '" SSHD_NO_RSA "' >> /etc/ssh/sshd_config\n"
	"printf '%s' '" SSH_NO_RSA "' >> /etc/ssh/ssh_config\n"
	"echo https://cdn.openbsd.org/pub/OpenBSD > /etc/installurl\n"
	"# the build's user net's resolver, resolvd's: no guest's; resolvd\n"
	"# stopped first, so it writes it back no more this boot\n"
	"rcctl stop resolvd >/dev/null 2>&1 || :\n"
	"{ grep -v '# resolvd: ' /etc/resolv.conf || :; } > "
	    "/etc/resolv.conf.new\n"
	"mv -f /etc/resolv.conf.new /etc/resolv.conf\n"
	"# this boot's: root's key, the host's keys, IKE's, the boot's seed\n"
	"rm -f /root/.ssh/authorized_keys /etc/ssh/ssh_host_* "
	    "/etc/random.seed /etc/iked/private/local.key /etc/iked/local.pub "
	    "/etc/isakmpd/private/local.key /etc/isakmpd/local.pub\n"
	"sync\n"
	"# halt -q: no rc shutdown, which would save the random seed again\n"
	"(sleep 5; halt -qp) </dev/null >/dev/null 2>&1 &\n";

/* p made, its parents too, 0755.  0, or -1 said. */
static int
mkdirs(const char *p)
{
	char	b[VMB_PATH], *s;

	if (strlcpy(b, p, sizeof(b)) >= sizeof(b)) {
		warnx("%s: too long", p);
		return (-1);
	}
	for (s = b + 1; ; s++) {
		if (*s != '/' && *s != '\0')
			continue;
		*s = '\0';
		if (mkdir(b, 0755) != 0 && errno != EEXIST) {
			warn("%s", b);
			return (-1);
		}
		if (p[s - b] == '\0')
			return (0);
		*s = '/';
	}
}

/* path's bytes, max at most, into *buf (malloc'd, NUL ended).  0, or -1. */
static int
slurp(const char *path, size_t max, char **buf, size_t *len)
{
	char	*b;
	ssize_t	 r;
	size_t	 n = 0;
	int	 fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("%s", path);
		return (-1);
	}
	if ((b = malloc(max + 1)) == NULL) {
		warn("malloc");
		(void)close(fd);
		return (-1);
	}
	while (n <= max && (r = read(fd, b + n, max + 1 - n)) != 0) {
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			warn("%s", path);
			goto fail;
		}
		n += (size_t)r;
	}
	if (n > max) {
		warnx("%s: over %zu bytes", path, max);
		goto fail;
	}
	(void)close(fd);
	b[n] = '\0';
	*buf = b;
	*len = n;
	return (0);
fail:
	free(b);
	(void)close(fd);
	return (-1);
}

/* argv run, 600 s at most; what said when it fails.  0, or -1. */
static int
tool(const char *what, const char *const argv[])
{
	if (vmb_run(argv, 600) != 0) {
		warnx("%s: failed", what);
		return (-1);
	}
	return (0);
}

/*
 * The fetches: SHA256.sig checked by the key, each of vmo_files fetched
 * into sets and checked by its sum.  0, or -1 said.
 */
static int
fetch_all(const char *w, const char *sets)
{
	char	hex[VMO_NFILES][SHA256_HEX], url[256], p[VMB_PATH];
	char	pub[VMB_PATH], why[512];
	size_t	i;

	step_next("Fetching SHA256.sig");
	if (vmb_fetch(VMO_MIRROR "/SHA256.sig", vmb_at(p, sizeof(p), sets,
	    "SHA256.sig")) != 0 || vmb_put(vmb_at(pub, sizeof(pub), w,
	    "openbsd-80-base.pub"), vmi_openbsd_80_base_pub,
	    vmi_openbsd_80_base_pub_len, 0644) != 0)
		return (-1);
	if (vmo_sums(pub, p, hex, why, sizeof(why)) != 0) {
		warnx("%s", why);
		return (-1);
	}
	for (i = 0; i < VMO_NFILES; i++) {
		(void)snprintf(why, sizeof(why), "Fetching %s", vmo_files[i]);
		step_next("%s", why);
		(void)snprintf(url, sizeof(url), VMO_MIRROR "/%s",
		    vmo_files[i]);
		if (vmb_fetch(url, vmb_at(p, sizeof(p), sets,
		    vmo_files[i])) != 0 || vmb_sum_is(p, hex[i]) != 0)
			return (-1);
	}
	return (0);
}

/* The HTTP tree's own files and the build's root key.  0, or -1 said. */
static int
www(const char *w, const char *sets)
{
	char		 p[VMB_PATH], key[VMB_PATH], *s, *nl;
	const char	*argv[] = { "ssh-keygen", "-q", "-t", "ed25519", "-N",
	    "", "-C", "swm-image-build", "-f", key, NULL };
	size_t		 n;
	int		 rc;

	if ((s = vmo_index()) == NULL) {
		warnx("index.txt: no memory");
		return (-1);
	}
	rc = vmb_put(vmb_at(p, sizeof(p), sets, "index.txt"), s, strlen(s),
	    0644);
	free(s);
	vmb_at(key, sizeof(key), w, "key");
	if (rc != 0 || vmb_put(vmb_at(p, sizeof(p), w, "www/disklabel"),
	    vmo_disklabel, strlen(vmo_disklabel), 0644) != 0 ||
	    tool("ssh-keygen", argv) != 0 ||
	    slurp(vmb_at(p, sizeof(p), w, "key.pub"), 4096, &s, &n) != 0)
		return (-1);
	if ((nl = strchr(s, '\n')) != NULL)
		*nl = '\0';
	nl = vmo_install_conf(s);
	free(s);
	if (nl == NULL) {
		warnx("install.conf: no memory");
		return (-1);
	}
	rc = vmb_put(vmb_at(p, sizeof(p), w, "www/install.conf"), nl,
	    strlen(nl), 0644);
	free(nl);
	return (rc);
}

/*
 * The ISO, w/install.iso: /cdboot, /8.0/amd64/{cdbr,cdboot,bsd.rd},
 * /etc/boot.conf, /efi.img (EFI/BOOT/BOOTX64.EFI, FAT12).  0, or -1.
 */
static int
iso(const char *w, const char *sets)
{
	char		 p[VMB_PATH], q[VMB_PATH], efi[VMB_PATH];
	char		 img[VMB_PATH];
	char		 tree[VMB_PATH], out[VMB_PATH], json[VMB_PATH + 96];
	const char	*cv[] = { "qemu-img", "convert", "-q", "-f", "vvfat",
	    "-O", "raw", json, img, NULL };
	const char	*mk[] = { "mkisofs", "-quiet", "-R", "-l", "-V",
	    "OBSD", "-o", out, "-b", "8.0/amd64/cdbr", "-no-emul-boot",
	    "-boot-load-size", "4", "-c", "boot.catalog",
	    "-eltorito-alt-boot", "-eltorito-platform", "efi", "-b",
	    "efi.img", "-no-emul-boot", tree, NULL };
	size_t		 i;

	if (mkdirs(vmb_at(p, sizeof(p), w, "iso/8.0/amd64")) != 0 ||
	    mkdirs(vmb_at(p, sizeof(p), w, "iso/etc")) != 0 ||
	    mkdirs(vmb_at(p, sizeof(p), w, "efi/EFI/BOOT")) != 0)
		return (-1);
	for (i = 0; i < VMO_NISO; i++)
		if (link(vmb_at(p, sizeof(p), sets, vmo_iso[i][0]),
		    vmb_at(q, sizeof(q), w, vmo_iso[i][1])) != 0) {
			warn("%s", q);
			return (-1);
		}
	if (vmb_put(vmb_at(p, sizeof(p), w, "iso/etc/boot.conf"),
	    vmo_boot_conf, strlen(vmo_boot_conf), 0644) != 0)
		return (-1);
	vmb_at(efi, sizeof(efi), w, "efi");
	vmb_at(img, sizeof(img), w, "iso/efi.img");
	vmb_at(tree, sizeof(tree), w, "iso");
	vmb_at(out, sizeof(out), w, "install.iso");
	(void)snprintf(json, sizeof(json), "json:{\"driver\":\"vvfat\","
	    "\"dir\":\"%s\",\"floppy\":true,\"fat-type\":12}", efi);
	return (tool("qemu-img convert (efi.img)", cv) != 0 ||
	    tool("mkisofs", mk) != 0 ? -1 : 0);
}

/* The install's and the prep boot's: OVMF's code, the run's vars. */
static void
pflash(char code[VMB_PATH + 64], char vars[VMB_PATH + 64],
    const struct vmo_fw *fw, const char *w)
{
	char	p[VMB_PATH];

	(void)snprintf(code, VMB_PATH + 64, "if=pflash,unit=0,format=raw,"
	    "readonly=on,file=%s", fw->code);
	(void)snprintf(vars, VMB_PATH + 64, "if=pflash,unit=1,format=raw,"
	    "file=%s", vmb_at(p, sizeof(p), w, "vars.fd"));
}

/*
 * qemu at pid ended, a build's failure: its TERM now, its KILL
 * VMB_KILL_S on.  vmb_wait's timeout 0 sends neither.
 */
static void
qemu_end(pid_t pid)
{
	int	st;

	(void)kill(pid, SIGTERM);
	(void)vmb_reap(pid, VMO_QEMU, VMB_KILL_S, SIGKILL, 0, &st);
}

/*
 * The install: qemu, its console a pipe, logged to w/console.log; the
 * prompt answered "a" once.  0 when qemu exited 0 and the installer
 * said CONGRATULATIONS; -1 said.
 */
static int
install(const struct vmo_fw *fw, const char *w, const char *self)
{
	struct vmo_match	 m;
	struct pollfd		 pfd;
	char			 code[VMB_PATH + 64], vars[VMB_PATH + 64];
	char			 disk[VMB_PATH + 64], cd[VMB_PATH + 64];
	char			 net[2 * VMB_PATH + 512], p[VMB_PATH];
	char			 buf[4096];
	const char		*argv[] = { VMO_QEMU, "-name",
	    "swm-image-" VMO_NAME, "-machine", "q35,accel=kvm", "-cpu", "host",
	    "-m", "1G", "-smp", "2", "-nodefaults", "-display", "none",
	    "-vga", "none", "-no-reboot", "-drive", code, "-drive", vars,
	    "-drive", disk, "-drive", cd, "-netdev", net, "-device",
	    "virtio-net-pci,netdev=n0", "-chardev", "stdio,id=con,signal=off",
	    "-serial", "chardev:con", NULL };
	time_t			 t0 = time(NULL);
	ssize_t			 r;
	pid_t			 pid;
	char			*s;
	int			 in[2], out[2], log, sent = 0, done = 0, rc, k;

	pflash(code, vars, fw, w);
	(void)snprintf(disk, sizeof(disk), "file=%s,if=virtio,format=qcow2",
	    vmb_at(p, sizeof(p), w, "disk.qcow2"));
	(void)snprintf(cd, sizeof(cd), "file=%s,media=cdrom,readonly=on",
	    vmb_at(p, sizeof(p), w, "install.iso"));
	if ((s = vmo_served()) == NULL) {
		warnx("served: no memory");
		return (-1);
	}
	k = snprintf(net, sizeof(net), "user,id=n0,bootfile=auto_install,"
	    "guestfwd=tcp:10.0.2.2:80-cmd:%s vm image serve %s %s", self,
	    vmb_at(p, sizeof(p), w, "www"), s);
	free(s);
	if (k < 0 || (size_t)k >= sizeof(net)) {
		warnx("netdev: too long");
		return (-1);
	}
	if ((log = open(vmb_at(p, sizeof(p), w, "console.log"), O_WRONLY |
	    O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
		warn("%s", p);
		return (-1);
	}
	if (pipe2(in, O_CLOEXEC) != 0 || pipe2(out, O_CLOEXEC) != 0) {
		warn("pipe");
		(void)close(log);
		return (-1);
	}
	pid = vmb_spawn(argv, in[0], out[1]);
	(void)close(in[0]);
	(void)close(out[1]);
	if (pid < 0) {
		(void)close(in[1]);
		(void)close(out[0]);
		(void)close(log);
		return (-1);
	}
	memset(&m, 0, sizeof(m));
	pfd.fd = out[0];
	pfd.events = POLLIN;
	for (;;) {
		if (vmb_quit)
			break;
		if (!sent && time(NULL) - t0 > VMO_PROMPT_S) {
			warnx("install: no prompt in %d s", VMO_PROMPT_S);
			break;
		}
		if (time(NULL) - t0 > VMO_INSTALL_S) {
			warnx("install: over %d s", VMO_INSTALL_S);
			break;
		}
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		if ((r = read(out[0], buf, sizeof(buf))) < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			warn("console");
			break;
		}
		if (r == 0) {
			done = 1;
			break;
		}
		(void)write_exact(log, buf, (size_t)r, NULL);
		if (!sent && vmo_match(&m, buf, (size_t)r)) {
			if (write_exact(in[1], "a\r", 2, NULL) != 0) {
				warn("console");
				break;
			}
			sent = 1;
		}
	}
	(void)close(in[1]);
	(void)close(out[0]);
	(void)close(log);
	if (!done) {
		qemu_end(pid);
		return (-1);
	}
	if ((rc = vmb_wait(pid, VMO_QEMU, 60)) != 0) {
		warnx(VMO_QEMU ": %s", rc < 0 ? "stopped" : "failed");
		return (-1);
	}
	/* The installer's last word, the console's. */
	{
		char	*b;
		size_t	 n;

		if (slurp(vmb_at(p, sizeof(p), w, "console.log"), 1 << 24, &b,
		    &n) != 0)
			return (-1);
		rc = memmem(b, n, "CONGRATULATIONS!", 16) != NULL ? 0 : -1;
		free(b);
	}
	if (rc != 0)
		warnx("install: not done");
	return (rc);
}

/* Is socket inode ino one of pid's descriptors?  1 or 0. */
static int
has_socket(pid_t pid, unsigned long ino)
{
	struct dirent	*e;
	DIR		*d;
	char		 p[64], want[48], got[48];
	ssize_t		 n;
	int		 has = 0;

	(void)snprintf(want, sizeof(want), "socket:[%lu]", ino);
	(void)snprintf(p, sizeof(p), "/proc/%ld/fd", (long)pid);
	if ((d = opendir(p)) == NULL)
		return (0);
	while (!has && (e = readdir(d)) != NULL) {
		if ((n = readlinkat(dirfd(d), e->d_name, got,
		    sizeof(got) - 1)) < 0)
			continue;
		got[n] = '\0';
		has = strcmp(got, want) == 0;
	}
	(void)closedir(d);
	return (has);
}

/*
 * The port qemu's hostfwd listens on, 127.0.0.1's: hostfwd's port 0, the
 * kernel's pick at qemu's bind, read back from the LISTEN row of
 * /proc/<pid>/net/tcp whose socket is pid's.  A port picked here and
 * bound by qemu after would leave a local user the time between to take
 * it.  It, or -1: not bound yet.
 */
static int
port_of(pid_t pid)
{
	FILE		*f;
	char		 p[64], line[256];
	unsigned int	 addr, port, st;
	unsigned long	 ino;
	int		 found = -1;

	(void)snprintf(p, sizeof(p), "/proc/%ld/net/tcp", (long)pid);
	if ((f = fopen(p, "re")) == NULL)
		return (-1);
	while (found < 0 && fgets(line, sizeof(line), f) != NULL) {
		/* sl local rem st tx:rx tr:when retrnsmt uid timeout inode */
		if (sscanf(line, " %*u: %x:%x %*x:%*x %x %*x:%*x %*x:%*x %*x "
		    "%*u %*u %lu", &addr, &port, &st, &ino) != 4)
			continue;
		/* 0A: LISTEN; the address as the kernel holds it, raw. */
		if (st == 0x0A && addr == htonl(INADDR_LOOPBACK) &&
		    has_socket(pid, ino))
			found = (int)port;
	}
	(void)fclose(f);
	return (found);
}

/* The prep's script, w/prep.sh: the wait, the seed's script, the rest. */
static int
prep_script(const char *path)
{
	FILE	*f;
	int	 fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, 0600)) < 0 || (f = fdopen(fd, "w")) == NULL) {
		warn("%s", path);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	(void)fputs(prep_wait, f);
	(void)fputs("cat > /usr/local/libexec/swmseed <<'" VMO_EOF "'\n", f);
	(void)fwrite(vmi_swmseed_openbsd_sh, 1, vmi_swmseed_openbsd_sh_len, f);
	(void)fputs(VMO_EOF "\n", f);
	(void)fputs(prep_tail, f);
	if (fclose(f) != 0) {
		warn("%s", path);
		return (-1);
	}
	return (0);
}

/*
 * The prep boot: the disk booted, sshd on a port of 127.0.0.1 qemu picks
 * (port_of), the script run as root by ssh, qemu's exit after its halt.
 * 0, or -1 said.
 */
static int
prep(const struct vmo_fw *fw, const char *w)
{
	char		 code[VMB_PATH + 64], vars[VMB_PATH + 64];
	char		 disk[VMB_PATH + 64], con[VMB_PATH + 64];
	char		 key[VMB_PATH], sp[VMB_PATH], ps[12], p[VMB_PATH];
	const char	*argv[] = { VMO_QEMU, "-name", "swm-image-" VMO_NAME,
	    "-machine", "q35,accel=kvm", "-cpu", "host", "-m", "1G", "-smp",
	    "2", "-nodefaults", "-display", "none", "-vga", "none",
	    "-no-reboot", "-drive", code, "-drive", vars, "-drive", disk,
	    "-netdev", "user,id=n0,hostfwd=tcp:127.0.0.1:0-:22",
	    "-device", "virtio-net-pci,netdev=n0", "-device",
	    "virtio-rng-pci", "-chardev", con, "-serial", "chardev:con",
	    NULL };
	/* ssh's own words (the halt's "closed by remote host") not said. */
	const char	*ssh[] = { "sh", "-c",
	    "exec \"$0\" \"$@\" 2>/dev/null", "ssh", "-F", "/dev/null",
	    "-i", key, "-p", ps,
	    "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o",
	    "HostKeyAlgorithms=ssh-ed25519", "-o",
	    "UserKnownHostsFile=/dev/null", "-o", "ConnectTimeout=10", "-o",
	    "LogLevel=QUIET", "root@127.0.0.1", "sh", "-s", NULL };
	time_t		 t0;
	pid_t		 pid, sp_pid;
	int		 port = -1, fd, st, rc = -1;

	if (prep_script(vmb_at(sp, sizeof(sp), w, "prep.sh")) != 0)
		return (-1);
	vmb_at(key, sizeof(key), w, "key");
	pflash(code, vars, fw, w);
	(void)snprintf(disk, sizeof(disk), "file=%s,if=virtio,format=qcow2",
	    vmb_at(p, sizeof(p), w, "disk.qcow2"));
	(void)snprintf(con, sizeof(con), "file,id=con,path=%s,append=on",
	    vmb_at(p, sizeof(p), w, "console.log"));
	if ((pid = vmb_spawn(argv, -1, -1)) < 0)
		return (-1);
	/* sshd up: its port read back, then ssh's true, till VMO_SSH_S. */
	for (t0 = time(NULL); ; ) {
		const char	*t[sizeof(ssh) / sizeof(ssh[0])];

		memcpy(t, ssh, sizeof(ssh));
		/* Its last words, sh -s, true instead. */
		t[sizeof(ssh) / sizeof(ssh[0]) - 3] = "true";
		t[sizeof(ssh) / sizeof(ssh[0]) - 2] = NULL;
		if (vmb_quit || waitpid(pid, &st, WNOHANG) == pid) {
			warnx("prep: %s", vmb_quit ? "stopped" :
			    VMO_QEMU " exited");
			if (!vmb_quit)
				return (-1);
			goto out;
		}
		if (port < 0 && (port = port_of(pid)) >= 0)
			(void)snprintf(ps, sizeof(ps), "%d", port);
		if (port >= 0 && vmb_run(t, 30) == 0)
			break;
		if (time(NULL) - t0 > VMO_SSH_S) {
			warnx("prep: no sshd in %d s", VMO_SSH_S);
			goto out;
		}
		(void)sleep(2);
	}
	if ((fd = open(sp, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("%s", sp);
		goto out;
	}
	sp_pid = vmb_spawn(ssh, fd, -1);
	(void)close(fd);
	if (sp_pid < 0 || vmb_wait(sp_pid, "ssh (prep)", VMO_PREP_S) != 0) {
		warnx("prep: script failed");
		goto out;
	}
	if ((rc = vmb_wait(pid, VMO_QEMU, VMO_HALT_S)) != 0)
		warnx("prep: no halt");
	return (rc == 0 ? 0 : -1);
out:
	qemu_end(pid);
	return (-1);
}

/* The work in w, the child's of vmb_build.  0, or 1 said. */
static int
work(const void *arg, const char *w, const char *self)
{
	const struct vmo_fw	*fw = arg;
	char			 sets[VMB_PATH], p[VMB_PATH], why[64];
	const char		*mk[] = { "qemu-img", "create", "-q", "-f",
	    "qcow2", p, VMO_DISK, NULL };
	const char		*cp[] = { "cp", fw->vars, p, NULL };

	if (mkdirs(vmb_at(sets, sizeof(sets), w, "www/" VMO_SETS)) != 0 ||
	    fetch_all(w, sets) != 0 || www(w, sets) != 0)
		return (1);
	step_next("Making install.iso");
	if (iso(w, sets) != 0)
		return (1);
	vmb_at(p, sizeof(p), w, "disk.qcow2");
	if (tool("qemu-img create", mk) != 0)
		return (1);
	vmb_at(p, sizeof(p), w, "vars.fd");
	if (tool("cp (vars)", cp) != 0 || chmod(p, 0600) != 0)
		return (1);
	(void)snprintf(why, sizeof(why), "Installing %s", VMO_NAME);
	step_next("%s", why);
	if (install(fw, w, self) != 0)
		return (1);
	(void)snprintf(why, sizeof(why), "Preparing %s", VMO_NAME);
	step_next("%s", why);
	return (prep(fw, w) != 0);
}

/* swmtool vm image build openbsd-8.0 [--dir DIR]: argv its options. */
int
vm_image_build_openbsd(int argc, char **argv)
{
	struct vmo_fw	 fw;
	const char	*dir = VM_IMAGES;
	char		*json, *y;
	size_t		 n;
	int		 rc;

	if (argc == 2 && strcmp(argv[0], "--dir") == 0)
		dir = argv[1];
	else if (argc != 0) {
		fprintf(stderr, "usage: swmtool vm image build " VMO_NAME
		    " [--dir DIR]\n");
		return (2);
	}
	if (slurp(VMO_FIRMWARE, VMO_JSON_MAX, &json, &n) != 0)
		return (1);
	rc = vmo_firmware(json, n, fw.code, fw.vars);
	free(json);
	if (rc != 0) {
		warnx(VMO_FIRMWARE ": no executable and nvram-template");
		return (1);
	}
	if ((y = vmo_yaml(fw.code, fw.vars)) == NULL) {
		warnx("yaml: no memory");
		return (1);
	}
	rc = vmb_build(VMO_NAME, dir, 1, work, &fw, y);
	free(y);
	return (rc);
}
