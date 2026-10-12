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
 * swmtool -- host tooling.  First subcommand: survey.
 *
 * survey maps the machine's hardware to the isolation it can actually
 * enforce, so a passthrough or key-flow decision rests on what this box
 * can do rather than on hope.  It reads /sys, /proc and /dev metadata
 * only -- it binds nothing, unbinds nothing, mutates nothing -- and
 * degrades where a field needs privilege it does not have.
 *
 * The isolation unit is the IOMMU group: a PCI device can be handed to a
 * guest cleanly only if its group holds nothing else.  survey prints the
 * physical PCI tree annotated with each device's group, then the
 * "assignable" view -- the groups that are one useful device and so can
 * become a guest's own -- and a posture summary (virtualization, IOMMU,
 * confidential computing, TPM, tokens).  --json emits the same model for
 * a later step to consume.
 */

#include <sys/types.h>
#include <sys/stat.h>

#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "installer/appliance.h"
#include "installer/install.h"

#define MAXDEV		256
#define MAXGRP		256
#define PATH		1024
#define LINE		4096

/* A PCI function, as /sys/bus/pci/devices sees it. */
struct pcidev {
	char		addr[16];	/* 0000:00:02.0 */
	char		syspath[PATH];	/* resolved /sys/devices/... path */
	unsigned int	vendor;
	unsigned int	device;
	unsigned int	class;		/* 24-bit class code */
	int		group;		/* IOMMU group, -1 if none */
	int		sriov;		/* sriov_totalvfs, 0 if none */
	int		mdev;		/* mediated-device (vGPU) types offered */
	int		is_gpu;
	int		is_usbctl;
	int		is_net;
	int		is_stor;
	int		is_bridge;
	int		parent;		/* index into dev[], -1 if a root */
};

static struct pcidev	dev[MAXDEV];
static int		ndev;

/* How many functions live in each IOMMU group (index = group number). */
static int		grpcount[MAXGRP];
static int		grpmax = -1;

static int		want_json;

/* ---- small sysfs helpers ------------------------------------------- */

/* Read the first line of a file into buf (NUL-terminated, no newline).
 * Returns 0 on success, -1 if it could not be read. */
static int
slurp(const char *path, char *buf, size_t len)
{
	FILE	*f;
	size_t	 n;

	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	if (fgets(buf, (int)len, f) == NULL) {
		(void)fclose(f);
		return (-1);
	}
	(void)fclose(f);
	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return (0);
}

/* Read a hex/decimal sysfs scalar; def on failure. */
static unsigned int
slurp_uint(const char *path, unsigned int def)
{
	char	buf[64];

	if (slurp(path, buf, sizeof(buf)) != 0)
		return (def);
	return ((unsigned int)strtoul(buf, NULL, 0));
}

static int
exists(const char *path)
{
	struct stat	st;

	return (stat(path, &st) == 0);
}

/* Directory has at least one real entry. */
static int
dir_nonempty(const char *path)
{
	DIR		*d;
	struct dirent	*e;
	int		 any = 0;

	if ((d = opendir(path)) == NULL)
		return (0);
	while ((e = readdir(d)) != NULL) {
		if (strcmp(e->d_name, ".") != 0 &&
		    strcmp(e->d_name, "..") != 0) {
			any = 1;
			break;
		}
	}
	(void)closedir(d);
	return (any);
}

/* ---- PCI enumeration ----------------------------------------------- */

static void
classify(struct pcidev *p)
{
	unsigned int	base = (p->class >> 16) & 0xff;
	unsigned int	sub = (p->class >> 8) & 0xff;

	p->is_gpu = (base == 0x03);
	p->is_net = (base == 0x02);
	p->is_stor = (base == 0x01);
	p->is_bridge = (base == 0x06);
	p->is_usbctl = (base == 0x0c && sub == 0x03);
}

