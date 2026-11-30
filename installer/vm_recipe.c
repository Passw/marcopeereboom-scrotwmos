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
 * swmtool vm image's recipes: one an image name, its OS's version pinned
 * here.  A new version is a new name and a new recipe.
 *
 * fedora-45: Fedora 45's Everything tree, its netinst's pxeboot kernel
 * and initrd, and anaconda's stage2 (images/install.img).  Fedora 45's
 * key is vm_image_fedora/fedora-45.asc (RPM-GPG-KEY-fedora-45-primary,
 * rpm's) and fedora-45.gpg (the same, gpg --dearmor'd, gpgv's): 4F50
 * A611 4CD5 C697 6A7F 1179 655A 4B02 F577 861E, as
 * fedoraproject.org/security lists it.  It signs the release's
 * CHECKSUM, which names the netinst ISO's sha256, pinned here; the
 * kernel's, the initrd's and stage2's are the ones in that ISO, pinned
 * too.  A new release's, the same way: its CHECKSUM checked by gpgv
 * against the key, the netinst fetched and its sha256 the CHECKSUM's,
 * then out of it (isoinfo -R -x) /images/pxeboot/vmlinuz,
 * /images/pxeboot/initrd.img and /images/install.img, each one's
 * sha256sum the pin.  The build fetches the three from the tree's
 * os/images and refuses one not its pin.
 *
 * And the recipe's pieces, no build run (vm_image_fedora.c runs one):
 * the kickstart a recipe gives, the HTTP answer qemu's guestfwd asks for
 * it and stage2, a file's sha256 against its pin, the signed CHECKSUM
 * read through gpgv, and the qemu options the image's OS needs.
 */

#include "installer/vm.h"
#include "lib/libcompat/rw.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const struct vmi_recipe	recipes[] = {
	{
		.name = "fedora-45",
		.release = "45",
		.tree = "https://dl.fedoraproject.org/pub/fedora/linux/"
		    "releases/45/Everything/x86_64",
		.checksum = "iso/Fedora-Everything-45-1.4-x86_64-CHECKSUM",
		.iso = "Fedora-Everything-netinst-x86_64-45-1.4.iso",
		.iso_sha256 = "42abc36792f91575b2f541db19110cc6"
		    "61864819031e57cd5f5c9ec764ebbddf",
		.kernel_sha256 = "3de692df9e8d14d8dc3c0d935ec4c04f"
		    "be9231d8bdc18aeda1b6f0e20c7a1d1c",
		.initrd_sha256 = "10ab651769a6e93ab574306c19af3892"
		    "2d8b0f398f1c49e11b7d2466668215f4",
		.stage2_sha256 = "a72a94cf11bdc03a60db1cc614cb2fb8"
		    "890d8af36e7ea39e91dd5ef3234ff161",
		.keyring = vmi_fedora_45_gpg,
		.keyring_len = &vmi_fedora_45_gpg_len,
		.key_asc = vmi_fedora_45_asc,
		.key_asc_len = &vmi_fedora_45_asc_len,
		.size = "16G"
	}
};

const struct vmi_recipe *
vmi_recipe(const char *name)
{
	size_t	i;

	for (i = 0; i < sizeof(recipes) / sizeof(recipes[0]); i++)
		if (strcmp(recipes[i].name, name) == 0)
			return (&recipes[i]);
	return (NULL);
}

#define VMI_REQ_MAX	4096		/* a request's bytes, headers too */
#define VMI_CHUNK	65536		/* a served file's read */
#define VMI_SUM_MAX	65536		/* a CHECKSUM's signed text */
#define VMI_EOF		"SWMSEED_EOF"	/* the kickstart's here-documents */
#define VMI_KEY		"/tmp/swm-release.asc"	/* the key, the installer's */

/*
 * The kickstart: cmdline (no question asked: an error ends the install,
 * not a prompt), no X, a plain ext4 root on a BIOS boot disk, the
 * minimal set from the release and its updates by metalink, util-linux
 * (sfdisk, partx) and e2fsprogs (resize2fs) for swmseed's grow, each
 * package's signature checked before it is laid, the seed's script and
 * units, sshd key auth alone (wheel's sudo, Fedora's own rule, asks the
 * seed's password), a getty on hvc0, poweroff.  Its last %post line
 * says it is done on the console, the build's proof the install ran
 * whole.
 */
static const char	ks_head[] =
	"cmdline\n"
	"skipx\n"
	"lang C.UTF-8\n"
	"keyboard us\n"
	"timezone Etc/UTC\n"
	"network --bootproto=dhcp --device=link --activate\n"
	"rootpw --lock\n"
	"selinux --enforcing\n"
	"firewall --use-system-defaults\n"
	"zerombr\n"
	"clearpart --all --initlabel --disklabel=gpt\n"
	"reqpart\n"
	"part / --fstype=ext4 --grow --label=root\n"
	"bootloader --location=mbr --timeout=1 "
	    "--append=\"console=tty0 console=hvc0\"\n"
	"poweroff\n";

