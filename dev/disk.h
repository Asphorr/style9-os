/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _SYS_DISK_H_
#define	_SYS_DISK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Disks: what every block driver hands up, and what the block cache and the
 * Mach block service reach them through.
 *
 * A driver fills a struct disk (geometry, limits, three operations) and
 * calls disk_attach, which gives it the next unit number, "disk<N>", and a
 * PORT_SPECIAL_SERVICE port registered as "dev/disk<N>" answering the
 * DEV_OP_* block protocol (dev_proto.h).  Units are numbered in attach
 * order and never reused.
 *
 * disk_read and disk_write take any length and any buffer: a request
 * longer than dk_max_sectors is split, and a buffer the driver cannot use
 * where it is (dk_align) goes through a bounce buffer.  The driver's
 * operations see only requests within its limits, inside the disk, with
 * count > 0.  They may sleep; the caller holds no spinlock.
 *
 * Errors are 0 or a positive MACH_E_*, the codes the block protocol
 * carries back: MACH_E_DEAD no such disk, MACH_E_INVAL out of range or a
 * device error, MACH_E_TIMEOUT the device stopped answering, MACH_E_NOMEM.
 *
 * A write that returned 0 may sit in the device's cache, in any order with
 * other writes, until a disk_sync that began after it returns 0.
 */

#define	DISK_MAX		8
#define	DISK_SECTOR_BYTES	512u

struct disk;

struct disk_ops {
	int	(*dko_read)(struct disk *, uint64_t lba, uint32_t count,
		    void *buf);
	int	(*dko_write)(struct disk *, uint64_t lba, uint32_t count,
		    const void *buf);
	int	(*dko_sync)(struct disk *);
};

/* dk_flags: what the driver reports, for the banner and DEV_OP_GEOM. */
#define	DISK_F_LBA48		0x01
#define	DISK_F_DMA		0x02
#define	DISK_F_NCQ		0x04
#define	DISK_F_WCACHE		0x08	/* write cache on: sync matters */

/*
 * (c) set by the driver before disk_attach and constant after; (u) set by
 * disk_attach; (a) atomic counters.
 */
struct disk {
	const struct disk_ops	*dk_ops;	/* (c)                         */
	void			*dk_softc;	/* (c) the driver's            */
	uint64_t		 dk_sectors;	/* (c) 512-byte sectors        */
	uint64_t		 dk_n_read;	/* (a) driver calls            */
	uint64_t		 dk_n_write;	/* (a)                         */
	uint64_t		 dk_n_sync;	/* (a)                         */
	uint64_t		 dk_sec_read;	/* (a)                         */
	uint64_t		 dk_sec_written;/* (a)                         */
	uint64_t		 dk_n_err;	/* (a) calls that failed       */
	uint64_t		 dk_n_bounce;	/* (a) requests bounced        */
	uint64_t		 dk_cycles;	/* (a) TSC inside the driver   */
	uint32_t		 dk_max_sectors;/* (c) per driver call, > 0    */
	uint32_t		 dk_align;	/* (c) buffer alignment, 2^n   */
	uint32_t		 dk_flags;	/* (c) DISK_F_*                */
	uint32_t		 dk_queue;	/* (c) commands in flight, max */
	unsigned int		 dk_unit;	/* (u)                         */
	char			 dk_model[41];	/* (c) NUL-terminated          */
	char			 dk_where[24];	/* (c) "ahci0 port 0", ...     */
	char			 dk_name[8];	/* (u) "disk0"                 */
};

/*
 * Number the disk, register its block service and print its banner.
 * Returns 0, MACH_E_NOSPACE past DISK_MAX, or the registration's error.
 * The struct must outlive the kernel.
 */
int		disk_attach(struct disk *);

/* Unit `unit', or NULL. */
struct disk	*disk_get(unsigned int unit);

unsigned int	disk_count(void);

int		disk_read(unsigned int unit, uint64_t lba, uint32_t count,
		    void *buf);
int		disk_write(unsigned int unit, uint64_t lba, uint32_t count,
		    const void *buf);
int		disk_sync(unsigned int unit);

/* One line of counters per disk. */
void		disk_stats(void);

/*
 * Boot selftests.  disk_selftest reads disk 0 (never writes it): one long
 * request against many short ones, the same pages from several threads at
 * once, and a buffer at an odd address.  disk_scratch_selftest writes only
 * a disk whose sector 0 carries DISK_SCRATCH_MAGIC, put there by the host
 * script that made it, and restores nothing: the disk is for this.
 */
#define	DISK_SCRATCH_MAGIC	"style9 scratch disk: the kernel writes here"

void		disk_selftest(void);
void		disk_scratch_selftest(void);

/* The scratch disk's unit, or -1 if none is attached. */
int		disk_scratch_unit(void);

#endif /* !_SYS_DISK_H_ */
