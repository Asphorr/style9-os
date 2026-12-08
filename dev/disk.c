/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bio.h"
#include "dev_proto.h"
#include "dev_subsystem.h"
#include "disk.h"
#include "kmem.h"
#include "kprintf.h"
#include "panic.h"
#include "pmm.h"
#include "port.h"
#include "sched.h"
#include "spinlock.h"
#include "task.h"
#include "thread.h"
#include "tsc.h"

extern struct port	*port_create_kernel_owned(uint8_t kind, void *arg);

/* (disk_lock) to attach; a published entry is constant. */
static struct spinlock	 disk_lock = SPINLOCK_INIT("disk");
static struct disk	*disks[DISK_MAX];
static unsigned int	 disk_n;
static int		 disk_scratch = -1;	/* (c) after the selftest */

static int	disk_dispatch(struct disk *dk, const struct mach_msg_header *req,
		    struct port_space *from);

/*
 * p_special_arg holds only the dispatcher function, so one trampoline per
 * unit binds the unit; the intercept calls the pointer directly, leaving no
 * low bits to carry it in.
 */
#define	DISK_TRAMPOLINE(n)						\
static int								\
disk_dispatch##n(const struct mach_msg_header *req,			\
    struct port_space *from)						\
{									\
									\
	return (disk_dispatch(disk_get(n), req, from));			\
}

DISK_TRAMPOLINE(0)
DISK_TRAMPOLINE(1)
DISK_TRAMPOLINE(2)
DISK_TRAMPOLINE(3)
DISK_TRAMPOLINE(4)
DISK_TRAMPOLINE(5)
DISK_TRAMPOLINE(6)
DISK_TRAMPOLINE(7)

_Static_assert(DISK_MAX == 8, "one trampoline per unit");

static int (*const disk_trampolines[DISK_MAX])(const struct mach_msg_header *,
    struct port_space *) = {
	disk_dispatch0, disk_dispatch1, disk_dispatch2, disk_dispatch3,
	disk_dispatch4, disk_dispatch5, disk_dispatch6, disk_dispatch7,
};

/* ---- registry ----------------------------------------------------------- */

int
disk_attach(struct disk *dk)
{
	struct port	*ctl;
	unsigned int	 unit;
	int		 rv;

	KASSERT(dk->dk_ops != NULL && dk->dk_ops->dko_read != NULL &&
	    dk->dk_ops->dko_write != NULL && dk->dk_ops->dko_sync != NULL,
	    "disk_attach: incomplete operations");
	KASSERT(dk->dk_max_sectors != 0, "disk_attach: no transfer size");
	KASSERT(dk->dk_align != 0 && dk->dk_align <= 16 &&
	    (dk->dk_align & (dk->dk_align - 1)) == 0,
	    "disk_attach: alignment must be a power of two up to kmalloc's");

	spin_lock(&disk_lock);
	if (disk_n == DISK_MAX) {
		spin_unlock(&disk_lock);
		kprintf("disk: %s: no unit left (DISK_MAX=%u)\n",
		    dk->dk_where, (unsigned)DISK_MAX);
		return (MACH_E_NOSPACE);
	}
	unit = disk_n++;
	spin_unlock(&disk_lock);

	dk->dk_unit    = unit;
	dk->dk_name[0] = 'd';
	dk->dk_name[1] = 'i';
	dk->dk_name[2] = 's';
	dk->dk_name[3] = 'k';
	dk->dk_name[4] = (char)('0' + unit);
	dk->dk_name[5] = '\0';

	ctl = port_create_kernel_owned(PORT_SPECIAL_SERVICE,
	    (void *)(uintptr_t)disk_trampolines[unit]);
	if (ctl == NULL)
		panic("disk_attach: no port for %s", dk->dk_name);
	/* Published before the service can name it. */
	__atomic_store_n(&disks[unit], dk, __ATOMIC_RELEASE);
	rv = dev_register(dk->dk_name, ctl);
	if (rv != MACH_MSG_OK) {
		kprintf("disk: %s: dev_register failed (rv=%d)\n",
		    dk->dk_name, rv);
		return (rv);
	}

	kprintf("%s at %s: %s, %llu MiB (%llu sectors)%s%s%s%s, queue %u\n",
	    dk->dk_name, dk->dk_where, dk->dk_model,
	    (unsigned long long)(dk->dk_sectors >> 11),
	    (unsigned long long)dk->dk_sectors,
	    (dk->dk_flags & DISK_F_LBA48) != 0 ? ", lba48" : ", lba28",
	    (dk->dk_flags & DISK_F_DMA) != 0 ? ", dma" : ", pio",
	    (dk->dk_flags & DISK_F_NCQ) != 0 ? ", ncq" : "",
	    (dk->dk_flags & DISK_F_WCACHE) != 0 ? ", write cache" : "",
	    (unsigned)dk->dk_queue);
	return (0);
}