static void
read_pcidev(const char *addr)
{
	struct pcidev	*p;
	char		 path[PATH], link[PATH];
	ssize_t		 n;

	if (ndev >= MAXDEV)
		return;
	p = &dev[ndev];
	memset(p, 0, sizeof(*p));
	(void)snprintf(p->addr, sizeof(p->addr), "%s", addr);

	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/vendor", addr);
	p->vendor = slurp_uint(path, 0);
	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/device", addr);
	p->device = slurp_uint(path, 0);
	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/class", addr);
	p->class = slurp_uint(path, 0);
	classify(p);

	/* IOMMU group: the basename of the iommu_group symlink target. */
	p->group = -1;
	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/iommu_group", addr);
	if ((n = readlink(path, link, sizeof(link) - 1)) > 0) {
		char	*base;

		link[n] = '\0';
		if ((base = strrchr(link, '/')) != NULL)
			p->group = atoi(base + 1);
	}

	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/sriov_totalvfs", addr);
	p->sriov = (int)slurp_uint(path, 0);

	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/mdev_supported_types", addr);
	p->mdev = dir_nonempty(path);

	/* The resolved device path gives the bridge hierarchy. */
	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s", addr);
	if ((n = readlink(path, link, sizeof(link) - 1)) > 0) {
		link[n] = '\0';
		(void)snprintf(p->syspath, sizeof(p->syspath), "%s", link);
	}

	if (p->group >= 0 && p->group < MAXGRP) {
		grpcount[p->group]++;
		if (p->group > grpmax)
			grpmax = p->group;
	}
	ndev++;
}

static int
addrcmp(const void *a, const void *b)
{
	return (strcmp(((const struct pcidev *)a)->addr,
	    ((const struct pcidev *)b)->addr));
}

static void
enumerate_pci(void)
{
	DIR		*d;
	struct dirent	*e;

	if ((d = opendir("/sys/bus/pci/devices")) == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		read_pcidev(e->d_name);
	}
	(void)closedir(d);
	qsort(dev, (size_t)ndev, sizeof(dev[0]), addrcmp);
}

/* Find the dev[] index whose addr is s, or -1. */
static int
find_addr(const char *s)
{
	int	i;

	for (i = 0; i < ndev; i++)
		if (strcmp(dev[i].addr, s) == 0)
			return (i);
	return (-1);
}

/* Parent of each device from its resolved sysfs path: the PCI address
 * component just above it in the bridge hierarchy.  A device whose parent
 * is the domain root (pci0000:00) has no PCI parent and is a tree root. */
static void
compute_parents(void)
{
	int	i;

	for (i = 0; i < ndev; i++) {
		char	*last, *prev, tmp[PATH];

		dev[i].parent = -1;
		if (dev[i].syspath[0] == '\0')
			continue;
		(void)snprintf(tmp, sizeof(tmp), "%s", dev[i].syspath);
		if ((last = strrchr(tmp, '/')) == NULL)
			continue;
		*last = '\0';			/* strip this device */
		if ((prev = strrchr(tmp, '/')) == NULL)
			continue;
		dev[i].parent = find_addr(prev + 1);
	}
}

/* ---- CPU / platform facts ------------------------------------------ */

struct facts {
	int	kvm;
	int	virt;		/* vmx or svm */
	int	nested;		/* ept or npt */
	int	sev, sev_es, sev_snp;
	int	tdx;
	int	sme;
	int	iommu;		/* iommu_groups present */
	char	iommu_kind[16];	/* "VT-d", "AMD-Vi", "" */
	int	tpm;
	int	tpm_ver;	/* 2 or 1, 0 if unknown */
	int	acpi_dmar, acpi_ivrs, acpi_tpm2;
};

static int
has_flag(const char *flags, const char *f)
{
	const char	*p = flags;
	size_t		 n = strlen(f);

	while ((p = strstr(p, f)) != NULL) {
		int	lb = (p == flags) || p[-1] == ' ';
		int	rb = (p[n] == ' ' || p[n] == '\0');

		if (lb && rb)
			return (1);
		p += n;
	}
	return (0);
}

