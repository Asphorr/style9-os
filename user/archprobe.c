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
 *	5. ymm0-15 loaded, then interrupts, switches and an asynchronous
 *	   signal whose handler clobbers them all: each comes back whole
 *	   (XSAVE in the switch and the signal frame).  Skipped where the
 *	   CPU or the kernel has no AVX.
 *	6. A forged sigreturn frame with every MXCSR bit set: made safe
 *	   before the restore, which would otherwise #GP in ring 0; the
 *	   child lands with MXCSR holding just the bits the CPU allows.
 *	7. A frame claiming 100 bytes of FPU state: no such save exists,
 *	   so the child is killed (SIGKILL) and nothing is restored.
 *	8. A call through a null pointer: the child dies (SIGSEGV), and the
 *	   kernel's report of it must not read the code at rip 0 the plain
 *	   way -- page zero is unmapped for the kernel too.
 *
 * Freestanding: prototypes declared here, entry at _entry (ld -e).
 */

#define	SIGKILL		9
#define	SIGTRAP		5
#define	SIGSEGV		11
#define	SIGTERM		15
#define	SIGUSR1		30

/* BSD class 2 of the Darwin syscall ABI, numbers from kern/darwin.h. */
#define	SYS_write	(0x2000000 + 4)
#define	SYS_getpid	(0x2000000 + 20)
#define	SYS_sigaction	(0x2000000 + 46)
#define	SYS_sigreturn	(0x2000000 + 184)

#define	RFLAGS_TF	0x100UL
#define	SIGFRAME_MAGIC	0x5347465231ULL		/* "SGFR1" */
#define	SIGFRAME_FULL	0x5347465232ULL		/* "SGFR2" */
#define	NONCANONICAL	0x0000800000000000ULL	/* bit 47 without 48-63 */
#define	GS_EXIT		42
#define	AVX_SKIP	77
#define	MXCSR_EXIT	0x4D

/*
 * kern/darwin.h's struct darwin_sigframe_full: 24 quads, then the FPU
 * file -- FXSAVE's 512 bytes, or XSAVE's standard format.
 */
#define	FULL_QUADS	24
#define	FULL_RIP	18
#define	FULL_RSP	19
#define	FULL_RFLAGS	20
#define	FULL_FPU_LEN	21
#define	FULL_XCR0	22
#define	FULL_FPU_OFF	192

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
extern int	 close(int fd);
extern int	 kill(int pid, int sig);
extern int	 waitpid(int pid, int *status, int options);
extern int	 nanosleep(const struct timespec *req, struct timespec *rem);
extern int	 printf(const char *fmt, ...);
extern void	*signal(int sig, void *handler);
extern void	 _exit(int code);
extern void	 exit(int code);

static int	fails;

static volatile int		avx_signalled;
static unsigned char		avx_in[16 * 32] __attribute__((aligned(32)));
static unsigned char		avx_out[16 * 32] __attribute__((aligned(32)));
static unsigned long long	full_frame[(FULL_FPU_OFF + 4096) / 8]
				    __attribute__((aligned(64)));
static unsigned char		land_stack[4096] __attribute__((aligned(16)));
static unsigned char		fx_probe[512] __attribute__((aligned(16)));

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

/* CPUID.1:ECX: OSXSAVE (bit 27) is the kernel's CR4 bit, AVX (28) the CPU's. */
static unsigned int
cpuid1_ecx(void)
{
	unsigned int	a, b, c, d;

	__asm __volatile("cpuid"
	    : "=a" (a), "=b" (b), "=c" (c), "=d" (d) : "0" (1), "2" (0));
	return (c);
}

static unsigned long long
xcr0_read(void)
{
	unsigned int	lo, hi;

	__asm __volatile("xgetbv" : "=a" (lo), "=d" (hi) : "c" (0));
	return (((unsigned long long)hi << 32) | lo);
}

static void
avx_handler(int sig)
{

	(void)sig;
	__asm __volatile(
	    "vpcmpeqd %%ymm0, %%ymm0, %%ymm0\n\t"
	    "vpcmpeqd %%ymm1, %%ymm1, %%ymm1\n\t"
	    "vpcmpeqd %%ymm2, %%ymm2, %%ymm2\n\t"
	    "vpcmpeqd %%ymm3, %%ymm3, %%ymm3\n\t"
	    "vpcmpeqd %%ymm4, %%ymm4, %%ymm4\n\t"
	    "vpcmpeqd %%ymm5, %%ymm5, %%ymm5\n\t"
	    "vpcmpeqd %%ymm6, %%ymm6, %%ymm6\n\t"
	    "vpcmpeqd %%ymm7, %%ymm7, %%ymm7\n\t"
	    "vpcmpeqd %%ymm8, %%ymm8, %%ymm8\n\t"
	    "vpcmpeqd %%ymm9, %%ymm9, %%ymm9\n\t"
	    "vpcmpeqd %%ymm10, %%ymm10, %%ymm10\n\t"
	    "vpcmpeqd %%ymm11, %%ymm11, %%ymm11\n\t"
	    "vpcmpeqd %%ymm12, %%ymm12, %%ymm12\n\t"
	    "vpcmpeqd %%ymm13, %%ymm13, %%ymm13\n\t"
	    "vpcmpeqd %%ymm14, %%ymm14, %%ymm14\n\t"
	    "vpcmpeqd %%ymm15, %%ymm15, %%ymm15"
	    : : : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
	      "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13",
	      "xmm14", "xmm15");
	avx_signalled = 1;
}

