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

/* The machine's firmware, picked at install: see firmware.h. */

#include "firmware.h"
#include "install.h"
#include "lib/libkeys/keys.h"
#include "lib/libsession/beneath.h"

#include <sys/stat.h>
#include <sys/utsname.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <glob.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FW_SRC		"usr/lib/firmware/"
#define FW_KEYS		"/var/db/xbps/keys"
#define FW_CPUINFO_MAX	(1024 * 1024)
#define FW_MODALIAS_MAX	4096		/* sysfs's page */
#define FW_FAMILY_MAX	64		/* an Intel family's files, all told */

/* Whether keys_firmware_rec takes lib/firmware/name. */
static int
name_ok(const char *name)
{
	char	rec[KEYS_FIRMWARE_NAME_MAX + 2];
	uint8_t	scratch[KEYS_FIRMWARE_MAGIC_LEN + 2 +
		    KEYS_FIRMWARE_NAME_MAX + 4];
	size_t	len = 0, last = 0;

	if (snprintf(rec, sizeof(rec), KEYS_FIRMWARE_DIR "%s", name) >=
	    (int)sizeof(rec))
		return (0);
	return (keys_firmware_rec(scratch, sizeof(scratch), &len, &last, rec,
	    NULL, 0) == 0);
}

/*
 * A PCI device's sysfs attribute name, beside its modalias file at path,
 * as a number (class's 0x030000, boot_vga's 1); -1 when there is none.
 */
