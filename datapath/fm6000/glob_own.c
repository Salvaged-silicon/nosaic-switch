/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Single global registers the capture used to set, set from NOSaic's design.
 *
 * FRAME_TIME_OUT	0: the frame timestamp never advances, so no frame is
 *			discarded for age (datasheet 5.14: the timestamp
 *			rate is timeOutMult x 1024 PCIe reference clocks).
 *			Linux has no such discard, and the bench never
 *			pauses a port long enough to need one.
 * LED_CFG		the LED stream on, LED_CLK = 125 MHz / (LEDFreq + 1)
 *			/ 2 = 500 Hz: one 97-clock frame (3 bits per MAC)
 *			every ~0.19 s, a visible activity blink (9.9).
 * MOD_MAP_DATA_CTRL	0: every MOD map table indexed by TX port. mod.c reads
 *			only MOD_MAP_DATA_W16E/F (the TPIDs, per port,
 *			porttab.c); W16A-D, W12A, W8A/B are unused.
 * SWEEPER_CFG word 3	PausePeriod 48, PolicerPeriod 0. The pause sweeper's
 *			period is also the egress rate limiter's time unit
 *			T, nominally 96 ns (5.14, table 5-90; the ERL_CFG
 *			values in sramgen.py assume it). 48 is 96 ns if the
 *			sweeper counts a 500 MHz clock -- which clock it
 *			counts is not documented; 48 is also what a vendor
 *			boot sets, so the assumption is the same. No
 *			policers, so no policer sweep. Words 1, 2 (the second
 *			MAC sweeper and its write-back) stay 0, word 4
 *			(SchedPeriod 8, the CM monitor tick off) as the cold
 *			boot sets it, and the FC_MRL limiter likewise: the
 *			capture's later rewrites of them are not played.
 * L2L_MAC_TABLE_CFG	FullTableMode (bit 0, absent from the register
 *			header; 5.11.3): 16 4K sets, 64K entries -- what
 *			fdb.c walks and the capabilities advertise. The two
 *			lookups take the two L2 hash rotations, 0 and 1.
 *			LookupThreshold [13:10] is undocumented: left as the
 *			chip resets it (read-modify-write), as is bit 9.
 */
#include <stdint.h>

#include "glob_own.h"
#include "pci.h"

#define FRAME_TIME_OUT		0x01c01fu
#define LED_CFG			0x01c038u
#define MOD_MAP_DATA_CTRL	0x15f800u
#define L2L_MAC_TABLE_CFG	0x030000u
#define SWEEPER_CFG_3		0x01c04bu
#define PAUSE_PERIOD		48u	/* 96 ns, if the sweeper ticks at 2 ns */

#define PCIE_REFCLK_HZ		125000000u
#define LED_CLK_HZ		500u
#define LED_ENABLE		(1u << 24)

#define MTC_FULL_TABLE		(1u << 0)
#define MTC_ROT0(r)		((uint32_t)(r) << 1)	/* [4:1] */
#define MTC_ROT1(r)		((uint32_t)(r) << 5)	/* [8:5] */
#define MTC_OURS		0x1ffu			/* the bits set here */

uint32_t fm_glob_led_cfg(void)
{
	return LED_ENABLE | (PCIE_REFCLK_HZ / (2u * LED_CLK_HZ) - 1u);
}

uint32_t fm_glob_mac_table_cfg(uint32_t reset)
{
	return (reset & ~MTC_OURS) | MTC_FULL_TABLE | MTC_ROT0(0) | MTC_ROT1(1);
}

int fm_glob_own_init(struct fm6000 *d, unsigned *written)
{
	uint32_t mtc = 0;
	int rv;

	*written = 0;
	if ((rv = fm_wr(d, FRAME_TIME_OUT, 0)) != FM_OK ||
	    (rv = fm_wr(d, LED_CFG, fm_glob_led_cfg())) != FM_OK ||
	    (rv = fm_wr(d, MOD_MAP_DATA_CTRL, 0)) != FM_OK ||
	    (rv = fm_wr(d, SWEEPER_CFG_3, PAUSE_PERIOD << 16)) != FM_OK ||
	    (rv = fm_rd(d, L2L_MAC_TABLE_CFG, &mtc)) != FM_OK ||
	    (rv = fm_wr(d, L2L_MAC_TABLE_CFG, fm_glob_mac_table_cfg(mtc))) != FM_OK)
		return rv;
	*written = 5;
	return FM_OK;
}
