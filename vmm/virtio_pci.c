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
 * virtio_pci — virtio on a PCI function (doc/design-vm-pci.md); see
 * virtio_pci.h.
 *
 * The function is a modern virtio device, vendor 0x1af4, device 0x1040
 * plus the virtio id, and Linux's modern driver binds it by three vendor
 * capabilities: the common configuration, the notify range and the ISR,
 * all in BAR 0.  Its interrupts are MSI-X alone: the function has no
 * INTx pin, so the ISR, which a device sets only before an INTx
 * notification, reads 0, and an answer while MSI-X is off is lost, as
 * the bus says (pci.c).  Which vector serves the configuration and
 * which the queue is the driver's choice: it writes the numbers, reads
 * them back, and takes VIRTIO_MSI_NO_VECTOR as a refusal, which is what
 * a number past the table reads back.  Only the queue's vector fires:
 * msix_config is stored and read back and never fired, since the one
 * device on the transport has no configuration to change.
 *
 * The queue is set up as the virtio-mmio devices set theirs: the common
 * configuration's queue fields are the same fields at other offsets, so
 * each write goes to vq_queue_write under its virtio-mmio name, which
 * checks the layout when the driver enables the queue and wedges a bad
 * one, and keeps what it checked.
 *
 * Bus Master Enable: while it is clear the device touches no guest
 * memory and fires nothing.  A notify then is held, and served when the
 * bit is set again (vpci_master, from the bus's command register
 * write); clearing it is not a reset.  Only a status write of 0 resets
 * the device.
 *
 * Every access is the vcpu's that took the exit, under the device's
 * lock, which the bus also holds around the command register and the
 * MSI-X table, so the device sees each whole.  A held notify is served
 * on the vcpu whose command register write set Bus Master Enable again,
 * under the bus lock as well (pci.h, pci_master_fn).  A register access
 * of a width its field does not have reads 0 and its write is dropped:
 * the driver accesses each field at its own width, and none of this is
 * hostile.
 */

#define VIRTIO_PCI_NO_LEGACY

#include "vmm/virtio_pci.h"

#include <linux/virtio_pci.h>

#include <string.h>

/*
 * The common configuration's fields by their width; 0, no field there.
 * The 64-bit queue addresses are two 32-bit fields each, as the driver
 * writes them.
 */
static uint32_t
common_width(uint64_t off)
{
	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
	case VIRTIO_PCI_COMMON_DF:
	case VIRTIO_PCI_COMMON_GFSELECT:
	case VIRTIO_PCI_COMMON_GF:
	case VIRTIO_PCI_COMMON_Q_DESCLO:
	case VIRTIO_PCI_COMMON_Q_DESCHI:
	case VIRTIO_PCI_COMMON_Q_AVAILLO:
	case VIRTIO_PCI_COMMON_Q_AVAILHI:
	case VIRTIO_PCI_COMMON_Q_USEDLO:
	case VIRTIO_PCI_COMMON_Q_USEDHI:
		return (4);
	case VIRTIO_PCI_COMMON_MSIX:
	case VIRTIO_PCI_COMMON_NUMQ:
	case VIRTIO_PCI_COMMON_Q_SELECT:
	case VIRTIO_PCI_COMMON_Q_SIZE:
	case VIRTIO_PCI_COMMON_Q_MSIX:
	case VIRTIO_PCI_COMMON_Q_ENABLE:
	case VIRTIO_PCI_COMMON_Q_NOFF:
		return (2);
	case VIRTIO_PCI_COMMON_STATUS:
	case VIRTIO_PCI_COMMON_CFGGENERATION:
		return (1);
	default:
		return (0);
	}
}

/* The queue fields' virtio-mmio names, for vq_queue_write; 0, none. */
static uint64_t
queue_reg(uint64_t off)
{
	switch (off) {
	case VIRTIO_PCI_COMMON_Q_SIZE:
		return (R_QUEUE_NUM);
	case VIRTIO_PCI_COMMON_Q_ENABLE:
		return (R_QUEUE_READY);
	case VIRTIO_PCI_COMMON_Q_DESCLO:
		return (R_QUEUE_DESC_LO);
	case VIRTIO_PCI_COMMON_Q_DESCHI:
		return (R_QUEUE_DESC_HI);
	case VIRTIO_PCI_COMMON_Q_AVAILLO:
		return (R_QUEUE_DRV_LO);
	case VIRTIO_PCI_COMMON_Q_AVAILHI:
		return (R_QUEUE_DRV_HI);
	case VIRTIO_PCI_COMMON_Q_USEDLO:
		return (R_QUEUE_DEV_LO);
	case VIRTIO_PCI_COMMON_Q_USEDHI:
		return (R_QUEUE_DEV_HI);
	default:
		return (0);
	}
}

/*
 * Device reset: status 0 from the driver, or the function's start.
 * Everything the driver set is forgotten, a held notify too; the queue's
 * size reads its most again.
 */