static void
read_facts(struct facts *fa)
{
	char	buf[LINE];
	FILE	*f;

	memset(fa, 0, sizeof(*fa));
	fa->kvm = exists("/dev/kvm");

	/* The first "flags" line of /proc/cpuinfo is representative. */
	if ((f = fopen("/proc/cpuinfo", "r")) != NULL) {
		while (fgets(buf, sizeof(buf), f) != NULL) {
			if (strncmp(buf, "flags", 5) != 0)
				continue;
			fa->virt = has_flag(buf, "vmx") || has_flag(buf, "svm");
			fa->nested = has_flag(buf, "ept") || has_flag(buf, "npt");
			fa->sev = has_flag(buf, "sev");
			fa->sev_es = has_flag(buf, "sev_es");
			fa->sev_snp = has_flag(buf, "sev_snp");
			fa->tdx = has_flag(buf, "tdx") ||
			    has_flag(buf, "tdx_host_platform");
			fa->sme = has_flag(buf, "sme");
			break;
		}
		(void)fclose(f);
	}

	fa->iommu = dir_nonempty("/sys/kernel/iommu_groups");
	fa->iommu_kind[0] = '\0';
	if (fa->iommu) {
		/* Intel exposes dmar*, AMD ivhd* under /sys/class/iommu. */
		DIR		*d;
		struct dirent	*e;

		if ((d = opendir("/sys/class/iommu")) != NULL) {
			while ((e = readdir(d)) != NULL) {
				if (strncmp(e->d_name, "dmar", 4) == 0) {
					(void)snprintf(fa->iommu_kind,
					    sizeof(fa->iommu_kind), "VT-d");
					break;
				}
				if (strncmp(e->d_name, "ivhd", 4) == 0) {
					(void)snprintf(fa->iommu_kind,
					    sizeof(fa->iommu_kind), "AMD-Vi");
					break;
				}
			}
			(void)closedir(d);
		}
	}

	fa->tpm = exists("/sys/class/tpm/tpm0");
	if (fa->tpm)
		fa->tpm_ver = (int)slurp_uint(
		    "/sys/class/tpm/tpm0/tpm_version_major", 0);

	fa->acpi_dmar = exists("/sys/firmware/acpi/tables/DMAR");
	fa->acpi_ivrs = exists("/sys/firmware/acpi/tables/IVRS");
	fa->acpi_tpm2 = exists("/sys/firmware/acpi/tables/TPM2");
}

/* ---- USB security tokens ------------------------------------------- */

struct token {
	unsigned int	vid, pid;
	char		bus[16];	/* usb bus device name, e.g. 1-3 */
	char		label[64];
};
static struct token	tok[32];
static int		ntok;

static const struct { unsigned int vid; const char *name; } known[] = {
	{ 0x1050, "Yubico" },
	{ 0x20a0, "Nitrokey" },
	{ 0x096e, "Feitian" },
	{ 0x1d50, "OpenMoko/Nitro" },
	{ 0x2581, "Plug-up/U2F" },
	{ 0x18d1, "Google (FIDO)" },
	{ 0x0000, NULL }
};

static void
scan_tokens(void)
{
	DIR		*d;
	struct dirent	*e;
	char		 path[PATH], vbuf[32], pbuf[32];
	unsigned int	 vid, pid;
	int		 i;

	if ((d = opendir("/sys/bus/usb/devices")) == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/usb/devices/%s/idVendor", e->d_name);
		if (slurp(path, vbuf, sizeof(vbuf)) != 0)
			continue;
		vid = (unsigned int)strtoul(vbuf, NULL, 16);
		for (i = 0; known[i].name != NULL; i++)
			if (known[i].vid == vid)
				break;
		if (known[i].name == NULL)
			continue;
		if (ntok >= (int)(sizeof(tok) / sizeof(tok[0])))
			break;
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/usb/devices/%s/idProduct", e->d_name);
		pbuf[0] = '\0';
		(void)slurp(path, pbuf, sizeof(pbuf));
		pid = (unsigned int)strtoul(pbuf, NULL, 16);
		if (snprintf(tok[ntok].bus, sizeof(tok[ntok].bus), "%s",
		    e->d_name) >= (int)sizeof(tok[ntok].bus))
			continue;		/* not a real USB device name */
		tok[ntok].vid = vid;
		tok[ntok].pid = pid;
		(void)snprintf(tok[ntok].label, sizeof(tok[ntok].label), "%s",
		    known[i].name);
		ntok++;
	}
	(void)closedir(d);
}

