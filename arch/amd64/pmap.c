/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "cpufeature.h"
#include "cpufunc.h"
#include "cpuset.h"
#include "gdt.h"
#include "intr.h"
#include "kmem.h"
#include "kprintf.h"
#include "kstack.h"
#include "lapic.h"
#include "panic.h"
#include "pmap.h"
#include "pmm.h"
#include "sched.h"
#include "specialreg.h"
#include "spinlock.h"
#include "trap.h"
#include "tsc.h"

/*
 * x86_64 page-table entry bits.
 *	PTE_P	present
 *	PTE_RW	writable
 *	PTE_US	user accessible (kernel mappings clear this)
 *	PTE_PWT	page write-through
 *	PTE_PCD	page cache disable
 *	PTE_A	accessed (set by CPU)
 *	PTE_D	dirty (set by CPU)
 *	PTE_PS	page-size: 1 == 1 GiB / 2 MiB leaf, 0 == link to next level
 *	PTE_G	global (TLB survives CR3 reload if CR4.PGE set)
 *	PTE_NX	bit 63, no-execute (requires EFER.NXE)
 *
 * The 40-bit PFN sits in bits 12..51 on current CPUs.  We mask with
 * PTE_PA_MASK any time we want the physical address out of an entry.
 */
#define	PTE_P			((uint64_t)1 << 0)
#define	PTE_RW			((uint64_t)1 << 1)
#define	PTE_US			((uint64_t)1 << 2)
#define	PTE_PWT			((uint64_t)1 << 3)
#define	PTE_PCD			((uint64_t)1 << 4)
#define	PTE_A			((uint64_t)1 << 5)
#define	PTE_D			((uint64_t)1 << 6)
#define	PTE_PS			((uint64_t)1 << 7)
#define	PTE_G			((uint64_t)1 << 8)
#define	PTE_NX			((uint64_t)1 << 63)

#define	PTE_PA_MASK		((uint64_t)0x000FFFFFFFFFF000)
#define	PDE_2M_PA_MASK		((uint64_t)0x000FFFFFFFE00000)

/* What a 4 KiB leaf split out of a 2 MiB one keeps. */
#define	PTE_SPLIT_KEEP		(PTE_P | PTE_RW | PTE_US | PTE_PWT | PTE_PCD | \
				 PTE_G | PTE_NX)

#define	SIZE_2M			((uint64_t)1 << 21)

/*
 * Per-pmap state.  Lock key:
 *	(c) const after pmap_create / pmap_bootstrap
 *	(p) protected by pm_lock
 *	(a) atomic
 *
 * The kernel pmap is the singleton initialised by pmap_bootstrap from
 * the live CR3; user pmaps come from pmap_create, which says what they
 * share with it.
 *
 * pm_active is the set of CPUs with this pmap in CR3: the ones a change to
 * it is told to.  The kernel pmap's is not kept: its mappings are global
 * and every online CPU holds them.  pm_pcid is what each CPU last called
 * this pmap, for the CPUs that are not in the set (see PCIDs below).
 */
struct pmap_pcid {
	uint32_t	 pc_pcid;		/* (o) the name that CPU gave */
	uint32_t	 pc_gen;		/* (a) and when; 0: none good */
};
/* (o): written and read by the CPU the slot belongs to. */

struct pmap {
	struct spinlock	 pm_lock;
	uint64_t	*pm_pml4;		/* (c) PML4 VA       */
	uint64_t	 pm_pml4_pa;		/* (c) PML4 PA == CR3 */
	uint64_t	 pm_leafs;		/* (p) live 4 KiB leaves     */
	uint64_t	 pm_intermediates;	/* (p) intermediate tables   */
	bool		 pm_is_kernel;		/* (c) skip teardown        */
	cpuset_t	 pm_active;		/* (a) CPUs with it loaded  */
	struct pmap_pcid pm_pcid[MAXCPU];
};

static struct pmap	 kernel_pmap_store = {
	.pm_lock      = SPINLOCK_INIT("kpmap"),
	.pm_is_kernel = true,
};

struct pmap		*kernel_pmap = &kernel_pmap_store;

/*
 * TLB shootdown.  invlpg empties only the executing CPU's TLB; every other
 * CPU caches the same page tables and may go on using a removed or changed
 * translation, with no fault and no time bound -- a store landing in a page
 * that now belongs to someone else.  There is no remote invalidate, so the
 * other CPUs have to be asked to do it themselves.
 *
 * Who is asked: for the kernel pmap, every online CPU; for a task's, the
 * CPUs in its active set.  The set is read after the page tables are
 * written, with a full fence between, and pmap_activate adds a CPU before
 * loading CR3: a CPU the read misses walks the new tables.  A task running
 * on one CPU -- nearly all of them -- costs no message at all.
 *
 * What they are asked: up to PMAP_BATCH_VAS pages, or everything.  A batch
 * (pmap_batch_*) collects a range's pages so that it goes as one request.
 *
 * Asking by interrupt alone deadlocks, because every spinlock here disables
 * interrupts: CPU A holds a pmap's lock and waits for B's acknowledgement
 * while B spins for that lock with interrupts off.  So a request is
 * published as a serial number (tlb_gen), and every loop that spins with
 * interrupts off calls pmap_tlb_poll -- kern/spinlock.c's acquire above all.
 * The IPI only speeds up CPUs that are not spinning.  A CPU may see one
 * request twice, once each way, so it acknowledges by storing the number,
 * which is idempotent, not by decrementing a counter.
 *
 * One request at a time, under tlb_lock.  A CPU that is not a target still
 * stores the number; reading a later request's fields by mistake (its
 * sender may publish while this one looks) costs at most a spare flush.
 */
#define	TLB_WAIT_US		100000	/* absent, not merely slow          */
#define	TLB_LATE_MAX_LINES	8	/* say so, but do not flood         */

struct tlb_req {
	cpuset_t	tr_targets;		/* who must answer           */
	unsigned int	tr_nva;			/* pages, unless tr_all      */
	bool		tr_all;			/* the whole TLB             */
	bool		tr_global;		/* kernel entries, G set     */
	uint64_t	tr_va[PMAP_BATCH_VAS];
};

static struct spinlock	 tlb_lock = SPINLOCK_INIT("tlb-shootdown");
static volatile uint64_t tlb_gen;	/* (tlb_lock) request serial number */
static struct tlb_req	 tlb_req;	/* (tlb_lock) the one out now       */
static uint64_t		 tlb_requests;	/* (tlb_lock) shootdowns sent       */
static uint64_t		 tlb_ipis;	/* (tlb_lock) messages that left    */
static uint64_t		 tlb_pages;	/* (tlb_lock) pages they named      */
static uint64_t		 tlb_alls;	/* (tlb_lock) whole-TLB requests    */
static uint64_t		 tlb_wait_us;	/* (tlb_lock) total spent waiting   */
static uint64_t		 tlb_wait_max_us; /* (tlb_lock) the worst one       */
static uint64_t		 tlb_late;	/* (tlb_lock) never acknowledged    */
static uint64_t		 tlb_late_lines;/* (tlb_lock) ...of them, printed   */
static uint64_t		 tlb_local;	/* (a) told nobody: no one else had it */
static uint64_t		 tlb_by_ipi;	/* (a) answered by the interrupt    */
static uint64_t		 tlb_by_poll;	/* (a) answered from a spin loop    */

/*
 * PCIDs.  Without them a CR3 load drops every translation that is not
 * global, so a task that is switched away from and back to finds its TLB
 * empty each time, a kernel thread in between included.  With CR4.PCIDE the
 * TLB tags each entry with the twelve-bit name in CR3's low bits, and a
 * load can keep what the incoming name already has.
 *
 * Names are per CPU.  Each CPU hands out 1..4095 in order -- 0 is the
 * kernel pmap's, which has only global entries -- and a pmap remembers, per
 * CPU, the name it got there and in which generation (pm_pcid).  A CPU out
 * of names starts again at 1 in a new generation, which voids every name it
 * gave before.  A name is loaded flushing the first time, so whatever its
 * last holder left under it goes then; nothing is ever flushed for a pmap
 * that is destroyed.
 *
 * Keeping entries is safe because they are forgotten in time.  A change to
 * a pmap is told to the CPUs that have it loaded (the shootdown above).  A
 * CPU that has it cached under a name but not loaded is not told: its
 * generation for that pmap is zeroed instead (pcid_forget), no generation
 * being zero, and its next activation takes a fresh name.  The order is the
 * active set's: the changer zeroes, fences, and reads the set; an
 * activating CPU joins the set and then reads its generation.  One of the
 * two sees the other.
 */
#define	PMAP_USE_PCID		1	/* 0: as on a CPU without them */
#define	PMAP_PCID_KERNEL	0
#define	PMAP_PCID_FIRST		1
#define	PMAP_PCID_LAST		4095

static bool		 pcid_on;	/* (c) after pmap_bootstrap         */

/* Device window (pmap.h): a bump allocator; mappings are never undone. */
static struct spinlock	 dev_lock = SPINLOCK_INIT("pmap-dev");
static uint64_t		 dev_next = PMAP_DEV_BASE;	/* (dev_lock)  */

