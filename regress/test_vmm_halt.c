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
 * test_vmm_halt — the halt reaches a guest that never exits, and the
 * verdict is the guest's worst deed, never its last.
 *
 * A two-byte guest, jmp $, spins with no I/O and no MMIO, so KVM_RUN
 * never returns on its own.  A second thread calls vm_halt() the way
 * the device model does, and vm_run() must come back with the halt's
 * verdict: hostile is 2, a departed peer or the guest's own power-off
 * is a clean 0.  The -t deadline goes through the same loop as a
 * signal: a clean 0 too.  A guest that executes ud2 with no IDT
 * triple-faults: a crash, 3, with no halt recorded.  And a hostile
 * verdict once recorded is not lowered by a power-off or a hang-up
 * after it, nor by a crash.  The exit codes are the numbers the
 * launcher reads, and are pinned as numbers.  And guest RAM is a
 * memfd: another process maps what the guest wrote.  Needs /dev/kvm
 * and x86_64; the run sits under a watchdog.
 */

#define _GNU_SOURCE	/* F_GET_SEALS, F_SEAL_* */

#include "vmm/vmm.h"
#include "vmm/acpi.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <err.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE	(16ULL << 20)
#define SPIN_GPA	0x1000ULL	/* where jmp $ lives */
#define KICK_MS		200		/* let the guest spin first */
#define WATCHDOG_S	30
#define KICK_DEADLINE_MS 5000		/* a kick is prompt or it is lost */

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

/* main.c's side: the signal that ends the guest.  Mirror it exactly —
 * the kick is what closes the check-then-KVM_RUN window. */
volatile sig_atomic_t vmm_stop;

static void
stop_handler(int sig)
{
	vmm_stop = sig;
	vm_kick();
}

/*
 * Every pthread_kill the VMM core makes, counted (-Wl,--wrap): a halt
 * after the vcpus are joined must make none.
 */
static int	kills;
int	__real_pthread_kill(pthread_t, int);
int	__wrap_pthread_kill(pthread_t, int);

int
__wrap_pthread_kill(pthread_t t, int sig)
{
	__atomic_add_fetch(&kills, 1, __ATOMIC_RELAXED);
	return (__real_pthread_kill(t, sig));
}

/* Wall clock of the last run: a kick that lands 30 s late is a kick
 * that did not land — the watchdog rescued a regression. */
static long long	last_ms;

