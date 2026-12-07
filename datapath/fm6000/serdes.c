/* SPDX-License-Identifier: Apache-2.0 */
/* Bringing one SerDes lane up. See serdes.h for provenance and caveats. */

/*
 * The two rate constants, and where they come from.
 *
 * These used to be bare numbers with no justification: 0x1b into register
 * 0's bits [6:1], 0x40 into registers 54 and 59. The prior work on this
 * chassis had recorded that the SDK computes them and that the computation
 * "has not been decoded", so anything here was a guess that happened to be
 * copied from a lane that worked.
 *
 * It is decoded now, and it is not arithmetic -- it is a four-entry table
 * chosen by the port's line rate in Mb/s:
 *
 *      rate <= 1250    0x13   0x63
 *      rate <= 3125    0x01   0x06
 *      rate <= 6250    0x01   0x09
 *      otherwise       0x1b   0x40
 *
 * Those thresholds are the SerDes rates the datasheet lists in §6.5 -- 1.25,
 * 3.125, 6.25 and 10.3125 GbE -- so the last entry is the 10G one, and it is
 * what this board needs on every front-panel port.
 *
 * So the values were right. What was missing was any reason to believe them,
 * and a name: the first is a divider selector, the second a width, and both
 * follow from the rate rather than from the lane.
 *
 * [Facts recovered from fm6000EnableSerDes by static analysis; the code here
 * is ours and the table is a fact about the part, the same standing as a
 * register address.]
 */
#define FM_SERDES_RATE_DIV	0x1bu	/* register 0, bits [6:1] */
#define FM_SERDES_RATE_WIDTH	0x40u	/* registers 54 and 59, bits [6:0] */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "regs.h"
#include "sbus.h"
#include "serdes.h"

/*
 * Front-panel port to EPL, lane and SBus device.
 *
 * The EPL and lane come from the board's FDL. The SBus device ids were
 * confirmed on hardware: EPL 14 lane 0 is 0x49 and lane 1 is 0x4a, EPL 16
 * lane 0 is 0x45 -- consecutive within an EPL, which is what Table 9-4's
 * four-addresses-per-EPL says and an independent check on both.
 *
 * ⚠ EIGHT PORTS, NOT FIFTY-TWO. The EPL-to-SBus permutation is established
 * for EPL 14 and EPL 16 only. Extending this table without establishing the
 * rest would bury eight facts in forty-four guesses, and a lane enable sent
 * to the wrong SerDes looks exactly like a port that will not come up.
 */
static void nap_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&t, NULL);
}

static const struct fm_port ports[] = {
	/* port epl lane  dev   rxpol txpol  drive pre post   -- from the FDL */
	{  1,  14,  0,  0x49,   0,    1,      4,   0,  5 },
	{  2,  16,  0,  0x45,   0,    0,      4,   1,  5 },
	{  3,  14,  1,  0x4a,   0,    1,      4,   1,  5 },
	{  4,  16,  1,  0x46,   1,    0,      4,   1,  5 },
	{  5,  14,  2,  0x4b,   0,    1,      4,   0,  5 },
	{  6,  16,  2,  0x47,   1,    0,      4,   0,  5 },
	{  7,  14,  3,  0x4c,   0,    1,      4,   0,  5 },
	{  8,  16,  3,  0x48,   1,    0,      4,   0,  5 },
};

const struct fm_port *fm_port_lookup(int port)
{
	size_t i;

	for (i = 0; i < sizeof(ports) / sizeof(ports[0]); i++)
		if (ports[i].port == port)
			return &ports[i];
	return NULL;
}

