/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * heapprobe -- libSystem's malloc as a Darwin program meets it.  A
 * self-authored Darwin-ABI probe like randprobe.
 *
 *	1. 1 GiB through 64 KiB blocks, each freed before the next: more
 *	   than the machine has, so only memory given back lets it through;
 *	   a small block freed comes back to the next malloc of its size.
 *	2. 1500 blocks of mixed sizes, half freed and replaced, each
 *	   checked against its own pattern: no two overlap.
 *	3. realloc keeps the contents growing to 1 MiB and shrinking.
 *	4. posix_memalign aligns from 32 to 4096, and malloc_size covers
 *	   each request.
 *	5. calloc zeroes a block that was used before.
 *	6. A double free stops the program (abort, status 134).
 *
 * Freestanding: prototypes declared here, entry at _entry (ld -e).
 */

typedef __UINT8_TYPE__	uint8_t;
typedef __UINT32_TYPE__	uint32_t;
typedef __SIZE_TYPE__	size_t;

#define	NULL		((void *)0)

#define	CHURN_BLOCK	(64u * 1024u)
#define	CHURN_ROUNDS	16384u			/* 1 GiB in all */
#define	NLIVE		1500u
#define	BIG_BLOCK	40000u			/* past the size classes */

extern void	*malloc(size_t n);
extern void	*calloc(size_t n, size_t size);
extern void	*realloc(void *p, size_t n);
extern void	 free(void *p);
extern int	 posix_memalign(void **out, size_t align, size_t size);
extern size_t	 malloc_size(const void *p);
extern int	 fork(void);
extern int	 waitpid(int pid, int *status, int options);
extern int	 close(int fd);
extern int	 open(const char *path, int flags, ...);
extern int	 dup2(int oldfd, int newfd);
extern int	 printf(const char *fmt, ...);
extern void	 _exit(int code);
extern void	 exit(int code);

static int	fails;
static uint8_t	*live[NLIVE];
static size_t	 live_len[NLIVE];
static uint32_t	 rng = 0x2545F491u;

static void
fail(const char *what)
{

	printf("heapprobe: FAIL %s\n", what);
	fails++;
}

static void
pass(const char *what)
{

	printf("heapprobe: PASS %s\n", what);
}

static uint32_t
next(void)
{

	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return (rng);
}

static void
paint(uint8_t *p, size_t n, size_t tag)
{
	size_t	i;

	for (i = 0; i < n; i++)
		p[i] = (uint8_t)(tag * 31 + i);
}

static int
intact(const uint8_t *p, size_t n, size_t tag)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (p[i] != (uint8_t)(tag * 31 + i))
			return (0);
	return (1);
}

/* A size: mostly small, some mid, a few past the classes. */
static size_t
some_size(void)
{
	uint32_t	r;

	r = next();
	if (r % 50 == 0)
		return (BIG_BLOCK + r % 5000);
	if (r % 5 == 0)
		return (257 + r % 3000);
	return (1 + r % 256);
}

