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
 * swmtool vm image build void [--repo URL] [--dir DIR] -- a Void base
 * image for swmtool vm create, made on this box: no installer, nothing
 * mounted, no loop device.
 *
 *   VM_IMAGES/void-<YYYYMMDD>.qcow2	the disk, sparse qcow2, 0444
 *   VM_IMAGES/void-<YYYYMMDD>.sha256	its sha256sum(1) line
 *   VM_IMAGES/void-<YYYYMMDD>.log	the tools' words
 *   VM_IMAGES/void-<YYYYMMDD>.yaml	what this OS needs of qemu, beyond
 *					what create writes
 *
 * The root: xbps-install -r into a directory from the Void mirror (the
 * box's own repository, as byol's fill set it, or --repo), signatures
 * checked against the keys this box trusts.  base-minimal, linux (its
 * firmware ignored: a VM has no such hardware), openssh, dhcpcd,
 * opendoas, openntpd (byol's clock), e2fsprogs (resize2fs: swmseed grows
 * the root to a larger disk), iproute2 (lo up at boot), xbps; dracut and eudev come with linux.
 * Then the disk: one MBR partition at 1 MiB (sfdisk on the
 * file), the root's ext4 made from the directory at that offset (mke2fs
 * -d -E offset), and GRUB for BIOS: SeaBIOS is qemu's default, so the
 * VM's YAML names no firmware.  GRUB because it reads ext4 itself: the
 * kernel stays in the root's /boot, and xbps updates it in the VM with
 * no boot partition and no boot loader run (a kernel hook links
 * /boot/vmlinuz to the new one).  Its core goes in the gap before the
 * partition, boot.img's code in the MBR: two writes to the file, as
 * grub-bios-setup would make them.  extlinux installs only into a
 * mounted file system, syslinux only onto FAT.  GRUB comes from the
 * mirror too, into a tools root of its own (grub-mkimage run there by
 * chroot), so the image needs none of it.  The host's qemu-img converts
 * the disk.
 *
 * All of it is vmb_build's work (vm_image_fedora.c), as root of a user
 * and a pid namespace of its own over the build range (vm_become_range),
 * never as the host's root: the packages' scripts and dracut run there,
 * and mke2fs -d records the owners that namespace sees.  vmb_build takes
 * the disk and the log back and lays them with vm_image_seal (vm_image.c),
 * the disk's sum and fragment beside it.
 *
 * Each boot: swmseed, /etc/rc.local, reads the seed (vm_image.c's: a
 * vfat labelled SWMSEED) before runit starts any service; sshd and
 * dhcpcd start on its files.  The console is hvc0, a getty on it; sshd
 * takes keys alone, never root.
 */

#include "installer/appliance.h"	/* fill_file_at */
#include "installer/ct.h"
#include "installer/install.h"
#include "installer/vm.h"
#include "lib/libsession/beneath.h"

#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define IMG_SIZE	(8ULL << 30)	/* the disk, sparse */
#define IMG_SECTOR	512
#define IMG_START	2048		/* its partition from 1 MiB */
#define IMG_MBR_CODE	440		/* boot.img's code, the MBR's */
#define IMG_REPO_CONF	"/etc/xbps.d/00-repository-main.conf"
#define IMG_GRUB	"usr/lib/grub/i386-pc"	/* in the tools root */
#define IMG_UUID	37
#define IMG_STAGE2	"etc/runit/2"	/* runit's stage 2: rc.local, runsvdir */
#define IMG_STAGE2_MAX	(64 << 10)
#define IMG_RC_LOCAL	"/etc/rc.local"
#define IMG_RUNSVDIR	"runsvdir -P"

/*
 * The VM's packages; linux's firmware ignored (img_ignore).  e2fsprogs
 * for resize2fs (swmseed's grow); sfdisk and partx are util-linux's.
 * acpid for the power button (QMP system_powerdown, swmtool vm stop):
 * its handler.sh runs shutdown -P on button/power.  iproute2 for lo:
 * runit-void's core-services/05-misc.sh sets it up with ip, and
 * base-minimal has no ip (lo down: no ssh -R, nothing on 127.0.0.1).
 */
static const char *const	img_pkgs[] = { "base-minimal", "linux",
    "openssh", "dhcpcd", "opendoas", "openntpd", "e2fsprogs", "acpid",
    "iproute2", NULL };
/* The tools root's: its /lib links, GRUB. */
static const char *const	img_tools[] = { "base-files", "grub", NULL };
/* GRUB's core: the BIOS disk, the MBR, ext4, its config, a kernel. */
static const char *const	img_grub_mods[] = { "biosdisk", "part_msdos",
    "ext2", "normal", "linux", NULL };

/* runit's services the VM runs; the VT getties go (no screen). */
static const char *const	img_services[] = { "dhcpcd", "sshd",
    "openntpd", "agetty-hvc0", "swmseed", "acpid", NULL };

/*
 * A container's (swmtool ct image build void): no kernel, no boot
 * loader, no DHCP client (the host sets its NICs, ct_run.c).  sshd and
 * the console's getty on (ct_console_conf).
 */
static const char *const	ct_pkgs[] = { "base-minimal", "openssh",
    "opendoas", "xbps", NULL };
static const char *const	ct_services[] = { "sshd", CT_CONSOLE_SV, NULL };
/*
 * The console's getty's conf: /dev/console is ct console's pty (ct_run.c),
 * no modem lines (-L), its speed no matter; the far end a terminal
 * emulator, as ct exec's caller's.
 */
static const char	ct_console_conf[] =
    "# scrotwmos: ct console's pty (swmtool ct image build).\n"
    "GETTY_ARGS=\"-L\"\n"
    "BAUD_RATE=38400\n"
    "TERM_NAME=xterm-256color\n";

