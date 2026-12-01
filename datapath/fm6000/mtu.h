/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_MTU_H
#define NOSAIC_FM6000_MTU_H

struct fm6000;

/* A front port's MTU as its MAC accepts it; 0 if unknown. */
unsigned fm_port_mtu_read(struct fm6000 *d, int front_port);
/* The MTU class for an egress MTU (mtu.c), programming it if new. */
unsigned fm_mtu_class(struct fm6000 *d, unsigned mtu);
/* A FIB pass begins: classes it doesn't ask for become free after it. */
void fm_mtu_begin(void);
unsigned fm_mtu_class_mtu(unsigned cls);

#endif
