/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stddef.h>
#include <stdint.h>

#include "cpufunc.h"
#include "fpu.h"
#include "kprintf.h"
#include "panic.h"
#include "specialreg.h"

/*
 * Clean FXSAVE image captured once by fpu_init: x87 in its post-FNINIT state
 * with the default MXCSR (round-nearest, all SIMD exceptions masked).  Copied
 * into every new thread's FXSAVE area so the first FXRSTOR loads a sane state.
 * 16-byte aligned because FXSAVE writes it.
 */
static uint8_t	fpu_template[FPU_XSAVE_AREA_SIZE] __attribute__((aligned(16)));

/*
 * The per-CPU half: control-register bits every CPU has its own copy of,
 * wrong out of reset.  An AP with OSFXSR clear #UDs at the FXRSTOR of its
 * first context switch.
 */
void
fpu_init_cpu(void)
{

	/* Run x87/SSE, do not emulate it; eager, so never trap #NM. */
	load_cr0((rcr0() & ~(CR0_EM | CR0_TS)) | CR0_MP);
	load_cr4(rcr4() | CR4_OSFXSR | CR4_OSXMMEXCPT);
}

void
fpu_init(void)
{
	uint32_t	mxcsr;

	fpu_init_cpu();

	/*
	 * Known baseline, then snapshot it as the template.  FNINIT resets
	 * x87 control/status; 0x1F80 is the reset MXCSR (round-nearest, all
	 * SIMD exceptions masked), so ring-3 SSE never trips a stray #XM.
	 */
	__asm __volatile("fninit");
	mxcsr = 0x1F80;
	__asm __volatile("ldmxcsr %0" : : "m"(mxcsr));
	__asm __volatile("fxsave (%0)" : : "r"(fpu_template) : "memory");

	kprintf("fpu: SSE enabled for ring 3 (CR4.OSFXSR|OSXMMEXCPT), "
	    "FXSAVE template captured\n");
}

void
fpu_clean_state(void *area)
{
	const uint8_t	*src;
	uint8_t		*dst;
	size_t		 i;

	KASSERT(((uintptr_t)area & 15) == 0,
	    "fpu_clean_state: FXSAVE area not 16-byte aligned");

	src = fpu_template;
	dst = (uint8_t *)area;
	for (i = 0; i < FPU_XSAVE_AREA_SIZE; i++)
		dst[i] = src[i];
}