/* ---- rendering ----------------------------------------------------- */

static const char *
classname(const struct pcidev *p)
{
	if (p->is_gpu)
		return ("GPU");
	if (p->is_usbctl)
		return ("USB controller");
	if (p->is_net)
		return ("network");
	if (p->is_stor)
		return ("storage");
	if (p->is_bridge)
		return ("bridge");
	return ("device");
}

/* A device is cleanly assignable when its IOMMU group holds only it.
 * Bridges alone in a group are plumbing, not an assignment target. */
static int
assignable(const struct pcidev *p)
{
	return (p->group >= 0 && grpcount[p->group] == 1 && !p->is_bridge);
}

/* Isolation annotation for a device: group, cleanliness, sr-iov, mdev.
 * Offset-tracked snprintf; each step bails if the buffer is full. */
static void
fmt_tags(const struct pcidev *p, char *buf, size_t len)
{
	int	n;

	if (p->group >= 0)
		n = snprintf(buf, len, "grp %d", p->group);
	else
		n = snprintf(buf, len, "grp -");
	if (n < 0 || (size_t)n >= len)
		return;
	if (p->group >= 0 && grpcount[p->group] == 1 && !p->is_bridge)
		n += snprintf(buf + n, len - (size_t)n, " clean");
	else if (p->group >= 0 && grpcount[p->group] > 1)
		n += snprintf(buf + n, len - (size_t)n, " shared");
	if (n < 0 || (size_t)n >= len)
		return;
	if (p->sriov > 0)
		n += snprintf(buf + n, len - (size_t)n, " sr-iov:%d", p->sriov);
	if (n < 0 || (size_t)n >= len)
		return;
	if (p->mdev)
		(void)snprintf(buf + n, len - (size_t)n, " mdev");
}

static void
print_node(int i, int depth)
{
	struct pcidev	*p = &dev[i];
	char		 tags[128];
	int		 j;

	fmt_tags(p, tags, sizeof(tags));
	printf("  %*s%s  %04x:%04x  %-15s [%s]\n", depth * 2, "",
	    p->addr, p->vendor, p->device, classname(p), tags);
	for (j = 0; j < ndev; j++)
		if (dev[j].parent == i)
			print_node(j, depth + 1);
}

static void
render_physical(void)
{
	int	i;

	printf("Physical tree (PCI topology), annotated by IOMMU group\n");
	printf("------------------------------------------------------\n");
	for (i = 0; i < ndev; i++)
		if (dev[i].parent < 0)
			print_node(i, 0);
	printf("\n");
}

static void
render_assignable(void)
{
	int	i, n = 0;

	printf("Assignable units (one device alone in its IOMMU group)\n");
	printf("------------------------------------------------------\n");
	for (i = 0; i < ndev; i++) {
		if (!assignable(&dev[i]))
			continue;
		n++;
		printf("  [tree %d] %s  %04x:%04x  %s", n, dev[i].addr,
		    dev[i].vendor, dev[i].device, classname(&dev[i]));
		if (dev[i].sriov > 0)
			printf("  (sr-iov: up to %d guests share it)",
			    dev[i].sriov);
		else if (dev[i].mdev)
			printf("  (mdev/vGPU: shareable)");
		printf("\n");
	}
	if (n == 0)
		printf("  (none: no single-device IOMMU group to hand to a "
		    "guest)\n");
	printf("\n  %d device(s) can be a guest's own; everything else is "
	    "shared\n  host infrastructure or must be paravirtualized "
	    "(virtio).\n\n", n);
}

