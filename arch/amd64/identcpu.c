/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "cpufeature.h"
#include "cpuid.h"
#include "kprintf.h"
#include "panic.h"

struct cpu_ident	cpu_ident;

struct cpufeat_name {
	unsigned int	 cn_feat;
	const char	*cn_name;
};

/* In word and bit order, which is the order they are printed in. */
static const struct cpufeat_name	cpufeat_names[] = {
	{ CPUFEAT_FPU,		"fpu" },
	{ CPUFEAT_VME,		"vme" },
	{ CPUFEAT_DE,		"de" },
	{ CPUFEAT_PSE,		"pse" },
	{ CPUFEAT_TSC,		"tsc" },
	{ CPUFEAT_MSR,		"msr" },
	{ CPUFEAT_PAE,		"pae" },
	{ CPUFEAT_MCE,		"mce" },
	{ CPUFEAT_CX8,		"cx8" },
	{ CPUFEAT_APIC,		"apic" },
	{ CPUFEAT_SEP,		"sep" },
	{ CPUFEAT_MTRR,		"mtrr" },
	{ CPUFEAT_PGE,		"pge" },
	{ CPUFEAT_MCA,		"mca" },
	{ CPUFEAT_CMOV,		"cmov" },
	{ CPUFEAT_PAT,		"pat" },
	{ CPUFEAT_PSE36,	"pse36" },
	{ CPUFEAT_CLFSH,	"clflush" },
	{ CPUFEAT_MMX,		"mmx" },
	{ CPUFEAT_FXSR,		"fxsr" },
	{ CPUFEAT_SSE,		"sse" },
	{ CPUFEAT_SSE2,		"sse2" },
	{ CPUFEAT_HTT,		"htt" },
	{ CPUFEAT_SSE3,		"sse3" },
	{ CPUFEAT_PCLMUL,	"pclmul" },
	{ CPUFEAT_MONITOR,	"monitor" },
	{ CPUFEAT_VMX,		"vmx" },
	{ CPUFEAT_SSSE3,	"ssse3" },
	{ CPUFEAT_FMA,		"fma" },
	{ CPUFEAT_CX16,		"cx16" },
	{ CPUFEAT_PCID,		"pcid" },
	{ CPUFEAT_SSE41,	"sse4.1" },
	{ CPUFEAT_SSE42,	"sse4.2" },
	{ CPUFEAT_X2APIC,	"x2apic" },
	{ CPUFEAT_MOVBE,	"movbe" },
	{ CPUFEAT_POPCNT,	"popcnt" },
	{ CPUFEAT_TSCDL,	"tsc-deadline" },
	{ CPUFEAT_AES,		"aes" },
	{ CPUFEAT_XSAVE,	"xsave" },
	{ CPUFEAT_OSXSAVE,	"osxsave" },
	{ CPUFEAT_AVX,		"avx" },
	{ CPUFEAT_F16C,		"f16c" },
	{ CPUFEAT_RDRAND,	"rdrand" },
	{ CPUFEAT_HV,		"hypervisor" },
	{ CPUFEAT_ARAT,		"arat" },
	{ CPUFEAT_FSGSBASE,	"fsgsbase" },
	{ CPUFEAT_BMI1,		"bmi1" },
	{ CPUFEAT_AVX2,		"avx2" },
	{ CPUFEAT_SMEP,		"smep" },
	{ CPUFEAT_BMI2,		"bmi2" },
	{ CPUFEAT_ERMS,		"erms" },
	{ CPUFEAT_INVPCID,	"invpcid" },
	{ CPUFEAT_AVX512F,	"avx512f" },
	{ CPUFEAT_RDSEED,	"rdseed" },
	{ CPUFEAT_ADX,		"adx" },
	{ CPUFEAT_SMAP,		"smap" },
	{ CPUFEAT_CLFLUSHOPT,	"clflushopt" },
	{ CPUFEAT_CLWB,		"clwb" },
	{ CPUFEAT_SHA,		"sha" },
	{ CPUFEAT_UMIP,		"umip" },
	{ CPUFEAT_PKU,		"pku" },
	{ CPUFEAT_LA57,		"la57" },
	{ CPUFEAT_RDPID,	"rdpid" },
	{ CPUFEAT_FSRM,		"fsrm" },
	{ CPUFEAT_MD_CLEAR,	"md-clear" },
	{ CPUFEAT_IBT,		"ibt" },
	{ CPUFEAT_IBRS,		"ibrs" },
	{ CPUFEAT_STIBP,	"stibp" },
	{ CPUFEAT_ARCH_CAP,	"arch-cap" },
	{ CPUFEAT_SSBD,		"ssbd" },
	{ CPUFEAT_XSAVEOPT,	"xsaveopt" },
	{ CPUFEAT_XSAVEC,	"xsavec" },
	{ CPUFEAT_XSAVES,	"xsaves" },
	{ CPUFEAT_SYSCALL,	"syscall" },
	{ CPUFEAT_NX,		"nx" },
	{ CPUFEAT_PAGE1GB,	"page1gb" },
	{ CPUFEAT_RDTSCP,	"rdtscp" },
	{ CPUFEAT_LM,		"lm" },
	{ CPUFEAT_LAHF,		"lahf" },
	{ CPUFEAT_LZCNT,	"lzcnt" },
	{ CPUFEAT_PREFETCHW,	"prefetchw" },
	{ CPUFEAT_INVTSC,	"invtsc" },
};

