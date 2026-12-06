/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _SYS_PCI_H_
#define	_SYS_PCI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "queue.h"

/*
 * PCI and PCI Express: finding functions, describing them, handing them to
 * drivers.  Segment 0 only.
 *
 * pci_init walks the hierarchy the firmware configured -- bus numbers,
 * BARs and bridge windows are taken as found, not reassigned -- and keeps a
 * struct pci_dev per function.  pci_attach_all then offers each function to
 * every driver in the set_pci_drivers linker set; the highest probe score
 * wins, and the winner owns the function from then on.
 *
 * Configuration space, two ways:
 *
 *	mechanism	reach		cost			when
 *	ports 0xCF8	256 B		two port I/Os, a lock	no MCFG, or a bus
 *							outside its regions
 *	ECAM (MMIO)	4 KiB		one load, no lock	the MCFG covers the
 *							bus
 *
 * A function is accessed one way for its lifetime; pci_cfg_* pick it.
 *
 * Interrupts, two ways (pci_intr_establish):
 *
 *	kind	sharing		routing needed		ordering vs. DMA
 *	MSI	none		none (a vector)		the message follows the
 *							device's data writes
 *	INTx	per 8259 line	the firmware's line	none: a level line can
 *			(all handlers run)	register	beat the data
 *
 * MSI is preferred.  MSI-X is recognised (pd_cap_msix) and not set up: no
 * driver here needs more than one vector.
 */

#define	PCI_NBUS		256
#define	PCI_NSLOT		32
#define	PCI_NFUNC		8

/* Type 0 and 1 header registers (PCI Local Bus 3.0, 6.1). */
#define	PCIR_VENDOR		0x00
#define	PCIR_DEVICE		0x02
#define	PCIR_COMMAND		0x04
#define	PCIR_STATUS		0x06
#define	PCIR_REVID		0x08
#define	PCIR_PROGIF		0x09
#define	PCIR_SUBCLASS		0x0A
#define	PCIR_CLASS		0x0B
#define	PCIR_HDRTYPE		0x0E
#define	PCIR_BAR(i)		(0x10 + (i) * 4)
#define	PCIR_SUBVENDOR		0x2C
#define	PCIR_SUBDEVICE		0x2E
#define	PCIR_CAP_PTR		0x34
#define	PCIR_INTLINE		0x3C
#define	PCIR_INTPIN		0x3D
#define	PCIR_PRIBUS		0x18	/* type 1 */
#define	PCIR_SECBUS		0x19	/* type 1 */
#define	PCIR_SUBBUS		0x1A	/* type 1 */

#define	PCIM_CMD_PORTEN		0x0001
#define	PCIM_CMD_MEMEN		0x0002
#define	PCIM_CMD_BUSMASTEREN	0x0004
#define	PCIM_CMD_INTXDIS	0x0400
#define	PCIM_STATUS_INTX	0x0008
#define	PCIM_STATUS_CAPPRESENT	0x0010
#define	PCIM_HDRTYPE		0x7F
#define	PCIM_HDRTYPE_MFDEV	0x80
#define	PCIM_HDRTYPE_NORMAL	0x00
#define	PCIM_HDRTYPE_BRIDGE	0x01

#define	PCIM_BAR_IO		0x1
#define	PCIM_BAR_MEM_TYPE	0x6
#define	PCIM_BAR_MEM_64		0x4
#define	PCIM_BAR_MEM_PREFETCH	0x8

/* Capability ids (PCI 3.0 appendix H) and the MSI capability's layout. */
#define	PCIY_PMG		0x01
#define	PCIY_MSI		0x05
#define	PCIY_EXPRESS		0x10
#define	PCIY_MSIX		0x11
#define	PCIY_SATA		0x12

