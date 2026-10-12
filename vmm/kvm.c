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
 * kvm.c — the arch-independent slice of the VMM: open KVM, one VM,
 * one memory slot, one vcpu, and the run loop.  Everything the boot
 * protocol or a device model needs lives in the arch backend.
 */

#define _GNU_SOURCE	/* memfd_create(2) */

#include "vmm/vmm.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

int	vmm_halt;

/* The vcpu's mmapped kvm_run, for vm_kick() from signal handlers. */
static struct kvm_run	*vcpu_run;

/*
 * Async-signal-safe: one store into the vcpu's mmapped kvm_run.  A
 * signal that lands between vm_run()'s stop check and the KVM_RUN
 * ioctl is consumed outside the guest; without this store a spinning
 * guest then never exits.  With it, KVM_RUN returns EINTR at once and
 * the loop sees the flag it raced.
 */
void
vm_kick(void)
{
	if (vcpu_run != NULL)
		vcpu_run->immediate_exit = 1;
}

/* SIGUSR1 exists only to make KVM_RUN return; see vm_halt(). */
static void
kick_handler(int sig)
{
	(void)sig;
	vm_kick();
}

/*
 * A device model, from any thread, ends the guest: record why, then
 * kick the vcpu thread out of KVM_RUN so vm_run() sees it.  The
 * reasons are numbered by severity and the worse one stands: a guest
 * that lied to a device and then powers itself off, or whose peer
 * hangs up a moment later, is hostile; a guest that asked to reboot
 * as its peer hung up rebooted.  The reason that reaches the exit
 * code is the worst one recorded, never the last.
 */
void
vm_halt(struct vm *vm, int why)
{
	int	cur;

	cur = __atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE);
	while (cur < why &&
	    !__atomic_compare_exchange_n(&vmm_halt, &cur, why, 0,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		;
	(void)pthread_kill(vm->vcpu_thread, SIGUSR1);
}

/*
 * The exit code a run ends with, given what the run loop concluded:
 * a hostile verdict recorded by any thread outranks it.  Every way
 * out of vm_run() passes through here, and main() asks once more
 * after the device threads are joined, so a lie found while the
 * guest was already on its way out still reports as hostile.
 */
int
vm_verdict(int code)
{
	if (__atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE) == VMM_HALT_HOSTILE)
		return (VMM_EXIT_HOSTILE);
	return (code);
}

/*
 * The signal or the halt has landed and vm_run() will act on it at
 * the next exit; a device serving a long pass inside this exit asks
 * here between units of work, so a stop is never a whole pass late.
 */
int
vm_stopping(void)
{
	return (vmm_stop != 0 ||
	    __atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE) != 0);
}

/* Guest RAM: one anonymous mapping, one memslot at guest physical 0. */
static int
vm_ram(struct vm *vm, size_t ram_size)
{
	struct kvm_userspace_memory_region	region;

	/*
	 * Bound the launcher's number to the address-space layout: RAM must
	 * end at or below the first device window (VCON_MMIO_BASE) or it
	 * buries the console, and clear the floor or no kernel loads.  A
	 * broken guest is refused here rather than produced.
	 */
	if (ram_size < VMM_RAM_MIN || ram_size > VCON_MMIO_BASE) {
		warnx("guest ram %zu is outside [%llu, %llu]", ram_size,
		    (unsigned long long)VMM_RAM_MIN,
		    (unsigned long long)VCON_MMIO_BASE);
		return (-1);
	}
	vm->ram_size = ram_size;
	vm->ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (vm->ram == MAP_FAILED) {
		warn("mmap guest ram");
		return (-1);
	}

	memset(&region, 0, sizeof(region));
	region.slot = 0;
	region.guest_phys_addr = 0;
	region.memory_size = ram_size;
	region.userspace_addr = (uintptr_t)vm->ram;
	if (ioctl(vm->vm_fd, KVM_SET_USER_MEMORY_REGION, &region) != 0) {
		warn("KVM_SET_USER_MEMORY_REGION");
		return (-1);
	}
	return (0);
}

/*
 * The pixel window.  A memfd rather than anonymous memory because
 * the whole point is that somebody else can map it: the descriptor
 * goes to the compositor, which maps the same pages the guest draws
 * into.  Nothing is copied and nothing is parsed — the guest writes
 * pixels and says where, and the compositor reads exactly there.
 *
 * Sealed against resizing before it is shared.  A guest cannot
 * shrink a memfd it does not hold the descriptor for, but the seal
 * costs nothing and removes the question: the compositor's mapping
 * can never be made to fall off the end of the object.  Sealed
 * against future writes once our own mapping exists: that mapping,
 * the one the guest draws through, keeps working, and the descriptor
 * that goes to the compositor can neither be mapped writable nor
 * written — a compromised compositor cannot write into memory the
 * guest reads, and no second, read-only descriptor has to be minted
 * by name.
 */
