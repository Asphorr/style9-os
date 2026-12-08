/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * CPU exceptions, vectors 0-31.  A subsystem claims one with
 * trap_install; one nobody resolves retires the thread if it came from
 * ring 3 and panics if it came from the kernel.  NMI, #MC and #DF are not
 * in the table: they arrive whatever the kernel was doing, on stacks of
 * their own (trap.h), and are dealt with here.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "cpufeature.h"
#include "cpufunc.h"
#include "darwin.h"
#include "ddb.h"
#include "gdt.h"
#include "idt.h"
#include "intr.h"
#include "kprintf.h"
#include "ksym.h"
#include "kstack.h"
#include "lapic.h"
#include "msr.h"
#include "panic.h"
#include "pmap.h"
#include "pmm.h"
#include "port.h"
#include "port_internal.h"
#include "sched.h"
#include "smap.h"
#include "specialreg.h"
#include "spinlock.h"
#include "syscall.h"
#include "task.h"
#include "thread.h"
#include "trap.h"
#include "tsc.h"
#include "tty.h"
#include "uart.h"
#include "vm.h"

#define	NMI_MAX_HANDLERS	4

/* Code bytes an autopsy shows at the faulting RIP. */
#define	RIP_DUMP_BYTES		16

/* How long the self-NMI is given to arrive. */
#define	TRAP_NMI_WAIT_US	100000

static trap_handler_t	trap_handlers[T_NEXCEPTIONS];	/* (c) at boot     */
static nmi_handler_t	nmi_handlers[NMI_MAX_HANDLERS];	/* (c) once listed */
static unsigned int	nmi_nhandlers;			/* (a)             */
static unsigned int	mc_banks;			/* (c) 0: no MCA   */

/*
 * The selftest's probes: armed, the NMI and #MC paths note the stack they
 * ran on.
 */
static volatile int		trap_probe_armed;
static volatile unsigned int	trap_probe_cpu;
static volatile uintptr_t	trap_probe_nmi_sp;
static volatile uintptr_t	trap_probe_mc_sp;

static const char *const	exception_names[T_NEXCEPTIONS] = {
	"#DE divide-by-zero",
	"#DB debug",
	"NMI",
	"#BP breakpoint",
	"#OF overflow",
	"#BR BOUND range exceeded",
	"#UD invalid opcode",
	"#NM device not available",
	"#DF double fault",
	"coprocessor segment overrun",
	"#TS invalid TSS",
	"#NP segment not present",
	"#SS stack-segment fault",
	"#GP general protection",
	"#PF page fault",
	"reserved (15)",
	"#MF x87 FP error",
	"#AC alignment check",
	"#MC machine check",
	"#XM SIMD FP error",
	"#VE virtualisation",
	"#CP control protection",
	"reserved (22)",
	"reserved (23)",
	"reserved (24)",
	"reserved (25)",
	"reserved (26)",
	"reserved (27)",
	"reserved (28)",
	"reserved (29)",
	"reserved (30)",
	"reserved (31)",
};

static void	trap_panic(const struct trapframe *) __attribute__((noreturn));
static void	trap_df(const struct trapframe *) __attribute__((noreturn));
static bool	trap_gp(struct trapframe *);
static void	trap_mc(struct trapframe *);
static void	trap_nmi(struct trapframe *);
static bool	trap_nmi_probe(struct trapframe *);
static bool	trap_onfault(struct trapframe *);
static bool	trap_pf(struct trapframe *);
static void	mca_init_cpu(bool report);
static void	user_fault_die(struct trapframe *);
static uint32_t	deliver_exception_and_wait(struct port *exc,
		    const struct trapframe *tf, uint32_t *rip_advance_out);
static void	pf_print_err(uint64_t err);
static unsigned int rip_bytes(uint64_t rip, bool from_user, uint8_t *buf);
static void	rip_bytes_print(const uint8_t *buf, unsigned int n);
static void	uart_put_hex(uint64_t v);

const char *
trap_name(unsigned int t)
{

	return (t < T_NEXCEPTIONS ? exception_names[t] : "(not an exception)");
}

void
trap_install(unsigned int t, trap_handler_t fn)
{

	KASSERT(t < T_NEXCEPTIONS, "trap_install: not an exception");
	KASSERT(t != T_NMI && t != T_DF && t != T_MC,
	    "trap_install: NMI, #DF and #MC are not in the table");
	if (trap_handlers[t] != NULL)
		panic("trap_install: %s claimed twice", exception_names[t]);
	trap_handlers[t] = fn;
}

bool
nmi_install(nmi_handler_t fn)
{
	unsigned int	n;

	n = __atomic_load_n(&nmi_nhandlers, __ATOMIC_RELAXED);
	if (n == NMI_MAX_HANDLERS)
		return (false);
	/* The entry before the count: an NMI may read the table any time. */
	nmi_handlers[n] = fn;
	__atomic_store_n(&nmi_nhandlers, n + 1, __ATOMIC_RELEASE);
	return (true);
}

void
trap_init(void)
{

	trap_install(T_PF, trap_pf);
	trap_install(T_GP, trap_gp);
	(void)nmi_install(trap_nmi_probe);
	mca_init_cpu(true);
}

void
trap_init_cpu(void)
{

	mca_init_cpu(false);
}

/*
 * Machine checks: CR4.MCE, without which one shuts the CPU down instead of
 * raising #MC, and every MCA bank enabled.  What the banks hold from
 * before boot is reported once, then cleared.
 */
