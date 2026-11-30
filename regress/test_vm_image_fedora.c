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
 * test_vm_image_fedora -- swmtool vm image build fedora-45's pieces,
 * offline (vm_recipe.c): the kickstart's text, its packages laid again
 * checked, the root grown by its tools; the HTTP answer guestfwd asks
 * for, one GET, the file, 404 otherwise, its input bounded in bytes and
 * time; stage2, a 3 GiB sparse file, streamed whole in 256 MiB of
 * address space, its Content-Length right; a file's sha256 against its
 * pin, refused when not; a CHECKSUM's line read, and refused when not
 * one well formed; the signed CHECKSUM through gpgv: the test key's
 * (test_vm_image_fedora.keyring) taken, a changed one and one under
 * another key refused, Fedora 45's real one
 * (test_vm_image_fedora.f45sum) taken with the key baked in and its
 * sha256 the recipe's pin.
 */

#include "installer/vm.h"
#include "tally.h"

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ISO	"Fedora-Everything-netinst-x86_64-45-1.4.iso"

static char	tmp[] = "/tmp/test_vm_image_fedora.XXXXXX";

static void
put(const char *path, const void *b, size_t n)
{
	FILE	*f;

	if ((f = fopen(path, "w")) == NULL || fwrite(b, 1, n, f) != n ||
	    fclose(f) != 0) {
		tally_fail("%s: not written", path);
		exit(tally_done());
	}
}

/* The whole of fd from its start, NUL ended, malloc'd. */
static char *
slurp(int fd)
{
	char	*b;
	ssize_t	 r;
	size_t	 n = 0;

	b = malloc(1 << 21);
	(void)lseek(fd, 0, SEEK_SET);
	while (b != NULL && n < (1 << 21) - 1 &&
	    (r = read(fd, b + n, (1 << 21) - 1 - n)) > 0)
		n += (size_t)r;
	if (b != NULL)
		b[n] = '\0';
	return (b);
}

static int
has(const char *s, const char *what)
{
	return (strstr(s, what) != NULL);
}

