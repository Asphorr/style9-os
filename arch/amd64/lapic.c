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
#include "intr.h"
#include "kprintf.h"
#include "lapic.h"
#include "msr.h"
#include "panic.h"
#include "pit.h"
#include "pmap.h"
#include "sched.h"
#include "tsc.h"
#include "vm.h"

/*
 * Zero keeps the APIC in xAPIC mode, or the timer on its counter, on a CPU
 * that offers the other: for running one machine both ways.  An APIC the
 * firmware hands over in x2APIC mode stays in it regardless.
 */
#define	LAPIC_USE_X2APIC	1
#define	LAPIC_USE_TSC_DEADLINE	1

/*
 * Registers, by offset into the xAPIC page; in x2APIC mode each is the MSR
 * MSR_X2APIC(offset).  An xAPIC access is a single aligned 32-bit read or
 * write; anything wider is undefined.
 */
#define	LAPIC_ID		0x020	/* this CPU's hardware APIC id     */
#define	LAPIC_VERSION		0x030	/* version + max LVT entry         */
#define	LAPIC_TPR		0x080	/* task priority                   */
#define	LAPIC_EOI		0x0B0	/* end of interrupt (write only)   */
#define	LAPIC_SVR		0x0F0	/* spurious vector + enable bit    */
#define	LAPIC_LVT_TIMER		0x320
#define	LAPIC_LVT_LINT0		0x350
#define	LAPIC_LVT_LINT1		0x360
#define	LAPIC_LVT_ERROR		0x370
#define	LAPIC_ICR_LO		0x300	/* write sends the message         */
#define	LAPIC_ICR_HI		0x310	/* xAPIC: destination, top byte    */
#define	LAPIC_TIMER_ICR		0x380	/* initial count                   */
#define	LAPIC_TIMER_CCR		0x390	/* current count                   */
#define	LAPIC_TIMER_DCR		0x3E0	/* divide configuration            */

#define	LAPIC_SVR_ENABLE	(1u << 8)

/*
 * An xAPIC id is the top byte of its register and of ICR_HI, and 0xFF as a
 * destination means everybody.  An x2APIC id is the whole register, and
 * all ones is everybody.
 */
#define	LAPIC_XAPIC_ID_SHIFT	24
#define	LAPIC_XAPIC_ID_MAX	0xFEu
#define	LAPIC_X2APIC_ID_ALL	0xFFFFFFFFu

/* LVT fields.  The vector occupies the low eight bits. */
#define	LVT_DELIVERY_FIXED	(0u << 8)
#define	LVT_DELIVERY_NMI	(4u << 8)
#define	LVT_DELIVERY_EXTINT	(7u << 8)
#define	LVT_MASKED		(1u << 16)
#define	LVT_TIMER_PERIODIC	(1u << 17)
#define	LVT_TIMER_DEADLINE	(2u << 17)
#define	LVT_TIMER_MODE		(3u << 17)

/*
 * Interrupt-command fields.  In xAPIC mode DELIVERY_PENDING must be waited
 * on: a second message written while the first is still going out loses
 * one of them.  x2APIC has no such bit and nothing to wait for.
 */
#define	ICR_DELIVERY_PENDING	(1u << 12)
#define	ICR_MODE_NMI		(4u << 8)
#define	ICR_MODE_INIT		(5u << 8)
#define	ICR_MODE_STARTUP	(6u << 8)
#define	ICR_LEVEL_ASSERT	(1u << 14)

/*
 * How long to wait for a message to leave.  Delivery takes nanoseconds;
 * the bound only exists so a message that never goes out returns an
 * answer instead of hanging the boot.
 */
#define	LAPIC_ICR_WAIT_US	100

/*
 * Divide the counter's input clock by 16.  Any divisor would do for a rate
 * measured against the TSC; 16 keeps a full 32-bit count from wrapping in
 * the calibration window at any plausible bus clock (undivided at 1 GHz it
 * would last four seconds; the window is a tenth of one).
 */
#define	LAPIC_DCR_DIV16		0x3
#define	LAPIC_DIVISOR		16

/*
 * How long to measure the counter for, and how long to then let it run
 * while its interrupts are counted, in microseconds of TSC time.
 *
 * The ruler is the TSC, not PIT interrupts.  This host delivers PIT
 * interrupts in bursts, so ten of them can arrive in 90 ms and read the
 * counting rate 10% low -- straight into the reload count and every slice.
 * A counter the CPU reads cannot be hurried.  The PIT is still counted
 * alongside; the gap between the two is its delivery deficit.
 */
#define	LAPIC_CAL_US		100000	/* 100 ms                          */
#define	LAPIC_PROBE_US		200000	/* 200 ms                          */
#define	LAPIC_PROBE_HZ		100	/* rate the timer is asked to keep  */