static const char	ks_packages[] =
	"%packages --exclude-weakdeps --excludedocs --inst-langs=en\n"
	"@core --nodefaults\n"
	"kernel\n"
	"openssh-server\n"
	"NetworkManager\n"
	"chrony\n"
	"sudo\n"
	"dnf\n"
	"util-linux\n"
	"e2fsprogs\n"
	"%end\n";

/*
 * %pre's repo file, the installer's own gone: the release and its
 * updates by metalink, gpgcheck on, the recipe's key the one key.
 * anaconda turns dnf's gpgcheck off and its url and repo commands take
 * none; a repo file's gpgcheck holds.  dnf checks every package before
 * rpm lays one, the key imported at the first; a package the key did
 * not sign fails the install.  %post says the key rpm holds on the
 * console, rpm -q gpg-pubkey: dnf's import, as anaconda's own fails
 * (it reads /etc/pki/rpm-gpg, Fedora 45's keys are in /usr/share).
 * %pre's last line puts dracut's word on where stage2 came from (its
 * journal's) on the console: the build's own, 10.0.2.100.
 */
static const char	ks_repo[] =
	"[%s]\n"
	"name=%s\n"
	"metalink=https://mirrors.fedoraproject.org/metalink?repo=%s%s"
	    "&arch=x86_64\n"
	"enabled=1\n"
	"gpgcheck=1\n"
	"repo_gpgcheck=0\n"
	"gpgkey=file://" VMI_KEY "\n"
	"skip_if_unavailable=False\n";

static const char	ks_sshd[] =
	"cat > /etc/ssh/sshd_config.d/10-swm.conf <<'" VMI_EOF "'\n"
	"PasswordAuthentication no\n"
	"KbdInteractiveAuthentication no\n"
	"PermitRootLogin no\n"
	SSHD_NO_RSA
	VMI_EOF "\n"
	"cat > /etc/ssh/ssh_config.d/10-swm.conf <<'" VMI_EOF "'\n"
	SSH_NO_RSA
	VMI_EOF "\n"
	"systemctl enable swmseed.service swmseed-update.service "
	    "sshd.service chronyd.service serial-getty@hvc0.service\n"
	"systemctl mask sshd-keygen@rsa.service "
	    "sshd-keygen@ecdsa.service\n"
	"rm -f /etc/ssh/ssh_host_*\n"
	": > /etc/machine-id\n"
	"rpm -q gpg-pubkey > /dev/hvc0\n"
	"restorecon -R /usr/libexec/swmseed /etc/systemd/system /etc/ssh "
	    "/etc/machine-id\n"
	"printf '" VMI_DONE "\\n' > /dev/hvc0\n"
	"%end\n";

/* A file of a kickstart script: here-document to path, its mode. */
static void
ks_file(FILE *f, const char *path, const char *mode,
    const unsigned char *b, size_t n)
{
	fprintf(f, "cat > %s <<'" VMI_EOF "'\n", path);
	(void)fwrite(b, 1, n, f);
	if (n > 0 && b[n - 1] != '\n')
		(void)fputc('\n', f);
	fprintf(f, VMI_EOF "\nchmod %s %s\n", mode, path);
}

char *
vmi_ks(const struct vmi_recipe *r, size_t *len)
{
	FILE	*f;
	char	*b = NULL;
	size_t	 n = 0;

	if ((f = open_memstream(&b, &n)) == NULL)
		return (NULL);
	fprintf(f, "# swmtool vm image build %s\n", r->name);
	(void)fputs(ks_head, f);
	(void)fputs(ks_packages, f);
	(void)fputs("%pre --erroronfail\nset -e\n", f);
	ks_file(f, VMI_KEY, "0644", r->key_asc, *r->key_asc_len);
	(void)fputs("rm -f /etc/yum.repos.d/*.repo "
	    "/usr/share/dnf5/repos.d/*.repo\n"
	    "cat > /etc/yum.repos.d/swm.repo <<'" VMI_EOF "'\n", f);
	fprintf(f, ks_repo, "fedora", "fedora", "fedora-", r->release);
	fprintf(f, ks_repo, "updates", "updates", "updates-released-f",
	    r->release);
	/* Where dracut fetched stage2 from, its journal says: the console. */
	(void)fputs(VMI_EOF "\njournalctl -b -o cat --no-pager | grep -m 1 "
	    "'anaconda: successfully fetched stage2' > /dev/hvc0 || :\n"
	    "%end\n", f);
	(void)fputs("%post --erroronfail\nset -e\n"
	    "mkdir -p /usr/libexec /var/lib/swmseed\n", f);
	ks_file(f, "/usr/libexec/swmseed", "0755", vmi_swmseed_sh,
	    vmi_swmseed_sh_len);
	ks_file(f, "/etc/systemd/system/swmseed.service", "0644",
	    vmi_swmseed_service, vmi_swmseed_service_len);
	ks_file(f, "/etc/systemd/system/swmseed-update.service", "0644",
	    vmi_swmseed_update_service, vmi_swmseed_update_service_len);
	(void)fputs(ks_sshd, f);
	if (fclose(f) != 0) {
		free(b);
		return (NULL);
	}
	*len = n;
	return (b);
}

