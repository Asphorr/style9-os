/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_CPUSET_H_
#define	_MACHINE_CPUSET_H_

#include <stdbool.h>
#include <stdint.h>

#include "cpu.h"

/*
 * A set of CPUs by dense index (cp_id), sized from MAXCPU, so raising
 * MAXCPU past 64 changes nothing here.  The atomic forms are seq_cst: a
 * pmap's active set is one half of a store-fence-load pairing (pmap.c).
 */
#define	CPUSET_WORDS	((MAXCPU + 63) / 64)

typedef struct {
	uint64_t	cs_w[CPUSET_WORDS];
} cpuset_t;

static inline void
cpuset_zero(cpuset_t *s)
{
	unsigned int	i;

	for (i = 0; i < CPUSET_WORDS; i++)
		s->cs_w[i] = 0;
}

static inline void
cpuset_set(cpuset_t *s, unsigned int cpu)
{

	s->cs_w[cpu / 64] |= (uint64_t)1 << (cpu % 64);
}

static inline void
cpuset_clr(cpuset_t *s, unsigned int cpu)
{

	s->cs_w[cpu / 64] &= ~((uint64_t)1 << (cpu % 64));
}

static inline bool
cpuset_isset(const cpuset_t *s, unsigned int cpu)
{

	return ((s->cs_w[cpu / 64] >> (cpu % 64)) & 1) != 0;
}

static inline bool
cpuset_empty(const cpuset_t *s)
{
	unsigned int	i;

	for (i = 0; i < CPUSET_WORDS; i++)
		if (s->cs_w[i] != 0)
			return (false);
	return (true);
}

static inline void
cpuset_atomic_set(cpuset_t *s, unsigned int cpu)
{

	__atomic_fetch_or(&s->cs_w[cpu / 64], (uint64_t)1 << (cpu % 64),
	    __ATOMIC_SEQ_CST);
}

static inline void
cpuset_atomic_clr(cpuset_t *s, unsigned int cpu)
{

	__atomic_fetch_and(&s->cs_w[cpu / 64], ~((uint64_t)1 << (cpu % 64)),
	    __ATOMIC_SEQ_CST);
}

/* A snapshot, word by word: each word is current, the whole is not. */
static inline void
cpuset_atomic_load(cpuset_t *dst, const cpuset_t *src)
{
	unsigned int	i;

	for (i = 0; i < CPUSET_WORDS; i++)
		dst->cs_w[i] = __atomic_load_n(&src->cs_w[i], __ATOMIC_SEQ_CST);
}

#endif /* !_MACHINE_CPUSET_H_ */
