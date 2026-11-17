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
 * A world's kernel store laid: the release's VM kernels, each blob
 * zstd-compressed as <sha256>.zst beside the signed index that names it by
 * its digest, unpacked into the store's KERNELS_DIR as <sha256>, the index
 * and its signature last.  The directory is built whole beside the one there
 * and swapped for it in one step (fill_dir_replace): a run cut off leaves the
 * old store whole.  Nothing is written before the index's signature checks
 * under the kernel key swmtool is built with.
 */

#include "installer/appliance.h"
#include "lib/libcompat/strl.h"
#include "lib/libdigest/sha256.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/kernel_blob.h"
#include "lib/libsession/session.h"	/* write_exact */
#include "lib/libsignify/verify.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <zstd.h>

/* An index is a few lines: past this it is not one (the launcher's cap). */
#define KERNELS_INDEX_MAX	65536
/* A signify signature file: a comment line and a base64 line. */
#define KERNELS_SIG_MAX		4096
/* Lines of an index: a line per flavor, and room. */
#define KERNELS_ENTRIES_MAX	64
/* A zstd frame's header at most (ZSTD_FRAMEHEADERSIZE_MAX, not public). */
#define KERNELS_ZHEAD_MAX	18
/* The GSP archives' flavors, one a chip family after it. */
#define KERNELS_GPUFW		"gpu-fw-"

struct kernels_ent {
	char		flavor[64];	/* the first line's naming it */
	char		sha[SHA256_HEX];
	uint64_t	size;		/* unpacked; 0 when kept */
	int		keep;		/* in the old store, its digest good */
	int		skip;		/* another card's GSP archive: not laid */
};

struct kernels_lay {
	const char		*src;
	const char		*old;
	const char		*fw;	/* the box's GSP family, or NULL */
	int			 host;	/* the store's image, its room; -1 none */
	const uint8_t		*pub;
	size_t			 publen;
	uint8_t			*index, *sig;
	size_t			 ilen, slen;
	struct kernels_ent	 ent[KERNELS_ENTRIES_MAX];
	size_t			 nent;
};