static long long
now_ms(void)
{
	struct timespec	t;

	if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
		err(1, "clock_gettime");
	return ((long long)t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

struct kick {
	struct vm	*vm;
	int		 why;
};

static void *
kicker(void *arg)
{
	struct kick	*k = arg;

	(void)poll(NULL, 0, KICK_MS);
	if (k->why != 0)
		vm_halt(k->vm, k->why);
	else
		(void)alarm(1);
	return (NULL);
}

/* A VM whose one vcpu starts at SPIN_GPA. */
static void
vm_at(struct vm *vm)
{
	struct kvm_regs	regs;

	if (vm_create(vm, RAM_SIZE, -1, 1, 0) != 0)
		errx(1, "vm_create");
	if (arch_vcpu_init(vm) != 0)
		errx(1, "arch_vcpu_init");
	if (ioctl(vm->vcpu[0].fd, KVM_GET_REGS, &regs) != 0)
		err(1, "KVM_GET_REGS");
	regs.rip = SPIN_GPA;
	if (ioctl(vm->vcpu[0].fd, KVM_SET_REGS, &regs) != 0)
		err(1, "KVM_SET_REGS");
}

/* A VM whose one vcpu spins at SPIN_GPA forever. */
static void
spinning_vm(struct vm *vm)
{
	vm_at(vm);
	vm->ram[SPIN_GPA] = 0xeb;	/* jmp $ */
	vm->ram[SPIN_GPA + 1] = 0xfe;
}

/*
 * A VM whose one vcpu executes ud2 with no IDT: #UD, then #DF with no
 * handler for that either, then the triple fault, whatever RAM holds.
 */
static void
crashing_vm(struct vm *vm)
{
	struct kvm_sregs	sregs;

	vm_at(vm);
	vm->ram[SPIN_GPA] = 0x0f;	/* ud2 */
	vm->ram[SPIN_GPA + 1] = 0x0b;
	if (ioctl(vm->vcpu[0].fd, KVM_GET_SREGS, &sregs) != 0)
		err(1, "KVM_GET_SREGS");
	sregs.idt.limit = 0;
	if (ioctl(vm->vcpu[0].fd, KVM_SET_SREGS, &sregs) != 0)
		err(1, "KVM_SET_SREGS");
}

/* A kicker on a thread with the vcpus' signals blocked; returns it. */
static pthread_t
kick_later(struct kick *k)
{
	sigset_t	set, old;
	pthread_t	t;

	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &set, &old);
	if (pthread_create(&t, NULL, kicker, k) != 0)
		errx(1, "pthread_create");
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	return (t);
}

/*
 * Run the spinning guest, kick it from another thread, return
 * vm_run's verdict.  The kicker is created with the vcpu's signals
 * blocked, as the device model's io thread is, so a signal can only
 * land on the thread inside KVM_RUN.
 */
static int
run_kicked(int why)
{
	struct vm	vm;
	struct kick	k;
	pthread_t	t;
	int		rv;

	spinning_vm(&vm);
	vmm_halt = 0;
	vmm_stop = 0;
	k.vm = &vm;
	k.why = why;
	t = kick_later(&k);
	last_ms = now_ms();
	rv = vm_run(&vm);
	last_ms = now_ms() - last_ms;
	(void)pthread_join(t, NULL);
	return (rv);
}

/*
 * Guest RAM is a memfd another process could map (vmm-gfx never does,
 * doc/design-vm-gpu.md decision 5):
 * the guest stores a word and spins; once it is halted a child -- a
 * separate process -- maps the memfd and finds the guest's word, and
 * writes one the VMM's own mapping then reads.  The memfd is sealed
 * against resizing.
 */
static void
shared_ram(void)
{
	/* movl $'SWVM', 0x2000; jmp $ */
	static const uint8_t	code[] = {
		0xc7, 0x05, 0x00, 0x20, 0x00, 0x00, 'S', 'W', 'V', 'M',
		0xeb, 0xfe
	};
	struct vm	vm;
	struct kick	k;
	pthread_t	t;
	pid_t		pid;
	int		status, seals;

	vm_at(&vm);
	memcpy(vm.ram + SPIN_GPA, code, sizeof(code));
	vmm_halt = 0;
	vmm_stop = 0;
	k.vm = &vm;
	k.why = VMM_HALT_PEER;
	t = kick_later(&k);
	CHECK(vm_run(&vm) == 0, "ram: the guest stores a word and is halted");
	(void)pthread_join(t, NULL);
	CHECK(memcmp(vm.ram + 0x2000, "SWVM", 4) == 0,
	    "ram: the guest's word is in the VMM's own mapping");

	seals = fcntl(vm.ram_fd, F_GET_SEALS);
	CHECK(vm.ram_fd > 2 && seals != -1 &&
	    (seals & (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) ==
	    (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) &&
	    (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) == 0,
	    "ram: a memfd, sealed against resizing and more seals, writable");

	if ((pid = fork()) == 0) {
		uint8_t	*m;

		m = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
		    vm.ram_fd, 0);
		if (m == MAP_FAILED || memcmp(m + 0x2000, "SWVM", 4) != 0)
			_exit(1);
		memcpy(m + 0x3000, "GFX!", 4);
		_exit(0);
	}
	CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "ram: another process maps the memfd and reads the guest's word");
	CHECK(memcmp(vm.ram + 0x3000, "GFX!", 4) == 0,
	    "ram: and what it writes is in the guest's RAM");
}

/*
 * An AP made runnable at rip, flat protected mode as the BSP: what the
 * guest's INIT/SIPI would do, done by the test so the AP runs our code.
 * The real INIT/SIPI path, and KVM_RUN's EAGAIN after it, run in
 * test_kernel.sh's -c 4 boot, where a guest kernel brings its APs up.
 * The AP's own sregs, its APIC base among them, kept but the segments.
 */
