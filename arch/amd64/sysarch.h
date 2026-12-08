/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_SYSARCH_H_
#define	_MACHINE_SYSARCH_H_

#include <stdint.h>

/*
 * SYS_SYSARCH's operations: what a program can ask of this architecture
 * and of no other.  One row in the system-call table (kern/syscall.h) and
 * the operation in the first argument, so a machine feature adds a number
 * here and a case in sysarch.c, not a system call.  lib/style9.h mirrors
 * the numbers for ring 3.
 *
 * The segment bases are the calling thread's own (machine/pcb.h).  GET
 * stores the base through `arg', a uint64_t *; SET takes it in `arg' and
 * answers SYS_E_INVAL for an address that is not ring 3's.
 */
#define	AMD64_GET_FSBASE	1
#define	AMD64_SET_FSBASE	2
#define	AMD64_GET_GSBASE	3
#define	AMD64_SET_GSBASE	4

/* 0, or a negative SYS_E_*: SYS_E_NOSYS for an operation not listed. */
long	arch_sysarch(uint64_t op, uint64_t arg);

#endif /* !_MACHINE_SYSARCH_H_ */
