/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#ifndef _MACHINE_PMAP_H_
#define	_MACHINE_PMAP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Machine-dependent kernel VM layer.
 *
 * Two flavours of operation:
 *
 *	- pmap_kenter / pmap_kremove / pmap_kextract install or query
 *	  mappings in the kernel's PML4 (the tree boot.S installed).  They
 *	  exist for kernel-VA work (MMIO, kernel stacks) and are thin
 *	  wrappers around the per-pmap APIs below with kernel_pmap.
 *
 *	- pmap_create / pmap_destroy / pmap_enter / pmap_remove /
 *	  pmap_extract / pmap_activate operate on a struct pmap *, the
 *	  per-task page-table tree.  It shares the kernel's PML4 entries
 *	  1..511 and owns a copy of the kernel's PDPT under PML4[0],
 *	  where user VA lives.
 *
 * Kernel virtual address space:
 *
 *	0 .. 1 GiB		the direct map, VA == PA: 2 MiB pages, read-write
 *				and no-execute, except where the kernel image
 *				lies, which is 4 KiB pages by section (text
 *				r-x, rodata r--, data and bss rw-).  Page zero
 *				is not mapped, nor are the guard pages under
 *				static stacks.  pmm_kva_from_pa() names it.
 *	1 .. 2 GiB		user (PDPT-0 slot 1), per task
 *	3 .. 4 GiB		identity MMIO made early (the LAPIC)
 *	PMAP_KSTACK_BASE	kernel stacks, each over unmapped guard space
 *	PMAP_DEV_BASE		the device window
 *
 * Kernel mappings are global (PTE.G with CR4.PGE): a CR3 reload keeps
 * them, so changing one takes an invalidation on every CPU, which pmap does.
 * A task's are kept across reloads too where the CPU has PCIDs.
 */

#define	VM_PROT_READ		0x01	/* implicit on present mappings */
#define	VM_PROT_WRITE		0x02
#define	VM_PROT_EXEC		0x04
#define	VM_PROT_USER		0x08	/* ring 3 may read the page     */

#define	PMAP_NOCACHE		0x100	/* PCD/PWT for MMIO regions     */
#define	PMAP_GLOBAL		0x200	/* G bit; implied in kernel_pmap */

struct pmap;

extern struct pmap	*kernel_pmap;

/*
 * Record the live CR3 as kernel_pmap, make the kernel PML4 slots every task
 * must share, then protect the kernel image: W^X by section, page zero and
 * the static guard pages unmapped, CR4.PGE on.  Before any AP runs.
 */
void		pmap_bootstrap(void);

/*
 * The calling CPU's paging switches as the boot CPU chose them: CR4.PGE,
 * and CR4.PCIDE where PCIDs are in use.  For an AP; pmap_bootstrap does the
 * boot CPU's.
 */
void		pmap_init_cpu(void);

/* Per-pmap operations. */
struct pmap	*pmap_create(void);
void		 pmap_destroy(struct pmap *);
bool		 pmap_enter(struct pmap *, uint64_t va, uint64_t pa,
		    uint32_t flags);
bool		 pmap_remove(struct pmap *, uint64_t va);
uint64_t	 pmap_extract(struct pmap *, uint64_t va);

/*
 * Load `pm' into CR3, unless it is already there, and move this CPU from
 * the outgoing pmap's active set to `pm's.  Interrupts off (the scheduler
 * calls it under sched_lock).  The caller's stack must be mapped in both
 * trees, which every kernel stack is.  With PCIDs the TLB entries this CPU
 * holds for `pm' survive the load, unless `pm' has changed since.
 */
void		 pmap_activate(struct pmap *);

/*
 * Batched changes: what they do to the page tables happens at once, the
 * invalidation once at the end -- one shootdown for a range rather than one
 * per page, and none at all for a pmap no other CPU has loaded.  Until
 * pmap_batch_finish another CPU may still use a translation removed or
 * reduced here; a frame it named must not be freed before then, so a frame
 * to release goes to the batch (PMAP_RELEASE, pmap_batch_release) and is
 * freed after the invalidation.
 *
 * On the caller's stack; one pmap per batch.  A batch that fills up flushes
 * early, so its size bounds only how much one invalidation covers.
 */
#define	PMAP_BATCH_VAS		32	/* more: forget the whole TLB  */
#define	PMAP_BATCH_FREES	64

#define	PMAP_RELEASE		0x1	/* pmm_free_page the frame too */

struct pmap_batch {
	struct pmap	*pb_pm;
	unsigned int	 pb_nva;
	bool		 pb_all;
	unsigned int	 pb_nfree;
	uint64_t	 pb_va[PMAP_BATCH_VAS];
	uint64_t	 pb_free[PMAP_BATCH_FREES];
};

