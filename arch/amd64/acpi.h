/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_ACPI_H_
#define	_MACHINE_ACPI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * As much ACPI as it takes to learn which processors exist.  CPUID
 * describes the part, not how many processors the firmware brought up or
 * their APIC ids; only the MADT lists those.  No AML or namespace: an RSDP
 * scan, checksums and a table walk.
 *
 * Every step is checked -- RSDP and table checksums, entry lengths as the
 * walk consumes them -- and any failure ends the probe with a printed
 * reason, leaving the kernel on one processor.
 */

/*
 * Note where the EBDA is, from the BIOS data area in page zero, before
 * pmap_bootstrap unmaps that page.  The RSDP scan starts there.
 */
void		acpi_early_init(void);

/*
 * Find the MADT and register every usable processor in it.  Needs only the
 * boot identity map; safe with interrupts off.  Returns false if there is
 * no RSDP or no valid MADT, in which case only the running processor is
 * known.
 */
bool		acpi_madt_probe(void);

/*
 * The local APIC's register address per the MADT, or zero if it was not
 * read.  A second opinion: lapic_init uses the MSR, and acpi_madt_probe
 * reports if the two disagree.
 */
uint64_t	acpi_lapic_pa(void);

/*
 * First IO APIC's register address and the GSI its inputs start at, or
 * zero.  Recorded only; nothing routes interrupts through it yet.
 */
uint64_t	acpi_ioapic_pa(void);
uint32_t	acpi_ioapic_gsi_base(void);

/*
 * Whether the MADT says an 8259 pair is present (PCAT_COMPAT), which must
 * be masked before the IO APIC is used.
 */
bool		acpi_pcat_compat(void);

/*
 * A PCI Express enhanced configuration (ECAM) region from the MCFG: bus b
 * (ae_bus_start <= b <= ae_bus_end), device d, function f of `ae_segment'
 * is the 4 KiB at ae_base + (b << 20 | d << 15 | f << 12).  ae_base is where
 * bus 0 would be, whatever bus the region starts at.
 */
struct acpi_ecam {
	uint64_t	ae_base;
	uint16_t	ae_segment;
	uint8_t		ae_bus_start;
	uint8_t		ae_bus_end;
};

/*
 * The MCFG's regions, up to `max' of them, into `out'; returns how many.
 * Zero when there is no ACPI or no MCFG: configuration space is then
 * reachable only through the legacy ports, 256 bytes per function.
 */
size_t		acpi_mcfg(struct acpi_ecam *out, size_t max);

#endif /* !_MACHINE_ACPI_H_ */
