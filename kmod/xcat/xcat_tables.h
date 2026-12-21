/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * xcat_tables.h -- chip init tables for the Prestera xCat on the Juniper
 * EX2200-C-12T-2G, from Marvell's GPL Prestera HAL (mvPresteraEEPROM.c, as
 * released in the D-Link DGS-1500 GPL source). Generated; do not edit by hand.
 *
 * xcat_init_network: the network-port (copper, QSGMII) bring-up.
 *   Structure from simulate_PP_EEPROM_4122_24GE_PHY_A0 (DB-xCat-24GE-4GP).
 *   SerDes PLL values for this board's 62.5 MHz reference clock from
 *   mvPpEeprom_DB_XCat2A1_24GE_4GP; where a register is written more than
 *   once, the n-th xCat2 value replaces the n-th xCat one.
 *   0x28 (device configuration) is simulate_PP_EEPROM_2122_24FE's 0x7e840000
 *   with bits 28/29 clear: bit (P+2) selects HGS for stacking port P, and
 *   both uplinks here are SGMII -- as the GPL 2SFP boards, whose stacking
 *   ports run 1000Base-X, leave them. The 4122 value holds this board's
 *   network lanes off.
 *   The six 0xf0 = 0xaaaa writes of the 4122 sequence are left out.
 *
 * xcat_init_stack: the two uplinks, stacking ports 26 and 27, at 1.25 Gb/s.
 *   The lane body is simulate_PP_EEPROM_DB_xCat2A1_QFP_24GE_2SFP's
 *   "SP26/SP27 Mode:1000Base-X", placed on lane 0 of each port's lane group
 *   (0x09807000, 0x09809000) as the 4122 board lays those groups out.
 *
 * Every entry was measured on the hardware from a cold chip: all twelve
 * copper ports and both uplinks pass traffic with these tables and
 * nosd-xcat's port setup above them. Each register write is preceded by its
 * mvOsDelay(1), as in the source.
 *
 * ---------------------------------------------------------------------------
 * Copyright (C) Marvell International Ltd. and its affiliates
 * Copyright 2026 The NOSaic Authors
 *
 * The register tables in this file are transcribed from
 * Marvell's Prestera HAL (arch/arm/plat-feroceon/mv_hal/prestera/: mvPresteraEEPROM.c), as
 * distributed in D-Link's GPL source release for the DGS-1500, part of a
 * Linux 2.6.22 kernel released under the GPL. Marvell offers those files under
 * a choice of a commercial, a GPL and a BSD licence; as their header asks of
 * anyone distributing them, this file elects the GPL option, and is
 * distributed under the GNU General Public License version 2 (June 1991)
 * only. The other two alternatives are deleted, and Marvell's copyright notice
 * above is kept. THE FILE IS DISTRIBUTED AS-IS, WITHOUT WARRANTY OF ANY KIND,
 * AND THE IMPLIED WARRANTIES OF MERCHANTABILITY OR FITNESS FOR A PARTICULAR
 * PURPOSE ARE EXPRESSLY DISCLAIMED.
 *
 * Modified by The NOSaic Authors, 2026 (GPL-2.0 section 2(a)): the tables were
 * selected, combined and edited for this board as described above, then
 * converted to this C form.
 * ---------------------------------------------------------------------------
 */
#ifndef XCAT_TABLES_H
#define XCAT_TABLES_H

#define XCAT_T_DELAY 0xffffffffu	/* .val is a delay in microseconds */

struct xcat_init_op {
	u32 addr;
	u32 val;
};

