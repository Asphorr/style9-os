/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_CPUFEATURE_H_
#define	_MACHINE_CPUFEATURE_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * What the processor can do, read once at boot (cpu_identify) instead of
 * by every subsystem that wonders.  A feature is a CPUID register and a
 * bit in it: the register is one of the words below, so a new feature is
 * one line with the numbers from the SDM, and cpu_has() is a load and a
 * test.
 */
#define	CPUID_W_1_EDX		0	/* leaf 1                      */
#define	CPUID_W_1_ECX		1
#define	CPUID_W_6_EAX		2	/* leaf 6: power management    */
#define	CPUID_W_7_EBX		3	/* leaf 7, subleaf 0           */
#define	CPUID_W_7_ECX		4
#define	CPUID_W_7_EDX		5
#define	CPUID_W_D1_EAX		6	/* leaf 0xD, subleaf 1: XSAVE  */
#define	CPUID_W_X1_EDX		7	/* leaf 0x80000001             */
#define	CPUID_W_X1_ECX		8
#define	CPUID_W_X7_EDX		9	/* leaf 0x80000007             */
#define	CPUID_NWORDS		10

#define	CPUFEAT(w, b)		((unsigned int)((w) * 32 + (b)))

#define	CPUFEAT_FPU		CPUFEAT(CPUID_W_1_EDX, 0)
#define	CPUFEAT_VME		CPUFEAT(CPUID_W_1_EDX, 1)
#define	CPUFEAT_DE		CPUFEAT(CPUID_W_1_EDX, 2)
#define	CPUFEAT_PSE		CPUFEAT(CPUID_W_1_EDX, 3)
#define	CPUFEAT_TSC		CPUFEAT(CPUID_W_1_EDX, 4)
#define	CPUFEAT_MSR		CPUFEAT(CPUID_W_1_EDX, 5)
#define	CPUFEAT_PAE		CPUFEAT(CPUID_W_1_EDX, 6)
#define	CPUFEAT_MCE		CPUFEAT(CPUID_W_1_EDX, 7)
#define	CPUFEAT_CX8		CPUFEAT(CPUID_W_1_EDX, 8)
#define	CPUFEAT_APIC		CPUFEAT(CPUID_W_1_EDX, 9)
#define	CPUFEAT_SEP		CPUFEAT(CPUID_W_1_EDX, 11)
#define	CPUFEAT_MTRR		CPUFEAT(CPUID_W_1_EDX, 12)
#define	CPUFEAT_PGE		CPUFEAT(CPUID_W_1_EDX, 13)
#define	CPUFEAT_MCA		CPUFEAT(CPUID_W_1_EDX, 14)
#define	CPUFEAT_CMOV		CPUFEAT(CPUID_W_1_EDX, 15)
#define	CPUFEAT_PAT		CPUFEAT(CPUID_W_1_EDX, 16)
#define	CPUFEAT_PSE36		CPUFEAT(CPUID_W_1_EDX, 17)
#define	CPUFEAT_CLFSH		CPUFEAT(CPUID_W_1_EDX, 19)
#define	CPUFEAT_MMX		CPUFEAT(CPUID_W_1_EDX, 23)
#define	CPUFEAT_FXSR		CPUFEAT(CPUID_W_1_EDX, 24)
#define	CPUFEAT_SSE		CPUFEAT(CPUID_W_1_EDX, 25)
#define	CPUFEAT_SSE2		CPUFEAT(CPUID_W_1_EDX, 26)
#define	CPUFEAT_HTT		CPUFEAT(CPUID_W_1_EDX, 28)

