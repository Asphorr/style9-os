/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * archprobe -- what ring 3 can hand the kernel on the way in and out.  A
 * self-authored Darwin-ABI probe like forkprobe.  Each check runs in a
 * child the kernel must retire without faulting itself, and the parent
 * reads how the child died:
 *
 *	1. TF set across a syscall: the single step lands in ring 3 after
 *	   the return (SIGTRAP), not on the kernel's first instruction,
 *	   which would take its #DB on the user's stack.
 *	2. sigreturn to a non-canonical rip: refused before the SYSRET,
 *	   which would fault in ring 0 on Intel (SIGSEGV).
 *	3. A signal whose trampoline is non-canonical, delivered at an
 *	   interrupt to a child spinning in ring 3: refused before the IRETQ
 *	   (SIGSEGV).
 *	4. %gs reloaded in ring 3, which zeroes its base, then interrupts
 *	   and a syscall: the kernel finds its per-CPU block through SWAPGS,
 *	   not the user's base, and the child exits normally.
 *
 * Freestanding: prototypes declared here, entry at _entry (ld -e).
 */

#define	SIGTRAP		5
#define	SIGSEGV		11
#define	SIGTERM		15

/* BSD class 2 of the Darwin syscall ABI, numbers from kern/darwin.h. */
#define	SYS_getpid	(0x2000000 + 20)
#define	SYS_sigaction	(0x2000000 + 46)
#define	SYS_sigreturn	(0x2000000 + 184)

#define	RFLAGS_TF	0x100UL
#define	SIGFRAME_MAGIC	0x5347465231ULL		/* "SGFR1" */
#define	NONCANONICAL	0x0000800000000000ULL	/* bit 47 without 48-63 */
#define	GS_EXIT		42

/* kern/darwin.h's struct darwin_sigframe. */
struct sigframe {
	unsigned long long	sf_magic;
	unsigned long long	sf_signo;
	unsigned long long	sf_rip;
	unsigned long long	sf_rsp;
	unsigned long long	sf_rflags;
	unsigned long long	sf_rax;
	unsigned long long	sf_mask;
	unsigned long long	sf_pad;
};

struct timespec {
	long	tv_sec;
	long	tv_nsec;
};

extern int	 fork(void);
extern int	 pipe(int fds[2]);
extern long	 read(int fd, void *buf, unsigned long n);
extern long	 write(int fd, const void *buf, unsigned long n);
extern int	 kill(int pid, int sig);
extern int	 waitpid(int pid, int *status, int options);
extern int	 nanosleep(const struct timespec *req, struct timespec *rem);
extern int	 printf(const char *fmt, ...);
extern void	 _exit(int code);
extern void	 exit(int code);

static int	fails;

static void
fail(const char *what, int status)
{

	printf("archprobe: FAIL %s (wait status 0x%x)\n", what, status);
	fails++;
}

static void
pass(const char *what)
{

	printf("archprobe: PASS %s\n", what);
}

/* The syscall with TF already set: popfq arms it for the next insn. */
static void
child_tf(void)
{
	long	rv;

	__asm __volatile(
	    "pushfq\n\t"
	    "orq	%1, (%%rsp)\n\t"
	    "popfq\n\t"
	    "syscall\n\t"
	    "nop"
	    : "=a" (rv)
	    : "i" (RFLAGS_TF), "0" ((long)SYS_getpid)
	    : "rcx", "r11", "memory", "cc");
	(void)rv;
	_exit(0);		/* not reached: the nop single-steps */
}

static void
child_sigreturn(void)
{
	struct sigframe	f;
	long		rv;

	f.sf_magic  = SIGFRAME_MAGIC;
	f.sf_signo  = 0;
	f.sf_rip    = NONCANONICAL;
	f.sf_rsp    = (unsigned long long)&f;
	f.sf_rflags = 0x202;
	f.sf_rax    = 0;
	f.sf_mask   = 0;
	f.sf_pad    = 0;
	__asm __volatile("syscall"
	    : "=a" (rv)
	    : "0" ((long)SYS_sigreturn), "D" (&f)
	    : "rcx", "r11", "memory", "cc");
	(void)rv;
	_exit(0);		/* not reached */
}

static void
child_tramp(int ready)
{
	long	rv;

	/* Any handler; the trampoline is what is wrong. */
	__asm __volatile("syscall"
	    : "=a" (rv)
	    : "0" ((long)SYS_sigaction), "D" ((long)SIGTERM),
	      "S" ((long)&child_tramp), "d" ((long)NONCANONICAL)
	    : "rcx", "r11", "memory", "cc");
	(void)write(ready, "r", 1);
	for (;;)
		__asm __volatile("" : : : "memory");
}

static void
child_gs(void)
{
	volatile unsigned long	i;
	long			rv;

	__asm __volatile("movw %0, %%gs" : : "r" ((unsigned short)0x23));
	for (i = 0; i < 20000000; i++)	/* interrupts land in here */
		continue;
	__asm __volatile("syscall"
	    : "=a" (rv)
	    : "0" ((long)SYS_getpid)
	    : "rcx", "r11", "memory", "cc");
	(void)rv;
	_exit(GS_EXIT);
}

static void
expect(int pid, int sig, const char *what)
{
	int	status;

	status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    (status & 0x7F) != sig)
		fail(what, status);
	else
		pass(what);
}

int
entry(void)
{
	struct timespec	ts;
	char		c;
	int		pfd[2];
	int		pid;
	int		status;

	printf("archprobe: bad returns to ring 3, each in a child\n");

	pid = fork();
	if (pid == 0)
		child_tf();
	expect(pid, SIGTRAP, "a syscall made with TF set single-stepped in "
	    "ring 3 after it returned (SIGTRAP), not in the kernel");

	pid = fork();
	if (pid == 0)
		child_sigreturn();
	expect(pid, SIGSEGV, "a sigreturn to a non-canonical rip was refused "
	    "before the SYSRET (SIGSEGV)");

	if (pipe(pfd) != 0) {
		fail("pipe", 0);
		exit(1);
	}
	pid = fork();
	if (pid == 0)
		child_tramp(pfd[1]);
	/* Past its write's return, so the signal comes at an interrupt. */
	if (pid > 0 && read(pfd[0], &c, 1) == 1) {
		ts.tv_sec  = 0;
		ts.tv_nsec = 100000000;
		(void)nanosleep(&ts, (struct timespec *)0);
		(void)kill(pid, SIGTERM);
	}
	expect(pid, SIGSEGV, "a signal with a non-canonical trampoline, sent "
	    "to a child spinning in ring 3, was refused before the IRETQ "
	    "(SIGSEGV)");

	pid = fork();
	if (pid == 0)
		child_gs();
	status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    (status & 0x7F) != 0 || ((status >> 8) & 0xFF) != GS_EXIT)
		fail("a child that reloaded %gs did not exit normally", status);
	else
		pass("a child reloaded %gs in ring 3, took interrupts and a "
		    "syscall, and exited normally: the kernel's base came by "
		    "SWAPGS");

	if (fails != 0) {
		printf("archprobe: %d check(s) FAILED\n", fails);
		exit(1);
	}
	printf("archprobe: done -- every check passed\n");
	exit(0);
	return (0);
}