static void
render_posture(const struct facts *fa)
{
	int	i;

	printf("Security posture\n");
	printf("----------------\n");

	printf("  Virtualization : %s%s%s\n",
	    fa->kvm ? "KVM" : "no /dev/kvm",
	    fa->virt ? ", HW virt" : "",
	    fa->nested ? ", nested paging" : "");

	if (fa->iommu)
		printf("  IOMMU          : on (%s) -- passthrough possible\n",
		    fa->iommu_kind[0] ? fa->iommu_kind : "type unknown");
	else
		printf("  IOMMU          : OFF -- no safe passthrough; "
		    "paravirt only\n");

	if (fa->sev_snp || fa->tdx)
		printf("  Confidential   : %s%s available -- guest RAM can be "
		    "hidden from the host\n",
		    fa->sev_snp ? "SEV-SNP" : "",
		    fa->tdx ? "TDX" : "");
	else
		printf("  Confidential   : none (%s) -- the host is inside "
		    "every guest's trust boundary, and on this silicon that "
		    "is permanent\n",
		    fa->sme ? "SME only" : "no SEV-SNP/TDX");

	if (fa->tpm)
		printf("  TPM            : present (TPM %d.x) -- host measured "
		    "boot / disk seal (appliance)\n",
		    fa->tpm_ver ? fa->tpm_ver : 2);
	else
		printf("  TPM            : none\n");

	if (ntok == 0)
		printf("  Hardware token : none detected\n");
	else
		for (i = 0; i < ntok; i++)
			printf("  Hardware token : %s (%04x:%04x) on usb %s\n",
			    tok[i].label, tok[i].vid, tok[i].pid, tok[i].bus);

	/* GPU options for this box. */
	{
		int	gpus = 0, clean_gpu = 0, sriov_gpu = 0, mdev_gpu = 0;

		for (i = 0; i < ndev; i++) {
			if (!dev[i].is_gpu)
				continue;
			gpus++;
			if (assignable(&dev[i]))
				clean_gpu++;
			if (dev[i].sriov > 0)
				sriov_gpu++;
			if (dev[i].mdev)
				mdev_gpu++;
		}
		printf("  GPU            : %d present; ", gpus);
		if (sriov_gpu)
			printf("SR-IOV vGPU (direct slice per guest)\n");
		else if (mdev_gpu)
			printf("mdev/vGPU (mediated slice per guest)\n");
		else if (gpus == 1 && clean_gpu)
			printf("one GPU, IOMMU-clean -- VFIO would blind the "
			    "host; virtio-gpu+venus for shared sessions\n");
		else if (clean_gpu)
			printf("a spare GPU is VFIO-cleanly assignable; "
			    "virtio-gpu+venus for the rest\n");
		else
			printf("virtio-gpu+venus (no clean passthrough here)\n");
	}
	printf("\n");
}

