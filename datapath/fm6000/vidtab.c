/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The L2 lookup's per-VLAN tables: L2L_IVID1/EVID1 (2 words) and
 * L2L_IVID2/EVID2 (1 word), indexed by VLAN.
 *
 * Every VLAN gets its own MAC-table forwarding ID -- FID1 = FID2 = the VLAN
 * -- so each VLAN learns independently (IVL), and profile index 0. VLAN 1,
 * the VLAN a port with no other placement is in, takes profile 2 (IT_IDX /
 * ET_IDX = 2), as a forwarding chip holds it. Routed and user VLANs are
 * given profile 1 later, by fm_routed_port() and vlan.c.
 *
 *   IVID1[v] = { IT_IDX << 25 | v, 0 }     MA2_FID1 [11:0], IT_IDX [32:25]
 *   EVID1[v] = { ET_IDX << 25 | v, 0 }     MA1_FID1 [11:0], ET_IDX [32:25]
 *   IVID2[v] = EVID2[v] = v                MA2_FID2 / MA1_FID2 [11:0]
 *
 * Compared with a forwarding chip's state, 2026-11-29: all 4095 entries of
 * each of the four tables equal, but for VLAN 1006, which is a routed
 * port's and is rewritten by fm_routed_port().
 */
#include <stdint.h>

#include "pci.h"
#include "vidtab.h"

#define L2L_EVID1(v)	(0x032000u + 2u * (v))
#define L2L_IVID1(v)	(0x034000u + 2u * (v))
#define L2L_EVID2(v)	(0x036000u + (v))
#define L2L_IVID2(v)	(0x037000u + (v))

#define PROFILE_DEFAULT_VLAN	2u

int fm_vidtab_init(struct fm6000 *d, unsigned *written)
{
	unsigned v, n = 0;
	int rv;

	for (v = 1; v < 4096u; v++) {
		uint32_t w0 = v | (v == 1 ? PROFILE_DEFAULT_VLAN << 25 : 0u);

		/* Both words of each two-word entry, lowest first: they commit
		 * on the last. */
		if ((rv = fm_wr(d, L2L_IVID1(v), w0)) != FM_OK ||
		    (rv = fm_wr(d, L2L_IVID1(v) + 1, 0)) != FM_OK ||
		    (rv = fm_wr(d, L2L_EVID1(v), w0)) != FM_OK ||
		    (rv = fm_wr(d, L2L_EVID1(v) + 1, 0)) != FM_OK ||
		    (rv = fm_wr(d, L2L_IVID2(v), v)) != FM_OK ||
		    (rv = fm_wr(d, L2L_EVID2(v), v)) != FM_OK)
			return rv;
		n += 6;
	}
	if (written != NULL)
		*written = n;
	return FM_OK;
}
