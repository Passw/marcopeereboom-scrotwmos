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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* O_PATH */
#endif

/*
 * The signed guest blob: resolution and signature verification, shared
 * by the VMM (run standalone, resolving from its own tree) and the
 * launcher (which opens the blob and hands the VMM the descriptor, so a
 * VMM flipped to the session uid never has to reach the tree); and the
 * open of a file from media nobody vouches for, which the blob directory
 * is and the monitor's image store too.  See kernel_blob.h for the
 * contract.
 */

#include <sys/types.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "beneath.h"
#include "kernel_blob.h"
#include "../libdigest/sha256.h"
#include "../libsignify/verify.h"

/*
 * The index, read once into memory.  The verifier checks the signature
 * over exactly these bytes, handed to it in memory, and the entry is
 * then parsed from the same bytes, so what was verified is what is
 * parsed, whatever happens to the file afterwards.  An index is a few
 * lines; a file larger than INDEX_MAX is not one, and a signature is
 * smaller still (its reader bounds it again).
 */
#define INDEX_MAX	65536

int
blob_fdcheck(int fd, const char *name, off_t max, struct stat *st,
    char *errbuf, size_t errlen)
{
	int	fl;

	if (fd < 0) {
		snprintf(errbuf, errlen, "%s: %s", name, strerror(errno));
		return (-1);
	}
	/* Stdio closed would make it fd 0: never an option. */
	if (fd < 3) {
		snprintf(errbuf, errlen, "%s: stdio is not open", name);
		goto bad;
	}
	if (fstat(fd, st) != 0) {
		snprintf(errbuf, errlen, "%s: fstat: %s", name,
		    strerror(errno));
		goto bad;
	}
	if (!S_ISREG(st->st_mode)) {
		snprintf(errbuf, errlen, "%s: not a regular file", name);
		goto bad;
	}
	if (st->st_size > max) {
		snprintf(errbuf, errlen, "%s: %lld bytes, more than %lld",
		    name, (long long)st->st_size, (long long)max);
		goto bad;
	}
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) != 0) {
		snprintf(errbuf, errlen, "%s: fcntl: %s", name,
		    strerror(errno));
		goto bad;
	}
	return (fd);
bad:
	(void)close(fd);
	return (-1);
}

int
blob_openat(int dirfd, const char *rel, const char *name, int flags,
    off_t max, struct stat *st, char *errbuf, size_t errlen)
{
	int	fd;

	fd = openat_beneath(dirfd, rel, flags | O_NONBLOCK | O_NOCTTY, 0, 0);
	return (blob_fdcheck(fd, name, max, st, errbuf, errlen));
}

static ssize_t
read_index(int dfd, const char *dir, const char *iname, char *buf,
    size_t len, char *errbuf, size_t errlen)
{
	struct stat	st;
	char		path[PATH_MAX + 64];
	ssize_t		n;
	size_t		got;
	int		fd;

	(void)snprintf(path, sizeof(path), "%s/%s", dir, iname);
	fd = blob_openat(dfd, iname, path, O_RDONLY, (off_t)len - 1, &st,
	    errbuf, errlen);
	if (fd < 0)
		return (-1);
	/* The file can grow after the fstat: the read is bounded too. */
	for (got = 0; got < len - 1; got += (size_t)n) {
		n = read(fd, buf + got, len - 1 - got);
		if (n < 0) {
			snprintf(errbuf, errlen, "read %s: %s", path,
			    strerror(errno));
			(void)close(fd);
			return (-1);
		}
		if (n == 0)
			break;
	}
	(void)close(fd);
	if (got >= len - 1) {
		snprintf(errbuf, errlen, "%s: larger than an index", path);
		return (-1);
	}
	buf[got] = '\0';
	return ((ssize_t)got);
}

/*
 * The signature check, in process: the tree's pubkey (kernel/keys) and
 * the index's detached signify signature (index.sig in the blob dir),
 * Ed25519 over exactly the index bytes we hold -- no fork, no /bin/sh,
 * no verifier script on the boot path.  The blob's own digest is not
 * checked here: index_blob returns the digest from these verified bytes
 * and the loader holds the bytes it maps against it (arch_load_kernel,
 * by descriptor), which is where a swapped blob is caught; swmtool
 * kernel-verify, the build's and the operator's check of a blob
 * directory, hashes it.  The pubkey is trusted transitively: the launcher
 * reaches this only for a tree session_launcher_tree_root vouched for
 * (root owned, its marker not writable by others), so keys/ inside it
 * inherits that trust -- do not move keys/ to a less protected directory.
 * The blob directory is not trusted: on an appliance it is the world's
 * kernel store, mounted over build/, which an offline writer with the
 * world's credentials can change.  The signature is the blob directory's,
 * the index's name and .sig, opened beneath it as the index is.
 */
