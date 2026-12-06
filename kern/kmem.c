/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kmem.h"
#include "kprintf.h"
#include "panic.h"
#include "pmm.h"
#include "spinlock.h"

/*
 * Bucket sizes are 2^KMEM_MIN_LOG2 .. 2^KMEM_MAX_LOG2; a bucket holds
 * bucket_size - KMEM_HDR_SIZE bytes of payload.  Bucket 0 (16 bytes) has
 * no payload room and bucket_for() never picks it; it stays in the array
 * to keep stats indexing stable.
 *
 * KMEM_HDR_MAGIC is checked on every kfree; a mismatch (double free or
 * wild pointer) panics.
 *
 * KMEM_RZ_PATTERN fills the slack between the payload's end and the
 * chunk's on every alloc, and is verified on free: an overrun panics.
 *
 * KMEM_POISON_PATTERN fills the chunk on free (after the red-zone check)
 * and is verified when kmalloc takes the chunk again: a write through a
 * freed pointer panics.
 */
#define	KMEM_MIN_LOG2		4		/* 16 bytes      */
#define	KMEM_MAX_LOG2		11		/* 2048 bytes    */
#define	KMEM_NBUCKETS		(KMEM_MAX_LOG2 - KMEM_MIN_LOG2 + 1)

#define	KMEM_HDR_MAGIC		0x4B4D4348u	/* 'K' 'M' 'C' 'H' */
#define	KMEM_SLAB_MAGIC		0x4B534C42u	/* 'K' 'S' 'L' 'B' */
#define	KMEM_BUCKET_LARGE	0xFFFFu		/* outside bucket table */
#define	KMEM_RZ_PATTERN		0xFEu		/* trailing red zone   */
#define	KMEM_POISON_PATTERN	0xDEu		/* freed-payload fill  */

struct kmem_hdr {
	uint16_t	kh_bucket;	/* bucket index or KMEM_BUCKET_LARGE */
	/*
	 * Pages in a large allocation; in a bucket chunk, which page of
	 * its slab the chunk starts in, to find the slab from it.
	 */
	uint16_t	kh_npages;
	uint32_t	kh_magic;	/* KMEM_HDR_MAGIC                     */
	uint64_t	kh_size;	/* caller-requested bytes (red-zone)  */
};

#define	KMEM_HDR_SIZE	((size_t)sizeof(struct kmem_hdr))
_Static_assert(KMEM_HDR_SIZE == 16, "kmem header expected to be 16 bytes");

/*
 * A free chunk, overlaid on its first bytes to thread the freelist.
 */
struct kmem_chunk {
	struct kmem_chunk	*kc_next;
};

/*
 * A slab: kb_slab_pages contiguous pages cut into kb_per_slab chunks from
 * the start, this header in the last bytes, so a chunk starts on a
 * multiple of its size.  A slab with a free chunk is on its bucket's
 * partial list; a full one is on no list; an empty one is kept as the
 * bucket's spare, or goes back to pmm when there is one already.
 */
struct kmem_slab {
	uint32_t		 ks_magic;	/* KMEM_SLAB_MAGIC        */
	uint16_t		 ks_bucket;
	uint16_t		 ks_nfree;	/* chunks on ks_free      */
	struct kmem_chunk	*ks_free;	/* SLL of free chunks     */
	struct kmem_slab	*ks_next;	/* partial list           */
	struct kmem_slab	*ks_prev;
};

struct kmem_bucket {
	size_t			 kb_size;	/* chunk size in bytes */
	size_t			 kb_slab_pages;	/* pages per slab      */
	size_t			 kb_per_slab;	/* chunks per slab     */
	struct kmem_slab	*kb_partial;	/* slabs with a free chunk */
	struct kmem_slab	*kb_spare;	/* one empty slab, kept    */
	uint64_t		 kb_slabs;	/* slabs held, spare too   */
	uint64_t		 kb_alloc;	/* chunks in those slabs   */
	uint64_t		 kb_freecnt;	/* free among them      */
	uint64_t		 kb_inuse;	/* alloc - freecnt      */
	uint64_t		 kb_released;	/* slabs given back    */
};

