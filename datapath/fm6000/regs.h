/* SPDX-License-Identifier: Apache-2.0 */
/*
 * FM6000 register addresses.
 *
 * ⚠ READ THE PROVENANCE MARK ON EVERY LINE BEFORE YOU TRUST IT.
 *
 * This chip has no SDK we may link and no header we may copy, so every address
 * here was either read out of the public Intel datasheet or worked out against
 * a running chip. Those are not the same kind of fact and they are marked
 * differently:
 *
 *   [DS §x.y]  documented in Intel FM5000/FM6000 datasheet 331496-002 rev 3.4.
 *              The datasheet names registers and documents their FIELDS and
 *              their semantics; it does not, in the sections we have needed,
 *              print their addresses.
 *   [RE]       established against the running chip by the reverse engineering
 *              that precedes this port. Believed, not proven from a second
 *              direction.
 *   [OURS]     read by THIS code on the lab 7150S (2026-09-23, chip warm under
 *              EOS 4.16.8M) and found to hold the value the [RE] note
 *              predicted. That is confirmation from a second direction, by a
 *              second implementation -- and it also proves the word addressing
 *              below is right, because a wrong stride would not have produced
 *              five predicted values in a row.
 *   [UNKNOWN]  we know the register exists and what it does, and we do not
 *              know where it is. Deliberately absent rather than guessed:
 *              a wrong address here does not fail, it writes somewhere else.
 *
 * ADDRESSES ARE 32-BIT WORD ADDRESSES unless the name says BYTE. Multiply by
 * four for a BAR0 offset. The packet DMA block is the one exception in the
 * chip and it is named accordingly.
 */
#ifndef NOSAIC_FM6000_REGS_H
#define NOSAIC_FM6000_REGS_H

/* PCI identity. [live: lspci on DCS-7150S-52, 2026-09-22] */
/* FM6000 native PCIe endpoint vendor/device.  On the 7150S-52 the FM6000
 * has no independent PCIe endpoint (all management goes through the SCD
 * LocalBus); find_slot() will return FM_ERR, causing fm_open_auto() to
 * fall through to fm_open_lbus() which uses the SCD BAR1 instead. */
#define FM6000_PCI_VENDOR	0x8086
#define FM6000_PCI_DEVICE	0x155b

/* BAR0 is 32 MB = 8M words, so this is the last legal word address.
 * [live: lspci -v reports "Memory at e2000000 (64-bit) [size=32M]"] */
#define FM6000_WORD_MAX		0x7fffff

/*
 * Block bases, by word address. [RE]
 *
 * These come from probing a running chip rather than from a register map, so
 * they are where traffic to a block was observed, not necessarily where the
 * block begins.
 */
/*
 * SSCHED -- the scheduler ring engine.
 *
 * Distinct from ESCHED (0x2000), which is the per-port egress scheduler
 * configuration and is only reachable once this engine is circulating. See
 * ssched.c for the measurements behind that.
 */
#define FM6000_BLK_SSCHED		0x008000
#define FM6000_SSCHED_TX_NEXT_PORT(i)	(0x008000u + (i))
#define FM6000_SSCHED_TX_INIT_TOKEN	0x008020
#define FM6000_SSCHED_TX_INIT_COMPLETE	0x008021
#define FM6000_SSCHED_TX_REPLACE_TOKEN	0x008022
/*
 * TX_SLOW_PORT: inferred from the RX/TX block symmetry.
 * RX_SLOW_PORT is at RX base (0x8040) + 0x30 = 0x8070.
 * TX_SLOW_PORT is therefore TX base (0x8000) + 0x30 = 0x8030.
 * These 5 words sit in the otherwise-uncharted gap 0x8023..0x803f.
 * [RE 2026-10-05]
 */
#define FM6000_SSCHED_TX_SLOW_PORT(i)	(0x008030u + (i))
#define FM6000_SSCHED_RX_NEXT_PORT(i)	(0x008040u + (i))
#define FM6000_SSCHED_RX_INIT_TOKEN	0x008060
#define FM6000_SSCHED_RX_INIT_COMPLETE	0x008061
#define FM6000_SSCHED_RX_REPLACE_TOKEN	0x008062
#define FM6000_SSCHED_RX_SLOW_PORT(i)	(0x008070u + (i))

/*
 * The scheduler's freelist initialisation ports.
 *
 * ⚠ THESE ARE NOT STATUS REGISTERS AND READING THEM MEANS NOTHING. The vendor
 * uses them as a pair: FREELIST_INIT is a DATA-PUSH port, written once per
 * entry with the entry itself, and FREELIST_INIT_DONE is a write-1 STROBE that
 * says the list is complete. Neither reads back. [RE, from the SDK's own
 * freelist loader: a loop of writes to 0x80fc followed by one write of 1 to
 * 0x80fd.]
 *
 * An earlier note here said that all four "done" registers reading 0 was the
 * first concrete asymmetry between what the boot controller claims and what
 * the scheduler shows. That was wrong -- it was reading write-side ports as
 * status, the same mistake this port already made once with the TXMP tables
 * and once with RX/TX_INIT_TOKEN. There is no asymmetry to explain.
 *
 * Table 4-1 step 10 asks the boot controller to do this with one command and
 * boot.c issues it. Whether that leaves the freelists populated is still not
 * established -- but it cannot be established by reading these. [RE] */
#define FM6000_SSCHED_RXQ_FREELIST_INIT		0x0080f0
#define FM6000_SSCHED_RXQ_FREELIST_INIT_DONE	0x0080f1
#define FM6000_SSCHED_TXQ_FREELIST_INIT		0x0080f4
#define FM6000_SSCHED_TXQ_FREELIST_INIT_DONE	0x0080f5
#define FM6000_SSCHED_HS_FREELIST_INIT		0x0080f8
#define FM6000_SSCHED_HS_FREELIST_INIT_DONE	0x0080f9
#define FM6000_SSCHED_FREELIST_INIT		0x0080fc
#define FM6000_SSCHED_FREELIST_INIT_DONE	0x0080fd

/* The metering rate limiter -- the policer sweeper, which is what MRL stands
 * for throughout this chip. [DS §5.13.5 for the two the datasheet names, RE
 * for the addresses and the rest of the block]
 *
 * Worth knowing because the sweeper's own timing is quoted in segment
 * scheduler port tokens, so this block and the ring are neighbours. Read on a
 * booted chip 2026-09-28: MGMT_CYCLES 0x8208, SWEEP_CYCLES 8, SWEEP_PERIOD
 * 0x50, RATE_LIMITER 0x128 -- and UNROLL_ITER 0, where the datasheet calls
 * 4095 nominal. Nothing is concluded from that yet; no policer is configured. */
#define FM6000_FC_MRL_MGMT_CYCLES	0x028000
#define FM6000_FC_MRL_SWEEP_CYCLES	0x028010
#define FM6000_FC_MRL_SWEEP_PERIOD	0x028014
#define FM6000_FC_MRL_UNROLL_ITER	0x028015
#define FM6000_FC_MRL_TOKEN_LIMIT	0x028018
#define FM6000_FC_MRL_FC_TOKEN_LIMIT	0x028020
#define FM6000_FC_MRL_ALIGN_TX_STATS	0x028021
#define FM6000_FC_MRL_RATE_LIMITER	0x028022