static const char	img_ignore[] =
    "# scrotwmos: a VM has no such hardware (swmtool vm image build).\n"
    "ignorepkg=linux-firmware-network\n"
    "ignorepkg=linux-firmware-intel\n"
    "ignorepkg=linux-firmware-nvidia\n"
    "ignorepkg=linux-firmware-amd\n"
    "ignorepkg=sof-firmware\n"
    "ignorepkg=alsa-firmware\n";

/* dracut runs chrooted at the build, no /sys to read: every driver. */
static const char	img_dracut[] =
    "# scrotwmos: built off the VM (swmtool vm image build): all drivers.\n"
    "hostonly=no\n";

static const char	img_kernel_hook[] =
    "#!/bin/sh\n"
    "# scrotwmos: GRUB boots /boot/vmlinuz and /boot/initramfs.img\n"
    "# (swmtool vm image build): the kernel just installed.\n"
    "[ -f \"boot/vmlinuz-$2\" ] || exit 0\n"
    "ln -sfn \"vmlinuz-$2\" boot/vmlinuz\n"
    "ln -sfn \"initramfs-$2.img\" boot/initramfs.img\n";

static const char	img_sshd[] =
    "# scrotwmos: keys alone, never root (swmtool vm image build).\n"
    "PermitRootLogin no\n"
    "PubkeyAuthentication yes\n"
    "PasswordAuthentication no\n"
    "KbdInteractiveAuthentication no\n"
    "AuthenticationMethods publickey\n"
    SSHD_NO_RSA;

/* dhcpcd with swmseed's conf when the VM has a NIC on a bridge. */
static const char	img_dhcpcd_conf[] =
    "# scrotwmos: swmseed's conf (the bridge NICs' static addresses).\n"
    "[ -r /run/swmseed/dhcpcd.conf ] &&\n"
    "    OPTS='-M -q -f /run/swmseed/dhcpcd.conf'\n";

/* The seed's passhash is wheel's password: doas asks for it. */
static const char	img_doas[] = "permit persist :wheel\n";

/*
 * The seed, /etc/rc.local: Void's stage 2 runs it once a boot, before
 * runsvdir, so sshd and dhcpcd start on its files (the user, the host
 * keys, the bridge NICs' conf), a seed or none.
 */