/*
 * The image's YAML: the qemu options its OS needs past what swmtool vm
 * create writes.  BIOS boot is qemu's default and hvc0 the tool's own
 * virtconsole, so it says only that the clock is UTC.
 */
char *
vmi_yaml(const struct vmi_recipe *r)
{
	char	*s;

	if (asprintf(&s, "# %s: BIOS boot; console=hvc0, the tool's "
	    "virtconsole\nrtc: base=utc\n", r->name) < 0)
		return (NULL);
	return (s);
}

static int64_t
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * The request in req: GET of /<path>[?query], HTTP/1.x; the query, the
 * OpenBSD installer's ?path=<release>/<arch>, dropped.  1 or 0.
 */
static int
req_ok(const char *req, const char *path)
{
	const char	*p, *sp, *e;

	if (strncmp(req, "GET /", 5) != 0)
		return (0);
	p = req + 5;
	if ((sp = strchr(p, ' ')) == NULL)
		return (0);
	if ((e = memchr(p, '?', (size_t)(sp - p))) == NULL)
		e = sp;
	if ((size_t)(e - p) != strlen(path) || *path == '\0' ||
	    strncmp(p, path, e - p) != 0)
		return (0);
	return (strncmp(sp, " HTTP/1.", 8) == 0 && (sp[8] == '0' ||
	    sp[8] == '1') && (sp[9] == '\r' || sp[9] == '\n'));
}

/* dir/path opened, a regular file, its size in *len.  The fd, or -1. */
static int
file_open(const char *dir, const char *path, off_t *len)
{
	struct stat	st;
	char		p[PATH_MAX];
	int		fd;

	if ((size_t)snprintf(p, sizeof(p), "%s/%s", dir, path) >= sizeof(p) ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)close(fd);
		return (-1);
	}
	*len = st.st_size;
	return (fd);
}

int
vmi_serve(int in, int out, const char *dir, const char *const *paths,
    int npaths, int ms)
{
	static const char	nf[] = "HTTP/1.0 404 Not Found\r\n"
	    "Content-Length: 0\r\nConnection: close\r\n\r\n";
	struct pollfd		 pfd;
	char			 req[VMI_REQ_MAX + 1], head[192];
	char			 buf[VMI_CHUNK];
	size_t			 n = 0;
	ssize_t			 r;
	off_t			 len, sent;
	int64_t			 end = mono_ms() + ms, left;
	int			 whole = 0, rc, i, fd = -1;

	pfd.fd = in;
	pfd.events = POLLIN;
	while (!whole && n < VMI_REQ_MAX && (left = end - mono_ms()) > 0) {
		if ((rc = poll(&pfd, 1, (int)left)) < 0 && errno != EINTR)
			break;
		if (rc <= 0)
			continue;
		if ((r = read(in, req + n, VMI_REQ_MAX - n)) < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			break;
		}
		if (r == 0)
			break;
		n += (size_t)r;
		req[n] = '\0';
		whole = memchr(req, '\0', n) == NULL &&
		    (strstr(req, "\r\n\r\n") != NULL ||
		    strstr(req, "\n\n") != NULL);
	}
	req[n] = '\0';
	for (i = 0; whole && i < npaths; i++)
		if (req_ok(req, paths[i])) {
			fd = file_open(dir, paths[i], &len);
			break;
		}
	if (fd < 0)
		return (write_exact(out, nf, sizeof(nf) - 1, NULL) != 0 ? -1 :
		    1);
	/* Streamed: its size from fstat, never the whole in memory. */
	(void)snprintf(head, sizeof(head), "HTTP/1.0 200 OK\r\n"
	    "Content-Type: application/octet-stream\r\n"
	    "Content-Length: %jd\r\nConnection: close\r\n\r\n",
	    (intmax_t)len);
	rc = write_exact(out, head, strlen(head), NULL) != 0 ? -1 : 0;
	for (sent = 0; rc == 0 && sent < len; sent += r) {
		n = len - sent < (off_t)sizeof(buf) ? (size_t)(len - sent) :
		    sizeof(buf);
		if ((r = read(fd, buf, n)) < 0 && errno == EINTR) {
			r = 0;
			continue;
		}
		/* Short of its Content-Length: the close says so. */
		if (r <= 0 || write_exact(out, buf, (size_t)r, NULL) != 0)
			rc = -1;
	}
	(void)close(fd);
	return (rc);
}

