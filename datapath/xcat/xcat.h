/* SPDX-License-Identifier: Apache-2.0 */
/*
 * What sock.c needs from main.c: the ports as declared, their state, and
 * guarded chip reads. Ports are indexed 0..xcat_nports()-1 in the order the
 * properties declared them; the ASIC port is a separate number.
 */
#ifndef NOSAIC_XCAT_H
#define NOSAIC_XCAT_H

#include <stdint.h>
#include <stddef.h>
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

/* counters.c: switchapi.Counters from the port MACs' MIB blocks. */
struct xcat_counters {
	uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
	uint64_t rx_errors, tx_errors, rx_drops, tx_drops;
};
uint32_t    xcat_mib_base(int asic);		/* 0: no block known */
void        xcat_counters_poll(void);		/* fold every block into the totals */
int         xcat_counters_supported(void);
int         xcat_port_counters(int i, struct xcat_counters *c);	/* 0, or -1 */
int         xcat_port_cpu_counters(int i, FILE *out);	/* 0, or -1 */

/* ----- main.c, for vlan.c --------------------------------------------------- */
struct pollfd;
int         xcat_xmit(int asic, int vid, unsigned flags, const unsigned char *f, int len);
int         xcat_asic_link(int asic);		/* admin up and MAC link */
int         xcat_asic_speed(int asic);		/* Mb/s, 0 without link */
void        xcat_port_pvid(int asic, int vid);
void        xcat_port_routed(int asic, int on);	/* in its service VLAN or out */
int         xcat_fdb_cpu(const unsigned char mac[6], int vid);
void        xcat_fdb_flush_port(int asic);	/* forget what it learned */
int         xcat_fdb_aging_set(int seconds);	/* 10-630 in 10s; 0, or -1 */
int         xcat_fdb_aging_get(void);
int         xcat_fdb_dump(FILE *out);		/* l2.fdb reply; 0, or -1 */
int         xcat_tap_create(const char *name, int index, int *fd, unsigned char mac[6]);

/* ----- vlan.c --------------------------------------------------------------- */
void        xcat_vlan_start(void);
int         xcat_vlan_switched(int asic);
int         xcat_vlan_any(int asic);		/* a VLAN it is in, 0 none */
int         xcat_vlan_rx(int asic, int vid, int flags, unsigned char *f, int len);
int         xcat_vlan_pollfds(struct pollfd *pf, int max);
void        xcat_vlan_service(const struct pollfd *pf, int n);
void        xcat_vlan_poll(void);
void        xcat_vlan_stats(void);
/* The contract: 0, or -1 with a reason in err. */
int         nosaic_vlan_add(int vid, char *err, size_t n);
int         nosaic_vlan_del(int vid, char *err, size_t n);
int         nosaic_vlan_port_set(const char *name, int vid, int tagged, char *err, size_t n);
int         nosaic_vlan_port_del(const char *name, int vid, char *err, size_t n);
int         nosaic_svi_add(int vid, char *err, size_t n);
int         nosaic_svi_del(int vid, char *err, size_t n);
void        nosaic_vlan_query(FILE *out);

#endif
