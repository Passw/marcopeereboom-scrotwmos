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
 * plan_compute turns an answer and a blank disk into the ordered list
 * of steps that installs a bootable Void dom0: partition the disk, lay
 * a minimal base with a kernel and GRUB, write fstab, give the machine
 * its identity, and run installer/bits.sh to provision scrotwmos.  The
 * layout is the future-proof one -- an ESP and one root, /boot inside
 * the root -- so when LUKS lands the geometry does not move.  Computing
 * is pure and touches no disk; only plan_execute (elsewhere) runs it.
 */

#include "installer/install.h"

#include <ctype.h>
#include <err.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *
xasprintf(const char *fmt, ...)
{
	char	*s;
	va_list	 ap;

	va_start(ap, fmt);
	if (vasprintf(&s, fmt, ap) == -1)
		err(1, "vasprintf");
	va_end(ap);
	return (s);
}

static char *
xstrdup(const char *s)
{
	char	*p = strdup(s);

	if (p == NULL)
		err(1, "strdup");
	return (p);
}

static struct step *
plan_push(struct plan *p)
{
	struct step	*s;

	if (p->n == p->cap) {
		size_t	 ncap = p->cap ? p->cap * 2 : 16;
		void	*np = realloc(p->step, ncap * sizeof(*p->step));

		if (np == NULL)
			err(1, "realloc");
		p->step = np;
		p->cap = ncap;
	}
	s = &p->step[p->n++];
	memset(s, 0, sizeof(*s));
	return (s);
}

/*
 * A command step: desc, optional stdin, then a NULL-terminated argv.
 * Every argv string is copied, so the caller keeps ownership of what it
 * passes and frees its own temporaries.
 */
static void
step_cmd(struct plan *p, const char *desc, const char *input, ...)
{
	struct step	*s = plan_push(p);
	va_list		 ap;
	size_t		 argc = 0, i;
	const char	*a;

	va_start(ap, input);
	while ((a = va_arg(ap, const char *)) != NULL)
		argc++;
	va_end(ap);

	s->kind = STEP_CMD;
	s->desc = xstrdup(desc);
	s->input = input != NULL ? xstrdup(input) : NULL;
	s->argv = calloc(argc + 1, sizeof(*s->argv));
	if (s->argv == NULL)
		err(1, "calloc");

	va_start(ap, input);
	for (i = 0; i < argc; i++)
		s->argv[i] = xstrdup(va_arg(ap, const char *));
	va_end(ap);
}

/* A file-write step.  It takes ownership of the path and content. */
static void
step_write(struct plan *p, const char *desc, char *path, char *content,
    unsigned int mode)
{
	struct step	*s = plan_push(p);

	s->kind = STEP_WRITE;
	s->desc = xstrdup(desc);
	s->path = path;
	s->content = content;
	s->mode = mode;
}

char *
part_name(const char *disk, int n)
{
	size_t	len = strlen(disk);
	int	digit = len > 0 && isdigit((unsigned char)disk[len - 1]);

	return (xasprintf("%s%s%d", disk, digit ? "p" : "", n));
}

