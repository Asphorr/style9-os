/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_CPUFUNC_H_
#define	_MACHINE_CPUFUNC_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * The privileged instructions the kernel uses, one inline each, so
 * machine-independent code says what it means and the asm lives here.
 * The control-register writes are barriers to the compiler: what they
 * change (paging, SMAP, the FPU) governs the memory accesses around them.
 */

static inline uint64_t
rcr0(void)
{
	uint64_t	v;

	__asm __volatile("mov %%cr0, %0" : "=r" (v));
	return (v);
}

static inline void
load_cr0(uint64_t v)
{

	__asm __volatile("mov %0, %%cr0" : : "r" (v) : "memory");
}

/* The faulting address of the last #PF on this CPU. */
static inline uint64_t
rcr2(void)
{
	uint64_t	v;

	__asm __volatile("mov %%cr2, %0" : "=r" (v));
	return (v);
}

static inline uint64_t
rcr3(void)
{
	uint64_t	v;

	__asm __volatile("mov %%cr3, %0" : "=r" (v));
	return (v);
}

static inline void
load_cr3(uint64_t v)
{

	__asm __volatile("mov %0, %%cr3" : : "r" (v) : "memory");
}

static inline uint64_t
rcr4(void)
{
	uint64_t	v;

	__asm __volatile("mov %%cr4, %0" : "=r" (v));
	return (v);
}

static inline void
load_cr4(uint64_t v)
{

	__asm __volatile("mov %0, %%cr4" : : "r" (v) : "memory");
}

/*
 * Extended control registers; XCR0 is the XSAVE feature mask.  #UD unless
 * CR4.OSXSAVE is set.
 */
static inline uint64_t
rxcr(uint32_t reg)
{
	uint32_t	lo;
	uint32_t	hi;

	__asm __volatile("xgetbv" : "=a" (lo), "=d" (hi) : "c" (reg));
	return (((uint64_t)hi << 32) | lo);
}

static inline void
load_xcr(uint32_t reg, uint64_t v)
{

	__asm __volatile("xsetbv" : : "c" (reg), "a" ((uint32_t)v),
	    "d" ((uint32_t)(v >> 32)) : "memory");
}

/*
 * The FS and GS bases by instruction rather than by MSR; #UD unless
 * CR4.FSGSBASE is set.  The GS forms act on whichever base is live -- in
 * ring 0 the kernel's own (machine/cpu.h).
 */
static inline uint64_t
rdfsbase(void)
{
	uint64_t	v;

	__asm __volatile("rdfsbase %0" : "=r" (v));
	return (v);
}

static inline void
wrfsbase(uint64_t v)
{

	__asm __volatile("wrfsbase %0" : : "r" (v));
}

/*
 * Ring 3's GS base, read and written from ring 0: SWAPGS brings it in,
 * the instruction acts on it, SWAPGS puts the kernel's back.  Interrupts
 * must be off: one taken between the two would run the kernel on the
 * user's base, since an entry from ring 0 does not swap.  NMI, #DF and #MC
 * can still land there and ask the MSR which is live (isr_paranoid).
 */
static inline uint64_t
rdgsbase_user(void)
{
	uint64_t	v;

	__asm __volatile("swapgs; rdgsbase %0; swapgs" : "=r" (v));
	return (v);
}

static inline void
wrgsbase_user(uint64_t v)
{

	__asm __volatile("swapgs; wrgsbase %0; swapgs" : : "r" (v));
}

static inline uint64_t
read_rflags(void)
{
	uint64_t	v;

	__asm __volatile("pushfq; popq %0" : "=r" (v));
	return (v);
}

static inline void
invlpg(uint64_t va)
{

	__asm __volatile("invlpg (%0)" : : "r" ((uintptr_t)va) : "memory");
}

/* The body of a spin loop: kinder to a hyperthread sibling and the bus. */
static inline void
cpu_spinwait(void)
{

	__asm __volatile("pause");
}

/*
 * Sleep until an interrupt, with interrupts on for the wait only.  `sti'
 * takes effect after the next instruction, so none can land between it
 * and the hlt and be slept through; they are off again on return.
 */
static inline void
cpu_wait_interrupt(void)
{

	__asm __volatile("sti; hlt; cli" : : : "memory");
}

/*
 * Stop this CPU for good.  A loop: an NMI wakes a halted CPU even with
 * interrupts off.
 */
static inline void	cpu_halt(void) __attribute__((noreturn));

static inline void
cpu_halt(void)
{

	for (;;)
		__asm __volatile("cli; hlt");
}

/*
 * The time-stamp counter.  Not serialising: the read may be executed ahead
 * of instructions that precede it.
 */
static inline uint64_t
rdtsc(void)
{
	uint32_t	hi;
	uint32_t	lo;

	__asm __volatile("rdtsc" : "=a" (lo), "=d" (hi));
	return (((uint64_t)hi << 32) | lo);
}

/*
 * A word from the CPU's random number generator; false when it had none
 * ready, which it is allowed to.  #UD unless CPUID offers RDRAND.
 */
static inline bool
rdrand64(uint64_t *v)
{
	unsigned char	ok;

	__asm __volatile("rdrand %0; setc %1" : "=r" (*v), "=qm" (ok));
	return (ok != 0);
}

#endif /* !_MACHINE_CPUFUNC_H_ */