/* Lock key: (p) protected by kmem_lock. */
static struct kmem_bucket	kmem_buckets[KMEM_NBUCKETS];	/* (p) */
static uint64_t			kmem_large_chunks;		/* (p) */
static uint64_t			kmem_large_pages;		/* (p) */
static struct spinlock		kmem_lock = SPINLOCK_INIT("kmem");

static struct kmem_slab	*slab_new(struct kmem_bucket *bk);
static struct kmem_slab	*slab_of(struct kmem_hdr *hdr,
			    struct kmem_bucket *bk);
static uint8_t		*slab_base(struct kmem_slab *s,
			    struct kmem_bucket *bk);
static void		 partial_insert(struct kmem_bucket *bk,
			    struct kmem_slab *s);
static void		 partial_remove(struct kmem_bucket *bk,
			    struct kmem_slab *s);
static struct kmem_bucket *bucket_for(size_t size);
static void		*kmalloc_large(size_t size);
static void		 kfree_large(struct kmem_hdr *hdr);
static void		 paint_redzone(struct kmem_hdr *hdr, size_t bucket_size);
static void		 verify_redzone(struct kmem_hdr *hdr, size_t bucket_size);
static void		 paint_poison(struct kmem_hdr *hdr, size_t bucket_size);
static void		 verify_poison(struct kmem_chunk *c, size_t bucket_size);

void
kmem_init(void)
{
	struct kmem_bucket	*bk;
	size_t			 i;

	for (i = 0; i < KMEM_NBUCKETS; i++) {
		bk = &kmem_buckets[i];
		bk->kb_size = (size_t)1 << (KMEM_MIN_LOG2 + i);
		/*
		 * Big chunks get more pages, so the header costs a chunk in
		 * eight, not one in four or in two.
		 */
		bk->kb_slab_pages = bk->kb_size <= 512 ? 1 :
		    bk->kb_size / 512;
		bk->kb_per_slab = (bk->kb_slab_pages * (size_t)PAGE_SIZE -
		    sizeof(struct kmem_slab)) / bk->kb_size;
		bk->kb_partial  = NULL;
		bk->kb_spare    = NULL;
		bk->kb_slabs    = 0;
		bk->kb_alloc    = 0;
		bk->kb_freecnt  = 0;
		bk->kb_inuse    = 0;
		bk->kb_released = 0;
	}
	kmem_large_chunks = 0;
	kmem_large_pages  = 0;

	kprintf("kmem: %zu buckets, sizes %zu..%zu bytes, slabs of 1..%zu "
	    "pages\n",
	    (size_t)KMEM_NBUCKETS,
	    kmem_buckets[0].kb_size,
	    kmem_buckets[KMEM_NBUCKETS - 1].kb_size,
	    kmem_buckets[KMEM_NBUCKETS - 1].kb_slab_pages);
}

void *
kmalloc(size_t size)
{
	struct kmem_bucket	*bk;
	struct kmem_slab	*s;
	struct kmem_chunk	*c;
	struct kmem_hdr		*hdr;
	size_t			 need;
	size_t			 bucket_size;
	uint16_t		 page;
	void			*payload;

	if (size == 0)
		return (NULL);

	need = size + KMEM_HDR_SIZE;
	bk = bucket_for(need);
	if (bk == NULL)
		return (kmalloc_large(size));

	spin_lock(&kmem_lock);

	s = bk->kb_partial;
	if (s == NULL) {
		s = bk->kb_spare;
		bk->kb_spare = NULL;
		if (s == NULL)
			s = slab_new(bk);
		if (s == NULL) {
			spin_unlock(&kmem_lock);
			return (NULL);
		}
		partial_insert(bk, s);
	}

	c = s->ks_free;
	s->ks_free = c->kc_next;
	s->ks_nfree--;
	if (s->ks_nfree == 0)
		partial_remove(bk, s);
	bk->kb_freecnt--;
	bk->kb_inuse++;
	bucket_size = bk->kb_size;
	page = (uint16_t)(((uintptr_t)c - (uintptr_t)slab_base(s, bk)) >>
	    PAGE_SHIFT);

	spin_unlock(&kmem_lock);

	/*
	 * Poison intact, or someone wrote through a freed pointer.
	 * slab_new poisons fresh chunks too, so the check is uniform.
	 */
	verify_poison(c, bucket_size);

	hdr = (struct kmem_hdr *)c;

	hdr->kh_bucket = (uint16_t)(bk - kmem_buckets);
	hdr->kh_npages = page;
	hdr->kh_magic  = KMEM_HDR_MAGIC;
	hdr->kh_size   = (uint64_t)size;

	paint_redzone(hdr, bucket_size);

	payload = (uint8_t *)hdr + KMEM_HDR_SIZE;
	return (payload);
}