/* The image's bounds (linker.ld); the direct map makes them physical too. */
extern char	__kernel_start[];
extern char	__text_start[];
extern char	__rodata_start[];
extern char	__data_start[];
extern char	__kernel_end[];

extern char	boot_stack_guard[];
KSTACK_GUARD(kg_boot_stack, boot_stack_guard, 1, 0, "the boot stack");

/* What pmap_bootstrap did to the image, for pmap_stats and the selftest. */
static unsigned int	kimage_guards;		/* (c) */
static bool		kimage_protected;	/* (c) */

static uint64_t	*table_va(uint64_t pte);
static uint64_t	 pmap_cr3(struct pmap *pm, struct cpu *cp);
static void	 pcid_forget(struct pmap *pm, const struct cpu *me);
static bool	 pmap_tlb_apply(void);
static void	 tlb_flush_local(const uint64_t *va, unsigned int n, bool all,
		    bool global);
static void	 tlb_invalidate(struct pmap *pm, const uint64_t *va,
		    unsigned int n, bool all);
static void	 pmap_tlb_ipi(struct trapframe *tf);
static uint64_t	*ensure_table(struct pmap *pm, uint64_t *parent, size_t idx,
		    bool user, bool *promoted);
static uint64_t	 leaf_flags(const struct pmap *pm, uint32_t prot);
static bool	 pmap_enter_locked(struct pmap *pm, uint64_t va, uint64_t pa,
		    uint32_t flags, uint64_t *oldp);
static uint64_t	 pmap_remove_locked(struct pmap *pm, uint64_t va);
static uint64_t	 pmap_extract_locked(struct pmap *pm, uint64_t va);
static uint64_t	*direct_pd(void);
static uint64_t	*direct_pte(uint64_t va, bool split);
static bool	 direct_split(uint64_t *pd, size_t idx);
static void	 pmap_protect_kernel(void);
static void	 pmap_batch_note(struct pmap_batch *b, uint64_t va);

static inline size_t
pml4_idx(uint64_t va)
{

	return ((va >> 39) & 0x1FF);
}

static inline size_t
pdpt_idx(uint64_t va)
{

	return ((va >> 30) & 0x1FF);
}

static inline size_t
pd_idx(uint64_t va)
{

	return ((va >> 21) & 0x1FF);
}

static inline size_t
pt_idx(uint64_t va)
{

	return ((va >> 12) & 0x1FF);
}

void
pmap_bootstrap(void)
{
	unsigned int	i;

	kernel_pmap->pm_pml4_pa = rcr3() & PTE_PA_MASK;
	kernel_pmap->pm_pml4    =
	    (uint64_t *)pmm_kva_from_pa(kernel_pmap->pm_pml4_pa);
	kernel_pmap->pm_intermediates = 0;
	kernel_pmap->pm_leafs         = 0;
	for (i = 0; i < MAXCPU; i++) {
		cpus[i].cp_pmap      = kernel_pmap;
		cpus[i].cp_pcid_gen  = 1;
		cpus[i].cp_pcid_next = PMAP_PCID_FIRST;
	}

	/*
	 * boot.S sets CR0.WP.  With it clear, read-only binds ring 3 only and
	 * a kernel store through a read-only mapping succeeds silently, so
	 * assert it rather than trust the assembly.
	 */
	KASSERT((rcr0() & CR0_WP) != 0,
	    "pmap_bootstrap: CR0.WP is clear -- ring 0 ignores read-only");

	/*
	 * The upper-half slots every task shares, now, before pmap_create
	 * first copies PML4[1..511]: an entry made later would be missing from
	 * every task created before it.
	 */
	if (ensure_table(kernel_pmap, kernel_pmap->pm_pml4,
	    pml4_idx(PMAP_DEV_BASE), false, NULL) == NULL)
		panic("pmap_bootstrap: no page for the device window");
	if (ensure_table(kernel_pmap, kernel_pmap->pm_pml4,
	    pml4_idx(PMAP_KSTACK_BASE), false, NULL) == NULL)
		panic("pmap_bootstrap: no page for the kernel stacks");

	pmap_protect_kernel();

	/*
	 * PCID 0 with nothing kept is right only for a pmap whose every entry
	 * is global, so no PGE, no PCIDs.
	 */
	pcid_on = PMAP_USE_PCID && cpu_has(CPUFEAT_PCID) &&
	    cpu_has(CPUFEAT_PGE);
	pmap_init_cpu();
	pmap_tlb_init();

	kprintf("pmap: kernel CR3 = 0x%llx (PML4 at %p), CR0.WP on\n",
	    (unsigned long long)kernel_pmap->pm_pml4_pa,
	    (void *)kernel_pmap->pm_pml4);
	if (pcid_on)
		kprintf("pmap: pcid on -- a task keeps its TLB entries across "
		    "a switch, %u names a cpu\n", (unsigned int)PMAP_PCID_LAST);
	else
		kprintf("pmap: no pcid%s -- a switch between tasks empties "
		    "the TLB\n", cpu_has(CPUFEAT_PCID) ? " in use" :
		    " on this CPU");
}

/*
 * After the image is protected and the stale entries are gone (the CR3
 * reload that ends pmap_protect_kernel), or, on an AP, from the kernel
 * pmap as the trampoline loaded it: CR4.PCIDE may be set only while CR3's
 * low twelve bits are zero.
 */
void
pmap_init_cpu(void)
{
	uint64_t	cr4;

	cr4 = rcr4();
	if (cpu_has(CPUFEAT_PGE))
		cr4 |= CR4_PGE;
	if (pcid_on)
		cr4 |= CR4_PCIDE;
	load_cr4(cr4);
}

/*
 * pmap_create: build a fresh per-task PML4.
 *
 *	new_pml4[1..511]	= kernel_pmap->pm_pml4[1..511] (shared)
 *	new_pml4[0]		= pa(new_pdpt0) | P|RW|US
 *	new_pdpt0[0..511]	= kernel PDPT-0 (boot identity map in slot 0,
 *				  kernel MMIO such as the LAPIC in slot 3)
 *
 * Sharing PML4 entries 1..511 shares the next-level pages, so a kernel
 * mapping added there later shows up in every task.  PDPT-0 is private
 * because user VA lives under it (USER_CODE_VA = 1 GiB, PDPT slot 1); the
 * kernel's entries are copied into it so kernel code can still reach them
 * with this pmap loaded.
 */
struct pmap *
pmap_create(void)
{
	struct pmap	*pm;
	uint64_t	 pml4_pa;
	uint64_t	 pdpt_pa;
	uint64_t	*new_pml4;
	uint64_t	*new_pdpt0;
	uint64_t	*kern_pdpt0;
	uint64_t	 e;
	size_t		 i;

	pm = kmalloc(sizeof(*pm));
	if (pm == NULL)
		return (NULL);

	pml4_pa = pmm_alloc_page();
	if (pml4_pa == PA_INVALID) {
		kfree(pm);
		return (NULL);
	}
	pdpt_pa = pmm_alloc_page();
	if (pdpt_pa == PA_INVALID) {
		pmm_free_page(pml4_pa);
		kfree(pm);
		return (NULL);
	}

	new_pml4  = (uint64_t *)pmm_kva_from_pa(pml4_pa);
	new_pdpt0 = (uint64_t *)pmm_kva_from_pa(pdpt_pa);
	for (i = 0; i < 512; i++) {
		new_pml4[i]  = 0;
		new_pdpt0[i] = 0;
	}

	/* Share kernel PML4 entries 1..511; entry 0 gets the private PDPT. */
	for (i = 1; i < 512; i++)
		new_pml4[i] = kernel_pmap->pm_pml4[i];

	e = kernel_pmap->pm_pml4[0];
	if ((e & PTE_P) == 0 || (e & PTE_PS) != 0) {
		pmm_free_page(pdpt_pa);
		pmm_free_page(pml4_pa);
		kfree(pm);
		return (NULL);
	}

	kern_pdpt0 = (uint64_t *)pmm_kva_from_pa(e & PTE_PA_MASK);
	/*
	 * All of the kernel PDPT-0, not just slot 0: the LAPIC mapping sits in
	 * slot 3.  User VA (1-2 GiB) is slot 1, which the kernel leaves empty.
	 */
	for (i = 0; i < 512; i++)
		new_pdpt0[i] = kern_pdpt0[i];

	/* US=1 so the ring-3 walk gets through; each leaf decides access. */
	new_pml4[0] = pdpt_pa | PTE_P | PTE_RW | PTE_US;

	spin_init(&pm->pm_lock, "pmap");
	pm->pm_pml4          = new_pml4;
	pm->pm_pml4_pa       = pml4_pa;
	pm->pm_leafs         = 0;
	pm->pm_intermediates = 1;	/* the PDPT we just allocated */
	pm->pm_is_kernel     = false;
	cpuset_zero(&pm->pm_active);
	for (i = 0; i < MAXCPU; i++) {
		pm->pm_pcid[i].pc_pcid = 0;
		pm->pm_pcid[i].pc_gen  = 0;
	}
	return (pm);
}