/* Whether fd's bytes, from the disk and not the cache, hash to sha. */
static int
blob_good(int fd, const char *sha)
{
	struct sha256_ctx	 c;
	uint8_t			 buf[65536], dg[SHA256_LEN];
	char			 hex[SHA256_HEX];
	ssize_t			 r;
	off_t			 off = 0;

	(void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	sha256_init(&c);
	while ((r = pread(fd, buf, sizeof(buf), off)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return (0);
		}
		sha256_update(&c, buf, (size_t)r);
		off += r;
	}
	sha256_final(&c, dg);
	sha256_tohex(dg, hex);
	return (strcmp(hex, sha) == 0);
}

/*
 * The verified index's lines: "<flavor> <version> <sha256> <sha256>",
 * each blob named by its digest, 64 lowercase hex.  0, or -1 said.
 */
static int
index_parse(struct kernels_lay *l)
{
	char	f[64], v[64], h[128], b[128];
	char	*line, *nl;
	size_t	i;

	if (strlen((char *)l->index) != l->ilen) {
		warnx("kernels: index: holds a NUL");
		return (-1);
	}
	for (line = (char *)l->index; *line != '\0'; line = nl) {
		if ((nl = strchr(line, '\n')) == NULL) {
			warnx("kernels: index: last line has no newline");
			return (-1);
		}
		*nl = '\0';
		if (sscanf(line, "%63s %63s %127s %127s", f, v, h, b) != 4 ||
		    strlen(h) != SHA256_HEX - 1 ||
		    strspn(h, "0123456789abcdef") != SHA256_HEX - 1 ||
		    strcmp(h, b) != 0) {
			*nl = '\n';
			warnx("kernels: index line: not flavor, version, "
			    "blob digest");
			return (-1);
		}
		*nl++ = '\n';
		/* Two flavors of one blob: one file. */
		for (i = 0; i < l->nent; i++)
			if (strcmp(l->ent[i].sha, h) == 0)
				break;
		if (i < l->nent)
			continue;
		if (l->nent == KERNELS_ENTRIES_MAX) {
			warnx("kernels: more than %d blobs",
			    KERNELS_ENTRIES_MAX);
			return (-1);
		}
		(void)strlcpy(l->ent[l->nent].flavor, f,
		    sizeof(l->ent[l->nent].flavor));
		/*
		 * NVIDIA's GSP archives, one a chip family (gpu-fw-<fw>): the
		 * box's card's alone is laid, none without such a card
		 * (doc/design-gpu-compute.md, decision 7); the index, signed
		 * whole, still names the rest.
		 */
		l->ent[l->nent].skip = strncmp(f, KERNELS_GPUFW,
		    sizeof(KERNELS_GPUFW) - 1) == 0 && (l->fw == NULL ||
		    strcmp(f + sizeof(KERNELS_GPUFW) - 1, l->fw) != 0);
		memcpy(l->ent[l->nent++].sha, h, SHA256_HEX);
	}
	if (l->nent == 0) {
		warnx("kernels: index: no blob");
		return (-1);
	}
	return (0);
}

/* Whether the file system under fd has need bytes free; said if not. */
static int
room(int fd, const char *what, uint64_t need)
{
	struct statvfs	sv;

	if (fstatvfs(fd, &sv) != 0) {
		warn("kernels: %s: statvfs", what);
		return (-1);
	}
	if ((uint64_t)sv.f_bavail * sv.f_frsize < need) {
		warnx("kernels: %s: %llu KiB free, %llu KiB needed",
		    what, (unsigned long long)sv.f_bavail * sv.f_frsize >> 10,
		    (unsigned long long)need >> 10);
		return (-1);
	}
	return (0);
}

/*
 * Each blob kept from the old store (its bytes hash to its name) or
 * unpacked from the release: the size its zstd frame says it unpacks to,
 * within KERNELS_BLOB_MAX.  The sum of those against the room in next
 * and, when l->host is open, in the file system under the store's image.
 * 0, or -1 said.
 */
static int
plan_blobs(struct kernels_lay *l, int srcfd, int oldfd, int newfd)
{
	struct stat		 st;
	unsigned long long	 n;
	uint64_t		 need;
	uint8_t			 head[KERNELS_ZHEAD_MAX];
	char			 zst[SHA256_HEX + 4], why[256];
	ssize_t			 r;
	size_t			 i;
	int			 fd;

	need = l->ilen + l->slen;
	for (i = 0; i < l->nent; i++) {
		struct kernels_ent	*e = &l->ent[i];

		if (e->skip)
			continue;
		/* A blob the old store lacks is no error: it is laid. */
		if (oldfd >= 0 && (fd = blob_openat(oldfd, e->sha, e->sha,
		    O_RDONLY, KERNELS_BLOB_MAX, &st, why, sizeof(why))) >= 0) {
			e->keep = blob_good(fd, e->sha);
			(void)close(fd);
			if (e->keep)
				continue;
		}
		(void)snprintf(zst, sizeof(zst), "%s.zst", e->sha);
		if ((fd = blob_openat(srcfd, zst, zst, O_RDONLY,
		    KERNELS_BLOB_MAX, &st, why, sizeof(why))) < 0) {
			warnx("kernels: %s", why);
			return (-1);
		}
		r = pread(fd, head, sizeof(head), 0);
		(void)close(fd);
		n = r > 0 ? ZSTD_getFrameContentSize(head, (size_t)r) :
		    ZSTD_CONTENTSIZE_ERROR;
		if (n == ZSTD_CONTENTSIZE_ERROR ||
		    n == ZSTD_CONTENTSIZE_UNKNOWN || n == 0 ||
		    n > KERNELS_BLOB_MAX) {
			warnx("kernels: %s: not zstd frame, sized, 1 to %llu "
			    "bytes", zst,
			    (unsigned long long)KERNELS_BLOB_MAX);
			return (-1);
		}
		e->size = n;
		need += n;
	}
	/* The store's image is sparse: swmdata gives it its blocks. */
	if (room(newfd, "store", need) != 0 ||
	    (l->host >= 0 && room(l->host, "swmdata", need) != 0))
		return (-1);
	return (0);
}

/*
 * The one zstd frame on zfd unpacked to fd, never past max bytes, the
 * count in *gotp, hashed as written into hex.  what names the frame.
 * 0, or -1 said.
 */
static int
unzstd(int zfd, int fd, uint64_t max, uint64_t *gotp, char hex[SHA256_HEX],
    const char *what)
{
	struct sha256_ctx	 c;
	ZSTD_DStream		*ds;
	ZSTD_inBuffer		 in;
	ZSTD_outBuffer		 out;
	uint8_t			*ibuf, *obuf, dg[SHA256_LEN];
	uint64_t		 got = 0;
	size_t			 isz, osz, z = 1;
	ssize_t			 r;
	int			 rc = -1;

	isz = ZSTD_DStreamInSize();
	osz = ZSTD_DStreamOutSize();
	ibuf = malloc(isz);
	obuf = malloc(osz);
	if ((ds = ZSTD_createDStream()) == NULL || ibuf == NULL ||
	    obuf == NULL) {
		warnx("kernels: no memory to unpack %s", what);
		goto out;
	}
	sha256_init(&c);
	while ((r = read(zfd, ibuf, isz)) != 0) {
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			warn("kernels: %s", what);
			goto out;
		}
		in.src = ibuf;
		in.size = (size_t)r;
		in.pos = 0;
		/* Until the input is used and none is held back. */
		do {
			if (z == 0) {
				warnx("kernels: %s: bytes past frame", what);
				goto out;
			}
			out.dst = obuf;
			out.size = osz;
			out.pos = 0;
			z = ZSTD_decompressStream(ds, &out, &in);
			if (ZSTD_isError(z)) {
				warnx("kernels: %s: %s", what,
				    ZSTD_getErrorName(z));
				goto out;
			}
			if (out.pos > max - got) {
				warnx("kernels: %s: unpacks past %llu bytes",
				    what, (unsigned long long)max);
				goto out;
			}
			if (write_exact(fd, obuf, out.pos, NULL) != 0) {
				warn("kernels: %s", what);
				goto out;
			}
			sha256_update(&c, obuf, out.pos);
			got += out.pos;
		} while (in.pos < in.size || (z != 0 && out.pos == out.size));
	}
	if (z != 0) {
		warnx("kernels: %s: cut short", what);
		goto out;
	}
	sha256_final(&c, dg);
	sha256_tohex(dg, hex);
	*gotp = got;
	rc = 0;
out:
	ZSTD_freeDStream(ds);
	free(ibuf);
	free(obuf);
	return (rc);
}