static void
render_json(const struct facts *fa)
{
	int	i;

	printf("{\n");
	printf("  \"virt\": {\"kvm\": %s, \"hw\": %s, \"nested\": %s},\n",
	    fa->kvm ? "true" : "false", fa->virt ? "true" : "false",
	    fa->nested ? "true" : "false");
	printf("  \"iommu\": {\"on\": %s, \"kind\": \"%s\"},\n",
	    fa->iommu ? "true" : "false", fa->iommu_kind);
	printf("  \"confidential\": {\"sev_snp\": %s, \"tdx\": %s, "
	    "\"sme\": %s},\n", fa->sev_snp ? "true" : "false",
	    fa->tdx ? "true" : "false", fa->sme ? "true" : "false");
	printf("  \"tpm\": {\"present\": %s, \"version\": %d},\n",
	    fa->tpm ? "true" : "false", fa->tpm_ver);
	printf("  \"acpi\": {\"dmar\": %s, \"ivrs\": %s, \"tpm2\": %s},\n",
	    fa->acpi_dmar ? "true" : "false", fa->acpi_ivrs ? "true" : "false",
	    fa->acpi_tpm2 ? "true" : "false");

	printf("  \"tokens\": [");
	for (i = 0; i < ntok; i++)
		printf("%s{\"label\": \"%s\", \"vid\": \"%04x\", "
		    "\"pid\": \"%04x\", \"usb\": \"%s\"}",
		    i ? ", " : "", tok[i].label, tok[i].vid, tok[i].pid,
		    tok[i].bus);
	printf("],\n");

	printf("  \"pci\": [\n");
	for (i = 0; i < ndev; i++) {
		struct pcidev	*p = &dev[i];

		printf("    {\"addr\": \"%s\", \"vendor\": \"%04x\", "
		    "\"device\": \"%04x\", \"class\": \"%06x\", "
		    "\"kind\": \"%s\", \"group\": %d, \"group_size\": %d, "
		    "\"assignable\": %s, \"sriov\": %d, \"mdev\": %s}%s\n",
		    p->addr, p->vendor, p->device, p->class, classname(p),
		    p->group, p->group >= 0 ? grpcount[p->group] : 0,
		    assignable(p) ? "true" : "false", p->sriov,
		    p->mdev ? "true" : "false", i + 1 < ndev ? "," : "");
	}
	printf("  ]\n");
	printf("}\n");
}

/* ---- survey subcommand --------------------------------------------- */

static int
cmd_survey(void)
{
	struct facts	fa;

	enumerate_pci();
	compute_parents();
	read_facts(&fa);
	scan_tokens();

	if (want_json) {
		render_json(&fa);
		return (0);
	}

	printf("swmtool survey -- %d PCI functions, %d IOMMU group(s)\n\n",
	    ndev, grpmax + 1);
	if (geteuid() != 0)
		printf("(note: not root -- some fields, e.g. ACPI tables and "
		    "TPM detail, may read empty)\n\n");
	render_physical();
	render_assignable();
	render_posture(&fa);
	return (0);
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: swmtool survey [--json]\n"
	    "       swmtool plan [-o <file>]\n"
	    "       swmtool install [--dry-run] [--force] [--allow-real-disk]\n"
	    "                       [--passphrase-file <file>]\n"
	    "                       [--passwords <file>] [--batch]\n"
	    "                       [--log <file>]\n"
	    "                       <answer-file>\n"
	    "       swmtool fill root | byol | home | share ...\n"
	    "       swmtool update [--force] [--passwords <file>]\n"
	    "                      [--esp <dev>] [--repo <url>] [<release>]\n"
	    "       swmtool update-boot [--force] [--passwords <file>]\n"
	    "                           [--esp <dev>] [<release>]\n"
	    "       swmtool add [--passwords <file>] [--esp <dev>]\n"
	    "                   [--repo <url>] <user> <pkg> ...\n"
	    "       swmtool update-root [--passwords <file>] [--esp <dev>]\n"
	    "                           [--repo <url>] <user>\n"
	    "       swmtool open [--rw] [--passwords <file>] [--esp <dev>]\n"
	    "                    <user>\n"
	    "       swmtool close <user>\n"
	    "       swmtool unlock [--passwords <file>] [--esp <dev>] <user>\n"
	    "       swmtool passwd [--passwords <file>] [--esp <dev>]\n"
	    "       swmtool firmware scan [--repo <url>]\n"
	    "       swmtool firmware refresh [--repo <url>] "
	    "[--passwords <file>]\n"
	    "                        [--esp <dev>]\n"
	    "       swmtool session [--passwords <file>] [--esp <dev>]\n"
	    "                       [--repo <url>] [list | dump]\n"
	    "       swmtool share [--passwords <file>] [--esp <dev>]\n"
	    "                     join|part <user> <session>\n"
	    "       swmtool world [--passwords <file>] [--new <file>] "
	    "[--esp <dev>]\n"
	    "                     [--repo <url>]\n"
	    "       swmtool release sign {-r | -i} -s key.sec -p key.pub\n"
	    "                            -v version -d date -o out kernel\n"
	    "swmtool help: what each command does\n");
}

