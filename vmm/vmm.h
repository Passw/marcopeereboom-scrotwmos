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

#ifndef _VMM_H_
#define _VMM_H_

#include <linux/kvm.h>

#include "lib/libbus/bus_msg.h"
#include "vmm/acpi.h"
#include "vmm/vmm_exit.h"

#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>

#ifndef __x86_64__
/* asm/kvm.h has these on x86 alone; pci.c's tests run on every arch. */
#define KVM_IRQCHIP_PIC_MASTER	0
#define KVM_IRQCHIP_PIC_SLAVE	1
#define KVM_IRQCHIP_IOAPIC	2
#endif

/*
 * The default guest RAM when the launcher names none (session_ram).  It
 * is a declaration, not a reservation: guest RAM is MAP_NORESERVE, so
 * the number costs nothing until the guest faults a page.  A configured
 * session_ram overrides it (main.c -m); vm_ram (kvm.c) bounds any value
 * to the address-space layout at runtime.
 */
#define VMM_RAM_SIZE	(3ULL << 30)
/*
 * The floor a configured session_ram must clear: below it no kernel
 * loads (it lands at KERNEL_GPA and needs room above).  The ceiling is
 * VCON_MMIO_BASE -- RAM must end at or below the first device window --
 * checked at runtime in vm_ram (kvm.c) against whatever -m delivered.
 */
#define VMM_RAM_MIN	(16ULL << 20)
_Static_assert(VMM_RAM_MIN <= VMM_RAM_SIZE,
    "the default RAM is below the floor");
#define VMM_MMIO_DATA_MAX	sizeof(((struct kvm_run *)0)->mmio.data)

/*
 * vcpus: up to the guest kernel's NR_CPUS (kernel/config.base.*), the
 * count -c gives (1 without it).  Each runs KVM_RUN on a thread of its
 * own -- vcpu 0 on the main thread, the rest on threads made before the
 * seccomp filter, which allows no clone -- and every device takes its
 * own mutex around an MMIO access, so any of them may serve an exit.
 */
#define VMM_NVCPU_MAX	64

struct vm;

struct vcpu {
	struct vm	*vm;
	int		 id;		/* the vcpu id, its APIC id */
	int		 fd;
	struct kvm_run	*run;		/* mmapped; vm_kick stores into it */
	pthread_t	 thread;	/* its own, set under vm->lock */
	pthread_t	 handle;	/* pthread_create's, for the join */
	int		 live;		/* kickable now: under vm->lock */
};

struct vm {
	int		 kvm_fd;
	int		 vm_fd;
	int		 nvcpu;
	size_t		 run_size;
	struct vcpu	 vcpu[VMM_NVCPU_MAX];
	pthread_mutex_t	 lock;		/* the vcpus' live flags */
	uint8_t		*ram;		/* guest physical 0.. */
	size_t		 ram_size;
	int		 ram_fd;	/* memfd: the VMM's alone */
	uint8_t		*fb;		/* guest physical VMM_FB_BASE.. */
	size_t		 fb_size;
	int		 fb_fd;		/* memfd; goes to the compositor */
	int		 gfx;		/* a 3D GPU path: two KVM quirks off */
	int		 vfio;		/* a GPU passed through (vfio.c) */
	uint64_t	 mem64_end;	/* the 64-bit PCI window's, 0 none */
};

extern volatile sig_atomic_t vmm_stop;	/* the signal that ends the guest */

/* CLOCK_MONOTONIC in ns: the devices' buckets and deadlines. */
static inline uint64_t
vmm_now_ns(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

/*
 * Translate a guest physical range.  NULL means the guest lied: this
 * is the one place that knows where RAM ends, and every device asks
 * it before touching a byte a guest named.
 */
static inline uint8_t *
vm_gpa(struct vm *vm, uint64_t addr, uint64_t len)
{
	if (len == 0 || len > vm->ram_size || addr > vm->ram_size - len)
		return (NULL);
	return (vm->ram + addr);
}

/*
 * A device's io thread, made before the seccomp filter with the stop
 * signals and the kick blocked: they are main's and the vcpus', and an
 * io thread that took one would swallow it.  Returns pthread_create's
 * answer.
 */
static inline int
vm_io_thread(pthread_t *t, void *(*fn)(void *), void *arg)
{
	sigset_t	set, old;
	int		rv;

	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &set, &old);
	rv = pthread_create(t, NULL, fn, arg);
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	return (rv);
}