static long
dev_attr(const char *path, const char *name)
{
	char	 a[PATH_MAX], buf[32], *end;
	ssize_t	 r;
	long	 v;
	int	 fd;

	if (strstr(path, "/bus/pci/devices/") == NULL ||
	    snprintf(a, sizeof(a), "%.*s/%s", (int)(strrchr(path, '/') -
	    path), path, name) >= (int)sizeof(a) ||
	    (fd = open(a, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	r = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (r <= 0)
		return (-1);
	buf[r] = '\0';
	v = strtol(buf, &end, 0);
	return (end == buf || (*end != '\0' && *end != '\n') ? -1 : v);
}

/* A display-class or accelerator-class PCI function (a GPU, an NPU). */
static int
dev_gpu(const char *path)
{
	long	c = dev_attr(path, "class");

	return (c >= 0 && ((c >> 16) == 0x03 || (c >> 16) == 0x12));
}

/*
 * Whether the dom0 holds the device whose modalias file is path, by its
 * rule (kernel/host.fragment's pci-stub.ids, device_gpu_hold), not by
 * what this boot has done: every display-class and accelerator-class
 * function but the display GPU (boot_vga), and none when there is no
 * display GPU (disp 0).  No driver of dom0's binds a held one, so it
 * wants no firmware of dom0's: a VM it goes to brings its own.  A NIC
 * the boot also holds is the net VM's, which takes this set: it wants
 * its firmware.  The rule, not the live pci-stub mark: the same answer
 * on the stick, in rescue, on a running box and on a host that drives
 * its GPU (a refresh there took nouveau's every name).
 */
static int
dev_held(const char *path, int disp)
{
	return (disp && dev_gpu(path) && dev_attr(path, "boot_vga") != 1);
}

/*
 * Every device's modalias under sys: *dev (malloc'd, each malloc'd) and
 * *ndev.  A device that has none, or cannot be read, is not one; nor is
 * one the dom0 holds (dev_held).  0; 1 when sys cannot be walked; -1 on
 * no memory.
 */
static int
dev_aliases(const char *sys, char ***dev, size_t *ndev)
{
	char	 pat[PATH_MAX], buf[FW_MODALIAS_MAX], **v = NULL;
	glob_t	 g;
	size_t	 i, k = 0;
	ssize_t	 r;
	int	 fd, disp, rc = -1;

	*dev = NULL;
	*ndev = 0;
	if (snprintf(pat, sizeof(pat), "%s/bus/*/devices/*/modalias", sys) >=
	    (int)sizeof(pat))
		return (1);
	switch (glob(pat, 0, NULL, &g)) {
	case 0:
		break;
	case GLOB_NOMATCH:
		globfree(&g);
		return (0);
	case GLOB_NOSPACE:
		globfree(&g);
		return (-1);
	default:
		globfree(&g);
		return (1);
	}
	if ((v = calloc(g.gl_pathc, sizeof(*v))) == NULL)
		goto out;
	/* A display GPU, boot_vga: else the dom0 holds no GPU at all. */
	for (i = 0, disp = 0; i < g.gl_pathc && !disp; i++)
		disp = dev_gpu(g.gl_pathv[i]) &&
		    (dev_attr(g.gl_pathv[i], "class") >> 16) == 0x03 &&
		    dev_attr(g.gl_pathv[i], "boot_vga") == 1;
	for (i = 0; i < g.gl_pathc; i++) {
		if (dev_held(g.gl_pathv[i], disp) ||
		    (fd = open(g.gl_pathv[i], O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		r = read(fd, buf, sizeof(buf) - 1);
		(void)close(fd);
		if (r <= 0)
			continue;
		buf[r] = '\0';
		buf[strcspn(buf, "\n")] = '\0';
		if (buf[0] != '\0' && (v[k++] = strdup(buf)) == NULL)
			goto out;
	}
	*dev = v;
	*ndev = k;
	v = NULL;
	rc = 0;
out:
	while (v != NULL && k > 0)
		free(v[--k]);
	free(v);
	globfree(&g);
	return (rc);
}

/*
 * Whether this machine has map's driver mod: a device whose modalias one
 * of its ids matches, or it claims no device at all.  *net set when a
 * device it matches is a PCI network card (class 02, "bc02"): its
 * firmware goes to the net VM too (KEYS_FIRMWARE_NETVM).
 */
static int
mod_present(const struct fwmap *map, const char *mod, char *const *dev,
    size_t ndev, int *net)
{
	const struct fwmap_ent	*a;
	size_t			 i;
	int			 claims = 0, have = 0;

	*net = 0;
	for (a = map->alias; a->mod != NULL; a++) {
		if (strcmp(a->mod, mod) != 0)
			continue;
		claims = 1;
		for (i = 0; i < ndev; i++)
			if (fnmatch(a->val, dev[i], 0) == 0) {
				have = 1;
				if (strncmp(dev[i], "pci:", 4) == 0 &&
				    strstr(dev[i], "bc02sc") != NULL)
					*net = 1;
			}
	}
	return (have || !claims);
}

int
firmware_names(const struct fwmap *map, const char *sys, char **names,
    int *net, int max)
{
	const struct fwmap_ent	*f;
	const char		*mod = NULL;
	char			**dev;
	size_t			 ndev;
	int			 i, k = 0, have = 0, nic = 0;

	if ((i = dev_aliases(sys, &dev, &ndev)) != 0) {
		if (i < 0)
			return (-1);
		warnx("firmware: cannot read devices under %s", sys);
		return (0);
	}
	for (f = map->fw; f->mod != NULL; f++) {
		if (mod == NULL || strcmp(mod, f->mod) != 0) {
			mod = f->mod;
			have = mod_present(map, mod, dev, ndev, &nic);
		}
		if (!have)
			continue;
		for (i = 0; i < k; i++)
			if (strcmp(names[i], f->val) == 0)
				break;
		if (i < k) {
			net[i] |= nic;
			continue;
		}
		if (!name_ok(f->val)) {
			warnx("firmware: %s: not name to lay down", f->val);
			continue;
		}
		if (k == max) {
			warnx("firmware: more than %d wanted: %s and rest "
			    "left out", max, f->val);
			break;
		}
		net[k] = nic;
		if ((names[k] = strdup(f->val)) == NULL) {
			while (k > 0)
				free(names[--k]);
			k = -1;
			break;
		}
		k++;
	}
	while (ndev > 0)
		free(dev[--ndev]);
	free(dev);
	return (k);
}

const char *
firmware_pkg(const char *name)
{
	static const struct {
		const char	*prefix, *pkg;
	} map[] = {
		{ "regulatory.db", "wireless-regdb" },
		{ "i915/", "linux-firmware-intel" },
		{ "xe/", "linux-firmware-intel" },
		{ "amdgpu/", "linux-firmware-amd" },
		{ "radeon/", "linux-firmware-amd" },
		{ "amd/", "linux-firmware-amd" },
		{ "nvidia/", "linux-firmware-nvidia" },
		{ "brcm/", "linux-firmware-broadcom" },
		{ "cypress/", "linux-firmware-broadcom" },
	};
	size_t	i;

	for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
		if (strncmp(name, map[i].prefix, strlen(map[i].prefix)) == 0)
			return (map[i].pkg);
	/* NICs, wifi and bluetooth: rtl_nic, rtw*, ath*, mt76*, iwlwifi... */
	return ("linux-firmware-network");
}

/* The value of cpuinfo's first "key\t...: value" line, or NULL. */
static const char *
cpu_field(const char *cpuinfo, const char *key, char *v, size_t vlen)
{
	const char	*p = cpuinfo, *c, *e;
	size_t		 kl = strlen(key), n;

	for (; *p != '\0'; p = *e == '\0' ? e : e + 1) {
		e = p + strcspn(p, "\n");
		if (strncmp(p, key, kl) != 0 || (p[kl] != '\t' &&
		    p[kl] != ' ' && p[kl] != ':'))
			continue;
		if ((c = memchr(p, ':', (size_t)(e - p))) == NULL)
			continue;
		for (c++; c < e && *c == ' '; c++)
			;
		if ((n = (size_t)(e - c)) >= vlen)
			return (NULL);
		memcpy(v, c, n);
		v[n] = '\0';
		return (v);
	}
	return (NULL);
}

/* A decimal field 0..255, or -1. */
static int
cpu_num(const char *cpuinfo, const char *key)
{
	char	 v[16], *end;
	long	 n;

	if (cpu_field(cpuinfo, key, v, sizeof(v)) == NULL || v[0] < '0' ||
	    v[0] > '9')
		return (-1);
	errno = 0;
	n = strtol(v, &end, 10);
	return (errno != 0 || *end != '\0' || n > 255 ? -1 : (int)n);
}

int
firmware_ucode(const char *cpuinfo, const char **pkg, char *file,
    size_t filelen, const char **rec)
{
	char	vendor[32];
	int	fam, model, step, r;

	if (cpu_field(cpuinfo, "vendor_id", vendor, sizeof(vendor)) == NULL ||
	    (fam = cpu_num(cpuinfo, "cpu family")) < 0)
		return (-1);
	if (strcmp(vendor, "GenuineIntel") == 0) {
		if ((model = cpu_num(cpuinfo, "model")) < 0 ||
		    (step = cpu_num(cpuinfo, "stepping")) < 0)
			return (-1);
		*pkg = "intel-ucode";
		*rec = KEYS_FIRMWARE_UCODE_INTEL;
		r = snprintf(file, filelen, "intel-ucode/%02x-%02x-%02x",
		    fam, model, step);
	} else if (strcmp(vendor, "AuthenticAMD") == 0) {
		*pkg = "linux-firmware-amd";
		*rec = KEYS_FIRMWARE_UCODE_AMD;
		if (fam >= 0x15)
			r = snprintf(file, filelen,
			    "amd-ucode/microcode_amd_fam%02xh.bin", fam);
		else
			r = snprintf(file, filelen, "amd-ucode/microcode_amd.bin");
	} else
		return (-1);
	return (r < 0 || (size_t)r >= filelen ? -1 : 0);
}

/* A whole small file into a NUL-terminated malloc'd buffer, or NULL. */
static char *
slurp(const char *path, size_t max)
{
	char	*buf;
	size_t	 n = 0;
	ssize_t	 r;
	int	 fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (NULL);
	if ((buf = malloc(max + 1)) == NULL) {
		(void)close(fd);
		return (NULL);
	}
	while (n < max && (r = read(fd, buf + n, max - n)) > 0)
		n += (size_t)r;
	(void)close(fd);
	buf[n] = '\0';
	return (buf);
}

/* One file to lay: its record's name and where the scratch root has it. */
struct fw_file {
	char	rec[KEYS_FIRMWARE_NAME_MAX + 1];
	char	path[PATH_MAX];
	off_t	size;
	int	net;	/* a network card's: laid for the net VM too */
};

static int
fw_cmp(const void *a, const void *b)
{
	return (strcmp(((const struct fw_file *)a)->rec,
	    ((const struct fw_file *)b)->rec));
}

/*
 * A file under the scratch root rootfd, opened read-only never through a
 * link, nor out of the root: a package's link cannot point a read at the
 * installer's own files.  The fd, or -1.
 */
static int
fw_open(int rootfd, const char *rel)
{
	return (openat_beneath(rootfd, rel, O_RDONLY, 0, 0));
}

/*
 * Intel's Wi-Fi firmware by family.  iwlwifi declares one name a family,
 * iwlwifi-<mac>-<step>-<rf>-<step>-c<core>.ucode at its highest core
 * release and the MAC stepping a0, and asks at load for the card's own
 * stepping, from that core down to its lowest, then the family's .pnvm.
 * A name taken as declared lays down none of it (a Meteor Lake laptop's BE200: b0, c102
 * to c106 in Void's package).  So a declared name of that shape is its
 * family: file, with .zst cut, is the family's ucode at any MAC stepping
 * and a core no higher than the declared one, or its .pnvm.  1 when it
 * is, else 0.
 */
int
firmware_family(const char *decl, const char *file)
{
	const char	*dc = NULL, *fc, *dr, *fr, *p;
	char		*end;
	size_t		 pre, fl = strlen(file);
	unsigned long	 dmax, fcore;

	/* iwlwifi-<mac>-: decl's and file's alike, up to the MAC stepping. */
	if (strncmp(decl, "iwlwifi-", 8) != 0 ||
	    (dr = strchr(decl + 8, '-')) == NULL)
		return (0);
	pre = (size_t)(dr + 1 - decl);
	if (strncmp(file, decl, pre) != 0 || fl < pre + 2)
		return (0);
	/*
	 * The stepping, two characters, then the rest up to the last -c,
	 * the core's: the RF stepping before it may be c0 too.
	 */
	dr += 3;
	fr = file + pre + 2;
	for (p = dr; (p = strstr(p, "-c")) != NULL; p++)
		dc = p;
	if (dc == NULL)
		return (0);
	dmax = strtoul(dc + 2, &end, 10);
	if (end == dc + 2 || strcmp(end, ".ucode") != 0)
		return (0);
	if (fl >= 4 && strcmp(file + fl - 4, ".zst") == 0)
		fl -= 4;
	/* <rest>.pnvm */
	if ((size_t)(fl - (size_t)(fr - file)) == (size_t)(dc - dr) + 5 &&
	    strncmp(fr, dr, (size_t)(dc - dr)) == 0 &&
	    strncmp(fr + (dc - dr), ".pnvm", 5) == 0)
		return (1);
	/* <rest>-c<core>.ucode, core <= dmax */
	if (strncmp(fr, dr, (size_t)(dc - dr)) != 0)
		return (0);
	fc = fr + (dc - dr);
	if (strncmp(fc, "-c", 2) != 0)
		return (0);
	fcore = strtoul(fc + 2, &end, 10);
	return (end != fc + 2 && (size_t)(end - file) + 6 == fl &&
	    strncmp(end, ".ucode", 6) == 0 && fcore <= dmax);
}

/*
 * name in root's firmware as it is, or zstd'd: f filled, 0; -1 not there.
 * One link is followed, a relative one, the open of its target still
 * beneath the root and through no further link: linux-firmware names a
 * file by several, and Void ships Intel's Wi-Fi as links at the top to
 * intel/iwlwifi/ (the name the driver asks is the link's).  f->path is
 * the target, which fw_read opens; f->rec keeps the name.
 */
static int
fw_find(int rootfd, const char *name, const char *rec, struct fw_file *f)
{
	static const char *const	 sfx[] = { "", ".zst" };
	struct stat			 st;
	char				 lnk[PATH_MAX], *slash;
	ssize_t				 r;
	size_t				 i;
	int				 fd, ok;

	for (i = 0; i < sizeof(sfx) / sizeof(sfx[0]); i++) {
		if (snprintf(f->path, sizeof(f->path), FW_SRC "%s%s", name,
		    sfx[i]) >= (int)sizeof(f->path))
			continue;
		fd = fw_open(rootfd, f->path);
		if (fd < 0 && errno == ELOOP) {
			r = readlinkat(rootfd, f->path, lnk, sizeof(lnk) - 1);
			slash = strrchr(f->path, '/');
			if (r > 0 && slash != NULL && (lnk[r] = '\0',
			    lnk[0] != '/') && (size_t)(slash + 1 - f->path) +
			    (size_t)r < sizeof(f->path)) {
				memcpy(slash + 1, lnk, (size_t)r + 1);
				fd = fw_open(rootfd, f->path);
			}
		}
		if (fd < 0)
			continue;
		ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
		(void)close(fd);
		if (!ok)
			continue;
		if (snprintf(f->rec, sizeof(f->rec), "%s%s", rec, sfx[i]) >=
		    (int)sizeof(f->rec))
			return (-1);
		f->size = st.st_size;
		return (0);
	}
	return (-1);
}

/*
 * The family of decl (firmware_family) at the top of root's firmware:
 * for each MAC stepping, its highest core alone, as iwlwifi loads the
 * first it finds from its highest down and never one below it; and each
 * .pnvm.  Each found as fw_find finds a name, into files from *nf on,
 * below max.
 */
#define FW_FAMILY_STEPS	8		/* a family's MAC steppings, at most */
static void
fw_family_find(int rootfd, const char *decl, struct fw_file *files,
    size_t *nf, size_t max)
{
	char		 base[NAME_MAX + 1], rec[KEYS_FIRMWARE_NAME_MAX + 1];
	char		 best[FW_FAMILY_STEPS][NAME_MAX + 1];
	const char	*c, *p;
	struct dirent	*de;
	DIR		*d;
	size_t		 l, pre = (size_t)(strchr(decl + 8, '-') + 1 - decl);
	unsigned long	 core[FW_FAMILY_STEPS], v;
	int		 fd, i, ns = 0;

	if ((fd = openat_beneath(rootfd, FW_SRC, O_RDONLY | O_DIRECTORY, 0,
	    0)) < 0)
		return;
	if ((d = fdopendir(fd)) == NULL) {
		(void)close(fd);
		return;
	}
	while ((de = readdir(d)) != NULL) {
		if (!firmware_family(decl, de->d_name) ||
		    (l = strlen(de->d_name)) >= sizeof(base))
			continue;
		memcpy(base, de->d_name, l + 1);
		if (l > 4 && strcmp(base + l - 4, ".zst") == 0)
			base[l - 4] = '\0';
		l = strlen(base);
		if (l > 5 && strcmp(base + l - 5, ".pnvm") == 0) {
			if (*nf < max && snprintf(rec, sizeof(rec),
			    KEYS_FIRMWARE_DIR "%s", base) < (int)sizeof(rec) &&
			    name_ok(base) && fw_find(rootfd, base, rec,
			    &files[*nf]) == 0)
				(*nf)++;
			continue;
		}
		/* A ucode: its stepping's highest core kept for after. */
		for (c = NULL, p = base; (p = strstr(p, "-c")) != NULL; p++)
			c = p;
		v = strtoul(c + 2, NULL, 10);
		for (i = 0; i < ns &&
		    strncmp(best[i] + pre, base + pre, 2) != 0; i++)
			;
		if (i == ns) {
			if (ns == FW_FAMILY_STEPS)
				continue;
			ns++;
		} else if (v <= core[i])
			continue;
		core[i] = v;
		memcpy(best[i], base, l + 1);
	}
	(void)closedir(d);
	for (i = 0; i < ns && *nf < max; i++)
		if (snprintf(rec, sizeof(rec), KEYS_FIRMWARE_DIR "%s",
		    best[i]) < (int)sizeof(rec) && name_ok(best[i]) &&
		    fw_find(rootfd, best[i], rec, &files[*nf]) == 0)
			(*nf)++;
}

/*
 * Exactly f's bytes, read from the scratch root rootfd as fw_find saw it:
 * the same size, a regular file, never through a link.  malloc'd, or
 * NULL.
 */
static uint8_t *
fw_read(int rootfd, const struct fw_file *f)
{
	struct stat	 st;
	uint8_t		*buf = NULL;
	size_t		 n = 0;
	ssize_t		 r;
	int		 fd;

	if ((fd = fw_open(rootfd, f->path)) < 0)
		return (NULL);
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_size == f->size &&
	    (buf = malloc((size_t)f->size + 1)) != NULL) {
		while (n < (size_t)f->size && (r = read(fd, buf + n,
		    (size_t)f->size - n)) > 0)
			n += (size_t)r;
		if (n != (size_t)f->size) {
			free(buf);
			buf = NULL;
		}
	}
	(void)close(fd);
	return (buf);
}

/* The keys xbps holds in root: how many, or -1. */
static int
fw_nkeys(const char *root)
{
	char		 dir[PATH_MAX];
	DIR		*d;
	struct dirent	*de;
	int		 n = 0;

	if (snprintf(dir, sizeof(dir), "%s%s", root, FW_KEYS) >=
	    (int)sizeof(dir) || (d = opendir(dir)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.')
			n++;
	(void)closedir(d);
	return (n);
}

/* xbps's keys into the scratch root, as the repo's signatures need. */
static int
fw_keys(const char *root)
{
	char		 dir[PATH_MAX], to[PATH_MAX], from[PATH_MAX];
	DIR		*d;
	struct dirent	*de;
	int		 rc = 0;

	if (snprintf(dir, sizeof(dir), "%s%s", root, FW_KEYS) >=
	    (int)sizeof(dir) || mkdirs(dir, 0755) != 0 ||
	    (d = opendir(FW_KEYS)) == NULL)
		return (-1);
	while (rc == 0 && (de = readdir(d)) != NULL) {
		if (strstr(de->d_name, ".plist") == NULL)
			continue;
		if (snprintf(from, sizeof(from), FW_KEYS "/%s", de->d_name) >=
		    (int)sizeof(from) || snprintf(to, sizeof(to), "%s/%s",
		    dir, de->d_name) >= (int)sizeof(to) ||
		    copy_file(from, AT_FDCWD, to, 0644) != 0)
			rc = -1;
	}
	(void)closedir(d);
	return (rc);
}

/*
 * The names this machine's devices want, by the device table this swmtool
 * was built with; said when there is none, or it is another kernel's.
 */
static int
fw_wanted(char **names, int *net)
{
	struct utsname	u;

	if (firmware_map.fw[0].mod == NULL) {
		warnx("firmware: this swmtool has no device table (built "
		    "without the kernel): no device's firmware");
		return (0);
	}
	if (uname(&u) == 0 && strcmp(u.release, firmware_map.release) != 0)
		warnx("firmware: device table is kernel %s's, this is "
		    "%s: taken as it is", firmware_map.release, u.release);
	return (firmware_names(&firmware_map, "/sys", names, net,
	    FIRMWARE_NAMES_MAX));
}

int
firmware_collect(const char *repo, uint8_t **out, size_t *len)
{
	int		 net[FIRMWARE_NAMES_MAX];
	char		*names[FIRMWARE_NAMES_MAX], *cpu, root[] =
			    "/tmp/swm-fw.XXXXXX", cache[PATH_MAX];
	char		 ufile[64], rec[KEYS_FIRMWARE_NAME_MAX + 1];
	const char	*pkgs[FIRMWARE_NAMES_MAX + 1], *upkg = NULL;
	char		 nonfree[PATH_MAX];
	const char	*urec = NULL;
	const char	*rm[] = { "rm", "-rf", root, NULL };
	struct fw_file	*files = NULL;
	uint8_t		*buf = NULL, *data;
	size_t		 cap, nf = 0, i, k, last, gone = 0, laid = 0;
	int		 n, np = 0, j, rc = 0, made = 0, rootfd = -1, nk;

	*out = NULL;
	*len = 0;
	if ((n = fw_wanted(names, net)) < 0)
		return (-1);
	if ((cpu = slurp("/proc/cpuinfo", FW_CPUINFO_MAX)) != NULL &&
	    firmware_ucode(cpu, &upkg, ufile, sizeof(ufile), &urec) != 0)
		upkg = NULL;
	free(cpu);
	if (n == 0 && upkg == NULL) {
		log_only("firmware: none asked for\n");
		return (0);
	}

	/* The packages, each once: the names', then the microcode's. */
	for (j = 0; j <= n; j++) {
		const char	*p = j < n ? firmware_pkg(names[j]) : upkg;

		for (i = 0; p != NULL && i < (size_t)np; i++)
			if (strcmp(pkgs[i], p) == 0)
				p = NULL;
		if (p != NULL)
			pkgs[np++] = p;
	}
	/* Void ships the Intel microcode from its nonfree repository. */
	if (snprintf(nonfree, sizeof(nonfree), "%.*s/nonfree",
	    (int)(strlen(repo) - (repo[strlen(repo) - 1] == '/')), repo) >=
	    (int)sizeof(nonfree)) {
		warnx("firmware: %s: too long", repo);
		goto done;
	}
	if (mkdtemp(root) == NULL) {
		warn("firmware: scratch root");
		goto done;
	}
	made = 1;
	if (snprintf(cache, sizeof(cache), "%s/cache", root) >=
	    (int)sizeof(cache) || fw_keys(root) != 0) {
		warnx("firmware: repo's keys into %s", root);
		goto done;
	}
	/*
	 * No shell in root: a package script fails, it never runs.  After,
	 * still none, and no key xbps was not given (a mirror over plain
	 * http could offer one, which only xbps's default answer refuses):
	 * else nothing of it is taken.
	 */
	/* One package at a time: one not there costs its own files alone. */
	nk = fw_nkeys(root);
	for (i = 0; i < (size_t)np; i++) {
		const char	*argv[] = { "xbps-install", "-S", "-y", "-r",
				    root, "-R", strcmp(pkgs[i], "intel-ucode") ==
				    0 ? nonfree : repo, "-c", cache, pkgs[i],
				    NULL };

		if (run_tool("fetch firmware package", argv, NULL) != 0)
			warnx("firmware: %s: not fetched", pkgs[i]);
	}
	if ((rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    faccessat(rootfd, "bin/sh", F_OK, AT_SYMLINK_NOFOLLOW) == 0 ||
	    faccessat(rootfd, "usr/bin/sh", F_OK, AT_SYMLINK_NOFOLLOW) == 0 ||
	    nk < 0 || fw_nkeys(root) != nk) {
		warnx("firmware: scratch root has shell, or key it was "
		    "not given: none laid down");
		goto done;
	}

	/* Twice: a network card's files are laid again for the net VM. */
	if ((files = calloc(2 * ((size_t)n + FW_FAMILY_MAX + 1),
	    sizeof(*files))) == NULL) {
		rc = -1;
		goto done;
	}
	/*
	 * A driver names every firmware it may ask for, often more than a
	 * package ships (older versions): those are counted, not each said.
	 * An Intel Wi-Fi name is its family (firmware_family): every file of
	 * it at the top of the package's firmware, FW_FAMILY_MAX at most in
	 * all.
	 */
	for (j = 0; j < n; j++) {
		(void)snprintf(rec, sizeof(rec), KEYS_FIRMWARE_DIR "%s",
		    names[j]);
		k = nf;
		if (firmware_family(names[j], names[j]))
			fw_family_find(rootfd, names[j], files, &nf,
			    (size_t)n + FW_FAMILY_MAX);
		else if (fw_find(rootfd, names[j], rec, &files[nf]) == 0)
			nf++;
		if (nf == k)
			gone++;
		for (; k < nf; k++)
			files[k].net = net[j];
	}
	if (gone > 0)
		log_only("firmware: %zu of %d names no package ships\n", gone,
		    n);
	if (upkg != NULL) {
		if (fw_find(rootfd, ufile, urec, &files[nf]) == 0 &&
		    strcmp(files[nf].rec, urec) == 0)
			nf++;
		else
			warnx("firmware: no microcode %s in %s", ufile, upkg);
	}
	qsort(files, nf, sizeof(files[0]), fw_cmp);
	/* A family's file may be a declared name too, or both x and x.zst. */
	for (i = k = 0; i < nf; i++)
		if (k == 0 || strcmp(files[i].rec, files[k - 1].rec) != 0)
			files[k++] = files[i];
		else
			files[k - 1].net |= files[i].net;
	nf = k;
	/*
	 * A network card's files again under KEYS_FIRMWARE_NETVM: the net VM
	 * is given that directory alone, not every device's firmware, which
	 * it unpacks into its own RAM (114 MB of
	 * it in 256 MiB, a panic at boot).
	 */
	for (i = 0, k = nf; i < nf; i++) {
		if (!files[i].net)
			continue;
		files[k] = files[i];
		if (snprintf(files[k].rec, sizeof(files[k].rec), "%s%s%s",
		    KEYS_FIRMWARE_DIR, KEYS_FIRMWARE_NETVM, files[i].rec +
		    sizeof(KEYS_FIRMWARE_DIR) - 1) < (int)sizeof(files[k].rec))
			k++;
	}
	if (k > nf) {
		nf = k;
		qsort(files, nf, sizeof(files[0]), fw_cmp);
	}
	for (i = 0, cap = KEYS_FIRMWARE_MAGIC_LEN; i < nf; i++)
		cap += 2 + strlen(files[i].rec) + 4 + (size_t)files[i].size;
	if (cap > KEYS_FIRMWARE_MAX) {
		warnx("firmware: %zu bytes, more than %u: none laid down", cap,
		    KEYS_FIRMWARE_MAX);
		goto done;
	}
	if (nf > 0 && (buf = malloc(cap)) == NULL) {
		rc = -1;
		goto done;
	}
	/* One file that cannot be laid is left out, said; the rest stay. */
	for (i = 0, k = 0, last = 0; i < nf; i++) {
		if ((data = fw_read(rootfd, &files[i])) == NULL ||
		    keys_firmware_rec(buf, cap, &k, &last, files[i].rec, data,
		    (uint32_t)files[i].size) != 0) {
			warnx("firmware: %s: cannot lay it down", files[i].rec);
			free(data);
			continue;
		}
		free(data);
		laid++;
	}
	if (laid > 0)
		log_only("firmware: %zu files laid down, %zu bytes\n", laid, k);
	if (k > 0) {
		*out = buf;
		*len = k;
	} else
		free(buf);
done:
	free(files);
	if (rootfd >= 0)
		(void)close(rootfd);
	if (made)
		(void)run_tool("remove firmware's scratch root", rm, NULL);
	for (j = 0; j < n; j++)
		free(names[j]);
	if (rc == 0 && *out == NULL)
		log_only("firmware: none laid down\n");
	return (rc);
}
