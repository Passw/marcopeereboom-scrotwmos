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

#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <linux/openat2.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FW_SRC		"usr/lib/firmware/"
#define FW_KEYS		"/var/db/xbps/keys"
#define FW_REGDB	"regulatory.db"
#define FW_CPUINFO_MAX	(1024 * 1024)

/* Whether keys_firmware_rec takes lib/firmware/name. */
static int
name_ok(const char *name)
{
	char	rec[KEYS_FIRMWARE_NAME_MAX + 2];
	uint8_t	scratch[KEYS_FIRMWARE_MAGIC_LEN + 2 +
		    KEYS_FIRMWARE_NAME_MAX + 4];
	size_t	len = 0;

	if (snprintf(rec, sizeof(rec), KEYS_FIRMWARE_DIR "%s", name) >=
	    (int)sizeof(rec))
		return (0);
	return (keys_firmware_rec(scratch, sizeof(scratch), &len, rec, NULL,
	    0) == 0);
}

/*
 * Whether the marker at m opens its message as a driver says it: after
 * the line's "<level>[time] " (klogctl's), exactly "<driver> <device>: ".
 * A device's own strings the kernel prints -- a USB product name, say --
 * come after a third word, and are not taken.
 */
static int
fw_line(const char *log, const char *m)
{
	const char	*s = m, *b;
	int		 words = 0;

	while (s > log && s[-1] != '\n')
		s--;
	if ((b = memchr(s, ']', (size_t)(m - s))) != NULL)
		s = b + 1;
	while (s < m && *s == ' ')
		s++;
	if (m - s < 3 || m[-1] != ' ' || m[-2] != ':')
		return (0);
	for (b = s; b < m - 1; b++)
		if (*b == ' ')
			words++;
	return (words == 1 && *s != ' ');
}

/*
 * How a failed ask reads: the loader's line, and the line of a driver that
 * asks with firmware_request_nowarn and says it itself -- the loader then
 * says nothing (r8169: rtl_fw_request_firmware).  The name lies between a
 * mark and its end.
 */
static const struct {
	const char	*mark, *end;
} fw_marks[] = {
	{ "Direct firmware load for ", " failed" },
	{ "Unable to load firmware ", " (" },		/* r8169 */
};

/* The first mark in p, its index in *mi; NULL for none. */
static const char *
fw_next(const char *p, size_t *mi)
{
	const char	*m, *first = NULL;
	size_t		 i;

	for (i = 0; i < sizeof(fw_marks) / sizeof(fw_marks[0]); i++)
		if ((m = strstr(p, fw_marks[i].mark)) != NULL &&
		    (first == NULL || m < first)) {
			first = m;
			*mi = i;
		}
	return (first);
}

int
firmware_names(const char *log, char **names, int max)
{
	const char	*p, *e, *eol;
	char		 name[KEYS_FIRMWARE_NAME_MAX + 1];
	size_t		 n, mi = 0;
	int		 i, k = 0;

	for (p = log; (p = fw_next(p, &mi)) != NULL; p = e) {
		e = p + strlen(fw_marks[mi].mark);
		if (!fw_line(log, p))
			continue;
		p = e;
		/* The end on the mark's own line, or the line is passed. */
		eol = p + strcspn(p, "\n");
		if ((e = strstr(p, fw_marks[mi].end)) == NULL || e > eol) {
			e = eol;
			continue;
		}
		n = (size_t)(e - p);
		if (n == 0 || n >= sizeof(name))
			continue;
		memcpy(name, p, n);
		name[n] = '\0';
		for (i = 0; i < k; i++)
			if (strcmp(names[i], name) == 0)
				break;
		if (i < k)
			continue;
		if (!name_ok(name)) {
			warnx("firmware: %s: not a name to lay down", name);
			continue;
		}
		if (k == max) {
			warnx("firmware: more than %d asked for: %s and the "
			    "rest left out", max, name);
			break;
		}
		if ((names[k] = strdup(name)) == NULL) {
			while (k > 0)
				free(names[--k]);
			return (-1);
		}
		k++;
	}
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

/* The kernel's log, NUL-terminated, malloc'd; NULL when it cannot be read. */
static char *
kernel_log(void)
{
	char	*buf;
	int	 size, n;

	if ((size = klogctl(10 /* SYSLOG_ACTION_SIZE_BUFFER */, NULL, 0)) <=
	    0 || (buf = malloc((size_t)size + 1)) == NULL)
		return (NULL);
	if ((n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, buf, size)) < 0) {
		free(buf);
		return (NULL);
	}
	buf[n] = '\0';
	return (buf);
}

/* One file to lay: its record's name and where the scratch root has it. */
struct fw_file {
	char	rec[KEYS_FIRMWARE_NAME_MAX + 1];
	char	path[PATH_MAX];
	off_t	size;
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
	struct open_how	how;

	memset(&how, 0, sizeof(how));
	how.flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS;
	return ((int)syscall(SYS_openat2, rootfd, rel, &how, sizeof(how)));
}