static void
mca_init_cpu(bool report)
{
	uint64_t	cap;
	uint64_t	st;
	unsigned int	i;

	if (!cpu_has(CPUFEAT_MCE)) {
		if (report)
			kprintf("trap: no machine-check exception on this CPU\n");
		return;
	}
	if (cpu_has(CPUFEAT_MCA)) {
		cap = rdmsr(MSR_MCG_CAP);
		mc_banks = (unsigned int)(cap & MCG_CAP_COUNT);
		/* The 0x400 MSRs hold 32; AMD's SMCA keeps more elsewhere. */
		if (mc_banks > MC_LEGACY_BANKS)
			mc_banks = MC_LEGACY_BANKS;
		if ((cap & MCG_CAP_CTL_P) != 0)
			wrmsr(MSR_MCG_CTL, ~(uint64_t)0);
		for (i = 0; i < mc_banks; i++) {
			st = rdmsr(MSR_MC_STATUS(i));
			if (report && (st & MC_STATUS_VAL) != 0)
				kprintf("trap: mca bank %u held 0x%016llx from "
				    "before boot\n", i, (unsigned long long)st);
			/* Bank 0 of a P6 before Nehalem: Linux's quirk. */
			if (i != 0 || cpu_ident.ci_family != 6 ||
			    cpu_ident.ci_model >= 0x1A)
				wrmsr(MSR_MC_CTL(i), ~(uint64_t)0);
			wrmsr(MSR_MC_STATUS(i), 0);
		}
	}
	load_cr4(rcr4() | CR4_MCE);
	if (report)
		kprintf("trap: machine checks raise #MC, %u MCA bank(s)\n",
		    mc_banks);
}

/*
 * Vectors 0-31.  NMI, #MC and #DF first and alone: they are not kernel
 * entries in the ordinary sense, and nothing scheduling-related may
 * follow them on their stacks.
 */
bool
trap_dispatch(struct trapframe *tf)
{
	trap_handler_t	fn;
	unsigned int	t;

	t = (unsigned int)tf->tf_trapno;
	switch (t) {
	case T_NMI:
		trap_nmi(tf);
		return (false);
	case T_MC:
		trap_mc(tf);
		return (false);
	case T_DF:
		trap_df(tf);
		/* NOTREACHED */
	default:
		break;
	}

	fn = trap_handlers[t];
	if (fn != NULL && fn(tf))
		return (true);

	/*
	 * An exception from ring 3 retires the user thread, like FreeBSD's
	 * SIGSEGV-then-die; the kernel runs on.  Only the RESUME verdict of
	 * the exception reply protocol returns here, with tf_rip advanced.
	 */
	if ((tf->tf_cs & 3) == 3) {
		user_fault_die(tf);
		return (true);
	}
	trap_panic(tf);
	/* NOTREACHED */
}

/* ---- NMI, #MC, #DF --------------------------------------------------- */

static void
trap_nmi(struct trapframe *tf)
{
	struct cpu	*cp;
	unsigned int	 i;
	unsigned int	 n;
	bool		 mine;

	cp = curcpu();
	cp->cp_nmi_count++;
	mine = false;
	n = __atomic_load_n(&nmi_nhandlers, __ATOMIC_ACQUIRE);
	for (i = 0; i < n; i++) {
		if (nmi_handlers[i](tf))
			mine = true;
	}
	if (mine)
		return;

	/*
	 * Nobody's: a host's `nmi', a watchdog, a parity error.  Said at the
	 * UART, unlocked; the console may be mid-write on this very CPU.
	 */
	cp->cp_nmi_unknown++;
	uart_puts("\n[nmi] unclaimed NMI on cpu 0x");
	uart_put_hex(cp->cp_id);
	uart_puts(" at rip 0x");
	uart_put_hex(tf->tf_rip);
	uart_puts(", resumed\n");
}

static bool
trap_nmi_probe(struct trapframe *tf)
{
	uintptr_t	here;

	(void)tf;
	if (trap_probe_armed == 0 || cpu_id() != trap_probe_cpu)
		return (false);
	trap_probe_nmi_sp = (uintptr_t)&here;
	return (true);
}

static void
trap_mc(struct trapframe *tf)
{
	uint64_t	mcg;
	uint64_t	st;
	unsigned int	i;

	mcg = 0;
	if (mc_banks != 0) {
		mcg = rdmsr(MSR_MCG_STATUS);
		/*
		 * Not the hardware's: MCIP is set by a machine check alone, so
		 * this was INT 18 -- the selftest's probe, or a stray one.
		 */
		if ((mcg & MCG_STATUS_MCIP) == 0) {
			curcpu()->cp_mc_soft++;
			if (trap_probe_armed != 0 &&
			    cpu_id() == trap_probe_cpu)
				trap_probe_mc_sp = (uintptr_t)&mcg;
			return;
		}
	}

	preempt_disable();		/* see trap_panic */
	tty_batch_begin();
	kprintf("\n*** machine check on cpu %u: MCG_STATUS 0x%llx, %s\n",
	    cpu_id(), (unsigned long long)mcg,
	    (mcg & MCG_STATUS_RIPV) != 0 ? "the interrupted code could resume" :
	    "the interrupted code cannot resume");
	for (i = 0; i < mc_banks; i++) {
		st = rdmsr(MSR_MC_STATUS(i));
		if ((st & MC_STATUS_VAL) == 0)
			continue;
		kprintf("  bank %u: 0x%016llx%s%s%s", i,
		    (unsigned long long)st,
		    (st & MC_STATUS_UC) != 0 ? " uncorrected" : " corrected",
		    (st & MC_STATUS_PCC) != 0 ? ", context corrupt" : "",
		    (st & MC_STATUS_OVER) != 0 ? ", an earlier one lost" : "");
		if ((st & MC_STATUS_ADDRV) != 0)
			kprintf(", addr 0x%llx",
			    (unsigned long long)rdmsr(MSR_MC_ADDR(i)));
		if ((st & MC_STATUS_MISCV) != 0)
			kprintf(", misc 0x%llx",
			    (unsigned long long)rdmsr(MSR_MC_MISC(i)));
		kprintf("\n");
	}
	if (mc_banks == 0)
		kprintf("  (no MCA banks to say more)\n");
	tty_batch_end();
	trap_panic(tf);
}