static int
verify_blob(const char *root, const char *flavor, int dfd, const char *dir,
    const char *iname, const char *index, size_t len, char *errbuf,
    size_t errlen)
{
	struct stat	st;
	char		pub[PATH_MAX], sig[PATH_MAX], sname[64], why[256];
	int		fd, rv;

	if (snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", root) >=
	    (int)sizeof(pub) ||
	    snprintf(sname, sizeof(sname), "%s.sig", iname) >=
	    (int)sizeof(sname) ||
	    snprintf(sig, sizeof(sig), "%s/%s", dir, sname) >=
	    (int)sizeof(sig)) {
		snprintf(errbuf, errlen, "blob key or signature path too long");
		return (-1);
	}
	fd = blob_openat(dfd, sname, sig, O_RDONLY, INDEX_MAX, &st,
	    errbuf, errlen);
	if (fd < 0)
		return (-1);
	rv = signify_verify(pub, fd, sig, (const uint8_t *)index, len, why,
	    sizeof(why));
	(void)close(fd);
	if (rv != 0) {
		snprintf(errbuf, errlen, "%s: %s, refusing to boot", flavor, why);
		return (-1);
	}
	return (0);
}

/*
 * The flavor's entry, from the verified bytes: the blob's name, a plain
 * file name in the blob directory, and its digest, 64 hex digits the
 * loader holds the bytes it maps against.  Returns 0 on a good entry,
 * -1 when the flavor's entry is malformed, and 1 when no entry names the
 * flavor -- two different failures the caller reports apart.
 */
static int
index_blob(const char *index, const char *flavor, char *blob, size_t len,
    char *hash, size_t hlen)
{
	char		 f[64], v[64], h[128], b[256];
	const char	*line, *nl;

	for (line = index; *line != '\0'; line = nl) {
		nl = strchr(line, '\n');
		nl = nl != NULL ? nl + 1 : line + strlen(line);
		if (sscanf(line, "%63s %63s %127s %255s", f, v, h, b) != 4)
			continue;
		if (strcmp(f, flavor) != 0)
			continue;
		if (strlen(h) != SHA256_HEX - 1 ||
		    strspn(h, "0123456789abcdef") != SHA256_HEX - 1 ||
		    strchr(b, '/') != NULL)
			return (-1);
		if (snprintf(blob, len, "%s", b) >= (int)len ||
		    snprintf(hash, hlen, "%s", h) >= (int)hlen)
			return (-1);
		return (0);
	}
	return (1);
}

int
kernel_blob_resolve(const char *root, const char *dopt, const char *flavor,
    off_t max, char *blob, size_t blen, char *hash, size_t hlen,
    off_t *size, char *errbuf, size_t errlen)
{
	char	dir[PATH_MAX];

	if (dopt != NULL) {
		if (snprintf(dir, sizeof(dir), "%s", dopt) >=
		    (int)sizeof(dir)) {
			snprintf(errbuf, errlen, "blobdir path too long");
			return (-1);
		}
	} else {
		if (snprintf(dir, sizeof(dir), "%s/build/kernel", root) >=
		    (int)sizeof(dir)) {
			snprintf(errbuf, errlen, "repo path too long");
			return (-1);
		}
	}
	return (kernel_blob_open(root, dir, "index", flavor, max, blob, blen,
	    hash, hlen, size, errbuf, errlen));
}

