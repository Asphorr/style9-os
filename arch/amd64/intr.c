/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * Interrupts: one record per vector (intr.h has the layout), the C entry
 * every IDT stub calls, and what an interrupt owes the thread it lands on
 * when it returns to ring 3.  Exceptions are trap.c's.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "clock.h"
#include "cpu.h"
#include "cpufunc.h"
#include "darwin.h"
#include "intr.h"
#include "kprintf.h"
#include "lapic.h"
#include "panic.h"
#include "pic.h"
#include "random.h"
#include "sched.h"
#include "spinlock.h"
#include "task.h"
#include "thread.h"
#include "trap.h"

/*
 * A vector's source.  A handler takes the frame (8259 lines, the APIC's
 * own vectors) or an argument (pool vectors); never both.  Filled before
 * the vector can fire and read without the lock: the dispatcher loads
 * each word once.
 */
struct intr_vec {
	irq_handler_t	 iv_tf_fn;		/* (intr_lock)       */
	void		(*iv_fn)(void *);	/* (intr_lock)       */
	void		*iv_arg;		/* (intr_lock)       */
	const char	*iv_name;		/* (intr_lock) NULL: free */
	uint64_t	 iv_count;		/* (a)               */
	uint32_t	 iv_busy;		/* (a) handlers running */
};

static struct spinlock	intr_lock = SPINLOCK_INIT("intr");
static struct intr_vec	intr_vecs[INTR_NVECTORS];

static void	intr_bind(unsigned int vec, const char *name,
		    irq_handler_t tf_fn);
static void	intr_preempt_point(void);
static void	intr_run(struct intr_vec *iv, struct trapframe *tf);

static void
intr_bind(unsigned int vec, const char *name, irq_handler_t tf_fn)
{

	spin_lock(&intr_lock);
	intr_vecs[vec].iv_name  = name;
	intr_vecs[vec].iv_fn    = NULL;
	intr_vecs[vec].iv_arg   = NULL;
	__atomic_store_n(&intr_vecs[vec].iv_tf_fn, tf_fn, __ATOMIC_RELEASE);
	spin_unlock(&intr_lock);
}

void
irq_install(unsigned int irq, const char *name, irq_handler_t fn)
{

	if (irq < INTR_PIC_LINES)
		intr_bind(INTR_PIC_BASE + irq, name, fn);
}

irq_handler_t
irq_handler(unsigned int irq)
{

	if (irq >= INTR_PIC_LINES)
		return (NULL);
	return (__atomic_load_n(&intr_vecs[INTR_PIC_BASE + irq].iv_tf_fn,
	    __ATOMIC_ACQUIRE));
}

void
intr_install_local(unsigned int vec, const char *name, irq_handler_t fn)
{

	KASSERT(vec >= INTR_LOCAL_BASE && vec < INTR_NVECTORS &&
	    (vec < INTR_DYN_FIRST || vec > INTR_DYN_LAST),
	    "intr_install_local: not a fixed local vector");
	intr_bind(vec, name, fn);
}

unsigned int
intr_vector_alloc(const char *name, void (*fn)(void *), void *arg)
{
	struct intr_vec	*iv;
	unsigned int	 vec;

	KASSERT(fn != NULL && name != NULL, "intr_vector_alloc: no handler");
	spin_lock(&intr_lock);
	for (vec = INTR_DYN_FIRST; vec <= INTR_DYN_LAST; vec++) {
		iv = &intr_vecs[vec];
		if (iv->iv_name != NULL ||
		    __atomic_load_n(&iv->iv_busy, __ATOMIC_ACQUIRE) != 0)
			continue;
		iv->iv_name   = name;
		iv->iv_tf_fn  = NULL;
		iv->iv_arg    = arg;
		__atomic_store_n(&iv->iv_count, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&iv->iv_fn, fn, __ATOMIC_RELEASE);
		spin_unlock(&intr_lock);
		return (vec);
	}
	spin_unlock(&intr_lock);
	return (0);
}

