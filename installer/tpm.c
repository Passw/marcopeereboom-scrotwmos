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
 * swmtool preboot tpm: byol's TPM boot, the running box's half
 * (doc/design-byol-tpm.md).
 *
 *	swmtool preboot tpm on [--esp <dir>]	the password once
 *	swmtool preboot tpm off [--esp <dir>]
 *	swmtool preboot tpm seal [--esp <dir>]
 *	swmtool preboot tpm ready --esp <dir> --root <dir>	install's
 *
 * on: keys.wrap's TPM slot, the master under a new random KEK; the KEK
 * kept on the encrypted root, TPM_KEK, root's, 0600; then seal.  The
 * password slots stay: the password is the fallback.
 * ready: on's slot and KEK, the KEK under the install's root, nothing
 * sealed (the installer's kernel has no TPM driver): the first boot
 * asks the password, and its seal service seals.
 * off: the slot out of keys.wrap first (the TPM opens nothing after),
 * then each kernel's sealed file and the KEK.
 * seal: each listed kernel's KEK sealed to the PCRs its boot gives
 * (KEYS_BYOL_TPM_PCRS): PCR 8 computed, as the stub measures it; PCR 7
 * (Secure Boot) replayed from this boot's event log up to the first
 * boot application, the stub, and PCR 4 up to just before it, then
 * extended with the ESP's stub's Authenticode digest (pcr4): a stub an
 * update laid is sealed for, not the one that booted.  The log's whole
 * replay is checked first against the TPM's PCRs.  Nothing on the TPM
 * is written: the TPM seals with a key it makes again and flushes
 * (lib/libtpm).
 *
 * A boot whose first boot application was not the stub (the firmware's
 * boot manager app) seals PCR 4 values the next boot does not give:
 * that boot asks the password, and its seal (the runit service) seals
 * what it booted.
 */
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "install.h"
#include "provision.h"
#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"
#include "lib/libtpm/tpm2.h"

#define TPM_DEV		"/dev/tpmrm0"
#define TPM_KEK_DIR	"/etc/swm"
#define TPM_KEK_NAME	"tpm.kek"
#define TPM_EVLOG	"/sys/kernel/security/tpm0/binary_bios_measurements"
#define EVLOG_MAX	(4U << 20)

#define EV_NO_ACTION			0x00000003
#define EV_EFI_BOOT_SERVICES_APPLICATION 0x80000003
#define ALG_SHA256			0x000b

static int
xfer(void *arg, const uint8_t *cmd, size_t clen, uint8_t *rsp, size_t *rlen)
{
	int	fd = *(int *)arg;
	ssize_t	n;

	if (write(fd, cmd, clen) != (ssize_t)clen)
		return (-1);
	if ((n = read(fd, rsp, *rlen)) <= 0)
		return (-1);
	*rlen = (size_t)n;
	return (0);
}

static uint32_t
le32(const uint8_t *p)
{
	return ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	    (uint32_t)p[3] << 24);
}

static uint16_t
le16(const uint8_t *p)
{
	return ((uint16_t)(p[0] | p[1] << 8));
}

/*
 * The event log (TCG PC Client Platform Firmware Profile, 10): the
 * SHA-1 header event, its Spec ID event naming each bank's digest size,
 * then TCG_PCR_EVENT2s.  The SHA-256 bank replayed into full, every PCR;
 * cut: full as it was after the first EV_EFI_BOOT_SERVICES_APPLICATION
 * in PCR 4, the stub; pre4, PCR 4 just before it, and app, its digest.
 * 0, or -1 said.
 */
