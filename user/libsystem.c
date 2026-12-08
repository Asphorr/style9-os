/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

/*
 * libSystem.B.dylib -- a clean-room, minimal libSystem for Darwin binaries.
 * Not Apple's: it exports the symbol names an Apple-ABI binary imports (an
 * interface, not code) and implements each over style9's class-encoded
 * Darwin syscalls (kern/darwin.c).  Built by clang -target
 * x86_64-apple-macos + ld64.lld -dylib and bound at runtime by our dyld
 * (user/dyld.c); no Apple bits anywhere in the chain.
 *
 * The export set is what the hosted binaries (figlet, tree, coreutils,
 * gmake, dash, ...) import: stdio, malloc, string/mem, ctype/locale,
 * getopt, files and directories, processes, signals, terminals, time.
 *
 * Compiled -fno-builtin so the compiler cannot lower a body into a libc
 * call the link cannot resolve, or turn our memcpy/memset into
 * self-recursion.
 */

#pragma clang diagnostic ignored "-Wmissing-field-initializers"

typedef __UINT8_TYPE__		uint8_t;
typedef __UINT16_TYPE__		uint16_t;
typedef __UINT32_TYPE__		uint32_t;
typedef __UINT64_TYPE__		uint64_t;
typedef __INT32_TYPE__		int32_t;
typedef __INT64_TYPE__		int64_t;
typedef __SIZE_TYPE__		size_t;
typedef __PTRDIFF_TYPE__	ssize_t;
typedef __WCHAR_TYPE__		wchar_t;

#define	NULL	((void *)0)
#define	EOF	(-1)

#include "tsd.h"

/* ---- raw Darwin syscalls ------------------------------------------------ */

/*
 * One class-encoded Darwin syscall; the class is the high byte of `nr'
 * (0x2000000 = BSD).  Args in rdi/rsi/rdx (the convention continues
 * r10/r8/r9, not rcx, which `syscall' clobbers).  The result comes back in
 * rax; this helper ignores the carry flag.
 */
static long
dsys(long nr, long a, long b, long c)
{
	long	ret;

	__asm__ __volatile__("syscall"
	    : "=a"(ret)
	    : "a"(nr), "D"(a), "S"(b), "d"(c)
	    : "rcx", "r11", "memory");
	return (ret);
}

long
write(int fd, const void *buf, unsigned long n)
{
	return (dsys(0x2000004, fd, (long)buf, (long)n));	/* BSD write */
}

/*
 * atexit handlers, run by exit(3) in LIFO order; _exit(2) skips them.
 * coreutils registers gnulib's close_stdout here.
 */
#define	ATEXIT_MAX	32
static void	(*atexit_fns[ATEXIT_MAX])(void);
static int	atexit_n;

/*
 * errno's storage.  Apple's <errno.h> defines errno as (*__error()), so
 * binaries read it through that accessor.  The cell is the thread's own:
 * slot TSD_ERRNO of the block behind %gs (tsd.h), which dyld put there
 * before anything here ran.  Defined up here because setters are spread
 * through the file.
 */
static inline int *
tsd_errno(void)
{

	return ((int *)(tsd_get(TSD_SELF) + TSD_ERRNO * 8));
}
#define	g_errno		(*tsd_errno())

void
exit(int code)
{
	int	i;

	for (i = atexit_n - 1; i >= 0; i--)
		atexit_fns[i]();
	dsys(0x2000001, code, 0, 0);				/* BSD exit  */
	for (;;)
		;
}

int
getpid(void)
{
	return ((int)dsys(0x2000014, 0, 0, 0));			/* BSD getpid */
}

/*
 * A BSD-class syscall with Apple's carry-flag convention: on error the
 * kernel sets CF and returns a positive errno in %rax.  CF is captured right
 * after `syscall' and a failure becomes errno plus -1, so a caller can tell
 * EINTR from EBADF.  write/exit/getpid above ignore errors and use dsys.
 */
static long
bsd_call(long nr, long a, long b, long c)
{
	long		ret;
	unsigned char	cf;

	__asm__ __volatile__(
	    "syscall\n\t"
	    "setc %1\n"
	    : "=a"(ret), "=r"(cf)
	    : "a"(nr), "D"(a), "S"(b), "d"(c)
	    : "rcx", "r11", "memory");
	if (cf) {
		g_errno = (int)ret;
		return (-1);
	}
	return (ret);
}

static long
s_read(int fd, void *buf, unsigned long n)
{
	return (bsd_call(0x2000003, fd, (long)buf, (long)n));	  /* BSD read */
}

static int
s_close(int fd)
{
	return ((int)bsd_call(0x2000006, fd, 0, 0));		  /* BSD close */
}

static long
s_lseek(int fd, long off, int whence)
{
	return (bsd_call(0x20000C7, fd, off, whence));		  /* BSD lseek */
}

/* ---- string / memory ---------------------------------------------------- */

size_t
strlen(const char *s)
{
	const char	*p;

	p = s;
	while (*p != '\0')
		p++;
	return ((size_t)(p - s));
}

char *
strcpy(char *dst, const char *src)
{
	char	*d;

	d = dst;
	while ((*d++ = *src++) != '\0')
		;
	return (dst);
}

char *
strcat(char *dst, const char *src)
{
	char	*d;

	d = dst;
	while (*d != '\0')
		d++;
	while ((*d++ = *src++) != '\0')
		;
	return (dst);
}

char *
strchr(const char *s, int c)
{

	for (;; s++) {
		if (*s == (char)c)
			return ((char *)(unsigned long)s);
		if (*s == '\0')
			return (NULL);
	}
}

char *
strrchr(const char *s, int c)
{
	const char	*last;

	last = NULL;
	for (;; s++) {
		if (*s == (char)c)
			last = s;
		if (*s == '\0')
			return ((char *)(unsigned long)last);
	}
}

void *
memchr(const void *s, int c, size_t n)
{
	const unsigned char	*p;
	size_t			 i;

	p = (const unsigned char *)s;
	for (i = 0; i < n; i++) {
		if (p[i] == (unsigned char)c)
			return ((void *)(unsigned long)(p + i));
	}
	return (NULL);
}

void *
memcpy(void *dst, const void *src, size_t n)
{
	unsigned char		*d;
	const unsigned char	*s;
	size_t			 i;

	d = (unsigned char *)dst;
	s = (const unsigned char *)src;
	for (i = 0; i < n; i++)
		d[i] = s[i];
	return (dst);
}

void *
memset(void *b, int c, size_t n)
{
	unsigned char	*p;
	size_t		 i;

	p = (unsigned char *)b;
	for (i = 0; i < n; i++)
		p[i] = (unsigned char)c;
	return (b);
}

/* Apple spelling of bzero(); the import is ___bzero. */
void
__bzero(void *b, size_t n)
{

	(void)memset(b, 0, n);
}

/*
 * memset_pattern16 (an Apple extension): fill [b, b+len) with the 16-byte
 * pattern at `pat', truncating the last copy.
 */
void
memset_pattern16(void *b, const void *pat, size_t len)
{
	unsigned char		*d;
	const unsigned char	*p;
	size_t			 i;

	d = (unsigned char *)b;
	p = (const unsigned char *)pat;
	for (i = 0; i < len; i++)
		d[i] = p[i & 15];
}

/* ---- malloc: size classes over mmap'd arenas ---------------------------- */

/*
 * A block up to SMALL_MAX bytes is of one of NCLASSES sizes: multiples of
 * 16 to 256, then four steps to each doubling.  Blocks are cut from
 * ARENA_BYTES arenas from mmap(MAP_ANON), so pages cost frames only once
 * touched (a BSS heap would be allocated, zeroed and copied on fork in
 * full), and a freed block goes on its class's list, handed out first
 * next time.  A bigger block is a mapping of its own, which free unmaps.
 * Nothing is coalesced: a class holds on to its peak.
 *
 * Every block has a 16-byte header: the usable size (malloc_size reads it
 * at p - 16), the class or LARGE or ALIGNED, and a magic telling a live
 * block from a free one, so a pointer malloc never returned, or one freed
 * twice, stops the program as Apple's malloc does.  Sizes round to 16,
 * the alignment the SSE string paths assume.
 *
 * Single-threaded, as the rest of this file: no lock.
 */
#define	ARENA_BYTES	(256u * 1024u)
#define	SMALL_MAX	(32u * 1024u)
#define	NCLASSES	44u			/* size_class(SMALL_MAX) + 1 */
#define	CLASS_LARGE	0xFFFFu
#define	CLASS_ALIGNED	0xFFFEu
#define	MAGIC_LIVE	0x4D4C4956u		/* 'M' 'L' 'I' 'V' */
#define	MAGIC_FREE	0x4D465245u		/* 'M' 'F' 'R' 'E' */

/* <sys/mman.h>, which this file is the stand-in for. */
#define	PROT_NONE	0x00
#define	PROT_READ	0x01
#define	PROT_WRITE	0x02
#define	PROT_EXEC	0x04
#define	MAP_SHARED	0x0001
#define	MAP_PRIVATE	0x0002
#define	MAP_FIXED	0x0010
#define	MAP_ANON	0x1000
#define	MAP_FAILED	((void *)-1)

/* Defined further down, next to errno; malloc is the first thing to need it. */
void	*mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int	 munmap(void *addr, size_t len);
void	 abort(void);

struct mhdr {
	size_t		mh_size;	/* usable bytes */
	uint16_t	mh_class;	/* size class, LARGE or ALIGNED */
	uint16_t	mh_back;	/* ALIGNED: 16-byte steps to the block */
	uint32_t	mh_magic;	/* MAGIC_LIVE or MAGIC_FREE */
};

/* A free block's first word, on its class's list. */
struct mfree {
	struct mfree	*mf_next;
};

static struct mfree	*class_free[NCLASSES];
static unsigned char	*arena_cur;	/* NULL before the first arena */
static size_t		 arena_left;	/* bytes not yet cut from it   */

/* The class for `n' bytes, 0 < n <= SMALL_MAX. */
static unsigned int
size_class(size_t n)
{
	size_t		base;
	unsigned int	lg;

	if (n <= 256)
		return ((unsigned int)((n + 15) / 16 - 1));
	lg = 63u - (unsigned int)__builtin_clzll((unsigned long long)(n - 1));
	base = (size_t)1 << lg;
	return (16u + (lg - 8u) * 4u + (unsigned int)((n - 1 - base) /
	    (base / 4)));
}

/* The usable bytes of class `c'. */
static size_t
class_bytes(unsigned int c)
{
	size_t	base;

	if (c < 16)
		return ((size_t)(c + 1) * 16);
	base = (size_t)1 << (8 + (c - 16) / 4);
	return (base + (size_t)((c - 16) % 4 + 1) * (base / 4));
}

static void
malloc_fail(const char *what, const void *p)
{
	static const char	head[] = "malloc: *** error for object ";
	static const char	hex[] = "0123456789abcdef";
	char			buf[20];
	size_t			v, i;

	v = (size_t)p;
	buf[0] = '0';
	buf[1] = 'x';
	for (i = 0; i < 16; i++)
		buf[2 + i] = hex[(v >> (60 - 4 * i)) & 0xF];
	buf[18] = ':';
	buf[19] = ' ';
	(void)write(2, head, sizeof(head) - 1);
	(void)write(2, buf, sizeof(buf));
	(void)write(2, what, strlen(what));
	(void)write(2, "\n", 1);
	abort();
}

/*
 * A block of class `c' cut from the arena, a new arena mapped when this
 * one is short.  What an old arena has left is cut into the biggest
 * blocks that fit, onto their lists, rather than thrown away.
 */
static struct mhdr *
arena_cut(unsigned int c)
{
	struct mhdr	*h;
	struct mfree	*f;
	unsigned char	*a;
	size_t		 need;
	unsigned int	 k;

	need = 16 + class_bytes(c);
	if (arena_cur == NULL || arena_left < need) {
		while (arena_cur != NULL && arena_left >= 32) {
			k = size_class(arena_left - 16 < SMALL_MAX ?
			    arena_left - 16 : SMALL_MAX);
			if (class_bytes(k) > arena_left - 16)
				k--;
			h = (struct mhdr *)(void *)arena_cur;
			h->mh_size  = class_bytes(k);
			h->mh_class = (uint16_t)k;
			h->mh_back  = 0;
			h->mh_magic = MAGIC_FREE;
			f = (struct mfree *)(void *)(h + 1);
			f->mf_next = class_free[k];
			class_free[k] = f;
			arena_cur  += 16 + class_bytes(k);
			arena_left -= 16 + class_bytes(k);
		}
		a = mmap(NULL, ARENA_BYTES, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (a == MAP_FAILED)
			return (NULL);
		arena_cur  = a;
		arena_left = ARENA_BYTES;
	}
	h = (struct mhdr *)(void *)arena_cur;
	arena_cur  += need;
	arena_left -= need;
	h->mh_size  = class_bytes(c);
	h->mh_class = (uint16_t)c;
	h->mh_back  = 0;
	return (h);
}

void *
malloc(size_t n)
{
	struct mhdr	*h;
	struct mfree	*f;
	unsigned char	*m;
	size_t		 len;
	unsigned int	 c;

	if (n == 0)
		n = 1;
	if (n <= SMALL_MAX) {
		c = size_class(n);
		f = class_free[c];
		if (f != NULL) {
			h = (struct mhdr *)(void *)f - 1;
			if (h->mh_magic != MAGIC_FREE || h->mh_class != c)
				malloc_fail("free block modified after it "
				    "was freed", f);
			class_free[c] = f->mf_next;
		} else {
			h = arena_cut(c);
			if (h == NULL)
				return (NULL);
		}
		h->mh_magic = MAGIC_LIVE;
		return (h + 1);
	}

	/* A mapping of its own, the header in its first 16 bytes. */
	if (n > (size_t)-1 - 16 - 0xFFFu)
		return (NULL);
	len = (n + 16 + 0xFFFu) & ~(size_t)0xFFFu;
	m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (m == MAP_FAILED)
		return (NULL);
	h = (struct mhdr *)(void *)m;
	h->mh_size  = len - 16;
	h->mh_class = CLASS_LARGE;
	h->mh_back  = 0;
	h->mh_magic = MAGIC_LIVE;
	return (h + 1);
}

/* The live header of `p', or the program stops. */
static struct mhdr *
live_hdr(void *p, const char *what)
{
	struct mhdr	*h;

	h = (struct mhdr *)p - 1;
	if (((size_t)p & 15) != 0 || h->mh_magic != MAGIC_LIVE)
		malloc_fail(h->mh_magic == MAGIC_FREE && ((size_t)p & 15) == 0 ?
		    "pointer being freed was already freed" : what, p);
	return (h);
}

void
free(void *p)
{
	struct mhdr	*h;
	struct mfree	*f;

	if (p == NULL)
		return;
	h = live_hdr(p, "pointer being freed was not allocated");
	if (h->mh_class == CLASS_ALIGNED) {
		h->mh_magic = MAGIC_FREE;
		free((unsigned char *)p - (size_t)h->mh_back * 16);
		return;
	}
	if (h->mh_class == CLASS_LARGE) {
		h->mh_magic = MAGIC_FREE;
		(void)munmap(h, h->mh_size + 16);
		return;
	}
	if (h->mh_class >= NCLASSES)
		malloc_fail("pointer being freed was not allocated", p);
	h->mh_magic = MAGIC_FREE;
	f = p;
	f->mf_next = class_free[h->mh_class];
	class_free[h->mh_class] = f;
}

void *
realloc(void *p, size_t n)
{
	struct mhdr	*h;
	void		*q;

	if (p == NULL)
		return (malloc(n));
	h = live_hdr(p, "pointer being realloc'd was not allocated");
	/* Room enough where it is (an aligned block always moves). */
	if (h->mh_class != CLASS_ALIGNED && n <= h->mh_size &&
	    (h->mh_class == CLASS_LARGE || n == 0 ||
	    size_class(n) == h->mh_class))
		return (p);
	q = malloc(n);
	if (q == NULL)
		return (NULL);
	(void)memcpy(q, p, h->mh_size < n ? h->mh_size : n);
	free(p);
	return (q);
}

/*
 * The page size, as a constant: the host port reports the same 4096
 * (mach/host.c).
 */
int
getpagesize(void)
{

	return (4096);
}

/*
 * posix_memalign: over-allocate and round up.  Past 16 the aligned
 * pointer gets a header of its own in front, CLASS_ALIGNED, with the way
 * back to the block for free(); the gap is a multiple of 16, so it stays
 * inside the block.
 */
int
posix_memalign(void **out, size_t align, size_t size)
{
	struct mhdr	*h;
	unsigned char	*raw;
	size_t		 addr;

	/* Apple's contract: a power of two, and at least sizeof(void *). */
	if (align < sizeof(void *) || (align & (align - 1)) != 0)
		return (22);				/* EINVAL */
	if (size == 0) {
		*out = NULL;
		return (0);
	}
	if (align <= 16) {
		*out = malloc(size);
		return (*out == NULL ? 12 : 0);		/* ENOMEM */
	}
	if (align > 0xFFFFu * 16 || size > (size_t)-1 - align)
		return (12);				/* ENOMEM */
	raw = malloc(size + align);
	if (raw == NULL)
		return (12);				/* ENOMEM */
	addr = ((size_t)raw + 16 + align - 1u) & ~(align - 1u);
	h = (struct mhdr *)addr - 1;
	h->mh_size  = ((struct mhdr *)(void *)raw - 1)->mh_size -
	    (addr - (size_t)raw);
	h->mh_class = CLASS_ALIGNED;
	h->mh_back  = (uint16_t)((addr - (size_t)raw) / 16);
	h->mh_magic = MAGIC_LIVE;
	*out = (void *)addr;
	return (0);
}

/* ---- stdlib scraps ------------------------------------------------------ */

int
atoi(const char *s)
{
	int	neg;
	int	v;

	while (*s == ' ' || (*s >= '\t' && *s <= '\r'))
		s++;
	neg = 0;
	if (*s == '+' || *s == '-')
		neg = (*s++ == '-');
	v = 0;
	while (*s >= '0' && *s <= '9')
		v = v * 10 + (*s++ - '0');
	return (neg ? -v : v);
}

/* environ is defined with _NSGetEnviron below. */
extern char	**environ;

char *
getenv(const char *name)
{
	size_t	j;
	size_t	i;

	if (name == NULL || environ == NULL)
		return (NULL);
	for (i = 0; environ[i] != NULL; i++) {
		for (j = 0; name[j] != '\0' &&
		    environ[i][j] == name[j]; j++)
			;
		if (name[j] == '\0' && environ[i][j] == '=')
			return (&environ[i][j + 1]);
	}
	return (NULL);
}

/* ---- ctype / locale ----------------------------------------------------- */

/*
 * Apple's <ctype.h> inlines isspace()/isdigit()/... as a read of
 * _DefaultRuneLocale.__runetype[c] for c < 128 and a call to __maskrune()
 * otherwise; toupper()/tolower() call __toupper()/__tolower().  So
 * __runetype must sit at Apple's offset, 60 (magic[8] + encoding[32] + two
 * pointers + invalid_rune), holding the C-locale classes.  It is built at
 * compile time (a macro fan-out over 0..255) because our dyld runs no
 * initialisers.  The _CTYPE_* bit values are Apple's ABI.
 */
#define	_CT_A	0x00000100u		/* alpha   */
#define	_CT_C	0x00000200u		/* control */
#define	_CT_D	0x00000400u		/* digit   */
#define	_CT_G	0x00000800u		/* graph   */
#define	_CT_L	0x00001000u		/* lower   */
#define	_CT_P	0x00002000u		/* punct   */
#define	_CT_S	0x00004000u		/* space   */
#define	_CT_U	0x00008000u		/* upper   */
#define	_CT_X	0x00010000u		/* xdigit  */
#define	_CT_B	0x00020000u		/* blank   */
#define	_CT_R	0x00040000u		/* print   */

#define	CDIG(c)		((c) >= '0' && (c) <= '9')
#define	CUPP(c)		((c) >= 'A' && (c) <= 'Z')
#define	CLOW(c)		((c) >= 'a' && (c) <= 'z')
#define	CXDG(c)		(CDIG(c) || ((c) >= 'a' && (c) <= 'f') || \
			    ((c) >= 'A' && (c) <= 'F'))
#define	CSPC(c)		((c) == ' ' || ((c) >= '\t' && (c) <= '\r'))
#define	CBLK(c)		((c) == ' ' || (c) == '\t')
#define	CCTL(c)		((c) < 0x20 || (c) == 0x7f)
#define	CALPHA(c)	(CUPP(c) || CLOW(c))
#define	CPUN(c)		((c) >= 0x21 && (c) <= 0x7e && !CALPHA(c) && !CDIG(c))
#define	CPRN(c)		((c) >= 0x20 && (c) <= 0x7e)
#define	CGPH(c)		((c) >= 0x21 && (c) <= 0x7e)

#define	RT(c)	( \
	(CALPHA(c) ? _CT_A : 0u) | (CCTL(c) ? _CT_C : 0u) | \
	(CDIG(c)   ? _CT_D : 0u) | (CGPH(c) ? _CT_G : 0u) | \
	(CLOW(c)   ? _CT_L : 0u) | (CPUN(c) ? _CT_P : 0u) | \
	(CSPC(c)   ? _CT_S : 0u) | (CUPP(c) ? _CT_U : 0u) | \
	(CXDG(c)   ? _CT_X : 0u) | (CBLK(c) ? _CT_B : 0u) | \
	(CPRN(c)   ? _CT_R : 0u))

#define	R4(c)	RT(c), RT((c) + 1), RT((c) + 2), RT((c) + 3)
#define	R16(c)	R4(c), R4((c) + 4), R4((c) + 8), R4((c) + 12)
#define	R64(c)	R16(c), R16((c) + 16), R16((c) + 32), R16((c) + 48)
#define	R256	R64(0), R64(64), R64(128), R64(192)

typedef int	__darwin_rune_t;

typedef struct {
	__darwin_rune_t	 __min;
	__darwin_rune_t	 __max;
	__darwin_rune_t	 __map;
	uint32_t	*__types;
} _RuneEntry;

typedef struct {
	int		 __nranges;
	_RuneEntry	*__ranges;
} _RuneRange;

typedef struct {
	char		__magic[8];
	char		__encoding[32];
	void	       *__sgetrune;
	void	       *__sputrune;
	__darwin_rune_t	__invalid_rune;
	uint32_t	__runetype[256];
	__darwin_rune_t	__maplower[256];
	__darwin_rune_t	__mapupper[256];
	_RuneRange	__runetype_ext;
	_RuneRange	__maplower_ext;
	_RuneRange	__mapupper_ext;
	void	       *__variable;
	int		__variable_len;
} _RuneLocale;

_RuneLocale _DefaultRuneLocale = {
	.__runetype = { R256 },
};

/*
 * __maskrune: the ctype macros' slow path.  The rune's class masked by
 * `f'; non-ASCII has no class in the C locale.  unsigned long so all of
 * %rax is defined whatever the caller's prototype.
 */
unsigned long
__maskrune(int c, unsigned long f)
{

	if ((unsigned)c < 128)
		return ((unsigned long)_DefaultRuneLocale.__runetype[c] & f);
	return (0);
}

int
__toupper(int c)
{

	return ((c >= 'a' && c <= 'z') ? c - 32 : c);
}

int
__tolower(int c)
{

	return ((c >= 'A' && c <= 'Z') ? c + 32 : c);
}

/* ---- wide-character scraps (wchar_t == int on this ABI) ----------------- */

