/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_ROUTED_H
#define NOSAIC_FM6000_ROUTED_H

#include <stdint.h>

struct fm6000;

/*
 * A front-panel port used as a routed (layer-3) interface: frames arriving on
 * it are classified into a VLAN of their own whose only members are the port
 * and the CPU, and the CPU's frames for it are sent tagged with that VLAN.
 *
 * hwport is the FM6000 physical port (et1 = 40, et2 = 20 on this board), glort
 * the source GLORT the parser stamps on its frames, vlan the internal VLAN.
 */
struct fm_routed_port {
	unsigned hwport;
	unsigned glort;
	unsigned vlan;
};

int fm_routed_port(struct fm6000 *d, const struct fm_routed_port *rp);

/* Chip helpers for VLANs (vlan.c). */
int fm_port_pvid(struct fm6000 *d, unsigned hwport, unsigned glort, unsigned vid);
int fm_vlan_entries(struct fm6000 *d, unsigned vid, const uint32_t mask[3],
		    const uint32_t tagged[3]);
int fm_vlan_members(struct fm6000 *d, unsigned vid, const uint32_t mask[3],
		    const uint32_t tagged[3]);
int fm_dmask_add_port(struct fm6000 *d, unsigned hwport);

/* MAC learning on a port, on or off; *rules is how many L2AR rules changed. */
int fm_port_learning(struct fm6000 *d, unsigned hwport, int on, unsigned *rules);

/*
 * The router MAC the chip accepts as "for us": the key of MAPPER_DMAC_CAM1
 * entry 1. The CPU interfaces must use it or every unicast frame to them is
 * dropped at the mapper. Returns FM_OK and fills mac[6].
 */
int fm_router_mac(struct fm6000 *d, uint8_t mac[6]);

/*
 * The FIB's own starting state: the CPU receive next hop, and both IPv4 BST
 * slices empty. Run once at boot, before fm_fib_program().
 */
int fm_fib_init(struct fm6000 *d, unsigned *written);

/*
 * Program the hardware IPv4 FIB from scratch: next hops, then a fresh BST
 * partition built from the routes, then an atomic flip. A route's nh is a
 * next-hop index from nh[], or -1 for the CPU (receive, and anything the
 * kernel must resolve first). Replaces whatever the table held.
 */
struct fm_fib_nh {
	unsigned index;		/* next-hop table index */
	uint8_t mac[6];		/* neighbour MAC */
	uint16_t vlan;		/* the egress port's routed VLAN */
	uint8_t mtu_class;	/* its egress MTU class, TAG[1:0] (mtu.c) */
};

struct fm_fib_route {
	uint32_t net;
	uint8_t plen;
	int nh;			/* fm_fib_nh.index, or -1 = CPU */
	uint8_t paths;		/* 0 or 1: nh is one entry; N > 1: nh is the first
				 * of N consecutive entries, chosen by L3 hash */
};

/* NextHopRange for an ECMP group of n entries: n as odd x 2^s, odd <= 15.
 * Returns -1 for a count that has no exact encoding. */
int fm_nh_range(unsigned n);

int fm_fib_program(struct fm6000 *d, const struct fm_fib_nh *nh, unsigned nnh,
		   const struct fm_fib_route *rt, unsigned nrt, unsigned *nent);

/*
 * Program the hardware IPv6 FIB: one TCAM rule per route, sorted here by
 * prefix length. nh as for IPv4 (-1 = CPU). Call after fm_fib_program(),
 * which learns the CPU's receive next hop. Reorders rt.
 */
struct fm_fib6_route {
	uint8_t addr[16];
	uint8_t plen;
	int nh;
	uint8_t paths;		/* as for IPv4 */
};

int fm_fib6_program(struct fm6000 *d, struct fm_fib6_route *rt, unsigned nrt);

#endif /* NOSAIC_FM6000_ROUTED_H */