int
kernel_blob_open(const char *root, const char *dir, const char *iname,
    const char *flavor, off_t max, char *blob, size_t blen, char *hash,
    size_t hlen, off_t *size, char *errbuf, size_t errlen)
{
	static char	index[INDEX_MAX];
	struct stat	st;
	char		name[256];
	ssize_t		n;
	int		dfd, fd;

	dfd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0) {
		snprintf(errbuf, errlen, "%s: %s", dir, strerror(errno));
		return (-1);
	}
	fd = -1;
	n = read_index(dfd, dir, iname, index, sizeof(index), errbuf, errlen);
	if (n < 0 || verify_blob(root, flavor, dfd, dir, iname, index,
	    (size_t)n, errbuf, errlen) != 0)
		goto out;
	switch (index_blob(index, flavor, name, sizeof(name), hash, hlen)) {
	case 0:
		break;
	case -1:
		snprintf(errbuf, errlen, "%s: its entry in the verified index "
		    "is malformed", flavor);
		goto out;
	default:
		snprintf(errbuf, errlen, "%s: not in the verified index", flavor);
		goto out;
	}
	if (snprintf(blob, blen, "%s/%s", dir, name) >= (int)blen) {
		snprintf(errbuf, errlen, "%s: blob path too long", flavor);
		goto out;
	}
	fd = blob_openat(dfd, name, blob, O_RDONLY, max, &st, errbuf, errlen);
	if (fd >= 0)
		*size = st.st_size;
out:
	(void)close(dfd);
	return (fd);
}

/*
 * The archives a guest's kernel unpacks over the blob's own initramfs
 * (session.h): the guest's native-context Mesa (nctx-mesa,
 * doc/design-vm-guest-gpu.md) and NVIDIA's GSP firmware for a VM with a
 * whole GPU (gpu-fw, doc/design-vfio-copyout.md).  An entry named init
 * there would be PID 1, and the unpacker writes through any link a name
 * runs into.  Each is read as the kernel reads newc: a header of 110
 * bytes, the name with its NUL, then the data, each padded to 4; after
 * the trailer, the kernel takes another archive, so every byte past the
 * first trailer must be a zero.
 */
#define NEWC_HDR	110
#define NEWC_TRAILER	"TRAILER!!!"

/* A link of the archive: its name, in the archive's bytes, and target. */
struct newc_link {
	const char	*name;
	char		*target;
};

struct newc {
	const char		*kind;
	struct newc_link	*link;
	size_t			 nlink;
	char			*why;
	size_t			 wlen;
};

off_t
kernel_archive_max(const char *kind)
{
	if (strcmp(kind, "nctx-mesa") == 0)
		return ((off_t)NCTX_MESA_MAX);
	if (strcmp(kind, "gpu-fw") == 0)
		return ((off_t)GPU_FW_MAX);
	return (0);
}

/* Field i of the header at h, eight hex digits; 0, or -1 when not hex. */
static int
newc_field(const uint8_t *h, int i, uint32_t *v)
{
	const uint8_t	*p = h + 6 + 8 * i;
	int		 j, d;

	*v = 0;
	for (j = 0; j < 8; j++) {
		if (p[j] >= '0' && p[j] <= '9')
			d = p[j] - '0';
		else if (p[j] >= 'a' && p[j] <= 'f')
			d = p[j] - 'a' + 10;
		else if (p[j] >= 'A' && p[j] <= 'F')
			d = p[j] - 'A' + 10;
		else
			return (-1);
		*v = *v << 4 | (uint32_t)d;
	}
	return (0);
}

static size_t
pad4(size_t x)
{
	return ((x + 3) & ~(size_t)3);
}

static int
newc_islink(const struct newc *a, const char *path)
{
	size_t	i;

	for (i = 0; i < a->nlink; i++)
		if (strcmp(a->link[i].name, path) == 0)
			return (1);
	return (0);
}

/*
 * Where the link name, to target, leads from its own directory, in out:
 * 0, or -1 when it leaves the archive.  *thru, when not NULL, is 1 when a
 * directory of its path, before its last component, is a link of a.
 */
static int
newc_leads(const struct newc *a, const char *name, const char *target,
    char *out, size_t len, int *thru)
{
	const char	*c, *e;
	char		*s;
	size_t		 k;

	if (thru != NULL)
		*thru = 0;
	s = strrchr(name, '/');
	k = s != NULL ? (size_t)(s - name) : 0;
	if (k >= len)
		return (-1);
	memcpy(out, name, k);
	out[k] = '\0';
	for (c = target; *c != '\0'; c = *e != '\0' ? e + 1 : e) {
		e = strchrnul(c, '/');
		if (e == c || (e - c == 1 && c[0] == '.'))
			continue;
		if (e - c == 2 && c[0] == '.' && c[1] == '.') {
			if (k == 0)
				return (-1);
			s = strrchr(out, '/');
			k = s != NULL ? (size_t)(s - out) : 0;
			out[k] = '\0';
		} else {
			if (k + 1 + (size_t)(e - c) >= len)
				return (-1);
			if (k > 0)
				out[k++] = '/';
			memcpy(out + k, c, (size_t)(e - c));
			k += (size_t)(e - c);
			out[k] = '\0';
		}
		if (thru != NULL && *e != '\0' && newc_islink(a, out))
			*thru = 1;
	}
	return (0);
}