void		 pmap_batch_init(struct pmap_batch *, struct pmap *);
void		 pmap_batch_finish(struct pmap_batch *);
bool		 pmap_batch_remove(struct pmap_batch *, uint64_t va,
		    unsigned int flags);
bool		 pmap_batch_enter(struct pmap_batch *, uint64_t va,
		    uint64_t pa, uint32_t prot);
void		 pmap_batch_release(struct pmap_batch *, uint64_t pa);

/*
 * The common batches.  remove_range unmaps every page in [sva, eva) and
 * returns how many were mapped; protect_range re-enters each mapped page
 * with `prot', keeping its frame.
 */
size_t		 pmap_remove_range(struct pmap *, uint64_t sva, uint64_t eva,
		    unsigned int flags);
size_t		 pmap_protect_range(struct pmap *, uint64_t sva, uint64_t eva,
		    uint32_t prot);

/*
 * Convenience wrappers for callers that care only about the kernel
 * pmap.  Equivalent to pmap_enter(kernel_pmap, ...) etc.
 */
bool		pmap_kenter(uint64_t va, uint64_t pa, uint32_t flags);
bool		pmap_kremove(uint64_t va);
uint64_t	pmap_kextract(uint64_t va);

/*
 * Change the protection of direct-map pages [va, va + len), splitting a
 * 2 MiB page where the range starts or ends inside one; prot 0 unmaps.
 * For the few pages whose rights change after boot (the AP trampoline).
 */
bool		pmap_kprotect(uint64_t va, uint64_t len, uint32_t prot);

/*
 * What the direct map grants at `va': VM_PROT_* bits, 0 if unmapped.  For
 * selftests and reports.
 */
uint32_t	pmap_kprot(uint64_t va);

/*
 * Kernel stacks (kstack.c).  Its PML4 slot is made by pmap_bootstrap, like
 * the device window's, so every task shares it.  64 KiB a slot, the stack at
 * the top and the rest unmapped under it.
 */
#define	PMAP_KSTACK_BASE	0xFFFFFD8000000000ULL	/* PML4[507] */
#define	PMAP_KSTACK_SIZE	((uint64_t)1 << 30)

/*
 * Device window: one PML4 slot in the upper half, its PDPT made by
 * pmap_bootstrap, so every task shares it from creation and a mapping added
 * at any later time is visible under every CR3 -- an interrupt handler
 * touches device registers on whatever pmap it lands in.  Identity-mapped
 * MMIO (the LAPIC) works only for PDPT-0 slots that existed when a task was
 * created; device registers anywhere in the physical space go here.
 */
#define	PMAP_DEV_BASE		0xFFFFFE0000000000ULL	/* PML4[508] */
#define	PMAP_DEV_SIZE		((uint64_t)1 << 39)	/* 512 GiB    */

/*
 * Map `len' bytes of device registers at physical `pa', uncacheable and
 * no-execute, in the device window; returns the kernel VA of `pa' itself
 * (the in-page offset kept), or NULL when the window or the page-table
 * memory runs out.  Mappings are permanent: devices are not detached.
 */
volatile void	*pmap_mapdev(uint64_t pa, size_t len);

/*
 * Drop one kernel page's translation here and on every other online CPU,
 * and return only once all have.  See pmap.c for how the request reaches a
 * CPU that is spinning with interrupts off.
 */
void		pmap_invlpg(uint64_t va);

/*
 * Carry out an outstanding invalidation on this CPU, if any.  Called from
 * the IPI and from every loop that spins with interrupts off; the latter is
 * what makes the shootdown deadlock-free.  Interrupts must be off.
 */
void		pmap_tlb_poll(void);

/* Claim the vector.  Before any processor that could be asked exists. */
void		pmap_tlb_init(void);

/*
 * For a CPU to call once it has marked itself online: until then it was
 * nobody's target, and may have cached what a shootdown has since changed.
 */
void		pmap_tlb_online(void);

/*
 * The shootdown, end to end: a thousand kernel invalidations every CPU
 * must answer; a user pmap loaded nowhere else, whose changes must reach
 * nobody; and a range, which must go as one request.
 */
void		pmap_tlb_selftest(void);

/*
 * The kernel's protection, by touching it: page zero, text and rodata
 * writes, data, heap and stack execution, and guard pages must all fault.
 */
void		pmap_protect_selftest(void);

/*
 * PCIDs, on this CPU: two address spaces with different pages at one
 * address, switched between with and without a change in the meantime.
 * Says so and returns where PCIDs are not in use.
 */
void		pmap_pcid_selftest(void);

/*
 * Physical address of the kernel's PML4 (the CR3 value), which mp.c hands
 * to a starting AP: it needs a page table before it can run at any kernel
 * address.
 */
uint64_t	pmap_kernel_root_pa(void);

void		pmap_stats(void);

#endif /* !_MACHINE_PMAP_H_ */
