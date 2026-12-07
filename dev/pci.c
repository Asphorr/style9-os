/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "acpi.h"
#include "intr.h"
#include "io.h"
#include "kmem.h"
#include "kprintf.h"
#include "panic.h"
#include "pci.h"
#include "pic.h"
#include "pmap.h"
#include "spinlock.h"

/* Configuration mechanism #1 (PCI Local Bus 3.0, 3.2.2.3.2). */
#define	PCI_CFG_ADDR		0xCF8
#define	PCI_CFG_DATA		0xCFC
#define	PCI_CFG_ENABLE		0x80000000u

#define	PCI_ECAM_MAX		4
#define	PCI_ECAM_BUS_BYTES	((size_t)1 << 20)

/* A capability list longer than the space can hold has a loop in it. */
#define	PCI_CAP_MAX		48
#define	PCI_EXTCAP_MAX		((4096 - 256) / 4)

/* Bridges nest; a deeper chain than this is a loop the bus numbers hide. */
#define	PCI_DEPTH_MAX		32

/*
 * Edge/level control of the PIIX/ICH 8259 pair, one bit per line: PCI INTx
 * is level-triggered and shared, and an edge-mode line loses the second of
 * two overlapping assertions.
 */
#define	PCI_ELCR0		0x4D0
#define	PCI_ELCR1		0x4D1

extern const struct pci_driver *const __start_set_pci_drivers[];
extern const struct pci_driver *const __stop_set_pci_drivers[];

/* (c) after pci_init. */
static struct pci_dev_list	 pci_list = TAILQ_HEAD_INITIALIZER(pci_list);
static struct acpi_ecam		 pci_ecam[PCI_ECAM_MAX];
static volatile uint8_t		*pci_bus_ecam[PCI_NBUS];
static uint8_t			 pci_bus_seen[PCI_NBUS / 8];
static size_t			 pci_necam;
static size_t			 pci_ndev;
static size_t			 pci_nbus;
static bool			 pci_ports;

/* Selftest evidence, gathered while pci_init walks.  (c) */
static size_t			 pci_bar_unrestored;
static size_t			 pci_cap_runaway;

/* The port pair is one address register for everyone. */
static struct spinlock		 pci_cfg_lock = SPINLOCK_INIT("pci-cfg");

/* INTx: the functions on each 8259 line, all called on its interrupt. */
static struct spinlock		 pci_intx_lock = SPINLOCK_INIT("pci-intx");
static SLIST_HEAD(, pci_dev)	 pci_intx_lines[16];	/* (pci_intx_lock) */

static void	pci_scan_bus(uint8_t bus, unsigned int depth);
static void	pci_scan_func(uint8_t bus, uint8_t slot, uint8_t func,
		    unsigned int depth);
static void	pci_read_bars(struct pci_dev *d);
static void	pci_read_caps(struct pci_dev *d);
static void	pci_intr_entry(void *arg);
static void	pci_intx_isr(struct trapframe *tf);
static const char *pci_class_name(const struct pci_dev *d);

/* ---- raw configuration access ------------------------------------------ */

static uint32_t
port_addr(uint8_t bus, uint8_t slot, uint8_t func, unsigned int off)
{

	return (PCI_CFG_ENABLE | (uint32_t)bus << 16 | (uint32_t)slot << 11 |
	    (uint32_t)func << 8 | (off & 0xFC));
}

/* The function's ECAM page, mapping its bus on first use; NULL if none. */
static volatile uint8_t *
bus_ecam(uint8_t bus)
{
	const struct acpi_ecam	*e;
	volatile void		*va;
	size_t			 i;

	if (pci_bus_ecam[bus] != NULL)
		return (pci_bus_ecam[bus]);
	for (i = 0; i < pci_necam; i++) {
		e = &pci_ecam[i];
		if (e->ae_segment != 0 || bus < e->ae_bus_start ||
		    bus > e->ae_bus_end)
			continue;
		va = pmap_mapdev(e->ae_base + ((uint64_t)bus << 20),
		    PCI_ECAM_BUS_BYTES);
		if (va == NULL)
			return (NULL);
		pci_bus_ecam[bus] = (volatile uint8_t *)va;
		return (pci_bus_ecam[bus]);
	}
	return (NULL);
}

static volatile uint8_t *
func_ecam(uint8_t bus, uint8_t slot, uint8_t func)
{
	volatile uint8_t	*b;

	b = bus_ecam(bus);
	if (b == NULL)
		return (NULL);
	return (b + ((size_t)slot << 15 | (size_t)func << 12));
}