size_t
wcslen(const wchar_t *s)
{
	const wchar_t	*p;

	p = s;
	while (*p != 0)
		p++;
	return ((size_t)(p - s));
}

wchar_t *
wcscpy(wchar_t *dst, const wchar_t *src)
{
	wchar_t	*d;

	d = dst;
	while ((*d++ = *src++) != 0)
		;
	return (dst);
}

wchar_t *
wcscat(wchar_t *dst, const wchar_t *src)
{
	wchar_t	*d;

	d = dst;
	while (*d != 0)
		d++;
	while ((*d++ = *src++) != 0)
		;
	return (dst);
}

/* ---- stdio -------------------------------------------------------------- */

/*
 * FILE is not opaque to an Apple binary: <stdio.h> inlines getc() as
 * `(--fp->_r < 0 ? __srget(fp) : (int)(*fp->_p++))', and feof()/fileno()
 * likewise, reading struct __sFILE offsets directly (gfactor's stdin
 * reader does, and imports __srget).  So our FILE's head mirrors Apple's
 * where the macros look:
 *
 *	_r (8)		pinned <= 0, so every inlined getc calls __srget (which
 *			re-pins it) and our unbuffered read stays the one path
 *	_w (12)		pinned 0 (the __sputc inline would call __swbuf, which
 *			nothing here imports)
 *	_flags (16)	the real __SEOF bit, for feof()
 *	_file (18)	the fd, for fileno()
 *
 * _p (0) is never dereferenced while _r/_w stay non-positive, so it holds
 * our fd and eof.  Past Apple's first 20 bytes the struct is ours.
 */
typedef struct __sFILE {
	int	fd;		/* offset 0: Apple's _p, never deref'd  */
	int	eof;		/* offset 4: high half of _p            */
	int	rspace;		/* offset 8: Apple's _r -- keep <= 0    */
	int	wspace;		/* offset 12: Apple's _w -- keep 0      */
	short	aflags;		/* offset 16: Apple's _flags (__SEOF)   */
	short	afile;		/* offset 18: Apple's _file (the fd)    */
	int	unget;		/* one-char ungetc() pushback; EOF == empty */
} FILE;

#define	APPLE_SEOF	0x0020		/* Apple's __SEOF flag bit */

static FILE	__stdin_file  = { 0, 0, 0, 0, 0, 0, EOF };
static FILE	__stdout_file = { 1, 0, 0, 0, 0, 1, EOF };
static FILE	__stderr_file = { 2, 0, 0, 0, 0, 2, EOF };

/* The stdio.h macros stdin/stdout/stderr expand to these exported pointers. */
FILE	*__stdinp  = &__stdin_file;
FILE	*__stdoutp = &__stdout_file;
FILE	*__stderrp = &__stderr_file;

int
putchar(int c)
{
	unsigned char	ch;

	ch = (unsigned char)c;
	write(1, &ch, 1);
	return (c);
}

int
puts(const char *s)
{

	write(1, s, strlen(s));
	write(1, "\n", 1);
	return (0);
}

int
getchar(void)
{
	unsigned char	ch;

	return (s_read(0, &ch, 1) == 1 ? (int)ch : EOF);
}

size_t
fwrite(const void *ptr, size_t size, size_t nmemb, FILE *fp)
{
	size_t	n;

	n = size * nmemb;
	if (fp == NULL || n == 0)
		return (0);
	write(fp->fd, ptr, n);
	return (nmemb);
}

size_t
fread(void *ptr, size_t size, size_t nmemb, FILE *fp)
{
	unsigned char	*p;
	size_t		 got;
	size_t		 want;

	if (fp == NULL || size == 0 || nmemb == 0)
		return (0);
	want = size * nmemb;
	p = (unsigned char *)ptr;
	got = 0;
	while (got < want) {
		long	r;

		r = s_read(fp->fd, p + got, want - got);
		if (r <= 0) {
			if (r == 0) {
				fp->eof = 1;
				fp->aflags |= APPLE_SEOF;
			}
			break;			/* EOF or error: short read */
		}
		got += (size_t)r;
	}
	return (got / size);
}

/*
 * fopen(3)'s mode string as open(2) flags.  "r" reads, "w" creates and
 * truncates, "a" creates and appends; "+" opens both ways, "x" (C11)
 * refuses an existing file, "b", "e" and "t" are ignored.  Anything else
 * is EINVAL.
 */
int	open(const char *path, int flags, ...);

static int
fopen_flags(const char *mode)
{
	int	flags;
	int	i;

	if (mode == NULL)
		return (-1);
	switch (mode[0]) {
	case 'r':	flags = 0x0000;					break;
	case 'w':	flags = 0x0001 | 0x0200 | 0x0400;		break;
	case 'a':	flags = 0x0001 | 0x0200 | 0x0008;		break;
	default:	return (-1);
	}
	for (i = 1; mode[i] != '\0'; i++) {
		switch (mode[i]) {
		case '+':	flags = (flags & ~0x0003) | 0x0002;	break;
		case 'x':	flags |= 0x0800;			break;
		case 'b':
		case 'e':
		case 't':	break;
		default:	return (-1);
		}
	}
	return (flags);
}

FILE *
fopen(const char *path, const char *mode)
{
	FILE	*fp;
	int	 fd;
	int	 flags;

	flags = fopen_flags(mode);
	if (flags < 0) {
		g_errno = 22;			/* EINVAL */
		return (NULL);
	}
	fd = open(path, flags, 0666);
	if (fd < 0)
		return (NULL);			/* absent / unreadable */
	fp = (FILE *)malloc(sizeof(*fp));
	if (fp == NULL) {
		s_close(fd);
		return (NULL);
	}
	fp->fd     = fd;
	fp->eof    = 0;
	fp->rspace = 0;
	fp->wspace = 0;
	fp->aflags = 0;
	fp->afile  = (short)fd;
	fp->unget  = EOF;
	return (fp);
}

int
fclose(FILE *fp)
{

	if (fp == NULL)
		return (-1);
	if (fp == &__stdin_file || fp == &__stdout_file ||
	    fp == &__stderr_file)
		return (0);			/* never close a std stream */
	s_close(fp->fd);
	free(fp);				/* arena free is a no-op */
	return (0);
}

int
fseek(FILE *fp, long off, int whence)
{

	if (fp == NULL)
		return (-1);
	if (s_lseek(fp->fd, off, whence) < 0)
		return (-1);
	fp->eof = 0;
	fp->aflags &= ~APPLE_SEOF;
	fp->unget = EOF;			/* a seek undoes ungetc */
	return (0);
}

long
ftell(FILE *fp)
{

	if (fp == NULL)
		return (-1);
	return (s_lseek(fp->fd, 0, 1));		/* SEEK_CUR */
}


/* ---- formatted output (printf / fprintf / sprintf family) --------------- */

/*
 * An emitter targeting either an fd (printf/fprintf: buffered, flushed when
 * full) or a caller buffer (sprintf/snprintf: bounded, NUL-terminated).
 * `total' counts every char produced, truncated or not (the snprintf
 * return value); `n' is bytes pending in buf or stored in dst.
 */
struct ob {
	int		fd;	/* >= 0: flush to fd; < 0: write into dst */
	char	       *dst;	/* caller buffer (fd < 0)                 */
	size_t		cap;	/* size of dst incl. NUL (fd < 0)         */
	size_t		total;	/* chars the format produced              */
	unsigned	n;
	char		buf[256];
};

static void
ob_flush(struct ob *o)
{

	if (o->fd >= 0 && o->n != 0) {
		write(o->fd, o->buf, o->n);
		o->n = 0;
	}
}

static void
ob_putc(struct ob *o, char c)
{

	o->total++;
	if (o->fd >= 0) {
		if (o->n == sizeof(o->buf))
			ob_flush(o);
		o->buf[o->n++] = c;
	} else if (o->dst != NULL && (size_t)o->n + 1 < o->cap) {
		o->dst[o->n++] = c;
	}
}

static void
ob_pad(struct ob *o, char c, int n)
{

	while (n-- > 0)
		ob_putc(o, c);
}

/* Emit an unsigned value in `base`; returns the digit count written. */
static int
ob_putu(struct ob *o, uint64_t v, unsigned base, int upper)
{
	const char	*digs;
	char		 tmp[24];
	int		 i;

	digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	i = 0;
	do {
		tmp[i++] = digs[v % base];
		v /= base;
	} while (v != 0);
	while (--i >= 0)
		ob_putc(o, tmp[i]);
	return (0);
}

static int
ob_ndigits(uint64_t v, unsigned base)
{
	int	n;

	n = 1;
	while (v >= base) {
		v /= base;
		n++;
	}
	return (n);
}

static int
vfmt(int fd, char *dst, size_t cap, const char *fmt, __builtin_va_list ap)
{
	struct ob	o;
	const char	*p;

	o.fd = fd;
	o.dst = dst;
	o.cap = cap;
	o.total = 0;
	o.n = 0;
	for (p = fmt; *p != '\0'; p++) {
		int		left, lng, prec, wdig, width, zero;
		const char	*s;

		if (*p != '%') {
			ob_putc(&o, *p);
			continue;
		}
		p++;
		left = zero = 0;
		width = -1;
		prec = -1;
		lng = 0;
		/* flags */
		for (; ; p++) {
			if (*p == '-')
				left = 1;
			else if (*p == '0')
				zero = 1;
			else if (*p == '+' || *p == ' ' || *p == '#')
				;		/* accepted, not rendered */
			else
				break;
		}
		/* width (-1 = unspecified) */
		if (*p == '*') {
			width = __builtin_va_arg(ap, int);
			p++;
		} else {
			wdig = 0;
			for (width = 0; *p >= '0' && *p <= '9'; p++) {
				width = width * 10 + (*p - '0');
				wdig = 1;
			}
			if (!wdig)
				width = -1;
		}
		/* precision */
		if (*p == '.') {
			p++;
			if (*p == '*') {
				prec = __builtin_va_arg(ap, int);
				p++;
			} else {
				for (prec = 0; *p >= '0' && *p <= '9'; p++)
					prec = prec * 10 + (*p - '0');
			}
		}
		/* length modifiers */
		for (; *p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' ||
		    *p == 't'; p++) {
			if (*p == 'l' || *p == 'z' || *p == 'j' || *p == 't')
				lng = 1;
		}

		switch (*p) {
		case 's': {
			int	len, pad, i;

			s = __builtin_va_arg(ap, const char *);
			if (s == NULL)
				s = "(null)";
			len = 0;
			while (s[len] != '\0' && (prec < 0 || len < prec))
				len++;
			pad = (width > len) ? width - len : 0;
			if (!left)
				ob_pad(&o, ' ', pad);
			for (i = 0; i < len; i++)
				ob_putc(&o, s[i]);
			if (left)
				ob_pad(&o, ' ', pad);
			break;
		}
		case 'c':
			ob_putc(&o, (char)__builtin_va_arg(ap, int));
			break;
		case 'd':
		case 'i': {
			int64_t	v;
			uint64_t mag;
			int	 nd, pad, neg;

			v = lng ? __builtin_va_arg(ap, int64_t) :
			    (int64_t)__builtin_va_arg(ap, int32_t);
			neg = (v < 0);
			mag = neg ? (uint64_t)(-v) : (uint64_t)v;
			nd = ob_ndigits(mag, 10) + (neg ? 1 : 0);
			pad = (width > nd) ? width - nd : 0;
			if (!left && !zero)
				ob_pad(&o, ' ', pad);
			if (neg)
				ob_putc(&o, '-');
			if (!left && zero)
				ob_pad(&o, '0', pad);
			ob_putu(&o, mag, 10, 0);
			if (left)
				ob_pad(&o, ' ', pad);
			break;
		}
		case 'u':
		case 'x':
		case 'X':
		case 'o': {
			uint64_t v;
			unsigned base;
			int	 nd, pad, up;

			v = lng ? __builtin_va_arg(ap, uint64_t) :
			    (uint64_t)__builtin_va_arg(ap, uint32_t);
			base = (*p == 'x' || *p == 'X') ? 16 :
			    (*p == 'o') ? 8 : 10;
			up = (*p == 'X');
			nd = ob_ndigits(v, base);
			pad = (width > nd) ? width - nd : 0;
			if (!left)
				ob_pad(&o, zero ? '0' : ' ', pad);
			ob_putu(&o, v, base, up);
			if (left)
				ob_pad(&o, ' ', pad);
			break;
		}
		case 'p':
			ob_putc(&o, '0');
			ob_putc(&o, 'x');
			ob_putu(&o, (uint64_t)(unsigned long)
			    __builtin_va_arg(ap, void *), 16, 0);
			break;
		case '%':
			ob_putc(&o, '%');
			break;
		case '\0':
			p--;			/* trailing %: stop cleanly */
			break;
		default:
			ob_putc(&o, '%');
			ob_putc(&o, *p);
			break;
		}
	}
	if (o.fd >= 0)
		ob_flush(&o);
	else if (o.dst != NULL && o.cap > 0)
		o.dst[o.n] = '\0';
	return ((int)o.total);
}

int
printf(const char *fmt, ...)
{
	__builtin_va_list	ap;
	int			r;

	__builtin_va_start(ap, fmt);
	r = vfmt(1, NULL, 0, fmt, ap);
	__builtin_va_end(ap);
	return (r);
}

int
fprintf(FILE *fp, const char *fmt, ...)
{
	__builtin_va_list	ap;
	int			r;

	__builtin_va_start(ap, fmt);
	r = vfmt(fp != NULL ? fp->fd : 2, NULL, 0, fmt, ap);
	__builtin_va_end(ap);
	return (r);
}

/*
 * The sprintf family: the same formatter with fd -1, into the caller's
 * buffer.  __sprintf_chk is _FORTIFY_SOURCE's sprintf; its object size is
 * used as the snprintf cap.  All return the full formatted length.
 */
int
vsnprintf(char *dst, size_t cap, const char *fmt, __builtin_va_list ap)
{

	return (vfmt(-1, dst, cap, fmt, ap));
}

int
snprintf(char *dst, size_t cap, const char *fmt, ...)
{
	__builtin_va_list	ap;
	int			r;

	__builtin_va_start(ap, fmt);
	r = vfmt(-1, dst, cap, fmt, ap);
	__builtin_va_end(ap);
	return (r);
}

int
sprintf(char *dst, const char *fmt, ...)
{
	__builtin_va_list	ap;
	int			r;

	__builtin_va_start(ap, fmt);
	r = vfmt(-1, dst, (size_t)-1, fmt, ap);
	__builtin_va_end(ap);
	return (r);
}

int
__sprintf_chk(char *dst, int flag, size_t slen, const char *fmt, ...)
{
	__builtin_va_list	ap;
	int			r;

	(void)flag;
	__builtin_va_start(ap, fmt);
	r = vfmt(-1, dst, slen, fmt, ap);
	__builtin_va_end(ap);
	return (r);
}

/* ---- minimal sscanf ----------------------------------------------------- */

/*
 * A small sscanf: enough for a figlet font header (decimal integers) plus
 * %c/%s/%x, with whitespace skipping, `*' suppression and field widths.
 * Returns the number of fields assigned.
 */
static int
isspc(int c)
{

	return (c == ' ' || (c >= '\t' && c <= '\r'));
}

int
sscanf(const char *str, const char *fmt, ...)
{
	__builtin_va_list	ap;
	const char		*s;
	const char		*f;
	int			 assigned;

	__builtin_va_start(ap, fmt);
	s = str;
	assigned = 0;
	for (f = fmt; *f != '\0'; f++) {
		int	suppress, width;

		if (isspc(*f)) {
			while (isspc(*s))
				s++;
			continue;
		}
		if (*f != '%') {
			if (*s != *f) {
				break;
			}
			s++;
			continue;
		}
		f++;
		suppress = 0;
		if (*f == '*') {
			suppress = 1;
			f++;
		}
		for (width = 0; *f >= '0' && *f <= '9'; f++)
			width = width * 10 + (*f - '0');
		if (width == 0)
			width = 1 << 30;
		while (*f == 'l' || *f == 'h')
			f++;

		if (*f == 'c') {
			if (*s == '\0')
				break;
			if (!suppress)
				*__builtin_va_arg(ap, char *) = *s;
			s++;
			if (!suppress)
				assigned++;
			continue;
		}
		while (isspc(*s))
			s++;
		if (*s == '\0')
			break;

		if (*f == 'd' || *f == 'i' || *f == 'u' || *f == 'x') {
			long	v;
			int	neg, base, any, w;

			base = (*f == 'x') ? 16 : 10;
			neg = 0;
			w = width;
			if ((*s == '+' || *s == '-') && w > 0) {
				neg = (*s == '-');
				s++;
				w--;
			}
			v = 0;
			any = 0;
			for (; w > 0 && *s != '\0'; w--, s++) {
				int	d;

				if (*s >= '0' && *s <= '9')
					d = *s - '0';
				else if (base == 16 && *s >= 'a' && *s <= 'f')
					d = *s - 'a' + 10;
				else if (base == 16 && *s >= 'A' && *s <= 'F')
					d = *s - 'A' + 10;
				else
					break;
				v = v * base + d;
				any = 1;
			}
			if (!any)
				break;
			if (neg)
				v = -v;
			if (!suppress) {
				*__builtin_va_arg(ap, int *) = (int)v;
				assigned++;
			}
		} else if (*f == 's') {
			char	*out;
			int	 w;

			out = suppress ? NULL : __builtin_va_arg(ap, char *);
			w = width;
			while (w-- > 0 && *s != '\0' && !isspc(*s)) {
				if (out != NULL)
					*out++ = *s;
				s++;
			}
			if (out != NULL) {
				*out = '\0';
				assigned++;
			}
		} else {
			break;			/* unsupported conversion */
		}
	}
	__builtin_va_end(ap);
	return (assigned);
}

/* ---- getopt ------------------------------------------------------------- */

/*
 * BSD getopt.  optind/optarg/opterr/optopt are exported globals that
 * binaries read between calls.  `g_place' is our scan cursor.  optreset is
 * the BSD re-scan protocol: a shell's getopts sets it (with optind) for a
 * fresh vector, and getopt clears it after dropping the cursor.
 */
int	 opterr = 1;
int	 optind = 1;
int	 optopt = 0;
int	 optreset = 0;
char	*optarg = NULL;

static const char	*g_place = "";

int
getopt(int argc, char *const argv[], const char *optstring)
{
	const char	*oli;
	int		 c;

	if (optreset) {
		optreset = 0;
		g_place = "";
	}
	if (*g_place == '\0') {
		if (optind >= argc || argv[optind][0] != '-' ||
		    argv[optind][1] == '\0')
			return (-1);
		if (argv[optind][1] == '-' && argv[optind][2] == '\0') {
			optind++;
			return (-1);		/* "--" terminates options */
		}
		g_place = &argv[optind][1];
	}

	c = (unsigned char)*g_place++;
	oli = strchr(optstring, c);
	if (c == ':' || oli == NULL) {
		if (*g_place == '\0')
			optind++;
		if (opterr && *optstring != ':')
			fprintf(__stderrp, "%s: illegal option -- %c\n",
			    argv[0], c);
		optopt = c;
		return ('?');
	}

	if (oli[1] != ':') {			/* no argument */
		optarg = NULL;
		if (*g_place == '\0')
			optind++;
	} else {				/* option wants an argument */
		if (*g_place != '\0') {
			optarg = (char *)(unsigned long)g_place;
		} else if (++optind < argc) {
			optarg = argv[optind];
		} else {			/* missing argument */
			g_place = "";
			optopt = c;
			if (opterr && *optstring != ':')
				fprintf(__stderrp,
				    "%s: option requires an argument -- %c\n",
				    argv[0], c);
			return (*optstring == ':' ? ':' : '?');
		}
		g_place = "";
		optind++;
	}
	return (c);
}

/* ---- filesystem metadata: stat / readdir over the private backchannel --- */

/*
 * Relative paths go to the kernel as they are: it resolves them against
 * the task's working directory.
 */

/*
 * The kernel reports file metadata in these neutral structs (filled by the
 * style9-private class-0x2A calls), which this file shapes into the macOS
 * ABI.  They mirror fs/fs.h: a private kernel<->libSystem wire format that
 * says nothing about which filesystem answered.  The asserts repeat the
 * kernel's, since a drifted copy would fail silently.
 */
#define	FS_NAME_MAX	256

struct fs_dirent {
	uint64_t	fde_ino;
	uint64_t	fde_size;
	uint8_t		fde_is_dir;
	char		fde_name[FS_NAME_MAX];
};

struct fs_statbuf {
	uint64_t	fs_size;
	uint64_t	fs_ino;
	uint64_t	fs_alloced;
	uint64_t	fs_mtime_ns;
	uint64_t	fs_atime_ns;
	uint64_t	fs_ctime_ns;
	uint64_t	fs_btime_ns;
	uint32_t	fs_nlink;
	uint32_t	fs_uid;
	uint32_t	fs_gid;
	uint16_t	fs_mode;
	uint8_t		fs_is_dir;
};

_Static_assert(sizeof(struct fs_dirent) == 280, "must match fs/fs.h");
_Static_assert(sizeof(struct fs_statbuf) == 72, "must match fs/fs.h");

/* fs_stat backchannel: fills *sb; returns 0, or -1 (carry set) if absent. */
static long
s9_fs_stat(const char *path, struct fs_statbuf *sb)
{

	return (bsd_call(0x2A000002, (long)path, (long)sb, 0));
}

/* fs_readdir backchannel: fills *out; 1 (entry), 0 (end), -1 (error). */
static long
s9_fs_readdir(const char *path, uint32_t index, struct fs_dirent *out)
{

	return (bsd_call(0x2A000003, (long)path, (long)index, (long)out));
}

/*
 * uname backchannel: the kernel's Darwin identity, in kern/darwin.h's
 * struct darwin_uname layout; uname(3) reshapes it into struct utsname.
 * Fails (-1) only if the pointer faults.
 */
#define	DARWIN_UNAME_FIELD	128

struct darwin_uname {
	char	un_sysname[DARWIN_UNAME_FIELD];
	char	un_nodename[DARWIN_UNAME_FIELD];
	char	un_release[DARWIN_UNAME_FIELD];
	char	un_version[DARWIN_UNAME_FIELD];
	char	un_machine[DARWIN_UNAME_FIELD];
};

static long
s9_uname(struct darwin_uname *out)
{
	return (bsd_call(0x2A000004, (long)out, 0, 0));
}

/*
 * stat$INODE64 / lstat$INODE64 fill the macOS INODE64 struct stat
 * (st_mode@4, st_ino@8, st_size@96, ...) from the neutral fs_statbuf, so
 * the ABI knowledge lives here.  Path walkers key cycle detection on
 * st_ino.  The names contain a '$' no C identifier can spell, hence the
 * asm aliases.  There are no symlinks, so lstat is stat.
 *
 * Mode, owner, link count and timestamps are what the volume records;
 * where a filesystem has none (FAT has no owner) the kernel, which knows
 * the volume, supplies a default.
 */
#define	STAT_BUF_SIZE	144		/* the $INODE64 struct stat */

int	stat_inode64(const char *path, void *buf) __asm__("_stat$INODE64");
int	lstat_inode64(const char *path, void *buf) __asm__("_lstat$INODE64");

