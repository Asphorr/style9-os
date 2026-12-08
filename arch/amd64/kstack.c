/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * Kernel stacks over unmapped guard space (kstack.h).
 *
 * A slot is KSTACK_SLOT bytes of PMAP_KSTACK_BASE; its stack is mapped at
 * the top and the rest never is, so an overflow of up to 60 KiB, a large
 * frame included, lands in a hole rather than a neighbour.  Slots are
 * taken next-fit.  A freed stack goes to a small cache still mapped:
 * reusing it costs nothing, while unmapping costs a shootdown to every CPU
 * (kernel mappings are global).  Past the cache, freed stacks wait, still
 * mapped and not reusable, until KSTACK_DRAIN of them can be unmapped under
 * one shootdown -- a burst of thread exits would otherwise send one each.
 *
 * The top of the 1 GiB window, past the last slot, is pmap's selftest's.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kprintf.h"
#include "kstack.h"
#include "panic.h"
#include "pmap.h"
#include "pmm.h"
#include "spinlock.h"

#define	KSTACK_SLOTS		4096	/* 256 MiB of address space */
#define	KSTACK_CACHE		16
#define	KSTACK_DRAIN		16	/* 64 pages: one pmap batch */

_Static_assert((uint64_t)KSTACK_SLOTS * KSTACK_SLOT <= PMAP_KSTACK_SIZE / 2,
    "kernel stack slots overrun their window");

enum kstack_state {
	KS_FREE = 0,
	KS_LIVE,		/* handed out                     */
	KS_CACHED,		/* freed, still mapped, reusable  */
	KS_DRAIN,		/* freed, mapped, awaiting unmap  */
	KS_BUSY			/* being mapped or unmapped       */
};

struct kstack_slot {
	const char	*ks_what;	/* what a guard hit reports */
	uint64_t	 ks_tid;
	uint32_t	 ks_pages;	/* mapped, at the top       */
	uint8_t		 ks_state;
};

static struct spinlock		ks_lock = SPINLOCK_INIT("kstack");
static struct kstack_slot	ks_slots[KSTACK_SLOTS];	/* (ks_lock) */
static unsigned int		ks_cache[KSTACK_CACHE];	/* (ks_lock) */
static unsigned int		ks_ncache;		/* (ks_lock) */
static unsigned int		ks_drain[KSTACK_DRAIN];	/* (ks_lock) */
static unsigned int		ks_ndrain;		/* (ks_lock) */
static uint64_t			ks_drains;		/* (ks_lock) */
static unsigned int		ks_next;		/* (ks_lock) */
static unsigned int		ks_live;		/* (ks_lock) */
static unsigned int		ks_peak;		/* (ks_lock) */
static uint64_t			ks_allocs;		/* (ks_lock) */
static uint64_t			ks_reused;		/* (ks_lock) */
static uint64_t			ks_unmapped;		/* (ks_lock) */

static uint64_t
slot_top(unsigned int i)
{

	return (PMAP_KSTACK_BASE + (uint64_t)(i + 1) * KSTACK_SLOT);
}

static void
slot_unmap(unsigned int i, uint32_t pages)
{
	uint64_t	top;

	top = slot_top(i);
	(void)pmap_remove_range(kernel_pmap, top - (uint64_t)pages * PAGE_SIZE,
	    top, PMAP_RELEASE);
}

void *
kstack_alloc(size_t size, const char *what, uint64_t tid)
{
	uint64_t	top;
	uint64_t	pa;
	uint32_t	pages;
	uint32_t	p;
	unsigned int	i;
	unsigned int	n;
	bool		cached;

	if (size == 0 || size % PAGE_SIZE != 0 || size > KSTACK_MAX)
		return (NULL);
	pages = (uint32_t)(size / PAGE_SIZE);

	spin_lock(&ks_lock);
	cached = false;
	i = KSTACK_SLOTS;
	for (n = 0; n < ks_ncache; n++) {
		if (ks_slots[ks_cache[n]].ks_pages == pages) {
			i = ks_cache[n];
			ks_cache[n] = ks_cache[--ks_ncache];
			cached = true;
			break;
		}
	}
	for (n = 0; !cached && n < KSTACK_SLOTS; n++) {
		if (ks_slots[(ks_next + n) % KSTACK_SLOTS].ks_state ==
		    KS_FREE) {
			i = (ks_next + n) % KSTACK_SLOTS;
			ks_next = (i + 1) % KSTACK_SLOTS;
			break;
		}
	}
	if (i == KSTACK_SLOTS) {
		spin_unlock(&ks_lock);
		return (NULL);
	}
	ks_slots[i].ks_state = cached ? KS_LIVE : KS_BUSY;
	ks_slots[i].ks_what  = what;
	ks_slots[i].ks_tid   = tid;
	ks_slots[i].ks_pages = pages;
	ks_allocs++;
	if (cached)
		ks_reused++;
	if (++ks_live > ks_peak)
		ks_peak = ks_live;
	spin_unlock(&ks_lock);

	top = slot_top(i);
	if (cached)
		return ((void *)(uintptr_t)(top - size));

	/* Fresh entries under an empty slot: nothing for any TLB to forget. */
	for (p = 0; p < pages; p++) {
		pa = pmm_alloc_page();
		if (pa == PA_INVALID ||
		    !pmap_kenter(top - (uint64_t)(p + 1) * PAGE_SIZE, pa,
		    VM_PROT_READ | VM_PROT_WRITE)) {
			if (pa != PA_INVALID)
				pmm_free_page(pa);
			slot_unmap(i, pages);
			spin_lock(&ks_lock);
			ks_slots[i].ks_state = KS_FREE;
			ks_live--;
			spin_unlock(&ks_lock);
			return (NULL);
		}
	}

	spin_lock(&ks_lock);
	ks_slots[i].ks_state = KS_LIVE;
	spin_unlock(&ks_lock);
	return ((void *)(uintptr_t)(top - size));
}

