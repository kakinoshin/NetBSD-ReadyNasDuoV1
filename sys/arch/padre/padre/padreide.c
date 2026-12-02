/*	$NetBSD$	*/

/*
 * IT3107 SATA channels through wdc(4).
 *
 * The channels are an Infrant design with no public documentation, but most
 * of each is standard: an ATA task file and the SATA SStatus, SError and
 * SControl registers. Those are driven the way NetBSD drives other SATA
 * controllers with a wdc task file (wdc_sataprobe, sata_reset_interface).
 * The rest is Infrant's own and follows padre_io.ko and the LP firmware: the
 * PHY setup around a COMRESET, the interrupt causes and acknowledge, the MC
 * DMA engine and DJ.
 *
 * Channel n's task file is at 0x60007000 + n * 0x100, register r in the low
 * byte of the word at +4 * r, and the alternate status at +0x38; the SATA
 * registers follow at +0x40. Writes to the device control register are
 * dropped, so there is no SRST and no nIEN, and every reset is a COMRESET.
 * It also clears whatever command RAIDiator left running (an X-RAID resync
 * is often under way when the kernel takes over).
 *
 * PIO data moves a word at a time through +0, after bit 4 (data ready) or
 * bit 5 (room) of +0x84. The low half of the word holds byte 0 in bits 15:8,
 * so storing it gives disk order, as wdc expects of a stream access;
 * IDENTIFY (ATA_DRIVE_NOSTREAM) wants the ATA word values, so those are
 * swapped. RAIDiator's other path, windows at 0x60000200 + n * 0x80, never
 * completed a command.
 *
 * RAIDiator hands DMA commands to the LP processor, whose firmware arms the
 * channel's MC DMA engine (MC channel n + 4: FIFO control, address, length)
 * and then writes the task file. For a command outside X-RAID it first sets
 * the channel's DJ register to 0x90, which takes the channel off the RAID
 * engine; RAIDiator may leave a channel on it in the middle of a resync. The
 * driver does the same from the CPU and leaves LP alone. The engine takes
 * one physically contiguous buffer, so transfers bounce through one per
 * channel. A transfer is done when the engine is idle and the drive is not
 * busy.
 *
 * Each channel has its own interrupt line, 32 + n. Under RAIDiator LP
 * reports command completion and the line only carries link events, but
 * with commands issued from the CPU it is raised for each of them.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/bswap.h>
#include <sys/intr.h>

#include <uvm/uvm_extern.h>

#include <dev/ata/atareg.h>
#include <dev/ata/atavar.h>
#include <dev/ata/satareg.h>
#include <dev/ata/satavar.h>
#include <dev/ic/wdcvar.h>

#define	PAIDE_NCHANNELS	2	/* the Duo's two bays */
#define	PAIDE_BASE(n)	(0x60007000 + (n) * 0x100)
#define	PAIDE_ALTSTAT	0x38
#define	PAIDE_PIOSTAT	0x84	/* also the channel's interrupt causes */
#define	  PAIDE_PIOSTAT_EVENT	0x07	/* power management, hot plug */
#define	  PAIDE_PIOSTAT_INTRQ	0x08	/* the drive's interrupt */
#define	  PAIDE_PIOSTAT_RDY	0x10	/* a data word can be read */
#define	  PAIDE_PIOSTAT_ROOM	0x20	/* a data word can be written */
#define	PAIDE_SPIN	100000
#define	PAIDE_DMA_DRAIN	1000	/* us for the engine after the drive */
#define	PAIDE_INTR_ROUNDS	8
#define	PAIDE_LINK_TRIES	3	/* COMRESETs, as padre_io */
#define	PAIDE_DEB_POLL		10	/* ms; libata's sata_deb_timing_normal */
#define	PAIDE_DEB_STABLE	100
#define	PAIDE_DEB_TIMEOUT	2000
#define	PAIDE_PROBE_WAIT	5	/* s for BSY, as WDC_PROBE_WAIT */
#define	PAIDE_RESET_SLEEP	0	/* wdc's RESET_SLEEP */
#define	PAIDE_SSTATUS	0x40
#define	PAIDE_SERROR	0x44
#define	PAIDE_SCONTROL	0x48
#define	  SCONTROL_SPD		SControl_SPD_G1	/* as padre_io; a Gen1 PHY */
#define	PAIDE_PHY0	0x80	/* PHY setup, from padre_io */
#define	  PHY0_RESET		0x00040000	/* during a COMRESET */
#define	  PHY0_RUN		0x00048000	/* after it */
#define	  PHY0_INTR_EN		0x01c00000	/* padre_set_sata_intr */
#define	  PHY0_INTR_ACK		0x1c000000
#define	PAIDE_PHY1	0x88
#define	  PHY1_INIT		0x80
#define	PAIDE_IRQ(n)	(32 + (n))