#define	CPUFEAT_SSE3		CPUFEAT(CPUID_W_1_ECX, 0)
#define	CPUFEAT_PCLMUL		CPUFEAT(CPUID_W_1_ECX, 1)
#define	CPUFEAT_MONITOR		CPUFEAT(CPUID_W_1_ECX, 3)
#define	CPUFEAT_VMX		CPUFEAT(CPUID_W_1_ECX, 5)
#define	CPUFEAT_SSSE3		CPUFEAT(CPUID_W_1_ECX, 9)
#define	CPUFEAT_FMA		CPUFEAT(CPUID_W_1_ECX, 12)
#define	CPUFEAT_CX16		CPUFEAT(CPUID_W_1_ECX, 13)
#define	CPUFEAT_PCID		CPUFEAT(CPUID_W_1_ECX, 17)
#define	CPUFEAT_SSE41		CPUFEAT(CPUID_W_1_ECX, 19)
#define	CPUFEAT_SSE42		CPUFEAT(CPUID_W_1_ECX, 20)
#define	CPUFEAT_X2APIC		CPUFEAT(CPUID_W_1_ECX, 21)
#define	CPUFEAT_MOVBE		CPUFEAT(CPUID_W_1_ECX, 22)
#define	CPUFEAT_POPCNT		CPUFEAT(CPUID_W_1_ECX, 23)
#define	CPUFEAT_TSCDL		CPUFEAT(CPUID_W_1_ECX, 24)	/* deadline */
#define	CPUFEAT_AES		CPUFEAT(CPUID_W_1_ECX, 25)
#define	CPUFEAT_XSAVE		CPUFEAT(CPUID_W_1_ECX, 26)
#define	CPUFEAT_OSXSAVE		CPUFEAT(CPUID_W_1_ECX, 27)
#define	CPUFEAT_AVX		CPUFEAT(CPUID_W_1_ECX, 28)
#define	CPUFEAT_F16C		CPUFEAT(CPUID_W_1_ECX, 29)
#define	CPUFEAT_RDRAND		CPUFEAT(CPUID_W_1_ECX, 30)
#define	CPUFEAT_HV		CPUFEAT(CPUID_W_1_ECX, 31)	/* a guest */

#define	CPUFEAT_ARAT		CPUFEAT(CPUID_W_6_EAX, 2)	/* timer in C3 */

#define	CPUFEAT_FSGSBASE	CPUFEAT(CPUID_W_7_EBX, 0)
#define	CPUFEAT_BMI1		CPUFEAT(CPUID_W_7_EBX, 3)
#define	CPUFEAT_AVX2		CPUFEAT(CPUID_W_7_EBX, 5)
#define	CPUFEAT_SMEP		CPUFEAT(CPUID_W_7_EBX, 7)
#define	CPUFEAT_BMI2		CPUFEAT(CPUID_W_7_EBX, 8)
#define	CPUFEAT_ERMS		CPUFEAT(CPUID_W_7_EBX, 9)
#define	CPUFEAT_INVPCID		CPUFEAT(CPUID_W_7_EBX, 10)
#define	CPUFEAT_AVX512F		CPUFEAT(CPUID_W_7_EBX, 16)
#define	CPUFEAT_RDSEED		CPUFEAT(CPUID_W_7_EBX, 18)
#define	CPUFEAT_ADX		CPUFEAT(CPUID_W_7_EBX, 19)
#define	CPUFEAT_SMAP		CPUFEAT(CPUID_W_7_EBX, 20)
#define	CPUFEAT_CLFLUSHOPT	CPUFEAT(CPUID_W_7_EBX, 23)
#define	CPUFEAT_CLWB		CPUFEAT(CPUID_W_7_EBX, 24)
#define	CPUFEAT_SHA		CPUFEAT(CPUID_W_7_EBX, 29)

#define	CPUFEAT_UMIP		CPUFEAT(CPUID_W_7_ECX, 2)
#define	CPUFEAT_PKU		CPUFEAT(CPUID_W_7_ECX, 3)
#define	CPUFEAT_LA57		CPUFEAT(CPUID_W_7_ECX, 16)
#define	CPUFEAT_RDPID		CPUFEAT(CPUID_W_7_ECX, 22)