/* The egress scheduler's deficit round robin state, and the congestion
 * manager's view of the egress scheduler. All three read as refused or zero
 * until the ring circulates, which is the point -- CM_ESCHED_STATE is the
 * first register we have that reports on the scheduler from outside the
 * block it is stuck in. [RE] */
#define FM6000_ESCHED_DRR_Q		0x003000
#define FM6000_ESCHED_DRR_CFG		0x003800
#define FM6000_ESCHED_DRR_DC_INIT	0x003c00
#define FM6000_CM_ESCHED_STATE		0x116c00

/*
 * The Counter Rate Monitor. See crm.h for the whole story; these are the
 * addresses and the field packing, the latter confirmed against both the
 * datasheet's field order and the vendor SDK's own encoder. [DS 9.3 / RE]
 *
 * Every one of the four indexed blocks is 64 entries of two words except
 * CRM_PARAM, which is one word, and each ends exactly where the next named
 * register begins -- which is how the stride was established.
 */
#define FM6000_CRM_DATA			0x01e000	/* 2048 x 2w */
#define FM6000_CRM_CTRL			0x01f000
#define FM6000_CRM_STATUS		0x01f001
#define FM6000_CRM_TIME			0x01f002
#define FM6000_CRM_IP			0x01f004	/* 2w, one bit per slot */
#define FM6000_CRM_IM			0x01f006	/* 2w */
#define FM6000_CRM_COMMAND(n)		(0x01f080u + (n) * 2u)
#define FM6000_CRM_REGISTER(n)		(0x01f100u + (n) * 2u)
#define FM6000_CRM_PERIOD(n)		(0x01f180u + (n) * 2u)
#define FM6000_CRM_PARAM(n)		(0x01f200u + (n))

/* CRM_CTRL: Run[0], FirstCommandIndex[6:1], LastCommandIndex[12:7],
 * Continuous[13], TickPrescale[17:14]. CRM_STATUS: Running[0],
 * CommandIndex[6:1]. */
#define FM6000_CRM_CTRL_RUN		(1u << 0)
#define FM6000_CRM_CTRL_FIRST_SHIFT	1
#define FM6000_CRM_CTRL_LAST_SHIFT	7
#define FM6000_CRM_CTRL_CONTINUOUS	(1u << 13)
#define FM6000_CRM_CTRL_PRESCALE_SHIFT	14
#define FM6000_CRM_STATUS_RUNNING	(1u << 0)
#define FM6000_CRM_STATUS_IDX_SHIFT	1

/* CRM_COMMAND: Command[2:0], DataIndex[13:3], Count[33:14] -- so Count
 * straddles the word boundary, with its low 18 bits in the low word from bit
 * 14 and its top 2 bits at the bottom of the high word. */
#define FM6000_CRM_CMD_MASK		0x7u
#define FM6000_CRM_COUNT_MASK		0xfffffu
#define FM6000_CRM_COUNT_SHIFT		14
#define FM6000_CRM_COUNT_HI_SHIFT	18

/* CRM_REGISTER: BaseAddress[21:0], Size[23:22], BlockSize1Shift[27:24],
 * Stride1Shift[31:28], BlockSize2Shift[35:32], Stride2Shift[39:36] -- the last
 * two being bits 3:0 and 7:4 of the high word. */
#define FM6000_CRM_BASE_MASK		0x3fffffu
#define FM6000_CRM_SIZE_SHIFT		22
#define FM6000_CRM_BS1_SHIFT		24
#define FM6000_CRM_ST1_SHIFT		28
#define FM6000_CRM_BS2_SHIFT_HI		0
#define FM6000_CRM_ST2_SHIFT_HI		4
#define FM6000_CRM_SHIFT_MAX		15u	/* the shift fields are 4 bits */

/* 80 ring slots, one byte each; five 16-bit slow-port masks. */
#define FM6000_SSCHED_NEXT_PORT_WORDS	20
#define FM6000_SSCHED_SLOW_PORT_WORDS	5

/* The Found bits the engine sets when a find-probe located the token. */
#define FM6000_SSCHED_RX_FOUND		(1u << 21)
#define FM6000_SSCHED_TX_FOUND		(1u << 30)
/* A find is asynchronous: the engine has to reach the slot. */
#define FM6000_SSCHED_FIND_US		5000000

/*
 * The SerDes reference clock, datasheet §6.4 Table 6-7: one 156.25 MHz
 * input per group of six EPLs.
 *
 *   ETH_REFCLK1  EPL  1  3  5  7  9 11
 *   ETH_REFCLK2  EPL  2  4  6  8 10 12
 *   ETH_REFCLK3  EPL 13 15 17 19 21 23
 *   ETH_REFCLK4  EPL 14 16 18 20 22 24
 *
 * ⚠ EVERY PORT THIS PORT HAS EVER BROUGHT UP IS ON ETH_REFCLK4. Panels 1-8
 * are EPL 14 and EPL 16, which share a reference clock, so "the receiver
 * never locks" has only ever been observed on one of the four. That is a
 * blind spot rather than a finding: a dead reference would look exactly
 * like this. Bringing a port up on an EPL in another group is the cheap way
 * to rule it out, and it needs a module moved to a cage on one.
 */
static inline unsigned fm6000_epl_refclk(unsigned epl)
{
	return ((epl - 1) % 2) + (epl >= 13 ? 3 : 1);
}

/*
 * JSS block -- Joint Scheduler Support.
 *
 * Contains TICK_CFG (the ring's clock-domain enable), the SBus controller,
 * and timing configuration registers. Writing the golden values below
 * enables the scheduler-engine clock domain, without which SWEEPER_CFG_4
 * SchedPeriod ticks into a dead domain and the ring never advances.
 *
 * Golden values captured from a running 7150S-52 on 2026-10-01, confirmed
 * against the EdgeNOS live capture from 2026-07-28.
 *
 * ⚠ JSS[1] (0xF001) IS the SBus command register (SBUS_COMMAND). The live-
 * capture golden value 0x0521452a HAS Execute (bit 24) set -- (0x05 & 1) = 1
 * -- and must be submitted as a proper SBus transaction via fm_sbus_write(),
 * not replayed as a blind MMIO write. Doing it blind sends the transaction
 * with whatever was in SBUS_REQUEST at the time, which is stale data. The
 * previous comment claiming Execute was not set was wrong. [RE 2026-10-02]
 */
#define FM6000_BLK_JSS			0x00f000
#define FM6000_JSS_CFG_1		(FM6000_BLK_JSS + 0x001) /* 0x0521452a */
#define FM6000_JSS_CFG_2		(FM6000_BLK_JSS + 0x002) /* 0x00000016 */
#define FM6000_JSS_CFG_3		(FM6000_BLK_JSS + 0x003) /* 0x00000015 */
#define FM6000_JSS_CFG_4		(FM6000_BLK_JSS + 0x004) /* 0x00000002 */
#define FM6000_JSS_CFG_8		(FM6000_BLK_JSS + 0x008) /* 0x00000001 */

