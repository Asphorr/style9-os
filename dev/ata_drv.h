/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _SYS_ATA_DRV_H_
#define	_SYS_ATA_DRV_H_

/*
 * Legacy ATA / IDE driver, programmed I/O.
 *
 * Probes the two ISA-legacy channels (I/O 0x1F0+0x3F6, IRQ14 and
 * 0x170+0x376, IRQ15) for up to four PATA drives (master/slave on each
 * channel) via the ATA IDENTIFY DEVICE command, and hands each drive found
 * to the disk layer (disk.h), which numbers it and serves dev/disk<N>.
 *
 *	- LBA28 + LBA48 addressing, auto-selected per command
 *	- up to 256 sectors per call; FLUSH CACHE (EXT) on sync
 *	- per-channel spinlock so master and slave serialise
 *
 * Reached two ways: as the PCI driver for an IDE function in compatibility
 * mode, or, on a machine with no PCI, by kmain calling ata_drv_init
 * directly.  Either probes once.
 *
 * Interrupt-driven where the channel raised INTRQ at probe, polled where
 * it did not.  Every wait is bounded and settles against the live status
 * register: an interrupt says a boundary was reached, not which one.
 */

void	ata_drv_init(void);

/* Print per-channel interrupt and wait counters; nothing if never probed. */
void	ata_irq_stats(void);

#endif /* !_SYS_ATA_DRV_H_ */