static const char	img_seed[] =
	"#!/bin/sh\n"
	"# scrotwmos: swmtool vm's seed, by runit's stage 2 before any service.\n"
	"# The seed: a vfat labelled SWMSEED, read-only, its files\n"
	"# hostname, user, authorized_keys, passhash ($2b$), update (boot|no), id.\n"
	"# No seed: the VM boots, ssh with no users.  A new id: new host keys and\n"
	"# machine-id.  update=boot: /etc/dhcpcd.exit-hook's, on the first route.\n"
	"# nat_mac, nat_addr, nat_gw, nat_dns (nat1_, nat2_ more): a NIC on\n"
	"# a bridge of the box's, static, by dhcpcd's conf for it; no DHCP\n"
	"# there.\n"
	"R=${SWMSEED_ROOT:-}\n"
	"run=${SWMSEED_RUN:-/run/swmseed}\n"
	"seed=${SWMSEED_DIR:-}\n"
	"net=${SWMSEED_NET:-/sys/class/net}\n"
	"lib=$R/var/lib/swmseed\n"
	"exec >> \"$R/var/log/swmseed.log\" 2>&1\n"
	"say() { printf 'swmseed: %s\\n' \"$*\"; }\n"
	"mkdir -p \"$run\" \"$lib\"\n"
	"# The seed disk's every read bounded, into a copy of root's alone: a\n"
	"# disk that hangs or fails is no seed, said, and the boot goes on.\n"
	"if [ -z \"$seed\" ]; then\n"
	"\tdev=$(timeout -k 5 10 blkid -L SWMSEED)\n"
	"\t[ $? -ne 124 ] || say \"blkid: timed out\"\n"
	"\tif [ -n \"$dev\" ]; then\n"
	"\t\tmkdir -p \"$run/mnt\"\n"
	"\t\trm -rf \"$run/seed\"\n"
	"\t\tmkdir -m 700 \"$run/seed\"\n"
	"\t\tif ! timeout -k 5 10 mount -t vfat \\\n"
	"\t\t    -o ro,nosuid,nodev,noexec,umask=077 \"$dev\" \"$run/mnt\"; then\n"
	"\t\t\tsay \"$dev: not mounted\"\n"
	"\t\telif timeout -k 5 30 cp -R \"$run/mnt/.\" \"$run/seed/\"; then\n"
	"\t\t\tseed=$run/seed\n"
	"\t\telse\n"
	"\t\t\tsay \"$dev: not read\"\n"
	"\t\tfi\n"
	"\t\ttimeout -k 5 10 umount \"$run/mnt\" 2>/dev/null\n"
	"\tfi\n"
	"fi\n"
	"[ -n \"$seed\" ] || say \"no seed\"\n"
	"# A seed file's first line, its CR gone; nothing with none.\n"
	"val() {\n"
	"\t[ -n \"$seed\" ] && [ -f \"$seed/$1\" ] &&\n"
	"\t    sed -n '1{s/\\r$//;p;}' \"$seed/$1\"\n"
	"}\n"
	"h=$(val hostname) u=$(val user) p=$(val passhash) up=$(val update)\n"
	"id=$(val id)\n"
	"\n"
	"case $h in\n"
	"''|-*|*[!A-Za-z0-9.-]*)\n"
	"\t[ -z \"$h\" ] || say \"hostname $h: refused\"\n"
	"\th= ;;\n"
	"esac\n"
	"[ ${#h} -le 63 ] || { say \"hostname: over 63\"; h=; }\n"
	"if [ -n \"$h\" ]; then\n"
	"\tprintf '%s\\n' \"$h\" > \"$R/etc/hostname\"\n"
	"\thostname \"$h\"\n"
	"fi\n"
	"\n"
	"newid() {\n"
	"\ttr -d '-' < /proc/sys/kernel/random/uuid > \"$R/etc/machine-id\"\n"
	"}\n"
	"case $id in *[!A-Za-z0-9._-]*) say \"id: refused\"; id= ;; esac\n"
	"[ ${#id} -le 64 ] || { say \"id: over 64\"; id=; }\n"
	"was=$(cat \"$lib/id\" 2>/dev/null)\n"
	"if [ -n \"$id\" ] && [ \"$id\" != \"$was\" ]; then\n"
	"\trm -f \"$R\"/etc/ssh/ssh_host_*\n"
	"\tssh-keygen -q -t ed25519 -N '' \\\n"
	"\t    -f \"$R/etc/ssh/ssh_host_ed25519_key\"\n"
	"\tnewid\n"
	"\tprintf '%s\\n' \"$id\" > \"$lib/id\"\n"
	"\tsay \"id $id: new host keys, machine-id\"\n"
	"fi\n"
	"[ -s \"$R/etc/machine-id\" ] || newid\n"
	"\n"
	"case $u in\n"
	"''|[!a-z_]*|*[!a-z0-9_-]*)\n"
	"\t[ -z \"$u\" ] || say \"user $u: refused\"\n"
	"\tu= ;;\n"
	"esac\n"
	"[ ${#u} -le 32 ] || { say \"user: over 32\"; u=; }\n"
	"ent=\n"
	"if [ -n \"$u\" ]; then\n"
	"\tent=$(grep \"^$u:\" \"$R/etc/passwd\")\n"
	"\tif [ -z \"$ent\" ] && useradd ${R:+-R \"$R\"} -m -G wheel -s /bin/sh \\\n"
	"\t    -p '*' \"$u\"; then\n"
	"\t\tent=$(grep \"^$u:\" \"$R/etc/passwd\")\n"
	"\t\tsay \"user $u: made\"\n"
	"\tfi\n"
	"fi\n"
	"uid=$(printf '%s\\n' \"$ent\" | cut -d: -f3)\n"
	"gid=$(printf '%s\\n' \"$ent\" | cut -d: -f4)\n"
	"home=$(printf '%s\\n' \"$ent\" | cut -d: -f6)\n"
	"if [ -n \"$ent\" ] && [ \"$uid\" -lt 1000 ]; then\n"
	"\tsay \"user $u: a system account, refused\"\n"
	"\tent=\n"
	"fi\n"
	"if [ -n \"$ent\" ]; then\n"
	"\t# The seed's bcrypt hash its password (the console, doas), or none:\n"
	"\t# keys alone.  sshd takes keys alone either way.\n"
	"\tcase $p in\n"
	"\t'$2b$'[0-9][0-9]'$'*) pw=set ;;\n"
	"\t*) [ -z \"$p\" ] || say \"passhash: not \\$2b\\$\"; p='*' pw=none ;;\n"
	"\tesac\n"
	"\tcase $p in\n"
	"\t*[!./A-Za-z0-9\\$*]*) say \"passhash: refused\"; p='*' pw=none ;;\n"
	"\tesac\n"
	"\tusermod ${R:+-R \"$R\"} -a -G wheel \"$u\"\n"
	"\t# The hash on chpasswd's stdin: usermod -p would show it to ps.\n"
	"\tprintf '%s:%s\\n' \"$u\" \"$p\" | chpasswd ${R:+-R \"$R\"} -e\n"
	"\t# Laid by the user, not root: a link the user puts in its home\n"
	"\t# leads where the user may write anyway, never to root's files.\n"
	"\t# No keys in the seed: an empty file, none.\n"
	"\tk=$seed/authorized_keys\n"
	"\t[ -f \"$k\" ] || k=/dev/null\n"
	"\tsetpriv --reuid=\"$uid\" --regid=\"$gid\" --clear-groups sh -c \\\n"
	"\t    'umask 077 && mkdir -p \"$0\" && chmod 700 \"$0\" &&\n"
	"\t    cat > \"$0/.authorized_keys.new\" &&\n"
	"\t    mv -f \"$0/.authorized_keys.new\" \"$0/authorized_keys\"' \\\n"
	"\t    \"$R$home/.ssh\" < \"$k\" || say \"user $u: keys not laid\"\n"
	"\tsay \"user $u: keys, password $pw\"\n"
	"fi\n"
	"\n"
	"# Each NIC on a bridge of the box's, the links of the seed's\n"
	"# nat_mac, nat1_mac and nat2_mac: static, by a dhcpcd conf of the\n"
	"# image's own lines and theirs; a gateway's default route after a\n"
	"# DHCP NIC's (metric), one with none no route (nogateway).\n"
	"rm -f \"$run/dhcpcd.conf\" \"$run/dhcpcd.nat\"\n"
	"for p in nat nat1 nat2; do\n"
	"\tnm=$(val ${p}_mac) na=$(val ${p}_addr)\n"
	"\tng=$(val ${p}_gw) nd=$(val ${p}_dns)\n"
	"\t[ -n \"$nm\" ] || continue\n"
	"\tok=1 nif=\n"
	"\t[ ${#nm} -eq 17 ] || ok=\n"
	"\tcase $nm$na$ng$nd in *[!0-9a-f:./]*) ok= ;; esac\n"
	"\t[ -n \"$na\" ] || ok=\n"
	"\t[ -n \"$ok\" ] || say \"$p: refused\"\n"
	"\tfor d in \"$net\"/*; do\n"
	"\t\t[ -n \"$ok\" ] &&\n"
	"\t\t    [ \"$(cat \"$d/address\" 2>/dev/null)\" = \"$nm\" ] &&\n"
	"\t\t    nif=${d##*/}\n"
	"\tdone\n"
	"\tif [ -n \"$nif\" ]; then\n"
	"\t\t{ printf '\\ninterface %s\\nmetric 2000\\n' \"$nif\"\n"
	"\t\t  printf 'static ip_address=%s\\n' \"$na\"\n"
	"\t\t  if [ -n \"$ng\" ]; then\n"
	"\t\t\tprintf 'static routers=%s\\n' \"$ng\"\n"
	"\t\t  else\n"
	"\t\t\tprintf 'nogateway\\n'\n"
	"\t\t  fi\n"
	"\t\t  [ -z \"$nd\" ] ||\n"
	"\t\t      printf 'static domain_name_servers=%s\\n' \"$nd\"\n"
	"\t\t} >> \"$run/dhcpcd.nat\"\n"
	"\t\tsay \"$p $nif: $na\"\n"
	"\telif [ -n \"$ok\" ]; then\n"
	"\t\tsay \"$p $nm: no NIC\"\n"
	"\tfi\n"
	"done\n"
	"if [ -f \"$run/dhcpcd.nat\" ]; then\n"
	"\t{ cat \"$R/etc/dhcpcd.conf\" 2>/dev/null\n"
	"\t  cat \"$run/dhcpcd.nat\"\n"
	"\t} > \"$run/dhcpcd.conf\"\n"
	"\trm -f \"$run/dhcpcd.nat\"\n"
	"fi\n"
	"rm -rf \"$run/seed\"\n"
	"rm -f \"$run/update\"\n"
	"if [ \"$up\" = boot ]; then\n"
	"\t: > \"$run/update\"\n"
	"\tsay \"update: on the first route\"\n"
	"fi\n"
