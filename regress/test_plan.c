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
#include <fcntl.h>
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

/* First command step with arg among its argv, or -1. */
static int
find_arg(const struct plan *p, const char *arg)
{
	size_t	i;

	for (i = 0; i < p->n; i++)
		if (p->step[i].kind == STEP_CMD && cmd_has(&p->step[i], arg))
			return ((int)i);
	return (-1);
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

/* byol: the full base with a login user -- exercises base-system, useradd
 * and chpasswd.  The dom0 desert is a separate case at the end. */
static const char *good =
	"base = byol\n"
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
	    NULL, NULL, &p) == 0, "plan_compute succeeds");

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
	{
		int	id = find_arg(&p, "/etc/sv/dhcpcd");

		check(id >= 0 && strcmp(p.step[id].argv[0], "chroot") == 0 &&
		    cmd_has(&p.step[id], "ln") &&
		    cmd_has(&p.step[id], "/etc/runit/runsvdir/default/dhcpcd"),
		    "byol enables the dhcpcd runit service");
	}
	{
		/* The hash is set via chpasswd on stdin, never in argv. */
		int	ip = find_chroot(&p, "chpasswd");

		check(ip >= 0 && cmd_has(&p.step[ip], "--encrypted") &&
		    p.step[ip].input != NULL &&
		    strstr(p.step[ip].input, "$6$abc$def") != NULL &&
		    p.step[ip].secret == 1,
		    "the password hash is set via chpasswd stdin (secret, off argv)");
		check(!cmd_has(&p.step[ip], "$6$abc$def"),
		    "the password hash is never in argv");
	}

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

	/*
	 * The repo keys are seeded before the base install, and no key
	 * stops it: the step's script, run on an empty key directory,
	 * fails and copies nothing; run on one key, it copies it.
	 */
	{
		char		 src[] = "/tmp/keys-src.XXXXXX";
		char		 dst[] = "/tmp/keys-dst.XXXXXX";
		char		 cmd[512], f[128];
		size_t		 k;
		int		 i_seed = -1, fd, e1 = -1, e2 = -1;

		for (k = 0; k < p.n; k++)
			if (p.step[k].kind == STEP_CMD &&
			    strcmp(p.step[k].argv[0], "sh") == 0 &&
			    p.step[k].argv[2] != NULL &&
			    strcmp(p.step[k].argv[2], KEYS_SEED_SCRIPT) == 0)
				i_seed = (int)k;
		check(i_seed >= 0 && i_seed < i_xbps,
		    "the repo keys are seeded before the base install");
		if (mkdtemp(src) != NULL && mkdtemp(dst) != NULL) {
			(void)snprintf(cmd, sizeof(cmd), "sh -c '%s' seed %s %s "
			    "2>/dev/null", KEYS_SEED_SCRIPT, src, dst);
			e1 = system(cmd);
			(void)snprintf(f, sizeof(f), "%s/void.plist", src);
			if ((fd = open(f, O_WRONLY | O_CREAT, 0644)) >= 0)
				(void)close(fd);
			e2 = system(cmd);
			(void)snprintf(f, sizeof(f), "%s/void.plist", dst);
			check(e1 != 0 && e2 == 0 && access(f, F_OK) == 0,
			    "no repo key stops the seeding; one key is copied");
			(void)snprintf(cmd, sizeof(cmd), "rm -rf %s %s", src,
			    dst);
			(void)system(cmd);
		} else
			check(0, "no repo key stops the seeding (mkdtemp)");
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

	/* --- dom0 (the desert): the default base, no base-system, no user --- */
	{
		struct install_answer	*da = answer_from(
		    "base = dom0\nkeyboard = us\ndisk = largest\n"
		    "timezone = UTC\n");
		struct plan		 dp;
		int			 dx, db;

		check(plan_compute(da, "/dev/vda", "/mnt", "b", NULL, NULL,
		    &dp) == 0, "dom0 plan_compute succeeds");
		dx = find_cmd(&dp, "xbps-install");
		check(dx >= 0 && cmd_has(&dp.step[dx], "base-files") &&
		    cmd_has(&dp.step[dx], "runit-void") &&
		    !cmd_has(&dp.step[dx], "base-system"),
		    "dom0 lays the desert (base-files/runit-void), not base-system");
		/* dracut (linux-base) shells out to bash + find/xargs to build
		 * the initramfs; without them the kernel panics with no root fs.
		 * kbd (openvt) launches the compositor's VT.  Guard the whole
		 * dracut/boot toolset so a trim can't silently re-break boot. */
		check(cmd_has(&dp.step[dx], "bash") &&
		    cmd_has(&dp.step[dx], "findutils") &&
		    cmd_has(&dp.step[dx], "kmod") &&
		    cmd_has(&dp.step[dx], "kbd") &&
		    cmd_has(&dp.step[dx], "linux-base") &&
		    cmd_has(&dp.step[dx], "grub-x86_64-efi"),
		    "dom0 carries the dracut/boot toolset (bash, findutils, kmod, kbd)");
		/* dom0 is musl (byol=glibc); musl pins the foundation, tzdata
		 * backs the timezone symlink step (without it /etc/localtime
		 * dangles and silently -> UTC).  Both were holes found the hard
		 * way; keep them pinned. */
		check(cmd_has(&dp.step[dx], "musl") &&
		    !cmd_has(&dp.step[dx], "glibc") &&
		    cmd_has(&dp.step[dx], "tzdata"),
		    "dom0 pins musl (not glibc) and tzdata");
		/* And fetches them from the musl repository: the glibc root
		 * has no x86_64-musl repodata, so xbps finds nothing. */
		check(cmd_has(&dp.step[dx], INSTALL_REPO_DEFAULT_MUSL) &&
		    !cmd_has(&dp.step[dx], INSTALL_REPO_DEFAULT),
		    "dom0 installs from the musl mirror by default");
		check(find_chroot(&dp, "useradd") < 0 &&
		    find_chroot(&dp, "chpasswd") < 0,
		    "dom0 creates no login user");
		check(find_arg(&dp, "/etc/sv/dhcpcd") < 0,
		    "dom0 enables no dhcpcd");
		db = find_cmd(&dp, "env");
		check(db >= 0 && cmd_has(&dp.step[db], "SWM_BASE=dom0"),
		    "dom0 tells bits.sh SWM_BASE=dom0");
		plan_free(&dp);
		answer_free(da);
	}

	/* With serial_console set, the console rides onto the kernel cmdline. */
	{
		struct install_answer	*ans2 = answer_from(
		    "keyboard = us\ndisk = largest\nhostname = h\nuser = u\n"
		    "password_hash = $6$a$b\ntimezone = UTC\n"
		    "serial_console = ttyS0,115200\n");
		struct plan		 sp;
		int			 ig;

		check(plan_compute(ans2, "/dev/vda", "/mnt", "b", NULL, NULL,
		    &sp) == 0, "plan_compute succeeds with a serial console");
		ig = find_write(&sp, "/etc/default/grub");
		check(ig >= 0 &&
		    strstr(sp.step[ig].content, "console=ttyS0,115200") &&
		    strstr(sp.step[ig].content, "GRUB_SERIAL_COMMAND"),
		    "serial_console adds console=ttyS0 and a GRUB serial command");
		plan_free(&sp);
		answer_free(ans2);
	}

	/* --- encrypted: LUKS the root, and the plan reflects it end to end --- */
	{
		struct install_answer	*ans3 = answer_from(
		    "keyboard = us\ndisk = largest\nhostname = h\nuser = u\n"
		    "password_hash = $6$a$b\ntimezone = UTC\nencrypt = yes\n");
		struct plan		 ep;
		const char		*uuid = "abcd1234-0000-4000-8000-0123456789ab";
		int			 i_fmt, i_open, i_mkroot2, i_mount2, i_grub2;
		int			 i_ct, i_close, i_umnt2;

		check(plan_compute(ans3, "/dev/vda", "/mnt", "b", "s3kr1t",
		    uuid, &ep) == 0, "plan_compute succeeds with encryption");

		/* Find the luksFormat step by role (a teardown 'close' precedes it). */
		i_fmt = -1;
		{
			size_t k;
			for (k = 0; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    strcmp(ep.step[k].argv[0], "cryptsetup") == 0 &&
				    cmd_has(&ep.step[k], "luksFormat")) {
					i_fmt = (int)k;
					break;
				}
		}
		check(i_fmt >= 0 && cmd_has(&ep.step[i_fmt], "pbkdf2") &&
		    cmd_has(&ep.step[i_fmt], uuid) &&
		    cmd_has(&ep.step[i_fmt], "/dev/vda2") &&
		    cmd_has(&ep.step[i_fmt], "aes-xts-plain64") &&
		    ep.step[i_fmt].input != NULL &&
		    strcmp(ep.step[i_fmt].input, "s3kr1t") == 0 &&
		    ep.step[i_fmt].secret == 1,
		    "root is luksFormat'd (pbkdf2, pinned uuid, cipher, secret stdin)");

		/* An idempotent teardown 'close' precedes format for re-runs. */
		check(find_cmd(&ep, "cryptsetup") < i_fmt &&
		    ep.step[find_cmd(&ep, "cryptsetup")].ignore_fail == 1,
		    "a stale-mapper teardown (ignore-fail) precedes luksFormat");

		/* the passphrase must never appear in argv (only on stdin) */
		check(!cmd_has(&ep.step[i_fmt], "s3kr1t"),
		    "the passphrase is never in argv");

		i_open = -1;
		{
			size_t k;
			for (k = (size_t)i_fmt + 1; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    strcmp(ep.step[k].argv[0], "cryptsetup") == 0 &&
				    cmd_has(&ep.step[k], "open")) {
					i_open = (int)k;
					break;
				}
		}
		check(i_open >= 0 && cmd_has(&ep.step[i_open], "swmroot"),
		    "the container is opened as the mapper");

		i_mkroot2 = find_cmd(&ep, "mkfs.xfs");
		check(i_mkroot2 >= 0 &&
		    cmd_has(&ep.step[i_mkroot2], "/dev/mapper/swmroot"),
		    "the xfs is made on the mapper, not the raw partition");

		i_mount2 = -1;
		{
			size_t k;
			for (k = 0; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    strcmp(ep.step[k].argv[0], "mount") == 0 &&
				    cmd_has(&ep.step[k], "/dev/mapper/swmroot")) {
					i_mount2 = (int)k;
					break;
				}
		}
		check(i_mount2 >= 0, "the mapper is mounted");

		i_grub2 = find_write(&ep, "/etc/default/grub");
		check(i_grub2 >= 0 &&
		    strstr(ep.step[i_grub2].content, "GRUB_ENABLE_CRYPTODISK=y") &&
		    strstr(ep.step[i_grub2].content, "rd.luks.uuid=") &&
		    strstr(ep.step[i_grub2].content, uuid),
		    "grub enables cryptodisk and passes rd.luks.uuid");

		/* cryptsetup must be installed into the target, or dracut omits
		 * the crypt module and the encrypted root cannot unlock at boot. */
		{
			size_t	k;
			int	i_cs = -1;

			for (k = 0; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    strcmp(ep.step[k].argv[0], "xbps-install") == 0 &&
				    cmd_has(&ep.step[k], "cryptsetup")) {
					i_cs = (int)k;
					break;
				}
			check(i_cs >= 0 && i_cs < i_grub2,
			    "cryptsetup is installed into the target before initramfs");
		}

		i_ct = find_write(&ep, "/etc/crypttab");
		check(i_ct >= 0 && strstr(ep.step[i_ct].content, uuid) &&
		    strstr(ep.step[i_ct].content, "swmroot"),
		    "crypttab names the mapper by the pinned uuid");
		check(find_write(&ep, "dracut.conf.d") >= 0,
		    "a dracut drop-in forces the crypt module");

		/* the mapper is closed after the final unmount (last close step) */
		i_umnt2 = find_cmd(&ep, "umount");
		i_close = -1;
		{
			size_t k;
			for (k = 0; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    strcmp(ep.step[k].argv[0], "cryptsetup") == 0 &&
				    cmd_has(&ep.step[k], "close"))
					i_close = (int)k;	/* keep the last */
		}
		check(i_close >= 0 && i_close > i_umnt2,
		    "the mapper is closed after the unmount");
		/* order: format < open < mkfs < mount < grub */
		check(i_fmt < i_open && i_open < i_mkroot2 &&
		    i_mkroot2 < i_mount2, "encrypt steps are correctly ordered");

		plan_free(&ep);
		answer_free(ans3);
	}

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