/*
 * Tear down a per-task pmap: free this task's PD/PT pages under the
 * private PDPT, then the PDPT and the PML4.  Destroying kernel_pmap panics.
 *
 * An entry the kernel's own PDPT-0 still names is the kernel's, whatever
 * its slot: pmap_create copied all of PDPT-0, so the copy names page
 * tables the kernel is still using (the LAPIC's, at 0xFEE00000, under
 * slot 3).  Freeing them would leave the kernel reaching the APIC through
 * recycled memory.
 *
 * No CPU may have it loaded: one that did could walk the freed tables.  A
 * task is destroyed with its last thread, long after that thread's CPU
 * switched to another pmap, so the active set is empty by then.
 */
void
pmap_destroy(struct pmap *pm)
{
	uint64_t	*pdpt;
	uint64_t	*pd;
	uint64_t	*kern_pdpt0;
	uint64_t	 pml4_e, pdpt_e, pd_e;
	uint64_t	 kern_pml4_e;
	uint64_t	 pdpt_pa;
	size_t		 i, j;

	if (pm == NULL)
		return;
	if (pm->pm_is_kernel)
		panic("pmap_destroy: attempt to destroy kernel_pmap");
	KASSERT(cpuset_empty(&pm->pm_active),
	    "pmap_destroy: a CPU still has this pmap loaded");

	kern_pdpt0  = NULL;
	kern_pml4_e = kernel_pmap->pm_pml4[0];
	if ((kern_pml4_e & PTE_P) != 0 && (kern_pml4_e & PTE_PS) == 0)
		kern_pdpt0 = (uint64_t *)
		    pmm_kva_from_pa(kern_pml4_e & PTE_PA_MASK);

	pml4_e = pm->pm_pml4[0];
	if ((pml4_e & PTE_P) != 0 && (pml4_e & PTE_PS) == 0) {
		pdpt_pa = pml4_e & PTE_PA_MASK;
		pdpt    = (uint64_t *)pmm_kva_from_pa(pdpt_pa);

		for (i = 0; i < 512; i++) {
			pdpt_e = pdpt[i];
			if ((pdpt_e & PTE_P) == 0 || (pdpt_e & PTE_PS) != 0)
				continue;
			/*
			 * Still the kernel's.  The whole entry is compared,
			 * so one the kernel has since replaced would be freed;
			 * safe only because kernel intermediate tables are
			 * never swapped out.
			 */
			if (kern_pdpt0 != NULL && kern_pdpt0[i] == pdpt_e)
				continue;
			pd = (uint64_t *)pmm_kva_from_pa(pdpt_e & PTE_PA_MASK);
			for (j = 0; j < 512; j++) {
				pd_e = pd[j];
				if ((pd_e & PTE_P) == 0 ||
				    (pd_e & PTE_PS) != 0)
					continue;
				/* Leaf PT page. */
				pmm_free_page(pd_e & PTE_PA_MASK);
			}
			pmm_free_page(pdpt_e & PTE_PA_MASK);
		}
		pmm_free_page(pdpt_pa);
	}

	pmm_free_page(pm->pm_pml4_pa);
	kfree(pm);
}

/*
 * The one-page forms: the invalidation, if the change needs one, happens
 * before the call returns, still under pm_lock.
 */
bool
pmap_enter(struct pmap *pm, uint64_t va, uint64_t pa, uint32_t flags)
{
	uint64_t	old;
	bool		ok;

	if (pm == NULL)
		return (false);

	spin_lock(&pm->pm_lock);
	ok = pmap_enter_locked(pm, va, pa, flags, &old);
	if (ok && old != 0)
		tlb_invalidate(pm, &va, 1, false);
	spin_unlock(&pm->pm_lock);

	return (ok);
}

bool
pmap_remove(struct pmap *pm, uint64_t va)
{
	uint64_t	old;

	if (pm == NULL)
		return (false);

	spin_lock(&pm->pm_lock);
	old = pmap_remove_locked(pm, va);
	if (old != 0)
		tlb_invalidate(pm, &va, 1, false);
	spin_unlock(&pm->pm_lock);

	return (old != 0);
}

uint64_t
pmap_extract(struct pmap *pm, uint64_t va)
{
	uint64_t	pa;

	if (pm == NULL)
		return (PA_INVALID);

	spin_lock(&pm->pm_lock);
	pa = pmap_extract_locked(pm, va);
	spin_unlock(&pm->pm_lock);

	return (pa);
}

/*
 * What CR3 takes to load `pm' here: its PML4 and, with PCIDs, its name on
 * this CPU and whether to keep that name's entries.  `pm' is already in its
 * active set, which is what lets the generation read below be trusted.
 */
static uint64_t
pmap_cr3(struct pmap *pm, struct cpu *cp)
{
	struct pmap_pcid	*pc;

	if (!pcid_on)
		return (pm->pm_pml4_pa);
	if (pm->pm_is_kernel)
		return (pm->pm_pml4_pa | PMAP_PCID_KERNEL | CR3_NOFLUSH);

	pc = &pm->pm_pcid[cp->cp_id];
	if (__atomic_load_n(&pc->pc_gen, __ATOMIC_ACQUIRE) == cp->cp_pcid_gen) {
		cp->cp_pcid_kept++;
		return (pm->pm_pml4_pa | pc->pc_pcid | CR3_NOFLUSH);
	}

	if (cp->cp_pcid_next > PMAP_PCID_LAST) {
		cp->cp_pcid_gen++;
		cp->cp_pcid_next = PMAP_PCID_FIRST;
	}
	pc->pc_pcid = cp->cp_pcid_next++;
	__atomic_store_n(&pc->pc_gen, cp->cp_pcid_gen, __ATOMIC_RELEASE);
	cp->cp_pcid_fresh++;
	return (pm->pm_pml4_pa | pc->pc_pcid);
}

/*
 * `pm' changed.  Every CPU that may hold some of it under a name without
 * having it loaded must not return to that name; a CPU with it loaded is
 * told by the shootdown, and loses its name too, which costs it one flush
 * the next time and spares telling the two kinds apart.  This CPU keeps its
 * own where it has `pm' loaded and has just flushed.
 *
 * Before the fence in tlb_invalidate; see PCIDs above.
 */
static void
pcid_forget(struct pmap *pm, const struct cpu *me)
{
	unsigned int	present;
	unsigned int	i;

	present = cpu_present_count();
	for (i = 0; i < present; i++) {
		if (&cpus[i] == me && me->cp_pmap == pm)
			continue;
		__atomic_store_n(&pm->pm_pcid[i].pc_gen, 0, __ATOMIC_RELAXED);
	}
}

/*
 * The set before the load, the load before the clear.  Set first: a
 * shootdown that reads the set without this CPU wrote its tables before
 * the read, so before the CR3 load below, which then walks them.  Clear
 * last: until CR3 changes this CPU can still use the old pmap's entries.
 */
void
pmap_activate(struct pmap *pm)
{
	struct cpu	*cp;
	struct pmap	*old;
	unsigned int	 me;

	if (pm == NULL)
		return;
	KASSERT((read_rflags() & RFLAGS_IF) == 0,
	    "pmap_activate: interrupts on -- the CPU could change under it");

	cp  = curcpu();
	old = cp->cp_pmap != NULL ? cp->cp_pmap : kernel_pmap;
	if (old == pm)
		return;
	me = cp->cp_id;

	if (!pm->pm_is_kernel)
		cpuset_atomic_set(&pm->pm_active, me);
	load_cr3(pmap_cr3(pm, cp));
	cp->cp_pmap = pm;
	if (!old->pm_is_kernel)
		cpuset_atomic_clr(&old->pm_active, me);
}

uint64_t
pmap_kernel_root_pa(void)
{

	return (kernel_pmap->pm_pml4_pa);
}

bool
pmap_kenter(uint64_t va, uint64_t pa, uint32_t flags)
{

	return (pmap_enter(kernel_pmap, va, pa, flags));
}

bool
pmap_kremove(uint64_t va)
{

	return (pmap_remove(kernel_pmap, va));
}

volatile void *
pmap_mapdev(uint64_t pa, size_t len)
{
	uint64_t	base;
	uint64_t	first;
	uint64_t	npages;
	uint64_t	off;
	uint64_t	i;

	if (len == 0)
		return (NULL);
	first  = pa & ~(uint64_t)PAGE_MASK;
	off    = pa - first;
	npages = (off + len + PAGE_MASK) >> 12;

	/*
	 * The range is taken before it is filled and never given back, so a
	 * failure part-way leaves a hole in the window and nothing else.
	 */
	spin_lock(&dev_lock);
	if (npages > (PMAP_DEV_BASE + PMAP_DEV_SIZE - dev_next) >> 12) {
		spin_unlock(&dev_lock);
		return (NULL);
	}
	base = dev_next;
	dev_next += npages << 12;
	spin_unlock(&dev_lock);

	for (i = 0; i < npages; i++) {
		if (!pmap_kenter(base + (i << 12), first + (i << 12),
		    VM_PROT_READ | VM_PROT_WRITE | PMAP_NOCACHE))
			return (NULL);
	}
	return ((volatile void *)(uintptr_t)(base + off));
}

uint64_t
pmap_kextract(uint64_t va)
{

	return (pmap_extract(kernel_pmap, va));
}