void *
kcalloc(size_t n, size_t size)
{
	size_t		 total, i;
	uint8_t		*p;

	if (n != 0 && size > (size_t)-1 / n)
		return (NULL);
	total = n * size;

	p = kmalloc(total);
	if (p == NULL)
		return (NULL);

	for (i = 0; i < total; i++)
		p[i] = 0;
	return (p);
}

void
kfree(void *p)
{
	struct kmem_hdr		*hdr;
	struct kmem_chunk	*c;
	struct kmem_bucket	*bk;
	struct kmem_slab	*s;
	struct kmem_slab	*gone;
	size_t			 bucket_size;

	if (p == NULL)
		return;

	hdr = (struct kmem_hdr *)((uint8_t *)p - KMEM_HDR_SIZE);
	if (hdr->kh_magic != KMEM_HDR_MAGIC)
		panic("kfree(%p): bad magic 0x%08x (double-free or wild ptr)",
		    p, hdr->kh_magic);

	if (hdr->kh_bucket == KMEM_BUCKET_LARGE) {
		kfree_large(hdr);
		return;
	}

	if (hdr->kh_bucket >= KMEM_NBUCKETS)
		panic("kfree(%p): bogus bucket index %u",
		    p, hdr->kh_bucket);

	bk = &kmem_buckets[hdr->kh_bucket];
	bucket_size = bk->kb_size;
	c  = (struct kmem_chunk *)hdr;
	s  = slab_of(hdr, bk);

	/* Before any header change, so a panic reports the real kh_size. */
	verify_redzone(hdr, bucket_size);

	/*
	 * Poison the chunk, then clear the magic so a double free trips the
	 * check above.
	 */
	paint_poison(hdr, bucket_size);
	hdr->kh_magic = 0;

	gone = NULL;
	spin_lock(&kmem_lock);
	c->kc_next = s->ks_free;
	s->ks_free = c;
	s->ks_nfree++;
	bk->kb_freecnt++;
	bk->kb_inuse--;
	if (s->ks_nfree == 1)
		partial_insert(bk, s);		/* it was full */
	if (s->ks_nfree == bk->kb_per_slab) {
		partial_remove(bk, s);
		if (bk->kb_spare == NULL) {
			bk->kb_spare = s;
		} else {
			gone = s;
			bk->kb_slabs--;
			bk->kb_alloc   -= bk->kb_per_slab;
			bk->kb_freecnt -= bk->kb_per_slab;
			bk->kb_released++;
		}
	}
	spin_unlock(&kmem_lock);

	if (gone != NULL) {
		gone->ks_magic = 0;
		pmm_free_pages(pmm_pa_from_kva(slab_base(gone, bk)),
		    bk->kb_slab_pages);
	}
}

size_t
kmem_cached_pages(void)
{
	size_t	total, i;

	spin_lock(&kmem_lock);
	total = 0;
	for (i = 0; i < KMEM_NBUCKETS; i++)
		total += (size_t)kmem_buckets[i].kb_slabs *
		    kmem_buckets[i].kb_slab_pages;
	spin_unlock(&kmem_lock);
	return (total);
}