#define	CPUFEAT_FSRM		CPUFEAT(CPUID_W_7_EDX, 4)
#define	CPUFEAT_MD_CLEAR	CPUFEAT(CPUID_W_7_EDX, 10)
#define	CPUFEAT_IBT		CPUFEAT(CPUID_W_7_EDX, 20)
#define	CPUFEAT_IBRS		CPUFEAT(CPUID_W_7_EDX, 26)
#define	CPUFEAT_STIBP		CPUFEAT(CPUID_W_7_EDX, 27)
#define	CPUFEAT_ARCH_CAP	CPUFEAT(CPUID_W_7_EDX, 29)
#define	CPUFEAT_SSBD		CPUFEAT(CPUID_W_7_EDX, 31)

#define	CPUFEAT_XSAVEOPT	CPUFEAT(CPUID_W_D1_EAX, 0)
#define	CPUFEAT_XSAVEC		CPUFEAT(CPUID_W_D1_EAX, 1)
#define	CPUFEAT_XSAVES		CPUFEAT(CPUID_W_D1_EAX, 3)

#define	CPUFEAT_SYSCALL		CPUFEAT(CPUID_W_X1_EDX, 11)
#define	CPUFEAT_NX		CPUFEAT(CPUID_W_X1_EDX, 20)
#define	CPUFEAT_PAGE1GB		CPUFEAT(CPUID_W_X1_EDX, 26)
#define	CPUFEAT_RDTSCP		CPUFEAT(CPUID_W_X1_EDX, 27)
#define	CPUFEAT_LM		CPUFEAT(CPUID_W_X1_EDX, 29)

#define	CPUFEAT_LAHF		CPUFEAT(CPUID_W_X1_ECX, 0)
#define	CPUFEAT_LZCNT		CPUFEAT(CPUID_W_X1_ECX, 5)
#define	CPUFEAT_PREFETCHW	CPUFEAT(CPUID_W_X1_ECX, 8)

#define	CPUFEAT_INVTSC		CPUFEAT(CPUID_W_X7_EDX, 8)	/* fixed rate */

/*
 * The boot CPU's identity.  Filled by cpu_identify before anything else
 * runs and constant after; the APs are checked against it.
 */
struct cpu_ident {
	uint32_t	ci_feature[CPUID_NWORDS];
	uint64_t	ci_xcr0_supported;	/* leaf 0xD: XSAVE components */
	uint32_t	ci_max_leaf;
	uint32_t	ci_max_ext_leaf;
	uint32_t	ci_family;
	uint32_t	ci_model;
	uint32_t	ci_stepping;
	uint32_t	ci_xsave_max;		/* bytes, every component    */
	uint16_t	ci_clflush;		/* bytes a CLFLUSH covers    */
	uint8_t		ci_phys_bits;
	uint8_t		ci_virt_bits;
	char		ci_vendor[13];
	char		ci_hv_vendor[13];	/* "" on bare metal          */
	char		ci_brand[49];
};

extern struct cpu_ident	cpu_ident;	/* (c) after cpu_identify */

/*
 * Read the boot CPU's CPUID into cpu_ident.  First thing in kmain: needs
 * nothing, prints nothing.
 */
void		cpu_identify(void);

/*
 * Log what cpu_identify found, and panic, naming it, if the CPU lacks a
 * feature the kernel cannot run without.  Once there is a console.
 */
void		cpu_identify_print(void);

/*
 * On an application processor: read its own CPUID and panic if it lacks
 * a feature the boot CPU has and the kernel relies on, rather than let it
 * fault on the first use.
 */
void		cpu_identify_ap(void);

/*
 * The calling CPU's APIC id as CPUID reports it, before any APIC is up.
 * After cpu_identify.
 */
uint32_t	cpu_initial_apic_id(void);

/* "smap", or NULL for a feature with no name here. */
const char	*cpu_feature_name(unsigned int f);

static inline bool
cpu_has(unsigned int f)
{

	return ((cpu_ident.ci_feature[f / 32] & (1u << (f % 32))) != 0);
}

#endif /* !_MACHINE_CPUFEATURE_H_ */