/* Shape a filled fs_statbuf into Apple's struct stat.  Never fails. */
static void
stat_shape(const struct fs_statbuf *sb, void *buf)
{
	unsigned char	*p;
	int		 i;

	p = (unsigned char *)buf;
	for (i = 0; i < STAT_BUF_SIZE; i++)
		p[i] = 0;

	*(uint16_t *)(p + 4)   = sb->fs_mode;		/* st_mode    */
	*(uint16_t *)(p + 6)   = (uint16_t)sb->fs_nlink;
	*(uint64_t *)(p + 8)   = sb->fs_ino;
	*(uint32_t *)(p + 16)  = sb->fs_uid;
	*(uint32_t *)(p + 20)  = sb->fs_gid;
	/*
	 * The four timespecs: the kernel reports nanoseconds; the (sec,
	 * nsec) split is Apple's struct, so it is done here.
	 */
	*(int64_t *)(p + 32)   = (int64_t)(sb->fs_atime_ns / 1000000000ULL);
	*(int64_t *)(p + 40)   = (int64_t)(sb->fs_atime_ns % 1000000000ULL);
	*(int64_t *)(p + 48)   = (int64_t)(sb->fs_mtime_ns / 1000000000ULL);
	*(int64_t *)(p + 56)   = (int64_t)(sb->fs_mtime_ns % 1000000000ULL);
	*(int64_t *)(p + 64)   = (int64_t)(sb->fs_ctime_ns / 1000000000ULL);
	*(int64_t *)(p + 72)   = (int64_t)(sb->fs_ctime_ns % 1000000000ULL);
	*(int64_t *)(p + 80)   = (int64_t)(sb->fs_btime_ns / 1000000000ULL);
	*(int64_t *)(p + 88)   = (int64_t)(sb->fs_btime_ns % 1000000000ULL);
	*(int64_t *)(p + 96)   = (int64_t)sb->fs_size;
	/* st_blocks counts 512-byte units, always, whatever st_blksize says. */
	*(int64_t *)(p + 104)  = (int64_t)(sb->fs_alloced / 512u);
	*(uint32_t *)(p + 112) = 4096;			/* st_blksize */
}

int
stat_inode64(const char *path, void *buf)
{
	struct fs_statbuf	sb;

	if (s9_fs_stat(path, &sb) < 0)
		return (-1);				/* absent -> ENOENT */
	stat_shape(&sb, buf);
	return (0);
}

int
lstat_inode64(const char *path, void *buf)
{

	return (stat_inode64(path, buf));
}

/*
 * stat64/lstat64/fstat64: the older names for the same 144-byte
 * 64-bit-inode struct, bound by binaries built for a lower deployment
 * target (dash).  fstat64 asks the fs_fstat backchannel what kind of thing
 * an open fd is and spells it as S_IF* here.
 */
struct s9_fdstat {			/* kern/darwin.h's darwin_fdstat */
	uint64_t	fds_ino;
	uint64_t	fds_size;
	uint8_t		fds_kind;	/* 0 reg / 1 chr / 2 fifo / 3 dir */
};

int
stat64(const char *path, void *buf)
{

	return (stat_inode64(path, buf));
}

int
lstat64(const char *path, void *buf)
{

	return (stat_inode64(path, buf));
}

int
fstat64(int fd, void *buf)
{
	struct s9_fdstat	 ds;
	unsigned char		*p;
	int			 i;

	if (bsd_call(0x2A000005, fd, (long)&ds, 0) < 0)
		return (-1);

	p = (unsigned char *)buf;
	for (i = 0; i < STAT_BUF_SIZE; i++)
		p[i] = 0;
	switch (ds.fds_kind) {
	case 1:					/* console */
		*(uint16_t *)(p + 4) = 0x2190u;	/* S_IFCHR | 0620 */
		break;
	case 2:					/* pipe end */
		*(uint16_t *)(p + 4) = 0x1180u;	/* S_IFIFO | 0600 */
		break;
	case 3:					/* a directory, opened */
		*(uint16_t *)(p + 4) = 0x41EDu;	/* S_IFDIR | 0755 */
		break;
	default:				/* regular file */
		*(uint16_t *)(p + 4) = 0x81A4u;	/* S_IFREG | 0644 */
		*(int64_t  *)(p + 96) = (int64_t)ds.fds_size;
		break;
	}
	*(uint16_t *)(p + 6)   = 1;			/* st_nlink   */
	*(uint64_t *)(p + 8)   = ds.fds_ino;		/* st_ino     */
	*(uint32_t *)(p + 112) = 512;			/* st_blksize */
	return (0);
}

/*
 * fstat$INODE64: the modern deployment target's name for the same call and
 * the same 144-byte struct.
 */
int	fstat_inode64(int fd, void *buf) __asm__("_fstat$INODE64");

int
fstat_inode64(int fd, void *buf)
{

	return (fstat64(fd, buf));
}

/*
 * faccessat: an existence probe; any file present passes any mode (dash
 * tests X_OK on PATH candidates).  dirfd is ignored: the path is resolved
 * as given, absolute or against the working directory.
 */
int
faccessat(int dirfd, const char *path, int mode, int flags)
{
	struct fs_statbuf	sb;

	(void)dirfd;
	(void)mode;
	(void)flags;
	if (s9_fs_stat(path, &sb) < 0)
		return (-1);			/* absent */
	return (0);
}

/* ---- directory streams (opendir / readdir / closedir) ------------------- */

/*
 * opendir/readdir/closedir over the fs_readdir backchannel.  Binaries
 * import the $INODE64 variants and treat DIR as opaque, so its layout is
 * ours: a path and the next index.  The kernel side is stateless; readdir
 * refills one embedded struct dirent per call, as readdir(3) returns
 * internal storage.
 */
#define	DT_DIR	4
#define	DT_REG	8

struct dirent {				/* the macOS $INODE64 layout */
	uint64_t	d_ino;
	uint64_t	d_seekoff;
	uint16_t	d_reclen;
	uint16_t	d_namlen;
	uint8_t		d_type;
	char		d_name[1024];
};

typedef struct {
	char		dd_path[1024];
	uint32_t	dd_index;
	struct dirent	dd_de;
} DIR;

DIR	*opendir_inode64(const char *path) __asm__("_opendir$INODE64");
struct dirent *readdir_inode64(DIR *dp) __asm__("_readdir$INODE64");

DIR *
opendir_inode64(const char *path)
{
	struct fs_statbuf	sb;
	DIR			*dp;
	size_t			 i;

	if (s9_fs_stat(path, &sb) < 0 || sb.fs_is_dir == 0)
		return (NULL);			/* absent or not a directory */
	dp = (DIR *)malloc(sizeof(*dp));
	if (dp == NULL)
		return (NULL);
	for (i = 0; i + 1 < sizeof(dp->dd_path) && path[i] != '\0'; i++)
		dp->dd_path[i] = path[i];
	dp->dd_path[i] = '\0';
	dp->dd_index = 0;
	return (dp);
}

struct dirent *
readdir_inode64(DIR *dp)
{
	struct fs_dirent	kde;
	int			 i;

	if (dp == NULL)
		return (NULL);
	if (s9_fs_readdir(dp->dd_path, dp->dd_index, &kde) != 1)
		return (NULL);			/* end of directory or error */
	dp->dd_index++;

	dp->dd_de.d_ino = kde.fde_ino;
	dp->dd_de.d_seekoff = dp->dd_index;
	dp->dd_de.d_type = kde.fde_is_dir ? DT_DIR : DT_REG;
	for (i = 0; i + 1 < (int)sizeof(dp->dd_de.d_name) &&
	    kde.fde_name[i] != '\0'; i++)
		dp->dd_de.d_name[i] = kde.fde_name[i];
	dp->dd_de.d_name[i] = '\0';
	dp->dd_de.d_namlen = (uint16_t)i;
	dp->dd_de.d_reclen = (uint16_t)sizeof(struct dirent);
	return (&dp->dd_de);
}

/*
 * The fd-relative family (openat, fdopendir, fchdir, fchmod) rests on one
 * kernel question: what path was this descriptor opened by?  With no
 * vnodes, each asks and then calls the plain version.  A file renamed
 * since the open still answers with its old name (see darwin_s9_fs_fdpath
 * in kern/darwin.c).
 *
 * s9_fs_fdpath returns the length or -1 with errno set.
 */
static long	bsd_call_e(long nr, long a, long b, long c);
int		open(const char *path, int flags, ...);
int		close(int fd);
int		chdir(const char *path);

static long
s9_fs_fdpath(int fd, char *buf, size_t cap)
{

	return (bsd_call_e(0x2A000006, fd, (long)buf, (long)cap));
}

/*
 * Join a directory fd and a relative name into one path.  With AT_FDCWD
 * or an absolute name the fd plays no part.
 */
#define	AT_FDCWD	(-2)		/* macOS's, and it is not -100 */

static int
at_path(int fd, const char *name, char *out, size_t cap)
{
	size_t	n;
	size_t	i;

	if (name != NULL && name[0] == '/')
		fd = AT_FDCWD;
	if (fd == AT_FDCWD) {
		n = 0;
	} else {
		if (s9_fs_fdpath(fd, out, cap) < 0)
			return (-1);
		for (n = 0; out[n] != '\0'; n++)
			continue;
		if (n + 1 >= cap) {
			g_errno = 63;			/* ENAMETOOLONG */
			return (-1);
		}
		if (n > 0 && out[n - 1] != '/')
			out[n++] = '/';
	}
	for (i = 0; name != NULL && name[i] != '\0'; i++) {
		if (n + 1 >= cap) {
			g_errno = 63;
			return (-1);
		}
		out[n++] = name[i];
	}
	out[n] = '\0';
	return (0);
}

int
openat(int fd, const char *path, int flags, ...)
{
	__builtin_va_list	ap;
	char			full[1024];
	int			mode;

	__builtin_va_start(ap, flags);
	mode = __builtin_va_arg(ap, int);
	__builtin_va_end(ap);
	if (at_path(fd, path, full, sizeof(full)) != 0)
		return (-1);
	return (open(full, flags, mode));
}

DIR	*fdopendir_inode64(int fd) __asm__("_fdopendir$INODE64");

/*
 * fdopendir: a directory stream from a descriptor.  Our DIR is a path and
 * an index, so the fd is closed now rather than at closedir(3), which owns
 * it by contract anyway.
 */
DIR *
fdopendir_inode64(int fd)
{
	char	full[1024];
	DIR	*dp;

	if (s9_fs_fdpath(fd, full, sizeof(full)) < 0)
		return (NULL);
	dp = opendir_inode64(full);
	if (dp != NULL)
		(void)close(fd);
	return (dp);
}

int
fchdir(int fd)
{
	char	full[1024];

	if (s9_fs_fdpath(fd, full, sizeof(full)) < 0)
		return (-1);
	return (chdir(full));
}

/*
 * dirfd / fstatat: ls(1) opens a directory once and calls
 * fstatat(dirfd(dirp), name, ...) per entry.  Our DIR is not a descriptor,
 * so a dirfd is a token that finds the DIR again, and fstatat joins the
 * DIR's path to the name.  That gives up what *at exists for: a directory
 * renamed mid-walk is not followed.
 */
#define	DIRFD_BASE	0x7D00		/* far above any real fd number */
#define	DIRFD_SLOTS	16

static DIR	*dirfd_tab[DIRFD_SLOTS];

int
dirfd(DIR *dp)
{
	int	i;

	if (dp == NULL)
		return (-1);
	for (i = 0; i < DIRFD_SLOTS; i++) {
		if (dirfd_tab[i] == dp)
			return (DIRFD_BASE + i);
	}
	for (i = 0; i < DIRFD_SLOTS; i++) {
		if (dirfd_tab[i] == NULL) {
			dirfd_tab[i] = dp;
			return (DIRFD_BASE + i);
		}
	}
	g_errno = 24;					/* EMFILE */
	return (-1);
}

/*
 * A dirfd is a libSystem construct (dirfd_tab), unknown to the kernel, so
 * the join happens here.  AT_FDCWD passes the name through for the kernel
 * to resolve against the working directory.
 */
#define	AT_PATH_MAX	1024

int	fstatat_inode64(int fd, const char *name, void *buf, int flag)
	    __asm__("_fstatat$INODE64");

int
fstatat_inode64(int fd, const char *name, void *buf, int flag)
{
	char		 joined[AT_PATH_MAX];
	const char	*dir;
	size_t		 i;
	size_t		 j;

	(void)flag;			/* no symlinks: NOFOLLOW is moot */
	if (name == NULL)
		return (-1);
	/* An absolute name ignores the descriptor, by definition. */
	if (fd == AT_FDCWD || name[0] == '/')
		return (stat_inode64(name, buf));

	if (fd < DIRFD_BASE || fd >= DIRFD_BASE + DIRFD_SLOTS ||
	    dirfd_tab[fd - DIRFD_BASE] == NULL) {
		g_errno = 9;				/* EBADF */
		return (-1);
	}
	dir = dirfd_tab[fd - DIRFD_BASE]->dd_path;

	for (j = 0; dir[j] != '\0' && j + 1 < sizeof(joined); j++)
		joined[j] = dir[j];
	if (j > 0 && joined[j - 1] != '/' && j + 1 < sizeof(joined))
		joined[j++] = '/';
	for (i = 0; name[i] != '\0' && j + 1 < sizeof(joined); i++)
		joined[j++] = name[i];
	joined[j] = '\0';
	return (stat_inode64(joined, buf));
}

int
closedir(DIR *dp)
{
	int	i;

	if (dp == NULL)
		return (-1);
	for (i = 0; i < DIRFD_SLOTS; i++) {
		if (dirfd_tab[i] == dp)
			dirfd_tab[i] = NULL;
	}
	free(dp);
	return (0);
}

/* ---- more string / memory ----------------------------------------------- */

int
strcmp(const char *a, const char *b)
{

	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return ((int)(unsigned char)*a - (int)(unsigned char)*b);
}

int
strncmp(const char *a, const char *b, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++) {
		if (a[i] != b[i] || a[i] == '\0')
			return ((int)(unsigned char)a[i] -
			    (int)(unsigned char)b[i]);
	}
	return (0);
}

char *
strncpy(char *dst, const char *src, size_t n)
{
	size_t	i;

	for (i = 0; i < n && src[i] != '\0'; i++)
		dst[i] = src[i];
	for (; i < n; i++)
		dst[i] = '\0';
	return (dst);
}

static int
ascii_lower(int c)
{

	return ((c >= 'A' && c <= 'Z') ? c + 32 : c);
}

int
strcasecmp(const char *a, const char *b)
{

	while (*a != '\0' &&
	    ascii_lower((unsigned char)*a) == ascii_lower((unsigned char)*b)) {
		a++;
		b++;
	}
	return (ascii_lower((unsigned char)*a) - ascii_lower((unsigned char)*b));
}

/* C locale: collation is plain byte order. */
int
strcoll(const char *a, const char *b)
{

	return (strcmp(a, b));
}

char *
strstr(const char *hay, const char *needle)
{
	size_t	i;
	size_t	nl;

	if (*needle == '\0')
		return ((char *)(unsigned long)hay);
	nl = strlen(needle);
	for (; *hay != '\0'; hay++) {
		for (i = 0; i < nl && hay[i] == needle[i]; i++)
			;
		if (i == nl)
			return ((char *)(unsigned long)hay);
	}
	return (NULL);
}

char *
strtok(char *str, const char *delim)
{
	static char	*save;
	char		*tok;

	if (str != NULL)
		save = str;
	if (save == NULL)
		return (NULL);
	while (*save != '\0' && strchr(delim, (unsigned char)*save) != NULL)
		save++;
	if (*save == '\0') {
		save = NULL;
		return (NULL);
	}
	tok = save;
	while (*save != '\0' && strchr(delim, (unsigned char)*save) == NULL)
		save++;
	if (*save != '\0') {
		*save = '\0';
		save++;
	}
	return (tok);
}