/*
 * How far out the deadline that proves the deadline timer is set, and how
 * long it is given.  Delivery may be late, by a hypervisor's whole
 * scheduling delay; it may not be early.
 */
#define	LAPIC_DL_PROBE_US	2000
#define	LAPIC_DL_WAIT_US	100000

/* A timer silent this long has stopped, whatever its count says. */
#define	LAPIC_STALE_US		2000000

/*
 * How the timer is driven; lapic_timer_probe decides.
 *
 * COUNT: the APIC's own counter, reloaded by the chip each time it runs
 * out.  Nothing documents the clock it counts, so its rate is measured.
 *
 * DEADLINE: an interrupt when the TSC reaches the value in
 * IA32_TSC_DEADLINE.  Nothing to measure, the unit being the TSC's, and
 * one shot: each tick arms the next (lapic_deadline_next).
 */
enum lapic_timer_mode {
	LAPIC_TIMER_NONE,		/* none the probe would vouch for  */
	LAPIC_TIMER_COUNT,
	LAPIC_TIMER_DEADLINE
};

static volatile uint8_t	*lapic_va;		/* (c) xAPIC: the page     */
static uint64_t		 lapic_pa;		/* (c) 0 unless mapped     */
static bool		 lapic_ok;		/* (c)                     */
static bool		 lapic_x2;		/* (c) registers are MSRs  */

static enum lapic_timer_mode lapic_timer_mode;	/* (c) after the probe     */
static uint32_t		 lapic_hz;		/* (c) COUNT: ticks/s, /16 */

/*
 * Set once, by lapic_timer_start, while the timer is still masked, so no
 * ordering against the ISR is needed.  lapic_preempting is false during
 * lapic_timer_probe: its interrupts must not spend anybody's slice.
 * lapic_period is one tick in the timer's own unit: counter ticks, or TSC
 * cycles.
 */
static bool		 lapic_preempting;	/* (c) after timer_start   */
static unsigned int	 lapic_tick_hz;		/* (c) rate it now keeps   */
static uint64_t		 lapic_period;		/* (c)                     */
static uint64_t		 lapic_start_pit;	/* (c) PIT at the handover */

static bool	lapic_count_probe(void);
static bool	lapic_deadline_probe(void);
static void	lapic_deadline_next(struct cpu *cp, uint64_t now);
static bool	lapic_icr_idle(void);
static bool	lapic_ipi_send(uint32_t apic_id, uint32_t cmd);
static bool	lapic_timer_arm(void);
static void	lapic_timer_isr(struct trapframe *tf);

/* ---- the registers ----------------------------------------------------- */

static inline uint32_t
lapic_read(unsigned int reg)
{

	if (lapic_x2)
		return ((uint32_t)rdmsr(MSR_X2APIC(reg)));
	return (*(volatile uint32_t *)(lapic_va + reg));
}

static inline void
lapic_write(unsigned int reg, uint32_t val)
{

	if (lapic_x2)
		wrmsr(MSR_X2APIC(reg), val);
	else
		*(volatile uint32_t *)(lapic_va + reg) = val;
}

static inline uint32_t
lapic_read_id(void)
{
	uint32_t	id;

	id = lapic_read(LAPIC_ID);
	return (lapic_x2 ? id : id >> LAPIC_XAPIC_ID_SHIFT);
}

/*
 * SDM 3A 11.5.4.1: in xAPIC mode the store that puts the timer's LVT entry
 * in deadline mode and a WRMSR that then arms it are not ordered against
 * each other, and MFENCE between them is what orders them.  In x2APIC mode
 * both are WRMSRs, which are.
 */
static inline void
lapic_lvt_sync(void)
{

	if (!lapic_x2)
		__asm __volatile("mfence" : : : "memory");
}

void
lapic_eoi(void)
{

	if (!lapic_ok)
		return;
	lapic_write(LAPIC_EOI, 0);
}

bool
lapic_present(void)
{

	return (lapic_ok);
}

uint32_t
lapic_id(void)
{

	if (!lapic_ok)
		return (0);
	return (lapic_read_id());
}

bool
lapic_addressable(uint32_t apic_id)
{

	if (lapic_x2)
		return (apic_id != LAPIC_X2APIC_ID_ALL);
	return (apic_id <= LAPIC_XAPIC_ID_MAX);
}

uint64_t
lapic_base_pa(void)
{

	return (lapic_pa);
}

/* ---- interrupt commands ------------------------------------------------ */

/*
 * xAPIC: wait, bounded, for the last interrupt command to leave.  False if
 * it never did; callers report that rather than retry.
 */
static bool
lapic_icr_idle(void)
{
	uint64_t	t0;

	if ((lapic_read(LAPIC_ICR_LO) & ICR_DELIVERY_PENDING) == 0)
		return (true);

	t0 = tsc_read();
	while ((lapic_read(LAPIC_ICR_LO) & ICR_DELIVERY_PENDING) != 0) {
		if (tsc_to_us(tsc_read() - t0) > LAPIC_ICR_WAIT_US)
			return (false);
		cpu_spinwait();
	}
	return (true);
}

