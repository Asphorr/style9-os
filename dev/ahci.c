/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ahci.h"
#include "clock.h"
#include "disk.h"
#include "intr.h"
#include "kmem.h"
#include "kprintf.h"
#include "panic.h"
#include "pci.h"
#include "pmm.h"
#include "port.h"
#include "sched.h"
#include "spinlock.h"
#include "task.h"
#include "thread.h"
#include "tsc.h"

/* ---- registers (AHCI 1.3.1, section 3) ---------------------------------- */

#define	AHCI_CAP		0x00
#define	AHCI_GHC		0x04
#define	AHCI_IS			0x08
#define	AHCI_PI			0x0C
#define	AHCI_VS			0x10
#define	AHCI_CAP2		0x24
#define	AHCI_BOHC		0x28

#define	AHCI_CAP_NP(c)		((c) & 0x1F)
#define	AHCI_CAP_NCS(c)		(((c) >> 8) & 0x1F)
#define	AHCI_CAP_SAM		(1u << 18)
#define	AHCI_CAP_SSS		(1u << 27)
#define	AHCI_CAP_SNCQ		(1u << 30)
#define	AHCI_CAP_S64A		(1u << 31)
#define	AHCI_CAP2_BOH		(1u << 0)
#define	AHCI_GHC_HR		(1u << 0)
#define	AHCI_GHC_IE		(1u << 1)
#define	AHCI_GHC_AE		(1u << 31)
#define	AHCI_BOHC_BOS		(1u << 0)
#define	AHCI_BOHC_OOS		(1u << 1)
#define	AHCI_BOHC_BB		(1u << 4)

#define	AHCI_PORT(n)		(0x100u + (n) * 0x80u)
#define	AHCI_P_CLB		0x00
#define	AHCI_P_CLBU		0x04
#define	AHCI_P_FB		0x08
#define	AHCI_P_FBU		0x0C
#define	AHCI_P_IS		0x10
#define	AHCI_P_IE		0x14
#define	AHCI_P_CMD		0x18
#define	AHCI_P_TFD		0x20
#define	AHCI_P_SIG		0x24
#define	AHCI_P_SSTS		0x28
#define	AHCI_P_SCTL		0x2C
#define	AHCI_P_SERR		0x30
#define	AHCI_P_SACT		0x34
#define	AHCI_P_CI		0x38

/* PxIS / PxIE. */
#define	AHCI_IX_DHR		(1u << 0)	/* D2H register FIS        */
#define	AHCI_IX_PS		(1u << 1)	/* PIO setup FIS           */
#define	AHCI_IX_DS		(1u << 2)	/* DMA setup FIS           */
#define	AHCI_IX_SDB		(1u << 3)	/* set device bits (NCQ)   */
#define	AHCI_IX_UF		(1u << 4)	/* unknown FIS             */
#define	AHCI_IX_DP		(1u << 5)	/* a PRD with I set done   */
#define	AHCI_IX_PC		(1u << 6)	/* port connect change     */
#define	AHCI_IX_PRC		(1u << 22)	/* PhyRdy change           */
#define	AHCI_IX_OF		(1u << 24)	/* overflow                */
#define	AHCI_IX_INF		(1u << 26)	/* interface non-fatal     */
#define	AHCI_IX_IF		(1u << 27)	/* interface fatal         */
#define	AHCI_IX_HBD		(1u << 28)	/* host bus data error     */
#define	AHCI_IX_HBF		(1u << 29)	/* host bus fatal          */
#define	AHCI_IX_TFE		(1u << 30)	/* task file error         */
#define	AHCI_IX_ERR		(AHCI_IX_OF | AHCI_IX_IF | AHCI_IX_HBD | \
				 AHCI_IX_HBF | AHCI_IX_TFE)
/*
 * UF, PC and PRC are left off: they mirror PxSERR bits and clear only with
 * them, so enabled they would fire until somebody did that.  Hot plug is
 * not driven; a vanished disk shows as a command that times out.
 */
#define	AHCI_IX_ENABLE		(AHCI_IX_DHR | AHCI_IX_PS | AHCI_IX_DS | \
				 AHCI_IX_SDB | AHCI_IX_DP | AHCI_IX_ERR)

/* PxCMD. */
#define	AHCI_PCMD_ST		(1u << 0)
#define	AHCI_PCMD_SUD		(1u << 1)
#define	AHCI_PCMD_POD		(1u << 2)
#define	AHCI_PCMD_FRE		(1u << 4)
#define	AHCI_PCMD_FR		(1u << 14)
#define	AHCI_PCMD_CR		(1u << 15)
#define	AHCI_PCMD_CPD		(1u << 20)

#define	AHCI_TFD_ERR		0x01
#define	AHCI_TFD_DRQ		0x08
#define	AHCI_TFD_BSY		0x80
#define	AHCI_SSTS_DET(s)	((s) & 0xF)
#define	AHCI_SSTS_DET_PHY	3		/* device there, phy up    */
#define	AHCI_SCTL_DET_INIT	1		/* COMRESET                */
#define	AHCI_SCTL_IPM_OFF	(3u << 8)	/* no partial, no slumber  */
#define	AHCI_SIG_ATA		0x00000101u
#define	AHCI_SIG_ATAPI		0xEB140101u

/* ATA commands. */
#define	ATA_IDENTIFY		0xEC
#define	ATA_READ_DMA		0xC8
#define	ATA_WRITE_DMA		0xCA
#define	ATA_READ_DMA_EXT	0x25
#define	ATA_WRITE_DMA_EXT	0x35
#define	ATA_READ_FPDMA		0x60
#define	ATA_WRITE_FPDMA		0x61
#define	ATA_FLUSH		0xE7
#define	ATA_FLUSH_EXT		0xEA
#define	ATA_DEV_LBA		0x40

/* ---- in-memory structures (AHCI 1.3.1, section 4.2) --------------------- */

#define	AHCI_SLOTS		32
#define	AHCI_PRD_MAX		248		/* table = one page        */
#define	AHCI_PRD_BYTES		((uint32_t)4 << 20)
#define	AHCI_FIS_H2D		0x27
#define	AHCI_FIS_H2D_LEN	5		/* dwords                  */
#define	AHCI_RFIS_D2H		0x40		/* offset in the FIS area  */

/* HARDWARE FORMAT.  Do not reorder fields. */
struct ahci_cmd_hdr {
	uint16_t		ch_flags;	/* CFL 4:0, W 6, PMP 15:12 */
	uint16_t		ch_prdtl;	/* PRD entries             */
	volatile uint32_t	ch_prdbc;	/* bytes the HBA moved     */
	uint32_t		ch_ctba;	/* table, 128-byte aligned */
	uint32_t		ch_ctbau;
	uint32_t		ch_reserved[4];
};

#define	AHCI_CH_WRITE		(1u << 6)

/* HARDWARE FORMAT.  Do not reorder fields. */
struct ahci_prd {
	uint32_t	pr_dba;			/* even address            */
	uint32_t	pr_dbau;
	uint32_t	pr_reserved;
	uint32_t	pr_dbc;			/* bytes - 1, odd; I = 31  */
};

/* HARDWARE FORMAT.  Do not reorder fields. */
struct ahci_cmd_table {
	uint8_t		ct_cfis[64];
	uint8_t		ct_acmd[16];
	uint8_t		ct_reserved[48];
	struct ahci_prd	ct_prd[AHCI_PRD_MAX];
};

_Static_assert(sizeof(struct ahci_cmd_hdr) == 32, "AHCI command header");
_Static_assert(sizeof(struct ahci_prd) == 16, "AHCI PRD entry");
_Static_assert(sizeof(struct ahci_cmd_table) == 4096,
    "a command table is one page");

/*
 * Waits.  A parked command looks at the port itself every slice, so a lost
 * interrupt costs that much; a command older than the timeout takes the
 * port through recovery.  Reset steps poll in naps.
 */
#define	AHCI_SLICE_MS		100
#define	AHCI_CMD_TIMEOUT_MS	10000
#define	AHCI_STOP_MS		500
#define	AHCI_LINK_MS		1000
#define	AHCI_READY_MS		5000
#define	AHCI_HR_MS		1000
#define	AHCI_SLOW_MS		3000	/* a wait this long is reported once */