/* 375 register writes */
static const struct xcat_init_op xcat_init_network[] = {
	/* Marvell GPL simulate_PP_EEPROM_4122_24GE_PHY_A0, network-port part only (findings/198) */
	/* System : DB-xCat-24GE-4GP */
	/* Core clock : 222MHz */
	/* Serdes refrence clock : 125MHz External */
	/* NP Ports mode:QSGMII */
	/* SP24 Mode:2Lane Baud rate:6.25G Reach ability:LR */
	/* SP25 Mode:2Lane Baud rate:6.25G Reach ability:LR */
	/* SP26 Mode:4Lane Baud rate:3.125G Reach ability:LR */
	/* SP27 Mode:4Lane Baud rate:3.125G Reach ability:LR */
	/* set SMI0 fast_mdc to div/64 */
	{ 0x04004200, 0x00070000 },
	/* set SMI1 fast_mdc to div/64 */
	{ 0x05004200, 0x00070000 },
	/* not written (findings/198): W 0x000000f0 0x0000aaaa */
	/* not written (findings/198): W 0x000000f0 0x0000aaaa */
	/* not written (findings/198): W 0x000000f0 0x0000aaaa */
	/* not written (findings/198): W 0x000000f0 0x0000aaaa */
	/* not written (findings/198): W 0x000000f0 0x0000aaaa */
	/* not written (findings/198): W 0x000000f0 0x0000aaaa */
	/* ------------- 88E1340 Phy configuration on LMS0 ------------- */
	{ 0x04004054, 0x02c400fd },
	{ 0x04004054, 0x02242299 },
	{ 0x04004054, 0x02c40000 },
	{ 0x04004054, 0x03448040 },
	/* ------------- LMS0 Phy configured: 0 */
	{ 0x04004054, 0x02c500fd },
	{ 0x04004054, 0x02252299 },
	{ 0x04004054, 0x02c50000 },
	{ 0x04004054, 0x03458040 },
	/* ------------- LMS0 Phy configured: 1 */
	{ 0x04004054, 0x02c600fd },
	{ 0x04004054, 0x02262299 },
	{ 0x04004054, 0x02c60000 },
	{ 0x04004054, 0x03468040 },
	/* ------------- LMS0 Phy configured: 2 */
	{ 0x04004054, 0x02c700fd },
	{ 0x04004054, 0x02272299 },
	{ 0x04004054, 0x02c70000 },
	{ 0x04004054, 0x03478040 },
	/* ------------- LMS0 Phy configured: 3 */
	{ 0x04004054, 0x02c800fd },
	{ 0x04004054, 0x02282299 },
	{ 0x04004054, 0x02c80000 },
	{ 0x04004054, 0x03488040 },
	/* ------------- LMS0 Phy configured: 4 */
	{ 0x04004054, 0x02c900fd },
	{ 0x04004054, 0x02292299 },
	{ 0x04004054, 0x02c90000 },
	{ 0x04004054, 0x03498040 },
	/* ------------- LMS0 Phy configured: 5 */
	{ 0x04004054, 0x02ca00fd },
	{ 0x04004054, 0x022a2299 },
	{ 0x04004054, 0x02ca0000 },
	{ 0x04004054, 0x034a8040 },
	/* ------------- LMS0 Phy configured: 6 */
	{ 0x04004054, 0x02cb00fd },
	{ 0x04004054, 0x022b2299 },
	{ 0x04004054, 0x02cb0000 },
	{ 0x04004054, 0x034b8040 },
	/* ------------- LMS0 Phy configured: 7 */
	{ 0x04004054, 0x02cc00fd },
	{ 0x04004054, 0x022c2299 },
	{ 0x04004054, 0x02cc0000 },
	{ 0x04004054, 0x034c8040 },
	/* ------------- LMS0 Phy configured: 8 */
	{ 0x04004054, 0x02cd00fd },
	{ 0x04004054, 0x022d2299 },
	{ 0x04004054, 0x02cd0000 },
	{ 0x04004054, 0x034d8040 },
	/* ------------- LMS0 Phy configured: 9 */
	{ 0x04004054, 0x02ce00fd },
	{ 0x04004054, 0x022e2299 },
	{ 0x04004054, 0x02ce0000 },
	{ 0x04004054, 0x034e8040 },
	/* ------------- LMS0 Phy configured: 10 */
	{ 0x04004054, 0x02cf00fd },
	{ 0x04004054, 0x022f2299 },
	{ 0x04004054, 0x02cf0000 },
	{ 0x04004054, 0x034f8040 },
	/* ------------- LMS0 Phy configured: 11 */
	/* ------------- 88E1340 Phy configuration on LMS1 ------------- */
	{ 0x05004054, 0x02c400fd },
	{ 0x05004054, 0x02242299 },
	{ 0x05004054, 0x02c40000 },
	{ 0x05004054, 0x03448040 },
	/* ------------- LMS1 Phy configured: 0 */
	{ 0x05004054, 0x02c500fd },
	{ 0x05004054, 0x02252299 },
	{ 0x05004054, 0x02c50000 },
	{ 0x05004054, 0x03458040 },
	/* ------------- LMS1 Phy configured: 1 */
	{ 0x05004054, 0x02c600fd },
	{ 0x05004054, 0x02262299 },
	{ 0x05004054, 0x02c60000 },
	{ 0x05004054, 0x03468040 },
	/* ------------- LMS1 Phy configured: 2 */
	{ 0x05004054, 0x02c700fd },
	{ 0x05004054, 0x02272299 },
	{ 0x05004054, 0x02c70000 },
	{ 0x05004054, 0x03478040 },
	/* ------------- LMS1 Phy configured: 3 */
	{ 0x05004054, 0x02c800fd },
	{ 0x05004054, 0x02282299 },
	{ 0x05004054, 0x02c80000 },
	{ 0x05004054, 0x03488040 },
	/* ------------- LMS1 Phy configured: 4 */
	{ 0x05004054, 0x02c900fd },
	{ 0x05004054, 0x02292299 },
	{ 0x05004054, 0x02c90000 },
	{ 0x05004054, 0x03498040 },
	/* ------------- LMS1 Phy configured: 5 */
	{ 0x05004054, 0x02ca00fd },
	{ 0x05004054, 0x022a2299 },
	{ 0x05004054, 0x02ca0000 },
	{ 0x05004054, 0x034a8040 },
	/* ------------- LMS1 Phy configured: 6 */
	{ 0x05004054, 0x02cb00fd },
	{ 0x05004054, 0x022b2299 },
	{ 0x05004054, 0x02cb0000 },
	{ 0x05004054, 0x034b8040 },
	/* ------------- LMS1 Phy configured: 7 */
	{ 0x05004054, 0x02cc00fd },
	{ 0x05004054, 0x022c2299 },
	{ 0x05004054, 0x02cc0000 },
	{ 0x05004054, 0x034c8040 },
	/* ------------- LMS1 Phy configured: 8 */
	{ 0x05004054, 0x02cd00fd },
	{ 0x05004054, 0x022d2299 },
	{ 0x05004054, 0x02cd0000 },
	{ 0x05004054, 0x034d8040 },
	/* ------------- LMS1 Phy configured: 9 */
	{ 0x05004054, 0x02ce00fd },
	{ 0x05004054, 0x022e2299 },
	{ 0x05004054, 0x02ce0000 },
	{ 0x05004054, 0x034e8040 },
	/* ------------- LMS1 Phy configured: 10 */
	{ 0x05004054, 0x02cf00fd },
	{ 0x05004054, 0x022f2299 },
	{ 0x05004054, 0x02cf0000 },
	{ 0x05004054, 0x034f8040 },
	/* ------------- LMS1 Phy configured: 11 */
	/* set P22,23 to dual media */
	{ 0x05804034, 0x00000030 },
	/* Buffer managment sharing */
	{ 0x03000000, 0x2fd7faff },
	/* ANA_GRP configuration (SE or differential select) */
	{ 0x0000009c, 0x071b8ce3 },
	/* Device configuration register bits 0-22 */
	/* 0x28 device configuration: GPL simulate_PP_EEPROM_2122_24FE's value (findings/198) */
	{ 0x00000028, 0x4e840000 },
	/* HGS device configuration SGMII or HGS */
	/* 0x28 device configuration: GPL simulate_PP_EEPROM_2122_24FE's value (findings/198) */
	{ 0x00000028, 0x4e840000 },
	/* 0x28 device configuration: GPL simulate_PP_EEPROM_2122_24FE's value (findings/198) */
	{ 0x00000028, 0x4e840000 },
	/* 0x28 device configuration: GPL simulate_PP_EEPROM_2122_24FE's value (findings/198) */
	{ 0x00000028, 0x4e840000 },
	/* 0x28 device configuration: GPL simulate_PP_EEPROM_2122_24FE's value (findings/198) */
	{ 0x00000028, 0x4e840000 },
	/* extended global configuration2 RCVD clock - disable, 2nd RCVD clock - disable, output clock - di */
	{ 0x0000008c, 0x00f3fc00 },
	/* extended global configuration2 XAUI/RXAUI select, SP lane 0 or 3 swap - disable */
	{ 0x0000008c, 0x00f3fc00 },
	{ 0x0000008c, 0x00f3fc00 },
	{ 0x0000008c, 0x00f3fc00 },
	{ 0x0000008c, 0x00f3fc00 },
	/* Configuring network SD to 5Gbps */
	/* Pre Power-Up Serdes No.0 */
	{ 0x09800000, 0x00003e80 },
	{ 0x09800004, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Network Serdes Internal registers to 5GBps No.0 */
	{ 0x0980020c, 0x0000800a },
	{ 0x09800210, 0x00004414 },
	{ 0x09800214, 0x0000a150 },
	{ 0x09800218, 0x0000baab },
	{ 0x0980021c, 0x0000882c },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09800230, 0x00000000 },
	{ 0x09800234, 0x00004000 },
	{ 0x0980023c, 0x00000018 },
	{ 0x09800250, 0x0000a0c0 },
	{ 0x09800254, 0x0000750c },
	{ 0x09800258, 0x00000000 },
	{ 0x0980027c, 0x000090aa },
	{ 0x09800280, 0x00000800 },
	{ 0x0980028c, 0x00000363 },
	{ 0x0980035c, 0x0000423f },
	{ 0x0980036c, 0x00000000 },
	{ 0x09800234, 0x00004000 },
	{ 0x09800228, 0x0000e0c0 },
	{ 0x0980036c, 0x00008040 },
	{ 0x0980036c, 0x00008000 },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09800224, 0x00000000 },
	{ 0x09800224, 0x00008000 },
	{ 0x09800224, 0x00000000 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 50000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Post Power-Up Serdes No.0 */
	{ 0x09800004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ 0x09800004, 0x00000008 },
	{ 0x09800004, 0x00000028 },
	/* Pre Power-Up Serdes No.1 */
	{ 0x09800400, 0x00003e80 },
	{ 0x09800404, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Network Serdes Internal registers to 5GBps No.1 */
	{ 0x0980060c, 0x0000800a },
	{ 0x09800610, 0x00004414 },
	{ 0x09800614, 0x0000a150 },
	{ 0x09800618, 0x0000baab },
	{ 0x0980061c, 0x0000882c },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09800630, 0x00000000 },
	{ 0x09800634, 0x00004000 },
	{ 0x0980063c, 0x00000018 },
	{ 0x09800650, 0x0000a0c0 },
	{ 0x09800654, 0x0000750c },
	{ 0x09800658, 0x00000000 },
	{ 0x0980067c, 0x000090aa },
	{ 0x09800680, 0x00000800 },
	{ 0x0980068c, 0x00000363 },
	{ 0x0980075c, 0x0000423f },
	{ 0x0980076c, 0x00000000 },
	{ 0x09800634, 0x00004000 },
	{ 0x09800628, 0x0000e0c0 },
	{ 0x0980076c, 0x00008040 },
	{ 0x0980076c, 0x00008000 },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09800624, 0x00000000 },
	{ 0x09800624, 0x00008000 },
	{ 0x09800624, 0x00000000 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Post Power-Up Serdes No.1 */
	{ 0x09800404, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ 0x09800404, 0x00000008 },
	{ 0x09800404, 0x00000028 },
	/* Pre Power-Up Serdes No.2 */
	{ 0x09801000, 0x00003e80 },
	{ 0x09801004, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Network Serdes Internal registers to 5GBps No.2 */
	{ 0x0980120c, 0x0000800a },
	{ 0x09801210, 0x00004414 },
	{ 0x09801214, 0x0000a150 },
	{ 0x09801218, 0x0000baab },
	{ 0x0980121c, 0x0000882c },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09801230, 0x00000000 },
	{ 0x09801234, 0x00004000 },
	{ 0x0980123c, 0x00000018 },
	{ 0x09801250, 0x0000a0c0 },
	{ 0x09801254, 0x0000750c },
	{ 0x09801258, 0x00000000 },
	{ 0x0980127c, 0x000090aa },
	{ 0x09801280, 0x00000800 },
	{ 0x0980128c, 0x00000363 },
	{ 0x0980135c, 0x0000423f },
	{ 0x0980136c, 0x00000000 },
	{ 0x09801234, 0x00004000 },
	{ 0x09801228, 0x0000e0c0 },
	{ 0x0980136c, 0x00008040 },
	{ 0x0980136c, 0x00008000 },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09801224, 0x00000000 },
	{ 0x09801224, 0x00008000 },
	{ 0x09801224, 0x00000000 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Post Power-Up Serdes No.2 */
	{ 0x09801004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ 0x09801004, 0x00000008 },
	{ 0x09801004, 0x00000028 },
	/* Pre Power-Up Serdes No.3 */
	{ 0x09801400, 0x00003e80 },
	{ 0x09801404, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Network Serdes Internal registers to 5GBps No.3 */
	{ 0x0980160c, 0x0000800a },
	{ 0x09801610, 0x00004414 },
	{ 0x09801614, 0x0000a150 },
	{ 0x09801618, 0x0000baab },
	{ 0x0980161c, 0x0000882c },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09801630, 0x00000000 },
	{ 0x09801634, 0x00004000 },
	{ 0x0980163c, 0x00000018 },
	{ 0x09801650, 0x0000a0c0 },
	{ 0x09801654, 0x0000750c },
	{ 0x09801658, 0x00000000 },
	{ 0x0980167c, 0x000090aa },
	{ 0x09801680, 0x00000800 },
	{ 0x0980168c, 0x00000363 },
	{ 0x0980175c, 0x0000423f },
	{ 0x0980176c, 0x00000000 },
	{ 0x09801634, 0x00004000 },
	{ 0x09801628, 0x0000e0c0 },
	{ 0x0980176c, 0x00008040 },
	{ 0x0980176c, 0x00008000 },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09801624, 0x00000000 },
	{ 0x09801624, 0x00008000 },
	{ 0x09801624, 0x00000000 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Post Power-Up Serdes No.3 */
	{ 0x09801404, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ 0x09801404, 0x00000008 },
	{ 0x09801404, 0x00000028 },
	/* Pre Power-Up Serdes No.4 */
	{ 0x09802000, 0x00003e80 },
	{ 0x09802004, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Network Serdes Internal registers to 5GBps No.4 */
	{ 0x0980220c, 0x0000800a },
	{ 0x09802210, 0x00004414 },
	{ 0x09802214, 0x0000a150 },
	{ 0x09802218, 0x0000baab },
	{ 0x0980221c, 0x0000882c },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09802230, 0x00000000 },
	{ 0x09802234, 0x00004000 },
	{ 0x0980223c, 0x00000018 },
	{ 0x09802250, 0x0000a0c0 },
	{ 0x09802254, 0x0000750c },
	{ 0x09802258, 0x00000000 },
	{ 0x0980227c, 0x000090aa },
	{ 0x09802280, 0x00000800 },
	{ 0x0980228c, 0x00000363 },
	{ 0x0980235c, 0x0000423f },
	{ 0x0980236c, 0x00000000 },
	{ 0x09802234, 0x00004000 },
	{ 0x09802228, 0x0000e0c0 },
	{ 0x0980236c, 0x00008040 },
	{ 0x0980236c, 0x00008000 },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09802224, 0x00000000 },
	{ 0x09802224, 0x00008000 },
	{ 0x09802224, 0x00000000 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Post Power-Up Serdes No.4 */
	{ 0x09802004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ 0x09802004, 0x00000008 },
	{ 0x09802004, 0x00000028 },
	/* Pre Power-Up Serdes No.5 */
	{ 0x09802400, 0x00003e80 },
	{ 0x09802404, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Network Serdes Internal registers to 5GBps No.5 */
	{ 0x0980260c, 0x0000800a },
	{ 0x09802610, 0x00004414 },
	{ 0x09802614, 0x0000a150 },
	{ 0x09802618, 0x0000baab },
	{ 0x0980261c, 0x0000882c },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09802630, 0x00000000 },
	{ 0x09802634, 0x00004000 },
	{ 0x0980263c, 0x00000018 },
	{ 0x09802650, 0x0000a0c0 },
	{ 0x09802654, 0x0000750c },
	{ 0x09802658, 0x00000000 },
	{ 0x0980267c, 0x000090aa },
	{ 0x09802680, 0x00000800 },
	{ 0x0980268c, 0x00000363 },
	{ 0x0980275c, 0x0000423f },
	{ 0x0980276c, 0x00000000 },
	{ 0x09802634, 0x00004000 },
	{ 0x09802628, 0x0000e0c0 },
	{ 0x0980276c, 0x00008040 },
	{ 0x0980276c, 0x00008000 },
	/* ----------- Delay 10mS ----------- */
	{ XCAT_T_DELAY, 10000 },
	{ 0x09802624, 0x00000000 },
	{ 0x09802624, 0x00008000 },
	{ 0x09802624, 0x00000000 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 5000 },
	{ 0x000000f0, 0x00000000 },
	{ 0x000000f0, 0x00000001 },
	{ 0x000000f0, 0x00000002 },
	{ 0x000000f0, 0x00000003 },
	{ 0x000000f0, 0x00000004 },
	/* Post Power-Up Serdes No.5 */
	{ 0x09802404, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ 0x09802404, 0x00000008 },
	{ 0x09802404, 0x00000028 },
	/* NP ports de-assert MAC reset */
	{ 0x0a800008, 0x0000c008 },
	{ 0x0a800408, 0x0000c008 },
	{ 0x0a800808, 0x0000c008 },
	{ 0x0a800c08, 0x0000c008 },
	{ 0x0a801008, 0x0000c008 },
	{ 0x0a801408, 0x0000c008 },
	{ 0x0a801808, 0x0000c008 },
	{ 0x0a801c08, 0x0000c008 },
	{ 0x0a802008, 0x0000c008 },
	{ 0x0a802408, 0x0000c008 },
	{ 0x0a802808, 0x0000c008 },
	{ 0x0a802c08, 0x0000c008 },
	{ 0x0a803008, 0x0000c008 },
	{ 0x0a803408, 0x0000c008 },
	{ 0x0a803808, 0x0000c008 },
	{ 0x0a803c08, 0x0000c008 },
	{ 0x0a804008, 0x0000c008 },
	{ 0x0a804408, 0x0000c008 },
	{ 0x0a804808, 0x0000c008 },
	{ 0x0a804c08, 0x0000c008 },
	{ 0x0a805008, 0x0000c008 },
	{ 0x0a805408, 0x0000c008 },
	{ 0x0a805808, 0x0000c008 },
	{ 0x0a805c08, 0x0000c008 },
	/* copper MAC control 2: GPL xCat2 init's network-port value */
	{ 0x0a800008, 0x0000c009 },
	{ 0x0a800408, 0x0000c009 },
	{ 0x0a800808, 0x0000c009 },
	{ 0x0a800c08, 0x0000c009 },
	{ 0x0a801008, 0x0000c009 },
	{ 0x0a801408, 0x0000c009 },
	{ 0x0a801808, 0x0000c009 },
	{ 0x0a801c08, 0x0000c009 },
	{ 0x0a802008, 0x0000c009 },
	{ 0x0a802408, 0x0000c009 },
	{ 0x0a802808, 0x0000c009 },
	{ 0x0a802c08, 0x0000c009 },
};