/*
 * Send one interrupt command to the processor with this APIC id.
 *
 * x2APIC: destination and command are one register, and the write sends.
 *
 * xAPIC: they are two, the destination written first, and the pair is one
 * message only if nothing comes between the writes.  An interrupt there
 * could send a command of its own, or hand the CPU to another thread that
 * does, or bring this thread back on another processor -- and the command
 * would go to a destination it was never written for.  So interrupts are
 * off across the pair, and across the waits either side of it.
 */
static bool
lapic_ipi_send(uint32_t apic_id, uint32_t cmd)
{
	bool	sent;
	bool	s;

	/* An id the field cannot hold would reach whoever has its low bits. */
	if (!lapic_ok || !lapic_addressable(apic_id))
		return (false);

	if (lapic_x2) {
		wrmsr(MSR_X2APIC(LAPIC_ICR_LO),
		    ((uint64_t)apic_id << 32) | cmd);
		return (true);
	}

	s = intr_save_disable();
	sent = lapic_icr_idle();
	if (sent) {
		lapic_write(LAPIC_ICR_HI, apic_id << LAPIC_XAPIC_ID_SHIFT);
		lapic_write(LAPIC_ICR_LO, cmd);
		sent = lapic_icr_idle();
	}
	intr_restore(s);
	return (sent);
}

bool
lapic_ipi_init(uint32_t apic_id)
{

	/*
	 * Assert only.  The INIT de-assert is for the discrete 82489DX;
	 * integrated APICs ignore it.
	 */
	return (lapic_ipi_send(apic_id, ICR_MODE_INIT | ICR_LEVEL_ASSERT));
}

bool
lapic_ipi_startup(uint32_t apic_id, uint64_t tramp_pa)
{
	uint32_t	vec;

	/*
	 * STARTUP carries a page number in its low byte, so the trampoline
	 * must be page-aligned and below 0x100000.  Anything else is refused
	 * rather than started at a rounded-down address.
	 */
	if ((tramp_pa & 0xFFF) != 0 || (tramp_pa >> 12) > 0xFF)
		return (false);
	vec = (uint32_t)(tramp_pa >> 12);

	return (lapic_ipi_send(apic_id,
	    ICR_MODE_STARTUP | ICR_LEVEL_ASSERT | vec));
}

bool
lapic_ipi_nmi(uint32_t apic_id)
{

	return (lapic_ipi_send(apic_id, ICR_MODE_NMI | ICR_LEVEL_ASSERT));
}

bool
lapic_ipi_vector(uint32_t apic_id, uint8_t vec)
{

	/*
	 * Fixed delivery, physical destination, edge triggered: every field
	 * zero but the vector and the assert bit.
	 */
	if (vec < INTR_LOCAL_BASE)
		return (false);

	return (lapic_ipi_send(apic_id, ICR_LEVEL_ASSERT | (uint32_t)vec));
}

/* ---- bring-up ---------------------------------------------------------- */

bool
lapic_init(void)
{
	const char	*how;
	uint64_t	 base;
	uint64_t	 pa;

	if (!cpu_has(CPUFEAT_APIC)) {
		kprintf("lapic: this CPU reports no local APIC -- "
		    "staying on the 8259 alone\n");
		return (false);
	}

	/*
	 * The mode, for this CPU and every other.  One the firmware already
	 * put in x2APIC mode stays there: it did so because some processor's
	 * id needs it.  Otherwise x2APIC is asked for where CPUID offers it,
	 * and the answer may be no -- a hypervisor can show the host's CPUID
	 * bit over a virtual APIC that has no such mode -- so the write that
	 * asks is one that can be refused.
	 */
	how  = NULL;
	base = rdmsr(MSR_APIC_BASE);
	if ((base & APIC_BASE_EXTD) != 0) {
		lapic_x2 = true;
		how = "as the firmware left it";
	} else if (LAPIC_USE_X2APIC && cpu_has(CPUFEAT_X2APIC)) {
		/* From xAPIC enabled, the one state it is entered from. */
		if ((base & APIC_BASE_EN) == 0) {
			base |= APIC_BASE_EN;
			wrmsr(MSR_APIC_BASE, base);
		}
		if (!wrmsr_safe(MSR_APIC_BASE, base | APIC_BASE_EXTD)) {
			kprintf("lapic: CPUID offers x2APIC and the switch to it "
			    "was refused (#GP) -- staying in xAPIC mode\n");
		} else if ((rdmsr(MSR_APIC_BASE) & APIC_BASE_EXTD) == 0) {
			/* Or dropped without a word: the MSRs would not be there. */
			kprintf("lapic: CPUID offers x2APIC and the switch to it "
			    "did not take -- staying in xAPIC mode\n");
		} else {
			lapic_x2 = true;
			how = "entered here";
		}
	}

	if (lapic_x2) {
		kprintf("lapic: x2APIC mode, %s -- the registers are MSRs, an "
		    "id is 32 bits\n", how);
	} else {
		pa = base & APIC_BASE_ADDR_MASK;

		/*
		 * Mapped identity and uncacheable.  The identity VA is free:
		 * the kernel map covers the low gigabyte and ring 3 the one
		 * above, while the APIC sits near the top of the 32-bit
		 * range.  Uncacheable because these are device registers; a
		 * cached read of the timer's current count would repeat the
		 * first answer.
		 */
		if (!pmap_kenter(pa, pa,
		    VM_PROT_READ | VM_PROT_WRITE | PMAP_NOCACHE)) {
			kprintf("lapic: could not map registers at 0x%llx\n",
			    (unsigned long long)pa);
			return (false);
		}
		lapic_va = (volatile uint8_t *)(uintptr_t)pa;
		lapic_pa = pa;
	}
	lapic_ok = true;

	lapic_init_cpu();
	return (true);
}