int
vmi_sum(const char *buf, size_t len, const char *name, char hex[SHA256_HEX])
{
	const char	*p = buf, *end = buf + len, *nl, *h;
	size_t		 nn = strlen(name), i;
	int		 found = 0;

	for (; p < end; p = nl + 1) {
		if ((nl = memchr(p, '\n', (size_t)(end - p))) == NULL)
			nl = end;
		/* SHA256 (<name>) = <64 hex> */
		if ((size_t)(nl - p) != 8 + nn + 4 + 64 ||
		    strncmp(p, "SHA256 (", 8) != 0 ||
		    strncmp(p + 8, name, nn) != 0 ||
		    strncmp(p + 8 + nn, ") = ", 4) != 0)
			continue;
		h = p + 8 + nn + 4;
		for (i = 0; i < 64; i++)
			if (!((h[i] >= '0' && h[i] <= '9') ||
			    (h[i] >= 'a' && h[i] <= 'f')))
				return (-1);
		if (found++)
			return (-1);
		memcpy(hex, h, 64);
		hex[64] = '\0';
	}
	return (found ? 0 : -1);
}

int
vmi_signed_sum(const char *gpgv, const char *keyring, const char *sumfile,
    const char *home, const char *name, char hex[SHA256_HEX], char *err,
    size_t errlen)
{
	char	*buf;
	size_t	 n = 0;
	ssize_t	 r;
	pid_t	 pid;
	int	 p[2], st, nul;

	if ((buf = malloc(VMI_SUM_MAX + 1)) == NULL || pipe2(p, O_CLOEXEC)) {
		free(buf);
		(void)snprintf(err, errlen, "%s", strerror(errno));
		return (-1);
	}
	if ((pid = fork()) < 0) {
		(void)snprintf(err, errlen, "fork: %s", strerror(errno));
		free(buf);
		(void)close(p[0]);
		(void)close(p[1]);
		return (-1);
	}
	if (pid == 0) {
		/* gpgv's text on stdout; its words to /dev/null. */
		nul = open("/dev/null", O_RDWR);
		if (nul < 0 || dup2(p[1], STDOUT_FILENO) < 0 ||
		    dup2(nul, STDIN_FILENO) < 0 || dup2(nul, STDERR_FILENO) < 0 ||
		    setenv("GNUPGHOME", home, 1) != 0)
			_exit(127);
		execlp(gpgv, gpgv, "-q", "--keyring", keyring, "-o", "-",
		    sumfile, (char *)NULL);
		_exit(127);
	}
	(void)close(p[1]);
	while ((r = read(p[0], buf + n, VMI_SUM_MAX + 1 - n)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if ((n += (size_t)r) > VMI_SUM_MAX)
			break;
	}
	(void)close(p[0]);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(st) || WEXITSTATUS(st) == 127) {
		(void)snprintf(err, errlen, "%s: not run", gpgv);
		free(buf);
		return (-1);
	}
	if (WEXITSTATUS(st) != 0) {
		(void)snprintf(err, errlen, "%s: bad signature", sumfile);
		free(buf);
		return (-1);
	}
	if (n > VMI_SUM_MAX || vmi_sum(buf, n, name, hex) != 0) {
		(void)snprintf(err, errlen, "%s: no one sha256 of %s",
		    sumfile, name);
		free(buf);
		return (-1);
	}
	free(buf);
	return (0);
}

int
vmi_pin(const char *path, const char *want, char *err, size_t errlen)
{
	struct sha256_ctx	 c;
	uint8_t			 d[SHA256_LEN];
	char			 hex[SHA256_HEX], *b;
	ssize_t			 r;
	int			 fd;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    (b = malloc(VMI_CHUNK)) == NULL) {
		(void)snprintf(err, errlen, "%s: %s", path, strerror(errno));
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	sha256_init(&c);
	while ((r = read(fd, b, VMI_CHUNK)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			(void)snprintf(err, errlen, "%s: %s", path,
			    strerror(errno));
			free(b);
			(void)close(fd);
			return (-1);
		}
		sha256_update(&c, b, (size_t)r);
	}
	free(b);
	(void)close(fd);
	sha256_final(&c, d);
	sha256_tohex(d, hex);
	if (strcmp(hex, want) != 0) {
		(void)snprintf(err, errlen, "%s: sha256 %s, not recipe's "
		    "%s", path, hex, want);
		return (-1);
	}
	return (0);
}
