/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_QOS_OWN_H
#define NOSAIC_FM6000_QOS_OWN_H

struct fm6000;

/* The policer QoS maps and the L2 hash's function profiles (qos_own.c). */
int fm_qos_own_init(struct fm6000 *d, unsigned *written);

#endif