void
lapic_init_cpu(void)
{
	struct cpu	*cp;
	uint64_t	 base;
	uint32_t	 id;
	uint32_t	 ver;

	if (!lapic_ok)
		return;

	/*
	 * The mode first: every register below is reached through it.  The
	 * boot CPU is already in it.  x2APIC is entered from xAPIC enabled and
	 * from nowhere else, hence two writes (SDM 3A 11.12.5); and it is left
	 * only by switching the APIC off, which nothing here does, so a CPU
	 * found in it when the boot CPU is not cannot follow.
	 */
	base = rdmsr(MSR_APIC_BASE);
	if (!lapic_x2 && (base & APIC_BASE_EXTD) != 0)
		panic("cpu %u: its APIC is in x2APIC mode and the boot CPU's "
		    "is not", cpu_id());
	/* Enabled out of reset; checked anyway, not trusting firmware. */
	if ((base & APIC_BASE_EN) == 0) {
		base |= APIC_BASE_EN;
		wrmsr(MSR_APIC_BASE, base);
	}
	if (lapic_x2 && (base & APIC_BASE_EXTD) == 0)
		wrmsr(MSR_APIC_BASE, base | APIC_BASE_EXTD);

	ver = lapic_read(LAPIC_VERSION);

	/*
	 * Accept every priority.  TPR is zero out of reset on the boot CPU,
	 * but an AP's need not be, and a non-zero TPR silently holds off
	 * everything below it.
	 */
	lapic_write(LAPIC_TPR, 0);

	/*
	 * The two legacy pins, before the enable.  LINT0 carries the 8259's
	 * output and LINT1 the NMI line; both are masked out of reset, and
	 * enabling the APIC with them masked cuts off the PIT, keyboard and
	 * disk at once.  ExtINT means "ask the 8259 for the vector", which
	 * keeps the legacy interrupt path working unchanged.  Written
	 * unconditionally, not trusting what firmware left.
	 *
	 * ExtINT on the boot CPU only: the one 8259 is routed to one LINT0,
	 * and an AP claiming it too could take the same IRQ.  Every CPU
	 * wants its own NMI pin.
	 */
	if (cpu_id() == 0)
		lapic_write(LAPIC_LVT_LINT0, LVT_DELIVERY_EXTINT);
	else
		lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
	lapic_write(LAPIC_LVT_LINT1, LVT_DELIVERY_NMI);

	/* Nothing to run yet: the timer stays masked until it is proven. */
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	lapic_write(LAPIC_LVT_ERROR, LVT_MASKED);

	/*
	 * Software-enable, and name the spurious vector: what the CPU takes
	 * when an interrupt is withdrawn between arbitration and acknowledge.
	 * The dispatcher counts it and sends no EOI -- there is no in-service
	 * bit behind it.
	 */
	lapic_write(LAPIC_SVR, INTR_VEC_SPURIOUS | LAPIC_SVR_ENABLE);

	/*
	 * The id from the register replaces the one recorded earlier (CPUID
	 * in cpu_bsp_init on the boot CPU, the MADT via cpu_register on an
	 * AP).  A disagreement means the APICs were renumbered; say so.
	 */
	cp = curcpu();
	id = lapic_read_id();
	if (cp->cp_lapic_id != id)
		kprintf("lapic: *** this processor was expected to be %u, the "
		    "APIC's own register says %u ***\n",
		    (unsigned int)cp->cp_lapic_id, (unsigned int)id);
	cp->cp_lapic_id = id;

	if (lapic_x2)
		kprintf("lapic: id=%u version=0x%02x, %u LVT entries, x2APIC, "
		    "legacy pins wired\n", (unsigned int)id,
		    (unsigned int)(ver & 0xFF),
		    (unsigned int)(((ver >> 16) & 0xFF) + 1));
	else
		kprintf("lapic: id=%u version=0x%02x, %u LVT entries, "
		    "regs at 0x%llx (uncached), legacy pins wired\n",
		    (unsigned int)id, (unsigned int)(ver & 0xFF),
		    (unsigned int)(((ver >> 16) & 0xFF) + 1),
		    (unsigned long long)lapic_pa);
}