/* name in root's firmware as it is, or zstd'd: f filled, 0; -1 not there. */
static int
fw_find(int rootfd, const char *name, const char *rec, struct fw_file *f)
{
	static const char *const	 sfx[] = { "", ".zst" };
	struct stat			 st;
	size_t				 i;
	int				 fd, ok;

	for (i = 0; i < sizeof(sfx) / sizeof(sfx[0]); i++) {
		if (snprintf(f->path, sizeof(f->path), FW_SRC "%s%s", name,
		    sfx[i]) >= (int)sizeof(f->path) ||
		    (fd = fw_open(rootfd, f->path)) < 0)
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

int
firmware_collect(const char *repo, uint8_t **out, size_t *len)
{
	char		*names[FIRMWARE_NAMES_MAX], *log, *cpu, root[] =
			    "/tmp/swm-fw.XXXXXX", cache[PATH_MAX];
	char		 ufile[64], rec[KEYS_FIRMWARE_NAME_MAX + 1];
	const char	*pkgs[FIRMWARE_NAMES_MAX + 1], *upkg = NULL;
	char		 nonfree[PATH_MAX];
	const char	*urec = NULL;
	const char	*rm[] = { "rm", "-rf", root, NULL };
	struct fw_file	 files[FIRMWARE_NAMES_MAX + 1];
	uint8_t		*buf = NULL, *data;
	size_t		 cap, nf = 0, i, k;
	int		 n = 0, np = 0, j, rc = 0, made = 0, rootfd = -1, nk;

	*out = NULL;
	*len = 0;
	if ((log = kernel_log()) == NULL)
		warnx("firmware: cannot read the kernel's log: none asked for");
	else if ((n = firmware_names(log, names, FIRMWARE_NAMES_MAX)) < 0) {
		free(log);
		return (-1);
	}
	free(log);
	if ((cpu = slurp("/proc/cpuinfo", FW_CPUINFO_MAX)) != NULL &&
	    firmware_ucode(cpu, &upkg, ufile, sizeof(ufile), &urec) != 0)
		upkg = NULL;
	free(cpu);
	if (n == 0 && upkg == NULL) {
		printf("firmware: none asked for\n");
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
		warn("firmware: a scratch root");
		goto done;
	}
	made = 1;
	if (snprintf(cache, sizeof(cache), "%s/cache", root) >=
	    (int)sizeof(cache) || fw_keys(root) != 0) {
		warnx("firmware: the repo's keys into %s", root);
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

		if (run_tool("fetch a firmware package", argv, NULL) != 0)
			warnx("firmware: %s: not fetched", pkgs[i]);
	}
	if ((rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    faccessat(rootfd, "bin/sh", F_OK, AT_SYMLINK_NOFOLLOW) == 0 ||
	    faccessat(rootfd, "usr/bin/sh", F_OK, AT_SYMLINK_NOFOLLOW) == 0 ||
	    nk < 0 || fw_nkeys(root) != nk) {
		warnx("firmware: the scratch root has a shell, or a key it was "
		    "not given: none laid down");
		goto done;
	}

	for (j = 0; j < n; j++) {
		(void)snprintf(rec, sizeof(rec), KEYS_FIRMWARE_DIR "%s",
		    names[j]);
		if (fw_find(rootfd, names[j], rec, &files[nf]) == 0)
			nf++;
		else
			warnx("firmware: %s: not in %s", names[j],
			    firmware_pkg(names[j]));
		/*
		 * cfg80211 asks regulatory.db's signature only once it has
		 * the database, so the installer's kernel never asks it: it
		 * goes with it.
		 */
		if (strcmp(names[j], FW_REGDB) == 0 && nf < FIRMWARE_NAMES_MAX &&
		    fw_find(rootfd, FW_REGDB ".p7s", KEYS_FIRMWARE_DIR FW_REGDB
		    ".p7s", &files[nf]) == 0)
			nf++;
	}
	if (upkg != NULL) {
		if (fw_find(rootfd, ufile, urec, &files[nf]) == 0 &&
		    strcmp(files[nf].rec, urec) == 0)
			nf++;
		else
			warnx("firmware: no microcode %s in %s", ufile, upkg);
	}
	qsort(files, nf, sizeof(files[0]), fw_cmp);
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
	for (i = 0, k = 0; i < nf; i++) {
		if ((data = fw_read(rootfd, &files[i])) == NULL ||
		    keys_firmware_rec(buf, cap, &k, files[i].rec, data,
		    (uint32_t)files[i].size) != 0) {
			warnx("firmware: %s: cannot lay it down", files[i].rec);
			free(data);
			continue;
		}
		free(data);
		printf("firmware: %s (%lld bytes)\n", files[i].rec,
		    (long long)files[i].size);
	}
	if (k > 0) {
		*out = buf;
		*len = k;
	} else
		free(buf);
done:
	if (rootfd >= 0)
		(void)close(rootfd);
	if (made)
		(void)run_tool("remove the firmware's scratch root", rm, NULL);
	for (j = 0; j < n; j++)
		free(names[j]);
	if (rc == 0 && *out == NULL)
		printf("firmware: none laid down\n");
	return (rc);
}