int
vm_fb(struct vm *vm)
{
	struct kvm_userspace_memory_region	region;

	vm->fb = MAP_FAILED;
	vm->fb_size = 0;
	vm->fb_fd = memfd_create("swm-vmm-fb", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (vm->fb_fd == -1) {
		warn("memfd_create fb");
		return (-1);
	}
	if (ftruncate(vm->fb_fd, (off_t)BUS_SHM_REGION_SIZE) != 0) {
		warn("ftruncate fb");
		goto fail;
	}
	if (fcntl(vm->fb_fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0) {
		warn("seal fb");
		goto fail;
	}

	vm->fb = mmap(NULL, BUS_SHM_REGION_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
	    vm->fb_fd, 0);
	if (vm->fb == MAP_FAILED) {
		warn("mmap fb");
		goto fail;
	}
	if (fcntl(vm->fb_fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) != 0) {
		warn("seal fb against writes");
		(void)munmap(vm->fb, BUS_SHM_REGION_SIZE);
		vm->fb = MAP_FAILED;
		goto fail;
	}
	vm->fb_size = BUS_SHM_REGION_SIZE;

	memset(&region, 0, sizeof(region));
	region.slot = 1;
	region.guest_phys_addr = VMM_FB_BASE;
	region.memory_size = BUS_SHM_REGION_SIZE;
	region.userspace_addr = (uintptr_t)vm->fb;
	if (ioctl(vm->vm_fd, KVM_SET_USER_MEMORY_REGION, &region) != 0) {
		warn("KVM_SET_USER_MEMORY_REGION fb");
		(void)munmap(vm->fb, BUS_SHM_REGION_SIZE);
		vm->fb = MAP_FAILED;
		vm->fb_size = 0;
		goto fail;
	}
	return (0);

fail:
	(void)close(vm->fb_fd);
	vm->fb_fd = -1;
	return (-1);
}

int
vm_create(struct vm *vm, size_t ram_size, int kvm_fd)
{
	struct sigaction	sa;
	int			ver;

	memset(vm, 0, sizeof(*vm));
	vm->vcpu_fd = -1;
	/*
	 * Zero is a descriptor like any other — stdin, here, since the
	 * guest's serial rides inherited stdio.  Say what "no window"
	 * means explicitly rather than letting a memset decide.
	 */
	vm->fb_fd = -1;
	vm->fb = MAP_FAILED;
	vm->vcpu_thread = pthread_self();
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = kick_handler;
	if (sigaction(SIGUSR1, &sa, NULL) != 0) {
		warn("sigaction");
		return (-1);
	}

	/*
	 * The launcher's /dev/kvm (-M: the monitor's, or the none driver's,
	 * opened as its user), or, run standalone with none, opened by name.
	 */
	if ((vm->kvm_fd = kvm_fd) == -1 &&
	    (vm->kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC)) == -1) {
		warn("open /dev/kvm");
		return (-1);
	}

	ver = ioctl(vm->kvm_fd, KVM_GET_API_VERSION, 0);
	if (ver != KVM_API_VERSION) {
		warnx("KVM api version %d, want %d", ver, KVM_API_VERSION);
		return (-1);
	}

	vm->vm_fd = ioctl(vm->kvm_fd, KVM_CREATE_VM, 0);
	if (vm->vm_fd == -1) {
		warn("KVM_CREATE_VM");
		return (-1);
	}

	if (vm_ram(vm, ram_size) != 0)
		return (-1);
	if (arch_vm_init(vm) != 0)
		return (-1);

	/* vcpu 0 of VMM_NVCPU; the device models are written to that. */
	vm->vcpu_fd = ioctl(vm->vm_fd, KVM_CREATE_VCPU, VMM_NVCPU - 1);
	if (vm->vcpu_fd == -1) {
		warn("KVM_CREATE_VCPU");
		return (-1);
	}

	vm->run_size = (size_t)ioctl(vm->kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	vm->run = mmap(NULL, vm->run_size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, vm->vcpu_fd, 0);
	if (vm->run == MAP_FAILED) {
		warn("mmap kvm_run");
		return (-1);
	}
	vcpu_run = vm->run;

	return (0);
}

/* The registers at a triple fault, for bisecting a guest's boot. */
static void
dump_shutdown(struct vm *vm)
{
	struct kvm_regs		r;
	struct kvm_sregs	sr;

	if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &r) != 0 ||
	    ioctl(vm->vcpu_fd, KVM_GET_SREGS, &sr) != 0) {
		warnx("guest shutdown (no regs)");
		return;
	}
	warnx("cs: limit=0x%x g=%u type=%u s=%u p=%u "
	    "ds: limit=0x%x g=%u type=%u",
	    sr.cs.limit, sr.cs.g, sr.cs.type, sr.cs.s, sr.cs.present,
	    sr.ds.limit, sr.ds.g, sr.ds.type);
	warnx("shutdown: rip=0x%llx rsp=0x%llx rsi=0x%llx cr0=0x%llx "
	    "cr3=0x%llx cr4=0x%llx efer=0x%llx cs.base=0x%llx "
	    "cs.l=%u cs.db=%u",
	    (unsigned long long)r.rip, (unsigned long long)r.rsp,
	    (unsigned long long)r.rsi, (unsigned long long)sr.cr0,
	    (unsigned long long)sr.cr3, (unsigned long long)sr.cr4,
	    (unsigned long long)sr.efer, (unsigned long long)sr.cs.base,
	    sr.cs.l, sr.cs.db);
}

