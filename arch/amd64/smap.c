/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stdint.h>

#include "cpufeature.h"
#include "cpufunc.h"
#include "kprintf.h"
#include "smap.h"
#include "specialreg.h"

/*
 * Supervisor Mode Access Prevention.  smap_init only detects; kmain calls
 * smap_enable_runtime right after it to set CR4.SMAP.  The bracket
 * helpers (smap_user_access_begin/end) are no-ops until then, and once it
 * is set an unbracketed user-pointer dereference #PFs the kernel.
 *
 * Supervisor Mode Execution Prevention (CR4.SMEP) lives here too: an
 * instruction fetch in ring 0 from a user page faults.  Kernel text sits
 * in the boot identity map, whose entries are supervisor-only, so nothing
 * legitimate runs from a user page; a kernel jump through a user-supplied
 * pointer becomes a fault instead of user code at ring 0.
 *
 * And User-Mode Instruction Prevention (CR4.UMIP), the third bit of the
 * kind: SGDT, SIDT, SLDT, SMSW and STR raise #GP in ring 3.  They are
 * unprivileged by an accident of history and tell a program where the
 * kernel's GDT, IDT and TSS are -- addresses of use only to an attack.  It
 * costs the kernel nothing: ring 0 executes them as before.
 */

bool		smap_enabled;
bool		smap_supported;
static bool	smep_enabled;		/* (a) set once by smep_enable */
static bool	umip_enabled;		/* (a) set once by umip_enable */

void
smap_init(void)
{

	if (!cpu_has(CPUFEAT_SMAP)) {
		kprintf("smap: not supported by this CPU\n");
		return;
	}
	smap_supported = true;
	kprintf("smap: supported by CPU\n");
}

/*
 * Set CR4.SMAP on this CPU and arm the bracket helpers.  Returns false if
 * the CPU lacks SMAP.  Idempotent.  Called from kmain before the APs are
 * released; they copy the bit in smap_init_cpu.
 */
bool
smap_enable_runtime(void)
{

	if (!smap_supported)
		return (false);
	if (smap_enabled)
		return (true);

	load_cr4(rcr4() | CR4_SMAP);
	smap_enabled = true;
	kprintf("smap: enabled (CR4.SMAP=1)\n");
	return (true);
}

/*
 * Set CR4.SMEP on this CPU.  Returns false if the CPU lacks SMEP.  Called
 * from kmain next to smap_enable_runtime, before the APs are released.
 */
bool
smep_enable(void)
{

	if (!cpu_has(CPUFEAT_SMEP)) {
		kprintf("smep: not supported by this CPU\n");
		return (false);
	}
	load_cr4(rcr4() | CR4_SMEP);
	smep_enabled = true;
	kprintf("smep: enabled (CR4.SMEP=1)\n");
	return (true);
}

/*
 * Set CR4.UMIP on this CPU.  Returns false if the CPU lacks it.  Called
 * from kmain with the other two, before the APs are released.
 */
bool
umip_enable(void)
{

	if (!cpu_has(CPUFEAT_UMIP)) {
		kprintf("umip: not supported by this CPU\n");
		return (false);
	}
	load_cr4(rcr4() | CR4_UMIP);
	umip_enabled = true;
	kprintf("umip: enabled (CR4.UMIP=1)\n");
	return (true);
}

/*
 * CR4.SMAP, SMEP and UMIP are per-CPU; the flags saying they are on are
 * not.  A CPU brought up after the enable would otherwise run without
 * them, and that CPU alone would let the kernel touch or run user pages,
 * or a program read the table registers.
 */
void
smap_init_cpu(void)
{
	uint64_t	want;

	want = (smap_enabled ? CR4_SMAP : 0) | (smep_enabled ? CR4_SMEP : 0) |
	    (umip_enabled ? CR4_UMIP : 0);
	if (want != 0)
		load_cr4(rcr4() | want);
}
