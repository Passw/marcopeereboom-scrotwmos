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
 * openbsd-8.0's pieces, no build run (vm_image_openbsd.c runs one): the
 * files fetched, SHA256.sig checked by OpenBSD 8.0's signify key
 * (vm_image_openbsd/openbsd-80-base.pub, as openbsd.org/80.html and
 * src/etc/signify list it), the autoinstall's answers and disklabel
 * template, the ISO's boot.conf, the install's prompt found on the
 * serial console, qemu's OVMF read from its firmware JSON, and the
 * image's YAML.
 */

#include "installer/vm.h"
#include "lib/libsignify/verify.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VMO_SIG_MAX	65536		/* SHA256.sig's bytes */

/*
 * The ISO's (cdbr, cdboot, BOOTX64.EFI, bsd.rd) and the install's: the
 * kernels, the sets but X's and the games, BUILDINFO, which the install
 * wants listed too.
 */
const char *const	vmo_files[VMO_NFILES] = {
	"cdbr", "cdboot", "BOOTX64.EFI", "bsd.rd", "bsd", "bsd.mp",
	"base80.tgz", "comp80.tgz", "man80.tgz", "BUILDINFO"
};

/* The sets' directory's files the install reads, guestfwd's. */
const char *const	vmo_tree[VMO_NTREE] = {
	"SHA256.sig", "index.txt", "bsd", "bsd.mp", "bsd.rd", "base80.tgz",
	"comp80.tgz", "man80.tgz", "BUILDINFO"
};

/*
 * Each answer a question's words (autoinstall(8)): root's password
 * locked, its key the build's alone (the prep boot's, taken out
 * there), com0 the console, no user (the seed makes one), sd0 GPT
 * under UEFI with the template's layout, the sets by HTTP from qemu's
 * guestfwd, X's and the games not.  The installer's fw_update has no
 * answer: it runs, from firmware.openbsd.org.
 */
static const char	conf_head[] =
	"System hostname = openbsd\n"
	"Password for root account = *************\n";

static const char	conf_tail[] =
	"Start sshd(8) by default = yes\n"
	"Allow root ssh login = prohibit-password\n"
	"Do you expect to run the X Window System = no\n"
	"Change the default console to com0 = yes\n"
	"Which speed should com0 use = 115200\n"
	"Setup a user = no\n"
	"What timezone are you in = UTC\n"
	"Which disk is the root disk = sd0\n"
	"URL to autopartitioning template for disklabel = "
	    "http://10.0.2.2/disklabel\n"
	"Location of sets = http\n"
	"HTTP proxy URL = none\n"
	"HTTP Server = 10.0.2.2\n"
	"Server directory = " VMO_SETS "\n"
	"Set name(s) = -x* -game*\n";

/* / and /usr on one, swap, /home last: a clone's disk grows it. */
const char	vmo_disklabel[] =
	"/\t8G\n"
	"swap\t512M\n"
	"/home\t1G-*\n";

/*
 * The ISO's tree, each a fetched file and its path: BIOS's El Torito
 * image cdbr, which loads /cdboot; UEFI's BOOTX64.EFI in efi.img's
 * tree; bsd.rd where boot.conf says.
 */
const char *const	vmo_iso[VMO_NISO][2] = {
	{ "cdboot", "iso/cdboot" },
	{ "cdbr", "iso/8.0/amd64/cdbr" },
	{ "cdboot", "iso/8.0/amd64/cdboot" },
	{ "bsd.rd", "iso/8.0/amd64/bsd.rd" },
	{ "BOOTX64.EFI", "efi/EFI/BOOT/BOOTX64.EFI" }
};

/* BIOS's cdboot and UEFI's BOOTX64.EFI read it alike. */
const char	vmo_boot_conf[] =
	"stty com0 115200\n"
	"set tty com0\n"
	"set image /8.0/amd64/bsd.rd\n";

char *
vmo_served(void)
{
	FILE	*f;
	char	*b = NULL;
	size_t	 n = 0, i;

	if ((f = open_memstream(&b, &n)) == NULL)
		return (NULL);
	(void)fputs("install.conf disklabel", f);
	for (i = 0; i < VMO_NTREE; i++)
		fprintf(f, " " VMO_SETS "/%s", vmo_tree[i]);
	if (fclose(f) != 0) {
		free(b);
		return (NULL);
	}
	return (b);
}

char *
vmo_install_conf(const char *rootkey)
{
	char	*s;

	if (strpbrk(rootkey, "\r\n") != NULL)
		return (NULL);
	if (asprintf(&s, "%sPublic ssh key for root account = %s\n%s",
	    conf_head, rootkey, conf_tail) < 0)
		return (NULL);
	return (s);
}

char *
vmo_index(void)
{
	FILE	*f;
	char	*b = NULL;
	size_t	 n = 0, i;

	if ((f = open_memstream(&b, &n)) == NULL)
		return (NULL);
	/* The installer takes each line's last word. */
	for (i = 0; i < VMO_NTREE; i++)
		fprintf(f, "- %s\n", vmo_tree[i]);
	if (fclose(f) != 0) {
		free(b);
		return (NULL);
	}
	return (b);
}