/*
 * e unpacked from srcfd's <sha>.zst into newfd's <sha>.partial (unzstd),
 * held to its name, synced, renamed.  0, or -1 said, no .partial left.
 */
static int
unpack(const struct kernels_ent *e, int srcfd, int newfd)
{
	struct stat	st;
	char		zst[SHA256_HEX + 4], part[SHA256_HEX + 8], hex[SHA256_HEX];
	char		why[256];
	uint64_t	got;
	int		zfd, fd, rc = -1;

	(void)snprintf(zst, sizeof(zst), "%s.zst", e->sha);
	(void)snprintf(part, sizeof(part), "%s.partial", e->sha);
	if ((zfd = blob_openat(srcfd, zst, zst, O_RDONLY, KERNELS_BLOB_MAX,
	    &st, why, sizeof(why))) < 0) {
		warnx("kernels: %s", why);
		return (-1);
	}
	if ((fd = openat(newfd, part, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0644)) < 0) {
		warn("kernels: %s", part);
		(void)close(zfd);
		return (-1);
	}
	if (unzstd(zfd, fd, e->size, &got, hex, zst) != 0)
		goto out;
	if (got != e->size) {
		warnx("kernels: %s: cut short", zst);
		goto out;
	}
	if (strcmp(hex, e->sha) != 0) {
		warnx("kernels: %s: digest not index's", zst);
		goto out;
	}
	if (fsync(fd) != 0) {
		warn("kernels: %s", part);
		goto out;
	}
	rc = 0;
out:
	if (close(fd) != 0 && rc == 0) {
		warn("kernels: %s", part);
		rc = -1;
	}
	(void)close(zfd);
	if (rc == 0 && renameat(newfd, part, newfd, e->sha) != 0) {
		warn("kernels: %s", e->sha);
		rc = -1;
	}
	if (rc != 0)
		(void)unlinkat(newfd, part, 0);
	return (rc);
}