static uint32_t
raw_read32(volatile uint8_t *ecam, uint8_t bus, uint8_t slot, uint8_t func,
    unsigned int off)
{
	uint32_t	v;

	if (ecam != NULL)
		return (*(volatile uint32_t *)(ecam + off));
	if (!pci_ports || off >= 256)
		return (0xFFFFFFFFu);
	spin_lock(&pci_cfg_lock);
	outl(PCI_CFG_ADDR, port_addr(bus, slot, func, off));
	v = inl(PCI_CFG_DATA);
	spin_unlock(&pci_cfg_lock);
	return (v);
}

static uint16_t
raw_read16(volatile uint8_t *ecam, uint8_t bus, uint8_t slot, uint8_t func,
    unsigned int off)
{

	if (ecam != NULL)
		return (*(volatile uint16_t *)(ecam + off));
	return ((uint16_t)(raw_read32(NULL, bus, slot, func, off & ~3u) >>
	    ((off & 2) * 8)));
}

static uint8_t
raw_read8(volatile uint8_t *ecam, uint8_t bus, uint8_t slot, uint8_t func,
    unsigned int off)
{

	if (ecam != NULL)
		return (ecam[off]);
	return ((uint8_t)(raw_read32(NULL, bus, slot, func, off & ~3u) >>
	    ((off & 3) * 8)));
}

/*
 * Writes go at their own width.  A read-modify-write of the whole dword
 * would write back the status register's write-one-to-clear bits.
 */
static void
raw_write(volatile uint8_t *ecam, uint8_t bus, uint8_t slot, uint8_t func,
    unsigned int off, uint32_t v, unsigned int width)
{

	if (ecam != NULL) {
		if (width == 4)
			*(volatile uint32_t *)(ecam + off) = v;
		else if (width == 2)
			*(volatile uint16_t *)(ecam + off) = (uint16_t)v;
		else
			ecam[off] = (uint8_t)v;
		return;
	}
	if (!pci_ports || off >= 256)
		return;
	spin_lock(&pci_cfg_lock);
	outl(PCI_CFG_ADDR, port_addr(bus, slot, func, off));
	if (width == 4)
		outl(PCI_CFG_DATA, v);
	else if (width == 2)
		outw(PCI_CFG_DATA + (off & 2), (uint16_t)v);
	else
		outb(PCI_CFG_DATA + (off & 3), (uint8_t)v);
	spin_unlock(&pci_cfg_lock);
}

/* ---- per-function access ------------------------------------------------ */

static void
cfg_check(const struct pci_dev *d, unsigned int off, unsigned int width)
{

	KASSERT(d != NULL, "pci: no function");
	KASSERT((off & (width - 1)) == 0, "pci: misaligned config access");
	KASSERT(off < (d->pd_ecam != NULL ? 4096u : 256u),
	    "pci: config offset past what this function's mechanism reaches");
}

uint8_t
pci_cfg_read8(const struct pci_dev *d, unsigned int off)
{

	cfg_check(d, off, 1);
	return (raw_read8(d->pd_ecam, d->pd_bus, d->pd_slot, d->pd_func, off));
}

uint16_t
pci_cfg_read16(const struct pci_dev *d, unsigned int off)
{

	cfg_check(d, off, 2);
	return (raw_read16(d->pd_ecam, d->pd_bus, d->pd_slot, d->pd_func, off));
}

uint32_t
pci_cfg_read32(const struct pci_dev *d, unsigned int off)
{

	cfg_check(d, off, 4);
	return (raw_read32(d->pd_ecam, d->pd_bus, d->pd_slot, d->pd_func, off));
}

void
pci_cfg_write8(const struct pci_dev *d, unsigned int off, uint8_t v)
{

	cfg_check(d, off, 1);
	raw_write(d->pd_ecam, d->pd_bus, d->pd_slot, d->pd_func, off, v, 1);
}

void
pci_cfg_write16(const struct pci_dev *d, unsigned int off, uint16_t v)
{

	cfg_check(d, off, 2);
	raw_write(d->pd_ecam, d->pd_bus, d->pd_slot, d->pd_func, off, v, 2);
}

void
pci_cfg_write32(const struct pci_dev *d, unsigned int off, uint32_t v)
{

	cfg_check(d, off, 4);
	raw_write(d->pd_ecam, d->pd_bus, d->pd_slot, d->pd_func, off, v, 4);
}