/*
 * The SBus device for a port's SerDes: the table's own value, not a lookup.
 *
 * ⚠ DO NOT "FIX" THIS BY DERIVING IT FROM fm_sbus_epl_base(). I did, and it
 * is wrong, and the way it is wrong is instructive.
 *
 * The port table gives EPL 14 lane 0 the SBus device 0x49. In the
 * datasheet's Table 9-4, 0x49 belongs to EPL[24] and EPL[14] sits at 0x29 --
 * so the table appears to contradict our own transcription, and deriving
 * the device from the EPL number looks like an obvious tidy-up.
 *
 * It is not, because the two numbers are in different spaces. The EPL
 * register blocks are indexed in one order and the SBus ring is wired in
 * another -- the datasheet says as much, "the order on the ring is
 * physical, not numerical" -- and the board's FDL numbers EPLs in the
 * register space. Both values in a row are right; neither derives from the
 * other.
 *
 * Measured, with a test that can tell the candidates apart: configuring
 * SerDes 0x49 makes EPL 14 lane 0 assert SerXmit (PORT_STATUS 0x815);
 * configuring 0x29 leaves it clear (0x015). The earlier note claimed these
 * ids were "confirmed on hardware" on the grounds that lanes are
 * consecutive within an EPL -- which is true of both candidates and
 * confirms nothing. SerXmit is the discriminating observation.
 */
static uint8_t fm_port_sbus_dev(const struct fm_port *p)
{
	return (uint8_t)p->dev;
}

int fm_lane_status(struct fm6000 *d, const struct fm_port *p, uint32_t *out)
{
	return fm_rd(d, FM6000_EPL_LANE(p->epl, p->lane), out);
}

static void set(struct fm_lane_report *rep, int step, int rv,
		const char *what, const char *note)
{
	rep->step[step].rv = rv;
	rep->step[step].what = what;
	rep->step[step].note = note;
	if (step > rep->reached)
		rep->reached = step;
}

/*
 * Read, modify, write one SerDes register.
 *
 * ⚠ The read and the write are not the same register. A SerDes register has
 * separate read and write views at one number, so this reads the observable
 * state, computes from it, and writes the control -- which is what the
 * vendor's own routine does. It is not verifiable by reading back, and
 * nothing here tries.
 */
static int rmw(struct fm6000 *d, uint8_t dev, uint8_t reg,
	       uint32_t and_m, uint32_t or_m, uint32_t xor_m)
{
	uint32_t v = 0;
	int rv;

	rv = fm_sbus_read(d, dev, reg, &v);
	if (rv != FM_OK)
		return rv;
	return fm_sbus_write(d, dev, reg, ((v & and_m) | or_m) ^ xor_m);
}

/*
 * Poll one SerDes register until every bit in `bits` is set.
 *
 * ⚠ THE BUDGET IS THE POINT. The vendor waits up to 4999 milliseconds here,
 * and the earlier replay-based attempt on this chassis issued about seven
 * reads and moved on -- three orders of magnitude short, which presents as a
 * lane that never comes up rather than as a timeout.
 */
#define LANE_WAIT_MS 5000

static int wait_bits(struct fm6000 *d, uint8_t dev, uint8_t reg, uint32_t bits)
{
	unsigned i;

	for (i = 0; i < LANE_WAIT_MS; i++) {
		uint32_t v = 0;
		int rv = fm_sbus_read(d, dev, reg, &v);

		if (rv != FM_OK)
			return rv;
		if ((v & bits) == bits)
			return FM_OK;
		nap_ms(1);
	}
	return FM_ETIMEOUT;
}

int fm_lane_enable(struct fm6000 *d, const struct fm_port *p,
		   struct fm_lane_report *rep)
{
	uint8_t dev = fm_port_sbus_dev(p);
	uint32_t eb = FM6000_EPL_LANE(p->epl, 0);
	int rv;

	memset(rep, 0, sizeof(*rep));

	/*
	 * ⚠ THE DEVICE RESET IS NOT OPTIONAL. SBus writes to a SerDes do not
	 * take without it, and the vendor's own boot capture issues exactly
	 * two in 389,809 lines -- to the two SerDes belonging to the two ports
	 * that worked. A capture of a boot where fifty cages are empty does
	 * not show you the step the other two needed.
	 */
	rv = fm_sbus_device_reset(d, dev);
	set(rep, FM_LANE_RESET, rv, "SBus device reset", NULL);
	if (rv != FM_OK)
		return rv;

