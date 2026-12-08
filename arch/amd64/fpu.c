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
#include "cpufunc.h"
#include "cpuid.h"
#include "fpu.h"
#include "kmem.h"
#include "kprintf.h"
#include "panic.h"
#include "sched.h"
#include "specialreg.h"
#include "task.h"
#include "thread.h"

/* The legacy region, FXSAVE's whole area and XSAVE's first 512 bytes. */
#define	FX_FCW			0	/* u16 */
#define	FX_MXCSR		24	/* u32 */
#define	FX_MXCSR_MASK		28	/* u32 */
#define	FX_SIZE			512

/* The XSAVE header, after it. */
#define	XS_XSTATE_BV		512	/* u64: which components hold data */
#define	XS_XCOMP_BV		520	/* u64: 0 in the standard format   */
#define	XS_HDR_END		576	/* bytes 528..575 reserved, zero   */

#define	FCW_CLEAN		0x037F
#define	MXCSR_CLEAN		0x1F80
#define	MXCSR_MASK_DEFAULT	0xFFBF	/* when FXSAVE reports none */

#define	XCR0_AVX512		(XCR0_OPMASK | XCR0_ZMM_HI256 | XCR0_HI16_ZMM)

/* switch.S picks XSAVE or FXSAVE by this; (c) after fpu_init. */
uint8_t			fpu_use_xsave;

static uint64_t		fpu_xcr0_on;		/* (c) 0 without XSAVE    */
static uint32_t		fpu_size;		/* (c) bytes, 64-multiple */
static uint32_t		fpu_mxcsr_mask;		/* (c)                    */
static uint8_t		*fpu_template;		/* (c) the clean state    */

/* Where each component above SSE sits in a standard-format area. */
static uint32_t		fpu_comp_off[64];	/* (c) */
static uint32_t		fpu_comp_size[64];	/* (c) */

static inline uint32_t *
fx_u32(void *area, unsigned int off)
{

	return ((uint32_t *)(void *)((uint8_t *)area + off));
}

static inline uint64_t *
fx_u64(void *area, unsigned int off)
{

	return ((uint64_t *)(void *)((uint8_t *)area + off));
}

void
fpu_init_cpu(void)
{
	uint32_t	a, b, c, d;
	uint64_t	have;

	/* Run x87/SSE, do not emulate it; eager, so never trap #NM. */
	load_cr0((rcr0() & ~(CR0_EM | CR0_TS)) | CR0_MP);
	load_cr4(rcr4() | CR4_OSFXSR | CR4_OSXMMEXCPT);
	if (fpu_xcr0_on == 0)
		return;

	/* The AP match list says XSAVE; the components are checked here. */
	cpuid_count(0xD, 0, &a, &b, &c, &d);
	have = ((uint64_t)d << 32) | a;
	if ((have & fpu_xcr0_on) != fpu_xcr0_on)
		panic("fpu: cpu %u lacks xsave components 0x%llx the boot cpu "
		    "has", cpu_id(),
		    (unsigned long long)(fpu_xcr0_on & ~have));
	load_cr4(rcr4() | CR4_OSXSAVE);
	load_xcr(0, fpu_xcr0_on);
}