struct disk *
disk_get(unsigned int unit)
{

	if (unit >= DISK_MAX)
		return (NULL);
	return (__atomic_load_n(&disks[unit], __ATOMIC_ACQUIRE));
}

unsigned int
disk_count(void)
{
	unsigned int	n;

	spin_lock(&disk_lock);
	n = disk_n;
	spin_unlock(&disk_lock);
	return (n);
}

/* ---- I/O ---------------------------------------------------------------- */

static int
disk_range(const struct disk *dk, uint64_t lba, uint32_t count)
{

	if (count == 0 || lba >= dk->dk_sectors ||
	    count > dk->dk_sectors - lba)
		return (MACH_E_INVAL);
	return (0);
}

/*
 * One driver call, timed and counted.  `write' picks the operation; the
 * const is restored for it.
 */
static int
disk_call(struct disk *dk, bool write, uint64_t lba, uint32_t count,
    void *buf)
{
	uint64_t	t0;
	int		rv;

	t0 = tsc_read();
	if (write) {
		rv = dk->dk_ops->dko_write(dk, lba, count, buf);
		__atomic_fetch_add(&dk->dk_n_write, 1, __ATOMIC_RELAXED);
		if (rv == 0)
			__atomic_fetch_add(&dk->dk_sec_written, count,
			    __ATOMIC_RELAXED);
	} else {
		rv = dk->dk_ops->dko_read(dk, lba, count, buf);
		__atomic_fetch_add(&dk->dk_n_read, 1, __ATOMIC_RELAXED);
		if (rv == 0)
			__atomic_fetch_add(&dk->dk_sec_read, count,
			    __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&dk->dk_cycles, tsc_read() - t0, __ATOMIC_RELAXED);
	if (rv != 0)
		__atomic_fetch_add(&dk->dk_n_err, 1, __ATOMIC_RELAXED);
	return (rv);
}

static int
disk_io(unsigned int unit, bool write, uint64_t lba, uint32_t count,
    void *buf)
{
	struct disk	*dk;
	uint8_t		*bounce;
	uint8_t		*p;
	size_t		 bytes;
	size_t		 i;
	uint64_t	 total;
	uint32_t	 done;
	uint32_t	 run;
	int		 rv;
	bool		 misaligned;

	dk = disk_get(unit);
	if (dk == NULL)
		return (MACH_E_DEAD);
	rv = disk_range(dk, lba, count);
	if (rv != 0)
		return (rv);

	p = buf;
	bounce = NULL;
	misaligned = ((uintptr_t)buf & (dk->dk_align - 1)) != 0;
	/*
	 * A DMA driver gives the buffer's frames to the device, so it must
	 * be direct-map memory.  A kernel stack is not (kstack.h), and a
	 * buffer on one goes through the bounce like an odd address does.
	 */
	total = (uint64_t)count * DISK_SECTOR_BYTES;
	if ((dk->dk_flags & DISK_F_DMA) != 0 &&
	    ((uint64_t)(uintptr_t)buf >= PMM_HARD_CAP_BYTES ||
	    PMM_HARD_CAP_BYTES - (uint64_t)(uintptr_t)buf < total))
		misaligned = true;
	if (misaligned) {
		run = count < dk->dk_max_sectors ? count : dk->dk_max_sectors;
		bounce = kmalloc((size_t)run * DISK_SECTOR_BYTES);
		if (bounce == NULL)
			return (MACH_E_NOMEM);
		__atomic_fetch_add(&dk->dk_n_bounce, 1, __ATOMIC_RELAXED);
	}

	rv = 0;
	for (done = 0; done < count; done += run) {
		run = count - done;
		if (run > dk->dk_max_sectors)
			run = dk->dk_max_sectors;
		bytes = (size_t)run * DISK_SECTOR_BYTES;
		if (!misaligned) {
			rv = disk_call(dk, write, lba + done, run,
			    p + (size_t)done * DISK_SECTOR_BYTES);
		} else if (write) {
			for (i = 0; i < bytes; i++)
				bounce[i] =
				    p[(size_t)done * DISK_SECTOR_BYTES + i];
			rv = disk_call(dk, true, lba + done, run, bounce);
		} else {
			rv = disk_call(dk, false, lba + done, run, bounce);
			if (rv == 0) {
				for (i = 0; i < bytes; i++)
					p[(size_t)done * DISK_SECTOR_BYTES +
					    i] = bounce[i];
			}
		}
		if (rv != 0)
			break;
	}
	if (bounce != NULL)
		kfree(bounce);
	return (rv);
}

int
disk_read(unsigned int unit, uint64_t lba, uint32_t count, void *buf)
{

	return (disk_io(unit, false, lba, count, buf));
}

int
disk_write(unsigned int unit, uint64_t lba, uint32_t count, const void *buf)
{

	return (disk_io(unit, true, lba, count, (void *)(uintptr_t)buf));
}

int
disk_sync(unsigned int unit)
{
	struct disk	*dk;
	int		 rv;

	dk = disk_get(unit);
	if (dk == NULL)
		return (MACH_E_DEAD);
	rv = dk->dk_ops->dko_sync(dk);
	__atomic_fetch_add(&dk->dk_n_sync, 1, __ATOMIC_RELAXED);
	if (rv != 0)
		__atomic_fetch_add(&dk->dk_n_err, 1, __ATOMIC_RELAXED);
	return (rv);
}

void
disk_stats(void)
{
	struct disk	*dk;
	uint64_t	 calls;
	uint64_t	 us;
	unsigned int	 u;

	for (u = 0; u < DISK_MAX; u++) {
		dk = disk_get(u);
		if (dk == NULL)
			continue;
		calls = __atomic_load_n(&dk->dk_n_read, __ATOMIC_RELAXED) +
		    __atomic_load_n(&dk->dk_n_write, __ATOMIC_RELAXED);
		us = tsc_to_us(__atomic_load_n(&dk->dk_cycles,
		    __ATOMIC_RELAXED));
		kprintf("%s: %llu read(s) of %llu sectors, %llu write(s) of "
		    "%llu, %llu sync(s), %llu error(s), %llu bounced, %llu us "
		    "per call\n", dk->dk_name,
		    (unsigned long long)dk->dk_n_read,
		    (unsigned long long)dk->dk_sec_read,
		    (unsigned long long)dk->dk_n_write,
		    (unsigned long long)dk->dk_sec_written,
		    (unsigned long long)dk->dk_n_sync,
		    (unsigned long long)dk->dk_n_err,
		    (unsigned long long)dk->dk_n_bounce,
		    (unsigned long long)(calls != 0 ? us / calls : 0));
	}
}

/* ---- the Mach block service --------------------------------------------- */

static int
disk_reply(const struct mach_msg_header *req, struct port_space *from,
    uint8_t *buf, size_t size)
{
	struct mach_msg_header	*rhdr;

	rhdr = (struct mach_msg_header *)(void *)buf;
	rhdr->msgh_bits    = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	rhdr->msgh_size    = (uint32_t)size;
	rhdr->msgh_remote  = req->msgh_local;
	rhdr->msgh_local   = MACH_PORT_NULL;
	rhdr->msgh_voucher = 0;
	rhdr->msgh_id      = req->msgh_id;
	return (mach_msg_send(from, rhdr));
}

static int
disk_dispatch(struct disk *dk, const struct mach_msg_header *req,
    struct port_space *from)
{
	uint8_t				 gbuf[sizeof(struct mach_msg_header) +
					     sizeof(struct dev_geom_reply)];
	uint8_t				 rbuf[sizeof(struct mach_msg_header) +
					     sizeof(struct dev_block_read_reply)];
	uint8_t				 wbuf[sizeof(struct mach_msg_header) +
					     sizeof(struct dev_block_io_reply)];
	const struct dev_block_write_req *wrq;
	const struct dev_block_io_req	*irq;
	struct dev_block_read_reply	*rbody;
	struct dev_block_io_reply	*wbody;
	struct dev_geom_reply		*gbody;
	size_t				 i;
	int				 rv;

	if (dk == NULL)
		return (MACH_E_DEAD);

	switch (req->msgh_id) {
	case DEV_OP_INFO:
		return (dev_reply_info(req, from, dk->dk_name,
		    DEV_KIND_BLOCK, DEV_F_READABLE | DEV_F_WRITABLE));

	case DEV_OP_GEOM:
		gbody = (struct dev_geom_reply *)(void *)
		    (gbuf + sizeof(struct mach_msg_header));
		gbody->dgr_rv            = MACH_MSG_OK;
		gbody->dgr_sector_bytes  = DISK_SECTOR_BYTES;
		gbody->dgr_total_sectors = dk->dk_sectors;
		gbody->dgr_flags = (dk->dk_flags & DISK_F_LBA48) != 0 ? 1u : 0u;
		gbody->dgr_pad           = 0;
		for (i = 0; i < sizeof(gbody->dgr_model); i++)
			gbody->dgr_model[i] = dk->dk_model[i];
		return (disk_reply(req, from, gbuf, sizeof(gbuf)));

	case DEV_OP_READ_BLOCK:
		if (req->msgh_size < sizeof(struct mach_msg_header) +
		    sizeof(struct dev_block_io_req))
			return (MACH_E_INVAL);
		irq = (const struct dev_block_io_req *)(const void *)
		    ((const uint8_t *)req + sizeof(struct mach_msg_header));
		if (irq->dbr_count == 0 ||
		    irq->dbr_count > DEV_BLOCK_MAX_SECTORS)
			return (MACH_E_INVAL);
		rbody = (struct dev_block_read_reply *)(void *)
		    (rbuf + sizeof(struct mach_msg_header));
		for (i = 0; i < sizeof(rbody->dbr_data); i++)
			rbody->dbr_data[i] = 0;
		rv = disk_read(dk->dk_unit, irq->dbr_lba, irq->dbr_count,
		    rbody->dbr_data);
		rbody->dbr_rv    = rv;
		rbody->dbr_count = rv == 0 ? irq->dbr_count : 0;
		return (disk_reply(req, from, rbuf, sizeof(rbuf)));

	case DEV_OP_WRITE_BLOCK:
		if (req->msgh_size < sizeof(struct mach_msg_header) +
		    sizeof(struct dev_block_write_req))
			return (MACH_E_INVAL);
		wrq = (const struct dev_block_write_req *)(const void *)
		    ((const uint8_t *)req + sizeof(struct mach_msg_header));
		if (wrq->dbw_count == 0 ||
		    wrq->dbw_count > DEV_BLOCK_MAX_SECTORS)
			return (MACH_E_INVAL);
		/* A protocol write is durable on reply, so it syncs. */
		rv = disk_write(dk->dk_unit, wrq->dbw_lba, wrq->dbw_count,
		    wrq->dbw_data);
		if (rv == 0)
			rv = disk_sync(dk->dk_unit);
		/* The block cache cannot tell which pages this made stale. */
		if (rv == 0)
			bio_invalidate_drive(dk->dk_unit);
		wbody = (struct dev_block_io_reply *)(void *)
		    (wbuf + sizeof(struct mach_msg_header));
		wbody->dbr_rv      = rv;
		wbody->dbr_sectors = rv == 0 ? wrq->dbw_count : 0;
		return (disk_reply(req, from, wbuf, sizeof(wbuf)));

	case DEV_OP_SYNC:
		rv = disk_sync(dk->dk_unit);
		wbody = (struct dev_block_io_reply *)(void *)
		    (wbuf + sizeof(struct mach_msg_header));
		wbody->dbr_rv      = rv;
		wbody->dbr_sectors = 0;
		return (disk_reply(req, from, wbuf, sizeof(wbuf)));

	default:
		return (MACH_E_INVAL);
	}
}

/* ---- selftests ---------------------------------------------------------- */

#define	DST_SPAN		2048u	/* sectors compared, 1 MiB       */
#define	DST_PAGE		8u	/* sectors per short request     */
#define	DST_THREADS		4u
#define	DST_READS		64u	/* per thread                    */
#define	DST_WAIT_MS		20000u

struct dst_ctx {
	const uint8_t	*dc_ref;	/* what the span holds           */
	uint64_t	 dc_base;	/* first LBA of the span         */
	unsigned int	 dc_unit;
	unsigned int	 dc_id;
	uint32_t	 dc_seed;
	volatile uint32_t *dc_done;	/* threads finished              */
	volatile uint32_t *dc_bad;	/* mismatches and errors         */
	bool		 dc_write;
};

static uint32_t
dst_rand(uint32_t *s)
{

	*s = *s * 1664525u + 1013904223u;
	return (*s >> 8);
}

static bool
dst_same(const uint8_t *a, const uint8_t *b, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++) {
		if (a[i] != b[i])
			return (false);
	}
	return (true);
}