/*
 * swmtool help: each command a line, what it does, unlock and update
 * first (a new build, the one everyone runs), update-boot and
 * update-root last (each half alone); man swmtool, its examples.
 */
static void
help(void)
{
	printf("swmtool: the appliance's tool, as root, from the stick or "
	    "in rescue\n"
	    "  unlock USER               first, once: for update, add, open, "
	    "session, world\n"
	    "  update [RELEASE]          a new build: the boot image, then "
	    "every package\n"
	    "  add USER PKG...           install packages into USER's world\n"
	    "  open [--rw] USER          mount USER's world at /mnt/USER\n"
	    "  close USER                unmount it, locked again\n"
	    "  passwd                    change a world's password\n"
	    "  session [list|dump]       a world's sessions: list, add, "
	    "change, remove\n"
	    "  world                     add or remove a world\n"
	    "  share join|part USER SES  a session into its world's share, "
	    "or out\n"
	    "  firmware scan|refresh     the firmware this machine needs; "
	    "fetch it\n"
	    "  survey [--json]           what this machine has\n"
	    "  update-boot [RELEASE]     the boot image alone\n"
	    "  update-root USER          USER's packages alone\n"
	    "Most take --passwords FILE, --esp DEV and --repo URL; "
	    "man swmtool: examples.\n");
}

int
main(int argc, char **argv)
{
	int	i, nul;

	/*
	 * 0, 1 and 2 open before anything else is (on /dev/null, when the
	 * caller closed one): a file opened later -- the --log, a step's
	 * output -- must never be one of them, or it gets what swmtool
	 * writes to its own stdout or stderr.
	 */
	do {
		if ((nul = open("/dev/null", O_RDWR)) < 0)
			err(INSTALL_EXIT_UNWRITTEN, "/dev/null");
	} while (nul <= STDERR_FILENO);
	(void)close(nul);

	if (argc < 2) {
		usage();
		return (2);
	}
	if (argc == 2 && strcmp(argv[1], "help") == 0) {
		help();
		return (0);
	}

	/*
	 * Dispatch on the subcommand first; each command owns the rest of
	 * its argv, so a positional command sits beside an optioned one.
	 */
	if (strcmp(argv[1], "survey") == 0) {
		for (i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--json") == 0)
				want_json = 1;
			else {
				usage();
				return (2);
			}
		}
		return (cmd_survey());
	}
	if (strcmp(argv[1], "install") == 0)
		return (cmd_install(argc - 1, argv + 1));
	if (strcmp(argv[1], "plan") == 0)
		return (cmd_plan(argc - 1, argv + 1));
	if (strcmp(argv[1], "fill") == 0)
		return (cmd_fill(argc - 1, argv + 1));
	if (strcmp(argv[1], "update") == 0 ||
	    strcmp(argv[1], "update-boot") == 0)
		return (cmd_upgrade(argc - 1, argv + 1));
	if (strcmp(argv[1], "firmware") == 0)
		return (cmd_firmware(argc - 1, argv + 1));
	if (strcmp(argv[1], "passwd") == 0)
		return (cmd_passwd(argc - 1, argv + 1));
	if (strcmp(argv[1], "release") == 0)
		return (cmd_release(argc - 1, argv + 1));
	if (strcmp(argv[1], "add") == 0 || strcmp(argv[1], "open") == 0 ||
	    strcmp(argv[1], "close") == 0 || strcmp(argv[1], "share") == 0 ||
	    strcmp(argv[1], "unlock") == 0 ||
	    strcmp(argv[1], "update-root") == 0)
		return (cmd_add(argc - 1, argv + 1));
	if (strcmp(argv[1], "session") == 0)
		return (cmd_session(argc - 1, argv + 1));
	if (strcmp(argv[1], "world") == 0)
		return (cmd_world(argc - 1, argv + 1));

	usage();
	return (2);
}