int
vmo_sums(const char *pub, const char *sig, char hex[VMO_NFILES][SHA256_HEX],
    char *err, size_t errlen)
{
	char	*b, *msg;
	ssize_t	 r;
	size_t	 n = 0, i;
	int	 fd, rc = -1;

	if ((fd = open(sig, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		(void)snprintf(err, errlen, "%s: %s", sig, strerror(errno));
		return (-1);
	}
	if ((b = malloc(VMO_SIG_MAX + 1)) == NULL) {
		(void)snprintf(err, errlen, "%s", strerror(errno));
		(void)close(fd);
		return (-1);
	}
	while (n <= VMO_SIG_MAX && (r = read(fd, b + n, VMO_SIG_MAX + 1 -
	    n)) != 0) {
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			(void)snprintf(err, errlen, "%s: %s", sig,
			    strerror(errno));
			goto out;
		}
		n += (size_t)r;
	}
	if (n > VMO_SIG_MAX) {
		(void)snprintf(err, errlen, "%s: too big", sig);
		goto out;
	}
	b[n] = '\0';
	/* signify -e's: a comment, the signature, then the text signed. */
	if (strncmp(b, "untrusted comment: ", 19) != 0 ||
	    (msg = strchr(b, '\n')) == NULL ||
	    (msg = strchr(msg + 1, '\n')) == NULL) {
		(void)snprintf(err, errlen, "%s: not signify's", sig);
		goto out;
	}
	msg++;
	if (signify_verify(pub, fd, sig, (const uint8_t *)msg,
	    n - (size_t)(msg - b), err, errlen) != 0)
		goto out;
	for (i = 0; i < VMO_NFILES; i++)
		if (vmi_sum(msg, n - (size_t)(msg - b), vmo_files[i],
		    hex[i]) != 0) {
			(void)snprintf(err, errlen, "%s: no one sha256 of %s",
			    sig, vmo_files[i]);
			goto out;
		}
	rc = 0;
out:
	free(b);
	(void)close(fd);
	return (rc);
}

int
vmo_match(struct vmo_match *m, const char *buf, size_t n)
{
	const size_t	keep = sizeof(VMO_PROMPT) - 2;	/* length - 1 */
	size_t		k;

	while (n > 0) {
		k = n < sizeof(m->b) - m->n ? n : sizeof(m->b) - m->n;
		memcpy(m->b + m->n, buf, k);
		m->n += k;
		buf += k;
		n -= k;
		if (memmem(m->b, m->n, VMO_PROMPT, keep + 1) != NULL)
			return (1);
		/* What could start the prompt kept; NULs no matter. */
		if (m->n > keep) {
			memmove(m->b, m->b + m->n - keep, keep);
			m->n = keep;
		}
	}
	return (0);
}

/*
 * After key (a quoted JSON key) in json: the first "filename" key's
 * string, into out (n bytes).  0, or -1.
 */
static int
json_file(const char *json, size_t len, const char *key, char *out,
    size_t n)
{
	const char	*p, *end = json + len, *e;

	if ((p = memmem(json, len, key, strlen(key))) == NULL ||
	    (p = memmem(p, (size_t)(end - p), "\"filename\"", 10)) == NULL)
		return (-1);
	for (p += 10; p < end && (*p == ' ' || *p == '\t' || *p == '\n' ||
	    *p == '\r'); p++)
		;
	if (p >= end || *p++ != ':')
		return (-1);
	for (; p < end && (*p == ' ' || *p == '\t' || *p == '\n' ||
	    *p == '\r'); p++)
		;
	if (p >= end || *p++ != '"' || (e = memchr(p, '"', (size_t)(end -
	    p))) == NULL || (size_t)(e - p) >= n || e == p || *p != '/' ||
	    memchr(p, '\\', (size_t)(e - p)) != NULL)
		return (-1);
	memcpy(out, p, (size_t)(e - p));
	out[e - p] = '\0';
	/* A word qemu takes whole, as vmb_word_ok. */
	return (strpbrk(out, ", \t\n'\"\\") == NULL ? 0 : -1);
}

int
vmo_firmware(const char *json, size_t n, char code[VMB_PATH],
    char vars[VMB_PATH])
{
	if (json_file(json, n, "\"executable\"", code, VMB_PATH) != 0 ||
	    json_file(json, n, "\"nvram-template\"", vars, VMB_PATH) != 0)
		return (-1);
	return (0);
}

char *
vmo_yaml(const char *code, const char *vars)
{
	char	*s;

	if (asprintf(&s, "# " VMO_NAME ": UEFI, its vars the VM's own (vars: "
	    "create's copy); console com0\n"
	    "console: serial\n"
	    "vars: %s\n"
	    "drive: if=pflash,unit=0,format=raw,readonly=on,file=%s\n"
	    "vga: none\n"
	    "device: virtio-rng-pci\n"
	    "rtc: base=utc\n", vars, code) < 0)
		return (NULL);
	return (s);
}