void
fpu_init(void)
{
	uint8_t		fx[FX_SIZE] __attribute__((aligned(16)));
	uint64_t	sup;
	uint64_t	want;
	uint32_t	a, b, c, d;
	unsigned int	i;
	void		*mem;

	sup  = cpu_ident.ci_xcr0_supported;
	want = 0;
	if (cpu_has(CPUFEAT_XSAVE) &&
	    (sup & (XCR0_X87 | XCR0_SSE)) == (XCR0_X87 | XCR0_SSE)) {
		want = XCR0_X87 | XCR0_SSE;
		if (cpu_has(CPUFEAT_AVX) && (sup & XCR0_YMM) != 0)
			want |= XCR0_YMM;
		if ((want & XCR0_YMM) != 0 && cpu_has(CPUFEAT_AVX512F) &&
		    (sup & XCR0_AVX512) == XCR0_AVX512)
			want |= XCR0_AVX512;
	}
	fpu_xcr0_on   = want;
	fpu_use_xsave = want != 0;
	fpu_init_cpu();

	fpu_size = FX_SIZE;
	if (fpu_use_xsave) {
		/* EBX: the size for what XCR0 now enables. */
		cpuid_count(0xD, 0, &a, &b, &c, &d);
		fpu_size = b;
		for (i = 2; i < 63; i++) {
			if ((want & ((uint64_t)1 << i)) == 0)
				continue;
			cpuid_count(0xD, i, &a, &b, &c, &d);
			fpu_comp_size[i] = a;
			fpu_comp_off[i]  = b;
		}
	}
	fpu_size = (fpu_size + 63) & ~(uint32_t)63;

	/* The MXCSR bits this CPU accepts; FXRSTOR #GPs on any other. */
	for (i = 0; i < FX_SIZE; i++)
		fx[i] = 0;
	__asm __volatile("fxsave64 (%0)" : : "r" (fx) : "memory");
	fpu_mxcsr_mask = *fx_u32(fx, FX_MXCSR_MASK);
	if (fpu_mxcsr_mask == 0)
		fpu_mxcsr_mask = MXCSR_MASK_DEFAULT;

	/*
	 * Written, not captured: an FXSAVE here would hand every thread
	 * whatever the firmware left in the XMM registers.  x87 and SSE are
	 * marked present so both readings of XRSTOR's MXCSR rule load it;
	 * everything above them starts in its initial (zero) state.
	 */
	fpu_template = fpu_area_alloc(&mem);
	if (fpu_template == NULL)
		panic("fpu: no memory for the clean state");
	*(uint16_t *)(void *)(fpu_template + FX_FCW) = FCW_CLEAN;
	*fx_u32(fpu_template, FX_MXCSR)      = MXCSR_CLEAN;
	*fx_u32(fpu_template, FX_MXCSR_MASK) = fpu_mxcsr_mask;
	if (fpu_use_xsave)
		*fx_u64(fpu_template, XS_XSTATE_BV) = XCR0_X87 | XCR0_SSE;
	fpu_reset();

	if (fpu_use_xsave)
		kprintf("fpu: XSAVE, components x87 sse%s%s (xcr0 0x%llx), "
		    "%u bytes a thread\n",
		    (want & XCR0_YMM) != 0 ? " avx" : "",
		    (want & XCR0_AVX512) != 0 ? " avx-512" : "",
		    (unsigned long long)want, fpu_size);
	else
		kprintf("fpu: FXSAVE (no XSAVE here: x87 and SSE only), %u "
		    "bytes a thread\n", fpu_size);
}

uint32_t
fpu_area_size(void)
{

	return (fpu_size);
}

uint64_t
fpu_xcr0(void)
{

	return (fpu_xcr0_on);
}

/*
 * kmalloc aligns to 16; XSAVE wants 64, so 63 spare bytes and the area at
 * the first 64-byte boundary.  Before the template exists (fpu_init making
 * it) the area is zeroed instead.
 */
void *
fpu_area_alloc(void **memp)
{
	uint8_t		*mem;
	uint8_t		*area;
	uint32_t	 i;

	*memp = NULL;
	mem = kmalloc(fpu_size + 63);
	if (mem == NULL)
		return (NULL);
	area = (uint8_t *)(((uintptr_t)mem + 63) & ~(uintptr_t)63);
	for (i = 0; i < fpu_size; i++)
		area[i] = fpu_template != NULL ? fpu_template[i] : 0;
	*memp = mem;
	return (area);
}

void
fpu_area_free(void *mem)
{

	if (mem != NULL)
		kfree(mem);
}

void
fpu_save(void *area)
{

	if (fpu_use_xsave)
		__asm __volatile("xsave64 (%0)"
		    : : "r" (area), "a" (0xFFFFFFFFu), "d" (0xFFFFFFFFu)
		    : "memory");
	else
		__asm __volatile("fxsave64 (%0)" : : "r" (area) : "memory");
}

void
fpu_restore(const void *area)
{

	if (fpu_use_xsave)
		__asm __volatile("xrstor64 (%0)"
		    : : "r" (area), "a" (0xFFFFFFFFu), "d" (0xFFFFFFFFu)
		    : "memory");
	else
		__asm __volatile("fxrstor64 (%0)" : : "r" (area) : "memory");
}

void
fpu_reset(void)
{

	fpu_restore(fpu_template);
}

/*
 * What a forged area could do: FXRSTOR and XRSTOR #GP on a reserved MXCSR
 * bit, and XRSTOR on a component bit XCR0 lacks, a compacted-format bit or
 * any reserved header byte -- in ring 0, in the middle of a sigreturn.
 */
