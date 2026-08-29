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

#include "vmm/vmm.h"

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

/* Definition lives in main.c; kvm.c reads it via the header extern. */

int
vm_create(struct vm *vm, size_t ram_size)
{
	struct kvm_userspace_memory_region	region;
	int					 ver;

	memset(vm, 0, sizeof(*vm));
	vm->vcpu_fd = -1;

	vm->kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (vm->kvm_fd == -1) {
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

	if (arch_vm_init(vm) != 0)
		return (-1);

	vm->vcpu_fd = ioctl(vm->vm_fd, KVM_CREATE_VCPU, 0);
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

	return (0);
}

int
vm_run(struct vm *vm)
{
	for (;;) {
		if (ioctl(vm->vcpu_fd, KVM_RUN, 0) != 0) {
			if (errno == EINTR) {
				if (vmm_deadline) {
					warnx("deadline reached, "
					    "stopping guest");
					return (0);
				}
				continue;
			}
			warn("KVM_RUN");
			return (-1);
		}

		switch (vm->run->exit_reason) {
		case KVM_EXIT_IO:
		case KVM_EXIT_MMIO: {
			int	rv = arch_handle_exit(vm);

			if (rv == 1)
				return (0);
			if (rv < 0)
				return (-1);
			break;
		}
		case KVM_EXIT_HLT:
			warnx("guest halted");
			return (0);
		case KVM_EXIT_SHUTDOWN: {
			struct kvm_regs		r;
			struct kvm_sregs	sr;

			if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &r) == 0 &&
			    ioctl(vm->vcpu_fd, KVM_GET_SREGS, &sr) == 0) {
				warnx("cs: limit=0x%x g=%u type=%u s=%u p=%u "
				    "ds: limit=0x%x g=%u type=%u",
				    sr.cs.limit, sr.cs.g, sr.cs.type,
				    sr.cs.s, sr.cs.present,
				    sr.ds.limit, sr.ds.g, sr.ds.type);
				warnx("shutdown: rip=0x%llx rsp=0x%llx "
				    "rsi=0x%llx cr0=0x%llx cr3=0x%llx "
				    "cr4=0x%llx efer=0x%llx cs.base=0x%llx "
				    "cs.l=%u cs.db=%u",
				    (unsigned long long)r.rip,
				    (unsigned long long)r.rsp,
				    (unsigned long long)r.rsi,
				    (unsigned long long)sr.cr0,
				    (unsigned long long)sr.cr3,
				    (unsigned long long)sr.cr4,
				    (unsigned long long)sr.efer,
				    (unsigned long long)sr.cs.base,
				    sr.cs.l, sr.cs.db);
			} else
				warnx("guest shutdown (no regs)");
			return (0);
		}
		case KVM_EXIT_FAIL_ENTRY:
			warnx("KVM_EXIT_FAIL_ENTRY: reason 0x%llx",
			    (unsigned long long)vm->run->
			    fail_entry.hardware_entry_failure_reason);
			return (-1);
		case KVM_EXIT_INTERNAL_ERROR:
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
