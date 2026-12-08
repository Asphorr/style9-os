/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ddb.h"
#include "kprintf.h"
#include "ksym.h"
#include "panic.h"
#include "pmap.h"
#include "trap.h"
#include "tty.h"

/*
 * Where a frame pointer is followed: the direct map (the boot and exception
 * stacks, in the image) and the stack arena (every thread's).  One anywhere
 * else is corrupt.  Inside them the frame is still read through trap_peek:
 * a chain can run off its stack into the guard under it.
 */
#define	BT_MIN_RBP	0x000000000000FFFFULL
#define	BT_MAX_RBP	0x0000000040000000ULL

volatile bool	panic_in_progress;

static void	panic_halt(void) __attribute__((noreturn));

static bool
bt_in_range(uint64_t rbp)
{

	if (rbp >= BT_MIN_RBP && rbp < BT_MAX_RBP)
		return (true);
	return (rbp >= PMAP_KSTACK_BASE &&
	    rbp < PMAP_KSTACK_BASE + PMAP_KSTACK_SIZE);
}

void
panic(const char *fmt, ...)
{
	va_list		ap;
	uintptr_t	rbp;
	void		*caller;

	/* No interrupt may touch the console or preempt the autopsy. */
	__asm__ __volatile__ ("cli");

	if (panic_in_progress) {
		/* Recursive panic; we cannot trust kprintf any more. */
		panic_halt();
	}
	panic_in_progress = true;

	caller = __builtin_return_address(0);

	/* A red badge, so the line is found on a screen of boot log. */
	tty_set_attr(TTY_ATTR(TTY_LIGHT_RED, TTY_BLACK));
	tty_puts("\n");
	tty_set_attr(TTY_ATTR(TTY_WHITE, TTY_RED));
	tty_puts("*** kernel panic:");
	tty_set_attr(TTY_ATTR(TTY_LIGHT_RED, TTY_BLACK));
	tty_puts(" ");

	va_start(ap, fmt);
	kvprintf(fmt, ap);
	va_end(ap);

	tty_puts("\n");

	tty_set_attr(TTY_ATTR(TTY_LIGHT_GRAY, TTY_BLACK));
	kprintf("called from ");
	ksym_print((uint64_t)(uintptr_t)caller);
	kprintf("\n");

	__asm__ __volatile__ ("movq %%rbp, %0" : "=r"(rbp));
	backtrace_print(rbp, 16);

	ddb_enter((uint64_t)rbp, NULL);
	/* NOTREACHED -- ddb_enter is __dead. */
}

/*
 * KASSERT failure.  panic's "called from" names kassert_fail, but the
 * message carries file:line and the backtrace the calling chain.
 */
void
kassert_fail(const char *cond, const char *file, int line, const char *msg)
{

	panic("KASSERT(%s) at %s:%d: %s", cond, file, line, msg);
}

void
backtrace_print(uintptr_t rbp, int max_frames)
{
	uint64_t	 f[2];		/* the saved rbp, the return address */
	uint64_t	 fp;
	int		 i;

	tty_set_attr(TTY_ATTR(TTY_LIGHT_GRAY, TTY_BLACK));
	kprintf("backtrace (frame pointer chain):\n");

	fp = (uint64_t)rbp;
	for (i = 0; i < max_frames; i++) {
		if (fp == 0)
			break;
		if (!bt_in_range(fp)) {
			kprintf("  rbp=0x%016lx (out of range, stopping)\n", fp);
			break;
		}
		if (trap_peek((uintptr_t)fp, f, sizeof(f)) != sizeof(f)) {
			kprintf("  rbp=0x%016lx (not mapped, stopping)\n", fp);
			break;
		}
		if (f[1] == 0)
			break;

		kprintf("  #%-2d  rip=", i);
		ksym_print(f[1]);
		kprintf("  rbp=0x%016lx\n", fp);

		fp = f[0];
	}
}

static void
panic_halt(void)
{

	tty_set_attr(TTY_ATTR(TTY_YELLOW, TTY_BLACK));
	tty_puts("system halted.\n");

	for (;;)
		__asm__ __volatile__ ("cli; hlt");
}