static void
test_ks(void)
{
	static const char *const	want[] = {
		"cmdline\n", "skipx\n", "poweroff\n", "rootpw --lock\n",
		"reqpart\n", "\n@core --nodefaults\nkernel\nopenssh-server\n"
		"NetworkManager\nchrony\nsudo\ndnf\nutil-linux\ne2fsprogs\n%end\n",
		"%pre --erroronfail\nset -e\n"
		"cat > /tmp/swm-release.asc <<'SWMSEED_EOF'\n",
		"SWMSEED_EOF\nchmod 0644 /tmp/swm-release.asc\n"
		"rm -f /etc/yum.repos.d/*.repo /usr/share/dnf5/repos.d/*.repo\n"
		"cat > /etc/yum.repos.d/swm.repo <<'SWMSEED_EOF'\n"
		"[fedora]\nname=fedora\n"
		"metalink=https://mirrors.fedoraproject.org/metalink?"
		"repo=fedora-45&arch=x86_64\n"
		"enabled=1\ngpgcheck=1\nrepo_gpgcheck=0\n"
		"gpgkey=file:///tmp/swm-release.asc\n"
		"skip_if_unavailable=False\n"
		"[updates]\nname=updates\n"
		"metalink=https://mirrors.fedoraproject.org/metalink?"
		"repo=updates-released-f45&arch=x86_64\n"
		"enabled=1\ngpgcheck=1\nrepo_gpgcheck=0\n"
		"gpgkey=file:///tmp/swm-release.asc\n"
		"skip_if_unavailable=False\nSWMSEED_EOF\n"
		"journalctl -b -o cat --no-pager | grep -m 1 "
		"'anaconda: successfully fetched stage2' > /dev/hvc0 || :\n"
		"%end\n"
		"%post --erroronfail\n",
		"--append=\"console=tty0 console=hvc0\"",
		"PasswordAuthentication no\n",
		"KbdInteractiveAuthentication no\n", "PermitRootLogin no\n",
		"HostKey /etc/ssh/ssh_host_ed25519_key\n",
		"PubkeyAcceptedAlgorithms -*rsa*\n",
		"HostKeyAlgorithms -*rsa*\n",
		"KexAlgorithms sntrup761x25519-sha512,",
		"serial-getty@hvc0.service", "swmseed.service",
		"swmseed-update.service", "rm -f /etc/ssh/ssh_host_*\n",
		"systemctl mask sshd-keygen@rsa.service "
		    "sshd-keygen@ecdsa.service\n",
		"rpm -q gpg-pubkey > /dev/hvc0\n",
		"printf '" VMI_DONE "\\n' > /dev/hvc0\n%end\n"
	};
	static const struct {
		const unsigned char	*b;
		const size_t		*n;
		const char		*path;
	} files[] = {
		{ vmi_fedora_45_asc, &vmi_fedora_45_asc_len,
		  "cat > /tmp/swm-release.asc <<'SWMSEED_EOF'\n" },
		{ vmi_swmseed_sh, &vmi_swmseed_sh_len,
		  "cat > /usr/libexec/swmseed <<'SWMSEED_EOF'\n" },
		{ vmi_swmseed_service, &vmi_swmseed_service_len,
		  "cat > /etc/systemd/system/swmseed.service <<'SWMSEED_EOF'\n" },
		{ vmi_swmseed_update_service, &vmi_swmseed_update_service_len,
		  "cat > /etc/systemd/system/swmseed-update.service "
		  "<<'SWMSEED_EOF'\n" }
	};
	const struct vmi_recipe	*r;
	char			*ks, *p, *body;
	size_t			 len, i;
	int			 ok;

	r = vmi_recipe("fedora-45");
	tally_check(r != NULL && vmi_recipe("fedora-44") == NULL &&
	    vmi_recipe("") == NULL, "recipes: fedora-45 alone");
	if (r != NULL)
		tally_check(r->key_asc == vmi_fedora_45_asc &&
		    r->keyring == vmi_fedora_45_gpg, "recipe: Fedora 45's key");
	if (r == NULL)
		exit(tally_done());
	ks = vmi_ks(r, &len);
	tally_check(ks != NULL && strlen(ks) == len, "kickstart made");
	if (ks == NULL)
		exit(tally_done());
	ok = 1;
	for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		if (!has(ks, want[i])) {
			tally_detail("no %s", want[i]);
			ok = 0;
		}
	tally_check(ok, "kickstart: cmdline, minimal set, the grow's tools, "
	    "signatures checked, sshd keys alone, hvc0, poweroff, done said "
	    "last");
	tally_check(!has(ks, "NOPASSWD") && !has(ks, "sudoers") &&
	    !has(ks, "graphical") && !has(ks, "rootpw --plaintext"),
	    "kickstart: no sudo rule of its own, no GUI, no root password");
	tally_check(!has(ks, "\nurl ") && !has(ks, "\nrepo ") &&
	    !has(ks, "reinstall") && !has(ks, "rpmkeys") &&
	    !has(ks, "\ngpgcheck=0"),
	    "kickstart: no url or repo command, no reinstall");
	/* Each file whole in its here-document, no line its end word. */
	ok = 1;
	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if ((p = strstr(ks, files[i].path)) == NULL) {
			tally_detail("no %s", files[i].path);
			ok = 0;
			continue;
		}
		body = p + strlen(files[i].path);
		if (memcmp(body, files[i].b, *files[i].n) != 0 ||
		    strncmp(body + *files[i].n, "SWMSEED_EOF\n", 12) != 0)
			ok = 0;
		if (memmem(files[i].b, *files[i].n, "\nSWMSEED_EOF\n", 13))
			ok = 0;
	}
	tally_check(ok, "kickstart: the release key, seed script and units whole");
	free(ks);
	p = vmi_yaml(r);
	tally_check(p != NULL && strcmp(p, "# fedora-45: BIOS boot; "
	    "console=hvc0, the tool's virtconsole\nrtc: base=utc\n") == 0 &&
	    !has(p, "machine") && !has(p, "drive") && !has(p, "netdev") &&
	    !has(p, "device"), "yaml: the OS's options alone");
	free(p);
}

/*
 * One serve: req's n bytes written (in two, gap_ms apart, when split),
 * then the pipe closed unless held; the answer.  *rc vmi_serve's.
 */
static char *
serve(const char *req, size_t n, size_t split, int gap_ms, int hold,
    const char *path, int ms, int *rc)
{
	char	out[64];
	pid_t	pid;
	int	p[2], fd, st;

	(void)snprintf(out, sizeof(out), "%s/out", tmp);
	if (pipe(p) != 0 || (fd = open(out, O_RDWR | O_CREAT | O_TRUNC,
	    0600)) < 0)
		return (NULL);
	if ((pid = fork()) == 0) {
		(void)close(p[0]);
		if (split == 0 || split > n)
			split = n;
		(void)write(p[1], req, split);
		if (split < n) {
			(void)usleep(gap_ms * 1000);
			(void)write(p[1], req + split, n - split);
		}
		if (hold)
			(void)usleep((ms + 300) * 1000);
		_exit(0);
	}
	(void)close(p[1]);
	*rc = vmi_serve(p[0], fd, tmp, &path, 1, ms);
	(void)close(p[0]);
	(void)waitpid(pid, &st, 0);
	return (slurp(fd));
}