;

/*
 * swmseed, a runit service: the root to its disk's end, each boot.
 * create's disk may be larger than the image's.  Bounded, never fatal:
 * the partition grown when it ends short of the disk, then resize2fs
 * (nothing to do once grown).
 */
static const char	img_grow[] =
	"#!/bin/sh\n"
	"# scrotwmos: the root to its disk's end (swmtool vm image build).\n"
	"exec >> /var/log/swmseed.log 2>&1\n"
	"say() { printf 'swmseed: %s\\n' \"$*\"; }\n"
	"grow() {\n"
	"\tdev=$(findmnt -nro SOURCE /) && [ -b \"$dev\" ] || return 0\n"
	"\t[ \"$(findmnt -nro FSTYPE /)\" = ext4 ] || return 0\n"
	"\ts=/sys/class/block/${dev##*/}\n"
	"\t[ -r \"$s/partition\" ] || return 0\n"
	"\tn=$(cat \"$s/partition\")\n"
	"\td=$(basename \"$(readlink -f \"$s/..\")\")\n"
	"\tend=$(($(cat \"$s/start\") + $(cat \"$s/size\")))\n"
	"\tif [ $(($(cat \"/sys/block/$d/size\") - end)) -ge 2048 ]; then\n"
	"\t\tsay \"$dev: to the end of /dev/$d\"\n"
	"\t\techo ', +' | timeout 60 sfdisk -q --no-reread \\\n"
	"\t\t    --no-tell-kernel -N \"$n\" \"/dev/$d\" &&\n"
	"\t\t    timeout 60 partx -u -n \"$n\" \"/dev/$d\" ||\n"
	"\t\t    { say \"$dev: not grown\"; return 0; }\n"
	"\tfi\n"
	"\ttimeout 600 resize2fs \"$dev\" > /dev/null 2>&1 ||\n"
	"\t    say \"$dev: resize2fs failed\"\n"
	"}\n"
	"grow\n"
	"exec pause\n"
;

/*
 * The seed's update=boot, by dhcpcd-run-hooks (sourced: its names
 * swm_): once a boot, on the first lease or static address with a
 * router, in the background, each xbps-install bounded; dhcpcd does
 * not wait for it.
 */
static const char	img_dhcpcd_hook[] =
	"# scrotwmos: swmseed's update=boot (swmtool vm image build).\n"
	"swm_run=${SWMSEED_RUN:-/run/swmseed}\n"
	"case $reason in\n"
	"BOUND|REBOOT|STATIC)\n"
	"\tif [ -n \"$new_routers\" ] && [ -e \"$swm_run/update\" ] &&\n"
	"\t    mkdir \"$swm_run/updating\" 2>/dev/null; then\n"
	"\t\t(\n"
	"\t\t\techo \"swmseed: update\"\n"
	"\t\t\tif timeout 600 xbps-install -Syu xbps &&\n"
	"\t\t\t    timeout 1800 xbps-install -yu; then\n"
	"\t\t\t\techo \"swmseed: update: done\"\n"
	"\t\t\telse\n"
	"\t\t\t\techo \"swmseed: update: failed\"\n"
	"\t\t\tfi\n"
	"\t\t) < /dev/null >> \"${SWMSEED_ROOT:-}/var/log/swmseed.log\" 2>&1 &\n"
	"\tfi ;;\n"
	"esac\n";

static const char	img_yaml[] =
    "# swmtool vm image build void: what this image needs of qemu, beyond\n"
    "# what swmtool vm create writes.  It boots by SeaBIOS, qemu's\n"
    "# default: no firmware option.  The RNG feeds sshd's first keys.\n"
    "device:\n"
    "  - virtio-rng-pci\n";

/*
 * xbps-install into a root: <root> <repo> <cache> <package>....  The
 * repo keys this box trusts first, so xbps checks the mirror's
 * signatures; a mirror (not a local path) the root's own repository.
 */
static const char	img_xbps[] =
    "set -eu\n"
    "root=$1 repo=$2 cache=$3\n"
    "shift 3\n"
    "mkdir -p \"$root/var/db/xbps/keys\" \"$root/etc/xbps.d\"\n"
    "cp /var/db/xbps/keys/*.plist \"$root/var/db/xbps/keys/\"\n"
    "case $repo in\n"
    "http://*|https://*)\n"
    "\tprintf 'repository=%s\\n' \"$repo\" \\\n"
    "\t    > \"$root" IMG_REPO_CONF "\" ;;\n"
    "esac\n"
    "xbps-install -S -y -r \"$root\" -R \"$repo\" -c \"$cache\" \"$@\"\n";

