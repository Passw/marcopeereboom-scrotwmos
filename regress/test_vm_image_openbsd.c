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
 * test_vm_image_openbsd -- swmtool vm image build openbsd-8.0's pieces,
 * offline (vm_recipe_openbsd.c, and vm_recipe.c's serve of its tree):
 *
 *   conf     install.conf's answers, root's key the one given, a key
 *            with a newline refused; the disklabel template; index.txt
 *   iso      the ISO's tree, each fetched file's place; boot.conf com0,
 *            bsd.rd where the tree has it
 *   sums     SHA256.sig under the test key (test_vm_image_openbsd.pub)
 *            taken, each file's sum; a changed one, one under another
 *            key, one short a file refused; OpenBSD 8.0's key baked in
 *            refuses the test's
 *   prompt   the install's prompt in real consoles, UEFI's (OVMF's ANSI
 *            first) and BIOS's, whole and a byte at a time; none in a
 *            console cut short of it
 *   fw       qemu's firmware JSON: code and vars template; one without
 *            refused
 *   yaml     the fragment: serial console, pflash code, vars, no VGA,
 *            the RNG
 *   serve    its paths, the tree's; a listed one served, its length,
 *            the installer's ?path= dropped; one not listed, listed
 *            but not there, .., not GET 404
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

#define FX(s)	TEST_DIR "/test_vm_image_openbsd." s

static char	tmp[] = "/tmp/test_vm_image_openbsd.XXXXXX";

static int
has(const char *s, const char *what)
{
	return (s != NULL && strstr(s, what) != NULL);
}

/* path's bytes, NUL ended, malloc'd, its length in *n; NULL: none. */
static char *
slurp(const char *path, size_t *n)
{
	char	*b;
	FILE	*f;

	if ((f = fopen(path, "r")) == NULL)
		return (NULL);
	b = malloc(1 << 20);
	*n = b != NULL ? fread(b, 1, (1 << 20) - 1, f) : 0;
	if (b != NULL)
		b[*n] = '\0';
	(void)fclose(f);
	return (b);
}

static void
test_conf(void)
{
	static const char *const	want[] = {
		"System hostname = openbsd\n",
		"Password for root account = *************\n",
		"Public ssh key for root account = ssh-ed25519 AAAAk build\n",
		"Allow root ssh login = prohibit-password\n",
		"Change the default console to com0 = yes\n",
		"Which speed should com0 use = 115200\n",
		"Setup a user = no\n",
		"What timezone are you in = UTC\n",
		"Which disk is the root disk = sd0\n",
		"URL to autopartitioning template for disklabel = "
		    "http://10.0.2.2/disklabel\n",
		"Location of sets = http\n",
		"HTTP Server = 10.0.2.2\n",
		"Server directory = pub/OpenBSD/8.0/amd64\n",
		"Set name(s) = -x* -game*\n",
		"Do you expect to run the X Window System = no\n",
		"Start sshd(8) by default = yes\n"
	};
	char	*c, *x;
	size_t	 i;
	int	 ok = 1;

	c = vmo_install_conf("ssh-ed25519 AAAAk build");
	for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		if (!has(c, want[i])) {
			ok = 0;
			tally_detail("no %s", want[i]);
		}
	tally_check(ok, "conf: each answer, root's key the build's");
	tally_check(vmo_install_conf("ssh-ed25519 AAAA\nSetup a user = x") ==
	    NULL, "conf: a key with a newline refused");
	free(c);
	tally_check(strcmp(vmo_disklabel, "/\t8G\nswap\t512M\n/home\t1G-*\n") ==
	    0, "conf: disklabel's template, /home last");
	x = vmo_index();
	ok = has(x, "- SHA256.sig\n") && has(x, "- BUILDINFO\n") &&
	    has(x, "- base80.tgz\n") && !has(x, "xbase") && !has(x, "game") &&
	    !has(x, "cdbr");
	tally_check(ok, "conf: index.txt lists the tree, BUILDINFO too");
	free(x);
}

static void
test_iso(void)
{
	static const char *const	want[][2] = {
		{ "cdboot", "iso/cdboot" },
		{ "cdbr", "iso/8.0/amd64/cdbr" },
		{ "cdboot", "iso/8.0/amd64/cdboot" },
		{ "bsd.rd", "iso/8.0/amd64/bsd.rd" },
		{ "BOOTX64.EFI", "efi/EFI/BOOT/BOOTX64.EFI" }
	};
	size_t	i, j;
	int	ok = 1, found;

	for (i = 0; i < VMO_NISO; i++) {
		if (strcmp(vmo_iso[i][0], want[i][0]) != 0 ||
		    strcmp(vmo_iso[i][1], want[i][1]) != 0)
			ok = 0;
		for (j = 0, found = 0; j < VMO_NFILES; j++)
			found |= strcmp(vmo_files[j], vmo_iso[i][0]) == 0;
		if (!found) {
			ok = 0;
			tally_detail("%s: not fetched", vmo_iso[i][0]);
		}
	}
	tally_check(ok, "iso: /cdboot, /8.0/amd64's cdbr, cdboot, bsd.rd; "
	    "efi.img's BOOTX64.EFI");
	tally_check(strcmp(vmo_boot_conf, "stty com0 115200\nset tty com0\n"
	    "set image /8.0/amd64/bsd.rd\n") == 0,
	    "iso: boot.conf com0 115200, bsd.rd the tree's");
}

static void
test_sums(void)
{
	char	hex[VMO_NFILES][SHA256_HEX], pub[96], why[256];
	int	rc;

	rc = vmo_sums(FX("pub"), FX("sig"), hex, why, sizeof(why));
	tally_check(rc == 0 && strcmp(hex[4], "21721ffc9ac62efcdfda3e5f92f0b8"
	    "ce612881e93722fab8b1002a469b6ebfff") == 0 && strcmp(hex[9],
	    "6410bc35c1639d4aa82221021efbd5925631e86463756031cac46c811c6a67b2")
	    == 0, "sums: the test key's taken, each file's sum");
	if (rc != 0)
		tally_detail("%s", why);
	rc = vmo_sums(FX("pub"), FX("sigbad"), hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "does not verify"),
	    "sums: a sum changed, refused");
	rc = vmo_sums(FX("pub"), FX("sigother"), hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "different key"),
	    "sums: another key's, refused");
	rc = vmo_sums(FX("pub"), FX("sigshort"), hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "no one sha256 of BUILDINFO"),
	    "sums: a file short, refused");
	rc = vmo_sums(FX("pub"), FX("json"), hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "not signify's"),
	    "sums: not a signify file, refused");
	(void)snprintf(pub, sizeof(pub), "%s/80.pub", tmp);
	{
		FILE	*f = fopen(pub, "w");

		if (f != NULL) {
			(void)fwrite(vmi_openbsd_80_base_pub, 1,
			    vmi_openbsd_80_base_pub_len, f);
			(void)fclose(f);
		}
	}
	rc = vmo_sums(pub, FX("sig"), hex, why, sizeof(why));
	tally_check(rc == -1 && has(why, "different key") &&
	    has((const char *)vmi_openbsd_80_base_pub, "RWSMSt0erHTctUxq2JDA"
	    "gQRo64ztikp8JvQeiSPte3NZ0Geou0TkTEiE"),
	    "sums: 8.0's key baked in, the test's refused under it");
}