static void
ap_runnable(struct vm *vm, int i, uint64_t rip, int no_idt)
{
	struct kvm_sregs	bsp, ap;
	struct kvm_regs		regs;
	struct kvm_mp_state	mp;

	if (ioctl(vm->vcpu[0].fd, KVM_GET_SREGS, &bsp) != 0 ||
	    ioctl(vm->vcpu[i].fd, KVM_GET_SREGS, &ap) != 0)
		err(1, "KVM_GET_SREGS");
	ap.cs = bsp.cs;
	ap.ds = ap.es = ap.fs = ap.gs = ap.ss = bsp.ds;
	ap.cr0 = bsp.cr0;
	ap.cr4 = bsp.cr4;
	if (no_idt)
		ap.idt.limit = 0;
	if (ioctl(vm->vcpu[i].fd, KVM_SET_SREGS, &ap) != 0)
		err(1, "KVM_SET_SREGS");
	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;
	regs.rip = rip;
	if (ioctl(vm->vcpu[i].fd, KVM_SET_REGS, &regs) != 0)
		err(1, "KVM_SET_REGS");
	memset(&mp, 0, sizeof(mp));
	mp.mp_state = KVM_MP_STATE_RUNNABLE;
	if (ioctl(vm->vcpu[i].fd, KVM_SET_MP_STATE, &mp) != 0)
		err(1, "KVM_SET_MP_STATE");
}

/* n vcpus spinning at SPIN_GPA; with crash_ap, that AP runs ud2 instead. */
static void
smp_vm(struct vm *vm, int n, int crash_ap)
{
	struct kvm_regs	regs;
	int		i;

	if (vm_create(vm, RAM_SIZE, -1, n, 0) != 0)
		errx(1, "vm_create %d vcpus", n);
	if (arch_vcpu_init(vm) != 0)
		errx(1, "arch_vcpu_init");
	if (ioctl(vm->vcpu[0].fd, KVM_GET_REGS, &regs) != 0)
		err(1, "KVM_GET_REGS");
	regs.rip = SPIN_GPA;
	if (ioctl(vm->vcpu[0].fd, KVM_SET_REGS, &regs) != 0)
		err(1, "KVM_SET_REGS");
	vm->ram[SPIN_GPA] = 0xeb;		/* jmp $ */
	vm->ram[SPIN_GPA + 1] = 0xfe;
	vm->ram[SPIN_GPA + 0x10] = 0x0f;	/* ud2 */
	vm->ram[SPIN_GPA + 0x11] = 0x0b;
	for (i = 1; i < n; i++)
		ap_runnable(vm, i, i == crash_ap ? SPIN_GPA + 0x10 : SPIN_GPA,
		    i == crash_ap);
}


/*
 * More than one vcpu: the halt reaches
 * every vcpu and vm_run comes back with all of them joined; a halt from
 * another thread before the APs exist, and after they are gone, signals
 * no thread that is not there; one AP's triple fault ends the guest as a
 * crash; the deadline reaches spinning APs; and the run works under the
 * VMM's own seccomp filter, which allows no clone.
 */
