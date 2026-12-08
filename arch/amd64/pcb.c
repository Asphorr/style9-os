/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stdint.h>

#include "cpu.h"
#include "cpufeature.h"
#include "cpufunc.h"
#include "intr.h"
#include "kprintf.h"
#include "msr.h"
#include "panic.h"
#include "pcb.h"
#include "specialreg.h"
#include "thread.h"

/* Ring 3 may execute WRFSBASE and WRGSBASE.  The boot CPU's choice. */
static bool	pcb_fsgsbase;		/* (c) after pcb_init */

static struct pcb *pcb_current(struct cpu *cp);
static void	pcb_save(struct pcb *pcb, struct cpu *cp);
static void	pcb_load(const struct pcb *pcb, struct cpu *cp);

void
pcb_thread_init(struct pcb *pcb)
{

	pcb->pcb_fsbase = 0;
	pcb->pcb_gsbase = 0;
	pcb->pcb_flags  = 0;
}

void
pcb_init(void)
{

	pcb_fsgsbase = cpu_has(CPUFEAT_FSGSBASE);
	pcb_init_cpu();
	kprintf("pcb: ring 3's fs and gs bases are per thread, set by system "
	    "call%s\n", pcb_fsgsbase ?
	    " or by the program itself (CR4.FSGSBASE=1)" : "");
}

void
pcb_init_cpu(void)
{
	struct cpu	*cp;
	bool		 s;

	s = intr_save_disable();
	if (pcb_fsgsbase)
		load_cr4(rcr4() | CR4_FSGSBASE);
	wrmsr(MSR_FS_BASE, 0);
	wrmsr(MSR_KERNEL_GS_BASE, 0);
	cp = curcpu();
	cp->cp_user_fsbase = 0;
	cp->cp_user_gsbase = 0;
	intr_restore(s);
}

/*
 * What ring 3 left in the registers, into the pcb and this CPU's record of
 * them.  Only where ring 3 can write them itself, and only for the thread
 * whose registers these are: a PCB_USER thread, running here.
 */
static void
pcb_save(struct pcb *pcb, struct cpu *cp)
{

	pcb->pcb_fsbase = cp->cp_user_fsbase = rdfsbase();
	pcb->pcb_gsbase = cp->cp_user_gsbase = rdgsbase_user();
}

static void
pcb_load(const struct pcb *pcb, struct cpu *cp)
{

	if (pcb->pcb_fsbase != cp->cp_user_fsbase) {
		if (pcb_fsgsbase)
			wrfsbase(pcb->pcb_fsbase);
		else
			wrmsr(MSR_FS_BASE, pcb->pcb_fsbase);
		cp->cp_user_fsbase = pcb->pcb_fsbase;
		cp->cp_user_base_loads++;
	}
	if (pcb->pcb_gsbase != cp->cp_user_gsbase) {
		if (pcb_fsgsbase)
			wrgsbase_user(pcb->pcb_gsbase);
		else
			wrmsr(MSR_KERNEL_GS_BASE, pcb->pcb_gsbase);
		cp->cp_user_gsbase = pcb->pcb_gsbase;
		cp->cp_user_base_loads++;
	}
}

void
pcb_switch(struct pcb *old, struct pcb *new)
{
	struct cpu	*cp;

	KASSERT((read_rflags() & RFLAGS_IF) == 0,
	    "pcb_switch: interrupts on");
	cp = curcpu();
	if (pcb_fsgsbase && (old->pcb_flags & PCB_USER) != 0)
		pcb_save(old, cp);
	if ((new->pcb_flags & PCB_USER) != 0)
		pcb_load(new, cp);
}

/*
 * The calling thread's pcb, agreeing with the registers.  Interrupts off.
 * Every reader and writer below starts here: a base changed in ring 3 and
 * not yet noted would otherwise be lost to fork, or survive a set that
 * happens to name the value the pcb still held.
 */
static struct pcb *
pcb_current(struct cpu *cp)
{
	struct pcb	*pcb;

	pcb = &cp->cp_curthread->th_pcb;
	if (pcb_fsgsbase && (pcb->pcb_flags & PCB_USER) != 0)
		pcb_save(pcb, cp);
	return (pcb);
}

void
pcb_user_enter(void)
{
	struct cpu	*cp;
	struct pcb	*pcb;
	bool		 s;

	s   = intr_save_disable();
	cp  = curcpu();
	pcb = &cp->cp_curthread->th_pcb;
	pcb->pcb_flags |= PCB_USER;
	pcb_load(pcb, cp);
	intr_restore(s);
}

void
pcb_fork(struct pcb *child)
{
	const struct pcb	*self;
	bool			 s;

	s    = intr_save_disable();
	self = pcb_current(curcpu());
	child->pcb_fsbase = self->pcb_fsbase;
	child->pcb_gsbase = self->pcb_gsbase;
	intr_restore(s);
}

void
pcb_exec(void)
{
	struct cpu	*cp;
	struct pcb	*pcb;
	bool		 s;

	s   = intr_save_disable();
	cp  = curcpu();
	pcb = pcb_current(cp);
	pcb->pcb_fsbase = 0;
	pcb->pcb_gsbase = 0;
	if ((pcb->pcb_flags & PCB_USER) != 0)
		pcb_load(pcb, cp);
	intr_restore(s);
}

bool
pcb_set_user_base(int seg, uint64_t base)
{
	struct cpu	*cp;
	struct pcb	*pcb;
	bool		 s;

	if ((seg != PCB_SEG_FS && seg != PCB_SEG_GS) || !PCB_BASE_OK(base))
		return (false);

	s   = intr_save_disable();
	cp  = curcpu();
	pcb = pcb_current(cp);
	if (seg == PCB_SEG_FS)
		pcb->pcb_fsbase = base;
	else
		pcb->pcb_gsbase = base;
	if ((pcb->pcb_flags & PCB_USER) != 0)
		pcb_load(pcb, cp);
	intr_restore(s);
	return (true);
}

uint64_t
pcb_get_user_base(int seg)
{
	const struct pcb	*pcb;
	uint64_t		 base;
	bool			 s;

	s    = intr_save_disable();
	pcb  = pcb_current(curcpu());
	base = seg == PCB_SEG_FS ? pcb->pcb_fsbase : pcb->pcb_gsbase;
	intr_restore(s);
	return (base);
}

/* Unlocked, like cpu_dump: each count is one word its CPU is writing. */
void
pcb_stats(void)
{
	uint64_t	loads;
	uint64_t	switches;
	unsigned int	i;

	loads    = 0;
	switches = 0;
	for (i = 0; i < cpu_present_count(); i++) {
		loads    += cpus[i].cp_user_base_loads;
		switches += cpus[i].cp_switches;
	}
	kprintf("pcb: %llu write(s) of a ring-3 segment base in %llu context "
	    "switch(es)%s\n", (unsigned long long)loads,
	    (unsigned long long)switches,
	    pcb_fsgsbase ? "; fsgsbase on" : "");
}
