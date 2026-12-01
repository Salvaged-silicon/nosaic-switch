/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_PORTTAB_H
#define NOSAIC_FM6000_PORTTAB_H

struct fm6000;

/* Per-port configuration tables with a rule behind them. See porttab.c. */
int fm_porttab_init(struct fm6000 *d, unsigned *written);

#endif /* NOSAIC_FM6000_PORTTAB_H */
