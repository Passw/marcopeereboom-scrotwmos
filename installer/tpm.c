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
 *	swmtool preboot tpm password [--esp <dir>]	D: TPM and password
 *	swmtool preboot tpm password off [--esp <dir>]	D back to B
 *	swmtool preboot tpm phrase [--esp <dir>]	D's phrase again
 *	swmtool preboot tpm seal [--esp <dir>]
 *	swmtool preboot tpm ready --esp <dir> --root <dir>	install's
 *
 * on: keys.wrap's TPM slot, the master under a new random KEK; the KEK
 * kept on the encrypted root, TPM_KEK, root's, 0600; then seal.  The
 * password slots stay: the password is the fallback.
 * ready: on's slot and KEK, the KEK under the install's root, nothing
 * sealed (the install boots the stick: its PCRs are not the disk's
 * boot's): the first boot asks the password, and its seal service
 * seals.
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
 *
 * password: D, from A or B.  The username and password, the recovery
 * phrase (keys.h; the master's, as swmtool place phrase shows it) shown
 * and typed back, then a new KEK (never B's), the stub, the seal:
 * a TPM that does not seal changes nothing more.  Then the root's LUKS:
 * the phrase's words as keyslot INSTALL_PHRASE_KEYSLOT, the password's
 * keyslot out; then keys.wrap: the TPM-and-password slots (the user's,
 * rescue's) and the phrase's in, the password slots and B's TPM slot
 * out.  Each LUKS change made with the disk key and skipped
 * when made already, so a run stopped anywhere is finished by running it
 * again: until keys.wrap changes, the password opens the boot.
 * password with --root and --luks, the install's (tpm = password): the
 * username and the password on stdin; the phrase is not shown, the
 * stub shows it at the first boot.  A new KEK under root, the stub;
 * nothing sealed, as ready.  The phrase's keyslot and keys.wrap's D
 * slots and the phrase's are made; the password slots and the
 * password's keyslot stay, as the first boot opens with them.  seal
 * finishes it: once it sealed, the password slots out and the
 * password's keyslot (luksFormat's, INSTALL_ROOT_KEYSLOT) killed.
 * password off: B again: the password slots and the TPM slot in, the
 * password's keyslot back; then D's slots and the phrase's keyslot out.
 * phrase: D's recovery phrase shown again, the TPM and the password
 * opening the master as password off opens it.
 * swmtool recover (preboot_tpm_recover): D's login and password made
 * again by the phrase, off the install stick, when the TPM gives
 * nothing back: the boot asks the password once, then seals.
 * on and off refuse while D is on: from D, password off first.
 * swmtool totp (preboot_tpm_totp): D's TOTP codes, its comment.
 */
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "appliance.h"
#include "install.h"
#include "provision.h"
#include "lib/libcompat/rw.h"
#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"
#include "lib/libtpm/tpm2.h"

#define TPM_DEV		"/dev/tpmrm0"
/* tpm.kek: the KEK, then the two TOTP secrets when they are on. */
#define TPM_SEALED_LEN	KEYS_TOTP_SEALED_LEN
#define TOTP_TRIES	3		/* each phone code's */
#define TOTP_RTC_SKEW	60		/* s: an RTC this far off refuses */
#define TOTP_QRENCODE	"/usr/bin/qrencode"
/* The kernels whose sealed files a totp change keeps, to roll back. */
#define SEALS_MAX	16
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
 * 0, or -1 said after who.
 */
static int
evlog_replay(const char *who, const uint8_t *p, size_t len,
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
		warnx("%s: event log has no boot application", who);
		return (-1);
	}
	return (0);
bad:
	warnx("%s: %s: not TPM 2.0 event log", who,
	    TPM_EVLOG);
	return (-1);
}

/*
 * The event log, read to its end: a sysfs file says 0 for its size, so
 * nothing that trusts st_size reads it.  A malloc'd buffer, its length
 * in *len; NULL said after who.
 */
static uint8_t *
evlog_read(const char *who, size_t *len)
{
	uint8_t	*b;
	ssize_t	 n;
	int	 fd;

	*len = 0;
	if ((fd = open(TPM_EVLOG, O_RDONLY | O_CLOEXEC)) == -1) {
		if (errno == ENOENT)
			warnx("%s: no TPM event log (no securityfs, no TPM); "
			    "nothing sealed", who);
		else
			warn("%s: %s", who, TPM_EVLOG);
		return (NULL);
	}
	if ((b = malloc(EVLOG_MAX)) == NULL) {
		warn("%s: event log", who);
		close(fd);
		return (NULL);
	}
	while (*len < EVLOG_MAX &&
	    (n = read(fd, b + *len, EVLOG_MAX - *len)) > 0)
		*len += (size_t)n;
	close(fd);
	if (*len == 0 || *len == EVLOG_MAX) {
		warnx("%s: %s: empty, or more than %u bytes",
		    who, TPM_EVLOG, EVLOG_MAX);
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
 * zero.  The kernel's and the initrd's digests in file.
 */
static int
pcr8(int dirfd, const char *ver, const uint8_t *cmd, size_t cmd_len,
    uint8_t file[2][SHA256_LEN], uint8_t out[TPM2_DIGEST_LEN])
{
	char	path[PATH_MAX];
	uint8_t	d[SHA256_LEN];

	memset(out, 0, TPM2_DIGEST_LEN);
	if ((size_t)snprintf(path, sizeof(path), "%s/vmlinuz", ver) >=
	    sizeof(path) || hash_file(dirfd, path, file[0]) != 0)
		return (-1);
	tpm2_extend(out, file[0]);
	if ((size_t)snprintf(path, sizeof(path), "%s/initrd", ver) >=
	    sizeof(path) || hash_file(dirfd, path, file[1]) != 0)
		return (-1);
	tpm2_extend(out, file[1]);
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
#define TPM_STUB_DIR	"EFI/BOOT"
#define TPM_STUB_NAME	"BOOTX64.EFI"
#define TPM_STUB	TPM_STUB_DIR "/" TPM_STUB_NAME
#define TPM_STUB_MAX	(16U << 20)
/*
 * What a refused seal says to run, root's ("" the running box's): the
 * kernel hook lays the root's.  Under the stick (a root given) the hook
 * is the box's, which swmtool update runs.
 */
static const char *
hook_run(const char *root)
{
	return (root[0] == '\0' ? "run " INSTALL_BYOL_HOOK " linux" :
	    "swmtool update from stick");
}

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

/* The ESP's stub, malloc'd, its length in *n; NULL said. */
static uint8_t *
stub_get(const char *esp, size_t *n)
{
	char	path[PATH_MAX];

	if ((size_t)snprintf(path, sizeof(path), "%s/" TPM_STUB, esp) >=
	    sizeof(path)) {
		warnx("%s: name too long", esp);
		return (NULL);
	}
	return (provision_read(AT_FDCWD, path, "stub", 1, TPM_STUB_MAX,
	    n));
}

/* b, n bytes, as the ESP's stub: 0, or -1 said. */
static int
stub_put(const char *esp, const uint8_t *b, size_t n)
{
	char	path[PATH_MAX];
	int	fd, rc;

	if ((size_t)snprintf(path, sizeof(path), "%s/" TPM_STUB_DIR, esp) >=
	    sizeof(path) || (fd = open(path, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC)) == -1) {
		warn("%s", path);
		return (-1);
	}
	rc = provision_replace_at(fd, TPM_STUB_NAME, b, n, NULL);
	close(fd);
	return (rc);
}

/* The tree's stub under root, malloc'd, its length in *n; NULL said. */
static uint8_t *
stub_tree(const char *root, size_t *n)
{
	char	path[PATH_MAX];

	if ((size_t)snprintf(path, sizeof(path), "%s/" INSTALL_BYOL_TREE
	    "/build/swmstub/byolstub.efi", root) >= sizeof(path)) {
		warnx("preboot tpm: %s: name too long", root);
		return (NULL);
	}
	return (provision_read(AT_FDCWD, path, "tree's stub", 1,
	    TPM_STUB_MAX, n));
}

/*
 * PCR 4 as a loader stub of n bytes leaves it: pre4, a boot's before its
 * stub, extended with the stub's PE hash, in d.  0, or -1 when it is not
 * a PE image.
 */
static int
pcr4_of(const uint8_t pre4[TPM2_DIGEST_LEN], const uint8_t *stub, size_t n,
    uint8_t d[SHA256_LEN], uint8_t out[TPM2_DIGEST_LEN])
{
	if (pe_hash(stub, n, d) != 0)
		return (-1);
	memcpy(out, pre4, TPM2_DIGEST_LEN);
	tpm2_extend(out, d);
	return (0);
}

/*
 * PCR 4 as the coming boot leaves it after the stub (pcr4_of): pre4,
 * this boot's before its stub, extended with the ESP's stub's digest.
 * That is this boot's when the stub is the one that booted; after an
 * update, the new one's.  app is this boot's stub's digest, to say
 * which.  The ESP's stub must be root's tree's, as the kernel hook lays
 * it: one put there past the root is not sealed to.  0, or -1 said.
 */
static int
pcr4(const char *esp, const char *root, const uint8_t pre4[TPM2_DIGEST_LEN],
    const uint8_t app[TPM2_DIGEST_LEN], uint8_t out[TPM2_DIGEST_LEN])
{
	uint8_t	*b, *t, d[SHA256_LEN];
	size_t	 n, tn;
	int	 rc = -1;

	if ((b = stub_get(esp, &n)) == NULL)
		return (-1);
	if ((t = stub_tree(root, &tn)) == NULL)
		goto out;
	if (tn != n || memcmp(b, t, n) != 0)
		warnx("preboot tpm: ESP stub not root's; nothing sealed: %s",
		    hook_run(root));
	else if (pcr4_of(pre4, b, n, d, out) != 0)
		warnx("preboot tpm: %s/" TPM_STUB ": not PE image", esp);
	else
		rc = 0;
	free(t);
out:
	free(b);
	if (rc != 0)
		return (-1);
	if (memcmp(d, app, SHA256_LEN) != 0)
		printf("preboot tpm: ESP's stub is not one that "
		    "booted: sealed to it\n");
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
	size_t	 n;
	int	 rc = -1;

	if ((b = stub_tree(root, &n)) == NULL)
		return (-1);
	if (pe_hash(b, n, d) != 0)
		warnx("preboot tpm: tree's stub: not PE image");
	else
		rc = stub_put(esp, b, n);
	free(b);
	return (rc);
}

/*
 * What the TPM seals, off root (the running box's: ""): the KEK, then
 * the two TOTP secrets when they are on (keys.h, "The TOTP codes").  Its
 * length in *len; 0, or -1 said.
 */
static int
sealed_read(const char *root, uint8_t sec[TPM_SEALED_LEN], size_t *len)
{
	char	 path[PATH_MAX];
	uint8_t	*b;
	size_t	 n;

	if ((size_t)snprintf(path, sizeof(path), "%s" TPM_KEK_DIR "/"
	    TPM_KEK_NAME, root) >= sizeof(path) ||
	    (b = provision_read(AT_FDCWD, path, "TPM key",
	    KEYS_KEK_LEN, TPM_SEALED_LEN, &n)) == NULL)
		return (-1);
	if (n != KEYS_KEK_LEN && n != TPM_SEALED_LEN) {
		warnx(TPM_KEK_DIR "/" TPM_KEK_NAME ": %zu "
		    "bytes", n);
		explicit_bzero(b, n);
		free(b);
		return (-1);
	}
	memcpy(sec, b, n);
	*len = n;
	explicit_bzero(b, n);
	free(b);
	return (0);
}

/* The KEK off the root: 0, or -1 said. */
static int
kek_read(uint8_t kek[KEYS_KEK_LEN])
{
	uint8_t	sec[TPM_SEALED_LEN];
	size_t	n;

	if (sealed_read("", sec, &n) != 0)
		return (-1);
	memcpy(kek, sec, KEYS_KEK_LEN);
	explicit_bzero(sec, sizeof(sec));
	return (0);
}

/*
 * sec (len bytes: the KEK, or it and the two TOTP secrets) as
 * root/TPM_KEK_DIR/TPM_KEK_NAME, root's, 0600: 0, or -1 said.
 */
static int
sealed_write(const char *root, const uint8_t *sec, size_t len)
{
	char	kdir[PATH_MAX];
	int	kfd = -1, rc = -1;

	if ((size_t)snprintf(kdir, sizeof(kdir), "%s" TPM_KEK_DIR, root) >=
	    sizeof(kdir))
		return (-1);
	if ((mkdir(kdir, 0700) != 0 && errno != EEXIST) ||
	    (kfd = open(kdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1 ||
	    provision_replace_at(kfd, TPM_KEK_NAME, sec, len, NULL) != 0)
		warn("%s/" TPM_KEK_NAME, kdir);
	else
		rc = 0;
	if (kfd != -1)
		close(kfd);
	return (rc);
}

int
preboot_tpm_kek(uint8_t *kek)
{
	return (kek_read(kek));
}

/* Each kernel's sealed file as seal_kernels found it, for seals_back. */
struct seals {
	int	n;
	char	ver[SEALS_MAX][NAME_MAX + 1];
	uint8_t	file[SEALS_MAX][TPM2_SEALED_MAX];
	size_t	len[SEALS_MAX];		/* 0: none was there */
};

/*
 * vfd's sealed file, ver's, into was before it is replaced: 0, or -1
 * said.
 */
static int
seals_keep(struct seals *was, int vfd, const char *ver)
{
	struct stat	 sb;
	uint8_t		*b;
	size_t		 n = 0;
	int		 i = was->n;

	if (i == SEALS_MAX || strlcpy(was->ver[i], ver,
	    sizeof(was->ver[i])) >= sizeof(was->ver[i])) {
		warnx("preboot tpm: %s: not kept", ver);
		return (-1);
	}
	if (fstatat(vfd, KEYS_BYOL_TPM_FILE, &sb, AT_SYMLINK_NOFOLLOW) ==
	    0) {
		if ((b = provision_read(vfd, KEYS_BYOL_TPM_FILE,
		    KEYS_BYOL_TPM_FILE, 1, TPM2_SEALED_MAX, &n)) == NULL)
			return (-1);
		memcpy(was->file[i], b, n);
		free(b);
	} else if (errno != ENOENT) {
		warn("preboot tpm: %s/%s", ver, KEYS_BYOL_TPM_FILE);
		return (-1);
	}
	was->len[i] = n;
	was->n++;
	return (0);
}

/* The sealed files in was put back, or taken out: 0, or -1 said. */
static int
seals_back(const char *esp, const struct seals *was)
{
	int	dirfd, vfd, i, rc = 0;

	if (was->n == 0)
		return (0);
	if ((dirfd = preboot_byol_dir(esp, 0)) == -1)
		return (-1);
	for (i = 0; i < was->n; i++) {
		if ((vfd = openat(dirfd, was->ver[i], O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC)) == -1 || (was->len[i] > 0 ?
		    provision_replace_at(vfd, KEYS_BYOL_TPM_FILE, was->file[i],
		    was->len[i], NULL) : unlinkat(vfd, KEYS_BYOL_TPM_FILE,
		    0)) != 0) {
			warn("preboot tpm: %s/%s", was->ver[i],
			    KEYS_BYOL_TPM_FILE);
			rc = -1;
		}
		if (vfd != -1)
			close(vfd);
	}
	close(dirfd);
	return (rc);
}

/*
 * Whether ver's ESP kernel and initrd, digests file (pcr8's), are the
 * ones the kernel hook made from root: its sums file there, as
 * sha256sum wrote it.  1, or 0 said.
 */
static int
esp_made(const char *root, const char *ver,
    const uint8_t file[2][SHA256_LEN])
{
	char	 path[PATH_MAX], hex[2][SHA256_HEX];
	char	 want[2 * SHA256_HEX + sizeof("  vmlinuz\n  initrd\n")];
	uint8_t	*b = NULL;
	size_t	 n;
	int	 len, ok;

	sha256_tohex(file[0], hex[0]);
	sha256_tohex(file[1], hex[1]);
	len = snprintf(want, sizeof(want), "%s  vmlinuz\n%s  initrd\n",
	    hex[0], hex[1]);
	if ((size_t)snprintf(path, sizeof(path), "%s" INSTALL_BYOL_ESP_SUMS
	    "/%s", root, ver) < sizeof(path))
		b = provision_read(AT_FDCWD, path, path, 1, sizeof(want), &n);
	ok = b != NULL && n == (size_t)len && memcmp(b, want, n) == 0;
	free(b);
	if (!ok)
		warnx("preboot tpm: %s: ESP kernel or initrd not root's; "
		    "not sealed: %s", ver, hook_run(root));
	return (ok);
}

/*
 * The ESP's command line root's, as the kernel hook copies it: 0, or -1
 * said.
 */
static int
cmdline_made(const char *root, const uint8_t *cmd, size_t cmd_len)
{
	char	 path[PATH_MAX];
	uint8_t	*b;
	size_t	 n;
	int	 ok;

	if ((size_t)snprintf(path, sizeof(path), "%s/etc/kernel/cmdline",
	    root) >= sizeof(path) || (b = provision_read(AT_FDCWD, path,
	    path, 0, 4096, &n)) == NULL)
		return (-1);
	ok = n == cmd_len && memcmp(b, cmd, n) == 0;
	free(b);
	if (!ok)
		warnx("preboot tpm: ESP cmdline not root's; nothing sealed: %s",
		    hook_run(root));
	return (ok ? 0 : -1);
}

/*
 * The TPM opened at *tfd into t, and off the event log, which must
 * replay to the TPM's PCR 4 and 7: this boot's PCR 4 before its stub
 * (pre4), its stub's digest (app), and PCR 7 as a loader sees it (pcr7).
 * 0, or -1 said after who, *tfd the caller's to close when not -1.
 */
static int
seal_start(const char *who, struct tpm2 *t, int *tfd,
    uint8_t pre4[TPM2_DIGEST_LEN], uint8_t app[TPM2_DIGEST_LEN],
    uint8_t pcr7[TPM2_DIGEST_LEN])
{
	static uint8_t	 full[TPM2_PCRS][TPM2_DIGEST_LEN];
	static uint8_t	 cut[TPM2_PCRS][TPM2_DIGEST_LEN];
	static uint8_t	 now[TPM2_PCRS][TPM2_DIGEST_LEN];
	uint8_t		*log;
	size_t		 len;
	int		 rc = -1;

	if ((log = evlog_read(who, &len)) == NULL)
		return (-1);
	if (evlog_replay(who, log, len, full, cut, pre4, app) != 0)
		goto out;
	if ((*tfd = open(TPM_DEV, O_RDWR | O_CLOEXEC)) == -1) {
		warn("%s: %s", who, TPM_DEV);
		goto out;
	}
	tpm2_init(t, xfer, tfd, keys_random);
	if (tpm2_pcr_read(t, (1U << 4) | (1U << 7), now) != 0) {
		warnx("%s: PCRs not read (rc 0x%x)", who, t->rc);
		goto out;
	}
	if (memcmp(now[4], full[4], TPM2_DIGEST_LEN) != 0 ||
	    memcmp(now[7], full[7], TPM2_DIGEST_LEN) != 0) {
		warnx("%s: event log does not replay to TPM's PCR "
		    "4 and 7: nothing sealed", who);
		goto out;
	}
	memcpy(pcr7, cut[7], TPM2_DIGEST_LEN);
	rc = 0;
out:
	free(log);
	return (rc);
}

/*
 * sec (slen bytes: the KEK, and the two TOTP secrets after it when they
 * are on) sealed for each listed kernel into <ver>/KEYS_BYOL_TPM_FILE,
 * each file it replaces kept in was when not NULL.  Only what root ("" the
 * running box's) made is sealed to: the ESP's stub its tree's (pcr4),
 * its command line root's, each kernel's and initrd's digests its sums
 * (INSTALL_BYOL_ESP_SUMS); a kernel that is not is said and left.  0
 * when one sealed and each one not refused did, -1 said.
 */
static int
seal_kernels(const char *esp, const char *root, const uint8_t *sec,
    size_t slen, struct seals *was)
{
	static uint8_t		 vals[TPM2_PCRS][TPM2_DIGEST_LEN];
	static struct tpm2	 t;
	uint8_t			 pre4[TPM2_DIGEST_LEN], app[TPM2_DIGEST_LEN];
	struct tpm2_sealed	 s;
	uint8_t			 file[TPM2_SEALED_MAX];
	uint8_t			 made[2][SHA256_LEN];
	uint8_t			*list = NULL, *cmd = NULL;
	char			 path[PATH_MAX], *ver, *nl;
	size_t			 list_len, cmd_len, flen;
	int			 dirfd = -1, tfd = -1, vfd, rc = -1, sealed = 0;
	int			 bad;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    seal_start("preboot tpm", &t, &tfd, pre4, app, vals[7]) != 0 ||
	    pcr4(esp, root, pre4, app, vals[4]) != 0)
		goto out;

	if ((list = provision_read(dirfd, "kernels", "kernels", 1, 4096,
	    &list_len)) == NULL || (cmd = provision_read(dirfd, "cmdline",
	    "command line", 0, 4096, &cmd_len)) == NULL ||
	    cmdline_made(root, cmd, cmd_len) != 0)
		goto out;
	rc = 0;
	for (ver = (char *)list; ver != NULL; ver = nl) {
		if ((nl = strchr(ver, '\n')) != NULL)
			*nl++ = '\0';
		ver[strcspn(ver, "\r")] = '\0';
		if (*ver == '\0' || *ver == '.' || strchr(ver, '/') != NULL)
			continue;
		if ((bad = pcr8(dirfd, ver, cmd, cmd_len, made,
		    vals[KEYS_TPM_PCR])) == 0 && !esp_made(root, ver, made))
			continue;
		if (bad || tpm2_seal(&t, KEYS_BYOL_TPM_PCRS, vals, sec,
		    slen, &s) != 0 || tpm2_sealed_encode(&s, file,
		    sizeof(file), &flen) != 0) {
			warnx("preboot tpm: %s: not sealed (rc 0x%x)", ver,
			    t.rc);
			rc = -1;
			continue;
		}
		if ((vfd = openat(dirfd, ver, O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC)) == -1 ||
		    (was != NULL && seals_keep(was, vfd, ver) != 0) ||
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
	explicit_bzero(&t, sizeof(t));
	free(list);
	free(cmd);
	if (tfd != -1)
		close(tfd);
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

/*
 * What root's key file holds (the running box's: ""; under the stick, the
 * root update opened), sealed for each kernel: seal_kernels.
 */
static int
tpm_seal(const char *esp, const char *root)
{
	uint8_t	sec[TPM_SEALED_LEN];
	size_t	len;
	int	rc;

	if (sealed_read(root, sec, &len) != 0)
		return (-1);
	rc = seal_kernels(esp, root, sec, len, NULL);
	explicit_bzero(sec, sizeof(sec));
	return (rc);
}

int
tpm_totp_sealed(const uint8_t *stub, size_t stublen, const uint8_t *sec,
    uint8_t *file, size_t *flen)
{
	static uint8_t		vals[TPM2_PCRS][TPM2_DIGEST_LEN];
	static struct tpm2	t;
	struct tpm2_sealed	s;
	uint8_t			pre4[TPM2_DIGEST_LEN], app[TPM2_DIGEST_LEN];
	uint8_t			d[SHA256_LEN];
	int			tfd = -1, rc = -1;

	memset(vals, 0, sizeof(vals));
	if (seal_start("totp", &t, &tfd, pre4, app, vals[7]) != 0)
		goto out;
	if (pcr4_of(pre4, stub, stublen, d, vals[4]) != 0) {
		warnx("totp: loader not PE image; nothing sealed");
		goto out;
	}
	if (tpm2_seal(&t, KEYS_TOTP_BOX_PCRS, vals, sec, KEYS_TOTP_BOX_LEN,
	    &s) != 0 || tpm2_sealed_encode(&s, file, TPM2_SEALED_MAX,
	    flen) != 0) {
		warnx("totp: not sealed (rc 0x%x)", t.rc);
		goto out;
	}
	rc = 0;
out:
	explicit_bzero(&t, sizeof(t));
	if (tfd != -1)
		close(tfd);
	return (rc);
}

static int
wrap_write(int dirfd, const struct keys_wrap *kw)
{
	uint8_t	wrap[KEYS_WRAP_WIRE_LEN];
	size_t	n;

	if ((n = keys_serialize(kw, wrap, sizeof(wrap))) == 0 ||
	    provision_replace_at(dirfd, PROVISION_WRAP_NAME, wrap, n,
	    NULL) != 0) {
		warnx("keys.wrap: not written");
		return (-1);
	}
	return (0);
}

/* The first slot of type's index, or -1. */
static int
slot_of(const struct keys_wrap *kw, uint8_t type)
{
	unsigned int	i;

	for (i = 0; i < kw->nslots && i < KEYS_MAX_SLOTS; i++)
		if (kw->slot[i].type == type)
			return ((int)i);
	return (-1);
}

/* Every slot of type out of kw. */
static void
slots_del(struct keys_wrap *kw, uint8_t type)
{
	int	i;

	while ((i = slot_of(kw, type)) >= 0)
		(void)keys_slot_del(kw, (unsigned int)i);
}

int
preboot_tpm_mode(int dirfd)
{
	struct keys_wrap	kw;
	int			mode;

	if (provision_wrap_read(dirfd, "byol", &kw) != 0)
		return (-1);
	mode = slot_of(&kw, KEYS_SLOT_TPM_PASSWORD) >= 0 ? PREBOOT_TPM_D :
	    slot_of(&kw, KEYS_SLOT_TPM) >= 0 ? PREBOOT_TPM_B : PREBOOT_TPM_A;
	explicit_bzero(&kw, sizeof(kw));
	return (mode);
}

/*
 * A secret asked as prompt by asker (ask_secret; ask_shown, a recovery
 * phrase, shown) until take(secret, arg) takes it (0), the secret wiped
 * after each: a miss (1) said as wrong and asked again.  An empty answer
 * stops.  0, or -1: stopped (empty, Ctrl-C, Ctrl-D) or take failed
 * (said).
 */
static int
ask_until(char *(*asker)(const char *), const char *prompt,
    const char *wrong, int (*take)(const char *, void *), void *arg)
{
	char	*s;
	int	 r;

	for (;;) {
		if ((s = asker(prompt)) == NULL || *s == '\0') {
			secret_free(s);
			return (-1);
		}
		r = take(s, arg);
		secret_free(s);
		if (r != 1)
			return (r == 0 ? 0 : -1);
		fflush(stdout);
		fprintf(stderr, "%s\n", wrong);
	}
}

/* What rescue_takes opens with a password: kw's master into master. */
struct rescue {
	const struct keys_wrap	*kw;
	uint8_t			*master;
};

/* ask_until's take: pass opens the rescue slot (struct rescue). */
static int
rescue_takes(const char *pass, void *arg)
{
	struct rescue	*r = arg;

	return (keys_unwrap(r->kw, KEYS_RESCUE_USER, pass, r->master) < 0);
}

/*
 * The box's password asked until it opens kw's rescue slot, the one
 * password whoever the login is, the master into master.  0, or -1.
 */
static int
ask_rescue(const struct keys_wrap *kw, uint8_t master[KEYS_MASTER_LEN])
{
	struct rescue	r = { kw, master };

	return (ask_until(ask_secret, "Password? (will not echo, empty to "
	    "stop)", "Wrong password, try again.", rescue_takes, &r));
}

/* D's refusal of on and off: 1 said when D is on, else 0. */
static int
d_refused(const struct keys_wrap *kw, const char *what)
{
	if (slot_of(kw, KEYS_SLOT_TPM_PASSWORD) < 0)
		return (0);
	warnx("preboot tpm: TPM and password are on: swmtool "
	    "preboot tpm password off, then tpm %s", what);
	return (1);
}

static int
tpm_on(const char *esp, const char *root, int seal)
{
	struct keys_wrap kw;
	uint8_t		 master[KEYS_MASTER_LEN], kek[KEYS_KEK_LEN];
	int		 dirfd = -1, rc = -1;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot tpm", &kw) != 0 ||
	    d_refused(&kw, "on"))
		goto out;
	if (slot_of(&kw, KEYS_SLOT_TPM) >= 0) {
		printf("preboot tpm: TPM slot is there already%s\n",
		    seal ? "; sealing again" : "");
		rc = seal ? tpm_seal(esp, "") : 0;
		goto out;
	}
	if (seal && access(TPM_DEV, R_OK | W_OK) != 0) {
		warn("preboot tpm: %s", TPM_DEV);
		goto out;
	}
	if (ask_rescue(&kw, master) != 0)
		goto out;
	if (keys_random(kek, sizeof(kek)) != 0 ||
	    keys_slot_add_tpm(&kw, master, kek) < 0) {
		warnx("preboot tpm: TPM slot not made");
		goto out;
	}
	/* The KEK first: a keys.wrap with a slot no KEK opens seals nothing. */
	if (sealed_write(root, kek, KEYS_KEK_LEN) != 0 ||
	    stub_lay(esp, root) != 0 ||
	    wrap_write(dirfd, &kw) != 0)
		goto out;
	printf("preboot tpm: TPM slot is in keys.wrap; password "
	    "slots stay\n");
	rc = seal ? tpm_seal(esp, "") : 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&kw, sizeof(kw));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

/*
 * Every kernel's sealed file out of dirfd (KEYS_BYOL_DIR).  0, or -1
 * said: the directory not read, or a file that stays.
 */
static int
seals_rm(int dirfd)
{
	struct dirent	*de;
	DIR		*d;
	char		 path[PATH_MAX];
	int		 fd, rc = 0;

	if ((fd = dup(dirfd)) == -1 || (d = fdopendir(fd)) == NULL) {
		warn(KEYS_BYOL_DIR);
		if (fd != -1)
			close(fd);
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || (size_t)snprintf(path,
		    sizeof(path), "%s/" KEYS_BYOL_TPM_FILE, de->d_name) >=
		    sizeof(path))
			continue;
		if (unlinkat(dirfd, path, 0) != 0 && errno != ENOENT &&
		    errno != ENOTDIR) {
			warn("%s", path);
			rc = -1;
		}
	}
	closedir(d);
	return (rc);
}

/* The running root's key file out: 0, or -1 said. */
static int
kek_rm(void)
{
	if (unlink(TPM_KEK_DIR "/" TPM_KEK_NAME) != 0 && errno != ENOENT) {
		warn("preboot tpm: " TPM_KEK_DIR "/" TPM_KEK_NAME);
		return (-1);
	}
	return (0);
}

static int
tpm_off(const char *esp)
{
	struct keys_wrap kw;
	uint8_t		 master[KEYS_MASTER_LEN];
	int		 dirfd = -1, i, rc = -1;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot tpm", &kw) != 0 ||
	    d_refused(&kw, "off"))
		goto out;
	/* The password, as on asks it: nothing turns off without it. */
	if (ask_rescue(&kw, master) != 0)
		goto out;
	/* The slot first: after it the TPM opens nothing. */
	if ((i = slot_of(&kw, KEYS_SLOT_TPM)) >= 0 &&
	    (keys_slot_del(&kw, (unsigned)i) !=
	    0 || wrap_write(dirfd, &kw) != 0))
		goto out;
	if (seals_rm(dirfd) != 0 || kek_rm() != 0)
		goto out;
	printf("preboot tpm: off; boot password required\n");
	rc = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(&kw, sizeof(kw));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

/*
 * D's recovery phrase of master shown, what it is for after it, and
 * with again how to see it again.  0, or -1 said.
 */
static int
phrase_show(const uint8_t master[KEYS_MASTER_LEN], int again)
{
	if (upgrade_phrase_say(master, KEYS_PHRASE_WORDS, "\nRecovery "
	    "phrase.  Write it on paper and keep it safe.\n") != 0)
		return (-1);
	printf("\nIf the box will not start, start it from the install "
	    "stick\nand type swmtool recover: it asks for this phrase.\n%s\n",
	    again ? "To see it again: swmtool preboot tpm phrase\n" : "");
	fflush(stdout);
	return (0);
}

/* The phrase shown and typed back (phrase_back): its master and words. */
struct phrase {
	const uint8_t	*master;
	const char	*words;
};

/*
 * ask_until's take: got the phrase's words; a miss shows the phrase
 * again, as ask_shown cleared the screen when it read got.
 */
static int
phrase_back(const char *got, void *arg)
{
	const struct phrase	*ph = arg;
	char			 back[KEYS_PHRASE_MAX];
	int			 bad, r;

	r = keys_phrase_canon(got, back, &bad) == 0 &&
	    strcmp(back, ph->words) == 0 ? 0 : 1;
	explicit_bzero(back, sizeof(back));
	if (r == 1 && phrase_show(ph->master, 1) != 0)
		return (-1);
	return (r);
}

/*
 * The recovery phrase of master, its words as keys_phrase_words writes
 * them, into words; shown and typed back when show.  0, or -1 said.
 */
static int
phrase_of(const uint8_t master[KEYS_MASTER_LEN], int show,
    char words[KEYS_PHRASE_MAX])
{
	struct phrase	ph = { master, words };
	uint8_t		key[KEYS_PHRASE_KEY_LEN];

	keys_phrase_key(master, key);
	keys_phrase_words(key, words);
	explicit_bzero(key, sizeof(key));
	if (!show)
		return (0);
	if (phrase_show(master, 1) != 0)
		return (-1);
	return (ask_until(ask_shown, "Recovery phrase? (again, empty to stop)",
	    "Wrong phrase, try again.", phrase_back, &ph));
}

/*
 * dev's keyslots against their roles (install.h, INSTALL_*_KEYSLOT), for
 * a pending D's clean-up (who: "pending", "recover"): 1 when keyslot 0 is
 * a password's (argon2) and keyslot 1 holds a key, the disk key: 0 may
 * go; 0 when keyslot 0 is empty; -1 said, nothing to kill: keyslots not
 * read, a password keyslot at another number (the TPM does not guard
 * it), or keyslot 0 or 1 not what its role says.
 */
static int
pending_slot(const char *dev, const char *who)
{
	int	kind[PREBOOT_KEYSLOTS], i, bad = 0;

	if (preboot_keyslots(dev, kind) != 0) {
		warnx("%s: keyslots not read", who);
		return (-1);
	}
	for (i = 1; i < PREBOOT_KEYSLOTS; i++)
		if (kind[i] == 2) {
			warnx("%s: keyslot %d password, not guarded by TPM: "
			    "cryptsetup luksKillSlot %s %d", who, i, dev, i);
			bad = 1;
		}
	if (bad)
		return (-1);
	if (kind[0] == 0)
		return (0);
	if (kind[0] != 2) {
		warnx("%s: keyslot 0 key, not password; left", who);
		return (-1);
	}
	if (kind[1] == 0) {
		warnx("%s: keyslot 1 empty, disk key elsewhere; keyslot 0 left",
		    who);
		return (-1);
	}
	return (1);
}

/*
 * pending_slot's keyslot 0 killed when it may go: 0 when none is left,
 * or -1 said.
 */
static int
password_keyslot_out(const char *dev, const char *who)
{
	const char *const kill[] = { "cryptsetup", "luksKillSlot",
	    "--batch-mode", dev, INSTALL_ROOT_KEYSLOT, NULL };
	int		 k;

	if ((k = pending_slot(dev, who)) <= 0)
		return (k);
	return (run_tool("password keyslot out", kill, NULL) == 0 ? 0 : -1);
}

/*
 * The username and the password, asked until preboot_login opens the
 * master with them into master (tpm, the KEK: D's slots), the slots it
 * opened in idx when not NULL: a miss said and both asked again, an
 * empty username stops.  0; or -1, stopped (empty, Ctrl-C, Ctrl-D).
 */
static int
ask_login(const struct keys_wrap *kw, const uint8_t *tpm, char **user,
    char **pass, uint8_t master[KEYS_MASTER_LEN], int *idx)
{
	int	own[2];

	if (idx == NULL)
		idx = own;
	for (;;) {
		if ((*user = ask_line("Username? (empty to stop)", NULL)) ==
		    NULL || **user == '\0' ||
		    (*pass = ask_secret("Password? (will not echo)")) == NULL)
			return (-1);
		if (preboot_login(kw, tpm, *user, *pass, master, idx) == 0)
			return (0);
		secret_free(*user);
		secret_free(*pass);
		*user = *pass = NULL;
		fprintf(stderr, "Wrong username or password, try again.\n");
	}
}

/*
 * D (tpm_password's comment at the top): on the running box with root
 * NULL; the install's with root, the target's, and luks, its LUKS.
 */
static int
tpm_password(const char *esp, const char *root, const char *luks)
{
	struct keys_wrap kw;
	struct secret	 dk = { -1, NULL, 0, "" }, pk = { -1, NULL, 0, "" };
	struct secret	 ck = { -1, NULL, 0, "" };
	uint8_t		 master[KEYS_MASTER_LEN], kek[KEYS_KEK_LEN];
	uint8_t		 old[KEYS_KEK_LEN];
	uint8_t		 mark[KEYS_PHRASE_MARK_LEN];
	char		 words[KEYS_PHRASE_MAX], dev[PATH_MAX];
	char		*user = NULL, *pass = NULL;
	const char *const rm[] = { "cryptsetup", "luksRemoveKey",
	    "--batch-mode", "--key-file", pk.path, dev, NULL };
	int		 dirfd = -1, made = 0, from_b = 0, rc = -1;

	explicit_bzero(words, sizeof(words));
	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot tpm", &kw) != 0)
		goto out;
	if (slot_of(&kw, KEYS_SLOT_TPM_PASSWORD) >= 0) {
		printf("preboot tpm: TPM and password are on "
		    "already\n");
		rc = 0;
		goto out;
	}
	if (root == NULL && access(TPM_DEV, R_OK | W_OK) != 0) {
		warn("preboot tpm: %s", TPM_DEV);
		goto out;
	}
	if (root != NULL ? (size_t)snprintf(dev, sizeof(dev), "%s", luks) >=
	    sizeof(dev) : preboot_luks_dev(dev, sizeof(dev)) != 0)
		goto out;
	if (ask_login(&kw, NULL, &user, &pass, master, NULL) != 0 ||
	    phrase_of(master, root == NULL, words) != 0)
		goto out;

	/*
	 * A new KEK, always, then the stub and the seal: a TPM that does not
	 * seal, no more.  B's is never kept: a keys.wrap from B, put back,
	 * would open D's box by the TPM alone, with no password.  From B,
	 * B's KEK is kept aside and put back, sealed, if D is not reached.
	 * The install's: a new KEK under root, nothing sealed (ready's).
	 */
	if (root == NULL && slot_of(&kw, KEYS_SLOT_TPM) >= 0) {
		if (kek_read(old) != 0)
			goto out;
		from_b = 1;
	}
	if (keys_random(kek, sizeof(kek)) != 0 ||
	    sealed_write(root != NULL ? root : "", kek, KEYS_KEK_LEN) != 0)
		goto out;
	made = root == NULL;
	if (stub_lay(esp, root != NULL ? root : "") != 0 ||
	    (root == NULL && tpm_seal(esp, "") != 0)) {
		warnx("preboot tpm: not sealed; boot unchanged");
		goto out;
	}

	/*
	 * The root's LUKS: the phrase in, the password out.  The install's
	 * first boot opens with the password: seal takes it out.
	 */
	if (preboot_disk_key(dirfd, master, &dk) != 0) {
		warnx("preboot tpm: disk key does not open");
		goto out;
	}
	if (secret_open(&pk, (const uint8_t *)pass, strlen(pass)) != 0 ||
	    secret_open(&ck, (const uint8_t *)words, strlen(words)) != 0)
		goto out;
	if (preboot_slot_put(dev, INSTALL_PHRASE_KEYSLOT, &dk, &ck, 0) != 0)
		goto out;
	if (root == NULL && preboot_disk_takes(dev, NULL, &pk) &&
	    run_tool("password's keyslot out", rm, NULL) != 0)
		goto out;

	/*
	 * keys.wrap: D's slots in, B's TPM slot out, the password's out
	 * (the install's: at its first seal).
	 */
	if (keys_slot_add_tpm_password(&kw, master, kek, user, pass, 0) < 0 ||
	    keys_slot_add_tpm_password(&kw, master, kek, KEYS_RESCUE_USER, pass,
	    0) < 0 || keys_slot_add(&kw, KEYS_SLOT_RECOVERY_CODE, master,
	    KEYS_RECOVERY_USER, words, 0) < 0) {
		warnx("preboot tpm: D's slots not made");
		goto out;
	}
	if (root == NULL)
		slots_del(&kw, KEYS_SLOT_PASSWORD);
	slots_del(&kw, KEYS_SLOT_TPM);
	/*
	 * The install's: its first boot shows the phrase, once, the marker
	 * the master's and D's slots' (keys_phrase_mark).
	 */
	keys_phrase_mark(master, &kw, mark);
	if (root != NULL && provision_replace_at(dirfd, KEYS_BYOL_PHRASE_FILE,
	    mark, sizeof(mark), NULL) != 0) {
		warnx("preboot tpm: phrase marker not written");
		goto out;
	}
	if (wrap_write(dirfd, &kw) != 0) {
		warnx("preboot tpm: disk takes recovery phrase, not "
		    "password; boot password: run swmtool "
		    "preboot tpm password again");
		goto out;
	}
	made = 0;
	if (root == NULL)
		printf("preboot tpm: boot takes TPM and password; "
		    "recovery phrase in keys.wrap and keyslot "
		    INSTALL_PHRASE_KEYSLOT "\n");
	else
		printf("preboot tpm: TPM and password from first "
		    "boot's seal; recovery phrase in keys.wrap and keyslot "
		    INSTALL_PHRASE_KEYSLOT "\n");
	rc = 0;
out:
	if (made && from_b && sealed_write("", old, KEYS_KEK_LEN) != 0)
		warnx("tpm password: B's key not put back; boot asks "
		    "password: run swmtool preboot tpm password again");
	else if (made && from_b && tpm_seal(esp, "") != 0)
		warnx("tpm password: B's key not sealed; boot asks "
		    "password: run swmtool preboot tpm seal");
	else if (made && !from_b)
		(void)kek_rm();
	explicit_bzero(old, sizeof(old));
	secret_close(&dk);
	secret_close(&pk);
	secret_close(&ck);
	secret_free(user);
	secret_free(pass);
	explicit_bzero(words, sizeof(words));
	explicit_bzero(master, sizeof(master));
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&kw, sizeof(kw));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

static int
tpm_password_off(const char *esp)
{
	struct keys_wrap kw;
	struct secret	 dk = { -1, NULL, 0, "" }, pk = { -1, NULL, 0, "" };
	uint8_t		 master[KEYS_MASTER_LEN], kek[KEYS_KEK_LEN];
	char		 dev[PATH_MAX];
	char		*user = NULL, *pass = NULL;
	const char *const kill[] = { "cryptsetup", "luksKillSlot",
	    "--batch-mode", "--key-file", dk.path, dev, INSTALL_PHRASE_KEYSLOT,
	    NULL };
	int		 dirfd = -1, rc = -1;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot tpm", &kw) != 0)
		goto out;
	if (slot_of(&kw, KEYS_SLOT_TPM_PASSWORD) < 0) {
		printf("preboot tpm: TPM and password are not on\n");
		rc = 0;
		goto out;
	}
	if (preboot_luks_dev(dev, sizeof(dev)) != 0 || kek_read(kek) != 0 ||
	    ask_login(&kw, kek, &user, &pass, master, NULL) != 0)
		goto out;

	/* The root's LUKS: the password back. */
	if (preboot_disk_key(dirfd, master, &dk) != 0) {
		warnx("preboot tpm: disk key does not open");
		goto out;
	}
	if (secret_open(&pk, (const uint8_t *)pass, strlen(pass)) != 0)
		goto out;
	if (!preboot_disk_takes(dev, NULL, &pk) &&
	    preboot_slot_put(dev, INSTALL_ROOT_KEYSLOT, &dk, &pk, 1) != 0)
		goto out;

	/*
	 * keys.wrap: B's slots in, D's out; then the phrase's keyslot.  An
	 * install's D its first seal did not finish has the password slots
	 * still: made again, not twice.
	 */
	slots_del(&kw, KEYS_SLOT_PASSWORD);
	if (keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master, user, pass, 0) <
	    0 || keys_slot_add(&kw, KEYS_SLOT_PASSWORD, master,
	    KEYS_RESCUE_USER, pass, 0) < 0 ||
	    keys_slot_add_tpm(&kw, master, kek) < 0) {
		warnx("preboot tpm: B's slots not made");
		goto out;
	}
	slots_del(&kw, KEYS_SLOT_TPM_PASSWORD);
	slots_del(&kw, KEYS_SLOT_RECOVERY_CODE);
	if (wrap_write(dirfd, &kw) != 0) {
		warnx("preboot tpm: disk takes password, boot "
		    "TPM and password: run swmtool preboot tpm password "
		    "off again");
		goto out;
	}
	if (run_tool("recovery phrase's keyslot out", kill, NULL) != 0)
		warnx("preboot tpm: recovery phrase still opens disk");
	/*
	 * B shows no code: the key file the KEK alone, last, so the next
	 * reseal seals no secret.  B's stub ignores them in a sealed file
	 * meanwhile, and one not written changes nothing but that.
	 */
	if (sealed_write("", kek, KEYS_KEK_LEN) != 0)
		warnx("totp: key file not written; codes stay sealed, unused "
		    "in B");
	printf("preboot tpm: boot takes TPM alone; password "
	    "fallback\n");
	rc = 0;
out:
	secret_close(&dk);
	secret_close(&pk);
	secret_free(user);
	secret_free(pass);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&kw, sizeof(kw));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

static int
tpm_phrase(const char *esp)
{
	struct keys_wrap kw;
	uint8_t		 master[KEYS_MASTER_LEN], kek[KEYS_KEK_LEN];
	char		*user = NULL, *pass = NULL;
	int		 dirfd = -1, rc = -1;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot tpm", &kw) != 0)
		goto out;
	if (slot_of(&kw, KEYS_SLOT_RECOVERY_CODE) < 0) {
		warnx("preboot tpm: TPM and password are not on: no "
		    "recovery phrase");
		goto out;
	}
	if (kek_read(kek) != 0 || ask_login(&kw, kek, &user, &pass,
	    master, NULL) != 0)
		goto out;
	rc = phrase_show(master, 0);
out:
	secret_free(user);
	secret_free(pass);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(kek, sizeof(kek));
	explicit_bzero(&kw, sizeof(kw));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

int
rtc_off(void)
{
	FILE		*f;
	long long	 rtc, d;
	int		 got;

	if ((f = fopen("/sys/class/rtc/rtc0/since_epoch", "re")) == NULL)
		return (0);
	got = fscanf(f, "%lld", &rtc);
	(void)fclose(f);
	if (got != 1)
		return (0);
	d = rtc - (long long)time(NULL);
	if (d > -TOTP_RTC_SKEW && d < TOTP_RTC_SKEW)
		return (0);
	warnx("totp: RTC off by %lld s; hwclock --systohc --utc; nothing "
	    "changed", d);
	return (1);
}

/*
 * The otpauth URI a phone takes (the Key Uri Format every app reads): the
 * label scrotwmos:<what>-<host>, the host percent-encoded but for
 * letters, digits and "-._~".
 */
#define TOTP_URI	"otpauth://totp/scrotwmos:-?secret=&issuer=scrotwmos"
#define TOTP_WHAT_MAX	16	/* a name: "loader", "dom0-login" */
#define TOTP_URI_MAX	(sizeof(TOTP_URI) + TOTP_WHAT_MAX + \
			    3 * HOST_NAME_MAX + KEYS_TOTP_B32_LEN)
/* 0, or -1 when what is longer than TOTP_WHAT_MAX. */
static int
uri_of(char *out, size_t cap, const char *what, const char *host,
    const char *b32)
{
	static const char	hex[] = "0123456789ABCDEF";
	char			enc[3 * HOST_NAME_MAX + 1];
	size_t			n = 0;

	for (; *host != '\0' && n + 3 < sizeof(enc); host++) {
		if ((*host >= 'a' && *host <= 'z') ||
		    (*host >= 'A' && *host <= 'Z') ||
		    (*host >= '0' && *host <= '9') || strchr("-._~", *host)) {
			enc[n++] = *host;
			continue;
		}
		enc[n++] = '%';
		enc[n++] = hex[(unsigned char)*host >> 4];
		enc[n++] = hex[*host & 0xf];
	}
	enc[n] = '\0';
	if (strlen(what) > TOTP_WHAT_MAX)
		return (-1);
	(void)snprintf(out, cap, "otpauth://totp/scrotwmos:%s-%s?secret=%s&"
	    "issuer=scrotwmos", what, enc, b32);
	explicit_bzero(enc, sizeof(enc));
	return (0);
}

/*
 * uri's QR code by TOTP_QRENCODE on tty, the terminal: the URI on its
 * stdin, never its argv; no shell.  0, or -1: no qrencode, or it failed.
 */
static int
qr_show(int tty, const char *uri)
{
	pid_t	pid;
	int	p[2], st, bad;

	if (access(TOTP_QRENCODE, X_OK) != 0 || pipe2(p, O_CLOEXEC) != 0)
		return (-1);
	if ((pid = fork()) == -1) {
		(void)close(p[0]);
		(void)close(p[1]);
		return (-1);
	}
	if (pid == 0) {
		if (dup2(p[0], STDIN_FILENO) == -1 ||
		    dup2(tty, STDOUT_FILENO) == -1)
			_exit(127);
		execl(TOTP_QRENCODE, TOTP_QRENCODE, "-t", "ANSIUTF8",
		    (char *)NULL);
		_exit(127);
	}
	(void)close(p[0]);
	bad = write_exact(p[1], uri, strlen(uri), NULL) != 0;
	(void)close(p[1]);
	while (waitpid(pid, &st, 0) == -1)
		if (errno != EINTR)
			return (-1);
	return (bad || !WIFEXITED(st) || WEXITSTATUS(st) != 0 ? -1 : 0);
}

/*
 * One secret for a phone, what names it ("loader", "login"): its letters
 * in fours, its otpauth URI, and its QR code by TOTP_QRENCODE (byol's
 * base, fill.c; the stick's, MEDIA_PKGS).  A qrencode that stops before
 * it read the URI is a SIGPIPE, ignored and said.  The secret and the
 * QR go to the terminal alone (tty_open), never stdout: on the stick's
 * update stdout is a pipe to its log.  The secret goes out whole
 * (write_exact), and to qrencode by a pipe (qr_show): no stdio buffer
 * keeps it.
 * 0, or -1 said.
 */
static int
totp_enroll(const char *what, const char *host,
    const uint8_t sec[KEYS_TOTP_LEN])
{
	struct sigaction ign = { .sa_handler = SIG_IGN }, pipe_was;
	char		 b32[KEYS_TOTP_B32_LEN + 1], uri[TOTP_URI_MAX];
	char		 out[2 * TOTP_URI_MAX];
	char		 fours[KEYS_TOTP_B32_LEN / 4 * 5 + 1];
	size_t		 n;
	int		 i, m, rc = -1, tty;

	if ((tty = tty_open()) < 0) {
		warnx("phone code %s: no terminal; its secret not shown", what);
		return (-1);
	}
	(void)keys_totp_b32(sec, b32);
	if (uri_of(uri, sizeof(uri), what, host, b32) != 0) {
		warnx("phone code %s: name too long", what);
		goto out;
	}
	/* The letters in fours, a space before each. */
	for (i = 0, n = 0; i < KEYS_TOTP_B32_LEN; i += 4, n += 5) {
		fours[n] = ' ';
		memcpy(fours + n + 1, b32 + i, 4);
	}
	fours[n] = '\0';
	m = snprintf(out, sizeof(out), "%s secret:%s\n%s uri: %s\n", what,
	    fours, what, uri);
	fflush(stdout);
	if (m < 0 || (size_t)m >= sizeof(out) ||
	    write_exact(tty, out, (size_t)m, NULL) != 0) {
		warnx("phone code %s: its secret not shown", what);
		goto out;
	}
	(void)sigaction(SIGPIPE, &ign, &pipe_was);
	if (qr_show(tty, uri) != 0)
		warnx("no QR code: xbps-install qrencode");
	(void)sigaction(SIGPIPE, &pipe_was, NULL);
	rc = 0;
out:
	(void)close(tty);
	explicit_bzero(fours, sizeof(fours));
	explicit_bzero(out, sizeof(out));
	explicit_bzero(b32, sizeof(b32));
	explicit_bzero(uri, sizeof(uri));
	return (rc);
}

/*
 * The phone's code for sec, asked as prompt and checked the moment it
 * is typed, up to TOTP_TRIES tries: a code that went stale while another
 * was typed is asked again, not refused.  1 when one was the phone's.
 */
static int
totp_asked(const char *prompt, const uint8_t sec[KEYS_TOTP_LEN])
{
	char	*code;
	int	 i, ok = 0;

	for (i = 0; i < TOTP_TRIES && !ok; i++) {
		if ((code = ask_line(prompt, NULL)) == NULL)
			break;
		ok = keys_totp_check(sec, code, (uint64_t)time(NULL));
		free(code);
		if (!ok && i + 1 < TOTP_TRIES)
			warnx("wrong code; type the phone's code again");
	}
	return (ok);
}

/*
 * The two secrets at sec, the loader's then the login's, named loader and
 * login, one at a time: shown for a phone (totp_enroll), its code typed
 * back (totp_asked), and the screen and its scrollback cleared, typed
 * right or not, so no QR code scrolls off before it is scanned.  0, or
 * -1 said.
 */
int
totp_phone(const char *loader, const char *login, const uint8_t *sec)
{
	const char	*what[] = { loader, login };
	static const char *const ask[] = { "Boot code from the phone?",
	    "Login code from the phone?" };
	char	host[HOST_NAME_MAX + 1];
	int	ok, shown, i;

	if (gethostname(host, sizeof(host)) != 0)
		host[0] = '\0';
	host[sizeof(host) - 1] = '\0';
	for (i = 0, ok = 1, shown = 1; ok && i < 2; i++) {
		if (totp_enroll(what[i], host, sec + i * KEYS_TOTP_LEN) != 0)
			ok = shown = 0;
		else
			ok = totp_asked(ask[i], sec + i * KEYS_TOTP_LEN);
		screen_clear();
	}
	if (!ok) {
		/* totp_enroll said why it showed nothing. */
		warnx("phone codes: %snothing changed", shown ? "wrong code; " :
		    "");
		return (-1);
	}
	return (0);
}

/* Every D slot out of kw but slots a and b. */
static void
d_slots_keep(struct keys_wrap *kw, int a, int b)
{
	int	i;

	for (i = (int)kw->nslots - 1; i >= 0; i--)
		if (kw->slot[i].type == KEYS_SLOT_TPM_PASSWORD && i != a &&
		    i != b)
			(void)keys_slot_del(kw, (unsigned int)i);
}

/*
 * D's slots and every kernel's seal moved to sec, slen bytes: a new KEK,
 * and the two TOTP secrets after it when they are on.  An old sealed
 * file put back (an ESP's copy) then opens nothing.  was: keys.wrap with
 * D's slots of the old KEK; both: was and the new KEK's; now: both with
 * the old's out.  The order, so a stop anywhere leaves a box that boots:
 *	1. keys.wrap both: the old seals open it, and the new.
 *	2. on: the tree's stub, the ESP's kept (one from before the codes
 *	   refuses the longer sealed file).  A stop here, with a stub that
 *	   changed, meets seals for the old one: the boot halts, and
 *	   swmtool recover on the install stick opens it.
 *	3. the key file: a reseal (hook, seal service) seals the new.
 *	4. every kernel sealed, each one's old sealed file kept.
 *	5. keys.wrap now.
 * A step that fails puts back what came before it: the seals, the key
 * file, the stub, then keys.wrap was.  A put back that fails stops
 * there, both KEKs open; totp off, run again, moves them.  0, or -1
 * said.
 */
static int
kek_move(const char *esp, int dirfd, const struct keys_wrap *was,
    const struct keys_wrap *both, const struct keys_wrap *now,
    const uint8_t *sec, size_t slen)
{
	static struct seals	 seals;
	uint8_t			 old[TPM_SEALED_LEN], *stub = NULL;
	size_t			 olen, stub_len = 0;
	int			 keyed = 0, rc = -1;

	seals.n = 0;
	if (sealed_read("", old, &olen) != 0 || wrap_write(dirfd, both) != 0)
		goto out;
	if (slen == TPM_SEALED_LEN &&
	    ((stub = stub_get(esp, &stub_len)) == NULL ||
	    stub_lay(esp, "") != 0))
		goto back;
	if (sealed_write("", sec, slen) != 0)
		goto back;
	keyed = 1;
	if (seal_kernels(esp, "", sec, slen, &seals) == 0 &&
	    wrap_write(dirfd, now) == 0) {
		rc = 0;
		goto out;
	}
back:
	if (seals_back(esp, &seals) != 0 ||
	    (keyed && sealed_write("", old, olen) != 0) ||
	    (stub != NULL && stub_put(esp, stub, stub_len) != 0) ||
	    wrap_write(dirfd, was) != 0)
		warnx("totp: put back failed; run totp off");
	else
		warnx("totp: put back; nothing changed");
out:
	free(stub);
	explicit_bzero(old, sizeof(old));
	explicit_bzero(&seals, sizeof(seals));
	return (rc);
}

/*
 * D's TOTP codes (keys.h, "The TOTP codes").  on: refused off a tty (the
 * secrets are shown) or with the RTC off; D's login asked, then a new
 * KEK and the two secrets, both shown and typed back (totp_phone), moved
 * in (kek_move).  off: D's login asked, then a new KEK alone moved in,
 * whatever the key file held.  Each a new KEK, so an old sealed file
 * opens nothing.  D only.
 */
int
preboot_tpm_totp(const char *esp, int on)
{
	struct keys_wrap kw, both, now;
	uint8_t		 old[TPM_SEALED_LEN], sec[TPM_SEALED_LEN];
	uint8_t		 master[KEYS_MASTER_LEN];
	char		*user = NULL, *pass = NULL;
	size_t		 olen, slen = on ? TPM_SEALED_LEN : KEYS_KEK_LEN;
	int		 dirfd = -1, idx[2], rc = -1;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "totp", &kw) != 0)
		goto out;
	if (slot_of(&kw, KEYS_SLOT_TPM_PASSWORD) < 0) {
		warnx("totp: needs tpm password first");
		goto out;
	}
	if (sealed_read("", old, &olen) != 0)
		goto out;
	if (on && olen == TPM_SEALED_LEN) {
		warnx("totp: on already");
		goto out;
	}
	if (on && !tty_ok()) {
		warnx("totp: no tty; nothing changed");
		goto out;
	}
	if ((on && rtc_off()) ||
	    ask_login(&kw, old, &user, &pass, master, idx) != 0)
		goto out;
	if (keys_random(sec, slen) != 0) {
		warnx("totp: no random bytes");
		goto out;
	}
	if (on && totp_phone("boot", "login", sec + KEYS_KEK_LEN) != 0)
		goto out;
	/* Slots a stopped run left out; the new KEK's beside the old's. */
	d_slots_keep(&kw, idx[0], idx[1]);
	both = kw;
	if (keys_slot_add_tpm_password(&both, master, sec, user, pass,
	    0) < 0 || keys_slot_add_tpm_password(&both, master, sec,
	    KEYS_RESCUE_USER, pass, 0) < 0) {
		warnx("totp: D's slots not made; nothing changed");
		goto out;
	}
	now = both;
	d_slots_keep(&now, (int)both.nslots - 2, (int)both.nslots - 1);
	if (kek_move(esp, dirfd, &kw, &both, &now, sec, slen) != 0)
		goto out;
	printf("totp: %s\n", on ? "on" : "off");
	rc = 0;
out:
	secret_free(user);
	secret_free(pass);
	explicit_bzero(master, sizeof(master));
	explicit_bzero(old, sizeof(old));
	explicit_bzero(sec, sizeof(sec));
	explicit_bzero(&kw, sizeof(kw));
	explicit_bzero(&both, sizeof(both));
	explicit_bzero(&now, sizeof(now));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

/*
 * A pending D (an install's, a recover's) after a seal, or a boot its
 * seal opened: its password slots out of keys.wrap, then a password's
 * keyslot 0 killed by the keyslot rule (install.h, pending_slot), and
 * the phrase marker out.  Run at each D boot (the seal service): a
 * keyslot an install's seal left goes then, and one the rule forbids is
 * said each boot.  0 when D has none left; -1 said.
 */
static int
tpm_pending(const char *esp)
{
	struct keys_wrap kw;
	char		 dev[PATH_MAX];
	int		 dirfd = -1, had, rc = -1;

	if ((dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(dirfd, "preboot tpm", &kw) != 0)
		goto out;
	if (slot_of(&kw, KEYS_SLOT_TPM_PASSWORD) < 0) {
		rc = 0;
		goto out;
	}
	if (preboot_luks_dev(dev, sizeof(dev)) != 0)
		goto out;
	if ((had = slot_of(&kw, KEYS_SLOT_PASSWORD) >= 0)) {
		slots_del(&kw, KEYS_SLOT_PASSWORD);
		if (wrap_write(dirfd, &kw) != 0)
			goto out;
	}
	if (password_keyslot_out(dev, "pending") < 0)
		goto out;
	if (unlinkat(dirfd, KEYS_BYOL_PHRASE_FILE, 0) != 0 &&
	    errno != ENOENT) {
		warn(KEYS_BYOL_PHRASE_FILE);
		goto out;
	}
	if (had)
		printf("pending: done; boot asks TPM and password\n");
	rc = 0;
out:
	explicit_bzero(&kw, sizeof(kw));
	if (dirfd != -1)
		close(dirfd);
	return (rc);
}

/*
 * 1 when root's tree's stub (the one its kernel hook lays) is one that
 * never asks the phrase: it holds KEYS_BYOL_RECOVER_NOTE, its halt line,
 * in UTF-16.  A tree from before would lay a loader that asks it, which
 * the next kernel update would put back; else 0, said.
 */
static int
stub_recovers(const char *root)
{
	static const char	note[] = KEYS_BYOL_RECOVER_NOTE;
	uint8_t			*b, u[2 * sizeof(note)];
	size_t			n, i;
	int			ok;

	if ((b = stub_tree(root, &n)) == NULL)
		return (0);
	for (i = 0; i < sizeof(note) - 1; i++) {
		u[2 * i] = (uint8_t)note[i];
		u[2 * i + 1] = 0;
	}
	ok = memmem(b, n, u, 2 * (sizeof(note) - 1)) != NULL;
	free(b);
	if (!ok)
		warnx("recover: disk's loader asks phrase (system older than "
		    "recover): swmtool update first");
	return (ok);
}

/* A login's lowest UID: useradd's UID_MIN (login.defs), the install's. */
#define TPM_LOGIN_UID_MIN	1000

/* 1 when user is a login in root's /etc/passwd, UID_MIN or more. */
static int
login_of(const char *root, const char *user)
{
	struct passwd	*pw;
	char		 path[PATH_MAX];
	FILE		*f;
	int		 ok = 0;

	if ((size_t)snprintf(path, sizeof(path), "%s/etc/passwd", root) >=
	    sizeof(path) || (f = fopen(path, "re")) == NULL)
		return (0);
	while ((pw = fgetpwent(f)) != NULL)
		if (strcmp(pw->pw_name, user) == 0) {
			ok = pw->pw_uid >= TPM_LOGIN_UID_MIN;
			break;
		}
	(void)fclose(f);
	return (ok);
}

/* A pending D in the making (pend_d): what was asked and opened. */
struct pend {
	struct keys_wrap kw;
	struct secret	 dk;		/* the disk key */
	struct secret	 ck;		/* the phrase's words */
	char		 words[KEYS_PHRASE_MAX];	/* ck's, typed */
	uint8_t		 master[KEYS_MASTER_LEN];
	const char	*esp;		/* the ESP's mount point */
	const char	*dev;		/* the root's LUKS */
	char		*user;
	char		*pass;
	int		 dirfd;		/* esp's KEYS_BYOL_DIR */
	int		 drop;		/* TOTP codes dropped */
};

/*
 * swmtool recover's D made pending with p's login and new password, the
 * root mounted at root, its key file's sec (slen bytes; a new KEK goes
 * in) read.  The state an install's D is in before its first seal: D's
 * slots and password slots side by side, no seal, so the next boot asks
 * the password once (the loader's disk key opens the root), and its seal
 * service seals and tpm_pending takes the password slots out.  The
 * order, each stop said as what the boot does then, a run again
 * finishing it:
 *	1. the root: the login's password (a name the root has not, or
 *	   below TPM_LOGIN_UID_MIN, stops before it, nothing changed).
 *	   From here a stop says the login's password changed.
 *	   Before it, nothing changed: the keyslots checked against their
 *	   roles (pending_slot), and the root's tree's stub one that never
 *	   asks the phrase (stub_recovers).
 *	2. LUKS: a password's keyslot 0 (an install's D before its seal)
 *	   killed by the keyslot rule (install.h); keyslot 31 the phrase
 *	   again when the header has it not (preboot_slot_put).  No
 *	   password keyslot added: the disk would open by it alone.
 *	3. the root: the key file, a new KEK, the codes after it unless
 *	   dropped.  From here run again before the next boot: a boot with
 *	   password slots (a box pending already) seals this KEK, drops
 *	   them, and D's slots, still the old KEK's, then open nothing.
 *	4. the ESP made from the root by its kernel hook, run once naming
 *	   each kernel (plan_byol_hook, update_hook_script): kernels,
 *	   initrds and their sums, the command line, the stub; every other
 *	   version gone.  Its exit 2 (a kernel said, the others made) goes
 *	   on, 1 (none made) stops.  What the ESP had, the boot's that
 *	   halted, is not trusted to take the password.  The boot halts:
 *	   its seals were for what was there; a box pending already asks
 *	   its old password (its password slots).
 *	5. keys.wrap: D's slots (the login's, rescue's) under the password
 *	   and the new KEK, the password slots beside them; the recovery
 *	   slot kept.  The boot asks the new password.
 *	6. the ESP: every <ver>/tpm and the phrase marker out; a seal that
 *	   stays stops it.
 * 0, or -1 said.
 */
static int
pend_d(struct pend *p, const char *root, uint8_t sec[TPM_SEALED_LEN],
    size_t slen)
{
	struct plan	 hook;
	char		 efi[PATH_MAX];
	const char	*boot;
	int		 rc;
	/* Pending already: its password slots open the boot, no halt. */
	int		 was_pending = slot_of(&p->kw, KEYS_SLOT_PASSWORD) >= 0;

	if (!login_of(root, p->user)) {
		warnx("recover: %s: no login on disk; nothing changed",
		    p->user);
		return (-1);
	}
	if (pending_slot(p->dev, "recover") < 0 || !stub_recovers(root)) {
		warnx("recover: nothing changed");
		return (-1);
	}
	if (keys_random(sec, KEYS_KEK_LEN) != 0) {
		warnx("recover: no random bytes; nothing changed");
		return (-1);
	}
	if (p->drop)
		slen = KEYS_KEK_LEN;
	if (preboot_login_passwd(root, p->user, p->pass) != 0) {
		warnx("recover: login password not set; nothing changed");
		return (-1);
	}
	boot = "login password changed; boot unchanged; run swmtool recover "
	    "again";
	if (password_keyslot_out(p->dev, "recover") < 0 ||
	    preboot_slot_put(p->dev, INSTALL_PHRASE_KEYSLOT, &p->dk, &p->ck,
	    0) != 0 || sealed_write(root, sec, slen) != 0)
		goto stopped;
	boot = "login password changed; run swmtool recover again before "
	    "next boot";
	if ((size_t)snprintf(efi, sizeof(efi), "%s/boot/efi", root) >=
	    sizeof(efi) || (mkdir(efi, 0755) != 0 && errno != EEXIST)) {
		warn("%s", efi);
		goto stopped;
	}
	boot = was_pending ? "login password changed; boot asks old "
	    "password; run swmtool recover again" : "login password changed; "
	    "boot halts; run swmtool recover again";
	memset(&hook, 0, sizeof(hook));
	plan_byol_hook(p->esp, root, NULL, &hook);
	rc = plan_execute(&hook);
	plan_free(&hook);
	if (rc != 0)
		goto stopped;
	slots_del(&p->kw, KEYS_SLOT_TPM_PASSWORD);
	slots_del(&p->kw, KEYS_SLOT_PASSWORD);
	if (keys_slot_add_tpm_password(&p->kw, p->master, sec, p->user,
	    p->pass, 0) < 0 || keys_slot_add_tpm_password(&p->kw, p->master,
	    sec, KEYS_RESCUE_USER, p->pass, 0) < 0 ||
	    keys_slot_add(&p->kw, KEYS_SLOT_PASSWORD, p->master, p->user,
	    p->pass, 0) < 0 || keys_slot_add(&p->kw, KEYS_SLOT_PASSWORD,
	    p->master, KEYS_RESCUE_USER, p->pass, 0) < 0) {
		warnx("recover: slots not made");
		goto stopped;
	}
	if (wrap_write(p->dirfd, &p->kw) != 0)
		goto stopped;
	boot = "boot asks new password; run swmtool recover again";
	if (seals_rm(p->dirfd) != 0 ||
	    (unlinkat(p->dirfd, KEYS_BYOL_PHRASE_FILE, 0) != 0 &&
	    errno != ENOENT))
		goto stopped;
	return (0);
stopped:
	warnx("recover: stopped; %s", boot);
	return (-1);
}

/*
 * recover's with_root fn: the key file read (none: a new KEK all the
 * same, no TOTP codes; not one: so only when the user says), "drop TOTP
 * codes" asked when they are on, then pend_d.
 */
static int
recover_in(const char *root, void *arg)
{
	struct pend	*p = arg;
	struct stat	 sb;
	uint8_t		 sec[TPM_SEALED_LEN];
	char		 path[PATH_MAX];
	size_t		 slen;
	int		 rc = -1;

	if ((size_t)snprintf(path, sizeof(path), "%s" TPM_KEK_DIR "/"
	    TPM_KEK_NAME, root) >= sizeof(path))
		goto out;
	if (lstat(path, &sb) != 0 && errno == ENOENT) {
		warnx("recover: no TPM key file on disk; new one made; phone "
		    "codes off");
		slen = KEYS_KEK_LEN;
	} else if (sealed_read(root, sec, &slen) != 0) {
		if (ask_yes("The unlock key on the disk is damaged.  Make a "
		    "new one and turn the phone codes off?", 0) != 1) {
			warnx("recover: TPM key file bad; nothing changed");
			goto out;
		}
		slen = KEYS_KEK_LEN;
	} else if (slen == TPM_SEALED_LEN) {
		if ((p->drop = ask_yes("Turn the phone codes off (a lost "
		    "phone)?", 0)) < 0)
			goto out;
	}
	rc = pend_d(p, root, sec, slen);
out:
	explicit_bzero(sec, sizeof(sec));
	return (rc);
}

/*
 * ask_until's take: phrase opens keys.wrap's recovery slot (struct pend),
 * the master into p's, its words in p's.
 */
static int
recover_takes(const char *phrase, void *arg)
{
	struct pend	*p = arg;
	int		 i, bad;

	if (keys_phrase_canon(phrase, p->words, &bad) != 0 ||
	    (i = keys_unwrap(&p->kw, KEYS_RECOVERY_USER, p->words,
	    p->master)) < 0 || p->kw.slot[i].type != KEYS_SLOT_RECOVERY_CODE) {
		explicit_bzero(p->words, sizeof(p->words));
		explicit_bzero(p->master, sizeof(p->master));
		return (1);
	}
	return (0);
}

/*
 * swmtool recover: D's way in when the TPM gives nothing back, off the
 * install stick or any Linux the disk is on (upgrade.c finds it); the
 * stub never asks the phrase.  esp the ESP's mount point, dev the
 * root's LUKS.  The phrase (echoed, as from paper) asked until it opens
 * keys.wrap's recovery slot, or nothing changes; the screen and its
 * scrollback are cleared the moment it is read.  Then the login
 * (keys.wrap keeps no names) and a new password, twice.  with_root
 * opens the root by the disk key the master opens (a header with no
 * phrase keyslot opens too) and runs recover_in on it, pend_d's order;
 * it returns 1 when that finished and the root did not close: done,
 * said after.  0, or -1 said.
 */
int
preboot_tpm_recover(const char *esp, const char *dev,
    int (*with_root)(const char *, int (*)(const char *, void *), void *,
    void *), void *arg)
{
	struct pend	 p = { .dk = { -1, NULL, 0, "" },
			    .ck = { -1, NULL, 0, "" }, .esp = esp,
			    .dev = dev, .dirfd = -1 };
	int		 i, rc = -1;

	if ((p.dirfd = preboot_byol_dir(esp, 0)) == -1 ||
	    provision_wrap_read(p.dirfd, "preboot tpm", &p.kw) != 0)
		goto out;
	if (slot_of(&p.kw, KEYS_SLOT_RECOVERY_CODE) < 0) {
		warnx("recover: no recovery phrase on disk; nothing changed");
		goto out;
	}
	if (ask_until(ask_shown, "Recovery phrase? (empty to stop)",
	    "Wrong phrase, try again.", recover_takes, &p) != 0)
		goto out;
	if ((p.user = ask_line("Username?", NULL)) == NULL)
		goto out;
	if (!keys_pass_typeable(p.user, 1, KEYS_WORLD_USER_MAX) ||
	    strcmp(p.user, KEYS_RESCUE_USER) == 0 ||
	    strcmp(p.user, KEYS_RECOVERY_USER) == 0) {
		warnx("recover: bad username; nothing changed");
		goto out;
	}
	if ((p.pass = appliance_ask_password(p.user, p.kw.layout)) == NULL)
		goto out;
	if (preboot_disk_key(p.dirfd, p.master, &p.dk) != 0) {
		warnx("recover: disk key not opened; nothing changed");
		goto out;
	}
	if (secret_open(&p.ck, (const uint8_t *)p.words,
	    strlen(p.words)) != 0 ||
	    (i = with_root(p.dk.path, recover_in, &p, arg)) < 0)
		goto out;
	printf("recover: done; next boot asks password once, then seals if "
	    "TPM answers\n");
	if (i == 1)
		warnx("recover: disk still open; reboot");
	rc = 0;
out:
	secret_close(&p.dk);
	secret_close(&p.ck);
	secret_free(p.user);
	secret_free(p.pass);
	if (p.dirfd != -1)
		close(p.dirfd);
	explicit_bzero(&p, sizeof(p));
	return (rc);
}

int
preboot_tpm(const char *what, const char *esp, const char *root,
    const char *luks)
{
	if (geteuid() != 0) {
		warnx("preboot tpm: as root (TPM, ESP, root's "
		    "key)");
		return (-1);
	}
	if (strcmp(what, "ready") == 0)
		return (root != NULL && luks == NULL ? tpm_on(esp, root, 0) :
		    -2);
	if (strcmp(what, "password") == 0 && (root == NULL) == (luks == NULL))
		return (tpm_password(esp, root, luks));
	/* Under the stick: root's key file, no pending clean-up. */
	if (strcmp(what, "seal") == 0 && root != NULL && luks == NULL)
		return (tpm_seal(esp, root));
	if (root != NULL || luks != NULL)
		return (-2);
	if (strcmp(what, "on") == 0)
		return (tpm_on(esp, "", 1));
	if (strcmp(what, "off") == 0)
		return (tpm_off(esp));
	if (strcmp(what, "password off") == 0)
		return (tpm_password_off(esp));
	if (strcmp(what, "phrase") == 0)
		return (tpm_phrase(esp));
	if (strcmp(what, "seal") == 0)
		return (tpm_seal(esp, "") == 0 ? tpm_pending(esp) : -1);
	if (strcmp(what, "pending") == 0)
		return (tpm_pending(esp));
	return (-2);
}