int
plan_compute(const struct install_answer *ans, const char *disk,
    const char *target, const char *bits_path, struct plan *p)
{
	char	*esp = part_name(disk, 1);
	char	*root = part_name(disk, 2);
	char	*efidir = xasprintf("%s/boot/efi", target);
	char	*keydir = xasprintf("%s/var/db/xbps/keys", target);
	char	*devdir = xasprintf("%s/dev", target);
	char	*procdir = xasprintf("%s/proc", target);
	char	*sysdir = xasprintf("%s/sys", target);
	char	*resolv = xasprintf("%s/etc/resolv.conf", target);
	char	*zone = xasprintf("/usr/share/zoneinfo/%s", ans->timezone);
	char	*envuser = xasprintf("SWM_USER=%s", ans->user);
	char	*envkbd = xasprintf("SWM_KEYBOARD=%s", ans->keyboard);

	memset(p, 0, sizeof(*p));

	/*
	 * The disk: a GPT with an ESP and one root, /boot on the root.
	 * sfdisk reads this layout on stdin (sgdisk/parted are not on the
	 * box); the ESP is a fixed 512 MiB and root takes the rest.
	 */
	step_cmd(p, "partition the disk (GPT: ESP + root)",
	    "label: gpt\n"
	    "size=512MiB, type=uefi, name=\"EFI System\"\n"
	    "type=linux, name=\"" INSTALL_LABEL_ROOT "\"\n",
	    "sfdisk", disk, (char *)NULL);

	step_cmd(p, "format the ESP (vfat)", NULL,
	    "mkfs.vfat", "-F", "32", "-n", INSTALL_LABEL_ESP, esp,
	    (char *)NULL);
	/*
	 * GRUB reads /boot from this root, so the xfs must use only
	 * features GRUB understands.  mkfs.xfs turns on newer incompat
	 * superblock features by default (exchange-range, parent
	 * pointers, 64-bit extent counters); GRUB 2.12 rejects an xfs
	 * that carries them with "unsupported incompatible features" and
	 * grub-install fails with "unknown filesystem".  Turn those three
	 * off; what remains (ftype, sparse inodes, bigtime, and the
	 * read-only-compat finobt/rmapbt/reflink) GRUB reads.  This is the
	 * same fs GRUB will read from inside the LUKS root later.
	 */
	step_cmd(p, "format the root (xfs, GRUB-readable feature set)", NULL,
	    "mkfs.xfs", "-q", "-f", "-i", "exchange=0,nrext64=0",
	    "-n", "parent=0", "-L", INSTALL_LABEL_ROOT, root,
	    (char *)NULL);

	step_cmd(p, "mount the root", NULL,
	    "mount", root, target, (char *)NULL);
	step_cmd(p, "make the ESP mountpoint", NULL,
	    "mkdir", "-p", efidir, (char *)NULL);
	step_cmd(p, "mount the ESP", NULL,
	    "mount", esp, efidir, (char *)NULL);

	/*
	 * Seed the repo signing keys into the target before installing,
	 * or xbps-install -y still stops to ask about trusting them.
	 */
	step_cmd(p, "make the xbps key directory", NULL,
	    "mkdir", "-p", keydir, (char *)NULL);
	step_cmd(p, "seed the repo signing keys", NULL,
	    "cp", "-a", "/var/db/xbps/keys/.", keydir, (char *)NULL);

	step_cmd(p, "install the base, a kernel and GRUB", NULL,
	    "xbps-install", "-S", "-y", "-r", target, "-R", ans->repo,
	    "base-system", "grub-x86_64-efi", (char *)NULL);

	/* The chroot needs the kernel interfaces bound in. */
	step_cmd(p, "bind /dev into the target", NULL,
	    "mount", "--rbind", "/dev", devdir, (char *)NULL);
	step_cmd(p, "bind /proc into the target", NULL,
	    "mount", "--rbind", "/proc", procdir, (char *)NULL);
	step_cmd(p, "bind /sys into the target", NULL,
	    "mount", "--rbind", "/sys", sysdir, (char *)NULL);
	step_cmd(p, "carry resolv.conf in for the chroot's network", NULL,
	    "cp", "/etc/resolv.conf", resolv, (char *)NULL);

	/*
	 * fstab and the bootloader reference the filesystem labels, not
	 * UUIDs, so nothing here depends on a value a command produced.
	 */
	step_write(p, "write fstab (by label)",
	    xasprintf("%s/etc/fstab", target),
	    xstrdup("# /etc/fstab -- generated by swmtool install\n"
	    "LABEL=" INSTALL_LABEL_ROOT "  /          xfs   defaults"
	    "          0 1\n"
	    "LABEL=" INSTALL_LABEL_ESP "        /boot/efi  vfat  "
	    "defaults,noatime  0 2\n"),
	    0644);
	step_write(p, "write the hostname",
	    xasprintf("%s/etc/hostname", target),
	    xasprintf("%s\n", ans->hostname), 0644);

	/*
	 * A controlled /etc/default/grub, so grub-mkconfig produces a
	 * deterministic grub.cfg (reproducibility) and, when the answer
	 * asks for it, a serial console -- kept alongside tty0 so real
	 * glass still works, and mirrored to the GRUB menu for a headless
	 * box.  Written before grub-mkconfig so it is picked up.
	 */
	{
		const char	*sc = ans->serial_console;
		char		*cons = sc != NULL ?
		    xasprintf(" console=tty0 console=%s", sc) : xstrdup("");
		const char	*term = sc != NULL ? "serial console" : "console";
		char		*scmd = sc != NULL ? xstrdup(
		    "GRUB_SERIAL_COMMAND=\"serial --unit=0 --speed=115200\"\n") :
		    xstrdup("");

		step_write(p, "write /etc/default/grub",
		    xasprintf("%s/etc/default/grub", target),
		    xasprintf(
		    "# /etc/default/grub -- generated by swmtool install\n"
		    "GRUB_DEFAULT=0\n"
		    "GRUB_TIMEOUT=2\n"
		    "GRUB_DISTRIBUTOR=\"scrotwmos\"\n"
		    "GRUB_CMDLINE_LINUX_DEFAULT=\"loglevel=4%s\"\n"
		    "GRUB_CMDLINE_LINUX=\"\"\n"
		    "GRUB_TERMINAL_INPUT=\"%s\"\n"
		    "GRUB_TERMINAL_OUTPUT=\"%s\"\n"
		    "%s", cons, term, term, scmd), 0644);
		free(cons);
		free(scmd);
	}

	step_cmd(p, "install GRUB to the ESP", NULL,
	    "chroot", target, "grub-install", "--target=x86_64-efi",
	    "--efi-directory=/boot/efi", "--bootloader-id=Void",
	    "--removable", (char *)NULL);
	step_cmd(p, "generate grub.cfg", NULL,
	    "chroot", target, "grub-mkconfig", "-o", "/boot/grub/grub.cfg",
	    (char *)NULL);
	step_cmd(p, "reconfigure the base (kernel, initramfs)", NULL,
	    "chroot", target, "xbps-reconfigure", "-fa", (char *)NULL);

	step_cmd(p, "set the timezone", NULL,
	    "chroot", target, "ln", "-sf", zone, "/etc/localtime",
	    (char *)NULL);

	/*
	 * Identity is the tool's, not the bits script's: create the kvm
	 * group and the login user in the target, set the crypt(3) hash.
	 */
	step_cmd(p, "create the kvm group", NULL,
	    "chroot", target, "groupadd", "-f", "kvm", (char *)NULL);
	step_cmd(p, "create the login user", NULL,
	    "chroot", target, "useradd", "-m", "-G", "kvm,wheel",
	    "-s", "/bin/sh", ans->user, (char *)NULL);
	step_cmd(p, "set the login password (hash)", NULL,
	    "chroot", target, "usermod", "-p", ans->password_hash,
	    ans->user, (char *)NULL);

	/*
	 * Provision scrotwmos with the one bits script, told the user and
	 * the keyboard through the environment it already reads.  Run it
	 * through sh rather than exec'ing it, so it does not depend on an
	 * execute bit that a copy or an install may not carry.
	 */
	step_cmd(p, "provision scrotwmos (bits.sh)", NULL,
	    "env", envuser, envkbd, "sh", bits_path, target, (char *)NULL);

	/*
	 * Record exactly which packages this install resolved to, so the
	 * tree it produced is auditable and replayable -- the base repo
	 * floats, so the answer file alone does not pin the output.  The
	 * manifest lands in the config dir bits.sh just created.
	 */
	step_cmd(p, "record the package manifest", NULL,
	    "chroot", target, "xbps-query", "-l", (char *)NULL);
	p->step[p->n - 1].outpath =
	    xasprintf("%s/etc/scrotwmos/install-manifest.txt", target);

	/*
	 * The last chroot step (the manifest) may still be releasing the
	 * tree when this runs; retry the unmount a few times against that
	 * transient EBUSY rather than fail the whole install.
	 */
	step_cmd(p, "unmount the target", NULL,
	    "umount", "-R", target, (char *)NULL);
	p->step[p->n - 1].retries = 10;

	free(esp);
	free(root);
	free(efidir);
	free(keydir);
	free(devdir);
	free(procdir);
	free(sysdir);
	free(resolv);
	free(zone);
	free(envuser);
	free(envkbd);
	return (0);
}

