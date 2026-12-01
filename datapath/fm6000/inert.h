/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_INERT_H
#define NOSAIC_FM6000_INERT_H

struct fm6000;

/* Blocks this board does not use, set to do nothing: the counter rate
 * monitor, mirroring, egress ACL keys, the last L2AR precedence set and some
 * interrupt masks. See inert.c. */
int fm_inert_init(struct fm6000 *d, unsigned *written);

#endif /* NOSAIC_FM6000_INERT_H */