static void
smp(void)
{
	struct vm	vm;
	struct kick	k;
	pthread_t	t;
	int		rv, i, live;

	smp_vm(&vm, 4, 0);
	vmm_halt = 0;
	vmm_stop = 0;
	vm_halt(&vm, VMM_HALT_PEER);	/* before the APs: vcpu 0 alone */
	vmm_halt = 0;
	if (vm_vcpus_start(&vm) != 0)
		errx(1, "vm_vcpus_start");
	k.vm = &vm;
	k.why = VMM_HALT_PEER;
	t = kick_later(&k);
	last_ms = now_ms();
	rv = vm_run(&vm);
	last_ms = now_ms() - last_ms;
	(void)pthread_join(t, NULL);
	for (live = 0, i = 0; i < vm.nvcpu; i++)
		live += vm.vcpu[i].live;
	CHECK(rv == 0 && live == 0 && last_ms < KICK_DEADLINE_MS,
	    "smp: a halt reaches 4 spinning vcpus, all joined, verdict 0");
	i = __atomic_load_n(&kills, __ATOMIC_RELAXED);
	vm_halt(&vm, VMM_HALT_PEER);	/* after: no thread is signalled */
	CHECK(__atomic_load_n(&kills, __ATOMIC_RELAXED) == i,
	    "smp: a halt after the join signals no thread");

	(void)alarm(WATCHDOG_S);	/* no kicker: the crash ends it */
	smp_vm(&vm, 4, 2);
	vmm_halt = 0;
	vmm_stop = 0;
	if (vm_vcpus_start(&vm) != 0)
		errx(1, "vm_vcpus_start");
	rv = vm_run(&vm);
	CHECK(rv == 3 && vmm_halt == VMM_HALT_CRASH,
	    "smp: one AP's triple fault ends every vcpu, a crash");

	/* An AP that writes the sleep port powers the guest off: clean. */
	(void)alarm(WATCHDOG_S);
	smp_vm(&vm, 4, 0);
	{
		/* movb $SLP_EN, %al; movw $port, %dx; outb %al, (%dx); jmp $ */
		static const uint8_t	off[] = {
			0xb0, ACPI_SLP_EN,
			0x66, 0xba, ACPI_SLEEP_CTL_PORT & 0xff,
			ACPI_SLEEP_CTL_PORT >> 8,
			0xee, 0xeb, 0xfe
		};

		memcpy(vm.ram + SPIN_GPA + 0x20, off, sizeof(off));
		ap_runnable(&vm, 3, SPIN_GPA + 0x20, 0);
	}
	vmm_halt = 0;
	vmm_stop = 0;
	if (vm_vcpus_start(&vm) != 0)
		errx(1, "vm_vcpus_start");
	rv = vm_run(&vm);
	CHECK(rv == 0 && vmm_halt == VMM_HALT_GUEST,
	    "smp: an AP powers the guest off, every vcpu stops, clean");

	/* An AP whose KVM_RUN fails is the VMM's failure: -1. */
	(void)alarm(WATCHDOG_S);
	smp_vm(&vm, 4, 0);
	(void)close(vm.vcpu[1].fd);
	vmm_halt = 0;
	vmm_stop = 0;
	if (vm_vcpus_start(&vm) != 0)
		errx(1, "vm_vcpus_start");
	rv = vm_run(&vm);
	CHECK(rv == -1 && vmm_halt == VMM_HALT_FAILURE,
	    "smp: an AP's KVM_RUN failing ends every vcpu, the VMM's failure");

	(void)alarm(WATCHDOG_S);
	smp_vm(&vm, 4, 0);
	vmm_halt = 0;
	vmm_stop = 0;
	if (vm_vcpus_start(&vm) != 0)
		errx(1, "vm_vcpus_start");
	k.vm = &vm;
	k.why = 0;		/* the deadline: SIGALRM, to this thread */
	t = kick_later(&k);
	last_ms = now_ms();
	rv = vm_run(&vm);
	last_ms = now_ms() - last_ms;
	(void)pthread_join(t, NULL);
	CHECK(rv == 0 && vmm_stop == SIGALRM && last_ms < KICK_DEADLINE_MS,
	    "smp: the deadline reaches spinning APs, verdict 0");
}

/* The same, in a child under the VMM's filter: it allows no clone. */
static void
smp_seccomp(void)
{
	struct vm	vm;
	struct kick	k;
	pid_t		pid;
	int		status;

	if ((pid = fork()) == 0) {
		(void)alarm(WATCHDOG_S);
		smp_vm(&vm, 4, 0);
		vmm_halt = 0;
		vmm_stop = 0;
		if (vm_vcpus_start(&vm) != 0)
			_exit(10);
		k.vm = &vm;
		k.why = VMM_HALT_PEER;
		(void)kick_later(&k);	/* before the filter, as io threads */
		if (vmm_seccomp_install(0, -1, NULL, 0, 0, NULL, 0) != 0)
			_exit(11);
		_exit(vm_run(&vm) == 0 ? 0 : 12);
	}
	CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "smp: 4 vcpus run and stop under the VMM's seccomp filter");
}