/*
 * A descriptor closed, if it is open, and marked closed, -1: what each
 * device does with its own as it stops, and again on a second stop.
 */
static inline void
close_fd(int *fd)
{
	if (*fd >= 0)
		(void)close(*fd);
	*fd = -1;
}

/*
 * A device model ends the guest from any thread: why, then a kick
 * that makes KVM_RUN return.  Numbered by severity: vm_halt keeps
 * the worst reason recorded, never the last, so a guest that asks to
 * reboot as its peer hangs up is a reboot whichever came first, and
 * a guest that lied is hostile whatever it does after.
 */
#define VMM_HALT_PEER		1	/* a peer hung up: bus, trunk control */
#define VMM_HALT_GUEST		2	/* the guest powered off */
#define VMM_HALT_REBOOT		3	/* the guest asked to reboot */
#define VMM_HALT_GPU_TAKEN	4	/* the host asked for its GPU back */
#define VMM_HALT_BROKEN		5	/* a host peer broke protocol */
#define VMM_HALT_FAILURE	6	/* the VMM itself failed: KVM_RUN */
#define VMM_HALT_CRASH		7	/* a vcpu triple-faulted, or worse */
#define VMM_HALT_GPU_ERROR	8	/* its passed-through GPU's error */
#define VMM_HALT_HOSTILE	9	/* the guest lied to a device */
extern int vmm_halt;

/*
 * The codes vm_run() returns (or -1 for a failure of the VMM itself):
 * the peer gone, the guest powered off and a signal are all clean; a
 * host peer that broke its protocol is a failure; a hostile guest, a
 * crashed guest and a guest that asked to reboot are told apart from a
 * clean end and from each other — what a rebooting
 * guest gets is the launcher's decision.  Defined in vmm_exit.h,
 * which the host includes too.
 */

void	vm_halt(struct vm *vm, int why);
/* The code a run ends with: a hostile verdict outranks the given one. */
int	vm_verdict(int code);
void	vm_kick(void);
/* A stop or halt has been asked for; a device mid-work should leave. */
int	vm_stopping(void);

/*
 * The framebuffer window: a second memory slot, and the only guest
 * memory the compositor ever sees.
 *
 * Guest RAM is never the compositor's.  Handing it the whole of a
 * guest's memory to get at its pixels would make the guest transparent
 * to the process that composites it, which is the opposite of what a VM
 * session is for.  Only this window goes to it, it holds nothing but
 * pixels, and the guest can write nowhere else that the compositor will
 * read.  (Guest RAM is a memfd too, and no other process gets
 * it: vmm-gfx takes host blobs only, doc/design-vm-gpu.md decision 5.)
 *
 * Its size is the bus's one region size (BUS_SHM_REGION_SIZE): the
 * guest's compositor ships one composited frame into it exactly as
 * a container's daemon ships one into its memfd, so the window must
 * hold what that compositor was built to draw.  It is a memfd, so
 * the pages only exist once the guest touches them.
 *
 * It sits above 4 GiB, which is a layout choice and nothing more: it
 * keeps the window clear of the APICs and of anything a guest expects
 * to find in the hole under 4 GiB.  What makes the guest's mapping
 * write-back is not the address — with the MTRRs left at zero a Linux
 * guest answers uncacheable for every range, at any address — but the
 * default memory type the VMM sets on the vcpu (setup_mtrr in
 * arch_x86_64.c).
 */
#define VMM_FB_BASE	0x100000000ULL

/*
 * There is exactly one region and the VMM is the only thing that
 * creates one, so the identifier is a constant rather than a counter
 * nobody increments.
 */
#define VMM_FB_SHM_ID	1ULL

/*
 * virtio-mmio console window and its interrupt line.  x86 learns of
 * it from the ACPI tables (acpi.c: one LNRO0005 device per window);
 * arm64 will get a device tree node.  The window sits above guest
 * RAM, so no memslot backs it and every access exits to us.
 */