/* The scheduler's tick -- the clock the whole engine, and ESCHED, runs on. */
#define FM6000_SSCHED_TICK_CFG		0x00f010
#define FM6000_SSCHED_TICK_PERIOD	0x2

/* The sweeper shares the scheduler's clock domain. */
#define FM6000_SWEEPER_CFG_0		0x01c048
#define FM6000_SWEEPER_CFG_1		0x01c049
#define FM6000_SWEEPER_CFG_2		0x01c04a
#define FM6000_SWEEPER_CFG_3		0x01c04b
#define FM6000_SWEEPER_CFG_4		0x01c04c

#define FM6000_BLK_MGMT		0x01c000
#define FM6000_BLK_CRM		0x01f000
/* ⚠ The EPL block is 0x0e0000..0x0effff, a full 64K words. An earlier version
 * of this file had it at 0x0e3000 spanning 0x2000, which was where traffic to
 * it had been *observed* rather than where it starts -- and since reading an
 * uninitialised EPL word takes the chip off the bus, a block bound that is too
 * narrow is a guard with a hole in it. */
#define FM6000_BLK_EPL		0x0e0000
#define FM6000_BLK_EPL_SPAN	0x010000
#define FM6000_BLK_CM		0x110000
#define FM6000_BLK_MOD		0x150000
#define FM6000_BLK_MOD_END	0x15ffff
#define FM6000_BLK_L2F		0x180000
#define FM6000_BLK_STATS	0x200000
#define FM6000_BLK_MCAST_MID	0x240000
#define FM6000_BLK_MCAST_POST	0x260000

/*
 * The ECC bank memories.
 *
 * ⚠ THESE ARE NOT ORDINARY REGISTERS. They come out of reset with their ECC
 * uninitialised, and ONE access to an uninitialised word raises an
 * uncorrectable error that the chip escalates to fatal -- at which point the
 * PCIe endpoint stops responding and every subsequent read returns 0xffffffff
 * while the link stays up. The host sees a stall, an RCU warning or a reboot.
 * It never sees an error.
 *
 * fm_rd()/fm_wr() refuse these ranges until fm_bank_mark_initialised() has
 * been called, which is the whole reason that flag exists. See pci.c.
 *
 * [RE for the addresses; DS §4.2 Table 4-1 steps 9 and 12 for the fact that
 *  initialising them is a documented part of boot]
 */
/*
 * ⚠ THE OLD MODEL HERE WAS WRONG, AND MEASURING IT COST A DOZEN RESET PULSES.
 *
 * It said there were three bank memories -- STATS, MCAST_MID, MCAST_POST --
 * each 0x20000 words. Filling them on hardware 2026-09-25 says otherwise:
 *
 *   0x200000 .. 0x23ffff   262144 words, filled in one go, chip fine.
 *                          This IS a memory, and it is TWICE the modelled
 *                          span: the old 0x20000 stopped halfway through it.
 *
 *   0x240000               NOT a memory. 54 words in, writing 0x240036 takes
 *                          the chip off the bus.
 *
 *   0x260000               NOT a memory. 20 words in, writing 0x260014 does
 *                          the same.
 *
 * Both were bisected exactly rather than bounded. So there is one bank memory
 * on this part as far as anything here knows, the two "MCAST" addresses are
 * register blocks that happen to sit where traffic to them was once observed,
 * and treating a register block as fillable memory is how you lose a chip.
 * [OURS, measured]
 */
#define FM6000_BANK_STATS_BASE		FM6000_BLK_STATS
#define FM6000_BANK_STATS_SPAN		0x040000

/*
 * Words whose WRITE is measured to take the chip off the bus.
 *
 * Reading them has not been tried, so the guard refuses both directions: the
 * cost of refusing a read nobody needs is nothing, and the cost of finding out
 * is a reset pulse and a re-boot of the chip.
 */
#define FM6000_FATAL_WRITE_1		0x240036
#define FM6000_FATAL_WRITE_2		0x260014

/*
 * MGMT block registers.
 *
 * BOOT_CTRL carries the boot command in Table 4-1 steps 8-10, and
 * BOOT_STATUS:CommandDone is what you poll. The datasheet names both and
 * documents the command codes; the addresses below are [RE], from watching a
 * working boot.
 */
#define FM6000_BOOT_CTRL	0x01c022	/* [OURS] read 0x00000313 warm, as predicted */

/*
 * PIN_STRAP -- the sampled boot configuration pins.
 *
 * Identified 2026-09-23: this register read 0x00000208 on the warm lab board,
 * and the prior investigation's starting state for a cold bring-up is written
 * "PIN_STRAP=0x208".
 *
 * Confirmed from a second direction 2026-09-25: a cold chip, reached over the
 * SCD local bus with nothing done to it but a reset pulse, reads 0x00000208
 * here too. Straps are latched in hardware and do not depend on configuration,
 * so agreement between a cold chip and a forwarding one is what this register
 * ought to show -- and it makes it the cheapest liveness beacon on the part.
 * [OURS, confirmed]
 *
 * fm_alive() uses exactly that. A chip that has been knocked off the local bus
 * reads 0x00000000 here -- note ZERO, not the 0xffffffff a dead PCIe endpoint
 * answers, because on the local bus there is no PCIe error semantics to give
 * the all-ones. Code that tests for 0xffffffff will not notice a dead chip on
 * this path.
 */
#define FM6000_PIN_STRAP	0x01c021
#define FM6000_PIN_STRAP_VALUE	0x00000208	/* this board, cold and warm */
/* BOOT_STATUS, with the CommandDone bit that every BOOT command is polled on.
 * [DS §4.2 Table 4-1 names it; address UNKNOWN] */
/* #define FM6000_BOOT_STATUS	?? */

/*
 * The SerDes serial bus controller. [DS §9.4]
 *
 * SBUS_CFG's bit 0 holds the controller in reset; see fm_sbus_start() for why
 * that is not obvious from the datasheet's wording.
 */
/*
 * SBUS_SPICO, JSS + 0x04: the SerDes micro-controller's own reset.
 *
 * ⚠ SOFT_RESET IS NOT THE WHOLE OF STEP 7. Table 4-1 step 7 says "take all
 * modules out of reset (EPL, PCIe, MSB, SPICO/SBUS)", and driving SOFT_RESET
 * to zero does not clear this bit: after the documented boot it still reads
 * 1, which by §9.4.1 is "SPICO controller is in reset and all internal
 * circuits reset to their default state".
 *
 * Reset is cleared here and Enable is left alone. §9.4.1's three states are
 * Reset, Disabled (out of reset, not running, and the only state in which
 * code can be downloaded) and Enabled. Disabled is what step 7 asks for, and
 * enabling a micro-controller that has had no code loaded is not something
 * to do because a forwarding chip happens to read Enable set -- that chip
 * has firmware in it.
 */
