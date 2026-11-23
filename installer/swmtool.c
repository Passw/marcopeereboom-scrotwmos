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
 * The isolation unit is the IOMMU group.  survey prints the physical PCI
 * tree annotated with each device's group, then the devices alone in
 * theirs, and a posture summary (virtualization, IOMMU, confidential
 * computing, TPM, tokens, and each GPU's rows in the GPU table by its id;
 * whether a VM gets a GPU is the dom0's gate, never said here).  --json
 * emits the same model for a later step to consume.
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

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
#include "lib/libsession/mon_place.h"	/* place_dir_parse */
#include "installer/ct.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/net_dhcp.h"
#include "lib/libsession/sysfs.h"
#include "installer/install.h"
#include "installer/provision.h"	/* provision_store_make */
#include "bin/ttd/ttd.h"		/* TTD_SOCKET */

#define MAXDEV		256
#define MAXGRP		256
#define PATH		1024
#define LINE		4096

/* A PCI function, as /sys/bus/pci/devices sees it. */
struct pcidev {
	char		addr[16];	/* 0000:00:02.0 */
	char		paddr[16];	/* its bridge, "" for none */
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
/* The sysfs read: /sys, or a fake tree (--sys, a TEST-key build only). */
static const char	*sysroot = "/sys";
/* The GPUs, rows by id (dev_box_rows_by_id). */
static struct dev_box	box;

/* ---- small sysfs helpers ------------------------------------------- */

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

	p->is_net = (base == 0x02);
	p->is_stor = (base == 0x01);
	p->is_bridge = (base == 0x06);
	p->is_usbctl = (base == 0x0c && sub == 0x03);
}

/* dev[] from the box's scan (dev_box_read), sysroot's: one read. */
static void
read_pcidevs(void)
{
	const struct gpu_fn	*fn = box.fn;
	struct pcidev		*p;
	char			 path[PATH];
	size_t			 n = box.n, i;

	for (i = 0; i < n && ndev < MAXDEV; i++) {
		p = &dev[ndev++];
		memset(p, 0, sizeof(*p));
		(void)snprintf(p->addr, sizeof(p->addr), "%s", fn[i].addr);
		p->vendor = fn[i].vendor;
		p->device = fn[i].device;
		p->class = fn[i].cls;
		p->group = fn[i].group;
		classify(p);
		p->is_gpu = gpu_is_gpu(&fn[i]);
		if (fn[i].parent >= 0)
			(void)snprintf(p->paddr, sizeof(p->paddr), "%s",
			    fn[fn[i].parent].addr);
		(void)snprintf(path, sizeof(path), "%s/bus/pci/devices/%s",
		    sysroot, p->addr);
		p->sriov = (int)sys_num(path, "sriov_totalvfs", 0);
		(void)snprintf(path, sizeof(path),
		    "%s/bus/pci/devices/%s/mdev_supported_types", sysroot,
		    p->addr);
		p->mdev = dir_nonempty(path);
		if (p->group >= 0 && p->group < MAXGRP) {
			grpcount[p->group]++;
			if (p->group > grpmax)
				grpmax = p->group;
		}
	}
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
	read_pcidevs();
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

/* Each device's parent by its bridge's address, now dev[] is sorted. */
static void
compute_parents(void)
{
	int	i;

	for (i = 0; i < ndev; i++)
		dev[i].parent = dev[i].paddr[0] != '\0' ?
		    find_addr(dev[i].paddr) : -1;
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
		fa->tpm_ver = (int)sys_num("/sys/class/tpm/tpm0",
		    "tpm_version_major", 0);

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
		(void)snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s",
		    e->d_name);
		if (sys_line(path, "idVendor", vbuf, sizeof(vbuf)) != 0)
			continue;
		vid = (unsigned int)strtoul(vbuf, NULL, 16);
		for (i = 0; known[i].name != NULL; i++)
			if (known[i].vid == vid)
				break;
		if (known[i].name == NULL)
			continue;
		if (ntok >= (int)(sizeof(tok) / sizeof(tok[0])))
			break;
		(void)sys_line(path, "idProduct", pbuf, sizeof(pbuf));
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

/*
 * A device alone in its IOMMU group: a fact, not a verdict.  Not said of
 * a bridge (plumbing) or a GPU: whether a GPU can go to a VM is the
 * gate's, on the dom0's F9, and a card shares its group with its own
 * audio.
 */
static int
alone_in_group(const struct pcidev *p)
{
	return (p->group >= 0 && grpcount[p->group] == 1 && !p->is_bridge &&
	    !p->is_gpu);
}

/* The box's GPU at addr, or NULL. */
static const struct dev_one *
box_gpu(const char *addr)
{
	size_t	i;

	for (i = 0; i < box.ng; i++)
		if (strcmp(box.fn[box.g[i].fi].addr, addr) == 0)
			return (&box.g[i]);
	return (NULL);
}

/* A device's tags: its group, alone or shared (not a GPU's), sr-iov, mdev.
 * Offset-tracked snprintf; each step bails if the buffer is full. */
static void
fmt_tags(const struct pcidev *p, char *buf, size_t len)
{
	const struct dev_one	*g;
	const struct gpu_row	*r;
	int			 n;

	if (p->group >= 0)
		n = snprintf(buf, len, "grp %d", p->group);
	else
		n = snprintf(buf, len, "grp -");
	if (n < 0 || (size_t)n >= len)
		return;
	if (alone_in_group(p))
		n += snprintf(buf + n, len - (size_t)n, " alone in group");
	else if (!p->is_gpu && p->group >= 0 && grpcount[p->group] > 1)
		n += snprintf(buf + n, len - (size_t)n, " shared");
	if (n < 0 || (size_t)n >= len)
		return;
	if (p->sriov > 0 && (g = box_gpu(p->addr)) != NULL &&
	    (r = g->row[gpu_path_slot(GPU_SRIOV)]) != NULL)
		n += snprintf(buf + n, len - (size_t)n,
		    " sr-iov:%d (SR-IOV %s: doc/gpu.md)", p->sriov,
		    gpu_state_words(r->state));
	else if (p->sriov > 0)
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
	char		 tags[256];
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
render_alone(void)
{
	int	i, n = 0;

	printf("Alone in their IOMMU group (not bridges, not GPUs)\n");
	printf("--------------------------------------------------\n");
	for (i = 0; i < ndev; i++) {
		if (!alone_in_group(&dev[i]))
			continue;
		n++;
		printf("  %s  %04x:%04x  %s\n", dev[i].addr, dev[i].vendor,
		    dev[i].device, classname(&dev[i]));
	}
	if (n == 0)
		printf("  (none)\n");
	printf("\n  A GPU is given to VM only by gate, on dom0's "
	    "F9.\n\n");
}

/* Where a GPU sits, in words. */
static const char *
where_words(int where)
{
	switch (where) {
	case GPU_EXTERNAL:
		return ("removable");
	case GPU_DISPLAY:
		return ("display");
	case GPU_ONBOARD:
		return ("onboard");
	case GPU_SECOND:
		return ("second");
	case GPU_NET:
		return ("network");
	}
	return ("?");
}

/* Each GPU's and NIC's rows by id: what the table says, not a verdict. */
static void
render_gpus(void)
{
	static const uint8_t	 path[] = { GPU_NCTX, GPU_VENUS, GPU_VFIO };
	const struct dev_one	*g;
	const struct gpu_fn	*f;
	const struct gpu_row	*r;
	size_t			 i, p;
	int			 s;

	printf("  GPU and NIC    : %zu present; rows by id, display by "
	    "boot_vga;\n                   Thunderbolt and gate: on "
	    "dom0's F9\n", box.ng + box.more);
	for (i = 0; i < box.ng; i++) {
		g = &box.g[i];
		f = &box.fn[g->fi];
		printf("    %s  %04x:%04x  %s:", f->addr, f->vendor, f->device,
		    where_words(g->where));
		for (p = 0; p < sizeof(path) / sizeof(path[0]); p++) {
			s = gpu_path_slot(path[p]);
			r = g->row[s];
			printf("%s %s %s", p ? "," : "",
			    gpu_path_words((size_t)s),
			    r != NULL ? gpu_state_words(r->state) : "none");
		}
		printf("\n");
	}
	if (box.more != 0)
		printf("    and %zu more: no row\n", box.more);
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
		    "hidden from host\n",
		    fa->sev_snp ? "SEV-SNP" : "",
		    fa->tdx ? "TDX" : "");
	else
		printf("  Confidential   : none (%s) -- host is inside "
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

	render_gpus();
	printf("\n");
}

/*
 * The GPUs' rows by id: each row's index in gpu_rows per path (native
 * context, Venus, VFIO, SR-IOV), -1 for none; no gate, no verdict.
 */
static void
render_json_gpus(void)
{
	const struct dev_one	*g;
	size_t			 i, p;

	printf("  \"gpu\": {\"more\": %zu, \"by\": \"id\", \"gpus\": [",
	    box.more);
	for (i = 0; i < box.ng; i++) {
		g = &box.g[i];
		printf("%s\n    {\"addr\": \"%s\", \"where\": \"%s\", "
		    "\"rows\": [", i ? "," : "", box.fn[g->fi].addr,
		    where_words(g->where));
		for (p = 0; p < GPU_PATHS; p++)
			printf("%s%d", p ? ", " : "", g->row[p] != NULL ?
			    (int)(g->row[p] - gpu_rows) : -1);
		printf("]}");
	}
	printf("]}\n");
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
		    "%s%s%s\"sriov\": %d, \"mdev\": %s}%s\n",
		    p->addr, p->vendor, p->device, p->class, classname(p),
		    p->group, p->group >= 0 ? grpcount[p->group] : 0,
		    p->is_gpu ? "" : "\"alone_in_group\": ",
		    p->is_gpu ? "" : alone_in_group(p) ? "true" : "false",
		    p->is_gpu ? "" : ", ", p->sriov,
		    p->mdev ? "true" : "false", i + 1 < ndev ? "," : "");
	}
	printf("  ],\n");
	render_json_gpus();
	printf("}\n");
}

/* ---- survey subcommand --------------------------------------------- */

/*
 * --sys DIR, a fake sysfs for the tests: only in a build with the TEST
 * release key (swmtool-test), never in a release's.
 */
static int
survey_sys_ok(void)
{
	int	test = 0;

	(void)appliance_release_key(&test);
	return (test);
}

/*
 * swmtool keyboard LAYOUT | -p PLAN | -b: the console's keys in a layout
 * the boot reads, by kbd's map for it (answer_console): LAYOUT, PLAN's
 * keyboard (the answer parse's, as install reads it), or the installed
 * box's, the layout its keys.wrap names (upgrade_layout).  The stick
 * asks it first, the box's for an update: every later answer, a
 * password too, is typed in it.
 */
static int
cmd_keyboard(int argc, char **argv)
{
	struct install_answer	 ans;
	char			 mine[KEYS_LAYOUT_NAME_MAX + 1];
	const char		*m = NULL;

	if (argc == 3 && strcmp(argv[1], "-p") == 0) {
		if (answer_parse(argv[2], &ans) != 0)
			return (1);
		m = answer_console(ans.keyboard);
		answer_free(&ans);
	} else if (argc == 2 && strcmp(argv[1], "-b") == 0) {
		if (upgrade_layout(mine) != 0)
			return (1);
		printf("keyboard: %s, the box's\n", mine);
		m = answer_console(mine);
	} else if (argc == 2)
		m = answer_console(argv[1]);
	if (m == NULL) {
		fprintf(stderr, "usage: swmtool keyboard LAYOUT | -p PLAN | "
		    "-b (a layout the boot reads)\n");
		return (2);
	}
	execlp("loadkeys", "loadkeys", "-q", m, (char *)NULL);
	err(1, "loadkeys");
}

static int
cmd_survey(void)
{
	struct facts	fa;

	if (dev_box_read(sysroot, NULL, &box) == 0)
		dev_box_rows_by_id(&box);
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
	render_alone();
	render_posture(&fa);
	return (0);
}

/*
 * survey --nic ADDR, the stick's network question: why the dom0 cannot
 * use network function ADDR, in F5's words (dev_net_why on the box as
 * the dom0 holds it, gpu_net_line): "<address> <ids>: <why>"; nothing
 * when it can, its row allowed or not measured (allowed at install).
 * 0; 1 with no such network function.
 */
static int
cmd_nic(const char *addr)
{
	struct helper_net_card	c;
	char			line[128];
	size_t			g;
	uint32_t		why;
	int			with;

	if (dev_box_read(sysroot, NULL, &box) != 0) {
		warnx("survey: PCI devices unread");
		return (1);
	}
	dev_box_rows_by_id(&box);
	for (g = 0; g < box.ng && (strcmp(box.fn[box.g[g].fi].addr, addr) !=
	    0 || !gpu_is_net(&box.fn[box.g[g].fi])); g++)
		;
	if (g == box.ng) {
		warnx("survey: %s: no network function", addr);
		return (1);
	}
	why = dev_net_why(&box, g, &with);
	if (why < HELPER_NET_UPLINK_UNMEASURED) {
		dev_net_card(&box, g, with, &c);
		gpu_net_line(line, sizeof(line), why, &c);
		printf("%s\n", line);
	}
	return (0);
}

/*
 * The commands by name alone: each command's arguments are in its own
 * usage, said on its misuse, and in the manual, not copied here.
 */
static void
usage(void)
{
	fprintf(stderr,
	    "usage: swmtool <command> [<argument> ...]\n"
	    "  <command>: survey, plan, install, fill, update, update-boot, "
	    "add,\n"
	    "             update-root, open, close, points, unlock, passwd, "
	    "preboot,\n"
	    "             firmware, session, place, share, world, esp, "
	    "release, vm,\n"
	    "             kernel-verify, recover, totp, store, tt\n"
	    "command's usage: on misuse, and in man swmtool\n"
	    "swmtool help: what each command does\n");
}

/* A secret's line to ttd, by write(2): no stdio copy.  NULL none.  0, or -1. */
static int
tt_line(int s, const char *line)
{
	size_t	n;

	if (line == NULL)
		return (0);
	n = strlen(line);
	return (write(s, line, n) == (ssize_t)n && write(s, "\n", 1) == 1 ?
	    0 : -1);
}

/*
 * swmtool tt: byol's time travel, asked of ttd (bin/ttd/ttd.h) by one
 * command; ttd's answer copied out.  1 refused, 3 ttd not running.
 */
static int
cmd_tt(int argc, char **argv)
{
	static const struct {
		const char	*name;
		int		 argc;	/* 3: an argument after it */
	}				 cmds[] = {
		{ "status", 2 }, { "on", 2 }, { "off", 2 }, { "take", 2 },
		{ "delete", 2 }, { "mount", 3 }, { "umount", 3 }, { "back", 3 },
		{ "place", 3 }
	};
	struct sockaddr_un		 sun;
	char				 buf[8192], last[16] = "";
	char				*pass = NULL;
	char				 addr[KEYS_PLACE_ADDR_MAX];
	const char			*why;
	size_t				 i, len = 0;
	ssize_t				 n;
	int				 s, nl = 0, got = 0;

	for (i = 0; argc >= 2 && i < sizeof(cmds) / sizeof(cmds[0]); i++)
		if (strcmp(argv[1], cmds[i].name) == 0)
			break;
	if (i == sizeof(cmds) / sizeof(cmds[0]) || argc != cmds[i].argc ||
	    (argc == 3 && strchr(argv[2], '\n') != NULL) ||
	    strlen(argv[1]) + (argc == 3 ? 1 + strlen(argv[2]) : 0) + 1 >=
	    TTD_LINE) {
		fprintf(stderr,
		    "usage: swmtool tt status|on|off|take|delete\n"
		    "       swmtool tt mount|umount YYYYMMDDTHHZ\n"
		    "       swmtool tt back YYYYMMDDTHHZ|undo\n"
		    "       swmtool tt place DIR\n");
		return (2);
	}
	/*
	 * A place, a directory: its password, a new one, asked twice (a
	 * restore asks it).  stdin unbuffered: no stdio copy.
	 */
	if (strcmp(argv[1], "place") == 0) {
		(void)setvbuf(stdin, NULL, _IONBF, 0);
		if (place_dir_parse(argv[2], "", addr, sizeof(addr), &why) !=
		    0) {
			warnx("tt place: %s: %s", argv[2], why);
			return (2);
		}
		if ((pass = appliance_ask_password("the place", NULL)) == NULL)
			return (2);
	}
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, TTD_SOCKET, sizeof(sun.sun_path));
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(s, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		warn("tt: ttd (%s)", TTD_SOCKET);
		secret_free(pass);
		return (3);
	}
	if (dprintf(s, "%s%s%s\n", argv[1], argc == 3 ? " " : "",
	    argc == 3 ? argv[2] : "") < 0 || tt_line(s, pass) != 0) {
		warn("tt: ttd");
		secret_free(pass);
		(void)close(s);
		return (3);
	}
	secret_free(pass);
	(void)shutdown(s, SHUT_WR);
	/*
	 * The answer copied out as it comes (a status of many points is
	 * long), the start of its last line kept: a refusal's is "refused:".
	 */
	while ((n = read(s, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
		for (i = 0; i < (size_t)n; i++) {
			(void)putchar(buf[i]);
			if (buf[i] == '\n') {
				nl = 1;
				continue;
			}
			if (nl)
				len = 0;
			nl = 0;
			if (len < sizeof(last) - 1)
				last[len++] = buf[i];
			last[len] = '\0';
			got = 1;
		}
	(void)close(s);
	(void)fflush(stdout);
	if (!got) {
		warnx("tt: ttd gave no answer");
		return (3);
	}
	if (strncmp(last, "refused:", 8) == 0)
		return (1);
	/* A rollback staged: the ESP its root's kernels (byol_back_kernels). */
	return (strcmp(argv[1], "back") == 0 ? byol_back_kernels() : 0);
}

/*
 * swmtool store: byol's store made (the install's step,
 * provision_store_make), or opened, its root named or mounted, a staged
 * rollback cancelled or its kernels laid (the bare tt back's), closed,
 * by the script the stick and the initramfs run (plan_store_script,
 * install.h), for the install, rescue and the tests.
 */
static int
cmd_store(int argc, char **argv)
{
	const char	*av[PLAN_STORE_ARGV];
	char		*cv[PLAN_STORE_ARGV];
	struct secret	 k = { -1, NULL, 0, "" };
	const char	*v = argc >= 2 ? argv[1] : "";
	int		 i, want;

	if (strcmp(v, "make") == 0 || strcmp(v, "open") == 0 ||
	    strcmp(v, "attach") == 0)
		want = 6;
	else if (strcmp(v, "cancel") == 0 || strcmp(v, "mount") == 0)
		want = 5;
	else if (strcmp(v, "restore") == 0)
		want = 7;
	else if (strcmp(v, "dev") == 0 || strcmp(v, "close") == 0)
		want = 4;
	else if (strcmp(v, "kernels") == 0)
		want = 2;
	else
		want = -1;
	if (argc != want) {
		fprintf(stderr,
		    "usage: swmtool store make MAP NAME MNT UUID\n"
		    "       swmtool store restore MAP NAME MNT DIR HOUR\n"
		    "       swmtool store open|attach MAP NAME MNT "
		    "KEY|esp:DIR\n"
		    "       swmtool store cancel - - MNT\n"
		    "       swmtool store mount MAP NAME TARGET\n"
		    "       swmtool store dev MAP NAME\n"
		    "       swmtool store close NAME MNT|-\n"
		    "       swmtool store kernels\n");
		return (2);
	}
	/* A rollback staged (the bare tt back's): the ESP its kernels. */
	if (strcmp(v, "kernels") == 0)
		return (byol_back_kernels());
	if (strcmp(v, "make") == 0)
		return (provision_store_make(argv[2], argv[3], argv[4],
		    argv[5]) != 0);
	if (strcmp(v, "restore") == 0)
		return (byol_store_restore(argv[2], argv[3], argv[4], argv[5],
		    argv[6]) != 0);
	/*
	 * esp:DIR: the root key from DIR's keys.wrap by the password or the
	 * phrase on stdin, as the stick takes it (preboot_root_key), its
	 * memfd this process's: the script runs as a child, not exec'd.
	 */
	if (want == 6 && strncmp(argv[5], "esp:", 4) == 0) {
		if (preboot_root_key_stdin(argv[5] + 4, &k) != 0)
			return (1);
		plan_store_argv(av, v, argv[2], argv[3], argv[4], k.path);
		i = run_tool("store", av, NULL) != 0;
		secret_close(&k);
		return (i);
	}
	plan_store_argv(av, v, argv[2], argv[3], want >= 5 ? argv[4] : NULL,
	    want == 6 ? argv[5] : NULL);
	/* execv takes no const strings: its own copies, the process's last. */
	for (i = 0; av[i] != NULL; i++)
		if ((cv[i] = strdup(av[i])) == NULL)
			err(1, "strdup");
	cv[i] = NULL;
	execv("/bin/sh", cv);
	err(1, "/bin/sh");
}

static void
survey_usage(void)
{
	fprintf(stderr, "usage: swmtool survey [--json | --nic <address>]\n");
}

/*
 * swmtool help: each command a line, what it does, unlock and update
 * first (a new build, the one everyone runs), update-boot and
 * update-root last (each half alone); man swmtool, its examples.
 */
static void
help(void)
{
	printf("swmtool: appliance's tool, as root, from stick or "
	    "in rescue\n"
	    "  unlock USER               first, once: for open, points, "
	    "share, place,\n"
	    "                            totp, world\n"
	    "  update [RELEASE]          new build: boot image, then "
	    "every package\n"
	    "  add USER PKG...           install packages into USER's world\n"
	    "  open [--rw] USER          mount USER's world at /mnt/USER\n"
	    "  close USER                unmount it, locked again\n"
	    "  points USER               USER's home's points, by hour\n"
	    "  place init USER PLACE PATH  backup place for USER's home: "
	    "disk, NFS or SMB\n"
	    "  place show USER           where USER's place is, or none\n"
	    "  place phrase USER         world's recovery phrase, for "
	    "paper\n"
	    "  place list PLACE PATH USER  place's copies, by hour\n"
	    "  place open HOUR PLACE PATH USER  copy at /mnt/USER/place\n"
	    "  place restore HOUR PLACE PATH USER  in rescue: USER's home "
	    "back from copy\n"
	    "  place world PLACE PATH USER  dead box's world "
	    "on this new install\n"
	    "  esp restore               in rescue: dead ESP made again from "
	    "twin\n"
	    "  store make MAP NAME MNT UUID  byol, install's: store on MAP, "
	    "root in it\n"
	    "  store restore MAP NAME MNT DIR HOUR  byol, restore's: "
	    "store, root from place\n"
	    "  store open MAP NAME MNT KEY  byol: store at MNT, root as "
	    "NAME-root by KEY\n"
	    "  store attach MAP NAME MNT KEY  byol: open's, MAP known a "
	    "store\n"
	    "  store dev MAP NAME        byol: root's device\n"
	    "  store mount MAP NAME DIR  byol: root mounted at DIR\n"
	    "  store close NAME MNT      byol: root unmapped, store "
	    "unmounted\n"
	    "  tt status|on|off|take|delete  byol: time travel (ttd): points, "
	    "on, off\n"
	    "  tt mount|umount HOUR      byol: point at /points/HOUR, or no "
	    "more\n"
	    "  tt back HOUR|undo         byol: next boot boots that point, or "
	    "root before\n"
	    "  tt place DIR              byol: a directory you mounted made "
	    "its place\n"
	    "  passwd                    change world's password\n"
	    "  preboot passwd USER       byol: change byol password, "
	    "login's, boot's\n"
	    "                            and disk's\n"
	    "  preboot make ESP USER DEV KBD\n"
	    "                            byol's boot keys (installer's)\n"
	    "  preboot tpm on|off|seal   byol: TPM opens disk, or "
	    "not; seal each kernel\n"
	    "  preboot tpm password [off]\n"
	    "                            byol: TPM and password "
	    "open disk, or not\n"
	    "  preboot tpm phrase        byol: recovery phrase again\n"
	    "  recover                   byol: TPM refused; recovery "
	    "phrase, new password\n"
	    "  session [list|dump]       sessions (world's, byol's): list, "
	    "add, change, remove\n"
	    "  world                     add or remove world\n"
	    "  share join|part USER SES  session into world's share, "
	    "or out\n"
	    "  firmware scan|refresh     firmware this machine needs; "
	    "fetch it\n"
	    "  survey [--json]           what this machine has\n"
	    "  keyboard LAYOUT|-p|-b     console's keys: LAYOUT, plan's, box's\n"
	    "  plan [-B base] [-K kbd]   install's questions, answers "
	    "plan\n"
	    "  install PLAN              lay down what PLAN describes\n"
	    "  fill root|byol|home|...   install's step: root, home, "
	    "share\n"
	    "  preboot tpm ready         install's step: byol's TPM slot, "
	    "nothing sealed\n"
	    "  preboot tpm password --root DIR --luks DEV\n"
	    "                            install's step: byol's TPM and "
	    "password, at first seal\n"
	    "  kernel-verify FLAVOR [DIR]\n"
	    "                            VM kernel or archive checked as "
	    "launcher will\n"
	    "  release sign              sign kernel or stub as "
	    "release\n"
	    "  totp on|off               loader and login codes: dom0's "
	    "from stick, byol's\n"
	    "                            on byol, after preboot tpm "
	    "password\n"
	    "  update-boot [RELEASE]     boot image alone\n"
	    "  update-root USER          USER's packages alone\n"
	    "  vm list|top               byol: VMs, qemu under runit; "
	    "live with top\n"
	    "  vm start|stop|restart NAME\n"
	    "                            byol: run VM, or not\n"
	    "  vm console|enable|disable|pass NAME\n"
	    "                            byol: console; at boot or not; "
	    "password\n"
	    "  vm create|clone|rm NAME   byol: VM from base image\n"
	    "  vm image list|rm          byol: base images\n"
	    "  vm image build OS         byol: base image: void, fedora-45, "
	    "openbsd-8.0\n"
	    "  ct list                   byol: containers, Void roots under "
	    "runit\n"
	    "  ct start|stop|restart NAME\n"
	    "                            byol: run container, or not\n"
	    "  ct console|enable|disable|pass NAME\n"
	    "                            byol: console; at boot or not; "
	    "password\n"
	    "  ct exec NAME [COMMAND]    byol: command as container's root\n"
	    "  ct create|clone|rm NAME   byol: container from image\n"
	    "  ct image list|rm          byol: images\n"
	    "  ct image build void       byol: image, Void root\n"
	    "  lan0-link                 byol's service: lan0 follows "
	    "NIC's carrier\n"
	    "  vmnat                     byol's service: VMs' NAT bridge, "
	    "vmnat0\n"
	    "Most take --passwords FILE, --esp DEV and --repo URL; "
	    "man swmtool: examples.\n");
}

int
main(int argc, char **argv)
{
	const char	*nic = NULL;
	int		 i, nul;

	/* A container's lan0 DHCP engine (ct_run.c): it never returns. */
	net_dhcp_engine_main(argc, argv);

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
			else if (strcmp(argv[i], "--nic") == 0 &&
			    i + 1 < argc)
				nic = argv[++i];
			else if (strcmp(argv[i], "--sys") == 0 &&
			    i + 1 < argc && survey_sys_ok())
				sysroot = argv[++i];
			else {
				survey_usage();
				return (2);
			}
		}
		if (nic != NULL && want_json) {
			survey_usage();
			return (2);
		}
		return (nic != NULL ? cmd_nic(nic) : cmd_survey());
	}
	if (strcmp(argv[1], "install") == 0)
		return (cmd_install(argc - 1, argv + 1));
	if (strcmp(argv[1], "plan") == 0)
		return (cmd_plan(argc - 1, argv + 1));
	if (strcmp(argv[1], "keyboard") == 0)
		return (cmd_keyboard(argc - 1, argv + 1));
	if (strcmp(argv[1], "fill") == 0)
		return (cmd_fill(argc - 1, argv + 1));
	if (strcmp(argv[1], "store") == 0)
		return (cmd_store(argc - 1, argv + 1));
	if (strcmp(argv[1], "tt") == 0)
		return (cmd_tt(argc - 1, argv + 1));
	if (strcmp(argv[1], "update") == 0 ||
	    strcmp(argv[1], "update-boot") == 0)
		return (cmd_upgrade(argc - 1, argv + 1));
	if (strcmp(argv[1], "firmware") == 0)
		return (cmd_firmware(argc - 1, argv + 1));
	if (strcmp(argv[1], "totp") == 0)
		return (cmd_totp(argc - 1, argv + 1));
	if (strcmp(argv[1], "passwd") == 0)
		return (cmd_passwd(argc - 1, argv + 1));
	if (strcmp(argv[1], "esp") == 0)
		return (cmd_esp(argc - 1, argv + 1));
	if (strcmp(argv[1], "preboot") == 0)
		return (cmd_preboot(argc - 1, argv + 1));
	if (strcmp(argv[1], "kernel-verify") == 0)
		return (cmd_kernel_verify(argc - 1, argv + 1));
	if (strcmp(argv[1], "release") == 0)
		return (cmd_release(argc - 1, argv + 1));
	if (strcmp(argv[1], "add") == 0 || strcmp(argv[1], "open") == 0 ||
	    strcmp(argv[1], "close") == 0 || strcmp(argv[1], "share") == 0 ||
	    strcmp(argv[1], "unlock") == 0 || strcmp(argv[1], "points") == 0 ||
	    strcmp(argv[1], "update-root") == 0)
		return (cmd_add(argc - 1, argv + 1));
	if (strcmp(argv[1], "place") == 0)
		return (cmd_place(argc - 1, argv + 1));
	if (strcmp(argv[1], "recover") == 0)
		return (cmd_recover(argc - 1, argv + 1));
	if (strcmp(argv[1], "session") == 0)
		return (cmd_session(argc - 1, argv + 1));
	if (strcmp(argv[1], "world") == 0)
		return (cmd_world(argc - 1, argv + 1));
	if (strcmp(argv[1], "vm") == 0)
		return (cmd_vm(argc - 1, argv + 1));
	if (strcmp(argv[1], "ct") == 0)
		return (cmd_ct(argc - 1, argv + 1));
	if (strcmp(argv[1], "lan0-link") == 0)
		return (cmd_lan0_link(argc - 1, argv + 1));
	if (strcmp(argv[1], "vmnat") == 0)
		return (cmd_vmnat(argc - 1, argv + 1));

	usage();
	return (2);
}
