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

/* The hand-off's probe of a held GPU.  See mon_probe.h. */

#include "lib/libsession/mon_probe.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/session.h"	/* session_now_ms */
#include "lib/libsession/sysfs.h"
#include "lib/libdigest/sha256.h"

#include <sys/ioctl.h>

#include <linux/vfio.h>

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

/* The command register, and its Memory Space Enable. */
#define CFG_COMMAND		0x04
#define CMD_MEMORY		0x0002
/* Devices a hot-reset answer may list. */
#define HOT_MAX			16

static int
real_ioctl(int fd, unsigned long req, void *arg)
{
	return (ioctl(fd, req, arg));
}

void
mon_text_addv(char *text, size_t len, const char *fmt, va_list ap)
{
	size_t	n = strlen(text);

	if (n != 0 && n + 2 < len) {
		(void)strlcpy(text + n, "; ", len - n);
		n += 2;
	}
	if (n < len)
		(void)vsnprintf(text + n, len - n, fmt, ap);
}

void
mon_text_add(char *text, size_t len, const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	mon_text_addv(text, len, fmt, ap);
	va_end(ap);
}

static void	note(struct mon_probe_ans *, const char *, ...)
		    __attribute__((__format__(__printf__, 2, 3)));

/* fmt appended to the answer's text. */
static void
note(struct mon_probe_ans *a, const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	mon_text_addv(a->text, sizeof(a->text), fmt, ap);
	va_end(ap);
}

/* Whether name is one of fn's. */
static int
card_fn(const char (*fn)[MON_PROBE_ADDR], size_t nfn, const char *name)
{
	size_t	i;

	for (i = 0; i < nfn; i++)
		if (strcmp(fn[i], name) == 0)
			return (1);
	return (0);
}

/* Step 3: each member of the group the card's, or a bridge.  1 or 0. */
static int
members_ok(const char *sysroot, const char (*fn)[MON_PROBE_ADDR], size_t nfn,
    int group, struct mon_probe_ans *a)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[PATH_MAX], v[32];
	int		 ok = 1;

	if (snprintf(p, sizeof(p), "%s/kernel/iommu_groups/%d/devices",
	    sysroot, group) >= (int)sizeof(p) || (d = opendir(p)) == NULL) {
		note(a, "members: unread");
		return (0);
	}
	while (ok && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || card_fn(fn, nfn, de->d_name))
			continue;
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s", sysroot,
		    de->d_name);
		if (sys_line(p, "class", v, sizeof(v)) != 0 ||
		    (strtoul(v, NULL, 16) >> 8) != 0x0604) {
			note(a, "members: %s is not the card's", de->d_name);
			ok = 0;
		}
	}
	(void)closedir(d);
	return (ok);
}

/*
 * Step 6: the hot-reset probe on dev: whether it reaches the card's
 * functions in this group alone.  1, 0, or -1 when it cannot be had.
 */
static int
hot_alone(const struct mon_vfio_ops *ops, int dev,
    const char (*fn)[MON_PROBE_ADDR], size_t nfn, int group,
    struct mon_probe_ans *a)
{
	union {
		struct vfio_pci_hot_reset_info	info;
		uint8_t				buf[sizeof(struct
						    vfio_pci_hot_reset_info) +
						    HOT_MAX * sizeof(struct
						    vfio_pci_dependent_device)];
	}				 u;
	struct vfio_pci_dependent_device *d;
	char				 addr[16];
	uint32_t			 i;
	int				 alone = 1;

	memset(&u, 0, sizeof(u));
	u.info.argsz = sizeof(u);
	if (ops->ioctl(dev, VFIO_DEVICE_GET_PCI_HOT_RESET_INFO, &u) != 0) {
		note(a, "hot reset: none (%s)", strerror(errno));
		return (-1);
	}
	if (u.info.count > HOT_MAX) {
		note(a, "hot reset: %u devices, past %d", u.info.count,
		    HOT_MAX);
		return (-1);
	}
	for (i = 0; i < u.info.count; i++) {
		d = &u.info.devices[i];
		(void)snprintf(addr, sizeof(addr), "%04x:%02x:%02x.%x",
		    d->segment, d->bus, d->devfn >> 3, d->devfn & 7);
		if (!card_fn(fn, nfn, addr) || (int)d->group_id != group) {
			note(a, "hot reset: reaches %s", addr);
			alone = 0;
		}
	}
	note(a, "hot reset: %u devices, %s", u.info.count, alone ?
	    "the card alone" : "not alone");
	return (alone);
}

