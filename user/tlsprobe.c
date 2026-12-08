/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * tlsprobe -- what a Darwin program keeps behind its GS base.  A
 * self-authored Darwin-ABI probe like archprobe, built by the real
 * toolchain, so the compiler's own code for a __thread variable is what
 * runs: a call through the variable's descriptor (user/dyld.c binds it).
 *
 *	1. __thread variables: one with an initial value, an array, one that
 *	   starts as zeroes, one aligned to 64.  Each must start right, in a
 *	   block of the thread's own that dyld records in the image's slot.
 *	2. pthread_self() is the block's address, %gs:0, and errno its
 *	   second slot: a failing call's errno is read back at %gs:8.
 *	3. pthread keys: what is stored under a key comes back from
 *	   pthread_getspecific and, inline, from %gs:(key * 8), which is how
 *	   Apple's headers let compiled code reach it.
 *	4. fork: the child finds the parent's values in all of them behind
 *	   the same base, changes them, and the parent's are untouched.
 *
 * Freestanding: prototypes declared here, entry at _entry (ld -e).
 */

#include "tsd.h"

#define	EBADF		9
#define	EINVAL		22
#define	WIDE_VALUE	0x1122334455667788LL

extern int	 fork(void);
extern int	 close(int fd);
extern int	 waitpid(int pid, int *status, int options);
extern int	 printf(const char *fmt, ...);
extern void	 _exit(int code);
extern void	 exit(int code);
extern int	*__error(void);
extern void	*pthread_self(void);
extern int	 pthread_key_create(unsigned long *key, void (*dtor)(void *));
extern int	 pthread_key_delete(unsigned long key);
extern int	 pthread_setspecific(unsigned long key, const void *value);
extern void	*pthread_getspecific(unsigned long key);

static __thread int		tl_init = 42;
static __thread char		tl_text[8] = "thread";
static __thread long		tl_zero;
__thread long long		tl_wide __attribute__((aligned(64)));
static int			not_tl = 7;

static int	fails;

static void
fail(const char *what)
{

	printf("tlsprobe: FAIL %s\n", what);
	fails++;
}

static void
pass(const char *what)
{

	printf("tlsprobe: PASS %s\n", what);
}

/* By name and not inlined: the descriptor's thunk runs on every call. */
static int __attribute__((noinline))
tl_init_now(void)
{

	return (tl_init);
}

int
entry(void)
{
	volatile long long	*pw;
	volatile long		*pz;
	volatile char		*pt;
	volatile int		*pi;
	unsigned long		 block;
	unsigned long		 k1;
	unsigned long		 k2;
	void			*self;
	int			*e;
	int			 pid;
	int			 status;
	int			 ok;

	printf("tlsprobe: thread-local storage behind %%gs\n");

	pi = &tl_init;
	pt = tl_text;
	pz = &tl_zero;
	pw = &tl_wide;
	block = tsd_get(TSD_TLV_FIRST);		/* the main image is the first */
	if (*pi != 42 || pt[0] != 't' || pt[5] != 'd' || pt[6] != '\0' ||
	    *pz != 0 || *pw != 0)
		fail("a __thread variable did not start with its initial value");
	else if (((unsigned long)pw & 63) != 0)
		fail("a __thread variable aligned to 64 is not");
	else if (block == 0 || (unsigned long)pi < block ||
	    (unsigned long)pi >= block + 4096 ||
	    (unsigned long)pi == (unsigned long)&not_tl)
		fail("a __thread variable is not in the block in the image's "
		    "slot");
	else
		pass("__thread variables began with their values, their zeroes "
		    "and their alignment, in a block of the thread's own made "
		    "at first touch");
	*pi = 43;
	*pz = -5;
	*pw = WIDE_VALUE;
	pt[0] = 'T';

	self = pthread_self();
	e = __error();
	if (self == (void *)0 || (unsigned long)self != tsd_get(TSD_SELF))
		fail("pthread_self() is not what %gs:0 holds");
	else if ((void *)e != (void *)((char *)self + TSD_ERRNO * 8))
		fail("errno is not the block's second slot");
	else {
		*e = 0;
		if (close(-1) != -1 || (int)tsd_get(TSD_ERRNO) != EBADF)
			fail("close(-1) did not leave EBADF at %gs:8");
		else
			pass("pthread_self() is the block behind %gs and errno "
			    "its second slot: close(-1) left EBADF at %gs:8");
	}

	k1 = k2 = 0;
	if (pthread_key_create(&k1, (void (*)(void *))0) != 0 ||
	    pthread_key_create(&k2, (void (*)(void *))0) != 0 || k1 == k2)
		fail("two pthread keys could not be made, or are one");
	else if (pthread_getspecific(k1) != (void *)0)
		fail("a new pthread key holds something");
	else if (pthread_setspecific(k1, &not_tl) != 0 ||
	    pthread_setspecific(k2, self) != 0 ||
	    pthread_getspecific(k1) != (void *)&not_tl ||
	    pthread_getspecific(k2) != self ||
	    tsd_get(k1) != (unsigned long)&not_tl)
		fail("a value stored under a pthread key did not come back");
	else if (pthread_key_delete(k2) != 0 ||
	    pthread_setspecific(k2, self) != EINVAL)
		fail("a deleted pthread key still takes a value");
	else
		pass("pthread keys: a value stored under one came back from "
		    "pthread_getspecific and, inline, from %gs:(key * 8)");

	pid = fork();
	if (pid == 0) {
		ok = tl_init_now() == 43 && *pz == -5 && *pw == WIDE_VALUE &&
		    pt[0] == 'T' && pthread_self() == self &&
		    pthread_getspecific(k1) == (void *)&not_tl;
		*pi = 99;
		*pz = 99;
		(void)pthread_setspecific(k1, (void *)0);
		_exit(ok ? 0 : 1);
	}
	status = 1;
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
		fail("a fork child did not find the parent's thread-local "
		    "values");
	else if (tl_init_now() != 43 || *pz != -5 ||
	    pthread_getspecific(k1) != (void *)&not_tl)
		fail("a fork child's changes reached the parent");
	else
		pass("fork: the child found the parent's __thread values and "
		    "keys behind the same base, changed its own, and the "
		    "parent's were untouched");

	if (fails != 0) {
		printf("tlsprobe: %d check(s) FAILED\n", fails);
		exit(1);
	}
	printf("tlsprobe: done -- every check passed\n");
	exit(0);
	return (0);
}