/* ---- the direct map's protection --------------------------------------- */

bool
pmap_kprotect(uint64_t va, uint64_t len, uint32_t prot)
{
	struct pmap_batch	 b;
	uint64_t		*pte;
	uint64_t		 end;
	uint64_t		 v;
	bool			 ok;

	end = (va + len + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	va &= ~(uint64_t)PAGE_MASK;
	if (end <= va || end > PMM_HARD_CAP_BYTES)
		return (false);

	ok = true;
	pmap_batch_init(&b, kernel_pmap);
	spin_lock(&kernel_pmap->pm_lock);
	for (v = va; v < end; v += PAGE_SIZE) {
		/*
		 * A split changes the page size under every CPU; the batch
		 * then has to forget the whole TLB, not just these pages.
		 */
		if ((direct_pd()[pd_idx(v)] & PTE_PS) != 0)
			b.pb_all = true;
		pte = direct_pte(v, true);
		if (pte == NULL) {
			ok = false;
			break;
		}
		*pte = prot == 0 ? 0 : v | leaf_flags(kernel_pmap, prot);
		pmap_batch_note(&b, v);
	}
	spin_unlock(&kernel_pmap->pm_lock);
	pmap_batch_finish(&b);
	return (ok);
}

uint32_t
pmap_kprot(uint64_t va)
{
	uint64_t	*pd;
	uint64_t	*pt;
	uint64_t	 e;
	uint32_t	 prot;

	if (va >= PMM_HARD_CAP_BYTES)
		return (0);
	pd = direct_pd();
	if (pd == NULL)
		return (0);
	e = pd[pd_idx(va)];
	if ((e & PTE_P) != 0 && (e & PTE_PS) == 0) {
		pt = table_va(e);
		e  = pt[pt_idx(va)];
	}
	if ((e & PTE_P) == 0)
		return (0);
	prot = VM_PROT_READ;
	if ((e & PTE_RW) != 0)
		prot |= VM_PROT_WRITE;
	if ((e & PTE_NX) == 0)
		prot |= VM_PROT_EXEC;
	return (prot);
}

/* The PD under PML4[0] / PDPT[0]: the boot map's, every task's too. */
static uint64_t *
direct_pd(void)
{
	uint64_t	e;

	e = kernel_pmap->pm_pml4[0];
	if ((e & PTE_P) == 0 || (e & PTE_PS) != 0)
		return (NULL);
	e = table_va(e)[0];
	if ((e & PTE_P) == 0 || (e & PTE_PS) != 0)
		return (NULL);
	return (table_va(e));
}

/*
 * One 2 MiB page becomes a table of 512 4 KiB ones with the same frames
 * and rights, which nobody can tell apart until a leaf is changed.  The
 * caller then invalidates the old large entry everywhere.
 */
static bool
direct_split(uint64_t *pd, size_t idx)
{
	uint64_t	*pt;
	uint64_t	 e;
	uint64_t	 pa;
	uint64_t	 keep;
	size_t		 i;

	e = pd[idx];
	if ((e & PTE_P) == 0 || (e & PTE_PS) == 0)
		return (true);

	pa = pmm_alloc_page();
	if (pa == PA_INVALID)
		return (false);
	pt   = (uint64_t *)pmm_kva_from_pa(pa);
	keep = e & PTE_SPLIT_KEEP;
	for (i = 0; i < 512; i++)
		pt[i] = ((e & PDE_2M_PA_MASK) + (uint64_t)i * PAGE_SIZE) | keep;

	/* Intermediates grant everything; the leaves decide. */
	pd[idx] = pa | PTE_P | PTE_RW;
	kernel_pmap->pm_intermediates++;
	return (true);
}

/* The 4 KiB entry for a direct-map VA, splitting its 2 MiB page if asked. */
static uint64_t *
direct_pte(uint64_t va, bool split)
{
	uint64_t	*pd;
	uint64_t	 e;

	pd = direct_pd();
	if (pd == NULL || va >= PMM_HARD_CAP_BYTES)
		return (NULL);
	e = pd[pd_idx(va)];
	if ((e & PTE_P) == 0)
		return (NULL);
	if ((e & PTE_PS) != 0) {
		if (!split || !direct_split(pd, pd_idx(va)))
			return (NULL);
		e = pd[pd_idx(va)];
	}
	return (&table_va(e)[pt_idx(va)]);
}

/*
 * The boot map, narrowed.  boot.S made all of the first GiB writable and
 * executable, page zero included, so the kernel could overwrite its own
 * text, run its heap, and read through NULL without a fault.  Now:
 *
 *	page zero			not mapped
 *	[kernel_start, text)		r--	(boot headers)
 *	[text, rodata)			r-x
 *	[rodata, data)			r--
 *	everything else			rw-	(data, bss, heap, low memory)
 *	KSTACK_GUARD pages		not mapped
 *
 * The 2 MiB pages under the image are split; the rest of the GiB stays in
 * 2 MiB pages, rw- and global.  The AP trampoline, the one place code runs
 * from outside the text, is made executable by mp.c while it is needed.
 *
 * Boot CPU only, before any AP: the flush is a CR3 reload, and CR4.PGE goes
 * on after it (pmap_init_cpu) so that no stale global entry survives.
 */
static void
pmap_protect_kernel(void)
{
	const struct kstack_guard *const *gp;
	const struct kstack_guard	*g;
	uint64_t			*pd;
	uint64_t			*pte;
	uint64_t			 text, rodata, data, kend;
	uint64_t			 va;
	uint64_t			 f;
	size_t				 n2m;
	size_t				 i, k;

	pd = direct_pd();
	if (pd == NULL)
		panic("pmap: the boot map is not where boot.S puts it");

	text   = (uint64_t)(uintptr_t)__text_start;
	rodata = (uint64_t)(uintptr_t)__rodata_start;
	data   = (uint64_t)(uintptr_t)__data_start;
	kend   = (uint64_t)(uintptr_t)__kernel_end;
	KASSERT((text | rodata | data | kend) % PAGE_SIZE == 0,
	    "pmap: the image's sections are not page-aligned (linker.ld)");

	n2m = (size_t)((kend + SIZE_2M - 1) / SIZE_2M);
	for (i = 0; i < 512; i++) {
		if ((pd[i] & PTE_P) == 0 || (pd[i] & PTE_PS) == 0)
			panic("pmap: boot map entry %u is not a 2 MiB page",
			    (unsigned int)i);
		if (i >= n2m) {
			pd[i] = (pd[i] & PDE_2M_PA_MASK) | PTE_P | PTE_RW |
			    PTE_PS | PTE_G | PTE_NX;
			continue;
		}
		if (!direct_split(pd, i))
			panic("pmap: no page to split the boot map");
	}

	for (va = 0; va < n2m * SIZE_2M; va += PAGE_SIZE) {
		if (va < PAGE_SIZE)
			f = 0;
		else if (va >= text && va < rodata)
			f = PTE_P | PTE_G;
		else if ((va >= (uint64_t)(uintptr_t)__kernel_start &&
		    va < text) || (va >= rodata && va < data))
			f = PTE_P | PTE_G | PTE_NX;
		else
			f = PTE_P | PTE_RW | PTE_G | PTE_NX;
		pte = direct_pte(va, false);
		*pte = f == 0 ? 0 : va | f;
	}

	kimage_guards = 0;
	for (gp = __start_set_kstack_guards; gp < __stop_set_kstack_guards;
	    gp++) {
		g = *gp;
		for (k = 0; k < g->kg_count; k++) {
			va = (uint64_t)(uintptr_t)g->kg_first +
			    (uint64_t)k * g->kg_stride;
			KASSERT(va % PAGE_SIZE == 0 && va >= data && va < kend,
			    "pmap: a guard page outside the image's data");
			*direct_pte(va, false) = 0;
			kimage_guards++;
		}
	}

	load_cr3(rcr3());
	kimage_protected = true;

	kprintf("pmap: kernel image text 0x%llx-0x%llx r-x, rodata -0x%llx "
	    "r--, data -0x%llx rw-; page 0 and %u guard page(s) unmapped; "
	    "the rest of the direct map rw- in 2 MiB pages%s\n",
	    (unsigned long long)text, (unsigned long long)rodata,
	    (unsigned long long)data, (unsigned long long)kend,
	    kimage_guards, cpu_has(CPUFEAT_PGE) ? ", global" : "");
}

/* ---- batches ------------------------------------------------------------- */

void
pmap_batch_init(struct pmap_batch *b, struct pmap *pm)
{

	b->pb_pm    = pm;
	b->pb_nva   = 0;
	b->pb_all   = false;
	b->pb_nfree = 0;
}

static void
pmap_batch_note(struct pmap_batch *b, uint64_t va)
{

	if (b->pb_all)
		return;
	if (b->pb_nva == PMAP_BATCH_VAS) {
		b->pb_all = true;
		return;
	}
	b->pb_va[b->pb_nva++] = va;
}

/* The invalidation, then the frames: in that order or not at all. */
void
pmap_batch_finish(struct pmap_batch *b)
{
	unsigned int	i;

	if (b->pb_all || b->pb_nva != 0)
		tlb_invalidate(b->pb_pm, b->pb_va, b->pb_nva, b->pb_all);
	for (i = 0; i < b->pb_nfree; i++)
		pmm_free_page(b->pb_free[i]);
	b->pb_nva   = 0;
	b->pb_all   = false;
	b->pb_nfree = 0;
}

void
pmap_batch_release(struct pmap_batch *b, uint64_t pa)
{

	if (b->pb_nfree == PMAP_BATCH_FREES)
		pmap_batch_finish(b);
	b->pb_free[b->pb_nfree++] = pa;
}

bool
pmap_batch_remove(struct pmap_batch *b, uint64_t va, unsigned int flags)
{
	struct pmap	*pm;
	uint64_t	 old;

	pm = b->pb_pm;
	spin_lock(&pm->pm_lock);
	old = pmap_remove_locked(pm, va);
	spin_unlock(&pm->pm_lock);
	if (old == 0)
		return (false);

	pmap_batch_note(b, va);
	if ((flags & PMAP_RELEASE) != 0)
		pmap_batch_release(b, old & PTE_PA_MASK);
	return (true);
}

bool
pmap_batch_enter(struct pmap_batch *b, uint64_t va, uint64_t pa,
    uint32_t prot)
{
	struct pmap	*pm;
	uint64_t	 old;
	bool		 ok;

	pm = b->pb_pm;
	spin_lock(&pm->pm_lock);
	ok = pmap_enter_locked(pm, va, pa, prot, &old);
	spin_unlock(&pm->pm_lock);
	if (ok && old != 0)
		pmap_batch_note(b, va);
	return (ok);
}

size_t
pmap_remove_range(struct pmap *pm, uint64_t sva, uint64_t eva,
    unsigned int flags)
{
	struct pmap_batch	b;
	uint64_t		va;
	size_t			n;

	if (pm == NULL)
		return (0);
	n = 0;
	pmap_batch_init(&b, pm);
	for (va = sva & ~(uint64_t)PAGE_MASK; va < eva; va += PAGE_SIZE)
		if (pmap_batch_remove(&b, va, flags))
			n++;
	pmap_batch_finish(&b);
	return (n);
}

size_t
pmap_protect_range(struct pmap *pm, uint64_t sva, uint64_t eva,
    uint32_t prot)
{
	struct pmap_batch	b;
	uint64_t		va;
	uint64_t		pa;
	uint64_t		old;
	size_t			n;
	bool			ok;

	if (pm == NULL)
		return (0);
	n = 0;
	pmap_batch_init(&b, pm);
	for (va = sva & ~(uint64_t)PAGE_MASK; va < eva; va += PAGE_SIZE) {
		/*
		 * One hold for the look and the rewrite: a remove between
		 * them would have its frame mapped again after it was freed.
		 */
		spin_lock(&pm->pm_lock);
		pa = pmap_extract_locked(pm, va);
		ok = pa != PA_INVALID && pmap_enter_locked(pm, va,
		    pa & ~(uint64_t)PAGE_MASK, prot, &old);
		spin_unlock(&pm->pm_lock);
		if (!ok)
			continue;
		if (old != 0)
			pmap_batch_note(&b, va);
		n++;
	}
	pmap_batch_finish(&b);
	return (n);
}

/* ---- TLB shootdown ------------------------------------------------------- */

/*
 * Everything, global entries too: toggling CR4.PGE is the one way short of
 * INVPCID.  A CPU without PGE on yet (a parked AP) has no global entries,
 * and a CR3 reload does.
 */
static void
tlb_flush_everything(void)
{
	uint64_t	cr4;

	cr4 = rcr4();
	if ((cr4 & CR4_PGE) != 0) {
		load_cr4(cr4 & ~CR4_PGE);
		load_cr4(cr4);
	} else
		load_cr3(rcr3());
}

static void
tlb_flush_local(const uint64_t *va, unsigned int n, bool all, bool global)
{
	unsigned int	i;

	if (all) {
		if (global)
			tlb_flush_everything();
		else
			load_cr3(rcr3());
		return;
	}
	for (i = 0; i < n; i++)
		invlpg(va[i]);
}

/*
 * Carry out the outstanding request, if this CPU has not already.
 *
 * Interrupts must be off, as they are for every caller (the IPI gate clears
 * IF; the spin loops have just disabled them): with them on, curcpu() can
 * change between the read and the store and credit the wrong CPU.  Two
 * loads and a compare when there is nothing to do, so cheap in a spin loop.
 * True if this CPU was a target.
 */
static bool
pmap_tlb_apply(void)
{
	struct cpu	*cp;
	uint64_t	 gen;
	bool		 mine;

	gen = __atomic_load_n(&tlb_gen, __ATOMIC_ACQUIRE);
	cp  = curcpu();
	if (cp->cp_tlb_gen == gen)
		return (false);

	/* The acquire above pairs with the sender's; its fields came first. */
	mine = cpuset_isset(&tlb_req.tr_targets, cp->cp_id);
	if (mine)
		tlb_flush_local(tlb_req.tr_va, tlb_req.tr_nva, tlb_req.tr_all,
		    tlb_req.tr_global);

	/*
	 * A sender gave up on this CPU, and what it asked is gone: the
	 * fields above were a later request's.  Tested after reading them: a
	 * sender still holds tlb_lock, and so its request, until it has set
	 * this.
	 */
	if (__atomic_exchange_n(&cp->cp_tlb_missed, 0, __ATOMIC_ACQ_REL) != 0)
		tlb_flush_everything();

	/* Release: the sender spins on this, so it must follow the flush. */
	__atomic_store_n(&cp->cp_tlb_gen, gen, __ATOMIC_RELEASE);
	return (mine);
}

/*
 * The two ways in are counted apart.  An idle CPU answers by interrupt; one
 * spinning for a lock with interrupts off can answer only from the spin,
 * which is the case that would otherwise deadlock.  tlb_by_poll staying zero
 * would mean the poll is not load-bearing.
 */
void
pmap_tlb_poll(void)
{

	if (pmap_tlb_apply())
		__atomic_fetch_add(&tlb_by_poll, 1, __ATOMIC_RELAXED);
}

static void
pmap_tlb_ipi(struct trapframe *tf)
{

	(void)tf;
	if (pmap_tlb_apply())
		__atomic_fetch_add(&tlb_by_ipi, 1, __ATOMIC_RELAXED);
}

/*
 * Forget `n' pages of `pm' (all of it if `all') here and on every CPU that
 * may hold them, and return once all have: the caller may free a frame
 * they named as soon as this returns.
 */
static void
tlb_invalidate(struct pmap *pm, const uint64_t *va, unsigned int n,
    bool all)
{
	struct cpu	*me;
	cpuset_t	 targets;
	uint64_t	 gen;
	uint64_t	 t0;
	uint64_t	 us;
	unsigned int	 present;
	unsigned int	 sent;
	unsigned int	 i;
	bool		 global;

	if (n > PMAP_BATCH_VAS)
		all = true;
	if (!all && n == 0)
		return;
	global = pm->pm_is_kernel;

	preempt_disable();
	me = curcpu();
	if (global || me->cp_pmap == pm)
		tlb_flush_local(va, n, all, global);
	if (!global && pcid_on)
		pcid_forget(pm, me);

	/*
	 * The page tables were written above, and the names taken away; who
	 * is online and who has the pmap loaded is read below.
	 */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (cpu_online_count() < 2) {
		preempt_enable();
		return;
	}
	present = cpu_present_count();
	if (global) {
		cpuset_zero(&targets);
		for (i = 0; i < present; i++)
			if (&cpus[i] != me && cpus[i].cp_online != 0)
				cpuset_set(&targets, i);
	} else {
		cpuset_atomic_load(&targets, &pm->pm_active);
		cpuset_clr(&targets, me->cp_id);
	}
	if (cpuset_empty(&targets)) {
		__atomic_fetch_add(&tlb_local, 1, __ATOMIC_RELAXED);
		preempt_enable();
		return;
	}

	spin_lock(&tlb_lock);

	tlb_req.tr_targets = targets;
	tlb_req.tr_all     = all;
	tlb_req.tr_global  = global;
	tlb_req.tr_nva     = all ? 0 : n;
	for (i = 0; i < tlb_req.tr_nva; i++)
		tlb_req.tr_va[i] = va[i];

	/*
	 * The sender marks itself done before publishing (it flushed above,
	 * or holds none of these), keeping the invariant the poll relies on:
	 * no CPU is ever behind on a generation it has already carried out.
	 */
	gen = tlb_gen + 1;
	me->cp_tlb_gen = gen;
	__atomic_store_n(&tlb_gen, gen, __ATOMIC_RELEASE);

	sent = 0;
	for (i = 0; i < present; i++) {
		if (!cpuset_isset(&targets, i))
			continue;
		if (lapic_ipi_vector(cpus[i].cp_lapic_id, INTR_VEC_TLB))
			sent++;
	}

	t0 = tsc_read();
	for (i = 0; i < present; i++) {
		if (!cpuset_isset(&targets, i))
			continue;
		while (__atomic_load_n(&cpus[i].cp_tlb_gen,
		    __ATOMIC_ACQUIRE) != gen) {
			if (tsc_to_us(tsc_read() - t0) > TLB_WAIT_US) {
				/*
				 * Give up, counted and named: that CPU keeps
				 * the stale entry until it next looks, but
				 * waiting for ever on one that will not
				 * answer turns a wrong mapping into a dead
				 * machine.
				 */
				__atomic_store_n(&cpus[i].cp_tlb_missed, 1,
				    __ATOMIC_RELEASE);
				tlb_late++;
				if (tlb_late_lines < TLB_LATE_MAX_LINES) {
					tlb_late_lines++;
					kprintf("pmap: cpu %u did not "
					    "acknowledge an invalidation "
					    "(%s, 0x%llx) in %u us -- it may "
					    "still hold it\n", i,
					    all ? "all" : "pages",
					    (unsigned long long)(all ? 0 :
					    va[0]), (unsigned int)TLB_WAIT_US);
				}
				break;
			}
			cpu_spinwait();
		}
	}
	us = tsc_to_us(tsc_read() - t0);

	tlb_requests++;
	tlb_ipis += sent;
	if (all)
		tlb_alls++;
	else
		tlb_pages += n;
	tlb_wait_us += us;
	if (us > tlb_wait_max_us)
		tlb_wait_max_us = us;

	spin_unlock(&tlb_lock);
	preempt_enable();
}

void
pmap_invlpg(uint64_t va)
{

	tlb_invalidate(kernel_pmap, &va, 1, false);
}

void
pmap_tlb_init(void)
{

	/* Answerable before the first CPU that could be asked is started. */
	intr_install_local(INTR_VEC_TLB, "ipi-tlb", pmap_tlb_ipi);
}

/*
 * The other half of the sender's fence: cpu_mark_online ends in a locked
 * add, so a sender that counted this CPU out wrote its tables before the
 * flush here.
 */
void
pmap_tlb_online(void)
{

	tlb_flush_everything();
}

/* ---- selftests ----------------------------------------------------------- */

/*
 * Prove the round trip and time it.  Only the far CPU can store its
 * acknowledgement, after running our handler or poll, so an AP that never
 * left the trampoline, has a wrong IDT or a deaf APIC shows up here as a
 * timeout.  The address is a live page of the kernel's identity map;
 * invalidating it is harmless.
 */
#define	TLB_TEST_ROUNDS		1000
#define	TLB_TEST_PAGES		8	/* a range that fits one request */
#define	TLB_TEST_MANY		48	/* and 40 more, which do not     */
#define	TLB_TEST_VA		(PMAP_KSTACK_BASE + PMAP_KSTACK_SIZE - \
				 (uint64_t)TLB_TEST_MANY * PAGE_SIZE)