/* 90 register writes */
static const struct xcat_init_op xcat_init_stack[] = {
	/* simulate_PP_EEPROM_4122_24GE_PHY_A0 (DB-xCat-24GE-4GP). Each write preceded by its mvOsDelay(1). */
	/* SP26 ---------------- Serdes configuration ----------------- */
	/* Pre Power-Up Serdes No.0 */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807000, 0x0000be80 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807004, 0x00000008 },
	/* ---------Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000001 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000002 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000003 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Internal registers of lane No.0 to 1.25Gbps */
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980720c, 0x0000800a },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807210, 0x00006614 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807214, 0x0000a150 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807218, 0x0000baab },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980721c, 0x00008b2c },
	{ XCAT_T_DELAY, 1000 },
	{ 0x098073cc, 0x00002000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980722c, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807230, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807234, 0x00004000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980723c, 0x00000018 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807250, 0x000080c0 },
	/* ---------Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000001 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000002 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000003 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000004 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807250, 0x00008060 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807254, 0x0000770a },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980727c, 0x0000905a },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807280, 0x00000800 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980728c, 0x00000266 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980735c, 0x0000423f },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980736c, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807234, 0x00004000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807228, 0x0000e0c0 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980736c, 0x00008040 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980736c, 0x00008000 },
	/* ----------- Delay 10mS  ----------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807224, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807224, 0x00008000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807224, 0x00000000 },
	/* Post Power-Up Serdes No.0 */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807004, 0x00000008 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807000, 0x0000be80 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807004, 0x00000008 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807004, 0x00000028 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09807000, 0x0000be80 },
	/* SP27 ---------------- Serdes configuration ----------------- */
	/* Pre Power-Up Serdes No.0 */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809000, 0x0000be80 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809004, 0x00000008 },
	/* Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000001 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000002 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000003 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000004 },
	/* Configuring Internal registers of lane No.0 to 1.25Gbps */
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980920c, 0x0000800a },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809210, 0x00006614 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809214, 0x0000a150 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809218, 0x0000baab },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980921c, 0x00008b2c },
	{ XCAT_T_DELAY, 1000 },
	{ 0x098093cc, 0x00002000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980922c, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809230, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809234, 0x00004000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980923c, 0x00000018 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809250, 0x000080c0 },
	/* ---------Delay 5mS ---------------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000001 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000002 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000003 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x000000f0, 0x00000004 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809250, 0x00008060 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809254, 0x0000770a },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980927c, 0x0000905a },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809280, 0x00000800 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980928c, 0x00000266 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980935c, 0x0000423f },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980936c, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809234, 0x00004000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809228, 0x0000e0c0 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980936c, 0x00008040 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x0980936c, 0x00008000 },
	/* ----------- Delay 10mS  ----------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809224, 0x00000000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809224, 0x00008000 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809224, 0x00000000 },
	/* Post Power-Up Serdes No.0 */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809004, 0x00000008 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809000, 0x0000be80 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809004, 0x00000018 },
	/* Add minimum 16 core clock delay ----------- */
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809004, 0x00000008 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809004, 0x00000028 },
	{ XCAT_T_DELAY, 1000 },
	{ 0x09809000, 0x0000be80 },
	/* De-assert Gig MAC Reset Stacking port 26/27 (GPL network-port MAC control value) */
	{ 0x0a806808, 0x0000c009 },
	{ 0x0a806c08, 0x0000c009 },
};

#endif