/* ---- the timer --------------------------------------------------------- */

/*
 * A deadline is spent when it fires; arm the next.  It is one period after
 * the last was due, not after it was taken, so an interrupt taken late
 * moves no tick after it and the rate holds over any span.
 *
 * Unless a whole period or more is already gone -- the host stalled the
 * guest, or interrupts were off that long.  Those ticks are skipped and
 * counted, not delivered in a burst that would spend a slice in no time.
 * What is armed may still be in the past by the time the write lands; such
 * a deadline fires at once, so none is lost.
 *
 * The timer's is the highest vector in use, so once pending it waits only
 * for RFLAGS.IF: how late it was taken is how long this CPU had interrupts
 * off, plus, in a guest, however long the host kept the CPU.  The longest
 * is kept.
 */
static void
lapic_deadline_next(struct cpu *cp, uint64_t now)
{
	uint64_t	next;
	uint64_t	gone;

	if (now > cp->cp_timer_deadline &&
	    now - cp->cp_timer_deadline > cp->cp_timer_late)
		cp->cp_timer_late = now - cp->cp_timer_deadline;

	next = cp->cp_timer_deadline + lapic_period;
	if (next <= now) {
		gone = (now - next) / lapic_period + 1;
		cp->cp_timer_missed += gone;
		next += gone * lapic_period;
	}
	cp->cp_timer_deadline = next;
	wrmsr(MSR_TSC_DEADLINE, next);
}

static void
lapic_timer_isr(struct trapframe *tf)
{
	struct cpu	*cp;
	uint64_t	 now;

	(void)tf;

	/* Per-CPU, so the report's per-CPU tick rate is honest. */
	cp  = curcpu();
	now = tsc_read();
	__atomic_store_n(&cp->cp_timer_last, now, __ATOMIC_RELAXED);
	__atomic_add_fetch(&cp->cp_timer_ticks, 1, __ATOMIC_RELAXED);

	/* Zero while the probe sets its own deadline, or none are used. */
	if (cp->cp_timer_deadline != 0)
		lapic_deadline_next(cp, now);

	/*
	 * Debit the slice of whatever runs on this CPU, once this timer owns
	 * the job; the one PIT could only ever charge one CPU.
	 *
	 * Not gated on preempt_is_enabled: the gate belongs at the schedule
	 * point, so a critical section that ends later still owes the
	 * reschedule earned here.
	 */
	if (lapic_preempting && preempt_quantum_tick())
		preempt_resched_request();
}

/*
 * Is there a deadline timer, and does it deliver?  CPUID is asked first
 * and not believed (lapic.h): the LVT entry must hold the mode, and one
 * deadline must arrive, not before it was due.  The arrival proves the
 * mode, the MSR, the vector, the gate, the dispatcher and the EOI at once.
 *
 * "No" has two spellings.  An xAPIC without the mode drops the bit from the
 * store.  An x2APIC without it refuses the write, a mode it does not have
 * being a reserved bit there, and the deadline MSR may be missing in either;
 * so those writes are ones that can be refused.
 */