static void
pmap_tlb_selftest_rounds(void)
{
	uint64_t	req0;
	uint64_t	us0;
	uint64_t	late0;
	uint64_t	us;
	uint64_t	va;
	unsigned int	i;

	req0  = tlb_requests;
	us0   = tlb_wait_us;
	late0 = tlb_late;
	va    = (uint64_t)(uintptr_t)&kernel_pmap_store & ~(uint64_t)PAGE_MASK;

	for (i = 0; i < TLB_TEST_ROUNDS; i++)
		pmap_invlpg(va);

	us = tlb_wait_us - us0;

	if (tlb_requests - req0 != TLB_TEST_ROUNDS) {
		kprintf("tlb-shootdown: FAIL %llu of %u rounds were sent\n",
		    (unsigned long long)(tlb_requests - req0),
		    (unsigned int)TLB_TEST_ROUNDS);
		return;
	}
	if (tlb_late != late0) {
		kprintf("tlb-shootdown: FAIL %llu round(s) went unanswered\n",
		    (unsigned long long)(tlb_late - late0));
		return;
	}

	kprintf("tlb-shootdown: PASS -- %u invalidations, every one "
	    "acknowledged by all %u other processor(s), %llu us each on "
	    "average and %llu us at worst\n",
	    (unsigned int)TLB_TEST_ROUNDS,
	    (unsigned int)(cpu_online_count() - 1),
	    (unsigned long long)(us / TLB_TEST_ROUNDS),
	    (unsigned long long)tlb_wait_max_us);
}