int
entry(void)
{
	uint8_t		*p;
	uint8_t		*q;
	void		*a;
	size_t		 i, n, align;
	int		 bad;
	int		 pid;
	int		 status;

	printf("heapprobe: malloc, free, realloc, posix_memalign, calloc\n");

	/* 1. Churn, and reuse. */
	bad = 0;
	for (i = 0; i < CHURN_ROUNDS; i++) {
		p = malloc(CHURN_BLOCK);
		if (p == NULL) {
			bad = 1;
			break;
		}
		p[0] = (uint8_t)i;
		p[CHURN_BLOCK - 1] = (uint8_t)i;
		free(p);
	}
	p = malloc(200);
	free(p);
	q = malloc(200);
	free(q);
	if (bad)
		fail("1 GiB through 64 KiB blocks ran the heap out");
	else if (p != q)
		fail("a freed block did not come back to the next malloc of "
		    "its size");
	else
		pass("1 GiB went through 64 KiB blocks freed as it went; a "
		    "freed block came back to the next malloc of its size");

	/* 2. Mixed sizes, half replaced, none overlapping. */
	bad = 0;
	for (i = 0; i < NLIVE; i++) {
		live_len[i] = some_size();
		live[i] = malloc(live_len[i]);
		if (live[i] == NULL) {
			bad = 1;
			break;
		}
		paint(live[i], live_len[i], i);
	}
	for (n = 0; !bad && n < 3; n++) {
		for (i = 0; i < NLIVE; i++) {
			if (next() % 2 == 0)
				continue;
			if (!intact(live[i], live_len[i], i))
				bad = 1;
			free(live[i]);
			live_len[i] = some_size();
			live[i] = malloc(live_len[i]);
			if (live[i] == NULL) {
				bad = 1;
				break;
			}
			paint(live[i], live_len[i], i);
		}
	}
	for (i = 0; i < NLIVE && live[i] != NULL; i++) {
		if (!bad && !intact(live[i], live_len[i], i))
			bad = 1;
		free(live[i]);
		live[i] = NULL;
	}
	if (bad)
		fail("a block of the mixed set was lost or overwritten");
	else
		pass("1500 blocks of mixed sizes, half replaced three times, "
		    "each kept its own bytes");

	/* 3. realloc, growing and shrinking. */
	bad = 0;
	p = malloc(16);
	paint(p, 16, 7);
	for (n = 16; n < 1024u * 1024u; n *= 2) {
		p = realloc(p, n * 2);
		if (p == NULL || !intact(p, n, 7)) {
			bad = 1;
			break;
		}
		paint(p, n * 2, 7);
	}
	if (!bad) {
		p = realloc(p, 100);
		if (p == NULL || !intact(p, 100, 7))
			bad = 1;
	}
	free(p);
	if (bad)
		fail("realloc lost the contents");
	else
		pass("realloc kept the contents growing to 1 MiB and "
		    "shrinking back");

	/* 4. posix_memalign and malloc_size. */
	bad = 0;
	for (align = 32; align <= 4096; align *= 2) {
		n = align * 3 + 5;
		if (posix_memalign(&a, align, n) != 0 || a == NULL ||
		    ((size_t)a & (align - 1)) != 0 || malloc_size(a) < n) {
			bad = 1;
			break;
		}
		paint(a, n, align);
		if (!intact(a, n, align))
			bad = 1;
		free(a);
	}
	for (n = 1; n < 100000; n = n * 3 + 1) {
		p = malloc(n);
		if (p == NULL || malloc_size(p) < n)
			bad = 1;
		free(p);
	}
	if (bad)
		fail("posix_memalign or malloc_size fell short");
	else
		pass("posix_memalign aligned 32 to 4096, and malloc_size "
		    "covered every request");

	/* 5. calloc over a used block. */
	p = malloc(1000);
	paint(p, 1000, 3);
	free(p);
	q = calloc(1, 1000);
	bad = q == NULL;
	for (i = 0; !bad && i < 1000; i++)
		if (q[i] != 0)
			bad = 1;
	free(q);
	if (bad)
		fail("calloc handed back a used block unzeroed");
	else
		pass("calloc zeroed a block that had been used");

	/* 6. A double free, in a child, whose complaint goes nowhere. */
	pid = fork();
	if (pid == 0) {
		(void)dup2(open("/dev/null", 1), 2);
		p = malloc(48);
		free(p);
		free(p);
		_exit(0);
	}
	status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    (status & 0x7F) != 0 || ((status >> 8) & 0xFF) != 134)
		fail("a double free went unnoticed");
	else
		pass("a double free stopped the program");

	if (fails != 0) {
		printf("heapprobe: %d check(s) FAILED\n", fails);
		exit(1);
	}
	printf("heapprobe: done -- every check passed\n");
	exit(0);
	return (0);
}