#define	PAIDE_MCDMA	(0x60002800 + 4 * 0x10)	/* MC DMA channel of SATA 0 */
#define	PAIDE_MCDMA_CH(n)	((n) * 0x10)
#define	MCDMA_FFCTRL	0x0
#define	  MCDMA_FFCTRL_EN	0x8000
#define	  MCDMA_FFCTRL_ACT	0x4000
#define	  MCDMA_FFCTRL_CFG	0x7fff	/* FIFO base and size, kept on reset */
#define	MCDMA_ADDR	0x8
#define	MCDMA_LEN	0xc
#define	  MCDMA_LEN_WRT		0x01000000	/* device to memory */
#define	  MCDMA_LEN_EOP		0x02000000
#define	  MCDMA_LEN_COUNT	0x00ffffff	/* counts down to 0 */

/*
 * LP, the list processor RAIDiator drives the channels through. Its firmware
 * only waits for events, and takes the ones enabled in LP_EVENT_EN: at rest
 * just the channel trigger; it adds a channel's own events while it runs a
 * command there. So it stays idle unless a channel is triggered, and the
 * channel enables are cleared to refuse that. LP_EVENT_EN itself ignores
 * writes from this CPU.
 */
#define	PAIDE_LP_CH_ENABLE	0x60001004

#define	PAIDE_DJ_CH(n)	(0x60005008 + (n) * 4)	/* DJ routing of SATA n */
#define	  DJ_CH_DIRECT		0x90

/* cf_flags */
#define	PAIDE_NODMA	0x01

struct paide_dma {
	bus_dmamap_t	pd_map;
	void		*pd_kva;	/* the bounce buffer */
	void		*pd_buf;	/* the transfer's own buffer */
	size_t		pd_len;
	bool		pd_read;
};

struct paide_softc {
	struct wdc_softc	sc_wdc;
	struct ata_channel	*sc_chp[PAIDE_NCHANNELS];
	struct ata_channel	sc_chan[PAIDE_NCHANNELS];
	struct wdc_regs		sc_regs[PAIDE_NCHANNELS];
	bus_space_handle_t	sc_mch;
	bus_space_handle_t	sc_djh;
	bus_dma_tag_t		sc_dmat;
	struct paide_dma	sc_dma[PAIDE_NCHANNELS];
	uint32_t		sc_phy0[PAIDE_NCHANNELS]; /* as RAIDiator set it */
};

static const struct padre_bus_space paide_bst = {
	.pbs_base = 0,
	.pbs_flags = PBS_REG32,
};

static int	paide_match(device_t, cfdata_t, void *);
static void	paide_attach(device_t, device_t, void *);
static void	paide_datain(struct ata_channel *, int, void *, size_t);
static void	paide_dataout(struct ata_channel *, int, void *, size_t);
static int	paide_link_reset(struct ata_channel *, int);
static void	paide_probe(struct ata_channel *);
static void	paide_reset(struct ata_channel *, int);
static int	paide_dma_alloc(struct paide_softc *, int);
static void	paide_set_modes(struct ata_channel *);
static int	paide_dma_init(void *, int, int, void *, size_t, int);
static void	paide_dma_start(void *, int, int);
static int	paide_dma_finish(void *, int, int, int);
static int	paide_intr(void *);
static void	paide_chan_intr(struct paide_softc *, int);

CFATTACH_DECL_NEW(paide, sizeof(struct paide_softc),
    paide_match, paide_attach, NULL, NULL);

static int
paide_match(device_t parent, cfdata_t cf, void *aux)
{

	return strcmp(aux, "paide") == 0;
}