static bool
lapic_deadline_probe(void)
{
	struct cpu	*cp;
	uint64_t	 due;
	uint64_t	 seen;
	uint64_t	 t0;
	uint32_t	 lvt;
	bool		 held;
	bool		 fired;

	if (!LAPIC_USE_TSC_DEADLINE || !cpu_has(CPUFEAT_TSCDL))
		return (false);

	/* Preemption off so `cp' stays this CPU; interrupts on to take it. */
	preempt_disable();
	cp = curcpu();
	__atomic_store_n(&cp->cp_timer_ticks, 0, __ATOMIC_RELAXED);

	lvt = INTR_VEC_TIMER | LVT_DELIVERY_FIXED | LVT_TIMER_DEADLINE;
	if (lapic_x2) {
		held = wrmsr_safe(MSR_X2APIC(LAPIC_LVT_TIMER), lvt);
	} else {
		lapic_write(LAPIC_LVT_TIMER, lvt);
		lapic_lvt_sync();
		held = true;
	}
	held = held && (lapic_read(LAPIC_LVT_TIMER) & LVT_TIMER_MODE) ==
	    LVT_TIMER_DEADLINE;

	t0    = tsc_read();
	due   = t0 + tsc_from_us(LAPIC_DL_PROBE_US);
	seen  = 0;
	fired = false;
	held  = held && wrmsr_safe(MSR_TSC_DEADLINE, due);
	if (held) {
		while (__atomic_load_n(&cp->cp_timer_ticks,
		    __ATOMIC_RELAXED) == 0 &&
		    tsc_to_us(tsc_read() - t0) < LAPIC_DL_WAIT_US)
			cpu_spinwait();
		wrmsr(MSR_TSC_DEADLINE, 0);	/* one that never fired */
		fired = __atomic_load_n(&cp->cp_timer_ticks,
		    __ATOMIC_RELAXED) != 0;
		seen  = __atomic_load_n(&cp->cp_timer_last, __ATOMIC_RELAXED);
	}
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	preempt_enable();

	if (!held) {
		kprintf("lapic: CPUID offers a TSC-deadline timer and the APIC "
		    "will not be put in that mode -- using the counter\n");
		return (false);
	}
	if (!fired) {
		kprintf("lapic: CPUID offers a TSC-deadline timer and a "
		    "deadline %u us out had not arrived after %u ms -- using "
		    "the counter\n", (unsigned int)LAPIC_DL_PROBE_US,
		    (unsigned int)(LAPIC_DL_WAIT_US / 1000));
		return (false);
	}
	if (seen < due) {
		kprintf("lapic: a TSC deadline fired %llu cycle(s) before it "
		    "was due -- using the counter\n",
		    (unsigned long long)(due - seen));
		return (false);
	}

	kprintf("lapic: timer runs on TSC deadlines -- one set %u us out "
	    "arrived %llu us after it was due\n",
	    (unsigned int)LAPIC_DL_PROBE_US,
	    (unsigned long long)tsc_to_us(seen - due));
	return (true);
}

/*
 * The counter: measure its rate, then run it briefly and count what is
 * delivered.  False if the rate could not be measured or nothing came.
 */
static bool
lapic_count_probe(void)
{
	struct cpu	*cp;
	uint64_t	 c0;
	uint64_t	 cal_us;
	uint64_t	 probe_us;
	uint64_t	 pit0;
	uint64_t	 fired;
	uint32_t	 remaining;
	uint32_t	 elapsed;
	uint32_t	 want;

	/*
	 * Preemption off across both halves.  Not needed for the ratio --
	 * being descheduled would not skew it -- but the windows span several
	 * quanta, and the loops should measure what they asked for.
	 * Interrupts stay on: the second half counts them arriving.
	 */
	preempt_disable();
	cp = curcpu();

	/*
	 * Calibration: count down from the top with the timer masked and
	 * read the counter against elapsed TSC time -- as measured, not as
	 * requested, since the loop can only overshoot.
	 */
	lapic_write(LAPIC_TIMER_DCR, LAPIC_DCR_DIV16);
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	lapic_write(LAPIC_TIMER_ICR, 0xFFFFFFFFu);

	c0 = tsc_read();
	while (tsc_to_us(tsc_read() - c0) < LAPIC_CAL_US)
		cpu_spinwait();
	remaining = lapic_read(LAPIC_TIMER_CCR);
	cal_us = tsc_to_us(tsc_read() - c0);

	lapic_write(LAPIC_TIMER_ICR, 0);	/* stop counting */

	elapsed = 0xFFFFFFFFu - remaining;
	if (cal_us == 0) {
		preempt_enable();
		kprintf("lapic: timer unmeasured -- no time passed\n");
		return (false);
	}
	lapic_hz = (uint32_t)(((uint64_t)elapsed * 1000000) / cal_us);

	/*
	 * Delivery: run periodic at LAPIC_PROBE_HZ and count what arrives.
	 * A single count needs the mapping, enable, LVT, vector, IDT gate and
	 * dispatcher all to be right.
	 *
	 * The LVT entry, then the count.  A write that changes the timer's
	 * mode disarms it and clears the count (SDM 3A 11.5.4), so a count
	 * written first is thrown away by the write that makes it periodic.
	 * QEMU keeps it; Bochs, like the hardware, delivers nothing.
	 */
	__atomic_store_n(&cp->cp_timer_ticks, 0, __ATOMIC_RELAXED);

	lapic_write(LAPIC_LVT_TIMER,
	    INTR_VEC_TIMER | LVT_DELIVERY_FIXED | LVT_TIMER_PERIODIC);
	lapic_write(LAPIC_TIMER_ICR, lapic_hz / LAPIC_PROBE_HZ);

	c0 = tsc_read();
	pit0 = pit_ticks();
	while (tsc_to_us(tsc_read() - c0) < LAPIC_PROBE_US)
		cpu_spinwait();
	probe_us = tsc_to_us(tsc_read() - c0);
	pit0 = pit_ticks() - pit0;

	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	lapic_write(LAPIC_TIMER_ICR, 0);

	fired = __atomic_load_n(&cp->cp_timer_ticks, __ATOMIC_RELAXED);
	preempt_enable();

	want = (uint32_t)((probe_us * LAPIC_PROBE_HZ) / 1000000);

	kprintf("lapic: timer counts at %u kHz (input / %u), "
	    "measured against the TSC over %llu us\n",
	    (unsigned int)(lapic_hz / 1000), (unsigned int)LAPIC_DIVISOR,
	    (unsigned long long)cal_us);

	/*
	 * A tally, not an assertion: a count over an uncontrolled window is a
	 * gauge.  Only zero, which no load explains, is called out -- and is
	 * not vouched for: the slice stays with the PIT, which does tick,
	 * rather than go to a timer that was not seen to.
	 */
	kprintf("lapic: timer delivered %llu interrupt(s) at %u Hz, "
	    "want about %u (the PIT delivered %llu)%s\n",
	    (unsigned long long)fired, (unsigned int)LAPIC_PROBE_HZ, want,
	    (unsigned long long)pit0,
	    fired == 0 ? "  *** NOTHING ARRIVED ***" : "");
	return (fired != 0);
}