/* Steps 8 and 9: the ROM's source, its bytes into a's digest and walk. */
static void
rom_read(const char *sysroot, const struct mon_vfio_ops *ops, int dev,
    const char *gpu, struct mon_probe_ans *a)
{
	struct vfio_region_info	 cfg, rom;
	struct sha256_ctx	 c;
	unsigned long long	 lo = 1, hi = 0, fl;
	uint8_t			*buf = NULL;
	uint16_t		 cmd;
	char			 p[PATH_MAX], line[128];
	FILE			*f;
	uint64_t		 off;
	ssize_t			 n;
	int			 i;

	/*
	 * The seventh line of resource, the ROM BAR: a start of 0, or the
	 * shadow flag (x86's video fixup, IORESOURCE_ROM_SHADOW), is the
	 * firmware's boot copy that VFIO would serve, never the card's.  No
	 * line read: unreadable.
	 */
	i = 0;
	if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/resource", sysroot,
	    gpu) < (int)sizeof(p) && (f = fopen(p, "re")) != NULL) {
		for (; i < 7 && fgets(line, sizeof(line), f) != NULL; i++)
			;
		(void)fclose(f);
	}
	if (i != 7 || sscanf(line, "%llx %llx %llx", &lo, &hi, &fl) != 3) {
		note(a, "rom: its resource line unread");
		a->rom = MON_ROM_UNREAD;
		return;
	}
	a->read.src = lo == 0 || (fl & GPU_ROM_SHADOW) ? GPU_ROM_SRC_BOOT :
	    GPU_ROM_SRC_CARD;
	/* Memory Space Enable, through VFIO's config region: VFIO serves. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.argsz = sizeof(cfg);
	cfg.index = VFIO_PCI_CONFIG_REGION_INDEX;
	if (ops->ioctl(dev, VFIO_DEVICE_GET_REGION_INFO, &cfg) != 0 ||
	    ops->pread(dev, &cmd, sizeof(cmd), (off_t)(cfg.offset +
	    CFG_COMMAND)) != (ssize_t)sizeof(cmd)) {
		note(a, "rom: config unread");
		a->rom = MON_ROM_UNREAD;
		return;
	}
	cmd |= CMD_MEMORY;
	if (ops->pwrite(dev, &cmd, sizeof(cmd), (off_t)(cfg.offset +
	    CFG_COMMAND)) != (ssize_t)sizeof(cmd)) {
		note(a, "rom: Memory Space Enable not written");
		a->rom = MON_ROM_UNREAD;
		return;
	}
	memset(&rom, 0, sizeof(rom));
	rom.argsz = sizeof(rom);
	rom.index = VFIO_PCI_ROM_REGION_INDEX;
	if (ops->ioctl(dev, VFIO_DEVICE_GET_REGION_INFO, &rom) != 0) {
		note(a, "rom: its region unread: %s", strerror(errno));
		a->rom = MON_ROM_UNREAD;
		return;
	}
	if (rom.size == 0 || !(rom.flags & VFIO_REGION_INFO_FLAG_READ)) {
		note(a, "rom: no ROM image");
		a->rom = MON_ROM_NONE;
		a->read.src = GPU_ROM_SRC_NONE;
		return;
	}
	a->bar = rom.size;
	if (rom.size > GPU_ROM_MAX) {
		note(a, "rom: %llu bytes, past GPU_ROM_MAX",
		    (unsigned long long)rom.size);
		a->rom = MON_ROM_UNREAD;
		return;
	}
	if ((buf = malloc(rom.size)) == NULL) {
		note(a, "rom: no memory for %llu bytes",
		    (unsigned long long)rom.size);
		a->rom = MON_ROM_UNREAD;
		return;
	}
	sha256_init(&c);
	for (off = 0; off < rom.size; off += (uint64_t)n) {
		n = ops->pread(dev, buf + off, rom.size - off < MON_PROBE_READ ?
		    rom.size - off : MON_PROBE_READ, (off_t)(rom.offset + off));
		if (n <= 0) {
			note(a, "rom: short at %llu of %llu",
			    (unsigned long long)off,
			    (unsigned long long)rom.size);
			a->rom = MON_ROM_UNREAD;
			free(buf);
			return;
		}
		sha256_update(&c, buf + off, (size_t)n);
	}
	sha256_final(&c, a->read.sha);
	a->read.len = rom.size;
	a->read.watched = gpu_rom_walk(buf, rom.size);
	a->rom = MON_ROM_OK;
	note(a, "rom: %s, %llu bytes, %llu watched, %02x%02x%02x%02x%02x%02x"
	    "%02x%02x", gpu_rom_src_words(a->read.src),
	    (unsigned long long)a->read.len,
	    (unsigned long long)a->read.watched, a->read.sha[0],
	    a->read.sha[1], a->read.sha[2], a->read.sha[3], a->read.sha[4],
	    a->read.sha[5], a->read.sha[6], a->read.sha[7]);
	free(buf);
}

void
mon_probe_run(const char *sysroot, const char (*fn)[MON_PROBE_ADDR],
    size_t nfn, int group, int reset, int container, int grp,
    const struct mon_vfio_ops *vops, struct mon_probe_ans *a)
{
	struct mon_vfio_ops	ops;
	struct vfio_group_status st;
	struct vfio_device_info	info;
	char			p[PATH_MAX], v[8];
	uint64_t		t0;
	int			dev[MON_PROBE_FNS], attached = 0, r;
	size_t			i, nd = 0;

	memset(a, 0, sizeof(*a));
	ops.ioctl = vops != NULL && vops->ioctl != NULL ? vops->ioctl :
	    real_ioctl;
	ops.pread = vops != NULL && vops->pread != NULL ? vops->pread : pread;
	ops.pwrite = vops != NULL && vops->pwrite != NULL ? vops->pwrite :
	    pwrite;
	a->code = MON_PROBE_FAIL;
	if (nfn == 0 || nfn > MON_PROBE_FNS)
		return;
	t0 = session_now_ms();
	/* 3: the members. */
	if (!members_ok(sysroot, fn, nfn, group, a))
		a->refused |= 1U << GPU_GATE_GROUP;
	/* 4: the attach, no memory mapped: the domain is empty. */
	memset(&st, 0, sizeof(st));
	st.argsz = sizeof(st);
	if (ops.ioctl(grp, VFIO_GROUP_GET_STATUS, &st) != 0 ||
	    !(st.flags & VFIO_GROUP_FLAGS_VIABLE)) {
		note(a, "the group is not viable");
		goto out;
	}
	if (ops.ioctl(grp, VFIO_GROUP_SET_CONTAINER, &container) != 0) {
		note(a, "the attach: %s", strerror(errno));
		goto out;
	}
	attached = 1;
	r = VFIO_TYPE1v2_IOMMU;
	if (ops.ioctl(container, VFIO_SET_IOMMU, (void *)(uintptr_t)r) != 0) {
		/* EPERM: no interrupt remapping (vfio_iommu_type1.c). */
		note(a, "the IOMMU: %s", strerror(errno));
		if (errno == EPERM)
			a->refused |= 1U << GPU_GATE_IRQ;
		goto out;
	}
	(void)snprintf(p, sizeof(p), "%s/module/vfio_iommu_type1/parameters",
	    sysroot);
	if (sys_line(p, "allow_unsafe_interrupts", v, sizeof(v)) != 0 ||
	    strcmp(v, "N") != 0) {
		note(a, "allow_unsafe_interrupts reads '%s'", v);
		a->refused |= 1U << GPU_GATE_IRQ;
	} else
		a->proven |= 1U << GPU_GATE_IRQ;
	note(a, "attached in %llu ms",
	    (unsigned long long)(session_now_ms() - t0));
	/* 5: each function's device; with FLR, its reset flag. */
	for (i = 0; i < nfn; i++) {
		if ((dev[nd] = ops.ioctl(grp, VFIO_GROUP_GET_DEVICE_FD,
		    (void *)fn[i])) < 0) {
			note(a, "%s: no device: %s", fn[i], strerror(errno));
			goto out;
		}
		nd++;
		memset(&info, 0, sizeof(info));
		info.argsz = sizeof(info);
		if (ops.ioctl(dev[nd - 1], VFIO_DEVICE_GET_INFO, &info) != 0) {
			note(a, "%s: no info", fn[i]);
			goto out;
		}
		if (reset == GPU_RESET_FLR &&
		    !(info.flags & VFIO_DEVICE_FLAGS_RESET)) {
			note(a, "%s: no reset flag after its open", fn[i]);
			a->refused |= 1U << GPU_GATE_RESET;
		}
	}
	/* 6: the hot-reset probe; for a bus-only card, it decides check 5. */
	r = hot_alone(&ops, dev[0], fn, nfn, group, a);
	a->alone = r == 1;
	if (reset == GPU_RESET_BUS && r != 1)
		a->refused |= 1U << GPU_GATE_RESET;
	if (reset == GPU_RESET_HCRST)
		note(a, "reset: the VMM's HCRST");
	if (!(a->refused & (1U << GPU_GATE_RESET)))
		a->proven |= 1U << GPU_GATE_RESET;
	/* 7: ATS Control, for the log: check 8 was decided at boot. */
	for (i = 0; i < nfn; i++)
		if (snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/config",
		    sysroot, fn[i]) < (int)sizeof(p) &&
		    (gpu_cfg_bridge(p, NULL) & GPU_CFG_ATS_ON))
			a->ats |= (uint8_t)(1U << i);
	/* 8 and 9: the ROM. */
	rom_read(sysroot, &ops, dev[0], fn[0], a);
	a->code = MON_PROBE_DONE;
	note(a, "probed in %llu ms",
	    (unsigned long long)(session_now_ms() - t0));
out:
	/* 10: the detach; the devices' close resets each function. */
	for (i = 0; i < nd; i++)
		(void)close(dev[i]);
	if (attached)
		(void)ops.ioctl(grp, VFIO_GROUP_UNSET_CONTAINER, NULL);
}