/*
 * The cpuid one vcpu of n sees: leaf 1's APIC id, count and HTT; leaf
 * 4's cores; leaves 0xb and 0x1f rewritten as n cores of one thread,
 * whatever the host had there.
 */
static void
cpuid_topology(void)
{
	struct {
		struct kvm_cpuid2	c;
		struct kvm_cpuid_entry2	e[16];
	} b;
	struct kvm_cpuid_entry2	*e;
	uint32_t		 i;
	int			 l1 = 0, l4 = 0, t0 = 0, t1 = 0, t2 = 0;

	memset(&b, 0, sizeof(b));
	b.c.nent = 5;
	b.e[0].function = 1;
	b.e[0].ebx = 0x07000800U;	/* the host's APIC id 7, count 0 */
	b.e[1].function = 4;
	b.e[1].eax = 0xfc004121U;	/* host: 64 cores, shared by 2 */
	b.e[2].function = 0xb;		/* KVM's: subleaf 0, zeroed */
	b.e[2].edx = 9;
	b.e[3].function = 0x1f;		/* a hybrid host's die level */
	b.e[3].index = 3;
	b.e[3].ecx = 3 | 5U << 8;
	b.e[4].function = 4;
	b.e[4].index = 3;
	b.e[4].eax = 0x00000163U;	/* the L3: level 3, unified */
	cpuid_vcpu(&b.c, 16, 3, 6);
	for (i = 0; i < b.c.nent; i++) {
		e = &b.e[i];
		if (e->function == 1)
			l1 = (e->ebx >> 24) == 3 &&
			    ((e->ebx >> 16) & 0xff) == 6 &&
			    (e->edx & (1U << 28)) != 0;
		else if (e->function == 4 && e->index == 0)
			l4 += (e->eax >> 26) == 5 &&
			    ((e->eax >> 14) & 0xfff) == 0 &&
			    (e->eax & 0x3fff) == 0x0121;
		else if (e->function == 4 && e->index == 3)
			l4 += (e->eax >> 26) == 5 &&
			    ((e->eax >> 14) & 0xfff) == 5;
		else if ((e->function == 0xb || e->function == 0x1f) &&
		    e->edx == 3) {
			if (e->index == 0 && e->eax == 0 && e->ebx == 1 &&
			    e->ecx == (0 | 1U << 8))
				t0++;
			else if (e->index == 1 && e->eax == 3 &&
			    e->ebx == 6 && e->ecx == (1 | 2U << 8))
				t1++;
			else if (e->index == 2 && e->ecx == 2)
				t2++;
		} else if (e->function == 0xb || e->function == 0x1f)
			t0 = -100;	/* a host entry left behind */
	}
	CHECK(l1 && l4 == 2,
	    "cpuid: leaf 1's APIC id, count, HTT; leaf 4: cores, a shared L3");
	CHECK(t0 == 2 && t1 == 2 && t2 == 2 && b.c.nent == 3 + 6,
	    "cpuid: 0xb and 0x1f, n cores of one thread, the host's gone");

	/* One vcpu: no HTT, a core shift of 0. */
	memset(&b, 0, sizeof(b));
	b.c.nent = 1;
	b.e[0].function = 1;
	b.e[0].edx = 1U << 28;
	cpuid_vcpu(&b.c, 16, 0, 1);
	for (l1 = t1 = 0, i = 0; i < b.c.nent; i++) {
		e = &b.e[i];
		if (e->function == 1)
			l1 = (e->edx & (1U << 28)) == 0 &&
			    ((e->ebx >> 16) & 0xff) == 1;
		else if (e->function == 0xb && e->index == 1)
			t1 = e->eax == 0 && e->ebx == 1;
	}
	CHECK(l1 && t1, "cpuid: one vcpu, no HTT, a core shift of 0");
}