/* Reissues of a command aborted by a recovery not of its own making. */
#define	AHCI_RETRIES		2

/* One call moves at most this much: 512 KiB fits the PRDT page by page. */
#define	AHCI_MAX_SECTORS	1024

_Static_assert((AHCI_MAX_SECTORS * 512) / 4096 + 1 <= AHCI_PRD_MAX,
    "a maximal request must fit the table even with no page contiguous");

#define	AHCI_MAX_HBA		4

/* sl_state */
#define	SL_FREE			0
#define	SL_OWNED		1	/* a request holds it, not issued  */
#define	SL_ISSUED		2	/* the HBA has it                  */
#define	SL_DONE			3
#define	SL_FAILED		4	/* the device said no              */
#define	SL_ABORTED		5	/* a recovery took it; reissue     */
#define	SL_TIMEDOUT		6

struct ahci_slot {
	struct thread		*volatile sl_waiter;	/* (l)             */
	struct ahci_cmd_table	*sl_table;	/* (c)                      */
	uint64_t		 sl_table_pa;	/* (c)                      */
	uint64_t		 sl_issued_ms;	/* (l)                      */
	uint32_t		 sl_tfd;	/* (l) PxTFD when it failed */
	uint32_t		 sl_state;	/* (l) SL_*                 */
	bool			 sl_queued;	/* (l) NCQ                  */
};

struct ahci_softc;

/*
 * A port with a disk.  (c) constant after attach; (l) ap_lock, which the
 * interrupt handler takes too; (a) atomic.
 */
struct ahci_port {
	struct disk		 ap_disk;	/* (c) dk_softc is this     */
	struct spinlock		 ap_lock;
	struct ahci_softc	*ap_sc;		/* (c)                      */
	volatile uint8_t	*ap_regs;	/* (c)                      */
	struct ahci_cmd_hdr	*ap_cl;		/* (c) command list         */
	uint64_t		 ap_mem_pa;	/* (c) list + FIS page      */
	uint64_t		 ap_n_cmd;	/* (a) commands issued      */
	uint64_t		 ap_n_ncq;	/* (a) ...of them queued    */
	uint64_t		 ap_n_intr;	/* (a) port interrupts      */
	uint64_t		 ap_n_polled;	/* (a) completions a deadline found */
	uint64_t		 ap_n_err;	/* (a) error interrupts     */
	uint64_t		 ap_n_recover;	/* (a)                      */
	uint64_t		 ap_n_retry;	/* (a) aborted, reissued    */
	uint64_t		 ap_n_slotwait;	/* (a) waits for a slot     */
	uint32_t		 ap_busy;	/* (l) slots taken          */
	uint32_t		 ap_issued;	/* (l) slots the HBA has    */
	uint32_t		 ap_ncq_out;	/* (l) ...of them queued    */
	uint32_t		 ap_err_is;	/* (l) what stopped it      */
	uint32_t		 ap_err_tfd;	/* (l)                      */
	uint32_t		 ap_err_serr;	/* (l)                      */
	unsigned int		 ap_nonq_wait;	/* (l) non-queued waiting   */
	unsigned int		 ap_peak;	/* (l) most queued at once  */
	unsigned int		 ap_num;	/* (c) port number          */
	unsigned int		 ap_nslots;	/* (c)                      */
	unsigned int		 ap_qdepth;	/* (c) NCQ depth, or 1      */
	bool			 ap_nonq_out;	/* (l) a non-queued one out */
	bool			 ap_recover;	/* (l) stopped; recover     */
	bool			 ap_recovering;	/* (l) a thread is at it    */
	bool			 ap_dead;	/* (l) recovery failed      */
	bool			 ap_ncq;	/* (c)                      */
	bool			 ap_lba48;	/* (c)                      */
	struct ahci_slot	 ap_slots[AHCI_SLOTS];
};

struct ahci_softc {
	struct pci_dev		*sc_dev;	/* (c)                      */
	volatile uint8_t	*sc_abar;	/* (c)                      */
	struct ahci_port	*sc_ports[32];	/* (c)                      */
	uint64_t		 sc_n_intr;	/* (a)                      */
	uint64_t		 sc_n_stray;	/* (a) not ours (INTx)      */
	uint32_t		 sc_cap;	/* (c)                      */
	uint32_t		 sc_pi;		/* (c)                      */
	unsigned int		 sc_unit;	/* (c)                      */
	unsigned int		 sc_nslots;	/* (c)                      */
	int			 sc_intr;	/* (c) PCI_INTR_*           */
};

static struct spinlock		 ahci_lock = SPINLOCK_INIT("ahci");
static struct ahci_softc	*ahci_units[AHCI_MAX_HBA];	/* (ahci_lock) */
static unsigned int		 ahci_n;			/* (ahci_lock) */

static int	ahci_disk_read(struct disk *, uint64_t lba, uint32_t count,
		    void *buf);
static int	ahci_disk_write(struct disk *, uint64_t lba, uint32_t count,
		    const void *buf);
static int	ahci_disk_sync(struct disk *);
static void	ahci_intr(void *arg);
static int	ahci_exec(struct ahci_port *ap, uint8_t cmd, uint64_t lba,
		    uint32_t count, void *buf, bool queued);

static const struct disk_ops	ahci_disk_ops = {
	.dko_read  = ahci_disk_read,
	.dko_write = ahci_disk_write,
	.dko_sync  = ahci_disk_sync,
};

/* ---- register access ---------------------------------------------------- */

static inline uint32_t
hba_rd(const struct ahci_softc *sc, unsigned int off)
{

	return (*(volatile uint32_t *)(sc->sc_abar + off));
}

static inline void
hba_wr(const struct ahci_softc *sc, unsigned int off, uint32_t v)
{

	*(volatile uint32_t *)(sc->sc_abar + off) = v;
}

static inline uint32_t
port_rd(const struct ahci_port *ap, unsigned int off)
{

	return (*(volatile uint32_t *)(ap->ap_regs + off));
}

static inline void
port_wr(const struct ahci_port *ap, unsigned int off, uint32_t v)
{

	*(volatile uint32_t *)(ap->ap_regs + off) = v;
}

/*
 * Poll `reg' until (value & mask) == want, napping between looks; true if
 * it got there within `ms'.  Thread context, no spinlock held.
 */
static bool
reg_wait(volatile uint8_t *regs, unsigned int off, uint32_t mask,
    uint32_t want, uint64_t ms)
{
	uint64_t	give_up;

	give_up = clock_uptime_ms() + ms;
	for (;;) {
		if ((*(volatile uint32_t *)(regs + off) & mask) == want)
			return (true);
		if (clock_uptime_ms() >= give_up)
			return (false);
		sched_nap_ms(1);
	}
}

static void
ahci_zero(void *p, size_t n)
{
	uint64_t	*w;
	size_t		 i;

	w = p;
	for (i = 0; i < n / 8; i++)
		w[i] = 0;
}

static unsigned int
popcount32(uint32_t v)
{
	unsigned int	n;

	for (n = 0; v != 0; v &= v - 1)
		n++;
	return (n);
}

/* ---- the port engine ---------------------------------------------------- */

/* Stop command processing; CI and SACT clear with it. */
static bool
port_stop_engine(struct ahci_port *ap)
{
	uint32_t	cmd;

	cmd = port_rd(ap, AHCI_P_CMD);
	if ((cmd & AHCI_PCMD_ST) != 0)
		port_wr(ap, AHCI_P_CMD, cmd & ~AHCI_PCMD_ST);
	return (reg_wait(ap->ap_regs, AHCI_P_CMD, AHCI_PCMD_CR, 0,
	    AHCI_STOP_MS));
}

/* Stop command processing and FIS receive; false if the port will not. */
static bool
port_stop(struct ahci_port *ap)
{
	uint32_t	cmd;

	if (!port_stop_engine(ap))
		return (false);
	cmd = port_rd(ap, AHCI_P_CMD);
	if ((cmd & AHCI_PCMD_FRE) != 0)
		port_wr(ap, AHCI_P_CMD, cmd & ~AHCI_PCMD_FRE);
	return (reg_wait(ap->ap_regs, AHCI_P_CMD, AHCI_PCMD_FR, 0,
	    AHCI_STOP_MS));
}

