/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_FDB_H
#define NOSAIC_FM6000_FDB_H

#include <stdint.h>
#include <stdio.h>

struct fm6000;

#define FM_FDB_ENTRIES	65536u	/* L2L_MAC_TABLE: 16 banks of 4096 */

/* One MAC table entry as the contract's l2.fdb reports it. */
struct fm_fdb_ent {
	uint8_t mac[6];
	unsigned vlan;		/* FID1: the VLAN, with independent learning */
	unsigned glort;
	int is_static;		/* precedence 3: installed, never ages */
};

/* Decode one entry's four words; 0 if the slot reports nothing (empty, a
 * multicast group, or a destination that is not a port). */
int fm_fdb_decode(const uint32_t w[4], struct fm_fdb_ent *e);
/* l2.fdb: every reported entry, as {"ok":true,"result":[...]} */
int fm_fdb_write(struct fm6000 *d, FILE *out);

#endif