void
kmem_stats(void)
{
	size_t			 i;
	uint64_t		 total_in, large_pg, large_n;
	struct kmem_bucket	 snap[KMEM_NBUCKETS];

	spin_lock(&kmem_lock);
	for (i = 0; i < KMEM_NBUCKETS; i++)
		snap[i] = kmem_buckets[i];
	large_pg = kmem_large_pages;
	large_n  = kmem_large_chunks;
	spin_unlock(&kmem_lock);

	total_in = 0;

	kprintf("kmem stats:\n");
	for (i = 0; i < KMEM_NBUCKETS; i++) {
		kprintf("  bucket %2zu  %5zu B  inuse=%llu free=%llu "
		    "slabs=%llu (%zu pg) released=%llu\n",
		    i, snap[i].kb_size,
		    (unsigned long long)snap[i].kb_inuse,
		    (unsigned long long)snap[i].kb_freecnt,
		    (unsigned long long)snap[i].kb_slabs,
		    snap[i].kb_slab_pages,
		    (unsigned long long)snap[i].kb_released);
		total_in += snap[i].kb_inuse * snap[i].kb_size;
	}
	kprintf("  large allocs: %llu live, %llu pages\n",
	    (unsigned long long)large_n, (unsigned long long)large_pg);
	kprintf("  bucket inuse total: %llu bytes\n",
	    (unsigned long long)total_in);
}

/* ---- selftest ------------------------------------------------------------ */

#define	KMEM_TEST_N	32

void
kmem_selftest(void)
{
	static void	*ptrs[KMEM_TEST_N];
	static const size_t sizes[] = { 400, 2000 };	/* 1 and 4 pages */
	size_t		 cached0, cached1, cached2, si, i, j, per, pages;
	uint8_t		*b;
	int		 bad;

	bad = 0;
	for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
		struct kmem_bucket *bk = bucket_for(sizes[si] + KMEM_HDR_SIZE);

		/* Enough chunks for three slabs and a bit. */
		per   = bk->kb_per_slab;
		pages = bk->kb_slab_pages;
		cached0 = kmem_cached_pages();
		for (i = 0; i < 3 * per + 1 && i < KMEM_TEST_N; i++) {
			ptrs[i] = kmalloc(sizes[si]);
			if (ptrs[i] == NULL)
				break;
			b = ptrs[i];
			for (j = 0; j < sizes[si]; j++)
				b[j] = (uint8_t)(i + j);
		}
		cached1 = kmem_cached_pages();
		while (i > 0) {
			i--;
			b = ptrs[i];
			for (j = 0; j < sizes[si]; j++) {
				if (b[j] != (uint8_t)(i + j)) {
					kprintf("kmem: FAIL a %zu-byte chunk "
					    "changed under its owner\n",
					    sizes[si]);
					bad++;
					break;
				}
			}
			kfree(ptrs[i]);
		}
		cached2 = kmem_cached_pages();
		/*
		 * New slabs were taken (two at least, whatever the bucket
		 * had free); all but a spare came back.
		 */
		if (cached1 < cached0 + 2 * pages ||
		    cached2 > cached0 + pages) {
			kprintf("kmem: FAIL %zu-byte chunks: %zu pages before, "
			    "%zu full, %zu emptied\n", sizes[si], cached0,
			    cached1, cached2);
			bad++;
		}
	}
	if (bad == 0)
		kprintf("kmem: PASS -- slabs of one page and of four, filled "
		    "and emptied, went back to pmm but one spare\n");
}

/* ---- internals ---------------------------------------------------------- */

static struct kmem_bucket *
bucket_for(size_t size)
{
	size_t	i;

	for (i = 0; i < KMEM_NBUCKETS; i++) {
		if (size <= kmem_buckets[i].kb_size)
			return (&kmem_buckets[i]);
	}
	return (NULL);
}

static uint8_t *
slab_base(struct kmem_slab *s, struct kmem_bucket *bk)
{

	return ((uint8_t *)s + sizeof(*s) -
	    bk->kb_slab_pages * (size_t)PAGE_SIZE);
}

/*
 * The slab a chunk came from: its page, back kh_npages pages, then the
 * header at the end.  Checked, as the chunk's own magic was.
 */