/*
 * FIS receive on, errors cleared, the device idle, then command processing
 * on.  ST may be set only with FRE on, CR clear and the device not busy
 * (AHCI 1.3.1, 10.3.1).
 */
static bool
port_start(struct ahci_port *ap)
{
	uint32_t	cmd;

	cmd = port_rd(ap, AHCI_P_CMD);
	port_wr(ap, AHCI_P_CMD, cmd | AHCI_PCMD_FRE);
	if (!reg_wait(ap->ap_regs, AHCI_P_CMD, AHCI_PCMD_FR, AHCI_PCMD_FR,
	    AHCI_STOP_MS))
		return (false);
	port_wr(ap, AHCI_P_SERR, 0xFFFFFFFFu);
	port_wr(ap, AHCI_P_IS, 0xFFFFFFFFu);
	if (!reg_wait(ap->ap_regs, AHCI_P_TFD, AHCI_TFD_BSY | AHCI_TFD_DRQ, 0,
	    AHCI_READY_MS))
		return (false);
	cmd = port_rd(ap, AHCI_P_CMD);
	port_wr(ap, AHCI_P_CMD, cmd | AHCI_PCMD_ST);
	return (true);
}

/* COMRESET (AHCI 1.3.1, 10.4.2): the device restarts and signs in again. */
static bool
port_comreset(struct ahci_port *ap)
{

	port_wr(ap, AHCI_P_SCTL, AHCI_SCTL_IPM_OFF | AHCI_SCTL_DET_INIT);
	sched_nap_ms(2);			/* at least 1 ms of it */
	port_wr(ap, AHCI_P_SCTL, AHCI_SCTL_IPM_OFF);
	if (!reg_wait(ap->ap_regs, AHCI_P_SSTS, 0xF, AHCI_SSTS_DET_PHY,
	    AHCI_LINK_MS))
		return (false);
	port_wr(ap, AHCI_P_SERR, 0xFFFFFFFFu);
	return (true);
}

/*
 * Bring a stopped port back: stopped and cleared, COMRESET if the device
 * is busy or still in error, or the first start fails, then started.
 * Thread context, ap_lock not held; the caller has marked the port
 * recovering, so nothing is issued meanwhile and the interrupt handler
 * completes nothing.
 *
 * A device left showing ERR reports it again on the next queued command's
 * completion (QEMU's does: NCQ never clears the status), so the reset is
 * not saved for BSY and DRQ alone.  FIS receive stays on throughout, or
 * the device's sign-in after the COMRESET would be lost and PxTFD stay
 * busy.
 */
static bool
port_reset(struct ahci_port *ap)
{
	uint32_t	tfd;

	if (!port_stop_engine(ap)) {
		if (!port_comreset(ap) || !port_stop_engine(ap))
			return (false);
	}
	port_wr(ap, AHCI_P_SERR, 0xFFFFFFFFu);
	port_wr(ap, AHCI_P_IS, 0xFFFFFFFFu);
	tfd = port_rd(ap, AHCI_P_TFD);
	if ((tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ | AHCI_TFD_ERR)) != 0 &&
	    !port_comreset(ap))
		return (false);
	if (port_start(ap))
		return (true);
	(void)port_stop_engine(ap);
	return (port_comreset(ap) && port_start(ap));
}

/* ---- completion --------------------------------------------------------- */

static void
slot_wake(struct ahci_slot *sl)
{
	struct thread	*w;

	w = sl->sl_waiter;
	sl->sl_waiter = NULL;
	if (w != NULL)
		sched_post_irq_wake(w);
}

/* Stop retiring; one of the waiters woken here recovers the port. */
static void
port_latch_error(struct ahci_port *ap, uint32_t is)
{
	unsigned int	s;

	if (!ap->ap_recover) {
		ap->ap_recover   = true;
		ap->ap_err_is    = is;
		ap->ap_err_tfd   = port_rd(ap, AHCI_P_TFD);
		ap->ap_err_serr  = port_rd(ap, AHCI_P_SERR);
		__atomic_fetch_add(&ap->ap_n_err, 1, __ATOMIC_RELAXED);
	}
	for (s = 0; s < ap->ap_nslots; s++) {
		if (ap->ap_slots[s].sl_state == SL_ISSUED)
			slot_wake(&ap->ap_slots[s]);
	}
}

/*
 * Retire what the HBA has finished and note errors.  Caller holds ap_lock;
 * from the interrupt handler and from a waiter whose slice ran out.
 *
 * PxIS is cleared before the command bits are read: a command that ends
 * after the read sets PxIS again and raises a new interrupt, where read in
 * the other order its status bit would be cleared unretired.  A failed
 * queued command keeps its SACT bit, so it never reads as finished.  A
 * failed non-queued one may lose its CI bit with the error (QEMU's does),
 * so its status decides: ERR in PxTFD is taken for the task-file error
 * whose interrupt may not have been read yet.  While a thread recovers,
 * the engine stop clears CI and SACT, so nothing is retired then.
 * Returns how many it retired.
 */
static unsigned int
port_service(struct ahci_port *ap)
{
	struct ahci_slot	*sl;
	uint32_t		 active;
	uint32_t		 finished;
	uint32_t		 is;
	unsigned int		 n;
	unsigned int		 s;

	is = port_rd(ap, AHCI_P_IS);
	if (is != 0)
		port_wr(ap, AHCI_P_IS, is);
	if (ap->ap_recovering)
		return (0);
	if ((is & AHCI_IX_ERR) != 0)
		port_latch_error(ap, is);
	if (ap->ap_recover)
		return (0);

	/* CI before SACT: a queued command drops CI first, then SACT. */
	active  = port_rd(ap, AHCI_P_CI);
	active |= port_rd(ap, AHCI_P_SACT);
	finished = ap->ap_issued & ~active;
	if (ap->ap_nonq_out && (finished & ~ap->ap_ncq_out) != 0 &&
	    (port_rd(ap, AHCI_P_TFD) & AHCI_TFD_ERR) != 0) {
		port_latch_error(ap, AHCI_IX_TFE);
		return (0);
	}
	n = 0;
	for (s = 0; finished != 0; s++, finished >>= 1) {
		if ((finished & 1) == 0)
			continue;
		sl = &ap->ap_slots[s];
		KASSERT(sl->sl_state == SL_ISSUED,
		    "ahci: a finished slot that was not issued");
		sl->sl_state = SL_DONE;
		ap->ap_issued &= ~(1u << s);
		if (sl->sl_queued)
			ap->ap_ncq_out &= ~(1u << s);
		else
			ap->ap_nonq_out = false;
		slot_wake(sl);
		n++;
	}
	return (n);
}

static void
ahci_intr(void *arg)
{
	struct ahci_softc	*sc;
	struct ahci_port	*ap;
	uint32_t		 is;
	unsigned int		 p;

	sc = arg;
	is = hba_rd(sc, AHCI_IS);
	if (is == 0) {
		__atomic_fetch_add(&sc->sc_n_stray, 1, __ATOMIC_RELAXED);
		return;
	}
	__atomic_fetch_add(&sc->sc_n_intr, 1, __ATOMIC_RELAXED);
	for (p = 0; p < 32; p++) {
		if ((is & (1u << p)) == 0)
			continue;
		ap = sc->sc_ports[p];
		if (ap == NULL) {
			/* A port without a disk: quiet it. */
			*(volatile uint32_t *)(sc->sc_abar + AHCI_PORT(p) +
			    AHCI_P_IS) = 0xFFFFFFFFu;
			continue;
		}
		__atomic_fetch_add(&ap->ap_n_intr, 1, __ATOMIC_RELAXED);
		spin_lock(&ap->ap_lock);
		(void)port_service(ap);
		spin_unlock(&ap->ap_lock);
	}
	/* Port bits after the ports: IS is a summary of PxIS. */
	hba_wr(sc, AHCI_IS, is);
}

/*
 * Recover a stopped port.  Caller holds ap_lock and found ap_recover set
 * and nobody at it; returns with ap_lock held, having dropped it for the
 * reset.  A non-queued command that the device failed fails; everything
 * else the HBA held is aborted for its owner to reissue.
 */