uint16_t
pci_command(const struct pci_dev *d, uint16_t set, uint16_t clear)
{
	uint16_t	old;

	old = pci_cfg_read16(d, PCIR_COMMAND);
	pci_cfg_write16(d, PCIR_COMMAND, (uint16_t)((old & ~clear) | set));
	return (old);
}

static const char	pci_hex[] = "0123456789abcdef";

const char *
pci_dev_addr(const struct pci_dev *d, char *buf)
{

	buf[0] = pci_hex[d->pd_bus >> 4];
	buf[1] = pci_hex[d->pd_bus & 0xF];
	buf[2] = ':';
	buf[3] = pci_hex[d->pd_slot >> 4];
	buf[4] = pci_hex[d->pd_slot & 0xF];
	buf[5] = '.';
	buf[6] = pci_hex[d->pd_func & 0x7];
	buf[7] = '\0';
	return (buf);
}

/* ---- enumeration -------------------------------------------------------- */

size_t
pci_init(void)
{
	uint32_t	saved;
	size_t		i;
	uint8_t		func;
	uint8_t		hdr;

	/*
	 * Mechanism #1 is there if the address register keeps the enable bit;
	 * a bus without it reads back something else.
	 */
	saved = inl(PCI_CFG_ADDR);
	outl(PCI_CFG_ADDR, PCI_CFG_ENABLE);
	pci_ports = inl(PCI_CFG_ADDR) == PCI_CFG_ENABLE;
	outl(PCI_CFG_ADDR, saved);

	pci_necam = acpi_mcfg(pci_ecam, PCI_ECAM_MAX);
	for (i = 0; i < pci_necam; i++)
		kprintf("pci: ecam segment %u buses %u-%u at 0x%llx\n",
		    (unsigned)pci_ecam[i].ae_segment,
		    (unsigned)pci_ecam[i].ae_bus_start,
		    (unsigned)pci_ecam[i].ae_bus_end,
		    (unsigned long long)pci_ecam[i].ae_base);
	if (!pci_ports && pci_necam == 0) {
		kprintf("pci: no configuration mechanism -- no PCI\n");
		return (0);
	}

	/*
	 * A multi-function host bridge at 00:00 is one host bridge per
	 * function, function f owning bus f; otherwise bus 0 is the root.
	 */
	hdr = raw_read8(func_ecam(0, 0, 0), 0, 0, 0, PCIR_HDRTYPE);
	if (raw_read16(func_ecam(0, 0, 0), 0, 0, 0, PCIR_VENDOR) != 0xFFFF &&
	    (hdr & PCIM_HDRTYPE_MFDEV) != 0) {
		for (func = 0; func < PCI_NFUNC; func++) {
			if (raw_read16(func_ecam(0, 0, func), 0, 0, func,
			    PCIR_VENDOR) != 0xFFFF)
				pci_scan_bus(func, 0);
		}
	} else
		pci_scan_bus(0, 0);

	kprintf("pci: %zu function(s) on %zu bus(es), configuration through "
	    "%s\n", pci_ndev, pci_nbus,
	    pci_necam != 0 ? (pci_ports ? "ecam (ports for the rest)" :
	    "ecam") : "ports 0xcf8");
	return (pci_ndev);
}

static void
pci_scan_bus(uint8_t bus, unsigned int depth)
{
	uint8_t	func;
	uint8_t	hdr;
	uint8_t	slot;

	if ((pci_bus_seen[bus / 8] & (1u << (bus % 8))) != 0)
		return;
	pci_bus_seen[bus / 8] |= (uint8_t)(1u << (bus % 8));
	pci_nbus++;

	for (slot = 0; slot < PCI_NSLOT; slot++) {
		if (raw_read16(func_ecam(bus, slot, 0), bus, slot, 0,
		    PCIR_VENDOR) == 0xFFFF)
			continue;
		pci_scan_func(bus, slot, 0, depth);
		hdr = raw_read8(func_ecam(bus, slot, 0), bus, slot, 0,
		    PCIR_HDRTYPE);
		if ((hdr & PCIM_HDRTYPE_MFDEV) == 0)
			continue;
		for (func = 1; func < PCI_NFUNC; func++) {
			if (raw_read16(func_ecam(bus, slot, func), bus, slot,
			    func, PCIR_VENDOR) != 0xFFFF)
				pci_scan_func(bus, slot, func, depth);
		}
	}
}