static void
paide_attach(device_t parent, device_t self, void *aux)
{
	struct paide_softc * const sc = device_private(self);
	struct wdc_regs *wdr;
	struct ata_channel *ch;
	bool dma;
	int i, j;

	sc->sc_dmat = &padre_bus_dma_tag;
	dma = (device_cfdata(self)->cf_flags & PAIDE_NODMA) == 0 &&
	    bus_space_map(&paide_bst, PAIDE_MCDMA,
	    PAIDE_MCDMA_CH(PAIDE_NCHANNELS), 0, &sc->sc_mch) == 0 &&
	    bus_space_map(&paide_bst, PAIDE_DJ_CH(0), PAIDE_NCHANNELS * 4, 0,
	    &sc->sc_djh) == 0;
	for (i = 0; i < PAIDE_NCHANNELS && dma; i++)
		dma = paide_dma_alloc(sc, i) == 0;

	aprint_naive("\n");
	aprint_normal(": IT3107 SATA, %s\n", dma ? "DMA" : "PIO only");
	*(volatile uint32_t *)PAIDE_LP_CH_ENABLE = 0;

	sc->sc_wdc.sc_atac.atac_dev = self;
	sc->sc_wdc.regs = sc->sc_regs;
	sc->sc_wdc.sc_atac.atac_cap = ATAC_CAP_DATA16;
	sc->sc_wdc.sc_atac.atac_pio_cap = 4;
	sc->sc_wdc.sc_atac.atac_nchannels = PAIDE_NCHANNELS;
	sc->sc_wdc.sc_atac.atac_channels = sc->sc_chp;
	sc->sc_wdc.sc_atac.atac_probe = paide_probe;
	sc->sc_wdc.wdc_maxdrives = 1;
	sc->sc_wdc.datain_pio = paide_datain;
	sc->sc_wdc.dataout_pio = paide_dataout;
	sc->sc_wdc.reset = paide_reset;
	if (dma) {
		sc->sc_wdc.sc_atac.atac_cap |= ATAC_CAP_DMA | ATAC_CAP_UDMA;
		sc->sc_wdc.sc_atac.atac_dma_cap = 2;
		sc->sc_wdc.sc_atac.atac_udma_cap = 6;
		sc->sc_wdc.sc_atac.atac_set_modes = paide_set_modes;
		sc->sc_wdc.dma_arg = sc;
		sc->sc_wdc.dma_init = paide_dma_init;
		sc->sc_wdc.dma_start = paide_dma_start;
		sc->sc_wdc.dma_finish = paide_dma_finish;
	}

	for (i = 0; i < PAIDE_NCHANNELS; i++) {
		ch = sc->sc_chp[i] = &sc->sc_chan[i];
		wdr = &sc->sc_regs[i];
		ch->ch_channel = i;
		ch->ch_atac = &sc->sc_wdc.sc_atac;
		ch->ch_flags |= ATACH_DMA_BEFORE_CMD;
		wdr->cmd_iot = wdr->ctl_iot = &paide_bst;
		bus_space_map(wdr->cmd_iot, PAIDE_BASE(i), 0x100, 0,
		    &wdr->cmd_baseioh);
		for (j = 0; j < WDC_NREG; j++)
			bus_space_subregion(wdr->cmd_iot, wdr->cmd_baseioh,
			    j * 4, 4, &wdr->cmd_iohs[j]);
		wdc_init_shadow_regs(wdr);
		bus_space_subregion(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_ALTSTAT, 4, &wdr->ctl_ioh);
		sc->sc_phy0[i] = bus_space_read_4(wdr->cmd_iot,
		    wdr->cmd_baseioh, PAIDE_PHY0);
	}
	/* The handler looks at both channels, so they are all set up first. */
	for (i = 0; i < PAIDE_NCHANNELS; i++)
		padre_intr_establish(PAIDE_IRQ(i), IPL_BIO, paide_intr, sc);
	for (i = 0; i < PAIDE_NCHANNELS; i++)
		wdcattach(sc->sc_chp[i]);
}

/*
 * Wait for DET to settle, as Linux's sata_link_debounce does with
 * sata_deb_timing_normal: the same DET for PAIDE_DEB_STABLE ms, polled every
 * PAIDE_DEB_POLL ms, with DET 1 (device seen, no link) let through only at
 * the end. Returns the settled SStatus, or -1 if DET kept changing.
 */