#define	PCIR_MSI_CTRL		0x02
#define	PCIR_MSI_ADDR		0x04
#define	PCIR_MSI_ADDR_HIGH	0x08	/* 64-bit capability only */
#define	PCIR_MSI_DATA		0x08	/* 32-bit: here; 64-bit: +4 */
#define	PCIM_MSICTRL_MSI_ENABLE	0x0001
#define	PCIM_MSICTRL_MME_MASK	0x0070
#define	PCIM_MSICTRL_64BIT	0x0080
#define	PCIM_MSICTRL_VECTOR	0x0100	/* per-vector masking */

/* Class codes. */
#define	PCIC_STORAGE		0x01
#define	PCIS_STORAGE_IDE	0x01
#define	PCIS_STORAGE_SATA	0x06
#define	PCIP_STORAGE_SATA_AHCI	0x01
#define	PCIC_BRIDGE		0x06
#define	PCIS_BRIDGE_HOST	0x00
#define	PCIS_BRIDGE_PCI		0x04

/* pci_bar.pb_flags */
#define	PCI_BAR_IO		0x01	/* port space, not memory */
#define	PCI_BAR_64		0x02	/* took the next BAR as its high half */
#define	PCI_BAR_PREFETCH	0x04

struct pci_bar {
	uint64_t	pb_base;	/* physical address or port      */
	uint64_t	pb_size;	/* bytes; 0 = not implemented    */
	uint8_t		pb_flags;
};

/* pci_dev.pd_intr_kind, and pci_intr_establish's `want' */
#define	PCI_INTR_NONE		0
#define	PCI_INTR_INTX		1
#define	PCI_INTR_MSI		2
#define	PCI_INTR_ANY		3	/* want: MSI if offered, else INTx */

struct pci_driver;

/*
 * One function.  (c) set by pci_init and constant after; (d) the attached
 * driver's, unlocked: a driver serialises its own use of its device.
 */
struct pci_dev {
	TAILQ_ENTRY(pci_dev)	 pd_link;	/* (c) all, in bus order     */
	const struct pci_driver	*pd_driver;	/* (c) after pci_attach_all  */
	void			*pd_softc;	/* (d)                       */
	volatile uint8_t	*pd_ecam;	/* (c) its 4 KiB, or NULL    */
	struct pci_bar		 pd_bar[6];	/* (c)                       */
	void			(*pd_intr_fn)(void *);	/* (d)               */
	void			*pd_intr_arg;		/* (d)               */
	SLIST_ENTRY(pci_dev)	 pd_intx_link;	/* (pci_intx_lock)           */
	unsigned int		 pd_msi_vec;	/* (d) bound once, kept      */
	uint16_t		 pd_vendor;	/* (c)                       */
	uint16_t		 pd_device;	/* (c)                       */
	uint16_t		 pd_subvendor;	/* (c)                       */
	uint16_t		 pd_subdevice;	/* (c)                       */
	uint16_t		 pd_cap_msi;	/* (c) offsets; 0 = absent   */
	uint16_t		 pd_cap_msix;	/* (c)                       */
	uint16_t		 pd_cap_pcie;	/* (c)                       */
	uint16_t		 pd_cap_pm;	/* (c)                       */
	uint8_t			 pd_bus;	/* (c)                       */
	uint8_t			 pd_slot;	/* (c)                       */
	uint8_t			 pd_func;	/* (c)                       */
	uint8_t			 pd_class;	/* (c)                       */
	uint8_t			 pd_subclass;	/* (c)                       */
	uint8_t			 pd_progif;	/* (c)                       */
	uint8_t			 pd_revid;	/* (c)                       */
	uint8_t			 pd_hdrtype;	/* (c) without the MF bit    */
	uint8_t			 pd_intline;	/* (c) the firmware's 8259 line */
	uint8_t			 pd_intpin;	/* (c) 1..4 = INTA..INTD, 0 none */
	uint8_t			 pd_secbus;	/* (c) bridges only          */
	uint8_t			 pd_intr_kind;	/* (d) PCI_INTR_*            */
};