static void
pci_scan_func(uint8_t bus, uint8_t slot, uint8_t func, unsigned int depth)
{
	struct pci_dev	*d;
	uint8_t		*p;
	size_t		 i;

	d = kmalloc(sizeof(*d));
	if (d == NULL) {
		kprintf("pci: no memory for a function -- the scan stops "
		    "short\n");
		return;
	}
	/* A loop, not an aggregate store: the kernel has no memset. */
	p = (uint8_t *)d;
	for (i = 0; i < sizeof(*d); i++)
		p[i] = 0;
	d->pd_ecam = func_ecam(bus, slot, func);
	d->pd_bus  = bus;
	d->pd_slot = slot;
	d->pd_func = func;

	d->pd_vendor    = pci_cfg_read16(d, PCIR_VENDOR);
	d->pd_device    = pci_cfg_read16(d, PCIR_DEVICE);
	d->pd_revid     = pci_cfg_read8(d, PCIR_REVID);
	d->pd_progif    = pci_cfg_read8(d, PCIR_PROGIF);
	d->pd_subclass  = pci_cfg_read8(d, PCIR_SUBCLASS);
	d->pd_class     = pci_cfg_read8(d, PCIR_CLASS);
	d->pd_hdrtype   = pci_cfg_read8(d, PCIR_HDRTYPE) & PCIM_HDRTYPE;
	d->pd_intline   = pci_cfg_read8(d, PCIR_INTLINE);
	d->pd_intpin    = pci_cfg_read8(d, PCIR_INTPIN);
	if (d->pd_hdrtype == PCIM_HDRTYPE_NORMAL) {
		d->pd_subvendor = pci_cfg_read16(d, PCIR_SUBVENDOR);
		d->pd_subdevice = pci_cfg_read16(d, PCIR_SUBDEVICE);
	}
	pci_read_bars(d);
	pci_read_caps(d);

	TAILQ_INSERT_TAIL(&pci_list, d, pd_link);
	pci_ndev++;

	if (d->pd_hdrtype != PCIM_HDRTYPE_BRIDGE)
		return;
	d->pd_secbus = pci_cfg_read8(d, PCIR_SECBUS);
	/*
	 * Firmware numbers buses depth-first, so a bridge's secondary bus is
	 * above its own; anything else is unconfigured or a loop.
	 */
	if (d->pd_secbus <= bus || depth >= PCI_DEPTH_MAX)
		return;
	pci_scan_bus(d->pd_secbus, depth + 1);
}

/*
 * Size each BAR by writing ones and reading back, decode off meanwhile so
 * the all-ones address claims nothing, and with interrupts off: a handler
 * printing to a VGA function with its decode off would lose the text.
 * Host bridges are left alone; on some chipsets their BARs map RAM.
 */