#define VCON_MMIO_BASE	0xd0000000ULL
#define VCON_MMIO_SIZE	0x1000ULL
#define VCON_IRQ	5
#define VCON_QUEUE_MAX	64
/*
 * The console port's bytes one notify takes, a page: hvc hands its
 * driver at most a page a call (its outbuf, PAGE_SIZE), the kernel's
 * own lines 16 bytes (N_OUTBUF).  Bytes past it in one notify's chains
 * are dropped and counted as taken: no notify frames more than a page.
 */
#define VCON_CONS_MAX	4096

/*
 * virtio-mmio block device: the page after the console's, the next
 * free line (4 is COM1, 5 the console).  One request is
 * at most SEG_MAX buffers of at most SIZE_MAX bytes each, which is
 * what the driver is told and what the device enforces, buffer by
 * buffer, whether or not it listened.
 */
#define VBLK_MMIO_BASE	0xd0001000ULL
#define VBLK_MMIO_SIZE	0x1000ULL
#define VBLK_IRQ	6
#ifndef VBLK_QUEUE_MAX
#define VBLK_QUEUE_MAX	128
#endif
#ifndef VBLK_SEG_MAX
#define VBLK_SEG_MAX	(VBLK_QUEUE_MAX - 2)	/* header and status */
#endif
#ifndef VBLK_SIZE_MAX
#define VBLK_SIZE_MAX	65536
#endif
#define VBLK_REQ_MAX	((uint64_t)VBLK_SEG_MAX * VBLK_SIZE_MAX)
#define VBLK_SECTOR	512
/*
 * The disk's pool: the queue's depth above, and
 * the workers that serve it.  CFLAGS may say others, for the experiment
 * (regress/test_vm_session.sh's numbers chose these).
 */
#ifndef VBLK_THREADS
#define VBLK_THREADS	4
#endif
/*
 * The workers a disk's writes and flushes may hold at once: one fewer
 * than there are, so a read never waits for a worker; on a medium that
 * takes 50 ms a write, a binary that faults in five hundred pages would
 * otherwise take 25 s to start however many workers there were.
 */
#define VBLK_WRITERS	(VBLK_THREADS > 1 ? VBLK_THREADS - 1 : 1)

/*
 * virtio-mmio shared-filesystem device (virtio-fs): the page after the
 * disk's, the next free line (4 COM1, 5 console, 6 disk).  The guest
 * mounts one tag; the host serves it with the confined FUSE server
 * (vmm/fuse_srv.c) rooted on the monitor-passed share dirfd.  Two
 * queues, hiprio then request, as the class requires.
 */
#define VFS_MMIO_BASE	0xd0002000ULL
#define VFS_MMIO_SIZE	0x1000ULL
#define VFS_IRQ		7
#define VFS_QUEUE_MAX	128

/*
 * virtio-mmio memory balloon: the page after the share's, the next free
 * line (4 COM1, 5 console, 6 disk, 7 share).  It offers only free page
 * reporting -- the guest hands back pages it is not using and the host
 * discards them with madvise(MADV_DONTNEED) -- so it is always present,
 * needs no fd and no config, and costs nothing until a guest reports.
 * Three queues by the driver's reckoning (inflate, deflate, reporting);
 * only the reporting queue does work.
 */
#define VBAL_MMIO_BASE	0xd0003000ULL
#define VBAL_MMIO_SIZE	0x1000ULL
#define VBAL_IRQ	8
/* >= 32: the driver refuses a smaller reporting vq. */
#define VBAL_QUEUE_MAX	128

/*
 * virtio-mmio network device: the page after the balloon's, the next
 * free line (4 COM1, 5 console, 6 disk, 7 share, 8 balloon).  The guest
 * gets one interface; the host end shuttles opaque ethernet frames
 * between the guest ring and a tap fd the monitor opened and passed
 * to it, or a switch port's client end -- or,
 * on the net VM (-T), every port's switch end, which the monitor sends
 * on a control socket.  Two queues, receive then transmit.  Present
 * only when a session asks for the network, or on the net VM.
 */
