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
 * test_plan — the install plan is a pure function of the answer and the
 * disk, so the whole of it is checked here without a disk in sight: the
 * partition layout, the labelled filesystems, the base install, the
 * bootloader, fstab by label, the identity steps, the bits handoff, and
 * that they come in an order a real install could run.  Links plan.c,
 * answer.c and conflex.c; the run sits under a watchdog.
 */

#include "installer/install.h"

#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	20

static int	failures;
static int	tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* First command step whose argv[0] is prog, or -1. */
static int
find_cmd(const struct plan *p, const char *prog)
{
	size_t	i;

	for (i = 0; i < p->n; i++)
		if (p->step[i].kind == STEP_CMD &&
		    strcmp(p->step[i].argv[0], prog) == 0)
			return ((int)i);
	return (-1);
}

/* First "chroot <target> <sub> ..." step, or -1. */
static int
find_chroot(const struct plan *p, const char *sub)
{
	size_t	i;

	for (i = 0; i < p->n; i++) {
		const struct step	*s = &p->step[i];

		if (s->kind == STEP_CMD && strcmp(s->argv[0], "chroot") == 0 &&
		    s->argv[1] != NULL && s->argv[2] != NULL &&
		    strcmp(s->argv[2], sub) == 0)
			return ((int)i);
	}
	return (-1);
}

/* First write step whose path contains suffix, or -1. */
static int
find_write(const struct plan *p, const char *suffix)
{
	size_t	i;

	for (i = 0; i < p->n; i++)
		if (p->step[i].kind == STEP_WRITE &&
		    strstr(p->step[i].path, suffix) != NULL)
			return ((int)i);
	return (-1);
}

static int
cmd_has(const struct step *s, const char *arg)
{
	size_t	j;

	for (j = 0; s->argv[j] != NULL; j++)
		if (strcmp(s->argv[j], arg) == 0)
			return (1);
	return (0);
}

static struct install_answer *
answer_from(const char *body)
{
	static struct install_answer	ans;
	char				 path[] = "/tmp/planans.XXXXXX";
	int				 fd;
	FILE				*f;

	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	f = fdopen(fd, "w");
	if (f == NULL)
		err(1, "fdopen");
	if (fputs(body, f) == EOF || fclose(f) != 0)
		err(1, "write");
	if (answer_parse(path, &ans) != 0)
		errx(1, "answer_parse failed unexpectedly");
	unlink(path);
	return (&ans);
}

static const char *good =
	"keyboard = us\n"
	"disk = largest-nvme\n"		/* plan_compute takes the disk arg */
	"hostname = echo\n"
	"user = marco\n"
	"password_hash = $6$abc$def\n"
	"timezone = UTC\n";

