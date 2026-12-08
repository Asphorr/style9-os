/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _USER_TSD_H_
#define	_USER_TSD_H_

/*
 * The thread-specific data block of a Darwin program: an array of
 * pointer-sized slots behind the thread's GS base, so slot n is %gs:(n * 8).
 * That addressing is the platform's ABI -- compiled code reaches a slot
 * inline, not through a call -- and so are the first slots' meanings: slot 0
 * holds the block's own address, which is pthread_self(), and slot 1 errno.
 *
 * dyld makes the block and points the base at it, with the
 * machine-dependent call thread_fast_set_cthread_self, before any other
 * image runs; fork carries the base to the child, exec drops it.  The rest
 * of the slots are divided here between the two that use them: dyld takes
 * one per image for its __thread variables, libSystem hands out the others
 * as pthread keys.
 */
#define	TSD_SELF	0	/* the block's own address           */
#define	TSD_ERRNO	1	/* errno, an int                     */
				/* 2..15: Apple's own, unused here   */
#define	TSD_TLV_FIRST	16	/* dyld: an image's __thread block   */
#define	TSD_TLV_COUNT	16
#define	TSD_KEY_FIRST	32	/* libSystem: pthread_key_create     */
#define	TSD_SLOTS	512	/* one page                          */

/* thread_fast_set_cthread_self(base): class 3 (machine-dependent), call 3. */
#define	TSD_SYS_SET_BASE	0x3000003L

/* Slot `n' of the calling thread's block. */
static inline unsigned long
tsd_get(unsigned long n)
{
	unsigned long	v;

	__asm__ __volatile__("movq %%gs:(,%1,8), %0" : "=r"(v) : "r"(n));
	return (v);
}

static inline void
tsd_set(unsigned long n, unsigned long v)
{

	__asm__ __volatile__("movq %1, %%gs:(,%0,8)" : : "r"(n), "r"(v)
	    : "memory");
}

#endif /* !_USER_TSD_H_ */
