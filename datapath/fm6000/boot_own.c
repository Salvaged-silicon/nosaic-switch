/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The cold boot's management steps after the SBus comes up and before the
 * scheduler ring (main.c's cold path, cold-trial ownboot):
 *
 *   SOFT_RESET 0x16	PCIe, FIBM and the EPLs held, JSS released [regs.h]
 *   BOOT_CTRL 2	bank memory repairs
 *   PLL_CTRL		the clocks (below)
 *   SOFT_RESET 0x16
 *   BOOT_CTRL 1	FFU slice numbers
 *   BOOT_CTRL 3	all free lists
 *
 * each command idle-first and waited for (boot.c fm_boot_command).
 *
 * PLL_CTRL (datasheet 9.2): Fco = 125 MHz / divider x 2 x multiplier, within
 * 12% of 2.7 GHz (PLL1) or 2.0 GHz (PLL2); PLL1 out = Fco / 8, PLL2 outs =
 * Fco / 8 and / 16 (PCIe's 500 and 250 MHz). PLL1 clocks the MSB, SPICO,
 * the EPL MACs and the SBus controller. NOSaic runs PLL1 at 350 MHz -- the
 * clock everything NOSaic has measured on this chip ran at (the MAC
 * sweeper's rate in aging.c among them) -- rather than the 337.5 MHz reset
 * default; PLL2 at its default, which must match the PCIe SerDes. Every
 * module's clock select is 1, its PLL. Bits 18, 37 and 46 are not in the
 * register header; they are set, as the chip has always been run here --
 * what they do, and whether the PLLs need them, is not known.
 * Nothing from the capture is written here: MGMT_SCRATCH (a vendor's
 * marker) and PCI_CFG_CMD (the PCIe layer's) are left alone.
 */
#include <stdint.h>

#include "boot.h"
#include "boot_own.h"
#include "pci.h"
#include "regs.h"

#define PCIE_REFCLK_MHZ		125u
#define PLL1_MHZ		350u
#define PLL1_DIVIDER		5u
#define PLL2_MULTIPLIER		16u	/* 4.0 GHz Fco: the reset default */
#define PLL2_DIVIDER		1u
#define CLK_SELECT_PLL		1u
#define PLL_UNNAMED		(1ull << 18 | 1ull << 37 | 1ull << 46)

uint64_t fm_pll_ctrl(unsigned pll1_mhz)
{
	/* Fout = Fco / 8 = 125 / D x 2 x M / 8, so M = Fout x 4 x D / 125 */
	uint64_t m1 = (uint64_t)pll1_mhz * 4u * PLL1_DIVIDER / PCIE_REFCLK_MHZ;

	return (m1 & 0x3ffu) | (uint64_t)PLL1_DIVIDER << 10 |
	       (uint64_t)PLL2_MULTIPLIER << 19 | (uint64_t)PLL2_DIVIDER << 29 |
	       (uint64_t)CLK_SELECT_PLL << 38 | (uint64_t)CLK_SELECT_PLL << 40 |
	       (uint64_t)CLK_SELECT_PLL << 42 | (uint64_t)CLK_SELECT_PLL << 44 |
	       PLL_UNNAMED;
}

int fm_cold_boot_steps(struct fm6000 *d, int *step)
{
	uint64_t pll = fm_pll_ctrl(PLL1_MHZ);
	int rv;

	fm_boot_cmd_idle_first = 1;
	*step = 1;
	if ((rv = fm_wr(d, FM6000_SOFT_RESET, 0x16u)) != FM_OK)
		return rv;
	*step = 2;
	if ((rv = fm_boot_command(d, FM6000_BOOT_CMD_BANK_MEMORY_REPAIRS)) != FM_OK)
		return rv;
	*step = 3;
	if ((rv = fm_wr(d, FM6000_PLL_CTRL_0, (uint32_t)pll)) != FM_OK ||
	    (rv = fm_wr(d, FM6000_PLL_CTRL_1, (uint32_t)(pll >> 32))) != FM_OK)
		return rv;
	*step = 4;
	if ((rv = fm_wr(d, FM6000_SOFT_RESET, 0x16u)) != FM_OK)
		return rv;
	*step = 5;
	if ((rv = fm_boot_command(d, FM6000_BOOT_CMD_FFU_SLICE_NUMBERS)) != FM_OK)
		return rv;
	*step = 6;
	return fm_boot_command(d, FM6000_BOOT_CMD_FREELISTS_ALL);
}
