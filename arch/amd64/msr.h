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
#define	MSR_MCG_CAP		0x00000179
#define	MSR_MCG_STATUS		0x0000017A
#define	MSR_MCG_CTL		0x0000017B
#define	MSR_TSC_DEADLINE	0x000006E0	/* IA32_TSC_DEADLINE    */
#define	MSR_EFER		0xC0000080
#define	MSR_STAR		0xC0000081
#define	MSR_LSTAR		0xC0000082
#define	MSR_FMASK		0xC0000084
#define	MSR_FS_BASE		0xC0000100

/*
 * IA32_GS_BASE, and its shadow IA32_KERNEL_GS_BASE that SWAPGS exchanges
 * with it: the kernel's per-CPU block in one, ring 3's base in the other,
 * which is which depending on the ring (machine/cpu.h).
 */
#define	MSR_GS_BASE		0xC0000101
#define	MSR_KERNEL_GS_BASE	0xC0000102

/* IA32_APIC_BASE fields. */
#define	APIC_BASE_BSP		SR_BIT(8)	/* this is the boot CPU     */
#define	APIC_BASE_EXTD		SR_BIT(10)	/* x2APIC mode enabled      */
#define	APIC_BASE_EN		SR_BIT(11)	/* APIC globally enabled    */
#define	APIC_BASE_ADDR_MASK	0x000FFFFFFFFFF000

/*
 * In x2APIC mode the local APIC's registers are MSRs: the one at offset
 * `reg' of the xAPIC page is 0x800 plus a sixteenth of it.
 */
#define	MSR_X2APIC(reg)		(0x800 + ((reg) >> 4))

/*
 * Machine-check architecture: one bank of four MSRs per error source,
 * MCG_CAP saying how many.
 */
#define	MSR_MC_CTL(i)		(0x400 + 4 * (i))
#define	MSR_MC_STATUS(i)	(0x401 + 4 * (i))
#define	MSR_MC_ADDR(i)		(0x402 + 4 * (i))
#define	MSR_MC_MISC(i)		(0x403 + 4 * (i))
#define	MC_LEGACY_BANKS		32	/* 0x400-0x47F */

#define	MCG_CAP_COUNT		0xFF		/* banks                    */
#define	MCG_CAP_CTL_P		SR_BIT(8)	/* MCG_CTL is there         */
#define	MCG_STATUS_RIPV		SR_BIT(0)	/* the saved RIP may resume */
#define	MCG_STATUS_EIPV		SR_BIT(1)	/* the saved RIP is at fault */
#define	MCG_STATUS_MCIP		SR_BIT(2)	/* a machine check is live  */
#define	MC_STATUS_VAL		SR_BIT(63)
#define	MC_STATUS_OVER		SR_BIT(62)	/* an earlier one was lost  */
#define	MC_STATUS_UC		SR_BIT(61)	/* uncorrected              */
#define	MC_STATUS_EN		SR_BIT(60)
#define	MC_STATUS_MISCV		SR_BIT(59)
#define	MC_STATUS_ADDRV		SR_BIT(58)
#define	MC_STATUS_PCC		SR_BIT(57)	/* context corrupt          */

#ifndef __ASSEMBLER__

#include <stdbool.h>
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

/*
 * WRMSR that answers instead of dying: false if the CPU refused the write
 * with #GP, and nothing was written.  For a register CPUID promises and a
 * hypervisor may still withhold.  Needs trap_init (trap.c has the recovery).
 */
bool		wrmsr_safe(uint32_t msr, uint64_t val);

#endif /* !__ASSEMBLER__ */

#endif /* !_MACHINE_MSR_H_ */