static void
pci_read_bars(struct pci_dev *d)
{
	struct pci_bar	*b;
	uint64_t	 base;
	uint64_t	 mask;
	uint32_t	 hi;
	uint32_t	 lo;
	uint32_t	 mhi;
	uint32_t	 mlo;
	unsigned int	 i;
	unsigned int	 nbar;
	uint16_t	 cmd;
	bool		 intr;

	if (d->pd_hdrtype == PCIM_HDRTYPE_NORMAL)
		nbar = 6;
	else if (d->pd_hdrtype == PCIM_HDRTYPE_BRIDGE)
		nbar = 2;
	else
		return;
	if (d->pd_class == PCIC_BRIDGE && d->pd_subclass == PCIS_BRIDGE_HOST)
		return;

	intr = intr_save_disable();
	cmd = pci_cfg_read16(d, PCIR_COMMAND);
	pci_cfg_write16(d, PCIR_COMMAND,
	    (uint16_t)(cmd & ~(PCIM_CMD_PORTEN | PCIM_CMD_MEMEN)));

	for (i = 0; i < nbar; i++) {
		b = &d->pd_bar[i];
		lo = pci_cfg_read32(d, PCIR_BAR(i));
		pci_cfg_write32(d, PCIR_BAR(i), 0xFFFFFFFFu);
		mlo = pci_cfg_read32(d, PCIR_BAR(i));
		pci_cfg_write32(d, PCIR_BAR(i), lo);
		if (pci_cfg_read32(d, PCIR_BAR(i)) != lo)
			pci_bar_unrestored++;
		if (mlo == 0 || mlo == 0xFFFFFFFFu)
			continue;		/* not implemented */

		if ((lo & PCIM_BAR_IO) != 0) {
			b->pb_flags = PCI_BAR_IO;
			b->pb_base  = lo & ~3u;
			b->pb_size  = (~(mlo & ~3u) + 1) & 0xFFFF;
			continue;
		}
		base = lo & ~0xFu;
		mask = 0xFFFFFFFF00000000ULL | (mlo & ~0xFu);
		if ((lo & PCIM_BAR_MEM_TYPE) == PCIM_BAR_MEM_64 &&
		    i + 1 < nbar) {
			hi = pci_cfg_read32(d, PCIR_BAR(i + 1));
			pci_cfg_write32(d, PCIR_BAR(i + 1), 0xFFFFFFFFu);
			mhi = pci_cfg_read32(d, PCIR_BAR(i + 1));
			pci_cfg_write32(d, PCIR_BAR(i + 1), hi);
			if (pci_cfg_read32(d, PCIR_BAR(i + 1)) != hi)
				pci_bar_unrestored++;
			base |= (uint64_t)hi << 32;
			mask  = (uint64_t)mhi << 32 | (mlo & ~0xFu);
			b->pb_flags = PCI_BAR_64;
			i++;
		}
		if ((lo & PCIM_BAR_MEM_PREFETCH) != 0)
			b->pb_flags |= PCI_BAR_PREFETCH;
		b->pb_base = base;
		b->pb_size = ~mask + 1;
	}

	pci_cfg_write16(d, PCIR_COMMAND, cmd);
	intr_restore(intr);
}

static void
pci_read_caps(struct pci_dev *d)
{
	unsigned int	n;
	uint8_t		id;
	uint8_t		ptr;

	if ((pci_cfg_read16(d, PCIR_STATUS) & PCIM_STATUS_CAPPRESENT) == 0)
		return;
	ptr = pci_cfg_read8(d, PCIR_CAP_PTR) & 0xFC;
	for (n = 0; ptr >= 0x40 && n < PCI_CAP_MAX; n++) {
		id = pci_cfg_read8(d, ptr);
		if (id == PCIY_MSI && d->pd_cap_msi == 0)
			d->pd_cap_msi = ptr;
		else if (id == PCIY_MSIX && d->pd_cap_msix == 0)
			d->pd_cap_msix = ptr;
		else if (id == PCIY_EXPRESS && d->pd_cap_pcie == 0)
			d->pd_cap_pcie = ptr;
		else if (id == PCIY_PMG && d->pd_cap_pm == 0)
			d->pd_cap_pm = ptr;
		ptr = pci_cfg_read8(d, ptr + 1) & 0xFC;
	}
	if (n == PCI_CAP_MAX)
		pci_cap_runaway++;
}

uint16_t
pci_find_cap(const struct pci_dev *d, uint8_t id)
{
	unsigned int	n;
	uint8_t		ptr;

	if ((pci_cfg_read16(d, PCIR_STATUS) & PCIM_STATUS_CAPPRESENT) == 0)
		return (0);
	ptr = pci_cfg_read8(d, PCIR_CAP_PTR) & 0xFC;
	for (n = 0; ptr >= 0x40 && n < PCI_CAP_MAX; n++) {
		if (pci_cfg_read8(d, ptr) == id)
			return (ptr);
		ptr = pci_cfg_read8(d, ptr + 1) & 0xFC;
	}
	return (0);
}

uint16_t
pci_find_extcap(const struct pci_dev *d, uint16_t id)
{
	uint32_t	hdr;
	unsigned int	n;
	unsigned int	off;

	if (d->pd_ecam == NULL || d->pd_cap_pcie == 0)
		return (0);
	off = 0x100;
	for (n = 0; n < PCI_EXTCAP_MAX; n++) {
		hdr = pci_cfg_read32(d, off);
		if (hdr == 0 || hdr == 0xFFFFFFFFu)
			return (0);
		if ((hdr & 0xFFFF) == id)
			return ((uint16_t)off);
		off = (hdr >> 20) & 0xFFC;
		if (off < 0x100)
			return (0);
	}
	return (0);
}

volatile void *
pci_bar_map(const struct pci_dev *d, unsigned int i)
{
	const struct pci_bar	*b;

	if (i >= 6)
		return (NULL);
	b = &d->pd_bar[i];
	if (b->pb_size == 0 || (b->pb_flags & PCI_BAR_IO) != 0 ||
	    b->pb_base == 0)
		return (NULL);
	return (pmap_mapdev(b->pb_base, (size_t)b->pb_size));
}