/*
 * Said before the panic: where the stack was, and whose.  A #DF in the
 * kernel is nearly always a stack that ran out, the #PF that should have
 * reported it having had nowhere to push.  That #PF's address is still in
 * CR2, and lies in the guard under the stack that overflowed (kstack.h).
 *
 * CR2 is believed only next to the stack pointer: a #DF that no #PF led to
 * leaves there whatever the last fault did, a selftest's probe of a guard
 * page included.
 */
static void
trap_df(const struct trapframe *tf)
{
	struct thread	*th;
	uint64_t	 cr2;
	uintptr_t	 lo;
	uintptr_t	 hi;

	preempt_disable();		/* see trap_panic */
	cr2 = rcr2();
	kprintf("\n*** double fault: cr2 0x%llx\n", (unsigned long long)cr2);
	if (cr2 + PAGE_SIZE > tf->tf_rsp && cr2 < tf->tf_rsp + PAGE_SIZE)
		(void)kstack_explain(cr2);
	else
		(void)kstack_explain(tf->tf_rsp);
	th = current_thread;
	if (th != NULL && th->th_kstack_base != NULL) {
		lo = (uintptr_t)th->th_kstack_base;
		hi = lo + th->th_kstack_size;
		kprintf("*** in thread %s: rsp 0x%llx, its kernel stack "
		    "[0x%llx, 0x%llx)\n",
		    th->th_name != NULL ? th->th_name : "?",
		    (unsigned long long)tf->tf_rsp, (unsigned long long)lo,
		    (unsigned long long)hi);
		if (tf->tf_rsp < lo)
			kprintf("*** the stack is %llu bytes past its base\n",
			    (unsigned long long)(lo - tf->tf_rsp));
	}
	trap_panic(tf);
}

/* ---- faults a probe asked for ----------------------------------------- */

/*
 * A kernel fault while a probe has cp_onfault armed is the answer it was
 * waiting for: resume where it said, with the error code left for it.
 */
static bool
trap_onfault(struct trapframe *tf)
{
	struct cpu	*cp;

	cp = curcpu();
	if ((tf->tf_cs & 3) != 0 || cp->cp_onfault == 0)
		return (false);
	cp->cp_probe_err = tf->tf_err;
	tf->tf_rip = cp->cp_onfault;
	cp->cp_onfault = 0;
	return (true);
}

/*
 * #GP is the answer only to a probed WRMSR (wrmsr_safe).  The memory probes
 * expect a page fault and recover as from one -- the exec probe pops a
 * return address a #GP need not have pushed -- so a #GP inside one of those
 * is still the default's.  The instruction at the faulting RIP says which.
 */
static bool
trap_gp(struct trapframe *tf)
{
	const uint8_t	*insn;

	if ((tf->tf_cs & 3) != 0 || curcpu()->cp_onfault == 0)
		return (false);
	insn = (const uint8_t *)(uintptr_t)tf->tf_rip;
	if (insn[0] != 0x0F || insn[1] != 0x30)		/* WRMSR */
		return (false);
	return (trap_onfault(tf));
}

/* ---- #PF: demand fill ----------------------------------------------- */

/*
 * The demand-paging half of the #PF handler: if this fault is a mapping
 * asking to be populated, populate it.  Returns true when the faulting
 * instruction should simply be re-run.
 *
 * Kernel-mode faults come here too: a syscall copying into a user buffer
 * not yet touched (read(2) into fresh malloc'd memory) faults from ring 0
 * on a user address.  So the rule is about the address, not the ring: a
 * user VA in the current task's map is serviceable, a kernel VA is a bug
 * and panics.
 *
 * Filling a page can sleep, so the interrupted code must have been able
 * to: no spinlock held.  Every spinlock raises this CPU's preempt count,
 * so that is the whole test -- a thread that blocks holding a lock is
 * never woken again (see fs/bio.c).  The user-copy paths bounce through a
 * stack buffer and drop their locks before copying; a fault that fails
 * the test is a caller touching user memory where it must not, and panics.
 *
 * Interrupts are not re-enabled.  Every IDT gate is an interrupt gate and
 * SYSCALL's FMASK clears IF, so the kernel runs with interrupts off and
 * gets its wakeups by switching away: the thread blocked on the disk hands
 * the CPU to one whose restored RFLAGS turn interrupts on, and the drive's
 * interrupt lands there (ata_wait_intr works this way).
 *
 * CR2 is read once, before anything that can fault or sleep: a nested
 * fault, or another thread running while this one waits, overwrites it.
 */
static bool
trap_pf(struct trapframe *tf)
{
	struct task	*t;
	uint64_t	 cr2;
	bool		 from_user;
	bool		 write;
	int		 rv;

	if (trap_onfault(tf))
		return (true);

	/*
	 * A protection violation means the page is there and the access was
	 * refused.  Fatal, unless it was a write: that may be copy-on-write,
	 * which vm_fault decides.
	 */
	if ((tf->tf_err & PGEX_P) != 0 && (tf->tf_err & PGEX_W) == 0)
		return (false);
	if (current_thread == NULL)
		return (false);
	t = current_thread->th_task;
	if (t == NULL || t == kernel_task || t->t_map == NULL ||
	    t->t_pmap == NULL)
		return (false);

	cr2       = rcr2();
	write     = (tf->tf_err & PGEX_W) != 0;
	from_user = (tf->tf_cs & 3) == 3;

	if (!preempt_is_enabled())		/* a lock held: cannot sleep */
		return (false);
	if (!from_user && (cr2 < VM_USER_VA_LO || cr2 >= VM_USER_VA_HI))
		return (false);			/* a kernel VA: a real bug */

	rv = vm_fault(t->t_map, t->t_pmap, cr2, write);
	return (rv == VM_FAULT_OK);
}

