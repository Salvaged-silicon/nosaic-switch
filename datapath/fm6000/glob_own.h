/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_GLOB_OWN_H
#define NOSAIC_FM6000_GLOB_OWN_H

#include <stdint.h>

struct fm6000;

/* FRAME_TIME_OUT, LED_CFG, MOD_MAP_DATA_CTRL, L2L_MAC_TABLE_CFG (glob_own.c) */
int fm_glob_own_init(struct fm6000 *d, unsigned *written);
uint32_t fm_glob_led_cfg(void);
uint32_t fm_glob_mac_table_cfg(uint32_t reset);

#endif