/* What a build is made from: its name, void-<date>, and the mirror. */
struct img_from {
	char		 name[32];
	const char	*repo;
};

/* The work's paths, in vmb_build's w. */
struct img {
	char	root[VMB_PATH];		/* w/root, the VM's */
	char	tools[VMB_PATH];	/* w/tools, GRUB's */
	char	cache[VMB_PATH];	/* w/cache, xbps' */
	char	raw[VMB_PATH];		/* w/disk.raw */
	char	qcow2[VMB_PATH];	/* w/disk.qcow2, vmb_build's */
	char	uuid[IMG_UUID];		/* the root's file system */
	char	kver[64];		/* its kernel */
};

static void
img_usage(void)
{
	fprintf(stderr, "usage: swmtool vm image build void [--repo URL] "
	    "[--dir DIR]\n");
}

static int	pathf(char *, size_t, const char *, ...)
    __attribute__((format(printf, 3, 4)));

/* A path into b (n bytes).  0, or -1 said: too long. */
static int
pathf(char *b, size_t n, const char *fmt, ...)
{
	va_list	ap;
	int	r;

	va_start(ap, fmt);
	r = vsnprintf(b, n, fmt, ap);
	va_end(ap);
	if (r < 0 || (size_t)r >= n) {
		warnx("%s: path too long", b);
		return (-1);
	}
	return (0);
}

/*
 * The box's mirror: the first repository= of its repository config
 * (byol's fill writes it), else Void's default.
 */
static char *
img_repo(void)
{
	char	*line = NULL, *r = NULL;
	size_t	 cap = 0;
	ssize_t	 n;
	FILE	*f;

	if ((f = fopen(IMG_REPO_CONF, "re")) != NULL) {
		while (r == NULL && (n = getline(&line, &cap, f)) > 0) {
			line[strcspn(line, "\r\n")] = '\0';
			if (strncmp(line, "repository=", 11) == 0)
				r = strdup(line + 11);
		}
		free(line);
		(void)fclose(f);
	}
	return (r != NULL ? r : strdup(INSTALL_REPO_DEFAULT));
}