#define FM6000_SBUS_SPICO		0x00f004
#define FM6000_SBUS_SPICO_RESET		(1u << 0)
#define FM6000_SBUS_SPICO_ENABLE	(1u << 1)

#define FM6000_SBUS_CFG			0x00f000
#define FM6000_SBUS_COMMAND		0x00f001
#define FM6000_SBUS_REQUEST		0x00f002
#define FM6000_SBUS_RESPONSE		0x00f003

/*
 * SOFT_RESET -- Table 4-1 step 7, and it is nowhere near the other boot
 * registers.
 *
 * Word 0x9. Not in the MGMT block at all, which is why sweeping 0x1c000,
 * 0x1a000, 0x1b000, 0x1d000 and 0x1e000 for it found nothing: it sits almost at
 * the bottom of the address space.
 *
 * A SET bit means that block is HELD in reset. Confirmed on this board
 * 2026-09-25: reads 0x00000000 warm, under EOS, with the chip forwarding --
 * which is what "every module released" has to look like.
 *
 * ⚠ ORDER MATTERS FOR MSB. Releasing the core fabric before the boot
 * controller's bank-repair and freelist commands have run drops the CPU into an
 * unconfigured fabric and hangs it. Release it last.
 *
 * ⚠ COLD BOOT ONLY. Asserting any SOFT_RESET bit on a live chip (outside the
 * cold boot sequence) can trigger MASTER_RESET: the released module re-enters
 * with no firmware and may cause a chip self-reset. Setting bit3 (JSS) on a
 * forwarding chip dropped the PCIe link permanently until PDU reboot. [2026-12-06]
 */
/*
 * The watchdog, and the registers that say the chip reset itself.
 *
 * ⚠⚠ READ THIS BEFORE TRUSTING ANY SEQUENCE ON THIS CHIP. FATAL_CODE has three
 * documented writers: an uncorrectable SRAM error, a CRM access timeout, and a
 * direct write from a bus master. When it is written the watchdog copies it to
 * LAST_FATAL_CODE, clears it, increments FATAL_COUNT, waits 64 cycles and then
 * asserts MASTER_RESET -- which puts the management module and the core fabric
 * back to their defaults. [DS §4.2, "FATAL_CODE Register"]
 *
 * The chip comes back on the local bus by itself afterwards, so this is
 * invisible: a sequence that reset the chip half way through reports every
 * step ok and leaves nothing behind. Measured on this board 2026-09-28, from a
 * chip-reset pulse with FATAL_COUNT at 0:
 *
 *	after --boot	FATAL_COUNT 8,  LAST_FATAL_CODE 0xc5
 *	after --ssched	FATAL_COUNT 45, LAST_FATAL_CODE 0x83
 *
 * So Table 4-1 resets the chip eight times while reporting success, and the
 * scheduler ring init resets it another thirty-seven. That is the most likely
 * reason the ring initialises byte-perfectly and never circulates: it is being
 * wiped while it is written. Any bring-up work on this chip should read
 * FATAL_COUNT before and after and treat a delta as failure, whatever the
 * step said.
 *
 * The SCD's reset pulse is CHIP_RESET_N: it zeroes FATAL_COUNT and
 * LAST_FATAL_CODE, so a count is always "since the last pulse". Measured.
 */
#define FM6000_FATAL_CODE		0x000006
#define FM6000_LAST_FATAL_CODE		0x000007
#define FM6000_FATAL_COUNT		0x000008
#define FM6000_RESET_CFG		0x00000a	/* [RE] reads 0x4010 booted */
#define FM6000_WATCHDOG_CFG		0x00000b	/* [RE] reads 0 */

/*
 * WATCHDOG_CFG has exactly one writable bit -- bit 0. Writing 0x2, 0x4 or 0x8
 * reads back 0; writing 0xffffffff reads back 0x1. [RE]
 *
 * It does NOT stop the chip resetting itself. It stops the chip RECOVERING.
 * With it clear (the default) a fatal resets the fabric and the chip comes
 * back, so a repeating cause loops forever. With it set the chip is held after
 * the reset: FATAL_COUNT freezes, LAST_FATAL_CODE stops being overwritten, and
 * only the watchdog block still answers -- BOOT_CTRL, SOFT_RESET and PIN_STRAP
 * all stop reading, and writes no longer stick.
 *
 * Measured twice each way, 2026-09-28: arming the sweeper with bit 0 clear
 * gives a count that jumps around forever; with bit 0 set it stops at exactly
 * 0x16 and holds there for as long as you watch it.
 *
 * So it is a DIAGNOSTIC, not a fix. Set it when you want to know which fatal
 * code a particular trigger produces: the storm would otherwise overwrite
 * LAST_FATAL_CODE faster than you can read it. Recovery is a CHIP_RESET_N
 * pulse, the same as any other held chip.
 */
#define FM6000_WATCHDOG_CFG_HOLD	(1u << 0)
#define FM6000_MGMT_SCRATCH		0x00000c	/* [RE] scratch, reads 0 */

/* The local CPU interface, which is the path everything here takes. [RE] */
#define FM6000_LCI_CFG			0x000000
#define FM6000_LCI_RX_FIFO		0x000001
#define FM6000_LCI_TX_FIFO		0x000002
#define FM6000_LCI_IP			0x000003
#define FM6000_LCI_IM			0x000004
#define FM6000_LCI_STATUS		0x000005	/* [RE] reads 0x6001 booted */

/*
 * Per-SRAM ECC reporting. Four words each, one bit per SRAM block, and
 * SRAM_UNCORRECTABLE_FATAL is the per-SRAM enable for "turn this into a chip
 * reset". [DS §4.4.2 for what they do, RE for the addresses]
 *
 * On this board FATAL reads all zero, so an uncorrectable SRAM error does NOT
 * reset this chip -- which means the resets counted above come from one of the
 * other two FATAL_CODE writers, most likely the CRM access timeout. Measured
 * on a booted chip, UNCORRECTABLE_IP has bits 36 and 69 set: two SRAMs have
 * logged uncorrectable errors and were harmless. That makes IP a free,
 * non-destructive log of which memories have been touched uninitialised.
 */
#define FM6000_SRAM_CORRECTED_IP	0x01c008	/* 4 words */
#define FM6000_SRAM_CORRECTED_IM	0x01c00c	/* 4 words */
#define FM6000_SRAM_UNCORRECTABLE_IP	0x01c010	/* 4 words */
#define FM6000_SRAM_UNCORRECTABLE_IM	0x01c014	/* 4 words */
#define FM6000_SRAM_UNCORRECTABLE_FATAL	0x01c018	/* 4 words */
#define FM6000_SRAM_WORDS		4