static int64_t
paide_link_debounce(struct ata_channel *chp, int flags)
{
	struct wdc_regs * const wdr = CHAN_TO_WDC_REGS(chp);
	uint32_t cur, last;
	int t, stable;

	last = bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_SSTATUS);
	for (t = stable = 0;;) {
		ata_delay(chp, PAIDE_DEB_POLL, "satadeb", flags);
		t += PAIDE_DEB_POLL;
		cur = bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SSTATUS);
		if ((cur & SStatus_DET_mask) == (last & SStatus_DET_mask)) {
			stable += PAIDE_DEB_POLL;
			if ((cur & SStatus_DET_mask) == SStatus_DET_DEV_NE &&
			    t < PAIDE_DEB_TIMEOUT)
				continue;
			if (stable >= PAIDE_DEB_STABLE)
				return cur;
			continue;
		}
		last = cur;
		stable = 0;
		if (t >= PAIDE_DEB_TIMEOUT)
			return -1;
	}
}

/*
 * COMRESET as Linux's sata_link_hardreset does it, with padre_io's PHY setup
 * around it (sata_init_chan): +0x88 and +0x80 take their reset values
 * before the COMRESET, and +0x80 its run value 5 ms after it. libata then
 * leaves SStatus alone for 200 ms, since some PHYs react badly to reads
 * right after the reset, and debounces DET. A link that does not come up
 * gets another COMRESET, up to the three padre_io allows. Then the other
 * bits RAIDiator keeps in +0x80 go back, with the channel's interrupts on;
 * without them Ultra-DMA mode setting failed. SError is cleared, as after
 * any COMRESET.
 */
static int
paide_link_reset(struct ata_channel *chp, int flags)
{
	struct paide_softc * const sc = (struct paide_softc *)CHAN_TO_WDC(chp);
	struct wdc_regs * const wdr = CHAN_TO_WDC_REGS(chp);
	const uint32_t scontrol = SControl_IPM_NONE | SCONTROL_SPD;
	int64_t sstatus = 0;
	int try;

	ata_channel_lock_owned(chp);

	for (try = 0; try < PAIDE_LINK_TRIES; try++) {
		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PHY1,
		    PHY1_INIT);
		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PHY0,
		    PHY0_RESET);
		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SCONTROL, scontrol | SControl_DET_INIT);
		ata_delay(chp, 50, "sataup", flags);
		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SCONTROL, scontrol);
		ata_delay(chp, 5, "sataup", flags);
		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PHY0,
		    PHY0_RUN);
		ata_delay(chp, 200, "sataup", flags);

		sstatus = paide_link_debounce(chp, flags);
		if (sstatus >= 0 &&
		    (sstatus & SStatus_DET_mask) != SStatus_DET_DEV_NE)
			break;
	}
	if (sstatus < 0)
		sstatus = bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SSTATUS);
	if (try > 0)
		aprint_normal_dev(chp->ch_atac->atac_dev,
		    "channel %d: %d COMRESETs, sstatus %#x\n", chp->ch_channel,
		    try < PAIDE_LINK_TRIES ? try + 1 : try, (uint32_t)sstatus);

	bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PHY0,
	    sc->sc_phy0[chp->ch_channel] | PHY0_INTR_ACK | PHY0_INTR_EN);
	bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_SERROR,
	    0xffffffff);
	sata_interpret_det(chp, sstatus);
	return sstatus & SStatus_DET_mask;
}

/*
 * wdc_sataprobe, with the reset above. A link lost while waiting for BSY
 * gets reset again, as libata's error handling would.
 */
