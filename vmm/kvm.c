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

/* glibc and musl may predate it; the kernel's value (6.3). */
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL	0x0008U
#endif

int	vmm_halt;

/*
 * The vm whose vcpus vm_kick() stores into, from signal handlers.  Set,
 * with every vcpu's kvm_run mapped and nvcpu final, before the handlers
 * that read it are installed.
 */
static struct vm	*kick_vm;

/*
 * Async-signal-safe: one store into each vcpu's mmapped kvm_run.  A
 * signal that lands between a run loop's stop check and the KVM_RUN
 * ioctl is consumed outside the guest; without this store a spinning
 * guest then never exits.  With it, KVM_RUN returns EINTR at once and
 * the loop sees the flag it raced.
 */
void
vm_kick(void)
{
	int	i;

	struct vm	*vm;

	if ((vm = __atomic_load_n(&kick_vm, __ATOMIC_ACQUIRE)) == NULL)
		return;
	for (i = 0; i < vm->nvcpu; i++)
		if (vm->vcpu[i].run != NULL)
			vm->vcpu[i].run->immediate_exit = 1;
}

/* SIGUSR1 exists only to make KVM_RUN return; see vm_halt(). */
static void
kick_handler(int sig)
{
	(void)sig;
	vm_kick();
}

/*
 * Every vcpu thread out of KVM_RUN: SIGUSR1 to each one live.  A vcpu
 * thread clears its live flag under the same lock before it returns, so
 * none is signalled once it is gone -- an io thread's vm_halt may come
 * at any time, and pthread_kill of a joined thread is undefined.
 */
static void
vm_kick_all(struct vm *vm)
{
	int	i;

	(void)pthread_mutex_lock(&vm->lock);
	for (i = 0; i < vm->nvcpu; i++)
		if (vm->vcpu[i].live)
			(void)pthread_kill(vm->vcpu[i].thread, SIGUSR1);
	(void)pthread_mutex_unlock(&vm->lock);
}

/*
 * A device model or a vcpu, from any thread, ends the guest: record
 * why, then kick every vcpu thread out of KVM_RUN so each run loop sees
 * it.  The reasons are numbered by severity and the worse one stands: a
 * guest that lied to a device and then powers itself off, or whose
 * peer hangs up a moment later, is hostile; a guest that asked to
 * reboot as its peer hung up rebooted; one vcpu's triple fault is the
 * guest's crash whatever the others were doing.  The reason that
 * reaches the exit code is the worst one recorded, never the last.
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
	vm_kick_all(vm);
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
	return (__atomic_load_n(&vmm_stop, __ATOMIC_ACQUIRE) != 0 ||
	    __atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE) != 0);
}

/*
 * A memfd of size bytes, sealed against resizing, mapped shared, and
 * made memslot slot at guest physical gpa.  A memfd rather than anonymous
 * memory because another process maps it: the compositor the pixel
 * window.  Guest RAM is one too, though no other process gets it now
 * (vm_ram).  Sealed against resizing before anyone else holds it, so a
 * mapping of it can never be made to fall off its end; then seals, those
 * that must wait for our own mapping (the window's F_SEAL_FUTURE_WRITE),
 * and last F_SEAL_SEAL, so no holder adds one -- a write seal would make
 * every MADV_REMOVE fail.  Never executable (MFD_NOEXEC_SEAL): what a
 * guest writes is never run by descriptor.  0 with *fdp and *mapp set, or
 * -1 with nothing left open or mapped.
 */