static int
newc_bad(struct newc *a, const char *what, const char *name)
{
	snprintf(a->why, a->wlen, "%s: %s", what, name);
	return (-1);
}

static int
under(const char *name, const char *dir)
{
	return (strncmp(name, dir, strlen(dir)) == 0);
}

/* Whether a directory of name, before its last component, is a link. */
static int
newc_through(const struct newc *a, const char *name)
{
	char		 path[PATH_MAX];
	const char	*e;

	for (e = strchr(name, '/'); e != NULL; e = strchr(e + 1, '/')) {
		if ((size_t)(e - name) >= sizeof(path))
			break;
		memcpy(path, name, (size_t)(e - name));
		path[e - name] = '\0';
		if (newc_islink(a, path))
			return (1);
	}
	return (0);
}

/* Each component of name a plain one, the last not init.  0, or -1. */
static int
newc_plain(struct newc *a, const char *name)
{
	const char	*c, *e;

	for (c = name; ; c = e + 1) {
		e = strchrnul(c, '/');
		if (e == c || (e - c == 1 && c[0] == '.') ||
		    (e - c == 2 && c[0] == '.' && c[1] == '.'))
			return (newc_bad(a, "not a plain name", name));
		if (*e == '\0')
			break;
	}
	if (strcmp(c, "init") == 0)
		return (newc_bad(a, "an entry named init", name));
	return (0);
}

/* One entry of the archive, of type t ('-', 'd', 'l' or another). */
static int
newc_entry(struct newc *a, const char *name, int t, uint32_t mode,
    uint32_t nlink, const char *target, int first)
{
	char	path[PATH_MAX], tc[2] = { (char)t, '\0' };

	if (t == 'l' && strcmp(a->kind, "gpu-fw") == 0) {
		if (target[0] == '/')
			return (newc_bad(a, "an absolute link", name));
		if (newc_leads(a, name, target, path, sizeof(path), NULL) != 0 ||
		    !under(path, "lib/firmware/nvidia/"))
			return (newc_bad(a, "a link out of lib/firmware/nvidia/",
			    name));
	} else if (t != '-' && t != 'd') {
		snprintf(a->why, a->wlen, "not a file or a directory: %s %s",
		    tc, name);
		return (-1);
	}
	if (strcmp(a->kind, "nctx-mesa") == 0) {
		if (first && (strcmp(name, "nctx-mesa") != 0 || t != 'd'))
			return (newc_bad(a, "its first entry is not the "
			    "directory nctx-mesa", name));
		if (!first && !under(name, "nctx-mesa/"))
			return (newc_bad(a, "not under nctx-mesa/", name));
	} else if (strcmp(name, "gpu-compositor") == 0 ||
	    strcmp(name, "lib") == 0 || strcmp(name, "lib/firmware") == 0) {
		if (t != 'd')
			return (newc_bad(a, "not a directory", name));
	} else if (strcmp(name, "gpu-compositor/scrotwmd") == 0 ||
	    strcmp(name, "gpu-compositor/gpu-probe") == 0) {
		if (t != '-')
			return (newc_bad(a, "the compositor or the probe not a "
			    "file", name));
	} else if (!under(name, "lib/firmware/"))
		return (newc_bad(a, "not under lib/firmware/", name));
	else if (t == 'l' && !under(name, "lib/firmware/nvidia/"))
		return (newc_bad(a, "a link out of lib/firmware/nvidia/", name));
	if (newc_through(a, name))
		return (newc_bad(a, "a name through a link", name));
	if (t == '-' && nlink != 1)
		return (newc_bad(a, "a hard link", name));
	if (mode & (S_ISUID | S_ISGID))
		return (newc_bad(a, "setuid or setgid", name));
	return (newc_plain(a, name));
}

/* The type of a newc mode, as ls(1) letters it. */
static int
newc_type(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG:
		return ('-');
	case S_IFDIR:
		return ('d');
	case S_IFLNK:
		return ('l');
	case S_IFCHR:
		return ('c');
	case S_IFBLK:
		return ('b');
	case S_IFIFO:
		return ('p');
	case S_IFSOCK:
		return ('s');
	default:
		return ('?');
	}
}

