/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ata_drv.h"
#include "bio.h"
#include "kmem.h"
#include "kprintf.h"
#include "sched.h"
#include "spinlock.h"

/* See bio.h for what this is and why. */

/*
 * A buffer is in one of three states:
 *	free	invalid, unnamed, on the free list;
 *	busy	named and in the hash, a fetch of it in flight, on no list;
 *	valid	named and in the hash, on the LRU list, most recent first.
 * At most one buffer names a page, so a lookup is one hash chain.
 */
struct bio_buf {
	uint64_t	 bb_page;	/* device page number            */
	uint8_t		*bb_data;	/* BIO_PAGE_BYTES of it          */
	struct bio_buf	*bb_hnext;	/* hash chain                    */
	struct bio_buf	*bb_next;	/* LRU or free list              */
	struct bio_buf	*bb_prev;	/* LRU list                      */
	unsigned	 bb_drive;
	bool		 bb_valid;
	bool		 bb_busy;	/* claimed, fetch in progress    */
	/*
	 * Set when a write lands on this page while a fetch of it is in
	 * flight: the fetch may have read the pre-write bytes, so the fetcher
	 * discards its result instead of caching it.
	 */
	bool		 bb_stale;
};

/* (b) protected by bio_lock; (i) set once in bio_init. */
static struct spinlock	bio_lock;
static struct bio_buf	bio_bufs[BIO_NBUFS];		/* (b) */
static struct bio_buf	*bio_hash[BIO_NHASH];		/* (b) */
static struct bio_buf	*bio_lru_head;			/* (b) newest */
static struct bio_buf	*bio_lru_tail;			/* (b) oldest */
static struct bio_buf	*bio_free;			/* (b) */
static size_t		 bio_nvalid;			/* (b) */
static uint8_t		*bio_arena;			/* (i) one slab   */
static bool		 bio_ready;			/* (i) */

/* Counters.  (b) -- read under the lock in bio_stats. */
static uint64_t		bio_n_req;	/* sector runs asked for         */
static uint64_t		bio_n_hit;	/* pages served from cache       */
static uint64_t		bio_n_miss;	/* pages fetched from the device */
static uint64_t		bio_n_evict;	/* live pages thrown out         */
static uint64_t		bio_n_write;	/* sector runs written           */
static uint64_t		bio_n_patch;	/* resident pages a write fixed  */
static uint64_t		bio_n_sync;	/* (a) cache flushes asked for */

/* Eight bytes at a time where both ends allow it. */
static void
mem_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
	size_t	i;

	if ((((uintptr_t)dst | (uintptr_t)src | n) & 7) == 0) {
		for (i = 0; i < n; i += 8)
			*(uint64_t *)(void *)(dst + i) =
			    *(const uint64_t *)(const void *)(src + i);
		return;
	}
	for (i = 0; i < n; i++)
		dst[i] = src[i];
}

static struct bio_buf **
hash_chain(unsigned drive, uint64_t page)
{

	return (&bio_hash[((page * 0x9E3779B97F4A7C15ULL) >> 40 ^ drive) &
	    (BIO_NHASH - 1)]);
}

/* Caller holds bio_lock.  The buffer naming (drive, page), or NULL. */
static struct bio_buf *
hash_find(unsigned drive, uint64_t page)
{
	struct bio_buf	*bb;

	for (bb = *hash_chain(drive, page); bb != NULL; bb = bb->bb_hnext)
		if (bb->bb_page == page && bb->bb_drive == drive)
			return (bb);
	return (NULL);
}

static void
hash_insert(struct bio_buf *bb)
{
	struct bio_buf	**chain;

	chain = hash_chain(bb->bb_drive, bb->bb_page);
	bb->bb_hnext = *chain;
	*chain = bb;
}

static void
hash_remove(struct bio_buf *bb)
{
	struct bio_buf	**pp;

	for (pp = hash_chain(bb->bb_drive, bb->bb_page); *pp != NULL;
	    pp = &(*pp)->bb_hnext) {
		if (*pp == bb) {
			*pp = bb->bb_hnext;
			break;
		}
	}
	bb->bb_hnext = NULL;
}

static void
lru_push(struct bio_buf *bb)
{

	bb->bb_prev = NULL;
	bb->bb_next = bio_lru_head;
	if (bio_lru_head != NULL)
		bio_lru_head->bb_prev = bb;
	else
		bio_lru_tail = bb;
	bio_lru_head = bb;
	bio_nvalid++;
}

static void
lru_remove(struct bio_buf *bb)
{

	if (bb->bb_prev != NULL)
		bb->bb_prev->bb_next = bb->bb_next;
	else
		bio_lru_head = bb->bb_next;
	if (bb->bb_next != NULL)
		bb->bb_next->bb_prev = bb->bb_prev;
	else
		bio_lru_tail = bb->bb_prev;
	bb->bb_next = bb->bb_prev = NULL;
	bio_nvalid--;
}