/* The bytes a scratch write of `lba' leaves, tagged with `pass'. */
static void
dst_fill(uint8_t *p, uint64_t lba, uint32_t count, uint32_t pass)
{
	uint32_t	*w;
	size_t		 i;
	size_t		 n;

	w = (uint32_t *)(void *)p;
	n = (size_t)count * DISK_SECTOR_BYTES / 4;
	for (i = 0; i < n; i++)
		w[i] = (uint32_t)((lba + i / 128) << 12) ^
		    (uint32_t)(i * 0x9E3779B1u) ^ pass;
}

/*
 * One of DST_THREADS at once.  Reading: random pages of the span, each
 * checked against dc_ref.  Writing: every DST_THREADS-th page from dc_id,
 * so the threads interleave without overlap.
 */
static void
dst_worker(void *arg)
{
	struct dst_ctx	*c = arg;
	uint8_t		*buf;
	uint64_t	 lba;
	uint32_t	 bad;
	uint32_t	 i;
	uint32_t	 page;

	bad = 0;
	buf = kmalloc((size_t)DST_PAGE * DISK_SECTOR_BYTES);
	if (buf == NULL) {
		bad++;
		goto out;
	}
	for (i = 0; i < DST_READS; i++) {
		if (c->dc_write) {
			page = c->dc_id + i * DST_THREADS;
			if (page >= DST_SPAN / DST_PAGE)
				break;
			lba = c->dc_base + (uint64_t)page * DST_PAGE;
			dst_fill(buf, lba, DST_PAGE, c->dc_seed);
			if (disk_write(c->dc_unit, lba, DST_PAGE, buf) != 0)
				bad++;
			continue;
		}
		page = dst_rand(&c->dc_seed) % (DST_SPAN / DST_PAGE);
		lba = c->dc_base + (uint64_t)page * DST_PAGE;
		if (disk_read(c->dc_unit, lba, DST_PAGE, buf) != 0 ||
		    !dst_same(buf, c->dc_ref + (size_t)page * DST_PAGE *
		    DISK_SECTOR_BYTES, (size_t)DST_PAGE * DISK_SECTOR_BYTES))
			bad++;
	}
	kfree(buf);
out:
	__atomic_fetch_add(c->dc_bad, bad, __ATOMIC_RELAXED);
	__atomic_fetch_add(c->dc_done, 1, __ATOMIC_RELEASE);
	thread_exit();
}

