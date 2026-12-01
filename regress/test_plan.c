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
 * partition layout, the labelled filesystems, the kernel pin, the fill
 * (swmtool fill byol), the bootloader, fstab by label, the identity
 * steps, and that they come in an order a real install could run.  Links
 * plan.c, answer.c and conflex.c; the run sits under a watchdog.
 */

#include "installer/install.h"
#include "tally.h"

#include <err.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* byol's password_hash at the install's cost (INSTALL_HASH_ROUNDS). */
#define HASH	"$6$rounds=1000000$abc$def"

#define WATCHDOG_S	20
#define UUID		"abcd1234-0000-4000-8000-0123456789ab"
#define SWAPUUID	"5a5a5a5a-0000-4000-8000-0123456789ab"
/* The ids the caller pins: the root xfs's UUID, the ESP's volume id. */
#define RU		"0123abcd-0000-4000-8000-00000000beef"
#define EI		"a1b2c3d4"


static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

/* The steps p says on the screen: its headings. */
static size_t
headings(const struct plan *p)
{
	size_t	i, n;

	for (i = 0, n = 0; i < p->n; i++)
		n += p->step[i].heading != NULL;
	return (n);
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

/* The first step that runs tool sub (its argv[1]), or -1. */
static int
find_tool(const struct plan *p, const char *tool, const char *sub)
{
	size_t	i;

	for (i = 0; i < p->n; i++)
		if (p->step[i].kind == STEP_CMD &&
		    strcmp(p->step[i].argv[0], tool) == 0 &&
		    p->step[i].argv[1] != NULL &&
		    strcmp(p->step[i].argv[1], sub) == 0)
			return ((int)i);
	return (-1);
}

/*
 * The first step that runs plan_store_script's verb, or -1.  argv ends at
 * a NULL: each word is checked before the next is read.
 */
static int
find_store(const struct plan *p, const char *verb)
{
	size_t	i;

	for (i = 0; i < p->n; i++)
		if (p->step[i].kind == STEP_CMD &&
		    strcmp(p->step[i].argv[0], "sh") == 0 &&
		    p->step[i].argv[1] != NULL &&
		    p->step[i].argv[2] != NULL &&
		    strcmp(p->step[i].argv[2], plan_store_script) == 0 &&
		    p->step[i].argv[3] != NULL &&
		    p->step[i].argv[4] != NULL &&
		    strcmp(p->step[i].argv[4], verb) == 0)
			return ((int)i);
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

/*
 * "<tool> fill <what> <target>": byol-vm-range, the build range;
 * byol-ct-user, swmtool ct's user, useradd's only when the root has none
 * (fill.c's guest_user_at); byol-vmnat, the NAT bridge's service and
 * bridge.conf's allow lines out.
 */
static int
fill_step(const struct step *s, const char *tool, const char *what,
    const char *target)
{
	return (s->kind == STEP_CMD && strcmp(s->argv[0], tool) == 0 &&
	    s->argv[1] != NULL && strcmp(s->argv[1], "fill") == 0 &&
	    s->argv[2] != NULL && strcmp(s->argv[2], what) == 0 &&
	    s->argv[3] != NULL && strcmp(s->argv[3], target) == 0 &&
	    s->argv[4] == NULL);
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

/* byol, the plan's one base: a login user -- useradd and chpasswd. */
static const char *good =
	"base = byol\n"
	"keyboard = us\n"
	"disk = largest-nvme\n"		/* plan_compute takes the disk arg */
	"hostname = box1\n"
	"user = marco\n"
	"password_hash = " HASH "\n"
	"timezone = UTC\n";

/* plan_byol_update's sessions call, never run here. */
static int
sessions_none(void *arg)
{
	return (arg != NULL ? 0 : -1);
}

int
main(void)
{
	struct install_answer	*ans;
	struct plan		 p;
	struct sigaction	 sa;
	char			*s;
	int			 i_part, i_mkroot, i_xbps, i_rc;
	int			 i_umount, i_user, i_fstab;

	tally_plan(92);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fatal_handler;
	(void)sigaction(SIGSEGV, &sa, NULL);
	(void)sigaction(SIGABRT, &sa, NULL);
	(void)alarm(WATCHDOG_S);

	/* --- part_name, the pure bit --- */
	s = part_name("/dev/sda", 1);
	tally_check(strcmp(s, "/dev/sda1") == 0, "sda partition 1 is sda1");
	free(s);
	s = part_name("/dev/sda", 2);
	tally_check(strcmp(s, "/dev/sda2") == 0, "sda partition 2 is sda2");
	free(s);
	s = part_name("/dev/nvme0n1", 2);
	tally_check(strcmp(s, "/dev/nvme0n1p2") == 0,
	    "nvme0n1 partition 2 is nvme0n1p2 (digit tail takes 'p')");
	free(s);
	s = part_name("/dev/vda", 1);
	tally_check(strcmp(s, "/dev/vda1") == 0, "vda partition 1 is vda1");
	free(s);

	ans = answer_from(good);
	tally_check(plan_compute(ans, "/dev/vda", "/mnt", "/opt/swmtool",
	    "/rel", "# the config\n", "s3kr1t", NULL, UUID, RU, EI, 2048,
	    SWAPUUID, &p) == 0,
	    "plan_compute succeeds");

	/* --- partition --- */
	i_part = find_cmd(&p, "sfdisk");
	tally_check(i_part >= 0 && cmd_has(&p.step[i_part], "/dev/vda") &&
	    p.step[i_part].input != NULL &&
	    strstr(p.step[i_part].input, "label: gpt") != NULL,
	    "sfdisk partitions /dev/vda from a GPT layout on stdin");
	tally_check(strstr(p.step[i_part].input, "size=512MiB") != NULL &&
	    strstr(p.step[i_part].input, "type=uefi") != NULL,
	    "the layout is a 512 MiB ESP and a root -- no separate /boot");

	/*
	 * --- the filesystems: the ESP and the swap's fill as a dom0's
	 * (format_script), the root on partition 3's mapper ---
	 */
	{
		int	i_fmt = -1;
		size_t	k;

		for (k = 0; k < p.n; k++)
			if (p.step[k].kind == STEP_CMD &&
			    cmd_has(&p.step[k], "format") &&
			    cmd_has(&p.step[k], "/dev/vda1"))
				i_fmt = (int)k;
		tally_check(i_fmt >= 0 && cmd_has(&p.step[i_fmt],
		    "/dev/vda2") && strstr(p.step[i_fmt].argv[2],
		    "mkfs.vfat -F 32 \"$@\" -n " INSTALL_LABEL_ESP) != NULL &&
		    strcmp(p.step[i_fmt].argv[4], "/dev/vda1") == 0 &&
		    strcmp(p.step[i_fmt].argv[5], EI) == 0,
		    "the ESP is vfat, on vda1, its volume id pinned; the swap, "
		    "vda2, filled");
	}
	/*
	 * A failed install leaves nothing mounted or open: the target's
	 * unmount undoes its mount, the store's close the open before its
	 * make (a make that fails part way is closed too), the mapper's
	 * close its open.
	 */
	{
		size_t	k, u;
		int	um = 0, sc = 0, cl = 0, other = 0;

		for (k = 0; k < p.n; k++) {
			if ((u = p.step[k].undoes) == 0)
				continue;
			if (strcmp(p.step[k].desc, "unmount target") == 0)
				um = strcmp(p.step[u - 1].desc,
				    "mount root") == 0;
			else if (strcmp(p.step[k].desc, "close the store") == 0)
				sc = strcmp(p.step[u - 1].desc,
				    "open encrypted root") == 0 &&
				    strcmp(p.step[u].desc, "make the store and "
				    "the root's image in it (xfs)") == 0;
			else if (strcmp(p.step[k].desc,
			    "close encrypted root") == 0)
				cl = strcmp(p.step[u - 1].desc,
				    "open encrypted root") == 0;
			else
				other = 1;
		}
		tally_check(um && sc && cl && !other,
		    "the target's unmount, the store's and the mapper's close "
		    "run after a failure too");
	}
	/*
	 * The store on vda3's mapper, as a dom0's swmdata; the root a thin
	 * image in it, its XFS labelled void-root, its UUID pinned.
	 */
	i_mkroot = find_tool(&p, "/opt/swmtool", "store");
	tally_check(i_mkroot >= 0 &&
	    strcmp(p.step[i_mkroot].argv[0], "/opt/swmtool") == 0 &&
	    strcmp(p.step[i_mkroot].argv[1], "store") == 0 &&
	    strcmp(p.step[i_mkroot].argv[2], "make") == 0 &&
	    strcmp(p.step[i_mkroot].argv[3], "/dev/mapper/swmroot-vda3") == 0 &&
	    strcmp(p.step[i_mkroot].argv[4], "swmroot-vda3") == 0 &&
	    strcmp(p.step[i_mkroot].argv[5], "/mnt.store") == 0 &&
	    strcmp(p.step[i_mkroot].argv[6], RU) == 0 &&
	    p.step[i_mkroot].argv[7] == NULL,
	    "swmtool store make: the store on vda3's mapper, the root's image "
	    "in it under its pinned UUID (test_install: what it makes)");
	tally_check(find_cmd(&p, "mkfs.xfs") < 0,
	    "no xfs on the mapper but the store's");

	/* --- the root, filled as a world root is --- */
	i_xbps = find_tool(&p, "/opt/swmtool", "fill");
	tally_check(i_xbps >= 0 && strcmp(p.step[i_xbps].argv[1],
	    "fill") == 0 &&
	    strcmp(p.step[i_xbps].argv[2], "byol") == 0 &&
	    strcmp(p.step[i_xbps].argv[3], INSTALL_REPO_DEFAULT) == 0 &&
	    strcmp(p.step[i_xbps].argv[4], "shell") == 0 &&
	    strcmp(p.step[i_xbps].argv[5], "marco") == 0 &&
	    strcmp(p.step[i_xbps].argv[6], "us") == 0 &&
	    strcmp(p.step[i_xbps].argv[7], "/rel/byol") == 0 &&
	    strcmp(p.step[i_xbps].argv[8], "/mnt") == 0 &&
	    p.step[i_xbps].argv[9] == NULL,
	    "swmtool fill byol fills /mnt: repo, sets, login, keyboard, tree");
	tally_check(find_cmd(&p, "xbps-install") < 0,
	    "no package is installed but by the fill");
	{
		int	ic = find_write(&p, "/mnt/etc/scrotwmos/swm-wl.conf");
		int	il = find_write(&p,
		    "/mnt/etc/scrotwmos/password-layout");

		tally_check(il == i_xbps + 1 && ic == i_xbps + 2 &&
		    strcmp(p.step[il].content, "us\n") == 0 &&
		    strcmp(p.step[ic].content, "# the config\n") == 0 &&
		    p.step[ic].mode == 0644,
		    "the passwords' layout, then the compositor's config, the "
		    "caller's, after the fill");
		tally_check(find_cmd(&p, "truncate") < 0 && ic + 2 < (int)p.n &&
		    p.step[ic + 1].kind == STEP_CMD &&
		    cmd_has(&p.step[ic + 1], "byol-generated") &&
		    cmd_has(&p.step[ic + 1], "/mnt") &&
		    strcmp(p.step[ic + 2].argv[0], "mount") == 0 &&
		    cmd_has(&p.step[ic + 2], "--rbind"),
		    "no session: the config recorded, then no session step");
	}
	{
		int	ik = find_write(&p, "/etc/xbps.d/00-kernel-7.3.conf");

		tally_check(ik >= 0 && ik < i_xbps &&
		    strstr(p.step[ik].content, "ignorepkg=linux\n") &&
		    strstr(p.step[ik].content, "ignorepkg=linux6.18\n") &&
		    strstr(p.step[ik].content, "firmware") == NULL,
		    "the kernel is pinned to 7.3 before the fill, no firmware "
		    "ignored");
	}

	/* --- fstab by the pinned ids, not labels --- */
	i_fstab = find_write(&p, "/etc/fstab");
	tally_check(i_fstab >= 0 &&
	    strstr(p.step[i_fstab].content, SESSION_STORE_ROOTDEV "  /  ") &&
	    strstr(p.step[i_fstab].content, "/dev/mapper/luks-" UUID "  "
	    SESSION_SWMDATA_ROOT "  xfs  noexec,nosuid,nodev") &&
	    strstr(p.step[i_fstab].content, "UUID=A1B2-C3D4  /boot/efi") &&
	    strstr(p.step[i_fstab].content, "LABEL=") == NULL,
	    "fstab names the root as the initramfs maps it, the store and the "
	    "ESP by their pinned ids");
	/*
	 * --- the swap: its partition by a pinned uuid, a new key at each
	 * boot (crypttab, its line alone), in fstab ---
	 */
	tally_check(strstr(p.step[i_part].input, "size=2048MiB, type=swap, "
	    "uuid=" SWAPUUID) != NULL &&
	    find_write(&p, "/mnt/etc/crypttab") >= 0 &&
	    strcmp(p.step[find_write(&p, "/mnt/etc/crypttab")].content,
	    "# /etc/crypttab -- generated by swmtool install\n"
	    "swmswap  PARTUUID=" SWAPUUID "  /dev/urandom  "
	    "swap,cipher=aes-xts-plain64,size=512\n") == 0 &&
	    strstr(p.step[i_fstab].content,
	    "/dev/mapper/swmswap  none  swap") != NULL,
	    "the swap: a partition, a new key each boot, in fstab");
	/* --- dark by default: the run script's marker --- */
	tally_check(find_write(&p, "/mnt/etc/scrotwmos/dark") >= 0,
	    "dark by default: its marker written");
	/* --- the screen: five headings, as a dom0's install --- */
	{
		size_t	k;
		int	nh = 0;

		for (k = 0; k < p.n; k++)
			nh += p.step[k].heading != NULL;
		tally_check(nh == 5 && p.step[0].heading != NULL &&
		    strcmp(p.step[0].heading, "Partitioning: boot, swap, "
		    "root") == 0,
		    "five headings on the screen, the first the partition");
	}
	{
		int	ik = find_write(&p, "/mnt/etc/kernel/cmdline");

		tally_check(ik >= 0 && strstr(p.step[ik].content,
		    " quiet loglevel=3 video=efifb:nobgrt") != NULL,
		    "the kernel quiet, the firmware's logo not drawn again");
		tally_check(ik >= 0 && strstr(p.step[ik].content,
		    " ro rootflags=prjquota ") != NULL,
		    "the root mounted with its project quota (ct's disk "
		    "limits)");
	}
	tally_check(find_write(&p, "/etc/hostname") >= 0 &&
	    strstr(p.step[find_write(&p, "/etc/hostname")].content, "box1"),
	    "the hostname is written");

	/* --- the boot: byol's stub, no boot loader --- */
	tally_check(find_chroot(&p, "grub-install") < 0 &&
	    find_chroot(&p, "grub-mkconfig") < 0 &&
	    find_write(&p, "/etc/default/grub") < 0,
	    "no GRUB");
	i_rc = find_chroot(&p, "xbps-reconfigure");
	tally_check(i_rc >= 0 && find_write(&p,
	    "/mnt/etc/kernel.d/post-install/60-scrotwmos-efi") < i_rc,
	    "the stub's kernel hook, then the base is reconfigured");

	/* --- identity is the tool's --- */
	tally_check(find_chroot(&p, "groupadd") >= 0,
	    "the kvm group is created");
	i_user = find_chroot(&p, "useradd");
	tally_check(i_user >= 0 && cmd_has(&p.step[i_user], "marco") &&
	    cmd_has(&p.step[i_user], "kvm,wheel"),
	    "the login user is created in kvm and wheel");
	tally_check(cmd_has(&p.step[i_user], "/bin/bash"),
	    "the login's shell is bash, a session's");
	{
		/* The hash is set via chpasswd on stdin, never in argv. */
		int	ip = find_chroot(&p, "chpasswd");

		tally_check(ip >= 0 && cmd_has(&p.step[ip], "--encrypted") &&
		    p.step[ip].input != NULL &&
		    strstr(p.step[ip].input, HASH) != NULL &&
		    p.step[ip].secret == 1,
		    "the password hash is set via chpasswd stdin (secret, off argv)");
		tally_check(!cmd_has(&p.step[ip], HASH),
		    "the password hash is never in argv");
		/* The VMs': lan0; the build range; ct's user; the bridges. */
		tally_check(ip + 4 < (int)p.n &&
		    strcmp(p.step[ip + 1].argv[0], "/opt/swmtool") == 0 &&
		    cmd_has(&p.step[ip + 1], "byol-lan0") &&
		    cmd_has(&p.step[ip + 1], "/mnt") &&
		    fill_step(&p.step[ip + 2], "/opt/swmtool", "byol-vm-range",
		    "/mnt") &&
		    fill_step(&p.step[ip + 3], "/opt/swmtool", "byol-ct-user",
		    "/mnt") &&
		    fill_step(&p.step[ip + 4], "/opt/swmtool", "byol-vmnat",
		    "/mnt"),
		    "then lan0 (byol-lan0), the build range, the ct user, the "
		    "guests' bridges");
	}

	/* --- order: a real install could run it front to back --- */
	i_umount = find_cmd(&p, "umount");
	tally_check(i_part < i_mkroot && i_mkroot < i_xbps && i_xbps < i_rc &&
	    i_rc < i_user && i_user < i_umount,
	    "partition < mkfs < fill < kernels < user < umount");
	tally_check(i_umount == (int)p.n - 3 &&
	    strcmp(p.step[p.n - 2].argv[0], "sh") == 0 &&
	    strcmp(p.step[p.n - 2].argv[2], plan_store_script) == 0 &&
	    strcmp(p.step[p.n - 2].argv[4], "close") == 0 &&
	    strcmp(p.step[p.n - 2].argv[5], "swmroot-vda3") == 0 &&
	    strcmp(p.step[p.n - 2].argv[6], "/mnt.store") == 0 &&
	    strcmp(p.step[p.n - 1].argv[0], "cryptsetup") == 0 &&
	    cmd_has(&p.step[p.n - 1], "close"),
	    "the unmount, the store's close, then the mapper's, last");
	tally_check(find_store(&p, "close") >= 0 &&
	    find_store(&p, "close") < find_cmd(&p, "cryptsetup") &&
	    p.step[find_store(&p, "close")].ignore_fail,
	    "a stale store's close (ignore-fail) before the stale mapper's");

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
			    cmd_has(st, "/dev/mapper/swmroot-vda3-root") &&
			    cmd_has(st, "/mnt"))
				i_mroot = (int)k;
			else if (strcmp(st->argv[0], "mount") == 0 &&
			    cmd_has(st, "/dev/vda1"))
				i_mesp = (int)k;
			else if (strcmp(st->argv[0], "mkdir") == 0 &&
			    cmd_has(st, "/mnt/boot/efi"))
				i_mkefi = (int)k;
		}
		tally_check(i_mroot >= 0 && i_mkroot < i_mroot &&
		    i_mroot < i_xbps,
		    "root is formatted, then mounted, then filled");
		tally_check(i_mesp >= 0 && i_mkefi >= 0 && i_mkefi < i_mesp &&
		    i_mesp < i_xbps,
		    "the ESP is made and mounted before the fill");
	}

	/* The resolved package manifest is captured (reproducibility). */
	{
		int	im = find_chroot(&p, "xbps-query");

		tally_check(im >= 0 && p.step[im].outpath != NULL &&
		    strstr(p.step[im].outpath, "install-manifest") != NULL,
		    "the resolved package manifest is captured to a file");
	}

	/* The stub's command line; no serial without the answer key. */
	{
		int	ik = find_write(&p, "/mnt/etc/kernel/cmdline");

		tally_check(ik >= 0 &&
		    strstr(p.step[ik].content, "console=ttyS") == NULL,
		    "the kernel's command line, no serial by default");
		/* It must precede the hook's first run, which copies it. */
		tally_check(ik < i_rc,
		    "the command line is written before the kernels");
	}

	tally_check(find_write(&p, "wpa_supplicant") < 0,
	    "wifi: none without the keys");

	plan_free(&p);
	answer_free(ans);	/* answer_from reuses one static; free before reuse */

	/*
	 * byol's sessions: a container's root and home, a VM's thin disk
	 * filled while mounted and given to its uid, the share; each root by
	 * swmtool fill root from the release's repo and kernels, as a
	 * world's, after the byol's own fill and before the chroot's binds.
	 */
	{
		struct install_answer	*ans4 = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\n"
		    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n"
		    "session[dev-a] = container\nsession_ws[dev-a] = 3-4\n"
		    "session_share[dev-a] = yes\n"
		    "session[dev-b] = vm\nsession_ws[dev-b] = 5\n"
		    "session_apps[dev-b] = htop\ndark = no\n");
		static const char *const	want[][14] = {
		    { "mkdir", "-p", "/mnt/var/lib/scrotwmos/vm" },
		    { "mkdir", "-p", "/mnt/mnt" },
		    { "mkdir", "-p", "/mnt/srv/dev-a" },
		    { "t", "fill", "root", INSTALL_REPO_DEFAULT, "r/repo",
		      "r/kernels", "dev-a", "shell", "", "home", "C.UTF-8",
		      "/mnt/srv/dev-a", "light" },
		    { "mkdir", "-p", "/mnt/var/lib/scrotwmos/home/dev-a" },
		    { "t", "fill", "home", "500001",
		      "/mnt/var/lib/scrotwmos/home/dev-a" },
		    { "truncate", "-s", "32G",
		      "/mnt/var/lib/scrotwmos/vm/dev-b.img" },
		    { "mkfs.xfs", "-q", "/mnt/var/lib/scrotwmos/vm/dev-b.img" },
		    { "mount", "-o", "loop",
		      "/mnt/var/lib/scrotwmos/vm/dev-b.img", "/mnt/mnt" },
		    { "t", "fill", "root", INSTALL_REPO_DEFAULT, "r/repo",
		      "r/kernels", "dev-b", "shell", "htop", "nohome",
		      "C.UTF-8", "/mnt/mnt", "light" },
		    { "umount", "/mnt/mnt" },
		    { "chown", "500002:500002",
		      "/mnt/var/lib/scrotwmos/vm/dev-b.img" },
		    { "chmod", "0600", "/mnt/var/lib/scrotwmos/vm/dev-b.img" },
		    { "mkdir", "-p", "/mnt/share" },
		    { "t", "fill", "share", "510000", "/mnt/share" } };
		struct plan		 sp;
		size_t			 k, j, at;
		int			 same = 1;

		tally_check(plan_compute(ans4, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL, UUID, RU, EI, 0, NULL, &sp) == 0,
		    "plan_compute succeeds with sessions");
		/* After the config and its record (fill byol-generated). */
		at = (size_t)find_write(&sp, "/etc/scrotwmos/swm-wl.conf") + 2;
		same = at < sp.n && sp.step[at - 1].kind == STEP_CMD &&
		    cmd_has(&sp.step[at - 1], "byol-generated");
		for (k = 0; same && k < sizeof(want) / sizeof(want[0]); k++) {
			const struct step	*st = &sp.step[at + k];

			same = at + k < sp.n && st->kind == STEP_CMD;
			for (j = 0; same && want[k][j] != NULL; j++)
				same = st->argv[j] != NULL &&
				    strcmp(st->argv[j], want[k][j]) == 0;
			same = same && st->argv[j] == NULL;
		}
		tally_check(same, "each session laid, in order, after the "
		    "config");
		tally_check(same &&
		    strcmp(sp.step[at + k].argv[0], "mount") == 0 &&
		    cmd_has(&sp.step[at + k], "--rbind"),
		    "then the chroot's binds, as without sessions");
		tally_check(sp.step[at + 10].retries > 0,
		    "the disk's unmount is retried, as the target's");
		{
			int	iu = find_chroot(&sp, "useradd");
			const struct step	*g = &sp.step[iu + 1];
			const struct step	*u = &sp.step[iu + 2];
			const struct step	*u2 = &sp.step[iu + 4];

			tally_check(iu >= 0 && cmd_has(g, "groupadd") &&
			    cmd_has(g, "500001") && cmd_has(g, "dev-a") &&
			    cmd_has(u, "useradd") && cmd_has(u, "500001") &&
			    cmd_has(u, "/var/lib/scrotwmos/home/dev-a") &&
			    cmd_has(u, "/sbin/nologin") && cmd_has(u, "-M") &&
			    cmd_has(u2, "500002") && cmd_has(u2, "dev-b"),
			    "each session's uid an account by its name, after "
			    "the login user");
		}
		plan_free(&sp);
		answer_free(ans4);
	}
	/*
	 * Dark by default: each session's root filled dark (fill root's
	 * dark), a VM's in its image.
	 */
	{
		struct install_answer	*ans6 = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\n"
		    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n"
		    "session[dev-a] = container\nsession_ws[dev-a] = 3-4\n"
		    "session[dev-b] = vm\nsession_ws[dev-b] = 5\n");
		struct plan		 sp;
		size_t			 k, j;
		int			 nd = 0;

		tally_check(plan_compute(ans6, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL, UUID, RU, EI, 0, NULL, &sp) == 0,
		    "plan_compute succeeds, dark by default");
		for (k = 0; k < sp.n; k++) {
			const struct step	*st = &sp.step[k];

			if (st->kind != STEP_CMD ||
			    strcmp(st->argv[0], "t") != 0 ||
			    strcmp(st->argv[2], "root") != 0)
				continue;
			for (j = 0; st->argv[j] != NULL; j++)
				;
			nd += j == 13 && strcmp(st->argv[12], "dark") == 0;
		}
		tally_check(nd == 2, "dark: each session's root filled dark");
		plan_free(&sp);
		answer_free(ans6);
	}

	/*
	 * WiFi: wpa_supplicant's config, root's alone and a secret, the
	 * passphrase quoted and a 64-hex key bare; its service on.  None
	 * without the keys.
	 */
	{
		struct install_answer	*answ;
		struct plan		 sp;
		int			 iw, il, ok = 1, k;
		static const char *const	psk[2] = { "secret123",
		    "0123456789abcdef0123456789abcdef"
		    "0123456789abcdef0123456789abcdef" };
		char			 body[512], want[128];

		for (k = 0; k < 2; k++) {
			(void)snprintf(body, sizeof(body), "base = byol\n"
			    "keyboard = us\ndisk = largest\nhostname = h\n"
			    "user = u\npassword_hash = " HASH "\n"
			    "timezone = UTC\nwifi_ssid = Home Net\n"
			    "wifi_psk = %s\n", psk[k]);
			(void)snprintf(want, sizeof(want), "\tpsk=%s%s%s\n",
			    k ? "" : "\"", psk[k], k ? "" : "\"");
			answ = answer_from(body);
			ok = ok && plan_compute(answ, "/dev/vda", "/mnt", "t",
			    "r", "c", "s3kr1t", NULL, UUID, RU, EI, 0, NULL,
			    &sp) == 0;
			iw = find_write(&sp,
			    "/mnt/etc/wpa_supplicant/wpa_supplicant.conf");
			il = find_cmd(&sp, "ln");
			ok = ok && iw >= 0 && sp.step[iw].mode == 0600 &&
			    sp.step[iw].secret == 1 &&
			    strstr(sp.step[iw].content,
			    "\tssid=\"Home Net\"\n") != NULL &&
			    strstr(sp.step[iw].content, want) != NULL &&
			    il > iw && cmd_has(&sp.step[il],
			    "/mnt/etc/runit/runsvdir/default/wpa_supplicant");
			plan_free(&sp);
			answer_free(answ);
		}
		tally_check(ok, "wifi: its network written root's, a secret; "
		    "its service on");
	}
	/* With serial_console set, the console rides onto the kernel cmdline. */
	{
		struct install_answer	*ans2 = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\nhostname = h\n"
		    "user = u\n"
		    "password_hash = " HASH "\ntimezone = UTC\n"
		    "serial_console = ttyS0,115200\n");
		struct plan		 sp;
		int			 ig;

		tally_check(plan_compute(ans2, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL, UUID, RU, EI, 0, NULL, &sp) == 0,
		    "plan_compute succeeds with a serial console");
		ig = find_write(&sp, "/mnt/etc/kernel/cmdline");
		tally_check(ig >= 0 && strstr(sp.step[ig].content,
		    " console=tty0 console=ttyS0,115200 ") != NULL,
		    "serial_console adds console=ttyS0 beside tty0");
		ig = find_tool(&sp, "t", "fill");
		tally_check(ig >= 0 &&
		    strcmp(sp.step[ig].argv[2], "byol") == 0 &&
		    strcmp(sp.step[ig].argv[9], "ttyS0,115200") == 0 &&
		    sp.step[ig].argv[10] == NULL,
		    "serial_console: the fill lays its getty");
		plan_free(&sp);
		answer_free(ans2);
	}

	/*
	 * The root's uuid back from a command line (plan_luks_uuid), as
	 * update and session read it from the ESP's: the one rd.luks.uuid
	 * names; none, an empty one or one too long, none.
	 */
	{
		static const struct {
			const char	*line, *want;
		} cl[] = {
		    { "root=UUID=" RU " ro rd.luks.uuid=" UUID
		      " rd.luks.key=/swm-root.key:/\n", UUID },
		    { "ro rd.luks.uuid=" UUID "\n", UUID },
		    { "root=LABEL=void-root ro quiet\n", NULL },
		    { "ro rd.luks.uuid= quiet\n", NULL },
		    { "ro rd.luks.uuid=" UUID "0123456789abcdef0123456789abcdef"
		      "\n", NULL },
		    { "", NULL } };
		char	u[64];
		size_t	k;
		FILE	*f;
		int	r, ok = 1;

		for (k = 0; k < sizeof(cl) / sizeof(cl[0]); k++) {
			if ((f = fmemopen((void *)(uintptr_t)cl[k].line,
			    strlen(cl[k].line) + 1, "r")) == NULL)
				err(1, "fmemopen");
			r = plan_luks_uuid(f, u, sizeof(u));
			(void)fclose(f);
			if (cl[k].want != NULL ? r != 0 ||
			    strcmp(u, cl[k].want) != 0 : r != -1)
				ok = 0;
		}
		tally_check(ok, "the root's uuid: the cmdline's rd.luks.uuid, "
		    "else none");
	}

	/* byol is always encrypted: no password, no plan. */
	{
		struct install_answer	*ans5 = answer_from(good);
		struct plan		 np;

		tally_check(plan_compute(ans5, "/dev/vda", "/mnt", "t", "r",
		    "c", NULL, NULL, NULL, RU, EI, 0, NULL, &np) == -1 &&
		    np.n == 0,
		    "no password: no plan, byol is always encrypted");
		plan_free(&np);
		tally_check(plan_compute(ans5, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL, UUID, NULL, EI, 0, NULL, &np) == -1 &&
		    np.n == 0 && plan_compute(ans5, "/dev/vda", "/mnt", "t",
		    "r", "c", "s3kr1t", NULL, UUID, RU, "a1b2", 0, NULL,
		    &np) == -1 &&
		    np.n == 0,
		    "no root UUID or no whole ESP id: no plan, nothing by label");
		plan_free(&np);
		answer_free(ans5);
	}

	/* --- tpm = yes: the TPM's slot right after the boot keys --- */
	{
		struct install_answer	*ans7 = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\nhostname = h\n"
		    "user = u\ntpm = yes\n"
		    "password_hash = " HASH "\ntimezone = UTC\n");
		struct plan		 tp;
		size_t			 k;
		int			 imk = -1, ird = -1;

		tally_check(plan_compute(ans7, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL,
		    "abcd1234-0000-4000-8000-0123456789ab", RU, EI, 0, NULL,
		    &tp) == 0, "tpm = yes: plan_compute succeeds");
		for (k = 0; k < tp.n; k++) {
			if (tp.step[k].kind != STEP_CMD ||
			    strcmp(tp.step[k].argv[0], "t") != 0 ||
			    !cmd_has(&tp.step[k], "preboot"))
				continue;
			if (strcmp(tp.step[k].argv[2], "make") == 0)
				imk = (int)k;
			else if (strcmp(tp.step[k].argv[2], "tpm") == 0)
				ird = (int)k;
		}
		tally_check(imk >= 0 && ird == imk + 1 &&
		    strcmp(tp.step[ird].argv[3], "ready") == 0 &&
		    strcmp(tp.step[ird].argv[4], "--esp") == 0 &&
		    strcmp(tp.step[ird].argv[5], "/mnt/boot/efi") == 0 &&
		    strcmp(tp.step[ird].argv[6], "--root") == 0 &&
		    strcmp(tp.step[ird].argv[7], "/mnt") == 0 &&
		    tp.step[ird].argv[8] == NULL && tp.step[ird].secret &&
		    tp.step[ird].input != NULL &&
		    strcmp(tp.step[ird].input, "s3kr1t") == 0,
		    "tpm = yes: the TPM's slot after the keys, the root's KEK, "
		    "the passphrase on stdin, a secret");
		plan_free(&tp);
		answer_free(ans7);
	}

	/*
	 * --- restore: the root from its place, none of its fill; the store
	 * restore step's secrets its stdin ---
	 */
	{
		struct install_answer	*ar = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\nhostname = h\n"
		    "user = u\nrestore = /mnt/place\n"
		    "restore_hour = 20261119T20Z\n"
		    "password_hash = " HASH "\ntimezone = UTC\n");
		struct plan		 rp;
		size_t			 k;
		int			 ir = -1, user = 0, pw = 0, keys = 0, fill = 0;
		int			 id = -1, ct = 0, kek = 0;

		tally_check(ar != NULL && plan_compute(ar, "/dev/vda", "/mnt",
		    "t", "r", "c", "s3kr1t", "pp\n", UUID, RU, EI, 0, NULL,
		    &rp) == 0, "restore: plan_compute succeeds");
		for (k = 0; ar != NULL && k < rp.n; k++) {
			if (rp.step[k].kind != STEP_CMD)
				continue;
			if (strcmp(rp.step[k].argv[0], "t") == 0 &&
			    strcmp(rp.step[k].argv[1], "store") == 0 &&
			    strcmp(rp.step[k].argv[2], "restore") == 0)
				ir = (int)k;
			user += strcmp(rp.step[k].desc, "create login user") ==
			    0;
			if (strncmp(rp.step[k].desc, "the user, an account", 20) ==
			    0)
				id = (int)k;
			kek += strcmp(rp.step[k].desc, "the old box's TPM KEK out "
			    "of the root") == 0;
			pw += strncmp(rp.step[k].desc, "set login password",
			    18) == 0;
			keys += cmd_has(&rp.step[k], "preboot");
			fill += strcmp(rp.step[k].argv[0], "t") == 0 &&
			    strcmp(rp.step[k].argv[1], "fill") == 0 &&
			    strcmp(rp.step[k].argv[2], "byol") == 0;
		}
		tally_check(ir >= 0 && strcmp(rp.step[ir].argv[6],
		    "/mnt/place") == 0 && strcmp(rp.step[ir].argv[7],
		    "20261119T20Z") == 0 && rp.step[ir].argv[8] == NULL &&
		    rp.step[ir].secret && strcmp(rp.step[ir].input,
		    "pp\n") == 0 && fill == 0 &&
		    user == 0 && pw == 1 && keys >= 1,
		    "restore: the root from its place, a directory, read on the "
		    "box, its "
		    "secrets on stdin; no fill, no user made; its password, "
		    "the boot's keys");
		for (k = 0; ar != NULL && k < rp.n; k++)
			ct += rp.step[k].kind == STEP_WRITE &&
			    strcmp(rp.step[k].desc, "write crypttab, no swap") == 0;
		tally_check(id > ir && ir >= 0 && strcmp(rp.step[id].argv[4],
		    "u") == 0 && ct == 1 && kek == 1,
		    "restore: the user checked an account of the root, early; no "
		    "swap, its crypttab line gone; no TPM, the old KEK gone");
		if (ar != NULL)
			plan_free(&rp);
		answer_free(ar);
	}

	/*
	 * --- tpm = password: D's slots after the boot keys, the login and
	 * the password on stdin ---
	 */
	{
		struct install_answer	*ans8 = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\nhostname = h\n"
		    "user = u\ntpm = password\n"
		    "password_hash = " HASH "\ntimezone = UTC\n");
		struct plan		 tp;
		size_t			 k;
		int			 imk = -1, ipw = -1;

		tally_check(plan_compute(ans8, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL, UUID, RU, EI, 0, NULL, &tp) == 0,
		    "tpm = password: plan_compute succeeds");
		for (k = 0; k < tp.n; k++) {
			if (tp.step[k].kind != STEP_CMD ||
			    strcmp(tp.step[k].argv[0], "t") != 0 ||
			    !cmd_has(&tp.step[k], "preboot"))
				continue;
			if (strcmp(tp.step[k].argv[2], "make") == 0)
				imk = (int)k;
			else if (strcmp(tp.step[k].argv[2], "tpm") == 0)
				ipw = (int)k;
		}
		tally_check(imk >= 0 && ipw == imk + 1 &&
		    strcmp(tp.step[ipw].argv[3], "password") == 0 &&
		    strcmp(tp.step[ipw].argv[5], "/mnt/boot/efi") == 0 &&
		    strcmp(tp.step[ipw].argv[7], "/mnt") == 0 &&
		    strcmp(tp.step[ipw].argv[8], "--luks") == 0 &&
		    strcmp(tp.step[ipw].argv[9], "/dev/vda2") == 0 &&
		    tp.step[ipw].argv[10] == NULL && tp.step[ipw].secret &&
		    tp.step[ipw].input != NULL &&
		    strcmp(tp.step[ipw].input, "u\ns3kr1t\n") == 0,
		    "tpm = password: D's slots after the keys, the root's LUKS; "
		    "the login and the password on stdin, a secret");
		plan_free(&tp);
		answer_free(ans8);
	}

	/* --- encrypted: LUKS the root, and the plan reflects it end to end --- */
	{
		struct install_answer	*ans3 = answer_from(
		    "base = byol\nkeyboard = us\ndisk = largest\nhostname = h\n"
		    "user = u\n"
		    "password_hash = " HASH "\ntimezone = UTC\n");
		struct plan		 ep;
		const char		*uuid = "abcd1234-0000-4000-8000-0123456789ab";
		int			 i_fmt, i_open, i_mkroot2, i_mount2;
		int			 i_cmd2;
		int			 i_ct, i_close, i_umnt2;

		tally_check(plan_compute(ans3, "/dev/vda", "/mnt", "t", "r",
		    "c", "s3kr1t", NULL, uuid, RU, EI, 0, NULL, &ep) == 0,
		    "plan_compute succeeds with encryption");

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
		tally_check(i_fmt >= 0 &&
		    cmd_has(&ep.step[i_fmt], "argon2id") &&
		    cmd_has(&ep.step[i_fmt], uuid) &&
		    cmd_has(&ep.step[i_fmt], "/dev/vda2") &&
		    cmd_has(&ep.step[i_fmt], "aes-xts-plain64") &&
		    ep.step[i_fmt].input != NULL &&
		    strcmp(ep.step[i_fmt].input, "s3kr1t") == 0 &&
		    ep.step[i_fmt].secret == 1,
		    "root is luksFormat'd (argon2id, pinned uuid, cipher, "
		    "secret stdin)");

		/* An idempotent teardown 'close' precedes format for re-runs. */
		tally_check(find_cmd(&ep, "cryptsetup") < i_fmt &&
		    ep.step[find_cmd(&ep, "cryptsetup")].ignore_fail == 1,
		    "a stale-mapper teardown (ignore-fail) precedes luksFormat");

		/* the passphrase must never appear in argv (only on stdin) */
		tally_check(!cmd_has(&ep.step[i_fmt], "s3kr1t"),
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
		tally_check(i_open >= 0 &&
		    cmd_has(&ep.step[i_open], "swmroot-vda2"),
		    "the container is opened as the mapper");

		i_mkroot2 = find_tool(&ep, "t", "store");
		tally_check(i_mkroot2 >= 0 &&
		    cmd_has(&ep.step[i_mkroot2], "/dev/mapper/swmroot-vda2"),
		    "the store is made on the mapper, not the raw partition");

		i_mount2 = -1;
		{
			size_t k;
			for (k = 0; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    strcmp(ep.step[k].argv[0], "mount") == 0 &&
				    cmd_has(&ep.step[k],
				    "/dev/mapper/swmroot-vda2-root")) {
					i_mount2 = (int)k;
					break;
				}
		}
		tally_check(i_mount2 >= 0, "the store's root image is mounted");

		/*
		 * byol's stub, not GRUB: the kernel's command line names the
		 * root by its UUID, the container by its uuid, and the root's
		 * key in the stub's initrd.
		 */
		i_cmd2 = find_write(&ep, "/mnt/etc/kernel/cmdline");
		tally_check(i_cmd2 >= 0 &&
		    strncmp(ep.step[i_cmd2].content,
	    "root=" SESSION_STORE_ROOTDEV " ",
		    strlen("root=" SESSION_STORE_ROOTDEV " ")) == 0 &&
		    strstr(ep.step[i_cmd2].content, " rd.swm.store") &&
		    strstr(ep.step[i_cmd2].content, "rd.luks.uuid=") &&
		    strstr(ep.step[i_cmd2].content, uuid) &&
		    strstr(ep.step[i_cmd2].content,
		    " rd.luks.key=/swm-root.key:/") != NULL,
		    "preboot: the cmdline names the root, the container, "
		    "the key");
		tally_check(find_chroot(&ep, "grub-install") < 0 &&
		    find_chroot(&ep, "grub-mkconfig") < 0 &&
		    find_write(&ep, "/etc/default/grub") < 0,
		    "preboot: no GRUB");

		/*
		 * cryptsetup must be in the target before the initramfs, or
		 * dracut omits the crypt module: the fill's rescue set brings
		 * it, and the fill comes first.
		 */
		tally_check(find_tool(&ep, "t", "fill") >= 0 &&
		    find_tool(&ep, "t", "fill") < i_cmd2 &&
		    find_chroot(&ep, "xbps-reconfigure") > i_cmd2,
		    "the fill (cryptsetup, rescue's) precedes the initramfs");

		i_ct = find_write(&ep, "/etc/crypttab");
		tally_check(i_ct < 0,
		    "no crypttab: dracut opens the root, runit would again");
		tally_check(find_write(&ep, "dracut.conf.d") >= 0,
		    "a dracut drop-in forces the crypt module");
		/*
		 * The store's dracut module carries every tool its script
		 * runs: the initramfs has no other, and a missing one stops
		 * the boot.
		 */
		{
			static const char *const	 not[] = { "head ",
			    "tail ", "sed ", "awk ", "grep ", "tr ", "sort ",
			    "cat ", "xargs ", "find ", "stat ", "od ",
			    "truncate ", "mkfs" };
			int	im = find_write(&ep,
				    "90swm-store/module-setup.sh");
			int	ok = im >= 0 && strstr(ep.step[im].content,
				    "inst_multiple " PLAN_STORE_TOOLS "\n");
			size_t	k;

			for (k = 0; ok && k < sizeof(not) / sizeof(not[0]); k++)
				ok = strstr(plan_store_script, not[k]) == NULL;
			tally_check(ok, "the store's dracut module carries "
			    "PLAN_STORE_TOOLS; its script runs no tool "
			    "besides");
		}

		/*
		 * byol's boot stub: a hook that lays the stub and each kernel
		 * on the ESP (and runs again on a removal), and the stub's
		 * keys, made after the kernels with the passphrase on stdin.
		 */
		{
			int	ih = find_write(&ep,
				    "/mnt/etc/kernel.d/post-install/"
				    "60-scrotwmos-efi");
			const char *h = ih >= 0 ? ep.step[ih].content : "";

			tally_check(ih >= 0 && ep.step[ih].mode == 0755 &&
			    strstr(h, "/usr/lib/scrotwmos/build/swmstub/"
			    "byolstub.efi") && strstr(h, "mountpoint -q") &&
			    strstr(h, "--no-hostonly --omit drm --kver") &&
			    strstr(h, "--uefi") == NULL &&
			    strstr(h, "sort -rV") && strstr(h, "keep=3") &&
			    strstr(h, "for k in /boot/vmlinuz-*;") != NULL &&
			    strstr(h, "sums=/etc/swm/esp") != NULL &&
			    strstr(h, "*/post-remove/*)"),
			    "preboot: the hook lays the stub and the root's "
			    "newest three kernels, only on a mounted ESP "
			    "(test_byol_hook: what it does)");
		}
		{
			int	ipb = -1, iln = -1, irc, iumnt;
			size_t	k;

			for (k = 0; k < ep.n; k++) {
				if (ep.step[k].kind != STEP_CMD)
					continue;
				if (strcmp(ep.step[k].argv[0], "t") == 0 &&
				    cmd_has(&ep.step[k], "preboot"))
					ipb = (int)k;
				if (strcmp(ep.step[k].argv[0], "ln") == 0 &&
				    cmd_has(&ep.step[k], "/mnt/etc/kernel.d/"
				    "post-remove/60-scrotwmos-efi"))
					iln = (int)k;
			}
			irc = find_chroot(&ep, "xbps-reconfigure");
			iumnt = find_cmd(&ep, "umount");
			tally_check(iln >= 0 && iln < irc &&
			    cmd_has(&ep.step[iln],
			    "../post-install/60-scrotwmos-efi"),
			    "preboot: the same hook on a kernel's removal");
			tally_check(ipb > irc && ipb < iumnt &&
			    strcmp(ep.step[ipb].argv[2], "make") == 0 &&
			    strcmp(ep.step[ipb].argv[3],
			    "/mnt/boot/efi") == 0 &&
			    strcmp(ep.step[ipb].argv[4], "u") == 0 &&
			    strcmp(ep.step[ipb].argv[5], "/dev/vda2") == 0 &&
			    ep.step[ipb].secret && ep.step[ipb].input != NULL &&
			    strcmp(ep.step[ipb].input, "s3kr1t") == 0,
			    "preboot: the keys after the kernels, the "
			    "passphrase on stdin, a secret");
			tally_check(ipb >= 0 && ipb + 3 < (int)ep.n &&
			    cmd_has(&ep.step[ipb + 1],
			    "/mnt/boot/efi/EFI/BOOT/BOOTX64.EFI") &&
			    cmd_has(&ep.step[ipb + 2],
			    "/mnt/boot/efi/EFI/scrotwmos/kernels") &&
			    cmd_has(&ep.step[ipb + 3],
			    "/mnt/boot/efi/EFI/scrotwmos/keys.wrap") &&
			    strcmp(ep.step[ipb + 1].argv[0], "test") == 0 &&
			    strcmp(ep.step[ipb + 2].argv[0], "test") == 0 &&
			    strcmp(ep.step[ipb + 3].argv[0], "test") == 0,
			    "preboot: anti-brick, the boot file, a kernel "
			    "listed and the keys");
		}

		/*
		 * The TPM: the hook seals last when the root has its KEK, and
		 * a failed seal fails no kernel; tpm = no adds no step.
		 */
		{
			int	ih = find_write(&ep,
				    "/mnt/etc/kernel.d/post-install/"
				    "60-scrotwmos-efi");
			const char *h = ih >= 0 ? ep.step[ih].content : "";
			size_t	k;
			int	tpm = 0;

			for (k = 0; k < ep.n; k++)
				if (ep.step[k].kind == STEP_CMD &&
				    cmd_has(&ep.step[k], "tpm"))
					tpm = 1;
			tally_check(strstr(h, "[ -e /etc/swm/tpm.kek ] || "
			    "exit $rc\n") != NULL && strstr(h,
			    "[ -e /sys/kernel/security/tpm0/"
			    "binary_bios_measurements ] ||\n"
			    "    exit $rc\n"
			    "/usr/local/bin/swmtool preboot tpm seal ||") !=
			    NULL && strstr(h, "exit $rc\n") != NULL &&
			    !tpm, "tpm: the hook seals with the TPM on; no "
			    "TPM step when it is off");
		}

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
		tally_check(i_close >= 0 && i_close > i_umnt2,
		    "the mapper is closed after the unmount");
		/* order: format < open < mkfs < mount < grub */
		tally_check(i_fmt < i_open && i_open < i_mkroot2 &&
		    i_mkroot2 < i_mount2, "encrypt steps are correctly ordered");

		plan_free(&ep);
		answer_free(ans3);
	}

	/*
	 * byol's update: the ESP, the fill, lan0, vm, ct and the bridges, the
	 * kernel hook, then the sessions' call; its steps named once the
	 * root is open.
	 */
	{
		static const char *const	want[][9] = {
		    { "mount", "/dev/vda1", "/mnt/boot/efi" },
		    { "t", "fill", "byol-update", "r/byol", "/mnt" } };
		struct plan	 up;
		size_t		 k, j, at;
		int		 same = 1, i_hook, i_bind, i_run;

		tally_check(plan_byol_update("/dev/vda1", "/mnt", "t", "r",
		    sessions_none, &up, &up) == 0 && up.n > 0 &&
		    headings(&up) == 3, "update: planned, three steps");
		/* The ESP, the fill (the open cancels a stage: plan_byol_open). */
		for (k = 0; same && k < sizeof(want) / sizeof(want[0]); k++) {
			at = k;
			same = at < up.n && up.step[at].kind == STEP_CMD;
			for (j = 0; same && want[k][j] != NULL; j++)
				same = up.step[at].argv[j] != NULL &&
				    strcmp(up.step[at].argv[j], want[k][j]) == 0;
			same = same && up.step[at].argv[j] == NULL;
		}
		tally_check(find_store(&up, "cancel") == -1,
		    "update: no cancel of its own: the open's");
		/* After the fill: the hook written, /dev /proc /sys, its run. */
		i_hook = find_write(&up, "/post-install/60-scrotwmos-efi");
		i_bind = i_hook + 1;
		for (i_run = -1, k = 0; k < up.n; k++)
			if (up.step[k].kind == STEP_CMD &&
			    strcmp(up.step[k].argv[0], "chroot") == 0)
				i_run = (int)k;
		tally_check(same, "update: the ESP, then the fill");
		tally_check(up.n > 5 && up.step[2].kind == STEP_CMD &&
		    strcmp(up.step[2].argv[0], "t") == 0 &&
		    cmd_has(&up.step[2], "byol-lan0") &&
		    cmd_has(&up.step[2], "/mnt") &&
		    fill_step(&up.step[3], "t", "byol-vm-range", "/mnt") &&
		    fill_step(&up.step[4], "t", "byol-ct-user", "/mnt") &&
		    fill_step(&up.step[5], "t", "byol-vmnat", "/mnt"),
		    "update: then lan0, the build range, the ct user, the "
		    "bridges, as install's");
		tally_check(i_hook == 6 && up.n == 12 &&
		    cmd_has(&up.step[i_bind], "--rbind") &&
		    cmd_has(&up.step[i_bind + 1], "--rbind") &&
		    cmd_has(&up.step[i_bind + 2], "--bind") &&
		    i_run == (int)up.n - 2 && up.step[up.n - 1].kind ==
		    STEP_CALL && up.step[up.n - 1].call == sessions_none &&
		    up.step[up.n - 1].heading != NULL &&
		    strcmp(up.step[up.n - 1].heading,
		    "Updating session packages") == 0,
		    "update: the hook written, the binds (/sys alone), its run, "
		    "sessions");
		tally_check(strcmp(up.step[0].heading, "Installing scrotwmos")
		    == 0 && strcmp(up.step[i_hook].heading,
		    "Installing boot stub") == 0, "update: unnamed yet");
		plan_byol_name(&up, "0.0.2+g7ae172b", "0.0.1+g83367b5",
		    "6.12.9, 6.12.8");
		tally_check(strcmp(up.step[0].heading, "Installing scrotwmos "
		    "0.0.2+g7ae172b (was 0.0.1+g83367b5)") == 0 &&
		    strcmp(up.step[i_hook].heading, "Installing kernels "
		    "6.12.9, 6.12.8, initrds, boot stub") == 0 &&
		    headings(&up) == 3,
		    "update: its steps name the versions and kernels");
		plan_byol_name(&up, "0.0.1", "0.0.1", "6.12.9");
		tally_check(strcmp(up.step[0].heading,
		    "Reinstalling scrotwmos 0.0.1") == 0 &&
		    strcmp(up.step[i_hook].heading, "Installing kernel 6.12.9, "
		    "initrd, boot stub") == 0, "update: the same version, "
		    "one kernel");
		plan_byol_name(&up, "0.0.1", "", "");
		tally_check(strcmp(up.step[0].heading,
		    "Installing scrotwmos 0.0.1") == 0 &&
		    strcmp(up.step[i_hook].heading, "Installing boot stub") ==
		    0, "update: no version on the box, no kernel");
		plan_free(&up);
	}

	/*
	 * swmtool session on byol: the root opened as update opens it, and
	 * one session added on the running box (target ""), its uid past
	 * every one given, laid as the install lays it.
	 */
	{
		struct install_answer	*ans5 = answer_from(
		    "base = byol\nkeyboard = de\ndisk = largest\n"
		    "user = u\npassword_hash = " HASH "\ntimezone = UTC\n"
		    "session[dev-c] = vm\nsession_ws[dev-c] = 6\n"
		    "session_share[dev-c] = yes\n");
		static const char *const	want[][14] = {
		    { "mkdir", "-p", "/var/lib/scrotwmos/vm" },
		    { "mkdir", "-p", "/mnt" },
		    { "truncate", "-s", "32G", "/var/lib/scrotwmos/vm/dev-c.img" },
		    { "mkfs.xfs", "-q", "/var/lib/scrotwmos/vm/dev-c.img" },
		    { "mount", "-o", "loop", "/var/lib/scrotwmos/vm/dev-c.img",
		      "/mnt" },
		    { "t", "fill", "root", INSTALL_REPO_DEFAULT, "r/repo",
		      "r/kernels", "dev-c", "shell", "", "nohome",
		      "de_DE.UTF-8", "/mnt", "dark" },
		    { "umount", "/mnt" },
		    { "chown", "500005:500005", "/var/lib/scrotwmos/vm/dev-c.img" },
		    { "chmod", "0600", "/var/lib/scrotwmos/vm/dev-c.img" },
		    { "mkdir", "-p", "/share" },
		    { "t", "fill", "share", "510000", "/share" } };
		struct plan		 sp;
		size_t			 k, j;
		int			 same;

		tally_check(plan_byol_open("/dev/vda3", "swmsession-vda3",
		    "/mnt", "s3kr1t", NULL, "/proc/1/fd/9", &sp) == 0 &&
		    sp.n == 5 &&
		    sp.step[0].secret && strcmp(sp.step[0].input, "s3kr1t") ==
		    0 && strcmp(sp.step[0].argv[4], "/dev/vda3") == 0 &&
		    sp.step[0].heading != NULL &&
		    strcmp(sp.step[0].heading, "Unlocking root vda3") == 0 &&
		    find_store(&sp, "open") == 2 &&
		    strcmp(sp.step[2].argv[5], "/dev/mapper/swmsession-vda3") ==
		    0 && strcmp(sp.step[2].argv[6], "swmsession-vda3") == 0 &&
		    strcmp(sp.step[2].argv[7], "/mnt.store") == 0 &&
		    strcmp(sp.step[2].argv[8], "/proc/1/fd/9") == 0 &&
		    find_store(&sp, "mount") == 3 &&
		    strcmp(sp.step[3].argv[5], "/dev/mapper/swmsession-vda3") ==
		    0 && strcmp(sp.step[3].argv[6], "swmsession-vda3") == 0 &&
		    strcmp(sp.step[3].argv[7], "/mnt") == 0 &&
		    find_store(&sp, "cancel") == 4 &&
		    strcmp(sp.step[4].argv[7], "/mnt.store") == 0,
		    "session: the root opened by the password, its store opened "
		    "when it is one, by the root key, the root mounted, a staged "
		    "rollback cancelled");
		plan_free(&sp);
		memset(&sp, 0, sizeof(sp));
		plan_byol_sessions(ans5, 4, "", "t", "r/repo", "r/kernels",
		    &sp);
		same = sp.n == sizeof(want) / sizeof(want[0]);
		for (k = 0; same && k < sp.n; k++) {
			same = sp.step[k].kind == STEP_CMD;
			for (j = 0; same && want[k][j] != NULL; j++)
				same = sp.step[k].argv[j] != NULL &&
				    strcmp(sp.step[k].argv[j], want[k][j]) == 0;
			same = same && sp.step[k].argv[j] == NULL;
		}
		tally_check(same, "session: one added on the box, uid past "
		    "base, as the install lays it, the share with it");
		plan_free(&sp);
		answer_free(ans5);
	}

	return (tally_done());
}