/*
 * Each blob into newfd: linked from the old store when kept, else
 * unpacked.  0, or -1 said.
 */
static int
lay_blobs(const struct kernels_lay *l, int srcfd, int oldfd, int newfd)
{
	size_t	i;

	for (i = 0; i < l->nent; i++) {
		if (l->ent[i].skip)
			continue;
		if (!l->ent[i].keep) {
			if (unpack(&l->ent[i], srcfd, newfd) != 0)
				return (-1);
		} else if (linkat(oldfd, l->ent[i].sha, newfd, l->ent[i].sha,
		    0) != 0) {
			warn("kernels: %s", l->ent[i].sha);
			return (-1);
		}
	}
	return (0);
}

/*
 * What newfd holds, read back past the cache after the syncfs: each blob
 * its digest, and the signature laid holding for the index laid.  next
 * is newfd's path.  0, or -1 said.
 */
static int
read_back(const struct kernels_lay *l, const char *next, int newfd)
{
	struct stat	st;
	char		why[256];
	size_t		i;
	int		fd, good;

	for (i = 0; i < l->nent; i++) {
		if (l->ent[i].skip)
			continue;
		if ((fd = blob_openat(newfd, l->ent[i].sha, l->ent[i].sha,
		    O_RDONLY, KERNELS_BLOB_MAX, &st, why, sizeof(why))) < 0)
			good = 0;
		else {
			good = blob_good(fd, l->ent[i].sha);
			(void)close(fd);
		}
		if (!good) {
			warnx("kernels: %s: read back, digest differs",
			    l->ent[i].sha);
			return (-1);
		}
	}
	if ((fd = blob_openat(newfd, "index.sig", "index.sig", O_RDONLY,
	    KERNELS_SIG_MAX, &st, why, sizeof(why))) < 0) {
		warnx("kernels: %s/%s", next, why);
		return (-1);
	}
	good = signify_verify_key(l->pub, l->publen, fd, "index.sig",
	    l->index, l->ilen, why, sizeof(why)) == 0;
	(void)close(fd);
	if (!good) {
		warnx("kernels: index laid: %s", why);
		return (-1);
	}
	return (0);
}

/*
 * fill_dir_replace's make: next, the new store, built whole -- each blob
 * kept or unpacked, the index and its signature last, the filesystem
 * synced, all of it read back.  0, or -1 said.
 */