/* Back to the free list, named nothing. */
static void
buf_release(struct bio_buf *bb)
{

	bb->bb_valid = false;
	bb->bb_busy  = false;
	bb->bb_stale = false;
	bb->bb_page  = (uint64_t)-1;
	bb->bb_drive = (unsigned)-1;
	bb->bb_prev  = NULL;
	bb->bb_next  = bio_free;
	bio_free     = bb;
}

void
bio_init(void)
{
	size_t	i;

	spin_init(&bio_lock, "bio");

	/*
	 * One slab, sliced: separate 4 KiB allocations would each round up
	 * to two pages in the large-allocation path.
	 */
	bio_arena = kmalloc((size_t)BIO_NBUFS * BIO_PAGE_BYTES);
	if (bio_arena == NULL) {
		kprintf("bio: no memory for %u buffers -- cache disabled\n",
		    (unsigned)BIO_NBUFS);
		return;
	}
	for (i = 0; i < BIO_NBUFS; i++) {
		bio_bufs[i].bb_data = bio_arena + i * BIO_PAGE_BYTES;
		buf_release(&bio_bufs[i]);
	}
	bio_ready = true;
	kprintf("bio: %u x %u B block cache (%u KiB), %u hash chains\n",
	    (unsigned)BIO_NBUFS, (unsigned)BIO_PAGE_BYTES,
	    (unsigned)((BIO_NBUFS * BIO_PAGE_BYTES) / 1024),
	    (unsigned)BIO_NHASH);
}

/*
 * Look up (drive, page), fetching it if absent.  Called with bio_lock held;
 * returns with it held, but may drop it in between.
 *
 * It must be dropped for the fetch: the driver sleeps for the disk
 * interrupt, and a spinlock (which holds off interrupts and preemption on
 * its CPU) must never be held across a sleep.  So a miss claims its buffer
 * with bb_busy, drops the lock, fetches, and retakes it.  bb_busy keeps
 * another thread from claiming the buffer or reading it half-filled; a
 * thread that finds it busy waits with the lock dropped and retries
 * (*retry set, NULL returned).
 */
static struct bio_buf *
page_get(unsigned drive, uint64_t page, bool *retry)
{
	struct bio_buf	*bb;
	int		 rv;

	*retry = false;
	bb = hash_find(drive, page);
	if (bb != NULL && bb->bb_busy) {
		/*
		 * Someone else is fetching it; wait outside the lock.  The
		 * fetcher sleeps on the disk, so this CPU's queue may be
		 * empty and the yield return at once; then nap, rather than
		 * spin on the lock the fetcher needs.
		 */
		spin_unlock(&bio_lock);
		if (!thread_yield())
			sched_nap_ms(1);
		spin_lock(&bio_lock);
		*retry = true;
		return (NULL);
	}
	if (bb != NULL) {
		if (bb != bio_lru_head) {
			lru_remove(bb);
			lru_push(bb);
		}
		bio_n_hit++;
		return (bb);
	}

	/* Miss.  Take a free buffer, else the least recently used one. */
	bb = bio_free;
	if (bb != NULL) {
		bio_free = bb->bb_next;
		bb->bb_next = NULL;
	} else {
		bb = bio_lru_tail;
		if (bb == NULL) {		/* every buffer is in flight */
			spin_unlock(&bio_lock);
			if (!thread_yield())
				sched_nap_ms(1);
			spin_lock(&bio_lock);
			*retry = true;
			return (NULL);
		}
		lru_remove(bb);
		hash_remove(bb);
		bio_n_evict++;
	}

	/*
	 * Claim it: invalid (no one reads it), busy (no one takes it), and
	 * already named, so a concurrent lookup of the page waits instead of
	 * starting a second fetch.
	 */
	bb->bb_valid = false;
	bb->bb_busy  = true;
	bb->bb_stale = false;
	bb->bb_page  = page;
	bb->bb_drive = drive;
	hash_insert(bb);

	spin_unlock(&bio_lock);
	rv = ata_kread(drive, page * BIO_SECTORS_PER_PAGE,
	    BIO_SECTORS_PER_PAGE, bb->bb_data);
	spin_lock(&bio_lock);

	if (rv != 0 || bb->bb_stale) {
		/*
		 * Nothing left claiming the page: a failed read, or one that
		 * a write overtook and whose bytes may predate it; the retry
		 * reads the disk again.
		 */
		*retry = rv == 0;
		hash_remove(bb);
		buf_release(bb);
		return (NULL);
	}
	bb->bb_busy  = false;
	bb->bb_valid = true;
	lru_push(bb);
	bio_n_miss++;
	return (bb);
}

