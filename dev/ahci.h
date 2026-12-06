/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _SYS_AHCI_H_
#define	_SYS_AHCI_H_

/*
 * AHCI (Serial ATA Advanced Host Controller Interface 1.3.1) host bus
 * adapters: a PCI driver for class 01.06.01.  Each port with an ATA disk on
 * it becomes a disk (disk.h); ATAPI and port multipliers are not driven.
 *
 *	- DMA through a scatter-gather table per command slot, built from
 *	  the buffer's physical pages; 64-bit addresses where CAP.S64A says
 *	- every slot the HBA has (up to 32), and with NCQ (CAP.SNCQ and the
 *	  disk's IDENTIFY) that many READ/WRITE FPDMA QUEUED commands in
 *	  flight per port; FLUSH CACHE and other non-queued commands wait
 *	  for the queue to drain, and queued ones wait behind them
 *	- MSI, else the PCI interrupt line; every wait also has a deadline,
 *	  after which the port registers are read directly, so a lost
 *	  interrupt costs a slice and not a command
 *	- on a task-file or host bus error, or a command that outlives its
 *	  deadline: the port is stopped, cleared and, if the device is still
 *	  busy, COMRESET, then restarted.  A non-queued command that failed
 *	  fails; commands that were in the queue when it went down are
 *	  reissued one at a time without NCQ, so the one at fault fails alone
 *
 * Locking: one spinlock per port, taken by the interrupt handler as well,
 * guards the slot bitmaps and every command's state.  Command tables are
 * written outside it by the thread that owns the slot.
 */

/*
 * Boot selftest, after the disks attach: the interrupt delivered both ways
 * (the PCI line, then MSI again) with the data unchanged, and on the
 * scratch disk a read past the end -- non-queued, then queued -- failing
 * by itself, the port recovering, and the next reads correct.
 */
void	ahci_selftest(void);

/* One line per port: commands, interrupts, recoveries, queue depth seen. */
void	ahci_stats(void);

#endif /* !_SYS_AHCI_H_ */