static struct kmem_slab *
slab_of(struct kmem_hdr *hdr, struct kmem_bucket *bk)
{
	struct kmem_slab	*s;
	uintptr_t		 base;

	base = ((uintptr_t)hdr & ~(uintptr_t)PAGE_MASK) -
	    (uintptr_t)hdr->kh_npages * (uintptr_t)PAGE_SIZE;
	s = (struct kmem_slab *)(base + bk->kb_slab_pages * PAGE_SIZE -
	    sizeof(*s));
	if (hdr->kh_npages >= bk->kb_slab_pages ||
	    s->ks_magic != KMEM_SLAB_MAGIC ||
	    s->ks_bucket != hdr->kh_bucket)
		panic("kfree(%p): no slab of bucket %u behind it",
		    (void *)(hdr + 1), hdr->kh_bucket);
	return (s);
}

/*
 * A fresh slab: pages from pmm cut into chunks, poisoned past the kc_next
 * slot like freed ones.  Called with kmem_lock held; NULL with no pages.
 */
static struct kmem_slab *
slab_new(struct kmem_bucket *bk)
{
	struct kmem_slab	*s;
	struct kmem_chunk	*c;
	uint64_t		 pa;
	uint8_t			*base;
	uint8_t			*body;
	size_t			 i, j;

	pa = pmm_alloc_pages(bk->kb_slab_pages);
	if (pa == PA_INVALID)
		return (NULL);

	base = (uint8_t *)pmm_kva_from_pa(pa);
	s = (struct kmem_slab *)(base + bk->kb_slab_pages * PAGE_SIZE -
	    sizeof(*s));
	s->ks_magic  = KMEM_SLAB_MAGIC;
	s->ks_bucket = (uint16_t)(bk - kmem_buckets);
	s->ks_nfree  = 0;
	s->ks_free   = NULL;
	s->ks_next   = NULL;
	s->ks_prev   = NULL;
	/* Backwards, so the list hands out the lowest address first. */
	for (i = bk->kb_per_slab; i > 0; i--) {
		c = (struct kmem_chunk *)(base + (i - 1) * bk->kb_size);
		body = (uint8_t *)c + sizeof(struct kmem_chunk);
		for (j = sizeof(struct kmem_chunk); j < bk->kb_size; j++)
			*body++ = KMEM_POISON_PATTERN;
		c->kc_next = s->ks_free;
		s->ks_free = c;
		s->ks_nfree++;
	}
	bk->kb_slabs++;
	bk->kb_alloc   += bk->kb_per_slab;
	bk->kb_freecnt += bk->kb_per_slab;
	return (s);
}

/* Caller holds kmem_lock. */
static void
partial_insert(struct kmem_bucket *bk, struct kmem_slab *s)
{

	s->ks_prev = NULL;
	s->ks_next = bk->kb_partial;
	if (bk->kb_partial != NULL)
		bk->kb_partial->ks_prev = s;
	bk->kb_partial = s;
}

/* Caller holds kmem_lock. */
static void
partial_remove(struct kmem_bucket *bk, struct kmem_slab *s)
{

	if (s->ks_prev != NULL)
		s->ks_prev->ks_next = s->ks_next;
	else
		bk->kb_partial = s->ks_next;
	if (s->ks_next != NULL)
		s->ks_next->ks_prev = s->ks_prev;
	s->ks_next = NULL;
	s->ks_prev = NULL;
}

/*
 * Large allocations: a contiguous pmm run of whole pages, with the header
 * in its first KMEM_HDR_SIZE bytes.  No red zone or poison.
 */
static void *
kmalloc_large(size_t size)
{
	size_t		 need, npages;
	uint64_t	 pa;
	uint8_t		*base;
	struct kmem_hdr	*hdr;

	need = size + KMEM_HDR_SIZE;
	npages = (need + PAGE_SIZE - 1) / PAGE_SIZE;
	if (npages > 0xFFFFu)
		return (NULL);

	pa = pmm_alloc_pages(npages);
	if (pa == PA_INVALID)
		return (NULL);

	base = (uint8_t *)pmm_kva_from_pa(pa);
	hdr  = (struct kmem_hdr *)base;
	hdr->kh_bucket = KMEM_BUCKET_LARGE;
	hdr->kh_npages = (uint16_t)npages;
	hdr->kh_magic  = KMEM_HDR_MAGIC;
	hdr->kh_size   = (uint64_t)size;

	spin_lock(&kmem_lock);
	kmem_large_chunks++;
	kmem_large_pages += npages;
	spin_unlock(&kmem_lock);

	return (base + KMEM_HDR_SIZE);
}