/*
 * One asm statement from the load to the store, so nothing compiled sits
 * between them to use a vector register: load, tell the parent, spin until
 * the signal has come and gone, store.
 */
static void
child_avx(int ready)
{
	unsigned int	i;
	char		r;

	if ((cpuid1_ecx() & (3u << 27)) != (3u << 27) ||
	    (xcr0_read() & 6) != 6) {
		(void)write(ready, "s", 1);
		_exit(AVX_SKIP);
	}
	(void)signal(SIGUSR1, (void *)avx_handler);
	for (i = 0; i < sizeof(avx_in); i++)
		avx_in[i] = (unsigned char)(0x5A ^ (i * 13));
	r = 'r';
	__asm __volatile(
	    "vmovdqa   0(%[in]), %%ymm0\n\t"  "vmovdqa  32(%[in]), %%ymm1\n\t"
	    "vmovdqa  64(%[in]), %%ymm2\n\t"  "vmovdqa  96(%[in]), %%ymm3\n\t"
	    "vmovdqa 128(%[in]), %%ymm4\n\t"  "vmovdqa 160(%[in]), %%ymm5\n\t"
	    "vmovdqa 192(%[in]), %%ymm6\n\t"  "vmovdqa 224(%[in]), %%ymm7\n\t"
	    "vmovdqa 256(%[in]), %%ymm8\n\t"  "vmovdqa 288(%[in]), %%ymm9\n\t"
	    "vmovdqa 320(%[in]), %%ymm10\n\t" "vmovdqa 352(%[in]), %%ymm11\n\t"
	    "vmovdqa 384(%[in]), %%ymm12\n\t" "vmovdqa 416(%[in]), %%ymm13\n\t"
	    "vmovdqa 448(%[in]), %%ymm14\n\t" "vmovdqa 480(%[in]), %%ymm15\n\t"
	    "movq %[sys], %%rax\n\t"
	    "movq %[fd], %%rdi\n\t"
	    "movq %[buf], %%rsi\n\t"
	    "movq $1, %%rdx\n\t"
	    "syscall\n"
	    "1:\tpause\n\t"
	    "cmpl $0, (%[flag])\n\t"
	    "je 1b\n\t"
	    "vmovdqa %%ymm0,    0(%[out])\n\t" "vmovdqa %%ymm1,   32(%[out])\n\t"
	    "vmovdqa %%ymm2,   64(%[out])\n\t" "vmovdqa %%ymm3,   96(%[out])\n\t"
	    "vmovdqa %%ymm4,  128(%[out])\n\t" "vmovdqa %%ymm5,  160(%[out])\n\t"
	    "vmovdqa %%ymm6,  192(%[out])\n\t" "vmovdqa %%ymm7,  224(%[out])\n\t"
	    "vmovdqa %%ymm8,  256(%[out])\n\t" "vmovdqa %%ymm9,  288(%[out])\n\t"
	    "vmovdqa %%ymm10, 320(%[out])\n\t" "vmovdqa %%ymm11, 352(%[out])\n\t"
	    "vmovdqa %%ymm12, 384(%[out])\n\t" "vmovdqa %%ymm13, 416(%[out])\n\t"
	    "vmovdqa %%ymm14, 448(%[out])\n\t" "vmovdqa %%ymm15, 480(%[out])"
	    :
	    : [in] "r" (avx_in), [out] "r" (avx_out), [flag] "r" (&avx_signalled),
	      [sys] "i" (SYS_write), [fd] "r" ((long)ready), [buf] "r" (&r)
	    : "rax", "rcx", "rdx", "rdi", "rsi", "r11", "memory", "cc",
	      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
	      "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14",
	      "xmm15");
	for (i = 0; i < sizeof(avx_in); i++)
		if (avx_out[i] != avx_in[i])
			_exit(1);
	_exit(0);
}