void
lapic_timer_probe(void)
{

	if (!lapic_ok)
		return;

	if (tsc_hz() == 0) {
		kprintf("lapic: timer unmeasured -- the TSC is not "
		    "calibrated\n");
		return;
	}

	intr_install_local(INTR_VEC_TIMER, "apic-timer", lapic_timer_isr);

	/* The deadline timer first: it needs no measuring, only proving. */
	if (lapic_deadline_probe())
		lapic_timer_mode = LAPIC_TIMER_DEADLINE;
	else if (lapic_count_probe())
		lapic_timer_mode = LAPIC_TIMER_COUNT;
}

/*
 * Start this CPU's timer ticking every lapic_period, and its clock for the
 * report.  The LVT entry before the write that starts the timer, in either
 * mode: the mode change would disarm one already started.  Interrupts off:
 * the block read is this CPU's, and no tick lands between a deadline being
 * noted and being armed.
 */
static bool
lapic_timer_arm(void)
{
	struct cpu	*cp;
	bool		 s;

	if (!lapic_ok || lapic_period == 0)
		return (false);

	s  = intr_save_disable();
	cp = curcpu();
	__atomic_store_n(&cp->cp_timer_ticks, 0, __ATOMIC_RELAXED);
	cp->cp_timer_missed = 0;
	cp->cp_timer_late   = 0;
	cp->cp_timer_start  = tsc_read();
	__atomic_store_n(&cp->cp_timer_last, cp->cp_timer_start,
	    __ATOMIC_RELAXED);

	if (lapic_timer_mode == LAPIC_TIMER_DEADLINE) {
		lapic_write(LAPIC_LVT_TIMER,
		    INTR_VEC_TIMER | LVT_DELIVERY_FIXED | LVT_TIMER_DEADLINE);
		lapic_lvt_sync();
		cp->cp_timer_deadline = cp->cp_timer_start + lapic_period;
		wrmsr(MSR_TSC_DEADLINE, cp->cp_timer_deadline);
	} else {
		lapic_write(LAPIC_TIMER_DCR, LAPIC_DCR_DIV16);
		lapic_write(LAPIC_LVT_TIMER,
		    INTR_VEC_TIMER | LVT_DELIVERY_FIXED | LVT_TIMER_PERIODIC);
		lapic_write(LAPIC_TIMER_ICR, (uint32_t)lapic_period);
	}
	intr_restore(s);

	return (true);
}

/*
 * The same timer on an AP, after the hand-over, driven as the boot CPU's
 * is and at its period.  That assumes every CPU's counter runs off one
 * clock and every TSC at one rate; lapic_timer_report checks it, printing
 * each CPU's delivered rate.
 */
bool
lapic_timer_start_ap(void)
{

	if (!lapic_preempting)
		return (false);
	return (lapic_timer_arm());
}

