/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_PCB_H_
#define	_MACHINE_PCB_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * The process control block: what the processor holds for a thread that
 * neither its kernel stack nor its FPU area does.  One per thread
 * (th_pcb), so a new piece of per-thread machine state is a field here and
 * a line in pcb_switch, and nothing in the scheduler.
 *
 * It holds ring 3's FS and GS bases.  A program reaches its thread-local
 * storage through one of them -- a Darwin binary through %gs, the SysV ABI
 * through %fs -- so every thread needs its own, and no frame carries them:
 * in long mode a segment's base is in an MSR, not in the selector.
 *
 *	FS	IA32_FS_BASE.  The kernel never uses %fs, so the register is
 *		ring 3's at all times.
 *	GS	The kernel's per-CPU pointer is in IA32_GS_BASE while the
 *		kernel runs (machine/cpu.h); ring 3's waits in
 *		IA32_KERNEL_GS_BASE for the SWAPGS on the way out.
 *
 * The switch is lazy twice over.  A thread that has never been in ring 3
 * (no PCB_USER) has no bases to load, so the registers keep the last user
 * thread's through any number of kernel threads; and each CPU remembers
 * what its registers hold (cp_user_fsbase, cp_user_gsbase), so a thread
 * coming back to them writes nothing.
 *
 * With CR4.FSGSBASE ring 3 changes a base by itself (WRFSBASE, WRGSBASE)
 * and the kernel does not see it happen.  The registers are then the truth
 * while the thread runs, and the pcb catches up whenever it matters: when
 * the thread is switched out, forks, or asks.
 *
 * A base set through the kernel is a ring-3 address or is refused: WRMSR
 * faults on a non-canonical one, in ring 0.  What ring 3 writes itself the
 * CPU has checked.
 */

#define	PCB_USER	0x1	/* has entered ring 3: its bases are loaded */

struct pcb {
	uint64_t	pcb_fsbase;	/* (t) ring 3's FS base */
	uint64_t	pcb_gsbase;	/* (t) ring 3's GS base */
	uint32_t	pcb_flags;	/* (t) PCB_*            */
};
/* (t): the thread itself, or the CPU switching it, interrupts off. */

#define	PCB_SEG_FS	0
#define	PCB_SEG_GS	1

#define	PCB_BASE_OK(base)	(((uint64_t)(base) >> 47) == 0)

/* A new thread's: no bases, not yet a ring-3 thread. */
void		pcb_thread_init(struct pcb *);

/*
 * Boot CPU: turn CR4.FSGSBASE on where the CPU has it and say which way
 * ring 3 sets a base.  Before the first thread enters ring 3.
 */
void		pcb_init(void);

/* The same choice on an AP, and ring 3's bases zero in its registers. */
void		pcb_init_cpu(void);

/*
 * At a context switch, interrupts off: note the outgoing thread's bases if
 * ring 3 could have changed them, load the incoming thread's if they are
 * not already there.
 */
void		pcb_switch(struct pcb *old, struct pcb *new);

/*
 * The calling thread is about to enter ring 3 for the first time: mark it
 * and load its bases.
 */
void		pcb_user_enter(void);

/* fork: the child starts with the bases ring 3 last had in the caller. */
void		pcb_fork(struct pcb *child);

/* exec: the old image's thread-local storage is gone, and so its bases. */
void		pcb_exec(void);

/*
 * The calling thread's own base.  set answers false, changing nothing, for
 * an address that is not ring 3's.
 */
bool		pcb_set_user_base(int seg, uint64_t base);
uint64_t	pcb_get_user_base(int seg);

/* One line: how many switches had to write a base. */
void		pcb_stats(void);

#endif /* !_MACHINE_PCB_H_ */