void
plan_render(const struct plan *p, FILE *out)
{
	size_t	 i, j;

	for (i = 0; i < p->n; i++) {
		const struct step	*s = &p->step[i];

		fprintf(out, "%2zu. %s\n", i + 1, s->desc);
		if (s->kind == STEP_CMD) {
			fprintf(out, "      $");
			for (j = 0; s->argv[j] != NULL; j++)
				fprintf(out, " %s", s->argv[j]);
			if (s->outpath != NULL)
				fprintf(out, " > %s", s->outpath);
			fprintf(out, "\n");
			if (s->input != NULL)
				fprintf(out, "      (stdin: %zu bytes)\n",
				    strlen(s->input));
		} else {
			fprintf(out, "      > %s (mode %04o, %zu bytes)\n",
			    s->path, s->mode, strlen(s->content));
		}
	}
}

void
plan_free(struct plan *p)
{
	size_t	 i, j;

	for (i = 0; i < p->n; i++) {
		struct step	*s = &p->step[i];

		free(s->desc);
		free(s->input);
		free(s->outpath);
		free(s->path);
		free(s->content);
		if (s->argv != NULL) {
			for (j = 0; s->argv[j] != NULL; j++)
				free(s->argv[j]);
			free(s->argv);
		}
	}
	free(p->step);
	memset(p, 0, sizeof(*p));
}