#define FM6000_SOFT_RESET		0x000009
#define FM6000_SOFT_RESET_PCIE		(1u << 0)	/* PCIe controller */
#define FM6000_SOFT_RESET_MSB		(1u << 1)	/* core fabric: parser, FFU, L2AR */
#define FM6000_SOFT_RESET_FIBM		(1u << 2)	/* in-band management mailbox */
#define FM6000_SOFT_RESET_JSS		(1u << 3)	/* SerDes micro (SPICO) and SBus */
#define FM6000_SOFT_RESET_EPL		(1u << 4)	/* Ethernet Port Logic */

/*
 * PLL and DLL. Table 4-1 step 6.
 *
 * 0x0f is everything locked: PLLs in [1:0], DLLs in [3:2]. Measured on this
 * board 2026-09-25 -- 0x3 on a chip that has had nothing but a reset pulse
 * (both PLLs locked, neither DLL), 0x7 warm under EOS. So the PLLs lock on
 * their own and the DLLs are what bring-up has to do something about.
 *
 * DLL_CTRL reads 0 in both states, so it is write-only or its enable does not
 * read back; nothing here depends on reading it. [UNKNOWN]
 *
 * PLL_CTRL_0/1 (0x1c042/0x1c043): the EPL and scheduler clock-source select.
 *
 * The coldreplay writes these with the golden values below, labelled
 * "EPL_ClkSelect=1, Enable1" in the EdgeNOS serdes driver [GPL-2.0, ref only].
 * Without them the SSCHED domain has no clock source: TICK_CFG and
 * INIT_COMPLETE can be written but the ring never advances. Confirmed missing
 * from our sequence as the root cause of ring non-circulation 2026-10-01.
 *
 * The values are from the running-switch capture, not computed. They are
 * safe to write at step 6, before DLL_CTRL. [RE]
 */
#define FM6000_PLL_CTRL_0		0x01c042
#define FM6000_PLL_CTRL_1		0x01c043
#define FM6000_PLL_CTRL_0_GOLDEN	0x20841438u
#define FM6000_PLL_CTRL_1_GOLDEN	0x00005560u
#define FM6000_PLL_STATUS		0x01c046
#define FM6000_PLL_STATUS_LOCKED_ALL	0x0000000f
#define FM6000_PLL_STATUS_PLL_MASK	0x00000003
#define FM6000_DLL_CTRL			0x01c045
#define FM6000_DLL_CTRL_ENABLE		0x00000003

/*
 * BOOT_STATUS is BOOT_CTRL. There is no separate register: Table 4-1 says to
 * write BOOT_CTRL:Command and poll BOOT_STATUS:CommandDone, and both live at
 * 0x1c022.
 *
 * Measured on this board 2026-09-25, and the two readings decode cleanly under
 * this layout, which is what makes it believable rather than merely asserted:
 *
 *   cold  0x320  = EepromLoadDone, Command 0     (nothing commanded yet)
 *   warm  0x313  = CommandDone, Command 3        (3 is the LAST of the three
 *                                                 Table 4-1 commands)
 *
 * Bits 8 and 9 are set in both and are not identified. [UNKNOWN]
 */
#define FM6000_BOOT_CTRL_CMD_MASK	0x0000000f
#define FM6000_BOOT_STATUS_CMD_DONE	(1u << 4)
#define FM6000_BOOT_CTRL_EEPROM_DONE	(1u << 5)

/* The scan chain. Table 4-1 step 5 is a single write of 0xFFFFFFFF to
 * SCAN_CHAIN_DATA_IN to put the core logic and the EPLs into normal operating
 * mode. [DS §4.2 Table 4-1 step 5 for the operation; RE for the addresses]
 *
 * The five-register window is one shift-register port, not five independent
 * registers. Every access is a pair: select a chain in SCAN_SELECT, write one
 * 32-bit word into whichever data-in register that chain expects, then read
 * SCAN_STATUS to see the shift retire. See mrl.c for the sequence.
 *
 * The conflict this block used to record -- datasheet says one write, prior
 * work says a several-thousand-step scan program -- is resolved: they are two
 * different operations. Step 5 really is one write. The scan program is a
 * separate erratum workaround, applied after the boot commands and gated on a
 * chip-revision check, not part of Table 4-1 at all.
 *
 * ⚠ ssched.c now writes SCAN_CONTROL = FM6000_SCAN_CHAIN_CORE before every
 * step-5 data write (install47, testing since installs 41-46 all produced
 * circ=0).  Hypothesis: the power-on default chain differs from 0x10, so the
 * writes were landing on the wrong chain and the ring never circulated.
 * SCAN_CHAIN_CORE (0x10) is what the vendor sequence uses for the core-logic /
 * EPL normal-mode enable, confirmed from mrl.c which always sets chain 0x10
 * before the normal-mode data word.  [RE 2026-10-19, pending hardware confirm]
 */
#define FM6000_SCAN_CONTROL		0x01c039	/* [RE] chain selector, [4:0] */
#define FM6000_SCAN_CONFIG_DATA_IN	0x01c03a	/* [OURS] warm 0xffffffff */
#define FM6000_SCAN_CHAIN_DATA_IN	0x01c03b	/* [OURS] warm 0xffffffff */
#define FM6000_SCAN_SPARE		0x01c03c	/* [RE] in the window, never accessed */
#define FM6000_SCAN_STATUS		0x01c03d	/* [RE] shift status, [9:8] */
#define FM6000_SCAN_FIRST		0x01c039	/* [RE] the window is */
#define FM6000_SCAN_LAST		0x01c03d	/* [RE] 0x1c039..0x1c03d */

/* SCAN_STATUS[9:8] after a shift. The vendor sequence treats 01b as "the word
 * retired" and anything else as an error, re-reading once before giving up.
 * The other three encodings have never been observed, so they are not named.
 * [RE] */
#define FM6000_SCAN_STATUS_MASK		0x00000300
#define FM6000_SCAN_STATUS_RETIRED	0x00000100

/* Chain selectors seen in use. These two are the only ones the vendor erratum
 * sequence ever selects; the field is five bits wide, so there are thirty more
 * that nothing here has touched. The names describe what each one is shifted
 * full of, which is all we know about them. [RE] */
#define FM6000_SCAN_CHAIN_CORE		0x10
#define FM6000_SCAN_CHAIN_BANKS		0x14

#define FM6000_SWEEPER		0x01c048	/* [OURS] read 0x0008bb2c warm, as predicted */

/*
 * A control register whose meaning is unknown and whose warm/cold difference
 * is not. Bit 24 is set on a warm chip and clear on a cold one, so it is one
 * of the few known handles on "has this chip been brought up".
 * [RE for the delta; OURS for the warm value 0x0101e848]
 */
#define FM6000_MGMT_0X1C038	0x01c038
#define FM6000_MGMT_0X1C038_WARM_BIT	(1u << 24)

/*
 * SOFT_RESET holds every module at reset by default, and each must be released
 * before the platform is accessed: EPLs, PCIe, JSS (SPICO/SBUS) and MSB.
 * [DS §4.2 "SOFT_RESET Register"]
 *
 * The RESET-ALL VALUE is known -- a cold chip reads 0x16 and bring-up drives it
 * to 0 -- but the register's ADDRESS is not. [RE for the value; UNKNOWN address]
 */
