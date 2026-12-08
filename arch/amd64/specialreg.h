/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_SPECIALREG_H_
#define	_MACHINE_SPECIALREG_H_

/*
 * Bits of the control registers, EFER, RFLAGS, XCR0 and the page-fault
 * error code, by name.  Usable from assembly: SR_BIT is a plain shift
 * there and a 64-bit one in C, so `~CR0_PG' clears one bit and not the
 * upper half.
 */
#ifdef __ASSEMBLER__
#define	SR_BIT(n)		(1 << (n))
#else
#include <stdint.h>
#define	SR_BIT(n)		((uint64_t)1 << (n))
#endif

/* CR0 */
#define	CR0_PE			SR_BIT(0)	/* protected mode            */
#define	CR0_MP			SR_BIT(1)	/* WAIT honours TS           */
#define	CR0_EM			SR_BIT(2)	/* emulate x87: #NM on all   */
#define	CR0_TS			SR_BIT(3)	/* task switched: #NM on FPU */
#define	CR0_ET			SR_BIT(4)
#define	CR0_NE			SR_BIT(5)	/* x87 errors as #MF         */
#define	CR0_WP			SR_BIT(16)	/* ring 0 obeys read-only    */
#define	CR0_AM			SR_BIT(18)	/* RFLAGS.AC may check align */
#define	CR0_NW			SR_BIT(29)
#define	CR0_CD			SR_BIT(30)	/* caches off                */
#define	CR0_PG			SR_BIT(31)

/* CR4 */
#define	CR4_VME			SR_BIT(0)
#define	CR4_PVI			SR_BIT(1)
#define	CR4_TSD			SR_BIT(2)	/* RDTSC ring 0 only         */
#define	CR4_DE			SR_BIT(3)
#define	CR4_PSE			SR_BIT(4)
#define	CR4_PAE			SR_BIT(5)
#define	CR4_MCE			SR_BIT(6)	/* deliver #MC, not shutdown */
#define	CR4_PGE			SR_BIT(7)	/* global pages              */
#define	CR4_PCE			SR_BIT(8)
#define	CR4_OSFXSR		SR_BIT(9)	/* SSE, FXSAVE/FXRSTOR       */
#define	CR4_OSXMMEXCPT		SR_BIT(10)	/* SIMD faults as #XM        */
#define	CR4_UMIP		SR_BIT(11)	/* SGDT/SIDT... ring 0 only  */
#define	CR4_LA57		SR_BIT(12)
#define	CR4_VMXE		SR_BIT(13)
#define	CR4_SMXE		SR_BIT(14)
#define	CR4_FSGSBASE		SR_BIT(16)	/* RD/WRFSBASE, RD/WRGSBASE  */
#define	CR4_PCIDE		SR_BIT(17)	/* CR3 carries a PCID        */
#define	CR4_OSXSAVE		SR_BIT(18)	/* XSAVE, XGETBV, XCR0       */
#define	CR4_SMEP		SR_BIT(20)
#define	CR4_SMAP		SR_BIT(21)
#define	CR4_PKE			SR_BIT(22)
#define	CR4_CET			SR_BIT(23)

/*
 * CR3 with CR4.PCIDE set: the low twelve bits name the address space the
 * TLB entries made from now on belong to, and bit 63 of the value written
 * keeps the ones that name already has.
 */
#define	CR3_PCID_MASK		0xFFF
#define	CR3_NOFLUSH		SR_BIT(63)

/* IA32_EFER (MSR_EFER) */
#define	EFER_SCE		SR_BIT(0)	/* SYSCALL/SYSRET            */
#define	EFER_LME		SR_BIT(8)	/* long mode enable          */
#define	EFER_LMA		SR_BIT(10)	/* long mode active          */
#define	EFER_NXE		SR_BIT(11)	/* PTE bit 63 is no-execute  */

/* RFLAGS */
#define	RFLAGS_CF		SR_BIT(0)
#define	RFLAGS_RESERVED1	SR_BIT(1)	/* reads as one              */
#define	RFLAGS_PF		SR_BIT(2)
#define	RFLAGS_AF		SR_BIT(4)
#define	RFLAGS_ZF		SR_BIT(6)
#define	RFLAGS_SF		SR_BIT(7)
#define	RFLAGS_TF		SR_BIT(8)	/* single-step trap          */
#define	RFLAGS_IF		SR_BIT(9)
#define	RFLAGS_DF		SR_BIT(10)
#define	RFLAGS_OF		SR_BIT(11)
#define	RFLAGS_IOPL		(SR_BIT(12) | SR_BIT(13))
#define	RFLAGS_NT		SR_BIT(14)	/* IRET #GPs while set       */
#define	RFLAGS_RF		SR_BIT(16)
#define	RFLAGS_VM		SR_BIT(17)
#define	RFLAGS_AC		SR_BIT(18)	/* SMAP off while set        */
#define	RFLAGS_VIF		SR_BIT(19)
#define	RFLAGS_VIP		SR_BIT(20)
#define	RFLAGS_ID		SR_BIT(21)

/* XCR0: the state components XSAVE manages. */
#define	XCR0_X87		SR_BIT(0)
#define	XCR0_SSE		SR_BIT(1)
#define	XCR0_YMM		SR_BIT(2)	/* AVX upper halves          */
#define	XCR0_BNDREGS		SR_BIT(3)
#define	XCR0_BNDCSR		SR_BIT(4)
#define	XCR0_OPMASK		SR_BIT(5)	/* AVX-512 k0-k7             */
#define	XCR0_ZMM_HI256		SR_BIT(6)
#define	XCR0_HI16_ZMM		SR_BIT(7)
#define	XCR0_PKRU		SR_BIT(9)

/* The page-fault error code. */
#define	PGEX_P			SR_BIT(0)	/* protection, not absence   */
#define	PGEX_W			SR_BIT(1)	/* a write                   */
#define	PGEX_U			SR_BIT(2)	/* from ring 3               */
#define	PGEX_RSV		SR_BIT(3)	/* reserved bit in a PTE     */
#define	PGEX_I			SR_BIT(4)	/* an instruction fetch      */
#define	PGEX_PK			SR_BIT(5)	/* protection key            */
#define	PGEX_SS			SR_BIT(6)	/* shadow stack              */

#endif /* !_MACHINE_SPECIALREG_H_ */