static void
port_recover(struct ahci_port *ap)
{
	struct ahci_slot	*sl;
	uint64_t		 now;
	uint32_t		 victims;
	uint32_t		 cause;
	uint32_t		 tfd;
	unsigned int		 s;
	bool			 ok;
	bool			 nonq_failed;

	ap->ap_recovering = true;
	victims = ap->ap_issued;
	cause   = ap->ap_err_is;
	tfd     = ap->ap_err_tfd;
	/*
	 * The device's own verdict on a lone non-queued command; a timeout,
	 * a host bus error, or anything that was queued is not that.
	 */
	nonq_failed = ap->ap_nonq_out && ap->ap_ncq_out == 0 &&
	    (cause & AHCI_IX_TFE) != 0;
	spin_unlock(&ap->ap_lock);

	kprintf("%s: port %u error -- is 0x%08x, status 0x%02x error 0x%02x, "
	    "serr 0x%08x, %u command(s) out; resetting\n",
	    ap->ap_disk.dk_name[0] != '\0' ? ap->ap_disk.dk_name : "ahci",
	    ap->ap_num, (unsigned)cause, (unsigned)(tfd & 0xFF),
	    (unsigned)((tfd >> 8) & 0xFF), (unsigned)ap->ap_err_serr,
	    popcount32(victims));
	ok = port_reset(ap);

	spin_lock(&ap->ap_lock);
	now = clock_uptime_ms();
	for (s = 0; s < ap->ap_nslots; s++) {
		if ((victims & (1u << s)) == 0)
			continue;
		sl = &ap->ap_slots[s];
		KASSERT(sl->sl_state == SL_ISSUED,
		    "ahci: a slot the HBA held changed during recovery");
		sl->sl_tfd = tfd;
		/* cause 0 is a timeout; only the late one timed out. */
		if (cause == 0 && now - sl->sl_issued_ms > AHCI_CMD_TIMEOUT_MS)
			sl->sl_state = SL_TIMEDOUT;
		else if (nonq_failed)
			sl->sl_state = SL_FAILED;
		else
			sl->sl_state = SL_ABORTED;
		/*
		 * Only what the HBA held is released here; a slot a request
		 * owns but has not issued keeps its claim.
		 */
		if (sl->sl_queued)
			ap->ap_ncq_out &= ~(1u << s);
		else
			ap->ap_nonq_out = false;
		slot_wake(sl);
	}
	ap->ap_issued    &= ~victims;
	ap->ap_err_is     = 0;
	ap->ap_recover    = false;
	ap->ap_recovering = false;
	if (!ok) {
		ap->ap_dead = true;
		kprintf("ahci%u: port %u did not come back -- its disk is "
		    "gone\n", ap->ap_sc->sc_unit, ap->ap_num);
	}
	__atomic_fetch_add(&ap->ap_n_recover, 1, __ATOMIC_RELAXED);
	(void)sched_wakeup(&ap->ap_busy);
}

/* ---- commands ----------------------------------------------------------- */

static void
fis_h2d(uint8_t *f, uint8_t cmd, uint64_t lba, uint16_t count,
    uint16_t features, uint8_t dev)
{

	f[0]  = AHCI_FIS_H2D;
	f[1]  = 0x80;			/* C: a command, not control */
	f[2]  = cmd;
	f[3]  = (uint8_t)features;
	f[4]  = (uint8_t)lba;
	f[5]  = (uint8_t)(lba >> 8);
	f[6]  = (uint8_t)(lba >> 16);
	f[7]  = dev;
	f[8]  = (uint8_t)(lba >> 24);
	f[9]  = (uint8_t)(lba >> 32);
	f[10] = (uint8_t)(lba >> 40);
	f[11] = (uint8_t)(features >> 8);
	f[12] = (uint8_t)count;
	f[13] = (uint8_t)(count >> 8);
	f[14] = 0;
	f[15] = 0;
	f[16] = 0;
	f[17] = 0;
	f[18] = 0;
	f[19] = 0;
}

/*
 * The scatter-gather list for `len' bytes at kernel address `buf': page by
 * page through the physical address, runs that are physically contiguous
 * merged.  Returns the entry count.  The disk layer keeps buffers even
 * (dk_align); every piece ends on a page or at the end, so each count is
 * even as the PRD requires.
 */
static unsigned int
build_prdt(struct ahci_cmd_table *ct, const void *buf, size_t len)
{
	struct ahci_prd	*pr;
	uintptr_t	 p;
	uintptr_t	 end;
	uint64_t	 pa;
	uint64_t	 next;
	uint32_t	 chunk;
	uint32_t	 run;
	unsigned int	 n;

	KASSERT(((uintptr_t)buf & 1) == 0 && (len & 1) == 0 && len != 0,
	    "ahci: a DMA buffer must be even");
	KASSERT((uint64_t)(uintptr_t)buf + len <= PMM_HARD_CAP_BYTES,
	    "ahci: a DMA buffer outside the identity map");

	n    = 0;
	run  = 0;
	next = 0;
	pr   = NULL;
	p    = (uintptr_t)buf;
	end  = p + len;
	while (p < end) {
		pa = pmm_pa_from_kva((const void *)p);
		chunk = (uint32_t)(PAGE_SIZE - (p & PAGE_MASK));
		if (chunk > end - p)
			chunk = (uint32_t)(end - p);
		if (pr != NULL && pa == next && run + chunk <= AHCI_PRD_BYTES) {
			run += chunk;
		} else {
			if (pr != NULL)
				pr->pr_dbc = run - 1;
			KASSERT(n < AHCI_PRD_MAX, "ahci: PRD table overflow");
			pr = &ct->ct_prd[n++];
			pr->pr_dba      = (uint32_t)pa;
			pr->pr_dbau     = (uint32_t)(pa >> 32);
			pr->pr_reserved = 0;
			run = chunk;
		}
		next = pa + chunk;
		p += chunk;
	}
	pr->pr_dbc = run - 1;
	return (n);
}

static bool
cmd_is_write(uint8_t cmd)
{

	return (cmd == ATA_WRITE_DMA || cmd == ATA_WRITE_DMA_EXT ||
	    cmd == ATA_WRITE_FPDMA);
}

/*
 * Whether a request may take a slot now.  Queued and non-queued commands
 * do not mix on the link: a non-queued one waits for the queue to drain,
 * and while it waits no queued one starts, so it cannot be starved.
 */
static bool
slot_ready(const struct ahci_port *ap, bool queued)
{

	if (ap->ap_recover || ap->ap_busy == (uint32_t)((1ull <<
	    ap->ap_nslots) - 1))
		return (false);
	if (queued)
		return (!ap->ap_nonq_out && ap->ap_nonq_wait == 0 &&
		    popcount32(ap->ap_ncq_out) < ap->ap_qdepth);
	return (!ap->ap_nonq_out && ap->ap_ncq_out == 0);
}

/*
 * Park on the port for a slice.  Caller holds ap_lock; returns with it.
 * `sl' is the slot whose completion wakes this thread, or NULL for a wait
 * for a slot (sched_wakeup on ap_busy).
 */
static void
port_park(struct ahci_port *ap, struct ahci_slot *sl)
{
	struct thread	*self;

	self = current_thread;
	if (sl != NULL)
		sl->sl_waiter = self;
	self->th_wake_deadline_ms = clock_uptime_ms() + AHCI_SLICE_MS;
	sched_add_timed_waiter(self);
	thread_block_release(THREAD_BLOCK_SLEEP,
	    sl != NULL ? (void *)sl : (void *)&ap->ap_busy, &ap->ap_lock);
	sched_remove_timed_waiter(self);
	spin_lock(&ap->ap_lock);
	if (sl != NULL && sl->sl_waiter == self)
		sl->sl_waiter = NULL;
}

/* The port's bookkeeping and registers, for a wait that is taking long. */
static void
port_dump(const struct ahci_port *ap, const char *why, uint8_t op)
{

	kprintf("ahci%u: port %u: command 0x%02x %s -- busy 0x%08x issued "
	    "0x%08x queued 0x%08x%s%s, %u non-queued waiting; ci 0x%08x sact "
	    "0x%08x is 0x%08x tfd 0x%04x\n", ap->ap_sc->sc_unit, ap->ap_num,
	    (unsigned)op, why, (unsigned)ap->ap_busy, (unsigned)ap->ap_issued,
	    (unsigned)ap->ap_ncq_out, ap->ap_nonq_out ? ", one non-queued out" :
	    "", ap->ap_recover ? ", recovery pending" : "", ap->ap_nonq_wait,
	    (unsigned)port_rd(ap, AHCI_P_CI), (unsigned)port_rd(ap, AHCI_P_SACT),
	    (unsigned)port_rd(ap, AHCI_P_IS),
	    (unsigned)(port_rd(ap, AHCI_P_TFD) & 0xFFFF));
}