/*
 * Run DST_THREADS workers and wait for all of them: they use `ctx' and the
 * caller's buffers, so returning early would leave them on freed memory.
 * Returns false if they took longer than DST_WAIT_MS.
 */
static bool
dst_run(struct dst_ctx *ctx, unsigned int unit, uint64_t base,
    const uint8_t *ref, bool write, uint32_t seed, volatile uint32_t *bad)
{
	struct thread		*th;
	volatile uint32_t	 done;
	uint64_t		 waited;
	unsigned int		 i;
	unsigned int		 started;
	bool			 late;

	done = 0;
	started = 0;
	for (i = 0; i < DST_THREADS; i++) {
		ctx[i].dc_ref   = ref;
		ctx[i].dc_base  = base;
		ctx[i].dc_unit  = unit;
		ctx[i].dc_id    = i;
		ctx[i].dc_seed  = write ? seed : seed + i * 7919u;
		ctx[i].dc_done  = &done;
		ctx[i].dc_bad   = bad;
		ctx[i].dc_write = write;
		th = thread_create(kernel_task, dst_worker, &ctx[i],
		    "disk-selftest");
		if (th == NULL) {
			(*bad)++;
			continue;
		}
		thread_start(th);
		started++;
	}
	late = false;
	for (waited = 0; __atomic_load_n(&done, __ATOMIC_ACQUIRE) < started;
	    waited++) {
		if (waited == DST_WAIT_MS) {
			kprintf("disk: %u of %u workers still running after "
			    "%u ms -- waiting on\n",
			    started - __atomic_load_n(&done, __ATOMIC_ACQUIRE),
			    started, (unsigned)DST_WAIT_MS);
			late = true;
		}
		sched_nap_ms(1);
	}
	return (!late);
}