#define FM6000_SOFT_RESET_COLD_VALUE	0x16
/* #define FM6000_SOFT_RESET	?? */
/*
 * HOW TO FIND IT, now that a warm fingerprint of the MGMT block exists.
 *
 * SOFT_RESET reads 0x16 on a cold chip and 0 once bring-up has released every
 * module, so it is one of the MGMT words that is ZERO warm and 0x16 cold. Warm
 * alone cannot pick it out -- most of the block is zero -- but a cold dump of
 * 0x1c000..0x1c07f diffed against the warm one should leave very few
 * candidates, and only one of them holding exactly 0x16.
 *
 * The same diff is the way to find PLL_STATUS and BOOT_STATUS. That single
 * experiment unblocks Table 4-1 steps 6 through 10, which is most of boot.c.
 */

/* PLL_STATUS, polled for lock in Table 4-1 step 6; maximum lock time 80 ms.
 * install282: increased to 300 ms. After a DMA FATAL + SCD pulse, writing
 * PLL_CTRL_0=GOLDEN while JSS is active triggers a PLL re-lock FATAL. The
 * PLL must fully re-lock after that FATAL before the SSCHED DATA clock is
 * usable. 80 ms was too short; 300 ms covers the re-lock window observed.
 * [DS §4.2 Table 4-1 step 6 names it; address UNKNOWN] */
#define FM6000_PLL_LOCK_MAX_MS		300

/* No documented bound for a boot-controller command. 500 ms is far longer than
 * any of the three should need and short enough that a wedged one is reported
 * rather than waited on. [OURS] */
#define FM6000_BOOT_CMD_MAX_MS		500

/*
 * BOOT_CTRL:Command codes. [DS §4.2, Table 4-1 and the BOOT command list]
 *
 * These are the documented commands, and three of them are the ordered spine
 * of steps 8-10. They are worth having even while BOOT_CTRL's field layout is
 * unknown, because they say what the chip can be asked to do for itself --
 * including initialising the bank memories, which is the wall the prior work
 * hit from the other side.
 */
#define FM6000_BOOT_CMD_FFU_SLICE_NUMBERS	1
#define FM6000_BOOT_CMD_BANK_MEMORY_REPAIRS	2
#define FM6000_BOOT_CMD_FREELISTS_ALL		3
#define FM6000_BOOT_CMD_FREELIST_ARRAY		4
#define FM6000_BOOT_CMD_FREELIST_HEAD_STORAGE	5
#define FM6000_BOOT_CMD_FREELIST_TXQ		6
#define FM6000_BOOT_CMD_FREELIST_RXQ		7

/*
 * EPL. EPL_CFG_B selects the PCS type per port, and 10GBASE-R is the one this
 * board's 52 SFP+ cages need.
 *
 * A working chip reads 0x00090003 here, where the low nibble is Port0PcsSel=3.
 * This never appears in a port-bounce capture, because the vendor OS sets the
 * PCS type once at boot -- so a bring-up built from a port-flap trace misses it
 * entirely and the port simply never links. [RE]
 *
 * ⚠⚠ DO NOT READ THIS ADDRESS BEFORE THE COLD BOOT HAS RUN. Measured on the
 * bench 2026-09-25, over the local bus: reading word 0x0e3b02 after nothing but
 * a reset pulse takes the chip off the bus. PIN_STRAP, which is a hardware
 * strap and reads 0x208 on any live chip, reads 0 from that moment on, and
 * stays 0 until the next reset pulse. Reads of MGMT and the blocks either side
 * are harmless -- it is EPL specifically.
 *
 * AND IT IS FIXED BY RUNNING TABLE 4-1. Same word, same board, immediately
 * after fm_boot_cold() succeeds: reads 0x00080000, chip still answering. So
 * fm_hazard() refuses the EPL block until fm_boot_mark_done(), and not after.
 *
 * That also rehabilitates a note this file used to carry and that I removed as
 * wrong: "a cold chip reads 0x00080000". It does -- for a chip that has been
 * through the boot sequence but not yet configured. It is not what a chip that
 * has had only a reset pulse does, because that chip does not survive the read.
 */
/*
 * EPL ADDRESSING, derived by sweeping the block. [OURS, measured]
 *
 * The block is completely regular once you see it. Every EPL owns eight slots
 * of 0x80 words -- 0x400 words in all -- laid out as:
 *
 *     slot 0..3   the four lanes, per-lane registers
 *     slot 4,5    empty
 *     slot 6      the per-EPL registers, EPL_CFG_A and EPL_CFG_B among them
 *     slot 7      empty
 *
 * The sweep found exactly 96 per-lane structures and 24 per-EPL ones, at
 * instance indices 0-3,8-11,16-... and 6,14,22,...,190 respectively, which is
 * that layout and nothing else.
 *
 * ⚠ THE INDEX IS THE FDL'S eplId, NOT THE DATASHEET'S EPL NUMBER. Those two
 * disagree -- see the SBus section -- and it is this one the register block
 * uses: EPL 14, which is what the FDL gives for front-panel port 1, computes
 * to 0x0e3b00, and EPL_CFG_A and EPL_CFG_B were independently found at
 * 0x0e3b01 and 0x0e3b02. The prior investigation's SERDES_IP at 0x0e3841 also
 * falls inside EPL 14 lane 0's slot, which is a second agreement.
 */
#define FM6000_EPL_BASE			0x0e0400
#define FM6000_EPL_STRIDE		0x000400	/* per EPL */
#define FM6000_EPL_LANE_STRIDE		0x000080
#define FM6000_EPL_CFG_SLOT		0x000300	/* slot 6 */

/* Per-lane register block for lane 0..3 of EPL n, n counted as the FDL does. */
#define FM6000_EPL_LANE(n, lane) \
	(FM6000_EPL_BASE + ((n) - 1) * FM6000_EPL_STRIDE + \
	 (lane) * FM6000_EPL_LANE_STRIDE)

/* Per-EPL register block for EPL n. */
#define FM6000_EPL_CFG(n) \
	(FM6000_EPL_BASE + ((n) - 1) * FM6000_EPL_STRIDE + FM6000_EPL_CFG_SLOT)

#define FM6000_EPL_CFG_A_OFF		1
#define FM6000_EPL_CFG_B_OFF		2

/*
 * EPL_CFG_B carries a PCS type selector per port. 3 is 10GBASE-R and 0 is
 * PCS_DISABLE, and a port left at 0 does not transmit -- the prior
 * investigation on this chassis spent two days on a dark port that turned out
 * to be exactly this, with every other register matching a working lane.
 *
 * ⚠ The field WIDTH is not established. A forwarding chip reads 0x00090003
 * and one that has only been booted reads 0x00080000, which is consistent
 * with the selector in the low nibble and something else in bit 16, but four
 * ports share this register and nothing here has seen two of them set at once.
 * [UNKNOWN]
 */