/* A task's pmap loaded on no CPU: changing it must tell nobody. */
static void
pmap_tlb_selftest_target(void)
{
	struct pmap	*pm;
	uint64_t	 pa;
	uint64_t	 req0;
	uint64_t	 local0;
	uint64_t	 va;

	pm = pmap_create();
	pa = pmm_alloc_page();
	if (pm == NULL || pa == PA_INVALID) {
		kprintf("tlb-target: FAIL no memory for the test\n");
		if (pa != PA_INVALID)
			pmm_free_page(pa);
		pmap_destroy(pm);
		return;
	}
	va     = 0x40000000ULL;	/* the user half */
	req0   = tlb_requests;
	local0 = __atomic_load_n(&tlb_local, __ATOMIC_RELAXED);

	(void)pmap_enter(pm, va, pa, VM_PROT_READ | VM_PROT_USER);
	(void)pmap_enter(pm, va, pa, VM_PROT_READ | VM_PROT_WRITE |
	    VM_PROT_USER);
	(void)pmap_remove(pm, va);
	pmm_free_page(pa);
	pmap_destroy(pm);

	if (tlb_requests != req0 ||
	    __atomic_load_n(&tlb_local, __ATOMIC_RELAXED) - local0 != 2)
		kprintf("tlb-target: FAIL a pmap loaded nowhere cost %llu "
		    "message(s)\n", (unsigned long long)(tlb_requests - req0));
	else
		kprintf("tlb-target: PASS a change to a task's pmap that no "
		    "CPU has loaded sent no message\n");
}

/* A range goes as one request: pages when it fits, everything when not. */
static void
pmap_tlb_selftest_range(void)
{
	uint64_t	pa[TLB_TEST_MANY];
	uint64_t	req0, pages0, alls0, late0;
	size_t		removed;
	unsigned int	i;
	bool		ok;

	ok = true;
	for (i = 0; i < TLB_TEST_MANY; i++) {
		pa[i] = pmm_alloc_page();
		if (pa[i] == PA_INVALID ||
		    !pmap_kenter(TLB_TEST_VA + (uint64_t)i * PAGE_SIZE, pa[i],
		    VM_PROT_READ | VM_PROT_WRITE))
			ok = false;
	}
	if (!ok) {
		kprintf("tlb-range: FAIL could not map the test pages\n");
		return;
	}

	req0   = tlb_requests;
	pages0 = tlb_pages;
	alls0  = tlb_alls;
	late0  = tlb_late;
	removed = pmap_remove_range(kernel_pmap, TLB_TEST_VA,
	    TLB_TEST_VA + (uint64_t)TLB_TEST_PAGES * PAGE_SIZE, PMAP_RELEASE);
	if (removed != TLB_TEST_PAGES || tlb_requests - req0 != 1 ||
	    tlb_pages - pages0 != TLB_TEST_PAGES || tlb_late != late0) {
		kprintf("tlb-range: FAIL %u pages took %llu request(s), "
		    "%llu page(s), %llu late\n", (unsigned int)removed,
		    (unsigned long long)(tlb_requests - req0),
		    (unsigned long long)(tlb_pages - pages0),
		    (unsigned long long)(tlb_late - late0));
		return;
	}

	req0 = tlb_requests;
	removed = pmap_remove_range(kernel_pmap,
	    TLB_TEST_VA + (uint64_t)TLB_TEST_PAGES * PAGE_SIZE,
	    TLB_TEST_VA + (uint64_t)TLB_TEST_MANY * PAGE_SIZE, PMAP_RELEASE);
	if (removed != TLB_TEST_MANY - TLB_TEST_PAGES ||
	    tlb_requests - req0 != 1 || tlb_alls - alls0 != 1 ||
	    pmap_kextract(TLB_TEST_VA) != PA_INVALID) {
		kprintf("tlb-range: FAIL %u pages past the batch took %llu "
		    "request(s), %llu whole flush(es)\n", (unsigned int)removed,
		    (unsigned long long)(tlb_requests - req0),
		    (unsigned long long)(tlb_alls - alls0));
		return;
	}

	kprintf("tlb-range: PASS %u kernel pages went in one request naming "
	    "each, %u in one that flushed everything, all acknowledged\n",
	    (unsigned int)TLB_TEST_PAGES,
	    (unsigned int)(TLB_TEST_MANY - TLB_TEST_PAGES));
}

void
pmap_tlb_selftest(void)
{

	if (cpu_online_count() < 2) {
		kprintf("tlb-shootdown: only one processor is running -- "
		    "nothing to tell\n");
		return;
	}
	pmap_tlb_selftest_rounds();
	pmap_tlb_selftest_target();
	pmap_tlb_selftest_range();
}

static const uint8_t	pmap_ro_probe = 0x5A;	/* in .rodata */
static uint8_t		pmap_data_probe[16];	/* in .bss    */

static bool
protect_check(const char *what, bool faulted, uint64_t err, uint64_t want,
    unsigned int *bad)
{

	if (faulted && (err & want) == want)
		return (true);
	kprintf("kernel-wx: FAIL %s %s (err 0x%llx)\n", what,
	    faulted ? "faulted the wrong way" : "did not fault",
	    (unsigned long long)err);
	(*bad)++;
	return (false);
}