int
bio_read(unsigned drive, uint64_t lba, uint32_t nsec, void *buf)
{
	struct bio_buf	*bb;
	uint8_t		*out;
	uint64_t	 page;
	uint32_t	 done;
	uint32_t	 within;
	uint32_t	 run;
	bool		 retry;

	if (!bio_ready)				/* no cache: straight through */
		return (ata_kread(drive, lba, nsec, buf));
	if (nsec == 0)
		return (0);

	out = buf;
	spin_lock(&bio_lock);
	bio_n_req++;
	for (done = 0; done < nsec; done += run) {
		page   = (lba + done) / BIO_SECTORS_PER_PAGE;
		within = (uint32_t)((lba + done) % BIO_SECTORS_PER_PAGE);
		run    = BIO_SECTORS_PER_PAGE - within;
		if (run > nsec - done)
			run = nsec - done;

		bb = page_get(drive, page, &retry);
		if (retry) {
			run = 0;		/* nothing consumed; go round again */
			continue;
		}
		if (bb == NULL) {
			spin_unlock(&bio_lock);
			return (1);		/* the driver's error, flattened */
		}
		/*
		 * Copy under the lock; page_get returned a valid, non-busy
		 * buffer.
		 */
		mem_copy(out + (size_t)done * BIO_SECTOR_BYTES,
		    bb->bb_data + (size_t)within * BIO_SECTOR_BYTES,
		    (size_t)run * BIO_SECTOR_BYTES);
	}
	spin_unlock(&bio_lock);
	return (0);
}

int
bio_write(unsigned drive, uint64_t lba, uint32_t nsec, const void *buf)
{
	struct bio_buf	*bb;
	const uint8_t	*in;
	uint64_t	 page;
	uint32_t	 done;
	uint32_t	 within;
	uint32_t	 run;
	int		 rv;

	if (nsec == 0)
		return (0);

	/*
	 * The device first, with no lock held: ata_kwrite sleeps (see
	 * page_get).
	 */
	rv = ata_kwrite(drive, lba, nsec, buf);
	if (rv != 0)
		return (rv);
	if (!bio_ready)
		return (0);

	/*
	 * Then make the cache agree.  Done second so a failed write never
	 * leaves the cache holding bytes the disk did not take.
	 */
	in = buf;
	spin_lock(&bio_lock);
	bio_n_write++;
	for (done = 0; done < nsec; done += run) {
		page   = (lba + done) / BIO_SECTORS_PER_PAGE;
		within = (uint32_t)((lba + done) % BIO_SECTORS_PER_PAGE);
		run    = BIO_SECTORS_PER_PAGE - within;
		if (run > nsec - done)
			run = nsec - done;

		bb = hash_find(drive, page);
		if (bb == NULL)
			continue;
		if (bb->bb_busy) {
			bb->bb_stale = true;
			continue;
		}
		mem_copy(bb->bb_data + (size_t)within * BIO_SECTOR_BYTES,
		    in + (size_t)done * BIO_SECTOR_BYTES,
		    (size_t)run * BIO_SECTOR_BYTES);
		bio_n_patch++;
	}
	spin_unlock(&bio_lock);
	return (0);
}

int
bio_sync(unsigned drive)
{

	/* Nothing to do in the cache, which holds no dirty pages. */
	__atomic_fetch_add(&bio_n_sync, 1, __ATOMIC_RELAXED);
	return (ata_ksync(drive));
}

/*
 * A fetch in flight for the drive is marked stale, so what it read is
 * thrown away rather than cached after the invalidation.
 */
void
bio_invalidate_drive(unsigned drive)
{
	struct bio_buf	*bb;
	size_t		 i;

	if (!bio_ready)
		return;
	spin_lock(&bio_lock);
	for (i = 0; i < BIO_NBUFS; i++) {
		bb = &bio_bufs[i];
		if (bb->bb_drive != drive)
			continue;
		if (bb->bb_busy) {
			bb->bb_stale = true;
			continue;
		}
		if (bb->bb_valid) {
			lru_remove(bb);
			hash_remove(bb);
			buf_release(bb);
		}
	}
	spin_unlock(&bio_lock);
}

void
bio_stats(void)
{
	uint64_t	req, hit, miss, evict, wr, patch, total, pct;
	size_t		live;

	if (!bio_ready) {
		kprintf("bio: cache disabled\n");
		return;
	}
	spin_lock(&bio_lock);
	req   = bio_n_req;
	hit   = bio_n_hit;
	miss  = bio_n_miss;
	evict = bio_n_evict;
	wr    = bio_n_write;
	patch = bio_n_patch;
	live  = bio_nvalid;
	spin_unlock(&bio_lock);

	total = hit + miss;
	pct = (total != 0) ? (hit * 100) / total : 0;
	kprintf("bio: %llu requests, %llu page lookups -- %llu hit (%llu%%), "
	    "%llu read from disk, %llu evicted, %u/%u buffers live\n",
	    (unsigned long long)req, (unsigned long long)total,
	    (unsigned long long)hit, (unsigned long long)pct,
	    (unsigned long long)miss, (unsigned long long)evict,
	    (unsigned)live, (unsigned)BIO_NBUFS);
	if (wr != 0)
		kprintf("bio: %llu writes -- %llu resident pages patched, "
		    "%llu cache flushes\n", (unsigned long long)wr,
		    (unsigned long long)patch,
		    (unsigned long long)__atomic_load_n(&bio_n_sync,
		    __ATOMIC_RELAXED));
}
