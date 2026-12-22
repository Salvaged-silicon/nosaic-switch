/* SPDX-License-Identifier: Apache-2.0 */
/*
 * What sock.c needs from main.c: the ports as declared, their state, and
 * guarded chip reads. Ports are indexed 0..xcat_nports()-1 in the order the
 * properties declared them; the ASIC port is a separate number.
 */
#ifndef NOSAIC_XCAT_H
#define NOSAIC_XCAT_H

#include <stdint.h>
#include <stdio.h>

int         xcat_nports(void);
const char *xcat_port_name(int i);
int         xcat_port_asic(int i);
int         xcat_port_find(const char *name);	/* index, or -1 */

/* The port MAC's status word: [0] link, [1] 1000 Mb/s, [2] 100 Mb/s,
 * [3] full duplex. */
uint32_t    xcat_port_mac_status(int i);
/* The largest frame the MAC accepts, bytes; 0 if unknown. */
int         xcat_port_max_frame(int i);

int         xcat_port_admin(int i);
int         xcat_port_set_admin(int i, int up);	/* 0, or -1 */

/* A chip register through the module's guard: 0, or -errno. */
int         xcat_reg_read(uint32_t addr, uint32_t *val);
int         xcat_reg_write(uint32_t addr, uint32_t val);

/* The VLAN an ASIC port's tap is in: its own service VLAN, or 1. */
int         xcat_port_vid(int asic);

/* Bit N set for each tap's ASIC port N below 32. */
uint32_t    xcat_port_route_mask(void);

/* IPv4 routing in the chip (route.c), from the main thread. */
void        xcat_route_init(void);
void        xcat_route_poll(void);
int         xcat_route_enabled(void);
/* The chip's routes as the l3.routes answer; safe from the socket thread. */
void        xcat_route_dump(FILE *out);
int         xcat_route_capacity(void);
int         xcat_route_max_paths(void);	/* ECMP width, 0 if none */
int         xcat_route6_capacity(void);
void        xcat_route6_dump(FILE *out);

void        xcat_sock_start(const char *path);

#endif
