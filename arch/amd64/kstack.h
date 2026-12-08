/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_KSTACK_H_
#define	_MACHINE_KSTACK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Kernel stacks over unmapped guard space.
 *
 * An overflowing stack used to run into whatever the heap had put below
 * it.  Now it runs into a page that is not mapped: the push faults, the
 * #PF has nowhere to go either, and the #DF lands on its own stack (trap.h)
 * and names the stack -- kstack_explain.
 *
 * Dynamic stacks live in their own slots of PMAP_KSTACK_BASE: the stack at
 * the top of a 64 KiB slot, everything under it unmapped.  A freed stack
 * stays mapped in a small cache, since unmapping takes a shootdown.
 *
 * Static stacks (the boot stack, the IST stacks) keep a guard page in
 * front of them in .bss, and say so with KSTACK_GUARD; pmap_bootstrap
 * unmaps every one it finds in the set.
 */

#define	KSTACK_SLOT		(64 * 1024)
#define	KSTACK_MAX		(KSTACK_SLOT - 4096)	/* one guard at least */

/*
 * `size' bytes of stack (page multiple, at most KSTACK_MAX); returns the
 * lowest address, the top being base + size, or NULL when out of slots or
 * memory.  `what' and `tid' are what a guard hit will be reported as; what
 * must outlive the stack (a literal).
 */
void		*kstack_alloc(size_t size, const char *what, uint64_t tid);
void		 kstack_free(void *base, size_t size);

/*
 * If `va' is in a guard -- a slot's unmapped space or a static guard page
 * -- say whose, on the console, and return true.
 */
bool		 kstack_explain(uint64_t va);

/* A static guarded region: `count' units `stride' bytes apart. */
struct kstack_guard {
	void		*kg_first;	/* the first unit's guard page */
	size_t		 kg_count;
	size_t		 kg_stride;
	const char	*kg_what;
};

/*
 * The set holds pointers, as set_pci_drivers does: the compiler may align
 * a 32-byte object to 32 and leave holes a walk by element would read.
 */
#define	KSTACK_GUARD(name, first, count, stride, what)			\
	static const struct kstack_guard name =				\
	    { (first), (count), (stride), (what) };			\
	static const struct kstack_guard *const name##_entry		\
	    __attribute__((used, section("set_kstack_guards"))) = &name

extern const struct kstack_guard *const	__start_set_kstack_guards[];
extern const struct kstack_guard *const	__stop_set_kstack_guards[];

void		 kstack_stats(void);

#endif /* !_MACHINE_KSTACK_H_ */