/*
 * What the kernel cannot run without.  Long mode and NX are checked again
 * here although boot.S already refused a CPU without them: this list is
 * the one place that says what the kernel needs.
 */
static const unsigned int	cpufeat_required[] = {
	CPUFEAT_FPU,		/* FNINIT in fpu_init                    */
	CPUFEAT_TSC,		/* every real-time wait                  */
	CPUFEAT_MSR,
	CPUFEAT_PAE,
	CPUFEAT_CX8,
	CPUFEAT_CMOV,		/* emitted by the compiler               */
	CPUFEAT_FXSR,		/* thread FPU state                      */
	CPUFEAT_SSE,
	CPUFEAT_SSE2,		/* the x86_64 ABI's baseline, ring 3     */
	CPUFEAT_SYSCALL,
	CPUFEAT_NX,		/* EFER.NXE, set in boot.S               */
	CPUFEAT_LM,
};

/*
 * What an AP must share with the boot CPU, where the boot CPU has it: the
 * required set, and what the kernel turns on when it is there.  An AP
 * short of one would fault on its first use, or worse, run without it.
 */
static const unsigned int	cpufeat_ap_match[] = {
	CPUFEAT_APIC,
	CPUFEAT_PGE,
	CPUFEAT_MCE,
	CPUFEAT_MCA,
	CPUFEAT_PCID,
	CPUFEAT_X2APIC,
	CPUFEAT_TSCDL,
	CPUFEAT_FSGSBASE,
	CPUFEAT_SMEP,
	CPUFEAT_SMAP,
	CPUFEAT_UMIP,
	CPUFEAT_XSAVE,
	CPUFEAT_AVX,
	CPUFEAT_AVX512F,
};

#define	NELEM(a)	(sizeof(a) / sizeof((a)[0]))

static void	cpu_read_words(uint32_t *w, uint32_t max_leaf,
		    uint32_t max_ext_leaf);
static void	cpu_put_reg(char *dst, uint32_t v);

/* A register's four bytes as characters, the order CPUID strings use. */
static void
cpu_put_reg(char *dst, uint32_t v)
{
	unsigned int	i;

	for (i = 0; i < 4; i++)
		dst[i] = (char)((v >> (8 * i)) & 0xFF);
}

/* The feature words of the calling CPU. */
static void
cpu_read_words(uint32_t *w, uint32_t max_leaf, uint32_t max_ext_leaf)
{
	uint32_t	eax;
	uint32_t	ebx;
	uint32_t	ecx;
	uint32_t	edx;
	unsigned int	i;

	for (i = 0; i < CPUID_NWORDS; i++)
		w[i] = 0;

	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	w[CPUID_W_1_EDX] = edx;
	w[CPUID_W_1_ECX] = ecx;
	if (max_leaf >= 6) {
		cpuid_count(6, 0, &eax, &ebx, &ecx, &edx);
		w[CPUID_W_6_EAX] = eax;
	}
	if (max_leaf >= 7) {
		cpuid_count(7, 0, &eax, &ebx, &ecx, &edx);
		w[CPUID_W_7_EBX] = ebx;
		w[CPUID_W_7_ECX] = ecx;
		w[CPUID_W_7_EDX] = edx;
	}
	if (max_leaf >= 0xD) {
		cpuid_count(0xD, 1, &eax, &ebx, &ecx, &edx);
		w[CPUID_W_D1_EAX] = eax;
	}
	if (max_ext_leaf >= 0x80000001) {
		cpuid_count(0x80000001, 0, &eax, &ebx, &ecx, &edx);
		w[CPUID_W_X1_EDX] = edx;
		w[CPUID_W_X1_ECX] = ecx;
	}
	if (max_ext_leaf >= 0x80000007) {
		cpuid_count(0x80000007, 0, &eax, &ebx, &ecx, &edx);
		w[CPUID_W_X7_EDX] = edx;
	}
}