static void
test_serve(void)
{
	static const char	nf[] = "HTTP/1.0 404 Not Found\r\n"
	    "Content-Length: 0\r\nConnection: close\r\n\r\n";
	static const char	ok[] = "HTTP/1.0 200 OK\r\n"
	    "Content-Type: application/octet-stream\r\nContent-Length: 6\r\n"
	    "Connection: close\r\n\r\ntext\nX";
	static const struct {
		const char	*req;
		const char	*what;
	} no[] = {
		{ "GET /other.cfg HTTP/1.1\r\n\r\n", "another file" },
		{ "GET /ks.cfg/ HTTP/1.1\r\n\r\n", "a path under it" },
		{ "GET /ks.cfgx HTTP/1.1\r\n\r\n", "a longer name" },
		{ "GET /../ks.cfg HTTP/1.1\r\n\r\n", "a path up" },
		{ "GET / HTTP/1.1\r\n\r\n", "the root" },
		{ "POST /ks.cfg HTTP/1.1\r\n\r\n", "a POST" },
		{ "HEAD /ks.cfg HTTP/1.1\r\n\r\n", "a HEAD" },
		{ "GET /ks.cfg HTTP/2\r\n\r\n", "HTTP/2" },
		{ "GET /ks.cfg\r\n\r\n", "HTTP/0.9" },
		{ "GET /ks.cfg HTTP/1.1\r\nHost: x\r\n", "headers unended" },
		{ "", "nothing" }
	};
	char	file[64], *a, *huge;
	size_t	i;
	int	rc, good;
	int64_t	t0;

	(void)snprintf(file, sizeof(file), "%s/ks.cfg", tmp);
	put(file, "text\nX", 6);
	a = serve("GET /ks.cfg HTTP/1.1\r\nHost: 10.0.2.100\r\n"
	    "User-Agent: curl\r\n\r\n", 60, 0, 0, 0, "ks.cfg", 2000, &rc);
	tally_check(a != NULL && rc == 0 && strcmp(a, ok) == 0,
	    "serve: GET /ks.cfg, the file");
	free(a);
	a = serve("GET /ks.cfg HTTP/1.0\n\n", 22, 0, 0, 0, "ks.cfg", 2000,
	    &rc);
	tally_check(a != NULL && rc == 0 && strcmp(a, ok) == 0,
	    "serve: bare newlines, HTTP/1.0");
	free(a);
	a = serve("GET /ks.cfg HTTP/1.1\r\n\r\n", 24, 9, 100, 0, "ks.cfg",
	    2000, &rc);
	tally_check(a != NULL && rc == 0 && strcmp(a, ok) == 0,
	    "serve: a request in two reads");
	free(a);
	good = 1;
	for (i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
		a = serve(no[i].req, strlen(no[i].req), 0, 0, 0, "ks.cfg",
		    2000, &rc);
		if (a == NULL || rc != 1 || strcmp(a, nf) != 0) {
			tally_detail("%s: not 404", no[i].what);
			good = 0;
		}
		free(a);
	}
	tally_check(good, "serve: anything else 404");
	a = serve("GET /ks.cfg HTTP/1.1\r\n\0\r\n\r\n", 28, 0, 0, 0,
	    "ks.cfg", 2000, &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0,
	    "serve: a NUL in the request, 404");
	free(a);
	/* Bounded: 8 KiB of header never ended, read no further than 4. */
	huge = malloc(8192);
	memcpy(huge, "GET /ks.cfg HTTP/1.1\r\n", 22);
	memset(huge + 22, 'a', 8192 - 22);
	t0 = now_ms();
	a = serve(huge, 8192, 0, 0, 0, "ks.cfg", 2000, &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0 &&
	    now_ms() - t0 < 1500, "serve: past its bytes, 404 at once");
	free(a);
	free(huge);
	t0 = now_ms();
	a = serve("GET /ks.cfg HTTP/1.1\r\n", 22, 0, 0, 1, "ks.cfg", 300,
	    &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0 &&
	    now_ms() - t0 < 1500, "serve: past its time, 404");
	free(a);
	a = serve("GET /none.cfg HTTP/1.1\r\n\r\n", 27, 0, 0, 0, "none.cfg",
	    2000, &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0,
	    "serve: no file, 404");
	free(a);
}