void
disk_selftest(void)
{
	struct dst_ctx		 ctx[DST_THREADS];
	struct disk		*dk;
	uint8_t			*a;
	uint8_t			*b;
	uint8_t			*odd;
	uint64_t		 t0;
	uint64_t		 us;
	volatile uint32_t	 bad;
	uint32_t		 i;
	int			 rv_end;
	int			 rv_dead;

	dk = disk_get(0);
	if (dk == NULL) {
		kprintf("disk: FAIL -- no disk0 to test\n");
		return;
	}
	if (dk->dk_sectors < DST_SPAN + 8) {
		kprintf("disk: FAIL -- disk0 has %llu sectors, the test reads "
		    "%u\n", (unsigned long long)dk->dk_sectors,
		    (unsigned)DST_SPAN + 8);
		return;
	}
	a   = kmalloc((size_t)DST_SPAN * DISK_SECTOR_BYTES);
	b   = kmalloc((size_t)DST_SPAN * DISK_SECTOR_BYTES);
	odd = kmalloc(4 * DISK_SECTOR_BYTES);
	if (a == NULL || b == NULL || odd == NULL) {
		kprintf("disk: FAIL -- no memory for the buffers\n");
		goto out;
	}

	/* One request against DST_SPAN / DST_PAGE short ones. */
	t0 = tsc_read();
	if (disk_read(0, 0, DST_SPAN, a) != 0) {
		kprintf("disk: FAIL -- the long read failed\n");
		goto out;
	}
	us = tsc_to_us(tsc_read() - t0);
	for (i = 0; i < DST_SPAN; i += DST_PAGE) {
		if (disk_read(0, i, DST_PAGE,
		    b + (size_t)i * DISK_SECTOR_BYTES) != 0) {
			kprintf("disk: FAIL -- short read at %u failed\n",
			    (unsigned)i);
			goto out;
		}
	}
	if (!dst_same(a, b, (size_t)DST_SPAN * DISK_SECTOR_BYTES)) {
		kprintf("disk: FAIL -- 1 MiB in one request and in %u "
		    "requests differ\n", (unsigned)(DST_SPAN / DST_PAGE));
		goto out;
	}

	/* The same pages from several threads at once. */
	bad = 0;
	if (!dst_run(ctx, 0, 0, a, false, (uint32_t)tsc_read(), &bad)) {
		kprintf("disk: FAIL -- concurrent readers did not finish in "
		    "%u ms\n", (unsigned)DST_WAIT_MS);
		goto out;
	}
	if (bad != 0) {
		kprintf("disk: FAIL -- %u of %u concurrent reads failed or "
		    "differed\n", (unsigned)bad,
		    (unsigned)(DST_THREADS * DST_READS));
		goto out;
	}

	/* An odd address, which a DMA engine cannot take as it is. */
	if (disk_read(0, 5, 3, odd + 1) != 0 ||
	    !dst_same(odd + 1, a + 5 * DISK_SECTOR_BYTES,
	    3 * DISK_SECTOR_BYTES)) {
		kprintf("disk: FAIL -- a read into an odd address went "
		    "wrong\n");
		goto out;
	}

	rv_end  = disk_read(0, dk->dk_sectors - 1, 2, b);
	rv_dead = disk_read(DISK_MAX, 0, 1, b);
	if (rv_end != MACH_E_INVAL || rv_dead != MACH_E_DEAD) {
		kprintf("disk: FAIL -- a read past the end gave %d, of a "
		    "missing disk %d\n", rv_end, rv_dead);
		goto out;
	}

	kprintf("disk: PASS -- %s: 1 MiB in one request equals %u requests of "
	    "4 KiB, %u threads x %u reads at once all matched, an odd buffer "
	    "came back right, reads past the end refused; one 1 MiB read "
	    "took %llu us\n", dk->dk_name, (unsigned)(DST_SPAN / DST_PAGE),
	    (unsigned)DST_THREADS, (unsigned)DST_READS,
	    (unsigned long long)us);
out:
	if (a != NULL)
		kfree(a);
	if (b != NULL)
		kfree(b);
	if (odd != NULL)
		kfree(odd);
}

