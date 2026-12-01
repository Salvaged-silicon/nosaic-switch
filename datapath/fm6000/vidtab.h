/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_VIDTAB_H
#define NOSAIC_FM6000_VIDTAB_H

struct fm6000;

/* The L2 lookup's VLAN tables, every VLAN 1..4095. See vidtab.c. */
int fm_vidtab_init(struct fm6000 *d, unsigned *written);

#endif /* NOSAIC_FM6000_VIDTAB_H */
