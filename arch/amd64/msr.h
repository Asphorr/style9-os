/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_MSR_H_
#define	_MACHINE_MSR_H_

#include "specialreg.h"

/*
 * Model-specific registers and the two instructions that reach them.  The
 * numbers are kept in one place because a typo in one is a write to
 * unrelated CPU state.  EFER's bits are in specialreg.h.
 */

#define	MSR_APIC_BASE		0x0000001B	/* IA32_APIC_BASE       */
#define	MSR_EFER		0xC0000080
#define	MSR_STAR		0xC0000081
#define	MSR_LSTAR		0xC0000082
#define	MSR_FMASK		0xC0000084
#define	MSR_FS_BASE		0xC0000100

/*
 * IA32_GS_BASE, and its shadow IA32_KERNEL_GS_BASE that SWAPGS exchanges
 * with it.  The kernel writes the first and leaves the second alone; see
 * machine/cpu.h for why, and for what changes when ring 3 wants %gs.
 */
#define	MSR_GS_BASE		0xC0000101
#define	MSR_KERNEL_GS_BASE	0xC0000102

/* IA32_APIC_BASE fields. */
#define	APIC_BASE_BSP		SR_BIT(8)	/* this is the boot CPU     */
#define	APIC_BASE_EXTD		SR_BIT(10)	/* x2APIC mode enabled      */
#define	APIC_BASE_EN		SR_BIT(11)	/* APIC globally enabled    */
#define	APIC_BASE_ADDR_MASK	0x000FFFFFFFFFF000

#ifndef __ASSEMBLER__

#include <stdint.h>

static inline uint64_t
rdmsr(uint32_t msr)
{
	uint32_t	lo;
	uint32_t	hi;

	__asm __volatile("rdmsr" : "=a" (lo), "=d" (hi) : "c" (msr));
	return (((uint64_t)hi << 32) | lo);
}

static inline void
wrmsr(uint32_t msr, uint64_t val)
{
	uint32_t	lo;
	uint32_t	hi;

	lo = (uint32_t)(val & 0xFFFFFFFFu);
	hi = (uint32_t)(val >> 32);
	__asm __volatile("wrmsr" : : "c" (msr), "a" (lo), "d" (hi));
}

#endif /* !__ASSEMBLER__ */

#endif /* !_MACHINE_MSR_H_ */
