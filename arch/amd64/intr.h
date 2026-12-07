/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_INTR_H_
#define	_MACHINE_INTR_H_

/*
 * The IDT's 256 vectors, by owner.  Every number below is here and
 * nowhere else; the APIC serves the highest pending vector first, so the
 * order is also a priority.
 *
 *	0x00-0x1F	CPU exceptions (trap.h)
 *	0x20-0x2F	8259 lines 0-15 (irq_install)
 *	0x30-0x4F	reserved
 *	0x50-0xDF	allocated on demand: MSI, and whatever else asks
 *			(intr_vector_alloc)
 *	0xE0-0xEF	inter-processor interrupts (intr_install_local)
 *	0xF0		the local APIC timer
 *	0xFF		the APIC's spurious vector, never acknowledged
 */
#define	INTR_PIC_BASE		0x20
#define	INTR_PIC_LINES		16
#define	INTR_LOCAL_BASE		0x30	/* the APIC's from here up */
#define	INTR_DYN_FIRST		0x50
#define	INTR_DYN_LAST		0xDF
#define	INTR_VEC_TLB		0xE0	/* forget these translations */
#define	INTR_VEC_RESCHED	0xE1	/* look at the runqueue      */
#define	INTR_VEC_WHERE		0xE2	/* say where you are         */
#define	INTR_VEC_TIMER		0xF0
#define	INTR_VEC_SPURIOUS	0xFF	/* low nibble all ones: old APICs */
#define	INTR_NVECTORS		256

/*
 * Offsets into struct trapframe for isr.S, which checks a frame's CS and
 * RIP before it returns to ring 3, and finds what lies above an IST
 * frame.  Asserted against the struct below.
 */
#define	TF_RIP			136
#define	TF_CS			144
#define	TF_RSP			160
#define	TF_SIZE			176

#ifndef __ASSEMBLER__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "specialreg.h"

/*
 * Trap frame built by the stubs in isr.S.  Field order is frozen against
 * isr_common's push order: the 15 GPRs are pushed r15 last, so it lands
 * at the lowest address, the first field.  In long mode the CPU pushes
 * SS:RSP on every trap, CPL change or not.
 */
struct trapframe {
	/* Pushed by isr_common, low addresses first (i.e. pushed last). */
	uint64_t	tf_r15;
	uint64_t	tf_r14;
	uint64_t	tf_r13;
	uint64_t	tf_r12;
	uint64_t	tf_r11;
	uint64_t	tf_r10;
	uint64_t	tf_r9;
	uint64_t	tf_r8;
	uint64_t	tf_rdi;
	uint64_t	tf_rsi;
	uint64_t	tf_rbp;
	uint64_t	tf_rbx;
	uint64_t	tf_rdx;
	uint64_t	tf_rcx;
	uint64_t	tf_rax;

	/* Pushed by the per-vector stub. */
	uint64_t	tf_trapno;
	uint64_t	tf_err;

	/* Pushed by the CPU on trap entry. */
	uint64_t	tf_rip;
	uint64_t	tf_cs;
	uint64_t	tf_rflags;
	uint64_t	tf_rsp;
	uint64_t	tf_ss;
};

_Static_assert(offsetof(struct trapframe, tf_rip) == TF_RIP,
    "TF_RIP disagrees with struct trapframe");
_Static_assert(offsetof(struct trapframe, tf_cs) == TF_CS,
    "TF_CS disagrees with struct trapframe");
_Static_assert(offsetof(struct trapframe, tf_rsp) == TF_RSP,
    "TF_RSP disagrees with struct trapframe");
_Static_assert(sizeof(struct trapframe) == TF_SIZE,
    "TF_SIZE disagrees with struct trapframe");
_Static_assert(INTR_PIC_BASE + INTR_PIC_LINES <= INTR_LOCAL_BASE &&
    INTR_LOCAL_BASE <= INTR_DYN_FIRST && INTR_DYN_LAST < INTR_VEC_TLB &&
    INTR_VEC_WHERE < INTR_VEC_TIMER && INTR_VEC_TIMER < INTR_VEC_SPURIOUS,
    "the vector layout overlaps itself");

typedef void (*irq_handler_t)(struct trapframe *);

/*
 * The C side of every IDT stub: exceptions to trap_dispatch, interrupts
 * to their handlers, each acknowledged to its own chip.
 */
void	intr_dispatch(struct trapframe *);

/*
 * What a return to ring 3 from an interrupt or exception owes the thread:
 * a pending kill carried out, a pending Darwin signal delivered.  Nothing
 * for a frame from the kernel.
 */
void	intr_user_return(struct trapframe *);

/*
 * Handle 8259 line `irq'.  `name' is the source as `intr' lists it, a
 * string that outlives the handler.
 */
void	irq_install(unsigned int irq, const char *name, irq_handler_t fn);

/* The handler on 8259 line `irq', or NULL. */
irq_handler_t	irq_handler(unsigned int irq);

/*
 * Handle a fixed local-APIC vector: its timer, an IPI.  Acknowledged to
 * the APIC, as every APIC vector but the spurious one is.
 */
void	intr_install_local(unsigned int vec, const char *name,
	    irq_handler_t fn);

/*
 * Take a vector from the pool (INTR_DYN_FIRST-INTR_DYN_LAST) and bind
 * fn(arg) to it.  Returns 0 when none is left.  Edge-triggered sources
 * only (MSI): the EOI goes to the APIC at once, with nothing to mask.
 */
unsigned int	intr_vector_alloc(const char *name, void (*fn)(void *),
		    void *arg);

/*
 * Give a pool vector back.  The caller has stopped its source; this waits
 * for a handler still running on another CPU before the vector can be
 * handed out again.  Not from that vector's own handler.
 */
void		intr_vector_free(unsigned int vec);

/* How many times `vec' has been taken, on every CPU together. */
uint64_t	intr_vector_count(unsigned int vec);

/*
 * The address and data word that raise `vec' as a message-signalled
 * interrupt: fixed delivery, edge, physical destination, the boot CPU.
 */
void		intr_msi_message(unsigned int vec, uint64_t *addr,
		    uint32_t *data);

/*
 * One line per vector that has a source or has fired: what it is, how
 * often, how often a second.  Backs the shell's `intr'.
 */
void		intr_stats(void);

/*
 * Resume ring 3 through a hand-built trapframe (isr.S).  Restores all 15
 * GPRs and RFLAGS via IRETQ, so unlike a SYSRET it can return a context
 * whose %rcx and %r11 must survive -- the asynchronous sigreturn path.
 * Never returns, and abandons the kernel stack it was called on.
 */
void	trapframe_iretq(struct trapframe *) __attribute__((noreturn));

static inline void
intr_enable(void)
{

	__asm __volatile("sti" : : : "memory");
}

static inline void
intr_disable(void)
{

	__asm __volatile("cli" : : : "memory");
}

/*
 * Disable interrupts and report whether they had been enabled, so the
 * caller can restore them as it found them.  This is what lets critical
 * sections nest: the inner one restores "off", and interrupts stay off
 * until the outer one ends.
 *
 * The read and the clear are one asm block so that no interrupt can land
 * between the pushfq and the cli.
 */
static inline bool
intr_save_disable(void)
{
	uint64_t	rf;

	__asm __volatile("pushfq; popq %0; cli" : "=r" (rf) : : "memory");
	return ((rf & RFLAGS_IF) != 0);
}

static inline void
intr_restore(bool enabled)
{

	if (enabled)
		__asm __volatile("sti" : : : "memory");
}

#endif /* !__ASSEMBLER__ */

#endif /* !_MACHINE_INTR_H_ */