/* ---- returns to ring 3 refused --------------------------------------- */

/*
 * A return to ring 3 at a RIP outside the user half: a sigreturn frame, a
 * signal trampoline or an entry point named one.  SYSRET would fault in
 * ring 0 on Intel with the user's stack already loaded, IRETQ in ring 0 on
 * the kernel's; the entry stubs and usermode_enter send it here instead.
 */
void
trap_refuse_return(uint64_t rip, const char *how)
{
	struct task	*t;

	t = current_thread != NULL ? current_thread->th_task : NULL;
	kprintf("\n*** %s 0x%llx in '%s' refused: not a user address; thread "
	    "retired\n", how, (unsigned long long)rip,
	    t != NULL && t->t_name != NULL ? t->t_name : "?");
	if (t != NULL && t->t_personality == TASK_PERSONALITY_DARWIN)
		darwin_zombie_record(t, DARWIN_SIGSEGV);
	thread_exit();
	/* NOTREACHED */
}

void
trap_return_refused(struct trapframe *tf)
{

	if (!TRAP_USER_RIP_OK(tf->tf_rip))
		trap_refuse_return(tf->tf_rip, "IRETQ to ring 3 at rip");
	trap_refuse_return(tf->tf_rsp, "IRETQ to ring 3 with rsp");
}

void
syscall_return_refused(struct syscall_frame *f)
{

	trap_refuse_return(f->sf_user_rip, "SYSRET to ring 3 at rip");
}

/* ---- the default: a kernel panic or a retired thread ----------------- */

static void
trap_panic(const struct trapframe *tf)
{
	const char	*ring;
	uint8_t		 code[RIP_DUMP_BYTES];
	uint64_t	 cr2;
	unsigned int	 ncode;
	bool		 from_user;

	/*
	 * Never returns, so never re-enabled: the autopsy takes locks, and
	 * the last spin_unlock of one may not yield -- least of all on an
	 * interrupt stack, which the next fault on this CPU would reuse.
	 */
	preempt_disable();
	cr2       = rcr2();	/* before rip_bytes, whose peek may fault */
	from_user = (tf->tf_cs & 3) == 3;
	ring      = from_user ? "ring 3 (user)" : "ring 0 (kernel)";
	ncode     = rip_bytes((uint64_t)tf->tf_rip, from_user, code);

	/* One console write, so other CPUs' lines land around it. */
	tty_batch_begin();
	tty_set_attr(TTY_ATTR(TTY_LIGHT_RED, TTY_BLACK));
	kprintf("\n*** %s [%s] (vec %u, err=0x%016lx)\n",
	    trap_name((unsigned int)tf->tf_trapno), ring,
	    (unsigned int)tf->tf_trapno, (unsigned long)tf->tf_err);
	tty_set_attr(TTY_ATTR(TTY_LIGHT_GRAY, TTY_BLACK));

	if (tf->tf_trapno == T_PF) {
		kprintf("cr2=0x%016lx  (faulting VA)\n", (unsigned long)cr2);
		pf_print_err((uint64_t)tf->tf_err);
	}

	kprintf("rip=");
	ksym_print((uint64_t)tf->tf_rip);
	kprintf("\n     cs=0x%04lx  rflags=0x%016lx\n",
	    (unsigned long)tf->tf_cs, (unsigned long)tf->tf_rflags);
	kprintf("rsp=0x%016lx  ss=0x%04lx\n",
	    (unsigned long)tf->tf_rsp, (unsigned long)tf->tf_ss);
	kprintf("rax=0x%016lx  rbx=0x%016lx\n",
	    (unsigned long)tf->tf_rax, (unsigned long)tf->tf_rbx);
	kprintf("rcx=0x%016lx  rdx=0x%016lx\n",
	    (unsigned long)tf->tf_rcx, (unsigned long)tf->tf_rdx);
	kprintf("rsi=0x%016lx  rdi=0x%016lx\n",
	    (unsigned long)tf->tf_rsi, (unsigned long)tf->tf_rdi);
	kprintf("rbp=0x%016lx  r8 =0x%016lx\n",
	    (unsigned long)tf->tf_rbp, (unsigned long)tf->tf_r8);
	kprintf("r9 =0x%016lx  r10=0x%016lx\n",
	    (unsigned long)tf->tf_r9,  (unsigned long)tf->tf_r10);
	kprintf("r11=0x%016lx  r12=0x%016lx\n",
	    (unsigned long)tf->tf_r11, (unsigned long)tf->tf_r12);
	kprintf("r13=0x%016lx  r14=0x%016lx  r15=0x%016lx\n",
	    (unsigned long)tf->tf_r13, (unsigned long)tf->tf_r14,
	    (unsigned long)tf->tf_r15);
	rip_bytes_print(code, ncode);
	tty_batch_end();

	if (!from_user)
		backtrace_print((uintptr_t)tf->tf_rbp, 16);

	ddb_enter((uint64_t)tf->tf_rbp, tf);
	/* NOTREACHED -- ddb_enter is __dead. */
}

/*
 * Map an x86 trap vector to an EXC_TYPE_* index into t_exc_ports[].
 * Anything unlisted is EXC_TYPE_BAD_ACCESS, Mach's catch-all.
 */
static unsigned
exc_type_from_trapno(uint32_t trapno)
{

	switch (trapno) {
	case T_DB:
	case T_BP:
		return (EXC_TYPE_BREAKPOINT);
	case T_UD:
	case T_NM:
		return (EXC_TYPE_BAD_INSTRUCTION);
	case T_DE:
	case T_MF:
	case T_XM:
		return (EXC_TYPE_ARITHMETIC);
	default:
		return (EXC_TYPE_BAD_ACCESS);
	}
}