/* The link name, its target the size bytes at p, kept in a.  0, or -1. */
static int
newc_link_add(struct newc *a, const char *name, const uint8_t *p,
    size_t size)
{
	struct newc_link	*nl;

	if (size == 0 || memchr(p, '\0', size) != NULL)
		return (newc_bad(a, "a link with no target", name));
	nl = reallocarray(a->link, a->nlink + 1, sizeof(*a->link));
	if (nl == NULL) {
		snprintf(a->why, a->wlen, "out of memory");
		return (-1);
	}
	a->link = nl;
	if ((nl[a->nlink].target = strndup((const char *)p, size)) == NULL) {
		snprintf(a->why, a->wlen, "out of memory");
		return (-1);
	}
	nl[a->nlink++].name = name;
	return (0);
}

/*
 * The header at off of p, n bytes: its name, with *mode, *nlink, *size
 * and *d, where its data starts; or NULL with why filled.
 */
static const char *
newc_header(struct newc *a, const uint8_t *p, size_t n, size_t off,
    uint32_t *mode, uint32_t *nlink, uint32_t *size, size_t *d)
{
	const char	*name;
	uint32_t	 nsize;

	if (off > n || n - off < NEWC_HDR ||
	    memcmp(p + off, "070701", 6) != 0 ||
	    newc_field(p + off, 1, mode) != 0 ||
	    newc_field(p + off, 4, nlink) != 0 ||
	    newc_field(p + off, 6, size) != 0 ||
	    newc_field(p + off, 11, &nsize) != 0 || nsize == 0 ||
	    n - off - NEWC_HDR < nsize ||
	    (*d = pad4(off + NEWC_HDR + nsize)) > n || n - *d < *size)
		goto bad;
	name = (const char *)p + off + NEWC_HDR;
	if (strnlen(name, nsize) != nsize - 1)
		goto bad;
	return (name);
bad:
	snprintf(a->why, a->wlen, "not a cpio archive");
	return (NULL);
}

/*
 * Each entry to the trailer, then each link's target, then the bytes
 * from the trailer's data on: zeros alone.
 */
static int
newc_walk(struct newc *a, const uint8_t *p, size_t n)
{
	const char	*name;
	char		 path[PATH_MAX];
	uint32_t	 mode, nlink, size;
	size_t		 off, d, i, entries = 0;
	int		 t, thru;

	if (n < 6 || memcmp(p, "070701", 6) != 0) {
		snprintf(a->why, a->wlen, "not a newc cpio archive");
		return (-1);
	}
	for (off = 0; ; off = pad4(d + size)) {
		if ((name = newc_header(a, p, n, off, &mode, &nlink, &size,
		    &d)) == NULL)
			return (-1);
		if (strcmp(name, NEWC_TRAILER) == 0)
			break;
		t = newc_type(mode);
		if ((t == 'l' && newc_link_add(a, name, p + d, size) != 0) ||
		    newc_entry(a, name, t, mode, nlink,
		    t == 'l' ? a->link[a->nlink - 1].target : "",
		    entries == 0) != 0)
			return (-1);
		entries++;
	}
	for (i = 0; i < a->nlink; i++)
		if (newc_leads(a, a->link[i].name, a->link[i].target, path,
		    sizeof(path), &thru) == 0 && thru)
			return (newc_bad(a, "a link through a link",
			    a->link[i].name));
	if (entries == 0) {
		snprintf(a->why, a->wlen, "no entry");
		return (-1);
	}
	for (off = d; off < n; off++)
		if (p[off] != 0) {
			snprintf(a->why, a->wlen,
			    "bytes past its trailer that are not zeros");
			return (-1);
		}
	return (0);
}

int
kernel_archive_why(const uint8_t *p, size_t n, const char *kind, char *why,
    size_t wlen)
{
	struct newc	a;
	size_t		i;
	int		rv;

	if (kernel_archive_max(kind) == 0) {
		snprintf(why, wlen, "no archive kind %s", kind);
		return (-1);
	}
	memset(&a, 0, sizeof(a));
	a.kind = kind;
	a.why = why;
	a.wlen = wlen;
	rv = newc_walk(&a, p, n);
	for (i = 0; i < a.nlink; i++)
		free(a.link[i].target);
	free(a.link);
	return (rv);
}
