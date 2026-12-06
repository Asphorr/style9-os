/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * forkprobe -- the task table at its limit, as a Darwin program meets it.
 * A self-authored Darwin-ABI probe like randprobe.
 *
 *	1. fork until it fails: it fails with EAGAIN, after at least
 *	   MIN_CHILDREN children, and the machine is still up.
 *	2. Every child, parked in a read, dies of SIGKILL and is reaped by
 *	   pid, with that signal in its status; none is left after.
 *	3. With the table empty again, fork works: a child's exit status
 *	   comes back.
 *
 * Freestanding: prototypes declared here, entry at _entry (ld -e).
 */

#define	EAGAIN		35
#define	ECHILD		10
#define	SIGKILL		9
#define	WNOHANG		1

#define	MAX_TRIES	1024		/* past TASK_MAX: the limit is gone */
#define	MIN_CHILDREN	100

extern int	*__error(void);
extern int	 fork(void);
extern int	 pipe(int fds[2]);
extern long	 read(int fd, void *buf, unsigned long n);
extern int	 close(int fd);
extern int	 kill(int pid, int sig);
extern int	 waitpid(int pid, int *status, int options);
extern int	 printf(const char *fmt, ...);
extern void	 _exit(int code);
extern void	 exit(int code);

static int	fails;
static int	kids[MAX_TRIES];

static void
fail(const char *what)
{

	printf("forkprobe: FAIL %s\n", what);
	fails++;
}

static void
pass(const char *what)
{

	printf("forkprobe: PASS %s\n", what);
}

int
entry(void)
{
	char	c;
	int	pfd[2];
	int	n;
	int	i;
	int	pid;
	int	err;
	int	status;
	int	reaped;
	int	bad;

	printf("forkprobe: fork until the task table is full\n");
	if (pipe(pfd) != 0) {
		fail("pipe");
		exit(1);
	}

	/* 1. To the limit.  Each child waits on a pipe no one writes. */
	err = 0;
	for (n = 0; n < MAX_TRIES; n++) {
		pid = fork();
		if (pid == 0) {
			(void)close(pfd[1]);
			(void)read(pfd[0], &c, 1);
			_exit(0);
		}
		if (pid < 0) {
			err = *__error();
			break;
		}
		kids[n] = pid;
	}
	printf("forkprobe: %d children, then fork answered errno %d\n", n,
	    err);
	if (n == MAX_TRIES)
		fail("fork never failed");
	else if (err != EAGAIN)
		fail("fork failed, but not with EAGAIN");
	else if (n < MIN_CHILDREN)
		fail("fork failed with EAGAIN too soon");
	else
		pass("fork at the task limit fails with EAGAIN");

	/* 2. Kill and reap them all. */
	reaped = 0;
	bad = 0;
	for (i = 0; i < n; i++) {
		if (kill(kids[i], SIGKILL) != 0) {
			bad++;
			continue;
		}
		status = 0;
		if (waitpid(kids[i], &status, 0) != kids[i] ||
		    (status & 0x7F) != SIGKILL)
			bad++;
		else
			reaped++;
	}
	if (bad != 0 || reaped != n)
		fail("a child was not killed and reaped by pid");
	else if (waitpid(-1, &status, WNOHANG) != -1 ||
	    *__error() != ECHILD)
		fail("a child was left after the reaping");
	else
		pass("every child killed and reaped by pid, none left");
	(void)close(pfd[0]);
	(void)close(pfd[1]);

	/* 3. Room again. */
	pid = fork();
	if (pid == 0)
		_exit(7);
	status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    (status & 0x7F) != 0 || ((status >> 8) & 0xFF) != 7)
		fail("fork did not work once the table had room");
	else
		pass("fork works again once the children are gone");

	if (fails != 0) {
		printf("forkprobe: %d check(s) FAILED\n", fails);
		exit(1);
	}
	printf("forkprobe: done -- every check passed\n");
	exit(0);
	return (0);
}