static void
paide_probe(struct ata_channel *chp)
{
	struct wdc_softc * const wdc = CHAN_TO_WDC(chp);
	struct wdc_regs * const wdr = CHAN_TO_WDC_REGS(chp);
	uint8_t st = 0, cl, ch;
	bool up = false;
	int i, try;

	ata_channel_lock(chp);
	for (try = 0; try < PAIDE_LINK_TRIES && !up; try++) {
		if (paide_link_reset(chp, AT_WAIT) != SStatus_DET_DEV) {
			ata_channel_unlock(chp);
			return;
		}
		for (i = 0; i < PAIDE_PROBE_WAIT * hz; i++) {
			bus_space_write_1(wdr->cmd_iot, wdr->cmd_iohs[wd_sdh],
			    0, WDSD_IBM);
			delay(10);
			st = bus_space_read_1(wdr->cmd_iot,
			    wdr->cmd_iohs[wd_status], 0);
			up = (bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
			    PAIDE_SSTATUS) & SStatus_DET_mask) ==
			    SStatus_DET_DEV;
			if (!up || (st & WDCS_BSY) == 0)
				break;
			ata_delay(chp, 1, "sataprb", AT_WAIT);
		}
		if (!up)
			aprint_error_dev(chp->ch_atac->atac_dev,
			    "channel %d: link lost after reset\n",
			    chp->ch_channel);
		else if (i == PAIDE_PROBE_WAIT * hz)
			aprint_error_dev(chp->ch_atac->atac_dev,
			    "channel %d: BSY never cleared, status %#x\n",
			    chp->ch_channel, st);
	}
	cl = bus_space_read_1(wdr->cmd_iot, wdr->cmd_iohs[wd_cyl_lo], 0);
	ch = bus_space_read_1(wdr->cmd_iot, wdr->cmd_iohs[wd_cyl_hi], 0);
	if (atabus_alloc_drives(chp, wdc->wdc_maxdrives) == 0)
		chp->ch_drive[0].drive_type = cl == 0x14 && ch == 0xeb ?
		    ATA_DRIVET_ATAPI : ATA_DRIVET_ATA;
	ata_channel_unlock(chp);
}

/* wdc waits for BSY to drop afterwards. */
static void
paide_reset(struct ata_channel *chp, int poll)
{

	(void)paide_link_reset(chp,
	    poll == PAIDE_RESET_SLEEP ? AT_WAIT : AT_POLL);
}

/*
 * The channel's line, as padre_sata_intr takes it: +0x84 shows a pending
 * drive interrupt in bit 3, hot plug in bits 1 and 2 and power management in
 * bit 0, and setting the enable and acknowledge bits in +0x80 rearms it.
 * The line is rearmed before wdc runs, after a status read has dropped the
 * drive's interrupt: wdc may start the next command, and an acknowledge
 * after that lost its completion. The drive can raise its interrupt before
 * the MC engine has drained, so a DMA command waits briefly for the engine.
 *
 * A completion on one channel while the other's handler ran was lost, so
 * both lines share a handler that goes on while either channel shows a
 * drive interrupt.
 */
static int
paide_intr(void *arg)
{
	struct paide_softc * const sc = arg;
	bool more;
	int i, n;

	for (n = 0; n < PAIDE_NCHANNELS; n++)
		paide_chan_intr(sc, n);
	for (i = 0; i < PAIDE_INTR_ROUNDS; i++) {
		more = false;
		for (n = 0; n < PAIDE_NCHANNELS; n++)
			if (bus_space_read_4(&paide_bst,
			    sc->sc_regs[n].cmd_baseioh, PAIDE_PIOSTAT) &
			    PAIDE_PIOSTAT_INTRQ) {
				paide_chan_intr(sc, n);
				more = true;
			}
		if (!more)
			break;
	}
	return 1;
}

static void
paide_chan_intr(struct paide_softc *sc, int n)
{
	struct ata_channel * const chp = sc->sc_chp[n];
	struct wdc_regs * const wdr = &sc->sc_regs[n];
	uint32_t ev;
	int i;

	ev = bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PIOSTAT);
	if (ev & PAIDE_PIOSTAT_EVENT) {
		/* A link change: report it, at most once a second. */
		static struct timeval last;
		static const struct timeval interval = { 1, 0 };
		const uint32_t serr = bus_space_read_4(wdr->cmd_iot,
		    wdr->cmd_baseioh, PAIDE_SERROR);

		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SERROR, 0xffffffff);
		if (ratecheck(&last, &interval))
			aprint_error_dev(chp->ch_atac->atac_dev,
			    "channel %d: link event %#x, sstatus %#x "
			    "serror %#x\n", n, ev,
			    bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
			    PAIDE_SSTATUS), serr);
	}
	if (chp->ch_flags & ATACH_DMA_WAIT)
		for (i = 0; i < PAIDE_DMA_DRAIN; i++) {
			if ((bus_space_read_4(&paide_bst, sc->sc_mch,
			    PAIDE_MCDMA_CH(n) + MCDMA_FFCTRL) &
			    MCDMA_FFCTRL_ACT) == 0)
				break;
			delay(1);
		}
	(void)bus_space_read_1(wdr->cmd_iot, wdr->cmd_iohs[wd_status], 0);
	bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PHY0,
	    bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh, PAIDE_PHY0) |
	    PHY0_INTR_ACK | PHY0_INTR_EN);
	(void)wdcintr(chp);
}