static void
kfree_large(struct kmem_hdr *hdr)
{
	size_t		npages;
	uint64_t	pa;

	npages = hdr->kh_npages;
	pa = (uint64_t)(uintptr_t)hdr;
	KASSERT((pa & PAGE_MASK) == 0,
	    "kfree_large: header not on page boundary");

	/* Poison before release. */
	hdr->kh_magic = 0;

	spin_lock(&kmem_lock);
	kmem_large_chunks--;
	kmem_large_pages -= npages;
	spin_unlock(&kmem_lock);

	pmm_free_pages(pa, npages);
}

/* ---- red-zone + freelist poison ---------------------------------- */

/* The red zone: payload end to chunk end, checked by verify_redzone. */
static void
paint_redzone(struct kmem_hdr *hdr, size_t bucket_size)
{
	uint8_t	*payload;
	uint8_t	*slack;
	uint8_t	*end;

	payload = (uint8_t *)hdr + KMEM_HDR_SIZE;
	slack   = payload + hdr->kh_size;
	end     = (uint8_t *)hdr + bucket_size;
	while (slack < end)
		*slack++ = KMEM_RZ_PATTERN;
}

static void
verify_redzone(struct kmem_hdr *hdr, size_t bucket_size)
{
	uint8_t	*payload;
	uint8_t	*slack;
	uint8_t	*end;
	size_t	 off;

	payload = (uint8_t *)hdr + KMEM_HDR_SIZE;
	slack   = payload + hdr->kh_size;
	end     = (uint8_t *)hdr + bucket_size;
	off = 0;
	while (slack + off < end) {
		if (slack[off] != KMEM_RZ_PATTERN) {
			panic("kfree(%p): red-zone violation at +%zu "
			    "(byte 0x%02x, expected 0x%02x); "
			    "%llu-byte alloc overran its %zu-byte bucket",
			    (void *)payload, off,
			    (unsigned)slack[off],
			    (unsigned)KMEM_RZ_PATTERN,
			    (unsigned long long)hdr->kh_size,
			    bucket_size);
		}
		off++;
	}
}

/*
 * Poison the chunk past the kc_next slot -- exactly the range
 * verify_poison reads and slab_new paints, so kh_size (offset 8) cannot
 * leak through.  kfree then writes kc_next over bytes [0, 8).
 */
static void
paint_poison(struct kmem_hdr *hdr, size_t bucket_size)
{
	uint8_t	*p;
	uint8_t	*end;

	p   = (uint8_t *)hdr + sizeof(struct kmem_chunk);
	end = (uint8_t *)hdr + bucket_size;
	while (p < end)
		*p++ = KMEM_POISON_PATTERN;
}

/*
 * Every byte past kc_next of a chunk just off the freelist must still be
 * poison; otherwise something wrote through a freed pointer.  The panic
 * gives the offset.
 */
static void
verify_poison(struct kmem_chunk *c, size_t bucket_size)
{
	uint8_t	*p;
	uint8_t	*end;
	size_t	 off;

	/* Skip kc_next slot (first sizeof(void *) bytes). */
	p   = (uint8_t *)c + sizeof(struct kmem_chunk);
	end = (uint8_t *)c + bucket_size;
	off = sizeof(struct kmem_chunk);
	while (p < end) {
		if (*p != KMEM_POISON_PATTERN) {
			panic("kmalloc: freed-poison violation at chunk=%p "
			    "+%zu (byte 0x%02x, expected 0x%02x); "
			    "use-after-free into a %zu-byte bucket chunk",
			    (void *)c, off,
			    (unsigned)*p,
			    (unsigned)KMEM_POISON_PATTERN,
			    bucket_size);
		}
		p++;
		off++;
	}
}
