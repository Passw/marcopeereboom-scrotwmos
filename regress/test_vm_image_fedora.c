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
 * time; a CHECKSUM's line read, and refused when not one well formed;
 * the signed CHECKSUM through gpgv: the test key's
 * (test_vm_image_fedora.keyring) taken, a changed one and one under
 * another key refused, Fedora 45's real one (test_vm_image_fedora.f45sum)
 * taken with the key baked in and its sha256 the recipe's pin.
 */

#include "installer/vm.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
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
		"text\n", "skipx\n", "poweroff\n", "rootpw --lock\n",
		"reqpart\n", "\n@core --nodefaults\nkernel\nopenssh-server\n"
		"NetworkManager\nchrony\nsudo\ndnf\nutil-linux\ne2fsprogs\n%end\n",
		"url --metalink=\"https://mirrors.fedoraproject.org/"
		"metalink?repo=fedora-45&arch=x86_64\"\n",
		"repo --name=updates --metalink=\"https://mirrors."
		"fedoraproject.org/metalink?repo=updates-released-f45"
		"&arch=x86_64\"\n",
		"--append=\"console=tty0 console=hvc0\"",
		"PasswordAuthentication no\n",
		"KbdInteractiveAuthentication no\n", "PermitRootLogin no\n",
		"serial-getty@hvc0.service", "swmseed.service",
		"swmseed-update.service", "rm -f /etc/ssh/ssh_host_*\n",
		"%post --erroronfail\n",
		"rpmkeys --import /tmp/swm-release.asc\n",
		"dnf -y --setopt=pkg_gpgcheck=1 --setopt=localpkg_gpgcheck=1 "
		"reinstall '*'\n",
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
	tally_check(ok, "kickstart: text, minimal set, the grow's tools, "
	    "signatures checked, sshd keys alone, hvc0, poweroff, done said "
	    "last");
	tally_check(!has(ks, "NOPASSWD") && !has(ks, "sudoers") &&
	    !has(ks, "graphical") && !has(ks, "rootpw --plaintext"),
	    "kickstart: no sudo rule of its own, no GUI, no root password");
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
    const char *file, int ms, int *rc)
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
	*rc = vmi_serve(p[0], fd, file, ms);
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
	    "Content-Type: text/plain\r\nContent-Length: 6\r\n"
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
	char	file[64], big[64], *a, *huge;
	size_t	i;
	int	rc, good;
	int64_t	t0;

	(void)snprintf(file, sizeof(file), "%s/ks.cfg", tmp);
	put(file, "text\nX", 6);
	a = serve("GET /ks.cfg HTTP/1.1\r\nHost: 10.0.2.100\r\n"
	    "User-Agent: curl\r\n\r\n", 60, 0, 0, 0, file, 2000, &rc);
	tally_check(a != NULL && rc == 0 && strcmp(a, ok) == 0,
	    "serve: GET /ks.cfg, the file");
	free(a);
	a = serve("GET /ks.cfg HTTP/1.0\n\n", 22, 0, 0, 0, file, 2000, &rc);
	tally_check(a != NULL && rc == 0 && strcmp(a, ok) == 0,
	    "serve: bare newlines, HTTP/1.0");
	free(a);
	a = serve("GET /ks.cfg HTTP/1.1\r\n\r\n", 24, 9, 100, 0, file, 2000,
	    &rc);
	tally_check(a != NULL && rc == 0 && strcmp(a, ok) == 0,
	    "serve: a request in two reads");
	free(a);
	good = 1;
	for (i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
		a = serve(no[i].req, strlen(no[i].req), 0, 0, 0, file, 2000,
		    &rc);
		if (a == NULL || rc != 1 || strcmp(a, nf) != 0) {
			tally_detail("%s: not 404", no[i].what);
			good = 0;
		}
		free(a);
	}
	tally_check(good, "serve: anything else 404");
	a = serve("GET /ks.cfg HTTP/1.1\r\n\0\r\n\r\n", 28, 0, 0, 0, file,
	    2000, &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0,
	    "serve: a NUL in the request, 404");
	free(a);
	/* Bounded: 8 KiB of header never ended, read no further than 4. */
	huge = malloc(8192);
	memcpy(huge, "GET /ks.cfg HTTP/1.1\r\n", 22);
	memset(huge + 22, 'a', 8192 - 22);
	t0 = now_ms();
	a = serve(huge, 8192, 0, 0, 0, file, 2000, &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0 &&
	    now_ms() - t0 < 1500, "serve: past its bytes, 404 at once");
	free(a);
	free(huge);
	t0 = now_ms();
	a = serve("GET /ks.cfg HTTP/1.1\r\n", 22, 0, 0, 1, file, 300, &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0 &&
	    now_ms() - t0 < 1500, "serve: past its time, 404");
	free(a);
	(void)snprintf(big, sizeof(big), "%s/big.cfg", tmp);
	huge = calloc(1, 1024 * 1024 + 1);
	put(big, huge, 1024 * 1024 + 1);
	free(huge);
	a = serve("GET /big.cfg HTTP/1.1\r\n\r\n", 26, 0, 0, 0, big, 2000,
	    &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0,
	    "serve: a file past 1 MiB, 404");
	free(a);
	(void)snprintf(big, sizeof(big), "%s/none.cfg", tmp);
	a = serve("GET /none.cfg HTTP/1.1\r\n\r\n", 27, 0, 0, 0, big, 2000,
	    &rc);
	tally_check(a != NULL && rc == 1 && strcmp(a, nf) == 0,
	    "serve: no file, 404");
	free(a);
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

	tally_plan(22);
	if (mkdtemp(tmp) == NULL)
		tally_skip("mkdtemp: %s", strerror(errno));
	test_ks();
	test_serve();
	test_sum();
	test_signed();
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
	(void)system(cmd);
	return (tally_done());
}
