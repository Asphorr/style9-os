/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * thread_switch_asm(uint64_t *old_rsp_save, uint64_t new_rsp,
 *     void *old_fpu, void *new_fpu)
 *
 *	rdi: address of the outgoing thread's th_rsp_save field
 *	rsi: incoming thread's saved rsp value (loaded into %rsp directly)
 *	rdx: outgoing thread's FPU area (th_fpu, 64-byte aligned)
 *	rcx: incoming thread's FPU area
 *
 * Saves RFLAGS and the SysV callee-saved set (rbp, rbx, r12-r15); the
 * caller has already given up the caller-saved ones.  After the 7 pushes
 * %rsp is stored into *rdi, and the single load of %rsi swaps stacks
 * atomically with respect to interrupts.
 *
 * The FPU/SIMD file is switched eagerly: saved to the outgoing area, the
 * incoming one restored on the new stack.  XSAVE/XRSTOR with every
 * component XCR0 enables (EDX:EAX all ones) when fpu_init chose it,
 * FXSAVE/FXRSTOR otherwise; the 64-bit forms, so the x87 pointers are
 * kept whole.  The kernel is -mno-sse, so the state is always a ring-3
 * thread's.  XSAVE wants EDX:EAX, so the areas move to r8/r9 first.
 *
 * A new thread's stack is pre-baked by thread_create: RFLAGS 0x202, six
 * zero quads, and a return RIP of thread_trampoline.
 */

	.section .text
	.code64
	.globl	thread_switch_asm
	.type	thread_switch_asm, @function
thread_switch_asm:
	movq	%rdx, %r8
	movq	%rcx, %r9
	movl	$-1, %eax
	movl	$-1, %edx
	cmpb	$0, fpu_use_xsave(%rip)
	je	1f
	xsave64	(%r8)
	jmp	2f
1:	fxsave64 (%r8)
2:	pushfq
	pushq	%rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, (%rdi)
	movq	%rsi, %rsp
	cmpb	$0, fpu_use_xsave(%rip)
	je	3f
	xrstor64 (%r9)
	jmp	4f
3:	fxrstor64 (%r9)
4:	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	popfq
	ret
	.size	thread_switch_asm, . - thread_switch_asm

	.section .note.GNU-stack, "", @progbits
