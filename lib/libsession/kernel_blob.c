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

#define _GNU_SOURCE	/* O_PATH */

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
#include <sys/syscall.h>

#include <linux/openat2.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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
	struct open_how	how;
	int		fd;

	memset(&how, 0, sizeof(how));
	how.flags = (uint64_t)(flags | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
	how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
	    RESOLVE_NO_MAGICLINKS;
	fd = (int)syscall(SYS_openat2, dirfd, rel, &how, sizeof(how));
	return (blob_fdcheck(fd, name, max, st, errbuf, errlen));
}

static ssize_t
read_index(int dfd, const char *dir, char *buf, size_t len, char *errbuf,
    size_t errlen)
{
	struct stat	st;
	char		path[PATH_MAX];
	ssize_t		n;
	size_t		got;
	int		fd;

	(void)snprintf(path, sizeof(path), "%s/index", dir);
	fd = blob_openat(dfd, "index", path, O_RDONLY, (off_t)len - 1, &st,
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
 * by descriptor), which is where a swapped blob is caught.  scripts/
 * kernel-verify.sh remains the operator's standalone check of a blob
 * directory.  The pubkey is trusted transitively: the launcher reaches
 * this only for a tree session_launcher_tree_root vouched for (root
 * owned, its marker not writable by others), so keys/ inside it inherits
 * that trust -- do not move keys/ to a less protected directory.  The
 * blob directory is not trusted: on an appliance it is the world's kernel
 * store, mounted over build/, which an offline writer with the world's
 * credentials can change.  The signature is the blob directory's, opened
 * beneath it as the index is.
 */
static int
verify_blob(const char *root, const char *flavor, int dfd, const char *dir,
    const char *index, size_t len, char *errbuf, size_t errlen)
{
	struct stat	st;
	char		pub[PATH_MAX], sig[PATH_MAX], why[256];
	int		fd, rv;

	if (snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", root) >=
	    (int)sizeof(pub) ||
	    snprintf(sig, sizeof(sig), "%s/index.sig", dir) >= (int)sizeof(sig)) {
		snprintf(errbuf, errlen, "blob key or signature path too long");
		return (-1);
	}
	fd = blob_openat(dfd, "index.sig", sig, O_RDONLY, INDEX_MAX, &st,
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
	static char	index[INDEX_MAX];
	struct stat	st;
	char		dir[PATH_MAX], name[256];
	ssize_t		n;
	int		dfd, fd;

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
	dfd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0) {
		snprintf(errbuf, errlen, "%s: %s", dir, strerror(errno));
		return (-1);
	}
	fd = -1;
	n = read_index(dfd, dir, index, sizeof(index), errbuf, errlen);
	if (n < 0 || verify_blob(root, flavor, dfd, dir, index, (size_t)n,
	    errbuf, errlen) != 0)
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