#define VNET_MMIO_BASE	0xd0004000ULL
#define VNET_MMIO_SIZE	0x1000ULL
#define VNET_IRQ	9
#define VNET_QUEUE_MAX	256
/*
 * The net VM's uplink (-L): a second net device, the page after the
 * first, the next line.  The same device, its backend a raw packet socket
 * on a link the monitor moved into a netns of its own.  Present only on
 * the net VM, and only when the monitor was given a link.
 */
#define VUPL_MMIO_BASE	0xd0005000ULL
#define VUPL_MMIO_SIZE	VNET_MMIO_SIZE
#define VUPL_IRQ	10
/*
 * virtio-mmio GPU (doc/design-vm-gpu.md): the page after the uplink's,
 * the next line.  Present only when the monitor names a path (-G); the
 * no-GPU path serves 2D here and copies each flush into the pixel
 * window.  Two queues, control then cursor.
 */
#define VGPU_MMIO_BASE	0xd0006000ULL
#define VGPU_MMIO_SIZE	0x1000ULL
#define VGPU_IRQ	11
#define VGPU_QUEUE_MAX	256
/*
 * The read-only disk (-r; doc/design-timemachine-place.md, "The backup
 * VM"): the page after the GPU devices' last, the line after theirs.
 * Present only when the launcher passes one.
 */
#define VBRO_MMIO_BASE	VGPU_N_MMIO(VGPU_DEVS)
#define VBRO_IRQ	VGPU_N_IRQ(VGPU_DEVS)
/*
 * The 3D paths' host-visible region: guest physical addresses where host
 * GPU memory is mapped, far above RAM and the window, declared
 * only through the device's shared memory registers, never in the memory
 * map.
 */
#define VGPU_HV_BASE	(32ULL << 30)
#define VGPU_HV_SIZE	(8ULL << 30)
/*
 * The region's host address matches VGPU_HV_BASE modulo a 2 MiB page:
 * KVM maps a memslot with large pages only where the two agree
 * (arch/x86/kvm/x86.c, kvm_alloc_memslot_metadata).
 */
#define VGPU_HV_ALIGN	(2ULL << 20)
/*
 * The gfx VM's slots' GPU devices (-W -Y; doc/design-gfx-vm.md, decision
 * 36): device n, 0 to VGPU_DEVS - 1, in the page after n - 1's, on the
 * line after its, its region the 8 GiB after its.  A client VM has device
 * 0 alone, where it always was.  VGPU_DEVS is vmm/vgpu_trunk.h's
 * GFXVM_SLOTS (vmm/main.c asserts it).
 */
#define VGPU_DEVS	4
#define VGPU_N_MMIO(n)	(VGPU_MMIO_BASE + (uint64_t)(n) * VGPU_MMIO_SIZE)
#define VGPU_N_IRQ(n)	(VGPU_IRQ + (n))
#define VGPU_N_HV(n)	(VGPU_HV_BASE + (uint64_t)(n) * VGPU_HV_SIZE)

/*
 * KVM's TSS pages: the three pages KVM_SET_TSS_ADDR keeps in the
 * guest's address space for itself, which KVM asks to lie below 4 GiB
 * and clear of every memslot and MMIO range
 * (Documentation/virt/kvm/api.rst).
 */
#define VMM_TSS_ADDR	0xfffbd000ULL
#define VMM_TSS_SIZE	0x3000ULL

/*
 * The PCI bus (doc/design-vm-pci.md): bus 0 alone, declared in ACPI
 * (acpi.c: an MCFG entry and a PCI0 root bridge) and in nothing else.
 * The ECAM, every function's config space as a page of memory, sits
 * below 4 GiB, where Linux takes it with no DMI date; room for 16 buses
 * is kept, bus 0's 1 MiB declared, reserved in e820 and by a PNP0C02
 * resource.  The 32-bit BAR window runs from above that room to the
 * IOAPIC.  The 64-bit window runs from 64 GiB, past the GPU's
 * host-visible region, to 512 GiB, cut at the guest's address width
 * (pci_mem64_end).  No range here is RAM or another device's, and no
 * e820 range lies in a window.
 */
