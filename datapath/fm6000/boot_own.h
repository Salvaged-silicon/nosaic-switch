/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_BOOT_OWN_H
#define NOSAIC_FM6000_BOOT_OWN_H

#include <stdint.h>

struct fm6000;

/* PLL_CTRL (both words) for PLL1 at pll1_mhz (boot_own.c). */
uint64_t fm_pll_ctrl(unsigned pll1_mhz);
/* The cold boot's reset, boot-command and PLL steps; *step = where it stopped. */
int fm_cold_boot_steps(struct fm6000 *d, int *step);

#endif
