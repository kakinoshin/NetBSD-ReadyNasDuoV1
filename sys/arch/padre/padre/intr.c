/*	$NetBSD$	*/

/*
 * INTC handling and spl.
 *
 * PSR.PIL is a single global-disable bit and trap levels are fixed per line,
 * so IPLs exist only in software: ipl_mask_[hl] holds, for each IPL, the lines
 * allowed at that IPL. The INTC masks stay open and spl defers in software.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/cpu.h>
#include <sys/intr.h>
#include <sys/kmem.h>

#include <sys/lwp.h>
#include <sys/proc.h>

#include <machine/frame.h>
#include <machine/reg.h>

#define	INTC_REG(o)	(*(volatile uint32_t *)(0x60000000 + (o)))
#define	INTC_MASK_H	INTC_REG(0x00)
#define	INTC_MASK_L	INTC_REG(0x04)
#define	INTC_FORCE_H	INTC_REG(0x10)
#define	INTC_FORCE_L	INTC_REG(0x14)
#define	INTC_CAUSE_H	INTC_REG(0x18)
#define	INTC_CAUSE_L	INTC_REG(0x1c)

/* Bug 505: a mask write takes effect only after a write to this address. */
#define	INTC_SYNC	(*(volatile uint32_t *)0x66660000)

/* PCI lines are shared, so each line has a list of handlers. */
struct intrhand {
	struct intrhand	*ih_next;
	int	(*ih_fun)(void *);
	void	*ih_arg;
	int	ih_ipl;
};

/* The level triggered lines, as Linux's irq.c sets them up. */
#define	INTR_LEVEL_L	0x0fff0c00	/* 10, 11, GPIO 16 to PCI 27 */
#define	INTR_LEVEL_H	0x00001b00	/* GMAC 40, 41, LP 43, 44 */

static struct intrhand *intrhand[NIRQ];
static int intr_ipl[NIRQ];
static uint32_t ipl_mask_h[NIPL], ipl_mask_l[NIPL]; /* lines above IPL i */
static uint32_t intr_en_h, intr_en_l;		/* lines with a handler */
static uint32_t intr_pend_h, intr_pend_l;	/* waiting for the IPL to drop */
u_int padre_intr_count[NIRQ];	/* bring-up statistics */
struct trapframe *padre_intr_tf;	/* the latest interrupted frame */

/*
 * The lines with a handler are open, except pending level lines, which
 * would trap again until their handler has run.
 *
 * Linux writes the masks and the bug 505 word with interrupts off. Without
 * that, the timer line once stopped being taken under NFS load until another
 * interrupt rewrote the masks; this is the suspected cause.
 */
static void
intc_setmask(void)
{
	const int psr = getpsr();

	setpsr(psr | PSR_PIL);
	INTC_MASK_H = intr_en_h & ~(intr_pend_h & INTR_LEVEL_H);
	INTC_MASK_L = intr_en_l & ~(intr_pend_l & INTR_LEVEL_L);
	INTC_SYNC = 0;
	setpsr(psr);
}

/* Linux may leave lines enabled and pending when it hands over the CPU. */
void
padre_intr_init(void)
{

	curcpu()->ci_cpl = IPL_HIGH;
	intc_setmask();
	INTC_FORCE_H = 0;
	INTC_FORCE_L = 0;
	INTC_CAUSE_H = 0xffffffff;
	INTC_CAUSE_L = 0xffffffff;
}

bool
cpu_intr_p(void)
{

	return curcpu()->ci_idepth != 0;
}

/*
 * spl only moves ci_cpl, as on x86 and in arm/pic. An interrupt the current
 * IPL holds off is marked pending by padre_intr_dispatch() and runs here once
 * the IPL drops below it. Masking the lines in the INTC instead lost
 * interrupts: the SATA lines are edge triggered, and an edge that came while
 * its line was masked was never seen.
 */
int
splraiseipl(ipl_cookie_t icookie)
{
	struct cpu_info * const ci = curcpu();
	const int s = ci->ci_cpl;

	if (icookie._ipl > s)
		ci->ci_cpl = icookie._ipl;
	return s;
}

static void intr_replay(struct cpu_info *);

void
splx(int s)
{
	struct cpu_info * const ci = curcpu();

	ci->ci_cpl = s;
	if (__predict_false(((intr_pend_h & ipl_mask_h[s]) |
	    (intr_pend_l & ipl_mask_l[s])) != 0))
		intr_replay(ci);
}

/*
 * A NULL arg passes the trapframe to the handler, which is how a clock
 * interrupt gets its clockframe. A shared line runs at the highest IPL of its
 * handlers.
 */