/*
 * The signal a Darwin process dies of when the kernel retires it for an
 * exception, as XNU's default actions have it, so its parent's wait4 says
 * how it died rather than finding no child.
 */
static int
darwin_fault_signal(uint32_t trapno)
{

	switch (trapno) {
	case T_DB:
	case T_BP:
		return (DARWIN_SIGTRAP);
	case T_UD:
	case T_NM:
		return (DARWIN_SIGILL);
	case T_DE:
	case T_MF:
	case T_XM:
		return (DARWIN_SIGFPE);
	case T_AC:
		return (DARWIN_SIGBUS);
	default:
		return (DARWIN_SIGSEGV);
	}
}

/*
 * Reply protocol.  Create a kernel-owned reply port, send it with the
 * exception message as its msgh_local SEND right, and park for up to
 * EXC_REPLY_TIMEOUT_MS waiting for the verdict.
 *
 * Returns EXC_VERDICT_*.  Any failure -- allocation, enqueue, timeout,
 * malformed reply -- is EXC_VERDICT_KILL, so the caller retires the
 * thread as on the post-and-retire path.  On RESUME, *rip_advance_out is
 * the byte count to skip past the faulting instruction (0 by default).
 *
 * The reply port (RECV+SEND in kernel_space) lives for this call only;
 * the watcher's SEND may keep the object alive a little longer, but the
 * kernel never touches it again.
 */
static uint32_t
deliver_exception_and_wait(struct port *exc, const struct trapframe *tf,
    uint32_t *rip_advance_out)
{
	struct mach_exception_reply	*reply;
	struct port			*reply_port;
	struct task			*t;
	uint8_t				 reply_buf[sizeof(*reply)];
	mach_port_name_t		 reply_name;
	uint64_t			 cr2;
	uint32_t			 verdict;
	int				 rv;

	*rip_advance_out = 0;
	t = (current_thread != NULL) ? current_thread->th_task : NULL;
	cr2 = (tf->tf_trapno == T_PF) ? rcr2() : 0;

	reply_port = port_create();
	if (reply_port == NULL)
		return (EXC_VERDICT_KILL);
	rv = space_install(kernel_space, reply_port,
	    MACH_PORT_RIGHT_RECEIVE | MACH_PORT_RIGHT_SEND, &reply_name);
	if (rv != MACH_MSG_OK) {
		port_free(reply_port);
		return (EXC_VERDICT_KILL);
	}

	rv = port_exception_post(exc,
	    (uint32_t)tf->tf_trapno, (uint32_t)tf->tf_err,
	    (uint64_t)tf->tf_rip, (uint64_t)tf->tf_rsp,
	    (uint64_t)tf->tf_rflags, cr2,
	    (uint64_t)(t != NULL ? t->t_id : 0),
	    reply_port);
	if (rv != MACH_MSG_OK) {
		(void)port_deallocate(kernel_space, reply_name);
		return (EXC_VERDICT_KILL);
	}

	rv = mach_msg_recv_timed(kernel_space, reply_name,
	    (struct mach_msg_header *)reply_buf, sizeof(reply_buf),
	    EXC_REPLY_TIMEOUT_MS);

	verdict = EXC_VERDICT_KILL;
	if (rv == MACH_MSG_OK) {
		reply = (struct mach_exception_reply *)reply_buf;
		if (reply->hdr.msgh_id == (uint32_t)MACH_EXC_REPLY) {
			verdict          = reply->er_verdict;
			*rip_advance_out = reply->er_rip_advance;
		}
	}

	(void)port_deallocate(kernel_space, reply_name);
	return (verdict);
}

/*
 * A ring-3 exception prints an autopsy and kills only the offending user
 * thread; everything else (the shell, kbd-drv, uart-drv) keeps running.
 *
 * If an exception port is set (task_set_exception_port(9)), a
 * MACH_EXC_FAULT message goes to it with enough state for a debugger or
 * crash reporter to do its own autopsy.  Best-effort: a full queue or
 * dead port drops it and never delays the retirement.
 *
 * If the task opted into the reply protocol (EXC_FLAG_RESUMABLE), the
 * thread instead waits for the watcher's verdict: EXC_VERDICT_RESUME
 * advances tf_rip and returns to user mode, EXC_VERDICT_KILL retires it.
 */