void
intr_vector_free(unsigned int vec)
{
	struct intr_vec	*iv;

	KASSERT(vec >= INTR_DYN_FIRST && vec <= INTR_DYN_LAST,
	    "intr_vector_free: not a pool vector");
	iv = &intr_vecs[vec];
	spin_lock(&intr_lock);
	__atomic_store_n(&iv->iv_fn, NULL, __ATOMIC_SEQ_CST);
	spin_unlock(&intr_lock);

	/*
	 * Store, then load, both sequentially consistent, against the
	 * handler's increment, then load: either it saw NULL or this sees it
	 * busy, and waits it out.
	 */
	while (__atomic_load_n(&iv->iv_busy, __ATOMIC_SEQ_CST) != 0)
		cpu_spinwait();

	spin_lock(&intr_lock);
	iv->iv_arg  = NULL;
	iv->iv_name = NULL;
	spin_unlock(&intr_lock);
}

uint64_t
intr_vector_count(unsigned int vec)
{

	if (vec >= INTR_NVECTORS)
		return (0);
	return (__atomic_load_n(&intr_vecs[vec].iv_count, __ATOMIC_RELAXED));
}

void
intr_msi_message(unsigned int vec, uint64_t *addr, uint32_t *data)
{

	KASSERT(vec >= INTR_DYN_FIRST && vec <= INTR_DYN_LAST,
	    "intr_msi_message: not a pool vector");
	/*
	 * Intel SDM 3A 11.11: 0xFEE, destination id in 19:12, physical mode.
	 * Eight bits in either APIC mode; a longer id needs interrupt
	 * remapping to be named, which is not here.
	 */
	KASSERT(cpus[0].cp_lapic_id < 0xFF,
	    "intr_msi_message: the boot CPU's APIC id does not fit an MSI");
	*addr = 0xFEE00000ULL | ((uint64_t)(cpus[0].cp_lapic_id & 0xFF) << 12);
	*data = vec;			/* fixed delivery, edge */
}

void
intr_stats(void)
{
	const struct intr_vec	*iv;
	const char		*kind;
	uint64_t		 n;
	uint64_t		 nmi;
	uint64_t		 nmi_unknown;
	uint64_t		 secs;
	unsigned int		 i;
	unsigned int		 vec;

	secs = clock_uptime_ms() / 1000;
	if (secs == 0)
		secs = 1;
	kprintf("intr: vector  kind   source            count      per s\n");
	for (vec = INTR_PIC_BASE; vec < INTR_NVECTORS; vec++) {
		iv = &intr_vecs[vec];
		n = __atomic_load_n(&iv->iv_count, __ATOMIC_RELAXED);
		if (iv->iv_name == NULL && n == 0)
			continue;
		if (vec < INTR_PIC_BASE + INTR_PIC_LINES)
			kind = "8259";
		else if (vec >= INTR_DYN_FIRST && vec <= INTR_DYN_LAST)
			kind = "pool";
		else if (vec == INTR_VEC_TIMER)
			kind = "timer";
		else
			kind = "ipi";
		kprintf("intr:   0x%02x  %-5s  %-14s %8llu %10llu\n", vec, kind,
		    iv->iv_name != NULL ? iv->iv_name : "(stray)",
		    (unsigned long long)n, (unsigned long long)(n / secs));
	}

	nmi = 0;
	nmi_unknown = 0;
	for (i = 0; i < cpu_present_count(); i++) {
		nmi += cpus[i].cp_nmi_count;
		nmi_unknown += cpus[i].cp_nmi_unknown;
	}
	kprintf("intr: %llu NMI(s), %llu claimed by no source\n",
	    (unsigned long long)nmi, (unsigned long long)nmi_unknown);
}

/*
 * Async-kill detection point #4: return from an interrupt to ring 3.
 * Catches a kill against a thread in a pure ring-3 compute loop that
 * never enters the kernel on its own; any interrupt brings it in, and
 * this retires it instead of resuming user code.
 *
 * Only for frames from ring 3, so an interrupt taken in the kernel (a
 * timer tick while sched_lock is held) never calls thread_exit.
 * kernel_task cannot be killed; testing it first is cheaper than the
 * atomic load.
 */