void *
padre_intr_establish(int irq, int ipl, int (*fun)(void *), void *arg)
{
	struct intrhand *ih, **p;
	const uint32_t bit = 1U << (irq & 31);
	int s, i;

	KASSERT(irq >= 0 && irq < NIRQ);
	ih = kmem_zalloc(sizeof(*ih), KM_SLEEP);
	ih->ih_fun = fun;
	ih->ih_arg = arg;
	ih->ih_ipl = ipl;

	s = splhigh();
	for (p = &intrhand[irq]; *p != NULL; p = &(*p)->ih_next)
		continue;
	*p = ih;
	if (ipl > intr_ipl[irq])
		intr_ipl[irq] = ipl;
	for (i = 0; i < NIPL; i++) {
		uint32_t * const m = irq >= 32 ? &ipl_mask_h[i] : &ipl_mask_l[i];

		if (i < intr_ipl[irq])
			*m |= bit;
		else
			*m &= ~bit;
	}
	if (irq >= 32)
		intr_en_h |= bit;
	else
		intr_en_l |= bit;
	intc_setmask();
	splx(s);
	return ih;
}

static void
intr_run(struct cpu_info *ci, int irq, struct trapframe *tf)
{
	struct intrhand *ih = intrhand[irq];
	const int s = ci->ci_cpl;

	padre_intr_count[irq]++;
	ci->ci_cpl = intr_ipl[irq];
	for (; ih != NULL; ih = ih->ih_next)
		(*ih->ih_fun)(ih->ih_arg != NULL ? ih->ih_arg : tf);
	ci->ci_cpl = s;
}

/*
 * Run the pending lines the current IPL lets through, with PIL set. A level
 * line's cause is cleared after its handler, as Linux's end_padre_irq_lv
 * does, and the line opened again.
 */
static void
intr_run_pending(struct cpu_info *ci, struct trapframe *tf)
{
	uint32_t m, bit;
	bool level;
	int irq;

	for (;;) {
		if ((m = intr_pend_h & ipl_mask_h[ci->ci_cpl]) != 0) {
			irq = 32 + ffs(m) - 1;
			bit = 1U << (irq - 32);
			intr_pend_h &= ~bit;
			level = (INTR_LEVEL_H & bit) != 0;
		} else if ((m = intr_pend_l & ipl_mask_l[ci->ci_cpl]) != 0) {
			irq = ffs(m) - 1;
			bit = 1U << irq;
			intr_pend_l &= ~bit;
			level = (INTR_LEVEL_L & bit) != 0;
		} else
			break;
		intr_run(ci, irq, tf);
		if (level) {
			if (irq >= 32)
				INTC_CAUSE_H = bit;
			else
				INTC_CAUSE_L = bit;
			intc_setmask();
		}
	}
}

/* splx() found a pending line: run it as padre_intr_dispatch() would. */
static void
intr_replay(struct cpu_info *ci)
{
	const int psr = getpsr();
	struct trapframe tf;

	memset(&tf, 0, sizeof(tf));
	tf.tf_psr = psr;
	tf.tf_pc = (int)__builtin_return_address(0);
	tf.tf_npc = tf.tf_pc + 4;
	setpsr(psr | PSR_PIL);
	ci->ci_idepth++;
	intr_run_pending(ci, &tf);
	ci->ci_idepth--;
	setpsr(psr);
}

/*
 * Called from the trap with PIL set. Every line that trapped is marked
 * pending; those above the current IPL run now and the rest wait for
 * splx(). An edge line's cause is cleared first, so that an edge during the
 * handler is kept; a pending level line is masked until its handler runs.
 */
void
padre_intr_dispatch(struct trapframe *tf)
{
	struct cpu_info * const ci = curcpu();
	const uint32_t h = INTC_CAUSE_H & intr_en_h;
	const uint32_t l = INTC_CAUSE_L & intr_en_l;

	ci->ci_idepth++;
	padre_intr_tf = tf;
	padre_stack_check();

	INTC_CAUSE_H = h & ~INTR_LEVEL_H;
	INTC_CAUSE_L = l & ~INTR_LEVEL_L;
	intr_pend_h |= h;
	intr_pend_l |= l;
	intr_run_pending(ci, tf);
	if (((intr_pend_h & INTR_LEVEL_H) | (intr_pend_l & INTR_LEVEL_L)) != 0)
		intc_setmask();
	ci->ci_idepth--;
}

/* Bring-up: the state of the interrupted kernel, for hangs. */
void
padre_debug_dump(const char *why)
{
	struct cpu_info * const ci = curcpu();
	struct lwp * const l = curlwp;
	const struct trapframe * const tf = padre_intr_tf;

	printf("\ndebug (%s): cpl %d idepth %d mtx_count %d lwp %d.%d (%s) "
	    "stat %d syscalls %u\n", why, ci->ci_cpl, ci->ci_idepth,
	    ci->ci_mtx_count, l->l_proc->p_pid, l->l_lid, l->l_proc->p_comm,
	    l->l_stat, (u_int)ci->ci_data.cpu_nsyscall);
	if (tf != NULL)
		printf("debug: interrupted pc %#x npc %#x psr %#x o7 %#x\n",
		    tf->tf_pc, tf->tf_npc, tf->tf_psr, tf->tf_out[7]);
	printf("debug: irq 8 %u, 27 %u, 41 %u, 46 %u\n", padre_intr_count[8],
	    padre_intr_count[27], padre_intr_count[41], padre_intr_count[46]);
}