static int
vm_memfd_slot(struct vm *vm, const char *name, uint32_t slot, uint64_t gpa,
    size_t size, unsigned int seals, int *fdp, uint8_t **mapp)
{
	struct kvm_userspace_memory_region	 region;
	uint8_t					*p = MAP_FAILED;
	int					 fd;

	if ((fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING |
	    MFD_NOEXEC_SEAL)) == -1) {
		warn("memfd_create %s", name);
		return (-1);
	}
	if (ftruncate(fd, (off_t)size) != 0 ||
	    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0) {
		warn("size and seal %s", name);
		goto fail;
	}
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		warn("mmap %s", name);
		goto fail;
	}
	if (fcntl(fd, F_ADD_SEALS, seals | F_SEAL_SEAL) != 0) {
		warn("seal %s", name);
		goto fail;
	}
	memset(&region, 0, sizeof(region));
	region.slot = slot;
	region.guest_phys_addr = gpa;
	region.memory_size = size;
	region.userspace_addr = (uintptr_t)p;
	if (ioctl(vm->vm_fd, KVM_SET_USER_MEMORY_REGION, &region) != 0) {
		warn("KVM_SET_USER_MEMORY_REGION %s", name);
		goto fail;
	}
	*fdp = fd;
	*mapp = p;
	return (0);

fail:
	if (p != MAP_FAILED)
		(void)munmap(p, size);
	(void)close(fd);
	return (-1);
}

/*
 * No halt-poll: KVM would spin a halted vcpu up to 200 us (its default)
 * before it sleeps, on this VMM's CPU and inside its cgroup's cpu.max.
 * A gfx VM halts at each of vkr's ring sleeps: with the poll, the gfx VM
 * and its client took 37.7 CPU-seconds over the measure's 30 s of
 * Chromium at 1080p on a Rocket Lake desktop and missed its frames; without, 16.6 and the
 * frames of Venus in dom0 (doc/gpu.md, "The gfx VM against Venus in
 * dom0").  A kernel without the cap keeps its poll, said.
 */
static void
halt_poll_off(struct vm *vm)
{
	struct kvm_enable_cap	cap;

	if (ioctl(vm->vm_fd, KVM_CHECK_EXTENSION, KVM_CAP_HALT_POLL) <= 0) {
		warnx("vm: KVM has no per-VM halt-poll; the host's stays");
		return;
	}
	memset(&cap, 0, sizeof(cap));
	cap.cap = KVM_CAP_HALT_POLL;
	cap.args[0] = 0;
	if (ioctl(vm->vm_fd, KVM_ENABLE_CAP, &cap) != 0)
		warn("vm: KVM_CAP_HALT_POLL; the host's halt-poll stays");
}

/*
 * Guest RAM: one memfd, memslot 0 at guest physical 0.  It stays in this
 * process: vmm-gfx never gets it, as the 3D paths take host blobs only
 * (doc/design-vm-gpu.md, decision 5).  It is a memfd, made as
 * one for vmm-gfx to map, and decision 5 left it no other reader: back to
 * anonymous memory is a change of its own.  Its pages are made as the
 * guest touches them -- a read too, where anonymous memory mapped the
 * zero page -- and the balloon gives them back with MADV_REMOVE
 * (virtio_balloon.c).
 */
static int
vm_ram(struct vm *vm, size_t ram_size)
{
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
	/* KVM's memslot is whole pages; say so, not EINVAL. */
	if (ram_size % (size_t)sysconf(_SC_PAGESIZE) != 0) {
		warnx("guest ram %zu is not whole pages", ram_size);
		return (-1);
	}
	if (vm_memfd_slot(vm, "swm-vmm-ram", 0, 0, ram_size, 0, &vm->ram_fd,
	    &vm->ram) != 0)
		return (-1);
	vm->ram_size = ram_size;
	return (0);
}

/*
 * The pixel window, memslot 1 at VMM_FB_BASE.  The descriptor goes to the
 * compositor, which maps the same pages the guest draws into.  Nothing is
 * copied and nothing is parsed -- the guest writes pixels and says where,
 * and the compositor reads exactly there.  Sealed against future writes
 * once our own mapping exists: that mapping, the one the guest draws
 * through, keeps working, and the descriptor that goes to the compositor
 * can neither be mapped writable nor written -- a compromised compositor
 * cannot write into memory the guest reads, and no second, read-only
 * descriptor has to be minted by name.
 */