/* Where the forged frame resumes: report MXCSR as the kernel left it. */
static void
mxcsr_landing(void)
{
	unsigned int	mxcsr;
	unsigned int	mask;

	__asm __volatile("stmxcsr %0" : "=m" (mxcsr));
	mask = *(unsigned int *)(void *)&fx_probe[28];
	if (mask == 0)
		mask = 0xFFBF;
	_exit(mxcsr == mask ? MXCSR_EXIT : 1);
}

/*
 * An SGFR2 frame by hand, as darwin_signal_setup_frame_trap would write
 * one, but with MXCSR all ones -- or, with `fpu_len' 100, a length no save
 * has.  The FPU file is x87 and SSE only: FCW clean, nothing else set.
 */
static void
child_forged_full(unsigned long long fpu_len)
{
	unsigned char	*fpu;
	unsigned int	 i;
	long		 rv;
	int		 xsave;

	__asm __volatile("fxsave64 %0" : "=m" (fx_probe));
	xsave = (cpuid1_ecx() & (1u << 27)) != 0;
	for (i = 0; i < sizeof(full_frame) / 8; i++)
		full_frame[i] = 0;
	full_frame[0]            = SIGFRAME_FULL;
	full_frame[FULL_RIP]     = (unsigned long long)mxcsr_landing;
	full_frame[FULL_RSP]     =
	    ((unsigned long long)&land_stack[sizeof(land_stack)] & ~15ULL) - 8;
	full_frame[FULL_RFLAGS]  = 0x202;
	full_frame[FULL_XCR0]    = xsave ? xcr0_read() : 0;
	if (fpu_len == 0)
		fpu_len = xsave ? 576 : 512;
	full_frame[FULL_FPU_LEN] = fpu_len;

	fpu = (unsigned char *)&full_frame[FULL_FPU_OFF / 8];
	fpu[0] = 0x7F;				/* FCW 0x037F */
	fpu[1] = 0x03;
	fpu[24] = fpu[25] = fpu[26] = fpu[27] = 0xFF;	/* MXCSR */
	if (xsave)
		fpu[512] = 3;			/* XSTATE_BV: x87, SSE */

	__asm __volatile("syscall"
	    : "=a" (rv)
	    : "0" ((long)SYS_sigreturn), "D" (full_frame)
	    : "rcx", "r11", "memory", "cc");
	(void)rv;
	_exit(2);		/* not reached */
}

static void
child_null_call(void)
{
	void	(*volatile fn)(void);

	fn = (void (*)(void))0;
	fn();
	_exit(0);		/* not reached */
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

	if (pipe(pfd) != 0) {
		fail("pipe", 0);
		exit(1);
	}
	pid = fork();
	if (pid == 0)
		child_avx(pfd[1]);
	(void)close(pfd[1]);		/* EOF, should the child die first */
	if (pid > 0 && read(pfd[0], &c, 1) == 1 && c == 'r') {
		ts.tv_sec  = 0;
		ts.tv_nsec = 100000000;
		(void)nanosleep(&ts, (struct timespec *)0);
		(void)kill(pid, SIGUSR1);
	}
	status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid || (status & 0x7F) != 0)
		fail("the AVX child died", status);
	else if (((status >> 8) & 0xFF) == AVX_SKIP)
		printf("archprobe: skip ymm across a signal -- no AVX here "
		    "(the CPU, or a kernel that does not enable it)\n");
	else if (((status >> 8) & 0xFF) != 0)
		fail("ymm0-15 changed across interrupts, switches and a "
		    "signal handler that clobbered them", status);
	else
		pass("ymm0-15 came back whole across interrupts, switches and "
		    "an asynchronous signal whose handler clobbered them all");

	pid = fork();
	if (pid == 0)
		child_forged_full(0);
	status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    (status & 0x7F) != 0 || ((status >> 8) & 0xFF) != MXCSR_EXIT)
		fail("a sigreturn frame with every MXCSR bit set", status);
	else
		pass("a sigreturn frame with every MXCSR bit set was disarmed "
		    "before the restore: the child came back with only the "
		    "bits the CPU allows, and the kernel took no #GP");

	pid = fork();
	if (pid == 0)
		child_forged_full(100);
	expect(pid, SIGKILL, "a sigreturn frame claiming 100 bytes of FPU "
	    "state killed the child (SIGKILL), restoring nothing");

	pid = fork();
	if (pid == 0)
		child_null_call();
	expect(pid, SIGSEGV, "a call through a null pointer killed the child "
	    "(SIGSEGV), and the kernel reported it without reading page zero");

	if (fails != 0) {
		printf("archprobe: %d check(s) FAILED\n", fails);
		exit(1);
	}
	printf("archprobe: done -- every check passed\n");
	exit(0);
	return (0);
}