#define PCI_ECAM_BASE	0xe0000000ULL
#define PCI_ECAM_SIZE	(1ULL << 20)		/* bus 0 */
#define PCI_ECAM_ROOM	(16ULL << 20)		/* buses 0 to 15 */
#define PCI_MEM32_BASE	(PCI_ECAM_BASE + PCI_ECAM_ROOM)
#define PCI_MEM32_SIZE	(IOAPIC_ADDR - PCI_MEM32_BASE)
#define PCI_MEM64_BASE	(64ULL << 30)
#define PCI_MEM64_END	(512ULL << 30)

/*
 * The 64-bit window's end, from EAX of leaf 0x80000008 of KVM's
 * supported cpuid, which the guest is handed as it is: bits 0 to 7 the
 * CPU's address width, bits 16 to 23 the widest guest address KVM maps
 * (arch/x86/kvm/cpuid.c; 0 when KVM runs without EPT, and bits 0 to 7
 * then give the host's width).  The lesser of the two, and the window
 * ends there or at PCI_MEM64_END; 0 when nothing is left above
 * PCI_MEM64_BASE, and the VM has no 64-bit window.
 */
static inline uint64_t
pci_mem64_end(uint32_t eax)
{
	uint32_t	w, g;

	w = eax & 0xff;
	g = (eax >> 16) & 0xff;
	if (g != 0 && g < w)
		w = g;
	if (w >= 64 || (1ULL << w) >= PCI_MEM64_END)
		return (PCI_MEM64_END);
	if ((1ULL << w) <= PCI_MEM64_BASE)
		return (0);
	return (1ULL << w);
}

/*
 * The largest frame, both ways: 1500 MTU + 14 ethernet + 4 VLAN, which is
 * GOOD_PACKET_LEN, the room a Linux guest posts behind the header.  The
 * smallest rx buffer the device reads into is the one the virtio spec
 * asks a driver without mergeable buffers or GSO to post, 12 + 1514: a
 * frame that does not fit the buffer it lands in is dropped, not cut.
 */
#define VNET_FRAME_MAX	1518
#define VNET_RX_FRAME_MIN	1514	/* ETH_FRAME_LEN */
_Static_assert(VNET_FRAME_MAX == 1500 + 14 + 4, "GOOD_PACKET_LEN");
#define VNET_FRAME_MIN	14		/* ETH_HLEN: a tap refuses less */

/*
 * A memslot wins over an MMIO exit without a word: RAM that grew over
 * a device window would bury the device, and the fb slot over one
 * likewise.  The layout is a fact the compiler keeps.
 */
_Static_assert(VMM_RAM_SIZE <= VCON_MMIO_BASE, "RAM overlaps the console");
_Static_assert(VCON_MMIO_BASE + VCON_MMIO_SIZE <= VBLK_MMIO_BASE,
    "the console window overlaps the disk's");
_Static_assert(VBLK_MMIO_BASE + VBLK_MMIO_SIZE <= VFS_MMIO_BASE,
    "the disk window overlaps the share's");
_Static_assert(VFS_MMIO_BASE + VFS_MMIO_SIZE <= VBAL_MMIO_BASE,
    "the share window overlaps the balloon's");
_Static_assert(VBAL_MMIO_BASE + VBAL_MMIO_SIZE <= VNET_MMIO_BASE,
    "the balloon window overlaps the net device");
_Static_assert(VNET_MMIO_BASE + VNET_MMIO_SIZE <= VUPL_MMIO_BASE,
    "the net window overlaps the uplink's");
_Static_assert(VUPL_MMIO_BASE + VUPL_MMIO_SIZE <= VGPU_MMIO_BASE,
    "the uplink window overlaps the GPU's");
_Static_assert(VBRO_MMIO_BASE + VBLK_MMIO_SIZE <= VMM_FB_BASE,
    "the read-only disk's window overlaps the framebuffer");
_Static_assert(VMM_FB_BASE >= (1ULL << 32),
    "the framebuffer belongs above 4 GiB, clear of the hole");
_Static_assert(VMM_FB_BASE + BUS_SHM_REGION_SIZE > VMM_FB_BASE,
    "the framebuffer wraps the address space");
_Static_assert(VMM_FB_BASE + BUS_SHM_REGION_SIZE <= VGPU_HV_BASE,
    "the framebuffer overlaps the GPU's host-visible region");