static int
evlog_replay(const uint8_t *p, size_t len,
    uint8_t full[TPM2_PCRS][TPM2_DIGEST_LEN],
    uint8_t cut[TPM2_PCRS][TPM2_DIGEST_LEN], uint8_t pre4[TPM2_DIGEST_LEN],
    uint8_t app[TPM2_DIGEST_LEN])
{
	uint16_t	size[16], alg[16];
	uint32_t	nalg, i, j, pcr, type, count, esz;
	size_t		off, d;
	int		have_cut = 0;

	memset(full, 0, TPM2_PCRS * TPM2_DIGEST_LEN);
	/* The header: pcr, type, sha1[20], size, the Spec ID event. */
	if (len < 32 || le32(p + 4) != EV_NO_ACTION)
		goto bad;
	esz = le32(p + 28);
	if (esz > len - 32 || esz < 28 ||
	    memcmp(p + 32, "Spec ID Event03", 16) != 0)
		goto bad;
	nalg = le32(p + 32 + 24);
	if (nalg == 0 || nalg > 16 || 28 + nalg * 4 > esz)
		goto bad;
	for (i = 0; i < nalg; i++) {
		alg[i] = le16(p + 32 + 28 + 4 * i);
		size[i] = le16(p + 32 + 28 + 4 * i + 2);
	}
	off = 32 + esz;
	while (off < len) {
		if (len - off < 12)
			goto bad;
		pcr = le32(p + off);
		type = le32(p + off + 4);
		count = le32(p + off + 8);
		off += 12;
		d = SIZE_MAX;
		for (i = 0; i < count; i++) {
			if (len - off < 2)
				goto bad;
			for (j = 0; j < nalg && alg[j] != le16(p + off); j++)
				;
			if (j == nalg || len - off - 2 < size[j])
				goto bad;
			if (alg[j] == ALG_SHA256 && size[j] == TPM2_DIGEST_LEN)
				d = off + 2;
			off += 2 + size[j];
		}
		if (len - off < 4 || le32(p + off) > len - off - 4)
			goto bad;
		off += 4 + le32(p + off);
		if (type == EV_NO_ACTION || pcr >= TPM2_PCRS)
			continue;
		if (d == SIZE_MAX)
			goto bad;
		if (!have_cut && pcr == 4 &&
		    type == EV_EFI_BOOT_SERVICES_APPLICATION) {
			memcpy(pre4, full[4], TPM2_DIGEST_LEN);
			memcpy(app, p + d, TPM2_DIGEST_LEN);
		}
		tpm2_extend(full[pcr], p + d);
		if (!have_cut && pcr == 4 &&
		    type == EV_EFI_BOOT_SERVICES_APPLICATION) {
			memcpy(cut, full, TPM2_PCRS * TPM2_DIGEST_LEN);
			have_cut = 1;
		}
	}
	if (!have_cut) {
		warnx("preboot tpm: the event log has no boot application");
		return (-1);
	}
	return (0);
bad:
	warnx("preboot tpm: %s: not a TPM 2.0 event log", TPM_EVLOG);
	return (-1);
}

/*
 * The event log, read to its end: a sysfs file says 0 for its size, so
 * nothing that trusts st_size reads it.  A malloc'd buffer, its length
 * in *len; NULL said.
 */
static uint8_t *
evlog_read(size_t *len)
{
	uint8_t	*b;
	ssize_t	 n;
	int	 fd;

	*len = 0;
	if ((fd = open(TPM_EVLOG, O_RDONLY | O_CLOEXEC)) == -1) {
		warn("preboot tpm: %s", TPM_EVLOG);
		return (NULL);
	}
	if ((b = malloc(EVLOG_MAX)) == NULL) {
		warn("preboot tpm: the event log");
		close(fd);
		return (NULL);
	}
	while (*len < EVLOG_MAX &&
	    (n = read(fd, b + *len, EVLOG_MAX - *len)) > 0)
		*len += (size_t)n;
	close(fd);
	if (*len == 0 || *len == EVLOG_MAX) {
		warnx("preboot tpm: %s: empty, or more than %u bytes",
		    TPM_EVLOG, EVLOG_MAX);
		free(b);
		return (NULL);
	}
	return (b);
}