static void
test_prompt(void)
{
	struct vmo_match	 m;
	static const char	*fx[] = { "uefi", "bios" };
	char			*b;
	size_t			 n, i, k;
	int			 hit;

	for (i = 0; i < 2; i++) {
		if ((b = slurp(fx[i][0] == 'u' ? FX("uefi") : FX("bios"),
		    &n)) == NULL) {
			tally_fail("%s: no fixture", fx[i]);
			continue;
		}
		memset(&m, 0, sizeof(m));
		hit = vmo_match(&m, b, n);
		memset(&m, 0, sizeof(m));
		for (k = 0; k < n && !vmo_match(&m, b + k, 1); k++)
			;
		tally_check(hit && k == n - 1, "prompt: %s's console, whole "
		    "and a byte at a time, at its last byte", fx[i]);
		memset(&m, 0, sizeof(m));
		tally_check(!vmo_match(&m, b, n - 2), "prompt: %s's cut short, "
		    "none", fx[i]);
		free(b);
	}
}

static void
test_fw(void)
{
	static const char	comma[] = "{\"executable\": {\"filename\": "
	    "\"/a,b\"}, \"nvram-template\": {\"filename\": \"/v\"}}";
	char	 code[VMB_PATH], vars[VMB_PATH], *b, *y;
	size_t	 n;

	b = slurp(FX("json"), &n);
	tally_check(b != NULL && vmo_firmware(b, n, code, vars) == 0 &&
	    strcmp(code, "/usr/share/qemu/edk2-x86_64-code.fd") == 0 &&
	    strcmp(vars, "/usr/share/qemu/edk2-i386-vars.fd") == 0,
	    "fw: the JSON's executable and nvram-template");
	tally_check(b != NULL && vmo_firmware(b, 120, code, vars) == -1 &&
	    vmo_firmware(comma, sizeof(comma) - 1, code, vars) == -1,
	    "fw: one cut short, or a comma in a path, refused");
	free(b);
	y = vmo_yaml("/c.fd", "/v.fd");
	tally_check(y != NULL && has(y, "\nconsole: serial\n") &&
	    has(y, "\nvars: /v.fd\n") && has(y, "\ndrive: if=pflash,unit=0,"
	    "format=raw,readonly=on,file=/c.fd\n") && has(y, "\nvga: none\n") &&
	    has(y, "\ndevice: virtio-rng-pci\n"),
	    "yaml: serial console, code read-only, vars, no VGA, RNG");
	free(y);
}

/*
 * One serve of dir, guestfwd's paths vmo_served's: req; the answer, NUL
 * ended.  *rc vmi_serve's.
 */