#define FM6000_EPL_CFG_B		0x0e3b02	/* EPL 14: the FIRST one */
/*
 * ⚠ TEN OF THE TWENTY-FOUR EPLs HAVE THEIR LANES REVERSED INSIDE THE
 * PACKAGE. Datasheet §6.2.3, Table 6-2: for these, external lanes
 * {A,B,C,D} reach internal channels {3,2,1,0} rather than {0,1,2,3}.
 *
 * Nothing in this tree depends on it yet, and that is exactly why it is
 * written down. The only ports brought up so far are on EPL 14 and EPL 16,
 * both of which are straight-through, so a lane index that ignored the
 * reversal would work on every port tested and fail on the other
 * forty-four -- as a port that configures cleanly and never links.
 *
 * ⚠ AND IT IS NOT YET KNOWN WHICH INDEX THE BOARD'S FDL GIVES US. The port
 * table in serdes.c takes its lane from the FDL; whether that is the
 * external lane or the internal channel cannot be told from EPL 14 and 16,
 * where the two are the same. Settle it on the first port brought up on a
 * reversed EPL, and use fm6000_epl_lane_reversed() to do the conversion --
 * do not discover it by wondering why the port is dark.
 */
static inline int fm6000_epl_lane_reversed(unsigned epl)
{
	switch (epl) {
	case 1: case 2: case 4: case 8: case 12:
	case 13: case 17: case 20: case 22: case 24:
		return 1;
	default:
		return 0;
	}
}

/* The internal channel an external lane reaches on a given EPL. */
static inline unsigned fm6000_epl_channel(unsigned epl, unsigned lane)
{
	return fm6000_epl_lane_reversed(epl) ? 3u - lane : lane;
}

#define FM6000_EPL_PCS_10GBASE_R		3
#define FM6000_EPL_PCS_DISABLE			0
#define FM6000_EPL_CFG_B_10GBASE_R	0x00090003	/* configured, forwarding */
#define FM6000_EPL_CFG_B_POST_BOOT	0x00080000	/* booted, not configured */

/* A port that is up reads 0x8c0 in PORT_STATUS. [RE] The register's address is
 * per-EPL and the per-port stride is not established. [UNKNOWN] */
#define FM6000_PORT_STATUS_UP		0x8c0

/*
 * Per-lane EPL MMIO register offsets, relative to FM6000_EPL_LANE(epl, lane).
 *
 * These configure the EPL's own TX and RX datapaths and their connection to
 * the SerDes. Without initialising them, LANE_STATUS never reaches 0x940 even
 * with a correct SBus bring-up sequence: SERDES_TX_CFG_lo stays 0 (TX
 * disabled at the EPL) and LANE_CFG bits 19,18 stay 0 (TX and RX held in
 * reset), so neither HeartbeatOk nor RxLinkUp can assert.
 *
 * Value constants are for 10G on this chassis:
 *   SERDES_CFG_LO_10G  embeds RefSel[11:6]=0x1b (the 10G reference clock
 *                       routing on the 7150S-52 board).
 *   SERDES_TX_BASE     is the fixed part of SERDES_TX_CFG_lo; add
 *                       (pre<<12)|(post<<8) for the per-port equalization.
 *   SERDES_LANE_STROBE and _10G are the two-write latch sequence for
 *                       LANE_CFG: writing only the final value does not latch.
 *
 * [Offsets from hardware dump of EPL 14 lane 0. Values from comparison of
 * cold state vs forwarding lane; EQ fields confirmed against two ports with
 * different pre/post. All are EPL facts, no vendor code copied.]
 */
/* LANE_STATUS: receiver lock at +0x38 from the lane base.
 * Bits [11,8,6] (0x940) are the minimum set for a locked lane; upper bits
 * may also be set (0x1C940 observed after repeated init) without affecting
 * link validity. Check (ls & 0x940) == 0x940, not exact equality. */
#define FM6000_EPL_LANE_STATUS_OFF	0x38u

#define FM6000_EPL_MAC_CFG		0x10u	/* MAC_CFG, 4 words: frame path */
#define FM6000_EPL_SERDES_CFG_LO	0x34u	/* reference clock + power */
#define FM6000_EPL_SERDES_LANE_CFG	0x37u	/* TX/RX datapath reset control */
#define FM6000_EPL_SERDES_RX_CFG	0x39u	/* RX path enable + rate */
#define FM6000_EPL_SERDES_TX_LO		0x3au	/* TX path enable + eq */
#define FM6000_EPL_SERDES_TX_HI		0x3bu	/* TX config high word */
#define FM6000_EPL_SERDES_SIG_DET	0x3cu	/* signal detect thresholds */

#define FM6000_EPL_SERDES_CFG_LO_10G	0x0aaa86c0u  /* RefSel=0x1b */
/*
 * ⚠ BIT 25 IS RxPolarityInvEn AND IT IS PER PORT. Set for rxpol=1 ports
 * (inverted board RX trace).  EPL hardware inverts the signal at the analog
 * SerDes input before SPICO measures it; HeartbeatOk asserts while ICAL is
 * still running.  ICAL converges to rxpol=0, which is correct since EPL has
 * already corrected the board inversion.  On the first bring_up_ports pass,
 * ICAL has not yet started when DFE runs, so the rxpol-write-after-ICAL path
 * in fm_lane_dfe() fires instead.
 * [SDK: RxPolarityInvEn, bit 25, SERDES_RX_CFG (EPL offset 0x39); confirmed
 *  hardware 2026-12-07]
 */
#define FM6000_EPL_SERDES_RX_10G	0x002a0281u  /* RxEn=1, 10G rate */
#define FM6000_EPL_SERDES_TX_HI_10G	0x00000c83u
#define FM6000_EPL_SERDES_SIG_10G	0x000001feu
/*
 * ⚠ BIT 30 IS TxPolarityInvEn AND IT IS PER PORT. This constant used to be
 * 0xc0000081, read off et1 -- whose TX the board inverts -- and so inverted
 * every port's transmitter. An inverted 10GBASE-R lane still gives the far
 * end block lock (01 and 10 sync headers swap but stay valid), so the link
 * comes up and not one frame, not even an errored one, is ever counted:
 * et2 received for days and never transmitted. The vendor writes 0xc0000581
 * on et1 and 0x80001581 on et2, which is exactly the FDL's txpol column.
 * [install369, hardware-confirmed 2026-11-29]
 */
#define FM6000_EPL_SERDES_TX_BASE	0x80000081u  /* TxEn=1; add (pre<<12)|(post<<8) */
#define FM6000_EPL_SERDES_TX_POLINV	0x40000000u  /* TxPolarityInvEn bit 30 (SDK: SERDES_TX_CFG) */
#define FM6000_EPL_SERDES_RX_POLINV	0x02000000u  /* RxPolarityInvEn bit 25 (SDK: SERDES_RX_CFG) */
#define FM6000_EPL_SERDES_LANE_STROBE	0x018c0002u  /* first write: set strobe bits */
#define FM6000_EPL_SERDES_LANE_10G	0x000c0002u  /* final: TX+RX released */