/*
 * Run one ATA command on the port and wait for it.  `count' sectors at
 * `buf' (NULL for none; IDENTIFY's 512 bytes count as one).  Queued if
 * asked and the port does NCQ.  Returns 0 or a positive MACH_E_*.
 */
static int
ahci_exec(struct ahci_port *ap, uint8_t cmd, uint64_t lba, uint32_t count,
    void *buf, bool queued)
{
	struct ahci_cmd_hdr	*ch;
	struct ahci_slot	*sl;
	struct thread		*self;
	uint64_t		 flba;
	uint64_t		 t_wait;
	size_t			 len;
	uint32_t		 bit;
	uint32_t		 state;
	unsigned int		 nprd;
	unsigned int		 retries;
	unsigned int		 s;
	uint16_t		 features;
	uint16_t		 nsec;
	uint8_t			 dev;
	uint8_t			 op;
	int			 rv;
	bool			 slow;

	self = current_thread;
	/*
	 * The slot's waiter cell names this thread while it parks, and the
	 * port's interrupt wakes that name.  Kernel threads cannot be killed,
	 * and any other caller holds a mutex, so none retires mid-wait (see
	 * ata_wait_intr).
	 */
	KASSERT(self->th_task == kernel_task || self->th_mutex_depth > 0,
	    "ahci_exec: a killable thread would wait with nothing held");

	queued  = queued && ap->ap_ncq;
	len     = (size_t)count * DISK_SECTOR_BYTES;
	retries = 0;
again:
	spin_lock(&ap->ap_lock);
	if (!queued)
		ap->ap_nonq_wait++;
	t_wait = clock_uptime_ms();
	slow   = false;
	for (;;) {
		if (ap->ap_dead) {
			if (!queued)
				ap->ap_nonq_wait--;
			spin_unlock(&ap->ap_lock);
			return (MACH_E_DEAD);
		}
		if (ap->ap_recover && !ap->ap_recovering) {
			port_recover(ap);
			continue;
		}
		if (slot_ready(ap, queued))
			break;
		if (!slow && clock_uptime_ms() - t_wait > AHCI_SLOW_MS) {
			port_dump(ap, queued ? "still waiting for a queue slot" :
			    "still waiting for the queue to drain", cmd);
			slow = true;
		}
		__atomic_fetch_add(&ap->ap_n_slotwait, 1, __ATOMIC_RELAXED);
		port_park(ap, NULL);
	}
	if (!queued)
		ap->ap_nonq_wait--;
	for (s = 0; (ap->ap_busy & (1u << s)) != 0; s++)
		;
	bit = 1u << s;
	sl  = &ap->ap_slots[s];
	ap->ap_busy |= bit;
	sl->sl_state = SL_OWNED;
	if (queued)
		ap->ap_ncq_out |= bit;		/* counted from now */
	else
		ap->ap_nonq_out = true;
	spin_unlock(&ap->ap_lock);

	/* The slot is this thread's: its table needs no lock. */
	features = 0;
	nsec     = (uint16_t)count;
	op       = cmd;
	dev      = ATA_DEV_LBA;
	flba     = lba;
	if (queued) {
		op       = cmd_is_write(cmd) ? ATA_WRITE_FPDMA : ATA_READ_FPDMA;
		features = (uint16_t)count;
		nsec     = (uint16_t)(s << 3);		/* the tag */
	} else if (cmd == ATA_IDENTIFY || cmd == ATA_FLUSH ||
	    cmd == ATA_FLUSH_EXT) {
		dev  = 0;
		nsec = 0;
	} else if (cmd == ATA_READ_DMA || cmd == ATA_WRITE_DMA) {
		/* LBA28: bits 27:24 ride in the device register. */
		dev  = (uint8_t)(ATA_DEV_LBA | ((lba >> 24) & 0x0F));
		flba = lba & 0xFFFFFF;
	}
	fis_h2d(sl->sl_table->ct_cfis, op, flba, nsec, features, dev);
	nprd = 0;
	if (buf != NULL)
		nprd = build_prdt(sl->sl_table, buf, len);
	ch = &ap->ap_cl[s];
	ch->ch_flags = (uint16_t)(AHCI_FIS_H2D_LEN |
	    (cmd_is_write(cmd) ? AHCI_CH_WRITE : 0));
	ch->ch_prdtl = (uint16_t)nprd;
	ch->ch_prdbc = 0;
	ch->ch_ctba  = (uint32_t)sl->sl_table_pa;
	ch->ch_ctbau = (uint32_t)(sl->sl_table_pa >> 32);

	/* Tables are ordinary write-back memory; the HBA reads them after. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	spin_lock(&ap->ap_lock);
	while (ap->ap_recover && !ap->ap_dead) {
		if (!ap->ap_recovering)
			port_recover(ap);
		else
			port_park(ap, NULL);
	}
	if (ap->ap_dead) {
		state = SL_FAILED;
		goto release;
	}
	sl->sl_state     = SL_ISSUED;
	sl->sl_queued    = queued;
	sl->sl_tfd       = 0;
	sl->sl_issued_ms = clock_uptime_ms();
	ap->ap_issued   |= bit;
	if (queued) {
		if (popcount32(ap->ap_ncq_out) > ap->ap_peak)
			ap->ap_peak = popcount32(ap->ap_ncq_out);
		port_wr(ap, AHCI_P_SACT, bit);
		__atomic_fetch_add(&ap->ap_n_ncq, 1, __ATOMIC_RELAXED);
	}
	port_wr(ap, AHCI_P_CI, bit);
	__atomic_fetch_add(&ap->ap_n_cmd, 1, __ATOMIC_RELAXED);

	slow = false;
	thread_slot_note(self, &sl->sl_waiter);
	for (;;) {
		state = sl->sl_state;
		if (state != SL_ISSUED)
			break;
		if (ap->ap_recover && !ap->ap_recovering) {
			port_recover(ap);
			continue;
		}
		port_park(ap, sl);
		if (sl->sl_state != SL_ISSUED || ap->ap_recover)
			continue;
		/* The slice ran out: read the port, in case the interrupt is lost. */
		if (port_service(ap) != 0 && sl->sl_state != SL_ISSUED) {
			__atomic_fetch_add(&ap->ap_n_polled, 1,
			    __ATOMIC_RELAXED);
			continue;
		}
		if (!slow && sl->sl_state == SL_ISSUED &&
		    clock_uptime_ms() - sl->sl_issued_ms > AHCI_SLOW_MS) {
			port_dump(ap, "still not done", op);
			slow = true;
		}
		if (sl->sl_state == SL_ISSUED && !ap->ap_recover &&
		    clock_uptime_ms() - sl->sl_issued_ms > AHCI_CMD_TIMEOUT_MS) {
			kprintf("ahci%u: port %u: command 0x%02x at %llu took "
			    "over %u ms\n", ap->ap_sc->sc_unit, ap->ap_num,
			    (unsigned)op, (unsigned long long)lba,
			    (unsigned)AHCI_CMD_TIMEOUT_MS);
			ap->ap_recover = true;
			ap->ap_err_is  = 0;		/* a timeout */
			ap->ap_err_tfd = port_rd(ap, AHCI_P_TFD);
			ap->ap_err_serr = port_rd(ap, AHCI_P_SERR);
		}
	}
	thread_slot_forget(self);

	/* A short non-queued transfer is an error the status did not show. */
	if (state == SL_DONE && !queued && buf != NULL &&
	    ch->ch_prdbc != len) {
		kprintf("ahci%u: port %u: command 0x%02x moved %u of %u "
		    "bytes\n", ap->ap_sc->sc_unit, ap->ap_num, (unsigned)op,
		    (unsigned)ch->ch_prdbc, (unsigned)len);
		state = SL_FAILED;
	}

