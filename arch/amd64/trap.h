/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_TRAP_H_
#define	_MACHINE_TRAP_H_

/*
 * CPU exceptions: vectors 0-31.  Everything above is an interrupt
 * (intr.h).
 */
#define	T_DE			0	/* divide error              */
#define	T_DB			1	/* debug                     */
#define	T_NMI			2	/* non-maskable interrupt    */
#define	T_BP			3	/* INT3                      */
#define	T_OF			4	/* INTO                      */
#define	T_BR			5	/* BOUND                     */
#define	T_UD			6	/* invalid opcode            */
#define	T_NM			7	/* device not available      */
#define	T_DF			8	/* double fault              */
#define	T_TS			10	/* invalid TSS               */
#define	T_NP			11	/* segment not present       */
#define	T_SS			12	/* stack-segment fault       */
#define	T_GP			13	/* general protection        */
#define	T_PF			14	/* page fault                */
#define	T_MF			16	/* x87 error                 */
#define	T_AC			17	/* alignment check           */
#define	T_MC			18	/* machine check             */
#define	T_XM			19	/* SIMD floating point       */
#define	T_VE			20	/* virtualisation            */
#define	T_CP			21	/* control protection        */
#define	T_NEXCEPTIONS		32

/*
 * Interrupt-stack-table slots, 1-based as the IDT names them.  These
 * exceptions can arrive where the current stack cannot be trusted: #DF
 * because the stack is what failed, NMI and #MC because they ignore
 * RFLAGS.IF and can land on the first instruction after SYSCALL, before
 * the switch away from the user's stack.  Each CPU has a stack per slot.
 */
#define	IST_DF			1
#define	IST_NMI			2
#define	IST_MC			3
#define	IST_COUNT		3

/* A thread's kernel stack: the panic and ddb run on the #DF and #MC ones. */
#define	IST_STACK_SIZE		(16 * 1024)

/*
 * Kept above each stack's frame: the owning CPU's per-CPU block, which
 * isr_paranoid compares with the live GS base.  The TSS points this far
 * below the top, 16 to keep the frame aligned.
 */
#define	IST_TOP_RESERVE		16

#ifndef __ASSEMBLER__

#include <stdbool.h>
#include <stdint.h>

struct syscall_frame;
struct trapframe;

/*
 * A handler for one exception.  It returns true when it has dealt with it
 * and the interrupted code may resume, false to leave it to the default:
 * the thread retired if it came from ring 3, a panic if from the kernel.
 */
typedef bool	(*trap_handler_t)(struct trapframe *);

/*
 * Claim exception `t'.  One handler per exception; claiming one already
 * claimed panics, since two subsystems would each believe they own it.
 * Not for T_NMI, whose sources share it (nmi_install).
 */
void		trap_install(unsigned int t, trap_handler_t fn);

/*
 * Exceptions: the default handlers (#PF demand fill, NMI, #MC, #DF), and
 * CR4.MCE where the CPU has machine checks.  After idt_init.
 */
void		trap_init(void);

/* CR4.MCE and the MCA banks on the calling CPU, as trap_init did. */
void		trap_init_cpu(void);

/* "#PF page fault", or "(not an exception)". */
const char	*trap_name(unsigned int t);

/*
 * The vector-0-31 half of intr_dispatch; it may retire the thread or
 * panic instead of returning.  True when the frame is owed the checks of
 * a return to ring 3 (intr_user_return), false after an NMI or #MC, which
 * must go straight back.
 */
bool		trap_dispatch(struct trapframe *tf);

/*
 * The answer to a return to ring 3 at a RIP outside the user half: the
 * thread is retired instead, and a Darwin process dies of SIGSEGV.  The
 * first two are the entry stubs'; `how' says what was refused ("SYSRET
 * to ring 3 at rip").
 */
void		trap_return_refused(struct trapframe *tf)
		    __attribute__((noreturn));
void		syscall_return_refused(struct syscall_frame *f)
		    __attribute__((noreturn));
void		trap_refuse_return(uint64_t rip, const char *how)
		    __attribute__((noreturn));

/* Whether ring 3 may be resumed at `rip': the canonical lower half. */
#define	TRAP_USER_RIP_OK(rip)	(((uint64_t)(rip) >> 47) == 0)

/*
 * An NMI source.  Every handler is asked about every NMI and returns true
 * if it was its own.  They run on the NMI stack with all interrupts held
 * off, possibly in the middle of a spinlock or a console write on this
 * CPU: no locks, no kprintf, nothing that can fault.
 *
 * Returns false when the table is full.
 */
typedef bool	(*nmi_handler_t)(struct trapframe *);

bool		nmi_install(nmi_handler_t fn);

/*
 * Send this CPU an NMI and check it arrives, on its own stack, and
 * returns.
 */
void		trap_nmi_selftest(void);

/*
 * The IDT and TSS agree on which exceptions get which stack, on every
 * online CPU.
 */
void		trap_ist_selftest(void);

/*
 * Touch kernel address `va' once, catching the #PF instead of dying of it:
 * true if it faulted, with the error code in *errp.  A write stores back
 * the byte it read; an exec calls `va', which must hold a RET should the
 * call go through.  For selftests and, later, for anything that must look
 * at memory it cannot trust -- a debugger's peek.
 */
enum trap_probe_kind {
	TRAP_PROBE_READ,
	TRAP_PROBE_WRITE,
	TRAP_PROBE_EXEC
};

bool		trap_probe(enum trap_probe_kind kind, uintptr_t va,
		    uint64_t *errp);

/*
 * Copy up to `len' bytes from kernel address `va', stopping at the first
 * that is not there; returns how many were copied.  For code that reads on
 * a corpse's word -- the backtrace, the autopsy's code bytes, ddb's x.
 */
size_t		trap_peek(uintptr_t va, void *buf, size_t len);

#endif /* !__ASSEMBLER__ */

#endif /* !_MACHINE_TRAP_H_ */