/*
 * ⚠ READ HAZARD: ESCHED at word 0x2000.
 *
 * READING this takes a cold chip off the PCIe bus. Not writing -- reading.
 * The prior investigation on this chassis lost a run to exactly this: a
 * post-microcode probe that read it to see how things were going was the thing
 * that killed the chip it was probing.
 *
 * It is listed here so that the guard in pci.c can refuse it, because the
 * natural instinct on a chip that is misbehaving is to go and read more
 * registers, and this is the one that punishes that. [RE]
 */
/*
 * ESCHED -- the per-port egress scheduler configuration.
 *
 * ⚠ THE WHOLE BLOCK IS UNREACHABLE UNTIL THE SCHEDULER RING IS CIRCULATING,
 * and the failure is not an error return, it is the chip leaving the bus.
 * Measured 2026-09-26 on a chip that had completed the Table 4-1 boot and
 * whose every other low block answered normally: one read of 0x2020, 0x2080
 * or 0x3800 killed it outright, and writes killed it on about the twentieth.
 * This was recorded for months as "reading 0x2000 off-buses a cold chip",
 * which named one word of a 8192-word block and the wrong direction.
 *
 * ssched.c has the measurements and the mechanism.
 */
#define FM6000_BLK_ESCHED		0x002000
#define FM6000_BLK_ESCHED_SPAN		0x002000

/*
 * PCIe controller block (0x01000-0x015ff). [RE, from EdgeNOS scaffold]
 *
 * NOT guarded by fm_hazard(): these addresses are reachable via LBUS at any
 * time and the writes have not been measured harmful before boot_done. The
 * block is NOT in the EPL, bank-memory, or ESCHED hazard zones.
 *
 * ⚠ PCIe serdes init must run AFTER ring_init, because fm_boot_freelists()'s
 * 42 self-resets wipe SerDes configuration. Writing these before ring_init
 * settles is wasted work.
 *
 * None of these addresses have been independently confirmed against the
 * running chip -- treat as [RE] until a live read validates them.
 */
#define FM6000_PCI_CFG_1		0x01002	/* PCIe config register */
#define FM6000_PCI_ENDIANISM		0x01400	/* byte-swap control */
#define FM6000_PCI_DMA_CFG		0x01418	/* DMA engine config */
#define FM6000_PCI_MASK_A		0x0140c	/* interrupt mask A */
#define FM6000_PCI_MASK_B		0x0140d	/* interrupt mask B */
#define FM6000_PCI_CORE_CTRL_1		0x0141d	/* PCIe core enable (bit 16 enables) */
#define FM6000_PCI_SERDES_CTRL_1	0x01435	/* PCIe SerDes lane enable */

/* Management block, PCIe clock/power gate. Raw address -- purpose inferred
 * from position in bringup sequence only, not from a register map. [RE] */
#define FM6000_MGMT_PCIE_CLK		0x1c002

/*
 * Packet DMA. ⚠ THIS ONE IS A BYTE OFFSET INTO BAR0, not a word address --
 * the only such block found so far. Reading it as a word address lands in a
 * different block entirely and the chip answers plausibly. [RE]
 *
 * DMA register offsets (byte offsets from BAR0). Recovered from EdgeNOS
 * disassembly of Arista's proprietary fpdma.ko. [RE, confirmed EdgeNOS]
 */
#define FM6000_DMA_BYTE_BASE		0x5000
#define FM6000_DMA_BASE			0x5000
#define FM6000_DMA_COMMAND		0x5004
#define FM6000_DMA_STATUS		0x5008
#define FM6000_DMA_COALESCING		0x500C
#define FM6000_DMA_RX_BD_BASE_LO	0x5010
#define FM6000_DMA_RX_BD_BASE_HI	0x5014
#define FM6000_DMA_RX_BD_END_LO		0x5018
#define FM6000_DMA_RX_BD_END_HI		0x501C
#define FM6000_DMA_TX_BD_BASE_LO	0x5020
#define FM6000_DMA_TX_BD_BASE_HI	0x5024
#define FM6000_DMA_TX_BD_END_LO		0x5028
#define FM6000_DMA_TX_BD_END_HI		0x502C
#define FM6000_DMA_IP			0x5030
#define FM6000_DMA_IM			0x5034
#define FM6000_DMA_CFG2			0x505C
#define FM6000_DMA_CFG			0x5060
#define FM6000_DMA_UNK68		0x5068

#define FM6000_DMA_CMD_TX		0x1
#define FM6000_DMA_CMD_RX		0x2
#define FM6000_DMA_CMD_TX_POST		0x5
#define FM6000_DMA_CMD_RX_POST		0x6
#define FM6000_DMA_CMD_TX_STOP		0x3	/* PCI_TX_STOP (scaffold); 0x9 was wrong */
#define FM6000_DMA_CMD_RX_STOP		0x4	/* PCI_RX_STOP */
#define FM6000_DMA_CFG2_INIT		0x30F	/* vendor fpdma.ko disasm (FPDMA.md); 0x71F EOS live-capture added bits 4,10 which may enable scatter-gather and break single-buffer TX */
#define FM6000_DMA_IM_RUN		0x3
#define FM6000_DMA_STATUS_READY		(1u << 0)

/* Descriptor layout (32-byte stride). [RE -- the datasheet says 16] */
#define FM6000_DESC_STRIDE		32
#define FM6000_DMA_RING_ALIGN		64
#define FM6000_DESC_STATUS		0x00
#define FM6000_DESC_LEN			0x02
#define FM6000_DESC_ADDR_LO		0x04
#define FM6000_DESC_ADDR_HI		0x08
#define FM6000_DESC_RX_READY		0x01
#define FM6000_DESC_DONE		0x04
#define FM6000_DESC_HANDOFF		0x09
#define FM6000_RING_MAX			1024
#define FM6000_RX_MAX_LEN		2048

/*
 * The internal frame tag, inline in the frame at L2 offset 12. [RE]
 *
 * ⚠ EOS puts the tag inline in the payload and leaves the descriptor's own
 * F64 field (BD offset 0x0C) zero. Using only the descriptor field produces
 * frames the chip accepts and strips, delivering nothing to the wire.
 * Measured 2026-08-05 against a running EOS. [RE]
 *
 * Tag format (8 bytes, big-endian, at L2 offset 12):
 *   bytes 0-1: FTYPE   (0x0000 = normal Ethernet)
 *   bytes 2-3: VLAN
 *   bytes 4-5: SGLORT  (FM6000_GLORT_CPU for CPU-injected frames)
 *   bytes 6-7: DGLORT  (target port's GLORT)
 */
#define FM6000_F64_OFFSET		12
#define FM6000_DESC_F64			0x0Cu	/* F64/ISL tag field in BD (8 bytes) */
#define FM6000_F64_LEN			8
#define FM6000_F64_LEN_DATASHEET	7
#define FM6000_F64_LEN_OBSERVED		8

#endif /* NOSAIC_FM6000_REGS_H */