release:
	ap->ap_busy &= ~bit;
	if (sl->sl_state == SL_OWNED) {
		/* Never issued: undo the claim. */
		if (queued)
			ap->ap_ncq_out &= ~bit;
		else
			ap->ap_nonq_out = false;
	}
	sl->sl_state = SL_FREE;
	(void)sched_wakeup(&ap->ap_busy);
	spin_unlock(&ap->ap_lock);

	switch (state) {
	case SL_DONE:
		rv = 0;
		break;
	case SL_ABORTED:
		if (retries < AHCI_RETRIES) {
			retries++;
			queued = false;	/* alone this time */
			__atomic_fetch_add(&ap->ap_n_retry, 1,
			    __ATOMIC_RELAXED);
			goto again;
		}
		rv = MACH_E_INVAL;
		break;
	case SL_TIMEDOUT:
		rv = MACH_E_TIMEOUT;
		break;
	default:
		rv = ap->ap_dead ? MACH_E_DEAD : MACH_E_INVAL;
		break;
	}
	return (rv);
}

/* ---- the disk layer's operations ---------------------------------------- */

static int
ahci_disk_read(struct disk *dk, uint64_t lba, uint32_t count, void *buf)
{
	struct ahci_port	*ap;

	ap = dk->dk_softc;
	return (ahci_exec(ap, ap->ap_lba48 ? ATA_READ_DMA_EXT : ATA_READ_DMA,
	    lba, count, buf, true));
}

static int
ahci_disk_write(struct disk *dk, uint64_t lba, uint32_t count,
    const void *buf)
{
	struct ahci_port	*ap;

	ap = dk->dk_softc;
	return (ahci_exec(ap, ap->ap_lba48 ? ATA_WRITE_DMA_EXT :
	    ATA_WRITE_DMA, lba, count, (void *)(uintptr_t)buf, true));
}

static int
ahci_disk_sync(struct disk *dk)
{
	struct ahci_port	*ap;

	ap = dk->dk_softc;
	return (ahci_exec(ap, ap->ap_lba48 ? ATA_FLUSH_EXT : ATA_FLUSH, 0, 0,
	    NULL, false));
}

/* ---- attach ------------------------------------------------------------- */

static void
id_string(char *out, const uint16_t *id, unsigned int first, unsigned int n)
{
	unsigned int	i;

	for (i = 0; i < n; i++) {
		out[i * 2]     = (char)(id[first + i] >> 8);
		out[i * 2 + 1] = (char)id[first + i];
	}
	out[n * 2] = '\0';
	for (i = n * 2; i > 0 && (out[i - 1] == ' ' || out[i - 1] == '\0');
	    i--)
		out[i - 1] = '\0';
}