static void
vpci_reset(struct vpci *t)
{
	memset(&t->q, 0, sizeof(t->q));
	t->q.num = t->queue_max;
	memset(t->drv_feat, 0, sizeof(t->drv_feat));
	t->status = 0;
	t->dev_feat_sel = 0;
	t->drv_feat_sel = 0;
	t->msix_config = VIRTIO_MSI_NO_VECTOR;
	t->queue_vec = VIRTIO_MSI_NO_VECTOR;
	t->queue_sel = 0;
	t->pending = 0;
}

/*
 * Driver status writes.  FEATURES_OK is granted only when the driver
 * accepted exactly what was offered; NEEDS_RESET is the device's bit,
 * and once set it outlives every write but zero.
 */
static void
status_write(struct vpci *t, uint32_t v)
{
	if (v == 0) {
		vpci_reset(t);
		return;
	}
	v &= ~VIRTIO_S_NEEDS_RESET;
	if ((v & VIRTIO_S_FEATURES_OK) != 0 &&
	    (t->drv_feat[0] != 0 || t->drv_feat[1] != VF_VERSION_1))
		v &= ~VIRTIO_S_FEATURES_OK;
	t->status = v | (t->status & VIRTIO_S_NEEDS_RESET);
}

/* A vector number the driver chose: one of the table's, or the refusal. */
static uint16_t
vector(uint32_t v)
{
	return (v < VPCI_NVEC ? (uint16_t)v : VIRTIO_MSI_NO_VECTOR);
}

static uint32_t
common_read(struct vpci *t, uint64_t off)
{
	int	q = t->queue_sel == 0;		/* the one queue selected */

	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
		return (t->dev_feat_sel);
	case VIRTIO_PCI_COMMON_DF:
		return (t->dev_feat_sel == 1 ? VF_VERSION_1 : 0);
	case VIRTIO_PCI_COMMON_GFSELECT:
		return (t->drv_feat_sel);
	case VIRTIO_PCI_COMMON_GF:
		return (t->drv_feat_sel < VPCI_FEAT_WORDS ?
		    t->drv_feat[t->drv_feat_sel] : 0);
	case VIRTIO_PCI_COMMON_MSIX:
		return (t->msix_config);
	case VIRTIO_PCI_COMMON_NUMQ:
		return (1);
	case VIRTIO_PCI_COMMON_STATUS:
		return (t->status);
	case VIRTIO_PCI_COMMON_Q_SELECT:
		return (t->queue_sel);
	case VIRTIO_PCI_COMMON_Q_SIZE:
		return (q ? t->q.num : 0);
	case VIRTIO_PCI_COMMON_Q_MSIX:
		return (q ? t->queue_vec : VIRTIO_MSI_NO_VECTOR);
	case VIRTIO_PCI_COMMON_Q_ENABLE:
		return (q ? t->q.ready : 0);
	case VIRTIO_PCI_COMMON_Q_DESCLO:
		return (q ? (uint32_t)t->q.desc : 0);
	case VIRTIO_PCI_COMMON_Q_DESCHI:
		return (q ? (uint32_t)(t->q.desc >> 32) : 0);
	case VIRTIO_PCI_COMMON_Q_AVAILLO:
		return (q ? (uint32_t)t->q.avail : 0);
	case VIRTIO_PCI_COMMON_Q_AVAILHI:
		return (q ? (uint32_t)(t->q.avail >> 32) : 0);
	case VIRTIO_PCI_COMMON_Q_USEDLO:
		return (q ? (uint32_t)t->q.used : 0);
	case VIRTIO_PCI_COMMON_Q_USEDHI:
		return (q ? (uint32_t)(t->q.used >> 32) : 0);
	default:
		return (0);	/* the generation, the notify offset: 0 */
	}
}

static void
common_write(struct vm *vm, struct vpci *t, uint64_t off, uint32_t v)
{
	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
		t->dev_feat_sel = v;
		break;
	case VIRTIO_PCI_COMMON_GFSELECT:
		t->drv_feat_sel = v;
		break;
	case VIRTIO_PCI_COMMON_GF:
		if (t->drv_feat_sel < VPCI_FEAT_WORDS)
			t->drv_feat[t->drv_feat_sel] = v;
		break;
	case VIRTIO_PCI_COMMON_MSIX:
		t->msix_config = vector(v);
		break;
	case VIRTIO_PCI_COMMON_STATUS:
		status_write(t, v);
		break;
	case VIRTIO_PCI_COMMON_Q_SELECT:
		t->queue_sel = (uint16_t)v;
		break;
	case VIRTIO_PCI_COMMON_Q_MSIX:
		if (t->queue_sel == 0)
			t->queue_vec = vector(v);
		break;
	default:
		if (t->queue_sel == 0 && queue_reg(off) != 0)
			vq_queue_write(vm, &t->q, queue_reg(off), v,
			    t->queue_max, &t->status, t->name);
		break;
	}
}