bool
fpu_restore_user(void *area, size_t len)
{
	uint64_t	bv;
	unsigned int	i;

	if (len > fpu_size || len < (fpu_use_xsave ? XS_HDR_END : FX_SIZE))
		return (false);

	*fx_u32(area, FX_MXCSR) &= fpu_mxcsr_mask;
	if (fpu_use_xsave) {
		bv = *fx_u64(area, XS_XSTATE_BV) & fpu_xcr0_on;
		for (i = 2; i < 63; i++) {
			if ((bv & ((uint64_t)1 << i)) != 0 &&
			    fpu_comp_off[i] + fpu_comp_size[i] > len)
				bv &= ~((uint64_t)1 << i);
		}
		*fx_u64(area, XS_XSTATE_BV) = bv;
		for (i = XS_XCOMP_BV; i < XS_HDR_END; i++)
			((uint8_t *)area)[i] = 0;
	}
	fpu_restore(area);
	return (true);
}

/* ---- selftest ---------------------------------------------------------- */

#define	FPU_TEST_YIELDS		50
#define	FPU_TEST_REGS		16
#define	FPU_TEST_REGBYTES	32	/* a ymm; xmm uses the first 16 */

struct fpu_probe {
	uint8_t		fp_seed;
	volatile int	fp_done;
	int		fp_dirty_start;	/* registers not clean at the start */
	int		fp_lost;	/* registers changed across switches */
	uint32_t	fp_mxcsr;
};

static void
fpu_regs_load(const uint8_t *src, bool ymm)
{

	if (ymm)
		__asm __volatile(
		    "vmovdqu   0(%0), %%ymm0\n\t"  "vmovdqu  32(%0), %%ymm1\n\t"
		    "vmovdqu  64(%0), %%ymm2\n\t"  "vmovdqu  96(%0), %%ymm3\n\t"
		    "vmovdqu 128(%0), %%ymm4\n\t"  "vmovdqu 160(%0), %%ymm5\n\t"
		    "vmovdqu 192(%0), %%ymm6\n\t"  "vmovdqu 224(%0), %%ymm7\n\t"
		    "vmovdqu 256(%0), %%ymm8\n\t"  "vmovdqu 288(%0), %%ymm9\n\t"
		    "vmovdqu 320(%0), %%ymm10\n\t" "vmovdqu 352(%0), %%ymm11\n\t"
		    "vmovdqu 384(%0), %%ymm12\n\t" "vmovdqu 416(%0), %%ymm13\n\t"
		    "vmovdqu 448(%0), %%ymm14\n\t" "vmovdqu 480(%0), %%ymm15"
		    : : "r" (src) : "memory");
	else
		__asm __volatile(
		    "movdqu   0(%0), %%xmm0\n\t"  "movdqu  32(%0), %%xmm1\n\t"
		    "movdqu  64(%0), %%xmm2\n\t"  "movdqu  96(%0), %%xmm3\n\t"
		    "movdqu 128(%0), %%xmm4\n\t"  "movdqu 160(%0), %%xmm5\n\t"
		    "movdqu 192(%0), %%xmm6\n\t"  "movdqu 224(%0), %%xmm7\n\t"
		    "movdqu 256(%0), %%xmm8\n\t"  "movdqu 288(%0), %%xmm9\n\t"
		    "movdqu 320(%0), %%xmm10\n\t" "movdqu 352(%0), %%xmm11\n\t"
		    "movdqu 384(%0), %%xmm12\n\t" "movdqu 416(%0), %%xmm13\n\t"
		    "movdqu 448(%0), %%xmm14\n\t" "movdqu 480(%0), %%xmm15"
		    : : "r" (src) : "memory");
}

static void
fpu_regs_store(uint8_t *dst, bool ymm)
{

	if (ymm)
		__asm __volatile(
		    "vmovdqu %%ymm0,    0(%0)\n\t" "vmovdqu %%ymm1,   32(%0)\n\t"
		    "vmovdqu %%ymm2,   64(%0)\n\t" "vmovdqu %%ymm3,   96(%0)\n\t"
		    "vmovdqu %%ymm4,  128(%0)\n\t" "vmovdqu %%ymm5,  160(%0)\n\t"
		    "vmovdqu %%ymm6,  192(%0)\n\t" "vmovdqu %%ymm7,  224(%0)\n\t"
		    "vmovdqu %%ymm8,  256(%0)\n\t" "vmovdqu %%ymm9,  288(%0)\n\t"
		    "vmovdqu %%ymm10, 320(%0)\n\t" "vmovdqu %%ymm11, 352(%0)\n\t"
		    "vmovdqu %%ymm12, 384(%0)\n\t" "vmovdqu %%ymm13, 416(%0)\n\t"
		    "vmovdqu %%ymm14, 448(%0)\n\t" "vmovdqu %%ymm15, 480(%0)"
		    : : "r" (dst) : "memory");
	else
		__asm __volatile(
		    "movdqu %%xmm0,    0(%0)\n\t" "movdqu %%xmm1,   32(%0)\n\t"
		    "movdqu %%xmm2,   64(%0)\n\t" "movdqu %%xmm3,   96(%0)\n\t"
		    "movdqu %%xmm4,  128(%0)\n\t" "movdqu %%xmm5,  160(%0)\n\t"
		    "movdqu %%xmm6,  192(%0)\n\t" "movdqu %%xmm7,  224(%0)\n\t"
		    "movdqu %%xmm8,  256(%0)\n\t" "movdqu %%xmm9,  288(%0)\n\t"
		    "movdqu %%xmm10, 320(%0)\n\t" "movdqu %%xmm11, 352(%0)\n\t"
		    "movdqu %%xmm12, 384(%0)\n\t" "movdqu %%xmm13, 416(%0)\n\t"
		    "movdqu %%xmm14, 448(%0)\n\t" "movdqu %%xmm15, 480(%0)"
		    : : "r" (dst) : "memory");
}

