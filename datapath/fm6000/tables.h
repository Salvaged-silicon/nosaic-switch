/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_TABLES_H
#define NOSAIC_FM6000_TABLES_H

struct fm6000;

/* Egress rate limiters, transmit-queue interrupt watermarks and the hash
 * permutation tables. See tables.c. */
int fm_tables_init(struct fm6000 *d, unsigned *written);

#endif /* NOSAIC_FM6000_TABLES_H */