static int
lay_make(const char *next, void *arg)
{
	struct kernels_lay	*l = arg;
	int			 srcfd, oldfd = -1, newfd = -1, rc = -1;

	if ((srcfd = open(l->src, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("kernels: %s", l->src);
		return (-1);
	}
	if ((newfd = open(next, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("kernels: %s", next);
		goto out;
	}
	if ((oldfd = open(l->old, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0 && errno != ENOENT) {
		warn("kernels: %s", l->old);
		goto out;
	}
	if (plan_blobs(l, srcfd, oldfd, newfd) != 0 ||
	    lay_blobs(l, srcfd, oldfd, newfd) != 0)
		goto out;
	/* The index and its signature last; the syncfs syncs them. */
	if (fill_file_at(newfd, "index.sig", l->sig, l->slen, 0644) != 0 ||
	    fill_file_at(newfd, "index", l->index, l->ilen, 0644) != 0)
		goto out;
	if (syncfs(newfd) != 0) {
		warn("kernels: syncfs");
		goto out;
	}
	rc = read_back(l, next, newfd);
out:
	if (oldfd >= 0)
		(void)close(oldfd);
	if (newfd >= 0)
		(void)close(newfd);
	(void)close(srcfd);
	return (rc);
}

/*
 * The index in dirfd read, into l, and its signature there verified
 * with the key: 1, or 0 with the reason said, the index as what names
 * it.  Nothing of the index is believed before this.
 */
static int
index_read(int dirfd, struct kernels_lay *l, const uint8_t *pub,
    size_t publen, const char *what)
{
	struct stat	st;
	char		why[256];
	int		sigfd, good;

	l->index = provision_read(dirfd, "index", "kernels: index", 1,
	    KERNELS_INDEX_MAX, &l->ilen);
	sigfd = blob_openat(dirfd, "index.sig", "index.sig", O_RDONLY,
	    KERNELS_SIG_MAX, &st, why, sizeof(why));
	if (l->index == NULL || sigfd < 0) {
		if (sigfd >= 0)
			(void)close(sigfd);
		return (0);
	}
	good = signify_verify_key(pub, publen, sigfd, "index.sig", l->index,
	    l->ilen, why, sizeof(why)) == 0;
	(void)close(sigfd);
	if (!good)
		warnx("kernels: %s: %s", what, why);
	return (good);
}

int
kernels_lay(const char *src, const char *mnt, int host, const uint8_t *pub,
    size_t publen, const char *fw)
{
	struct kernels_lay	 l;
	char			 path[PATH_MAX], next[PATH_MAX];
	int			 srcfd, good, rc = -1;

	memset(&l, 0, sizeof(l));
	if (pub == NULL)
		return (-1);
	if (snprintf(path, sizeof(path), "%s/" KERNELS_DIR, mnt) >=
	    (int)sizeof(path) || snprintf(next, sizeof(next), "%s/"
	    KERNELS_DIR ".new", mnt) >= (int)sizeof(next)) {
		warnx("kernels: %s or %s: too long", src, mnt);
		return (-1);
	}
	l.src = src;
	l.old = path;
	l.host = host;
	l.fw = fw;
	l.pub = pub;
	l.publen = publen;
	/* The index and its signature read once; these bytes are laid. */
	if ((srcfd = open(src, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("kernels: %s", src);
		return (-1);
	}
	good = index_read(srcfd, &l, pub, publen, "index");
	l.sig = provision_read(srcfd, "index.sig", "kernels: index.sig",
	    1, KERNELS_SIG_MAX, &l.slen);
	(void)close(srcfd);
	if (!good || l.sig == NULL)
		goto out;
	if (index_parse(&l) != 0)
		goto out;
	rc = fill_dir_replace(path, next, lay_make, &l);
out:
	free(l.index);
	free(l.sig);
	return (rc);
}

int
kernels_flavor_sha(const char *src, const char *flavor, uint8_t out[32])
{
	struct kernels_lay	 l;
	const uint8_t		*pub;
	char			 f[64], v[64], h[128], b[128], *line, *nl;
	size_t			 publen, i;
	unsigned int		 x;
	int			 srcfd, rc = -1;

	memset(&l, 0, sizeof(l));
	if ((pub = appliance_kernel_key(&publen)) == NULL)
		return (-1);
	if ((srcfd = open(src, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("kernels: %s", src);
		return (-1);
	}
	if (!index_read(srcfd, &l, pub, publen, "index") ||
	    strlen((char *)l.index) != l.ilen) {
		(void)close(srcfd);
		goto out;
	}
	(void)close(srcfd);
	for (line = (char *)l.index; *line != '\0'; line = nl + 1) {
		if ((nl = strchr(line, '\n')) == NULL)
			break;
		*nl = '\0';
		if (sscanf(line, "%63s %63s %127s %127s", f, v, h, b) == 4 &&
		    strcmp(f, flavor) == 0 && strlen(h) == SHA256_HEX - 1 &&
		    strspn(h, "0123456789abcdef") == SHA256_HEX - 1) {
			for (i = 0; i < 32; i++) {
				(void)sscanf(h + 2 * i, "%2x", &x);
				out[i] = (uint8_t)x;
			}
			rc = 0;
			break;
		}
	}
	if (rc != 0)
		warnx("kernels: %s: not in index", flavor);
out:
	free(l.index);
	return (rc);
}

int
fill_kernels(const char *src, const char *mnt, int host)
{
	const uint8_t	*pub;
	size_t		 publen;

	if (src[0] != '/' || mnt[0] != '/') {
		warnx("fill kernels: kernels, mount: absolute paths only");
		return (2);
	}
	if ((pub = appliance_kernel_key(&publen)) == NULL)
		return (1);
	/* The box's card's GSP family, from its PCI bus: this box's. */
	return (kernels_lay(src, mnt, host, pub, publen,
	    kernels_fw_family("/sys")) != 0);
}

const char *
kernels_fw_family(const char *sys)
{
	static char	fam[16];
	struct dev_box	b;
	const char	*fw = NULL;
	size_t		g;

	fam[0] = '\0';
	if (dev_box_read(sys, NULL, &b) == 0 && b.box == GPU_BOX_READ) {
		dev_box_rows(&b);
		for (g = 0; g < b.ng && fw == NULL; g++)
			if ((int)b.g[g].fi != b.disp)
				fw = gpu_fw_family(&b, g);
		if (fw != NULL)
			(void)strlcpy(fam, fw, sizeof(fam));
	}
	dev_box_free(&b);
	return (fam[0] != '\0' ? fam : NULL);
}

/*
 * url/name fetched by curl (argv, no shell) to dir/name, at most max;
 * a redirect followed (a GitHub release download is one): what comes is
 * checked against the signed index all the same.
 */
static int
fetch_one(const char *url, const char *name, const char *dir, uint64_t max)
{
	char	u[PATH_MAX], p[PATH_MAX], m[32];

	if (snprintf(u, sizeof(u), "%s/%s", url, name) >= (int)sizeof(u) ||
	    snprintf(p, sizeof(p), "%s/%s", dir, name) >= (int)sizeof(p)) {
		warnx("kernels: %s/%s: too long", url, name);
		return (-1);
	}
	(void)snprintf(m, sizeof(m), "%llu", (unsigned long long)max);
	{
		const char *const	av[] = { "curl", "-fsSL",
		    "--max-filesize", m, "-o", p, u, NULL };

		return (run_tool("fetch the VM kernels", av, NULL));
	}
}

int
kernels_fetch(const char *url, const char *dir)
{
	struct kernels_lay	 l;
	const uint8_t		*pub;
	char			 zst[SHA256_HEX + sizeof(".zst")], what[PATH_MAX];
	size_t			 publen, i;
	int			 dirfd, good, rc = -1;

	memset(&l, 0, sizeof(l));
	if ((pub = appliance_kernel_key(&publen)) == NULL ||
	    fetch_one(url, "index", dir, KERNELS_INDEX_MAX) != 0 ||
	    fetch_one(url, "index.sig", dir, KERNELS_SIG_MAX) != 0)
		return (-1);
	if ((dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warn("kernels: %s", dir);
		return (-1);
	}
	/* The index checked before a blob is asked for by its name. */
	(void)snprintf(what, sizeof(what), "%s/index", url);
	good = index_read(dirfd, &l, pub, publen, what);
	(void)close(dirfd);
	if (!good || index_parse(&l) != 0)
		goto out;
	for (i = 0; i < l.nent; i++) {
		(void)snprintf(zst, sizeof(zst), "%s.zst", l.ent[i].sha);
		if (fetch_one(url, zst, dir, KERNELS_BLOB_MAX) != 0)
			goto out;
	}
	rc = 0;
out:
	free(l.index);
	return (rc);
}

/*
 * The archive on fd, path, of kind (kernel_archive_max): the file and
 * what it unpacks to each held to the kind's bound, then the unpacked
 * archive listed (kernel_archive_why).  0, or -1 said.
 */
static int
archive_check(int fd, const char *path, const char *kind)
{
	struct stat	 st;
	char		 why[512], hex[SHA256_HEX];
	uint64_t	 got;
	uint8_t		*p;
	off_t		 max;
	int		 mfd, rc;

	if ((max = kernel_archive_max(kind)) == 0) {
		warnx("kernel-verify: no archive kind %s", kind);
		return (-1);
	}
	if (fstat(fd, &st) != 0) {
		warn("kernel-verify: %s", path);
		return (-1);
	}
	if (st.st_size > max) {
		warnx("kernel-verify: %s refused: %lld bytes, past %lld", path,
		    (long long)st.st_size, (long long)max);
		return (-1);
	}
	if ((mfd = memfd_create("kernel-verify", MFD_CLOEXEC)) < 0) {
		warn("kernel-verify: memfd_create");
		return (-1);
	}
	if (unzstd(fd, mfd, (uint64_t)max, &got, hex, path) != 0) {
		warnx("kernel-verify: %s refused", path);
		(void)close(mfd);
		return (-1);
	}
	if (got == 0) {
		warnx("kernel-verify: %s refused: not a newc cpio archive", path);
		(void)close(mfd);
		return (-1);
	}
	p = mmap(NULL, got, PROT_READ, MAP_PRIVATE, mfd, 0);
	(void)close(mfd);
	if (p == MAP_FAILED) {
		warn("kernel-verify: %s", path);
		return (-1);
	}
	rc = kernel_archive_why(p, got, kind, why, sizeof(why));
	(void)munmap(p, got);
	if (rc != 0)
		warnx("kernel-verify: %s refused: %s", path, why);
	return (rc);
}

static int
kernel_verify_usage(void)
{
	fprintf(stderr, "usage: swmtool kernel-verify [-i index] flavor "
	    "[blobdir]\n"
	    "       swmtool kernel-verify -c archive [nctx-mesa | gpu-fw]\n");
	return (2);
}

/*
 * swmtool kernel-verify: a flavor of a blob directory checked as the
 * launcher will, from the tree here (kernel/keys/kernel.pub): the index
 * (blobdir/index, or -i's name in it) under its signature, the blob
 * against the index's digest, and an archive the guest's kernel unpacks
 * (nctx-mesa, gpu-fw-<family>) listed as -c lists one.  -c: an archive
 * alone, of the kind named (nctx-mesa when none), as the build lists one
 * before it signs it.  0 good, 1 refused, 2 usage.
 */
int
cmd_kernel_verify(int argc, char **argv)
{
	const char	*iname = "index", *dir = "build/kernel", *kind = NULL;
	char		 blob[PATH_MAX], hash[SHA256_HEX], why[512];
	struct stat	 st;
	off_t		 size;
	int		 fd, rc;

	if (argc >= 3 && strcmp(argv[1], "-c") == 0) {
		if (argc > 4)
			return (kernel_verify_usage());
		kind = argc == 4 ? argv[3] : "nctx-mesa";
		fd = open(argv[2], O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
		if (blob_fdcheck(fd, argv[2], BLOB_ANY_SIZE, &st, why,
		    sizeof(why)) < 0) {
			warnx("kernel-verify: %s", why);
			return (1);
		}
		rc = archive_check(fd, argv[2], kind);
		(void)close(fd);
		if (rc != 0)
			return (1);
		printf("kernel-verify: %s ok (an archive for %s)\n", argv[2],
		    kind);
		return (0);
	}
	if (argc >= 3 && strcmp(argv[1], "-i") == 0) {
		iname = argv[2];
		argc -= 2;
		argv += 2;
	}
	if (argc < 2 || argc > 3 || argv[1][0] == '-' ||
	    strchr(iname, '/') != NULL)
		return (kernel_verify_usage());
	if (argc == 3)
		dir = argv[2];
	if ((fd = kernel_blob_open(".", dir, iname, argv[1], BLOB_ANY_SIZE,
	    blob, sizeof(blob), hash, sizeof(hash), &size, why,
	    sizeof(why))) < 0) {
		warnx("kernel-verify: %s", why);
		return (1);
	}
	if (!blob_good(fd, hash)) {
		warnx("kernel-verify: %s: its hash is not the index's", blob);
		(void)close(fd);
		return (1);
	}
	if (strcmp(argv[1], "nctx-mesa") == 0)
		kind = "nctx-mesa";
	else if (strcmp(argv[1], "gpu-fw") == 0 ||
	    strncmp(argv[1], KERNELS_GPUFW, strlen(KERNELS_GPUFW)) == 0)
		kind = "gpu-fw";
	rc = kind != NULL ? archive_check(fd, blob, kind) : 0;
	(void)close(fd);
	if (rc != 0)
		return (1);
	printf("kernel-verify: %s ok (%s)\n", argv[1], blob);
	return (0);
}
