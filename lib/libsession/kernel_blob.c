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
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "kernel_blob.h"
#include "../libdigest/sha256.h"

/*
 * The index, read once into memory.  The verifier checks the signature
 * over exactly these bytes, fed to it on its stdin, and the entry is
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
 * The signature check, by the tree's verifier script: the tree's
 * pubkey, signify over the index, and the index's digest of the blob by
 * path, the operator's check.  The index it checks arrives on its
 * stdin, from the buffer we hold.  /bin/sh by path: nothing PATH finds
 * is exec'd.  The caller ignores SIGPIPE, so a verifier that closes its
 * stdin early fails the write with EPIPE rather than a signal.
 */
static int
verify_blob(const char *root, const char *flavor, const char *dir,
    const char *index, size_t len, char *errbuf, size_t errlen)
{
	char	script[PATH_MAX];
	ssize_t	n;
	size_t	sent;
	pid_t	pid;
	int	status, p[2];

	if (snprintf(script, sizeof(script),
	    "%s/scripts/kernel-verify.sh", root) >= (int)sizeof(script)) {
		snprintf(errbuf, errlen, "repo path too long");
		return (-1);
	}
	if (pipe(p) != 0) {
		snprintf(errbuf, errlen, "pipe: %s", strerror(errno));
		return (-1);
	}
	pid = fork();
	if (pid < 0) {
		snprintf(errbuf, errlen, "fork: %s", strerror(errno));
		(void)close(p[0]);
		(void)close(p[1]);
		return (-1);
	}
	if (pid == 0) {
		if (dup2(p[0], 0) < 0)
			_exit(127);
		(void)close(p[0]);
		(void)close(p[1]);
		execl("/bin/sh", "sh", script, flavor, dir, "-", (char *)NULL);
		_exit(127);
	}
	(void)close(p[0]);
	for (sent = 0; sent < len; sent += (size_t)n) {
		n = write(p[1], index + sent, len - sent);
		if (n < 0 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n <= 0)
			break;
	}
	(void)close(p[1]);
	/*
	 * The monitor's SIGCHLD handler carries no SA_RESTART, so a child
	 * dying elsewhere can interrupt this wait; retry rather than report
	 * a good blob as a failed verification.
	 */
	while (waitpid(pid, &status, 0) < 0) {
		if (errno == EINTR)
			continue;
		snprintf(errbuf, errlen, "waitpid: %s", strerror(errno));
		return (-1);
	}
	if (sent == len && WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return (0);
	snprintf(errbuf, errlen, "%s: verification FAILED, refusing to boot",
	    flavor);
	return (-1);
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
