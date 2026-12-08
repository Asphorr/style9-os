/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdint.h>

#include "pcb.h"
#include "syscall.h"
#include "sysarch.h"

long
arch_sysarch(uint64_t op, uint64_t arg)
{
	uint64_t	base;
	int		seg;

	switch (op) {
	case AMD64_GET_FSBASE:
	case AMD64_GET_GSBASE:
		seg  = op == AMD64_GET_FSBASE ? PCB_SEG_FS : PCB_SEG_GS;
		base = pcb_get_user_base(seg);
		return (syscall_copyout((void *)(uintptr_t)arg, &base,
		    sizeof(base)));
	case AMD64_SET_FSBASE:
	case AMD64_SET_GSBASE:
		seg = op == AMD64_SET_FSBASE ? PCB_SEG_FS : PCB_SEG_GS;
		return (pcb_set_user_base(seg, arg) ? 0 : SYS_E_INVAL);
	default:
		return (SYS_E_NOSYS);
	}
}