int
vm_fb(struct vm *vm)
{
	vm->fb = MAP_FAILED;
	vm->fb_size = 0;
	vm->fb_fd = -1;
	if (vm_memfd_slot(vm, "swm-vmm-fb", 1, VMM_FB_BASE,
	    BUS_SHM_REGION_SIZE, F_SEAL_FUTURE_WRITE, &vm->fb_fd, &vm->fb) != 0)
		return (-1);
	vm->fb_size = BUS_SHM_REGION_SIZE;
	return (0);
}

int
vm_create(struct vm *vm, size_t ram_size, int kvm_fd, int nvcpu, int gfx)
{
	struct sigaction	sa;
	struct vcpu		*v;
	int			ver, max, i;

	/* A handler of a vm made before must not read this one half-made. */
	__atomic_store_n(&kick_vm, NULL, __ATOMIC_RELEASE);
	memset(vm, 0, sizeof(*vm));
	vm->gfx = gfx;
	/*
	 * Zero is a descriptor like any other — stdin, here, since the
	 * guest's serial rides inherited stdio.  Say what "no window"
	 * means explicitly rather than letting a memset decide.
	 */
	vm->fb_fd = -1;
	vm->fb = MAP_FAILED;
	vm->ram_fd = -1;
	for (i = 0; i < VMM_NVCPU_MAX; i++)
		vm->vcpu[i].fd = -1;
	if (nvcpu < 1 || nvcpu > VMM_NVCPU_MAX) {
		warnx("%d vcpus is outside [1, %d]", nvcpu, VMM_NVCPU_MAX);
		return (-1);
	}
	if (pthread_mutex_init(&vm->lock, NULL) != 0) {
		warnx("vm lock");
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
	max = ioctl(vm->vm_fd, KVM_CHECK_EXTENSION, KVM_CAP_MAX_VCPUS);
	if (max > 0 && nvcpu > max) {
		warnx("%d vcpus: kvm takes %d", nvcpu, max);
		return (-1);
	}
	halt_poll_off(vm);

	if (vm_ram(vm, ram_size) != 0)
		return (-1);
	/* The irqchip before any vcpu: each comes up with its LAPIC. */
	if (arch_vm_init(vm) != 0)
		return (-1);

	vm->run_size = (size_t)ioctl(vm->kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	for (i = 0; i < nvcpu; i++) {
		v = &vm->vcpu[i];
		v->vm = vm;
		v->id = i;
		v->fd = ioctl(vm->vm_fd, KVM_CREATE_VCPU, i);
		if (v->fd == -1) {
			warn("KVM_CREATE_VCPU %d", i);
			return (-1);
		}
		v->run = mmap(NULL, vm->run_size, PROT_READ | PROT_WRITE,
		    MAP_SHARED, v->fd, 0);
		if (v->run == MAP_FAILED) {
			v->run = NULL;
			warn("mmap kvm_run %d", i);
			return (-1);
		}
		vm->nvcpu = i + 1;
	}
	/* vcpu 0 is this thread, live from the start. */
	vm->vcpu[0].thread = pthread_self();
	vm->vcpu[0].live = 1;

	/* Every run mapped and nvcpu final before the handler can read them. */
	__atomic_store_n(&kick_vm, vm, __ATOMIC_RELEASE);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = kick_handler;
	if (sigaction(SIGUSR1, &sa, NULL) != 0) {
		warn("sigaction");
		return (-1);
	}
	return (0);
}

/* The registers at a triple fault, for bisecting a guest's boot. */
static void
dump_shutdown(struct vcpu *v)
{
	struct kvm_regs		r;
	struct kvm_sregs	sr;

	if (ioctl(v->fd, KVM_GET_REGS, &r) != 0 ||
	    ioctl(v->fd, KVM_GET_SREGS, &sr) != 0) {
		warnx("vcpu %d shutdown (no regs)", v->id);
		return;
	}
	warnx("vcpu %d shut down", v->id);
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
 * Hostile wins: vm_halt() never lowers it, and it is read first.  say:
 * the reason goes to the log -- once, by vm_run after every vcpu is out,
 * so it is the worst any recorded, not the first one vcpu saw.
 */
static int
vm_stopped(int *result, int say)
{
	int	halt;

	halt = __atomic_load_n(&vmm_halt, __ATOMIC_ACQUIRE);
	if (halt == VMM_HALT_HOSTILE) {
		if (say)
			warnx("hostile guest, stopping");
		*result = VMM_EXIT_HOSTILE;
	} else if (halt == VMM_HALT_PEER) {
		if (say)
			warnx("peer hung up, stopping guest");
		*result = VMM_EXIT_CLEAN;
	} else if (halt == VMM_HALT_GUEST) {
		if (say)
			warnx("guest powered off");
		*result = VMM_EXIT_CLEAN;
	} else if (halt == VMM_HALT_REBOOT) {
		if (say)
			warnx("guest asked to reboot");
		*result = VMM_EXIT_REBOOT;
	} else if (halt == VMM_HALT_GPU_TAKEN) {
		if (say)
			warnx("the host asked for the GPU back, stopping "
			    "guest");
		*result = VMM_EXIT_GPU_TAKEN;
	} else if (halt == VMM_HALT_BROKEN) {
		if (say)
			warnx("a host peer broke its protocol, stopping guest");
		*result = VMM_EXIT_FAILURE;
	} else if (halt == VMM_HALT_FAILURE) {
		*result = -1;
	} else if (halt == VMM_HALT_CRASH) {
		*result = VMM_EXIT_CRASH;
	} else if (halt == VMM_HALT_GPU_ERROR) {
		if (say)
			warnx("a device error on the GPU, stopping guest");
		*result = VMM_EXIT_GPU_ERROR;
	} else if (__atomic_load_n(&vmm_stop, __ATOMIC_ACQUIRE) != 0) {
		if (say)
			warnx("signal %d, stopping guest", (int)vmm_stop);
		*result = VMM_EXIT_CLEAN;
	} else
		return (0);
	return (1);
}

/*
 * One vcpu's run loop, on its own thread, until the guest ends.  Every
 * way a vcpu ends goes through vm_halt, so every other vcpu and the
 * devices see it: a triple fault or an instruction the emulator cannot
 * take is the guest's crash, a KVM failure the VMM's.  Returns what the
 * stop check concluded.
 */
static int
vcpu_loop(struct vcpu *v)
{
	struct vm	*vm = v->vm;
	int		 result, crash;

	for (;;) {
		/*
		 * Clear the kick BEFORE the stop check: a signal after
		 * the clear either raises the flag the check reads, or
		 * re-arms immediate_exit and KVM_RUN returns at once.
		 * Clearing after the check would reopen the race this
		 * closes.
		 */
		v->run->immediate_exit = 0;
		if (vm_stopped(&result, 0))
			return (result);
		if (ioctl(v->fd, KVM_RUN, 0) != 0) {
			/*
			 * EAGAIN: an AP that INIT/SIPI (or a spurious wakeup)
			 * moved out of its wait, with no exit to read.
			 */
			if (errno == EINTR || errno == EAGAIN)
				continue;
			/*
			 * With a GPU passed through, EFAULT is a BAR's memslot
			 * over pages VFIO took away (mmu.c,
			 * kvm_handle_error_pfn): a memslot that outlived its
			 * BAR, which the bus's order rules out.  A crash, never
			 * a retry.
			 */
			crash = vm->vfio && errno == EFAULT;
			warn("KVM_RUN vcpu %d", v->id);
			vm_halt(vm, crash ? VMM_HALT_CRASH : VMM_HALT_FAILURE);
			continue;
		}

		switch (v->run->exit_reason) {
		case KVM_EXIT_IO:
		case KVM_EXIT_MMIO:
			if (arch_handle_exit(v) < 0)
				vm_halt(vm, VMM_HALT_FAILURE);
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
			warnx("vcpu %d halted", v->id);
			vm_halt(vm, VMM_HALT_GUEST);
			break;
		case KVM_EXIT_SHUTDOWN:
			/* A triple fault: the guest crashed, not stopped. */
			dump_shutdown(v);
			vm_halt(vm, VMM_HALT_CRASH);
			break;
		case KVM_EXIT_FAIL_ENTRY:
			warnx("KVM_EXIT_FAIL_ENTRY: vcpu %d reason 0x%llx",
			    v->id, (unsigned long long)v->run->
			    fail_entry.hardware_entry_failure_reason);
			vm_halt(vm, VMM_HALT_FAILURE);
			break;
		case KVM_EXIT_INTERNAL_ERROR:
			/*
			 * An instruction the emulator cannot handle is the
			 * guest's doing: it crashed itself, and does not get
			 * to call that a failure of ours.  Anything else is
			 * KVM's, and is.
			 */
			if (v->run->internal.suberror ==
			    KVM_INTERNAL_ERROR_EMULATION) {
				warnx("vcpu %d ran an instruction the emulator "
				    "cannot handle", v->id);
				vm_halt(vm, VMM_HALT_CRASH);
				break;
			}
			warnx("KVM internal error %u on vcpu %d",
			    v->run->internal.suberror, v->id);
			vm_halt(vm, VMM_HALT_FAILURE);
			break;
		default:
			warnx("unhandled exit reason %u on vcpu %d",
			    v->run->exit_reason, v->id);
			vm_halt(vm, VMM_HALT_FAILURE);
			break;
		}
	}
}

/* An AP's thread: live while it runs, never signalled once it is not. */
static void *
vcpu_thread(void *arg)
{
	struct vcpu	*v = arg;

	(void)pthread_mutex_lock(&v->vm->lock);
	v->thread = pthread_self();
	v->live = 1;
	(void)pthread_mutex_unlock(&v->vm->lock);
	(void)vcpu_loop(v);
	(void)pthread_mutex_lock(&v->vm->lock);
	v->live = 0;
	(void)pthread_mutex_unlock(&v->vm->lock);
	return (NULL);
}

int
vm_vcpus_start(struct vm *vm)
{
	sigset_t	set, old;
	int		i, rv = 0;

	/*
	 * TERM, INT and ALRM are the main thread's (stop_handler), as they
	 * are for the io threads; USR1, the kick, each vcpu takes itself.
	 */
	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	if (pthread_sigmask(SIG_BLOCK, &set, &old) != 0) {
		warnx("vcpu threads: sigmask");
		return (-1);
	}
	for (i = 1; i < vm->nvcpu && rv == 0; i++)
		if (pthread_create(&vm->vcpu[i].handle, NULL, vcpu_thread,
		    &vm->vcpu[i]) != 0) {
			warnx("vcpu %d: thread", i);
			rv = -1;	/* main ends the VMM: none is joined */
		}
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	return (rv);
}

int
vm_run(struct vm *vm)
{
	int	result, i;

	(void)vcpu_loop(&vm->vcpu[0]);
	/*
	 * vcpu 0 is out: the guest has ended, by whatever reason any vcpu
	 * or device recorded, or by the signal.  The others see it at their
	 * next pass; kick them out of KVM_RUN (a signal reached this thread
	 * only) and join them before the devices they may be in are torn
	 * down.  The verdict is the worst once they are all out.
	 */
	(void)pthread_mutex_lock(&vm->lock);
	vm->vcpu[0].live = 0;
	(void)pthread_mutex_unlock(&vm->lock);
	vm_kick_all(vm);
	for (i = 1; i < vm->nvcpu; i++)
		(void)pthread_join(vm->vcpu[i].handle, NULL);
	if (!vm_stopped(&result, 1))	/* the worst, said once */
		result = -1;
	return (result == -1 ? -1 : vm_verdict(result));
}