const struct pci_dev_list *
pci_devices(void)
{

	return (&pci_list);
}

/* ---- drivers ------------------------------------------------------------ */

void
pci_attach_all(void)
{
	const struct pci_driver	*const *dp;
	const struct pci_driver	*best;
	struct pci_dev		*d;
	char			 addr[8];
	int			 best_score;
	int			 rv;
	int			 score;

	TAILQ_FOREACH(d, &pci_list, pd_link) {
		if (d->pd_driver != NULL)
			continue;
		best = NULL;
		best_score = 0;
		for (dp = __start_set_pci_drivers;
		    dp < __stop_set_pci_drivers; dp++) {
			score = (*dp)->pdr_probe(d);
			if (score > best_score) {
				best = *dp;
				best_score = score;
			}
		}
		if (best == NULL)
			continue;
		d->pd_driver = best;
		rv = best->pdr_attach(d);
		if (rv != 0) {
			kprintf("pci %s: %s did not attach (%d)\n",
			    pci_dev_addr(d, addr), best->pdr_name, rv);
			d->pd_driver = NULL;
		}
	}
}

/* ---- interrupts --------------------------------------------------------- */

static int
pci_msi_enable(struct pci_dev *d)
{
	uint64_t	addr;
	uint32_t	data;
	uint16_t	cap;
	uint16_t	ctrl;

	cap = d->pd_cap_msi;
	if (cap == 0)
		return (PCI_E_NOVEC);
	if (d->pd_msi_vec == 0) {
		d->pd_msi_vec = intr_vector_alloc(d->pd_driver != NULL ?
		    d->pd_driver->pdr_name : "pci-msi", pci_intr_entry, d);
		if (d->pd_msi_vec == 0)
			return (PCI_E_NOVEC);
	}
	intr_msi_message(d->pd_msi_vec, &addr, &data);

	/* Programmed disabled, one message (MME 0), then enabled. */
	ctrl = pci_cfg_read16(d, cap + PCIR_MSI_CTRL);
	ctrl &= (uint16_t)~(PCIM_MSICTRL_MSI_ENABLE | PCIM_MSICTRL_MME_MASK);
	pci_cfg_write16(d, cap + PCIR_MSI_CTRL, ctrl);
	pci_cfg_write32(d, cap + PCIR_MSI_ADDR, (uint32_t)addr);
	if ((ctrl & PCIM_MSICTRL_64BIT) != 0) {
		pci_cfg_write32(d, cap + PCIR_MSI_ADDR_HIGH,
		    (uint32_t)(addr >> 32));
		pci_cfg_write16(d, cap + PCIR_MSI_DATA + 4, (uint16_t)data);
		if ((ctrl & PCIM_MSICTRL_VECTOR) != 0)
			pci_cfg_write32(d, cap + 0x10, 0);	/* unmask */
	} else {
		pci_cfg_write16(d, cap + PCIR_MSI_DATA, (uint16_t)data);
		if ((ctrl & PCIM_MSICTRL_VECTOR) != 0)
			pci_cfg_write32(d, cap + 0x0C, 0);
	}
	(void)pci_command(d, PCIM_CMD_INTXDIS, 0);
	pci_cfg_write16(d, cap + PCIR_MSI_CTRL,
	    (uint16_t)(ctrl | PCIM_MSICTRL_MSI_ENABLE));
	return (0);
}

static void
pci_elcr_level(unsigned int line)
{
	uint16_t	port;
	uint8_t		bit;
	uint8_t		v;

	port = line < 8 ? PCI_ELCR0 : PCI_ELCR1;
	bit  = (uint8_t)(1u << (line & 7));
	v = inb(port);
	if ((v & bit) == 0)
		outb(port, (uint8_t)(v | bit));
}