	/* Polarity before enable, as the vendor does. Which lanes are inverted
	 * is board routing and comes from the port table. */
	if ((rv = rmw(d, dev, 11, ~0x4u, p->txpol ? 0x4u : 0, 0)) == FM_OK)
		rv = rmw(d, dev, 7, ~0x10u, p->rxpol ? 0x10u : 0, 0);
	set(rep, FM_LANE_POLARITY, rv, "regs 11, 7: tx and rx polarity", NULL);
	if (rv != FM_OK)
		return rv;

	/* Hold the RX datapath down while the rate is selected. */
	rv = rmw(d, dev, 34, ~0x3u, 0, 0);
	set(rep, FM_LANE_QUIESCE, rv, "reg 34: hold RX datapath in reset", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * Turn KR training off.
	 *
	 * This is the step the prior work on this chassis listed as "not
	 * decoded" and skipped. It is one register: 0x5a, clear bit 1 and set
	 * bit 0, and the vendor's own lane enable does it here -- after the
	 * receive datapath is held down and before the rate is selected.
	 *
	 * KR training is the backplane-copper negotiation. This board is SFP+
	 * fibre, so it has to be off, and the default is not knowable by
	 * reading: the SerDes read and write spaces are different, so reg 0x5a
	 * matching a working lane on a read says nothing about what the write
	 * space holds.
	 *
	 * [Operation recovered from fm6000SetSerDesKrTraining by static
	 * analysis. One register and two bits, which is a fact about the part.]
	 */
	rv = rmw(d, dev, 0x5a, ~0x2u, 0x1u, 0);
	set(rep, FM_LANE_QUIESCE, rv, "reg 0x5a: KR training off", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * Rate select and lane enable. This is the step the first attempt
	 * skipped, and skipping it is why the PLL had nothing to lock to:
	 * reg 0 carries the rate code and the enable bit, and 54 and 59 the
	 * 10G divider.
	 */
	if ((rv = rmw(d, dev, 0, ~0x7fu,
		      ((uint32_t)FM_SERDES_RATE_DIV << 1) | 1u, 0)) == FM_OK &&
	    (rv = fm_sbus_write(d, dev, 29, 0)) == FM_OK &&
	    (rv = rmw(d, dev, 54, ~0x7fu, FM_SERDES_RATE_WIDTH, 0)) == FM_OK &&
	    (rv = rmw(d, dev, 59, ~0x7fu, FM_SERDES_RATE_WIDTH, 0)) == FM_OK)
		rv = rmw(d, dev, 23, ~0x1fu, 0x10u, 0);
	set(rep, FM_LANE_RATE, rv,
	    "regs 0, 29, 54, 59, 23: 10G rate select and lane enable", NULL);
	if (rv != FM_OK)
		return rv;
	nap_ms(7);

	rv = rmw(d, dev, 34, ~0u, 0x3u, 0);
	set(rep, FM_LANE_RELEASE, rv, "reg 34: release RX datapath", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ SERDES_CFG_LO.RefSel MUST BE SET BEFORE WAITING FOR PLL LOCK.
	 *
	 * SERDES_CFG_LO[11:6] = RefSel selects the reference clock source for
	 * the analog SerDes PLL.  The power-on default is 0 (no valid clock).
	 * Without writing RefSel = 0x1b here, the PLL has no target frequency
	 * and reg 15 bit 3 never asserts, regardless of how long we wait.
	 *
	 * SERDES_RX_CFG enables the RX path (RxEn=1); the PLL lives in the RX
	 * signal chain and needs the path powered before it will run.
	 *
	 * Both are EPL hardware registers (written via LBUS), not SBus SerDes
	 * registers.  They are written again in FM_LANE_SERDES; the second
	 * write is idempotent but kept for the complete record.
	 */
	{
		uint32_t lb = FM6000_EPL_LANE(p->epl, p->lane);

		if ((rv = fm_wr(d, lb + FM6000_EPL_SERDES_CFG_LO,
				FM6000_EPL_SERDES_CFG_LO_10G)) == FM_OK)
			rv = fm_wr(d, lb + FM6000_EPL_SERDES_RX_CFG,
				   FM6000_EPL_SERDES_RX_10G);
	}
	set(rep, FM_LANE_REFCLK, rv,
	    "SERDES_CFG_LO RefSel=0x1b, SERDES_RX_CFG RxEn=1", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ PLL lock is reg 15 BIT 3, and bit 3 alone. An earlier version of
	 * this waited on bits 0 and 3 together, from a superseded reading, and
	 * timed out for five seconds on a chip whose PLL was already locked --
	 * bit 0 does not set on this part.
	 */
	rv = wait_bits(d, dev, 15, 0x8u);
	set(rep, FM_LANE_PLL, rv, "wait reg 15 bit 3: PLL lock",
	    rv == FM_ETIMEOUT ? "the rate select above it is where to look" : NULL);
	if (rv != FM_OK)
		return rv;

	if ((rv = rmw(d, dev, 6, ~0u, 0x8u, 0)) == FM_OK)
		rv = rmw(d, dev, 3, ~0u, 0x1u, 0);
	set(rep, FM_LANE_TXRX, rv, "regs 6, 3: RX and TX enable", NULL);
	if (rv != FM_OK)
		return rv;

	if ((rv = rmw(d, dev, 31, ~0x7eu, (8u & 0x3f) << 1, 0)) == FM_OK)
		rv = rmw(d, dev, 38, ~0u, 0x1u, 0);
	set(rep, FM_LANE_SIGDET, rv,
	    "regs 31, 38: signal-detect threshold and commit", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ THE EPL LANE MUST BE ACTIVE BEFORE THE TX EQUALISER WILL LATCH.
	 * The vendor's SBus write path checks the EPL's per-lane status before
	 * letting a write through, so the order here is load-bearing: enable
	 * the lane in the EPL, THEN write the equaliser.
	 *
	 * The Active bit is 1 << (19 + lane) in EPL_CFG_A, and the PCS type
	 * goes in EPL_CFG_B as four bits per lane.
	 */
	{
		uint32_t a = 0;

		uint32_t b = 0;

		/*
		 * ⚠ READ-MODIFY-WRITE, NOT A PLAIN WRITE. Four lanes share this
		 * register, so writing the selector on its own takes the other
		 * three down with it -- and it also clears the upper bits the
		 * boot sequence left there. Writing 3 absolutely here left
		 * CFG_B at 0x00000003 against a forwarding chip's 0x00090033,
		 * which is the difference between configuring one lane and
		 * wiping the EPL.
		 *
		 * Bit 16 is set because a forwarding chip has it and a booted
		 * one does not; what it selects is not established. [UNKNOWN]
		 */
		rv = fm_rd(d, eb + FM6000_EPL_CFG_SLOT + FM6000_EPL_CFG_B_OFF, &b);
		if (rv == FM_OK) {
			/*
			 * ⚠ THROUGH PCS_DISABLE, NOT STRAIGHT TO THE MODE.
			 *
			 * Datasheet §6.8.9, "Changing PCS Mode": the correct
			 * method is to set PCS_DISABLE first and then the
			 * desired mode. This used to be one read-modify-write
			 * from whatever the selector held to 10GBASE-R, which
			 * happens to start from disable on a freshly booted
			 * chip and does not on a port being reconfigured --
			 * so it worked exactly often enough not to be
			 * noticed.
			 *
			 * Two writes, and the first one is not redundant.
			 */
			b &= ~(0xfu << (4 * p->lane));
			b |= (uint32_t)FM6000_EPL_PCS_DISABLE << (4 * p->lane);
			b |= 1u << 16;
			rv = fm_wr(d, eb + FM6000_EPL_CFG_SLOT +
				      FM6000_EPL_CFG_B_OFF, b);
		}
		if (rv == FM_OK) {
			b &= ~(0xfu << (4 * p->lane));
			b |= (uint32_t)FM6000_EPL_PCS_10GBASE_R << (4 * p->lane);
			rv = fm_wr(d, eb + FM6000_EPL_CFG_SLOT +
				      FM6000_EPL_CFG_B_OFF, b);
		}
		if (rv == FM_OK)
			rv = fm_rd(d, eb + FM6000_EPL_CFG_SLOT + FM6000_EPL_CFG_A_OFF, &a);
		if (rv == FM_OK)
			rv = fm_wr(d, eb + FM6000_EPL_CFG_SLOT + FM6000_EPL_CFG_A_OFF,
				   a | (1u << (19 + p->lane)));
	}
	set(rep, FM_LANE_EPL, rv, "EPL_CFG_B PcsSel and EPL_CFG_A Active", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ THE PER-LANE EPL SERDES REGISTERS MUST BE WRITTEN OR THE LANE
	 * NEVER LOCKS. Without these writes:
	 *   - SERDES_TX_CFG_lo stays 0 (TxEn=0, EPL TX path disabled)
	 *   - LANE_CFG bits 19,18 stay 0 (EPL TX and RX held in reset)
	 *   - LANE_STATUS stays 0x000 regardless of what the SBus sequence did
	 *
	 * The LANE_CFG write uses a two-step latch sequence: strobe bits 24,23
	 * must be set in the first write and cleared in the second. Writing
	 * only the final value does not release the paths from reset.
	 *
	 * SERDES_TX_CFG_lo carries per-port equalization: EqPre[14:12] and
	 * EqPost[11:8] come from the port table, everything else is fixed.
	 * SERDES_CFG_lo encodes RefSel[11:6]=0x1b for the 10G reference clock
	 * on this board; SERDES_RX_CFG, TX_HI and SIG_DET are 10G constants.
	 *
	 * [Determined by comparing cold-state and forwarding-state register
	 * dumps on hardware; EQ field encoding confirmed against two ports
	 * with different pre/post values. All are EPL hardware facts.]
	 */
	{
		uint32_t lb = FM6000_EPL_LANE(p->epl, p->lane);
		uint32_t tx_lo = FM6000_EPL_SERDES_TX_BASE |
				 (p->txpol ? FM6000_EPL_SERDES_TX_POLINV : 0u) |
				 ((uint32_t)(p->pre  & 0x7u) << 12) |
				 ((uint32_t)(p->post & 0xfu) <<  8);
		uint32_t rx_cfg = FM6000_EPL_SERDES_RX_10G |
				  (p->rxpol ? FM6000_EPL_SERDES_RX_POLINV : 0u);

		if ((rv = fm_wr(d, lb + FM6000_EPL_SERDES_CFG_LO,
				FM6000_EPL_SERDES_CFG_LO_10G)) == FM_OK &&
		    (rv = fm_wr(d, lb + FM6000_EPL_SERDES_TX_LO,  tx_lo)) == FM_OK &&
		    (rv = fm_wr(d, lb + FM6000_EPL_SERDES_TX_HI,
				FM6000_EPL_SERDES_TX_HI_10G)) == FM_OK &&
		    (rv = fm_wr(d, lb + FM6000_EPL_SERDES_RX_CFG, rx_cfg)) == FM_OK &&
		    (rv = fm_wr(d, lb + FM6000_EPL_SERDES_SIG_DET,
				FM6000_EPL_SERDES_SIG_10G)) == FM_OK)
			/* LANE_CFG last: strobe then release. */
			if ((rv = fm_wr(d, lb + FM6000_EPL_SERDES_LANE_CFG,
					FM6000_EPL_SERDES_LANE_STROBE)) == FM_OK)
				rv = fm_wr(d, lb + FM6000_EPL_SERDES_LANE_CFG,
					   FM6000_EPL_SERDES_LANE_10G);
	}
	set(rep, FM_LANE_SERDES, rv, "per-lane SERDES_CFG, TX/RX path, LANE_CFG", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ MAC_CFG MUST BE PROGRAMMED OR THE MAC PASSES NO FRAMES. Left at its
	 * reset value (40000000 0 0 5381) the lane links, the PCS locks and the
	 * FIFO pointers cycle, but not one frame crosses the MAC in either
	 * direction. These four words are what a forwarding 10G port holds
	 * (identical on et1 and et2 of a working chip); with them front-panel
	 * RX reaches the CPU and TX reaches the link partner. [install367,
	 * hardware-confirmed 2026-11-29; field meanings not yet decoded]
	 */
	{
		static const uint32_t mac_cfg[4] = {
			0x2000033cu, 0x400003e0u, 0x00002414u, 0x00001841u
		};
		uint32_t lb = FM6000_EPL_LANE(p->epl, p->lane);
		unsigned w;

		for (w = 0; w < 4 && rv == FM_OK; w++)
			rv = fm_wr(d, lb + FM6000_EPL_MAC_CFG + w, mac_cfg[w]);
	}
	set(rep, FM_LANE_SERDES, rv, "MAC_CFG (frame path)", NULL);
	if (rv != FM_OK)
		return rv;

	/* The transmit equaliser, from the board's own per-port routing data. */
	{
		uint32_t r61 = 0, r62 = 0, r65 = 0;

		if ((rv = fm_sbus_read(d, dev, 61, &r61)) == FM_OK &&
		    (rv = fm_sbus_read(d, dev, 62, &r62)) == FM_OK &&
		    (rv = fm_sbus_read(d, dev, 65, &r65)) == FM_OK) {
			r61 = (r61 & ~0x3cu) | ((uint32_t)(p->drive & 0xf) << 2);
			r65 = (r65 & ~0x0cu) | ((uint32_t)((p->pre >> 2) & 1) << 2);
			r62 = (r62 & ~0xffu) | ((uint32_t)(p->post & 0xf) << 4) |
			      ((uint32_t)(p->pre & 0x3) << 2) | 0x3u;
			if ((rv = fm_sbus_write(d, dev, 61, r61)) == FM_OK &&
			    (rv = fm_sbus_write(d, dev, 62, r62)) == FM_OK)
				rv = fm_sbus_write(d, dev, 65, r65);
		}
	}
	set(rep, FM_LANE_TXEQ, rv, "regs 61, 62, 65: transmit equaliser", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ THE DATAPATH ENABLE, and dropping it is why the receiver saw
	 * nothing. Everything above configures the lane; this is what puts the
	 * RX and TX datapaths into service. Without it the transmitter runs --
	 * SerXmit sets -- and signal detect never asserts no matter what light
	 * is arriving, which is a confusing failure because the optic reports
	 * healthy receive power the whole time.
	 */
	rv = rmw(d, dev, 13, ~0u, 0x11u, 0);
	set(rep, FM_LANE_DATAPATH, rv, "reg 13: datapath enable", NULL);
	if (rv != FM_OK)
		return rv;

	/*
	 * ⚠ THE ACCEPTANCE TEST IS LANE_STATUS, NOT SIGNAL DETECT.
	 *
	 * This used to wait on reg 20 bit 6 and report a timeout. That wait was
	 * wrong: a port that links and forwards reads reg 20 = 0x14 with bit 6
	 * CLEAR, exactly as a dark one does -- measured on this chassis on both
	 * a working and a non-working port, which is why sweeping the threshold
	 * across its whole range moved nothing. There was nothing to move.
	 *
	 * What separates the two is the lane's own status word at +0x38:
	 * 0x940 on a lane that has locked, 0x00000000 on one that has not. So
	 * that is what is waited on, and PORT_STATUS 0x8c0 is its confirmation
	 * at the port level.
	 */
	{
		uint32_t ls = 0;
		unsigned k;

		rv = FM_ETIMEOUT;
		for (k = 0; k < LANE_WAIT_MS; k++) {
			if (fm_rd(d, FM6000_EPL_LANE(p->epl, p->lane) + 0x38, &ls) != FM_OK)
				break;
			if (ls != 0) {
				rv = FM_OK;
				break;
			}
			nap_ms(1);
		}
		rep->lane_status = ls;
	}
	set(rep, FM_LANE_LOCK, rv, "wait lane +0x38: receiver lock",
	    rv == FM_ETIMEOUT ? "stays 0x00000000 -- the receiver is not "
				"recovering the signal" : NULL);

	/*
	 * DFE (Decision Feedback Equaliser) tuning. Skip on a dark lane
	 * (lane lock timed out) -- without signal there is nothing to train.
	 *
	 * An untrained DFE leaves the eye shut even when plenty of signal is
	 * arriving. ICAL convergence is necessary but not sufficient: ICAL sets
	 * polarity and coarse CTLE but does not train the multi-tap DFE.
	 * On the 7150S-52 et4 specifically, skipping this leaves HeartbeatOk=0
	 * and PORT_STATUS stuck at 0x855 (CDR locked, PCS not synced) even
	 * after ICAL converges. [hardware-confirmed 2026-12-06]
	 */
	if (rv == FM_OK) {
		uint32_t dfe_val = 0;
		int dfe_rv = fm_lane_dfe(d, p, &dfe_val);
		set(rep, FM_LANE_DFE, dfe_rv,
		    "DFE tuning (reg 0x17, 0x2a/0x2b, poll 0x1f/0x2b)", NULL);
		/* Non-fatal: lane may still forward even if DFE times out. */
	}

	(void)fm_lane_status(d, p, &rep->port_status);
	return rv;
}

/*
 * DFE_ICAL_MS: wait for ICAL (reg6 bit7) to converge, or for HeartbeatOk to
 * assert via EPL RxPolarityInvEn (SERDES_RX_CFG bit 25).
 *
 * Two mechanisms can bring up an rxpol=1 lane:
 *
 * PATH A (bring_up_ports pass 1): ICAL has not yet started when DFE runs
 * (reg6 bit7=0 at first read).  DFE writes rxpol=1 immediately, PCS syncs
 * and HeartbeatOk asserts.
 *
 * PATH B (bring_up_ports pass 2): ICAL is already running (reg6 bit7=1).
 * EPL RxPolarityInvEn (bit 25 of SERDES_RX_CFG, written in FM_LANE_SERDES)
 * inverts the signal at the EPL level before SPICO measures it.  HeartbeatOk
 * asserts while ICAL is still running.  The loop exits as soon as HeartbeatOk
 * is observed; no rxpol write is needed.
 *
 * PATH B fallback: ICAL converges before HeartbeatOk asserts.  Write rxpol=1
 * after ICAL so ICAL cannot re-overwrite it.
 *
 * 120 s is generous; in practice path B exits within ~90 s. [2026-12-07]
 */
#define DFE_ICAL_MS         120000

int fm_lane_dfe(struct fm6000 *d, const struct fm_port *p, uint32_t *out)
{
	uint8_t dev = fm_port_sbus_dev(p);
	uint32_t v = 0;
	unsigned i;
	int rv;

	if (out != NULL)
		*out = 0;

	/*
	 * DFE is only needed on lanes with inverted RX polarity.  Running it on
	 * normal-polarity lanes (et1, et2, et3) silently applies bad tap values
	 * and destabilises them -- measured in install396. Skip immediately if
	 * this port does not need polarity correction. [hardware 2026-12-06]
	 */
	if (!p->rxpol)
		return FM_ENOADDR;

	{
		uint32_t r6 = 0, r7 = 0;
		(void)fm_sbus_read(d, dev, 6, &r6);
		(void)fm_sbus_read(d, dev, 7, &r7);
		fprintf(stderr, "nosd-fm6000: DFE dev=0x%02x: start reg6=0x%02x (ICAL=%u) reg7=0x%02x\n",
			dev, r6, (r6 >> 7) & 1u, r7);
	}

	rv = FM_ETIMEOUT;
	for (i = 0; i < (unsigned)DFE_ICAL_MS; i++) {
		if (fm_sbus_read(d, dev, 6, &v) != FM_OK)
			break;
		if (!(v & 0x80u)) {
			rv = FM_OK;	/* ICAL converged */
			break;
		}
		/* Also exit early if EPL RxPolarityInvEn already got HeartbeatOk. */
		if ((i % 100) == 0) {
			uint32_t ps = 0;
			if (fm_lane_status(d, p, &ps) == FM_OK &&
			    (ps & 0x8C0u) == 0x8C0u) {
				fprintf(stderr,
					"nosd-fm6000: DFE dev=0x%02x: HeartbeatOk (EPL path) %u ms ps=0x%03x\n",
					dev, i, ps);
				if (out != NULL)
					*out = ps;
				return FM_OK;
			}
		}
		nap_ms(1);
	}
	{
		uint32_t r7 = 0;
		(void)fm_sbus_read(d, dev, 7, &r7);
		fprintf(stderr, "nosd-fm6000: DFE dev=0x%02x: ICAL %s %u ms reg6=0x%02x reg7=0x%02x\n",
			dev, rv == FM_OK ? "done" : "timeout", i, v, r7);
	}

	if (rv != FM_OK)
		return rv;

	/*
	 * ICAL has converged.  It has left rxpol=0 in reg7 WRITE view.
	 * Override it: read-modify-write to preserve ICAL's other calibration
	 * results (tap values, etc.) while asserting bit 4 = rxpol=1.
	 * ICAL is done and will not overwrite us again.
	 */
	rv = rmw(d, dev, 7, ~0x10u, 0x10u, 0);
	{
		uint32_t r7 = 0;
		(void)fm_sbus_read(d, dev, 7, &r7);
		fprintf(stderr, "nosd-fm6000: DFE dev=0x%02x: wrote rxpol=1 rv=%d reg7-readback=0x%02x\n",
			dev, rv, r7);
	}
	if (rv != FM_OK)
		return rv;

	/* Give the PCS time to sync after the polarity flip. */
	for (i = 0; i < 5000; i++) {
		uint32_t ps = 0;
		if (fm_lane_status(d, p, &ps) == FM_OK && (ps & 0x8C0u) == 0x8C0u) {
			fprintf(stderr,
				"nosd-fm6000: DFE dev=0x%02x: HeartbeatOk after %u ms ps=0x%03x\n",
				dev, i, ps);
			if (out != NULL)
				*out = ps;
			return FM_OK;
		}
		nap_ms(1);
	}

	{
		uint32_t ps = 0;
		(void)fm_lane_status(d, p, &ps);
		fprintf(stderr, "nosd-fm6000: DFE dev=0x%02x: HeartbeatOk timeout ps=0x%03x\n",
			dev, ps);
	}
	return FM_ETIMEOUT;
}

void fm_lane_report_print(const struct fm_lane_report *rep)
{
	int i;

	for (i = 1; i < FM_LANE__COUNT; i++) {
		const char *mark;

		switch (rep->step[i].rv) {
		case FM_OK:       mark = " ok "; break;
		case FM_ENOADDR:  mark = "skip"; break;
		case FM_ETIMEOUT: mark = "TIME"; break;
		default:          mark = "FAIL"; break;
		}
		if (rep->step[i].what == NULL)
			continue;
		printf("  %2d  %s  %s\n", i, mark, rep->step[i].what);
		if (rep->step[i].note != NULL)
			printf("            %s\n", rep->step[i].note);
	}
	printf("\n  LANE_STATUS 0x%08x   (0x940 on a locked lane, 0 on a dark one)\n",
	       rep->lane_status);
	printf("  PORT_STATUS 0x%08x   SerXmit(11)=%d RxLinkUp(6)=%d HeartbeatOk(7)=%d\n",
	       rep->port_status,
	       (rep->port_status >> 11) & 1,
	       (rep->port_status >> 6) & 1,
	       (rep->port_status >> 7) & 1);
	printf("  a forwarding lane reads 0x8c0: all three set\n");
	fflush(stdout);
}
