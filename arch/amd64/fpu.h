/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _AMD64_FPU_H_
#define	_AMD64_FPU_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The x87, SSE and AVX registers of ring 3.
 *
 * The kernel is built -mno-sse and never touches them; ring-3 code does,
 * and each thread's copy is saved and restored by thread_switch_asm on
 * every switch (eagerly: no #NM).  Where the CPU has XSAVE the kernel
 * enables, in XCR0, x87, SSE, AVX and, when all three parts are there,
 * AVX-512, and switches with XSAVE/XRSTOR in the standard format; without
 * it, FXSAVE/FXRSTOR and x87/SSE alone.  Before this, AVX was never turned
 * on: a VEX instruction raised #UD, and on a CPU where it would not have,
 * FXSAVE would have dropped the upper halves at every switch.
 *
 * A thread's area is fpu_area_size() bytes, 64-byte aligned, holding the
 * clean state until the thread runs: x87 and every vector register empty,
 * FCW 0x37F, MXCSR 0x1F80 (round to nearest, every SIMD exception masked).
 */

/* Boot CPU, after kmem and before the first thread: the choice above. */
void		fpu_init(void);

/*
 * CR0/CR4 and XCR0, which every CPU holds its own copy of: for an AP,
 * from cpu_state_init, before its first switch.
 */
void		fpu_init_cpu(void);

uint32_t	fpu_area_size(void);
uint64_t	fpu_xcr0(void);		/* 0: FXSAVE, no XSAVE */

/*
 * An area holding the clean state, and the allocation to free it by
 * (*memp); NULL when out of memory.
 */
void		*fpu_area_alloc(void **memp);
void		 fpu_area_free(void *mem);

/*
 * This CPU's registers, which are the calling thread's (the kernel uses
 * none), into an area or back.  fpu_restore trusts the area: one written
 * by fpu_save or fpu_area_alloc.
 */
void		 fpu_save(void *area);
void		 fpu_restore(const void *area);

/* The clean state into the registers: a new image starts with it. */
void		 fpu_reset(void);

/*
 * An area ring 3 supplied (a sigreturn frame), `len' bytes of it copied
 * over one from fpu_area_alloc.  Made safe to restore -- the bits that
 * would make FXRSTOR or XRSTOR fault in ring 0 cleared, components the
 * copy does not reach reset -- then restored.  False, and nothing
 * restored, if `len' cannot be a save of this format.
 */
bool		 fpu_restore_user(void *area, size_t len);

/*
 * Two kernel threads hold different register patterns across switches to
 * each other on one CPU; each must get its own back, and must have started
 * with the clean state.  Before the APs are released.
 */
void		 fpu_selftest(void);

#endif /* !_AMD64_FPU_H_ */
