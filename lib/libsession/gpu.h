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
 * gpu -- the PCI functions and the GPUs among them, as sysfs shows them
 * under a sysroot (/sys, or a test's fake tree): the scan, the display
 * GPU, and a hold read back.  Plain attributes only, which any user can
 * read, so any caller, unprivileged too, can use it.  Reads only; the
 * writes (hold, release) are privsep.c's.
 */

#ifndef _GPU_H_
#define _GPU_H_

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/gpu_rom.h"

/* gpu_fn's parent when it is not an index. */
#define GPU_PARENT_ROOT		-1	/* on a host bridge's root bus */
#define GPU_PARENT_UNKNOWN	-2	/* no bridge found in the scan */

/* A GPU's PCI base class: a display, or a processing accelerator. */
#define GPU_CLASS_DISPLAY	0x03
#define GPU_CLASS_ACCEL		0x12
/* A network function's: its unit is its IOMMU group, not a card. */
#define GPU_CLASS_NETWORK	0x02
/* A serial bus controller's, an xHCI's: its unit is its group too. */
#define GPU_CLASS_SERIAL	0x0c
/*
 * Its base and subclass when wired (Ethernet).  Any other is "other":
 * 0x0280 is Wi-Fi only with a wireless driver, and the dom0 binds none.
 */
#define GPU_NET_WIRED		0x0200

/* A PCI function. */
struct gpu_fn {
	char		addr[16];	/* dddd:bb:dd.f */
	unsigned int	vendor;
	unsigned int	device;
	unsigned int	cls;		/* 24 bits */
	int		cls_ok;		/* 0: the class could not be read */
	int		group;		/* its IOMMU group, -1 for none */
	int		parent;		/* its bridge's index, GPU_PARENT_* */
	int		boot;		/* in the display GPU's slot */
	int		held;
	char		drv[NAME_MAX + 1];	/* "" for none */
};

/* A display or accelerator function (cls 0, none, when not read). */
int	gpu_is_gpu(const struct gpu_fn *f);
/* A network function (cls 0, none, when not read). */
int	gpu_is_net(const struct gpu_fn *f);
/* An xHCI, by its whole class (cls 0, none, when not read). */
int	gpu_is_usb(const struct gpu_fn *f);
/* The VM role a function goes to: GPU_ROLE_NET, GPU_ROLE_DEV, else GUEST. */
int	gpu_role_of(const struct gpu_fn *f);
/* A function of gpu's card: its vendor's audio, USB-C or UCSI. */
int	gpu_is_card_fn(const struct gpu_fn *gpu, const struct gpu_fn *f);
/* Whether a is a PCI address as sysfs names one: "dddd:bb:dd.f". */
int	gpu_addr_ok(const char *a);
/* Same domain, bus and device: "dddd:bb:dd." */
int	gpu_same_slot(const char *a, const char *b);
/* The driver bound to addr into drv, "" for none. */
void	gpu_driver(const char *sysroot, const char *addr, char *drv,
	    size_t len);
/*
 * Every PCI function under sysroot, *n of them, each with its parent;
 * NULL when unreadable.  A function whose class cannot be read is kept,
 * cls_ok 0.  The caller frees it.
 */
struct gpu_fn	*gpu_scan(const char *sysroot, size_t *n);
/*
 * The display GPU: the function whose BAR holds the firmware framebuffer
 * (iomem's BOOTFB, iomem being /proc/iomem), else the boot VGA device;
 * every function in its slot marked boot.  Its index, or -1 for none.
 */
int	gpu_display(const char *sysroot, const char *iomem, struct gpu_fn *fn,
	    size_t n);
/*
 * f's hold read back: its driver_override is pci-stub and no driver but
 * pci-stub has it.  1 or 0.
 */
int	gpu_is_held(const char *sysroot, const struct gpu_fn *f);

/* The vendors the table names. */
#define PCI_VENDOR_INTEL	0x8086
#define PCI_VENDOR_NVIDIA	0x10de
#define PCI_VENDOR_AMD		0x1002
#define GPU_VENDOR_ANY		0xffff	/* a row's: never a real vendor */
/* Nvidia's first Turing device id (TU102 is 0x1e02, pci.ids). */
#define GPU_NV_TURING_FIRST	0x1e00

/* Where a GPU sits: a row's key, matched first. */
#define GPU_EXTERNAL		1	/* on Thunderbolt */
#define GPU_DISPLAY		2	/* the display GPU */
#define GPU_ONBOARD		3	/* held, on a root bus */
#define GPU_SECOND		4	/* held, behind a bridge */
#define GPU_NET			5	/* a network function, not on Thunderbolt */
#define GPU_USB			6	/* an xHCI, not on Thunderbolt: dev.vm's */
#define GPU_HERE		7	/* no device: dev_box_here's alone */

/* The paths, a set in a row; one in a pick. */
#define GPU_NONE		0x00	/* the guest draws with its CPU */
#define GPU_NCTX		0x01	/* native context */
#define GPU_VENUS		0x02
#define GPU_VFIO		0x04	/* the whole GPU */
#define GPU_SRIOV		0x08	/* the tree never gives it */
#define GPU_GFXVM		0x10	/* Venus through the gfx VM */
#define GPU_PATHS		5	/* a GPU's rows, one per path */

/* A row's state. */
#define GPU_ALLOWED		1	/* measured, and on */
#define GPU_EXCLUDED		2	/* measured or by policy, refused */
#define GPU_IMPOSSIBLE		3	/* the kernel cannot do it */
#define GPU_UNMEASURED		4	/* "none": not measured, so off */
#define GPU_DEFERRED		5	/* out of scope for now */

/* A held row's driver list: the empty driver a held GPU reads. */
extern const char *const	gpu_drv_held[];
#define GPU_DRV_HELD		gpu_drv_held

/*
 * One row of the GPU table.  It matches a GPU by where it sits,
 * its vendor, its device id (ids, nids of them, no sentinel; else lo to
 * hi) and the driver bound (drv, NULL-terminated; every row has one).
 */
struct gpu_row {
	uint16_t		 vendor;	/* PCI_VENDOR_*, or ANY */
	const uint16_t		*ids;		/* exact device ids, or NULL */
	size_t			 nids;
	uint16_t		 lo, hi;	/* else a device id range */
	uint8_t			 where;		/* GPU_DISPLAY, ... */
	const char *const	*drv;
	uint8_t			 paths;		/* GPU_NCTX | GPU_VENUS ... */
	uint8_t			 state;		/* GPU_ALLOWED, ... */
	const char		*gpu;		/* the doc's GPU column */
	const char		*why;		/* the doc's measured column */
	/*
	 * NVIDIA's GSP firmware family the card's driver loads, the
	 * gpu-fw-<fw> archive's: "ga10x" (Ampere, Ada, Hopper,
	 * Blackwell) or "tu10x" (Turing, GA100), as
	 * kernel-open/common/inc/nv-firmware.h says; NULL for a row no
	 * VM is given whole.
	 */
	const char		*fw;
};
extern const struct gpu_row	gpu_rows[];
extern const size_t		gpu_nrows;
/*
 * The table's last row, "Network card measured on this box": no device
 * matches it (GPU_HERE); dev_box_here puts it in a NIC's VFIO slot.
 */
extern const struct gpu_row *const	gpu_row_here;
/* A TEST release's: qemu's e1000e given whole (GPU_TEST_NIC); said at boot. */
extern const int		gpu_test_nic;

/* An id list copied from the kernel's macro, for check-gpu-ids. */
struct gpu_idlist {
	const char	*macro;		/* "INTEL_TGL_IDS" */
	const uint16_t	*ids;
	size_t		 nids;
};
extern const struct gpu_idlist	gpu_idlists[];
extern const size_t		gpu_nidlists;

/*
 * The box's verdict: every code but GPU_BOX_READ gives no VM a whole GPU;
 * GPU_BOX_SHARED gives the display GPU's shared paths (native context)
 * alone: no screen VM, no gfx VM, nothing held.
 */
#define GPU_BOX_NOT_PID1	0	/* no hold: a test's init */
#define GPU_BOX_NO_STUB		1	/* no pci-stub: GPUs not held */
#define GPU_BOX_SCAN_FAILED	2	/* the PCI devices unreadable */
#define GPU_BOX_NO_DISPLAY	3	/* no display GPU found */
#define GPU_BOX_READ		4	/* GPUs read */
#define GPU_BOX_SHARED		5	/* read, none held: byol's */
#define GPU_BOX_MAX		GPU_BOX_SHARED

#define DEV_MAX			16
#define GPU_GATE_NOT_RUN	255	/* first: the gate has not run */
/* The gate's checks, bits 1 to 8 of fails and unproven; bit 0 is none. */
#define GPU_CHECKS		0x01fe

struct dev_box;

/* A check's result. */
#define GPU_PASS		0
#define GPU_FAIL		1
#define GPU_UNPROVEN		2

/* The checks: bit N of fails and unproven. */
#define GPU_GATE_HELD		1
#define GPU_GATE_TRANSLATE	2
#define GPU_GATE_IRQ		3
#define GPU_GATE_DIRECT		4
#define GPU_GATE_RESET		5
#define GPU_GATE_FIXED		6
#define GPU_GATE_GROUP		7
#define GPU_GATE_ATS		8
/* The checks only a hold answers: whether held, its slot's held too. */
#define GPU_GATE_BY_HOLD	((1U << GPU_GATE_HELD) | (1U << GPU_GATE_GROUP))

/*
 * How a unit is reset (check 5, and the hand-off's take, probe and hold):
 * its bridge's secondary bus reset, each function's FLR, or, one xHCI
 * function alone on a root bus, its class's, the VMM's HCRST at each
 * start (vmm/vfio.c xhci_reset).
 */
#define GPU_RESET_FLR		0
#define GPU_RESET_BUS		1
#define GPU_RESET_HCRST		2

/*
 * The driver the gate reads back on a held GPU's card (checks 1 and 7):
 * pci-stub's in every state of the cycle but "ready", vfio-pci's there.
 */
#define GPU_EXPECT_STUB		0	/* override pci-stub, no driver */
#define GPU_EXPECT_VFIO		1	/* override and driver vfio-pci */

/* Why check 7 failed: its words. */
#define GPU_WHY7_NONE		0
#define GPU_WHY7_SHARED		1	/* "shared" */
#define GPU_WHY7_TOPOLOGY	2	/* "topology changed since boot" */
#define GPU_TOPO_LINE		128

/* Check 8 passes on a pci= option that begins with this. */
#define GPU_CMDLINE_NOATS	"noats"

/*
 * What a function's config space says (gpu_cfg_bridge): a bridge's for
 * check 6, a GPU's ATS for F9.
 */
#define GPU_CFG_HOTPLUG		0x01	/* a slot, hot-plug capable */
#define GPU_CFG_SHPC		0x02	/* the SHPC capability */
#define GPU_CFG_TBT		0x04	/* the Thunderbolt VSEC (id 0x1234) */
#define GPU_CFG_BAD		0x08	/* unreadable, short, a bad pointer */
#define GPU_CFG_ATS		0x10	/* the ATS capability */
#define GPU_CFG_ATS_ON		0x20	/* ATS enabled (ATS Control) */

/* The bridges on one GPU's path kept, the root port last. */
#define GPU_BRIDGES		8

struct gpu_bridge {
	char		addr[16];
	unsigned int	vendor, device;
	uint8_t		cfg;		/* GPU_CFG_* */
};

/* A group's members kept at boot, for check 7's compare. */
#define GPU_MEMBERS		16

/* One GPU's fixed facts, read once before the hold (dev_box_facts). */
struct gpu_facts {
	struct gpu_bridge	br[GPU_BRIDGES];
	size_t			nbr;
	uint8_t			cfg;	/* every bridge's GPU_CFG_*, or'd */
	uint8_t			direct;	/* a direct region, or unreadable */
	/*
	 * Check 8 at boot: every card function's GPU_CFG_ATS, or
	 * GPU_CFG_BAD for one whose config space did not read, or'd.
	 */
	uint8_t			ats;
	/* Its group's members at boot; mem_bad: unread, or past the max. */
	char			mem[GPU_MEMBERS][16];
	size_t			nmem;
	uint8_t			mem_bad;
};

/*
 * A function's config space, the file at path: the bits check 6 needs
 * of a bridge, ATS's of a GPU, or GPU_CFG_BAD.  Each dword is read
 * once, through one bounded accessor; *reads, when not NULL, counts the
 * dwords read.
 */
uint8_t	gpu_cfg_bridge(const char *path, size_t *reads);
/*
 * Whether the command line in file cmdline holds a pci= option that
 * begins with GPU_CMDLINE_NOATS.  1 or 0; 0 for a NULL cmdline.
 */
int	gpu_cmdline_noats(const char *cmdline);
/*
 * The gate's fixed facts for every GPU of the box but the display: each
 * bridge on its path, its group's reserved regions; for the box, whether
 * interrupt remapping is live, the IOMMU is AMD-Vi, and check 8's word.
 * GPU_EXTERNAL for a GPU behind an Intel bridge with the Thunderbolt
 * VSEC.  Root's work: the monitor's (PID 1 on dom0), before the hold.
 */
void	dev_box_facts(const char *sysroot, const char *cmdline,
	    struct dev_box *box);

struct gpu_check {
	uint8_t		 code;		/* GPU_GATE_* */
	const char	*words;		/* F9's and the alert's */
	const char	*unproven;	/* F9's words when unproven, or NULL */
	int		(*fn)(const char *sysroot, const struct dev_box *box,
			    size_t g);	/* GPU_PASS, GPU_FAIL, GPU_UNPROVEN */
};
extern const struct gpu_check	gpu_checks[];
extern const size_t		gpu_nchecks;
/*
 * Every check on GPU g of the box, its card read back on the driver
 * expect names (GPU_EXPECT_*): its fails, unproven and first (the lowest
 * failed, 0 for none), and check 7's why.  The mutable facts re-read,
 * the topology compared with boot's.  The monitor's.
 */
void	gpu_gate(const char *sysroot, struct dev_box *box, size_t g,
	    int expect);
/* A check's words, check 7's by its why (GPU_WHY7_*). */
const char	*gpu_check_words(uint8_t code, uint8_t why7);
/*
 * The alert GPU g's gate raises at boot: ALERT_GPU_CHECK(first) when a
 * check failed and an allowed row would give it whole; else 0, none (no
 * path was lost, or only unproven checks).
 */
uint32_t	gpu_gate_alert(const struct dev_box *box, size_t g);

struct helper_gpu_status;
/*
 * The box as GPU_STATUS carries it (helper.h): codes, no words; each
 * network function's dev_net_state on the trunk's n NICs and the card
 * measuring (-1 none).
 */
void	gpu_status_pack(const struct dev_box *box, const int *trunk,
	    size_t n, int measuring, struct helper_gpu_status *s);
/*
 * Each GPU's own ATS in s, read from its config space under sysroot
 * (/sys) at the request: the capability, and whether the kernel
 * enabled it.  The monitor's, as root: past 64 bytes, config space is
 * root's.  GPU g with bit g of keep set may be in a reset, which holds
 * a config read till the device is ready (seconds): it is not read, and
 * its last reading in box stays.
 */
void	gpu_status_ats(const char *sysroot, struct dev_box *box,
	    uint32_t keep, struct helper_gpu_status *s);
/*
 * Whether s, as read off the wire, is a reply the compositor takes:
 * every code in range, every row in the table and in its path's slot,
 * no pad set, ats's bits known, each address one; drv cut to its last byte.  0, or -1.
 */
int	gpu_status_check(struct helper_gpu_status *s);

struct helper_gpu;

/*
 * F9's and the log's words for a GPU's hand-off cycle into buf: "ready",
 * "checking" (to check, taking, probing, holding), "in use by <guest>",
 * or "held: <reason>".
 */
struct dev_one;
void	gpu_hand_line(const struct dev_one *o, char *buf, size_t len);
/*
 * F9's words for a GPU's hand-off, from GPU_STATUS, into buf: as
 * gpu_hand_line's; a ROM reason adds where the ROM came from and how
 * much of it is watched, and the guest it was last given to; "" for a
 * GPU that never goes round the cycle.
 */
/*
 * F9's table's state of a GPU, from GPU_STATUS, a label: "display",
 * "released", "held: not in table", "held: no ROM", "ready: graphics",
 * "in use", "checking", ...
 */
void	gpu_hand_label(const struct helper_gpu *h, char *buf, size_t len);
void	gpu_hand_status_line(const struct helper_gpu *h, char *buf,
	    size_t len);
/*
 * h's row in the GPU table, F9's: its last path's that has one, or NULL.
 */
const struct gpu_row	*gpu_status_row(const struct helper_gpu *h);
/*
 * Whether F9 may ask to approve h's ROM: held for it, no record, a
 * changed ROM, or a record that does not open.  1 or 0.
 */
int	gpu_approvable(const struct helper_gpu *h);
/*
 * The first GPU in s that waits to be approved, and F9's line of it in
 * buf: its address, why it waits, and the keys.  Its index, or -1 and
 * buf "".
 */
int	gpu_approve_wait(const struct helper_gpu_status *s, char *buf,
	    size_t len);
/* GPU_APPROVE's answer (helper.h HELPER_APPROVE_*) in F9's words. */
const char	*gpu_approve_words(uint32_t code);
/* GPU_REVOKE's answer (helper.h HELPER_REVOKE_*) in F9's words. */
const char	*gpu_revoke_words(uint32_t code);
struct helper_gpu_roms;
/*
 * Whether r, as read off the wire, is a GPU_ROMS reply the compositor
 * takes: its status and count in range, no record with a status that
 * is not OK, each address one, each id 16 bits, each source known, no
 * pad set.  0, or -1.
 */
int	gpu_roms_check(struct helper_gpu_roms *r);

struct helper_gpu_hangs;
/*
 * F9's hang part, line k into buf: 0 the shared paths' state, 1 the
 * hangs by owner, 2 the records lost and the full resets, then the last
 * hangs, the newest first; with none this boot, "none this boot" and the
 * shared paths' state.  1, or 0 past its last line.
 */
int	gpu_hang_line(const struct helper_gpu_hangs *h, int k, char *buf,
	    size_t len);

/* The monitor's results at attach; NULL before. */
struct gpu_attach {
	uint16_t	proven;		/* bit N: check N proven at attach */
	uint16_t	refused;	/* bit N: check N refused at attach */
};

/*
 * A held GPU's hand-off cycle: every boot starts at "to check"; the take,
 * the probe, "ready"; or held for the boot with a reason.  3 and 4 are
 * not used.
 */
#define GPU_HAND_CHECK		0	/* to check */
#define GPU_HAND_TAKING		1
#define GPU_HAND_PROBING	2
#define GPU_HAND_READY		5	/* the monitor holds the descriptors */
#define GPU_HAND_HOLDING	6
#define GPU_HAND_HELD		7	/* hand_why */
#define GPU_HAND_IN_USE		8	/* a guest's VMM has the descriptors */
#define GPU_HAND_ENDED		9	/* its guest ended: the hold next */

/* Why a GPU is held for the boot. */
#define GPU_HELD_NONE		0
#define GPU_HELD_NO_RECORD	1	/* no recorded ROM */
#define GPU_HELD_ROM_CHANGED	2
#define GPU_HELD_ROM_CHANGED_VM	3	/* after its last guest */
#define GPU_HELD_ROM_UNREAD	4
#define GPU_HELD_RECORD_BAD	5	/* the record does not open */
#define GPU_HELD_RESET		6	/* reset failed */
#define GPU_HELD_SETUP		7	/* setup failed */
#define GPU_HELD_WEDGED		8	/* a child past HAND_REAP_MS */
#define GPU_HELD_TOPOLOGY	9	/* topology changed since boot */
#define GPU_HELD_REFUSED	10	/* hand_check refused at attach */
/* 11 is not used. */
#define GPU_HELD_LEFT		12	/* left on vfio-pci */
#define GPU_HELD_HANDOFF	13
#define GPU_HELD_GATE		14	/* the gate again: hand_check */
#define GPU_HELD_FD_LIVES	15	/* a descriptor outlives its VM */
#define GPU_HELD_TAKEN		16	/* taken by another */
#define GPU_HELD_USED		17	/* a guest had it: until power-off */
#define GPU_HELD_MEASURED	18	/* measured here: F5's approval waits */
#define GPU_HELD_MAX		18

/*
 * Who asks gpu_name for a device: a guest VM is named a GPU, the net VM
 * its NICs, dev.vm its xHCIs; vmm-gfx's and the gfx and screen VMs
 * never.
 */
#define GPU_ROLE_GUEST		0
#define GPU_ROLE_NET		1
#define GPU_ROLE_GFX		3
#define GPU_ROLE_DEV		4

/* One GPU or network function of the box. */
struct dev_one {
	size_t			 fi;		/* its index in box->fn[] */
	uint8_t			 where;		/* GPU_EXTERNAL, ... */
	const struct gpu_row	*row[GPU_PATHS];	/* per path, or NULL */
	uint8_t			 reset;		/* GPU_RESET_*, the gate's */
	uint16_t		 fails;		/* bit N: check N failed */
	uint16_t		 unproven;	/* bit N: check N not proven */
	uint8_t			 first;		/* lowest failed, 0, NOT_RUN */
	struct gpu_facts	 facts;		/* read before the hold */
	uint16_t		 boot_fails;	/* failed for the boot: kept */
	uint8_t			 expect;	/* GPU_EXPECT_*, last gate's */
	uint8_t			 why7;		/* GPU_WHY7_* */
	char			 topo[GPU_TOPO_LINE];	/* what changed */
	uint8_t			 hand;		/* GPU_HAND_* */
	uint8_t			 hand_why;	/* GPU_HELD_* */
	uint8_t			 hand_check;	/* the check refused, failed */
	uint16_t		 hand_said;	/* class 5's codes raised */
	struct gpu_attach	 hand_at;	/* the probe's proofs */
	struct gpu_rom_rec	 rom;		/* the last probe's reading */
	uint64_t		 rom_bar;	/* its ROM region's size */
	int			 ready[2];	/* container, group; -1 */
	uint8_t			 alone;		/* the probe: alone on its bus */
	uint8_t			 usb;		/* an xHCI's HELPER_USB_*, 0 */
	uint32_t		 end_alert;	/* raised after the hold */
	char			 user[GPU_ROM_SESSION];	/* given to, last */
	uint8_t			 ats;	/* GPU_CFG_*, GPU_STATUS's */
	const struct gpu_row	*release;	/* the VFIO row gpu_row_here
						 * stands in for, or NULL */
};

/* The box's GPUs and network functions. */
struct dev_box {
	struct gpu_fn	*fn;
	size_t		 n;
	int		 disp;		/* the display GPU's fn index, -1 */
	int		 box;		/* GPU_BOX_* */
	int		 nohold;	/* no hold runs on it: byol's */
	struct dev_one	 g[DEV_MAX];
	size_t		 ng, more;	/* GPUs kept; GPUs past DEV_MAX */
	int		 irq_remap;	/* some interrupt chip is IR- */
	int		 amd_vi;	/* the IOMMU is AMD-Vi */
	int		 noats;		/* check 8's word on the line */
};

/*
 * The box under sysroot: the scan, the display GPU (iomem's framebuffer,
 * or boot_vga's when iomem is NULL), and each GPU and network function,
 * the display first, GPU_EXTERNAL when its removable reads "removable".
 * 0, or -1 with box->box GPU_BOX_SCAN_FAILED.  Plain attributes only.
 */
int	dev_box_read(const char *sysroot, const char *iomem,
	    struct dev_box *box);
/*
 * Whether the box's device g may go to a VM at all: the box read, or, for
 * a network function, read with no display GPU found.  That holds every
 * GPU back, as one of them could be the display; a NIC is never the
 * display, and the net VM is its one role.  1 or 0.
 */
int	dev_box_usable(const struct dev_box *box, size_t g);
/*
 * Whether the box gives the display GPU's shared paths: read, held or
 * not (GPU_BOX_READ, GPU_BOX_SHARED).  1 or 0.
 */
int	dev_box_shares(const struct dev_box *box);
/* Unit g's where and its row per path, on drv as now read.  Pure. */
void	dev_box_unit_rows(struct dev_box *box, size_t g);
/* Each GPU's where and its row per path, on drv as now read.  Pure. */
void	dev_box_rows(struct dev_box *box);
/*
 * The rows a box read by another program would get: each GPU but the
 * display as the dom0 holds it (no driver), each network function held
 * as the dom0 holds it (dev_net_alone), then
 * dev_box_rows.  For a survey run outside the dom0 (swmtool), where
 * nothing is held.
 */
void	dev_box_rows_by_id(struct dev_box *box);
/*
 * A NIC measured on this box: on, its VFIO row becomes gpu_row_here,
 * allowed -- only a network function whose release row is "none" or
 * "deferred": the release's row wins over any other, -1.  Off, its
 * release row back.  0, or -1.
 */
int	dev_box_here(struct dev_box *box, size_t g, int on);
/* Whether g's VFIO row is gpu_row_here.  1 or 0. */
int	dev_box_is_here(const struct dev_box *box, size_t g);
/*
 * Whether g may be measured on this box: a held network function, its
 * box usable for it, its release row "none" or "deferred" (or already
 * here).  1 or 0.
 */
int	dev_box_measurable(const struct dev_box *box, size_t g);
/*
 * Whether NIC g may be allowed at install: the box read on the stick, its
 * facts (dev_box_facts) and its rows by id (dev_box_rows_by_id); a
 * network function on no Thunderbolt, its box usable for it, its release
 * row "none" or "deferred"; its IOMMU group read whole, each member but a
 * port a network function of its own card (its slot).  1 or 0.
 */
int	dev_box_installable(const struct dev_box *box, size_t g);
/*
 * The dom0's hold rule for network function g (net_hold_groups, as
 * dev_box_rows_by_id and dev_net_why read it): held only alone in an
 * IOMMU group, no member of it (dev_of_unit) but a network function; a
 * member whose class did not read is not one.
 * The lowest-address member that is not, in *with (-1 none).  1 alone,
 * else 0: *with names the sharer, -1 for no group at all.
 */
int	dev_net_alone(const struct dev_box *box, size_t g, int *with);
/*
 * dev.vm's rule for xHCI g's group (device_devvm_hold): each member
 * (dev_of_unit) an xHCI, a network function or a memory controller (the
 * xHCI's SRAM), its class read; never a companion controller, the
 * display GPU, a disk's controller or the chipset.  1, else 0 and the
 * lowest-address member that is not in *with (-1 for no group at all).
 */
int	dev_usb_alone(const struct dev_box *box, size_t g, int *with);
/*
 * How unit g resets (GPU_RESET_*), decided once by gpu_gate into its
 * reset, which check 5 and the hand-off read: FLR when each function
 * has it; else HCRST for one xHCI function alone on a root bus; else its
 * bridge's bus reset.
 */
int	dev_unit_reset(const char *sysroot, const struct dev_box *box,
	    size_t g);
/*
 * Why network function g goes to no VM (helper.h HELPER_NET_UPLINK_*,
 * UNREAD to NOT), in the order a NIC gets there: its box (unread, the
 * host's, no pci-stub), its group (dev_net_alone), its hold, its VFIO
 * row, its gate, its ROM; NOT past them all, held for its hand-off.  The
 * function its group shares in *with, -1.  One reason for F5's uplink and
 * Wi-Fi lines, the alert and the stick.
 */
uint32_t	dev_net_why(const struct dev_box *box, size_t g, int *with);
/*
 * Network function g's state, the one rule that a card is in the net VM:
 * MEASURING when it is the card measuring names (mon_nicm, -1 none), HELD
 * when one of the trunk's n NICs (trunk NULL, n 0: none runs), else
 * dev_net_why's and its with.  GPU_STATUS's, and F5's Wi-Fi card's.
 */
uint32_t	dev_net_state(const struct dev_box *box, const int *trunk,
		    size_t n, int measuring, size_t g, int *with);
/*
 * The network function F5's Wi-Fi line names, of the box's not wired
 * (GPU_NET_WIRED; the dom0 cannot tell Wi-Fi itself): the first of the
 * trunk's n NICs (trunk NULL, n 0: none runs), in its order, the net
 * VM's (-A's), else the lowest-address one.  Its index, or -1.
 */
int	dev_net_unwired(const struct dev_box *box, const int *trunk,
	    size_t n);
/*
 * A PCI class, the whole 24 bits, as one kind word: "usb", "wired",
 * "net"; F9 says "wifi" for each network function not wired.
 */
const char	*gpu_kind(unsigned int cls);
/* dev_net_why's words, HELD's too; NULL for any other code. */
const char	*gpu_net_words(uint32_t why);
/* An xHCI's place (helper.h HELPER_USB_*) in words; NULL for none. */
const char	*gpu_usb_words(uint32_t usb);
struct helper_net_card;
struct helper_net_status;
/*
 * Network function g as NET_STATUS carries it: address, ids, class; with,
 * dev_net_why's, the function its group shares (-1 none).
 */
void	dev_net_card(const struct dev_box *box, size_t g, int with,
	    struct helper_net_card *c);
/*
 * The trunk's NICs as NET_STATUS lists them: each network function of
 * fns, the VMM's -A list, in its order, its card into c and where the
 * VMM puts it in the net VM into at (VFIO_PLACE_AT).  How many, at most
 * VFIO_FN_MAX; none for a list vfio_place refuses.
 */
uint32_t	dev_net_trunk(const struct dev_box *box, const char *fns,
		    struct helper_net_card *c, uint32_t *at);
/*
 * A network function and why, into buf: "<addr> <vendor>:<device>:
 * <words>", GROUP's with " with <with> <kind>" when it has one.
 */
void	gpu_net_line(char *buf, size_t len, uint32_t why,
	    const struct helper_net_card *c);
/*
 * F5's Internet value when the uplink is off for its card's reason, and
 * F5's Wi-Fi value with no link, its label F5's: the card's address and
 * why, no ids; a card in the net VM's trunk that brings no link, "no
 * driver"; none, "no card"; the devices unread, "unknown".
 */
void	gpu_net_f5_off(const struct helper_net_status *s, char *buf,
	    size_t len);
void	gpu_net_f5_wifi(const struct helper_net_status *s, char *buf,
	    size_t len);
void	dev_box_free(struct dev_box *box);
/*
 * Whether fn[j] is in GPU g's unit: g itself; for a network function,
 * every member of its IOMMU group but a port; else in its slot one of
 * its vendor's card functions (the hold's rule, gpu_hold_slots).
 */
int	dev_of_unit(const struct dev_box *box, size_t g, size_t j);
/*
 * The function-level reset addr's reset_method names under sysroot:
 * "flr" when it has it, else "af_flr", else NULL (check 5; the take
 * writes the word back).
 */
const char	*gpu_flr(const char *sysroot, const char *addr);
/* A path's row slot, 0 to GPU_PATHS - 1, for one GPU_* path bit. */
int	gpu_path_slot(uint8_t path);

/*
 * The GSP family of GPU g's whole-GPU row (dev_box_rows first), or
 * NULL: no allowed VFIO row, or one that names none.
 */
const char	*gpu_fw_family(const struct dev_box *box, size_t g);
/* A row slot's path in the GPU table's words: "native context", ... */
const char	*gpu_path_words(size_t slot);
/* A state in the GPU table's words: "allowed", ..., "none". */
const char	*gpu_state_words(uint8_t state);

/* Why a named GPU was not given (gpu_pick's fell). */
#define GPU_FELL_UNPROVEN	0x10	/* | N: check N unproven */
#define GPU_FELL_NOT_RUN	0x20	/* the gate has not run */
#define GPU_FELL_ABSENT		0x21	/* no such GPU */
#define GPU_FELL_NOT_HELD	0x22
#define GPU_FELL_NO_ROW		0x23	/* no allowed VFIO row */
#define GPU_FELL_NO_BOX		0x24	/* a box gpu_tree takes none of */
/* The gfx VM's row is allowed, but no slot of a running one is free. */
#define GPU_FELL_GFXVM		0x25

/* A VM, from dom0's VM config, never from the guest. */
struct gpu_vm {
	const char	*gpu;		/* the held GPU named for it, or NULL */
	int		 nctx;		/* its image has native-context Mesa */
	/*
	 * The monitor's, never the config's: a gfx VM runs and a slot of it
	 * is free.
	 */
	int		 gfxvm;
};
struct gpu_pick {
	uint8_t			 path;	/* GPU_VFIO, NCTX, VENUS, NONE */
	uint8_t			 fell;	/* why a named GPU was not given */
	const struct gpu_row	*row;
	const char		*gpu;	/* GPU_VFIO's: its address */
};
/*
 * The GPU tree for one VM: the whole GPU, native context, the gfx
 * VM (Venus), none.  The gfx VM when the display GPU's row for it is
 * allowed and vm->gfxvm; with that row allowed and no slot, none and
 * pick->fell GPU_FELL_GFXVM.  Never the gfx VM on byol's shared box
 * (GPU_BOX_SHARED), where none starts.  No I/O.
 */
void	gpu_tree(const struct dev_box *box, const struct gpu_vm *vm,
	    const struct gpu_attach *at, struct gpu_pick *pick);
/*
 * The GPU the monitor names for a VM of role (GPU_ROLE_*), the one place
 * a VM is named a whole GPU: for a guest the first "ready" GPU by its
 * place in the box; for the net VM the first "ready" network function;
 * for any other role none.  Its index, or -1.  No I/O.
 */
int	gpu_name(const struct dev_box *box, int role);

/*
 * The DMAR table's flags byte (ACPI's DMA remapping table, offset 37),
 * from sysroot's firmware/acpi/tables/DMAR: 0 to 255, or -1 with no
 * table (no Intel IOMMU) or a short one.  GPU_DMAR_OPT_IN says the
 * firmware fenced DMA before the kernel took over.
 */
#define GPU_DMAR_OPT_IN		0x04	/* DMA_CTRL_PLATFORM_OPT_IN_FLAG */
int	gpu_dmar_flags(const char *sysroot);
/*
 * Whether the display GPU's gfx VM row is allowed: the monitor starts a
 * gfx VM, its display backend, only then.  1 or 0.  No I/O.
 */
int	gpu_gfxvm_allowed(const struct dev_box *box);
/*
 * The kernel release hang blame's forms are read for: the tree's pin,
 * kernel/upstream's, as uname says it, a release with no sublevel
 * ending ".0" (test_kernel_patches.sh holds the two together).  A
 * kernel of another release keeps the shared paths off.
 */
#define GPU_KERNEL_RELEASE	"7.3.8"

/*
 * Whether a VM's shared pick (native context, Venus, the gfx VM) is
 * given: the run-time gate passed and no trip.
 */
int	gpu_shared(int gate, int tripped);
/*
 * The alert for a shared pick not given (gpu_vmm_path's code): a trip's,
 * ALERT_GPU_HANGS_OFF, in place of ALERT_GPU_SHARED_OFF when a trip took
 * the paths off; else code as it is.
 */
uint32_t	gpu_shared_alert(int tripped, uint32_t code);

/*
 * The run-time gate ("Turning the shared paths on"), checks 2 to 6: the
 * running kernel's release is pin (GPU_KERNEL_RELEASE), or any with pin
 * NULL -- byol, on Void's kernel, its user's to harden; the display GPU's
 * driver i915; each engine of its DRM card under sysroot
 * (class/drm/card<N>/engine/<each>): preempt_timeout_ms 100,
 * heartbeat_interval_ms 1 to 2500, timeslice_duration_ms more than 0
 * where there is one; i915's error_capture and enable_hangcheck Y and
 * reset 2 or more; proc's sys/kernel/pid_max at most 999999.  1, or 0
 * with why ("one engine's preempt timeout is 640", ...).  The monitor's
 * check 1, its reader, is its own.
 */
int	gpu_hang_gate(const char *sysroot, const char *proc,
	    const char *release, const char *pin, const struct dev_box *box,
	    char *why, size_t len);
/*
 * The GPU device's path a VM's VMM is given for pick (-G), into *path:
 * "nctx" for native context when shared is 1 (the monitor passes
 * gpu_shared's), served by the VM's vmm-gfx in dom0; "venus" for the gfx
 * VM's pick, a shared path, served by the gfx VM; else "none".  The whole
 * GPU is "none" too, its VMM taking it by -C and -V, its line "gpu:
 * <vm>: the whole GPU <address>" and no alert.  For a pick it is not
 * given, the line the monitor says into line, and the alert:
 * ALERT_GPU_SHARED_OFF for a shared path, ALERT_GPU_NOT_GIVEN for the
 * rest; and a pick that fell from the gfx VM (GPU_FELL_GFXVM) to none,
 * its line and ALERT_GPU_NOT_GIVEN; else line is "" and 0.
 */
/* The line: "gpu: ", a session name, the reason. */
#define GPU_VMM_LINE_MAX	160
uint32_t	gpu_vmm_path(const struct gpu_pick *pick, const char *vm,
	    int shared, const char **path, char *line, size_t len);

#endif /* _GPU_H_ */