void
cpu_identify(void)
{
	struct cpu_ident	*ci;
	uint32_t		 base_family;
	uint32_t		 eax;
	uint32_t		 ebx;
	uint32_t		 ecx;
	uint32_t		 edx;
	unsigned int		 i;
	unsigned int		 j;

	ci = &cpu_ident;

	cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
	ci->ci_max_leaf = eax;
	cpu_put_reg(&ci->ci_vendor[0], ebx);
	cpu_put_reg(&ci->ci_vendor[4], edx);
	cpu_put_reg(&ci->ci_vendor[8], ecx);
	ci->ci_vendor[12] = '\0';

	cpuid_count(0x80000000, 0, &eax, &ebx, &ecx, &edx);
	ci->ci_max_ext_leaf = eax >= 0x80000000 ? eax : 0;

	cpu_read_words(ci->ci_feature, ci->ci_max_leaf, ci->ci_max_ext_leaf);

	/*
	 * Family and model: the extended fields count only where the base
	 * ones say to (SDM 2A, CPUID leaf 1).
	 */
	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	base_family    = (eax >> 8) & 0xF;
	ci->ci_stepping = eax & 0xF;
	ci->ci_model    = (eax >> 4) & 0xF;
	ci->ci_family   = base_family;
	if (base_family == 0xF)
		ci->ci_family += (eax >> 20) & 0xFF;
	if (base_family == 0x6 || base_family == 0xF)
		ci->ci_model |= ((eax >> 16) & 0xF) << 4;
	ci->ci_clflush = (uint16_t)(((ebx >> 8) & 0xFF) * 8);

	ci->ci_phys_bits = 36;		/* the SDM's assumption, PAE */
	ci->ci_virt_bits = 48;
	if (ci->ci_max_ext_leaf >= 0x80000008) {
		cpuid_count(0x80000008, 0, &eax, &ebx, &ecx, &edx);
		ci->ci_phys_bits = (uint8_t)(eax & 0xFF);
		ci->ci_virt_bits = (uint8_t)((eax >> 8) & 0xFF);
	}

	ci->ci_brand[0] = '\0';
	if (ci->ci_max_ext_leaf >= 0x80000004) {
		for (i = 0; i < 3; i++) {
			cpuid_count(0x80000002 + i, 0, &eax, &ebx, &ecx, &edx);
			cpu_put_reg(&ci->ci_brand[i * 16 + 0], eax);
			cpu_put_reg(&ci->ci_brand[i * 16 + 4], ebx);
			cpu_put_reg(&ci->ci_brand[i * 16 + 8], ecx);
			cpu_put_reg(&ci->ci_brand[i * 16 + 12], edx);
		}
		ci->ci_brand[48] = '\0';
		/* Intel pads the string on the left. */
		for (i = 0; ci->ci_brand[i] == ' '; i++)
			continue;
		for (j = 0; ci->ci_brand[i + j] != '\0'; j++)
			ci->ci_brand[j] = ci->ci_brand[i + j];
		ci->ci_brand[j] = '\0';
	}

	ci->ci_xcr0_supported = 0;
	ci->ci_xsave_max      = 0;
	if (ci->ci_max_leaf >= 0xD && cpu_has(CPUFEAT_XSAVE)) {
		cpuid_count(0xD, 0, &eax, &ebx, &ecx, &edx);
		ci->ci_xcr0_supported = ((uint64_t)edx << 32) | eax;
		ci->ci_xsave_max      = ecx;
	}

	ci->ci_hv_vendor[0] = '\0';
	if (cpu_has(CPUFEAT_HV)) {
		cpuid_count(0x40000000, 0, &eax, &ebx, &ecx, &edx);
		cpu_put_reg(&ci->ci_hv_vendor[0], ebx);
		cpu_put_reg(&ci->ci_hv_vendor[4], ecx);
		cpu_put_reg(&ci->ci_hv_vendor[8], edx);
		ci->ci_hv_vendor[12] = '\0';
	}
}