unsigned long
strtoul(const char *s, char **end, int base)
{
	unsigned long	v;

	while (*s == ' ' || (*s >= '\t' && *s <= '\r'))
		s++;
	if (*s == '+' || *s == '-')
		s++;
	if ((base == 0 || base == 16) && s[0] == '0' &&
	    (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
		base = 16;
	} else if (base == 0) {
		base = (s[0] == '0') ? 8 : 10;
	}
	v = 0;
	for (;;) {
		unsigned char	c;
		int		d;

		c = (unsigned char)*s;
		if (c >= '0' && c <= '9')
			d = c - '0';
		else if (c >= 'a' && c <= 'z')
			d = c - 'a' + 10;
		else if (c >= 'A' && c <= 'Z')
			d = c - 'A' + 10;
		else
			break;
		if (d >= base)
			break;
		v = v * (unsigned long)base + (unsigned long)d;
		s++;
	}
	if (end != NULL)
		*end = (char *)(unsigned long)s;
	return (v);
}

/*
 * strtol: sign, then strtoul for the magnitude.  No LONG_MIN/MAX
 * saturation; gmp only parses small decimal fields with it.
 */
long
strtol(const char *s, char **end, int base)
{
	const char	*p;
	unsigned long	 v;
	int		 neg;

	p = s;
	while (*p == ' ' || (*p >= '\t' && *p <= '\r'))
		p++;
	neg = 0;
	if (*p == '+' || *p == '-') {
		neg = (*p == '-');
		p++;
	}
	v = strtoul(p, end, base);
	return (neg ? -(long)v : (long)v);
}

/* __strcpy_chk: _FORTIFY_SOURCE strcpy, bounded so it cannot overrun. */
char *
__strcpy_chk(char *dst, const char *src, size_t dstlen)
{
	size_t	i;

	for (i = 0; i + 1 < dstlen && src[i] != '\0'; i++)
		dst[i] = src[i];
	if (dstlen > 0)
		dst[i] = '\0';
	return (dst);
}

/* C locale: each byte maps to one wide character. */
size_t
mbstowcs(wchar_t *pwcs, const char *s, size_t n)
{
	size_t	i;

	if (pwcs == NULL)
		return (strlen(s));
	for (i = 0; i < n && s[i] != '\0'; i++)
		pwcs[i] = (wchar_t)(unsigned char)s[i];
	if (i < n)
		pwcs[i] = 0;
	return (i);
}

/*
 * wcrtomb: single-byte locale, so one byte or EILSEQ for anything above
 * 0xFF.  With s == NULL it returns 1: a NUL and no shift sequence.
 */
size_t
wcrtomb(char *s, wchar_t wc, void *ps)
{

	(void)ps;
	if (s == NULL)
		return (1);
	if ((unsigned long)wc > 0xFFUL) {
		g_errno = 92;			/* EILSEQ */
		return ((size_t)-1);
	}
	*s = (char)(unsigned char)wc;
	return (1);
}

/*
 * frexp/ldexp and the long-double versions, imported via gnulib's printf
 * (stty binds all four).  An import must resolve even if never called, so
 * they are real.  Scaling by powers of two is exact; the loop is linear in
 * the exponent.
 */
double
frexp(double x, int *e)
{
	int	n;

	n = 0;
	if (x != 0.0 && x == x && x - x == 0.0) {
		while (x >= 1.0 || x <= -1.0) {
			x *= 0.5;
			n++;
		}
		while (x > -0.5 && x < 0.5) {
			x *= 2.0;
			n--;
		}
	}
	*e = n;
	return (x);
}

double
ldexp(double x, int e)
{

	while (e > 0) {
		x *= 2.0;
		e--;
	}
	while (e < 0) {
		x *= 0.5;
		e++;
	}
	return (x);
}

long double
frexpl(long double x, int *e)
{
	int	n;

	n = 0;
	if (x != 0.0L && x == x && x - x == 0.0L) {
		while (x >= 1.0L || x <= -1.0L) {
			x *= 0.5L;
			n++;
		}
		while (x > -0.5L && x < 0.5L) {
			x *= 2.0L;
			n--;
		}
	}
	*e = n;
	return (x);
}

long double
ldexpl(long double x, int e)
{

	while (e > 0) {
		x *= 2.0L;
		e--;
	}
	while (e < 0) {
		x *= 0.5L;
		e++;
	}
	return (x);
}

/* qsort: insertion sort -- the directories we host hold few entries. */
static void
qs_swap(unsigned char *a, unsigned char *b, size_t size)
{
	size_t	i;

	for (i = 0; i < size; i++) {
		unsigned char	t;

		t = a[i];
		a[i] = b[i];
		b[i] = t;
	}
}

void
qsort(void *base, size_t n, size_t size,
    int (*cmp)(const void *, const void *))
{
	unsigned char	*b;
	size_t		 i;
	size_t		 j;

	b = (unsigned char *)base;
	for (i = 1; i < n; i++) {
		for (j = i; j > 0 &&
		    cmp(b + (j - 1) * size, b + j * size) > 0; j--)
			qs_swap(b + (j - 1) * size, b + j * size, size);
	}
}

/* ---- more stdio --------------------------------------------------------- */

int
fputc(int c, FILE *fp)
{
	unsigned char	ch;

	if (fp == NULL)
		return (EOF);
	ch = (unsigned char)c;
	write(fp->fd, &ch, 1);
	return (c);
}

int
putc(int c, FILE *fp)
{

	return (fputc(c, fp));
}

int
fputs(const char *s, FILE *fp)
{

	if (fp == NULL)
		return (EOF);
	write(fp->fd, s, strlen(s));
	return (0);
}

char *
fgets(char *s, int size, FILE *fp)
{
	int	i;

	if (fp == NULL || size <= 0)
		return (NULL);
	for (i = 0; i < size - 1; ) {
		unsigned char	c;
		long		r;

		r = s_read(fp->fd, &c, 1);
		if (r <= 0) {
			if (r == 0) {
				fp->eof = 1;
				fp->aflags |= APPLE_SEOF;
			}
			break;
		}
		s[i++] = (char)c;
		if (c == '\n')
			break;
	}
	if (i == 0)
		return (NULL);
	s[i] = '\0';
	return (s);
}

/*
 * Read side of stdio.  Streams are unbuffered, so getc/__srget are a
 * one-byte read; a one-slot pushback backs ungetc.
 */
int
fgetc(FILE *fp)
{
	unsigned char	ch;
	int		c;

	if (fp == NULL)
		return (EOF);
	if (fp->unget != EOF) {
		c = fp->unget;
		fp->unget = EOF;
		return (c);
	}
	if (s_read(fp->fd, &ch, 1) != 1) {
		fp->eof = 1;
		fp->aflags |= APPLE_SEOF;	/* the feof() inline reads this */
		return (EOF);
	}
	return ((int)ch);
}

int
getc(FILE *fp)
{

	return (fgetc(fp));
}

/*
 * __srget: the refill hook of Apple's inlined getc(), which decremented _r
 * below zero to get here.  Re-pin _r at 0 first, so the next inlined getc
 * comes back here instead of dereferencing the fake buffer pointer.
 */
int
__srget(FILE *fp)
{

	if (fp == NULL)
		return (EOF);
	fp->rspace = 0;
	return (fgetc(fp));
}

int
ungetc(int c, FILE *fp)
{

	if (fp == NULL || c == EOF)
		return (EOF);
	fp->unget = (int)(unsigned char)c;
	fp->eof = 0;
	fp->aflags &= ~APPLE_SEOF;
	return (c);
}

/* No sticky error flag is tracked; report "no error". */
int
ferror(FILE *fp)
{

	(void)fp;
	return (0);
}

/*
 * fscanf: gmp imports it; factor with operands never calls it.  No scan
 * engine: always EOF (input failure).
 */
int
fscanf(FILE *fp, const char *fmt, ...)
{

	(void)fp;
	(void)fmt;
	return (EOF);
}

/* ---- POSIX / locale stubs (present so the bind resolves) ---------------- */

/*
 * Minimal answers for a single-user, C-locale system with no passwd or group
 * database and no symlinks.  Each returns the neutral value that sends a
 * tool down its numeric / ASCII path.
 */
int	__mb_cur_max = 1;		/* C locale: single-byte encoding */

/*
 * isatty: a terminal is what answers TIOCGETA, as Apple's libc decides
 * it.  /dev/null and /dev/random are character devices but not terminals;
 * they, files and pipes answer ENOTTY.  This is what puts a no-argument
 * dash into interactive mode.
 */
int	tcgetattr(int fd, void *termios_p);

int
isatty(int fd)
{
	unsigned char	tio[72];		/* struct termios */

	return (tcgetattr(fd, tio) == 0);
}

char *
setlocale(int category, const char *locale)
{

	(void)category;
	(void)locale;
	return ((char *)"C");
}

/*
 * nl_langinfo(3): the C locale's names.  gnulib's strftime, which coreutils
 * formats dates with, takes %b from ABMON_1 + tm_mon, so `ls -l' needs them.
 *
 * Item numbers are Apple's <langinfo.h> (BSD's): CODESET 0, the date and
 * time formats, AM/PM, seven day names, seven abbreviations, twelve month
 * names, twelve abbreviations.
 */
#define	NL_CODESET	0
#define	NL_D_T_FMT	1
#define	NL_D_FMT	2
#define	NL_T_FMT	3
#define	NL_T_FMT_AMPM	4
#define	NL_AM_STR	5
#define	NL_PM_STR	6
#define	NL_DAY_1	7		/* .. DAY_7    = 13 */
#define	NL_ABDAY_1	14		/* .. ABDAY_7  = 20 */
#define	NL_MON_1	21		/* .. MON_12   = 32 */
#define	NL_ABMON_1	33		/* .. ABMON_12 = 44 */

static const char *const nl_days[7] = {
	"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
	"Saturday"
};

static const char *const nl_abdays[7] = {
	"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};

static const char *const nl_months[12] = {
	"January", "February", "March", "April", "May", "June", "July",
	"August", "September", "October", "November", "December"
};

static const char *const nl_abmonths[12] = {
	"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct",
	"Nov", "Dec"
};

char *
nl_langinfo(int item)
{

	if (item >= NL_ABMON_1 && item < NL_ABMON_1 + 12)
		return ((char *)nl_abmonths[item - NL_ABMON_1]);
	if (item >= NL_MON_1 && item < NL_MON_1 + 12)
		return ((char *)nl_months[item - NL_MON_1]);
	if (item >= NL_ABDAY_1 && item < NL_ABDAY_1 + 7)
		return ((char *)nl_abdays[item - NL_ABDAY_1]);
	if (item >= NL_DAY_1 && item < NL_DAY_1 + 7)
		return ((char *)nl_days[item - NL_DAY_1]);

	switch (item) {
	/* A non-UTF-8 codeset, so tools pick ASCII line-drawing over box glyphs. */
	case NL_CODESET:	return ((char *)"US-ASCII");
	case NL_D_T_FMT:	return ((char *)"%a %b %e %H:%M:%S %Y");
	case NL_D_FMT:		return ((char *)"%m/%d/%y");
	case NL_T_FMT:		return ((char *)"%H:%M:%S");
	case NL_T_FMT_AMPM:	return ((char *)"%I:%M:%S %p");
	case NL_AM_STR:		return ((char *)"AM");
	case NL_PM_STR:		return ((char *)"PM");
	default:		return ((char *)"");
	}
}

void *
getpwuid(unsigned int uid)
{

	(void)uid;
	return (NULL);			/* no passwd db -> numeric uid */
}

void *
getgrgid(unsigned int gid)
{

	(void)gid;
	return (NULL);			/* no group db -> numeric gid */
}

int
gethostname(char *name, size_t len)
{
	const char	*h = "style9";
	size_t		 i;

	if (name == NULL || len == 0)
		return (-1);
	for (i = 0; i + 1 < len && h[i] != '\0'; i++)
		name[i] = h[i];
	name[i] = '\0';
	return (0);
}

long
readlink(const char *path, char *buf, size_t bufsize)
{

	(void)path;
	(void)buf;
	(void)bufsize;
	return (-1);			/* no symlinks */
}

char	*realpath_extsn(const char *path, char *resolved)
	    __asm__("_realpath$DARWIN_EXTSN");

char *
realpath_extsn(const char *path, char *resolved)
{
	char	*out;
	size_t	 i;

	/* Identity: no symlinks; "." and ".." are not resolved. */
	out = resolved != NULL ? resolved : (char *)malloc(1024);
	if (out == NULL)
		return (NULL);
	for (i = 0; i < 1023 && path[i] != '\0'; i++)
		out[i] = path[i];
	out[i] = '\0';
	return (out);
}

/*
 * Wall clock: the kernel's boot-time RTC anchor plus uptime, so cheap and
 * monotonic; EPERM if there was no usable RTC.  UTC only, no timezone
 * database; gettimeofday's second argument is ignored, as everywhere.
 */
struct s9_timeval {			/* kern/darwin.h's darwin_timeval */
	long		tv_sec;
	int		tv_usec;
	int		tv_pad;
};

/* struct rusage: the two times, then fourteen counters. */
struct s9_rusage {
	struct s9_timeval	ru_utime;
	struct s9_timeval	ru_stime;
	long			ru_counters[14];
};

#define	RUSAGE_SELF	0
#define	RUSAGE_CHILDREN	(-1)

/* The carry-capturing trap wrapper; defined with the process-control block. */
static long	bsd_call_e(long nr, long a, long b, long c);

int
gettimeofday(struct s9_timeval *tv, void *tz)
{

	(void)tz;
	return ((int)bsd_call_e(0x2000074, (long)tv, 0, 0));
}

long
time(long *t)
{
	struct s9_timeval	tv;

	if (gettimeofday(&tv, (void *)0) != 0)
		tv.tv_sec = 0;		/* no clock: 0, not C's (time_t)-1 */
	if (t != NULL)
		*t = tv.tv_sec;
	return (tv.tv_sec);
}

/*
 * clock_gettime: the two CPU-time clocks are getrusage's user and system
 * time (one thread per process, so they agree); every other id is the
 * wall clock.  Wall time is uptime plus a boot-time anchor nothing can
 * change, so it cannot be stepped or set back -- what MONOTONIC promises;
 * only its zero differs.
 */
struct s9_timespec {
	long	tv_sec;
	long	tv_nsec;
};

#define	CLOCK_PROCESS_CPUTIME_ID	12
#define	CLOCK_THREAD_CPUTIME_ID		16

int
clock_gettime(int clk, struct s9_timespec *ts)
{
	struct s9_rusage	ru;
	struct s9_timeval	tv;

	if (ts == (void *)0)
		return (-1);
	if (clk == CLOCK_PROCESS_CPUTIME_ID || clk == CLOCK_THREAD_CPUTIME_ID) {
		if (bsd_call_e(0x2000075, RUSAGE_SELF, (long)&ru, 0) < 0)
			return (-1);
		ts->tv_sec  = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec;
		ts->tv_nsec = ((long)ru.ru_utime.tv_usec +
		    ru.ru_stime.tv_usec) * 1000L;
		if (ts->tv_nsec >= 1000000000L) {
			ts->tv_sec++;
			ts->tv_nsec -= 1000000000L;
		}
		return (0);
	}
	if (gettimeofday(&tv, (void *)0) != 0)
		return (-1);
	ts->tv_sec  = tv.tv_sec;
	ts->tv_nsec = (long)tv.tv_usec * 1000L;
	return (0);
}

size_t
strftime(char *s, size_t max, const char *fmt, const void *tm)
{

	(void)fmt;
	(void)tm;
	if (s != NULL && max > 0)
		s[0] = '\0';
	return (0);
}

/* ---- uname, and the libc guname pulls in -------------------------------- */

/*
 * uname(3) reshapes the kernel's Darwin identity into Apple's struct
 * utsname; guname prints it unchecked.  The symbols after it are the
 * ordinary libc guname imports, each a real implementation unless there is
 * nothing real to return.
 */

#define	_SYS_NAMELEN	256

struct utsname {
	char	sysname[_SYS_NAMELEN];
	char	nodename[_SYS_NAMELEN];
	char	release[_SYS_NAMELEN];
	char	version[_SYS_NAMELEN];
	char	machine[_SYS_NAMELEN];
};

/* Copy one NUL-terminated identity field into a 256-byte utsname slot. */
static void
un_field(char *dst, const char *src)
{
	size_t	i;

	for (i = 0; i + 1 < _SYS_NAMELEN && i < DARWIN_UNAME_FIELD &&
	    src[i] != '\0'; i++)
		dst[i] = src[i];
	dst[i] = '\0';
}

int
uname(struct utsname *u)
{
	struct darwin_uname	k;

	if (u == NULL)
		return (-1);
	if (s9_uname(&k) < 0)
		return (-1);
	un_field(u->sysname, k.un_sysname);
	un_field(u->nodename, k.un_nodename);
	un_field(u->release, k.un_release);
	un_field(u->version, k.un_version);
	un_field(u->machine, k.un_machine);
	return (0);
}

/* errno's accessor; the cell itself is declared at the top of the file. */
int *
__error(void)
{

	return (&g_errno);
}

/*
 * mmap(2) / munmap(2), through the six-argument wrapper (also used by
 * select and pselect).  SYSCALL clobbers %rcx, so the fourth argument
 * (flags) travels in %r10, and fd and offset in %r8 and %r9, as Apple's
 * stubs load them.
 *
 * Failure is MAP_FAILED, not NULL: address zero is a legal mapping.
 */
static long
bsd_call6_e(long nr, long a, long b, long c, long d, long e, long f)
{
	register long	r10 __asm__("r10");
	register long	r8  __asm__("r8");
	register long	r9  __asm__("r9");
	long		ret;
	unsigned char	cf;

	r10 = d;
	r8  = e;
	r9  = f;
	__asm__ __volatile__(
	    "syscall\n\t"
	    "setc %1\n"
	    : "=a"(ret), "=r"(cf)
	    : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
	    : "rcx", "r11", "memory");
	if (cf) {
		g_errno = (int)ret;
		return (-1);
	}
	return (ret);
}

void *
mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
	long	rv;

	rv = bsd_call6_e(0x20000C5, (long)addr, (long)len, prot, flags,
	    fd, off);
	if (rv == -1)
		return (MAP_FAILED);
	return ((void *)rv);
}

int
munmap(void *addr, size_t len)
{

	return ((int)bsd_call6_e(0x2000049, (long)addr, (long)len, 0, 0, 0, 0));
}

/*
 * ioctl: passed to the kernel, which knows whether the fd is a terminal (a
 * file or pipe gets ENOTTY, and gcat and gls take their non-terminal paths).
 * The variadic third argument is a pointer for every request used here.
 */
int
ioctl(int fd, unsigned long request, ...)
{
	__builtin_va_list	ap;
	void			*arg;

	__builtin_va_start(ap, request);
	arg = __builtin_va_arg(ap, void *);
	__builtin_va_end(ap);
	return ((int)bsd_call_e(0x2000036, fd, (long)request, (long)arg));
}

/*
 * MB_CUR_MAX on modern macOS is a call to ___mb_cur_max(), not the legacy
 * `int __mb_cur_max' also exported above.  One byte per character.
 */
int
___mb_cur_max(void)
{

	return (1);
}

/* _exit(2): terminate now, skipping the atexit handlers exit(3) runs. */
void
_exit(int code)
{

	dsys(0x2000001, code, 0, 0);
	for (;;)
		;
}

void
abort(void)
{

	write(2, "abort\n", 6);
	_exit(134);				/* 128 + SIGABRT */
	for (;;)
		;
}

/*
 * __assert_rtn: Darwin's assert(3) failure handler.  A tripped assertion in
 * gfactor or gmp must terminate, not return, so print a diagnostic and abort.
 */
void
__assert_rtn(const char *func, const char *file, int line, const char *expr)
{

	(void)line;
	write(2, "Assertion failed: ", 18);
	if (expr != NULL)
		write(2, expr, strlen(expr));
	write(2, " (", 2);
	if (func != NULL)
		write(2, func, strlen(func));
	write(2, ", ", 2);
	if (file != NULL)
		write(2, file, strlen(file));
	write(2, ")\n", 2);
	abort();
}

/*
 * raise: SIGABRT must terminate, as abort(3) is specified to, so it goes to
 * abort.  Any other signal is not sent: raise returns 0 without running a
 * handler, although kill(2) below does deliver signals.
 */
int
raise(int sig)
{

	if (sig == 6)				/* SIGABRT */
		abort();
	return (0);
}

int
atexit(void (*fn)(void))
{

	if (fn == NULL || atexit_n >= ATEXIT_MAX)
		return (-1);
	atexit_fns[atexit_n++] = fn;
	return (0);
}

void *
calloc(size_t n, size_t size)
{
	size_t	total;
	void	*p;

	total = n * size;
	if (n != 0 && total / n != size)
		return (NULL);			/* multiplication overflow */
	p = malloc(total);
	if (p != NULL)
		(void)memset(p, 0, total);
	return (p);
}

int
memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char	*pa;
	const unsigned char	*pb;
	size_t			 i;

	pa = (const unsigned char *)a;
	pb = (const unsigned char *)b;
	for (i = 0; i < n; i++) {
		if (pa[i] != pb[i])
			return ((int)pa[i] - (int)pb[i]);
	}
	return (0);
}

/* memmove: copy n bytes; the regions may overlap (gmp's mpn shifts do). */
void *
memmove(void *dst, const void *src, size_t n)
{
	unsigned char		*d;
	const unsigned char	*s;
	size_t			 i;

	d = (unsigned char *)dst;
	s = (const unsigned char *)src;
	if (d == s || n == 0)
		return (dst);
	if (d < s) {
		for (i = 0; i < n; i++)
			d[i] = s[i];
	} else {
		for (i = n; i > 0; i--)
			d[i - 1] = s[i - 1];
	}
	return (dst);
}

/*
 * __memmove_chk / __memset_chk: _FORTIFY_SOURCE wrappers.  An unsized
 * destination comes as (size_t)-1; n > dstlen aborts, as on Darwin.
 */
void *
__memmove_chk(void *dst, const void *src, size_t n, size_t dstlen)
{

	if (n > dstlen) {
		write(2, "libSystem: __memmove_chk overflow\n", 34);
		abort();
	}
	return (memmove(dst, src, n));
}

void *
__memset_chk(void *dst, int c, size_t n, size_t dstlen)
{

	if (n > dstlen) {
		write(2, "libSystem: __memset_chk overflow\n", 33);
		abort();
	}
	return (memset(dst, c, n));
}

/* Length of the leading run of *s consisting only of bytes in `set`. */
size_t
strspn(const char *s, const char *set)
{
	size_t	i;

	for (i = 0; s[i] != '\0' &&
	    strchr(set, (unsigned char)s[i]) != NULL; i++)
		;
	return (i);
}

/* Length of the leading run of *s consisting of bytes not in `set'. */
size_t
strcspn(const char *s, const char *set)
{
	size_t	i;

	for (i = 0; s[i] != '\0' &&
	    strchr(set, (unsigned char)s[i]) == NULL; i++)
		;
	return (i);
}

/* C locale: one byte -> one wide character; conversion is stateless. */
size_t
mbrtowc(wchar_t *pwc, const char *s, size_t n, void *ps)
{

	(void)ps;
	if (s == NULL)
		return (0);			/* state reset */
	if (n == 0)
		return ((size_t)-2);		/* incomplete */
	if (pwc != NULL)
		*pwc = (wchar_t)(unsigned char)*s;
	return (*s == '\0' ? 0 : 1);
}

int
mbsinit(const void *ps)
{

	(void)ps;
	return (1);				/* always the initial state */
}

long
lseek(int fd, long off, int whence)
{

	return (s_lseek(fd, off, whence));
}

/*
 * Public read(2)/close(2)/open(2).  open goes through the errno-recording
 * wrapper (defined with process control below), so a shell's "cannot open"
 * names the real reason.
 */
static long	bsd_call_e(long nr, long a, long b, long c);

long
read(int fd, void *buf, unsigned long n)
{

	return (s_read(fd, buf, n));
}

int
close(int fd)
{

	return (s_close(fd));
}

/*
 * open(2).  The third argument exists only with O_CREAT (0x200): the
 * creation mode, from which the kernel subtracts the umask.  It must be
 * passed on, or `>' makes files mode 0000.
 */
int
open(const char *path, int flags, ...)
{
	__builtin_va_list	ap;
	int			mode;

	mode = 0;
	if ((flags & 0x0200) != 0) {
		__builtin_va_start(ap, flags);
		mode = __builtin_va_arg(ap, int);
		__builtin_va_end(ap);
	}
	return ((int)bsd_call_e(0x2000005, (long)path, flags, mode));
}

/*
 * fsync (Darwin #95).  The kernel batches mutations and publishes them by
 * policy; 0 from here means this descriptor's writes are on disk.
 */
int
fsync(int fd)
{

	return ((int)bsd_call_e(0x200005f, fd, 0, 0));
}

/*
 * fcntl (Darwin #92).  Every command goes to the kernel, which implements
 * F_DUPFD and F_DUPFD_CLOEXEC (lowest free fd >= arg; a shell parks its
 * saved std fds at 10+ this way) and answers the flag commands itself.
 * Answering here would hand back a fake 0, and 0 is a valid fd.
 */
int
fcntl(int fd, int cmd, ...)
{
	__builtin_va_list	ap;
	long			arg;

	__builtin_va_start(ap, cmd);
	arg = __builtin_va_arg(ap, long);
	__builtin_va_end(ap);
	return ((int)bsd_call_e(0x200005C, fd, cmd, arg));
}

/* Our stdio is unbuffered -- writes hit the kernel immediately. */
int
fflush(FILE *fp)
{

	(void)fp;
	return (0);
}

int
fileno(FILE *fp)
{

	return (fp != NULL ? fp->fd : -1);
}

/* Single-threaded: the FILE locks are no-ops. */
void
flockfile(FILE *fp)
{

	(void)fp;
}

void
funlockfile(FILE *fp)
{

	(void)fp;
}

/* No buffered bytes to discard. */
int
fpurge(FILE *fp)
{

	(void)fp;
	return (0);
}

int
fseeko(FILE *fp, int64_t off, int whence)
{

	if (fp == NULL)
		return (-1);
	if (s_lseek(fp->fd, (long)off, whence) < 0)
		return (-1);			/* e.g. a non-seekable std stream */
	fp->eof = 0;
	fp->aflags &= ~APPLE_SEOF;
	return (0);
}

int64_t
ftello(FILE *fp)
{

	if (fp == NULL)
		return (-1);
	return ((int64_t)s_lseek(fp->fd, 0, 1));	/* SEEK_CUR */
}

int
putc_unlocked(int c, FILE *fp)
{

	return (fputc(c, fp));
}

int
vfprintf(FILE *fp, const char *fmt, __builtin_va_list ap)
{

	return (vfmt(fp != NULL ? fp->fd : 2, NULL, 0, fmt, ap));
}

/*
 * vsprintf: unbounded, as everywhere; gmp's callers size dst from the
 * value being printed.
 */
int
vsprintf(char *dst, const char *fmt, __builtin_va_list ap)
{

	return (vfmt(-1, dst, (size_t)-1, fmt, ap));
}

/*
 * set/getprogname(): the short name coreutils prefixes diagnostics with.
 * Our dyld calls setprogname with argv[0] before LC_MAIN (on Darwin,
 * libSystem's initialiser takes it off the handoff stack); until then it
 * is a placeholder.
 */
static const char	*g_progname = "darwin";

void
setprogname(const char *name)
{
	const char	*p;

	if (name == NULL)
		return;
	/* BSD semantics: store the last path component, not the whole path. */
	for (p = name; *p != '\0'; p++)
		if (*p == '/')
			name = p + 1;
	g_progname = name;
}

const char *
getprogname(void)
{

	return (g_progname);
}

/* XSI strerror_r, over the errno table further down. */
char	*strerror(int errnum);

int
strerror_r(int errnum, char *buf, size_t buflen)
{
	const char	*m;
	size_t		 i;

	m = strerror(errnum);
	if (buf == NULL || buflen == 0)
		return (0);
	for (i = 0; i + 1 < buflen && m[i] != '\0'; i++)
		buf[i] = m[i];
	buf[i] = '\0';
	return (0);
}

/* ---- stack protector ---------------------------------------------------- */

/*
 * The canary that protected prologues load and epilogues compare.  Any
 * constant works; a real system randomises it, and we have no entropy
 * source.
 */
void	*__stack_chk_guard = (void *)0x595e9fbd94fda766ULL;

void
__stack_chk_fail(void)
{

	write(2, "libSystem: stack smashing detected\n", 35);
	exit(134);				/* 128 + SIGABRT */
}

/*
 * ____chkstk_darwin: the stack probe clang emits before a large or
 * variable-length frame.  It must touch the span in %rax below %rsp and
 * preserve every register, %rax and %rsp included.  Our ring-3 stack is
 * fully pre-mapped with no guard region, so a bare `ret' is correct as
 * long as the frame fits the stack the launcher maps.
 */
__asm__(
	".text\n"
	".globl ____chkstk_darwin\n"
	"____chkstk_darwin:\n"
	"\tret\n"
);

/*
 * dyld_stub_binder (libdyld, in Apple's libSystem umbrella) is the target
 * of classic lazy-binding stubs.  Exported so such binaries bind; our dyld
 * resolves lazy binds eagerly, so it is never entered.
 */
__asm__(
	".globl dyld_stub_binder\n"
	".globl _dyld_stub_binder\n"
	"dyld_stub_binder:\n"
	"_dyld_stub_binder:\n"
	"\tud2\n"
);

/* ---- process control (fork / exec / wait / pipes) ------------------------ */

/*
 * Carry-capturing BSD syscalls that set errno (gnulib branches on ENOENT
 * vs EACCES after exec, on ECHILD after wait).  bsd_call_e is the same as
 * bsd_call above.  The 4-argument form loads %r10, the SYSCALL slot for
 * the fourth argument (wait4's rusage pointer).
 */
static long
bsd_call_e(long nr, long a, long b, long c)
{
	long		ret;
	unsigned char	cf;

	__asm__ __volatile__(
	    "syscall\n\t"
	    "setc %1\n"
	    : "=a"(ret), "=r"(cf)
	    : "a"(nr), "D"(a), "S"(b), "d"(c)
	    : "rcx", "r11", "memory");
	if (cf) {
		g_errno = (int)ret;
		return (-1);
	}
	return (ret);
}

static long
bsd_call4_e(long nr, long a, long b, long c, long d)
{
	register long	r10 __asm__("r10");
	long		ret;
	unsigned char	cf;

	r10 = d;
	__asm__ __volatile__(
	    "syscall\n\t"
	    "setc %1\n"
	    : "=a"(ret), "=r"(cf)
	    : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10)
	    : "rcx", "r11", "memory");
	if (cf) {
		g_errno = (int)ret;
		return (-1);
	}
	return (ret);
}

/*
 * fork(2).  The child re-enters ring 3 after this `syscall' with only
 * %rax (= 0), %rsp and %rip guaranteed, so the wrapper saves the six
 * callee-saved registers on the stack first; the address-space copy
 * duplicates them and each side restores its own.  Carry set means no
 * child: errno in %rax, folded to -1 by fork_fail (out of line so the
 * normal path is pop+ret).
 */
long
fork_fail(long err)
{

	g_errno = (int)err;
	return (-1);
}