/*
 * A kernel thread using vector registers: only here, and only because the
 * switch is what is being tested.  Nothing between the load and the store
 * is compiled to touch them (-mno-sse).
 */
static void
fpu_probe_thread(void *arg)
{
	struct fpu_probe	*p;
	uint8_t			 in[FPU_TEST_REGS * FPU_TEST_REGBYTES];
	uint8_t			 out[FPU_TEST_REGS * FPU_TEST_REGBYTES];
	unsigned int		 i, n, width;
	bool			 ymm;

	p     = arg;
	ymm   = (fpu_xcr0_on & XCR0_YMM) != 0;
	width = ymm ? 32 : 16;

	__asm __volatile("stmxcsr %0" : "=m" (p->fp_mxcsr));
	for (i = 0; i < sizeof(out); i++)
		out[i] = 0xEE;
	fpu_regs_store(out, ymm);
	for (n = 0; n < FPU_TEST_REGS; n++)
		for (i = 0; i < width; i++)
			if (out[n * FPU_TEST_REGBYTES + i] != 0)
				p->fp_dirty_start++;

	for (i = 0; i < sizeof(in); i++)
		in[i] = (uint8_t)(p->fp_seed ^ (i * 7));
	fpu_regs_load(in, ymm);
	for (n = 0; n < FPU_TEST_YIELDS; n++)
		(void)thread_yield();
	fpu_regs_store(out, ymm);

	for (n = 0; n < FPU_TEST_REGS; n++)
		for (i = 0; i < width; i++)
			if (out[n * FPU_TEST_REGBYTES + i] !=
			    in[n * FPU_TEST_REGBYTES + i])
				p->fp_lost++;
	__atomic_store_n(&p->fp_done, 1, __ATOMIC_RELEASE);
	thread_exit();
}

void
fpu_selftest(void)
{
	struct fpu_probe	 p[2];
	struct thread		*th[2];
	const char		*regs;
	unsigned int		 i;

	regs = (fpu_xcr0_on & XCR0_YMM) != 0 ? "ymm0-15" : "xmm0-15";
	for (i = 0; i < 2; i++) {
		p[i].fp_seed        = i == 0 ? 0x3C : 0xA5;
		p[i].fp_done        = 0;
		p[i].fp_dirty_start = 0;
		p[i].fp_lost        = 0;
		p[i].fp_mxcsr       = 0;
		th[i] = thread_create(kernel_task, fpu_probe_thread, &p[i],
		    "fpu-probe");
		if (th[i] == NULL) {
			kprintf("fpu-switch: FAIL no thread for the probe\n");
			return;
		}
	}
	thread_start(th[0]);
	thread_start(th[1]);
	while (__atomic_load_n(&p[0].fp_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&p[1].fp_done, __ATOMIC_ACQUIRE) == 0)
		sched_nap_ms(1);

	for (i = 0; i < 2; i++) {
		if (p[i].fp_dirty_start != 0 || p[i].fp_mxcsr != MXCSR_CLEAN) {
			kprintf("fpu-switch: FAIL thread %u began with %d dirty "
			    "byte(s), mxcsr 0x%x\n", i, p[i].fp_dirty_start,
			    p[i].fp_mxcsr);
			return;
		}
		if (p[i].fp_lost != 0) {
			kprintf("fpu-switch: FAIL thread %u lost %d byte(s) of "
			    "%s across its switches\n", i, p[i].fp_lost, regs);
			return;
		}
	}
	kprintf("fpu-switch: PASS two threads each kept their own %s across "
	    "%u switches to the other, and began clean (mxcsr 0x%x, "
	    "registers zero)\n", regs, (unsigned int)FPU_TEST_YIELDS * 2,
	    (unsigned int)MXCSR_CLEAN);
}