static int
pci_intx_enable(struct pci_dev *d)
{
	struct pci_dev	*o;
	irq_handler_t	 h;
	unsigned int	 line;
	bool		 listed;

	line = d->pd_intline;
	/* 0 and 0xFF mean unrouted; 2 is the cascade. */
	if (d->pd_intpin == 0 || line == 0 || line == 2 || line >= 16)
		return (PCI_E_NOVEC);

	spin_lock(&pci_intx_lock);
	h = irq_handler(line);
	if (h != NULL && h != pci_intx_isr) {
		spin_unlock(&pci_intx_lock);
		return (PCI_E_NOVEC);		/* an ISA driver owns it */
	}
	listed = false;
	SLIST_FOREACH(o, &pci_intx_lines[line], pd_intx_link) {
		if (o == d)
			listed = true;
	}
	if (!listed)
		SLIST_INSERT_HEAD(&pci_intx_lines[line], d, pd_intx_link);
	spin_unlock(&pci_intx_lock);

	if (h == NULL) {
		pci_elcr_level(line);
		irq_install(line, "pci-intx", pci_intx_isr);
	}
	(void)pci_command(d, 0, PCIM_CMD_INTXDIS);
	pic_unmask(line);
	return (0);
}

int
pci_intr_establish(struct pci_dev *d, int want, void (*fn)(void *),
    void *arg)
{

	KASSERT(fn != NULL, "pci_intr_establish: no handler");
	pci_intr_disestablish(d);
	d->pd_intr_fn  = fn;
	d->pd_intr_arg = arg;

	if (want == PCI_INTR_MSI || want == PCI_INTR_ANY) {
		d->pd_intr_kind = PCI_INTR_MSI;
		if (pci_msi_enable(d) == 0)
			return (PCI_INTR_MSI);
	}
	if (want == PCI_INTR_INTX || want == PCI_INTR_ANY) {
		d->pd_intr_kind = PCI_INTR_INTX;
		if (pci_intx_enable(d) == 0)
			return (PCI_INTR_INTX);
	}
	d->pd_intr_kind = PCI_INTR_NONE;
	return (PCI_INTR_NONE);
}

void
pci_intr_disestablish(struct pci_dev *d)
{
	uint16_t	ctrl;

	(void)pci_command(d, PCIM_CMD_INTXDIS, 0);
	if (d->pd_cap_msi != 0) {
		ctrl = pci_cfg_read16(d, d->pd_cap_msi + PCIR_MSI_CTRL);
		if ((ctrl & PCIM_MSICTRL_MSI_ENABLE) != 0)
			pci_cfg_write16(d, d->pd_cap_msi + PCIR_MSI_CTRL,
			    (uint16_t)(ctrl & ~PCIM_MSICTRL_MSI_ENABLE));
	}
	if (d->pd_intr_kind == PCI_INTR_INTX) {
		spin_lock(&pci_intx_lock);
		SLIST_REMOVE(&pci_intx_lines[d->pd_intline], d, pci_dev,
		    pd_intx_link);
		/*
		 * The last one off a level line masks it: a function nobody
		 * drives may hold it asserted, and with no handler to quiet
		 * it the line would fire for ever.
		 */
		if (SLIST_EMPTY(&pci_intx_lines[d->pd_intline]))
			pic_mask(d->pd_intline);
		spin_unlock(&pci_intx_lock);
	}
	d->pd_intr_kind = PCI_INTR_NONE;
}

static void
pci_intr_entry(void *arg)
{
	struct pci_dev	*d;

	d = arg;
	if (d->pd_intr_kind == PCI_INTR_MSI)
		d->pd_intr_fn(d->pd_intr_arg);
}

static void
pci_intx_isr(struct trapframe *tf)
{
	struct pci_dev	*d;
	unsigned int	 line;

	line = (unsigned int)(tf->tf_trapno - PIC_VEC_BASE);
	spin_lock(&pci_intx_lock);
	SLIST_FOREACH(d, &pci_intx_lines[line], pd_intx_link) {
		if (d->pd_intr_kind == PCI_INTR_INTX)
			d->pd_intr_fn(d->pd_intr_arg);
	}
	spin_unlock(&pci_intx_lock);
}

/* ---- reporting ---------------------------------------------------------- */