__asm__(
	".text\n"
	".globl _fork\n"
	"_fork:\n"
	"\tpushq %rbx\n"
	"\tpushq %rbp\n"
	"\tpushq %r12\n"
	"\tpushq %r13\n"
	"\tpushq %r14\n"
	"\tpushq %r15\n"
	"\tmovl $0x2000002, %eax\n"
	"\tsyscall\n"
	"\tjnc 1f\n"
	"\tmovq %rax, %rdi\n"
	"\tcall _fork_fail\n"
	"1:\n"
	"\tpopq %r15\n"
	"\tpopq %r14\n"
	"\tpopq %r13\n"
	"\tpopq %r12\n"
	"\tpopq %rbp\n"
	"\tpopq %rbx\n"
	"\tret\n"
);

extern int	fork(void);

/*
 * vfork: fork gives more than a vfork caller may rely on (the child has
 * its own copy of the address space and cannot scribble on the parent).
 */
int
vfork(void)
{

	return (fork());
}

/* execve(2): only ever returns on failure, -1 with errno set. */
int
execve(const char *path, char *const argv[], char *const envp[])
{

	return ((int)bsd_call_e(0x200003B, (long)path, (long)argv,
	    (long)envp));
}

int
execv(const char *path, char *const argv[])
{

	return (execve(path, argv, NULL));
}

/*
 * execvp: no PATH search needed: the kernel resolves the final path
 * component in its program registry, so a bare name and any absolute
 * spelling reach the same image.
 */
int
execvp(const char *file, char *const argv[])
{

	return (execve(file, argv, NULL));
}

int
wait4(int pid, int *status, int options, void *rusage)
{

	return ((int)bsd_call4_e(0x2000007, pid, (long)status, options,
	    (long)rusage));
}

int
waitpid(int pid, int *status, int options)
{

	return (wait4(pid, status, options, NULL));
}

int
wait(int *status)
{

	return (wait4(-1, status, 0, NULL));
}

/*
 * pipe(2): both ends come back packed in %rax, read end low, write end
 * high (kern/darwin.c says why not %rax/%rdx).  A private ABI between this
 * wrapper and the kernel.
 */
int
pipe(int fds[2])
{
	long	rv;

	rv = bsd_call_e(0x200002A, 0, 0, 0);
	if (rv < 0)
		return (-1);
	fds[0] = (int)(rv & 0x7FFFFFFF);
	fds[1] = (int)((unsigned long)rv >> 32);
	return (0);
}

int
dup(int fd)
{

	return ((int)bsd_call_e(0x2000029, fd, 0, 0));
}

int
dup2(int oldfd, int newfd)
{

	return ((int)bsd_call_e(0x200005A, oldfd, newfd, 0));
}

int
kill(int pid, int sig)
{

	return ((int)bsd_call_e(0x2000025, pid, sig, 0));
}

int
getppid(void)
{

	return ((int)dsys(0x2000027, 0, 0, 0));
}

/*
 * Signals.  sigaction/signal register a handler (or SIG_DFL/SIG_IGN) and
 * pass the kernel the trampoline below (arg2, like Apple's sa_tramp) to
 * enter ring 3 through.  Apple's sigset_t is a 32-bit mask; struct
 * sigaction starts with the handler.
 *
 * _sig_tramp is entered with rdi=signo, rsi=siginfo, rdx=ucontext,
 * r10=handler and rsp 16-aligned-plus-8 (as if called).  It calls the
 * handler, then sigreturn(ucontext) (0x20000B8), which does not return.
 *
 * The ucontext is kept on the stack, not in a callee-saved register.  A
 * frame built at a syscall's exit saves only rip, rsp, rflags and rax,
 * relying on the calling convention for the rest, so the trampoline must
 * not change any callee-saved register: sigreturn never returns to restore
 * one.  A value pushed below the kernel's frame touches nothing the
 * interrupted code owns.
 */
extern void	sig_tramp(void);

__asm__(
	".globl _sig_tramp\n"
	"_sig_tramp:\n"
	"\tpushq %rdx\n"		/* ucontext; also realigns for the call */
	"\tmovq %r10, %rax\n"		/* handler                             */
	"\tcall *%rax\n"		/* handler(signo, siginfo, ucontext)   */
	"\tpopq %rdi\n"			/* ucontext -> sigreturn arg0          */
	"\tmovq $0x20000B8, %rax\n"	/* SYS_sigreturn (184), BSD class      */
	"\tsyscall\n"
	"\tud2\n"			/* sigreturn does not return           */
);

/*
 * The kernel returns the replaced disposition in %rax: sigaction puts it
 * in oact's handler word, signal returns it.  make installs handlers only
 * where a signal is not already ignored, so it must be right.  A NULL act
 * queries, then sets the same disposition back.
 */
int
sigaction(int sig, const void *act, void *oact)
{
	long	handler;
	long	old;

	if (act != NULL)
		handler = (long)*(const unsigned long *)act;
	else {
		old = bsd_call_e(0x200002E, sig, 0, (long)&sig_tramp);
		if (old < 0)
			return (-1);
		handler = old;
	}
	old = bsd_call_e(0x200002E, sig, handler, (long)&sig_tramp);
	if (old < 0)
		return (-1);
	if (oact != NULL) {
		(void)memset(oact, 0, 16);
		*(unsigned long *)oact = (unsigned long)old;
	}
	return (0);
}

void *
signal(int sig, void *handler)
{
	long	old;

	old = bsd_call_e(0x200002E, sig, (long)handler, (long)&sig_tramp);
	if (old < 0)
		return ((void *)-1);		/* SIG_ERR */
	return ((void *)old);
}

int
sigprocmask(int how, const void *set, void *oset)
{
	unsigned int	newmask;
	long		old;

	/*
	 * A NULL set only queries: how == 0 leaves the mask alone and the
	 * kernel returns the current one in %rax for *oset.
	 */
	newmask = (set != NULL) ? *(const unsigned int *)set : 0u;
	if (set == NULL)
		how = 0;
	old = bsd_call_e(0x2000030, how, (long)newmask, 0);
	if (oset != NULL)
		*(unsigned int *)oset = (unsigned int)old;
	return (0);
}

int
sigemptyset(void *set)
{

	if (set != NULL)
		(void)memset(set, 0, 4);
	return (0);
}

/*
 * Real set operations on Apple's 32-bit sigset_t (signals 1..31, signal n
 * in bit n - 1, as <signal.h>'s macros and the kernel have it): a program
 * that blocks SIGCHLD, checks for a dead child and then pselects relies on
 * the mask to close the window between the two.
 */