void
intr_user_return(struct trapframe *tf)
{

	if ((tf->tf_cs & 3) != 3)
		return;
	if (current_thread == NULL)
		return;
	if (current_thread->th_task == kernel_task)
		return;
	if (task_kill_pending(current_thread->th_task))
		thread_exit();
	/*
	 * Signal delivery for a compute loop that never syscalls.  A
	 * default-terminate signal retires the thread here; a caught one is
	 * delivered to its ring-3 handler, with tf carrying the interrupted
	 * state into the signal frame and back -- hence tf is mutable and,
	 * unlike the syscall-exit path, the whole register file is saved.
	 * Darwin-personality tasks only; native tasks have no signal state.
	 */
	if (current_thread->th_task->t_personality == TASK_PERSONALITY_DARWIN)
		darwin_signal_deliver_trap(tf);
	/* NOTREACHED if terminated */
}

/*
 * Run a vector's handler, counted, with preemption off: a spin_unlock in
 * the handler would otherwise switch threads before the EOI, the line
 * staying in service until that thread came back -- and if it resumed on
 * another CPU, its EOI would go there, and this one would block the
 * vector and every one below it for good.
 */
static void
intr_run(struct intr_vec *iv, struct trapframe *tf)
{
	irq_handler_t	  tf_fn;
	void		(*fn)(void *);

	__atomic_add_fetch(&iv->iv_count, 1, __ATOMIC_RELAXED);
	tf_fn = __atomic_load_n(&iv->iv_tf_fn, __ATOMIC_ACQUIRE);
	if (tf_fn != NULL) {
		tf_fn(tf);
		return;
	}

	/* A pool vector, which intr_vector_free may be taking back. */
	__atomic_add_fetch(&iv->iv_busy, 1, __ATOMIC_SEQ_CST);
	fn = __atomic_load_n(&iv->iv_fn, __ATOMIC_SEQ_CST);
	if (fn != NULL)
		fn(iv->iv_arg);
	__atomic_sub_fetch(&iv->iv_busy, 1, __ATOMIC_RELEASE);
}

/*
 * After the EOI, never before: an in-service interrupt blocks everything
 * of its priority and below until acknowledged, and a yield before it
 * would carry that off with the outgoing thread.  Wakes the handler
 * posted (sched_post_irq_wake), and a reschedule a timer tick owed.  Only
 * on a CPU with a thread -- a parked AP answers IPIs with no runqueue --
 * and only with preemption enabled; otherwise the spin_unlock that drops
 * the count to zero does it.
 */
static void
intr_preempt_point(void)
{

	if (current_thread == NULL || !preempt_is_enabled())
		return;
	sched_drain_irq_wakes();
	if (preempt_resched_wanted()) {
		preempt_resched_clear();
		sched_count_preempt();
		thread_yield();
	}
}

/*
 * C-side dispatcher, called from isr_common with the trapframe built.
 * Exceptions go to trap_dispatch.  8259 lines are acknowledged to the
 * 8259; every other vector to the local APIC, except the spurious one,
 * which has no in-service bit for an EOI to clear -- an EOI there would
 * retire some other interrupt.
 */
void
intr_dispatch(struct trapframe *tf)
{
	unsigned int	vec;

	vec = (unsigned int)tf->tf_trapno;
	if (vec < T_NEXCEPTIONS) {
		if (trap_dispatch(tf))
			intr_user_return(tf);
		return;
	}
	if (vec >= INTR_NVECTORS)
		return;

	/* When a device or a timer interrupts is worth a little entropy. */
	random_intr(tf->tf_trapno, tf->tf_rip);

	if (vec < INTR_PIC_BASE + INTR_PIC_LINES) {
		preempt_disable();
		intr_run(&intr_vecs[vec], tf);
		pic_eoi(vec - INTR_PIC_BASE);
		preempt_enable_noresched();

		/*
		 * Wake threads whose deadline has passed.  Here, after
		 * pic_eoi, not in pit_isr: the spin_unlock inside can drop
		 * the preempt count to zero and yield, and a yield before
		 * the EOI leaves the 8259 holding the IRQ and stops the
		 * ticks.
		 */
		sched_check_timeouts();
		intr_preempt_point();
		intr_user_return(tf);
		return;
	}

	if (vec == INTR_VEC_SPURIOUS) {
		__atomic_add_fetch(&intr_vecs[vec].iv_count, 1,
		    __ATOMIC_RELAXED);
		return;
	}

	preempt_disable();
	intr_run(&intr_vecs[vec], tf);
	lapic_eoi();
	preempt_enable_noresched();

	/* No sched_check_timeouts: the PIT still ticks, and its path runs it. */
	intr_preempt_point();
	intr_user_return(tf);
}