int
main(void)
{
	struct install_answer	*ans;
	struct plan		 p;
	struct sigaction	 sa;
	char			*s;
	int			 i_part, i_mkroot, i_xbps, i_grub, i_bits;
	int			 i_umount, i_user, i_fstab;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	/* --- part_name, the pure bit --- */
	s = part_name("/dev/sda", 1);
	check(strcmp(s, "/dev/sda1") == 0, "sda partition 1 is sda1");
	free(s);
	s = part_name("/dev/sda", 2);
	check(strcmp(s, "/dev/sda2") == 0, "sda partition 2 is sda2");
	free(s);
	s = part_name("/dev/nvme0n1", 2);
	check(strcmp(s, "/dev/nvme0n1p2") == 0,
	    "nvme0n1 partition 2 is nvme0n1p2 (digit tail takes 'p')");
	free(s);
	s = part_name("/dev/vda", 1);
	check(strcmp(s, "/dev/vda1") == 0, "vda partition 1 is vda1");
	free(s);

	ans = answer_from(good);
	check(plan_compute(ans, "/dev/vda", "/mnt", "installer/bits.sh",
	    &p) == 0, "plan_compute succeeds");

	/* --- partition --- */
	i_part = find_cmd(&p, "sfdisk");
	check(i_part >= 0 && cmd_has(&p.step[i_part], "/dev/vda") &&
	    p.step[i_part].input != NULL &&
	    strstr(p.step[i_part].input, "label: gpt") != NULL,
	    "sfdisk partitions /dev/vda from a GPT layout on stdin");
	check(strstr(p.step[i_part].input, "size=512MiB") != NULL &&
	    strstr(p.step[i_part].input, "type=uefi") != NULL,
	    "the layout is a 512 MiB ESP and a root -- no separate /boot");

	/* --- the two filesystems, by label --- */
	check(find_cmd(&p, "mkfs.vfat") >= 0 &&
	    cmd_has(&p.step[find_cmd(&p, "mkfs.vfat")], "/dev/vda1") &&
	    cmd_has(&p.step[find_cmd(&p, "mkfs.vfat")], INSTALL_LABEL_ESP),
	    "the ESP is vfat, on vda1, labelled ESP");
	i_mkroot = find_cmd(&p, "mkfs.xfs");
	check(i_mkroot >= 0 && cmd_has(&p.step[i_mkroot], "/dev/vda2") &&
	    cmd_has(&p.step[i_mkroot], INSTALL_LABEL_ROOT),
	    "the root is xfs, on vda2, labelled void-root");
	/* The xfs must stay GRUB-readable: no exchrange/parent/nrext64. */
	check(i_mkroot >= 0 && cmd_has(&p.step[i_mkroot], "exchange=0,nrext64=0")
	    && cmd_has(&p.step[i_mkroot], "parent=0"),
	    "the root xfs disables the incompat features GRUB cannot read");

	/* --- the base install --- */
	i_xbps = find_cmd(&p, "xbps-install");
	check(i_xbps >= 0 && cmd_has(&p.step[i_xbps], "base-system") &&
	    cmd_has(&p.step[i_xbps], "grub-x86_64-efi") &&
	    cmd_has(&p.step[i_xbps], "/mnt") &&
	    cmd_has(&p.step[i_xbps], INSTALL_REPO_DEFAULT),
	    "xbps installs base-system + grub into /mnt from the repo");

	/* --- fstab by label, not UUID --- */
	i_fstab = find_write(&p, "/etc/fstab");
	check(i_fstab >= 0 &&
	    strstr(p.step[i_fstab].content, "LABEL=" INSTALL_LABEL_ROOT) &&
	    strstr(p.step[i_fstab].content, "LABEL=" INSTALL_LABEL_ESP),
	    "fstab references the filesystem labels, not UUIDs");
	check(find_write(&p, "/etc/hostname") >= 0 &&
	    strstr(p.step[find_write(&p, "/etc/hostname")].content, "echo"),
	    "the hostname is written");

	/* --- bootloader: GRUB, removable, Void --- */
	i_grub = find_chroot(&p, "grub-install");
	check(i_grub >= 0 && cmd_has(&p.step[i_grub], "--removable") &&
	    cmd_has(&p.step[i_grub], "--bootloader-id=Void"),
	    "GRUB is installed to the ESP, removable, id Void");
	check(find_chroot(&p, "grub-mkconfig") >= 0,
	    "grub.cfg is generated");
	check(find_chroot(&p, "xbps-reconfigure") >= 0,
	    "the base is reconfigured (kernel + initramfs hooks)");

	/* --- identity is the tool's --- */
	check(find_chroot(&p, "groupadd") >= 0, "the kvm group is created");
	i_user = find_chroot(&p, "useradd");
	check(i_user >= 0 && cmd_has(&p.step[i_user], "marco") &&
	    cmd_has(&p.step[i_user], "kvm,wheel"),
	    "the login user is created in kvm and wheel");
	check(find_chroot(&p, "usermod") >= 0 &&
	    cmd_has(&p.step[find_chroot(&p, "usermod")], "$6$abc$def"),
	    "the password hash is set");

	/* --- bits handoff carries user + keyboard --- */
	i_bits = find_cmd(&p, "env");
	check(i_bits >= 0 && cmd_has(&p.step[i_bits], "SWM_USER=marco") &&
	    cmd_has(&p.step[i_bits], "SWM_KEYBOARD=us") &&
	    cmd_has(&p.step[i_bits], "installer/bits.sh") &&
	    cmd_has(&p.step[i_bits], "/mnt"),
	    "bits.sh runs on /mnt with the user and keyboard in its env");

	/* --- order: a real install could run it front to back --- */
	i_umount = find_cmd(&p, "umount");
	check(i_part < i_mkroot && i_mkroot < i_xbps && i_xbps < i_grub &&
	    i_grub < i_user && i_user < i_bits && i_bits < i_umount,
	    "partition < mkfs < base < grub < user < bits < umount");
	check(i_umount == (int)p.n - 1, "the unmount is the last step");

	/*
	 * Mount ordering: the base must never be laid into an unmounted
	 * target (which would install onto the live filesystem and leave
	 * the disk empty).  The root is formatted, then mounted, then the
	 * base installed; the ESP mountpoint is made and mounted first too.
	 */
	{
		int	i_mroot = -1, i_mesp = -1, i_mkefi = -1;
		size_t	k;

		for (k = 0; k < p.n; k++) {
			struct step	*st = &p.step[k];

			if (st->kind != STEP_CMD)
				continue;
			if (strcmp(st->argv[0], "mount") == 0 &&
			    cmd_has(st, "/dev/vda2") && cmd_has(st, "/mnt"))
				i_mroot = (int)k;
			else if (strcmp(st->argv[0], "mount") == 0 &&
			    cmd_has(st, "/dev/vda1"))
				i_mesp = (int)k;
			else if (strcmp(st->argv[0], "mkdir") == 0 &&
			    cmd_has(st, "/mnt/boot/efi"))
				i_mkefi = (int)k;
		}
		check(i_mroot >= 0 && i_mkroot < i_mroot && i_mroot < i_xbps,
		    "root is formatted, then mounted, then the base installed");
		check(i_mesp >= 0 && i_mkefi >= 0 && i_mkefi < i_mesp &&
		    i_mesp < i_xbps,
		    "the ESP is made and mounted before the base install");
	}

	/* The resolved package manifest is captured (reproducibility). */
	{
		int	im = find_chroot(&p, "xbps-query");

		check(im >= 0 && p.step[im].outpath != NULL &&
		    strstr(p.step[im].outpath, "install-manifest") != NULL,
		    "the resolved package manifest is captured to a file");
	}

	/* A controlled /etc/default/grub; no serial without the answer key. */
	{
		int	ig = find_write(&p, "/etc/default/grub");

		check(ig >= 0 &&
		    strstr(p.step[ig].content, "GRUB_DISTRIBUTOR=\"scrotwmos\"")
		    && strstr(p.step[ig].content, "console=ttyS") == NULL,
		    "a controlled /etc/default/grub, no serial by default");
		/* It must precede grub-mkconfig so it is picked up. */
		check(ig < find_chroot(&p, "grub-mkconfig"),
		    "/etc/default/grub is written before grub-mkconfig");
	}

	plan_free(&p);
	answer_free(ans);	/* answer_from reuses one static; free before reuse */

	/* With serial_console set, the console rides onto the kernel cmdline. */
	{
		struct install_answer	*ans2 = answer_from(
		    "keyboard = us\ndisk = largest\nhostname = h\nuser = u\n"
		    "password_hash = $6$a$b\ntimezone = UTC\n"
		    "serial_console = ttyS0,115200\n");
		struct plan		 sp;
		int			 ig;

		check(plan_compute(ans2, "/dev/vda", "/mnt", "b", &sp) == 0,
		    "plan_compute succeeds with a serial console");
		ig = find_write(&sp, "/etc/default/grub");
		check(ig >= 0 &&
		    strstr(sp.step[ig].content, "console=ttyS0,115200") &&
		    strstr(sp.step[ig].content, "GRUB_SERIAL_COMMAND"),
		    "serial_console adds console=ttyS0 and a GRUB serial command");
		plan_free(&sp);
		answer_free(ans2);
	}

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