uint32_t
cpu_initial_apic_id(void)
{
	uint32_t	eax;
	uint32_t	ebx;
	uint32_t	ecx;
	uint32_t	edx;

	/*
	 * Leaf 0xB has all 32 bits of it, leaf 1 the low eight; a leaf 0xB
	 * that is not implemented answers zero in EBX.
	 */
	if (cpu_ident.ci_max_leaf >= 0xB) {
		cpuid_count(0xB, 0, &eax, &ebx, &ecx, &edx);
		if (ebx != 0)
			return (edx);
	}
	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	return (CPUID_1_EBX_APICID(ebx));
}

const char *
cpu_feature_name(unsigned int f)
{
	size_t	i;

	for (i = 0; i < NELEM(cpufeat_names); i++)
		if (cpufeat_names[i].cn_feat == f)
			return (cpufeat_names[i].cn_name);
	return (NULL);
}

void
cpu_identify_print(void)
{
	const struct cpu_ident	*ci;
	const char		*name;
	size_t			 i;
	unsigned int		 col;
	unsigned int		 len;

	ci = &cpu_ident;
	kprintf("cpu: %s \"%s\", family %u model %u stepping %u\n",
	    ci->ci_vendor, ci->ci_brand[0] != '\0' ? ci->ci_brand : "?",
	    (unsigned int)ci->ci_family, (unsigned int)ci->ci_model,
	    (unsigned int)ci->ci_stepping);
	kprintf("cpu: %u-bit physical, %u-bit virtual addresses; %u-byte "
	    "cache lines%s%s%s\n", (unsigned int)ci->ci_phys_bits,
	    (unsigned int)ci->ci_virt_bits, (unsigned int)ci->ci_clflush,
	    ci->ci_hv_vendor[0] != '\0' ? "; a guest of \"" : "",
	    ci->ci_hv_vendor, ci->ci_hv_vendor[0] != '\0' ? "\"" : "");

	/* The names, wrapped under the first. */
	kprintf("cpu: features");
	col = 13;
	for (i = 0; i < NELEM(cpufeat_names); i++) {
		if (!cpu_has(cpufeat_names[i].cn_feat))
			continue;
		name = cpufeat_names[i].cn_name;
		for (len = 0; name[len] != '\0'; len++)
			continue;
		if (col + 1 + len > 78) {
			kprintf("\n             ");
			col = 13;
		}
		kprintf(" %s", name);
		col += 1 + len;
	}
	kprintf("\n");

	if (ci->ci_xcr0_supported != 0)
		kprintf("cpu: xsave components 0x%llx, %u bytes for all\n",
		    (unsigned long long)ci->ci_xcr0_supported,
		    (unsigned int)ci->ci_xsave_max);

	for (i = 0; i < NELEM(cpufeat_required); i++) {
		if (!cpu_has(cpufeat_required[i]))
			panic("cpu: this processor has no %s, which the kernel "
			    "needs", cpu_feature_name(cpufeat_required[i]));
	}
}

void
cpu_identify_ap(void)
{
	uint32_t	w[CPUID_NWORDS];
	unsigned int	f;
	size_t		i;

	cpu_read_words(w, cpu_ident.ci_max_leaf, cpu_ident.ci_max_ext_leaf);
	for (i = 0; i < NELEM(cpufeat_required) + NELEM(cpufeat_ap_match);
	    i++) {
		f = i < NELEM(cpufeat_required) ? cpufeat_required[i] :
		    cpufeat_ap_match[i - NELEM(cpufeat_required)];
		if (!cpu_has(f))
			continue;
		if ((w[f / 32] & (1u << (f % 32))) == 0)
			panic("cpu %u: has no %s, which cpu 0 has and the "
			    "kernel uses", cpu_id(), cpu_feature_name(f));
	}
}