static int
img_uuid(char *u)
{
	int	fd;

	if ((fd = open("/proc/sys/kernel/random/uuid", O_RDONLY |
	    O_CLOEXEC)) < 0 || read(fd, u, IMG_UUID - 1) != IMG_UUID - 1) {
		warn("uuid");
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	u[IMG_UUID - 1] = '\0';
	return (0);
}

/* xbps-install pkgs into root (img_xbps).  0, or -1 said. */
static int
img_install(const struct img *im, const char *repo, const char *root,
    const char *const *pkgs)
{
	const char	*av[32];
	size_t		 n = 0, i;

	av[n++] = "sh";
	av[n++] = "-c";
	av[n++] = img_xbps;
	av[n++] = "xbps";
	av[n++] = root;
	av[n++] = repo;
	av[n++] = im->cache;
	for (i = 0; pkgs[i] != NULL; i++)
		av[n++] = pkgs[i];
	av[n] = NULL;
	return (run_tool("xbps-install", av, NULL));
}

/* words as rel under rootfd, its directory made first.  0, or -1 said. */
static int
img_file(int rootfd, const char *rel, const char *words, mode_t mode)
{
	char	dir[PATH_MAX], *slash;
	int	d, rc;

	(void)strlcpy(dir, rel, sizeof(dir));
	if ((slash = strrchr(dir, '/')) == NULL)
		return (-1);
	*slash = '\0';
	if (mkdir_beneath(rootfd, dir, 0755) != 0 ||
	    (d = openat_beneath(rootfd, dir, O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0) {
		warn("%s in image", dir);
		return (-1);
	}
	rc = fill_file_at(d, slash + 1, words, strlen(words), mode);
	(void)close(d);
	return (rc);
}

/* A link name -> to in rel under rootfd, replacing one there. */
static int
img_link(int rootfd, const char *rel, const char *name, const char *to)
{
	int	d;

	if (mkdir_beneath(rootfd, rel, 0755) != 0 ||
	    (d = openat_beneath(rootfd, rel, O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0) {
		warn("%s in image", rel);
		return (-1);
	}
	if ((unlinkat(d, name, 0) != 0 && errno != ENOENT) ||
	    symlinkat(to, d, name) != 0) {
		warn("%s/%s in image", rel, name);
		(void)close(d);
		return (-1);
	}
	(void)close(d);
	return (0);
}

/*
 * Each entry of rel under rootfd that starts with pre: the one kernel's
 * version into kver (pre "vmlinuz-"), or, kver NULL, unlinked.
 */
static int
img_scan(int rootfd, const char *rel, const char *pre, char *kver,
    size_t kn)
{
	struct dirent	*de;
	DIR		*dp;
	size_t		 pl = strlen(pre);
	int		 d, n = 0;

	if ((d = openat_beneath(rootfd, rel, O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0 || (dp = fdopendir(d)) == NULL) {
		if (d >= 0)
			(void)close(d);
		if (kver == NULL && errno == ENOENT)
			return (0);
		warn("%s in image", rel);
		return (-1);
	}
	while ((de = readdir(dp)) != NULL) {
		if (strncmp(de->d_name, pre, pl) != 0)
			continue;
		if (kver == NULL) {
			if (unlinkat(dirfd(dp), de->d_name, 0) != 0)
				warn("%s/%s in image", rel, de->d_name);
		} else if (n++ == 0)
			(void)strlcpy(kver, de->d_name + pl, kn);
	}
	(void)closedir(dp);
	if (kver != NULL && n != 1) {
		warnx("%s in image: %d kernels, not one", rel, n);
		return (-1);
	}
	return (0);
}

/*
 * The root's userland, a VM's and a container's: the seed's script as
 * rc.local, dhcpcd's conf for the seed's bridge NICs, sshd and doas,
 * each runsvdir entry starting getty off, then services on; no host
 * keys, no machine-id, root locked.  0, or -1 said.
 */
static int
img_userland(const struct img *im, int fd, const char *const services[],
    const char *getty)
{
	const char *const	av[] = { "usermod", "-R", im->root, "-p", "!",
	    "root", NULL };
	char			buf[128];
	size_t			i;

	if (img_file(fd, "etc/hostname", "void\n", 0644) != 0 ||
	    img_file(fd, "etc/rc.local", img_seed, 0755) != 0 ||
	    img_file(fd, "etc/sv/dhcpcd/conf", img_dhcpcd_conf, 0644) != 0 ||
	    img_file(fd, "etc/sv/sshd/run", SSHD_RUN, 0755) != 0 ||
	    img_file(fd, "etc/xbps.d/10-swm-sshd.conf", SSHD_PRESERVE,
	    0644) != 0 ||
	    img_file(fd, "etc/ssh/sshd_config.d/10-swm-vm.conf", img_sshd,
	    0644) != 0 ||
	    img_file(fd, "etc/doas.conf", img_doas, 0400) != 0)
		return (-1);
	if (img_scan(fd, "etc/runit/runsvdir/default", getty, NULL, 0) != 0)
		return (-1);
	for (i = 0; services[i] != NULL; i++) {
		(void)snprintf(buf, sizeof(buf), "/etc/sv/%s", services[i]);
		if (img_link(fd, "etc/runit/runsvdir/default", services[i],
		    buf) != 0)
			return (-1);
	}
	if (fill_ssh_client(fd) != 0 ||
	    img_scan(fd, "etc/ssh", "ssh_host_", NULL, 0) != 0 ||
	    img_scan(fd, "etc", "machine-id", NULL, 0) != 0)
		return (-1);
	return (run_tool("usermod", av, NULL) != 0 ? -1 : 0);
}

/*
 * The root made a VM: its fstab, GRUB's config and the kernel's links,
 * the seed, sshd, doas, its services; no host keys, no machine-id, root
 * locked.
 */
static int
img_configure(struct img *im)
{
	char	buf[1024], vmlinuz[96], initrd[96];
	int	fd, rc = -1;

	if ((fd = open(im->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("%s", im->root);
		return (-1);
	}
	if (img_scan(fd, "boot", "vmlinuz-", im->kver, sizeof(im->kver)) != 0)
		goto out;
	(void)snprintf(vmlinuz, sizeof(vmlinuz), "vmlinuz-%s", im->kver);
	(void)snprintf(initrd, sizeof(initrd), "initramfs-%s.img", im->kver);
	if (img_link(fd, "boot", "vmlinuz", vmlinuz) != 0 ||
	    img_link(fd, "boot", "initramfs.img", initrd) != 0 ||
	    img_file(fd, "etc/kernel.d/post-install/60-swm-boot",
	    img_kernel_hook, 0755) != 0)
		goto out;
	/*
	 * hvc0 the VM's console, its getty's; tty0 last, /dev/console: the
	 * kernel opens that before virtio_console loads, and an init with no
	 * console leaves dracut in its shell.
	 */
	(void)snprintf(buf, sizeof(buf), "# scrotwmos: swmtool vm image "
	    "build.\nset timeout=0\nmenuentry void {\n"
	    "\tlinux /boot/vmlinuz root=UUID=%s ro quiet console=hvc0 "
	    "console=tty0\n\tinitrd /boot/initramfs.img\n}\n", im->uuid);
	if (img_file(fd, "boot/grub/grub.cfg", buf, 0644) != 0)
		goto out;
	(void)snprintf(buf, sizeof(buf), "UUID=%s / ext4 rw,relatime 0 1\n"
	    "tmpfs /tmp tmpfs defaults,nosuid,nodev 0 0\n", im->uuid);
	if (img_file(fd, "etc/fstab", buf, 0644) != 0 ||
	    img_file(fd, "etc/sv/swmseed/run", img_grow, 0755) != 0 ||
	    img_file(fd, "etc/dhcpcd.exit-hook", img_dhcpcd_hook, 0644) != 0 ||
	    img_userland(im, fd, img_services, "agetty-tty") != 0)
		goto out;
	rc = 0;
out:
	(void)close(fd);
	return (rc);
}

/* The raw disk, IMG_SIZE sparse, its one partition from IMG_START. */
static int
img_partition(const struct img *im)
{
	const char *const	av[] = { "sfdisk", "-q", im->raw, NULL };
	char			table[] = "label: dos\n"
	    "start=2048, type=83, bootable\n";
	int			fd;

	if ((fd = open(im->raw, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
	    0600)) < 0 || ftruncate(fd, (off_t)IMG_SIZE) != 0) {
		warn("%s", im->raw);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	return (run_tool("sfdisk", av, table));
}

/* The root's ext4, made from its directory, in the partition. */
static int
img_mkfs(const struct img *im)
{
	char		 opt[64], size[32];
	const char	*av[] = { "mke2fs", "-q", "-F", "-t", "ext4", "-d",
	    im->root, "-L", "void", "-U", im->uuid, "-E", opt, im->raw, size,
	    NULL };

	(void)snprintf(opt, sizeof(opt), "offset=%llu,nodiscard",
	    (unsigned long long)IMG_START * IMG_SECTOR);
	(void)snprintf(size, sizeof(size), "%lluk",
	    (IMG_SIZE - (unsigned long long)IMG_START * IMG_SECTOR) / 1024);
	return (run_tool("mke2fs", av, (char *)NULL));
}

/* The file at path whole into *buf, at most max bytes.  Its length, -1. */
static ssize_t
img_slurp(const char *path, char **buf, size_t max)
{
	struct stat	sb;
	ssize_t		r = -1;
	int		fd;

	*buf = NULL;
	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
	    fstat(fd, &sb) != 0 || sb.st_size <= 0 ||
	    (size_t)sb.st_size > max || (*buf = malloc((size_t)sb.st_size)) ==
	    NULL || read(fd, *buf, (size_t)sb.st_size) != sb.st_size) {
		warn("%s", path);
		free(*buf);
		*buf = NULL;
	} else
		r = sb.st_size;
	if (fd >= 0)
		(void)close(fd);
	return (r);
}

/*
 * The seed is rc.local's: the root's runit stage 2, /etc/runit/2, must
 * run it before its runsvdir starts sshd and dhcpcd.  0, or -1 said.
 */
static int
img_stage2(const struct img *im)
{
	char	 path[VMB_PATH], *buf, *rc, *sv;
	ssize_t	 n;
	int	 ok;

	if (pathf(path, sizeof(path), "%s/%s", im->root, IMG_STAGE2) != 0 ||
	    (n = img_slurp(path, &buf, IMG_STAGE2_MAX)) < 0)
		return (-1);
	rc = memmem(buf, (size_t)n, IMG_RC_LOCAL, sizeof(IMG_RC_LOCAL) - 1);
	sv = memmem(buf, (size_t)n, IMG_RUNSVDIR, sizeof(IMG_RUNSVDIR) - 1);
	ok = rc != NULL && sv != NULL && rc < sv;
	free(buf);
	if (!ok) {
		warnx("%s: runs no %s before %s", IMG_STAGE2, IMG_RC_LOCAL,
		    IMG_RUNSVDIR);
		return (-1);
	}
	return (0);
}

/*
 * GRUB for BIOS: its core (grub-mkimage in the tools root) in the gap
 * from sector 1, boot.img's code in the MBR before the table; both are
 * made for those places (boot.img reads sector 1, the core's blocklist
 * the sectors after its own), as grub-bios-setup writes them.
 */
static int
img_grub(const struct img *im)
{
	const char	*av[16];
	char		 path[PATH_MAX], *boot = NULL, *core = NULL;
	ssize_t		 nb, nc;
	size_t		 n = 0, i;
	int		 fd = -1, rc = -1;

	av[n++] = "chroot";
	av[n++] = im->tools;
	av[n++] = "grub-mkimage";
	av[n++] = "-O";
	av[n++] = "i386-pc";
	av[n++] = "-o";
	av[n++] = "/core.img";
	av[n++] = "-p";
	av[n++] = "(,msdos1)/boot/grub";
	for (i = 0; img_grub_mods[i] != NULL; i++)
		av[n++] = img_grub_mods[i];
	av[n] = NULL;
	if (run_tool("grub-mkimage", av, NULL) != 0)
		return (-1);
	if (pathf(path, sizeof(path), "%s/%s/boot.img", im->tools,
	    IMG_GRUB) != 0 ||
	    (nb = img_slurp(path, &boot, IMG_SECTOR)) != IMG_SECTOR ||
	    pathf(path, sizeof(path), "%s/%s", im->tools, "core.img") != 0 ||
	    (nc = img_slurp(path, &core, (IMG_START - 1) * IMG_SECTOR)) < 0)
		goto out;
	if ((fd = open(im->raw, O_WRONLY | O_CLOEXEC)) < 0 ||
	    pwrite(fd, boot, IMG_MBR_CODE, 0) != IMG_MBR_CODE ||
	    pwrite(fd, core, (size_t)nc, IMG_SECTOR) != nc || fsync(fd) != 0) {
		warn("%s", im->raw);
		goto out;
	}
	rc = 0;
out:
	if (fd >= 0)
		(void)close(fd);
	free(boot);
	free(core);
	return (rc);
}

/* The qcow2, sparse, by the host's qemu-img: vmb_build seals it. */
static int
img_convert(const struct img *im)
{
	const char *const	av[] = { "qemu-img", "convert", "-f", "raw",
	    "-O", "qcow2", im->raw, im->qcow2, NULL };

	return (run_tool("qemu-img", av, NULL));
}

/*
 * The work in w, vmb_build's, root of namespaces of its own over the
 * build range when root runs the build: the tools' words to
 * w/console.log, the disk w/disk.qcow2.  0, or 1 said.
 */
static int
work(const void *arg, const char *w, const char *self)
{
	const struct img_from	*from = arg;
	struct img		 im;
	char			 log[VMB_PATH];
	int			 logfd, rootfd, rc = 1;

	memset(&im, 0, sizeof(im));
	vmb_at(im.root, sizeof(im.root), w, "root");
	vmb_at(im.tools, sizeof(im.tools), w, "tools");
	vmb_at(im.cache, sizeof(im.cache), w, "cache");
	vmb_at(im.raw, sizeof(im.raw), w, "disk.raw");
	vmb_at(im.qcow2, sizeof(im.qcow2), w, "disk.qcow2");
	if ((logfd = open(vmb_at(log, sizeof(log), w, "console.log"),
	    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0644)) < 0) {
		warn("%s", log);
		return (1);
	}
	if (img_uuid(im.uuid) != 0 || mkdir(im.root, 0755) != 0 ||
	    mkdir(im.tools, 0755) != 0) {
		warn("%s", w);
		(void)close(logfd);
		return (1);
	}
	exec_log(logfd);
	log_only("%s: from %s, root UUID %s\n", from->name, from->repo,
	    im.uuid);

	step_next("Installing Void");
	if ((rootfd = open(im.root, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) < 0) {
		warn("%s", im.root);
		goto fail;
	}
	if (img_file(rootfd, "etc/xbps.d/10-swm-vm.conf", img_ignore,
	    0644) != 0 || img_file(rootfd, "etc/dracut.conf.d/swm-vm.conf",
	    img_dracut, 0644) != 0) {
		(void)close(rootfd);
		goto fail;
	}
	(void)close(rootfd);
	if (img_install(&im, from->repo, im.root, img_pkgs) != 0)
		goto fail;
	step_next("Installing boot tools");
	if (img_install(&im, from->repo, im.tools, img_tools) != 0)
		goto fail;
	step_next("Configuring Void");
	if (img_configure(&im) != 0 || img_stage2(&im) != 0)
		goto fail;
	step_next("Partitioning disk");
	if (img_partition(&im) != 0)
		goto fail;
	step_next("Making file system");
	if (img_mkfs(&im) != 0)
		goto fail;
	step_next("Installing boot loader");
	if (img_grub(&im) != 0)
		goto fail;
	step_next("Converting disk");
	if (img_convert(&im) != 0)
		goto fail;
	log_only("%s: kernel %s, done\n", from->name, im.kver);
	rc = 0;
fail:
	if (rc != 0)
		step_fail(NULL);
	exec_log(-1);
	(void)close(logfd);
	return (rc);
}

/*
 * A container's root: its userland alone (img_configure's half); its
 * rc.local is read by ct's pid 1 before runsvdir, as Void's stage 2
 * does (ct_run.c), its seed CT_SEED.  Its getty the console's alone.
 */
static int
ct_configure(const struct img *im)
{
	int	fd, rc;

	if ((fd = open(im->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("%s", im->root);
		return (-1);
	}
	rc = img_file(fd, "etc/sv/" CT_CONSOLE_SV "/conf", ct_console_conf,
	    0644) != 0 ? -1 : img_userland(im, fd, ct_services, "agetty-");
	(void)close(fd);
	return (rc);
}

/*
 * A container's image's work in w, vmb_build_root's: w/root, from the
 * mirror, made a container's (ct_configure).  0, or 1 said.
 */
static int
ct_work(const void *arg, const char *w, const char *self)
{
	const struct img_from	*from = arg;
	struct img		 im;
	char			 log[VMB_PATH];
	int			 logfd, rc = 1;

	memset(&im, 0, sizeof(im));
	vmb_at(im.root, sizeof(im.root), w, "root");
	vmb_at(im.cache, sizeof(im.cache), w, "cache");
	if ((logfd = open(vmb_at(log, sizeof(log), w, "console.log"),
	    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0644)) < 0) {
		warn("%s", log);
		return (1);
	}
	if (mkdir(im.root, 0755) != 0) {
		warn("%s", im.root);
		(void)close(logfd);
		return (1);
	}
	exec_log(logfd);
	log_only("%s: from %s\n", from->name, from->repo);
	step_next("Installing Void");
	if (img_install(&im, from->repo, im.root, ct_pkgs) != 0)
		goto fail;
	step_next("Configuring Void");
	if (ct_configure(&im) != 0)
		goto fail;
	/* The cache is no part of the image. */
	if (remove_beneath(AT_FDCWD, im.cache) != 0)
		warn("%s", im.cache);
	log_only("%s: done\n", from->name);
	rc = 0;
fail:
	if (rc != 0)
		step_fail(NULL);
	exec_log(-1);
	(void)close(logfd);
	return (rc);
}

/*
 * The options of both builds, --repo URL and (vm's alone) --dir DIR,
 * into *repo (malloc'd: the box's mirror without one) and *dir; the
 * image's name, <os>-<YYYYMMDD>, into name.  0; 2 said.
 */
static int
img_args(int argc, char **argv, int dir_ok, char **repo, const char **dir,
    char *name, size_t nn)
{
	struct tm	tm;
	time_t		now = time(NULL);
	int		i;

	*repo = NULL;
	for (i = 0; i < argc; i += 2) {
		if (i + 1 == argc)
			goto usage;
		if (strcmp(argv[i], "--repo") == 0) {
			free(*repo);
			if ((*repo = strdup(argv[i + 1])) == NULL)
				err(1, "strdup");
		} else if (dir_ok && strcmp(argv[i], "--dir") == 0)
			*dir = argv[i + 1];
		else
			goto usage;
	}
	if (*repo == NULL && (*repo = img_repo()) == NULL)
		err(1, "strdup");
	if (!answer_valid("repo", *repo)) {
		warnx("%s: not repo", *repo);
		goto fail;
	}
	if (localtime_r(&now, &tm) == NULL || strftime(name, nn,
	    "void-%Y%m%d", &tm) == 0)
		goto fail;
	return (0);
usage:
	if (dir_ok)
		img_usage();
	else
		fprintf(stderr, "usage: swmtool ct image build void "
		    "[--repo URL]\n");
fail:
	free(*repo);
	*repo = NULL;
	return (2);
}

int
ct_image_build_void(int argc, char **argv)
{
	struct img_from	 from;
	const char	*dir = CT_IMAGES;
	char		*repo;
	int		 rc;

	if (img_args(argc, argv, 0, &repo, &dir, from.name,
	    sizeof(from.name)) != 0)
		return (2);
	from.repo = repo;
	rc = vmb_build_root(from.name, dir, ct_work, &from,
	    ct_image_take);
	free(repo);
	return (rc);
}

/* swmtool vm image build void [--repo URL] [--dir DIR]: argv its options. */
int
vm_image_build_void(int argc, char **argv)
{
	struct img_from	 from;
	const char	*dir = VM_IMAGES;
	char		*repo;
	int		 rc;

	if (img_args(argc, argv, 1, &repo, &dir, from.name,
	    sizeof(from.name)) != 0)
		return (2);
	from.repo = repo;
	rc = vmb_build(from.name, dir, 0, work, &from,
	    img_yaml);
	free(repo);
	return (rc);
}
