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
 * The signed guest blob: resolution and signature verification, shared
 * by the VMM (run standalone, resolving from its own tree) and the
 * launcher (which opens the blob and hands the VMM the descriptor, so a
 * VMM flipped to the session uid never has to reach the tree).  See
 * kernel_blob.h for the contract.
 */

#include <sys/types.h>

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
 * lines; a file larger than INDEX_MAX is not one.
 */
#define INDEX_MAX	65536

static ssize_t
read_index(const char *path, char *buf, size_t len, char *errbuf,
    size_t errlen)
{
	ssize_t	n;
	size_t	got;
	int	fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		snprintf(errbuf, errlen, "open %s: %s", path, strerror(errno));
		return (-1);
	}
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
 * that trust -- do not move keys/ to a less protected directory.
 */
static int
verify_blob(const char *root, const char *flavor, const char *dir,
    const char *index, size_t len, char *errbuf, size_t errlen)
{
	char	pub[PATH_MAX], sig[PATH_MAX], why[256];

	if (snprintf(pub, sizeof(pub), "%s/kernel/keys/kernel.pub", root) >=
	    (int)sizeof(pub) ||
	    snprintf(sig, sizeof(sig), "%s/index.sig", dir) >= (int)sizeof(sig)) {
		snprintf(errbuf, errlen, "blob key or signature path too long");
		return (-1);
	}
	if (signify_verify(pub, sig, (const uint8_t *)index, len,
	    why, sizeof(why)) != 0) {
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
index_blob(const char *index, const char *dir, const char *flavor,
    char *blob, size_t len, char *hash, size_t hlen)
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
		if (snprintf(blob, len, "%s/%s", dir, b) >= (int)len ||
		    snprintf(hash, hlen, "%s", h) >= (int)hlen)
			return (-1);
		return (0);
	}
	return (1);
}

int
kernel_blob_resolve(const char *root, const char *dopt, const char *flavor,
    char *blob, size_t blen, char *hash, size_t hlen, char *errbuf,
    size_t errlen)
{
	static char	index[INDEX_MAX];
	char		dir[PATH_MAX], path[PATH_MAX];
	ssize_t		n;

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
	if (snprintf(path, sizeof(path), "%s/index", dir) >=
	    (int)sizeof(path)) {
		snprintf(errbuf, errlen, "blobdir path too long");
		return (-1);
	}
	n = read_index(path, index, sizeof(index), errbuf, errlen);
	if (n < 0)
		return (-1);
	if (verify_blob(root, flavor, dir, index, (size_t)n, errbuf,
	    errlen) != 0)
		return (-1);
	switch (index_blob(index, dir, flavor, blob, blen, hash, hlen)) {
	case 0:
		return (0);
	case -1:
		snprintf(errbuf, errlen, "%s: its entry in the verified index "
		    "is malformed", flavor);
		return (-1);
	default:
		snprintf(errbuf, errlen, "%s: not in the verified index", flavor);
		return (-1);
	}
}