static void
user_fault_die(struct trapframe *tf)
{
	struct task	*t;
	struct port	*exc;
	const char	*who;
	uint64_t	 cr2;
	uint64_t	 who_id;
	uint32_t	 task_flags;
	uint32_t	 verdict;
	uint32_t	 rip_advance;
	uint8_t		 code[RIP_DUMP_BYTES];
	unsigned int	 ncode;

	cr2 = (tf->tf_trapno == T_PF) ? rcr2() : 0;
	who    = "?";
	who_id = 0;
	if (current_thread != NULL && current_thread->th_task != NULL) {
		if (current_thread->th_task->t_name != NULL)
			who = current_thread->th_task->t_name;
		who_id = current_thread->th_task->t_id;
	}
	ncode = rip_bytes((uint64_t)tf->tf_rip, true, code);

	/* One console write, so other CPUs' lines land around it. */
	tty_batch_begin();
	tty_set_attr(TTY_ATTR(TTY_LIGHT_RED, TTY_BLACK));
	kprintf("\n*** user fault in '%s' (task %llu): %s (vec %u, "
	    "err=0x%lx)\n", who, (unsigned long long)who_id,
	    trap_name((unsigned int)tf->tf_trapno),
	    (unsigned int)tf->tf_trapno, (unsigned long)tf->tf_err);
	tty_set_attr(TTY_ATTR(TTY_LIGHT_GRAY, TTY_BLACK));

	if (tf->tf_trapno == T_PF) {
		kprintf("  cr2 = 0x%lx (faulting VA)\n",
		    (unsigned long)cr2);
		pf_print_err((uint64_t)tf->tf_err);
	}

	kprintf("  rip=");
	ksym_print((uint64_t)tf->tf_rip);
	kprintf("\n  rsp=0x%lx  rbp=0x%lx\n",
	    (unsigned long)tf->tf_rsp,
	    (unsigned long)tf->tf_rbp);
	kprintf("  rax=0x%lx  rdi=0x%lx  rsi=0x%lx  rdx=0x%lx\n",
	    (unsigned long)tf->tf_rax,
	    (unsigned long)tf->tf_rdi,
	    (unsigned long)tf->tf_rsi,
	    (unsigned long)tf->tf_rdx);
	rip_bytes_print(code, ncode);
	tty_batch_end();

	/*
	 * Resolve the port and take a local SEND ref, so it survives a
	 * concurrent SYS_*_SET_EXC_PORTS or teardown until the post; the
	 * slot keeps its own ref.
	 *
	 * The thread-level slot wins over the task-level one, as in Mach.
	 *
	 * The thread-level read takes no lock.  th_exc_ports[] is written
	 * only by SYS_THREAD_SET_EXC_PORTS on the calling thread itself, and
	 * this runs from a trap on that same thread, so the two cannot
	 * overlap.  Taking th_lock here would close a lock-order cycle with
	 * thread_block_release(external = p_lock), which takes th_lock under
	 * p_lock; WITNESS panics on it.
	 */
	exc = NULL;
	t = (current_thread != NULL) ? current_thread->th_task : NULL;
	if (current_thread != NULL) {
		unsigned	exi;

		exi = exc_type_from_trapno((uint32_t)tf->tf_trapno);

		exc = current_thread->th_exc_ports[exi];
		if (exc != NULL)
			port_ref(exc, MACH_PORT_RIGHT_SEND);

		if (exc == NULL && t != NULL) {
			spin_lock(&t->t_lock);
			exc = t->t_exc_ports[exi];
			if (exc != NULL)
				port_ref(exc, MACH_PORT_RIGHT_SEND);
			spin_unlock(&t->t_lock);
		}
	}

	task_flags = 0;
	if (t != NULL) {
		spin_lock(&t->t_lock);
		task_flags = t->t_exc_flags;
		spin_unlock(&t->t_lock);
	}

	if (exc != NULL && (task_flags & EXC_FLAG_RESUMABLE) != 0) {
		verdict     = EXC_VERDICT_KILL;
		rip_advance = 0;
		verdict = deliver_exception_and_wait(exc, tf, &rip_advance);
		port_deref(exc, MACH_PORT_RIGHT_SEND);
		kprintf("user fault verdict=%u advance=%u\n",
		    (unsigned)verdict, (unsigned)rip_advance);
		if (verdict == EXC_VERDICT_RESUME) {
			tf->tf_rip += rip_advance;
			kprintf("user fault resumed past faulting insn\n");
			return;
		}
		/* Fall through to retire on KILL / unknown verdict. */
	} else if (exc != NULL) {
		(void)port_exception_post(exc,
		    (uint32_t)tf->tf_trapno, (uint32_t)tf->tf_err,
		    (uint64_t)tf->tf_rip, (uint64_t)tf->tf_rsp,
		    (uint64_t)tf->tf_rflags, cr2,
		    (uint64_t)(t != NULL ? t->t_id : 0),
		    NULL);
		port_deref(exc, MACH_PORT_RIGHT_SEND);
		kprintf("user fault posted to exception port\n");
	}

	kprintf("user thread retired by kernel\n");

	if (t != NULL && t->t_personality == TASK_PERSONALITY_DARWIN)
		darwin_zombie_record(t,
		    darwin_fault_signal((uint32_t)tf->tf_trapno));
	thread_exit();
	/* NOTREACHED */
}

/* A #PF error code in one line. */
static void
pf_print_err(uint64_t err)
{

	kprintf("  err: %s | %s | %s%s%s\n",
	    (err & PGEX_P) ? "protection-violation" : "page-not-present",
	    (err & PGEX_W) ? "write" : "read",
	    (err & PGEX_U) ? "user-mode" : "supervisor",
	    (err & PGEX_RSV) ? " | reserved-bit" : "",
	    (err & PGEX_I) ? " | instruction-fetch" : "");
}

/*
 * Copy up to RIP_DUMP_BYTES at the faulting RIP into `buf' without
 * faulting again; returns the count, 0 when nothing there may be read.  A
 * kernel RIP may be anything -- a call through NULL, a jump into a guard
 * page -- and is read through trap_peek, which stops where memory does; a
 * ring-3 fault at a kernel address is not read at all.  A user RIP, and
 * only one that faulted in ring 3, is read only from pages present in the
 * task's pmap: an instruction-fetch fault, or a RIP in the last bytes of a
 * mapping, would otherwise fault in here and turn a user fault into a
 * panic.  The copy stops at the first page not present.
 *
 * Called before the autopsy takes the console: pmap_extract takes
 * pm_lock, and the shootdown path prints under pm_lock.
 */