/* IDENTIFY DEVICE, then the disk: geometry, queueing, a name. */
static int
port_identify(struct ahci_port *ap)
{
	struct ahci_softc	*sc;
	uint16_t		*id;
	uint64_t		 sectors;
	unsigned int		 i;
	int			 rv;

	sc = ap->ap_sc;
	id = kmalloc(512);
	if (id == NULL)
		return (MACH_E_NOMEM);
	rv = ahci_exec(ap, ATA_IDENTIFY, 0, 1, id, false);
	if (rv != 0) {
		kfree(id);
		return (rv);
	}

	/* ACS-3 7.12.7: word 83 bit 10 LBA48, 100-103 its size, 60-61 LBA28. */
	ap->ap_lba48 = (id[83] & (1u << 10)) != 0;
	if (ap->ap_lba48)
		sectors = (uint64_t)id[100] | (uint64_t)id[101] << 16 |
		    (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
	else
		sectors = (uint64_t)id[60] | (uint64_t)id[61] << 16;
	/* Word 106 bit 12: logical sectors longer than 256 words. */
	if ((id[106] & 0xC000) == 0x4000 && (id[106] & (1u << 12)) != 0 &&
	    ((uint32_t)id[117] | (uint32_t)id[118] << 16) != 256) {
		kprintf("ahci%u: port %u: logical sectors are not 512 bytes "
		    "-- not driven\n", sc->sc_unit, ap->ap_num);
		kfree(id);
		return (MACH_E_INVAL);
	}
	/* Word 76 bit 8 NCQ, word 75 bits 4:0 its depth less one. */
	ap->ap_ncq    = (sc->sc_cap & AHCI_CAP_SNCQ) != 0 &&
	    (id[76] & (1u << 8)) != 0;
	ap->ap_qdepth = 1;
	if (ap->ap_ncq) {
		ap->ap_qdepth = (id[75] & 0x1F) + 1u;
		if (ap->ap_qdepth > ap->ap_nslots)
			ap->ap_qdepth = ap->ap_nslots;
	}

	ap->ap_disk.dk_ops         = &ahci_disk_ops;
	ap->ap_disk.dk_softc       = ap;
	ap->ap_disk.dk_sectors     = sectors;
	ap->ap_disk.dk_max_sectors = ap->ap_lba48 ? AHCI_MAX_SECTORS : 256;
	ap->ap_disk.dk_align       = 2;
	ap->ap_disk.dk_queue       = ap->ap_qdepth;
	ap->ap_disk.dk_flags       = DISK_F_DMA |
	    (ap->ap_lba48 ? DISK_F_LBA48 : 0) | (ap->ap_ncq ? DISK_F_NCQ : 0) |
	    ((id[85] & (1u << 5)) != 0 ? DISK_F_WCACHE : 0);
	id_string(ap->ap_disk.dk_model, id, 27, 20);
	/* "ahciN port P" */
	ap->ap_disk.dk_where[0] = 'a';
	ap->ap_disk.dk_where[1] = 'h';
	ap->ap_disk.dk_where[2] = 'c';
	ap->ap_disk.dk_where[3] = 'i';
	ap->ap_disk.dk_where[4] = (char)('0' + sc->sc_unit);
	for (i = 0; i < 6; i++)
		ap->ap_disk.dk_where[5 + i] = " port "[i];
	i = 11;
	if (ap->ap_num >= 10)
		ap->ap_disk.dk_where[i++] = (char)('0' + ap->ap_num / 10);
	ap->ap_disk.dk_where[i++] = (char)('0' + ap->ap_num % 10);
	ap->ap_disk.dk_where[i] = '\0';
	kfree(id);
	return (0);
}

/*
 * One implemented port: stopped, given its memory, spun up, and if an ATA
 * disk signs in, started and identified.  Returns the port or NULL.
 */
static struct ahci_port *
port_attach(struct ahci_softc *sc, unsigned int p)
{
	struct ahci_port	*ap;
	struct ahci_slot	*sl;
	uint64_t		 pa;
	uint64_t		 tables;
	uint8_t			*mem;
	uint32_t		 cmd;
	uint32_t		 sig;
	unsigned int		 s;

	ap = kmalloc(sizeof(*ap));
	if (ap == NULL)
		return (NULL);
	ahci_zero(ap, sizeof(*ap) & ~(size_t)7);
	spin_init(&ap->ap_lock, "ahci-port");
	ap->ap_sc     = sc;
	ap->ap_num    = p;
	ap->ap_regs   = sc->sc_abar + AHCI_PORT(p);
	ap->ap_nslots = sc->sc_nslots;

	if (!port_stop(ap)) {
		kprintf("ahci%u: port %u will not stop -- skipped\n",
		    sc->sc_unit, p);
		goto fail;
	}

	/* Power and spin up; a staggered-spin-up HBA leaves this to us. */
	cmd = port_rd(ap, AHCI_P_CMD);
	if ((cmd & AHCI_PCMD_CPD) != 0)
		cmd |= AHCI_PCMD_POD;
	if ((sc->sc_cap & AHCI_CAP_SSS) != 0)
		cmd |= AHCI_PCMD_SUD;
	port_wr(ap, AHCI_P_CMD, cmd);
	port_wr(ap, AHCI_P_SCTL, AHCI_SCTL_IPM_OFF);
	if (!reg_wait(ap->ap_regs, AHCI_P_SSTS, 0xF, AHCI_SSTS_DET_PHY, 20))
		goto fail;			/* nothing on the cable */

	/*
	 * Command list (1 KiB) and received FIS area (256 B) share a page;
	 * then one command table per slot.  Zeroed, as the HBA reads them.
	 */
	pa = pmm_alloc_pages(1 + ap->ap_nslots);
	if (pa == PA_INVALID) {
		kprintf("ahci%u: port %u: no memory for its tables\n",
		    sc->sc_unit, p);
		goto fail;
	}
	if ((sc->sc_cap & AHCI_CAP_S64A) == 0 &&
	    pa + (1 + (uint64_t)ap->ap_nslots) * PAGE_SIZE > 0x100000000ULL)
		panic("ahci: 32-bit HBA given tables above 4 GiB");
	mem = pmm_kva_from_pa(pa);
	ahci_zero(mem, (1 + (size_t)ap->ap_nslots) * PAGE_SIZE);
	ap->ap_mem_pa = pa;
	ap->ap_cl     = (struct ahci_cmd_hdr *)(void *)mem;
	tables = pa + PAGE_SIZE;
	for (s = 0; s < ap->ap_nslots; s++) {
		sl = &ap->ap_slots[s];
		sl->sl_table_pa = tables + (uint64_t)s * PAGE_SIZE;
		sl->sl_table = pmm_kva_from_pa(sl->sl_table_pa);
	}
	port_wr(ap, AHCI_P_CLB,  (uint32_t)pa);
	port_wr(ap, AHCI_P_CLBU, (uint32_t)(pa >> 32));
	port_wr(ap, AHCI_P_FB,   (uint32_t)(pa + 1024));
	port_wr(ap, AHCI_P_FBU,  (uint32_t)((pa + 1024) >> 32));

	if (!port_start(ap)) {
		(void)port_stop_engine(ap);
		if (!port_comreset(ap) || !port_start(ap)) {
			kprintf("ahci%u: port %u: the device never went idle "
			    "(status 0x%02x)\n", sc->sc_unit, p,
			    (unsigned)(port_rd(ap, AHCI_P_TFD) & 0xFF));
			(void)port_stop(ap);
			goto fail_mem;
		}
	}
	sig = port_rd(ap, AHCI_P_SIG);
	if (sig != AHCI_SIG_ATA) {
		kprintf("ahci%u: port %u: %s (signature 0x%08x) -- not "
		    "driven\n", sc->sc_unit, p, sig == AHCI_SIG_ATAPI ?
		    "atapi device" : "not an ata disk", (unsigned)sig);
		(void)port_stop(ap);
		goto fail_mem;
	}
	sc->sc_ports[p] = ap;
	port_wr(ap, AHCI_P_IE, AHCI_IX_ENABLE);
	if (port_identify(ap) != 0) {
		kprintf("ahci%u: port %u: IDENTIFY failed\n", sc->sc_unit, p);
		port_wr(ap, AHCI_P_IE, 0);
		sc->sc_ports[p] = NULL;
		(void)port_stop(ap);
		goto fail_mem;
	}
	return (ap);

fail_mem:
	pmm_free_pages(ap->ap_mem_pa, 1 + ap->ap_nslots);
fail:
	kfree(ap);
	return (NULL);
}

/*
 * BIOS/OS handoff (AHCI 1.3.1, 10.6): ask for ownership, then give the
 * firmware 25 ms to let go, or 2 s more if it says it is busy.
 */
static void
hba_handoff(struct ahci_softc *sc)
{
	uint32_t	bohc;

	if ((hba_rd(sc, AHCI_CAP2) & AHCI_CAP2_BOH) == 0)
		return;
	bohc = hba_rd(sc, AHCI_BOHC);
	if ((bohc & AHCI_BOHC_BOS) == 0)
		return;
	hba_wr(sc, AHCI_BOHC, bohc | AHCI_BOHC_OOS);
	if (reg_wait(sc->sc_abar, AHCI_BOHC, AHCI_BOHC_BOS, 0, 25))
		return;
	if ((hba_rd(sc, AHCI_BOHC) & AHCI_BOHC_BB) != 0)
		(void)reg_wait(sc->sc_abar, AHCI_BOHC, AHCI_BOHC_BOS, 0, 2000);
	if ((hba_rd(sc, AHCI_BOHC) & AHCI_BOHC_BOS) != 0)
		kprintf("ahci%u: the firmware kept the HBA -- taking it "
		    "anyway\n", sc->sc_unit);
}

static int
ahci_probe(struct pci_dev *d)
{

	if (d->pd_class == PCIC_STORAGE && d->pd_subclass ==
	    PCIS_STORAGE_SATA && d->pd_progif == PCIP_STORAGE_SATA_AHCI)
		return (20);
	return (0);
}

static int
ahci_attach(struct pci_dev *d)
{
	struct ahci_softc	*sc;
	struct ahci_port	*ap;
	char			 addr[8];
	uint32_t		 vs;
	unsigned int		 ndisk;
	unsigned int		 p;

	sc = kmalloc(sizeof(*sc));
	if (sc == NULL)
		return (PCI_E_NOMEM);
	ahci_zero(sc, sizeof(*sc) & ~(size_t)7);
	sc->sc_dev  = d;
	sc->sc_abar = pci_bar_map(d, 5);
	if (sc->sc_abar == NULL) {
		kprintf("ahci: %s has no memory BAR 5\n", pci_dev_addr(d, addr));
		kfree(sc);
		return (PCI_E_NODEV);
	}
	spin_lock(&ahci_lock);
	if (ahci_n == AHCI_MAX_HBA) {
		spin_unlock(&ahci_lock);
		kfree(sc);
		return (PCI_E_NOMEM);
	}
	sc->sc_unit = ahci_n++;
	ahci_units[sc->sc_unit] = sc;
	spin_unlock(&ahci_lock);

	(void)pci_command(d, PCIM_CMD_MEMEN | PCIM_CMD_BUSMASTEREN, 0);

	hba_wr(sc, AHCI_GHC, hba_rd(sc, AHCI_GHC) | AHCI_GHC_AE);
	hba_handoff(sc);
	/* A reset puts every port and the global registers in a known state. */
	hba_wr(sc, AHCI_GHC, hba_rd(sc, AHCI_GHC) | AHCI_GHC_HR);
	if (!reg_wait(sc->sc_abar, AHCI_GHC, AHCI_GHC_HR, 0, AHCI_HR_MS)) {
		kprintf("ahci%u: the HBA reset never finished\n", sc->sc_unit);
		return (PCI_E_IO);
	}
	hba_wr(sc, AHCI_GHC, hba_rd(sc, AHCI_GHC) | AHCI_GHC_AE);

	sc->sc_cap    = hba_rd(sc, AHCI_CAP);
	sc->sc_pi     = hba_rd(sc, AHCI_PI);
	sc->sc_nslots = AHCI_CAP_NCS(sc->sc_cap) + 1;
	vs = hba_rd(sc, AHCI_VS);

	sc->sc_intr = pci_intr_establish(d, PCI_INTR_ANY, ahci_intr, sc);
	if (sc->sc_intr == PCI_INTR_NONE)
		kprintf("ahci%u: no interrupt -- every command waits out its "
		    "slice\n", sc->sc_unit);
	hba_wr(sc, AHCI_IS, 0xFFFFFFFFu);
	hba_wr(sc, AHCI_GHC, hba_rd(sc, AHCI_GHC) | AHCI_GHC_IE);

	kprintf("ahci%u at pci %s: AHCI %x.%x, %u port(s) (implemented 0x%08x), "
	    "%u slot(s)%s%s, interrupt by %s\n", sc->sc_unit,
	    pci_dev_addr(d, addr), (unsigned)(vs >> 16),
	    (unsigned)((vs >> 8) & 0xFF), AHCI_CAP_NP(sc->sc_cap) + 1,
	    (unsigned)sc->sc_pi, sc->sc_nslots,
	    (sc->sc_cap & AHCI_CAP_SNCQ) != 0 ? ", ncq" : "",
	    (sc->sc_cap & AHCI_CAP_S64A) != 0 ? ", 64-bit" : "",
	    sc->sc_intr == PCI_INTR_MSI ? "msi" :
	    sc->sc_intr == PCI_INTR_INTX ? "the pci line" : "nothing");

	ndisk = 0;
	for (p = 0; p < 32; p++) {
		if ((sc->sc_pi & (1u << p)) == 0)
			continue;
		ap = port_attach(sc, p);
		if (ap == NULL)
			continue;
		if (disk_attach(&ap->ap_disk) == 0)
			ndisk++;
	}
	if (ndisk == 0)
		kprintf("ahci%u: no disks\n", sc->sc_unit);
	return (0);
}

static const struct pci_driver	ahci_driver = {
	.pdr_name   = "ahci",
	.pdr_probe  = ahci_probe,
	.pdr_attach = ahci_attach,
};
PCI_DRIVER(ahci_driver);

/* ---- reporting and selftest --------------------------------------------- */

void
ahci_stats(void)
{
	struct ahci_softc	*sc;
	struct ahci_port	*ap;
	unsigned int		 p;
	unsigned int		 u;

	for (u = 0; u < AHCI_MAX_HBA; u++) {
		sc = ahci_units[u];
		if (sc == NULL)
			continue;
		kprintf("ahci%u: %llu interrupt(s), %llu not its own\n", u,
		    (unsigned long long)sc->sc_n_intr,
		    (unsigned long long)sc->sc_n_stray);
		for (p = 0; p < 32; p++) {
			ap = sc->sc_ports[p];
			if (ap == NULL)
				continue;
			kprintf("ahci%u: port %u (%s): %llu command(s), %llu "
			    "queued, at most %u at once; %llu completion(s) "
			    "found by a deadline, %llu wait(s) for a slot; "
			    "%llu error(s), %llu recover(ies), %llu "
			    "reissued\n", u, p, ap->ap_disk.dk_name,
			    (unsigned long long)ap->ap_n_cmd,
			    (unsigned long long)ap->ap_n_ncq, ap->ap_peak,
			    (unsigned long long)ap->ap_n_polled,
			    (unsigned long long)ap->ap_n_slotwait,
			    (unsigned long long)ap->ap_n_err,
			    (unsigned long long)ap->ap_n_recover,
			    (unsigned long long)ap->ap_n_retry);
		}
	}
}

/* The port behind disk `unit', if AHCI drives it. */
static struct ahci_port *
port_of_unit(int unit)
{
	struct disk	*dk;

	if (unit < 0)
		return (NULL);
	dk = disk_get((unsigned int)unit);
	if (dk == NULL || dk->dk_ops != &ahci_disk_ops)
		return (NULL);
	return (dk->dk_softc);
}

/* 32 pages read on the port's disk; false if any read failed. */
static bool
st_reads(struct ahci_port *ap, uint8_t *buf)
{
	unsigned int	i;

	for (i = 0; i < 32; i++) {
		if (disk_read(ap->ap_disk.dk_unit, (uint64_t)i * 8, 8,
		    buf + (size_t)i * 4096) != 0)
			return (false);
	}
	return (true);
}

static bool
st_same(const uint8_t *a, const uint8_t *b, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++) {
		if (a[i] != b[i])
			return (false);
	}
	return (true);
}