int
main(void)
{
	struct sigaction	sa;

	if (access("/dev/kvm", R_OK | W_OK) != 0) {
		fprintf(stderr, "SKIP: no /dev/kvm\n");
		return (0);
	}
	(void)alarm(WATCHDOG_S);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stop_handler;
	if (sigaction(SIGALRM, &sa, NULL) != 0)
		err(1, "sigaction");

	fprintf(stderr, "--- test_vmm_halt ---\n");

	/* The numbers are the contract the launcher reads. */
	CHECK(VMM_EXIT_CLEAN == 0 && VMM_EXIT_FAILURE == 1 &&
	    VMM_EXIT_HOSTILE == 2 && VMM_EXIT_CRASH == 3 &&
	    VMM_EXIT_REBOOT == 4,
	    "the exit codes are 0, 1, 2, 3 and 4, as the launcher reads them");

	CHECK(run_kicked(VMM_HALT_HOSTILE) == 2,
	    "halt: hostile reaches a spinning guest, verdict 2");
	CHECK(last_ms < KICK_DEADLINE_MS,
	    "halt: the hostile kick lands promptly, not via watchdog");
	(void)alarm(WATCHDOG_S);
	CHECK(run_kicked(VMM_HALT_PEER) == 0,
	    "halt: a departed peer reaches a spinning guest, verdict 0");
	CHECK(last_ms < KICK_DEADLINE_MS,
	    "halt: the peer kick lands promptly, not via watchdog");
	(void)alarm(WATCHDOG_S);
	CHECK(run_kicked(VMM_HALT_GUEST) == 0,
	    "halt: the guest's own power-off reaches a spinning guest, "
	    "verdict 0");
	CHECK(last_ms < KICK_DEADLINE_MS,
	    "halt: the power-off kick lands promptly, not via watchdog");
	(void)alarm(WATCHDOG_S);
	CHECK(run_kicked(VMM_HALT_REBOOT) == 4,
	    "halt: the guest's reboot reaches a spinning guest, verdict 4");
	CHECK(last_ms < KICK_DEADLINE_MS,
	    "halt: the reboot kick lands promptly, not via watchdog");
	(void)alarm(WATCHDOG_S);
	CHECK(run_kicked(VMM_HALT_BROKEN) == 1,
	    "halt: a host peer's broken protocol stops the guest, verdict 1");
	CHECK(last_ms < KICK_DEADLINE_MS,
	    "halt: the broken-protocol kick lands promptly");
	(void)alarm(WATCHDOG_S);
	CHECK(run_kicked(0) == 0 && vmm_stop == SIGALRM,
	    "halt: the deadline signal reaches a spinning guest, verdict 0");
	CHECK(last_ms < KICK_DEADLINE_MS,
	    "halt: the deadline lands promptly, not via watchdog");

	/*
	 * The kick outside KVM_RUN: a verdict recorded before the loop
	 * ever enters the guest must be seen without entering it.
	 * vm_halt() self-kicks on this thread; if the immediate-exit
	 * store is gone, this spins until the watchdog instead.
	 */
	(void)alarm(WATCHDOG_S);
	{
		struct vm	vm2;

		spinning_vm(&vm2);
		vmm_stop = 0;
		vmm_halt = 0;
		vm_halt(&vm2, VMM_HALT_HOSTILE);
		last_ms = now_ms();
		CHECK(vm_run(&vm2) == 2,
		    "halt: a verdict set before KVM_RUN needs no guest entry");
		last_ms = now_ms() - last_ms;
		CHECK(last_ms < KICK_DEADLINE_MS,
		    "halt: the pre-run verdict lands promptly");
	}

	/*
	 * A guest that crashes: 3, recorded as the crash, so every vcpu
	 * and the devices see it.
	 */
	(void)alarm(WATCHDOG_S);
	{
		struct vm	vm3;

		crashing_vm(&vm3);
		vmm_stop = 0;
		vmm_halt = 0;
		last_ms = now_ms();
		CHECK(vm_run(&vm3) == 3 && vmm_halt == VMM_HALT_CRASH,
		    "crash: a triple fault is verdict 3, recorded as a crash");
		last_ms = now_ms() - last_ms;
		CHECK(last_ms < KICK_DEADLINE_MS,
		    "crash: the triple fault lands at once");
	}

	/*
	 * Hostile is final.  Recorded, then the guest powers off and
	 * the peer hangs up: still hostile, and the run says so.  And
	 * whatever the loop concludes on its own — a clean halt, a
	 * crash — the verdict outranks it.
	 */
	(void)alarm(WATCHDOG_S);
	{
		struct vm	vm4;

		spinning_vm(&vm4);
		vmm_stop = 0;
		vmm_halt = 0;
		vm_halt(&vm4, VMM_HALT_HOSTILE);
		vm_halt(&vm4, VMM_HALT_GUEST);
		vm_halt(&vm4, VMM_HALT_PEER);
		CHECK(vmm_halt == VMM_HALT_HOSTILE,
		    "verdict: a hostile halt is not lowered by a power-off "
		    "or a hang-up after it");
		/*
		 * The worst reason stands, never the last: a reboot asked
		 * as the peer hangs up is a reboot whichever came first,
		 * and outranks a power-off; hostile outranks a reboot.
		 */
		vmm_halt = 0;
		vm_halt(&vm4, VMM_HALT_PEER);
		vm_halt(&vm4, VMM_HALT_REBOOT);
		CHECK(vmm_halt == VMM_HALT_REBOOT,
		    "halt: a reboot after a hang-up is the reason that stands");
		vmm_halt = 0;
		vm_halt(&vm4, VMM_HALT_REBOOT);
		vm_halt(&vm4, VMM_HALT_PEER);
		vm_halt(&vm4, VMM_HALT_GUEST);
		CHECK(vmm_halt == VMM_HALT_REBOOT,
		    "halt: a hang-up or a power-off after a reboot does not "
		    "lower it");
		vm_halt(&vm4, VMM_HALT_HOSTILE);
		CHECK(vmm_halt == VMM_HALT_HOSTILE,
		    "halt: hostile outranks a reboot");
		/*
		 * A broken host peer outranks a reboot, a hang-up and a
		 * power-off, whichever came first -- a restart must not
		 * hide a broken release -- and hostile outranks it.
		 */
		vmm_halt = 0;
		vm_halt(&vm4, VMM_HALT_BROKEN);
		vm_halt(&vm4, VMM_HALT_REBOOT);
		vm_halt(&vm4, VMM_HALT_PEER);
		vm_halt(&vm4, VMM_HALT_GUEST);
		CHECK(vmm_halt == VMM_HALT_BROKEN,
		    "halt: a reboot, hang-up or power-off after broken: "
		    "broken");
		vmm_halt = 0;
		vm_halt(&vm4, VMM_HALT_REBOOT);
		vm_halt(&vm4, VMM_HALT_BROKEN);
		CHECK(vmm_halt == VMM_HALT_BROKEN,
		    "halt: broken after a reboot is the reason that stands");
		vm_halt(&vm4, VMM_HALT_HOSTILE);
		CHECK(vmm_halt == VMM_HALT_HOSTILE,
		    "halt: hostile outranks broken");
		CHECK(vm_run(&vm4) == 2,
		    "verdict: and the run reports hostile");
		CHECK(vm_verdict(VMM_EXIT_CLEAN) == 2 &&
		    vm_verdict(VMM_EXIT_CRASH) == 2,
		    "verdict: hostile outranks a clean end and a crash");
		vmm_halt = 0;
		CHECK(vm_verdict(VMM_EXIT_CLEAN) == 0 &&
		    vm_verdict(VMM_EXIT_CRASH) == 3,
		    "verdict: with no hostile halt the loop's own code stands");
	}

	(void)alarm(WATCHDOG_S);
	shared_ram();
	cpuid_topology();
	(void)alarm(WATCHDOG_S);
	smp();
	smp_seccomp();

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