#define BIG	((off_t)3 << 30)	/* 3 GiB, sparse: past 32 bits' 2 */
#define BIG_AS	((rlim_t)256 << 20)	/* the server's address space */

/*
 * stage2's path, images/install.img, one of two served (ks.cfg first),
 * a sparse BIG-byte file, its last bytes a mark: the server in a child
 * whose address space is BIG_AS, far short of the file, streams it
 * whole, its Content-Length BIG; the answer read here, counted, never
 * kept.
 */
static void
test_serve_big(void)
{
	static const char	 req[] =
	    "GET /images/install.img HTTP/1.1\r\n\r\n";
	static const char	*paths[] = { "ks.cfg", "images/install.img" };
	struct rlimit		 rl;
	char			 p[96], head[512] = "", want[160], buf[65536];
	char			 tail[4] = "";
	off_t			 body = 0;
	size_t			 hn = 0, k;
	ssize_t			 r;
	pid_t			 pid;
	int			 in[2], out[2], fd, st, rc = -9, inbody = 0;

	(void)snprintf(p, sizeof(p), "%s/images", tmp);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/images/install.img", tmp);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0 ||
	    ftruncate(fd, BIG) != 0 || pwrite(fd, "END\n", 4, BIG - 4) != 4 ||
	    close(fd) != 0) {
		tally_fail("%s: not made", p);
		return;
	}
	if (pipe(in) != 0 || pipe(out) != 0 ||
	    write(in[1], req, sizeof(req) - 1) != (ssize_t)sizeof(req) - 1) {
		tally_fail("pipe");
		return;
	}
	(void)close(in[1]);
	if ((pid = fork()) == 0) {
		(void)close(out[0]);
		rl.rlim_cur = rl.rlim_max = BIG_AS;
		if (setrlimit(RLIMIT_AS, &rl) != 0)
			_exit(9);
		_exit(vmi_serve(in[0], out[1], tmp, paths, 2, 2000) + 1);
	}
	(void)close(in[0]);
	(void)close(out[1]);
	while ((r = read(out[0], buf, sizeof(buf))) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		/* The head, byte by byte, till its blank line. */
		for (k = 0; !inbody && k < (size_t)r &&
		    hn < sizeof(head) - 1; k++) {
			head[hn++] = buf[k];
			head[hn] = '\0';
			inbody = strstr(head, "\r\n\r\n") != NULL;
		}
		body += r - (ssize_t)k;
		if ((size_t)r - k >= 4)
			memcpy(tail, buf + r - 4, 4);
	}
	(void)close(out[0]);
	if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
		rc = WEXITSTATUS(st) - 1;
	(void)snprintf(want, sizeof(want), "HTTP/1.0 200 OK\r\n"
	    "Content-Type: application/octet-stream\r\n"
	    "Content-Length: %jd\r\nConnection: close\r\n\r\n",
	    (intmax_t)BIG);
	tally_check(rc == 0 && strcmp(head, want) == 0 && body == BIG &&
	    memcmp(tail, "END\n", 4) == 0,
	    "serve: stage2's 3 GiB streamed, its Content-Length, %d MiB of "
	    "address space", (int)(BIG_AS >> 20));
	if (rc != 0 || body != BIG)
		tally_detail("rc %d, body %jd, head %s", rc, (intmax_t)body,
		    head);
	(void)unlink(p);
}

/*
 * vmi_pin: a file's sha256 its pin taken; another pin, a changed file
 * and no file refused, each with why.
 */
static void
test_pin(void)
{
#define ABC	"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define OTHER	"ca7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
	char	p[96], why[256];

	(void)snprintf(p, sizeof(p), "%s/install.img", tmp);
	put(p, "abc", 3);
	tally_check(vmi_pin(p, ABC, why, sizeof(why)) == 0,
	    "pin: the file's sha256, taken");
	tally_check(vmi_pin(p, OTHER, why, sizeof(why)) == -1 &&
	    has(why, "not recipe's") && has(why, ABC),
	    "pin: another sha256 refused, said");
	put(p, "ab", 2);
	tally_check(vmi_pin(p, ABC, why, sizeof(why)) == -1 &&
	    has(why, "not recipe's"), "pin: a changed file refused");
	(void)unlink(p);
	tally_check(vmi_pin(p, ABC, why, sizeof(why)) == -1 &&
	    has(why, "install.img"), "pin: no file refused");
	tally_check(strlen(vmi_recipe("fedora-45")->stage2_sha256) == 64,
	    "pin: fedora-45 pins its stage2");
#undef ABC
#undef OTHER
}