static int
paide_pio_wait(struct ata_channel *chp, uint32_t bit)
{
	struct wdc_regs * const wdr = CHAN_TO_WDC_REGS(chp);
	int i;

	for (i = 0; i < PAIDE_SPIN; i++)
		if (bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_PIOSTAT) & bit)
			return 0;
	return ETIMEDOUT;
}

static void
paide_datain(struct ata_channel *chp, int flags, void *buf, size_t len)
{
	struct wdc_regs * const wdr = CHAN_TO_WDC_REGS(chp);
	const bool swap = (flags & ATA_DRIVE_NOSTREAM) != 0;
	uint16_t *p = buf;
	uint16_t w;

	for (; len >= 2; len -= 2) {
		if (paide_pio_wait(chp, PAIDE_PIOSTAT_RDY) != 0) {
			aprint_error_dev(chp->ch_atac->atac_dev,
			    "channel %d: PIO read timed out\n", chp->ch_channel);
			return;
		}
		w = bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh, 0);
		*p++ = swap ? bswap16(w) : w;
	}
}

static void
paide_dataout(struct ata_channel *chp, int flags, void *buf, size_t len)
{
	struct wdc_regs * const wdr = CHAN_TO_WDC_REGS(chp);
	const bool swap = (flags & ATA_DRIVE_NOSTREAM) != 0;
	const uint16_t *p = buf;

	for (; len >= 2; len -= 2) {
		if (paide_pio_wait(chp, PAIDE_PIOSTAT_ROOM) != 0) {
			aprint_error_dev(chp->ch_atac->atac_dev,
			    "channel %d: PIO write timed out\n", chp->ch_channel);
			return;
		}
		bus_space_write_4(wdr->cmd_iot, wdr->cmd_baseioh, 0,
		    swap ? bswap16(*p) : *p);
		p++;
	}
}

static int
paide_dma_alloc(struct paide_softc *sc, int n)
{
	struct paide_dma * const pd = &sc->sc_dma[n];
	bus_dma_segment_t seg;
	int error, rseg;

	error = bus_dmamem_alloc(sc->sc_dmat, MAXPHYS, PAGE_SIZE, 0, &seg, 1,
	    &rseg, BUS_DMA_WAITOK);
	if (error != 0)
		return error;
	error = bus_dmamem_map(sc->sc_dmat, &seg, 1, MAXPHYS, &pd->pd_kva,
	    BUS_DMA_WAITOK);
	if (error == 0)
		error = bus_dmamap_create(sc->sc_dmat, MAXPHYS, 1, MAXPHYS, 0,
		    BUS_DMA_WAITOK, &pd->pd_map);
	if (error == 0)
		error = bus_dmamap_load_raw(sc->sc_dmat, pd->pd_map, &seg, 1,
		    MAXPHYS, BUS_DMA_WAITOK);
	return error;
}

/* The channels have no timing to set; wdc sends the drive SET FEATURES. */
static void
paide_set_modes(struct ata_channel *chp)
{
}

static int
paide_dma_init(void *v, int channel, int drive, void *databuf, size_t datalen,
    int flags)
{
	struct paide_softc * const sc = v;
	struct paide_dma * const pd = &sc->sc_dma[channel];

	if (datalen > MAXPHYS)
		return EINVAL;	/* wdc falls back to PIO */
	pd->pd_buf = databuf;
	pd->pd_len = datalen;
	pd->pd_read = (flags & WDC_DMA_READ) != 0;
	if (pd->pd_read)
		bus_dmamap_sync(sc->sc_dmat, pd->pd_map, 0, datalen,
		    BUS_DMASYNC_PREREAD);
	else {
		memcpy(pd->pd_kva, databuf, datalen);
		bus_dmamap_sync(sc->sc_dmat, pd->pd_map, 0, datalen,
		    BUS_DMASYNC_PREWRITE);
	}
	return 0;
}

