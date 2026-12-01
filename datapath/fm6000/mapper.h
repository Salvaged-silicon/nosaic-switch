/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_MAPPER_H
#define NOSAIC_FM6000_MAPPER_H

#include <stdint.h>

struct fm6000;

/* The router MAC: the board's base MAC (/run/nosaic/base_mac, written at boot
 * by switch-mac.sh) plus one -- the base is the management port's. Returns 0,
 * or -1 and a locally administered stand-in when the board gave nothing. */
int fm_board_router_mac(const char *path, uint8_t mac[6]);

/* The mapper's classification tables (mapper.c). */
int fm_mapper_init(struct fm6000 *d, const uint8_t router_mac[6], unsigned *written);

#endif /* NOSAIC_FM6000_MAPPER_H */