/*
 * A halt or a signal pending?  1 with the run's result, 0 to keep
 * going.  Checked every pass, not only on EINTR: either can land while
 * the vcpu thread is in an exit handler rather than in KVM_RUN.
 * Hostile wins: vm_halt() never lowers it, and it is read first.
 */
static int
vm_stopped(int *result)
{
	int	halt;

	halt = __atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE);
	if (halt == VMM_HALT_HOSTILE) {
		warnx("hostile guest, stopping");
		*result = VMM_EXIT_HOSTILE;
	} else if (halt == VMM_HALT_PEER) {
		warnx("peer hung up, stopping guest");
		*result = VMM_EXIT_CLEAN;
	} else if (halt == VMM_HALT_GUEST) {
		warnx("guest powered off");
		*result = VMM_EXIT_CLEAN;
	} else if (halt == VMM_HALT_REBOOT) {
		warnx("guest asked to reboot");
		*result = VMM_EXIT_REBOOT;
	} else if (halt == VMM_HALT_BROKEN) {
		warnx("a host peer broke its protocol, stopping guest");
		*result = VMM_EXIT_FAILURE;
	} else if (vmm_stop) {
		warnx("signal %d, stopping guest", (int)vmm_stop);
		*result = VMM_EXIT_CLEAN;
	} else
		return (0);
	return (1);
}

int
vm_run(struct vm *vm)
{
	int	result;

	for (;;) {
		/*
		 * Clear the kick BEFORE the stop check: a signal after
		 * the clear either raises the flag the check reads, or
		 * re-arms immediate_exit and KVM_RUN returns at once.
		 * Clearing after the check would reopen the race this
		 * closes.
		 */
		vm->run->immediate_exit = 0;
		if (vm_stopped(&result))
			return (result);
		if (ioctl(vm->vcpu_fd, KVM_RUN, 0) != 0) {
			if (errno == EINTR)
				continue;
			warn("KVM_RUN");
			return (-1);
		}

		switch (vm->run->exit_reason) {
		case KVM_EXIT_IO:
		case KVM_EXIT_MMIO:
			if (arch_handle_exit(vm) < 0)
				return (-1);
			break;
		case KVM_EXIT_HLT:
			/*
			 * Not reached with the in-kernel irqchip: KVM parks
			 * a halted vcpu inside KVM_RUN and reports HLT only
			 * with a userspace LAPIC.  A guest that halts ends at
			 * the deadline, clean; a kernel that panics reboots
			 * instead (panic=-1 on its command line) and is exit
			 * 4 at once.  Kept for the day the irqchip moves.
			 */
			warnx("guest halted");
			return (vm_verdict(VMM_EXIT_CLEAN));
		case KVM_EXIT_SHUTDOWN:
			/* A triple fault: the guest crashed, not stopped. */
			dump_shutdown(vm);
			return (vm_verdict(VMM_EXIT_CRASH));
		case KVM_EXIT_FAIL_ENTRY:
			warnx("KVM_EXIT_FAIL_ENTRY: reason 0x%llx",
			    (unsigned long long)vm->run->
			    fail_entry.hardware_entry_failure_reason);
			return (-1);
		case KVM_EXIT_INTERNAL_ERROR:
			/*
			 * An instruction the emulator cannot handle is the
			 * guest's doing: it crashed itself, and does not get
			 * to call that a failure of ours.  Anything else is
			 * KVM's, and is.
			 */
			if (vm->run->internal.suberror ==
			    KVM_INTERNAL_ERROR_EMULATION) {
				warnx("guest ran an instruction the emulator "
				    "cannot handle");
				return (vm_verdict(VMM_EXIT_CRASH));
			}
			warnx("KVM internal error %u",
			    vm->run->internal.suberror);
			return (-1);
		default:
			warnx("unhandled exit reason %u",
			    vm->run->exit_reason);
			return (-1);
		}
	}
}