static unsigned int
rip_bytes(uint64_t rip, bool from_user, uint8_t *buf)
{
	const uint8_t	*p;
	struct pmap	*pm;
	unsigned int	 i;
	unsigned int	 n;

	n = RIP_DUMP_BYTES;
	if (rip < VM_USER_VA_LO || rip >= VM_USER_VA_HI) {
		/* Ring 3 chose that address and ran nothing there. */
		if (from_user)
			return (0);
		return ((unsigned int)trap_peek((uintptr_t)rip, buf, n));
	}

	if (!from_user || current_thread == NULL ||
	    current_thread->th_task == NULL)
		return (0);
	pm = current_thread->th_task->t_pmap;
	if (pm == NULL || pmap_extract(pm, rip) == PA_INVALID)
		return (0);
	if (pmap_extract(pm, rip + n - 1) == PA_INVALID)
		n = (unsigned int)(PAGE_SIZE - (rip & (PAGE_SIZE - 1)));

	/* A user-VA read needs the SMAP bracket, kept off the console. */
	p = (const uint8_t *)(uintptr_t)rip;
	smap_user_access_begin();
	for (i = 0; i < n; i++)
		buf[i] = p[i];
	smap_user_access_end();
	return (n);
}

static void
rip_bytes_print(const uint8_t *buf, unsigned int n)
{
	unsigned int	i;

	if (n == 0) {
		kprintf("code @rip: (not readable, skipped)\n");
		return;
	}
	kprintf("code @rip:");
	for (i = 0; i < n; i++)
		kprintf(" %02x", (unsigned int)buf[i]);
	kprintf("\n");
}

/* Hex at the UART with no formatting and no lock, for the NMI path. */
static void
uart_put_hex(uint64_t v)
{
	static const char	hex[] = "0123456789abcdef";
	int			sh;

	for (sh = 60; sh > 0 && ((v >> sh) & 0xF) == 0; sh -= 4)
		continue;
	for (; sh >= 0; sh -= 4)
		uart_putc(hex[(v >> sh) & 0xF]);
}

/* ---- selftests ------------------------------------------------------- */

void
trap_ist_selftest(void)
{
	static const unsigned int	vec[IST_COUNT] = { T_DF, T_NMI, T_MC };
	uintptr_t			hi;
	uintptr_t			lo;
	uintptr_t			top;
	unsigned int			cpu;
	unsigned int			n;
	unsigned int			slot;
	unsigned int			v;

	for (v = 0; v < IDT_NENTRIES; v++) {
		slot = 0;
		if (v == T_DF)
			slot = IST_DF;
		else if (v == T_NMI)
			slot = IST_NMI;
		else if (v == T_MC)
			slot = IST_MC;
		if (idt_gate_ist(v) != slot) {
			kprintf("trap-ist: FAIL vector %u's gate names stack %u, "
			    "not %u\n", v, idt_gate_ist(v), slot);
			return;
		}
	}

	n = 0;
	for (cpu = 0; cpu < cpu_present_count(); cpu++) {
		if (cpus[cpu].cp_online == 0)
			continue;
		for (slot = 1; slot <= IST_COUNT; slot++) {
			gdt_ist_range(cpu, slot, &lo, &hi);
			top = hi - IST_TOP_RESERVE;
			if (tss_ist(cpu, slot) != top ||
			    hi - lo != IST_STACK_SIZE) {
				kprintf("trap-ist: FAIL cpu %u's TSS gives %s "
				    "the stack 0x%llx, not the top of its own "
				    "[0x%llx, 0x%llx)\n", cpu,
				    trap_name(vec[slot - 1]),
				    (unsigned long long)tss_ist(cpu, slot),
				    (unsigned long long)lo,
				    (unsigned long long)hi);
				return;
			}
			if (*(struct cpu **)top != &cpus[cpu]) {
				kprintf("trap-ist: FAIL cpu %u's %s stack does "
				    "not name its per-CPU block above the "
				    "frame\n", cpu, trap_name(vec[slot - 1]));
				return;
			}
		}
		n++;
	}
	kprintf("trap-ist: PASS -- the #DF, NMI and #MC gates name stacks 1-3 "
	    "and no other gate names any; the TSS of each of %u online "
	    "cpu(s) holds its own %u KiB stack in each, its per-CPU block "
	    "kept above the frame\n", n,
	    (unsigned int)(IST_STACK_SIZE / 1024));
}

void
trap_nmi_selftest(void)
{
	uintptr_t	lo;
	uintptr_t	hi;
	uintptr_t	nmi_sp;
	uintptr_t	mc_sp;
	uint64_t	t0;
	unsigned int	me;
	bool		s;

	if (!lapic_present()) {
		kprintf("trap-nmi: no local APIC to send an NMI with -- not "
		    "tried\n");
		return;
	}

	/* Interrupts off: no migration, so `me' stays this CPU. */
	s = intr_save_disable();
	me = cpu_id();
	trap_probe_cpu    = me;
	trap_probe_nmi_sp = 0;
	trap_probe_mc_sp  = 0;
	__atomic_store_n(&trap_probe_armed, 1, __ATOMIC_SEQ_CST);

	(void)lapic_ipi_nmi(lapic_id());
	t0 = tsc_read();
	while (trap_probe_nmi_sp == 0 &&
	    tsc_to_us(tsc_read() - t0) < TRAP_NMI_WAIT_US)
		cpu_spinwait();
	nmi_sp = trap_probe_nmi_sp;

	/* INT 18 takes the #MC gate; MCIP clear says it is not real. */
	if (mc_banks != 0)
		__asm __volatile("int $18" : : : "memory");
	mc_sp = trap_probe_mc_sp;

	__atomic_store_n(&trap_probe_armed, 0, __ATOMIC_SEQ_CST);
	intr_restore(s);

	gdt_ist_range(me, IST_NMI, &lo, &hi);
	if (nmi_sp == 0) {
		kprintf("trap-nmi: FAIL an NMI sent to this cpu never arrived "
		    "in %u ms\n", (unsigned int)(TRAP_NMI_WAIT_US / 1000));
		return;
	}
	if (nmi_sp < lo || nmi_sp >= hi) {
		kprintf("trap-nmi: FAIL the NMI ran on 0x%llx, not on cpu "
		    "%u's NMI stack [0x%llx, 0x%llx)\n",
		    (unsigned long long)nmi_sp, me, (unsigned long long)lo,
		    (unsigned long long)hi);
		return;
	}
	if (mc_banks != 0) {
		gdt_ist_range(me, IST_MC, &lo, &hi);
		if (mc_sp < lo || mc_sp >= hi) {
			kprintf("trap-nmi: FAIL INT 18 ran on 0x%llx, not on "
			    "the #MC stack [0x%llx, 0x%llx)\n",
			    (unsigned long long)mc_sp, (unsigned long long)lo,
			    (unsigned long long)hi);
			return;
		}
	}
	kprintf("trap-nmi: PASS -- an NMI sent to cpu %u ran on its NMI "
	    "stack and returned%s\n", me, mc_banks != 0 ?
	    "; INT 18 ran on the #MC stack, which saw no machine check in "
	    "progress and returned too" : "");
}