static const char *
pci_class_name(const struct pci_dev *d)
{

	switch (d->pd_class) {
	case 0x00:
		return ("old");
	case PCIC_STORAGE:
		switch (d->pd_subclass) {
		case PCIS_STORAGE_IDE:
			return ("ide");
		case PCIS_STORAGE_SATA:
			return (d->pd_progif == PCIP_STORAGE_SATA_AHCI ?
			    "sata ahci" : "sata");
		case 0x08:
			return ("nvme");
		default:
			return ("storage");
		}
	case 0x02:
		return ("network");
	case 0x03:
		return ("display");
	case 0x04:
		return ("multimedia");
	case 0x05:
		return ("memory");
	case PCIC_BRIDGE:
		switch (d->pd_subclass) {
		case PCIS_BRIDGE_HOST:
			return ("host bridge");
		case 0x01:
			return ("isa bridge");
		case PCIS_BRIDGE_PCI:
			return ("pci bridge");
		default:
			return ("bridge");
		}
	case 0x07:
		return ("communication");
	case 0x08:
		return ("system");
	case 0x0C:
		switch (d->pd_subclass) {
		case 0x03:
			return ("usb");
		case 0x05:
			return ("smbus");
		default:
			return ("serial bus");
		}
	default:
		return ("other");
	}
}

void
pci_print_all(void)
{
	const struct pci_bar	*b;
	struct pci_dev		*d;
	char			 addr[8];
	unsigned int		 i;

	TAILQ_FOREACH(d, &pci_list, pd_link) {
		kprintf("pci %s %04x:%04x %02x.%02x.%02x %s rev %u",
		    pci_dev_addr(d, addr), (unsigned)d->pd_vendor,
		    (unsigned)d->pd_device, (unsigned)d->pd_class,
		    (unsigned)d->pd_subclass, (unsigned)d->pd_progif,
		    pci_class_name(d), (unsigned)d->pd_revid);
		for (i = 0; i < 6; i++) {
			b = &d->pd_bar[i];
			if (b->pb_size == 0)
				continue;
			kprintf(", %s%u 0x%llx+0x%llx", (b->pb_flags &
			    PCI_BAR_IO) != 0 ? "io" : "mem", i,
			    (unsigned long long)b->pb_base,
			    (unsigned long long)b->pb_size);
		}
		if (d->pd_cap_msi != 0)
			kprintf(", msi");
		if (d->pd_cap_msix != 0)
			kprintf(", msi-x");
		if (d->pd_cap_pcie != 0)
			kprintf(", pcie");
		if (d->pd_intpin != 0)
			kprintf(", INT%c irq %u", 'A' + d->pd_intpin - 1,
			    (unsigned)d->pd_intline);
		if (d->pd_hdrtype == PCIM_HDRTYPE_BRIDGE)
			kprintf(", bus %u behind", (unsigned)d->pd_secbus);
		if (d->pd_driver != NULL)
			kprintf(" -> %s", d->pd_driver->pdr_name);
		kprintf("\n");
	}
}

void
pci_selftest(void)
{
	struct pci_dev	*d;
	uint32_t	 a;
	uint32_t	 b;
	size_t		 compared;
	size_t		 differ;
	unsigned int	 off;

	compared = 0;
	differ   = 0;
	TAILQ_FOREACH(d, &pci_list, pd_link) {
		if (d->pd_ecam == NULL || !pci_ports)
			continue;
		compared++;
		for (off = 0; off < 256; off += 4) {
			a = raw_read32(d->pd_ecam, d->pd_bus, d->pd_slot,
			    d->pd_func, off);
			b = raw_read32(NULL, d->pd_bus, d->pd_slot,
			    d->pd_func, off);
			/* Status bits move on their own. */
			if (off == PCIR_COMMAND) {
				a &= 0xFFFF;
				b &= 0xFFFF;
			}
			if (a != b) {
				if (differ < 4)
					kprintf("pci: %02x:%02x.%x +0x%02x: "
					    "ecam 0x%08x, ports 0x%08x\n",
					    (unsigned)d->pd_bus,
					    (unsigned)d->pd_slot,
					    (unsigned)d->pd_func, off,
					    (unsigned)a, (unsigned)b);
				differ++;
			}
		}
	}

	if (pci_ndev == 0) {
		kprintf("pci: PASS -- no PCI here, and nothing claimed there "
		    "was\n");
		return;
	}
	if (differ != 0 || pci_bar_unrestored != 0 || pci_cap_runaway != 0) {
		kprintf("pci: FAIL -- %zu config dword(s) differ between ecam "
		    "and the ports, %zu BAR(s) not restored after sizing, "
		    "%zu capability chain(s) without an end\n", differ,
		    pci_bar_unrestored, pci_cap_runaway);
		return;
	}
	kprintf("pci: PASS -- %zu function(s) on %zu bus(es); ecam and the "
	    "ports agree on all 64 header dwords of %zu; every BAR restored "
	    "after sizing; every capability chain ends\n", pci_ndev,
	    pci_nbus, compared);
}
