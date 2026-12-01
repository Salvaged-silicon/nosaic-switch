/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_VLAN_H
#define NOSAIC_FM6000_VLAN_H

#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

struct fm6000;

/*
 * User VLANs on the FM6000: access and trunk membership on front-panel ports,
 * and SVIs. switchapi's vlan.* and svi.* operations.
 *
 * Each call returns 0, -1 with a reason in err, or -2 for "this datapath
 * cannot" (reported as unsupported). Ports are named etN.
 */
void fm_vlan_start(struct fm6000 *d);

/* A front-panel port that is a routed interface until it joins a VLAN: its
 * internal VLAN, so leaving the last user VLAN can put it back. */
void fm_vlan_routed(unsigned fp, unsigned vlan);

int fm_vlan_add(int vid, char *err, size_t n);
int fm_vlan_del(int vid, char *err, size_t n);
int fm_vlan_port_set(const char *port, int vid, int tagged, char *err, size_t n);
int fm_vlan_port_del(const char *port, int vid, char *err, size_t n);
int fm_svi_add(int vid, char *err, size_t n);
int fm_svi_del(int vid, char *err, size_t n);
void fm_vlan_query(FILE *out);

/*
 * Provided by the forwarding side. svi: make (add) or remove the vlanN tap
 * for vid; switched: a front-panel port's routed tap must stop (switched=1)
 * or resume carrying traffic.
 */
extern int (*fm_vlan_svi_hook)(int vid, int add);
extern void (*fm_vlan_switched_hook)(unsigned fp, int switched);

#endif /* NOSAIC_FM6000_VLAN_H */