_Static_assert(VBRO_MMIO_BASE + VBLK_MMIO_SIZE <= PCI_ECAM_BASE,
    "the last virtio-mmio window overlaps the ECAM");
_Static_assert(PCI_ECAM_SIZE <= PCI_ECAM_ROOM,
    "the declared ECAM outgrows its room");
_Static_assert(PCI_MEM32_BASE < IOAPIC_ADDR,
    "the ECAM room reaches the IOAPIC and leaves no 32-bit window");
_Static_assert(PCI_MEM32_BASE + PCI_MEM32_SIZE <= VMM_TSS_ADDR,
    "KVM's TSS pages lie in the 32-bit window");
_Static_assert(VMM_TSS_ADDR + VMM_TSS_SIZE <= (1ULL << 32),
    "KVM's TSS pages lie above 4 GiB");
_Static_assert(VGPU_N_HV(VGPU_DEVS) <= PCI_MEM64_BASE,
    "the GPU's host-visible region overlaps the 64-bit window");
_Static_assert(PCI_MEM64_BASE < PCI_MEM64_END,
    "the 64-bit window is empty");

/*
 * kvm.c — arch-independent KVM plumbing.  gfx: the VM's GPU is on a 3D
 * path, and arch_vm_init turns two KVM quirks off for it.
 */
int	vm_create(struct vm *vm, size_t ram_size, int kvm_fd, int nvcpu,
	    int gfx);
/*
 * The vcpus after vcpu 0, each on a thread of its own, made before the
 * seccomp filter; they wait in KVM_RUN for the guest's INIT/SIPI.
 * Returns 0, or -1 with the reason said.
 */
int	vm_vcpus_start(struct vm *vm);
/* The shared pixel window; -1 if it could not be made. */
int	vm_fb(struct vm *vm);
/*
 * Runs vcpu 0 on this thread until the guest ends, stops and joins the
 * others, and returns the worst a vcpu or a device recorded: a
 * VMM_EXIT_* code, or -1 when the VMM itself failed.
 */
int	vm_run(struct vm *vm);

/* arch backend. */
int	arch_vm_init(struct vm *vm);
/*
 * Load the bzImage open on the kernel fd at 1M with its zero page,
 * command line and ACPI tables under 1M, and the initrd open on its
 * fd (-1 when the kernel carries its own) at the top of RAM; devs
 * says which ACPI_DEV_* the DSDT declares.  The loader opens nothing
 * by name: the fds are the launcher's (-k, -i) or, for the blob,
 * main()'s one open after verification.  Each file's length and
 * sha256 are said once it has passed every check, and the kernel's
 * digest must equal expect and the initrd's rd_expect (64 hex digits
 * each: the signed index's for the blob, the launcher's for files it
 * opened and hashed, or NULL for a file taken as it is), held as
 * soon as the file is read and before a byte of it is parsed, or
 * nothing boots.  Returns 0, or -1 with the reason said.
 */
int	arch_load_kernel(struct vm *vm, int kernel, int initrd,
	    const char *cmdline, unsigned devs, const char *expect,
	    const char *rd_expect);
int	arch_vcpu_init(struct vm *vm);
#ifdef __x86_64__
/*
 * The cpuid vcpu id of n sees, from KVM's supported leaves in c (room
 * entries): its APIC id, and n cores of one thread (arch_x86_64.c).
 */
void	cpuid_vcpu(struct kvm_cpuid2 *c, uint32_t room, int id, int n);
#endif
/*
 * Returns 0 = handled, -1 = fatal.  A guest that ends itself does so
 * through vm_halt(VMM_HALT_GUEST) from the sleep port.
 */
int	arch_handle_exit(struct vcpu *v);

/*
 * seccomp_vmm.c — the VMM's own filter, installed once setup is done
 * and before the guest runs; trunk adds the switch's calls (-T); gctl,
 * the gfx VM's control socket (-W), else -1, its trunk's (gfxvm_rules);
 * gfx, ngfx of them, the -R numbers of the 3D paths the devices serve
 * (vgpu_region), the map's; msix, a PCI function has MSI-X
 * (pci_msix), the route table's; vfio, nvfio of them, the device
 * descriptors of a GPU passed through (-V, vfio_fds): madvise held to
 * MADV_DONTNEED, the memslot request for its BARs, KVM_IRQFD,
 * VFIO_DEVICE_SET_IRQS on those descriptors and the budget's sleep
 * (pci.c); with none, any advice, the balloon's.  -1 with the reason
 * said.
 */