static void
test_sum(void)
{
#define H	"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define H63	"a7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
	static const struct {
		const char	*text;
		int		 rc;
		const char	*what;
	} t[] = {
		{ "# x\nSHA256 (a.iso) = " H "\n", 0, "its line" },
		{ "SHA256 (a.iso.manifest) = " H "\nSHA256 (a.iso) = " H, 0,
		  "beside a longer name, no newline at its end" },
		{ "SHA256 (b.iso) = " H "\n", -1, "none" },
		{ "SHA256 (a.iso) = " H "\nSHA256 (a.iso) = " H "\n", -1, "twice" },
		{ "SHA256 (a.iso) = " H63 "\n", -1, "short" },
		{ "SHA256 (a.iso) = " H "a\n", -1, "long" },
		{ "SHA256 (a.iso) = " H " \n", -1, "a blank after" },
		{ "SHA256 (a.iso) = " H "\r\n", -1, "a CR" },
		{ "SHA512 (a.iso) = " H "\n", -1, "another digest" },
		{ "SHA256 (a.iso) = B" H63 "\n", -1, "upper case" },
		{ "SHA256 (a.iso) = z" H63 "\n", -1, "not hex" },
		{ "", -1, "empty" }
	};
	char	hex[SHA256_HEX];
	size_t	i;
	int	ok = 1, rc;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(hex, 0, sizeof(hex));
		rc = vmi_sum(t[i].text, strlen(t[i].text), "a.iso", hex);
		if (rc != t[i].rc || (rc == 0 && strcmp(hex, H) != 0)) {
			tally_detail("%s: %d", t[i].what, rc);
			ok = 0;
		}
	}
	tally_check(ok, "CHECKSUM: one well formed line taken, else none");
}

static void
test_signed(void)
{
	const struct vmi_recipe	*r = vmi_recipe("fedora-45");
	char			 home[64], fk[64], hex[SHA256_HEX], why[256];
	int			 rc;

	if (access("/usr/bin/gpgv", X_OK) != 0 &&
	    access("/bin/gpgv", X_OK) != 0) {
		tally_skip_note(5, "no gpgv");
		return;
	}
	(void)snprintf(home, sizeof(home), "%s/gnupg", tmp);
	(void)snprintf(fk, sizeof(fk), "%s/fedora.gpg", tmp);
	(void)mkdir(home, 0700);
	put(fk, r->keyring, *r->keyring_len);
	rc = vmi_signed_sum("gpgv", TEST_DIR "/test_vm_image_fedora.keyring",
	    TEST_DIR "/test_vm_image_fedora.sum", home, ISO, hex, why, sizeof(why));
	tally_check(rc == 0 && strcmp(hex, "0000000000000000000000000000000"
	    "000000000000000000000000000000abc") == 0,
	    "signed: the test key's CHECKSUM taken");
	rc = vmi_signed_sum("gpgv", TEST_DIR "/test_vm_image_fedora.keyring",
	    TEST_DIR "/test_vm_image_fedora.sumbad", home, ISO, hex, why,
	    sizeof(why));
	tally_check(rc == -1 && has(why, "bad signature"),
	    "signed: a changed CHECKSUM refused (%s)", why);
	rc = vmi_signed_sum("gpgv", fk, TEST_DIR "/test_vm_image_fedora.sum", home,
	    ISO, hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "bad signature"),
	    "signed: the test key's refused under Fedora's");
	rc = vmi_signed_sum("gpgv", fk, TEST_DIR "/test_vm_image_fedora.f45sum",
	    home, ISO, hex, why, sizeof(why));
	tally_check(rc == 0 && strcmp(hex, r->iso_sha256) == 0,
	    "signed: Fedora 45's taken, its sha256 the recipe's pin");
	rc = vmi_signed_sum("gpgv", fk, TEST_DIR "/test_vm_image_fedora.f45sum",
	    home, "other.iso", hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "no one sha256"),
	    "signed: a name it has not, refused");
}

int
main(void)
{
	char	cmd[96];

	tally_plan(28);
	if (mkdtemp(tmp) == NULL)
		tally_skip("mkdtemp: %s", strerror(errno));
	test_ks();
	test_serve();
	test_serve_big();
	test_pin();
	test_sum();
	test_signed();
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
	(void)system(cmd);
	return (tally_done());
}