bool
lapic_timer_start(void)
{
	uint64_t	period;
	unsigned int	hz;

	if (!lapic_ok || lapic_timer_mode == LAPIC_TIMER_NONE)
		return (false);

	/*
	 * The PIT's rate.  The slice is PREEMPT_QUANTUM_TICKS ticks, tuned
	 * against a 100 Hz tick; another rate here would silently change the
	 * quantum without touching the constant that expresses it.
	 */
	hz = pit_hz();
	if (hz == 0)
		return (false);

	/* Checked first: the hand-over below is one-way. */
	period = lapic_timer_mode == LAPIC_TIMER_DEADLINE ?
	    tsc_hz() / hz : lapic_hz / hz;
	if (period == 0) {
		kprintf("lapic: %u Hz is faster than this timer can count "
		    "-- preemption stays with the PIT\n", hz);
		return (false);
	}

	/*
	 * The hand-over.  Exactly one timer may debit the slice; two would
	 * silently halve the quantum.  So the PIT is relieved before this
	 * timer is unmasked: the gap costs at most one tick of one slice.
	 *
	 * The PIT keeps ticking: timeouts and busy-sleeps are counted in its
	 * ticks.  It stops debiting, not ticking.
	 */
	pit_release_preempt();

	lapic_tick_hz = hz;
	lapic_period = period;
	lapic_preempting = true;
	lapic_start_pit = pit_ticks();

	if (!lapic_timer_arm()) {
		lapic_preempting = false;
		kprintf("lapic: could not arm the timer -- preemption stays "
		    "with the PIT\n");
		return (false);
	}

	kprintf("lapic: timer %s at %u Hz (%llu %s per tick), this CPU "
	    "debits its own slice now -- %u tick(s), %u ms\n",
	    lapic_timer_mode == LAPIC_TIMER_DEADLINE ? "on TSC deadlines" :
	    "periodic", hz, (unsigned long long)period,
	    lapic_timer_mode == LAPIC_TIMER_DEADLINE ? "cycles" : "counts",
	    (unsigned int)PREEMPT_QUANTUM_TICKS,
	    (unsigned int)(PREEMPT_QUANTUM_TICKS * 1000 / hz));

	return (true);
}

bool
lapic_timer_preempting(void)
{

	return (lapic_preempting);
}

void
lapic_timer_report(void)
{
	const char	*shout;
	struct cpu	*cp;
	uint64_t	 now;
	uint64_t	 last;
	uint64_t	 ticks;
	uint64_t	 pit;
	uint64_t	 us;
	uint64_t	 rate;
	uint64_t	 slice_us;
	unsigned int	 i;

	if (!lapic_preempting)
		return;

	now = tsc_read();
	pit = pit_ticks() - lapic_start_pit;

	/*
	 * One line per CPU: the slice is a per-CPU fact, and a timer that
	 * never started, runs at the wrong rate or has stopped shows up here
	 * and nowhere else.  A one-shot timer stops for good if one of its
	 * interrupts is lost, the next being armed from the last; a count
	 * that merely looks low would not say so.  Another CPU's TSC is read
	 * against this one's, taken to agree as everywhere in this kernel.
	 */
	for (i = 0; i < cpu_present_count(); i++) {
		cp = &cpus[i];
		if (cp->cp_timer_start == 0)
			continue;
		ticks = __atomic_load_n(&cp->cp_timer_ticks,
		    __ATOMIC_RELAXED);
		last = __atomic_load_n(&cp->cp_timer_last, __ATOMIC_RELAXED);
		us = tsc_to_us(now - cp->cp_timer_start);
		if (us == 0)
			continue;
		rate     = ticks * 1000000 / us;
		slice_us = ticks == 0 ? 0 :
		    (uint64_t)PREEMPT_QUANTUM_TICKS * us / ticks;
		shout = "";
		if (ticks == 0)
			shout = "  *** THE SLICE IS UNCHARGED ***";
		else if (last < now && tsc_to_us(now - last) > LAPIC_STALE_US)
			shout = "  *** IT HAS STOPPED TICKING ***";
		if (lapic_timer_mode != LAPIC_TIMER_DEADLINE) {
			kprintf("lapic: cpu %u ticked %llu in %llu ms -- %llu "
			    "Hz of %u asked, slice %llu us%s\n", i,
			    (unsigned long long)ticks,
			    (unsigned long long)(us / 1000),
			    (unsigned long long)rate, lapic_tick_hz,
			    (unsigned long long)slice_us, shout);
			continue;
		}
		/*
		 * A deadline knows when it was due, so the ticks that never
		 * came are counted, not guessed from the rate: taken and
		 * skipped together are the periods that went by.
		 */
		kprintf("lapic: cpu %u ticked %llu in %llu ms -- %llu Hz of %u "
		    "asked, slice %llu us; %llu skipped, a period or more "
		    "late, the latest taken %llu us after it was due%s\n", i,
		    (unsigned long long)ticks, (unsigned long long)(us / 1000),
		    (unsigned long long)rate, lapic_tick_hz,
		    (unsigned long long)slice_us,
		    (unsigned long long)cp->cp_timer_missed,
		    (unsigned long long)tsc_to_us(cp->cp_timer_late), shout);
	}

	/*
	 * And the PIT beside them, over the same TSC time: it is delivered
	 * and can fall behind (see LAPIC_CAL_US), and the gap is its deficit.
	 */
	us = tsc_to_us(now - cpus[0].cp_timer_start);
	if (us == 0)
		return;
	kprintf("lapic: the PIT ticked %llu over the same %llu ms -- %llu Hz "
	    "of the %u it keeps\n", (unsigned long long)pit,
	    (unsigned long long)(us / 1000),
	    (unsigned long long)(pit * 1000000 / us), lapic_tick_hz);
}