int	vmm_seccomp_install(int trunk, int gctl, const int *gfx, int ngfx,
	    int msix, const int *vfio, int nvfio);

/*
 * serial.c — the guest's console, as lines on our stdout.  Each begins
 * with SERIAL_PREFIX_FMT of our pid; a guest's line is cut at
 * SERIAL_LINE_MAX bytes, so a framed one is at most SERIAL_RECORD_MAX,
 * written whole in one write(2).  The dom0's stdout is the kernel log,
 * which refuses a write past a record (Linux's PRINTKRB_RECORD_MAX, 1024).
 */
#define SERIAL_PREFIX_FMT	"vmm %d| "
#define SERIAL_PREFIX_MAX	sizeof("vmm -2147483648| ")
#define SERIAL_RECORD_MAX	1000
#define SERIAL_LINE_MAX		(SERIAL_RECORD_MAX - SERIAL_PREFIX_MAX)
#define SERIAL_FRAME_MAX	(SERIAL_PREFIX_MAX + 2)
#define SERIAL_BUDGET		(1UL * 1024 * 1024)
#define SERIAL_TAIL		(64UL * 1024)
/*
 * One guest byte c, or EOF to end an open line, framed into out: the
 * count put there.  At a line's start (*col 0) out holds at least
 * SERIAL_FRAME_MAX bytes; past it, two.  *col is the line's guest
 * bytes so far.
 */
size_t	serial_frame(const char *prefix, size_t *col, int c, char *out);
/* Our prefix, and serial_end at exit: before any guest byte. */
void	serial_start(void);
void	serial_write(const uint8_t *p, size_t n);
void	serial_end(void);

/*
 * virtio_console.c — the guest's console, hvc0, and the bus wire; fd is
 * the launcher's socketpair end, -1 for a VM with no bus; trunk, the gfx
 * VM's control socket (-W, vmm/vgpu_trunk.h), -1 for any other VM.
 */
/* Refuses a bus fd that is not a socket; the only check on it. */
int	vcon_check_fd(int fd);
int	vcon_start(struct vm *vm, int fd, int trunk);
/*
 * -Y's, before vcon_start: the slots' frame channels, ffd[GFXVM_SLOTS],
 * the trunk's, and the slots' devices (vgpu_slot_ops).
 */
struct vgt_ops;
void	vcon_frames(const int *ffd, const struct vgt_ops *ops);
void	vcon_stop(void);
/* Returns 1 = ours (data filled or consumed), 0 = not our window. */
int	vcon_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);

/*
 * virtio_blk.c — the disks: fd is the launcher's open file, read-write
 * (-b), or with ro read-only (-r), each its own device.
 */
/* Refuses a disk fd that is not a file or block device of sectors, open
 * read-write (ro: read-only). */
int	vblk_check_fd(int fd, int ro);
int	vblk_start(struct vm *vm, int fd, int ro, int direct);
void	vblk_stop(void);
/* Every request a QueueNotify kicked so far served: a test's barrier. */
void	vblk_settle(void);
int	vblk_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);

/* virtio_fs.c — the share; root_fd is the monitor's validated dirfd. */
/* Refuses a share fd that is not a directory. */
int	viofs_check_fd(int fd);
int	viofs_start(struct vm *vm, int root_fd, uint32_t share_gid);
void	viofs_stop(void);
int	viofs_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);

/*
 * virtio_gpu.c — the GPU device, present with -G only; path the
 * monitor named ("none": 2D, flushed into the pixel window; "nctx" and
 * "venus": 3D, sent to vmm-gfx on fd, -R, which "none" takes none of;
 * efd, -E, the end pipe, closed as the device ends).  The 3D paths'
 * setup exchange and io thread come here, before the filter; a vmm-gfx
 * that fails there leaves the no-GPU path, -R and -E closed.
 * vgpu_slots_start, -W -Y: the gfx VM's VGPU_DEVS devices, each on the
 * native context path to its slot's vmm-gfx, rfd, ffd and efd one each
 * (doc/design-gfx-vm.md, decisions 33 and 35); a slot that fails setup
 * is dead.  vgpu_region, last before the filter: each served device's
 * host-visible region's address space, and its -R number into gfx for
 * the filter's tail: how many, 0 with no 3D path served, -1 when one
 * cannot be had.
 */