/* Clearing the enable bit and setting it again empties the FIFO. */
static void
paide_dma_reset(struct paide_softc *sc, int channel)
{
	const bus_size_t o = PAIDE_MCDMA_CH(channel) + MCDMA_FFCTRL;
	const uint32_t cfg = bus_space_read_4(&paide_bst, sc->sc_mch, o) &
	    MCDMA_FFCTRL_CFG;

	bus_space_write_4(&paide_bst, sc->sc_mch, o, cfg);
	bus_space_write_4(&paide_bst, sc->sc_mch, o, cfg | MCDMA_FFCTRL_EN);
}

/*
 * As LP does before a command: route the channel past DJ, wait for the
 * engine, reset the FIFO, arm.
 */
static void
paide_dma_start(void *v, int channel, int drive)
{
	struct paide_softc * const sc = v;
	struct paide_dma * const pd = &sc->sc_dma[channel];
	const bus_size_t ch = PAIDE_MCDMA_CH(channel);
	int i;

	bus_space_write_4(&paide_bst, sc->sc_djh, channel * 4, DJ_CH_DIRECT);
	for (i = 0; i < PAIDE_SPIN; i++)
		if ((bus_space_read_4(&paide_bst, sc->sc_mch,
		    ch + MCDMA_FFCTRL) & MCDMA_FFCTRL_ACT) == 0)
			break;
	if (i == PAIDE_SPIN)
		aprint_error_dev(sc->sc_wdc.sc_atac.atac_dev,
		    "channel %d: DMA engine busy\n", channel);
	paide_dma_reset(sc, channel);
	bus_space_write_4(&paide_bst, sc->sc_mch, ch + MCDMA_ADDR,
	    pd->pd_map->dm_segs[0].ds_addr);
	bus_space_write_4(&paide_bst, sc->sc_mch, ch + MCDMA_LEN,
	    pd->pd_len | MCDMA_LEN_EOP | (pd->pd_read ? MCDMA_LEN_WRT : 0));
}

static int
paide_dma_finish(void *v, int channel, int drive, int force)
{
	struct paide_softc * const sc = v;
	struct paide_dma * const pd = &sc->sc_dma[channel];
	struct wdc_regs * const wdr = &sc->sc_regs[channel];

	const bool done = (bus_space_read_4(&paide_bst, sc->sc_mch,
	    PAIDE_MCDMA_CH(channel) + MCDMA_FFCTRL) & MCDMA_FFCTRL_ACT) == 0 &&
	    (bus_space_read_4(&paide_bst, sc->sc_mch,
	    PAIDE_MCDMA_CH(channel) + MCDMA_LEN) & MCDMA_LEN_COUNT) == 0 &&
	    (bus_space_read_1(wdr->ctl_iot, wdr->ctl_ioh, 0) & WDCS_BSY) == 0;
	int rv = 0;

	if (force == WDC_DMAEND_END) {
		if (!done)
			return WDC_DMAST_NOIRQ;
	} else if (done) {
		/* A lost interrupt: the transfer did finish. */
		force = WDC_DMAEND_END;
	} else {
		aprint_error_dev(sc->sc_wdc.sc_atac.atac_dev,
		    "channel %d: DMA abort, MC %#x %#x %#x, st %#x, pio %#x, "
		    "sstatus %#x serror %#x\n", channel,
		    bus_space_read_4(&paide_bst, sc->sc_mch,
		    PAIDE_MCDMA_CH(channel) + MCDMA_FFCTRL),
		    bus_space_read_4(&paide_bst, sc->sc_mch,
		    PAIDE_MCDMA_CH(channel) + MCDMA_ADDR),
		    bus_space_read_4(&paide_bst, sc->sc_mch,
		    PAIDE_MCDMA_CH(channel) + MCDMA_LEN),
		    bus_space_read_1(wdr->ctl_iot, wdr->ctl_ioh, 0),
		    bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_PIOSTAT),
		    bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SSTATUS),
		    bus_space_read_4(wdr->cmd_iot, wdr->cmd_baseioh,
		    PAIDE_SERROR));
		paide_dma_reset(sc, channel);
		rv = WDC_DMAST_ERR;
	}
	if (pd->pd_read) {
		bus_dmamap_sync(sc->sc_dmat, pd->pd_map, 0, pd->pd_len,
		    BUS_DMASYNC_POSTREAD);
		if (force == WDC_DMAEND_END)
			memcpy(pd->pd_buf, pd->pd_kva, pd->pd_len);
	}
	return rv;
}