void
kstack_free(void *base, size_t size)
{
	struct pmap_batch	b;
	unsigned int		take[KSTACK_DRAIN];
	uint64_t		va;
	uint64_t		top;
	uint32_t		pages;
	uint32_t		p;
	unsigned int		i;
	unsigned int		n;
	unsigned int		k;

	va = (uint64_t)(uintptr_t)base;
	KASSERT(va >= PMAP_KSTACK_BASE &&
	    va < PMAP_KSTACK_BASE + (uint64_t)KSTACK_SLOTS * KSTACK_SLOT,
	    "kstack_free: not a kernel stack");
	i = (unsigned int)((va - PMAP_KSTACK_BASE) / KSTACK_SLOT);
	pages = (uint32_t)(size / PAGE_SIZE);

	spin_lock(&ks_lock);
	KASSERT(ks_slots[i].ks_state == KS_LIVE &&
	    ks_slots[i].ks_pages == pages &&
	    va == slot_top(i) - (uint64_t)pages * PAGE_SIZE,
	    "kstack_free: not the stack this slot handed out");
	ks_live--;
	if (ks_ncache < KSTACK_CACHE) {
		ks_slots[i].ks_state = KS_CACHED;
		ks_slots[i].ks_what  = "a cached, unused stack";
		ks_slots[i].ks_tid   = 0;
		ks_cache[ks_ncache++] = i;
		spin_unlock(&ks_lock);
		return;
	}
	ks_slots[i].ks_state = KS_DRAIN;
	ks_slots[i].ks_what  = "a freed stack awaiting unmapping";
	ks_slots[i].ks_tid   = 0;
	ks_drain[ks_ndrain++] = i;
	if (ks_ndrain < KSTACK_DRAIN) {
		spin_unlock(&ks_lock);
		return;
	}
	n = ks_ndrain;
	for (k = 0; k < n; k++) {
		take[k] = ks_drain[k];
		ks_slots[take[k]].ks_state = KS_BUSY;
	}
	ks_ndrain = 0;
	ks_unmapped += n;
	ks_drains++;
	spin_unlock(&ks_lock);

	/* Every stack's pages, then one invalidation, then the frames. */
	pmap_batch_init(&b, kernel_pmap);
	for (k = 0; k < n; k++) {
		top = slot_top(take[k]);
		for (p = 0; p < ks_slots[take[k]].ks_pages; p++)
			(void)pmap_batch_remove(&b,
			    top - (uint64_t)(p + 1) * PAGE_SIZE, PMAP_RELEASE);
	}
	pmap_batch_finish(&b);

	spin_lock(&ks_lock);
	for (k = 0; k < n; k++)
		ks_slots[take[k]].ks_state = KS_FREE;
	spin_unlock(&ks_lock);
}

/*
 * Read without the lock: this runs in a #DF, and a stale answer about a
 * stack that is changing hands at that instant costs only the wording.
 */
bool
kstack_explain(uint64_t va)
{
	const struct kstack_guard *const *gp;
	const struct kstack_guard	*g;
	const struct kstack_slot	*s;
	uint64_t			 lo;
	uint64_t			 unit;
	unsigned int			 i;
	size_t				 k;

	if (va >= PMAP_KSTACK_BASE &&
	    va < PMAP_KSTACK_BASE + (uint64_t)KSTACK_SLOTS * KSTACK_SLOT) {
		i  = (unsigned int)((va - PMAP_KSTACK_BASE) / KSTACK_SLOT);
		s  = &ks_slots[i];
		lo = slot_top(i) - (uint64_t)s->ks_pages * PAGE_SIZE;
		if (s->ks_state == KS_FREE || va >= lo)
			return (false);
		kprintf("*** 0x%llx is %llu bytes under the kernel stack of %s "
		    "%llu (slot %u), in the unmapped space guarding it: the "
		    "stack overflowed\n", (unsigned long long)va,
		    (unsigned long long)(lo - va),
		    s->ks_what != NULL ? s->ks_what : "?",
		    (unsigned long long)s->ks_tid, i);
		return (true);
	}

	for (gp = __start_set_kstack_guards; gp < __stop_set_kstack_guards;
	    gp++) {
		g = *gp;
		for (k = 0; k < g->kg_count; k++) {
			unit = (uint64_t)(uintptr_t)g->kg_first +
			    (uint64_t)k * g->kg_stride;
			if (va < unit || va >= unit + PAGE_SIZE)
				continue;
			kprintf("*** 0x%llx is in the guard page under %s "
			    "(#%u): the stack overflowed\n",
			    (unsigned long long)va, g->kg_what,
			    (unsigned int)k);
			return (true);
		}
	}
	return (false);
}

void
kstack_stats(void)
{

	spin_lock(&ks_lock);
	kprintf("kstack: %u live (peak %u), %u cached, %u awaiting unmap; "
	    "%llu allocation(s), %llu from the cache; %llu unmapped in %llu "
	    "shootdown(s)\n", ks_live, ks_peak, ks_ncache, ks_ndrain,
	    (unsigned long long)ks_allocs, (unsigned long long)ks_reused,
	    (unsigned long long)ks_unmapped, (unsigned long long)ks_drains);
	spin_unlock(&ks_lock);
}