int
sigaddset(void *set, int sig)
{

	if (set == NULL || sig < 1 || sig > 31) {
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	*(unsigned int *)set |= 1u << (sig - 1);
	return (0);
}

int
sigismember(const void *set, int sig)
{

	if (set == NULL || sig < 1 || sig > 31)
		return (0);
	return ((*(const unsigned int *)set & (1u << (sig - 1))) != 0);
}

int
setitimer(int which, const void *val, void *oval)
{

	(void)which;
	(void)val;
	(void)oval;
	return (0);
}

unsigned int
alarm(unsigned int secs)
{

	(void)secs;
	return (0);
}

/* ---- environment and working directory ---------------------------------- */

/*
 * The environment.  The default, used when the kernel hands over none, is
 * PATH for the synthetic /bin (the program registry as a directory,
 * kern/darwin.c), where everything runnable lives, and HOME: the one user
 * is root, whose home is the root of the volume (there is no /var/root).
 *
 * Older binaries bind the `environ' data symbol, newer ones call
 * _NSGetEnviron(); both reach the same storage (our dyld binds data
 * symbols, so `environ' is simply exported).
 */
static char	*environ_default[] = {
	(char *)"PATH=/bin",
	(char *)"HOME=/",
	0
};

char	**environ = environ_default;

char ***
_NSGetEnviron(void)
{

	return (&environ);
}

/*
 * Adopt the envp from the handoff stack; our dyld calls this before main,
 * like setprogname.  An empty vector (a task spawned from the native
 * shell) keeps the default, so PATH is still set.
 */
void
s9_environ_init(char **envp)
{

	if (envp != NULL && envp[0] != NULL)
		environ = envp;
}

/* The working directory belongs to the kernel. */
int
chdir(const char *path)
{

	return ((int)bsd_call_e(0x2000000 | 12, (long)path, 0, 0));
}

/*
 * Editing the environment.  The first edit copies the pointer vector into
 * malloc'd memory (the kernel's handoff-stack vector is never written),
 * grown as needed.  putenv keeps the caller's string, as POSIX requires;
 * setenv makes its own.
 */
static char	**environ_owned;		/* the vector, once ours   */
static size_t	  environ_cap;			/* slots in it, NULL incl. */

static size_t
environ_count(void)
{
	size_t	n;

	for (n = 0; environ != NULL && environ[n] != NULL; n++)
		continue;
	return (n);
}

/* Find "name=..." in environ; the index, or the count when absent. */
static size_t
environ_find(const char *name, size_t namelen)
{
	size_t	i;

	for (i = 0; environ != NULL && environ[i] != NULL; i++) {
		if (strncmp(environ[i], name, namelen) == 0 &&
		    environ[i][namelen] == '=')
			return (i);
	}
	return (i);
}

/* Make environ ours to edit, with room for `extra' more entries. */
static int
environ_own(size_t extra)
{
	char	**v;
	size_t	  n;
	size_t	  i;

	n = environ_count();
	if (environ == environ_owned && environ_owned != NULL &&
	    environ_cap >= n + extra + 1)
		return (0);
	v = malloc((n + extra + 16) * sizeof(char *));
	if (v == NULL) {
		g_errno = 12;			/* ENOMEM */
		return (-1);
	}
	for (i = 0; i < n; i++)
		v[i] = environ[i];
	v[n] = NULL;
	environ       = v;
	environ_owned = v;
	environ_cap   = n + extra + 16;
	return (0);
}

int
putenv(char *str)
{
	size_t	namelen;
	size_t	i;
	size_t	n;

	if (str == NULL || strchr(str, '=') == NULL) {
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	namelen = (size_t)(strchr(str, '=') - str);
	if (environ_own(1) != 0)
		return (-1);
	i = environ_find(str, namelen);
	n = environ_count();
	environ[i] = str;
	if (i == n)
		environ[n + 1] = NULL;
	return (0);
}

int
setenv(const char *name, const char *value, int overwrite)
{
	char	*s;
	size_t	 namelen;
	size_t	 i;
	size_t	 n;

	if (name == NULL || name[0] == '\0' || strchr(name, '=') != NULL) {
		g_errno = 22;
		return (-1);
	}
	if (value == NULL)
		value = "";
	namelen = strlen(name);
	i = environ_find(name, namelen);
	n = environ_count();
	if (i < n && !overwrite)
		return (0);
	s = malloc(namelen + 1 + strlen(value) + 1);
	if (s == NULL) {
		g_errno = 12;
		return (-1);
	}
	memcpy(s, name, namelen);
	s[namelen] = '=';
	strcpy(s + namelen + 1, value);
	return (putenv(s));
}

int
unsetenv(const char *name)
{
	size_t	namelen;
	size_t	i;
	size_t	n;

	if (name == NULL || name[0] == '\0' || strchr(name, '=') != NULL) {
		g_errno = 22;
		return (-1);
	}
	namelen = strlen(name);
	for (;;) {
		i = environ_find(name, namelen);
		n = environ_count();
		if (i == n)
			return (0);
		if (environ_own(0) != 0)
			return (-1);
		for (; i < n; i++)
			environ[i] = environ[i + 1];
	}
}

/* No process groups or resource limits: report success. */
int
setpgid(int pid, int pgid)
{

	(void)pid;
	(void)pgid;
	return (0);
}

int
setrlimit(int which, const void *rlp)
{

	(void)which;
	(void)rlp;
	return (0);
}

/* The rest of the sigset family, on Apple's 32-bit sigset_t. */
int
sigfillset(void *set)
{

	if (set != NULL)
		*(unsigned int *)set = 0xFFFFFFFFu;
	return (0);
}

int
sigdelset(void *set, int sig)
{

	if (set == NULL || sig < 1 || sig > 31) {
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	*(unsigned int *)set &= ~(1u << (sig - 1));
	return (0);
}

/*
 * sigsuspend: returns -1/EINTR at once instead of waiting for a signal.
 * gtimeout's `while (waitpid(pid, .., WNOHANG) == 0) sigsuspend(..)' then
 * polls, and still ends when the child exits.
 */
int
sigsuspend(const void *mask)
{

	(void)mask;
	g_errno = 4;				/* EINTR */
	return (-1);
}

/* No locale machinery: failure is the documented, handled answer. */
void *
newlocale(int mask, const char *name, void *base)
{

	(void)mask;
	(void)name;
	(void)base;
	return (NULL);
}

/* Leftmost byte of *s that appears in `set`, or NULL. */
char *
strpbrk(const char *s, const char *set)
{
	size_t	i;

	for (; *s != '\0'; s++) {
		for (i = 0; set[i] != '\0'; i++) {
			if (*s == set[i])
				return ((char *)s);
		}
	}
	return (NULL);
}

/*
 * strtod: decimal, optional fraction, optional exponent -- what gtimeout's
 * duration parser ("10", "1.5", "2e1") needs.  No hex floats, no INF/NAN;
 * plain multiply-accumulate, not correctly rounded.
 */
double
strtod(const char *s, char **endp)
{
	const char	*p;
	double		 frac;
	double		 val;
	int		 esign;
	int		 expn;
	int		 i;
	int		 neg;

	p = s;
	while (*p == ' ' || *p == '\t' || *p == '\n')
		p++;
	neg = 0;
	if (*p == '+' || *p == '-') {
		neg = (*p == '-');
		p++;
	}
	val = 0.0;
	while (*p >= '0' && *p <= '9') {
		val = val * 10.0 + (double)(*p - '0');
		p++;
	}
	if (*p == '.') {
		p++;
		frac = 0.1;
		while (*p >= '0' && *p <= '9') {
			val += (double)(*p - '0') * frac;
			frac *= 0.1;
			p++;
		}
	}
	if (*p == 'e' || *p == 'E') {
		p++;
		esign = 0;
		if (*p == '+' || *p == '-') {
			esign = (*p == '-');
			p++;
		}
		expn = 0;
		while (*p >= '0' && *p <= '9') {
			expn = expn * 10 + (*p - '0');
			p++;
		}
		for (i = 0; i < expn; i++)
			val = esign ? val / 10.0 : val * 10.0;
	}
	if (endp != NULL)
		*endp = (char *)p;
	return (neg ? -val : val);
}

double
strtod_l(const char *s, char **endp, void *loc)
{

	(void)loc;
	return (strtod(s, endp));
}

/* ---- what dash binds ---------------------------------------------------- */

/*
 * Everything below is imported by dash (Homebrew): it longjmps out of
 * errors, saves fds around redirections, walks PATH with stat, asks who it
 * is.  The answers fit this system: one user (root), one process group.
 */

/*
 * setjmp/longjmp in asm; dash's error handling longjmps across any call
 * depth.  This library is the only setjmp in the closure, so the jmp_buf
 * layout is private: six callee-saved registers + rsp + rip = 64 bytes,
 * inside Apple's 148-byte jmp_buf.  Unlike Darwin's setjmp, this one does
 * not save the signal mask.  longjmp(env, 0) delivers 1, per POSIX.
 */
__asm__(
	".text\n"
	".globl _setjmp\n"
	"_setjmp:\n"
	"\tmovq %rbx,  0(%rdi)\n"
	"\tmovq %rbp,  8(%rdi)\n"
	"\tmovq %r12, 16(%rdi)\n"
	"\tmovq %r13, 24(%rdi)\n"
	"\tmovq %r14, 32(%rdi)\n"
	"\tmovq %r15, 40(%rdi)\n"
	"\tleaq 8(%rsp), %rax\n"
	"\tmovq %rax, 48(%rdi)\n"
	"\tmovq (%rsp), %rax\n"
	"\tmovq %rax, 56(%rdi)\n"
	"\txorl %eax, %eax\n"
	"\tret\n"
	".globl _longjmp\n"
	"_longjmp:\n"
	"\tmovq  0(%rdi), %rbx\n"
	"\tmovq  8(%rdi), %rbp\n"
	"\tmovq 16(%rdi), %r12\n"
	"\tmovq 24(%rdi), %r13\n"
	"\tmovq 32(%rdi), %r14\n"
	"\tmovq 40(%rdi), %r15\n"
	"\tmovq 48(%rdi), %rsp\n"
	"\tmovl %esi, %eax\n"
	"\ttestl %eax, %eax\n"
	"\tjnz 1f\n"
	"\tmovl $1, %eax\n"
	"1:\tjmpq *56(%rdi)\n"
);

/*
 * Identity: root, one group, one process group led by whoever asks.  dash
 * enters privileged mode if uid != euid, so they are equal.
 */
int
getuid(void)
{

	return (0);
}

int
geteuid(void)
{

	return (0);
}

int
getgid(void)
{

	return (0);
}

int
getegid(void)
{

	return (0);
}

int
getpgrp(void)
{

	return (getpid());
}

/* No passwd database: tilde expansion of ~user finds nobody. */
void *
getpwnam(const char *name)
{

	(void)name;
	return (NULL);
}

/*
 * getcwd(3) over __getcwd(2), as in Darwin's libc: the syscall fills the
 * caller's buffer or fails with ERANGE; the allocating form is ours.
 */
#define	GETCWD_MAX	256		/* matches DARWIN_PATH_MAX */

char *
getcwd(char *buf, size_t size)
{
	char	tmp[GETCWD_MAX];
	size_t	n;

	if (buf == NULL) {
		/*
		 * The extension: allocate one that fits.  Asking into a local
		 * first sizes it to the answer, and a failure mallocs nothing.
		 */
		if (bsd_call_e(0x2000000 | 326, (long)tmp,
		    (long)sizeof(tmp), 0) < 0)
			return (NULL);
		for (n = 0; tmp[n] != '\0'; n++)
			continue;
		if (size != 0 && size < n + 1) {
			g_errno = 34;			/* ERANGE */
			return (NULL);
		}
		buf = (char *)malloc(n + 1);
		if (buf == NULL)
			return (NULL);
		for (n = 0; ; n++) {
			buf[n] = tmp[n];
			if (tmp[n] == '\0')
				break;
		}
		return (buf);
	}
	if (bsd_call_e(0x2000000 | 326, (long)buf, (long)size, 0) < 0)
		return (NULL);
	return (buf);
}

/* umask: kept by the kernel, which applies it to every mkdir and O_CREAT. */
int
umask(int mask)
{

	return ((int)bsd_call_e(0x200003C, mask, 0, 0));
}

/*
 * chmod, fchmod, lchmod.  Neither filesystem can make or name a symlink,
 * so lchmod is chmod.
 */
int
chmod(const char *path, unsigned short mode)
{

	return ((int)bsd_call_e(0x200000F, (long)path, (long)mode, 0));
}

int
fchmod(int fd, unsigned short mode)
{

	return ((int)bsd_call_e(0x200007C, fd, (long)mode, 0));
}

int
lchmod(const char *path, unsigned short mode)
{

	return (chmod(path, mode));
}

/*
 * chown, fchown, lchown.  There are no users: no uid table, no credentials
 * on a task.  Leaving owner and group alone (-1) or naming root succeeds
 * without a call; anything else is EPERM, as for an unprivileged caller,
 * which every chown caller handles.
 */
static int
chown_common(long owner, long group)
{

	if ((owner == -1 || owner == 0) && (group == -1 || group == 0))
		return (0);
	g_errno = 1;					/* EPERM */
	return (-1);
}

int
chown(const char *path, unsigned int owner, unsigned int group)
{

	(void)path;
	return (chown_common((long)(int)owner, (long)(int)group));
}

int
fchown(int fd, unsigned int owner, unsigned int group)
{

	(void)fd;
	return (chown_common((long)(int)owner, (long)(int)group));
}

int
lchown(const char *path, unsigned int owner, unsigned int group)
{

	(void)path;
	return (chown_common((long)(int)owner, (long)(int)group));
}

/* unlink(2), mkdir(2), rmdir(2): straight to the kernel. */
int
unlink(const char *path)
{

	return ((int)bsd_call_e(0x200000A, (long)path, 0, 0));
}

/* mode_t is 16 bits on Darwin; the kernel applies the umask. */
int
mkdir(const char *path, unsigned short mode)
{

	return ((int)bsd_call_e(0x2000088, (long)path, (long)mode, 0));
}

int
rmdir(const char *path)
{

	return ((int)bsd_call_e(0x2000089, (long)path, 0, 0));
}

/*
 * rename(2): one call.  Unlinking the destination first here would break
 * the atomic replace programs rely on.
 */
int
rename(const char *from, const char *to)
{

	return ((int)bsd_call_e(0x2000080, (long)from, (long)to, 0));
}


/*
 * Resource limits: everything unlimited (Darwin RLIM_INFINITY).  dash's
 * ulimit builtin reads these; struct rlimit is two 64-bit counts.
 */
int
getrlimit(int which, void *rlp)
{
	unsigned long long	*r;

	(void)which;
	r = (unsigned long long *)rlp;
	r[0] = 0x7FFFFFFFFFFFFFFFULL;		/* rlim_cur */
	r[1] = 0x7FFFFFFFFFFFFFFFULL;		/* rlim_max */
	return (0);
}

/* sysconf: dash asks for the clock tick to scale its times builtin. */
long
sysconf(int name)
{

	switch (name) {
	case 3:					/* _SC_CLK_TCK */
		return (100);
	case 5:					/* _SC_OPEN_MAX */
		return (32);
	case 29:				/* _SC_PAGESIZE */
		return (4096);
	default:
		return (-1);
	}
}

#define	CLK_TCK		100

static unsigned long
tv_ticks(const struct s9_timeval *tv)
{

	return ((unsigned long)tv->tv_sec * CLK_TCK +
	    (unsigned long)tv->tv_usec / (1000000 / CLK_TCK));
}

/*
 * times(3) as Apple's libc has it: getrusage's times for the process and
 * its waited-for children, and the time of day, in CLK_TCK ticks.
 */
long
times(void *buf)
{
	struct s9_rusage	 ru;
	struct s9_timeval	 now;
	unsigned long		*t;

	t = (unsigned long *)buf;
	if (bsd_call_e(0x2000075, RUSAGE_SELF, (long)&ru, 0) < 0)
		return (-1);
	t[0] = tv_ticks(&ru.ru_utime);
	t[1] = tv_ticks(&ru.ru_stime);
	if (bsd_call_e(0x2000075, RUSAGE_CHILDREN, (long)&ru, 0) < 0)
		return (-1);
	t[2] = tv_ticks(&ru.ru_utime);
	t[3] = tv_ticks(&ru.ru_stime);
	if (gettimeofday(&now, NULL) != 0)
		return (-1);
	return ((long)tv_ticks(&now));
}

/* clock(3): the process's user and system time in microseconds. */
unsigned long
clock(void)
{
	struct s9_rusage	ru;

	if (bsd_call_e(0x2000075, RUSAGE_SELF, (long)&ru, 0) < 0)
		return ((unsigned long)-1);
	return ((unsigned long)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) *
	    1000000UL + (unsigned long)(ru.ru_utime.tv_usec +
	    ru.ru_stime.tv_usec));
}

/*
 * killpg: the process group is the process (see getpgrp), so kill(2).
 * Only dash's interactive job control sends group signals.
 */
int
killpg(int pgrp, int sig)
{

	return (kill(pgrp, sig));
}

/* The pre-sigprocmask mask call: a no-op here; use sigprocmask. */
int
sigsetmask(int mask)
{

	(void)mask;
	return (0);
}

/* wait3 is wait4 with "any child" implied. */
int
wait3(int *status, int options, void *rusage)
{

	return (wait4(-1, status, options, rusage));
}

/*
 * Terminal control.  The settings belong to the device, not the
 * descriptor, so they live in the kernel and two programs sharing the
 * console see each other's changes: nothing is cached here, every call is
 * an ioctl on the caller's struct, in Apple's layout.
 *
 * The size is asserted, as in the kernel: it is encoded in the ioctl
 * number (0x48 in TIOCGETA), and a mismatch would silently move c_lflag.
 */
#define	TCSANOW		0
#define	TCSADRAIN	1
#define	TCSAFLUSH	2

#define	S9_TIOCGETA	0x40487413UL
#define	S9_TIOCSETA	0x80487414UL
#define	S9_TIOCSETAW	0x80487415UL
#define	S9_TIOCSETAF	0x80487416UL

struct s9_termios {
	unsigned long	c_iflag;
	unsigned long	c_oflag;
	unsigned long	c_cflag;
	unsigned long	c_lflag;
	unsigned char	c_cc[20];
	unsigned char	c_pad[4];
	unsigned long	c_ispeed;
	unsigned long	c_ospeed;
};

_Static_assert(sizeof(struct s9_termios) == 72, "the 0x48 in TIOCGETA");

int
tcgetattr(int fd, void *termios_p)
{

	return (ioctl(fd, S9_TIOCGETA, termios_p));
}

/*
 * tcsetattr: the action picks which of three ioctls to send; the kernel
 * does the draining and flushing.
 */
int
tcsetattr(int fd, int action, const void *termios_p)
{
	unsigned long	req;

	switch (action) {
	case TCSANOW:
		req = S9_TIOCSETA;
		break;
	case TCSADRAIN:
		req = S9_TIOCSETAW;
		break;
	case TCSAFLUSH:
		req = S9_TIOCSETAF;
		break;
	default:
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	return (ioctl(fd, req, (void *)(unsigned long)termios_p));
}

/*
 * The speed accessors only touch the struct.  BSD stores the baud rate
 * itself, not a table index, so B38400 is 38400.
 */
unsigned long
cfgetispeed(const void *termios_p)
{

	return (((const struct s9_termios *)termios_p)->c_ispeed);
}

unsigned long
cfgetospeed(const void *termios_p)
{

	return (((const struct s9_termios *)termios_p)->c_ospeed);
}

int
cfsetispeed(void *termios_p, unsigned long speed)
{

	((struct s9_termios *)termios_p)->c_ispeed = speed;
	return (0);
}

int
cfsetospeed(void *termios_p, unsigned long speed)
{

	((struct s9_termios *)termios_p)->c_ospeed = speed;
	return (0);
}

int
tcgetpgrp(int fd)
{

	(void)fd;
	g_errno = 25;				/* ENOTTY */
	return (-1);
}

int
tcsetpgrp(int fd, int pgrp)
{

	(void)fd;
	(void)pgrp;
	g_errno = 25;				/* ENOTTY */
	return (-1);
}

/*
 * fdopen (exported as fdopen$DARWIN_EXTSN under unix2003 versioning):
 * wrap an fd in a fresh FILE.  The mode string is ignored.
 */
FILE	*fdopen_extsn(int fd, const char *mode) __asm__("_fdopen$DARWIN_EXTSN");

FILE *
fdopen_extsn(int fd, const char *mode)
{
	FILE	*fp;

	(void)mode;
	if (fd < 0)
		return (NULL);
	fp = (FILE *)malloc(sizeof(*fp));
	if (fp == NULL)
		return (NULL);
	fp->fd     = fd;
	fp->eof    = 0;
	fp->rspace = 0;
	fp->wspace = 0;
	fp->aflags = 0;
	fp->afile  = (short)fd;
	fp->unget  = EOF;
	return (fp);
}

/* ---- string/scan helpers a shell leans on -------------------------------- */

void *
bsearch(const void *key, const void *base, size_t nmemb, size_t size,
    int (*compar)(const void *, const void *))
{
	const unsigned char	*b;
	size_t			 lo;
	size_t			 hi;
	size_t			 mid;
	int			 c;

	b  = (const unsigned char *)base;
	lo = 0;
	hi = nmemb;
	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		c = compar(key, b + mid * size);
		if (c == 0)
			return ((void *)(b + mid * size));
		if (c < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return (NULL);
}

char *
stpcpy(char *dst, const char *src)
{

	while ((*dst = *src) != '\0') {
		dst++;
		src++;
	}
	return (dst);
}

char *
stpncpy(char *dst, const char *src, size_t n)
{
	size_t	end;
	size_t	i;

	for (i = 0; i < n && src[i] != '\0'; i++)
		dst[i] = src[i];
	end = i;			/* dst+end: the NUL, or dst+n  */
	for (; i < n; i++)
		dst[i] = '\0';
	return (dst + end);
}

char *
strdup(const char *s)
{
	char	*d;
	size_t	 n;

	n = strlen(s) + 1;
	d = (char *)malloc(n);
	if (d == NULL)
		return (NULL);
	memcpy(d, s, n);
	return (d);
}

/* intmax_t == long on LP64: the strto*max family is strtol/strtoul. */
long long
strtoimax(const char *s, char **end, int base)
{

	return (strtol(s, end, base));
}

unsigned long long
strtoumax(const char *s, char **end, int base)
{

	return (strtoul(s, end, base));
}

/*
 * strerror/strsignal: names for the errnos kern/darwin.h can produce;
 * anything else is formatted into a static buffer, which POSIX allows.
 */
static char	strerror_buf[32];

static void
strerror_fmt(const char *prefix, int n)
{
	size_t	i;
	int	 d;

	for (i = 0; prefix[i] != '\0'; i++)
		strerror_buf[i] = prefix[i];
	if (n < 0) {
		strerror_buf[i++] = '-';
		n = -n;
	}
	d = (n >= 100) ? 100 : (n >= 10) ? 10 : 1;
	for (; d > 0; d /= 10)
		strerror_buf[i++] = (char)('0' + (n / d) % 10);
	strerror_buf[i] = '\0';
}

char *
strerror(int errnum)
{

	switch (errnum) {
	case 1:	 return ((char *)"Operation not permitted");
	case 2:	 return ((char *)"No such file or directory");
	case 3:	 return ((char *)"No such process");
	case 4:	 return ((char *)"Interrupted system call");
	case 5:	 return ((char *)"Input/output error");
	case 8:	 return ((char *)"Exec format error");
	case 9:	 return ((char *)"Bad file descriptor");
	case 10: return ((char *)"No child processes");
	case 12: return ((char *)"Cannot allocate memory");
	case 13: return ((char *)"Permission denied");
	case 14: return ((char *)"Bad address");
	case 22: return ((char *)"Invalid argument");
	case 24: return ((char *)"Too many open files");
	case 25: return ((char *)"Inappropriate ioctl for device");
	case 29: return ((char *)"Illegal seek");
	case 30: return ((char *)"Read-only file system");
	case 32: return ((char *)"Broken pipe");
	case 34: return ((char *)"Result too large");
	case 78: return ((char *)"Function not implemented");
	default:
		strerror_fmt("Unknown error: ", errnum);
		return (strerror_buf);
	}
}

char *
strsignal(int sig)
{

	switch (sig) {
	case 1:	 return ((char *)"Hangup");
	case 2:	 return ((char *)"Interrupt");
	case 3:	 return ((char *)"Quit");
	case 6:	 return ((char *)"Abort trap");
	case 9:	 return ((char *)"Killed");
	case 13: return ((char *)"Broken pipe");
	case 15: return ((char *)"Terminated");
	default:
		strerror_fmt("Signal ", sig);
		return (strerror_buf);
	}
}

/*
 * Wide/multibyte: the C locale is single-byte (__mb_cur_max == 1), so
 * every conversion is a 1:1 byte<->wchar walk and no shift state exists.
 */
size_t
mbrlen(const char *s, size_t n, void *ps)
{

	(void)ps;
	if (s == NULL)
		return (0);
	if (n == 0)
		return ((size_t)-2);		/* incomplete (no bytes) */
	return (*s == '\0' ? 0 : 1);
}

size_t
mbsrtowcs(wchar_t *dst, const char **src, size_t len, void *ps)
{
	const char	*s;
	size_t		 i;

	(void)ps;
	s = *src;
	if (dst == NULL)
		return (strlen(s));
	for (i = 0; i < len; i++) {
		dst[i] = (wchar_t)(unsigned char)s[i];
		if (s[i] == '\0') {
			*src = NULL;
			return (i);
		}
	}
	*src = s + len;
	return (len);
}

wchar_t *
wcschr(const wchar_t *ws, wchar_t wc)
{

	for (;; ws++) {
		if (*ws == wc)
			return ((wchar_t *)ws);
		if (*ws == 0)
			return (NULL);
	}
}

/* No named character classes: 0 is wctype(3)'s documented "no such class". */
unsigned long
wctype(const char *property)
{

	(void)property;
	return (0);
}

/* ---- what gls binds: the calendar, the mode string, the rest of ls(1) --- */

/*
 * gls (coreutils ls) formats per-file facts that come from the inode (mode,
 * owner, link count, dates).  What is missing -- ACLs, a group database, a
 * timezone -- is said where it occurs.
 */

/*
 * struct tm, Apple's layout: nine ints, then the two BSD extensions.
 * ls(1) formats dates with gnulib's own strftime, which reads tm_gmtoff
 * and tm_zone; both say UTC.
 */
struct tm {
	int	 tm_sec;
	int	 tm_min;
	int	 tm_hour;
	int	 tm_mday;
	int	 tm_mon;		/* 0-11 */
	int	 tm_year;		/* years since 1900 */
	int	 tm_wday;		/* 0 = Sunday */
	int	 tm_yday;		/* 0-365 */
	int	 tm_isdst;
	long	 tm_gmtoff;
	char	*tm_zone;
};

/*
 * The calendar both ways (Howard Hinnant's days_from_civil /
 * civil_from_days): start the year in March so February is not special,
 * count 400-year eras, and one linear formula gives the month lengths;
 * leap and century rules fall out of the era arithmetic.  fs/fat/fat.c has
 * the forward half.
 */
static int64_t
days_from_civil(int32_t y, uint32_t m, uint32_t d)
{
	int64_t		era;
	uint32_t	yoe;
	uint32_t	doy;
	uint32_t	doe;

	y -= (int32_t)(m <= 2u);
	era = (int64_t)(y >= 0 ? y : y - 399) / 400;
	yoe = (uint32_t)((int64_t)y - era * 400);
	doy = (153u * (m > 2u ? m - 3u : m + 9u) + 2u) / 5u + d - 1u;
	doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
	return (era * 146097 + (int64_t)doe - 719468);
}

static void
civil_from_days(int64_t z, int *y_out, unsigned *m_out, unsigned *d_out)
{
	int64_t		era;
	int64_t		y;
	uint64_t	doe;		/* day of era   [0, 146096] */
	uint64_t	yoe;		/* year of era  [0, 399]    */
	uint64_t	doy;		/* day of year, March-based */
	uint64_t	mp;		/* month        [0, 11]     */

	z += 719468;			/* move the epoch to 0000-03-01 */
	era = (z >= 0 ? z : z - 146096) / 146097;
	doe = (uint64_t)(z - era * 146097);
	yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	y   = (int64_t)yoe + era * 400;
	doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	mp  = (5 * doy + 2) / 153;
	*d_out = (unsigned)(doy - (153 * mp + 2) / 5 + 1);
	*m_out = (unsigned)(mp < 10 ? mp + 3 : mp - 9);
	*y_out = (int)(y + (*m_out <= 2));
}

/*
 * gmtime_r: seconds since the epoch to broken-down UTC.  localtime_r is the
 * same function: with no timezone database or TZ handling, any other
 * offset would be a guess, and tm_zone says UTC.
 */
struct tm *
gmtime_r(const int64_t *t, struct tm *tm)
{
	int64_t		secs;
	int64_t		days;
	int64_t		rem;
	unsigned	mon;
	unsigned	day;
	int		year;

	if (t == NULL || tm == NULL)
		return (NULL);
	secs = *t;

	/*
	 * Floor division, not C's truncation, so pre-1970 times land on the
	 * right day with a non-negative remainder.
	 */
	days = secs / 86400;
	rem  = secs % 86400;
	if (rem < 0) {
		rem += 86400;
		days -= 1;
	}

	civil_from_days(days, &year, &mon, &day);
	tm->tm_sec    = (int)(rem % 60);
	tm->tm_min    = (int)((rem / 60) % 60);
	tm->tm_hour   = (int)(rem / 3600);
	tm->tm_mday   = (int)day;
	tm->tm_mon    = (int)mon - 1;
	tm->tm_year   = year - 1900;
	/* 1970-01-01 was a Thursday (4); the +11 keeps the modulus positive. */
	tm->tm_wday   = (int)(((days % 7) + 11) % 7);
	tm->tm_yday   = (int)(days - days_from_civil(year, 1, 1));
	tm->tm_isdst  = 0;
	tm->tm_gmtoff = 0;
	tm->tm_zone   = (char *)"UTC";
	return (tm);
}

struct tm *
localtime_r(const int64_t *t, struct tm *tm)
{

	return (gmtime_r(t, tm));
}

/* tzset(3): no timezone to read; the state is already UTC. */
void
tzset(void)
{
}

/*
 * strmode(3): "drwxr-xr-x ", BSD's spelling with the trailing space where
 * macOS puts '+' or '@' for an ACL or extended attribute.  There are
 * neither here, but the column stays.
 */
void
strmode(int mode, char *p)
{

	switch (mode & 0170000) {
	case 0040000:	*p++ = 'd'; break;
	case 0100000:	*p++ = '-'; break;
	case 0120000:	*p++ = 'l'; break;
	case 0020000:	*p++ = 'c'; break;
	case 0060000:	*p++ = 'b'; break;
	case 0010000:	*p++ = 'p'; break;
	case 0140000:	*p++ = 's'; break;
	default:	*p++ = '?'; break;
	}

	*p++ = (mode & 0400) ? 'r' : '-';
	*p++ = (mode & 0200) ? 'w' : '-';
	if ((mode & 04000) != 0)
		*p++ = (mode & 0100) ? 's' : 'S';
	else
		*p++ = (mode & 0100) ? 'x' : '-';

	*p++ = (mode & 0040) ? 'r' : '-';
	*p++ = (mode & 0020) ? 'w' : '-';
	if ((mode & 02000) != 0)
		*p++ = (mode & 0010) ? 's' : 'S';
	else
		*p++ = (mode & 0010) ? 'x' : '-';

	*p++ = (mode & 0004) ? 'r' : '-';
	*p++ = (mode & 0002) ? 'w' : '-';
	if ((mode & 01000) != 0)
		*p++ = (mode & 0001) ? 't' : 'T';
	else
		*p++ = (mode & 0001) ? 'x' : '-';

	*p++ = ' ';
	*p = '\0';
}

/* ---- the small libc gls pulls in ---------------------------------------- */

size_t
strnlen(const char *s, size_t maxlen)
{
	size_t	n;

	for (n = 0; n < maxlen && s[n] != '\0'; n++)
		continue;
	return (n);
}

/*
 * __memcpy_chk: _FORTIFY_SOURCE's memcpy with a known destination size.
 * An oversized copy aborts; truncating would hide the bug.
 */
void *
__memcpy_chk(void *dst, const void *src, size_t len, size_t dstlen)
{

	if (len > dstlen)
		abort();
	return (memcpy(dst, src, len));
}

/*
 * Wide characters in the C locale.  wcwidth, which ls(1) aligns columns
 * by: 1 for a printable character, 0 for the null, -1 for a control
 * character.
 */
int
wcwidth(wchar_t wc)
{

	if (wc == 0)
		return (0);
	if (wc < 32 || (wc >= 0x7F && wc < 0xA0))
		return (-1);
	return (1);
}

int
btowc(int c)
{

	return (c == -1 ? -1 : (int)(unsigned char)c);
}

wchar_t *
wmemchr(const wchar_t *s, wchar_t c, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++) {
		if (s[i] == c)
			return ((wchar_t *)&s[i]);
	}
	return (NULL);
}

wchar_t *
wmemcpy(wchar_t *dst, const wchar_t *src, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		dst[i] = src[i];
	return (dst);
}

/*
 * Locale queries (setlocale(3) above answers "C").  localeconv gives the C
 * locale's values: "." as decimal point, empty strings, and CHAR_MAX
 * ("unspecified") for every numeric field.
 */
struct lconv {
	char	*decimal_point;
	char	*thousands_sep;
	char	*grouping;
	char	*int_curr_symbol;
	char	*currency_symbol;
	char	*mon_decimal_point;
	char	*mon_thousands_sep;
	char	*mon_grouping;
	char	*positive_sign;
	char	*negative_sign;
	char	 int_frac_digits;
	char	 frac_digits;
	char	 p_cs_precedes;
	char	 p_sep_by_space;
	char	 n_cs_precedes;
	char	 n_sep_by_space;
	char	 p_sign_posn;
	char	 n_sign_posn;
};

struct lconv *
localeconv(void)
{
	static struct lconv	lc;
	static char		empty[] = "";
	static char		dot[] = ".";

	lc.decimal_point     = dot;
	lc.thousands_sep     = empty;
	lc.grouping          = empty;
	lc.int_curr_symbol   = empty;
	lc.currency_symbol   = empty;
	lc.mon_decimal_point = empty;
	lc.mon_thousands_sep = empty;
	lc.mon_grouping      = empty;
	lc.positive_sign     = empty;
	lc.negative_sign     = empty;
	lc.int_frac_digits   = (char)127;	/* CHAR_MAX = unspecified */
	lc.frac_digits       = (char)127;
	lc.p_cs_precedes     = (char)127;
	lc.p_sep_by_space    = (char)127;
	lc.n_cs_precedes     = (char)127;
	lc.n_sep_by_space    = (char)127;
	lc.p_sign_posn       = (char)127;
	lc.n_sign_posn       = (char)127;
	return (&lc);
}

/*
 * uselocale(3): the previous locale is always the global C one, returned
 * as a non-null token because NULL means failure.
 */
void *
uselocale(void *loc)
{
	static int	global_locale;

	(void)loc;
	return (&global_locale);
}

/* MB_CUR_MAX for a named locale, which is always C. */
int
___mb_cur_max_l(void *loc)
{

	(void)loc;
	return (1);
}

/*
 * No group database (getgrgid above is the same); ls(1) prints the
 * numeric gid.
 */
void *
getgrnam(const char *name)
{

	(void)name;
	return (NULL);
}

/*
 * POSIX.1e ACLs, which these filesystems lack.  ls(1) calls acl_get_file
 * (or acl_get_link_np) per entry to decide on the '+', and acl_get_entry
 * to look inside.  NULL must come with errno ENOTSUP: gnulib treats any
 * other NULL as an error to report, while ACL_NOT_WELL_SUPPORTED() takes
 * ENOTSUP as "no ACLs here".
 */
#define	DARWIN_ENOTSUP	45

void *
acl_get_file(const char *path, unsigned int type)
{

	(void)path;
	(void)type;
	g_errno = DARWIN_ENOTSUP;
	return (NULL);
}

void *
acl_get_link_np(const char *path, unsigned int type)
{

	(void)path;
	(void)type;
	g_errno = DARWIN_ENOTSUP;
	return (NULL);
}

void *
acl_get_fd_np(int fd, unsigned int type)
{

	(void)fd;
	(void)type;
	g_errno = DARWIN_ENOTSUP;
	return (NULL);
}

int
acl_get_entry(void *acl, int entry_id, void **entry_p)
{

	(void)acl;
	(void)entry_id;
	(void)entry_p;
	return (-1);				/* no entries, ever */
}

int
acl_free(void *obj)
{

	(void)obj;
	return (0);
}

/*
 * pthread mutexes.  Every Darwin process here has one thread, so a lock is
 * uncontended and these are correct as no-ops.  They must become real if
 * Darwin processes ever get threads; nothing else will flag it.
 */
int
pthread_mutex_lock(void *m)
{

	(void)m;
	return (0);
}

int
pthread_mutex_unlock(void *m)
{

	(void)m;
	return (0);
}

/* ---- what gmake binds: readiness, spawning, a build tool's libc --------- */

/*
 * GNU make needs three kinds of thing: kernel calls (select/pselect,
 * access, ftruncate), posix_spawn -- built here from fork and execve,
 * since a copy-on-write fork costs what a spawn would -- and ordinary libc
 * (strndup, perror, setvbuf).
 *
 * The limits are noted where they live: the kernel refuses mkfifo, this
 * library refuses dlopen, getloadavg has nothing to report.
 */

/*
 * select(2), Darwin #93, and pselect through the style9-private class (the
 * kernel says why, next to DARWIN_SYS_select).  Binaries import several
 * spellings -- $1050 (10.5 SDK FD_SETSIZE semantics), $DARWIN_EXTSN
 * (extended-size fd_set) -- and all are the same call here: fd_set is 1024
 * bits either way and the kernel reads only the words nfds reaches.
 */
int
select(int nfds, void *rfds, void *wfds, void *efds, const void *tv)
{

	return ((int)bsd_call6_e(0x200005D, nfds, (long)rfds, (long)wfds,
	    (long)efds, (long)tv, 0));
}

int	select_1050(int, void *, void *, void *, const void *)
	    __asm__("_select$1050");
int	select_extsn(int, void *, void *, void *, const void *)
	    __asm__("_select$DARWIN_EXTSN");

int
select_1050(int nfds, void *rfds, void *wfds, void *efds, const void *tv)
{

	return (select(nfds, rfds, wfds, efds, tv));
}

int
select_extsn(int nfds, void *rfds, void *wfds, void *efds, const void *tv)
{

	return (select(nfds, rfds, wfds, efds, tv));
}

int
pselect(int nfds, void *rfds, void *wfds, void *efds, const void *ts,
    const void *sigmask)
{

	return ((int)bsd_call6_e(0x2A000007, nfds, (long)rfds, (long)wfds,
	    (long)efds, (long)ts, (long)sigmask));
}

int	pselect_1050(int, void *, void *, void *, const void *, const void *)
	    __asm__("_pselect$1050");
int	pselect_extsn(int, void *, void *, void *, const void *, const void *)
	    __asm__("_pselect$DARWIN_EXTSN");

int
pselect_1050(int nfds, void *rfds, void *wfds, void *efds, const void *ts,
    const void *sigmask)
{

	return (pselect(nfds, rfds, wfds, efds, ts, sigmask));
}

int
pselect_extsn(int nfds, void *rfds, void *wfds, void *efds, const void *ts,
    const void *sigmask)
{

	return (pselect(nfds, rfds, wfds, efds, ts, sigmask));
}

/* poll(2), Darwin #230. */
int
poll(void *fds, unsigned int nfds, int timeout)
{

	return ((int)bsd_call_e(0x20000E6, (long)fds, (long)nfds, timeout));
}

/*
 * Apple's <sys/select.h> guards FD_SET/FD_ISSET with this under
 * _FORTIFY_SOURCE: 1 means the fd fits, 0 aborts the caller.  FD_SETSIZE
 * is 1024.
 */
int
__darwin_check_fd_set_overflow(int n, const void *set, int unlimited)
{

	(void)set;
	if (unlimited != 0)
		return (1);
	return (n >= 0 && n < 1024);
}

/* access(2), Darwin #33.  The kernel says what the answer means here. */
int
access(const char *path, int mode)
{

	return ((int)bsd_call_e(0x2000021, (long)path, mode, 0));
}

/* ftruncate(2), Darwin #201; truncate(2) over it. */
int
ftruncate(int fd, long length)
{

	return ((int)bsd_call_e(0x20000C9, fd, length, 0));
}

int
truncate(const char *path, long length)
{
	int	fd;
	int	rv;
	int	err;

	fd = open(path, 1);			/* O_WRONLY */
	if (fd < 0)
		return (-1);
	rv  = ftruncate(fd, length);
	err = g_errno;
	close(fd);
	g_errno = err;
	return (rv);
}

/* mkfifo(2), Darwin #132.  Refused by the kernel, which says why. */
int
mkfifo(const char *path, unsigned short mode)
{

	return ((int)bsd_call_e(0x2000084, (long)path, (long)mode, 0));
}

/* remove(3): unlink, and rmdir for what unlink will not take. */
int
remove(const char *path)
{

	if (unlink(path) == 0)
		return (0);
	if (g_errno == 21 || g_errno == 1)	/* EISDIR, EPERM */
		return (rmdir(path));
	return (-1);
}

/* ---- posix_spawn --------------------------------------------------------- */

/*
 * Apple's posix_spawnattr_t and posix_spawn_file_actions_t are `void *`,
 * so what they point at is ours.  File actions run in order, as POSIX
 * requires (dup2 then close is not close then dup2).
 */
#define	SPAWN_FA_MAX		16
#define	SPAWN_FA_DUP2		1
#define	SPAWN_FA_CLOSE		2

#define	POSIX_SPAWN_SETSIGDEF	0x0004
#define	POSIX_SPAWN_SETSIGMASK	0x0008

struct s9_spawn_fa {
	int	fa_n;
	int	fa_kind[SPAWN_FA_MAX];
	int	fa_from[SPAWN_FA_MAX];
	int	fa_to[SPAWN_FA_MAX];
};

struct s9_spawn_attr {
	unsigned int	sa_sigmask;
	unsigned int	sa_sigdefault;
	short		sa_flags;
};

int
posix_spawn_file_actions_init(void **fap)
{
	struct s9_spawn_fa	*fa;

	fa = malloc(sizeof(*fa));
	if (fa == NULL)
		return (12);				/* ENOMEM */
	fa->fa_n = 0;
	*fap = fa;
	return (0);
}

int
posix_spawn_file_actions_destroy(void **fap)
{

	if (*fap != NULL)
		free(*fap);
	*fap = NULL;
	return (0);
}

static int
spawn_fa_add(void **fap, int kind, int from, int to)
{
	struct s9_spawn_fa	*fa;

	fa = *fap;
	if (fa == NULL || fa->fa_n >= SPAWN_FA_MAX)
		return (12);				/* ENOMEM */
	if (from < 0 || to < 0)
		return (9);				/* EBADF */
	fa->fa_kind[fa->fa_n] = kind;
	fa->fa_from[fa->fa_n] = from;
	fa->fa_to[fa->fa_n]   = to;
	fa->fa_n++;
	return (0);
}

int
posix_spawn_file_actions_adddup2(void **fap, int fd, int newfd)
{

	return (spawn_fa_add(fap, SPAWN_FA_DUP2, fd, newfd));
}

int
posix_spawn_file_actions_addclose(void **fap, int fd)
{

	return (spawn_fa_add(fap, SPAWN_FA_CLOSE, fd, fd));
}

int
posix_spawnattr_init(void **attrp)
{
	struct s9_spawn_attr	*sa;

	sa = malloc(sizeof(*sa));
	if (sa == NULL)
		return (12);
	sa->sa_flags      = 0;
	sa->sa_sigmask    = 0;
	sa->sa_sigdefault = 0;
	*attrp = sa;
	return (0);
}

int
posix_spawnattr_destroy(void **attrp)
{

	if (*attrp != NULL)
		free(*attrp);
	*attrp = NULL;
	return (0);
}

int
posix_spawnattr_setflags(void **attrp, short flags)
{
	struct s9_spawn_attr	*sa;

	sa = *attrp;
	if (sa == NULL)
		return (22);				/* EINVAL */
	sa->sa_flags = flags;
	return (0);
}

int
posix_spawnattr_setsigmask(void **attrp, const unsigned int *mask)
{
	struct s9_spawn_attr	*sa;

	sa = *attrp;
	if (sa == NULL || mask == NULL)
		return (22);
	sa->sa_sigmask = *mask;
	return (0);
}

int
posix_spawnattr_setsigdefault(void **attrp, const unsigned int *set)
{
	struct s9_spawn_attr	*sa;

	sa = *attrp;
	if (sa == NULL || set == NULL)
		return (22);
	sa->sa_sigdefault = *set;
	return (0);
}

/*
 * posix_spawn(3): fork, arrange the child, exec.  Errors are the return
 * value, not errno, so the existence check comes first: a missing program
 * is ENOENT before any child exists, as with the real one.  Later failures
 * in the child (a bad dup2, an image the loader refuses) exit 127, the
 * shell's way.
 */
int
posix_spawn(int *pidp, const char *path, void *const *fap, void *const *attrp,
    char *const argv[], char *const envp[])
{
	struct s9_spawn_fa	*fa;
	struct s9_spawn_attr	*sa;
	int			 i;
	int			 pid;
	int			 sig;

	if (access(path, 1) != 0)			/* X_OK */
		return (g_errno);
	fa = fap != NULL ? *fap : NULL;
	sa = attrp != NULL ? *attrp : NULL;

	pid = fork();
	if (pid < 0)
		return (g_errno);
	if (pid == 0) {
		if (fa != NULL) {
			for (i = 0; i < fa->fa_n; i++) {
				if (fa->fa_kind[i] == SPAWN_FA_CLOSE) {
					close(fa->fa_from[i]);
					continue;
				}
				if (fa->fa_from[i] == fa->fa_to[i])
					continue;
				if (dup2(fa->fa_from[i], fa->fa_to[i]) < 0)
					_exit(127);
			}
		}
		if (sa != NULL && (sa->sa_flags & POSIX_SPAWN_SETSIGDEF) != 0) {
			for (sig = 1; sig < 32; sig++)
				if ((sa->sa_sigdefault & (1u << (sig - 1))) != 0)
					(void)signal(sig, NULL);
		}
		if (sa != NULL && (sa->sa_flags & POSIX_SPAWN_SETSIGMASK) != 0)
			(void)sigprocmask(3, &sa->sa_sigmask, NULL);
		(void)execve(path, argv, envp != NULL ? envp : environ);
		_exit(127);
	}
	if (pidp != NULL)
		*pidp = pid;
	return (0);
}

/* The PATH search collapses to one try here, as execvp's does. */
int
posix_spawnp(int *pidp, const char *file, void *const *fap,
    void *const *attrp, char *const argv[], char *const envp[])
{

	return (posix_spawn(pidp, file, fap, attrp, argv, envp));
}

/* ---- ordinary libc ------------------------------------------------------ */

/*
 * bsd_signal(3): signal(3) with BSD semantics (the handler stays
 * installed), which is what signal(3) here has.
 */
void *
bsd_signal(int sig, void *handler)
{

	return (signal(sig, handler));
}

/* fopen under its unix2003 name, the way fdopen already is. */
FILE	*fopen_extsn(const char *path, const char *mode)
	    __asm__("_fopen$DARWIN_EXTSN");

FILE *
fopen_extsn(const char *path, const char *mode)
{

	return (fopen(path, mode));
}

/* feof(3) as a function, for a binary that did not inline the macro. */
int
feof(FILE *fp)
{

	if (fp == NULL)
		return (0);
	return ((fp->aflags & APPLE_SEOF) != 0);
}

/*
 * setvbuf(3): accepted and ignored.  An unbuffered stream never holds back
 * what a buffered one would have flushed, so every mode is satisfied.
 */
int
setvbuf(FILE *fp, char *buf, int mode, size_t size)
{

	(void)fp;
	(void)buf;
	(void)mode;
	(void)size;
	return (0);
}

void
perror(const char *s)
{

	if (s != NULL && s[0] != '\0')
		fprintf(__stderrp, "%s: %s\n", s, strerror(g_errno));
	else
		fprintf(__stderrp, "%s\n", strerror(g_errno));
}

char *
strndup(const char *s, size_t n)
{
	char	*d;
	size_t	 len;

	for (len = 0; len < n && s[len] != '\0'; len++)
		continue;
	d = malloc(len + 1);
	if (d == NULL)
		return (NULL);
	memcpy(d, s, len);
	d[len] = '\0';
	return (d);
}

/* long long is long on this ABI, so strtoll is strtol. */
long long
strtoll(const char *s, char **end, int base)
{

	return ((long long)strtol(s, end, base));
}

double
atof(const char *s)
{

	return (strtod(s, NULL));
}

/*
 * __strncpy_chk: _FORTIFY_SOURCE strncpy.  A copy that would overrun the
 * known destination size aborts, as Apple's does.
 */
char *
__strncpy_chk(char *dst, const char *src, size_t n, size_t dstlen)
{

	if (n > dstlen)
		abort();
	return (strncpy(dst, src, n));
}

/*
 * asctime(3) and ctime(3): the fixed 26-character form, "Www Mmm dd
 * hh:mm:ss yyyy\n".  Over the same calendar arithmetic as gmtime_r.
 */
static const char	asctime_wday[7][4] = {
	"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};
static const char	asctime_mon[12][4] = {
	"Jan", "Feb", "Mar", "Apr", "May", "Jun",
	"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

char *
asctime_r(const struct tm *tm, char *buf)
{
	const char	*wd;
	const char	*mn;

	if (tm == NULL || buf == NULL)
		return (NULL);
	wd = tm->tm_wday >= 0 && tm->tm_wday < 7 ?
	    asctime_wday[tm->tm_wday] : "???";
	mn = tm->tm_mon >= 0 && tm->tm_mon < 12 ?
	    asctime_mon[tm->tm_mon] : "???";
	snprintf(buf, 26, "%s %s %2d %02d:%02d:%02d %d\n", wd, mn,
	    tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec,
	    tm->tm_year + 1900);
	return (buf);
}

char *
asctime(const struct tm *tm)
{
	static char	buf[32];

	return (asctime_r(tm, buf));
}

char *
ctime_r(const long *t, char *buf)
{
	struct tm	tm;
	int64_t		secs;

	if (t == NULL)
		return (NULL);
	secs = (int64_t)*t;
	if (localtime_r(&secs, &tm) == NULL)
		return (NULL);
	return (asctime_r(&tm, buf));
}

char *
ctime(const long *t)
{
	static char	buf[32];

	return (ctime_r(t, buf));
}

struct tm *
localtime(const long *t)
{
	static struct tm	tm;
	int64_t			secs;

	if (t == NULL)
		return (NULL);
	secs = (int64_t)*t;
	return (localtime_r(&secs, &tm));
}

/*
 * getloadavg(3): the kernel keeps no load average, so -1/ENOSYS; make then
 * says once that it cannot enforce load limits.
 */
int
getloadavg(double *avg, int n)
{

	(void)avg;
	(void)n;
	g_errno = 78;				/* ENOSYS */
	return (-1);
}

/* There is one user and it is root. */
char *
getlogin(void)
{

	return ((char *)"root");
}

/*
 * confstr(3): only _CS_PATH (1) is answered, with the default
 * environment's /bin.  Returns the length needed, NUL included, and copies
 * what fits.
 */
size_t
confstr(int name, char *buf, size_t len)
{
	const char	*v;
	size_t		 n;
	size_t		 i;

	if (name != 1) {
		g_errno = 22;			/* EINVAL */
		return (0);
	}
	v = "/bin";
	n = strlen(v) + 1;
	if (buf != NULL && len > 0) {
		for (i = 0; i + 1 < len && v[i] != '\0'; i++)
			buf[i] = v[i];
		buf[i] = '\0';
	}
	return (n);
}

/*
 * ttyname(3): "/dev/console", which the kernel can open, for a descriptor
 * that is the console; ENOTTY otherwise.
 */
char *
ttyname(int fd)
{

	if (!isatty(fd)) {
		g_errno = 25;			/* ENOTTY */
		return (NULL);
	}
	return ((char *)"/dev/console");
}

int
ttyname_r(int fd, char *buf, size_t len)
{
	const char	*name;
	size_t		 n;

	name = ttyname(fd);
	if (name == NULL)
		return (25);
	n = strlen(name) + 1;
	if (len < n)
		return (34);			/* ERANGE */
	memcpy(buf, name, n);
	return (0);
}

/*
 * dlopen(3) and family: no dynamic loading after dyld hands off.  dlopen
 * returns NULL and dlerror says why, once; dlsym finds nothing.  Programs
 * that load plugins only on request (make's $(load)) still run.
 */
static const char	*dl_error_pending;

void *
dlopen(const char *path, int mode)
{

	(void)path;
	(void)mode;
	dl_error_pending = "dynamic loading is not supported on style9";
	return (NULL);
}

void *
dlsym(void *handle, const char *symbol)
{

	(void)handle;
	(void)symbol;
	dl_error_pending = "symbol not found: no image is open";
	return (NULL);
}

char *
dlerror(void)
{
	const char	*e;

	e = dl_error_pending;
	dl_error_pending = NULL;
	return ((char *)e);
}

int
dlclose(void *handle)
{

	(void)handle;
	return (0);
}

/*
 * mkstemps(3) and mkstemp(3): replace the XXXXXX before `suffixlen'
 * trailing bytes until O_EXCL accepts the name.  Candidates come from the
 * pid and a counter, not randomness: one user, no adversary.
 */
int
mkstemps(char *tmpl, int suffixlen)
{
	static unsigned long	counter;
	unsigned long		v;
	size_t			len;
	size_t			i;
	char			*x;
	int			fd;
	int			tries;

	len = strlen(tmpl);
	if (suffixlen < 0 || len < 6 + (size_t)suffixlen) {
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	x = tmpl + len - 6 - (size_t)suffixlen;
	for (i = 0; i < 6; i++) {
		if (x[i] != 'X') {
			g_errno = 22;
			return (-1);
		}
	}
	for (tries = 0; tries < 100; tries++) {
		v = (unsigned long)getpid() * 7919ul + counter++;
		for (i = 0; i < 6; i++) {
			x[i] = (char)('a' + (v % 26));
			v /= 26;
		}
		fd = open(tmpl, 0x0002 | 0x0200 | 0x0800, 0600);
		if (fd >= 0)
			return (fd);
		if (g_errno != 17)		/* EEXIST: try another */
			return (-1);
	}
	g_errno = 17;
	return (-1);
}

int
mkstemp(char *tmpl)
{

	return (mkstemps(tmpl, 0));
}

/*
 * tmpfile(3): create, then unlink while open; the volume keeps the orphan
 * until the last close.
 */
FILE *
tmpfile(void)
{
	char	name[32];
	FILE	*fp;
	int	 fd;

	strcpy(name, "/tmp/tmpf.XXXXXX");
	fd = mkstemp(name);
	if (fd < 0)
		return (NULL);
	(void)unlink(name);
	fp = fdopen_extsn(fd, "w+");
	if (fp == NULL)
		close(fd);
	return (fp);
}

/* ---- what sqlite3 binds: a database's libc ------------------------------ */

/*
 * The sqlite3 shell is the first database here.  It reads and writes its
 * file at offsets (pread/pwrite), asks what volume the file is on (statfs,
 * which picks its locking style), allocates through a malloc zone, and
 * gives SQL its math functions over libm.  Its pthread calls serve worker
 * threads it starts only when told to (PRAGMA threads), so pthread_create
 * fails honestly and sqlite sorts on its one thread.
 */

/* ---- libm, on the x87 unit ---------------------------------------------- */

/*
 * The x87 unit computes the transcendental functions to 64 bits -- fsin,
 * fcos, fptan and fpatan, fyl2x for logarithms, f2xm1 and fscale for
 * powers of two -- and the result is rounded once, to double, on return:
 * close to correctly rounded, not proven so.
 */
#define	M_LOG2E_L	1.44269504088896340736L
#define	M_LN2_L		0.693147180559945309417L
#define	M_LG2_L		0.301029995663981195214L	/* log10(2) */
#define	M_2PI_L		6.28318530717958647693L
#define	M_TWO28		268435456.0
#define	M_TWO52		4503599627370496.0
#define	M_TWO63		9223372036854775808.0

union m_dbits {
	double		d;
	uint64_t	u;
};

static double
m_fabs(double x)
{
	union m_dbits	v;

	v.d = x;
	v.u &= ~((uint64_t)1 << 63);
	return (v.d);
}

static double
m_copysign(double x, double s)
{
	union m_dbits	vx;
	union m_dbits	vs;

	vx.d = x;
	vs.d = s;
	vx.u = (vx.u & ~((uint64_t)1 << 63)) | (vs.u & ((uint64_t)1 << 63));
	return (vx.d);
}

static double
m_nan(void)
{
	union m_dbits	v;

	v.u = 0x7FF8000000000000ULL;
	return (v.d);
}

static double
m_inf(void)
{
	union m_dbits	v;

	v.u = 0x7FF0000000000000ULL;
	return (v.d);
}

/* x - n * y with x's sign: fprem, repeated until it reports complete. */
static long double
m_fmodl(long double x, long double y)
{
	long double	r;

	__asm__("1:\n\t"
	    "fprem\n\t"
	    "fnstsw %%ax\n\t"
	    "testw $0x400, %%ax\n\t"
	    "jnz 1b"
	    : "=t"(r) : "0"(x), "u"(y) : "ax", "cc");
	return (r);
}

/* fsin, fcos and fptan take |x| < 2^63; reduce anything larger first. */
static long double
m_trigarg(double x)
{

	if (m_fabs(x) >= M_TWO63)
		return (m_fmodl(x, M_2PI_L));
	return (x);
}

/* atan(y / x) in the quadrant of (x, y). */
static long double
m_atan2l(long double y, long double x)
{
	long double	r;

	__asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
	return (r);
}

static long double
m_sqrtl(long double x)
{
	long double	r;

	__asm__("fsqrt" : "=t"(r) : "0"(x));
	return (r);
}

/* y * log2(x).  x = 0 gives -inf, x < 0 a NaN. */
static long double
m_ylog2l(long double y, long double x)
{
	long double	r;

	__asm__("fyl2x" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
	return (r);
}

/* ln(1 + x), exact near 0, where fyl2xp1 is valid. */
static long double
m_log1pl(long double x)
{
	long double	r;

	if (x > -0.29L && x < 0.29L) {
		__asm__("fyl2xp1" : "=t"(r) : "0"(x), "u"(M_LN2_L) : "st(1)");
		return (r);
	}
	return (m_ylog2l(M_LN2_L, 1.0L + x));
}

/* 2^t: f2xm1 on the fraction, fscale by the whole part. */
static long double
m_exp2l(long double t)
{
	long double	i;
	long double	r;

	if (t != t)
		return (t);
	if (t > 16384.0L)
		return (m_inf());
	if (t < -16500.0L)
		return (0.0L);
	__asm__("frndint" : "=t"(i) : "0"(t));
	__asm__("f2xm1" : "=t"(r) : "0"(t - i));
	__asm__("fscale" : "=t"(r) : "0"(r + 1.0L), "u"(i));
	return (r);
}

/* e^x - 1, exact near 0, where computing e^x first would cancel. */
static long double
m_expm1l(long double x)
{
	long double	t;
	long double	r;

	t = x * M_LOG2E_L;
	if (t > -1.0L && t < 1.0L) {
		__asm__("f2xm1" : "=t"(r) : "0"(t));
		return (r);
	}
	return (m_exp2l(t) - 1.0L);
}

double
sqrt(double x)
{
	double	r;

	__asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
	return (r);
}

double
sin(double x)
{
	long double	r;

	__asm__("fsin" : "=t"(r) : "0"(m_trigarg(x)));
	return ((double)r);
}

double
cos(double x)
{
	long double	r;

	__asm__("fcos" : "=t"(r) : "0"(m_trigarg(x)));
	return ((double)r);
}

double
tan(double x)
{
	long double	r;

	/* fptan pushes 1.0 above the tangent; pop it. */
	__asm__("fptan\n\t"
	    "fstp %%st(0)" : "=t"(r) : "0"(m_trigarg(x)));
	return ((double)r);
}

double
atan2(double y, double x)
{

	return ((double)m_atan2l(y, x));
}

double
atan(double x)
{

	return ((double)m_atan2l(x, 1.0L));
}

/* |x| > 1 takes the square root of a negative: a NaN, as it should. */
double
asin(double x)
{
	long double	l;

	l = x;
	return ((double)m_atan2l(l, m_sqrtl((1.0L - l) * (1.0L + l))));
}

double
acos(double x)
{
	long double	l;

	l = x;
	return ((double)m_atan2l(m_sqrtl((1.0L - l) * (1.0L + l)), l));
}

double
exp(double x)
{

	return ((double)m_exp2l((long double)x * M_LOG2E_L));
}

double
log(double x)
{

	return ((double)m_ylog2l(M_LN2_L, x));
}

double
log2(double x)
{

	return ((double)m_ylog2l(1.0L, x));
}

double
log10(double x)
{

	return ((double)m_ylog2l(M_LG2_L, x));
}

double
fmod(double x, double y)
{

	return ((double)m_fmodl(x, y));
}

double
trunc(double x)
{

	if (!(m_fabs(x) < M_TWO52))	/* already whole, infinite or NaN */
		return (x);
	return (m_copysign((double)(int64_t)x, x));
}

/* y is a whole number; every double of magnitude 2^52 or more is one. */
static int
m_isint(double y)
{

	return (m_fabs(y) >= M_TWO52 || y == trunc(y));
}

static int
m_isodd(double y)
{

	return (m_fabs(y) < 2.0 * M_TWO52 && m_isint(y) &&
	    m_fmodl(y, 2.0L) != 0.0L);
}

/*
 * pow(3): 2^(y log2 x), both steps in 64-bit precision.  The edges
 * fyl2x would get wrong -- zeros, infinities, negative bases -- are
 * C99's table, taken first.
 */
double
pow(double x, double y)
{
	long double	r;
	int		neg;

	if (y == 0.0 || x == 1.0)
		return (1.0);
	if (x != x || y != y)
		return (x + y);
	if (x == 0.0) {
		neg = m_copysign(1.0, x) < 0.0 && m_isodd(y);
		r = y > 0.0 ? 0.0L : (long double)m_inf();
		return (neg ? -(double)r : (double)r);
	}
	neg = 0;
	if (x < 0.0) {
		if (!m_isint(y))
			return (m_nan());
		neg = m_isodd(y);
		x = -x;
	}
	if (x == 1.0)
		return (neg ? -1.0 : 1.0);
	if (y == m_inf())
		r = x > 1.0 ? m_inf() : 0.0;
	else if (y == -m_inf())
		r = x > 1.0 ? 0.0 : m_inf();
	else if (x == m_inf())
		r = y > 0.0 ? m_inf() : 0.0;
	else
		r = m_exp2l(m_ylog2l(y, x));
	return (neg ? -(double)r : (double)r);
}

double
sinh(double x)
{
	long double	a;
	long double	e;

	a = m_fabs(x);
	if (a > 1000.0)
		return (m_copysign(m_inf(), x));
	e = m_expm1l(a);
	return (m_copysign((double)((e + e / (e + 1.0L)) / 2.0L), x));
}

double
cosh(double x)
{
	long double	e;

	if (m_fabs(x) > 1000.0)
		return (m_inf());
	e = m_exp2l(m_fabs(x) * M_LOG2E_L);
	return ((double)((e + 1.0L / e) / 2.0L));
}

double
tanh(double x)
{
	long double	a;
	long double	e;

	a = m_fabs(x);
	if (a > 22.0)
		return (m_copysign(1.0, x));
	e = m_expm1l(2.0L * a);
	return (m_copysign((double)(e / (e + 2.0L)), x));
}

double
asinh(double x)
{
	long double	a;
	long double	r;

	a = m_fabs(x);
	if (a > M_TWO28)		/* sqrt(a^2 + 1) is a */
		r = m_ylog2l(M_LN2_L, a) + M_LN2_L;
	else
		r = m_log1pl(a + a * a / (1.0L + m_sqrtl(1.0L + a * a)));
	return (m_copysign((double)r, x));
}

double
acosh(double x)
{
	long double	t;

	if (x < 1.0)
		return (m_nan());
	if (x > M_TWO28)
		return ((double)(m_ylog2l(M_LN2_L, x) + M_LN2_L));
	t = (long double)x - 1.0L;
	return ((double)m_log1pl(t + m_sqrtl(2.0L * t + t * t)));
}

double
atanh(double x)
{
	long double	a;

	a = m_fabs(x);
	if (a > 1.0)
		return (m_nan());
	if (a == 1.0)
		return (m_copysign(m_inf(), x));
	return (m_copysign((double)(0.5L * m_log1pl(2.0L * a / (1.0L - a))),
	    x));
}

/* ---- strings ------------------------------------------------------------- */

size_t
strlcpy(char *dst, const char *src, size_t size)
{
	size_t	n;
	size_t	k;

	n = strlen(src);
	if (size != 0) {
		k = n < size - 1 ? n : size - 1;
		memcpy(dst, src, k);
		dst[k] = '\0';
	}
	return (n);
}

size_t
strlcat(char *dst, const char *src, size_t size)
{
	size_t	d;

	for (d = 0; d < size && dst[d] != '\0'; d++)
		continue;
	if (d == size)
		return (size + strlen(src));
	return (d + strlcpy(dst + d, src, size - d));
}

/* The _FORTIFY_SOURCE forms: `objsize` is what the compiler knew of dst. */
size_t
__strlcpy_chk(char *dst, const char *src, size_t size, size_t objsize)
{

	if (size > objsize)
		abort();
	return (strlcpy(dst, src, size));
}

size_t
__strlcat_chk(char *dst, const char *src, size_t size, size_t objsize)
{

	if (size > objsize)
		abort();
	return (strlcat(dst, src, size));
}

/* ---- malloc zones -------------------------------------------------------- */

/*
 * <malloc/malloc.h>.  Every zone is the one heap; a zone is only the
 * struct its callers reach through.  sqlite3 asks a block's size as
 * zone->size(zone, p), so the members through zone_name sit where
 * Apple's malloc_zone_t has them; the rest (batch calls, introspection,
 * version 0) are NULL.
 */
typedef struct malloc_zone {
	void		*reserved1;
	void		*reserved2;
	size_t		(*size)(struct malloc_zone *, const void *);
	void		*(*malloc)(struct malloc_zone *, size_t);
	void		*(*calloc)(struct malloc_zone *, size_t, size_t);
	void		*(*valloc)(struct malloc_zone *, size_t);
	void		(*free)(struct malloc_zone *, void *);
	void		*(*realloc)(struct malloc_zone *, void *, size_t);
	void		(*destroy)(struct malloc_zone *);
	const char	*zone_name;
	void		*rest[10];
} malloc_zone_t;

/* The usable size malloc() recorded in the block's header. */
size_t
malloc_size(const void *p)
{

	if (p == NULL)
		return (0);
	return (*(const size_t *)(const void *)((const unsigned char *)p -
	    16));
}

static size_t
zone_size(malloc_zone_t *z, const void *p)
{

	(void)z;
	return (malloc_size(p));
}

static void *
zone_malloc(malloc_zone_t *z, size_t n)
{

	(void)z;
	return (malloc(n));
}

static void *
zone_calloc(malloc_zone_t *z, size_t n, size_t size)
{

	(void)z;
	return (calloc(n, size));
}

static void
zone_free(malloc_zone_t *z, void *p)
{

	(void)z;
	free(p);
}

static void *
zone_realloc(malloc_zone_t *z, void *p, size_t n)
{

	(void)z;
	return (realloc(p, n));
}

static void
zone_destroy(malloc_zone_t *z)
{

	(void)z;
}

static malloc_zone_t	default_zone = {
	.size      = zone_size,
	.malloc    = zone_malloc,
	.calloc    = zone_calloc,
	.free      = zone_free,
	.realloc   = zone_realloc,
	.destroy   = zone_destroy,
	.zone_name = "DefaultMallocZone",
};

malloc_zone_t *
malloc_default_zone(void)
{

	return (&default_zone);
}

malloc_zone_t *
malloc_create_zone(size_t start_size, unsigned flags)
{
	malloc_zone_t	*z;

	(void)start_size;
	(void)flags;
	z = malloc(sizeof(*z));
	if (z != NULL) {
		memcpy(z, &default_zone, sizeof(*z));
		z->zone_name = NULL;
	}
	return (z);
}

/* The name is kept by reference, not copied as Apple's is. */
void
malloc_set_zone_name(malloc_zone_t *z, const char *name)
{

	if (z != NULL)
		z->zone_name = name;
}

void *
malloc_zone_malloc(malloc_zone_t *z, size_t n)
{

	(void)z;
	return (malloc(n));
}

void
malloc_zone_free(malloc_zone_t *z, void *p)
{

	(void)z;
	free(p);
}

void *
malloc_zone_realloc(malloc_zone_t *z, void *p, size_t n)
{

	(void)z;
	return (realloc(p, n));
}

/* ---- threads, of which there is one -------------------------------------- */

/*
 * A mutex can never be contended, so these succeed doing nothing, like
 * pthread_mutex_lock above.  No second thread can be started: EAGAIN, the
 * answer for "no resources for another thread".
 */
#define	DARWIN_EAGAIN	35
#define	DARWIN_ESRCH	3

int
pthread_mutex_init(void *m, const void *attr)
{

	(void)m;
	(void)attr;
	return (0);
}

int
pthread_mutex_destroy(void *m)
{

	(void)m;
	return (0);
}

int
pthread_mutex_trylock(void *m)
{

	(void)m;
	return (0);
}

int
pthread_mutexattr_init(void *attr)
{

	(void)attr;
	return (0);
}

int
pthread_mutexattr_destroy(void *attr)
{

	(void)attr;
	return (0);
}

int
pthread_mutexattr_settype(void *attr, int type)
{

	(void)attr;
	(void)type;
	return (0);
}

int
pthread_create(void *thread, const void *attr, void *(*fn)(void *),
    void *arg)
{

	(void)thread;
	(void)attr;
	(void)fn;
	(void)arg;
	return (DARWIN_EAGAIN);
}

int
pthread_join(void *thread, void **value)
{

	(void)thread;
	(void)value;
	return (DARWIN_ESRCH);		/* none was ever started */
}

/*
 * What is the thread's own, and real: its identity and its keyed data,
 * both in the block behind %gs (tsd.h).  pthread_self() is that block's
 * address, slot 0, as on Darwin.
 *
 * A key is a slot number, so compiled code that reaches a key's value
 * inline, as Apple's headers let it, finds what pthread_setspecific stored.
 * A destructor is kept but has no occasion to run: it runs when a thread
 * ends while its process goes on, and the one thread here ends with it.
 */
#define	TSD_NKEYS	(TSD_SLOTS - TSD_KEY_FIRST)

static unsigned char	tsd_key_used[TSD_NKEYS];
static void		(*tsd_key_dtor[TSD_NKEYS])(void *);

void *
pthread_self(void)
{

	return ((void *)tsd_get(TSD_SELF));
}

int
pthread_equal(void *a, void *b)
{

	return (a == b);
}

int
pthread_key_create(unsigned long *key, void (*dtor)(void *))
{
	unsigned int	i;

	for (i = 0; i < TSD_NKEYS; i++) {
		if (tsd_key_used[i])
			continue;
		tsd_key_used[i] = 1;
		tsd_key_dtor[i] = dtor;
		tsd_set(TSD_KEY_FIRST + i, 0);
		*key = TSD_KEY_FIRST + i;
		return (0);
	}
	return (DARWIN_EAGAIN);
}

static int
tsd_key_ok(unsigned long key)
{

	return (key >= TSD_KEY_FIRST && key < TSD_SLOTS &&
	    tsd_key_used[key - TSD_KEY_FIRST]);
}

int
pthread_key_delete(unsigned long key)
{

	if (!tsd_key_ok(key))
		return (22);				/* EINVAL */
	tsd_key_used[key - TSD_KEY_FIRST] = 0;
	tsd_key_dtor[key - TSD_KEY_FIRST] = NULL;
	return (0);
}

int
pthread_setspecific(unsigned long key, const void *value)
{

	if (!tsd_key_ok(key))
		return (22);				/* EINVAL */
	tsd_set(key, (unsigned long)value);
	return (0);
}

void *
pthread_getspecific(unsigned long key)
{

	if (key >= TSD_SLOTS)
		return (NULL);
	return ((void *)tsd_get(key));
}

/*
 * The thunk the linker puts in every thread-local variable's descriptor.
 * dyld replaces it before the program runs (tlv_bind, user/dyld.c), so a
 * call that arrives here came from an image nobody bound.
 */
void
_tlv_bootstrap(void)
{

	write(2, "thread-local variable used before dyld bound it\n", 48);
	abort();
}

/* ---- files at an offset, and the volume under them ----------------------- */

long
pread(int fd, void *buf, size_t n, long off)
{

	return (bsd_call4_e(0x2000099, fd, (long)buf, (long)n, off));
}

long
pwrite(int fd, const void *buf, size_t n, long off)
{

	return (bsd_call4_e(0x200009A, fd, (long)buf, (long)n, off));
}

int	statfs_inode64(const char *path, void *buf) __asm__("_statfs$INODE64");
int	fstatfs_inode64(int fd, void *buf) __asm__("_fstatfs$INODE64");

int
statfs_inode64(const char *path, void *buf)
{

	return ((int)bsd_call_e(0x2000159, (long)path, (long)buf, 0));
}

int
fstatfs_inode64(int fd, void *buf)
{

	return ((int)bsd_call_e(0x200015A, fd, (long)buf, 0));
}

/*
 * What the volume cannot do yet, said so: no whole-file locks (flock), no
 * filesystem controls (fsctl), no symbolic links.  sqlite3 locks with
 * fcntl ranges, or with a lock directory, not flock.
 */
int
flock(int fd, int op)
{

	(void)fd;
	(void)op;
	g_errno = DARWIN_ENOTSUP;
	return (-1);
}

int
fsctl(const char *path, unsigned long request, void *data,
    unsigned int options)
{

	(void)path;
	(void)request;
	(void)data;
	(void)options;
	g_errno = DARWIN_ENOTSUP;
	return (-1);
}

int
symlink(const char *target, const char *path)
{

	(void)target;
	(void)path;
	g_errno = DARWIN_ENOTSUP;
	return (-1);
}

int
utimes(const char *path, const void *times)
{

	return ((int)bsd_call_e(0x200008A, (long)path, (long)times, 0));
}

int
futimes(int fd, const void *times)
{

	return ((int)bsd_call_e(0x200008B, fd, (long)times, 0));
}

void
clearerr(FILE *fp)
{

	if (fp == NULL)
		return;
	fp->eof = 0;
	fp->aflags &= ~APPLE_SEOF;
}

void
rewind(FILE *fp)
{

	(void)fseek(fp, 0, 0);			/* SEEK_SET */
	clearerr(fp);
}

/* ---- processes: popen, system, sleeping ---------------------------------- */

/*
 * popen(3) and system(3) run `/bin/sh -c cmd`, as POSIX has them, over
 * fork and execve (the kernel gives a Darwin task dash for sh).  popen
 * keeps each stream's child for pclose to reap.  system does not ignore
 * SIGINT and SIGQUIT while it waits.
 */
#define	POPEN_MAX	8

static struct {
	FILE	*pp_fp;
	int	 pp_pid;
} popen_tab[POPEN_MAX];

static int
sh_c_wait(int pid)
{
	int	status;

	while (waitpid(pid, &status, 0) < 0) {
		if (g_errno != 4)		/* EINTR */
			return (-1);
	}
	return (status);
}

FILE *
popen(const char *cmd, const char *mode)
{
	char	*argv[4];
	FILE	*fp;
	int	 fds[2];
	int	 i;
	int	 pid;
	int	 rd;

	if (cmd == NULL || mode == NULL ||
	    (mode[0] != 'r' && mode[0] != 'w')) {
		g_errno = 22;			/* EINVAL */
		return (NULL);
	}
	for (i = 0; i < POPEN_MAX && popen_tab[i].pp_fp != NULL; i++)
		continue;
	if (i == POPEN_MAX) {
		g_errno = 24;			/* EMFILE */
		return (NULL);
	}
	if (pipe(fds) != 0)
		return (NULL);
	rd = mode[0] == 'r';
	pid = fork();
	if (pid < 0) {
		(void)close(fds[0]);
		(void)close(fds[1]);
		return (NULL);
	}
	if (pid == 0) {
		/* The child's end of the pipe is its stdout, or its stdin. */
		(void)dup2(rd ? fds[1] : fds[0], rd ? 1 : 0);
		(void)close(fds[0]);
		(void)close(fds[1]);
		argv[0] = "sh";
		argv[1] = "-c";
		argv[2] = (char *)cmd;
		argv[3] = NULL;
		(void)execve("/bin/sh", argv, environ);
		_exit(127);
	}
	(void)close(rd ? fds[1] : fds[0]);
	fp = fdopen_extsn(rd ? fds[0] : fds[1], rd ? "r" : "w");
	if (fp == NULL) {
		(void)close(rd ? fds[0] : fds[1]);
		(void)sh_c_wait(pid);
		return (NULL);
	}
	popen_tab[i].pp_fp  = fp;
	popen_tab[i].pp_pid = pid;
	return (fp);
}

int
pclose(FILE *fp)
{
	int	i;
	int	pid;

	for (i = 0; i < POPEN_MAX; i++) {
		if (fp != NULL && popen_tab[i].pp_fp == fp)
			break;
	}
	if (i == POPEN_MAX) {
		g_errno = 10;			/* ECHILD */
		return (-1);
	}
	pid = popen_tab[i].pp_pid;
	popen_tab[i].pp_fp = NULL;
	(void)fclose(fp);
	return (sh_c_wait(pid));
}

int
system(const char *cmd)
{
	char	*argv[4];
	int	 pid;

	if (cmd == NULL)
		return (1);			/* there is a shell */
	pid = fork();
	if (pid < 0)
		return (-1);
	if (pid == 0) {
		argv[0] = "sh";
		argv[1] = "-c";
		argv[2] = (char *)cmd;
		argv[3] = NULL;
		(void)execve("/bin/sh", argv, environ);
		_exit(127);
	}
	return (sh_c_wait(pid));
}

struct s9_timespec_ns {
	long	tv_sec;
	long	tv_nsec;
};

/*
 * nanosleep(2) as a select with no descriptors, rounded up to the
 * microsecond.  Interrupted, it reports the whole request as remaining:
 * the kernel does not say how much of the wait was spent.
 */
int
nanosleep(const struct s9_timespec_ns *req, struct s9_timespec_ns *rem)
{
	struct s9_timeval	tv;

	if (req == NULL || req->tv_sec < 0 || req->tv_nsec < 0 ||
	    req->tv_nsec >= 1000000000L) {
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	tv.tv_sec  = req->tv_sec;
	tv.tv_usec = (int)((req->tv_nsec + 999) / 1000);
	tv.tv_pad  = 0;
	if (tv.tv_usec == 1000000) {
		tv.tv_sec++;
		tv.tv_usec = 0;
	}
	if (select(0, NULL, NULL, NULL, &tv) < 0) {
		if (rem != NULL)
			*rem = *req;
		return (-1);
	}
	return (0);
}

/* The kernel keeps the two times; the other fourteen fields read zero. */
int
getrusage(int who, void *usage)
{

	return ((int)bsd_call_e(0x2000075, who, (long)usage, 0));
}

/* ---- random numbers, and the machine ------------------------------------- */

/*
 * random(3): xorshift64*, 31 bits a call.  Not the BSD additive
 * generator, so a seeded sequence differs from Apple's.
 */
static uint64_t	random_state = 0x2545F4914F6CDD1DULL;

long
random(void)
{
	uint64_t	x;

	x = random_state;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	random_state = x;
	return ((long)((x * 0x2545F4914F6CDD1DULL) >> 33));
}

/*
 * getentropy(2): up to 256 bytes from the kernel's generator, which
 * never blocks.
 */
int
getentropy(void *buf, size_t n)
{

	return ((int)bsd_call_e(0x20001F4, (long)buf, (long)n, 0));
}

/* Seeded from the kernel's generator, as Apple's from /dev/random. */
void
srandomdev(void)
{

	(void)getentropy(&random_state, sizeof(random_state));
	if (random_state == 0)
		random_state = 1;
}

/*
 * arc4random(3): straight from the kernel, one call a request.  Apple's
 * keeps a ChaCha20 state in the process; this has no state to reseed
 * after a fork, and costs a syscall.
 */
void
arc4random_buf(void *buf, size_t n)
{
	uint8_t	*p;
	size_t	 take;

	for (p = buf; n > 0; p += take, n -= take) {
		take = n < 256 ? n : 256;
		(void)getentropy(p, take);
	}
}

uint32_t
arc4random(void)
{
	uint32_t	v;

	arc4random_buf(&v, sizeof(v));
	return (v);
}

/* Uniform below `bound`: draws under 2**32 % bound would favour some. */
uint32_t
arc4random_uniform(uint32_t bound)
{
	uint32_t	min;
	uint32_t	v;

	if (bound < 2)
		return (0);
	min = (uint32_t)-bound % bound;
	do
		v = arc4random();
	while (v < min);
	return (v % bound);
}

/* No host UUID is kept. */
int
gethostuuid(unsigned char *uuid, const void *wait)
{

	(void)uuid;
	(void)wait;
	g_errno = DARWIN_ENOTSUP;
	return (-1);
}

/*
 * Mach from a Darwin task: the host service's HOST_OP_INFO, asked the way
 * Apple's host_info() asks -- a send right from host_self_trap, a reply
 * port from mach_reply_port, one combined send and receive.  Both ports
 * are kept for the next call.  The reply is mach/host.h's
 * svc_host_info_reply.
 */
#define	MACH_TRAP_reply_port	0x100001AL
#define	MACH_TRAP_host_self	0x100001DL
#define	MACH_TRAP_msg		0x100001FL
#define	MACH_SEND_MSG		0x00000001
#define	MACH_RCV_MSG		0x00000002
#define	MACH_RCV_TIMEOUT	0x00000100
#define	MACH_MSG_TYPE_COPY_SEND	19
#define	HOST_OP_INFO		2

struct s9_mach_header {
	uint32_t	msgh_bits;
	uint32_t	msgh_size;
	uint32_t	msgh_remote_port;
	uint32_t	msgh_local_port;
	uint32_t	msgh_voucher_port;
	int32_t		msgh_id;
};

struct s9_host_info {
	uint32_t	hi_max_cpus;
	uint32_t	hi_avail_cpus;
	uint64_t	hi_memory_size;
	uint32_t	hi_cpu_type;
	uint32_t	hi_cpu_subtype;
	uint64_t	hi_memory_free;
};

/* A class-1 Mach trap: the result in %rax, no carry convention. */
static long
mach_trap6(long nr, long a, long b, long c, long d, long e, long f)
{
	register long	r10 __asm__("r10");
	register long	r8  __asm__("r8");
	register long	r9  __asm__("r9");
	long		ret;

	r10 = d;
	r8  = e;
	r9  = f;
	__asm__ __volatile__("syscall"
	    : "=a"(ret)
	    : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
	    : "rcx", "r11", "memory");
	return (ret);
}

static int
host_info_ask(struct s9_host_info *out)
{
	static uint32_t	host;
	static uint32_t	reply;
	struct {
		struct s9_mach_header	h;
		struct s9_host_info	body;
		uint32_t		trailer[2];	/* mach_msg_trailer_t */
	} m;
	long	kr;

	if (host == 0)
		host = (uint32_t)mach_trap6(MACH_TRAP_host_self, 0, 0, 0, 0,
		    0, 0);
	if (reply == 0)
		reply = (uint32_t)mach_trap6(MACH_TRAP_reply_port, 0, 0, 0,
		    0, 0, 0);
	if (host == 0 || reply == 0)
		return (-1);

	memset(&m, 0, sizeof(m));
	m.h.msgh_bits        = MACH_MSG_TYPE_COPY_SEND;
	m.h.msgh_size        = sizeof(m.h);
	m.h.msgh_remote_port = host;
	m.h.msgh_local_port  = reply;
	m.h.msgh_id          = HOST_OP_INFO;
	kr = mach_trap6(MACH_TRAP_msg, (long)&m,
	    MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, sizeof(m.h),
	    sizeof(m), reply, 1000);
	if (kr != 0 || m.h.msgh_size < sizeof(m.h) + sizeof(m.body))
		return (-1);
	*out = m.body;
	return (0);
}

static int
sysctl_out(void *oldp, size_t *oldlenp, const void *val, size_t len)
{

	if (oldlenp == NULL) {
		g_errno = 22;			/* EINVAL */
		return (-1);
	}
	if (oldp != NULL) {
		if (*oldlenp < len) {
			g_errno = 12;		/* ENOMEM */
			return (-1);
		}
		memcpy(oldp, val, len);
	}
	*oldlenp = len;
	return (0);
}

/*
 * sysctlbyname(3) for the names asked of it: the CPU counts and RAM size,
 * from the host service.  hw.ncpu is the processors the firmware listed,
 * the active/logical/physical counts those running.  Other names are
 * ENOENT; nothing can be set.
 */
int
sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp,
    size_t newlen)
{
	struct s9_host_info	hi;
	uint64_t		q;
	int			v;

	if (newp != NULL || newlen != 0) {
		g_errno = 1;			/* EPERM */
		return (-1);
	}
	if (name == NULL || strncmp(name, "hw.", 3) != 0) {
		g_errno = 2;			/* ENOENT */
		return (-1);
	}
	if (host_info_ask(&hi) != 0) {
		g_errno = 5;			/* EIO */
		return (-1);
	}
	if (strcmp(name, "hw.ncpu") == 0 ||
	    strcmp(name, "hw.logicalcpu_max") == 0 ||
	    strcmp(name, "hw.physicalcpu_max") == 0) {
		v = (int)hi.hi_max_cpus;
		return (sysctl_out(oldp, oldlenp, &v, sizeof(v)));
	}
	if (strcmp(name, "hw.activecpu") == 0 ||
	    strcmp(name, "hw.logicalcpu") == 0 ||
	    strcmp(name, "hw.physicalcpu") == 0) {
		v = (int)hi.hi_avail_cpus;
		return (sysctl_out(oldp, oldlenp, &v, sizeof(v)));
	}
	if (strcmp(name, "hw.memsize") == 0) {
		q = hi.hi_memory_size;
		return (sysctl_out(oldp, oldlenp, &q, sizeof(q)));
	}
	g_errno = 2;				/* ENOENT */
	return (-1);
}