/* ---- probes ------------------------------------------------------------ */

/*
 * One instruction between arming cp_onfault and clearing it, interrupts
 * off throughout so no handler of theirs can fault into the probe's
 * recovery.  The exec form calls: a fault on the fetch leaves the return
 * address pushed, which the recovery pops.
 */
bool
trap_probe(enum trap_probe_kind kind, uintptr_t va, uint64_t *errp)
{
	struct cpu	*cp;
	uint64_t	 faulted;
	bool		 s;

	s  = intr_save_disable();
	cp = curcpu();
	cp->cp_probe_err = 0;
	faulted = 0;
	switch (kind) {
	case TRAP_PROBE_READ:
		__asm __volatile(
		    "leaq 1f(%%rip), %%rax\n\t"
		    "movq %%rax, %%gs:%c[of]\n\t"
		    "movb (%[va]), %%al\n\t"
		    "jmp 2f\n"
		    "1:\tmovq $1, %[f]\n"
		    "2:\tmovq $0, %%gs:%c[of]"
		    : [f] "+r" (faulted)
		    : [va] "r" (va), [of] "i" (offsetof(struct cpu, cp_onfault))
		    : "rax", "memory");
		break;
	case TRAP_PROBE_WRITE:
		__asm __volatile(
		    "leaq 1f(%%rip), %%rax\n\t"
		    "movq %%rax, %%gs:%c[of]\n\t"
		    "movb (%[va]), %%al\n\t"
		    "movb %%al, (%[va])\n\t"
		    "jmp 2f\n"
		    "1:\tmovq $1, %[f]\n"
		    "2:\tmovq $0, %%gs:%c[of]"
		    : [f] "+r" (faulted)
		    : [va] "r" (va), [of] "i" (offsetof(struct cpu, cp_onfault))
		    : "rax", "memory");
		break;
	case TRAP_PROBE_EXEC:
		__asm __volatile(
		    "leaq 1f(%%rip), %%rax\n\t"
		    "movq %%rax, %%gs:%c[of]\n\t"
		    "call *%[va]\n\t"
		    "jmp 2f\n"
		    "1:\taddq $8, %%rsp\n\t"
		    "movq $1, %[f]\n"
		    "2:\tmovq $0, %%gs:%c[of]"
		    : [f] "+r" (faulted)
		    : [va] "r" (va), [of] "i" (offsetof(struct cpu, cp_onfault))
		    : "rax", "memory");
		break;
	}
	*errp = cp->cp_probe_err;
	intr_restore(s);
	return (faulted != 0);
}

/*
 * A byte at a time, each its own probe.  A non-canonical address is a #GP,
 * which no recovery here catches, so it is refused first.
 */
size_t
trap_peek(uintptr_t va, void *buf, size_t len)
{
	uint8_t		*dst;
	uint64_t	 faulted;
	uint64_t	 val;
	int64_t		 top;
	size_t		 i;
	bool		 s;

	dst = buf;
	for (i = 0; i < len; i++) {
		top = (int64_t)(va + i) >> 47;
		if (top != 0 && top != -1)
			break;
		faulted = 0;
		s = intr_save_disable();
		__asm __volatile(
		    "leaq 1f(%%rip), %%rax\n\t"
		    "movq %%rax, %%gs:%c[of]\n\t"
		    "movzbl (%[va]), %%eax\n\t"
		    "jmp 2f\n"
		    "1:\tmovq $1, %[f]\n"
		    "2:\tmovq $0, %%gs:%c[of]"
		    : [f] "+r" (faulted), "=&a" (val)
		    : [va] "r" (va + i),
		      [of] "i" (offsetof(struct cpu, cp_onfault))
		    : "memory");
		intr_restore(s);
		if (faulted != 0)
			break;
		dst[i] = (uint8_t)val;
	}
	return (i);
}

/*
 * The same window around one WRMSR, whose refusal is a #GP (trap_gp).  The
 * recovery address goes through %r8: WRMSR's operands are in the other
 * three.
 */
bool
wrmsr_safe(uint32_t msr, uint64_t val)
{
	uint64_t	faulted;
	bool		s;

	faulted = 0;
	s = intr_save_disable();
	__asm __volatile(
	    "leaq 1f(%%rip), %%r8\n\t"
	    "movq %%r8, %%gs:%c[of]\n\t"
	    "wrmsr\n\t"
	    "jmp 2f\n"
	    "1:\tmovq $1, %[f]\n"
	    "2:\tmovq $0, %%gs:%c[of]"
	    : [f] "+r" (faulted)
	    : "c" (msr), "a" ((uint32_t)val), "d" ((uint32_t)(val >> 32)),
	      [of] "i" (offsetof(struct cpu, cp_onfault))
	    : "r8", "memory");
	intr_restore(s);
	return (faulted == 0);
}