void
pmap_protect_selftest(void)
{
	const struct kstack_guard *const *gp;
	volatile uint8_t		 stack_probe[16];
	uint8_t				*heap;
	uint8_t				*ks;
	uint64_t			 err;
	unsigned int			 bad;
	unsigned int			 nguard;
	bool				 f;

	if (!kimage_protected) {
		kprintf("kernel-wx: FAIL the image was never protected\n");
		return;
	}
	bad = 0;

	/* The probe itself first: what is allowed must not fault. */
	if (trap_probe(TRAP_PROBE_READ, (uintptr_t)pmap_protect_selftest,
	    &err) || trap_probe(TRAP_PROBE_WRITE,
	    (uintptr_t)pmap_data_probe, &err)) {
		kprintf("kernel-wx: FAIL the probe faults where it may not\n");
		return;
	}

	f = trap_probe(TRAP_PROBE_READ, 0, &err);
	if (protect_check("a read of page zero", f, err, 0, &bad)) {
		if ((err & PGEX_P) != 0) {
			kprintf("kernel-wx: FAIL page zero is mapped, only "
			    "protected\n");
			bad++;
		} else
			kprintf("kernel-wx: PASS a read through NULL faults: "
			    "page zero is not mapped\n");
	}

	f = trap_probe(TRAP_PROBE_WRITE, (uintptr_t)pmap_protect_selftest,
	    &err);
	if (protect_check("a write to kernel text", f, err, PGEX_P | PGEX_W,
	    &bad)) {
		f = trap_probe(TRAP_PROBE_WRITE, (uintptr_t)&pmap_ro_probe,
		    &err);
		if (protect_check("a write to kernel rodata", f, err,
		    PGEX_P | PGEX_W, &bad))
			kprintf("kernel-wx: PASS writes to kernel text and "
			    "rodata fault\n");
	}

	pmap_data_probe[0] = 0xC3;		/* ret, should it run */
	stack_probe[0]     = 0xC3;
	heap = kmalloc(64);
	if (heap == NULL) {
		kprintf("kernel-wx: FAIL no memory for the heap probe\n");
		bad++;
	} else {
		heap[0] = 0xC3;
		f = trap_probe(TRAP_PROBE_EXEC, (uintptr_t)pmap_data_probe,
		    &err);
		if (protect_check("a call into kernel data", f, err,
		    PGEX_P | PGEX_I, &bad)) {
			f = trap_probe(TRAP_PROBE_EXEC,
			    (uintptr_t)&stack_probe[0], &err);
			if (protect_check("a call into a kernel stack", f, err,
			    PGEX_P | PGEX_I, &bad)) {
				f = trap_probe(TRAP_PROBE_EXEC,
				    (uintptr_t)heap, &err);
				if (protect_check("a call into the heap", f,
				    err, PGEX_P | PGEX_I, &bad))
					kprintf("kernel-wx: PASS data, a "
					    "stack and the heap do not "
					    "execute\n");
			}
		}
		kfree(heap);
	}

	nguard = 0;
	for (gp = __start_set_kstack_guards; gp < __stop_set_kstack_guards;
	    gp++) {
		f = trap_probe(TRAP_PROBE_READ, (uintptr_t)(*gp)->kg_first,
		    &err);
		if (!protect_check((*gp)->kg_what, f, err, 0, &bad))
			continue;
		nguard++;
	}
	ks = kstack_alloc(PAGE_SIZE * 4, "selftest", 0);
	if (ks == NULL) {
		kprintf("kernel-wx: FAIL no kernel stack for the guard probe\n");
		bad++;
	} else {
		ks[0] = 1;			/* the stack itself is there */
		f = trap_probe(TRAP_PROBE_READ, (uintptr_t)ks - 1, &err);
		if (protect_check("the page under a kernel stack", f, err, 0,
		    &bad))
			nguard++;
		kstack_free(ks, PAGE_SIZE * 4);
	}
	if (nguard != 0 && bad == 0)
		kprintf("kernel-wx: PASS %u guard(s) under stacks fault: the "
		    "boot stack's, the exception stacks', a kernel stack's\n",
		    nguard);
}

#define	PCID_TEST_VA		0x40000000ULL	/* the user half */
#define	PCID_TEST_WORD(i)	(0x1111111111111111ULL * ((uint64_t)(i) + 1))

/* The first word at PCID_TEST_VA under whatever pmap is loaded. */
static uint64_t
pcid_test_read(void)
{

	return (*(volatile uint64_t *)(uintptr_t)PCID_TEST_VA);
}

/*
 * Two address spaces map one address to two pages and this CPU goes back
 * and forth.  Each must read its own page, also when it returns under the
 * name it kept; a page swapped under the one that is not loaded must be
 * seen on return, which is the stale entry a kept name would serve; and the
 * names must survive running out.
 */
void
pmap_pcid_selftest(void)
{
	struct cpu	*cp;
	struct pmap	*home;
	struct pmap	*pm[2];
	uint64_t	 pa[3];
	uint64_t	 seen[6];
	uint64_t	 fresh0;
	uint32_t	 gen0;
	unsigned int	 i;
	bool		 kept;
	bool		 wrapped;
	bool		 ok;
	bool		 s;

	if (!pcid_on) {
		kprintf("pmap-pcid: not in use here -- nothing to test\n");
		return;
	}

	pm[0] = pmap_create();
	pm[1] = pmap_create();
	ok = pm[0] != NULL && pm[1] != NULL;
	for (i = 0; i < 3; i++) {
		pa[i] = pmm_alloc_page();
		if (pa[i] == PA_INVALID)
			ok = false;
		else
			*(uint64_t *)pmm_kva_from_pa(pa[i]) = PCID_TEST_WORD(i);
	}
	ok = ok && pmap_enter(pm[0], PCID_TEST_VA, pa[0], VM_PROT_READ) &&
	    pmap_enter(pm[1], PCID_TEST_VA, pa[1], VM_PROT_READ);
	if (!ok) {
		kprintf("pmap-pcid: FAIL could not set the test up\n");
		goto out;
	}

	s    = intr_save_disable();
	cp   = curcpu();
	home = cp->cp_pmap;

	pmap_activate(pm[0]);
	seen[0] = pcid_test_read();		/* page 0 */
	pmap_activate(pm[1]);
	seen[1] = pcid_test_read();		/* page 1, not 0's entry */
	fresh0 = cp->cp_pcid_fresh;
	pmap_activate(pm[0]);
	seen[2] = pcid_test_read();		/* page 0, by the name kept */
	kept = cp->cp_pcid_fresh == fresh0;

	/* Swap pm[0]'s page while it is cached here but not loaded. */
	pmap_activate(pm[1]);
	ok = pmap_enter(pm[0], PCID_TEST_VA, pa[2], VM_PROT_READ);
	pmap_activate(pm[0]);
	seen[3] = pcid_test_read();		/* page 2, not a stale 0 */

	/* Void pm[1]'s name the same way, then leave this CPU none to give. */
	ok = ok && pmap_enter(pm[1], PCID_TEST_VA, pa[1], VM_PROT_READ);
	gen0 = cp->cp_pcid_gen;
	cp->cp_pcid_next = PMAP_PCID_LAST + 1;
	pmap_activate(pm[1]);
	seen[4] = pcid_test_read();		/* page 1, a new generation */
	wrapped = cp->cp_pcid_gen == gen0 + 1;
	pmap_activate(pm[0]);
	seen[5] = pcid_test_read();		/* page 2: its old name is void */

	pmap_activate(home);
	intr_restore(s);

	if (!ok || seen[0] != PCID_TEST_WORD(0) ||
	    seen[1] != PCID_TEST_WORD(1) || seen[2] != PCID_TEST_WORD(0) ||
	    seen[3] != PCID_TEST_WORD(2) || seen[4] != PCID_TEST_WORD(1) ||
	    seen[5] != PCID_TEST_WORD(2))
		kprintf("pmap-pcid: FAIL an address space read another's page, "
		    "or its own stale one: 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx "
		    "0x%llx\n", (unsigned long long)seen[0],
		    (unsigned long long)seen[1], (unsigned long long)seen[2],
		    (unsigned long long)seen[3], (unsigned long long)seen[4],
		    (unsigned long long)seen[5]);
	else if (!kept || !wrapped)
		kprintf("pmap-pcid: FAIL the pages were right but %s\n",
		    !kept ? "a return to a cached pmap took a fresh name" :
		    "running out of names started no generation");
	else
		kprintf("pmap-pcid: PASS two address spaces each read their own "
		    "page at one address; a return kept its name and its TLB; a "
		    "page swapped under the one not loaded was seen on return; "
		    "and out of names, a new generation voided the old ones\n");

out:
	for (i = 0; i < 2; i++) {
		if (pm[i] == NULL)
			continue;
		(void)pmap_remove(pm[i], PCID_TEST_VA);
		pmap_destroy(pm[i]);
	}
	for (i = 0; i < 3; i++)
		if (pa[i] != PA_INVALID)
			pmm_free_page(pa[i]);
}