int
disk_scratch_unit(void)
{

	return (disk_scratch);
}

/* The first disk whose sector 0 starts with DISK_SCRATCH_MAGIC. */
static int
dst_find_scratch(uint8_t *sec)
{
	const char	*m;
	unsigned int	 u;
	size_t		 i;

	for (u = 0; u < DISK_MAX; u++) {
		if (disk_get(u) == NULL || disk_read(u, 0, 1, sec) != 0)
			continue;
		m = DISK_SCRATCH_MAGIC;
		for (i = 0; m[i] != '\0' && sec[i] == (uint8_t)m[i]; i++)
			;
		if (m[i] == '\0')
			return ((int)u);
	}
	return (-1);
}

void
disk_scratch_selftest(void)
{
	struct dst_ctx		 ctx[DST_THREADS];
	struct disk		*dk;
	uint8_t			*a;
	uint8_t			*b;
	uint8_t			*odd;
	uint64_t		 base;
	uint64_t		 t0;
	uint64_t		 us_w;
	uint64_t		 us_r;
	volatile uint32_t	 bad;
	uint32_t		 pass;
	uint32_t		 i;
	int			 unit;

	a   = kmalloc((size_t)DST_SPAN * DISK_SECTOR_BYTES);
	b   = kmalloc((size_t)DST_SPAN * DISK_SECTOR_BYTES);
	odd = kmalloc(4 * DISK_SECTOR_BYTES);
	if (a == NULL || b == NULL || odd == NULL) {
		kprintf("disk-scratch: FAIL -- no memory for the buffers\n");
		goto out;
	}
	unit = dst_find_scratch(a);
	disk_scratch = unit;
	if (unit < 0) {
		kprintf("disk-scratch: no disk carries the scratch mark -- "
		    "the write tests did not run\n");
		goto out;
	}
	dk = disk_get((unsigned int)unit);
	base = 8;			/* sector 0 keeps the mark */
	if (dk->dk_sectors < base + 2 * DST_SPAN) {
		kprintf("disk-scratch: FAIL -- %s is too small\n",
		    dk->dk_name);
		goto out;
	}
	pass = (uint32_t)tsc_read() | 1;

	/* 1 MiB in one write, synced, read back in one read. */
	dst_fill(a, base, DST_SPAN, pass);
	t0 = tsc_read();
	if (disk_write((unsigned int)unit, base, DST_SPAN, a) != 0 ||
	    disk_sync((unsigned int)unit) != 0) {
		kprintf("disk-scratch: FAIL -- the long write or its sync "
		    "failed\n");
		goto out;
	}
	us_w = tsc_to_us(tsc_read() - t0);
	t0 = tsc_read();
	if (disk_read((unsigned int)unit, base, DST_SPAN, b) != 0 ||
	    !dst_same(a, b, (size_t)DST_SPAN * DISK_SECTOR_BYTES)) {
		kprintf("disk-scratch: FAIL -- 1 MiB written did not read "
		    "back\n");
		goto out;
	}
	us_r = tsc_to_us(tsc_read() - t0);

	/* Interleaved writers at once over the next span, then checked. */
	bad = 0;
	if (!dst_run(ctx, (unsigned int)unit, base + DST_SPAN, NULL, true,
	    pass + 1, &bad) || bad != 0) {
		kprintf("disk-scratch: FAIL -- concurrent writers: %u "
		    "failed, or not all finished\n", (unsigned)bad);
		goto out;
	}
	if (disk_sync((unsigned int)unit) != 0 ||
	    disk_read((unsigned int)unit, base + DST_SPAN, DST_SPAN, b) != 0) {
		kprintf("disk-scratch: FAIL -- reading the concurrent writes "
		    "back failed\n");
		goto out;
	}
	for (i = 0; i < DST_SPAN; i += DST_PAGE) {
		dst_fill(a, base + DST_SPAN + i, DST_PAGE, pass + 1);
		if (!dst_same(a, b + (size_t)i * DISK_SECTOR_BYTES,
		    (size_t)DST_PAGE * DISK_SECTOR_BYTES)) {
			kprintf("disk-scratch: FAIL -- page at %llu holds "
			    "something other than its concurrent write\n",
			    (unsigned long long)(base + DST_SPAN + i));
			goto out;
		}
	}

	/* From an odd address, back to an aligned one. */
	dst_fill(odd + 1, base + 3, 3, pass + 2);
	if (disk_write((unsigned int)unit, base + 3, 3, odd + 1) != 0 ||
	    disk_read((unsigned int)unit, base + 3, 3, b) != 0 ||
	    !dst_same(odd + 1, b, 3 * DISK_SECTOR_BYTES)) {
		kprintf("disk-scratch: FAIL -- a write from an odd address "
		    "did not read back\n");
		goto out;
	}
	if (disk_write((unsigned int)unit, dk->dk_sectors, 1, b) !=
	    MACH_E_INVAL) {
		kprintf("disk-scratch: FAIL -- a write past the end was not "
		    "refused\n");
		goto out;
	}

	kprintf("disk-scratch: PASS -- %s: 1 MiB written in one request "
	    "(%llu us with its sync) read back whole (%llu us); %u writers at "
	    "once left every page theirs; a write from an odd address read "
	    "back; a write past the end refused\n", dk->dk_name,
	    (unsigned long long)us_w, (unsigned long long)us_r,
	    (unsigned)DST_THREADS);
out:
	if (a != NULL)
		kfree(a);
	if (b != NULL)
		kfree(b);
	if (odd != NULL)
		kfree(odd);
}