static char *
serve(const char *req, const char *dir, int *rc)
{
	const char	*paths[32];
	char		 out[96], *a, *list, *s;
	size_t		 n;
	int		 p[2], fd, np = 0;

	(void)snprintf(out, sizeof(out), "%s/out", tmp);
	if ((list = vmo_served()) == NULL || pipe(p) != 0 ||
	    (fd = open(out, O_RDWR | O_CREAT | O_TRUNC, 0600)) < 0)
		return (NULL);
	for (s = strtok(list, " "); s != NULL && np < 32; s = strtok(NULL, " "))
		paths[np++] = s;
	(void)write(p[1], req, strlen(req));
	(void)close(p[1]);
	*rc = vmi_serve(p[0], fd, dir, paths, np, 2000);
	(void)close(p[0]);
	(void)close(fd);
	free(list);
	a = slurp(out, &n);
	return (a);
}

/* path, a new file, s its text. */
static void
put(const char *path, const char *s)
{
	FILE	*f;

	if ((f = fopen(path, "w")) != NULL) {
		(void)fputs(s, f);
		(void)fclose(f);
	}
}

static void
test_serve(void)
{
	static const char	nf[] = "HTTP/1.0 404 Not Found\r\n"
	    "Content-Length: 0\r\nConnection: close\r\n\r\n";
	static const char *const	no[] = {
		"GET /secret HTTP/1.1\r\n\r\n",
		"GET /disklabel HTTP/1.1\r\n\r\n",
		"GET /pub/OpenBSD/8.0/amd64/../../../../install.conf "
		    "HTTP/1.1\r\n\r\n",
		"GET /install.conf/x HTTP/1.1\r\n\r\n",
		"GET /pub/OpenBSD/8.0/amd64/cdbr HTTP/1.1\r\n\r\n",
		"GET / HTTP/1.1\r\n\r\n",
		"POST /install.conf HTTP/1.1\r\n\r\n",
		"GET /install.conf HTTP/2\r\n\r\n"
	};
	char	d[96], p[192], *a, *l;
	size_t	i;
	int	rc, ok = 1;

	l = vmo_served();
	tally_check(has(l, "install.conf disklabel ") &&
	    has(l, " pub/OpenBSD/8.0/amd64/SHA256.sig ") &&
	    has(l, " pub/OpenBSD/8.0/amd64/index.txt ") &&
	    has(l, " pub/OpenBSD/8.0/amd64/bsd.rd ") &&
	    has(l, " pub/OpenBSD/8.0/amd64/base80.tgz ") &&
	    has(l, " pub/OpenBSD/8.0/amd64/BUILDINFO") && !has(l, "cdbr") &&
	    !has(l, "BOOTX64") && !has(l, "xbase"), "serve: its paths, "
	    "install.conf, disklabel, the sets' tree");
	free(l);
	(void)snprintf(d, sizeof(d), "%s/www", tmp);
	(void)snprintf(p, sizeof(p), "mkdir -p '%s/pub/OpenBSD/8.0/amd64'", d);
	if (system(p) != 0) {
		tally_fail("serve: no tree");
		return;
	}
	(void)snprintf(p, sizeof(p), "%s/install.conf", d);
	put(p, "System hostname = x\n");
	(void)snprintf(p, sizeof(p), "%s/secret", d);
	put(p, "no\n");
	(void)snprintf(p, sizeof(p), "%s/pub/OpenBSD/8.0/amd64/BUILDINFO", d);
	put(p, "Build date: 1791350754 - Wed Oct  7 05:25:54 UTC 2026\n");
	a = serve("GET /install.conf?path=8.0/amd64 HTTP/1.1\r\nHost: "
	    "10.0.2.2\r\n\r\n", d, &rc);
	tally_check(rc == 0 && has(a, "HTTP/1.0 200 OK\r\n") &&
	    has(a, "Content-Length: 20\r\n") && has(a,
	    "\r\n\r\nSystem hostname = x\n"), "serve: install.conf, the "
	    "installer's ?path= dropped");
	free(a);
	a = serve("GET /pub/OpenBSD/8.0/amd64/BUILDINFO HTTP/1.0\n\n", d, &rc);
	tally_check(rc == 0 && has(a, "Content-Length: 54\r\n") &&
	    has(a, "Build date: "), "serve: a set's path, its length");
	free(a);
	for (i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
		a = serve(no[i], d, &rc);
		if (rc != 1 || a == NULL || strcmp(a, nf) != 0) {
			ok = 0;
			tally_detail("%s: not 404", no[i]);
		}
		free(a);
	}
	tally_check(ok, "serve: not listed, listed but none, .., not GET, "
	    "not HTTP/1: 404");
}

int
main(void)
{
	char	cmd[96];

	tally_plan(23);
	if (mkdtemp(tmp) == NULL)
		tally_skip("mkdtemp: %s", strerror(errno));
	test_conf();
	test_iso();
	test_sums();
	test_prompt();
	test_fw();
	test_serve();
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
	(void)system(cmd);
	return (tally_done());
}