/* SHA-256 of the regular file path under dirfd, read in pieces. */
static int
hash_file(int dirfd, const char *path, uint8_t out[SHA256_LEN])
{
	struct sha256_ctx	 c;
	uint8_t			 buf[65536];
	ssize_t			 n;
	int			 fd;

	if ((fd = openat(dirfd, path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) ==
	    -1) {
		warn("preboot tpm: %s", path);
		return (-1);
	}
	sha256_init(&c);
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		sha256_update(&c, buf, (size_t)n);
	close(fd);
	if (n < 0) {
		warn("preboot tpm: %s", path);
		return (-1);
	}
	sha256_final(&c, out);
	return (0);
}

/*
 * PCR 8 as the stub leaves it for ver, before its cap: the kernel, the
 * initrd and the command line (without its line ends) measured from
 * zero.
 */
static int
pcr8(int dirfd, const char *ver, const uint8_t *cmd, size_t cmd_len,
    uint8_t out[TPM2_DIGEST_LEN])
{
	char	path[PATH_MAX];
	uint8_t	d[SHA256_LEN];

	memset(out, 0, TPM2_DIGEST_LEN);
	if ((size_t)snprintf(path, sizeof(path), "%s/vmlinuz", ver) >=
	    sizeof(path) || hash_file(dirfd, path, d) != 0)
		return (-1);
	tpm2_extend(out, d);
	if ((size_t)snprintf(path, sizeof(path), "%s/initrd", ver) >=
	    sizeof(path) || hash_file(dirfd, path, d) != 0)
		return (-1);
	tpm2_extend(out, d);
	while (cmd_len > 0 && (cmd[cmd_len - 1] == '\n' ||
	    cmd[cmd_len - 1] == '\r'))
		cmd_len--;
	sha256(cmd, cmd_len, d);
	tpm2_extend(out, d);
	return (0);
}

/* The most sections pe_hash takes: the stub has 16. */
#define PE_SECTIONS_MAX	96
/* The ESP's stub, the coming boot's first boot application. */
#define TPM_STUB	"EFI/BOOT/BOOTX64.EFI"
#define TPM_STUB_MAX	(16U << 20)

/* b[off, off + n) hashed into c when it is inside len: 0, or -1. */
static int
pe_part(struct sha256_ctx *c, const uint8_t *b, size_t len, size_t off,
    size_t n)
{
	if (off > len || n > len - off)
		return (-1);
	sha256_update(c, b + off, n);
	return (0);
}

/*
 * The Authenticode SHA-256 of the PE image b, len bytes, the digest the
 * firmware logs for a boot application (the PE/COFF specification,
 * "Calculating the PE Image Hash"): the headers but the checksum and the
 * certificate table's entry, each section's raw data by its file offset,
 * then what is after them but the certificate table.  0, or -1: not a PE
 * image this reads.
 */
static int
pe_hash(const uint8_t *b, size_t len, uint8_t out[SHA256_LEN])
{
	struct sha256_ctx	 c;
	size_t			 sec[PE_SECTIONS_MAX], pe, opt, sum, csum;
	size_t			 cert = 0, hdr, i, j, t, nsec, ndir, at, n;

	if (len < 0x40 || b[0] != 'M' || b[1] != 'Z' ||
	    (pe = le32(b + 0x3c)) > len - 24 || memcmp(b + pe, "PE\0\0", 4))
		return (-1);
	nsec = le16(b + pe + 6);
	opt = pe + 24;
	if (nsec > PE_SECTIONS_MAX || le16(b + pe + 20) > len - opt ||
	    len - opt < 112)
		return (-1);
	switch (le16(b + opt)) {
	case 0x10b:			/* PE32 */
		ndir = le32(b + opt + 92);
		at = opt + 96;
		break;
	case 0x20b:			/* PE32+ */
		ndir = le32(b + opt + 108);
		at = opt + 112;
		break;
	default:
		return (-1);
	}
	csum = opt + 64;
	hdr = le32(b + opt + 60);
	if (ndir > 4)
		cert = at + 4 * 8;
	sha256_init(&c);
	if (pe_part(&c, b, len, 0, csum) != 0 || (ndir > 4 ?
	    cert + 8 > hdr || pe_part(&c, b, len, csum + 4, cert - csum - 4) !=
	    0 || pe_part(&c, b, len, cert + 8, hdr - cert - 8) != 0 :
	    csum + 4 > hdr || pe_part(&c, b, len, csum + 4, hdr - csum - 4) !=
	    0))
		return (-1);
	/* The section table, after the optional header, by file offset. */
	at = opt + le16(b + pe + 20);
	if (nsec * 40 > len - at)
		return (-1);
	for (i = 0; i < nsec; i++) {
		sec[i] = at + 40 * i;
		for (j = i; j > 0 && le32(b + sec[j - 1] + 20) >
		    le32(b + sec[j] + 20); j--) {
			t = sec[j];
			sec[j] = sec[j - 1];
			sec[j - 1] = t;
		}
	}
	for (sum = hdr, i = 0; i < nsec; i++) {
		if ((n = le32(b + sec[i] + 16)) == 0)
			continue;
		if (pe_part(&c, b, len, le32(b + sec[i] + 20), n) != 0)
			return (-1);
		sum += n;
	}
	n = ndir > 4 ? le32(b + cert + 4) : 0;
	if (len > sum && len - sum > n &&
	    pe_part(&c, b, len, sum, len - sum - n) != 0)
		return (-1);
	sha256_final(&c, out);
	return (0);
}

/*
 * PCR 4 as the coming boot leaves it after the stub: pre4, this boot's
 * before its stub, extended with the ESP's stub's digest.  That is this
 * boot's when the stub is the one that booted; after an update, the
 * new one's.  app is this boot's stub's digest, to say which.  0, or -1
 * said.
 */
static int
pcr4(const char *esp, const uint8_t pre4[TPM2_DIGEST_LEN],
    const uint8_t app[TPM2_DIGEST_LEN], uint8_t out[TPM2_DIGEST_LEN])
{
	uint8_t	*b, d[SHA256_LEN];
	char	 path[PATH_MAX];
	size_t	 n;
	int	 rc;

	if ((size_t)snprintf(path, sizeof(path), "%s/" TPM_STUB, esp) >=
	    sizeof(path) || (b = provision_read(AT_FDCWD, path, "the stub",
	    1, TPM_STUB_MAX, &n)) == NULL)
		return (-1);
	rc = pe_hash(b, n, d);
	free(b);
	if (rc != 0) {
		warnx("preboot tpm: %s: not a PE image", path);
		return (-1);
	}
	if (memcmp(d, app, SHA256_LEN) != 0)
		printf("preboot tpm: the ESP's stub is not the one that "
		    "booted: sealed to it\n");
	memcpy(out, pre4, TPM2_DIGEST_LEN);
	tpm2_extend(out, d);
	return (0);
}

/*
 * The tree's stub under root laid at the ESP's TPM_STUB, as the kernel
 * hook lays it: a keys.wrap with a TPM slot is read only by a stub that
 * knows the slot (an older one halts on it), so the slot comes after.
 * 0, or -1 said.
 */
static int
stub_lay(const char *esp, const char *root)
{
	uint8_t	*b, d[SHA256_LEN];
	char	 path[PATH_MAX];
	size_t	 n;
	int	 fd = -1, rc = -1;

	if ((size_t)snprintf(path, sizeof(path), "%s/" INSTALL_BYOL_TREE
	    "/build/swmstub/byolstub.efi", root) >= sizeof(path) ||
	    (b = provision_read(AT_FDCWD, path, "the tree's stub", 1,
	    TPM_STUB_MAX, &n)) == NULL)
		return (-1);
	if (pe_hash(b, n, d) != 0)
		warnx("preboot tpm: %s: not a PE image", path);
	else if ((size_t)snprintf(path, sizeof(path), "%s/EFI/BOOT", esp) >=
	    sizeof(path) || (fd = open(path, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) == -1)
		warn("preboot tpm: %s", path);
	else if (provision_replace_at(fd, "BOOTX64.EFI", b, n, NULL) == 0)
		rc = 0;
	if (fd != -1)
		close(fd);
	free(b);
	return (rc);
}

/* The KEK off the root: 0, or -1 said. */
static int
kek_read(uint8_t kek[KEYS_KEK_LEN])
{
	uint8_t	*b;
	size_t	 n;

	if ((b = provision_read(AT_FDCWD, TPM_KEK_DIR "/" TPM_KEK_NAME,
	    "the TPM's key", KEYS_KEK_LEN, KEYS_KEK_LEN, &n)) == NULL)
		return (-1);
	memcpy(kek, b, KEYS_KEK_LEN);
	explicit_bzero(b, n);
	free(b);
	return (0);
}

/* esp/KEYS_BYOL_DIR, opened.  The fd, or -1 said. */
static int
byol_open(const char *esp)
{
	char	path[PATH_MAX];
	int	fd;

	if ((size_t)snprintf(path, sizeof(path), "%s/" KEYS_BYOL_DIR, esp) >=
	    sizeof(path) || (fd = open(path, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) == -1) {
		warn("preboot tpm: %s/" KEYS_BYOL_DIR, esp);
		return (-1);
	}
	return (fd);
}

/*
 * Each listed kernel's KEK sealed, into <ver>/KEYS_BYOL_TPM_FILE.  0
 * when every one sealed, -1 said.
 */
static int
tpm_seal(const char *esp)
{
	static uint8_t		 full[TPM2_PCRS][TPM2_DIGEST_LEN];
	static uint8_t		 cut[TPM2_PCRS][TPM2_DIGEST_LEN];
	static uint8_t		 now[TPM2_PCRS][TPM2_DIGEST_LEN];
	static uint8_t		 vals[TPM2_PCRS][TPM2_DIGEST_LEN];
	static struct tpm2	 t;
	uint8_t			 pre4[TPM2_DIGEST_LEN], app[TPM2_DIGEST_LEN];
	struct tpm2_sealed	 s;
	uint8_t			 kek[KEYS_KEK_LEN], file[TPM2_SEALED_MAX];
	uint8_t			*log = NULL, *list = NULL, *cmd = NULL;
	char			 path[PATH_MAX], *ver, *nl;
	size_t			 len, list_len, cmd_len, flen;
	int			 dirfd = -1, tfd = -1, vfd, rc = -1, sealed = 0;

	if (kek_read(kek) != 0 || (dirfd = byol_open(esp)) == -1)
		goto out;
	if ((log = evlog_read(&len)) == NULL ||
	    evlog_replay(log, len, full, cut, pre4, app) != 0)
		goto out;
	if ((tfd = open(TPM_DEV, O_RDWR | O_CLOEXEC)) == -1) {
		warn("preboot tpm: %s", TPM_DEV);
		goto out;
	}
	tpm2_init(&t, xfer, &tfd);
	if (tpm2_pcr_read(&t, (1U << 4) | (1U << 7), now) != 0) {
		warnx("preboot tpm: the PCRs not read (rc 0x%x)", t.rc);
		goto out;
	}
	if (memcmp(now[4], full[4], TPM2_DIGEST_LEN) != 0 ||
	    memcmp(now[7], full[7], TPM2_DIGEST_LEN) != 0) {
		warnx("preboot tpm: the event log does not replay to the "
		    "TPM's PCR 4 and 7: nothing sealed");
		goto out;
	}
	if (pcr4(esp, pre4, app, vals[4]) != 0)
		goto out;
	memcpy(vals[7], cut[7], TPM2_DIGEST_LEN);

	if ((list = provision_read(dirfd, "kernels", "the kernels", 1, 4096,
	    &list_len)) == NULL || (cmd = provision_read(dirfd, "cmdline",
	    "the command line", 0, 4096, &cmd_len)) == NULL)
		goto out;
	rc = 0;
	for (ver = (char *)list; ver != NULL; ver = nl) {
		if ((nl = strchr(ver, '\n')) != NULL)
			*nl++ = '\0';
		ver[strcspn(ver, "\r")] = '\0';
		if (*ver == '\0' || *ver == '.' || strchr(ver, '/') != NULL)
			continue;
		if (pcr8(dirfd, ver, cmd, cmd_len, vals[KEYS_BYOL_TPM_PCR]) !=
		    0 || tpm2_seal(&t, KEYS_BYOL_TPM_PCRS, vals, kek,
		    sizeof(kek), &s) != 0 || tpm2_sealed_encode(&s, file,
		    sizeof(file), &flen) != 0) {
			warnx("preboot tpm: %s: not sealed (rc 0x%x)", ver,
			    t.rc);
			rc = -1;
			continue;
		}
		if ((vfd = openat(dirfd, ver, O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC)) == -1 ||
		    provision_replace_at(vfd, KEYS_BYOL_TPM_FILE, file, flen,
		    NULL) != 0) {
			warn("preboot tpm: %s/%s", ver, KEYS_BYOL_TPM_FILE);
			rc = -1;
		} else
			sealed++;
		if (vfd != -1)
			close(vfd);
	}
	(void)snprintf(path, sizeof(path), "%s/" KEYS_BYOL_DIR, esp);
	printf("preboot tpm: %d kernel%s sealed in %s\n", sealed,
	    sealed == 1 ? "" : "s", path);
	if (sealed == 0)
		rc = -1;
out:
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&t, sizeof(t));
	free(log);
	free(list);
	free(cmd);
	if (tfd != -1)
		close(tfd);
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

/* keys.wrap off the ESP: 0 into kw, or -1 said. */
static int
wrap_read(int dirfd, struct keys_wrap *kw)
{
	uint8_t	*in;
	size_t	 n;
	int	 bad;

	if ((in = provision_read(dirfd, PROVISION_WRAP_NAME, "keys.wrap",
	    1, KEYS_WRAP_WIRE_LEN, &n)) == NULL)
		return (-1);
	bad = keys_deserialize(kw, in, n);
	free(in);
	if (bad)
		warnx("preboot tpm: keys.wrap is not a keys.wrap");
	return (bad ? -1 : 0);
}

static int
wrap_write(int dirfd, const struct keys_wrap *kw)
{
	uint8_t	wrap[KEYS_WRAP_WIRE_LEN];
	size_t	n;

	if ((n = keys_serialize(kw, wrap, sizeof(wrap))) == 0 ||
	    provision_replace_at(dirfd, PROVISION_WRAP_NAME, wrap, n,
	    NULL) != 0) {
		warnx("preboot tpm: keys.wrap not written");
		return (-1);
	}
	return (0);
}

/* The TPM slot's index, or -1. */
static int
tpm_slot(const struct keys_wrap *kw)
{
	unsigned int	i;

	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++)
		if (kw->slot[i].type == KEYS_SLOT_TPM)
			return ((int)i);
	return (-1);
}

int
preboot_tpm_is_on(int dirfd)
{
	struct keys_wrap	kw;
	int			on;

	if (wrap_read(dirfd, &kw) != 0)
		return (-1);
	on = tpm_slot(&kw) >= 0;
	explicit_bzero(&kw, sizeof(kw));
	return (on);
}

static int
tpm_on(const char *esp, const char *root, int seal)
{
	struct keys_wrap kw;
	uint8_t		 master[KEYS_MASTER_LEN], kek[KEYS_KEK_LEN];
	char		 kdir[PATH_MAX];
	char		*pass = NULL;
	int		 dirfd = -1, kfd = -1, rc = -1;

	if ((size_t)snprintf(kdir, sizeof(kdir), "%s" TPM_KEK_DIR, root) >=
	    sizeof(kdir))
		return (-1);
	if ((dirfd = byol_open(esp)) == -1 || wrap_read(dirfd, &kw) != 0)
		goto out;
	if (tpm_slot(&kw) >= 0) {
		printf("preboot tpm: the TPM slot is there already%s\n",
		    seal ? "; sealing again" : "");
		rc = seal ? tpm_seal(esp) : 0;
		goto out;
	}
	if (seal && access(TPM_DEV, R_OK | W_OK) != 0) {
		warn("preboot tpm: %s", TPM_DEV);
		goto out;
	}
	/* The rescue slot has the one password, whoever the login is. */
	if ((pass = ask_secret("Password")) == NULL)
		goto out;
	if (keys_unwrap(&kw, KEYS_RESCUE_USER, pass, master) < 0) {
		warnx("preboot tpm: that is not this box's password");
		goto out;
	}
	if (keys_random(kek, sizeof(kek)) != 0 ||
	    keys_slot_add_tpm(&kw, master, kek) < 0) {
		warnx("preboot tpm: the TPM slot not made");
		goto out;
	}
	/* The KEK first: a keys.wrap with a slot no KEK opens seals nothing. */
	if ((mkdir(kdir, 0700) != 0 && errno != EEXIST) ||
	    (kfd = open(kdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1 ||
	    provision_replace_at(kfd, TPM_KEK_NAME, kek, sizeof(kek),
	    NULL) != 0) {
		warn("preboot tpm: %s/" TPM_KEK_NAME, kdir);
		goto out;
	}
	if (stub_lay(esp, root) != 0 || wrap_write(dirfd, &kw) != 0)
		goto out;
	printf("preboot tpm: the TPM slot is in keys.wrap; the password "
	    "slots stay\n");
	rc = seal ? tpm_seal(esp) : 0;
out:
	if (pass != NULL) {
		explicit_bzero(pass, strlen(pass));
		free(pass);
	}
	explicit_bzero(master, sizeof(master));
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&kw, sizeof(kw));
	if (kfd != -1)
		close(kfd);
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

static int
tpm_off(const char *esp)
{
	struct keys_wrap kw;
	struct dirent	*de;
	DIR		*d = NULL;
	char		 path[PATH_MAX];
	int		 dirfd = -1, fd, i, rc = -1;

	if ((dirfd = byol_open(esp)) == -1 || wrap_read(dirfd, &kw) != 0)
		goto out;
	/* The slot first: after it the TPM opens nothing. */
	if ((i = tpm_slot(&kw)) >= 0 && (keys_slot_del(&kw, (unsigned)i) !=
	    0 || wrap_write(dirfd, &kw) != 0))
		goto out;
	if ((fd = dup(dirfd)) == -1 || (d = fdopendir(fd)) == NULL) {
		warn("preboot tpm: %s", esp);
		goto out;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || (size_t)snprintf(path,
		    sizeof(path), "%s/" KEYS_BYOL_TPM_FILE, de->d_name) >=
		    sizeof(path))
			continue;
		if (unlinkat(dirfd, path, 0) != 0 && errno != ENOENT &&
		    errno != ENOTDIR)
			warn("preboot tpm: %s", path);
	}
	if (unlink(TPM_KEK_DIR "/" TPM_KEK_NAME) != 0 && errno != ENOENT) {
		warn("preboot tpm: " TPM_KEK_DIR "/" TPM_KEK_NAME);
		goto out;
	}
	printf("preboot tpm: off; the boot asks the password\n");
	rc = 0;
out:
	explicit_bzero(&kw, sizeof(kw));
	if (d != NULL)
		closedir(d);
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

int
preboot_tpm(const char *what, const char *esp, const char *root)
{
	if (geteuid() != 0) {
		warnx("preboot tpm: as root (the TPM, the ESP, the root's "
		    "key)");
		return (-1);
	}
	if (strcmp(what, "ready") == 0)
		return (root != NULL ? tpm_on(esp, root, 0) : -2);
	if (root != NULL)
		return (-2);
	if (strcmp(what, "on") == 0)
		return (tpm_on(esp, "", 1));
	if (strcmp(what, "off") == 0)
		return (tpm_off(esp));
	if (strcmp(what, "seal") == 0)
		return (tpm_seal(esp));
	return (-2);
}