void
pmap_stats(void)
{
	uint64_t	leafs, inters;
	uint64_t	kept, fresh;
	unsigned int	i;

	spin_lock(&kernel_pmap->pm_lock);
	leafs  = kernel_pmap->pm_leafs;
	inters = kernel_pmap->pm_intermediates;
	spin_unlock(&kernel_pmap->pm_lock);

	kprintf("pmap: %llu leaf mappings, %llu intermediate tables, "
	    "kernel CR3 = 0x%llx\n",
	    (unsigned long long)leafs,
	    (unsigned long long)inters,
	    (unsigned long long)kernel_pmap->pm_pml4_pa);

	spin_lock(&tlb_lock);
	kprintf("pmap: %llu shootdown(s) (%llu page(s), %llu whole), %llu "
	    "message(s) sent, %llu ms waiting -- %llu us each, %llu us at "
	    "worst%s\n",
	    (unsigned long long)tlb_requests,
	    (unsigned long long)tlb_pages,
	    (unsigned long long)tlb_alls,
	    (unsigned long long)tlb_ipis,
	    (unsigned long long)(tlb_wait_us / 1000),
	    (unsigned long long)(tlb_requests == 0 ? 0 :
	    tlb_wait_us / tlb_requests),
	    (unsigned long long)tlb_wait_max_us,
	    tlb_late != 0 ? "  *** SOME WENT UNANSWERED ***" : "");
	spin_unlock(&tlb_lock);

	kprintf("pmap: %llu change(s) no other CPU had loaded; %llu answered "
	    "by the interrupt, %llu from inside a spin loop\n",
	    (unsigned long long)__atomic_load_n(&tlb_local, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&tlb_by_ipi, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&tlb_by_poll,
	    __ATOMIC_RELAXED));

	if (!pcid_on)
		return;
	/* Unlocked: each count is one word its CPU is writing. */
	kept  = 0;
	fresh = 0;
	for (i = 0; i < cpu_present_count(); i++) {
		kept  += cpus[i].cp_pcid_kept;
		fresh += cpus[i].cp_pcid_fresh;
	}
	kprintf("pmap: pcid -- %llu switch(es) to a task kept its TLB entries, "
	    "%llu started it clean\n", (unsigned long long)kept,
	    (unsigned long long)fresh);
}

/* ---- internals ---------------------------------------------------------- */

static uint64_t *
table_va(uint64_t pte)
{

	return ((uint64_t *)pmm_kva_from_pa(pte & PTE_PA_MASK));
}

/*
 * Return the next-level table referenced by parent[idx], allocating
 * it from pmm and zero-clearing if it doesn't yet exist.  Refuses to
 * descend into a huge-page entry -- a caller asking for a finer
 * mapping over a hugepage is a bug and would corrupt the boot map.
 * *promoted is set when an existing entry gained US, which a CPU may
 * have cached without it.
 */
static uint64_t *
ensure_table(struct pmap *pm, uint64_t *parent, size_t idx, bool user,
    bool *promoted)
{
	uint64_t	 e, pa;
	uint64_t	*tbl;
	size_t		 i;

	e = parent[idx];

	if (e & PTE_P) {
		if (e & PTE_PS)
			return (NULL);
		/*
		 * A user leaf under a kernel-only intermediate: promote US,
		 * which the walk needs at every level.  US=1 above kernel
		 * leaves is harmless; the leaf's own US bit decides.
		 */
		if (user && (e & PTE_US) == 0) {
			parent[idx] |= PTE_US;
			if (promoted != NULL)
				*promoted = true;
		}
		return (table_va(e));
	}

	pa = pmm_alloc_page();
	if (pa == PA_INVALID)
		return (NULL);

	tbl = (uint64_t *)pmm_kva_from_pa(pa);
	for (i = 0; i < 512; i++)
		tbl[i] = 0;

	/*
	 * Intermediates are P|RW, plus US on demand; the leaf decides.  RW
	 * clear here would make every leaf below read-only.
	 */
	parent[idx] = pa | PTE_P | PTE_RW | (user ? PTE_US : 0);
	pm->pm_intermediates++;
	return (tbl);
}

static uint64_t
leaf_flags(const struct pmap *pm, uint32_t prot)
{
	uint64_t	f;

	f = PTE_P;
	if (prot & VM_PROT_WRITE)
		f |= PTE_RW;
	if (!(prot & VM_PROT_EXEC))
		f |= PTE_NX;
	if (prot & VM_PROT_USER)
		f |= PTE_US;
	if (prot & PMAP_NOCACHE)
		f |= PTE_PCD | PTE_PWT;
	if ((prot & PMAP_GLOBAL) || pm->pm_is_kernel)
		f |= PTE_G;

	return (f);
}

/*
 * A task's pmap owns what hangs under its private PDPT where the kernel's
 * own is empty (pmap_create).  Every other table it reaches is the kernel's,
 * shared by all and, since the image was split to 4K pages, fine enough to
 * take a leaf: not this pmap's to write.
 */
static bool
pmap_owns(const struct pmap *pm, uint64_t va)
{
	uint64_t	e;

	if (pm->pm_is_kernel)
		return (true);
	if (va >= (uint64_t)1 << 39)
		return (false);
	e = kernel_pmap->pm_pml4[0];
	return ((table_va(e)[pdpt_idx(va)] & PTE_P) == 0);
}

/*
 * Install the leaf.  *oldp is what the change leaves for some CPU to
 * forget: the replaced entry if one was present, or, if only an
 * intermediate gained US, a non-zero token; 0 if nothing.
 */
static bool
pmap_enter_locked(struct pmap *pm, uint64_t va, uint64_t pa, uint32_t prot,
    uint64_t *oldp)
{
	uint64_t	*pdpt, *pd, *pt;
	uint64_t	 old;
	bool		 user;
	bool		 promoted;

	KASSERT((va & PAGE_MASK) == 0, "pmap_enter: unaligned VA");
	KASSERT((pa & PAGE_MASK) == 0, "pmap_enter: unaligned PA");

	*oldp    = 0;
	user     = (prot & VM_PROT_USER) != 0;
	promoted = false;
	if (!pmap_owns(pm, va))
		return (false);

	pdpt = ensure_table(pm, pm->pm_pml4, pml4_idx(va), user, &promoted);
	if (pdpt == NULL)
		return (false);

	pd = ensure_table(pm, pdpt, pdpt_idx(va), user, &promoted);
	if (pd == NULL)
		return (false);

	pt = ensure_table(pm, pd, pd_idx(va), user, &promoted);
	if (pt == NULL)
		return (false);

	old = pt[pt_idx(va)];
	pt[pt_idx(va)] = (pa & PTE_PA_MASK) | leaf_flags(pm, prot);

	if (old & PTE_P)
		*oldp = old;
	else {
		pm->pm_leafs++;
		/* invlpg on any address drops the cached intermediates. */
		if (promoted)
			*oldp = PTE_US;
	}
	return (true);
}

/* Clear the leaf; returns the entry it held, 0 if none was present. */
static uint64_t
pmap_remove_locked(struct pmap *pm, uint64_t va)
{
	uint64_t	*pdpt, *pd, *pt;
	uint64_t	 e;

	if (!pmap_owns(pm, va))
		return (0);

	e = pm->pm_pml4[pml4_idx(va)];
	if ((e & PTE_P) == 0 || (e & PTE_PS) != 0)
		return (0);
	pdpt = table_va(e);

	e = pdpt[pdpt_idx(va)];
	if ((e & PTE_P) == 0 || (e & PTE_PS) != 0)
		return (0);
	pd = table_va(e);

	e = pd[pd_idx(va)];
	if ((e & PTE_P) == 0 || (e & PTE_PS) != 0)
		return (0);
	pt = table_va(e);

	e = pt[pt_idx(va)];
	if ((e & PTE_P) == 0)
		return (0);

	pt[pt_idx(va)] = 0;
	pm->pm_leafs--;
	return (e);
}

static uint64_t
pmap_extract_locked(struct pmap *pm, uint64_t va)
{
	uint64_t	*pdpt, *pd, *pt;
	uint64_t	 e, pa;

	e = pm->pm_pml4[pml4_idx(va)];
	if ((e & PTE_P) == 0)
		return (PA_INVALID);
	pdpt = table_va(e);

	e = pdpt[pdpt_idx(va)];
	if ((e & PTE_P) == 0)
		return (PA_INVALID);
	if (e & PTE_PS) {				/* 1 GiB huge page */
		pa = (e & PTE_PA_MASK) | (va & 0x3FFFFFFFULL);
		return (pa);
	}
	pd = table_va(e);

	e = pd[pd_idx(va)];
	if ((e & PTE_P) == 0)
		return (PA_INVALID);
	if (e & PTE_PS) {				/* 2 MiB huge page */
		pa = (e & PDE_2M_PA_MASK) | (va & 0x1FFFFFULL);
		return (pa);
	}
	pt = table_va(e);

	e = pt[pt_idx(va)];
	if ((e & PTE_P) == 0)
		return (PA_INVALID);
	pa = (e & PTE_PA_MASK) | (va & PAGE_MASK);
	return (pa);
}