/* The queue's work, now or, while not bus master, once it is again. */
static void
notify(struct vm *vm, struct vpci *t)
{
	if (!vq_live(&t->q, t->status))
		return;
	if (!pci_master(t->fn)) {
		t->pending = 1;
		return;
	}
	t->serve(vm, t);
}

/*
 * BAR 0, as the bus hands it: the offset and the length bounded to the
 * BAR.  The notify range takes the queue's index, 2 or 4 bytes; the
 * rest of the BAR reads 0 and drops writes.
 */
static void
vpci_io(struct vm *vm, void *arg, int bar, uint64_t off, uint32_t len,
    uint8_t *data, int is_write)
{
	struct vpci	*t = arg;
	uint32_t	 v = 0;

	if (!is_write)
		memset(data, 0, len);
	if (bar != VPCI_BAR)
		return;
	if (is_write && len <= sizeof(v))
		memcpy(&v, data, len);
	(void)pthread_mutex_lock(&t->mtx);
	if (off < VPCI_COMMON + VPCI_COMMON_LEN &&
	    common_width(off - VPCI_COMMON) == len) {
		if (is_write) {
			common_write(vm, t, off - VPCI_COMMON, v);
		} else {
			v = common_read(t, off - VPCI_COMMON);
			memcpy(data, &v, len);
		}
	} else if (off == VPCI_NOTIFY && (len == 2 || len == 4) &&
	    is_write && v == 0) {
		notify(vm, t);
	}
	(void)pthread_mutex_unlock(&t->mtx);
}

/* Bus Master Enable set again, under the device's lock: a held notify. */
static void
vpci_master(struct vm *vm, void *arg, int on)
{
	struct vpci	*t = arg;

	if (on && t->pending) {
		t->pending = 0;
		notify(vm, t);
	}
}

void
vpci_fire(struct vpci *t)
{
	if (t->queue_vec != VIRTIO_MSI_NO_VECTOR)
		pci_msix_fire(t->fn, t->queue_vec);
}

void
vpci_wedge(struct vm *vm, struct vpci *t, const char *what)
{
	vq_wedge(vm, &t->status, t->name, what);
}

/* A virtio vendor capability: where in BAR 0 one structure lies. */
static void
vcap(struct virtio_pci_cap *c, uint8_t len, uint8_t type, uint32_t off,
    uint32_t n)
{
	memset(c, 0, sizeof(*c));
	c->cap_vndr = PCI_CAP_ID_VNDR;
	c->cap_len = len;
	c->cfg_type = type;
	c->bar = VPCI_BAR;
	c->offset = off;
	c->length = n;
}

int
vpci_add(struct vm *vm, struct vpci *t)
{
	struct virtio_pci_cap		common, isr;
	struct virtio_pci_notify_cap	ntf;
	struct pci_cap			cap[3];
	struct pci_func			f;

	(void)pthread_mutex_init(&t->mtx, NULL);
	vpci_reset(t);
	vcap(&common, sizeof(common), VIRTIO_PCI_CAP_COMMON_CFG, VPCI_COMMON,
	    VPCI_COMMON_LEN);
	vcap(&ntf.cap, sizeof(ntf), VIRTIO_PCI_CAP_NOTIFY_CFG, VPCI_NOTIFY,
	    VPCI_NOTIFY_MULT);
	ntf.notify_off_multiplier = VPCI_NOTIFY_MULT;
	vcap(&isr, sizeof(isr), VIRTIO_PCI_CAP_ISR_CFG, VPCI_ISR, 1);
	memset(cap, 0, sizeof(cap));
	cap[0].data = &common;
	cap[0].len = sizeof(common);
	cap[1].data = &ntf;
	cap[1].len = sizeof(ntf);
	cap[2].data = &isr;
	cap[2].len = sizeof(isr);

	memset(&f, 0, sizeof(f));
	f.dev = t->slot;
	f.vendor = VPCI_VENDOR;
	f.device = (uint16_t)(VPCI_DEVICE_BASE + t->id);
	f.subvendor = VPCI_VENDOR;
	f.subdevice = t->id;
	f.revision = 1;
	f.class = 0x00ff00;	/* base class 0, subclass 0xff, as QEMU's */
	f.bar[VPCI_BAR].size = VPCI_BAR_SIZE;
	f.bar[VPCI_MSIX_BAR].size = PCI_MSIX_BAR;
	f.io = vpci_io;
	f.master = vpci_master;
	f.arg = t;
	f.nvec = VPCI_NVEC;
	f.msix_bar = VPCI_MSIX_BAR;
	f.lock = &t->mtx;
	f.cap = cap;
	f.ncap = 3;
	if ((t->fn = pci_add(vm, &f)) == NULL)
		return (-1);
	return (0);
}