TAILQ_HEAD(pci_dev_list, pci_dev);

/*
 * A driver.  probe returns 0 to decline, else a score; attach returns 0 or
 * a negative PCI_E_* and on failure must leave the function as it found it.
 */
struct pci_driver {
	const char	*pdr_name;
	int		(*pdr_probe)(struct pci_dev *);
	int		(*pdr_attach)(struct pci_dev *);
};

/* Put a driver in the set pci_attach_all offers functions to. */
#define	PCI_DRIVER(drv)							\
	static const struct pci_driver *const __pci_driver_##drv		\
	    __attribute__((section("set_pci_drivers"), used)) = &(drv)

/* Errors: negative, kernel-internal. */
#define	PCI_E_NODEV		(-1)	/* not there, or not this driver's  */
#define	PCI_E_NOMEM		(-2)
#define	PCI_E_NOVEC		(-3)	/* no interrupt could be had        */
#define	PCI_E_IO		(-4)	/* the device did not answer right  */

/*
 * Find and record every function.  Needs pmap (ECAM, BAR mapping), kmem and
 * ACPI probed; interrupts may be on.  Returns how many functions were found;
 * zero also when there is no PCI at all.
 */
size_t		pci_init(void);

/* Offer every function to the drivers.  After pci_init. */
void		pci_attach_all(void);

/* Every function pci_init found, in bus order. */
const struct pci_dev_list *pci_devices(void);

/* Print one line per function (the `pci' shell command). */
void		pci_print_all(void);

/*
 * Boot selftest: the two configuration mechanisms agree wherever both
 * reach, BAR sizing left every BAR as it was, and capability chains end.
 */
void		pci_selftest(void);

/* Configuration space of one function, by whichever mechanism it has. */
uint8_t		pci_cfg_read8(const struct pci_dev *, unsigned int off);
uint16_t	pci_cfg_read16(const struct pci_dev *, unsigned int off);
uint32_t	pci_cfg_read32(const struct pci_dev *, unsigned int off);
void		pci_cfg_write8(const struct pci_dev *, unsigned int off,
		    uint8_t);
void		pci_cfg_write16(const struct pci_dev *, unsigned int off,
		    uint16_t);
void		pci_cfg_write32(const struct pci_dev *, unsigned int off,
		    uint32_t);

/* Set and clear PCIM_CMD_* bits; returns the command word before. */
uint16_t	pci_command(const struct pci_dev *, uint16_t set,
		    uint16_t clear);

/*
 * Map memory BAR `i' uncacheable (pmap_mapdev).  NULL if the BAR is absent,
 * a port range, or the window is full.
 */
volatile void	*pci_bar_map(const struct pci_dev *, unsigned int i);

/* Offset of capability `id' in the standard list, or 0. */
uint16_t	pci_find_cap(const struct pci_dev *, uint8_t id);

/* Offset of PCI Express extended capability `id', or 0 (needs ECAM). */
uint16_t	pci_find_extcap(const struct pci_dev *, uint16_t id);

/*
 * Route the function's interrupt to fn(arg), the kind chosen by `want'
 * (PCI_INTR_*).  Returns the kind set up, or PCI_INTR_NONE.  The other kind
 * is turned off at the device first, so at most one is live; calling again
 * switches.  fn runs in interrupt context: no sleeping, no spinlock it does
 * not already order against interrupts.  An INTx handler must tolerate
 * being called for another device's interrupt on the same line.
 */
int		pci_intr_establish(struct pci_dev *, int want,
		    void (*fn)(void *), void *arg);

/* Silence the function's interrupt, both kinds. */
void		pci_intr_disestablish(struct pci_dev *);

/* "00:1f.2" for messages; `buf' holds at least 8 bytes. */
const char	*pci_dev_addr(const struct pci_dev *, char *buf);

#endif /* !_SYS_PCI_H_ */