int	vgpu_start(struct vm *vm, const char *path, int fd, int efd);
int	vgpu_slots_start(struct vm *vm, const int *rfd, const int *ffd,
	    const int *efd);
int	vgpu_region(int *gfx);
/* The slots' devices, as the trunk asks after them (-Y; vgt_ops). */
const struct vgt_ops *vgpu_slot_ops(void);
void	vgpu_stop(void);
int	vgpu_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);

/*
 * virtio_balloon.c — free page reporting; always present, no fd.  The
 * guest reports free ranges and the host discards them (madvise); a
 * reported range is bounded within guest RAM by the ring walk before a
 * page is touched.
 */
int	vbal_start(struct vm *vm);
void	vbal_stop(void);
int	vbal_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);

/*
 * vfio.c — whole devices passed through (doc/design-vm-vfio.md): their
 * functions, -A, at most VFIO_FN_MAX in all, each in 0000:bb:dd.f form,
 * each device on a slot of its own.  vfio_addrs takes -A's list: NULL,
 * or why it is refused.  vfio_start, after vm_create and before the
 * kernel's load, takes the container (-C) and the ngroup groups (-V,
 * at most VFIO_GROUP_MAX) the launcher opened, and closes them all
 * before it returns, whatever it returns: 0, or the VMM_EXIT_* code the
 * VMM ends with, its line said.  vfio_stop, at exit:
 * the error and request thread joined, the device descriptors closed.
 * vfio_fds: the device descriptors, for the filter, into fd, at most
 * max; their count.
 */
#define VFIO_FN_MAX	8
#define VFIO_GROUP_MAX	4
const char	*vfio_addrs(const char *list);
int	vfio_start(struct vm *vm, int container, const int *group,
	    int ngroup);
int	vfio_fds(int *fd, int max);
void	vfio_stop(void);

/*
 * virtio_rng.c — the entropy device on virtio-pci at 00:01.0, the PCI
 * bus's proof (doc/design-vm-pci.md); registered by the test build alone
 * (make vmm VMM_PCI_TEST=1), on the bus until the VMM ends (pci_stop).
 */
int	vrng_start(struct vm *vm);

/*
 * virtio_net.c — the network device; fd is the launcher's tap, opened,
 * addressed, and routed before privilege drop, or a switch port's client
 * end, or the net VM's control socket (trunk), the ports arriving on it.
 * We shuttle opaque Ethernet frames across it; the host kernel (nat) or
 * the net VM (switch) does L3/L4/NAT.  A dead tap is a pulled cable, not
 * the guest's end; the control socket's EOF ends the net VM.
 */
/* Refuses a tap fd that is not a character device or a socket. */
int	vnet_check_fd(int fd);
/*
 * trunk: fd is the net VM's control socket, and the switch the backend.
 * addr: a client's planned address (host order), which its MAC is made
 * from (vnet_mac_plan), or 0 for none.
 */
int	vnet_start(struct vm *vm, int fd, int trunk, uint32_t addr);
/*
 * The net VM's uplink, its second device: fd a raw packet socket bound
 * to a link (checked, its MAC taken from it, before the filter).
 */
int	vnet_uplink(struct vm *vm, int fd);
/* 0 for a MAC an uplink may have: no zero, multicast or 02:00 plan one. */
int	vnet_uplink_mac_ok(const uint8_t *mac);
/* The MAC a device gets: the trunk's, a planned address's, or the one
 * of a client with none (addr 0). */
void	vnet_mac_plan(uint32_t addr, int trunk, uint8_t *mac);
void	vnet_stop(void);
int	vnet_mmio(struct vm *vm, uint64_t addr, uint32_t len, uint8_t *data,
	    int is_write);

#endif