void
ahci_selftest(void)
{
	struct ahci_softc	*sc;
	struct ahci_port	*ap;
	struct ahci_port	*sp;
	uint8_t			*ref;
	uint8_t			*got;
	uint64_t		 intr0;
	uint64_t		 msi0;
	uint64_t		 recov0;
	uint64_t		 intx_n;
	uint64_t		 msi_n;
	unsigned int		 p;
	int			 kind;
	int			 rv_nq;
	int			 rv_q;
	bool			 err_tested;
	bool			 failed;

	sc = ahci_units[0];
	if (sc == NULL)
		return;
	ap = NULL;
	for (p = 0; p < 32 && ap == NULL; p++)
		ap = sc->sc_ports[p];
	if (ap == NULL) {
		kprintf("ahci: FAIL -- ahci0 has no disk to test with\n");
		return;
	}
	ref = kmalloc(32 * 4096);
	got = kmalloc(32 * 4096);
	if (ref == NULL || got == NULL) {
		kprintf("ahci: FAIL -- no memory for the buffers\n");
		goto out;
	}
	if (!st_reads(ap, ref)) {
		kprintf("ahci: FAIL -- reads on %s failed\n",
		    ap->ap_disk.dk_name);
		goto out;
	}

	/* The PCI line, then MSI again: each must deliver, data unchanged. */
	intx_n = 0;
	msi_n  = 0;
	failed = false;
	if (sc->sc_intr == PCI_INTR_MSI) {
		kind = pci_intr_establish(sc->sc_dev, PCI_INTR_INTX, ahci_intr,
		    sc);
		if (kind == PCI_INTR_INTX) {
			intr0 = sc->sc_n_intr;
			msi0  = intr_vector_count(sc->sc_dev->pd_msi_vec);
			if (!st_reads(ap, got) || !st_same(ref, got,
			    32 * 4096)) {
				kprintf("ahci: FAIL -- reads over the pci line "
				    "went wrong\n");
				failed = true;
			}
			intx_n = sc->sc_n_intr - intr0;
			msi_n  = intr_vector_count(sc->sc_dev->pd_msi_vec) -
			    msi0;
			if (!failed && (intx_n == 0 || msi_n != 0)) {
				kprintf("ahci: FAIL -- over the pci line: %llu "
				    "interrupt(s), and MSI fired %llu time(s) "
				    "while off\n", (unsigned long long)intx_n,
				    (unsigned long long)msi_n);
				failed = true;
			}
		} else
			kprintf("ahci: the pci line is not routed -- only MSI "
			    "tested\n");
		kind = pci_intr_establish(sc->sc_dev, PCI_INTR_MSI, ahci_intr,
		    sc);
		if (kind != PCI_INTR_MSI) {
			kprintf("ahci: FAIL -- MSI would not come back\n");
			goto out;
		}
		if (failed)
			goto out;
		msi0 = intr_vector_count(sc->sc_dev->pd_msi_vec);
		if (!st_reads(ap, got) || !st_same(ref, got, 32 * 4096)) {
			kprintf("ahci: FAIL -- reads after MSI came back went "
			    "wrong\n");
			goto out;
		}
		msi_n = intr_vector_count(sc->sc_dev->pd_msi_vec) - msi0;
		if (msi_n == 0) {
			kprintf("ahci: FAIL -- MSI is back on and did not "
			    "fire\n");
			goto out;
		}
	}

	/*
	 * A read past the end on the scratch disk, at the driver: the disk
	 * layer would refuse it.  Non-queued, then queued.
	 */
	err_tested = false;
	rv_nq = 0;
	rv_q  = 0;
	sp = port_of_unit(disk_scratch_unit());
	if (sp != NULL) {
		recov0 = sp->ap_n_recover;
		rv_nq = ahci_exec(sp, sp->ap_lba48 ? ATA_READ_DMA_EXT :
		    ATA_READ_DMA, sp->ap_disk.dk_sectors + 8, 1, got, false);
		rv_q = ahci_exec(sp, ATA_READ_DMA_EXT,
		    sp->ap_disk.dk_sectors + 8, 1, got, true);
		if (rv_nq == 0 || rv_q == 0 || sp->ap_n_recover == recov0) {
			kprintf("ahci: FAIL -- reads past the end gave %d and "
			    "%d, %llu recover(ies)\n", rv_nq, rv_q,
			    (unsigned long long)(sp->ap_n_recover - recov0));
			goto out;
		}
		if (disk_read(sp->ap_disk.dk_unit, 0, 8, got) != 0) {
			kprintf("ahci: FAIL -- %s did not read after the "
			    "recovery\n", sp->ap_disk.dk_name);
			goto out;
		}
		err_tested = true;
	}
	if (!st_reads(ap, got) || !st_same(ref, got, 32 * 4096)) {
		kprintf("ahci: FAIL -- %s reads changed by the end\n",
		    ap->ap_disk.dk_name);
		goto out;
	}

	kprintf("ahci: PASS -- %s: %s; %s\n", ap->ap_disk.dk_name,
	    sc->sc_intr != PCI_INTR_MSI ? "interrupt by the pci line only" :
	    intx_n != 0 ? "32 reads over the pci line and 32 over MSI matched, "
	    "each delivering" : "MSI delivering",
	    err_tested ? "on the scratch disk a read past the end failed "
	    "non-queued and queued, the port recovered, and the reads after "
	    "were right" : "no scratch disk on ahci, error recovery not "
	    "exercised");
out:
	if (ref != NULL)
		kfree(ref);
	if (got != NULL)
		kfree(got);
}
